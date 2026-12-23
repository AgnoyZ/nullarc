#!/usr/bin/env python3
"""Gate Stage 3 3D Graphics Extension & Dual-Tree 3D Fixtures (Item 161).

Covers:
  * 3 MIT synthetic 3D AIR fixtures for Native Render G2:
      - `gfx_vs_3d_vbo_color.ll` (NGG-VS reading clip-space pos + vertex color from a 64-bit BDA
        vertex buffer via `air.buffer` + `air.vertex_id` -> `USER_DATA_GS[0..1]`, exporting
        `[[position]]` and `color` varying `attr0` through the GFX11 attribute ring);
      - `gfx_ps_3d_vertex_color.ll` (PS interpolating `attr0` with `PERSP_CENTER_ENA=0x2` and
        exporting to `MRT0`);
      - `gfx_ps_3d_mrt2_color.ll` (PS exporting `MRT0` color and `MRT1` complementary
        `(1-r, 1-g, 1-b, 1)` with `SPI_SHADER_COL_FORMAT=0x44`, `CB_SHADER_MASK=0xFF`).
  * Minimal Stage 3 AIR->NIR frontend/compiler extension contract:
      - up to 2 render targets (`FRAG_RESULT_DATA0 + rt`, rt 0..1); > MRT1 still fails closed;
      - `ps_num_mrt` metadata drives `spi_shader_col_format` (`0x04` single-RT byte-identical,
        `0x44` for MRT0+MRT1), `early_opts.color_mask` (`0xF` vs `0xFF`), and `cb_shader_mask`
        (`0x0F` vs `0xFF`);
      - existing VS VBO BDA / vertex_id handling remains intact.
  * Makefile targets `check-stage3-3d-graphics`, `test-stage3-3d-graphics`, and
    `stage3-3d-graphics-dry-run` wired into `make test` (skips cleanly without Mesa, never runs live).
  * Strict RAW-text privacy audit across the 3D fixtures, compiler extension, probe, test, and docs.

When MESA_DIR and MESA_BUILD are set, builds `libnullarc_air_nir.dylib` + `air_nir_phase1`, checks
`nm -gU` (exact 6 exports) and `otool -L` (3 system libs), compiles all 3 new 3D fixtures and all 4
existing Phase 9 fixtures with zero ACO diagnostics (stderr empty), verifies exact G2 register
metadata, and verifies canonical `--dump-isa` output SHA-256 hashes. Running this test against both
`build-dbg` and `build` proves 100% dual-tree byte parity and that the existing 4 fixtures remain
byte-identical. Zero GPU submissions.
"""
from pathlib import Path
import hashlib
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
ABI_H = POC_DIR / "air_nir_abi.h"
INTERNAL_H = POC_DIR / "air_nir_internal.h"
DYLIB_C = POC_DIR / "air_nir_dylib.c"
DYLIB_BUILD = POC_DIR / "build_dylib.sh"
DYLIB = POC_DIR / "libnullarc_air_nir.dylib"
BUILD_SH = POC_DIR / "build.sh"
PHASE1_BIN = POC_DIR / "air_nir_phase1"
MAKEFILE = ROOT / "Makefile"
DOC = ROOT / "docs/NATIVE-RENDER-G2-3D-PIPELINE.md"
PROBE_C = ROOT / "tools/native_render_g2_probe.c"
PROBE_TEST_C = ROOT / "tests/test_native_render_g2_probe.c"
G2_C = ROOT / "src/nmplugin/nvmtl_native_render_g2.c"
G2_H = ROOT / "src/nmplugin/nvmtl_native_render_g2.h"
G2_TEST_C = ROOT / "tests/test_native_render_g2.c"

NEW_3D_FIXTURES = [
    ("gfx_vs_3d_vbo_color.ll", "vertex", False),
    ("gfx_ps_3d_vertex_color.ll", "fragment", False),
    ("gfx_ps_3d_mrt2_color.ll", "fragment", False),
]

