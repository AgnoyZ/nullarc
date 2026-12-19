/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_pm4_gfx11_render_ext.c - Extended GFX11 (gfx1103 Phoenix) Native Render PM4:
 *   - Extended CB pixel format table + SX RB+ downconvert/epsilon encoding
 *   - 4x MSAA state, standard D3D/Metal 4x sample pattern, clean 1x cold-state restore,
 *     D32F SW_MODE=24 DB sample-count parity, and 4x -> 1x resolve emitter
 *   - Instanced/indirect draw PM4 (NUM_INSTANCES, baseVertex/baseInstance, SET_BASE,
 *     DRAW_INDIRECT, DRAW_INDEX_INDIRECT, VGT_INDEX_TYPE idx=2, INDEX_BASE,
 *     INDEX_BUFFER_SIZE) with strict bounds/non-aliasing validation
 *   - Strict fail-closed CP packet-walk validators
 *
 * Pure C11: ZERO Objective-C, ZERO Vulkan, ZERO IOKit, ZERO live GPU submissions.
 */
#include "nvmtl_pm4_gfx11_render_ext.h"

#include <string.h>

/* ---- Local constants (verified against Mesa amdgfxregs.h / amd_cp_packets_gfx11.h) ----------------------------- */

#define EXT_V_028A90_VGT_FLUSH             36u /* amdgfxregs.h V_028A90_VGT_FLUSH */
#define EXT_V_028A90_BOTTOM_OF_PIPE_TS     40u /* amdgfxregs.h V_028A90_BOTTOM_OF_PIPE_TS */

#define EXT_PWS_RELEASE_W1_CB_TS           0x8070F52Du /* FLUSH_AND_INV_CB_DATA_TS(45) | EOP(5) | GLM/GL2 WB+INV | GLV/GL1 INV | SEQ_FWD | PWS */
#define EXT_PWS_RELEASE_W1_TS              0x8070F514u /* CACHE_FLUSH_AND_INV_TS(20) | ... same flags */
#define EXT_EOP_FENCE_W1                   0x00000528u /* BOTTOM_OF_PIPE_TS(40) | EOP(5) | PWS=0 */
#define EXT_EOP_FENCE_W2                   0x40000000u /* DST_SEL=MC(0) | INT_SEL=NONE(0) | DATA_SEL=64BIT(2)<<29 */

#define EXT_ACQUIRE_W1 \
    (NVMTL_GFX11_S_581B_PWS_STAGE_SEL(NVMTL_GFX11_V_581B_CP_ME) | \
     NVMTL_GFX11_S_581B_PWS_COUNTER_SEL(NVMTL_GFX11_V_581B_TS_SELECT) | \
     NVMTL_GFX11_S_581B_PWS_ENA2(1u) | \
     NVMTL_GFX11_S_581B_PWS_COUNT(0u))
#define EXT_ACQUIRE_W6 NVMTL_GFX11_S_586B_PWS_ENA(1u)
#define EXT_ACQUIRE_GCR_CNTL \
    (NVMTL_GFX11_S_587_GL2_WB(1u) | NVMTL_GFX11_S_587_SEQ(NVMTL_GFX11_V_587_SEQ_FORWARD))

#define EXT_MSAA_RESTORE_MASK_ALL          0x7FFFu
#define EXT_FENCE_VA_ALIGN                 8ull /* 64-bit RELEASE_MEM fence VA alignment */

/* Context register addresses referenced only by the walker (all verified against amdgfxregs.h). */
#define EXT_R_028C60_CB_COLOR0_BASE        NVMTL_R_028C60_CB_COLOR0_BASE
#define EXT_R_028C6C_CB_COLOR0_VIEW        NVMTL_R_028C6C_CB_COLOR0_VIEW
#define EXT_R_028C70_CB_COLOR0_INFO        NVMTL_R_028C70_CB_COLOR0_INFO
#define EXT_R_028C74_CB_COLOR0_ATTRIB      NVMTL_R_028C74_CB_COLOR0_ATTRIB
#define EXT_R_028C78_CB_COLOR0_FDCC        NVMTL_R_028C78_CB_COLOR0_FDCC_CONTROL
#define EXT_R_028C94_CB_COLOR0_DCC_BASE    NVMTL_R_028C94_CB_COLOR0_DCC_BASE
#define EXT_R_028E40_CB_COLOR0_BASE_EXT    NVMTL_R_028E40_CB_COLOR0_BASE_EXT
#define EXT_R_028EA0_CB_COLOR0_DCC_EXT     NVMTL_R_028EA0_CB_COLOR0_DCC_BASE_EXT
#define EXT_R_028EC0_CB_COLOR0_ATTRIB2     NVMTL_R_028EC0_CB_COLOR0_ATTRIB2
#define EXT_R_028EE0_CB_COLOR0_ATTRIB3     NVMTL_R_028EE0_CB_COLOR0_ATTRIB3
#define EXT_R_028DF8_CB_COLOR1_INFO        (NVMTL_R_028C70_CB_COLOR0_INFO + 0x100u)

/* ---- Status / format name helpers ------------------------------------------------------------------------------ */

const char *nvmtl_gfx11_ext_status_name(nvmtl_gfx11_ext_status st)
{
    switch (st) {
    case NVMTL_GFX11_EXT_OK: return "OK";
    case NVMTL_GFX11_EXT_ERR_ARG: return "ERR_ARG";
    case NVMTL_GFX11_EXT_ERR_FORMAT: return "ERR_FORMAT";
    case NVMTL_GFX11_EXT_ERR_RT_VA: return "ERR_RT_VA";
    case NVMTL_GFX11_EXT_ERR_RT_DIM: return "ERR_RT_DIM";
    case NVMTL_GFX11_EXT_ERR_RT_PITCH: return "ERR_RT_PITCH";
    case NVMTL_GFX11_EXT_ERR_MSAA: return "ERR_MSAA";
    case NVMTL_GFX11_EXT_ERR_DEPTH: return "ERR_DEPTH";
    case NVMTL_GFX11_EXT_ERR_RESOLVE: return "ERR_RESOLVE";
    case NVMTL_GFX11_EXT_ERR_BLEND: return "ERR_BLEND";
    case NVMTL_GFX11_EXT_ERR_INDIRECT: return "ERR_INDIRECT";
    case NVMTL_GFX11_EXT_ERR_DRAW: return "ERR_DRAW";
    case NVMTL_GFX11_EXT_ERR_OVERFLOW: return "ERR_OVERFLOW";
    case NVMTL_GFX11_EXT_ERR_VALIDATE: return "ERR_VALIDATE";
    default: return "UNKNOWN";
    }
}

/* ---- Extended pixel format table ------------------------------------------------------------------------------- */
/* Exact S_028C70_* words derived from Mesa ac_descriptors.c / ac_formats.c / amdgfxregs.h:
 *   FORMAT[4:0] | NUMBER_TYPE[10:8] | COMP_SWAP[12:11] | BLEND_CLAMP(15) | SIMPLE_FLOAT(17) | ROUND_MODE(18)
 * SIMPLE_FLOAT is always 1 on GFX11 (ac_descriptors.c:1443); ROUND_MODE is set for FLOAT formats. */

static const nvmtl_gfx11_ext_format_info g_ext_formats[] = {
    {
        NVMTL_GFX11_FMT_BGRA8_UNORM, "BGRA8Unorm", 4u,
        NVMTL_EXT_V_028C70_COLOR_8_8_8_8, NVMTL_V_028C70_NUMBER_UNORM, NVMTL_EXT_V_028C70_SWAP_ALT,
        1u, 0u, 1u, 0u, 0u, NVMTL_V_028754_SX_RT_EXPORT_8_8_8_8, NVMTL_V_028758_8BIT_FORMAT_0_5,
        0x0002880Au,
    },
    {
        NVMTL_GFX11_FMT_BGRA8_SRGB, "BGRA8Unorm_sRGB", 4u,
        NVMTL_EXT_V_028C70_COLOR_8_8_8_8, NVMTL_EXT_V_028C70_NUMBER_SRGB, NVMTL_EXT_V_028C70_SWAP_ALT,
        1u, 0u, 1u, 0u, 0u, NVMTL_V_028754_SX_RT_EXPORT_8_8_8_8, 0u,
        0x00028E0Au,
    },
    {
        NVMTL_GFX11_FMT_RGBA8_UNORM, "RGBA8Unorm", 4u,
        NVMTL_EXT_V_028C70_COLOR_8_8_8_8, NVMTL_V_028C70_NUMBER_UNORM, NVMTL_EXT_V_028C70_SWAP_STD,
        1u, 0u, 1u, 0u, 0u, NVMTL_V_028754_SX_RT_EXPORT_8_8_8_8, NVMTL_V_028758_8BIT_FORMAT_0_5,
        0x0002800Au,
    },
    {
        NVMTL_GFX11_FMT_RGBA8_SRGB, "RGBA8Unorm_sRGB", 4u,
        NVMTL_EXT_V_028C70_COLOR_8_8_8_8, NVMTL_EXT_V_028C70_NUMBER_SRGB, NVMTL_EXT_V_028C70_SWAP_STD,
        1u, 0u, 1u, 0u, 0u, NVMTL_V_028754_SX_RT_EXPORT_8_8_8_8, 0u,
        0x0002860Au,
    },
    {
        NVMTL_GFX11_FMT_RGBA16_FLOAT, "RGBA16Float", 8u,
        NVMTL_EXT_V_028C70_COLOR_16_16_16_16, NVMTL_EXT_V_028C70_NUMBER_FLOAT, NVMTL_EXT_V_028C70_SWAP_STD,
        0u, 0u, 1u, 1u, 0u, NVMTL_EXT_V_028754_SX_RT_EXPORT_NO_CONVERSION, 0u,
        0x0006070Cu,
    },
    {
        NVMTL_GFX11_FMT_RGB10A2_UNORM, "RGB10A2Unorm", 4u,
        NVMTL_EXT_V_028C70_COLOR_2_10_10_10, NVMTL_V_028C70_NUMBER_UNORM, NVMTL_EXT_V_028C70_SWAP_STD,
        1u, 0u, 1u, 0u, 0u, NVMTL_EXT_V_028754_SX_RT_EXPORT_2_10_10_10, NVMTL_EXT_V_028758_10BIT_FORMAT_0_5,
        0x00028009u,
    },
    {
        NVMTL_GFX11_FMT_BGR10A2_UNORM, "BGR10A2Unorm", 4u,
        NVMTL_EXT_V_028C70_COLOR_2_10_10_10, NVMTL_V_028C70_NUMBER_UNORM, NVMTL_EXT_V_028C70_SWAP_ALT,
        1u, 0u, 1u, 0u, 0u, NVMTL_EXT_V_028754_SX_RT_EXPORT_2_10_10_10, NVMTL_EXT_V_028758_10BIT_FORMAT_0_5,
        0x00028809u,
    },
    {
        NVMTL_GFX11_FMT_R8_UNORM, "R8Unorm", 1u,
        NVMTL_EXT_V_028C70_COLOR_8, NVMTL_V_028C70_NUMBER_UNORM, NVMTL_EXT_V_028C70_SWAP_STD,
        1u, 0u, 1u, 0u, 1u, NVMTL_V_028754_SX_RT_EXPORT_8_8_8_8, NVMTL_V_028758_8BIT_FORMAT_0_5,
        0x00028001u,
    },
    {
        NVMTL_GFX11_FMT_RG8_UNORM, "RG8Unorm", 2u,
        NVMTL_EXT_V_028C70_COLOR_8_8, NVMTL_V_028C70_NUMBER_UNORM, NVMTL_EXT_V_028C70_SWAP_STD,
        1u, 0u, 1u, 0u, 1u, NVMTL_V_028754_SX_RT_EXPORT_8_8_8_8, NVMTL_V_028758_8BIT_FORMAT_0_5,
        0x00028003u,
    },
    {
        NVMTL_GFX11_FMT_R16_FLOAT, "R16Float", 2u,
        NVMTL_EXT_V_028C70_COLOR_16, NVMTL_EXT_V_028C70_NUMBER_FLOAT, NVMTL_EXT_V_028C70_SWAP_STD,
        0u, 0u, 1u, 1u, 1u, NVMTL_EXT_V_028754_SX_RT_EXPORT_16_16_GR, 0u,
        0x00060702u,
    },
    {
        NVMTL_GFX11_FMT_R32_FLOAT, "R32Float", 4u,
        NVMTL_EXT_V_028C70_COLOR_32, NVMTL_EXT_V_028C70_NUMBER_FLOAT, NVMTL_EXT_V_028C70_SWAP_STD,
        0u, 0u, 1u, 1u, 1u, NVMTL_EXT_V_028754_SX_RT_EXPORT_NO_CONVERSION, 0u,
        0x00060704u,
    },
    {
        NVMTL_GFX11_FMT_RG32_FLOAT, "RG32Float", 8u,
        NVMTL_EXT_V_028C70_COLOR_32_32, NVMTL_EXT_V_028C70_NUMBER_FLOAT, NVMTL_EXT_V_028C70_SWAP_STD,
        0u, 0u, 1u, 1u, 1u, NVMTL_EXT_V_028754_SX_RT_EXPORT_NO_CONVERSION, 0u,
        0x0006070Bu,
    },
};

static const nvmtl_gfx11_ext_format_info *ext_format_entry(nvmtl_gfx11_ext_format fmt)
{
    for (size_t i = 0; i < sizeof(g_ext_formats) / sizeof(g_ext_formats[0]); i++) {
        if (g_ext_formats[i].format == fmt)
            return &g_ext_formats[i];
    }
    return NULL;
}

const char *nvmtl_gfx11_ext_format_name(nvmtl_gfx11_ext_format fmt)
{
    const nvmtl_gfx11_ext_format_info *fi = ext_format_entry(fmt);
    if (fi)
        return fi->name;
    switch (fmt) {
    case NVMTL_GFX11_FMT_INVALID: return "Invalid";
    case NVMTL_GFX11_FMT_UNSUPPORTED_COMPRESSED: return "UnsupportedCompressed";
    case NVMTL_GFX11_FMT_UNSUPPORTED_ASTC: return "UnsupportedASTC";
    case NVMTL_GFX11_FMT_UNSUPPORTED_DCC: return "UnsupportedDCC";
    case NVMTL_GFX11_FMT_UNSUPPORTED_DEPTH: return "UnsupportedDepth";
    default: return "Unknown";
    }
}

const nvmtl_gfx11_ext_format_info *nvmtl_gfx11_ext_format_lookup(nvmtl_gfx11_ext_format fmt)
{
    return ext_format_entry(fmt);
}

uint32_t nvmtl_gfx11_ext_format_bpp(nvmtl_gfx11_ext_format fmt)
{
    const nvmtl_gfx11_ext_format_info *fi = ext_format_entry(fmt);
    return fi ? fi->bpp : 0u;
}

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_sx_encode(nvmtl_gfx11_ext_format fmt,
                                                 uint32_t spi_shader_col_format,
                                                 uint32_t *downconvert_out,
                                                 uint32_t *epsilon_out)
{
    if (!downconvert_out || !epsilon_out)
        return NVMTL_GFX11_EXT_ERR_ARG;
    *downconvert_out = 0u;
    *epsilon_out = 0u;

    const nvmtl_gfx11_ext_format_info *fi = ext_format_entry(fmt);
    if (!fi)
        return NVMTL_GFX11_EXT_ERR_FORMAT;

    /* SPI_SHADER_COL_FORMAT low nibble for MRT0: 1..9 exported channels; upper bits and 0 rejected. */
    if ((spi_shader_col_format & ~0xFu) != 0u || (spi_shader_col_format & 0xFu) == 0u)
        return NVMTL_GFX11_EXT_ERR_FORMAT;
    const uint32_t spi = spi_shader_col_format & 0xFu;
    if (spi > 9u)
        return NVMTL_GFX11_EXT_ERR_FORMAT;

    const int is_fp16 = (spi == 4u);                 /* SPI_SHADER_FP16_ABGR */
    const int is_int16 = (spi == 7u || spi == 8u);   /* UINT16_ABGR / SINT16_ABGR */
    const int is_norm16 = (spi == 5u || spi == 6u);  /* UNORM16_ABGR / SNORM16_ABGR */

    switch (fi->cb_format) {
    case NVMTL_EXT_V_028C70_COLOR_8:
    case NVMTL_EXT_V_028C70_COLOR_8_8:
    case NVMTL_EXT_V_028C70_COLOR_8_8_8_8:
        if (is_fp16 || is_int16) {
            *downconvert_out = NVMTL_V_028754_SX_RT_EXPORT_8_8_8_8;
            if (fi->number_type != NVMTL_EXT_V_028C70_NUMBER_SRGB)
                *epsilon_out = NVMTL_V_028758_8BIT_FORMAT_0_5;
        }
        break;

    case NVMTL_EXT_V_028C70_COLOR_16:
    case NVMTL_EXT_V_028C70_COLOR_16_16:
        if (is_fp16 || is_int16 || is_norm16) {
            if (fi->comp_swap == NVMTL_EXT_V_028C70_SWAP_STD ||
                fi->comp_swap == NVMTL_EXT_V_028C70_SWAP_STD_REV)
                *downconvert_out = NVMTL_EXT_V_028754_SX_RT_EXPORT_16_16_GR;
            else
                *downconvert_out = NVMTL_EXT_V_028754_SX_RT_EXPORT_16_16_AR;
        }
        break;

    case NVMTL_EXT_V_028C70_COLOR_32:
        if (fi->comp_swap == NVMTL_EXT_V_028C70_SWAP_STD && spi == 1u)
            *downconvert_out = NVMTL_EXT_V_028754_SX_RT_EXPORT_32_R;
        else if (fi->comp_swap == NVMTL_EXT_V_028C70_SWAP_ALT_REV && spi == 3u)
            *downconvert_out = NVMTL_EXT_V_028754_SX_RT_EXPORT_32_A;
        break;

    case NVMTL_EXT_V_028C70_COLOR_2_10_10_10:
        if (is_fp16 || is_int16) {
            *downconvert_out = NVMTL_EXT_V_028754_SX_RT_EXPORT_2_10_10_10;
            *epsilon_out = NVMTL_EXT_V_028758_10BIT_FORMAT_0_5;
        }
        break;

    default:
        /* 64bpp / 128bpp targets (RGBA16F, RG32F) do not use RB+ downconvert (ac_formats.c:873-968). */
        break;
    }
    return NVMTL_GFX11_EXT_OK;
}

/* ---- IB helpers ------------------------------------------------------------------------------------------------ */

static nvmtl_gfx11_ext_status ext_ib_reserve(nvmtl_gfx11_ib *ib, size_t need)
{
    if (!ib || !ib->buf) return NVMTL_GFX11_EXT_ERR_ARG;
    if (ib->ndw > ib->cap_dw || need > ib->cap_dw - ib->ndw)
        return NVMTL_GFX11_EXT_ERR_OVERFLOW;
    return NVMTL_GFX11_EXT_OK;
}

static inline void ext_ib_push(nvmtl_gfx11_ib *ib, uint32_t w)
{
    ib->buf[ib->ndw++] = w;
}

