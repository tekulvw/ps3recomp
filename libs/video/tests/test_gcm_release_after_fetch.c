/* Real cellGcm FIFO walker: a label release must not become guest-visible
 * before the walker has fetched past the control transfer that follows it
 * (docs/RSX_RELEASE_AFTER_FETCH.md). A synthetic producer reacts to a label
 * the instant it is written -- the worst case of a walker thread that loses
 * its CPU right after publishing -- and recycles the segment that holds the
 * release, branch included. No GPU, no guest content. */
static void during_copy(unsigned io);
#define GCM_RELEASE_COPY_TEST(io) during_copy(io)
#include "../cellGcmSys.c"
#undef GCM_RELEASE_COPY_TEST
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
static unsigned locked;
void ppu_resv_break_store(uint64_t ea) { (void)ea; assert(locked); }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a;(void)v;(void)w; }
static u32 recycle_get, recycled_at_get, appended;
static void recycle_on_get(void);
int spu_coh_is_reserved(uint32_t a) { return recycle_get && a==GCM_CONTROL_GUEST_ADDR+4; }
static u32 mixed_report, publications, replayed, replay_ea, landed;
static int expect_copy;
void spu_coh_notify_write(uint32_t a) {
    assert(locked);
    if(recycle_get && a==GCM_CONTROL_GUEST_ADDR+4 && vm_read32(a)==recycle_get)
        recycle_on_get();
    if(mixed_report && a==mixed_report){
        assert(publications==1 && vm_read32(a+8)==0xffff && vm_read32(a+12)==0);
        ++publications;
    }
}
void spu_lockline_lock(void) { assert(!locked); locked=1; }
void spu_lockline_unlock(void) { assert(locked); locked=0; }
int rsx_draw_engine_enabled(void) { return 1; }
int rsx_live_draw_enabled(void) { return 0; }
void rsx_draw_engine_method(u32 m, u32 v) { (void)m; (void)v; }
void rsx_draw_engine_method_at(u32 m,u32 v,u32 ea){
    if(m==0x208 && v==0x7766)++appended;
    if(mixed_report && m==0x300){
        assert(publications==4 && replayed==34 && v==0x55 && !landed);
        ++landed;
    }
    if(mixed_report && (m==0x1f00 || m==0x200 || m==0x204)){
        /* Replaying a recycled packet must use its original payload and EA. */
        assert(publications==(expect_copy?4u:0u));
        if(replayed<32){
            assert(m==0x1f00 && v==0x20000000u+4*replayed);
            assert(ea==replay_ea+4*replayed);
        }else{
            assert(replayed<34 && m==0x200+4*(replayed-32) && v==replayed);
            assert(ea==replay_ea+4*(replayed+1));
        }
        ++replayed;
    }
    rsx_draw_engine_method(m,v);
}
void rsx_live_draw_method(u32 m, u32 v) { (void)m; (void)v; }
void rsx_draw_engine_flush(void) {}
void rsx_live_draw_flush(void) {}
void rsx_state_init(rsx_state* s) { memset(s,0,sizeof(*s)); }
int rsx_process_method(rsx_state* s,u32 m,u32 v) { (void)s; if(m==0x50u)g_rsx_last_reference=v; return 0; }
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
/* The backend never completes on its own: every label below can only reach
 * guest memory through early release, at its FIFO position. */
static u64 issued, completed;
int rsx_draw_engine_async_available(void){return 1;}
u64 rsx_draw_engine_submit_async(void){return ++issued;}
int rsx_draw_engine_completion_status(u64 ticket,int wait){
    if(wait&&ticket>completed)completed=ticket;
    return ticket<=completed;
}
void rsx_draw_engine_set_report_barrier(int(*barrier)(void)){(void)barrier;}
int rsx_draw_engine_checked_ready(void) { return 1; }
int rsx_draw_engine_flush_checked(void) { completed=issued; return 1; }
int ps3_critical_enabled(void){return 0;}
uint64_t ps3_critical_now_ns(void){return 1;}
void ps3_critical_emit_capture(uint64_t c,uint32_t k,uint64_t o,uint64_t sub,const uint64_t*w,uint32_t n){
    (void)c;(void)k;(void)o;(void)sub;(void)w;(void)n;
}

