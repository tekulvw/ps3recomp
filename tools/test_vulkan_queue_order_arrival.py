#!/usr/bin/env python3
"""Reserved queue order: the opt-in hold deadline and arrival reservations
(docs/native-queue-order-at-arrival.md).

Builds the real Vulkan backend against a recording stand-in for the queue (no
device, GPU or window) and runs it twice: the version-2 opt-in and its
off-by-default baseline, then a version-1 host with
PS3RECOMP_VK_ORDER_HOLD_TIMEOUT_MS. Synthetic inputs only.

Needs the Vulkan and SDL2 headers (the backend includes both): pkg-config
`vulkan` and `sdl2`, or PS3RECOMP_VULKAN_INCLUDE_DIR / PS3RECOMP_SDL2_INCLUDE_DIR
naming directories that contain vulkan/vulkan.h and SDL2/SDL.h. Skips (exit 0)
without them, and on Windows (POSIX fixture; the production code is portable)."""
from pathlib import Path
import os
import shlex
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def pkg_include_dirs(package):
    if not shutil.which('pkg-config'):
        return None
    result = subprocess.run(['pkg-config', '--cflags-only-I', package], capture_output=True, text=True)
    if result.returncode:
        return None
    dirs = [flag[2:] for flag in shlex.split(result.stdout) if flag.startswith('-I')]
    return dirs or ['/usr/include']


def find_include(header, env_name, package, defaults):
    candidates = []
    if os.environ.get(env_name):
        candidates.append(os.environ[env_name])
    for directory in pkg_include_dirs(package) or []:
        # sdl2.pc names .../include/SDL2; the backend includes <SDL2/SDL.h>.
        candidates += [directory, str(Path(directory).parent)]
    candidates += defaults
    for directory in candidates:
        if (Path(directory) / header).is_file():
            return directory
    return None


def main():
    if os.name == 'nt':
        print('SKIP: POSIX standalone fixture; production API remains portable C')
        return 0
    vulkan = find_include('vulkan/vulkan.h', 'PS3RECOMP_VULKAN_INCLUDE_DIR', 'vulkan',
                          ['/usr/include', '/usr/local/include', '/opt/homebrew/include'])
    sdl = find_include('SDL2/SDL.h', 'PS3RECOMP_SDL2_INCLUDE_DIR', 'sdl2',
                       ['/usr/include', '/usr/local/include', '/opt/homebrew/include'])
    if not vulkan or not sdl:
        print('SKIP: Vulkan or SDL2 headers not found (vulkan=%s, sdl2=%s)' % (vulkan, sdl))
        return 0
    darwin = sys.platform == 'darwin'
    with tempfile.TemporaryDirectory(prefix='vk-queue-order-arrival-') as temp:
        binary = Path(temp) / 'fixture'
        command = [os.environ.get('CC', 'cc'), '-std=gnu17', '-O1', '-g', '-UNDEBUG',
                   '-ffunction-sections', '-fdata-sections', '-Iinclude', '-Ilibs/video',
                   '-I' + vulkan, '-I' + sdl,
                   'libs/video/tests/test_vulkan_queue_order_arrival.c', 'libs/video/rsx_fifo_busy.c',
                   '-Wl,-dead_strip' if darwin else '-Wl,--gc-sections', '-pthread', '-lm']
        if not darwin:
            command.append('-ldl')
        subprocess.run(command + ['-o', str(binary)], cwd=ROOT, check=True, timeout=300)
        environment = {k: v for k, v in os.environ.items() if not k.startswith('PS3RECOMP_')}
        for args, extra in (([], {}), (['env'], {'PS3RECOMP_VK_ORDER_HOLD_TIMEOUT_MS': '150'})):
            result = subprocess.run([str(binary)] + args, env=dict(environment, **extra),
                                    capture_output=True, text=True, timeout=60)
            print(result.stdout, end='')
            print(result.stderr, end='', file=sys.stderr)
            result.check_returncode()
            if 'PASS' not in result.stdout:
                raise RuntimeError('fixture did not report PASS')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
