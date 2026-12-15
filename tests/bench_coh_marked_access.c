/*
 * Micro-benchmark: what one PPU load or store of a coherence-marked line costs,
 * path by path, under per-line version counters (PS3RECOMP_COH_VERSIONS=1).
 * Synthetic; no game content or runs.
 *
 * A "marked" line is one an SPU GETLLAR or a PPU load-reserve has touched; the
 * runtime routes every later PPU access to it out of line. The cases:
 *
 *   plain        a relaxed 8-byte store / 4-byte load (an unmarked line)
 *   cohv_write   the store through g_spu_coh_ops->write, as VM_WRITE_COH
 *                issues it (take the line, store, advance its count)
 *   read_copy    ps3_spu_ppu_read_copy taking the line, and with
 *                PS3RECOMP_PPU_READ_SNAPSHOT=1
 *   quiet        PS3RECOMP_COH_QUIET_LINES: a marked line no reservation holds
 *                (spu_coh_quiet_store / the plain-mode load), when built
 *                against a runtime that has it (-DHAVE_COH_QUIET). Built so,
 *                the line is in plain mode for every case, and cohv_write and
 *                read_copy above measure their plain-mode paths too.
 *   model_*      the store protocols considered for the quiet path, written
 *                out here (so the cost of each memory operation shows):
 *                fence = announce, full fence, check, store, clear;
 *                signal = the same with only a compiler barrier (the
 *                asymmetric-barrier variant); cas1 = one compare-and-swap to
 *                own the line, store, plain release (no count advance).
 *
 * Each case runs alone, then with a second thread that polls the same line the
 * way an SPU GETLLAR loop does (snapshot reads of the version word and the
 * data), so the version word's host cache line is shared with another core.
 *
 * Build (from the repository root; add -DHAVE_COH_QUIET for the quiet cases):
 *   cc -std=gnu17 -O2 -pthread -I include -I runtime/spu -o /tmp/bench_coh_marked_access \
 *      tests/bench_coh_marked_access.c runtime/spu/spu_coherency.c
 * Run:
 *   bench_coh_marked_access [million-iterations=20]
 * Prints ns per access.
 */
#include "spu_coherency.h"
#include "spu_coh_version.h"
#include "spu_coh_ops.h"
#include "spu_ppu_read.h"
#ifdef HAVE_COH_QUIET
#include "spu_coh_quiet.h"
#endif

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void spu_ch_wake(spu_context* ctx) { (void)ctx; }
static _Alignas(4096) uint8_t s_guest[1u << 20];
uint8_t* vm_base = s_guest;
uint32_t ppu_vm_size = sizeof(s_guest);

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static volatile uint64_t s_sink;
#define LINE 0x00080000u
#define OFF  40u

/* ---- the poller: an SPU GETLLAR loop on LINE, read-only ------------------- */
static volatile int s_poll_run;
static void* poller(void* arg)
{
    (void)arg;
    uint8_t snap[128];
    uint64_t acc = 0;
    while (__atomic_load_n(&s_poll_run, __ATOMIC_RELAXED)) {
        acc += spu_cohv_read_line(LINE, vm_base + LINE, snap);
        for (int i = 0; i < 64; i++) __asm__ __volatile__("" ::: "memory");
    }
    s_sink += acc;
    return NULL;
}

/* ---- models ---------------------------------------------------------------- */
static unsigned char s_model_proto[1u << 15];   /* protocol-mode bit per line */
static _Alignas(64) uint32_t s_model_slot;      /* this thread's announce word */

