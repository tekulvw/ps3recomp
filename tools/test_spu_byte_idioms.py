#!/usr/bin/env python3
"""spu_lifter.py --byte-idioms: a shufb whose control register holds an
insertion mask (cbd/cbx, chd/chx, cwd/cwx, cdd/cdx earlier in the same
straight-line run, not overwritten since) is lifted as the insertion it is, and
rotqby/shlqby with a register amount as one table-driven permute
(spu_helpers.h, spu_shufb_ins*, spu_*_tab).

1. The helpers against independently written expectations, every position and
   generator form, native, scalar, sanitized, and on x86 at each ISA level a
   build can select (runtime/spu/tests/test_spu_byte_idioms.c).
2. The analysis on a neutral synthetic program: exactly the expected shufbs are
   fused -- not one whose control was written again, not one entered at a label
   with another control, not one past a call.
3. The program lifted plain, with the option, and promoted and merged with and
   without it, through the real runtime: register file and local store equal to
   the plain lift's and the interpreter's.

Bug controls (run by default): an analysis that ignores labels and an insertion
helper that picks the wrong lane must each be detected.

  --bench N   also time the store loop (N runs), lifted --promote-regs
              --inline-channels --merge-chunks with and without --byte-idioms.
"""
import os, pathlib, platform, re, struct, subprocess, sys, tempfile, json
if os.name == 'nt':
    print('SKIP: POSIX fixture: built with cc against the pthread MFC fixture')
    raise SystemExit(0)

ROOT = pathlib.Path(__file__).resolve().parents[1]
SPU = ROOT / 'runtime/spu'
sys.path.insert(0, str(ROOT / 'tools'))
import spu_lifter  # noqa: E402
from spu_disasm import disassemble_spu  # noqa: E402

COMMON = ['spu_drain.c', 'spu_lockstep.c', 'spu_coherency.c', 'spu_workload.c', 'spurs_policy.c',
          'spurs_job.c', 'spu_tsp_weak.c', 'spu_vm_pagemap.c', 'spurs_policy_blob_weak.c', 'spu_interp.c',
          '../diagnostics/job_io_recorder.c']
BASE = 0x10000
ITERS = 40

# --- a minimal SPU encoder ---------------------------------------------------
def rr(op, rt=0, ra=0, rb=0): return (op << 21) | (rb << 14) | (ra << 7) | rt
def ri7(op, rt, ra, i): return (op << 21) | ((i & 0x7F) << 14) | (ra << 7) | rt
def rrr(op, rt, ra, rb, rc): return (op << 28) | (rt << 21) | (rb << 14) | (ra << 7) | rc
def ri10(op, rt, ra, i): return (op << 24) | ((i & 0x3FF) << 14) | (ra << 7) | rt
def ri16(op, rt, i): return (op << 23) | ((i & 0xFFFF) << 7) | rt
def ri18(op, rt, i): return (op << 25) | ((i & 0x3FFFF) << 7) | rt
def il(rt, v): return ri16(0x081, rt, v)
def ila(rt, v): return ri18(0x21, rt, v)
def ai(rt, ra, v): return ri10(0x1C, rt, ra, v)
def ori(rt, ra, v): return ri10(0x04, rt, ra, v)
def lqd(rt, ra, disp): return ri10(0x34, rt, ra, disp >> 4)
def stqd(rt, ra, disp): return ri10(0x24, rt, ra, disp >> 4)
def shufb(rt, ra, rb, rc): return rrr(0xB, rt, ra, rb, rc)
def cbd(rt, ra, i): return ri7(0x1F4, rt, ra, i)
def chd(rt, ra, i): return ri7(0x1F5, rt, ra, i)
def cwd(rt, ra, i): return ri7(0x1F6, rt, ra, i)
def cdd(rt, ra, i): return ri7(0x1F7, rt, ra, i)
def cbx(rt, ra, rb): return rr(0x1D4, rt, ra, rb)
def chx(rt, ra, rb): return rr(0x1D5, rt, ra, rb)
def cwx(rt, ra, rb): return rr(0x1D6, rt, ra, rb)
def cdx(rt, ra, rb): return rr(0x1D7, rt, ra, rb)
def rotqby(rt, ra, rb): return rr(0x1DC, rt, ra, rb)
def shlqby(rt, ra, rb): return rr(0x1DF, rt, ra, rb)
def stop(code): return code & 0x3FFF
def a(rt, ra, rb): return rr(0x0C0, rt, ra, rb)
def shli(rt, ra, i): return ri7(0x07B, rt, ra, i)
def stqx(rt, ra, rb): return rr(0x144, rt, ra, rb)
def bi(ra): return rr(0x1A8, 0, ra)


