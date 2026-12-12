/* Micro-benchmark: the native WWS job manager's per-job cost for jobs that a
 * native payload handler completes, through the real SPURS initializer,
 * coordinator, workers, policy runner, MFC engine and drain. Manufactured job
 * list, records, module and inputs only; no title data.
 *
 * Each job reserves a large module set (a module copy of MODULE_KB KiB, read
 * and shareable), a double-buffered input set filled by a gather list, and a
 * work buffer, like a geometry job. A payload hook stands in for a native
 * handler: it asks for its input and work buffers, releases the work buffer
 * and calls finish through the job API services, and never runs module code.
 *
 * argv: lanes (1..5), jobs per batch, batches. Prints one "result" line. Run
 * by tools/bench_wwsjm_jobs.py, which also sets the switches under test. */
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

uint8_t* vm_base;
uint32_t ppu_vm_size;
#include "cellSpurs.c"
#include "spurs_native_pm.h"
#include "spu_helpers.h"
void spu_indirect_branch(spu_context*);
void spu_drain_call(spu_context*, uint32_t);
void spu_begin_image(int);
void spu_register_function(uint32_t, void (*)(spu_context*));
uint32_t g_barrier_sync_watch, g_spu_image_src_ea, g_spu_image_ls_start, g_spu_image_span;
int g_resv_store_active;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
unsigned long long ps3_ms_now(void) { return spurs_lat_now() / 1000000ull; }

enum {
    GUEST = 32u << 20, SPURS_EA = 0x100000, PM_EA = 0x200000, PM_SIZE = 0x200, LIST_EA = 0x300000,
    ARR_EA = 0x310000, CAP = 4096, REC_EA = 0x400000, GLIST_EA = 0x800000, IN_EA = 0x900000,
    OUT_EA = 0xC00000, MOD_EA = 0x1000000, MODULE_KB = 96, ENTRY = 0x30,
    WID = 3, IMAGE = 61, JOB_SITE = 0x3D000, GATHER = 6
};

static void be32w(uint32_t ea, uint32_t v) { vm_write32(ea, v); }
static void be16w(uint32_t ea, uint16_t v) { vm_base[ea] = (uint8_t)(v >> 8); vm_base[ea + 1] = (uint8_t)v; }
static uint16_t be16r(uint32_t ea) { return (uint16_t)(vm_base[ea] << 8 | vm_base[ea + 1]); }

static uint16_t s_size;

/* One record shared by every job: commands, then the parameter data. */
static void build_record(void)
{
    const uint32_t rec = REC_EA;
    unsigned n = 0;
#define CMD(w0, w1) do { be32w(rec + 8 * n, (w0)); be32w(rec + 8 * n + 4, (w1)); n++; } while (0)
    CMD(0x00000200, 0x10000100u | (MODULE_KB + 8u) << 16);              /* set 0: module pages at 16 */
    CMD((MODULE_KB * 1024u / 16u) << 18 | 0xA400, MOD_EA);              /* read+shareable module     */
    CMD(0x00000220, 0x80080200u);                                       /* set 1: 2 x 8 pages at 128  */
    CMD((uint32_t)(GATHER * 8 / 16) << 18 | 0xC420, GLIST_EA);          /* read+gather into set 1     */
    CMD(0x00000260, 0x90010100u);                                       /* set 3: 1 page at 144       */
    CMD(0x00000460, 0);                                                 /* use set 3 (work buffer)    */
    CMD(0x00000600, 0xB);                                               /* unreserve sets 0, 1, 3     */
    CMD(0x00000A00, 0);                                                 /* run                        */
#undef CMD
    const uint32_t ud = (8u * n + 15u) & ~15u;
    for (uint32_t i = 0; i < 0x40; i += 4) be32w(rec + ud + i, 0x55D47A00u + i);
    s_size = (uint16_t)(ud + 0x40);
    /* the gather list: GATHER 16-aligned pieces of 0x100 bytes */
    for (unsigned i = 0; i < GATHER; i++) {
        be32w(GLIST_EA + 8 * i, 0x100);
        be32w(GLIST_EA + 8 * i + 4, IN_EA + 0x200 * i);
    }
    for (uint32_t i = 0; i < 0x200 * GATHER; i++) vm_base[IN_EA + i] = (uint8_t)(i * 13u + 1u);
    /* the module: its entry word at +0x10, the rest filler */
    for (uint32_t i = 0; i < MODULE_KB * 1024u; i++) vm_base[MOD_EA + i] = (uint8_t)(i * 7u + 3u);
    be32w(MOD_EA + 0x10, ENTRY);
}

