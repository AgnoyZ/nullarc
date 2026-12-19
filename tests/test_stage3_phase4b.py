#!/usr/bin/env python3
"""Gate Stage 3 Phase 4B (module-internal helper inlining + overflow argument-table ABI) without needing Mesa.

docs/STAGE3-AIR-NIR-PHASE4B.md records what was built and measured. This test runs on every `make test` even on a
machine with no Mesa checkout:

  * the two new synthetic MIT fixtures exist, are hand-written minimal modules, and declare their kernels;
  * the ABI keeps the first four statistics fields in order and appends the overflow-table fields, with
    air_nir_arg_buffer_slots() exported so an encoder/probe can fill the table BO by offset;
  * the front end has the fail-closed inliner (module definition registry, recursion/depth/budget refusals,
    scoped renaming, ret -> continuation phi, per-expansion alloca scratch), the indirect argument-table ABI
    (USER_DATA[0:1] table GPUVA, 8-byte aligned BDA + 4-byte scalar slots, <=16-word direct layout unchanged),
    and the Phase 4B mechanical widenings (llvm.assume, llvm.memset/memcpy constant small blocks, air.sign,
    freeze, unordered fcmp predicates, operand attributes, splat, aggregate insert/extract values);
  * the live probe stays outside the host-only directory, keeps --dry-run free of IOKit calls and covers all
    12 hardware cases including the two Phase 4B ones; the wide-arg case allocates a second VMID B table BO,
    fills it from the exported slots and passes its 64-bit VA in USER_DATA[0:1];
  * the Makefile adds check-stage3-air-nir-phase4b to `make test`, and stage3-air-nir-phase4b-dry-run is a
    single if/else that skips cleanly without Mesa and never passes --live;
  * no Apple IR, mangled symbol, real kernel name or air-cache path enters the new source, fixtures or doc.

When MESA_DIR and MESA_BUILD are both set it additionally builds the probe and runs --dry-run (still zero device
opens). It never runs --live: a live submit needs explicit owner approval and the hardware safety gate.
"""
from pathlib import Path
import os
import re
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]
POC_DIR = ROOT / "tools/stage3_air_nir_poc"
PROBE_DIR = ROOT / "tools/stage3_live_probe"
PROBE_C = PROBE_DIR / "air_nir_live_probe.c"
PROBE_BUILD = PROBE_DIR / "build.sh"
FRONTEND_C = POC_DIR / "air_nir_frontend.c"
COMPILER_C = POC_DIR / "air_nir_compiler.c"
ABI_H = POC_DIR / "air_nir_abi.h"
INTERNAL_H = POC_DIR / "air_nir_internal.h"
SCAN_C = POC_DIR / "air_nir_scan.c"
MAKEFILE = ROOT / "Makefile"
DOC = ROOT / "docs/STAGE3-AIR-NIR-PHASE4B.md"
FIXTURES = ROOT / "tests/fixtures/stage3_air"
NEW_FIXTURES = {
    "helper_inline_basic.ll": "call i32 @clamp_add",
    "wide_arg_buffer.ll": "ptr addrspace(1) %b7",
}

MESA_DIR = os.environ.get("MESA_DIR", "")
MESA_BUILD = os.environ.get("MESA_BUILD", "")


def read(p: Path) -> str:
    return p.read_text(encoding="utf-8")


def strip_c_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.DOTALL)
    return re.sub(r"//[^\n]*", " ", text)


