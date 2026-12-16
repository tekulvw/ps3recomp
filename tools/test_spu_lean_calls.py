#!/usr/bin/env python3
"""spu_lifter.py --lean-calls: with --promote-regs, a direct call (brsl) stores
before it and re-reads after it only the registers its callee's closure names
(every register any function the callee can call or branch to mentions), and
keeps the caller's other registers in its locals across the call.

A neutral synthetic program is lifted plain, promoted, and promoted with the
option (with and without --const-indirect), and each lift runs through the
real runtime (drain, dispatcher, interrupt delivery, halt). The register file,
local store, pc, status and stop code must be identical to the plain lift's,
and match the interpreter's. The program has: leaf calls, a nested call, a
callee whose closure is only complete through a call edge and a cross-function
transfer (it changes a register its caller keeps live), a callee with an
indirect call (keeps the full store and reload), a callee that returns
elsewhere (the drain fallback: spu_drain_call_lean, then the full store), and a
callee that enables interrupts with one pending (the handler clobbers
registers; the runtime's snapshot restores them).

Bug controls (run by default): an analysis that ignores call and transfer
edges, a lift whose fallback skips the store of the other registers, and one
that skips the reload after a lean call must each be detected.

  --bench N   also time the call loop (N runs), lifted --promote-regs
              --inline-channels --merge-chunks --const-indirect with and without
              --lean-calls, and print ns per run.
"""
import os, pathlib, re, struct, subprocess, sys, tempfile, json
if os.name == 'nt':
    print('SKIP: POSIX fixture: built with cc against the pthread MFC fixture')
    raise SystemExit(0)

ROOT = pathlib.Path(__file__).resolve().parents[1]
SPU = ROOT / 'runtime/spu'
sys.path.insert(0, str(ROOT / 'tools'))
import spu_lifter  # noqa: E402

COMMON = ['spu_drain.c', 'spu_lockstep.c', 'spu_coherency.c', 'spu_workload.c', 'spurs_policy.c',
          'spurs_job.c', 'spu_tsp_weak.c', 'spu_vm_pagemap.c', 'spurs_policy_blob_weak.c', 'spu_interp.c',
          '../diagnostics/job_io_recorder.c']
BASE = 0x10000
ITERS = 50

# --- a minimal SPU encoder ---------------------------------------------------
def rr(op, rt=0, ra=0, rb=0): return (op << 21) | (rb << 14) | (ra << 7) | rt
def ri10(op, rt, ra, i): return (op << 24) | ((i & 0x3FF) << 14) | (ra << 7) | rt
def ri16(op, rt, i): return (op << 23) | ((i & 0xFFFF) << 7) | rt
def ri18(op, rt, i): return (op << 25) | ((i & 0x3FFFF) << 7) | rt

E, D = 0x40000, 0x80000
def il(rt, v): return ri16(0x081, rt, v)
def ila(rt, v): return ri18(0x21, rt, v)
def a(rt, ra, rb): return rr(0x0C0, rt, ra, rb)
def ai(rt, ra, v): return ri10(0x1C, rt, ra, v)
def lqd(rt, ra, disp): return ri10(0x34, rt, ra, disp >> 4)
def stqd(rt, ra, disp): return ri10(0x24, rt, ra, disp >> 4)
def stop(code): return code & 0x3FFF
def wrch(ch, rt): return rr(0x10D, rt, ch)
def bi(ra, flags=0): return rr(0x1A8, 0, ra) | flags
def bisl(rt, ra): return rr(0x1A9, rt, ra)
def irete(): return rr(0x1AA) | E


