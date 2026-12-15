/*
 * PPU and SPU writers racing on one 128-byte line, for real, on host threads
 * (runtime/spu/spu_channels.c, runtime/spu/spu_coherency.c,
 * runtime/ppu/ppu_memory.h).
 *
 * test_spu_coherency.c and test_spu_lockline_peer.c pin each rule of the
 * lock-line protocol one step at a time. This runs the protocol under
 * contention and checks what the guest would see: no write is lost.
 *
 * On one line, at the same time:
 *  - SPU threads each run GETLLAR, add one to two words (an SPU-only counter
 *    and a counter the PPU shares) and PUTLLC, retrying until the commit
 *    succeeds;
 *  - a PPU thread adds one to the shared counter with lwarx/stwcx;
 *  - a PPU thread stores an increasing sequence with plain stores
 *    (vm_write32 and vm_write16) into words no SPU changes, pausing between
 *    stores so that SPU commits succeed in between.
 *
 * A PUTLLC that commits over a PPU store (its compare and its copy not
 * excluding the store) writes the old sequence value back: the storing thread
 * then finds something other than its last store before its next one, or an
 * SPU sees the sequence go down. A commit or a store-conditional that is lost
 * or doubled leaves a counter off its exact total. Every one of those is
 * checked.
 *
 * Both coherence schemes run: the lock-line scheme (the default) and the
 * per-line version counters (PS3RECOMP_COH_VERSIONS=1), each on a line of its
 * own. A run takes well under a second. PPU stores that skip the coherence
 * path (either scheme) and a versioned PPU write that does not move the line's
 * version fail every run, on macOS arm64 and in a two-CPU Linux container; a
 * stwcx that takes neither the lock nor the line's version fails most runs.
 *
 * Build:
 *   cc -std=gnu17 -O2 -I include -I runtime/spu -I runtime/platform \
 *      -o /tmp/test_spu_ppu_line_race \
 *      runtime/spu/tests/test_spu_ppu_line_race.c \
 *      runtime/spu/spu_drain.c runtime/spu/spu_lockstep.c \
 *      runtime/spu/spu_coherency.c runtime/spu/spu_workload.c \
 *      runtime/spu/spurs_policy.c runtime/spu/spurs_job.c \
 *      runtime/spu/spu_tsp_weak.c runtime/spu/spu_vm_pagemap.c \
 *      runtime/spu/spurs_policy_blob_weak.c runtime/spu/spu_interp.c \
 *      runtime/platform/win32_compat.c -lpthread -lm
 *
 * Optional arguments: a multiplier for the iteration counts (default 1), for
 * longer local soaks, and the PPU's pause between stores (default 200 spins).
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

/* The SPU channel layer (spu_mfc_atomic is file-static), then the real PPU
 * store and store-conditional path. */
#include "../spu_channels.c"
#include "../../ppu/ppu_memory.h"
#include "../spu_coh_quiet.h"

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

/* Words of the line (big-endian u32 unless noted). */
enum {
    W_SPU = 0x00,     /* SPU-only counter            */
    W_SHARED = 0x08,  /* SPU PUTLLC + PPU stwcx      */
    W_SEQ = 0x40,     /* PPU-only plain-store sequence */
    H_SEQ = 0x52,     /* PPU-only u16 sequence (vm_write16) */
};
enum { NSPU = 3, LSA = 0x1000 };

static spu_context g_spu[NSPU];   /* 256 KB of local store each: not on the stack */
static uint32_t g_line;
static unsigned g_spu_iters, g_ppu_sc_iters, g_ppu_stores, g_ppu_pause = 200;
static atomic_int g_go;
static atomic_uint g_rollbacks, g_seq_backwards, g_putllc_fails;

static uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void put_be32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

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

static void* spu_thread(void* arg)
{
    spu_context* ctx = (spu_context*)arg;
    uint32_t seq_seen = 0;
    wait_go();
    for (unsigned i = 0; i < g_spu_iters; i++) {
        for (;;) {
            spu_atomic(ctx, MFC_GETLLAR_CMD);
            uint8_t* l = ctx->ls + LSA;
            const uint32_t seq = be32(l + W_SEQ);
            if (seq < seq_seen) atomic_fetch_add(&g_seq_backwards, 1);
            seq_seen = seq;
            put_be32(l + W_SPU, be32(l + W_SPU) + 1);
            put_be32(l + W_SHARED, be32(l + W_SHARED) + 1);
            if (spu_atomic(ctx, MFC_PUTLLC_CMD) == 0) break;   /* 0 = PUTLLC succeeded */
            atomic_fetch_add_explicit(&g_putllc_fails, 1, memory_order_relaxed);
        }
        quiet_after_commit(ctx, i);
    }
    return NULL;
}

static void* ppu_sc_thread(void* arg)
{
    (void)arg;
    static ppu_context ctx;   /* one thread uses it */
    memset(&ctx, 0, sizeof ctx);
    wait_go();
    for (unsigned i = 0; i < g_ppu_sc_iters; i++) {
        uint32_t v;
        do v = ppu_lwarx(&ctx, g_line + W_SHARED);
        while (!ppu_stwcx(&ctx, g_line + W_SHARED, v + 1));
    }
    return NULL;
}

