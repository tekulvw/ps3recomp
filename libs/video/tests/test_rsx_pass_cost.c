/* Synthetic producer/consumer and exclusive timing, no GPU or guest. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include "../rsx_fifo_busy.c"

static void open_run(unsigned id, unsigned slot, unsigned want)
{
    rsx_pass_tag(0x8000100c, id, slot);
    rsx_pass_release(0x480, 0x100c, 0x8000100c, 0);
    assert(rp.run == want && !rp_pending);
    rsx_pass_release(0x480, 0x7ffc, 0x80007ffc, 0);
    assert(rp.run == want);
}
static void close_run(void)
{
    const unsigned io = rp.run == RP_DEPTH ? 0x8024 : 0x8014;
    rsx_pass_release(0x480, io, io | 0xc0000000u, 1);
    assert(!rp.run && !atomic_load(&rp_bad));
}
static uint64_t test_clock(void) { return 500; }

static void recover(uint64_t losses)
{
    assert(atomic_load(&rp_bad) && rp_losses == losses);
    rsx_fifo_busy_flip();
    assert(!rp_pending && !rp.run && !rp.shadow_fence && !rp.after_main);
    assert(!atomic_load(&rp_bad) && rp.recovering);
    rsx_fifo_busy_flip(); // no progress is not evidence of a clean picture
    assert(rp.recovering);
    open_run(RP_MAIN, 0, RP_MAIN);
    close_run();
    rsx_fifo_busy_flip();
    assert(!rp.recovering && !atomic_load(&rp_bad) && rp_losses == losses);
}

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
    rsx_pass_release(0x480, 0x810c, 0x8000810c, 0);
    rsx_pass_release(0x480, 0x8214, 0x80008214, 0);
    rsx_pass_release(0x480, 0x8324, 0x80008324, 0);
    assert(rp.progress12 == 1 && rp.progress20 == 1 && rp.progress36 == 1);
    assert(rp.run == RP_DEPTH && !atomic_load(&rp_bad));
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
    rsx_pass_release(0x480, 0x100c, 0x8000100c, 0); // no reuse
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
    // Two Main jobs in flight across epoch 3 -> 0, consumed in FIFO order.
    rsx_pass_tag(0xc001000c, RP_MAIN, 0);
    rsx_pass_tag(0x100c, RP_MAIN, 0);
    rsx_pass_release(0x480, 0x1000c, 0xc001000c, 0);
    assert(rp_pending == 1 && rp.run == RP_MAIN);
    rsx_pass_release(0x480, 0x10114, 0xc0010114, 1);
    rsx_fifo_busy_flip();
    rsx_pass_release(0x480, 0x100c, 0x100c, 0);
    assert(!rp_pending && rp.run == RP_MAIN && !rp_losses);
    rsx_pass_reference();

    // A load abandons queued work and the new queue reuses the same cursor.
    rsx_pass_tag(0x100c, RP_MAIN, 0);
    rsx_pass_tag(0x100c, RP_DEPTH, 0);
    rsx_pass_release(0x480, 0x100c, 0x100c, 0);
    assert(!rp.run);
    recover(1);
    rsx_pass_release(0x480, 0x100c, 0x100c, 0);
    assert(!rp.run); // abandoned identity cannot reappear
    for (unsigned i = 0; i < 32; ++i) rsx_pass_tag(i*128+12, RP_MAIN, 0);
    assert(rp_pending == 32 && !atomic_load(&rp_bad));
    rsx_pass_tag(32*128+12, RP_MAIN, 0);
    assert(rp_pending == 32 && rp_peak == 32);
    recover(2);

    rsx_pass_tag(0x100c, RP_MAIN, 0);
    rsx_pass_release(0x480, 0x100c, 0x4000100c, 0);
    recover(3); // passed without a match
    rsx_pass_tag(0x100c, RP_MAIN, 0);
    for (unsigned i = 0; i < 32; ++i) rsx_fifo_busy_flip();
    assert(rp_pending == 1 && rp_losses == 3);
    rsx_fifo_busy_flip();
    assert(rp.recovering && !rp_pending && rp_losses == 4);

    rsx_pass_tag(0x100c, RP_MAIN, 0);
    rsx_pass_fifo_loss("jump-park", 0x100c, 0x2000);
    recover(5);
    open_run(RP_DEPTH, 0, RP_DEPTH);
    rsx_pass_tag(0x8000810c, RP_MAIN, 1);
    rsx_pass_release(0x480, 0x810c, 0x8000810c, 0);
    recover(6);
    open_run(RP_DEPTH, 0, RP_DEPTH);
    rsx_pass_release(0x480, 0x8014, 0x80008014, 1);
    recover(7);
    open_run(RP_MAIN, 0, RP_MAIN);
    rsx_pass_release(0x480, 0x8014, 0x80008018, 1);
    recover(8);
    open_run(RP_DEPTH, 0, RP_DEPTH);
    rsx_fifo_busy_flip();
    assert(!rp.run && rp_losses == 9 && rp.recovering);

    rsx_pass_tag(12, RP_UNKNOWN, 0);
    recover(10);
    rsx_pass_tag(16, RP_MAIN, 0);
    recover(11);
    rsx_pass_tag(12, RP_MAIN, 32);
    recover(12);
    // Simulate callbacks from a non-owner without changing the owner token.
    rp_owner = 0;
    rp_event(RSX_FIFO_BUSY_DRAIN, 1);
    rp_owner = 1;
    recover(13);
    rp_owner = 0;
    rsx_pass_release(0x480, 12, 12, 0);
    rp_owner = 1;
    recover(14);
    rp_owner = 0;
    rsx_fifo_busy_flip();
    rp_owner = 1;
    recover(15);

    assert(rp.dirty);
    while (rp.flips < 257) rsx_fifo_busy_flip();
    assert(!rp.dirty);
    while (rp.flips < 385) rsx_fifo_busy_flip();
    assert(!rp.dirty && rp_losses == 15 && rp.samples == 12);
    // Four clean report blocks for a synthetic smoke run after loading.
    for (unsigned frame = 0; frame < 512; ++frame) {
        for (unsigned pass = RP_DEPTH; pass <= RP_MAIN; ++pass) {
            open_run(pass == RP_SHADOW1 ? RP_SHADOW0 : pass, pass-1, pass);
            const int sampled = rsx_pass_draw_begin();
            assert(!rsx_pass_skip());
            if (sampled) rsx_pass_draw_end();
            close_run();
        }
        rsx_fifo_busy_flip();
    }
    assert(!rp.dirty && rp_losses == 15 && rp.samples == 28);
    puts("PASS pass cost");
}
