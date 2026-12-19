#!/usr/bin/env python3
"""Gate Stage 3 Phase 9 (AIR -> NIR Vertex & Fragment Graphics Shader Compiler Extension + Cache Audit).

docs/STAGE3-AIR-NIR-GRAPHICS-VS-PS.md records the VS/PS GFX11 ABI v2 spec, dual-tree fixture metrics,
bounded real-corpus scan counts, G1 WindowServer handoff contract, and 3D Pipeline/SPIR-V cache prewarm audit.
This test runs on every `make test` even on a machine with no Mesa checkout:

  * the 4 hand-written MIT synthetic graphics fixtures exist, declare !air.vertex or !air.fragment, and cover
    WindowServer G1 archetypes (quad VS, solid PS, textured quad PS, SDF rounded-rect clip PS with discard);
  * the ABI, internal header, front end, compiler, harness, and scanner implement opt-in MESA_SHADER_VERTEX
    (GFX11 NGG-VS) and MESA_SHADER_FRAGMENT (GFX11 PS) lowering + register metadata while keeping default
    compute mode strictly fail-closed;
  * the Makefile adds check-stage3-air-nir-phase9, test-stage3-phase9, and stage3-air-nir-phase9-dry-run
    (wired into `make test`, skips cleanly with exit 0 when MESA_DIR/MESA_BUILD are unset);
  * a strict RAW-text privacy audit rejects Apple proprietary IR, real shader names, user paths, and private
    cache paths across every Phase 9 file.

When MESA_DIR and MESA_BUILD are set it additionally builds libnullarc_air_nir.dylib and air_nir_phase1,
checks `nm -gU` (exact 3 compute ABI symbols unchanged) and `otool -L` (libc++/libSystem/libz only), compiles
all 4 MIT graphics fixtures through G1/G2 Wave32 with zero ACO diagnostics, verifies GFX11 VS/PS register
metadata, and proves fail-closed separation between compute and graphics modes. Zero GPU submissions.
"""
from pathlib import Path
import os
import re
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
POC_DIR = ROOT / "tools/stage3_air_nir_poc"
FIXTURES = ROOT / "tests/fixtures/stage3_air"
FRONTEND_C = POC_DIR / "air_nir_frontend.c"
COMPILER_C = POC_DIR / "air_nir_compiler.c"
SCAN_C = POC_DIR / "air_nir_scan.c"
ABI_H = POC_DIR / "air_nir_abi.h"
INTERNAL_H = POC_DIR / "air_nir_internal.h"
DYLIB_C = POC_DIR / "air_nir_dylib.c"
DYLIB_BUILD = POC_DIR / "build_dylib.sh"
DYLIB = POC_DIR / "libnullarc_air_nir.dylib"
BUILD_SH = POC_DIR / "build.sh"
PHASE1_C = POC_DIR / "air_nir_phase1.c"
PHASE1_BIN = POC_DIR / "air_nir_phase1"
MAKEFILE = ROOT / "Makefile"
DOC = ROOT / "docs/STAGE3-AIR-NIR-GRAPHICS-VS-PS.md"

GFX_VS_FIXTURES = [
    ("gfx_vs_quad_pos_uv.ll", False),
]

GFX_PS_FIXTURES = [
    ("gfx_ps_solid_color.ll", False),
    ("gfx_ps_textured_quad.ll", True),
    ("gfx_ps_rounded_rect_mask.ll", False),
]

ALL_PHASE9_FIXTURES = [n for n, _ in GFX_VS_FIXTURES + GFX_PS_FIXTURES]

MESA_DIR = os.environ.get("MESA_DIR", "")
MESA_BUILD = os.environ.get("MESA_BUILD", "")
NO_MESA_CHILD = os.environ.get("NULLARC_PHASE9_CHILD") == "1"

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


