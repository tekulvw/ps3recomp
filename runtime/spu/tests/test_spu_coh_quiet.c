/*
 * Quiet coherence lines (PS3RECOMP_COH_QUIET_LINES, docs/COH_QUIET_LINES.md),
 * through the version-counter operations the runtime's call sites use
 * (g_spu_coh_ops), the plain-store entry point and the PPU load path.
 * Synthetic.
 *
 * 1. Rules, one step at a time: what attaches, what promotes, when a line may
 *    be demoted, and that a store to a held line still costs the holder its
 *    reservation (same value included).
 * 2. Store against reservation: SPU GETLLAR/PUTLLC increments, PPU
 *    load-reserve/store-conditional increments and PPU plain stores on one
 *    line, while another thread demotes the line whenever nothing holds it
 *    and the SPU contexts keep detaching. Every increment must be kept and no
 *    commit may write a plain store back over.
 * 3. A store that completes after a GETLLAR's snapshot costs that reservation
 *    (the SPU sees the loss when it looks), with the line demoted in between.
 * 4. Wide against narrow: whole-line writes (PUTLLUC and 128-byte DMA-style
 *    writes) of an increasing pattern, copied first word last, against PPU
 *    loads -- one-value loads must never see a later word older than an
 *    earlier one, 16-byte loads never two patterns -- with the line demoted
 *    whenever possible.
 *
 * Each runs in mode 1 and mode 2 (mode 2 runs as mode 1 where the host has no
 * process-wide barrier; the test prints the mode it got).
 *
 * Build (COH_QUIET_TEST_DELAY widens the race windows; add -DCOH_QUIET_MUTANT=n
 * to check that a broken rule is caught, tools/test_coh_quiet_mutants.py):
 *   cc -std=gnu17 -O2 -pthread -DCOH_QUIET_TEST_DELAY -I include -I runtime/spu \
 *      -o /tmp/test_spu_coh_quiet runtime/spu/tests/test_spu_coh_quiet.c \
 *      runtime/spu/spu_coherency.c
 * Run: test_spu_coh_quiet [iteration multiplier=1]
 * Exit code 0 if all passed.
 */
#include "spu_coherency.h"
#include "spu_coh_version.h"
#include "spu_coh_ops.h"
#include "spu_coh_quiet.h"
#include "spu_coh_section.h"
#include "spu_ppu_read.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void spu_ch_wake(spu_context* ctx) { (void)ctx; }
static _Alignas(4096) uint8_t s_guest[1u << 20];
uint8_t* vm_base = s_guest;
uint32_t ppu_vm_size = sizeof(s_guest);
static inline uint8_t* host(uint32_t ea) { return vm_base + ea; }

/* The windows the protocol closes, widened (COH_QUIET_TEST_DELAY). */
#ifdef COH_QUIET_TEST_DELAY
void coh_quiet_test_delay(int site)
{
    static _Thread_local uint32_t x = 0x9E3779B9u;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    if ((x & 7u) != 0) return;
    static volatile unsigned sink; (void)sink;
    for (unsigned n = (x >> 8) & (site == 1 ? 4095u : 1023u); n; n--) sink = n;
}
#endif

