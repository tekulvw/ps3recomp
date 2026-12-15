#!/usr/bin/env python3
"""Quiet coherence lines (PS3RECOMP_COH_QUIET_LINES, docs/COH_QUIET_LINES.md) across the coherence suites.

Builds and runs, with the mode on (1, then 2; mode 2 runs as mode 1 where the host has no
process-wide barrier and says so):
  - runtime/spu/tests/test_spu_coh_quiet.c (rules, store/reservation, lost-reservation and
    wide/narrow races, with the test-only window delays);
  - test_spu_ppu_line_race.c and test_spu_ppu_read_snapshot_race.c (their quiet-line rounds run
    in every build; this is the same binary the workflow step runs);
  - test_spu_coh_version_paths.c with COHV_PATHS_QUIET (lines demoted between every step);
and reruns the Python suites that drive the PPU store, load and reservation paths with
PS3RECOMP_COH_VERSIONS=1 PS3RECOMP_COH_QUIET_LINES=1. tools/test_coh_quiet_mutants.py checks
that the races catch each broken rule.
"""
import os, subprocess, sys, tempfile
from pathlib import Path

if os.name == 'nt':
    print('SKIP: POSIX fixtures')
    raise SystemExit(0)

ROOT = Path(__file__).resolve().parents[1]
SPU = ROOT / 'runtime/spu'
UNITS = ['spu_drain', 'spu_lockstep', 'spu_coherency', 'spu_workload', 'spurs_policy', 'spurs_job',
         'spu_tsp_weak', 'spu_vm_pagemap', 'spurs_policy_blob_weak', 'spu_interp']
PY_SUITES = ['test_vm_fast_accessors.py', 'test_ppu_spu_line_reservation.py', 'test_ppu_store_fastpath.py',
             'test_spu_sdcrz.py', 'test_gcm_memory_to_memory.py']

def cc(out, sources, extra=()):
    cmd = [os.environ.get('CC', 'cc'), '-std=gnu17', '-O2', '-pthread', *extra, '-I', str(ROOT / 'include'),
           '-I', str(SPU), '-I', str(ROOT / 'runtime/platform'), '-o', str(out), *map(str, sources), '-lm']
    subprocess.run(cmd, check=True)
    return out

def run(cmd, env, name, failed):
    r = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=900)
    tail = [l for l in r.stdout.splitlines() if 'passed' in l or 'mode' in l][-4:]
    print(f'{name}: exit {r.returncode}; ' + ' | '.join(tail), flush=True)
    if r.returncode:
        print(r.stdout[-3000:], r.stderr[-3000:])
        failed.append(name)

def main():
    base = {k: v for k, v in os.environ.items() if not k.startswith(('PS3RECOMP_', 'SPU_', 'PPU_', 'SPURS_'))}
    failed = []
    with tempfile.TemporaryDirectory(prefix='coh-quiet-suites-') as tmp:
        tmp = Path(tmp)
        full = [SPU / f'{u}.c' for u in UNITS] + [ROOT / 'runtime/platform/win32_compat.c']
        quiet = cc(tmp / 'quiet', [SPU / 'tests/test_spu_coh_quiet.c', SPU / 'spu_coherency.c'], ['-DCOH_QUIET_TEST_DELAY'])
        line = cc(tmp / 'line', [SPU / 'tests/test_spu_ppu_line_race.c', *full])
        snap = cc(tmp / 'snap', [SPU / 'tests/test_spu_ppu_read_snapshot_race.c', *full])
        paths = cc(tmp / 'paths', [SPU / 'tests/test_spu_coh_version_paths.c', *full])
        run([str(quiet)], base, 'test_spu_coh_quiet', failed)
        run([str(line)], base, 'test_spu_ppu_line_race', failed)
        run([str(snap)], base, 'test_spu_ppu_read_snapshot_race', failed)
        for mode in ('1', '2'):
            run([str(paths)], dict(base, COHV_PATHS_QUIET=mode), f'test_spu_coh_version_paths quiet={mode}', failed)
    env = dict(base, PS3RECOMP_COH_VERSIONS='1', PS3RECOMP_COH_QUIET_LINES='1')
    for suite in PY_SUITES:
        print('---', suite, 'with PS3RECOMP_COH_VERSIONS=1 PS3RECOMP_COH_QUIET_LINES=1', flush=True)
        if subprocess.run([sys.executable, str(ROOT / 'tools' / suite)], env=env).returncode:
            failed.append(suite)
    if failed:
        raise SystemExit('FAIL with quiet coherence lines: ' + ', '.join(failed))
    print('PASS coherence suites with quiet coherence lines')

if __name__ == '__main__':
    main()
