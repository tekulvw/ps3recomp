#!/usr/bin/env python3
"""Synthetic console ParseUri query/fill ABI, canaries and real HTTP consumer."""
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
        exe=Path(td)/'parse_uri'
        subprocess.run([cc,'-std=gnu17','-I',str(ROOT/'include'),
                        str(ROOT/'libs/network/tests/test_http_parse_uri.c'),'-o',str(exe)],check=True,timeout=60)
        subprocess.run([str(exe)],check=True,timeout=10)
        out=Path(td)/'nids.cpp'
        subprocess.run([sys.executable,str(ROOT/'tools/gen_hle_nids.py'),'--out',str(out),'cellHttpUtil'],check=True,timeout=30)
        assert 'ps3_hle_register(0x32FAAF58u, "cellHttpUtilParseUri", (void*)cellHttpUtilParseUri);' in out.read_text()
        assert 'ps3_http_util_parse_uri_inline' not in out.read_text()
    return 0
if __name__=='__main__':
    raise SystemExit(main())
