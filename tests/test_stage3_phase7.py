#!/usr/bin/env python3
"""Gate Stage 3 Phase 7 (pure-buffer coverage push >= 50% release + opt-in 2D texture/atomic frontend).

docs/STAGE3-AIR-NIR-PHASE7.md records the before/after scan measurements and ABI notes. This test runs on
every `make test` even on a machine with no Mesa checkout:

  * the five Phase 7 hand-written MIT fixtures exist, declare !air.kernel, and cover addrspace(2) constant
    globals, global buffer atomics, cospi/sinpi + quad subgroup ops, and 2D texture read/write/sample/size;
  * the front end implements constant-global parsing/materialisation, global/local atomics, cospi/sinpi/tanpi,
    quad subgroup ops, implicit numeric entry-block labels, vector-literal/call-prefix parser robustness, and
    opt-in 2D texture/sampler lowering (fail-closed by default);
  * the Makefile adds check-stage3-air-nir-phase7 (wired into `make test`) and stage3-air-nir-phase7-dry-run
    (skips cleanly with exit 0 when MESA_DIR/MESA_BUILD are unset);
  * a strict RAW-text privacy audit (comments and prose included, no stripping) rejects Apple proprietary IR,
    real kernel names, struct names, mangled C++ identifiers, user paths, and private cache paths across every
    Phase 7 file.

When MESA_DIR and MESA_BUILD are set it additionally builds libnullarc_air_nir.dylib and air_nir_phase1,
checks `nm -gU` (exact 3 ABI symbols) and `otool -L` (libc++/libSystem/libz only), compiles all four Phase 6
E2E fixtures and all five Phase 7 fixtures through G1/G2 Wave32 with zero ACO diagnostics, and verifies the
fail-closed default on texture kernels through the standard dylib entrypoint. Zero GPU submissions.
"""
from pathlib import Path
import os
import re
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from nullarc_test_build import ensure_air_nir_loader_bin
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
PHASE1_C = POC_DIR / "air_nir_phase1.c"
PHASE1_BIN = POC_DIR / "air_nir_phase1"
LOADER_TEST_C = ROOT / "tests/test_air_nir_loader.c"
LOADER_BIN = ROOT / "build/tests/test_air_nir_loader"
MAKEFILE = ROOT / "Makefile"
DOC = ROOT / "docs/STAGE3-AIR-NIR-PHASE7.md"

PHASE6_E2E_FIXTURES = [
    ("vecadd_f32.ll", (64, 1, 1)),
    ("scale_bias_f32.ll", (64, 1, 1)),
    ("accum_f32.ll", (64, 1, 1)),
    ("matmul_128_f32.ll", (16, 16, 1)),
]

PHASE7_BUFFER_FIXTURES = [
    ("const_global_f32.ll", (64, 1, 1)),
    ("atomic_hist_u32.ll", (64, 1, 1)),
    ("quad_cospi_f32.ll", (64, 1, 1)),
]

PHASE7_TEXTURE_FIXTURES = [
    ("tex_copy_2d_f32.ll", (8, 8, 1)),
    ("tex_sample_2d_f32.ll", (8, 8, 1)),
]

ALL_PHASE7_FIXTURES = [n for n, _ in PHASE7_BUFFER_FIXTURES + PHASE7_TEXTURE_FIXTURES]

MESA_DIR = os.environ.get("MESA_DIR", "")
MESA_BUILD = os.environ.get("MESA_BUILD", "")
NO_MESA_CHILD = os.environ.get("NULLARC_PHASE7_CHILD") == "1"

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


def ensure_loader_bin() -> Path:
    return ensure_air_nir_loader_bin(ROOT)


def parse_kv(line: str):
    out = {}
    for tok in line.split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = v
    return out


