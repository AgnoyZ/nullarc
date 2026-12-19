#!/usr/bin/env python3
"""Gate Stage 3 Phase 4A (GFX11 scratch encoding + the first live AIR -> NIR -> ACO probe) without needing Mesa.

docs/STAGE3-AIR-NIR-PHASE4A.md records what was built and measured on the 780M. This test is the part that runs on
every `make test`, on a machine with no Mesa checkout:

  * the GFX11 scratch encoding is present in nvmtl_pm4_compute.{h,c}: the correct Mesa register pair
    (R_00B840/R_00B844, not 0xB8A4/0xB8A8), the 256-byte WAVESIZE granule, the tmpring helper and fail-closed
    validation in both the encoder and the CP packet-walk gate;
  * the live probe lives outside tools/stage3_air_nir_poc (that directory stays host-only), keeps --dry-run free
    of IOKit calls, and covers all 10 hardware cases (9 fixtures, simdgroup_reduce at 64x1x1 and 48x1x1,
    ptr_phi_store at cond=1 and cond=0);
  * the Makefile adds the check target to `make test` and a dry-run target that skips cleanly without Mesa and
    never passes --live;
  * no Apple IR, mangled symbol, named aggregate or cache path enters the new source or doc.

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
PM4_H = ROOT / "src/nmplugin/nvmtl_pm4_compute.h"
PM4_C = ROOT / "src/nmplugin/nvmtl_pm4_compute.c"
BACKEND_TEST = ROOT / "tests/test_native_compute_backend.c"
FRONTEND_C = POC_DIR / "air_nir_frontend.c"
MAKEFILE = ROOT / "Makefile"
DOC = ROOT / "docs/STAGE3-AIR-NIR-PHASE4A.md"
FIXTURES = ROOT / "tests/fixtures/stage3_air"

MESA_DIR = os.environ.get("MESA_DIR", "")
MESA_BUILD = os.environ.get("MESA_BUILD", "")


def read(p: Path) -> str:
    return p.read_text(encoding="utf-8")


def strip_c_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.DOTALL)
    return re.sub(r"//[^\n]*", " ", text)


class ScratchEncoderTests(unittest.TestCase):
    """The GFX11 scratch register and TMPRING_SIZE contract, asserted on the encoder source."""

    def setUp(self):
        self.h = read(PM4_H)
        self.h_code = strip_c_comments(self.h)
        self.c = read(PM4_C)
        self.c_code = strip_c_comments(self.c)

    def test_the_correct_mesa_scratch_base_registers_are_used(self):
        # Mesa's generated amdgfxregs.h names R_00B840/R_00B844 as COMPUTE_DISPATCH_SCRATCH_BASE_LO/HI and
        # radv_queue.c programs them as va >> 8 and va >> 40. 0xB8A4/0xB8A8 are DDID_INDEX/SHADER_CHKSUM.
        self.assertIn("#define NVMTL_R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO 0x0000B840u", self.h)
        self.assertIn("#define NVMTL_R_00B844_COMPUTE_DISPATCH_SCRATCH_BASE_HI 0x0000B844u", self.h)
        self.assertIn("NVMTL_SH_COMPUTE_DISPATCH_SCRATCH_BASE_LO", self.h)
        self.assertIn("NVMTL_SH_COMPUTE_DISPATCH_SCRATCH_BASE_HI", self.h)
        # The SH register index is (0xB840 - 0xB000) >> 2 == 0x210 and 0x211.
        self.assertIn("/* 0x210 */", self.h)
        self.assertIn("/* 0x211 */", self.h)
        # And the source records the Mesa provenance so the numbers are not bare guesses.
        self.assertIn("radv_queue.c", self.h)
        self.assertIn("ac_shader_util.c", self.h)
        self.assertIn("amdgfxregs.h", self.h)

    def test_tmpring_fields_are_gfx11_256_byte_units(self):
        # S_00B860_WAVES = bits 0..11, S_00B860_WAVESIZE = bits 12..29; on GFX11 WAVESIZE is 256-byte units
        # (ac_binary.c multiplies by 256, vs 1024 below GFX11; ac_gpu_info.c shift 8 vs 10).
        self.assertIn("#define NVMTL_TMPRING_WAVES_SHIFT          0u", self.h)
        self.assertIn("#define NVMTL_TMPRING_WAVES_MASK           0x00000FFFu", self.h)
        self.assertIn("#define NVMTL_TMPRING_WAVESIZE_SHIFT       12u", self.h)
        self.assertIn("#define NVMTL_TMPRING_WAVESIZE_MASK        0x3FFFF000u", self.h)
        self.assertIn("#define NVMTL_GFX11_SCRATCH_GRANULE       256u", self.h)
        self.assertIn("#define NVMTL_GFX11_SCRATCH_GRANULE_SHIFT 8u", self.h)

    def test_the_tmpring_helper_encodes_the_mesa_formula(self):
        self.assertIn("nvmtl_pm4_gfx11_tmpring", self.h)
        self.assertIn("nvmtl_pm4_gfx11_tmpring", self.c)
        body = self.c[self.c.index("nvmtl_pm4_gfx11_tmpring(uint32_t"):]
        body = body[:body.index("static nvmtl_pm4_status scratch_validate_fields")]
        # stride = bytes_per_wave | 256, WAVESIZE field = stride >> 8, waves = scratch_size / stride.
        self.assertIn("bytes_per_wave | NVMTL_GFX11_SCRATCH_GRANULE", body)
        self.assertIn("stride >> NVMTL_GFX11_SCRATCH_GRANULE_SHIFT", body)
        self.assertIn("scratch_size / (uint64_t)stride", body)
        self.assertIn("NVMTL_TMPRING_WAVESIZE_MAX", body)
        self.assertIn("NVMTL_GFX11_SCRATCH_MAX_WAVES", body)

    def test_scratch_fields_are_optional_and_backward_compatible(self):
        # Both dispatch structs carry the three optional fields; the backend unit tests assert they are all-zero
        # for the existing encoders and byte-identical to the pre-scratch stream.
        for struct in ("nvmtl_native_compute_shader", "nvmtl_pm4_stage1c_dispatch"):
            self.assertIn("} " + struct + ";", self.h)
        for field in ("scratch_bytes_per_wave", "scratch_va", "scratch_size"):
            self.assertGreaterEqual(self.h.count(field), 4, field)
        self.assertIn("NVMTL_PM4_ERR_SCRATCH", self.h)
        self.assertIn("NVMTL_PM4_ERR_SCRATCH", self.c)
        # The scratch-free path keeps the existing stream: scratch packets are guarded by scratch_en.
        self.assertIn("scratch_validate_fields", self.c_code)
        self.assertIn("stage1c_has_scratch", self.c_code)
        self.assertIn("if (scratch_en)", self.c_code)
        self.assertIn("if (!skip_state && scratch_en) need += 7u;", self.c_code)
        self.assertIn("(stage1c_has_scratch(d) ? 7u : 0u)", self.c_code)
        # The general builder's hard-coded TMPRING_SIZE 0 is replaced by the computed word.
        self.assertIn("emit_set_sh_reg(c, NVMTL_SH_COMPUTE_TMPRING_SIZE, scratch_tmpring);", self.c_code)
        self.assertNotIn("NVMTL_SH_COMPUTE_TMPRING_SIZE, 0u", self.c_code)

    def test_fail_closed_validation_and_cp_gate_are_present(self):
        # Missing base, unaligned base, too-small size, wrong SCRATCH_EN all refuse with ERR_SCRATCH.
        body = self.c[self.c.index("scratch_validate_fields(uint32_t"):]
        body = body[:body.index("static int shader_has_scratch")]
        for needle in ("!rsrc_en", "bytes_per_wave == 0", "scratch_va == 0",
                       "NVMTL_GFX11_SCRATCH_ALIGN - 1u", "NVMTL_PM4_ERR_SCRATCH"):
            self.assertIn(needle, body, needle)
        # The CP packet-walk gate tracks the scratch registers and refuses SCRATCH_EN without base/ring
        # (via the shared ib_dispatch_scratch_ok helper invoked from nvmtl_pm4_validate_ib).
        gate_section = self.c[self.c.index("static int ib_dispatch_scratch_ok("):]
        gate = self.c[self.c.index("nvmtl_pm4_validate_ib(const uint32_t"):]
        self.assertIn("ib_dispatch_scratch_ok(", gate)
        self.assertIn("have_scratch_lo", gate)
        self.assertIn("have_scratch_hi", gate)
        self.assertIn("NVMTL_RSRC2_SCRATCH_EN", gate_section)
        self.assertIn("NVMTL_TMPRING_WAVES_MASK", gate_section)
        self.assertIn("NVMTL_TMPRING_WAVESIZE_MASK", gate_section)
        # The batch pipeline identity includes the scratch state.
        self.assertIn("prev_scratch_va", self.h)
        self.assertIn("prev_scratch_size", self.h)
        self.assertIn("prev_scratch_bytes_per_wave", self.c_code)

    def test_backend_tests_cover_scratch(self):
        t = read(BACKEND_TEST)
        for name in ("test_gfx11_scratch_tmpring", "test_stage1c_scratch_encoding",
                     "test_stage1c_scratch_refusals", "test_validate_ib_scratch_gate"):
            self.assertIn("static void %s(void)" % name, t, name)
            self.assertIn("%s();" % name, t, name)



class FrontendHardwareFixTests(unittest.TestCase):
    """The three AIR front-end bugs the first hardware run exposed and fixed."""

    def setUp(self):
        self.src = read(FRONTEND_C)
        self.code = strip_c_comments(self.src)

    def test_the_gep_first_index_scales_by_the_whole_pointee(self):
        # getelementptr <3 x float>, ptr %a, i64 %tid must advance 12 bytes per index, not 4. The first index is
        # a pointer advance scaled by the whole pointee; only later array/vector indices scale by the element.
        self.assertIn("cur.kind == TY_VEC && cur.elem && !is_first", self.code)
        self.assertIn("if (!is_first && cur.kind == TY_VEC && cur.elem)", self.code)

    def test_float_to_float_casts_are_exact(self):
        # Mesa's imprecise algebraic rule f2f32(f2f16(x)) -> f2f32(x) folded an explicit half round-trip away.
        self.assertIn("nir_f2f_exact", self.code)
        self.assertIn("nir_fp_exact", self.code)
        self.assertNotIn("nir_f2fN(&f->b", self.code)
        calls = re.findall(r"nir_f2fN\(", self.code)
        self.assertEqual(len(calls), 1, "only nir_f2f_exact may call nir_f2fN")

    def test_hex_half_literal_is_decoded_to_its_float_value(self):
        # 0xH3C00 was passed as the integer 0x3C00 to nir_imm_float16(), producing 15360.0 instead of 1.0.
        self.assertIn("_mesa_half_to_float((uint16_t)raw)", self.code)
        self.assertIn("util/half_float.h", self.src)

class ProbeContractTests(unittest.TestCase):
    """The live probe exists, stays outside the host-only directory, and covers every case."""

    def setUp(self):
        self.src = read(PROBE_C)
        self.code = strip_c_comments(self.src)

    def test_probe_is_outside_the_host_only_poc_directory(self):
        self.assertTrue(PROBE_C.is_file())
        self.assertNotIn(POC_DIR, PROBE_C.parents)
        # The host-only boundary still has no IOKit call in its sources.
        for p in POC_DIR.iterdir():
            if p.suffix in (".c", ".h", ".sh"):
                self.assertNotIn("IOServiceOpen", strip_c_comments(read(p)), p.name)
        build = read(POC_DIR / "build.sh")
        self.assertNotIn("-framework IOKit", build)

    def test_probe_uses_the_narrow_abi_and_the_pm4_encoder(self):
        for needle in ("air_nir_compile_text", "air_nir_validate", "air_nir_to_isa",
                       "nvmtl_pm4_emit_compute_dispatch_bda", "nvmtl_pm4_validate_ib",
                       "nvmtl_pm4_stage1c_dispatch", "nvmtl_phxn_c_open",
                       "nvmtl_phxn_c_submit", "nvmtl_phxn_c_wait_seq"):
            self.assertIn(needle, self.code, needle)
        # The compiler stats the probe packs from are all read and checked.
        for needle in ("rsrc1", "rsrc2", "rsrc3", "user_sgpr", "lds_bytes",
                       "scratch_bytes_per_wave", "wave_size"):
            self.assertIn(needle, self.code, needle)
        # Scratch is passed through the new optional fields.
        for needle in ("scratch_va", "scratch_size", "scratch_bytes_per_wave"):
            self.assertIn(needle, self.code, needle)

    def test_probe_has_ten_cases_including_the_two_phase4_shapes(self):
        names = re.findall(r'\{\s*CASE_[A-Z0-9_]+,\s*"([^"]+)"', self.src)
        # Phase 4B appended two cases (helper_inline_basic, wide_arg_buffer); the ten Phase 4A cases stay.
        self.assertEqual(len(names), 12, names)
        for want in ("vecadd", "simdgroup_reduce@64x1x1", "simdgroup_reduce@48x1x1",
                     "switch_select", "shufflevector_shapes", "air_math_family",
                     "threadgroup_buffer", "parser_shapes",
                     "ptr_phi_store@cond=1", "ptr_phi_store@cond=0"):
            self.assertIn(want, names, want)
        for fixture in re.findall(r'\{\s*CASE_[A-Z0-9_]+,\s*"[^"]+",\s*"([^"]+)"', self.src):
            self.assertTrue((FIXTURES / fixture).is_file(), fixture)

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
        # Every live submission is followed by a drift check before readback.
        self.assertLess(live.index("nvmtl_phxn_c_wait_seq"), live.index("snapshot_drifted"))
        self.assertLess(live.index("snapshot_drifted"), live.index("compare_output"))

    def test_build_script_links_the_expected_frameworks(self):
        build = read(PROBE_BUILD)
        self.assertIn("-framework IOKit", build)
        self.assertIn("-framework CoreFoundation", build)
        self.assertIn("air_nir_frontend.c", build)
        self.assertIn("air_nir_compiler.c", build)
        self.assertIn("nvmtl_pm4_compute.c", build)
        self.assertIn("nvmtl_pm4_phxn_c.c", build)
        self.assertIn("libaco.a", build)


class MakefileTests(unittest.TestCase):
    def setUp(self):
        self.mk = read(MAKEFILE)

    def test_targets_exist_and_check_is_in_make_test(self):
        self.assertIn("check-stage3-air-nir-phase4a:", self.mk)
        self.assertIn("stage3-air-nir-phase4a-dry-run:", self.mk)
        test_body = self.mk[self.mk.index("\ntest:"):]
        self.assertIn("tests/test_stage3_phase4a.py", test_body)

    def test_dry_run_target_is_a_single_if_else_and_skips_without_mesa(self):
        start = self.mk.index("\nstage3-air-nir-phase4a-dry-run:")
        block = self.mk[start:]
        block = block[:block.index("\n\n.PHONY")]
        self.assertIn("if [", block)
        self.assertIn("else", block)
        self.assertIn("fi", block)
        self.assertIn("skipping", block)
        self.assertIn("--dry-run", block)

    def test_makefile_never_runs_live(self):
        # Comments may name the opt-in flag, and offline refusal-gate checks may invoke a probe with
        # bare `--live` (WITHOUT the explicit acknowledgement flag) solely to assert exit code 3 (refused).
        # No Makefile recipe line may ever invoke air_nir_live_probe with `--live` or pass the live
        # acknowledgement flag (`--i-understand-live-gpu`) to any probe.
        recipes = [l for l in self.mk.splitlines() if not l.lstrip().startswith("#")]
        for line in recipes:
            self.assertNotIn("--i-understand-live-gpu", line,
                             f"Makefile recipe must never pass live acknowledgement flag: {line!r}")
            if "air_nir_live_probe" in line or "STAGE3_P4_PROBE" in line:
                self.assertNotIn("--live", line,
                                 f"Makefile recipe must never run air_nir_live_probe --live: {line!r}")
            if "--live" in line:
                # Any other --live reference in a recipe must be either an echo message or a refusal-gate check.
                is_echo = line.lstrip().startswith(("@echo", "echo"))
                is_refusal_check = "rc=$$?" in line or "expected 3" in line
                self.assertTrue(is_echo or is_refusal_check,
                                f"unexpected --live invocation in Makefile recipe: {line!r}")

    def test_probe_binary_is_gitignored(self):
        gitignore = read(ROOT / ".gitignore")
        self.assertIn("build/tools/air_nir_live_probe", gitignore)


class PrivacyTests(unittest.TestCase):
    APPLE_MARKERS = [
        "_ZN5metal",
        "MPSNDArrayKernelParameters",
        "Espresso::",
        "external_scene_constants_encoder",
        "copy_params_packed_and_aligned",
    ]

    def _paths(self):
        paths = [PROBE_C, PROBE_BUILD, PM4_H, PM4_C, BACKEND_TEST]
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

    def test_no_aircache_path_in_the_source(self):
        for path in (PROBE_C, PROBE_BUILD, PM4_H, PM4_C, BACKEND_TEST):
            self.assertNotIn("/Library/Caches/nvmtl/aircache", read(path), path.name)


@unittest.skipUnless(MESA_DIR and MESA_BUILD, "MESA_DIR/MESA_BUILD not set: Mesa is outside the repository")
class DryRunTests(unittest.TestCase):
    """Build the probe and run --dry-run. Still host-only: no device is opened by any of this."""

    @classmethod
    def setUpClass(cls):
        cls.bin = ROOT / "build/tools/air_nir_live_probe"
        env = dict(os.environ, MESA_DIR=MESA_DIR, MESA_BUILD=MESA_BUILD)
        subprocess.run(["sh", str(PROBE_BUILD), str(cls.bin)], check=True, env=env, cwd=str(ROOT))

    def test_dry_run_passes_all_ten_cases(self):
        r = subprocess.run([str(self.bin), "--dry-run"], capture_output=True, text=True, cwd=str(ROOT))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(r.stdout.count("DRY "), 12, r.stdout)
        self.assertEqual(r.stdout.count("PASS"), 13, r.stdout)   # 12 cases + RESULT
        self.assertIn("no device opened", r.stdout)
        self.assertIn("ptr_phi_store@cond=1", r.stdout)
        self.assertIn("ptr_phi_store@cond=0", r.stdout)
        self.assertIn("simdgroup_reduce@48x1x1", r.stdout)
        self.assertIn("scratch base+TMPRING_SIZE", r.stdout)

    def test_probe_links_iokit_only_in_the_probe(self):
        r = subprocess.run(["otool", "-L", str(self.bin)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("IOKit.framework", r.stdout)
        self.assertIn("CoreFoundation.framework", r.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
