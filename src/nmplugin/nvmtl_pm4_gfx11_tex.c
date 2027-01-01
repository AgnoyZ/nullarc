/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_pm4_gfx11_tex.c - Pure-C GFX11 T# (8-dword), S# (4-dword), and RADV 2-pass Set-0 mixed table builders.
 *
 * See nvmtl_pm4_gfx11_tex.h for the contract and Mesa cross-references.
 */
#include "nvmtl_pm4_gfx11_tex.h"

#include <math.h>
#include <string.h>

/* ---- format table ----------------------------------------------------------------------------------------------- */

static const nvmtl_gfx11_tex_format_info k_tex_formats[NVMTL_GFX11_TEX_FMT_COUNT] = {
    [NVMTL_GFX11_TEX_FMT_INVALID] = {
        NVMTL_GFX11_TEX_FMT_INVALID, 0u, 0u, { 0u, 0u, 0u, 0u }, 0u
    },
    [NVMTL_GFX11_TEX_FMT_R8_UNORM] = {
        NVMTL_GFX11_TEX_FMT_R8_UNORM, NVMTL_GFX11_IMG_FMT_8_UNORM, 1u,
        { NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_0, NVMTL_GFX11_SQ_SEL_0, NVMTL_GFX11_SQ_SEL_1 },
        NVMTL_GFX11_BC_SWIZZLE_XYZW
    },
    [NVMTL_GFX11_TEX_FMT_R8_UINT] = {
        NVMTL_GFX11_TEX_FMT_R8_UINT, NVMTL_GFX11_IMG_FMT_8_UINT, 1u,
        { NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_0, NVMTL_GFX11_SQ_SEL_0, NVMTL_GFX11_SQ_SEL_1 },
        NVMTL_GFX11_BC_SWIZZLE_XYZW
    },
    [NVMTL_GFX11_TEX_FMT_RG8_UNORM] = {
        NVMTL_GFX11_TEX_FMT_RG8_UNORM, NVMTL_GFX11_IMG_FMT_8_8_UNORM, 2u,
        { NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_Y, NVMTL_GFX11_SQ_SEL_0, NVMTL_GFX11_SQ_SEL_1 },
        NVMTL_GFX11_BC_SWIZZLE_XYZW
    },
    [NVMTL_GFX11_TEX_FMT_R16_FLOAT] = {
        NVMTL_GFX11_TEX_FMT_R16_FLOAT, NVMTL_GFX11_IMG_FMT_16_FLOAT, 2u,
        { NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_0, NVMTL_GFX11_SQ_SEL_0, NVMTL_GFX11_SQ_SEL_1 },
        NVMTL_GFX11_BC_SWIZZLE_XYZW
    },
    [NVMTL_GFX11_TEX_FMT_R32_FLOAT] = {
        NVMTL_GFX11_TEX_FMT_R32_FLOAT, NVMTL_GFX11_IMG_FMT_32_FLOAT, 4u,
        { NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_0, NVMTL_GFX11_SQ_SEL_0, NVMTL_GFX11_SQ_SEL_1 },
        NVMTL_GFX11_BC_SWIZZLE_XYZW
    },
    [NVMTL_GFX11_TEX_FMT_R32_UINT] = {
        NVMTL_GFX11_TEX_FMT_R32_UINT, NVMTL_GFX11_IMG_FMT_32_UINT, 4u,
        { NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_0, NVMTL_GFX11_SQ_SEL_0, NVMTL_GFX11_SQ_SEL_1 },
        NVMTL_GFX11_BC_SWIZZLE_XYZW
    },
    [NVMTL_GFX11_TEX_FMT_R32_SINT] = {
        NVMTL_GFX11_TEX_FMT_R32_SINT, NVMTL_GFX11_IMG_FMT_32_SINT, 4u,
        { NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_0, NVMTL_GFX11_SQ_SEL_0, NVMTL_GFX11_SQ_SEL_1 },
        NVMTL_GFX11_BC_SWIZZLE_XYZW
    },
    [NVMTL_GFX11_TEX_FMT_RGBA8_UNORM] = {
        NVMTL_GFX11_TEX_FMT_RGBA8_UNORM, NVMTL_GFX11_IMG_FMT_8_8_8_8_UNORM, 4u,
        { NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_Y, NVMTL_GFX11_SQ_SEL_Z, NVMTL_GFX11_SQ_SEL_W },
        NVMTL_GFX11_BC_SWIZZLE_XYZW
    },
    [NVMTL_GFX11_TEX_FMT_BGRA8_UNORM] = {
        NVMTL_GFX11_TEX_FMT_BGRA8_UNORM, NVMTL_GFX11_IMG_FMT_8_8_8_8_UNORM, 4u,
        { NVMTL_GFX11_SQ_SEL_Z, NVMTL_GFX11_SQ_SEL_Y, NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_W },
        NVMTL_GFX11_BC_SWIZZLE_ZYXW
    },
    [NVMTL_GFX11_TEX_FMT_RGBA8_SRGB] = {
        NVMTL_GFX11_TEX_FMT_RGBA8_SRGB, NVMTL_GFX11_IMG_FMT_8_8_8_8_SRGB, 4u,
        { NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_Y, NVMTL_GFX11_SQ_SEL_Z, NVMTL_GFX11_SQ_SEL_W },
        NVMTL_GFX11_BC_SWIZZLE_XYZW
    },
    [NVMTL_GFX11_TEX_FMT_BGRA8_SRGB] = {
        NVMTL_GFX11_TEX_FMT_BGRA8_SRGB, NVMTL_GFX11_IMG_FMT_8_8_8_8_SRGB, 4u,
        { NVMTL_GFX11_SQ_SEL_Z, NVMTL_GFX11_SQ_SEL_Y, NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_W },
        NVMTL_GFX11_BC_SWIZZLE_ZYXW
    },
    [NVMTL_GFX11_TEX_FMT_RGBA16_FLOAT] = {
        NVMTL_GFX11_TEX_FMT_RGBA16_FLOAT, NVMTL_GFX11_IMG_FMT_16_16_16_16_FLOAT, 8u,
        { NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_Y, NVMTL_GFX11_SQ_SEL_Z, NVMTL_GFX11_SQ_SEL_W },
        NVMTL_GFX11_BC_SWIZZLE_XYZW
    },
    [NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT] = {
        NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT, NVMTL_GFX11_IMG_FMT_32_32_32_32_FLOAT, 16u,
        { NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_Y, NVMTL_GFX11_SQ_SEL_Z, NVMTL_GFX11_SQ_SEL_W },
        NVMTL_GFX11_BC_SWIZZLE_XYZW
    },
    [NVMTL_GFX11_TEX_FMT_RG16_FLOAT] = {
        NVMTL_GFX11_TEX_FMT_RG16_FLOAT, NVMTL_GFX11_IMG_FMT_16_16_FLOAT, 4u,
        { NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_Y, NVMTL_GFX11_SQ_SEL_0, NVMTL_GFX11_SQ_SEL_1 },
        NVMTL_GFX11_BC_SWIZZLE_XYZW
    },
    [NVMTL_GFX11_TEX_FMT_BGR10A2_UNORM] = {
        NVMTL_GFX11_TEX_FMT_BGR10A2_UNORM, NVMTL_GFX11_IMG_FMT_2_10_10_10_UNORM, 4u,
        { NVMTL_GFX11_SQ_SEL_Z, NVMTL_GFX11_SQ_SEL_Y, NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_W },
        NVMTL_GFX11_BC_SWIZZLE_ZYXW
    },
    /* Sampleable depth formats: linear SW_LINEAR 2D image data, scalar R in X (X,0,0,1). Depth comparison
     * itself is enabled through the paired S# DEPTH_COMPARE_FUNC field, not through a special T# type. */
    [NVMTL_GFX11_TEX_FMT_D32_FLOAT] = {
        NVMTL_GFX11_TEX_FMT_D32_FLOAT, NVMTL_GFX11_IMG_FMT_32_FLOAT, 4u,
        { NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_0, NVMTL_GFX11_SQ_SEL_0, NVMTL_GFX11_SQ_SEL_1 },
        NVMTL_GFX11_BC_SWIZZLE_XYZW
    },
    [NVMTL_GFX11_TEX_FMT_D16_UNORM] = {
        NVMTL_GFX11_TEX_FMT_D16_UNORM, NVMTL_GFX11_IMG_FMT_16_UNORM, 2u,
        { NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_0, NVMTL_GFX11_SQ_SEL_0, NVMTL_GFX11_SQ_SEL_1 },
        NVMTL_GFX11_BC_SWIZZLE_XYZW
    }
};

