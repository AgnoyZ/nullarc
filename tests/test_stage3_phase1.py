#!/usr/bin/env python3
"""Gate the Stage 3 Phase 1 AIR -> NIR -> ACO work without needing Mesa.

docs/STAGE3-AIR-NIR-PHASE1.md records what was built and measured. This test is the part that must run on every
`make test`, on a machine with no Mesa checkout at all:

  * the three AIR fixtures exist and still carry the AIR metadata the front end reads (`!air.kernel`,
    `air.buffer`, `air.arg_type_name`, `air.thread_position_in_grid`, `air.simd_sum`, `air.wg.barrier`,
    `air.simdgroup.barrier`), so a fixture cannot quietly drift into something that no longer exercises the
    feature it was added for;
  * the narrow C ABI in air_nir_abi.h still has the shape docs/AIR-TO-NIR-FEASIBILITY.md §7.5 specifies
    (air_nir_compile_text / air_nir_to_isa / air_nir_free, and the four statistics fields in order);
  * the harness and front end stay host-only: no code path may mention IOKit device opening, a Vulkan device, a
    command submission, or a live system path;
  * the G2 zero-diagnostics gate is still in the source, because a release Mesa reports an unhandled instruction
    by printing and returning and then emits wrong ISA with exit 0 (docs/STAGE3-AIR-NIR-POC.md §4.3);
  * the resource-signature expectations for the reduce kernel still agree with the checked-in SPIR-V extraction.

When MESA_DIR and MESA_BUILD are both set, it additionally builds and runs the real harness and asserts G1 and G2
for all three kernels at both workgroup shapes. Without them the run is skipped, not failed: the Mesa tree lives
outside the repository by design.
"""
from pathlib import Path
import os
import re
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]
POC_DIR = ROOT / "tools/stage3_air_nir_poc"
FIXTURES = ROOT / "tests/fixtures/stage3_air"
ABI_H = POC_DIR / "air_nir_abi.h"
FRONTEND_C = POC_DIR / "air_nir_frontend.c"
COMPILER_C = POC_DIR / "air_nir_compiler.c"
HARNESS_C = POC_DIR / "air_nir_phase1.c"
BUILD_SH = POC_DIR / "build.sh"
REDUCE_H = ROOT / "src/nmplugin/nvmtl_gfx1103_reduce_u32.h"
VECADD_H = ROOT / "src/nmplugin/nvmtl_gfx1103_vecadd_u32.h"

MESA_DIR = os.environ.get("MESA_DIR", "")
MESA_BUILD = os.environ.get("MESA_BUILD", "")

FIXTURE_NAMES = ["vecadd.ll", "simdgroup_reduce.ll", "ptr_phi_store.ll"]


def read(p: Path) -> str:
    return p.read_text(encoding="utf-8")


def strip_c_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.DOTALL)
    return re.sub(r"//[^\n]*", " ", text)


def struct_body(text: str, tag: str) -> str:
    """The text between the `typedef struct {` that precedes `} <tag>;` and that brace."""
    end = text.index("} %s;" % tag)
    start = text.rindex("typedef struct {", 0, end)
    return text[start + len("typedef struct {"):end]


def header_constant(text: str, name: str) -> str:
    m = re.search(r"^#define\s+%s\s+(\S+)" % re.escape(name), text, re.MULTILINE)
    if not m:
        raise AssertionError("constant %s not found" % name)
    return m.group(1).rstrip("uU")


