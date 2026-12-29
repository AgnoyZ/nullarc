#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Wave 13 W13-NM1 (Item 243) offline contract tests.

Verifies the static/wiring contracts of the G2 depth/stencil deep fix:
  1. DB_RENDER_CONTROL never sets the GFX11 DEPTH_CLEAR_ENABLE / STENCIL_CLEAR_ENABLE
     clear-pass bits on normal G2 draws; the emitter and runtime expected table both
     program 0x60 (compress disable only) and the plane is cleared via fill_native.
  2. A Clear load action without a host-mapped Z/S plane or fill bridge fails closed.
  3. DB_STENCIL_INFO.TILE_STENCIL_DISABLE is 0 with HTILE off (Mesa parity:
     0x00100000 for D32F depth-only, 0x00100181 for split D32F_S8).
  4. 1x PA_SC_MODE_CNTL_0 is 0x22 (ALTERNATE_RBS_PER_TILE | VPORT_SCISSOR_ENABLE).
  5. The multi-draw probe-scene regression (depth_d32f_overlap / stencil_mrt) is
     present and wired into the runtime suite + offline CI.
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
VK_C = "src/nmplugin/nvmtl_vk.c"
RT_TEST = "tests/test_native_render_g2_runtime.c"
PROBE_TEST = "tests/test_native_render_g2_probe.c"
MAKEFILE = "Makefile"
CI = "tools/nullarc_offline_ci.py"
DOC = "docs/wave13-nm1-g2-depth-stencil-deep-root-cause.md"
PROBE = "tools/metal_native_render_g2_probe.m"