#define IO_EA(io) (0x100000u+(io))
#define JUMP(io)  (0x20000000u|(io))
#define CALL(io)  ((io)|2u)
#define RET       0x00020000u
#define UNTOUCHED 0xa5a5a5a5u
static void raw32(u32 ea,u32 v) { v=ps3_bswap32(v);memcpy(vm_base+ea,&v,4); }
static void put_words(u32 io,const u32* w,u32 n) { for(u32 i=0;i<n;i++)raw32(IO_EA(io+i*4),w[i]); }
static u32 label_ea(u32 off) { return VM_HLE_INJECT_BASE+off; }

/* The producer: it waits on one label and, the moment that label holds the
 * value it waits for, recycles the segment the release sat in -- here by
 * re-pointing the segment's closing branch at a block it has not written
 * yet. It runs from the label's publication itself (the SPURS line-commit
 * seam), so no host scheduling can put the walker's next fetch first. */
static u32 producer_label, producer_value, producer_patch_io, producer_patch_word;
static unsigned producer_runs;
static u32 producer_seen_get;
static u32 producer_clear_from, producer_clear_to;
void (*g_host_line_write_hook)(uint32_t line);
/* The GET store itself permits recycling, even before the label hook.
 * Poison the private copy's entire source, including the closing JUMP. */
static void recycle_on_get(void)
{
    assert(!publications && !replayed && !recycled_at_get);
    for(u32 i=0;i<producer_clear_to;i+=4)raw32(IO_EA(i),0xffffffffu);
    ++recycled_at_get;
    recycle_get=0;
}

static u32 move_put, change_context, nested_scan;
static void during_copy(unsigned io)
{
    if(nested_scan) assert(io<=8); /* stop before following even the first CALL */
    if(move_put){
        const u32 extra[]={0x40208,0x7766};
        put_words(move_put,extra,2);
        raw32(GCM_CONTROL_GUEST_ADDR,move_put+8);
        move_put=0;
    }
    if(change_context){
        raw32(s_gcm_ctx_out_ea,change_context);
        change_context=0;
    }
}
static void producer(uint32_t line) {
    if(mixed_report){
        if(!publications){
            assert(line==label_ea(0x900) && vm_read32(line)==0x11);
            assert(vm_read32(mixed_report+12)==UNTOUCHED);
        }else{
            assert((publications==2 || publications==3) && line==label_ea(0x980));
            assert(vm_read32(line)==0x22);
        }
        ++publications;
    }
    if(!producer_label||producer_runs||line!=(producer_label&~127u))return;   /* it recycles once */
    if(vm_read32(producer_label)!=producer_value)return;
    producer_runs++;
    producer_seen_get=vm_read32(GCM_CONTROL_GUEST_ADDR+4);
    if(producer_clear_to){
        /* Recycle the whole block: clear it, then start filling it with
         * data (a float that decodes as a JUMP into unmapped IO). */
        for(u32 io=producer_clear_from;io<producer_clear_to;io+=4)raw32(IO_EA(io),0);
        raw32(IO_EA(producer_clear_to-4),0x3F7FFFFFu);
        return;
    }
    raw32(IO_EA(producer_patch_io),producer_patch_word);
}

static void reset(void) {
    memset(&s_reports,0,sizeof(s_reports));s_reports.generation=1;
    s_deferred_reports=1;s_early_release=1;s_early_fifo_sync=1;s_reports.early_mode=1;s_frames_ahead=0;
    issued=completed=0;producer_label=0;producer_runs=0;producer_seen_get=0;
    for(u32 off=0x800;off<0xC00;off+=0x10)raw32(label_ea(off),UNTOUCHED);
}
static void run(u32 put) {
    cellGcm_rsx_consumer_begin();cellGcm_syscall_set_fifo_consumer_body(put,0);cellGcm_rsx_consumer_end();
    cellGcm_rsx_process_fifo();
}

