/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_blit.c - Item 187 (P8-2): Standalone Native Metal Blit, Texture
 * Copy & Mipmap Engine (GFX11 MEC, zero Vulkan/RADV/ObjC/IOKit dependencies).
 *
 * Offline foundation only. Zero dynamic allocation, zero locks, zero device or
 * GPU submissions. See nvmtl_native_blit.h for the full ABI contract,
 * descriptor layout, verifier rules, and reference evaluator semantics.
 *
 * GFX11 invariants pinned at compile time below match NullArc's hardware-
 * validated MEC conventions (nvmtl_pm4_compute.h / nvmtl_pm4_gfx11_blit.h):
 *   - PKT3(PKT3_DMA_DATA=0x50, count=5, pred=0) == 0xC0055000 (7 dwords total)
 *   - MEC word 1 L2 copy     == 0x60300000 (DST_SEL=3 L2, SRC_SEL=3 L2)
 *   - MEC word 1 L2 fill     == 0x40300000 (DST_SEL=3 L2, SRC_SEL=2 DATA)
 *   - MEC word 1 bit 31 is reserved (PFP/ME CP_SYNC); never set on MEC
 *   - GFX11 max chunk        == 32767 & ~31 == 32736 bytes (<= (1<<21)-4)
 *   - MEC ACQUIRE_MEM        == 0xC0065800, dwords: [0, 0xFFFFFFFF, 0xFF, 0, 0, 0x0A, GCR]
 *   - CS_PARTIAL_FLUSH       == 0xC0004600, 0x00000407 (2 dwords)
 *   - GCR_CNTL full compute  == 0xC381; full with GLM metadata == 0xC3B1
 *   - PKT3_SET_SH_REG NUM_THREAD (payload 4) | shader bit == 0xC0037602
 *   - PKT3_SET_SH_REG USER_DATA_0..15 (payload 17) | shader bit == 0xC0107602
 *   - PKT3_DISPATCH_DIRECT (payload 4) | shader bit == 0xC0031502
 *   - DISPATCH initiator (Wave32) == CS_EN | FORCE_START_AT_000 | ORDER_MODE | CS_W32_EN == 0x8045
 */
#include "nvmtl_native_blit.h"

#include <limits.h>
#include <math.h>
#include <string.h>

/* ---- Compile-time proofs against GFX11 MEC packet definitions -------------- */

#define NBLIT_STATIC_ASSERT(cond, name) typedef char nvmtl_nblit_assert_##name[(cond) ? 1 : -1]

NBLIT_STATIC_ASSERT(NVMTL_NBLIT_PKT3_DMA_DATA_HEADER == 0xC0055000u, dma_data_header);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_DMA_DATA_DWORDS == 7u, dma_data_dwords);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_DMA_W1_MEC_COPY_L2 == 0x60300000u, dma_w1_copy_l2);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_DMA_W1_MEC_FILL_L2 == 0x40300000u, dma_w1_fill_l2);
NBLIT_STATIC_ASSERT((NVMTL_NBLIT_DMA_W1_MEC_COPY_L2 & NVMTL_NBLIT_DMA_W1_PFP_CP_SYNC_BIT) == 0u, copy_no_cp_sync);
NBLIT_STATIC_ASSERT((NVMTL_NBLIT_DMA_W1_MEC_FILL_L2 & NVMTL_NBLIT_DMA_W1_PFP_CP_SYNC_BIT) == 0u, fill_no_cp_sync);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_DMA_W1_MEC_VALID_MASK == 0x66306000u, dma_w1_valid_mask);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_DMA_W6_ALLOWED_MASK == 0x43FFFFFFu, dma_w6_allowed);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_DMA_W6_FORBIDDEN_MASK == 0xBC000000u, dma_w6_forbidden);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES == 32736u, dma_max_chunk_32736);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES <= NVMTL_NBLIT_DMA_TRANSFER_LIMIT_BYTES, dma_chunk_le_2m_minus_4);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES <= NVMTL_NBLIT_DMA_W6_BYTE_COUNT_MASK, dma_chunk_le_26b_mask);
NBLIT_STATIC_ASSERT((NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES % NVMTL_NBLIT_DMA_FILL_ALIGN) == 0u, dma_chunk_4b_aligned);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH == 0xC0004600u, event_write_header);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_EVENT_WRITE_CS_PARTIAL_FLUSH == 0x00000407u, event_write_payload);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_PKT3_ACQUIRE_MEM_HEADER == 0xC0065800u, acquire_header);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_GCR_L0_L1_INV == 0x00000380u, gcr_l0_l1);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_GCR_FULL_COMPUTE == 0x0000C381u, gcr_full_compute);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_GCR_FULL_WITH_GLM == 0x0000C3B1u, gcr_full_glm);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_PKT3_SET_SH_REG_SINGLE_HEADER == 0xC0017602u, set_sh_single_header);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_PKT3_SET_SH_REG_NUM_THREAD_HEADER == 0xC0037602u, set_sh_num_thread_header);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_PKT3_SET_SH_REG_USER_DATA_HEADER == 0xC0107602u, set_sh_user_data_header);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_PKT3_DISPATCH_DIRECT_HEADER == 0xC0031502u, dispatch_direct_header);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_DISPATCH_INITIATOR_COMPUTE == 0x00008045u, dispatch_initiator_w32);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_COMPUTE_DISPATCH_DWORDS == 28u, compute_dispatch_dwords);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_BARRIER_PAIR_DWORDS == 10u, barrier_pair_dwords);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_SH_REG_COMPUTE_NUM_THREAD_X == 0x207u, sh_reg_thread_x);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_SH_REG_COMPUTE_USER_DATA_0 == 0x240u, sh_reg_user_data);
NBLIT_STATIC_ASSERT(NVMTL_NBLIT_TEX_TILED_ALIGN == 65536u, tiled_align_64k);
NBLIT_STATIC_ASSERT((NVMTL_NBLIT_THREAD_GROUP_X *
                     NVMTL_NBLIT_THREAD_GROUP_Y *
                     NVMTL_NBLIT_THREAD_GROUP_Z) <= NVMTL_NBLIT_THREAD_GROUP_MAX,
                    thread_group_fits);

/* ---- Small Arithmetic Helpers --------------------------------------------- */

static int add_u64_checked(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a > UINT64_MAX - b) return 0;
    if (out) *out = a + b;
    return 1;
}

static int mul_u64_checked(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a != 0 && b > UINT64_MAX / a) return 0;
    if (out) *out = a * b;
    return 1;
}

static uint64_t align_up_u64_sat(uint64_t v, uint64_t align, int *ok)
{
    /* align must be a non-zero power of two. Returns UINT64_MAX on overflow. */
    if (!align || (align & (align - 1u)) != 0u) {
        if (ok) *ok = 0;
        return UINT64_MAX;
    }
    if (v > UINT64_MAX - (align - 1u)) {
        if (ok) *ok = 0;
        return UINT64_MAX;
    }
    if (ok) *ok = 1;
    return (v + (align - 1u)) & ~(align - 1u);
}

static uint32_t ceil_div_u32(uint32_t a, uint32_t b)
{
    return (a / b) + ((a % b) != 0u ? 1u : 0u);
}

static uint32_t dim_at_level(uint32_t base, uint32_t level)
{
    if (level >= 32u) return 1u;
    const uint32_t v = base >> level;
    return v ? v : 1u;
}

static uint32_t max_mip_levels_for(uint32_t w, uint32_t h)
{
    uint32_t m = (w > h) ? w : h;
    uint32_t lg = 0u;
    while (m > 1u) {
        m >>= 1;
        lg++;
    }
    return lg + 1u;
}

static int ranges_overlap_u64(uint64_t a_va, uint64_t a_size, uint64_t b_va, uint64_t b_size)
{
    if (a_size == 0u || b_size == 0u) return 0;
    if (a_va > UINT64_MAX - a_size || b_va > UINT64_MAX - b_size) return 1;
    const uint64_t a_end = a_va + a_size;
    const uint64_t b_end = b_va + b_size;
    return (a_va < b_end && b_va < a_end) ? 1 : 0;
}

/* ---- Status Names --------------------------------------------------------- */

const char *nvmtl_nblit_status_name(nvmtl_native_blit_status status)
{
    switch (status) {
    case NVMTL_NBLIT_OK:                  return "ok";
    case NVMTL_NBLIT_ERR_ARG:             return "bad argument";
    case NVMTL_NBLIT_ERR_ZERO_LENGTH:     return "zero length";
    case NVMTL_NBLIT_ERR_OOB:             return "out of bounds";
    case NVMTL_NBLIT_ERR_OVERFLOW:        return "arithmetic overflow";
    case NVMTL_NBLIT_ERR_ALIGN:           return "alignment violation";
    case NVMTL_NBLIT_ERR_PITCH:           return "pitch validation failure";
    case NVMTL_NBLIT_ERR_OVERLAP:         return "overlap or alias hazard";
    case NVMTL_NBLIT_ERR_FORMAT:          return "unsupported format";
    case NVMTL_NBLIT_ERR_FORMAT_MISMATCH: return "incompatible texture formats";
    case NVMTL_NBLIT_ERR_MIPMAP:          return "invalid mipmap configuration";
    case NVMTL_NBLIT_ERR_SAMPLE_COUNT:    return "multisampled or mismatched sample count";
    case NVMTL_NBLIT_ERR_TYPE:            return "unsupported texture type";
    case NVMTL_NBLIT_ERR_IB_OVERFLOW:     return "IB capacity too small";
    case NVMTL_NBLIT_ERR_INVALID_IB:      return "invalid GFX11 MEC blit IB";
    case NVMTL_NBLIT_ERR_UNSUPPORTED_OP:  return "unsupported operation (needs compute shader)";
    }
    return "unknown";
}

/* ---- Pixel Format Metadata ------------------------------------------------ */

static const nvmtl_native_blit_format_info k_nblit_formats[NVMTL_NBLIT_FMT_COUNT] = {
    [NVMTL_NBLIT_FMT_INVALID] = {
        "invalid", 0u, 1u, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, NVMTL_NBLIT_COPY_CLASS_NONE, 0u, 0u, 0u
    },
    [NVMTL_NBLIT_FMT_R8_UNORM] = {
        "R8Unorm", 1u, 1u, 1u, 1u, 1u, 0u, 0u, 0u, 0u, 0u, 1u,
        NVMTL_NBLIT_COPY_CLASS_R8, NVMTL_NBLIT_GFX11_FMT_8_UNORM, 0u, 0u
    },
    [NVMTL_NBLIT_FMT_RG8_UNORM] = {
        "RG8Unorm", 2u, 1u, 1u, 2u, 2u, 0u, 0u, 0u, 0u, 0u, 1u,
        NVMTL_NBLIT_COPY_CLASS_RG8, NVMTL_NBLIT_GFX11_FMT_8_8_UNORM, 0u, 0u
    },
    [NVMTL_NBLIT_FMT_RGBA8_UNORM] = {
        "RGBA8Unorm", 4u, 1u, 1u, 4u, 4u, 0u, 0u, 0u, 0u, 0u, 1u,
        NVMTL_NBLIT_COPY_CLASS_RGBA8, NVMTL_NBLIT_GFX11_FMT_8_8_8_8_UNORM, 0u, 0u
    },
    [NVMTL_NBLIT_FMT_RGBA8_UNORM_SRGB] = {
        "RGBA8Unorm_sRGB", 4u, 1u, 1u, 4u, 4u, 0u, 1u, 0u, 0u, 0u, 1u,
        NVMTL_NBLIT_COPY_CLASS_RGBA8, NVMTL_NBLIT_GFX11_FMT_8_8_8_8_SRGB, 0u, 0u
    },
    [NVMTL_NBLIT_FMT_BGRA8_UNORM] = {
        "BGRA8Unorm", 4u, 1u, 1u, 4u, 4u, 0u, 0u, 0u, 0u, 0u, 1u,
        NVMTL_NBLIT_COPY_CLASS_RGBA8, NVMTL_NBLIT_GFX11_FMT_8_8_8_8_UNORM, 4u, 1u
    },
    [NVMTL_NBLIT_FMT_BGRA8_UNORM_SRGB] = {
        "BGRA8Unorm_sRGB", 4u, 1u, 1u, 4u, 4u, 0u, 1u, 0u, 0u, 0u, 1u,
        NVMTL_NBLIT_COPY_CLASS_RGBA8, NVMTL_NBLIT_GFX11_FMT_8_8_8_8_SRGB, 4u, 1u
    },
    [NVMTL_NBLIT_FMT_RGBA16_FLOAT] = {
        "RGBA16Float", 8u, 1u, 1u, 8u, 8u, 0u, 0u, 0u, 0u, 1u, 1u,
        NVMTL_NBLIT_COPY_CLASS_RGBA16F, NVMTL_NBLIT_GFX11_FMT_16_16_16_16_FLOAT, 0u, 0u
    },
    [NVMTL_NBLIT_FMT_RGBA32_FLOAT] = {
        "RGBA32Float", 16u, 1u, 1u, 16u, 16u, 0u, 0u, 0u, 0u, 1u, 1u,
        NVMTL_NBLIT_COPY_CLASS_RGBA32F, NVMTL_NBLIT_GFX11_FMT_32_32_32_32_FLOAT, 0u, 0u
    },
    [NVMTL_NBLIT_FMT_R32_UINT] = {
        "R32Uint", 4u, 1u, 1u, 4u, 4u, 0u, 0u, 0u, 1u, 0u, 0u,
        NVMTL_NBLIT_COPY_CLASS_R32_UINT, NVMTL_NBLIT_GFX11_FMT_32_UINT, 0u, 0u
    },
    [NVMTL_NBLIT_FMT_R32_FLOAT] = {
        "R32Float", 4u, 1u, 1u, 4u, 4u, 0u, 0u, 0u, 0u, 1u, 1u,
        NVMTL_NBLIT_COPY_CLASS_R32_FLOAT, NVMTL_NBLIT_GFX11_FMT_32_FLOAT, 0u, 0u
    },
    [NVMTL_NBLIT_FMT_D32_FLOAT] = {
        "D32Float", 4u, 1u, 1u, 4u, 4u, 0u, 0u, 1u, 0u, 1u, 0u,
        NVMTL_NBLIT_COPY_CLASS_D32_FLOAT, NVMTL_NBLIT_GFX11_FMT_32_FLOAT, 0u, 0u
    },
    [NVMTL_NBLIT_FMT_BC1_RGBA_UNORM] = {
        "BC1_RGBA", 0u, 4u, 4u, 8u, 8u, 1u, 0u, 0u, 0u, 0u, 0u,
        NVMTL_NBLIT_COPY_CLASS_BC1, NVMTL_NBLIT_GFX11_FMT_BC1_UNORM, 0u, 0u
    },
    [NVMTL_NBLIT_FMT_BC3_RGBA_UNORM] = {
        "BC3_RGBA", 0u, 4u, 4u, 16u, 16u, 1u, 0u, 0u, 0u, 0u, 0u,
        NVMTL_NBLIT_COPY_CLASS_BC3, NVMTL_NBLIT_GFX11_FMT_BC3_UNORM, 0u, 0u
    },
    [NVMTL_NBLIT_FMT_BC7_RGBA_UNORM] = {
        "BC7_RGBA", 0u, 4u, 4u, 16u, 16u, 1u, 0u, 0u, 0u, 0u, 0u,
        NVMTL_NBLIT_COPY_CLASS_BC7, NVMTL_NBLIT_GFX11_FMT_BC7_UNORM, 0u, 0u
    },
};

const nvmtl_native_blit_format_info *nvmtl_nblit_format_info(nvmtl_native_blit_format format)
{
    if (format <= NVMTL_NBLIT_FMT_INVALID || format >= NVMTL_NBLIT_FMT_COUNT) return NULL;
    const nvmtl_native_blit_format_info *fi = &k_nblit_formats[format];
    if (fi->bytes_per_block == 0u || fi->copy_class == NVMTL_NBLIT_COPY_CLASS_NONE) return NULL;
    return fi;
}

int nvmtl_nblit_formats_copy_compatible(nvmtl_native_blit_format src,
                                        nvmtl_native_blit_format dst)
{
    const nvmtl_native_blit_format_info *s = nvmtl_nblit_format_info(src);
    const nvmtl_native_blit_format_info *d = nvmtl_nblit_format_info(dst);
    if (!s || !d) return 0;
    return (s->copy_class == d->copy_class) ? 1 : 0;
}

/* ---- Texture Validation & Layout ------------------------------------------ */

static nvmtl_native_blit_status texture_validate_basic(const nvmtl_native_blit_texture *tex)
{
    if (!tex) return NVMTL_NBLIT_ERR_ARG;

    if (tex->format <= NVMTL_NBLIT_FMT_INVALID || tex->format >= NVMTL_NBLIT_FMT_COUNT)
        return NVMTL_NBLIT_ERR_FORMAT;
    const nvmtl_native_blit_format_info *fi = nvmtl_nblit_format_info(tex->format);
    if (!fi) return NVMTL_NBLIT_ERR_FORMAT;

    if (tex->type == NVMTL_NBLIT_TEX_TYPE_2D_MS) return NVMTL_NBLIT_ERR_SAMPLE_COUNT;
    if (tex->type != NVMTL_NBLIT_TEX_TYPE_2D && tex->type != NVMTL_NBLIT_TEX_TYPE_2D_ARRAY)
        return NVMTL_NBLIT_ERR_TYPE;

    if (tex->sample_count == 0u) return NVMTL_NBLIT_ERR_ARG;
    if (tex->sample_count != 1u) return NVMTL_NBLIT_ERR_SAMPLE_COUNT;
    if (tex->depth != 1u) return NVMTL_NBLIT_ERR_TYPE;

    if (tex->width == 0u || tex->height == 0u) return NVMTL_NBLIT_ERR_ARG;
    if (tex->width > NVMTL_NBLIT_TEX_MAX_DIM || tex->height > NVMTL_NBLIT_TEX_MAX_DIM)
        return NVMTL_NBLIT_ERR_ARG;

    if (tex->type == NVMTL_NBLIT_TEX_TYPE_2D) {
        if (tex->array_length != 1u) return NVMTL_NBLIT_ERR_ARG;
    } else {
        if (tex->array_length == 0u || tex->array_length > NVMTL_NBLIT_TEX_MAX_ARRAY_SLICES)
            return NVMTL_NBLIT_ERR_ARG;
    }

    if (tex->mip_levels == 0u) return NVMTL_NBLIT_ERR_MIPMAP;
    if (tex->mip_levels > NVMTL_NBLIT_TEX_MAX_MIP_LEVELS) return NVMTL_NBLIT_ERR_MIPMAP;
    if (tex->mip_levels > max_mip_levels_for(tex->width, tex->height)) return NVMTL_NBLIT_ERR_MIPMAP;

    if ((tex->flags & ~NVMTL_NBLIT_TEX_FLAGS_VALID_MASK) != 0u) return NVMTL_NBLIT_ERR_ARG;
    if (tex->sw_mode != NVMTL_NBLIT_SW_MODE_LINEAR && tex->sw_mode != NVMTL_NBLIT_SW_MODE_64KB_Z_X)
        return NVMTL_NBLIT_ERR_ARG;

    if (tex->gpu_va == 0u || tex->size_bytes == 0u) return NVMTL_NBLIT_ERR_ARG;
    if (tex->gpu_va > UINT64_MAX - tex->size_bytes) return NVMTL_NBLIT_ERR_OVERFLOW;

    const int is_ios = (tex->flags & NVMTL_BLIT_TEX_IOSURFACE) != 0u;

    if (!is_ios) {
        if (tex->plane != 0u) return NVMTL_NBLIT_ERR_ARG;
    } else {
        if (tex->sw_mode != NVMTL_NBLIT_SW_MODE_LINEAR) return NVMTL_NBLIT_ERR_ARG;
        if (tex->plane >= NVMTL_NBLIT_IOSURFACE_MAX_PLANES) return NVMTL_NBLIT_ERR_ARG;
        if (tex->surface_id == 0u) return NVMTL_NBLIT_ERR_ARG;
        if (tex->bytes_per_row == 0u) return NVMTL_NBLIT_ERR_PITCH;
        if ((tex->array_length > 1u || tex->mip_levels > 1u) && tex->bytes_per_image == 0u)
            return NVMTL_NBLIT_ERR_PITCH;
    }

    if (tex->sw_mode == NVMTL_NBLIT_SW_MODE_64KB_Z_X) {
        if ((tex->gpu_va % NVMTL_NBLIT_TEX_TILED_ALIGN) != 0u) return NVMTL_NBLIT_ERR_ALIGN;
        if (tex->bytes_per_row != 0u) return NVMTL_NBLIT_ERR_PITCH;
        if (tex->bytes_per_image != 0u &&
            (tex->bytes_per_image % NVMTL_NBLIT_TEX_TILED_ALIGN) != 0u)
            return NVMTL_NBLIT_ERR_PITCH;
    } else {
        const uint32_t va_align = is_ios ? NVMTL_NBLIT_IOSURFACE_ALIGN : NVMTL_NBLIT_TEX_LINEAR_ALIGN;
        if ((tex->gpu_va % va_align) != 0u) return NVMTL_NBLIT_ERR_ALIGN;

        const uint32_t pitch_align = is_ios ? NVMTL_NBLIT_IOSURFACE_PITCH_ALIGN : NVMTL_NBLIT_TEX_PITCH_ALIGN;
        const uint32_t slice_align = is_ios ? NVMTL_NBLIT_IOSURFACE_ALIGN : NVMTL_NBLIT_TEX_LINEAR_ALIGN;

        const uint32_t bx0 = ceil_div_u32(tex->width, fi->block_width);
        const uint64_t row_bytes0 = (uint64_t)bx0 * (uint64_t)fi->bytes_per_block;
        if (tex->bytes_per_row != 0u) {
            if ((uint64_t)tex->bytes_per_row < row_bytes0) return NVMTL_NBLIT_ERR_PITCH;
            if ((tex->bytes_per_row % pitch_align) != 0u) return NVMTL_NBLIT_ERR_PITCH;
            if ((tex->bytes_per_row % fi->bytes_per_block) != 0u) return NVMTL_NBLIT_ERR_PITCH;
        } else {
            int ok = 0;
            const uint64_t ap = align_up_u64_sat(row_bytes0, NVMTL_NBLIT_TEX_PITCH_ALIGN, &ok);
            if (!ok || ap == 0u || ap > UINT32_MAX) return NVMTL_NBLIT_ERR_OVERFLOW;
        }
        if (tex->bytes_per_image != 0u && (tex->bytes_per_image % slice_align) != 0u)
            return NVMTL_NBLIT_ERR_PITCH;
    }

    return NVMTL_NBLIT_OK;
}

