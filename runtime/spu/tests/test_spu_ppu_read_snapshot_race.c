/*
 * PPU loads of a marked line racing SPU PUTLLC commits and PPU stores to the
 * same line, for real, on host threads (ps3_spu_ppu_read_copy in
 * runtime/spu/spu_coherency.c, spu_cohv_try_read in spu_coh_version.inc).
 *
 * A marked line's PPU load either takes the line (the default) or, with
 * PS3RECOMP_PPU_READ_SNAPSHOT=1 under per-line version counters, first tries a
 * lock-free snapshot. Either way a load must see the line as of one moment
 * between whole writes. On one line, at the same time:
 *  - SPU threads each run GETLLAR, write the next commit number into all eight
 *    words of the first half of the line and PUTLLC, retrying until the commit
 *    succeeds; after each commit they publish its number;
 *  - a PPU thread stores an increasing sequence into the ninth word with
 *    vm_write64 (the coherent store path), publishing each value after its
 *    store;
 *  - PPU reader threads load 4, 8 and 16 bytes of the line through
 *    ps3_spu_ppu_read_copy.
 * Every 8-byte value carries its number twice (high word n, low word n ^ key),
 * and the line's copy of a commit stores its words in a fixed order, the
 * first one last. A reader checks that:
 *  - no 8-byte or 16-byte load is torn (each value well formed; a 16-byte
 *    load's two values from one commit);
 *  - no load is stale: the number it sees is at least the last one published
 *    before the load began (a completed PUTLLC or store is never missed);
 *  - numbers never go backwards across one thread's loads, whichever word
 *    they come from (a load that saw part of a commit in progress, then an
 *    older word, would).
 * A snapshot that ignored a writer's ownership, or did not re-check the count
 * after its copy, fails these within a run.
 *
 * Each scheme runs on a line of its own: the lock-line scheme, then version
 * counters with the snapshot off and on.
 *
 * Build (as test_spu_ppu_line_race.c):
 *   cc -std=gnu17 -O2 -I include -I runtime/spu -I runtime/platform \
 *      -o /tmp/test_spu_ppu_read_snapshot_race \
 *      runtime/spu/tests/test_spu_ppu_read_snapshot_race.c \
 *      runtime/spu/spu_drain.c runtime/spu/spu_lockstep.c \
 *      runtime/spu/spu_coherency.c runtime/spu/spu_workload.c \
 *      runtime/spu/spurs_policy.c runtime/spu/spurs_job.c \
 *      runtime/spu/spu_tsp_weak.c runtime/spu/spu_vm_pagemap.c \
 *      runtime/spu/spurs_policy_blob_weak.c runtime/spu/spu_interp.c \
 *      runtime/platform/win32_compat.c -lpthread -lm
 *
 * Optional argument: a multiplier for the iteration counts (default 1).
 * Exit code 0 if all passed, 1 if any failed.
 */

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t g_guest_mem[1u << 20];
uint8_t* vm_base = g_guest_mem;
uint32_t ppu_vm_size = 0;
struct spu_context;
void* ps3_jobio_active;
void ps3_jobio_event(struct spu_context* c, uint32_t k, uint32_t cmd, uint32_t lsa, uint64_t ea, uint32_t n, const uint8_t* b, uint32_t x)
{ (void)c; (void)k; (void)cmd; (void)lsa; (void)ea; (void)n; (void)b; (void)x; }

#include "../spu_channels.c"
#include "../../ppu/ppu_memory.h"
#include "../spu_coh_quiet.h"
#include "../spu_ppu_read.h"

static int g_pass, g_fail;
static const char* g_current = "(none)";
#define TEST(name) g_current = (name)
#define CHECK_EQ_U32(actual, expected) do {                       \
    uint32_t _a = (uint32_t)(actual), _e = (uint32_t)(expected);  \
    if (_a == _e) { g_pass++; }                                   \
    else {                                                        \
        g_fail++;                                                 \
        fprintf(stderr, "FAIL: %s\n  at %s:%d: %s\n"              \
                        "  actual   %u\n  expected %u\n",         \
                g_current, __FILE__, __LINE__, #actual, _a, _e);  \
    }                                                             \
} while (0)

enum { SPU_WORDS = 8, PPU_WORD = 0x40, NSPU = 3, NREAD = 2, LSA = 0x1000 };
#define KEY 0xA5C3F00Du

static spu_context g_spu[NSPU];
static uint32_t g_line;
static unsigned g_spu_iters, g_ppu_stores;
static atomic_int g_go, g_writers_left;
static atomic_uint g_spu_done, g_ppu_done;   /* last published commit / store */
static atomic_uint g_torn, g_stale, g_backwards, g_reads;

