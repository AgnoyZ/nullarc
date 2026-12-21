#!/usr/bin/env python3
"""Gate the Stage 3 Phase 2 AIR coverage scan and the same-process SPIR-V baseline without needing Mesa.

docs/STAGE3-AIR-NIR-PHASE2.md records what was built and measured. This test is the part that must run on every
`make test`, on a machine with no Mesa checkout at all:

  * the new scanner (air_nir_scan.c) keeps its CLI contract and stays host-only;
  * the SPIR-V baseline (air_nir_spv_bench.c) keeps both gates the AIR path has -- nir_validate_shader on every
    step (G1) and a zero-byte ACO stderr capture plus the s_endpgm check (G2) -- and the G4 timing loop does not
    validate inside the timed region;
  * the GLSL twins exist, are MIT-licensed, and express the same kernel as their AIR fixture;
  * no source file or fixture can carry Apple IR into the repository, and no new source names a device, a live
    system path, or a live bundle;
  * the front end's fail-closed rule is intact: an unknown AIR intrinsic or LLVM instruction is still an error,
    never a skip;
  * the three Phase 1 correctness bugs Phase 2 fixed (the workgroup-id USER_DATA word, the user-vs-system SGPR
    accounting, and the getelementptr element stride) are covered by a regression assertion.

When MESA_DIR and MESA_BUILD are both set it additionally builds and runs the scanner over a synthetic fixture
directory and the SPIR-V bench, and asserts the numbers the report quotes.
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
SPV_BENCH_C = POC_DIR / "air_nir_spv_bench.c"
FRONTEND_C = POC_DIR / "air_nir_frontend.c"
COMPILER_C = POC_DIR / "air_nir_compiler.c"
INTERNAL_H = POC_DIR / "air_nir_internal.h"
BUILD_SH = POC_DIR / "build.sh"
MAKEFILE = ROOT / "Makefile"

MESA_DIR = os.environ.get("MESA_DIR", "")
MESA_BUILD = os.environ.get("MESA_BUILD", "")


def read(p: Path) -> str:
    return p.read_text(encoding="utf-8")


def strip_c_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.DOTALL)
    return re.sub(r"//[^\n]*", " ", text)


class ScannerTests(unittest.TestCase):
    """air_nir_scan.c keeps the CLI the report documents and the host-only boundary."""

    def setUp(self):
        self.src = read(SCAN_C)
        self.code = strip_c_comments(self.src)

    def test_the_cli_flags_exist(self):
        for flag in ("--dir=", "--limit=", "--top=", "--buffer-only", "--offset=", "--max-file-bytes="):
            self.assertIn(flag, self.src, flag)

    def test_it_classifies_the_four_counts(self):
        for token in ("total_ll", "non_compute", "compute_total", "compute_has_tex", "compute_buffer_only"):
            self.assertIn(token, self.code, token)

    def test_it_reports_the_three_gate_counts(self):
        for token in ("pass_parse", "pass_g1_validate", "pass_g2_aco_zero_diag"):
            self.assertIn(token, self.code, token)

    def test_it_isolates_a_module_crash(self):
        # A real cache contains modules that reach a Mesa assertion; a scanner that dies on the first one measures
        # nothing past it. The isolation is a fork per module with the result crossing a pipe.
        self.assertIn("fork()", self.code)
        self.assertIn("pipe(fds)", self.code)
        self.assertIn("waitpid", self.code)
        self.assertIn("CRASH:", self.src)

    def test_it_frees_every_shader_it_builds(self):
        # Every air_nir_compile_text() that succeeds has a matching air_nir_free() on every path out.
        self.assertGreaterEqual(self.code.count("air_nir_compile_text"), 2)
        self.assertGreaterEqual(self.code.count("air_nir_free"), 2)

    def test_the_histogram_can_never_print_an_apple_identifier(self):
        # The privacy rule is enforced in code, not by review: a token that is not a generic construct name is
        # folded into a bucket instead of being printed.
        self.assertIn("token_is_generic_construct", self.code)
        self.assertIn("<non-generic>", self.code)
        # The rule itself: a leading _ % @ ! $ or any uppercase is refused.
        body = re.search(r"token_is_generic_construct\(const char \*tok\)\s*\{(.*?)\n\}", self.code, re.DOTALL)
        self.assertIsNotNone(body)
        self.assertIn("'_'", body.group(1))
        self.assertIn("'%'", body.group(1))

    def test_no_device_or_live_path(self):
        for token in ("IOServiceOpen", "vkCreateInstance", "vkCreateDevice", "MTLCreateSystemDefaultDevice",
                      "NVMTLDriver.bundle", "NMTrustList", "ioreg", "RENAME_SWAP"):
            self.assertNotIn(token, self.code, token)


class SpvBenchTests(unittest.TestCase):
    """air_nir_spv_bench.c enforces the same two gates and the same timing discipline as the AIR harness."""

    def setUp(self):
        self.src = read(SPV_BENCH_C)
        self.code = strip_c_comments(self.src)

    def test_g1_runs_after_every_step(self):
        # nir_validate_shader must appear throughout the chain, not once at the end.
        self.assertGreaterEqual(self.code.count("nir_validate_shader"), 8)
        self.assertIn('nir_validate_shader(nir, "final")', self.code)

    def test_g2_zero_diagnostics_gate_is_present_and_fails_closed(self):
        self.assertIn("tmpfile()", self.code)
        self.assertIn("dup2(fileno(diag), fileno(stderr))", self.code)
        self.assertIn("diag_bytes > 0", self.code)
        self.assertIn("0xBFB00000u", self.code)
        # The capture machinery itself fails closed: no listener is an error, not a silent pass.
        self.assertIn("cannot create the stderr capture file", self.src)
        self.assertIn("cannot redirect stderr for the zero-diagnostics gate", self.src)

    def test_the_timed_loop_does_not_validate(self):
        # Same bug class Phase 1 fixed: validating inside the timing loop measures the gate, not the compiler.
        self.assertIn("/*validate=*/false", read(SPV_BENCH_C))
        self.assertIn("/*validate=*/true", read(SPV_BENCH_C))

    def test_it_alternates_the_two_paths(self):
        # Alternating the order means a warm cache benefits both paths instead of whichever ran second.
        self.assertIn("i & 1", self.code)

    def test_it_reports_the_two_phase_split(self):
        for token in ("frontend_ms", "backend_ms", "total_median", "total_p10", "total_p90"):
            self.assertIn(token, self.code, token)

    def test_it_does_not_use_pack_64_2x32(self):
        # Condition 1's habit: the split form, never the combined one.
        self.assertIn("nir_pack_64_2x32_split", self.code)
        self.assertNotIn("nir_pack_64_2x32(", self.code)

    def test_it_links_no_device_framework(self):
        self.assertNotIn("-framework IOKit", self.code)
        self.assertNotIn("-framework Metal", self.code)
        self.assertNotIn("-lvulkan", self.code)


class GlslTwinTests(unittest.TestCase):
    """The SPIR-V side compiles the same kernels the AIR side does."""

    def test_the_twins_exist_and_are_mit(self):
        for name in ("vecadd.comp", "simdgroup_reduce.comp"):
            p = FIXTURES / name
            self.assertTrue(p.is_file(), name)
            self.assertIn("SPDX-License-Identifier: MIT", read(p), name)

    def test_vecadd_twin_matches_the_air_kernel(self):
        text = read(FIXTURES / "vecadd.comp")
        self.assertIn("gl_GlobalInvocationID.x", text)
        self.assertIn("p.C.v[i] = p.A.v[i] + p.B.v[i]", text)
        self.assertIn("GL_EXT_buffer_reference", text)
        # The same local_size as the AIR fixture's declared shape.
        self.assertIn("layout(local_size_x = 64) in;", text)

    def test_reduce_twin_uses_the_same_algorithm(self):
        text = read(FIXTURES / "simdgroup_reduce.comp")
        # The AIR fixture's three operations, expressed the way SPIR-V can: a workgroup barrier, a subgroup
        # barrier, and a whole-simdgroup sum.
        self.assertIn("barrier()", text)
        self.assertIn("subgroupBarrier()", text)
        self.assertIn("subgroupAdd(", text)
        # The same 256-byte LDS footprint (64 x uint).
        self.assertIn("shared uint sdata[64]", text)

    def test_no_spirv_binary_is_committed(self):
        for p in FIXTURES.iterdir():
            self.assertNotEqual(p.suffix, ".spv", p.name)


class PrivacyTests(unittest.TestCase):
    """No Apple IR, no Apple framework name, no raw cache file may enter the repository."""

    # Concrete identifiers that were once pasted into this work and must never come back. They are matched against
    # the RAW text -- comments and prose included -- because the earlier version of this test stripped comments
    # before searching, and that is precisely how a real kernel name and a real Metal struct type name survived
    # into the report and two source comments. An explanatory comment can describe the *shape* of an Apple
    # identifier without quoting one; if a comment needs a literal to make its point, that literal is a leak.
    APPLE_MARKERS = [
        "_ZN5metal",                       # a mangled Apple C++ symbol
        "MPSNDArrayKernelParameters",      # a real Metal parameter-struct type name
        "Espresso::",                      # a real Apple framework namespace
        "external_scene_constants_encoder", # a real cached kernel name
        "copy_params_packed_and_aligned",  # a real cached parameter-struct type name
    ]

    def test_no_source_or_doc_carries_apple_ir(self):
        paths = [SCAN_C, SPV_BENCH_C, FRONTEND_C, COMPILER_C,
                 ROOT / "docs/STAGE3-AIR-NIR-PHASE2.md"]
        for path in paths:
            if not path.is_file():
                continue
            text = read(path)
            for marker in self.APPLE_MARKERS:
                self.assertNotIn(marker, text, "%s carries %s" % (path.name, marker))

    def test_no_file_quotes_a_mangled_symbol_or_a_named_aggregate(self):
        # A structural backstop for identifiers not on the list above. Two shapes are refused outright:
        #
        #   * a mangled Itanium C++ symbol long enough to carry template arguments;
        #   * a named aggregate that looks like a real C++ type rather than a placeholder: a CamelCase name, a
        #     namespace separator, or a dotted disambiguating suffix. The source comments legitimately use
        #     `%struct.foo` / `%struct.p` / `%struct.ExampleKernelParams` to explain the grammar, and none of
        #     those match.
        paths = [SCAN_C, SPV_BENCH_C, FRONTEND_C, COMPILER_C,
                 ROOT / "docs/STAGE3-AIR-NIR-PHASE2.md"]
        for path in paths:
            if not path.is_file():
                continue
            text = read(path)
            self.assertIsNone(re.search(r"@_Z[A-Za-z0-9_]{12,}", text),
                              "%s quotes a mangled C++ symbol" % path.name)
            for m in re.finditer(r'%"?struct\.([A-Za-z_][A-Za-z0-9_]*)', text):
                name = m.group(1)
                looks_real = (name[0].isupper() and name != "ExampleKernelParams") or "::" in m.group(0) \
                    or re.search(r"\.[0-9]+$", m.group(0))
                self.assertFalse(looks_real, "%s quotes a real-looking named aggregate: %s"
                                 % (path.name, m.group(0)))

    def test_the_scan_reads_the_cache_read_only(self):
        code = strip_c_comments(read(SCAN_C))
        # No write, unlink, rename or truncation anywhere in the scanner.
        for token in ("fopen(path, \"w", "unlink(", "rename(", "O_WRONLY", "O_RDWR", "ftruncate"):
            self.assertNotIn(token, code, token)

    def test_the_aircache_path_appears_in_no_committed_file(self):
        # The cache path is a local, machine-specific location. It may be named in the report as the corpus the
        # measurement ran on, but no source file may hardcode it.
        for path in (SCAN_C, SPV_BENCH_C, FRONTEND_C, COMPILER_C):
            self.assertNotIn("/Library/Caches/nvmtl/aircache", read(path), path.name)


class FailClosedTests(unittest.TestCase):
    """Phase 0/1's red lines are still enforced."""

    def test_an_unknown_intrinsic_is_still_an_error(self):
        code = strip_c_comments(read(FRONTEND_C))
        self.assertIn("AIR intrinsic '%s' is not implemented by this front end", code)
        # There is no "skip unknown instruction" path.
        self.assertNotIn("skip unknown", code)
        self.assertNotIn("ignore unknown", code)

    def test_the_llvm_intrinsic_table_is_a_whitelist(self):
        code = strip_c_comments(read(FRONTEND_C))
        # emit_llvm_intrinsic returns false for a name outside its table, and the caller then fails.
        self.assertIn("emit_llvm_intrinsic", code)
        self.assertIn("is not supported (only air.* and the modelled llvm.* intrinsics are)", code)

    def test_condition_1_is_still_emitted(self):
        code = strip_c_comments(read(FRONTEND_C))
        self.assertIn("nir_pack_64_2x32_split", code)
        self.assertNotIn("nir_pack_64_2x32(", code)


