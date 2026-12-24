/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * test_wave17_integration_core.c - Wave 17 integration (Item 269) offline pure-C checks for the
 * cross-track bridges between W17-NM1 (mixed-CB/coherency/blit) and W17-NM2 (G2 coverage matrix):
 *   1. Sampled-texture admission helper nvmtl_g2_sampled_texture_supported_ex(): legacy 1-mip 1x 2D
 *      stays default-on; linear 2D-array is strictly opt-in (GFX_TEX_EXT/TEX) and bounded to
 *      2..NVMTL_G2_SURFACE_MAX_ARRAY_LAYERS layers (1 mip, 1 sample); every other shape stays fail-closed.
 *   2. nvmtl_g2_runtime_plan_surface_backing(): bounded linear 2D-array VMID-B plan
 *      (slice_stride = pitch * height 256B-aligned, primary_bytes = slice_stride * layers, <= 64 MiB);
 *      depth arrays, mip chains, MSAA, >8 layers and >64 MiB stay refused; 2D/depth plans unchanged.
 *   3. Explicit-format 2D-array T# encode (R16F/RG16F/R32F/RGBA8 + 2D array) and slice-stride validation.
 *   4. Compare sampler S# encode (compare_enable + compare function 1..7 -> DEPTH_COMPARE_FUNC; mismatch fails).
 *   5. I-ALIGN resolver interoperability with the planner's 256B color alignment (allocator rounds to 64 KiB).
 *
 * Strictly offline: zero GPU submissions, zero IOKit/Vulkan/Metal calls.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nvmtl_native_driver.h"
#include "nvmtl_native_render_g1_exec.h"
#include "nvmtl_native_render_g2_runtime.h"
#include "nvmtl_pm4_gfx11_tex.h"

static int g_pass;
static int g_fail;

#define CHECK(cond, msg)                                                             \
    do {                                                                             \
        if (cond) {                                                                  \
            g_pass++;                                                                \
        } else {                                                                     \
            g_fail++;                                                                \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));        \
        }                                                                            \
    } while (0)

#define T2D       NVMTL_G2_MTL_TEX_TYPE_2D
#define T2D_ARRAY NVMTL_G2_MTL_TEX_TYPE_2D_ARRAY

