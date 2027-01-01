#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Safe, deterministic publication of shared offline C test binaries.

Several standalone Python suites and ``make`` both compile the shared
``build/tests/test_air_nir_loader`` and ``build/tests/test_native_compute_backend``
outputs.  Apple's linker removes/recreates the destination path while linking, so
concurrent builders and readers of the same path can observe
``FileNotFoundError`` (or a partially written executable) between an up-to-date
check and ``exec``.

This helper serialises Python builds per destination with an advisory file lock
(``flock``), compiles into a private temporary file in the destination directory,
and atomically publishes it with ``os.replace``.  Different destinations keep
independent locks so unrelated builds still run in parallel.  The dependency
lists cover the complete ``cc -MM`` include closure plus ``Makefile`` so real
dependency edits trigger a rebuild, and the compiler flags/source order match the
Makefile rules exactly.
"""
from __future__ import annotations

import contextlib
import fcntl
import os
from pathlib import Path
import shutil
import subprocess
import uuid

ROOT = Path(__file__).resolve().parents[1]

AIR_NIR_LOADER_BIN = "build/tests/test_air_nir_loader"
NATIVE_COMPUTE_BACKEND_BIN = "build/tests/test_native_compute_backend"

COMPILE_FLAGS = (
    "-std=c11",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-O1",
    "-g",
    "-fsanitize=address,undefined",
    "-fno-sanitize-recover=all",
    "-Isrc/nmplugin",
)

# Full dependency closure of tests/test_air_nir_loader.c (via cc -MM, including
# headers and .c files directly #included by nvmtl_air_nir_loader.c) + Makefile.
AIR_NIR_LOADER_DEPS = (
    "Makefile",
    "tests/test_air_nir_loader.c",
    "src/nmplugin/nvmtl_air_nir_abi.h",
    "src/nmplugin/nvmtl_air_nir_fc_encode.c",
    "src/nmplugin/nvmtl_air_nir_fc_encode.h",
    "src/nmplugin/nvmtl_air_nir_gfx_layout.c",
    "src/nmplugin/nvmtl_air_nir_gfx_layout.h",
    "src/nmplugin/nvmtl_air_nir_isa_cache.c",
    "src/nmplugin/nvmtl_air_nir_isa_cache.h",
    "src/nmplugin/nvmtl_air_nir_loader.c",
    "src/nmplugin/nvmtl_air_nir_loader.h",
    "src/nmplugin/nvmtl_air_nvsc.h",
    "src/nmplugin/nvmtl_compute_backend.h",
    "src/nmplugin/nvmtl_file_safety.h",
    "src/nmplugin/nvmtl_gfx11_spi_baryc.h",
    "src/nmplugin/nvmtl_native_compute.c",
    "src/nmplugin/nvmtl_native_compute.h",
    "src/nmplugin/nvmtl_native_isa_cache.c",
    "src/nmplugin/nvmtl_native_isa_cache.h",
    "src/nmplugin/nvmtl_pm4_compute.c",
    "src/nmplugin/nvmtl_pm4_compute.h",
    "src/nmplugin/nvmtl_pm4_gfx11_tex.h",
    "src/nmplugin/nvmtl_wave_size.h",
)

AIR_NIR_LOADER_SOURCES = (
    "tests/test_air_nir_loader.c",
    "src/nmplugin/nvmtl_air_nir_loader.c",
    "src/nmplugin/nvmtl_pm4_compute.c",
    "src/nmplugin/nvmtl_native_compute.c",
)

# Full dependency closure of tests/test_native_compute_backend.c (via cc -MM,
# including headers and .c files directly #included by nvmtl_air_nir_loader.c)
# + Makefile.
NATIVE_COMPUTE_BACKEND_DEPS = (
    "Makefile",
    "tests/test_native_compute_backend.c",
    "src/nmplugin/nvmtl_air_nir_abi.h",
    "src/nmplugin/nvmtl_air_nir_fc_encode.c",
    "src/nmplugin/nvmtl_air_nir_fc_encode.h",
    "src/nmplugin/nvmtl_air_nir_gfx_layout.c",
    "src/nmplugin/nvmtl_air_nir_gfx_layout.h",
    "src/nmplugin/nvmtl_air_nir_isa_cache.c",
    "src/nmplugin/nvmtl_air_nir_isa_cache.h",
    "src/nmplugin/nvmtl_air_nir_loader.c",
    "src/nmplugin/nvmtl_air_nir_loader.h",
    "src/nmplugin/nvmtl_air_nvsc.h",
    "src/nmplugin/nvmtl_app_profile.h",
    "src/nmplugin/nvmtl_compute_backend.h",
    "src/nmplugin/nvmtl_file_safety.h",
    "src/nmplugin/nvmtl_gfx1103_conv2d_f32.h",
    "src/nmplugin/nvmtl_gfx1103_conv2d_f32_spv.h",
    "src/nmplugin/nvmtl_gfx1103_matmul_f32.h",
    "src/nmplugin/nvmtl_gfx1103_matmul_f32_spv.h",
    "src/nmplugin/nvmtl_gfx1103_reduce_f32.h",
    "src/nmplugin/nvmtl_gfx1103_reduce_f32_spv.h",
    "src/nmplugin/nvmtl_gfx1103_reduce_u32.h",
    "src/nmplugin/nvmtl_gfx1103_vecadd_set0_u32.h",
    "src/nmplugin/nvmtl_gfx1103_vecadd_spv.h",
    "src/nmplugin/nvmtl_gfx1103_vecadd_u32.h",
    "src/nmplugin/nvmtl_gfx11_spi_baryc.h",
    "src/nmplugin/nvmtl_native_abi.h",
    "src/nmplugin/nvmtl_native_async.c",
    "src/nmplugin/nvmtl_native_async.h",
    "src/nmplugin/nvmtl_native_compute.c",
    "src/nmplugin/nvmtl_native_compute.h",
    "src/nmplugin/nvmtl_native_isa_cache.c",
    "src/nmplugin/nvmtl_native_isa_cache.h",
    "src/nmplugin/nvmtl_native_runtime.c",
    "src/nmplugin/nvmtl_native_runtime.h",
    "src/nmplugin/nvmtl_native_vmid.h",
    "src/nmplugin/nvmtl_pm4_compute.c",
    "src/nmplugin/nvmtl_pm4_compute.h",
    "src/nmplugin/nvmtl_pm4_gfx11_tex.c",
    "src/nmplugin/nvmtl_pm4_gfx11_tex.h",
    "src/nmplugin/nvmtl_radv_binary.c",
    "src/nmplugin/nvmtl_radv_binary.h",
    "src/nmplugin/nvmtl_wave_size.h",
)

NATIVE_COMPUTE_BACKEND_SOURCES = (
    "tests/test_native_compute_backend.c",
    "src/nmplugin/nvmtl_pm4_compute.c",
    "src/nmplugin/nvmtl_pm4_gfx11_tex.c",
    "src/nmplugin/nvmtl_radv_binary.c",
    "src/nmplugin/nvmtl_native_compute.c",
    "src/nmplugin/nvmtl_native_runtime.c",
    "src/nmplugin/nvmtl_native_async.c",
    "src/nmplugin/nvmtl_air_nir_loader.c",
)


def air_nir_loader_deps(root: Path = ROOT):
    root = Path(root)
    return [root / rel for rel in AIR_NIR_LOADER_DEPS]


def native_compute_backend_deps(root: Path = ROOT):
    root = Path(root)
    return [root / rel for rel in NATIVE_COMPUTE_BACKEND_DEPS]


def air_nir_loader_command(root: Path = ROOT):
    root = Path(root)
    return [
        "cc",
        *COMPILE_FLAGS,
        *[str(root / rel) for rel in AIR_NIR_LOADER_SOURCES],
        "-o",
        str(root / AIR_NIR_LOADER_BIN),
    ]


def native_compute_backend_command(root: Path = ROOT):
    root = Path(root)
    return [
        "cc",
        *COMPILE_FLAGS,
        *[str(root / rel) for rel in NATIVE_COMPUTE_BACKEND_SOURCES],
        "-o",
        str(root / NATIVE_COMPUTE_BACKEND_BIN),
    ]


def _is_fresh(bin_path: Path, sources) -> bool:
    try:
        st = bin_path.stat()
    except OSError:
        return False
    if not bin_path.is_file():
        return False
    bm = st.st_mtime_ns
    for src in sources:
        try:
            sm = Path(src).stat().st_mtime_ns
        except OSError:
            continue
        if sm > bm:
            return False
    return True


@contextlib.contextmanager
def _exclusive_build_lock(bin_path: Path):
    bin_path.parent.mkdir(parents=True, exist_ok=True)
    lock_dir = bin_path.parent / ".locks"
    lock_dir.mkdir(parents=True, exist_ok=True)
    lock_file = lock_dir / (bin_path.name + ".lock")
    fd = os.open(str(lock_file), os.O_CREAT | os.O_RDWR, 0o600)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        yield lock_file
    finally:
        try:
            fcntl.flock(fd, fcntl.LOCK_UN)
        finally:
            os.close(fd)


def _compile_and_publish(bin_path: Path, command, *, cwd, env, timeout) -> None:
    argv = [str(tok) for tok in command]
    out_positions = [i for i, tok in enumerate(argv) if tok == "-o"]
    if not out_positions or out_positions[-1] + 1 >= len(argv):
        raise ValueError("compiler command must contain '-o <output>'")
    out_idx = out_positions[-1]
    tmp_path = bin_path.with_name(
        f".{bin_path.name}.tmp.{os.getpid()}.{uuid.uuid4().hex}"
    )
    argv[out_idx + 1] = str(tmp_path)
    tmp_dsym = Path(str(tmp_path) + ".dSYM")
    try:
        proc = subprocess.run(
            argv,
            cwd=str(cwd or ROOT),
            env=env,
            capture_output=True,
            text=True,
            timeout=timeout,
        )
        if proc.returncode != 0:
            raise subprocess.CalledProcessError(
                proc.returncode, argv, output=proc.stdout, stderr=proc.stderr
            )
        if not tmp_path.is_file():
            raise RuntimeError(f"compiler did not produce temporary output {tmp_path.name}")
        os.replace(tmp_path, bin_path)
    finally:
        try:
            tmp_path.unlink()
        except FileNotFoundError:
            pass
        shutil.rmtree(tmp_dsym, ignore_errors=True)


def ensure_binary(
    bin_path,
    sources,
    command,
    *,
    cwd=None,
    env=None,
    timeout=None,
    nice: bool = False,
) -> Path:
    """Build ``bin_path`` if stale, serialising and publishing atomically."""
    bin_path = Path(bin_path)
    source_paths = [Path(src) for src in sources]
    with _exclusive_build_lock(bin_path):
        if _is_fresh(bin_path, source_paths):
            return bin_path
        argv = list(command)
        if nice:
            nice_bin = shutil.which("nice")
            if nice_bin:
                argv = [nice_bin, "-n", "15", *argv]
        _compile_and_publish(bin_path, argv, cwd=cwd, env=env, timeout=timeout)
    return bin_path


def ensure_air_nir_loader_bin(root: Path = ROOT, *, env=None, timeout=None, nice: bool = False) -> Path:
    root = Path(root)
    return ensure_binary(
        root / AIR_NIR_LOADER_BIN,
        air_nir_loader_deps(root),
        air_nir_loader_command(root),
        cwd=root,
        env=env,
        timeout=timeout,
        nice=nice,
    )


def ensure_native_compute_backend_bin(
    root: Path = ROOT, *, env=None, timeout=None, nice: bool = False
) -> Path:
    root = Path(root)
    return ensure_binary(
        root / NATIVE_COMPUTE_BACKEND_BIN,
        native_compute_backend_deps(root),
        native_compute_backend_command(root),
        cwd=root,
        env=env,
        timeout=timeout,
        nice=nice,
    )