static nvmtl_gfx11_ext_status ext_emit_ctx_reg(nvmtl_gfx11_ib *ib, uint32_t reg, uint32_t val)
{
    if (reg < NVMTL_GFX11_CONTEXT_REG_BASE || reg >= NVMTL_GFX11_CONTEXT_REG_END || (reg & 3u) != 0u)
        return NVMTL_GFX11_EXT_ERR_ARG;
    nvmtl_gfx11_ext_status st = ext_ib_reserve(ib, 3u);
    if (st != NVMTL_GFX11_EXT_OK) return st;
    ext_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 2u));
    ext_ib_push(ib, NVMTL_GFX11_CTX_IDX(reg));
    ext_ib_push(ib, val);
    return NVMTL_GFX11_EXT_OK;
}

static nvmtl_gfx11_ext_status ext_emit_ctx_reg_seq(nvmtl_gfx11_ib *ib, uint32_t reg,
                                                   const uint32_t *vals, uint32_t count)
{
    if (!vals || count == 0u || count > 64u) return NVMTL_GFX11_EXT_ERR_ARG;
    if (reg < NVMTL_GFX11_CONTEXT_REG_BASE || (reg & 3u) != 0u ||
        reg + count * 4u > NVMTL_GFX11_CONTEXT_REG_END)
        return NVMTL_GFX11_EXT_ERR_ARG;
    nvmtl_gfx11_ext_status st = ext_ib_reserve(ib, (size_t)count + 2u);
    if (st != NVMTL_GFX11_EXT_OK) return st;
    ext_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, count + 1u));
    ext_ib_push(ib, NVMTL_GFX11_CTX_IDX(reg));
    for (uint32_t i = 0; i < count; i++)
        ext_ib_push(ib, vals[i]);
    return NVMTL_GFX11_EXT_OK;
}

static nvmtl_gfx11_ext_status ext_emit_sh_reg_seq(nvmtl_gfx11_ib *ib, uint32_t reg,
                                                  const uint32_t *vals, uint32_t count)
{
    if (!vals || count == 0u || count > 64u) return NVMTL_GFX11_EXT_ERR_ARG;
    if (reg < NVMTL_GFX11_SH_REG_BASE || (reg & 3u) != 0u ||
        reg + count * 4u > NVMTL_GFX11_SH_REG_END)
        return NVMTL_GFX11_EXT_ERR_ARG;
    nvmtl_gfx11_ext_status st = ext_ib_reserve(ib, (size_t)count + 2u);
    if (st != NVMTL_GFX11_EXT_OK) return st;
    ext_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_SH_REG, count + 1u));
    ext_ib_push(ib, NVMTL_GFX11_SH_IDX(reg));
    for (uint32_t i = 0; i < count; i++)
        ext_ib_push(ib, vals[i]);
    return NVMTL_GFX11_EXT_OK;
}

static nvmtl_gfx11_ext_status ext_emit_ucfg_reg(nvmtl_gfx11_ib *ib, uint32_t reg, uint32_t val)
{
    if (reg < NVMTL_GFX11_UCONFIG_REG_BASE || reg >= NVMTL_GFX11_UCONFIG_REG_END || (reg & 3u) != 0u)
        return NVMTL_GFX11_EXT_ERR_ARG;
    nvmtl_gfx11_ext_status st = ext_ib_reserve(ib, 3u);
    if (st != NVMTL_GFX11_EXT_OK) return st;
    ext_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG, 2u));
    ext_ib_push(ib, NVMTL_GFX11_UCFG_IDX(reg));
    ext_ib_push(ib, val);
    return NVMTL_GFX11_EXT_OK;
}

static nvmtl_gfx11_ext_status ext_emit_ucfg_reg_idx(nvmtl_gfx11_ib *ib, uint32_t reg,
                                                    uint32_t idx, uint32_t val)
{
    if (reg < NVMTL_GFX11_UCONFIG_REG_BASE || reg >= NVMTL_GFX11_UCONFIG_REG_END || (reg & 3u) != 0u)
        return NVMTL_GFX11_EXT_ERR_ARG;
    if (idx == 0u || idx > 0xFu) return NVMTL_GFX11_EXT_ERR_ARG;
    nvmtl_gfx11_ext_status st = ext_ib_reserve(ib, 3u);
    if (st != NVMTL_GFX11_EXT_OK) return st;
    ext_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX, 2u));
    ext_ib_push(ib, NVMTL_GFX11_UCFG_IDX(reg) | (idx << 28));
    ext_ib_push(ib, val);
    return NVMTL_GFX11_EXT_OK;
}

static int ext_va_canonical(uint64_t va)
{
    const uint64_t upper = va >> 47;
    return upper == 0ull || upper == 0x1FFFFull;
}

static int ext_is_valid_va(uint64_t va, uint64_t align)
{
    if (va == 0ull) return 0;
    if ((va & (align - 1ull)) != 0ull) return 0;
    return ext_va_canonical(va);
}

/* For 48-bit register fields (CB_COLOR0_BASE/BASE_EXT, DB_Z_*_BASE/HI) already truncated to bits [47:0]:
 * any non-zero aligned pattern is a valid canonical GPU VA once bit 47 is sign-extended. */
static int ext_is_valid_va48(uint64_t va48, uint64_t align)
{
    if ((va48 & 0x0000FFFFFFFFFFFFull) == 0ull) return 0;
    if ((va48 & (align - 1ull)) != 0ull) return 0;
    return 1;
}

/* ---- Extended render target validation -------------------------------------------------------------------------- */

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_rt_validate(const nvmtl_gfx11_ext_rt_desc *rt)
{
    if (!rt) return NVMTL_GFX11_EXT_ERR_ARG;

    const nvmtl_gfx11_ext_format_info *fi = ext_format_entry(rt->format);
    if (!fi) return NVMTL_GFX11_EXT_ERR_FORMAT;
    if (rt->sample_count != 1u && rt->sample_count != 4u)
        return NVMTL_GFX11_EXT_ERR_MSAA;
    if (rt->width == 0u || rt->height == 0u ||
        rt->width > NVMTL_GFX11_RT_MAX_DIM || rt->height > NVMTL_GFX11_RT_MAX_DIM)
        return NVMTL_GFX11_EXT_ERR_RT_DIM;
    if (!ext_is_valid_va(rt->gpu_va, NVMTL_GFX11_RT_BASE_ALIGN))
        return NVMTL_GFX11_EXT_ERR_RT_VA;
    if (rt->pitch_bytes == 0u ||
        (rt->pitch_bytes % NVMTL_GFX11_RT_PITCH_ALIGN) != 0u ||
        (rt->pitch_bytes % fi->bpp) != 0u ||
        (uint64_t)rt->pitch_bytes < (uint64_t)rt->width * (uint64_t)fi->bpp ||
        (rt->pitch_bytes / fi->bpp) > NVMTL_GFX11_RT_MAX_DIM)
        return NVMTL_GFX11_EXT_ERR_RT_PITCH;
    if (rt->write_mask > 0xFu)
        return NVMTL_GFX11_EXT_ERR_ARG;
    return NVMTL_GFX11_EXT_OK;
}

uint64_t nvmtl_gfx11_ext_rt_min_span_bytes(const nvmtl_gfx11_ext_rt_desc *rt)
{
    if (nvmtl_gfx11_ext_rt_validate(rt) != NVMTL_GFX11_EXT_OK)
        return 0ull;
    return (uint64_t)rt->pitch_bytes * (uint64_t)rt->height * (uint64_t)rt->sample_count;
}

/* ---- Extended CB0 emitter ---------------------------------------------------------------------------------------- */

static nvmtl_gfx11_ext_status ext_blend_regs(nvmtl_gfx11_blend_mode blend,
                                             uint32_t *cb_blend0_out,
                                             uint32_t *sx_mrt0_blend_opt_out)
{
    uint32_t cb_blend0 = 0u;
    uint32_t sx_opt = 0u;
    switch (blend) {
    case NVMTL_GFX11_BLEND_OPAQUE:
        cb_blend0 = 0u;
        sx_opt = NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_BLEND_DISABLED) |
                 NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_BLEND_DISABLED);
        break;
    case NVMTL_GFX11_BLEND_PREMUL_SRCOVER:
        cb_blend0 = NVMTL_S_028780_COLOR_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
                    NVMTL_S_028780_COLOR_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                    NVMTL_S_028780_COLOR_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
                    NVMTL_S_028780_ALPHA_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
                    NVMTL_S_028780_ALPHA_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                    NVMTL_S_028780_ALPHA_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
                    NVMTL_S_028780_SEPARATE_ALPHA_BLEND(1u) |
                    NVMTL_S_028780_ENABLE(1u);
        sx_opt = NVMTL_S_028760_COLOR_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                 NVMTL_S_028760_COLOR_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
                 NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD) |
                 NVMTL_S_028760_ALPHA_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                 NVMTL_S_028760_ALPHA_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
                 NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD);
        break;
    case NVMTL_GFX11_BLEND_SRC_ALPHA_OVER:
        cb_blend0 = NVMTL_S_028780_COLOR_SRCBLEND(NVMTL_V_028780_BLEND_SRC_ALPHA) |
                    NVMTL_S_028780_COLOR_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                    NVMTL_S_028780_COLOR_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
                    NVMTL_S_028780_ALPHA_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
                    NVMTL_S_028780_ALPHA_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                    NVMTL_S_028780_ALPHA_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
                    NVMTL_S_028780_SEPARATE_ALPHA_BLEND(1u) |
                    NVMTL_S_028780_ENABLE(1u);
        sx_opt = NVMTL_S_028760_COLOR_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A1_IGNORE_A0) |
                 NVMTL_S_028760_COLOR_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
                 NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD) |
                 NVMTL_S_028760_ALPHA_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                 NVMTL_S_028760_ALPHA_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
                 NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD);
        break;
    default:
        return NVMTL_GFX11_EXT_ERR_BLEND;
    }
    *cb_blend0_out = cb_blend0;
    *sx_mrt0_blend_opt_out = sx_opt;
    return NVMTL_GFX11_EXT_OK;
}

static uint32_t ext_spi_shader_mask(uint32_t spi_shader_col_format)
{
    switch (spi_shader_col_format & 0xFu) {
    case 1u: return 0x1u; /* SPI_SHADER_32_R */
    case 2u: return 0x3u; /* SPI_SHADER_32_GR */
    case 3u: return 0x9u; /* SPI_SHADER_32_AR */
    default: return 0xFu;
    }
}

/* Raw CB0 sequence: assumes inputs validated and 44 dwords reserved. */
static nvmtl_gfx11_ext_status ext_emit_cb0_raw(nvmtl_gfx11_ib *ib,
                                               const nvmtl_gfx11_ext_rt_desc *rt,
                                               const nvmtl_gfx11_ext_format_info *fi,
                                               nvmtl_gfx11_blend_mode blend,
                                               uint32_t spi_shader_col_format,
                                               nvmtl_gfx11_ext_cb0_info *info)
{
    uint32_t cb_blend0 = 0u, sx_opt = 0u;
    nvmtl_gfx11_ext_status st = ext_blend_regs(blend, &cb_blend0, &sx_opt);
    if (st != NVMTL_GFX11_EXT_OK) return st;

    uint32_t sx_dc = 0u, sx_eps = 0u;
    st = nvmtl_gfx11_ext_sx_encode(rt->format, spi_shader_col_format, &sx_dc, &sx_eps);
    if (st != NVMTL_GFX11_EXT_OK) return st;

    const uint32_t sample_log2 = (rt->sample_count == 4u) ? 2u : 0u;
    const uint32_t target_mask = (rt->write_mask == 0u) ? 0xFu : (rt->write_mask & 0xFu);
    const uint32_t shader_mask = ext_spi_shader_mask(spi_shader_col_format) & target_mask;
    const uint32_t pitch_pixels = rt->pitch_bytes / fi->bpp;

    const uint32_t cb_view = NVMTL_S_028C6C_SLICE_START(0u) |
                             NVMTL_S_028C6C_SLICE_MAX_GFX10(0u) |
                             NVMTL_S_028C6C_MIP_LEVEL_GFX10(0u);
    const uint32_t cb_info = fi->cb_color_info;
    const uint32_t cb_attrib = NVMTL_S_028C74_NUM_FRAGMENTS_GFX11(sample_log2) |
                               NVMTL_S_028C74_FORCE_DST_ALPHA_1_GFX11(fi->force_dst_alpha_1);
    const uint32_t cb_fdcc = 0u;

    const uint64_t base_256b = rt->gpu_va >> 8;
    const uint32_t cb_base_lo = (uint32_t)(base_256b & 0xFFFFFFFFull);
    const uint32_t cb_base_ext = NVMTL_S_028E40_BASE_256B((uint32_t)(base_256b >> 32));
    const uint32_t cb_attrib2 = NVMTL_S_028EC0_MIP0_HEIGHT(rt->height - 1u) |
                                NVMTL_S_028EC0_MIP0_WIDTH(pitch_pixels - 1u) |
                                NVMTL_S_028EC0_MAX_MIP(0u);
    const uint32_t cb_attrib3 = NVMTL_S_028EE0_MIP0_DEPTH(1u) |
                                NVMTL_S_028EE0_COLOR_SW_MODE(NVMTL_ADDR_SW_LINEAR) |
                                NVMTL_S_028EE0_RESOURCE_TYPE(NVMTL_ADDR_RSRC_TEX_2D);
    const uint32_t cb_color_ctrl = NVMTL_S_028808_MODE(NVMTL_V_028808_CB_NORMAL) |
                                   NVMTL_S_028808_ROP3(NVMTL_V_028808_ROP3_COPY);
    const uint32_t sx_seq[3] = { sx_dc, sx_eps, 0u };

    /* Same CB_COLOR0_* sequence as radv_gfx11_emit_fb_color_state() (radv_cmd_buffer.c:4955-4966). */
    const uint32_t cb_seq[4] = { cb_view, cb_info, cb_attrib, cb_fdcc };
    if ((st = ext_emit_ctx_reg_seq(ib, NVMTL_R_028C6C_CB_COLOR0_VIEW, cb_seq, 4u)) != NVMTL_GFX11_EXT_OK) return st;
    if ((st = ext_emit_ctx_reg(ib, NVMTL_R_028C60_CB_COLOR0_BASE, cb_base_lo)) != NVMTL_GFX11_EXT_OK) return st;
    if ((st = ext_emit_ctx_reg(ib, NVMTL_R_028E40_CB_COLOR0_BASE_EXT, cb_base_ext)) != NVMTL_GFX11_EXT_OK) return st;
    if ((st = ext_emit_ctx_reg(ib, NVMTL_R_028C94_CB_COLOR0_DCC_BASE, 0u)) != NVMTL_GFX11_EXT_OK) return st;
    if ((st = ext_emit_ctx_reg(ib, NVMTL_R_028EA0_CB_COLOR0_DCC_BASE_EXT, 0u)) != NVMTL_GFX11_EXT_OK) return st;
    if ((st = ext_emit_ctx_reg(ib, NVMTL_R_028EC0_CB_COLOR0_ATTRIB2, cb_attrib2)) != NVMTL_GFX11_EXT_OK) return st;
    if ((st = ext_emit_ctx_reg(ib, NVMTL_R_028EE0_CB_COLOR0_ATTRIB3, cb_attrib3)) != NVMTL_GFX11_EXT_OK) return st;
    if ((st = ext_emit_ctx_reg(ib, NVMTL_R_028238_CB_TARGET_MASK, target_mask)) != NVMTL_GFX11_EXT_OK) return st;
    if ((st = ext_emit_ctx_reg(ib, NVMTL_R_02823C_CB_SHADER_MASK, shader_mask)) != NVMTL_GFX11_EXT_OK) return st;
    if ((st = ext_emit_ctx_reg(ib, NVMTL_R_028808_CB_COLOR_CONTROL, cb_color_ctrl)) != NVMTL_GFX11_EXT_OK) return st;
    if ((st = ext_emit_ctx_reg(ib, NVMTL_R_028780_CB_BLEND0_CONTROL, cb_blend0)) != NVMTL_GFX11_EXT_OK) return st;
    if ((st = ext_emit_ctx_reg_seq(ib, NVMTL_R_028754_SX_PS_DOWNCONVERT, sx_seq, 3u)) != NVMTL_GFX11_EXT_OK) return st;
    if ((st = ext_emit_ctx_reg(ib, NVMTL_R_028760_SX_MRT0_BLEND_OPT, sx_opt)) != NVMTL_GFX11_EXT_OK) return st;

    if (info) {
        memset(info, 0, sizeof(*info));
        info->cb_color0_view = cb_view;
        info->cb_color0_info = cb_info;
        info->cb_color0_attrib = cb_attrib;
        info->cb_color0_base = cb_base_lo;
        info->cb_color0_base_ext = cb_base_ext;
        info->cb_color0_attrib2 = cb_attrib2;
        info->cb_color0_attrib3 = cb_attrib3;
        info->cb_target_mask = target_mask;
        info->cb_shader_mask = shader_mask;
        info->cb_color_control = cb_color_ctrl;
        info->cb_blend0_control = cb_blend0;
        info->sx_ps_downconvert = sx_dc;
        info->sx_blend_opt_epsilon = sx_eps;
        info->sx_mrt0_blend_opt = sx_opt;
        info->spi_shader_col_format = spi_shader_col_format;
        info->pitch_pixels = pitch_pixels;
        info->sample_log2 = sample_log2;
    }
    return NVMTL_GFX11_EXT_OK;
}

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_emit_cb0(nvmtl_gfx11_ib *ib,
                                                const nvmtl_gfx11_ext_rt_desc *rt,
                                                nvmtl_gfx11_blend_mode blend,
                                                uint32_t spi_shader_col_format,
                                                nvmtl_gfx11_ext_cb0_info *info_out)
{
    if (!ib || !ib->buf) return NVMTL_GFX11_EXT_ERR_ARG;

    nvmtl_gfx11_ext_status st = nvmtl_gfx11_ext_rt_validate(rt);
    if (st != NVMTL_GFX11_EXT_OK) return st;
    const nvmtl_gfx11_ext_format_info *fi = ext_format_entry(rt->format);
    if (!fi) return NVMTL_GFX11_EXT_ERR_FORMAT;

    /* Pre-validate blend + SX export so invalid inputs never consume capacity. */
    uint32_t cb_blend0 = 0u, sx_opt = 0u, sx_dc = 0u, sx_eps = 0u;
    if ((st = ext_blend_regs(blend, &cb_blend0, &sx_opt)) != NVMTL_GFX11_EXT_OK) return st;
    if ((st = nvmtl_gfx11_ext_sx_encode(rt->format, spi_shader_col_format, &sx_dc, &sx_eps)) != NVMTL_GFX11_EXT_OK)
        return st;

    if (ext_ib_reserve(ib, 44u) != NVMTL_GFX11_EXT_OK) return NVMTL_GFX11_EXT_ERR_OVERFLOW;

    const size_t saved = ib->ndw;
    nvmtl_gfx11_ext_cb0_info info;
    st = ext_emit_cb0_raw(ib, rt, fi, blend, spi_shader_col_format, &info);
    if (st != NVMTL_GFX11_EXT_OK) {
        ib->ndw = saved;
        return st;
    }
    if (info_out) *info_out = info;
    return NVMTL_GFX11_EXT_OK;
}

