/* Micro-benchmark: the round trip from a PPU request for SPU work to the PPU
 * seeing it done, through the real SPURS initializer, coordinator, workers and
 * policy runner, with a manufactured policy module only (no title data).
 *
 * A PPU stand-in raises a workload's ready count (cellSpursReadyCountStore),
 * then polls a completion word the way a guest job wait does: a short
 * sub-millisecond sleep in a loop (the yield-to-deadline form sys_timer_usleep
 * uses for those, including its SPURS_POLL_WAKE early return). The policy
 * module writes the word and exits to the kernel. Between requests the PPU
 * "works" for a while (a busy wait drawn from a fixed range), so the workers
 * go idle as they do between a frame's job kicks.
 *
 * argv: iterations, min think us, max think us, poll us. Prints one "result"
 * line: round-trip percentiles in microseconds. Run by tools/bench_spurs_wake.py
 * under each SPURS latency switch (runtime/spu/spurs_latency.h). */
#define spu_workload_dispatch_async fixture_unbounded_dispatch
#define spu_workload_dispatch_async_owned fixture_owned_dispatch
#include "../libs/spurs/cellSpurs.c"
#undef spu_workload_dispatch_async
#undef spu_workload_dispatch_async_owned
#include <assert.h>
#include <stdatomic.h>
#include <time.h>
#include "../runtime/spu/spu_coherency.h"

void spu_indirect_branch(spu_context*);
uint8_t* vm_base;
uint32_t ppu_vm_size = 0x60000;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi, g_barrier_sync_watch;
uint32_t g_spu_image_src_ea, g_spu_image_ls_start, g_spu_image_span;
unsigned long long ps3_ms_now(void) { return spurs_lat_now() / 1000000ull; }
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
void sys_event_queue_cancel_by_id(u32 id) { (void)id; }
void sys_event_queue_uncancel_by_id(u32 id) { (void)id; }
int fixture_unbounded_dispatch(const uint8_t* pm, uint32_t size, uint32_t data) { (void)pm; (void)size; (void)data; return 0; }
int fixture_owned_dispatch(const uint8_t* pm, uint32_t size, uint32_t data, uint32_t ea, uint32_t task)
{ (void)ea; (void)task; return fixture_unbounded_dispatch(pm, size, data); }

enum { INST = 0x1000, DONE_EA = 0x8800, PM_EA = 0x9000 };

static void ping_policy(spu_context* c)
{
    /* the "job": publish completion, as a retire would */
    const uint32_t v = vm_read32(DONE_EA);
    vm_write32(DONE_EA, v + 1);
    spurs_lat_progress();
    c->pc = SPURS_PM_EXIT_TO_KERNEL_LS;
    spu_indirect_branch(c);
}

static void busy_us(uint64_t us)
{
    const uint64_t end = spurs_lat_now() + us * 1000u;
    while (spurs_lat_now() < end) {}
}

/* sys_timer_usleep's sub-millisecond form (POSIX: yield to the deadline),
 * with its SPURS latency hooks. */
static void poll_sleep(uint64_t usec)
{
    const spurs_lat_options* lat = spurs_lat_opt();
    const int lat_poll = lat->track_ppu;
    const uint64_t t0 = spurs_lat_now();
    const uint32_t gen0 = __atomic_load_n(&g_spurs_progress_gen, __ATOMIC_ACQUIRE);
    if (lat_poll) spurs_lat_usleep_begin(usec);
    const uint64_t deadline = t0 + usec * 1000u;
    do {
        sched_yield();
    } while (spurs_lat_now() < deadline &&
             !(lat->poll_wake && __atomic_load_n(&g_spurs_progress_gen, __ATOMIC_ACQUIRE) != gen0));
    if (lat_poll) spurs_lat_usleep_end(1, 0x00012340, usec, t0, spurs_lat_now());
}

static int cmp_u64(const void* a, const void* b)
{
    const uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
    return x < y ? -1 : x > y;
}

int main(int argc, char** argv)
{
    const unsigned iters = argc > 1 ? (unsigned)atoi(argv[1]) : 2000;
    const unsigned think_lo = argc > 2 ? (unsigned)atoi(argv[2]) : 50;
    const unsigned think_hi = argc > 3 ? (unsigned)atoi(argv[3]) : 1000;
    const unsigned poll_us = argc > 4 ? (unsigned)atoi(argv[4]) : 10;
    vm_base = calloc(1, ppu_vm_size);
    assert(vm_base);
    memset(vm_base + PM_EA, 0x5A, 16);
    spu_workload_register_img(spu_workload_fingerprint(vm_base + PM_EA, 16), ping_policy, 90, "bench ping policy");
    assert(cellSpursInitialize((CellSpurs*)INST, 5, 0, 0, 0) == 0);
    assert(cellSpursAddWorkload((CellSpurs*)INST, (u32*)0x8000, (void*)PM_EA, 16, 0, NULL, 1, 1) == 0);
    const u32 wid = vm_read32(0x8000);
    uint64_t* rt = calloc(iters, sizeof *rt);
    assert(rt);
    uint32_t seed = 12345u, polls = 0;
    const uint64_t wall0 = spurs_lat_now();
    for (unsigned i = 0; i < iters; i++) {
        seed = seed * 1103515245u + 12345u;
        busy_us(think_lo + (think_hi > think_lo ? (seed >> 8) % (think_hi - think_lo) : 0));
        const uint32_t want = vm_read32(DONE_EA) + 1;
        const uint64_t t0 = spurs_lat_now();
        assert(cellSpursReadyCountStore((CellSpurs*)INST, wid, 1) == 0);
        while (vm_read32(DONE_EA) != want) { poll_sleep(poll_us); polls++; }
        rt[i] = spurs_lat_now() - t0;
    }
    const double wall = (double)(spurs_lat_now() - wall0) / 1e9;
    qsort(rt, iters, sizeof *rt, cmp_u64);
    uint64_t sum = 0;
    for (unsigned i = 0; i < iters; i++) sum += rt[i];
    printf("result iters=%u mean_us=%.1f p50_us=%.1f p90_us=%.1f p99_us=%.1f max_us=%.1f polls_per_trip=%.2f wall_s=%.2f\n",
           iters, (double)sum / iters / 1000.0, rt[iters / 2] / 1000.0, rt[iters * 9 / 10] / 1000.0,
           rt[iters * 99 / 100] / 1000.0, rt[iters - 1] / 1000.0, (double)polls / iters, wall);
    fflush(stdout);
    spurs_lat_print_now();
    _exit(0);
}