class FixtureTests(unittest.TestCase):
    def test_new_fixtures_exist_mit_and_minimal(self):
        for name, needle in NEW_FIXTURES.items():
            p = FIXTURES / name
            self.assertTrue(p.is_file(), name)
            text = read(p)
            self.assertIn("SPDX-License-Identifier: MIT", text, name)
            self.assertIn(needle, text, name)
            self.assertIn("!air.kernel", text, name)
            self.assertIn("define void @", text, name)
            self.assertLess(len(text.splitlines()), 120, name)
            self.assertIsNone(re.search(r"@_Z[A-Za-z0-9_]{12,}", text), name)

    def test_helper_fixture_exercises_the_inliner_shapes(self):
        text = read(FIXTURES / "helper_inline_basic.ll")
        for needle in ("define internal i32 @clamp_add", "define internal i32 @scale3",
                       "define internal i32 @add", "define internal void @store_result",
                       "tail call", "alloca i32", "ptr addrspace(1) %base",
                       "ret i32 %limit", "ret i32 %plus"):
            self.assertIn(needle, text, needle)

    def test_wide_fixture_exceeds_sixteen_user_data_words(self):
        text = read(FIXTURES / "wide_arg_buffer.ll")
        self.assertEqual(text.count('!"air.buffer"'), 9)
        self.assertEqual(text.count('!"air.arg_type_name"'), 14)
        # 9 buffers * 2 words + 4 scalars = 22 > 16.
        self.assertGreater(9 * 2 + 4, 16)


class AbiTests(unittest.TestCase):
    def setUp(self):
        self.abi = read(ABI_H)
        self.abi_code = strip_c_comments(self.abi)
        self.internal = read(INTERNAL_H)
        self.frontend = read(FRONTEND_C)
        self.fe_code = strip_c_comments(self.frontend)
        self.compiler = strip_c_comments(read(COMPILER_C))

    def test_first_four_stats_fields_and_order_unchanged(self):
        body = self.abi[self.abi.index("typedef struct {\n   uint32_t instructions;"):]
        body = body[:body.index("} air_nir_stats;")]
        fields = re.findall(r"uint32_t\s+(\w+)\s*;", body)
        self.assertEqual(fields[:4], ["instructions", "vgprs", "sgprs", "lds_bytes"])
        for earlier in ("user_sgpr", "scratch_bytes_per_wave", "rsrc1", "rsrc2", "rsrc3", "wave_size",
                        "exec_size", "has_barrier", "has_lds", "has_global_mem", "has_store"):
            self.assertIn(earlier, fields, earlier)
        # Phase 4B added uses_arg_buffer & arg_buffer_bytes immediately after has_store;
        # later phases (e.g., Phase 9 graphics) may append additional fields after them.
        idx_store = fields.index("has_store")
        self.assertEqual(fields[idx_store + 1:idx_store + 3], ["uses_arg_buffer", "arg_buffer_bytes"])

    def test_arg_table_abi_is_exported(self):
        for needle in ("air_nir_arg_slot", "AIR_NIR_ARG_SLOT_BUFFER", "AIR_NIR_ARG_SLOT_SCALAR",
                       "AIR_NIR_ARG_BUFFER_TABLE_ALIGN", "AIR_NIR_ARG_BUFFER_TABLE_MAX",
                       "air_nir_arg_buffer_slots"):
            self.assertIn(needle, self.abi, needle)
        for needle in ("AIR_NIR_MAX_ARG_BUFFERS", "AIR_NIR_MAX_ARG_SCALARS",
                       "AIR_NIR_ARG_BUFFER_MAX_BYTES", "AIR_NIR_ARG_BUFFER_ALIGN"):
            self.assertIn(needle, self.internal, needle)

    def test_direct_layout_is_preserved_and_indirect_is_selected_above_sixteen_words(self):
        # The direct path is guarded by all three bounds; the overflow mode is selected only when it overflows.
        self.assertIn("nb <= AIR_NIR_MAX_BUFFERS && ns <= AIR_NIR_MAX_SCALARS", self.fe_code)
        self.assertIn("nb * 2 + ns <= AIR_NIR_MAX_USER_DATA", self.fe_code)
        self.assertIn("sh->uses_arg_buffer = !direct;", self.fe_code)
        self.assertIn("AC_ARG_SGPR, 2, AC_ARG_VALUE, &sh->arg_buf_arg", self.fe_code)
        self.assertIn("sh->num_user_sgprs = 2;", self.fe_code)
        self.assertIn("AIR_NIR_ARG_BUFFER_ALIGN - 1", self.fe_code)
        # Every buffer/scalar is loaded from the table with nir_load_global in indirect mode.
        self.assertIn("load_arg_buf_entry", self.fe_code)
        self.assertIn("nir_load_global(&f->b, 1, bits, addr", self.fe_code)
        # The compiler reports the two new stats fields.
        self.assertIn("stats->uses_arg_buffer", self.compiler)
        self.assertIn("stats->arg_buffer_bytes", self.compiler)
        self.assertIn("air_nir_arg_buffer_slots", self.compiler)

    def test_ac_arg_registration_order_puts_user_data_first_and_is_checked(self):
        # ac_add_arg() assigns physical SGPR offsets in registration order. The argument-table pointer must be
        # first (USER_DATA[0:1] = s0/s1), then workgroup id (TGID), then tg_size. Registering the table pointer
        # after the system values compiled and passed G1/G2 but hung the 780M on its first hardware run.
        code = self.fe_code
        i_table = code.index("AC_ARG_SGPR, 2, AC_ARG_VALUE, &sh->arg_buf_arg")
        i_wg = code.index("AC_ARG_SGPR, 1, AC_ARG_VALUE, &sh->args.workgroup_ids[0]")
        i_tg = code.index("AC_ARG_SGPR, 1, AC_ARG_VALUE, &sh->args.tg_size")
        self.assertLess(i_table, i_wg, "the argument-table AC_ARG must precede the system-value AC_ARGs")
        self.assertLess(i_wg, i_tg, "RADV order: workgroup id (TGID) then tg_size")
        # And the physical-offset invariant is enforced on every compile (a reorder fails closed).
        for needle in ("the argument-table GPUVA is not ",
                       "workgroup id SGPR ",
                       "offset disagrees with ",
                       "threadgroup-size SGPR offset disagrees ",
                       "sh->args.args[ai].offset != 0u"):
            self.assertIn(needle, code, needle)


