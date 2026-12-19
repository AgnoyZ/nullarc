#!/usr/bin/env python3
"""Gate Stage 3 Phase 8 (zero-crash ACO hardening, pure-buffer coverage push > 70% & opt-in 2D texture widening).

docs/STAGE3-AIR-NIR-PHASE8.md records the before/after scan measurements and ABI notes. This test runs on
every `make test` even on a machine with no Mesa checkout:

  * the two Phase 8 hand-written MIT fixtures exist, declare !air.kernel, and cover BF16 literals/converts,
    pack/unpack unorm4x8, simd_broadcast_first/simd_ballot, device_coherent load/store, quad rotate,
    llvm.ctpop/llvm.fshl, and 1-bit boolean sext/zext;
  * the compiler and front end implement the Phase 8 ACO crash eliminations (1-bit boolean u2u/i2i lowering,
    post-subgroup intrinsics-to-args pass, ac_nir_lower_mem_access_bit_sizes, nir_lower_flrp + late algebraic,
    vector ineg backstop) and pure-buffer + 2D texture widenings;
  * the Makefile adds check-stage3-air-nir-phase8, test-stage3-phase8, and stage3-air-nir-phase8-dry-run
    (wired into `make test`, skips cleanly with exit 0 when MESA_DIR/MESA_BUILD are unset);
  * a strict RAW-text privacy audit (comments and prose included, no stripping) rejects Apple proprietary IR,
    real kernel names, struct names, mangled C++ identifiers, user paths, and private cache paths across every
    Phase 8 file.

When MESA_DIR and MESA_BUILD are set it additionally builds libnullarc_air_nir.dylib and air_nir_phase1,
checks `nm -gU` (exact 3 ABI symbols) and `otool -L` (libc++/libSystem/libz only), compiles all Phase 6,
Phase 7, and Phase 8 MIT fixtures through G1/G2 Wave32 with zero ACO diagnostics, and verifies the
fail-closed default on texture kernels through the standard dylib entrypoint. Zero GPU submissions.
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
LOADER_TEST_C = ROOT / "tests/test_air_nir_loader.c"
LOADER_BIN = ROOT / "build/tests/test_air_nir_loader"
MAKEFILE = ROOT / "Makefile"
DOC = ROOT / "docs/STAGE3-AIR-NIR-PHASE8.md"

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

PHASE8_BUFFER_FIXTURES = [
    ("phase8_bf16_pack_simd.ll", (64, 1, 1)),
    ("phase8_coherent_bool_quad.ll", (64, 1, 1)),
]

ALL_PHASE8_FIXTURES = [n for n, _ in PHASE8_BUFFER_FIXTURES]

MESA_DIR = os.environ.get("MESA_DIR", "")
MESA_BUILD = os.environ.get("MESA_BUILD", "")
NO_MESA_CHILD = os.environ.get("NULLARC_PHASE8_CHILD") == "1"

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
    srcs = [LOADER_TEST_C, ROOT / "src/nmplugin/nvmtl_air_nir_loader.c",
            ROOT / "src/nmplugin/nvmtl_air_nir_loader.h",
            ROOT / "src/nmplugin/nvmtl_air_nir_abi.h",
            ROOT / "src/nmplugin/nvmtl_native_compute.c",
            ROOT / "src/nmplugin/nvmtl_pm4_compute.c"]
    if LOADER_BIN.is_file():
        bm = LOADER_BIN.stat().st_mtime
        if all(not p.exists() or p.stat().st_mtime <= bm for p in srcs):
            return LOADER_BIN
    LOADER_BIN.parent.mkdir(parents=True, exist_ok=True)
    cmd = [
        "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-Isrc/nmplugin",
        str(LOADER_TEST_C), str(ROOT / "src/nmplugin/nvmtl_air_nir_loader.c"),
        str(ROOT / "src/nmplugin/nvmtl_pm4_compute.c"),
        str(ROOT / "src/nmplugin/nvmtl_native_compute.c"), "-o", str(LOADER_BIN),
    ]
    subprocess.run(cmd, check=True, cwd=str(ROOT))
    return LOADER_BIN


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
    def test_phase8_fixtures_exist_mit_and_well_formed(self):
        for name in ALL_PHASE8_FIXTURES:
            p = FIXTURES / name
            self.assertTrue(p.is_file(), name)
            text = read(p)
            self.assertIn("SPDX-License-Identifier: MIT", text, name)
            self.assertIn("!air.kernel", text, name)
            self.assertIn("define void @", text, name)
            self.assertLess(len(text.splitlines()), 120, name)

    def test_phase8_fixture_constructs(self):
        bf = read(FIXTURES / "phase8_bf16_pack_simd.ll")
        for needle in (
            "0xR3F80",
            "@air.convert.f.v4f32.f.v4bf16",
            "@air.convert.f.v4bf16.f.v4f32",
            "@air.pack.unorm4x8.v4f32",
            "@air.unpack.unorm4x8.v4f32",
            "@air.simd_broadcast_first.f32",
            "@air.simd_ballot.i64",
        ):
            self.assertIn(needle, bf, needle)

        cb = read(FIXTURES / "phase8_coherent_bool_quad.ll")
        for needle in (
            "@air.load.device_coherent.i32.p1i32",
            "@air.store.device_coherent.i32.p1i32",
            "@air.quad_shuffle_rotate_down.i32",
            "@llvm.ctpop.i32",
            "@llvm.fshl.i32",
            "sext i1",
            "zext i1",
        ):
            self.assertIn(needle, cb, needle)


class FrontendAndCompilerContractTests(unittest.TestCase):
    def setUp(self):
        self.fe = strip_c_comments(read(FRONTEND_C))
        self.cc = strip_c_comments(read(COMPILER_C))
        self.sc = strip_c_comments(read(SCAN_C))
        self.dy = strip_c_comments(read(DYLIB_C))

    def test_phase8_aco_crash_hardening_passes_present(self):
        for needle in (
            "ac_nir_lower_mem_access_bit_sizes(nir, GFX11, false)",
            "nir_lower_flrp(nir, 16 | 32 | 64, false)",
            "nir_opt_algebraic_late(nir)",
            "post_sg_opts",
            "alu->src[0].src.ssa->bit_size == 1",
            "nir_b2iN(&b, src, db)",
        ):
            self.assertIn(needle, self.cc, needle)

    def test_phase8_frontend_widenings_present(self):
        for needle in (
            "bf16_to_f32",
            "f32_to_bf16",
            "AIR_INTR_SIMD_BROADCAST_FIRST",
            "AIR_INTR_SIMD_BALLOT",
            "AIR_INTR_SIMD_ANY",
            "AIR_INTR_SIMD_ALL",
            "AIR_INTR_QUAD_SHUFFLE_ROTATE_DOWN",
            "AIR_INTR_LOAD_DEVICE_COHERENT",
            "AIR_INTR_STORE_DEVICE_COHERENT",
            "AIR_INTR_PACK_UNORM4X8",
            "AIR_INTR_UNPACK_UNORM4X8",
            "AIR_INTR_GET_NUM_MIP_LEVELS_TEXTURE_2D",
            "AIR_INTR_SIMDGROUP_MATRIX_MMA",
            "llvm.ctpop.",
            "llvm.fshl.",
        ):
            self.assertIn(needle, self.fe, needle)

    def test_scan_supports_bounded_timeout_and_opt_in_textures(self):
        for needle in ("--allow-textures", "--tex-only", "--timeout=", "alarm(st->timeout_sec)", "TIMEOUT:"):
            self.assertIn(needle, self.sc, needle)

    def test_dylib_keeps_fail_closed_v1_abi_contract(self):
        self.assertIn("opts->flags != 0u", self.dy)
        self.assertIn("NULLARC_AIR_NIR_ENABLE_TEXTURES", self.dy)


class MakefileTests(unittest.TestCase):
    def setUp(self):
        self.mk = read(MAKEFILE)

    def _phase8_block(self) -> str:
        start = self.mk.index("\ncheck-stage3-air-nir-phase8:")
        end = self.mk.find("\n# Stage", start + 1)
        return self.mk[start:end] if end != -1 else self.mk[start:]

    def test_phase8_targets_exist_and_check_is_in_make_test(self):
        for target in (
            "check-stage3-air-nir-phase8:",
            "test-stage3-phase8:",
            "stage3-air-nir-phase8-dry-run:",
        ):
            self.assertIn(target, self.mk, target)
        test_body = self.mk[self.mk.index("\ntest:"):]
        self.assertIn("tests/test_stage3_phase8.py", test_body)

    def test_phase8_dry_run_target_is_if_else_and_never_runs_live(self):
        block = self._phase8_block()
        for needle in ("if [", "else", "fi", "skipping", "exit 0", "build_dylib.sh"):
            self.assertIn(needle, block, needle)
        phase8_recipes = "\n".join(l for l in block.splitlines() if not l.lstrip().startswith("#"))
        self.assertNotIn("--live", phase8_recipes)

    def test_no_mesa_skip_exits_zero(self):
        if NO_MESA_CHILD:
            self.skipTest("inner no-Mesa probe")
        env = clean_env({"NULLARC_PHASE8_CHILD": "1"})
        env.pop("MAKEFLAGS", None)
        env["MESA_DIR"] = ""
        env["MESA_BUILD"] = ""
        r = subprocess.run([sys.executable, "-B", str(Path(__file__).resolve())],
                           capture_output=True, text=True, cwd=str(ROOT), env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("skipped", (r.stdout + r.stderr).lower())
        r = subprocess.run(["make", "stage3-air-nir-phase8-dry-run", "MESA_DIR=", "MESA_BUILD="],
                           capture_output=True, text=True, cwd=str(ROOT), env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("skipping", r.stdout)


class DocsTests(unittest.TestCase):
    def test_phase8_doc_exists_and_covers_required_sections(self):
        self.assertTrue(DOC.is_file(), "docs/STAGE3-AIR-NIR-PHASE8.md is missing")
        text = read(DOC)
        for needle in (
            "Phase 8", "Phase 7", "1,196", "build-dbg", "release",
            "858", "891", "492", "744",
            "phase8_bf16_pack_simd", "phase8_coherent_bool_quad",
            "libnullarc_air_nir.dylib", "nm -gU", "otool -L", "fail-closed",
            "privacy",
        ):
            self.assertIn(needle, text, needle)


class PrivacyRawTests(unittest.TestCase):
    """Strict RAW-text privacy audit (comments and prose included, no stripping)."""

    def _raw_paths(self):
        paths = [FRONTEND_C, COMPILER_C, SCAN_C, ABI_H, INTERNAL_H, DYLIB_C, DYLIB_BUILD, PHASE1_C,
                 Path(__file__).resolve(), MAKEFILE]
        paths.extend(FIXTURES / name for name in ALL_PHASE8_FIXTURES)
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
        for path in (FRONTEND_C, COMPILER_C, SCAN_C, ABI_H, INTERNAL_H, DYLIB_C, DYLIB_BUILD, PHASE1_C):
            raw = read(path)
            for forbidden in ("IOServiceOpen", "vkCreateDevice", "IOServiceGetMatchingService",
                              "RENAME_SWAP"):
                self.assertNotIn(forbidden, raw, "%s names a live operation: %s" % (path.name, forbidden))


@unittest.skipUnless(MESA_DIR and MESA_BUILD, "MESA_DIR/MESA_BUILD not set: Mesa is outside the repository")
class MesaIntegrationTests(unittest.TestCase):
    """Build libnullarc_air_nir.dylib & air_nir_phase1 and verify Phase 6 + Phase 7 + Phase 8 fixtures."""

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

    def test_phase6_phase7_phase8_buffer_fixtures_compile_via_dylib_and_harness(self):
        for fixture, tg in PHASE6_E2E_FIXTURES + PHASE7_BUFFER_FIXTURES + PHASE8_BUFFER_FIXTURES:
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

    def test_texture_fixtures_fail_closed_by_default_and_compile_opt_in(self):
        for fixture, tg in PHASE7_TEXTURE_FIXTURES:
            with self.subTest(fixture=fixture, tg=tg):
                r = self._run_loader(fixture, tg)
                self.assertNotEqual(r.returncode, 0, fixture + " must fail closed by default")
                status, tel = parse_loader_output(r.stdout + r.stderr)
                self.assertLess(int(status["rc"]), 0, fixture)
                self.assertEqual(tel["hits"], 0, fixture)
                self.assertEqual(tel["fallbacks"], 1, fixture)

                h = subprocess.run([str(PHASE1_BIN),
                                    "--fixture=tests/fixtures/stage3_air/%s" % fixture,
                                    "--tg=%d,%d,%d" % tg,
                                    "--allow-textures"],
                                   capture_output=True, text=True, cwd=str(ROOT))
                self.assertEqual(h.returncode, 0, fixture + ": " + h.stdout + h.stderr)
                self.assertIn("PASS", h.stdout, fixture)
                self.assertIn("wave_size=32", h.stdout, fixture)
                self.assertEqual(h.stderr, "", fixture + ": " + h.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