class Wave13Nm1G2DepthStencilDeepFixTests(unittest.TestCase):
    def test_emitter_keeps_clear_pass_bits_zero(self) -> None:
        c = read(G2_C)
        h = read(G2_H)
        # The GFX11 clear-pass bits must never be driven from the load action.
        self.assertNotIn("DEPTH_CLEAR_ENABLE(dt->", c)
        self.assertNotIn("STENCIL_CLEAR_ENABLE(dt->", c)
        self.assertIn("const uint32_t db_render_control = NVMTL_G2_DB_RENDER_CONTROL_HTILE_OFF;", c)
        self.assertIn("NVMTL_G2_DB_RENDER_CONTROL_HTILE_OFF", h)
        self.assertIn("NVMTL_G2_S_028000_DEPTH_COMPRESS_DISABLE(1u) | NVMTL_G2_S_028000_STENCIL_COMPRESS_DISABLE(1u)",
                      h)
        # Dead clear-enable pass fields removed.
        self.assertNotIn("depth_clear_enable", h)
        self.assertNotIn("stencil_clear_enable", h)
        self.assertNotIn("depth_clear_enable", c)

    def test_runtime_expected_table_and_fail_closed_clear(self) -> None:
        rt = read(RT_C)
        self.assertNotIn("depth_clear_enable", rt)
        self.assertNotIn("stencil_clear_enable", rt)
        self.assertIn("g2_rt_tbl_add(t, 0u, NVMTL_R_028000_DB_RENDER_CONTROL,\n"
                      "                            NVMTL_G2_DB_RENDER_CONTROL_HTILE_OFF)", rt)
        # Clear without a host-mapped plane fails closed instead of silently skipping the fill.
        self.assertIn("depth clear requires a host-mapped native VMID-B Z plane", rt)
        self.assertIn("stencil clear requires a host-mapped native VMID-B S8 plane", rt)
        self.assertIn("if (da->load_action == NVMTL_G2_MTL_LOAD_CLEAR) {", rt)
        self.assertIn("if (da->stencil_load_action == NVMTL_G2_MTL_LOAD_CLEAR) {", rt)
        self.assertIn("fill_native(io->ctx, da->z_native_buf, 0ull, da->z_native_buf_size,\n"
                      "                                4u, depth_bits)", rt)
        self.assertIn("fill_native(io->ctx, da->stencil_native_buf, 0ull, da->stencil_native_buf_size,\n"
                      "                                1u, (uint32_t)da->clear_stencil)", rt)

    def test_stencil_info_and_pa_sc_mode_parity(self) -> None:
        c = read(G2_C)
        rt = read(RT_C)
        self.assertIn("NVMTL_G2_S_028044_TILE_STENCIL_DISABLE(0u);", c)
        self.assertIn("NVMTL_G2_S_028044_TILE_STENCIL_DISABLE(0u));", rt)
        self.assertIn("NVMTL_EXT_PA_SC_MODE_CNTL_0_1X", c)
        self.assertIn("NVMTL_R_028A48_PA_SC_MODE_CNTL_0, NVMTL_EXT_PA_SC_MODE_CNTL_0_1X", rt)
        # Wave 14C fix #1: G2 is 1x-only; the 1x PA_SC_MODE_CNTL_0 write is unconditional (no 4x branch).
        self.assertNotIn("pass->sample_count != 4u", c)
        idx = c.index("NVMTL_R_028A48_PA_SC_MODE_CNTL_0,\n                              NVMTL_EXT_PA_SC_MODE_CNTL_0_1X")
        self.assertIn("NVMTL_EXT_PA_SC_MODE_CNTL_0_1X", c[idx:idx + 200])

    def test_vk_fill_native_comment_corrected(self) -> None:
        vk = read(VK_C) + read("src/nmplugin/nvmtl_native_vk_runtime.c")
        self.assertIn("switch the DB into its clear-pass mode", vk)
        self.assertNotIn("they act on HiZ/HTILE\n * metadata on GFX11", vk)

    def test_probe_scene_regression_and_pins(self) -> None:
        t = read(RT_TEST)
        self.assertIn("test_wave13_g2_depth_stencil_scenes", t)
        self.assertIn("test_wave13_g2_depth_stencil_scenes();", t)
        for tok in (
            "W13 depth_d32f_overlap: DB_RENDER_CONTROL=0x60",
            "W13 depth_d32f_overlap: DB_DEPTH_CONTROL=0x16",
            "W13 depth_d32f_overlap: DB_STENCIL_INFO=0x00100000",
            "W13 stencil_mrt: DB_STENCIL_INFO=0x00100181",
            "W13 stencil_mrt: DB_DEPTH_CONTROL sequence bg(0x70) -> mask(0x700771, STENCILFUNC=ALWAYS) -> test(0x200271, STENCILFUNC=EQUAL)",
            "W13 stencil_mrt: DB_STENCIL_CONTROL sequence off -> mask(ZPASS=REPLACE_TEST=3 both faces) -> test(KEEP)",
            "W13 stencil_mrt: Z plane filled with 1.0f and S8 plane filled with 0 over 64 KiB each",
            "depth LOAD_CLEAR without a host-mapped Z plane fails closed",
            "stencil LOAD_CLEAR without a host-mapped S8 plane fails closed",
        ):
            self.assertIn(tok, t)
        probe_test = read(PROBE_TEST)
        # Wave 17B (Item 269): +3 static ctx-reg packets (+9 dw per emit-all draw; depth-occlusion has 3
        # draws) for SPI_INTERP_CONTROL_0 / PA_SU_POINT_SIZE / PA_SU_POINT_MINMAX.
        self.assertIn("{ 588u, 858u, 603u, 0u }", probe_test)
        self.assertIn("{ 166u, 244u, 171u, 0u }", probe_test)
        probe = read(PROBE)
        for tok in ("depth_d32f_overlap", "stencil_mrt", "MTLLoadActionClear", "MTLCompareFunctionEqual",
                    "MTLStencilOperationReplace"):
            self.assertIn(tok, probe)

    def test_root_cause_doc_and_wiring(self) -> None:
        doc = read(DOC)
        for tok in (
            "DEPTH_CLEAR_ENABLE",
            "STENCIL_CLEAR_ENABLE",
            "clear-pass mode",
            "0x60",
            "DB_RENDER_CONTROL",
            "TILE_STENCIL_DISABLE",
            "PA_SC_MODE_CNTL_0",
            "ALTERNATE_RBS_PER_TILE",
            "fill_native",
            "0x00100183",
            "0x00100181",
            "0x00100000",
            "depth_d32f_overlap",
            "stencil_mrt",
            "si_clear.c",
            "radv_cmd_buffer.c",
        ):
            self.assertIn(tok, doc)
        mk = read(MAKEFILE)
        self.assertIn("test-wave13-nm1", mk)
        self.assertIn("test_wave13_nm1_g2_depth_stencil_deep_fix.py", mk)
        ci = read(CI)
        self.assertIn("wave13-nm1-g2-depth-stencil-deep-fix", ci)
        self.assertIn("test-wave13-nm1", ci)
        self.assertIn("test-native-render-g2-runtime", ci)
        tables = read("src/phxbringup/v2/PhxV2Tables.h")
        m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), "36")


if __name__ == "__main__":
    sys.exit(0 if unittest.main(exit=False).result.wasSuccessful() else 1)
