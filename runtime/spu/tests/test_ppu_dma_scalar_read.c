/* Actual MFC implementation with a controlled publication pause. No assets. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
static void* fixture_copy(void*,const void*,size_t);
void fixture_after_store(void*,size_t);
#define memcpy fixture_copy
#define main unused_atomic_publication_main
/* The real PPU loader owns ppu_vm_size. Keep the reused standalone MFC
 * fixture's zero/unbounded size independent, not a second link definition. */
#define ppu_vm_size unused_fixture_ppu_vm_size
/* This reused fixture's PPU-side stubs must not replace the real loader. */
#define ppu_resv_break_store unused_ppu_resv_break_store
#define ps3_ww_report_inline unused_ps3_ww_report_inline
#define g_ww_lo unused_g_ww_lo
#define g_ww_hi unused_g_ww_hi
#define g_resv_store_active unused_g_resv_store_active
#define g_barrier_sync_watch unused_g_barrier_sync_watch
#include "test_spu_dma_atomic_publication.c"
#undef g_barrier_sync_watch
#undef main
#undef ppu_vm_size
#undef memcpy

enum { LINE=0x20000, COUNT=20, HELD=32, LSA=0x2000 };
static pthread_mutex_t pause_lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pause_cv=PTHREAD_COND_INITIALIZER;
static int armed,partial,released;
static uint16_t raw_be16(const uint8_t* p){return (uint16_t)((uint16_t)p[0]<<8|p[1]);}
void fixture_after_store(void* d,size_t n)
{
    if(!armed || (uint8_t*)d<guest+LINE || (uint8_t*)d+n>guest+LINE+128)return;
    if(raw_be16(guest+LINE+COUNT)!=1 || raw_be16(guest+LINE+HELD)!=0xFFFF)return;
    assert(!pthread_mutex_lock(&pause_lock));partial=1;pthread_cond_broadcast(&pause_cv);
    while(!released)assert(!pthread_cond_wait(&pause_cv,&pause_lock));
    armed=0;assert(!pthread_mutex_unlock(&pause_lock));
}
static void* fixture_copy(void* d,const void* s,size_t n)
{
    uint8_t* dst=d;const uint8_t* src=s;
    for(size_t i=0;i<n;i++){dst[i]=src[i];fixture_after_store(dst+i,1);}
    return d;
}
void fixture_prepare(void)
{
    spu_context_init(&ctx,0);ctx.image_id=77;
    memset(guest+LINE,0,128);memset(guest+LINE+HELD,0xFF,32);
    ctx.mfc_lsa=LSA;ctx.mfc_eal=LINE;
    assert(spu_mfc_atomic(&ctx,MFC_GETLLAR_CMD));assert(ctx.atomic_stat==4);
    ctx.ls[LSA+COUNT]=0;ctx.ls[LSA+COUNT+1]=1;
    ctx.ls[LSA+HELD]=ctx.ls[LSA+HELD+1]=0;
    armed=1;
}
void fixture_put(void){assert(spu_mfc_atomic(&ctx,MFC_PUTLLC_CMD));assert(ctx.atomic_stat==0);}
void fixture_wait_partial(void)
{
    struct timespec until;assert(!clock_gettime(CLOCK_REALTIME,&until));until.tv_sec+=5;
    assert(!pthread_mutex_lock(&pause_lock));
    while(!partial)assert(!pthread_cond_timedwait(&pause_cv,&pause_lock,&until));
    assert(!pthread_mutex_unlock(&pause_lock));
}
void fixture_release(void)
{assert(!pthread_mutex_lock(&pause_lock));released=1;pthread_cond_broadcast(&pause_cv);assert(!pthread_mutex_unlock(&pause_lock));}
uint32_t fixture_line(void){return LINE;}
uint32_t fixture_event_status(void){return ctx.event_status;}
uint32_t fixture_resv_valid(void){return ctx.resv_valid;}
void fixture_get_again(void){assert(spu_mfc_atomic(&ctx,MFC_GETLLAR_CMD));assert(ctx.atomic_stat==4);}
