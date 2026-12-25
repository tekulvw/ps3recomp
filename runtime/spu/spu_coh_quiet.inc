/*
 * ps3recomp - quiet coherence lines (PS3RECOMP_COH_QUIET_LINES, opt-in)
 *
 * Compiled as part of spu_coherency.c, inside the version counter section
 * (it uses the routing bitmap, the host section state and the statistics).
 * The behaviour is specified in docs/COH_QUIET_LINES.md; the section numbers
 * below refer to it.
 *
 * Every marked (routed) line is in protocol mode -- its protocol bit set,
 * every write owning it and advancing its count -- or in plain mode, where
 * aligned one-value PPU loads and stores skip the protocol. Plain stores
 * announce their line in a slot of their own thread first; a promotion sets
 * the bit and then waits out every slot that announces the line. The census
 * counts what holds each line; demotion needs it at zero.
 *
 * COH_QUIET_MUTANT=n (test builds only) breaks one rule of the protocol so the
 * race tests can show they notice; see the list in docs/COH_QUIET_LINES.md, 9.7.
 */

#ifndef COH_QUIET_MUTANT
#define COH_QUIET_MUTANT 0
#endif
/* COH_QUIET_TEST_DELAY (test builds only): the race tests widen the windows
 * the protocol has to close by pausing at these points. */
#ifdef COH_QUIET_TEST_DELAY
void coh_quiet_test_delay(int site);
#define QUIET_DELAY(site) coh_quiet_test_delay(site)
#else
#define QUIET_DELAY(site) ((void)0)
#endif
enum { QUIET_SITE_STORE = 1, QUIET_SITE_DEMOTE = 2, QUIET_SITE_GETLLAR = 3, QUIET_SITE_ATTACH = 4 };

#if defined(__linux__)
#include <sys/syscall.h>
#include <unistd.h>
#endif
#include <time.h>

static int s_quiet_mode;   /* effective: 0 off, 1 fence, 2 asymmetric barrier */

static inline int quiet_on(void) { return __atomic_load_n(&s_quiet_mode, __ATOMIC_RELAXED); }

/* ---- the protocol bit (1 = protocol mode) --------------------------------- */
static unsigned char s_proto_bitmap[SPU_COH_BITMAP_SZ];

static inline int quiet_proto(uint32_t l, int order)
{
    return (__atomic_load_n(&s_proto_bitmap[l >> 3], order) >> (l & 7)) & 1u;
}

/* cohv_mark: a line's first mark puts it in protocol mode before the routing
 * bit is set, so a path that sees the routing bit also sees protocol mode.
 * Plain mode is only for routed lines (quiet_begin checks the routing bit
 * after its announcement), so no announced writer can be on a line being
 * marked for the first time and nothing needs draining here. Writers of a
 * never-marked line keep today's first-mark window. */
static void quiet_first_mark(uint32_t l)
{
    __atomic_fetch_or(&s_proto_bitmap[l >> 3], (unsigned char)(1u << (l & 7)), __ATOMIC_SEQ_CST);
}

/* ---- the census ------------------------------------------------------------ */
#define QUIET_CENSUS 65536u
typedef struct {
    uint32_t holders;       /* attached contexts, threads and watches (all lines of the slot) */
    uint32_t quiet_since;   /* heuristic: coarse ms when holders last reached zero, or last promotion */
    uint32_t demoted_at;    /* heuristic: coarse ms of the last demotion */
    uint32_t level;         /* heuristic: quiet period 32 ms << level; 7 = never demote */
} quiet_census;
static quiet_census s_quiet_census[QUIET_CENSUS];
static inline quiet_census* quiet_census_of(uint32_t l) { return &s_quiet_census[(l * 0x9E3779B1u) >> 16]; }

static unsigned long long s_quiet_promotions, s_quiet_demotions;   /* s_quiet_plain_lines: with the statistics */

static uint32_t quiet_now_ms(void)
{
#if defined(_WIN32)
    return (uint32_t)GetTickCount64();
#elif defined(__APPLE__)
    return (uint32_t)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW_APPROX) / 1000000u);
#elif defined(CLOCK_MONOTONIC_COARSE)
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC_COARSE, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
#endif
}

static inline void quiet_backoff(unsigned* spins)
{
    if (++*spins < 128u) spu_coh_spin_relax();
    else { *spins = 0; spu_coh_yield(); }
}

/* ---- announce slots -------------------------------------------------------- */
#define QUIET_SLOTS 1024u
typedef struct { _Alignas(64) uint32_t line1; } quiet_slot;   /* line number + 1, or 0 */
static quiet_slot s_quiet_slot[QUIET_SLOTS];
static uint32_t s_quiet_slots_used;