static void test_sampled_texture_admission(void)
{
    /* Legacy helper is untouched: 1-mip 1x 2D only. */
    CHECK(nvmtl_g2_sampled_texture_supported(2u, 1u, 1u, 1u) == 1, "legacy: 2D 1x1 admitted");
    CHECK(nvmtl_g2_sampled_texture_supported(2u, 1u, 2u, 1u) == 0, "legacy: 2D array_length=2 refused");
    CHECK(nvmtl_g2_sampled_texture_supported(3u, 1u, 1u, 1u) == 0, "legacy: 2DArray type refused");
    CHECK(nvmtl_g2_sampled_texture_supported(3u, 1u, 2u, 1u) == 0, "legacy: 2DArray 2 layers refused");
    CHECK(nvmtl_g2_sampled_texture_supported(2u, 2u, 1u, 1u) == 0, "legacy: mip chain refused");
    CHECK(nvmtl_g2_sampled_texture_supported(2u, 1u, 1u, 4u) == 0, "legacy: MSAA refused");
    CHECK(nvmtl_g2_sampled_texture_supported(0u, 1u, 1u, 1u) == 0, "legacy: 1D refused");
    CHECK(nvmtl_g2_sampled_texture_supported(7u, 1u, 1u, 1u) == 0, "legacy: 3D refused");

    /* Default (GFX_TEX_EXT off): 2D array stays fail-closed, 2D 1x1 still admitted. */
    CHECK(nvmtl_g2_sampled_texture_supported_ex(2u, 1u, 1u, 1u, 0) == 1, "default: 2D 1x1 admitted");
    CHECK(nvmtl_g2_sampled_texture_supported_ex(3u, 1u, 2u, 1u, 0) == 0,
          "default (no GFX_TEX_EXT): 2D array refused");
    CHECK(nvmtl_g2_sampled_texture_supported_ex(2u, 1u, 2u, 1u, 0) == 0,
          "default: 2D with array_length=2 refused");

    /* Opt-in (GFX_TEX_EXT on): bounded 2D array admitted; other shapes remain fail-closed. */
    for (uint32_t layers = 2u; layers <= NVMTL_G2_SURFACE_MAX_ARRAY_LAYERS; layers++)
        CHECK(nvmtl_g2_sampled_texture_supported_ex(3u, 1u, layers, 1u, 1) == 1,
              "opt-in: 2D array layers 2..8 admitted");
    CHECK(nvmtl_g2_sampled_texture_supported_ex(3u, 1u, 1u, 1u, 1) == 0, "opt-in: 2D array 1 layer refused");
    CHECK(nvmtl_g2_sampled_texture_supported_ex(3u, 1u, 0u, 1u, 1) == 0, "opt-in: 2D array 0 layers refused");
    CHECK(nvmtl_g2_sampled_texture_supported_ex(3u, 1u, NVMTL_G2_SURFACE_MAX_ARRAY_LAYERS + 1u, 1u, 1) == 0,
          "opt-in: 2D array > 8 layers refused");
    CHECK(nvmtl_g2_sampled_texture_supported_ex(3u, 2u, 2u, 1u, 1) == 0, "opt-in: 2D array mip chain refused");
    CHECK(nvmtl_g2_sampled_texture_supported_ex(3u, 1u, 2u, 4u, 1) == 0, "opt-in: 2D array MSAA refused");
    CHECK(nvmtl_g2_sampled_texture_supported_ex(4u, 1u, 1u, 1u, 1) == 0, "opt-in: 2D MSAA type refused");
    CHECK(nvmtl_g2_sampled_texture_supported_ex(5u, 1u, 1u, 1u, 1) == 0, "opt-in: cube refused");
    CHECK(nvmtl_g2_sampled_texture_supported_ex(7u, 1u, 1u, 1u, 1) == 0, "opt-in: 3D refused");
    CHECK(nvmtl_g2_sampled_texture_supported_ex(2u, 1u, 2u, 1u, 1) == 0,
          "opt-in: non-array type with array_length=2 refused");
}

