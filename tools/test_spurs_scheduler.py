#!/usr/bin/env python3
"""Real bounded SPURS scheduling with manufactured policy modules only."""
import os, platform, subprocess, sys, tempfile
from pathlib import Path
if os.name == 'nt':
    print('SKIP: POSIX fixture'); raise SystemExit(0)
r=Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix='spurs-scheduler-') as tmp:
    out=Path(tmp)/'test'
    units=['spu_channels','spu_drain','spu_lockstep','spu_coherency','spu_workload',
           'spurs_policy','spurs_job','spu_tsp_weak','spu_vm_pagemap',
           'spurs_policy_blob_weak','spu_interp']
    subprocess.run([os.environ.get('CC','cc'),'-std=gnu17','-O1','-UNDEBUG',
        '-ffunction-sections','-fdata-sections',
        '-Wl,-dead_strip' if platform.system()=='Darwin' else '-Wl,--gc-sections',
        '-I'+str(r/'include'),'-I'+str(r/'runtime/spu'),'-I'+str(r/'runtime/platform'),
        str(r/'tests/test_spurs_scheduler.c'),
        str(r/'libs/spurs/spurs_taskset.c'),
        *[str(r/'runtime/spu'/f'{u}.c') for u in units],
        str(r/'runtime/platform/win32_compat.c'),str(r/'runtime/diagnostics/job_io_recorder.c'),'-pthread','-lm','-o',str(out)],check=True)
    if "--release-trace" not in sys.argv:
        subprocess.run([str(out)],check=True,timeout=15)
    trace = Path(tmp) / "scheduler.trace"
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("SPU_", "SPURS_", "PS3_", "PS3RECOMP_"))}
    env.update(PS3_FTRACE=f"0:60:{trace}", PS3_FTRACE_RELEASE="1", PS3_FTRACE_CAP="65536")
    subprocess.run([str(out), "--release-trace"], env=env, check=True, timeout=15)
    lines = trace.read_text().splitlines()
    assert " dropped=0 " in lines[0]
    events = [(int(k), int(w), int(a, 16), int(b, 16), float(t))
              for k, w, a, b, t, _ in (line.split() for line in lines if line[0].isdigit())]
    assert {b for k, w, a, b, t in events if k == 22 and a == 0x2000} == {0, 1}
    passes = {a: t for k, w, a, b, t in events if k == 23 and w == 0}
    assert any(k == 23 and b == 2 for k, w, a, b, t in events)
    dispatch = [e for e in events if e[0] == 24]
    enter = [e for e in events if e[0] == 25]
    assert [e[2] for e in dispatch] == [6, 4] and len(enter) == 2
    for d, e in zip(dispatch, enter):
        assert d[1:4] == e[1:4] and passes[d[3]] <= d[4] <= e[4]
        assert any(k == 4 and lane == e[1] and wid == e[2] and t == e[4]
                   for k, lane, _, wid, t in events)
    print("PASS SPURS request, timed pass, dispatch and policy entry timeline")
