#!/usr/bin/env python3
"""Exercise the real scheduler, channel job boundaries and delayed trace I/O."""
import os
import platform
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[1]
win = os.name == 'nt'
with tempfile.TemporaryDirectory(prefix='spurs-return-') as tmp:
    out = Path(tmp) / ('test.exe' if win else 'test')
    channel = Path(tmp) / 'channels.c'
    channel.write_text('#include "spu_channels.c"\n'
                       'void test_job_start(spu_context* c, int i) { spu_ft_job_begin(c, i); }\n')
    units = ['spu_drain', 'spu_lockstep', 'spu_coherency', 'spu_workload', 'spurs_policy',
             'spurs_job', 'spu_tsp_weak', 'spu_vm_pagemap', 'spurs_policy_blob_weak', 'spu_interp']
    cc = os.environ.get('CC', 'cc')
    target = subprocess.check_output([cc, '-dumpmachine'], text=True) if win else ''
    flags = (['-fuse-ld=lld', '-Wl,/opt:ref'] if 'msvc' in target else
             ['-Wl,--gc-sections', '-lm'] if win else
             ['-pthread', '-lm', '-Wl,-dead_strip' if platform.system() == 'Darwin' else '-Wl,--gc-sections'])
    subprocess.run([cc, '-std=gnu17', '-O1', '-UNDEBUG',
                    '-ffunction-sections', '-fdata-sections', '-Iinclude', '-Iruntime/spu', '-Iruntime/platform',
                    '-include', 'tests/test_ftrace_slow.h', 'tests/test_spurs_return.c', str(channel),
                    'libs/spurs/spurs_taskset.c', *[f'runtime/spu/{u}.c' for u in units],
                    'runtime/platform/win32_compat.c', 'runtime/diagnostics/job_io_recorder.c',
                    *flags, '-o', str(out)], cwd=root, check=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith(('PS3_FTRACE', 'PS3RECOMP_SPURS_'))}
    for mode in ('off', 'return', 'next', 'early'):
        trace = Path(tmp) / mode
        case = env.copy()
        if mode != 'off':
            secs = 60 if mode == 'early' else 0.1
            case.update(PS3_FTRACE=f'0:{secs}:{trace}', PS3_FTRACE_CAP='128')
        run = subprocess.run([str(out), mode], env=case, capture_output=True, text=True, timeout=5)
        print(run.stdout.strip(), flush=True)
        assert run.returncode == 0, (mode, run.stderr)
        if mode == 'off':
            assert '[ftrace]' not in run.stderr
            continue
        assert run.stderr.count('[ftrace] wrote ') == 1, run.stderr
        lines = trace.read_text().splitlines()
        spans = [line.split() for line in lines if line[0].isdigit()]
        assert f' spans={len(spans)} ' in lines[0] and all(len(s) == 6 for s in spans)
        assert any(s[:4] == ['4', '1', '2', '3'] for s in spans)
        assert any(s[:4] == ['2', '1', '1', '4'] for s in spans)

    key = 'PS3RECOMP_SPURS_RETURN_DELAY'
    for value in (None, '1:30000:2', '16:1:2', '1:0:2', '1:5:0', '1:5:2x', '1:5', '-1:2:3',
                  '1:4294967296:2', '1:5: 2', '1::2', '1:5:2:'):
        enabled = value == '1:30000:2'
        case = env.copy()
        if value is not None:
            case[key] = value
        run = subprocess.run([str(out), 'delay' if enabled else 'disabled'], env=case,
                             capture_output=True, text=True, timeout=5)
        assert run.returncode == 0, (value, run.stdout, run.stderr)
        log = [line for line in run.stderr.splitlines() if line.startswith('[spurs-return-delay]')]
        if enabled:
            assert log == ['[spurs-return-delay] on wid=1 us=30000 every=2',
                           '[spurs-return-delay] delays=2'], log
            print(*[line for line in run.stdout.splitlines() if line.startswith('delayed')], sep='\n')
        elif value is None:
            assert not log, log
        else:
            assert len(log) == 1 and 'malformed' in log[0], log
    print('PASS: return delay off, selective, unlocked, malformed and exit totals')
