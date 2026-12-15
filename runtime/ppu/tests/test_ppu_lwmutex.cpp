// Exercise the real context-aware handlers without game code or a GPU.
#include "../ppu_sysprx.cpp"
#include <atomic>
#include <thread>
#include <cassert>
#include <chrono>

extern "C" { uint8_t* vm_base = nullptr; }
// Lock profiling is optional; it does not participate in synchronization.
extern "C" { volatile long long g_gcm_ref_pub_count = 0; }
extern "C" unsigned long long ppu_thread_cpu_us(unsigned) { return 0; }
extern "C" unsigned ppu_thread_prof_pc(unsigned) { return 0; }
static std::atomic<uint32_t> words[4096];
extern "C" uint32_t vm_read32(uint64_t a) { return words[a/4].load(); }
extern "C" uint64_t vm_read64(uint64_t a) { return (uint64_t(vm_read32(a))<<32)|vm_read32(a+4); }
extern "C" void vm_write32(uint64_t a,uint32_t v) { words[a/4].store(v); }
extern "C" void vm_write64(uint64_t a,uint64_t v) { vm_write32(a,v>>32); vm_write32(a+4,v); }

static ppu_context context(uint32_t tid, uint32_t mutex=0x100) {
    ppu_context c={}; c.thread_id=tid; c.gpr[3]=mutex; return c;
}
static void lock(uint32_t tid, uint32_t m=0x100) { auto t=context(tid,m); sys_lwmutex_lock(&t); assert(t.gpr[3]==0); }
static void unlock(uint32_t tid, uint32_t m=0x100) { auto t=context(tid,m); sys_lwmutex_unlock(&t); assert(t.gpr[3]==0); }

// LWMUTEX_FAST=1 (tools/test_ppu_lwmutex.py runs this binary with it off and on).
static void fast_path_cases() {
    const bool fast=lwm_fast(), stats=getenv("LWMUTEX_STATS")!=nullptr;
    // Uncontended lock/unlock never reaches the semaphore: no blocks, no wakes.
    auto c=context(1,0x300); sys_lwmutex_create(&c);
    for(int i=0;i<1000;i++) { lock(1,0x300); unlock(1,0x300); }
    if(fast && stats) {
        assert(g_lwm_stat[LWMS_FAST].load()>=1000);
        assert(g_lwm_stat[LWMS_BLOCKED].load()==0 && g_lwm_stat[LWMS_WAKE].load()==0);
    }
    // Unlock of a free mutex changes nothing: exclusion still holds after it.
    unlock(1,0x300); unlock(2,0x300);
    lock(1,0x300);
    auto t=context(2,0x300); sys_lwmutex_trylock(&t); assert(uint32_t(t.gpr[3])==0x8001000B);
    // Recursion by the stamped owner counts; the lock stays held until the last unlock.
    lock(1,0x300); assert(vm_read32(0x30c)==2);
    unlock(1,0x300); t=context(2,0x300); sys_lwmutex_trylock(&t); assert(t.gpr[3]!=0);
    unlock(1,0x300); assert(vm_read32(0x300)==0 && vm_read32(0x30c)==0);
    t=context(2,0x300); sys_lwmutex_trylock(&t); assert(t.gpr[3]==0); unlock(2,0x300);
    // Another thread may release a lock it did not take, and a blocked locker then gets it.
    lock(1,0x300);
    std::atomic<bool> got{false};
    std::thread waiter([&]{ lock(3,0x300); got=true; unlock(3,0x300); });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    assert(!got);
    std::thread([&]{ unlock(2,0x300); }).join();
    waiter.join(); assert(got);
    // Recreating a held mutex at the same address leaves it free.
    lock(1,0x300); c=context(1,0x300); sys_lwmutex_create(&c);
    t=context(2,0x300); sys_lwmutex_trylock(&t); assert(t.gpr[3]==0); unlock(2,0x300);
    // A timed-out waiter leaves the mutex usable: the holder's unlock may post
    // a stale count, which must never let two threads in.
    lock(1,0x300);
    t=context(2,0x300); t.gpr[4]=5000; sys_lwmutex_lock(&t); assert(uint32_t(t.gpr[3])==0x8001000B);
    unlock(1,0x300);
    // Mixed lock, trylock and timed lock from four threads.
    std::atomic<int> inside{0}, failures{0}, acquired{0};
    auto mixed=[&](uint32_t tid) {
        for(int i=0;i<20000;i++) {
            auto x=context(tid,0x300);
            const int kind=i%3;
            if(kind==1) sys_lwmutex_trylock(&x);
            else { if(kind==2) x.gpr[4]=2000; sys_lwmutex_lock(&x); }
            if(x.gpr[3]!=0) { assert(kind!=0); continue; }
            acquired++;
            if(inside.fetch_add(1)!=0) failures++;
            if((i&63)==0) std::this_thread::yield();
            inside--;
            unlock(tid,0x300);
        }
    };
    std::thread m1(mixed,11), m2(mixed,12), m3(mixed,13), m4(mixed,14);
    m1.join(); m2.join(); m3.join(); m4.join();
    assert(failures==0 && acquired>=4*20000/3);
    t=context(2,0x300); sys_lwmutex_trylock(&t); assert(t.gpr[3]==0); unlock(2,0x300);
    printf("lwmutex cases passed (LWMUTEX_FAST %s, spin %u)\n", fast?"on":"off", lwm_spin_limit());
}