class InlinerTests(unittest.TestCase):
    def setUp(self):
        self.src = read(FRONTEND_C)
        self.code = strip_c_comments(self.src)

    def test_module_definitions_are_registered(self):
        self.assertIn("register_module_functions", self.code)
        self.assertIn("find_module_fn", self.code)
        self.assertIn("register_module_functions(&p)", self.code)

    def test_recursion_and_budget_are_fail_closed(self):
        self.assertIn("AIR_INLINE_MAX_DEPTH", self.src)
        self.assertIn("AIR_INLINE_MAX_CALLS", self.src)
        self.assertIn("AIR_INLINE_MAX_LINES", self.src)
        for needle in ("is recursive; inlining is bounded", "inline depth limit",
                       "expanded line budget", "expanded calls"):
            self.assertIn(needle, self.code, needle)
        # Inliner refusals return AIR_NIR_ERR_UNSUPPORTED, not a generic parse error.
        self.assertIn("p.unsupported", self.code)
        self.assertIn("return AIR_NIR_ERR_UNSUPPORTED;", self.code)
        self.assertIn("unsupported(f->p, \"call to '%s' is not supported", self.code)

    def test_expansion_binds_arguments_renames_and_merges_returns(self):
        for needle in ("rename_helper_line", "split_old", "split_new",
                       "= bitcast %s %s to %s", "phi_rewrite_pred", "= phi %s "):
            self.assertIn(needle, self.code, needle)
        # Helper labels and SSA names are scoped with a unique prefix; aggregate type names are preserved.
        self.assertIn("__inl%u_", self.code)
        self.assertIn("is_type_name", self.code)
        # alloca inside a helper goes through the ordinary scratch allocator when the inlined body is parsed.
        self.assertIn("unsigned off = alloc_scratch(f->sh, size, align);", self.code)

    def test_aggregate_values_are_scratch_blobs(self):
        self.assertIn("ty_is_aggregate", self.code)
        self.assertIn("agg_alloc_blob", self.code)
        self.assertIn("agg_copy_bytes", self.code)
        self.assertIn("emit_insertvalue_instr", self.code)
        self.assertIn("emit_extractvalue_instr", self.code)
        # An aggregate load/store keeps the field layout instead of handing NIR a zero-width value.
        self.assertIn("storing an aggregate requires a value blob", self.code)


