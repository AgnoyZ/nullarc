/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_render_g2.c - Native Render G2 (Item 159): Pure-C11 GFX11 (gfx1103 Phoenix)
 * 3D Graphics Pipeline Prototype (Depth/Stencil DB + VBO V# / IBO + MRT CB_COLOR0..3 +
 * Cold-State Safety Preamble + CP Packet Validator + Software 3D Z-Buffer MRT Rasterizer).
 *
 * Pure C11 (<math.h>, <string.h>). ZERO Objective-C, ZERO Vulkan, ZERO Mesa runtime,
 * ZERO IOKit calls, ZERO live GPU submissions.
 */
#include "nvmtl_native_render_g2.h"
#include "nvmtl_pm4_gfx11_render_ext.h"

#include <math.h>
#include <string.h>

/* Wave 18C W18C-NM2 (Item 273): shared GFX11 SPI_BARYC_CNTL whitelist. Binds to W18C-NM1's authoritative
 * header when present; the fallback keeps this translation unit standalone on origin/main. */
#if defined(__has_include)
#if __has_include("nvmtl_gfx11_spi_baryc.h")
#include "nvmtl_gfx11_spi_baryc.h"
#endif
#endif
#ifndef NVMTL_GFX11_SPI_BARYC_H
#define NVMTL_GFX11_SPI_BARYC_SAMPLE          0x00020000u
#define NVMTL_GFX11_SPI_BARYC_CENTER          0x00000000u
#define NVMTL_GFX11_SPI_BARYC_POS_FLOAT_MASK  0x00000F00u
#define NVMTL_GFX11_SPI_BARYC_VALID_MASK      0x00030000u
static inline int nvmtl_gfx11_spi_baryc_valid_1x_raw(uint32_t cntl) {
    return (cntl == NVMTL_GFX11_SPI_BARYC_SAMPLE ||
            cntl == NVMTL_GFX11_SPI_BARYC_CENTER) ? 1 : 0;
}
static inline __attribute__((unused)) int nvmtl_gfx11_spi_baryc_valid(uint32_t cntl, uint32_t spi_ps_input_ena) {
    if ((cntl & ~NVMTL_GFX11_SPI_BARYC_VALID_MASK) != 0u) return 0;
    if (cntl == NVMTL_GFX11_SPI_BARYC_SAMPLE) return 1;
    if (cntl == NVMTL_GFX11_SPI_BARYC_CENTER)
        return (spi_ps_input_ena & NVMTL_GFX11_SPI_BARYC_POS_FLOAT_MASK) != 0u;
    return 0;
}
#endif

/* ---- Internal Low-Level Helpers ---------------------------------------------------------------------------------- */

static uint32_t g2_f32_to_u32(float f)
{
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof u);
    return u;
}

static nvmtl_g2_status_t g2_ib_reserve(nvmtl_gfx11_ib *ib, size_t need)
{
    if (!ib || !ib->buf) return NVMTL_G2_ERR_ARG;
    if (ib->ndw > ib->cap_dw || need > ib->cap_dw - ib->ndw)
        return NVMTL_G2_ERR_OVERFLOW;
    return NVMTL_G2_OK;
}

static inline void g2_ib_push(nvmtl_gfx11_ib *ib, uint32_t w)
{
    ib->buf[ib->ndw++] = w;
}

static nvmtl_g2_status_t g2_emit_ctx_reg(nvmtl_gfx11_ib *ib, uint32_t reg, uint32_t val)
{
    if (reg < NVMTL_GFX11_CONTEXT_REG_BASE || reg >= NVMTL_GFX11_CONTEXT_REG_END || (reg & 3u) != 0u)
        return NVMTL_G2_ERR_ARG;
    nvmtl_g2_status_t st = g2_ib_reserve(ib, 3u);
    if (st != NVMTL_G2_OK) return st;
    g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 2u));
    g2_ib_push(ib, NVMTL_GFX11_CTX_IDX(reg));
    g2_ib_push(ib, val);
    return NVMTL_G2_OK;
}

static nvmtl_g2_status_t g2_emit_ctx_reg_seq(nvmtl_gfx11_ib *ib, uint32_t reg,
                                             const uint32_t *vals, uint32_t count)
{
    if (!vals || count == 0u || count > 64u) return NVMTL_G2_ERR_ARG;
    if (reg < NVMTL_GFX11_CONTEXT_REG_BASE || (reg & 3u) != 0u ||
        reg + count * 4u > NVMTL_GFX11_CONTEXT_REG_END)
        return NVMTL_G2_ERR_ARG;
    nvmtl_g2_status_t st = g2_ib_reserve(ib, (size_t)count + 2u);
    if (st != NVMTL_G2_OK) return st;
    g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, count + 1u));
    g2_ib_push(ib, NVMTL_GFX11_CTX_IDX(reg));
    for (uint32_t i = 0u; i < count; i++)
        g2_ib_push(ib, vals[i]);
    return NVMTL_G2_OK;
}

static nvmtl_g2_status_t g2_emit_sh_reg(nvmtl_gfx11_ib *ib, uint32_t reg, uint32_t val)
{
    if (reg < NVMTL_GFX11_SH_REG_BASE || reg >= NVMTL_GFX11_SH_REG_END || (reg & 3u) != 0u)
        return NVMTL_G2_ERR_ARG;
    nvmtl_g2_status_t st = g2_ib_reserve(ib, 3u);
    if (st != NVMTL_G2_OK) return st;
    g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_SH_REG, 2u));
    g2_ib_push(ib, NVMTL_GFX11_SH_IDX(reg));
    g2_ib_push(ib, val);
    return NVMTL_G2_OK;
}

static nvmtl_g2_status_t g2_emit_sh_reg_seq(nvmtl_gfx11_ib *ib, uint32_t reg,
                                            const uint32_t *vals, uint32_t count)
{
    if (!vals || count == 0u || count > 64u) return NVMTL_G2_ERR_ARG;
    if (reg < NVMTL_GFX11_SH_REG_BASE || (reg & 3u) != 0u ||
        reg + count * 4u > NVMTL_GFX11_SH_REG_END)
        return NVMTL_G2_ERR_ARG;
    nvmtl_g2_status_t st = g2_ib_reserve(ib, (size_t)count + 2u);
    if (st != NVMTL_G2_OK) return st;
    g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_SH_REG, count + 1u));
    g2_ib_push(ib, NVMTL_GFX11_SH_IDX(reg));
    for (uint32_t i = 0u; i < count; i++)
        g2_ib_push(ib, vals[i]);
    return NVMTL_G2_OK;
}

static nvmtl_g2_status_t g2_emit_ucfg_reg(nvmtl_gfx11_ib *ib, uint32_t reg, uint32_t val)
{
    if (reg < NVMTL_GFX11_UCONFIG_REG_BASE || reg >= NVMTL_GFX11_UCONFIG_REG_END || (reg & 3u) != 0u)
        return NVMTL_G2_ERR_ARG;
    nvmtl_g2_status_t st = g2_ib_reserve(ib, 3u);
    if (st != NVMTL_G2_OK) return st;
    g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG, 2u));
    g2_ib_push(ib, NVMTL_GFX11_UCFG_IDX(reg));
    g2_ib_push(ib, val);
    return NVMTL_G2_OK;
}

static nvmtl_g2_status_t g2_emit_ucfg_reg_seq(nvmtl_gfx11_ib *ib, uint32_t reg,
                                              const uint32_t *vals, uint32_t count)
{
    if (!vals || count == 0u || count > 64u) return NVMTL_G2_ERR_ARG;
    if (reg < NVMTL_GFX11_UCONFIG_REG_BASE || (reg & 3u) != 0u ||
        reg + count * 4u > NVMTL_GFX11_UCONFIG_REG_END)
        return NVMTL_G2_ERR_ARG;
    nvmtl_g2_status_t st = g2_ib_reserve(ib, (size_t)count + 2u);
    if (st != NVMTL_G2_OK) return st;
    g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG, count + 1u));
    g2_ib_push(ib, NVMTL_GFX11_UCFG_IDX(reg));
    for (uint32_t i = 0u; i < count; i++)
        g2_ib_push(ib, vals[i]);
    return NVMTL_G2_OK;
}

static nvmtl_g2_status_t g2_emit_ucfg_reg_idx(nvmtl_gfx11_ib *ib, uint32_t reg,
                                              uint32_t idx, uint32_t val)
{
    if (reg < NVMTL_GFX11_UCONFIG_REG_BASE || reg >= NVMTL_GFX11_UCONFIG_REG_END || (reg & 3u) != 0u)
        return NVMTL_G2_ERR_ARG;
    if (idx == 0u || idx > 0xFu) return NVMTL_G2_ERR_ARG;
    nvmtl_g2_status_t st = g2_ib_reserve(ib, 3u);
    if (st != NVMTL_G2_OK) return st;
    g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX, 2u));
    g2_ib_push(ib, NVMTL_GFX11_UCFG_IDX(reg) | (idx << 28));
    g2_ib_push(ib, val);
    return NVMTL_G2_OK;
}

static int g2_is_valid_va(uint64_t va, uint32_t align)
{
    if (va == 0ull) return 0;
    if (align > 1u && (va & ((uint64_t)align - 1ull)) != 0ull) return 0;
    const uint64_t upper = va >> 47;
    return (upper == 0ull || upper == 0x1FFFFull);
}

static int g2_is_valid_attr_ring(uint64_t va, uint32_t bytes)
{
    /* GFX11 SPI_ATTRIBUTE_RING_BASE programs VA[47:16] = (uint32_t)(va >> 16) (ac_cmdbuf_cp.c:306).
     * High-window VA (hi32 == 0xFFFF8000, including va_high_first == 0xFFFF800000000000 -> 0x80000000)
     * must be 64 KiB aligned with size in [64 KiB .. 16 MiB]. */
    if (!g2_is_valid_va(va, NVMTL_G2_ATTR_RING_ALIGN)) return 0;
    if ((uint32_t)(va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) return 0;
    if (bytes < NVMTL_G2_ATTR_RING_MIN_BYTES || bytes > NVMTL_G2_ATTR_RING_MAX_BYTES) return 0;
    if ((bytes & (NVMTL_G2_ATTR_RING_ALIGN - 1u)) != 0u) return 0;
    const uint64_t lo32 = va & 0xFFFFFFFFull;
    if (lo32 + (uint64_t)bytes > 0x100000000ull) return 0;
    return 1;
}

static int g2_is_valid_compare_op(nvmtl_g2_compare_op_t op)
{
    return ((uint32_t)op <= (uint32_t)NVMTL_G2_CMP_ALWAYS);
}

static int g2_is_valid_stencil_op(nvmtl_g2_stencil_op_t op)
{
    switch (op) {
    case NVMTL_G2_STENCIL_OP_KEEP:
    case NVMTL_G2_STENCIL_OP_ZERO:
    case NVMTL_G2_STENCIL_OP_REPLACE:
    case NVMTL_G2_STENCIL_OP_INCR_CLAMP:
    case NVMTL_G2_STENCIL_OP_DECR_CLAMP:
    case NVMTL_G2_STENCIL_OP_INVERT:
    case NVMTL_G2_STENCIL_OP_INCR_WRAP:
    case NVMTL_G2_STENCIL_OP_DECR_WRAP:
        return 1;
    default:
        return 0;
    }
}

static int g2_is_valid_blend_mode(nvmtl_g2_blend_mode_t b)
{
    return (b == NVMTL_G2_BLEND_OPAQUE ||
            b == NVMTL_G2_BLEND_PREMUL_SRCOVER ||
            b == NVMTL_G2_BLEND_SRC_ALPHA_OVER ||
            b == NVMTL_G2_BLEND_ADDITIVE);
}

/* ---- Wave 15 W15-NM2: Full Metal Blend State -> GFX11 CB_BLENDn_CONTROL / SX_MRTn_BLEND_OPT ---------------- */

static int g2_map_blend_factor(uint32_t f, uint32_t *hw)
{
    switch (f) {
    case NVMTL_G2_MTL_BLEND_ZERO:                         *hw = NVMTL_G2_V_028780_BLEND_ZERO; return 0;
    case NVMTL_G2_MTL_BLEND_ONE:                          *hw = NVMTL_G2_V_028780_BLEND_ONE; return 0;
    case NVMTL_G2_MTL_BLEND_SOURCE_COLOR:                 *hw = NVMTL_G2_V_028780_BLEND_SRC_COLOR; return 0;
    case NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_COLOR:       *hw = NVMTL_G2_V_028780_BLEND_ONE_MINUS_SRC_COLOR; return 0;
    case NVMTL_G2_MTL_BLEND_SOURCE_ALPHA:                 *hw = NVMTL_G2_V_028780_BLEND_SRC_ALPHA; return 0;
    case NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA:       *hw = NVMTL_G2_V_028780_BLEND_ONE_MINUS_SRC_ALPHA; return 0;
    case NVMTL_G2_MTL_BLEND_DESTINATION_ALPHA:            *hw = NVMTL_G2_V_028780_BLEND_DST_ALPHA; return 0;
    case NVMTL_G2_MTL_BLEND_ONE_MINUS_DESTINATION_ALPHA:  *hw = NVMTL_G2_V_028780_BLEND_ONE_MINUS_DST_ALPHA; return 0;
    case NVMTL_G2_MTL_BLEND_DESTINATION_COLOR:            *hw = NVMTL_G2_V_028780_BLEND_DST_COLOR; return 0;
    case NVMTL_G2_MTL_BLEND_ONE_MINUS_DESTINATION_COLOR:  *hw = NVMTL_G2_V_028780_BLEND_ONE_MINUS_DST_COLOR; return 0;
    case NVMTL_G2_MTL_BLEND_SOURCE_ALPHA_SATURATE:        *hw = NVMTL_G2_V_028780_BLEND_SRC_ALPHA_SATURATE; return 0;
    case NVMTL_G2_MTL_BLEND_BLEND_COLOR:                  *hw = NVMTL_G2_V_028780_BLEND_CONSTANT_COLOR_GFX11; return 0;
    case NVMTL_G2_MTL_BLEND_ONE_MINUS_BLEND_COLOR:        *hw = NVMTL_G2_V_028780_BLEND_ONE_MINUS_CONSTANT_COLOR_GFX11; return 0;
    case NVMTL_G2_MTL_BLEND_BLEND_ALPHA:                  *hw = NVMTL_G2_V_028780_BLEND_CONSTANT_ALPHA_GFX11; return 0;
    case NVMTL_G2_MTL_BLEND_ONE_MINUS_BLEND_ALPHA:        *hw = NVMTL_G2_V_028780_BLEND_ONE_MINUS_CONSTANT_ALPHA_GFX11; return 0;
    default:
        /* Dual-source Source1* (15..18) and out-of-range factors fail closed to RADV. */
        return -1;
    }
}

static int g2_map_blend_op(uint32_t op, uint32_t *hw_comb, uint32_t *opt_comb)
{
    switch (op) {
    case NVMTL_G2_MTL_BLEND_OP_ADD:
        *hw_comb = NVMTL_G2_V_028780_COMB_DST_PLUS_SRC;
        *opt_comb = NVMTL_G2_V_028760_OPT_COMB_ADD;
        return 0;
    case NVMTL_G2_MTL_BLEND_OP_SUBTRACT:
        *hw_comb = NVMTL_G2_V_028780_COMB_SRC_MINUS_DST;
        *opt_comb = NVMTL_G2_V_028760_OPT_COMB_SUBTRACT;
        return 0;
    case NVMTL_G2_MTL_BLEND_OP_REVERSE_SUBTRACT:
        *hw_comb = NVMTL_G2_V_028780_COMB_DST_MINUS_SRC;
        *opt_comb = NVMTL_G2_V_028760_OPT_COMB_REVSUBTRACT;
        return 0;
    case NVMTL_G2_MTL_BLEND_OP_MIN:
        *hw_comb = NVMTL_G2_V_028780_COMB_MIN_DST_SRC;
        *opt_comb = NVMTL_G2_V_028760_OPT_COMB_MIN;
        return 0;
    case NVMTL_G2_MTL_BLEND_OP_MAX:
        *hw_comb = NVMTL_G2_V_028780_COMB_MAX_DST_SRC;
        *opt_comb = NVMTL_G2_V_028760_OPT_COMB_MAX;
        return 0;
    default:
        return -1;
    }
}

static int g2_blend_factor_uses_dst(uint32_t f)
{
    return (f == NVMTL_G2_MTL_BLEND_DESTINATION_COLOR ||
            f == NVMTL_G2_MTL_BLEND_DESTINATION_ALPHA ||
            f == NVMTL_G2_MTL_BLEND_SOURCE_ALPHA_SATURATE ||
            f == NVMTL_G2_MTL_BLEND_ONE_MINUS_DESTINATION_ALPHA ||
            f == NVMTL_G2_MTL_BLEND_ONE_MINUS_DESTINATION_COLOR);
}

/* Matches radv_translate_blend_opt_factor() (radv_pipeline_graphics.h:514-540). */
static uint32_t g2_blend_opt_factor(uint32_t f, int is_alpha)
{
    switch (f) {
    case NVMTL_G2_MTL_BLEND_ZERO:                   return NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_NONE_IGNORE_ALL;
    case NVMTL_G2_MTL_BLEND_ONE:                    return NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE;
    case NVMTL_G2_MTL_BLEND_SOURCE_COLOR:
        return is_alpha ? NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_A1_IGNORE_A0
                        : NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_C1_IGNORE_C0;
    case NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_COLOR:
        return is_alpha ? NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1
                        : NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_C0_IGNORE_C1;
    case NVMTL_G2_MTL_BLEND_SOURCE_ALPHA:           return NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_A1_IGNORE_A0;
    case NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA: return NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1;
    case NVMTL_G2_MTL_BLEND_SOURCE_ALPHA_SATURATE:
        return is_alpha ? NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE
                        : NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_NONE_IGNORE_A0;
    default:
        return NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_NONE_IGNORE_NONE;
    }
}

nvmtl_g2_status_t nvmtl_g2_encode_blend_state(const nvmtl_g2_blend_state_t *bs,
                                              uint32_t *out_cb_blend, uint32_t *out_sx_opt)
{
    if (!bs || !out_cb_blend || !out_sx_opt) return NVMTL_G2_ERR_ARG;
    if (bs->enabled != 0 && bs->enabled != 1) return NVMTL_G2_ERR_ARG;
    if (!bs->enabled) {
        *out_cb_blend = 0u;
        *out_sx_opt = NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_G2_V_028760_OPT_COMB_BLEND_DISABLED) |
                      NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_G2_V_028760_OPT_COMB_BLEND_DISABLED);
        return NVMTL_G2_OK;
    }
    /* Fail closed on dual-source Source1* factors in the ORIGINAL equation even when a MIN/MAX op would
     * normalize the factor to ONE (Metal binds dual-source per pipeline, not per op). */
    uint32_t probe = 0u;
    if (g2_map_blend_factor(bs->src_rgb, &probe) != 0 || g2_map_blend_factor(bs->dst_rgb, &probe) != 0 ||
        g2_map_blend_factor(bs->src_alpha, &probe) != 0 || g2_map_blend_factor(bs->dst_alpha, &probe) != 0)
        return NVMTL_G2_ERR_ARG;
    /* radv_normalize_blend_factor(): MIN/MAX use ONE/ONE factors. */
    uint32_t srgb = bs->src_rgb, drgb = bs->dst_rgb;
    uint32_t sa = bs->src_alpha, da = bs->dst_alpha;
    if (bs->rgb_op == NVMTL_G2_MTL_BLEND_OP_MIN || bs->rgb_op == NVMTL_G2_MTL_BLEND_OP_MAX)
        srgb = drgb = NVMTL_G2_MTL_BLEND_ONE;
    if (bs->alpha_op == NVMTL_G2_MTL_BLEND_OP_MIN || bs->alpha_op == NVMTL_G2_MTL_BLEND_OP_MAX)
        sa = da = NVMTL_G2_MTL_BLEND_ONE;

    uint32_t h_srgb = 0u, h_drgb = 0u, h_sa = 0u, h_da = 0u;
    uint32_t c_rgb = 0u, c_a = 0u, o_rgb = 0u, o_a = 0u;
    if (g2_map_blend_factor(srgb, &h_srgb) != 0 || g2_map_blend_factor(drgb, &h_drgb) != 0 ||
        g2_map_blend_factor(sa, &h_sa) != 0 || g2_map_blend_factor(da, &h_da) != 0 ||
        g2_map_blend_op(bs->rgb_op, &c_rgb, &o_rgb) != 0 ||
        g2_map_blend_op(bs->alpha_op, &c_a, &o_a) != 0)
        return NVMTL_G2_ERR_ARG;

    const uint32_t opt_s_rgb = g2_blend_opt_factor(srgb, 0);
    uint32_t opt_d_rgb = g2_blend_opt_factor(drgb, 0);
    const uint32_t opt_s_a = g2_blend_opt_factor(sa, 1);
    uint32_t opt_d_a = g2_blend_opt_factor(da, 1);
    if (g2_blend_factor_uses_dst(srgb))
        opt_d_rgb = NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_NONE_IGNORE_NONE;
    if (g2_blend_factor_uses_dst(sa))
        opt_d_a = NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_NONE_IGNORE_NONE;
    if (srgb == NVMTL_G2_MTL_BLEND_SOURCE_ALPHA_SATURATE &&
        (drgb == NVMTL_G2_MTL_BLEND_ZERO || drgb == NVMTL_G2_MTL_BLEND_SOURCE_ALPHA ||
         drgb == NVMTL_G2_MTL_BLEND_SOURCE_ALPHA_SATURATE))
        opt_d_rgb = NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_NONE_IGNORE_A0;

    /* Always program the alpha equation with SEPARATE_ALPHA_BLEND=1: for equal RGB/alpha equations this is
     * bit-identical to RADV's non-separate encoding while keeping the register fields deterministic. */
    *out_cb_blend = NVMTL_S_028780_COLOR_SRCBLEND(h_srgb) |
                    NVMTL_S_028780_COLOR_COMB_FCN(c_rgb) |
                    NVMTL_S_028780_COLOR_DESTBLEND(h_drgb) |
                    NVMTL_S_028780_ALPHA_SRCBLEND(h_sa) |
                    NVMTL_S_028780_ALPHA_COMB_FCN(c_a) |
                    NVMTL_S_028780_ALPHA_DESTBLEND(h_da) |
                    NVMTL_S_028780_SEPARATE_ALPHA_BLEND(1u) |
                    NVMTL_S_028780_ENABLE(1u);
    *out_sx_opt = NVMTL_S_028760_COLOR_SRC_OPT(opt_s_rgb) |
                  NVMTL_S_028760_COLOR_DST_OPT(opt_d_rgb) |
                  NVMTL_S_028760_COLOR_COMB_FCN(o_rgb) |
                  NVMTL_S_028760_ALPHA_SRC_OPT(opt_s_a) |
                  NVMTL_S_028760_ALPHA_DST_OPT(opt_d_a) |
                  NVMTL_S_028760_ALPHA_COMB_FCN(o_a);
    return NVMTL_G2_OK;
}

static int g2_is_valid_blend_state(const nvmtl_g2_blend_state_t *bs)
{
    uint32_t cb = 0u, sx = 0u;
    return bs && nvmtl_g2_encode_blend_state(bs, &cb, &sx) == NVMTL_G2_OK;
}


static int g2_is_valid_prim_type(nvmtl_g2_prim_type_t p)
{
    return (p == NVMTL_G2_PRIM_TRILIST ||
            p == NVMTL_G2_PRIM_TRISTRIP ||
            p == NVMTL_G2_PRIM_LINELIST ||
            p == NVMTL_G2_PRIM_LINESTRIP ||
            p == NVMTL_G2_PRIM_POINTLIST);
}

/* Mesa radv_cmd_buffer.c:257-259 VGT_GS_OUT_PRIM_TYPE selection for the passthrough NGG-VS topology. */
static uint32_t g2_outprim_for_prim(nvmtl_g2_prim_type_t p)
{
    if (p == NVMTL_G2_PRIM_POINTLIST) return NVMTL_G2_V_030998_POINTLIST;
    if (p == NVMTL_G2_PRIM_LINELIST || p == NVMTL_G2_PRIM_LINESTRIP) return NVMTL_G2_V_030998_LINESTRIP;
    return NVMTL_G2_V_030998_TRISTRIP;
}

static int g2_is_valid_depth_sw_mode(uint32_t sw)
{
    /* Mesa gfx11addrlib.h Gfx11ZSwModeMask = (1 << ADDR_SW_64KB_Z_X) | (1 << ADDR_SW_256KB_Z_X);
     * GFX11 DB hardware rejects ADDR_SW_LINEAR (0) for Z/S surfaces (ac_surface.c). */
    return (sw == NVMTL_G2_ADDR_SW_64KB_Z_X);
}

static int g2_spi_ps_input_valid(uint32_t v)
{
    /* GFX11 hardware invariants (radv_compute_spi_ps_input):
     *  1. At least one of PERSP_x (0..3), LINEAR_x (4..6), or LINE_STIPPLE_TEX_ENA (7).
     *  2. POS_W_FLOAT_ENA (bit 11) requires at least one PERSP_x bit (0..3). */
    if ((v & NVMTL_G2_SPI_PS_BARYC_OR_STIPPLE_MASK) == 0u) return 0;
    if ((v & NVMTL_G2_SPI_PS_POS_W_FLOAT_ENA) != 0u &&
        (v & NVMTL_G2_SPI_PS_PERSP_ANY_MASK) == 0u)
        return 0;
    return 1;
}

/* Wave 10 W10-NM1 / Wave 16 W16-NM2: single source of truth for V# format metadata. */
#define G2_DSEL_1C  (NVMTL_G2_S_008F0C_DST_SEL_X(NVMTL_GFX11_SQ_SEL_X) | \
                     NVMTL_G2_S_008F0C_DST_SEL_Y(NVMTL_GFX11_SQ_SEL_0) | \
                     NVMTL_G2_S_008F0C_DST_SEL_Z(NVMTL_GFX11_SQ_SEL_0) | \
                     NVMTL_G2_S_008F0C_DST_SEL_W(NVMTL_GFX11_SQ_SEL_1))
#define G2_DSEL_2C  (NVMTL_G2_S_008F0C_DST_SEL_X(NVMTL_GFX11_SQ_SEL_X) | \
                     NVMTL_G2_S_008F0C_DST_SEL_Y(NVMTL_GFX11_SQ_SEL_Y) | \
                     NVMTL_G2_S_008F0C_DST_SEL_Z(NVMTL_GFX11_SQ_SEL_0) | \
                     NVMTL_G2_S_008F0C_DST_SEL_W(NVMTL_GFX11_SQ_SEL_1))
#define G2_DSEL_3C  (NVMTL_G2_S_008F0C_DST_SEL_X(NVMTL_GFX11_SQ_SEL_X) | \
                     NVMTL_G2_S_008F0C_DST_SEL_Y(NVMTL_GFX11_SQ_SEL_Y) | \
                     NVMTL_G2_S_008F0C_DST_SEL_Z(NVMTL_GFX11_SQ_SEL_Z) | \
                     NVMTL_G2_S_008F0C_DST_SEL_W(NVMTL_GFX11_SQ_SEL_1))
#define G2_DSEL_4C  (NVMTL_G2_S_008F0C_DST_SEL_X(NVMTL_GFX11_SQ_SEL_X) | \
                     NVMTL_G2_S_008F0C_DST_SEL_Y(NVMTL_GFX11_SQ_SEL_Y) | \
                     NVMTL_G2_S_008F0C_DST_SEL_Z(NVMTL_GFX11_SQ_SEL_Z) | \
                     NVMTL_G2_S_008F0C_DST_SEL_W(NVMTL_GFX11_SQ_SEL_W))