int nvmtl_gfx11_tex_format_get_info(nvmtl_gfx11_tex_format fmt, nvmtl_gfx11_tex_format_info *out)
{
    if (fmt <= NVMTL_GFX11_TEX_FMT_INVALID || fmt >= NVMTL_GFX11_TEX_FMT_COUNT) return 0;
    const nvmtl_gfx11_tex_format_info *info = &k_tex_formats[fmt];
    if (!info->bpp || !info->img_format) return 0;
    if (out) *out = *info;
    return 1;
}

nvmtl_gfx11_tex_format nvmtl_gfx11_tex_format_from_vk(uint32_t vk_format)
{
    /* Standard Vulkan VkFormat numeric enum values (zero Vulkan header dependency). */
    switch (vk_format) {
    case 9u:   return NVMTL_GFX11_TEX_FMT_R8_UNORM;        /* VK_FORMAT_R8_UNORM */
    case 13u:  return NVMTL_GFX11_TEX_FMT_R8_UINT;         /* VK_FORMAT_R8_UINT */
    case 16u:  return NVMTL_GFX11_TEX_FMT_RG8_UNORM;       /* VK_FORMAT_R8G8_UNORM */
    case 76u:  return NVMTL_GFX11_TEX_FMT_R16_FLOAT;       /* VK_FORMAT_R16_SFLOAT */
    case 98u:  return NVMTL_GFX11_TEX_FMT_R32_UINT;        /* VK_FORMAT_R32_UINT */
    case 99u:  return NVMTL_GFX11_TEX_FMT_R32_SINT;        /* VK_FORMAT_R32_SINT */
    case 100u: return NVMTL_GFX11_TEX_FMT_R32_FLOAT;       /* VK_FORMAT_R32_SFLOAT */
    case 37u:  return NVMTL_GFX11_TEX_FMT_RGBA8_UNORM;     /* VK_FORMAT_R8G8B8A8_UNORM */
    case 43u:  return NVMTL_GFX11_TEX_FMT_RGBA8_SRGB;      /* VK_FORMAT_R8G8B8A8_SRGB */
    case 44u:  return NVMTL_GFX11_TEX_FMT_BGRA8_UNORM;     /* VK_FORMAT_B8G8R8A8_UNORM */
    case 50u:  return NVMTL_GFX11_TEX_FMT_BGRA8_SRGB;      /* VK_FORMAT_B8G8R8A8_SRGB */
    case 97u:  return NVMTL_GFX11_TEX_FMT_RGBA16_FLOAT;    /* VK_FORMAT_R16G16B16A16_SFLOAT */
    case 109u: return NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT;    /* VK_FORMAT_R32G32B32A32_SFLOAT */
    default:   return NVMTL_GFX11_TEX_FMT_INVALID;
    }
}

uint32_t nvmtl_gfx11_tex_linear_pitch(uint32_t width, nvmtl_gfx11_tex_format fmt)
{
    nvmtl_gfx11_tex_format_info info;
    if (!width || width > NVMTL_GFX11_TEX_MAX_DIM) return 0;
    if (!nvmtl_gfx11_tex_format_get_info(fmt, &info)) return 0;
    const uint64_t tight = (uint64_t)width * (uint64_t)info.bpp;
    const uint64_t aligned = (tight + (NVMTL_GFX11_TEX_PITCH_ALIGN - 1u)) &
                             ~(uint64_t)(NVMTL_GFX11_TEX_PITCH_ALIGN - 1u);
    if (aligned == 0u || (aligned % info.bpp) != 0u) return 0;
    const uint64_t pitch_pixels = aligned / info.bpp;
    if (pitch_pixels == 0u || pitch_pixels > NVMTL_GFX11_TEX_MAX_DIM || aligned > UINT32_MAX) return 0;
    return (uint32_t)aligned;
}

/* ---- GFX11 8-dword T# (SQ_IMG_RSRC_WORD0..7) -------------------------------------------------------------------- */

