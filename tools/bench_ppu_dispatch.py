#!/usr/bin/env python3
"""Micro-benchmark: per-call cost of PPU indirect-call dispatch and PPU guest stores.

Synthetic; no game content. Builds runtime/ppu/ppu_loader.cpp (as
tools/test_ppu_dma_scalar_read.py does) with a driver that registers a
title-sized function table, then times:

  icall        ps3_indirect_call to a rotating set of registered targets (every
               lifted bctr/bctrl/blrl a title's virtual calls take);
  store64      vm_write64 to an ordinary line and to a line the coherence bitmap
               marks (a line next to an atomic: refcounts, lwmutexes), with the
               per-line version counters on.

usage: bench_ppu_dispatch.py [--million N] [--functions N] [--hot N] [--cxx c++]
Compare two checkouts by running each one's copy of this file against it.
"""
import argparse, os, subprocess, sys, tempfile
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
import ppu_lifter as L
from ppu_disasm import Instruction

DRIVER = r'''
#define PPU_NO_INLINE_LOADS
#include "ppu_recomp.h"
#include "spu_coherency.h"
#include "spu_coh_ops.h"
#include "audio_chronology.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
extern "C" {
void ppu_register_function(uint64_t addr, void (*fn)(ppu_context*));
void spu_coh_versions_install(int on);
void ps3_indirect_call(ppu_context* ctx);
}
static volatile uint64_t s_sink;
static void bench_fn(ppu_context* ctx) { s_sink += ctx->ctr; }
static double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
int main(int argc, char** argv) {
  const uint64_t n = (uint64_t)(atof(argv[1]) * 1e6);
  const uint32_t nfn = (uint32_t)atoi(argv[2]), hot = (uint32_t)atoi(argv[3]);
  /* Spread like a title's .text: one entry every 52..300 bytes from 0x10000. */
  std::vector<uint32_t> addrs; uint32_t a = 0x10000u, x = 12345u;
  for (uint32_t i = 0; i < nfn; i++) { x = x * 1103515245u + 12345u; a += 52u + ((x >> 8) % 62u) * 4u; addrs.push_back(a); ppu_register_function(a, bench_fn); }
  std::vector<uint32_t> targets(hot);
  for (uint32_t i = 0; i < hot; i++) { x = x * 1103515245u + 12345u; targets[i] = addrs[(x >> 4) % nfn]; }
  static ppu_context ctx; std::memset(&ctx, 0, sizeof ctx);
  for (int round = 0; round < 2; round++) {
    double t0 = now();
    for (uint64_t i = 0; i < n; i++) { ctx.ctr = targets[i & (hot - 1)]; ps3_indirect_call(&ctx); }
    double t1 = now();
    if (round) std::printf("icall    %7.2f ns/call (%u functions, %u hot targets)\n", (t1 - t0) * 1e9 / (double)n, nfn, hot);
  }
  spu_coh_versions_install(1);
  const uint32_t plain = 0x00080000u, marked = 0x00080400u;
  spu_coh_reserve(nullptr, marked);
  for (int which = 0; which < 2; which++) {
    const uint32_t base = which ? marked : plain;
    for (int round = 0; round < 2; round++) {
      double t0 = now();
      for (uint64_t i = 0; i < n; i++) vm_write64(base + ((uint32_t)i & 15u) * 8u, i);
      double t1 = now();
      if (round) std::printf("store64  %7.2f ns/call (%s line)\n", (t1 - t0) * 1e9 / (double)n, which ? "marked" : "ordinary");
    }
  }
  return 0;
}
'''

STUBS = r'''
#include "ppu_recomp.h"
#include "spu_coherency.h"
#include "audio_chronology.h"
#include <cstdlib>
extern "C" {
uint32_t ppu_hle_inject_base=0x03000000;uint32_t g_gcm_consumer_put_wake_ea;
int spu_raw_reg_load(uint32_t,uint32_t*){std::abort();}
void spu_raw_reg_store(uint32_t,uint32_t,unsigned){std::abort();}
void cellGcm_ref_on_poll(){std::abort();}void cellGcm_fifo_kick_notify(){std::abort();}
/* The rest of the runtime, stubbed. The chronology stub is the off path's
 * contract (no span); fork #215 made the real off path one load. */
static uint8_t s_guest[1u << 21];
uint8_t* vm_base = s_guest;
void spu_ch_wake(spu_context*) {}
uint32_t ps3_hle_count(void) { return 0; }
void audio_chronology_call_begin(audio_chronology_call_token* t, const void*, uint32_t, uint32_t) { t->serial = 0; }
void audio_chronology_call_end(audio_chronology_call_token*, unsigned) {}
}
'''