static nvmtl_native_blit_status texture_layout_compute(const nvmtl_native_blit_texture *tex,
                                                       uint32_t slice, uint32_t level,
                                                       nvmtl_native_blit_tex_layout *out)
{
    if (!out) return NVMTL_NBLIT_ERR_ARG;
    nvmtl_native_blit_status st = texture_validate_basic(tex);
    if (st != NVMTL_NBLIT_OK) return st;
    if (slice >= tex->array_length || level >= tex->mip_levels) return NVMTL_NBLIT_ERR_OOB;

    const nvmtl_native_blit_format_info *fi = nvmtl_nblit_format_info(tex->format);
    if (!fi) return NVMTL_NBLIT_ERR_FORMAT;

    const int tiled = (tex->sw_mode == NVMTL_NBLIT_SW_MODE_64KB_Z_X);
    const int is_ios = (tex->flags & NVMTL_BLIT_TEX_IOSURFACE) != 0u;
    const uint64_t level_align = tiled ? (uint64_t)NVMTL_NBLIT_TEX_TILED_ALIGN
                                       : (uint64_t)NVMTL_NBLIT_TEX_LINEAR_ALIGN;

    uint32_t base_pitch = 0u;
    if (!tiled) {
        if (tex->bytes_per_row != 0u) {
            base_pitch = tex->bytes_per_row;
        } else {
            const uint32_t bx0 = ceil_div_u32(tex->width, fi->block_width);
            const uint64_t row_bytes0 = (uint64_t)bx0 * (uint64_t)fi->bytes_per_block;
            int ok = 0;
            const uint64_t ap = align_up_u64_sat(row_bytes0, NVMTL_NBLIT_TEX_PITCH_ALIGN, &ok);
            if (!ok || ap == 0u || ap > UINT32_MAX) return NVMTL_NBLIT_ERR_OVERFLOW;
            base_pitch = (uint32_t)ap;
        }
    }

    nvmtl_native_blit_tex_layout lay;
    memset(&lay, 0, sizeof lay);

    uint64_t offset = 0u;
    uint64_t chain_size = 0u;
    int have_target = 0;

    for (uint32_t k = 0u; k < tex->mip_levels; k++) {
        const uint32_t w = dim_at_level(tex->width, k);
        const uint32_t h = dim_at_level(tex->height, k);
        const uint32_t bx = ceil_div_u32(w, fi->block_width);
        const uint32_t by = ceil_div_u32(h, fi->block_height);
        const uint64_t rb64 = (uint64_t)bx * (uint64_t)fi->bytes_per_block;
        if (rb64 == 0u || rb64 > UINT32_MAX) return NVMTL_NBLIT_ERR_OVERFLOW;
        const uint32_t row_bytes = (uint32_t)rb64;

        uint32_t pitch = 0u;
        if (tiled) {
            int ok = 0;
            const uint64_t p = align_up_u64_sat(rb64, NVMTL_NBLIT_TEX_PITCH_ALIGN, &ok);
            if (!ok || p == 0u || p > UINT32_MAX) return NVMTL_NBLIT_ERR_OVERFLOW;
            pitch = (uint32_t)p;
        } else {
            pitch = base_pitch;
            if (row_bytes > pitch) return NVMTL_NBLIT_ERR_PITCH;
        }

        uint64_t lsize = 0u;
        if (!mul_u64_checked((uint64_t)pitch, (uint64_t)by, &lsize)) return NVMTL_NBLIT_ERR_OVERFLOW;
        int ok = 0;
        const uint64_t slot = align_up_u64_sat(lsize, level_align, &ok);
        if (!ok || slot == 0u) return NVMTL_NBLIT_ERR_OVERFLOW;

        if (k == level) {
            lay.width = w;
            lay.height = h;
            lay.block_width = fi->block_width;
            lay.block_height = fi->block_height;
            lay.bytes_per_block = fi->bytes_per_block;
            lay.blocks_x = bx;
            lay.blocks_y = by;
            lay.row_bytes = row_bytes;
            lay.row_pitch = pitch;
            lay.level_offset = offset;
            lay.level_size = lsize;
            lay.level_slot_size = slot;
            have_target = 1;
        }

        if (!add_u64_checked(offset, slot, &chain_size)) return NVMTL_NBLIT_ERR_OVERFLOW;
        offset = chain_size;
    }

    if (!have_target) return NVMTL_NBLIT_ERR_OOB;
    lay.chain_size = chain_size;

    uint64_t slice_stride = 0u;
    if (tex->bytes_per_image != 0u) {
        slice_stride = (uint64_t)tex->bytes_per_image;
        if (slice_stride < chain_size) return NVMTL_NBLIT_ERR_PITCH;
    } else {
        slice_stride = chain_size;
    }

    uint64_t total = 0u;
    if (!mul_u64_checked(slice_stride, (uint64_t)tex->array_length, &total))
        return NVMTL_NBLIT_ERR_OVERFLOW;
    if (total == 0u || total > tex->size_bytes) return NVMTL_NBLIT_ERR_OOB;

    uint64_t slice_offset = 0u;
    if (!mul_u64_checked((uint64_t)slice, slice_stride, &slice_offset))
        return NVMTL_NBLIT_ERR_OVERFLOW;
    uint64_t level_rel = 0u;
    if (!add_u64_checked(slice_offset, lay.level_offset, &level_rel))
        return NVMTL_NBLIT_ERR_OVERFLOW;
    uint64_t gpu_va = 0u;
    if (!add_u64_checked(tex->gpu_va, level_rel, &gpu_va))
        return NVMTL_NBLIT_ERR_OVERFLOW;

    lay.slice_stride = slice_stride;
    lay.slice_offset = slice_offset;
    lay.gpu_va = gpu_va;
    lay.total_size = total;
    lay.sw_mode = tex->sw_mode;
    lay.is_tiled = tiled ? 1u : 0u;

    /* Suppress unused warning for is_ios (kept for clarity/auditing). */
    (void)is_ios;
    *out = lay;
    return NVMTL_NBLIT_OK;
}

nvmtl_native_blit_status nvmtl_nblit_texture_layout_get(const nvmtl_native_blit_texture *tex,
                                                        uint32_t slice, uint32_t level,
                                                        nvmtl_native_blit_tex_layout *out_layout)
{
    if (!out_layout) return NVMTL_NBLIT_ERR_ARG;
    return texture_layout_compute(tex, slice, level, out_layout);
}

/* ---- Rect / Buffer Plan Validation ---------------------------------------- */

typedef struct {
    uint32_t blocks_x;        /* rect width in pixels/blocks */
    uint32_t blocks_y;        /* rect height in pixels/block rows */
    uint32_t x_blocks;        /* rect origin x in block units */
    uint32_t y_blocks;        /* rect origin y in block units */
    uint32_t bytes_per_block;
    uint32_t rect_row_bytes;  /* blocks_x * bytes_per_block */
    uint64_t rect_logical_bytes; /* rect_row_bytes * blocks_y */
    uint64_t rect_tex_offset; /* byte offset relative to texture base (slice+level+origin) */
} nvmtl_nblit_tex_rect_plan;

static nvmtl_native_blit_status validate_tex_rect(const nvmtl_native_blit_texture *tex,
                                                  const nvmtl_native_blit_tex_layout *lay,
                                                  uint32_t x, uint32_t y, uint32_t z,
                                                  uint32_t w, uint32_t h, uint32_t d,
                                                  nvmtl_nblit_tex_rect_plan *out)
{
    if (!tex || !lay || !out) return NVMTL_NBLIT_ERR_ARG;
    if (w == 0u || h == 0u || d == 0u) return NVMTL_NBLIT_ERR_ZERO_LENGTH;
    if (d != 1u) return NVMTL_NBLIT_ERR_TYPE;
    if (z != 0u) return NVMTL_NBLIT_ERR_OOB;
    if (x >= lay->width || y >= lay->height) return NVMTL_NBLIT_ERR_OOB;
    if (w > lay->width - x || h > lay->height - y) return NVMTL_NBLIT_ERR_OOB;

    const nvmtl_native_blit_format_info *fi = nvmtl_nblit_format_info(tex->format);
    if (!fi) return NVMTL_NBLIT_ERR_FORMAT;

    if (fi->is_compressed) {
        if ((x % fi->block_width) != 0u || (y % fi->block_height) != 0u ||
            (w % fi->block_width) != 0u || (h % fi->block_height) != 0u)
            return NVMTL_NBLIT_ERR_ALIGN;
    }

    const uint32_t xb = x / fi->block_width;
    const uint32_t yb = y / fi->block_height;
    const uint32_t bw = w / fi->block_width;
    const uint32_t bh = h / fi->block_height;
    if (xb >= lay->blocks_x || yb >= lay->blocks_y) return NVMTL_NBLIT_ERR_OOB;
    if (bw == 0u || bh == 0u) return NVMTL_NBLIT_ERR_ZERO_LENGTH;
    if (bw > lay->blocks_x - xb || bh > lay->blocks_y - yb) return NVMTL_NBLIT_ERR_OOB;

    const uint64_t rr64 = (uint64_t)bw * (uint64_t)fi->bytes_per_block;
    if (rr64 == 0u || rr64 > UINT32_MAX) return NVMTL_NBLIT_ERR_OVERFLOW;

    uint64_t off = 0u;
    if (!mul_u64_checked((uint64_t)yb, (uint64_t)lay->row_pitch, &off))
        return NVMTL_NBLIT_ERR_OVERFLOW;
    const uint64_t xoff = (uint64_t)xb * (uint64_t)fi->bytes_per_block;
    if (!add_u64_checked(off, xoff, &off)) return NVMTL_NBLIT_ERR_OVERFLOW;

    /* Verify the touched bytes stay inside this level's slot. */
    uint64_t last_span = 0u;
    if (!mul_u64_checked((uint64_t)(bh - 1u), (uint64_t)lay->row_pitch, &last_span))
        return NVMTL_NBLIT_ERR_OVERFLOW;
    if (!add_u64_checked(last_span, rr64, &last_span)) return NVMTL_NBLIT_ERR_OVERFLOW;
    uint64_t end_rel = 0u;
    if (!add_u64_checked(off, last_span, &end_rel)) return NVMTL_NBLIT_ERR_OVERFLOW;
    if (end_rel > lay->level_size) return NVMTL_NBLIT_ERR_OOB;

    uint64_t base_rel = 0u;
    if (!add_u64_checked(lay->slice_offset, lay->level_offset, &base_rel))
        return NVMTL_NBLIT_ERR_OVERFLOW;
    uint64_t tex_off = 0u;
    if (!add_u64_checked(base_rel, off, &tex_off)) return NVMTL_NBLIT_ERR_OVERFLOW;

    uint64_t logical = 0u;
    if (!mul_u64_checked(rr64, (uint64_t)bh, &logical)) return NVMTL_NBLIT_ERR_OVERFLOW;

    out->blocks_x = bw;
    out->blocks_y = bh;
    out->x_blocks = xb;
    out->y_blocks = yb;
    out->bytes_per_block = fi->bytes_per_block;
    out->rect_row_bytes = (uint32_t)rr64;
    out->rect_logical_bytes = logical;
    out->rect_tex_offset = tex_off;
    return NVMTL_NBLIT_OK;
}

static nvmtl_native_blit_status validate_buffer_rect(const nvmtl_native_blit_buffer *buf,
                                                     uint64_t buf_offset,
                                                     uint64_t bytes_per_row,
                                                     uint64_t bytes_per_image,
                                                     uint32_t rect_row_bytes,
                                                     uint32_t blocks_y,
                                                     uint32_t bytes_per_block,
                                                     uint64_t *out_buf_va,
                                                     uint64_t *out_image_bytes)
{
    if (!buf || !out_buf_va || !out_image_bytes) return NVMTL_NBLIT_ERR_ARG;
    if (buf->gpu_va == 0u || buf->size_bytes == 0u) return NVMTL_NBLIT_ERR_ARG;
    if (buf->gpu_va > UINT64_MAX - buf->size_bytes) return NVMTL_NBLIT_ERR_OVERFLOW;
    if (rect_row_bytes == 0u || blocks_y == 0u || bytes_per_block == 0u)
        return NVMTL_NBLIT_ERR_ZERO_LENGTH;

    if (bytes_per_row < (uint64_t)rect_row_bytes) return NVMTL_NBLIT_ERR_PITCH;
    if ((bytes_per_row % (uint64_t)bytes_per_block) != 0u) return NVMTL_NBLIT_ERR_PITCH;

    uint64_t tail = 0u;
    if (!mul_u64_checked((uint64_t)(blocks_y - 1u), bytes_per_row, &tail))
        return NVMTL_NBLIT_ERR_OVERFLOW;
    uint64_t image_bytes = 0u;
    if (!add_u64_checked(tail, (uint64_t)rect_row_bytes, &image_bytes))
        return NVMTL_NBLIT_ERR_OVERFLOW;

    if (bytes_per_image != 0u && bytes_per_image < image_bytes)
        return NVMTL_NBLIT_ERR_PITCH;

    if (buf_offset > buf->size_bytes || image_bytes > buf->size_bytes - buf_offset)
        return NVMTL_NBLIT_ERR_OOB;

    uint64_t va = 0u;
    if (!add_u64_checked(buf->gpu_va, buf_offset, &va)) return NVMTL_NBLIT_ERR_OVERFLOW;
    if (va > UINT64_MAX - image_bytes) return NVMTL_NBLIT_ERR_OVERFLOW;

    *out_buf_va = va;
    *out_image_bytes = image_bytes;
    return NVMTL_NBLIT_OK;
}

static nvmtl_native_blit_status validate_buffer_desc(const nvmtl_native_blit_buffer *buf)
{
    if (!buf || buf->gpu_va == 0u || buf->size_bytes == 0u)
        return NVMTL_NBLIT_ERR_ARG;
    if (buf->gpu_va > UINT64_MAX - buf->size_bytes)
        return NVMTL_NBLIT_ERR_OVERFLOW;
    return NVMTL_NBLIT_OK;
}

/* ---- Texture-to-Texture Overlap / Alias Hazard Detection ------------------- */

typedef struct {
    uint64_t row_start;
    uint64_t row_bytes;
    uint64_t row_pitch;
    uint32_t rows;
} nvmtl_nblit_row_region;

static nvmtl_nblit_row_region make_row_region(const nvmtl_native_blit_tex_layout *lay,
                                              uint32_t x_blocks, uint32_t y_blocks,
                                              uint32_t blocks_x, uint32_t blocks_y)
{
    nvmtl_nblit_row_region r;
    const uint64_t yoff = (uint64_t)y_blocks * (uint64_t)lay->row_pitch;
    const uint64_t xoff = (uint64_t)x_blocks * (uint64_t)lay->bytes_per_block;
    r.row_start = lay->gpu_va + yoff + xoff;
    r.row_bytes = (uint64_t)blocks_x * (uint64_t)lay->bytes_per_block;
    r.row_pitch = (uint64_t)lay->row_pitch;
    r.rows = blocks_y;
    return r;
}

static int row_region_overlaps_interval(const nvmtl_nblit_row_region *r, uint64_t t0, uint64_t t1)
{
    uint64_t cur = r->row_start;
    for (uint32_t i = 0u; i < r->rows; i++) {
        const uint64_t end = cur + r->row_bytes;
        if (cur < t1 && t0 < end) return 1;
        cur += r->row_pitch;
    }
    return 0;
}

static int tex_regions_overlap(const nvmtl_native_blit_texture *st,
                               const nvmtl_native_blit_tex_layout *sl,
                               uint32_t sxb, uint32_t syb, uint32_t sbw, uint32_t sbh,
                               const nvmtl_native_blit_texture *dt,
                               const nvmtl_native_blit_tex_layout *dl,
                               uint32_t dxb, uint32_t dyb, uint32_t dbw, uint32_t dbh)
{
    const int st_tiled = (st->sw_mode == NVMTL_NBLIT_SW_MODE_64KB_Z_X);
    const int dt_tiled = (dt->sw_mode == NVMTL_NBLIT_SW_MODE_64KB_Z_X);

    if (st_tiled && dt_tiled) {
        return ranges_overlap_u64(sl->gpu_va, sl->level_slot_size,
                                  dl->gpu_va, dl->level_slot_size);
    }
    if (st_tiled) {
        const nvmtl_nblit_row_region dr = make_row_region(dl, dxb, dyb, dbw, dbh);
        const uint64_t t0 = sl->gpu_va;
        const uint64_t t1 = t0 + sl->level_slot_size;
        return row_region_overlaps_interval(&dr, t0, t1);
    }
    if (dt_tiled) {
        const nvmtl_nblit_row_region sr = make_row_region(sl, sxb, syb, sbw, sbh);
        const uint64_t t0 = dl->gpu_va;
        const uint64_t t1 = t0 + dl->level_slot_size;
        return row_region_overlaps_interval(&sr, t0, t1);
    }

    const nvmtl_nblit_row_region sr = make_row_region(sl, sxb, syb, sbw, sbh);
    const nvmtl_nblit_row_region dr = make_row_region(dl, dxb, dyb, dbw, dbh);
    uint32_t i = 0u, j = 0u;
    uint64_t s0 = sr.row_start;
    uint64_t d0 = dr.row_start;
    while (i < sr.rows && j < dr.rows) {
        const uint64_t s1 = s0 + sr.row_bytes;
        const uint64_t d1 = d0 + dr.row_bytes;
        if (s0 < d1 && d0 < s1) return 1;
        if (s1 <= d0) {
            i++;
            s0 += sr.row_pitch;
        } else {
            j++;
            d0 += dr.row_pitch;
        }
    }
    return 0;
}

/* ---- Descriptor Pack / Decode --------------------------------------------- */

static uint32_t pack_desc0(nvmtl_nblit_desc_op op, uint32_t src_fmt, uint32_t dst_fmt)
{
    return (NVMTL_NBLIT_DESC_MAGIC & 0xFFu) |
           ((NVMTL_NBLIT_DESC_VERSION & 0xFu) << 8) |
           (((uint32_t)op & 0xFu) << 12) |
           ((src_fmt & 0xFFu) << 16) |
           ((dst_fmt & 0xFFu) << 24);
}

static uint32_t pack_desc_dims(uint32_t width, uint32_t height, uint32_t srgb_linear)
{
    return (width & 0x7FFFu) | ((height & 0x7FFFu) << 15) |
           ((srgb_linear & 1u) << 30);
}

static uint32_t pack_desc_d2(uint32_t depth_or_array, uint32_t mip_levels,
                             uint32_t sample_count, uint32_t fill_value)
{
    return (depth_or_array & 0x7FFFu) | ((mip_levels & 0x1Fu) << 15) |
           ((sample_count & 0xFu) << 20) | ((fill_value & 0xFFu) << 24);
}

static uint32_t pack_desc_xy(uint32_t x, uint32_t y)
{
    return (x & 0x7FFFu) | ((y & 0x7FFFu) << 15);
}

static uint32_t pack_desc_levels(uint32_t src_level, uint32_t src_slice, uint32_t dst_level)
{
    return (src_level & 0x1Fu) | ((src_slice & 0x1FFFu) << 5) |
           ((dst_level & 0x1Fu) << 18);
}

static uint32_t pack_desc_flags(uint32_t src_sw, uint32_t dst_sw,
                                uint32_t src_plane, uint32_t dst_plane,
                                uint32_t src_ios, uint32_t dst_ios,
                                uint32_t srgb_linear, uint32_t unaligned_fill)
{
    return (src_sw & 0x1Fu) | ((dst_sw & 0x1Fu) << 5) |
           ((src_plane & 0x7u) << 10) | ((dst_plane & 0x7u) << 13) |
           ((src_ios & 1u) << 16) | ((dst_ios & 1u) << 17) |
           ((srgb_linear & 1u) << 18) | ((unaligned_fill & 1u) << 19);
}

nvmtl_native_blit_status nvmtl_nblit_decode_desc(const uint32_t dwords[16],
                                                 nvmtl_native_blit_desc *out_desc)
{
    if (!dwords || !out_desc) return NVMTL_NBLIT_ERR_ARG;

    nvmtl_native_blit_desc d;
    memset(&d, 0, sizeof d);

    const uint32_t d0 = dwords[0];
    d.magic = d0 & 0xFFu;
    d.version = (d0 >> 8) & 0xFu;
    const uint32_t op_raw = (d0 >> 12) & 0xFu;
    d.src_format = (d0 >> 16) & 0xFFu;
    d.dst_format = (d0 >> 24) & 0xFFu;
    if (d.magic != NVMTL_NBLIT_DESC_MAGIC || d.version != NVMTL_NBLIT_DESC_VERSION)
        return NVMTL_NBLIT_ERR_ARG;
    if (op_raw < (uint32_t)NVMTL_NBLIT_DESC_OP_FILL || op_raw > (uint32_t)NVMTL_NBLIT_DESC_OP_MIP_GEN)
        return NVMTL_NBLIT_ERR_ARG;
    d.op = (nvmtl_nblit_desc_op)op_raw;

    if (d.op == NVMTL_NBLIT_DESC_OP_FILL) {
        d.fill_length = (uint64_t)dwords[1] | ((uint64_t)dwords[2] << 32);
        d.width = dwords[1];
        d.height = dwords[2];
        d.fill_value = dwords[3] & 0xFFu;
    } else {
        d.width = dwords[1] & 0x7FFFu;
        d.height = (dwords[1] >> 15) & 0x7FFFu;
        d.srgb_linear = (dwords[1] >> 30) & 1u;
        d.depth = dwords[2] & 0x7FFFu;
        d.mip_levels = (dwords[2] >> 15) & 0x1Fu;
        d.sample_count = (dwords[2] >> 20) & 0xFu;
        d.src_x = dwords[3] & 0x7FFFu;
        d.src_y = (dwords[3] >> 15) & 0x7FFFu;
        d.dst_x = dwords[4] & 0x7FFFu;
        d.dst_y = (dwords[4] >> 15) & 0x7FFFu;
    }

    d.src_level = dwords[5] & 0x1Fu;
    d.src_slice = (dwords[5] >> 5) & 0x1FFFu;
    d.dst_level = (dwords[5] >> 18) & 0x1Fu;
    d.dst_slice = dwords[6] & 0x1FFFu;
    d.src_bytes_per_row = dwords[7];
    d.src_bytes_per_image = dwords[8];
    d.dst_bytes_per_row = dwords[9];
    d.dst_bytes_per_image = dwords[10];
    d.src_va = (uint64_t)dwords[11] | ((uint64_t)dwords[12] << 32);
    d.dst_va = (uint64_t)dwords[13] | ((uint64_t)dwords[14] << 32);
    const uint32_t f = dwords[15];
    d.src_sw_mode = f & 0x1Fu;
    d.dst_sw_mode = (f >> 5) & 0x1Fu;
    d.src_plane = (f >> 10) & 0x7u;
    d.dst_plane = (f >> 13) & 0x7u;
    d.src_iosurface = (f >> 16) & 1u;
    d.dst_iosurface = (f >> 17) & 1u;
    d.srgb_linear = (d.op == NVMTL_NBLIT_DESC_OP_FILL) ? 0u : ((dwords[1] >> 30) & 1u);
    d.unaligned_fill = (f >> 19) & 1u;

    *out_desc = d;
    return NVMTL_NBLIT_OK;
}

