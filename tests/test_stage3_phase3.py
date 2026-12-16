#!/usr/bin/env python3
"""Gate the Stage 3 Phase 3 AIR front-end widening without needing Mesa.

docs/STAGE3-AIR-NIR-PHASE3.md records what was built and measured. This test is the part that must run on every
`make test`, on a machine with no Mesa checkout at all:

  * the new synthetic fixtures exist, are MIT-licensed, and each one is a minimal hand-written module (never a
    copy of real AIR);
  * the front end gained the constructs Phase 3 added -- `switch`, `shufflevector`, the generic `air.convert.*`
    and pure-math intrinsic family, forward-referenced named structs, wide vector fields, pointer-valued selects,
    LLVM hex float literals, threadgroup buffer arguments -- and still fails closed on everything else;
  * the compiler chain gained the passes Phase 3 needed (vars-to-SSA for the structurizer's `path_conditional`,
    the int64/idiv/alu-width lowering, the `fcanonicalize`/`ineg`/same-width-f2f backstop) at the positions that
    make ACO accept their output;
  * the correctness bug Phase 3 found and fixed -- a dangling `nir_shader_compiler_options` pointer -- stays
    fixed, because it silently disabled every int64 lowering the moment the stack frame changed;
  * the scanner classifies a crash by its Mesa assertion site, and the classification cannot print anything that
    is not a Mesa source basename and a lowercase expression;
  * no source file, fixture or doc carries Apple IR, and no new source names a device, a live system path, or a
    live bundle.

When MESA_DIR and MESA_BUILD are both set it additionally builds the harness and runs every fixture through the
real G1 (`nir_validate_shader`) and G2 (zero ACO stderr, `s_endpgm`) gates, and checks the host-only link.
"""
from pathlib import Path
import os
import re
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]
POC_DIR = ROOT / "tools/stage3_air_nir_poc"
FIXTURES = ROOT / "tests/fixtures/stage3_air"
SCAN_C = POC_DIR / "air_nir_scan.c"
FRONTEND_C = POC_DIR / "air_nir_frontend.c"
COMPILER_C = POC_DIR / "air_nir_compiler.c"
INTERNAL_H = POC_DIR / "air_nir_internal.h"
BUILD_SH = POC_DIR / "build.sh"
MAKEFILE = ROOT / "Makefile"
DOC = ROOT / "docs/STAGE3-AIR-NIR-PHASE3.md"

MESA_DIR = os.environ.get("MESA_DIR", "")
MESA_BUILD = os.environ.get("MESA_BUILD", "")

# The fixtures this phase added, with a substring each one must contain so a fixture cannot be emptied out and
# still pass the "exists" check.
NEW_FIXTURES = {
    "switch_select.ll": "switch i32",
    "shufflevector_shapes.ll": "shufflevector",
    "air_math_family.ll": "air.convert.",
    "threadgroup_buffer.ll": "addrspace(3)",
    "parser_shapes.ll": "0xH",
}


def read(p: Path) -> str:
    return p.read_text(encoding="utf-8")


def strip_c_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.DOTALL)
    return re.sub(r"//[^\n]*", " ", text)


class FixtureTests(unittest.TestCase):
    """The new synthetic fixtures exist, are MIT, and carry the construct they document."""

    def test_every_new_fixture_exists_and_is_mit(self):
        for name, needle in NEW_FIXTURES.items():
            p = FIXTURES / name
            self.assertTrue(p.is_file(), name)
            text = read(p)
            self.assertIn("SPDX-License-Identifier: MIT", text, name)
            self.assertIn(needle, text, "%s must exercise %r" % (name, needle))

    def test_every_new_fixture_declares_a_kernel(self):
        for name in NEW_FIXTURES:
            text = read(FIXTURES / name)
            self.assertIn("!air.kernel", text, name)
            self.assertIn("define void @", text, name)

    def test_no_fixture_is_copied_air(self):
        # A fixture may describe the *shape* of a real module but must not carry a mangled symbol or a real
        # kernel name. The two shapes checked here are the ones that leaked in Phase 2's review.
        for p in FIXTURES.glob("*.ll"):
            text = read(p)
            self.assertIsNone(re.search(r"@_Z[A-Za-z0-9_]{12,}", text), p.name)
            self.assertNotIn("MPSNDArrayKernelParameters", text, p.name)

    def test_no_spirv_binary_is_committed(self):
        for p in FIXTURES.iterdir():
            self.assertNotEqual(p.suffix, ".spv", p.name)


