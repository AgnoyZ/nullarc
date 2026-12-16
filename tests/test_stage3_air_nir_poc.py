#!/usr/bin/env python3
"""Gate the Stage 3 Phase 0 AIR -> NIR -> ACO harness without needing Mesa.

docs/STAGE3-AIR-NIR-POC.md describes the PoC and its measured result. This test is the part of that work that must
run on every `make test`, on a machine with no Mesa checkout at all:

  * the harness source still builds the shader with nir_builder, validates it, and calls aco_compile_shader with
    AC_HW_COMPUTE_SHADER / wave 32 / GFX11 -- so the PoC cannot quietly rot into something else;
  * the resource-signature gate in the harness still compares against the *checked-in* SPIR-V extraction
    (src/nmplugin/nvmtl_gfx1103_vecadd_u32.h), and the constants it hard-codes agree with that header;
  * build.sh / pass-matrix.sh stay host-only: no code path may mention IOKit device opening, a Vulkan device, a
    command submission or a live system path.

When MESA_DIR and MESA_BUILD are both set, it additionally builds and runs the real harness and asserts the three
gates (nir_validate_shader, aco_compile_shader + s_endpgm, RSRC match). Without them the run is skipped, not
failed: the Mesa tree lives outside the repository by design (docs/STAGE3-AIR-NIR-POC.md §2), so a CI machine or a
fresh clone legitimately does not have it.
"""
from pathlib import Path
import os
import re
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]
POC_DIR = ROOT / "tools/stage3_air_nir_poc"
POC_SRC = POC_DIR / "air_nir_poc.c"
BUILD_SH = POC_DIR / "build.sh"
MATRIX_SH = POC_DIR / "pass-matrix.sh"
VECADD_H = ROOT / "src/nmplugin/nvmtl_gfx1103_vecadd_u32.h"

MESA_DIR = os.environ.get("MESA_DIR", "")
MESA_BUILD = os.environ.get("MESA_BUILD", "")


def read(p: Path) -> str:
    return p.read_text(encoding="utf-8")


def header_constant(text: str, name: str) -> str:
    m = re.search(r"^#define\s+%s\s+(\S+)" % re.escape(name), text, re.MULTILINE)
    if not m:
        raise AssertionError("constant %s not found in %s" % (name, VECADD_H))
    return m.group(1).rstrip("uU")


def strip_c_comments(text: str) -> str:
    """Drop /* ... */ and // ... so a design note that *names* a forbidden API does not trip the scan."""
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.DOTALL)
    return re.sub(r"//[^\n]*", " ", text)


class HarnessShapeTests(unittest.TestCase):
    """What the PoC is, asserted on the source so it cannot drift silently."""

    def setUp(self):
        self.src = read(POC_SRC)

    def test_builds_the_shader_with_nir_builder(self):
        self.assertIn("nir_builder_init_simple_shader(MESA_SHADER_COMPUTE", self.src)
        self.assertIn("workgroup_size[0] = 64", self.src)

    def test_validates_before_compiling(self):
        # nir_validate_shader must be called on the built shader and again after every lowering step.
        self.assertIn('nir_validate_shader(nir, "air_nir_poc built")', self.src)
        self.assertIn('nir_validate_shader(nir, "air_nir_poc final")', self.src)
        self.assertIn("nir_validate_shader(nir, (label))", self.src)

    def test_compiles_compute_at_wave32_on_gfx11(self):
        self.assertIn("ac_info.hw_stage = AC_HW_COMPUTE_SHADER", self.src)
        self.assertIn("ac_info.wave_size = 32", self.src)
        self.assertIn("info.gfx_level = GFX11", self.src)
        self.assertIn("info.family = CHIP_PHOENIX", self.src)
        self.assertIn("aco_compile_shader(", self.src)

    def test_prints_isa(self):
        # The exit gate in §7.2 is "prints ISA"; the dword dump is what the report quotes.
        self.assertIn("for (unsigned i = 0; i < cap.code_dw; i++)", self.src)
        self.assertIn("0x%08X", self.src)

    def test_has_no_live_system_or_gpu_path(self):
        # A string scan of the *code*, deliberately crude: any of these appearing outside a comment is a design
        # regression, not a false positive to work around.
        code = strip_c_comments(self.src)
        forbidden = [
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
        ]
        for token in forbidden:
            self.assertNotIn(token, code, "harness must stay host-only: %s" % token)

    def test_accepts_external_mesa_paths(self):
        build = read(BUILD_SH)
        self.assertIn("MESA_DIR", build)
        self.assertIn("MESA_BUILD", build)
        # The harness never builds Mesa itself; it refuses with an actionable message instead.
        self.assertIn("missing", build)

    def test_pass_matrix_covers_every_stage(self):
        src = self.src
        stages = re.search(r"stage_names\[\] = \{(.*?)\};", src, re.DOTALL).group(1)
        names = re.findall(r'\[STAGE_\w+\] = "(\w+)"', stages)
        self.assertEqual(
            names, ["built", "sysval", "args", "global", "int64", "cleanup", "pack", "const", "done"]
        )
        matrix = read(MATRIX_SH)
        for name in names[:-1]:  # "done" is not a prefix worth stopping at
            self.assertRegex(matrix, r"\b%s\b" % re.escape(name),
                             "pass-matrix.sh does not exercise stage %s" % name)


