/* The production GCM implementation with CPU-only backend fixtures. */
#define main checked_reference_fixture_main
#include "test_gcm_checked_reference.c"
#undef main
#include "../gcm_read_snapshot.h"
#include <errno.h>

static void check_status(int expected, ps3_gcm_read_snapshot_data* out) {
    errno = EDOM;
    assert(ps3_gcm_read_snapshot(out, sizeof(*out)) == expected);
    assert(errno == EDOM);
    assert(out->version == PS3_GCM_READ_SNAPSHOT_VERSION);
    assert(out->struct_size == sizeof(*out));
    assert(out->current_racy == 1);
    if (expected != PS3_GCM_READ_SNAPSHOT_OK) {
        ps3_gcm_read_snapshot_data empty = {0};
        empty.version=PS3_GCM_READ_SNAPSHOT_VERSION;empty.struct_size=sizeof(empty);empty.current_racy=1;
        assert(!memcmp(out,&empty,sizeof(empty)));
    }
}
static void* snapshot_other_thread(void* value) {
    check_status(*(int*)value, &(ps3_gcm_read_snapshot_data){0});
    return NULL;
}
static void busy(SRWLOCK* lock, int expected) {
    pthread_t thread;
    AcquireSRWLockExclusive(lock);
    assert(!pthread_create(&thread, NULL, snapshot_other_thread, &expected));
    assert(!pthread_join(thread, NULL)); /* Must return while lock is still held. */
    ReleaseSRWLockExclusive(lock);
    assert(TryAcquireSRWLockExclusive(&s_gcm_fifo_lock));
    ReleaseSRWLockExclusive(&s_gcm_fifo_lock);
}
int main(void) {
    _Static_assert(sizeof(ps3_gcm_read_snapshot_data)==128,"version-1 ABI size");
    _Static_assert(offsetof(ps3_gcm_read_snapshot_data,ref_pub_count)==80,"version-1 ABI uint64 offset");
    _Static_assert(offsetof(ps3_gcm_read_snapshot_data,trace)==96,"version-1 ABI trace offset");
    ps3_gcm_read_snapshot_data out;
    errno = EDOM;
    assert(ps3_gcm_read_snapshot(NULL, sizeof(out)) == PS3_GCM_READ_SNAPSHOT_INVALID);
    assert(errno == EDOM);
    unsigned char short_output[sizeof(out) + 8];
    memset(short_output, 0xA5, sizeof(short_output));
    assert(ps3_gcm_read_snapshot((void*)short_output, 4) == PS3_GCM_READ_SNAPSHOT_INVALID);
    for (unsigned i = 4; i < sizeof(short_output); ++i) assert(short_output[i] == 0xA5);
    check_status(PS3_GCM_READ_SNAPSHOT_UNAVAILABLE, &out);
    vm_base=mmap(NULL,UINT64_C(0x100000000),PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANON,-1,0);
    assert(vm_base != MAP_FAILED);
    ppu_hle_inject_base=0x3000000; ppu_vm_size=0x4000000;
    check_status(PS3_GCM_READ_SNAPSHOT_UNAVAILABLE, &out); /* Not initialized. */
    s_gcm_initialized=1;
    const u32 control=GCM_CONTROL_GUEST_ADDR;
    raw32(control,0x3450); raw32(control+4,0x2340); raw32(control+8,0x1230);
    s_fifo_getoff=0x1110; s_fifo_calloff=0x2220; s_gcm_context_ea=0x3330;
    s_deferred_reports=1; s_reports.count=7;
    atomic_store(&s_checked_ref_failed,1); s_checked_ref_receipt=UINT64_C(0x123456789ABC);
    g_gcm_ref_pub_count=UINT64_C(0x23456789ABCD);
    /* Queue sequence arithmetic must work across uint32 wrap. */
    s_ref_qhead=UINT32_MAX-1; s_ref_qtail=1;
    s_ref_q[(UINT32_MAX-1)%GCM_REF_QLEN]=0x4560;
    s_ref_q[0]=0x6780;
    s_tr_i=GCM_TRACE_N+2;
    for (u32 i=s_tr_i-4;i<s_tr_i;++i) {s_tr_off[i%GCM_TRACE_N]=i*4;s_tr_w[i%GCM_TRACE_N]=0x40000+i;}
    ppu_context context;memset(&context,0x5A,sizeof(context));g_active_ctx=&context;
    ppu_context context_before=context;
    u8 guest_before[12];memcpy(guest_before,vm_base+control,12);
    check_status(PS3_GCM_READ_SNAPSHOT_OK,&out);
    assert(out.validity == (PS3_GCM_READ_SNAPSHOT_VALID_CONTROL|PS3_GCM_READ_SNAPSHOT_VALID_FIFO|
        PS3_GCM_READ_SNAPSHOT_VALID_REF|PS3_GCM_READ_SNAPSHOT_VALID_TRACE|
        PS3_GCM_READ_SNAPSHOT_VALID_REF_NEXT|PS3_GCM_READ_SNAPSHOT_VALID_REF_LAST));
    assert(out.control_ea==control&&out.control_put==0x3450&&out.control_get==0x2340&&out.control_ref==0x1230);
    assert(out.internal_get==0x1110&&out.calloff==0x2220&&out.context_ea==0x3330);
    assert(out.checked_failed==1&&out.checked_receipt==UINT64_C(0x123456789ABC));
    assert(out.ref_pub_count==UINT64_C(0x23456789ABCD)&&out.deferred_reports==7);
    assert(out.ref_qhead==UINT32_MAX-1&&out.ref_qtail==1&&out.ref_pending==3);
    assert(out.ref_next==0x4560&&out.ref_last==0x6780&&out.trace_count==4);
    for(u32 i=0;i<4;++i){u32 n=s_tr_i-4+i;assert(out.trace[i].io==n*4&&out.trace[i].header==0x40000+n);}
    assert(!memcmp(guest_before,vm_base+control,12));
    assert(g_active_ctx==&context&&!memcmp(&context,&context_before,sizeof(context)));
    assert(!flushed&&!live_flushed&&!checked_calls&&!notified&&!broken&&!watch_writes&&!draw_words);
    assert(s_ref_qhead==UINT32_MAX-1&&s_ref_qtail==1&&s_reports.count==7&&s_tr_i==GCM_TRACE_N+2);
    busy(&s_gcm_fifo_lock,PS3_GCM_READ_SNAPSHOT_FIFO_BUSY);
    busy(&s_ref_pub_lock,PS3_GCM_READ_SNAPSHOT_REF_BUSY);
    /* Same-thread re-entry must be nonblocking too. */
    AcquireSRWLockExclusive(&s_gcm_fifo_lock);
    check_status(PS3_GCM_READ_SNAPSHOT_FIFO_BUSY,&out);
    ReleaseSRWLockExclusive(&s_gcm_fifo_lock);
    s_ref_qhead=s_ref_qtail; s_tr_i=0;
    check_status(PS3_GCM_READ_SNAPSHOT_OK,&out);
    assert(out.ref_pending==0&&out.ref_next==0&&out.ref_last==0&&out.trace_count==0);
    assert(!(out.validity&(PS3_GCM_READ_SNAPSHOT_VALID_REF_NEXT|PS3_GCM_READ_SNAPSHOT_VALID_REF_LAST)));
    /* Bounded output tail remains caller-owned. */
    struct {ps3_gcm_read_snapshot_data data;u8 tail[8];} large;
    memset(&large,0xA5,sizeof(large));
    assert(ps3_gcm_read_snapshot(&large.data,sizeof(large))==0);
    for(unsigned i=0;i<sizeof(large.tail);++i)assert(large.tail[i]==0xA5);
    s_ref_qtail=s_ref_qhead+GCM_REF_QLEN+1;
    check_status(PS3_GCM_READ_SNAPSHOT_UNAVAILABLE,&out);
    s_ref_qtail=s_ref_qhead;
    ppu_vm_size=control+11;check_status(PS3_GCM_READ_SNAPSHOT_UNAVAILABLE,&out);
    /* Zero VM size denotes 4 GiB, but injection arithmetic must not wrap. */
    ppu_vm_size=0;ppu_hle_inject_base=UINT32_MAX-0x1000;
    check_status(PS3_GCM_READ_SNAPSHOT_UNAVAILABLE,&out);
    ppu_hle_inject_base=UINT32_MAX-0x2000-10;
    check_status(PS3_GCM_READ_SNAPSHOT_UNAVAILABLE,&out);
    ppu_hle_inject_base=0x3000000;ppu_vm_size=0x4000000;
    u8* mapping=vm_base;vm_base=NULL;check_status(PS3_GCM_READ_SNAPSHOT_UNAVAILABLE,&out);
    vm_base=mapping;g_active_ctx=NULL;
    assert(!munmap(vm_base,UINT64_C(0x100000000)));vm_base=NULL;
    puts("PASS GCM read snapshot: bounded ABI, real try-lock contention, read-only metadata, errno/context, unavailable ranges");
    return 0;
}