class Phase1BugRegressionTests(unittest.TestCase):
    """The three Phase 1 correctness bugs Phase 2 found and fixed, asserted so they cannot come back."""

    def setUp(self):
        self.code = strip_c_comments(read(FRONTEND_C))

    def test_thread_position_in_grid_registers_the_workgroup_id(self):
        # thread_position_in_grid expands to workgroup_id * group_size + local_id, so the workgroup id's AC_ARG
        # has to exist even though the metadata never names air.threadgroup_position_in_grid. Phase 1 did not
        # register it and every thread in a group computed the same index from an undefined SGPR.
        # The AC_ARG registration switch is the one that sets has_wg_id (load_named_arg also has a
        # AIR_ARG_THREAD_POS_GRID case, but it only produces a value).
        hits = re.findall(r"case AIR_ARG_THREAD_POS_GRID:(.*?)break;", self.code, re.DOTALL)
        self.assertTrue(hits, "AIR_ARG_THREAD_POS_GRID must be handled")
        # Per-axis bool has_wg_id[3] (1D/2D/3D) or scalar has_wg_id must be marked true for thread_position_in_grid.
        self.assertTrue(
            any(re.search(r"sh->has_wg_id(?:\[[^\]]+\])?\s*=\s*true;", h) for h in hits),
            "the registration switch must set has_wg_id (or has_wg_id[d]) for thread_position_in_grid",
        )
        # And the registered axes must actually add workgroup_ids[0..2] system SGPR args.
        self.assertIn("sh->args.workgroup_ids[0]", self.code)

    def test_user_sgprs_counts_only_user_data(self):
        # The workgroup id and the group size arrive as system SGPRs on gfx10+, so they must not be counted in
        # RSRC2's USER_SGPR field. Phase 1 counted them, which made the field larger than the packet.
        exprs = re.findall(r"sh->num_user_sgprs\s*=\s*([^;]+);", self.code)
        self.assertTrue(exprs, "num_user_sgprs must be assigned")
        direct = [e for e in exprs if "num_buffers" in e]
        self.assertTrue(direct, "the direct layout must count buffers and scalars")
        expr = direct[0]
        # Phase 17: scalar-equivalent USER_DATA words (num_scalar_words) covers 1-word scalars plus the 2-word
        # air.position_in_patch argument; a 1-word-only formula named num_scalars is no longer sufficient.
        self.assertTrue("num_scalars" in expr or "num_scalar_words" in expr,
                        "the direct layout must count buffers and scalar words")
        for e in exprs:
            self.assertNotIn("has_wg_id", e)
            self.assertNotIn("has_tg_size", e)

    def test_gep_descends_through_the_indexed_type(self):
        # LLVM scales each getelementptr index by the type it steps through, and the type changes as the indices
        # descend. Phase 1 scaled every index by the pointee, which turned `[64 x i32], i64 0, i64 %tid` into
        # tid * 256 instead of tid * 4.
        self.assertIn("air_type cur = pointee;", self.code)
        self.assertIn("cur = *cur.elem;", self.code)
        # A struct index offsets by the field, not by a size multiple.
        self.assertIn("cur.field_off[field]", self.code)


