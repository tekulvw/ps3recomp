#include "spu_atomic_observe.h"
uint64_t g_spu_atomic_observe_state;
/*
 * ps3recomp - PPU <-> SPU lock-line coherence
 *
 * See spu_coherency.h for what this is for. The state here is deliberately
 * plain: a bit per 128-byte line, a small table of the SPU contexts that have
 * ever reserved one, and the lock-line lock. Everything that WRITES it runs
 * with the lock-line lock held (the SPU's GETLLAR, the PPU's coherent store),
 * so the read-modify-write on a shared bitmap byte is serialized. Only
 * spu_coh_is_reserved reads without the lock, which is the entire point: it is
 * on every PPU store.
 */

#include <stdlib.h>
#include <string.h>
#include "spu_coherency.h"

#include <stdint.h>
#include <stdio.h>
#include "ps3emu/log_first.h"
#include "spu_coh_version.h"
#include "spu_coh_ops.h"
#include "spu_line_store.h"
#include "spu_ppu_read.h"
#include "spu_coh_quiet.h"
#include <errno.h>

/* PS3RECOMP_COH_VERSIONS: the version counter scheme's side of the entry points
 * below (defined at the end of this file). */
static void cohv_notify(uint32_t ea);
#include "spu_marked.h"
#if PS3RECOMP_MARKED_STATS
#include "spu_marked.inc"
#define M_ORIGIN_ARGS , unsigned kind, const spu_context* context
#define M_ORIGIN(k,c) , k,c
#else
#define M_ORIGIN_ARGS
#define M_ORIGIN(k,c)
#define M_ATTACH(ea,i,d) ((void)0)
#endif
static void cohv_mark(uint32_t ea M_ORIGIN_ARGS);
static inline int cohv_on(void) { return g_spu_coh_ops != 0; }
/* PS3RECOMP_COH_QUIET_LINES (spu_coh_quiet.inc, included below). */
static inline int quiet_on(void);
static void quiet_attach(uint32_t ea);
static void quiet_detach(uint32_t ea);
static void quiet_spu_detach_all(spu_context* ctx);
static void quiet_first_mark(uint32_t l);

