#!/usr/bin/env python3
"""Micro-benchmark of the native WWS job manager's per-job cost.

Builds tests/bench_wwsjm_jobs.c (the real SPURS kernel, workers, policy runner,
MFC engine and native job manager, with a manufactured list of geometry-shaped
jobs that a stand-in native payload handler completes) and runs it under each
job-path switch (runtime/spu/spurs_latency.h), on 1 and 5 lanes, with short
runs (9 jobs a dispatch, as MAG's lists average) and long ones. Prints jobs/s
and, from the latency statistics every arm runs with, the policy-module busy
time per job (worker time inside the manager, waits for a dispatch excluded).
POSIX only; compare arms on one machine.

The runtime switches mag-recomp compiles in (MFC fast path, coherence
versions, dispatch caches) are set for every arm, as in the game.

  python3 tools/bench_wwsjm_jobs.py [--rounds 1]
"""
import argparse
import os
import platform
import re
import subprocess
import tempfile
from pathlib import Path

if os.name == 'nt':
    print('SKIP: POSIX benchmark')
    raise SystemExit(0)

ROOT = Path(__file__).resolve().parents[1]
SPU = ROOT / 'runtime/spu'
UNITS = ['spu_channels', 'spu_drain', 'spu_lockstep', 'spu_coherency', 'spu_workload', 'spurs_policy',
         'spurs_job', 'spu_tsp_weak', 'spu_vm_pagemap', 'spurs_policy_blob_weak', 'spu_interp']
GAME = {'PS3RECOMP_SPURS_NATIVE_PM': '1', 'SPU_DISPATCH_CACHE': '1', 'SPU_MFC_LOOKUP_CACHE': '1',
        'PS3RECOMP_COH_VERSIONS': '1', 'PS3RECOMP_MFC_FAST': '1', 'PS3RECOMP_SPU_CHANNEL_INLINE': '1',
        'PS3RECOMP_SPU_IB_FAST': '1', 'PS3RECOMP_PPU_STORE_FASTPATH': '1', 'SPU_REGION_FRAMED': '1'}
ARMS = [
    ('baseline', {}),
    ('ready skip', {'SPURS_READY_SKIP_SAME': '1'}),
    ('ready skip + kick if sleeping', {'SPURS_READY_SKIP_SAME': '1', 'SPURS_KICK_IF_SLEEPING': '1'}),
    ('module keep', {'SPURS_MODULE_KEEP': '1'}),
    ('job fast (all three)', {'SPURS_JOB_FAST': '1'}),
]
SHAPES = [('1 lane, 9 jobs/run', '1', '9', '20000'), ('5 lanes, 9 jobs/run', '5', '9', '20000'),
          ('1 lane, long runs', '1', '2000', '50'), ('5 lanes, long runs', '5', '2000', '50')]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--rounds', type=int, default=1)
    a = ap.parse_args()
    base = {k: v for k, v in os.environ.items() if not k.startswith(('SPU_', 'SPURS_', 'PS3_', 'PS3RECOMP_'))}
    with tempfile.TemporaryDirectory(prefix='bench-wwsjm-jobs-') as tmp:
        exe = Path(tmp) / 'bench'
        subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-O2', '-UNDEBUG', '-w',
                        '-ffunction-sections', '-fdata-sections',
                        '-Wl,-dead_strip' if platform.system() == 'Darwin' else '-Wl,--gc-sections',
                        '-I' + str(ROOT / 'include'), '-I' + str(SPU), '-I' + str(ROOT / 'libs/spurs'),
                        '-I' + str(ROOT / 'runtime/platform'), str(ROOT / 'tests/bench_wwsjm_jobs.c'),
                        str(ROOT / 'libs/spurs/spurs_taskset.c'), *[str(SPU / f'{u}.c') for u in UNITS],
                        str(ROOT / 'runtime/platform/win32_compat.c'),
                        str(ROOT / 'runtime/diagnostics/job_io_recorder.c'), '-pthread', '-lm', '-o', str(exe)],
                       check=True)
        print(f'host={platform.platform()}')
        print(f'{"arm":32s} ' + ' '.join(f'{s[0]:>22s}' for s in SHAPES) + '   (busy ns per job / wall lane ns per job)')
        for _ in range(a.rounds):
            for name, env in ARMS:
                cells = []
                for _, lanes, jobs, batches in SHAPES:
                    r = subprocess.run([str(exe), lanes, jobs, batches],
                                       env=dict(base, **GAME, **env, SPURS_JOB_LATENCY_STATS='3600'),
                                       capture_output=True, text=True, timeout=300)
                    m = re.search(r'lane_ns_per_job=(\d+)', r.stdout)
                    pm = re.search(r'pm-run\s+us n=\d+ .*total_ms=([0-9.]+)', r.stderr)
                    n = re.search(r' jobs=(\d+)', r.stdout)
                    if r.returncode != 0 or not m or not pm or not n:
                        raise SystemExit(f'{name} {lanes}/{jobs}: rc={r.returncode}\n{r.stdout}\n{r.stderr[-2000:]}')
                    cells.append(f'{float(pm.group(1)) * 1e6 / int(n.group(1)):.0f} / {m.group(1)}')
                print(f'{name:32s} ' + ' '.join(f'{c:>22s}' for c in cells))


if __name__ == '__main__':
    main()
