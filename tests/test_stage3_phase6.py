#!/usr/bin/env python3
"""Gate Stage 3 Phase 6 (dependency-ordered AIR blocks, matmul_128_f32, E2E shapes, pure-buffer widening).

docs/STAGE3-AIR-NIR-PHASE6.md records what was built and measured. This test runs on every `make test` even on a
machine with no Mesa checkout:

  * the four E2E kernel-shape fixtures are hand-written MIT AIR modules and the matmul fixture pins the exact
    forward-reference construct (`%add32` used in an early exit block, defined in a later dominating loop block);
  * the front end emits blocks in SSA-dependency order (block_emit_order) instead of textual order, so valid LLVM
    IR whose printed block order is not dominance order compiles;
  * the Pure-buffer widenings are present and fail closed (vector bitcast reinterpretation, aggregate cast/param
    handling, vector-literal operands, 2D sysvals, null texture handles, tanh/log/exp/powr/any/all, fmuladd,
    larger memset blocks, LLVM modifier flags, raised limits);
  * the Makefile adds check-stage3-air-nir-phase6 to `make test`, and stage3-air-nir-phase6-dry-run skips cleanly
    (exit 0) when MESA_DIR/MESA_BUILD are unset;
  * a RAW-text privacy audit (comments and prose included, no stripping) rejects Apple proprietary IR, real kernel
    names, struct names, mangled C++ identifiers and the private cache path in every new source, fixture, test,
    doc and the Makefile.

When MESA_DIR and MESA_BUILD are set it additionally builds libnullarc_air_nir.dylib, checks `nm -gU` and
`otool -L`, compiles all four E2E fixtures through the dylib into GFX11 Wave32 ISA + validated PM4 IBs, and runs
the host AIR harness for explicit G1/G2 + wave_size=32 validation. It never opens a device or submits GPU work.
"""
from pathlib import Path
import os
import re
import shutil
import subprocess
import sys
import tempfile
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
LOADER_TEST_C = ROOT / "tests/test_air_nir_loader.c"
LOADER_BIN = ROOT / "build/tests/test_air_nir_loader"
MAKEFILE = ROOT / "Makefile"
DOC = ROOT / "docs/STAGE3-AIR-NIR-PHASE6.md"

E2E_FIXTURES = {
    "vecadd_f32.ll": "C[i] = A[i] + B[i]",
    "scale_bias_f32.ll": "Y[i] = X[i] * 2.5 + 1.25",
    "accum_f32.ll": "C[i] = C[i] + B[i]",
    "matmul_128_f32.ll": "16 x 16 threadgroups",
}

MESA_DIR = os.environ.get("MESA_DIR", "")
MESA_BUILD = os.environ.get("MESA_BUILD", "")
NO_MESA_CHILD = os.environ.get("NULLARC_PHASE6_CHILD") == "1"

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
    env = {k: v for k, v in os.environ.items() if not k.startswith("NVMTL_")}
    if extra:
        env.update(extra)
    return env


