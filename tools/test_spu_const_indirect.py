#!/usr/bin/env python3
"""spu_lifter.py --const-indirect lifts an indirect branch whose target register
holds a constant (set by il/ila in the same straight-line run) as a direct
branch. The common case is the interrupt-window idiom: `ila $rX,next ; bid $rX`
disables interrupts and continues with the next instruction; `bie`/`bihz ..E`
enables them the same way.

A neutral synthetic program is lifted plain and with the option, with and
without --promote-regs --merge-chunks, and every lift runs through the real
runtime (drain, dispatcher, interrupt delivery, halt); the register file, local
store, pc, status, stop code and interrupt-enable state must be identical, and,
where it applies, match the interpreter. The analysis must resolve exactly the
expected branches: not one whose register is written again, nor one whose run
can be entered at a label after the constant.

Bug controls (also run by default): a lift that skips the pending-interrupt
check when enabling, one that drops the interrupt disable, and one whose
analysis ignores labels inside the run must each be detected.

  --bench N   also time the DMA-wait loop (N runs of 400 iterations each),
              lifted --promote-regs --inline-channels --merge-chunks with and
              without --const-indirect, and print ns per loop iteration.
"""
import os, pathlib, re, struct, subprocess, sys, tempfile, json
if os.name == 'nt':
    print('SKIP: POSIX fixture: built with cc against the pthread MFC fixture; MinGW has no UBSan runtime')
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
BENCH_ITERS = 400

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
def ori(rt, ra, v): return ri10(0x04, rt, ra, v)
def lqd(rt, ra, disp): return ri10(0x34, rt, ra, disp >> 4)
def stqd(rt, ra, disp): return ri10(0x24, rt, ra, disp >> 4)
def stop(code): return code & 0x3FFF
def nop(): return 0x40200000
def wrch(ch, rt): return rr(0x10D, rt, ch)
def rdch(rt, ch): return rr(0x00D, rt, ch)
def bi(ra, flags=0): return rr(0x1A8, 0, ra) | flags
def bihz(rt, ra, flags=0): return rr(0x12A, rt, ra) | flags
def irete(): return rr(0x1AA) | E


