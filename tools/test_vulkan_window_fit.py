#!/usr/bin/env python3
"""Compile the real window recorder and its aspect setter with command spies.
No Vulkan SDK, GPU or window."""
import os
from pathlib import Path
import subprocess
import tempfile

video = Path(__file__).resolve().parents[1] / "libs/video"
backend = (video / "rsx_vulkan_backend.c").read_text()
start = backend.index("static atomic_uint_fast64_t s_vk_present_aspect;")
end = backend.index("\n}", backend.index("static void vk_record_window_blit(VkCommandBuffer cb, u32 idx)\n{", start)) + 2
with tempfile.TemporaryDirectory(prefix="vk-window-fit-") as tmp:
    folder = Path(tmp)
    (folder / "window_blit.inc").write_text(backend[start:end] + "\n")
    binary = folder / ("fit.exe" if os.name == "nt" else "fit")
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-I", tmp, str(video / "tests/test_vulkan_window_fit.c"), "-o", str(binary)],
                   check=True, timeout=60)
    subprocess.run([str(binary)], check=True, timeout=30)
