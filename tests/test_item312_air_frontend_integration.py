#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 312 independent offline integration runner: decoder text -> AIR frontend / metadata consumers.

Builds tests/test_item312_air_frontend_integration.c (ASan/UBSan) together with the actual decoder,
loader, PM4/native helpers and G2 vertex-input consumer, then runs:

  * always: hand-authored bitcode fixtures -> nvmtl_air_decode_semantic -> nvmtl_air_decode_to_text ->
    the pure-C metadata consumers (ISA cache entry name, graphics binding/usage parsers, G2
    vertex-input parser) plus negative/unsupported decode coverage;

  * when MESA_DIR is set: also builds the actual libnullarc_air_nir.dylib from
    tools/stage3_air_nir_poc/build_dylib.sh (using the external Mesa static libraries in
    MESA_DIR/MESA_BUILD) into a private worktree build directory and runs the real
    nvmtl_air_nir_compile / nvmtl_air_nir_compile_graphics loader path, exercising
    air_nir_compile_text + NIR validation + ACO and the loader's AIR metadata binding walk.

No GPU, IOKit device, live path, shared Makefile/CI edit or LLVM tool/code/import is used.
Run with `nice -n 15` (builds and test at most one job).
"""
from __future__ import annotations

import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
TEST_C = ROOT / "tests" / "test_item312_air_frontend_integration.c"
BUILD_DYLIB = ROOT / "tools" / "stage3_air_nir_poc" / "build_dylib.sh"

C_SOURCES = (
    "src/nmplugin/nvmtl_air_decode.c",
    "src/nmplugin/nvmtl_air_nir_loader.c",
    "src/nmplugin/nvmtl_pm4_compute.c",
    "src/nmplugin/nvmtl_native_compute.c",
    "src/nmplugin/nvmtl_native_render_g2_runtime.c",
    "src/nmplugin/nvmtl_g2_pipeline_shape.c",
    "src/nmplugin/nvmtl_g2_backend_ops.c",
    "src/nmplugin/nvmtl_g2_runtime_adapter.c",
    "src/nmplugin/nvmtl_g2_shape_fb_map.c",
)


def run(cmd, *, env=None, cwd=ROOT):
    proc = subprocess.run(
        [str(c) for c in cmd],
        cwd=str(cwd),
        env=env,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        timeout=600,
    )
    return proc


def main() -> int:
    build_root = ROOT / "build"
    build_root.mkdir(parents=True, exist_ok=True)
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="item312-air-frontend-", dir=str(build_root)))
    try:
        binary = tmp / "test_item312_air_frontend_integration"
        cc = os.environ.get("CC", "cc")
        compile_cmd = [
            cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-ffunction-sections", "-fdata-sections", "-Isrc/nmplugin",
            str(TEST_C), *C_SOURCES,
            "-Wl,-dead_strip", "-o", str(binary),
        ]
        proc = run(compile_cmd)
        if proc.returncode != 0:
            sys.stderr.write(proc.stdout)
            print("test_item312_air_frontend_integration: FAIL: C harness build failed", file=sys.stderr)
            return 1

        env = dict(os.environ)
        env["ASAN_OPTIONS"] = "detect_leaks=0"

        mesa_dir = os.environ.get("MESA_DIR", "").strip()
        mesa_build = os.environ.get("MESA_BUILD", "").strip()
        if mesa_dir and not mesa_build:
            mesa_build = str(pathlib.Path(mesa_dir) / "build")

        if not mesa_dir:
            proc = run([str(binary)], env=env)
            if proc.returncode != 0:
                sys.stderr.write(proc.stdout)
                print("test_item312_air_frontend_integration: FAIL (metadata-only run)", file=sys.stderr)
                return 1
            print(proc.stdout.strip())
            print("test_item312_air_frontend_integration: OK (metadata consumers + negative decode coverage; "
                  "actual AIR text frontend compile skipped: set MESA_DIR and MESA_BUILD to the external "
                  "Mesa build tree to enable it)")
            return 0

        dylib = tmp / "libnullarc_air_nir.dylib"
        genv = dict(env)
        genv["MESA_DIR"] = mesa_dir
        genv["MESA_BUILD"] = mesa_build
        genv["TMPDIR"] = str(tmp)
        proc = run(["sh", str(BUILD_DYLIB), str(dylib)], env=genv)
        if proc.returncode != 0 or not dylib.is_file():
            sys.stderr.write(proc.stdout)
            print("test_item312_air_frontend_integration: FAIL: could not build libnullarc_air_nir.dylib "
                  "from the external Mesa tree (MESA_DIR/MESA_BUILD)", file=sys.stderr)
            return 1

        proc = run([str(binary), str(dylib)], env=env)
        if proc.returncode != 0 or "SKIP frontend" in proc.stdout:
            sys.stderr.write(proc.stdout)
            print("test_item312_air_frontend_integration: FAIL: real AIR text frontend / loader checks",
                  file=sys.stderr)
            return 1
        print(proc.stdout.strip())
        print("test_item312_air_frontend_integration: OK (metadata consumers + actual AIR text frontend "
              "through libnullarc_air_nir.dylib; strictly CPU-only, hand-authored fixtures)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