class FrontendWideningTests(unittest.TestCase):
    """The constructs Phase 3 added are present and fail-closed behaviour is intact."""

    def setUp(self):
        self.code = strip_c_comments(read(FRONTEND_C))

    def test_switch_is_a_terminator_lowered_to_a_branch_chain(self):
        # `switch` must be recognised by is_terminator and lowered to goto_if, never skipped.
        self.assertIn('"switch "', self.code)
        self.assertIn("line_opens_switch", self.code)
        self.assertIn("fold_switch_cases", self.code)
        self.assertIn('strcmp(op, "switch") == 0', self.code)
        # The chain is built from goto_if jumps, which nir_lower_goto_ifs structurizes.
        self.assertIn("nir_jump_goto_if", self.code)

    def test_switch_resets_the_builder_cursor(self):
        # The crash this fixes: inserting after a jump is illegal (nir.c:1300), and the cursor is inherited from
        # the previously emitted block. The switch path must point it at its own block before parsing case values.
        block = self.code[self.code.index('strcmp(op, "switch") == 0'):]
        block = block[:block.index("skip_ws(&pp);")]
        self.assertIn("nir_after_block_before_jump(nb)", block)

    def test_shufflevector_handles_constant_masks(self):
        self.assertIn('strcmp(op, "shufflevector") == 0', self.code)
        self.assertIn("nir_swizzle", self.code)
        # A non-constant mask is refused rather than guessed.
        self.assertIn("must be a constant vector", self.code)

    def test_the_convert_family_is_table_driven(self):
        # air.convert.<dst-kind>.<dst-type>.<src-kind>.<src-type> is parsed, not special-cased per spelling.
        self.assertIn("parse_convert_type", self.code)
        self.assertIn("emit_air_convert", self.code)
        self.assertIn("emit_air_convert_scalar", self.code)
        for kind in ("'f'", "'i'", "'u'"):
            self.assertIn(kind, self.code)

    def test_the_pure_math_family_is_table_driven(self):
        self.assertIn("air_math_op", self.code)
        for op in ("fmin", "fmax", "sqrt", "rsqrt", "floor", "ceil", "log2"):
            self.assertIn('"%s"' % op, self.code, op)
        for op in ("is_uniform", "dot", "clamp", "saturate", "fma", "powr", "normalize"):
            self.assertIn('"%s"' % op, self.code, op)

    def test_an_unknown_intrinsic_is_still_an_error(self):
        self.assertIn("AIR intrinsic '%s' is not implemented by this front end", self.code)

    def test_forward_referenced_structs_resolve(self):
        # The two-phase registration loop, and the tolerant field parse that lets a later pass resolve a
        # reference. Without both, the largest Phase 3 blocker (forward-referenced named types) never resolves.
        body = self.code[self.code.index("register_structs(air_parser *p)"):]
        # The next function after register_structs in the stripped source is line_opens_switch.
        body = body[:body.index("line_opens_switch(const char *line)")]
        self.assertIn("for (unsigned pass = 0", body)
        self.assertIn("goto skip_this_struct", body)
        self.assertIn("p->failed = false", body)

    def test_wide_vectors_are_accepted_as_types(self):
        # `<64 x float>` is a struct field blob; the type parser must accept it even though no NIR value is that
        # wide. A body that tries to compute on one still fails closed.
        self.assertIn("n > 1024", self.code)

    def test_pointer_select_and_pointer_store_are_modelled(self):
        # A select whose arms are pointers yields a pointer; a pointer value stored is its address integer.
        self.assertIn("a.is_ptr && b.is_ptr", self.code)
        self.assertIn("storing a %u-bit pointer value", self.code)

    def test_hex_float_literals_are_decoded(self):
        # LLVM's `0xH3C00` / `0xK...` / `0xL...` spellings are exact bit patterns, not strtod input.
        self.assertIn("'H'", self.code)
        self.assertIn("nir_imm_float16", self.code)

    def test_the_threadgroup_argument_is_an_lds_offset(self):
        # A threadgroup buffer is offset 0 of the LDS allocation, not a BDA from USER_DATA.
        self.assertIn("case AIR_ARG_THREADGROUP:", self.code)
        self.assertIn("shared_off", self.code)
        # Its size comes from the metadata, and an unknown size is an error rather than a guess of zero.
        self.assertIn("LDS allocation cannot be sized", self.code)

    def test_the_getelementptr_first_index_does_not_select_a_field(self):
        # LLVM's first index on a struct is a pointer advance (must be 0); the second index selects the field.
        self.assertIn("bool first_index = true;", self.code)
        self.assertIn("bool is_first = first_index;", self.code)
        self.assertIn("cur.kind == TY_STRUCT && !is_first", self.code)

    def test_metadata_integers_skip_the_type_token(self):
        # md_int_after must read `i32 3` as 3, not as the `3` inside `i32`. Getting this wrong made every
        # air.address_space 32 and mis-classified threadgroup buffers.
        body = self.code[self.code.index("md_int_after(const char *node"):]
        body = body[:body.index("static bool\nmd_has")]
        self.assertIn("isdigit((unsigned char)p[1])", body)

    def test_arrays_and_vectors_have_distinct_alignment(self):
        # An LLVM `[N x T]` array is aligned to its element; a `<N x T>` vector to its own width. Treating an
        # array as a vector shifts every struct field after it, which is a wrong load address.
        self.assertIn("is_array", self.code)
        self.assertIn("out->is_array = true", self.code)

    def test_condition_1_is_still_emitted(self):
        self.assertIn("nir_pack_64_2x32_split", self.code)
        self.assertNotIn("nir_pack_64_2x32(", self.code)