int nvmtl_g2_vbo_format_info(nvmtl_g2_vbo_format_t fmt, nvmtl_g2_vbo_format_desc_t *out)
{
    nvmtl_g2_vbo_format_desc_t d;
    memset(&d, 0, sizeof d);
    d.dst_sel = G2_DSEL_4C;
    switch (fmt) {
    case NVMTL_G2_VBO_FMT_RAW_R32F:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_32_FLOAT; d.elem_bytes = 4u; d.is_raw = 1; d.is_float32 = 1; break;
    case NVMTL_G2_VBO_FMT_R32G32_FLOAT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_32_32_FLOAT; d.elem_bytes = 8u; d.dst_sel = G2_DSEL_2C; break;
    case NVMTL_G2_VBO_FMT_R32G32B32_FLOAT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_32_32_32_FLOAT; d.elem_bytes = 12u; d.dst_sel = G2_DSEL_3C; break;
    case NVMTL_G2_VBO_FMT_R32G32B32A32_FLOAT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_32_32_32_32_FLOAT; d.elem_bytes = 16u; break;
    case NVMTL_G2_VBO_FMT_R8G8B8A8_UNORM:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_8_8_8_8_UNORM; d.elem_bytes = 4u; break;
    case NVMTL_G2_VBO_FMT_R16G16_UINT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_16_16_UINT; d.elem_bytes = 4u; d.dst_sel = G2_DSEL_2C; break;
    case NVMTL_G2_VBO_FMT_R32_UINT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_32_UINT; d.elem_bytes = 4u; d.dst_sel = G2_DSEL_1C; break;
    case NVMTL_G2_VBO_FMT_R32_SINT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_32_SINT; d.elem_bytes = 4u; d.dst_sel = G2_DSEL_1C; break;
    case NVMTL_G2_VBO_FMT_R8G8B8A8_UINT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_8_8_8_8_UINT; d.elem_bytes = 4u; break;
    /* Wave 16 W16-NM2: expanded vertex format matrix (3-component formats use the 4-component GFX11
     * format code with DST_SEL W=1, matching Mesa ac_vtx_format_info dst_sel (X,Y,Z,1)). */
    case NVMTL_G2_VBO_FMT_R32_FLOAT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_32_FLOAT; d.elem_bytes = 4u; d.dst_sel = G2_DSEL_1C; d.is_float32 = 1; break;
    case NVMTL_G2_VBO_FMT_R16G16_FLOAT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_16_16_FLOAT; d.elem_bytes = 4u; d.dst_sel = G2_DSEL_2C; break;
    case NVMTL_G2_VBO_FMT_R16G16B16_FLOAT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_16_16_16_16_FLOAT; d.elem_bytes = 6u; d.dst_sel = G2_DSEL_3C; break;
    case NVMTL_G2_VBO_FMT_R16G16B16A16_FLOAT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_16_16_16_16_FLOAT; d.elem_bytes = 8u; break;
    case NVMTL_G2_VBO_FMT_R16G16_SINT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_16_16_SINT; d.elem_bytes = 4u; d.dst_sel = G2_DSEL_2C; break;
    case NVMTL_G2_VBO_FMT_R16G16B16_SINT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_16_16_16_16_SINT; d.elem_bytes = 6u; d.dst_sel = G2_DSEL_3C; break;
    case NVMTL_G2_VBO_FMT_R16G16B16A16_SINT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_16_16_16_16_SINT; d.elem_bytes = 8u; break;
    case NVMTL_G2_VBO_FMT_R16G16_SNORM:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_16_16_SNORM; d.elem_bytes = 4u; d.dst_sel = G2_DSEL_2C; break;
    case NVMTL_G2_VBO_FMT_R16G16B16_SNORM:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_16_16_16_16_SNORM; d.elem_bytes = 6u; d.dst_sel = G2_DSEL_3C; break;
    case NVMTL_G2_VBO_FMT_R16G16B16A16_SNORM:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_16_16_16_16_SNORM; d.elem_bytes = 8u; break;
    case NVMTL_G2_VBO_FMT_R8G8_UINT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_8_8_UINT; d.elem_bytes = 2u; d.dst_sel = G2_DSEL_2C; break;
    case NVMTL_G2_VBO_FMT_R8G8B8_UINT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_8_8_8_8_UINT; d.elem_bytes = 3u; d.dst_sel = G2_DSEL_3C; break;
    case NVMTL_G2_VBO_FMT_R8G8_UNORM:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_8_8_UNORM; d.elem_bytes = 2u; d.dst_sel = G2_DSEL_2C; break;
    case NVMTL_G2_VBO_FMT_R8G8B8_UNORM:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_8_8_8_8_UNORM; d.elem_bytes = 3u; d.dst_sel = G2_DSEL_3C; break;
    case NVMTL_G2_VBO_FMT_R16G16_UNORM:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_16_16_UNORM; d.elem_bytes = 4u; d.dst_sel = G2_DSEL_2C; break;
    case NVMTL_G2_VBO_FMT_R16G16B16_UNORM:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_16_16_16_16_UNORM; d.elem_bytes = 6u; d.dst_sel = G2_DSEL_3C; break;
    case NVMTL_G2_VBO_FMT_R16G16B16A16_UNORM:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_16_16_16_16_UNORM; d.elem_bytes = 8u; break;
    case NVMTL_G2_VBO_FMT_R16G16B16A16_UINT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_16_16_16_16_UINT; d.elem_bytes = 8u; break;
    case NVMTL_G2_VBO_FMT_R32G32_SINT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_32_32_SINT; d.elem_bytes = 8u; d.dst_sel = G2_DSEL_2C; break;
    case NVMTL_G2_VBO_FMT_R32G32B32_SINT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_32_32_32_SINT; d.elem_bytes = 12u; d.dst_sel = G2_DSEL_3C; break;
    case NVMTL_G2_VBO_FMT_R32G32B32A32_SINT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_32_32_32_32_SINT; d.elem_bytes = 16u; break;
    case NVMTL_G2_VBO_FMT_R32G32_UINT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_32_32_UINT; d.elem_bytes = 8u; d.dst_sel = G2_DSEL_2C; break;
    case NVMTL_G2_VBO_FMT_R32G32B32_UINT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_32_32_32_UINT; d.elem_bytes = 12u; d.dst_sel = G2_DSEL_3C; break;
    case NVMTL_G2_VBO_FMT_R32G32B32A32_UINT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_32_32_32_32_UINT; d.elem_bytes = 16u; break;
    case NVMTL_G2_VBO_FMT_R16G16B16_UINT:
        d.hw_format = NVMTL_G2_V_008F0C_FMT_16_16_16_16_UINT; d.elem_bytes = 6u; d.dst_sel = G2_DSEL_3C; break;
    default:
        return 0;
    }
    if (out) *out = d;
    return 1;
}

static uint32_t g2_vbo_elem_bytes(nvmtl_g2_vbo_format_t fmt)
{
    nvmtl_g2_vbo_format_desc_t d;
    return nvmtl_g2_vbo_format_info(fmt, &d) ? d.elem_bytes : 0u;
}

static uint32_t g2_stage_buffer_count(uint32_t n_buffers, uint64_t legacy_ubo_va)
{
    if (n_buffers > 0u) return n_buffers;
    return (legacy_ubo_va != 0ull) ? 1u : 0u;
}

static uint64_t g2_stage_buffer_va(uint32_t n_buffers, const uint64_t *vas, uint64_t legacy_ubo_va, uint32_t idx)
{
    if (n_buffers > 0u) return (idx < n_buffers) ? vas[idx] : 0ull;
    return (idx == 0u) ? legacy_ubo_va : 0ull;
}

static int g2_step_valid(uint32_t step, uint32_t rate)
{
    if (step == (uint32_t)NVMTL_G2_VSTEP_PER_VERTEX) return rate == 1u;
    if (step == (uint32_t)NVMTL_G2_VSTEP_PER_INSTANCE) return rate == 1u;
    return 0;
}

static uint32_t g2_validate_state_values(const nvmtl_g2_pass_desc_t *pass,
                                         const nvmtl_g2_draw_state_t *st,
                                         uint32_t ref_w, uint32_t ref_h,
                                         int needs_depth, int needs_stencil)
{
    uint32_t rej = NVMTL_G2_REJECT_NONE;
    if (!st) return NVMTL_G2_REJECT_NULL_PASS;
    if (!isfinite(st->viewport.x) || !isfinite(st->viewport.y) ||
        !isfinite(st->viewport.width) || !isfinite(st->viewport.height) ||
        !isfinite(st->viewport.min_depth) || !isfinite(st->viewport.max_depth) ||
        st->viewport.width <= 0.0f || st->viewport.height <= 0.0f ||
        st->viewport.min_depth < 0.0f || st->viewport.max_depth > 1.0f ||
        st->viewport.min_depth > st->viewport.max_depth)
        rej |= NVMTL_G2_REJECT_VIEWPORT_SCISSOR;
    if (st->has_scissor) {
        if (ref_w == 0u || ref_h == 0u || st->scissor.width == 0u || st->scissor.height == 0u ||
            (uint64_t)st->scissor.x + (uint64_t)st->scissor.width > (uint64_t)ref_w ||
            (uint64_t)st->scissor.y + (uint64_t)st->scissor.height > (uint64_t)ref_h)
            rej |= NVMTL_G2_REJECT_VIEWPORT_SCISSOR;
    }
    if (st->raster.cull_mode != NVMTL_G2_CULL_NONE &&
        st->raster.cull_mode != NVMTL_G2_CULL_FRONT &&
        st->raster.cull_mode != NVMTL_G2_CULL_BACK)
        rej |= NVMTL_G2_REJECT_BLEND_OR_RASTER;
    if (st->raster.front_face != NVMTL_G2_FRONT_FACE_CCW &&
        st->raster.front_face != NVMTL_G2_FRONT_FACE_CW)
        rej |= NVMTL_G2_REJECT_BLEND_OR_RASTER;
    if (st->raster.line_fill != 0 && st->raster.line_fill != 1)
        rej |= NVMTL_G2_REJECT_BLEND_OR_RASTER;
    if (st->has_blend_color &&
        (!isfinite(st->blend_color[0]) || !isfinite(st->blend_color[1]) ||
         !isfinite(st->blend_color[2]) || !isfinite(st->blend_color[3])))
        rej |= NVMTL_G2_REJECT_BLEND_OR_RASTER;
    const nvmtl_g2_depth_stencil_state_t *ds = &st->depth_stencil;
    if ((ds->depth_test_enable || ds->depth_write_enable) && !needs_depth)
        rej |= NVMTL_G2_REJECT_DEPTH_STATE;
    if (ds->stencil_test_enable && !needs_stencil)
        rej |= NVMTL_G2_REJECT_DEPTH_STATE;
    if (!g2_is_valid_compare_op(ds->depth_compare_op))
        rej |= NVMTL_G2_REJECT_DEPTH_STATE;
    if (ds->stencil_test_enable) {
        if (!g2_is_valid_compare_op(ds->front_stencil.compare_op) ||
            !g2_is_valid_stencil_op(ds->front_stencil.fail_op) ||
            !g2_is_valid_stencil_op(ds->front_stencil.depth_fail_op) ||
            !g2_is_valid_stencil_op(ds->front_stencil.pass_op))
            rej |= NVMTL_G2_REJECT_DEPTH_STATE;
        if (ds->backface_stencil_enable) {
            if (!g2_is_valid_compare_op(ds->back_stencil.compare_op) ||
                !g2_is_valid_stencil_op(ds->back_stencil.fail_op) ||
                !g2_is_valid_stencil_op(ds->back_stencil.depth_fail_op) ||
                !g2_is_valid_stencil_op(ds->back_stencil.pass_op))
                rej |= NVMTL_G2_REJECT_DEPTH_STATE;
        }
    }
    for (uint32_t i = 0u; i < NVMTL_G2_MAX_COLOR_TARGETS; i++) {
        if (i < pass->color_target_count) {
            if (st->has_blend_state[i]) {
                if (!g2_is_valid_blend_state(&st->blend_state[i]))
                    rej |= NVMTL_G2_REJECT_BLEND_OR_RASTER;
            } else if (!g2_is_valid_blend_mode(st->blend[i])) {
                rej |= NVMTL_G2_REJECT_BLEND_OR_RASTER;
            }
            if ((st->write_mask[i] & ~0x0Fu) != 0u) rej |= NVMTL_G2_REJECT_BLEND_OR_RASTER;
        }
    }
    return rej;
}

/* ---- Public Utility Functions ------------------------------------------------------------------------------------ */

const char *nvmtl_g2_status_name(nvmtl_g2_status_t st)
{
    switch (st) {
    case NVMTL_G2_OK:             return "ok";
    case NVMTL_G2_ERR_ARG:        return "bad argument";
    case NVMTL_G2_ERR_INELIGIBLE: return "pass ineligible (fail-closed)";
    case NVMTL_G2_ERR_OVERFLOW:   return "IB buffer overflow";
    case NVMTL_G2_ERR_VALIDATE:   return "IB validation failed";
    }
    return "unknown";
}

uint32_t nvmtl_g2_color_format_bpp(nvmtl_g2_color_format_t fmt)
{
    switch (fmt) {
    case NVMTL_G2_COLOR_FMT_RGBA8_UNORM:
    case NVMTL_G2_COLOR_FMT_BGRA8_UNORM:
    case NVMTL_G2_COLOR_FMT_RGBA8_SRGB:
    case NVMTL_G2_COLOR_FMT_BGRA8_SRGB:
        return 4u;
    case NVMTL_G2_COLOR_FMT_R8_UNORM:
        return 1u;
    case NVMTL_G2_COLOR_FMT_RG8_UNORM:
        return 2u;
    case NVMTL_G2_COLOR_FMT_RGBA16_FLOAT:
        return 8u;
    case NVMTL_G2_COLOR_FMT_RGBA32_FLOAT:
        return 16u;
    default:
        return 0u;
    }
}

/* ---- V# Descriptor Builders -------------------------------------------------------------------------------------- */

nvmtl_g2_status_t nvmtl_g2_build_vbo_vdesc(const nvmtl_g2_vbo_binding_t *vbo, uint32_t out_vdesc[4])
{
    if (!vbo || !out_vdesc) return NVMTL_G2_ERR_ARG;
    if (!g2_is_valid_va(vbo->gpu_va, 4u)) return NVMTL_G2_ERR_ARG;
    if (vbo->size_bytes == 0u || vbo->stride_bytes > 0x3FFFu) return NVMTL_G2_ERR_ARG;

    nvmtl_g2_vbo_format_desc_t fi;
    if (!nvmtl_g2_vbo_format_info(vbo->format, &fi)) return NVMTL_G2_ERR_ARG;
    const uint32_t hw_fmt = fi.hw_format;
    const uint32_t dst_sel = fi.dst_sel;
    const uint32_t elem_bytes = fi.elem_bytes;
    const uint32_t oob_sel = fi.is_raw
        ? NVMTL_G2_V_008F0C_OOB_RAW
        : ((vbo->stride_bytes > 0u) ? NVMTL_G2_V_008F0C_OOB_STRUCTURED : NVMTL_G2_V_008F0C_OOB_RAW);

    /* Wave 10 W10-NM1: structured V# strides must hold at least one whole element. */
    if (!fi.is_raw && vbo->stride_bytes > 0u && vbo->stride_bytes < elem_bytes)
        return NVMTL_G2_ERR_ARG;

    /* Matches ac_build_buffer_descriptor(GFX11, ...) in Mesa ac_descriptors.c:820-885. */
    const uint32_t num_records = (vbo->num_records != 0u) ? vbo->num_records : vbo->size_bytes;
    out_vdesc[0] = (uint32_t)(vbo->gpu_va & 0xFFFFFFFFull);
    out_vdesc[1] = NVMTL_G2_S_008F04_BASE_ADDRESS_HI((uint32_t)(vbo->gpu_va >> 32)) |
                   NVMTL_G2_S_008F04_STRIDE(vbo->stride_bytes) |
                   NVMTL_G2_S_008F04_SWIZZLE_ENABLE_GFX11(0u);
    out_vdesc[2] = num_records;
    out_vdesc[3] = dst_sel |
                   NVMTL_G2_S_008F0C_FORMAT_GFX10(hw_fmt) |
                   NVMTL_G2_S_008F0C_OOB_SELECT(oob_sel);
    return NVMTL_G2_OK;
}

nvmtl_g2_status_t nvmtl_g2_build_attr_ring_vdesc(uint64_t attr_ring_va, uint32_t attr_ring_bytes,
                                                 uint32_t num_params, uint32_t out_vdesc[4])
{
    if (!out_vdesc || num_params == 0u || num_params > 32u)
        return NVMTL_G2_ERR_ARG;
    if (!g2_is_valid_attr_ring(attr_ring_va, attr_ring_bytes))
        return NVMTL_G2_ERR_ARG;

    /* Matches ac_build_attr_ring_descriptor(GFX11, ...) in ac_descriptors.c:907-927. */
    const uint32_t stride = 16u * num_params;
    out_vdesc[0] = (uint32_t)(attr_ring_va & 0xFFFFFFFFull);
    out_vdesc[1] = NVMTL_G2_S_008F04_BASE_ADDRESS_HI((uint32_t)(attr_ring_va >> 32)) |
                   NVMTL_G2_S_008F04_STRIDE(stride) |
                   NVMTL_G2_S_008F04_SWIZZLE_ENABLE_GFX11(3u); /* 16B swizzle */
    out_vdesc[2] = attr_ring_bytes;
    out_vdesc[3] = NVMTL_G2_S_008F0C_DST_SEL_X(NVMTL_GFX11_SQ_SEL_X) |
                   NVMTL_G2_S_008F0C_DST_SEL_Y(NVMTL_GFX11_SQ_SEL_Y) |
                   NVMTL_G2_S_008F0C_DST_SEL_Z(NVMTL_GFX11_SQ_SEL_Z) |
                   NVMTL_G2_S_008F0C_DST_SEL_W(NVMTL_GFX11_SQ_SEL_W) |
                   NVMTL_G2_S_008F0C_FORMAT_GFX10(NVMTL_G2_V_008F0C_FMT_32_32_32_32_FLOAT) |
                   NVMTL_G2_S_008F0C_INDEX_STRIDE(2u) | /* 32 elements */
                   NVMTL_G2_S_008F0C_OOB_SELECT(NVMTL_G2_V_008F0C_OOB_STRUCTURED_WITH_OFFSET);
    return NVMTL_G2_OK;
}

/* ---- Fail-Closed Eligibility Gate -------------------------------------------------------------------------------- */

nvmtl_g2_eligibility_t nvmtl_g2_classify_pass(const nvmtl_g2_pass_desc_t *pass)
{
    nvmtl_g2_eligibility_t e;
    memset(&e, 0, sizeof e);

    if (!pass) {
        e.reject_mask |= NVMTL_G2_REJECT_NULL_PASS;
        return e;
    }

    /* 1. Unsupported pipeline stages (tessellation / GS / mesh) & MSAA.
     * Wave 14C fix #1 (Item 254): GFX11 has no FMASK/CMASK, so MSAA color is stored in a tiled
     * addrlib surface (SW_64KB_R_X/S_X/D_X or smaller tile swizzles) whose swizzle bits interleave
     * the samples, and a resolve reads it through an SQ_RSRC_IMG_2D_MSAA T# (TYPE=14). G2 only
     * models 1x SW_LINEAR 2D surfaces and has no addrlib MSAA pitch/slice/epitch geometry, so
     * any sample_count != 1 fails closed to RADV (NVMTL_G2_REJECT_MSAA_UNSUPPORTED). */
    const uint32_t sample_count = (pass->sample_count == 0u) ? 1u : pass->sample_count;
    if (sample_count != 1u)
        e.reject_mask |= NVMTL_G2_REJECT_MSAA_UNSUPPORTED;
    e.sample_count = sample_count;
    e.needs_msaa = 0;
    if (pass->has_tessellation || pass->has_geometry_shader || pass->has_mesh_shader)
        e.reject_mask |= NVMTL_G2_REJECT_UNSUPPORTED_STAGE;

    /* 2. Color attachments (MRT 0..3) */
    uint32_t ref_w = 0u;
    uint32_t ref_h = 0u;

    if (pass->color_target_count > NVMTL_G2_MAX_COLOR_TARGETS) {
        e.reject_mask |= NVMTL_G2_REJECT_MRT_COUNT;
    } else if (pass->color_target_count == 0u && pass->depth_target.format == NVMTL_G2_DEPTH_FMT_NONE) {
        e.reject_mask |= NVMTL_G2_REJECT_MRT_COUNT;
    } else {
        for (uint32_t i = 0u; i < pass->color_target_count; i++) {
            const nvmtl_g2_color_target_t *rt = &pass->color_targets[i];
            const uint32_t bpp = nvmtl_g2_color_format_bpp(rt->format);
            const uint32_t rt_sc = (rt->sample_count == 0u) ? sample_count : rt->sample_count;
            if (rt_sc != 1u || sample_count != 1u)
                e.reject_mask |= NVMTL_G2_REJECT_MSAA_UNSUPPORTED;
            if (bpp == 0u) {
                e.reject_mask |= NVMTL_G2_REJECT_COLOR_FORMAT;
                continue;
            }
            if (rt->has_blend_state) {
                if (!g2_is_valid_blend_state(&rt->blend_state))
                    e.reject_mask |= NVMTL_G2_REJECT_BLEND_OR_RASTER;
            } else if (!g2_is_valid_blend_mode(rt->blend)) {
                e.reject_mask |= NVMTL_G2_REJECT_BLEND_OR_RASTER;
            }
            if ((rt->write_mask & ~0x0Fu) != 0u)
                e.reject_mask |= NVMTL_G2_REJECT_BLEND_OR_RASTER;

            if (!g2_is_valid_va(rt->gpu_va, NVMTL_GFX11_RT_BASE_ALIGN) ||
                rt->width == 0u || rt->height == 0u ||
                rt->width > NVMTL_GFX11_RT_MAX_DIM || rt->height > NVMTL_GFX11_RT_MAX_DIM) {
                e.reject_mask |= NVMTL_G2_REJECT_COLOR_GEOMETRY;
            } else {
                const uint64_t min_pitch = (uint64_t)rt->width * (uint64_t)bpp;
                const uint32_t pitch_px = rt->pitch_bytes / bpp;
                if ((uint64_t)rt->pitch_bytes < min_pitch ||
                    (rt->pitch_bytes & (NVMTL_GFX11_RT_PITCH_ALIGN - 1u)) != 0u ||
                    (rt->pitch_bytes % bpp) != 0u ||
                    pitch_px == 0u || pitch_px > NVMTL_GFX11_RT_MAX_DIM) {
                    e.reject_mask |= NVMTL_G2_REJECT_COLOR_GEOMETRY;
                }
                if (ref_w == 0u) {
                    ref_w = rt->width;
                    ref_h = rt->height;
                } else if (rt->width != ref_w || rt->height != ref_h) {
                    e.reject_mask |= NVMTL_G2_REJECT_COLOR_GEOMETRY;
                }
            }
            if (rt->has_resolve) {
                /* Wave 14C fix #1: a native 4x -> 1x resolve requires the GFX11 tiled MSAA
                 * surface geometry (SW_64KB_R_X + SQ_RSRC_IMG_2D_MSAA); fail closed. */
                e.needs_resolve = 1;
                e.reject_mask |= NVMTL_G2_REJECT_RESOLVE;
            }
            e.active_mrt_mask |= (1u << i);
        }
    }

    /* Optional fragment texture/sampler Set-0 descriptor table (Wave 17 W17-NM2: up to 8 T# + 8 S# slots). */
    if (pass->n_frag_textures > NVMTL_G2_MAX_FRAG_TEXTURES ||
        pass->n_frag_samplers > NVMTL_G2_MAX_FRAG_SAMPLERS ||
        pass->n_frag_textures + pass->n_frag_samplers > NVMTL_G2_MAX_FRAG_TEX_SLOTS ||
        (pass->n_frag_samplers > 0u && pass->n_frag_textures == 0u) ||
        (pass->n_frag_textures > 0u &&
         (!g2_is_valid_va(pass->set0_table_va, 64u) ||
          (uint32_t)(pass->set0_table_va >> 32) != NVMTL_PM4_DESC_PTR_HIGH))) {
        e.reject_mask |= NVMTL_G2_REJECT_TEXTURE_DESC;
    }
    if (pass->is_resolve_pass) {
        /* Internal resolve continuation: exactly 4 sample-plane T#s, no sampler, 1x RT, no depth. */
        if (pass->n_frag_textures != 4u || pass->n_frag_samplers != 0u ||
            pass->sample_count != 1u || pass->color_target_count != 1u ||
            pass->depth_target.format != NVMTL_G2_DEPTH_FMT_NONE ||
            pass->color_targets[0].has_resolve)
            e.reject_mask |= NVMTL_G2_REJECT_RESOLVE;
    }

    /* 3. Depth / Stencil attachment & state */
    const nvmtl_g2_depth_target_t *dt = &pass->depth_target;
    const nvmtl_g2_depth_stencil_state_t *ds = &pass->depth_stencil;
    if (dt->format != NVMTL_G2_DEPTH_FMT_NONE) {
        if (dt->format != NVMTL_G2_DEPTH_FMT_D32F &&
            dt->format != NVMTL_G2_DEPTH_FMT_D24S8 &&
            dt->format != NVMTL_G2_DEPTH_FMT_D32F_S8 &&
            dt->format != NVMTL_G2_DEPTH_FMT_D16) {
            e.reject_mask |= NVMTL_G2_REJECT_DEPTH_FORMAT;
        } else {
            e.needs_depth = 1;
            const int has_stencil = (dt->format == NVMTL_G2_DEPTH_FMT_D24S8 ||
                                     dt->format == NVMTL_G2_DEPTH_FMT_D32F_S8);
            e.needs_stencil = has_stencil;
            const uint32_t dt_sc = (dt->sample_count == 0u) ? sample_count : dt->sample_count;
            if (dt_sc != 1u || sample_count != 1u)
                e.reject_mask |= NVMTL_G2_REJECT_MSAA_UNSUPPORTED;
            if (!g2_is_valid_va(dt->z_gpu_va, NVMTL_G2_DEPTH_BASE_ALIGN) ||
                dt->width == 0u || dt->height == 0u ||
                dt->width > NVMTL_GFX11_RT_MAX_DIM || dt->height > NVMTL_GFX11_RT_MAX_DIM ||
                !g2_is_valid_depth_sw_mode(dt->z_sw_mode) ||
                !isfinite(dt->clear_depth)) {
                e.reject_mask |= NVMTL_G2_REJECT_DEPTH_GEOMETRY;
            }
            if (has_stencil && (!g2_is_valid_va(dt->stencil_gpu_va, NVMTL_G2_DEPTH_BASE_ALIGN) ||
                                !g2_is_valid_depth_sw_mode(dt->s_sw_mode))) {
                e.reject_mask |= NVMTL_G2_REJECT_DEPTH_GEOMETRY;
            }
            if (ref_w == 0u) {
                ref_w = dt->width;
                ref_h = dt->height;
            } else if (dt->width != ref_w || dt->height != ref_h) {
                e.reject_mask |= NVMTL_G2_REJECT_DEPTH_GEOMETRY;
            }
        }
    }

    if ((ds->depth_test_enable || ds->depth_write_enable) && !e.needs_depth)
        e.reject_mask |= NVMTL_G2_REJECT_DEPTH_STATE;
    if (ds->stencil_test_enable && !e.needs_stencil)
        e.reject_mask |= NVMTL_G2_REJECT_DEPTH_STATE;
    if (!g2_is_valid_compare_op(ds->depth_compare_op))
        e.reject_mask |= NVMTL_G2_REJECT_DEPTH_STATE;
    if (ds->stencil_test_enable) {
        if (!g2_is_valid_compare_op(ds->front_stencil.compare_op) ||
            !g2_is_valid_stencil_op(ds->front_stencil.fail_op) ||
            !g2_is_valid_stencil_op(ds->front_stencil.depth_fail_op) ||
            !g2_is_valid_stencil_op(ds->front_stencil.pass_op)) {
            e.reject_mask |= NVMTL_G2_REJECT_DEPTH_STATE;
        }
        if (ds->backface_stencil_enable) {
            if (!g2_is_valid_compare_op(ds->back_stencil.compare_op) ||
                !g2_is_valid_stencil_op(ds->back_stencil.fail_op) ||
                !g2_is_valid_stencil_op(ds->back_stencil.depth_fail_op) ||
                !g2_is_valid_stencil_op(ds->back_stencil.pass_op)) {
                e.reject_mask |= NVMTL_G2_REJECT_DEPTH_STATE;
            }
        }
    }

    /* 4. Rasterizer, Viewport, Scissor */
    if (pass->raster.cull_mode != NVMTL_G2_CULL_NONE &&
        pass->raster.cull_mode != NVMTL_G2_CULL_FRONT &&
        pass->raster.cull_mode != NVMTL_G2_CULL_BACK) {
        e.reject_mask |= NVMTL_G2_REJECT_BLEND_OR_RASTER;
    }
    if (pass->raster.front_face != NVMTL_G2_FRONT_FACE_CCW &&
        pass->raster.front_face != NVMTL_G2_FRONT_FACE_CW) {
        e.reject_mask |= NVMTL_G2_REJECT_BLEND_OR_RASTER;
    }
    if (pass->raster.line_fill != 0 && pass->raster.line_fill != 1)
        e.reject_mask |= NVMTL_G2_REJECT_BLEND_OR_RASTER;
    if (pass->has_blend_color &&
        (!isfinite(pass->blend_color[0]) || !isfinite(pass->blend_color[1]) ||
         !isfinite(pass->blend_color[2]) || !isfinite(pass->blend_color[3])))
        e.reject_mask |= NVMTL_G2_REJECT_BLEND_OR_RASTER;

    if (!isfinite(pass->viewport.x) || !isfinite(pass->viewport.y) ||
        !isfinite(pass->viewport.width) || !isfinite(pass->viewport.height) ||
        !isfinite(pass->viewport.min_depth) || !isfinite(pass->viewport.max_depth) ||
        pass->viewport.width <= 0.0f || pass->viewport.height <= 0.0f ||
        pass->viewport.min_depth < 0.0f || pass->viewport.max_depth > 1.0f ||
        pass->viewport.min_depth > pass->viewport.max_depth) {
        e.reject_mask |= NVMTL_G2_REJECT_VIEWPORT_SCISSOR;
    }

    if (pass->has_scissor) {
        if (ref_w == 0u || ref_h == 0u ||
            pass->scissor.width == 0u || pass->scissor.height == 0u ||
            (uint64_t)pass->scissor.x + (uint64_t)pass->scissor.width > (uint64_t)ref_w ||
            (uint64_t)pass->scissor.y + (uint64_t)pass->scissor.height > (uint64_t)ref_h) {
            e.reject_mask |= NVMTL_G2_REJECT_VIEWPORT_SCISSOR;
        }
    }

    /* 5. Optional fence VA */
    if (pass->fence_va != 0ull && !g2_is_valid_va(pass->fence_va, NVMTL_G2_FENCE_ALIGN))
        e.reject_mask |= NVMTL_G2_REJECT_FENCE_VA;

    /* 6. Draw list, shaders, VBOs, IBOs */
    int any_scratch_en = (pass->scratch_bytes_per_wave > 0u || pass->scratch_va != 0ull);
    if (pass->draw_count == 0u || pass->draw_count > NVMTL_G2_MAX_DRAWS || !pass->draws) {
        e.reject_mask |= NVMTL_G2_REJECT_DRAW_LIST;
    } else {
        for (uint32_t i = 0u; i < pass->draw_count; i++) {
            const nvmtl_g2_draw_t *d = &pass->draws[i];
            if (!g2_is_valid_prim_type(d->prim_type))
                e.reject_mask |= NVMTL_G2_REJECT_BLEND_OR_RASTER;
            if (d->vertex_or_index_count == 0u || d->instance_count == 0u)
                e.reject_mask |= NVMTL_G2_REJECT_DRAW_LIST;

            /* Wave 10 W10-NM1: per-draw dynamic state snapshot validation. */
            if (d->has_draw_state) {
                e.reject_mask |= g2_validate_state_values(pass, &d->state, ref_w, ref_h,
                                                          e.needs_depth, e.needs_stencil);
            }

            /* Wave 10 W10-NM1: multi-buffer BDA arrays + optional vertex-input table BDA. */
            const uint32_t vs_nb = g2_stage_buffer_count(d->vs.n_buffers, d->vs.ubo_va);
            const uint32_t ps_nb = g2_stage_buffer_count(d->ps.n_buffers, d->ps.ubo_va);
            if (d->vs.n_buffers > NVMTL_G2_MAX_BUFFER_SLOTS || ps_nb > NVMTL_G2_MAX_BUFFER_SLOTS)
                e.reject_mask |= NVMTL_G2_REJECT_SHADER_META;
            for (uint32_t b = 0u; b < vs_nb && b < NVMTL_G2_MAX_BUFFER_SLOTS; b++) {
                const uint64_t va = g2_stage_buffer_va(d->vs.n_buffers, d->vs.buffer_vas, d->vs.ubo_va, b);
                if (!g2_is_valid_va(va, 4u)) e.reject_mask |= NVMTL_G2_REJECT_SHADER_META;
            }
            for (uint32_t b = 0u; b < ps_nb && b < NVMTL_G2_MAX_BUFFER_SLOTS; b++) {
                const uint64_t va = g2_stage_buffer_va(d->ps.n_buffers, d->ps.buffer_vas, d->ps.ubo_va, b);
                if (!g2_is_valid_va(va, 4u)) e.reject_mask |= NVMTL_G2_REJECT_SHADER_META;
            }
            if (d->vs.vin_table_va != 0ull && !g2_is_valid_va(d->vs.vin_table_va, 16u))
                e.reject_mask |= NVMTL_G2_REJECT_SHADER_META;

            /* Wave 10 W10-NM1: bounded MTLVertexDescriptor metadata. */
            if (d->has_vertex_descriptor) {
                if (d->vertex_attr_count == 0u || d->vertex_attr_count > NVMTL_G2_MAX_VERTEX_ATTRS ||
                    d->vertex_attr_count > NVMTL_G2_MAX_VBOS ||
                    d->vertex_layout_count == 0u || d->vertex_layout_count > NVMTL_G2_MAX_BUFFER_SLOTS) {
                    e.reject_mask |= NVMTL_G2_REJECT_VBO_DESC;
                } else {
                    uint32_t layout_mask = 0u;
                    for (uint32_t l = 0u; l < d->vertex_layout_count; l++) {
                        const nvmtl_g2_vertex_layout_t *ly = &d->vertex_layouts[l];
                        if (ly->buffer_index >= NVMTL_G2_MAX_BUFFER_SLOTS ||
                            (layout_mask & (1u << ly->buffer_index)) != 0u ||
                            !g2_step_valid((uint32_t)ly->step_function, ly->step_rate) ||
                            ly->stride_bytes == 0u || ly->stride_bytes > 0x3FFFu) {
                            e.reject_mask |= NVMTL_G2_REJECT_VBO_DESC;
                        }
                        layout_mask |= (1u << (ly->buffer_index & 31u));
                    }
                    uint32_t loc_mask = 0u;
                    for (uint32_t a = 0u; a < d->vertex_attr_count; a++) {
                        const nvmtl_g2_vertex_attr_t *at = &d->vertex_attrs[a];
                        const uint32_t eb = g2_vbo_elem_bytes(at->format);
                        if (at->location >= 32u || (loc_mask & (1u << at->location)) != 0u ||
                            at->buffer_index >= NVMTL_G2_MAX_BUFFER_SLOTS || eb == 0u ||
                            !g2_step_valid((uint32_t)at->step_function, at->step_rate)) {
                            e.reject_mask |= NVMTL_G2_REJECT_VBO_DESC;
                            continue;
                        }
                        loc_mask |= (1u << at->location);
                        if ((layout_mask & (1u << at->buffer_index)) == 0u) {
                            e.reject_mask |= NVMTL_G2_REJECT_VBO_DESC;
                            continue;
                        }
                        const nvmtl_g2_vertex_layout_t *ly = NULL;
                        for (uint32_t l = 0u; l < d->vertex_layout_count; l++) {
                            if (d->vertex_layouts[l].buffer_index == at->buffer_index) {
                                ly = &d->vertex_layouts[l];
                                break;
                            }
                        }
                        if (!ly || at->offset_bytes >= ly->stride_bytes ||
                            (uint64_t)at->offset_bytes + (uint64_t)eb > (uint64_t)ly->stride_bytes)
                            e.reject_mask |= NVMTL_G2_REJECT_VBO_DESC;
                    }
                }
            }

            /* VS metadata */
            if (!g2_is_valid_va(d->vs.isa_va, NVMTL_GFX11_ISA_ALIGN) ||
                d->vs.wave_size != 32u ||
                d->vs.vs_param_exports > 32u ||
                d->vs.user_sgpr_count > NVMTL_GFX11_MAX_USER_SGPRS) {
                e.reject_mask |= NVMTL_G2_REJECT_SHADER_META;
            }
            if (d->vs.ubo_va != 0ull && !g2_is_valid_va(d->vs.ubo_va, 4u))
                e.reject_mask |= NVMTL_G2_REJECT_SHADER_META;
            if (d->vs.vs_param_exports > 0u)
                e.needs_attr_ring = 1;
            if ((d->vs.rsrc2 & 1u) != 0u)
                any_scratch_en = 1;

            /* PS metadata */
            if (!g2_is_valid_va(d->ps.isa_va, NVMTL_GFX11_ISA_ALIGN) ||
                d->ps.wave_size != 32u ||
                !g2_spi_ps_input_valid(d->ps.spi_ps_input_ena) ||
                !g2_spi_ps_input_valid(d->ps.spi_ps_input_addr) ||
                d->ps.num_interp > 32u ||
                d->ps.n_ps_input_cntl > NVMTL_G2_MAX_PS_INPUT_CNTL ||
                d->ps.user_sgpr_count > NVMTL_GFX11_MAX_USER_SGPRS) {
                e.reject_mask |= NVMTL_G2_REJECT_SHADER_META;
            }
            if (d->ps.ubo_va != 0ull && !g2_is_valid_va(d->ps.ubo_va, 4u))
                e.reject_mask |= NVMTL_G2_REJECT_SHADER_META;
            /* Wave 18B W18B-NM1 (Item 272): per-draw PS Set-0 descriptor table override validation.
             * 0 inherits pass->set0_table_va; a non-zero override (or a dirty re-emit request) must
             * resolve to a non-zero 64B-aligned high-window VMID-B Set-0 table VA. */
            {
                const uint64_t ps_tbl_va = (d->ps_desc_table_va != 0ull)
                                               ? d->ps_desc_table_va : pass->set0_table_va;
                if ((d->ps_desc_table_va != 0ull || d->ps_desc_table_dirty != 0u) &&
                    (ps_tbl_va == 0ull || !g2_is_valid_va(ps_tbl_va, 64u) ||
                     (uint32_t)(ps_tbl_va >> 32) != NVMTL_PM4_DESC_PTR_HIGH)) {
                    e.reject_mask |= NVMTL_G2_REJECT_TEXTURE_DESC;
                }
            }
            if ((d->ps.rsrc2 & 1u) != 0u)
                any_scratch_en = 1;
            if (pass->color_target_count > 0u) {
                for (uint32_t m = 0u; m < pass->color_target_count; m++) {
                    if (((d->ps.spi_shader_col_format >> (m * 4u)) & 0xFu) == 0u)
                        e.reject_mask |= NVMTL_G2_REJECT_SHADER_META;
                    if (((d->ps.cb_shader_mask >> (m * 4u)) & 0xFu) == 0u)
                        e.reject_mask |= NVMTL_G2_REJECT_SHADER_META;
                }
            }

            /* VBOs */
            if (d->vbo_count > NVMTL_G2_MAX_VBOS) {
                e.reject_mask |= NVMTL_G2_REJECT_VBO_DESC;
            } else {
                for (uint32_t v = 0u; v < d->vbo_count; v++) {
                    uint32_t tmp_v[4];
                    if (nvmtl_g2_build_vbo_vdesc(&d->vbos[v], tmp_v) != NVMTL_G2_OK)
                        e.reject_mask |= NVMTL_G2_REJECT_VBO_DESC;
                }
                if (d->vbo_table_va != 0ull && !g2_is_valid_va(d->vbo_table_va, 16u))
                    e.reject_mask |= NVMTL_G2_REJECT_VBO_DESC;
            }

            /* IBO */
            if (d->index_type == NVMTL_G2_INDEX_NONE) {
                /* Non-indexed draw */
            } else if (d->index_type == NVMTL_G2_INDEX_UINT16) {
                if (!g2_is_valid_va(d->ibo_va, 2u) || d->ibo_max_indices < d->vertex_or_index_count)
                    e.reject_mask |= NVMTL_G2_REJECT_IBO_DESC;
            } else if (d->index_type == NVMTL_G2_INDEX_UINT32) {
                if (!g2_is_valid_va(d->ibo_va, 4u) || d->ibo_max_indices < d->vertex_or_index_count)
                    e.reject_mask |= NVMTL_G2_REJECT_IBO_DESC;
            } else {
                e.reject_mask |= NVMTL_G2_REJECT_IBO_DESC;
            }
        }
    }

    /* 7. Attribute Ring check */
    if (e.needs_attr_ring || pass->attr_ring_va != 0ull) {
        if (!g2_is_valid_attr_ring(pass->attr_ring_va, pass->attr_ring_bytes))
            e.reject_mask |= NVMTL_G2_REJECT_ATTR_RING;
    }

    /* 8. Graphics Scratch Ring check */
    e.needs_scratch = any_scratch_en;
    if (any_scratch_en) {
        if (!g2_is_valid_va(pass->scratch_va, 256u) ||
            pass->scratch_waves == 0u || pass->scratch_waves > 0xFFFu ||
            pass->scratch_bytes_per_wave == 0u ||
            (pass->scratch_bytes_per_wave & 255u) != 0u ||
            (pass->scratch_bytes_per_wave >> 8) > 0x3FFFFu) {
            e.reject_mask |= NVMTL_G2_REJECT_SCRATCH;
        }
    }

    e.eligible = (e.reject_mask == NVMTL_G2_REJECT_NONE) ? 1 : 0;
    return e;
}