nvmtl_pm4_status nvmtl_pm4_write_gfx11_tex2d_linear(const nvmtl_gfx11_tex2d_linear_desc *t, uint32_t out[8])
{
    if (!t || !out) return NVMTL_PM4_ERR_ARG;

    nvmtl_gfx11_tex_format_info info;
    if (!nvmtl_gfx11_tex_format_get_info(t->format, &info)) return NVMTL_PM4_ERR_ARG;

    const uint64_t va = t->gpu_va & NVMTL_PM4_VA_MASK;
    if (!va || (va & (NVMTL_GFX11_TEX_VA_ALIGN - 1u)) != 0u) return NVMTL_PM4_ERR_ARG;

    if (t->width == 0u || t->width > NVMTL_GFX11_TEX_MAX_DIM) return NVMTL_PM4_ERR_ARG;
    if (t->height == 0u || t->height > NVMTL_GFX11_TEX_MAX_DIM) return NVMTL_PM4_ERR_ARG;

    if (t->row_pitch_bytes == 0u || (t->row_pitch_bytes % NVMTL_GFX11_TEX_PITCH_ALIGN) != 0u)
        return NVMTL_PM4_ERR_ARG;
    if ((t->row_pitch_bytes % info.bpp) != 0u) return NVMTL_PM4_ERR_ARG;

    const uint64_t min_row = (uint64_t)t->width * (uint64_t)info.bpp;
    if ((uint64_t)t->row_pitch_bytes < min_row) return NVMTL_PM4_ERR_ARG;

    const uint32_t pitch_pixels = t->row_pitch_bytes / info.bpp;
    if (pitch_pixels == 0u || pitch_pixels > NVMTL_GFX11_TEX_MAX_DIM) return NVMTL_PM4_ERR_ARG;

    /* Overflow-safe backing size check: size_bytes >= row_pitch_bytes * height. */
    if ((uint64_t)t->row_pitch_bytes > UINT64_MAX / (uint64_t)t->height) return NVMTL_PM4_ERR_ARG;
    const uint64_t need_bytes = (uint64_t)t->row_pitch_bytes * (uint64_t)t->height;
    if (t->size_bytes < need_bytes) return NVMTL_PM4_ERR_ARG;

    const uint32_t w_m1 = t->width - 1u;
    const uint32_t h_m1 = t->height - 1u;
    const uint32_t p_m1 = pitch_pixels - 1u;

    /* Exact GFX11 SQ_IMG_RSRC_WORD0..7 encoding matching ac_build_gfx10_texture_descriptor +
     * ac_set_mutable_tex_desc_fields (Mesa src/amd/common/ac_descriptors.c:506-566, 685-714).
     *   - WORD2 bit 31 (RESOURCE_LEVEL) is 0 on GFX11 (ac_gpu_info.c:449).
     *   - WORD4 encodes custom linear pitch in DEPTH_GFX10 [12:0] + PITCH_MSB_GFX103 [13] (ac_descriptors.c:711-712).
     *   - WORD5 sets PERF_MOD = 4 (0x00400000); MIN_LOD_LO = 0; ARRAY_PITCH = 0.
     *   - WORD6/7 = 0 (uncompressed linear, no DCC). */
    out[0] = (uint32_t)(va >> 8);
    out[1] = NVMTL_GFX11_T1_BASE_HI(va >> 40) |
             NVMTL_GFX11_T1_MAX_MIP(0u) |
             NVMTL_GFX11_T1_FORMAT(info.img_format) |
             NVMTL_GFX11_T1_WIDTH_LO(w_m1);
    out[2] = NVMTL_GFX11_T2_WIDTH_HI(w_m1 >> 2) |
             NVMTL_GFX11_T2_HEIGHT(h_m1);
    out[3] = NVMTL_GFX11_T3_DST_SEL_X(info.swizzle[0]) |
             NVMTL_GFX11_T3_DST_SEL_Y(info.swizzle[1]) |
             NVMTL_GFX11_T3_DST_SEL_Z(info.swizzle[2]) |
             NVMTL_GFX11_T3_DST_SEL_W(info.swizzle[3]) |
             NVMTL_GFX11_T3_BASE_LEVEL(0u) |
             NVMTL_GFX11_T3_LAST_LEVEL(0u) |
             NVMTL_GFX11_T3_SW_MODE(NVMTL_GFX11_SW_LINEAR) |
             NVMTL_GFX11_T3_BC_SWIZZLE(info.bc_swizzle) |
             NVMTL_GFX11_T3_TYPE(NVMTL_GFX11_SQ_RSRC_IMG_2D);
    out[4] = NVMTL_GFX11_T4_DEPTH(p_m1) |
             NVMTL_GFX11_T4_PITCH_MSB(p_m1 >> 13) |
             NVMTL_GFX11_T4_BASE_ARRAY(0u);
    out[5] = NVMTL_GFX11_T5_PERF_MOD(NVMTL_GFX11_T5_PERF_MOD_DEFAULT);
    out[6] = 0u;
    out[7] = 0u;
    return NVMTL_PM4_OK;
}

nvmtl_pm4_status nvmtl_pm4_write_gfx11_tex2d_array_linear(const nvmtl_gfx11_tex2d_array_linear_desc *t,
                                                          uint32_t out[8])
{
    if (!t || !out) return NVMTL_PM4_ERR_ARG;

    nvmtl_gfx11_tex_format_info info;
    if (!nvmtl_gfx11_tex_format_get_info(t->format, &info)) return NVMTL_PM4_ERR_ARG;

    const uint64_t va = t->gpu_va & NVMTL_PM4_VA_MASK;
    if (!va || (va & (NVMTL_GFX11_TEX_VA_ALIGN - 1u)) != 0u) return NVMTL_PM4_ERR_ARG;

    if (t->width == 0u || t->width > NVMTL_GFX11_TEX_MAX_DIM) return NVMTL_PM4_ERR_ARG;
    if (t->height == 0u || t->height > NVMTL_GFX11_TEX_MAX_DIM) return NVMTL_PM4_ERR_ARG;
    if (t->array_len == 0u || t->array_len > NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS) return NVMTL_PM4_ERR_ARG;

    /* No custom pitch field exists for a 2D array T#: DEPTH carries last_layer and ARRAY_PITCH is the 3D UAV
     * switch. Require the canonical 256-byte-aligned linear pitch that GFX11 derives from width and format. */
    const uint32_t canonical_pitch = nvmtl_gfx11_tex_linear_pitch(t->width, t->format);
    if (!canonical_pitch || t->row_pitch_bytes != canonical_pitch) return NVMTL_PM4_ERR_ARG;
    if ((t->row_pitch_bytes % info.bpp) != 0u) return NVMTL_PM4_ERR_ARG;
    if ((uint64_t)t->row_pitch_bytes < (uint64_t)t->width * (uint64_t)info.bpp) return NVMTL_PM4_ERR_ARG;

    /* Overflow-safe backing size check: size_bytes >= row_pitch_bytes * height * array_len. */
    if ((uint64_t)t->row_pitch_bytes > UINT64_MAX / (uint64_t)t->height) return NVMTL_PM4_ERR_ARG;
    const uint64_t slice_bytes = (uint64_t)t->row_pitch_bytes * (uint64_t)t->height;
    if (slice_bytes > UINT64_MAX / (uint64_t)t->array_len) return NVMTL_PM4_ERR_ARG;
    const uint64_t need_bytes = slice_bytes * (uint64_t)t->array_len;
    if (t->size_bytes < need_bytes) return NVMTL_PM4_ERR_ARG;

    const uint32_t w_m1 = t->width - 1u;
    const uint32_t h_m1 = t->height - 1u;
    const uint32_t last_layer = t->array_len - 1u;

    /* Exact GFX11 SQ_IMG_RSRC_WORD0..7 encoding matching ac_build_gfx10_texture_descriptor for a 2D_ARRAY SRV
     * (Mesa src/amd/common/ac_descriptors.c:506-566):
     *   - WORD3 TYPE = 13 (V_008F1C_SQ_RSRC_IMG_2D_ARRAY); SW_MODE = 0 (ADDR_SW_LINEAR), BASE/LAST_LEVEL = 0.
     *   - WORD4 = DEPTH(last_layer) | BASE_ARRAY(0); SRV mode ignores BASE_ARRAY and ARRAY_PITCH is 0.
     *     PITCH_MSB is 0 because the canonical pitch is expressed through WIDTH, not a custom pitch.
     *   - WORD5 PERF_MOD = 4; MIN_LOD_LO = 0.
     *   - WORD6/7 = 0 (no DCC / compression metadata). */
    out[0] = (uint32_t)(va >> 8);
    out[1] = NVMTL_GFX11_T1_BASE_HI(va >> 40) |
             NVMTL_GFX11_T1_MAX_MIP(0u) |
             NVMTL_GFX11_T1_FORMAT(info.img_format) |
             NVMTL_GFX11_T1_WIDTH_LO(w_m1);
    out[2] = NVMTL_GFX11_T2_WIDTH_HI(w_m1 >> 2) |
             NVMTL_GFX11_T2_HEIGHT(h_m1);
    out[3] = NVMTL_GFX11_T3_DST_SEL_X(info.swizzle[0]) |
             NVMTL_GFX11_T3_DST_SEL_Y(info.swizzle[1]) |
             NVMTL_GFX11_T3_DST_SEL_Z(info.swizzle[2]) |
             NVMTL_GFX11_T3_DST_SEL_W(info.swizzle[3]) |
             NVMTL_GFX11_T3_BASE_LEVEL(0u) |
             NVMTL_GFX11_T3_LAST_LEVEL(0u) |
             NVMTL_GFX11_T3_SW_MODE(NVMTL_GFX11_SW_LINEAR) |
             NVMTL_GFX11_T3_BC_SWIZZLE(info.bc_swizzle) |
             NVMTL_GFX11_T3_TYPE(NVMTL_GFX11_SQ_RSRC_IMG_2D_ARRAY);
    out[4] = NVMTL_GFX11_T4_DEPTH(last_layer) |
             NVMTL_GFX11_T4_BASE_ARRAY(0u);
    out[5] = NVMTL_GFX11_T5_PERF_MOD(NVMTL_GFX11_T5_PERF_MOD_DEFAULT);
    out[6] = 0u;
    out[7] = 0u;
    return NVMTL_PM4_OK;
}