class MakefileTests(unittest.TestCase):
    """The two targets exist and the Mesa-dependent one skips cleanly."""

    def setUp(self):
        self.mk = read(MAKEFILE)

    def test_both_targets_exist(self):
        self.assertIn("check-stage3-air-nir-phase2:", self.mk)
        self.assertIn("stage3-air-nir-phase2:", self.mk)

    def test_the_live_target_is_a_single_if_else(self):
        # The brief's requirement: one `if ...; then ...; else ...; fi` block so an unset MESA_DIR exits 0.
        # Skip the .PHONY line and take the recipe up to the next target.
        start = self.mk.index("\nstage3-air-nir-phase2:")
        block = self.mk[start:]
        block = block[:block.index("\n\n.PHONY")]
        self.assertIn("if [", block)
        self.assertIn("else", block)
        self.assertIn("fi", block)
        self.assertIn("skipping", block)

    def test_the_check_target_is_part_of_make_test(self):
        test_body = self.mk[self.mk.index("\ntest:"):]
        self.assertIn("tests/test_stage3_phase2.py", test_body)

    def test_the_scanner_binary_is_gitignored(self):
        gitignore = read(ROOT / ".gitignore")
        self.assertIn("tools/stage3_air_nir_poc/air_nir_scan", gitignore)
        self.assertIn("tools/stage3_air_nir_poc/air_nir_spv_bench", gitignore)