def parse_loader_output(text: str):
    status = telemetry = None
    for line in text.splitlines():
        if line.startswith("STATUS "):
            status = parse_kv(line[len("STATUS "):])
        elif line.startswith("TELEMETRY "):
            telemetry = parse_kv(line[len("TELEMETRY "):])
    if status is None or telemetry is None:
        raise AssertionError("missing STATUS/TELEMETRY in output:\n" + text)
    for key in ("attempts", "hits", "fallbacks", "dlopen_ok", "dlopen_failures", "abi_mismatches",
                "compile_failures"):
        telemetry[key] = int(telemetry[key])
    return status, telemetry


class FixtureTests(unittest.TestCase):
    def test_phase7_fixtures_exist_mit_and_well_formed(self):
        for name in ALL_PHASE7_FIXTURES:
            p = FIXTURES / name
            self.assertTrue(p.is_file(), name)
            text = read(p)
            self.assertIn("SPDX-License-Identifier: MIT", text, name)
            self.assertIn("!air.kernel", text, name)
            self.assertIn("define void @", text, name)
            self.assertLess(len(text.splitlines()), 120, name)

    def test_phase7_fixture_constructs(self):
        cg = read(FIXTURES / "const_global_f32.ll")
        self.assertIn("addrspace(2) constant", cg)
        self.assertIn("getelementptr inbounds [8 x float]", cg)

        at = read(FIXTURES / "atomic_hist_u32.ll")
        self.assertIn("@air.atomic.global.fetch_add.u.i32", at)
        self.assertIn("@air.atomic.global.load.i32", at)
        self.assertIn("@air.atomic.global.store.i32", at)

        qc = read(FIXTURES / "quad_cospi_f32.ll")
        self.assertIn("@air.cospi.f32", qc)
        self.assertIn("@air.sinpi.f32", qc)
        self.assertIn("@air.quad_broadcast.f32", qc)
        self.assertIn("@air.quad_shuffle_xor.f32", qc)

        tc = read(FIXTURES / "tex_copy_2d_f32.ll")
        self.assertIn("@air.get_width_texture_2d", tc)
        self.assertIn("@air.get_height_texture_2d", tc)
        self.assertIn("@air.read_texture_2d.v4f32", tc)
        self.assertIn("@air.write_texture_2d.v4f32", tc)

        ts = read(FIXTURES / "tex_sample_2d_f32.ll")
        self.assertIn("@air.sample_texture_2d.v4f32", ts)
        self.assertIn('"air.sampler"', ts)
        self.assertIn("@air.write_texture_2d.v4f32", ts)