/* ---- Wave 18A-3 (Item 270): GFX11 sampled tiled-depth (SW_64KB_Z_X, SW_MODE=24) T# ----------------------------- */

/* Thin 2D 64 KiB Z_X tile block dimensions in elements (addrlib2.cpp ComputeThinBlockDimension:
 * log2BlkSize = 16, log2Samples = 0, widthPrecedent = TRUE since 16 is even ->
 * log2Width = (log2NumEle + 1) / 2; D32F: 2^14 elements -> 128x128; D16: 2^15 elements -> 256x128). */
static int tiled64k_z_x_block_dims(nvmtl_gfx11_tex_format fmt, uint32_t *block_w, uint32_t *block_h)
{
    switch (fmt) {
    case NVMTL_GFX11_TEX_FMT_D32_FLOAT:
        *block_w = 128u;
        *block_h = 128u;
        return 1;
    case NVMTL_GFX11_TEX_FMT_D16_UNORM:
        *block_w = 256u;
        *block_h = 128u;
        return 1;
    default:
        return 0;
    }
}

int nvmtl_gfx11_tex_tiled64k_z_x_geometry_get(nvmtl_gfx11_tex_format fmt,
                                              uint32_t width,
                                              uint32_t height,
                                              nvmtl_gfx11_tex_tiled64k_z_x_geometry *out)
{
    if (!out) return 0;
    memset(out, 0, sizeof *out);

    nvmtl_gfx11_tex_format_info info;
    if (!nvmtl_gfx11_tex_format_get_info(fmt, &info)) return 0;

    uint32_t block_w = 0u, block_h = 0u;
    if (!tiled64k_z_x_block_dims(fmt, &block_w, &block_h)) return 0;
    if (width == 0u || width > NVMTL_GFX11_TEX_MAX_DIM ||
        height == 0u || height > NVMTL_GFX11_TEX_MAX_DIM)
        return 0;

    /* addrlib ComputeSurfaceInfoMacroTiled: pitch = PowTwoAlign(width, blockWidth),
     * height = PowTwoAlign(height, blockHeight), sliceSize = pitch * height * (bpp >> 3). */
    const uint64_t pitch = ((uint64_t)width + (uint64_t)block_w - 1u) /
                           (uint64_t)block_w * (uint64_t)block_w;
    const uint64_t aligned_h = ((uint64_t)height + (uint64_t)block_h - 1u) /
                               (uint64_t)block_h * (uint64_t)block_h;
    if (pitch == 0ull || aligned_h == 0ull ||
        pitch > NVMTL_GFX11_TEX_MAX_DIM || aligned_h > NVMTL_GFX11_TEX_MAX_DIM)
        return 0;
    if (pitch > UINT64_MAX / aligned_h) return 0;
    const uint64_t px = pitch * aligned_h;
    if (px > UINT64_MAX / (uint64_t)info.bpp) return 0;

    out->block_width = block_w;
    out->block_height = block_h;
    out->pitch_elements = (uint32_t)pitch;
    out->height_elements = (uint32_t)aligned_h;
    out->slice_bytes = px * (uint64_t)info.bpp;
    return 1;
}

uint64_t nvmtl_gfx11_tex_tiled64k_z_x_required_bytes(nvmtl_gfx11_tex_format fmt, uint32_t width, uint32_t height)
{
    nvmtl_gfx11_tex_tiled64k_z_x_geometry geo;
    if (!nvmtl_gfx11_tex_tiled64k_z_x_geometry_get(fmt, width, height, &geo)) return 0ull;
    return geo.slice_bytes;
}

nvmtl_pm4_status nvmtl_pm4_write_gfx11_tex2d_tiled_depth(const nvmtl_gfx11_tex2d_tiled_depth_desc *t,
                                                         uint32_t out[8])
{
    if (!t || !out) return NVMTL_PM4_ERR_ARG;

    nvmtl_gfx11_tex_format_info info;
    if (!nvmtl_gfx11_tex_format_get_info(t->format, &info)) return NVMTL_PM4_ERR_ARG;
    /* Sampled tiled-depth is strictly D32_FLOAT / D16_UNORM. */
    if (t->format != NVMTL_GFX11_TEX_FMT_D32_FLOAT && t->format != NVMTL_GFX11_TEX_FMT_D16_UNORM)
        return NVMTL_PM4_ERR_ARG;
    if (t->sw_mode != NVMTL_GFX11_SW_64KB_Z_X) return NVMTL_PM4_ERR_ARG;
    if (t->pipe_bank_xor != 0u) return NVMTL_PM4_ERR_ARG;

    /* 64 KiB aligned: addrlib baseAlign for 64 KiB swizzle blocks is blockSize = 64 KiB, and 64 KiB alignment
     * also guarantees WORD0[7:0] (tile_swizzle) == 0. */
    const uint64_t va = t->gpu_va & NVMTL_PM4_VA_MASK;
    if (!va || (va & (NVMTL_GFX11_TEX_TILED_VA_ALIGN - 1u)) != 0u) return NVMTL_PM4_ERR_ARG;

    nvmtl_gfx11_tex_tiled64k_z_x_geometry geo;
    if (!nvmtl_gfx11_tex_tiled64k_z_x_geometry_get(t->format, t->width, t->height, &geo))
        return NVMTL_PM4_ERR_ARG;
    if (t->size_bytes < geo.slice_bytes) return NVMTL_PM4_ERR_ARG;

    const uint32_t w_m1 = t->width - 1u;
    const uint32_t h_m1 = t->height - 1u;

    /* Exact GFX11 SQ_IMG_RSRC_WORD0..7 encoding matching ac_build_gfx10_texture_descriptor +
     * ac_set_mutable_tex_desc_fields (Mesa ac_descriptors.c:506-566, 625-715) for a tiled SW_64KB_Z_X
     * 2D depth SRV:
     *   - WORD0 = va >> 8 (tile_swizzle = 0 via 64 KiB alignment and HwlComputePipeBankXor() == 0).
     *   - WORD1/2/3 identical to the linear builder except WORD3.SW_MODE = 24 (ADDR_SW_64KB_Z_X).
     *   - WORD4 = 0: tiled surfaces never use the linear custom-pitch DEPTH_GFX10/PITCH_MSB_GFX103 fields;
     *     DEPTH = last accessible layer 0 and BASE_ARRAY = 0 for a single-layer 2D SRV.
     *   - WORD5 = PERF_MOD(4) | MIN_LOD_LO(0) | ARRAY_PITCH(uav3d = 0).
     *   - WORD6/7 = 0 (uncompressed; native DB Z plane runs HTILE-off, no meta_va). */
    uint32_t d[8];
    d[0] = (uint32_t)(va >> 8);
    d[1] = NVMTL_GFX11_T1_BASE_HI(va >> 40) |
           NVMTL_GFX11_T1_MAX_MIP(0u) |
           NVMTL_GFX11_T1_FORMAT(info.img_format) |
           NVMTL_GFX11_T1_WIDTH_LO(w_m1);
    d[2] = NVMTL_GFX11_T2_WIDTH_HI(w_m1 >> 2) |
           NVMTL_GFX11_T2_HEIGHT(h_m1);
    d[3] = NVMTL_GFX11_T3_DST_SEL_X(info.swizzle[0]) |
           NVMTL_GFX11_T3_DST_SEL_Y(info.swizzle[1]) |
           NVMTL_GFX11_T3_DST_SEL_Z(info.swizzle[2]) |
           NVMTL_GFX11_T3_DST_SEL_W(info.swizzle[3]) |
           NVMTL_GFX11_T3_BASE_LEVEL(0u) |
           NVMTL_GFX11_T3_LAST_LEVEL(0u) |
           NVMTL_GFX11_T3_SW_MODE(NVMTL_GFX11_SW_64KB_Z_X) |
           NVMTL_GFX11_T3_BC_SWIZZLE(info.bc_swizzle) |
           NVMTL_GFX11_T3_TYPE(NVMTL_GFX11_SQ_RSRC_IMG_2D);
    d[4] = NVMTL_GFX11_T4_DEPTH(0u) | NVMTL_GFX11_T4_BASE_ARRAY(0u);
    d[5] = NVMTL_GFX11_T5_PERF_MOD(NVMTL_GFX11_T5_PERF_MOD_DEFAULT);
    d[6] = 0u;
    d[7] = 0u;

    memcpy(out, d, sizeof d);
    return NVMTL_PM4_OK;
}

