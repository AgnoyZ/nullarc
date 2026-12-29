#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Wave 17 integration (Item 269) offline cross-track wiring validation.

Bridges W17-NM1 (mixed-CB coherency/blit) and W17-NM2 (G2 coverage matrix) with the driver-side
wiring that both tracks documented as integration gaps:

  * NVMTLObjects.m setFragmentSamplerState: forwards the Metal compare function into
    nvmtl_g2_runtime_capture_set_frag_sampler_compare().
  * NVMTLObjects.m setFragmentTexture: calls nvmtl_g2_runtime_capture_set_frag_texture_ex() with the
    explicit MTLPixelFormat -> GFX11 T# format, admits linear 2D-array sampled textures ONLY under the
    exact NVMTL_AIR_COMPILER_GFX_TEX_EXT=1 / TEX=1 opt-in, and keeps every other shape fail-closed.
  * No 4-slot clamp for G2 fragment textures/samplers in NVMTLObjects.m (8 T# + 8 S# end-to-end).
  * NVMTLDevice.m + nvmtl_g2_runtime_plan_surface_backing(): bounded linear 2D-array VMID-B backing
    (1 mip, 1 sample, 2..8 layers, slice_stride = pitch * height, <= 64 MiB) gated on the same opt-in.
  * NVMTLObjects.m replaceRegion: copies CPU uploads into the linear _g2NativeBuf plane and marks A/B
    coherent (nvmtl_vk_native_buf_mark_cpu_upload_ex) without latching a spurious RADV desync.
  * Frozen opt-in gates (GFX_TEX_EXT exact "1", default OFF; Wave 18C FC default-ON with FC=0 kill-switch)
    and kKextBuild=36 unchanged.

Strictly offline: compiles/runs tests/test_wave17_integration_core.c under ASan + UBSan (nice -n 15)
and performs static source-contract checks. Zero live GPU/Metal probes, zero sudo.
"""
from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src" / "nmplugin"
TEST_C = ROOT / "tests" / "test_wave17_integration_core.c"


def read(path: Path) -> str:
    return path.read_text(encoding="utf-8")


def clean_env(extra: dict[str, str] | None = None) -> dict[str, str]:
    env = {k: v for k, v in os.environ.items() if not k.startswith("NVMTL_")}
    if extra:
        env.update(extra)
    return env


def nice_argv(argv: list[str]) -> list[str]:
    n = shutil.which("nice")
    return (["nice", "-n", "15"] + argv) if n else argv


class Wave17IntegrationWiringTests(unittest.TestCase):
    def test_compare_sampler_forwarding(self) -> None:
        objs = read(SRC / "NVMTLObjects.m")
        self.assertIn("nvmtl_g2_runtime_capture_set_frag_sampler_compare(_g2Cap, (uint32_t)i, cmp)", objs)
        self.assertIn("ns->_s.desc.compare_function", objs)
        self.assertIn("const uint32_t cmp = (ns->_s.full_state) ? (uint32_t)ns->_s.desc.compare_function : 0u;", objs)
        # nil sampler clears the compare slot as well.
        self.assertIn("nvmtl_g2_runtime_capture_set_frag_sampler_compare(_g2Cap, (uint32_t)i, 0u)", objs)

    def test_explicit_format_and_array_optin(self) -> None:
        objs = read(SRC / "NVMTLObjects.m")
        self.assertIn("nvmtl_g2_sampled_texture_supported_ex((uint32_t)[nt textureType],", objs)
        self.assertIn("nvmtl_air_nir_gfx_tex_ext_enabled()", objs)
        self.assertIn("const uint32_t g2_fmt = (uint32_t)nvmtl_g2_runtime_tex_format_from_mtl((uint32_t)[nt pixelFormat]);", objs)
        self.assertIn("nvmtl_g2_runtime_capture_set_frag_texture_ex(_g2Cap, (uint32_t)i, &gsurf, g2_fmt)", objs)
        # The legacy unformatted setter is no longer used by the G2 capture path.
        self.assertNotIn("nvmtl_g2_runtime_capture_set_frag_texture(_g2Cap,", objs)
        # Additive slice_stride_bytes is emitted for linear _backBuf and _g2NativeBuf planes.
        self.assertIn("out->slice_stride_bytes = (uint64_t)out->row_pitch_bytes * (uint64_t)out->height;", objs)
        self.assertIn("out->slice_stride_bytes = root->_g2NativeSliceStride", objs)
        self.assertIn("uint32_t _g2NativeSliceStride;", read(SRC / "NVMTLObjects.h"))

    def test_eight_texture_sampler_capture_not_clamped_at_four(self) -> None:
        objs = read(SRC / "NVMTLObjects.m")
        # No 4-slot G2 fragment texture/sampler clamp exists in the ObjC capture layer.
        self.assertNotIn("NVMTL_G2_MAX_FRAG_TEXTURES", objs)
        self.assertNotIn("NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES", objs)
        self.assertNotIn("NVMTL_G2_MAX_FRAG_SAMPLERS", objs)
        self.assertNotIn("NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS", objs)
        # Both bindings pass the raw Metal slot index straight through (8 T# + 8 S# OOB is handled by the runtime).
        self.assertIn("nvmtl_g2_runtime_capture_set_frag_texture_ex(_g2Cap, (uint32_t)i, &gsurf, g2_fmt)", objs)
        self.assertIn("nvmtl_g2_runtime_capture_set_frag_sampler(_g2Cap, (uint32_t)i, &gsd)", objs)
        rt_h = read(SRC / "nvmtl_native_render_g2_runtime.h")
        self.assertIn("#define NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES    8u", rt_h)
        self.assertIn("#define NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS    8u", rt_h)

    def test_array_backing_plan_and_device_gate(self) -> None:
        drv = read(SRC / "NVMTLDevice.m")
        self.assertIn("if (layers > 1u && !nvmtl_air_nir_gfx_tex_ext_enabled()) return;", drv)
        self.assertIn("plan.slice_stride_bytes != (uint32_t)slice", drv)
        self.assertIn("t->_g2NativeSliceStride = (layers > 1u) ? plan.slice_stride_bytes : 0u;", drv)
        self.assertIn('#include "nvmtl_air_nir_loader.h"', drv)

        rt_c = read(SRC / "nvmtl_native_render_g2_runtime.c")
        self.assertIn("out->slice_stride_bytes = is_2d_array ? (uint32_t)slice_stride : 0u;", rt_c)
        self.assertIn("out->array_length = layers;", rt_c)
        self.assertIn("is_2d_array && (layers < 2u || layers > NVMTL_G2_SURFACE_MAX_ARRAY_LAYERS)", rt_c)
        self.assertIn("nvmtl_g2_tex_slice_stride_ok(n_layers, ts->row_pitch_bytes, ts->height,", rt_c)
        rt_h = read(SRC / "nvmtl_native_render_g2_runtime.h")
        self.assertIn("uint32_t array_length;", rt_h)
        self.assertIn("uint32_t slice_stride_bytes;", rt_h)
        self.assertIn("#define NVMTL_G2_MTL_TEX_TYPE_2D_ARRAY        3u", rt_h)

        drv_h = read(SRC / "nvmtl_native_driver.h")
        self.assertIn("static inline int nvmtl_g2_sampled_texture_supported_ex(", drv_h)
        self.assertIn("NVMTL_G2_SURFACE_MAX_ARRAY_LAYERS 8u", drv_h)
        # Legacy helper semantics preserved (W16-NM3 coherency suite pins these).
        self.assertIn("if (mtl_tex_type != 2u /* MTLTextureType2D */) return 0;", drv_h)

    def test_replace_region_cpu_upload_into_g2_native_buf(self) -> None:
        objs = read(SRC / "NVMTLObjects.m")
        self.assertIn("static int nvmtl_g2_native_buf_upload_region(NVMTLTexture *root, uint32_t level, uint32_t slice,", objs)
        self.assertIn("nvmtl_g2_native_buf_upload_region(nbRoot, (uint32_t)level + _baseLevel, _baseSlice,", objs)
        self.assertIn("nvmtl_g2_native_buf_upload_region(nbRoot, (uint32_t)level + _baseLevel, dst_slice,", objs)
        # Wave 18C W18C-NM3 (Item 273): full-plane proof threaded into mark_cpu_upload_ex; partial uploads
        # pass full_plane = 0 (fail-closed for the sticky desync latch).
        self.assertIn("nvmtl_vk_native_buf_mark_cpu_upload_ex(root->_g2NativeBuf, full_plane);", objs)
        self.assertNotIn("nvmtl_vk_native_buf_mark_cpu_upload(root->_g2NativeBuf);", objs)
        vk = read(SRC / "nvmtl_vk.c") + read(SRC / "nvmtl_native_vk_runtime.c")
        self.assertIn("void nvmtl_vk_native_buf_mark_cpu_upload(void *p)", vk)
        self.assertIn("nvmtl_coh_mark_both_clean(&nb->coh);", vk)
        self.assertIn("if (full_plane && nvmtl_coh_mark_full_cpu_upload(&nb->coh)) {", vk)
        drv_h = read(SRC / "nvmtl_native_driver.h")
        self.assertIn("void nvmtl_vk_native_buf_mark_cpu_upload(void *nb);", drv_h)
        self.assertIn("void nvmtl_vk_native_buf_mark_cpu_upload_ex(void *nb, int full_plane);", drv_h)

    def test_frozen_optin_gates_and_kext_build(self) -> None:
        lc = read(SRC / "nvmtl_air_nir_loader.c")
        # GFX_TEX_EXT stays an exact "1" opt-in (default OFF); Wave 18C FC is default-ON via its own selector.
        self.assertIn("gfx_tex_ext_env[0] == '1' && gfx_tex_ext_env[1] == '\\0'", lc)
        self.assertIn("return nvmtl_air_nir_gfx_tex_ext_selected(getenv(NVMTL_AIR_NIR_ENV_GFX_TEX_EXT)) ||", lc)
        self.assertIn("return nvmtl_air_nir_fc_selected(getenv(NVMTL_AIR_NIR_ENV_PHASE15), getenv(NVMTL_AIR_NIR_ENV_FC));", lc)
        self.assertIn("phase15_env[0] == '1' && phase15_env[1] == '\\0'", lc)
        # Wave 18B (Item 272): G1 FC mirror gate delegates to the loader's single FC gate so G1/G2 have
        # identical PHASE15=1 + FC=0 fail-closed override semantics.
        g1 = read(SRC / "nvmtl_native_render_g1_runtime.c")
        start = g1.index("int nvmtl_g1_runtime_fc_optin_enabled(")
        end = g1.index("\n}", start)
        g1_gate = g1[start:end]
        self.assertIn("return nvmtl_air_nir_fc_selected(phase15_env, fc_env);", g1_gate)
        self.assertNotIn("fc_env[0] == '1'", g1_gate)
        self.assertNotIn("phase15_env[0] == '1'", g1_gate)
        ll = read(SRC / "NVMTLLibraryLoad.m")
        # Library load never force-enables either token.
        self.assertNotIn("setenv(\"NVMTL_AIR_COMPILER_FC\"", ll)
        self.assertNotIn("setenv(\"NVMTL_AIR_COMPILER_GFX_TEX_EXT\"", ll)
        tables = read(ROOT / "src" / "phxbringup" / "v2" / "PhxV2Tables.h")
        self.assertIn("kKextBuild = 36;", tables)

    def test_c_suite_compiles_and_passes_under_asan_ubsan(self) -> None:
        with tempfile.TemporaryDirectory(prefix="w17-int-c-") as td:
            exe = Path(td) / "test_wave17_integration_core"
            sources = [
                "nvmtl_native_render_g2_runtime.c", "nvmtl_native_render_g2.c",
                "nvmtl_pm4_gfx11_render_ext.c", "nvmtl_native_render_g1_runtime.c",
                "nvmtl_native_iosurface_vmidb.c", "nvmtl_native_render_g1_plan.c",
                "nvmtl_native_render_g1_exec.c", "nvmtl_air_nir_loader.c",
                "nvmtl_pm4_gfx11_render.c", "nvmtl_pm4_gfx11_tex.c", "nvmtl_pm4_compute.c",
                "nvmtl_native_async.c", "nvmtl_native_runtime.c",
                "nvmtl_g2_pipeline_shape.c",
                "nvmtl_g2_backend_ops.c",
                "nvmtl_g2_runtime_adapter.c",
                "nvmtl_g2_shape_fb_map.c",
            ]
            comp = subprocess.run(
                nice_argv([
                    "xcrun", "clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-Isrc/nmplugin", str(TEST_C),
                    *[str(SRC / s) for s in sources], "-lm", "-o", str(exe),
                ]),
                capture_output=True, text=True, timeout=300, cwd=str(ROOT),
            )
            self.assertEqual(comp.returncode, 0, f"C test compile failed: {comp.stderr[:1500]}")
            env = clean_env({"ASAN_OPTIONS": "detect_leaks=0"})
            run = subprocess.run(
                nice_argv([str(exe)]), capture_output=True, text=True, timeout=120, cwd=str(ROOT), env=env,
            )
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("test_wave17_integration_core:", run.stdout)
            self.assertIn(" 0 failed", run.stdout)
            self.assertNotIn("FAIL", run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