class ResourceSignatureTests(unittest.TestCase):
    """The harness's G3 gate must keep comparing against the checked-in SPIR-V extraction."""

    def setUp(self):
        self.src = read(POC_SRC)
        self.header = read(VECADD_H)

    def test_harness_expectations_match_the_extracted_header(self):
        # The values hard-coded in air_nir_poc.c's G3 block.
        want = {
            "want_vgprs": header_constant(self.header, "NVMTL_GFX1103_VECADD_U32_VGPRS"),
            "want_sgprs": header_constant(self.header, "NVMTL_GFX1103_VECADD_U32_SGPRS"),
            "want_lds": header_constant(self.header, "NVMTL_GFX1103_VECADD_U32_LDS_BYTES"),
            "want_rsrc1": header_constant(self.header, "NVMTL_GFX1103_VECADD_U32_RSRC1"),
            "want_rsrc2": header_constant(self.header, "NVMTL_GFX1103_VECADD_U32_RSRC2"),
            "want_rsrc3": header_constant(self.header, "NVMTL_GFX1103_VECADD_U32_RSRC3"),
        }
        # The G3 block declares the expectations across two `const unsigned` lines.
        decl = re.search(r"const unsigned (want_vgprs.*?);\s*\n\s*bool abi_match", self.src, re.DOTALL)
        self.assertIsNotNone(decl, "the G3 expectation block is missing or was restructured")
        decl = decl.group(1)
        for name, value in want.items():
            m = re.search(r"\b%s = (\w+)" % name, decl)
            self.assertIsNotNone(m, "%s missing from the G3 block" % name)
            got = m.group(1)
            # Values are decimal or 0x-prefixed hex, both with a u suffix.
            self.assertEqual(int(got.rstrip("u"), 0), int(value, 0),
                             "%s drifted from %s" % (name, VECADD_H.name))

    def test_user_sgpr_expectation_matches_the_header(self):
        # The Stage 1C vecadd block is three BDAs plus a scalar: 7 user SGPRs.
        self.assertEqual(header_constant(self.header, "NVMTL_GFX1103_VECADD_U32_USER_SGPR"), "7")
        self.assertIn("#define NIR_POC_NUM_USER_SGPRS 7u", self.src)


@unittest.skipUnless(MESA_DIR and MESA_BUILD, "MESA_DIR/MESA_BUILD not set: Mesa is outside the repository")
class LiveHarnessTests(unittest.TestCase):
    """The real thing, when a Mesa tree is available. Still host-only: no device is opened by any of this."""

    @classmethod
    def setUpClass(cls):
        env = dict(os.environ, MESA_DIR=MESA_DIR, MESA_BUILD=MESA_BUILD)
        subprocess.run(["sh", str(BUILD_SH)], check=True, env=env, cwd=str(POC_DIR))

    def run_poc(self, *args):
        return subprocess.run([str(POC_DIR / "air_nir_poc"), *args], capture_output=True, text=True)

    def test_full_pipeline_passes_all_gates(self):
        r = self.run_poc()
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        for gate in (
            "G1 nir_validate_shader(built): PASS",
            "G1 nir_validate_shader(final): PASS",
            "G2 aco_compile_shader: PASS",
            "s_endpgm=PASS",
            "G3 abi_match_vs_spirv_path=PASS",
        ):
            self.assertIn(gate, r.stdout)

    def test_isa_is_wave32_and_short(self):
        r = self.run_poc()
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        m = re.search(r"^G2 wave_size=(\d+)", r.stdout, re.MULTILINE)
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), "32")
        n = re.search(r"^G2 real_instructions=(\d+)", r.stdout, re.MULTILINE)
        self.assertIsNotNone(n)
        # The Stage 1C SPIR-V vecadd is 30 dwords including the UMR markers. The NIR path is allowed to differ
        # (§7.4 G3), but a wildly larger shader would mean a lowering problem worth noticing.
        self.assertLess(int(n.group(1)), 60)

    def test_every_required_lowering_is_actually_required(self):
        # The measurement behind §4 of the report: omit a pass and ACO must refuse.
        for pass_ in ("sysval", "args", "global", "cleanup"):
            r = self.run_poc("--omit=%s" % pass_)
            self.assertNotEqual(r.returncode, 0, "omitting %s still compiled; the report's pass list is wrong" % pass_)

    def test_optional_passes_are_recorded_as_optional(self):
        # int64 and const are in the pipeline because RADV runs them, but this kernel does not need them.
        for pass_ in ("int64", "const"):
            r = self.run_poc("--omit=%s" % pass_)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
