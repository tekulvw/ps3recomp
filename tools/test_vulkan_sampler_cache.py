#!/usr/bin/env python3
"""Compile the Vulkan engine's real sampler cache and batch retirement, and the
draw engine's sampler decode, against counting stand-ins.
No Vulkan SDK, GPU or window."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
video = root / "libs/video"
backend = (video / "rsx_vulkan_backend.c").read_text(encoding="utf-8")
engine = (video / "rsx_draw_engine.c").read_text(encoding="utf-8")


def section(text, start, end):
    first = text.index(start)
    return text[first:text.index(end, first)]


types = (section(backend, "enum { VK_RET_IMAGE", "static int vk_bat_begin_op")
         + section(backend, "typedef struct {\n    int kind;\n    u64 ticket;", "typedef struct {\n    VkCommandPool"))
cache = (section(backend, "static void vk_bat_destroy_now(", "/* Open the current slot")
         + section(engine, "static void eng_decode_sampler(", "/* ---- pipelines")
         + section(backend, "static VkSamplerAddressMode vk_gcm_wrap(", "/* A unit's sampler")
         + section(backend, "/* The engine's samplers by state.", "static void vk_eng_drop_framebuffer_at")
         + section(backend, "/* rsx_be_sampler_desc is the registers", "/* The view a bound engine handle"))
with tempfile.TemporaryDirectory(prefix="vk-sampler-cache-") as tmp:
    folder = Path(tmp)
    (folder / "sampler_types.inc").write_text(types, encoding="utf-8")
    (folder / "sampler_cache.inc").write_text(cache, encoding="utf-8")
    binary = folder / ("sampler.exe" if os.name == "nt" else "sampler")
    subprocess.run([os.environ.get("CC", "cc"), "-std=gnu17", "-O1", "-Wall", "-Wextra", "-Werror",
                    "-I", tmp, "-I", str(root / "include"), "-I", str(video),
                    str(video / "tests/test_vulkan_sampler_cache.c"), "-o", str(binary)], check=True, timeout=120)
    subprocess.run([str(binary)], check=True, timeout=60)
