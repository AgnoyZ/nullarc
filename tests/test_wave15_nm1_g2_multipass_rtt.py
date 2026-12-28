#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Wave 15 W15-NM1 (Item 262) offline contract tests.

Verifies the static/wiring contracts for same-CommandBuffer multi-pass G2 RTT closure:
  1. Multi-pass bridge gate default-ON under NVMTL_RENDER_G2=1 with kill switch
     NVMTL_RENDER_MULTIPASS=0 (and default-OFF when NVMTL_RENDER_G2 is unset/0).
  2. Capture wiring: 2nd/3rd render encoders are native multi-pass siblings (no prior-encoder
     ineligibility latch while armed), ownership transfer with no duplicate pass, encoder-count
     guard (interleaved blit/compute/parallel encoder => whole-CB RADV), no false G2 refusal
     accounting for multi-pass CBs.
  3. G2 multi-pass validator parity (nvmtl_g2_validate_multipass_ib): per-pass split at
     PKT3_CONTEXT_CONTROL, 1x-only NUM_FRAGMENTS invariant, inter-pass full-inv ACQUIRE_MEM +
     DB cold reset, exactly one 64-bit EOP fence at CB tail, PWS split.
  4. Multi-pass G2 telemetry accounting (g2_native_draws) and per-pass intermediate RTT VMID-B
     parity (CB_COLOR0_BASE == T# base).
  5. Multi-pass NVMTL_RENDER_SHADOW_DIFF=1 exact semantics (fail closed whole CB with
     multipass_unsupported skip; exact-span last-pass-only override accessors).
  6. Probe scenes (multipass_three_pass_chain, failclosed_multipass_msaa4x_pass2), existing
     C/Python tests, Makefile/CI registration, docs, privacy, and kKextBuild == 36.
"""

from __future__ import annotations

from pathlib import Path
import re
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


MP_H = "src/nmplugin/nvmtl_native_render_multipass.h"
MP_C = "src/nmplugin/nvmtl_native_render_multipass.c"
G2_H = "src/nmplugin/nvmtl_native_render_g2.h"
G2_C = "src/nmplugin/nvmtl_native_render_g2.c"
OBJ = "src/nmplugin/NVMTLObjects.m"
VK_C = "src/nmplugin/nvmtl_vk.c"
SD_H = "src/nmplugin/nvmtl_native_render_shadow_diff.h"
SD_C = "src/nmplugin/nvmtl_native_render_shadow_diff.c"
PROBE = "tools/metal_native_render_g2_probe.m"
MP_TEST = "tests/test_native_render_multipass.c"
RT_TEST = "tests/test_native_render_g2_runtime.c"
DOC = "docs/wave15-nm1-g2-multipass-rtt.md"


class Wave15Nm1G2MultipassTests(unittest.TestCase):
    def check_tokens(self, text: str, tokens, label: str) -> None:
        missing = [t for t in tokens if t not in text]
        self.assertEqual(missing, [], f"{label}: missing tokens {missing}")

    def test_gate_default_on_and_kill_switch(self) -> None:
        h = read(MP_H)
        self.check_tokens(h, (
            "nvmtl_mp_bridge_parse_env_ex",
            "NVMTL_RENDER_MULTIPASS == \"0\"",
            "DEFAULT-ON",
            "NVMTL_RENDER_G2 is unset/0",
            "NVMTL_MP_ENV_RENDER_MULTIPASS",
            "g2_draws",
            "g2_indexed_draws",
            "g2_depth_stencil_draws",
            "g2_mrt_draws",
            "g2_textured_draws",
        ), 'h')

        c = read(MP_C)
        self.check_tokens(c, (
            "int nvmtl_mp_bridge_parse_env_ex",
            "if (enable_env[0] == '0' && enable_env[1] == '\\0') return 0;",
            "if (enable_env[0] == '1' && enable_env[1] == '\\0') return 1;",
            "return g2_optin_active ? 1 : 0;",
            "nvmtl_mp_bridge_parse_env_ex(getenv(NVMTL_MP_ENV_RENDER_MULTIPASS)",
            "nvmtl_mp_bridge_parse_env_ex(enable_env, nvmtl_g2_runtime_enabled())",
            "nvmtl_g2_validate_multipass_ib(unified_buf",
            "nvmtl_g2_runtime_note_attempt_hit(g2_draws",
            "nvmtl_g2_runtime_note_closure_hit(g2_textured_draws",
            "res_out->g2_draws = g2_draws;",
        ), 'c')


    def test_capture_and_commit_wiring(self) -> None:
        obj = read(OBJ)
        self.check_tokens(obj, (
            "const BOOL mp_on = (nvmtl_mp_bridge_enabled() != 0);",
            "const BOOL prior_radv_enc = (_nEnc > 1) && !mp_on;",
            "nvmtl_g2_runtime_capture_pass(e, d, prior_radv_enc);",
            "nvmtl_g1_runtime_capture_pass(e, d, prior_radv_enc);",
            "if (prior_radv_enc && e->_g2Cap)",
            "if (nvmtl_mp_cb_capture_add_g2_pass(_cb->_nativeRenderMP, _cb->_nativeRenderG2, 1) != 0)",
            "_cb->_nativeRenderG2 = NULL;",
            "if (nvmtl_mp_cb_capture_add_g1_pass(_cb->_nativeRenderMP, _cb->_nativeRender, 1) != 0)",
            "_cb->_nativeRender = NULL;",
            "if (nvmtl_mp_bridge_enabled() == 0)",
            "nvmtl_mp_cb_capture_note_ineligible(_cb->_nativeRenderMP,",
            "const uint32_t mp_pass_count = mpcap ? nvmtl_mp_cb_capture_pass_count(mpcap) : 0u;",
            "(uint32_t)_nEnc == mp_pass_count",
            "BOOL mp_attempted = NO;",
            "mp_attempted = YES;",
            "if (!submitted_native && g2_on && g2_used && !mp_candidate)",
            "if (mp_attempted && !mp_submitted && !submitted_native)",
        ), 'obj')

        # The prior capture must no longer be marked ineligible on adoption into the MP capture.
        self.assertNotIn("nvmtl_g2_runtime_capture_note_ineligible(_cb->_nativeRenderG2, NVMTL_G2_FB_UNSUPPORTED_STATE);",
                         obj)
        self.assertNotIn("nvmtl_g1_runtime_capture_note_ineligible(_cb->_nativeRender, NVMTL_G1_FB_UNSUPPORTED_LAYOUT);",
                         obj)

    def test_g2_multipass_validator(self) -> None:
        h = read(G2_H)
        self.check_tokens(h, (
            "NVMTL_G2_MAX_MULTIPASS_PASSES",
            "nvmtl_g2_multipass_validate_info",
            "nvmtl_g2_validate_multipass_ib",
            "interpass_barrier_count",
            "pws_release_count",
            "pws_acquire_count",
            "vrs_reset_count",
            "db_reset_count",
        ), 'h')

        c = read(G2_C)
        self.check_tokens(c, (
            "nvmtl_g2_validate_multipass_ib(const uint32_t *ib, size_t ndw,",
            "first multi-pass pass must begin with PKT3_CONTEXT_CONTROL at offset 0",
            "1x-only invariant: CB_COLORi_ATTRIB.NUM_FRAGMENTS != 0",
            "1x-only invariant: PA_SC_AA_CONFIG 4x MSAA in multi-pass IB",
            "missing inter-pass PWS ACQUIRE_MEM TCP/GL1/GL2 invalidation",
            "missing inter-pass DB_DEPTH_CONTROL=0 cold-state reset",
            "PWS RELEASE_MEM must keep w2..w7 == 0 (never merged with fence)",
            "multi-pass EOP fence RELEASE_MEM must trail the final draw",
            "more than one 64-bit EOP fence RELEASE_MEM in multi-pass IB",
            "draw emitted after the final 64-bit EOP fence RELEASE_MEM",
            "nvmtl_g2_validate_ib_ex(ib + start, end - start, 0, 1, &sub)",
        ), 'c')


    def test_shadow_diff_multipass_semantics(self) -> None:
        h = read(SD_H)
        self.assertIn("NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED", h)
        self.assertIn("NVMTL_G1_DIFF_SKIP_REASON_COUNT       = 10,", h)
        c = read(SD_C)
        self.assertIn('case NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED: return "multipass_unsupported";', c)
        vk = read(VK_C) + read("src/nmplugin/nvmtl_native_vk_runtime.c")
        self.check_tokens(vk, (
            "exact shadow-diff semantics for same-CB multi-pass captures",
            "if (nvmtl_mp_cb_capture_pass_count(cb) != 1u) {",
            # Wave 18C (Item 273): skip record goes through the mp-refuse reason helper.
            "nvmtl_vk_mp_shadow_diff_skip(NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED);",
            "nvmtl_mp_note_skip_reason(nvmtl_g1_shadow_diff_skip_reason_str((uint32_t)reason));",
            "therefore fails the whole CB closed to RADV",
        ), 'vk')


    def test_probe_scenes(self) -> None:
        p = read(PROBE)
        self.check_tokens(p, (
            'kSceneMultipassThreePass = "multipass_three_pass_chain"',
            'kSceneFailClosedMultipassMsaa = "failclosed_multipass_msaa4x_pass2"',
            "PROBE_SCENE_MULTIPASS_THREE_PASS = 20",
            "PROBE_SCENE_FAILCLOSED_MULTIPASS_MSAA = 21",
            "run_scene_multipass_three_pass_chain",
            "run_scene_failclosed_multipass_msaa4x",
            "pass1=depth_D32F+color_RGBA8 pass2=postprocess_RGBA16Float pass3=final_RGBA8",
            "interpass_barriers=2 rtt_edges=2",
            "whole_cb_fallback=1",
            "multipass=NVMTL_RENDER_G2_default_on multipass_kill_switch=NVMTL_RENDER_MULTIPASS=0",
            "pso_textured_f16",
            "MTLPixelFormatRGBA16Float, MTLPixelFormatInvalid,",
            "PROBE_SCENE_META_COUNT == 22u && sum_checks == 23u && sum_gpu == 25u",
            "kind <= PROBE_SCENE_FAILCLOSED_MULTIPASS_MSAA",
        ), 'p')

        self.assertNotIn("multipass=NVMTL_RENDER_MULTIPASS=1", p)

    def test_c_and_real_dylib_tests(self) -> None:
        mp = read(MP_TEST)
        self.check_tokens(mp, (
            "test_wave15_g2_three_pass_rtt_chain",
            "test_wave15_multipass_failclose_pass2_msaa",
            "test_wave15_shadow_diff_multipass_span_safety",
            "nvmtl_mp_bridge_parse_env_ex",
            "bridge kill switch 0 fails closed",
            "W15 bridge default-ON under NVMTL_RENDER_G2=1",
            "W15 3-pass G2 telemetry: 3 draws (1 indexed, 1 depth, 0 mrt, 2 textured)",
            "W15 g2_native_draws accounts multi-pass draws accurately",
            "W15 Pass 2 T# binds Pass 1 BGRA8 RT exact VMID-B VA + pitch 64px",
            "W15 Pass 3 T# binds Pass 2 RGBA16F RT exact VMID-B VA + format 57 + pitch 64px",
            "W15 G2 multi-pass validator accepts 3-pass IB",
            "W15 G2 multi-pass validator rejects 4x MSAA NUM_FRAGMENTS on any pass",
            "W15 pass2 4x MSAA fails whole CB closed with 0 submissions",
            "W15 bridge releases retained resources on whole-CB MSAA fallback (zero BO leak)",
            "W15 override redirects ONLY final pass color0; intermediate RTT VA preserved",
            "W15 override leaves Pass 2 sampled producer T# VMID-B VA unchanged (no feedback corruption)",
        ), 'mp')

        rt = read(RT_TEST)
        self.check_tokens(rt, (
            "test_wave15_multipass_real_dylib_bridge",
            "W15_MULTIPASS_REAL_DYLIB checks=",
            "W15 real dylib compiles real VS/PS -> 2 G2 pass IBs",
            "W15 real dylib: Pass 2 T# binds Pass 1 RT0 exact VMID-B VA (BGRA8 64x64 pitch 64px)",
            "W15 real dylib combined multi-pass G2 IB validates",
            "nvmtl_g2_emit_interpass_barrier(&mib, 0, 64u, 64u)",
            "nvmtl_g2_validate_multipass_ib(comb, total, 2u, 0, &mvi)",
            "test_wave15_multipass_real_dylib_bridge();",
        ), 'rt')


    def test_docs_makefile_ci_and_invariants(self) -> None:
        doc = read(DOC)
        self.check_tokens(doc, (
            "Item 262",
            "NVMTL_RENDER_G2=1",
            "NVMTL_RENDER_MULTIPASS=0",
            "multipass_two_pass",
            "multipass_rtt_same_cb",
            "multipass_three_pass_chain",
            "failclosed_multipass_msaa4x_pass2",
            "nvmtl_g2_validate_multipass_ib",
            "nvmtl_g2_emit_interpass_barrier",
            "nvmtl_mp_emit_interpass_barrier",
            "PWS",
            "RELEASE_MEM",
            "ACQUIRE_MEM",
            "multipass_unsupported",
            "1x-only",
            "0x800",
            "0x400",
            "0x2",
            "g2_native_draws",
            "libnullarc_air_nir.dylib",
            "kKextBuild",
            "36",
            "fail-closed",
        ), 'doc')

        mk = read("Makefile")
        self.assertIn("test-wave15-nm1", mk)
        self.assertIn("test_wave15_nm1_g2_multipass_rtt.py", mk)
        self.assertIn("NVMTL_G2_TEST_DYLIB", mk)
        ci = read("tools/nullarc_offline_ci.py")
        self.assertIn("wave15-nm1-g2-multipass-rtt", ci)
        self.assertIn("test-wave15-nm1", ci)
        tables = read("src/phxbringup/v2/PhxV2Tables.h")
        m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), "36")

    def test_privacy_no_user_paths(self) -> None:
        user_prefix = "/" + "Users/"
        home_prefix = "/" + "home/"
        for rel in (MP_H, MP_C, G2_H, G2_C, OBJ, VK_C, SD_H, SD_C, PROBE, MP_TEST, RT_TEST, DOC,
                    "tests/test_wave15_nm1_g2_multipass_rtt.py",
                    "tests/test_metal_native_render_g2_probe.py"):
            raw = read(rel)
            self.assertNotIn(user_prefix, raw, rel)
            self.assertNotIn(home_prefix, raw, rel)


if __name__ == "__main__":
    sys.exit(0 if unittest.main(exit=False).result.wasSuccessful() else 1)
