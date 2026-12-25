#!/usr/bin/env python3
"""Main-thread attribution, quiet holder classification and bounded output."""
import os, subprocess, tempfile
from pathlib import Path
import sys
if os.name=='nt':
    print('SKIP POSIX only')
    sys.exit(0)
import ppu_lifter

root=Path(__file__).resolve().parents[1]
driver=r'''
#define PPU_NO_INLINE_LOADS
#define PPU_NO_INLINE_STORES
#include "ppu_recomp.h"
#include "spu_coherency.h"
#include "spu_coh_ops.h"
#include "spu_coh_quiet.h"
#include "spu_marked.h"
#include "spu_ppu_read.h"
#include <cassert>
#include <thread>
#include <cstdlib>
alignas(128) static uint8_t ram[0x40000];
extern "C" {
uint8_t* vm_base=ram;
const func_entry function_table[]={{}};
const uint64_t function_table_count=0;
extern uint32_t ppu_vm_size;
uint32_t ppu_hle_inject_base=0,g_gcm_consumer_put_wake_ea=0;
void spu_ch_wake(spu_context*) { abort(); }
int spu_raw_reg_load(uint32_t,uint32_t*) { abort(); }
void spu_raw_reg_store(uint32_t,uint32_t,unsigned) { abort(); }
void cellGcm_ref_on_poll() { abort(); }
void cellGcm_fifo_kick_notify() { abort(); }
#include "gcm_flip_receipt_state.h"
void ppu_register_function(uint64_t,void(*)(ppu_context*));
uint32_t ppu_prof_resolve_host(void*);
}
static void flip() {
    static GcmFlipReceiptState state=GCM_FLIP_RECEIPT_STATE_INIT;
    gcm_flip_receipt_publish(&state,0,1);
}
static spu_context spu;
constexpr unsigned a=0x10000;
static void wake(void*) {}
__attribute__((noinline)) static void guest(ppu_context*) {
    vm_write32(a,42);
    assert(vm_read32(a)==42);
}
int main(int argc,char**) {
    ppu_vm_size=sizeof ram;
    ppu_register_function(0x1234,guest);
    marked_main_begin(ppu_prof_resolve_host);
    auto v=g_spu_coh_ops;
    uint64_t raw;
    v->load_reserve(a,ram+a,4,&raw);
    spu.image_id=3; spu.module_img_a00=7; spu.resident_task=11;
    alignas(128) uint8_t ls[128]={};
    v->getllar(&spu,a+128,ram+a+128,ls);
    spu_coh_watch w{};
    spu_coh_watch_add(&w,a+256,wake,nullptr);
    v->putlluc(&spu,a+384,ram+a+384,ls);
    spu_coh_reserve(nullptr,a+512);
    guest(nullptr); // window excluded
    flip();
    assert(!v->putllc(&spu,a+128,ram+a+128,ls)); // no payload access
    marked_spu_use(a+511,2);
    flip();
    std::thread worker([] { guest(nullptr); });
    worker.join();
    guest(nullptr);
    if (argc>1) {
        for (unsigned i=1; i<260; ++i) {
            spu_coh_reserve(nullptr,i<<20);
            marked_hit(i<<20,8,1,nullptr);
        }
    }
    vm_write64(a+252,1); // GET and watch
    ps3_spu_ppu_read_copy(a+384,ram+a+384,ls,16);
    vm_read32(a+512);
    assert(spu_coh_quiet_force_demote(a+512));
    vm_write64(a+512,2);
    flip();
    vm_write32(a,43); // end excluded
    marked_finish();
}
'''
with tempfile.TemporaryDirectory() as tmp:
    d=Path(tmp)
    (d/'ppu_recomp.h').write_text(ppu_lifter.PPULifter().emit_header())
    (d/'driver.cpp').write_text(driver)
    flags=['-O2','-DPS3RECOMP_MARKED_STATS=1','-ffunction-sections','-fdata-sections','-I'+tmp,
           *['-I'+str(root/p) for p in ['runtime/ppu','runtime/spu','runtime/platform','include','libs/video']]]
    objects=[]
    for src in ['runtime/spu/spu_coherency.c','runtime/platform/win32_compat.c']:
        obj=d/(Path(src).name+'.o')
        subprocess.run(['clang','-std=gnu17',*flags,'-c',root/src,'-o',obj],check=True)
        objects.append(obj)
    for fast in '01':
        subprocess.run(['clang++','-std=c++17',*flags,'-DPS3RECOMP_VM_FAST_ACCESSORS='+fast,
            d/'driver.cpp',root/'runtime/ppu/ppu_loader.cpp',*objects,'-pthread',
            '-Wl,-dead_strip' if sys.platform=='darwin' else '-Wl,--gc-sections','-o',d/'test'],check=True)
        env={k:v for k,v in os.environ.items() if not k.startswith(('SPU_','PPU_','PS3RECOMP_','PS3_'))}
        env.update(PS3RECOMP_COH_VERSIONS='1',PS3RECOMP_COH_QUIET_LINES='1',
                   PS3RECOMP_MARKED_FROM='2',PS3RECOMP_MARKED_TO='3')
        result=subprocess.run([d/'test'],env=env,capture_output=True,text=True,timeout=10)
        log=result.stderr
        print(log)
        assert result.returncode==0
        lines=[s for s in log.splitlines() if s.startswith('[marked]')]
        assert len(lines)<=200 and sum('from=' in s for s in lines)==1
        assert 'L=3 S=4 coldL=1 coldS=3 never=1/2 previous=2/1' in lines[0]
        assert 'gate=lastPPU L=1 S=1' in log and 'gate=plain L=0 S=1' in log
        assert 'first=GETLLAR L=0 S=1 coldL=0 coldS=1 hot=00010080 img/module/task=3/7/11' in log
        assert 'guestL/S=00001234/00001234' in log
        assert all('first='+s in log for s in ('PUTLLUC','watch','lwarx/ldarx','other'))
        more=subprocess.run([d/'test','many'],env=env,capture_output=True,text=True,timeout=10,check=True)
        bounded=[s for s in more.stderr.splitlines() if s.startswith('[marked]')]
        assert 180<len(bounded)<=200 and 'S=263 ' in bounded[0]
print('PASS marked statistics')