/* ---- Raw PM4 Packet Writers (caller pre-validates capacity) --------------- */

static size_t write_acquire_mem_raw(uint32_t *p, uint32_t gcr_cntl)
{
    p[0] = NVMTL_NBLIT_PKT3_ACQUIRE_MEM_HEADER; /* 0xC0065800 */
    p[1] = 0u;                                   /* MEC reserved */
    p[2] = NVMTL_NBLIT_MEC_ACQUIRE_COHER_SIZE;   /* 0xFFFFFFFF */
    p[3] = NVMTL_NBLIT_MEC_ACQUIRE_COHER_SIZE_HI;/* 0x000000FF */
    p[4] = 0u;
    p[5] = 0u;
    p[6] = NVMTL_NBLIT_MEC_ACQUIRE_POLL_INTERVAL;/* 0x0000000A */
    p[7] = gcr_cntl;
    return NVMTL_NBLIT_ACQUIRE_MEM_DWORDS;
}

static size_t write_cs_partial_flush_raw(uint32_t *p)
{
    p[0] = NVMTL_NBLIT_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH; /* 0xC0004600 */
    p[1] = NVMTL_NBLIT_EVENT_WRITE_CS_PARTIAL_FLUSH;      /* 0x00000407 */
    return NVMTL_NBLIT_EVENT_WRITE_DWORDS;
}

static size_t write_barrier_pair_raw(uint32_t *p, uint32_t gcr_cntl)
{
    size_t n = write_cs_partial_flush_raw(p);
    n += write_acquire_mem_raw(p + n, gcr_cntl);
    return n;
}

static size_t write_dma_data_raw(uint32_t *p, uint32_t w1,
                                 uint32_t src_lo, uint32_t src_hi,
                                 uint64_t dst_va, uint32_t byte_count,
                                 int raw_wait)
{
    uint32_t w6 = byte_count & NVMTL_NBLIT_DMA_W6_BYTE_COUNT_MASK;
    if (raw_wait) w6 |= NVMTL_NBLIT_DMA_W6_RAW_WAIT_BIT;
    p[0] = NVMTL_NBLIT_PKT3_DMA_DATA_HEADER;
    p[1] = w1;
    p[2] = src_lo;
    p[3] = src_hi;
    p[4] = (uint32_t)(dst_va & 0xFFFFFFFFu);
    p[5] = (uint32_t)(dst_va >> 32);
    p[6] = w6;
    return NVMTL_NBLIT_DMA_DATA_DWORDS;
}

static size_t write_compute_dispatch_raw(uint32_t *p,
                                         uint32_t grid_x, uint32_t grid_y, uint32_t grid_z,
                                         const uint32_t desc[16])
{
    size_t n = 0u;
    p[n++] = NVMTL_NBLIT_PKT3_SET_SH_REG_NUM_THREAD_HEADER; /* 0xC0037602 */
    p[n++] = NVMTL_NBLIT_SH_REG_COMPUTE_NUM_THREAD_X;       /* 0x207 */
    p[n++] = NVMTL_NBLIT_THREAD_GROUP_X;                    /* 8 */
    p[n++] = NVMTL_NBLIT_THREAD_GROUP_Y;                    /* 8 */
    p[n++] = NVMTL_NBLIT_THREAD_GROUP_Z;                    /* 1 */

    p[n++] = NVMTL_NBLIT_PKT3_SET_SH_REG_USER_DATA_HEADER;  /* 0xC0107602 */
    p[n++] = NVMTL_NBLIT_SH_REG_COMPUTE_USER_DATA_0;        /* 0x240 */
    memcpy(p + n, desc, NVMTL_NBLIT_DESC_DWORDS * sizeof(uint32_t));
    n += NVMTL_NBLIT_DESC_DWORDS;

    p[n++] = NVMTL_NBLIT_PKT3_DISPATCH_DIRECT_HEADER;       /* 0xC0031502 */
    p[n++] = grid_x;
    p[n++] = grid_y;
    p[n++] = grid_z;
    p[n++] = NVMTL_NBLIT_DISPATCH_INITIATOR_COMPUTE;        /* 0x8045 */
    return n; /* 28 */
}

static uint64_t dma_chunk_count_u64(uint64_t size)
{
    if (size == 0u) return 0u;
    const uint64_t maxc = (uint64_t)NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES;
    return (size / maxc) + ((size % maxc) != 0u ? 1u : 0u);
}

/* ---- Context Lifecycle & Telemetry ---------------------------------------- */

nvmtl_native_blit_status nvmtl_nblit_init(nvmtl_native_blit_ctx *ctx,
                                          uint32_t *ib, size_t ib_capacity_dwords)
{
    if (!ctx) return NVMTL_NBLIT_ERR_ARG;
    if (!ib && ib_capacity_dwords != 0u) return NVMTL_NBLIT_ERR_ARG;
    memset(ctx, 0, sizeof *ctx);
    ctx->ib = ib;
    ctx->ib_capacity_dwords = ib_capacity_dwords;
    ctx->ib_dwords = 0u;
    ctx->overflow = 0;
    ctx->allow_unverified_compute_plan = 0;
    ctx->force_raw_wait_first_dma = 0;
    return NVMTL_NBLIT_OK;
}

void nvmtl_nblit_reset(nvmtl_native_blit_ctx *ctx)
{
    if (!ctx) return;
    ctx->ib_dwords = 0u;
    ctx->overflow = 0;
    ctx->force_raw_wait_first_dma = 0;
    memset(&ctx->telemetry, 0, sizeof ctx->telemetry);
}

int nvmtl_nblit_get_telemetry(const nvmtl_native_blit_ctx *ctx,
                              nvmtl_native_blit_telemetry *out_telemetry)
{
    if (!ctx || !out_telemetry) return 0;
    *out_telemetry = ctx->telemetry;
    return 1;
}

size_t nvmtl_nblit_remaining_dwords(const nvmtl_native_blit_ctx *ctx)
{
    if (!ctx) return 0u;
    if (ctx->ib_dwords > ctx->ib_capacity_dwords) return 0u;
    return ctx->ib_capacity_dwords - ctx->ib_dwords;
}

static int ctx_is_valid(const nvmtl_native_blit_ctx *ctx)
{
    if (!ctx) return 0;
    if (!ctx->ib && ctx->ib_capacity_dwords != 0u) return 0;
    if (ctx->ib_dwords > ctx->ib_capacity_dwords) return 0;
    return 1;
}

static nvmtl_native_blit_status reject_ctx(nvmtl_native_blit_ctx *ctx,
                                           nvmtl_native_blit_status st)
{
    if (ctx) {
        if (st == NVMTL_NBLIT_ERR_OVERLAP) {
            ctx->telemetry.rejected_overlap_hazards++;
        } else if (st == NVMTL_NBLIT_ERR_FORMAT_MISMATCH) {
            ctx->telemetry.rejected_format_mismatch++;
        } else {
            ctx->telemetry.rejected_invalid_args++;
        }
    }
    return st;
}

static nvmtl_native_blit_status ensure_space(nvmtl_native_blit_ctx *ctx, size_t need)
{
    if (!ctx) return NVMTL_NBLIT_ERR_ARG;
    if (ctx->overflow) return NVMTL_NBLIT_ERR_IB_OVERFLOW;
    if (ctx->ib_dwords > ctx->ib_capacity_dwords ||
        ctx->ib_capacity_dwords - ctx->ib_dwords < need) {
        ctx->overflow = 1;
        return NVMTL_NBLIT_ERR_IB_OVERFLOW;
    }
    return NVMTL_NBLIT_OK;
}

static int nblit_compute_plan_enabled(const nvmtl_native_blit_ctx *ctx)
{
    return (ctx && ctx->allow_unverified_compute_plan) ? 1 : 0;
}

/* Safe row-wise CP-DMA copy plan: copies `rows` rows of `row_bytes` from
 * src_base + y*src_pitch to dst_base + y*dst_pitch. Emits pre/post
 * CS_PARTIAL_FLUSH+ACQUIRE_MEM barrier pairs and chunked PKT3_DMA_DATA (MEC
 * L2->L2 copy) packets only. Every arithmetic check runs before the IB is
 * mutated, and the whole op is capacity-checked atomically. */
typedef struct {
    uint64_t src_base;
    uint64_t dst_base;
    uint64_t src_pitch;
    uint64_t dst_pitch;
    uint32_t row_bytes;
    uint32_t rows;
} nblit_row_copy_plan;

static nvmtl_native_blit_status nblit_row_copy_precheck(const nblit_row_copy_plan *p)
{
    if (!p || p->row_bytes == 0u || p->rows == 0u) return NVMTL_NBLIT_ERR_ARG;
    uint64_t off_src = 0u, off_dst = 0u;
    if (!mul_u64_checked((uint64_t)(p->rows - 1u), p->src_pitch, &off_src) ||
        !mul_u64_checked((uint64_t)(p->rows - 1u), p->dst_pitch, &off_dst))
        return NVMTL_NBLIT_ERR_OVERFLOW;
    uint64_t src_last = 0u, dst_last = 0u, src_end = 0u, dst_end = 0u;
    if (!add_u64_checked(p->src_base, off_src, &src_last) ||
        !add_u64_checked(p->dst_base, off_dst, &dst_last) ||
        !add_u64_checked(src_last, (uint64_t)p->row_bytes, &src_end) ||
        !add_u64_checked(dst_last, (uint64_t)p->row_bytes, &dst_end))
        return NVMTL_NBLIT_ERR_OVERFLOW;
    uint64_t per_row = dma_chunk_count_u64((uint64_t)p->row_bytes);
    if (per_row == 0u || (uint64_t)p->rows > UINT64_MAX / per_row) return NVMTL_NBLIT_ERR_OVERFLOW;
    uint64_t chunks = (uint64_t)p->rows * per_row;
    if (chunks > (uint64_t)((SIZE_MAX - 2u * NVMTL_NBLIT_BARRIER_PAIR_DWORDS) /
                             NVMTL_NBLIT_DMA_DATA_DWORDS))
        return NVMTL_NBLIT_ERR_OVERFLOW;
    return NVMTL_NBLIT_OK;
}

static size_t nblit_row_copy_dwords(const nblit_row_copy_plan *p)
{
    uint64_t per_row = dma_chunk_count_u64((uint64_t)p->row_bytes);
    uint64_t chunks = (uint64_t)p->rows * per_row;
    return (size_t)(chunks * NVMTL_NBLIT_DMA_DATA_DWORDS + 2u * NVMTL_NBLIT_BARRIER_PAIR_DWORDS);
}

static nvmtl_native_blit_status nblit_emit_row_copy(nvmtl_native_blit_ctx *ctx,
                                                    const nblit_row_copy_plan *p,
                                                    int raw_wait_first,
                                                    uint64_t *out_bytes,
                                                    uint64_t *out_chunks)
{
    nvmtl_native_blit_status st = nblit_row_copy_precheck(p);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);
    const size_t need = nblit_row_copy_dwords(p);
    st = ensure_space(ctx, need);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

    uint32_t *out = ctx->ib + ctx->ib_dwords;
    size_t w = 0u;
    w += write_barrier_pair_raw(out + w, NVMTL_NBLIT_GCR_FULL_COMPUTE);
    int first_dma = 1;
    uint64_t total = 0u;
    uint64_t chunks = 0u;
    for (uint32_t y = 0u; y < p->rows; y++) {
        uint64_t src_row = p->src_base + (uint64_t)y * p->src_pitch;
        uint64_t dst_row = p->dst_base + (uint64_t)y * p->dst_pitch;
        uint64_t s = src_row, d = dst_row;
        uint32_t rem = p->row_bytes;
        while (rem > 0u) {
            const uint32_t chunk = (rem > NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES)
                                       ? NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES : rem;
            const int rw = (raw_wait_first && first_dma) ? 1 : 0;
            w += write_dma_data_raw(out + w, NVMTL_NBLIT_DMA_W1_MEC_COPY_L2,
                                    (uint32_t)(s & 0xFFFFFFFFu), (uint32_t)(s >> 32),
                                    d, chunk, rw);
            first_dma = 0;
            s += (uint64_t)chunk;
            d += (uint64_t)chunk;
            rem -= chunk;
            total += (uint64_t)chunk;
            chunks++;
        }
    }
    w += write_barrier_pair_raw(out + w, NVMTL_NBLIT_GCR_FULL_COMPUTE);
    if (w != need) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);
    ctx->ib_dwords += need;
    if (out_bytes) *out_bytes = total;
    if (out_chunks) *out_chunks = chunks;
    return NVMTL_NBLIT_OK;
}


nvmtl_native_blit_status nvmtl_nblit_emit_tail_nops(nvmtl_native_blit_ctx *ctx)
{
    if (!ctx_is_valid(ctx)) return NVMTL_NBLIT_ERR_ARG;
    if (ctx->overflow) return reject_ctx(ctx, NVMTL_NBLIT_ERR_IB_OVERFLOW);
    nvmtl_native_blit_status st = ensure_space(ctx, NVMTL_NBLIT_TAIL_NOP_DWORDS);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);
    uint32_t *p = ctx->ib + ctx->ib_dwords;
    p[0] = NVMTL_NBLIT_TAIL_NOP_WORD;
    p[1] = NVMTL_NBLIT_TAIL_NOP_WORD;
    ctx->ib_dwords += NVMTL_NBLIT_TAIL_NOP_DWORDS;
    return NVMTL_NBLIT_OK;
}

/* ---- fillBuffer ----------------------------------------------------------- */

nvmtl_native_blit_status nvmtl_nblit_fill_buffer(nvmtl_native_blit_ctx *ctx,
                                                 const nvmtl_native_blit_buffer *buf,
                                                 uint64_t offset, uint64_t length,
                                                 uint8_t value)
{
    if (!ctx_is_valid(ctx)) return NVMTL_NBLIT_ERR_ARG;
    if (ctx->overflow) return reject_ctx(ctx, NVMTL_NBLIT_ERR_IB_OVERFLOW);
    if (!buf) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);

    nvmtl_native_blit_status st = validate_buffer_desc(buf);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);
    if (length == 0u) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ZERO_LENGTH);
    if (offset > buf->size_bytes || length > buf->size_bytes - offset)
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_OOB);

    uint64_t dst_va = 0u;
    if (!add_u64_checked(buf->gpu_va, offset, &dst_va)) return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);
    if (dst_va > UINT64_MAX - length) return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);
    if (ctx->overflow) return reject_ctx(ctx, NVMTL_NBLIT_ERR_IB_OVERFLOW);

    const int aligned4 = ((dst_va & 3u) == 0u) && ((length & 3u) == 0u);

    if (aligned4) {
        const uint64_t chunks = dma_chunk_count_u64(length);
        if (chunks > (uint64_t)((SIZE_MAX - NVMTL_NBLIT_BARRIER_PAIR_DWORDS) /
                                NVMTL_NBLIT_DMA_DATA_DWORDS))
            return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);
        const size_t need = (size_t)chunks * NVMTL_NBLIT_DMA_DATA_DWORDS +
                            NVMTL_NBLIT_BARRIER_PAIR_DWORDS;
        st = ensure_space(ctx, need);
        if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

        uint32_t *p = ctx->ib + ctx->ib_dwords;
        size_t w = 0u;
        const uint32_t pattern = (uint32_t)value * 0x01010101u;
        uint64_t rem = length;
        uint64_t cur = dst_va;
        int first_chunk = 1;
        while (rem > 0u) {
            const uint32_t chunk = (rem > (uint64_t)NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES)
                                       ? NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES
                                       : (uint32_t)rem;
            w += write_dma_data_raw(p + w, NVMTL_NBLIT_DMA_W1_MEC_FILL_L2,
                                    pattern, 0u, cur, chunk,
                                    (first_chunk && ctx->force_raw_wait_first_dma) ? 1 : 0);
            first_chunk = 0;
            rem -= (uint64_t)chunk;
            cur += (uint64_t)chunk;
        }
        w += write_barrier_pair_raw(p + w, NVMTL_NBLIT_GCR_FULL_COMPUTE);
        if (w != need) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);

        ctx->ib_dwords += need;
        ctx->telemetry.fill_ops++;
        ctx->telemetry.dma_chunks_emitted += chunks;
        ctx->telemetry.barriers_emitted++;
        ctx->telemetry.bytes_transferred_total += length;
        return NVMTL_NBLIT_OK;
    }

    /* Unaligned spans need a compute shader; the default hardware-safe mode fails closed. */
    if (!nblit_compute_plan_enabled(ctx))
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_UNSUPPORTED_OP);

    /* Unaligned compute-fill dispatch plan (offline planner opt-in only): group 8x8x1, 1 byte per thread. */
    const uint64_t threads_per_group =
        (uint64_t)NVMTL_NBLIT_THREAD_GROUP_X * (uint64_t)NVMTL_NBLIT_THREAD_GROUP_Y *
        (uint64_t)NVMTL_NBLIT_THREAD_GROUP_Z;
    const uint64_t grid_x64 = ((length - 1u) / threads_per_group) + 1u;
    if (grid_x64 == 0u || grid_x64 > UINT32_MAX) return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);

    const size_t need = (size_t)NVMTL_NBLIT_BARRIER_PAIR_DWORDS +
                        (size_t)NVMTL_NBLIT_COMPUTE_DISPATCH_DWORDS +
                        (size_t)NVMTL_NBLIT_BARRIER_PAIR_DWORDS;
    st = ensure_space(ctx, need);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

    uint32_t desc[NVMTL_NBLIT_DESC_DWORDS];
    memset(desc, 0, sizeof desc);
    desc[0] = pack_desc0(NVMTL_NBLIT_DESC_OP_FILL, NVMTL_NBLIT_FMT_INVALID, NVMTL_NBLIT_FMT_INVALID);
    desc[1] = (uint32_t)(length & 0xFFFFFFFFu);
    desc[2] = (uint32_t)(length >> 32);
    desc[3] = (uint32_t)value;
    desc[13] = (uint32_t)(dst_va & 0xFFFFFFFFu);
    desc[14] = (uint32_t)(dst_va >> 32);
    desc[15] = pack_desc_flags(0u, 0u, 0u, 0u, 0u, 0u, 0u, 1u);

    uint32_t *p = ctx->ib + ctx->ib_dwords;
    size_t w = 0u;
    w += write_barrier_pair_raw(p + w, NVMTL_NBLIT_GCR_FULL_COMPUTE);
    w += write_compute_dispatch_raw(p + w, (uint32_t)grid_x64, 1u, 1u, desc);
    w += write_barrier_pair_raw(p + w, NVMTL_NBLIT_GCR_FULL_COMPUTE);
    if (w != need) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);

    ctx->ib_dwords += need;
    ctx->telemetry.fill_ops++;
    ctx->telemetry.barriers_emitted += 2u;
    ctx->telemetry.bytes_transferred_total += length;
    return NVMTL_NBLIT_OK;
}

/* ---- copyBuffer ----------------------------------------------------------- */

nvmtl_native_blit_status nvmtl_nblit_copy_buffer(nvmtl_native_blit_ctx *ctx,
                                                 const nvmtl_native_blit_buffer *src_buf,
                                                 uint64_t src_offset,
                                                 const nvmtl_native_blit_buffer *dst_buf,
                                                 uint64_t dst_offset, uint64_t size)
{
    if (!ctx_is_valid(ctx)) return NVMTL_NBLIT_ERR_ARG;
    if (ctx->overflow) return reject_ctx(ctx, NVMTL_NBLIT_ERR_IB_OVERFLOW);
    if (!src_buf || !dst_buf) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);
    if (src_buf->gpu_va == 0u || src_buf->size_bytes == 0u ||
        dst_buf->gpu_va == 0u || dst_buf->size_bytes == 0u)
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);
    if (src_buf->gpu_va > UINT64_MAX - src_buf->size_bytes ||
        dst_buf->gpu_va > UINT64_MAX - dst_buf->size_bytes)
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);
    if (size == 0u) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ZERO_LENGTH);
    if (src_offset > src_buf->size_bytes || size > src_buf->size_bytes - src_offset)
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_OOB);
    if (dst_offset > dst_buf->size_bytes || size > dst_buf->size_bytes - dst_offset)
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_OOB);

    uint64_t src_va = 0u, dst_va = 0u;
    if (!add_u64_checked(src_buf->gpu_va, src_offset, &src_va) ||
        !add_u64_checked(dst_buf->gpu_va, dst_offset, &dst_va))
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);
    if (src_va > UINT64_MAX - size || dst_va > UINT64_MAX - size)
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);

    if (ranges_overlap_u64(src_va, size, dst_va, size))
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERLAP);
    if (ctx->overflow) return reject_ctx(ctx, NVMTL_NBLIT_ERR_IB_OVERFLOW);

    const uint64_t chunks = dma_chunk_count_u64(size);
    if (chunks > (uint64_t)((SIZE_MAX - NVMTL_NBLIT_BARRIER_PAIR_DWORDS) /
                            NVMTL_NBLIT_DMA_DATA_DWORDS))
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);
    const size_t need = (size_t)chunks * NVMTL_NBLIT_DMA_DATA_DWORDS +
                        NVMTL_NBLIT_BARRIER_PAIR_DWORDS;
    nvmtl_native_blit_status st = ensure_space(ctx, need);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

    const int same_buffer = (src_buf->gpu_va == dst_buf->gpu_va) ? 1 : 0;
    uint32_t *p = ctx->ib + ctx->ib_dwords;
    size_t w = 0u;
    uint64_t rem = size;
    uint64_t cur_src = src_va;
    uint64_t cur_dst = dst_va;
    int first = 1;
    while (rem > 0u) {
        const uint32_t chunk = (rem > (uint64_t)NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES)
                                   ? NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES
                                   : (uint32_t)rem;
        const int rw = first ? ((same_buffer || ctx->force_raw_wait_first_dma) ? 1 : 0) : 0;
        w += write_dma_data_raw(p + w, NVMTL_NBLIT_DMA_W1_MEC_COPY_L2,
                                (uint32_t)(cur_src & 0xFFFFFFFFu),
                                (uint32_t)(cur_src >> 32),
                                cur_dst, chunk, rw);
        rem -= (uint64_t)chunk;
        cur_src += (uint64_t)chunk;
        cur_dst += (uint64_t)chunk;
        first = 0;
    }
    w += write_barrier_pair_raw(p + w, NVMTL_NBLIT_GCR_FULL_COMPUTE);
    if (w != need) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);

    ctx->ib_dwords += need;
    ctx->telemetry.buf_to_buf_ops++;
    ctx->telemetry.dma_chunks_emitted += chunks;
    ctx->telemetry.barriers_emitted++;
    ctx->telemetry.bytes_transferred_total += size;
    return NVMTL_NBLIT_OK;
}