class MechanicalWideningTests(unittest.TestCase):
    def setUp(self):
        self.code = strip_c_comments(read(FRONTEND_C))

    def test_llvm_assume_is_a_noop(self):
        self.assertIn('strcmp(name, "llvm.assume") == 0', self.code)

    def test_memset_memcpy_small_constant_blocks_are_unrolled_and_large_ones_fail_closed(self):
        self.assertIn("AIR_MEM_INTRINSIC_MAX_BYTES", self.code)
        self.assertIn('strncmp(name, "llvm.memset.", 12) == 0', self.code)
        self.assertIn('strncmp(name, "llvm.memcpy.", 12) == 0', self.code)
        self.assertIn("with a non-constant length is not supported", self.code)
        self.assertIn("small-block limit", self.code)

    def test_sign_freeze_predicates_and_operand_attrs(self):
        self.assertIn('strcmp(op, "sign") == 0', self.code)
        self.assertIn("nir_op_fsign", self.code)
        self.assertIn("nir_op_isign", self.code)
        self.assertIn('strcmp(op, "freeze") == 0', self.code)
        self.assertIn('{"ugt", nir_op_fltu, true}', self.code)
        self.assertIn('{"uge", nir_op_fgeu, false}', self.code)
        self.assertIn("skip_operand_attrs", self.code)
        self.assertIn('accept_word(pp, "splat")', self.code)
        self.assertIn("hex_float_value", self.code)

    def test_no_trace_instrumentation_was_left_behind(self):
        self.assertNotIn("AIR_NIR_TRACE", self.code)
        self.assertNotIn("AIR_NIR_TRACE", strip_c_comments(read(COMPILER_C)))

    def test_scanner_maps_new_phrases(self):
        scan = strip_c_comments(read(SCAN_C))
        for needle in ("UNSUPPORTED:INLINE:recursive", "UNSUPPORTED:INLINE:depth",
                       "UNSUPPORTED:INLINE:budget", "more than 32 scalar arguments"):
            self.assertIn(needle, scan, needle)