/* ---- GFX11 Hardware State Emitters ------------------------------------------------------------------------------- */

static nvmtl_g2_status_t g2_emit_cold_state_preamble(nvmtl_gfx11_ib *ib, const nvmtl_g2_pass_desc_t *pass,
                                                     const nvmtl_g2_eligibility_t *elig,
                                                     int emit_context_control)
{
    /* Reuse the verified GFX11 Phoenix base preamble (includes PKT3_CONTEXT_CONTROL, SH defaults,
     * PR #113 PA_SC_VRS_OVERRIDE_CNTL=0 [PASSTHRU 1x1], GE_VRS_RATE=0 [1x1], 1x MSAA centroid priority
     * and pixel-center sample-loc reset, guardband, PBB disabled, and PIXEL_PIPE_STAT_CONTROL).
     * A continuation pass (resolve suffix) omits PKT3_CONTEXT_CONTROL; the IB already emitted one. */
    nvmtl_gfx11_render_status rst = nvmtl_gfx11_emit_preamble_ex(ib, emit_context_control);
    if (rst != NVMTL_GFX11_RENDER_OK)
        return (rst == NVMTL_GFX11_RENDER_ERR_OVERFLOW) ? NVMTL_G2_ERR_OVERFLOW : NVMTL_G2_ERR_ARG;

    nvmtl_g2_status_t st;

    /* Wave 13 W13-NM1: 1x PA_SC_MODE_CNTL_0 parity with RADV.
     * The shared base preamble above sets only VPORT_SCISSOR_ENABLE (0x2); Mesa RADV sets
     * ALTERNATE_RBS_PER_TILE | VPORT_SCISSOR_ENABLE (0x22) for every gfx9+ 1x pass
     * (radv_cmd_buffer.c:13682-13713) and NVMTL_EXT_PA_SC_MODE_CNTL_0_1X is the same 0x22.
     * Wave 14C fix #1: G2 is 1x-only (MSAA is rejected by nvmtl_g2_classify_pass), so the
     * 4x MSAA state path is no longer emitted. */
    if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028A48_PA_SC_MODE_CNTL_0,
                              NVMTL_EXT_PA_SC_MODE_CNTL_0_1X)) != NVMTL_G2_OK)
        return st;

    /* GFX11 Graphics Scratch Ring safety programming (ac_cmdbuf_cp.c:388-391):
     * Always explicitly program SPI_TMPRING_SIZE + SPI_GFX_SCRATCH_BASE_LO/HI so a prior
     * RADV submission's scratch ring never leaks into our cold-state IB. */
    uint32_t tmpring_val = 0u;
    uint32_t scratch_lo = 0u;
    uint32_t scratch_hi = 0u;
    if (elig->needs_scratch) {
        const uint32_t wavesize_256b = pass->scratch_bytes_per_wave >> 8;
        tmpring_val = NVMTL_G2_S_0286E8_WAVES(pass->scratch_waves) |
                      NVMTL_G2_S_0286E8_WAVESIZE(wavesize_256b);
        scratch_lo = (uint32_t)(pass->scratch_va >> 8);
        scratch_hi = NVMTL_G2_S_0286F0_DATA((uint32_t)(pass->scratch_va >> 40));
    }
    const uint32_t scratch_seq[3] = { tmpring_val, scratch_lo, scratch_hi };
    if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_G2_R_0286E8_SPI_TMPRING_SIZE, scratch_seq, 3u)) != NVMTL_G2_OK)
        return st;

    /* GFX11 SPI Attribute Ring (UCONFIG 0x31110..0x3111C) preceded by BOTTOM_OF_PIPE_TS PWS idle wait
     * (ac_cmdbuf_cp.c:295-310). Always emit when attr_ring_va is provided (required when VS exports > 0). */
    if (elig->needs_attr_ring || pass->attr_ring_va != 0ull) {
        if ((st = g2_ib_reserve(ib, 16u)) != NVMTL_G2_OK) return st;

        /* PWS RELEASE_MEM BOTTOM_OF_PIPE_TS */
        const uint32_t rel_w1 = NVMTL_GFX11_S_491_EVENT_TYPE(NVMTL_G2_V_028A90_BOTTOM_OF_PIPE_TS) |
                                NVMTL_GFX11_S_491_EVENT_INDEX(NVMTL_GFX11_V_491_END_OF_PIPE) |
                                NVMTL_GFX11_S_491_PWS_ENABLE(1u);
        g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u));
        g2_ib_push(ib, rel_w1);
        g2_ib_push(ib, 0u);
        g2_ib_push(ib, 0u);
        g2_ib_push(ib, 0u);
        g2_ib_push(ib, 0u);
        g2_ib_push(ib, 0u);
        g2_ib_push(ib, 0u);

        /* PWS ACQUIRE_MEM wait in CP_ME */
        const uint32_t acq_w1 = NVMTL_GFX11_S_581B_PWS_STAGE_SEL(NVMTL_GFX11_V_581B_CP_ME) |
                                NVMTL_GFX11_S_581B_PWS_COUNTER_SEL(NVMTL_GFX11_V_581B_TS_SELECT) |
                                NVMTL_GFX11_S_581B_PWS_ENA2(1u) |
                                NVMTL_GFX11_S_581B_PWS_COUNT(0u);
        g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_ACQUIRE_MEM, 7u));
        g2_ib_push(ib, acq_w1);
        g2_ib_push(ib, 0xFFFFFFFFu);
        g2_ib_push(ib, 0x01FFFFFFu);
        g2_ib_push(ib, 0u);
        g2_ib_push(ib, 0u);
        g2_ib_push(ib, NVMTL_GFX11_S_586B_PWS_ENA(1u));
        g2_ib_push(ib, 0u);

        /* SPI_ATTRIBUTE_RING_BASE = VA[47:16] = (uint32_t)(va >> 16) (supports 0xFFFF800000000000 -> 0x80000000). */
        const uint32_t attr_base = NVMTL_G2_ATTR_RING_BASE_ENCODE(pass->attr_ring_va);
        const uint32_t mem_size_64k = (pass->attr_ring_bytes >> 16) - 1u;
        const uint32_t attr_size = NVMTL_G2_S_03111C_MEM_SIZE(mem_size_64k) |
                                   NVMTL_G2_S_03111C_BIG_PAGE(0u) |
                                   NVMTL_G2_S_03111C_L1_POLICY(1u);
        const uint32_t attr_regs[4] = {
            NVMTL_G2_SPI_GS_THROTTLE_CNTL1_VAL,
            NVMTL_G2_SPI_GS_THROTTLE_CNTL2_VAL,
            attr_base,
            attr_size,
        };
        if ((st = g2_emit_ucfg_reg_seq(ib, NVMTL_G2_R_031110_SPI_GS_THROTTLE_CNTL1, attr_regs, 4u)) != NVMTL_G2_OK)
            return st;
    }

    /* Pre-pass GCR cache invalidation (I$/K$/L0/L1/L2) so vertex/index/UBO/ISA reads see host writes. */
    if ((st = g2_ib_reserve(ib, 8u)) != NVMTL_G2_OK) return st;
    const uint32_t gcr_inv = NVMTL_G2_S_587_GLI_INV(NVMTL_G2_V_587_GLI_ALL) |
                             NVMTL_GFX11_S_587_GLK_INV(1u) |
                             NVMTL_GFX11_S_587_GLV_INV(1u) |
                             NVMTL_GFX11_S_587_GL1_INV(1u) |
                             NVMTL_GFX11_S_587_GL2_INV(1u) |
                             NVMTL_GFX11_S_587_GL2_WB(1u);
    g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_ACQUIRE_MEM, 7u));
    g2_ib_push(ib, NVMTL_GFX11_S_581A_ENGINE_SEL(NVMTL_GFX11_V_581A_MICRO_ENGINE));
    g2_ib_push(ib, 0xFFFFFFFFu);
    g2_ib_push(ib, 0x01FFFFFFu);
    g2_ib_push(ib, 0u);
    g2_ib_push(ib, 0u);
    g2_ib_push(ib, 0x0000000Au); /* POLL_INTERVAL */
    g2_ib_push(ib, gcr_inv);

    return NVMTL_G2_OK;
}

static uint32_t g2_calc_sc_mode(const nvmtl_g2_raster_state_t *r);

static nvmtl_g2_status_t g2_emit_viewport_scissor_raster(nvmtl_gfx11_ib *ib, const nvmtl_g2_pass_desc_t *pass)
{
    nvmtl_g2_status_t st;
    const uint32_t rt_w = (pass->color_target_count > 0u) ? pass->color_targets[0].width : pass->depth_target.width;
    const uint32_t rt_h = (pass->color_target_count > 0u) ? pass->color_targets[0].height : pass->depth_target.height;

    const uint32_t sc_x0 = pass->has_scissor ? pass->scissor.x : 0u;
    const uint32_t sc_y0 = pass->has_scissor ? pass->scissor.y : 0u;
    const uint32_t sc_x1 = pass->has_scissor ? (pass->scissor.x + pass->scissor.width) : rt_w;
    const uint32_t sc_y1 = pass->has_scissor ? (pass->scissor.y + pass->scissor.height) : rt_h;

    const uint32_t full_br = (rt_w & 0xFFFFu) | ((rt_h & 0xFFFFu) << 16);
    const uint32_t screen_sc[2] = { 0u, full_br };
    if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_R_028030_PA_SC_SCREEN_SCISSOR_TL, screen_sc, 2u)) != NVMTL_G2_OK)
        return st;

    const uint32_t sc_pair[2] = { NVMTL_G2_SCISSOR_TL(sc_x0, sc_y0), NVMTL_G2_SCISSOR_BR(sc_x1, sc_y1) };
    if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_R_028204_PA_SC_WINDOW_SCISSOR_TL, sc_pair, 2u)) != NVMTL_G2_OK)
        return st;
    if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_R_028240_PA_SC_GENERIC_SCISSOR_TL, sc_pair, 2u)) != NVMTL_G2_OK)
        return st;
    if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_R_028250_PA_SC_VPORT_SCISSOR_0_TL, sc_pair, 2u)) != NVMTL_G2_OK)
        return st;

    /* 3D Viewport Z range [min_depth, max_depth] & transform X/Y/Z scale + offset */
    const uint32_t zrange[2] = {
        g2_f32_to_u32(pass->viewport.min_depth),
        g2_f32_to_u32(pass->viewport.max_depth),
    };
    if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_R_0282D0_PA_SC_VPORT_ZMIN_0, zrange, 2u)) != NVMTL_G2_OK)
        return st;

    const float half_w = 0.5f * pass->viewport.width;
    const float half_h = 0.5f * pass->viewport.height;
    const float z_scale = pass->viewport.max_depth - pass->viewport.min_depth;
    /* Metal clip space has +Y up, while the GFX11 window/framebuffer Y axis increases downward (top-left
     * origin). PA_CL_VPORT_YSCALE = -half_h maps NDC y = +1 to window y = viewport.y (the viewport top) and
     * NDC y = -1 to viewport.y + height, exactly matching the negative-height Vulkan viewport
     * ({x, y + h, w, -h}) the RADV path programs for the same MTLViewport (nvmtl_vk_cmd_set_viewport), and
     * keeping Metal's visual winding order intact for PA_SU_SC_MODE_CNTL.FACE. */
    const uint32_t vp_xform[6] = {
        g2_f32_to_u32(half_w),
        g2_f32_to_u32(pass->viewport.x + half_w),
        g2_f32_to_u32(-half_h),
        g2_f32_to_u32(pass->viewport.y + half_h),
        g2_f32_to_u32(z_scale),
        g2_f32_to_u32(pass->viewport.min_depth),
    };
    if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_R_02843C_PA_CL_VPORT_XSCALE, vp_xform, 6u)) != NVMTL_G2_OK)
        return st;

    /* PA_CL_CLIP_CNTL (R_028810): Metal/DX [0,1] Z clip space + linear attr clip + optional depth clamp */
    const uint32_t clip_cntl = NVMTL_G2_S_028810_DX_CLIP_SPACE_DEF(1u) |
                               NVMTL_G2_S_028810_DX_LINEAR_ATTR_CLIP_ENA(1u) |
                               NVMTL_G2_S_028810_ZCLIP_NEAR_DISABLE(pass->depth_stencil.depth_clamp_enable ? 1u : 0u) |
                               NVMTL_G2_S_028810_ZCLIP_FAR_DISABLE(pass->depth_stencil.depth_clamp_enable ? 1u : 0u);
    if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028810_PA_CL_CLIP_CNTL, clip_cntl)) != NVMTL_G2_OK)
        return st;

    /* PA_SU_SC_MODE_CNTL (R_028814): cull front/back, CW/CCW front face, triangle fill, provoking vertex */
    const uint32_t sc_mode = g2_calc_sc_mode(&pass->raster);
    if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028814_PA_SU_SC_MODE_CNTL, sc_mode)) != NVMTL_G2_OK)
        return st;

    /* PA_CL_VTE_CNTL (R_028818): viewport X/Y/Z scale+offset + 1/W0 format */
    return g2_emit_ctx_reg(ib, NVMTL_R_028818_PA_CL_VTE_CNTL, NVMTL_G2_PA_CL_VTE_CNTL_3D_DEFAULT);
}

/* ---- Wave 10 W10-NM1: Per-Draw Dynamic State Helpers & Delta Emitter ------------------------------------------- */

static void g2_encode_blend_regs(nvmtl_g2_blend_mode_t blend, uint32_t *out_cb_blend, uint32_t *out_sx_opt);

static void g2_effective_draw_state(const nvmtl_g2_pass_desc_t *pass, const nvmtl_g2_draw_t *d,
                                    nvmtl_g2_draw_state_t *out)
{
    memset(out, 0, sizeof *out);
    if (d->has_draw_state) {
        *out = d->state;
        if (!out->has_blend_color && pass->has_blend_color) {
            out->has_blend_color = 1;
            memcpy(out->blend_color, pass->blend_color, sizeof out->blend_color);
        }
        return;
    }
    out->viewport = pass->viewport;
    out->has_scissor = pass->has_scissor;
    out->scissor = pass->scissor;
    out->raster = pass->raster;
    out->depth_stencil = pass->depth_stencil;
    if (pass->has_blend_color) {
        out->has_blend_color = 1;
        memcpy(out->blend_color, pass->blend_color, sizeof out->blend_color);
    }
    for (uint32_t i = 0u; i < NVMTL_G2_MAX_COLOR_TARGETS; i++) {
        if (i < pass->color_target_count) {
            out->blend[i] = pass->color_targets[i].blend;
            out->write_mask[i] = pass->color_targets[i].write_mask;
            out->has_blend_state[i] = pass->color_targets[i].has_blend_state;
            if (out->has_blend_state[i]) out->blend_state[i] = pass->color_targets[i].blend_state;
        } else {
            out->blend[i] = NVMTL_G2_BLEND_OPAQUE;
            out->write_mask[i] = 0u;
            out->has_blend_state[i] = 0;
        }
    }
}

static void g2_pass_state(const nvmtl_g2_pass_desc_t *pass, nvmtl_g2_draw_state_t *out)
{
    memset(out, 0, sizeof *out);
    out->viewport = pass->viewport;
    out->has_scissor = pass->has_scissor;
    out->scissor = pass->scissor;
    out->raster = pass->raster;
    out->depth_stencil = pass->depth_stencil;
    if (pass->has_blend_color) {
        out->has_blend_color = 1;
        memcpy(out->blend_color, pass->blend_color, sizeof out->blend_color);
    }
    for (uint32_t i = 0u; i < NVMTL_G2_MAX_COLOR_TARGETS; i++) {
        if (i < pass->color_target_count) {
            out->blend[i] = pass->color_targets[i].blend;
            out->write_mask[i] = pass->color_targets[i].write_mask;
            out->has_blend_state[i] = pass->color_targets[i].has_blend_state;
            if (out->has_blend_state[i]) out->blend_state[i] = pass->color_targets[i].blend_state;
        } else {
            out->blend[i] = NVMTL_G2_BLEND_OPAQUE;
            out->write_mask[i] = 0u;
            out->has_blend_state[i] = 0;
        }
    }
}

static uint32_t g2_calc_sc_mode(const nvmtl_g2_raster_state_t *r)
{
    const uint32_t cull_front = (r->cull_mode == NVMTL_G2_CULL_FRONT) ? 1u : 0u;
    const uint32_t cull_back  = (r->cull_mode == NVMTL_G2_CULL_BACK) ? 1u : 0u;
    const uint32_t ptype = r->line_fill ? NVMTL_G2_V_028814_X_DRAW_LINES : NVMTL_G2_V_028814_X_DRAW_TRIANGLES;
    /* Matches radv_emit_raster_state(): POLY_MODE != TRIANGLES enables DUAL_MODE + KEEP_TOGETHER_ENABLE (gfx10-11). */
    return NVMTL_G2_S_028814_CULL_FRONT(cull_front) |
           NVMTL_G2_S_028814_CULL_BACK(cull_back) |
           NVMTL_G2_S_028814_FACE((uint32_t)r->front_face) |
           NVMTL_G2_S_028814_POLY_MODE(r->line_fill ? NVMTL_G2_V_028814_X_DUAL_MODE : NVMTL_G2_V_028814_X_DISABLE_POLY_MODE) |
           NVMTL_G2_S_028814_POLYMODE_FRONT_PTYPE(ptype) |
           NVMTL_G2_S_028814_POLYMODE_BACK_PTYPE(ptype) |
           NVMTL_G2_S_028814_PROVOKING_VTX_LAST(r->provoking_vtx_last ? 1u : 0u) |
           NVMTL_G2_S_028814_KEEP_TOGETHER_ENABLE(r->line_fill ? 1u : 0u);
}

static uint32_t g2_calc_clip_cntl(int depth_clamp_enable)
{
    return NVMTL_G2_S_028810_DX_CLIP_SPACE_DEF(1u) |
           NVMTL_G2_S_028810_DX_LINEAR_ATTR_CLIP_ENA(1u) |
           NVMTL_G2_S_028810_ZCLIP_NEAR_DISABLE(depth_clamp_enable ? 1u : 0u) |
           NVMTL_G2_S_028810_ZCLIP_FAR_DISABLE(depth_clamp_enable ? 1u : 0u);
}

static uint32_t g2_calc_db_depth_ctrl(const nvmtl_g2_depth_stencil_state_t *ds)
{
    const nvmtl_g2_stencil_face_t *sf = &ds->front_stencil;
    const nvmtl_g2_stencil_face_t *sb = ds->backface_stencil_enable ? &ds->back_stencil : &ds->front_stencil;
    return NVMTL_G2_S_028800_STENCIL_ENABLE(ds->stencil_test_enable ? 1u : 0u) |
           NVMTL_G2_S_028800_Z_ENABLE(ds->depth_test_enable ? 1u : 0u) |
           NVMTL_G2_S_028800_Z_WRITE_ENABLE((ds->depth_test_enable && ds->depth_write_enable) ? 1u : 0u) |
           NVMTL_G2_S_028800_ZFUNC((uint32_t)ds->depth_compare_op) |
           NVMTL_G2_S_028800_BACKFACE_ENABLE(ds->backface_stencil_enable ? 1u : 0u) |
           NVMTL_G2_S_028800_STENCILFUNC(ds->stencil_test_enable ? (uint32_t)sf->compare_op : 0u) |
           NVMTL_G2_S_028800_STENCILFUNC_BF(ds->stencil_test_enable ? (uint32_t)sb->compare_op : 0u);
}

static void g2_calc_stencil_seq(const nvmtl_g2_depth_stencil_state_t *ds, uint32_t out[3])
{
    const nvmtl_g2_stencil_face_t *sf = &ds->front_stencil;
    const nvmtl_g2_stencil_face_t *sb = ds->backface_stencil_enable ? &ds->back_stencil : &ds->front_stencil;
    out[0] = ds->stencil_test_enable
        ? (NVMTL_G2_S_02842C_STENCILFAIL((uint32_t)sf->fail_op) |
           NVMTL_G2_S_02842C_STENCILZPASS((uint32_t)sf->pass_op) |
           NVMTL_G2_S_02842C_STENCILZFAIL((uint32_t)sf->depth_fail_op) |
           NVMTL_G2_S_02842C_STENCILFAIL_BF((uint32_t)sb->fail_op) |
           NVMTL_G2_S_02842C_STENCILZPASS_BF((uint32_t)sb->pass_op) |
           NVMTL_G2_S_02842C_STENCILZFAIL_BF((uint32_t)sb->depth_fail_op))
        : 0u;
    out[1] = NVMTL_G2_S_028430_STENCILTESTVAL(sf->reference) |
             NVMTL_G2_S_028430_STENCILMASK(sf->read_mask) |
             NVMTL_G2_S_028430_STENCILWRITEMASK(sf->write_mask) |
             NVMTL_G2_S_028430_STENCILOPVAL(1u);
    out[2] = NVMTL_G2_S_028430_STENCILTESTVAL(sb->reference) |
             NVMTL_G2_S_028430_STENCILMASK(sb->read_mask) |
             NVMTL_G2_S_028430_STENCILWRITEMASK(sb->write_mask) |
             NVMTL_G2_S_028430_STENCILOPVAL(1u);
}

static void g2_calc_blend_group(const nvmtl_g2_pass_desc_t *pass, const nvmtl_g2_draw_state_t *st,
                                uint32_t *out_target_mask, uint32_t cb_blend[4], uint32_t sx_opt[4])
{
    uint32_t tm = 0u;
    for (uint32_t i = 0u; i < 4u; i++) {
        if (i < pass->color_target_count) {
            const uint32_t mask4 = (st->write_mask[i] == 0u) ? 0xFu : ((uint32_t)st->write_mask[i] & 0xFu);
            tm |= (mask4 << (i * 4u));
            if (st->has_blend_state[i]) {
                if (nvmtl_g2_encode_blend_state(&st->blend_state[i], &cb_blend[i], &sx_opt[i]) != NVMTL_G2_OK) {
                    g2_encode_blend_regs(NVMTL_G2_BLEND_OPAQUE, &cb_blend[i], &sx_opt[i]);
                }
            } else {
                g2_encode_blend_regs(st->blend[i], &cb_blend[i], &sx_opt[i]);
            }
        } else {
            g2_encode_blend_regs(NVMTL_G2_BLEND_OPAQUE, &cb_blend[i], &sx_opt[i]);
        }
    }
    *out_target_mask = tm;
}