/* ---- copyFromBuffer:toTexture: -------------------------------------------- */

nvmtl_native_blit_status nvmtl_nblit_copy_buffer_to_texture(
    nvmtl_native_blit_ctx *ctx,
    const nvmtl_native_blit_buffer *src_buf,
    uint64_t src_offset,
    uint64_t src_bytes_per_row,
    uint64_t src_bytes_per_image,
    const nvmtl_native_blit_texture *dst_tex,
    uint32_t dst_slice, uint32_t dst_level,
    uint32_t dst_x, uint32_t dst_y, uint32_t dst_z,
    uint32_t width, uint32_t height, uint32_t depth)
{
    if (!ctx_is_valid(ctx)) return NVMTL_NBLIT_ERR_ARG;
    if (ctx->overflow) return reject_ctx(ctx, NVMTL_NBLIT_ERR_IB_OVERFLOW);
    if (!src_buf || !dst_tex) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);
    if (width == 0u || height == 0u || depth == 0u)
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_ZERO_LENGTH);

    nvmtl_native_blit_status st = validate_buffer_desc(src_buf);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

    nvmtl_native_blit_tex_layout lay;
    st = texture_layout_compute(dst_tex, dst_slice, dst_level, &lay);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

    nvmtl_nblit_tex_rect_plan rect;
    st = validate_tex_rect(dst_tex, &lay, dst_x, dst_y, dst_z, width, height, depth, &rect);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

    const nvmtl_native_blit_format_info *dfi = nvmtl_nblit_format_info(dst_tex->format);
    if (!dfi) return reject_ctx(ctx, NVMTL_NBLIT_ERR_FORMAT);

    uint64_t buf_va = 0u, image_bytes = 0u;
    st = validate_buffer_rect(src_buf, src_offset, src_bytes_per_row, src_bytes_per_image,
                              rect.rect_row_bytes, rect.blocks_y, rect.bytes_per_block,
                              &buf_va, &image_bytes);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);
    if (ctx->overflow) return reject_ctx(ctx, NVMTL_NBLIT_ERR_IB_OVERFLOW);

    const int fast = (dst_tex->sw_mode == NVMTL_NBLIT_SW_MODE_LINEAR) &&
                     !dfi->is_compressed && (depth == 1u) &&
                     (dst_x == 0u) && (width == lay.width) &&
                     (src_bytes_per_row == (uint64_t)rect.rect_row_bytes) &&
                     (lay.row_pitch == rect.rect_row_bytes);

    if (fast) {
        const uint64_t total = (uint64_t)rect.rect_row_bytes * (uint64_t)rect.blocks_y;
        if (total != image_bytes) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);
        uint64_t dst_row_off = 0u;
        if (!mul_u64_checked((uint64_t)dst_y, (uint64_t)lay.row_pitch, &dst_row_off))
            return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);
        uint64_t dst_va = 0u;
        if (!add_u64_checked(lay.gpu_va, dst_row_off, &dst_va))
            return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);
        if (dst_va > UINT64_MAX - total) return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);

        const uint64_t chunks = dma_chunk_count_u64(total);
        if (chunks > (uint64_t)((SIZE_MAX - 2u * NVMTL_NBLIT_BARRIER_PAIR_DWORDS) /
                                NVMTL_NBLIT_DMA_DATA_DWORDS))
            return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);
        const size_t need = (size_t)chunks * NVMTL_NBLIT_DMA_DATA_DWORDS +
                            2u * NVMTL_NBLIT_BARRIER_PAIR_DWORDS;
        st = ensure_space(ctx, need);
        if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

        uint32_t *p = ctx->ib + ctx->ib_dwords;
        size_t w = 0u;
        w += write_barrier_pair_raw(p + w, NVMTL_NBLIT_GCR_FULL_COMPUTE);
        uint64_t rem = total;
        uint64_t cur_src = buf_va;
        uint64_t cur_dst = dst_va;
        int first_chunk = 1;
        while (rem > 0u) {
            const uint32_t chunk = (rem > (uint64_t)NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES)
                                       ? NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES
                                       : (uint32_t)rem;
            w += write_dma_data_raw(p + w, NVMTL_NBLIT_DMA_W1_MEC_COPY_L2,
                                    (uint32_t)(cur_src & 0xFFFFFFFFu),
                                    (uint32_t)(cur_src >> 32),
                                    cur_dst, chunk,
                                    (first_chunk && ctx->force_raw_wait_first_dma) ? 1 : 0);
            first_chunk = 0;
            rem -= (uint64_t)chunk;
            cur_src += (uint64_t)chunk;
            cur_dst += (uint64_t)chunk;
        }
        w += write_barrier_pair_raw(p + w, NVMTL_NBLIT_GCR_FULL_COMPUTE);
        if (w != need) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);

        ctx->ib_dwords += need;
        ctx->telemetry.buf_to_tex_ops++;
        ctx->telemetry.dma_chunks_emitted += chunks;
        ctx->telemetry.barriers_emitted += 2u;
        ctx->telemetry.bytes_transferred_total += total;
        return NVMTL_NBLIT_OK;
    }

    if (!nblit_compute_plan_enabled(ctx)) {
        /* Hardware-safe row-wise CP-DMA for padded / sub-rect linear textures. */
        if (dst_tex->sw_mode != NVMTL_NBLIT_SW_MODE_LINEAR || dfi->is_compressed || depth != 1u)
            return reject_ctx(ctx, NVMTL_NBLIT_ERR_UNSUPPORTED_OP);
        const uint64_t xoff = (uint64_t)rect.x_blocks * (uint64_t)rect.bytes_per_block;
        if ((((uint64_t)rect.rect_row_bytes & 3u) != 0u) || (src_bytes_per_row & 3u) != 0u ||
            (((uint64_t)lay.row_pitch & 3u) != 0u) || ((xoff & 3u) != 0u))
            return reject_ctx(ctx, NVMTL_NBLIT_ERR_UNSUPPORTED_OP);
        uint64_t dst_base = 0u;
        if (!add_u64_checked(dst_tex->gpu_va, rect.rect_tex_offset, &dst_base))
            return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);
        nblit_row_copy_plan plan;
        plan.src_base = buf_va;
        plan.dst_base = dst_base;
        plan.src_pitch = src_bytes_per_row;
        plan.dst_pitch = (uint64_t)lay.row_pitch;
        plan.row_bytes = rect.rect_row_bytes;
        plan.rows = rect.blocks_y;
        uint64_t moved = 0u, chunks = 0u;
        st = nblit_emit_row_copy(ctx, &plan, ctx->force_raw_wait_first_dma, &moved, &chunks);
        if (st != NVMTL_NBLIT_OK) return st;
        ctx->telemetry.buf_to_tex_ops++;
        ctx->telemetry.dma_chunks_emitted += chunks;
        ctx->telemetry.barriers_emitted += 2u;
        ctx->telemetry.bytes_transferred_total += moved;
        return NVMTL_NBLIT_OK;
    }

    /* Offline compute-blit descriptor planner (requires allow_unverified_compute_plan). */
    if (src_bytes_per_row > UINT32_MAX || src_bytes_per_image > UINT32_MAX ||
        lay.slice_stride > UINT32_MAX)
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);

    const size_t need = (size_t)NVMTL_NBLIT_BARRIER_PAIR_DWORDS +
                        (size_t)NVMTL_NBLIT_COMPUTE_DISPATCH_DWORDS +
                        (size_t)NVMTL_NBLIT_BARRIER_PAIR_DWORDS;
    st = ensure_space(ctx, need);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

    const int is_ios = (dst_tex->flags & NVMTL_BLIT_TEX_IOSURFACE) != 0u ? 1 : 0;
    uint32_t desc[NVMTL_NBLIT_DESC_DWORDS];
    memset(desc, 0, sizeof desc);
    desc[0] = pack_desc0(NVMTL_NBLIT_DESC_OP_BUF_TO_TEX,
                         NVMTL_NBLIT_FMT_INVALID, (uint32_t)dst_tex->format);
    desc[1] = pack_desc_dims(width, height, 0u);
    desc[2] = pack_desc_d2(1u, 1u, 1u, 0u);
    desc[3] = pack_desc_xy(0u, 0u);
    desc[4] = pack_desc_xy(dst_x, dst_y);
    desc[5] = pack_desc_levels(0u, 0u, dst_level);
    desc[6] = dst_slice & 0x1FFFu;
    desc[7] = (uint32_t)src_bytes_per_row;
    desc[8] = (uint32_t)src_bytes_per_image;
    desc[9] = lay.row_pitch;
    desc[10] = (uint32_t)lay.slice_stride;
    desc[11] = (uint32_t)(buf_va & 0xFFFFFFFFu);
    desc[12] = (uint32_t)(buf_va >> 32);
    desc[13] = (uint32_t)(lay.gpu_va & 0xFFFFFFFFu);
    desc[14] = (uint32_t)(lay.gpu_va >> 32);
    desc[15] = pack_desc_flags(0u, dst_tex->sw_mode, 0u, dst_tex->plane,
                               0u, (uint32_t)is_ios, 0u, 0u);

    const uint32_t grid_x = ceil_div_u32(rect.blocks_x, NVMTL_NBLIT_THREAD_GROUP_X);
    const uint32_t grid_y = ceil_div_u32(rect.blocks_y, NVMTL_NBLIT_THREAD_GROUP_Y);

    uint32_t *p = ctx->ib + ctx->ib_dwords;
    size_t w = 0u;
    w += write_barrier_pair_raw(p + w, NVMTL_NBLIT_GCR_FULL_COMPUTE);
    w += write_compute_dispatch_raw(p + w, grid_x, grid_y, 1u, desc);
    w += write_barrier_pair_raw(p + w, NVMTL_NBLIT_GCR_FULL_COMPUTE);
    if (w != need) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);

    ctx->ib_dwords += need;
    ctx->telemetry.buf_to_tex_ops++;
    ctx->telemetry.barriers_emitted += 2u;
    ctx->telemetry.bytes_transferred_total += rect.rect_logical_bytes;
    return NVMTL_NBLIT_OK;
}

/* ---- copyFromTexture:toBuffer: -------------------------------------------- */

nvmtl_native_blit_status nvmtl_nblit_copy_texture_to_buffer(
    nvmtl_native_blit_ctx *ctx,
    const nvmtl_native_blit_texture *src_tex,
    uint32_t src_slice, uint32_t src_level,
    uint32_t src_x, uint32_t src_y, uint32_t src_z,
    uint32_t width, uint32_t height, uint32_t depth,
    const nvmtl_native_blit_buffer *dst_buf,
    uint64_t dst_offset,
    uint64_t dst_bytes_per_row,
    uint64_t dst_bytes_per_image)
{
    if (!ctx_is_valid(ctx)) return NVMTL_NBLIT_ERR_ARG;
    if (ctx->overflow) return reject_ctx(ctx, NVMTL_NBLIT_ERR_IB_OVERFLOW);
    if (!src_tex || !dst_buf) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);
    if (width == 0u || height == 0u || depth == 0u)
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_ZERO_LENGTH);
    nvmtl_native_blit_status st = validate_buffer_desc(dst_buf);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

    nvmtl_native_blit_tex_layout lay;
    st = texture_layout_compute(src_tex, src_slice, src_level, &lay);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

    nvmtl_nblit_tex_rect_plan rect;
    st = validate_tex_rect(src_tex, &lay, src_x, src_y, src_z, width, height, depth, &rect);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

    const nvmtl_native_blit_format_info *sfi = nvmtl_nblit_format_info(src_tex->format);
    if (!sfi) return reject_ctx(ctx, NVMTL_NBLIT_ERR_FORMAT);

    uint64_t buf_va = 0u, image_bytes = 0u;
    st = validate_buffer_rect(dst_buf, dst_offset, dst_bytes_per_row, dst_bytes_per_image,
                              rect.rect_row_bytes, rect.blocks_y, rect.bytes_per_block,
                              &buf_va, &image_bytes);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);
    if (ctx->overflow) return reject_ctx(ctx, NVMTL_NBLIT_ERR_IB_OVERFLOW);

    const int fast = (src_tex->sw_mode == NVMTL_NBLIT_SW_MODE_LINEAR) &&
                     !sfi->is_compressed && (depth == 1u) &&
                     (src_x == 0u) && (width == lay.width) &&
                     (dst_bytes_per_row == (uint64_t)rect.rect_row_bytes) &&
                     (lay.row_pitch == rect.rect_row_bytes);

    if (fast) {
        const uint64_t total = (uint64_t)rect.rect_row_bytes * (uint64_t)rect.blocks_y;
        if (total != image_bytes) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);
        uint64_t src_row_off = 0u;
        if (!mul_u64_checked((uint64_t)src_y, (uint64_t)lay.row_pitch, &src_row_off))
            return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);
        uint64_t src_va = 0u;
        if (!add_u64_checked(lay.gpu_va, src_row_off, &src_va))
            return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);
        if (src_va > UINT64_MAX - total) return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);

        const uint64_t chunks = dma_chunk_count_u64(total);
        if (chunks > (uint64_t)((SIZE_MAX - 2u * NVMTL_NBLIT_BARRIER_PAIR_DWORDS) /
                                NVMTL_NBLIT_DMA_DATA_DWORDS))
            return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);
        const size_t need = (size_t)chunks * NVMTL_NBLIT_DMA_DATA_DWORDS +
                            2u * NVMTL_NBLIT_BARRIER_PAIR_DWORDS;
        st = ensure_space(ctx, need);
        if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

        uint32_t *p = ctx->ib + ctx->ib_dwords;
        size_t w = 0u;
        w += write_barrier_pair_raw(p + w, NVMTL_NBLIT_GCR_FULL_COMPUTE);
        uint64_t rem = total;
        uint64_t cur_src = src_va;
        uint64_t cur_dst = buf_va;
        int first_chunk = 1;
        while (rem > 0u) {
            const uint32_t chunk = (rem > (uint64_t)NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES)
                                       ? NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES
                                       : (uint32_t)rem;
            w += write_dma_data_raw(p + w, NVMTL_NBLIT_DMA_W1_MEC_COPY_L2,
                                    (uint32_t)(cur_src & 0xFFFFFFFFu),
                                    (uint32_t)(cur_src >> 32),
                                    cur_dst, chunk,
                                    (first_chunk && ctx->force_raw_wait_first_dma) ? 1 : 0);
            first_chunk = 0;
            rem -= (uint64_t)chunk;
            cur_src += (uint64_t)chunk;
            cur_dst += (uint64_t)chunk;
        }
        w += write_barrier_pair_raw(p + w, NVMTL_NBLIT_GCR_FULL_COMPUTE);
        if (w != need) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);

        ctx->ib_dwords += need;
        ctx->telemetry.tex_to_buf_ops++;
        ctx->telemetry.dma_chunks_emitted += chunks;
        ctx->telemetry.barriers_emitted += 2u;
        ctx->telemetry.bytes_transferred_total += total;
        return NVMTL_NBLIT_OK;
    }

    if (!nblit_compute_plan_enabled(ctx)) {
        /* Hardware-safe row-wise CP-DMA read for padded / sub-rect linear textures. */
        if (src_tex->sw_mode != NVMTL_NBLIT_SW_MODE_LINEAR || sfi->is_compressed || depth != 1u)
            return reject_ctx(ctx, NVMTL_NBLIT_ERR_UNSUPPORTED_OP);
        const uint64_t xoff = (uint64_t)rect.x_blocks * (uint64_t)rect.bytes_per_block;
        if ((((uint64_t)rect.rect_row_bytes & 3u) != 0u) || (dst_bytes_per_row & 3u) != 0u ||
            (((uint64_t)lay.row_pitch & 3u) != 0u) || ((xoff & 3u) != 0u))
            return reject_ctx(ctx, NVMTL_NBLIT_ERR_UNSUPPORTED_OP);
        uint64_t src_base = 0u;
        if (!add_u64_checked(src_tex->gpu_va, rect.rect_tex_offset, &src_base))
            return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);
        nblit_row_copy_plan plan;
        plan.src_base = src_base;
        plan.dst_base = buf_va;
        plan.src_pitch = (uint64_t)lay.row_pitch;
        plan.dst_pitch = dst_bytes_per_row;
        plan.row_bytes = rect.rect_row_bytes;
        plan.rows = rect.blocks_y;
        uint64_t moved = 0u, chunks = 0u;
        st = nblit_emit_row_copy(ctx, &plan, ctx->force_raw_wait_first_dma, &moved, &chunks);
        if (st != NVMTL_NBLIT_OK) return st;
        ctx->telemetry.tex_to_buf_ops++;
        ctx->telemetry.dma_chunks_emitted += chunks;
        ctx->telemetry.barriers_emitted += 2u;
        ctx->telemetry.bytes_transferred_total += moved;
        return NVMTL_NBLIT_OK;
    }

    /* Offline compute-blit descriptor planner (requires allow_unverified_compute_plan). */
    if (dst_bytes_per_row > UINT32_MAX || dst_bytes_per_image > UINT32_MAX ||
        lay.slice_stride > UINT32_MAX)
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);

    const size_t need = (size_t)NVMTL_NBLIT_BARRIER_PAIR_DWORDS +
                        (size_t)NVMTL_NBLIT_COMPUTE_DISPATCH_DWORDS +
                        (size_t)NVMTL_NBLIT_BARRIER_PAIR_DWORDS;
    st = ensure_space(ctx, need);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

    const int is_ios = (src_tex->flags & NVMTL_BLIT_TEX_IOSURFACE) != 0u ? 1 : 0;
    uint32_t desc[NVMTL_NBLIT_DESC_DWORDS];
    memset(desc, 0, sizeof desc);
    desc[0] = pack_desc0(NVMTL_NBLIT_DESC_OP_TEX_TO_BUF,
                         (uint32_t)src_tex->format, NVMTL_NBLIT_FMT_INVALID);
    desc[1] = pack_desc_dims(width, height, 0u);
    desc[2] = pack_desc_d2(1u, 1u, 1u, 0u);
    desc[3] = pack_desc_xy(src_x, src_y);
    desc[4] = pack_desc_xy(0u, 0u);
    desc[5] = pack_desc_levels(src_level, src_slice, 0u);
    desc[6] = 0u;
    desc[7] = lay.row_pitch;
    desc[8] = (uint32_t)lay.slice_stride;
    desc[9] = (uint32_t)dst_bytes_per_row;
    desc[10] = (uint32_t)dst_bytes_per_image;
    desc[11] = (uint32_t)(lay.gpu_va & 0xFFFFFFFFu);
    desc[12] = (uint32_t)(lay.gpu_va >> 32);
    desc[13] = (uint32_t)(buf_va & 0xFFFFFFFFu);
    desc[14] = (uint32_t)(buf_va >> 32);
    desc[15] = pack_desc_flags(src_tex->sw_mode, 0u, src_tex->plane, 0u,
                               (uint32_t)is_ios, 0u, 0u, 0u);

    const uint32_t grid_x = ceil_div_u32(rect.blocks_x, NVMTL_NBLIT_THREAD_GROUP_X);
    const uint32_t grid_y = ceil_div_u32(rect.blocks_y, NVMTL_NBLIT_THREAD_GROUP_Y);

    uint32_t *p = ctx->ib + ctx->ib_dwords;
    size_t w = 0u;
    w += write_barrier_pair_raw(p + w, NVMTL_NBLIT_GCR_FULL_COMPUTE);
    w += write_compute_dispatch_raw(p + w, grid_x, grid_y, 1u, desc);
    w += write_barrier_pair_raw(p + w, NVMTL_NBLIT_GCR_FULL_COMPUTE);
    if (w != need) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);

    ctx->ib_dwords += need;
    ctx->telemetry.tex_to_buf_ops++;
    ctx->telemetry.barriers_emitted += 2u;
    ctx->telemetry.bytes_transferred_total += rect.rect_logical_bytes;
    return NVMTL_NBLIT_OK;
}

/* ---- copyFromTexture:toTexture: ------------------------------------------- */

