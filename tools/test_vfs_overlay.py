#!/usr/bin/env python3
"""Optional disc/HDD file overlays (PS3_VFS_OVERLAY, PS3_HDD0_OVERLAY).

Builds runtime/ppu/tests/test_vfs_overlay.cpp (the PPU cellFs HLE in ppu_fs.cpp
with the real edat.c) and links the real libs/filesystem/cellFs.c and
runtime/syscalls/sys_fs.c, then runs it in separate processes on a synthetic
game tree and overlay this script makes:

  on      only the overlaid file differs, for open/read/write/stat/fstat and a
          directory listing, through all three translators
  off     without PS3_VFS_OVERLAY nothing changes
  inert   PS3_VFS_OVERLAY without PS3_VFS_ROOT, or naming no directory: nothing
          changes, and stderr says why
  hdd-*   HDD replacement through real open/read/stat/fstat/write in all three
          layers, missing/empty/invalid configuration, and original directories
  both    independent disc/HDD overlays; HDD selections cannot be remapped

No game file, key or GPU is used. It needs a POSIX C/C++ compiler and a
dead-section linker (under CI=1 a missing one fails instead of skipping).
"""
import importlib.util
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile

TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parent
FIXTURE = ROOT / 'runtime/ppu/tests/test_vfs_overlay.cpp'
INCLUDE_DIRS = ['include', 'runtime/ppu', 'runtime/memory', 'runtime', 'libs', 'libs/filesystem', '.']


def _stub_header():
    spec = importlib.util.spec_from_file_location('ppu_lifter', TOOLS / 'ppu_lifter.py')
    lifter = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(lifter)
    return lifter.HEADER_PREAMBLE


def _tree(base):
    root = base / 'game'
    overlay = base / 'server-overlay-with-a-longer-name'
    run = root / 'PS3_GAME/USRDIR/run'
    (run / 'sub').mkdir(parents=True)
    (run / 'settings.bin').write_bytes(b'original-settings')
    (run / 'settings.bin.bak').write_bytes(b'backup')
    (run / 'other.bin').write_bytes(b'other-data')
    (run / 'sub/inner.bin').write_bytes(b'inner')
    (root / 'PS3_GAME/PARAM.SFO').write_bytes(b'sfo')
    sibling = base / 'game-sibling/PS3_GAME/USRDIR/run'
    sibling.mkdir(parents=True)
    (sibling / 'settings.bin').write_bytes(b'sibling')
    orun = overlay / 'PS3_GAME/USRDIR/run'
    (orun / 'sub').mkdir(parents=True)
    (orun / 'settings.bin').write_bytes(b'OVERLAY-settings-and-more')
    (orun / 'sub/overlay-only.bin').write_bytes(b'not listed')
    hdd = base / 'hdd0'
    # Deliberately put HDD replacements under the disc root. The selected HDD
    # file must not then be redirected by the concurrently enabled disc overlay.
    hdd_overlay = root / 'hdd-overlay-with-a-longer-name'
    hrun = hdd / 'game/X/USRDIR/run'
    (hrun / 'sub').mkdir(parents=True)
    (hrun / 'settings.bin').write_bytes(b'hdd-original')
    (hrun / 'other.bin').write_bytes(b'hdd-other')
    (hrun / 'sub/inner.bin').write_bytes(b'inner')
    horun = hdd_overlay / 'game/X/USRDIR/run'
    (horun / 'sub').mkdir(parents=True)
    (horun / 'settings.bin').write_bytes(b'HDD-replacement-content')
    (horun / 'sub/overlay-only.bin').write_bytes(b'not listed')
    bait = overlay / hdd_overlay.relative_to(root) / 'game/X/USRDIR/run/settings.bin'
    bait.parent.mkdir(parents=True)
    bait.write_bytes(b'WRONG-disc-remap')
    return root, overlay, hdd, hdd_overlay