/* ---- 4x MSAA state + 1x cold-state restore ---------------------------------------------------------------------- */

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_encode_msaa_state(uint32_t color_width,
                                                         uint32_t color_height,
                                                         uint32_t sample_count,
                                                         const nvmtl_gfx11_ext_depth_desc *depth,
                                                         uint32_t force_dst_alpha_1,
                                                         nvmtl_gfx11_ext_msaa_state *out)
{
    if (!out) return NVMTL_GFX11_EXT_ERR_ARG;
    memset(out, 0, sizeof(*out));

    if (force_dst_alpha_1 > 1u) return NVMTL_GFX11_EXT_ERR_ARG;
    if (sample_count != 1u && sample_count != 4u) return NVMTL_GFX11_EXT_ERR_MSAA;
    if (color_width == 0u || color_height == 0u ||
        color_width > NVMTL_GFX11_RT_MAX_DIM || color_height > NVMTL_GFX11_RT_MAX_DIM)
        return NVMTL_GFX11_EXT_ERR_RT_DIM;

    int depth_active = 0;
    if (depth && (uint32_t)depth->format != (uint32_t)NVMTL_GFX11_DEPTH_FMT_NONE) {
        if ((uint32_t)depth->format != (uint32_t)NVMTL_GFX11_DEPTH_FMT_D32_FLOAT)
            return NVMTL_GFX11_EXT_ERR_DEPTH;
        if (depth->sample_count != sample_count)
            return NVMTL_GFX11_EXT_ERR_MSAA;
        if (depth->width != color_width || depth->height != color_height)
            return NVMTL_GFX11_EXT_ERR_DEPTH;
        if (depth->sw_mode != NVMTL_EXT_SW_MODE_64KB_Z_X)
            return NVMTL_GFX11_EXT_ERR_DEPTH;
        if (!ext_is_valid_va(depth->z_gpu_va, NVMTL_EXT_DB_VA_ALIGN))
            return NVMTL_GFX11_EXT_ERR_DEPTH;
        if (depth->z_read_only > 1u)
            return NVMTL_GFX11_EXT_ERR_DEPTH;
        depth_active = 1;
    }

    const uint32_t log2 = (sample_count == 4u) ? 2u : 0u;
    out->sample_count = sample_count;
    out->sample_log2 = log2;
    out->force_dst_alpha_1 = force_dst_alpha_1;
    out->cb_color0_attrib3 = NVMTL_EXT_CB_COLOR0_ATTRIB3_VAL;
    out->cb_color0_attrib = NVMTL_S_028C74_NUM_FRAGMENTS_GFX11(log2) |
                            NVMTL_S_028C74_FORCE_DST_ALPHA_1_GFX11(force_dst_alpha_1);
    out->pa_sc_aa_mask_x0y0_x1y0 = NVMTL_EXT_AA_MASK_ALL;
    out->pa_sc_aa_mask_x0y1_x1y1 = NVMTL_EXT_AA_MASK_ALL;
    out->db_stencil_info = 0u;

    if (sample_count == 4u) {
        out->pa_sc_aa_config = NVMTL_EXT_PA_SC_AA_CONFIG_4X;
        out->pa_sc_mode_cntl_0 = NVMTL_EXT_PA_SC_MODE_CNTL_0_4X;
        out->pa_sc_centroid_priority_0 = NVMTL_EXT_CENTROID_PRIORITY_4X;
        out->pa_sc_centroid_priority_1 = NVMTL_EXT_CENTROID_PRIORITY_4X;
        out->pa_sc_sample_locs_x0y0 = NVMTL_EXT_SAMPLE_LOCS_4X;
        out->pa_sc_sample_locs_x1y0 = NVMTL_EXT_SAMPLE_LOCS_4X;
        out->pa_sc_sample_locs_x0y1 = NVMTL_EXT_SAMPLE_LOCS_4X;
        out->pa_sc_sample_locs_x1y1 = NVMTL_EXT_SAMPLE_LOCS_4X;
        out->db_eqaa = NVMTL_EXT_DB_EQAA_4X;
        out->db_alpha_to_mask = NVMTL_EXT_DB_ALPHA_TO_MASK_4X;
    } else {
        out->pa_sc_aa_config = NVMTL_EXT_PA_SC_AA_CONFIG_1X;
        out->pa_sc_mode_cntl_0 = NVMTL_EXT_PA_SC_MODE_CNTL_0_1X;
        out->pa_sc_centroid_priority_0 = NVMTL_EXT_CENTROID_PRIORITY_1X;
        out->pa_sc_centroid_priority_1 = NVMTL_EXT_CENTROID_PRIORITY_1X;
        out->pa_sc_sample_locs_x0y0 = NVMTL_EXT_SAMPLE_LOCS_1X;
        out->pa_sc_sample_locs_x1y0 = NVMTL_EXT_SAMPLE_LOCS_1X;
        out->pa_sc_sample_locs_x0y1 = NVMTL_EXT_SAMPLE_LOCS_1X;
        out->pa_sc_sample_locs_x1y1 = NVMTL_EXT_SAMPLE_LOCS_1X;
        out->db_eqaa = NVMTL_EXT_DB_EQAA_BASE;
        out->db_alpha_to_mask = NVMTL_EXT_DB_ALPHA_TO_MASK_1X;
    }

    if (depth_active) {
        out->depth_active = 1;
        out->depth_format = (uint32_t)NVMTL_GFX11_DEPTH_FMT_D32_FLOAT;
        out->depth_width = color_width;
        out->depth_height = color_height;
        out->depth_sample_count = sample_count;
        out->depth_sw_mode = NVMTL_EXT_SW_MODE_64KB_Z_X;
        out->depth_z_va = depth->z_gpu_va;
        out->depth_clear_bits = depth->clear_depth_bits;
        out->depth_read_only = depth->z_read_only;
        out->db_z_info = (sample_count == 4u) ? NVMTL_EXT_DB_Z_INFO_D32F_4X : NVMTL_EXT_DB_Z_INFO_D32F_1X;
    } else {
        out->depth_active = 0;
        out->depth_format = (uint32_t)NVMTL_GFX11_DEPTH_FMT_NONE;
        out->db_z_info = (sample_count == 4u) ? NVMTL_EXT_DB_Z_INFO_NULL_4X : NVMTL_EXT_DB_Z_INFO_NULL_1X;
    }
    return NVMTL_GFX11_EXT_OK;
}

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_encode_msaa_state_for_rt(const nvmtl_gfx11_ext_rt_desc *rt,
                                                                 const nvmtl_gfx11_ext_depth_desc *depth,
                                                                 nvmtl_gfx11_ext_msaa_state *out)
{
    if (!rt || !out) return NVMTL_GFX11_EXT_ERR_ARG;
    nvmtl_gfx11_ext_status st = nvmtl_gfx11_ext_rt_validate(rt);
    if (st != NVMTL_GFX11_EXT_OK) return st;
    const nvmtl_gfx11_ext_format_info *fi = ext_format_entry(rt->format);
    if (!fi) return NVMTL_GFX11_EXT_ERR_FORMAT;
    return nvmtl_gfx11_ext_encode_msaa_state(rt->width, rt->height, rt->sample_count,
                                             depth, fi->force_dst_alpha_1, out);
}

static int ext_msaa_state_equal(const nvmtl_gfx11_ext_msaa_state *a, const nvmtl_gfx11_ext_msaa_state *b)
{
    return a->sample_count == b->sample_count &&
           a->sample_log2 == b->sample_log2 &&
           a->pa_sc_aa_config == b->pa_sc_aa_config &&
           a->pa_sc_mode_cntl_0 == b->pa_sc_mode_cntl_0 &&
           a->pa_sc_centroid_priority_0 == b->pa_sc_centroid_priority_0 &&
           a->pa_sc_centroid_priority_1 == b->pa_sc_centroid_priority_1 &&
           a->pa_sc_sample_locs_x0y0 == b->pa_sc_sample_locs_x0y0 &&
           a->pa_sc_sample_locs_x1y0 == b->pa_sc_sample_locs_x1y0 &&
           a->pa_sc_sample_locs_x0y1 == b->pa_sc_sample_locs_x0y1 &&
           a->pa_sc_sample_locs_x1y1 == b->pa_sc_sample_locs_x1y1 &&
           a->pa_sc_aa_mask_x0y0_x1y0 == b->pa_sc_aa_mask_x0y0_x1y0 &&
           a->pa_sc_aa_mask_x0y1_x1y1 == b->pa_sc_aa_mask_x0y1_x1y1 &&
           a->db_eqaa == b->db_eqaa &&
           a->db_alpha_to_mask == b->db_alpha_to_mask &&
           a->cb_color0_attrib == b->cb_color0_attrib &&
           a->cb_color0_attrib3 == b->cb_color0_attrib3 &&
           a->force_dst_alpha_1 == b->force_dst_alpha_1 &&
           a->db_z_info == b->db_z_info &&
           a->db_stencil_info == b->db_stencil_info &&
           a->depth_active == b->depth_active &&
           a->depth_format == b->depth_format &&
           a->depth_width == b->depth_width &&
           a->depth_height == b->depth_height &&
           a->depth_sample_count == b->depth_sample_count &&
           a->depth_sw_mode == b->depth_sw_mode &&
           a->depth_z_va == b->depth_z_va &&
           a->depth_clear_bits == b->depth_clear_bits &&
           a->depth_read_only == b->depth_read_only;
}

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_validate_msaa_state(const nvmtl_gfx11_ext_msaa_state *st)
{
    if (!st) return NVMTL_GFX11_EXT_ERR_ARG;
    if (st->depth_active != 0 && st->depth_active != 1)
        return NVMTL_GFX11_EXT_ERR_MSAA;

    nvmtl_gfx11_ext_depth_desc depth;
    memset(&depth, 0, sizeof(depth));
    const nvmtl_gfx11_ext_depth_desc *dp = NULL;
    uint32_t color_w = 1u, color_h = 1u;
    if (st->depth_active == 1) {
        depth.format = (nvmtl_gfx11_ext_depth_format)st->depth_format;
        depth.width = st->depth_width;
        depth.height = st->depth_height;
        depth.sample_count = st->depth_sample_count;
        depth.sw_mode = st->depth_sw_mode;
        depth.z_gpu_va = st->depth_z_va;
        depth.clear_depth_bits = st->depth_clear_bits;
        depth.z_read_only = st->depth_read_only;
        dp = &depth;
        color_w = st->depth_width;
        color_h = st->depth_height;
    }

    nvmtl_gfx11_ext_msaa_state exp;
    nvmtl_gfx11_ext_status sts = nvmtl_gfx11_ext_encode_msaa_state(color_w, color_h, st->sample_count,
                                                                    dp, st->force_dst_alpha_1, &exp);
    if (sts != NVMTL_GFX11_EXT_OK)
        return sts;
    if (!ext_msaa_state_equal(st, &exp))
        return NVMTL_GFX11_EXT_ERR_MSAA;
    return NVMTL_GFX11_EXT_OK;
}

/* Raw MSAA state emission: assumes state validated and 42/79 dwords reserved. */
static nvmtl_gfx11_ext_status ext_emit_msaa_raw(nvmtl_gfx11_ib *ib, const nvmtl_gfx11_ext_msaa_state *st)
{
    nvmtl_gfx11_ext_status s;

    if ((s = ext_emit_ctx_reg(ib, NVMTL_R_028A48_PA_SC_MODE_CNTL_0, st->pa_sc_mode_cntl_0)) != NVMTL_GFX11_EXT_OK) return s;
    if ((s = ext_emit_ctx_reg(ib, NVMTL_R_028BE0_PA_SC_AA_CONFIG, st->pa_sc_aa_config)) != NVMTL_GFX11_EXT_OK) return s;
    if ((s = ext_emit_ctx_reg(ib, NVMTL_R_028804_DB_EQAA, st->db_eqaa)) != NVMTL_GFX11_EXT_OK) return s;
    if ((s = ext_emit_ctx_reg(ib, NVMTL_R_028B70_DB_ALPHA_TO_MASK, st->db_alpha_to_mask)) != NVMTL_GFX11_EXT_OK) return s;

    const uint32_t masks[2] = { st->pa_sc_aa_mask_x0y0_x1y0, st->pa_sc_aa_mask_x0y1_x1y1 };
    if ((s = ext_emit_ctx_reg_seq(ib, NVMTL_R_028C38_PA_SC_AA_MASK_X0Y0_X1Y0, masks, 2u)) != NVMTL_GFX11_EXT_OK) return s;

    if ((s = ext_emit_ctx_reg(ib, NVMTL_R_028BF8_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0, st->pa_sc_sample_locs_x0y0)) != NVMTL_GFX11_EXT_OK) return s;
    if ((s = ext_emit_ctx_reg(ib, NVMTL_R_028C08_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y0_0, st->pa_sc_sample_locs_x1y0)) != NVMTL_GFX11_EXT_OK) return s;
    if ((s = ext_emit_ctx_reg(ib, NVMTL_R_028C18_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y1_0, st->pa_sc_sample_locs_x0y1)) != NVMTL_GFX11_EXT_OK) return s;
    if ((s = ext_emit_ctx_reg(ib, NVMTL_R_028C28_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y1_0, st->pa_sc_sample_locs_x1y1)) != NVMTL_GFX11_EXT_OK) return s;

    const uint32_t centroid[2] = { st->pa_sc_centroid_priority_0, st->pa_sc_centroid_priority_1 };
    if ((s = ext_emit_ctx_reg_seq(ib, NVMTL_R_028BD4_PA_SC_CENTROID_PRIORITY_0, centroid, 2u)) != NVMTL_GFX11_EXT_OK) return s;

    if ((s = ext_emit_ctx_reg(ib, NVMTL_R_028C74_CB_COLOR0_ATTRIB, st->cb_color0_attrib)) != NVMTL_GFX11_EXT_OK) return s;
    if ((s = ext_emit_ctx_reg(ib, NVMTL_R_028EE0_CB_COLOR0_ATTRIB3, st->cb_color0_attrib3)) != NVMTL_GFX11_EXT_OK) return s;

    /* DB_Z_INFO (R_028040) + DB_STENCIL_INFO (R_028044) */
    const uint32_t z_info[2] = { st->db_z_info, st->db_stencil_info };
    if ((s = ext_emit_ctx_reg_seq(ib, NVMTL_R_028040_DB_Z_INFO, z_info, 2u)) != NVMTL_GFX11_EXT_OK) return s;

    if (st->depth_active) {
        if ((s = ext_emit_ctx_reg(ib, NVMTL_R_028000_DB_RENDER_CONTROL, 0x00000060u)) != NVMTL_GFX11_EXT_OK) return s;
        const uint32_t depth_view = NVMTL_EXT_S_028008_Z_READ_ONLY(st->depth_read_only);
        if ((s = ext_emit_ctx_reg(ib, NVMTL_EXT_R_028008_DB_DEPTH_VIEW, depth_view)) != NVMTL_GFX11_EXT_OK) return s;
        /* FORCE_DISABLE(2) for HiZ + HiS0 + HiS1 = 0x2A (matches G2 / ac_descriptors.c). */
        if ((s = ext_emit_ctx_reg(ib, NVMTL_R_02800C_DB_RENDER_OVERRIDE, 0x0000002Au)) != NVMTL_GFX11_EXT_OK) return s;
        if ((s = ext_emit_ctx_reg(ib, NVMTL_R_028010_DB_RENDER_OVERRIDE2, 0u)) != NVMTL_GFX11_EXT_OK) return s;
        if ((s = ext_emit_ctx_reg(ib, NVMTL_EXT_R_028ABC_DB_HTILE_SURFACE, 0u)) != NVMTL_GFX11_EXT_OK) return s;
        if ((s = ext_emit_ctx_reg(ib, NVMTL_EXT_R_028014_DB_HTILE_DATA_BASE, 0u)) != NVMTL_GFX11_EXT_OK) return s;
        const uint32_t depth_size = NVMTL_EXT_S_02801C_X_MAX(st->depth_width - 1u) |
                                    NVMTL_EXT_S_02801C_Y_MAX(st->depth_height - 1u);
        if ((s = ext_emit_ctx_reg(ib, NVMTL_EXT_R_02801C_DB_DEPTH_SIZE_XY, depth_size)) != NVMTL_GFX11_EXT_OK) return s;
        if ((s = ext_emit_ctx_reg(ib, NVMTL_EXT_R_02802C_DB_DEPTH_CLEAR, st->depth_clear_bits)) != NVMTL_GFX11_EXT_OK) return s;

        const uint32_t z_lo = (uint32_t)((st->depth_z_va >> 8) & 0xFFFFFFFFull);
        const uint32_t z_hi = NVMTL_EXT_S_028068_BASE_HI((uint32_t)((st->depth_z_va >> 40) & 0xFFull));
        const uint32_t z_base_lo[4] = { z_lo, 0u, z_lo, 0u };
        if ((s = ext_emit_ctx_reg_seq(ib, NVMTL_EXT_R_028048_DB_Z_READ_BASE, z_base_lo, 4u)) != NVMTL_GFX11_EXT_OK) return s;
        const uint32_t z_base_hi[5] = { z_hi, 0u, z_hi, 0u, 0u };
        if ((s = ext_emit_ctx_reg_seq(ib, NVMTL_EXT_R_028068_DB_Z_READ_BASE_HI, z_base_hi, 5u)) != NVMTL_GFX11_EXT_OK) return s;
    }
    return NVMTL_GFX11_EXT_OK;
}

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_emit_msaa_state(nvmtl_gfx11_ib *ib, const nvmtl_gfx11_ext_msaa_state *st)
{
    if (!ib || !ib->buf || !st) return NVMTL_GFX11_EXT_ERR_ARG;
    nvmtl_gfx11_ext_status s = nvmtl_gfx11_ext_validate_msaa_state(st);
    if (s != NVMTL_GFX11_EXT_OK) return s;

    const size_t need = st->depth_active ? (size_t)NVMTL_EXT_MSAA_STATE_DW_DEPTH_ACTIVE
                                         : (size_t)NVMTL_EXT_MSAA_STATE_DW_NO_DEPTH;
    if (ext_ib_reserve(ib, need) != NVMTL_GFX11_EXT_OK) return NVMTL_GFX11_EXT_ERR_OVERFLOW;

    const size_t saved = ib->ndw;
    s = ext_emit_msaa_raw(ib, st);
    if (s != NVMTL_GFX11_EXT_OK) {
        ib->ndw = saved;
        return s;
    }
    if (nvmtl_gfx11_ext_validate_msaa_ib(ib->buf + saved, need, st, NULL) != NVMTL_GFX11_EXT_OK) {
        ib->ndw = saved;
        return NVMTL_GFX11_EXT_ERR_VALIDATE;
    }
    return NVMTL_GFX11_EXT_OK;
}

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_emit_msaa_restore_1x(nvmtl_gfx11_ib *ib)
{
    if (!ib || !ib->buf) return NVMTL_GFX11_EXT_ERR_ARG;
    nvmtl_gfx11_ext_msaa_state st;
    nvmtl_gfx11_ext_status s = nvmtl_gfx11_ext_encode_msaa_state(1u, 1u, 1u, NULL, 0u, &st);
    if (s != NVMTL_GFX11_EXT_OK) return s;
    return nvmtl_gfx11_ext_emit_msaa_state(ib, &st);
}