nvmtl_native_blit_status nvmtl_nblit_copy_texture_to_texture(
    nvmtl_native_blit_ctx *ctx,
    const nvmtl_native_blit_texture *src_tex,
    uint32_t src_slice, uint32_t src_level,
    uint32_t src_x, uint32_t src_y, uint32_t src_z,
    const nvmtl_native_blit_texture *dst_tex,
    uint32_t dst_slice, uint32_t dst_level,
    uint32_t dst_x, uint32_t dst_y, uint32_t dst_z,
    uint32_t width, uint32_t height, uint32_t depth)
{
    if (!ctx_is_valid(ctx)) return NVMTL_NBLIT_ERR_ARG;
    if (ctx->overflow) return reject_ctx(ctx, NVMTL_NBLIT_ERR_IB_OVERFLOW);
    if (!src_tex || !dst_tex) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);
    if (width == 0u || height == 0u || depth == 0u)
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_ZERO_LENGTH);

    nvmtl_native_blit_status st = texture_validate_basic(src_tex);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);
    st = texture_validate_basic(dst_tex);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

    if (src_tex->sample_count != dst_tex->sample_count ||
        src_tex->sample_count != 1u || dst_tex->sample_count != 1u)
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_SAMPLE_COUNT);

    if (!nvmtl_nblit_formats_copy_compatible(src_tex->format, dst_tex->format))
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_FORMAT_MISMATCH);

    nvmtl_native_blit_tex_layout slay, dlay;
    st = texture_layout_compute(src_tex, src_slice, src_level, &slay);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);
    st = texture_layout_compute(dst_tex, dst_slice, dst_level, &dlay);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

    nvmtl_nblit_tex_rect_plan srect, drect;
    st = validate_tex_rect(src_tex, &slay, src_x, src_y, src_z, width, height, depth, &srect);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);
    st = validate_tex_rect(dst_tex, &dlay, dst_x, dst_y, dst_z, width, height, depth, &drect);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

    const int s_ios = (src_tex->flags & NVMTL_BLIT_TEX_IOSURFACE) != 0u ? 1 : 0;
    const int d_ios = (dst_tex->flags & NVMTL_BLIT_TEX_IOSURFACE) != 0u ? 1 : 0;

    /* Explicit IOSurface same-plane/self-overlap rule: reject overlapping
     * sub-rect copies on the same (va, slice, level) fail-closed. */
    if (s_ios && d_ios && src_tex->surface_id == dst_tex->surface_id &&
        src_tex->plane == dst_tex->plane && src_tex->gpu_va == dst_tex->gpu_va &&
        src_slice == dst_slice && src_level == dst_level) {
        if (srect.x_blocks < drect.x_blocks + drect.blocks_x &&
            drect.x_blocks < srect.x_blocks + srect.blocks_x &&
            srect.y_blocks < drect.y_blocks + drect.blocks_y &&
            drect.y_blocks < srect.y_blocks + srect.blocks_y)
            return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERLAP);
    }

    if (tex_regions_overlap(src_tex, &slay, srect.x_blocks, srect.y_blocks,
                            srect.blocks_x, srect.blocks_y,
                            dst_tex, &dlay, drect.x_blocks, drect.y_blocks,
                            drect.blocks_x, drect.blocks_y))
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERLAP);

    if (ctx->overflow) return reject_ctx(ctx, NVMTL_NBLIT_ERR_IB_OVERFLOW);

    if (slay.slice_stride > UINT32_MAX || dlay.slice_stride > UINT32_MAX)
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);

    if (!nblit_compute_plan_enabled(ctx)) {
        /* Hardware-safe row-wise CP-DMA: identical format, linear, uncompressed. */
        const nvmtl_native_blit_format_info *tfi_s = nvmtl_nblit_format_info(src_tex->format);
        const nvmtl_native_blit_format_info *tfi_d = nvmtl_nblit_format_info(dst_tex->format);
        if (!tfi_s || !tfi_d) return reject_ctx(ctx, NVMTL_NBLIT_ERR_FORMAT);
        if (src_tex->format != dst_tex->format ||
            src_tex->sw_mode != NVMTL_NBLIT_SW_MODE_LINEAR ||
            dst_tex->sw_mode != NVMTL_NBLIT_SW_MODE_LINEAR ||
            tfi_s->is_compressed || tfi_d->is_compressed ||
            srect.blocks_x != drect.blocks_x || srect.blocks_y != drect.blocks_y ||
            srect.rect_row_bytes != drect.rect_row_bytes ||
            tfi_s->bytes_per_block != tfi_d->bytes_per_block ||
            tfi_s->block_width != tfi_d->block_width ||
            tfi_s->block_height != tfi_d->block_height)
            return reject_ctx(ctx, NVMTL_NBLIT_ERR_UNSUPPORTED_OP);
        const uint64_t sxoff = (uint64_t)srect.x_blocks * (uint64_t)tfi_s->bytes_per_block;
        const uint64_t dxoff = (uint64_t)drect.x_blocks * (uint64_t)tfi_d->bytes_per_block;
        if ((((uint64_t)srect.rect_row_bytes & 3u) != 0u) ||
            (((uint64_t)slay.row_pitch & 3u) != 0u) ||
            (((uint64_t)dlay.row_pitch & 3u) != 0u) ||
            (((sxoff | dxoff) & 3u) != 0u))
            return reject_ctx(ctx, NVMTL_NBLIT_ERR_UNSUPPORTED_OP);
        uint64_t src_base = 0u, dst_base = 0u;
        if (!add_u64_checked(src_tex->gpu_va, srect.rect_tex_offset, &src_base) ||
            !add_u64_checked(dst_tex->gpu_va, drect.rect_tex_offset, &dst_base))
            return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);
        nblit_row_copy_plan plan;
        plan.src_base = src_base;
        plan.dst_base = dst_base;
        plan.src_pitch = (uint64_t)slay.row_pitch;
        plan.dst_pitch = (uint64_t)dlay.row_pitch;
        plan.row_bytes = srect.rect_row_bytes;
        plan.rows = srect.blocks_y;
        uint64_t moved = 0u, chunks = 0u;
        st = nblit_emit_row_copy(ctx, &plan, ctx->force_raw_wait_first_dma, &moved, &chunks);
        if (st != NVMTL_NBLIT_OK) return st;
        ctx->telemetry.tex_to_tex_ops++;
        ctx->telemetry.dma_chunks_emitted += chunks;
        ctx->telemetry.barriers_emitted += 2u;
        ctx->telemetry.bytes_transferred_total += moved;
        return NVMTL_NBLIT_OK;
    }

    /* Offline compute-blit descriptor planner (requires allow_unverified_compute_plan). */
    const size_t need = (size_t)NVMTL_NBLIT_BARRIER_PAIR_DWORDS +
                        (size_t)NVMTL_NBLIT_COMPUTE_DISPATCH_DWORDS +
                        (size_t)NVMTL_NBLIT_BARRIER_PAIR_DWORDS;
    st = ensure_space(ctx, need);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

    uint32_t desc[NVMTL_NBLIT_DESC_DWORDS];
    memset(desc, 0, sizeof desc);
    desc[0] = pack_desc0(NVMTL_NBLIT_DESC_OP_TEX_TO_TEX,
                         (uint32_t)src_tex->format, (uint32_t)dst_tex->format);
    desc[1] = pack_desc_dims(width, height, 0u);
    desc[2] = pack_desc_d2(1u, 1u, 1u, 0u);
    desc[3] = pack_desc_xy(src_x, src_y);
    desc[4] = pack_desc_xy(dst_x, dst_y);
    desc[5] = pack_desc_levels(src_level, src_slice, dst_level);
    desc[6] = dst_slice & 0x1FFFu;
    desc[7] = slay.row_pitch;
    desc[8] = (uint32_t)slay.slice_stride;
    desc[9] = dlay.row_pitch;
    desc[10] = (uint32_t)dlay.slice_stride;
    desc[11] = (uint32_t)(slay.gpu_va & 0xFFFFFFFFu);
    desc[12] = (uint32_t)(slay.gpu_va >> 32);
    desc[13] = (uint32_t)(dlay.gpu_va & 0xFFFFFFFFu);
    desc[14] = (uint32_t)(dlay.gpu_va >> 32);
    desc[15] = pack_desc_flags(src_tex->sw_mode, dst_tex->sw_mode,
                               src_tex->plane, dst_tex->plane,
                               (uint32_t)s_ios, (uint32_t)d_ios, 0u, 0u);

    const uint32_t grid_x = ceil_div_u32(drect.blocks_x, NVMTL_NBLIT_THREAD_GROUP_X);
    const uint32_t grid_y = ceil_div_u32(drect.blocks_y, NVMTL_NBLIT_THREAD_GROUP_Y);

    uint32_t *p = ctx->ib + ctx->ib_dwords;
    size_t w = 0u;
    w += write_barrier_pair_raw(p + w, NVMTL_NBLIT_GCR_FULL_COMPUTE);
    w += write_compute_dispatch_raw(p + w, grid_x, grid_y, 1u, desc);
    w += write_barrier_pair_raw(p + w, NVMTL_NBLIT_GCR_FULL_COMPUTE);
    if (w != need) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);

    ctx->ib_dwords += need;
    ctx->telemetry.tex_to_tex_ops++;
    ctx->telemetry.barriers_emitted += 2u;
    ctx->telemetry.bytes_transferred_total += drect.rect_logical_bytes;
    return NVMTL_NBLIT_OK;
}

/* ---- generateMipmapsForTexture: ------------------------------------------- */

nvmtl_native_blit_status nvmtl_nblit_generate_mipmaps(nvmtl_native_blit_ctx *ctx,
                                                      const nvmtl_native_blit_texture *tex,
                                                      uint32_t flags)
{
    if (!ctx_is_valid(ctx)) return NVMTL_NBLIT_ERR_ARG;
    if (ctx->overflow) return reject_ctx(ctx, NVMTL_NBLIT_ERR_IB_OVERFLOW);
    if (!tex) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);

    nvmtl_native_blit_status st = texture_validate_basic(tex);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

    if (tex->mip_levels <= 1u) return reject_ctx(ctx, NVMTL_NBLIT_ERR_MIPMAP);
    if ((flags & ~NVMTL_NBLIT_MIP_FLAGS_VALID_MASK) != 0u)
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);
    if ((flags & NVMTL_NBLIT_MIP_FLAG_SRGB_LINEAR) && (flags & NVMTL_NBLIT_MIP_FLAG_NO_SRGB_LINEAR))
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);

    const nvmtl_native_blit_format_info *fi = nvmtl_nblit_format_info(tex->format);
    if (!fi) return reject_ctx(ctx, NVMTL_NBLIT_ERR_FORMAT);
    if (!fi->mipmap_eligible || fi->is_depth_stencil || fi->is_compressed || fi->is_integer)
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_FORMAT);
    if (tex->sample_count != 1u) return reject_ctx(ctx, NVMTL_NBLIT_ERR_SAMPLE_COUNT);
    if ((flags & NVMTL_NBLIT_MIP_FLAG_SRGB_LINEAR) && !fi->is_srgb)
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);

    nvmtl_native_blit_tex_layout lay0;
    st = texture_layout_compute(tex, 0u, 0u, &lay0);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);
    if (lay0.slice_stride > UINT32_MAX) return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);

    /* Downsampling needs a compute shader; default hardware-safe mode fails closed. */
    if (!nblit_compute_plan_enabled(ctx))
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_UNSUPPORTED_OP);

    const int srgb_linear = (fi->is_srgb && !(flags & NVMTL_NBLIT_MIP_FLAG_NO_SRGB_LINEAR)) ? 1 : 0;
    const int is_ios = (tex->flags & NVMTL_BLIT_TEX_IOSURFACE) != 0u ? 1 : 0;

    const uint64_t passes_per_slice = (uint64_t)(tex->mip_levels - 1u);
    uint64_t total_passes = 0u;
    if (!mul_u64_checked(passes_per_slice, (uint64_t)tex->array_length, &total_passes) ||
        total_passes == 0u)
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);
    const uint64_t dwords_per_pass =
        (uint64_t)NVMTL_NBLIT_COMPUTE_DISPATCH_DWORDS + (uint64_t)NVMTL_NBLIT_BARRIER_PAIR_DWORDS;
    if (total_passes > (uint64_t)SIZE_MAX / dwords_per_pass)
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);
    const size_t need = (size_t)(total_passes * dwords_per_pass);

    if (ctx->overflow) return reject_ctx(ctx, NVMTL_NBLIT_ERR_IB_OVERFLOW);
    st = ensure_space(ctx, need);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

    uint32_t *p = ctx->ib + ctx->ib_dwords;
    size_t w = 0u;
    uint64_t gen_bytes = 0u;

    for (uint32_t s = 0u; s < tex->array_length; s++) {
        for (uint32_t k = 0u; k + 1u < tex->mip_levels; k++) {
            nvmtl_native_blit_tex_layout sl, dl;
            st = texture_layout_compute(tex, s, k, &sl);
            if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);
            st = texture_layout_compute(tex, s, k + 1u, &dl);
            if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

            uint32_t desc[NVMTL_NBLIT_DESC_DWORDS];
            memset(desc, 0, sizeof desc);
            desc[0] = pack_desc0(NVMTL_NBLIT_DESC_OP_MIP_GEN,
                                 (uint32_t)tex->format, (uint32_t)tex->format);
            desc[1] = pack_desc_dims(sl.width, sl.height, (uint32_t)srgb_linear);
            desc[2] = pack_desc_d2(tex->array_length, tex->mip_levels, 1u, 0u);
            desc[3] = pack_desc_xy(0u, 0u);
            desc[4] = pack_desc_xy(0u, 0u);
            desc[5] = pack_desc_levels(k, s, k + 1u);
            desc[6] = s & 0x1FFFu;
            desc[7] = sl.row_pitch;
            desc[8] = (uint32_t)sl.slice_stride;
            desc[9] = dl.row_pitch;
            desc[10] = (uint32_t)dl.slice_stride;
            desc[11] = (uint32_t)(sl.gpu_va & 0xFFFFFFFFu);
            desc[12] = (uint32_t)(sl.gpu_va >> 32);
            desc[13] = (uint32_t)(dl.gpu_va & 0xFFFFFFFFu);
            desc[14] = (uint32_t)(dl.gpu_va >> 32);
            desc[15] = pack_desc_flags(tex->sw_mode, tex->sw_mode,
                                       tex->plane, tex->plane,
                                       (uint32_t)is_ios, (uint32_t)is_ios,
                                       (uint32_t)srgb_linear, 0u);

            const uint32_t grid_x = ceil_div_u32(dl.blocks_x, NVMTL_NBLIT_THREAD_GROUP_X);
            const uint32_t grid_y = ceil_div_u32(dl.blocks_y, NVMTL_NBLIT_THREAD_GROUP_Y);

            w += write_compute_dispatch_raw(p + w, grid_x, grid_y, 1u, desc);
            w += write_barrier_pair_raw(p + w, NVMTL_NBLIT_GCR_FULL_COMPUTE);
            gen_bytes += (uint64_t)dl.row_bytes * (uint64_t)dl.blocks_y;
        }
    }
    if (w != need) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);

    ctx->ib_dwords += need;
    ctx->telemetry.mipmap_chains++;
    ctx->telemetry.mipmap_levels_generated += total_passes;
    ctx->telemetry.barriers_emitted += total_passes;
    ctx->telemetry.bytes_transferred_total += gen_bytes;
    return NVMTL_NBLIT_OK;
}

/* ---- synchronizeResource / optimizeContents ------------------------------- */

nvmtl_native_blit_status nvmtl_nblit_synchronize_resource(nvmtl_native_blit_ctx *ctx,
                                                          const nvmtl_native_blit_buffer *buf)
{
    if (!ctx_is_valid(ctx)) return NVMTL_NBLIT_ERR_ARG;
    if (ctx->overflow) return reject_ctx(ctx, NVMTL_NBLIT_ERR_IB_OVERFLOW);
    if (!buf) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);
    if (buf->gpu_va == 0u || buf->size_bytes == 0u) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);
    if (buf->gpu_va > UINT64_MAX - buf->size_bytes)
        return reject_ctx(ctx, NVMTL_NBLIT_ERR_OVERFLOW);
    if (ctx->overflow) return reject_ctx(ctx, NVMTL_NBLIT_ERR_IB_OVERFLOW);

    nvmtl_native_blit_status st = ensure_space(ctx, NVMTL_NBLIT_BARRIER_PAIR_DWORDS);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

    uint32_t *p = ctx->ib + ctx->ib_dwords;
    const size_t w = write_barrier_pair_raw(p, NVMTL_NBLIT_GCR_FULL_COMPUTE);
    if (w != NVMTL_NBLIT_BARRIER_PAIR_DWORDS) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);
    ctx->ib_dwords += w;
    ctx->telemetry.sync_ops++;
    ctx->telemetry.barriers_emitted++;
    return NVMTL_NBLIT_OK;
}

nvmtl_native_blit_status nvmtl_nblit_optimize_contents_for_gpu_access(
    nvmtl_native_blit_ctx *ctx, const nvmtl_native_blit_texture *tex)
{
    if (!ctx_is_valid(ctx)) return NVMTL_NBLIT_ERR_ARG;
    if (ctx->overflow) return reject_ctx(ctx, NVMTL_NBLIT_ERR_IB_OVERFLOW);
    if (!tex) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);

    nvmtl_native_blit_tex_layout lay;
    nvmtl_native_blit_status st = texture_layout_compute(tex, 0u, 0u, &lay);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);
    if (ctx->overflow) return reject_ctx(ctx, NVMTL_NBLIT_ERR_IB_OVERFLOW);

    st = ensure_space(ctx, NVMTL_NBLIT_ACQUIRE_MEM_DWORDS);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

    uint32_t *p = ctx->ib + ctx->ib_dwords;
    const size_t w = write_acquire_mem_raw(p, NVMTL_NBLIT_GCR_FULL_COMPUTE);
    if (w != NVMTL_NBLIT_ACQUIRE_MEM_DWORDS) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);
    ctx->ib_dwords += w;
    ctx->telemetry.sync_ops++;
    ctx->telemetry.barriers_emitted++;
    return NVMTL_NBLIT_OK;
}

nvmtl_native_blit_status nvmtl_nblit_optimize_contents_for_cpu_access(
    nvmtl_native_blit_ctx *ctx, const nvmtl_native_blit_texture *tex)
{
    if (!ctx_is_valid(ctx)) return NVMTL_NBLIT_ERR_ARG;
    if (ctx->overflow) return reject_ctx(ctx, NVMTL_NBLIT_ERR_IB_OVERFLOW);
    if (!tex) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);

    nvmtl_native_blit_tex_layout lay;
    nvmtl_native_blit_status st = texture_layout_compute(tex, 0u, 0u, &lay);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);
    if (ctx->overflow) return reject_ctx(ctx, NVMTL_NBLIT_ERR_IB_OVERFLOW);

    st = ensure_space(ctx, NVMTL_NBLIT_BARRIER_PAIR_DWORDS);
    if (st != NVMTL_NBLIT_OK) return reject_ctx(ctx, st);

    uint32_t *p = ctx->ib + ctx->ib_dwords;
    const size_t w = write_barrier_pair_raw(p, NVMTL_NBLIT_GCR_FULL_WITH_GLM);
    if (w != NVMTL_NBLIT_BARRIER_PAIR_DWORDS) return reject_ctx(ctx, NVMTL_NBLIT_ERR_ARG);
    ctx->ib_dwords += w;
    ctx->telemetry.sync_ops++;
    ctx->telemetry.barriers_emitted++;
    return NVMTL_NBLIT_OK;
}


/* ---- Strict GFX11 MEC PM4 IB Verifier ------------------------------------- */

#define NBLIT_DESC_FLAG_SRGB_LINEAR     (1u << 18)
#define NBLIT_DESC_FLAG_UNALIGNED_FILL  (1u << 19)

typedef struct {
    uint32_t seen;
    uint32_t chain_open;
    uint32_t pending_complete;
    uint32_t expected_levels;
    uint32_t expected_array;
    uint32_t expected_format;
    uint32_t expected_sw;
    uint32_t expected_ios;
    uint32_t expected_plane;
    uint32_t expected_stride;
    uint32_t expected_srgb;
    uint32_t base_w;
    uint32_t base_h;
    uint64_t base_slice0_va;
    uint64_t l0_dst_va;
    uint32_t l0_src_pitch;
    uint32_t l0_dst_pitch;
    uint32_t last_slice;
    uint32_t last_level;
    uint32_t last_dst_w;
    uint32_t last_dst_h;
    uint32_t last_dst_pitch;
    uint64_t last_dst_va;
} nvmtl_nblit_v_mip_state;

typedef struct {
    uint32_t block_w;
    uint32_t block_h;
    uint32_t blocks_x;
    uint32_t blocks_y;
    uint32_t bytes_per_block;
    uint32_t row_bytes;
    uint32_t row_pitch;
    uint32_t slice_stride;
    uint64_t va;
    uint64_t first_row_start;
} nvmtl_nblit_v_tex_side;

static uint32_t ceil_div8_u32(uint32_t v)
{
    return (v / 8u) + ((v % 8u) != 0u ? 1u : 0u);
}

/* Raw reserved-bit and FILL-layout checks on the 16 USER_DATA dwords. */
static int verify_desc_raw(const uint32_t raw[16], const nvmtl_native_blit_desc *d)
{
    if (d->op == NVMTL_NBLIT_DESC_OP_FILL) {
        if (d->src_format != 0u || d->dst_format != 0u) return 0;
        if (raw[3] > 0xFFu) return 0;                    /* fill value must be u8 */
        if (raw[4] != 0u) return 0;                      /* dst_x/dst_y zero */
        if (raw[5] != 0u || raw[6] != 0u) return 0;      /* levels/slices zero */
        if (raw[7] != 0u || raw[8] != 0u || raw[9] != 0u || raw[10] != 0u) return 0;
        if (raw[11] != 0u || raw[12] != 0u) return 0;    /* src VA unused */
        if (raw[15] != NBLIT_DESC_FLAG_UNALIGNED_FILL) return 0;
        if (d->fill_length == 0u) return 0;
        if (d->dst_va == 0u || d->dst_va > UINT64_MAX - d->fill_length) return 0;
        return 1;
    }

    /* Non-FILL descriptors: reserved high bits must be zero. */
    if ((raw[1] & 0x80000000u) != 0u) return 0;          /* d1 bit 31 reserved */
    if ((raw[2] & 0xFF000000u) != 0u) return 0;          /* d2 fill_value must be 0 */
    if ((raw[3] & 0xC0000000u) != 0u) return 0;          /* d3 bits 30..31 reserved */
    if ((raw[4] & 0xC0000000u) != 0u) return 0;          /* d4 bits 30..31 reserved */
    if ((raw[5] & 0xFF800000u) != 0u) return 0;          /* d5 bits 23..31 reserved */
    if ((raw[6] & 0xFFFFE000u) != 0u) return 0;          /* d6 bits 13..31 reserved */
    if ((raw[15] & ~0x000FFFFFu) != 0u) return 0;        /* d15 bits 20..31 reserved */
    if (d->unaligned_fill != 0u) return 0;
    return 1;
}

