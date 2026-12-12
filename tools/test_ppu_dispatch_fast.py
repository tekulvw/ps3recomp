#!/usr/bin/env python3
"""The indirect-call fast path runs a target exactly as the full dispatcher does.

ps3_indirect_call and ps3_indirect_call_to take a fast path when no dispatch
diagnostic is armed. This builds runtime/ppu/ppu_loader.cpp with a synthetic
driver and runs every case twice: plain (the fast path) and with a diagnostic
armed that changes nothing the cases check (PS3_BREADCRUMB, which forces the
full dispatcher). Both runs must print the same results:
  - a registered target runs, its trampoline chain drains, r3/r4 come back,
    g_active_ctx is the caller's context, the vcall stack and the dispatch
    depth return to zero;
  - ps3_indirect_call_to runs its explicit target and leaves CTR as it was;
  - PPU_TOCFIX re-pins r2 before each trampoline link on both paths;
  - a null target returns with r3 untouched, an unresolved data-range target
    returns r3 = 0 (the full dispatcher's reports, on both paths);
  - unbounded recursion stops at the depth cap.
And with PS3_CALLTRACE armed, calls are traced, which only the full dispatcher
does. Synthetic; no game content.
"""
import os, subprocess, sys, tempfile
from pathlib import Path
if os.name == 'nt':
    print('SKIP: POSIX fixture'); raise SystemExit(0)
sys.path.insert(0, str(Path(__file__).resolve().parent))
import bench_ppu_dispatch as B

DRIVER = r'''
#define PPU_NO_INLINE_LOADS
#include "ppu_recomp.h"
#include <cstdio>
#include <cstring>
#include <pthread.h>
extern "C" {
void ppu_register_function(uint64_t addr, void (*fn)(ppu_context*));
void ps3_indirect_call(ppu_context* ctx);
void ps3_indirect_call_to(ppu_context* ctx, uint32_t target);
int* ps3_ppu_dispatch_depth_slot(void);
int* ps3_ppu_vcall_sp_slot(void);
extern PPU_THREAD_LOCAL ppu_context* g_active_ctx;
extern PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);
}
static uint64_t r2_in_tramp, recursions;
static void tramp(void* p) { ppu_context* c = (ppu_context*)p; c->gpr[4] = 222; r2_in_tramp = c->gpr[2]; }
static void target_a(ppu_context* c) { c->gpr[3] = 111; c->gpr[2] = 0xBAD; g_trampoline_fn = tramp; }
static void recurse(ppu_context* c) { recursions++; c->ctr = 0x21000; ps3_indirect_call(c); }
static void* body(void*) {
  ppu_register_function(0x20000, target_a);
  ppu_register_function(0x21000, recurse);
  static ppu_context ctx; std::memset(&ctx, 0, sizeof ctx);
  ctx.ctr = 0x20000; ctx.gpr[2] = 0x7000;
  ps3_indirect_call(&ctx);
  std::printf("call r3=%llu r4=%llu r2tramp=%llx active=%d vsp=%d depth=%d\n", (unsigned long long)ctx.gpr[3],
              (unsigned long long)ctx.gpr[4], (unsigned long long)r2_in_tramp, g_active_ctx == &ctx,
              *ps3_ppu_vcall_sp_slot(), *ps3_ppu_dispatch_depth_slot());
  std::memset(&ctx, 0, sizeof ctx); ctx.ctr = 0x4444; ctx.gpr[2] = 0x7000;
  ps3_indirect_call_to(&ctx, 0x20000);
  std::printf("to r3=%llu r4=%llu ctr=%llx vsp=%d depth=%d\n", (unsigned long long)ctx.gpr[3], (unsigned long long)ctx.gpr[4],
              (unsigned long long)ctx.ctr, *ps3_ppu_vcall_sp_slot(), *ps3_ppu_dispatch_depth_slot());
  std::memset(&ctx, 0, sizeof ctx); ctx.ctr = 0; ctx.gpr[3] = 0x55;
  ps3_indirect_call(&ctx);
  std::printf("null r3=%llx\n", (unsigned long long)ctx.gpr[3]);
  std::memset(&ctx, 0, sizeof ctx); ctx.ctr = 0x10001000; ctx.gpr[3] = 0x55;
  ps3_indirect_call(&ctx);
  std::printf("garbage r3=%llx\n", (unsigned long long)ctx.gpr[3]);
  std::memset(&ctx, 0, sizeof ctx); ctx.ctr = 0x21000;
  ps3_indirect_call(&ctx);
  std::printf("recursion calls=%llu vsp=%d depth=%d\n", (unsigned long long)recursions,
              *ps3_ppu_vcall_sp_slot(), *ps3_ppu_dispatch_depth_slot());
  return nullptr;
}
/* The full dispatcher's frame is kilobytes: 4000 nested calls need a big stack. */
int main() {
  pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setstacksize(&a, 256u << 20);
  pthread_t t; if (pthread_create(&t, &a, body, nullptr)) return 2;
  pthread_join(t, nullptr); return 0;
}
'''


def run(exe, extra):
    env = dict(B.clean_env(), **extra)
    r = subprocess.run([str(exe)], env=env, capture_output=True, text=True, timeout=60)
    assert r.returncode == 0, r.stdout + r.stderr
    return r.stdout, r.stderr


def main():
    with tempfile.TemporaryDirectory(prefix='ppu-dispatch-fast-') as td:
        exe = B.build(DRIVER, Path(td))
        for tocfix in ({}, {'PPU_TOCFIX': '1'}):
            plain, plain_err = run(exe, tocfix)
            full, full_err = run(exe, dict(tocfix, PS3_BREADCRUMB='1'))
            assert plain == full, f'fast path differs from the full dispatcher ({tocfix}):\n{plain}\n---\n{full}'
            for err in (plain_err, full_err):
                assert 'null-call' in err and 'garbage vcall' in err and 'recursion cap' in err, err
                assert '[CALL]' not in err, err
            lines = dict(l.split(' ', 1) for l in plain.splitlines())
            assert lines['call'].startswith('r3=111 r4=222 ') and 'active=1 vsp=0 depth=0' in lines['call'], plain
            assert lines['call'].split()[2] == ('r2tramp=7000' if tocfix else 'r2tramp=bad'), plain
            assert lines['to'] == 'r3=111 r4=222 ctr=4444 vsp=0 depth=0', plain
            assert lines['null'] == 'r3=55' and lines['garbage'] == 'r3=0', plain
            assert lines['recursion'].endswith('vsp=0 depth=0') and int(lines['recursion'].split()[0][6:]) > 4000, plain
            print(f'PASS fast path == full dispatcher {tocfix or "(defaults)"}: {plain.strip().replace(chr(10), "; ")}')
        traced, traced_err = run(exe, {'PS3_CALLTRACE': '3'})
        assert traced_err.count('[CALL] -> 0x') == 3, traced_err
        print('PASS PS3_CALLTRACE still traces through the full dispatcher')


if __name__ == '__main__':
    main()
