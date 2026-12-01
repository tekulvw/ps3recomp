#!/usr/bin/env python3
"""Run release-after-fetch and semaphore acquire regressions on the real FIFO walker."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

if os.name == "nt":
    print("SKIP: GCM FIFO release-after-fetch fixture requires POSIX mmap/linker support")
    raise SystemExit(0)

ROOT = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="gcm-release-fetch-") as tmp:
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("PS3RECOMP_", "GCM_", "MAG_"))}
    for fixture, cases in (("test_gcm_release_after_fetch", [()]),
                           ("test_gcm_sema_acquire_lifetime", [(), ("disabled",), ("unbounded",)])):
        out = Path(tmp) / fixture
        cmd = [os.environ.get("CC", "cc"), "-std=gnu17", "-O1", "-UNDEBUG",
               "-ffunction-sections", "-fdata-sections", "-I", str(ROOT / "include"),
               str(ROOT / f"libs/video/tests/{fixture}.c"),
               "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections",
               str(ROOT / "libs/video/tests/gcm_deferred_fixture_stubs.c"), str(ROOT / "libs/video/rsx_fifo_busy.c"),
               "-pthread", "-lm", "-o", str(out)]
        subprocess.run(cmd, check=True, timeout=300)
        for args in cases:
            subprocess.run([str(out), *args], check=True, timeout=60, env=env)
