#!/usr/bin/env python3
"""Exercise the real Vulkan window code with fake SDL events and Vulkan calls.
Needs only headers (PS3RECOMP_VULKAN_INCLUDE_DIR and PS3RECOMP_SDL2_INCLUDE_DIR if outside the
compiler's search path), a POSIX C compiler and a dead-stripping linker."""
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
        for args in ([], ["device"], ["surface"], ["quit"]):
            subprocess.run([exe, *args], env=env, check=True, timeout=30)


if __name__ == "__main__":
    main()
