#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Wave 16 W16-NM3 (Item 266) offline coherency runner.

Compiles and runs tests/test_wave16_nm3_coherency.c under ASan/UBSan (G2-surface VMID-B plane
native<->RADV policy, in-flight reference waits, fail-closed desync latch, attachment/sampled
capture guards, CB fallback classifier, auto-demotion latch). Strictly offline: no driver/GPU/Metal.
"""
from __future__ import annotations

import pathlib
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
BUILD = ROOT / "build" / "tests"
CC = shutil.which("clang") or shutil.which("cc") or "clang"


def main() -> int:
    BUILD.mkdir(parents=True, exist_ok=True)
    out = BUILD / "test_wave16_nm3_coherency"
    cmd = [
        CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        f"-I{ROOT / 'src' / 'nmplugin'}", f"-I{ROOT / 'src' / 'common'}",
        str(ROOT / "tests" / "test_wave16_nm3_coherency.c"),
        str(ROOT / "src" / "common" / "phx_ctx_recovery.c"),
        "-o", str(out),
    ]
    comp = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
    if comp.returncode != 0:
        print(f"FAIL: coherency C compile failed: {comp.stderr.strip()[:1200]}", file=sys.stderr)
        return 1
    res = subprocess.run([str(out)], capture_output=True, text=True, timeout=60,
                         env={"ASAN_OPTIONS": "detect_leaks=0"})
    if res.returncode != 0 or " 0 failed" not in res.stdout:
        print(f"FAIL: coherency C suite failed rc={res.returncode} out={res.stdout!r} err={res.stderr!r}",
              file=sys.stderr)
        return 1
    print("test_wave16_nm3_coherency: OK (native->RADV, RADV->native LoadActionLoad, in-flight ref waits, "
          "fail-closed desync latch, capture guards, CB classifier, auto-demotion latch)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
