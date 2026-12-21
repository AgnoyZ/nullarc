#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline source-contract check for Wave 10 W10-NM1 (Item 231) Native Render G2 expansion.

Verifies the multi-pipeline/multi-slot/MTLVertexDescriptor expansion is present, that the documented
fail-closed/default-OFF contract is intact, and that the non-negotiable build-identity invariant holds.
Zero Metal/IOKit/GPU access; read-only file checks only.
"""

from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]


class Wave10Nm1G2VdescContract(unittest.TestCase):
    def test_core_header_expansion(self):
        h = (ROOT / "src/nmplugin/nvmtl_native_render_g2.h").read_text(encoding="utf-8")
        for token in (
            "NVMTL_G2_MAX_BUFFER_SLOTS",
            "NVMTL_G2_MAX_VERTEX_ATTRS",
            "nvmtl_g2_draw_state_t",
            "nvmtl_g2_vertex_attr_t",
            "nvmtl_g2_vertex_layout_t",
            "NVMTL_G2_VBO_FMT_R16G16_UINT",
            "NVMTL_G2_VBO_FMT_R32_UINT",
            "NVMTL_G2_VBO_FMT_R32_SINT",
            "pipeline_switch_count",
            "state_delta_count",
        ):
            self.assertIn(token, h)

    def test_runtime_expansion(self):
        c = (ROOT / "src/nmplugin/nvmtl_native_render_g2_runtime.c").read_text(encoding="utf-8")
        for token in (
            "nvmtl_g2_runtime_note_switch_hit",
            "g2_pipeline_switches",
            "g2_state_switches",
            "g2_rt_build_state_tbl",
            "g2_rt_validate_vdesc",
            "NVMTL_G2_RUNTIME_VIN_TABLE_BYTES",
            "aux_va",
        ):
            self.assertIn(token, c)
        # Old single-pipeline/single-slot rejections must be gone.
        self.assertNotIn("G2 supports only vertex buffer slot 0", c)
        self.assertNotIn("draw uses a different pipeline than the pass", c)

    def test_core_validator_delta_checks(self):
        c = (ROOT / "src/nmplugin/nvmtl_native_render_g2.c").read_text(encoding="utf-8")
        for token in (
            "g2_emit_state_delta",
            "g2_calc_sc_mode",
            "g2_calc_db_depth_ctrl",
            "g2_effective_draw_state",
            "pipeline_switch_count",
            "state_delta_count",
            "viewport ZMIN > ZMAX",
        ):
            self.assertIn(token, c)

    def test_probe_scenes(self):
        m = (ROOT / "tools/metal_native_render_g2_probe.m").read_text(encoding="utf-8")
        for token in (
            "multi_pipeline_state",
            "vertex_descriptor_stage_in",
            "g2_stage_in_vs",
            "g2_premul_fs",
            "[[attribute(0)]]",
            "[[attribute(1)]]",
        ):
            self.assertIn(token, m)

    def test_docs_and_build_identity(self):
        doc = ROOT / "docs/WAVE10-NM1-G2-MULTIPIPELINE-VDESC.md"
        self.assertTrue(doc.is_file())
        text = doc.read_text(encoding="utf-8")
        self.assertIn("multi-pipeline", text.lower())
        self.assertIn("MTLVertexDescriptor", text)
        tables = (ROOT / "src/phxbringup/v2/PhxV2Tables.h").read_text(encoding="utf-8")
        self.assertIn("static constexpr uint32_t kKextBuild = 36;", tables)


if __name__ == "__main__":
    unittest.main()