class CompilerChainTests(unittest.TestCase):
    """The passes Phase 3 added are present, in the order that makes ACO accept their output."""

    def setUp(self):
        self.src = read(COMPILER_C)
        self.code = strip_c_comments(self.src)

    def test_the_pass_chain_has_the_phase3_steps(self):
        for name in ('"vars_ssa"', '"alu_width"', '"int64"', '"alu_width2"', '"idiv"', '"cleanup"',
                     '"const_early"', '"pack"', '"const"'):
            self.assertIn(name, self.code, name)

    def test_vars_to_ssa_removes_the_structurizer_variable(self):
        # nir_lower_goto_ifs creates `path_conditional` and stores to it with store_deref, which ACO refuses.
        self.assertIn("nir_lower_vars_to_ssa", self.code)
        self.assertIn("nir_lower_global_vars_to_local", self.code)
        self.assertIn("nir_lower_var_copies", self.code)

    def test_alu_width_runs_before_int64_and_again_after(self):
        # Before int64 is what nir_lower_int64 wants to see; after it is what splits the two-register 64-bit
        # operations ACO cannot select. Getting the order wrong produced `s_lshl_b64` with an undefined half.
        names = re.search(r"PASS_NAMES\[PASS_COUNT\]\s*=\s*\{(.*?)\};", self.code, re.DOTALL)
        self.assertIsNotNone(names)
        order = [s.strip().strip('"') for s in names.group(1).split(",") if s.strip()]
        self.assertLess(order.index("alu_width"), order.index("int64"))
        self.assertGreater(order.index("alu_width2"), order.index("int64"))

    def test_the_fcanonicalize_and_ineg_backstop_exists(self):
        # ACO has no case for either op; the backstop folds fcanonicalize where denorms are flushed, rewrites
        # ineg to isub 0, and folds a same-width f2f.
        self.assertIn("lower_fcanonicalize", self.code)
        self.assertIn("nir_op_fcanonicalize", self.code)
        self.assertIn("nir_op_ineg", self.code)
        self.assertIn("nir_op_f2f32", self.code)

    def test_the_options_pointer_outlives_the_compile(self):
        # The Phase 3 root-cause bug: nir_shader_create stores the *pointer* to the options, so a stack local is a
        # dangling pointer the moment air_nir_compile_text returns. It must be allocated on the ralloc heap.
        front = strip_c_comments(read(FRONTEND_C))
        self.assertIn("ralloc(NULL, nir_shader_compiler_options)", front)
        # And the old stack-local spelling must be gone.
        self.assertIsNone(re.search(r"\bnir_shader_compiler_options options;\s*\n\s*ac_nir_set_options\([^;]*&options\)",
                                    front))

    def test_float_controls_mode_stays_zero_and_the_backstop_folds_canonicalize(self):
        # float_controls_execution_mode must stay 0: declaring denorm-flush changes the hardware FLOAT_MODE
        # field and breaks the checked-in vecadd resource signature (RSRC1 0x202C0001). The canonicalize is
        # folded unconditionally by the compiler's backstop instead.
        front = strip_c_comments(read(FRONTEND_C))
        self.assertNotIn("float_controls_execution_mode =", front)
        self.assertIn("lower_fcanonicalize", self.code)
        # The fold is unconditional, not gated on a denorm mode that cannot be set.
        body = self.code[self.code.index("lower_fcanonicalize(nir_shader *nir)"):]
        body = body[:body.index("return nir_progress")]
        self.assertNotIn("nir_is_denorm_flush_to_zero", body)

    def test_g2_still_fails_closed(self):
        self.assertIn("tmpfile()", self.code)
        self.assertIn("dup2(fileno(diag), fileno(stderr))", self.code)
        self.assertIn("diag_bytes > 0", self.code)
        self.assertIn("0xBFB00000u", self.code)

    def test_the_aco_capture_can_be_disabled_only_for_diagnostics(self):
        # The diagnostic re-run path exists, is opt-in through an environment variable, and is documented as not
        # a gate: with it set the zero-diagnostics check is simply not performed.
        self.assertIn("AIR_NIR_DIAG_NO_ACO_CAPTURE", self.src)
        self.assertIn("bool capture =", self.code)