static nvmtl_g2_status_t g2_emit_state_delta(nvmtl_gfx11_ib *ib, const nvmtl_g2_pass_desc_t *pass,
                                             const nvmtl_g2_draw_state_t *cur,
                                             const nvmtl_g2_draw_state_t *nxt)
{
    nvmtl_g2_status_t st;
    const uint32_t rt_w = (pass->color_target_count > 0u) ? pass->color_targets[0].width : pass->depth_target.width;
    const uint32_t rt_h = (pass->color_target_count > 0u) ? pass->color_targets[0].height : pass->depth_target.height;
    const int depth_active = (pass->depth_target.format != NVMTL_G2_DEPTH_FMT_NONE);

    if (memcmp(&cur->viewport, &nxt->viewport, sizeof cur->viewport) != 0) {
        const uint32_t zrange[2] = {
            g2_f32_to_u32(nxt->viewport.min_depth),
            g2_f32_to_u32(nxt->viewport.max_depth),
        };
        if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_R_0282D0_PA_SC_VPORT_ZMIN_0, zrange, 2u)) != NVMTL_G2_OK)
            return st;
        const float half_w = 0.5f * nxt->viewport.width;
        const float half_h = 0.5f * nxt->viewport.height;
        const float z_scale = nxt->viewport.max_depth - nxt->viewport.min_depth;
        /* Same Metal-convention transform as g2_emit_viewport_scissor_raster(): negative YSCALE maps NDC +Y
         * (Metal clip-space up) to the viewport's top edge. */
        const uint32_t vp_xform[6] = {
            g2_f32_to_u32(half_w),
            g2_f32_to_u32(nxt->viewport.x + half_w),
            g2_f32_to_u32(-half_h),
            g2_f32_to_u32(nxt->viewport.y + half_h),
            g2_f32_to_u32(z_scale),
            g2_f32_to_u32(nxt->viewport.min_depth),
        };
        if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_R_02843C_PA_CL_VPORT_XSCALE, vp_xform, 6u)) != NVMTL_G2_OK)
            return st;
    }

    if (cur->has_scissor != nxt->has_scissor ||
        (nxt->has_scissor && memcmp(&cur->scissor, &nxt->scissor, sizeof cur->scissor) != 0)) {
        const uint32_t sc_x0 = nxt->has_scissor ? nxt->scissor.x : 0u;
        const uint32_t sc_y0 = nxt->has_scissor ? nxt->scissor.y : 0u;
        const uint32_t sc_x1 = nxt->has_scissor ? (nxt->scissor.x + nxt->scissor.width) : rt_w;
        const uint32_t sc_y1 = nxt->has_scissor ? (nxt->scissor.y + nxt->scissor.height) : rt_h;
        const uint32_t sc_pair[2] = { NVMTL_G2_SCISSOR_TL(sc_x0, sc_y0), NVMTL_G2_SCISSOR_BR(sc_x1, sc_y1) };
        if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_R_028204_PA_SC_WINDOW_SCISSOR_TL, sc_pair, 2u)) != NVMTL_G2_OK)
            return st;
        if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_R_028240_PA_SC_GENERIC_SCISSOR_TL, sc_pair, 2u)) != NVMTL_G2_OK)
            return st;
        if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_R_028250_PA_SC_VPORT_SCISSOR_0_TL, sc_pair, 2u)) != NVMTL_G2_OK)
            return st;
    }

    const uint32_t sc_mode_cur = g2_calc_sc_mode(&cur->raster);
    const uint32_t sc_mode_nxt = g2_calc_sc_mode(&nxt->raster);
    if (sc_mode_cur != sc_mode_nxt) {
        if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028814_PA_SU_SC_MODE_CNTL, sc_mode_nxt)) != NVMTL_G2_OK)
            return st;
    }

    if (cur->depth_stencil.depth_clamp_enable != nxt->depth_stencil.depth_clamp_enable) {
        if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028810_PA_CL_CLIP_CNTL,
                                  g2_calc_clip_cntl(nxt->depth_stencil.depth_clamp_enable))) != NVMTL_G2_OK)
            return st;
    }

    if (depth_active) {
        const uint32_t dbc_cur = g2_calc_db_depth_ctrl(&cur->depth_stencil);
        const uint32_t dbc_nxt = g2_calc_db_depth_ctrl(&nxt->depth_stencil);
        if (dbc_cur != dbc_nxt) {
            if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028800_DB_DEPTH_CONTROL, dbc_nxt)) != NVMTL_G2_OK)
                return st;
        }
        uint32_t s_cur[3], s_nxt[3];
        g2_calc_stencil_seq(&cur->depth_stencil, s_cur);
        g2_calc_stencil_seq(&nxt->depth_stencil, s_nxt);
        if (s_cur[0] != s_nxt[0]) {
            if ((st = g2_emit_ctx_reg(ib, NVMTL_R_02842C_DB_STENCIL_CONTROL, s_nxt[0])) != NVMTL_G2_OK)
                return st;
        }
        if (s_cur[1] != s_nxt[1]) {
            if ((st = g2_emit_ctx_reg(ib, NVMTL_G2_R_028430_DB_STENCILREFMASK, s_nxt[1])) != NVMTL_G2_OK)
                return st;
        }
        if (s_cur[2] != s_nxt[2]) {
            if ((st = g2_emit_ctx_reg(ib, NVMTL_G2_R_028434_DB_STENCILREFMASK_BF, s_nxt[2])) != NVMTL_G2_OK)
                return st;
        }
    }

    uint32_t tm_cur = 0u, tm_nxt = 0u;
    uint32_t cb_cur[4], sx_cur[4], cb_nxt[4], sx_nxt[4];
    g2_calc_blend_group(pass, cur, &tm_cur, cb_cur, sx_cur);
    g2_calc_blend_group(pass, nxt, &tm_nxt, cb_nxt, sx_nxt);
    if (tm_cur != tm_nxt || memcmp(cb_cur, cb_nxt, sizeof cb_cur) != 0 ||
        memcmp(sx_cur, sx_nxt, sizeof sx_cur) != 0) {
        if (tm_cur != tm_nxt) {
            if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028238_CB_TARGET_MASK, tm_nxt)) != NVMTL_G2_OK)
                return st;
        }
        if (memcmp(cb_cur, cb_nxt, sizeof cb_cur) != 0) {
            if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_G2_CB_BLEND_CONTROL(0u), cb_nxt,
                                          NVMTL_G2_MAX_COLOR_TARGETS)) != NVMTL_G2_OK)
                return st;
        }
        if (memcmp(sx_cur, sx_nxt, sizeof sx_cur) != 0) {
            if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_G2_SX_MRT_BLEND_OPT(0u), sx_nxt,
                                          NVMTL_G2_MAX_COLOR_TARGETS)) != NVMTL_G2_OK)
                return st;
        }
    }
    if (cur->has_blend_color != nxt->has_blend_color ||
        (nxt->has_blend_color && memcmp(cur->blend_color, nxt->blend_color, sizeof nxt->blend_color) != 0)) {
        const float bc[4] = {
            nxt->has_blend_color ? nxt->blend_color[0] : 0.0f,
            nxt->has_blend_color ? nxt->blend_color[1] : 0.0f,
            nxt->has_blend_color ? nxt->blend_color[2] : 0.0f,
            nxt->has_blend_color ? nxt->blend_color[3] : 0.0f,
        };
        const uint32_t bcu[4] = {
            g2_f32_to_u32(bc[0]), g2_f32_to_u32(bc[1]),
            g2_f32_to_u32(bc[2]), g2_f32_to_u32(bc[3]),
        };
        if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_G2_R_028414_CB_BLEND_RED, bcu, 4u)) != NVMTL_G2_OK)
            return st;
    }
    return NVMTL_G2_OK;
}

static void g2_encode_blend_regs(nvmtl_g2_blend_mode_t blend, uint32_t *out_cb_blend, uint32_t *out_sx_opt)
{
    switch (blend) {
    case NVMTL_G2_BLEND_PREMUL_SRCOVER:
        *out_cb_blend = NVMTL_S_028780_COLOR_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
                        NVMTL_S_028780_COLOR_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                        NVMTL_S_028780_COLOR_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
                        NVMTL_S_028780_ALPHA_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
                        NVMTL_S_028780_ALPHA_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                        NVMTL_S_028780_ALPHA_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
                        NVMTL_S_028780_SEPARATE_ALPHA_BLEND(1u) |
                        NVMTL_S_028780_ENABLE(1u);
        *out_sx_opt = NVMTL_S_028760_COLOR_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                      NVMTL_S_028760_COLOR_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
                      NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD) |
                      NVMTL_S_028760_ALPHA_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                      NVMTL_S_028760_ALPHA_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
                      NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD);
        break;
    case NVMTL_G2_BLEND_SRC_ALPHA_OVER:
        *out_cb_blend = NVMTL_S_028780_COLOR_SRCBLEND(NVMTL_V_028780_BLEND_SRC_ALPHA) |
                        NVMTL_S_028780_COLOR_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                        NVMTL_S_028780_COLOR_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
                        NVMTL_S_028780_ALPHA_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
                        NVMTL_S_028780_ALPHA_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                        NVMTL_S_028780_ALPHA_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
                        NVMTL_S_028780_SEPARATE_ALPHA_BLEND(1u) |
                        NVMTL_S_028780_ENABLE(1u);
        *out_sx_opt = NVMTL_S_028760_COLOR_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A1_IGNORE_A0) |
                      NVMTL_S_028760_COLOR_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
                      NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD) |
                      NVMTL_S_028760_ALPHA_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                      NVMTL_S_028760_ALPHA_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
                      NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD);
        break;
    case NVMTL_G2_BLEND_ADDITIVE:
        *out_cb_blend = NVMTL_S_028780_COLOR_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
                        NVMTL_S_028780_COLOR_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                        NVMTL_S_028780_COLOR_DESTBLEND(NVMTL_V_028780_BLEND_ONE) |
                        NVMTL_S_028780_ALPHA_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
                        NVMTL_S_028780_ALPHA_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                        NVMTL_S_028780_ALPHA_DESTBLEND(NVMTL_V_028780_BLEND_ONE) |
                        NVMTL_S_028780_SEPARATE_ALPHA_BLEND(1u) |
                        NVMTL_S_028780_ENABLE(1u);
        *out_sx_opt = NVMTL_S_028760_COLOR_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                      NVMTL_S_028760_COLOR_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                      NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD) |
                      NVMTL_S_028760_ALPHA_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                      NVMTL_S_028760_ALPHA_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                      NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD);
        break;
    case NVMTL_G2_BLEND_OPAQUE:
    default:
        *out_cb_blend = 0u;
        *out_sx_opt = NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_BLEND_DISABLED) |
                      NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_BLEND_DISABLED);
        break;
    }
}

static nvmtl_g2_status_t g2_emit_mrt_color_targets(nvmtl_gfx11_ib *ib, const nvmtl_g2_pass_desc_t *pass)
{
    nvmtl_g2_status_t st;
    uint32_t cb_target_mask = 0u;
    uint32_t sx_downconvert = 0u;
    uint32_t sx_epsilon = 0u;
    uint32_t cb_blend_regs[NVMTL_G2_MAX_COLOR_TARGETS] = { 0u, 0u, 0u, 0u };
    uint32_t sx_opt_regs[NVMTL_G2_MAX_COLOR_TARGETS];

    for (uint32_t i = 0u; i < NVMTL_G2_MAX_COLOR_TARGETS; i++) {
        g2_encode_blend_regs(NVMTL_G2_BLEND_OPAQUE, &cb_blend_regs[i], &sx_opt_regs[i]);
    }

    for (uint32_t i = 0u; i < NVMTL_G2_MAX_COLOR_TARGETS; i++) {
        if (i >= pass->color_target_count) {
            /* Explicitly disable unused MRT slot (CB_COLORi_INFO = 0) to prevent stale CB leakage. */
            if ((st = g2_emit_ctx_reg(ib, NVMTL_G2_CB_COLOR_INFO(i), 0u)) != NVMTL_G2_OK) return st;
            continue;
        }

        const nvmtl_g2_color_target_t *rt = &pass->color_targets[i];
        const uint32_t bpp = nvmtl_g2_color_format_bpp(rt->format);
        uint32_t cb_fmt = NVMTL_G2_V_028C70_COLOR_8_8_8_8;
        uint32_t num_type = NVMTL_G2_V_028C70_NUMBER_UNORM;
        uint32_t comp_swap = NVMTL_V_028C70_SWAP_STD;
        uint32_t blend_clamp = 1u;
        uint32_t round_mode = 0u;
        uint32_t force_alpha1 = 0u;
        uint32_t mrt_downconv = NVMTL_V_028754_SX_RT_EXPORT_8_8_8_8;
        uint32_t mrt_eps = NVMTL_V_028758_8BIT_FORMAT_0_5;

        switch (rt->format) {
        case NVMTL_G2_COLOR_FMT_RGBA8_UNORM:
            break;
        case NVMTL_G2_COLOR_FMT_BGRA8_UNORM:
            comp_swap = NVMTL_V_028C70_SWAP_ALT;
            break;
        case NVMTL_G2_COLOR_FMT_RGBA8_SRGB:
            num_type = NVMTL_G2_V_028C70_NUMBER_SRGB;
            mrt_eps = 0u; /* Mesa ac_formats.c: NUMBER_SRGB leaves epsilon 0 */
            break;
        case NVMTL_G2_COLOR_FMT_BGRA8_SRGB:
            num_type = NVMTL_G2_V_028C70_NUMBER_SRGB;
            comp_swap = NVMTL_V_028C70_SWAP_ALT;
            mrt_eps = 0u;
            break;
        case NVMTL_G2_COLOR_FMT_R8_UNORM:
            cb_fmt = NVMTL_G2_V_028C70_COLOR_8;
            force_alpha1 = 1u;
            break;
        case NVMTL_G2_COLOR_FMT_RG8_UNORM:
            cb_fmt = NVMTL_G2_V_028C70_COLOR_8_8;
            force_alpha1 = 1u;
            break;
        case NVMTL_G2_COLOR_FMT_RGBA16_FLOAT:
            cb_fmt = NVMTL_G2_V_028C70_COLOR_16_16_16_16;
            num_type = NVMTL_G2_V_028C70_NUMBER_FLOAT;
            blend_clamp = 0u;
            round_mode = 1u;
            mrt_downconv = 0u;
            mrt_eps = 0u;
            break;
        case NVMTL_G2_COLOR_FMT_RGBA32_FLOAT:
            cb_fmt = NVMTL_G2_V_028C70_COLOR_32_32_32_32;
            num_type = NVMTL_G2_V_028C70_NUMBER_FLOAT;
            blend_clamp = 0u;
            round_mode = 1u;
            mrt_downconv = 0u;
            mrt_eps = 0u;
            break;
        default:
            return NVMTL_G2_ERR_ARG;
        }

        const uint32_t cb_view = NVMTL_S_028C6C_SLICE_START(0u) |
                                 NVMTL_S_028C6C_SLICE_MAX_GFX10(0u) |
                                 NVMTL_S_028C6C_MIP_LEVEL_GFX10(0u);
        const uint32_t cb_info = NVMTL_S_028C70_FORMAT_GFX11(cb_fmt) |
                                 NVMTL_S_028C70_NUMBER_TYPE(num_type) |
                                 NVMTL_S_028C70_COMP_SWAP(comp_swap) |
                                 NVMTL_S_028C70_BLEND_CLAMP(blend_clamp) |
                                 NVMTL_S_028C70_SIMPLE_FLOAT(1u) |
                                 NVMTL_G2_S_028C70_ROUND_MODE(round_mode);
        /* Wave 14C fix #1: G2 color targets are strictly 1x (NUM_FRAGMENTS=0). */
        const uint32_t cb_attrib = NVMTL_S_028C74_NUM_FRAGMENTS_GFX11(0u) |
                                   NVMTL_S_028C74_FORCE_DST_ALPHA_1_GFX11(force_alpha1);
        const uint32_t cb_fdcc = 0u;

        const uint64_t base_256b = rt->gpu_va >> 8;
        const uint32_t cb_base = (uint32_t)(base_256b & 0xFFFFFFFFull);
        const uint32_t cb_base_ext = NVMTL_S_028E40_BASE_256B((uint32_t)(base_256b >> 32));
        const uint32_t pitch_px = rt->pitch_bytes / bpp;
        const uint32_t cb_attrib2 = NVMTL_S_028EC0_MIP0_HEIGHT(rt->height - 1u) |
                                    NVMTL_S_028EC0_MIP0_WIDTH(pitch_px - 1u) |
                                    NVMTL_S_028EC0_MAX_MIP(0u);
        const uint32_t cb_attrib3 = NVMTL_S_028EE0_MIP0_DEPTH(1u) |
                                    NVMTL_S_028EE0_COLOR_SW_MODE(NVMTL_ADDR_SW_LINEAR) |
                                    NVMTL_S_028EE0_RESOURCE_TYPE(NVMTL_ADDR_RSRC_TEX_2D);

        /* Matches radv_gfx11_emit_fb_color_state() non-packed path (radv_cmd_buffer.c:4955-4966). */
        const uint32_t cb_seq[4] = { cb_view, cb_info, cb_attrib, cb_fdcc };
        if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_G2_CB_COLOR_VIEW(i), cb_seq, 4u)) != NVMTL_G2_OK) return st;
        if ((st = g2_emit_ctx_reg(ib, NVMTL_G2_CB_COLOR_BASE(i), cb_base)) != NVMTL_G2_OK) return st;
        if ((st = g2_emit_ctx_reg(ib, NVMTL_G2_CB_COLOR_BASE_EXT(i), cb_base_ext)) != NVMTL_G2_OK) return st;
        if ((st = g2_emit_ctx_reg(ib, NVMTL_G2_CB_COLOR_DCC_BASE(i), 0u)) != NVMTL_G2_OK) return st;
        if ((st = g2_emit_ctx_reg(ib, NVMTL_G2_CB_COLOR_DCC_BASE_EXT(i), 0u)) != NVMTL_G2_OK) return st;
        if ((st = g2_emit_ctx_reg(ib, NVMTL_G2_CB_COLOR_ATTRIB2(i), cb_attrib2)) != NVMTL_G2_OK) return st;
        if ((st = g2_emit_ctx_reg(ib, NVMTL_G2_CB_COLOR_ATTRIB3(i), cb_attrib3)) != NVMTL_G2_OK) return st;

        const uint32_t mask4 = (rt->write_mask == 0u) ? 0xFu : ((uint32_t)rt->write_mask & 0xFu);
        cb_target_mask |= (mask4 << (i * 4u));
        sx_downconvert |= (mrt_downconv << (i * 4u));
        sx_epsilon |= (mrt_eps << (i * 4u));
        if (rt->has_blend_state) {
            if (nvmtl_g2_encode_blend_state(&rt->blend_state, &cb_blend_regs[i], &sx_opt_regs[i]) != NVMTL_G2_OK)
                return NVMTL_G2_ERR_ARG;
        } else {
            g2_encode_blend_regs(rt->blend, &cb_blend_regs[i], &sx_opt_regs[i]);
        }
    }

    if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028238_CB_TARGET_MASK, cb_target_mask)) != NVMTL_G2_OK) return st;
    const uint32_t cb_color_ctrl = NVMTL_S_028808_MODE(NVMTL_V_028808_CB_NORMAL) |
                                   NVMTL_S_028808_ROP3(NVMTL_V_028808_ROP3_COPY);
    if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028808_CB_COLOR_CONTROL, cb_color_ctrl)) != NVMTL_G2_OK) return st;
    if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_G2_CB_BLEND_CONTROL(0u), cb_blend_regs, NVMTL_G2_MAX_COLOR_TARGETS)) != NVMTL_G2_OK)
        return st;

    const uint32_t sx_seq[3] = { sx_downconvert, sx_epsilon, 0u };
    if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_R_028754_SX_PS_DOWNCONVERT, sx_seq, 3u)) != NVMTL_G2_OK)
        return st;
    if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_G2_SX_MRT_BLEND_OPT(0u), sx_opt_regs,
                                  NVMTL_G2_MAX_COLOR_TARGETS)) != NVMTL_G2_OK)
        return st;
    /* Wave 15 W15-NM2: dynamic blend constants CB_BLEND_RED..ALPHA (4 contiguous float32 regs). */
    if (pass->has_blend_color) {
        const uint32_t bcu[4] = {
            g2_f32_to_u32(pass->blend_color[0]), g2_f32_to_u32(pass->blend_color[1]),
            g2_f32_to_u32(pass->blend_color[2]), g2_f32_to_u32(pass->blend_color[3]),
        };
        if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_G2_R_028414_CB_BLEND_RED, bcu, 4u)) != NVMTL_G2_OK)
            return st;
    }
    return NVMTL_G2_OK;
}

static nvmtl_g2_status_t g2_emit_depth_stencil(nvmtl_gfx11_ib *ib, const nvmtl_g2_pass_desc_t *pass,
                                               const nvmtl_g2_eligibility_t *elig)
{
    nvmtl_g2_status_t st;
    const nvmtl_g2_depth_target_t *dt = &pass->depth_target;
    const nvmtl_g2_depth_stencil_state_t *ds = &pass->depth_stencil;

    const uint32_t sample_log2 = 0u; /* Wave 14C fix #1: G2 is 1x-only */
    if (!elig->needs_depth) {
        /* Explicit disabled DB state (matches GFX11 color-only invariant). */
        if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028000_DB_RENDER_CONTROL, 0u)) != NVMTL_G2_OK) return st;
        if ((st = g2_emit_ctx_reg(ib, NVMTL_R_02800C_DB_RENDER_OVERRIDE, 0u)) != NVMTL_G2_OK) return st;
        if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028040_DB_Z_INFO, 0u)) != NVMTL_G2_OK) return st;
        if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028044_DB_STENCIL_INFO, 0u)) != NVMTL_G2_OK) return st;
        if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028800_DB_DEPTH_CONTROL, 0u)) != NVMTL_G2_OK) return st;
        return g2_emit_ctx_reg(ib, NVMTL_R_02842C_DB_STENCIL_CONTROL, 0u);
    }

    uint32_t db_z_fmt = NVMTL_G2_V_028040_Z_INVALID;
    uint32_t db_s_fmt = NVMTL_G2_V_028044_STENCIL_INVALID;
    if (dt->format == NVMTL_G2_DEPTH_FMT_D32F) {
        db_z_fmt = NVMTL_G2_V_028040_Z_32_FLOAT;
    } else if (dt->format == NVMTL_G2_DEPTH_FMT_D24S8) {
        db_z_fmt = NVMTL_G2_V_028040_Z_24;
        db_s_fmt = NVMTL_G2_V_028044_STENCIL_8;
    } else if (dt->format == NVMTL_G2_DEPTH_FMT_D32F_S8) {
        db_z_fmt = NVMTL_G2_V_028040_Z_32_FLOAT;
        db_s_fmt = NVMTL_G2_V_028044_STENCIL_8;
    } else if (dt->format == NVMTL_G2_DEPTH_FMT_D16) {
        db_z_fmt = NVMTL_G2_V_028040_Z_16;
    }

    /* Matches ac_init_gfx9_ds_surface(GFX11, ...) in ac_descriptors.c:1013-1051 and
     * radv_gfx11_emit_fb_ds_state() non-packed path in radv_cmd_buffer.c:5205-5222. */
    const uint64_t z_base_256b = dt->z_gpu_va >> 8;
    const uint64_t s_base_256b = elig->needs_stencil ? (dt->stencil_gpu_va >> 8) : 0ull;

    /* Wave 13 W13-NM1: DB_RENDER_CONTROL MUST stay in normal-render mode (0x60: compress disable only).
     *
     * W12-NM2 set DEPTH_CLEAR_ENABLE / STENCIL_CLEAR_ENABLE from MTLLoadActionClear while also clearing the
     * plane through the host fill bridge. On GFX11 those bits switch the DB into its hardware clear-pass
     * mode (the single-draw blitter fast clear that radeonsi enables only around the clear draw and clears
     * immediately after, si_clear.c:1030/1073): the depth/stencil test and write path is overridden, so
     * every draw of the pass loses its Z test (depth_d32f_overlap -> 0/4096) or has its stencil test
     * bypassed (stencil_mrt -> the masked Equal draw paints the full target, 2048/4096). Mesa RADV never
     * sets these bits; radv_gfx11_emit_fb_ds_state emits only DEPTH/STENCIL_COMPRESS_DISABLE (0x60).
     * The plane clear is the host fill done before submission, so the clear bits must be 0. */
    const uint32_t db_render_control = NVMTL_G2_DB_RENDER_CONTROL_HTILE_OFF;
    const uint32_t db_depth_view = NVMTL_G2_S_028008_SLICE_START(0u) |
                                   NVMTL_G2_S_028008_SLICE_MAX(0u) |
                                   NVMTL_G2_S_028008_Z_READ_ONLY(dt->z_read_only ? 1u : 0u) |
                                   NVMTL_G2_S_028008_STENCIL_READ_ONLY(dt->stencil_read_only ? 1u : 0u) |
                                   NVMTL_G2_S_028008_MIPID_GFX9(0u);
    const uint32_t db_render_override = NVMTL_G2_S_02800C_FORCE_HIZ_ENABLE(NVMTL_G2_V_02800C_FORCE_DISABLE) |
                                        NVMTL_G2_S_02800C_FORCE_HIS_ENABLE0(NVMTL_G2_V_02800C_FORCE_DISABLE) |
                                        NVMTL_G2_S_02800C_FORCE_HIS_ENABLE1(NVMTL_G2_V_02800C_FORCE_DISABLE);
    const uint32_t db_depth_size = NVMTL_G2_S_02801C_X_MAX(dt->width - 1u) |
                                   NVMTL_G2_S_02801C_Y_MAX(dt->height - 1u);
    const uint32_t db_z_info = NVMTL_G2_S_028040_FORMAT(db_z_fmt) |
                               NVMTL_G2_S_028040_NUM_SAMPLES(sample_log2) |
                               NVMTL_G2_S_028040_SW_MODE(dt->z_sw_mode) |
                               NVMTL_G2_S_028040_MAXMIP(0u) |
                               NVMTL_G2_S_028040_ITERATE_256(1u); /* GFX11 requires ITERATE_256=1 */
    /* TILE_STENCIL_DISABLE mirrors Mesa ac_init_gfx9_ds_surface(GFX11, ...) exactly:
     * `if (state->htile_enabled) { ... ds->db_stencil_info |= S_028044_TILE_STENCIL_DISABLE(state->htile_stencil_disabled); }`.
     * G2 always runs the DB with HTILE off (DB_HTILE_SURFACE=0, DB_HTILE_DATA_BASE=0,
     * DB_Z_INFO.TILE_SURFACE_ENABLE=0), so Mesa leaves the bit 0 for both depth-only and stencil surfaces.
     * (The W12-NM2 change that forced it to 1 on depth-only was not Mesa parity and did not fix the live
     * failure; the live failure was the DB_RENDER_CONTROL clear-enable bits above.) */
    const uint32_t db_s_info = NVMTL_G2_S_028044_FORMAT(db_s_fmt) |
                               NVMTL_G2_S_028044_SW_MODE(elig->needs_stencil ? dt->s_sw_mode : 0u) |
                               NVMTL_G2_S_028044_ITERATE_256(1u) |
                               NVMTL_G2_S_028044_TILE_STENCIL_DISABLE(0u);

    if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028000_DB_RENDER_CONTROL, db_render_control)) != NVMTL_G2_OK) return st;
    if ((st = g2_emit_ctx_reg(ib, NVMTL_G2_R_028008_DB_DEPTH_VIEW, db_depth_view)) != NVMTL_G2_OK) return st;
    if ((st = g2_emit_ctx_reg(ib, NVMTL_R_02800C_DB_RENDER_OVERRIDE, db_render_override)) != NVMTL_G2_OK) return st;
    if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028010_DB_RENDER_OVERRIDE2, 0u)) != NVMTL_G2_OK) return st;
    if ((st = g2_emit_ctx_reg(ib, NVMTL_G2_R_028ABC_DB_HTILE_SURFACE, 0u)) != NVMTL_G2_OK) return st;
    if ((st = g2_emit_ctx_reg(ib, NVMTL_G2_R_028014_DB_HTILE_DATA_BASE, 0u)) != NVMTL_G2_OK) return st;
    if ((st = g2_emit_ctx_reg(ib, NVMTL_G2_R_02801C_DB_DEPTH_SIZE_XY, db_depth_size)) != NVMTL_G2_OK) return st;
    if ((st = g2_emit_ctx_reg(ib, NVMTL_G2_R_028028_DB_STENCIL_CLEAR, (uint32_t)dt->clear_stencil)) != NVMTL_G2_OK) return st;
    if ((st = g2_emit_ctx_reg(ib, NVMTL_G2_R_02802C_DB_DEPTH_CLEAR, g2_f32_to_u32(dt->clear_depth))) != NVMTL_G2_OK) return st;
    if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028040_DB_Z_INFO, db_z_info)) != NVMTL_G2_OK) return st;

    /* R_028044..R_028054: DB_STENCIL_INFO, DB_Z_READ_BASE, DB_STENCIL_READ_BASE, DB_Z_WRITE_BASE, DB_STENCIL_WRITE_BASE */
    const uint32_t db_lo_seq[5] = {
        db_s_info,
        (uint32_t)(z_base_256b & 0xFFFFFFFFull),
        (uint32_t)(s_base_256b & 0xFFFFFFFFull),
        (uint32_t)(z_base_256b & 0xFFFFFFFFull),
        (uint32_t)(s_base_256b & 0xFFFFFFFFull),
    };
    if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_R_028044_DB_STENCIL_INFO, db_lo_seq, 5u)) != NVMTL_G2_OK) return st;

    /* R_028068..R_028078: HI base addresses for Z read/write, S read/write, HTILE */
    const uint32_t z_hi = NVMTL_G2_S_028068_BASE_HI((uint32_t)(z_base_256b >> 32));
    const uint32_t s_hi = NVMTL_G2_S_028068_BASE_HI((uint32_t)(s_base_256b >> 32));
    const uint32_t db_hi_seq[5] = { z_hi, s_hi, z_hi, s_hi, 0u };
    if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_G2_R_028068_DB_Z_READ_BASE_HI, db_hi_seq, 5u)) != NVMTL_G2_OK) return st;

    /* DB_DEPTH_CONTROL (R_028800) */
    const nvmtl_g2_stencil_face_t *sf = &ds->front_stencil;
    const nvmtl_g2_stencil_face_t *sb = ds->backface_stencil_enable ? &ds->back_stencil : &ds->front_stencil;
    const uint32_t db_depth_ctrl =
        NVMTL_G2_S_028800_STENCIL_ENABLE(ds->stencil_test_enable ? 1u : 0u) |
        NVMTL_G2_S_028800_Z_ENABLE(ds->depth_test_enable ? 1u : 0u) |
        NVMTL_G2_S_028800_Z_WRITE_ENABLE((ds->depth_test_enable && ds->depth_write_enable) ? 1u : 0u) |
        NVMTL_G2_S_028800_ZFUNC((uint32_t)ds->depth_compare_op) |
        NVMTL_G2_S_028800_BACKFACE_ENABLE(ds->backface_stencil_enable ? 1u : 0u) |
        NVMTL_G2_S_028800_STENCILFUNC(ds->stencil_test_enable ? (uint32_t)sf->compare_op : 0u) |
        NVMTL_G2_S_028800_STENCILFUNC_BF(ds->stencil_test_enable ? (uint32_t)sb->compare_op : 0u);
    if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028800_DB_DEPTH_CONTROL, db_depth_ctrl)) != NVMTL_G2_OK) return st;

    /* DB_STENCIL_CONTROL + DB_STENCILREFMASK + DB_STENCILREFMASK_BF */
    const uint32_t db_s_ctrl = ds->stencil_test_enable
        ? (NVMTL_G2_S_02842C_STENCILFAIL((uint32_t)sf->fail_op) |
           NVMTL_G2_S_02842C_STENCILZPASS((uint32_t)sf->pass_op) |
           NVMTL_G2_S_02842C_STENCILZFAIL((uint32_t)sf->depth_fail_op) |
           NVMTL_G2_S_02842C_STENCILFAIL_BF((uint32_t)sb->fail_op) |
           NVMTL_G2_S_02842C_STENCILZPASS_BF((uint32_t)sb->pass_op) |
           NVMTL_G2_S_02842C_STENCILZFAIL_BF((uint32_t)sb->depth_fail_op))
        : 0u;
    const uint32_t ref_f = NVMTL_G2_S_028430_STENCILTESTVAL(sf->reference) |
                           NVMTL_G2_S_028430_STENCILMASK(sf->read_mask) |
                           NVMTL_G2_S_028430_STENCILWRITEMASK(sf->write_mask) |
                           NVMTL_G2_S_028430_STENCILOPVAL(1u);
    const uint32_t ref_b = NVMTL_G2_S_028430_STENCILTESTVAL(sb->reference) |
                           NVMTL_G2_S_028430_STENCILMASK(sb->read_mask) |
                           NVMTL_G2_S_028430_STENCILWRITEMASK(sb->write_mask) |
                           NVMTL_G2_S_028430_STENCILOPVAL(1u);
    const uint32_t stencil_seq[3] = { db_s_ctrl, ref_f, ref_b };
    return g2_emit_ctx_reg_seq(ib, NVMTL_R_02842C_DB_STENCIL_CONTROL, stencil_seq, 3u);
}