static void reset_list(unsigned jobs)
{
    memset(vm_base + LIST_EA, 0, 128);
    be32w(LIST_EA + 0x00, PM_EA); be32w(LIST_EA + 0x04, PM_SIZE);
    be16w(LIST_EA + 0x0A, 0); be16w(LIST_EA + 0x0E, 0xFFFF);
    be32w(LIST_EA + 0x10, 1);
    be32w(LIST_EA + 0x20, CAP - 1);
    be32w(LIST_EA + 0x30, ARR_EA);
    for (unsigned a = 0; a < 4; a++) for (unsigned s = 0; s < 6; s++) be16w(LIST_EA + 0x44 + 16 * a + 2 * s, 0xFFFF);
    for (unsigned i = 0; i < jobs; i++) {
        const uint32_t at = ARR_EA + 8u * (i % CAP);
        be16w(at, s_size); be16w(at + 2, 1); be32w(at + 4, REC_EA);
    }
    be16w(ARR_EA + 8u * (jobs % CAP) + 2, 0);                            /* nothing more */
    be16w(LIST_EA + 0x40, (uint16_t)jobs);                               /* S */
}

static volatile unsigned long long g_handled;

static uint32_t call_service(spu_context* c, uint32_t ctx_ls, uint32_t word, uint32_t r4, uint32_t r5, uint32_t r6)
{
    const uint32_t target = spu_ls_read32(c, ctx_ls + word);
    c->gpr[0] = spu_link(JOB_SITE + 4); int32_t si = (int32_t)c->image_id;
    c->gpr[3] = spu_make_preferred_u32(0); c->gpr[4] = spu_make_preferred_u32(r4);
    c->gpr[5] = spu_make_preferred_u32(r5); c->gpr[6] = spu_make_preferred_u32(r6);
    c->pc = target; c->host_depth++;
    spu_indirect_branch(c); spu_drain_call(c, JOB_SITE + 4);
    c->host_depth--; spu_img_restore(c, si);
    return c->gpr[3]._u32[0];
}

/* The stand-in native handler: buffers, release, finish; no module code. */
static int payload(spu_context* c, uint32_t entry)
{
    (void)entry;
    const uint32_t ctx_ls = c->gpr[3]._u32[0];
    const u128 saved1 = c->gpr[1];
    for (int i = 0; i < 4; i++) c->gpr[1]._u32[i] -= 0x80;
    (void)call_service(c, ctx_ls, 0x34, 1, 0, 1);
    (void)call_service(c, ctx_ls, 0x34, 3, 0, 0);
    (void)call_service(c, ctx_ls, 0x48, 3, 0, 0);
    (void)call_service(c, ctx_ls, 0x44, 0, 0, 0);
    c->gpr[1] = saved1;
    c->pc = 0x3FFF0 & SPU_LS_MASK;
    __atomic_add_fetch(&g_handled, 1, __ATOMIC_RELAXED);
    return 1;
}

static void lifted_pm(spu_context* c) { (void)c; fprintf(stderr, "lifted PM entered\n"); abort(); }

static struct spurs_native_pm s_impl;

