#!/usr/bin/env python3
"""Deterministic actual MFC PUTLLC / actual out-of-line PPU scalar loads."""
import argparse,os,subprocess,sys,tempfile
from pathlib import Path
if os.name=='nt':
    print('SKIP: POSIX fixture');raise SystemExit(0)
sys.path.insert(0,str(Path(__file__).resolve().parent))
import ppu_lifter as L
from ppu_disasm import Instruction
args=argparse.ArgumentParser();args.add_argument('--ubsan',action='store_true');args.add_argument('--width',type=int,choices=(1,2,4,8,16));args=args.parse_args()
root=Path(__file__).resolve().parents[1];spu=root/'runtime/spu'
driver=r'''
#define PPU_NO_INLINE_LOADS
#include "ppu_recomp.h"
#include "spu_coherency.h"
#include "spu_coh_section.h"
#include "spu_ppu_read.h"
#include "spu_coh_version.h"
#include <cerrno>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
extern "C" {
void fixture_prepare();void fixture_put();void fixture_wait_partial();void fixture_release();
uint32_t fixture_line();uint32_t fixture_event_status();uint32_t fixture_resv_valid();void fixture_get_again();
uint32_t ppu_hle_inject_base=0x03000000;uint32_t g_gcm_consumer_put_wake_ea;
int spu_raw_reg_load(uint32_t,uint32_t*){std::abort();}
void spu_raw_reg_store(uint32_t,uint32_t,unsigned){std::abort();}
void cellGcm_ref_on_poll(){std::abort();}void cellGcm_fifo_kick_notify(){std::abort();}
}
static unsigned wakes;
static void wake(void*){++wakes;}
static uint16_t half(uint32_t ea,unsigned width){
 if(width==16){unsigned char raw[16];const uint32_t aligned=ea&~15u;
  assert(ps3_spu_ppu_read_copy(aligned,vm_base+aligned,raw,16)==0);
  return uint16_t(raw[ea&15u])<<8|raw[(ea&15u)+1];}
 switch(width){case 1:return uint16_t(vm_read8(ea))<<8|vm_read8(ea+1);
 case 2:return vm_read16(ea);case 4:return uint16_t(vm_read32(ea)>>16);
 default:return uint16_t(vm_read64(ea&~7u)>>(48u-8u*(ea&7u)));}}
int main(int argc,char**argv){
 assert(argc==2);unsigned width=unsigned(std::strtoul(argv[1],nullptr,10));
 fixture_prepare();const uint32_t base=fixture_line();
 assert(PS3_SPU_PPU_READ_VERSION==1u);
 assert(ps3_spu_ppu_read_marked(base+20,2));
 assert(ps3_spu_ppu_read_marked(base,16));
 assert(ps3_spu_ppu_read_marked(base-3,8)); /* only last line is marked */
 assert(ps3_spu_ppu_read_marked(base+125,8)); /* only first line is marked */
 assert(!ps3_spu_ppu_read_marked(base+128,8));
 assert(!ps3_spu_ppu_read_marked(base,0)&&!ps3_spu_ppu_read_marked(base,17));
 assert(!ps3_spu_ppu_read_marked(0xFFFFFFFEu,4));
 unsigned char copy[8]={};errno=EDOM;
 assert(ps3_spu_ppu_read_copy(base,nullptr,copy,2)==-1);
 assert(ps3_spu_ppu_read_copy(base,copy,nullptr,2)==-1);
 assert(ps3_spu_ppu_read_copy(base,copy,copy,0)==-1);
 assert(ps3_spu_ppu_read_copy(0xFFFFFFFEu,copy,copy,4)==-1&&errno==EDOM);
 /* Unaligned values spanning a boundary match bytes, without claiming a
  * multi-line atomic snapshot. The unmarked adjacent line stays unmarked. */
 for(unsigned i=0;i<2;i++){
  const uint32_t a=i?base+125:base-3;
  uint64_t ref=0;for(unsigned j=0;j<8;j++)ref=(ref<<8)|vm_base[a+j];
  assert(vm_read64(a)==ref);
 }
 assert(!ps3_spu_ppu_read_marked(base+128,8));
 assert(half(base+20,width)==0&&half(base+32,width)==0xFFFF);
 std::thread writer(fixture_put);fixture_wait_partial();
 std::mutex mutex;std::condition_variable cv;bool started=false,done=false;uint16_t n=0,h=0;
 std::thread reader([&]{{std::lock_guard<std::mutex> l(mutex);started=true;cv.notify_all();}
     n=half(base+20,width);h=half(base+32,width);
     {std::lock_guard<std::mutex> l(mutex);done=true;cv.notify_all();}});
 {std::unique_lock<std::mutex> l(mutex);assert(cv.wait_for(l,std::chrono::seconds(5),[&]{return started;}));
  cv.wait_for(l,std::chrono::milliseconds(200),[&]{return done;});}
 fixture_release();writer.join();reader.join();
 if(n==1&&h==0xFFFF){std::fprintf(stderr,"FAIL: actual scalar loads saw new count and old held slot inside PUTLLC\n");return 1;}
 assert(n==1&&h==0);assert(half(base+20,width)==1&&half(base+32,width)==0);
 fixture_get_again();const auto event=fixture_event_status(),valid=fixture_resv_valid();
 spu_coh_watch watch={};spu_lockline_lock();spu_coh_watch_add(&watch,base,wake,nullptr);spu_lockline_unlock();
 uint64_t before_epoch=0;
 if(!g_spu_coh_ops){spu_lockline_lock();before_epoch=spu_coh_line_epoch(base);spu_lockline_unlock();}
 /* Reads inside existing host ownership must not reacquire a nonrecursive lock. */
 spu_coh_write_begin(base,128);assert(vm_read16(base+20)==1);spu_coh_write_end();
 for(unsigned i=0;i<50;i++){(void)vm_read8(base+20);(void)vm_read16(base+20);(void)vm_read32(base+20);(void)vm_read64(base+16);}
 assert(fixture_event_status()==event&&fixture_resv_valid()==valid&&valid&&wakes==0);
 if(!g_spu_coh_ops){spu_lockline_lock();assert(spu_coh_line_epoch(base)==before_epoch);spu_lockline_unlock();}
 spu_lockline_lock();spu_coh_watch_remove(&watch);spu_lockline_unlock();
 errno=EDOM;(void)vm_read64(base+16);assert(errno==EDOM);
 /* A read of a line a writer holds waits for it, and still keeps errno. */
 {const bool versions=g_spu_coh_ops!=nullptr;
  if(versions)spu_cohv_lock(base);else spu_lockline_lock();
  std::atomic<bool> got{false};unsigned char held[4]={};int seen_errno=0;
  std::thread r([&]{errno=EDOM;assert(ps3_spu_ppu_read_copy(base+20,vm_base+base+20,held,4)==0);seen_errno=errno;got=true;});
  std::this_thread::sleep_for(std::chrono::milliseconds(50));assert(!got);
  if(versions)spu_cohv_unlock_unchanged(base);else spu_lockline_unlock();
  r.join();assert(got&&seen_errno==EDOM&&!std::memcmp(held,vm_base+base+20,4));
  if(versions){assert(spu_cohv_try_lock(base));assert(!spu_cohv_try_lock(base));spu_cohv_unlock_unchanged(base);}}
 std::printf("PASS scalar width=%u: actual PUTLLC publication, read-only reservation state, owned section\n",width);
}
'''
common=['spu_drain','spu_lockstep','spu_workload','spurs_policy','spurs_job','spu_tsp_weak',
        'spu_vm_pagemap','spurs_policy_blob_weak','spu_interp']