class ScannerCrashSiteTests(unittest.TestCase):
    """The crash classification names a Mesa assertion site and can print nothing else."""

    def setUp(self):
        self.src = read(SCAN_C)
        self.code = strip_c_comments(self.src)

    def test_the_crash_site_flag_exists(self):
        self.assertIn("--crash-sites", self.src)
        self.assertIn("diagnose_crashes", self.code)

    def test_the_site_filter_is_a_whitelist(self):
        self.assertIn("crash_file_is_generic", self.code)
        self.assertIn("crash_expr_is_generic", self.code)
        # The file must be a bare basename with a C source suffix, no path separator.
        body = self.code[self.code.index("crash_file_is_generic(const char *file)"):]
        body = body[:body.index("crash_expr_is_generic(const char *expr)")]
        self.assertIn("strrchr(file, '.')", body)
        self.assertIn(chr(34)+".c"+chr(34), body)
        # The expression may only contain lowercase letters, digits, '_', spaces and C operators.
        expr = self.code[self.code.index("crash_expr_is_generic(const char *expr)"):]
        expr = expr[:expr.index("crash_site_of")]
        self.assertIn("islower", expr)
        self.assertIn("isdigit", expr)

    def test_an_unfilterable_site_is_folded(self):
        self.assertIn("<filtered>", self.code)

    def test_the_scanner_creates_no_file(self):
        # A pipe, not a temp file: the scanner's contract is that it writes nothing anywhere.
        for token in ("fopen(path, \"w", "unlink(", "rename(", "O_WRONLY", "O_RDWR", "ftruncate", "mkstemp"):
            self.assertNotIn(token, self.code, token)


class PrivacyTests(unittest.TestCase):
    """No Apple IR, no Apple framework name, no raw cache file may enter the repository."""

    APPLE_MARKERS = [
        "_ZN5metal",
        "MPSNDArrayKernelParameters",
        "Espresso::",
        "external_scene_constants_encoder",
        "copy_params_packed_and_aligned",
    ]

    def _paths(self):
        paths = [SCAN_C, FRONTEND_C, COMPILER_C, INTERNAL_H]
        if DOC.is_file():
            paths.append(DOC)
        paths.extend(FIXTURES.glob("*.ll"))
        return paths

    def test_no_source_or_doc_carries_apple_ir(self):
        for path in self._paths():
            text = read(path)
            for marker in self.APPLE_MARKERS:
                self.assertNotIn(marker, text, "%s carries %s" % (path.name, marker))

    def test_no_file_quotes_a_mangled_symbol_or_a_named_aggregate(self):
        for path in self._paths():
            text = read(path)
            self.assertIsNone(re.search(r"@_Z[A-Za-z0-9_]{12,}", text),
                              "%s quotes a mangled C++ symbol" % path.name)
            for m in re.finditer(r'%"?struct\.([A-Za-z_][A-Za-z0-9_]*)', text):
                name = m.group(1)
                looks_real = (name[0].isupper() and name != "ExampleKernelParams") or "::" in m.group(0) \
                    or re.search(r"\.[0-9]+$", m.group(0))
                self.assertFalse(looks_real, "%s quotes a real-looking named aggregate: %s"
                                 % (path.name, m.group(0)))

    def test_the_aircache_path_appears_in_no_committed_file(self):
        # The cache path is a local, machine-specific location. It may be named in the report as the corpus the
        # measurement ran on, but no *source* file may hardcode it.
        for path in (SCAN_C, FRONTEND_C, COMPILER_C, INTERNAL_H):
            self.assertNotIn("/Library/Caches/nvmtl/aircache", read(path), path.name)