static uint32_t g2_calc_db_shader_control(const nvmtl_g2_ps_desc_t *ps)
{
    uint32_t db_sh_ctrl = ps->db_shader_control;
    if (db_sh_ctrl == 0u) {
        db_sh_ctrl = NVMTL_G2_S_02880C_Z_ORDER(ps->exports_depth ? NVMTL_G2_V_02880C_LATE_Z
                                                                 : NVMTL_G2_V_02880C_EARLY_Z_THEN_LATE_Z);
    }
    if (ps->has_discard)
        db_sh_ctrl |= NVMTL_G2_S_02880C_KILL_ENABLE(1u);
    if (ps->exports_depth)
        db_sh_ctrl |= NVMTL_G2_S_02880C_Z_EXPORT_ENABLE(1u);
    return db_sh_ctrl;
}

static nvmtl_g2_status_t g2_emit_draw(nvmtl_gfx11_ib *ib, const nvmtl_g2_pass_desc_t *pass,
                                      const nvmtl_g2_draw_t *d, const nvmtl_g2_draw_t *prev,
                                      uint64_t ps_desc_table_va, int ps_desc_table_dirty)
{
    nvmtl_g2_status_t st;
    const int first = (prev == NULL);
    const int legacy_full = (!first && !d->has_draw_state && !prev->has_draw_state);
    const int emit_all = first || legacy_full;

    /* 1. NGG-VS (HW GS/ES stage — never legacy VS 0xB120 on GFX11) */
    const int vs_prog_changed = emit_all ||
        prev->vs.isa_va != d->vs.isa_va ||
        prev->vs.rsrc1 != d->vs.rsrc1 || prev->vs.rsrc2 != d->vs.rsrc2 ||
        prev->vs.rsrc3 != d->vs.rsrc3 || prev->vs.rsrc4 != d->vs.rsrc4;
    if (vs_prog_changed) {
        const uint32_t pgm_es[2] = {
            (uint32_t)(d->vs.isa_va >> 8),
            (uint32_t)((d->vs.isa_va >> 40) & 0xFFu),
        };
        if ((st = g2_emit_sh_reg_seq(ib, NVMTL_R_00B320_SPI_SHADER_PGM_LO_ES, pgm_es, 2u)) != NVMTL_G2_OK) return st;
        const uint32_t gs_rsrc12[2] = { d->vs.rsrc1, d->vs.rsrc2 };
        if ((st = g2_emit_sh_reg_seq(ib, NVMTL_R_00B228_SPI_SHADER_PGM_RSRC1_GS, gs_rsrc12, 2u)) != NVMTL_G2_OK) return st;
        if ((st = g2_emit_sh_reg(ib, NVMTL_R_00B21C_SPI_SHADER_PGM_RSRC3_GS, d->vs.rsrc3)) != NVMTL_G2_OK) return st;
        if ((st = g2_emit_sh_reg(ib, NVMTL_R_00B204_SPI_SHADER_PGM_RSRC4_GS, d->vs.rsrc4)) != NVMTL_G2_OK) return st;
        if ((st = g2_emit_sh_reg(ib, NVMTL_R_00B200_SPI_SHADER_PGM_CHKSUM_GS, 0u)) != NVMTL_G2_OK) return st;
    }

    /* VS user SGPR layout (GFX11 G2 ABI, Wave 10 W10-NM1 multi-buffer extension):
     *   [0..2*N-1]: N buffer BDAs (legacy N=1 -> [0..1])
     *   [2*N..2*N+3]: Attribute-ring V# (if vs_param_exports > 0)
     *   [next..+1]: Vertex-input table BDA (if vin_table_va != 0)
     *   [next..]: Inline VBO V#s or VBO table BDA (if vbo_count > 0)
     *   [last 2]: base_vertex, first_instance (when room remains in <=16 user SGPRs) */
    uint32_t vs_ud[NVMTL_GFX11_MAX_USER_SGPRS];
    memset(vs_ud, 0, sizeof vs_ud);
    uint32_t vs_ud_n = 0u;
    const uint32_t vs_nb = g2_stage_buffer_count(d->vs.n_buffers, d->vs.ubo_va);
    for (uint32_t b = 0u; b < vs_nb && vs_ud_n + 2u <= NVMTL_GFX11_MAX_USER_SGPRS; b++) {
        const uint64_t va = g2_stage_buffer_va(d->vs.n_buffers, d->vs.buffer_vas, d->vs.ubo_va, b);
        if (va == 0ull) return NVMTL_G2_ERR_ARG;
        vs_ud[vs_ud_n++] = (uint32_t)(va & 0xFFFFFFFFull);
        vs_ud[vs_ud_n++] = (uint32_t)(va >> 32);
    }
    if (d->vs.vs_param_exports > 0u) {
        uint32_t attr_v[4];
        if ((st = nvmtl_g2_build_attr_ring_vdesc(pass->attr_ring_va, pass->attr_ring_bytes,
                                                 d->vs.vs_param_exports, attr_v)) != NVMTL_G2_OK)
            return st;
        const uint32_t off = 2u * vs_nb;
        if (off + 4u > NVMTL_GFX11_MAX_USER_SGPRS) return NVMTL_G2_ERR_ARG;
        memcpy(&vs_ud[off], attr_v, sizeof attr_v);
        vs_ud_n = off + 4u;
    }
    if (d->vs.vin_table_va != 0ull) {
        if (vs_ud_n + 2u > NVMTL_GFX11_MAX_USER_SGPRS) return NVMTL_G2_ERR_ARG;
        vs_ud[vs_ud_n++] = (uint32_t)(d->vs.vin_table_va & 0xFFFFFFFFull);
        vs_ud[vs_ud_n++] = (uint32_t)(d->vs.vin_table_va >> 32);
    }
    if (d->vbo_count > 0u) {
        if (d->vbo_table_va != 0ull) {
            if (vs_ud_n + 2u <= NVMTL_GFX11_MAX_USER_SGPRS) {
                vs_ud[vs_ud_n++] = (uint32_t)(d->vbo_table_va & 0xFFFFFFFFull);
                vs_ud[vs_ud_n++] = (uint32_t)(d->vbo_table_va >> 32);
            }
        } else {
            /* Emit inline 4-dword V# descriptors directly into VS user SGPRs. */
            const uint32_t inline_max = (NVMTL_GFX11_MAX_USER_SGPRS - vs_ud_n) / 4u;
            const uint32_t n_inline = (d->vbo_count < inline_max) ? d->vbo_count : inline_max;
            for (uint32_t v = 0u; v < n_inline; v++) {
                uint32_t vdesc[4];
                if ((st = nvmtl_g2_build_vbo_vdesc(&d->vbos[v], vdesc)) != NVMTL_G2_OK) return st;
                memcpy(&vs_ud[vs_ud_n], vdesc, sizeof vdesc);
                vs_ud_n += 4u;
            }
        }
    }
    if (vs_ud_n + 2u <= NVMTL_GFX11_MAX_USER_SGPRS) {
        vs_ud[vs_ud_n++] = (uint32_t)d->base_vertex;
        vs_ud[vs_ud_n++] = d->first_instance;
    }
    if (d->vs.user_sgpr_count > vs_ud_n)
        vs_ud_n = d->vs.user_sgpr_count;
    if (vs_ud_n > 0u) {
        if ((st = g2_emit_sh_reg_seq(ib, NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0, vs_ud, vs_ud_n)) != NVMTL_G2_OK)
            return st;
    }

    /* NGG pipeline state registers (constant per pass; emitted on emit_all draw). */
    if (emit_all) {
        /* Wave 17B (Item 269): point-sprite interpolation + PA point-size window. Programs the same
         * default ctx state as G0/G1 so [[point_coord]] (SPI_PS_INPUT_CNTL PT_SPRITE_TEX slot) gets the
         * top-left sprite coordinate and [[point_size]] (VS PSIZE export) drives the sprite extent. */
        if ((st = g2_emit_ctx_reg(ib, NVMTL_R_0286D4_SPI_INTERP_CONTROL_0,
                                  NVMTL_G2_SPI_INTERP_CONTROL_0_POINT_SPRITE)) != NVMTL_G2_OK) return st;
        if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028A00_PA_SU_POINT_SIZE,
                                  NVMTL_G2_PA_SU_POINT_SIZE_DEFAULT)) != NVMTL_G2_OK) return st;
        if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028A04_PA_SU_POINT_MINMAX,
                                  NVMTL_G2_PA_SU_POINT_MINMAX_DEFAULT)) != NVMTL_G2_OK) return st;
        if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028B90_VGT_GS_INSTANCE_CNT, NVMTL_S_028B90_CNT(1u))) != NVMTL_G2_OK) return st;
        if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028A84_VGT_PRIMITIVEID_EN, 0u)) != NVMTL_G2_OK) return st;

        /* Wave 18A (Item 270): SPI_SHADER_POS_FORMAT carries the compiled VS POS0/POS1 export format
         * (POS1=4COMP when the VS exports [[point_size]] into the POS1 slot read by USE_VTX_POINT_SIZE). */
        const uint32_t idx_pos[2] = {
            NVMTL_S_028708_IDX0_EXPORT_FORMAT(NVMTL_V_028708_SPI_SHADER_1COMP),
            d->vs.spi_shader_pos_format
                ? d->vs.spi_shader_pos_format : NVMTL_G2_SPI_SHADER_POS_FORMAT_DEFAULT,
        };
        if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_R_028708_SPI_SHADER_IDX_FORMAT, idx_pos, 2u)) != NVMTL_G2_OK) return st;

        if ((st = g2_emit_ctx_reg(ib, NVMTL_R_0287FC_GE_MAX_OUTPUT_PER_SUBGROUP,
                                  NVMTL_S_0287FC_MAX_VERTS_PER_SUBGROUP(128u))) != NVMTL_G2_OK) return st;
        if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028B4C_GE_NGG_SUBGRP_CNTL,
                                  NVMTL_S_028B4C_PRIM_AMP_FACTOR(1u) | NVMTL_S_028B4C_THDS_PER_SUBGRP(0u))) != NVMTL_G2_OK)
            return st;

        const uint32_t vgt_stages = NVMTL_S_028B54_ES_EN(NVMTL_V_028B54_ES_STAGE_REAL) |
                                    NVMTL_S_028B54_PRIMGEN_EN(1u) |
                                    NVMTL_S_028B54_MAX_PRIMGRP_IN_WAVE(2u) |
                                    NVMTL_S_028B54_GS_W32_EN(1u) |
                                    NVMTL_S_028B54_PRIMGEN_PASSTHRU_EN(1u) |
                                    NVMTL_S_028B54_PRIMGEN_PASSTHRU_NO_MSG(1u);
        if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028B54_VGT_SHADER_STAGES_EN, vgt_stages)) != NVMTL_G2_OK) return st;

        const uint32_t ge_cntl = NVMTL_S_03096C_PRIMS_PER_SUBGRP(128u) |
                                 NVMTL_S_03096C_VERTS_PER_SUBGRP(128u) |
                                 NVMTL_S_03096C_PRIM_GRP_SIZE_GFX11(252u);
        if ((st = g2_emit_ucfg_reg(ib, NVMTL_R_03096C_GE_CNTL, ge_cntl)) != NVMTL_G2_OK) return st;
    }
    /* Wave 17B (Item 269): PA_CL_VS_OUT_CNTL now carries the compiled VS setting (USE_VTX_POINT_SIZE /
     * VS_OUT_MISC_VEC_ENA / VS_OUT_MISC_SIDE_BUS_ENA when the VS exports [[point_size]]). Emitted whenever
     * the pipeline changes, not only on the first draw, so multi-pipeline G2 passes match per-draw metadata. */
    if (emit_all || (prev && prev->vs.pa_cl_vs_out_cntl != d->vs.pa_cl_vs_out_cntl)) {
        if ((st = g2_emit_ctx_reg(ib, NVMTL_R_02881C_PA_CL_VS_OUT_CNTL, d->vs.pa_cl_vs_out_cntl)) != NVMTL_G2_OK) return st;
    }
    /* Wave 18A (Item 270): emit the compiled SPI_SHADER_POS_FORMAT when a multi-pipeline pass switches
     * between a point-size VS (POS1=4COMP) and a legacy POS0-only VS (the first draw emits it above). */
    {
        const uint32_t cur_pos_fmt = d->vs.spi_shader_pos_format
            ? d->vs.spi_shader_pos_format : NVMTL_G2_SPI_SHADER_POS_FORMAT_DEFAULT;
        const uint32_t prev_pos_fmt = prev
            ? (prev->vs.spi_shader_pos_format
                   ? prev->vs.spi_shader_pos_format : NVMTL_G2_SPI_SHADER_POS_FORMAT_DEFAULT)
            : 0u;
        if (!emit_all && prev && prev_pos_fmt != cur_pos_fmt) {
            if ((st = g2_emit_ctx_reg(ib, NVMTL_R_02870C_SPI_SHADER_POS_FORMAT, cur_pos_fmt)) != NVMTL_G2_OK) return st;
        }
    }
    if (emit_all || prev->vs.vs_param_exports != d->vs.vs_param_exports) {
        const uint32_t vs_out_cfg = (d->vs.vs_param_exports > 0u)
            ? NVMTL_S_0286C4_VS_EXPORT_COUNT(d->vs.vs_param_exports - 1u)
            : (NVMTL_S_0286C4_VS_EXPORT_COUNT(0u) | NVMTL_S_0286C4_NO_PC_EXPORT(1u));
        if ((st = g2_emit_ctx_reg(ib, NVMTL_R_0286C4_SPI_VS_OUT_CONFIG, vs_out_cfg)) != NVMTL_G2_OK) return st;
    }
    if (emit_all || prev->vs.rsrc4 != d->vs.rsrc4) {
        /* Dynamic GE_PC_ALLOC matching Mesa RADV / live-proven G1 PR #117:
         * LATE_ALLOC_GS lives in VS RSRC4 bits [22:16]; when late_alloc == 0, OVERSUB_EN MUST be 0
         * (NUM_PC_LINES=0); when late_alloc > 0, allocate 256 PC lines (OVERSUB_EN=1, NUM_PC_LINES=255). */
        const uint32_t late_alloc = (d->vs.rsrc4 >> 16) & 0x7Fu;
        const uint32_t oversub_pc_lines = late_alloc ? 256u : 0u;
        const uint32_t ge_pc_alloc = NVMTL_S_030980_OVERSUB_EN(oversub_pc_lines > 0u ? 1u : 0u) |
                                     NVMTL_S_030980_NUM_PC_LINES(oversub_pc_lines > 0u ? oversub_pc_lines - 1u : 0u);
        if ((st = g2_emit_ucfg_reg(ib, NVMTL_R_030980_GE_PC_ALLOC, ge_pc_alloc)) != NVMTL_G2_OK)
            return st;
    }

    /* 2. Pixel Shader stage */
    const int ps_prog_changed = emit_all ||
        prev->ps.isa_va != d->ps.isa_va ||
        prev->ps.rsrc1 != d->ps.rsrc1 || prev->ps.rsrc2 != d->ps.rsrc2 ||
        prev->ps.rsrc3 != d->ps.rsrc3 || prev->ps.rsrc4 != d->ps.rsrc4;
    if (ps_prog_changed) {
        const uint32_t ps_pgm[4] = {
            (uint32_t)(d->ps.isa_va >> 8),
            (uint32_t)((d->ps.isa_va >> 40) & 0xFFu),
            d->ps.rsrc1,
            d->ps.rsrc2,
        };
        if ((st = g2_emit_sh_reg_seq(ib, NVMTL_R_00B020_SPI_SHADER_PGM_LO_PS, ps_pgm, 4u)) != NVMTL_G2_OK) return st;
        if ((st = g2_emit_sh_reg(ib, NVMTL_R_00B01C_SPI_SHADER_PGM_RSRC3_PS, d->ps.rsrc3)) != NVMTL_G2_OK) return st;
        if ((st = g2_emit_sh_reg(ib, NVMTL_R_00B004_SPI_SHADER_PGM_RSRC4_PS, d->ps.rsrc4)) != NVMTL_G2_OK) return st;
        if ((st = g2_emit_sh_reg(ib, NVMTL_R_00B018_SPI_SHADER_PGM_CHKSUM_PS, 0u)) != NVMTL_G2_OK) return st;
    }

    const uint32_t ps_nb = g2_stage_buffer_count(d->ps.n_buffers, d->ps.ubo_va);
    const int ps_tex = d->ps_uses_textures ? 1 : 0;
    if (ps_nb > 0u || d->ps.user_sgpr_count > 0u || ps_tex) {
        uint32_t ps_ud[NVMTL_GFX11_MAX_USER_SGPRS];
        memset(ps_ud, 0, sizeof ps_ud);
        uint32_t ps_ud_n = d->ps.user_sgpr_count;
        for (uint32_t b = 0u; b < ps_nb && (b * 2u + 1u) < NVMTL_GFX11_MAX_USER_SGPRS; b++) {
            const uint64_t va = g2_stage_buffer_va(d->ps.n_buffers, d->ps.buffer_vas, d->ps.ubo_va, b);
            if (va == 0ull) return NVMTL_G2_ERR_ARG;
            ps_ud[b * 2u] = (uint32_t)(va & 0xFFFFFFFFull);
            ps_ud[b * 2u + 1u] = (uint32_t)(va >> 32);
            if (ps_ud_n < b * 2u + 2u) ps_ud_n = b * 2u + 2u;
        }
        /* Wave 7C / P10-3b: Set-0 T#/S# descriptor table BDA after the PS buffer BDAs.
         * Wave 18B W18B-NM1 (Item 272): use the effective per-draw table VA (pass-level
         * set0_table_va unless this draw overrides it). A dirty/changed draw also emits a
         * dedicated SET_SH_REG pair below. */
        if (ps_tex) {
            const uint32_t off = ps_nb * 2u;
            if (off + 2u > NVMTL_GFX11_MAX_USER_SGPRS) return NVMTL_G2_ERR_ARG;
            ps_ud[off] = (uint32_t)(ps_desc_table_va & 0xFFFFFFFFull);
            ps_ud[off + 1u] = (uint32_t)(ps_desc_table_va >> 32);
            if (ps_ud_n < off + 2u) ps_ud_n = off + 2u;
        }
        if (ps_ud_n > NVMTL_GFX11_MAX_USER_SGPRS) return NVMTL_G2_ERR_ARG;
        if (ps_ud_n > 0u) {
            if ((st = g2_emit_sh_reg_seq(ib, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0, ps_ud, ps_ud_n)) != NVMTL_G2_OK)
                return st;
        }
    }
    /* Wave 18B W18B-NM1 (Item 272): dedicated PS Set-0 descriptor-table SGPR pair update when a
     * draw overrides the table VA or requests a dirty re-emit. Emitted at SPI_SHADER_USER_DATA_PS_0
     * + off (off = 2*ps_nb, matching the Set-0 table slot after the PS buffer BDAs). */
    if (ps_desc_table_dirty) {
        const uint32_t off = ps_nb * 2u;
        if (off + 2u > NVMTL_GFX11_MAX_USER_SGPRS) return NVMTL_G2_ERR_ARG;
        const uint32_t tbl_pair[2] = {
            (uint32_t)(ps_desc_table_va & 0xFFFFFFFFull),
            (uint32_t)(ps_desc_table_va >> 32),
        };
        if ((st = g2_emit_sh_reg_seq(ib, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + off * 4u,
                                     tbl_pair, 2u)) != NVMTL_G2_OK)
            return st;
    }

    if (emit_all || prev->ps.spi_ps_input_ena != d->ps.spi_ps_input_ena ||
        prev->ps.spi_ps_input_addr != d->ps.spi_ps_input_addr) {
        const uint32_t ps_in_pair[2] = { d->ps.spi_ps_input_ena, d->ps.spi_ps_input_addr };
        if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_R_0286CC_SPI_PS_INPUT_ENA, ps_in_pair, 2u)) != NVMTL_G2_OK) return st;
    }
    if (emit_all || prev->ps.num_interp != d->ps.num_interp) {
        if ((st = g2_emit_ctx_reg(ib, NVMTL_R_0286D8_SPI_PS_IN_CONTROL,
                                  NVMTL_S_0286D8_NUM_INTERP(d->ps.num_interp) | NVMTL_S_0286D8_PS_W32_EN(1u))) != NVMTL_G2_OK)
            return st;
    }
    if (emit_all || prev->ps.spi_baryc_cntl != d->ps.spi_baryc_cntl) {
        if ((st = g2_emit_ctx_reg(ib, NVMTL_R_0286E0_SPI_BARYC_CNTL, d->ps.spi_baryc_cntl)) != NVMTL_G2_OK)
            return st;
    }
    int ps_cntl_changed = emit_all || prev->ps.n_ps_input_cntl != d->ps.n_ps_input_cntl;
    if (!ps_cntl_changed && d->ps.n_ps_input_cntl > 0u) {
        const uint32_t n = d->ps.n_ps_input_cntl < NVMTL_G2_MAX_PS_INPUT_CNTL
                               ? d->ps.n_ps_input_cntl : NVMTL_G2_MAX_PS_INPUT_CNTL;
        if (memcmp(prev->ps.ps_input_cntl, d->ps.ps_input_cntl, (size_t)n * sizeof(uint32_t)) != 0)
            ps_cntl_changed = 1;
    }
    if (ps_cntl_changed && d->ps.n_ps_input_cntl > 0u) {
        if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_G2_R_028644_SPI_PS_INPUT_CNTL_0,
                                      d->ps.ps_input_cntl, d->ps.n_ps_input_cntl)) != NVMTL_G2_OK)
            return st;
    }

    if (emit_all || prev->ps.exports_depth != d->ps.exports_depth ||
        prev->ps.spi_shader_col_format != d->ps.spi_shader_col_format) {
        const uint32_t z_fmt = d->ps.exports_depth ? 1u /* SPI_SHADER_32_R */ : 0u;
        const uint32_t z_col[2] = { z_fmt, d->ps.spi_shader_col_format };
        if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_R_028710_SPI_SHADER_Z_FORMAT, z_col, 2u)) != NVMTL_G2_OK) return st;
    }
    if (emit_all || prev->ps.cb_shader_mask != d->ps.cb_shader_mask) {
        if ((st = g2_emit_ctx_reg(ib, NVMTL_R_02823C_CB_SHADER_MASK, d->ps.cb_shader_mask)) != NVMTL_G2_OK) return st;
    }

    const uint32_t db_sh_ctrl = g2_calc_db_shader_control(&d->ps);
    if (emit_all || g2_calc_db_shader_control(&prev->ps) != db_sh_ctrl) {
        if ((st = g2_emit_ctx_reg(ib, NVMTL_R_02880C_DB_SHADER_CONTROL, db_sh_ctrl)) != NVMTL_G2_OK) return st;
    }

    /* 3. Primitive topology, base vertex, instance base, instance count, and draw packet */
    if (emit_all || prev->prim_type != d->prim_type) {
        if ((st = g2_emit_ucfg_reg_idx(ib, NVMTL_R_030908_VGT_PRIMITIVE_TYPE, 1u, (uint32_t)d->prim_type)) != NVMTL_G2_OK)
            return st;
    }
    if (emit_all || prev->prim_type != d->prim_type) {
        const uint32_t outprim = g2_outprim_for_prim(d->prim_type);
        if ((st = g2_emit_ucfg_reg(ib, NVMTL_R_030998_VGT_GS_OUT_PRIM_TYPE,
                                   NVMTL_S_030998_OUTPRIM_TYPE(outprim))) != NVMTL_G2_OK)
            return st;
    }
    if ((st = g2_emit_ucfg_reg(ib, NVMTL_R_030928_GE_INDX_OFFSET, (uint32_t)d->base_vertex)) != NVMTL_G2_OK)
        return st;
    if ((st = g2_emit_ucfg_reg(ib, NVMTL_R_030968_VGT_INSTANCE_BASE_ID, d->first_instance)) != NVMTL_G2_OK)
        return st;

    if (d->index_type == NVMTL_G2_INDEX_NONE) {
        /* Non-indexed draw: PKT3_NUM_INSTANCES + PKT3_DRAW_INDEX_AUTO */
        if ((st = g2_ib_reserve(ib, 5u)) != NVMTL_G2_OK) return st;
        g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_NUM_INSTANCES, 1u));
        g2_ib_push(ib, d->instance_count);
        g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO, 2u));
        g2_ib_push(ib, d->vertex_or_index_count);
        g2_ib_push(ib, NVMTL_G2_V_0287F0_DI_SRC_SEL_AUTO_INDEX);
    } else {
        /* Indexed draw: GFX11 R_03090C_VGT_INDEX_TYPE (SET_UCONFIG_REG_INDEX idx=2) +
         * PKT3_NUM_INSTANCES + PKT3_DRAW_INDEX_2 (radv_cmd_buffer.c:7848, 11695-11705). */
        if (emit_all || prev->index_type != d->index_type) {
            const uint32_t hw_idx_type = (d->index_type == NVMTL_G2_INDEX_UINT32)
                                             ? NVMTL_G2_V_03090C_VGT_INDEX_32
                                             : NVMTL_G2_V_03090C_VGT_INDEX_16;
            if ((st = g2_emit_ucfg_reg_idx(ib, NVMTL_G2_R_03090C_VGT_INDEX_TYPE,
                                           NVMTL_G2_V_7A1_INDEX_TYPE, hw_idx_type)) != NVMTL_G2_OK)
                return st;
        }

        if ((st = g2_ib_reserve(ib, 8u)) != NVMTL_G2_OK) return st;
        g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_NUM_INSTANCES, 1u));
        g2_ib_push(ib, d->instance_count);

        g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_G2_PKT3_DRAW_INDEX_2, 5u));
        g2_ib_push(ib, d->ibo_max_indices);
        g2_ib_push(ib, (uint32_t)(d->ibo_va & 0xFFFFFFFFull));
        g2_ib_push(ib, (uint32_t)(d->ibo_va >> 32));
        g2_ib_push(ib, d->vertex_or_index_count);
        g2_ib_push(ib, NVMTL_G2_V_0287F0_DI_SRC_SEL_DMA);
    }

    return NVMTL_G2_OK;
}