static int verify_tex_side(uint32_t format, uint32_t x, uint32_t y,
                           uint32_t width, uint32_t height,
                           uint32_t sw_mode, uint32_t plane, uint32_t is_ios,
                           uint32_t row_pitch, uint32_t slice_stride,
                           uint64_t va, nvmtl_nblit_v_tex_side *out)
{
    if (format == 0u || format >= (uint32_t)NVMTL_NBLIT_FMT_COUNT) return 0;
    const nvmtl_native_blit_format_info *fi =
        nvmtl_nblit_format_info((nvmtl_native_blit_format)format);
    if (!fi) return 0;

    if (sw_mode != NVMTL_NBLIT_SW_MODE_LINEAR && sw_mode != NVMTL_NBLIT_SW_MODE_64KB_Z_X)
        return 0;
    if (is_ios) {
        if (sw_mode != NVMTL_NBLIT_SW_MODE_LINEAR) return 0;
        if (plane >= NVMTL_NBLIT_IOSURFACE_MAX_PLANES) return 0;
    } else {
        if (plane != 0u) return 0;
    }

    if (fi->is_compressed) {
        if ((x % fi->block_width) != 0u || (y % fi->block_height) != 0u ||
            (width % fi->block_width) != 0u || (height % fi->block_height) != 0u)
            return 0;
    }

    const uint32_t xb = x / fi->block_width;
    const uint32_t yb = y / fi->block_height;
    const uint32_t bw = width / fi->block_width;
    const uint32_t bh = height / fi->block_height;
    if (bw == 0u || bh == 0u) return 0;

    const uint64_t rb64 = (uint64_t)bw * (uint64_t)fi->bytes_per_block;
    if (rb64 == 0u || rb64 > UINT32_MAX) return 0;
    const uint32_t rb = (uint32_t)rb64;

    if (row_pitch == 0u || (row_pitch % fi->bytes_per_block) != 0u) return 0;
    const uint32_t pitch_align = is_ios ? NVMTL_NBLIT_IOSURFACE_PITCH_ALIGN
                                        : NVMTL_NBLIT_TEX_PITCH_ALIGN;
    if ((row_pitch % pitch_align) != 0u) return 0;
    if (rb > row_pitch) return 0;

    const uint64_t xoff = (uint64_t)xb * (uint64_t)fi->bytes_per_block;
    if (xoff > (uint64_t)row_pitch - (uint64_t)rb) return 0;

    const uint32_t stride_align = (sw_mode == NVMTL_NBLIT_SW_MODE_64KB_Z_X)
                                      ? NVMTL_NBLIT_TEX_TILED_ALIGN
                                      : (is_ios ? NVMTL_NBLIT_IOSURFACE_ALIGN
                                                : NVMTL_NBLIT_TEX_LINEAR_ALIGN);
    if (slice_stride == 0u || (slice_stride % stride_align) != 0u) return 0;

    /* Entire touched rectangle (through its last row) must fit within one slice. */
    const uint64_t rows_end = (uint64_t)yb + (uint64_t)bh;
    if (rows_end > ((uint64_t)slice_stride / (uint64_t)row_pitch)) return 0;
    if (va == 0u) return 0;
    const uint32_t va_align = (sw_mode == NVMTL_NBLIT_SW_MODE_64KB_Z_X)
                                  ? NVMTL_NBLIT_TEX_TILED_ALIGN
                                  : (is_ios ? NVMTL_NBLIT_IOSURFACE_ALIGN
                                            : NVMTL_NBLIT_TEX_LINEAR_ALIGN);
    if ((va % (uint64_t)va_align) != 0u) return 0;

    const uint64_t first_off = (uint64_t)yb * (uint64_t)row_pitch + xoff;
    const uint64_t end_off = ((uint64_t)(yb + bh - 1u) * (uint64_t)row_pitch) + xoff + (uint64_t)rb;
    if (va > UINT64_MAX - end_off) return 0;

    out->block_w = fi->block_width;
    out->block_h = fi->block_height;
    out->blocks_x = bw;
    out->blocks_y = bh;
    out->bytes_per_block = fi->bytes_per_block;
    out->row_bytes = rb;
    out->row_pitch = row_pitch;
    out->slice_stride = slice_stride;
    out->va = va;
    out->first_row_start = va + first_off;
    return 1;
}

static int verify_buf_side(uint32_t bpr, uint32_t bpi, uint64_t va,
                           uint32_t row_bytes, uint32_t rows, uint32_t bytes_per_block)
{
    if (va == 0u) return 0;
    if (row_bytes == 0u || rows == 0u || bytes_per_block == 0u) return 0;
    if (bpr < row_bytes || (bpr % bytes_per_block) != 0u) return 0;

    uint64_t image_bytes = 0u;
    uint64_t tail = 0u;
    if (!mul_u64_checked((uint64_t)(rows - 1u), (uint64_t)bpr, &tail)) return 0;
    if (!add_u64_checked(tail, (uint64_t)row_bytes, &image_bytes)) return 0;
    if (bpi != 0u && (uint64_t)bpi < image_bytes) return 0;
    if (va > UINT64_MAX - image_bytes) return 0;
    return 1;
}

static int v_tex_regions_overlap(const nvmtl_nblit_v_tex_side *a,
                                 const nvmtl_nblit_v_tex_side *b)
{
    uint32_t i = 0u, j = 0u;
    uint64_t a0 = a->first_row_start;
    uint64_t b0 = b->first_row_start;
    while (i < a->blocks_y && j < b->blocks_y) {
        const uint64_t a1 = a0 + a->row_bytes;
        const uint64_t b1 = b0 + b->row_bytes;
        if (a0 < b1 && b0 < a1) return 1;
        if (a1 <= b0) {
            i++;
            a0 += a->row_pitch;
        } else {
            j++;
            b0 += b->row_pitch;
        }
    }
    return 0;
}

static int verify_mipgen_semantics(const nvmtl_native_blit_desc *d,
                                   uint32_t gx, uint32_t gy, uint32_t gz,
                                   nvmtl_nblit_v_mip_state *m,
                                   nvmtl_native_blit_ib_verify_info *info)
{
    if (d->src_format != d->dst_format) return 0;
    if (d->src_format == 0u || d->src_format >= (uint32_t)NVMTL_NBLIT_FMT_COUNT) return 0;
    const nvmtl_native_blit_format_info *fi =
        nvmtl_nblit_format_info((nvmtl_native_blit_format)d->src_format);
    if (!fi || !fi->mipmap_eligible || fi->is_depth_stencil || fi->is_compressed ||
        fi->is_integer)
        return 0;
    if (fi->block_width != 1u || fi->block_height != 1u) return 0;

    if (d->sample_count != 1u) return 0;
    if (d->depth == 0u || d->depth > NVMTL_NBLIT_TEX_MAX_ARRAY_SLICES) return 0;
    if (d->mip_levels < 2u || d->mip_levels > NVMTL_NBLIT_TEX_MAX_MIP_LEVELS) return 0;
    if (d->width == 0u || d->height == 0u ||
        d->width > NVMTL_NBLIT_TEX_MAX_DIM || d->height > NVMTL_NBLIT_TEX_MAX_DIM)
        return 0;
    if (d->src_x != 0u || d->src_y != 0u || d->dst_x != 0u || d->dst_y != 0u) return 0;
    if (d->src_slice != d->dst_slice) return 0;
    if (d->src_slice >= d->depth) return 0;
    if (d->src_level + 1u != d->dst_level) return 0;
    if (d->src_level >= d->mip_levels - 1u) return 0;

    if (d->src_sw_mode != d->dst_sw_mode) return 0;
    const uint32_t sw = d->src_sw_mode;
    if (sw != NVMTL_NBLIT_SW_MODE_LINEAR && sw != NVMTL_NBLIT_SW_MODE_64KB_Z_X) return 0;
    if (d->src_plane != d->dst_plane) return 0;
    if (d->src_iosurface != d->dst_iosurface) return 0;
    if (d->src_plane >= NVMTL_NBLIT_IOSURFACE_MAX_PLANES) return 0;
    const uint32_t ios = d->src_iosurface;
    if (ios && sw != NVMTL_NBLIT_SW_MODE_LINEAR) return 0;
    if (!ios && d->src_plane != 0u) return 0;
    if (!fi->is_srgb && d->srgb_linear != 0u) return 0;

    const uint32_t bpb = fi->bytes_per_block;
    const uint32_t src_w = d->width;
    const uint32_t src_h = d->height;
    const uint32_t dst_w = (d->width >> 1) ? (d->width >> 1) : 1u;
    const uint32_t dst_h = (d->height >> 1) ? (d->height >> 1) : 1u;
    const uint64_t src_rb = (uint64_t)src_w * (uint64_t)bpb;
    const uint64_t dst_rb = (uint64_t)dst_w * (uint64_t)bpb;
    const uint32_t sp = d->src_bytes_per_row;
    const uint32_t dp = d->dst_bytes_per_row;
    const uint32_t sstr = d->src_bytes_per_image;
    const uint32_t dstr = d->dst_bytes_per_image;
    if ((uint64_t)sp < src_rb || (uint64_t)dp < dst_rb) return 0;
    if ((sp % bpb) != 0u || (dp % bpb) != 0u) return 0;
    const uint32_t pitch_align = ios ? NVMTL_NBLIT_IOSURFACE_PITCH_ALIGN
                                     : NVMTL_NBLIT_TEX_PITCH_ALIGN;
    if ((sp % pitch_align) != 0u || (dp % pitch_align) != 0u) return 0;
    if (sstr != dstr || sstr == 0u) return 0;
    const uint32_t stride_align = (sw == NVMTL_NBLIT_SW_MODE_64KB_Z_X)
                                      ? NVMTL_NBLIT_TEX_TILED_ALIGN
                                      : (ios ? NVMTL_NBLIT_IOSURFACE_ALIGN
                                             : NVMTL_NBLIT_TEX_LINEAR_ALIGN);
    if ((sstr % stride_align) != 0u) return 0;
    if ((uint64_t)sp * (uint64_t)src_h > (uint64_t)sstr) return 0;
    if ((uint64_t)dp * (uint64_t)dst_h > (uint64_t)sstr) return 0;
    if (d->src_va == 0u || d->dst_va == 0u) return 0;
    const uint32_t va_align = (sw == NVMTL_NBLIT_SW_MODE_64KB_Z_X)
                                  ? NVMTL_NBLIT_TEX_TILED_ALIGN
                                  : (ios ? NVMTL_NBLIT_IOSURFACE_ALIGN
                                         : NVMTL_NBLIT_TEX_LINEAR_ALIGN);
    if ((d->src_va % (uint64_t)va_align) != 0u ||
        (d->dst_va % (uint64_t)va_align) != 0u)
        return 0;
    if (d->src_va > UINT64_MAX - (uint64_t)sp * (uint64_t)src_h) return 0;
    if (d->dst_va > UINT64_MAX - (uint64_t)dp * (uint64_t)dst_h) return 0;
    if (ranges_overlap_u64(d->src_va, (uint64_t)sp * (uint64_t)src_h,
                           d->dst_va, (uint64_t)dp * (uint64_t)dst_h))
        return 0;

    if (gz != 1u || gx != ceil_div8_u32(dst_w) || gy != ceil_div8_u32(dst_h)) return 0;

    if (!m->chain_open) {
        if (d->src_slice != 0u || d->src_level != 0u) return 0;
        if (d->mip_levels > max_mip_levels_for(d->width, d->height)) return 0;
        m->expected_levels = d->mip_levels;
        m->expected_array = d->depth;
        m->expected_format = d->src_format;
        m->expected_sw = sw;
        m->expected_ios = ios;
        m->expected_plane = d->src_plane;
        m->expected_stride = sstr;
        m->expected_srgb = d->srgb_linear;
        m->base_w = d->width;
        m->base_h = d->height;
        m->base_slice0_va = d->src_va;
        m->l0_dst_va = d->dst_va;
        m->l0_src_pitch = sp;
        m->l0_dst_pitch = dp;
        m->last_slice = 0u;
        m->last_level = 0u;
        m->last_dst_w = dst_w;
        m->last_dst_h = dst_h;
        m->last_dst_pitch = dp;
        m->last_dst_va = d->dst_va;
        m->pending_complete =
            (d->depth == 1u && d->src_level == d->mip_levels - 2u) ? 1u : 0u;
        m->chain_open = 1u;
        m->seen = 1u;
    } else {
        if (m->pending_complete) return 0;
        if (d->src_format != m->expected_format || d->mip_levels != m->expected_levels ||
            d->depth != m->expected_array || sw != m->expected_sw ||
            ios != m->expected_ios || d->src_plane != m->expected_plane ||
            sstr != m->expected_stride || d->srgb_linear != m->expected_srgb)
            return 0;
        if (d->src_slice == m->last_slice) {
            if (m->last_level >= m->expected_levels - 2u) return 0;
            if (d->src_level != m->last_level + 1u) return 0;
            if (d->width != m->last_dst_w || d->height != m->last_dst_h) return 0;
            if (d->src_va != m->last_dst_va) return 0;
            if (sp != m->last_dst_pitch) return 0;
        } else if (d->src_slice == m->last_slice + 1u) {
            if (m->last_level != m->expected_levels - 2u) return 0;
            if (d->src_slice >= m->expected_array) return 0;
            if (d->src_level != 0u) return 0;
            if (d->width != m->base_w || d->height != m->base_h) return 0;
            uint64_t rel = 0u, exp_src = 0u, exp_dst = 0u;
            if (!mul_u64_checked((uint64_t)d->src_slice, (uint64_t)m->expected_stride, &rel))
                return 0;
            if (!add_u64_checked(m->base_slice0_va, rel, &exp_src)) return 0;
            if (!add_u64_checked(m->l0_dst_va, rel, &exp_dst)) return 0;
            if (d->src_va != exp_src || d->dst_va != exp_dst) return 0;
            if (sp != m->l0_src_pitch || dp != m->l0_dst_pitch) return 0;
        } else {
            return 0;
        }
        m->last_slice = d->src_slice;
        m->last_level = d->src_level;
        m->last_dst_w = dst_w;
        m->last_dst_h = dst_h;
        m->last_dst_pitch = dp;
        m->last_dst_va = d->dst_va;
        m->pending_complete = (d->src_slice == m->expected_array - 1u &&
                               d->src_level == m->expected_levels - 2u) ? 1u : 0u;
    }

    info->mipmap_mip_levels = d->mip_levels;
    info->mipmap_array_length = d->depth;
    info->mipmap_srgb_linear = d->srgb_linear ? 1u : 0u;
    info->mipmap_dispatches++;
    return 1;
}

static int verify_copy_semantics(const nvmtl_native_blit_desc *d,
                                 uint32_t gx, uint32_t gy, uint32_t gz,
                                 nvmtl_native_blit_ib_verify_info *info)
{
    if (d->width == 0u || d->height == 0u ||
        d->width > NVMTL_NBLIT_TEX_MAX_DIM || d->height > NVMTL_NBLIT_TEX_MAX_DIM)
        return 0;
    if (d->depth != 1u || d->mip_levels != 1u || d->sample_count != 1u) return 0;
    if (d->srgb_linear != 0u) return 0;
    if (gz != 1u) return 0;

    if (d->op == NVMTL_NBLIT_DESC_OP_BUF_TO_TEX) {
        if (d->src_format != 0u) return 0;
        nvmtl_nblit_v_tex_side dst;
        if (!verify_tex_side(d->dst_format, d->dst_x, d->dst_y, d->width, d->height,
                             d->dst_sw_mode, d->dst_plane, d->dst_iosurface,
                             d->dst_bytes_per_row, d->dst_bytes_per_image, d->dst_va, &dst))
            return 0;
        if (d->src_x != 0u || d->src_y != 0u || d->src_level != 0u || d->src_slice != 0u)
            return 0;
        if (d->src_sw_mode != 0u || d->src_plane != 0u || d->src_iosurface != 0u)
            return 0;
        if (d->dst_level >= NVMTL_NBLIT_TEX_MAX_MIP_LEVELS ||
            d->dst_slice >= NVMTL_NBLIT_TEX_MAX_ARRAY_SLICES)
            return 0;
        if (!verify_buf_side(d->src_bytes_per_row, d->src_bytes_per_image, d->src_va,
                             dst.row_bytes, dst.blocks_y, dst.bytes_per_block))
            return 0;
        if (gx != ceil_div8_u32(dst.blocks_x) || gy != ceil_div8_u32(dst.blocks_y))
            return 0;
        info->compute_buf_to_tex_dispatches++;
        info->compute_blit_dispatches++;
        return 1;
    }

    if (d->op == NVMTL_NBLIT_DESC_OP_TEX_TO_BUF) {
        if (d->dst_format != 0u) return 0;
        nvmtl_nblit_v_tex_side src;
        if (!verify_tex_side(d->src_format, d->src_x, d->src_y, d->width, d->height,
                             d->src_sw_mode, d->src_plane, d->src_iosurface,
                             d->src_bytes_per_row, d->src_bytes_per_image, d->src_va, &src))
            return 0;
        if (d->dst_x != 0u || d->dst_y != 0u || d->dst_level != 0u || d->dst_slice != 0u)
            return 0;
        if (d->dst_sw_mode != 0u || d->dst_plane != 0u || d->dst_iosurface != 0u)
            return 0;
        if (d->src_level >= NVMTL_NBLIT_TEX_MAX_MIP_LEVELS ||
            d->src_slice >= NVMTL_NBLIT_TEX_MAX_ARRAY_SLICES)
            return 0;
        if (!verify_buf_side(d->dst_bytes_per_row, d->dst_bytes_per_image, d->dst_va,
                             src.row_bytes, src.blocks_y, src.bytes_per_block))
            return 0;
        if (gx != ceil_div8_u32(src.blocks_x) || gy != ceil_div8_u32(src.blocks_y))
            return 0;
        info->compute_tex_to_buf_dispatches++;
        info->compute_blit_dispatches++;
        return 1;
    }

    if (d->op == NVMTL_NBLIT_DESC_OP_TEX_TO_TEX) {
        if (!nvmtl_nblit_formats_copy_compatible((nvmtl_native_blit_format)d->src_format,
                                                 (nvmtl_native_blit_format)d->dst_format))
            return 0;
        nvmtl_nblit_v_tex_side src, dst;
        if (!verify_tex_side(d->src_format, d->src_x, d->src_y, d->width, d->height,
                             d->src_sw_mode, d->src_plane, d->src_iosurface,
                             d->src_bytes_per_row, d->src_bytes_per_image, d->src_va, &src))
            return 0;
        if (!verify_tex_side(d->dst_format, d->dst_x, d->dst_y, d->width, d->height,
                             d->dst_sw_mode, d->dst_plane, d->dst_iosurface,
                             d->dst_bytes_per_row, d->dst_bytes_per_image, d->dst_va, &dst))
            return 0;
        if (src.bytes_per_block != dst.bytes_per_block ||
            src.block_w != dst.block_w || src.block_h != dst.block_h ||
            src.blocks_x != dst.blocks_x || src.blocks_y != dst.blocks_y)
            return 0;
        if (d->src_level >= NVMTL_NBLIT_TEX_MAX_MIP_LEVELS ||
            d->dst_level >= NVMTL_NBLIT_TEX_MAX_MIP_LEVELS ||
            d->src_slice >= NVMTL_NBLIT_TEX_MAX_ARRAY_SLICES ||
            d->dst_slice >= NVMTL_NBLIT_TEX_MAX_ARRAY_SLICES)
            return 0;
        if (gx != ceil_div8_u32(src.blocks_x) || gy != ceil_div8_u32(src.blocks_y))
            return 0;
        if (v_tex_regions_overlap(&src, &dst)) return 0;
        info->compute_tex_to_tex_dispatches++;
        info->compute_blit_dispatches++;
        return 1;
    }

    return 0;
}

