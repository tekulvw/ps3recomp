#!/usr/bin/env python3
"""Compile and run the production read-only GCM try-snapshot API."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import shutil

ROOT = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="gcm-read-snapshot-") as tmp:
    out = Path(tmp) / "test"
    compiler=shutil.which(os.environ.get('CC','clang-cl' if os.name=='nt' else 'cc'))
    if not compiler: raise SystemExit('C compiler required')
    if os.name=='nt':
        out=out.with_suffix('.exe')
        cmd=[compiler,'/nologo','/std:c17','/O1','/Gy','/Gw','/MT','/W0','/UNDEBUG',
             '/D_CRT_SECURE_NO_WARNINGS','/D_CRT_NONSTDC_NO_DEPRECATE','/I'+str(ROOT/'include'),
             str(ROOT/'libs/video/tests/test_gcm_read_snapshot.c'),
             str(ROOT/'libs/video/tests/gcm_deferred_fixture_stubs.c'),str(ROOT/'libs/video/rsx_fifo_busy.c'),
             '/Fo'+tmp+'\\','/Fe'+str(out),'/link','/OPT:REF']
    else:
        cmd = [compiler, "-std=gnu17", "-O1", "-UNDEBUG",
           "-ffunction-sections", "-fdata-sections", "-I", str(ROOT / "include"),
           str(ROOT / "libs/video/tests/test_gcm_read_snapshot.c"),
           "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections",
           str(ROOT / "libs/video/tests/gcm_deferred_fixture_stubs.c"),str(ROOT / "libs/video/rsx_fifo_busy.c"),
           "-pthread", "-lm", "-o", str(out)]
    subprocess.run(cmd, check=True, timeout=300)

    subprocess.run([str(out)],check=True,timeout=10)