/* ---- Native Compute P3: GFX11 2D / 2D-Array Storage Texture (UAV Image Store) SRD builders --------------------- */

const char *nvmtl_gfx11_uav_status_name(nvmtl_gfx11_uav_status st)
{
    switch (st) {
    case NVMTL_GFX11_UAV_OK:                     return "ok";
    case NVMTL_GFX11_UAV_ERR_ARG:                return "invalid UAV argument";
    case NVMTL_GFX11_UAV_ERR_READ_ONLY:          return "storage texture is read-only";
    case NVMTL_GFX11_UAV_ERR_TYPE:               return "unsupported texture type (only 2D/2DArray admitted)";
    case NVMTL_GFX11_UAV_ERR_FORMAT_SRGB:        return "direct sRGB storage write refused (use linear UNORM twin)";
    case NVMTL_GFX11_UAV_ERR_FORMAT_UNSUPPORTED: return "unsupported storage texture format";
    case NVMTL_GFX11_UAV_ERR_MSAA:               return "MSAA storage texture refused";
    case NVMTL_GFX11_UAV_ERR_MIP:                return "multi-mip storage texture refused";
    case NVMTL_GFX11_UAV_ERR_VA_ALIGN:           return "storage texture GPU VA not 256B aligned";
    case NVMTL_GFX11_UAV_ERR_DIMS:               return "storage texture dimensions or array length out of range";
    case NVMTL_GFX11_UAV_ERR_PITCH:              return "storage texture row pitch misaligned or invalid";
    case NVMTL_GFX11_UAV_ERR_SLICE_STRIDE:       return "storage texture 2D-array slice stride misaligned or invalid";
    case NVMTL_GFX11_UAV_ERR_BOUNDS:             return "storage texture backing buffer too small";
    }
    return "unknown";
}

int nvmtl_gfx11_tex_format_uav_writable(nvmtl_gfx11_tex_format fmt)
{
    switch (fmt) {
    case NVMTL_GFX11_TEX_FMT_RGBA8_UNORM:
    case NVMTL_GFX11_TEX_FMT_BGRA8_UNORM:
    case NVMTL_GFX11_TEX_FMT_RGBA16_FLOAT:
    case NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT:
    case NVMTL_GFX11_TEX_FMT_R32_FLOAT:
    case NVMTL_GFX11_TEX_FMT_R32_UINT:
        return 1;
    default:
        return 0;
    }
}

nvmtl_gfx11_uav_status nvmtl_gfx11_uav_validate(const nvmtl_gfx11_uav_tex_desc *u)
{
    if (!u) return NVMTL_GFX11_UAV_ERR_ARG;

    if (!u->writable) return NVMTL_GFX11_UAV_ERR_READ_ONLY;

    if (u->tex_type == NVMTL_GFX11_TEX_TYPE_2D_MS) return NVMTL_GFX11_UAV_ERR_MSAA;
    if (u->tex_type != NVMTL_GFX11_TEX_TYPE_2D && u->tex_type != NVMTL_GFX11_TEX_TYPE_2D_ARRAY)
        return NVMTL_GFX11_UAV_ERR_TYPE;

    if (u->sample_count > 1u) return NVMTL_GFX11_UAV_ERR_MSAA;
    if (u->mip_levels > 1u) return NVMTL_GFX11_UAV_ERR_MIP;

    if (u->format == NVMTL_GFX11_TEX_FMT_RGBA8_SRGB || u->format == NVMTL_GFX11_TEX_FMT_BGRA8_SRGB)
        return NVMTL_GFX11_UAV_ERR_FORMAT_SRGB;
    if (!nvmtl_gfx11_tex_format_uav_writable(u->format))
        return NVMTL_GFX11_UAV_ERR_FORMAT_UNSUPPORTED;

    nvmtl_gfx11_tex_format_info info;
    if (!nvmtl_gfx11_tex_format_get_info(u->format, &info))
        return NVMTL_GFX11_UAV_ERR_FORMAT_UNSUPPORTED;

    const uint64_t va = u->gpu_va & NVMTL_PM4_VA_MASK;
    if (!va || (va & (NVMTL_GFX11_TEX_VA_ALIGN - 1u)) != 0u)
        return NVMTL_GFX11_UAV_ERR_VA_ALIGN;

    if (u->width == 0u || u->width > NVMTL_GFX11_TEX_MAX_DIM ||
        u->height == 0u || u->height > NVMTL_GFX11_TEX_MAX_DIM)
        return NVMTL_GFX11_UAV_ERR_DIMS;

    uint32_t layers = 1u;
    if (u->tex_type == NVMTL_GFX11_TEX_TYPE_2D) {
        if (u->array_len > 1u) return NVMTL_GFX11_UAV_ERR_DIMS;
        layers = 1u;
    } else {
        if (u->array_len == 0u || u->array_len > NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS)
            return NVMTL_GFX11_UAV_ERR_DIMS;
        layers = u->array_len;
    }

    if (u->row_pitch_bytes == 0u || (u->row_pitch_bytes % NVMTL_GFX11_TEX_PITCH_ALIGN) != 0u)
        return NVMTL_GFX11_UAV_ERR_PITCH;
    if ((u->row_pitch_bytes % info.bpp) != 0u)
        return NVMTL_GFX11_UAV_ERR_PITCH;
    if ((uint64_t)u->row_pitch_bytes < (uint64_t)u->width * (uint64_t)info.bpp)
        return NVMTL_GFX11_UAV_ERR_PITCH;
    if ((u->row_pitch_bytes / info.bpp) > NVMTL_GFX11_TEX_MAX_DIM)
        return NVMTL_GFX11_UAV_ERR_PITCH;

    if (u->tex_type == NVMTL_GFX11_TEX_TYPE_2D_ARRAY) {
        const uint32_t canonical = nvmtl_gfx11_tex_linear_pitch(u->width, u->format);
        if (!canonical || u->row_pitch_bytes != canonical)
            return NVMTL_GFX11_UAV_ERR_PITCH;
    }

    if ((uint64_t)u->row_pitch_bytes > UINT64_MAX / (uint64_t)u->height)
        return NVMTL_GFX11_UAV_ERR_BOUNDS;
    const uint64_t expected_slice = (uint64_t)u->row_pitch_bytes * (uint64_t)u->height;
    if (u->slice_stride_bytes != 0u) {
        if ((u->slice_stride_bytes & (NVMTL_GFX11_TEX_PITCH_ALIGN - 1u)) != 0u)
            return NVMTL_GFX11_UAV_ERR_SLICE_STRIDE;
        if (u->tex_type == NVMTL_GFX11_TEX_TYPE_2D_ARRAY) {
            if (u->slice_stride_bytes != expected_slice)
                return NVMTL_GFX11_UAV_ERR_SLICE_STRIDE;
        } else if (u->slice_stride_bytes < expected_slice) {
            return NVMTL_GFX11_UAV_ERR_SLICE_STRIDE;
        }
    }

    const uint64_t eff_slice = u->slice_stride_bytes ? u->slice_stride_bytes : expected_slice;
    if (eff_slice > UINT64_MAX / (uint64_t)layers)
        return NVMTL_GFX11_UAV_ERR_BOUNDS;
    const uint64_t need_bytes = eff_slice * (uint64_t)layers;
    if (u->size_bytes < need_bytes)
        return NVMTL_GFX11_UAV_ERR_BOUNDS;

    return NVMTL_GFX11_UAV_OK;
}

