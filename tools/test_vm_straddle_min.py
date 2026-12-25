#!/usr/bin/env python3
"""Cross-line PPU stores against the real loader and coherence backends."""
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
# No exported 16-byte writer on this pin. Exercise the same macro directly
# in a test-only translation unit without touching the generated header.
loader = r"""
#include "ppu_loader.cpp"
extern "C" void store16(uint32_t a, const uint8_t* bytes) {
    VM_WRITE_COH(a, bytes, 16);
}
"""
driver = r'''
#include "ppu_recomp.h"
#include "spu_coherency.h"
#include "spu_coh_ops.h"
#include "spu_coh_version.h"
#include <atomic>
#include <chrono>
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
void ppu_recomp_register();
void store16(uint32_t, const uint8_t*);
}
static ppu_context cpu;
static spu_context spu;
static const uint8_t bytes[] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
static void store(unsigned a, unsigned n) {
    switch (n) {
    case 2: vm_write16(a,0x0102); break;
    case 4: vm_write32(a,0x01020304); break;
    case 8: vm_write64(a,0x0102030405060708ull); break;
    case 16: store16(a,bytes); break;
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
static void check(bool ok, const char* what, unsigned n, unsigned split) {
    if (!ok) {
        if (++failures <= 12) fprintf(stderr,"%s width=%u split=%u\n",what,n,split);
    }
}
static void matrix() {
    auto v = g_spu_coh_ops;
    unsigned b = 0x10000;
    for (unsigned n : {2,4,8,16}) {
        unsigned old = failures;
        for (unsigned k=1; k<n; ++k) {
            b += 512;
            const unsigned a = b-k;
            assert(!spu_coh_is_reserved(b-128));
            // Reserve a different word. Value-CAS alone would succeed.
            uint32_t value = ppu_load_reserve32(&cpu,b+64);
            auto count = v ? spu_cohv_count(b) : 0;
            store(a,n);
            check(!v || spu_cohv_count(b)==count+SPU_COHV_STEP,"count",n,k);
            check(!ppu_store_conditional32(&cpu,b+64,value),"PPU SC",n,k);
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
            store(a,n);
            if (v) { v->settle(&spu); v->wait_end(waiter); }
            check(!spu.resv_valid && (spu.event_status&SPU_EVENT_LR) && wakes==1,"SPU LR",n,k);
            spu_coh_unregister(&spu);
            spu_coh_watch first{}, second{};
            watch(second,b);
            seen=0; store(a,n);
            check(seen==1 && order[0]==b,"watch",n,k);
            watch(first,b-128);
            seen=0; store(a,n);
            check(seen==2 && order[0]==b-128 && order[1]==b,"both",n,k);
            remove_watch(first); remove_watch(second);
        }
        printf("width=%u errors=%u\n",n,failures-old);
    }
}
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
        cpu.gpr[4]=0x1fffc;
        func_00001000(&cpu);  // aligned, ends exactly at the boundary
        cpu.gpr[4]=0x1fffe;
        func_00001000(&cpu);  // neither
        spu_coh_watch head{},tail{};
        watch(tail,0x20000);
        seen=0; func_00001000(&cpu);  // tail only
        assert(seen==1 && order[0]==0x20000);
        watch(head,0x1ff80);
        seen=0; func_00001000(&cpu);  // both
        assert(seen==2 && order[0]==0x1ff80 && order[1]==0x20000);
        remove_watch(head); remove_watch(tail);
        cpu.gpr[4]=0x2fffe;
        watch(head,0x2ff80);
        seen=0; func_00001000(&cpu);  // head only
        assert(seen==1 && order[0]==0x2ff80);
        remove_watch(head);
        if (argc>2) std::this_thread::sleep_for(std::chrono::seconds(62));
        return 0;
    }
    matrix();
    if (failures) return 1;
    stress(); spu_race();
}
'''

with tempfile.TemporaryDirectory(prefix='vm-straddle-') as tmp:
    d = Path(tmp)
    lift = ppu_lifter.PPULifter()
    lift.lift_function([Instruction(0x1000, 0, 'stw', 'r3,0(r4)'),
                        Instruction(0x1004, 0, 'addi', 'r3,r3,1'),
                        Instruction(0x1008, 0, 'blr', '')], 0x1000, 0x100c)
    (d/'ppu_recomp.h').write_text(lift.emit_header())
    (d/'lifted.cpp').write_text(lift.emit_source())
    (d/'driver.cpp').write_text(driver)
    (d/'loader.cpp').write_text(loader)
    flags = ['-O2', '-ffunction-sections', '-fdata-sections', '-I'+tmp,
             *['-I'+str(root/p) for p in ['runtime/ppu','runtime/platform','runtime/spu','include']]]
    objects = []
    for src in [root/'runtime/spu/spu_coherency.c',root/'runtime/platform/win32_compat.c']:
        obj = d/(src.name+'.o')
        subprocess.run([os.environ.get('CC','cc'),'-std=gnu17',*flags,'-c',src,'-o',obj],check=True)
        objects.append(obj)
    failed = []
    for fast in ('0','1'):
        subprocess.run([os.environ.get('CXX','c++'),'-std=c++17',*flags,
                        '-DPS3RECOMP_VM_FAST_ACCESSORS='+fast,d/'loader.cpp',
                        d/'driver.cpp',d/'lifted.cpp',*objects,'-pthread',
                        '-Wl,-dead_strip' if sys.platform=='darwin' else '-Wl,--gc-sections',
                        '-o',d/'test'],check=True)
        for versions, extra in [('0',{}),('1',{}),('0',{'PS3RECOMP_PPU_STORE_FASTPATH':'1'}),
                                ('1',{'PS3RECOMP_COH_QUIET_LINES':'1'})]:
            env = {k:v for k,v in os.environ.items() if not k.startswith(('PPU_','PS3_','PS3RECOMP_','SPU_'))}
            env.update(PS3RECOMP_COH_VERSIONS=versions,**extra)
            print('fast',fast,'versions',versions,extra,flush=True)
            if subprocess.run([d/'test'],env=env,timeout=45).returncode:
                failed.append((fast,versions,extra))
                continue
            for diag in ('0','1'):
                env['PS3RECOMP_VM_STRADDLE']=diag
                minute = '--minute' in sys.argv and fast=='1' and versions=='0' and not extra and diag=='1'
                args = [d/'test','count'] + (['wait'] if minute else [])
                log = subprocess.run(args,env=env,timeout=80 if minute else 10,check=True,
                                     capture_output=True,text=True).stderr
                lines = [l for l in log.splitlines() if l.startswith('[straddle]')]
                if diag=='0':
                    assert not lines, log
                    continue
                assert len(lines)==1+minute and 'exit' in lines[-1], log
                if minute:
                    assert 'minute' in lines[0], log
                    print(*lines,sep='\n')
                for line in lines:
                    assert 'crossings=4 tail_only=1' in line and '0x00001000=4/1' in line, log
    assert not failed, failed
print('PASS loader crossing stores')