/* ---- 4x -> 1x resolve descriptor, sequence and emitter ---------------------------------------------------------- */

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_validate_resolve(const nvmtl_gfx11_ext_resolve_desc *desc)
{
    if (!desc) return NVMTL_GFX11_EXT_ERR_ARG;

    nvmtl_gfx11_ext_status st = nvmtl_gfx11_ext_rt_validate(&desc->src);
    if (st != NVMTL_GFX11_EXT_OK) return st;
    st = nvmtl_gfx11_ext_rt_validate(&desc->dst);
    if (st != NVMTL_GFX11_EXT_OK) return st;

    if (desc->src.sample_count != 4u) return NVMTL_GFX11_EXT_ERR_MSAA;
    if (desc->dst.sample_count != 1u) return NVMTL_GFX11_EXT_ERR_MSAA;
    if (desc->src.format != desc->dst.format ||
        desc->src.width != desc->dst.width || desc->src.height != desc->dst.height)
        return NVMTL_GFX11_EXT_ERR_RESOLVE;

    const uint64_t src_min = nvmtl_gfx11_ext_rt_min_span_bytes(&desc->src);
    const uint64_t dst_min = nvmtl_gfx11_ext_rt_min_span_bytes(&desc->dst);
    if (desc->src_span_bytes < src_min || desc->dst_span_bytes < dst_min)
        return NVMTL_GFX11_EXT_ERR_RESOLVE;

    /* Reject 64-bit wrap or canonical-boundary crossing for either range. */
    if (desc->src_span_bytes - 1ull > UINT64_MAX - desc->src.gpu_va) return NVMTL_GFX11_EXT_ERR_RESOLVE;
    if (desc->dst_span_bytes - 1ull > UINT64_MAX - desc->dst.gpu_va) return NVMTL_GFX11_EXT_ERR_RESOLVE;
    const uint64_t src_lo = desc->src.gpu_va;
    const uint64_t src_hi = src_lo + desc->src_span_bytes - 1ull;
    const uint64_t dst_lo = desc->dst.gpu_va;
    const uint64_t dst_hi = dst_lo + desc->dst_span_bytes - 1ull;
    if (!ext_va_canonical(src_hi) || !ext_va_canonical(dst_hi))
        return NVMTL_GFX11_EXT_ERR_RESOLVE;

    /* Byte-range aliasing check (both ranges are half-open, non-overflowing). */
    if (src_lo < dst_hi + 1ull && dst_lo < src_hi + 1ull)
        return NVMTL_GFX11_EXT_ERR_RESOLVE;
    return NVMTL_GFX11_EXT_OK;
}

static nvmtl_gfx11_ext_status ext_map_render_status(nvmtl_gfx11_render_status st)
{
    if (st == NVMTL_GFX11_RENDER_OK) return NVMTL_GFX11_EXT_OK;
    if (st == NVMTL_GFX11_RENDER_ERR_OVERFLOW) return NVMTL_GFX11_EXT_ERR_OVERFLOW;
    if (st == NVMTL_GFX11_RENDER_ERR_ARG) return NVMTL_GFX11_EXT_ERR_ARG;
    return NVMTL_GFX11_EXT_ERR_VALIDATE;
}

/* Raw resolve sequence (139 dwords): 1x restore + CB0(dst) + viewport/scissor + fullscreen triangle + CB flush.
 * Caller binds sampling PS / NGG-VS state outside this slice (or prepends pipeline state). */
static nvmtl_gfx11_ext_status ext_emit_resolve_raw(nvmtl_gfx11_ib *ib,
                                                   const nvmtl_gfx11_ext_resolve_desc *desc)
{
    nvmtl_gfx11_ext_status s;

    /* 1. Clean 1x cold-state restore (42 dw). */
    nvmtl_gfx11_ext_msaa_state st_1x;
    if ((s = nvmtl_gfx11_ext_encode_msaa_state(1u, 1u, 1u, NULL, 0u, &st_1x)) != NVMTL_GFX11_EXT_OK) return s;
    if ((s = ext_emit_msaa_raw(ib, &st_1x)) != NVMTL_GFX11_EXT_OK) return s;

    /* 2. CB0 for the 1x destination (44 dw). */
    const nvmtl_gfx11_ext_format_info *fi = ext_format_entry(desc->dst.format);
    if (!fi) return NVMTL_GFX11_EXT_ERR_FORMAT;
    if ((s = ext_emit_cb0_raw(ib, &desc->dst, fi, NVMTL_GFX11_BLEND_OPAQUE,
                              NVMTL_V_028714_SPI_SHADER_FP16_ABGR, NULL)) != NVMTL_GFX11_EXT_OK)
        return s;

    /* 3. Viewport + scissor (24 dw). */
    nvmtl_gfx11_render_status rst = nvmtl_gfx11_emit_viewport_scissor(ib, desc->dst.width, desc->dst.height);
    if (rst != NVMTL_GFX11_RENDER_OK) return ext_map_render_status(rst);

    /* 4. Primitive topology: VGT_PRIMITIVE_TYPE=TRILIST (UCONFIG idx=1) + VGT_GS_OUT_PRIM_TYPE=TRISTRIP. */
    if ((s = ext_emit_ucfg_reg_idx(ib, NVMTL_R_030908_VGT_PRIMITIVE_TYPE, 1u,
                                   NVMTL_EXT_V_008958_DI_PT_TRILIST)) != NVMTL_GFX11_EXT_OK) return s;
    if ((s = ext_emit_ucfg_reg(ib, NVMTL_R_030998_VGT_GS_OUT_PRIM_TYPE,
                               NVMTL_S_030998_OUTPRIM_TYPE(NVMTL_V_030998_TRISTRIP))) != NVMTL_GFX11_EXT_OK) return s;

    /* 5. NUM_INSTANCES(1) + fullscreen triangle DRAW_INDEX_AUTO (5 dw). */
    if (ext_ib_reserve(ib, 5u) != NVMTL_GFX11_EXT_OK) return NVMTL_GFX11_EXT_ERR_OVERFLOW;
    ext_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_NUM_INSTANCES, 1u));
    ext_ib_push(ib, 1u);
    ext_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO, 2u));
    ext_ib_push(ib, 3u);
    ext_ib_push(ib, NVMTL_V_0287F0_DI_SRC_SEL_AUTO_INDEX);

    /* 6. Post-draw CB + GL2 PWS flush (18 dw). */
    rst = nvmtl_gfx11_emit_cb_flush(ib);
    if (rst != NVMTL_GFX11_RENDER_OK) return ext_map_render_status(rst);

    return NVMTL_GFX11_EXT_OK;
}

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_emit_resolve(nvmtl_gfx11_ib *ib,
                                                    const nvmtl_gfx11_ext_resolve_desc *desc,
                                                    uint32_t *ndw_out)
{
    if (!ib || !ib->buf) return NVMTL_GFX11_EXT_ERR_ARG;
    if (ndw_out) *ndw_out = 0u;
    if (!desc) return NVMTL_GFX11_EXT_ERR_ARG;

    nvmtl_gfx11_ext_status st = nvmtl_gfx11_ext_validate_resolve(desc);
    if (st != NVMTL_GFX11_EXT_OK) return st;
    if (ext_ib_reserve(ib, NVMTL_EXT_RESOLVE_DW) != NVMTL_GFX11_EXT_OK) return NVMTL_GFX11_EXT_ERR_OVERFLOW;

    const size_t saved = ib->ndw;
    st = ext_emit_resolve_raw(ib, desc);
    if (st != NVMTL_GFX11_EXT_OK) {
        ib->ndw = saved;
        return st;
    }
    if (ib->ndw - saved != (size_t)NVMTL_EXT_RESOLVE_DW) {
        ib->ndw = saved;
        return NVMTL_GFX11_EXT_ERR_VALIDATE;
    }
    if (nvmtl_gfx11_ext_validate_resolve_ib(ib->buf + saved, NVMTL_EXT_RESOLVE_DW, desc, NULL) != NVMTL_GFX11_EXT_OK) {
        ib->ndw = saved;
        return NVMTL_GFX11_EXT_ERR_VALIDATE;
    }
    if (ndw_out) *ndw_out = NVMTL_EXT_RESOLVE_DW;
    return NVMTL_GFX11_EXT_OK;
}

/* ---- Instanced & Indirect draw PM4 ----------------------------------------------------------------------------- */

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_emit_num_instances(nvmtl_gfx11_ib *ib,
                                                          uint32_t instance_count,
                                                          uint32_t *ndw_out)
{
    if (!ib || !ib->buf) return NVMTL_GFX11_EXT_ERR_ARG;
    if (ndw_out) *ndw_out = 0u;
    if (instance_count == 0u)
        return NVMTL_GFX11_EXT_OK; /* Clean no-op: never silently rewrite 0 -> 1. */
    if (ext_ib_reserve(ib, 2u) != NVMTL_GFX11_EXT_OK) return NVMTL_GFX11_EXT_ERR_OVERFLOW;
    ext_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_NUM_INSTANCES, 1u));
    ext_ib_push(ib, instance_count);
    if (ndw_out) *ndw_out = 2u;
    return NVMTL_GFX11_EXT_OK;
}

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_emit_draw_offsets(nvmtl_gfx11_ib *ib,
                                                         uint32_t base_vertex,
                                                         uint32_t base_instance,
                                                         uint32_t vs_user_data_slot,
                                                         uint32_t *ndw_out)
{
    if (!ib || !ib->buf) return NVMTL_GFX11_EXT_ERR_ARG;
    if (ndw_out) *ndw_out = 0u;
    if (vs_user_data_slot > NVMTL_EXT_USER_DATA_GS_SLOT_MAX) return NVMTL_GFX11_EXT_ERR_ARG;
    if (ext_ib_reserve(ib, 10u) != NVMTL_GFX11_EXT_OK) return NVMTL_GFX11_EXT_ERR_OVERFLOW;

    const size_t saved = ib->ndw;
    nvmtl_gfx11_ext_status s;
    if ((s = ext_emit_ucfg_reg(ib, NVMTL_R_030928_GE_INDX_OFFSET, base_vertex)) != NVMTL_GFX11_EXT_OK) goto fail;
    if ((s = ext_emit_ucfg_reg(ib, NVMTL_R_030968_VGT_INSTANCE_BASE_ID, base_instance)) != NVMTL_GFX11_EXT_OK) goto fail;

    /* NGG-VS user SGPR pair at SPI_SHADER_USER_DATA_GS_0 + slot*4 (USER_DATA_GS_0 == s8 with the
     * s[0:1] ring_offsets prefix; never touches legacy VS 0xB100..0xB1FF or >16 user SGPRs). */
    const uint32_t pair[2] = { base_vertex, base_instance };
    const uint32_t reg = NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + vs_user_data_slot * 4u;
    if ((s = ext_emit_sh_reg_seq(ib, reg, pair, 2u)) != NVMTL_GFX11_EXT_OK) goto fail;

    if (ndw_out) *ndw_out = 10u;
    return NVMTL_GFX11_EXT_OK;
fail:
    ib->ndw = saved;
    return s;
}

static int ext_is_indexed_indirect(const nvmtl_gfx11_ext_indirect_desc *desc)
{
    return desc->index_type == NVMTL_GFX11_INDEX_UINT16 || desc->index_type == NVMTL_GFX11_INDEX_UINT32;
}

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_emit_indirect_draw(nvmtl_gfx11_ib *ib,
                                                          const nvmtl_gfx11_ext_indirect_desc *desc,
                                                          uint32_t *ndw_out);

/* Validation shared by public API and emit/validate helpers. */
static nvmtl_gfx11_ext_status ext_validate_indirect_desc(const nvmtl_gfx11_ext_indirect_desc *desc)
{
    if (!desc) return NVMTL_GFX11_EXT_ERR_ARG;

    const int indexed = ext_is_indexed_indirect(desc);
    if (desc->index_type != NVMTL_GFX11_INDEX_NONE &&
        desc->index_type != NVMTL_GFX11_INDEX_UINT16 &&
        desc->index_type != NVMTL_GFX11_INDEX_UINT32)
        return NVMTL_GFX11_EXT_ERR_INDIRECT;

    if (!ext_is_valid_va(desc->buffer_va, 4ull))
        return NVMTL_GFX11_EXT_ERR_INDIRECT;
    if (desc->buffer_size == 0ull || desc->buffer_size > UINT64_MAX - desc->buffer_va)
        return NVMTL_GFX11_EXT_ERR_INDIRECT;
    if (!ext_va_canonical(desc->buffer_va + desc->buffer_size - 1ull))
        return NVMTL_GFX11_EXT_ERR_INDIRECT;

    if ((desc->offset_bytes & 3u) != 0u || (desc->stride_bytes & 3u) != 0u)
        return NVMTL_GFX11_EXT_ERR_INDIRECT;
    if (desc->vs_user_data_slot > NVMTL_EXT_USER_DATA_GS_SLOT_MAX)
        return NVMTL_GFX11_EXT_ERR_INDIRECT;

    const uint64_t record_bytes = indexed ? (uint64_t)NVMTL_EXT_DRAW_INDEX_INDIRECT_RECORD_BYTES
                                          : (uint64_t)NVMTL_EXT_DRAW_INDIRECT_RECORD_BYTES;
    if ((uint64_t)desc->stride_bytes < record_bytes)
        return NVMTL_GFX11_EXT_ERR_INDIRECT;
    if ((uint64_t)desc->draw_count > (uint64_t)NVMTL_EXT_MAX_INDIRECT_DRAWS)
        return NVMTL_GFX11_EXT_ERR_INDIRECT;
    if ((uint64_t)desc->offset_bytes > desc->buffer_size)
        return NVMTL_GFX11_EXT_ERR_INDIRECT;

    if (desc->draw_count > 0u) {
        const uint64_t count_m1 = (uint64_t)desc->draw_count - 1ull;
        if (count_m1 != 0ull && (uint64_t)desc->stride_bytes > UINT64_MAX / count_m1)
            return NVMTL_GFX11_EXT_ERR_INDIRECT;
        const uint64_t max_delta = (uint64_t)desc->stride_bytes * count_m1;
        const uint64_t remain = desc->buffer_size - (uint64_t)desc->offset_bytes;
        if (max_delta > remain) return NVMTL_GFX11_EXT_ERR_INDIRECT;
        if (record_bytes > remain - max_delta) return NVMTL_GFX11_EXT_ERR_INDIRECT;

        const uint64_t base_low = desc->buffer_va & 7ull;
        const uint64_t last_data_offset = base_low + (uint64_t)desc->offset_bytes + max_delta;
        if (last_data_offset > 0xFFFFFFFFull) return NVMTL_GFX11_EXT_ERR_INDIRECT;
    }

    if (indexed) {
        const uint64_t index_size = (desc->index_type == NVMTL_GFX11_INDEX_UINT32) ? 4ull : 2ull;
        if (!ext_is_valid_va(desc->index_buffer_va, index_size))
            return NVMTL_GFX11_EXT_ERR_INDIRECT;
        if (desc->index_buffer_size == 0ull || (desc->index_buffer_size % index_size) != 0ull)
            return NVMTL_GFX11_EXT_ERR_INDIRECT;
        if (desc->index_buffer_va > UINT64_MAX - desc->index_buffer_size)
            return NVMTL_GFX11_EXT_ERR_INDIRECT;
        if (desc->index_buffer_size > 0xFFFFFFFFull * index_size)
            return NVMTL_GFX11_EXT_ERR_INDIRECT;
        if (!ext_va_canonical(desc->index_buffer_va + desc->index_buffer_size - 1ull))
            return NVMTL_GFX11_EXT_ERR_INDIRECT;
    }
    return NVMTL_GFX11_EXT_OK;
}

/* Raw indirect emitter: assumes descriptor validated and capacity reserved. */
static nvmtl_gfx11_ext_status ext_emit_indirect_raw(nvmtl_gfx11_ib *ib,
                                                    const nvmtl_gfx11_ext_indirect_desc *desc,
                                                    uint32_t *ndw_out)
{
    const int indexed = ext_is_indexed_indirect(desc);
    uint32_t ndw = 0u;
    nvmtl_gfx11_ext_status s;

    if (indexed) {
        const uint32_t hw_index = (desc->index_type == NVMTL_GFX11_INDEX_UINT32)
                                      ? NVMTL_EXT_V_03090C_VGT_INDEX_32
                                      : NVMTL_EXT_V_03090C_VGT_INDEX_16;
        if ((s = ext_emit_ucfg_reg_idx(ib, NVMTL_EXT_R_03090C_VGT_INDEX_TYPE, NVMTL_EXT_V_7A1_INDEX_TYPE,
                                       hw_index)) != NVMTL_GFX11_EXT_OK) return s;
        if (ext_ib_reserve(ib, 3u) != NVMTL_GFX11_EXT_OK) return NVMTL_GFX11_EXT_ERR_OVERFLOW;
        ext_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_EXT_PKT3_INDEX_BASE, 2u));
        ext_ib_push(ib, (uint32_t)(desc->index_buffer_va & 0xFFFFFFFFull));
        ext_ib_push(ib, (uint32_t)(desc->index_buffer_va >> 32));

        const uint64_t index_size = (desc->index_type == NVMTL_GFX11_INDEX_UINT32) ? 4ull : 2ull;
        if (ext_ib_reserve(ib, 2u) != NVMTL_GFX11_EXT_OK) return NVMTL_GFX11_EXT_ERR_OVERFLOW;
        ext_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_EXT_PKT3_INDEX_BUFFER_SIZE, 1u));
        ext_ib_push(ib, (uint32_t)(desc->index_buffer_size / index_size));
        ndw += 8u;
    }

    /* SET_BASE base_index=1 (radv_emit_indirect_buffer / si_state_draw.cpp:1588) with 8B-aligned VA;
     * a 4B-aligned buffer_va residual is folded into each DRAW_*_INDIRECT data_offset. */
    const uint64_t hw_base = desc->buffer_va & ~7ull;
    const uint64_t base_low = desc->buffer_va & 7ull;
    if (ext_ib_reserve(ib, 4u) != NVMTL_GFX11_EXT_OK) return NVMTL_GFX11_EXT_ERR_OVERFLOW;
    ext_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_EXT_PKT3_SET_BASE, 3u));
    ext_ib_push(ib, NVMTL_EXT_SET_BASE_INDEX_GRAPHICS);
    ext_ib_push(ib, (uint32_t)(hw_base & 0xFFFFFFFFull));
    ext_ib_push(ib, (uint32_t)(hw_base >> 32));
    ndw += 4u;

    const uint32_t loc = NVMTL_EXT_GS_USER_DATA0_LOC + desc->vs_user_data_slot;
    for (uint32_t i = 0u; i < desc->draw_count; i++) {
        if (ext_ib_reserve(ib, 5u) != NVMTL_GFX11_EXT_OK) return NVMTL_GFX11_EXT_ERR_OVERFLOW;
        const uint64_t off64 = base_low + (uint64_t)desc->offset_bytes +
                               (uint64_t)i * (uint64_t)desc->stride_bytes;
        const uint32_t data_offset = (uint32_t)off64;
        if (indexed) {
            ext_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_EXT_PKT3_DRAW_INDEX_INDIRECT, NVMTL_EXT_DRAW_INDEX_INDIRECT_PAYLOAD_DW));
            ext_ib_push(ib, data_offset);
            ext_ib_push(ib, loc & 0xFFFFu);         /* BASE_VTX_LOC, START_INDX_LOC=0 */
            ext_ib_push(ib, (loc + 1u) & 0xFFFFu);  /* START_INST_LOC, START_INDX_ENABLE=0 */
            ext_ib_push(ib, NVMTL_EXT_V_0287F0_DI_SRC_SEL_DMA);
        } else {
            ext_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_EXT_PKT3_DRAW_INDIRECT, NVMTL_EXT_DRAW_INDIRECT_PAYLOAD_DW));
            ext_ib_push(ib, data_offset);
            ext_ib_push(ib, loc & 0xFFFFu);         /* START_VTX_LOC */
            ext_ib_push(ib, (loc + 1u) & 0xFFFFu);  /* START_INST_LOC */
            ext_ib_push(ib, NVMTL_EXT_V_0287F0_DI_SRC_SEL_AUTO_INDEX);
        }
        ndw += 5u;
    }
    if (ndw_out) *ndw_out = ndw;
    return NVMTL_GFX11_EXT_OK;
}

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_emit_indirect_draw(nvmtl_gfx11_ib *ib,
                                                          const nvmtl_gfx11_ext_indirect_desc *desc,
                                                          uint32_t *ndw_out)
{
    if (!ib || !ib->buf) return NVMTL_GFX11_EXT_ERR_ARG;
    if (ndw_out) *ndw_out = 0u;
    if (!desc) return NVMTL_GFX11_EXT_ERR_ARG;

    nvmtl_gfx11_ext_status s = ext_validate_indirect_desc(desc);
    if (s != NVMTL_GFX11_EXT_OK) return s;
    if (desc->draw_count == 0u)
        return NVMTL_GFX11_EXT_OK; /* Clean no-op: emit 0 dwords, IB untouched. */

    const int indexed = ext_is_indexed_indirect(desc);
    const size_t need = (indexed ? 12u : 4u) + (size_t)desc->draw_count * 5u;
    if (ext_ib_reserve(ib, need) != NVMTL_GFX11_EXT_OK) return NVMTL_GFX11_EXT_ERR_OVERFLOW;

    const size_t saved = ib->ndw;
    uint32_t ndw = 0u;
    s = ext_emit_indirect_raw(ib, desc, &ndw);
    if (s != NVMTL_GFX11_EXT_OK) {
        ib->ndw = saved;
        return s;
    }
    if (ndw != (uint32_t)need) {
        ib->ndw = saved;
        return NVMTL_GFX11_EXT_ERR_VALIDATE;
    }
    if (nvmtl_gfx11_ext_validate_indirect_ib(ib->buf + saved, ndw, desc, NULL) != NVMTL_GFX11_EXT_OK) {
        ib->ndw = saved;
        return NVMTL_GFX11_EXT_ERR_VALIDATE;
    }
    if (ndw_out) *ndw_out = ndw;
    return NVMTL_GFX11_EXT_OK;
}