static void test_array_backing_plan(void)
{
    nvmtl_g2_surface_backing_plan p;
    /* RGBA8 64x64 2-layer linear array: pitch 256, slice_stride 16384, total 32768. */
    CHECK(nvmtl_g2_runtime_plan_surface_backing(T2D_ARRAY, NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM,
                                                64u, 64u, 1u, 2u, 1u, 1u, &p) == 1 &&
              p.eligible == 1 && p.is_depth == 0 && p.has_stencil == 0 &&
              p.align_bytes == 256u && p.sw_mode == 0u && p.pitch_bytes == 256u &&
              p.slice_stride_bytes == 256u * 64u && p.array_length == 2u &&
              p.primary_bytes == 256ull * 64ull * 2ull && p.secondary_bytes == 0ull,
          "planner: RGBA8 64x64 2-layer linear 2D-array plan");
    CHECK(nvmtl_g2_runtime_plan_surface_backing(T2D_ARRAY, NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM,
                                                64u, 64u, 1u, 8u, 1u, 1u, &p) == 1 &&
              p.array_length == 8u && p.primary_bytes == 256ull * 64ull * 8ull,
          "planner: 8-layer linear 2D-array plan admitted");
    CHECK(nvmtl_g2_runtime_plan_surface_backing(T2D_ARRAY, NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM,
                                                64u, 64u, 1u, 9u, 1u, 1u, &p) == 0 && p.eligible == 0,
          "planner: 9-layer 2D array fails closed");
    CHECK(nvmtl_g2_runtime_plan_surface_backing(T2D_ARRAY, NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM,
                                                64u, 64u, 1u, 1u, 1u, 1u, &p) == 0 && p.eligible == 0,
          "planner: 1-layer 2D array fails closed");
    CHECK(nvmtl_g2_runtime_plan_surface_backing(T2D_ARRAY, NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM,
                                                64u, 64u, 1u, 2u, 2u, 1u, &p) == 0 && p.eligible == 0,
          "planner: 2D array mip chain fails closed");
    CHECK(nvmtl_g2_runtime_plan_surface_backing(T2D_ARRAY, NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM,
                                                64u, 64u, 4u, 2u, 1u, 1u, &p) == 0 && p.eligible == 0,
          "planner: 2D array MSAA fails closed");
    CHECK(nvmtl_g2_runtime_plan_surface_backing(T2D_ARRAY, NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT,
                                                64u, 64u, 1u, 2u, 1u, 1u, &p) == 0 && p.eligible == 0,
          "planner: depth 2D array fails closed");
    CHECK(nvmtl_g2_runtime_plan_surface_backing(T2D_ARRAY, NVMTL_G2_MTL_PIXEL_FORMAT_RGBA32_FLOAT,
                                                1024u, 1024u, 1u, 8u, 1u, 1u, &p) == 0 && p.eligible == 0,
          "planner: 2D array > 64 MiB fails closed");
    /* 2D plans unchanged (array_length=1, slice_stride=0). */
    CHECK(nvmtl_g2_runtime_plan_surface_backing(T2D, NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM,
                                                100u, 64u, 1u, 1u, 1u, 1u, &p) == 1 &&
              p.pitch_bytes == 512u && p.primary_bytes == 512ull * 64ull &&
              p.array_length == 1u && p.slice_stride_bytes == 0u,
          "planner: 2D color plan unchanged (array_length=1, slice_stride=0)");
    CHECK(nvmtl_g2_runtime_plan_surface_backing(T2D, NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM,
                                                64u, 64u, 1u, 2u, 1u, 1u, &p) == 0 && p.eligible == 0,
          "planner: 2D type with array_length=2 fails closed");
    CHECK(nvmtl_g2_runtime_plan_surface_backing(T2D, NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT,
                                                64u, 64u, 1u, 1u, 1u, 1u, &p) == 1 &&
              p.is_depth == 1 && p.sw_mode == 24u && p.pitch_bytes == 0u &&
              p.array_length == 1u && p.slice_stride_bytes == 0u,
          "planner: D32F 2D depth plan unchanged");
}

