/* Synthetic producer/consumer and exclusive timing, no GPU or guest. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include "../rsx_fifo_busy.c"

static void open_run(unsigned id, unsigned slot, unsigned want)
{
    rsx_pass_tag(0x8000100c, id, slot);
    rsx_pass_release(0x480, 0x100c, 0x8000100c);
    assert(rp.run == want && !rp_pending);
    rsx_pass_release(0x480, 0x7ffc, 0x80007ffc);
    assert(rp.run == want);
}
static void close_run(void)
{
    const unsigned io = rp.run == RP_DEPTH ? 0x8024 : 0x8014;
    rsx_pass_release(0x480, io, io | 0xc0000000u);
    assert(!rp.run && !atomic_load(&rp_bad));
}
static uint64_t test_clock(void) { return 500; }

int main(void)
{
    rsx_fifo_busy_enter(RSX_FIFO_BUSY_DRAIN);
    assert(!rsx_pass_draw_begin() && !rp_owner);
    rsx_pass_enable(0x480);
    rsx_fifo_busy_enter(RSX_FIFO_BUSY_DRAIN);
    do { rsx_fifo_busy_flip(); } while (!rp.sample);
    const uint64_t start = rp.last;
    assert(!rp.now_ns && !rp.base_ns);
    rsx_pass_trace_clock(100, test_clock);
    rsx_pass_trace_clock(200, NULL);
    assert(rp.base_ns == 100 && rp.now_ns() == 500);
    open_run(RP_DEPTH, 0, RP_DEPTH);
    assert(rsx_pass_draw_begin());
    rsx_pass_stage(RP_BIND);
    rsx_pass_wait(1);
    while (default_clock() == rp.last) {}
    rsx_pass_wait(1);
    rsx_pass_gpu_wait(1);
    const uint64_t gpu_start = rp.last;
    while (default_clock() == gpu_start) {}
    rsx_pass_gpu_wait(0);
    assert(rp.ns[RP_DEPTH][RP_GPU_WAIT] == rp.last - gpu_start);
    assert(rp.ns[RP_DEPTH][RP_WAIT] > 0 && rp.ns[RP_DEPTH][RP_GPU_WAIT] > 0);
    rsx_pass_wait(0);
    rsx_pass_wait(0);
    rsx_pass_stage(RP_ENCODE);
    rsx_pass_draw_end();
    close_run();
    open_run(RP_OTHER, 1, RP_OTHER);
    close_run();
    open_run(RP_SHADOW0, 2, RP_SHADOW0);
    close_run();
    open_run(RP_SHADOW0, 3, RP_SHADOW1);
    close_run();
    rsx_pass_release(0x480, 0x100c, 0x8000100c); // no reuse
    assert(!rp.run);
    open_run(RP_MAIN, 5, RP_MAIN);
    rp_mask = 1u << RP_MAIN;
    /* sink_end brackets the core even on the early skip return. */
    assert(rsx_pass_draw_begin());
    assert(rsx_pass_skip());
    rsx_pass_draw_end();
    assert(rp.draws[RP_MAIN] == 1 && rp_skipped[RP_MAIN] == 1);
    rp_mask = 0;
    rsx_pass_reference();
    assert(!rp.run);
    close_run();
    for (unsigned i = 0; i < 3; ++i) {
        assert(rsx_pass_draw_begin());
        rsx_pass_target(i != 0, i == 1);
        rsx_pass_draw_end();
    }
    assert(rp.draws[RP_POST] == 1 && rp.draws[RP_UI] == 1 && rp.draws[RP_UNKNOWN] == 1);
    open_run(RP_MAIN, 0, RP_MAIN);
    close_run();
    open_run(RP_SHADOW0, 1, RP_UNKNOWN);
    close_run();
    open_run(RP_DEPTH, 0, RP_DEPTH);
    close_run();
    open_run(RP_SHADOW0, 1, RP_SHADOW0);
    close_run();
    open_run(RP_SHADOW0, 2, RP_SHADOW1);
    close_run();
    rsx_fifo_busy_leave(RSX_FIFO_BUSY_DRAIN);
    rsx_fifo_busy_idle_begin();
    const uint64_t idle_start = rp.last;
    while (default_clock() == idle_start) {}
    rsx_fifo_busy_idle_end();
    assert(rp.ns[RP_UNKNOWN][RP_IDLE] == rp.last - idle_start);
    assert(!rp.ns[RP_UNKNOWN][RP_WAIT] && !rp.ns[RP_UNKNOWN][RP_GPU_WAIT]);
    rp_charge();
    uint64_t total = 0;
    for (unsigned p = 0; p < RP_COUNT; ++p)
        for (unsigned k = 0; k < RP_STAGES; ++k) total += rp.ns[p][k];
    assert(total == rp.last - start);
    rsx_fifo_busy_enter(RSX_FIFO_BUSY_DRAIN);
    while (rp.flips < 129) rsx_fifo_busy_flip();
    assert(rp.samples == 4);
    rsx_pass_tag(0x100c, RP_MAIN, 0);
    rsx_pass_release(0x480, 0x100c, 0x4000100c);
    assert(!rp.run && atomic_load(&rp_bad)); // stale before epoch can alias
    atomic_store(&rp_bad, 0); // exercise duplicate rejection independently
    rsx_pass_tag(0x100c, RP_DEPTH, 0);
    assert(atomic_load(&rp_bad));
    rsx_pass_release(0x480, 0x100c, 0x100c);
    assert(!rp.run);
    puts("PASS pass cost");
}