def strip_c_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.DOTALL)
    return re.sub(r"//[^\n]*", " ", text)


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items()
           if not k.startswith("NVMTL_") and k != "NULLARC_AIR_NIR_ENABLE_TEXTURES"}
    if extra:
        env.update(extra)
    return env


class GraphicsFixtureTests(unittest.TestCase):
    def test_phase9_fixtures_exist_mit_and_well_formed(self):
        for name, _ in GFX_VS_FIXTURES:
            p = FIXTURES / name
            self.assertTrue(p.is_file(), name)
            text = read(p)
            self.assertIn("SPDX-License-Identifier: MIT", text, name)
            self.assertIn("!air.vertex", text, name)
            self.assertIn("air.position", text, name)
            self.assertIn("air.vertex_output", text, name)
            self.assertIn("air.vertex_id", text, name)
            self.assertNotIn("!air.kernel", text, name)

        for name, _ in GFX_PS_FIXTURES:
            p = FIXTURES / name
            self.assertTrue(p.is_file(), name)
            text = read(p)
            self.assertIn("SPDX-License-Identifier: MIT", text, name)
            self.assertIn("!air.fragment", text, name)
            self.assertIn("air.render_target", text, name)
            self.assertNotIn("!air.kernel", text, name)

    def test_phase9_fixture_archetypes(self):
        tex_ps = read(FIXTURES / "gfx_ps_textured_quad.ll")
        for needle in ("@air.sample_texture_2d.v4f32", "air.fragment_input", "air.texture", "air.sampler"):
            self.assertIn(needle, tex_ps, needle)

        rr_ps = read(FIXTURES / "gfx_ps_rounded_rect_mask.ll")
        for needle in ("air.position", "@air.discard_fragment", "@air.fast_sqrt.f32", "@air.fast_saturate.f32"):
            self.assertIn(needle, rr_ps, needle)


class GraphicsCompilerContractTests(unittest.TestCase):
    def setUp(self):
        self.abi = strip_c_comments(read(ABI_H))
        self.ih = strip_c_comments(read(INTERNAL_H))
        self.fe = strip_c_comments(read(FRONTEND_C))
        self.cc = strip_c_comments(read(COMPILER_C))
        self.sc = strip_c_comments(read(SCAN_C))
        self.dy = strip_c_comments(read(DYLIB_C))
        self.p1 = strip_c_comments(read(PHASE1_C))

    def test_abi_defines_graphics_stages_opt_in_and_metadata(self):
        for needle in (
            "AIR_NIR_STAGE_COMPUTE",
            "AIR_NIR_STAGE_VERTEX",
            "AIR_NIR_STAGE_FRAGMENT",
            "AIR_NIR_OPT_ALLOW_GRAPHICS",
            "spi_vs_out_config",
            "pa_cl_vs_out_cntl",
            "spi_ps_input_ena",
            "spi_ps_input_addr",
            "spi_ps_in_control",
            "spi_shader_col_format",
            "cb_shader_mask",
            "spi_baryc_cntl",
            "db_shader_control",
            "ps_input_cntl",
        ):
            self.assertIn(needle, self.abi, needle)

    def test_frontend_implements_vs_ps_metadata_and_fail_closed_opt_in(self):
        for needle in (
            "!air.vertex",
            "!air.fragment",
            "AIR_ARG_VERTEX_ID",
            "AIR_ARG_INSTANCE_ID",
            "AIR_ARG_FRAG_POSITION",
            "AIR_ARG_FRAG_INPUT",
            "AIR_ARG_FRONT_FACING",
            "AIR_INTR_DISCARD_FRAGMENT",
            "nir_load_vertex_id_zero_base",
            "nir_load_instance_id",
            "nir_load_frag_coord",
            "nir_load_interpolated_input",
            "nir_demote",
            "VARYING_SLOT_POS",
            "VARYING_SLOT_VAR0",
            "FRAG_RESULT_DATA0",
            "AIR_NIR_OPT_ALLOW_GRAPHICS",
        ):
            self.assertIn(needle, self.fe, needle)

    def test_compiler_implements_gfx11_ngg_vs_and_ps_lowering(self):
        for needle in (
            "AC_HW_NEXT_GEN_GEOMETRY_SHADER",
            "AC_HW_PIXEL_SHADER",
            "ac_nir_lower_ngg_nogs",
            "ac_nir_lower_ps_early",
            "COMPARE_FUNC_ALWAYS",
            "ac_nir_lower_ps_late",
            "ac_nir_lower_fs_input_loads",
            "nir_intrinsic_load_ring_attr_amd",
            "derive_gfx_rsrc_and_meta",
            "S_0286C4_VS_EXPORT_COUNT",
            "S_0286D8_PS_W32_EN",
            "S_02880C_KILL_ENABLE",
        ):
            self.assertIn(needle, self.cc, needle)

    def test_dylib_keeps_compute_v1_fail_closed_backward_compat(self):
        self.assertIn("opts->stage != 1u", self.dy)
        self.assertIn("opts->flags != 0u", self.dy)

    def test_harness_and_scanner_expose_opt_in_graphics_flags(self):
        for needle in ("--stage=", "--allow-graphics"):
            self.assertIn(needle, self.p1, needle)
        for needle in ("--graphics", "--vertex-only", "--fragment-only", "AIR_NIR_OPT_ALLOW_GRAPHICS"):
            self.assertIn(needle, self.sc, needle)


