#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Wave 18C Track 1 (Item 273) offline SceneKit PS compile-unblock acceptance suite.

Strictly offline / pure userland (zero Metal device, zero GPU submission, zero sudo, zero --live):
  * Shared GFX11 SPI_BARYC_CNTL 1x whitelist contract (nvmtl_gfx11_spi_baryc.h) and the
    nvmtl_air_nir_gfx_layout.c integration (SAMPLE always; CENTER only with POS_FLOAT_ENA; hex diagnostics).
  * Metadata-aware live-argument texture scan in nvmtl_air_nir_loader.c: unused !"air.arg_unused"
    texturecube/texture3d/texture2d_array/depth2d arguments are skipped; live ones stay fail-closed with an
    exact arg index/name/type diagnostic; missing/malformed metadata fails closed on the raw substring.
  * Loader unit suite (ASan/UBSan) with the new live-scan and whitelist checks.
  * Pre-dlopen diagnostics for the SceneKit-like fixture and a live texturecube fixture.
  * Real-dylib (when a libnullarc_air_nir.dylib is available): the SceneKit-like PS with an unused
    texturecube + live texture2d_array + [[position]] + interpolated varying compiles through the untouched
    live dylib to SPI_BARYC_CNTL=0x00000000 + POS_FLOAT_ENA (0x0F02) and passes the loader's
    nvmtl_air_nir_gfx_layout_validate under GFX_TEX_EXT=1 with no TEX3D=1 needed.
  * Docs typo fix (POS_FLOAT_LOCATION[17:16]), loader/ABI status namespace note, kKextBuild=36, privacy.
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
LOADER_H = SRC / "nvmtl_air_nir_loader.h"
GFX_LAYOUT_H = SRC / "nvmtl_air_nir_gfx_layout.h"
GFX_LAYOUT_C = SRC / "nvmtl_air_nir_gfx_layout.c"
BARYC_H = SRC / "nvmtl_gfx11_spi_baryc.h"
DOC_G2 = ROOT / "docs" / "NATIVE-RENDER-G2-3D-PIPELINE.md"
DOC_NM1 = ROOT / "docs" / "wave18c-nm1-compile-fc.md"
PHX_TABLES = ROOT / "src" / "phxbringup" / "v2" / "PhxV2Tables.h"
LOADER_BIN = ROOT / "build" / "tests" / "test_air_nir_loader"
LIVE_DYLIB = Path("/Library/GPUBundles/nvmtl/libnullarc_air_nir.dylib")

ENV_DYLIB = os.environ.get("NVMTL_AIR_NIR_DYLIB", "")

SCENEKIT_FIXTURE = FIXTURES / "w18c_ps_unused_cube_live_2darray.ll"
LIVE_CUBE_FIXTURE = FIXTURES / "w18c_ps_live_cube.ll"
W18C_FIXTURES = [
    "w18c_ps_unused_cube_live_2darray.ll",
    "w18c_ps_live_cube.ll",
    "w18c_ps_fc_scalars.ll",
    "w18c_ps_fc_vectors.ll",
]


