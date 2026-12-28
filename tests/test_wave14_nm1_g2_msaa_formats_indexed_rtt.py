#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Wave 14 W14-NM1 (Item 249) + Wave 14C fix #1 (Item 254) offline contract tests.

Verifies the static/wiring contracts for:
  1. G2 native 4x MSAA resolve fail-closed boundary (Wave 14C fix #1): GFX11 MSAA requires a
     tiled addrlib surface (SW_64KB_R_X/S_X/D_X + SQ_RSRC_IMG_2D_MSAA); the linear G2 path
     rejects all MSAA with NVMTL_G2_REJECT_MSAA_UNSUPPORTED / UNSUPPORTED_RESOLVE (mask 0x800)
     and falls back to RADV. The removed sample-plane resolve AIR shaders stay deleted.
  2. Shadow-diff[g2] color0 shadow span / size validation and MSAA refusal (shared GPUVM hang fix).
  3. Expanded color formats (BGRA8/RGBA8 sRGB, RGBA16Float, R8, RG8) and Depth16Unorm
     (Z_16, host 16-bit clear, planner, fail-closed boundaries).
  4. Indexed UInt16/UInt32 + baseVertex/baseInstance and instanceCount > 1 draw PM4.
  5. Same-command-buffer G2 RTT sampled-texture dependency/feedback tracking and the generic
     inter-pass barrier / 1x continuation emitter primitives.
  6. Probe extension, --scene/--skip-scene filtering, offline tests, CI/Makefile wiring,
     docs, privacy and kKextBuild=36.
"""

from __future__ import annotations

from pathlib import Path
import re
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


G2_C = "src/nmplugin/nvmtl_native_render_g2.c"
G2_H = "src/nmplugin/nvmtl_native_render_g2.h"
RT_C = "src/nmplugin/nvmtl_native_render_g2_runtime.c"
RT_H = "src/nmplugin/nvmtl_native_render_g2_runtime.h"
MP_C = "src/nmplugin/nvmtl_native_render_multipass.c"
PROBE = "tools/metal_native_render_g2_probe.m"
DOC = "docs/wave14-nm1-g2-msaa-formats-indexed-rtt.md"
DOC_FIX = "docs/wave14c-fix-g2-msaa4x-resolve-hang.md"
REMOVED = (
    "src/nmplugin/nvmtl_g2_resolve_air.h",
    "tests/fixtures/stage3_air_nir/g2_resolve_vs.ll",
    "tests/fixtures/stage3_air_nir/g2_resolve_ps.ll",
)


class Wave14Nm1G2Tests(unittest.TestCase):
    def test_formats_depth16_and_msaa_fail_closed(self) -> None:
        h = read(G2_H)
        for tok in (
            "NVMTL_G2_COLOR_FMT_BGRA8_SRGB",
            "NVMTL_G2_COLOR_FMT_R8_UNORM",
            "NVMTL_G2_COLOR_FMT_RG8_UNORM",
            "NVMTL_G2_DEPTH_FMT_D16",
            "is_resolve_pass",
            "nvmtl_g2_emit_pass_ex",
            "nvmtl_g2_validate_ib_ex",
            "nvmtl_g2_emit_interpass_barrier",
        ):
            self.assertIn(tok, h)
        c = read(G2_C)
        for tok in (
            "NVMTL_G2_V_028C70_COLOR_8",
            "NVMTL_G2_V_028C70_COLOR_8_8",
            "NVMTL_G2_S_028C70_ROUND_MODE",
            "NVMTL_G2_V_028040_Z_16",
            "nvmtl_g2_emit_interpass_barrier",
            "GLI_INV",
            "GLK_INV",
            "nvmtl_g2_validate_ib_ex",
            "emit_context_control",
        ):
            self.assertIn(tok, c)
        # Wave 14C fix #1: 4x MSAA fails closed in the classifier and the validator is 1x-only.
        self.assertIn("MSAA color is stored in a tiled", c)
        self.assertIn("SW_64KB_R_X", c)
        self.assertIn("NVMTL_G2_REJECT_MSAA_UNSUPPORTED", c)
        self.assertIn("4x MSAA SW_LINEAR CB unsupported", c)
        self.assertIn("sample_locs_bits == 0xF", c)
        self.assertNotIn("sample_locs_4x_bits", c)
        self.assertNotIn("4x MSAA CB_COLORi_ATTRIB.NUM_FRAGMENTS != 2", c)
        # The Wave 14 sample-plane resolve AIR header and fixtures are deleted.
        for rel in REMOVED:
            self.assertFalse((ROOT / rel).exists(), f"{rel} must stay removed (Case B fail-closed)")

    def test_runtime_resolve_fail_closed_and_formats(self) -> None:
        rt = read(RT_C)
        for tok in (
            "4x MSAA resolve requires tiled GFX11 MSAA surface geometry",
            "GFX11 MSAA requires tiled surface geometry",
            "NVMTL_G2_FB_UNSUPPORTED_RESOLVE",
            "NVMTL_G2_FB_UNSUPPORTED_MSAA",
            "nvmtl_g2_runtime_capture_color0_shadow_span",
            "nvmtl_g2_runtime_capture_override_color0_va",
            "shadow_bytes < need",
            "NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB",
            "NVMTL_G2_MTL_PIXEL_FORMAT_R8_UNORM",
            "NVMTL_G2_MTL_PIXEL_FORMAT_RG8_UNORM",
            "NVMTL_G2_DEPTH_FMT_D16",
            "g2_rt_depth16_clear_pattern",
            "NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH16_UNORM",
            "sampled_count",
        ):
            self.assertIn(tok, rt)
        # The unsafe Wave 14 linear sample-plane resolve machinery is gone.
        for gone in (
            "g2_rt_build_msaa_plane_tdesc",
            "g2_rt_compile_resolve_air",
            "nvmtl_g2_resolve_vs_air",
            "nvmtl_g2_resolve_ps_air",
            "nvmtl_g2_resolve_air.h",
            "resolve continuation pass",
            "4x MSAA source lacks native VMID-B backing span for 4 sample planes",
        ):
            self.assertNotIn(gone, rt)
        self.assertIn("nvmtl_g2_runtime_validate_ib_invariants_ex", read(RT_H))
        self.assertIn("uint64_t sampled_va[8]", read(RT_H))
        self.assertIn("nvmtl_g2_runtime_capture_color0_shadow_span", read(RT_H))
        # Shadow-diff[g2] start uses the shadow span API and forwards shadow_bytes.
        vk = read("src/nmplugin/nvmtl_vk.c") + read("src/nmplugin/nvmtl_native_vk_runtime.c")
        self.assertIn("nvmtl_g2_runtime_capture_color0_shadow_span(cap, &span)", vk)
        self.assertIn("nvmtl_g2_runtime_capture_override_color0_va(cap, s->shadow_gpu_va, (uint64_t)s->buf_bytes)", vk)

    def test_multipass_g2_rtt_tracking(self) -> None:
        mp = read(MP_C)
        self.assertIn("G2 RT-to-texture dependency & same-pass feedback-loop checks", mp)
        self.assertIn("G2 active color RT bound as sampled texture in same pass", mp)
        self.assertIn("meta[i].samples_prior_rt = 1;", mp)
        self.assertIn("nvmtl_g2_runtime_capture_override_color0_va(slot->g2, shadow_gpu_va, shadow_bytes)", mp)
        t = read("tests/test_native_render_multipass.c")
        self.assertIn("test_g2_to_g2_rt_to_texture_chain", t)
        self.assertIn("test_g2_to_g2_rt_to_texture_chain();", t)

    def test_indexed_instanced_tests_and_probe(self) -> None:
        rt_t = read("tests/test_native_render_g2_runtime.c")
        for tok in (
            "instanced indexed NUM_INSTANCES = 5",
            "instanced non-indexed NUM_INSTANCES = 4",
            "instanced indexed USER_DATA_GS tail",
            "test_wave14_format_srv_desc_parity",
            "W14C 4x MSAA pass without resolve fails closed",
            "W14C 4x MSAA resolve fails closed before IB/Set-0/ISA",
            "W14C real dylib: 4x MSAA resolve fails closed before compile/ISA/submit",
            "W14C 1x color0 shadow span = pitch * height = 16384",
            "W14C shadow override refuses an undersized shadow BO",
            "W14C 4x MSAA/resolve color0 has no shadow span",
        ):
            self.assertIn(tok, rt_t)
        core_t = read("tests/test_native_render_g2.c")
        for tok in (
            "test_wave14_formats_depth16_and_resolve_pm4",
            "W14 Depth16Unorm DB_Z_INFO = Z_16 + SW_64KB_Z_X + ITERATE_256",
            "W14C 4x MSAA main pass rejected fail-closed with 0 dwords",
            "W14C combined 1x main + barrier + 1x continuation IB passes core validator",
            "W14C validator rejects tampered 4x MSAA PA_SC_AA_CONFIG",
        ):
            self.assertIn(tok, core_t)
        shadow_t = read("tests/test_native_iosurface_vmidb_shadowdiff.c")
        self.assertIn("Wave 14 shadow-diff[g2] override redirects resolved color0 VA", shadow_t)
        self.assertIn("W14C G2 shadow override refuses undersized shadow BO", shadow_t)
        self.assertIn("W14C G2 shadow override refuses 4x MSAA/resolve color0", shadow_t)
        probe = read(PROBE)
        self.assertIn("shadow-diff[g2]:", probe)
        for tok in (
            "depth_d16_overlap",
            "indexed_u16_u32_draw",
            "instanced_draw",
            "srgb_and_rgba16f_formats",
            "r8_rg8_mask_sample",
            "multipass_rtt_same_cb",
            "failclosed_depth24s8",
            "failclosed_msaa2x",
            "g2_instanced_vs",
            "[[instance_id]]",
            "sample_count=4 msaa=4x",
            "unsupported_msaa=1 fail_closed_to_radv=1",
            "summary: scenes=%d checks=%d",
            "--scene",
            "--skip-scene",
            "probe_scene_filter",
        ):
            self.assertIn(tok, probe)
        self.assertNotIn("resolve_mode=native_4x_sample_split", probe)

    def test_docs_makefile_ci_and_invariants(self) -> None:
        doc = read(DOC)
        for tok in (
            "2016/4096",
            "sample-split",
            "nvmtl_g2_emit_interpass_barrier",
            "Depth16Unorm",
            "Z_16",
            "BGRA8Unorm_sRGB",
            "R8Unorm",
            "RG8Unorm",
            "PKT3_DRAW_INDEX_2",
            "PKT3_NUM_INSTANCES",
            "multipass_rtt_same_cb",
            "libnullarc_air_nir.dylib",
            "kKextBuild",
            "36",
            "Wave 14C",
            "fail-closed",
        ):
            self.assertIn(tok, doc)
        fix = read(DOC_FIX)
        for tok in (
            "GPUVM",
            "shadow BO",
            "16384",
            "SW_LINEAR",
            "SW_64KB_R_X",
            "SQ_RSRC_IMG_2D_MSAA",
            "NVMTL_G2_FB_UNSUPPORTED_RESOLVE",
            "0x800",
            "NVMTL_G2_REJECT_MSAA_UNSUPPORTED",
            "Case B",
            "msaa4x_resolve",
            "kKextBuild",
            "36",
        ):
            self.assertIn(tok, fix)
        mk = read("Makefile")
        self.assertIn("test-wave14-nm1", mk)
        self.assertIn("test_wave14_nm1_g2_msaa_formats_indexed_rtt.py", mk)
        self.assertNotIn("nvmtl_g2_resolve_air.h", mk)
        ci = read("tools/nullarc_offline_ci.py")
        self.assertIn("wave14-nm1-g2-msaa-formats-indexed-rtt", ci)
        self.assertIn("test-wave14-nm1", ci)
        tables = read("src/phxbringup/v2/PhxV2Tables.h")
        m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), "36")

    def test_privacy_no_user_paths(self) -> None:
        user_prefix = "/" + "Users/"
        home_prefix = "/" + "home/"
        for rel in (G2_C, G2_H, RT_C, RT_H, MP_C, PROBE, DOC, DOC_FIX,
                    "tests/test_wave14_nm1_g2_msaa_formats_indexed_rtt.py",
                    "tests/test_metal_native_render_g2_probe.py",
                    "tests/test_native_render_g2.c",
                    "tests/test_native_render_g2_runtime.c",
                    "tests/test_native_iosurface_vmidb_shadowdiff.c"):
            raw = read(rel)
            self.assertNotIn(user_prefix, raw, rel)
            self.assertNotIn(home_prefix, raw, rel)


if __name__ == "__main__":
    sys.exit(0 if unittest.main(exit=False).result.wasSuccessful() else 1)