def ensure_loader_bin() -> Path:
    """Build the C loader/integration binary when missing or stale (no Mesa needed)."""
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
    def test_e2e_fixtures_exist_mit_and_declare_kernels(self):
        for name, phrase in E2E_FIXTURES.items():
            p = FIXTURES / name
            self.assertTrue(p.is_file(), name)
            text = read(p)
            self.assertIn("SPDX-License-Identifier: MIT", text, name)
            self.assertIn("!air.kernel", text, name)
            self.assertIn("define void @", text, name)
            self.assertIn(phrase, text, name)
            self.assertIsNone(re.search(r"@_Z[A-Za-z0-9_]{12,}", text), name)
            self.assertNotIn("/Library/Caches/nvmtl/", text, name)

    def test_matmul_fixture_pins_the_forward_reference_and_2d_shape(self):
        text = read(FIXTURES / "matmul_128_f32.ll")
        # The early-printed exit block reads %add32 before the later loop header defines it.
        i_exit = text.index("\nexit:")
        i_inner = text.index("\ninner.header:")
        i_def = text.index("%add32 = fadd")
        self.assertLess(i_exit, i_inner)
        self.assertLess(i_exit, i_def)
        self.assertIn("store float %add32, ptr addrspace(1) %outptr", text)
        # 2-D built-ins: gid, tid, grp as uint2; two 1024 B threadgroup tiles; two barriers; nested loops.
        self.assertEqual(text.count('!"air.arg_type_name", !"uint2"'), 3)
        self.assertEqual(text.count('!"air.address_space", i32 3'), 2)
        self.assertEqual(text.count('!"air.arg_type_size", i32 1024'), 2)
        self.assertEqual(text.count("call void @air.wg.barrier(i32 2, i32 1)"), 2)
        self.assertIn("extractelement <2 x i32>", text)
        self.assertIn("icmp eq i32 %k0.next, 128", text)
        self.assertEqual(text.count('!"air.buffer"'), 5)
        self.assertLess(len(text.splitlines()), 200)

    def test_other_e2e_fixtures_match_the_msl_kernel_metadata(self):
        vec = read(FIXTURES / "vecadd_f32.ll")
        self.assertEqual(vec.count('!"air.buffer"'), 3)
        self.assertIn('"air.thread_position_in_grid"', vec)
        self.assertIn("fadd float %av, %bv", vec)
        sb = read(FIXTURES / "scale_bias_f32.ll")
        self.assertEqual(sb.count('!"air.buffer"'), 2)
        self.assertIn("2.500000e+00", sb)
        self.assertIn("1.250000e+00", sb)
        acc = read(FIXTURES / "accum_f32.ll")
        self.assertIn('"air.read_write"', acc)
        self.assertIn("fadd float %cv, %bv", acc)


class FrontendTests(unittest.TestCase):
    def setUp(self):
        self.raw = read(FRONTEND_C)
        self.code = strip_c_comments(self.raw)

    def test_blocks_are_emitted_in_ssa_dependency_order(self):
        for needle in ("block_emit_order", "emit_name_hash", "emit_def_put", "emit_def_lookup",
                       "deps[(size_t)bi * words", "starts_with_phi(q)", "free(emit_order)"):
            self.assertIn(needle, self.code, needle)
        # Phis are excluded from the dependency graph because they are wired after every block is emitted; the
        # cycles a loop back-edge would otherwise make are impossible.
        self.assertIn("Skip a phi line: its sources are wired after every block exists", self.raw)
        self.assertIn("block_emit_order(blocks, num_blocks, emit_order)", self.code)
        # Pass two iterates the computed order, not the textual block index.
        self.assertIn("unsigned bi = emit_order[oi];", self.code)

    def test_bitcast_and_aggregate_handling_are_general_and_fail_closed(self):
        self.assertIn("nir_bitcast_vector(&f->b, src.v, want_b)", self.code)
        self.assertIn("bitcast changes the total width", self.code)
        self.assertIn("pp = tp;", self.code)
        self.assertIn("!ty_is_aggregate(&src_t)", self.code)
        self.assertIn("an insertelement on a vector wider than 4 components is not supported", self.code)

    def test_high_leverage_air_widenings_are_present(self):
        for needle in ("AIR_INTR_NULL_TEXTURE_2D", "air.get_null_texture_2d",
                       "AIR_INTR_IS_NULL_TEXTURE", "air.is_null_texture_2d",
                       "nir_tanh_emulated", "nir_flog(", "nir_fexp(", "nir_op_flog2", "nir_op_fexp2",
                       "strcmp(op, \"powr\")", "strcmp(op, \"any\")", "strcmp(op, \"all\")",
                       "strcmp(op, \"fast_fma\")", "llvm.fmuladd.",
                       "AIR_MEM_INTRINSIC_MAX_BYTES 256", "\"disjoint\", \"samesign\", \"nneg\""):
            self.assertIn(needle, self.code, needle)
        # air.exp is e^x (fexp2(x * log2e)); air.exp2 is the 2^x spelling, never aliased.
        self.assertIn('strcmp(base, "exp2") == 0', self.code)
        self.assertNotIn('strcmp(base, "exp") == 0', self.code)

    def test_limits_raised_are_bounded(self):
        for needle in ("#define MAX_LABELS 8192", "#define MAX_PHIS 2048",
                       "#define AIR_PHI_MAX_SOURCES 64", "#define MAX_MODULE_FNS 512",
                       "#define AIR_FN_MAX_PARAMS 128"):
            self.assertIn(needle, self.raw, needle)

    def test_fail_closed_semantics_stay(self):
        self.assertIn("AIR intrinsic '%s' is not implemented by this front end", self.code)
        self.assertIn("a call without an '@' callee is not supported", self.code)
        self.assertIn("AIR_NIR_ERR_UNSUPPORTED", self.code)
        self.assertNotIn("AIR_NIR_TRACE", self.code)