nvmtl_pm4_status nvmtl_pm4_write_gfx11_uav_tex_srd(const nvmtl_gfx11_uav_tex_desc *u,
                                                   uint32_t out[8],
                                                   nvmtl_gfx11_uav_status *out_reason)
{
    if (out_reason) *out_reason = NVMTL_GFX11_UAV_OK;
    if (!u || !out) {
        if (out_reason) *out_reason = NVMTL_GFX11_UAV_ERR_ARG;
        return NVMTL_PM4_ERR_ARG;
    }
    const nvmtl_gfx11_uav_status vst = nvmtl_gfx11_uav_validate(u);
    if (vst != NVMTL_GFX11_UAV_OK) {
        if (out_reason) *out_reason = vst;
        return NVMTL_PM4_ERR_ARG;
    }

    uint32_t tmp[8];
    nvmtl_pm4_status st;
    if (u->tex_type == NVMTL_GFX11_TEX_TYPE_2D) {
        nvmtl_gfx11_tex2d_linear_desc d2;
        memset(&d2, 0, sizeof d2);
        d2.gpu_va = u->gpu_va;
        d2.size_bytes = u->size_bytes;
        d2.format = u->format;
        d2.width = u->width;
        d2.height = u->height;
        d2.row_pitch_bytes = u->row_pitch_bytes;
        st = nvmtl_pm4_write_gfx11_tex2d_linear(&d2, tmp);
    } else {
        nvmtl_gfx11_tex2d_array_linear_desc da;
        memset(&da, 0, sizeof da);
        da.gpu_va = u->gpu_va;
        da.size_bytes = u->size_bytes;
        da.format = u->format;
        da.width = u->width;
        da.height = u->height;
        da.array_len = u->array_len;
        da.row_pitch_bytes = u->row_pitch_bytes;
        st = nvmtl_pm4_write_gfx11_tex2d_array_linear(&da, tmp);
    }
    if (st != NVMTL_PM4_OK) {
        if (out_reason) *out_reason = NVMTL_GFX11_UAV_ERR_ARG;
        return st;
    }

    memcpy(out, tmp, sizeof tmp);
    return NVMTL_PM4_OK;
}

/* ---- GFX11 4-dword S# (SQ_IMG_SAMP_WORD0..3) -------------------------------------------------------------------- */

static int sampler_wrap_valid(uint32_t w)
{
    switch (w) {
    case NVMTL_GFX11_WRAP_REPEAT:
    case NVMTL_GFX11_WRAP_MIRRORED_REPEAT:
    case NVMTL_GFX11_WRAP_CLAMP_TO_EDGE:
    case NVMTL_GFX11_WRAP_MIRROR_CLAMP_TO_EDGE:
    case NVMTL_GFX11_WRAP_CLAMP_TO_BORDER:
        return 1;
    default:
        return 0;
    }
}

static uint32_t lod_unsigned_4_8(float v)
{
    if (v <= 0.0f) return 0u;
    if (v >= 15.0f) return 15u << 8;
    const uint32_t fixed = (uint32_t)(v * 256.0f);
    return fixed > 0xFFFu ? 0xFFFu : fixed;
}