static void test_slice_stride_and_array_tx(void)
{
    CHECK(nvmtl_g2_tex_slice_stride_ok(2u, 256u, 64u, 0ull) == 1, "slice_stride 0 derives");
    CHECK(nvmtl_g2_tex_slice_stride_ok(2u, 256u, 64u, 256ull * 64ull) == 1, "slice_stride matches pitch*height");
    CHECK(nvmtl_g2_tex_slice_stride_ok(2u, 256u, 64u, 512ull * 64ull) == 0, "slice_stride mismatch fails closed");
    CHECK(nvmtl_g2_tex_slice_stride_ok(1u, 256u, 64u, 123ull) == 1, "non-array ignores slice_stride");

    /* Explicit-format 2D-array T#: RGBA8 and R16F/RG16F/R32F (canonical 256B pitch). */
    static const struct {
        nvmtl_gfx11_tex_format fmt;
        uint32_t width;
        uint32_t img_fmt;
    } cases[] = {
        { NVMTL_GFX11_TEX_FMT_RGBA8_UNORM, 64u, 42u },
        { NVMTL_GFX11_TEX_FMT_R16_FLOAT, 64u, 13u },
        { NVMTL_GFX11_TEX_FMT_RG16_FLOAT, 64u, 29u },
        { NVMTL_GFX11_TEX_FMT_R32_FLOAT, 64u, 22u },
        { NVMTL_GFX11_TEX_FMT_BGR10A2_UNORM, 64u, 36u },
        { NVMTL_GFX11_TEX_FMT_BGRA8_SRGB, 64u, 66u },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const uint32_t pitch = nvmtl_gfx11_tex_linear_pitch(cases[i].width, cases[i].fmt);
        nvmtl_g1_exec_tex_desc_ex ex;
        memset(&ex, 0, sizeof ex);
        ex.vmid_b_va = 0xFFFF800000400000ull;
        ex.width = cases[i].width;
        ex.height = 64u;
        ex.row_pitch_bytes = pitch;
        ex.alloc_bytes = (uint64_t)pitch * 64ull * 2ull;
        ex.mip_count = 1u;
        ex.array_length = 2u;
        ex.sample_count = 1u;
        ex.tex_type = NVMTL_G1_TEX_2D_ARRAY;
        ex.format = cases[i].fmt;
        uint32_t t[8] = { 0u };
        CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&ex, t) == NVMTL_G1_EXEC_OK &&
                  (t[3] & 0xF0000000u) == NVMTL_GFX11_T3_TYPE(NVMTL_GFX11_SQ_RSRC_IMG_2D_ARRAY) &&
                  (t[4] & 0x1FFFu) == 1u && ((t[1] >> 20) & 0x1FFu) == cases[i].img_fmt,
              "explicit-format 2D-array T# encodes exact type/depth/img format");
    }
    /* Non-canonical pitch and undersized backing fail closed for arrays. */
    nvmtl_g1_exec_tex_desc_ex bad;
    memset(&bad, 0, sizeof bad);
    bad.vmid_b_va = 0xFFFF800000400000ull;
    bad.width = 64u; bad.height = 64u;
    bad.row_pitch_bytes = 512u;
    bad.alloc_bytes = 512ull * 64ull * 2ull;
    bad.mip_count = 1u; bad.array_length = 2u; bad.sample_count = 1u;
    bad.tex_type = NVMTL_G1_TEX_2D_ARRAY;
    bad.format = NVMTL_GFX11_TEX_FMT_RGBA8_UNORM;
    uint32_t t[8] = { 0u };
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&bad, t) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "2D-array non-canonical pitch fails closed");
    bad.row_pitch_bytes = 256u;
    bad.alloc_bytes = 256ull * 64ull; /* only one slice */
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&bad, t) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "2D-array undersized backing fails closed");

    /* Legacy surface-desc path ignores the additive slice_stride_bytes field. */
    nvmtl_g1_surface_desc s;
    memset(&s, 0, sizeof s);
    s.vmid_b_va = 0xFFFF800000400000ull;
    s.width = 64u; s.height = 64u;
    s.row_pitch_bytes = 256u;
    s.alloc_bytes = 256ull * 64ull * 2ull;
    s.mip_count = 1u; s.array_length = 2u; s.sample_count = 1u;
    s.format = NVMTL_G1_FMT_RGBA8_UNORM;
    s.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
    s.tex_type = NVMTL_G1_TEX_2D_ARRAY;
    s.slice_stride_bytes = 256ull * 64ull;
    CHECK(nvmtl_g1_exec_encode_tex_desc(&s, t) == NVMTL_G1_EXEC_OK &&
              (t[3] & 0xF0000000u) == NVMTL_GFX11_T3_TYPE(NVMTL_GFX11_SQ_RSRC_IMG_2D_ARRAY) &&
              (t[4] & 0x1FFFu) == 1u,
          "legacy 2D-array surface descriptor encodes with slice_stride_bytes set");
}

