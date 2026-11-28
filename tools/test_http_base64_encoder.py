#!/usr/bin/env python3
"""Synthetic console Base64 ABI and firmware-correct HLE export registration."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent


def main():
    cc = shutil.which(os.environ.get("CC", "cc")) or shutil.which("clang") or shutil.which("gcc")
    if not cc:
        print("FAIL: no C compiler" if os.environ.get("CI") else "SKIP: no C compiler")
        return 1 if os.environ.get("CI") else 0
    with tempfile.TemporaryDirectory() as temporary:
        exe = Path(temporary) / "base64"
        subprocess.run([cc, "-std=gnu17", "-I", str(ROOT / "include"),
                        str(ROOT / "libs/network/tests/test_http_base64_encoder.c"),
                        "-o", str(exe)], check=True, timeout=60)
        subprocess.run([str(exe)], check=True, timeout=10)
        generated = Path(temporary) / "nids.cpp"
        subprocess.run([sys.executable, str(ROOT / "tools/gen_hle_nids.py"),
                        "--out", str(generated), "cellHttpUtil"], check=True, timeout=30)
        assert 'ps3_hle_register(0x83FAA354u, "cellHttpUtilBase64Encoder", (void*)cellHttpUtilBase64Encoder);' in generated.read_text()
        print("PASS: 0x83FAA354 resolves to the actual three-argument encoder")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
