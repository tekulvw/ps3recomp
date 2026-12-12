#!/usr/bin/env python3
"""Micro-benchmark of the SPURS request -> done -> PPU-notices round trip.

Builds tests/bench_spurs_wake.c (the real SPURS kernel, workers and policy
runner with a manufactured policy module) and runs it under each SPURS latency
switch (runtime/spu/spurs_latency.h), printing the round-trip percentiles and
the CPU time each arm burned. POSIX only; numbers are host-specific, compare
arms on one machine.

  python3 tools/bench_spurs_wake.py [--iters 2000] [--think 50:1000] [--poll-us 10] [--rounds 3]
"""
import argparse
import os
import platform
import resource
import subprocess
import tempfile
from pathlib import Path

if os.name == 'nt':
    print('SKIP: POSIX benchmark')
    raise SystemExit(0)

ROOT = Path(__file__).resolve().parents[1]
UNITS = ['spu_channels', 'spu_drain', 'spu_lockstep', 'spu_coherency', 'spu_workload', 'spurs_policy',
         'spurs_job', 'spu_tsp_weak', 'spu_vm_pagemap', 'spurs_policy_blob_weak', 'spu_interp']
ARMS = [
    ('baseline', {}),
    ('self-dispatch', {'SPURS_SELF_DISPATCH': '1'}),
    ('spin 200us', {'SPURS_WORKER_SPIN_US': '200'}),
    ('spin 1000us', {'SPURS_WORKER_SPIN_US': '1000'}),
    ('spin while PPU polls', {'SPURS_WORKER_SPIN_PPU': '1'}),
    ('spin 200us + PPU', {'SPURS_WORKER_SPIN_US': '200', 'SPURS_WORKER_SPIN_PPU': '1'}),
    ('poll wake', {'SPURS_POLL_WAKE': '1'}),
    ('spin 200us + PPU + poll wake', {'SPURS_WORKER_SPIN_US': '200', 'SPURS_WORKER_SPIN_PPU': '1',
                                      'SPURS_POLL_WAKE': '1'}),
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--iters', type=int, default=2000)
    ap.add_argument('--think', default='50:1000', help='PPU work between requests, min:max microseconds')
    ap.add_argument('--poll-us', type=int, default=10)
    ap.add_argument('--rounds', type=int, default=1)
    ap.add_argument('--stats', action='store_true', help='also print the [spurs-lat] block of each run')
    a = ap.parse_args()
    lo, hi = a.think.split(':')
    base = {k: v for k, v in os.environ.items() if not k.startswith(('SPU_', 'SPURS_', 'PS3_', 'PS3RECOMP_'))}
    with tempfile.TemporaryDirectory(prefix='bench-spurs-wake-') as tmp:
        exe = Path(tmp) / 'bench'
        subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-O2', '-UNDEBUG', '-w',
                        '-ffunction-sections', '-fdata-sections',
                        '-Wl,-dead_strip' if platform.system() == 'Darwin' else '-Wl,--gc-sections',
                        '-I' + str(ROOT / 'include'), '-I' + str(ROOT / 'runtime/spu'),
                        '-I' + str(ROOT / 'runtime/platform'), str(ROOT / 'tests/bench_spurs_wake.c'),
                        str(ROOT / 'libs/spurs/spurs_taskset.c'),
                        *[str(ROOT / 'runtime/spu' / f'{u}.c') for u in UNITS],
                        str(ROOT / 'runtime/platform/win32_compat.c'),
                        str(ROOT / 'runtime/diagnostics/job_io_recorder.c'), '-pthread', '-lm', '-o', str(exe)],
                       check=True)
        print(f'iters={a.iters} think={a.think}us poll={a.poll_us}us host={platform.platform()}')
        print(f'{"arm":32s} {"mean":>7s} {"p50":>7s} {"p90":>7s} {"p99":>8s} {"max":>8s} {"cpu_s":>6s} {"wall_s":>6s}')
        for rnd in range(a.rounds):
            for name, env in ARMS:
                e = dict(base, **env)
                if a.stats:
                    e['SPURS_JOB_LATENCY_STATS'] = '3600'
                before = resource.getrusage(resource.RUSAGE_CHILDREN)
                r = subprocess.run([str(exe), str(a.iters), lo, hi, str(a.poll_us)], env=e, capture_output=True,
                                   text=True, timeout=600)
                after = resource.getrusage(resource.RUSAGE_CHILDREN)
                cpu = (after.ru_utime - before.ru_utime) + (after.ru_stime - before.ru_stime)
                line = [l for l in r.stdout.splitlines() if l.startswith('result ')]
                if r.returncode != 0 or not line:
                    raise SystemExit(f'{name}: rc={r.returncode}\n{r.stdout}\n{r.stderr[-2000:]}')
                f = dict(x.split('=', 1) for x in line[0].split()[1:])
                print(f'{name:32s} {f["mean_us"]:>7s} {f["p50_us"]:>7s} {f["p90_us"]:>7s} {f["p99_us"]:>8s} '
                      f'{f["max_us"]:>8s} {cpu:6.2f} {f["wall_s"]:>6s}')
                if a.stats:
                    for l in r.stderr.splitlines():
                        if l.startswith('[spurs-lat]'):
                            print('   ', l)


if __name__ == '__main__':
    main()