static uint64_t pack(uint32_t n) { return (uint64_t)n << 32 | (uint32_t)(n ^ KEY); }
static int well_formed(uint64_t v, uint32_t* n)
{
    *n = (uint32_t)(v >> 32);
    return (uint32_t)v == (*n ^ KEY);
}

static void wrch(spu_context* ctx, uint32_t channel, uint32_t v) { spu_wrch(ctx, channel, spu_make_preferred_u32(v)); }
static uint32_t spu_atomic(spu_context* ctx, uint32_t cmd)
{
    wrch(ctx, MFC_LSA, LSA);
    wrch(ctx, MFC_EAH, 0);
    wrch(ctx, MFC_EAL, g_line);
    wrch(ctx, MFC_Cmd, cmd);
    return spu_rdch(ctx, MFC_RdAtomicStat)._u32[0];
}

static void wait_go(void) { while (!atomic_load_explicit(&g_go, memory_order_acquire)) { } }

/* Quiet coherence lines (PS3RECOMP_COH_QUIET_LINES): the SPU contexts detach
 * after each commit and pause now and then, and a demoter thread puts the line
 * in plain mode whenever nothing holds it, so plain stores and loads race the
 * promotions back to the protocol. */
static int g_quiet;
static atomic_int g_qstop;
static atomic_uint g_qdemotes;
static unsigned long long g_qd_total, g_qp_total;
static void* demoter_thread(void* arg)
{
    (void)arg;
    while (!atomic_load_explicit(&g_qstop, memory_order_acquire))
        if (spu_coh_quiet_force_demote(g_line)) atomic_fetch_add(&g_qdemotes, 1);
    return NULL;
}
static void quiet_after_commit(spu_context* ctx, unsigned i)
{
    if (!g_quiet) return;
    spu_coh_unregister(ctx);
    if ((i & 7u) == 0) { static volatile unsigned sink; (void)sink; for (unsigned k = (i * 2654435761u) >> 18; k; k--) sink = k; }
}

static void publish_max(atomic_uint* p, uint32_t n)
{
    uint32_t cur = atomic_load_explicit(p, memory_order_relaxed);
    while (cur < n && !atomic_compare_exchange_weak_explicit(p, &cur, n, memory_order_release, memory_order_relaxed)) { }
}

static void* spu_thread(void* arg)
{
    spu_context* ctx = (spu_context*)arg;
    wait_go();
    for (unsigned i = 0; i < g_spu_iters; i++) {
        for (;;) {
            spu_atomic(ctx, MFC_GETLLAR_CMD);
            uint64_t* w = (uint64_t*)(ctx->ls + LSA);
            uint32_t n;
            if (!well_formed(w[0], &n)) atomic_fetch_add(&g_torn, 1);
            for (unsigned k = 0; k < SPU_WORDS; k++) w[k] = pack(n + 1);   /* the PPU word is kept */
            if (spu_atomic(ctx, MFC_PUTLLC_CMD) == 0) { publish_max(&g_spu_done, n + 1); break; }
        }
        quiet_after_commit(ctx, i);
    }
    atomic_fetch_sub(&g_writers_left, 1);
    return NULL;
}

static void* ppu_store_thread(void* arg)
{
    (void)arg;
    wait_go();
    for (uint32_t v = 1; v <= g_ppu_stores; v++) {
        vm_write64(g_line + PPU_WORD, pack(v));
        atomic_store_explicit(&g_ppu_done, v, memory_order_release);
        for (unsigned k = 0; k < 64; k++) atomic_signal_fence(memory_order_seq_cst);
    }
    atomic_fetch_sub(&g_writers_left, 1);
    return NULL;
}

static uint64_t load_raw64(uint32_t ea)
{
    uint64_t v;
    if (ps3_spu_ppu_read_copy(ea, vm_base + ea, &v, 8) != 0) abort();
    return v;
}