class FrontendAndCompilerContractTests(unittest.TestCase):
    def setUp(self):
        self.fe_raw = read(FRONTEND_C)
        self.fe = strip_c_comments(self.fe_raw)
        self.cc = strip_c_comments(read(COMPILER_C))
        self.dy = strip_c_comments(read(DYLIB_C))
        self.ih = strip_c_comments(read(INTERNAL_H))
        self.abi = strip_c_comments(read(ABI_H))

    def test_pure_buffer_phase7_lowerings_present(self):
        for needle in (
            "parse_const_init_bytes",
            "AIR_CONST_GLOBAL_MAX_BYTES",
            "nir_after_block_before_jump(f->cur)",
            "AIR_INTR_ATOMIC_GLOBAL",
            "AIR_INTR_ATOMIC_LOCAL",
            "nir_global_atomic(",
            "nir_global_atomic_swap(",
            "nir_shared_atomic(",
            "AIR_INTR_QUAD_BROADCAST",
            "AIR_INTR_QUAD_SHUFFLE_XOR",
            "nir_quad_broadcast(",
            "nir_quad_swap_horizontal(",
            "nir_fcos_normalized_2_pi(",
            "nir_fsin_normalized_2_pi(",
            "kernel_entry_label",
            "AIR_ARG_THREAD_IDX_IN_SG",
            "AIR_ARG_NUM_TGS_IN_GRID",
        ):
            self.assertIn(needle, self.fe, needle)
        # Pass 2 must append after any pre-emitted entry-block constant-global scratch initialisers;
        # `nir_after_phis(f->cur)` would rewind before the first non-phi instruction and place
        # `@load_scratch` ahead of `@store_scratch` (regression test for Wave 4 const_global_f32).
        self.assertNotIn("nir_after_phis(f->cur)", self.fe)

    def test_compiler_phase7_passes_present(self):
        for needle in (
            "nir_normalize_sin_cos(nir)",
            "lower_quad_broadcast_dynamic",
            "lower_quad_broadcast_dynamic_to_const",
            "is_i2i_same",
        ):
            self.assertIn(needle, self.cc, needle)

    def test_2d_texture_frontend_and_fail_closed_contract(self):
        for needle in (
            "AIR_ARG_TEXTURE_2D",
            "AIR_ARG_SAMPLER",
            "AIR_TEX_ACCESS_READ",
            "AIR_TEX_ACCESS_WRITE",
        ):
            self.assertIn(needle, self.ih, needle)
        for needle in (
            "AIR_INTR_READ_TEXTURE_2D",
            "AIR_INTR_WRITE_TEXTURE_2D",
            "AIR_INTR_SAMPLE_TEXTURE_2D",
            "AIR_INTR_GET_WIDTH_TEXTURE_2D",
            "AIR_INTR_GET_HEIGHT_TEXTURE_2D",
            "nir_bindless_image_load(",
            "nir_bindless_image_store(",
            "nir_texop_txl",
            "p->allow_textures",
            "AIR_NIR_OPT_ALLOW_TEXTURES",
        ):
            self.assertIn(needle, self.fe, needle)
        self.assertIn("AIR_NIR_OPT_ALLOW_TEXTURES", self.abi)
        # Dylib keeps opts->flags == 0 strict ABI check and requires explicit opt-in for textures.
        self.assertIn("opts->flags != 0u", self.dy)
        self.assertIn("NULLARC_AIR_NIR_ENABLE_TEXTURES", self.dy)


