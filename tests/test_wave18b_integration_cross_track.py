#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Wave 18B integration (Item 272) offline cross-track contract tests.

Verifies that the three Wave 18B tracks (Track A multipass clear / per-draw Set-0 table /
MP fail mask, Track B SceneKit breadth / per-draw texture tables / diagnostics, Track C FC
hardening / G1-G2 gate parity) are genuinely wired together and that the cross-track seams
are live (not dead #ifdefs):

  1. Shared contract markers NVMTL_G2_DRAW_HAS_PS_DESC_TABLE and NVMTL_MP_HAS_LAST_FAIL_MASK
     are defined in the headers that the runtime / NVMTLObjects.m include *before* the #ifdef
     sites that consume them.
  2. Runtime expected-value invariant walker matches the emitter's effective per-draw Set-0
     table VA (d->ps_desc_table_va override) instead of always expecting pass->set0_table_va.
  3. G2 IB validator keeps zero fail-closed on the trailing PS user-data pair while 64B table
     alignment stays fail-closed in the metadata-aware classifier + emitter (a non-textured
     PS's trailing pair is a 4B-aligned buffer BDA).
  4. Commit-site multipass refusal attribution maps every MP mask bit to a frozen G2 bucket
     (exactly 13 buckets, no 14th key) and emits nvmtl-g2: mp-refuse with pass attribution.
  5. G1/G2 FC gate parity (Track C), FC + GFX_TEX_EXT exact-"1" default-OFF, 4x MSAA
     fail-closed, Wave32 interlock, kKextBuild == 36, and air_nir_frontend.c untouched
     (single-component userland NVMTLDriver.bundle release).
  6. Makefile + tools/nullarc_offline_ci.py wiring for the Wave 18B suites, and the
     check-wave18a prerequisite fix for build/tests/test_wave16_nm2_g2_core.

Strictly offline: no live GPU probes, no Metal device creation, no sudo, no system changes.
"""
from __future__ import annotations

from pathlib import Path
import hashlib
import os
import re
import stat
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


G2_H = "src/nmplugin/nvmtl_native_render_g2.h"
G2_C = "src/nmplugin/nvmtl_native_render_g2.c"
RT_H = "src/nmplugin/nvmtl_native_render_g2_runtime.h"
RT_C = "src/nmplugin/nvmtl_native_render_g2_runtime.c"
MP_H = "src/nmplugin/nvmtl_native_render_multipass.h"
MP_C = "src/nmplugin/nvmtl_native_render_multipass.c"
G1_RT_C = "src/nmplugin/nvmtl_native_render_g1_runtime.c"
LOADER_C = "src/nmplugin/nvmtl_air_nir_loader.c"
LOADER_H = "src/nmplugin/nvmtl_air_nir_loader.h"
OBJS_M = "src/nmplugin/NVMTLObjects.m"
FRONTEND_C = "tools/stage3_air_nir_poc/air_nir_frontend.c"
MAKEFILE = "Makefile"
CI = "tools/nullarc_offline_ci.py"
HARNESS_C = "tests/test_wave18b_integration_cross_track.c"
FRONTEND_PREIMAGE_SHA256 = "ddaf6d7846fa36529c0d98f3e3d7d7886f277a9cef40d31182fdc26e4078c996"
FRONTEND_FIX_SHA256 = "657c717ebb6dea880877b96bd580fa9cfc1b25689ca4aab7fafb717d3ce01791"
FRONTEND_MODE = 0o644
# Reviewed exact (origin/main preimage, branch postimage) SHA-256 transitions.
# Every historical pair is retained; Track G20-D1 adds the typed bare-literal
# (i8 switch constant) frontend fix on top of the Track G20 frontend postimage.
FRONTEND_ALLOWED_TRANSITIONS = (
    ("fcb3def935a81c793291e4d0cd8c31aeb0476a0adfb9dc629c24e826f5c94363",
     "0e14f66f7b851c888fe360825633ced8cf4a8569483465cceda656b729f16961"),
    ("68b7891cd83ff60cf1f0730360340a8219ebc7fa352de9b4fce09bbaf2679a71",
     "ddaf6d7846fa36529c0d98f3e3d7d7886f277a9cef40d31182fdc26e4078c996"),
    ("68b7891cd83ff60cf1f0730360340a8219ebc7fa352de9b4fce09bbaf2679a71",
     FRONTEND_FIX_SHA256),
    (FRONTEND_PREIMAGE_SHA256, FRONTEND_FIX_SHA256),
)


def _assert_bundle_only(case: unittest.TestCase, protected_paths) -> None:
    """No protected diff passes; only the verified frontend preimage->fix delta is allowed."""
    try:
        git_dir = (ROOT / ".git").exists()
    except OSError:
        git_dir = False
    if not git_dir:
        case.skipTest("not a git checkout; diff-vs-origin/main invariant skipped")
    try:
        subprocess.run(["git", "-C", str(ROOT), "rev-parse", "--verify", "origin/main"],
                       check=True, capture_output=True)
    except (subprocess.CalledProcessError, OSError):
        case.skipTest("origin/main ref unavailable; diff-vs-origin/main invariant skipped")

    def run_git(*args):
        return subprocess.run(
            ["git", "-C", str(ROOT), "-c", "core.fileMode=true", *args],
            capture_output=True, text=True, check=True).stdout

    def status(entries):
        return [tuple(line.split("\t", 1)) for line in entries.splitlines() if line.strip()]

    worktree = status(run_git("diff", "--no-renames", "--name-status", "origin/main", "--", *protected_paths))
    staged = status(run_git("diff", "--cached", "--no-renames", "--name-status", "origin/main", "--", *protected_paths))
    unstaged = status(run_git("diff", "--no-renames", "--name-status", "--", *protected_paths))
    untracked = [ln for ln in run_git(
        "ls-files", "--others", "--exclude-standard", "--", *protected_paths).splitlines() if ln.strip()]

    frontend = ROOT / FRONTEND_C
    try:
        st = os.lstat(frontend)
    except OSError:
        st = None
    regular_mode_ok = (st is not None and stat.S_ISREG(st.st_mode)
                       and stat.S_IMODE(st.st_mode) == FRONTEND_MODE)

    if not worktree and not staged and not unstaged and not untracked:
        case.assertTrue(regular_mode_ok,
                        "bundle-only invariant violated: frontend missing, symlink or mode changed")
        return

    allowed = [("M", FRONTEND_C)]
    case.assertEqual(untracked, [],
                     f"bundle-only invariant violated: untracked protected files {untracked}")
    case.assertEqual(worktree, allowed,
                     f"bundle-only invariant violated: {worktree} changed vs origin/main")
    for label, entries in (("staged", staged), ("unstaged", unstaged)):
        case.assertIn(entries, ([], allowed),
                      f"bundle-only invariant violated: {label} changes {entries} vs origin/main")
    case.assertTrue(staged or unstaged,
                    "bundle-only invariant violated: no staged/unstaged frontend delta")
    case.assertTrue(regular_mode_ok,
                    "bundle-only invariant violated: frontend missing, symlink or mode changed")

    tree = [ln for ln in run_git("ls-tree", "origin/main", "--", FRONTEND_C).splitlines() if ln.strip()]
    case.assertEqual(len(tree), 1, "bundle-only invariant violated: origin/main frontend entry missing")
    meta, _, path = tree[0].partition("\t")
    mode, kind, oid = meta.split()
    case.assertEqual((mode, kind, path), ("100644", "blob", FRONTEND_C),
                     "bundle-only invariant violated: origin/main frontend type/mode mismatch")
    preimage = subprocess.run(["git", "-C", str(ROOT), "cat-file", "blob", oid],
                              capture_output=True, check=True).stdout
    preimage_sha = hashlib.sha256(preimage).hexdigest()
    transitions = [pair for pair in FRONTEND_ALLOWED_TRANSITIONS if pair[0] == preimage_sha]
    case.assertTrue(transitions,
                    "bundle-only invariant violated: wrong frontend preimage on origin/main")
    allowed_fix_shas = {fix for _, fix in transitions}

    index = [ln for ln in run_git("ls-files", "-s", "--", FRONTEND_C).splitlines() if ln.strip()]
    case.assertEqual(len(index), 1, "bundle-only invariant violated: index frontend entry missing")
    imeta, _, ipath = index[0].partition("\t")
    imode, ioid, istage = imeta.split()
    case.assertEqual((imode, istage, ipath), ("100644", "0", FRONTEND_C),
                     "bundle-only invariant violated: index frontend type/mode mismatch")
    indexed = subprocess.run(["git", "-C", str(ROOT), "cat-file", "blob", ioid],
                             capture_output=True, check=True).stdout
    expected_index = allowed_fix_shas if staged else {preimage_sha}
    case.assertIn(hashlib.sha256(indexed).hexdigest(), expected_index,
                  "bundle-only invariant violated: staged frontend content mismatch")
    try:
        actual = hashlib.sha256(frontend.read_bytes()).hexdigest()
    except OSError as exc:
        case.fail(f"bundle-only invariant violated: frontend unreadable: {exc}")
    case.assertIn(actual, allowed_fix_shas,
                  "bundle-only invariant violated: frontend fix content mismatch")


class Wave18bIntegrationCrossTrackTests(unittest.TestCase):
    def test_shared_seam_macros_are_live(self) -> None:
        g2h = read(G2_H)
        mph = read(MP_H)
        rth = read(RT_H)
        rtc = read(RT_C)
        objs = read(OBJS_M)
        self.assertIn("#define NVMTL_G2_DRAW_HAS_PS_DESC_TABLE 1", g2h)
        self.assertIn("#define NVMTL_MP_HAS_LAST_FAIL_MASK 1", mph)
        self.assertIn("uint64_t nvmtl_mp_last_fail_mask(void);", mph)
        self.assertIn("#define NVMTL_MP_HAS_NOTE_SKIP_REASON 1", mph)
        self.assertIn("void nvmtl_mp_note_skip_reason(const char *reason);", mph)
        # g2_runtime.h must include g2.h so the runtime's #ifdef evaluates TRUE.
        self.assertIn('#include "nvmtl_native_render_g2.h"', rth)
        self.assertLess(rth.index('#include "nvmtl_native_render_g2.h"'),
                        len(rth))
        self.assertIn('#include "nvmtl_native_render_g2_runtime.h"', rtc)
        self.assertIn("#ifdef NVMTL_G2_DRAW_HAS_PS_DESC_TABLE", rtc)
        self.assertLess(rtc.index('#include "nvmtl_native_render_g2_runtime.h"'),
                        rtc.index("#ifdef NVMTL_G2_DRAW_HAS_PS_DESC_TABLE"))
        self.assertIn("d->ps_desc_table_va = draw_set0_va ? draw_set0_va[i] : 0ull;", rtc)
        # NVMTLObjects.m includes multipass.h before the commit-site #ifdef uses.
        self.assertIn('#include "nvmtl_native_render_multipass.h"', objs)
        first_ifdef = objs.index("#ifdef NVMTL_MP_HAS_LAST_FAIL_MASK")
        self.assertLess(objs.index('#include "nvmtl_native_render_multipass.h"'), first_ifdef)
        self.assertIn("const uint64_t mp_fm = nvmtl_mp_last_fail_mask();", objs)
        self.assertIn("nvmtl_g2_runtime_log_line(mp_line);", objs)
        self.assertIn('"nvmtl-g2: mp-refuse mp_mask=0x%llx g2_mask=0x%llx reason=%s"', objs)

    def test_runtime_expected_table_matches_per_draw_override(self) -> None:
        rtc = read(RT_C)
        self.assertIn("g2_rt_build_draw_exp", rtc)
        self.assertIn("uint64_t ps_tbl_va = pass->set0_table_va;", rtc)
        self.assertIn("if (d->ps_desc_table_va != 0ull) ps_tbl_va = d->ps_desc_table_va;", rtc)
        self.assertIn("de->ps_ud[off] = (uint32_t)(ps_tbl_va & 0xFFFFFFFFull);", rtc)
        self.assertIn("de->ps_ud[off + 1u] = (uint32_t)(ps_tbl_va >> 32);", rtc)
        # The runtime wires per-draw table VAs under the shared Track A contract.
        self.assertIn("NVMTL_G2_DRAW_HAS_PS_DESC_TABLE", rtc)
        # 7-draw per-draw table plan is populated for callers/tests.
        self.assertIn("res_out->draw_ps_desc_table_count = n_built;", rtc)
        self.assertIn("res_out->draw_ps_desc_table_va[i] = draw_set0_va[i];", rtc)

    def test_validator_zero_only_and_metadata_alignment(self) -> None:
        g2c = read(G2_C)
        self.assertIn("PS Set-0 descriptor table VA is zero", g2c)
        self.assertNotIn("PS Set-0 descriptor table VA not 64-byte aligned", g2c)
        self.assertIn("nvmtl_g2_classify_pass() and nvmtl_g2_emit_pass_ex()", g2c)
        # Classifier + emitter still enforce 64B alignment on per-draw table VAs.
        self.assertIn("!g2_is_valid_va(want_ps_desc_table_va, 64u)", g2c)
        self.assertIn("const uint64_t ps_tbl_va = (d->ps_desc_table_va != 0ull)", g2c)
        self.assertIn("NVMTL_G2_REJECT_TEXTURE_DESC", g2c)
        # The emitter writes the per-draw pair at PS_0 + 2*ps_nb after PS program setup.
        self.assertIn("g2_emit_sh_reg_seq(ib, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + off * 4u,", g2c)
        emit_body = g2c[g2c.index("static nvmtl_g2_status_t g2_emit_draw("):]
        self.assertLess(emit_body.index("ps_prog_changed"), emit_body.index("if (ps_desc_table_dirty)"))

    def test_commit_site_attribution_and_frozen_buckets(self) -> None:
        objs = read(OBJS_M)
        rth = read(RT_H)
        rtc = read(RT_C)
        self.assertIn("NVMTL_G2_FB_REASON_COUNT = 13", rth)
        hist = re.search(r"kHistKeys\[NVMTL_G2_FB_REASON_COUNT\] = \{(.*?)\};", rtc, re.S)
        self.assertIsNotNone(hist)
        self.assertEqual(len(re.findall(r'"g2_fallback_[a-z0-9_]+"', hist.group(1))), 13)
        mapping = [
            ("NVMTL_MP_FB_GATE_OFF", "NVMTL_G2_FB_GATE_OFF"),
            ("NVMTL_MP_FB_EMPTY_OR_OVERFLOW", "NVMTL_G2_FB_NULL_OR_MALFORMED"),
            ("NVMTL_MP_FB_FEEDBACK_LOOP", "NVMTL_G2_FB_UNSUPPORTED_STATE"),
            ("NVMTL_MP_FB_PASS_INELIGIBLE", "NVMTL_G2_FB_UNSUPPORTED_STATE"),
            ("NVMTL_MP_FB_INVARIANT_REJECT", "NVMTL_G2_FB_INVARIANT_REJECT"),
            ("NVMTL_MP_FB_MIXED_UNSUPPORTED", "NVMTL_G2_FB_UNSUPPORTED_STATE"),
            ("NVMTL_MP_FB_IO_OR_SUBMIT", "NVMTL_G2_FB_IO_OR_SUBMIT"),
            ("NVMTL_MP_FB_NULL_OR_MALFORMED", "NVMTL_G2_FB_NULL_OR_MALFORMED"),
            ("NVMTL_MP_FB_COMMIT_BRIDGE_OFF", "NVMTL_G2_FB_UNSUPPORTED_STATE"),
        ]
        for mp_bit, g2_bit in mapping:
            self.assertIn(
                f"if ((mp_mask & {mp_bit}) != 0ull) g2 |= {g2_bit};",
                objs,
                f"missing mapping {mp_bit} -> {g2_bit}",
            )
        # No 14th G2 bucket introduced anywhere.
        self.assertNotIn("NVMTL_G2_FB_REASON_COUNT = 14", rth)
        self.assertNotIn('"g2_fallback_', objs)
        # mp_fail stores the exact TLS mask + logs with pass index under exact-"1".
        mpc = read(MP_C)
        self.assertIn("mp_tls_fail_mask = mask;", mpc)
        self.assertIn("mp_tls_pass_index = i;", mpc)
        self.assertIn('strcmp(v, "1") == 0', mpc)
        self.assertIn('fprintf(stderr, "nvmtl-g2: mp-refuse mp_mask=0x%llx pass=%u reason=%s\\n",', mpc)

    def test_wave18c_cross_track_seams(self) -> None:
        mph = read(MP_H)
        mpc = read(MP_C)
        sdh = "src/nmplugin/nvmtl_native_render_shadow_diff.h"
        sdc = "src/nmplugin/nvmtl_native_render_shadow_diff.c"
        vkc = "src/nmplugin/nvmtl_vk.c"
        # Multipass SPI_BARYC_CNTL 1x whitelist + optional NM1 header via __has_include fallback.
        self.assertIn('#if __has_include("nvmtl_gfx11_spi_baryc.h")', mpc)
        self.assertIn("nvmtl_gfx11_spi_baryc_valid_1x_raw", mpc)
        self.assertIn("SPI_BARYC_CNTL=0x%08x not in {0x00000000, 0x00020000} (GFX11 1x invariant)", mpc)
        # Non-encode skip reason: header marker + implementation leaves mask/histograms untouched.
        self.assertIn("#define NVMTL_MP_HAS_NOTE_SKIP_REASON 1", mph)
        note = mpc[mpc.index("void nvmtl_mp_note_skip_reason(const char *reason)"):]
        note = note[:note.index("\n}\n") + 3]
        self.assertIn("mp_tls_err =", note)
        self.assertIn("mp_tls_fail_mask = 0ull;", note)
        self.assertNotIn("mp_record_fallback_bits", note)
        # Shadow-diff static skip-reason helper + multipass shadow_diff_start wiring on every skip path.
        self.assertIn("nvmtl_g1_shadow_diff_skip_reason_str", read(sdh))
        sdc_txt = read(sdc)
        self.assertIn("nvmtl_g1_shadow_diff_skip_reason_str", sdc_txt)
        self.assertIn("NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED", sdc_txt)
        vk = read(vkc) + read("src/nmplugin/nvmtl_native_vk_runtime.c")
        self.assertIn("nvmtl_vk_mp_shadow_diff_skip", vk)
        self.assertIn("nvmtl_mp_note_skip_reason(nvmtl_g1_shadow_diff_skip_reason_str(", vk)
        start = vk[vk.index("nvmtl_vk_shadow_diff_session *nvmtl_vk_native_render_multipass_shadow_diff_start("):]
        start = start[:start.index("\n}\n") + 3]
        for reason in (
            "NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED",
            "NVMTL_G1_DIFF_SKIP_NO_TARGET_GEOM",
            "NVMTL_G1_DIFF_SKIP_UNSUPPORTED_FMT",
            "NVMTL_G1_DIFF_SKIP_NATIVE_SUBMIT_FAIL",
        ):
            self.assertIn(reason, start, f"multipass shadow-diff start missing skip reason {reason}")

    def test_fc_gate_parity_and_frozen_invariants(self) -> None:
        g1 = read(G1_RT_C)
        loader = read(LOADER_C)
        self.assertIn("return nvmtl_air_nir_fc_selected(phase15_env, fc_env);", g1)
        self.assertIn("int nvmtl_air_nir_fc_selected(const char *phase15_env, const char *fc_env)", loader)
        # Wave 18C (Item 273): FC graduated default-ON with the exact FC=0 kill-switch.
        self.assertIn("if (fc_env[0] == '0' && fc_env[1] == '\\0')", loader)
        self.assertIn("if (fc_env[0] == '1' && fc_env[1] == '\\0')", loader)
        self.assertIn("if (granular_env[0] == '1' && granular_env[1] == '\\0')", loader)
        self.assertIn("if (granular_env[0] == '0' && granular_env[1] == '\\0')", loader)
        self.assertIn("return (phase15_env && phase15_env[0] == '1' && phase15_env[1] == '\\0') ? 1 : 0;",
                      loader)
        # Loader refuses unsupported FC types pre-dlopen (Track C hardening) while the
        # frontend C dylib source stays untouched (bundle-only release).
        self.assertIn("AIR function constant type '%.*s' is not supported at runtime (fail closed)", loader)
        frontend = read(FRONTEND_C)
        self.assertNotIn("AIR function constant type", frontend)
        self.assertNotIn("is not supported at runtime", frontend)

        tables = read("src/phxbringup/v2/PhxV2Tables.h")
        m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), "36", "kKextBuild must remain 36")

        rtc = read(RT_C)
        self.assertIn("opts.wave_size = 32u;", rtc)
        self.assertIn("NVMTL_G2_FB_UNSUPPORTED_RESOLVE : NVMTL_G2_FB_UNSUPPORTED_MSAA", rtc)
        self.assertIn("resolve action requires 4x MSAA source", rtc)
        self.assertIn("return nvmtl_air_nir_fc_selected(getenv(NVMTL_AIR_NIR_ENV_PHASE15), getenv(NVMTL_AIR_NIR_ENV_FC));",
                      loader)
        self.assertIn("gfx_tex_ext_env[0] == '1' && gfx_tex_ext_env[1] == '\\0'", loader)

    def test_air_nir_frontend_and_phxbringup_untouched(self) -> None:
        _assert_bundle_only(self, [FRONTEND_C, "src/phxbringup/"])

    def test_makefile_and_ci_wiring(self) -> None:
        mk = read(MAKEFILE)
        for target in ("test-wave18b-multipass", "test-wave18b-scenekit",
                       "test-wave18b-fc", "test-wave18b-integration",
                       "test-wave18b", "check-wave18b"):
            self.assertRegex(mk, rf"(?m)^{re.escape(target)}:", f"missing Makefile target {target}")
        # check-wave18a prerequisite gap fix: test_wave16_nm2_g2_core must be a prerequisite.
        m = re.search(r"(?m)^test-wave18a:(.*?)\n", mk)
        self.assertIsNotNone(m)
        self.assertIn("$(TEST_BIN_DIR)/test_wave16_nm2_g2_core", m.group(1),
                      "test-wave18a missing build/tests/test_wave16_nm2_g2_core prerequisite")
        ci = read(CI)
        for name in ("wave18b-nm1-multipass-clear", "wave18b-nm2-scenekit-contract",
                     "wave18b-nm3-fc-hardening", "wave18b-integration-cross-track"):
            self.assertIn(f'name="{name}"', ci, f"missing offline CI suite {name}")

    def test_cross_track_harness_tokens(self) -> None:
        h = read(HARNESS_C)
        for tok in (
            "NVMTL_G2_DRAW_HAS_PS_DESC_TABLE == 1",
            "NVMTL_MP_HAS_LAST_FAIL_MASK == 1",
            "NVMTL_MP_HAS_NOTE_SKIP_REASON == 1",
            "test_direct_g2_pipeline_switch_and_per_draw_tables",
            "test_runtime_and_multipass_end_to_end",
            "test_multipass_refusal_log_and_fail_mask",
            "test_wave18c_multipass_center_and_skip_reason",
            "test_fc_gate_parity",
            "ct_make_pass1",
            "ct_make_pass2",
            "ct_make_pass3",
            "CT_FBO_VA + 4ull",
            "rt_to_texture_transitions == 2u",
            "draw_ps_desc_table_count == 7u",
            "nvmtl-g2: mp-refuse mp_mask=0x8 pass=1 reason=G2 pass marked ineligible",
        ):
            self.assertIn(tok, h, f"cross-track harness missing token {tok}")


if __name__ == "__main__":
    unittest.main(verbosity=2)
