/* Real MFC/coherence fixture: the recorder never substitutes the operation. */
#define main unused_mfc_record_fixture_main
#include "test_spu_mfc_slots.c"
#undef main
#include "../spu_atomic_record.h"
#include <stdatomic.h>
#include <errno.h>

static spu_context ar_a, ar_b, ar_saved;
static ps3_spu_atomic_record_snapshot_data ar_snap;
static const uint32_t ar_ids[] = {17, 23};
enum { AR_EA=0x20004, AR_LSA=0x1000 };

static uint32_t ar_read(const uint8_t* p)
{ return (uint32_t)p[0]<<24 | (uint32_t)p[1]<<16 | (uint32_t)p[2]<<8 | p[3]; }
static void ar_write(uint8_t* p, uint32_t v)
{ p[0]=(uint8_t)(v>>24);p[1]=(uint8_t)(v>>16);p[2]=(uint8_t)(v>>8);p[3]=(uint8_t)v; }
static void ar_init(spu_context* c, unsigned id, unsigned image)
{
    spu_context_init(c,id);c->image_id=9;c->pc=0x3040;
    c->resident_code[0].image_id=(int)image;c->resident_code[0].lsa=0x3000;c->resident_code[0].size=0x200;
    c->gpr[0]._u32[0]=0x3060;c->gpr[3]._u32[0]=3;c->gpr[4]._u32[0]=4;
    c->gpr[6]._u32[0]=6;c->gpr[7]._u32[0]=7;c->gpr[8]._u32[0]=8;
    c->gpr[9]._u32[0]=9;c->gpr[13]._u32[0]=13;c->gpr[80]._u32[0]=80;
    ar_write(c->ls+0x1DC,5);
}
static void ar_command(spu_context* c,uint32_t cmd,uint32_t ea,uint32_t lsa)
{
    c->mfc_eal=ea;c->mfc_eah=0;c->mfc_lsa=lsa;
    errno=EDOM;spu_wrch(c,MFC_Cmd,spu_make_preferred_u32(cmd));CHECK(errno==EDOM);
}
static void ar_snapshot(void)
{
    memcpy(&ar_saved,&ar_a,sizeof ar_a);errno=EAGAIN;
    CHECK(ps3_spu_atomic_record_snapshot(&ar_snap)==0);CHECK(errno==EAGAIN);
    CHECK(memcmp(&ar_saved,&ar_a,sizeof ar_a)==0);
    CHECK(ar_snap.version==PS3_SPU_ATOMIC_RECORD_VERSION);
    CHECK(ar_snap.count<=256&&ar_snap.skipped<=256);
    for(unsigned i=0;i<ar_snap.count;i++) {
        const ps3_spu_atomic_record_entry* r=&ar_snap.records[i];
        CHECK(r->sequence>=ar_snap.first_sequence&&r->sequence<=ar_snap.last_sequence);
        CHECK(!i||ar_snap.records[i-1].sequence<r->sequence);
        CHECK(r->end_qpc_ns>=r->begin_qpc_ns&&r->begin_qpc_ns>0);
    }
}
static uint64_t ar_hash(const uint8_t* p,size_t n)
{uint64_t h=1469598103934665603ULL;for(size_t i=0;i<n;i++)h=(h^p[i])*1099511628211ULL;return h;}