EXISTING_PHASE9_FIXTURES = [
    ("gfx_vs_quad_pos_uv.ll", "vertex", False),
    ("gfx_ps_solid_color.ll", "fragment", False),
    ("gfx_ps_textured_quad.ll", "fragment", True),
    ("gfx_ps_rounded_rect_mask.ll", "fragment", False),
]

# Canonical `--dump-isa` output SHA-256 (excluding the non-deterministic `G4 ...ms` timing line).
# Identical on both Mesa `build-dbg` and `build` trees; existing 4 fixtures are byte-identical to main.
PINNED_CANONICAL_SHA256 = {
    "gfx_vs_3d_vbo_color.ll": "68957763f5d571ae079a5cb8aad86cb9b28f340ec1a3829ef3e3ab9ec94c3e0e",
    "gfx_ps_3d_vertex_color.ll": "f84754a0e92053bbf526ea1456006a8f1b020e08fc971a92f662425a5c4998ef",
    "gfx_ps_3d_mrt2_color.ll": "3c0c54e22b67e5076a67db33939e33c080c8b798395513677083d5435f8621a4",
    "gfx_vs_quad_pos_uv.ll": "9db47078320a0fdc23248329283973e382b68bb747892dfd49a3750a9fc6e096",
    "gfx_ps_solid_color.ll": "e4b77995ae4fd76d65413a7158117653b60fa477ab73691a528f5e26c4e4707b",
    # Wave 16 W16-NM1: implicit-LOD sample_texture_2d (is_lod=false) now lowers to nir_texop_tex
    # instead of txl; the ISA hash was refreshed while instruction count/rsrc metadata stayed identical.
    "gfx_ps_textured_quad.ll": "ca76927ebb93707b4156f0f83e491efe15717d71886e29bcfd048323f6e84c8a",
    "gfx_ps_rounded_rect_mask.ll": "c195c9ad287e36515cd4427acb53804c0650b18f9453b1c1e9fd1c4795b7cca2",
}

MESA_DIR = os.environ.get("MESA_DIR", "")
MESA_BUILD = os.environ.get("MESA_BUILD", "")
NO_MESA_CHILD = os.environ.get("NULLARC_3D_FIXTURES_CHILD") == "1"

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
           if not k.startswith("NVMTL_") and k not in ("AIR_NIR_DUMP_ASM",)}
    if extra:
        env.update(extra)
    return env


class Stage3_3DFixtureTests(unittest.TestCase):
    def test_3d_fixtures_exist_mit_and_well_formed(self):
        vs_text = read(FIXTURES / "gfx_vs_3d_vbo_color.ll")
        for needle in ("SPDX-License-Identifier: MIT", "!air.vertex", "air.position",
                       "air.vertex_output", "air.buffer", "air.vertex_id",
                       "%struct.vtx3d", "ptr addrspace(1)", "@gfx_vs_3d_vbo_color"):
            self.assertIn(needle, vs_text, needle)
        self.assertNotIn("!air.kernel", vs_text)

        ps1_text = read(FIXTURES / "gfx_ps_3d_vertex_color.ll")
        for needle in ("SPDX-License-Identifier: MIT", "!air.fragment", "air.render_target",
                       "air.fragment_input", "air.perspective", "air.center",
                       "@gfx_ps_3d_vertex_color"):
            self.assertIn(needle, ps1_text, needle)
        self.assertNotIn("!air.kernel", ps1_text)
        self.assertEqual(len(re.findall(r'!"air\.render_target", i32 0', ps1_text)), 1)
        self.assertNotIn('"air.render_target", i32 1', ps1_text)

        ps2_text = read(FIXTURES / "gfx_ps_3d_mrt2_color.ll")
        for needle in ("SPDX-License-Identifier: MIT", "!air.fragment", "air.render_target",
                       "air.fragment_input", "air.perspective", "air.center",
                       "@gfx_ps_3d_mrt2_color", "fsub fast float", "<{ <4 x float>, <4 x float> }>"):
            self.assertIn(needle, ps2_text, needle)
        self.assertNotIn("!air.kernel", ps2_text)
        self.assertIn('!"air.render_target", i32 0', ps2_text)
        self.assertIn('!"air.render_target", i32 1', ps2_text)
        self.assertEqual(len(re.findall(r'!"air\.render_target"', ps2_text)), 2)
        # Complementary MRT1: 1.0 - r/g/b, alpha 1.0.
        self.assertEqual(len(re.findall(r"fsub fast float 1\.000000e\+00", ps2_text)), 3)


