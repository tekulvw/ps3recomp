#!/usr/bin/env python3
"""Synthetic RUDP library checks: generated NIDs and the no-transport behaviour.

The registration check runs everywhere; the C fixture needs a POSIX C toolchain.
No original content or game runs.
"""
from pathlib import Path
import os, subprocess, sys, tempfile
r = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="rudp-library-") as d:
    p = Path(d); gen = p/"nids.cpp"
    subprocess.run([sys.executable, str(r/"tools/gen_hle_nids.py"), "cellRudp", "--out", str(gen)], check=True, timeout=60)
    text = gen.read_text()
    for nid, name in [("0x6C0CFF03u", "cellRudpEnableInternalIOThread"), ("0x7ED95E60u", "cellRudpSetEventHandler"),
                      ("0x63F63545u", "cellRudpInit"), ("0x7DADC739u", "cellRudpCreateContext")]:
        assert f'ps3_hle_register({nid}, "{name}"' in text, name
    if os.name == "nt":
        print("SKIP: RUDP C fixture needs a POSIX C toolchain; registrations checked")
        raise SystemExit(0)
    exe = p/"fixture"
    subprocess.run([os.environ.get("CC", "cc"), "-std=gnu17", "-Wall", "-Wextra", "-Werror", "-UNDEBUG", "-I"+str(r/"include"),
                    str(r/"libs/network/tests/test_rudp_library.c"), "-o", str(exe)], check=True, timeout=60)
    subprocess.run([str(exe)], check=True, timeout=10)
print("RUDP library: registrations and no-transport behaviour PASS")
