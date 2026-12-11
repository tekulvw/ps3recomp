#!/usr/bin/env python3
"""Lifted raw PPU stores end an SPU's reservation on the line they write, as on Cell.

The byte-reversed (stwbrx/sthbrx/stdbrx), vector (stvx/stvxl), vector-element
(stvebx/stvehx/stvewx), unaligned-vector (stvlx/stvrx) and dcbz forms used to
store straight into guest memory. On a line an SPU had reserved with GETLLAR,
that store neither ended the reservation nor moved the line's version count, so
the SPU's PUTLLC could still commit over it -- the PPU's write silently lost.

Builds the real lifted instructions, ppu_loader.cpp's guest stores and
spu_coherency.c, emulates GETLLAR/PUTLLC with the runtime's own entry points (as
tools/test_ppu_store_live_spu.py does), and checks under both coherence schemes
(lock-line lock and PS3RECOMP_COH_VERSIONS=1):
  - each raw form, writing the very bytes already there (so only the reservation
    can tell), fails the holder's PUTLLC and raises SPU_EVENT_LR;
  - with new bytes, the data lands exactly where the instruction puts it;
  - a raw store whose span only ends on a reserved line (an unaligned stdbrx
    across a line boundary) still ends that reservation and writes both lines;
  - a raw store to an unmarked line keeps the inline path (the header's gate
    answers 0) and leaves a reservation on the neighbouring line intact.
Synthetic; no game files.
"""
import os
if os.name == 'nt':
    print('SKIP: POSIX fixture: compiles ppu_loader.cpp with cc/c++, whose Windows path needs MSVC __try/__except')
    raise SystemExit(0)
import subprocess, sys, tempfile
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
import ppu_lifter as L
from ppu_disasm import Instruction
root = Path(__file__).resolve().parents[1]

# One lifted function per raw store form: address -> (mnemonic, operands).
# Every form takes its EA from r4 (rA = 0), a scalar source from r5 and a
# vector source from v2.
FORMS = [
    (0x1000, 'stvx',   'v2,0,r4'),
    (0x1100, 'stvxl',  'v2,0,r4'),
    (0x1200, 'stwbrx', 'r5,0,r4'),
    (0x1300, 'sthbrx', 'r5,0,r4'),
    (0x1400, 'stdbrx', 'r5,0,r4'),
    (0x1500, 'stvebx', 'v2,0,r4'),
    (0x1600, 'stvehx', 'v2,0,r4'),
    (0x1700, 'stvewx', 'v2,0,r4'),
    (0x1800, 'stvlx',  'v2,0,r4'),
    (0x1900, 'stvrx',  'v2,0,r4'),
    (0x1A00, 'dcbz',   '0,r4'),
]