static void* reader_thread(void* arg)
{
    const unsigned id = (unsigned)(uintptr_t)arg;
    uint32_t spu_seen = 0, ppu_seen = 0;
    wait_go();
    for (unsigned i = id; atomic_load_explicit(&g_writers_left, memory_order_acquire) > 0; i++) {
        const uint32_t spu_floor = atomic_load_explicit(&g_spu_done, memory_order_acquire);
        const uint32_t ppu_floor = atomic_load_explicit(&g_ppu_done, memory_order_acquire);
        const unsigned word = (i * 5u) % SPU_WORDS;   /* every word, in a scattered order */
        uint32_t n;
        switch (i % 4u) {
        case 0: {   /* 8 bytes of the SPU half (host order: written raw by the SPU) */
            if (!well_formed(load_raw64(g_line + word * 8u), &n)) { atomic_fetch_add(&g_torn, 1); continue; }
            break; }
        case 1: {   /* 16 bytes: both values from one commit */
            const uint32_t ea = g_line + (word & ~1u) * 8u;
            uint64_t q[2]; uint32_t m;
            if (ps3_spu_ppu_read_copy(ea, vm_base + ea, q, 16) != 0) abort();
            if (!well_formed(q[0], &n) || !well_formed(q[1], &m) || n != m) { atomic_fetch_add(&g_torn, 1); continue; }
            break; }
        case 2: {   /* 4 bytes: the number word of one value */
            const uint64_t probe = 1;
            const int little = *(const uint8_t*)&probe == 1;
            const uint32_t at = g_line + word * 8u + (little ? 4u : 0u);   /* the host u64's high half */
            if (ps3_spu_ppu_read_copy(at, vm_base + at, &n, 4) != 0) abort();
            break; }
        default: {  /* the PPU's word: big-endian guest value */
            uint32_t v;
            if (!well_formed(__builtin_bswap64(load_raw64(g_line + PPU_WORD)), &v)) { atomic_fetch_add(&g_torn, 1); continue; }
            if (v < ppu_floor) atomic_fetch_add(&g_stale, 1);
            if (v < ppu_seen) atomic_fetch_add(&g_backwards, 1);
            ppu_seen = v;
            atomic_fetch_add_explicit(&g_reads, 1, memory_order_relaxed);
            continue; }
        }
        if (n < spu_floor) atomic_fetch_add(&g_stale, 1);
        if (n < spu_seen) atomic_fetch_add(&g_backwards, 1);
        spu_seen = n;
        atomic_fetch_add_explicit(&g_reads, 1, memory_order_relaxed);
    }
    return NULL;
}

static void race(const char* scheme, uint32_t line, unsigned mult)
{
    g_line = line;
    uint64_t* w = (uint64_t*)(g_guest_mem + line);
    for (unsigned k = 0; k < SPU_WORDS; k++) w[k] = pack(0);
    w[PPU_WORD / 8] = __builtin_bswap64(pack(0));
    g_spu_iters = 20000u * mult;
    g_ppu_stores = 40000u * mult;
    atomic_store(&g_go, 0);
    atomic_store(&g_writers_left, NSPU + 1);
    atomic_store(&g_spu_done, 0);
    atomic_store(&g_ppu_done, 0);
    atomic_store(&g_torn, 0);
    atomic_store(&g_stale, 0);
    atomic_store(&g_backwards, 0);
    atomic_store(&g_reads, 0);
    pthread_t t[NSPU + 1 + NREAD];
    for (unsigned i = 0; i < NSPU; i++) {
        spu_context_init(&g_spu[i], 0);
        g_spu[i].spu_id = i;
    }
    /* Mark the line before anything races on it, as a game's first GETLLAR does. */
    spu_atomic(&g_spu[0], MFC_GETLLAR_CMD);
    char name[160];
    snprintf(name, sizeof name, "%s: the line is marked", scheme);
    TEST(name);
    CHECK_EQ_U32(ps3_spu_ppu_read_marked(line, 8), 1);
    for (unsigned i = 0; i < NSPU; i++) pthread_create(&t[i], NULL, spu_thread, &g_spu[i]);
    pthread_create(&t[NSPU], NULL, ppu_store_thread, NULL);
    for (unsigned i = 0; i < NREAD; i++) pthread_create(&t[NSPU + 1 + i], NULL, reader_thread, (void*)(uintptr_t)i);
    pthread_t dem;
    const unsigned long long q_d0 = spu_coh_quiet_demotions(), q_p0 = spu_coh_quiet_promotions();
    atomic_store(&g_qstop, 0);
    if (g_quiet) pthread_create(&dem, NULL, demoter_thread, NULL);
    atomic_store_explicit(&g_go, 1, memory_order_release);
    for (unsigned i = 0; i < NSPU + 1 + NREAD; i++) pthread_join(t[i], NULL);
    atomic_store_explicit(&g_qstop, 1, memory_order_release);
    if (g_quiet) {
        pthread_join(dem, NULL);
        const unsigned long long qd = spu_coh_quiet_demotions() - q_d0, qp = spu_coh_quiet_promotions() - q_p0;
        printf("%s: %llu demotions, %llu promotions\n", scheme, qd, qp);
        g_qd_total += qd; g_qp_total += qp;   /* coverage, checked over the rounds in main */
    }

    uint32_t n;
    snprintf(name, sizeof name, "%s: every SPU commit and PPU store landed", scheme);
    TEST(name);
    CHECK_EQ_U32(well_formed(w[0], &n) && n == NSPU * g_spu_iters, 1);
    CHECK_EQ_U32(well_formed(__builtin_bswap64(w[PPU_WORD / 8]), &n) && n == g_ppu_stores, 1);
    snprintf(name, sizeof name, "%s: no PPU load is torn", scheme);
    TEST(name);
    CHECK_EQ_U32(atomic_load(&g_torn), 0);
    snprintf(name, sizeof name, "%s: no PPU load misses a completed commit or store", scheme);
    TEST(name);
    CHECK_EQ_U32(atomic_load(&g_stale), 0);
    snprintf(name, sizeof name, "%s: no PPU load goes back to an older commit", scheme);
    TEST(name);
    CHECK_EQ_U32(atomic_load(&g_backwards), 0);
    printf("%s: %u checked loads\n", scheme, atomic_load(&g_reads));
}