def main():
    if os.name == 'nt':
        print('SKIP: fixture requires a POSIX C/C++ compiler and dead-section linker')
        return 0
    cc = shutil.which(os.environ.get('CC', 'cc'))
    cxx = shutil.which(os.environ.get('CXX', 'c++'))
    if not cc or not cxx:
        if os.environ.get('CI'):
            print('FAIL: no C/C++ compiler found')
            return 1
        print('SKIP: no C/C++ compiler')
        return 0
    gc = '-Wl,-dead_strip' if platform.system() == 'Darwin' else '-Wl,--gc-sections'
    with tempfile.TemporaryDirectory(prefix='vfs-overlay-') as temporary:
        tmp = Path(temporary)
        (tmp / 'ppu_recomp.h').write_text(_stub_header())
        objects = []
        for source in ('libs/filesystem/cellFs.c', 'runtime/syscalls/sys_fs.c'):
            obj = tmp / (Path(source).stem + '.o')
            subprocess.run([cc, '-std=gnu17', '-D_GNU_SOURCE', '-O1', '-w', '-ffunction-sections', '-fdata-sections',
                            '-I' + str(ROOT / 'include'), '-c', str(ROOT / source), '-o', str(obj)],
                           check=True, timeout=300)
            objects.append(str(obj))
        exe = tmp / 'test_vfs_overlay'
        cmd = [cxx, '-std=gnu++17', '-O1', '-w', '-ffunction-sections', '-fdata-sections', gc, '-I' + str(tmp)]
        cmd += ['-I' + str(ROOT / d) for d in INCLUDE_DIRS]
        cmd += [str(FIXTURE), *objects, '-o', str(exe)]
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
        if r.returncode:
            print('FAIL: fixture did not build')
            print((r.stdout + r.stderr)[-4000:])
            return 1

        base_env = {k: v for k, v in os.environ.items() if k in ('PATH', 'HOME', 'TMPDIR', 'SYSTEMROOT')}
        failures = 0
        cases = [
            ('on', 'on', {'PS3_VFS_ROOT': None, 'PS3_VFS_OVERLAY': None}, 'overlay: files in'),
            ('on, trailing separators', 'on', {'PS3_VFS_ROOT': '/', 'PS3_VFS_OVERLAY': '/'}, 'overlay: files in'),
            ('off', 'off', {'PS3_VFS_ROOT': None}, None),
            ('off, empty switch', 'off', {'PS3_VFS_ROOT': None, 'PS3_VFS_OVERLAY': ''}, None),
            ('inert, no root', 'inert', {'PS3_VFS_OVERLAY': None}, 'without PS3_VFS_ROOT'),
            ('inert, no overlay directory', 'inert', {'PS3_VFS_ROOT': None, 'PS3_VFS_OVERLAY': 'missing'},
             'is not a directory'),
            ('HDD on', 'hdd-on', {'PS3_VFS_ROOT': None, 'PS3_HDD0_OVERLAY': None}, 'hdd0 overlay: files in'),
            ('HDD on, trailing separators', 'hdd-on', {'PS3_VFS_ROOT': None, 'PS3_HDD0_ROOT': '/', 'PS3_HDD0_OVERLAY': '/'}, 'hdd0 overlay: files in'),
            ('HDD off', 'hdd-off', {'PS3_VFS_ROOT': None}, None),
            ('HDD off, empty switch', 'hdd-off', {'PS3_VFS_ROOT': None, 'PS3_HDD0_OVERLAY': ''}, None),
            ('HDD inert, no root', 'hdd-no-root', {'PS3_VFS_ROOT': None, 'PS3_HDD0_ROOT': 'unset', 'PS3_HDD0_OVERLAY': None}, 'without PS3_HDD0_ROOT'),
            ('HDD inert, empty root', 'hdd-empty-root', {'PS3_VFS_ROOT': None, 'PS3_HDD0_ROOT': '', 'PS3_HDD0_OVERLAY': None}, 'without PS3_HDD0_ROOT'),
            ('HDD inert, missing root', 'hdd-missing-root', {'PS3_VFS_ROOT': None, 'PS3_HDD0_ROOT': 'missing', 'PS3_HDD0_OVERLAY': None}, 'PS3_HDD0_ROOT'),
            ('HDD inert, file root', 'hdd-file-root', {'PS3_VFS_ROOT': None, 'PS3_HDD0_ROOT': 'file', 'PS3_HDD0_OVERLAY': None}, 'PS3_HDD0_ROOT'),
            ('HDD inert, missing overlay', 'hdd-inert', {'PS3_VFS_ROOT': None, 'PS3_HDD0_OVERLAY': 'missing'}, 'is not a directory'),
            ('HDD inert, file overlay', 'hdd-inert', {'PS3_VFS_ROOT': None, 'PS3_HDD0_OVERLAY': 'file'}, 'is not a directory'),
            ('HDD and disc concurrently', 'both', {'PS3_VFS_ROOT': None, 'PS3_VFS_OVERLAY': None, 'PS3_HDD0_OVERLAY': None}, 'hdd0 overlay: files in'),
        ]
        for index, (label, mode, variables, message) in enumerate(cases):
            case = tmp / f'case{index}'
            case.mkdir()
            root, overlay, hdd, hdd_overlay = _tree(case)
            env = dict(base_env, PS3_HDD0_ROOT=str(hdd))
            defaults = {'PS3_VFS_ROOT': root, 'PS3_VFS_OVERLAY': overlay,
                        'PS3_HDD0_ROOT': hdd, 'PS3_HDD0_OVERLAY': hdd_overlay}
            for name, value in variables.items():
                if value is None:
                    env[name] = str(defaults[name])
                elif value == '/':
                    env[name] = str(defaults[name]) + '/'
                elif value == 'missing':
                    env[name] = str(case / 'missing')
                elif value == 'file':
                    env[name] = str(root / 'PS3_GAME/PARAM.SFO')
                elif value == 'unset':
                    env.pop(name, None)
                else:
                    env[name] = value
            args = [str(exe), mode, str(root), str(overlay)]
            if mode.startswith('hdd-') or mode == 'both':
                args += [env.get('PS3_HDD0_ROOT') or str(hdd), str(hdd_overlay)]
            r = subprocess.run(args, cwd=case, env=env,
                               capture_output=True, text=True, timeout=30)
            sys.stdout.write(f'--- {label}\n' + r.stdout)
            ok = r.returncode == 0
            if message is None:
                said = '[vfs]' not in r.stderr
                print(('[PASS] ' if said else '[FAIL] ') + 'stderr says nothing about an overlay')
            else:
                said = message in r.stderr
                print(('[PASS] ' if said else '[FAIL] ') + f'stderr says "{message}"')
            if mode in ('on', 'both'):
                named = '[vfs] overlay file: PS3_GAME/USRDIR/run/settings.bin' in r.stderr
                print(('[PASS] ' if named else '[FAIL] ') + 'stderr names the redirected file')
                said = said and named
            if mode in ('hdd-on', 'both'):
                named = '[vfs] hdd0 overlay file: game/X/USRDIR/run/settings.bin' in r.stderr
                print(('[PASS] ' if named else '[FAIL] ') + 'stderr names the HDD redirected file')
                said = said and named
            if mode == 'both':
                said = (said and '[vfs] overlay: files in' in r.stderr
                        and '[vfs] hdd0 overlay: files in' in r.stderr)
            if not (ok and said):
                sys.stderr.write(r.stderr[-4000:])
                failures += 1
        print('PASS' if not failures else f'FAIL: {failures} case(s)')
        return 1 if failures else 0


if __name__ == '__main__':
    raise SystemExit(main())