@unittest.skipUnless(MESA_DIR and MESA_BUILD, "MESA_DIR/MESA_BUILD not set: Mesa is outside the repository")
class LiveTests(unittest.TestCase):
    """The real thing, when a Mesa tree is available. Still host-only: no device is opened by any of this."""

    @classmethod
    def setUpClass(cls):
        env = dict(os.environ, MESA_DIR=MESA_DIR, MESA_BUILD=MESA_BUILD)
        subprocess.run(["sh", str(BUILD_SH)], check=True, env=env, cwd=str(POC_DIR))

    def test_every_new_binary_links_only_the_host_libraries(self):
        for name in ("air_nir_scan", "air_nir_spv_bench"):
            r = subprocess.run(["otool", "-L", str(POC_DIR / name)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            libs = [line.strip().split(" ")[0] for line in r.stdout.splitlines()[1:] if line.strip()]
            for lib in libs:
                base = os.path.basename(lib)
                self.assertIn(base, ("libc++.1.dylib", "libSystem.B.dylib", "libz.1.dylib"),
                              "%s links %s" % (name, lib))

    def test_the_scanner_classifies_a_synthetic_directory(self):
        # A directory of the three fixtures plus a non-compute module: the four counts must be exact.
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            (d / "a.ll").write_text(read(FIXTURES / "vecadd.ll"), encoding="utf-8")
            (d / "b.ll").write_text(read(FIXTURES / "ptr_phi_store.ll"), encoding="utf-8")
            (d / "c.ll").write_text(read(FIXTURES / "simdgroup_reduce.ll"), encoding="utf-8")
            (d / "d.ll").write_text("define void @f() {\n  ret void\n}\n", encoding="utf-8")
            r = subprocess.run([str(POC_DIR / "air_nir_scan"), "--dir=%s" % d, "--top=5"],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("files_scanned        4", r.stdout)
            self.assertIn("non_compute          1", r.stdout)
            self.assertIn("compute_total        3", r.stdout)
            self.assertIn("compute_buffer_only  3", r.stdout)
            self.assertIn("pass_g2_aco_zero_diag 3", r.stdout)
            # Nothing crashed and nothing was refused: all three fixtures are in the modelled subset.
            self.assertIn("crashes              0", r.stdout)

    def test_the_spirv_bench_closes_g3_and_g4(self):
        r = subprocess.run([str(POC_DIR / "air_nir_spv_bench"), "--repeat=3"],
                           capture_output=True, text=True, timeout=1800)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("air_nir_spv_bench: OK", r.stdout)
        # Three comparisons, each with both paths' G2 line and a G4 ratio.
        self.assertEqual(r.stdout.count("insn_delta="), 3, r.stdout)
        self.assertEqual(r.stdout.count("ratio air/spv"), 3, r.stdout)
        self.assertEqual(r.stdout.count("wave_size AIR=32 SPV=32"), 3, r.stdout)
        # The instruction counts the report quotes.
        self.assertIn("AIR  insn=34", r.stdout)
        self.assertIn("SPV  insn=31", r.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