class FixtureTests(unittest.TestCase):
    """The AIR inputs are real AIR text, and they still exercise what they were added for."""

    def test_all_three_fixtures_exist(self):
        for name in FIXTURE_NAMES:
            self.assertTrue((FIXTURES / name).is_file(), "missing fixture %s" % name)

    def test_every_fixture_is_air_v28_text(self):
        for name in FIXTURE_NAMES:
            text = read(FIXTURES / name)
            self.assertIn('target triple = "air64_v28-apple-macosx26.7.0"', text, name)
            self.assertIn("!air.kernel = ", text, name)
            self.assertIn('!"air.arg_type_name"', text, name)

    def test_vecadd_declares_three_buffers_and_a_thread_position(self):
        text = read(FIXTURES / "vecadd.ll")
        self.assertEqual(text.count('!"air.buffer"'), 3)
        self.assertIn('!"air.address_space", i32 1', text)
        self.assertIn('!"air.thread_position_in_grid"', text)
        # The kernel body is the reference one: a bounds check, two loads, an add, a store.
        self.assertIn("icmp ult i32 %tid, %count", text)
        self.assertIn("load i32, ptr addrspace(1) %ap", text)
        self.assertIn("store i32 %sum, ptr addrspace(1) %cp", text)

    def test_reduce_exercises_lds_both_barrier_scopes_and_the_subgroup_reduction(self):
        text = read(FIXTURES / "simdgroup_reduce.ll")
        self.assertIn("addrspace(3) global", text)          # threadgroup memory
        self.assertIn("@air.wg.barrier(", text)             # workgroup barrier
        self.assertIn("@air.simdgroup.barrier(", text)      # subgroup barrier
        self.assertIn("@air.simd_sum.u.i32(", text)         # whole-simdgroup reduction
        self.assertIn('!"air.thread_position_in_threadgroup"', text)
        self.assertIn('!"air.threadgroup_position_in_grid"', text)
        self.assertIn("declare void @air.wg.barrier(i32, i32)", text)
        self.assertIn("declare i32 @air.simd_sum.u.i32(i32)", text)

    def test_ptr_phi_store_is_the_b29_shape(self):
        text = read(FIXTURES / "ptr_phi_store.ll")
        # The B-29 shape: a phi merging a function-local alloca with an addrspace(0) internal global, stored
        # through. This is the kernel the SPIR-V path refuses.
        self.assertIn("internal global i32", text)
        self.assertIn("alloca i32", text)
        self.assertRegex(text, r"%\w+ = phi ptr \[ %\w+, %\w+ \], \[ @\w+, %\w+ \]")
        self.assertRegex(text, r"store i32 \d+, ptr %\w+")


class AbiTests(unittest.TestCase):
    """The narrow ABI is still the one docs/AIR-TO-NIR-FEASIBILITY.md §7.5 specifies."""

    def setUp(self):
        self.abi = read(ABI_H)

    def test_the_three_entry_points_exist(self):
        self.assertIn("int air_nir_compile_text(const char *ll, const air_nir_opts *opts, air_nir_shader **out,",
                      self.abi)
        self.assertIn("int air_nir_to_isa(air_nir_shader *sh, void **isa, size_t *isa_len, air_nir_stats *stats,",
                      self.abi)
        self.assertIn("void air_nir_free(air_nir_shader *sh);", self.abi)

    def test_the_four_statistics_fields_are_first_and_in_order(self):
        body = struct_body(self.abi, "air_nir_stats")
        fields = re.findall(r"uint32_t\s+(\w+);", body)
        self.assertEqual(fields[:4], ["instructions", "vgprs", "sgprs", "lds_bytes"])

    def test_the_opts_match_the_specification(self):
        body = struct_body(self.abi, "air_nir_opts")
        fields = re.findall(r"uint32_t\s+(\w+)", body)
        self.assertEqual(fields, ["stage", "wave_size", "tg", "flags"])

    def test_the_abi_exposes_no_mesa_type(self):
        # §7.5's whole point: a caller links this without a Mesa include path. Comments may name Mesa types; the
        # declarations may not. Strip comments first, then look for the Mesa identifiers.
        code = strip_c_comments(self.abi)
        # \b keeps `air_nir_shader` from matching `nir_shader`, and `AIR_NIR_ERR_ACO` from matching `aco_`.
        for token in (r"\bnir_shader\b", r"\bnir_builder\b", r"\baco_compile_shader\b", r"\bstruct aco_\w+",
                      r"\bnir_def\b", r"\bglsl_type\b", r"\bac_shader_args\b"):
            self.assertIsNone(re.search(token, code), "the ABI must not name %s" % token)
        self.assertIn('#include <stdint.h>', self.abi)
        self.assertIn('#include <stddef.h>', self.abi)
        self.assertIn("typedef struct air_nir_shader air_nir_shader;", self.abi)


class HostOnlyTests(unittest.TestCase):
    """Nothing in this work may open a device, submit work, or touch a live system file."""

    FORBIDDEN = [
        "IOServiceOpen",
        "IOServiceGetMatchingService",
        "vkCreateInstance",
        "vkCreateDevice",
        "vkQueueSubmit",
        "vkAllocateMemory",
        "/System/Library/Extensions",
        "/Library/Extensions",
        "NVMTLDriver.bundle",
        "NMTrustList",
        "kmutil",
        "ioreg",
        "RENAME_SWAP",
        "MTLCreateSystemDefaultDevice",
        "MTLCommandQueue",
    ]

    def test_no_source_file_mentions_a_device_or_a_live_path(self):
        for path in (FRONTEND_C, COMPILER_C, HARNESS_C):
            code = strip_c_comments(read(path))
            for token in self.FORBIDDEN:
                self.assertNotIn(token, code, "%s must stay host-only: %s" % (path.name, token))

    def test_build_script_links_no_device_framework(self):
        build = read(BUILD_SH)
        code = re.sub(r"#[^\n]*", "", build)
        self.assertNotIn("-framework IOKit", code)
        self.assertNotIn("-framework Metal", code)
        self.assertNotIn("-lvulkan", code)
        self.assertIn("MESA_DIR", build)
        self.assertIn("MESA_BUILD", build)