static __attribute__((noinline)) uint32_t* quiet_slot_claim(void)
{
    if (t_cohv_sec.quiet_no_slot) return NULL;
    const uint32_t i = __atomic_fetch_add(&s_quiet_slots_used, 1u, __ATOMIC_SEQ_CST);
    if (i >= QUIET_SLOTS) {
        t_cohv_sec.quiet_no_slot = 1;
        static int n;
        if (PS3_LOG_FIRST(n, 1))
            fprintf(stderr, "[spu-coh] quiet lines: all %u announce slots taken; further threads use the protocol\n",
                    QUIET_SLOTS);
        return NULL;
    }
    t_cohv_sec.quiet_slot = &s_quiet_slot[i].line1;
    return t_cohv_sec.quiet_slot;
}

/* 5.1 steps 2-4: announce l, then check its mode. Returns the announcing slot
 * in plain mode (the caller stores, then calls quiet_end with it); NULL, with
 * nothing announced, for protocol mode. */
static inline uint32_t* quiet_begin(uint32_t l)
{
    uint32_t* s = t_cohv_sec.quiet_slot;
    if (__builtin_expect(!s, 0) && !(s = quiet_slot_claim())) return NULL;
    __atomic_store_n(s, l + 1u, __ATOMIC_RELAXED);
#if COH_QUIET_MUTANT == 1
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
#else
    if (s_quiet_mode == 2) __atomic_signal_fence(__ATOMIC_SEQ_CST);
    else __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    /* Routed first, then the mode: the first mark sets the mode before the
     * routing bit, so a routed line seen here shows its protocol bit. */
    if (!((__atomic_load_n(&s_coh_bitmap[l >> 3], __ATOMIC_ACQUIRE) >> (l & 7)) & 1u) ||
        quiet_proto(l, __ATOMIC_RELAXED)) {
        __atomic_store_n(s, 0u, __ATOMIC_RELAXED);
        return NULL;
    }
    return s;
}

static inline void quiet_end(uint32_t* s) { __atomic_store_n(s, 0u, __ATOMIC_RELEASE); }

/* ---- the process-wide barrier (mode 2) ------------------------------------- */
#if defined(__linux__) && defined(__NR_membarrier)
#define QUIET_MB_PRIVATE_EXPEDITED          (1 << 3)
#define QUIET_MB_REGISTER_PRIVATE_EXPEDITED (1 << 4)
#endif

/* Returns 1 when mode 2's barrier is available on this host (registering it
 * where that is needed), 0 otherwise. */
static int quiet_heavy_barrier_setup(void)
{
#if defined(_WIN32)
    return 1;
#elif defined(__linux__) && defined(__NR_membarrier)
    return syscall(__NR_membarrier, QUIET_MB_REGISTER_PRIVATE_EXPEDITED, 0, 0) == 0;
#else
    return 0;
#endif
}

static void quiet_heavy_barrier(void)
{
#if defined(_WIN32)
    FlushProcessWriteBuffers();
#elif defined(__linux__) && defined(__NR_membarrier)
    if (syscall(__NR_membarrier, QUIET_MB_PRIVATE_EXPEDITED, 0, 0) != 0) {
        fprintf(stderr, "[spu-coh] quiet lines: membarrier failed after registration\n");
        abort();   /* mode 2 without its barrier would not be exact */
    }
#else
    abort();       /* never chosen: quiet_heavy_barrier_setup said no */
#endif
}

/* ---- promotion (5.4) ------------------------------------------------------- */
enum { QUIET_WHY_ATTACH, QUIET_WHY_WIDE, QUIET_WHY_DEMOTE_RACE };

/* Set l's protocol bit and wait out every plain writer that announced l
 * before it could see the bit. Caller owns l (WRITING). */
static void quiet_set_and_drain(uint32_t l)
{
    __atomic_fetch_or(&s_proto_bitmap[l >> 3], (unsigned char)(1u << (l & 7)), __ATOMIC_SEQ_CST);
    if (s_quiet_mode == 2) quiet_heavy_barrier();
    /* Also the release that orders the bit before any data this owner, or a
     * later one, writes to the line (5.2). */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#if COH_QUIET_MUTANT == 2
    return;
#endif
    const uint32_t want = l + 1u;
    uint32_t n = __atomic_load_n(&s_quiet_slots_used, __ATOMIC_SEQ_CST);
    if (n > QUIET_SLOTS) n = QUIET_SLOTS;
    int waited = 0;
    for (uint32_t i = 0; i < n; i++) {
        unsigned spins = 0;
        while (__atomic_load_n(&s_quiet_slot[i].line1, __ATOMIC_ACQUIRE) == want) {
            waited = 1;
            quiet_backoff(&spins);
        }
    }
    if (waited) COHV_STAT(CS_PROMOTE_WAITS);
}