def program():
    """{offset: word}, function starts, extra entries, expected fused {offset: kind}."""
    code, fused = {}, {}
    def at(off, *words):
        for i, w in enumerate(words):
            code[off + 4 * i] = w
    def rel(op, rt, frm, to): return ri16(op, rt, (to - frm) >> 2)
    br = lambda frm, to: rel(0x064, 0, frm, to)
    brnz = lambda r, frm, to: rel(0x042, r, frm, to)
    brsl = lambda frm, to: rel(0x066, 0, frm, to)
    # setup
    at(0x000, ila(12, 0x30000), il(10, ITERS), il(5, 0x1234), il(30, 7))
    # the loop: each insertion form, a negative case, the permutes
    at(0x010, lqd(3, 12, 0), cwd(4, 12, 4), shufb(3, 5, 3, 4), stqd(3, 12, 0))                # w
    fused[0x018] = 'w'
    at(0x020, lqd(6, 12, 16), cbd(7, 12, 5), ai(5, 5, 3), shufb(6, 5, 6, 7), stqd(6, 12, 16))  # b
    fused[0x02C] = 'b'
    at(0x034, chd(8, 12, 2), lqd(9, 12, 32), shufb(9, 5, 9, 8), stqd(9, 12, 32))             # h
    fused[0x03C] = 'h'
    at(0x044, cdd(11, 12, 8), lqd(13, 12, 48), shufb(13, 5, 13, 11), stqd(13, 12, 48))       # d
    fused[0x04C] = 'd'
    at(0x054, cwx(14, 12, 10), lqd(15, 12, 64), shufb(15, 5, 15, 14), stqd(15, 12, 64))      # w, x-form
    fused[0x05C] = 'w'
    at(0x064, cbx(16, 12, 10), chx(17, 12, 10), cdx(18, 12, 10), lqd(19, 12, 80),
              shufb(20, 5, 19, 16), shufb(21, 5, 19, 17), shufb(22, 5, 19, 18),               # b, h, d
              stqd(20, 12, 80), stqd(21, 12, 96), stqd(22, 12, 112))
    fused.update({0x074: 'b', 0x078: 'h', 0x07C: 'd'})
    # negative: the control written again (an identity move) before the shufb
    at(0x08C, cwd(23, 12, 8), ori(23, 23, 0), lqd(24, 12, 128), shufb(24, 5, 24, 23), stqd(24, 12, 128))
    # negative: a call between the generator and the shufb
    at(0x0A0, cwd(25, 12, 12), brsl(0x0A4, 0x200), lqd(26, 12, 144), shufb(26, 5, 26, 25), stqd(26, 12, 144))
    # the variable-amount permutes
    at(0x0B4, lqd(27, 12, 160), rotqby(27, 27, 10), stqd(27, 12, 160), shlqby(28, 27, 10), stqd(28, 12, 176),
              ai(10, 10, -1), brnz(10, 0x0CC, 0x010))
    # negative: a label between the generator and the shufb; the first pass
    # enters at the label with a control that is no insertion mask.
    at(0x0D0, ila(29, 0x10), il(31, 2), br(0x0D8, 0x0E0), cwd(29, 12, 12))
    # Each pass keeps its result in a register and a store of its own.
    at(0x0E0, lqd(32, 12, 192), shufb(33, 5, 32, 29), shli(34, 31, 4), stqx(33, 12, 34), a(35, 35, 33),
              ai(31, 31, -1), brnz(31, 0x0F8, 0x0DC), stop(0x2001))
    # a leaf that clobbers the mask register's value (the call case)
    at(0x200, il(25, 0x1F), bi(0))
    starts = [0x000, 0x200]
    extra = []
    return code, starts, extra, fused

def build_image(code):
    end = max(code) + 4
    words = [code.get(o, 0x40200000) for o in range(0, end, 4)]
    return struct.pack('>%dI' % len(words), *words)

MUTANT_ANALYSIS = '''
import sys
sys.path.insert(0, sys.argv.pop(1))
import spu_lifter
orig = spu_lifter.compute_insert_shufb
spu_lifter.compute_insert_shufb = lambda body, labels: orig(body, set())   # bug control: labels unseen
sys.argv[0] = spu_lifter.__file__
spu_lifter.main()
'''

