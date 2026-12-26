#!/usr/bin/env python3
"""Exercise the real Vulkan window code with fake SDL events and Vulkan calls.
Needs only headers (PS3RECOMP_VULKAN_INCLUDE_DIR and PS3RECOMP_SDL2_INCLUDE_DIR if outside the
compiler's search path), a POSIX C compiler and a dead-stripping linker.
Add --long for a real 32.5 s blocked present with paced flips."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    if os.name == "nt":
        print("SKIP: the fake window uses the SDL path")
        return
    cc = [os.environ.get("CC", "cc"), "-std=gnu17", "-Iinclude", "-Ilibs/video"]
    for name in ("PS3RECOMP_VULKAN_INCLUDE_DIR", "PS3RECOMP_SDL2_INCLUDE_DIR"):
        if os.environ.get(name):
            cc.append("-I" + os.environ[name])
    if subprocess.run(cc + ["-E", "-x", "c", "-"], cwd=ROOT, text=True,
                      input="#include <vulkan/vulkan.h>\n#include <SDL2/SDL_vulkan.h>\n",
                      stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode:
        print("SKIP: Vulkan and SDL2 headers required")
        return
    strip = "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections"
    with tempfile.TemporaryDirectory(prefix="vulkan-window-") as tmp:
        exe = Path(tmp) / "window"
        subprocess.run(cc + ["-O1", "-UNDEBUG", "-ffunction-sections", "-fdata-sections",
                             "libs/video/tests/test_vulkan_window.c", "libs/video/rsx_fifo_busy.c",
                             strip, "-pthread", "-lm", "-o", str(exe)], cwd=ROOT, check=True)
        env = {k: v for k, v in os.environ.items() if not k.startswith("PS3RECOMP_")}
        cases = ("covered-refresh", "covered-unknown", "covered-burst", "covered-clock",
                 "covered-slow-direct", "covered-slow-show", "covered-thread", "covered-normal", "covered-direct", "covered-resize",
                 "covered-blocked-quit", "covered-late-loss", "covered-queues",
                 "retry", "device", "surface", "support", "lost", "formats", "quit", "")
        if "--long" in sys.argv:
            cases += ("covered-long",)
        for case in cases:
            run = subprocess.run([exe, case] if case else [exe], env=env, text=True,
                                 stderr=subprocess.PIPE, timeout=60 if case == "covered-long" else 30)
            print(run.stderr, file=sys.stderr, end="")
            run.check_returncode()
            if case == "covered-burst" and run.stderr.count("[RSX vulkan]") > 1:
                raise SystemExit("resize burst produced repeated diagnostics")
            if case.startswith("covered-") and case not in (
                    "covered-normal", "covered-queues", "covered-refresh", "covered-unknown", "covered-burst"):
                if run.stderr.count("stalled in vkQueuePresentKHR") != 1:
                    raise SystemExit(f"expected a single stalled present for {case}")
                if run.stderr.count("presentation resumed") != (case not in ("covered-blocked-quit", "covered-clock")):
                    raise SystemExit(f"unexpected recovery count for {case}")
            if case == "retry":
                for reason in ("out of date", "zero size", "not ready", "creation failed", "resumed"):
                    if run.stderr.count(reason) != 1:
                        raise SystemExit(f"expected one log for {reason}")
            if case in ("device", "surface", "support", "lost", "formats") and run.stderr.count("ending session") != 1:
                raise SystemExit(f"expected one fatal diagnostic for {case}")


if __name__ == "__main__":
    main()
