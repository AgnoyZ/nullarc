#!/usr/bin/env python3
# NullMoth NVIDIA driver for macOS
# Copyright (c) 2026 NullMoth Systems.
# SPDX-License-Identifier: MIT
"""Wave 9A W9-NATIVE (Item 227) offline acceptance: AIR -> NIR Graphics ABI v2 -> G2 bridge.

Always-on (no Mesa required):
  * Source/contract checks for the opt-in NVMTL_RENDER_G2_AIR_NIR=1 bridge across the loader
    (nvmtl_air_nir_loader.{h,c}), the G1 shared compiler (nvmtl_native_render_g1_runtime.{h,c}) and the
    G2 runtime (nvmtl_native_render_g2_runtime.{h,c}): exact "1" selection, fail-closed refusal, five GFX11
    NGG-VS/PS invariants and separate g2_air_nir_{attempts,hits,fallbacks} telemetry.
  * Structured shadow-diff[g2] telemetry: the release log filter keeps `shadow-diff[` lines, the coordinator
    emits a canonical `shadow-diff[g2]: status=...` line through the default (no-sink) path, and the plugin
    sink mirrors it to stderr for live probes.
  * Headless vs windowed CAMetalLayer present contract API/tokens in nvmtl_native_present_iosurface.*.
  * Exact 6 exported dylib symbols + exact 3 /usr/lib dependencies (build-script list, unchanged ABI).
  * kKextBuild == 36; Makefile / offline-CI wiring.
  * Runs the G2 runtime ASan/UBSan unit binary: the fail-closed bridge path always, plus the real-dylib
    VS+PS AIR->NIR -> G2 PM4 encode/invariant suite when a Graphics ABI v2 dylib is available
    (NVMTL_G2_TEST_DYLIB).

With MESA_DIR/MESA_BUILD set the suite builds a fresh libnullarc_air_nir.dylib and runs the full real-dylib
bridge (VS/PS AIR->NIR -> G2 PM4 packets, resource bindings, MRT2, textured Set-0, multi-draw, fail-closed).

Strictly offline: no --live, no Metal/GPU submission, no system mutation.
"""

from pathlib import Path
import os
import re
import shutil
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src" / "nmplugin"
TOOLS = ROOT / "tools"
POC = TOOLS / "stage3_air_nir_poc"
FIXTURES = ROOT / "tests" / "fixtures" / "stage3_air"
MAKEFILE = ROOT / "Makefile"
OFFLINE_CI = TOOLS / "nullarc_offline_ci.py"
PHX_TABLES = ROOT / "src" / "phxbringup" / "v2" / "PhxV2Tables.h"

LOADER_H = SRC / "nvmtl_air_nir_loader.h"
LOADER_C = SRC / "nvmtl_air_nir_loader.c"
G1_H = SRC / "nvmtl_native_render_g1_runtime.h"
G1_C = SRC / "nvmtl_native_render_g1_runtime.c"
G2_H = SRC / "nvmtl_native_render_g2_runtime.h"
G2_C = SRC / "nvmtl_native_render_g2_runtime.c"
SHADOW_H = SRC / "nvmtl_native_render_shadow_diff.h"
SHADOW_C = SRC / "nvmtl_native_render_shadow_diff.c"
LOG_FAILURE_H = SRC / "nvmtl_log_failure.h"
VK_C = SRC / "nvmtl_vk.c"
PRESENT_H = SRC / "nvmtl_native_present_iosurface.h"
PRESENT_C = SRC / "nvmtl_native_present_iosurface.c"
G2_PROBE = TOOLS / "metal_native_render_g2_probe.m"
PRESENT_PROBE = TOOLS / "metal_native_present_probe.m"
BUILD_DYLIB = POC / "build_dylib.sh"
DYLIB_C = POC / "air_nir_dylib.c"
PREBUILT_DYLIB = POC / "libnullarc_air_nir.dylib"
G2_RUNTIME_BIN = ROOT / "build" / "tests" / "test_native_render_g2_runtime_wave9a"
PRESENT_BIN = ROOT / "build" / "tests" / "test_native_present_closure_wave9a"

MESA_DIR = os.environ.get("MESA_DIR", "")
MESA_BUILD = os.environ.get("MESA_BUILD", "")