def lift(tmp, image, starts, extra, name, options, analysis_mutant=False):
    ends = starts[1:] + [len(image)]
    bounds = [{'start': hex(BASE + s), 'end': hex(BASE + e)} for s, e in zip(starts, ends)]
    (tmp / 'bounds.json').write_text(json.dumps(bounds))
    out = tmp / name
    lifter = [str(ROOT / 'tools/spu_lifter.py')]
    if analysis_mutant:
        (tmp / 'blind.py').write_text(MUTANT_ANALYSIS)
        lifter = [str(tmp / 'blind.py'), str(ROOT / 'tools')]
    cmd = [sys.executable, *lifter, str(tmp / 'program.bin'), '--base', hex(BASE),
           '--functions', str(tmp / 'bounds.json'), '--symbol-prefix', 'ci_test_', '--output', str(out),
           *(['--extra-funcs', ','.join(hex(BASE + x) for x in sorted(set(extra) | set(starts[1:])))] if extra or starts[1:] else []),
           *options]
    r = subprocess.run(cmd, capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
    for f in (out / 'spu_recomp.c', out / 'spu_recomp.h'):
        f.write_text(f.read_text().replace('../../runtime/spu/', ''))
    return out

def build(tmp, src_dir, exe, opt='-O2'):
    flags = ['-std=gnu17', opt, '-UNDEBUG', '-I' + str(ROOT / 'include'), '-I' + str(SPU),
             '-I' + str(ROOT / 'runtime/platform'), '-I' + str(tmp), '-DCI_REGISTER=ci_test_spu_recomp_register']
    if os.environ.get('UBSAN') == '1':
        flags += ['-fsanitize=undefined', '-fno-sanitize-recover=all']
    flags += os.environ.get('SPU_TEST_CFLAGS', '').split()
    r = subprocess.run([os.environ.get('CC', 'cc'), *flags, str(SPU / 'tests/test_spu_const_indirect.c'),
                        *[str(SPU / c) for c in COMMON], str(ROOT / 'runtime/platform/win32_compat.c'),
                        str(src_dir / 'spu_recomp.c'), '-pthread', '-lm', '-o', str(exe)],
                       capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr

def run(exe, mode='lift', iters=1):
    env = {k: v for k, v in os.environ.items() if not k.startswith(('SPU_', 'SPURS_', 'YDKJ_', 'LBP_', 'GH3_', 'PS3RECOMP_'))}
    env['SPU_INTERP_UNLIFTED'] = '1'
    env['PS3RECOMP_SPU_CHANNEL_INLINE'] = '1'
    r = subprocess.run([str(exe), hex(BASE), mode, '0', str(iters)], env=env, capture_output=True, text=True, timeout=120)
    m = re.search(r'RESULT (.*) failed=(\d+)', r.stdout)
    assert m and r.returncode == 0, (exe.name, r.stdout, r.stderr[-2000:])
    t = re.search(r'TIME ns_per_run=([\d.]+)', r.stdout)
    out = re.sub(r' pc=\w+', '', m.group(1))
    return (out, float(t.group(1))) if iters > 1 else out

def helpers():
    src = SPU / 'tests/test_spu_byte_idioms.c'
    configs = [('native', []), ('scalar', ['-DSPU_SCALAR_HELPERS']),
               ('sanitized', ['-fsanitize=undefined', '-fno-sanitize-recover=all'])]
    if platform.machine().lower() in ('x86_64', 'amd64'):
        configs += [('ssse3', ['-mssse3']), ('sse4.1', ['-msse4.1'])]
        if 'avx2' in open('/proc/cpuinfo').read() if os.path.exists('/proc/cpuinfo') else False:
            configs.append(('x86-64-v3', ['-march=x86-64-v3']))
    digests = set()
    with tempfile.TemporaryDirectory(prefix='spu-byte-idioms-') as td:
        for label, flags in configs:
            exe = pathlib.Path(td) / label
            subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-O2', '-UNDEBUG', *flags, '-I' + str(SPU),
                            str(src), '-lm', '-o', str(exe)], check=True)
            out = subprocess.check_output([str(exe)], text=True, timeout=60).strip()
            assert out.startswith('PASS'), (label, out)
            digests.add(out.split('digest=')[1])
            print('PASS helpers %s: %s' % (label, out), flush=True)
    assert len(digests) == 1, digests

VARIANTS = {'plain': [], 'idioms': ['--byte-idioms'],
            'merged': ['--promote-regs', '--inline-channels', '--merge-chunks'],
            'merged_idioms': ['--promote-regs', '--inline-channels', '--merge-chunks', '--byte-idioms']}