/* First label, main-memory report, two identical semaphore writes. Recycle
 * all bytes at the first hook. A JUMP-shaped payload is data. The second
 * packet, which crosses neither PUT nor a page, must still execute once.
 * At ordinary completion the queue retires without repeating any write. */
static void mixed_tail(int jump)
{
    reset();
    mixed_report=IO_EA(0x6000);
    raw32(mixed_report+12,UNTOUCHED);
    s_report_dma=GCM_REPORT_DMA_HOST;
    publications=replayed=landed=0;
    const u32 head[]={0x41d6c,0x900,0x41d74,0x11,0x41800,0x01006000,
                      0x40064,0x980,0x4006c,0x22,0x4006c,0x22,
                      0x40000000u|(32u<<18)|0x1f00u};
    put_words(0,head,sizeof head/4);
    u32 io=sizeof head;
    replay_ea=IO_EA(io);
    for(u32 i=0;i<32;++i,io+=4)raw32(IO_EA(io),JUMP(i*4));
    const u32 tail[]={0x80200,32,33,JUMP(0x300)};
    const u32 destination[]={0x40300,0x55,JUMP(0x400)};
    put_words(0x300,destination,3);
    put_words(io,tail,3+jump);
    io+=12+4*jump;
    producer_label=label_ea(0x900);producer_value=0x11;
    producer_clear_from=0;producer_clear_to=io;
    const u32 put=jump?0x400:io;
    recycled_at_get=0;
    if(expect_copy && jump)recycle_get=0x300;
    run(put);
    assert(producer_runs==1 && publications==4 && replayed==34);
    assert(recycled_at_get==(u32)(expect_copy && jump));
    assert(landed==(u32)jump && producer_seen_get==(jump?0x300u:put));
    assert(s_fifo_getoff==put && !s_release_hold_n);
    assert(!s_reports.failed && s_reports.applied_early==4);
    cellGcm_rsx_consumer_begin();
    assert(gcm_reports_progress(RSX_REPORTS_WAIT_ALL,1));
    cellGcm_rsx_consumer_end();
    assert(!s_reports.count && publications==4);
    mixed_report=producer_clear_to=0;
    s_report_dma=GCM_REPORT_DMA_LOCAL;
}

/* Rejected scans must be side-effect free, including a rejection after
 * copying an apparently valid prefix. Do not send malformed data through
 * the ordinary walker to check this. */
static void rejected_tails(void)
{
    const u32 stops[]={JUMP(8),JUMP(0),CALL(0x400),RET,0x40068,0x40050,0x41800,
                       0xfead0000u,0x4e920u,0x40000,0x40188,0x42000,0x80200,JUMP(0x300000)};
    cellGcm_rsx_consumer_begin();
    for(unsigned i=0;i<sizeof stops/sizeof stops[0];++i){
        const u32 words[]={0x40200,7,stops[i],8};
        put_words(0,words,4);
        cellGcm_syscall_set_fifo_consumer_body(16,0);
        int budget=4;
        assert(!gcm_release_copy_tail(16,&budget,1));
        assert(budget==4 && !s_fifo_getoff && !vm_read32(GCM_CONTROL_GUEST_ADDR+4));
    }
    /* Outer CALL at 8 would return to the JUMP at 12. The callee at 16
     * itself calls 24. Neither call may consume the one real return slot. */
    const u32 nested[]={0x40200,7,CALL(16),JUMP(36),CALL(24),RET,0x40204,8,RET};
    put_words(0,nested,sizeof nested/4);
    cellGcm_syscall_set_fifo_consumer_body(sizeof nested,0);
    int nested_budget=16;
    nested_scan=1;
    assert(!gcm_release_copy_tail(sizeof nested,&nested_budget,1));
    nested_scan=0;
    assert(!s_fifo_calloff && !s_fifo_getoff && !vm_read32(GCM_CONTROL_GUEST_ADDR+4));
    assert(nested_budget==16);
    const u32 plain[]={0x40200,7,0x40204,8};
    cellGcm_syscall_set_fifo_consumer_body(sizeof plain,0);
    put_words(0,plain,4);
    int budget=0;
    assert(!gcm_release_copy_tail(16,&budget,1) && !budget && !s_fifo_getoff);
    budget=4;
    atomic_store(&s_native_handoff_count,1);
    assert(!gcm_release_copy_tail(16,&budget,1));
    atomic_store(&s_native_handoff_count,0);
    s_fifo_calloff=0x200; /* no lookahead while a return address is live */
    assert(!gcm_release_copy_tail(16,&budget,1) && s_fifo_calloff==0x200);
    s_fifo_calloff=0;
    s_gcm_context_ea=0x8000;
    s_gcm_ctx_out_ea=0x9000;
    raw32(0x9000,0x8000);
    raw32(0x8000,IO_EA(0));
    raw32(0x8004,IO_EA(12)); /* final argument is beyond this ring */
    assert(!gcm_release_copy_tail(16,&budget,1));
    raw32(0x8004,IO_EA(16));
    change_context=0xa000;
    assert(!gcm_release_copy_tail(16,&budget,1) && !change_context);
    s_gcm_context_ea=s_gcm_ctx_out_ea=0;
    assert(budget==4 && !s_fifo_getoff && !vm_read32(GCM_CONTROL_GUEST_ADDR+4));
    put_words(0xffff8,plain,4);
    cellGcm_syscall_set_fifo_consumer_body(0x100008,0xffff8);
    assert(!gcm_release_copy_tail(0x100008,&budget,1) && budget==4);
    cellGcm_syscall_set_fifo_consumer_body(0x80,0xffff8);
    assert(!gcm_release_copy_tail(0x80,&budget,1) && budget==4);
    cellGcm_rsx_consumer_end();
}