class MakefileTests(unittest.TestCase):
    def setUp(self):
        self.mk = read(MAKEFILE)

    def test_targets_exist_and_check_is_in_make_test(self):
        self.assertIn("check-stage3-air-nir-phase6:", self.mk)
        self.assertIn("stage3-air-nir-phase6-dry-run:", self.mk)
        test_body = self.mk[self.mk.index("\ntest:"):]
        self.assertIn("tests/test_stage3_phase6.py", test_body)

    def test_dry_run_target_is_if_else_and_never_runs_live(self):
        start = self.mk.index("\nstage3-air-nir-phase6-dry-run:")
        block = self.mk[start:]
        block = block[:block.index("\n\n# Stage")]
        for needle in ("if [", "else", "fi", "skipping", "exit 0", "build_dylib.sh"):
            self.assertIn(needle, block, needle)
        recipes = [l for l in self.mk.splitlines() if not l.lstrip().startswith("#")]
        for line in recipes:
            self.assertNotIn("--i-understand-live-gpu", line,
                             f"Makefile recipe must never pass live acknowledgement flag: {line!r}")
            if "--live" in line:
                is_echo = line.lstrip().startswith(("@echo", "echo"))
                is_refusal_check = "rc=$$?" in line or "expected 3" in line
                self.assertTrue(is_echo or is_refusal_check,
                                f"unexpected --live invocation in Makefile recipe: {line!r}")

    def test_no_mesa_skip_exits_zero(self):
        if NO_MESA_CHILD:
            self.skipTest("inner no-Mesa probe")
        env = clean_env({"NULLARC_PHASE6_CHILD": "1"})
        env.pop("MAKEFLAGS", None)
        env["MESA_DIR"] = ""
        env["MESA_BUILD"] = ""
        # The test script itself exits 0 with Mesa unset (Mesa integration skipped).
        r = subprocess.run([sys.executable, "-B", str(Path(__file__).resolve())],
                           capture_output=True, text=True, cwd=str(ROOT), env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("skipped", (r.stdout + r.stderr).lower())
        # The Makefile dry-run target skips cleanly with exit 0.
        r = subprocess.run(["make", "stage3-air-nir-phase6-dry-run", "MESA_DIR=", "MESA_BUILD="],
                           capture_output=True, text=True, cwd=str(ROOT), env=env)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("skipping", r.stdout)


class DocsTests(unittest.TestCase):
    def test_phase6_doc_exists_and_covers_required_sections(self):
        self.assertTrue(DOC.is_file(), "docs/STAGE3-AIR-NIR-PHASE6.md is missing")
        text = read(DOC)
        for needle in ("Phase 6", "matmul_128_f32", "%add32", "block order", "dominates",
                       "block_emit_order", "Before", "After", "1,196", "build-dbg", "release",
                       "libnullarc_air_nir.dylib", "nm -gU", "otool -L", "PM4",
                       "vecadd_f32", "scale_bias_f32", "accum_f32", "privacy"):
            self.assertIn(needle, text, needle)


class PrivacyRawTests(unittest.TestCase):
    """RAW text audit: comments and prose included, no comment stripping, so an identifier cannot hide."""

    def _raw_paths(self):
        paths = [FRONTEND_C, COMPILER_C, ABI_H, INTERNAL_H, DYLIB_C, DYLIB_BUILD,
                 Path(__file__).resolve(), MAKEFILE]
        paths.extend(FIXTURES / name for name in E2E_FIXTURES)
        if DOC.is_file():
            paths.append(DOC)
        return paths

    def test_raw_text_has_no_apple_ir_mangled_symbol_real_struct_or_cache_path(self):
        # Assembled at runtime so this test file itself does not contain the literal markers it rejects.
        marks = [
            ("_ZN5" + "metal", False),
            ("MPSNDArray" + "KernelParameters", False),
            ("MPS" + "KernelInOut", False),
            ("Espresso" + "::", False),
            ("external_scene_" + "constants_encoder", False),
            ("copy_params_" + "packed_and_aligned", False),
            ("/Library/Caches/nvmtl/" + "aircache", False),
        ]
        mangled = re.compile("@" + "_Z[A-Za-z0-9_]{12,}")
        named_struct = re.compile(r'%"?struct\.([A-Za-z_][A-Za-z0-9_]*)')
        for path in self._raw_paths():
            raw = read(path)
            for marker, _ in marks:
                self.assertNotIn(marker, raw, "%s carries forbidden raw marker %r" % (path.name, marker))
            self.assertIsNone(mangled.search(raw), "%s quotes a mangled C++ symbol" % path.name)
            for m in named_struct.finditer(raw):
                name = m.group(1)
                looks_real = (name[0].isupper() and name != "ExampleKernelParams") or \
                    re.search(r"\.[0-9]+$", m.group(0))
                self.assertFalse(looks_real, "%s quotes a real-looking named aggregate: %s"
                                 % (path.name, m.group(0)))

    def test_new_files_have_no_device_or_live_bundle_operations(self):
        for path in (FRONTEND_C, ABI_H, INTERNAL_H, DYLIB_C, DYLIB_BUILD):
            raw = read(path)
            for forbidden in ("IOServiceOpen", "vkCreateDevice", "IOServiceGetMatchingService",
                              "RENAME_SWAP"):
                self.assertNotIn(forbidden, raw, "%s names a live operation: %s" % (path.name, forbidden))

    def test_fixtures_are_minimal_mit_and_declare_kernels(self):
        for name in E2E_FIXTURES:
            text = read(FIXTURES / name)
            self.assertIn("SPDX-License-Identifier: MIT", text, name)
            self.assertIn("!air.kernel", text, name)
            self.assertIn("define void @", text, name)


@unittest.skipUnless(MESA_DIR and MESA_BUILD, "MESA_DIR/MESA_BUILD not set: Mesa is outside the repository")
class MesaIntegrationTests(unittest.TestCase):
    """Build the real dylib and compile all four E2E fixtures into GFX11 Wave32 ISA + validated PM4 IBs."""

    CASES = [
        # fixture, tg, isa_bytes, instructions, vgprs, sgprs, lds, rsrc1, rsrc2, rsrc3, user_sgpr,
        # scratch, n_buffers, n_scalars, n_slots, bindings, ib_dwords
        ("vecadd_f32.ll", (64, 1, 1), 120, 30, 16, 108, 0, 0x202C0001, 0x0000008C, 0x00000030, 6,
         0, 3, 0, 3, "0,1,2;", 86),
        ("scale_bias_f32.ll", (64, 1, 1), 96, 24, 16, 108, 0, 0x202C0001, 0x00000088, 0x00000030, 4,
         0, 2, 0, 2, "0,1;", 80),
        ("accum_f32.ll", (64, 1, 1), 100, 25, 16, 108, 0, 0x202C0001, 0x00000088, 0x00000030, 4,
         0, 2, 0, 2, "0,1;", 80),
        # rsrc2 carries TGID_X_EN (matmul also TGID_Y_EN and TIDIG_COMP_CNT=1 for its uint2 2-D built-ins).
        ("matmul_128_f32.ll", (16, 16, 1), 404, 101, 32, 108, 2048, 0x002C0003, 0x0002098C, 0x00000050, 6,
         0, 3, 0, 3, "0,1,2;", 86),
    ]

    @classmethod
    def setUpClass(cls):
        ensure_loader_bin()
        env = dict(os.environ, MESA_DIR=MESA_DIR, MESA_BUILD=MESA_BUILD)
        subprocess.run(["sh", str(DYLIB_BUILD), str(DYLIB)], check=True, env=env, cwd=str(ROOT))
        subprocess.run(["sh", str(BUILD_SH)], check=True, env=env, cwd=str(POC_DIR))
        cls.dylib = DYLIB

    def _run_loader(self, fixture, tg, dylib=None):
        env = {
            "NVMTL_COMPUTE_BACKEND": "native",
            "NVMTL_AIR_COMPILER": "nir",
            "NVMTL_AIR_NIR_DYLIB": str(dylib or self.dylib),
        }
        return subprocess.run([str(LOADER_BIN), "--compile", str(FIXTURES / fixture),
                               str(tg[0]), str(tg[1]), str(tg[2])],
                              capture_output=True, text=True, cwd=str(ROOT), env=clean_env(env))

    def test_dylib_exports_only_the_three_narrow_symbols(self):
        r = subprocess.run(["nm", "-gU", str(self.dylib)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        syms = {line.split()[-1] for line in r.stdout.splitlines() if line.split()}
        self.assertEqual(syms, EXPECTED_SYMBOLS, r.stdout)

    def test_dylib_otool_dependencies_are_only_the_system_runtime(self):
        r = subprocess.run(["otool", "-L", str(self.dylib)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        lines = [l.strip() for l in r.stdout.splitlines() if l.strip()]
        self.assertGreaterEqual(len(lines), 2, r.stdout)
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
        low = r.stdout.lower()
        for forbidden in ("llvm", "radv", "iokit", "metal", "vulkan", "corefoundation", "amd_common"):
            self.assertNotIn(forbidden, low, forbidden)

    def test_four_e2e_shapes_compile_and_encode_valid_pm4_through_the_dylib(self):
        for (fixture, tg, isa_bytes, insn, vgprs, sgprs, lds, r1, r2, r3, user_sgpr, scratch,
             nb, ns, nslots, bindings, ib_dwords) in self.CASES:
            with self.subTest(fixture=fixture, tg=tg):
                r = self._run_loader(fixture, tg)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                status, tel = parse_loader_output(r.stdout + r.stderr)
                self.assertEqual(status["rc"], "0")
                self.assertEqual(int(status["isa_bytes"]), isa_bytes)
                self.assertEqual(int(status["instructions"]), insn)
                self.assertEqual(int(status["vgprs"]), vgprs)
                self.assertEqual(int(status["sgprs"]), sgprs)
                self.assertEqual(int(status["lds"]), lds)
                self.assertEqual(int(status["rsrc1"], 16), r1)
                self.assertEqual(int(status["rsrc2"], 16), r2)
                self.assertEqual(int(status["rsrc3"], 16), r3)
                if fixture == "matmul_128_f32.ll":
                    # The 2-D uint2 built-ins (gid/tid/grp) must enable the hardware Y axes: TGID_Y_EN (bit 8)
                    # and TIDIG_COMP_CNT >= 1 (bits [12:11]). Without them the GPU leaves workgroup_id.y and
                    # local_invocation_id.y undef and a 2-D kernel computes with y=0.
                    self.assertNotEqual(int(status["rsrc2"], 16) & (1 << 8), 0, "TGID_Y_EN must be set")
                    self.assertGreaterEqual((int(status["rsrc2"], 16) >> 11) & 0x3, 1,
                                            "TIDIG_COMP_CNT must cover the Y component")
                self.assertEqual(int(status["user_sgpr"]), user_sgpr)
                self.assertEqual(int(status["scratch"]), scratch)
                self.assertEqual(status["layout"], "direct")
                self.assertEqual(int(status["n_buffers"]), nb)
                self.assertEqual(int(status["n_scalars"]), ns)
                self.assertEqual(int(status["n_slots"]), nslots)
                self.assertEqual(int(status["arg_buffer_bytes"]), 0)
                self.assertEqual(status["layout_valid"], "1")
                self.assertEqual(status["bindings"], bindings)
                self.assertEqual(status["layout_ok"], "1")
                self.assertEqual(status["pm4_rc"], "0")
                self.assertEqual(int(status["ib_dwords"]), ib_dwords)
                self.assertEqual(status["ib_checks_ok"], "1")
                self.assertEqual(tel["attempts"], 1)
                self.assertEqual(tel["hits"], 1)
                self.assertEqual(tel["fallbacks"], 0)
                self.assertEqual(tel["dlopen_ok"], 1)
                self.assertEqual(tel["compile_failures"], 0)

    def test_four_e2e_shapes_pass_g1_g2_zero_diag_wave32_in_air_harness(self):
        for fixture, tg, *_ in self.CASES:
            with self.subTest(fixture=fixture, tg=tg):
                r = subprocess.run([str(PHASE1_BIN),
                                    "--fixture=tests/fixtures/stage3_air/%s" % fixture,
                                    "--tg=%d,%d,%d" % tg],
                                   capture_output=True, text=True, cwd=str(ROOT))
                self.assertEqual(r.returncode, 0, fixture + ": " + r.stdout + r.stderr)
                self.assertIn("PASS", r.stdout, fixture)
                self.assertIn("wave_size=32", r.stdout, fixture)
                self.assertEqual(r.stderr, "", fixture + ": " + r.stderr)
        mat = subprocess.run([str(PHASE1_BIN), "--fixture=tests/fixtures/stage3_air/matmul_128_f32.ll",
                              "--tg=16,16,1"], capture_output=True, text=True, cwd=str(ROOT))
        self.assertIn("lds=2048", mat.stdout)
        self.assertIn("barrier=1", mat.stdout)
        self.assertIn("lds_ops=1", mat.stdout)

    def test_real_dylib_compile_error_fails_closed_and_falls_back(self):
        bad = Path(tempfile.mkdtemp(prefix="nullarc-p6-bad-"))
        self.addCleanup(lambda: shutil.rmtree(bad, ignore_errors=True))
        ll = bad / "not_air.ll"
        ll.write_text("this is not llvm ir\n", encoding="utf-8")
        env = {
            "NVMTL_COMPUTE_BACKEND": "native",
            "NVMTL_AIR_COMPILER": "nir",
            "NVMTL_AIR_NIR_DYLIB": str(self.dylib),
        }
        r = subprocess.run([str(LOADER_BIN), "--compile", str(ll), "64", "1", "1"],
                           capture_output=True, text=True, cwd=str(ROOT), env=clean_env(env))
        self.assertNotEqual(r.returncode, 0)
        status, tel = parse_loader_output(r.stdout + r.stderr)
        self.assertLess(int(status["rc"]), 0)
        self.assertEqual(tel["attempts"], 1)
        self.assertEqual(tel["hits"], 0)
        self.assertEqual(tel["fallbacks"], 1)
        self.assertEqual(tel["dlopen_ok"], 1)
        self.assertEqual(tel["compile_failures"], 1)


if __name__ == "__main__":
    unittest.main(verbosity=2)
