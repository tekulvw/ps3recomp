/* The NV406E acquire switches beside GCM_SEMA_ACQUIRE on the real FIFO walker
 * (docs/GCM_SEMAPHORE_ACQUIRE.md):
 *
 *   scope  GCM_SEMA_ACQUIRE_LABELS holds the walker only on the listed labels;
 *          an acquire on any other label passes at once.
 *   kick   GCM_SEMA_KICK: an SPU transfer that writes the wanted value to the
 *          held label wakes the walker (once); one elsewhere, or of another
 *          value, does not; the idle wait is short while held; the walker
 *          kicks itself when the write lands as it arms.
 *   off    GCM_SEMA_KICK unset: nothing is armed and transfers kick nothing.
 *   stats  GCM_SEMA_STATS counts every acquire once, by how it ended, per
 *          label (the driver reads the [SEMA stats] line).
 *
 * The switches are read once a process, so each case is its own run.
 * Synthetic command words and a controlled monotonic clock; no GPU or guest
 * content. python3 tools/test_gcm_sema_scope_kick.py */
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

static void advance(u32 put) {
    raw32(GCM_CONTROL_GUEST_ADDR, put);
    cellGcm_rsx_process_fifo();
}
static void expect_get(u32 get, const char* what) {
    if (s_fifo_getoff != get)
        fprintf(stderr, "FAIL %s: GET=0x%X, expected 0x%X\n", what, s_fifo_getoff, get);
    assert(s_fifo_getoff == get);
}
/* One acquire of `value` on label `off` at IO 0, with the label at `now`. */
static void start_acquire(u32 off, u32 value, u32 now) {
    reset();
    cellGcm_syscall_set_fifo(0, 0);
    const u32 words[] = {0x40064, off, 0x40068, value};
    put_words(0, words, 4);
    raw32(label_ea(off), now);
    advance(16);
}
/* Real elapsed time of one idle wait, in ms (the walker's clock is the test's). */
static double timed_wait(unsigned ms) {
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    cellGcm_fifo_kick_wait(ms);
    clock_gettime(CLOCK_MONOTONIC, &b);
    return (double)(b.tv_sec - a.tv_sec) * 1e3 + (double)(b.tv_nsec - a.tv_nsec) / 1e6;
}

static void case_scope(void) {
    /* A label outside the list: passes at once, label untouched. */
    start_acquire(0x940, 5, 0);
    expect_get(16, "scope: an unlisted label passes at once");
    /* Listed labels hold until the value lands. */
    start_acquire(0x930, 5, 0);
    expect_get(8, "scope: a listed label holds");
    test_now_ms += 10; advance(16); expect_get(8, "scope: still held before the write");
    raw32(label_ea(0x930), 5);
    advance(16); expect_get(16, "scope: the write releases it");
    start_acquire(0x9A0, 7, 0);
    expect_get(8, "scope: the second listed label holds");
    raw32(label_ea(0x9A0), 7);
    advance(16); expect_get(16, "scope: and is released");
    /* The bound still applies to a listed label. */
    start_acquire(0x930, 9, 0);
    expect_get(8, "scope: held again");
    test_now_ms += 150; advance(16); expect_get(16, "scope: the bound passes a held label");
    puts("PASS scope: unlisted labels pass, listed labels hold until written or bounded");
}