static nvmtl_pm4_status write_gfx11_sampler(const nvmtl_gfx11_sampler_desc *s,
                                           uint32_t max_supported_anisotropy, uint32_t out[4])
{
    if (!s || !out) return NVMTL_PM4_ERR_ARG;

    if (!sampler_wrap_valid(s->address_u) ||
        !sampler_wrap_valid(s->address_v) ||
        !sampler_wrap_valid(s->address_w))
        return NVMTL_PM4_ERR_ARG;

    if (s->mag_filter > NVMTL_GFX11_FILTER_LINEAR || s->min_filter > NVMTL_GFX11_FILTER_LINEAR)
        return NVMTL_PM4_ERR_ARG;
    if (s->mip_filter > NVMTL_GFX11_MIP_LINEAR) return NVMTL_PM4_ERR_ARG;
    if (s->border_color > NVMTL_GFX11_BORDER_OPAQUE_WHITE) return NVMTL_PM4_ERR_ARG;
    if (s->unnormalized_coords != 0 && s->unnormalized_coords != 1) return NVMTL_PM4_ERR_ARG;

    if (s->depth_compare_func > 7u || s->compare_enable != (s->depth_compare_func != 0u))
        return NVMTL_PM4_ERR_ARG;
    if (s->max_anisotropy > max_supported_anisotropy) return NVMTL_PM4_ERR_ARG;

    if (!isfinite(s->min_lod) || !isfinite(s->max_lod) || s->max_lod < s->min_lod)
        return NVMTL_PM4_ERR_ARG;

    /* Exact GFX11 SQ_IMG_SAMP_WORD0..3 encoding matching ac_build_sampler_descriptor(GFX11, ...) and
     * radv_make_sampler_descriptor (Mesa ac_descriptors.c:110-159, radv_sampler.c:201-245):
     *   - trunc_coord = (min_filter == NEAREST && mag_filter == NEAREST)
     *   - cube_wrap = true -> DISABLE_CUBE_WRAP = 0
     *   - compat_mode = false on GFX11
     *   - aniso_single_level = true -> ANISO_OVERRIDE_GFX10 = 0
     *   - min_lod / max_lod clamped to [0, 15] in 4.8 unsigned fixed-point
     *   - border_color_type in WORD3[31:30] (0 when no address mode uses CLAMP_TO_BORDER, matching radv_get_border_color)
     *   - border_color_ptr = 0 (no custom border color register) */
    const uint32_t trunc_coord =
        (s->min_filter == NVMTL_GFX11_FILTER_NEAREST && s->mag_filter == NVMTL_GFX11_FILTER_NEAREST) ? 1u : 0u;
    const int uses_border =
        (s->address_u == NVMTL_GFX11_WRAP_CLAMP_TO_BORDER) ||
        (s->address_v == NVMTL_GFX11_WRAP_CLAMP_TO_BORDER) ||
        (s->address_w == NVMTL_GFX11_WRAP_CLAMP_TO_BORDER);
    const uint32_t bcolor = uses_border ? s->border_color : (uint32_t)NVMTL_GFX11_BORDER_TRANS_BLACK;
    uint32_t aniso_ratio = 0u;
    for (uint32_t samples = s->max_anisotropy; samples > 1u; samples >>= 1u)
        aniso_ratio++;
    /* The anisotropic XY encodings are POINT+2 and BILINEAR+2. */
    const uint32_t aniso_filter = aniso_ratio ? 2u : 0u;

    out[0] = NVMTL_GFX11_S0_CLAMP_X(s->address_u) |
             NVMTL_GFX11_S0_CLAMP_Y(s->address_v) |
             NVMTL_GFX11_S0_CLAMP_Z(s->address_w) |
             NVMTL_GFX11_S0_MAX_ANISO_RATIO(aniso_ratio) |
             NVMTL_GFX11_S0_DEPTH_COMPARE_FUNC(s->compare_enable ? s->depth_compare_func : 0u) |
             NVMTL_GFX11_S0_FORCE_UNNORMALIZED((uint32_t)s->unnormalized_coords) |
             NVMTL_GFX11_S0_ANISO_THRESHOLD(aniso_ratio >> 1u) |
             NVMTL_GFX11_S0_ANISO_BIAS(aniso_ratio) |
             NVMTL_GFX11_S0_TRUNC_COORD(trunc_coord) |
             NVMTL_GFX11_S0_DISABLE_CUBE_WRAP(0u) |
             NVMTL_GFX11_S0_FILTER_MODE(0u);
    out[1] = NVMTL_GFX11_S1_MIN_LOD(lod_unsigned_4_8(s->min_lod)) |
             NVMTL_GFX11_S1_MAX_LOD(lod_unsigned_4_8(s->max_lod)) |
             NVMTL_GFX11_S1_PERF_MIP(aniso_ratio ? aniso_ratio + 6u : 0u);
    out[2] = NVMTL_GFX11_S2_LOD_BIAS(0u) |
             NVMTL_GFX11_S2_XY_MAG_FILTER(s->mag_filter + aniso_filter) |
             NVMTL_GFX11_S2_XY_MIN_FILTER(s->min_filter + aniso_filter) |
             NVMTL_GFX11_S2_MIP_FILTER(s->mip_filter) |
             NVMTL_GFX11_S2_ANISO_OVERRIDE_GFX10(0u);
    out[3] = NVMTL_GFX11_S3_BORDER_COLOR_PTR(0u) |
             NVMTL_GFX11_S3_BORDER_COLOR_TYPE(bcolor);
    return NVMTL_PM4_OK;
}

nvmtl_pm4_status nvmtl_pm4_write_gfx11_sampler(const nvmtl_gfx11_sampler_desc *s, uint32_t out[4])
{
    return write_gfx11_sampler(s, 1u, out);
}

nvmtl_pm4_status nvmtl_pm4_write_gfx11_metal_sampler(const nvmtl_gfx11_sampler_desc *s, uint32_t out[4])
{
    return write_gfx11_sampler(s, 16u, out);
}

/* ---- RADV 2-pass GFX11 Set-0 mixed descriptor-table layout ------------------------------------------------------ */

uint32_t nvmtl_gfx11_set0_desc_size(nvmtl_set0_desc_kind kind)
{
    switch (kind) {
    case NVMTL_SET0_DESC_STORAGE_BUFFER:      return 16u;
    case NVMTL_SET0_DESC_SAMPLER:             return 16u;
    case NVMTL_SET0_DESC_SAMPLED_IMAGE:       return 32u;
    case NVMTL_SET0_DESC_STORAGE_IMAGE:       return 32u;
    case NVMTL_SET0_DESC_SAMPLED_IMAGE_ARRAY: return 32u;
    case NVMTL_SET0_DESC_STORAGE_IMAGE_ARRAY: return 32u;
    case NVMTL_SET0_DESC_NONE:                break;
    }
    return 0u;
}

uint32_t nvmtl_gfx11_set0_desc_align(nvmtl_set0_desc_kind kind)
{
    switch (kind) {
    case NVMTL_SET0_DESC_STORAGE_BUFFER:      return 16u;
    case NVMTL_SET0_DESC_SAMPLER:             return 16u;
    case NVMTL_SET0_DESC_SAMPLED_IMAGE:       return 32u;
    case NVMTL_SET0_DESC_STORAGE_IMAGE:       return 32u;
    case NVMTL_SET0_DESC_SAMPLED_IMAGE_ARRAY: return 32u;
    case NVMTL_SET0_DESC_STORAGE_IMAGE_ARRAY: return 32u;
    case NVMTL_SET0_DESC_NONE:                break;
    }
    return 0u;
}

static uint32_t align_up_u32(uint32_t v, uint32_t align)
{
    return (v + (align - 1u)) & ~(align - 1u);
}