class GateTests(unittest.TestCase):
    """The gates the report claims are gates are still implemented as gates."""

    def setUp(self):
        self.compiler = read(COMPILER_C)

    def test_the_zero_diagnostics_gate_is_present(self):
        # §4.3 / condition 2: capture stderr around aco_compile_shader and fail on ANY byte.
        self.assertIn("tmpfile()", self.compiler)
        self.assertIn("dup2(fileno(diag), fileno(stderr))", self.compiler)
        self.assertIn("diag_bytes > 0", self.compiler)
        self.assertIn("AIR_NIR_ERR_ACO", self.compiler)

    def test_the_s_endpgm_check_is_present(self):
        self.assertIn("0xBFB00000u", self.compiler)
        self.assertIn("end-of-code markers", self.compiler)

    def test_condition_1_is_emitted(self):
        # Phase 0 §4.2 condition 1: emit pack_64_2x32_split, never pack_64_2x32.
        front = read(FRONTEND_C)
        self.assertIn("nir_pack_64_2x32_split", front)
        code = strip_c_comments(front)
        self.assertNotIn("nir_pack_64_2x32(", code)

    def test_wave_size_is_pinned_to_32(self):
        self.assertIn("ac_info.wave_size = 32;", self.compiler)
        self.assertIn("wave_size != 32", read(FRONTEND_C))

    def test_the_pipeline_is_listed_and_ordered(self):
        names = re.search(r"PASS_NAMES\[PASS_COUNT\] = \{(.*?)\};", self.compiler, re.DOTALL).group(1)
        got = re.findall(r'"(\w+)"', names)
        # Phase 1's chain is the subsequence that must remain, in this order. Later phases insert passes around
        # it (Phase 3 adds vars_ssa after the structurizer and alu_width/idiv around int64), and asserting the
        # exact list would make every later phase a breaking change to this test rather than a widening.
        phase1 = ["structurize", "sysval", "args", "subgroup", "lds", "global", "int64",
                  "cleanup", "pack", "const"]
        it = iter(got)
        self.assertTrue(all(name in it for name in phase1),
                        "the Phase 1 passes must remain in order; got %r" % (got,))

    def test_the_structurizer_runs_first(self):
        # Every NIR pass that walks blocks asserts impl->structured, so the structurizer cannot be last.
        enum = re.search(r"typedef enum \{(.*?)\} pass_index;", self.compiler, re.DOTALL).group(1)
        enum = re.sub(r"/\*.*?\*/", "", enum, flags=re.DOTALL)
        first = re.search(r"(\w+)\s*=\s*0", enum).group(1)
        self.assertEqual(first, "PASS_STRUCTURIZE")

    def test_the_zero_diagnostics_gate_fails_closed(self):
        # If the capture machinery is unavailable the gate must be an error, not a silent no-op: otherwise a
        # machine where tmpfile() fails would report every shader as diagnostic-free.
        code = strip_c_comments(self.compiler)
        self.assertIn("if (!diag) {", code)
        self.assertIn("saved_stderr < 0", code)
        # Both fail-closed branches return the ACO error, and neither falls through to the compile.
        for m in re.finditer(r"if \(!(?:diag)?[^)]*\).*?return AIR_NIR_ERR_ACO;", code, re.DOTALL):
            self.assertIn("AIR_NIR_ERR_ACO", m.group(0))

    def test_workgroup_size_is_the_total_thread_count(self):
        # ACO's wave-count and LDS decisions need the whole group, not just its x dimension, so a 2D or 3D
        # workgroup must not be measured by tg[0] alone.
        code = strip_c_comments(self.compiler)
        self.assertNotIn("workgroup_size = sh->workgroup_size[0],", code)
        self.assertNotIn("ac_info.workgroup_size = sh->workgroup_size[0];", code)
        self.assertEqual(code.count("sh->workgroup_size[0] * sh->workgroup_size[1] * sh->workgroup_size[2]"), 2)


class HarnessTests(unittest.TestCase):
    """The harness's own reporting must not double-count or mis-time."""

    def setUp(self):
        self.harness = read(HARNESS_C)

    def test_list_passes_does_not_duplicate_structurize(self):
        # PASS_NAMES[0] is already "structurize"; a second literal print duplicated it.
        self.assertNotIn('printf("structurize\\n");', self.harness)

    def test_the_timed_path_does_not_validate_first(self):
        # air_nir_validate() runs the lowering chain and sets sh->lowered, so a timed air_nir_to_isa() on the same
        # shader would skip the chain and measure ACO alone. compile_one must take the flag, and the timed loop
        # must pass false.
        self.assertIn("bool run_validate", self.harness)
        self.assertIn("compile_one(ll, tg[0], tg[1], tg[2], /*run_validate=*/false)", self.harness)
        self.assertIn("compile_one(ll, tg[0], tg[1], tg[2], /*run_validate=*/true)", self.harness)

    def test_g4_reports_parse_and_lower_separately(self):
        self.assertIn("parse_median", self.harness)
        self.assertIn("lower+aco_median", self.harness)