env={k:v for k,v in os.environ.items() if not k.startswith(('PPU_','SPU_','SPURS_','PS3RECOMP_','PS3_','YDKJ_','LBP_','GH3_'))}
with tempfile.TemporaryDirectory(prefix='ppu-dma-read-') as td:
 p=Path(td);l=L.PPULifter();l.lift_function([Instruction(0x1000,0,'blr','')],0x1000,0x1004)
 (p/'ppu_recomp.h').write_text(l.emit_header());(p/'lifted.cpp').write_text(l.emit_source());(p/'driver.cpp').write_text(driver)
 flags=['-O1','-fno-common','-UNDEBUG','-ffunction-sections','-fdata-sections','-pthread']
 if args.ubsan:flags+=['-fsanitize=undefined','-fno-sanitize-recover=all']
 inc=['-I'+str(root/'include'),'-I'+str(spu),'-I'+str(root/'runtime/ppu'),'-I'+str(root/'runtime/platform'),'-I'+str(p)]
 units=[spu/'tests/test_ppu_dma_scalar_read.c',*[spu/(u+'.c') for u in common],root/'runtime/platform/win32_compat.c']
 objects=[]
 for i,unit in enumerate(units+[spu/'spu_coherency.c']):
  obj=p/f'{i}.o';extra=['-include',str(spu/'tests/ppu_dma_store_intercept.h')] if unit.name=='spu_coherency.c' else []
  build=subprocess.run(['cc','-std=gnu17',*flags,*inc,*extra,'-c',str(unit),'-o',str(obj)],capture_output=True,text=True)
  assert build.returncode==0,build.stdout+build.stderr
  objects.append(str(obj))
 failures=[]
 for fast in (False,True):
  exe=p/('fast'if fast else'slow');defs=['-DPS3RECOMP_VM_FAST_ACCESSORS=1']if fast else[]
  build=subprocess.run(['c++','-std=c++17',*flags,*inc,*defs,str(root/'runtime/ppu/ppu_loader.cpp'),str(p/'driver.cpp'),str(p/'lifted.cpp'),*objects,
    '-Wl,-dead_strip'if sys.platform=='darwin'else'-Wl,--gc-sections','-lm','-o',str(exe)],capture_output=True,text=True)
  assert build.returncode==0,build.stdout+build.stderr
  # PS3RECOMP_PPU_READ_SNAPSHOT=1 applies to version counters only.
  for version,snapshot in ((False,False),(True,False),(True,True)):
   for width in ([args.width]if args.width else(1,2,4,8,16)):
    run=subprocess.run([str(exe),str(width)],env=dict(env,PS3RECOMP_COH_VERSIONS=str(int(version)),PS3RECOMP_PPU_READ_SNAPSHOT=str(int(snapshot))),capture_output=True,text=True,timeout=15)
    print(f'fast={fast} versions={version} snapshot={snapshot}: '+run.stdout,end='',flush=True)
    if run.returncode:failures.append((fast,version,snapshot,width,run.stderr))
 assert not failures,failures