class Stage3_3DExtensionContractTests(unittest.TestCase):
    def setUp(self):
        self.ih = strip_c_comments(read(INTERNAL_H))
        self.fe = strip_c_comments(read(FRONTEND_C))
        self.cc = strip_c_comments(read(COMPILER_C))

    def test_internal_header_tracks_mrt_count(self):
        self.assertIn("unsigned ps_num_mrt;", self.ih)
        self.assertIn("1 or 2", read(INTERNAL_H))

    def test_frontend_supports_two_render_targets_and_keeps_single_rt_default(self):
        for needle in (
            "om->rt_index > 7u",
            "const unsigned rt = om->rt_index;",
            "sem.location = FRAG_RESULT_DATA0 + rt;",
            "BITFIELD64_BIT(FRAG_RESULT_DATA0 + rt)",
            "if (rt < 0)",
            "if (rt > 7)",
            "om->rt_index = (unsigned)rt;",
            "sh->ps_num_mrt = 1u;",
            "sh->ps_num_mrt = rt + 1u;",
            "sh->ps_spi_col_format |= 4u << (rt * 4u);",
            "sh->ps_cb_shader_mask |= 0xFu << (rt * 4u);",
            "sh->ps_color_mask |= 0xFu << (rt * 4u);",
            # Existing VS VBO BDA / vertex_id support retained.
            "AIR_ARG_VERTEX_ID",
            "nir_load_vertex_id_zero_base",
            "VARYING_SLOT_POS",
            "VARYING_SLOT_VAR0",
        ):
            self.assertIn(needle, self.fe, needle)
        self.assertNotIn("only single color render target (MRT0) is supported", self.fe)

    def test_compiler_widens_color_mask_only_for_mrt2(self):
        for needle in (
            "early_opts.color_mask = sh->ps_color_mask;",
            "stats->cb_shader_mask = sh->ps_cb_shader_mask;",
            "stats->spi_shader_col_format = sh->ps_spi_col_format;",
            "ac_nir_lower_ps_early",
            "ac_nir_lower_ps_late",
            "derive_gfx_rsrc_and_meta",
        ):
            self.assertIn(needle, self.cc, needle)