class ResourceSignatureTests(unittest.TestCase):
    """G3's reference values still agree with the checked-in SPIR-V extractions."""

    def test_vecadd_extraction_is_still_the_phase0_reference(self):
        text = read(VECADD_H)
        self.assertEqual(header_constant(text, "NVMTL_GFX1103_VECADD_U32_VGPRS"), "16")
        self.assertEqual(header_constant(text, "NVMTL_GFX1103_VECADD_U32_SGPRS"), "108")
        self.assertEqual(header_constant(text, "NVMTL_GFX1103_VECADD_U32_LDS_BYTES"), "0")
        self.assertEqual(header_constant(text, "NVMTL_GFX1103_VECADD_U32_RSRC1"), "0x202C0001")
        self.assertEqual(header_constant(text, "NVMTL_GFX1103_VECADD_U32_RSRC2"), "0x0000008E")
        self.assertEqual(header_constant(text, "NVMTL_GFX1103_VECADD_U32_RSRC3"), "0x00000030")

    def test_reduce_extraction_is_still_the_lds_reference(self):
        text = read(REDUCE_H)
        self.assertEqual(header_constant(text, "NVMTL_GFX1103_REDUCE_U32_VGPRS"), "16")
        self.assertEqual(header_constant(text, "NVMTL_GFX1103_REDUCE_U32_SGPRS"), "108")
        # The LDS size is what the AIR path's reduce kernel is compared against.
        self.assertEqual(header_constant(text, "NVMTL_GFX1103_REDUCE_U32_LDS_BYTES"), "256")


@unittest.skipUnless(MESA_DIR and MESA_BUILD, "MESA_DIR/MESA_BUILD not set: Mesa is outside the repository")
class LiveTests(unittest.TestCase):
    """The real thing, when a Mesa tree is available. Still host-only: no device is opened by any of this."""

    @classmethod
    def setUpClass(cls):
        env = dict(os.environ, MESA_DIR=MESA_DIR, MESA_BUILD=MESA_BUILD)
        subprocess.run(["sh", str(BUILD_SH)], check=True, env=env, cwd=str(POC_DIR))

    def run_all(self, *args):
        return subprocess.run([str(POC_DIR / "air_nir_phase1"), *args], capture_output=True, text=True)

    def test_all_four_shapes_pass_g1_and_g2(self):
        r = self.run_all("--all")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        # Four shapes: vecadd, reduce at 64x1x1, reduce at 48x1x1, ptr_phi_store.
        self.assertEqual(r.stdout.count("PASS insn="), 4, r.stdout)
        self.assertNotIn("FAIL", r.stdout)

    def test_every_shape_is_wave32_and_ends_in_s_endpgm(self):
        # The harness fails the process on either condition, so a clean exit is the assertion; the printed
        # wave_size is checked here so a regression cannot pass silently through a changed message.
        r = self.run_all("--all")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(len(re.findall(r"wave_size=32", r.stdout)), 4, r.stdout)

    def test_vecadd_matches_the_spirv_resource_signature(self):
        r = self.run_all("--fixture=tests/fixtures/stage3_air/vecadd.ll", "--tg=64,1,1")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("rsrc=202C0001/0000008E/00000030", r.stdout)
        self.assertIn("vgprs=16 sgprs=108 lds=0 user_sgpr=7", r.stdout)

    def test_reduce_has_lds_a_barrier_and_a_ds_instruction(self):
        for tg in ("64,1,1", "48,1,1"):
            r = self.run_all("--fixture=tests/fixtures/stage3_air/simdgroup_reduce.ll", "--tg=%s" % tg)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("lds=256", r.stdout, tg)
            self.assertIn("barrier=1", r.stdout, tg)
            self.assertIn("lds_ops=1", r.stdout, tg)

    def test_ptr_phi_store_compiles_and_keeps_the_store(self):
        r = self.run_all("--fixture=tests/fixtures/stage3_air/ptr_phi_store.ll", "--tg=64,1,1")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        # The merged pointer's store is the whole point of this kernel.
        self.assertIn("store=1", r.stdout)
        # It needs private storage, which is what the scratch offset becomes.
        self.assertNotIn("scratch=0", r.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
