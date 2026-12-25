#!/usr/bin/env python3
"""The frame clock presents each guest flip exactly once. Runs the actual loops of
runtime/ppu/tests/boot_main.cpp and templates/project/main.cpp against a virtual
clock, vsync display and guest (runtime/ppu/tests/frame_clock_present_once.h).

FRAME_CLOCK_TREE=<dir> takes the two loops from another checkout, to compare."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
if os.name == 'nt':
    print('SKIP: built with a POSIX compiler driver')
    raise SystemExit(0)
tree = Path(os.environ.get('FRAME_CLOCK_TREE', root))
failed = []
with tempfile.TemporaryDirectory(prefix='frame-clock-present-once-') as tmp:
    for source, function in (('runtime/ppu/tests/boot_main.cpp', 'vblank_ticker'),
                             ('templates/project/main.cpp', 'frame_clock')):
        text = (tree / source).read_text(encoding='utf-8')
        start = text.index(f'static DWORD WINAPI {function}(LPVOID)')
        loop = text[start:text.index('\n}\n', start) + 3]
        unit, binary = Path(tmp) / f'{function}.cpp', Path(tmp) / function
        unit.write_text('#include "frame_clock_present_once.h"\n' + loop +
                        f'#define FRAME_CLOCK_MAIN {function}\n#include "frame_clock_present_once.h"\n', encoding='utf-8')
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-O1', '-I' + str(root / 'runtime/ppu'),
                        '-I' + str(root / 'runtime/ppu/tests'), str(unit), '-o', str(binary)], check=True)
        print(f'== {source}: {function}', flush=True)
        if subprocess.run([str(binary)], timeout=60, stderr=subprocess.DEVNULL).returncode:
            failed.append(function)
if failed:
    raise SystemExit('test_frame_clock_present_once failed: ' + ', '.join(failed))
