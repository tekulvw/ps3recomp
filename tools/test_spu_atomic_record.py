#!/usr/bin/env python3
"""Synthetic real-channel atomic recorder checks; no game/service operations."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

def main():
    if os.name=='nt':
        print('SKIP: POSIX pthread fixture');return 0
    parser=argparse.ArgumentParser();parser.add_argument('--ubsan',action='store_true')
    parser.add_argument('--mode',choices=['off','basic','filter','bounds','wrap','concurrent','drop','stale','other-put','ex-zero'])
    args=parser.parse_args();root=Path(__file__).resolve().parents[1];spu=root/'runtime/spu'
    units=['spu_drain','spu_lockstep','spu_coherency','spu_workload','spurs_policy','spurs_job',
           'spu_tsp_weak','spu_vm_pagemap','spurs_policy_blob_weak','spu_interp']
    env={k:v for k,v in os.environ.items() if not k.startswith(('SPU_','SPURS_','PS3_SPU_',
         'PS3RECOMP_','PS3_TPROF','YDKJ_','LBP_','GH3_'))}
    with tempfile.TemporaryDirectory(prefix='spu-atomic-record-') as td:
        exe=Path(td)/'fixture'
        cmd=['cc','-std=gnu17','-O2','-UNDEBUG','-I'+str(root/'include'),'-I'+str(spu),
             '-I'+str(root/'runtime/platform'),str(spu/'tests/test_spu_atomic_record.c'),
             str(spu/'tests/test_spu_atomic_record_fallback.c'),*[str(spu/(u+'.c')) for u in units],
             str(root/'runtime/platform/win32_compat.c'),str(root/'runtime/diagnostics/job_io_recorder.c'),
             str(root/'runtime/diagnostics/critical_trace.c'),'-pthread','-lm','-o',str(exe)]
        if args.ubsan:cmd[1:1]=['-fsanitize=undefined','-fno-sanitize-recover=all']
        build=subprocess.run(cmd,capture_output=True,text=True,timeout=180)
        assert build.returncode==0,build.stdout+build.stderr
        signatures=[]
        for mode in ([args.mode] if args.mode else ['off','basic','filter','bounds','wrap','concurrent','drop','stale','other-put','ex-zero']):
            run=subprocess.run([str(exe),mode],env=env,capture_output=True,text=True,timeout=30)
            print(run.stdout, end='',flush=True)
            assert run.returncode==0,run.stdout+run.stderr
            signatures.extend(line for line in run.stdout.splitlines() if line.startswith('RECORD_GUEST'))
        if not args.mode:assert len(signatures)==2 and signatures[0]==signatures[1],signatures
    return 0

if __name__=='__main__':raise SystemExit(main())