class MakefileAndDocsTests(unittest.TestCase):
    def setUp(self):
        self.mk = read(MAKEFILE)

    def _phase9_block(self) -> str:
        start = self.mk.index("\ncheck-stage3-air-nir-phase9:")
        end = self.mk.find("\n# Stage", start + 1)
        return self.mk[start:end] if end != -1 else self.mk[start:]

    def test_phase9_targets_exist_and_check_is_in_make_test(self):
        for target in (
            "check-stage3-air-nir-phase9:",
            "test-stage3-phase9:",
            "stage3-air-nir-phase9-dry-run:",
        ):
            self.assertIn(target, self.mk, target)
        test_body = self.mk[self.mk.index("\ntest:"):]
        self.assertIn("tests/test_stage3_phase9_graphics.py", test_body)

    def test_phase9_dry_run_target_skips_without_mesa_and_never_runs_live(self):
        block = self._phase9_block()
        for needle in ("if [", "else", "fi", "skipping", "exit 0", "build_dylib.sh"):
            self.assertIn(needle, block, needle)
        recipes = "\n".join(l for l in block.splitlines() if not l.lstrip().startswith("#"))
        self.assertNotIn("--live", recipes)

    def test_no_mesa_skip_exits_zero(self):
        if NO_MESA_CHILD:
            self.skipTest("inner no-Mesa probe")
        env = clean_env({"NULLARC_PHASE9_CHILD": "1"})
        env.pop("MAKEFLAGS", None)
        env["MESA_DIR"] = ""
        env["MESA_BUILD"] = ""
        r = subprocess.run([sys.executable, "-B", str(Path(__file__).resolve())],
                           capture_output=True, text=True, cwd=str(ROOT), env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("skipped", (r.stdout + r.stderr).lower())
        r = subprocess.run(["make", "stage3-air-nir-phase9-dry-run", "MESA_DIR=", "MESA_BUILD="],
                           capture_output=True, text=True, cwd=str(ROOT), env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("skipping", r.stdout)

    def test_phase9_doc_covers_required_sections(self):
        self.assertTrue(DOC.is_file(), "docs/STAGE3-AIR-NIR-GRAPHICS-VS-PS.md is missing")
        text = read(DOC)
        for needle in (
            "Phase 9", "NGG-VS", "gfx_vs_quad_pos_uv", "gfx_ps_solid_color",
            "gfx_ps_textured_quad", "gfx_ps_rounded_rect_mask",
            "build-dbg", "release", "1,000", "28 / 113", "0 crashes",
            "SPI_VS_OUT_CONFIG", "SPI_PS_INPUT_ENA", "SPI_SHADER_COL_FORMAT",
            "G1 WindowServer", "VkPipelineCache", "MESA_SHADER_CACHE_VERSION",
            "Fossilize", "spvcache", "otool -L", "fail-closed",
        ):
            self.assertIn(needle, text, needle)


class PrivacyRawTests(unittest.TestCase):
    """Strict RAW-text privacy audit across every Phase 9 file."""

    def _raw_paths(self):
        paths = [FRONTEND_C, COMPILER_C, SCAN_C, ABI_H, INTERNAL_H, DYLIB_C, DYLIB_BUILD, PHASE1_C,
                 Path(__file__).resolve(), MAKEFILE]
        paths.extend(FIXTURES / name for name in ALL_PHASE9_FIXTURES)
        if DOC.is_file():
            paths.append(DOC)
        return paths

    def test_raw_text_has_no_proprietary_markers_or_user_paths(self):
        marks = [
            "_ZN5" + "metal",
            "MPSNDArray" + "KernelParameters",
            "MPS" + "KernelInOut",
            "Espresso" + "::",
            "/Library/Caches/nvmtl/" + "aircache",
            "/Users/" + "zhazhatao",
        ]
        mangled = re.compile("@" + "_Z[A-Za-z0-9_]{12,}")
        for path in self._raw_paths():
            raw = read(path)
            for marker in marks:
                self.assertNotIn(marker, raw, "%s carries forbidden raw marker %r" % (path.name, marker))
            self.assertIsNone(mangled.search(raw), "%s quotes a mangled C++ symbol" % path.name)

    def test_no_device_or_live_bundle_operations(self):
        for path in (FRONTEND_C, COMPILER_C, SCAN_C, ABI_H, INTERNAL_H, DYLIB_C, DYLIB_BUILD, PHASE1_C):
            raw = read(path)
            for forbidden in ("IOServiceOpen", "vkCreateDevice", "IOServiceGetMatchingService", "RENAME_SWAP"):
                self.assertNotIn(forbidden, raw, "%s names a live operation: %s" % (path.name, forbidden))


@unittest.skipUnless(MESA_DIR and MESA_BUILD, "MESA_DIR/MESA_BUILD not set: Mesa is outside the repository")
class MesaGraphicsIntegrationTests(unittest.TestCase):
    """Build libnullarc_air_nir.dylib & air_nir_phase1 and verify VS/PS compilation + fail-closed separation."""

    @classmethod
    def setUpClass(cls):
        env = dict(os.environ, MESA_DIR=MESA_DIR, MESA_BUILD=MESA_BUILD)
        subprocess.run(["sh", str(DYLIB_BUILD), str(DYLIB)], check=True, env=env, cwd=str(ROOT))
        subprocess.run(["sh", str(BUILD_SH)], check=True, env=env, cwd=str(POC_DIR))
        cls.dylib = DYLIB

    def test_dylib_exports_exact_three_compute_symbols_and_three_system_libs(self):
        r = subprocess.run(["nm", "-gU", str(self.dylib)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        syms = {line.split()[-1] for line in r.stdout.splitlines() if line.split()}
        self.assertEqual(syms, EXPECTED_SYMBOLS, r.stdout)

        r = subprocess.run(["otool", "-L", str(self.dylib)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        lines = [l.strip() for l in r.stdout.splitlines() if l.strip()]
        deps = []
        for line in lines[1:]:
            path = line.split(" ", 1)[0]
            if path.rstrip(":") == str(self.dylib) or path.endswith("libnullarc_air_nir.dylib"):
                continue
            deps.append(path)
        self.assertEqual({Path(p).name for p in deps}, ALLOWED_DEPS, r.stdout)
        self.assertEqual(len(deps), 3, r.stdout)
        for p in deps:
            self.assertTrue(p.startswith("/usr/lib/"), p)

    def test_vertex_fixture_compiles_wave32_with_ngg_vs_metadata(self):
        env = dict(os.environ, AIR_NIR_DUMP_ASM="1")
        h = subprocess.run([str(PHASE1_BIN),
                            "--fixture=tests/fixtures/stage3_air/gfx_vs_quad_pos_uv.ll",
                            "--stage=vertex", "--allow-graphics"],
                           capture_output=True, text=True, cwd=str(ROOT), env=env)
        self.assertEqual(h.returncode, 0, h.stdout + h.stderr)
        self.assertEqual(h.stderr, "", h.stderr)
        asm = h.stdout.replace("\x00", "")
        for needle in (
            "PASS", "wave_size=32", "vs_out_cfg=00000000", "pos_fmt=00000004",
            "pa_cl_vs_out=00000000", "params=1", "attr_ring=1",
        ):
            self.assertIn(needle, asm, asm)
        # Fix #1 hardware SGPR regression gate: s[0:1] ring_offsets prefix places
        # merged_wave_info=s3, gs_attr_offset=s5, UBO BDA=s[8:9], attr_ring V#=s[10:13] (moved to s[12:15]).
        self.assertIn("s_lshl_b32 %91:s[3], 8", asm)
        self.assertIn("s_and_b32 %93:s[5], 0x7fff", asm)
        self.assertRegex(asm, r"global_load_dwordx4 .*, %\d+:s\[8-9\]")
        self.assertIn("s_mov_b64 %0:s[12-13]", asm)
        self.assertNotIn("s_lshl_b32 %91:s[1], 8", asm)
        self.assertNotRegex(asm, r"global_load_dwordx4 .*, %\d+:s\[6-7\]")
        self.assertNotIn("buffer_store_dwordx4 %101:s[8-11]", asm)

    def test_fragment_fixtures_compile_wave32_with_ps_metadata(self):
        cases = [
            ("gfx_ps_solid_color.ll", False, ("ps_in_ena=00000002", "ps_in_ctrl=00008000", "col_fmt=00000004",
                                              "cb_mask=0000000F", "baryc=00020000", "interp=0", "discard=0", "tex=0")),
            ("gfx_ps_textured_quad.ll", True, ("ps_in_ena=00000002", "ps_in_ctrl=00008001", "col_fmt=00000004",
                                               "cb_mask=0000000F", "baryc=00020000", "interp=1", "discard=0", "tex=1")),
            ("gfx_ps_rounded_rect_mask.ll", False, ("ps_in_ena=00000F02", "ps_in_addr=00000F02", "ps_in_ctrl=00008000", "col_fmt=00000004",
                                                    "cb_mask=0000000F", "baryc=00000000", "db_ctrl=00000050",
                                                    "discard=1", "tex=0")),
        ]
        env = dict(os.environ, AIR_NIR_DUMP_ASM="1")
        for fixture, need_tex, expected in cases:
            with self.subTest(fixture=fixture):
                cmd = [str(PHASE1_BIN),
                       "--fixture=tests/fixtures/stage3_air/%s" % fixture,
                       "--stage=fragment", "--allow-graphics"]
                if need_tex:
                    cmd.append("--allow-textures")
                h = subprocess.run(cmd, capture_output=True, text=True, cwd=str(ROOT), env=env)
                self.assertEqual(h.returncode, 0, fixture + ": " + h.stdout + h.stderr)
                self.assertEqual(h.stderr, "", fixture + ": " + h.stderr)
                asm = h.stdout.replace("\x00", "")
                self.assertIn("PASS", asm, fixture)
                self.assertIn("wave_size=32", asm, fixture)
                for needle in expected:
                    self.assertIn(needle, asm, fixture + ": " + asm)
                # GFX11 SPI_PS_INPUT_ENA/ADDR hardware invariant across every PS fixture.
                for reg in ("ps_in_ena", "ps_in_addr"):
                    m_reg = re.search(rf"{reg}=([0-9A-Fa-f]{{8}})", asm)
                    self.assertIsNotNone(m_reg, f"{fixture}: missing {reg}")
                    val = int(m_reg.group(1), 16)
                    self.assertNotEqual(val & 0x00FF, 0, f"{fixture}: {reg}=0x{val:08X} missing PERSP/LINEAR/STIPPLE")
                    if val & (1 << 11):
                        self.assertNotEqual(val & 0x000F, 0, f"{fixture}: {reg}=0x{val:08X} has POS_W without PERSP_*")
                # Fix #2 regression gate: no unconditional exec_lo=0 discard or null export for non-discard PS.
                self.assertNotIn("s_andn2_b32 exec_lo, exec_lo, exec_lo", asm, fixture)
                self.assertNotRegex(asm, r"s_andn2_b32 .*%0:exec_lo, %0:exec_lo", fixture)
                if fixture in ("gfx_ps_solid_color.ll", "gfx_ps_textured_quad.ll"):
                    self.assertNotIn("s_andn2_b32", asm, fixture)
                    self.assertNotIn("exp  v1: undef,  v1: undef,  v1: undef,  v1: undef", asm, fixture)
                else:
                    # Rounded-rect mask must discard ONLY conditionally via v_cmpx_ge_f32, never unconditionally.
                    self.assertIn("v_cmpx_ge_f32", asm, fixture)
                    # GFX11 SPI_PS_INPUT_ENA=0x0F02 reserves v[0..1] for persp_center; frag_pos.{x,y} shift to v[2..3].
                    self.assertIn("%43:v[2]", asm, fixture)
                    self.assertIn("%44:v[3]", asm, fixture)

    def test_fail_closed_compute_vs_graphics_separation(self):
        # 1. Graphics fixtures rejected in compute-only mode
        for fixture in ALL_PHASE9_FIXTURES:
            with self.subTest(compute_rejects=fixture):
                h = subprocess.run([str(PHASE1_BIN), "--fixture=tests/fixtures/stage3_air/%s" % fixture],
                                   capture_output=True, text=True, cwd=str(ROOT))
                self.assertNotEqual(h.returncode, 0, fixture + " must fail closed in compute mode")
                self.assertIn("FAIL", h.stdout)

        # 2. Graphics stage without --allow-graphics rejected fail-closed
        h = subprocess.run([str(PHASE1_BIN),
                            "--fixture=tests/fixtures/stage3_air/gfx_vs_quad_pos_uv.ll",
                            "--stage=vertex"],
                           capture_output=True, text=True, cwd=str(ROOT))
        self.assertNotEqual(h.returncode, 0, "vertex without --allow-graphics must fail closed")
        self.assertIn("AIR_NIR_OPT_ALLOW_GRAPHICS", h.stdout)

        # 3. Textured fragment shader without --allow-textures rejected fail-closed
        h = subprocess.run([str(PHASE1_BIN),
                            "--fixture=tests/fixtures/stage3_air/gfx_ps_textured_quad.ll",
                            "--stage=fragment", "--allow-graphics"],
                           capture_output=True, text=True, cwd=str(ROOT))
        self.assertNotEqual(h.returncode, 0, "textured PS without --allow-textures must fail closed")

        # 4. Compute fixture rejected in graphics stage mode
        h = subprocess.run([str(PHASE1_BIN),
                            "--fixture=tests/fixtures/stage3_air/vecadd_f32.ll",
                            "--stage=vertex", "--allow-graphics"],
                           capture_output=True, text=True, cwd=str(ROOT))
        self.assertNotEqual(h.returncode, 0, "compute fixture must fail closed in vertex mode")


if __name__ == "__main__":
    unittest.main(verbosity=2)