static void* ppu_store_thread(void* arg)
{
    (void)arg;
    wait_go();
    for (uint32_t v = 1; v <= g_ppu_stores; v++) {
        /* only this thread writes these words, so until its next store they
         * must hold what it stored last: anything else was written back over
         * that store by a commit that did not exclude it */
        if (vm_read32(g_line + W_SEQ) != v - 1 || vm_read16(g_line + H_SEQ) != (uint16_t)(v - 1))
            atomic_fetch_add(&g_rollbacks, 1);
        vm_write32(g_line + W_SEQ, v);
        vm_write16(g_line + H_SEQ, (uint16_t)v);
        /* a pause, so SPU commits succeed between the stores: back to back,
         * the stores change the line under every reservation and no PUTLLC
         * gets to the commit the stores have to be excluded from */
        for (unsigned k = 0; k < g_ppu_pause; k++) atomic_signal_fence(memory_order_seq_cst);
    }
    return NULL;
}

static void race(const char* scheme, uint32_t line, unsigned mult)
{
    g_line = line;
    memset(g_guest_mem + line, 0, 128);
    g_spu_iters = 20000u * mult;
    g_ppu_sc_iters = 20000u * mult;
    g_ppu_stores = 60000u * mult;
    atomic_store(&g_go, 0);
    atomic_store(&g_rollbacks, 0);
    atomic_store(&g_seq_backwards, 0);
    atomic_store(&g_putllc_fails, 0);
    pthread_t t[NSPU + 2];
    for (unsigned i = 0; i < NSPU; i++) {
        spu_context_init(&g_spu[i], 0);
        g_spu[i].spu_id = i;
        pthread_create(&t[i], NULL, spu_thread, &g_spu[i]);
    }
    pthread_create(&t[NSPU], NULL, ppu_sc_thread, NULL);
    pthread_create(&t[NSPU + 1], NULL, ppu_store_thread, NULL);
    pthread_t dem;
    const unsigned long long q_d0 = spu_coh_quiet_demotions(), q_p0 = spu_coh_quiet_promotions();
    atomic_store(&g_qstop, 0);
    if (g_quiet) pthread_create(&dem, NULL, demoter_thread, NULL);
    atomic_store_explicit(&g_go, 1, memory_order_release);
    for (unsigned i = 0; i < NSPU + 2; i++) pthread_join(t[i], NULL);
    atomic_store_explicit(&g_qstop, 1, memory_order_release);
    if (g_quiet) {
        pthread_join(dem, NULL);
        const unsigned long long qd = spu_coh_quiet_demotions() - q_d0, qp = spu_coh_quiet_promotions() - q_p0;
        printf("%s: %llu demotions, %llu promotions\n", scheme, qd, qp);
        g_qd_total += qd; g_qp_total += qp;   /* coverage, checked over the rounds in main */
    }

    const uint8_t* l = g_guest_mem + line;
    char name[160];
    snprintf(name, sizeof name, "%s: every SPU PUTLLC increment is kept", scheme);
    TEST(name);
    CHECK_EQ_U32(be32(l + W_SPU), NSPU * g_spu_iters);
    snprintf(name, sizeof name, "%s: SPU PUTLLC and PPU stwcx increments of one word are all kept", scheme);
    TEST(name);
    CHECK_EQ_U32(be32(l + W_SHARED), NSPU * g_spu_iters + g_ppu_sc_iters);
    snprintf(name, sizeof name, "%s: no PUTLLC writes a PPU store back over", scheme);
    TEST(name);
    CHECK_EQ_U32(atomic_load(&g_rollbacks), 0);
    CHECK_EQ_U32(atomic_load(&g_seq_backwards), 0);
    CHECK_EQ_U32(be32(l + W_SEQ), g_ppu_stores);
    CHECK_EQ_U32((uint32_t)l[H_SEQ] << 8 | l[H_SEQ + 1], g_ppu_stores & 0xFFFFu);
    printf("%s: %u PUTLLC retries\n", scheme, atomic_load(&g_putllc_fails));
}

int main(int argc, char** argv)
{
    const unsigned mult = argc > 1 && atoi(argv[1]) > 0 ? (unsigned)atoi(argv[1]) : 1u;
    if (argc > 2) g_ppu_pause = (unsigned)atoi(argv[2]);
    spu_coh_versions_install(0);
    race("lock-line scheme", 0x00030000u, mult);
    spu_coh_versions_install(1);
    race("version counters", 0x00030400u, mult);
    /* Quiet lines, modes 1 and 2 (mode 2 runs as mode 1 without a process-wide barrier). */
    g_quiet = 1;
    race(spu_coh_quiet_force(1) == 1 ? "version counters, quiet lines mode 1" : "quiet lines off?", 0x00030800u, mult);
    race(spu_coh_quiet_force(2) == 2 ? "version counters, quiet lines mode 2" : "version counters, quiet lines mode 2 (ran as 1)",
         0x00030C00u, mult);
    /* A loaded host may give the demoter few chances in one round: more rounds,
     * on fresh lines, until the races have crossed demotion and promotion
     * often enough to mean something. */
    for (uint32_t r = 0; r < 6 && (g_qd_total < 100 || g_qp_total < 100); r++)
        race("version counters, quiet lines (extra round)", 0x00031000u + r * 0x400u, mult);
    TEST("quiet lines: the lines went quiet and came back during the races");
    CHECK_EQ_U32(g_qd_total >= 100 && g_qp_total >= 100, 1);
    spu_coh_quiet_force(0);
    g_quiet = 0;
    spu_coh_versions_install(0);

    printf("\nPPU/SPU same-line race tests: %d passed, %d failed\n", g_pass, g_fail);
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