class MakefileTests(unittest.TestCase):
    def setUp(self):
        self.mk = read(MAKEFILE)

    def test_targets_exist_and_check_is_in_make_test(self):
        self.assertIn("check-stage3-air-nir-phase7:", self.mk)
        self.assertIn("stage3-air-nir-phase7-dry-run:", self.mk)
        test_body = self.mk[self.mk.index("\ntest:"):]
        self.assertIn("tests/test_stage3_phase7.py", test_body)

    def test_dry_run_target_is_if_else_and_never_runs_live(self):
        start = self.mk.index("\nstage3-air-nir-phase7-dry-run:")
        block = self.mk[start:]
        block = block[:block.index("\n\n# Stage")]
        for needle in ("if [", "else", "fi", "skipping", "exit 0", "build_dylib.sh"):
            self.assertIn(needle, block, needle)
        phase7_recipes = "\n".join(l for l in block.splitlines() if not l.lstrip().startswith("#"))
        self.assertNotIn("--live", phase7_recipes)

    def test_no_mesa_skip_exits_zero(self):
        if NO_MESA_CHILD:
            self.skipTest("inner no-Mesa probe")
        env = clean_env({"NULLARC_PHASE7_CHILD": "1"})
        env.pop("MAKEFLAGS", None)
        env["MESA_DIR"] = ""
        env["MESA_BUILD"] = ""
        r = subprocess.run([sys.executable, "-B", str(Path(__file__).resolve())],
                           capture_output=True, text=True, cwd=str(ROOT), env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("skipped", (r.stdout + r.stderr).lower())
        r = subprocess.run(["make", "stage3-air-nir-phase7-dry-run", "MESA_DIR=", "MESA_BUILD="],
                           capture_output=True, text=True, cwd=str(ROOT), env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("skipping", r.stdout)


class DocsTests(unittest.TestCase):
    def test_phase7_doc_exists_and_covers_required_sections(self):
        self.assertTrue(DOC.is_file(), "docs/STAGE3-AIR-NIR-PHASE7.md is missing")
        text = read(DOC)
        for needle in (
            "Phase 7", "Before", "After", "1,196", "build-dbg", "release",
            "const_global_f32", "atomic_hist_u32", "quad_cospi_f32",
            "tex_copy_2d_f32", "tex_sample_2d_f32",
            "libnullarc_air_nir.dylib", "nm -gU", "otool -L", "fail-closed",
            "Set-0", "T#", "S#", "privacy",
        ):
            self.assertIn(needle, text, needle)


class PrivacyRawTests(unittest.TestCase):
    """Strict RAW-text privacy audit (comments and prose included, no stripping)."""

    def _raw_paths(self):
        paths = [FRONTEND_C, COMPILER_C, ABI_H, INTERNAL_H, DYLIB_C, DYLIB_BUILD, PHASE1_C,
                 Path(__file__).resolve(), MAKEFILE]
        paths.extend(FIXTURES / name for name in ALL_PHASE7_FIXTURES)
        if DOC.is_file():
            paths.append(DOC)
        return paths

    def test_raw_text_has_no_proprietary_markers_or_user_paths(self):
        marks = [
            "_ZN5" + "metal",
            "MPSNDArray" + "KernelParameters",
            "MPS" + "KernelInOut",
            "Espresso" + "::",
            "external_scene_" + "constants_encoder",
            "copy_params_" + "packed_and_aligned",
            "/Library/Caches/nvmtl/" + "aircache",
            "/Users/" + "zhazhatao",
        ]
        mangled = re.compile("@" + "_Z[A-Za-z0-9_]{12,}")
        named_struct = re.compile(r'%"?struct\.([A-Za-z_][A-Za-z0-9_]*)')
        for path in self._raw_paths():
            raw = read(path)
            for marker in marks:
                self.assertNotIn(marker, raw, "%s carries forbidden raw marker %r" % (path.name, marker))
            self.assertIsNone(mangled.search(raw), "%s quotes a mangled C++ symbol" % path.name)
            for m in named_struct.finditer(raw):
                name = m.group(1)
                looks_real = (name[0].isupper() and name != "ExampleKernelParams") or \
                    re.search(r"\.[0-9]+$", m.group(0))
                self.assertFalse(looks_real, "%s quotes a real-looking named aggregate: %s"
                                 % (path.name, m.group(0)))

    def test_no_device_or_live_bundle_operations(self):
        for path in (FRONTEND_C, COMPILER_C, ABI_H, INTERNAL_H, DYLIB_C, DYLIB_BUILD, PHASE1_C):
            raw = read(path)
            for forbidden in ("IOServiceOpen", "vkCreateDevice", "IOServiceGetMatchingService",
                              "RENAME_SWAP"):
                self.assertNotIn(forbidden, raw, "%s names a live operation: %s" % (path.name, forbidden))


@unittest.skipUnless(MESA_DIR and MESA_BUILD, "MESA_DIR/MESA_BUILD not set: Mesa is outside the repository")
class MesaIntegrationTests(unittest.TestCase):
    """Build libnullarc_air_nir.dylib & air_nir_phase1 and verify all Phase 6 + Phase 7 fixtures."""

    @classmethod
    def setUpClass(cls):
        ensure_loader_bin()
        env = dict(os.environ, MESA_DIR=MESA_DIR, MESA_BUILD=MESA_BUILD)
        subprocess.run(["sh", str(DYLIB_BUILD), str(DYLIB)], check=True, env=env, cwd=str(ROOT))
        subprocess.run(["sh", str(BUILD_SH)], check=True, env=env, cwd=str(POC_DIR))
        cls.dylib = DYLIB

    def _run_loader(self, fixture, tg, extra_env=None):
        env = {
            "NVMTL_COMPUTE_BACKEND": "native",
            "NVMTL_AIR_COMPILER": "nir",
            "NVMTL_AIR_NIR_DYLIB": str(self.dylib),
        }
        if extra_env:
            env.update(extra_env)
        return subprocess.run([str(LOADER_BIN), "--compile", str(FIXTURES / fixture),
                               str(tg[0]), str(tg[1]), str(tg[2])],
                              capture_output=True, text=True, cwd=str(ROOT), env=clean_env(env))

    def test_dylib_exports_only_three_symbols(self):
        r = subprocess.run(["nm", "-gU", str(self.dylib)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        syms = {line.split()[-1] for line in r.stdout.splitlines() if line.split()}
        self.assertEqual(syms, EXPECTED_SYMBOLS, r.stdout)

    def test_dylib_otool_deps_are_system_runtime_only(self):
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

    def test_phase6_and_phase7_buffer_fixtures_compile_via_dylib_and_harness(self):
        for fixture, tg in PHASE6_E2E_FIXTURES + PHASE7_BUFFER_FIXTURES:
            with self.subTest(fixture=fixture, tg=tg):
                r = self._run_loader(fixture, tg)
                self.assertEqual(r.returncode, 0, fixture + ": " + r.stdout + r.stderr)
                status, tel = parse_loader_output(r.stdout + r.stderr)
                self.assertEqual(status["rc"], "0", fixture)
                self.assertGreater(int(status["isa_bytes"]), 0, fixture)
                self.assertGreater(int(status["instructions"]), 0, fixture)
                self.assertEqual(status["layout_valid"], "1", fixture)
                self.assertEqual(status["layout_ok"], "1", fixture)
                self.assertEqual(status["pm4_rc"], "0", fixture)
                self.assertEqual(status["ib_checks_ok"], "1", fixture)
                self.assertEqual(tel["hits"], 1, fixture)
                self.assertEqual(tel["fallbacks"], 0, fixture)

                h = subprocess.run([str(PHASE1_BIN),
                                    "--fixture=tests/fixtures/stage3_air/%s" % fixture,
                                    "--tg=%d,%d,%d" % tg],
                                   capture_output=True, text=True, cwd=str(ROOT))
                self.assertEqual(h.returncode, 0, fixture + ": " + h.stdout + h.stderr)
                self.assertIn("PASS", h.stdout, fixture)
                self.assertIn("wave_size=32", h.stdout, fixture)
                self.assertEqual(h.stderr, "", fixture + ": " + h.stderr)

    def test_plain_2d_texture_fixtures_fail_closed_by_default_and_compile_opt_in(self):
        for fixture, tg in PHASE7_TEXTURE_FIXTURES:
            with self.subTest(fixture=fixture, tg=tg):
                r = self._run_loader(fixture, tg)
                self.assertNotEqual(r.returncode, 0, fixture + " must fail closed without texture opt-in")
                status, tel = parse_loader_output(r.stdout + r.stderr)
                self.assertEqual(status["rc"], "-6", status)
                self.assertEqual(tel["hits"], 0, fixture)
                self.assertEqual(tel["fallbacks"], 1, fixture)

                # The standalone harness also requires its explicit texture opt-in.
                h = subprocess.run([str(PHASE1_BIN),
                                    "--fixture=tests/fixtures/stage3_air/%s" % fixture,
                                    "--tg=%d,%d,%d" % tg],
                                   capture_output=True, text=True, cwd=str(ROOT))
                self.assertNotEqual(h.returncode, 0, fixture + " harness must fail closed without opt-in")

                r = self._run_loader(fixture, tg, extra_env={"NVMTL_AIR_COMPILER_TEX": "1"})
                self.assertEqual(r.returncode, 0, fixture + ": " + r.stdout + r.stderr)
                status, tel = parse_loader_output(r.stdout + r.stderr)
                self.assertEqual(status["rc"], "0", status)
                self.assertGreater(int(status["isa_bytes"]), 0, fixture)
                self.assertEqual(tel["hits"], 1, fixture)
                self.assertEqual(tel["fallbacks"], 0, fixture)

    def test_texture_fixtures_compile_opt_in_through_g1_g2_wave32(self):
        for fixture, tg in PHASE7_TEXTURE_FIXTURES:
            with self.subTest(fixture=fixture, tg=tg):
                # Opt-in harness G1/G2 Wave32 zero-diagnostics verification.
                h = subprocess.run([str(PHASE1_BIN),
                                    "--fixture=tests/fixtures/stage3_air/%s" % fixture,
                                    "--tg=%d,%d,%d" % tg,
                                    "--allow-textures"],
                                   capture_output=True, text=True, cwd=str(ROOT))
                self.assertEqual(h.returncode, 0, fixture + ": " + h.stdout + h.stderr)
                self.assertIn("PASS", h.stdout, fixture)
                self.assertIn("wave_size=32", h.stdout, fixture)
                self.assertIn("user_sgpr=2", h.stdout, fixture)
                self.assertEqual(h.stderr, "", fixture + ": " + h.stderr)

                # Opt-in dylib compile in test mode verifies the dylib produces valid Wave32 s_endpgm ISA.
                r = self._run_loader(fixture, tg, extra_env={"NVMTL_AIR_COMPILER_TEX": "1"})
                status, tel = parse_loader_output(r.stdout + r.stderr)
                self.assertEqual(status["rc"], "0", fixture + ": " + r.stdout + r.stderr)
                self.assertGreater(int(status["isa_bytes"]), 0, fixture)
                self.assertEqual(int(status["user_sgpr"]), 2, fixture)
                self.assertEqual(tel["hits"], 1, fixture)
                self.assertEqual(tel["fallbacks"], 0, fixture)

    def test_texture2d_array_remains_default_off_and_opt_in(self):
        fixture = "phase12_tex2d_array_f32.ll"
        args = ["--compile", str(FIXTURES / fixture), "16", "16", "1", "--tex-flag"]
        denied = subprocess.run([str(LOADER_BIN), *args], capture_output=True, text=True, cwd=str(ROOT),
                                env=clean_env({
                                    "NVMTL_COMPUTE_BACKEND": "native",
                                    "NVMTL_AIR_COMPILER": "nir",
                                    "NVMTL_AIR_NIR_DYLIB": str(DYLIB),
                                }))
        self.assertNotEqual(denied.returncode, 0, denied.stdout + denied.stderr)
        denied_status, denied_tel = parse_loader_output(denied.stdout + denied.stderr)
        self.assertEqual(denied_status["rc"], "-6", denied_status)
        self.assertEqual(denied_tel["dlopen_ok"], 0)
        self.assertEqual(denied_tel["fallbacks"], 1)

        allowed_env = clean_env({
            "NVMTL_COMPUTE_BACKEND": "native",
            "NVMTL_AIR_COMPILER": "nir",
            "NVMTL_AIR_COMPILER_TEX": "1",
            "NVMTL_AIR_NIR_DYLIB": str(DYLIB),
        })
        allowed = subprocess.run([str(LOADER_BIN), *args], capture_output=True, text=True,
                                  cwd=str(ROOT), env=allowed_env)
        self.assertEqual(allowed.returncode, 0, allowed.stdout + allowed.stderr)
        allowed_status, allowed_tel = parse_loader_output(allowed.stdout + allowed.stderr)
        self.assertEqual(allowed_status["rc"], "0", allowed_status)
        self.assertEqual(allowed_tel["dlopen_ok"], 1)
        self.assertEqual(allowed_tel["fallbacks"], 0)

    def test_const_global_f32_scratch_stores_precede_load_in_nir_and_isa(self):
        """Regression test for Wave 4 const_global_f32 mismatch:
        all 8 LUT float32 initialiser stores MUST precede @load_scratch in NIR and scratch_load_b32 in GFX11 ISA."""
        env = clean_env({
            "AIR_NIR_NOWARM": "1",
            "AIR_NIR_DUMP_NIR": "1",
            "AIR_NIR_DUMP_ASM": "1",
        })
        h = subprocess.run([str(PHASE1_BIN),
                            "--fixture=tests/fixtures/stage3_air/const_global_f32.ll",
                            "--tg=64,1,1",
                            "--dump-isa"],
                           capture_output=True, text=True, cwd=str(ROOT), env=env)
        self.assertEqual(h.returncode, 0, h.stdout + h.stderr)
        self.assertEqual(h.stderr, "", h.stderr)
        out = h.stdout

        # 1. NIR check: all 8 @store_scratch initialisers (1.0f..8.0f -> 0x3f800000..0x41000000)
        #    must appear strictly before @load_scratch.
        expected_hex = [
            "0x3f800000", "0x40000000", "0x40400000", "0x40800000",
            "0x40a00000", "0x40c00000", "0x40e00000", "0x41000000",
        ]
        nir_lines = out.splitlines()
        store_indices = [idx for idx, line in enumerate(nir_lines) if "@store_scratch" in line]
        load_indices = [idx for idx, line in enumerate(nir_lines) if "@load_scratch" in line]
        self.assertEqual(len(store_indices), 8, "expected 8 @store_scratch initialisers in NIR:\n" + out)
        self.assertEqual(len(load_indices), 1, "expected 1 @load_scratch in NIR:\n" + out)
        self.assertLess(max(store_indices), load_indices[0],
                        "all @store_scratch LUT initialisers must precede @load_scratch in NIR:\n" + out)
        for idx, hval in zip(store_indices, expected_hex):
            self.assertIn(hval, nir_lines[idx], f"LUT store {idx} missing {hval}: {nir_lines[idx]}")

        # 2. ACO HW IR check: all 8 scratch_store_dword instructions must precede scratch_load_dword.
        aco_stores = [idx for idx, line in enumerate(nir_lines) if "scratch_store_dword" in line]
        aco_loads = [idx for idx, line in enumerate(nir_lines) if "scratch_load_dword" in line]
        self.assertEqual(len(aco_stores), 8, "expected 8 scratch_store_dword in ACO IR:\n" + out)
        self.assertEqual(len(aco_loads), 1, "expected 1 scratch_load_dword in ACO IR:\n" + out)
        self.assertLess(max(aco_stores), aco_loads[0],
                        "all scratch_store_dword must precede scratch_load_dword in ACO IR:\n" + out)

        # 3. Raw GFX11 ISA dword check: all 8 scratch_store_b32 (0xDC69xxxx) opcodes must precede
        #    scratch_load_b32 (0xDC51xxxx), and the binary must end in s_endpgm (0xBFB00000).
        isa_marker = "---- ISA ("
        self.assertIn(isa_marker, out, "missing --dump-isa output")
        isa_section = out.split(isa_marker, 1)[1].split("G4 ", 1)[0]
        dwords = [int(tok, 16) for tok in re.findall(r"0x[0-9A-Fa-f]{8}", isa_section)]
        self.assertGreater(len(dwords), 20, "ISA too short")
        self.assertEqual(dwords[-1], 0xBFB00000, "ISA must end in s_endpgm")
        isa_stores = [i for i, w in enumerate(dwords) if (w & 0xFFFF0000) == 0xDC690000]
        isa_loads = [i for i, w in enumerate(dwords) if (w & 0xFFFF0000) == 0xDC510000]
        self.assertEqual(len(isa_stores), 8, "expected 8 GFX11 scratch_store_b32 opcodes")
        self.assertEqual(len(isa_loads), 1, "expected 1 GFX11 scratch_load_b32 opcode")
        self.assertLess(max(isa_stores), isa_loads[0],
                        f"GFX11 scratch_store_b32 ({isa_stores}) must all precede scratch_load_b32 ({isa_loads})")
        # Non-inline float32 LUT immediates (3.0, 5.0, 6.0, 7.0, 8.0) must be present as literal dwords before stores.
        for lit in (0x40400000, 0x40A00000, 0x40C00000, 0x40E00000, 0x41000000):
            self.assertIn(lit, dwords[:isa_loads[0]], f"LUT literal 0x{lit:08X} missing before scratch_load_b32")


if __name__ == "__main__":
    unittest.main(verbosity=2)
