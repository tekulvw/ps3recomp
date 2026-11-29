#!/usr/bin/env python3
"""Actual-MFC single-copy GETLLAR regression with a paused real PUTLLC."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

if os.name == 'nt':
    print('SKIP: bounded POSIX-thread fixture')
    raise SystemExit(0)
root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser()
parser.add_argument('--ubsan', action='store_true')
args = parser.parse_args()
spu = root / 'runtime/spu'
env = {k: v for k, v in os.environ.items() if not k.startswith(
    ('SPU_', 'SPURS_', 'PS3RECOMP_', 'PS3_', 'PPU_', 'YDKJ_', 'GH3_', 'LBP_'))}
common = ['spu_drain.c', 'spu_lockstep.c', 'spu_coherency.c', 'spu_workload.c',
          'spurs_policy.c', 'spurs_job.c', 'spu_tsp_weak.c', 'spu_vm_pagemap.c',
          'spurs_policy_blob_weak.c', 'spu_interp.c']
with tempfile.TemporaryDirectory(prefix='fast-getllar-publication-') as td:
    binary = Path(td) / 'fixture'
    build = [os.environ.get('CC', 'cc'), '-std=gnu17', '-O1', '-fno-common',
             '-UNDEBUG', '-pthread', '-I' + str(root / 'include'), '-I' + str(spu),
             '-I' + str(root / 'runtime/platform'),
             str(spu / 'tests/test_spu_fast_getllar_publication.c'),
             *[str(spu / name) for name in common],
             str(root / 'runtime/platform/win32_compat.c'), '-lm', '-o', str(binary)]
    if args.ubsan:
        build[1:1] = ['-fsanitize=undefined', '-fno-sanitize-recover=all']
    subprocess.run(build, check=True, timeout=60)
    # Cold registration is the positive control: actual lock ownership keeps
    # the reader out of a deliberately incomplete real PUTLLC publication.
    cold = subprocess.run([str(binary), 'cold'], env=env, text=True,
                          capture_output=True, timeout=10)
    print(cold.stdout, end='')
    assert cold.returncode == 0, cold.stderr
    warm = subprocess.run([str(binary)], env=env, text=True,
                          capture_output=True, timeout=10)
    print(warm.stdout, end='')
    if warm.stderr:
        print(warm.stderr, end='')
    assert warm.returncode == 0, 'GETLLAR must return one complete128-byte version'
