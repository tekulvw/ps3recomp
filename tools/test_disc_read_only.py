#!/usr/bin/env python3
"""Disc mount mutation regression through real library/PPU/syscall filesystem layers."""
import os
from pathlib import Path
import platform
import subprocess
import tempfile

from test_vfs_overlay import ROOT, INCLUDE_DIRS, _stub_header, _tree


def main():
    if os.name == 'nt':
        print('SKIP: requires POSIX C/C++ toolchain')
        return 0
    with tempfile.TemporaryDirectory(prefix='disc-readonly-') as temporary:
        tmp = Path(temporary)
        (tmp / 'ppu_recomp.h').write_text(_stub_header())
        objects = []
        for source in ('libs/filesystem/cellFs.c', 'runtime/syscalls/sys_fs.c'):
            obj = tmp / (Path(source).stem + '.o')
            subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-D_GNU_SOURCE', '-O1', '-w',
                            '-ffunction-sections', '-fdata-sections', '-I' + str(ROOT / 'include'),
                            '-c', str(ROOT / source), '-o', str(obj)], check=True, timeout=120)
            objects.append(str(obj))
        exe = tmp / 'fixture'
        gc = '-Wl,-dead_strip' if platform.system() == 'Darwin' else '-Wl,--gc-sections'
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=gnu++17', '-O1', '-w', '-ffunction-sections',
                        '-fdata-sections', gc, '-I' + str(tmp), *['-I' + str(ROOT / p) for p in INCLUDE_DIRS],
                        str(ROOT / 'runtime/ppu/tests/test_disc_read_only.cpp'), *objects, '-o', str(exe)],
                       check=True, timeout=120)
        failures = 0
        for on in (False, True):
            case = tmp / ('overlay' if on else 'plain')
            case.mkdir()
            root, overlay, hdd, _ = _tree(case)
            for tree in (root, overlay):
                (tree / 'PS3_GAME/USRDIR/run/archive.bin').write_bytes(b'D' * 1024)
            (root / 'PS3_GAME/USRDIR/run/empty').mkdir()
            env = {k: v for k, v in os.environ.items() if k in ('PATH', 'HOME', 'TMPDIR', 'SYSTEMROOT')}
            env.update(PS3_VFS_ROOT=str(root), PS3_HDD0_ROOT=str(hdd))
            if on:
                env['PS3_VFS_OVERLAY'] = str(overlay)
            r = subprocess.run([str(exe), str(root)], env=env, cwd=case, timeout=30)
            failures += r.returncode != 0
        return int(bool(failures))


if __name__ == '__main__':
    raise SystemExit(main())