nvmtl_native_blit_status nvmtl_nblit_verify_ib(const uint32_t *ib, size_t dwords,
                                               nvmtl_native_blit_ib_verify_info *out_info,
                                               size_t *bad_at)
{
    if (bad_at) *bad_at = 0u;
    if (!ib || dwords == 0u) return NVMTL_NBLIT_ERR_ARG;

    nvmtl_native_blit_ib_verify_info info;
    memset(&info, 0, sizeof info);

#define NBLIT_VFAIL(pos) \
    do { \
        if (bad_at) *bad_at = (pos); \
        if (out_info) *out_info = info; \
        return NVMTL_NBLIT_ERR_INVALID_IB; \
    } while (0)

    enum { VST_IDLE = 0, VST_EXPECT_USER_DATA = 1, VST_EXPECT_DISPATCH = 2 };
    int state = VST_IDLE;
    int pending_cs_flush = 0;
    int flush_after_dispatch = 0;
    int flush_follows_mipgen = 0;
    int expect_event_write = 0;
    int expect_mip_continuation = 0;
    int last_pair_c381 = 0;
    int triplet_pre_pair_c381 = 0;
    int triplet_forced_mipgen = 0;
    int last_dispatch_was_mipgen = 0;

    nvmtl_nblit_v_mip_state mip;
    memset(&mip, 0, sizeof mip);

    uint32_t cur_raw[NVMTL_NBLIT_DESC_DWORDS];
    memset(cur_raw, 0, sizeof cur_raw);
    nvmtl_native_blit_desc cur_desc;
    memset(&cur_desc, 0, sizeof cur_desc);

    size_t i = 0u;
    while (i < dwords) {
        const uint32_t h = ib[i];

        /* The 0xFFFF1000 tail terminator is a legal 2-dword pair only at the exact end. */
        if (h == NVMTL_NBLIT_TAIL_NOP_WORD) {
            if (dwords - i != 2u || ib[i + 1u] != NVMTL_NBLIT_TAIL_NOP_WORD)
                NBLIT_VFAIL(i);
            if (state != VST_IDLE || pending_cs_flush || expect_event_write ||
                expect_mip_continuation || mip.chain_open)
                NBLIT_VFAIL(i);
            info.saw_tail_nop_pair = 1;
            info.tail_nop_pairs++;
            info.nop_packets += 2u;
            info.total_packets += 2u;
            i += 2u;
            break;
        }

        const uint32_t type = (h >> 30) & 3u;
        if (type != NVMTL_NBLIT_PKT3_TYPE3) NBLIT_VFAIL(i);
        if ((h & 1u) != 0u) NBLIT_VFAIL(i); /* predicate bit forbidden */

        const uint32_t op = (h >> 8) & 0xFFu;
        const uint32_t count = (h >> 16) & 0x3FFFu;
        const size_t body = (size_t)count + 1u;     /* payload dwords after header */
        const size_t pkt_dwords = body + 1u;        /* header + payload */
        if (pkt_dwords > dwords - i) NBLIT_VFAIL(i);
        info.total_packets++;

        const int was_prev_pair_c381 = last_pair_c381;
        last_pair_c381 = 0;

        if (state == VST_IDLE) {
            if (expect_event_write) {
                if (op != NVMTL_NBLIT_PKT3_OP_EVENT_WRITE) NBLIT_VFAIL(i);
            } else if (pending_cs_flush) {
                if (op != NVMTL_NBLIT_PKT3_OP_ACQUIRE_MEM) NBLIT_VFAIL(i);
            } else if (expect_mip_continuation) {
                if (!(op == NVMTL_NBLIT_PKT3_OP_SET_SH_REG &&
                      h == NVMTL_NBLIT_PKT3_SET_SH_REG_NUM_THREAD_HEADER))
                    NBLIT_VFAIL(i);
            }
        }

        switch (op) {
        case NVMTL_NBLIT_PKT3_OP_DMA_DATA: {
            if (h != NVMTL_NBLIT_PKT3_DMA_DATA_HEADER) NBLIT_VFAIL(i);
            if (state != VST_IDLE || pending_cs_flush || expect_event_write ||
                expect_mip_continuation || mip.chain_open)
                NBLIT_VFAIL(i);

            const uint32_t w1 = ib[i + 1u];
            if (w1 != NVMTL_NBLIT_DMA_W1_MEC_COPY_L2 &&
                w1 != NVMTL_NBLIT_DMA_W1_MEC_FILL_L2)
                NBLIT_VFAIL(i);
            if ((w1 & NVMTL_NBLIT_DMA_W1_PFP_CP_SYNC_BIT) != 0u) NBLIT_VFAIL(i);
            if ((w1 & ~NVMTL_NBLIT_DMA_W1_MEC_VALID_MASK) != 0u) NBLIT_VFAIL(i);

            const uint32_t src_lo = ib[i + 2u];
            const uint32_t src_hi = ib[i + 3u];
            const uint32_t dst_lo = ib[i + 4u];
            const uint32_t dst_hi = ib[i + 5u];
            const uint32_t w6 = ib[i + 6u];
            if ((w6 & NVMTL_NBLIT_DMA_W6_FORBIDDEN_MASK) != 0u) NBLIT_VFAIL(i);
            if ((w6 & ~NVMTL_NBLIT_DMA_W6_ALLOWED_MASK) != 0u) NBLIT_VFAIL(i);
            const uint32_t bc = w6 & NVMTL_NBLIT_DMA_W6_BYTE_COUNT_MASK;
            if (bc == 0u || bc > NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES) NBLIT_VFAIL(i);

            const uint64_t src_va = ((uint64_t)src_hi << 32) | (uint64_t)src_lo;
            const uint64_t dst_va = ((uint64_t)dst_hi << 32) | (uint64_t)dst_lo;
            if (w1 == NVMTL_NBLIT_DMA_W1_MEC_FILL_L2) {
                if (src_hi != 0u) NBLIT_VFAIL(i);
                if (dst_va == 0u) NBLIT_VFAIL(i);
                if ((dst_va & 3u) != 0u || (bc & 3u) != 0u) NBLIT_VFAIL(i);
                if (dst_va > UINT64_MAX - (uint64_t)bc) NBLIT_VFAIL(i);
                info.fill_dma_packets++;
                info.fill_dma_bytes_total += (uint64_t)bc;
            } else {
                if (src_va == 0u || dst_va == 0u) NBLIT_VFAIL(i);
                if (src_va > UINT64_MAX - (uint64_t)bc ||
                    dst_va > UINT64_MAX - (uint64_t)bc)
                    NBLIT_VFAIL(i);
                if (ranges_overlap_u64(src_va, (uint64_t)bc, dst_va, (uint64_t)bc))
                    NBLIT_VFAIL(i);
                info.copy_dma_packets++;
                info.copy_dma_bytes_total += (uint64_t)bc;
            }
            info.dma_packets++;
            info.dma_bytes_total += (uint64_t)bc;
            i += pkt_dwords;
            break;
        }

        case NVMTL_NBLIT_PKT3_OP_EVENT_WRITE: {
            if (state != VST_IDLE || pending_cs_flush || expect_mip_continuation)
                NBLIT_VFAIL(i);
            if (mip.chain_open && !expect_event_write) NBLIT_VFAIL(i);
            if (h != NVMTL_NBLIT_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH ||
                pkt_dwords != NVMTL_NBLIT_EVENT_WRITE_DWORDS ||
                ib[i + 1u] != NVMTL_NBLIT_EVENT_WRITE_CS_PARTIAL_FLUSH)
                NBLIT_VFAIL(i);
            flush_after_dispatch = expect_event_write;
            flush_follows_mipgen = expect_event_write ? last_dispatch_was_mipgen : 0;
            last_dispatch_was_mipgen = 0;
            expect_event_write = 0;
            pending_cs_flush = 1;
            info.event_write_packets++;
            i += pkt_dwords;
            break;
        }

        case NVMTL_NBLIT_PKT3_OP_ACQUIRE_MEM: {
            if (state != VST_IDLE || expect_mip_continuation) NBLIT_VFAIL(i);
            if (mip.chain_open && !pending_cs_flush) NBLIT_VFAIL(i);
            if (h != NVMTL_NBLIT_PKT3_ACQUIRE_MEM_HEADER ||
                pkt_dwords != NVMTL_NBLIT_ACQUIRE_MEM_DWORDS)
                NBLIT_VFAIL(i);
            const uint32_t gcr = ib[i + 7u];
            if (ib[i + 1u] != 0u ||
                ib[i + 2u] != NVMTL_NBLIT_MEC_ACQUIRE_COHER_SIZE ||
                ib[i + 3u] != NVMTL_NBLIT_MEC_ACQUIRE_COHER_SIZE_HI ||
                ib[i + 4u] != 0u || ib[i + 5u] != 0u ||
                ib[i + 6u] != NVMTL_NBLIT_MEC_ACQUIRE_POLL_INTERVAL)
                NBLIT_VFAIL(i);
            if (gcr != NVMTL_NBLIT_GCR_FULL_COMPUTE &&
                gcr != NVMTL_NBLIT_GCR_FULL_WITH_GLM)
                NBLIT_VFAIL(i);

            info.acquire_mem_packets++;
            if (gcr == NVMTL_NBLIT_GCR_FULL_COMPUTE) info.c381_acquire_mem_packets++;
            else info.c3b1_acquire_mem_packets++;

            if (pending_cs_flush) {
                if (flush_after_dispatch && gcr != NVMTL_NBLIT_GCR_FULL_COMPUTE)
                    NBLIT_VFAIL(i);
                info.barrier_pairs++;
                if (flush_follows_mipgen) {
                    info.mipmap_barriers++;
                    if (mip.pending_complete) {
                        mip.chain_open = 0u;
                        mip.pending_complete = 0u;
                        info.mipmap_chains_verified++;
                    } else {
                        expect_mip_continuation = 1;
                    }
                }
                pending_cs_flush = 0;
                flush_after_dispatch = 0;
                flush_follows_mipgen = 0;
                if (gcr == NVMTL_NBLIT_GCR_FULL_COMPUTE) last_pair_c381 = 1;
            } else {
                info.standalone_acquire_mem++;
            }
            info.barriers_total = info.barrier_pairs + info.standalone_acquire_mem;
            i += pkt_dwords;
            break;
        }

        case NVMTL_NBLIT_PKT3_OP_SET_SH_REG: {
            if (state == VST_IDLE) {
                if (h != NVMTL_NBLIT_PKT3_SET_SH_REG_NUM_THREAD_HEADER) NBLIT_VFAIL(i);
                if (pending_cs_flush || expect_event_write) NBLIT_VFAIL(i);
                if (mip.chain_open && !expect_mip_continuation) NBLIT_VFAIL(i);
                if (pkt_dwords != NVMTL_NBLIT_SET_SH_REG_NUM_THREAD_DWORDS) NBLIT_VFAIL(i);
                if (ib[i + 1u] != NVMTL_NBLIT_SH_REG_COMPUTE_NUM_THREAD_X) NBLIT_VFAIL(i);
                const uint32_t tx = ib[i + 2u];
                const uint32_t ty = ib[i + 3u];
                const uint32_t tz = ib[i + 4u];
                if (tx != NVMTL_NBLIT_THREAD_GROUP_X ||
                    ty != NVMTL_NBLIT_THREAD_GROUP_Y ||
                    tz != NVMTL_NBLIT_THREAD_GROUP_Z)
                    NBLIT_VFAIL(i);
                triplet_pre_pair_c381 = was_prev_pair_c381;
                triplet_forced_mipgen = expect_mip_continuation;
                expect_mip_continuation = 0;
                info.set_sh_reg_packets++;
                state = VST_EXPECT_USER_DATA;
                i += pkt_dwords;
            } else if (state == VST_EXPECT_USER_DATA) {
                if (h != NVMTL_NBLIT_PKT3_SET_SH_REG_USER_DATA_HEADER) NBLIT_VFAIL(i);
                if (pkt_dwords != NVMTL_NBLIT_SET_SH_REG_USER_DATA_DWORDS) NBLIT_VFAIL(i);
                if (ib[i + 1u] != NVMTL_NBLIT_SH_REG_COMPUTE_USER_DATA_0) NBLIT_VFAIL(i);
                memcpy(cur_raw, ib + i + 2u, NVMTL_NBLIT_DESC_DWORDS * sizeof(uint32_t));
                if (nvmtl_nblit_decode_desc(cur_raw, &cur_desc) != NVMTL_NBLIT_OK)
                    NBLIT_VFAIL(i);
                if (!verify_desc_raw(cur_raw, &cur_desc)) NBLIT_VFAIL(i);
                info.set_sh_reg_packets++;
                state = VST_EXPECT_DISPATCH;
                i += pkt_dwords;
            } else {
                NBLIT_VFAIL(i);
            }
            break;
        }

        case NVMTL_NBLIT_PKT3_OP_DISPATCH_DIRECT: {
            if (state != VST_EXPECT_DISPATCH) NBLIT_VFAIL(i);
            if (h != NVMTL_NBLIT_PKT3_DISPATCH_DIRECT_HEADER ||
                pkt_dwords != NVMTL_NBLIT_DISPATCH_DIRECT_DWORDS)
                NBLIT_VFAIL(i);
            const uint32_t gx = ib[i + 1u];
            const uint32_t gy = ib[i + 2u];
            const uint32_t gz = ib[i + 3u];
            const uint32_t initiator = ib[i + 4u];
            if (gx == 0u || gy == 0u || gz == 0u) NBLIT_VFAIL(i);
            if (initiator != NVMTL_NBLIT_DISPATCH_INITIATOR_COMPUTE) NBLIT_VFAIL(i);

            if (triplet_forced_mipgen && cur_desc.op != NVMTL_NBLIT_DESC_OP_MIP_GEN)
                NBLIT_VFAIL(i);
            if (cur_desc.op != NVMTL_NBLIT_DESC_OP_MIP_GEN && !triplet_pre_pair_c381)
                NBLIT_VFAIL(i);

            int ok = 0;
            switch (cur_desc.op) {
            case NVMTL_NBLIT_DESC_OP_FILL: {
                if (cur_desc.src_format != 0u || cur_desc.dst_format != 0u) break;
                if (cur_desc.fill_length == 0u) break;
                if (cur_desc.dst_va == 0u ||
                    cur_desc.dst_va > UINT64_MAX - cur_desc.fill_length)
                    break;
                if (cur_desc.fill_value > 0xFFu) break;
                const uint64_t expected_gx = ((cur_desc.fill_length - 1u) / 64u) + 1u;
                if (expected_gx == 0u || expected_gx > UINT32_MAX) break;
                if (gx != (uint32_t)expected_gx || gy != 1u || gz != 1u) break;
                info.compute_fill_dispatches++;
                ok = 1;
                break;
            }
            case NVMTL_NBLIT_DESC_OP_BUF_TO_TEX:
            case NVMTL_NBLIT_DESC_OP_TEX_TO_BUF:
            case NVMTL_NBLIT_DESC_OP_TEX_TO_TEX:
                ok = verify_copy_semantics(&cur_desc, gx, gy, gz, &info);
                break;
            case NVMTL_NBLIT_DESC_OP_MIP_GEN:
                ok = verify_mipgen_semantics(&cur_desc, gx, gy, gz, &mip, &info);
                break;
            default:
                break;
            }
            if (!ok) NBLIT_VFAIL(i);

            info.dispatch_direct_packets++;
            expect_event_write = 1;
            last_dispatch_was_mipgen =
                (cur_desc.op == NVMTL_NBLIT_DESC_OP_MIP_GEN) ? 1 : 0;
            state = VST_IDLE;
            triplet_forced_mipgen = 0;
            triplet_pre_pair_c381 = 0;
            i += pkt_dwords;
            break;
        }

        default:
            /* Includes NOP (not an exact tail pair), forbidden PFP/GFX opcodes, and unknown. */
            NBLIT_VFAIL(i);
        }
    }

    if (state != VST_IDLE) NBLIT_VFAIL(dwords);
    if (pending_cs_flush) NBLIT_VFAIL(dwords);
    if (expect_event_write) NBLIT_VFAIL(dwords);
    if (expect_mip_continuation) NBLIT_VFAIL(dwords);
    if (mip.chain_open || mip.pending_complete) NBLIT_VFAIL(dwords);

    info.barriers_total = info.barrier_pairs + info.standalone_acquire_mem;
    info.mipmap_chain_complete = (mip.seen && !mip.chain_open) ? 1u : 0u;
    if (out_info) *out_info = info;
    if (bad_at) *bad_at = 0u;
    return NVMTL_NBLIT_OK;

#undef NBLIT_VFAIL
}

nvmtl_native_blit_status nvmtl_nblit_verify_ib_safe(const uint32_t *ib, size_t dwords,
                                                    nvmtl_native_blit_ib_verify_info *out_info,
                                                    size_t *bad_at)
{
    nvmtl_native_blit_ib_verify_info info;
    memset(&info, 0, sizeof info);
    nvmtl_native_blit_status st = nvmtl_nblit_verify_ib(ib, dwords, &info, bad_at);
    if (st != NVMTL_NBLIT_OK) return st;
    if (info.set_sh_reg_packets != 0u || info.dispatch_direct_packets != 0u ||
        info.compute_fill_dispatches != 0u || info.compute_blit_dispatches != 0u ||
        info.compute_buf_to_tex_dispatches != 0u || info.compute_tex_to_buf_dispatches != 0u ||
        info.compute_tex_to_tex_dispatches != 0u || info.mipmap_dispatches != 0u) {
        if (bad_at) *bad_at = 0u;
        if (out_info) *out_info = info;
        return NVMTL_NBLIT_ERR_UNSUPPORTED_OP;
    }
    if (out_info) *out_info = info;
    return NVMTL_NBLIT_OK;
}

nvmtl_native_blit_status nvmtl_nblit_verify_mipmap_chain(const uint32_t *ib, size_t dwords,
                                                         uint32_t mip_levels,
                                                         uint32_t array_length,
                                                         nvmtl_native_blit_ib_verify_info *out_info,
                                                         size_t *bad_at)
{
    if (bad_at) *bad_at = 0u;
    if (mip_levels < 2u || mip_levels > NVMTL_NBLIT_TEX_MAX_MIP_LEVELS)
        return NVMTL_NBLIT_ERR_ARG;
    if (array_length == 0u || array_length > NVMTL_NBLIT_TEX_MAX_ARRAY_SLICES)
        return NVMTL_NBLIT_ERR_ARG;

    nvmtl_native_blit_ib_verify_info info;
    memset(&info, 0, sizeof info);
    nvmtl_native_blit_status st = nvmtl_nblit_verify_ib(ib, dwords, &info, bad_at);
    if (st != NVMTL_NBLIT_OK) {
        if (out_info) *out_info = info;
        return st;
    }

    const uint64_t passes = (uint64_t)(mip_levels - 1u) * (uint64_t)array_length;
    int ok = 1;
    if (info.mipmap_chain_complete != 1u || info.mipmap_chains_verified != 1u) ok = 0;
    if (info.mipmap_mip_levels != mip_levels || info.mipmap_array_length != array_length) ok = 0;
    if ((uint64_t)info.mipmap_dispatches != passes ||
        (uint64_t)info.mipmap_barriers != passes) ok = 0;
    if ((uint64_t)info.barrier_pairs != passes || info.standalone_acquire_mem != 0u) ok = 0;
    if ((uint64_t)info.barriers_total != passes) ok = 0;
    if ((uint64_t)info.event_write_packets != passes ||
        (uint64_t)info.acquire_mem_packets != passes) ok = 0;
    if ((uint64_t)info.c381_acquire_mem_packets != passes ||
        info.c3b1_acquire_mem_packets != 0u) ok = 0;
    if ((uint64_t)info.dispatch_direct_packets != passes ||
        (uint64_t)info.set_sh_reg_packets != passes * 2u) ok = 0;
    if (info.dma_packets != 0u || info.dma_bytes_total != 0u) ok = 0;
    if (info.compute_fill_dispatches != 0u || info.compute_blit_dispatches != 0u ||
        info.compute_buf_to_tex_dispatches != 0u ||
        info.compute_tex_to_buf_dispatches != 0u ||
        info.compute_tex_to_tex_dispatches != 0u) ok = 0;
    if ((uint64_t)info.total_packets != passes * 5u + (uint64_t)info.nop_packets) ok = 0;
    if (info.nop_packets != (info.saw_tail_nop_pair ? 2u : 0u)) ok = 0;
    if (info.tail_nop_pairs != (info.saw_tail_nop_pair ? 1u : 0u)) ok = 0;

    if (out_info) *out_info = info;
    if (!ok) {
        if (bad_at) *bad_at = dwords;
        return NVMTL_NBLIT_ERR_INVALID_IB;
    }
    return NVMTL_NBLIT_OK;
}


/* ---- Pure-C11 Reference CPU Evaluator (synthetic offline tests only) ------ */

static uint16_t nblit_load_u16_le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void nblit_store_u16_le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static uint32_t nblit_load_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void nblit_store_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static float nblit_load_float_le(const uint8_t *p)
{
    const uint32_t bits = nblit_load_u32_le(p);
    float f;
    memcpy(&f, &bits, sizeof f);
    return f;
}

static void nblit_store_float_le(uint8_t *p, float f)
{
    uint32_t bits;
    memcpy(&bits, &f, sizeof bits);
    nblit_store_u32_le(p, bits);
}

float nvmtl_nblit_half_to_float(uint16_t half_bits)
{
    const uint32_t sign = (uint32_t)(half_bits & 0x8000u) << 16;
    const uint32_t exp = (half_bits >> 10) & 0x1Fu;
    const uint32_t mant = half_bits & 0x3FFu;
    uint32_t fbits;

    if (exp == 0u) {
        if (mant == 0u) {
            fbits = sign;
        } else {
            int e = -14;
            uint32_t m = mant;
            while ((m & 0x400u) == 0u) {
                m <<= 1;
                e--;
            }
            m &= 0x3FFu;
            fbits = sign | ((uint32_t)(e + 127) << 23) | (m << 13);
        }
    } else if (exp == 31u) {
        fbits = sign | 0x7F800000u | (mant << 13);
    } else {
        fbits = sign | ((exp - 15u + 127u) << 23) | (mant << 13);
    }

    float out;
    memcpy(&out, &fbits, sizeof out);
    return out;
}

uint16_t nvmtl_nblit_float_to_half(float value)
{
    uint32_t fbits;
    memcpy(&fbits, &value, sizeof fbits);
    const uint16_t sign = (uint16_t)((fbits >> 16) & 0x8000u);
    const uint32_t exp = (fbits >> 23) & 0xFFu;
    const uint32_t mant = fbits & 0x7FFFFFu;

    if (exp == 0xFFu) {
        if (mant == 0u) return (uint16_t)(sign | 0x7C00u); /* infinity */
        uint16_t payload = (uint16_t)(mant >> 13);
        if (payload == 0u) payload = 0x200u;
        return (uint16_t)(sign | 0x7C00u | payload); /* NaN */
    }

    const int32_t e = (int32_t)exp - 112; /* half exponent (biased by 15) */
    if (e >= 31) return (uint16_t)(sign | 0x7C00u);     /* overflow -> inf */
    if (e <= 0) {
        if (e < -10) return sign;                       /* underflow -> signed zero */
        const uint32_t sig = mant | 0x800000u;
        const int shift = 14 - e;                       /* 14..24 */
        const uint32_t half_bit = 1u << (shift - 1);
        const uint32_t rem_mask = (1u << shift) - 1u;
        const uint32_t rem = sig & rem_mask;
        uint32_t m = sig >> shift;
        if (rem > half_bit || (rem == half_bit && (m & 1u) != 0u)) m++;
        return (uint16_t)(sign | (uint16_t)m);
    }

    uint32_t half_exp = (uint32_t)e;
    uint32_t m = mant >> 13;
    const uint32_t rem = mant & 0x1FFFu;
    if (rem > 0x1000u || (rem == 0x1000u && (m & 1u) != 0u)) {
        m++;
        if (m == 0x400u) {
            m = 0u;
            half_exp++;
            if (half_exp >= 31u) return (uint16_t)(sign | 0x7C00u);
        }
    }
    return (uint16_t)(sign | ((uint16_t)half_exp << 10) | (uint16_t)m);
}

static double nblit_srgb_u8_to_linear(uint8_t c)
{
    const double s = (double)c / 255.0;
    if (s <= 0.04045) return s / 12.92;
    return pow((s + 0.055) / 1.055, 2.4);
}

static uint8_t nblit_linear_to_srgb_u8(double l)
{
    if (l <= 0.0) return 0u;
    if (l >= 1.0) return 255u;
    const double s = (l <= 0.0031308) ? (12.92 * l)
                                      : (1.055 * pow(l, 1.0 / 2.4) - 0.055);
    long v = (long)floor(s * 255.0 + 0.5);
    if (v < 0) v = 0;
    if (v > 255) v = 255;
    return (uint8_t)v;
}

static uint8_t nblit_linear_u8_to_srgb_u8(uint8_t c)
{
    return nblit_linear_to_srgb_u8((double)c / 255.0);
}

static uint8_t nblit_srgb_u8_to_linear_u8(uint8_t c)
{
    const double l = nblit_srgb_u8_to_linear(c);
    long v = (long)floor(l * 255.0 + 0.5);
    if (v < 0) v = 0;
    if (v > 255) v = 255;
    return (uint8_t)v;
}

static uint8_t nblit_avg4_u8(uint8_t a, uint8_t b, uint8_t c, uint8_t d)
{
    return (uint8_t)(((uint32_t)a + (uint32_t)b + (uint32_t)c + (uint32_t)d + 2u) >> 2);
}

nvmtl_native_blit_status nvmtl_nblit_ref_fill_buffer(uint8_t *buf, size_t buf_size,
                                                     uint64_t offset, uint64_t length,
                                                     uint8_t value)
{
    if (!buf) return NVMTL_NBLIT_ERR_ARG;
    if (length == 0u) return NVMTL_NBLIT_ERR_ZERO_LENGTH;
    if (offset > (uint64_t)buf_size || length > (uint64_t)buf_size - offset)
        return NVMTL_NBLIT_ERR_OOB;
    memset(buf + (size_t)offset, (int)value, (size_t)length);
    return NVMTL_NBLIT_OK;
}

nvmtl_native_blit_status nvmtl_nblit_ref_copy_buffer(uint8_t *dst, size_t dst_size,
                                                     uint64_t dst_offset,
                                                     const uint8_t *src, size_t src_size,
                                                     uint64_t src_offset, uint64_t length)
{
    if (!dst || !src) return NVMTL_NBLIT_ERR_ARG;
    if (length == 0u) return NVMTL_NBLIT_ERR_ZERO_LENGTH;
    if (dst_offset > (uint64_t)dst_size || length > (uint64_t)dst_size - dst_offset)
        return NVMTL_NBLIT_ERR_OOB;
    if (src_offset > (uint64_t)src_size || length > (uint64_t)src_size - src_offset)
        return NVMTL_NBLIT_ERR_OOB;

    const uintptr_t d0 = (uintptr_t)(dst + (size_t)dst_offset);
    const uintptr_t s0 = (uintptr_t)(src + (size_t)src_offset);
    const uintptr_t d1 = d0 + (uintptr_t)length;
    const uintptr_t s1 = s0 + (uintptr_t)length;
    if (d0 < s1 && s0 < d1) return NVMTL_NBLIT_ERR_OVERLAP;

    memcpy(dst + (size_t)dst_offset, src + (size_t)src_offset, (size_t)length);
    return NVMTL_NBLIT_OK;
}