driver = r'''
#include "ppu_recomp.h"
#include "spu_coherency.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
extern "C" { uint8_t* vm_base=nullptr; extern PPU_THREAD_LOCAL ppu_context* g_active_ctx; extern uint32_t ppu_vm_size; uint32_t ppu_hle_inject_base=0; }
extern "C" void spu_ch_wake(spu_context*) {}
extern "C" int spu_raw_reg_load(uint32_t,uint32_t*) {std::abort();}
extern "C" void spu_raw_reg_store(uint32_t,uint32_t,unsigned) {std::abort();}
extern "C" void cellGcm_ref_on_poll(void) {std::abort();}
extern "C" { uint32_t g_gcm_consumer_put_wake_ea=0; void cellGcm_fifo_kick_notify(void) {std::abort();} }
extern "C" void ppu_resv_register(ppu_context*);
FORM_DECLS
static unsigned char arena[0x40000];
static bool versions(){return g_spu_coh_ops!=nullptr;}
/* Emulated SPU atomics through the runtime's entry points, as spu_channels.c
 * drives them (tools/test_ppu_store_live_spu.py). */
static void getllar(spu_context* c,uint32_t ea,uint8_t* ls){
  if(versions()){g_spu_coh_ops->getllar(c,ea,vm_base+ea,ls);return;}
  const int fast=spu_coh_reserve_fast(c,ea);
  if(!fast){spu_lockline_lock();spu_coh_reserve(c,ea);}
  spu_coh_live_track(c,ea);
  memcpy(ls,vm_base+ea,128);memcpy(c->resv_line,ls,128);
  if(!fast){c->resv_ea=ea;c->resv_valid=1;spu_lockline_unlock();}
}
static bool putllc(spu_context* c,uint32_t ea,const uint8_t* ls){
  if(versions())return g_spu_coh_ops->putllc(c,ea,vm_base+ea,ls)!=0;
  if(!__atomic_load_n(&c->resv_valid,__ATOMIC_ACQUIRE)||c->resv_ea!=ea||memcmp(vm_base+ea,c->resv_line,128)){
    __atomic_store_n(&c->resv_valid,0,__ATOMIC_RELAXED);spu_coh_live_untrack(c);return false;}
  spu_lockline_lock();bool ok=false;
  if(c->resv_valid&&c->resv_ea==ea&&!memcmp(vm_base+ea,c->resv_line,128)){
    memcpy(vm_base+ea,ls,128);c->resv_valid=0;spu_coh_notify_write(ea);ok=true;}
  else c->resv_valid=0;
  spu_coh_live_untrack(c);
  spu_lockline_unlock();return ok;
}
/* What the guest sees when it next looks at its events. */
static bool lost(spu_context* c){
  if(versions())g_spu_coh_ops->settle(c);
  return (__atomic_load_n(&c->event_status,__ATOMIC_ACQUIRE)&SPU_EVENT_LR)!=0;
}
static spu_context g_spu,g_spu2;
static ppu_context g_c;
static void run(void (*f)(ppu_context*),uint32_t ea,uint64_t r5,const uint8_t* v2){
  g_c.gpr[4]=ea;g_c.gpr[5]=r5;memcpy(&g_c.vr[2],v2,16);f(&g_c);
}
struct form{const char* name;void (*f)(ppu_context*);uint32_t off;uint32_t lo,hi;};
static const form forms[]={FORM_TABLE};

int main(){
  vm_base=arena;ppu_vm_size=sizeof(arena);g_active_ctx=&g_c;ppu_resv_register(&g_c);
  uint8_t ls[128],zero[16]={0},pat[16];for(int i=0;i<16;i++)pat[i]=(uint8_t)(0xA0+i);
  unsigned n=0;
  for(const form& x:forms){
    // The same bytes written back: only the reservation can notice.
    const uint32_t A=0x10000+0x400*n++;
    memset(vm_base+A,0,0x100);
    getllar(&g_spu,A,ls);__atomic_store_n(&g_spu.event_status,0,__ATOMIC_RELAXED);
    assert(vm_raw_st_marked(A+x.off,1)&&"a reserved line is marked");
    run(x.f,A+x.off,0,zero);
    if(memcmp(vm_base+A,ls,128)){fprintf(stderr,"%s: the line changed\n",x.name);return 1;}
    const bool lr=lost(&g_spu);
    ls[0]^=1;const bool committed=putllc(&g_spu,A,ls);
    printf("%-7s same bytes: LR=%d PUTLLC=%s\n",x.name,lr,committed?"committed":"failed");
    if(committed||!lr){fprintf(stderr,"FAIL %s: a raw store into a reserved line must end the reservation\n",x.name);return 1;}
    // New bytes land exactly where the instruction puts them, the rest of the line untouched.
    memset(vm_base+A,0x5A,128);
    getllar(&g_spu,A,ls);
    uint64_t r5=0;memcpy(&r5,pat,8);
    run(x.f,A+x.off,r5,pat);
    for(uint32_t i=0;i<128;i++){
      const bool in=i>=x.lo&&i<x.hi;const uint8_t got=vm_base[A+i];
      if(in?got==0x5A:got!=0x5A){fprintf(stderr,"FAIL %s: byte 0x%02X is 0x%02X\n",x.name,i,got);return 1;}
    }
    ls[0]^=1;if(putllc(&g_spu,A,ls)){fprintf(stderr,"FAIL %s: PUTLLC committed over new bytes\n",x.name);return 1;}
  }
  // A raw store whose span only ends on a reserved line: stdbrx across the boundary.
  { const uint32_t B=0x20000,R=B+0x80;memset(vm_base+B,0,0x100);
    getllar(&g_spu,R,ls);__atomic_store_n(&g_spu.event_status,0,__ATOMIC_RELAXED);
    assert(!vm_raw_st_marked(B+0x70,8)&&vm_raw_st_marked(B+0x7C,8));
    uint64_t r5=0;memcpy(&r5,pat,8);
    run(func_00001400,B+0x7C,r5,zero);
    assert(!memcmp(vm_base+B+0x7C,pat,8)&&"both lines written");
    ls[0]^=1;const bool committed=putllc(&g_spu,R,ls);
    printf("stdbrx  across a line boundary: LR=%d PUTLLC=%s\n",lost(&g_spu),committed?"committed":"failed");
    if(committed){fprintf(stderr,"FAIL: the second line's reservation survived\n");return 1;} }
  // Unmarked lines keep the inline path and leave the neighbour's reservation alone.
  { const uint32_t C=0x30000;memset(vm_base+C,0,0x200);
    getllar(&g_spu2,C,ls);__atomic_store_n(&g_spu2.event_status,0,__ATOMIC_RELAXED);
    for(const form& x:forms){
      assert(!vm_raw_st_marked(C+0x100+x.off,16)&&"an unmarked line takes the inline store");
      run(x.f,C+0x100+x.off,0x1122334455667788ull,pat);
    }
    run(func_00001000,C+0x80,0,pat);
    assert(!memcmp(vm_base+C+0x80,pat,16));
    ls[0]^=1;const bool committed=putllc(&g_spu2,C,ls);
    printf("unmarked neighbours: LR=%d PUTLLC=%s\n",lost(&g_spu2),committed?"committed":"failed");
    if(!committed){fprintf(stderr,"FAIL: a store to another line ended the reservation\n");return 1;} }
  spu_coh_unregister(&g_spu);spu_coh_unregister(&g_spu2);
  printf("PASS raw stores %s\n",versions()?"(version counters)":"(lock-line lock)");
  return 0;
}
'''