class ProbeContractTests(unittest.TestCase):
    def setUp(self):
        self.src = read(PROBE_C)
        self.code = strip_c_comments(self.src)

    def test_probe_is_outside_the_host_only_poc_directory(self):
        self.assertNotIn(POC_DIR, PROBE_C.parents)
        for p in POC_DIR.iterdir():
            if p.suffix in (".c", ".h", ".sh"):
                self.assertNotIn("IOServiceOpen", strip_c_comments(read(p)), p.name)
        self.assertNotIn("-framework IOKit", read(POC_DIR / "build.sh"))

    def test_probe_has_twelve_cases_including_phase4b(self):
        names = re.findall(r'\{\s*CASE_[A-Z0-9_]+,\s*"([^"]+)"', self.src)
        self.assertEqual(len(names), 12, names)
        for want in ("vecadd", "simdgroup_reduce@64x1x1", "simdgroup_reduce@48x1x1",
                     "switch_select", "shufflevector_shapes", "air_math_family",
                     "threadgroup_buffer", "parser_shapes",
                     "ptr_phi_store@cond=1", "ptr_phi_store@cond=0",
                     "helper_inline_basic", "wide_arg_buffer"):
            self.assertIn(want, names, want)
        for fixture in re.findall(r'\{\s*CASE_[A-Z0-9_]+,\s*"[^"]+",\s*"([^"]+)"', self.src):
            self.assertTrue((FIXTURES / fixture).is_file(), fixture)

    def test_wide_arg_case_uses_a_second_vmid_b_table_bo(self):
        self.assertIn("air_nir_arg_buffer_slots", self.code)
        self.assertIn("AIR_NIR_ARG_BUFFER_TABLE_MAX", self.code)
        self.assertIn("AIR_NIR_ARG_SLOT_BUFFER", self.code)
        self.assertIn("AIR_NIR_ARG_SLOT_SCALAR", self.code)
        # A dedicated table BO is allocated through the PhxBringup transport and its VA goes to USER_DATA[0:1].
        self.assertIn("argument-table BO allocation", self.src)
        self.assertIn("d->user_data[0] = (uint32_t)(arg_table_va & 0xFFFFFFFFu)", self.code)
        self.assertIn("d->user_data[1] = (uint32_t)(arg_table_va >> 32)", self.code)
        self.assertIn("arg_buf", self.src)
        self.assertIn("expect_arg_buffer", self.src)

    def test_dry_run_never_opens_a_device(self):
        self.assertIn("--dry-run", self.src)
        self.assertIn("--live", self.src)
        dry = self.code[self.code.index("static int run_dry("):self.code.index("static int run_live(")]
        for forbidden in ("nvmtl_phxn_c_open", "nvmtl_phxn_c_submit", "IOServiceOpen",
                          "nvmtl_phxn_c_bo_alloc", "nvmtl_phxn_c_wait_seq"):
            self.assertNotIn(forbidden, dry, forbidden)
        self.assertIn("no device opened", self.src)

    def test_live_has_the_safety_gate(self):
        live = self.code[self.code.index("static int run_live("):]
        self.assertIn("geteuid() != 501", live)
        self.assertIn("kext_build != 36", live)
        self.assertIn("snapshot_drifted", live)
        for fault in ("debug.phx_pm_errors", "debug.phx_hang_kills", "debug.phx_soft_resets",
                      "debug.phx_uma_vram_faults", "debug.phxfb_zc_faults"):
            self.assertIn(fault, self.src, fault)
        self.assertIn("WindowServer", self.src)
        self.assertIn("snapshot_gates_online", live)
        self.assertLess(live.index("nvmtl_phxn_c_wait_seq"), live.index("snapshot_drifted"))
        self.assertLess(live.index("snapshot_drifted"), live.index("compare_output"))

    def test_build_script_links_the_expected_frameworks(self):
        build = read(PROBE_BUILD)
        self.assertIn("-framework IOKit", build)
        self.assertIn("-framework CoreFoundation", build)
        self.assertIn("air_nir_frontend.c", build)
        self.assertIn("air_nir_compiler.c", build)
        self.assertIn("libaco.a", build)


class MakefileTests(unittest.TestCase):
    def setUp(self):
        self.mk = read(MAKEFILE)

    def test_targets_exist_and_check_is_in_make_test(self):
        self.assertIn("check-stage3-air-nir-phase4b:", self.mk)
        self.assertIn("stage3-air-nir-phase4b-dry-run:", self.mk)
        test_body = self.mk[self.mk.index("\ntest:"):]
        self.assertIn("tests/test_stage3_phase4b.py", test_body)

    def test_dry_run_target_is_a_single_if_else_and_skips_without_mesa(self):
        start = self.mk.index("\nstage3-air-nir-phase4b-dry-run:")
        block = self.mk[start:]
        block = block[:block.index("\n\n.PHONY")]
        self.assertIn("if [", block)
        self.assertIn("else", block)
        self.assertIn("fi", block)
        self.assertIn("skipping", block)
        self.assertIn("--dry-run", block)

    def test_makefile_never_runs_live(self):
        recipes = [l for l in self.mk.splitlines() if not l.lstrip().startswith("#")]
        for line in recipes:
            self.assertNotIn("--i-understand-live-gpu", line,
                             f"Makefile recipe must never pass live acknowledgement flag: {line!r}")
            if "air_nir_live_probe" in line or "STAGE3_P4_PROBE" in line:
                self.assertNotIn("--live", line,
                                 f"Makefile recipe must never run air_nir_live_probe --live: {line!r}")
            if "--live" in line:
                is_echo = line.lstrip().startswith(("@echo", "echo"))
                is_refusal_check = "rc=$$?" in line or "expected 3" in line
                self.assertTrue(is_echo or is_refusal_check,
                                f"unexpected --live invocation in Makefile recipe: {line!r}")