/* ---- Strict fail-closed CP packet-walk validator ----------------------------------------------------------------- */

typedef struct {
    int full_pipeline;
    int require_draw;
    int require_post_draw_flush;
    int check_msaa;
} ext_walk_opts;

typedef struct {
    /* CB0 state */
    int saw_cb0_lo, saw_cb0_ext, saw_cb0_info, saw_cb0_attrib2, saw_cb0_attrib3;
    uint32_t cb0_base_lo, cb0_base_ext;
    uint32_t cb_color0_info;
    uint32_t cb_color0_attrib;
    uint32_t cb_color0_attrib2;
    uint32_t cb_color0_attrib3;
    /* MSAA / depth state */
    uint32_t pa_sc_aa_config;
    uint32_t pa_sc_mode_cntl_0;
    uint32_t db_eqaa;
    uint32_t db_alpha_to_mask;
    uint32_t db_z_info;
    uint32_t db_stencil_info;
    uint32_t sample_locs[4];
    uint32_t centroid[2];
    uint32_t aa_mask[2];
    int saw_db_z_read_lo, saw_db_z_write_lo;
    int saw_db_z_read_hi, saw_db_z_write_hi;
    uint32_t db_z_read_lo, db_z_write_lo;
    uint32_t db_z_read_hi, db_z_write_hi;
    uint32_t restore_mask;
    /* pipeline state */
    int saw_context_control;
    int saw_es_pgm, saw_gs_rsrc1, saw_gs_rsrc2, saw_vgt_stages_ngg, saw_ge_cntl;
    int saw_ps_pgm, saw_ps_rsrc1, saw_ps_rsrc2, saw_ps_in_ctrl, saw_col_fmt;
    int saw_vgt_prim, saw_out_prim;
    int saw_num_instances;
    int saw_set_base;
    int saw_vgt_index_type;
    int saw_index_base;
    int saw_index_buffer_size;
    uint32_t gs_ud_mask; /* bit N = SPI_SHADER_USER_DATA_GS_N written */
    /* flush tracking */
    int pending_release;
    int pending_acquire;
    int group_had_release;
    int local_release_gl2_wb;
    int indirect_indexed_count;
    int indirect_nonindexed_count;
    int saw_legacy_vs;
} ext_walk_state;

static nvmtl_gfx11_ext_status ext_fail(nvmtl_gfx11_ext_draw_validate_info *info, uint32_t dw, const char *reason)
{
    info->first_bad_dw = dw;
    info->error_reason = reason;
    return NVMTL_GFX11_EXT_ERR_VALIDATE;
}

static int ext_cb_info_format_supported(uint32_t cb_info)
{
    const uint32_t fmt = cb_info & 0x1Fu;
    const uint32_t ntype = (cb_info >> 8) & 0x7u;
    switch (fmt) {
    case NVMTL_EXT_V_028C70_COLOR_8:
    case NVMTL_EXT_V_028C70_COLOR_16:
    case NVMTL_EXT_V_028C70_COLOR_8_8:
    case NVMTL_EXT_V_028C70_COLOR_32:
    case NVMTL_EXT_V_028C70_COLOR_16_16:
    case NVMTL_EXT_V_028C70_COLOR_2_10_10_10:
    case NVMTL_EXT_V_028C70_COLOR_8_8_8_8:
    case NVMTL_EXT_V_028C70_COLOR_32_32:
    case NVMTL_EXT_V_028C70_COLOR_16_16_16_16:
    case 14u: /* V_028C70_COLOR_32_32_32_32 (RGBA32F; emitted by G2, accepted for compatibility) */
        break;
    default:
        return 0;
    }
    /* Only UNORM / SRGB / FLOAT number types are produced by this stack's CB emitters. */
    return ntype == NVMTL_V_028C70_NUMBER_UNORM ||
           ntype == NVMTL_EXT_V_028C70_NUMBER_SRGB ||
           ntype == NVMTL_EXT_V_028C70_NUMBER_FLOAT;
}

static int ext_walk_cb0_valid(const ext_walk_state *ws)
{
    if (!ws->saw_cb0_lo || !ws->saw_cb0_ext || !ws->saw_cb0_info ||
        !ws->saw_cb0_attrib2 || !ws->saw_cb0_attrib3)
        return 0;
    if (ws->cb_color0_attrib3 != NVMTL_EXT_CB_COLOR0_ATTRIB3_VAL)
        return 0;
    if (!ext_cb_info_format_supported(ws->cb_color0_info))
        return 0;
    const uint64_t base_256b = (uint64_t)ws->cb0_base_lo | ((uint64_t)(ws->cb0_base_ext & 0xFFu) << 32);
    const uint64_t va = base_256b << 8;
    return ext_is_valid_va48(va, NVMTL_GFX11_RT_BASE_ALIGN);
}

static int ext_walk_ngg_ok(const ext_walk_state *ws)
{
    return ws->saw_es_pgm && ws->saw_gs_rsrc1 && ws->saw_gs_rsrc2 &&
           ws->saw_vgt_stages_ngg && ws->saw_ge_cntl;
}

static int ext_walk_ps_ok(const ext_walk_state *ws)
{
    return ws->saw_ps_pgm && ws->saw_ps_rsrc1 && ws->saw_ps_rsrc2 &&
           ws->saw_ps_in_ctrl && ws->saw_col_fmt;
}

static uint32_t ext_pws_release_w1_expected(uint32_t eop_event)
{
    return NVMTL_GFX11_S_491_EVENT_TYPE(eop_event) |
           NVMTL_GFX11_S_491_EVENT_INDEX(NVMTL_GFX11_V_491_END_OF_PIPE) |
           NVMTL_GFX11_S_491_GLM_WB(1u) |
           NVMTL_GFX11_S_491_GLM_INV(1u) |
           NVMTL_GFX11_S_491_GLV_INV(1u) |
           NVMTL_GFX11_S_491_GL1_INV(1u) |
           NVMTL_GFX11_S_491_GL2_INV(1u) |
           NVMTL_GFX11_S_491_GL2_WB(1u) |
           NVMTL_GFX11_S_491_SEQ(NVMTL_GFX11_V_491_SEQ_FORWARD) |
           NVMTL_GFX11_S_491_PWS_ENABLE(1u);
}

static nvmtl_gfx11_ext_status ext_walk_check_msaa(nvmtl_gfx11_ext_draw_validate_info *info,
                                                  const ext_walk_state *ws, uint32_t pos)
{
    const uint32_t attrib = ws->cb_color0_attrib;
    if ((attrib & ~0x7u) != 0u)
        return ext_fail(info, pos, "CB_COLOR0_ATTRIB has unsupported GFX11 bits set");
    const uint32_t log2 = attrib & 0x3u;
    const uint32_t zfmt = ws->db_z_info & 0x3u;

    if ((ws->db_stencil_info & (0x1u | (0x1Fu << 4))) != 0u)
        return ext_fail(info, pos, "DB_STENCIL_INFO stencil format/SW_MODE unsupported in MSAA state (must be stencil-invalid)");

    if (log2 == 0u) {
        if (ws->pa_sc_aa_config != NVMTL_EXT_PA_SC_AA_CONFIG_1X)
            return ext_fail(info, pos, "1x state requires PA_SC_AA_CONFIG=0");
        if ((ws->pa_sc_mode_cntl_0 & ~0x23u) != 0u || (ws->pa_sc_mode_cntl_0 & 1u) != 0u)
            return ext_fail(info, pos, "1x state requires PA_SC_MODE_CNTL_0 with MSAA disabled and no unexpected bits");
        if (ws->db_eqaa != NVMTL_EXT_DB_EQAA_BASE)
            return ext_fail(info, pos, "1x state requires DB_EQAA=0x00130000");
        if (ws->db_alpha_to_mask != NVMTL_EXT_DB_ALPHA_TO_MASK_1X)
            return ext_fail(info, pos, "1x state requires DB_ALPHA_TO_MASK=0");
        for (int i = 0; i < 4; i++) {
            if (ws->sample_locs[i] != NVMTL_EXT_SAMPLE_LOCS_1X)
                return ext_fail(info, pos, "1x state requires PA_SC_AA_SAMPLE_LOCS_PIXEL_*=0 (no stale 4x locations)");
        }
        if (ws->centroid[0] != NVMTL_EXT_CENTROID_PRIORITY_1X || ws->centroid[1] != NVMTL_EXT_CENTROID_PRIORITY_1X)
            return ext_fail(info, pos, "1x state requires PA_SC_CENTROID_PRIORITY_*=0");
        if (zfmt == NVMTL_EXT_V_028040_Z_INVALID) {
            if (ws->db_z_info != NVMTL_EXT_DB_Z_INFO_NULL_1X)
                return ext_fail(info, pos, "1x null-DS DB_Z_INFO must be 0 (Z_INVALID, NUM_SAMPLES=0)");
        } else if (zfmt == NVMTL_EXT_V_028040_Z_32_FLOAT) {
            if (ws->db_z_info != NVMTL_EXT_DB_Z_INFO_D32F_1X)
                return ext_fail(info, pos, "1x D32F DB_Z_INFO must be SW_MODE=24 + ITERATE_256 (0x00100183)");
        } else {
            return ext_fail(info, pos, "unsupported DB_Z_INFO depth format (only Z_INVALID and Z_32_FLOAT accepted)");
        }
        info->sample_count = 1u;
        if (ws->restore_mask != 0u)
            info->saw_msaa_1x_state = 1;
    } else if (log2 == 2u) {
        if (ws->pa_sc_aa_config != NVMTL_EXT_PA_SC_AA_CONFIG_4X)
            return ext_fail(info, pos, "4x state requires PA_SC_AA_CONFIG=0x2020C002");
        if (ws->pa_sc_mode_cntl_0 != NVMTL_EXT_PA_SC_MODE_CNTL_0_4X)
            return ext_fail(info, pos, "4x state requires PA_SC_MODE_CNTL_0=0x23 (ALT_RBS|VPORT_SCISSOR|MSAA)");
        if (ws->db_eqaa != NVMTL_EXT_DB_EQAA_4X)
            return ext_fail(info, pos, "4x state requires DB_EQAA=0x00132202");
        if (ws->db_alpha_to_mask != NVMTL_EXT_DB_ALPHA_TO_MASK_4X)
            return ext_fail(info, pos, "4x state requires DB_ALPHA_TO_MASK=0x00018700");
        for (int i = 0; i < 4; i++) {
            if (ws->sample_locs[i] != NVMTL_EXT_SAMPLE_LOCS_4X)
                return ext_fail(info, pos, "4x state requires standard sample locations 0x622AE6AE");
        }
        if (ws->centroid[0] != NVMTL_EXT_CENTROID_PRIORITY_4X || ws->centroid[1] != NVMTL_EXT_CENTROID_PRIORITY_4X)
            return ext_fail(info, pos, "4x state requires centroid priority 0x32103210");
        if (zfmt == NVMTL_EXT_V_028040_Z_INVALID) {
            if (ws->db_z_info != NVMTL_EXT_DB_Z_INFO_NULL_4X)
                return ext_fail(info, pos, "4x null-DS DB_Z_INFO must encode NUM_SAMPLES=2 (0x00000008)");
        } else if (zfmt == NVMTL_EXT_V_028040_Z_32_FLOAT) {
            if (ws->db_z_info != NVMTL_EXT_DB_Z_INFO_D32F_4X)
                return ext_fail(info, pos, "4x D32F DB_Z_INFO must be SW_MODE=24 + NUM_SAMPLES=2 + ITERATE_256 (0x0010018B)");
        } else {
            return ext_fail(info, pos, "unsupported DB_Z_INFO depth format (only Z_INVALID and Z_32_FLOAT accepted)");
        }
        info->sample_count = 4u;
        info->saw_msaa_4x = 1;
    } else {
        return ext_fail(info, pos, "CB_COLOR0_ATTRIB NUM_FRAGMENTS must be 0 (1x) or 2 (4x)");
    }

    if (zfmt == NVMTL_EXT_V_028040_Z_32_FLOAT) {
        if (!ws->saw_db_z_read_lo || !ws->saw_db_z_write_lo || !ws->saw_db_z_read_hi || !ws->saw_db_z_write_hi)
            return ext_fail(info, pos, "D32F depth active without DB_Z_READ/WRITE_BASE (+HI) state");
        if (ws->db_z_read_lo != ws->db_z_write_lo ||
            (ws->db_z_read_hi & 0xFFu) != (ws->db_z_write_hi & 0xFFu))
            return ext_fail(info, pos, "D32F DB_Z_READ_BASE and DB_Z_WRITE_BASE mismatch");
        const uint64_t base_256b = (uint64_t)ws->db_z_read_lo | ((uint64_t)(ws->db_z_read_hi & 0xFFu) << 32);
        const uint64_t zva = base_256b << 8;
        if (!ext_is_valid_va48(zva, NVMTL_EXT_DB_VA_ALIGN))
            return ext_fail(info, pos, "D32F DB_Z_BASE invalid, zero, not 64 KiB aligned, or non-canonical");
    }

    /* Mirror live sample state into info. */
    info->last_cb_color0_attrib = attrib;
    info->last_cb_color0_attrib2 = ws->cb_color0_attrib2;
    info->last_cb_color0_attrib3 = ws->cb_color0_attrib3;
    info->last_cb_color0_info = ws->cb_color0_info;
    info->last_pa_sc_aa_config = ws->pa_sc_aa_config;
    info->last_pa_sc_mode_cntl_0 = ws->pa_sc_mode_cntl_0;
    info->last_db_eqaa = ws->db_eqaa;
    info->last_db_alpha_to_mask = ws->db_alpha_to_mask;
    info->last_db_z_info = ws->db_z_info;
    info->last_db_stencil_info = ws->db_stencil_info;
    info->last_sample_locs_x0y0 = ws->sample_locs[0];
    info->last_sample_locs_x1y0 = ws->sample_locs[1];
    info->last_sample_locs_x0y1 = ws->sample_locs[2];
    info->last_sample_locs_x1y1 = ws->sample_locs[3];
    info->last_centroid_priority_0 = ws->centroid[0];
    info->last_centroid_priority_1 = ws->centroid[1];
    return NVMTL_GFX11_EXT_OK;
}

static void ext_walk_init_state(ext_walk_state *ws)
{
    memset(ws, 0, sizeof(*ws));
    ws->pa_sc_mode_cntl_0 = 0x00000002u; /* matches render.c 1x preamble baseline */
    ws->db_eqaa = NVMTL_EXT_DB_EQAA_BASE;
    ws->aa_mask[0] = NVMTL_EXT_AA_MASK_ALL;
    ws->aa_mask[1] = NVMTL_EXT_AA_MASK_ALL;
}