class MakefileAndDocsTests(unittest.TestCase):
    def setUp(self):
        self.mk = read(MAKEFILE)

    def _3d_block(self) -> str:
        start = self.mk.index("\ncheck-stage3-3d-graphics:")
        end = self.mk.find("\n# Stage", start + 1)
        return self.mk[start:end] if end != -1 else self.mk[start:]

    def test_3d_targets_exist_and_check_is_in_make_test(self):
        for target in (
            "check-stage3-3d-graphics:",
            "test-stage3-3d-graphics:",
            "stage3-3d-graphics-dry-run:",
            "check-native-render-g2-compile:",
            "test-native-render-g2:",
            "test-native-render-g2-probe:",
            "build/native_render_g2_probe:",
            "$(TEST_BIN_DIR)/test_native_render_g2_probe:",
        ):
            self.assertIn(target, self.mk, target)
        test_body = self.mk[self.mk.index("\ntest:"):]
        self.assertIn("tests/test_stage3_3d_fixtures.py", test_body)

    def test_3d_dry_run_skips_without_mesa_and_never_runs_live(self):
        block = self._3d_block()
        for needle in ("if [", "else", "fi", "skipping", "exit 0"):
            self.assertIn(needle, block, needle)
        recipes = "\n".join(l for l in block.splitlines() if not l.lstrip().startswith("#"))
        self.assertNotIn("--live --i-understand-live-gpu", recipes)
        self.assertNotIn("--live", recipes)

    def test_no_mesa_skip_exits_zero(self):
        if NO_MESA_CHILD:
            self.skipTest("inner no-Mesa probe")
        env = clean_env({"NULLARC_3D_FIXTURES_CHILD": "1"})
        env.pop("MAKEFLAGS", None)
        env["MESA_DIR"] = ""
        env["MESA_BUILD"] = ""
        r = subprocess.run([sys.executable, "-B", str(Path(__file__).resolve())],
                           capture_output=True, text=True, cwd=str(ROOT), env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("skipped", (r.stdout + r.stderr).lower())
        r = subprocess.run(["make", "stage3-3d-graphics-dry-run", "MESA_DIR=", "MESA_BUILD="],
                           capture_output=True, text=True, cwd=str(ROOT), env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("skipping", r.stdout)

    def test_g2_doc_covers_audit_invariants_shaders_and_probe(self):
        self.assertTrue(DOC.is_file(), "docs/NATIVE-RENDER-G2-3D-PIPELINE.md is missing")
        text = read(DOC)
        for needle in (
            "Item 161", "SW_64KB_Z_X", "SW_MODE", "64 KiB", "ADDR_SW_LINEAR",
            "GE_PC_ALLOC", "OVERSUB_EN", "LATE_ALLOC_GS", "PWS_ENABLE",
            "SPI_PS_INPUT_ENA", "0x0F00", "0x1000", "SPI_BARYC_CNTL",
            "gfx_vs_3d_vbo_color", "gfx_ps_3d_vertex_color", "gfx_ps_3d_mrt2_color",
            "0x44", "0xFF", "MRT0", "MRT1",
            "build-dbg", "parity", "byte-identical",
            "native_render_g2_probe", "3d-indexed-triangle-color", "3d-depth-occlusion",
            "3d-mrt2-dual-target", "3d-fallback-rejection",
            "138", "234", "test_native_render_g2_probe", "test_stage3_3d_fixtures.py",
        ):
            self.assertIn(needle, text, needle)


class PrivacyRawTests(unittest.TestCase):
    """Strict RAW-text privacy audit across every Item 161 file."""

    def _raw_paths(self):
        paths = [
            FRONTEND_C, COMPILER_C, INTERNAL_H, MAKEFILE,
            PROBE_C, PROBE_TEST_C, G2_C, G2_H, G2_TEST_C,
            Path(__file__).resolve(), DOC,
        ]
        paths.extend(FIXTURES / name for name, _, _ in NEW_3D_FIXTURES)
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
        user_path_re = re.compile(r"(/Users/|/home/)[A-Za-z0-9._-]")
        mangled = re.compile("@" + "_Z[A-Za-z0-9_]{12,}")
        for path in self._raw_paths():
            raw = read(path)
            for marker in marks:
                self.assertNotIn(marker, raw, "%s carries forbidden raw marker %r" % (path.name, marker))
            self.assertIsNone(user_path_re.search(raw), "%s contains an absolute user path" % path.name)
            self.assertIsNone(mangled.search(raw), "%s quotes a mangled C++ symbol" % path.name)

    def test_no_device_or_live_bundle_operations_in_compiler_or_docs(self):
        for path in (FRONTEND_C, COMPILER_C, INTERNAL_H, DOC):
            raw = read(path)
            for forbidden in ("IOServiceOpen", "vkCreateDevice", "IOServiceGetMatchingService", "RENAME_SWAP"):
                self.assertNotIn(forbidden, raw, "%s names a live operation: %s" % (path.name, forbidden))


@unittest.skipUnless(MESA_DIR and MESA_BUILD, "MESA_DIR/MESA_BUILD not set: Mesa is outside the repository")
class MesaDualTree3DIntegrationTests(unittest.TestCase):
    """Build dylib + harness and verify all 3D + existing Phase 9 fixtures on this Mesa tree."""

    @classmethod
    def setUpClass(cls):
        env = dict(os.environ, MESA_DIR=MESA_DIR, MESA_BUILD=MESA_BUILD)
        subprocess.run(["sh", str(DYLIB_BUILD), str(DYLIB)], check=True, env=env, cwd=str(ROOT))
        subprocess.run(["sh", str(BUILD_SH)], check=True, env=env, cwd=str(POC_DIR))

    def test_dylib_exports_exact_six_symbols_and_three_system_libs(self):
        r = subprocess.run(["nm", "-gU", str(DYLIB)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        syms = {line.split()[-1] for line in r.stdout.splitlines() if line.split()}
        self.assertEqual(syms, EXPECTED_SYMBOLS, r.stdout)

        r = subprocess.run(["otool", "-L", str(DYLIB)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        lines = [l.strip() for l in r.stdout.splitlines() if l.strip()]
        deps = []
        for line in lines[1:]:
            path = line.split(" ", 1)[0]
            if path.rstrip(":") == str(DYLIB) or path.endswith("libnullarc_air_nir.dylib"):
                continue
            deps.append(path)
        self.assertEqual({Path(p).name for p in deps}, ALLOWED_DEPS, r.stdout)
        self.assertEqual(len(deps), 3, r.stdout)
        for p in deps:
            self.assertTrue(p.startswith("/usr/lib/"), p)

    def test_all_seven_graphics_fixtures_match_pinned_dual_tree_hash_and_metadata(self):
        expected_needles = {
            "gfx_vs_3d_vbo_color.ll": (
                "PASS insn=156 vgprs=32 sgprs=108 lds=0 user_sgpr=6 scratch=3072",
                "rsrc=082C0003/0000000D/003FFFFF/03800001 wave_size=32 exec_size=624",
                "vs_out_cfg=00000000 pos_fmt=00000004 pa_cl_vs_out=00000000 params=1 attr_ring=1",
            ),
            "gfx_ps_3d_vertex_color.ll": (
                "PASS insn=30 vgprs=16 sgprs=108 lds=0 user_sgpr=0 scratch=0",
                "rsrc=002CC001/00000000/007F003F/00030000 wave_size=32 exec_size=120",
                "ps_in_ena=00000002 ps_in_addr=00000002 ps_in_ctrl=00008001 col_fmt=00000004 "
                "cb_mask=0000000F baryc=00020000 db_ctrl=00000010 interp=1 discard=0 tex=0",
            ),
            "gfx_ps_3d_mrt2_color.ll": (
                "PASS insn=152 vgprs=32 sgprs=108 lds=0 user_sgpr=0 scratch=3072",
                "rsrc=002C0003/00000001/007F003F/00070000 wave_size=32 exec_size=608",
                "ps_in_ena=00000002 ps_in_addr=00000002 ps_in_ctrl=00008001 col_fmt=00000044 "
                "cb_mask=000000FF baryc=00020000 db_ctrl=00000010 interp=1 discard=0 tex=0",
            ),
            "gfx_vs_quad_pos_uv.ll": (
                "PASS insn=150 vgprs=32 sgprs=108 lds=0 user_sgpr=6 scratch=2304",
                "rsrc=082C0003/0000000D/003FFFFF/03800001 wave_size=32 exec_size=600",
                "vs_out_cfg=00000000 pos_fmt=00000004 pa_cl_vs_out=00000000 params=1 attr_ring=1",
            ),
            "gfx_ps_solid_color.ll": (
                "PASS insn=9 vgprs=16 sgprs=108 lds=0 user_sgpr=2 scratch=0",
                "rsrc=002C0001/00000004/007F003F/00020000 wave_size=32 exec_size=36",
                "ps_in_ena=00000002 ps_in_addr=00000002 ps_in_ctrl=00008000 col_fmt=00000004 "
                "cb_mask=0000000F baryc=00020000 db_ctrl=00000010 interp=0 discard=0 tex=0",
            ),
            "gfx_ps_textured_quad.ll": (
                "PASS insn=63 vgprs=16 sgprs=108 lds=0 user_sgpr=4 scratch=1024",
                "rsrc=022CC001/00000009/007F003F/00040000 wave_size=32 exec_size=252",
                "ps_in_ena=00000002 ps_in_addr=00000002 ps_in_ctrl=00008001 col_fmt=00000004 "
                "cb_mask=0000000F baryc=00020000 db_ctrl=00000010 interp=1 discard=0 tex=1",
            ),
            "gfx_ps_rounded_rect_mask.ll": (
                "PASS insn=60 vgprs=16 sgprs=108 lds=0 user_sgpr=2 scratch=0",
                "rsrc=002CC001/00000004/007F003F/00040000 wave_size=32 exec_size=240",
                "ps_in_ena=00000F02 ps_in_addr=00000F02 ps_in_ctrl=00008000 col_fmt=00000004 "
                "cb_mask=0000000F baryc=00000000 db_ctrl=00000050 interp=0 discard=1 tex=0",
            ),
        }
        for fixture, stage, need_tex in NEW_3D_FIXTURES + EXISTING_PHASE9_FIXTURES:
            with self.subTest(fixture=fixture, mesa_build=MESA_BUILD):
                cmd = [
                    str(PHASE1_BIN),
                    "--fixture=tests/fixtures/stage3_air/%s" % fixture,
                    "--stage=%s" % stage,
                    "--allow-graphics", "--dump-isa",
                ]
                if need_tex:
                    cmd.append("--allow-textures")
                h = subprocess.run(cmd, capture_output=True, text=True, cwd=str(ROOT), env=clean_env())
                # rc=0 and empty stderr proves zero ACO diagnostics.
                self.assertEqual(h.returncode, 0, fixture + ": " + h.stdout + h.stderr)
                self.assertEqual(h.stderr, "", fixture + ": " + h.stderr)
                self.assertIn("PASS", h.stdout, fixture)
                self.assertIn("---- ISA (", h.stdout, fixture)
                for needle in expected_needles[fixture]:
                    self.assertIn(needle, h.stdout, fixture + ": " + needle)

                canonical = "".join(line + "\n" for line in h.stdout.splitlines()
                                    if not line.startswith("G4 "))
                got = hashlib.sha256(canonical.encode("utf-8")).hexdigest()
                self.assertEqual(got, PINNED_CANONICAL_SHA256[fixture],
                                 "%s canonical --dump-isa hash drifted (dual-tree parity / existing baseline)" % fixture)

    def test_3d_shaders_asm_inspection_and_aco_zero_diagnostics(self):
        # Run with AIR_NIR_DUMP_ASM=1 to inspect ACO disassembly for the 3 new 3D shaders.
        env = clean_env({"AIR_NIR_DUMP_ASM": "1"})
        cases = [
            ("gfx_vs_3d_vbo_color.ll", "vertex", (
                "PASS", "wave_size=32", "rsrc=082C0003/0000000D/003FFFFF/03800001",
                "scratch=3072", "user_sgpr=6",
                # SGPR/VGPR contract: attr-ring V# moved s[10:13] -> s[12:15]; VBO BDA at s[8:9].
                "%0:s[14-15] = s_mov_b64 %0:s[12-13]",
                "%0:s[12-13] = s_mov_b64 %0:s[10-11]",
                "global_load_dwordx4", "s[8-9]",
                "buffer_store_dwordx4", "s[12-15]", "idxen swizzled",
                "done pos0", "s_endpgm",
            )),
            ("gfx_ps_3d_vertex_color.ll", "fragment", (
                "PASS", "wave_size=32", "rsrc=002CC001/00000000/007F003F/00030000",
                "ps_in_ena=00000002", "col_fmt=00000004", "cb_mask=0000000F", "baryc=00020000",
                "lds_param_load", "attr0.x", "v_interp_p10_f32_inreg",
                "v_fma_mix", "done vm mrt0", "s_endpgm",
            )),
            ("gfx_ps_3d_mrt2_color.ll", "fragment", (
                "PASS", "wave_size=32", "rsrc=002C0003/00000001/007F003F/00070000",
                "ps_in_ena=00000002", "col_fmt=00000044", "cb_mask=000000FF", "baryc=00020000",
                "lds_param_load", "v_interp_p10_f32_inreg", "v_interp_p2_f32_inreg",
                "v_cvt_pkrtz_f16_f32", "mrt0", "mrt1", "done vm mrt1", "s_endpgm",
            )),
        ]
        for fixture, stage, needles in cases:
            with self.subTest(fixture=fixture, mesa_build=MESA_BUILD):
                h = subprocess.run([str(PHASE1_BIN),
                                    "--fixture=tests/fixtures/stage3_air/%s" % fixture,
                                    "--stage=%s" % stage, "--allow-graphics"],
                                   capture_output=True, text=True, cwd=str(ROOT), env=env)
                self.assertEqual(h.returncode, 0, fixture + ": " + h.stdout + h.stderr)
                self.assertEqual(h.stderr, "", fixture + ": " + h.stderr)
                asm = h.stdout.replace("\x00", "")
                for needle in needles:
                    self.assertIn(needle, asm, fixture + ": " + needle)
                # GFX11 SPI_PS_INPUT_ENA/ADDR invariant on the PS fixtures.
                if stage == "fragment":
                    for reg in ("ps_in_ena", "ps_in_addr"):
                        m = re.search(rf"{reg}=([0-9A-Fa-f]{{8}})", asm)
                        self.assertIsNotNone(m, f"{fixture}: missing {reg}")
                        val = int(m.group(1), 16)
                        self.assertNotEqual(val & 0x00FF, 0)
                        if val & (1 << 11):
                            self.assertNotEqual(val & 0x000F, 0)
                    self.assertNotIn("s_andn2_b32 exec_lo, exec_lo, exec_lo", asm, fixture)
                else:
                    # VS scratch store + export must be present and unconditional.
                    self.assertIn("scratch_store_dword", asm, fixture)
                    self.assertIn("exp ", asm, fixture)

    def test_3d_fixtures_fail_closed_without_opt_in(self):
        for fixture, stage, _ in NEW_3D_FIXTURES:
            with self.subTest(fixture=fixture):
                # 1. Graphics fixture rejected in compute-only mode.
                h = subprocess.run([str(PHASE1_BIN),
                                    "--fixture=tests/fixtures/stage3_air/%s" % fixture],
                                   capture_output=True, text=True, cwd=str(ROOT), env=clean_env())
                self.assertNotEqual(h.returncode, 0, fixture + " must fail closed in compute mode")
                self.assertIn("FAIL", h.stdout)

                # 2. Stage without --allow-graphics rejected fail-closed.
                h = subprocess.run([str(PHASE1_BIN),
                                    "--fixture=tests/fixtures/stage3_air/%s" % fixture,
                                    "--stage=%s" % stage],
                                   capture_output=True, text=True, cwd=str(ROOT), env=clean_env())
                self.assertNotEqual(h.returncode, 0, fixture + " without --allow-graphics must fail closed")
                self.assertIn("AIR_NIR_OPT_ALLOW_GRAPHICS", h.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
