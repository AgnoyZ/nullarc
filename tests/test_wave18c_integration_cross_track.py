#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Wave 18C integration (Item 273) offline cross-track integration suite.

Verifies the three merged Wave 18C tracks (NM1 compile-fc, NM2 g2 texture/BARYC, NM3 coherency/diag)
are genuinely wired together and that the cross-track seams are live (not dead fallbacks):

  1. Single source of truth: nvmtl_gfx11_spi_baryc.h is the shared header for the NM1 layout validator,
     the NM2 G2/G1 runtime validators and the NM3 multipass validator.
  2. NM3's two documented NVMTLObjects.m hooks are wired:
       - per-CB G2 plane read/write classification (mark_read sampled, mark_write attachments/resolve/
         storage/blit destinations; unmarked planes fail closed; write always overrides read);
       - full-plane CPU upload proof threaded into nvmtl_vk_native_buf_mark_cpu_upload_ex() so a
         complete level-0/all-layers/full-extent upload clears a sticky desync latch while partial
         uploads pass full_plane = 0.
  3. Combined C harness (tests/test_wave18c_integration_cross_track.c, ASan/UBSan) passes: BARYC
     whitelist agreement across NM1/NM2/NM3 validators, T# 2DArray RGBA32Float encode, NM3 coherency
     lifecycle, mp skip reason, FC gate parity, GFX_TEX_EXT default-OFF and 4x MSAA fail-closed masks.
  4. Real-dylib (when a libnullarc_air_nir.dylib is available): NM1 untouched live dylib compiles
     w18c_ps_unused_cube_live_2darray.ll to SPI_BARYC_CNTL=0x00000000 + POS_FLOAT_ENA 0x00000F02; those
     exact values are fed into the C harness (NM2 G2 runtime validation + T# + NM3 coherency).
  5. FC graduation default-ON / exact FC=0 override over PHASE15=1, GFX_TEX_EXT exact-"1" default-OFF,
     4x MSAA fail-closed (0x400/0x800), kKextBuild=36 and Makefile / offline-CI wiring.

Strictly offline: no live GPU probes, no Metal device creation, no sudo, no system changes.
"""
from __future__ import annotations

import os
from pathlib import Path
import re
import shutil
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src" / "nmplugin"
FIXTURES = ROOT / "tests" / "fixtures" / "stage3_air_nir"
LOADER_TEST_C = ROOT / "tests" / "test_air_nir_loader.c"
LOADER_C = SRC / "nvmtl_air_nir_loader.c"
GFX_LAYOUT_C = SRC / "nvmtl_air_nir_gfx_layout.c"
GFX_LAYOUT_H = SRC / "nvmtl_air_nir_gfx_layout.h"
BARYC_H = SRC / "nvmtl_gfx11_spi_baryc.h"
LOADER_BIN = ROOT / "build" / "tests" / "test_air_nir_loader"
INT_C = ROOT / "tests" / "test_wave18c_integration_cross_track.c"
INT_BIN = ROOT / "build" / "tests" / "test_wave18c_integration_cross_track"
LIVE_DYLIB = Path("/Library/GPUBundles/nvmtl/libnullarc_air_nir.dylib")
ENV_DYLIB = os.environ.get("NVMTL_AIR_NIR_DYLIB", "")

SCENEKIT_FIXTURE = FIXTURES / "w18c_ps_unused_cube_live_2darray.ll"
SCALARS_FIXTURE = FIXTURES / "w18c_ps_fc_scalars.ll"
SCALARS_METAL = ("0:53:true,1:45:-3,2:49:200,3:37:-300,4:41:40000,5:29:-123456,"
                 "6:33:3000000000,7:16:1.5,8:3:-2.25,9:81:-5,10:85:4294967295")

INT_SOURCES = [
    "nvmtl_native_render_multipass.c",
    "nvmtl_native_render_g2_runtime.c",
    "nvmtl_native_render_g2.c",
    "nvmtl_pm4_gfx11_render_ext.c",
    "nvmtl_native_render_g1_runtime.c",
    "nvmtl_native_iosurface_vmidb.c",
    "nvmtl_native_render_g1_plan.c",
    "nvmtl_native_render_g1_exec.c",
    "nvmtl_native_render_shadow_diff.c",
    "nvmtl_air_nir_loader.c",
    "nvmtl_pm4_gfx11_render.c",
    "nvmtl_pm4_gfx11_tex.c",
    "nvmtl_pm4_compute.c",
]


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def nice_argv(argv):
    return (["nice", "-n", "15"] + list(argv)) if shutil.which("nice") else list(argv)


def clean_env(extra: dict[str, str] | None = None) -> dict[str, str]:
    env = {
        k: v
        for k, v in os.environ.items()
        if not k.startswith("NVMTL_")
        and not k.startswith("NULLARC_AIR_")
        and k not in ("AIR_NIR_DUMP_NIR", "AIR_SCAN_VERBOSE", "ASAN_OPTIONS")
    }
    if extra:
        env.update(extra)
    return env


def available_dylib() -> Path | None:
    if ENV_DYLIB and Path(ENV_DYLIB).is_file():
        return Path(ENV_DYLIB)
    for cand in (ROOT / "build" / "stage3_wave10" / "libnullarc_air_nir.dylib",
                 ROOT / "tools" / "stage3_air_nir_poc" / "libnullarc_air_nir.dylib",
                 LIVE_DYLIB):
        if cand.is_file():
            return cand
    return None


def ensure_loader_bin() -> Path:
    sources = [LOADER_TEST_C, LOADER_C, SRC / "nvmtl_air_nir_abi.h",
               SRC / "nvmtl_pm4_compute.c", SRC / "nvmtl_native_compute.c",
               GFX_LAYOUT_H, GFX_LAYOUT_C, BARYC_H]
    if LOADER_BIN.is_file():
        bm = LOADER_BIN.stat().st_mtime
        if all(not p.exists() or p.stat().st_mtime <= bm for p in sources):
            return LOADER_BIN
    LOADER_BIN.parent.mkdir(parents=True, exist_ok=True)
    cmd = ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
           "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-Isrc/nmplugin",
           str(LOADER_TEST_C), str(LOADER_C), str(SRC / "nvmtl_pm4_compute.c"),
           str(SRC / "nvmtl_native_compute.c"), "-o", str(LOADER_BIN)]
    r = subprocess.run(nice_argv(cmd), cwd=str(ROOT), capture_output=True, text=True,
                       timeout=900, env=clean_env())
    if r.returncode != 0:
        raise AssertionError(f"compile test_air_nir_loader failed:\n{r.stdout}\n{r.stderr}")
    return LOADER_BIN


def ensure_harness_bin() -> Path:
    sources = [INT_C, ROOT / "Makefile"] + [SRC / s for s in INT_SOURCES]
    if INT_BIN.is_file():
        bm = INT_BIN.stat().st_mtime
        if all(not p.exists() or p.stat().st_mtime <= bm for p in sources):
            return INT_BIN
    INT_BIN.parent.mkdir(parents=True, exist_ok=True)
    cmd = ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
           "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-Isrc/nmplugin",
           str(INT_C), *[str(SRC / s) for s in INT_SOURCES], "-lm", "-o", str(INT_BIN)]
    r = subprocess.run(nice_argv(cmd), cwd=str(ROOT), capture_output=True, text=True,
                       timeout=900, env=clean_env())
    if r.returncode != 0:
        raise AssertionError(f"compile wave18c integration harness failed:\n{r.stdout}\n{r.stderr}")
    return INT_BIN


def run_loader(args, env_extra=None):
    env = clean_env({"ASAN_OPTIONS": "detect_leaks=0"})
    if env_extra:
        env.update(env_extra)
    return subprocess.run([str(ensure_loader_bin())] + list(args), capture_output=True, text=True,
                          cwd=str(ROOT), env=env, timeout=600)


def run_harness(*args):
    return subprocess.run(nice_argv([str(ensure_harness_bin()), *args]), capture_output=True, text=True,
                          cwd=str(ROOT), env=clean_env({"ASAN_OPTIONS": "detect_leaks=0"}), timeout=300)


def parse_kv(line: str):
    out = {}
    diag = None
    idx = line.find(" diag=")
    if idx >= 0:
        diag = line[idx + len(" diag="):]
        line = line[:idx]
    for tok in line.split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = v
    if diag is not None:
        out["diag"] = diag
    return out


def parse_gfx(text: str):
    status = tel = isa = None
    for line in text.splitlines():
        if line.startswith("GFX_STATUS "):
            status = parse_kv(line[len("GFX_STATUS "):])
        elif line.startswith("GFX_TELEMETRY "):
            tel = parse_kv(line[len("GFX_TELEMETRY "):])
        elif line.startswith("GFX_ISA "):
            isa = [int(x, 16) for x in line[len("GFX_ISA "):].split()]
    return status, tel, isa


def gfx_env(extra: dict[str, str] | None = None, dylib: Path | None = None) -> dict[str, str]:
    e = {"NVMTL_AIR_GRAPHICS_COMPILER": "nir", "NVMTL_AIR_NIR_CACHE": "0"}
    if dylib is not None:
        e["NVMTL_AIR_NIR_DYLIB"] = str(dylib)
    if extra:
        e.update(extra)
    return e


class Wave18cIntegrationSourceContract(unittest.TestCase):
    def test_baryc_header_single_source_of_truth(self) -> None:
        self.assertTrue(BARYC_H.is_file(), "nvmtl_gfx11_spi_baryc.h must exist")
        bh = read("src/nmplugin/nvmtl_gfx11_spi_baryc.h")
        for tok in (
            "#define NVMTL_GFX11_SPI_BARYC_SAMPLE          0x00020000u",
            "#define NVMTL_GFX11_SPI_BARYC_CENTER          0x00000000u",
            "#define NVMTL_GFX11_SPI_BARYC_POS_FLOAT_MASK  0x00000F00u",
            "static inline int nvmtl_gfx11_spi_baryc_valid_1x_raw(uint32_t cntl)",
            "static inline int nvmtl_gfx11_spi_baryc_valid(uint32_t cntl, uint32_t spi_ps_input_ena)",
        ):
            self.assertIn(tok, bh, tok)
        # NM1 layout validator includes it directly.
        self.assertIn('#include "nvmtl_gfx11_spi_baryc.h"', read("src/nmplugin/nvmtl_air_nir_gfx_layout.h"))
        self.assertIn("nvmtl_gfx11_spi_baryc_valid(r->spi_baryc_cntl, r->spi_ps_input_ena)",
                      read("src/nmplugin/nvmtl_air_nir_gfx_layout.c"))
        # NM2 runtime / G2 / G1 runtime and NM3 multipass all bind to the same header.
        for rel in ("src/nmplugin/nvmtl_native_render_g2_runtime.c",
                    "src/nmplugin/nvmtl_native_render_g2.c",
                    "src/nmplugin/nvmtl_native_render_g1_runtime.c",
                    "src/nmplugin/nvmtl_native_render_multipass.c"):
            txt = read(rel)
            self.assertIn('#if __has_include("nvmtl_gfx11_spi_baryc.h")', txt, rel)
            self.assertIn('#include "nvmtl_gfx11_spi_baryc.h"', txt, rel)
            self.assertIn("#ifndef NVMTL_GFX11_SPI_BARYC_H", txt, rel)
            self.assertIn("nvmtl_gfx11_spi_baryc_valid", txt, rel)

    def test_nvmtlobjects_plane_classification_hooks_wired(self) -> None:
        objs = read("src/nmplugin/NVMTLObjects.m")
        for tok in (
            # Render-target attachments: color / resolve / depth / stencil -> write.
            "nvmtl_cb_g2_plane_mark_write((__bridge void *)e->_cb, g2ca.native_buf);",
            "nvmtl_cb_g2_plane_mark_write((__bridge void *)e->_cb, g2ca.resolve_native_buf);",
            "nvmtl_cb_g2_plane_mark_write((__bridge void *)e->_cb, da.z_native_buf);",
            "nvmtl_cb_g2_plane_mark_write((__bridge void *)e->_cb, da.stencil_native_buf);",
            # Sampled fragment/vertex textures -> read; buffer bindings -> read.
            "nvmtl_cb_g2_plane_mark_read((__bridge void *)_cb, rt->_g2NativeBuf);",
            "nvmtl_cb_g2_plane_mark_read((__bridge void *)cb, nb->_nativeBuf);",
            # Storage / write images -> write (ShaderWrite usage or storage view).
            "(rt->_usage & MTLTextureUsageShaderWrite) != 0u",
            "nvmtl_cb_g2_plane_mark_write((__bridge void *)_cb, rt->_g2NativeBuf);",
            # Blit / copy destinations -> write; sources -> read.
            "nvmtl_cb_g2_plane_mark_write((__bridge void *)_cb, dr->_g2NativeBuf);",
            "nvmtl_cb_g2_plane_mark_write((__bridge void *)_cb, tr->_g2NativeBuf);",
            "nvmtl_cb_g2_plane_mark_write((__bridge void *)_cb, b->_nativeBuf);",
            "nvmtl_cb_g2_plane_mark_read((__bridge void *)_cb, sr->_g2NativeBuf);",
            "nvmtl_cb_g2_plane_mark_read((__bridge void *)_cb, tr->_g2NativeBuf);",
        ):
            self.assertIn(tok, objs, f"NVMTLObjects.m missing plane classification wiring: {tok}")
        # Strict conservatism: write overrides read and unclassified planes default to write.
        ev = read("src/nmplugin/NVMTLEventSync.m")
        for tok in (
            "if (part->g2WriteBufs && [part->g2WriteBufs containsObject:key])",
            "else if (part->g2ReadBufs && [part->g2ReadBufs containsObject:key])",
            "[m->writes addObject:key];",
            "[m->reads removeObject:key];",
            "} else if (![m->writes containsObject:key]) {",
        ):
            self.assertIn(tok, ev, f"NVMTLEventSync.m conservatism pin missing: {tok}")
        drv = read("src/nmplugin/nvmtl_native_driver.h")
        for tok in (
            "if (!plane_listed) return NVMTL_G2_RADV_ACCESS_UNKNOWN;",
            "return (access == NVMTL_G2_RADV_ACCESS_READ) ? 0 : 1;",
        ):
            self.assertIn(tok, drv, f"nvmtl_native_driver.h conservatism pin missing: {tok}")

    def test_nvmtlobjects_full_plane_upload_hook_wired(self) -> None:
        objs = read("src/nmplugin/NVMTLObjects.m")
        for tok in (
            "nvmtl_vk_native_buf_mark_cpu_upload_ex(root->_g2NativeBuf, full_plane);",
            "const NSUInteger arr_len = arr2d ? (NSUInteger)[self arrayLength] : 1u;",
            "(slice == 0 && region.origin.z == 0 && start == 0 && arr_len > 0 && nz == arr_len)",
            "(root_layers <= 1u && slice == 0)",
            "const int full_plane = (full_geom && covered_all_layers) ? 1 : 0;",
            "const int slice_full = (full_plane && upload_ok && zi + 1u == nz) ? 1 : 0;",
        ):
            self.assertIn(tok, objs, f"NVMTLObjects.m missing full-plane upload wiring: {tok}")
        self.assertNotIn("nvmtl_vk_native_buf_mark_cpu_upload(root->_g2NativeBuf);", objs)
        # Backwards-compatible 1-arg entry stays fail-closed (partial upload never clears desync).
        self.assertIn("nvmtl_vk_native_buf_mark_cpu_upload_ex(p, 0);", read("src/nmplugin/nvmtl_vk.c"))

    def test_mp_refuse_log_contract_and_frozen_invariants(self) -> None:
        objs = read("src/nmplugin/NVMTLObjects.m")
        for tok in (
            "#ifdef NVMTL_MP_HAS_LAST_FAIL_MASK",
            "nvmtl_mp_last_fail_mask()",
            "nvmtl_mp_last_error()",
            '"nvmtl-g2: mp-refuse mp_mask=0x%llx g2_mask=0x%llx reason=%s"',
        ):
            self.assertIn(tok, objs, f"NVMTLObjects.m contract missing: {tok}")
        tables = read("src/phxbringup/v2/PhxV2Tables.h")
        m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), "36", "kKextBuild must remain 36")
        rth = read("src/nmplugin/nvmtl_native_render_g2_runtime.h")
        rtc = read("src/nmplugin/nvmtl_native_render_g2_runtime.c")
        self.assertIn("#define NVMTL_G2_FB_UNSUPPORTED_MSAA", rth)
        self.assertIn("#define NVMTL_G2_FB_UNSUPPORTED_RESOLVE", rth)
        self.assertIn("NVMTL_G2_FB_UNSUPPORTED_RESOLVE : NVMTL_G2_FB_UNSUPPORTED_MSAA", rtc)

    def test_makefile_and_ci_wiring(self) -> None:
        mk = read("Makefile")
        for target in ("test-wave18c-nm1", "test-wave18c-nm2", "test-wave18c-nm3",
                       "test-wave18c-integration", "test-wave18c", "check-wave18c"):
            self.assertRegex(mk, rf"(?m)^{re.escape(target)}:", f"missing Makefile target {target}")
        # C targets compile with the Wave 18C ASan/UBSan flags.
        seg = mk[mk.index("$(TEST_BIN_DIR)/test_wave18c_coherency:"):]
        self.assertIn("-fsanitize=address,undefined", seg)
        self.assertIn("-fno-sanitize-recover=all", seg)
        ci = read("tools/nullarc_offline_ci.py")
        for name in ("wave18c-nm1-compile-fc", "wave18c-nm2-g2-texture-baryc",
                     "wave18c-nm3-coherency-diag", "wave18c-integration-cross-track"):
            self.assertIn(f'name="{name}"', ci, f"missing offline CI suite {name}")


class Wave18cIntegrationCHarness(unittest.TestCase):
    def test_cross_track_harness_asan_ubsan(self) -> None:
        r = run_harness()
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("test_wave18c_integration_cross_track:", r.stdout)
        self.assertIn(" 0 failed", r.stdout)
        self.assertNotIn("FAIL", r.stdout + r.stderr)


class Wave18cIntegrationRealDylib(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.dylib = available_dylib()
        if cls.dylib is None:
            raise unittest.SkipTest("no libnullarc_air_nir.dylib available")

    def test_nm1_compile_feeds_nm2_nm3_harness(self) -> None:
        # NM1 untouched live dylib compiles the SceneKit-like fixture under GFX_TEX_EXT=1 (default FC env).
        env = gfx_env({"NVMTL_AIR_COMPILER_GFX_TEX_EXT": "1"}, dylib=self.dylib)
        r = run_loader(["--compile-graphics", str(SCENEKIT_FIXTURE), "fragment", "--allow-textures",
                        "--dump-isa", "--g2"], env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, isa = parse_gfx(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "0", st)
        self.assertEqual(st["baryc"], "0x00000000", st)
        self.assertEqual(st["ps_in_ena"], "0x00000F02", st)
        self.assertEqual(st["ps_in_addr"], "0x00000F02", st)
        self.assertEqual(st["n_textures"], "1", st)
        self.assertEqual(st["has_textures"], "1", st)
        self.assertEqual(st["num_inputs"], "1", st)
        self.assertEqual(tel["graphics_hits"], "1", tel)
        self.assertEqual(tel["graphics_unsupported_fallbacks"], "0", tel)
        self.assertEqual(tel["graphics_compile_failures"], "0", tel)
        self.assertEqual(tel["dlopen_ok"], "1", tel)
        self.assertTrue(isa and isa[-1] == 0xBFB00000, isa[-3:] if isa else isa)

        # Feed the exact NM1-compiled values into the NM2/NM3 C harness.
        hr = run_harness("--nm1-baryc", st["baryc"], "--nm1-ena", st["ps_in_ena"])
        self.assertEqual(hr.returncode, 0, hr.stdout + hr.stderr)
        self.assertIn("nm1 baryc=" + st["baryc"], hr.stdout)
        self.assertIn(" 0 failed", hr.stdout)

    def test_fc_graduation_default_on_and_kill_switch_real_dylib(self) -> None:
        base = ["--compile-graphics", str(SCALARS_FIXTURE), "fragment", "--dump-isa",
                "--fc-metal=" + SCALARS_METAL]
        # Default env (no FC=1): graduated FC default-ON compiles the fixture.
        r = run_loader(base, gfx_env(dylib=self.dylib))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, isa = parse_gfx(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "0", st)
        self.assertEqual(tel["graphics_hits"], "1", tel)
        self.assertEqual(tel["dlopen_ok"], "1", tel)
        self.assertTrue(isa and isa[-1] == 0xBFB00000)

        # Exact FC=0 kill-switch overrides PHASE15=1 and fails closed pre-dlopen.
        r0 = run_loader(base, gfx_env({"NVMTL_AIR_COMPILER_PHASE15": "1",
                                       "NVMTL_AIR_COMPILER_FC": "0"}, dylib=self.dylib))
        self.assertNotEqual(r0.returncode, 0, r0.stdout + r0.stderr)
        st0, tel0, isa0 = parse_gfx(r0.stdout + r0.stderr)
        self.assertEqual(st0["rc"], "-6", st0)
        self.assertEqual(st0["reason_name"], "unsupported_feature", st0)
        self.assertIn("AIR function constants graphics modules are not supported at runtime (fail closed)",
                      st0.get("diag", ""), st0)
        self.assertEqual(tel0["dlopen_ok"], "0", tel0)
        self.assertIsNone(isa0)

    def test_gfx_tex_ext_stays_default_off_real_dylib(self) -> None:
        r = run_loader(["--compile-graphics", str(SCENEKIT_FIXTURE), "fragment", "--allow-textures"],
                       gfx_env(dylib=self.dylib))
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, isa = parse_gfx(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "-6", st)
        self.assertEqual(st["reason_name"], "unsupported_feature", st)
        self.assertIn("live arg=3 name=layers type=texture2d_array<float, access::sample> (unused=0)",
                      st.get("diag", ""), st)
        self.assertEqual(tel["dlopen_ok"], "0", tel)
        self.assertIsNone(isa)


if __name__ == "__main__":
    unittest.main(verbosity=2)