// `test bench`: ns per uncontended lock+unlock pair, and per contended handoff.
static void bench() {
    auto c=context(1,0x400); sys_lwmutex_create(&c);
    const int n=2000000;
    auto t0=std::chrono::steady_clock::now();
    for(int i=0;i<n;i++) { auto a=context(1,0x400); sys_lwmutex_lock(&a); a=context(1,0x400); sys_lwmutex_unlock(&a); }
    auto t1=std::chrono::steady_clock::now();
    std::atomic<bool> stop{false}; std::atomic<long> rounds{0};
    auto pound=[&](uint32_t tid){ while(!stop) { lock(tid,0x400); rounds++; unlock(tid,0x400); } };
    std::thread p1(pound,2), p2(pound,3);
    std::this_thread::sleep_for(std::chrono::milliseconds(500)); stop=true; p1.join(); p2.join();
    printf("lwmutex (LWMUTEX_FAST %s): uncontended lock+unlock %.1f ns; two threads contending: %.0f ns per acquire\n",
           lwm_fast()?"on":"off", std::chrono::duration<double,std::nano>(t1-t0).count()/n, 500e6/(double)rounds.load());
}

int main(int argc, char** argv) {
    if(argc>1 && !strcmp(argv[1],"bench")) { bench(); return 0; }
    fast_path_cases();
    auto c=context(1); sys_lwmutex_create(&c);
    c=context(1); sys_lwmutex_lock(&c); assert(c.gpr[3]==0);
    auto other=context(2); sys_lwmutex_trylock(&other);
    assert(other.gpr[3]!=0); // Must not acquire somebody else's lock.
    assert(vm_read32(0x100)==1);
    other=context(2); other.gpr[4]=10000;
    sys_lwmutex_lock(&other); assert(uint32_t(other.gpr[3])==0x8001000B);
    assert(vm_read32(0x100)==1);
    c=context(1); sys_lwmutex_lock(&c); assert(vm_read32(0x10c)==2);
    c=context(1); sys_lwmutex_unlock(&c); assert(vm_read32(0x10c)==1);
    c=context(1); sys_lwmutex_unlock(&c);

    std::atomic<int> inside{0}, failures{0};
    auto worker=[&](int tid) {
        for(int i=0;i<1000;i++) {
            auto t=context(tid); sys_lwmutex_lock(&t);
            if(inside.fetch_add(1)!=0) failures++;
            std::this_thread::yield();
            inside--;
            t=context(tid); sys_lwmutex_unlock(&t);
        }
    };
    std::thread a(worker,1), b(worker,2); a.join(); b.join();
    assert(failures==0);

    // Existing polling lwcond fallback must release the lock for another thread.
    vm_write32(0x208, 0xA5A5A5A5); // The next guest object begins after 8 bytes.
    c=context(1,0x200); c.gpr[4]=0x100; sys_lwcond_create(&c);
    assert(vm_read32(0x200)==0x100); // PS3 pointers are 32-bit even on the PPU.
    assert(vm_read32(0x204)!=0);
    assert(vm_read32(0x208)==0xA5A5A5A5);
    c=context(1); sys_lwmutex_lock(&c);
    std::atomic<bool> ready{false}, got{false};
    std::thread signaler([&] {
        ready=true;
        auto t=context(2); t.gpr[4]=200000; sys_lwmutex_lock(&t);
        if(t.gpr[3]==0) { got=true; t=context(2); sys_lwmutex_unlock(&t); }
    });
    while(!ready) std::this_thread::yield();
    for(int i=0;i<100 && !got;i++) {
        c=context(1,0x200); sys_lwcond_wait(&c);
    }
    bool released=got.load();
    c=context(1); sys_lwmutex_unlock(&c); signaler.join();
    assert(released);
    printf("PASS: PPU lightweight mutex exclusion, timeout, recursion, contention and polling wait (LWMUTEX_FAST %s)\n", lwm_fast()?"on":"off");
}