class PrivacyTests(unittest.TestCase):
    APPLE_MARKERS = [
        "_ZN5metal",
        "MPSNDArrayKernelParameters",
        "Espresso::",
        "external_scene_constants_encoder",
        "copy_params_packed_and_aligned",
    ]

    def _paths(self):
        paths = [FRONTEND_C, COMPILER_C, ABI_H, INTERNAL_H, SCAN_C, PROBE_C, PROBE_BUILD,
                 FIXTURES / "helper_inline_basic.ll", FIXTURES / "wide_arg_buffer.ll"]
        if DOC.is_file():
            paths.append(DOC)
        return paths

    def test_no_apple_ir_or_mangled_symbol_in_the_new_files(self):
        for path in self._paths():
            text = read(path)
            for marker in self.APPLE_MARKERS:
                self.assertNotIn(marker, text, "%s carries %s" % (path.name, marker))
            self.assertIsNone(re.search(r"@_Z[A-Za-z0-9_]{12,}", text),
                              "%s quotes a mangled C++ symbol" % path.name)
            for m in re.finditer(r'%"?struct\.([A-Za-z_][A-Za-z0-9_]*)', text):
                name = m.group(1)
                looks_real = (name[0].isupper() and name != "ExampleKernelParams") or "::" in m.group(0) \
                    or re.search(r"\.[0-9]+$", m.group(0))
                self.assertFalse(looks_real, "%s quotes a real-looking named aggregate: %s"
                                 % (path.name, m.group(0)))

    def test_no_aircache_path_in_sources(self):
        for path in (FRONTEND_C, COMPILER_C, ABI_H, INTERNAL_H, SCAN_C, PROBE_C):
            self.assertNotIn("/Library/Caches/nvmtl/aircache", read(path), path.name)


@unittest.skipUnless(MESA_DIR and MESA_BUILD, "MESA_DIR/MESA_BUILD not set: Mesa is outside the repository")
class DryRunTests(unittest.TestCase):
    """Build the probe and run --dry-run. Still host-only: no device is opened by any of this."""

    @classmethod
    def setUpClass(cls):
        cls.bin = ROOT / "build/tools/air_nir_live_probe"
        env = dict(os.environ, MESA_DIR=MESA_DIR, MESA_BUILD=MESA_BUILD)
        subprocess.run(["sh", str(PROBE_BUILD), str(cls.bin)], check=True, env=env, cwd=str(ROOT))

    def test_dry_run_passes_all_twelve_cases(self):
        r = subprocess.run([str(self.bin), "--dry-run"], capture_output=True, text=True, cwd=str(ROOT))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(r.stdout.count("DRY "), 12, r.stdout)
        self.assertEqual(r.stdout.count("PASS"), 13, r.stdout)
        self.assertIn("no device opened", r.stdout)
        self.assertIn("helper_inline_basic", r.stdout)
        self.assertIn("wide_arg_buffer", r.stdout)
        self.assertIn("arg-table ABI", r.stdout)
        self.assertIn("scratch base+TMPRING_SIZE", r.stdout)

    def test_probe_links_iokit_only_in_the_probe(self):
        r = subprocess.run(["otool", "-L", str(self.bin)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("IOKit.framework", r.stdout)
        self.assertIn("CoreFoundation.framework", r.stdout)

    def test_new_fixtures_pass_g1_and_g2_through_the_host_harness(self):
        env = dict(os.environ, MESA_DIR=MESA_DIR, MESA_BUILD=MESA_BUILD)
        subprocess.run(["sh", str(POC_DIR / "build.sh")], check=True, env=env, cwd=str(POC_DIR))
        for name in NEW_FIXTURES:
            r = subprocess.run([str(POC_DIR / "air_nir_phase1"),
                                "--fixture=tests/fixtures/stage3_air/%s" % name, "--tg=64,1,1"],
                               capture_output=True, text=True, cwd=str(ROOT))
            self.assertEqual(r.returncode, 0, "%s: %s" % (name, r.stdout + r.stderr))
            self.assertIn("PASS", r.stdout, name)
            self.assertIn("wave_size=32", r.stdout, name)


if __name__ == "__main__":
    unittest.main(verbosity=2)