nvmtl_native_blit_status nvmtl_nblit_ref_copy_buffer_to_texture(
    const uint8_t *src, size_t src_size, uint64_t src_offset,
    uint64_t src_bytes_per_row, uint64_t src_bytes_per_image,
    const nvmtl_native_blit_texture *dst_tex, uint8_t *dst_tex_data, size_t dst_tex_data_size,
    uint32_t dst_slice, uint32_t dst_level,
    uint32_t dst_x, uint32_t dst_y, uint32_t dst_z,
    uint32_t width, uint32_t height, uint32_t depth)
{
    if (!src || !dst_tex || !dst_tex_data) return NVMTL_NBLIT_ERR_ARG;
    if (width == 0u || height == 0u || depth == 0u) return NVMTL_NBLIT_ERR_ZERO_LENGTH;

    nvmtl_native_blit_tex_layout lay;
    nvmtl_native_blit_status st = texture_layout_compute(dst_tex, dst_slice, dst_level, &lay);
    if (st != NVMTL_NBLIT_OK) return st;
    if ((uint64_t)dst_tex_data_size < lay.total_size) return NVMTL_NBLIT_ERR_OOB;

    nvmtl_nblit_tex_rect_plan rect;
    st = validate_tex_rect(dst_tex, &lay, dst_x, dst_y, dst_z, width, height, depth, &rect);
    if (st != NVMTL_NBLIT_OK) return st;

    const nvmtl_native_blit_format_info *dfi = nvmtl_nblit_format_info(dst_tex->format);
    if (!dfi) return NVMTL_NBLIT_ERR_FORMAT;

    nvmtl_native_blit_buffer sb;
    sb.gpu_va = 1u;
    sb.size_bytes = (uint64_t)src_size;
    uint64_t va_unused = 0u, image_bytes = 0u;
    st = validate_buffer_rect(&sb, src_offset, src_bytes_per_row, src_bytes_per_image,
                              rect.rect_row_bytes, rect.blocks_y, rect.bytes_per_block,
                              &va_unused, &image_bytes);
    if (st != NVMTL_NBLIT_OK) return st;

    const uint64_t sbase = src_offset;
    const uint64_t dbase = lay.slice_offset + lay.level_offset +
                           (uint64_t)rect.y_blocks * (uint64_t)lay.row_pitch +
                           (uint64_t)rect.x_blocks * (uint64_t)rect.bytes_per_block;
    for (uint32_t br = 0u; br < rect.blocks_y; br++) {
        const uint64_t s_off = sbase + (uint64_t)br * src_bytes_per_row;
        const uint64_t d_off = dbase + (uint64_t)br * (uint64_t)lay.row_pitch;
        if (s_off > (uint64_t)src_size ||
            (uint64_t)rect.rect_row_bytes > (uint64_t)src_size - s_off)
            return NVMTL_NBLIT_ERR_OOB;
        if (d_off > (uint64_t)dst_tex_data_size ||
            (uint64_t)rect.rect_row_bytes > (uint64_t)dst_tex_data_size - d_off)
            return NVMTL_NBLIT_ERR_OOB;
        memcpy(dst_tex_data + (size_t)d_off, src + (size_t)s_off, rect.rect_row_bytes);
    }
    (void)image_bytes;
    return NVMTL_NBLIT_OK;
}

nvmtl_native_blit_status nvmtl_nblit_ref_copy_texture_to_buffer(
    const nvmtl_native_blit_texture *src_tex, const uint8_t *src_tex_data,
    size_t src_tex_data_size,
    uint32_t src_slice, uint32_t src_level,
    uint32_t src_x, uint32_t src_y, uint32_t src_z,
    uint32_t width, uint32_t height, uint32_t depth,
    uint8_t *dst, size_t dst_size, uint64_t dst_offset,
    uint64_t dst_bytes_per_row, uint64_t dst_bytes_per_image)
{
    if (!src_tex || !src_tex_data || !dst) return NVMTL_NBLIT_ERR_ARG;
    if (width == 0u || height == 0u || depth == 0u) return NVMTL_NBLIT_ERR_ZERO_LENGTH;

    nvmtl_native_blit_tex_layout lay;
    nvmtl_native_blit_status st = texture_layout_compute(src_tex, src_slice, src_level, &lay);
    if (st != NVMTL_NBLIT_OK) return st;
    if ((uint64_t)src_tex_data_size < lay.total_size) return NVMTL_NBLIT_ERR_OOB;

    nvmtl_nblit_tex_rect_plan rect;
    st = validate_tex_rect(src_tex, &lay, src_x, src_y, src_z, width, height, depth, &rect);
    if (st != NVMTL_NBLIT_OK) return st;

    const nvmtl_native_blit_format_info *sfi = nvmtl_nblit_format_info(src_tex->format);
    if (!sfi) return NVMTL_NBLIT_ERR_FORMAT;

    nvmtl_native_blit_buffer db;
    db.gpu_va = 1u;
    db.size_bytes = (uint64_t)dst_size;
    uint64_t va_unused = 0u, image_bytes = 0u;
    st = validate_buffer_rect(&db, dst_offset, dst_bytes_per_row, dst_bytes_per_image,
                              rect.rect_row_bytes, rect.blocks_y, rect.bytes_per_block,
                              &va_unused, &image_bytes);
    if (st != NVMTL_NBLIT_OK) return st;

    const uint64_t sbase = lay.slice_offset + lay.level_offset +
                           (uint64_t)rect.y_blocks * (uint64_t)lay.row_pitch +
                           (uint64_t)rect.x_blocks * (uint64_t)rect.bytes_per_block;
    for (uint32_t br = 0u; br < rect.blocks_y; br++) {
        const uint64_t s_off = sbase + (uint64_t)br * (uint64_t)lay.row_pitch;
        const uint64_t d_off = dst_offset + (uint64_t)br * dst_bytes_per_row;
        if (s_off > (uint64_t)src_tex_data_size ||
            (uint64_t)rect.rect_row_bytes > (uint64_t)src_tex_data_size - s_off)
            return NVMTL_NBLIT_ERR_OOB;
        if (d_off > (uint64_t)dst_size ||
            (uint64_t)rect.rect_row_bytes > (uint64_t)dst_size - d_off)
            return NVMTL_NBLIT_ERR_OOB;
        memcpy(dst + (size_t)d_off, src_tex_data + (size_t)s_off, rect.rect_row_bytes);
    }
    (void)image_bytes;
    return NVMTL_NBLIT_OK;
}

nvmtl_native_blit_status nvmtl_nblit_ref_copy_texture_to_texture(
    const nvmtl_native_blit_texture *src_tex, const uint8_t *src_tex_data,
    size_t src_tex_data_size,
    uint32_t src_slice, uint32_t src_level,
    uint32_t src_x, uint32_t src_y, uint32_t src_z,
    const nvmtl_native_blit_texture *dst_tex, uint8_t *dst_tex_data,
    size_t dst_tex_data_size,
    uint32_t dst_slice, uint32_t dst_level,
    uint32_t dst_x, uint32_t dst_y, uint32_t dst_z,
    uint32_t width, uint32_t height, uint32_t depth)
{
    if (!src_tex || !src_tex_data || !dst_tex || !dst_tex_data)
        return NVMTL_NBLIT_ERR_ARG;
    if (width == 0u || height == 0u || depth == 0u) return NVMTL_NBLIT_ERR_ZERO_LENGTH;

    nvmtl_native_blit_status st = texture_validate_basic(src_tex);
    if (st != NVMTL_NBLIT_OK) return st;
    st = texture_validate_basic(dst_tex);
    if (st != NVMTL_NBLIT_OK) return st;

    if (src_tex->sample_count != dst_tex->sample_count ||
        src_tex->sample_count != 1u || dst_tex->sample_count != 1u)
        return NVMTL_NBLIT_ERR_SAMPLE_COUNT;
    if (!nvmtl_nblit_formats_copy_compatible(src_tex->format, dst_tex->format))
        return NVMTL_NBLIT_ERR_FORMAT_MISMATCH;

    nvmtl_native_blit_tex_layout slay, dlay;
    st = texture_layout_compute(src_tex, src_slice, src_level, &slay);
    if (st != NVMTL_NBLIT_OK) return st;
    st = texture_layout_compute(dst_tex, dst_slice, dst_level, &dlay);
    if (st != NVMTL_NBLIT_OK) return st;
    if ((uint64_t)src_tex_data_size < slay.total_size ||
        (uint64_t)dst_tex_data_size < dlay.total_size)
        return NVMTL_NBLIT_ERR_OOB;

    nvmtl_nblit_tex_rect_plan srect, drect;
    st = validate_tex_rect(src_tex, &slay, src_x, src_y, src_z, width, height, depth, &srect);
    if (st != NVMTL_NBLIT_OK) return st;
    st = validate_tex_rect(dst_tex, &dlay, dst_x, dst_y, dst_z, width, height, depth, &drect);
    if (st != NVMTL_NBLIT_OK) return st;

    const int s_ios = (src_tex->flags & NVMTL_BLIT_TEX_IOSURFACE) != 0u ? 1 : 0;
    const int d_ios = (dst_tex->flags & NVMTL_BLIT_TEX_IOSURFACE) != 0u ? 1 : 0;
    if (s_ios && d_ios && src_tex->surface_id == dst_tex->surface_id &&
        src_tex->plane == dst_tex->plane && src_tex->gpu_va == dst_tex->gpu_va &&
        src_slice == dst_slice && src_level == dst_level) {
        if (srect.x_blocks < drect.x_blocks + drect.blocks_x &&
            drect.x_blocks < srect.x_blocks + srect.blocks_x &&
            srect.y_blocks < drect.y_blocks + drect.blocks_y &&
            drect.y_blocks < srect.y_blocks + srect.blocks_y)
            return NVMTL_NBLIT_ERR_OVERLAP;
    }

    if (tex_regions_overlap(src_tex, &slay, srect.x_blocks, srect.y_blocks,
                            srect.blocks_x, srect.blocks_y,
                            dst_tex, &dlay, drect.x_blocks, drect.y_blocks,
                            drect.blocks_x, drect.blocks_y))
        return NVMTL_NBLIT_ERR_OVERLAP;

    const nvmtl_native_blit_format_info *sfi = nvmtl_nblit_format_info(src_tex->format);
    const nvmtl_native_blit_format_info *dfi = nvmtl_nblit_format_info(dst_tex->format);
    if (!sfi || !dfi) return NVMTL_NBLIT_ERR_FORMAT;

    const uint64_t sbase0 = slay.slice_offset + slay.level_offset;
    const uint64_t dbase0 = dlay.slice_offset + dlay.level_offset;

    if (src_tex->format == dst_tex->format) {
        const uint32_t row_bytes = srect.rect_row_bytes;
        for (uint32_t br = 0u; br < srect.blocks_y; br++) {
            const uint64_t s_off = sbase0 +
                                   (uint64_t)(srect.y_blocks + br) * (uint64_t)slay.row_pitch +
                                   (uint64_t)srect.x_blocks * (uint64_t)srect.bytes_per_block;
            const uint64_t d_off = dbase0 +
                                   (uint64_t)(drect.y_blocks + br) * (uint64_t)dlay.row_pitch +
                                   (uint64_t)drect.x_blocks * (uint64_t)drect.bytes_per_block;
            if (s_off > (uint64_t)src_tex_data_size ||
                (uint64_t)row_bytes > (uint64_t)src_tex_data_size - s_off)
                return NVMTL_NBLIT_ERR_OOB;
            if (d_off > (uint64_t)dst_tex_data_size ||
                (uint64_t)row_bytes > (uint64_t)dst_tex_data_size - d_off)
                return NVMTL_NBLIT_ERR_OOB;
            memcpy(dst_tex_data + (size_t)d_off, src_tex_data + (size_t)s_off, row_bytes);
        }
        return NVMTL_NBLIT_OK;
    }

    if (sfi->copy_class == NVMTL_NBLIT_COPY_CLASS_RGBA8 &&
        dfi->copy_class == NVMTL_NBLIT_COPY_CLASS_RGBA8) {
        for (uint32_t br = 0u; br < srect.blocks_y; br++) {
            for (uint32_t bc = 0u; bc < srect.blocks_x; bc++) {
                const uint64_t s_off = sbase0 +
                    (uint64_t)(srect.y_blocks + br) * (uint64_t)slay.row_pitch +
                    (uint64_t)(srect.x_blocks + bc) * 4u;
                const uint64_t d_off = dbase0 +
                    (uint64_t)(drect.y_blocks + br) * (uint64_t)dlay.row_pitch +
                    (uint64_t)(drect.x_blocks + bc) * 4u;
                if (s_off > (uint64_t)src_tex_data_size ||
                    4u > (uint64_t)src_tex_data_size - s_off)
                    return NVMTL_NBLIT_ERR_OOB;
                if (d_off > (uint64_t)dst_tex_data_size ||
                    4u > (uint64_t)dst_tex_data_size - d_off)
                    return NVMTL_NBLIT_ERR_OOB;
                const uint8_t *sp = src_tex_data + (size_t)s_off;
                uint8_t *dp = dst_tex_data + (size_t)d_off;
                uint8_t lr, lg, lb, a;
                if (sfi->is_bgra) {
                    lb = sp[0]; lg = sp[1]; lr = sp[2]; a = sp[3];
                } else {
                    lr = sp[0]; lg = sp[1]; lb = sp[2]; a = sp[3];
                }
                if (sfi->is_srgb != dfi->is_srgb) {
                    if (dfi->is_srgb) {
                        lr = nblit_linear_u8_to_srgb_u8(lr);
                        lg = nblit_linear_u8_to_srgb_u8(lg);
                        lb = nblit_linear_u8_to_srgb_u8(lb);
                    } else {
                        lr = nblit_srgb_u8_to_linear_u8(lr);
                        lg = nblit_srgb_u8_to_linear_u8(lg);
                        lb = nblit_srgb_u8_to_linear_u8(lb);
                    }
                }
                if (dfi->is_bgra) {
                    dp[0] = lb; dp[1] = lg; dp[2] = lr; dp[3] = a;
                } else {
                    dp[0] = lr; dp[1] = lg; dp[2] = lb; dp[3] = a;
                }
            }
        }
        return NVMTL_NBLIT_OK;
    }

    return NVMTL_NBLIT_ERR_FORMAT_MISMATCH;
}

nvmtl_native_blit_status nvmtl_nblit_ref_generate_mipmaps(
    const nvmtl_native_blit_texture *tex, uint8_t *tex_data, size_t tex_data_size,
    uint32_t flags)
{
    if (!tex || !tex_data) return NVMTL_NBLIT_ERR_ARG;
    nvmtl_native_blit_status st = texture_validate_basic(tex);
    if (st != NVMTL_NBLIT_OK) return st;
    if (tex->mip_levels <= 1u) return NVMTL_NBLIT_ERR_MIPMAP;
    if ((flags & ~NVMTL_NBLIT_MIP_FLAGS_VALID_MASK) != 0u) return NVMTL_NBLIT_ERR_ARG;
    if ((flags & NVMTL_NBLIT_MIP_FLAG_SRGB_LINEAR) &&
        (flags & NVMTL_NBLIT_MIP_FLAG_NO_SRGB_LINEAR))
        return NVMTL_NBLIT_ERR_ARG;

    const nvmtl_native_blit_format_info *fi = nvmtl_nblit_format_info(tex->format);
    if (!fi) return NVMTL_NBLIT_ERR_FORMAT;
    if (!fi->mipmap_eligible || fi->is_depth_stencil || fi->is_compressed || fi->is_integer)
        return NVMTL_NBLIT_ERR_FORMAT;
    if (tex->sample_count != 1u) return NVMTL_NBLIT_ERR_SAMPLE_COUNT;
    if ((flags & NVMTL_NBLIT_MIP_FLAG_SRGB_LINEAR) && !fi->is_srgb)
        return NVMTL_NBLIT_ERR_ARG;
    if (fi->block_width != 1u || fi->block_height != 1u) return NVMTL_NBLIT_ERR_FORMAT;

    nvmtl_native_blit_tex_layout lay0;
    st = texture_layout_compute(tex, 0u, 0u, &lay0);
    if (st != NVMTL_NBLIT_OK) return st;
    if ((uint64_t)tex_data_size < lay0.total_size) return NVMTL_NBLIT_ERR_OOB;

    const int srgb_linear =
        (fi->is_srgb && !(flags & NVMTL_NBLIT_MIP_FLAG_NO_SRGB_LINEAR)) ? 1 : 0;
    const uint32_t bpb = fi->bytes_per_block;

    for (uint32_t s = 0u; s < tex->array_length; s++) {
        for (uint32_t k = 0u; k + 1u < tex->mip_levels; k++) {
            nvmtl_native_blit_tex_layout sl, dl;
            st = texture_layout_compute(tex, s, k, &sl);
            if (st != NVMTL_NBLIT_OK) return st;
            st = texture_layout_compute(tex, s, k + 1u, &dl);
            if (st != NVMTL_NBLIT_OK) return st;
            if ((uint64_t)tex_data_size < sl.total_size ||
                (uint64_t)tex_data_size < dl.total_size)
                return NVMTL_NBLIT_ERR_OOB;

            const uint64_t sbase = sl.slice_offset + sl.level_offset;
            const uint64_t dbase = dl.slice_offset + dl.level_offset;

            for (uint32_t by = 0u; by < dl.blocks_y; by++) {
                const uint32_t sy0 = (2u * by < sl.blocks_y) ? (2u * by) : (sl.blocks_y - 1u);
                const uint32_t sy1 = (2u * by + 1u < sl.blocks_y) ? (2u * by + 1u)
                                                                   : (sl.blocks_y - 1u);
                for (uint32_t bx = 0u; bx < dl.blocks_x; bx++) {
                    const uint32_t sx0 = (2u * bx < sl.blocks_x) ? (2u * bx) : (sl.blocks_x - 1u);
                    const uint32_t sx1 = (2u * bx + 1u < sl.blocks_x) ? (2u * bx + 1u)
                                                                       : (sl.blocks_x - 1u);
                    const uint64_t r0_off = sbase + (uint64_t)sy0 * (uint64_t)sl.row_pitch;
                    const uint64_t r1_off = sbase + (uint64_t)sy1 * (uint64_t)sl.row_pitch;
                    const uint64_t c0 = (uint64_t)sx0 * (uint64_t)bpb;
                    const uint64_t c1 = (uint64_t)sx1 * (uint64_t)bpb;
                    const uint64_t d_off = dbase + (uint64_t)by * (uint64_t)dl.row_pitch +
                                           (uint64_t)bx * (uint64_t)bpb;
                    if (r1_off + c1 + bpb > (uint64_t)tex_data_size ||
                        d_off + bpb > (uint64_t)tex_data_size)
                        return NVMTL_NBLIT_ERR_OOB;
                    const uint8_t *p00 = tex_data + (size_t)(r0_off + c0);
                    const uint8_t *p01 = tex_data + (size_t)(r0_off + c1);
                    const uint8_t *p10 = tex_data + (size_t)(r1_off + c0);
                    const uint8_t *p11 = tex_data + (size_t)(r1_off + c1);
                    uint8_t *dp = tex_data + (size_t)d_off;

                    switch (tex->format) {
                    case NVMTL_NBLIT_FMT_R8_UNORM:
                        dp[0] = nblit_avg4_u8(p00[0], p01[0], p10[0], p11[0]);
                        break;
                    case NVMTL_NBLIT_FMT_RG8_UNORM:
                        for (uint32_t c = 0u; c < 2u; c++)
                            dp[c] = nblit_avg4_u8(p00[c], p01[c], p10[c], p11[c]);
                        break;
                    case NVMTL_NBLIT_FMT_RGBA8_UNORM:
                    case NVMTL_NBLIT_FMT_RGBA8_UNORM_SRGB:
                    case NVMTL_NBLIT_FMT_BGRA8_UNORM:
                    case NVMTL_NBLIT_FMT_BGRA8_UNORM_SRGB:
                        if (srgb_linear) {
                            for (uint32_t c = 0u; c < 3u; c++) {
                                const double avg =
                                    (nblit_srgb_u8_to_linear(p00[c]) +
                                     nblit_srgb_u8_to_linear(p01[c]) +
                                     nblit_srgb_u8_to_linear(p10[c]) +
                                     nblit_srgb_u8_to_linear(p11[c])) * 0.25;
                                dp[c] = nblit_linear_to_srgb_u8(avg);
                            }
                        } else {
                            for (uint32_t c = 0u; c < 3u; c++)
                                dp[c] = nblit_avg4_u8(p00[c], p01[c], p10[c], p11[c]);
                        }
                        dp[3] = nblit_avg4_u8(p00[3], p01[3], p10[3], p11[3]);
                        break;
                    case NVMTL_NBLIT_FMT_RGBA16_FLOAT:
                        for (uint32_t c = 0u; c < 4u; c++) {
                            const double sum =
                                (double)nvmtl_nblit_half_to_float(nblit_load_u16_le(p00 + c * 2u)) +
                                (double)nvmtl_nblit_half_to_float(nblit_load_u16_le(p01 + c * 2u)) +
                                (double)nvmtl_nblit_half_to_float(nblit_load_u16_le(p10 + c * 2u)) +
                                (double)nvmtl_nblit_half_to_float(nblit_load_u16_le(p11 + c * 2u));
                            const float avg = (float)(sum * 0.25);
                            nblit_store_u16_le(dp + c * 2u, nvmtl_nblit_float_to_half(avg));
                        }
                        break;
                    case NVMTL_NBLIT_FMT_RGBA32_FLOAT:
                        for (uint32_t c = 0u; c < 4u; c++) {
                            const double sum =
                                (double)nblit_load_float_le(p00 + c * 4u) +
                                (double)nblit_load_float_le(p01 + c * 4u) +
                                (double)nblit_load_float_le(p10 + c * 4u) +
                                (double)nblit_load_float_le(p11 + c * 4u);
                            const float avg = (float)(sum * 0.25);
                            nblit_store_float_le(dp + c * 4u, avg);
                        }
                        break;
                    case NVMTL_NBLIT_FMT_R32_FLOAT: {
                        const double sum =
                            (double)nblit_load_float_le(p00) +
                            (double)nblit_load_float_le(p01) +
                            (double)nblit_load_float_le(p10) +
                            (double)nblit_load_float_le(p11);
                        const float avg = (float)(sum * 0.25);
                        nblit_store_float_le(dp, avg);
                        break;
                    }
                    default:
                        return NVMTL_NBLIT_ERR_FORMAT;
                    }
                }
            }
        }
    }
    return NVMTL_NBLIT_OK;
}
