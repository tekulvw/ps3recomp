#!/usr/bin/env python3
"""GCM_SEMA_ACQUIRE_LABELS, GCM_SEMA_KICK and GCM_SEMA_STATS on the real FIFO walker
(libs/video/tests/test_gcm_sema_scope_kick.c; docs/GCM_SEMAPHORE_ACQUIRE.md).
Synthetic command words only."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

if os.name == "nt":
    print("SKIP: the GCM walker fixture uses POSIX mmap and linking")
    raise SystemExit(0)

ROOT = Path(__file__).resolve().parents[1]
BASE = {k: v for k, v in os.environ.items() if not k.startswith(("PS3RECOMP_", "GCM_", "MAG_"))}
CASES = [
    ("scope", {"GCM_SEMA_ACQUIRE": "1", "GCM_SEMA_ACQUIRE_MS": "100",
               "GCM_SEMA_ACQUIRE_LABELS": "0x930, zz,0x9A0"}),
    ("kick", {"GCM_SEMA_ACQUIRE": "1", "GCM_SEMA_ACQUIRE_MS": "100", "GCM_SEMA_KICK": "1"}),
    ("off", {"GCM_SEMA_ACQUIRE": "1", "GCM_SEMA_ACQUIRE_MS": "100"}),
    ("kick-without-acquire", {"GCM_SEMA_KICK": "1"}),
    ("stats", {"GCM_SEMA_ACQUIRE": "1", "GCM_SEMA_ACQUIRE_MS": "100", "GCM_SEMA_ACQUIRE_LABELS": "0x930",
               "GCM_SEMA_STATS": "1"}),
]

with tempfile.TemporaryDirectory(prefix="gcm-sema-scope-kick-") as tmp:
    out = Path(tmp) / "test"
    subprocess.run([os.environ.get("CC", "cc"), "-std=gnu17", "-O1", "-UNDEBUG",
                    "-ffunction-sections", "-fdata-sections", "-I", str(ROOT / "include"),
                    str(ROOT / "libs/video/tests/test_gcm_sema_scope_kick.c"),
                    str(ROOT / "libs/video/tests/gcm_deferred_fixture_stubs.c"),
                    str(ROOT / "libs/video/rsx_fifo_busy.c"), str(ROOT / "runtime/platform/win32_compat.c"),
                    "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections",
                    "-pthread", "-lm", "-o", str(out)], check=True, timeout=300)
    fails = 0
    for case, env in CASES:
        r = subprocess.run([str(out), case], env=dict(BASE, **env), capture_output=True, text=True, timeout=60)
        print(r.stdout.strip())
        problems = []
        if r.returncode:
            problems.append(f"exit {r.returncode}")
        if case == "scope" and "1 entry not understood" not in r.stderr:
            problems.append("the bad list entry was not reported")
        if case == "scope" and "held label offset 0x9A0" not in r.stderr:
            problems.append("the held labels were not listed")
        if case == "kick-without-acquire" and "act only with GCM_SEMA_ACQUIRE=1" not in r.stderr:
            problems.append("the inert switch was not reported")
        if case == "stats":
            lines = [l for l in r.stderr.splitlines() if l.startswith("[SEMA stats]")]
            if len(lines) != 1:
                problems.append(f"{len(lines)} stats lines, expected 1")
            else:
                line = lines[0]
                want = [r"off=0x930: at_once=1 unscoped=0 satisfied=1 timed_out=1 held_ms=153\.0 max_ms=150\.0",
                        r"off=0x940: at_once=0 unscoped=1 satisfied=0 timed_out=0 held_ms=0\.0 max_ms=0\.0",
                        r"kicks=0 self_kicks=0"]
                problems += [f"stats line lacks /{w}/: {line}" for w in want if not re.search(w, line)]
        if problems:
            fails += 1
            print(f"FAIL {case}: " + "; ".join(problems))
            print(r.stderr[-3000:])
    if fails:
        raise SystemExit(f"test_gcm_sema_scope_kick: {fails} case(s) failed")
    print("test_gcm_sema_scope_kick: PASS")