def program():
    """{offset: word}, chunk starts, extra entries, expected constant sites (offsets from BASE)."""
    code = {}
    def at(off, *words):
        for i, w in enumerate(words):
            code[off + 4 * i] = w
    def rel(op, rt, frm, to): return ri16(op, rt, (to - frm) >> 2)
    br = lambda frm, to: rel(0x064, 0, frm, to)
    brnz = lambda r, frm, to: rel(0x042, r, frm, to)
    X = lambda off: BASE + off
    # A: a loop of interrupt windows (disable / conditional enable / plain,
    # each continuing with the next instruction), a constant forward jump, and
    # a transfer to another function with interrupts enabled.
    at(0x000, il(10, 4), il(11, 0), ila(12, 0x30000))
    at(0x00C, ila(2, X(0x014)), bi(2, D))
    at(0x014, lqd(13, 12, 0), a(11, 11, 10), a(13, 13, 11), stqd(13, 12, 0), il(5, 0),
              ila(2, X(0x030)), bihz(5, 2, E))
    at(0x030, ai(12, 12, 16), ai(10, 10, -1), ila(2, X(0x040)), bi(2))
    at(0x040, ila(2, X(0x050)), bi(2, D), il(20, 99), stop(0x2009))
    at(0x050, brnz(10, 0x050, 0x00C), ila(2, X(0x100)), bi(2, E), stop(0x200A))
    # 0x100: a run entered at a label (0x10C) after the constant, a register
    # written again before the branch, an identity move, a goto, windows.
    at(0x100, a(21, 11, 13), ila(2, X(0x118)), il(23, 1))
    at(0x10C, ai(23, 23, 2), a(24, 23, 23), bi(2, D))
    at(0x118, ila(2, X(0x124)), ai(2, 2, 4), bi(2), stop(0x200B))
    at(0x128, ila(2, X(0x138)), ori(2, 2, 0), bi(2, D), stop(0x200C))
    at(0x138, ila(2, X(0x140)), bi(2, E), ila(2, X(0x148)), bi(2, D), stop(0x2002))
    # G: enters 0x100's run at its label with another target in r2.
    at(0x180, ila(2, X(0x124)), il(23, 10), br(0x188, 0x10C))
    # E: enabling with an interrupt pending takes it at the transfer.
    # The code after the transfer reads the handler's mark: taken any later,
    # the interrupt would leave the same final state but not this read.
    at(0x200, il(31, 21), ila(36, 0x30100), ila(2, X(0x210)), bi(2, E))
    at(0x210, lqd(34, 36, 0), a(37, 31, 31), stop(0x2007))
    # E2: a conditional enable not taken, then one taken with the interrupt pending.
    at(0x240, il(31, 21), il(5, 1), ila(2, X(0x250)), bihz(5, 2, E))
    at(0x250, a(35, 31, 31), il(5, 0), ila(2, X(0x260)), bihz(5, 2, E))
    at(0x260, ila(36, 0x30100), lqd(34, 36, 0), stop(0x200D))
    # D: enable, then disable: interrupts end disabled.
    at(0x300, ila(2, X(0x308)), bi(2, E), ila(2, X(0x310)), bi(2, D), stop(0x2008))
    # Bench: a DMA-wait loop, as Sony's jobs wait for their transfers.
    at(0x400, il(10, BENCH_ITERS), ila(12, 0x30000), il(9, 1), il(8, 2), il(40, 3), il(41, 5))
    at(0x418, ila(2, X(0x420)), bi(2, D))
    at(0x420, wrch(22, 9), wrch(23, 8), rdch(7, 24), il(5, 0), ila(2, X(0x438)), bihz(5, 2, E))
    at(0x438, lqd(13, 12, 0), a(13, 13, 10), stqd(13, 12, 0), a(40, 40, 13), a(41, 41, 40),
              a(42, 41, 7), ai(10, 10, -1), brnz(10, 0x454, 0x418), stop(0x200E))
    # The interrupt handler (LS 0 branches here).
    at(0x780, il(31, 999), ila(32, 0x30100), stqd(31, 32, 0), il(33, 2), wrch(2, 33), irete())
    starts = [0x000, 0x100, 0x180, 0x200, 0x240, 0x300, 0x400, 0x780]
    extra = [0x00C, 0x014, 0x030, 0x040, 0x050, 0x10C, 0x118, 0x128, 0x138, 0x140, 0x148,
             0x210, 0x250, 0x260, 0x308, 0x310, 0x418, 0x420, 0x438]
    expected = {0x010: 0x014, 0x02C: 0x030, 0x03C: 0x040, 0x044: 0x050, 0x058: 0x100,
                0x130: 0x138, 0x13C: 0x140, 0x144: 0x148, 0x20C: 0x210, 0x24C: 0x250,
                0x25C: 0x260, 0x304: 0x308, 0x30C: 0x310, 0x41C: 0x420, 0x434: 0x438}
    return code, starts, extra, expected

def build_image(code):
    end = max(code) + 4
    words = [code.get(o, nop()) for o in range(0, end, 4)]
    return struct.pack('>%dI' % len(words), *words)