static int g_pass, g_fail;
static const char* g_current = "(none)";
#define TEST(name) g_current = (name)
#define CHECK(cond) do {                                                     \
    if (cond) __atomic_fetch_add(&g_pass, 1, __ATOMIC_RELAXED);              \
    else { __atomic_fetch_add(&g_fail, 1, __ATOMIC_RELAXED);                 \
           fprintf(stderr, "FAIL: %s\n  at %s:%d: %s\n", g_current,           \
                   __FILE__, __LINE__, #cond); }                             \
} while (0)

static const spu_coh_ops* ops(void) { return g_spu_coh_ops; }

static uint64_t ld64(uint32_t ea)
{
    uint64_t v;
    (void)ps3_spu_ppu_read_copy(ea, host(ea), &v, 8);
    return v;
}
static void st64(uint32_t ea, uint64_t v)
{
    if (!spu_coh_quiet_store(ea, host(ea), &v, 8)) ops()->write(ea, host(ea), &v, 8, NULL);
}

/* ---- 1. rules ---------------------------------------------------------------- */
static spu_context g_r;
static uint32_t g_woke;
static void woke(void* p) { (void)p; __atomic_fetch_add(&g_woke, 1u, __ATOMIC_RELAXED); }

static void rules(uint32_t base)
{
    const uint32_t L = base, M = base + 0x1000u, N = base + 0x2000u;
    uint8_t ls[128];
    spu_context_init(&g_r, 0);

    TEST("a reserved line is in protocol mode and counted");
    ops()->getllar(&g_r, L, host(L), ls);
    CHECK(!spu_coh_quiet_is_plain(L));
    CHECK(spu_coh_quiet_holders(L) >= 1);
    CHECK(!spu_coh_quiet_force_demote(L));
    uint64_t v = 7;
    CHECK(!spu_coh_quiet_store(L + 8, host(L + 8), &v, 8));

    TEST("a same-value store to a held line still loses the reservation");
    memcpy(&v, host(L + 16), 8);
    st64(L + 16, v);
    CHECK(ops()->settle(&g_r) == 1);
    CHECK((g_r.event_status & SPU_EVENT_LR) != 0);
    g_r.event_status = 0;

    TEST("unregister detaches; then the line can be demoted and stored plainly");
    spu_coh_unregister(&g_r);
    CHECK(spu_coh_quiet_holders(L) == 0);
    CHECK(spu_coh_quiet_force_demote(L));
    CHECK(spu_coh_quiet_is_plain(L));
    v = 0x1122334455667788ull;
    CHECK(spu_coh_quiet_store(L + 8, host(L + 8), &v, 8));
    CHECK(ld64(L + 8) == v);
    uint32_t w32 = 0xAABBCCDDu, r32 = 0;
    CHECK(spu_coh_quiet_store(L + 4, host(L + 4), &w32, 4));
    CHECK(ps3_spu_ppu_read_copy(L + 4, host(L + 4), &r32, 4) == 0 && r32 == w32);
    CHECK(spu_coh_quiet_is_plain(L));   /* one-value accesses do not promote */
    CHECK(!spu_coh_quiet_store(L + 3, host(L + 3), &w32, 4));   /* misaligned: protocol */

    TEST("a GETLLAR of a plain-mode line promotes it before reading it");
    const unsigned long long p0 = spu_coh_quiet_promotions();
    spu_context_init(&g_r, 0);
    ops()->getllar(&g_r, L, host(L), ls);
    CHECK(!spu_coh_quiet_is_plain(L));
    CHECK(spu_coh_quiet_promotions() == p0 + 1);
    CHECK(memcmp(ls + 8, &v, 8) == 0);
    CHECK(ops()->putllc(&g_r, L, host(L), ls) == 1);
    CHECK(!spu_coh_quiet_force_demote(L));   /* still attached after PUTLLC */

    TEST("four attachments per context; a fifth GETLLAR releases the oldest");
    for (uint32_t i = 1; i <= 4; i++) ops()->getllar(&g_r, L + i * 0x100u, host(L + i * 0x100u), ls);
    CHECK(spu_coh_quiet_holders(L) == 0);   /* L was the oldest */
    CHECK(spu_coh_quiet_force_demote(L));
    spu_coh_unregister(&g_r);

    TEST("a PPU load-reserve attaches its line until the thread reserves another");
    uint64_t raw;
    CHECK(spu_coh_quiet_force_demote(M) || !spu_coh_is_reserved(M));
    uint32_t cnt = ops()->load_reserve(M, host(M), 8, &raw);
    CHECK(!spu_coh_quiet_is_plain(M) && spu_coh_quiet_holders(M) == 1);
    CHECK(!spu_coh_quiet_force_demote(M));
    CHECK(ops()->store_conditional(M, host(M), 8, cnt, raw, raw + 1) == 1);
    CHECK(spu_coh_quiet_holders(M) == 1);
    (void)ops()->load_reserve(N, host(N), 4, &raw);
    CHECK(spu_coh_quiet_holders(M) == 0);
    CHECK(spu_coh_quiet_force_demote(M));

    TEST("a store-conditional fails after a plain-mode store? no: a held line is never plain");
    cnt = ops()->load_reserve(M, host(M), 8, &raw);
    v = raw + 5;
    CHECK(!spu_coh_quiet_store(M, host(M), &v, 8));
    ops()->write(M, host(M), &v, 8, NULL);
    CHECK(ops()->store_conditional(M, host(M), 8, cnt, raw, raw + 1) == 0);
    (void)ops()->load_reserve(N, host(N), 4, &raw);

    TEST("a watch attaches its line; removing it detaches");
    spu_coh_watch w;
    spu_coh_watch_add(&w, M, woke, NULL);
    CHECK(!spu_coh_quiet_is_plain(M) && spu_coh_quiet_holders(M) == 1);
    CHECK(!spu_coh_quiet_force_demote(M));
    st64(M + 8, 1);
    CHECK(__atomic_load_n(&g_woke, __ATOMIC_RELAXED) >= 1);
    spu_coh_watch_remove(&w);
    CHECK(spu_coh_quiet_holders(M) == 0);
    CHECK(spu_coh_quiet_force_demote(M));

    TEST("wide accesses promote: 16-byte load, PUTLLUC, 128-byte write, host section");
    uint8_t q[16];
    CHECK(ps3_spu_ppu_read_copy(M + 16, host(M + 16), q, 16) == 0);
    CHECK(!spu_coh_quiet_is_plain(M));
    CHECK(spu_coh_quiet_force_demote(M));
    memset(ls, 0x5A, sizeof ls);
    spu_context_init(&g_r, 0);
    ops()->putlluc(&g_r, M, host(M), ls);
    CHECK(!spu_coh_quiet_is_plain(M) && host(M)[77] == 0x5A);
    CHECK(spu_coh_quiet_force_demote(M));
    memset(ls, 0x6B, sizeof ls);
    ops()->write(M, host(M), ls, 128, NULL);
    CHECK(!spu_coh_quiet_is_plain(M) && host(M)[77] == 0x6B);
    CHECK(spu_coh_quiet_force_demote(M));
    spu_coh_write_begin(M, 8);
    CHECK(!spu_coh_quiet_is_plain(M));
    spu_coh_write_end();
    CHECK(spu_coh_quiet_force_demote(M));
    v = 9;
    ops()->write(M + 8, host(M + 8), &v, 8, NULL);   /* one value: stays plain */
    CHECK(spu_coh_quiet_is_plain(M));
    spu_coh_unregister(&g_r);
}

/* ---- 2. store against reservation ------------------------------------------- */
enum { NSPU = 2 };
static spu_context g_spu[NSPU];
static uint32_t g_line, g_scratch;
static unsigned g_spu_iters, g_ppu_iters, g_stores;
static atomic_int g_go, g_stop;
static atomic_uint g_rollbacks, g_backwards, g_demotes;

static void wait_go(void) { while (!atomic_load_explicit(&g_go, memory_order_acquire)) { } }
/* A pause the compiler cannot drop. */
static void spin(unsigned n) { static volatile unsigned sink; (void)sink; for (; n; n--) sink = n; }

static void* spu_thread(void* arg)
{
    spu_context* c = (spu_context*)arg;
    uint8_t ls[128];
    uint64_t seen = 0;
    wait_go();
    for (unsigned i = 0; i < g_spu_iters; i++) {
        for (;;) {
            ops()->getllar(c, g_line, host(g_line), ls);
            uint64_t n, s;
            memcpy(&s, ls + 64, 8);
            if (s < seen) atomic_fetch_add(&g_backwards, 1);
            seen = s;
            memcpy(&n, ls, 8); n++; memcpy(ls, &n, 8);
            if (ops()->putllc(c, g_line, host(g_line), ls)) break;
        }
        /* detach and stay away a while, so the line can go quiet */
        spu_coh_unregister(c);
        spin((i * 2654435761u) >> 15);
    }
    spu_coh_unregister(c);
    return NULL;
}

static void* ppu_sc_thread(void* arg)
{
    (void)arg;
    wait_go();
    for (unsigned i = 0; i < g_ppu_iters; i++) {
        for (;;) {
            uint64_t raw;
            const uint32_t cnt = ops()->load_reserve(g_line + 8, host(g_line + 8), 8, &raw);
            if (ops()->store_conditional(g_line + 8, host(g_line + 8), 8, cnt, raw, raw + 1)) break;
        }
        uint64_t raw;
        (void)ops()->load_reserve(g_scratch, host(g_scratch), 8, &raw);   /* detach the line */
        spin((i * 2246822519u) >> 15);
    }
    uint64_t raw;
    (void)ops()->load_reserve(g_scratch, host(g_scratch), 8, &raw);
    return NULL;
}

static void* ppu_store_thread(void* arg)
{
    (void)arg;
    wait_go();
    for (uint64_t v = 1; v <= g_stores; v++) {
        if (ld64(g_line + 64) != v - 1) atomic_fetch_add(&g_rollbacks, 1);
        st64(g_line + 64, v);
        spin((unsigned)(v * 40503u) & 4095u);
    }
    return NULL;
}

/* Mark a line before anything races on it, as a game's first GETLLAR does: a
 * store racing a line's very first mark is the first-mark window, which the
 * scheme leaves as it was (docs/COH_QUIET_LINES.md, 6). */
static void premark(uint32_t line)
{
    uint8_t ls[128];
    static spu_context m;
    spu_context_init(&m, 9);
    ops()->getllar(&m, line, host(line), ls);
    spu_coh_unregister(&m);
}

static void* demote_thread(void* arg)
{
    (void)arg;
    wait_go();
    unsigned long zero_h = 0, tries = 0;
    while (!atomic_load_explicit(&g_stop, memory_order_acquire)) {
        const uint32_t l = *(uint32_t*)arg ? *(uint32_t*)arg : g_line;
        tries++; if (!spu_coh_quiet_holders(l)) zero_h++;
        if (spu_coh_quiet_force_demote(l)) atomic_fetch_add(&g_demotes, 1);
    }
    if (getenv("QDBG")) fprintf(stderr, "demoter: tries %lu zero-holders %lu\n", tries, zero_h);
    return NULL;
}

static void store_race(int mode, uint32_t line, unsigned mult)
{
    g_line = line; g_scratch = line + 0x8000u;
    memset(host(line), 0, 128);
    premark(line);
    g_spu_iters = 15000u * mult; g_ppu_iters = 15000u * mult; g_stores = 40000u * mult;
    atomic_store(&g_go, 0); atomic_store(&g_stop, 0);
    atomic_store(&g_rollbacks, 0); atomic_store(&g_backwards, 0); atomic_store(&g_demotes, 0);
    const unsigned long long p0 = spu_coh_quiet_promotions(), d0 = spu_coh_quiet_demotions();
    static uint32_t zero = 0;
    pthread_t t[NSPU + 3];
    for (unsigned i = 0; i < NSPU; i++) { spu_context_init(&g_spu[i], i); pthread_create(&t[i], NULL, spu_thread, &g_spu[i]); }
    pthread_create(&t[NSPU], NULL, ppu_sc_thread, NULL);
    pthread_create(&t[NSPU + 1], NULL, ppu_store_thread, NULL);
    pthread_create(&t[NSPU + 2], NULL, demote_thread, &zero);
    atomic_store_explicit(&g_go, 1, memory_order_release);
    for (unsigned i = 0; i < NSPU + 2; i++) pthread_join(t[i], NULL);
    atomic_store_explicit(&g_stop, 1, memory_order_release);
    pthread_join(t[NSPU + 2], NULL);

    uint64_t w0, w8, w64;
    memcpy(&w0, host(line), 8); memcpy(&w8, host(line + 8), 8); memcpy(&w64, host(line + 64), 8);
    char name[128];
    snprintf(name, sizeof name, "mode %d store race: every PUTLLC increment kept", mode); TEST(name);
    CHECK(w0 == (uint64_t)NSPU * g_spu_iters);
    snprintf(name, sizeof name, "mode %d store race: every store-conditional increment kept", mode); TEST(name);
    CHECK(w8 == g_ppu_iters);
    snprintf(name, sizeof name, "mode %d store race: no commit writes a plain store back over", mode); TEST(name);
    CHECK(atomic_load(&g_rollbacks) == 0);
    CHECK(atomic_load(&g_backwards) == 0);
    CHECK(w64 == g_stores);
    snprintf(name, sizeof name, "mode %d store race: the line went quiet and came back", mode); TEST(name);
    const unsigned long long dem = spu_coh_quiet_demotions() - d0, pro = spu_coh_quiet_promotions() - p0;
    CHECK(dem > 100 && pro > 100);
    printf("mode %d store race: %llu demotions, %llu promotions, rollbacks %u, backwards %u\n", mode,
           dem, pro, atomic_load(&g_rollbacks), atomic_load(&g_backwards));
}

/* ---- 3. a store after the snapshot costs the reservation ------------------- */
static atomic_ullong g_published;   /* the storer's last completed value (unmarked memory) */
static atomic_uint g_missed, g_checked;
static atomic_int g_sdone;

static void* lr_storer(void* arg)
{
    (void)arg;
    wait_go();
    /* until the main thread has seen enough checks and demotions */
    for (uint64_t v = 1; !atomic_load_explicit(&g_sdone, memory_order_acquire); v++) {
        st64(g_line + 64, v);
        atomic_store_explicit(&g_published, v, memory_order_release);
        spin((unsigned)(v * 40503u) & 1023u);
    }
    return NULL;
}

static void* lr_spu(void* arg)
{
    spu_context* c = (spu_context*)arg;
    uint8_t ls[128];
    wait_go();
    for (unsigned i = 0; !atomic_load_explicit(&g_sdone, memory_order_acquire); i++) {
        ops()->getllar(c, g_line, host(g_line), ls);
        uint64_t s;
        memcpy(&s, ls + 64, 8);
        /* wait until a store newer than the snapshot has completed */
        while (atomic_load_explicit(&g_published, memory_order_acquire) <= s &&
               !atomic_load_explicit(&g_sdone, memory_order_acquire)) { }
        if (atomic_load_explicit(&g_published, memory_order_acquire) > s) {
            atomic_fetch_add(&g_checked, 1);
            if (!ops()->settle(c)) atomic_fetch_add(&g_missed, 1);
        }
        c->event_status = 0;
        spu_coh_unregister(c);
        spin((i * 2654435761u) >> 15);   /* away: the line can go quiet */
    }
    spu_coh_unregister(c);
    return NULL;
}

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static void lr_race(int mode, uint32_t line, unsigned mult)
{
    g_line = line;
    memset(host(line), 0, 128);
    premark(line);
    atomic_store(&g_go, 0); atomic_store(&g_stop, 0); atomic_store(&g_sdone, 0);
    atomic_store(&g_published, 0); atomic_store(&g_missed, 0); atomic_store(&g_checked, 0);
    const unsigned long long d0 = spu_coh_quiet_demotions();
    static uint32_t zero = 0;
    pthread_t t[NSPU + 2];
    for (unsigned i = 0; i < NSPU; i++) { spu_context_init(&g_spu[i], i); pthread_create(&t[i], NULL, lr_spu, &g_spu[i]); }
    pthread_create(&t[NSPU], NULL, lr_storer, NULL);
    pthread_create(&t[NSPU + 1], NULL, demote_thread, &zero);
    atomic_store_explicit(&g_go, 1, memory_order_release);
    /* Run until the race has covered enough ground (a loaded host gets there
     * slower; mode 2's promotions are system calls), at most 20 s. */
    const double t0 = now_s();
    while (now_s() - t0 < 20.0 &&
           (atomic_load(&g_checked) < 1000u * mult || spu_coh_quiet_demotions() - d0 < 200u * mult)) {
        struct timespec ms = {0, 10000000};
        nanosleep(&ms, NULL);
    }
    atomic_store_explicit(&g_sdone, 1, memory_order_release);
    for (unsigned i = 0; i < NSPU + 1; i++) pthread_join(t[i], NULL);
    atomic_store_explicit(&g_stop, 1, memory_order_release);
    pthread_join(t[NSPU + 1], NULL);
    char name[128];
    snprintf(name, sizeof name, "mode %d LR race: every store after a snapshot loses the reservation", mode); TEST(name);
    CHECK(atomic_load(&g_missed) == 0);
    snprintf(name, sizeof name, "mode %d LR race: the race covered checks and demotions", mode); TEST(name);
    CHECK(atomic_load(&g_checked) >= 100);
    const unsigned long long dem = spu_coh_quiet_demotions() - d0;
    CHECK(dem >= 20);
    printf("mode %d LR race: %u checked, %u missed, %llu demotions\n", mode, atomic_load(&g_checked),
           atomic_load(&g_missed), dem);
}

/* ---- 4. wide against narrow ------------------------------------------------- */
static uint32_t g_wline;
static unsigned g_patterns;
static atomic_uint g_torn16, g_order;
static atomic_int g_wdone, g_wstop;

static void* wide_writer(void* arg)
{
    (void)arg;
    static spu_context c;
    spu_context_init(&c, 7);
    uint64_t pat[16];
    wait_go();
    /* until the main thread has seen enough patterns and demotions */
    for (uint64_t p = 1; !atomic_load_explicit(&g_wstop, memory_order_acquire) || p <= g_patterns; p++) {
        for (unsigned i = 0; i < 16; i++) pat[i] = p;
        if (p & 1) ops()->putlluc(&c, g_wline, host(g_wline), pat);
        else ops()->write(g_wline, host(g_wline), pat, 128, NULL);   /* first word last as well */
        spin((unsigned)(p * 40503u) & 2047u);   /* gaps in which the line can go quiet */
    }
    atomic_store_explicit(&g_wdone, 1, memory_order_release);
    return NULL;
}

static void* narrow_reader(void* arg)
{
    (void)arg;
    wait_go();
    while (!atomic_load_explicit(&g_wdone, memory_order_acquire)) {
        /* words 1..15 are copied before word 0, in increasing order */
        const uint64_t a = ld64(g_wline + 8), b = ld64(g_wline + 120);
        if (b < a) atomic_fetch_add(&g_order, 1);
        uint64_t q[2];
        (void)ps3_spu_ppu_read_copy(g_wline + 32, host(g_wline + 32), q, 16);
        if (q[0] != q[1]) atomic_fetch_add(&g_torn16, 1);
    }
    return NULL;
}

static void wide_race(int mode, uint32_t line, unsigned mult)
{
    g_wline = line;
    memset(host(line), 0, 128);
    ops()->write(line, host(line), host(line), 8, NULL);   /* mark (routes the line) */
    { uint8_t ls[128]; static spu_context m; spu_context_init(&m, 9);
      ops()->getllar(&m, line, host(line), ls); spu_coh_unregister(&m); }
    g_patterns = 5000u * mult;   /* at least; then until the coverage below */
    const unsigned long long p0 = spu_coh_quiet_promotions(), d0 = spu_coh_quiet_demotions();
    atomic_store(&g_go, 0); atomic_store(&g_stop, 0); atomic_store(&g_wdone, 0); atomic_store(&g_wstop, 0);
    atomic_store(&g_torn16, 0); atomic_store(&g_order, 0); atomic_store(&g_demotes, 0);
    pthread_t w, r[2], d;
    pthread_create(&w, NULL, wide_writer, NULL);
    pthread_create(&r[0], NULL, narrow_reader, NULL);
    pthread_create(&r[1], NULL, narrow_reader, NULL);
    pthread_create(&d, NULL, demote_thread, &g_wline);
    atomic_store_explicit(&g_go, 1, memory_order_release);
    const double t0 = now_s();
    while (now_s() - t0 < 20.0 && (spu_coh_quiet_demotions() - d0 < 300u * mult || spu_coh_quiet_promotions() - p0 < 300u * mult)) {
        struct timespec ms = {0, 10000000};
        nanosleep(&ms, NULL);
    }
    atomic_store_explicit(&g_wstop, 1, memory_order_release);
    pthread_join(w, NULL); pthread_join(r[0], NULL); pthread_join(r[1], NULL);
    atomic_store_explicit(&g_stop, 1, memory_order_release);
    pthread_join(d, NULL);
    char name[128];
    snprintf(name, sizeof name, "mode %d wide race: no 16-byte load sees two patterns", mode); TEST(name);
    CHECK(atomic_load(&g_torn16) == 0);
    snprintf(name, sizeof name, "mode %d wide race: no later word older than an earlier one", mode); TEST(name);
    CHECK(atomic_load(&g_order) == 0);
    snprintf(name, sizeof name, "mode %d wide race: the line went quiet", mode); TEST(name);
    const unsigned long long dem = spu_coh_quiet_demotions() - d0, pro = spu_coh_quiet_promotions() - p0;
    CHECK(dem >= 50 && pro >= 50);
    printf("mode %d wide race: %llu demotions, %llu promotions, torn16 %u, order %u\n", mode, dem, pro,
           atomic_load(&g_torn16), atomic_load(&g_order));
}

int main(int argc, char** argv)
{
    const unsigned mult = argc > 1 && atoi(argv[1]) > 0 ? (unsigned)atoi(argv[1]) : 1u;
    spu_coh_versions_install(1);
    for (int want = 1; want <= 2; want++) {
        const int mode = spu_coh_quiet_force(want);
        printf("--- requested mode %d, running mode %d\n", want, mode);
        TEST("the mode is on");
        CHECK(mode == want || (want == 2 && mode == 1));
        const uint32_t base = 0x00010000u + (uint32_t)want * 0x00040000u;
        rules(base);
        store_race(mode, base + 0x10000u, mult);
        lr_race(mode, base + 0x30000u, mult);   /* not the store race's scratch line */
        wide_race(mode, base + 0x20000u, mult);
    }
    spu_coh_quiet_force(0);
    printf("\nquiet coherence line tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