static nvmtl_g2_status_t g2_emit_pass_flush_eop(nvmtl_gfx11_ib *ib, const nvmtl_g2_pass_desc_t *pass,
                                                const nvmtl_g2_eligibility_t *elig)
{
    /* Post-pass teardown matching Mesa ac_barrier.c:130-175 and live-proven G1 PR #117/#119:
     *   1. EVENT_WRITE(VGT_FLUSH)
     *   2. If DB active on GFX11: use CACHE_FLUSH_AND_INV_TS (event 20) which flushes both CB + DB +
     *      DB_META (ac_barrier.c:131-133: GFX11 cannot use DB_META event alone and must use full flush).
     *      If color-only: EVENT_WRITE(FLUSH_AND_INV_CB_META) + FLUSH_AND_INV_CB_DATA_TS (event 45).
     *   3. Packet A: PWS flush RELEASE_MEM with GLM/GL2 WB+INV + GLV/GL1 INV + SEQ=FORWARD +
     *      PWS_ENABLE=1, DATA_SEL=NONE, w2=0, zero address/data (7 payload dwords).
     *   4. PWS ACQUIRE_MEM waiting in CP_ME.
     *   5. Packet B (only when fence_va != 0): separate non-PWS 64-bit EOP fence RELEASE_MEM
     *      (PWS_ENABLE=0, DATA_SEL=64BIT, BOTTOM_OF_PIPE_TS, 8B-aligned VA + 64-bit seq).
     * Never combine PWS_ENABLE=1 with DATA_SEL != 0 in the same RELEASE_MEM (Mesa ac_cmdbuf_cp.c). */
    const size_t need = (elig->needs_depth ? 18u : 20u) + (pass->fence_va != 0ull ? 8u : 0u);
    nvmtl_g2_status_t st = g2_ib_reserve(ib, need);
    if (st != NVMTL_G2_OK) return st;

    /* 1. VGT_FLUSH */
    g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_EVENT_WRITE, 1u));
    g2_ib_push(ib, NVMTL_GFX11_EVENT_TYPE(NVMTL_G2_V_028A90_VGT_FLUSH) |
                   NVMTL_GFX11_EVENT_INDEX(0u));

    uint32_t eop_event = NVMTL_G2_V_028A90_CACHE_FLUSH_AND_INV_TS;
    if (!elig->needs_depth) {
        g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_EVENT_WRITE, 1u));
        g2_ib_push(ib, NVMTL_GFX11_EVENT_TYPE(NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_META) |
                       NVMTL_GFX11_EVENT_INDEX(0u));
        eop_event = NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_DATA_TS;
    }

    /* 2. Packet A: PWS flush RELEASE_MEM (PWS_ENABLE=1, w2=0, zero address/data) */
    const uint32_t rel_w1 = NVMTL_GFX11_S_491_EVENT_TYPE(eop_event) |
                            NVMTL_GFX11_S_491_EVENT_INDEX(NVMTL_GFX11_V_491_END_OF_PIPE) |
                            NVMTL_GFX11_S_491_GLM_WB(1u) |
                            NVMTL_GFX11_S_491_GLM_INV(1u) |
                            NVMTL_GFX11_S_491_GLV_INV(1u) |
                            NVMTL_GFX11_S_491_GL1_INV(1u) |
                            NVMTL_GFX11_S_491_GL2_INV(1u) |
                            NVMTL_GFX11_S_491_GL2_WB(1u) |
                            NVMTL_GFX11_S_491_SEQ(NVMTL_GFX11_V_491_SEQ_FORWARD) |
                            NVMTL_GFX11_S_491_PWS_ENABLE(1u);
    g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u));
    g2_ib_push(ib, rel_w1);
    g2_ib_push(ib, 0u);
    g2_ib_push(ib, 0u);
    g2_ib_push(ib, 0u);
    g2_ib_push(ib, 0u);
    g2_ib_push(ib, 0u);
    g2_ib_push(ib, 0u);

    /* 3. PWS ACQUIRE_MEM wait in CP_ME */
    const uint32_t acq_w1 = NVMTL_GFX11_S_581B_PWS_STAGE_SEL(NVMTL_GFX11_V_581B_CP_ME) |
                            NVMTL_GFX11_S_581B_PWS_COUNTER_SEL(NVMTL_GFX11_V_581B_TS_SELECT) |
                            NVMTL_GFX11_S_581B_PWS_ENA2(1u) |
                            NVMTL_GFX11_S_581B_PWS_COUNT(0u);
    g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_ACQUIRE_MEM, 7u));
    g2_ib_push(ib, acq_w1);
    g2_ib_push(ib, 0xFFFFFFFFu);
    g2_ib_push(ib, 0x01FFFFFFu);
    g2_ib_push(ib, 0u);
    g2_ib_push(ib, 0u);
    g2_ib_push(ib, NVMTL_GFX11_S_586B_PWS_ENA(1u));
    g2_ib_push(ib, 0u);

    /* 4. Packet B: separate non-PWS 64-bit EOP fence RELEASE_MEM (when fence_va != 0) */
    if (pass->fence_va != 0ull) {
        const uint32_t fence_w1 = NVMTL_GFX11_S_491_EVENT_TYPE(NVMTL_G2_V_028A90_BOTTOM_OF_PIPE_TS) |
                                  NVMTL_GFX11_S_491_EVENT_INDEX(NVMTL_GFX11_V_491_END_OF_PIPE) |
                                  NVMTL_GFX11_S_491_PWS_ENABLE(0u);
        const uint32_t fence_w2 = NVMTL_G2_S_492_DST_SEL(0u) |
                                  NVMTL_G2_S_492_INT_SEL(0u) |
                                  NVMTL_G2_S_492_DATA_SEL(NVMTL_G2_V_492_DATA_64BIT);
        g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u));
        g2_ib_push(ib, fence_w1);
        g2_ib_push(ib, fence_w2);
        g2_ib_push(ib, (uint32_t)(pass->fence_va & 0xFFFFFFFFull));
        g2_ib_push(ib, (uint32_t)(pass->fence_va >> 32));
        g2_ib_push(ib, (uint32_t)(pass->fence_seq & 0xFFFFFFFFull));
        g2_ib_push(ib, (uint32_t)(pass->fence_seq >> 32));
        g2_ib_push(ib, 0u);
    }
    return NVMTL_G2_OK;
}

/* ---- Wave 14 W14-NM1: Inter-Pass Barrier & Cold-State Isolation Reset ------------------------------------------- */

nvmtl_g2_status_t nvmtl_g2_emit_interpass_barrier(nvmtl_gfx11_ib *ib, int flush_db,
                                                  uint32_t next_rt_width, uint32_t next_rt_height)
{
    if (!ib || !ib->buf) return NVMTL_G2_ERR_ARG;
    const size_t saved_ndw = ib->ndw;
    nvmtl_g2_status_t st;

    /* 1. Drain VGT and CB metadata when not using the combined CACHE_FLUSH_AND_INV_TS event. */
    if ((st = g2_ib_reserve(ib, 4u)) != NVMTL_G2_OK) return st;
    g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_EVENT_WRITE, 1u));
    g2_ib_push(ib, NVMTL_GFX11_EVENT_TYPE(NVMTL_G2_V_028A90_VGT_FLUSH) |
                   NVMTL_GFX11_EVENT_INDEX(0u));
    if (!flush_db) {
        g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_EVENT_WRITE, 1u));
        g2_ib_push(ib, NVMTL_GFX11_EVENT_TYPE(NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_META) |
                       NVMTL_GFX11_EVENT_INDEX(0u));
    }

    /* 2. PWS RELEASE_MEM: flush CB (+ DB when Pass N used depth/stencil) and GL2 WB+INV.
     *    PWS_ENABLE=1 never carries a 64-bit fence payload (w2..w7 stay 0). */
    const uint32_t rel_ev = flush_db ? NVMTL_G2_V_028A90_CACHE_FLUSH_AND_INV_TS
                                     : NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_DATA_TS;
    const uint32_t rel_w1 = NVMTL_GFX11_S_491_EVENT_TYPE(rel_ev) |
                            NVMTL_GFX11_S_491_EVENT_INDEX(NVMTL_GFX11_V_491_END_OF_PIPE) |
                            NVMTL_GFX11_S_491_GLM_WB(1u) |
                            NVMTL_GFX11_S_491_GLM_INV(1u) |
                            NVMTL_GFX11_S_491_GLV_INV(1u) |
                            NVMTL_GFX11_S_491_GL1_INV(1u) |
                            NVMTL_GFX11_S_491_GL2_INV(1u) |
                            NVMTL_GFX11_S_491_GL2_WB(1u) |
                            NVMTL_GFX11_S_491_SEQ(NVMTL_GFX11_V_491_SEQ_FORWARD) |
                            NVMTL_GFX11_S_491_PWS_ENABLE(1u);
    if ((st = g2_ib_reserve(ib, 8u)) != NVMTL_G2_OK) goto rollback;
    g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u));
    g2_ib_push(ib, rel_w1);
    for (uint32_t i = 0u; i < 6u; i++) g2_ib_push(ib, 0u);

    /* 3. PWS ACQUIRE_MEM: stall CP_ME on TS_SELECT and invalidate TCP/L0 vector (GLV), GL1, GL2,
     *    K$ (GLK) and I$ (GLI) in forward order so Pass N+1 texture samplers observe fresh CB output. */
    const uint32_t gcr = NVMTL_GFX11_S_587_SEQ(NVMTL_GFX11_V_587_SEQ_FORWARD) |
                         NVMTL_G2_S_587_GLI_INV(NVMTL_G2_V_587_GLI_ALL) |
                         NVMTL_GFX11_S_587_GLK_INV(1u) |
                         NVMTL_GFX11_S_587_GLV_INV(1u) |
                         NVMTL_GFX11_S_587_GL1_INV(1u) |
                         NVMTL_GFX11_S_587_GL2_INV(1u);
    const uint32_t acq_w1 = NVMTL_GFX11_S_581B_PWS_STAGE_SEL(NVMTL_GFX11_V_581B_CP_ME) |
                            NVMTL_GFX11_S_581B_PWS_COUNTER_SEL(NVMTL_GFX11_V_581B_TS_SELECT) |
                            NVMTL_GFX11_S_581B_PWS_ENA2(1u) |
                            NVMTL_GFX11_S_581B_PWS_COUNT(0u);
    if ((st = g2_ib_reserve(ib, 8u)) != NVMTL_G2_OK) goto rollback;
    g2_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_ACQUIRE_MEM, 7u));
    g2_ib_push(ib, acq_w1);
    g2_ib_push(ib, 0xFFFFFFFFu);
    g2_ib_push(ib, 0x01FFFFFFu);
    g2_ib_push(ib, 0u);
    g2_ib_push(ib, 0u);
    g2_ib_push(ib, NVMTL_GFX11_S_586B_PWS_ENA(1u));
    g2_ib_push(ib, gcr);

    /* 4. Cold-state isolation reset across the pass boundary. */
    if ((st = g2_emit_ctx_reg(ib, NVMTL_R_0283D0_PA_SC_VRS_OVERRIDE_CNTL, 0u)) != NVMTL_G2_OK) goto rollback;
    if ((st = g2_emit_ucfg_reg(ib, NVMTL_R_03098C_GE_VRS_RATE, 0u)) != NVMTL_G2_OK) goto rollback;
    if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028800_DB_DEPTH_CONTROL, 0u)) != NVMTL_G2_OK) goto rollback;
    if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028040_DB_Z_INFO, 0u)) != NVMTL_G2_OK) goto rollback;
    if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028044_DB_STENCIL_INFO, 0u)) != NVMTL_G2_OK) goto rollback;
    if ((st = g2_emit_ctx_reg(ib, NVMTL_R_02842C_DB_STENCIL_CONTROL, 0u)) != NVMTL_G2_OK) goto rollback;
    if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028780_CB_BLEND0_CONTROL, 0u)) != NVMTL_G2_OK) goto rollback;
    if ((st = g2_emit_ctx_reg(ib, NVMTL_G2_CB_BLEND_CONTROL(1u), 0u)) != NVMTL_G2_OK) goto rollback;
    const uint32_t cb_cc = NVMTL_S_028808_MODE(NVMTL_V_028808_CB_NORMAL) |
                           NVMTL_S_028808_ROP3(NVMTL_V_028808_ROP3_COPY);
    if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028808_CB_COLOR_CONTROL, cb_cc)) != NVMTL_G2_OK) goto rollback;
    if ((st = g2_emit_ctx_reg(ib, NVMTL_R_028238_CB_TARGET_MASK, 0xFu)) != NVMTL_G2_OK) goto rollback;
    const uint32_t sw = (next_rt_width > 0u && next_rt_width <= NVMTL_GFX11_RT_MAX_DIM)
                            ? next_rt_width : NVMTL_GFX11_RT_MAX_DIM;
    const uint32_t sh = (next_rt_height > 0u && next_rt_height <= NVMTL_GFX11_RT_MAX_DIM)
                            ? next_rt_height : NVMTL_GFX11_RT_MAX_DIM;
    const uint32_t sc_pair[2] = { NVMTL_G2_SCISSOR_TL(0u, 0u), NVMTL_G2_SCISSOR_BR(sw, sh) };
    if ((st = g2_emit_ctx_reg_seq(ib, NVMTL_R_028240_PA_SC_GENERIC_SCISSOR_TL, sc_pair, 2u)) != NVMTL_G2_OK)
        goto rollback;
    if ((st = g2_emit_ctx_reg(ib, NVMTL_R_0286E0_SPI_BARYC_CNTL, 0x00020000u)) != NVMTL_G2_OK)
        goto rollback;
    return NVMTL_G2_OK;

rollback:
    ib->ndw = saved_ndw;
    return st;
}

/* ---- Full G2 Pass Emitter ---------------------------------------------------------------------------------------- */

nvmtl_g2_status_t nvmtl_g2_emit_pass(nvmtl_gfx11_ib *ib, const nvmtl_g2_pass_desc_t *pass,
                                     nvmtl_g2_eligibility_t *elig_out)
{
    return nvmtl_g2_emit_pass_ex(ib, pass, elig_out, 1);
}