# Where each form writes inside its line, for an EA of line + off: [lo, hi).
SPANS = {
    'stvx': (0x20, 0x20, 0x30), 'stvxl': (0x20, 0x20, 0x30),
    'stwbrx': (0x20, 0x20, 0x24), 'sthbrx': (0x20, 0x20, 0x22), 'stdbrx': (0x20, 0x20, 0x28),
    'stvebx': (0x23, 0x23, 0x24), 'stvehx': (0x22, 0x22, 0x24), 'stvewx': (0x24, 0x24, 0x28),
    'stvlx': (0x24, 0x24, 0x30),   # sh=4: vS[0..12) at EA
    'stvrx': (0x2C, 0x20, 0x2C),   # sh=12: vS[4..16) at the quadword's start
    'dcbz': (0x10, 0x00, 0x80),    # the whole line
}

with tempfile.TemporaryDirectory(prefix='ppu-raw-store-coh-') as tmp:
    p = Path(tmp); l = L.PPULifter()
    for a, m, ops in FORMS:
        l.lift_function([Instruction(a, 0, m, ops), Instruction(a + 4, 0, 'blr', '')], a, a + 8)
    header, source = l.emit_header(), l.emit_source()
    assert 'vm_raw_st_marked' in header and 'vm_write_raw' in header
    decls = '\n'.join(f'void func_{a:08X}(ppu_context*);' for a, _, _ in FORMS)
    table = ','.join(f'{{"{m}",func_{a:08X},0x{SPANS[m][0]:X}u,0x{SPANS[m][1]:X}u,0x{SPANS[m][2]:X}u}}' for a, m, _ in FORMS)
    (p/'ppu_recomp.h').write_text(header); (p/'lifted.cpp').write_text(source)
    (p/'driver.cpp').write_text(driver.replace('FORM_DECLS', decls).replace('FORM_TABLE', table))
    common = ['-O2', '-g', '-ffunction-sections', '-fdata-sections']
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', *common, '-I'+str(root/'include'), '-c', str(root/'runtime/spu/spu_coherency.c'), '-o', str(p/'coh.o')], check=True)
    subprocess.run([os.environ.get('CC', 'cc'), *common, '-c', str(root/'runtime/platform/win32_compat.c'), '-o', str(p/'compat.o')], check=True)
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-UNDEBUG', *common, '-I'+str(root/'runtime/ppu'), '-I'+str(p), '-I'+str(root/'include'), '-I'+str(root/'runtime/spu'), '-I'+str(root/'runtime/platform'), str(root/'runtime/ppu/ppu_loader.cpp'), str(p/'driver.cpp'), str(p/'lifted.cpp'), str(p/'coh.o'), str(p/'compat.o'), '-pthread', ('-Wl,-dead_strip' if sys.platform == 'darwin' else '-Wl,--gc-sections'), '-o', str(p/'test')], check=True)
    for scheme in ('0', '1'):
        env = dict(os.environ, PS3RECOMP_COH_VERSIONS=scheme)
        r = subprocess.run([str(p/'test')], timeout=300, env=env, capture_output=True, text=True)
        sys.stdout.write(r.stdout); sys.stderr.write(r.stderr)
        assert r.returncode == 0, f'PS3RECOMP_COH_VERSIONS={scheme} failed'
    print('PASS lifted raw PPU stores end SPU reservations under both coherence schemes')
