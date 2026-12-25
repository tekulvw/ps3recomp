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
           if not k.startswith(("PS3RECOMP_", "PS3_FTRACE", "GCM_", "MAG_", "RSX_", "TCONST_"))}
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

        if fixture != "test_gcm_release_after_fetch":
            continue
        for mode in ("off", "hold", "copy"):
            trace = Path(tmp) / (mode + ".trace")
            cfg = dict(env, PS3_FTRACE=f"0:60:{trace}", PS3_FTRACE_CAP="65536")
            if mode != "off":
                cfg["PS3_FTRACE_RELEASE"] = "1"
            if mode == "copy":
                cfg["PS3RECOMP_GCM_RELEASE_COPY"] = "1"
            subprocess.run([str(out), mode], check=True, timeout=60, env=cfg)
            lines = trace.read_text().splitlines()
            assert " dropped=0 " in lines[0]
            events = {}
            for row in lines:
                if not row[0].isdigit():
                    continue
                kind, serial, a, b, start, end = row.split()
                if 18 <= int(kind) <= 21:
                    assert start == end
                    events.setdefault(int(serial), []).append((int(kind), int(a, 16), int(b, 16), float(start)))
            if mode == "off":
                assert not events
                continue
            reasons = set()
            for records in events.values():
                kinds = [r[0] for r in records]
                assert kinds in ([18, 19, 20, 21], [18, 20, 21]), records
                assert [r[3] for r in records] == sorted(r[3] for r in records)
                assert records[-1][1] == records[0][1] & ~127
                reasons.add(records[-2][1])
            assert {0, 1, 2, 3, 4} <= reasons, reasons
            for serial in range(1, 9):
                records = events[serial]
                assert records[-2][1] == ((6 if serial <= 4 else 7) if mode == "copy"
                                           else (1 if serial <= 4 else 4))
                assert records[-1][2] == (serial not in (2, 6))
            if mode == "copy":
                assert events[9][-2][1] == 4  # moving PUT forced ordinary pass end
            assert (mode == "copy") == bool({6, 7} & reasons)
            print(f"PASS {mode} release timeline, {len(events)} serials")

        if "--mutants" in sys.argv:
            # Compile isolated copies. Require a specific failed invariant,
            # never a compile failure, timeout or arbitrary nonzero exit.
            video = ROOT / "libs/video"
            src = (video / "cellGcmSys.c").read_text()
            harness = Path(tmp) / "recycle.c"
            harness.write_text((video / f"tests/{fixture}.c").read_text().replace(
                '#include "../cellGcmSys.c"', '#include "cellGcmSys.c"'))
            for name, before, after, evidence in (
                ("unsafe-early", "                s_release_copy_pending = 0;",
                 "                s_release_copy_pending = 0; gcm_release_hold_flush(PS3_FT_DIRECT);",
                 "publications==4 && replayed==34"),
                ("guest-reread", "rsx_draw_engine_method_at(m, words[k], base + k * 4u);",
                 "rsx_draw_engine_method_at(m, vm_read32(base + k * 4u), base + k * 4u);",
                 "v==0x20000000u+4*replayed"),
            ):
                assert src.count(before) == 1
                (Path(tmp) / "cellGcmSys.c").write_text(src.replace(before, after))
                bad = cmd.copy()
                bad[bad.index(str(video / f"tests/{fixture}.c"))] = str(harness)
                bad.extend(["-I", str(video)])
                subprocess.run(bad, check=True, timeout=300)
                run = subprocess.run([str(out), "copy"], timeout=30, capture_output=True,
                                     text=True, env=dict(env, PS3RECOMP_GCM_RELEASE_COPY="1"))
                assert run.returncode and evidence in run.stderr, (name, run.returncode, run.stderr)
                print(f"PASS caught {name} at {evidence}")
