#!/usr/bin/env python3
"""Synthetic crossing stores against the real loader, C inlines and coherence."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

if os.name == 'nt':
    print('SKIP POSIX loader fixture')
    sys.exit(0)

import ppu_lifter
from ppu_disasm import Instruction

root = Path(__file__).resolve().parents[1]
hle = r'''
#include "ppu_memory.h"
void hle_store(unsigned a, unsigned n, const unsigned char* bytes) {
    switch (n) {
    case 2: vm_write16(a, 0x0102); break;
    case 4: vm_write32(a, 0x01020304); break;
    case 8: vm_write64(a, 0x0102030405060708ull); break;
    default: vm_memcpy_to(a, bytes, n);
    }
}
void hle_fill(unsigned a, unsigned n) { vm_memset(a, 0x35, n); }
'''
# Fake both OS receives. No socket creation, binding or I/O.
receive = r'''
#include <sys/socket.h>
#include <assert.h>
#include <string.h>
static int packets;
static ssize_t fake_recv(int fd, void* out, size_t n, int flags) {
    assert(n >= 4);
    memcpy(out, "abcd", 4);
    return 4;
}
static ssize_t fake_recvfrom(int fd, void* out, size_t n, int flags,
                             struct sockaddr* addr, socklen_t* length) {
    assert(n >= 4 && packets < 2);
    memcpy(out, packets++ ? "abcd" : "skip", 4);
    return 4;
}
#define recv fake_recv
#define recvfrom fake_recvfrom
#include "sysNet.c"
int np_psnr_p2p_filter(void* buf, uint32_t* len, uint8_t ip[4], uint16_t* port) {
    return !memcmp(buf, "skip", 4);
}
void fake_packet(uint32_t ea, int datagram) {
    s_sockets[1].in_use = 1;
    s_sockets[1].p2p = 1;
    void* p = (void*)(uintptr_t)ea;
    if (datagram) {
        assert(sys_net_bnet_recvfrom(1,p,4096,0,NULL,NULL)==4);
        assert(packets==2);
    } else assert(sys_net_bnet_recv(1,p,16,0)==4);
}
'''
driver = r'''
#include "ppu_recomp.h"
#include "spu_coherency.h"
#include "spu_coh_ops.h"
#include "spu_coh_version.h"
#if __has_include("spu_coh_put.h")
#include "spu_coh_put.h"
#include "../memory/guest_fread.h"
#endif
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <initializer_list>
alignas(128) static unsigned char memory[0x200000];
extern "C" {
uint8_t* vm_base = memory;
extern uint32_t ppu_vm_size;
extern PPU_THREAD_LOCAL ppu_context* g_active_ctx;
uint32_t ppu_hle_inject_base = 0, g_gcm_consumer_put_wake_ea = 0;
static unsigned wakes;
void spu_ch_wake(spu_context*) { ++wakes; }
int spu_raw_reg_load(uint32_t, uint32_t*) { abort(); }
void spu_raw_reg_store(uint32_t, uint32_t, unsigned) { abort(); }
void cellGcm_ref_on_poll() { abort(); }
void cellGcm_fifo_kick_notify() { abort(); }
void hle_store(unsigned, unsigned, const unsigned char*);
void hle_fill(unsigned, unsigned);
void fake_packet(uint32_t,int);
void ppu_recomp_register();
void* _sys_memcpy(void*,const void*,uint32_t);
void* _sys_memset(void*,int32_t,uint32_t);
int32_t _sys_snprintf(char*,uint32_t,const char*,...);
void ydkj_memmove_0036FA74(ppu_context*);
}
static ppu_context cpu;
static spu_context spu;
static const uint8_t bytes[] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
static void store(unsigned path, unsigned a, unsigned n) {
    if (path) return hle_store(a,n,bytes);
    switch (n) {
    case 2: vm_write16(a,0x0102); break;
    case 4: vm_write32(a,0x01020304); break;
    case 8: vm_write64(a,0x0102030405060708ull); break;
    case 16: vm_raw_st16(a,bytes); break;
    default: abort();
    }
}
static unsigned order[8], seen;
static void notify(void* p) { assert(seen < 8); order[seen++] = (uintptr_t)p; }
static void watch(spu_coh_watch& w, unsigned ea) {
    spu_lockline_lock();
    spu_coh_watch_add(&w, ea, notify, (void*)(uintptr_t)ea);
    spu_lockline_unlock();
}
static void remove_watch(spu_coh_watch& w) {
    spu_lockline_lock(); spu_coh_watch_remove(&w); spu_lockline_unlock();
}
static unsigned failures;
static void check(bool ok, const char* what, unsigned path, unsigned n, unsigned split) {
    if (!ok) {
        if (++failures <= 12) fprintf(stderr,"%s path=%u width=%u split=%u\n",what,path,n,split);
    }
}
static void matrix() {
    auto v = g_spu_coh_ops;
    unsigned b = 0x10000;
    for (unsigned path : {0,1}) for (unsigned n : {2,4,8,16}) {
        unsigned old = failures;
        for (unsigned k=1; k<n; ++k) {
            b += 512;
            const unsigned a = b-k;
            assert(!spu_coh_is_reserved(b-128));
            // Reserve a different word. Value-CAS alone would succeed.
            uint32_t value = ppu_load_reserve32(&cpu,b+64);
            auto count = v ? spu_cohv_count(b) : 0;
            store(path,a,n);
            check(!v || spu_cohv_count(b)==count+SPU_COHV_STEP,"count",path,n,k);
            check(!ppu_store_conditional32(&cpu,b+64,value),"PPU SC",path,n,k);
            assert(!memcmp(memory+a,bytes,n) && !memory[a-1] && !memory[a+n]);

            // Same bytes, SPU reservation only. Park to check lazy LR delivery too.
            wakes = 0; spu.event_status = 0;
            alignas(16) uint8_t snapshot[128], waiter[SPU_COH_WAITER_BYTES];
            if (v) {
                v->getllar(&spu,b,memory+b,snapshot);
                v->wait_begin(&spu,waiter,[](void*){ ++wakes; });
            } else {
                spu_lockline_lock(); spu_coh_reserve(&spu,b);
                spu.resv_ea=b; spu.resv_valid=1; spu_lockline_unlock();
            }
            store(path,a,n);
            if (v) { v->settle(&spu); v->wait_end(waiter); }
            check(!spu.resv_valid && (spu.event_status&SPU_EVENT_LR) && wakes==1,"SPU LR",path,n,k);
            spu_coh_unregister(&spu);
            spu_coh_watch first{}, second{};
            watch(second,b);
            seen=0; store(path,a,n);
            check(seen==1 && order[0]==b,"watch",path,n,k);
            watch(first,b-128);
            seen=0; store(path,a,n);
            check(seen==2 && order[0]==b-128 && order[1]==b,"both",path,n,k);
            remove_watch(first); remove_watch(second);
        }
        printf("path=%u width=%u errors=%u\n",path,n,failures-old);
    }
}
static void bulk() {
    const unsigned b=0x50000;
    spu_coh_watch w[3]{};
    for (unsigned i=0;i<3;i++) watch(w[i],b+128*i);
    seen=0; hle_fill(b+120,152);
    assert(seen==3 && order[0]==b && order[1]==b+128 && order[2]==b+256);
    for(unsigned i=0;i<152;i++) assert(memory[b+120+i]==0x35);
    for(unsigned i=0;i<300;i++) memory[b+i]=(uint8_t)i;
    cpu.gpr[3]=b+7; cpu.gpr[4]=b; cpu.gpr[5]=290;
    seen=0; ydkj_memmove_0036FA74(&cpu);
    assert(seen==3 && order[0]==b && order[1]==b+128 && order[2]==b+256);
    for(unsigned i=0;i<290;i++) assert(memory[b+7+i]==(uint8_t)i);
    for(auto& s:w) remove_watch(s);
}
#if __has_include("spu_coh_put.h")
static void siblings() {
    constexpr unsigned b=0x70000;
    spu_coh_watch w[2]{};
    watch(w[0], b-128); watch(w[1], b);
    // A real stvx rounds down. Exercise partial forms and a byte-reversed
    // word too; an aligned vector must produce one notification.
    memcpy(&cpu.vr[1],bytes,16);
    cpu.gpr[4]=b-2; cpu.gpr[3]=0x04030201;
    seen=0; func_00002000(&cpu);
    assert(seen==1 && order[0]==b-128 && !memcmp(memory+b-16,bytes,16));
    seen=0; func_00003000(&cpu);
    assert(seen==1 && order[0]==b-128 && !memcmp(memory+b-2,bytes,2));
    cpu.gpr[4]=b+14;
    seen=0; func_00004000(&cpu);
    assert(seen==1 && order[0]==b && !memcmp(memory+b,bytes+2,14));
    cpu.gpr[4]=b-2;
    seen=0; func_00005000(&cpu);
    assert(seen==2 && !memcmp(memory+b-2,bytes,4));
    seen=0; func_00006000(&cpu);
    assert(seen==1 && order[0]==b-128);
    for(unsigned i=0;i<128;i++) assert(!memory[b-128+i]);

    memcpy(memory+0x90000,bytes,16);
    seen=0; _sys_memcpy((void*)(uintptr_t)(b-3),(void*)0x90000,16);
    assert(seen==2 && !memcmp(memory+b-3,bytes,16));
    seen=0; _sys_memset((void*)(uintptr_t)(b-2),0xaa,8);
    assert(seen==2 && memory[b-2]==0xaa && memory[b+5]==0xaa);
    memcpy(memory+0x90000,"abcd",5);
    seen=0; assert(_sys_snprintf((char*)(uintptr_t)(b-3),4,(const char*)0x90000)==3);
    assert(seen==2 && !memcmp(memory+b-3,"abc",4));
    seen=0; guest_output32(b-1,0x01020304);
    assert(seen==2 && !memcmp(memory+b-1,bytes,4));
    FILE* f=tmpfile(); assert(f && fwrite(bytes,1,16,f)==16); rewind(f);
    seen=0; assert(guest_fread(b-8,256,f)==16); fclose(f);
    assert(seen==2 && !memcmp(memory+b-8,bytes,16));

    for (int datagram : {0,1}) {
        memory[b+2]=0xff;
        seen=0; fake_packet(b-2,datagram);
        assert(seen==2 && order[0]==b-128 && order[1]==b);
        assert(!memcmp(memory+b-2,"abcd",4) && memory[b+2]==0xff);
    }

    // A proxy or ordinary PUT must not cost the issuing MFC its reservation.
    const auto* v=g_spu_coh_ops;
    alignas(128) uint8_t ls[128];
    if (v) v->getllar(&spu,b,memory+b,ls);
    else {
        spu_lockline_lock(); spu_coh_reserve(&spu,b);
        spu.resv_ea=b; spu.resv_valid=1; spu_lockline_unlock();
    }
    seen=0; spu_coh_put_lines(b-7,memory+b-7,bytes,16,&spu);
    if (v) v->settle(&spu);
    assert(spu.resv_valid && seen==2 && order[0]==b-128 && order[1]==b);
    assert(!memcmp(memory+b-7,bytes,16));
    spu_coh_unregister(&spu);
    remove_watch(w[0]); remove_watch(w[1]);
}
#endif
static void stress() {
    // Race two writers across the same pair in opposite proportions.
    // Watch callbacks run under the line's ownership. Every store must
    // publish once to each line. Concurrent LL/SC on untouched words may
    // succeed only if no complete crossing intervened.
    const unsigned b=0x60000, rounds=25000;
    spu_coh_watch w[2]{};
    std::atomic<unsigned> hits[2]{}, completed{0}, done{0}, ready{0};
    for(unsigned i=0;i<2;i++) {
        spu_lockline_lock();
        spu_coh_watch_add(w+i,b-128+i*128,[](void* p){ ++*static_cast<std::atomic<unsigned>*>(p); },hits+i);
        spu_lockline_unlock();
    }
    auto writer=[&](unsigned k) {
        ++ready; while(ready!=3) std::this_thread::yield();
        for(unsigned i=0;i<rounds;i++) {
            vm_write64(b-k,0x1122334455667788ull+i);
            ++completed;
        }
        ++done;
    };
    std::thread x(writer,1), y(writer,7);
    ++ready;
    unsigned successful=0;
    while(done!=2) {
        auto v=ppu_load_reserve32(&cpu,b+64);
        unsigned before=completed;
        std::this_thread::yield();
        unsigned after=completed;
        bool ok=ppu_store_conditional32(&cpu,b+64,v);
        assert(!ok || after-before<=2); // at most one delayed completion per writer
        successful+=ok;
    }
    x.join(); y.join();
    for(unsigned i=0;i<2;i++) { assert(hits[i]==2*rounds+i*successful); remove_watch(w[i]); }
}
// Race a monotonically increasing second-line word with an SPU writing
// back its entire snapshot. A lost PPU store would move the word backwards.
static void spu_race() {
    constexpr unsigned b=0x80000, rounds=25000;
    const auto* v=g_spu_coh_ops;
    std::atomic<bool> ready{false}, done{false};
    std::thread writer([&] {
        while (!ready) std::this_thread::yield();
        for (unsigned i=1;i<=rounds;++i) vm_write64(b-4,i);
        done=true;
    });
    unsigned last=0;
    do {
        alignas(128) uint8_t ls[128];
        if (v) v->getllar(&spu,b,memory+b,ls);
        else {
            spu_lockline_lock(); spu_coh_reserve(&spu,b);
            memcpy(ls,memory+b,128);
            spu.resv_ea=b; spu.resv_valid=1; spu_lockline_unlock();
        }
        ready=true;
        uint32_t raw; memcpy(&raw,ls,4);
        unsigned value=__builtin_bswap32(raw);
        assert(value>=last && value<=rounds);
        last=value; ++ls[64];
        if (v) (void)v->putllc(&spu,b,memory+b,ls);
        else {
            spu_lockline_lock();
            if (spu.resv_valid) {
                spu.resv_valid=0; memcpy(memory+b,ls,128);
                spu_coh_notify_write(b);
            }
            spu_lockline_unlock();
        }
    } while (!done);
    writer.join(); spu_coh_unregister(&spu);
    assert(vm_read32(b)==rounds);
}
int main(int argc,char**) {
    ppu_vm_size=sizeof memory; g_active_ctx=&cpu;
    assert(!!g_spu_coh_ops==!!atoi(getenv("PS3RECOMP_COH_VERSIONS")));
    if (argc>1) {
        ppu_recomp_register();
        cpu.gpr[4]=0x1fffe;
        func_00001000(&cpu);
        spu_coh_watch w{}; watch(w,0x20000);
        func_00001000(&cpu);
        remove_watch(w);
        return 0;
    }
    matrix();
    if (failures) return 1;
    bulk();
#if __has_include("spu_coh_put.h")
    siblings();
#endif
    stress(); spu_race();
}
'''

with tempfile.TemporaryDirectory(prefix='vm-straddle-') as tmp:
    d = Path(tmp)
    lift = ppu_lifter.PPULifter()
    lift.lift_function([Instruction(0x1000, 0, 'stw', 'r3,0(r4)'),
                        Instruction(0x1004, 0, 'addi', 'r3,r3,1'),
                        Instruction(0x1008, 0, 'blr', '')], 0x1000, 0x100c)
    for i, (op, args) in enumerate([('stvx','v1,0,r4'), ('stvlx','v1,0,r4'),
                                    ('stvrx','v1,0,r4'), ('stwbrx','r3,0,r4'),
                                    ('dcbz','0,r4')],2):
        a = 0x1000*i
        lift.lift_function([Instruction(a,0,op,args),Instruction(a+4,0,'blr','')],a,a+8)
    (d/'ppu_recomp.h').write_text(lift.emit_header())
    (d/'lifted.cpp').write_text(lift.emit_source())
    (d/'driver.cpp').write_text(driver)
    (d/'hle.c').write_text(hle)
    (d/'receive.c').write_text(receive)
    flags = ['-O2', '-ffunction-sections', '-fdata-sections', '-I'+tmp,
             *['-I'+str(root/p) for p in ['runtime/ppu','runtime/platform','runtime/spu','libs/network','include']]]
    objects = []
    for src in [root/'runtime/spu/spu_coherency.c',root/'runtime/platform/win32_compat.c',
                root/'libs/system/sysPrxForUser.c',d/'hle.c',d/'receive.c']:
        obj = d/(src.name+'.o')
        subprocess.run([os.environ.get('CC','cc'),'-std=gnu17',*flags,'-c',src,'-o',obj],check=True)
        objects.append(obj)
    for fast in ('0','1'):
        subprocess.run([os.environ.get('CXX','c++'),'-std=c++17',*flags,
                        '-DPS3RECOMP_VM_FAST_ACCESSORS='+fast,root/'runtime/ppu/ppu_loader.cpp',
                        d/'driver.cpp',d/'lifted.cpp',*objects,'-pthread',
                        '-Wl,-dead_strip' if sys.platform=='darwin' else '-Wl,--gc-sections',
                        '-o',d/'test'],check=True)
        for versions, extra in [('0',{}),('1',{}),('0',{'PS3RECOMP_PPU_STORE_FASTPATH':'1'}),
                                ('1',{'PS3RECOMP_COH_QUIET_LINES':'1'})]:
            env = {k:v for k,v in os.environ.items() if not k.startswith(('PPU_','PS3_','PS3RECOMP_','SPU_'))}
            env.update(PS3RECOMP_COH_VERSIONS=versions,**extra)
            print('fast',fast,'versions',versions,extra,flush=True)
            subprocess.run([d/'test'],env=env,timeout=45,check=True)
            for diag in ('0','1'):
                env['PS3RECOMP_VM_STRADDLE']=diag
                log = subprocess.run([d/'test','count'],env=env,timeout=10,check=True,
                                     capture_output=True,text=True).stderr
                assert ('[straddle]' in log)==(diag=='1'), log
                if diag=='1':
                    assert 'caller=0x00001000' in log and 'crossings=2 second_marked=1' in log, log
print('PASS crossing stores')