/* Appending during the scan invalidates the early path. The normal pass
 * still owns its old PUT, and the next pass consumes the append once. */
static void moving_put(void)
{
    reset();
    const u32 seg[]={0x41d6c,0x900,0x41d74,0x11,0x40200,0x55,0x40204,0x66};
    put_words(0,seg,sizeof seg/4);
    move_put=sizeof seg;
    run(sizeof seg);
    assert(!move_put && !appended && s_fifo_getoff==sizeof seg);
    assert(vm_read32(label_ea(0x900))==0x11);
    cellGcm_rsx_process_fifo();
    assert(appended==1 && s_fifo_getoff==sizeof seg+8);
    cellGcm_rsx_process_fifo();
    assert(appended==1);
}

int main(int argc,char** argv) {
    vm_base=mmap(NULL,0x100000000ULL,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANON,-1,0);
    assert(vm_base!=MAP_FAILED);
    ppu_hle_inject_base=0x3000000; ppu_vm_size=0x4000000;
    memset(s_ea_address_table,0xFF,sizeof(s_ea_address_table));
    s_ea_address_table[0]=1;s_ea_address_table[1]=2;
    s_gcm_syscall_mode=1;s_config.localAddress=0;
    setenv("PS3RECOMP_RSX_REPORT_SPURS_KICK","1",1);
    g_host_line_write_hook=producer;

    expect_copy=argc==2 && !strcmp(argv[1],"copy");
    mixed_tail(1);
    mixed_tail(0);
    assert(s_release_copy==expect_copy);
    if(expect_copy){rejected_tails();moving_put();}

    /* 1. A segment that ends in a backend release and a JUMP out of it. The
     * producer recycles the segment on that release and re-points the JUMP
     * at a block it has not filled. The walker must already have taken the
     * JUMP it was given: segment A runs, the unfilled block does not. */
    reset();
    { const u32 seg[]={0x41d6c,0x900,0x41d74,0x11,JUMP(0x100)}; put_words(0x000,seg,5); }
    { const u32 a[]={0x41d6c,0x980,0x41d74,0x22,JUMP(0x400)};   put_words(0x100,a,5); }
    { const u32 junk[]={0x41d6c,0xA00,0x41d74,0x33,JUMP(0x400)};put_words(0x200,junk,5); }
    producer_label=label_ea(0x900);producer_value=0x11;producer_patch_io=0x010;producer_patch_word=JUMP(0x200);
    run(0x400);
    assert(producer_runs==1);
    assert(vm_read32(label_ea(0x900))==0x11);
    assert(vm_read32(label_ea(0x980))==0x22);
    assert(vm_read32(label_ea(0xA00))==UNTOUCHED);
    /* GET already leads the release when the producer sees it. */
    assert(producer_seen_get==0x100);

    /* 1b. The release sits early in a long segment. On the label the
     * producer clears the whole segment and starts writing data into it, so
     * every word the walker had not fetched yet is gone. The walker must
     * still execute the original tail: its closing release lands, and no
     * data word is decoded as a command. */
    reset();
    { const u32 head[]={0x41d6c,0x900,0x41d74,0x11}; put_words(0x000,head,4); }
    for(u32 io=0x010;io<0x400;io+=8){ const u32 nop2[]={0x40100,0}; put_words(io,nop2,2); }
    { const u32 tail[]={0x41d6c,0x980,0x41d74,0x22,JUMP(0x800)}; put_words(0x400,tail,5); }
    producer_label=label_ea(0x900);producer_value=0x11;producer_patch_io=0;producer_patch_word=0;
    producer_clear_from=0x000;producer_clear_to=0x414;
    run(0x800);
    assert(producer_runs==1&&vm_read32(label_ea(0x980))==0x22&&s_fifo_getoff==0x800);
    producer_clear_to=0;

    /* 1c. A segment that releases thousands of times before its branch (a
     * release per draw) is held as a whole: none of it lands, and nothing
     * is forced, until the JUMP is taken. */
    reset();
    { u32 io=0x1000;
      for(u32 i=0;i<3000;i++){ const u32 rel[]={0x41d6c,0x900+(i&1)*0x80,0x41d74,i+1}; put_words(io,rel,4); io+=16; }
      raw32(IO_EA(io),JUMP(0x100)); producer_patch_io=io; }
    { const u32 a[]={0x41d6c,0xA80,0x41d74,0x22,JUMP(0x400)};   put_words(0x100,a,5); }
    { const u32 junk[]={0x41d6c,0xA00,0x41d74,0x33,JUMP(0x400)};put_words(0x200,junk,5); }
    producer_label=label_ea(0x900);producer_value=1;producer_patch_word=JUMP(0x200);
    { const unsigned long long forced=s_release_hold_forced;
      cellGcm_rsx_consumer_begin();cellGcm_syscall_set_fifo_consumer_body(0x400,0x1000);cellGcm_rsx_consumer_end();
      cellGcm_rsx_process_fifo();
      assert(s_release_hold_forced==forced); }
    assert(producer_runs==1&&vm_read32(label_ea(0xA80))==0x22&&vm_read32(label_ea(0xA00))==UNTOUCHED);
    assert(vm_read32(label_ea(0x900))==2999&&vm_read32(label_ea(0x980))==3000);

    /* 2. The same with NV406E (0x6C) releases and a CALL/RET pair: the
     * release before the CALL is not visible until the CALL is taken, and
     * the one inside the called block not until the RET is. */
    reset();
    { const u32 seg[]={0x40064,0x910,0x4006c,0x44,CALL(0x100),0x40064,0x990,0x4006c,0x55}; put_words(0x000,seg,9); }
    { const u32 sub[]={0x40064,0x920,0x4006c,0x66,RET};   put_words(0x100,sub,5); }
    { const u32 junk[]={0x40064,0xA10,0x4006c,0x77,RET}; put_words(0x200,junk,5); }
    producer_label=GCM_LABEL_GUEST_BASE+0x910;producer_value=0x44;producer_patch_io=0x010;producer_patch_word=CALL(0x200);
    run(0x024);
    assert(producer_runs==1);
    assert(vm_read32(label_ea(0x920))==0x66&&vm_read32(label_ea(0x990))==0x55);
    assert(vm_read32(label_ea(0xA10))==UNTOUCHED);
    reset();
    { const u32 seg[]={CALL(0x100),0x40064,0x990,0x4006c,0x55}; put_words(0x000,seg,5); }
    { const u32 sub[]={0x40064,0x920,0x4006c,0x66,RET};   put_words(0x100,sub,5); }
    /* The producer replaces the RET with a branch into its unfilled block. */
    { const u32 junk[]={0x40064,0xA10,0x4006c,0x77,JUMP(0x014)}; put_words(0x200,junk,5); }
    producer_label=GCM_LABEL_GUEST_BASE+0x920;producer_value=0x66;producer_patch_io=0x110;producer_patch_word=JUMP(0x200);
    run(0x014);
    assert(producer_runs==1&&vm_read32(label_ea(0x990))==0x55&&vm_read32(label_ea(0xA10))==UNTOUCHED);

    /* 3. Visibility is held, never lost or reordered: a pass that ends on
     * `put` right after a release publishes it, and releases keep stream
     * order (the second write to one label wins). */
    reset();
    { const u32 seg[]={0x41d6c,0x900,0x41d74,0x1,0x41d6c,0x900,0x41d74,0x2,0x41d6c,0x940,0x41d74,0x3}; put_words(0x000,seg,12); }
    run(0x030);
    assert(vm_read32(label_ea(0x900))==0x2&&vm_read32(label_ea(0x940))==0x3);

    /* 4. An ACQUIRE reads label memory, so held releases land before it is
     * evaluated: a stream that releases and then acquires its own label must
     * not wait on itself. */
    setenv("GCM_SEMA_ACQUIRE","1",1);
    reset();
    { const u32 seg[]={0x40064,0x930,0x4006c,0x5,0x40068,0x5,0x40064,0x9a0,0x4006c,0x6}; put_words(0x000,seg,10); }
    run(0x028);
    assert(vm_read32(label_ea(0x9a0))==0x6&&s_fifo_getoff==0x028);
    unsetenv("GCM_SEMA_ACQUIRE");

    /* 5. A long branch-free stretch does not hold a release for ever: once
     * the walker has fetched GCM_RELEASE_FETCH_WINDOW bytes past it, it is
     * published even though no branch has come. */
    reset();
    { const u32 rel[]={0x41d6c,0x950,0x41d74,0x7}; put_words(0x000,rel,4); }
    for(u32 io=0x010;io<0x010+GCM_RELEASE_FETCH_WINDOW+0x20;io+=4)raw32(IO_EA(io),0); /* NOPs */
    producer_label=label_ea(0x950);producer_value=0x7;producer_patch_io=0x0FFF0;producer_patch_word=0;
    s_release_hold_published_at=0;
    run(0x010+GCM_RELEASE_FETCH_WINDOW+0x20);
    assert(producer_runs==1&&vm_read32(label_ea(0x950))==0x7);
    assert(s_release_hold_published_at>=GCM_RELEASE_FETCH_WINDOW&&s_release_hold_published_at<0x010+GCM_RELEASE_FETCH_WINDOW+0x20);

    /* 6. PS3RECOMP_GCM_RELEASE_AFTER_FETCH=0 restores publication at the
     * release itself; the producer then wins the race, as before. */
    s_release_after_fetch=0;
    reset();
    { const u32 seg[]={0x41d6c,0x900,0x41d74,0x11,JUMP(0x100)}; put_words(0x000,seg,5); }
    { const u32 a[]={0x41d6c,0x980,0x41d74,0x22,JUMP(0x400)};   put_words(0x100,a,5); }
    { const u32 junk[]={0x41d6c,0xA00,0x41d74,0x33,JUMP(0x400)};put_words(0x200,junk,5); }
    producer_label=label_ea(0x900);producer_value=0x11;producer_patch_io=0x010;producer_patch_word=JUMP(0x200);
    run(0x400);
    assert(producer_runs==1&&vm_read32(label_ea(0xA00))==0x33&&vm_read32(label_ea(0x980))==UNTOUCHED);
    s_release_after_fetch=-1;

    s_deferred_reports=0;s_early_release=s_early_fifo_sync=0;
    munmap(vm_base,0x100000000ULL);
    puts("PASS release after fetch: segment-tail JUMP, CALL and RET recycled on their release, cleared segment, thousands of releases before a branch, stream order, acquire, fetch window, switch off");
    return 0;
}