MUTANT_ANALYSIS = '''
import sys
sys.path.insert(0, sys.argv.pop(1))
import spu_lifter
orig = spu_lifter.compute_const_indirect
def blind(insns, bounds, max_scan=32):
    # Bug control: labels inside the run are not seen.
    saved = spu_lifter.SPULifter.__dict__['_branch_target']
    spu_lifter.SPULifter._branch_target = staticmethod(lambda i: None)
    try:
        return orig(insns, [], max_scan)
    finally:
        spu_lifter.SPULifter._branch_target = saved
spu_lifter.compute_const_indirect = blind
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
           # The scenario entries are entries too: each starts a merged group.
           '--extra-funcs', ','.join(hex(BASE + x) for x in sorted(set(extra) | set(starts[1:]))), *options]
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
    r = subprocess.run([os.environ.get('CC', 'cc'), *flags, str(SPU / 'tests/test_spu_const_indirect.c'),
                        *[str(SPU / c) for c in COMMON], str(ROOT / 'runtime/platform/win32_compat.c'),
                        str(src_dir / 'spu_recomp.c'), '-pthread', '-lm', '-o', str(exe)],
                       capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr

SCENARIOS = [  # (entry offset, irq, also compare against the interpreter)
    (0x000, 0, True), (0x180, 0, True), (0x200, 1, False), (0x240, 1, False), (0x300, 0, False),
    (0x400, 0, True)]

def run(exe, entry, mode, irq, iters=1, extra_env=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith(('SPU_', 'SPURS_', 'YDKJ_', 'LBP_', 'GH3_', 'PS3RECOMP_'))}
    env['SPU_INTERP_UNLIFTED'] = '1'
    env['PS3RECOMP_SPU_CHANNEL_INLINE'] = '1'
    env.update(extra_env or {})
    r = subprocess.run([str(exe), hex(BASE + entry), mode, str(irq), str(iters)], env=env,
                       capture_output=True, text=True, timeout=120)
    m = re.search(r'RESULT (.*) failed=(\d+)', r.stdout)
    assert m and r.returncode == 0, (exe.name, hex(entry), r.stdout, r.stderr[-2000:])
    t = re.search(r'TIME ns_per_run=([\d.]+)', r.stdout)
    # Every scenario ends at a stop, and a lifted stop does not publish its pc
    # (ctx->pc holds the last transfer's target, wherever the lift transfers);
    # the stop code identifies where it ended.
    out = re.sub(r' pc=\w+', '', m.group(1))
    return (out, float(t.group(1))) if iters > 1 else out

VARIANTS = {  # name: lifter options
    'plain': [], 'ci': ['--const-indirect'],
    'merged': ['--promote-regs', '--inline-channels', '--merge-chunks'],
    'merged_ci': ['--promote-regs', '--inline-channels', '--merge-chunks', '--const-indirect'],
}

def bench(tmp, image, starts, extra, runs):
    import statistics
    exes = {}
    for name in ('merged', 'merged_ci'):
        out = lift(tmp, image, starts, extra, 'bench_' + name, VARIANTS[name])
        exes[name] = tmp / ('bench_' + name + '.exe')
        build(tmp, out, exes[name], '-O3')
    # Also with the dispatcher's per-thread fast table (as MAG's Windows and
    # Linux builds run).
    for label, env in (('runtime defaults', {}),
                       ('dispatch cache + IB fast table', {'SPU_DISPATCH_CACHE': '1', 'PS3RECOMP_SPU_IB_FAST': '1'})):
        samples = {n: [] for n in exes}
        for _ in range(5):
            for n, exe in exes.items():
                samples[n].append(run(exe, 0x400, 'lift', 0, runs, env)[1] / BENCH_ITERS)
        med = {n: statistics.median(v) for n, v in samples.items()}
        print('BENCH DMA-wait loop, %s, ns per iteration (median of 5): merged %.1f, '
              'merged + const-indirect %.1f (%.2fx)' % (label, med['merged'], med['merged_ci'],
                                                       med['merged'] / med['merged_ci']))

def main():
    runs = int(sys.argv[sys.argv.index('--bench') + 1]) if '--bench' in sys.argv else 0
    code, starts, extra, expected = program()
    image = build_image(code)
    # The analysis alone, on the bounds the lift gets (chunks split at the entries).
    insns = disassemble_spu(image, BASE)
    cuts = sorted(set(starts) | set(extra))
    bounds = [(BASE + s, BASE + e) for s, e in zip(cuts, cuts[1:] + [len(image)])]
    found = {k - BASE: v - BASE for k, v in spu_lifter.compute_const_indirect(insns, bounds).items()}
    assert found == expected, {'missing': {hex(k) for k in set(expected) - set(found)},
                               'extra': {hex(k) for k in set(found) - set(expected)}}
    print('PASS analysis: %d constant-target branches, none across a label or a rewrite' % len(found))
    with tempfile.TemporaryDirectory(prefix='spu-const-indirect-') as td:
        tmp = pathlib.Path(td)
        (tmp / 'program.bin').write_bytes(image)
        vector = struct.pack('>I', ri16(0x064, 0, (BASE + 0x780) >> 2))   # br handler, relative to LS 0
        (tmp / 'ci_program.h').write_text(
            '#define CI_BASE 0x%Xu\n' % BASE +
            'static const unsigned char ci_program[]={' + ','.join(str(x) for x in image) + '};\n' +
            'static const unsigned char ci_vector[]={' + ','.join(str(x) for x in vector) + '};\n')
        srcs = {}
        for name, options in VARIANTS.items():
            out = lift(tmp, image, starts, extra, name, options)
            srcs[name] = (out / 'spu_recomp.c').read_text()
            build(tmp, out, tmp / (name + '.exe'))
        for name in ('ci', 'merged_ci'):
            n = srcs[name].count('/* const-indirect */')
            assert n >= len(expected), (name, n)
        assert '/* const-indirect */' not in srcs['plain'] + srcs['merged']
        # The continuation entries no longer split the merged groups: the
        # group at the loop head runs on into the loop body (its lqd).
        def body(s, start):
            m = re.search(r'^void ci_test_spu_func_%08X\(spu_context\* ctx\) \{\n(.*?)^\}' % (BASE + start), s, re.M | re.S)
            return m.group(1)
        assert 'spu_pr_lq' in body(srcs['merged_ci'], 0x00C), 'merged group still split'
        assert 'spu_pr_lq' not in body(srcs['merged'], 0x00C)
        outcomes = {}
        for entry, irq, oracle in SCENARIOS:
            want = run(tmp / 'plain.exe', entry, 'lift', irq)
            for name in VARIANTS:
                got = run(tmp / (name + '.exe'), entry, 'lift', irq)
                assert got == want, (name, hex(entry), want, got)
            if oracle:
                ref = run(tmp / 'plain.exe', entry, 'interp', irq)
                strip = lambda o: re.search(r'regs=\w+ ls=\w+', o).group(0)
                assert strip(ref) == strip(want), ('interpreter', hex(entry), ref, want)
            outcomes[entry] = want
            print('PASS scenario 0x%03X%s: %s' % (entry, ' (irq)' if irq else '', want), flush=True)
        stops = {e: re.search(r'stop=(\w+)', o).group(1) for e, o in outcomes.items()}
        assert stops == {0x000: '2002', 0x180: '200b', 0x200: '2007', 0x240: '200d', 0x300: '2008',
                         0x400: '200e'}, stops
        # A: the loop ran four times (r23 = 1 + 2); E and E2 took the
        # interrupt (the handler's mark) at the enabling transfer and returned
        # with r31 restored; E2's untaken enable left the interrupt pending.
        assert 'r23=3 ' in outcomes[0x000] and 'r23=12 ' in outcomes[0x180]
        assert 'r34=999 ' in outcomes[0x200] and 'mark=999 ' in outcomes[0x200], outcomes[0x200]
        assert 'r34=999 r35=42 mark=999 ' in outcomes[0x240], outcomes[0x240]
        assert ' ie=0 ' in outcomes[0x300] and ' ie=1 ' in outcomes[0x400]
        # Bug controls.
        src = srcs['merged_ci']
        check = re.compile(r'if \(\(\(ctx->event_mask & 0x400u\) != 0 \|\| [^\n]*?return; \} ')
        assert check.search(src) and '/* const-indirect */ ctx->int_enable = 0;' in src, 'bug-control anchors'
        mutants = {'pending check': check.sub('', src),
                   'interrupt disable': src.replace('/* const-indirect */ ctx->int_enable = 0;', '/* const-indirect */ ;')}
        for name, bad in mutants.items():
            d = tmp / ('mutant_' + name.replace(' ', '_'))
            d.mkdir()
            (d / 'spu_recomp.c').write_text(bad)
            (d / 'spu_recomp.h').write_text((tmp / 'merged_ci' / 'spu_recomp.h').read_text())
            build(tmp, d, d / 'm.exe')
            detected = any(run(d / 'm.exe', e, 'lift', irq) != outcomes[e] for e, irq, _ in SCENARIOS)
            assert detected, 'bug control not detected: ' + name
            print('PASS rejected bug control:', name, flush=True)
        blind = lift(tmp, image, starts, extra, 'blind', VARIANTS['merged_ci'], analysis_mutant=True)
        build(tmp, blind, tmp / 'blind.exe')
        assert run(tmp / 'blind.exe', 0x180, 'lift', 0) != outcomes[0x180], 'bug control not detected: labels'
        print('PASS rejected bug control: labels inside the run', flush=True)
        if runs:
            bench(tmp, image, starts, extra, runs)
    print('PASS constant-target indirect branches match the computed lift and the interpreter')

if __name__ == '__main__':
    main()
