#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 316 reproducible genuine-AIR input generator (test-input generation only).

Compiles three tiny original Metal Shading Language shaders with the installed
Apple `xcrun metal` frontend into genuine AIR bitcode files under a worktree
build directory. This script is ONLY an offline test-input generator:

  - no install, no GPU, no Metal runtime/device probe, no live driver access;
  - no LLVM tool, library or source is invoked by the decoder or the tests;
  - outputs stay under the ignored worktree build directory and are never
    committed (no binary fixtures in the repository).

The hermetic tests do not require this script: when `xcrun metal` is not
installed (for example a Command Line Tools-only machine where the Metal
toolchain is absent) the C tests use their own original hand-authored bitcode
fixtures and the documented blocker is recorded in
docs/item316-air-real-decode.md.

Usage:
  python3 -B tools/item316_air_real_gen.py [--out-dir build/item316-air-real]
"""
from __future__ import annotations

import argparse
import hashlib
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent

MSL_FRAGMENT = """\
#include <metal_stdlib>
using namespace metal;

fragment float4 item316_ps_const() {
    return float4(0.1f, 0.5f, 0.25f, 1.0f);
}
"""

MSL_VERTEX = """\
#include <metal_stdlib>
using namespace metal;

vertex float4 item316_vs_pos() {
    return float4(0.5f, -0.5f, 0.25f, 1.0f);
}
"""

MSL_COMPUTE = """\
#include <metal_stdlib>
using namespace metal;

kernel void item316_cs_store(device float *out [[buffer(0)]],
                             uint gid [[thread_position_in_grid]]) {
    out[gid] = 0.1f;
}
"""

FIXTURES = (
    ("item316_ps_const", MSL_FRAGMENT),
    ("item316_vs_pos", MSL_VERTEX),
    ("item316_cs_store", MSL_COMPUTE),
)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out-dir", default="build/item316-air-real")
    args = ap.parse_args()
    out_dir = pathlib.Path(args.out_dir)
    if not out_dir.is_absolute():
        out_dir = ROOT / out_dir
    out_dir.mkdir(parents=True, exist_ok=True)

    probe = subprocess.run(
        ["xcrun", "--sdk", "macosx", "--find", "metal"],
        text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
    )
    if probe.returncode != 0:
        sys.stderr.write(probe.stdout)
        print(
            "item316_air_real_gen: BLOCKED: no Apple Metal compiler in the installed toolchain "
            f"(xcrun --sdk macosx --find metal rc={probe.returncode}). Genuine AIR generation is "
            "unavailable on this host; the hermetic Item 316 tests use original hand-authored "
            "bitcode fixtures instead. No install was attempted.",
            file=sys.stderr,
        )
        return 2

    for name, source in FIXTURES:
        src = out_dir / f"{name}.metal"
        air = out_dir / f"{name}.air"
        src.write_text(source, encoding="utf-8")
        proc = subprocess.run(
            ["xcrun", "--sdk", "macosx", "metal", "-c", str(src), "-o", str(air)],
            text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        )
        if proc.returncode != 0 or not air.is_file():
            sys.stderr.write(proc.stdout)
            print(f"item316_air_real_gen: FAIL: metal compile failed for {name}", file=sys.stderr)
            return 1
        digest = hashlib.sha256(air.read_bytes()).hexdigest()
        print(f"{name}.air {air.stat().st_size} bytes sha256={digest}")
    print(f"item316_air_real_gen: OK (genuine AIR inputs generated in {out_dir})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