static inline int model_store_fence(uint32_t ea, uint64_t v)
{
    const uint32_t l = ea >> 7;
    __atomic_store_n(&s_model_slot, l + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if ((__atomic_load_n(&s_model_proto[(l >> 3) & 0x7FFFu], __ATOMIC_RELAXED) >> (l & 7)) & 1u) {
        __atomic_store_n(&s_model_slot, 0u, __ATOMIC_RELAXED);
        return 0;
    }
    __atomic_store_n((uint64_t*)(vm_base + ea), v, __ATOMIC_RELAXED);
    __atomic_store_n(&s_model_slot, 0u, __ATOMIC_RELEASE);
    return 1;
}

static inline int model_store_signal(uint32_t ea, uint64_t v)
{
    const uint32_t l = ea >> 7;
    __atomic_store_n(&s_model_slot, l + 1u, __ATOMIC_RELAXED);
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    if ((__atomic_load_n(&s_model_proto[(l >> 3) & 0x7FFFu], __ATOMIC_RELAXED) >> (l & 7)) & 1u) {
        __atomic_store_n(&s_model_slot, 0u, __ATOMIC_RELAXED);
        return 0;
    }
    __atomic_store_n((uint64_t*)(vm_base + ea), v, __ATOMIC_RELAXED);
    __atomic_store_n(&s_model_slot, 0u, __ATOMIC_RELEASE);
    return 1;
}

static inline void model_store_cas1(uint32_t ea, uint64_t v)
{
    uint32_t* w = spu_cohv_word(ea);
    uint32_t cur = __atomic_load_n(w, __ATOMIC_RELAXED);
    while (!__atomic_compare_exchange_n(w, &cur, (cur & ~SPU_COHV_WRITING) | SPU_COHV_WRITING, 1,
                                        __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
        cur &= ~SPU_COHV_WRITING;
    __atomic_store_n((uint64_t*)(vm_base + ea), v, __ATOMIC_RELAXED);
    __atomic_store_n(w, cur & ~SPU_COHV_WRITING, __ATOMIC_RELEASE);
}

static inline uint32_t model_load_quiet(uint32_t ea)
{
    const uint32_t l = ea >> 7;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if ((__atomic_load_n(&s_model_proto[(l >> 3) & 0x7FFFu], __ATOMIC_RELAXED) >> (l & 7)) & 1u) return 0;
    return __atomic_load_n((const uint32_t*)(vm_base + ea), __ATOMIC_RELAXED);
}

/* VM_WRITE_COH's marked branch, minus the diagnostics: the bitmap test, the
 * ops table, the indirect call. */
static __attribute__((noinline)) void store_cohv(uint32_t ea, uint64_t v)
{
    if (spu_coh_is_reserved(ea) && g_spu_coh_ops)
        g_spu_coh_ops->write(ea, vm_base + ea, &v, 8, 0);
    else
        memcpy(vm_base + ea, &v, 8);
}

/* ---- cases ----------------------------------------------------------------- */
enum { C_PLAIN_ST, C_COHV_ST, C_FENCE_ST, C_SIGNAL_ST, C_CAS1_ST, C_QUIET_ST,
       C_PLAIN_LD, C_COPY_LD, C_SNAP_LD, C_MODEL_LD, C_QUIET_LD, C_N };
static const char* const k_name[C_N] = {
    "plain store", "cohv_write store", "model fence store", "model signal store", "model cas1 store",
    "quiet store", "plain load", "read_copy load (takes line)", "read_copy load (snapshot)",
    "model quiet load", "quiet load" };

static double run_case(int c, uint64_t n)
{
    const uint32_t ea = LINE + OFF;
    uint64_t acc = 0;
    uint32_t v32 = 0;
    ps3_spu_ppu_read_snapshot_force(c == C_SNAP_LD);
    const double t0 = now_s();
    switch (c) {
    case C_PLAIN_ST:  for (uint64_t i = 0; i < n; i++) __atomic_store_n((uint64_t*)(vm_base + ea), i, __ATOMIC_RELAXED); break;
    case C_COHV_ST:   for (uint64_t i = 0; i < n; i++) store_cohv(ea, i); break;
    case C_FENCE_ST:  for (uint64_t i = 0; i < n; i++) acc += model_store_fence(ea, i); break;
    case C_SIGNAL_ST: for (uint64_t i = 0; i < n; i++) acc += model_store_signal(ea, i); break;
    case C_CAS1_ST:   for (uint64_t i = 0; i < n; i++) model_store_cas1(ea, i); break;
#ifdef HAVE_COH_QUIET
    case C_QUIET_ST:  for (uint64_t i = 0; i < n; i++) { const uint64_t r = i; acc += spu_coh_quiet_store(ea, vm_base + ea, &r, 8); } break;
    case C_QUIET_LD:  for (uint64_t i = 0; i < n; i++) { (void)ps3_spu_ppu_read_copy(ea, vm_base + ea, &v32, 4); acc += v32; } break;
#endif
    case C_PLAIN_LD:  for (uint64_t i = 0; i < n; i++) acc += __atomic_load_n((const uint32_t*)(vm_base + ea), __ATOMIC_RELAXED); break;
    case C_COPY_LD:
    case C_SNAP_LD:   for (uint64_t i = 0; i < n; i++) { (void)ps3_spu_ppu_read_copy(ea, vm_base + ea, &v32, 4); acc += v32; } break;
    case C_MODEL_LD:  for (uint64_t i = 0; i < n; i++) acc += model_load_quiet(ea); break;
    default: return -1;
    }
    const double t1 = now_s();
    s_sink += acc;
    ps3_spu_ppu_read_snapshot_force(0);
    return (t1 - t0) * 1e9 / (double)n;
}

int main(int argc, char** argv)
{
    const uint64_t n = (uint64_t)(argc > 1 ? atof(argv[1]) : 20.0) * 1000000ull;
    spu_coh_versions_install(1);
    spu_coh_reserve(NULL, LINE);   /* marks the line */
    if (!spu_coh_is_reserved(LINE)) { fprintf(stderr, "line not marked\n"); return 1; }
#ifdef HAVE_COH_QUIET
    spu_coh_quiet_force(1);
    spu_coh_quiet_force_demote(LINE);   /* no holder: plain mode */
#endif
    double r[2][C_N];
    for (int contended = 0; contended < 2; contended++) {
        pthread_t t;
        if (contended) { s_poll_run = 1; pthread_create(&t, NULL, poller, NULL); }
        for (int c = 0; c < C_N; c++) {
            (void)run_case(c, n / 10);   /* warm */
            r[contended][c] = run_case(c, n);
        }
        if (contended) { s_poll_run = 0; pthread_join(t, NULL); }
    }
    printf("%-30s %12s %16s\n", "ns per access", "alone", "SPU polling line");
    for (int c = 0; c < C_N; c++) {
        if (r[0][c] < 0) continue;
        printf("%-30s %12.2f %16.2f\n", k_name[c], r[0][c], r[1][c]);
    }
    return 0;
}