def read(p: Path) -> str:
    return p.read_text(encoding="utf-8")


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
    sources = [LOADER_TEST_C, LOADER_C, LOADER_H, SRC / "nvmtl_air_nir_abi.h",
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
    r = subprocess.run(nice_argv(cmd), cwd=str(ROOT), capture_output=True, text=True, timeout=900,
                       env=clean_env())
    if r.returncode != 0:
        raise AssertionError(f"compile test_air_nir_loader failed:\n{r.stdout}\n{r.stderr}")
    return LOADER_BIN


def run_loader(args, env_extra=None):
    binp = ensure_loader_bin()
    env = clean_env({"ASAN_OPTIONS": "detect_leaks=0"})
    if env_extra:
        env.update(env_extra)
    return subprocess.run([str(binp)] + list(args), capture_output=True, text=True,
                          cwd=str(ROOT), env=env, timeout=600)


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


class Wave18CSceneKitCompileContract(unittest.TestCase):
    def test_baryc_shared_header_and_layout_whitelist_source(self) -> None:
        self.assertTrue(BARYC_H.is_file(), "nvmtl_gfx11_spi_baryc.h must exist")
        bh = read(BARYC_H)
        for tok in (
            "#define NVMTL_GFX11_SPI_BARYC_SAMPLE          0x00020000u",
            "#define NVMTL_GFX11_SPI_BARYC_CENTER          0x00000000u",
            "#define NVMTL_GFX11_SPI_BARYC_POS_FLOAT_MASK  0x00000F00u",
            "#define NVMTL_GFX11_SPI_BARYC_VALID_MASK      0x00030000u",
            "static inline int nvmtl_gfx11_spi_baryc_valid_1x_raw(uint32_t cntl)",
            "static inline int nvmtl_gfx11_spi_baryc_valid(uint32_t cntl, uint32_t spi_ps_input_ena)",
            "return (cntl == NVMTL_GFX11_SPI_BARYC_SAMPLE ||",
            "return (spi_ps_input_ena & NVMTL_GFX11_SPI_BARYC_POS_FLOAT_MASK) != 0u;",
        ):
            self.assertIn(tok, bh, tok)
        self.assertIn("SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0", bh)
        self.assertIn('#include "nvmtl_gfx11_spi_baryc.h"', read(GFX_LAYOUT_H))
        gc = read(GFX_LAYOUT_C)
        for tok in (
            "nvmtl_gfx11_spi_baryc_valid(r->spi_baryc_cntl, r->spi_ps_input_ena)",
            "nvmtl_gfx11_spi_baryc_valid_1x_raw(r->spi_baryc_cntl)",
            "PS SPI_BARYC_CNTL=0x%08x invalid for SPI_PS_INPUT_ENA=0x%08x",
            "allowed 0x00020000, or 0x00000000 with POS_FLOAT_ENA",
            "NVMTL_GFX11_SPI_BARYC_POS_FLOAT_MASK",
        ):
            self.assertIn(tok, gc, tok)
        self.assertIn("0x00020000", gc)
        self.assertIn("POS_x/y/z/w_FLOAT_ENA", read(GFX_LAYOUT_H))
        self.assertIn("nvmtl_gfx11_spi_baryc.h", read(GFX_LAYOUT_H))

    def test_loader_live_arg_scan_source(self) -> None:
        lc = read(LOADER_C)
        for tok in (
            "air_scan_live_texture_args",
            "air_meta_get_str",
            "air_type_matches_mode",
            "air_format_live_tex_reject",
            "NVMTL_AIR_LIVE_SCAN_3D_CUBE",
            "NVMTL_AIR_LIVE_SCAN_2D_ARRAY",
            "NVMTL_AIR_LIVE_SCAN_DEPTH2D",
            'air_has_token(abody, ablen, "air.texture")',
            'air_has_token(abody, ablen, "air.arg_unused")',
            '"air.arg_type_name"',
            "live arg=%d name=%s type=%s (unused=0)",
            'air_scan_live_texture_args(ll, "!air.kernel", NVMTL_AIR_LIVE_SCAN_3D_CUBE, &m)',
            'air_scan_live_texture_args(ll, stage_key, NVMTL_AIR_LIVE_SCAN_3D_CUBE, &m)',
            'air_scan_live_texture_args(ll, stage_key, NVMTL_AIR_LIVE_SCAN_2D_ARRAY, &m)',
            'air_scan_live_texture_args(ll, stage_key, NVMTL_AIR_LIVE_SCAN_DEPTH2D, &m)',
            # Raw substring fallback stays present for malformed/missing metadata fail-closed.
            "air_ll_mentions_3d_or_cube_texture",
            'strstr(ll, "texture3d")',
            'strstr(ll, "texturecube")',
            "AIR texture3d/texturecube graphics descriptors are not supported at runtime (fail closed)",
            "AIR texture3d/texturecube descriptors are not supported at runtime (fail closed)",
        ):
            self.assertIn(tok, lc, tok)
        # Both compute and graphics paths use the live scan for 2d-array/depth2d/3d-cube.
        self.assertEqual(lc.count("air_scan_live_texture_args("), 1 + 1 + 6)  # proto + def + 3 cs + 3 gfx
        # GFX_TEX_EXT stays exact-"1" default-OFF in Wave 18C.
        self.assertIn("int nvmtl_air_nir_gfx_tex_ext_selected(const char *gfx_tex_ext_env)", lc)
        self.assertIn("gfx_tex_ext_env[0] == '1' && gfx_tex_ext_env[1] == '\\0'", lc)

    def test_docs_and_status_namespace(self) -> None:
        g2doc = read(DOC_G2)
        self.assertIn("POS_FLOAT_LOCATION[17:16]", g2doc)
        self.assertNotIn("POS_FLOAT_LOCATION[15:14]", g2doc)
        self.assertIn("nvmtl_gfx11_spi_baryc.h", g2doc)
        self.assertIn("0x00000000", g2doc)
        self.assertIn("POS_x/y/z/w_FLOAT_ENA", g2doc)
        lh = read(LOADER_H)
        for tok in (
            "STATUS-CODE NAMESPACE",
            "loader: ERR_UNSUPPORTED=-6",
            "dylib : ERR_UNSUPPORTED=-3",
            "DEFAULT-ON",
            'exact "0"',
            "kill-switch",
            "NVMTL_AIR_COMPILER_GFX_TEX_EXT",
        ):
            self.assertIn(tok, lh, tok)
        self.assertTrue(DOC_NM1.is_file(), "docs/wave18c-nm1-compile-fc.md must exist")
        doc = read(DOC_NM1)
        for tok in (
            "Wave 18C", "Item 273", "nvmtl_gfx11_spi_baryc.h", "SPI_BARYC_CNTL",
            "0x00000000", "POS_FLOAT_ENA", "air.arg_unused", "texturecube", "texture2d_array",
            "air_scan_live_texture_args", "NVMTL_AIR_COMPILER_FC", "default-ON", "FC=0",
            "GFX_TEX_EXT", "int8", "double", "kKextBuild", "36", "fail-closed",
        ):
            self.assertIn(tok, doc, f"docs/wave18c-nm1-compile-fc.md missing {tok!r}")

    def test_loader_unit_suite_passes_asan_ubsan(self) -> None:
        r = run_loader([])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("test_air_nir_loader: PASS", r.stdout)
        src = read(LOADER_TEST_C)
        for tok in (
            "test_wave18c_live_texture_arg_scan",
            "test_wave18c_spi_baryc_whitelist",
            "test_wave18c_fc_type_matrix_digest",
            "nvmtl_gfx11_spi_baryc_valid_1x_raw",
            "nvmtl_gfx11_spi_baryc_valid",
            "PS SPI_BARYC_CNTL=0x00000000",
            "allowed 0x00020000, or 0x00000000 with POS_FLOAT_ENA",
            "live arg=0 name=vol type=texture3d<float, access::sample> (unused=0)",
            "live arg=1 name=layers type=texture2d_array<float, access::sample> (unused=0)",
        ):
            self.assertIn(tok, src, tok)

    def test_pre_dlopen_live_texture_diagnostics(self) -> None:
        missing = "/nonexistent/nullarc-w18c-scenekit.dylib"

        # Unused cube + live 2d-array, GFX_TEX_EXT OFF: only the live 2d-array argument is rejected.
        r = run_loader(["--compile-graphics", str(SCENEKIT_FIXTURE), "fragment", "--allow-textures"],
                       gfx_env(dylib=Path(missing)))
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, isa = parse_gfx(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "-6", st)
        self.assertEqual(st["reason_name"], "unsupported_feature", st)
        self.assertIn("AIR texture2d_array graphics descriptors are not supported at runtime (fail closed): "
                      "live arg=3 name=layers type=texture2d_array<float, access::sample> (unused=0)",
                      st.get("diag", ""), st)
        self.assertNotIn("texture3d/texturecube", st.get("diag", ""), st)
        self.assertEqual(tel["dlopen_ok"], "0", tel)
        self.assertEqual(tel["graphics_unsupported_fallbacks"], "1", tel)
        self.assertEqual(tel["graphics_compile_failures"], "0", tel)
        self.assertIsNone(isa)

        # Live texturecube fixture: rejected pre-dlopen with exact arg detail.
        r = run_loader(["--compile-graphics", str(LIVE_CUBE_FIXTURE), "fragment", "--allow-textures"],
                       gfx_env(dylib=Path(missing)))
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, isa = parse_gfx(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "-6", st)
        self.assertIn("AIR texture3d/texturecube graphics descriptors are not supported at runtime "
                      "(fail closed): live arg=2 name=env type=texturecube<float, access::sample> (unused=0)",
                      st.get("diag", ""), st)
        self.assertEqual(tel["dlopen_ok"], "0", tel)
        self.assertEqual(tel["graphics_unsupported_fallbacks"], "1", tel)
        self.assertIsNone(isa)

        # With TEX3D=1 + GFX_TEX_EXT=1 the live-cube fixture clears the pre-dlopen guards (missing dylib).
        r = run_loader(["--compile-graphics", str(LIVE_CUBE_FIXTURE), "fragment", "--allow-textures"],
                       gfx_env({"NVMTL_AIR_COMPILER_TEX3D": "1",
                                "NVMTL_AIR_COMPILER_GFX_TEX_EXT": "1"}, dylib=Path(missing)))
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, _ = parse_gfx(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "-3", st)
        self.assertEqual(tel["graphics_unsupported_fallbacks"], "0", tel)
        self.assertEqual(tel["dlopen_failures"], "1", tel)

    def test_fixtures_mit_and_well_formed(self) -> None:
        for name in W18C_FIXTURES:
            p = FIXTURES / name
            self.assertTrue(p.is_file(), f"missing fixture {p}")
            txt = read(p)
            self.assertIn("SPDX-License-Identifier: MIT", txt, name)
            self.assertIn('target triple = "air64-apple-macosx15.0.0"', txt, name)

    def test_kkext_build_and_privacy(self) -> None:
        m = re.search(r"kKextBuild\s*=\s*(\d+)", read(PHX_TABLES))
        self.assertIsNotNone(m)
        assert m is not None
        self.assertEqual(m.group(1), "36")
        forbidden = [
            re.compile("/" + "Users/(?!" + "Shared/)"),
            re.compile("Library/Caches/" + "nvmtl"),
            re.compile("_ZN5" + "metal"),
            re.compile("@" + "_Z[A-Za-z0-9_]{12,}"),
        ]
        targets = [BARYC_H, GFX_LAYOUT_H, GFX_LAYOUT_C, LOADER_C, LOADER_H,
                   DOC_G2, DOC_NM1, Path(__file__)]
        targets += [FIXTURES / n for n in W18C_FIXTURES]
        for p in targets:
            txt = read(p)
            for pat in forbidden:
                self.assertIsNone(pat.search(txt), f"privacy violation {pat.pattern!r} in {p}")


class Wave18CSceneKitRealDylibTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.dylib = available_dylib()
        if cls.dylib is None:
            raise unittest.SkipTest("no libnullarc_air_nir.dylib available")

    def test_scenekit_ps_compiles_center_with_pos_float_ena(self) -> None:
        env = gfx_env({"NVMTL_AIR_COMPILER_GFX_TEX_EXT": "1"}, dylib=self.dylib)
        # No TEX3D=1: the unused texturecube argument must not need it.
        self.assertNotIn("NVMTL_AIR_COMPILER_TEX3D", env)
        for extra_args in ([], ["--g2"]):
            with self.subTest(g2=bool(extra_args)):
                r = run_loader(["--compile-graphics", str(SCENEKIT_FIXTURE), "fragment",
                                "--allow-textures", "--dump-isa"] + extra_args, env)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                st, tel, isa = parse_gfx(r.stdout + r.stderr)
                self.assertEqual(st["rc"], "0", st)
                self.assertEqual(st["reason_name"], "ok", st)
                self.assertEqual(st["baryc"], "0x00000000", st)
                self.assertEqual(st["ps_in_ena"], "0x00000F02", st)
                self.assertEqual(st["ps_in_addr"], "0x00000F02", st)
                self.assertNotEqual(int(st["ps_in_ena"], 16) & 0x00000F00, 0,
                                    "POS_x/y/z/w_FLOAT_ENA must be enabled")
                self.assertEqual(st["num_inputs"], "1", st)
                self.assertEqual(st["has_textures"], "1", st)
                self.assertEqual(st["n_textures"], "1", st)
                self.assertEqual(st["n_samplers"], "1", st)
                self.assertEqual(tel["graphics_hits"], "1", tel)
                self.assertEqual(tel["graphics_unsupported_fallbacks"], "0", tel)
                self.assertEqual(tel["graphics_compile_failures"], "0", tel)
                self.assertEqual(tel["dlopen_ok"], "1", tel)
                self.assertTrue(isa and isa[-1] == 0xBFB00000, isa[-3:] if isa else isa)

    def test_scenekit_ps_without_gfx_tex_ext_rejected_pre_dlopen(self) -> None:
        r = run_loader(["--compile-graphics", str(SCENEKIT_FIXTURE), "fragment", "--allow-textures"],
                       gfx_env(dylib=self.dylib))
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, isa = parse_gfx(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "-6", st)
        self.assertEqual(st["reason_name"], "unsupported_feature", st)
        self.assertIn("live arg=3 name=layers type=texture2d_array<float, access::sample> (unused=0)",
                      st.get("diag", ""), st)
        self.assertEqual(tel["dlopen_ok"], "0", tel)
        self.assertEqual(tel["graphics_unsupported_fallbacks"], "1", tel)
        self.assertEqual(tel["graphics_compile_failures"], "0", tel)
        self.assertIsNone(isa)

    def test_live_cube_rejected_pre_dlopen(self) -> None:
        r = run_loader(["--compile-graphics", str(LIVE_CUBE_FIXTURE), "fragment", "--allow-textures"],
                       gfx_env({"NVMTL_AIR_COMPILER_GFX_TEX_EXT": "1"}, dylib=self.dylib))
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        st, tel, isa = parse_gfx(r.stdout + r.stderr)
        self.assertEqual(st["rc"], "-6", st)
        self.assertIn("live arg=2 name=env type=texturecube<float, access::sample> (unused=0)",
                      st.get("diag", ""), st)
        self.assertEqual(tel["dlopen_ok"], "0", tel)
        self.assertEqual(tel["graphics_unsupported_fallbacks"], "1", tel)
        self.assertIsNone(isa)


if __name__ == "__main__":
    unittest.main(verbosity=2)