int main(int argc, char** argv)
{
    const unsigned mult = argc > 1 && atoi(argv[1]) > 0 ? (unsigned)atoi(argv[1]) : 1u;
    spu_coh_versions_install(0);
    ps3_spu_ppu_read_snapshot_force(0);
    race("lock-line scheme", 0x00030000u, mult);
    spu_coh_versions_install(1);
    race("version counters, loads take the line", 0x00030400u, mult);
    ps3_spu_ppu_read_snapshot_force(1);
    race("version counters, lock-free snapshot loads", 0x00030800u, mult);
    ps3_spu_ppu_read_snapshot_force(0);
    /* Quiet lines, modes 1 and 2 (mode 2 runs as mode 1 without a process-wide
     * barrier), with protocol-mode loads taking the line and then snapshots. */
    g_quiet = 1;
    race(spu_coh_quiet_force(1) == 1 ? "version counters, quiet lines mode 1" : "quiet lines off?", 0x00030C00u, mult);
    ps3_spu_ppu_read_snapshot_force(1);
    race(spu_coh_quiet_force(2) == 2 ? "version counters, quiet lines mode 2, snapshot loads"
                                     : "version counters, quiet lines mode 2 (ran as 1), snapshot loads", 0x00031000u, mult);
    /* A loaded host may give the demoter few chances in one round: more rounds,
     * on fresh lines, until the races have crossed demotion and promotion
     * often enough to mean something. */
    for (uint32_t r = 0; r < 6 && (g_qd_total < 100 || g_qp_total < 100); r++)
        race("version counters, quiet lines (extra round)", 0x00031400u + r * 0x400u, mult);
    TEST("quiet lines: the lines went quiet and came back during the races");
    CHECK_EQ_U32(g_qd_total >= 100 && g_qp_total >= 100, 1);
    ps3_spu_ppu_read_snapshot_force(0);
    spu_coh_quiet_force(0);
    g_quiet = 0;
    spu_coh_versions_install(0);

    printf("\nPPU marked-line load race tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}

/* ---------------------------------------------------------------------------
 * The runtime beyond the SPU channel layer, stubbed (as test_spu_lockline_peer.c).
 * -----------------------------------------------------------------------*/
void ppu_resv_break_store(uint64_t ea)                 { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
unsigned long long ps3_ms_now(void)                    { return 0; }
uint32_t g_ww_lo = 0xFFFFFFFFu, g_ww_hi = 0;
int      g_resv_store_active = 0;
uint32_t g_barrier_sync_watch = 0;
void (*g_spurs_kernel_hook)(uint32_t) = 0;
uint32_t g_ydkj_spurs_ctx_ea = 0;
uint32_t g_ydkj_real_spurs_ea = 0;
uint32_t g_ydkj_real_taskset_ea = 0;
uint32_t g_ydkj_real_taskid = 0;
void spurs_ef_set_from_spu(uint32_t ea, uint16_t bits) { (void)ea; (void)bits; }
void ydkj_wake_all_event_flags(void)                   { }
void spurs_pm_build_context(spu_context* c, uint32_t a, uint32_t b, uint32_t d) { (void)c; (void)a; (void)b; (void)d; }
uint32_t g_spu_image_src_ea, g_spu_image_ls_start, g_spu_image_span;
void spu_thread_publish_ctx(uint32_t tid, void* ctx) { (void)tid; (void)ctx; }