nvmtl_g2_status_t nvmtl_g2_emit_pass_ex(nvmtl_gfx11_ib *ib, const nvmtl_g2_pass_desc_t *pass,
                                        nvmtl_g2_eligibility_t *elig_out,
                                        int emit_context_control)
{
    nvmtl_g2_eligibility_t elig = nvmtl_g2_classify_pass(pass);
    if (elig_out) *elig_out = elig;

    if (!ib || !ib->buf) return NVMTL_G2_ERR_ARG;
    if (!elig.eligible) return NVMTL_G2_ERR_INELIGIBLE;

    const size_t saved_ndw = ib->ndw;
    nvmtl_g2_status_t st;

    if ((st = g2_emit_cold_state_preamble(ib, pass, &elig, emit_context_control ? 1 : 0)) != NVMTL_G2_OK) goto fail;
    if ((st = g2_emit_viewport_scissor_raster(ib, pass)) != NVMTL_G2_OK) goto fail;
    if ((st = g2_emit_mrt_color_targets(ib, pass)) != NVMTL_G2_OK) goto fail;
    if ((st = g2_emit_depth_stencil(ib, pass, &elig)) != NVMTL_G2_OK) goto fail;

    /* Wave 10 W10-NM1: emit per-draw dynamic-state deltas and per-draw pipeline state. */
    nvmtl_g2_draw_state_t cur_state;
    g2_pass_state(pass, &cur_state);
    /* Wave 18B W18B-NM1 (Item 272): per-draw PS Set-0 descriptor table tracking. Initialized from
     * pass->set0_table_va; a draw overrides it via ps_desc_table_va (0 = inherit) and
     * ps_desc_table_dirty forces a SET_SH_REG re-emit of the table SGPR pair before the draw. */
    uint64_t cur_ps_desc_table_va = pass->set0_table_va;
    for (uint32_t i = 0u; i < pass->draw_count; i++) {
        nvmtl_g2_draw_state_t eff_state;
        g2_effective_draw_state(pass, &pass->draws[i], &eff_state);
        if ((st = g2_emit_state_delta(ib, pass, &cur_state, &eff_state)) != NVMTL_G2_OK) goto fail;
        cur_state = eff_state;
        const nvmtl_g2_draw_t *d = &pass->draws[i];
        const uint64_t want_ps_desc_table_va = (d->ps_desc_table_va != 0ull)
                                                   ? d->ps_desc_table_va : pass->set0_table_va;
        const int ps_desc_table_dirty = (d->ps_desc_table_dirty != 0u) ||
                                        (want_ps_desc_table_va != cur_ps_desc_table_va);
        if (ps_desc_table_dirty) {
            if (want_ps_desc_table_va == 0ull ||
                !g2_is_valid_va(want_ps_desc_table_va, 64u) ||
                (uint32_t)(want_ps_desc_table_va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) {
                st = NVMTL_G2_ERR_ARG;
                goto fail;
            }
        }
        if ((st = g2_emit_draw(ib, pass, d, i > 0u ? &pass->draws[i - 1u] : NULL,
                               want_ps_desc_table_va, ps_desc_table_dirty)) != NVMTL_G2_OK)
            goto fail;
        if (ps_desc_table_dirty) cur_ps_desc_table_va = want_ps_desc_table_va;
    }

    if ((st = g2_emit_pass_flush_eop(ib, pass, &elig)) != NVMTL_G2_OK) goto fail;

    /* Self-check emitted IB fail-closed before returning OK. */
    nvmtl_g2_validate_info_t vinfo;
    if (nvmtl_g2_validate_ib_ex(ib->buf + saved_ndw, ib->ndw - saved_ndw,
                                pass->fence_va != 0ull ? 1 : 0,
                                emit_context_control ? 1 : 0, &vinfo) != NVMTL_G2_OK) {
        st = NVMTL_G2_ERR_VALIDATE;
        goto fail;
    }
    return NVMTL_G2_OK;

fail:
    ib->ndw = saved_ndw;
    return st;
}

/* ---- Strict Fail-Closed G2 CP Packet-Walk Validator -------------------------------------------------------------- */

static nvmtl_g2_status_t g2_fail_val(nvmtl_g2_validate_info_t *info, uint32_t dw, const char *reason)
{
    info->first_bad_dw = dw;
    info->error_reason = reason;
    return NVMTL_G2_ERR_VALIDATE;
}

nvmtl_g2_status_t nvmtl_g2_validate_ib(const uint32_t *ib, size_t ndw,
                                       int require_fence,
                                       nvmtl_g2_validate_info_t *info_out)
{
    return nvmtl_g2_validate_ib_ex(ib, ndw, require_fence, 1, info_out);
}

nvmtl_g2_status_t nvmtl_g2_validate_ib_ex(const uint32_t *ib, size_t ndw,
                                          int require_fence, int require_context_control,
                                          nvmtl_g2_validate_info_t *info_out)
{
    nvmtl_g2_validate_info_t local;
    nvmtl_g2_validate_info_t *info = info_out ? info_out : &local;
    memset(info, 0, sizeof *info);

    if (!ib || ndw == 0u)
        return g2_fail_val(info, 0u, "empty or null IB");

    int saw_draw = 0;
    int saw_es_pgm = 0, saw_ps_pgm = 0, saw_vgt_stages_ngg = 0, saw_ps_w32 = 0;
    int saw_vgt_prim = 0, saw_num_inst = 0;
    uint32_t vgt_prim_val = 0u;
    int saw_outprim = 0;
    uint32_t outprim_val = 0u;
    int sample_locs_bits = 0;
    uint32_t msaa_state_sc = 0u;
    uint32_t cb_attrib_val[NVMTL_G2_MAX_COLOR_TARGETS] = { 0u, 0u, 0u, 0u };
    int saw_vs_param_export = 0;
    int saw_cb_target_mask = 0, saw_cb_shader_mask = 0;
    int saw_db_z_base_lo = 0;
    uint32_t db_z_base_lo_val = 0u;
    int saw_eop_after_last_draw = 0, saw_acq_after_eop = 0;
    int saw_fence_after_last_draw = 0;
    uint32_t active_cb_info_mask = 0u;
    /* Wave 10 W10-NM1: per-draw state delta tracking. */
    uint32_t prev_pgm_es = 0u, prev_pgm_ps = 0u;
    int have_pgm_es = 0, have_pgm_ps = 0;
    uint32_t vp_seen = 0u; /* bit0 XSCALE, 1 XOFF, 2 YSCALE, 3 YOFF, 4 ZSCALE, 5 ZOFF, 6 ZMIN, 7 ZMAX */
    uint32_t vp_xscale = 0u, vp_yscale = 0u, vp_zscale = 0u, vp_min = 0u, vp_max = 0u;
    int have_win_tl = 0, have_win_br = 0;
    uint32_t win_tl = 0u, win_br = 0u;
    /* Wave 18B W18B-NM1 (Item 272): trailing PS user-data SGPR pair tracking for per-draw
     * PS Set-0 descriptor-table validation (G2 ABI: buffer BDAs followed by the Set-0 table). */
    int saw_ps_ud = 0;
    uint32_t ps_ud_last_lo = 0u, ps_ud_last_hi = 0u;

    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        if ((hdr >> 30) != NVMTL_GFX11_PKT3_TYPE3)
            return g2_fail_val(info, (uint32_t)pos, "non-Type3 PM4 packet");
        if ((hdr & NVMTL_GFX11_PKT3_SHADER_TYPE_COMPUTE) != 0u)
            return g2_fail_val(info, (uint32_t)pos, "compute/MEC shader_type bit set on IP_GFX render IB");
        if ((hdr & 0x000000FCu) != 0u)
            return g2_fail_val(info, (uint32_t)pos, "reserved header bits set");

        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload_dw = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (pos + 1u + (size_t)payload_dw > ndw)
            return g2_fail_val(info, (uint32_t)pos, "truncated packet exceeds IB length");

        info->packet_count++;

        switch (op) {
        case NVMTL_GFX11_PKT3_NOP:
            break;

        case NVMTL_GFX11_PKT3_CONTEXT_CONTROL:
            if (payload_dw != 2u)
                return g2_fail_val(info, (uint32_t)pos, "CONTEXT_CONTROL must have 2 payload dwords");
            if (saw_draw)
                return g2_fail_val(info, (uint32_t)pos, "CONTEXT_CONTROL emitted after draw");
            info->saw_context_control = 1;
            break;

        case NVMTL_GFX11_PKT3_CLEAR_STATE:
            return g2_fail_val(info, (uint32_t)pos, "PKT3_CLEAR_STATE unsupported on GFX11");

        case NVMTL_GFX11_PKT3_DISPATCH_DIRECT:
        case NVMTL_GFX11_PKT3_DISPATCH_INDIRECT:
        case NVMTL_GFX11_PKT3_SET_SH_REG_INDEX:
            return g2_fail_val(info, (uint32_t)pos, "MEC/compute-only packet rejected on IP_GFX render IB");

        case NVMTL_G2_PKT3_INDEX_TYPE_LEGACY:
            return g2_fail_val(info, (uint32_t)pos, "legacy GFX6-8 PKT3_INDEX_TYPE rejected on GFX11 (use R_03090C)");

        case NVMTL_GFX11_PKT3_SET_CONTEXT_REG: {
            if (payload_dw < 2u)
                return g2_fail_val(info, (uint32_t)pos, "SET_CONTEXT_REG needs offset + >=1 value");
            const uint32_t raw_idx = ib[pos + 1u];
            if ((raw_idx & 0x0FFF0000u) != 0u)
                return g2_fail_val(info, (uint32_t)pos, "SET_CONTEXT_REG reserved bits set");
            const uint32_t nvals = payload_dw - 1u;
            const uint32_t base_reg = NVMTL_GFX11_CONTEXT_REG_BASE + ((raw_idx & 0xFFFFu) << 2);
            if (base_reg < NVMTL_GFX11_CONTEXT_REG_BASE || base_reg + nvals * 4u > NVMTL_GFX11_CONTEXT_REG_END)
                return g2_fail_val(info, (uint32_t)pos, "SET_CONTEXT_REG address out of context space");

            info->context_reg_writes += nvals;
            int dyn_pkt = 0;
            for (uint32_t i = 0u; i < nvals; i++) {
                const uint32_t r = base_reg + i * 4u;
                const uint32_t v = ib[pos + 2u + i];

                if (r == NVMTL_R_02843C_PA_CL_VPORT_XSCALE ||
                    r == NVMTL_R_028440_PA_CL_VPORT_XOFFSET ||
                    r == NVMTL_R_028444_PA_CL_VPORT_YSCALE ||
                    r == NVMTL_R_028448_PA_CL_VPORT_YOFFSET ||
                    r == NVMTL_R_02844C_PA_CL_VPORT_ZSCALE ||
                    r == NVMTL_R_028450_PA_CL_VPORT_ZOFFSET ||
                    r == NVMTL_R_0282D0_PA_SC_VPORT_ZMIN_0 ||
                    r == NVMTL_R_0282D4_PA_SC_VPORT_ZMAX_0) {
                    if (saw_draw) dyn_pkt = 1;
                    float f;
                    memcpy(&f, &v, sizeof f);
                    if (!isfinite(f))
                        return g2_fail_val(info, (uint32_t)pos, "non-finite viewport register");
                    if (r == NVMTL_R_02843C_PA_CL_VPORT_XSCALE) { vp_xscale = v; vp_seen |= (1u << 0); if (!(f > 0.0f)) return g2_fail_val(info, (uint32_t)pos, "PA_CL_VPORT_XSCALE must be > 0"); }
                    else if (r == NVMTL_R_028440_PA_CL_VPORT_XOFFSET) vp_seen |= (1u << 1);
                    else if (r == NVMTL_R_028444_PA_CL_VPORT_YSCALE) { vp_yscale = v; vp_seen |= (1u << 2); if (!(f < 0.0f)) return g2_fail_val(info, (uint32_t)pos, "PA_CL_VPORT_YSCALE must be < 0 (Metal clip +Y maps to viewport top)"); }
                    else if (r == NVMTL_R_028448_PA_CL_VPORT_YOFFSET) vp_seen |= (1u << 3);
                    else if (r == NVMTL_R_02844C_PA_CL_VPORT_ZSCALE) { vp_zscale = v; vp_seen |= (1u << 4); if (f < 0.0f) return g2_fail_val(info, (uint32_t)pos, "PA_CL_VPORT_ZSCALE must be >= 0"); }
                    else if (r == NVMTL_R_028450_PA_CL_VPORT_ZOFFSET) vp_seen |= (1u << 5);
                    else if (r == NVMTL_R_0282D0_PA_SC_VPORT_ZMIN_0) { vp_min = v; vp_seen |= (1u << 6); }
                    else { vp_max = v; vp_seen |= (1u << 7); }
                    if ((vp_seen & 0xC0u) == 0xC0u) {
                        float fmin, fmax;
                        memcpy(&fmin, &vp_min, sizeof fmin);
                        memcpy(&fmax, &vp_max, sizeof fmax);
                        if (fmin > fmax)
                            return g2_fail_val(info, (uint32_t)pos, "viewport ZMIN > ZMAX");
                    }
                } else if (r == NVMTL_R_028204_PA_SC_WINDOW_SCISSOR_TL) {
                    if (saw_draw) dyn_pkt = 1;
                    win_tl = v; have_win_tl = 1;
                } else if (r == NVMTL_R_028208_PA_SC_WINDOW_SCISSOR_BR) {
                    if (saw_draw) dyn_pkt = 1;
                    win_br = v; have_win_br = 1;
                } else if (r == NVMTL_R_028240_PA_SC_GENERIC_SCISSOR_TL ||
                           r == NVMTL_R_028244_PA_SC_GENERIC_SCISSOR_BR ||
                           r == NVMTL_R_028250_PA_SC_VPORT_SCISSOR_0_TL ||
                           r == NVMTL_R_028254_PA_SC_VPORT_SCISSOR_0_BR) {
                    if (saw_draw) dyn_pkt = 1;
                } else if (r == NVMTL_R_028810_PA_CL_CLIP_CNTL) {
                    if (saw_draw) dyn_pkt = 1;
                } else if (r == NVMTL_R_0283D0_PA_SC_VRS_OVERRIDE_CNTL) {
                    if (!saw_draw && v == 0u) info->saw_vrs_override_1x1 = 1;
                } else if (r == NVMTL_R_028A48_PA_SC_MODE_CNTL_0) {
                    if (v == 0x23u)
                        return g2_fail_val(info, (uint32_t)pos,
                                           "GFX11 4x MSAA SW_LINEAR CB unsupported; G2 requires 1x PA_SC_MODE_CNTL_0");
                    else if (v == 0x2u || v == 0x22u) msaa_state_sc = 1u;
                    else return g2_fail_val(info, (uint32_t)pos, "invalid PA_SC_MODE_CNTL_0 MSAA state");
                } else if (r == NVMTL_R_028BE0_PA_SC_AA_CONFIG) {
                    if (v == NVMTL_EXT_PA_SC_AA_CONFIG_4X)
                        return g2_fail_val(info, (uint32_t)pos,
                                           "GFX11 4x MSAA PA_SC_AA_CONFIG unsupported on linear G2 CB");
                    else if (v == NVMTL_EXT_PA_SC_AA_CONFIG_1X) msaa_state_sc = 1u;
                    else return g2_fail_val(info, (uint32_t)pos, "invalid PA_SC_AA_CONFIG state");
                } else if (r == NVMTL_R_028804_DB_EQAA) {
                    if (v == NVMTL_EXT_DB_EQAA_4X)
                        return g2_fail_val(info, (uint32_t)pos,
                                           "GFX11 4x MSAA DB_EQAA unsupported on linear G2 CB");
                    else if (v == NVMTL_EXT_DB_EQAA_BASE) msaa_state_sc = 1u;
                    else return g2_fail_val(info, (uint32_t)pos, "invalid DB_EQAA state");
                } else if (r == NVMTL_R_028B70_DB_ALPHA_TO_MASK) {
                    if (v == NVMTL_EXT_DB_ALPHA_TO_MASK_4X)
                        return g2_fail_val(info, (uint32_t)pos,
                                           "GFX11 4x MSAA DB_ALPHA_TO_MASK unsupported on linear G2 CB");
                    else if (v == NVMTL_EXT_DB_ALPHA_TO_MASK_1X) msaa_state_sc = 1u;
                    else return g2_fail_val(info, (uint32_t)pos, "invalid DB_ALPHA_TO_MASK state");
                } else if (r == NVMTL_R_028BD4_PA_SC_CENTROID_PRIORITY_0 || r == NVMTL_R_028BD8_PA_SC_CENTROID_PRIORITY_1) {
                    if (v == NVMTL_EXT_CENTROID_PRIORITY_4X)
                        return g2_fail_val(info, (uint32_t)pos,
                                           "GFX11 4x MSAA centroid priority unsupported on linear G2 CB");
                    else if (v == NVMTL_EXT_CENTROID_PRIORITY_1X) msaa_state_sc = 1u;
                    else return g2_fail_val(info, (uint32_t)pos, "invalid centroid priority state");
                } else if (r == NVMTL_R_028BF8_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0 ||
                           r == NVMTL_R_028C08_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y0_0 ||
                           r == NVMTL_R_028C18_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y1_0 ||
                           r == NVMTL_R_028C28_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y1_0) {
                    /* Wave 14C fix #1: G2 is 1x-only; any standard 4x sample-location pattern is
                     * rejected fail-closed (a 4x SW_LINEAR CB is not a legal GFX11 MSAA surface). */
                    const int bit = (r == NVMTL_R_028BF8_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0) ? 1 :
                                    (r == NVMTL_R_028C08_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y0_0) ? 2 :
                                    (r == NVMTL_R_028C18_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y1_0) ? 4 : 8;
                    if (v == 0u) sample_locs_bits |= bit;
                    else if (v == NVMTL_EXT_SAMPLE_LOCS_4X)
                        return g2_fail_val(info, (uint32_t)pos,
                                           "GFX11 4x MSAA sample locations unsupported on linear G2 CB");
                } else if (r == NVMTL_G2_R_0286E8_SPI_TMPRING_SIZE) {
                    info->saw_spi_tmpring_size = 1;
                    info->spi_tmpring_size_val = v;
                } else if (r == NVMTL_R_028238_CB_TARGET_MASK) {
                    if (saw_draw) dyn_pkt = 1;
                    saw_cb_target_mask = 1;
                    info->cb_target_mask_val = v;
                } else if (r == NVMTL_R_02823C_CB_SHADER_MASK) {
                    if (saw_draw) dyn_pkt = 1;
                    saw_cb_shader_mask = 1;
                    info->cb_shader_mask_val = v;
                } else if (r == NVMTL_R_028040_DB_Z_INFO) {
                    info->db_z_info_val = v;
                } else if (r == NVMTL_R_028044_DB_STENCIL_INFO) {
                    info->db_stencil_info_val = v;
                } else if (r == NVMTL_G2_R_028048_DB_Z_READ_BASE || r == NVMTL_G2_R_028050_DB_Z_WRITE_BASE) {
                    if (v != 0u) {
                        saw_db_z_base_lo = 1;
                        db_z_base_lo_val = v;
                    }
                } else if (r == NVMTL_R_028800_DB_DEPTH_CONTROL) {
                    if (saw_draw) dyn_pkt = 1;
                    info->db_depth_control_val = v;
                } else if (r == NVMTL_R_02842C_DB_STENCIL_CONTROL ||
                           r == NVMTL_G2_R_028430_DB_STENCILREFMASK ||
                           r == NVMTL_G2_R_028434_DB_STENCILREFMASK_BF) {
                    if (saw_draw) dyn_pkt = 1;
                } else if (r == NVMTL_R_0286CC_SPI_PS_INPUT_ENA) {
                    if (!g2_spi_ps_input_valid(v))
                        return g2_fail_val(info, (uint32_t)pos,
                                           "SPI_PS_INPUT_ENA violates GFX11 invariant (requires PERSP_x/LINEAR_x/STIPPLE; POS_W requires PERSP_x)");
                    info->saw_spi_ps_input = 1;
                    info->last_ps_input_ena = v;
                } else if (r == NVMTL_R_0286D0_SPI_PS_INPUT_ADDR) {
                    if (!g2_spi_ps_input_valid(v))
                        return g2_fail_val(info, (uint32_t)pos,
                                           "SPI_PS_INPUT_ADDR violates GFX11 invariant (requires PERSP_x/LINEAR_x/STIPPLE; POS_W requires PERSP_x)");
                    info->saw_spi_ps_input = 1;
                    info->last_ps_input_addr = v;
                } else if (r == NVMTL_R_0286E0_SPI_BARYC_CNTL) {
                    /* Wave 18C W18C-NM2 (Item 273): GFX11 1x whitelist {CENTER 0x00000000, SAMPLE 0x00020000}.
                     * CENTER is hardware-safe on 1x (sample location == pixel centre); every other bit is
                     * rejected fail-closed. The POS_FLOAT_ENA pairing rule is enforced at AIR compile/meta. */
                    if (!nvmtl_gfx11_spi_baryc_valid_1x_raw(v))
                        return g2_fail_val(info, (uint32_t)pos,
                                           "SPI_BARYC_CNTL not in {0x00000000, 0x00020000} (GFX11 1x invariant)");
                    info->saw_spi_baryc_cntl = 1;
                    info->spi_baryc_cntl_val = v;
                } else if (r == NVMTL_R_028814_PA_SU_SC_MODE_CNTL) {
                    if (saw_draw) dyn_pkt = 1;
                    if ((v & NVMTL_G2_S_028814_CULL_FRONT(1u)) != 0u &&
                        (v & NVMTL_G2_S_028814_CULL_BACK(1u)) != 0u)
                        return g2_fail_val(info, (uint32_t)pos, "PA_SU_SC_MODE_CNTL culls both front and back");
                    const uint32_t poly_mode = (v >> 3) & 0x3u;
                    const uint32_t front_pt = (v >> 5) & 0x7u;
                    const uint32_t back_pt = (v >> 8) & 0x7u;
                    if (poly_mode > NVMTL_G2_V_028814_X_DUAL_MODE)
                        return g2_fail_val(info, (uint32_t)pos, "PA_SU_SC_MODE_CNTL invalid POLY_MODE");
                    if (poly_mode == 0u &&
                        (front_pt != NVMTL_G2_V_028814_X_DRAW_TRIANGLES ||
                         back_pt != NVMTL_G2_V_028814_X_DRAW_TRIANGLES))
                        return g2_fail_val(info, (uint32_t)pos,
                                           "PA_SU_SC_MODE_CNTL fill PTYPE != TRIANGLES with POLY_MODE disabled");
                    if (poly_mode == 1u && (v & NVMTL_G2_S_028814_KEEP_TOGETHER_ENABLE(1u)) == 0u)
                        return g2_fail_val(info, (uint32_t)pos,
                                           "GFX11 POLY_MODE=DUAL_MODE requires KEEP_TOGETHER_ENABLE=1");
                    info->pa_su_sc_mode_cntl_val = v;
                } else if (r == NVMTL_G2_R_028414_CB_BLEND_RED || r == NVMTL_G2_R_028418_CB_BLEND_GREEN ||
                           r == NVMTL_G2_R_02841C_CB_BLEND_BLUE || r == NVMTL_G2_R_028420_CB_BLEND_ALPHA) {
                    if (saw_draw) dyn_pkt = 1;
                    float f;
                    memcpy(&f, &v, sizeof f);
                    if (!isfinite(f))
                        return g2_fail_val(info, (uint32_t)pos, "non-finite CB_BLEND_RED/GREEN/BLUE/ALPHA");
                } else if (r == NVMTL_R_0286C4_SPI_VS_OUT_CONFIG) {
                    if ((v & NVMTL_S_0286C4_NO_PC_EXPORT(1u)) == 0u)
                        saw_vs_param_export = 1;
                } else if (r == NVMTL_R_028B54_VGT_SHADER_STAGES_EN) {
                    if ((v & NVMTL_S_028B54_PRIMGEN_EN(1u)) == 0u)
                        return g2_fail_val(info, (uint32_t)pos, "VGT_SHADER_STAGES_EN missing PRIMGEN_EN");
                    if ((v & NVMTL_S_028B54_GS_W32_EN(1u)) == 0u)
                        return g2_fail_val(info, (uint32_t)pos, "VGT_SHADER_STAGES_EN missing GS_W32_EN (Wave32)");
                    saw_vgt_stages_ngg = 1;
                } else if (r == NVMTL_R_0286D8_SPI_PS_IN_CONTROL) {
                    if ((v & NVMTL_S_0286D8_PS_W32_EN(1u)) == 0u)
                        return g2_fail_val(info, (uint32_t)pos, "SPI_PS_IN_CONTROL missing PS_W32_EN (Wave32)");
                    saw_ps_w32 = 1;
                } else {
                    int matched = 0;
                    for (uint32_t m = 0u; m < NVMTL_G2_MAX_COLOR_TARGETS; m++) {
                        if (r == NVMTL_G2_CB_COLOR_BASE(m) && v != 0u)
                            info->cb_base_mask |= (1u << m);
                        else if (r == NVMTL_G2_CB_COLOR_INFO(m)) {
                            if ((v & 0x1Fu) != 0u) {
                                active_cb_info_mask |= (1u << m);
                            } else {
                                active_cb_info_mask &= ~(1u << m);
                                info->cb_base_mask &= ~(1u << m); /* disabled slot: ignore stale BASE/ATTRIB */
                            }
                        } else if (r == NVMTL_G2_CB_COLOR_ATTRIB(m)) {
                            cb_attrib_val[m] = v;
                        } else if (r == NVMTL_G2_CB_BLEND_CONTROL(m)) {
                            if (saw_draw) dyn_pkt = 1;
                            /* Fail closed on GFX11 dual-source factors (SRC1_COLOR..INV_SRC1_ALPHA = 13..16). */
                            const uint32_t f[4] = { v & 0x1Fu, (v >> 8) & 0x1Fu,
                                                    (v >> 16) & 0x1Fu, (v >> 24) & 0x1Fu };
                            for (uint32_t q = 0u; q < 4u; q++) {
                                if (f[q] >= NVMTL_G2_V_028780_BLEND_SRC1_COLOR_GFX11 &&
                                    f[q] <= NVMTL_G2_V_028780_BLEND_INV_SRC1_ALPHA_GFX11)
                                    return g2_fail_val(info, (uint32_t)pos,
                                                       "CB_BLENDn_CONTROL dual-source SRC1 factor unsupported");
                                if (f[q] > NVMTL_G2_V_028780_BLEND_ONE_MINUS_CONSTANT_ALPHA_GFX11)
                                    return g2_fail_val(info, (uint32_t)pos,
                                                       "CB_BLENDn_CONTROL blend factor out of range");
                            }
                        } else if (r == NVMTL_G2_SX_MRT_BLEND_OPT(m)) {
                            if (saw_draw) dyn_pkt = 1;
                        } else {
                            continue;
                        }
                        matched = 1;
                    }
                    (void)matched;
                }
            }
            if (saw_draw && dyn_pkt) info->state_delta_count++;
            break;
        }

        case NVMTL_GFX11_PKT3_SET_SH_REG: {
            if (payload_dw < 2u)
                return g2_fail_val(info, (uint32_t)pos, "SET_SH_REG needs offset + >=1 value");
            const uint32_t raw_idx = ib[pos + 1u];
            if ((raw_idx & 0xFFFF0000u) != 0u)
                return g2_fail_val(info, (uint32_t)pos, "SET_SH_REG reserved bits set");
            const uint32_t nvals = payload_dw - 1u;
            const uint32_t base_reg = NVMTL_GFX11_SH_REG_BASE + (raw_idx << 2);
            if (base_reg < NVMTL_GFX11_SH_REG_BASE || base_reg + nvals * 4u > NVMTL_GFX11_SH_REG_END)
                return g2_fail_val(info, (uint32_t)pos, "SET_SH_REG address out of SH space");

            info->sh_reg_writes += nvals;
            /* Wave 18B W18B-NM1 (Item 272): remember the trailing 64-bit pair of any PS user-data
             * write so the draw site can validate a per-draw Set-0 descriptor-table VA update. */
            if (base_reg >= NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 &&
                base_reg < NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + NVMTL_GFX11_MAX_USER_SGPRS * 4u &&
                nvals >= 2u) {
                ps_ud_last_lo = ib[pos + 2u + nvals - 2u];
                ps_ud_last_hi = ib[pos + 2u + nvals - 1u];
                saw_ps_ud = 1;
            }
            for (uint32_t i = 0u; i < nvals; i++) {
                const uint32_t r = base_reg + i * 4u;
                const uint32_t v = ib[pos + 2u + i];
                if (r == NVMTL_R_00B120_SPI_SHADER_PGM_LO_VS_FORBIDDEN)
                    return g2_fail_val(info, (uint32_t)pos, "forbidden legacy VS register 0xB120 written on GFX11");
                if (r == NVMTL_R_00B320_SPI_SHADER_PGM_LO_ES && v != 0u) {
                    if (saw_draw && have_pgm_es && v != prev_pgm_es) info->pipeline_switch_count++;
                    prev_pgm_es = v; have_pgm_es = 1; saw_es_pgm = 1;
                }
                if (r == NVMTL_R_00B020_SPI_SHADER_PGM_LO_PS && v != 0u) {
                    if (saw_draw && have_pgm_ps && v != prev_pgm_ps) info->pipeline_switch_count++;
                    prev_pgm_ps = v; have_pgm_ps = 1; saw_ps_pgm = 1;
                }
            }
            break;
        }

        case NVMTL_GFX11_PKT3_SET_UCONFIG_REG:
        case NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX: {
            if (payload_dw < 2u)
                return g2_fail_val(info, (uint32_t)pos, "SET_UCONFIG_REG needs offset + >=1 value");
            const uint32_t raw_idx = ib[pos + 1u];
            const uint32_t idx_sel = raw_idx >> 28;
            if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG && (raw_idx & 0xFFFF0000u) != 0u)
                return g2_fail_val(info, (uint32_t)pos, "SET_UCONFIG_REG reserved bits set");
            if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX && idx_sel == 0u)
                return g2_fail_val(info, (uint32_t)pos, "SET_UCONFIG_REG_INDEX requires non-zero index selector");
            const uint32_t nvals = payload_dw - 1u;
            const uint32_t base_reg = NVMTL_GFX11_UCONFIG_REG_BASE + ((raw_idx & 0xFFFFu) << 2);
            if (base_reg < NVMTL_GFX11_UCONFIG_REG_BASE || base_reg + nvals * 4u > NVMTL_GFX11_UCONFIG_REG_END)
                return g2_fail_val(info, (uint32_t)pos, "SET_UCONFIG_REG address out of UCONFIG space");

            info->uconfig_reg_writes += nvals;
            for (uint32_t i = 0u; i < nvals; i++) {
                const uint32_t r = base_reg + i * 4u;
                const uint32_t v = ib[pos + 2u + i];
                if (r == NVMTL_R_03098C_GE_VRS_RATE) {
                    if (!saw_draw && v == 0u) info->saw_ge_vrs_rate_1x1 = 1;
                } else if (r == NVMTL_G2_R_031118_SPI_ATTRIBUTE_RING_BASE) {
                    info->saw_attr_ring_base = 1;
                    info->attr_ring_base_val = v;
                } else if (r == NVMTL_G2_R_03111C_SPI_ATTRIBUTE_RING_SIZE) {
                    info->saw_attr_ring_size = 1;
                    info->attr_ring_size_val = v;
                } else if (r == NVMTL_R_030908_VGT_PRIMITIVE_TYPE) {
                    if (v != NVMTL_G2_V_008958_DI_PT_POINTLIST &&
                        v != NVMTL_G2_V_008958_DI_PT_LINELIST &&
                        v != NVMTL_G2_V_008958_DI_PT_LINESTRIP &&
                        v != NVMTL_G2_V_008958_DI_PT_TRILIST &&
                        v != NVMTL_G2_V_008958_DI_PT_TRISTRIP)
                        return g2_fail_val(info, (uint32_t)pos, "VGT_PRIMITIVE_TYPE unsupported topology");
                    saw_vgt_prim = 1;
                    vgt_prim_val = v;
                } else if (r == NVMTL_R_030998_VGT_GS_OUT_PRIM_TYPE) {
                    if (v > NVMTL_S_030998_OUTPRIM_TYPE(NVMTL_G2_V_030998_TRISTRIP))
                        return g2_fail_val(info, (uint32_t)pos, "VGT_GS_OUT_PRIM_TYPE invalid value");
                    saw_outprim = 1;
                    outprim_val = v;
                } else if (r == NVMTL_R_030980_GE_PC_ALLOC) {
                    info->saw_ge_pc_alloc = 1;
                    info->ge_pc_alloc_val = v;
                } else if (r == NVMTL_G2_R_03090C_VGT_INDEX_TYPE) {
                    if (op != NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX || idx_sel != NVMTL_G2_V_7A1_INDEX_TYPE)
                        return g2_fail_val(info, (uint32_t)pos, "VGT_INDEX_TYPE must use SET_UCONFIG_REG_INDEX idx=2");
                    if ((v & 0x3u) > NVMTL_G2_V_03090C_VGT_INDEX_32)
                        return g2_fail_val(info, (uint32_t)pos, "unsupported VGT_INDEX_TYPE value");
                    info->saw_vgt_index_type = 1;
                    info->last_vgt_index_type = v;
                }
            }
            break;
        }

        case NVMTL_GFX11_PKT3_NUM_INSTANCES:
            if (payload_dw != 1u || ib[pos + 1u] == 0u)
                return g2_fail_val(info, (uint32_t)pos, "NUM_INSTANCES must be 1 non-zero dword");
            saw_num_inst = 1;
            break;

        case NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO:
        case NVMTL_G2_PKT3_DRAW_INDEX_2: {
            if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) {
                if (payload_dw != 2u || ib[pos + 1u] == 0u ||
                    (ib[pos + 2u] & 0x3u) != NVMTL_G2_V_0287F0_DI_SRC_SEL_AUTO_INDEX)
                    return g2_fail_val(info, (uint32_t)pos, "malformed PKT3_DRAW_INDEX_AUTO");
                info->draw_auto_count++;
            } else {
                if (payload_dw != 5u)
                    return g2_fail_val(info, (uint32_t)pos, "PKT3_DRAW_INDEX_2 must have 5 payload dwords");
                if (!info->saw_vgt_index_type)
                    return g2_fail_val(info, (uint32_t)pos, "PKT3_DRAW_INDEX_2 emitted without preceding VGT_INDEX_TYPE");
                const uint32_t max_sz = ib[pos + 1u];
                const uint64_t ibo_va = (uint64_t)ib[pos + 2u] | ((uint64_t)ib[pos + 3u] << 32);
                const uint32_t idx_cnt = ib[pos + 4u];
                const uint32_t init = ib[pos + 5u];
                const uint32_t align = (info->last_vgt_index_type == NVMTL_G2_V_03090C_VGT_INDEX_32) ? 4u : 2u;
                if (idx_cnt == 0u || max_sz < idx_cnt || !g2_is_valid_va(ibo_va, align) ||
                    (init & 0x3u) != NVMTL_G2_V_0287F0_DI_SRC_SEL_DMA)
                    return g2_fail_val(info, (uint32_t)pos, "malformed PKT3_DRAW_INDEX_2 payload or IBO VA");
                info->draw_indexed_count++;
            }

            if (!info->saw_vrs_override_1x1 || !info->saw_ge_vrs_rate_1x1)
                return g2_fail_val(info, (uint32_t)pos, "missing GFX11 1x1 VRS cold-state reset before draw");
            /* Wave 18B W18B-NM1 (Item 272): the PS user-data write must resolve to a non-zero
             * trailing SGPR pair. Wave 18B integration (Item 272): the raw IB cannot distinguish
             * a textured PS's trailing Set-0 table pair from a non-textured PS's trailing buffer
             * BDA (valid at 4B alignment), so 64B table alignment is enforced with full metadata
             * in nvmtl_g2_classify_pass() and nvmtl_g2_emit_pass_ex(); a zero pair is invalid for
             * both a buffer BDA and a Set-0 table VA and stays fail-closed here. */
            if (saw_ps_ud && ps_ud_last_lo == 0u && ps_ud_last_hi == 0u)
                return g2_fail_val(info, (uint32_t)pos, "PS Set-0 descriptor table VA is zero");
            if (sample_locs_bits != 0xF)
                return g2_fail_val(info, (uint32_t)pos, "missing GFX11 1x sample-loc reset before draw");
            if (msaa_state_sc != 0u && msaa_state_sc != 1u)
                return g2_fail_val(info, (uint32_t)pos, "inconsistent GFX11 1x MSAA state vs sample locations");
            for (uint32_t m = 0u; m < NVMTL_G2_MAX_COLOR_TARGETS; m++) {
                if ((info->cb_base_mask & (1u << m)) != 0u &&
                    (cb_attrib_val[m] & 0x3u) != 0u)
                    return g2_fail_val(info, (uint32_t)pos,
                                       "GFX11 4x MSAA CB_COLORi_ATTRIB.NUM_FRAGMENTS != 0 unsupported; G2 requires 1x");
            }
            if ((info->db_z_info_val & NVMTL_G2_S_028040_NUM_SAMPLES(0x3u)) != 0u)
                return g2_fail_val(info, (uint32_t)pos,
                                   "GFX11 4x MSAA DB_Z_INFO.NUM_SAMPLES != 0 unsupported; G2 requires 1x");
            info->saw_msaa_1x_state = 1;
            info->sample_count = 1u;
            /* Wave 10 W10-NM1: every draw must have a complete viewport/scissor state (possibly inherited). */
            if (vp_seen != 0xFFu)
                return g2_fail_val(info, (uint32_t)pos, "draw emitted before complete viewport transform setup");
            if (!have_win_tl || !have_win_br)
                return g2_fail_val(info, (uint32_t)pos, "draw emitted before window scissor setup");
            {
                const uint32_t tl_x = win_tl & 0xFFFFu;
                const uint32_t tl_y = (win_tl >> 16) & 0x7FFFu;
                const uint32_t br_x = win_br & 0xFFFFu;
                const uint32_t br_y = (win_br >> 16) & 0xFFFFu;
                if ((win_tl & (1u << 31)) == 0u || br_x <= tl_x || br_y <= tl_y)
                    return g2_fail_val(info, (uint32_t)pos, "invalid/empty window scissor before draw");
            }
            (void)vp_xscale; (void)vp_yscale; (void)vp_zscale;
            info->draw_packet_count++;
            if (!saw_vgt_prim || !saw_num_inst || !saw_es_pgm || !saw_ps_pgm || !saw_vgt_stages_ngg || !saw_ps_w32)
                return g2_fail_val(info, (uint32_t)pos, "draw emitted before complete NGG-VS/PS/topology setup");
            if (!saw_outprim)
                return g2_fail_val(info, (uint32_t)pos, "draw emitted without VGT_GS_OUT_PRIM_TYPE");
            {
                /* VGT_GS_OUT_PRIM_TYPE must match the topology class (radv_cmd_buffer.c:257-259). */
                const uint32_t exp_out = (vgt_prim_val == NVMTL_G2_V_008958_DI_PT_POINTLIST)
                                             ? NVMTL_G2_V_030998_POINTLIST
                                             : ((vgt_prim_val == NVMTL_G2_V_008958_DI_PT_LINELIST ||
                                                 vgt_prim_val == NVMTL_G2_V_008958_DI_PT_LINESTRIP)
                                                    ? NVMTL_G2_V_030998_LINESTRIP
                                                    : NVMTL_G2_V_030998_TRISTRIP);
                if (outprim_val != exp_out)
                    return g2_fail_val(info, (uint32_t)pos, "VGT_GS_OUT_PRIM_TYPE disagrees with VGT_PRIMITIVE_TYPE");
            }
            if (!info->saw_spi_ps_input)
                return g2_fail_val(info, (uint32_t)pos, "draw emitted without SPI_PS_INPUT_ENA/ADDR");
            if (saw_vs_param_export && (!info->saw_attr_ring_base || info->attr_ring_base_val == 0u ||
                                        !info->saw_attr_ring_size || info->attr_ring_size_val == 0u))
                return g2_fail_val(info, (uint32_t)pos, "VS exports varyings without non-zero 48-bit SPI_ATTRIBUTE_RING_BASE/SIZE");

            /* CB_TARGET_MASK / CB_SHADER_MASK parity check */
            if (!saw_cb_target_mask || !saw_cb_shader_mask)
                return g2_fail_val(info, (uint32_t)pos, "missing CB_TARGET_MASK or CB_SHADER_MASK before draw");
            for (uint32_t m = 0u; m < NVMTL_G2_MAX_COLOR_TARGETS; m++) {
                const uint32_t t_nib = (info->cb_target_mask_val >> (m * 4u)) & 0xFu;
                const uint32_t s_nib = (info->cb_shader_mask_val >> (m * 4u)) & 0xFu;
                if (t_nib != 0u) {
                    if (s_nib == 0u)
                        return g2_fail_val(info, (uint32_t)pos, "CB_TARGET_MASK/CB_SHADER_MASK parity mismatch");
                    if (((active_cb_info_mask >> m) & 1u) == 0u || ((info->cb_base_mask >> m) & 1u) == 0u)
                        return g2_fail_val(info, (uint32_t)pos, "active CB_TARGET_MASK slot missing CB_COLORi_BASE/INFO");
                }
            }

            /* Depth/Stencil consistency check */
            const int z_en = (info->db_depth_control_val & (NVMTL_G2_S_028800_Z_ENABLE(1u) |
                                                            NVMTL_G2_S_028800_Z_WRITE_ENABLE(1u))) != 0u;
            const int s_en = (info->db_depth_control_val & NVMTL_G2_S_028800_STENCIL_ENABLE(1u)) != 0u;
            if (z_en) {
                if ((info->db_z_info_val & 0x3u) == NVMTL_G2_V_028040_Z_INVALID || !saw_db_z_base_lo)
                    return g2_fail_val(info, (uint32_t)pos, "depth enabled without valid DB_Z_INFO / DB_Z_BASE");
                if ((info->db_z_info_val & NVMTL_G2_S_028040_ITERATE_256(1u)) == 0u)
                    return g2_fail_val(info, (uint32_t)pos, "GFX11 DB_Z_INFO missing ITERATE_256=1");
            }
            if ((info->db_z_info_val & 0x3u) != NVMTL_G2_V_028040_Z_INVALID) {
                if ((info->db_z_info_val & NVMTL_G2_S_028040_SW_MODE(0x1Fu)) == 0u)
                    return g2_fail_val(info, (uint32_t)pos,
                                       "GFX11 DB_Z_INFO SW_MODE=0 (SW_LINEAR) unsupported; require 64KB_Z_X (24)");
                if ((db_z_base_lo_val & 0xFFu) != 0u)
                    return g2_fail_val(info, (uint32_t)pos,
                                       "GFX11 DB_Z_READ/WRITE_BASE not 64 KiB aligned (SW_64KB_Z_X)");
            }
            if (s_en && (info->db_stencil_info_val & 0x1u) == NVMTL_G2_V_028044_STENCIL_INVALID)
                return g2_fail_val(info, (uint32_t)pos, "stencil enabled without valid DB_STENCIL_INFO");
            if ((info->db_stencil_info_val & 0x1u) != NVMTL_G2_V_028044_STENCIL_INVALID &&
                (info->db_stencil_info_val & NVMTL_G2_S_028044_SW_MODE(0x1Fu)) == 0u)
                return g2_fail_val(info, (uint32_t)pos,
                                   "GFX11 DB_STENCIL_INFO SW_MODE=0 (SW_LINEAR) unsupported; require 64KB_Z_X (24)");

            saw_draw = 1;
            saw_num_inst = 0;
            saw_eop_after_last_draw = 0;
            saw_acq_after_eop = 0;
            saw_fence_after_last_draw = 0;
            break;
        }

        case NVMTL_GFX11_PKT3_EVENT_WRITE: {
            if (payload_dw != 1u && payload_dw != 3u)
                return g2_fail_val(info, (uint32_t)pos, "EVENT_WRITE invalid payload length");
            const uint32_t ev = ib[pos + 1u] & 0x3Fu;
            if (saw_draw && ev == NVMTL_G2_V_028A90_VGT_FLUSH)
                info->saw_vgt_flush = 1;
            break;
        }

        case NVMTL_GFX11_PKT3_RELEASE_MEM: {
            if (payload_dw != 7u)
                return g2_fail_val(info, (uint32_t)pos, "RELEASE_MEM must have 7 payload dwords");
            const uint32_t w1 = ib[pos + 1u];
            const uint32_t w2 = ib[pos + 2u];
            const uint32_t ev = w1 & 0x3Fu;
            const uint32_t ev_idx = (w1 >> 8) & 0xFu;
            const int pws_en = ((w1 & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) != 0u);
            const uint32_t data_sel = (w2 >> 29) & 0x7u;
            if (pws_en && (data_sel != 0u || w2 != 0u))
                return g2_fail_val(info, (uint32_t)pos,
                                   "RELEASE_MEM must never combine PWS_ENABLE=1 with non-zero DST/INT/DATA_SEL");
            if (saw_draw && ev_idx == NVMTL_GFX11_V_491_END_OF_PIPE) {
                if (pws_en) {
                    const int gl2_wb = ((w1 & NVMTL_GFX11_S_491_GL2_WB(1u)) != 0u);
                    const int gl2_inv = ((w1 & NVMTL_GFX11_S_491_GL2_INV(1u)) != 0u);
                    if (ev == NVMTL_G2_V_028A90_CACHE_FLUSH_AND_INV_TS ||
                        ev == NVMTL_G2_V_028A90_FLUSH_AND_INV_DB_DATA_TS) {
                        info->saw_db_flush_ts = 1;
                    }
                    if ((ev == NVMTL_G2_V_028A90_CACHE_FLUSH_AND_INV_TS ||
                         ev == NVMTL_G2_V_028A90_FLUSH_AND_INV_DB_DATA_TS ||
                         ev == NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_DATA_TS) &&
                        gl2_wb && gl2_inv) {
                        info->saw_eop_release = 1;
                        saw_eop_after_last_draw = 1;
                    }
                } else if (data_sel == NVMTL_G2_V_492_DATA_64BIT &&
                           (ev == NVMTL_G2_V_028A90_BOTTOM_OF_PIPE_TS ||
                            ev == NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_DATA_TS)) {
                    if (!saw_acq_after_eop)
                        return g2_fail_val(info, (uint32_t)pos,
                                           "non-PWS 64-bit fence RELEASE_MEM must follow PWS flush RELEASE_MEM + PWS ACQUIRE_MEM");
                    const uint64_t fva = (uint64_t)ib[pos + 3u] | ((uint64_t)ib[pos + 4u] << 32);
                    if (!g2_is_valid_va(fva, NVMTL_G2_FENCE_ALIGN))
                        return g2_fail_val(info, (uint32_t)pos, "RELEASE_MEM fence VA invalid or unaligned");
                    info->saw_eop_fence_write = 1;
                    saw_fence_after_last_draw = 1;
                }
            }
            break;
        }

        case NVMTL_GFX11_PKT3_ACQUIRE_MEM: {
            if (payload_dw != 7u)
                return g2_fail_val(info, (uint32_t)pos, "ACQUIRE_MEM must have 7 payload dwords");
            const uint32_t w1 = ib[pos + 1u];
            const uint32_t w6 = ib[pos + 6u];
            const int is_pws = ((w1 & NVMTL_GFX11_S_581B_PWS_ENA2(1u)) != 0u) &&
                               ((w6 & NVMTL_GFX11_S_586B_PWS_ENA(1u)) != 0u);
            if (saw_eop_after_last_draw && is_pws) {
                info->saw_eop_acquire = 1;
                saw_acq_after_eop = 1;
            }
            break;
        }

        default:
            return g2_fail_val(info, (uint32_t)pos, "unsupported PM4 opcode in G2 render IB");
        }

        pos += 1u + (size_t)payload_dw;
    }

    info->saw_sample_locs_reset = (sample_locs_bits == 0xF) ? 1 : 0;
    info->saw_eop_after_last_draw = saw_eop_after_last_draw;
    info->saw_acq_after_last_draw = saw_acq_after_eop;
    info->saw_fence_after_last_draw = saw_fence_after_last_draw;

    if (require_context_control && !info->saw_context_control)
        return g2_fail_val(info, 0u, "missing PKT3_CONTEXT_CONTROL");
    if (!info->saw_spi_tmpring_size)
        return g2_fail_val(info, 0u, "missing SPI_TMPRING_SIZE preamble reset");
    if (!saw_draw)
        return g2_fail_val(info, 0u, "IB contains no draw packets");
    if (!info->saw_vgt_flush || !saw_eop_after_last_draw || !saw_acq_after_eop)
        return g2_fail_val(info, (uint32_t)ndw, "missing post-draw VGT_FLUSH + EOP RELEASE_MEM + ACQUIRE_MEM fence");
    if ((info->db_z_info_val & 0x3u) != NVMTL_G2_V_028040_Z_INVALID && !info->saw_db_flush_ts)
        return g2_fail_val(info, (uint32_t)ndw, "DB active pass missing GFX11 CACHE_FLUSH_AND_INV_TS");
    if (require_fence && !saw_fence_after_last_draw)
        return g2_fail_val(info, (uint32_t)ndw, "required 64-bit EOP fence write missing");

    return NVMTL_G2_OK;
}

/* ---- Wave 15 W15-NM1: Strict Same-CB Multi-Pass G2 Unified-IB Validator ----------------------------------------- */

static nvmtl_g2_status_t g2_mp_fail_val(nvmtl_g2_multipass_validate_info *info, const char *reason)
{
    info->error_reason = reason;
    return NVMTL_G2_ERR_VALIDATE;
}

/* Wave 18B W18B-NM1 (Item 272): total CONTEXT_CONTROL segments in a multi-pass IB = G2 passes +
 * per-pass G0 color-clear prefixes (bounded at NVMTL_G2_MAX_CLEAR_PREFIXES_PER_PASS per pass). */
#define G2_MP_MAX_SEGMENTS \
    (NVMTL_G2_MAX_MULTIPASS_PASSES * (1u + NVMTL_G2_MAX_CLEAR_PREFIXES_PER_PASS))