static nvmtl_gfx11_ext_status ext_walk_ib(const uint32_t *ib, size_t ndw,
                                          const ext_walk_opts *opts,
                                          nvmtl_gfx11_ext_draw_validate_info *info,
                                          ext_walk_state *ws_out)
{
    ext_walk_state ws_local;
    ext_walk_state *ws = &ws_local;
    ext_walk_init_state(ws);
    memset(info, 0, sizeof(*info));
    info->last_vgt_index_type = 0xFFFFFFFFu;

    if (!ib || ndw == 0u)
        return ext_fail(info, 0u, "empty or null IB");

    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        if ((hdr >> 30) != NVMTL_GFX11_PKT3_TYPE3)
            return ext_fail(info, (uint32_t)pos, "non-Type3 PM4 packet");
        if ((hdr & NVMTL_GFX11_PKT3_SHADER_TYPE_COMPUTE) != 0u)
            return ext_fail(info, (uint32_t)pos, "compute/MEC shader_type bit set on IP_GFX render IB");
        if ((hdr & 0x000000FCu) != 0u)
            return ext_fail(info, (uint32_t)pos, "reserved header bits set");

        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload_dw = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if ((size_t)payload_dw > ndw - (pos + 1u))
            return ext_fail(info, (uint32_t)pos, "truncated packet exceeds IB length");

        info->packet_count++;

        switch (op) {
        case NVMTL_GFX11_PKT3_NOP:
            break;

        case NVMTL_GFX11_PKT3_CONTEXT_CONTROL:
            if (payload_dw != 2u)
                return ext_fail(info, (uint32_t)pos, "CONTEXT_CONTROL must have 2 payload dwords");
            if (info->saw_draw)
                return ext_fail(info, (uint32_t)pos, "CONTEXT_CONTROL emitted after draw");
            ws->saw_context_control = 1;
            break;

        case NVMTL_GFX11_PKT3_CLEAR_STATE:
            return ext_fail(info, (uint32_t)pos, "PKT3_CLEAR_STATE unsupported on GFX11");

        case NVMTL_GFX11_PKT3_DISPATCH_DIRECT:
        case NVMTL_GFX11_PKT3_DISPATCH_INDIRECT:
        case NVMTL_GFX11_PKT3_SET_SH_REG_INDEX:
            return ext_fail(info, (uint32_t)pos, "MEC/compute-only packet rejected on IP_GFX render IB");

        case NVMTL_EXT_PKT3_INDEX_TYPE_LEGACY:
            return ext_fail(info, (uint32_t)pos, "legacy GFX6-8 PKT3_INDEX_TYPE rejected on GFX11 (use R_03090C)");

        case NVMTL_GFX11_PKT3_SET_CONTEXT_REG: {
            if (payload_dw < 2u)
                return ext_fail(info, (uint32_t)pos, "SET_CONTEXT_REG needs reg offset + >=1 value");
            const uint32_t raw_idx = ib[pos + 1u];
            if ((raw_idx & 0x0FFF0000u) != 0u)
                return ext_fail(info, (uint32_t)pos, "SET_CONTEXT_REG reserved index bits set");
            const uint32_t nvals = payload_dw - 1u;
            const uint32_t base_reg = NVMTL_GFX11_CONTEXT_REG_BASE + ((raw_idx & 0xFFFFu) << 2);
            if (base_reg < NVMTL_GFX11_CONTEXT_REG_BASE || base_reg + nvals * 4u > NVMTL_GFX11_CONTEXT_REG_END)
                return ext_fail(info, (uint32_t)pos, "SET_CONTEXT_REG address out of context space");

            info->context_reg_writes += nvals;
            for (uint32_t i = 0u; i < nvals; i++) {
                const uint32_t r = base_reg + i * 4u;
                const uint32_t v = ib[pos + 2u + i];

                if (r == EXT_R_028C60_CB_COLOR0_BASE) {
                    ws->cb0_base_lo = v;
                    ws->saw_cb0_lo = 1;
                } else if (r == EXT_R_028E40_CB_COLOR0_BASE_EXT) {
                    if ((v & ~0xFFu) != 0u)
                        return ext_fail(info, (uint32_t)pos, "CB_COLOR0_BASE_EXT reserved bits set");
                    ws->cb0_base_ext = v;
                    ws->saw_cb0_ext = 1;
                } else if (r == EXT_R_028C94_CB_COLOR0_DCC_BASE || r == EXT_R_028EA0_CB_COLOR0_DCC_EXT) {
                    if (v != 0u)
                        return ext_fail(info, (uint32_t)pos, "DCC base non-zero: DCC unsupported for SW_LINEAR CB0");
                } else if (r == EXT_R_028C70_CB_COLOR0_INFO) {
                    if (!ext_cb_info_format_supported(v))
                        return ext_fail(info, (uint32_t)pos, "unsupported CB_COLOR0_INFO format/number type");
                    ws->cb_color0_info = v;
                    ws->saw_cb0_info = 1;
                    info->last_cb_color0_info = v;
                } else if (r == EXT_R_028C74_CB_COLOR0_ATTRIB) {
                    if ((v & ~0x7u) != 0u)
                        return ext_fail(info, (uint32_t)pos, "CB_COLOR0_ATTRIB has unsupported GFX11 bits set");
                    const uint32_t frag = v & 0x3u;
                    if (frag != 0u && frag != 2u)
                        return ext_fail(info, (uint32_t)pos, "CB_COLOR0_ATTRIB NUM_FRAGMENTS must be 0 (1x) or 2 (4x)");
                    ws->cb_color0_attrib = v;
                    info->last_cb_color0_attrib = v;
                    if ((v & 3u) == 0u)
                        ws->restore_mask |= (1u << 12);
                } else if (r == EXT_R_028EC0_CB_COLOR0_ATTRIB2) {
                    if ((v & 0xF0000000u) != 0u)
                        return ext_fail(info, (uint32_t)pos, "CB_COLOR0_ATTRIB2 MAX_MIP must be 0 (linear single-level)");
                    ws->cb_color0_attrib2 = v;
                    ws->saw_cb0_attrib2 = 1;
                    info->last_cb_color0_attrib2 = v;
                } else if (r == EXT_R_028EE0_CB_COLOR0_ATTRIB3) {
                    if (v != NVMTL_EXT_CB_COLOR0_ATTRIB3_VAL)
                        return ext_fail(info, (uint32_t)pos, "CB_COLOR0_ATTRIB3 must encode SW_LINEAR 2D (0x01000001)");
                    ws->cb_color0_attrib3 = v;
                    ws->saw_cb0_attrib3 = 1;
                    info->last_cb_color0_attrib3 = v;
                } else if (r == NVMTL_R_028A48_PA_SC_MODE_CNTL_0) {
                    if ((v & ~0x23u) != 0u)
                        return ext_fail(info, (uint32_t)pos, "PA_SC_MODE_CNTL_0 has unsupported bits set");
                    ws->pa_sc_mode_cntl_0 = v;
                    info->last_pa_sc_mode_cntl_0 = v;
                    if ((v & 1u) == 0u)
                        ws->restore_mask |= (1u << 1);
                } else if (r == NVMTL_R_028BE0_PA_SC_AA_CONFIG) {
                    if (v != NVMTL_EXT_PA_SC_AA_CONFIG_1X && v != NVMTL_EXT_PA_SC_AA_CONFIG_4X)
                        return ext_fail(info, (uint32_t)pos, "PA_SC_AA_CONFIG must be 0 (1x) or 0x2020C002 (4x)");
                    ws->pa_sc_aa_config = v;
                    info->last_pa_sc_aa_config = v;
                    if (v == 0u)
                        ws->restore_mask |= (1u << 0);
                    else
                        info->saw_msaa_4x = 1;
                } else if (r == NVMTL_R_028804_DB_EQAA) {
                    if (v != NVMTL_EXT_DB_EQAA_BASE && v != NVMTL_EXT_DB_EQAA_4X)
                        return ext_fail(info, (uint32_t)pos, "DB_EQAA must be 0x00130000 (1x) or 0x00132202 (4x)");
                    ws->db_eqaa = v;
                    info->last_db_eqaa = v;
                    if (v == NVMTL_EXT_DB_EQAA_BASE)
                        ws->restore_mask |= (1u << 2);
                } else if (r == NVMTL_R_028B70_DB_ALPHA_TO_MASK) {
                    if (v != NVMTL_EXT_DB_ALPHA_TO_MASK_1X && v != NVMTL_EXT_DB_ALPHA_TO_MASK_4X)
                        return ext_fail(info, (uint32_t)pos, "DB_ALPHA_TO_MASK must be 0 (1x) or 0x18700 (4x)");
                    ws->db_alpha_to_mask = v;
                    info->last_db_alpha_to_mask = v;
                    if (v == 0u)
                        ws->restore_mask |= (1u << 3);
                } else if (r == NVMTL_R_028C38_PA_SC_AA_MASK_X0Y0_X1Y0) {
                    if (v != NVMTL_EXT_AA_MASK_ALL)
                        return ext_fail(info, (uint32_t)pos, "PA_SC_AA_MASK_X0Y0_X1Y0 must be 0xFFFFFFFF");
                    ws->aa_mask[0] = v;
                    ws->restore_mask |= (1u << 10);
                } else if (r == NVMTL_R_028C3C_PA_SC_AA_MASK_X0Y1_X1Y1) {
                    if (v != NVMTL_EXT_AA_MASK_ALL)
                        return ext_fail(info, (uint32_t)pos, "PA_SC_AA_MASK_X0Y1_X1Y1 must be 0xFFFFFFFF");
                    ws->aa_mask[1] = v;
                    ws->restore_mask |= (1u << 11);
                } else if (r == NVMTL_R_028BF8_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0 ||
                           r == NVMTL_R_028C08_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y0_0 ||
                           r == NVMTL_R_028C18_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y1_0 ||
                           r == NVMTL_R_028C28_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y1_0) {
                    if (v != NVMTL_EXT_SAMPLE_LOCS_1X && v != NVMTL_EXT_SAMPLE_LOCS_4X)
                        return ext_fail(info, (uint32_t)pos, "PA_SC_AA_SAMPLE_LOCS_PIXEL_* must be 0 (1x) or 0x622AE6AE (4x)");
                    const uint32_t idx = (r == NVMTL_R_028BF8_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0) ? 0u
                                       : (r == NVMTL_R_028C08_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y0_0) ? 1u
                                       : (r == NVMTL_R_028C18_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y1_0) ? 2u : 3u;
                    ws->sample_locs[idx] = v;
                    if (v == 0u)
                        ws->restore_mask |= (1u << (4u + idx));
                    if (idx == 0u) info->last_sample_locs_x0y0 = v;
                    else if (idx == 1u) info->last_sample_locs_x1y0 = v;
                    else if (idx == 2u) info->last_sample_locs_x0y1 = v;
                    else info->last_sample_locs_x1y1 = v;
                } else if (r == NVMTL_R_028BD4_PA_SC_CENTROID_PRIORITY_0 ||
                           r == NVMTL_R_028BD8_PA_SC_CENTROID_PRIORITY_1) {
                    if (v != NVMTL_EXT_CENTROID_PRIORITY_1X && v != NVMTL_EXT_CENTROID_PRIORITY_4X)
                        return ext_fail(info, (uint32_t)pos, "PA_SC_CENTROID_PRIORITY_* must be 0 (1x) or 0x32103210 (4x)");
                    const uint32_t idx = (r == NVMTL_R_028BD4_PA_SC_CENTROID_PRIORITY_0) ? 0u : 1u;
                    ws->centroid[idx] = v;
                    if (v == 0u)
                        ws->restore_mask |= (1u << (8u + idx));
                    if (idx == 0u) info->last_centroid_priority_0 = v;
                    else info->last_centroid_priority_1 = v;
                } else if (r == NVMTL_R_028040_DB_Z_INFO) {
                    const uint32_t zfmt = v & 0x3u;
                    if (zfmt != NVMTL_EXT_V_028040_Z_INVALID && zfmt != NVMTL_EXT_V_028040_Z_32_FLOAT)
                        return ext_fail(info, (uint32_t)pos, "unsupported DB_Z_INFO depth format");
                    ws->db_z_info = v;
                    info->last_db_z_info = v;
                    if (v == 0u)
                        ws->restore_mask |= (1u << 13);
                } else if (r == NVMTL_R_028044_DB_STENCIL_INFO) {
                    if ((v & (0x1u | (0x1Fu << 4))) != 0u)
                        return ext_fail(info, (uint32_t)pos, "DB_STENCIL_INFO stencil format/SW_MODE unsupported");
                    ws->db_stencil_info = v;
                    info->last_db_stencil_info = v;
                    if (v == 0u)
                        ws->restore_mask |= (1u << 14);
                } else if (r == NVMTL_EXT_R_028048_DB_Z_READ_BASE) {
                    ws->db_z_read_lo = v;
                    ws->saw_db_z_read_lo = 1;
                } else if (r == NVMTL_EXT_R_028050_DB_Z_WRITE_BASE) {
                    ws->db_z_write_lo = v;
                    ws->saw_db_z_write_lo = 1;
                } else if (r == NVMTL_EXT_R_028068_DB_Z_READ_BASE_HI) {
                    if ((v & ~0xFFu) != 0u)
                        return ext_fail(info, (uint32_t)pos, "DB_Z_READ_BASE_HI reserved bits set");
                    ws->db_z_read_hi = v;
                    ws->saw_db_z_read_hi = 1;
                } else if (r == NVMTL_EXT_R_028070_DB_Z_WRITE_BASE_HI) {
                    if ((v & ~0xFFu) != 0u)
                        return ext_fail(info, (uint32_t)pos, "DB_Z_WRITE_BASE_HI reserved bits set");
                    ws->db_z_write_hi = v;
                    ws->saw_db_z_write_hi = 1;
                } else if (r == NVMTL_R_0286D8_SPI_PS_IN_CONTROL) {
                    if ((v & NVMTL_S_0286D8_PS_W32_EN(1u)) == 0u)
                        return ext_fail(info, (uint32_t)pos, "SPI_PS_IN_CONTROL missing PS_W32_EN (Wave32)");
                    ws->saw_ps_in_ctrl = 1;
                } else if (r == NVMTL_R_028714_SPI_SHADER_COL_FORMAT) {
                    ws->saw_col_fmt = ((v & 0xFu) != 0u) ? 1 : 0;
                } else if (r == NVMTL_R_028B54_VGT_SHADER_STAGES_EN) {
                    if ((v & NVMTL_S_028B54_PRIMGEN_EN(1u)) == 0u)
                        return ext_fail(info, (uint32_t)pos, "VGT_SHADER_STAGES_EN missing PRIMGEN_EN on GFX11");
                    if ((v & NVMTL_S_028B54_GS_W32_EN(1u)) == 0u)
                        return ext_fail(info, (uint32_t)pos, "VGT_SHADER_STAGES_EN missing GS_W32_EN (Wave32)");
                    ws->saw_vgt_stages_ngg = 1;
                } else if (r == EXT_R_028C78_CB_COLOR0_FDCC) {
                    /* FDCC disabled for SW_LINEAR; accept zero or benign control word. */
                } else if (r == EXT_R_028C6C_CB_COLOR0_VIEW) {
                    /* CB_COLOR0_VIEW fixed by emitter. */
                }
            }
            break;
        }

        case NVMTL_GFX11_PKT3_SET_SH_REG: {
            if (payload_dw < 2u)
                return ext_fail(info, (uint32_t)pos, "SET_SH_REG needs reg offset + >=1 value");
            const uint32_t raw_idx = ib[pos + 1u];
            if ((raw_idx & 0xFFFF0000u) != 0u)
                return ext_fail(info, (uint32_t)pos, "SET_SH_REG reserved index bits set");
            const uint32_t nvals = payload_dw - 1u;
            const uint32_t base_reg = NVMTL_GFX11_SH_REG_BASE + (raw_idx << 2);
            if (base_reg < NVMTL_GFX11_SH_REG_BASE || base_reg + nvals * 4u > NVMTL_GFX11_SH_REG_END)
                return ext_fail(info, (uint32_t)pos, "SET_SH_REG address out of SH space");

            info->sh_reg_writes += nvals;
            for (uint32_t i = 0u; i < nvals; i++) {
                const uint32_t r = base_reg + i * 4u;
                const uint32_t v = ib[pos + 2u + i];

                if (r >= 0x0000B100u && r < 0x0000B200u) {
                    ws->saw_legacy_vs = 1;
                    info->saw_legacy_vs = 1;
                    return ext_fail(info, (uint32_t)pos, "legacy HW VS SH register forbidden on GFX11 (use NGG GS/ES)");
                }
                if (r >= 0x0000B800u)
                    return ext_fail(info, (uint32_t)pos, "compute SH register forbidden on IP_GFX render IB");

                if (r == NVMTL_R_00B320_SPI_SHADER_PGM_LO_ES) {
                    if (v != 0u) ws->saw_es_pgm = 1;
                } else if (r == NVMTL_R_00B228_SPI_SHADER_PGM_RSRC1_GS) {
                    ws->saw_gs_rsrc1 = 1;
                } else if (r == NVMTL_R_00B22C_SPI_SHADER_PGM_RSRC2_GS) {
                    ws->saw_gs_rsrc2 = 1;
                } else if (r == NVMTL_R_00B020_SPI_SHADER_PGM_LO_PS) {
                    if (v != 0u) ws->saw_ps_pgm = 1;
                } else if (r == NVMTL_R_00B028_SPI_SHADER_PGM_RSRC1_PS) {
                    ws->saw_ps_rsrc1 = 1;
                } else if (r == NVMTL_R_00B02C_SPI_SHADER_PGM_RSRC2_PS) {
                    ws->saw_ps_rsrc2 = 1;
                } else if (r >= NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 &&
                           r < NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 16u * 4u) {
                    const uint32_t slot = (r - NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0) >> 2;
                    ws->gs_ud_mask |= (1u << slot);
                    if (slot == 0u) info->last_gs_user_data0 = v;
                    else if (slot == 1u) info->last_gs_user_data1 = v;
                } else if (r >= NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 16u * 4u &&
                           r < 0x0000B2C8u) {
                    return ext_fail(info, (uint32_t)pos,
                                    "GS user data exceeds 16-SGPR budget (preserve USER_DATA_GS_0==s8 / ring_offsets layout)");
                }
            }
            break;
        }

        case NVMTL_GFX11_PKT3_SET_UCONFIG_REG:
        case NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX: {
            if (payload_dw < 2u)
                return ext_fail(info, (uint32_t)pos, "SET_UCONFIG_REG needs reg offset + >=1 value");
            const uint32_t raw_idx = ib[pos + 1u];
            const uint32_t reg_idx = raw_idx & 0xFFFFu;
            const uint32_t idx_sel = raw_idx >> 28;
            if ((raw_idx & 0x0FFF0000u) != 0u)
                return ext_fail(info, (uint32_t)pos, "SET_UCONFIG_REG reserved index bits set");
            if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG && idx_sel != 0u)
                return ext_fail(info, (uint32_t)pos, "SET_UCONFIG_REG unexpected index bits");
            if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX && idx_sel == 0u)
                return ext_fail(info, (uint32_t)pos, "SET_UCONFIG_REG_INDEX requires non-zero index");
            const uint32_t nvals = payload_dw - 1u;
            const uint32_t base_reg = NVMTL_GFX11_UCONFIG_REG_BASE + (reg_idx << 2);
            if (base_reg < NVMTL_GFX11_UCONFIG_REG_BASE || base_reg + nvals * 4u > NVMTL_GFX11_UCONFIG_REG_END)
                return ext_fail(info, (uint32_t)pos, "SET_UCONFIG_REG address out of UCONFIG space");

            info->uconfig_reg_writes += nvals;
            for (uint32_t i = 0u; i < nvals; i++) {
                const uint32_t r = base_reg + i * 4u;
                const uint32_t v = ib[pos + 2u + i];

                if (r == NVMTL_R_030908_VGT_PRIMITIVE_TYPE) {
                    if (op != NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX || idx_sel != 1u)
                        return ext_fail(info, (uint32_t)pos, "VGT_PRIMITIVE_TYPE must use SET_UCONFIG_REG_INDEX idx=1");
                    if (v < NVMTL_EXT_V_008958_DI_PT_POINTLIST || v > NVMTL_EXT_V_008958_DI_PT_MAX)
                        return ext_fail(info, (uint32_t)pos, "unsupported VGT_PRIMITIVE_TYPE value");
                    ws->saw_vgt_prim = 1;
                    info->last_prim_type = v;
                } else if (r == NVMTL_R_030998_VGT_GS_OUT_PRIM_TYPE) {
                    if (v == 0u || (v & ~0x3Fu) != 0u)
                        return ext_fail(info, (uint32_t)pos, "invalid VGT_GS_OUT_PRIM_TYPE value");
                    ws->saw_out_prim = 1;
                    info->last_out_prim_type = v & 0x3Fu;
                } else if (r == NVMTL_R_03096C_GE_CNTL) {
                    ws->saw_ge_cntl = 1;
                } else if (r == NVMTL_EXT_R_03090C_VGT_INDEX_TYPE) {
                    if (op != NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX || idx_sel != NVMTL_EXT_V_7A1_INDEX_TYPE)
                        return ext_fail(info, (uint32_t)pos, "VGT_INDEX_TYPE must use SET_UCONFIG_REG_INDEX idx=2");
                    if (v > NVMTL_EXT_V_03090C_VGT_INDEX_32)
                        return ext_fail(info, (uint32_t)pos, "unsupported VGT_INDEX_TYPE (only UINT16/UINT32)");
                    ws->saw_vgt_index_type = 1;
                    info->saw_vgt_index_type = 1;
                    info->last_vgt_index_type = v;
                } else if (r == NVMTL_R_030928_GE_INDX_OFFSET) {
                    info->last_ge_indx_offset = v;
                } else if (r == NVMTL_R_030968_VGT_INSTANCE_BASE_ID) {
                    info->last_instance_base_id = v;
                }
            }
            break;
        }

        case NVMTL_GFX11_PKT3_NUM_INSTANCES:
            if (payload_dw != 1u || ib[pos + 1u] == 0u)
                return ext_fail(info, (uint32_t)pos, "NUM_INSTANCES must have 1 non-zero payload dword (0 is no-op and must not be emitted)");
            ws->saw_num_instances = 1;
            info->saw_num_instances = 1;
            info->num_instances_count++;
            info->last_num_instances = ib[pos + 1u];
            break;

        case NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO:
        case NVMTL_EXT_PKT3_DRAW_INDEX_2: {
            if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) {
                if (payload_dw != 2u)
                    return ext_fail(info, (uint32_t)pos, "DRAW_INDEX_AUTO must have 2 payload dwords");
                if (ib[pos + 1u] == 0u)
                    return ext_fail(info, (uint32_t)pos, "DRAW_INDEX_AUTO vertex_count is 0");
                if (ib[pos + 2u] != NVMTL_EXT_V_0287F0_DI_SRC_SEL_AUTO_INDEX)
                    return ext_fail(info, (uint32_t)pos, "DRAW_INDEX_AUTO initiator must be DI_SRC_SEL_AUTO_INDEX");
                info->direct_draw_count++;
                info->direct_vertex_count = ib[pos + 1u];
                info->direct_initiator = ib[pos + 2u];
            } else {
                if (payload_dw != 5u)
                    return ext_fail(info, (uint32_t)pos, "DRAW_INDEX_2 must have 5 payload dwords");
                if (!ws->saw_vgt_index_type)
                    return ext_fail(info, (uint32_t)pos, "DRAW_INDEX_2 emitted without preceding VGT_INDEX_TYPE");
                const uint32_t max_size = ib[pos + 1u];
                const uint32_t va_lo = ib[pos + 2u];
                const uint32_t va_hi = ib[pos + 3u];
                const uint32_t idx_count = ib[pos + 4u];
                const uint32_t initiator = ib[pos + 5u];
                const uint64_t align = (info->last_vgt_index_type == NVMTL_EXT_V_03090C_VGT_INDEX_32) ? 4ull : 2ull;
                const uint64_t ibo_va = (uint64_t)va_lo | ((uint64_t)va_hi << 32);
                if (idx_count == 0u || max_size < idx_count)
                    return ext_fail(info, (uint32_t)pos, "DRAW_INDEX_2 index_count invalid or exceeds max_size");
                if (!ext_is_valid_va(ibo_va, align))
                    return ext_fail(info, (uint32_t)pos, "DRAW_INDEX_2 IBO VA invalid, misaligned, or non-canonical");
                if (initiator != NVMTL_EXT_V_0287F0_DI_SRC_SEL_DMA)
                    return ext_fail(info, (uint32_t)pos, "DRAW_INDEX_2 initiator must be DI_SRC_SEL_DMA");
                info->draw_index2_count++;
            }

            if (opts->full_pipeline) {
                if (!ws->saw_context_control)
                    return ext_fail(info, (uint32_t)pos, "draw emitted before CONTEXT_CONTROL preamble");
                if (!ext_walk_ngg_ok(ws))
                    return ext_fail(info, (uint32_t)pos, "draw emitted with incomplete GFX11 NGG-VS (GS/ES) state");
                if (!ext_walk_ps_ok(ws))
                    return ext_fail(info, (uint32_t)pos, "draw emitted with incomplete PS state");
            }
            if (!ext_walk_cb0_valid(ws))
                return ext_fail(info, (uint32_t)pos, "direct draw emitted with incomplete or invalid CB0 state");
            if (!ws->saw_vgt_prim)
                return ext_fail(info, (uint32_t)pos, "direct draw emitted without VGT_PRIMITIVE_TYPE");
            if (!ws->saw_out_prim)
                return ext_fail(info, (uint32_t)pos, "direct draw emitted without VGT_GS_OUT_PRIM_TYPE");
            if (!ws->saw_num_instances)
                return ext_fail(info, (uint32_t)pos, "direct draw emitted without PKT3_NUM_INSTANCES");

            info->saw_draw = 1;
            info->draw_count++;
            info->saw_cb0 = 1;
            ws->pending_release = 0;
            ws->pending_acquire = 0;
            ws->group_had_release = 0;
            ws->local_release_gl2_wb = 0;
            if (opts->check_msaa) {
                nvmtl_gfx11_ext_status mst = ext_walk_check_msaa(info, ws, (uint32_t)pos);
                if (mst != NVMTL_GFX11_EXT_OK) return mst;
            }
            break;
        }

        case NVMTL_EXT_PKT3_SET_BASE:
            if (payload_dw != 3u)
                return ext_fail(info, (uint32_t)pos, "SET_BASE must have 3 payload dwords");
            if (ib[pos + 1u] != NVMTL_EXT_SET_BASE_INDEX_GRAPHICS)
                return ext_fail(info, (uint32_t)pos, "SET_BASE base_index must be 1 for graphics indirect");
            if ((ib[pos + 2u] & 0x7u) != 0u)
                return ext_fail(info, (uint32_t)pos, "SET_BASE address_lo reserved bits [2:0] must be zero (8B aligned VA)");
            {
                const uint64_t base_va = (uint64_t)ib[pos + 2u] | ((uint64_t)ib[pos + 3u] << 32);
                if (!ext_is_valid_va(base_va, 8ull))
                    return ext_fail(info, (uint32_t)pos, "SET_BASE decoded base VA invalid or non-canonical");
                ws->saw_set_base = 1;
                info->saw_set_base = 1;
                info->last_base_index = ib[pos + 1u];
                info->direct_base_va = base_va;
            }
            break;

        case NVMTL_EXT_PKT3_INDEX_BASE:
            if (payload_dw != 2u)
                return ext_fail(info, (uint32_t)pos, "INDEX_BASE must have 2 payload dwords");
            if ((ib[pos + 1u] & 1u) != 0u)
                return ext_fail(info, (uint32_t)pos, "INDEX_BASE word1 reserved bit0 set (VA must be at least 2B aligned)");
            {
                const uint64_t ibo_va = (uint64_t)ib[pos + 1u] | ((uint64_t)ib[pos + 2u] << 32);
                if (!ext_is_valid_va(ibo_va, 2ull))
                    return ext_fail(info, (uint32_t)pos, "INDEX_BASE decoded VA invalid or non-canonical");
                ws->saw_index_base = 1;
                info->saw_index_base = 1;
                info->index_base_va = ibo_va;
            }
            break;

        case NVMTL_EXT_PKT3_INDEX_BUFFER_SIZE:
            if (payload_dw != 1u)
                return ext_fail(info, (uint32_t)pos, "INDEX_BUFFER_SIZE must have 1 payload dword");
            if (ib[pos + 1u] == 0u)
                return ext_fail(info, (uint32_t)pos, "INDEX_BUFFER_SIZE must be non-zero");
            ws->saw_index_buffer_size = 1;
            info->saw_index_buffer_size = 1;
            info->index_buffer_size = ib[pos + 1u];
            break;

        case NVMTL_EXT_PKT3_DRAW_INDIRECT:
        case NVMTL_EXT_PKT3_DRAW_INDEX_INDIRECT: {
            const int indexed_pkt = (op == NVMTL_EXT_PKT3_DRAW_INDEX_INDIRECT);
            if (payload_dw != 4u)
                return ext_fail(info, (uint32_t)pos, "indirect draw packet must have 4 payload dwords");
            if (!ws->saw_set_base)
                return ext_fail(info, (uint32_t)pos, "indirect draw emitted without preceding PKT3_SET_BASE");

            const uint32_t data_offset = ib[pos + 1u];
            const uint32_t w2 = ib[pos + 2u];
            const uint32_t w3 = ib[pos + 3u];
            const uint32_t initiator = ib[pos + 4u];
            if ((data_offset & 3u) != 0u)
                return ext_fail(info, (uint32_t)pos, "indirect draw data_offset must be 4-byte aligned");
            if ((w2 & 0xFFFF0000u) != 0u)
                return ext_fail(info, (uint32_t)pos, "indirect draw word2 reserved upper 16 bits must be zero");
            const uint32_t vtx_loc = w2 & 0xFFFFu;
            if (vtx_loc < NVMTL_EXT_GS_USER_DATA0_LOC ||
                vtx_loc > NVMTL_EXT_GS_USER_DATA0_LOC + NVMTL_EXT_USER_DATA_GS_SLOT_MAX)
                return ext_fail(info, (uint32_t)pos, "indirect draw baseVertex SH reg loc out of NGG-VS user SGPR range");
            if ((w3 & 0xFFFF0000u) != 0u)
                return ext_fail(info, (uint32_t)pos, "indirect draw word3 reserved/start_indx_enable bits must be zero");
            const uint32_t inst_loc = w3 & 0xFFFFu;
            if (inst_loc != vtx_loc + 1u)
                return ext_fail(info, (uint32_t)pos, "indirect draw instance SH reg loc must equal baseVertex loc + 1 (contiguous pair)");

            if (indexed_pkt) {
                if (initiator != NVMTL_EXT_V_0287F0_DI_SRC_SEL_DMA)
                    return ext_fail(info, (uint32_t)pos, "DRAW_INDEX_INDIRECT initiator must be DI_SRC_SEL_DMA");
                if (!ws->saw_vgt_index_type || !ws->saw_index_base || !ws->saw_index_buffer_size)
                    return ext_fail(info, (uint32_t)pos,
                                    "DRAW_INDEX_INDIRECT requires VGT_INDEX_TYPE, INDEX_BASE and INDEX_BUFFER_SIZE");
                const uint64_t align = (info->last_vgt_index_type == NVMTL_EXT_V_03090C_VGT_INDEX_32) ? 4ull : 2ull;
                if (!ext_is_valid_va(info->index_base_va, align))
                    return ext_fail(info, (uint32_t)pos, "INDEX_BASE VA misaligned for VGT_INDEX_TYPE");
                ws->indirect_indexed_count++;
            } else {
                if (initiator != NVMTL_EXT_V_0287F0_DI_SRC_SEL_AUTO_INDEX)
                    return ext_fail(info, (uint32_t)pos, "DRAW_INDIRECT initiator must be DI_SRC_SEL_AUTO_INDEX");
                ws->indirect_nonindexed_count++;
            }

            if (opts->full_pipeline) {
                if (!ws->saw_context_control)
                    return ext_fail(info, (uint32_t)pos, "indirect draw emitted before CONTEXT_CONTROL preamble");
                if (!ext_walk_ngg_ok(ws))
                    return ext_fail(info, (uint32_t)pos, "indirect draw emitted with incomplete GFX11 NGG-VS (GS/ES) state");
                if (!ext_walk_ps_ok(ws))
                    return ext_fail(info, (uint32_t)pos, "indirect draw emitted with incomplete PS state");
                if (!ext_walk_cb0_valid(ws))
                    return ext_fail(info, (uint32_t)pos, "indirect draw emitted with incomplete or invalid CB0 state");
                if (!ws->saw_vgt_prim || !ws->saw_out_prim)
                    return ext_fail(info, (uint32_t)pos, "indirect draw emitted without VGT_PRIMITIVE_TYPE/OUT_PRIM_TYPE");
                const uint32_t slot = vtx_loc - NVMTL_EXT_GS_USER_DATA0_LOC;
                if ((ws->gs_ud_mask & (3u << slot)) != (3u << slot))
                    return ext_fail(info, (uint32_t)pos,
                                    "indirect draw SGPR pair not written by SET_SH_REG (requires USER_DATA_GS slot pair)");
            }

            info->saw_draw = 1;
            info->draw_count++;
            info->indirect_draw_count++;
            info->indirect_data_offset = data_offset;
            info->indirect_vtx_loc = vtx_loc;
            info->indirect_inst_loc = inst_loc;
            info->indirect_initiator = initiator;
            if (ext_walk_cb0_valid(ws)) info->saw_cb0 = 1;
            ws->pending_release = 0;
            ws->pending_acquire = 0;
            ws->group_had_release = 0;
            ws->local_release_gl2_wb = 0;
            if (opts->check_msaa) {
                nvmtl_gfx11_ext_status mst = ext_walk_check_msaa(info, ws, (uint32_t)pos);
                if (mst != NVMTL_GFX11_EXT_OK) return mst;
            }
            break;
        }

        case NVMTL_GFX11_PKT3_EVENT_WRITE: {
            if (payload_dw != 1u && payload_dw != 3u)
                return ext_fail(info, (uint32_t)pos, "EVENT_WRITE unexpected payload length");
            const uint32_t w1 = ib[pos + 1u];
            if ((w1 & ~0x1FFFu) != 0u)
                return ext_fail(info, (uint32_t)pos, "EVENT_WRITE reserved bits set");
            const uint32_t etype = w1 & 0x3Fu;
            const uint32_t eidx = (w1 >> 8) & 0x1Fu;
            if (payload_dw == 1u) {
                if (etype == EXT_V_028A90_VGT_FLUSH && eidx == 0u) {
                    info->saw_vgt_flush = 1;
                } else if (etype == NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_META && eidx == 0u) {
                    info->saw_cb_meta_flush = 1;
                } else if (etype == NVMTL_GFX11_V_028A90_CACHE_FLUSH_AND_INV_TS && eidx == 0u) {
                    info->saw_ts_flush = 1;
                } else if (etype == NVMTL_GFX11_V_028A90_PS_PARTIAL_FLUSH && eidx == 4u) {
                    /* Allowed event; does not contribute to Present flush witness. */
                } else {
                    return ext_fail(info, (uint32_t)pos, "unsupported EVENT_WRITE type/index");
                }
            } else {
                if (etype != NVMTL_GFX11_V_028A90_PIXEL_PIPE_STAT_CONTROL || eidx != 1u)
                    return ext_fail(info, (uint32_t)pos, "3-dword EVENT_WRITE must be PIXEL_PIPE_STAT_CONTROL idx=1");
            }
            info->event_writes++;
            break;
        }

        case NVMTL_GFX11_PKT3_RELEASE_MEM: {
            if (payload_dw != 7u)
                return ext_fail(info, (uint32_t)pos, "RELEASE_MEM must have 7 payload dwords");
            const uint32_t w1 = ib[pos + 1u];
            const uint32_t w2 = ib[pos + 2u];
            const uint32_t w3 = ib[pos + 3u];
            const uint32_t w4 = ib[pos + 4u];
            const uint32_t w5 = ib[pos + 5u];
            const uint32_t w6 = ib[pos + 6u];
            const uint32_t w7 = ib[pos + 7u];
            const int pws_en = (w1 & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) != 0u;

            if (pws_en) {
                if (w2 != 0u || w3 != 0u || w4 != 0u || w5 != 0u || w6 != 0u || w7 != 0u)
                    return ext_fail(info, (uint32_t)pos,
                                    "PWS RELEASE_MEM must have w2=0 and zero address/data (never merge PWS with EOP fence)");
                const uint32_t w1_cb = ext_pws_release_w1_expected(NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_DATA_TS);
                const uint32_t w1_ts = ext_pws_release_w1_expected(NVMTL_GFX11_V_028A90_CACHE_FLUSH_AND_INV_TS);
                /* Accept the legacy render.c PWS release shape (without GLV/GL1 INV) alongside the full
                 * ac_barrier shape so combined streams built with nvmtl_gfx11_emit_cb_flush validate. */
                const uint32_t l1_inv = NVMTL_GFX11_S_491_GLV_INV(1u) | NVMTL_GFX11_S_491_GL1_INV(1u);
                if (w1 != w1_cb && w1 != w1_ts &&
                    w1 != (w1_cb & ~l1_inv) && w1 != (w1_ts & ~l1_inv))
                    return ext_fail(info, (uint32_t)pos, "invalid PWS RELEASE_MEM word1 (expected CB/DB flush with GLM/GL2 WB+INV + SEQ_FWD)");
                info->release_mem_count++;
                info->pws_release_count++;
                info->last_release_w1 = w1;
                info->saw_pws_release = 1;
                info->saw_ts_flush = 1;
                ws->pending_release = 1;
                ws->pending_acquire = 0;
                ws->group_had_release = 1;
                ws->local_release_gl2_wb = (w1 & NVMTL_GFX11_S_491_GL2_WB(1u)) != 0u;
            } else {
                if (w1 != EXT_EOP_FENCE_W1)
                    return ext_fail(info, (uint32_t)pos,
                                    "non-PWS RELEASE_MEM must be BOTTOM_OF_PIPE_TS EOP 64-bit fence (w1=0x00000528)");
                if (w2 != EXT_EOP_FENCE_W2)
                    return ext_fail(info, (uint32_t)pos,
                                    "EOP fence RELEASE_MEM word2 must select DATA_SEL=64BIT (DST/INT=0)");
                if (!ws->pending_acquire)
                    return ext_fail(info, (uint32_t)pos,
                                    "non-PWS EOP fence RELEASE_MEM must follow PWS flush RELEASE_MEM + ACQUIRE_MEM");
                const uint64_t fva = (uint64_t)w3 | ((uint64_t)w4 << 32);
                const uint64_t fseq = (uint64_t)w5 | ((uint64_t)w6 << 32);
                if (!ext_is_valid_va(fva, EXT_FENCE_VA_ALIGN))
                    return ext_fail(info, (uint32_t)pos, "EOP fence RELEASE_MEM VA invalid (zero, unaligned, or non-canonical)");
                if (w7 != 0u)
                    return ext_fail(info, (uint32_t)pos, "EOP fence RELEASE_MEM INT_CTXID must be zero");
                info->release_mem_count++;
                info->eop_fence_count++;
                info->saw_eop_fence = 1;
                info->last_fence_w1 = w1;
                info->last_fence_w2 = w2;
                info->last_fence_va = fva;
                info->last_fence_seq = fseq;
            }
            break;
        }

        case NVMTL_GFX11_PKT3_ACQUIRE_MEM: {
            if (payload_dw != 7u)
                return ext_fail(info, (uint32_t)pos, "ACQUIRE_MEM must have 7 payload dwords");
            const uint32_t w1 = ib[pos + 1u];
            const uint32_t w2 = ib[pos + 2u];
            const uint32_t w3 = ib[pos + 3u];
            const uint32_t w4 = ib[pos + 4u];
            const uint32_t w5 = ib[pos + 5u];
            const uint32_t w6 = ib[pos + 6u];
            const uint32_t w7 = ib[pos + 7u];
            if (w1 != EXT_ACQUIRE_W1 || w2 != 0xFFFFFFFFu || w3 != 0x01FFFFFFu ||
                w4 != 0u || w5 != 0u || w6 != EXT_ACQUIRE_W6 ||
                (w7 != 0u && w7 != EXT_ACQUIRE_GCR_CNTL))
                return ext_fail(info, (uint32_t)pos, "ACQUIRE_MEM PWS wait / GCR fields mismatch");
            if (!ws->pending_release)
                return ext_fail(info, (uint32_t)pos, "PWS ACQUIRE_MEM without preceding PWS RELEASE_MEM");
            info->acquire_mem_count++;
            info->pws_acquire_count++;
            info->saw_pws_acquire = 1;
            if (ws->local_release_gl2_wb)
                info->saw_pws_gl2_wb = 1;
            ws->pending_release = 0;
            ws->pending_acquire = 1;
            break;
        }

        default:
            return ext_fail(info, (uint32_t)pos, "unknown or disallowed PM4 opcode on GFX11 render IB");
        }

        pos += 1u + (size_t)payload_dw;
    }

    info->saw_legacy_vs = ws->saw_legacy_vs ? 1 : 0;
    info->last_cb_color0_info = ws->cb_color0_info;
    info->last_cb_color0_attrib = ws->cb_color0_attrib;
    info->last_cb_color0_attrib2 = ws->cb_color0_attrib2;
    info->last_cb_color0_attrib3 = ws->cb_color0_attrib3;
    info->saw_cb0 = ext_walk_cb0_valid(ws) ? 1 : 0;
    info->last_pa_sc_aa_config = ws->pa_sc_aa_config;
    info->last_pa_sc_mode_cntl_0 = ws->pa_sc_mode_cntl_0;
    info->last_db_eqaa = ws->db_eqaa;
    info->last_db_alpha_to_mask = ws->db_alpha_to_mask;
    info->last_db_z_info = ws->db_z_info;
    info->last_db_stencil_info = ws->db_stencil_info;
    info->last_sample_locs_x0y0 = ws->sample_locs[0];
    info->last_sample_locs_x1y0 = ws->sample_locs[1];
    info->last_sample_locs_x0y1 = ws->sample_locs[2];
    info->last_sample_locs_x1y1 = ws->sample_locs[3];
    info->last_centroid_priority_0 = ws->centroid[0];
    info->last_centroid_priority_1 = ws->centroid[1];

    if (opts->full_pipeline) {
        if (!ws->saw_context_control)
            return ext_fail(info, 0u, "missing PKT3_CONTEXT_CONTROL preamble");
        if (!ext_walk_cb0_valid(ws))
            return ext_fail(info, (uint32_t)ndw, "missing or invalid CB0 state");
        if (!ext_walk_ngg_ok(ws))
            return ext_fail(info, (uint32_t)ndw, "missing GFX11 NGG-VS (GS/ES) state");
        if (!ext_walk_ps_ok(ws))
            return ext_fail(info, (uint32_t)ndw, "missing PS state");
        if (!ws->saw_vgt_prim || !ws->saw_out_prim)
            return ext_fail(info, (uint32_t)ndw, "missing VGT_PRIMITIVE_TYPE or VGT_GS_OUT_PRIM_TYPE");
    }
    if (opts->require_draw && !info->saw_draw)
        return ext_fail(info, (uint32_t)ndw, "IB contains no draw packets");
    if (opts->require_post_draw_flush && info->saw_draw &&
        !(ws->group_had_release && ws->pending_acquire))
        return ext_fail(info, (uint32_t)ndw, "missing post-draw PWS flush (RELEASE_MEM + ACQUIRE_MEM)");
    if (opts->check_msaa) {
        nvmtl_gfx11_ext_status mst = ext_walk_check_msaa(info, ws, (uint32_t)ndw);
        if (mst != NVMTL_GFX11_EXT_OK) return mst;
    }

    info->error_reason = NULL;
    info->first_bad_dw = 0u;
    if (ws_out) *ws_out = *ws;
    return NVMTL_GFX11_EXT_OK;
}

