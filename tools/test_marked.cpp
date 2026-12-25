// Synthetic versioned memory only. See test_marked.py for build and mutation.
#define PPU_NO_INLINE_LOADS
#define PPU_NO_INLINE_STORES
#include "ppu_recomp.h"
#include "spu_coherency.h"
#include "spu_coh_ops.h"
#include "spu_coh_version.h"
#include "spu_coh_quiet.h"
#include "spu_ppu_read.h"
#include <atomic>
#include <chrono>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
alignas(128) static unsigned char memory[0x200000];
static unsigned kicks;
extern "C" {
const func_entry function_table[] = {{}};
const uint64_t function_table_count = 0;
uint8_t* vm_base = memory;
extern uint32_t ppu_vm_size;
uint32_t ppu_hle_inject_base = 0, g_gcm_consumer_put_wake_ea = 0;
void spu_ch_wake(spu_context*) { abort(); }
int spu_raw_reg_load(uint32_t, uint32_t*) { abort(); }
void spu_raw_reg_store(uint32_t, uint32_t, unsigned) { abort(); }
void cellGcm_ref_on_poll() { abort(); }
void cellGcm_fifo_kick_notify() { ++kicks; }
}
constexpr unsigned A = 0x20000;
static spu_context spu;
static std::atomic<unsigned> wakes;
static void signal_waiter(void*) { ++wakes; }
static int stress() {
    auto v = g_spu_coh_ops;
    alignas(128) unsigned char ls[128];
    spu_cohv_waiter w{};
    std::atomic<unsigned> ready{0}, done{0};
    constexpr unsigned rounds = 50000;
    // The writer cannot race unregister. Any missed wake is a real loss.
    std::thread writer([&] {
        for (unsigned i=1; i<=rounds; ++i) {
            while (ready.load()!=i) std::this_thread::yield();
            switch (i%4) {
            case 0: vm_write64(A+8,i); break;
            case 1: vm_write32(A+8,i); break;
            case 2: vm_write16(A+8,i); break;
            default: vm_write8(A+8,i);
            }
            done=i;
        }
    });
    unsigned lost=0;
    for (unsigned i=1; i<=rounds; ++i) {
        v->getllar(&spu,A,memory+A,ls);
        uint64_t raw;
        auto count=v->load_reserve(A,memory+A,8,&raw);
        v->wait_begin(&spu,&w,signal_waiter);
        ready=i;
        while (done.load()!=i) std::this_thread::yield();
        if (wakes.load()!=i) ++lost;
        v->wait_end(&w);
        assert(spu_cohv_count(A)==count+SPU_COHV_STEP);
        assert(!v->store_conditional(A,memory+A,8,count,raw,raw));
        assert(!v->putllc(&spu,A,memory+A,ls) && (spu.event_status & 0x400));
        spu.event_status=0;
    }
    writer.join();
    if (lost) { fprintf(stderr,"lost wakes=%u\n",lost); return 7; }
    v->section_begin(A,128);
    auto before=spu_cohv_count(A);
    vm_write64(A,123);
    assert(vm_read64(A)==123 && spu_cohv_count(A)==before);
    v->section_end();
    assert(spu_cohv_count(A)==before+4);
    g_gcm_consumer_put_wake_ea=A;
    vm_write32(A,321);
    assert(kicks==1 && vm_read32(A)==321);
    g_gcm_consumer_put_wake_ea=0;
    spu_coh_reserve(nullptr,A+128);
    before=spu_cohv_count(A+128);
    vm_write64(A+124,1234);
    assert(vm_read64(A+124)==1234 && spu_cohv_count(A+128)==before+4);
    constexpr uint64_t pat=0x5555555555555555ull;
    vm_write64(A,pat);
    done=0; ready=0;
    std::thread peer([&] {
        while (!ready.load()) std::this_thread::yield();
        for (unsigned i=0; i<500000; ++i) vm_write64(A,i&1?pat:~pat);
        done=1;
    });
    ready=1;
    do {
        auto x=vm_read64(A);
        assert(x==pat || x==~pat);
    } while (!done.load());
    peer.join();
    return 0;
}

// Nested cost controls. Single-threaded ONLY. Stage 1 resets with a
// release store. Stage 2 substitutes the actual release RMW. No waiters.
template<bool write,int stage>
__attribute__((noinline)) uint64_t part(unsigned a,uint64_t x) {
    asm volatile("" : "+r"(x) :: "memory");
    if (stage>=1) spu_cohv_lock(a);
    if (stage>=3) {
        auto p=(uint64_t*)(memory+a);
        if (write) __atomic_store_n(p,x,__ATOMIC_RELAXED);
        else x=__atomic_load_n(p,__ATOMIC_RELAXED);
    }
    if (stage==1) __atomic_store_n(spu_cohv_word(a),0,__ATOMIC_RELEASE);
    if (stage>=2) {
        if (!write) spu_cohv_unlock_unchanged(a);
        else if (stage==4) spu_cohv_unlock_written(a);
        else __atomic_fetch_add(spu_cohv_word(a),3u,__ATOMIC_RELEASE);
    }
    return x;
}
template<class F> static void bench(const char* name,F fn) {
    using clock=std::chrono::steady_clock;
    constexpr unsigned N=4096*128;
    for (unsigned i=0;i<65536;i++) fn(A+8*(i&4095),i);
    auto start=clock::now();
    for (unsigned i=0;i<N;i++) fn(A+8*(i&4095),i);
    printf("%s %.4f\n",name,std::chrono::duration<double,std::nano>(clock::now()-start).count()/N);
}
int main(int argc,char**) {
    ppu_vm_size=sizeof memory;
    assert(g_spu_coh_ops);
    if (argc==1) return stress();
    for (unsigned i=A;i<A+32768;i+=128) spu_coh_reserve(nullptr,i);
#define RUN(label,expr) bench(label,[](unsigned a,uint64_t i){expr;})
    RUN("store64",vm_write64(a,i));
    RUN("load64",(void)vm_read64(a));
    RUN("store32",vm_write32(a,i));
    RUN("plain64",vm_write64(a+A,i));
    RUN("writer",g_spu_coh_ops->write(a,memory+a,&i,8,nullptr));
    RUN("reader",ps3_spu_ppu_read_copy(a,memory+a,&i,8));
    RUN("loop",asm volatile(""::"r"(a),"r"(i):"memory"));
    RUN("call",(part<true,0>(a,i)));
    RUN("lock",(part<true,1>(a,i)));
    RUN("release",(part<true,2>(a,i)));
    RUN("copy",(part<true,3>(a,i)));
    RUN("wake",(part<true,4>(a,i)));
    RUN("unchanged",(part<false,2>(a,i)));
    RUN("readcopy",(part<false,3>(a,i)));
}