def build(driver: str, out: Path, cc='cc', cxx='c++') -> Path:
    """Build runtime/ppu/ppu_loader.cpp (fast accessors on) and the SPU coherence units with
    `driver` (C++ source) and the runtime stubs above into out/'bench'."""
    root = Path(__file__).resolve().parents[1]; spu = root/'runtime/spu'
    common = ['spu_drain','spu_lockstep','spu_workload','spurs_policy','spurs_job','spu_tsp_weak',
              'spu_vm_pagemap','spurs_policy_blob_weak','spu_interp','spu_coherency']
    p = out; l = L.PPULifter(); l.lift_function([Instruction(0x1000,0,'blr','')],0x1000,0x1004)
    (p/'ppu_recomp.h').write_text(l.emit_header()); (p/'lifted.cpp').write_text(l.emit_source())
    (p/'driver.cpp').write_text(driver); (p/'stubs.cpp').write_text(STUBS)
    flags = ['-O2','-DNDEBUG','-fno-common','-pthread','-w','-ffunction-sections','-fdata-sections','-DPS3RECOMP_VM_FAST_ACCESSORS=1']
    inc = ['-I'+str(root/'include'),'-I'+str(spu),'-I'+str(root/'runtime/ppu'),'-I'+str(root/'runtime/platform'),'-I'+str(root/'runtime/diagnostics'),'-I'+str(p)]
    objects = []
    for i, unit in enumerate([spu/(u+'.c') for u in common] + [root/'runtime/platform/win32_compat.c']):
        obj = p/f'{i}.o'
        r = subprocess.run([cc,'-std=gnu17',*flags,*inc,'-c',str(unit),'-o',str(obj)],capture_output=True,text=True)
        if r.returncode: raise RuntimeError(r.stdout + r.stderr)
        objects.append(str(obj))
    exe = p/'bench'
    r = subprocess.run([cxx,'-std=gnu++17',*flags,*inc,str(root/'runtime/ppu/ppu_loader.cpp'),str(p/'driver.cpp'),str(p/'stubs.cpp'),str(p/'lifted.cpp'),*objects,
                        '-Wl,-dead_strip' if sys.platform=='darwin' else '-Wl,--gc-sections','-lm','-o',str(exe)],capture_output=True,text=True)
    if r.returncode: raise RuntimeError(r.stdout + r.stderr)
    return exe


def clean_env():
    return {k:v for k,v in os.environ.items() if not k.startswith(('PPU_','SPU_','SPURS_','PS3RECOMP_','PS3_','BCTRL','FLOW_'))}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--million', type=float, default=20.0)
    ap.add_argument('--functions', type=int, default=110000)
    ap.add_argument('--hot', type=int, default=4096, help='hot targets (a power of two)')
    ap.add_argument('--cxx', default=os.environ.get('CXX', 'c++'))
    ap.add_argument('--cc', default=os.environ.get('CC', 'cc'))
    ap.add_argument('--keep', type=Path, help='also copy the benchmark executable here (for a profiler)')
    a = ap.parse_args()
    with tempfile.TemporaryDirectory(prefix='ppu-dispatch-bench-') as td:
        try: exe = build(DRIVER, Path(td), a.cc, a.cxx)
        except RuntimeError as e: sys.exit(str(e))
        if a.keep: import shutil; shutil.copy2(exe, a.keep)
        r = subprocess.run([str(exe), str(a.million), str(a.functions), str(a.hot)], env=clean_env(), capture_output=True, text=True)
        sys.stdout.write(r.stdout)
        if r.returncode: sys.exit(r.stderr)

if __name__ == '__main__':
    main()