static void quiet_promote_owned(uint32_t l, int why)
{
    if (quiet_proto(l, __ATOMIC_RELAXED)) return;   /* stable while owned */
    quiet_set_and_drain(l);
    __atomic_fetch_add(&s_quiet_promotions, 1ull, __ATOMIC_RELAXED);
    __atomic_fetch_sub(&s_quiet_plain_lines, 1ll, __ATOMIC_RELAXED);
    COHV_STAT(CS_PROMOTE);
    if (why == QUIET_WHY_WIDE) COHV_STAT(CS_PROMOTE_WIDE);
    /* Heuristics: a line promoted again soon after its demotion waits longer
     * before the next one. */
    quiet_census* c = quiet_census_of(l);
    const uint32_t now = quiet_now_ms();
    const uint32_t level = __atomic_load_n(&c->level, __ATOMIC_RELAXED);
    const uint32_t demoted = __atomic_load_n(&c->demoted_at, __ATOMIC_RELAXED);
    if (level < 7u && now - demoted < (4u * 32u) << level)
        __atomic_store_n(&c->level, level + 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&c->quiet_since, now, __ATOMIC_RELAXED);
}

/* Promote a line the caller does not own. A host section of this thread that
 * holds the line has promoted it already (and owning it again would deadlock). */
static void quiet_promote(uint32_t ea, int why)
{
    const uint32_t l = ea >> 7;
    uint32_t i;
    if (quiet_proto(l, __ATOMIC_SEQ_CST) || cohv_section_index(ea & ~127u, &i)) return;
    spu_cohv_lock(ea);
    quiet_promote_owned(l, why);
    spu_cohv_unlock_unchanged(ea);
}

/* ---- attach and detach (5.3) ---------------------------------------------- */
static void quiet_attach(uint32_t ea)
{
    const uint32_t l = ea >> 7;
    quiet_census* c = quiet_census_of(l);
#if COH_QUIET_MUTANT == 4
    const int proto = quiet_proto(l, __ATOMIC_SEQ_CST);
    QUIET_DELAY(QUIET_SITE_ATTACH);
    __atomic_fetch_add(&c->holders, 1u, __ATOMIC_SEQ_CST);
#else
    __atomic_fetch_add(&c->holders, 1u, __ATOMIC_SEQ_CST);
    QUIET_DELAY(QUIET_SITE_ATTACH);
    const int proto = quiet_proto(l, __ATOMIC_SEQ_CST);
#endif
    COHV_STAT(CS_ATTACH);
    if (!proto) quiet_promote(ea, QUIET_WHY_ATTACH);
}

static void quiet_detach(uint32_t ea)
{
    quiet_census* c = quiet_census_of(ea >> 7);
    const uint32_t old = __atomic_fetch_sub(&c->holders, 1u, __ATOMIC_RELEASE);
    if (__builtin_expect(old == 0, 0)) {
        __atomic_fetch_add(&c->holders, 1u, __ATOMIC_RELAXED);
        static int n;
        if (PS3_LOG_FIRST(n, 4)) fprintf(stderr, "[spu-coh] quiet lines: census underflow at line 0x%08X\n", ea & ~127u);
        return;
    }
    if (old == 1) __atomic_store_n(&c->quiet_since, quiet_now_ms(), __ATOMIC_RELAXED);
}

/* GETLLAR: the context counts the line among its (up to four) attachments. */
static void quiet_spu_attach(spu_context* ctx, uint32_t ea)
{
    const uint32_t v = (ea >> 7) + 1u;
    for (unsigned i = 0; i < 4; i++) if (ctx->coh_attach[i] == v) return;
    const unsigned i = ctx->coh_attach_next++ & 3u;
    const uint32_t old = ctx->coh_attach[i];
    M_ATTACH(ea,2,1);
    if (old) M_ATTACH((old-1u)<<7,2,-1);
    quiet_attach(ea);
    ctx->coh_attach[i] = v;
    if (old) quiet_detach((old - 1u) << 7);
}

static void quiet_spu_detach_all(spu_context* ctx)
{
    for (unsigned i = 0; i < 4; i++) {
        const uint32_t v = ctx->coh_attach[i];
        ctx->coh_attach[i] = 0;
        if (v) { M_ATTACH((v-1u)<<7,2,-1); quiet_detach((v - 1u) << 7); }
    }
}