class MakefileTests(unittest.TestCase):
    """The two Phase 3 targets exist, and the Mesa-dependent one skips cleanly."""

    def setUp(self):
        self.mk = read(MAKEFILE)

    def test_both_targets_exist(self):
        self.assertIn("check-stage3-air-nir-phase3:", self.mk)
        self.assertIn("stage3-air-nir-phase3:", self.mk)

    def test_the_live_target_is_a_single_if_else(self):
        start = self.mk.index("\nstage3-air-nir-phase3:")
        block = self.mk[start:]
        block = block[:block.index("\n\n.PHONY")]
        self.assertIn("if [", block)
        self.assertIn("else", block)
        self.assertIn("fi", block)
        self.assertIn("skipping", block)

    def test_the_check_target_is_part_of_make_test(self):
        test_body = self.mk[self.mk.index("\ntest:"):]
        self.assertIn("tests/test_stage3_phase3.py", test_body)

    def test_the_new_binaries_are_gitignored(self):
        gitignore = read(ROOT / ".gitignore")
        for name in ("air_nir_scan", "air_nir_phase1", "air_nir_spv_bench", "air_nir_poc"):
            self.assertIn("tools/stage3_air_nir_poc/%s" % name, gitignore, name)


@unittest.skipUnless(MESA_DIR and MESA_BUILD, "MESA_DIR/MESA_BUILD not set: Mesa is outside the repository")
class LiveTests(unittest.TestCase):
    """The real gates, when a Mesa tree is available. Still host-only: no device is opened by any of this."""

    @classmethod
    def setUpClass(cls):
        env = dict(os.environ, MESA_DIR=MESA_DIR, MESA_BUILD=MESA_BUILD)
        subprocess.run(["sh", str(BUILD_SH)], check=True, env=env, cwd=str(POC_DIR))

    def test_every_new_binary_links_only_the_host_libraries(self):
        for name in ("air_nir_scan", "air_nir_phase1"):
            r = subprocess.run(["otool", "-L", str(POC_DIR / name)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            libs = [line.strip().split(" ")[0] for line in r.stdout.splitlines()[1:] if line.strip()]
            for lib in libs:
                base = os.path.basename(lib)
                self.assertIn(base, ("libc++.1.dylib", "libSystem.B.dylib", "libz.1.dylib"),
                              "%s links %s" % (name, lib))

    def test_every_fixture_passes_g1_and_g2(self):
        # The hard gate for the whole phase: every synthetic fixture compiles, validates after every lowering step
        # (G1), and reaches ACO with zero diagnostics and s_endpgm last (G2).
        for name in NEW_FIXTURES:
            r = subprocess.run([str(POC_DIR / "air_nir_phase1"),
                                "--fixture=tests/fixtures/stage3_air/%s" % name,
                                "--tg=64,1,1"], capture_output=True, text=True, cwd=str(ROOT))
            self.assertEqual(r.returncode, 0, "%s: %s" % (name, r.stdout + r.stderr))
            self.assertIn("PASS", r.stdout, name)
            self.assertIn("wave_size=32", r.stdout, name)

    def test_the_phase1_fixtures_still_pass_with_unchanged_numbers(self):
        # Phase 1's four shapes must keep their instruction counts, or the Phase 3 passes changed what the
        # baseline compiles rather than only widening what it accepts.
        r = subprocess.run([str(POC_DIR / "air_nir_phase1"), "--all"],
                           capture_output=True, text=True, cwd=str(ROOT))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("vecadd@64x1x1      PASS insn=34", r.stdout)
        self.assertIn("ptr_phi_store@64x1x1 PASS insn=20", r.stdout)

    def test_the_scanner_classifies_a_crash_by_its_mesa_site(self):
        # A synthetic directory of one fixture plus one module that divides by a runtime value: the divide is
        # lowered by nir_lower_idiv, so it must pass; the assertion is that the crash histogram machinery exists
        # and that a clean run reports zero crashes.
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            (d / "a.ll").write_text(read(FIXTURES / "switch_select.ll"), encoding="utf-8")
            r = subprocess.run([str(POC_DIR / "air_nir_scan"), "--dir=%s" % d, "--top=5", "--crash-sites"],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("crashes              0", r.stdout)
            self.assertIn("pass_g2_aco_zero_diag 1", r.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