static void case_kick(void) {
    setenv("MAG_NATIVE_CONSUMER", "1", 1);
    cellGcm_native_consumer_init();
    assert(cellGcm_native_consumer_enabled());
    const unsigned long long k0 = atomic_load(&s_sema_kicks);
    start_acquire(0x930, 5, 0);
    expect_get(8, "kick: held");
    assert(s_sema_kick == 1);
    assert(atomic_load(&s_sema_kick_ea) == label_ea(0x930));
    /* While held the idle wait is short even with no kick (any kick still
     * pending from the passes above is taken first). */
    cellGcm_fifo_kick_wait(0);
    const double short_ms = timed_wait(400);
    printf("  held idle wait: %.1f ms of a 400 ms timeout\n", short_ms);
    assert(short_ms < 200.0);
    /* A transfer next to the label, ending right before it, or starting
     * right after it, takes nothing. */
    gcm_note_spu_put(label_ea(0x940), 16);
    gcm_note_spu_put(label_ea(0x930) - 16, 16);
    gcm_note_spu_put(label_ea(0x930) + 4, 12);
    assert(atomic_load(&s_sema_kicks) == k0 && atomic_load(&s_sema_kick_ea) == label_ea(0x930));
    /* A write of another value to the label leaves it armed. */
    raw32(label_ea(0x930), 4);
    gcm_note_spu_put(label_ea(0x930), 4);
    assert(atomic_load(&s_sema_kicks) == k0 && atomic_load(&s_sema_kick_ea) == label_ea(0x930));
    /* The wanted value, in a larger transfer that covers the label: one kick,
     * and the walker's event is set, so its next wait returns at once. */
    raw32(label_ea(0x930), 5);
    gcm_note_spu_put(label_ea(0x930) - 8, 32);
    assert(atomic_load(&s_sema_kicks) == k0 + 1 && atomic_load(&s_sema_kick_ea) == 0u);
    gcm_note_spu_put(label_ea(0x930), 4);
    assert(atomic_load(&s_sema_kicks) == k0 + 1);
    const double kicked_ms = timed_wait(2000);
    printf("  kicked idle wait: %.1f ms of a 2000 ms timeout\n", kicked_ms);
    assert(kicked_ms < 1000.0);
    advance(16); expect_get(16, "kick: the woken pass consumes the acquire");
    assert(atomic_load(&s_sema_kick_ea) == 0u);
    /* Not held: the idle wait keeps its full timeout. */
    cellGcm_fifo_kick_wait(0);
    const double idle_ms = timed_wait(40);
    printf("  unheld idle wait: %.1f ms of a 40 ms timeout\n", idle_ms);
    assert(idle_ms >= 30.0);
    /* The write lands between the walker's read and its arming: it kicks
     * itself. */
    const unsigned long long s0 = atomic_load(&s_sema_self_kicks);
    start_acquire(0x930, 6, 0);
    expect_get(8, "kick: held for 6");
    raw32(label_ea(0x930), 6);
    gcm_sema_kick_arm(label_ea(0x930), 6);
    assert(atomic_load(&s_sema_self_kicks) == s0 + 1 && atomic_load(&s_sema_kick_ea) == 0u);
    advance(16); expect_get(16, "kick: consumed after the self-kick");
    /* Each pass re-arms what it stops on and nothing else. */
    start_acquire(0x930, 7, 0);
    assert(atomic_load(&s_sema_kick_ea) == label_ea(0x930));
    advance(16); expect_get(8, "kick: still held");
    assert(atomic_load(&s_sema_kick_ea) == label_ea(0x930));
    raw32(label_ea(0x930), 7);
    advance(16); expect_get(16, "kick: consumed without a kick");
    assert(atomic_load(&s_sema_kick_ea) == 0u);
    printf("PASS kick: only the wanted value on the held label kicks, once; short wait while held "
           "(kicks=%llu self=%llu)\n", atomic_load(&s_sema_kicks), atomic_load(&s_sema_self_kicks));
}

static void case_off(void) {
    start_acquire(0x930, 5, 0);
    expect_get(8, "off: held");
    assert(s_sema_kick == 0 && atomic_load(&s_sema_kick_ea) == 0u);
    raw32(label_ea(0x930), 5);
    gcm_note_spu_put(label_ea(0x930), 4);
    assert(atomic_load(&s_sema_kicks) == 0 && atomic_load(&s_sema_self_kicks) == 0);
    advance(16); expect_get(16, "off: consumed on the next pass");
    puts("PASS off: GCM_SEMA_KICK unset arms nothing and kicks nothing");
}

static void case_kick_without_acquire(void) {
    start_acquire(0x930, 5, 0);
    expect_get(16, "kick without acquire: passes at once");
    assert(s_sema_kick == 0 && atomic_load(&s_sema_kick_ea) == 0u);
    puts("PASS kick without GCM_SEMA_ACQUIRE: inert");
}

static void case_stats(void) {
    /* 0x930 is listed: one hold satisfied after 3 ms, one timed out, then one
     * that matches at once. 0x940 is not listed: unscoped. */
    start_acquire(0x930, 5, 0);
    expect_get(8, "stats: held");
    test_now_ms += 3; advance(16); expect_get(8, "stats: still held");
    raw32(label_ea(0x930), 5); advance(16); expect_get(16, "stats: satisfied");
    start_acquire(0x930, 6, 0);
    test_now_ms += 150; advance(16); expect_get(16, "stats: timed out");
    start_acquire(0x940, 5, 0);
    expect_get(16, "stats: unscoped");
    test_now_ms += 6000;
    start_acquire(0x930, 7, 7);
    expect_get(16, "stats: at once, which prints the line");
    puts("PASS stats: printed");
}

int main(int argc, char** argv) {
    vm_base=mmap(NULL,0x100000000ULL,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANON,-1,0);
    assert(vm_base != MAP_FAILED);
    ppu_hle_inject_base=0x3000000; ppu_vm_size=0x4000000;
    memset(s_ea_address_table,0xFF,sizeof(s_ea_address_table));
    s_ea_address_table[0]=1; s_ea_address_table[1]=2;
    s_gcm_syscall_mode=1; s_config.localAddress=0;
    const char* mode = argc > 1 ? argv[1] : "";
    if (!strcmp(mode, "scope")) case_scope();
    else if (!strcmp(mode, "kick")) case_kick();
    else if (!strcmp(mode, "off")) case_off();
    else if (!strcmp(mode, "kick-without-acquire")) case_kick_without_acquire();
    else if (!strcmp(mode, "stats")) case_stats();
    else { fprintf(stderr, "usage: %s scope|kick|off|kick-without-acquire|stats\n", argv[0]); return 2; }
    munmap(vm_base,0x100000000ULL);
    return 0;
}