static void test_compare_sampler_and_formats(void)
{
    nvmtl_g1_sampler_desc sp;
    memset(&sp, 0, sizeof sp);
    sp.min_filter = NVMTL_G1_FILTER_NEAREST;
    sp.mag_filter = NVMTL_G1_FILTER_NEAREST;
    sp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    sp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    sp.max_anisotropy = 1u;
    sp.compare_enable = 1;
    uint32_t s[4] = { 0u };
    for (uint32_t cmp = 1u; cmp <= 7u; cmp++) {
        memset(s, 0, sizeof s);
        CHECK(nvmtl_g1_exec_encode_sampler_desc_ex(&sp, cmp, s) == NVMTL_G1_EXEC_OK &&
                  ((s[0] >> 12) & 7u) == cmp,
              "compare sampler S# encodes DEPTH_COMPARE_FUNC 1..7");
    }
    CHECK(nvmtl_g1_exec_encode_sampler_desc_ex(&sp, 0u, s) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "compare_enable with function 0 fails closed");
    sp.compare_enable = 0;
    CHECK(nvmtl_g1_exec_encode_sampler_desc_ex(&sp, 3u, s) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "non-compare sampler with function 3 fails closed");

    /* Scene 9 explicit MTLPixelFormat -> GFX11 T# format mapping. */
    static const struct {
        uint32_t mtl;
        nvmtl_gfx11_tex_format fmt;
    } fmts[] = {
        { NVMTL_G2_MTL_PIXEL_FORMAT_R16_FLOAT, NVMTL_GFX11_TEX_FMT_R16_FLOAT },
        { NVMTL_G2_MTL_PIXEL_FORMAT_RG16_FLOAT, NVMTL_GFX11_TEX_FMT_RG16_FLOAT },
        { NVMTL_G2_MTL_PIXEL_FORMAT_R32_FLOAT, NVMTL_GFX11_TEX_FMT_R32_FLOAT },
        { NVMTL_G2_MTL_PIXEL_FORMAT_BGR10A2_UNORM, NVMTL_GFX11_TEX_FMT_BGR10A2_UNORM },
        { NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB, NVMTL_GFX11_TEX_FMT_BGRA8_SRGB },
        { NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT, NVMTL_GFX11_TEX_FMT_D32_FLOAT },
        { NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH16_UNORM, NVMTL_GFX11_TEX_FMT_D16_UNORM },
    };
    for (size_t i = 0; i < sizeof(fmts) / sizeof(fmts[0]); i++)
        CHECK(nvmtl_g2_runtime_tex_format_from_mtl(fmts[i].mtl) == fmts[i].fmt,
              "explicit MTLPixelFormat -> GFX11 T# format mapping");
}

static void test_i_align_interop(void)
{
    uint32_t eff = 0u;
    CHECK(nvmtl_g2_surface_align_resolve(256u, &eff) == 0 && eff == 65536u,
          "I-ALIGN: planner color align 256 resolves to 64 KiB allocator alignment");
    CHECK(nvmtl_g2_surface_align_resolve(65536u, &eff) == 0 && eff == 65536u,
          "I-ALIGN: 64 KiB alignment preserved");
    CHECK(nvmtl_g2_surface_align_resolve(128u, &eff) != 0, "I-ALIGN: < 256 rejected");
    CHECK(nvmtl_g2_surface_align_resolve(384u, &eff) != 0, "I-ALIGN: non-power-of-two rejected");
    nvmtl_g2_surface_backing_plan p;
    CHECK(nvmtl_g2_runtime_plan_surface_backing(T2D_ARRAY, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM,
                                                64u, 64u, 1u, 2u, 1u, 1u, &p) == 1 &&
              p.align_bytes == 256u &&
              nvmtl_g2_surface_align_resolve(p.align_bytes, &eff) == 0 && eff == 65536u,
          "I-ALIGN: linear 2D-array plan align_bytes=256 resolves cleanly for allocator");
}

int main(void)
{
    test_sampled_texture_admission();
    test_array_backing_plan();
    test_slice_stride_and_array_tx();
    test_compare_sampler_and_formats();
    test_i_align_interop();
    printf("test_wave17_integration_core: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
