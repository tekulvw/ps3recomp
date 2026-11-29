/* NV406E SEMAPHORE_ACQUIRE through the real cellGcm FIFO walker
 * (gcm_sema_acquire.h). The fixture plays an SPU job that writes a completion
 * label, and the draw after the acquire stands for the RSX reading the job's
 * output. Synthetic: no GPU, no guest content. */
#include "../cellGcmSys.c"
#include <assert.h>
#include <sys/mman.h>

uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active = 0;
uint32_t g_ww_lo, g_ww_hi;
ps3_guest_caller_fn g_ps3_guest_caller;
u32 g_rsx_last_reference;
PPU_THREAD_LOCAL ppu_context* g_active_ctx;
void ppu_dump_guest_stack(ppu_context* c,const char* t) {(void)c;(void)t;}
void ppu_dump_bctrl_ring(uint32_t id,const char* t) {(void)id;(void)t;}
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a;(void)v;(void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
int rsx_draw_engine_enabled(void) { return 1; }
int rsx_live_draw_enabled(void) { return 0; }
/* BEGIN_END with a primitive: the consumer's read. A word can reach the
 * engine by more than one seam, so a draw is counted once per FIFO packet. */
static unsigned draws;
static u32 last_draw_packet = 0xFFFFFFFFu;
void rsx_draw_engine_method(u32 m, u32 v)
{
    if (m == 0x1808u && v && s_fifo_getoff != last_draw_packet) { draws++; last_draw_packet = s_fifo_getoff; }
}
void rsx_draw_engine_method_at(u32 m,u32 v,u32 ea){(void)ea;rsx_draw_engine_method(m,v);}
void rsx_live_draw_method(u32 m, u32 v) { (void)m; (void)v; }
void rsx_draw_engine_flush(void) {}
void rsx_live_draw_flush(void) {}
void rsx_state_init(rsx_state* s) { memset(s,0,sizeof(*s)); }
int rsx_process_method(rsx_state* s,u32 m,u32 v) { (void)s;(void)m;(void)v; return 0; }
void rsx_raise_user_cmd(u32 arg) { (void)arg; }
void rsx_live_draw_set_display_buffer(u32 a,u32 b,u32 c,u32 d,u32 e,u32 f) { (void)a;(void)b;(void)c;(void)d;(void)e;(void)f; }
void rsx_draw_engine_set_display_buffer(u32 a,u32 b,u32 c,u32 d,u32 e,u32 f) { (void)a;(void)b;(void)c;(void)d;(void)e;(void)f; }
int rsx_live_draw_blit(u32 a,u32 b,u32 c,u32 d,u32 e,u32 f,u32 g,u32 h) { (void)a;(void)b;(void)c;(void)d;(void)e;(void)f;(void)g;(void)h;return 0; }
int rsx_live_draw_resolve_blit(u32 a,u32 b,u32 c,u32 d,u32 e,u32 f,u32 g,u32 h,u32 i,u32 j,u32 k,u32 l) { (void)a;(void)b;(void)c;(void)d;(void)e;(void)f;(void)g;(void)h;(void)i;(void)j;(void)k;(void)l;return 0; }
void rsx_live_draw_note_resolve(u32 a,u32 b,u32 c,u32 d) { (void)a;(void)b;(void)c;(void)d; }
void rsx_draw_engine_guest_read(u32 a,u32 b,u32 c,u32 d,u32 e) {(void)a;(void)b;(void)c;(void)d;(void)e;}
void rsx_draw_engine_guest_wrote(u32 a,u32 b,u32 c,u32 d,u32 e) {(void)a;(void)b;(void)c;(void)d;(void)e;}
void rsx_draw_engine_note_flip(u32 a) {(void)a;}
void rsx_draw_engine_mark_guest_dirty(u32 ea,u32 len) { (void)ea; (void)len; }
void rsx_live_draw_method_at(u32 method,u32 arg,u32 data_ea) { (void)data_ea;rsx_live_draw_method(method,arg); }
int rsx_draw_engine_checked_ready(void) { return 1; }
int rsx_draw_engine_flush_checked(void) { return 1; }

static unsigned long long clock_ms = 1000;
static unsigned long long fake_now(void) { return clock_ms; }

#define LABEL_OFF 0x930u
static u32 put_io;
static void raw32(u32 ea,u32 v) { v=ps3_bswap32(v);memcpy(vm_base+ea,&v,4); }
static u32 label(void) { return vm_read32(GCM_LABEL_GUEST_BASE + LABEL_OFF); }
/* The producer's write: an SPU job's DMA of its completion value. */
static void produce(u32 v) { raw32(GCM_LABEL_GUEST_BASE + LABEL_OFF, v); }
/* One frame's commands: wait for `v` on the label, then draw. Returns the IO
 * offset of the acquire packet. */
static u32 frame(u32 v)
{
    const u32 w[] = {0x40064, LABEL_OFF, 0x40068, v, 0x41808, 5, 0x41808, 0};
    const u32 at = put_io + 8;
    for (u32 i = 0; i < 8; i++) raw32(0x100000 + put_io + i * 4, w[i]);
    const u32 get = vm_read32(GCM_CONTROL_GUEST_ADDR + 4);
    put_io += 32;
    cellGcm_rsx_consumer_begin();cellGcm_syscall_set_fifo_consumer_body(put_io,get);cellGcm_rsx_consumer_end();
    cellGcm_rsx_process_fifo();
    return at;
}
static void pump(void) { cellGcm_rsx_process_fifo(); }
static int drained(void) { return vm_read32(GCM_CONTROL_GUEST_ADDR + 4) == put_io; }
static void restart(int mode, u32 bound)
{
    gcm_sema_acquire_reset(&s_sema);
    s_sema_mode = mode; s_sema_bound_ms = bound; s_sema_now = fake_now;
    draws = 0;
    produce(0);
}

static void policy_only(void)
{
    gcm_sema_acquire_state s; int why;
    gcm_sema_acquire_reset(&s);
    /* First sight, no producer: pass. */
    assert(gcm_sema_acquire_decide(&s, 2, 0x10, 0, 1, 0, 100, &why) == GCM_SEMA_PASS && why == GCM_SEMA_WHY_NO_PRODUCER);
    /* The value moved: a producer exists, the next mismatch waits... */
    assert(gcm_sema_acquire_decide(&s, 2, 0x10, 1, 2, 10, 100, &why) == GCM_SEMA_WAIT && why == GCM_SEMA_WHY_WAITING);
    assert(gcm_sema_acquire_decide(&s, 2, 0x10, 1, 2, 109, 100, &why) == GCM_SEMA_WAIT);
    /* ...until the producer writes the value. */
    assert(gcm_sema_acquire_decide(&s, 2, 0x10, 2, 2, 110, 100, &why) == GCM_SEMA_PASS && why == GCM_SEMA_WHY_MATCH);
    assert(s.satisfied == 1 && !s.waiting && s.waits == 1 && s.wait_ms == 100);
    /* Labels are 16 bytes apart: another label is its own state. */
    assert(gcm_sema_acquire_decide(&s, 2, 0x20, 7, 8, 120, 100, &why) == GCM_SEMA_PASS && why == GCM_SEMA_WHY_NO_PRODUCER);
    /* Three timeouts in a row demote the label; a satisfied wait resets the run. */
    for (int k = 0; k < 2; k++) {
        assert(gcm_sema_acquire_decide(&s, 2, 0x10, 2, 9, 200 + k * 1000, 100, &why) == GCM_SEMA_WAIT);
        assert(gcm_sema_acquire_decide(&s, 2, 0x10, 2, 9, 300 + k * 1000, 100, &why) == GCM_SEMA_PASS && why == GCM_SEMA_WHY_TIMEOUT);
    }
    assert(gcm_sema_acquire_decide(&s, 2, 0x10, 2, 3, 2500, 100, &why) == GCM_SEMA_WAIT);
    assert(gcm_sema_acquire_decide(&s, 2, 0x10, 3, 3, 2510, 100, &why) == GCM_SEMA_PASS && s.timeouts[1] == 0);
    for (int k = 0; k < 3; k++) {
        assert(gcm_sema_acquire_decide(&s, 2, 0x10, 3, 9, 3000 + k * 1000, 100, &why) == GCM_SEMA_WAIT);
        assert(gcm_sema_acquire_decide(&s, 2, 0x10, 3, 9, 3100 + k * 1000, 100, &why) == GCM_SEMA_PASS && why == GCM_SEMA_WHY_TIMEOUT);
    }
    assert(s.demoted[1]);
    assert(gcm_sema_acquire_decide(&s, 2, 0x10, 3, 9, 9000, 100, &why) == GCM_SEMA_PASS && why == GCM_SEMA_WHY_DEMOTED);
    /* Mode 0 never waits; mode 1 waits without a producer and never demotes. */
    gcm_sema_acquire_reset(&s);
    assert(gcm_sema_acquire_decide(&s, 0, 0x10, 0, 1, 0, 0, &why) == GCM_SEMA_PASS && why == GCM_SEMA_WHY_OFF);
    gcm_sema_acquire_reset(&s);
    assert(gcm_sema_acquire_decide(&s, 1, 0x10, 0, 1, 0, 0, &why) == GCM_SEMA_WAIT);
    assert(gcm_sema_acquire_decide(&s, 1, 0x10, 0, 1, 99999, 0, &why) == GCM_SEMA_WAIT);   /* bound 0: for ever */
    gcm_sema_acquire_reset(&s);
    for (int k = 0; k < 5; k++) {
        const uint64_t t = 1000u * (uint64_t)k;
        assert(gcm_sema_acquire_decide(&s, 1, 0x10, 0, 1, t, 50, &why) == GCM_SEMA_WAIT);
        assert(gcm_sema_acquire_decide(&s, 1, 0x10, 0, 1, t + 50, 50, &why) == GCM_SEMA_PASS &&
               why == GCM_SEMA_WHY_TIMEOUT);
    }
    assert(!s.demoted[1]);
}

int main(void)
{
    policy_only();

    vm_base=mmap(NULL,0x100000000ULL,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANON,-1,0);
    assert(vm_base!=MAP_FAILED);
    ppu_hle_inject_base=0x3000000; ppu_vm_size=0x4000000;
    memset(s_ea_address_table,0xFF,sizeof(s_ea_address_table));
    s_ea_address_table[0]=1;
    s_gcm_syscall_mode=1;s_config.localAddress=0;

    /* 1. Default mode. A label nothing has written yet never holds the
     * walker: the first frame's acquire passes and its draw runs. */
    restart(GCM_SEMA_MODE_PRODUCED, 100);
    frame(1);
    assert(drained() && draws == 1);

    /* 2. The producer has written the label since: the next frame's acquire
     * holds the walker, and the draw that reads the producer's output does
     * not run, however often the walker comes back, until the producer
     * writes the value. */
    produce(1);
    const u32 at = frame(2);
    assert(!drained() && vm_read32(GCM_CONTROL_GUEST_ADDR + 4) <= at + 8 && draws == 1);
    clock_ms += 50; pump(); pump();
    assert(!drained() && draws == 1);
    produce(2); pump();
    assert(drained() && draws == 2 && s_sema.satisfied == 1);

    /* 3. A producer that stops coming costs at most the bound per acquire,
     * then the acquire is passed; after three such timeouts the label is
     * demoted and later acquires on it pass at once. */
    for (u32 k = 0; k < GCM_SEMA_DEMOTE_AFTER; k++) {
        frame(10 + k);
        assert(!drained());
        clock_ms += 101; pump();
        assert(drained());
    }
    assert(s_sema.demoted[gcm_sema_label_index(LABEL_OFF)] && draws == 2 + GCM_SEMA_DEMOTE_AFTER);
    frame(20);
    assert(drained() && draws == 3 + GCM_SEMA_DEMOTE_AFTER);

    /* 4. GCM_SEMA_ACQUIRE=0: never waits, even on a produced label. */
    restart(GCM_SEMA_MODE_OFF, 0);
    produce(1); frame(2); produce(3); frame(4);
    assert(drained() && draws == 2);

    /* 5. GCM_SEMA_ACQUIRE=1: waits on the first acquire, producer seen or not. */
    restart(GCM_SEMA_MODE_ALL, 0);
    frame(1);
    assert(!drained() && draws == 0);
    clock_ms += 100000; pump();
    assert(!drained());
    produce(1); pump();
    assert(drained() && draws == 1);

    munmap(vm_base,0x100000000ULL);
    puts("PASS semaphore acquire: no-producer pass, held draw until the producer's value, bounded wait, demotion, modes 0/1");
    return 0;
}