/* ---- Public validators ----------------------------------------------------------------------------------------- */

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_validate_draw_ib(const uint32_t *ib,
                                                        size_t ndw,
                                                        nvmtl_gfx11_ext_draw_validate_info *info_out)
{
    nvmtl_gfx11_ext_draw_validate_info local;
    nvmtl_gfx11_ext_draw_validate_info *info = info_out ? info_out : &local;
    const ext_walk_opts opts = { 1, 1, 1, 1 };
    return ext_walk_ib(ib, ndw, &opts, info, NULL);
}

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_validate_msaa_ib(const uint32_t *ib,
                                                        size_t ndw,
                                                        const nvmtl_gfx11_ext_msaa_state *expect_state,
                                                        nvmtl_gfx11_ext_draw_validate_info *info_out)
{
    nvmtl_gfx11_ext_draw_validate_info local;
    nvmtl_gfx11_ext_draw_validate_info *info = info_out ? info_out : &local;
    memset(info, 0, sizeof(*info));

    if (expect_state) {
        nvmtl_gfx11_ext_status st = nvmtl_gfx11_ext_validate_msaa_state(expect_state);
        if (st != NVMTL_GFX11_EXT_OK) return st;
        const size_t need = expect_state->depth_active ? (size_t)NVMTL_EXT_MSAA_STATE_DW_DEPTH_ACTIVE
                                                       : (size_t)NVMTL_EXT_MSAA_STATE_DW_NO_DEPTH;
        if (!ib || ndw == 0u)
            return ext_fail(info, 0u, "empty or null IB");
        uint32_t exp[96];
        nvmtl_gfx11_ib tmp;
        tmp.buf = exp;
        tmp.cap_dw = sizeof(exp) / sizeof(exp[0]);
        tmp.ndw = 0u;
        st = ext_emit_msaa_raw(&tmp, expect_state);
        if (st != NVMTL_GFX11_EXT_OK) return st;
        if (ndw != tmp.ndw) {
            info->first_bad_dw = (uint32_t)(ndw < tmp.ndw ? ndw : tmp.ndw);
            info->error_reason = "MSAA state IB length mismatch vs expected state";
            return NVMTL_GFX11_EXT_ERR_VALIDATE;
        }
        for (size_t i = 0u; i < need; i++) {
            if (ib[i] != tmp.buf[i]) {
                info->first_bad_dw = (uint32_t)i;
                info->error_reason = "MSAA state IB mismatch vs expected state";
                return NVMTL_GFX11_EXT_ERR_VALIDATE;
            }
        }
    }

    const ext_walk_opts opts = { 0, 0, 0, 1 };
    return ext_walk_ib(ib, ndw, &opts, info, NULL);
}

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_validate_resolve_ib(const uint32_t *ib,
                                                           size_t ndw,
                                                           const nvmtl_gfx11_ext_resolve_desc *expect_desc,
                                                           nvmtl_gfx11_ext_draw_validate_info *info_out)
{
    nvmtl_gfx11_ext_draw_validate_info local;
    nvmtl_gfx11_ext_draw_validate_info *info = info_out ? info_out : &local;
    memset(info, 0, sizeof(*info));

    if (expect_desc) {
        nvmtl_gfx11_ext_status st = nvmtl_gfx11_ext_validate_resolve(expect_desc);
        if (st != NVMTL_GFX11_EXT_OK) return st;
        if (!ib || ndw == 0u)
            return ext_fail(info, 0u, "empty or null IB");
        uint32_t exp[NVMTL_EXT_RESOLVE_DW];
        nvmtl_gfx11_ib tmp;
        tmp.buf = exp;
        tmp.cap_dw = NVMTL_EXT_RESOLVE_DW;
        tmp.ndw = 0u;
        st = ext_emit_resolve_raw(&tmp, expect_desc);
        if (st != NVMTL_GFX11_EXT_OK) return st;
        if (ndw != tmp.ndw) {
            info->first_bad_dw = (uint32_t)(ndw < tmp.ndw ? ndw : tmp.ndw);
            info->error_reason = "resolve IB length mismatch vs expected descriptor";
            return NVMTL_GFX11_EXT_ERR_VALIDATE;
        }
        for (size_t i = 0u; i < ndw; i++) {
            if (ib[i] != tmp.buf[i]) {
                info->first_bad_dw = (uint32_t)i;
                info->error_reason = "resolve IB mismatch vs expected descriptor";
                return NVMTL_GFX11_EXT_ERR_VALIDATE;
            }
        }
    }

    ext_walk_state ws;
    const ext_walk_opts opts = { 0, 1, 1, 1 };
    nvmtl_gfx11_ext_status st = ext_walk_ib(ib, ndw, &opts, info, &ws);
    if (st != NVMTL_GFX11_EXT_OK)
        return st;

    if (info->draw_count != 1u || info->direct_draw_count != 1u ||
        info->indirect_draw_count != 0u || info->draw_index2_count != 0u)
        return ext_fail(info, (uint32_t)ndw, "resolve IB must contain exactly one DRAW_INDEX_AUTO packet");
    if (info->direct_vertex_count != 3u || info->direct_initiator != NVMTL_EXT_V_0287F0_DI_SRC_SEL_AUTO_INDEX)
        return ext_fail(info, (uint32_t)ndw, "resolve draw must be a 3-vertex DI_SRC_SEL_AUTO_INDEX fullscreen triangle");
    if (info->num_instances_count != 1u || info->last_num_instances != 1u)
        return ext_fail(info, (uint32_t)ndw, "resolve IB requires exactly one NUM_INSTANCES(1) packet");
    if (info->last_prim_type != NVMTL_EXT_V_008958_DI_PT_TRILIST)
        return ext_fail(info, (uint32_t)ndw, "resolve IB requires VGT_PRIMITIVE_TYPE=DI_PT_TRILIST");
    if (info->last_out_prim_type != NVMTL_V_030998_TRISTRIP)
        return ext_fail(info, (uint32_t)ndw, "resolve IB requires VGT_GS_OUT_PRIM_TYPE=TRISTRIP");
    if ((info->last_cb_color0_attrib & 3u) != 0u || info->sample_count != 1u)
        return ext_fail(info, (uint32_t)ndw, "resolve IB must finish with 1x CB_COLOR0_ATTRIB state");
    if (info->last_pa_sc_aa_config != NVMTL_EXT_PA_SC_AA_CONFIG_1X)
        return ext_fail(info, (uint32_t)ndw, "resolve IB must restore PA_SC_AA_CONFIG=0");
    if ((info->last_pa_sc_mode_cntl_0 & 1u) != 0u)
        return ext_fail(info, (uint32_t)ndw, "resolve IB must disable PA_SC_MODE_CNTL_0 MSAA_ENABLE");
    if (info->last_db_eqaa != NVMTL_EXT_DB_EQAA_BASE ||
        info->last_db_alpha_to_mask != NVMTL_EXT_DB_ALPHA_TO_MASK_1X)
        return ext_fail(info, (uint32_t)ndw, "resolve IB must restore 1x DB_EQAA / DB_ALPHA_TO_MASK");
    if (info->last_sample_locs_x0y0 != 0u || info->last_sample_locs_x1y0 != 0u ||
        info->last_sample_locs_x0y1 != 0u || info->last_sample_locs_x1y1 != 0u)
        return ext_fail(info, (uint32_t)ndw, "resolve IB left stale 4x PA_SC_AA_SAMPLE_LOCS state");
    if (info->last_centroid_priority_0 != 0u || info->last_centroid_priority_1 != 0u)
        return ext_fail(info, (uint32_t)ndw, "resolve IB left stale centroid priority state");
    if (info->last_db_z_info != 0u || info->last_db_stencil_info != 0u)
        return ext_fail(info, (uint32_t)ndw, "resolve IB must restore null DS DB_Z_INFO/DB_STENCIL_INFO=0");
    if (info->last_cb_color0_attrib3 != NVMTL_EXT_CB_COLOR0_ATTRIB3_VAL)
        return ext_fail(info, (uint32_t)ndw, "resolve IB requires SW_LINEAR 2D CB_COLOR0_ATTRIB3");
    if (!info->saw_cb0)
        return ext_fail(info, (uint32_t)ndw, "resolve IB missing complete CB0 target state");
    if (!info->saw_pws_release || !info->saw_pws_acquire)
        return ext_fail(info, (uint32_t)ndw, "resolve IB missing post-draw PWS flush RELEASE_MEM + ACQUIRE_MEM");
    if ((ws.restore_mask & EXT_MSAA_RESTORE_MASK_ALL) != EXT_MSAA_RESTORE_MASK_ALL)
        return ext_fail(info, (uint32_t)ndw, "resolve IB missing explicit 1x cold-state restore (sample locs/MODE_CNTL/DB_EQAA/DB_Z_INFO)");

    info->error_reason = NULL;
    info->first_bad_dw = 0u;
    return NVMTL_GFX11_EXT_OK;
}

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_validate_indirect_ib(const uint32_t *ib,
                                                            size_t ndw,
                                                            const nvmtl_gfx11_ext_indirect_desc *expect_desc,
                                                            nvmtl_gfx11_ext_draw_validate_info *info_out)
{
    nvmtl_gfx11_ext_draw_validate_info local;
    nvmtl_gfx11_ext_draw_validate_info *info = info_out ? info_out : &local;
    memset(info, 0, sizeof(*info));

    if (expect_desc) {
        nvmtl_gfx11_ext_status st = ext_validate_indirect_desc(expect_desc);
        if (st != NVMTL_GFX11_EXT_OK) return st;
        if (expect_desc->draw_count == 0u) {
            if (ndw != 0u)
                return ext_fail(info, 0u, "expected 0-dword clean no-op IB for indirect draw_count=0");
            return NVMTL_GFX11_EXT_OK;
        }
        if (!ib || ndw == 0u)
            return ext_fail(info, 0u, "empty or null IB");
        uint32_t exp[512];
        nvmtl_gfx11_ib tmp;
        tmp.buf = exp;
        tmp.cap_dw = sizeof(exp) / sizeof(exp[0]);
        tmp.ndw = 0u;
        uint32_t exp_ndw = 0u;
        st = ext_emit_indirect_raw(&tmp, expect_desc, &exp_ndw);
        if (st != NVMTL_GFX11_EXT_OK) return st;
        if (ndw != (size_t)exp_ndw) {
            info->first_bad_dw = (uint32_t)(ndw < (size_t)exp_ndw ? ndw : (size_t)exp_ndw);
            info->error_reason = "indirect IB length mismatch vs expected descriptor";
            return NVMTL_GFX11_EXT_ERR_VALIDATE;
        }
        for (size_t i = 0u; i < ndw; i++) {
            if (ib[i] != tmp.buf[i]) {
                info->first_bad_dw = (uint32_t)i;
                info->error_reason = "indirect IB mismatch vs expected descriptor";
                return NVMTL_GFX11_EXT_ERR_VALIDATE;
            }
        }
    }

    ext_walk_state ws;
    const ext_walk_opts opts = { 0, 1, 0, 1 };
    nvmtl_gfx11_ext_status st = ext_walk_ib(ib, ndw, &opts, info, &ws);
    if (st != NVMTL_GFX11_EXT_OK)
        return st;

    if (info->indirect_draw_count == 0u || info->draw_count != info->indirect_draw_count ||
        info->direct_draw_count != 0u || info->draw_index2_count != 0u)
        return ext_fail(info, (uint32_t)ndw, "indirect IB must contain only DRAW_INDIRECT/DRAW_INDEX_INDIRECT packets");
    if (ws.indirect_indexed_count > 0 && ws.indirect_nonindexed_count > 0)
        return ext_fail(info, (uint32_t)ndw, "indirect IB mixes indexed and non-indexed draws");
    if (!info->saw_set_base || info->last_base_index != NVMTL_EXT_SET_BASE_INDEX_GRAPHICS)
        return ext_fail(info, (uint32_t)ndw, "indirect IB missing SET_BASE (base_index=1)");

    if (expect_desc) {
        if (info->indirect_draw_count != expect_desc->draw_count)
            return ext_fail(info, (uint32_t)ndw, "indirect draw packet count mismatch vs descriptor");
        const uint32_t expect_loc = NVMTL_EXT_GS_USER_DATA0_LOC + expect_desc->vs_user_data_slot;
        if (info->indirect_vtx_loc != expect_loc || info->indirect_inst_loc != expect_loc + 1u)
            return ext_fail(info, (uint32_t)ndw, "indirect baseVertex/baseInstance SH reg loc mismatch");
        const uint32_t expect_init = ext_is_indexed_indirect(expect_desc)
                                         ? NVMTL_EXT_V_0287F0_DI_SRC_SEL_DMA
                                         : NVMTL_EXT_V_0287F0_DI_SRC_SEL_AUTO_INDEX;
        if (info->indirect_initiator != expect_init)
            return ext_fail(info, (uint32_t)ndw, "indirect draw initiator mismatch vs descriptor");
        if (ext_is_indexed_indirect(expect_desc)) {
            const uint32_t expect_type = (expect_desc->index_type == NVMTL_GFX11_INDEX_UINT32)
                                             ? NVMTL_EXT_V_03090C_VGT_INDEX_32
                                             : NVMTL_EXT_V_03090C_VGT_INDEX_16;
            const uint64_t isz = (expect_desc->index_type == NVMTL_GFX11_INDEX_UINT32) ? 4ull : 2ull;
            if (!info->saw_vgt_index_type || info->last_vgt_index_type != expect_type ||
                !info->saw_index_base || !info->saw_index_buffer_size ||
                info->index_base_va != expect_desc->index_buffer_va ||
                info->index_buffer_size != (uint32_t)(expect_desc->index_buffer_size / isz))
                return ext_fail(info, (uint32_t)ndw, "indexed indirect VGT_INDEX_TYPE / INDEX_BASE / INDEX_BUFFER_SIZE mismatch");
        }
        if (info->direct_base_va != (expect_desc->buffer_va & ~7ull))
            return ext_fail(info, (uint32_t)ndw, "indirect SET_BASE decoded base VA mismatch");
    } else {
        if (ws.indirect_indexed_count > 0) {
            if (!info->saw_vgt_index_type || !info->saw_index_base ||
                !info->saw_index_buffer_size || info->index_buffer_size == 0u)
                return ext_fail(info, (uint32_t)ndw, "indexed indirect IB missing VGT_INDEX_TYPE/INDEX_BASE/INDEX_BUFFER_SIZE");
        }
    }
    info->error_reason = NULL;
    info->first_bad_dw = 0u;
    return NVMTL_GFX11_EXT_OK;
}