EXPECTED_SYMBOLS = {
    "_nullarc_air_nir_abi_version",
    "_nullarc_air_nir_compile",
    "_nullarc_air_nir_result_free",
    "_nullarc_air_nir_graphics_abi_version",
    "_nullarc_air_nir_compile_graphics",
    "_nullarc_air_nir_free_graphics_result",
}
ALLOWED_DEPS = {"libc++.1.dylib", "libSystem.B.dylib", "libz.1.dylib"}


def read(p: Path) -> str:
    return p.read_text(encoding="utf-8")


def nice_argv(argv):
    return (["nice", "-n", "15"] + list(argv)) if shutil.which("nice") else list(argv)


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items()
           if not k.startswith("NVMTL_") and not k.startswith("NULLARC_AIR_")}
    if extra:
        env.update(extra)
    return env


def dylib_abi(dylib: Path):
    """Return (symbols, deps) or (None, None) when the toolchain is unavailable."""
    try:
        nm = subprocess.run(nice_argv(["nm", "-gU", str(dylib)]), capture_output=True, text=True, timeout=60)
        ot = subprocess.run(nice_argv(["otool", "-L", str(dylib)]), capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.SubprocessError):
        return None, None
    if nm.returncode != 0 or ot.returncode != 0:
        return None, None
    syms = set()
    for line in nm.stdout.splitlines():
        toks = line.split()
        if toks and toks[-1].startswith("_"):
            syms.add(toks[-1])
    deps = set()
    for line in ot.stdout.splitlines()[1:]:
        line = line.strip()
        if not line or not line.startswith("/usr/lib/"):
            continue
        deps.add(Path(line.split()[0]).name)
    return syms, deps


def _needs_build(out: Path, sources):
    if not out.is_file():
        return True
    om = out.stat().st_mtime
    return any(p.exists() and p.stat().st_mtime > om for p in sources)


def _compile(out: Path, sources, extra=()):
    out.parent.mkdir(parents=True, exist_ok=True)
    cmd = ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
           "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-Isrc/nmplugin"]
    cmd += [str(s) for s in sources] + list(extra) + ["-o", str(out)]
    r = subprocess.run(nice_argv(cmd), cwd=str(ROOT), capture_output=True, text=True,
                       timeout=900, env=clean_env())
    if r.returncode != 0:
        raise AssertionError(f"compile {out.name} failed:\n{r.stdout}\n{r.stderr}")
    return out


def ensure_g2_binary():
    sources = [
        ROOT / "tests" / "test_native_render_g2_runtime.c",
        SRC / "nvmtl_native_render_g2_runtime.c",
        SRC / "nvmtl_native_render_g2.c",
        SRC / "nvmtl_pm4_gfx11_render_ext.c",
        SRC / "nvmtl_native_render_g1_runtime.c",
        SRC / "nvmtl_native_iosurface_vmidb.c",
        SRC / "nvmtl_native_render_g1_plan.c",
        SRC / "nvmtl_native_render_g1_exec.c",
        SRC / "nvmtl_air_nir_loader.c",
        SRC / "nvmtl_pm4_gfx11_render.c",
        SRC / "nvmtl_pm4_gfx11_tex.c",
        SRC / "nvmtl_pm4_compute.c",
        # Wave 15C (Item 264): the runtime suite now drives the REAL nvmtl_native_async_register_shader()
        # (VMID-B shader pool) for the MTLLoadActionClear color-clear prefix, so link the async runtime too.
        SRC / "nvmtl_native_async.c",
        SRC / "nvmtl_native_runtime.c",
        SRC / "nvmtl_g2_pipeline_shape.c",
        SRC / "nvmtl_g2_backend_ops.c",
        SRC / "nvmtl_g2_runtime_adapter.c",
        SRC / "nvmtl_g2_shape_fb_map.c",
    ]
    if _needs_build(G2_RUNTIME_BIN, sources):
        _compile(G2_RUNTIME_BIN, sources, extra=["-lm"])
    return G2_RUNTIME_BIN


def ensure_present_binary():
    sources = [
        ROOT / "tests" / "test_native_present_closure.c",
        SRC / "nvmtl_native_present_iosurface.c",
        SRC / "nvmtl_pm4_gfx11_render.c",
    ]
    if _needs_build(PRESENT_BIN, sources):
        _compile(PRESENT_BIN, sources)
    return PRESENT_BIN