def main():
    runs = int(sys.argv[sys.argv.index('--bench') + 1]) if '--bench' in sys.argv else 0
    helpers()
    code, starts, extra, fused = program()
    image = build_image(code)
    insns = disassemble_spu(image, BASE)
    # The analysis, as lift_function runs it: labels are the branch targets.
    labels = {spu_lifter.SPULifter._branch_target(i) for i in insns} - {None}
    body = [i for i in insns if i.addr < BASE + 0x200]
    got = {a - BASE: k for a, k in spu_lifter.compute_insert_shufb(body, labels).items()}
    assert got == fused, {'got': got, 'want': fused}
    print('PASS analysis: %d insertions, none past a rewrite, a call or a label' % len(got))
    with tempfile.TemporaryDirectory(prefix='spu-byte-idioms-lift-') as td:
        tmp = pathlib.Path(td)
        (tmp / 'program.bin').write_bytes(image)
        (tmp / 'ci_program.h').write_text(
            '#define CI_BASE 0x%Xu\n' % BASE +
            'static const unsigned char ci_program[]={' + ','.join(str(x) for x in image) + '};\n' +
            'static const unsigned char ci_vector[]={0x40,0x20,0,0};\n')
        srcs = {}
        for name, options in VARIANTS.items():
            out = lift(tmp, image, starts, extra, name, options)
            srcs[name] = (out / 'spu_recomp.c').read_text()
            build(tmp, out, tmp / (name + '.exe'))
        assert 'spu_shufb_ins' not in srcs['plain'] + srcs['merged'] and '_tab(' not in srcs['plain']
        for name in ('idioms', 'merged_idioms'):
            for k in 'bhwd':
                assert 'spu_shufb_ins%s(' % k in srcs[name], (name, k)
            assert 'spu_rotqby_tab(' in srcs[name] and 'spu_shlqby_tab(' in srcs[name]
        want = run(tmp / 'plain.exe')
        ref = run(tmp / 'plain.exe', 'interp')
        strip = lambda o: re.search(r'regs=\w+ ls=\w+', o).group(0)
        assert strip(ref) == strip(want), ('interpreter', ref, want)
        for name in VARIANTS:
            assert run(tmp / (name + '.exe')) == want, name
        print('PASS lifts and interpreter: %s' % want, flush=True)
        # Bug controls.
        blind = lift(tmp, image, starts, extra, 'blind', VARIANTS['idioms'], analysis_mutant=True)
        build(tmp, blind, tmp / 'blind.exe')
        assert run(tmp / 'blind.exe') != want, 'bug control not detected: labels'
        print('PASS rejected bug control: analysis without labels', flush=True)
        d = tmp / 'mutant_lane'
        d.mkdir()
        bad = srcs['idioms'].replace('#include "spu_helpers.h"',
                                     '#include "spu_helpers.h"\n#define spu_shufb_insw(a, b, c) spu_shufb_insw_wrong(a, b, c)\n'
                                     'static inline u128 spu_shufb_insw_wrong(u128 a, u128 b, u128 c) '
                                     '{ u128 r = spu_shufb(a, b, c); r._u32[0] ^= 1u; return r; }', 1)
        assert bad != srcs['idioms']
        (d / 'spu_recomp.c').write_text(bad)
        (d / 'spu_recomp.h').write_text((tmp / 'idioms' / 'spu_recomp.h').read_text())
        build(tmp, d, d / 'm.exe')
        assert run(d / 'm.exe') != want, 'bug control not detected: insertion lane'
        print('PASS rejected bug control: insertion helper', flush=True)
        if runs:
            import statistics
            exes = {}
            for name in ('merged', 'merged_idioms'):
                out = lift(tmp, image, starts, extra, 'bench_' + name, VARIANTS[name])
                exes[name] = tmp / ('bench_' + name + '.exe')
                build(tmp, out, exes[name], '-O3')
            samples = {n: [] for n in exes}
            for _ in range(5):
                for n, exe in exes.items():
                    samples[n].append(run(exe, 'lift', runs)[1])
            med = {n: statistics.median(v) for n, v in samples.items()}
            print('BENCH store loop (%d iterations), ns per run (median of 5): merged %.0f, + byte-idioms %.0f (%.2fx)'
                  % (ITERS, med['merged'], med['merged_idioms'], med['merged'] / med['merged_idioms']))
    print('PASS byte idioms match shufb, the plain lift and the interpreter')

if __name__ == '__main__':
    main()
