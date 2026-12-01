/* Exercise the real FIFO walker with synthetic command words and a controlled
 * monotonic clock. In particular, reusing a label/value is not a retry of an
 * acquire that the walker has already consumed. No GPU or guest content. */
#include <time.h>
static unsigned long long test_now_ms = 1000;
static int test_clock_gettime(clockid_t clock, struct timespec* ts) {
    if (clock != CLOCK_MONOTONIC) return clock_gettime(clock, ts);
    ts->tv_sec = (time_t)(test_now_ms / 1000);
    ts->tv_nsec = (long)(test_now_ms % 1000) * 1000000;
    return 0;
}
#define clock_gettime test_clock_gettime
#define main release_fixture_main
#include "test_gcm_release_after_fetch.c"
#undef main
#undef clock_gettime
void (*g_spu_put_hook)(u32 ea, u32 size);

/* Publish PUT only: calling the explicit FIFO reset on every pass would hide
 * whether retries preserve their original deadline. */
static void advance(u32 put) {
    raw32(GCM_CONTROL_GUEST_ADDR, put);
    cellGcm_rsx_process_fifo();
}
static void expect_get(u32 get) {
    if (s_fifo_getoff != get)
        fprintf(stderr, "GET=%u, expected %u at monotonic ms=%llu\n", s_fifo_getoff, get, test_now_ms);
    assert(s_fifo_getoff == get);
    assert(vm_read32(GCM_CONTROL_GUEST_ADDR + 4) == get);
}
static void start_acquire(void) {
    reset();
    cellGcm_syscall_set_fifo(0, 0);
    const u32 words[] = {0x40064, 0x930, 0x40068, 5};
    put_words(0, words, 4);
    raw32(label_ea(0x930), 0);
    advance(16);
}

int main(int argc, char** argv) {
    vm_base=mmap(NULL,0x100000000ULL,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANON,-1,0);
    assert(vm_base != MAP_FAILED);
    ppu_hle_inject_base=0x3000000; ppu_vm_size=0x4000000;
    memset(s_ea_address_table,0xFF,sizeof(s_ea_address_table));
    s_ea_address_table[0]=1; s_ea_address_table[1]=2;
    s_gcm_syscall_mode=1; s_config.localAddress=0;
    const int disabled = argc > 1 && !strcmp(argv[1], "disabled");
    const int unbounded = argc > 1 && !strcmp(argv[1], "unbounded");
    if (!disabled) setenv("GCM_SEMA_ACQUIRE", "1", 1);
    if (!unbounded) setenv("GCM_SEMA_ACQUIRE_MS", "100", 1);

    start_acquire();
    if (disabled) {
        expect_get(16);
        puts("PASS semaphore acquire remains default-off");
        goto done;
    }
    expect_get(8);
    if (unbounded) {
        test_now_ms += 100000;
        advance(16); expect_get(8);
        raw32(label_ea(0x930), 5);
        advance(16); expect_get(16);
        puts("PASS semaphore acquire without timeout waits for fulfillment");
        goto done;
    }

    /* Completing one acquire must retire its timer. A new command with the
     * same label/value gets its own deadline, even after the old one expired. */
    raw32(label_ea(0x930), 5);
    advance(16); expect_get(16);
    test_now_ms += 150;
    raw32(label_ea(0x930), 0);
    { const u32 words[] = {0x40068, 5}; put_words(16, words, 2); }
    advance(24); expect_get(16);

    /* Retrying the SAME pending command must not restart its deadline. */
    test_now_ms += 40; advance(24); expect_get(16);
    test_now_ms += 40; advance(24); expect_get(16);
    test_now_ms += 20; advance(24); expect_get(24);
    { const u32 words[] = {0x40068, 5}; put_words(24, words, 2); }
    advance(32); expect_get(24);
    raw32(label_ea(0x930), 5);
    advance(32); expect_get(32);

    /* Replacing an abandoned acquire with a branch to a different command
     * cannot transfer the old deadline to that new command's label/value. */
    start_acquire(); expect_get(8);
    test_now_ms += 150;
    raw32(IO_EA(8), JUMP(0x100));
    { const u32 words[] = {0x40068, 5}; put_words(0x100, words, 2); }
    advance(0x108); expect_get(0x100);
    raw32(label_ea(0x930), 5);
    advance(0x108); expect_get(0x108);

    /* Reuse the exact command IO through an actual backward JUMP. Completion
     * retires the old command even though its next incarnation is identical. */
    start_acquire(); expect_get(8);
    raw32(label_ea(0x930), 5); advance(16); expect_get(16);
    test_now_ms += 150;
    raw32(label_ea(0x930), 0);
    raw32(IO_EA(16), JUMP(8));
    advance(20); expect_get(8);
    raw32(label_ea(0x930), 5);
    raw32(IO_EA(16), 0); advance(20); expect_get(20);

    /* Two acquire arguments in one non-incrementing packet are distinct
     * commands. Replaying the fulfilled first argument cannot reset the
     * second argument's timer on each retry. */
    start_acquire(); expect_get(8);
    raw32(label_ea(0x930), 5); advance(16); expect_get(16);
    { const u32 words[] = {0x40080068, 5, 6}; put_words(16, words, 3); }
    advance(28); expect_get(16);
    test_now_ms += 60; advance(28); expect_get(16);
    test_now_ms += 40; advance(28); expect_get(28);

    /* A FIFO reset can replace even an identical pending command at the same
     * GET. The elapsed wait from the previous stream must not follow it. */
    start_acquire(); expect_get(8);
    test_now_ms += 150;
    cellGcm_syscall_set_fifo(16, 8);
    advance(16); expect_get(8);
    test_now_ms += 100; advance(16); expect_get(16);

    /* Zero is a valid monotonic timestamp, not an inactive-timer sentinel. */
    test_now_ms = 0;
    start_acquire(); expect_get(8);
    test_now_ms = 50; advance(16); expect_get(8);
    test_now_ms = 100; advance(16); expect_get(16);

    /* Context termination/reinitialization also retires pending waits, even
     * when the next context maps identical bytes at identical IO offsets. */
    start_acquire(); expect_get(8);
    test_now_ms += 150;
    cellGcmTerminate();
    assert(cellGcmInit(0x10000, 0x200000, 0x100000) == CELL_OK);
    advance(16); expect_get(8);
    raw32(label_ea(0x930), 5); advance(16); expect_get(16);
    puts("PASS semaphore acquire lifetime: fulfillment, same label/value, retry deadline, timeout, replaced command, reused IO, packet arguments, FIFO reset, zero clock, context reset");
done:
    munmap(vm_base,0x100000000ULL);
    return 0;
}