static void ar_basic(int enabled)
{
    if(enabled){errno=ENOSPC;CHECK(ps3_spu_atomic_record_configure(AR_EA,ar_ids,2)==0);CHECK(errno==ENOSPC);}
    ar_init(&ar_a,7,17);ar_init(&ar_b,8,23);ar_write(guest_memory+AR_EA,0x112233);
    ar_command(&ar_a,MFC_GETLLAR_CMD,AR_EA,AR_LSA);CHECK(ar_a.atomic_stat==4);
    ar_write(ar_a.ls+AR_LSA+4,0x44556677);
    ar_command(&ar_a,MFC_PUTLLC_CMD,AR_EA,AR_LSA);CHECK(ar_a.atomic_stat==0);
    ar_command(&ar_a,MFC_GETLLAR_CMD,AR_EA,AR_LSA);
    ar_command(&ar_b,MFC_GETLLAR_CMD,AR_EA,AR_LSA);
    ar_write(ar_b.ls+AR_LSA+4,0xABCDDCBA);
    ar_command(&ar_b,MFC_PUTLLUC_CMD,AR_EA,AR_LSA);
    ar_write(ar_a.ls+AR_LSA+4,0xDEADBEEF);
    ar_command(&ar_a,MFC_PUTLLC_CMD,AR_EA,AR_LSA);CHECK(ar_a.atomic_stat==1);
    CHECK(ar_read(guest_memory+AR_EA)==0xABCDDCBA);
    ar_write(ar_a.ls+AR_LSA+4,0x01020304);
    ar_command(&ar_a,MFC_PUTQLLUC_CMD,AR_EA,AR_LSA);CHECK(ar_a.atomic_stat==2);
    ar_snapshot();
    CHECK(ar_snap.configured==(uint32_t)enabled);CHECK(ar_snap.count==(enabled?7u:0u));
    if(enabled){
        const uint32_t words[]={0x112233,0x44556677,0x44556677,0x44556677,0xABCDDCBA,0xDEADBEEF,0x01020304};
        const uint32_t status[]={4,0,4,4,2,1,2};
        CHECK(ar_snap.published==7&&ar_snap.dropped==0&&ar_snap.overwritten==0&&ar_snap.skipped==0);
        for(unsigned i=0;i<7;i++) {
            const ps3_spu_atomic_record_entry* r=&ar_snap.records[i];
            CHECK(r->word_value==words[i]&&r->atomic_status==status[i]);
            CHECK(r->line_ea==0x20000&&r->lsa==AR_LSA&&r->word_ea==AR_EA);
            CHECK(r->code_image_id==((i==3||i==4)?23u:17u));
            CHECK(r->context_image_id==9&&r->ctx_pc==0x3040&&r->r0_link==0x3060&&r->wid==5);
            CHECK(r->gpr3==3&&r->gpr4==4&&r->gpr6==6&&r->gpr7==7&&r->gpr8==8&&r->gpr9==9&&r->gpr13==13&&r->gpr80==80);
        }
    }
    printf("RECORD_GUEST %016llx %016llx %016llx %u %u %u %u\n",
        (unsigned long long)ar_hash(guest_memory,sizeof guest_memory),
        (unsigned long long)ar_hash(ar_a.ls,SPU_LS_SIZE),
        (unsigned long long)ar_hash(ar_b.ls,SPU_LS_SIZE),
        ar_a.atomic_stat,ar_b.atomic_stat,ar_a.resv_valid,ar_b.resv_valid);
    spu_coh_unregister(&ar_a);spu_coh_unregister(&ar_b);
}
static void ar_filter(void)
{
    CHECK(!ps3_spu_atomic_record_configure(AR_EA,ar_ids,2));ar_init(&ar_a,7,17);
    ar_command(&ar_a,MFC_GETLLAR_CMD,AR_EA,AR_LSA);
    ar_a.resident_code[0].image_id=0;ar_a.image_id=17;
    ar_command(&ar_a,MFC_GETLLAR_CMD,AR_EA,AR_LSA); /* context image alone is insufficient */
    ar_write(ar_a.ls+AR_LSA+4,0xFFFF);
    ar_command(&ar_a,MFC_PUTLLC_CMD,AR_EA,AR_LSA); /* old API remains strict */
    ar_a.resident_code[0].image_id=55;
    ar_command(&ar_a,MFC_GETLLAR_CMD,AR_EA,AR_LSA);
    ar_a.resident_code[0].image_id=17;ar_a.pc=0x16000;
    ar_command(&ar_a,MFC_GETLLAR_CMD,AR_EA,AR_LSA);
    ar_a.pc=0x3040;ar_command(&ar_a,MFC_GETLLAR_CMD,AR_EA+128,AR_LSA);
    ar_a.mfc_eal=AR_EA;ar_a.mfc_lsa=AR_LSA;ar_a.mfc_eah=1;
    spu_wrch(&ar_a,MFC_Cmd,spu_make_preferred_u32(MFC_GETLLAR_CMD));
    ar_a.mfc_eah=0; /* a32-bit watched EA must not alias a high-EA request */
    ar_a.mfc_size=4;ar_command(&ar_a,MFC_GET_CMD,AR_EA,AR_LSA+4);
    ar_snapshot();CHECK(ar_snap.count==1&&ar_snap.published==1&&ar_snap.last_sequence==1);
    spu_coh_unregister(&ar_a);
}
/* The extended filter must not turn a policy's unchanged polling into noise. */
static void ar_other_put(int extended)
{
#if defined(PS3_SPU_ATOMIC_RECORD_HAS_CONFIGURE_EX)
    CHECK(PS3_SPU_ATOMIC_RECORD_HAS_CONFIGURE_EX==1u);
    CHECK(ps3_spu_atomic_record_configure_ex(AR_EA,ar_ids,2,2u)==-1);
    errno=ENOSPC;
    CHECK(!ps3_spu_atomic_record_configure_ex(AR_EA,ar_ids,2,
        extended?PS3_SPU_ATOMIC_RECORD_INCLUDE_OTHER_PUT_WORD_CHANGES:0));
    CHECK(errno==ENOSPC);
#else
    CHECK(0); /* capability missing: expected RED before the extension */
    return;
#endif
    ar_init(&ar_a,7,0);ar_init(&ar_b,8,0);ar_a.image_id=77;
    ar_write(guest_memory+AR_EA,0);
    ar_a.resv_ea=AR_EA+128;ar_write(ar_a.ls+AR_LSA+4,0xFFFF);
    ar_command(&ar_a,MFC_PUTLLC_CMD,AR_EA,AR_LSA); /* unrelated snapshot: exclude */
    ar_command(&ar_a,MFC_GETLLAR_CMD,AR_EA,AR_LSA);
    ar_command(&ar_a,MFC_PUTLLC_CMD,AR_EA,AR_LSA); /* unchanged: exclude */
    CHECK(ar_a.atomic_stat==0);
    ar_command(&ar_a,MFC_GETLLAR_CMD,AR_EA,AR_LSA);
    ar_write(ar_a.ls+AR_LSA+4,0xFFFF);
    ar_command(&ar_a,MFC_PUTLLC_CMD,AR_EA,AR_LSA);
    CHECK(ar_a.atomic_stat==0&&ar_read(guest_memory+AR_EA)==0xFFFF);
    ar_command(&ar_a,MFC_GETLLAR_CMD,AR_EA,AR_LSA);
    ar_write(ar_b.ls+AR_LSA+4,55);
    ar_command(&ar_b,MFC_PUTLLUC_CMD,AR_EA,AR_LSA); /* unselected UC excluded */
    CHECK(ar_a.resv_valid==0); /* peer invalidation must not hide a failed attempt */
    ar_write(ar_a.ls+AR_LSA+4,0x1234);
    ar_command(&ar_a,MFC_PUTLLC_CMD,AR_EA,AR_LSA);
    CHECK(ar_a.atomic_stat==1&&ar_read(guest_memory+AR_EA)==55);
    ar_a.resident_code[0].image_id=17;
    ar_command(&ar_a,MFC_GETLLAR_CMD,AR_EA,AR_LSA);
    ar_command(&ar_a,MFC_PUTLLC_CMD,AR_EA,AR_LSA); /* selected unchanged retained */
    ar_snapshot();CHECK(ar_snap.count==(extended?4u:2u));
    if(extended) {
        CHECK(ar_snap.records[0].cmd==MFC_PUTLLC_CMD&&ar_snap.records[0].word_value==0xFFFF);
        CHECK(ar_snap.records[0].atomic_status==0&&ar_snap.records[0].code_image_id==0);
        CHECK(ar_snap.records[0].context_image_id==77&&ar_snap.records[0].gpr9==9);
        CHECK(ar_snap.records[1].word_value==0x1234&&ar_snap.records[1].atomic_status==1);
        CHECK(ar_snap.records[1].code_image_id==0);
    }
    CHECK(ar_snap.records[ar_snap.count-2].cmd==MFC_GETLLAR_CMD);
    CHECK(ar_snap.records[ar_snap.count-1].cmd==MFC_PUTLLC_CMD);
    spu_coh_unregister(&ar_a);spu_coh_unregister(&ar_b);
}
static void ar_bounds(void)
{
    const uint32_t four[]={17,23,29,31},zero[]={0},duplicates[]={17,17};
    errno=ENOSPC;
    CHECK(ps3_spu_atomic_record_configure(AR_EA+1,ar_ids,2)==-1);
    CHECK(ps3_spu_atomic_record_configure(AR_EA,NULL,1)==-1);
    CHECK(ps3_spu_atomic_record_configure(AR_EA,ar_ids,0)==-1);
    CHECK(ps3_spu_atomic_record_configure(AR_EA,ar_ids,5)==-1);
    CHECK(ps3_spu_atomic_record_configure(AR_EA,zero,1)==-1);
    CHECK(ps3_spu_atomic_record_configure(AR_EA,duplicates,2)==-1);
    CHECK(errno==ENOSPC);CHECK(ps3_spu_atomic_record_snapshot(NULL)==-1);CHECK(errno==ENOSPC);
    CHECK(!ps3_spu_atomic_record_configure(0x2007C,four,4));
    CHECK(ps3_spu_atomic_record_configure(AR_EA,ar_ids,2)==-2);
    ar_init(&ar_a,7,17);ar_write(guest_memory+0x2007C,0x89ABCDEF);
    ar_command(&ar_a,MFC_GETLLAR_CMD,0x2007C,SPU_LS_SIZE-128);
    ar_snapshot();CHECK(ar_snap.count==1&&ar_snap.records[0].word_value==0x89ABCDEF);
    spu_coh_unregister(&ar_a);
}
static void ar_wrap(void)
{
    CHECK(!ps3_spu_atomic_record_configure(AR_EA,ar_ids,2));ar_init(&ar_a,7,17);
    for(unsigned i=1;i<=320;i++){ar_a.gpr[9]._u32[0]=i;ar_write(ar_a.ls+AR_LSA+4,i);ar_command(&ar_a,MFC_PUTLLUC_CMD,AR_EA,AR_LSA);}
    ar_snapshot();CHECK(ar_snap.count==256&&ar_snap.published==320&&ar_snap.overwritten==64);
    CHECK(ar_snap.first_sequence==65&&ar_snap.last_sequence==320&&ar_snap.skipped==0);
    for(unsigned i=0;i<ar_snap.count;i++)CHECK(ar_snap.records[i].word_value==i+65&&ar_snap.records[i].gpr9==i+65);
    spu_coh_unregister(&ar_a);
}
static spu_context ar_workers[4];
static _Atomic unsigned ar_done;
static _Atomic unsigned ar_reader_errors;
static void* ar_worker(void* arg)
{
    unsigned id=(unsigned)(uintptr_t)arg;spu_context* c=&ar_workers[id];ar_init(c,id,17);
    for(unsigned i=1;i<=1000;i++) {
        uint32_t value=(id<<16)|i;c->gpr[9]._u32[0]=value;c->gpr[3]._u32[0]=~value;
        ar_write(c->ls+AR_LSA+4,value);c->mfc_eal=AR_EA;c->mfc_eah=0;c->mfc_lsa=AR_LSA;
        spu_wrch(c,MFC_Cmd,spu_make_preferred_u32(MFC_PUTLLUC_CMD));
    }
    spu_coh_unregister(c);atomic_fetch_add(&ar_done,1);return NULL;
}
static void* ar_reader(void* unused)
{
    (void)unused;ps3_spu_atomic_record_snapshot_data local;
    do {
        if(ps3_spu_atomic_record_snapshot(&local)!=0||local.count>256) {
            atomic_fetch_add(&ar_reader_errors,1);break;
        }
        for(unsigned i=0;i<local.count;i++) {
            const ps3_spu_atomic_record_entry* r=&local.records[i];
            if(r->word_value!=r->gpr9||r->gpr3!=~r->gpr9||r->atomic_status!=2||
                    (i&&local.records[i-1].sequence>=r->sequence))
                atomic_fetch_add(&ar_reader_errors,1);
        }
    }while(atomic_load(&ar_done)<4);
    return NULL;
}
static void ar_concurrent(void)
{
    CHECK(!ps3_spu_atomic_record_configure(AR_EA,ar_ids,2));pthread_t threads[4],reader;
    for(unsigned i=0;i<4;i++)CHECK(!pthread_create(&threads[i],NULL,ar_worker,(void*)(uintptr_t)i));
    CHECK(!pthread_create(&reader,NULL,ar_reader,NULL));
    do {
        ar_snapshot();
        for(unsigned i=0;i<ar_snap.count;i++) {
            const ps3_spu_atomic_record_entry* r=&ar_snap.records[i];
            CHECK(r->word_value==r->gpr9&&r->gpr3==~r->gpr9&&r->atomic_status==2);
        }
    } while(atomic_load(&ar_done)<4);
    for(unsigned i=0;i<4;i++)CHECK(!pthread_join(threads[i],NULL));
    CHECK(!pthread_join(reader,NULL));CHECK(atomic_load(&ar_reader_errors)==0);
    ar_snapshot();CHECK(ar_snap.last_sequence==4000&&ar_snap.published+ar_snap.dropped==4000);
}
static void ar_drop(void)
{
    CHECK(!ps3_spu_atomic_record_configure(AR_EA,ar_ids,2));ar_init(&ar_a,7,17);
    /* Deterministic contention without a production test hook. The guest
     * atomic and snapshot must both return before this slot is released. */
    atomic_store(&s_spu_ar_slots[0].busy,1);
    ar_write(ar_a.ls+AR_LSA+4,77);ar_command(&ar_a,MFC_PUTLLUC_CMD,AR_EA,AR_LSA);
    CHECK(ar_read(guest_memory+AR_EA)==77&&ar_a.atomic_stat==2);
    ar_snapshot();CHECK(ar_snap.count==0&&ar_snap.skipped==1&&ar_snap.dropped==1);
    atomic_store(&s_spu_ar_slots[0].busy,0);
    ar_write(ar_a.ls+AR_LSA+4,88);ar_command(&ar_a,MFC_PUTLLUC_CMD,AR_EA,AR_LSA);
    ar_snapshot();CHECK(ar_snap.count==1&&ar_snap.records[0].sequence==2&&ar_snap.records[0].word_value==88);
    CHECK(ar_snap.dropped==1&&ar_snap.published==1&&ar_snap.skipped==1);
    spu_coh_unregister(&ar_a);
}
static void ar_stale(void)
{
    CHECK(!ps3_spu_atomic_record_configure(AR_EA,ar_ids,2));ar_init(&ar_a,7,17);
    /* Model a completed writer paused after reserving its ticket but before
     * publication. Real channel atomics fill and wrap the other tickets. */
    CHECK(atomic_fetch_add(&s_spu_ar_next,1)+1==1);
    for(unsigned i=2;i<=257;i++) {
        ar_write(ar_a.ls+AR_LSA+4,i);ar_command(&ar_a,MFC_PUTLLUC_CMD,AR_EA,AR_LSA);
    }
    ps3_spu_atomic_record_entry older={0};older.word_value=1;
    spu_ar_publish_ticket(&older,1);
    ar_snapshot();CHECK(ar_snap.count==256&&ar_snap.published==256&&ar_snap.dropped==1);
    CHECK(ar_snap.first_sequence==2&&ar_snap.last_sequence==257);
    CHECK(ar_snap.records[255].sequence==257&&ar_snap.records[255].word_value==257);
    spu_coh_unregister(&ar_a);
}
int main(int argc,char** argv)
{
    if(argc!=2)return 2;
    if(!strcmp(argv[1],"off"))ar_basic(0);
    else if(!strcmp(argv[1],"basic"))ar_basic(1);
    else if(!strcmp(argv[1],"filter"))ar_filter();
    else if(!strcmp(argv[1],"bounds"))ar_bounds();
    else if(!strcmp(argv[1],"other-put"))ar_other_put(1);
    else if(!strcmp(argv[1],"ex-zero"))ar_other_put(0);
    else if(!strcmp(argv[1],"wrap"))ar_wrap();
    else if(!strcmp(argv[1],"concurrent"))ar_concurrent();
    else if(!strcmp(argv[1],"drop"))ar_drop();
    else if(!strcmp(argv[1],"stale"))ar_stale();
    else return 2;
    printf("ATOMIC_RECORD %s checks=%d failures=%d\n",argv[1],g_pass,g_fail);
    return g_fail?1:0;
}
