/* Deterministic actual-MFC GETLLAR regression. Manufactured bytes, no assets.
 * Only memcpy scheduling and fast-reservation observation are intercepted. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>
static void* fixture_copy(void*,const void*,size_t);
#undef memcpy
#define memcpy fixture_copy
#define spu_coh_reserve_fast fixture_reserve_fast
#define spu_lockline_lock fixture_lockline_lock
#define main unused_atomic_publication_main
#include "test_spu_dma_atomic_publication.c"
#undef main
#undef spu_coh_reserve_fast
#undef spu_lockline_lock
#undef memcpy
extern int spu_coh_reserve_fast(spu_context*,uint32_t);
extern void spu_lockline_lock(void);

enum { LINE=0x20000, COUNT=20, HELD=32, LSA=0x2000 };
static spu_context reader;
static pthread_mutex_t gate=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed=PTHREAD_COND_INITIALIZER;
static int armed,partial,released,reader_done,reader_lock_attempted;
static _Thread_local int reader_thread;
static int fast_result=-1;
static unsigned fast_calls;
static uint8_t before[128],after[128];

void fixture_lockline_lock(void)
{
    if(reader_thread){
        assert(!pthread_mutex_lock(&gate));reader_lock_attempted=1;
        pthread_cond_broadcast(&changed);assert(!pthread_mutex_unlock(&gate));
    }
    spu_lockline_lock();
}

int fixture_reserve_fast(spu_context* c,uint32_t ea)
{
    int result=spu_coh_reserve_fast(c,ea);
    if(c==&reader){fast_result=result;++fast_calls;}
    return result;
}
static uint16_t be16_at(const uint8_t* p){return (uint16_t)((uint16_t)p[0]<<8|p[1]);}
static struct timespec deadline(void)
{
    struct timespec t;assert(!clock_gettime(CLOCK_REALTIME,&t));t.tv_sec+=5;return t;
}
static void* fixture_copy(void* d,const void* s,size_t n)
{
    uint8_t* dst=d;const uint8_t* src=s;
    for(size_t i=0;i<n;i++){
        dst[i]=src[i];
        uintptr_t at=(uintptr_t)(dst+i),lo=(uintptr_t)(guest+LINE);
        if(at>=lo&&at<lo+128&&armed&&be16_at(guest+LINE+COUNT)==1&&
                be16_at(guest+LINE+HELD)==0xFFFF){
            assert(!pthread_mutex_lock(&gate));partial=1;pthread_cond_broadcast(&changed);
            struct timespec t=deadline();
            while(!released)assert(!pthread_cond_timedwait(&changed,&gate,&t));
            armed=0;assert(!pthread_mutex_unlock(&gate));
        }
    }
    return d;
}
static void* writer_main(void* unused)
{
    (void)unused;assert(spu_mfc_atomic(&ctx,MFC_PUTLLC_CMD));
    assert(ctx.atomic_stat==0);return NULL;
}
static void* reader_main(void* unused)
{
    (void)unused;
    reader_thread=1;
    assert(spu_mfc_atomic(&reader,MFC_GETLLAR_CMD));assert(reader.atomic_stat==4);
    assert(!pthread_mutex_lock(&gate));reader_done=1;pthread_cond_broadcast(&changed);
    assert(!pthread_mutex_unlock(&gate));return NULL;
}
int main(int argc,char** argv)
{
    const int cold=argc==2&&!strcmp(argv[1],"cold");
    assert(argc==1||cold);
    spu_context_init(&ctx,0);ctx.image_id=77;
    spu_context_init(&reader,0);reader.image_id=78;
    memset(guest+LINE,0,128);memset(guest+LINE+HELD,0xFF,32);
    memcpy(before,guest+LINE,128);memcpy(after,before,128);
    after[COUNT+1]=1;after[HELD]=after[HELD+1]=0;
    ctx.mfc_lsa=reader.mfc_lsa=LSA;ctx.mfc_eal=reader.mfc_eal=LINE;
    if(!cold){
        assert(spu_mfc_atomic(&reader,MFC_GETLLAR_CMD));
        assert(reader.atomic_stat==4&&reader.coh_listed);
        assert(!memcmp(reader.ls+LSA,before,128));
    }
    assert(spu_mfc_atomic(&ctx,MFC_GETLLAR_CMD));assert(ctx.atomic_stat==4);
    memcpy(ctx.ls+LSA,after,128);fast_calls=0;fast_result=-1;armed=1;
    pthread_t writer,read_thread;assert(!pthread_create(&writer,NULL,writer_main,NULL));
    assert(!pthread_mutex_lock(&gate));struct timespec until=deadline();
    while(!partial)assert(!pthread_cond_timedwait(&changed,&gate,&until));
    /* Writer is inside its actual PUTLLC lock/copy, with a new count and old
     * held field. No concurrent guest-memory write occurs while paused. */
    assert(!pthread_mutex_unlock(&gate));assert(!pthread_create(&read_thread,NULL,reader_main,NULL));
    assert(!pthread_mutex_lock(&gate));until=deadline();
    /* Deterministic admission: either GET completed during the partial copy,
     * or it reached the actual writer lock. No scheduling sleep decides it. */
    while(!reader_done&&!reader_lock_attempted)
        assert(!pthread_cond_timedwait(&changed,&gate,&until));
    const int completed_inside_put=reader_done;
    released=1;pthread_cond_broadcast(&changed);assert(!pthread_mutex_unlock(&gate));
    assert(!pthread_join(writer,NULL));assert(!pthread_join(read_thread,NULL));
    assert(!memcmp(guest+LINE,after,128));
    assert(fast_calls==1&&fast_result==!cold);
    const int old_line=!memcmp(reader.ls+LSA,before,128);
    const int new_line=!memcmp(reader.ls+LSA,after,128);
    printf("mode=%s fast=%d completed_inside_put=%d get_count=%u get_held=%u old_line=%d new_line=%d put_status=%u reader_reservation_valid=%u\n",
        cold?"cold":"warm",fast_result,completed_inside_put,
        be16_at(reader.ls+LSA+COUNT),be16_at(reader.ls+LSA+HELD),old_line,new_line,
        ctx.atomic_stat,reader.resv_valid);
    if(!old_line&&!new_line){
        fputs("FAIL: actual fast GETLLAR returned a mixed128-byte publication\n",stderr);return 1;
    }
    assert(new_line&&!completed_inside_put);
    /* Locking only the copy after the old fast rearm is insufficient: the
     * paused writer could consume that reservation before GET acquires it. */
    assert(reader.resv_valid&&reader.resv_ea==LINE);
    assert(!memcmp(reader.resv_line,after,128));
    return 0;
}