/* Wave 18B W18B-NM1 (Item 272): every G2 pass preamble unconditionally emits an SPI_TMPRING_SIZE
 * reset; G0 color-clear prefixes never do. Used to prevent a malformed G2 pass segment from being
 * reclassified as a color-clear prefix segment. */
static int g2_segment_has_spi_tmpring_size(const uint32_t *ib, size_t ndw)
{
    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload_dw = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (payload_dw > ndw - pos - 1u) return 0;
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG && payload_dw >= 2u) {
            const uint32_t raw_idx = ib[pos + 1u];
            const uint32_t nvals = payload_dw - 1u;
            const uint32_t base_reg = NVMTL_GFX11_CONTEXT_REG_BASE + ((raw_idx & 0xFFFFu) << 2);
            for (uint32_t i = 0u; i < nvals; i++) {
                if (base_reg + i * 4u == NVMTL_G2_R_0286E8_SPI_TMPRING_SIZE) return 1;
            }
        }
        pos += 1u + (size_t)payload_dw;
    }
    return 0;
}

nvmtl_g2_status_t nvmtl_g2_validate_multipass_ib(const uint32_t *ib, size_t ndw,
                                                 uint32_t expected_passes,
                                                 int expect_fence,
                                                 nvmtl_g2_multipass_validate_info *info_out)
{
    nvmtl_g2_multipass_validate_info local_info;
    nvmtl_g2_multipass_validate_info *info = info_out ? info_out : &local_info;
    memset(info, 0, sizeof *info);
    if (!ib || ndw == 0u)
        return g2_mp_fail_val(info, "empty or null multi-pass IB");
    if (expected_passes < 2u || expected_passes > NVMTL_G2_MAX_MULTIPASS_PASSES)
        return g2_mp_fail_val(info, "multi-pass expects 2..16 G2 passes");

    const uint32_t interpass_inv_mask = NVMTL_GFX11_S_587_GLV_INV(1u) |
                                        NVMTL_GFX11_S_587_GL1_INV(1u) |
                                        NVMTL_GFX11_S_587_GL2_INV(1u);

    size_t ctx_off[G2_MP_MAX_SEGMENTS];
    uint32_t seg_barrier_acq[G2_MP_MAX_SEGMENTS];
    uint32_t seg_db_cold_reset[G2_MP_MAX_SEGMENTS];
    memset(ctx_off, 0, sizeof ctx_off);
    memset(seg_barrier_acq, 0, sizeof seg_barrier_acq);
    memset(seg_db_cold_reset, 0, sizeof seg_db_cold_reset);
    uint32_t n_ctx = 0u;
    int32_t cur_seg = -1;            /* segment index currently being walked */
    size_t last_draw_off = 0u;
    int saw_draw = 0;
    uint32_t fence_count = 0u;
    size_t fence_off = 0u;
    /* Wave 18B W18B-NM1 (Item 272): GFX11 sample-location invariant at every draw (including G0
     * color-clear prefix draws). Wave 18C W18C-NM2 (Item 273): accept the two-value 1x whitelist
     * {0x00000000 (CENTER), 0x00020000 (SAMPLE)}; the cold-state preamble still resets to 0x00020000. */
    int saw_baryc_write = 0;
    uint32_t cur_baryc_cntl = 0u;

    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        if ((hdr >> 30) != NVMTL_GFX11_PKT3_TYPE3)
            return g2_mp_fail_val(info, "non-Type3 PM4 packet in multi-pass IB");
        if ((hdr & NVMTL_GFX11_PKT3_SHADER_TYPE_COMPUTE) != 0u)
            return g2_mp_fail_val(info, "compute SHADER_TYPE packet forbidden in multi-pass IB");
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload_dw = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (payload_dw > ndw - pos - 1u)
            return g2_mp_fail_val(info, "truncated PM4 packet in multi-pass IB");

        if (op == NVMTL_GFX11_PKT3_DISPATCH_DIRECT || op == NVMTL_GFX11_PKT3_DISPATCH_INDIRECT ||
            op == NVMTL_GFX11_PKT3_SET_SH_REG_INDEX)
            return g2_mp_fail_val(info, "compute opcode forbidden in graphics multi-pass IB");

        if (op == NVMTL_GFX11_PKT3_NOP) {
            if (hdr == NVMTL_PM4_VERIFIED_CLEAR_NOP) info->tail_nop_count++;
        } else if (op == NVMTL_GFX11_PKT3_CONTEXT_CONTROL) {
            if (payload_dw != 2u)
                return g2_mp_fail_val(info, "CONTEXT_CONTROL must have 2 payload dwords");
            if (n_ctx >= G2_MP_MAX_SEGMENTS)
                return g2_mp_fail_val(info, "too many pass/clear preambles in multi-pass IB");
            ctx_off[n_ctx++] = pos;
            cur_seg = (int32_t)(n_ctx - 1u);
        } else if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO || op == NVMTL_G2_PKT3_DRAW_INDEX_2) {
            if (cur_seg < 0)
                return g2_mp_fail_val(info, "draw before first PKT3_CONTEXT_CONTROL pass preamble");
            if (fence_count > 0u)
                return g2_mp_fail_val(info, "draw emitted after the final 64-bit EOP fence RELEASE_MEM");
            if (!saw_baryc_write || !nvmtl_gfx11_spi_baryc_valid_1x_raw(cur_baryc_cntl))
                return g2_mp_fail_val(info, "SPI_BARYC_CNTL not in {0x00000000, 0x00020000} (GFX11 1x invariant)");
            saw_draw = 1;
            last_draw_off = pos;
            info->draw_count++;
            /* Inter-pass barrier markers must trail the LAST draw of this pass segment. */
            seg_barrier_acq[cur_seg] = 0u;
            seg_db_cold_reset[cur_seg] = 0u;
        } else if (op == NVMTL_GFX11_PKT3_RELEASE_MEM) {
            if (payload_dw != 7u)
                return g2_mp_fail_val(info, "RELEASE_MEM must have 7 payload dwords");
            const uint32_t w1 = ib[pos + 1u];
            const uint32_t w2 = ib[pos + 2u];
            const int pws_en = ((w1 & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) != 0u);
            if (pws_en) {
                info->pws_release_count++;
                if (w2 != 0u || ib[pos + 3u] != 0u || ib[pos + 4u] != 0u ||
                    ib[pos + 5u] != 0u || ib[pos + 6u] != 0u || ib[pos + 7u] != 0u)
                    return g2_mp_fail_val(info, "PWS RELEASE_MEM must keep w2..w7 == 0 (never merged with fence)");
            } else if (((w2 >> 29) & 0x7u) == NVMTL_G2_V_492_DATA_64BIT) {
                if (fence_count > 0u)
                    return g2_mp_fail_val(info, "more than one 64-bit EOP fence RELEASE_MEM in multi-pass IB");
                fence_count++;
                fence_off = pos;
            }
        } else if (op == NVMTL_GFX11_PKT3_ACQUIRE_MEM) {
            if (payload_dw != 7u)
                return g2_mp_fail_val(info, "ACQUIRE_MEM must have 7 payload dwords");
            const uint32_t w1 = ib[pos + 1u];
            const uint32_t w6 = ib[pos + 6u];
            const uint32_t gcr = ib[pos + 7u];
            const int is_pws = ((w1 & NVMTL_GFX11_S_581B_PWS_ENA2(1u)) != 0u) &&
                               ((w6 & NVMTL_GFX11_S_586B_PWS_ENA(1u)) != 0u);
            if (is_pws) {
                info->pws_acquire_count++;
                if (saw_draw && cur_seg >= 0 &&
                    (gcr & interpass_inv_mask) == interpass_inv_mask)
                    seg_barrier_acq[cur_seg] = 1u;
            }
        } else if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) {
            if (payload_dw < 2u)
                return g2_mp_fail_val(info, "short SET_CONTEXT_REG packet in multi-pass IB");
            const uint32_t raw_idx = ib[pos + 1u];
            const uint32_t nvals = payload_dw - 1u;
            const uint32_t base_reg = NVMTL_GFX11_CONTEXT_REG_BASE + ((raw_idx & 0xFFFFu) << 2);
            for (uint32_t i = 0u; i < nvals; i++) {
                const uint32_t r = base_reg + i * 4u;
                const uint32_t v = ib[pos + 2u + i];
                int is_cb_attrib = 0;
                for (uint32_t m = 0u; m < NVMTL_G2_MAX_COLOR_TARGETS; m++) {
                    if (r == NVMTL_G2_CB_COLOR_ATTRIB(m)) { is_cb_attrib = 1; break; }
                }
                if (is_cb_attrib) {
                    /* 1x-only invariant on EVERY pass: NUM_FRAGMENTS (bits [1:0]) must stay 0. */
                    if ((v & 0x3u) != 0u)
                        return g2_mp_fail_val(info, "1x-only invariant: CB_COLORi_ATTRIB.NUM_FRAGMENTS != 0");
                } else if (r == NVMTL_R_028BE0_PA_SC_AA_CONFIG) {
                    if (v == NVMTL_EXT_PA_SC_AA_CONFIG_4X)
                        return g2_mp_fail_val(info, "1x-only invariant: PA_SC_AA_CONFIG 4x MSAA in multi-pass IB");
                } else if (r == NVMTL_R_0283D0_PA_SC_VRS_OVERRIDE_CNTL && v == 0u) {
                    info->vrs_reset_count++;
                } else if (r == NVMTL_R_0286E0_SPI_BARYC_CNTL) {
                    saw_baryc_write = 1;
                    cur_baryc_cntl = v;
                } else if (r == NVMTL_R_028800_DB_DEPTH_CONTROL && v == 0u) {
                    info->db_reset_count++;
                    if (saw_draw && cur_seg >= 0) seg_db_cold_reset[cur_seg] = 1u;
                }
            }
        } else if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG ||
                   op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX) {
            if (payload_dw < 2u)
                return g2_mp_fail_val(info, "short SET_UCONFIG_REG packet in multi-pass IB");
            const uint32_t raw_idx = ib[pos + 1u];
            const uint32_t nvals = payload_dw - 1u;
            const uint32_t base_reg = NVMTL_GFX11_UCONFIG_REG_BASE + ((raw_idx & 0xFFFFu) << 2);
            for (uint32_t i = 0u; i < nvals; i++) {
                const uint32_t r = base_reg + i * 4u;
                const uint32_t v = ib[pos + 2u + i];
                if (r == NVMTL_R_03098C_GE_VRS_RATE && v == 0u) info->vrs_reset_count++;
            }
        }
        pos += 1u + (size_t)payload_dw;
    }

    if (ctx_off[0] != 0u)
        return g2_mp_fail_val(info, "first multi-pass pass must begin with PKT3_CONTEXT_CONTROL at offset 0");

    /* Wave 18B W18B-NM1 (Item 272): classify every CONTEXT_CONTROL-delimited segment. A segment is
     * either a G2 pass segment (validated by the core G2 validator) or a G0 color-clear prefix
     * segment (validated strictly by the G0 render validator). Each G2 pass may be preceded by
     * 0..NVMTL_G2_MAX_CLEAR_PREFIXES_PER_PASS clear prefixes; only G2 pass segments count against
     * expected_passes, while every preamble (G2 + clear) is still bounded by G2_MP_MAX_SEGMENTS. */
    uint32_t pass_ctx_idx[NVMTL_G2_MAX_MULTIPASS_PASSES];
    uint32_t pass_count = 0u;
    uint32_t clear_count = 0u;
    uint32_t clear_run = 0u;
    for (uint32_t k = 0u; k < n_ctx; k++) {
        const size_t start = ctx_off[k];
        const size_t end = (k + 1u < n_ctx) ? ctx_off[k + 1u] : ndw;
        if (end <= start)
            return g2_mp_fail_val(info, "empty multi-pass pass segment");
        nvmtl_g2_validate_info_t sub;
        memset(&sub, 0, sizeof sub);
        if (nvmtl_g2_validate_ib_ex(ib + start, end - start, 0, 1, &sub) == NVMTL_G2_OK) {
            if (sub.draw_packet_count == 0u)
                return g2_mp_fail_val(info, "multi-pass pass segment contains zero draws");
            if (pass_count >= expected_passes)
                return g2_mp_fail_val(info, "multi-pass G2 pass preamble count != expected_passes");
            pass_ctx_idx[pass_count++] = k;
            clear_run = 0u;
            continue;
        }
        /* Not a valid G2 pass segment: it must be a G0 color-clear prefix segment. Reject
         * fail-closed if the segment carries G2-only state (SPI_TMPRING_SIZE) so a malformed G2
         * pass can never be reclassified as a clear prefix. */
        if (g2_segment_has_spi_tmpring_size(ib + start, end - start))
            return g2_mp_fail_val(info, sub.error_reason ? sub.error_reason
                                                          : "pass segment rejected by core G2 validator");
        nvmtl_gfx11_validate_info g0info;
        if (nvmtl_pm4_gfx11_render_validate_ib(ib + start, end - start, &g0info) != NVMTL_GFX11_RENDER_OK)
            return g2_mp_fail_val(info, g0info.error_reason ? g0info.error_reason
                                                             : "malformed color-clear prefix segment");
        if (g0info.draw_count != 1u || !g0info.saw_context_control)
            return g2_mp_fail_val(info, "color-clear prefix segment must contain exactly one clear draw");
        clear_count++;
        clear_run++;
        if (clear_run > NVMTL_G2_MAX_CLEAR_PREFIXES_PER_PASS)
            return g2_mp_fail_val(info, "too many color-clear prefix segments before a G2 pass");
    }

    info->pass_count = pass_count;
    info->clear_prefix_count = clear_count;
    if (clear_run != 0u)
        return g2_mp_fail_val(info, "multi-pass IB ends with a color-clear prefix without a following G2 pass");
    if (pass_count != expected_passes)
        return g2_mp_fail_val(info, "multi-pass G2 pass preamble count != expected_passes");
    if (info->draw_count == 0u)
        return g2_mp_fail_val(info, "multi-pass IB contains zero draws");

    /* Between G2 pass k and pass k+1 the coordinator must have emitted the inter-pass barrier:
     * PWS ACQUIRE_MEM with full GLV/GL1/GL2 invalidation and DB_DEPTH_CONTROL=0 cold reset.
     * The barrier trails the G2 pass's last draw, so it is tracked on the G2 pass segment index. */
    for (uint32_t k = 0u; k < pass_count; k++) {
        if (k + 1u < pass_count) {
            const uint32_t seg = pass_ctx_idx[k];
            if (seg_barrier_acq[seg] == 0u)
                return g2_mp_fail_val(info, "missing inter-pass PWS ACQUIRE_MEM TCP/GL1/GL2 invalidation");
            if (seg_db_cold_reset[seg] == 0u)
                return g2_mp_fail_val(info, "missing inter-pass DB_DEPTH_CONTROL=0 cold-state reset");
            info->interpass_barrier_count++;
        }
    }

    info->eop_fence_count = fence_count;
    if (expect_fence) {
        if (fence_count != 1u)
            return g2_mp_fail_val(info, "expected exactly 1 separate 64-bit EOP fence RELEASE_MEM");
        if (fence_off <= last_draw_off)
            return g2_mp_fail_val(info, "multi-pass EOP fence RELEASE_MEM must trail the final draw");
    } else if (fence_count != 0u) {
        return g2_mp_fail_val(info, "unexpected 64-bit EOP fence RELEASE_MEM when fence_va == 0");
    }

    return NVMTL_G2_OK;
}

/* ---- Software 3D Depth-Tested MRT Golden Rasterizer -------------------------------------------------------------- */

static float g2_clamp01(float x)
{
    if (x < 0.0f) return 0.0f;
    if (x > 1.0f) return 1.0f;
    return x;
}

static uint8_t g2_f32_to_u8(float x)
{
    const float c = g2_clamp01(x) * 255.0f + 0.5f;
    if (c <= 0.0f) return 0u;
    if (c >= 255.0f) return 255u;
    return (uint8_t)c;
}

static int g2_eval_compare_f32(nvmtl_g2_compare_op_t op, float src, float dst)
{
    switch (op) {
    case NVMTL_G2_CMP_NEVER:    return 0;
    case NVMTL_G2_CMP_LESS:     return src < dst;
    case NVMTL_G2_CMP_EQUAL:    return src == dst;
    case NVMTL_G2_CMP_LEQUAL:   return src <= dst;
    case NVMTL_G2_CMP_GREATER:  return src > dst;
    case NVMTL_G2_CMP_NOTEQUAL: return src != dst;
    case NVMTL_G2_CMP_GEQUAL:   return src >= dst;
    case NVMTL_G2_CMP_ALWAYS:   return 1;
    }
    return 0;
}

static int g2_eval_compare_u8(nvmtl_g2_compare_op_t op, uint8_t ref, uint8_t buf)
{
    switch (op) {
    case NVMTL_G2_CMP_NEVER:    return 0;
    case NVMTL_G2_CMP_LESS:     return ref < buf;
    case NVMTL_G2_CMP_EQUAL:    return ref == buf;
    case NVMTL_G2_CMP_LEQUAL:   return ref <= buf;
    case NVMTL_G2_CMP_GREATER:  return ref > buf;
    case NVMTL_G2_CMP_NOTEQUAL: return ref != buf;
    case NVMTL_G2_CMP_GEQUAL:   return ref >= buf;
    case NVMTL_G2_CMP_ALWAYS:   return 1;
    }
    return 0;
}

static uint8_t g2_apply_stencil_op(nvmtl_g2_stencil_op_t op, uint8_t cur, uint8_t ref)
{
    switch (op) {
    case NVMTL_G2_STENCIL_OP_KEEP:       return cur;
    case NVMTL_G2_STENCIL_OP_ZERO:       return 0u;
    case NVMTL_G2_STENCIL_OP_REPLACE:    return ref;
    case NVMTL_G2_STENCIL_OP_INCR_CLAMP: return (cur < 255u) ? (uint8_t)(cur + 1u) : 255u;
    case NVMTL_G2_STENCIL_OP_DECR_CLAMP: return (cur > 0u) ? (uint8_t)(cur - 1u) : 0u;
    case NVMTL_G2_STENCIL_OP_INVERT:     return (uint8_t)(~cur);
    case NVMTL_G2_STENCIL_OP_INCR_WRAP:  return (uint8_t)(cur + 1u);
    case NVMTL_G2_STENCIL_OP_DECR_WRAP:  return (uint8_t)(cur - 1u);
    }
    return cur;
}

static void g2_blend_pixel(nvmtl_g2_blend_mode_t mode, const float src[4], uint8_t dst[4])
{
    const float dr = (float)dst[0] / 255.0f;
    const float dg = (float)dst[1] / 255.0f;
    const float db = (float)dst[2] / 255.0f;
    const float da = (float)dst[3] / 255.0f;
    const float sr = g2_clamp01(src[0]);
    const float sg = g2_clamp01(src[1]);
    const float sb = g2_clamp01(src[2]);
    const float sa = g2_clamp01(src[3]);
    float out[4];

    switch (mode) {
    case NVMTL_G2_BLEND_PREMUL_SRCOVER:
        out[0] = sr + dr * (1.0f - sa);
        out[1] = sg + dg * (1.0f - sa);
        out[2] = sb + db * (1.0f - sa);
        out[3] = sa + da * (1.0f - sa);
        break;
    case NVMTL_G2_BLEND_SRC_ALPHA_OVER:
        out[0] = sr * sa + dr * (1.0f - sa);
        out[1] = sg * sa + dg * (1.0f - sa);
        out[2] = sb * sa + db * (1.0f - sa);
        out[3] = sa + da * (1.0f - sa);
        break;
    case NVMTL_G2_BLEND_ADDITIVE:
        out[0] = sr + dr;
        out[1] = sg + dg;
        out[2] = sb + db;
        out[3] = sa + da;
        break;
    case NVMTL_G2_BLEND_OPAQUE:
    default:
        out[0] = sr;
        out[1] = sg;
        out[2] = sb;
        out[3] = sa;
        break;
    }

    dst[0] = g2_f32_to_u8(out[0]);
    dst[1] = g2_f32_to_u8(out[1]);
    dst[2] = g2_f32_to_u8(out[2]);
    dst[3] = g2_f32_to_u8(out[3]);
}

static float g2_edge_fn(float ax, float ay, float bx, float by, float px, float py)
{
    return (bx - ax) * (py - ay) - (by - ay) * (px - ax);
}

nvmtl_g2_status_t nvmtl_g2_sw_render_scene(const nvmtl_g2_sw_scene_t *scene,
                                           uint8_t *rt0_rgba8,
                                           uint8_t *rt1_rgba8,
                                           float *depth_f32,
                                           uint8_t *stencil_u8)
{
    if (!scene || !rt0_rgba8 || scene->width == 0u || scene->height == 0u)
        return NVMTL_G2_ERR_ARG;
    if (scene->mesh_count > 0u && !scene->meshes)
        return NVMTL_G2_ERR_ARG;
    if ((scene->depth_stencil.depth_test_enable || scene->depth_stencil.depth_write_enable) && !depth_f32)
        return NVMTL_G2_ERR_ARG;
    if (scene->depth_stencil.stencil_test_enable && !stencil_u8)
        return NVMTL_G2_ERR_ARG;

    const uint32_t w = scene->width;
    const uint32_t h = scene->height;
    const uint32_t sc_x0 = scene->has_scissor ? scene->scissor.x : 0u;
    const uint32_t sc_y0 = scene->has_scissor ? scene->scissor.y : 0u;
    const uint32_t sc_x1 = scene->has_scissor ? (scene->scissor.x + scene->scissor.width) : w;
    const uint32_t sc_y1 = scene->has_scissor ? (scene->scissor.y + scene->scissor.height) : h;
    if (sc_x0 >= sc_x1 || sc_y0 >= sc_y1 || sc_x1 > w || sc_y1 > h)
        return NVMTL_G2_ERR_ARG;

    for (uint32_t mi = 0u; mi < scene->mesh_count; mi++) {
        const nvmtl_g2_sw_mesh_t *m = &scene->meshes[mi];
        if (!m->vertices || m->vertex_count == 0u) return NVMTL_G2_ERR_ARG;
        const int is_indexed = (m->indices_u16 != NULL || m->indices_u32 != NULL);
        const uint32_t count = is_indexed ? m->index_count : m->vertex_count;
        if (count < 3u) continue;

        for (uint32_t ti = 0u; ti + 2u < count; ti += 3u) {
            uint32_t vi[3];
            for (uint32_t k = 0u; k < 3u; k++) {
                int64_t raw_idx = 0;
                if (m->indices_u16)
                    raw_idx = (int64_t)m->indices_u16[ti + k] + (int64_t)m->base_vertex;
                else if (m->indices_u32)
                    raw_idx = (int64_t)m->indices_u32[ti + k] + (int64_t)m->base_vertex;
                else
                    raw_idx = (int64_t)(ti + k) + (int64_t)m->base_vertex;
                if (raw_idx < 0 || (uint64_t)raw_idx >= (uint64_t)m->vertex_count)
                    return NVMTL_G2_ERR_ARG;
                vi[k] = (uint32_t)raw_idx;
            }

            const nvmtl_g2_sw_vertex_t *v0 = &m->vertices[vi[0]];
            const nvmtl_g2_sw_vertex_t *v1 = &m->vertices[vi[1]];
            const nvmtl_g2_sw_vertex_t *v2 = &m->vertices[vi[2]];

            if (fabsf(v0->pos[3]) < 1e-7f || fabsf(v1->pos[3]) < 1e-7f || fabsf(v2->pos[3]) < 1e-7f)
                continue;

            const float inv_w0 = 1.0f / v0->pos[3];
            const float inv_w1 = 1.0f / v1->pos[3];
            const float inv_w2 = 1.0f / v2->pos[3];

            /* Viewport transform: Metal clip space (+Y up) -> framebuffer [0,w]x[0,h] (origin top-left, y down).
             * NDC y = +1 is the viewport top (sy = 0). This matches the emitter's PA_CL_VPORT_YSCALE = -h/2,
             * YOFFSET = h/2 (and the RADV path's negative-height Vulkan viewport for Metal MTLViewport). */
            const float sx0 = (v0->pos[0] * inv_w0 * 0.5f + 0.5f) * (float)w;
            const float sy0 = (1.0f - v0->pos[1] * inv_w0) * 0.5f * (float)h;
            const float sz0 = v0->pos[2] * inv_w0;

            const float sx1 = (v1->pos[0] * inv_w1 * 0.5f + 0.5f) * (float)w;
            const float sy1 = (1.0f - v1->pos[1] * inv_w1) * 0.5f * (float)h;
            const float sz1 = v1->pos[2] * inv_w1;

            const float sx2 = (v2->pos[0] * inv_w2 * 0.5f + 0.5f) * (float)w;
            const float sy2 = (1.0f - v2->pos[1] * inv_w2) * 0.5f * (float)h;
            const float sz2 = v2->pos[2] * inv_w2;

            /* Signed area in screen coordinates (x right, y down):
             *   area > 0 -> clockwise (CW) in screen space
             *   area < 0 -> counter-clockwise (CCW) in screen space */
            const float area = g2_edge_fn(sx0, sy0, sx1, sy1, sx2, sy2);
            if (fabsf(area) < 1e-6f) continue;

            const int is_cw = (area > 0.0f);
            const int is_front = (scene->raster.front_face == NVMTL_G2_FRONT_FACE_CW) ? is_cw : !is_cw;
            if (scene->raster.cull_mode == NVMTL_G2_CULL_BACK && !is_front) continue;
            if (scene->raster.cull_mode == NVMTL_G2_CULL_FRONT && is_front) continue;

            const float min_xf = fminf(sx0, fminf(sx1, sx2));
            const float max_xf = fmaxf(sx0, fmaxf(sx1, sx2));
            const float min_yf = fminf(sy0, fminf(sy1, sy2));
            const float max_yf = fmaxf(sy0, fmaxf(sy1, sy2));

            int32_t bx0 = (int32_t)floorf(min_xf);
            int32_t by0 = (int32_t)floorf(min_yf);
            int32_t bx1 = (int32_t)ceilf(max_xf);
            int32_t by1 = (int32_t)ceilf(max_yf);

            if (bx0 < (int32_t)sc_x0) bx0 = (int32_t)sc_x0;
            if (by0 < (int32_t)sc_y0) by0 = (int32_t)sc_y0;
            if (bx1 > (int32_t)sc_x1) bx1 = (int32_t)sc_x1;
            if (by1 > (int32_t)sc_y1) by1 = (int32_t)sc_y1;

            const float inv_area = 1.0f / area;

            for (int32_t py = by0; py < by1; py++) {
                for (int32_t px = bx0; px < bx1; px++) {
                    const float cx = (float)px + 0.5f;
                    const float cy = (float)py + 0.5f;

                    const float e0 = g2_edge_fn(sx1, sy1, sx2, sy2, cx, cy);
                    const float e1 = g2_edge_fn(sx2, sy2, sx0, sy0, cx, cy);
                    const float e2 = g2_edge_fn(sx0, sy0, sx1, sy1, cx, cy);

                    const int inside = (area > 0.0f)
                        ? (e0 >= 0.0f && e1 >= 0.0f && e2 >= 0.0f)
                        : (e0 <= 0.0f && e1 <= 0.0f && e2 <= 0.0f);
                    if (!inside) continue;

                    const float b0 = e0 * inv_area;
                    const float b1 = e1 * inv_area;
                    const float b2 = e2 * inv_area;
                    const float z = b0 * sz0 + b1 * sz1 + b2 * sz2;
                    if (!scene->depth_stencil.depth_clamp_enable && (z < 0.0f || z > 1.0f))
                        continue;
                    const float z_clamped = g2_clamp01(z);

                    const size_t idx = (size_t)py * (size_t)w + (size_t)px;

                    /* Stencil test */
                    const nvmtl_g2_stencil_face_t *sf =
                        (!is_front && scene->depth_stencil.backface_stencil_enable)
                            ? &scene->depth_stencil.back_stencil
                            : &scene->depth_stencil.front_stencil;
                    if (scene->depth_stencil.stencil_test_enable) {
                        const uint8_t cur_s = stencil_u8[idx];
                        const int s_pass = g2_eval_compare_u8(sf->compare_op,
                                                              (uint8_t)(sf->reference & sf->read_mask),
                                                              (uint8_t)(cur_s & sf->read_mask));
                        if (!s_pass) {
                            const uint8_t nxt = g2_apply_stencil_op(sf->fail_op, cur_s, sf->reference);
                            stencil_u8[idx] = (uint8_t)((cur_s & ~sf->write_mask) | (nxt & sf->write_mask));
                            continue;
                        }
                    }

                    /* Depth test */
                    if (scene->depth_stencil.depth_test_enable) {
                        const int z_pass = g2_eval_compare_f32(scene->depth_stencil.depth_compare_op,
                                                               z_clamped, depth_f32[idx]);
                        if (!z_pass) {
                            if (scene->depth_stencil.stencil_test_enable) {
                                const uint8_t cur_s = stencil_u8[idx];
                                const uint8_t nxt = g2_apply_stencil_op(sf->depth_fail_op, cur_s, sf->reference);
                                stencil_u8[idx] = (uint8_t)((cur_s & ~sf->write_mask) | (nxt & sf->write_mask));
                            }
                            continue;
                        }
                        if (scene->depth_stencil.depth_write_enable)
                            depth_f32[idx] = z_clamped;
                    }

                    if (scene->depth_stencil.stencil_test_enable) {
                        const uint8_t cur_s = stencil_u8[idx];
                        const uint8_t nxt = g2_apply_stencil_op(sf->pass_op, cur_s, sf->reference);
                        stencil_u8[idx] = (uint8_t)((cur_s & ~sf->write_mask) | (nxt & sf->write_mask));
                    }

                    /* Perspective-correct attribute interpolation */
                    const float pw = b0 * inv_w0 + b1 * inv_w1 + b2 * inv_w2;
                    const float inv_pw = (fabsf(pw) > 1e-7f) ? (1.0f / pw) : 1.0f;
                    const float w0 = b0 * inv_w0 * inv_pw;
                    const float w1 = b1 * inv_w1 * inv_pw;
                    const float w2 = b2 * inv_w2 * inv_pw;

                    float c0[4], c1[4];
                    for (int ch = 0; ch < 4; ch++) {
                        c0[ch] = w0 * v0->color0[ch] + w1 * v1->color0[ch] + w2 * v2->color0[ch];
                        c1[ch] = w0 * v0->color1[ch] + w1 * v1->color1[ch] + w2 * v2->color1[ch];
                    }

                    g2_blend_pixel(scene->blend_rt0, c0, &rt0_rgba8[idx * 4u]);
                    if (rt1_rgba8)
                        g2_blend_pixel(scene->blend_rt1, c1, &rt1_rgba8[idx * 4u]);
                }
            }
        }
    }

    return NVMTL_G2_OK;
}