def program():
    """{offset: word}, function starts, extra entries (offsets from BASE)."""
    code = {}
    def at(off, *words):
        for i, w in enumerate(words):
            code[off + 4 * i] = w
    def rel(op, rt, frm, to): return ri16(op, rt, (to - frm) >> 2)
    br = lambda frm, to: rel(0x064, 0, frm, to)
    brnz = lambda r, frm, to: rel(0x042, r, frm, to)
    brsl = lambda frm, to: rel(0x066, 0, frm, to)
    X = lambda off: BASE + off
    # main: many registers live across a loop of calls.
    at(0x000, il(10, ITERS), ila(12, 0x30000), il(40, 1), il(41, 2), il(42, 3), il(43, 4), il(44, 5),
              il(45, 6), il(46, 7), il(47, 8), il(80, 9), il(81, 10), il(3, 0), il(5, 11))
    at(0x038, br(0x038, 0x400))
    # More registers live across every call (r50-r79, r82-r111), set first and
    # summed at the end; the loop changes some of them (see 0x0E0).
    at(0x400, *[il(r, 3 * r + 1) for r in list(range(50, 80)) + list(range(82, 112))], br(0x400 + 4 * 60, 0x040))
    at(0x040, a(40, 40, 10), ai(41, 41, 3), brsl(0x048, 0x200),         # leaf
              a(42, 42, 3), ai(80, 80, 1), brsl(0x054, 0x240),         # nested (L2 -> L3 -> L3b)
              a(43, 46, 47), brsl(0x05C, 0x300),                       # indirect call inside: full sync
              a(44, 44, 3), ai(46, 46, 7), brsl(0x068, 0x380),         # enables interrupts
              a(47, 47, 3), a(81, 81, 40), stqd(40, 12, 0), stqd(46, 12, 16),
              ai(10, 10, -1), br(0x080, 0x0E0))
    at(0x0E0, *[a(r, r, 10) for r in range(50, 60)], a(90, 90, 47), brnz(10, 0x0E0 + 44, 0x040), br(0x0E0 + 48, 0x084))
    # Once, after the loop: a callee that returns 8 bytes past its return
    # address. The drain resumes there inside the call (spu_drain_call_lean
    # leaves that to the caller's fallback, after the full store), and an
    # indirect branch with a loaded target comes back to the return address.
    at(0x084, ai(45, 45, 1), ila(6, X(0x094)), stqd(6, 12, 32), brsl(0x090, 0x340),
              ai(45, 45, 100), br(0x098, 0x0A8), ai(45, 45, 200), lqd(2, 12, 32), bi(2))
    at(0x0A8, a(23, 40, 41), a(23, 23, 42), a(23, 23, 43), a(23, 23, 44), a(23, 23, 45),
              a(23, 23, 46), a(23, 23, 47), a(23, 23, 80), a(23, 23, 81), a(23, 23, 3), br(0x0D0, 0x500))
    at(0x500, *[a(23, 23, r) for r in list(range(50, 80)) + list(range(82, 112))], stop(0x2001))
    # L1: a leaf.
    at(0x200, ai(3, 3, 5), a(4, 3, 5), a(3, 4, 3), bi(0))
    # L2: calls L3 with its link saved on the stack.
    at(0x240, stqd(0, 1, 16), ai(1, 1, -32), brsl(0x248, 0x280), ai(1, 1, 32), lqd(0, 1, 16),
              ai(3, 3, 1), bi(0))
    # L3: changes r46 (main keeps it live) and continues in another function.
    at(0x280, a(3, 3, 3), ai(46, 46, 1000), br(0x288, 0x2C0))
    at(0x2C0, ai(3, 3, -1), ai(47, 47, 77), bi(0))   # changes r47 (main reads it after L2)
    # L4: an indirect call (to L1): its closure is every register.
    at(0x300, stqd(0, 1, 16), ai(1, 1, -32), ila(2, X(0x200)), bisl(0, 2), ai(1, 1, 32), lqd(0, 1, 16),
              bi(0))
    # L5: returns 8 bytes past its return address.
    at(0x340, ai(3, 3, 9), ai(0, 0, 8), bi(0))
    # L6: an interrupt window, as Sony's jobs wait for their transfers.
    at(0x380, ila(2, X(0x388)), bi(2, E), ai(3, 3, 2), ila(2, X(0x394)), bi(2, D), bi(0))
    # The interrupt handler (LS 0 branches here): clobbers registers, marks, acks, returns.
    at(0x780, il(31, 999), il(40, 0), il(41, 0), il(3, 0), il(46, 0), il(80, 0), ila(32, 0x30100),
              stqd(31, 32, 0), il(33, 2), wrch(2, 33), irete())
    starts = [0x000, 0x200, 0x240, 0x280, 0x2C0, 0x300, 0x340, 0x380, 0x400, 0x500, 0x780]
    extra = [0x040, 0x084, 0x094, 0x09C, 0x0A8, 0x0E0, 0x388, 0x394]
    return code, starts, extra


def build_image(code):
    end = max(code) + 4
    nop = 0x40200000
    words = [code.get(o, nop) for o in range(0, end, 4)]
    return struct.pack('>%dI' % len(words), *words)

MUTANT_ANALYSIS = '''
import sys
sys.path.insert(0, sys.argv.pop(1))
import spu_lifter
# Bug control: a closure that is only the callee's own registers.
import re
orig = spu_lifter.SPULifter.lean_summaries
NAMES = sys.argv.pop(1).split(",")
def own_only(self):
    saved = {n: getattr(self, n) for n in NAMES}
    for n in NAMES:
        setattr(self, n, re.compile(r"(?!)"))
    try:
        return orig(self)
    finally:
        for n, v in saved.items():
            setattr(self, n, v)
spu_lifter.SPULifter.lean_summaries = own_only
sys.argv[0] = spu_lifter.__file__
spu_lifter.main()
'''