/* PPU load-reserve: the thread counts the line of its last load-reserve. */
static void quiet_ppu_attach(uint32_t ea)
{
    const uint32_t v = (ea >> 7) + 1u, old = t_cohv_sec.quiet_ppu_line;
    if (old == v) return;
    M_ATTACH(ea,1,1);
    if (old) M_ATTACH((old-1u)<<7,1,-1);
    quiet_attach(ea);
    t_cohv_sec.quiet_ppu_line = v;
    if (old) quiet_detach((old - 1u) << 7);
}

/* ---- demotion (5.5) -------------------------------------------------------- */
static int quiet_demote(uint32_t l)
{
    const uint32_t ea = l << 7;
    uint32_t i;
    if (cohv_section_index(ea, &i) || !spu_cohv_try_lock(ea)) return 0;
    quiet_census* c = quiet_census_of(l);
    if (!quiet_proto(l, __ATOMIC_RELAXED) ||
        (__atomic_load_n(spu_cohv_word(ea), __ATOMIC_RELAXED) & SPU_COHV_WAITERS) ||
        __atomic_load_n(&c->holders, __ATOMIC_SEQ_CST)) {
        spu_cohv_unlock_unchanged(ea);
        return !quiet_proto(l, __ATOMIC_RELAXED);
    }
    QUIET_DELAY(QUIET_SITE_DEMOTE);
    __atomic_fetch_and(&s_proto_bitmap[l >> 3], (unsigned char)~(1u << (l & 7)), __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    int plain = 1;
#if COH_QUIET_MUTANT != 3
    if (__atomic_load_n(&c->holders, __ATOMIC_SEQ_CST)) {
        /* An attach raced us and may have seen the bit still set: the line
         * goes back to protocol mode before we let go of it. */
        quiet_set_and_drain(l);
        plain = 0;
    }
#endif
    if (plain) {
        __atomic_store_n(&c->demoted_at, quiet_now_ms(), __ATOMIC_RELAXED);
        __atomic_fetch_add(&s_quiet_demotions, 1ull, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s_quiet_plain_lines, 1ll, __ATOMIC_RELAXED);
        COHV_STAT(CS_DEMOTE);
    }
    spu_cohv_unlock_unchanged(ea);
    return plain;
}


static __attribute__((noinline)) void quiet_consider_slow(uint32_t l)
{
    quiet_census* c = quiet_census_of(l);
    const uint32_t level = __atomic_load_n(&c->level, __ATOMIC_RELAXED);
    if (level >= 7u) return;
    const uint32_t since = __atomic_load_n(&c->quiet_since, __ATOMIC_RELAXED);
    if (quiet_now_ms() - since < (32u << level)) return;
    (void)quiet_demote(l);
}

/* After a protocol-path PPU or host access to l: try a demotion now and then
 * when nothing holds the line. */
static inline void quiet_consider(uint32_t l)
{
    if (!quiet_on() || __atomic_load_n(&quiet_census_of(l)->holders, __ATOMIC_RELAXED)) return;
    if ((++t_cohv_sec.quiet_tick & 15u) != 0) return;
    quiet_consider_slow(l);
}

/* ---- plain-mode accesses (5.1, 5.2) ---------------------------------------- */
static inline int quiet_narrow(uint32_t ea, uint32_t n)
{
    return (n == 1u || n == 2u || n == 4u || n == 8u) && !(ea & (n - 1u));
}

static inline void quiet_store_value(void* dst, const void* src, uint32_t n)
{
    switch (n) {
    case 1:  { uint8_t v;  memcpy(&v, src, 1); __atomic_store_n((uint8_t*)dst, v, __ATOMIC_RELAXED); break; }
    case 2:  { uint16_t v; memcpy(&v, src, 2); __atomic_store_n((uint16_t*)dst, v, __ATOMIC_RELAXED); break; }
    case 4:  { uint32_t v; memcpy(&v, src, 4); __atomic_store_n((uint32_t*)dst, v, __ATOMIC_RELAXED); break; }
    default: { uint64_t v; memcpy(&v, src, 8); __atomic_store_n((uint64_t*)dst, v, __ATOMIC_RELAXED); break; }
    }
}

static inline void quiet_load_value(const void* src, void* dst, uint32_t n)
{
    switch (n) {
    case 1:  { const uint8_t v  = __atomic_load_n((const uint8_t*)src, __ATOMIC_RELAXED);  memcpy(dst, &v, 1); break; }
    case 2:  { const uint16_t v = __atomic_load_n((const uint16_t*)src, __ATOMIC_RELAXED); memcpy(dst, &v, 2); break; }
    case 4:  { const uint32_t v = __atomic_load_n((const uint32_t*)src, __ATOMIC_RELAXED); memcpy(dst, &v, 4); break; }
    default: { const uint64_t v = __atomic_load_n((const uint64_t*)src, __ATOMIC_RELAXED); memcpy(dst, &v, 8); break; }
    }
}

/* One aligned value, plainly if the line is in plain mode. 1 = stored. */
static inline int quiet_try_store(uint32_t ea, void* dst, const void* src, uint32_t n)
{
    if (!quiet_narrow(ea, n) || __atomic_load_n(&g_spu_cohv_old_ppu_resv, __ATOMIC_RELAXED)) return 0;
    uint32_t* slot = quiet_begin(ea >> 7);
    if (!slot) return 0;
    QUIET_DELAY(QUIET_SITE_STORE);
    quiet_store_value(dst, src, n);
    quiet_end(slot);
    COHV_STAT(CS_QUIET_ST);
    return 1;
}

/* One aligned value, plainly if the line is in plain mode. 1 = loaded. */
static inline int quiet_try_load(uint32_t ea, const void* src, void* dst, uint32_t n)
{
    if (!quiet_narrow(ea, n)) return 0;
#if COH_QUIET_MUTANT != 5
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
    if (quiet_proto(ea >> 7, __ATOMIC_RELAXED)) return 0;
    quiet_load_value(src, dst, n);
    COHV_STAT(CS_QUIET_LD);
    return 1;
}

/* An access wider than one value to a routed line: protocol mode first (I4). */
static inline void quiet_widen(uint32_t ea)
{
#if COH_QUIET_MUTANT == 6
    (void)ea;
#else
    if (!quiet_proto(ea >> 7, __ATOMIC_RELAXED)) quiet_promote(ea, QUIET_WHY_WIDE);
#endif
}

/* ---- entry points ---------------------------------------------------------- */
int spu_coh_quiet_mode(void) { return quiet_on(); }

int spu_coh_quiet_store(uint32_t ea, void* dst, const void* src, unsigned n)
{
    if (!quiet_on() || t_cohv_sec.active) return 0;
    return quiet_try_store(ea, dst, src, n);
}

static int quiet_choose(int mode)
{
    if (mode == 2 && !quiet_heavy_barrier_setup()) {
#if defined(__APPLE__)
        fprintf(stderr, "[spu-coh] quiet lines: mode 2 unavailable on macOS, using mode 1\n");
#else
        fprintf(stderr, "[spu-coh] quiet lines: mode 2 unavailable (membarrier), using mode 1\n");
#endif
        mode = 1;
    }
    return mode == 1 || mode == 2 ? mode : 0;
}

int spu_coh_quiet_force(int mode)
{
    const int m = cohv_on() ? quiet_choose(mode) : 0;
    __atomic_store_n(&s_quiet_mode, m, __ATOMIC_SEQ_CST);
    return m;
}

static void quiet_init_from_env(void)
{
    const char* e = getenv("PS3RECOMP_COH_QUIET_LINES");
    if (!e || !*e || !strcmp(e, "0")) return;
    if (!cohv_on()) {
        fprintf(stderr, "[spu-coh] PS3RECOMP_COH_QUIET_LINES needs PS3RECOMP_COH_VERSIONS=1: off\n");
        return;
    }
    const int m = quiet_choose(atoi(e));
    __atomic_store_n(&s_quiet_mode, m, __ATOMIC_SEQ_CST);
    if (m) fprintf(stderr, "[spu-coh] quiet lines on (mode %d)\n", m);
    else fprintf(stderr, "[spu-coh] PS3RECOMP_COH_QUIET_LINES=%s not understood (1 or 2): off\n", e);
    fflush(stderr);
}

int spu_coh_quiet_force_demote(uint32_t ea)
{
    if (!quiet_on() || !spu_coh_is_reserved(ea)) return 0;
    return quiet_demote(ea >> 7);
}

int spu_coh_quiet_is_plain(uint32_t ea) { return !quiet_proto(ea >> 7, __ATOMIC_SEQ_CST); }
uint32_t spu_coh_quiet_holders(uint32_t ea) { return __atomic_load_n(&quiet_census_of(ea >> 7)->holders, __ATOMIC_SEQ_CST); }
unsigned long long spu_coh_quiet_promotions(void) { return __atomic_load_n(&s_quiet_promotions, __ATOMIC_RELAXED); }
unsigned long long spu_coh_quiet_demotions(void) { return __atomic_load_n(&s_quiet_demotions, __ATOMIC_RELAXED); }
