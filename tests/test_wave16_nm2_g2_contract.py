#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Wave 16 W16-NM2 offline source-contract checks (G2 coverage track)."""
from __future__ import annotations

from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


class Wave16NM2ContractTests(unittest.TestCase):
    def test_runtime_limits_and_interfaces(self) -> None:
        h = read("src/nmplugin/nvmtl_native_render_g2_runtime.h")
        self.assertIn("#define NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS    4u", h)
        self.assertIn("#define NVMTL_G2_RUNTIME_MAX_PIPELINES        128u", h)
        self.assertIn("const void *fc_specs;", h)
        self.assertIn("uint32_t    fc_specs_len;", h)
        self.assertIn("void nvmtl_g2_runtime_set_pipeline_fc(", h)
        self.assertIn("uint32_t nvmtl_g2_runtime_last_fail_mask(const nvmtl_g2_runtime_capture *cap);", h)
        # Wave 16 integration: per-stage FC tables + thread-local mask reset (additive, shared API unchanged).
        self.assertIn("const void *fc_specs_vs;", h)
        self.assertIn("const void *fc_specs_ps;", h)
        self.assertIn("void nvmtl_g2_runtime_set_pipeline_fc_stage(", h)
        self.assertIn("void nvmtl_g2_runtime_reset_last_fail_mask(void);", h)
        self.assertIn("nvmtl_g2_runtime_capture_set_frag_texture_ex(", h)
        self.assertIn("nvmtl_g2_runtime_capture_set_frag_sampler_compare(", h)
        c = read("src/nmplugin/nvmtl_native_render_g2_runtime.c")
        self.assertIn("nvmtl_air_nir_compile_graphics_g2_ex(air, &opts, fc_specs, fc_spec_count", c)
        self.assertIn("out->align_bytes = NVMTL_GFX11_RT_BASE_ALIGN;", c)
        self.assertIn("color_clear_mask |= (1u << i);", c)
        self.assertIn("nvmtl_g2_runtime_last_fail_mask", c)

    def test_g2_core_and_g0_clear(self) -> None:
        g2 = read("src/nmplugin/nvmtl_native_render_g2.h")
        self.assertIn("#define NVMTL_G2_MAX_DRAWS                      256u", g2)
        self.assertIn("NVMTL_G2_PRIM_LINESTRIP", g2)
        self.assertIn("NVMTL_G2_VBO_FMT_R16G16B16A16_FLOAT", g2)
        self.assertIn("NVMTL_G2_VBO_FMT_R32G32B32A32_UINT", g2)
        r = read("src/nmplugin/nvmtl_pm4_gfx11_render.c")
        self.assertIn("nvmtl_gfx11_get_ref_solid_ps_32abgr", r)
        self.assertIn("0x7E000300u", r)
        self.assertIn("0xF800080Fu", r)
        self.assertIn("NVMTL_GFX11_RT_RGBA32_FLOAT", r)
        self.assertIn("NVMTL_V_028C70_NUMBER_SRGB", r)

    def test_tex_and_sampler_breadth(self) -> None:
        t = read("src/nmplugin/nvmtl_pm4_gfx11_tex.h")
        self.assertIn("NVMTL_GFX11_TEX_FMT_RG16_FLOAT", t)
        self.assertIn("NVMTL_GFX11_TEX_FMT_BGR10A2_UNORM", t)
        self.assertIn("NVMTL_GFX11_TEX_FMT_D32_FLOAT", t)
        self.assertIn("uint32_t depth_compare_func;", t)
        g = read("src/nmplugin/nvmtl_native_render_g1_exec.c")
        self.assertIn("const uint32_t mips = surf->mip_count ? surf->mip_count : 1u;", g)
        self.assertIn("nvmtl_g1_exec_encode_tex_desc_ex", g)
        self.assertIn("nvmtl_g1_exec_encode_sampler_desc_ex", g)
        self.assertIn("nvmtl_pm4_write_gfx11_tex2d_array_linear", g)

    def test_async_pool_and_limits(self) -> None:
        h = read("src/nmplugin/nvmtl_native_async.h")
        self.assertIn("#define NVMTL_NATIVE_ASYNC_IB_DWORDS      32768u", h)
        self.assertIn("#define NVMTL_NATIVE_ASYNC_MAX_SHADERS    1024u", h)
        self.assertIn("uint64_t shaders_evicted;", h)
        c = read("src/nmplugin/nvmtl_native_async.c")
        self.assertIn("async_shader_in_flight", c)
        self.assertIn("async_shader_try_evict", c)
        self.assertIn("rt->submit_epoch++", c)

    def test_doc_present_and_offline_scope(self) -> None:
        d = read("docs/wave16-nm2-g2-coverage.md")
        for tok in ("W16-NM2", "NUMBER_SRGB", "32_ABGR", "I-1", "I-2", "I-3", "shaders_evicted",
                    "kKextBuild=36", "offline"):
            self.assertIn(tok, d)
        # kKextBuild remains 36.
        tables = read("src/phxbringup/v2/PhxV2Tables.h")
        m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), "36")


if __name__ == "__main__":
    unittest.main()