def lift(tmp, image, starts, extra, name, options, analysis_mutant=None):
    ends = starts[1:] + [len(image)]
    bounds = [{'start': hex(BASE + s), 'end': hex(BASE + e)} for s, e in zip(starts, ends)]
    (tmp / 'bounds.json').write_text(json.dumps(bounds))
    out = tmp / name
    lifter = [str(ROOT / 'tools/spu_lifter.py')]
    if analysis_mutant:
        (tmp / 'blind.py').write_text(MUTANT_ANALYSIS)
        lifter = [str(tmp / 'blind.py'), str(ROOT / 'tools'), analysis_mutant]
    cmd = [sys.executable, *lifter, str(tmp / 'program.bin'), '--base', hex(BASE),
           '--functions', str(tmp / 'bounds.json'), '--symbol-prefix', 'ci_test_', '--output', str(out),
           '--extra-funcs', ','.join(hex(BASE + x) for x in sorted(set(extra) | set(starts[1:]))), *options]
    r = subprocess.run(cmd, capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
    for f in (out / 'spu_recomp.c', out / 'spu_recomp.h'):
        f.write_text(f.read_text().replace('../../runtime/spu/', ''))
    return out, r.stdout

def build(tmp, src_dir, exe, opt='-O2'):
    flags = ['-std=gnu17', opt, '-UNDEBUG', '-I' + str(ROOT / 'include'), '-I' + str(SPU),
             '-I' + str(ROOT / 'runtime/platform'), '-I' + str(tmp), '-DCI_REGISTER=ci_test_spu_recomp_register']
    if os.environ.get('UBSAN') == '1':
        flags += ['-fsanitize=undefined', '-fno-sanitize-recover=all']
    flags += os.environ.get('SPU_TEST_CFLAGS', '').split()   # e.g. -arch x86_64 -march=x86-64-v3
    r = subprocess.run([os.environ.get('CC', 'cc'), *flags, str(SPU / 'tests/test_spu_const_indirect.c'),
                        *[str(SPU / c) for c in COMMON], str(ROOT / 'runtime/platform/win32_compat.c'),
                        str(src_dir / 'spu_recomp.c'), '-pthread', '-lm', '-o', str(exe)],
                       capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr

def run(exe, irq, mode='lift', iters=1):
    env = {k: v for k, v in os.environ.items() if not k.startswith(('SPU_', 'SPURS_', 'YDKJ_', 'LBP_', 'GH3_', 'PS3RECOMP_'))}
    env['SPU_INTERP_UNLIFTED'] = '1'
    env['PS3RECOMP_SPU_CHANNEL_INLINE'] = '1'
    r = subprocess.run([str(exe), hex(BASE), mode, str(irq), str(iters)], env=env,
                       capture_output=True, text=True, timeout=120)
    m = re.search(r'RESULT (.*) failed=(\d+)', r.stdout)
    assert m and r.returncode == 0, (exe.name, r.stdout, r.stderr[-2000:])
    t = re.search(r'TIME ns_per_run=([\d.]+)', r.stdout)
    out = re.sub(r' pc=\w+', '', m.group(1))
    if 'lean-calls frame' in r.stderr or 'lean call:' in r.stderr:
        out += ' LEAN-REPORT'
    return (out, float(t.group(1))) if iters > 1 else out

BASE_OPTS = ['--promote-regs', '--inline-channels', '--merge-chunks']
VARIANTS = {  # name: lifter options
    'plain': [], 'merged': BASE_OPTS,
    'merged_lean': BASE_OPTS + ['--lean-calls'],
    'merged_ci_lean': BASE_OPTS + ['--const-indirect', '--lean-calls'],
    'promoted_lean': ['--promote-regs', '--lean-calls'],
}

def bench(tmp, image, starts, extra, runs):
    import statistics
    exes = {}
    for name, opts in (('ci', BASE_OPTS + ['--const-indirect']), ('ci_lean', BASE_OPTS + ['--const-indirect', '--lean-calls'])):
        out, _ = lift(tmp, image, starts, extra, 'bench_' + name, opts)
        exes[name] = tmp / ('bench_' + name + '.exe')
        build(tmp, out, exes[name], '-O3')
    samples = {n: [] for n in exes}
    for _ in range(5):
        for n, exe in exes.items():
            samples[n].append(run(exe, 0, 'lift', runs)[1])
    med = {n: statistics.median(v) for n, v in samples.items()}
    print('BENCH call loop (%d iterations of 6 calls), ns per run (median of 5): const-indirect %.0f, '
          '+ lean-calls %.0f (%.2fx)' % (ITERS, med['ci'], med['ci_lean'], med['ci'] / med['ci_lean']))

def main():
    runs = int(sys.argv[sys.argv.index('--bench') + 1]) if '--bench' in sys.argv else 0
    code, starts, extra = program()
    image = build_image(code)
    with tempfile.TemporaryDirectory(prefix='spu-lean-calls-') as td:
        tmp = pathlib.Path(td)
        (tmp / 'program.bin').write_bytes(image)
        vector = struct.pack('>I', ri16(0x064, 0, (BASE + 0x780) >> 2))   # br handler, relative to LS 0
        (tmp / 'ci_program.h').write_text(
            '#define CI_BASE 0x%Xu\n' % BASE +
            'static const unsigned char ci_program[]={' + ','.join(str(x) for x in image) + '};\n' +
            'static const unsigned char ci_vector[]={' + ','.join(str(x) for x in vector) + '};\n')
        srcs = {}
        for name, options in VARIANTS.items():
            out, log = lift(tmp, image, starts, extra, name, options)
            srcs[name] = (out / 'spu_recomp.c').read_text()
            if '--lean-calls' in options:
                n = int(re.search(r'(\d+) call\(s\) store and reload only', log).group(1))
                assert n >= 4, (name, log)   # L1, L2, L3 (from L2), L5, L6; never L4
            build(tmp, out, tmp / (name + '.exe'))
        assert 'spu_drain_call_lean' not in srcs['plain'] + srcs['merged']
        # The call through L4 (an indirect call inside) keeps the full sync.
        l4 = re.search(r'ci_test_spu_func_%08X\(ctx\); ([^\n]*)' % (BASE + 0x300), srcs['merged_lean']).group(1)
        assert not l4.startswith('{ int _ln'), l4
        outcomes = {}
        for irq in (0, 1):
            want = run(tmp / 'plain.exe', irq)
            if not irq:   # the interpreter delivers no interrupts
                ref = run(tmp / 'plain.exe', irq, 'interp')
                strip = lambda o: re.search(r'regs=\w+ ls=\w+', o).group(0)
                assert strip(ref) == strip(want), ('interpreter', irq, ref, want)
            for name in VARIANTS:
                got = run(tmp / (name + '.exe'), irq)
                assert got == want, (name, irq, want, got)
            outcomes[irq] = want
            print('PASS irq=%d: %s' % (irq, want), flush=True)
        assert 'stop=2001' in outcomes[0] and 'mark=999' in outcomes[1], outcomes
        # Bug controls.
        src = srcs['merged_lean']
        fl = re.compile(r'if \(__builtin_expect\(_ln, 0\)\) \{ ((?:ctx->gpr\[\d+\] = SPU_PR_U\(rg\d+\); )+)spu_drain_call')
        assert fl.search(src), 'bug-control anchor: fallback store'
        rl = re.compile(r'(spu_img_restore\(ctx, _si\); )((?:rg\d+ = SPU_PR_V\(ctx->gpr\[\d+\]\); )+)(ls = ctx->ls; \})')
        assert rl.search(src), 'bug-control anchor: reload'
        mutants = {'fallback store': fl.sub(lambda m: 'if (__builtin_expect(_ln, 0)) { spu_drain_call', src),
                   'reload after the call': rl.sub(lambda m: m.group(1) + m.group(3), src)}
        for name, bad in mutants.items():
            d = tmp / ('mutant_' + name.replace(' ', '_'))
            d.mkdir()
            (d / 'spu_recomp.c').write_text(bad)
            (d / 'spu_recomp.h').write_text((tmp / 'merged_lean' / 'spu_recomp.h').read_text())
            build(tmp, d, d / 'm.exe')
            assert any(run(d / 'm.exe', irq) != outcomes[irq] for irq in (0, 1)), 'bug control not detected: ' + name
            print('PASS rejected bug control:', name, flush=True)
        for label, names in (('call and transfer edges', '_LEAN_CALL,_LEAN_TRANSFER,_LEAN_CONST'),
                             ('transfer edges', '_LEAN_TRANSFER')):
            blind, _ = lift(tmp, image, starts, extra, 'blind_' + names.count(',').__str__(), VARIANTS['merged_lean'],
                            analysis_mutant=names)
            exe = tmp / ('blind_%d.exe' % names.count(','))
            build(tmp, blind, exe)
            assert any(run(exe, irq) != outcomes[irq] for irq in (0, 1)), 'bug control not detected: closure without ' + label
            print('PASS rejected bug control: closure without ' + label, flush=True)
        if runs:
            bench(tmp, image, starts, extra, runs)
    print('PASS lean calls match the full-sync lift and the interpreter')

if __name__ == '__main__':
    main()
