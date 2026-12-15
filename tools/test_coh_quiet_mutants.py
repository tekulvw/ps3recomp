#!/usr/bin/env python3
"""Quiet coherence lines (PS3RECOMP_COH_QUIET_LINES): the race tests catch each broken rule.

Builds runtime/spu/tests/test_spu_coh_quiet.c with the test-only window delays
(COH_QUIET_TEST_DELAY), runs it as is (must pass), then once per mutant
(COH_QUIET_MUTANT=n, docs/COH_QUIET_LINES.md 9.7), each of which breaks one rule
of the protocol; every mutant must make the test fail within a few runs:

  1 the plain store drops its fence (mode 1); the store-load reordering it allows
    is only reproduced on arm64, so it is required there and reported elsewhere
  2 a promotion does not wait out announced plain writers
  3 a demotion does not re-check the census after clearing the bit
  4 an attach reads the protocol bit before raising the census
  5 a plain-mode load drops its acquire fence (arm64 load-load reordering;
    not reproduced by these tests on the hosts tried, so it is reported and
    not required)
  6 wide accesses skip their promotion
  7 a GETLLAR attaches after its snapshot

usage: test_coh_quiet_mutants.py [--runs N] [--mult M]
"""
import argparse, os, platform, subprocess, sys, tempfile
from pathlib import Path

if os.name == 'nt':
    print('SKIP: POSIX fixture')
    raise SystemExit(0)

ROOT = Path(__file__).resolve().parents[1]
# x86-64 keeps stores in order with later stores and loads with loads; the only
# reordering it does (a store with a later load) needs a store-buffer window
# these tests cannot widen from software, so mutant 1 is required on arm64.
NOT_REQUIRED = {5} | (set() if platform.machine().lower() in ('arm64', 'aarch64') else {1})

def build(out: Path, mutant: int) -> Path:
    exe = out / f'quiet_m{mutant}'
    cmd = [os.environ.get('CC', 'cc'), '-std=gnu17', '-O2', '-pthread', '-DCOH_QUIET_TEST_DELAY',
           f'-DCOH_QUIET_MUTANT={mutant}', '-I', str(ROOT / 'include'), '-I', str(ROOT / 'runtime/spu'),
           '-o', str(exe), str(ROOT / 'runtime/spu/tests/test_spu_coh_quiet.c'), str(ROOT / 'runtime/spu/spu_coherency.c')]
    subprocess.run(cmd, check=True)
    return exe

def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument('--runs', type=int, default=3)
    ap.add_argument('--mult', type=int, default=1)
    a = ap.parse_args()
    env = {k: v for k, v in os.environ.items() if not k.startswith(('PS3RECOMP_', 'SPU_', 'PPU_'))}
    failed = []
    with tempfile.TemporaryDirectory(prefix='coh-quiet-') as tmp:
        tmp = Path(tmp)
        good = build(tmp, 0)
        for i in range(a.runs):
            r = subprocess.run([str(good), str(a.mult)], env=env, capture_output=True, text=True, timeout=600)
            if r.returncode:
                print(r.stdout[-2000:], r.stderr[-2000:])
                failed.append(f'unmutated run {i + 1}')
        print(f'unmutated: {a.runs} runs, {"all passed" if not failed else "FAILED"}', flush=True)
        for m in range(1, 8):
            exe = build(tmp, m)
            caught = 0
            for _ in range(a.runs):
                r = subprocess.run([str(exe), str(a.mult)], env=env, capture_output=True, text=True, timeout=600)
                caught += r.returncode != 0
                if caught: break
            print(f'mutant {m}: {"caught" if caught else "NOT caught"}', flush=True)
            if not caught and m not in NOT_REQUIRED:
                failed.append(f'mutant {m}')
    if failed:
        raise SystemExit('FAIL: ' + ', '.join(failed))
    print('PASS quiet coherence lines: unmutated passes, every required mutant caught')
    return 0

if __name__ == '__main__':
    sys.exit(main())
