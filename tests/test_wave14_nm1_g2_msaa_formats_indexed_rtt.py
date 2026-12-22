#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Wave 14 W14-NM1 (Item 249) offline contract tests.

Verifies the static/wiring contracts for:
  1. Native GFX11 4x MSAA render + resolve continuation pass (no Wave 11B stale-PS draw),
     inter-pass PWS flush/invalidation barrier and split PWS vs 64-bit fence.
  2. Expanded color formats (BGRA8/RGBA8 sRGB, RGBA16Float, R8, RG8) and Depth16Unorm
     (Z_16, host 16-bit clear, planner, fail-closed boundaries).
  3. Indexed UInt16/UInt32 + baseVertex/baseInstance and instanceCount > 1 draw PM4.
  4. Same-command-buffer G2 RTT sampled-texture dependency/feedback tracking.
  5. Probe extension, offline tests, CI/Makefile wiring, docs, privacy and kKextBuild=36.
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
RESOLVE_H = "src/nmplugin/nvmtl_g2_resolve_air.h"
PROBE = "tools/metal_native_render_g2_probe.m"
DOC = "docs/wave14-nm1-g2-msaa-formats-indexed-rtt.md"


class Wave14Nm1G2Tests(unittest.TestCase):
    def test_formats_depth16_and_resolve_air(self) -> None:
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
        rh = read(RESOLVE_H)
        self.assertIn("nvmtl_g2_resolve_vs_air", rh)
        self.assertIn("nvmtl_g2_resolve_ps_air", rh)
        self.assertIn("air.read_texture_2d.v4f32", rh)
        self.assertIn("2.500000e-01", rh)
        # Fixtures exist and are byte-identical to the embedded AIR strings.
        for name, sym in (("g2_resolve_vs.ll", "nvmtl_g2_resolve_vs_air"),
                          ("g2_resolve_ps.ll", "nvmtl_g2_resolve_ps_air")):
            fixture = read(f"tests/fixtures/stage3_air_nir/{name}")
            # Reconstruct the C literal body from the header.
            start = rh.index(f"static const char {sym}[] =")
            end = rh.index(";\n", start)
            body = rh[start:end]
            lits = re.findall(r'"((?:[^"\\]|\\.)*)\\n"', body)
            rebuilt = "".join(l.replace('\\"', '"').replace("\\\\", "\\") + "\n" for l in lits)
            self.assertEqual(rebuilt, fixture, f"{name} drifted from {sym}")

    def test_runtime_resolve_and_formats(self) -> None:
        rt = read(RT_C)
        for tok in (
            "g2_rt_build_msaa_plane_tdesc",
            "g2_rt_compile_resolve_air",
            "nvmtl_g2_resolve_vs_air",
            "nvmtl_g2_resolve_ps_air",
            "4x MSAA resolve requires a 64B-aligned high-window Set-0 staging slot",
            "4x MSAA source lacks native VMID-B backing span for 4 sample planes",
            "nvmtl_g2_emit_interpass_barrier",
            "resolve continuation pass",
            "NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB",
            "NVMTL_G2_MTL_PIXEL_FORMAT_R8_UNORM",
            "NVMTL_G2_MTL_PIXEL_FORMAT_RG8_UNORM",
            "NVMTL_G2_DEPTH_FMT_D16",
            "g2_rt_depth16_clear_pattern",
            "NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH16_UNORM",
            "sampled_count",
        ):
            self.assertIn(tok, rt)
        self.assertIn("nvmtl_g2_runtime_validate_ib_invariants_ex", read(RT_H))
        self.assertIn("uint64_t sampled_va[8]", read(RT_H))
        # The old Wave 11B fail-closed resolve stub is gone.
        self.assertNotIn("g2_rt_emit_resolve_suffix", rt)
        self.assertNotIn("texture2d_ms sampling PS", rt)

    def test_multipass_g2_rtt_tracking(self) -> None:
        mp = read(MP_C)
        self.assertIn("G2 RT-to-texture dependency & same-pass feedback-loop checks", mp)
        self.assertIn("G2 active color RT bound as sampled texture in same pass", mp)
        self.assertIn("meta[i].samples_prior_rt = 1;", mp)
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
            "W14 G2 4x MSAA resolve encodes/submits native continuation pass",
            "W14 resolve emits inter-pass PWS ACQUIRE_MEM with TCP/GL1/GL2/GLK/GLI invalidation",
        ):
            self.assertIn(tok, rt_t)
        core_t = read("tests/test_native_render_g2.c")
        for tok in (
            "test_wave14_formats_depth16_and_resolve_pm4",
            "W14 Depth16Unorm DB_Z_INFO = Z_16 + SW_64KB_Z_X + ITERATE_256",
            "W14 combined 4x main + barrier + 1x resolve IB passes core validator",
        ):
            self.assertIn(tok, core_t)
        shadow_t = read("tests/test_native_iosurface_vmidb_shadowdiff.c")
        self.assertIn("Wave 14 shadow-diff[g2] override redirects resolved color0 VA", shadow_t)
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
            "resolve_mode=native_4x_sample_split",
            "scenes=20 checks=21",
        ):
            self.assertIn(tok, probe)

    def test_docs_makefile_ci_and_invariants(self) -> None:
        doc = read(DOC)
        for tok in (
            "2016/4096",
            "sample-split",
            "nvmtl_g2_emit_interpass_barrier",
            "g2_resolve_ps",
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
        ):
            self.assertIn(tok, doc)
        mk = read("Makefile")
        self.assertIn("test-wave14-nm1", mk)
        self.assertIn("test_wave14_nm1_g2_msaa_formats_indexed_rtt.py", mk)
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
        for rel in (G2_C, G2_H, RT_C, RT_H, MP_C, RESOLVE_H, PROBE, DOC,
                    "tests/test_wave14_nm1_g2_msaa_formats_indexed_rtt.py",
                    "tests/fixtures/stage3_air_nir/g2_resolve_vs.ll",
                    "tests/fixtures/stage3_air_nir/g2_resolve_ps.ll"):
            raw = read(rel)
            self.assertNotIn(user_prefix, raw, rel)
            self.assertNotIn(home_prefix, raw, rel)


if __name__ == "__main__":
    sys.exit(0 if unittest.main(exit=False).result.wasSuccessful() else 1)
