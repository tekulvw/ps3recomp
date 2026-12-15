#!/usr/bin/env python3
"""Compile and run runtime/syscalls/tests/test_usleep_tsc.c: the USLEEP_TSC
deadline arithmetic on synthetic clocks, and on x86-64 a live TSC wait checked
against the reference clock (QPC on Windows). Prints the per-reading cost of
both clocks."""
import os
import shutil
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "runtime/syscalls/tests/test_usleep_tsc.c"


def main():
    compiler = shutil.which(os.environ.get("CC", "clang-cl" if os.name == "nt" else "cc"))
    if not compiler:
        if os.environ.get("CI"):
            raise SystemExit("FAIL: no C compiler found")
        print("SKIP: no C compiler")
        return
    with tempfile.TemporaryDirectory(prefix="usleep-tsc-") as tmp:
        out = Path(tmp) / ("test.exe" if os.name == "nt" else "test")
        if os.name == "nt":
            cmd = [compiler, "/nologo", "/O2", "/MT", "/W3", "/D_CRT_SECURE_NO_WARNINGS",
                   "/I" + str(ROOT / "runtime/syscalls"), str(SRC), "/Fo" + tmp + "\\", "/Fe" + str(out)]
        else:
            cmd = [compiler, "-std=c11", "-O2", "-I", str(ROOT / "runtime/syscalls"), str(SRC), "-lm", "-o", str(out)]
        subprocess.run(cmd, check=True, timeout=300)
        subprocess.run([str(out)], check=True, timeout=120)
        subprocess.run([str(out), "bench"], check=True, timeout=120)


if __name__ == "__main__":
    main()
