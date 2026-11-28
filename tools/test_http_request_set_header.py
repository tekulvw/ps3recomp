#!/usr/bin/env python3
"""Actual two-argument console header ABI and transaction storage, no network."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
ROOT=Path(__file__).resolve().parent.parent

def main():
    cc=shutil.which(os.environ.get('CC','cc')) or shutil.which('clang') or shutil.which('gcc')
    if not cc:
        print('FAIL: no C compiler' if os.environ.get('CI') else 'SKIP: no C compiler')
        return 1 if os.environ.get('CI') else 0
    with tempfile.TemporaryDirectory() as td:
        exe=Path(td)/'set_header'
        command=[cc,'-std=gnu17','-I'+str(ROOT/'include'),str(ROOT/'libs/network/tests/test_http_request_set_header.c'),'-o',str(exe)]
        if os.name=='nt':command+=['-lws2_32']
        subprocess.run(command,check=True,timeout=60)
        for mode in ('0','1'):
            result=subprocess.run([str(exe)],capture_output=True,text=True,env=dict(os.environ,PS3RECOMP_HTTP_CAPTURE_ONLY=mode),timeout=10)
            assert result.returncode==0,result.stdout+result.stderr
            assert 'X-Synthetic' not in result.stdout+result.stderr
            assert 'SyntheticValue' not in result.stdout+result.stderr
            print(result.stdout,end='')
        generated=Path(td)/'nids.cpp'
        subprocess.run([sys.executable,str(ROOT/'tools/gen_hle_nids.py'),'--out',str(generated),'cellHttp'],check=True,timeout=30)
        assert 'ps3_hle_register(0x54F2A4DEu, "cellHttpRequestSetHeader", (void*)cellHttpRequestSetHeader);' in generated.read_text()
    return 0
if __name__=='__main__':raise SystemExit(main())