#ifdef __cplusplus
extern "C" {
#endif

/* ===========================================================================
 * The lock-line lock
 *
 * Moved here from spu_channels.c, where it was a file-static and so could
 * serialize SPU against SPU but not SPU against PPU -- which left the PPU free
 * to write a line in the middle of a PUTLLC's compare-and-commit. Same
 * exclusion semantics, now shared. MSVC uses a bounded polite spin loop;
 * POSIX uses a mutex so a descheduled owner does not make every waiter spin.
 * ===========================================================================*/
static SPU_THREAD_LOCAL int t_lockline_owned;
#if defined(_MSC_VER)
#include <intrin.h>
#include <windows.h>   /* SwitchToThread */
static volatile long g_lockline = 0;
/* Test-and-test-and-set: spin on a plain read (no cache-line ping-pong) with a
 * pause, and yield after a long wait. The bare exchange loop let GH3's four
 * idle job-policy pollers saturate the line and delay every other SPU atomic
 * -- FMOD's mixer task among them, 25-40 ms at a time. */
void spu_lockline_lock(void)
{
    unsigned spins = 0;
    while (_InterlockedExchange(&g_lockline, 1)) {
        do {
            _mm_pause();
            if (++spins >= 4096) { spins = 0; SwitchToThread(); }
        } while (g_lockline);
    }
    t_lockline_owned=1;
}
void spu_lockline_unlock(void) { t_lockline_owned=0; _InterlockedExchange(&g_lockline, 0); }
#elif defined(_WIN32)
/* Retain the existing non-MSVC Windows path without a pthread dependency. */
#include <stdatomic.h>
static atomic_flag g_lockline = ATOMIC_FLAG_INIT;
void spu_lockline_lock(void)   { while (atomic_flag_test_and_set_explicit(&g_lockline, memory_order_acquire)) { } t_lockline_owned=1; }
void spu_lockline_unlock(void) { t_lockline_owned=0; atomic_flag_clear_explicit(&g_lockline, memory_order_release); }
#else
#include <pthread.h>
#include <time.h>
/* The owner may be descheduled or wake a host channel waiter while holding
 * this global lock. An unbounded exchange loop then consumes whole cores and
 * competes with the owner and the remaining SPU workers. Let the host park
 * contended waiters; the mutex preserves the same non-recursive exclusion and
 * acquire/release publication for every reservation and coherent store. */
static pthread_mutex_t g_lockline = PTHREAD_MUTEX_INITIALIZER;
/* Hold times are a line copy and a short list walk, far shorter than a
 * kernel park and wake, and every SPU's policy module polls through here.
 * Retry before parking; the trylocks are spaced out so the waiters do not
 * keep stealing the lock's cache line from its owner. */
static inline uint64_t spu_lockline_now_ns(void)
{
#if defined(__APPLE__)
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
#endif
}
static inline void spu_lockline_relax(void)
{
#if defined(__aarch64__)
    __asm__ __volatile__("yield");
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}
/* SPU_LOCKLINE_PROFILE=1: wait and hold time per acquiring call site (return
 * address), printed every two seconds with the image slide so the sites can
 * be symbolized offline (atos -l). Off, the lock pays one predictable branch. */
#include <stdatomic.h>
#include <time.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
typedef struct { _Atomic(uintptr_t) site; atomic_ullong n, wait_ns, hold_ns; } lockline_prof;
static lockline_prof s_llp[512];
static int s_llp_on = -1;
static __thread struct { uintptr_t site; uint64_t t; } t_llp;
static uint64_t llp_now(void) { return spu_lockline_now_ns(); }
static lockline_prof* llp_slot(uintptr_t site)
{
    for (unsigned i = (unsigned)(site >> 2) & 511u, k = 0; k < 512; ++k, i = (i + 1) & 511u) {
        uintptr_t cur = atomic_load_explicit(&s_llp[i].site, memory_order_relaxed);
        if (cur == site) return &s_llp[i];
        if (!cur && atomic_compare_exchange_strong(&s_llp[i].site, &cur, site)) return &s_llp[i];
        if (cur == site) return &s_llp[i];
    }
    return 0;
}
static void llp_report(void)
{
    static atomic_ullong next;
    uint64_t now = llp_now(), due = atomic_load(&next);
    if (now < due || !atomic_compare_exchange_strong(&next, &due, now + 2000000000ull)) return;
#if defined(__APPLE__)
    fprintf(stderr, "[lockline-prof] slide=0x%lx\n", (unsigned long)_dyld_get_image_vmaddr_slide(0));
#else
    fprintf(stderr, "[lockline-prof] slide=unavailable (not a Mach-O image)\n");
#endif
    for (unsigned i = 0; i < 512; ++i) {
        uintptr_t s = atomic_load(&s_llp[i].site);
        if (s) fprintf(stderr, "[lockline-prof] site=0x%lx n=%llu wait_us=%llu hold_us=%llu\n", (unsigned long)s,
                       atomic_load(&s_llp[i].n), atomic_load(&s_llp[i].wait_ns) / 1000, atomic_load(&s_llp[i].hold_ns) / 1000);
    }
}
static __attribute__((noinline)) void spu_lockline_lock_profiled(uintptr_t site)
{
    const uint64_t t0 = llp_now();
    if (pthread_mutex_lock(&g_lockline)) abort();
    const uint64_t t1 = llp_now();
    lockline_prof* p = llp_slot(site);
    if (p) { atomic_fetch_add_explicit(&p->n, 1, memory_order_relaxed);
             atomic_fetch_add_explicit(&p->wait_ns, t1 - t0, memory_order_relaxed); }
    t_llp.site = site; t_llp.t = t1;
}
/* Lock-policy experiment (local measurement only):
 *   SPU_LOCKLINE_MODE=spin    trylock in a bare loop, never park (upstream's
 *                             test-and-set spin on the same lock word)
 *   SPU_LOCKLINE_MODE=mutex   pthread_mutex_lock at once (park when contended)
 *   SPU_LOCKLINE_MODE=hybrid  the default below: up to 20 us of spaced
 *                             retries, then park
 *   SPU_LOCKLINE_HIST=1       log2 histograms of wait (lock call to acquire)
 *                             and hold (acquire to release) wall time, printed
 *                             every two seconds. A hold far beyond the
 *                             sub-microsecond critical sections means the
 *                             holder stopped running while it held the lock. */
static int s_llx_mode;          /* 0 hybrid, 1 spin, 2 mutex */
static int s_llx_hist;
static atomic_ullong s_llx_wait[48], s_llx_hold[48];
static __thread uint64_t t_llx_t;
static int spu_lockline_config(void)
{
    const char* m = getenv("SPU_LOCKLINE_MODE");
    s_llx_mode = m && !strcmp(m, "spin") ? 1 : m && !strcmp(m, "mutex") ? 2 : 0;
    s_llx_hist = getenv("SPU_LOCKLINE_HIST") != NULL;
    if (m || s_llx_hist) fprintf(stderr, "[lockline-hist] mode=%s hist=%d\n",
                                 s_llx_mode == 1 ? "spin" : s_llx_mode == 2 ? "mutex" : "hybrid", s_llx_hist);
    return (getenv("SPU_LOCKLINE_PROFILE") ? 1 : 0) | (m || s_llx_hist ? 2 : 0);
}
static unsigned llx_bucket(uint64_t ns) { return ns ? 64u - (unsigned)__builtin_clzll(ns) : 0u; }
static void llx_report(void)
{
    static atomic_ullong next;
    uint64_t now = llp_now(), due = atomic_load(&next);
    if (now < due || !atomic_compare_exchange_strong(&next, &due, now + 2000000000ull)) return;
    char w[1024], h[1024]; int wn = 0, hn = 0;
    for (unsigned b = 0; b < 48; ++b) {
        unsigned long long a = atomic_load(&s_llx_wait[b]), c = atomic_load(&s_llx_hold[b]);
        if (a) wn += snprintf(w + wn, sizeof w - (size_t)wn, " %u:%llu", b, a);
        if (c) hn += snprintf(h + hn, sizeof h - (size_t)hn, " %u:%llu", b, c);
    }
    fprintf(stderr, "[lockline-hist] t=%llu wait%s | hold%s\n", (unsigned long long)(now / 1000000u), w, h);
}
static void spu_lockline_lock_hybrid(void);
static __attribute__((noinline)) void spu_lockline_lock_experiment(void)
{
    const uint64_t t0 = s_llx_hist ? llp_now() : 0;
    if (s_llx_mode == 1) { while (pthread_mutex_trylock(&g_lockline)) { } }
    else if (s_llx_mode == 2) { if (pthread_mutex_lock(&g_lockline)) abort(); }
    else spu_lockline_lock_hybrid();
    if (s_llx_hist) {
        const uint64_t t1 = llp_now();
        atomic_fetch_add_explicit(&s_llx_wait[llx_bucket(t1 - t0)], 1, memory_order_relaxed);
        t_llx_t = t1;
    }
}
void spu_lockline_lock(void)
{
    /* Taken here: a cold-split profiling branch would report its own caller. */
    uintptr_t site = (uintptr_t)__builtin_return_address(0);
    __asm__ __volatile__("" : "+r"(site));
    if (__builtin_expect(s_llp_on != 0, 0)) {
        if (s_llp_on < 0) s_llp_on = spu_lockline_config();
        if (s_llp_on & 1) { spu_lockline_lock_profiled(site); t_lockline_owned=1; return; }
        if (s_llp_on & 2) { spu_lockline_lock_experiment(); t_lockline_owned=1; return; }
    }
    spu_lockline_lock_hybrid();
    t_lockline_owned=1;
}
static void spu_lockline_lock_hybrid(void)
{
    if (!pthread_mutex_trylock(&g_lockline)) return;
    /* Up to 20 us of exponentially spaced retries, then park. A yield is
     * nearly free on current cores, so a count-bounded spin gave up after
     * about a microsecond and most contended waiters paid a kernel park and
     * wake for a sub-microsecond critical section. */
    const uint64_t give_up = spu_lockline_now_ns() + 20000u;
    for (unsigned backoff = 16;; backoff = backoff < 1024u ? backoff * 2u : backoff) {
        for (unsigned i = 0; i < backoff; ++i) spu_lockline_relax();
        if (!pthread_mutex_trylock(&g_lockline)) return;
        if (spu_lockline_now_ns() >= give_up) break;
    }
    if (pthread_mutex_lock(&g_lockline)) abort();
}
void spu_lockline_unlock(void)
{
    t_lockline_owned=0;
    if (__builtin_expect(s_llp_on > 1, 0) && !(s_llp_on & 1)) {
        if (s_llx_hist) atomic_fetch_add_explicit(&s_llx_hold[llx_bucket(llp_now() - t_llx_t)], 1, memory_order_relaxed);
        if (pthread_mutex_unlock(&g_lockline)) abort();
        if (s_llx_hist) llx_report();
        return;
    }
    if (__builtin_expect(s_llp_on > 0, 0) && t_llp.site) {
        lockline_prof* p = llp_slot(t_llp.site);
        if (p) atomic_fetch_add_explicit(&p->hold_ns, llp_now() - t_llp.t, memory_order_relaxed);
        t_llp.site = 0;
        if (pthread_mutex_unlock(&g_lockline)) abort();
        llp_report();
        return;
    }
    if (pthread_mutex_unlock(&g_lockline)) abort();
}
#endif

/* ===========================================================================
 * The reserved-line bitmap
 *
 * One bit per 128-byte line over the whole 32-bit guest address space: 4 MiB of
 * zero-initialized BSS, of which only the pages around addresses an SPU has
 * actually reserved are ever touched. The reference implementation scopes its
 * bitmap to the one window a single title's SPURS structures live in; this
 * runtime hands out guest memory from several disjoint regions (the ELF image,
 * the sys_memory window at 0x40000000, the raw-SPU local-store windows), and a
 * line outside a hardcoded window would be silently non-coherent, which is the
 * failure this whole file exists to remove.
 * ===========================================================================*/
#define SPU_COH_LINE_SHIFT  7                                  /* 128-byte lines */
#define SPU_COH_LINES       (1u << (32 - SPU_COH_LINE_SHIFT))   /* 2^25 lines */
#define SPU_COH_BITMAP_SZ   (SPU_COH_LINES / 8)                 /* 4 MiB */

static unsigned char s_coh_bitmap[SPU_COH_BITMAP_SZ];
/* The subset of marked lines an SPU or a watch has ever had an interest in.
 * A line marked only because the PPU load-reserved it (spu_coh_line_epoch)
 * has no SPU reservation holder and no watch, so its notify needs only the
 * PPU-side bookkeeping. Every reservation holder's line is in here before the
 * reservation is published: the slow GETLLAR marks it under the lock, and the
 * fast GETLLAR requires it (spu_coh_reserve_fast). */
static unsigned char s_spu_bitmap[SPU_COH_BITMAP_SZ];
static int spu_coh_line_spu(uint32_t line)
{
    const uint32_t l = line >> SPU_COH_LINE_SHIFT;
    return (__atomic_load_n(&s_spu_bitmap[l >> 3], __ATOMIC_ACQUIRE) >> (l & 7)) & 1u;
}

/* PPU-only lines serialize on a per-line shard, not the lock-line lock.
 *
 * On a line the PPU load-reserved and no SPU or watch has an interest in, the
 * only transaction to protect is a PPU store-conditional's epoch check and CAS
 * against a store landing in between (the store bumps the epoch after writing).
 * Taking the process-wide lock-line lock for that made every plain PPU store to
 * such a line -- stack slots beside a lock word, refcounted fields -- contend
 * with every SPU atomic in the process. Instead:
 *  - a plain PPU store to a PPU-only line holds only the line's shard;
 *  - a PPU store-conditional holds the lock-line lock, then the shard, so it
 *    excludes the shard-only stores and every writer holding the lock-line lock;
 *  - a line gains SPU interest (spu_coh_reserve, under the lock-line lock) only
 *    while holding its shard, and a shard-only store re-checks the interest
 *    under the shard, so none is in flight on the shard path once an SPU can
 *    hold a reservation on the line.
 * A lock-line-lock writer and a shard-only store may overlap on one line: both
 * only write guest bytes and bump the epoch atomically, and the
 * store-conditional excludes both. */
#if defined(_WIN32)
#include <windows.h>
static inline void spu_coh_yield(void) { SwitchToThread(); }
#else
#include <sched.h>
static inline void spu_coh_yield(void) { sched_yield(); }
#endif
static inline void spu_coh_spin_relax(void)
{
#if defined(__aarch64__)
    __asm__ __volatile__("yield");
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(_M_ARM64)
    __yield();
#elif defined(_M_X64)
    _mm_pause();
#endif
}
#define SPU_COH_PPU_SHARDS 256u
static struct { uint32_t v; char pad[60]; } s_ppu_shard[SPU_COH_PPU_SHARDS];
static inline uint32_t* spu_coh_shard(uint32_t ea)
{
    return &s_ppu_shard[(ea >> SPU_COH_LINE_SHIFT) & (SPU_COH_PPU_SHARDS - 1u)].v;
}
void spu_coh_line_shard_lock(uint32_t ea)
{
    uint32_t* l = spu_coh_shard(ea);
    for (;;) {
        uint32_t z = 0;
        if (__atomic_compare_exchange_n(l, &z, 1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
        for (unsigned n = 0; __atomic_load_n(l, __ATOMIC_RELAXED); )
            if (++n < 256u) spu_coh_spin_relax(); else { n = 0; spu_coh_yield(); }
    }
}
void spu_coh_line_shard_unlock(uint32_t ea) { __atomic_store_n(spu_coh_shard(ea), 0u, __ATOMIC_RELEASE); }

/* PS3RECOMP_PPU_STORE_LIVE_SPU=1 (opt-in): count the SPU contexts that hold a
 * reservation on each line, so a locked write to a line no SPU holds now skips
 * the walk over every registered context.
 *
 * Off, the SPU bitmap is sticky: once any SPU has reserved a line, every later
 * write to it -- PPU stores and store-conditionals, MFC puts, the SPURS
 * kernel's flag writes -- walks every registered context under the lock-line
 * lock, though almost always no SPU holds that line any more (a Linux run's
 * busiest notified lines had a holder in 0-6% of their writes). The lock
 * itself is unchanged: host code (the SPURS HLE kernel among it) relies on it
 * to make its read-modify-writes of such lines atomic against PPU stores, so
 * the writes still take it; only the walk goes.
 *
 * On, each context counts itself in s_spu_live for the line of its GETLLAR,
 * from before it reads the line until its reservation ends on its own thread
 * (PUTLLC, PUTLLUC, a GETLLAR of another line, unregister); a reservation
 * another agent invalidates stays counted until then, so the count is never
 * below the contexts holding the line. A locked notify finding the count at
 * zero and no watch or context-less interest on the line returns after the
 * PPU-side bookkeeping. Why it holds: a GETLLAR raises the count (seq_cst)
 * before it reads the line, and the notify reads the count after the write
 * and a full fence, so either it sees the count or the GETLLAR's read sees the
 * write. A count shared by several lines (a hashed slot) only keeps the walk.
 * Lines marked without a context (watches, SPURS HLE lines) are never skipped. */
#define SPU_COH_LIVE_SLOTS 65536u
static uint32_t s_spu_live[SPU_COH_LIVE_SLOTS];
static unsigned char s_watch_bitmap[SPU_COH_BITMAP_SZ];
static int s_live_spu_on = -1;
int spu_coh_live_spu_enabled(void)
{
    int on = __atomic_load_n(&s_live_spu_on, __ATOMIC_RELAXED);
    if (__builtin_expect(on < 0, 0)) {
        const char* e = getenv("PS3RECOMP_PPU_STORE_LIVE_SPU");
        on = e && !strcmp(e, "1");
        __atomic_store_n(&s_live_spu_on, on, __ATOMIC_RELAXED);
        if (on) { fprintf(stderr, "[spu-coh] live SPU reservation tracking on\n"); fflush(stderr); }
    }
    return on;
}
static inline uint32_t* spu_coh_live_slot(uint32_t ea)
{
    return &s_spu_live[(ea >> SPU_COH_LINE_SHIFT) & (SPU_COH_LIVE_SLOTS - 1u)];
}
static inline int spu_coh_line_watched(uint32_t ea)
{
    const uint32_t l = ea >> SPU_COH_LINE_SHIFT;
    return (__atomic_load_n(&s_watch_bitmap[l >> 3], __ATOMIC_ACQUIRE) >> (l & 7)) & 1u;
}
/* With tracking on: no SPU counts a reservation on the line and no watch is on
 * it. Off: never (the sticky bitmap decides). */
unsigned long g_spu_coh_live_skips;   /* notifies that skipped the walk */
static inline int spu_coh_line_spu_idle(uint32_t ea)
{
    if (spu_coh_live_spu_enabled() <= 0 || spu_coh_line_watched(ea)) return 0;
    return __atomic_load_n(spu_coh_live_slot(ea), __ATOMIC_SEQ_CST) == 0;
}
/* PS3RECOMP_PPU_STORE_SHARD_IDLE=1 (opt-in, needs PS3RECOMP_PPU_STORE_LIVE_SPU):
 * a plain PPU store to a line an SPU once reserved takes the line's shard
 * instead of the lock-line lock while the line is idle -- no SPU counts a
 * reservation on it and it carries no sticky mark.
 *
 * The lock-line lock is what made such stores safe against two other writers:
 *  - an SPU PUTLLC, which compares and then copies the whole line under the
 *    lock: it commits only while its context counts the line, and the count
 *    is raised under the line's shard, so a store that holds the shard and
 *    finds the count at zero cannot overlap a commit;
 *  - host code that read-modify-writes a line under the lock (the SPURS HLE
 *    kernel's counters and event flags, the taskset bits, cellSync queues):
 *    every such section marks its lines sticky with spu_coh_host_rmw_mark
 *    before it reads them, under each line's shard, so a store to them keeps
 *    the lock from then on. Context-less interest (watches, the SPURS lines
 *    marked with spu_coh_reserve(NULL)) is sticky too.
 * Writers that only write (MFC puts, report publication, plain host stores)
 * may overlap a shard-path store on one line as they already may on PPU-only
 * lines: both write bytes and bump the epoch atomically. Store-conditionals
 * keep the lock-line lock: a shard-only one would not exclude an MFC put to
 * the other words of its line. */
static int s_shard_idle_on = -1;
int spu_coh_shard_idle_enabled(void)
{
    int on = __atomic_load_n(&s_shard_idle_on, __ATOMIC_RELAXED);
    if (__builtin_expect(on < 0, 0)) {
        const char* e = getenv("PS3RECOMP_PPU_STORE_SHARD_IDLE");
        on = e && !strcmp(e, "1") && spu_coh_live_spu_enabled() > 0;
        __atomic_store_n(&s_shard_idle_on, on, __ATOMIC_RELAXED);
        if (on) { fprintf(stderr, "[spu-coh] idle SPU lines take the shard path\n"); fflush(stderr); }
        else if (e && !strcmp(e, "1"))
            fprintf(stderr, "[spu-coh] PS3RECOMP_PPU_STORE_SHARD_IDLE needs PS3RECOMP_PPU_STORE_LIVE_SPU=1: off\n");
    }
    return on;
}
/* Caller holds the lock-line lock and is about to read-modify-write
 * [ea, ea+len): stores to those lines keep the lock-line lock from now on. */
void spu_coh_host_rmw_mark(uint32_t ea, uint32_t len)
{
    if (!len || spu_coh_shard_idle_enabled() <= 0) return;
    const uint32_t last = (ea + len - 1u) & ~127u;
    for (uint32_t line = ea & ~127u;; line += 128u) {
        const uint32_t l = line >> SPU_COH_LINE_SHIFT;
        if (!((__atomic_load_n(&s_watch_bitmap[l >> 3], __ATOMIC_ACQUIRE) >> (l & 7)) & 1u)) {
            spu_coh_line_shard_lock(line);   /* no shard-path store is mid-flight */
            __atomic_fetch_or(&s_watch_bitmap[l >> 3], (unsigned char)(1u << (l & 7)), __ATOMIC_RELEASE);
            spu_coh_line_shard_unlock(line);
        }
        if (line == last) break;
    }
}
unsigned long g_spu_coh_shard_idle_stores;   /* plain stores that took the shard path on an idle SPU line */

void spu_coh_live_untrack(spu_context* c)
{
    if (!c || !c->coh_live_counted) return;
    c->coh_live_counted = 0;
    __atomic_fetch_sub(spu_coh_live_slot(c->coh_live_line), 1u, __ATOMIC_RELEASE);
}
/* Owner thread, at a GETLLAR, before the line is read. */
void spu_coh_live_track(spu_context* c, uint32_t ea)
{
    if (!c || spu_coh_live_spu_enabled() <= 0) return;
    const uint32_t line = ea & ~127u;
    if (c->coh_live_counted && c->coh_live_line == line) return;
    spu_coh_live_untrack(c);
    spu_coh_line_shard_lock(line);
    __atomic_fetch_add(spu_coh_live_slot(line), 1u, __ATOMIC_SEQ_CST);
    spu_coh_line_shard_unlock(line);
    c->coh_live_line = line;
    c->coh_live_counted = 1;
}

/* Zero until the first GETLLAR anywhere. Keeps the PPU fast path off the
 * bitmap entirely for a title that runs no SPU code, and keeps every existing
 * test that stores through vm_write* paying one compare against a hot global.
 * Written once, under the lock; read unlocked, where a stale zero costs at most
 * one missed event on the very first reservation of the run. */
static int s_coh_armed;

/* Every live virtual context may retain a reservation between scheduling
 * quanta; physical SPU count is not a bound on this set. All access is under
 * the lock-line lock. Nodes are removed before their context's lifetime ends. */
typedef struct spu_coh_entry {
    spu_context* ctx;
    struct spu_coh_entry* next;
} spu_coh_entry;
static spu_coh_entry* s_coh_ctxs;
static spu_coh_watch* s_coh_watches;

/* Only PPU reservation lines need epochs. Entries contain no context pointers
 * and live for the process, like the existing reserved-line bitmap. */
typedef struct coh_epoch { uint32_t line; uint64_t value; struct coh_epoch* next; } coh_epoch;
static coh_epoch* s_epochs[1024];
static coh_epoch** epoch_bucket(uint32_t line) { return &s_epochs[(line >> 7) & 1023u]; }
uint64_t spu_coh_line_epoch(uint32_t ea)
{
    uint32_t line = ea & ~127u;
    coh_epoch** bucket = epoch_bucket(line);
    for (coh_epoch* p = __atomic_load_n(bucket, __ATOMIC_ACQUIRE); p; p = p->next)
        if (p->line == line) return __atomic_load_n(&p->value, __ATOMIC_ACQUIRE);
    coh_epoch* p = (coh_epoch*)malloc(sizeof(*p));
    if (!p) abort();
    /* Inserted under the lock-line lock only; shard-path stores walk the
     * bucket concurrently, so the node is published complete. */
    p->line = line; p->value = 0; p->next = *bucket;
    __atomic_store_n(bucket, p, __ATOMIC_RELEASE);
    /* Marks the line for the PPU only: no SPU holder or watch exists on it. */
    { uint32_t l = line >> SPU_COH_LINE_SHIFT;
      unsigned char bit=(unsigned char)(1u << (l & 7));
      unsigned char prior=__atomic_fetch_or(&s_coh_bitmap[l >> 3],bit,__ATOMIC_RELEASE);
#if PS3RECOMP_MARKED_STATS
      if (!(prior & bit)) marked_origin(l,M_PPU,NULL);
#else
      (void)prior;
#endif
      __atomic_store_n(&s_coh_armed,1,__ATOMIC_RELEASE); }
    return 0;
}
static void epoch_written(uint32_t line)
{
    for (coh_epoch* p = __atomic_load_n(epoch_bucket(line), __ATOMIC_ACQUIRE); p; p = p->next)
        if (p->line == line) { __atomic_fetch_add(&p->value, 1u, __ATOMIC_RELEASE); return; }
}

unsigned long g_spu_lr_raise = 0;

void spu_coh_reserve(spu_context* ctx, uint32_t ea)
{
    /* Version counters need no holder list: marking the line routes its
     * writers through the line's counter. */
    if (cohv_on()) { (void)ctx; cohv_mark(ea M_ORIGIN(M_OTHER,ctx)); return; }
    uint32_t line = ea >> SPU_COH_LINE_SHIFT;
    if (!spu_coh_line_spu(ea)) {
        /* Under the shard: no PPU-only store is mid-flight on this line. */
        spu_coh_line_shard_lock(ea);
        __atomic_fetch_or(&s_spu_bitmap[line >> 3], (unsigned char)(1u << (line & 7)), __ATOMIC_RELEASE);
        spu_coh_line_shard_unlock(ea);
    }
    __atomic_fetch_or(&s_coh_bitmap[line >> 3],(unsigned char)(1u << (line & 7)),__ATOMIC_RELEASE);
    __atomic_store_n(&s_coh_armed,1,__ATOMIC_RELEASE);

    if (!ctx) {   /* context-less interest (a watch, an HLE line): never idle */
        __atomic_fetch_or(&s_watch_bitmap[line >> 3], (unsigned char)(1u << (line & 7)), __ATOMIC_RELEASE);
        return;
    }
    spu_coh_live_track(ctx, ea);   /* a holder is counted before its line is read */
    for (spu_coh_entry* entry = s_coh_ctxs; entry; entry = entry->next)
        if (entry->ctx == ctx) { __atomic_store_n(&ctx->coh_listed, 1, __ATOMIC_RELEASE); return; }
    spu_coh_entry* entry = (spu_coh_entry*)malloc(sizeof(*entry));
    if (!entry) {
        fprintf(stderr, "[spu-coh] cannot register reservation holder %p\n", (void*)ctx);
        fflush(stderr);
        abort(); /* A missed holder loses invalidation events, including ABA. */
    }
    entry->ctx = ctx;
    entry->next = s_coh_ctxs;
    s_coh_ctxs = entry;
    __atomic_store_n(&ctx->coh_listed, 1, __ATOMIC_RELEASE);
}

void spu_coh_watch_add(spu_coh_watch* watch, uint32_t ea,
                       void (*wake)(void*), void* opaque)
{
    if (cohv_on()) {
        /* A waiter on the line: every completed write calls wake. */
        cohv_mark(ea M_ORIGIN(M_WATCH,NULL));
        if (quiet_on()) { M_ATTACH(ea,0,1); quiet_attach(ea); }   /* a watched line stays in protocol mode */
        watch->line = ea & ~127u; watch->wake = wake; watch->opaque = opaque; watch->next = NULL;
        spu_cohv_wait_register((spu_cohv_waiter*)(void*)watch->cohv, ea, wake, opaque);
        return;
    }
    /* Arming the existing bitmap makes PPU stores/CAS and MFC writes use
     * the same serialized commit/notify path as SPU reservations. */
    spu_coh_reserve(NULL, ea);   /* marks the line never idle, too */
    watch->line = ea & ~127u;
    watch->wake = wake;
    watch->opaque = opaque;
    watch->next = s_coh_watches;
    s_coh_watches = watch;
}

void spu_coh_watch_remove(spu_coh_watch* watch)
{
    if (cohv_on()) {
        spu_cohv_wait_unregister((spu_cohv_waiter*)(void*)watch->cohv);
        if (quiet_on()) { quiet_detach(watch->line); M_ATTACH(watch->line,0,-1); }
        return;
    }
    for (spu_coh_watch** link = &s_coh_watches; *link; link = &(*link)->next) {
        if (*link != watch) continue;
        *link = watch->next;
        watch->next = NULL;
        return;
    }
}

static void spu_coh_wake_watches(uint32_t line)
{
    for (spu_coh_watch* w = s_coh_watches; w; w = w->next)
        if (w->line == line) w->wake(w->opaque);
}

/* Drop a context from the reserving set.
 *
 * There was no way to do this, and the contexts that most need it are
 * TRANSIENT: spu_run_lifted_job_abi runs each job on a STACK-LOCAL
 * spu_context, which registered itself here on its first reservation and then
 * returned. The entry outlived the object, so spu_coh_notify_write walked a
 * dangling pointer -- reading resv_valid, writing event_status and calling
 * spu_ch_wake on reclaimed stack. Undefined behaviour, and observable: Guitar
 * Hero III showed THREE live-looking contexts for one dispatch, stealing each
 * other`s reservations, with every PUTLLC failing "no reservation". */
void spu_coh_unregister(spu_context* ctx)
{
    if (!ctx) return;
    if (cohv_on() && quiet_on()) quiet_spu_detach_all(ctx);   /* its census attachments */
    /* Under the lock-line lock, which every walker of s_coh_ctxs holds: a
     * notifier that loaded this pointer just before removal would
     * otherwise go on dereferencing it after the job returned and its stack
     * (or its whole async thread) was gone. GH3 at -O2 crashed that way in
     * spu_coh_notify_write, reading a freed thread stack. */
    spu_lockline_lock();
    for (spu_coh_entry** link = &s_coh_ctxs; *link; link = &(*link)->next) {
        if ((*link)->ctx != ctx) continue;
        __atomic_store_n(&ctx->coh_listed, 0, __ATOMIC_RELEASE);
        spu_coh_live_untrack(ctx);
        spu_coh_entry* entry = *link;
        *link = entry->next;
        free(entry);
        break;
    }
    spu_lockline_unlock();
}

/* Drop every registered context that lies in [lo, hi) -- a host thread's
 * stack, called as that thread exits. A stack-local context still registered
 * then has leaked past its unregister; the next walker would read an unmapped
 * stack (GH3 at the end of a Havok task: spu_coh_notify_write faulting).
 * ponytail: safety net that also names the leak; find the path that skips
 * spu_coh_unregister if it keeps firing. */
void spu_coh_forget_range(uintptr_t lo, uintptr_t hi)
{
    spu_lockline_lock();
    for (spu_coh_entry** link = &s_coh_ctxs; *link;) {
        spu_coh_entry* entry = *link;
        uintptr_t c = (uintptr_t)entry->ctx;
        if (c >= lo && c < hi) {
            static int _n = 0;
            if (PS3_LOG_FIRST(_n, 16))
                fprintf(stderr, "[spu-coh] leaked ctx %p (img=%d) dropped at thread exit\n",
                        (void*)c, entry->ctx->image_id);
            *link = entry->next;
            free(entry);
        } else {
            link = &entry->next;
        }
    }
    spu_lockline_unlock();
}

/* Read-only views for ppu_loader.cpp's PS3RECOMP_VM_FAST_ACCESSORS store path,
 * which repeats spu_coh_is_reserved's unlocked bitmap test inline. */
const unsigned char* const g_spu_coh_bitmap = s_coh_bitmap;
const int* const g_spu_coh_armed = &s_coh_armed;

int spu_coh_is_reserved(uint32_t addr)
{
    if (!__atomic_load_n(&s_coh_armed,__ATOMIC_ACQUIRE)) return 0;
    uint32_t line = addr >> SPU_COH_LINE_SHIFT;
    return (__atomic_load_n(&s_coh_bitmap[line >> 3],__ATOMIC_ACQUIRE) >> (line & 7)) & 1u;
}

/* A DMA PUT is issued BY an SPU, and hardware does not take that SPU's own
 * reservation away for its own MFC write -- the MFC is part of the same SPE.
 * Our notify had no way to say "everyone but me", so an SPU that reserved a
 * line and then DMA'd a buffer overlapping it killed its own reservation and
 * its next PUTLLC could never succeed. Guitar Hero III's job policy module
 * livelocks exactly there: 16 million atomic ops on one line, every PUTLLC
 * failing for "no reservation", 600k of them self-inflicted.
 *
 * The PUTLLC path already guards this case by dropping its own reservation
 * before notifying; this gives the DMA path the same ability. */
/* ppu_loader.cpp, when linked. The loader is compiled per game, so the host,
 * the fixtures and any build without it have no PPU reservations to break.
 * POSIX: a weak no-op definition the loader's overrides (a weak undefined
 * reference is not enough: ld64 only lets those stay unresolved for dylib
 * symbols). link.exe/lld-link: the linker's own default (see ppu_gcm_pump in
 * ppu_loader.cpp). */
#if defined(_MSC_VER)
void ppu_resv_break_line(uint32_t ea);
void ppu_resv_break_line_absent(uint32_t ea) { (void)ea; }
#pragma comment(linker, "/alternatename:ppu_resv_break_line=ppu_resv_break_line_absent")
#else
__attribute__((weak)) void ppu_resv_break_line(uint32_t ea) { (void)ea; }
#endif

/* GETLLAR without the lock-line lock (spu_coh_reserve_fast).
 *
 * A writer copies its data and then, in the notifiers below, ends the
 * reservation of every holder of the line. The fast GETLLAR publishes its
 * reservation and then reads the line. With a full fence between the two
 * steps on both sides, at least one sees the other: either the reader's copy
 * contains the write, or the writer sees the reservation and ends it -- and a
 * reader whose reservation was ended may hold a torn copy, but its PUTLLC
 * fails and it takes SPU_EVENT_LR, exactly as for a write after a clean read. */
static inline void spu_coh_writer_fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline int spu_coh_holds(const spu_context* c, uint32_t line)
{
    return __atomic_load_n(&c->resv_valid, __ATOMIC_RELAXED) &&
           (__atomic_load_n(&c->resv_ea, __ATOMIC_RELAXED) & ~127u) == line;
}

/* Only for a context already registered as a holder (coh_listed, set under the
 * lock below and read here by the context's own thread) and a line already in
 * the bitmap, so every writer of the line runs the notifier. Otherwise the
 * caller takes the lock and spu_coh_reserve. */
int spu_coh_reserve_fast(spu_context* ctx, uint32_t ea)
{
    if (cohv_on()) return 0;
    if (!__atomic_load_n(&ctx->coh_listed, __ATOMIC_ACQUIRE) || !spu_coh_line_spu(ea & ~127u)) return 0;
    __atomic_store_n(&ctx->resv_valid, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->resv_ea, ea, __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->resv_valid, 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return 1;
}

void spu_coh_notify_write_except(uint32_t ea, const void* self)
{
    if (cohv_on()) { (void)self; cohv_notify(ea); return; }
    uint32_t line = ea & ~127u;
    ppu_resv_break_line(ea);
    epoch_written(line);
    if (!spu_coh_line_spu(line)) return;   /* PPU-only line: no holder, no watch */
    spu_coh_wake_watches(line);
    spu_coh_writer_fence();
    if (spu_coh_line_spu_idle(line)) { __atomic_fetch_add(&g_spu_coh_live_skips, 1ul, __ATOMIC_RELAXED); return; }   /* no SPU holds it */
    for (spu_coh_entry* entry = s_coh_ctxs; entry; entry = entry->next) {
        spu_context* c = entry->ctx;
        if (!c || (const void*)c == self) continue;
        if (spu_coh_holds(c, line)) {
            __atomic_fetch_or(&c->event_status, SPU_EVENT_LR, __ATOMIC_SEQ_CST);
            __atomic_store_n(&c->resv_valid, 0, __ATOMIC_RELAXED);
            g_spu_lr_raise++;
            spu_ch_wake(c);
        }
    }
}

/* PS3RECOMP_PPU_STORE_FASTPATH=1: a plain PPU store to a PPU-only line skips
 * the reservation break and the epoch bump when no PPU reservation is live on
 * the line. Off (the default), every shard-path store does both, as before.
 *
 * Why it is safe. The only reservations the shard path's notify serves are PPU
 * load-reserves (ppu_load_reserve32/64): a line with an SPU holder or a watch
 * never takes the shard path (spu_coh_ppu_store_lock re-checks that under the
 * shard). With tracking on, a load-reserve, while holding the lock-line lock
 * AND the line's shard,
 *   1. counts itself in s_ppu_live (spu_coh_ppu_live_add), then
 *   2. reads the line's epoch and the reserved value,
 * and the count stays up until that thread's store-conditional has finished or
 * it load-reserves again (spu_coh_ppu_live_drop). A shard-path store writes
 * guest memory and reads the count inside one shard critical section. The two
 * critical sections exclude each other, so either
 *   - the load-reserve ran first: the store sees the count and breaks and bumps
 *     exactly as before, and the store-conditional, which checks the epoch and
 *     compares-and-swaps under the same shard, fails; or
 *   - the store ran first: the load-reserve's value read sees the store, so
 *     the reservation already includes it and there is nothing to break.
 * No fences are needed beyond the shard's acquire/release, and a store can
 * never land inside a store-conditional's check-and-swap window because both
 * still hold the shard. A count that is too high (a slot shared by two lines,
 * a load-reserve whose thread never issued the store-conditional) only keeps
 * the slow path; a drop happens after its reservation is already unusable
 * (the thread's token is consumed or replaced), so a stale low count cannot
 * expose a live reservation. The slot index is the line number modulo a
 * multiple of SPU_COH_PPU_SHARDS, so every line sharing a slot also shares
 * that slot's shard. */
#define SPU_COH_PPU_LIVE_SLOTS 65536u
static uint32_t s_ppu_live[SPU_COH_PPU_LIVE_SLOTS];
static int s_ppu_live_on = -1;
static inline uint32_t* spu_coh_ppu_live_slot(uint32_t ea)
{
    return &s_ppu_live[(ea >> SPU_COH_LINE_SHIFT) & (SPU_COH_PPU_LIVE_SLOTS - 1u)];
}
int spu_coh_ppu_live_tracking(void)
{
    int on = __atomic_load_n(&s_ppu_live_on, __ATOMIC_RELAXED);
    if (__builtin_expect(on < 0, 0)) {
        const char* e = getenv("PS3RECOMP_PPU_STORE_FASTPATH");
        on = e && !strcmp(e, "1");
        __atomic_store_n(&s_ppu_live_on, on, __ATOMIC_RELAXED);
        if (on) { fprintf(stderr, "[spu-coh] PPU store fast path on\n"); fflush(stderr); }
    }
    return on;
}
/* Caller holds ea's shard (and the lock-line lock). */
void spu_coh_ppu_live_add(uint32_t ea)
{
    __atomic_fetch_add(spu_coh_ppu_live_slot(ea), 1u, __ATOMIC_RELAXED);
}
void spu_coh_ppu_live_drop(uint32_t ea)
{
    __atomic_fetch_sub(spu_coh_ppu_live_slot(ea), 1u, __ATOMIC_RELEASE);
}

int spu_coh_ppu_store_lock(uint32_t ea)
{
    if (spu_coh_line_spu(ea)) {
        /* An idle SPU line (PS3RECOMP_PPU_STORE_SHARD_IDLE): recheck under the shard. */
        if (spu_coh_shard_idle_enabled() <= 0 || !spu_coh_line_spu_idle(ea)) return 0;
        spu_coh_line_shard_lock(ea);
        if (spu_coh_line_spu_idle(ea)) {
            __atomic_fetch_add(&g_spu_coh_shard_idle_stores, 1ul, __ATOMIC_RELAXED);
            return 1;
        }
        spu_coh_line_shard_unlock(ea);
        return 0;
    }
    spu_coh_line_shard_lock(ea);
    if (!spu_coh_line_spu(ea)) return 1;
    if (spu_coh_shard_idle_enabled() > 0 && spu_coh_line_spu_idle(ea)) {
        __atomic_fetch_add(&g_spu_coh_shard_idle_stores, 1ul, __ATOMIC_RELAXED);
        return 1;
    }
    spu_coh_line_shard_unlock(ea);
    return 0;
}
void spu_coh_ppu_store_unlock(uint32_t ea)
{
    /* Still inside the shard critical section that wrote the line. */
    if (spu_coh_ppu_live_tracking() &&
        !__atomic_load_n(spu_coh_ppu_live_slot(ea), __ATOMIC_RELAXED)) {
        spu_coh_line_shard_unlock(ea);
        return;
    }
    ppu_resv_break_line(ea);
    epoch_written(ea & ~127u);
    spu_coh_line_shard_unlock(ea);
}

/* SPU_COH_LINE_HIST=1: which lines the locked notify is run for, how often,
 * from where, and how often a holder was actually there to be told. Called
 * under the lock-line lock, so the table needs no atomics. Every two seconds
 * the busiest lines are printed with the last caller (an address in this
 * process; subtract the printed slide to symbolize -- elsewhere than macOS the
 * anchor is this function's runtime address, to compare with its symbol). */
void spu_coh_notify_write(uint32_t ea);
#if !defined(_WIN32)
static int s_clh_on = -1;
static struct { uint32_t line; unsigned long long n, held, live; uintptr_t site; } s_clh[4096];
static void spu_coh_line_hist(uint32_t line, uintptr_t site, int held, int live)
{
    unsigned i = (line >> 7) * 0x9E3779B1u >> 20;
    for (unsigned k = 0; k < 4096; ++k, i = (i + 1) & 4095u) {
        if (s_clh[i].n && s_clh[i].line != line) continue;
        s_clh[i].line = line; s_clh[i].n++; s_clh[i].held += held != 0; s_clh[i].live += live != 0; s_clh[i].site = site;
        break;
    }
    static uint64_t next;
#if defined(__APPLE__)
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
    if (now < next) return;
    next = now + 2000000000ull;
    unsigned top[12] = {0}; int nt = 0;
    for (unsigned j = 0; j < 4096; ++j) {
        if (!s_clh[j].n) continue;
        int pos = nt < 12 ? nt++ : 11;
        if (pos == 11 && nt == 12 && s_clh[top[11]].n >= s_clh[j].n) continue;
        top[pos] = j;
        for (; pos > 0 && s_clh[top[pos - 1]].n < s_clh[top[pos]].n; --pos) {
            unsigned t = top[pos]; top[pos] = top[pos - 1]; top[pos - 1] = t;
        }
    }
#if defined(__APPLE__)
    fprintf(stderr, "[coh-line] slide=0x%lx\n", (unsigned long)_dyld_get_image_vmaddr_slide(0));
#else
    fprintf(stderr, "[coh-line] anchor spu_coh_notify_write=0x%lx\n", (unsigned long)(uintptr_t)&spu_coh_notify_write);
#endif
    for (int j = 0; j < nt; ++j)
        fprintf(stderr, "[coh-line] line=0x%08X n=%llu held=%llu live=%llu site=0x%lx\n", s_clh[top[j]].line,
                s_clh[top[j]].n, s_clh[top[j]].held, s_clh[top[j]].live, (unsigned long)s_clh[top[j]].site);
}
#else
static const int s_clh_on = 0;
static void spu_coh_line_hist(uint32_t line, uintptr_t site, int held, int live) { (void)line; (void)site; (void)held; (void)live; }
#endif

void spu_coh_notify_write(uint32_t ea)
{
    if (cohv_on()) { cohv_notify(ea); return; }
    uint32_t line = ea & ~127u;
    if (__builtin_expect(s_clh_on != 0, 0)) {
#if !defined(_WIN32)
        if (s_clh_on < 0) s_clh_on = getenv("SPU_COH_LINE_HIST") ? 1 : 0;
#endif
        if (s_clh_on) {
            int held = 0;
            for (spu_coh_entry* e = s_coh_ctxs; e; e = e->next) held |= e->ctx && spu_coh_holds(e->ctx, line);
            /* live: the line's count in the live table (PS3RECOMP_PPU_STORE_LIVE_SPU). */
            const int live = __atomic_load_n(spu_coh_live_slot(line), __ATOMIC_RELAXED) != 0;
            spu_coh_line_hist(line, (uintptr_t)__builtin_return_address(0), held, live);
        }
    }
    ppu_resv_break_line(ea);
    epoch_written(line);
    if (!spu_coh_line_spu(line)) return;   /* PPU-only line: no holder, no watch */
    spu_coh_wake_watches(line);
    spu_coh_writer_fence();
    if (spu_coh_line_spu_idle(line)) { __atomic_fetch_add(&g_spu_coh_live_skips, 1ul, __ATOMIC_RELAXED); return; }   /* no SPU holds it */
    for (spu_coh_entry* entry = s_coh_ctxs; entry; entry = entry->next) {
        spu_context* c = entry->ctx;
        if (!c) continue;
        if (spu_coh_holds(c, line)) {
            __atomic_fetch_or(&c->event_status, SPU_EVENT_LR, __ATOMIC_SEQ_CST);
            __atomic_store_n(&c->resv_valid, 0, __ATOMIC_RELAXED);   /* reservation lost, PUTLLC must fail */
            /* SPU_PUTLLC_WHY=1: name the agent that killed it. A PUTLLC that
             * always fails for "no reservation" is useless without knowing who
             * took it away -- a peer SPU, or the PPU committing to the line. */
            { static int s_w = -1;
              if (s_w < 0) s_w = getenv("SPU_PUTLLC_WHY") ? 1 : 0;
              if (s_w) { static unsigned long long n;
                  if ((++n % 200000) == 1)
                      fprintf(stderr, "[resv-lost] %llu: line 0x%08X taken from img=%d ctx=%p\n",
                              n, line, c->image_id, (void*)c); } }
            g_spu_lr_raise++;
            /* The event_status store has to be visible before the wake. The
             * waiter re-polls its predicate on a timeout as well, so a
             * straggling store costs latency and not the wakeup itself. */
            spu_ch_wake(c);
        }
    }
}


/* ===========================================================================
 * PS3RECOMP_COH_VERSIONS=1: per-line version counters (spu_coh_version.inc)
 *
 * The call sites reach this through g_spu_coh_ops (spu_coh_ops.h), installed
 * below before main when the switch is on. The interest bitmap above keeps its
 * job -- it decides which stores take the counted path -- and everything else
 * here (the holder list, live counts, shards, epochs) goes unused.
 * ===========================================================================*/
_Static_assert(sizeof(spu_cohv_waiter) <= SPU_COH_WAITER_BYTES, "waiter storage");
_Static_assert(sizeof(((spu_coh_watch*)0)->cohv) >= sizeof(spu_cohv_waiter), "watch storage");

/* PS3RECOMP_COH_STATS=1: what the scheme did, every two seconds, as counts
 * since the previous line -- for comparing runs and dividing by frames:
 *   [coh-stats] t=<s> getllar putllc_ok putllc_fail putlluc lr writes
 *               load_reserve sc_ok sc_fail sections lock_waits read_fallbacks
 * lock_waits: writes that found their line owned by another writer;
 * read_fallbacks: snapshots that stopped retrying and took the line;
 * ppu_reads: PPU loads of a marked line (ps3_spu_ppu_read_copy);
 * ppu_read_snaps: those served by a lock-free snapshot
 *                 (PS3RECOMP_PPU_READ_SNAPSHOT=1) instead of taking the line.
 * Off, each site tests one global. */
enum { CS_LOCK_WAIT, CS_READ_FALLBACK, CS_GETLLAR, CS_PUTLLC_OK, CS_PUTLLC_FAIL, CS_PUTLLUC, CS_LR,
       CS_WRITES, CS_LOAD_RESERVE, CS_SC_OK, CS_SC_FAIL, CS_SECTIONS, CS_PPU_READS, CS_PPU_READ_SNAPS,
       CS_QUIET_ST, CS_QUIET_LD, CS_PROMOTE, CS_PROMOTE_WIDE, CS_PROMOTE_WAITS, CS_DEMOTE, CS_ATTACH, CS_N };
static long long s_quiet_plain_lines;
static int s_cohv_stats;
static struct { unsigned long long v; char pad[56]; } s_cs[CS_N];
static unsigned long long s_cs_last[CS_N];
static uint64_t cohv_stats_now(void)
{
#if defined(_WIN32)
    return GetTickCount64() * 1000000ull;
#elif defined(__APPLE__)
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}
static __attribute__((noinline)) void cohv_stat_slow(unsigned i)
{
    __atomic_fetch_add(&s_cs[i].v, 1ull, __ATOMIC_RELAXED);
    static SPU_THREAD_LOCAL unsigned t_n;
    if ((++t_n & 1023u) != 0) return;
    static uint64_t next, start;
    const uint64_t now = cohv_stats_now();
    uint64_t due = __atomic_load_n(&next, __ATOMIC_RELAXED);
    if (!start) start = now;
    if (now < due || !__atomic_compare_exchange_n(&next, &due, now + 2000000000ull, 0,
                                                  __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    unsigned long long d[CS_N];
    for (unsigned k = 0; k < CS_N; k++) {
        const unsigned long long v = __atomic_load_n(&s_cs[k].v, __ATOMIC_RELAXED);
        d[k] = v - s_cs_last[k]; s_cs_last[k] = v;
    }
    fprintf(stderr, "[coh-stats] t=%.1f getllar=%llu putllc_ok=%llu putllc_fail=%llu putlluc=%llu lr=%llu "
                    "writes=%llu load_reserve=%llu sc_ok=%llu sc_fail=%llu sections=%llu lock_waits=%llu "
                    "read_fallbacks=%llu ppu_reads=%llu ppu_read_snaps=%llu%s",
            (double)(now - start) * 1e-9, d[CS_GETLLAR], d[CS_PUTLLC_OK], d[CS_PUTLLC_FAIL], d[CS_PUTLLUC],
            d[CS_LR], d[CS_WRITES], d[CS_LOAD_RESERVE], d[CS_SC_OK], d[CS_SC_FAIL], d[CS_SECTIONS],
            d[CS_LOCK_WAIT], d[CS_READ_FALLBACK], d[CS_PPU_READS], d[CS_PPU_READ_SNAPS], quiet_on() ? "" : "\n");
    if (quiet_on())
        fprintf(stderr, " quiet_st=%llu quiet_ld=%llu promote=%llu promote_wide=%llu promote_waits=%llu demote=%llu "
                        "plain_lines=%lld attach=%llu\n",
                d[CS_QUIET_ST], d[CS_QUIET_LD], d[CS_PROMOTE], d[CS_PROMOTE_WIDE], d[CS_PROMOTE_WAITS],
                d[CS_DEMOTE], __atomic_load_n(&s_quiet_plain_lines, __ATOMIC_RELAXED), d[CS_ATTACH]);
}
#define COHV_STAT(i) do { if (__builtin_expect(s_cohv_stats, 0)) cohv_stat_slow(i); } while (0)

static inline void cohv_old_ppu_break(uint32_t line)
{
    if (__builtin_expect(__atomic_load_n(&g_spu_cohv_old_ppu_resv, __ATOMIC_RELAXED) != 0, 0))
        ppu_resv_break_line(line);
}

/* Mark the line: from here on its writers advance its count. Seq-cst, then
 * the caller reads the line, so a store that tested the mark after this sees
 * it set (the first-reservation window that remains is the one before it). */
static void cohv_mark(uint32_t ea M_ORIGIN_ARGS)
{
    const uint32_t l = ea >> SPU_COH_LINE_SHIFT;
    const unsigned char bit = (unsigned char)(1u << (l & 7));
    if (__atomic_load_n(&s_coh_bitmap[l >> 3], __ATOMIC_ACQUIRE) & bit) return;
    spu_cohv_prepare(ea);
    quiet_first_mark(l);   /* protocol mode before the routing bit (spu_coh_quiet.inc) */
    unsigned char prior=__atomic_fetch_or(&s_coh_bitmap[l >> 3], bit, __ATOMIC_SEQ_CST);
#if PS3RECOMP_MARKED_STATS
    if (!(prior & bit)) marked_origin(l,kind,context);
#else
    (void)prior;
#endif
    if (!__atomic_load_n(&s_coh_armed, __ATOMIC_RELAXED)) __atomic_store_n(&s_coh_armed, 1, __ATOMIC_RELAXED);
}

/* ---- host sections ------------------------------------------------------ */
#define COHV_SECTION_MAX 1024u
static SPU_THREAD_LOCAL struct {
    uint32_t first, n;
    int active;
    /* PS3RECOMP_COH_QUIET_LINES (spu_coh_quiet.inc), kept here so a plain
     * store reaches all of its thread state with one thread-local access. */
    uint32_t* quiet_slot;      /* this thread's announce slot, or NULL */
    int quiet_no_slot;         /* none left: this thread always takes the protocol */
    unsigned quiet_tick;       /* demotion attempts, every 16th protocol access */
    uint32_t quiet_ppu_line;   /* line + 1 of this thread's last load-reserve, or 0 */
    uint64_t written[COHV_SECTION_MAX / 64];
} t_cohv_sec;

static inline int cohv_section_index(uint32_t line, uint32_t* i)
{
    if (!t_cohv_sec.active || line < t_cohv_sec.first) return 0;
    *i = (line - t_cohv_sec.first) >> 7;
    return *i < t_cohv_sec.n;
}

/* PS3RECOMP_COH_QUIET_LINES: plain mode for marked lines nothing holds. */
#include "spu_coh_quiet.inc"
#if PS3RECOMP_MARKED_STATS
#include "spu_marked_hits.inc"
#endif

static void cohv_section_begin(uint32_t ea, uint32_t len)
{
    if (t_cohv_sec.active) {
        fprintf(stderr, "[spu-coh] nested host line section at 0x%08X\n", ea);
        abort();
    }
    const uint32_t first = ea & ~127u;
    const uint32_t n = len ? (((ea + len - 1u) & ~127u) - first) / 128u + 1u : 0u;
    if (n > COHV_SECTION_MAX) {
        fprintf(stderr, "[spu-coh] host line section 0x%08X+%u spans more than %u lines\n",
                ea, len, COHV_SECTION_MAX);
        abort();
    }
    COHV_STAT(CS_SECTIONS);
    for (uint32_t i = 0; i < n; i++) spu_cohv_lock(first + i * 128u);   /* ascending */
    /* A section reads and writes back: its routed lines leave plain mode. */
    if (quiet_on())
        for (uint32_t i = 0; i < n; i++)
            if (spu_coh_is_reserved(first + i * 128u)) quiet_promote_owned((first >> 7) + i, QUIET_WHY_WIDE);
    t_cohv_sec.first = first;
    t_cohv_sec.n = n;
    memset(t_cohv_sec.written, 0, ((n + 63u) / 64u) * sizeof(uint64_t));
    t_cohv_sec.active = 1;
}

static void cohv_section_end(void)
{
    for (uint32_t i = 0; i < t_cohv_sec.n; i++) {
        const uint32_t line = t_cohv_sec.first + i * 128u;
        if ((t_cohv_sec.written[i >> 6] >> (i & 63u)) & 1u) {
            spu_cohv_unlock_written(line);
            cohv_old_ppu_break(line);
        } else {
            spu_cohv_unlock_unchanged(line);
        }
    }
    t_cohv_sec.active = 0;
    t_cohv_sec.n = 0;
}

/* A notify names a line as written: inside a section that holds it, the line
 * is released as written at the end; anywhere else the count is advanced now. */
static void cohv_notify(uint32_t ea)
{
    const uint32_t line = ea & ~127u;
    uint32_t i;
    if (cohv_section_index(line, &i)) { t_cohv_sec.written[i >> 6] |= 1ull << (i & 63u); return; }
    if (t_cohv_sec.active) {
        static int n;
        if (PS3_LOG_FIRST(n, 8))
            fprintf(stderr, "[spu-coh] host section 0x%08X+%u lines wrote line 0x%08X outside its range\n",
                    t_cohv_sec.first, t_cohv_sec.n, line);
    }
    spu_cohv_lock(line);
    spu_cohv_unlock_written(line);
    cohv_old_ppu_break(line);
}

/* ---- SPU reservations --------------------------------------------------- */
static int cohv_settle(void* p)
{
    spu_context* c = (spu_context*)p;
    if (!spu_cohv_settle(&c->resv_valid, c->resv_ea & ~127u, c->resv_count, &c->event_status)) return 0;
    __atomic_fetch_add(&g_spu_lr_raise, 1ul, __ATOMIC_RELAXED);
    COHV_STAT(CS_LR);
    return 1;
}

static void cohv_getllar(void* p, uint32_t ea, const void* line, void* ls)
{
    spu_context* c = (spu_context*)p;
    cohv_settle(c);   /* a loss of the reservation being replaced is still an event */
    cohv_mark(ea M_ORIGIN(M_GET,c));
    COHV_STAT(CS_GETLLAR);
    /* Quiet lines: the line is counted, and in protocol mode, before it is
     * read for the reservation (I5). The replaced reservation ends first. */
    const int quiet = quiet_on();
    if (quiet) { __atomic_store_n(&c->resv_valid, 0, __ATOMIC_RELAXED);
#if COH_QUIET_MUTANT != 7
                 quiet_spu_attach(c, ea);
#endif
    }
    if (quiet) QUIET_DELAY(QUIET_SITE_GETLLAR);
    c->resv_count = spu_cohv_read_line(ea, line, ls);
#if PS3RECOMP_MARKED_STATS
    marked_spu_use(ea,128);
#endif
#if COH_QUIET_MUTANT == 7
    if (quiet) QUIET_DELAY(QUIET_SITE_GETLLAR);
    if (quiet) quiet_spu_attach(c, ea);
#endif
    memcpy(c->resv_line, ls, 128);
    c->resv_ea = ea;
    __atomic_store_n(&c->resv_valid, 1, __ATOMIC_RELAXED);
}

static int cohv_putllc(void* p, uint32_t ea, void* line, const void* ls)
{
    spu_context* c = (spu_context*)p;
    const int ok = __atomic_load_n(&c->resv_valid, __ATOMIC_RELAXED) && c->resv_ea == ea &&
                   spu_cohv_putllc(ea, line, c->resv_count, c->resv_line, ls);
    COHV_STAT(ok ? CS_PUTLLC_OK : CS_PUTLLC_FAIL);
    if (ok) cohv_old_ppu_break(ea);
    else cohv_settle(c);   /* failed because the line was written: that is an LR */
    __atomic_store_n(&c->resv_valid, 0, __ATOMIC_RELAXED);
    return ok;
}

static void cohv_putlluc(void* p, uint32_t ea, void* line, const void* ls)
{
    spu_context* c = (spu_context*)p;
    /* The unconditional write ends every reservation on the line, the
     * issuer's own included, which the default scheme reports as LR too. */
    if (__atomic_load_n(&c->resv_valid, __ATOMIC_RELAXED) && (c->resv_ea & ~127u) == ea) {
        __atomic_fetch_or(&c->event_status, SPU_EVENT_LR, __ATOMIC_SEQ_CST);
        __atomic_fetch_add(&g_spu_lr_raise, 1ul, __ATOMIC_RELAXED);
    } else {
        cohv_settle(c);
    }
    __atomic_store_n(&c->resv_valid, 0, __ATOMIC_RELAXED);
    cohv_mark(ea M_ORIGIN(M_UC,c));
    COHV_STAT(CS_PUTLLUC);
    if (quiet_on()) {   /* a whole-line write: protocol mode under the same ownership */
        spu_cohv_lock(ea);
#if COH_QUIET_MUTANT != 6
        quiet_promote_owned(ea >> 7, QUIET_WHY_WIDE);
#endif
        spu_cohv_copy_line(line, ls);
        spu_cohv_unlock_written(ea);
    } else {
        spu_cohv_putlluc(ea, line, ls);
    }
#if PS3RECOMP_MARKED_STATS
    marked_spu_use(ea,128);
#endif
    cohv_old_ppu_break(ea);
}

static void cohv_wait_begin(void* p, void* storage, void (*wake)(void*))
{
    spu_context* c = (spu_context*)p;
    spu_cohv_waiter* w = (spu_cohv_waiter*)storage;
    w->wake = NULL;
    if (!__atomic_load_n(&c->resv_valid, __ATOMIC_RELAXED)) return;
    spu_cohv_wait_register(w, c->resv_ea, wake, p);
}

static void cohv_wait_end(void* storage)
{
    spu_cohv_waiter* w = (spu_cohv_waiter*)storage;
    if (w->wake) spu_cohv_wait_unregister(w);
}

/* ---- writes of any length ----------------------------------------------- */
/* `d..d+n` lies inside one line. Larger pieces store their first word last
 * (docs/SPU_PUT_LINE_ORDER.md). */
static inline void cohv_copy(void* d, const void* s, uint32_t n)
{
    if (s && n <= 8u) spu_cohv_store_bytes(d, s, n);
    else spu_line_store_piece((uint8_t*)d, (const uint8_t*)s, n);
}

static void cohv_write(uint32_t ea, void* dst, const void* src, uint32_t n, const void* self)
{
    const spu_context* me = (const spu_context*)self;
    for (uint32_t off = 0; off < n;) {
        const uint32_t a = ea + off, line = a & ~127u;
        uint32_t chunk = 128u - (a & 127u);
        if (chunk > n - off) chunk = n - off;
        uint8_t* d = (uint8_t*)dst + off;
        const uint8_t* s = src ? (const uint8_t*)src + off : NULL;
        uint32_t i;
        if (cohv_section_index(line, &i)) {
            /* Host code storing into a line its own section holds. */
            cohv_copy(d, s, chunk);
            t_cohv_sec.written[i >> 6] |= 1ull << (i & 63u);
        } else if (spu_coh_is_reserved(line)) {
            /* Quiet lines: one aligned value to a plain-mode line goes
             * straight to memory (spu_coh_quiet.inc, 5.1). */
            const int quiet = quiet_on();
            if (quiet && s && quiet_try_store(a, d, s, chunk)) { off += chunk; continue; }
            COHV_STAT(CS_WRITES);
            const uint32_t before = spu_cohv_lock(line);
#if COH_QUIET_MUTANT != 6
            if (quiet && !(s && quiet_narrow(a, chunk))) quiet_promote_owned(line >> 7, QUIET_WHY_WIDE);
#endif
            cohv_copy(d, s, chunk);
            const uint32_t after = spu_cohv_unlock_written(line);
            /* An SPU's own MFC write does not cost it its reservation. */
            if (me && me->resv_valid && (me->resv_ea & ~127u) == line && me->resv_count == before)
                ((spu_context*)me)->resv_count = after;
            cohv_old_ppu_break(line);
            if (quiet && !me) quiet_consider(line >> 7);
        } else {
            cohv_copy(d, s, chunk);
            /* Marked while we copied: a reservation taken meanwhile may hold
             * a torn copy, so it must not survive this write. */
            if (spu_coh_is_reserved(line)) { spu_cohv_lock(line); spu_cohv_unlock_written(line); }
        }
        off += chunk;
    }
}

#if PS3RECOMP_MARKED_STORE
/* Called only for an acquire-tested sticky mark in the version backend.
 * Match cohv_write for a single aligned PPU scalar. Preserve section
 * ownership, quiet mode and their diagnostics by declining those cases.
 * In particular keep the release RMW that observes concurrent waiters. */
int spu_cohv_ppu_scalar(uint32_t ea, void* dst, uint64_t raw, unsigned size)
{
    if (quiet_on() || t_cohv_sec.active || ((uintptr_t)dst & (size - 1u))) return 0;
    COHV_STAT(CS_WRITES);
    spu_cohv_lock(ea);
    switch (size) {
    case 1: __atomic_store_n((uint8_t*)dst, (uint8_t)raw, __ATOMIC_RELAXED); break;
    case 2: __atomic_store_n((uint16_t*)dst, (uint16_t)raw, __ATOMIC_RELAXED); break;
    case 4: __atomic_store_n((uint32_t*)dst, (uint32_t)raw, __ATOMIC_RELAXED); break;
    default: __atomic_store_n((uint64_t*)dst, raw, __ATOMIC_RELAXED); break;
    }
    spu_cohv_unlock_written(ea);
    cohv_old_ppu_break(ea & ~127u);
    return 1;
}
#endif

/* ---- PPU reservations --------------------------------------------------- */
static uint32_t cohv_load_reserve(uint32_t ea, const void* p, unsigned size, uint64_t* raw)
{
    cohv_mark(ea M_ORIGIN(M_PPU,NULL));
    COHV_STAT(CS_LOAD_RESERVE);
    if (quiet_on()) quiet_ppu_attach(ea);   /* counted, in protocol mode, before the read (I5) */
    return spu_cohv_read_value(ea, p, size, raw);
}

static int cohv_store_conditional(uint32_t ea, void* p, unsigned size, uint32_t count,
                                  uint64_t expected_raw, uint64_t value_raw)
{
    const int ok = spu_cohv_store_conditional(ea, p, size, count, expected_raw, value_raw);
    COHV_STAT(ok ? CS_SC_OK : CS_SC_FAIL);
    if (ok) cohv_old_ppu_break(ea);
    return ok;
}

static int cohv_cas(uint32_t ea, void* p, unsigned size, uint64_t expected_raw, uint64_t value_raw)
{
    spu_cohv_lock(ea);
    int ok;
    if (size == 8) {
        uint64_t e = expected_raw;
        ok = __atomic_compare_exchange_n((uint64_t*)p, &e, value_raw, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    } else {
        uint32_t e = (uint32_t)expected_raw;
        ok = __atomic_compare_exchange_n((uint32_t*)p, &e, (uint32_t)value_raw, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    }
    if (ok) spu_cohv_unlock_written(ea); else spu_cohv_unlock_unchanged(ea);
    COHV_STAT(ok ? CS_SC_OK : CS_SC_FAIL);
    return ok;
}

static const spu_coh_ops s_cohv_ops = {
    cohv_getllar, cohv_putllc, cohv_putlluc, cohv_settle, cohv_wait_begin, cohv_wait_end,
    cohv_write, cohv_load_reserve, cohv_store_conditional, cohv_cas,
    cohv_section_begin, cohv_section_end,
};

/* No locks are held across line pieces. A host section may own one of them;
 * reacquiring that nonrecursive ownership would deadlock. Naturally aligned loads up to16 bytes
 * never cross a line, while unaligned loads promise only per-line observation.
 *
 * errno is preserved. Only a wait for a line can reach code that may touch it
 * (a yield, a parked mutex, a statistic), so it is saved only around waits:
 * errno is a function call on some C runtimes (on the MSVC one a fiber-local
 * lookup that also saves and restores the last error), and this runs on every
 * PPU load of a marked line. An uncontended line is taken with one attempt
 * that only touches the line's word. */
/* PS3RECOMP_PPU_READ_SNAPSHOT=1 (version counters only): a load of a marked
 * line first tries a lock-free snapshot (spu_cohv_try_read): the line's word,
 * the value, an acquire fence and the word again. It is the snapshot SPU
 * GETLLAR already takes (spu_cohv_read_line), for one aligned value. When it
 * succeeds the bytes are the line's as of one count with no writer between, so
 * they are what a reader that took the line would have read; when a writer
 * owns the line (this thread's own host section included) or the count moves,
 * the load takes the line as before. A load no longer owns the line, so an SPU
 * PUTLLC or a PPU store that meets it neither waits nor fails for it: the
 * failures it removes were never guest-required. Read once, before main. */
static int s_ppu_read_snapshot;
__attribute__((constructor)) static void ps3_spu_ppu_read_snapshot_init(void)
{
    const char* e = getenv("PS3RECOMP_PPU_READ_SNAPSHOT");
    s_ppu_read_snapshot = e && !strcmp(e, "1");
}
void ps3_spu_ppu_read_snapshot_force(int on) { s_ppu_read_snapshot = on ? 1 : 0; }

#if PS3RECOMP_MARKED_STATS
/* Direct raw/quad reads come from the generated header. Loader scalars
 * forward the lifted return address explicitly. */
int ps3_spu_ppu_read_copy(uint32_t ea,const void* src,void* dst,uint32_t size)
{
    return marked_read(ea,src,dst,size,__builtin_return_address(0));
}
int marked_read(uint32_t ea,const void* src,void* dst,unsigned size,void* caller)
{
    if (src && dst) marked_hit(ea,size,0,caller);
#else
int ps3_spu_ppu_read_copy(uint32_t ea,const void* src,void* dst,uint32_t size)
{
#endif
    if(!src||!dst||!size||size>16u||(uint64_t)ea+size>0x100000000ull)return -1;
    if(cohv_on()) {
        COHV_STAT(CS_PPU_READS);
        if(quiet_on()) {
            /* Quiet lines (spu_coh_quiet.inc, 5.2): one aligned value of a
             * plain-mode line is a plain load; a wider load first puts each
             * routed line it touches back in protocol mode. */
            if(quiet_try_load(ea,src,dst,size))return 0;
            if(!quiet_narrow(ea,size)) {
                if(spu_coh_is_reserved(ea))quiet_widen(ea);
                if(spu_coh_is_reserved(ea+size-1u))quiet_widen(ea+size-1u);
            }
        }
        if(s_ppu_read_snapshot&&spu_coh_is_reserved(ea)&&spu_cohv_try_read(ea,src,dst,size)) {
            COHV_STAT(CS_PPU_READ_SNAPS);
            return 0;
        }
    }
    if(!cohv_on()) {
        if(ps3_spu_ppu_read_marked(ea,size)&&!t_lockline_owned) {
            const int saved_errno=errno;
            spu_lockline_lock();
            memcpy(dst,src,size);
            spu_lockline_unlock();
            errno=saved_errno;
        } else {
            memcpy(dst,src,size);
        }
        return 0;
    }
    for(uint32_t off=0;off<size;) {
        const uint32_t a=ea+off,line=a&~127u;
        uint32_t n=128u-(a&127u),index;
        if(n>size-off)n=size-off;
        const int acquire=spu_coh_is_reserved(a)&&!cohv_section_index(line,&index);
        if(acquire&&!spu_cohv_try_lock(line)) {
            const int saved_errno=errno;
            spu_cohv_lock(line);
            errno=saved_errno;
        }
        memcpy((uint8_t*)dst+off,(const uint8_t*)src+off,n);
        if(acquire)spu_cohv_unlock_unchanged(line);
        if(acquire&&quiet_on())quiet_consider(line>>7);
        off+=n;
    }
    return 0;
}

int spu_coh_versions_on(void) { return cohv_on(); }

void spu_coh_versions_install(int on)
{
    spu_cohv_force(on);
    g_spu_coh_ops = on ? &s_cohv_ops : NULL;
}

/* Before main (mag-recomp sets its switch defaults in an earlier
 * constructor), and so before any reservation: the scheme never changes
 * while lines are held. */
__attribute__((constructor)) static void spu_coh_versions_init(void)
{
    if (!spu_cohv_enabled()) return;
    g_spu_coh_ops = &s_cohv_ops;
    quiet_init_from_env();
    const char* e = getenv("PS3RECOMP_COH_STATS");
    s_cohv_stats = e && !strcmp(e, "1");
    if (s_cohv_stats) { fprintf(stderr, "[coh-stats] on (every 2 s, counts since the previous line)\n"); fflush(stderr); }
}

#ifdef __cplusplus
}
#endif

#include "spu_atomic_observe.inc"
/* Per-line version counters (PS3RECOMP_COH_VERSIONS): compiled here so that
 * every target that links coherence links them, with no build changes. */
#define COHV_STAT_HOOK(which) COHV_STAT((which) == COHV_STAT_LOCK_WAIT ? CS_LOCK_WAIT : CS_READ_FALLBACK)
#include "spu_coh_version.inc"