nvmtl_pm4_status nvmtl_gfx11_set0_compute_layout(const nvmtl_set0_layout_binding *bindings,
                                                 uint32_t n_bindings,
                                                 nvmtl_set0_mixed_layout *out)
{
    if (!out) return NVMTL_PM4_ERR_ARG;
    memset(out, 0, sizeof *out);
    if (!bindings || n_bindings == 0u || n_bindings > NVMTL_SET0_MIXED_MAX_ENTRIES)
        return NVMTL_PM4_ERR_ARG;

    nvmtl_set0_layout_binding sorted[NVMTL_SET0_MIXED_MAX_ENTRIES];
    for (uint32_t i = 0; i < n_bindings; i++) {
        if (!nvmtl_gfx11_set0_desc_size(bindings[i].kind)) return NVMTL_PM4_ERR_ARG;
        sorted[i] = bindings[i];
    }

    /* Insertion sort by binding number ascending (mirrors vk_create_sorted_bindings). */
    for (uint32_t i = 1u; i < n_bindings; i++) {
        const nvmtl_set0_layout_binding key = sorted[i];
        uint32_t j = i;
        while (j > 0u && sorted[j - 1u].binding > key.binding) {
            sorted[j] = sorted[j - 1u];
            j--;
        }
        sorted[j] = key;
    }

    /* Reject duplicate binding numbers. */
    for (uint32_t i = 1u; i < n_bindings; i++) {
        if (sorted[i].binding == sorted[i - 1u].binding) return NVMTL_PM4_ERR_ARG;
    }

    /* Exact RADV radv_CreateDescriptorSetLayout 2-pass packing (radv_descriptor_set.c:100-233):
     *   last_alignment = alignment of last sorted binding
     *   first_alignment = (last_alignment == 32) ? 16 : 32
     *   Pass 0 places bindings with alignment == first_alignment; Pass 1 places the rest. */
    const uint32_t last_align = nvmtl_gfx11_set0_desc_align(sorted[n_bindings - 1u].kind);
    const uint32_t first_align = (last_align == 32u) ? 16u : 32u;

    uint32_t offset[NVMTL_SET0_MIXED_MAX_ENTRIES];
    memset(offset, 0, sizeof offset);
    uint32_t size = 0u;

    for (uint32_t pass = 0u; pass < 2u; pass++) {
        for (uint32_t j = 0u; j < n_bindings; j++) {
            const uint32_t al = nvmtl_gfx11_set0_desc_align(sorted[j].kind);
            const uint32_t sz = nvmtl_gfx11_set0_desc_size(sorted[j].kind);
            if ((pass == 0u && al != first_align) || (pass == 1u && al == first_align))
                continue;
            size = align_up_u32(size, al);
            offset[j] = size;
            size += sz;
        }
    }

    const uint32_t aligned_bytes = align_up_u32(size, NVMTL_PM4_SET0_TABLE_ALIGN);
    if (aligned_bytes == 0u || aligned_bytes > NVMTL_SET0_MIXED_MAX_BYTES)
        return NVMTL_PM4_ERR_OVERFLOW;

    out->n_entries = n_bindings;
    out->raw_size = size;
    out->table_bytes = aligned_bytes;
    for (uint32_t j = 0u; j < n_bindings; j++) {
        out->entries[j].binding = sorted[j].binding;
        out->entries[j].kind = sorted[j].kind;
        out->entries[j].offset = offset[j];
        out->entries[j].size = nvmtl_gfx11_set0_desc_size(sorted[j].kind);
    }
    return NVMTL_PM4_OK;
}

const nvmtl_set0_layout_entry *nvmtl_gfx11_set0_layout_find(const nvmtl_set0_mixed_layout *layout,
                                                            uint32_t binding)
{
    if (!layout) return NULL;
    for (uint32_t i = 0u; i < layout->n_entries && i < NVMTL_SET0_MIXED_MAX_ENTRIES; i++) {
        if (layout->entries[i].binding == binding) return &layout->entries[i];
    }
    return NULL;
}

nvmtl_pm4_status nvmtl_pm4_write_set0_mixed_table(const nvmtl_pm4_set0_mixed_table *t,
                                                  void *storage,
                                                  size_t capacity_bytes,
                                                  nvmtl_set0_mixed_layout *out_layout)
{
    if (!t || !storage) return NVMTL_PM4_ERR_ARG;
    if (t->n_entries == 0u || t->n_entries > NVMTL_SET0_MIXED_MAX_ENTRIES) return NVMTL_PM4_ERR_ARG;

    if (t->ptr_sgprs == 1u) {
        if ((uint32_t)(t->table_va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) return NVMTL_PM4_ERR_ARG;
    } else if (t->ptr_sgprs == 2u) {
        if (!t->table_va) return NVMTL_PM4_ERR_ARG;
    } else {
        return NVMTL_PM4_ERR_ARG;
    }
    if ((t->table_va & (NVMTL_PM4_SET0_TABLE_ALIGN - 1u)) != 0u) return NVMTL_PM4_ERR_ARG;

    nvmtl_set0_layout_binding lb[NVMTL_SET0_MIXED_MAX_ENTRIES];
    for (uint32_t i = 0u; i < t->n_entries; i++) {
        lb[i].binding = t->entries[i].binding;
        lb[i].kind = t->entries[i].kind;
    }
    nvmtl_set0_mixed_layout layout;
    nvmtl_pm4_status st = nvmtl_gfx11_set0_compute_layout(lb, t->n_entries, &layout);
    if (st != NVMTL_PM4_OK) return st;

    if (capacity_bytes < layout.table_bytes) return NVMTL_PM4_ERR_OVERFLOW;

    /* Materialize into a staging buffer first so any descriptor refusal leaves `storage` completely untouched. */
    uint8_t staging[NVMTL_SET0_MIXED_MAX_BYTES];
    memset(staging, 0, layout.table_bytes);

    for (uint32_t i = 0u; i < t->n_entries; i++) {
        const nvmtl_pm4_set0_mixed_entry *e = &t->entries[i];
        const nvmtl_set0_layout_entry *le = nvmtl_gfx11_set0_layout_find(&layout, e->binding);
        if (!le || le->kind != e->kind || le->offset + le->size > layout.table_bytes)
            return NVMTL_PM4_ERR_ARG;
        if (!e->bound) continue;

        if (e->kind == NVMTL_SET0_DESC_STORAGE_BUFFER) {
            uint32_t vdesc[4];
            nvmtl_pm4_buf_desc bd = e->u.buf;
            if (!bd.stride_bytes) bd.stride_bytes = 4u;
            st = nvmtl_pm4_write_gfx11_buf_desc(&bd, vdesc);
            if (st != NVMTL_PM4_OK) return st;
            memcpy(staging + le->offset, vdesc, sizeof vdesc);
        } else if (e->kind == NVMTL_SET0_DESC_SAMPLED_IMAGE || e->kind == NVMTL_SET0_DESC_STORAGE_IMAGE) {
            uint32_t tdesc[8];
            st = nvmtl_pm4_write_gfx11_tex2d_linear(&e->u.tex, tdesc);
            if (st != NVMTL_PM4_OK) return st;
            memcpy(staging + le->offset, tdesc, sizeof tdesc);
        } else if (e->kind == NVMTL_SET0_DESC_SAMPLED_IMAGE_ARRAY) {
            uint32_t tdesc[8];
            st = nvmtl_pm4_write_gfx11_tex2d_array_linear(&e->u.tex_array, tdesc);
            if (st != NVMTL_PM4_OK) return st;
            memcpy(staging + le->offset, tdesc, sizeof tdesc);
        } else if (e->kind == NVMTL_SET0_DESC_STORAGE_IMAGE_ARRAY) {
            uint32_t tdesc[8];
            st = nvmtl_pm4_write_gfx11_uav_tex_srd(&e->u.uav, tdesc, NULL);
            if (st != NVMTL_PM4_OK) return st;
            memcpy(staging + le->offset, tdesc, sizeof tdesc);
        } else if (e->kind == NVMTL_SET0_DESC_SAMPLER) {
            uint32_t sdesc[4];
            st = nvmtl_pm4_write_gfx11_sampler(&e->u.samp, sdesc);
            if (st != NVMTL_PM4_OK) return st;
            memcpy(staging + le->offset, sdesc, sizeof sdesc);
        } else {
            return NVMTL_PM4_ERR_ARG;
        }
    }

    memcpy(storage, staging, layout.table_bytes);
    if (out_layout) *out_layout = layout;
    return NVMTL_PM4_OK;
}