int main(int argc, char** argv)
{
    const unsigned lanes = argc > 1 ? (unsigned)atoi(argv[1]) : 5;
    const unsigned jobs = argc > 2 ? (unsigned)atoi(argv[2]) : 2000;
    const unsigned batches = argc > 3 ? (unsigned)atoi(argv[3]) : 20;
    assert(lanes >= 1 && lanes <= 5 && jobs > 0 && jobs < CAP);
    vm_base = (uint8_t*)calloc(1, GUEST); ppu_vm_size = GUEST;
    { extern uint8_t g_vm_page_bitmap[65536 / 8]; memset(g_vm_page_bitmap, 255, sizeof g_vm_page_bitmap); }
    for (uint32_t i = 0; i < PM_SIZE; i++) vm_base[PM_EA + i] = (uint8_t)(i * 29u + 3u);
    const uint64_t fp = spu_workload_fingerprint(vm_base + PM_EA, PM_SIZE);
    spu_workload_register_img(fp, lifted_pm, IMAGE, "bench");
    s_impl = *spurs_wwsjm_native();
    s_impl.name = "wwsjm-bench";
    s_impl.fingerprint = fp;
    spurs_native_pm_sha256(vm_base + PM_EA, PM_SIZE, s_impl.sha256);
    assert(spurs_native_pm_register(&s_impl) == 0);
    spurs_native_pm_set_payload_hook(payload);
    build_record();
    reset_list(jobs);
    assert(spurs_initialize_common(SPURS_EA, 5, "bench") == CELL_OK);
    s_workloads[WID].in_use = 1; s_workloads[WID].is_taskset = 0;
    s_workloads[WID].pm = (const void*)(uintptr_t)PM_EA; s_workloads[WID].sizePm = PM_SIZE;
    s_workloads[WID].data = LIST_EA; s_workloads[WID].spurs_ea = SPURS_EA;
    vm_write64(SPURS_EA + SPURS_WKL_INFO1 + WID * SPURS_WKL_INFO_SZ + 8, LIST_EA);
    vm_base[SPURS_EA + SPURS_WKL_STATE1 + WID] = 2;
    vm_base[SPURS_EA + SPURS_WKL_MAXCONT + WID] = (uint8_t)lanes;
    for (unsigned i = 0; i < 8; i++) vm_base[SPURS_EA + SPURS_WKL_INFO1 + WID * SPURS_WKL_INFO_SZ + 0x18 + i] = 1;
    vm_write32(SPURS_EA + SPURS_WKL_ENABLED, 0x80000000u >> WID);
    uint64_t busy_ns = 0, total_jobs = 0;
    const uint64_t wall0 = spurs_lat_now();
    for (unsigned b = 0; b < batches; b++) {
        if (b) reset_list(jobs);
        const unsigned long long h0 = g_handled;
        const uint64_t t0 = spurs_lat_now();
        vm_write8(SPURS_EA + SPURS_WKL_READY1 + WID, (uint8_t)lanes);   /* the PPU kicks the workload */
        for (;;) {
            if (g_handled - h0 == jobs && be16r(LIST_EA + 0x42) == jobs && be16r(LIST_EA + 0x44) == 0xFFFF &&
                vm_read8(SPURS_EA + SPURS_WKL_CURCONT + WID) == 0) {
                int free_lanes = 1;
                for (unsigned s = 0; s < 6; s++) free_lanes &= be16r(LIST_EA + 0x44 + 2 * s) == 0xFFFF;
                if (free_lanes) break;
            }
            if (spurs_lat_now() - t0 > 20000000000ull) { fprintf(stderr, "FAIL: batch %u stuck at N=%u\n", b, be16r(LIST_EA + 0x42)); _exit(1); }
            sched_yield();
        }
        busy_ns += spurs_lat_now() - t0;
        total_jobs += jobs;
    }
    const double wall = (double)(spurs_lat_now() - wall0) / 1e9;
    printf("result lanes=%u jobs=%llu batch_ms=%.3f jobs_per_s=%.0f lane_ns_per_job=%.0f wall_s=%.2f\n", lanes,
           (unsigned long long)total_jobs, busy_ns / 1e6 / batches, total_jobs / (busy_ns / 1e9),
           (double)busy_ns * lanes / (double)total_jobs, wall);
    fflush(stdout);
    spurs_wwsjm_print_stats();
    spurs_lat_print_now();
    _exit(0);
}