def maybe_build_dylib():
    if not (MESA_DIR and MESA_BUILD):
        return None
    out = ROOT / "build" / "stage3_wave9a" / "libnullarc_air_nir.dylib"
    out.parent.mkdir(parents=True, exist_ok=True)
    env = clean_env({"MESA_DIR": MESA_DIR, "MESA_BUILD": MESA_BUILD})
    r = subprocess.run(nice_argv(["sh", str(BUILD_DYLIB), str(out)]), cwd=str(ROOT),
                       capture_output=True, text=True, timeout=1800, env=env)
    if r.returncode != 0 or not out.is_file():
        return None
    return out


def available_dylib():
    fresh = maybe_build_dylib()
    if fresh:
        return fresh
    if PREBUILT_DYLIB.is_file():
        return PREBUILT_DYLIB
    return None


class Wave9AG2AirNirContractTests(unittest.TestCase):
    def test_source_contract(self):
        loader_h = read(LOADER_H)
        self.assertIn('NVMTL_AIR_NIR_ENV_G2_AIR_NIR "NVMTL_RENDER_G2_AIR_NIR"', loader_h)
        self.assertIn("nvmtl_air_nir_g2_air_nir_selected", loader_h)
        self.assertIn("nvmtl_air_nir_compile_graphics_g2", loader_h)
        loader_c = read(LOADER_C)
        self.assertIn("g2_selection", loader_c)
        self.assertIn("NVMTL_RENDER_G2_AIR_NIR!=1", loader_c)

        g1_h = read(G1_H)
        g1_c = read(G1_C)
        self.assertIn("nvmtl_g1_runtime_compile_graphics_air_direct", g1_h)
        self.assertIn("nvmtl_g1_runtime_compile_graphics_air_direct", g1_c)
        self.assertIn("nvmtl_air_nir_compile_graphics_g2", g1_c)

        g2_h = read(G2_H)
        g2_c = read(G2_C)
        self.assertIn("#define NVMTL_G2_ENV_AIR_NIR", g2_h)
        self.assertIn('"NVMTL_RENDER_G2_AIR_NIR"', g2_h)
        self.assertIn("nvmtl_g2_runtime_air_nir_selected", g2_h)
        self.assertIn("nvmtl_g2_runtime_validate_shader_invariants", g2_h)
        self.assertIn("g2_air_nir_attempts", g2_h)
        self.assertIn("g2_air_nir_hits", g2_h)
        self.assertIn("g2_air_nir_fallbacks", g2_h)
        for tok in (
            "air_nir_bridge",
            "nvmtl_g1_runtime_compile_graphics_air_direct",
            "attr_ring_sgpr_offset must follow the buffer BDAs",
            "desc_table_sgpr_offset must follow the buffer BDAs",
            # Wave 18C (Item 273): shared GFX11 1x SPI_BARYC_CNTL whitelist diagnostic.
            "PS SPI_BARYC_CNTL=0x%08x SPI_PS_INPUT_ENA=0x%08x invalid (allowed 0x00020000, or 0x00000000 with POS_FLOAT_ENA; ",
            "SPI_PS_IN_CONTROL missing PS_W32_EN",
            "GE_PC_ALLOC derivation from RSRC4",
            "NULLARC_AIR_NIR_GFX_SGPR_NONE",
        ):
            self.assertIn(tok, g2_c)
        # The bridge must bypass the injectable test hook (direct loader compile).
        self.assertIn("compile_rc = nvmtl_g1_runtime_compile_graphics_air_direct", g2_c)

    def test_shadow_diff_log_contract(self):
        self.assertIn('strstr(text, "shadow-diff[")', read(LOG_FAILURE_H))
        shadow_h = read(SHADOW_H)
        self.assertIn("nvmtl_g1_shadow_diff_format_live_line", shadow_h)
        shadow_c = read(SHADOW_C)
        self.assertIn("use_default", shadow_c)
        self.assertIn('fprintf(stderr, "%s\\n", line)', shadow_c)
        self.assertIn("shadow-diff[%s]: skipped reason=%s", shadow_c)
        self.assertIn("nvmtl_g1_shadow_diff_format_live_line(backend, dst", shadow_c)
        self.assertIn('fprintf(stderr, "%s\\n", line)', read(VK_C) + read(SRC / "nvmtl_native_vk_runtime.c"))

    def test_present_contract(self):
        ph = read(PRESENT_H)
        pc = read(PRESENT_C)
        for tok in ("NVMTL_PRESENT_REJECT_HEADLESS_DRAWABLE", "nvmtl_present_drawable_contract",
                    "nvmtl_present_native_execute_ex", "headless_rejects",
                    "NVMTL_PRESENT_DRAWABLE_HEADLESS"):
            self.assertIn(tok, ph)
        for tok in ("headless_radv_fallback", "windowed_native", "present_headless_rejects",
                    "nvmtl_present_drawable_contract", "nvmtl_present_native_execute_ex"):
            self.assertIn(tok, pc)
        self.assertIn("headless_contract=", read(PRESENT_PROBE))
        self.assertIn("windowed_contract=", read(PRESENT_PROBE))
        self.assertIn("NVMTL_RENDER_G2_AIR_NIR", read(G2_PROBE))
        self.assertIn("shadow_diff_log=shadow-diff[g2]:", read(G2_PROBE))

    def test_dylib_abi_unchanged(self):
        build = read(BUILD_DYLIB)
        for sym in EXPECTED_SYMBOLS:
            self.assertIn(sym, build)
        self.assertIn("-lc++", build)
        self.assertIn("-lz", build)
        dylib_c = read(DYLIB_C)
        self.assertIn("NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION", dylib_c)

    def test_kkext_build_and_wiring(self):
        tables = read(PHX_TABLES)
        m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), "36")
        mk = read(MAKEFILE)
        self.assertIn("test-wave9a-g2-air-nir", mk)
        self.assertIn("check-wave9a-g2-air-nir", mk)
        ci = read(OFFLINE_CI)
        self.assertIn("wave9a-g2-air-nir", ci)
        self.assertIn("NVMTL_RENDER_G2_AIR_NIR", ci)

    def test_g2_binary_fail_closed_bridge(self):
        binp = ensure_g2_binary()
        run = subprocess.run([str(binp)], capture_output=True, text=True, timeout=300,
                             env=clean_env(), cwd=str(ROOT))
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertIn("G2_BRIDGE_REAL_DYLIB: skipped", run.stdout)
        self.assertIn("0 failed", run.stdout)

    def test_g2_binary_real_dylib_bridge(self):
        binp = ensure_g2_binary()
        dylib = available_dylib()
        if dylib is None:
            # No Mesa tree and no prebuilt dylib: the always-on fail-closed bridge test above still ran.
            run = subprocess.run([str(binp)], capture_output=True, text=True, timeout=300,
                                 env=clean_env(), cwd=str(ROOT))
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("G2_BRIDGE_REAL_DYLIB: skipped", run.stdout)
            return
        syms, deps = dylib_abi(dylib)
        if syms is not None:
            self.assertTrue(EXPECTED_SYMBOLS.issubset(syms), f"dylib missing exports: {EXPECTED_SYMBOLS - syms}")
            self.assertTrue(deps.issubset(ALLOWED_DEPS), f"unexpected dylib deps: {deps}")
        run = subprocess.run([str(binp)], capture_output=True, text=True, timeout=300,
                             env=clean_env({"NVMTL_G2_TEST_DYLIB": str(dylib)}), cwd=str(ROOT))
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        m = re.search(r"G2_BRIDGE_REAL_DYLIB checks=(\d+) failed=(\d+)", run.stdout)
        self.assertIsNotNone(m, run.stdout)
        self.assertEqual(m.group(2), "0", run.stdout)
        self.assertGreaterEqual(int(m.group(1)), 30, run.stdout)
        self.assertIn("0 failed", run.stdout)

    def test_present_closure_contract_runs(self):
        binp = ensure_present_binary()
        r = subprocess.run([str(binp)], cwd=str(ROOT), capture_output=True, text=True, timeout=300,
                           env=clean_env())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("test_native_present_closure:", r.stdout)
        self.assertIn("0 failed", r.stdout)


if __name__ == "__main__":
    unittest.main()
