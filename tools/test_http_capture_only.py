#!/usr/bin/env python3
"""Subprocess proof that opt-in HTTP capture stops before DNS or sockets.

Only the exact value PS3RECOMP_HTTP_CAPTURE_ONLY=1 enables the diagnostic.
The C fixture uses the real guest-EA transaction API and fatal network
tripwires. No remote or loopback connections are attempted by this driver.
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PREFIX = "[cellHttp] DIAGNOSTIC STOP before network"


def main():
    cc = shutil.which(os.environ.get("CC", "cc")) or shutil.which("clang") or shutil.which("gcc")
    if not cc:
        print("FAIL: no C compiler" if os.environ.get("CI") else "SKIP: no C compiler")
        return 1 if os.environ.get("CI") else 0
    with tempfile.TemporaryDirectory() as td:
        exe = Path(td) / "http_capture_only"
        build = subprocess.run([cc, "-std=gnu17", "-I" + str(ROOT / "include"),
            str(ROOT / "libs/network/tests/test_http_capture_only.c"), "-o", str(exe)],
            text=True, capture_output=True, timeout=30)
        if build.returncode:
            print(build.stdout + build.stderr)
            return 1
        for value in ("1", None, "0", "true", "01"):
            env = dict(os.environ)
            env.pop("PS3RECOMP_HTTP_CAPTURE_ONLY", None)
            if value is not None:
                env["PS3RECOMP_HTTP_CAPTURE_ONLY"] = value
            run = subprocess.run([str(exe)], env=env, text=True, capture_output=True, timeout=5)
            output = run.stdout + run.stderr
            if "SKIP:" in output:
                print(output, end="")
                return 0
            expected = 85 if value == "1" else 91
            assert run.returncode == expected, (value, run.returncode, output)
            if value == "1":
                assert "SECRET_CANARY" not in output, output
                lines = [line for line in output.splitlines() if line.startswith(PREFIX)]
                assert lines == [PREFIX + " method=POST hostname=diagnostic.example.invalid port=8080 path=/endpoint/check"], output
                assert "NETWORK TRIPWIRE" not in output, output
            else:
                assert PREFIX not in output and "NETWORK TRIPWIRE DNS" in output, output
                assert "HEADER_NAME_SECRET_CANARY: HEADER_HMAC_SECRET_CANARY" in output, output
                assert "BODY_SECRET_CANARY" not in output, output
            print(f"PASS capture setting {value!r}: exit {expected}")
        env["PS3RECOMP_HTTP_CAPTURE_ONLY"] = "1"
        run = subprocess.run([str(exe), "fragment"], env=env, text=True, capture_output=True, timeout=5)
        assert run.returncode == 85 and "SECRET_CANARY" not in run.stdout + run.stderr, run.stdout + run.stderr
        assert "path=/endpoint/check\n" in run.stdout, run.stdout
        print("PASS fragment-only route omits private fragment")
        for mode in ("aborted", "invalid"):
            run = subprocess.run([str(exe), mode], env=env, text=True, capture_output=True, timeout=5)
            assert run.returncode == 0 and PREFIX not in run.stdout, run.stdout + run.stderr
            assert "NETWORK TRIPWIRE" not in run.stdout + run.stderr, run.stdout + run.stderr
            print(f"PASS {mode} transaction keeps ordinary error return")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
