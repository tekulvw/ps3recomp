#!/usr/bin/env python3
"""The real Windows mixer and WASAPI backend against fake COM objects; no audio device.

On Windows it builds libs/audio/tests/test_wasapi_device_recovery.c with clang-cl and runs
each scenario: an output that refuses the stream format, a stream Windows invalidates and an
output that returns later, and an output that refuses at cellAudioInit and accepts later.
Elsewhere it only compiles the fixture when a MinGW cross compiler is installed."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = root/'libs/audio/tests/test_wasapi_device_recovery.c'
NAME = 'WASAPI output "Fixture Output (virtual mixer é)", mix format 8 ch 44100 Hz 32-bit float; '


def cross_compile():
    compiler = shutil.which(os.environ.get('MINGW_CC', 'x86_64-w64-mingw32-gcc'))
    if not compiler:
        print('SKIP: the fixture runs on Windows (no MinGW cross compiler to check that it builds)')
        return
    with tempfile.TemporaryDirectory(prefix='wasapi-recovery-') as temp:
        subprocess.run([compiler, '-std=gnu17', '-O1', '-Wall', '-Werror', '-Wno-misleading-indentation',
                        '-I'+str(root/'include'), str(source), '-lole32', '-o', str(Path(temp)/'fixture.exe')],
                       check=True, timeout=300)
    print('PASS (built with MinGW; the scenarios run on Windows)')


def main():
    if os.name != 'nt':
        return cross_compile()
    compiler = shutil.which(os.environ.get('CC', 'clang-cl'))
    if not compiler:
        raise SystemExit('A Windows C compiler (clang-cl) is required')
    with tempfile.TemporaryDirectory(prefix='wasapi-recovery-') as temp:
        binary = Path(temp)/'fixture.exe'
        subprocess.run([compiler, '/nologo', '/std:c17', '/O2', '/W3', '/D_CRT_SECURE_NO_WARNINGS',
                        '/I'+str(root/'include'), str(source), '/Fo'+temp+'\\', '/Fe'+str(binary),
                        '/link', 'ole32.lib'], check=True, timeout=300)
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(('AUDIO_', 'PS3RECOMP_AUDIO_', 'PS3_MUTE', 'PS3_NO_AUDIO'))}
        for scenario in ('reject', 'loss', 'late'):
            r = subprocess.run([str(binary), scenario], env=env, capture_output=True, timeout=30)
            out = r.stdout.decode('utf-8', 'replace')
            err = r.stderr.decode('utf-8', 'replace')
            print(out, end='')
            print(err, end='')
            if r.returncode or f'PASS {scenario}' not in out:
                raise SystemExit(f'FAIL {scenario}: exit {r.returncode}')
            if scenario == 'loss':
                assert out.count(NAME) == 2, out                       # opened, then reopened
                assert 'converted by Windows; buffer 1920 frames, event-driven' in out, out
                assert 'GetCurrentPadding failed 0x88890004 -- clock pacing, reopening the output' in err, err
                assert 'WASAPI reopen attempt 1: no default output: 0x80070490; retrying every 100 ms' in out, out
                assert 'WASAPI output reopened (attempt ' in out, out
            if scenario == 'late':
                assert ('[cellAudio] WASAPI Initialize failed: 0x88890008 (output "Fixture Output (virtual mixer '
                        'é)", mix format 8 ch 44100 Hz 32-bit float)') in out, out
                assert 'WASAPI reopen attempt 1: Initialize failed: 0x88890008' in out, out
                assert out.count(NAME) == 1 and 'WASAPI output reopened (attempt ' in out, out
    print('PASS: format refusal names the output and its mix format; a lost stream reopens on the default '
          'output when it returns; an output refused at init opens later; every COM object released')


if __name__ == '__main__':
    main()
