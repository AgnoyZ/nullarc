/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_pm4_gfx11_render_ext.h - Extended GFX11 (gfx1103 Phoenix) Native Render PM4:
 *   1. Extended CB color format table (BGRA8/RGBA8 UNORM+SRGB, RGBA16F, RGB10A2/BGR10A2,
 *      R8/RG8/R16F/R32F/RG32F) with exact CB_COLOR_INFO + SX RB+ downconvert/epsilon encoding.
 *   2. 4x MSAA state + standard D3D/Metal 4x sample locations + clean 1x cold-state restore
 *      (including DB_Z_INFO.NUM_SAMPLES reset on null DS) + D32F SW_MODE=24 depth parity
 *      + 4x -> 1x resolve descriptor/sequence validation.
 *   3. Instanced & indirect draw PM4: PKT3_NUM_INSTANCES (0 = clean no-op, never 1),
 *      baseVertex/baseInstance (VGT offset + NGG-VS USER_DATA_GS pair, preserving s[0:1]
 *      ring_offsets prefix), PKT3_SET_BASE + PKT3_DRAW_INDIRECT / PKT3_DRAW_INDEX_INDIRECT
 *      with UInt16/UInt32 index type via SET_UCONFIG_REG_INDEX idx=2, INDEX_BASE,
 *      INDEX_BUFFER_SIZE and strict bounds/non-aliasing validation.
 *
 * All register addresses, shifts, enums, and packet layouts are verified against Mesa's
 * amdgfxregs.h, amd_cp_packets_gfx11.h, ac_descriptors.c, ac_formats.c, radv_cmd_buffer.c,
 * and si_state_draw.cpp. Pure C11: ZERO Objective-C, ZERO Vulkan, ZERO IOKit, ZERO live
 * GPU submissions.
 */
#ifndef NVMTL_PM4_GFX11_RENDER_EXT_H
#define NVMTL_PM4_GFX11_RENDER_EXT_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_pm4_gfx11_render.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Extended status codes ------------------------------------------------------------------------------------- */
typedef enum {
    NVMTL_GFX11_EXT_OK = 0,
    NVMTL_GFX11_EXT_ERR_ARG,
    NVMTL_GFX11_EXT_ERR_FORMAT,
    NVMTL_GFX11_EXT_ERR_RT_VA,
    NVMTL_GFX11_EXT_ERR_RT_DIM,
    NVMTL_GFX11_EXT_ERR_RT_PITCH,
    NVMTL_GFX11_EXT_ERR_MSAA,
    NVMTL_GFX11_EXT_ERR_DEPTH,
    NVMTL_GFX11_EXT_ERR_RESOLVE,
    NVMTL_GFX11_EXT_ERR_BLEND,
    NVMTL_GFX11_EXT_ERR_INDIRECT,
    NVMTL_GFX11_EXT_ERR_DRAW,
    NVMTL_GFX11_EXT_ERR_OVERFLOW,
    NVMTL_GFX11_EXT_ERR_VALIDATE,
} nvmtl_gfx11_ext_status;

/* ---- Extended pixel formats ------------------------------------------------------------------------------------ */
typedef enum {
    NVMTL_GFX11_FMT_INVALID = 0,
    NVMTL_GFX11_FMT_BGRA8_UNORM = 1,
    NVMTL_GFX11_FMT_BGRA8_SRGB = 2,
    NVMTL_GFX11_FMT_RGBA8_UNORM = 3,
    NVMTL_GFX11_FMT_RGBA8_SRGB = 4,
    NVMTL_GFX11_FMT_RGBA16_FLOAT = 5,
    NVMTL_GFX11_FMT_RGB10A2_UNORM = 6,
    NVMTL_GFX11_FMT_BGR10A2_UNORM = 7,
    NVMTL_GFX11_FMT_R8_UNORM = 8,
    NVMTL_GFX11_FMT_RG8_UNORM = 9,
    NVMTL_GFX11_FMT_R16_FLOAT = 10,
    NVMTL_GFX11_FMT_R32_FLOAT = 11,
    NVMTL_GFX11_FMT_RG32_FLOAT = 12,
    /* Fail-closed sentinels: compressed / depth formats are never accepted as color render targets. */
    NVMTL_GFX11_FMT_UNSUPPORTED_COMPRESSED = 0xE1,
    NVMTL_GFX11_FMT_UNSUPPORTED_ASTC = 0xE2,
    NVMTL_GFX11_FMT_UNSUPPORTED_DCC = 0xE3,
    NVMTL_GFX11_FMT_UNSUPPORTED_DEPTH = 0xE4,
} nvmtl_gfx11_ext_format;

/* Extra CB_COLOR_INFO bitfields not exported by nvmtl_pm4_gfx11_render.h. */
#define NVMTL_EXT_S_028C70_BLEND_BYPASS(x)        (((uint32_t)(x) & 0x1u)  << 16)
#define NVMTL_EXT_S_028C70_ROUND_MODE(x)          (((uint32_t)(x) & 0x1u)  << 18)

/* Extra CB format / number-type enum values (amdgfxregs.h:15837-15884). */
#define NVMTL_EXT_V_028C70_COLOR_8               1u
#define NVMTL_EXT_V_028C70_COLOR_16              2u
#define NVMTL_EXT_V_028C70_COLOR_8_8             3u
#define NVMTL_EXT_V_028C70_COLOR_32              4u
#define NVMTL_EXT_V_028C70_COLOR_16_16           5u
#define NVMTL_EXT_V_028C70_COLOR_2_10_10_10      9u
#define NVMTL_EXT_V_028C70_COLOR_8_8_8_8         10u
#define NVMTL_EXT_V_028C70_COLOR_32_32           11u
#define NVMTL_EXT_V_028C70_COLOR_16_16_16_16     12u
#define NVMTL_EXT_V_028C70_NUMBER_SRGB           6u
#define NVMTL_EXT_V_028C70_NUMBER_FLOAT          7u
#define NVMTL_EXT_V_028C70_SWAP_STD              0u
#define NVMTL_EXT_V_028C70_SWAP_ALT              1u
#define NVMTL_EXT_V_028C70_SWAP_STD_REV          2u
#define NVMTL_EXT_V_028C70_SWAP_ALT_REV          3u
#define NVMTL_EXT_V_028C70_BLEND_CLAMP           0x00008000u
#define NVMTL_EXT_V_028C70_SIMPLE_FLOAT          0x00020000u

/* SX RB+ export downconvert/epsilon enums (amdgfxregs.h:12575-12623). */
#define NVMTL_EXT_V_028754_SX_RT_EXPORT_NO_CONVERSION  0u
#define NVMTL_EXT_V_028754_SX_RT_EXPORT_32_R           1u
#define NVMTL_EXT_V_028754_SX_RT_EXPORT_32_A           2u
#define NVMTL_EXT_V_028754_SX_RT_EXPORT_2_10_10_10     4u
#define NVMTL_EXT_V_028754_SX_RT_EXPORT_8_8_8_8        5u
#define NVMTL_EXT_V_028754_SX_RT_EXPORT_16_16_GR       9u
#define NVMTL_EXT_V_028754_SX_RT_EXPORT_16_16_AR       10u
#define NVMTL_EXT_V_028758_10BIT_FORMAT_0_5            2u
#define NVMTL_EXT_V_028758_8BIT_FORMAT_0_5             6u

typedef struct {
    nvmtl_gfx11_ext_format format;
    const char *name;
    uint32_t bpp;             /* bytes per pixel */
    uint32_t cb_format;       /* V_028C70_COLOR_* (GFX11 FORMAT field, shift 0) */
    uint32_t number_type;     /* V_028C70_NUMBER_* */
    uint32_t comp_swap;       /* V_028C70_SWAP_* */
    uint32_t blend_clamp;
    uint32_t blend_bypass;
    uint32_t simple_float;
    uint32_t round_mode;
    uint32_t force_dst_alpha_1;
    uint32_t sx_downconvert_fp16; /* RB+ SX downconvert for SPI_SHADER_FP16_ABGR */
    uint32_t sx_epsilon_fp16;     /* SX_BLEND_OPT_EPSILON nibble */
    uint32_t cb_color_info;       /* exact S_028C70_* word (GFX11) */
} nvmtl_gfx11_ext_format_info;

const char *nvmtl_gfx11_ext_status_name(nvmtl_gfx11_ext_status st);
const char *nvmtl_gfx11_ext_format_name(nvmtl_gfx11_ext_format fmt);
const nvmtl_gfx11_ext_format_info *nvmtl_gfx11_ext_format_lookup(nvmtl_gfx11_ext_format fmt);
uint32_t nvmtl_gfx11_ext_format_bpp(nvmtl_gfx11_ext_format fmt);

/* Compute RB+ SX_PS_DOWNCONVERT/SX_BLEND_OPT_EPSILON for one MRT (spi format in low nibble, 1..9, upper bits 0). */
nvmtl_gfx11_ext_status nvmtl_gfx11_ext_sx_encode(nvmtl_gfx11_ext_format fmt,
                                                 uint32_t spi_shader_col_format,
                                                 uint32_t *downconvert_out,
                                                 uint32_t *epsilon_out);

/* ---- Extended render target descriptor + CB0 emitter ----------------------------------------------------------- */
typedef struct {
    uint64_t gpu_va;          /* 256-byte aligned, canonical 48-bit GPU VA */
    uint32_t width;           /* 1..16384 */
    uint32_t height;          /* 1..16384 */
    uint32_t pitch_bytes;     /* 256-byte aligned, divisible by format bpp, >= width*bpp, pitch_px <= 16384 */
    nvmtl_gfx11_ext_format format;
    uint32_t sample_count;    /* 1 or 4 */
    uint32_t write_mask;      /* 4-bit RGBA target mask; 0 means default 0xF, >0xF rejected */
} nvmtl_gfx11_ext_rt_desc;

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_rt_validate(const nvmtl_gfx11_ext_rt_desc *rt);
/* Conservative byte span for aliasing/bounds checks: pitch * height * sample_count (0 if invalid). */
uint64_t nvmtl_gfx11_ext_rt_min_span_bytes(const nvmtl_gfx11_ext_rt_desc *rt);

typedef struct {
    uint32_t cb_color0_view;
    uint32_t cb_color0_info;
    uint32_t cb_color0_attrib;
    uint32_t cb_color0_base;
    uint32_t cb_color0_base_ext;
    uint32_t cb_color0_attrib2;
    uint32_t cb_color0_attrib3;
    uint32_t cb_target_mask;
    uint32_t cb_shader_mask;
    uint32_t cb_color_control;
    uint32_t cb_blend0_control;
    uint32_t sx_ps_downconvert;
    uint32_t sx_blend_opt_epsilon;
    uint32_t sx_mrt0_blend_opt;
    uint32_t spi_shader_col_format;
    uint32_t pitch_pixels;
    uint32_t sample_log2;
} nvmtl_gfx11_ext_cb0_info;

/* Emit complete CB0 state for an extended format/sample-count target (44 dwords). Atomic rollback. */
nvmtl_gfx11_ext_status nvmtl_gfx11_ext_emit_cb0(nvmtl_gfx11_ib *ib,
                                                const nvmtl_gfx11_ext_rt_desc *rt,
                                                nvmtl_gfx11_blend_mode blend,
                                                uint32_t spi_shader_col_format,
                                                nvmtl_gfx11_ext_cb0_info *info_out);

/* ---- 4x MSAA state, 1x cold-state restore, D32F parity & Resolve ----------------------------------------------- */
/* Missing depth/context register addresses (matched to Mesa amdgfxregs.h GFX11). */
#define NVMTL_EXT_R_028008_DB_DEPTH_VIEW           0x00028008u
#define NVMTL_EXT_R_028014_DB_HTILE_DATA_BASE      0x00028014u
#define NVMTL_EXT_R_02801C_DB_DEPTH_SIZE_XY        0x0002801Cu
#define NVMTL_EXT_R_02802C_DB_DEPTH_CLEAR          0x0002802Cu
#define NVMTL_EXT_R_028048_DB_Z_READ_BASE          0x00028048u
#define NVMTL_EXT_R_02804C_DB_STENCIL_READ_BASE    0x0002804Cu
#define NVMTL_EXT_R_028050_DB_Z_WRITE_BASE         0x00028050u
#define NVMTL_EXT_R_028054_DB_STENCIL_WRITE_BASE   0x00028054u
#define NVMTL_EXT_R_028068_DB_Z_READ_BASE_HI       0x00028068u
#define NVMTL_EXT_R_02806C_DB_STENCIL_READ_BASE_HI 0x0002806Cu
#define NVMTL_EXT_R_028070_DB_Z_WRITE_BASE_HI      0x00028070u
#define NVMTL_EXT_R_028074_DB_STENCIL_WRITE_BASE_HI 0x00028074u
#define NVMTL_EXT_R_028078_DB_HTILE_DATA_BASE_HI   0x00028078u
#define NVMTL_EXT_R_028ABC_DB_HTILE_SURFACE        0x00028ABCu

#define NVMTL_EXT_S_028008_Z_READ_ONLY(x)          (((uint32_t)(x) & 0x1u) << 24)
#define NVMTL_EXT_S_02801C_X_MAX(x)                (((uint32_t)(x) & 0x3FFFu) << 0)
#define NVMTL_EXT_S_02801C_Y_MAX(x)                (((uint32_t)(x) & 0x3FFFu) << 16)
#define NVMTL_EXT_S_028040_FORMAT(x)               (((uint32_t)(x) & 0x3u) << 0)
#define NVMTL_EXT_S_028040_NUM_SAMPLES(x)          (((uint32_t)(x) & 0x3u) << 2)
#define NVMTL_EXT_S_028040_SW_MODE(x)              (((uint32_t)(x) & 0x1Fu) << 4)
#define NVMTL_EXT_S_028040_MAXMIP(x)               (((uint32_t)(x) & 0xFu) << 16)
#define NVMTL_EXT_S_028040_ITERATE_256(x)          (((uint32_t)(x) & 0x1u) << 20)
#define NVMTL_EXT_V_028040_Z_INVALID               0u
#define NVMTL_EXT_V_028040_Z_32_FLOAT              3u
#define NVMTL_EXT_S_028068_BASE_HI(x)              (((uint32_t)(x) & 0xFFu) << 0)

#define NVMTL_EXT_S_028804_MAX_ANCHOR_SAMPLES(x)       (((uint32_t)(x) & 0x7u) << 0)
#define NVMTL_EXT_S_028804_PS_ITER_SAMPLES(x)          (((uint32_t)(x) & 0x7u) << 4)
#define NVMTL_EXT_S_028804_MASK_EXPORT_NUM_SAMPLES(x)  (((uint32_t)(x) & 0x7u) << 8)
#define NVMTL_EXT_S_028804_ALPHA_TO_MASK_NUM_SAMPLES(x) (((uint32_t)(x) & 0x7u) << 12)
#define NVMTL_EXT_S_028804_HIGH_QUALITY_INTERSECTIONS(x) (((uint32_t)(x) & 0x1u) << 16)
#define NVMTL_EXT_S_028804_INCOHERENT_EQAA_READS(x)    (((uint32_t)(x) & 0x1u) << 17)
#define NVMTL_EXT_S_028804_STATIC_ANCHOR_ASSOCIATIONS(x) (((uint32_t)(x) & 0x1u) << 20)

#define NVMTL_EXT_S_028B70_ALPHA_TO_MASK_ENABLE(x)  (((uint32_t)(x) & 0x1u) << 0)
#define NVMTL_EXT_S_028B70_ALPHA_TO_MASK_OFFSET0(x) (((uint32_t)(x) & 0x3u) << 8)
#define NVMTL_EXT_S_028B70_ALPHA_TO_MASK_OFFSET1(x) (((uint32_t)(x) & 0x3u) << 10)
#define NVMTL_EXT_S_028B70_ALPHA_TO_MASK_OFFSET2(x) (((uint32_t)(x) & 0x3u) << 12)
#define NVMTL_EXT_S_028B70_ALPHA_TO_MASK_OFFSET3(x) (((uint32_t)(x) & 0x3u) << 14)
#define NVMTL_EXT_S_028B70_OFFSET_ROUND(x)          (((uint32_t)(x) & 0x1u) << 16)

#define NVMTL_EXT_S_028A48_MSAA_ENABLE(x)           (((uint32_t)(x) & 0x1u) << 0)
#define NVMTL_EXT_S_028A48_VPORT_SCISSOR_ENABLE(x)  (((uint32_t)(x) & 0x1u) << 1)
#define NVMTL_EXT_S_028A48_ALTERNATE_RBS_PER_TILE(x) (((uint32_t)(x) & 0x1u) << 5)

#define NVMTL_EXT_S_028BE0_MSAA_NUM_SAMPLES(x)      (((uint32_t)(x) & 0x7u) << 0)
#define NVMTL_EXT_S_028BE0_MAX_SAMPLE_DIST(x)       (((uint32_t)(x) & 0xFu) << 13)
#define NVMTL_EXT_S_028BE0_MSAA_EXPOSED_SAMPLES(x)  (((uint32_t)(x) & 0x7u) << 20)
#define NVMTL_EXT_S_028BE0_COVERED_CENTROID_IS_CENTER(x) (((uint32_t)(x) & 0x1u) << 29)

#define NVMTL_EXT_S_028BD4_DISTANCE_0(x)            (((uint32_t)(x) & 0xFu) << 0)
#define NVMTL_EXT_S_028BD4_DISTANCE_1(x)            (((uint32_t)(x) & 0xFu) << 4)
#define NVMTL_EXT_S_028BD4_DISTANCE_2(x)            (((uint32_t)(x) & 0xFu) << 8)
#define NVMTL_EXT_S_028BD4_DISTANCE_3(x)            (((uint32_t)(x) & 0xFu) << 12)
#define NVMTL_EXT_S_028BD4_DISTANCE_4(x)            (((uint32_t)(x) & 0xFu) << 16)
#define NVMTL_EXT_S_028BD4_DISTANCE_5(x)            (((uint32_t)(x) & 0xFu) << 20)
#define NVMTL_EXT_S_028BD4_DISTANCE_6(x)            (((uint32_t)(x) & 0xFu) << 24)
#define NVMTL_EXT_S_028BD4_DISTANCE_7(x)            (((uint32_t)(x) & 0xFu) << 28)

#define NVMTL_EXT_S_028BF8_S0_X(x)                  (((uint32_t)(x) & 0xFu) << 0)
#define NVMTL_EXT_S_028BF8_S0_Y(x)                  (((uint32_t)(x) & 0xFu) << 4)
#define NVMTL_EXT_S_028BF8_S1_X(x)                  (((uint32_t)(x) & 0xFu) << 8)
#define NVMTL_EXT_S_028BF8_S1_Y(x)                  (((uint32_t)(x) & 0xFu) << 12)
#define NVMTL_EXT_S_028BF8_S2_X(x)                  (((uint32_t)(x) & 0xFu) << 16)
#define NVMTL_EXT_S_028BF8_S2_Y(x)                  (((uint32_t)(x) & 0xFu) << 20)
#define NVMTL_EXT_S_028BF8_S3_X(x)                  (((uint32_t)(x) & 0xFu) << 24)
#define NVMTL_EXT_S_028BF8_S3_Y(x)                  (((uint32_t)(x) & 0xFu) << 28)

/* Standard 4x D3D/Metal sample pattern FILL_SREG(-2,-6, 6,-2, -6,2, 2,6) = 0x622AE6AE
 * with centroid priority 0x32103210 (radv_device.c:957-980). */
#define NVMTL_EXT_SAMPLE_LOCS_4X                   0x622AE6AEu
#define NVMTL_EXT_SAMPLE_LOCS_1X                   0x00000000u
#define NVMTL_EXT_CENTROID_PRIORITY_4X             0x32103210u
#define NVMTL_EXT_CENTROID_PRIORITY_1X             0x00000000u
#define NVMTL_EXT_PA_SC_AA_CONFIG_4X               0x2020C002u
#define NVMTL_EXT_PA_SC_AA_CONFIG_1X               0x00000000u
#define NVMTL_EXT_PA_SC_MODE_CNTL_0_4X             0x00000023u /* ALT_RBS | VPORT_SCISSOR | MSAA */
#define NVMTL_EXT_PA_SC_MODE_CNTL_0_1X             0x00000022u /* ALT_RBS | VPORT_SCISSOR */
#define NVMTL_EXT_DB_EQAA_BASE                     0x00130000u
#define NVMTL_EXT_DB_EQAA_4X                       0x00132202u
#define NVMTL_EXT_DB_ALPHA_TO_MASK_4X              0x00018700u
#define NVMTL_EXT_DB_ALPHA_TO_MASK_1X              0x00000000u
#define NVMTL_EXT_CB_COLOR0_ATTRIB3_VAL            0x01000001u /* MIP0_DEPTH=1 | SW_LINEAR | RSRC_TEX_2D */
#define NVMTL_EXT_DB_Z_INFO_NULL_1X                0x00000000u
#define NVMTL_EXT_DB_Z_INFO_NULL_4X                0x00000008u /* Z_INVALID | NUM_SAMPLES(log2(4)=2) */
#define NVMTL_EXT_DB_Z_INFO_D32F_1X                0x00100183u /* Z_32_FLOAT | SW_64KB_Z_X(24) | ITERATE_256 */
#define NVMTL_EXT_DB_Z_INFO_D32F_4X                0x0010018Bu /* + NUM_SAMPLES(2)<<2 */
#define NVMTL_EXT_SW_MODE_64KB_Z_X                 24u
#define NVMTL_EXT_DB_VA_ALIGN                      65536ull /* 64 KiB */
#define NVMTL_EXT_AA_MASK_ALL                      0xFFFFFFFFu

#define NVMTL_EXT_MSAA_STATE_DW_NO_DEPTH           42u
#define NVMTL_EXT_MSAA_STATE_DW_DEPTH_ACTIVE       79u

typedef enum {
    NVMTL_GFX11_DEPTH_FMT_NONE = 0,
    NVMTL_GFX11_DEPTH_FMT_D32_FLOAT = 1,
} nvmtl_gfx11_ext_depth_format;

typedef struct {
    nvmtl_gfx11_ext_depth_format format; /* NONE (null DS) or D32_FLOAT */
    uint32_t width;                       /* must match color width when active */
    uint32_t height;                      /* must match color height when active */
    uint32_t sample_count;                /* must equal color sample_count (parity) */
    uint32_t sw_mode;                     /* must be 24 (SW_64KB_Z_X) for D32_FLOAT */
    uint64_t z_gpu_va;                    /* non-zero, 64 KiB aligned, canonical */
    uint32_t clear_depth_bits;            /* DB_DEPTH_CLEAR bit pattern */
    uint32_t z_read_only;                 /* 0 or 1 */
} nvmtl_gfx11_ext_depth_desc;

typedef struct {
    uint32_t sample_count;        /* 1 or 4 */
    uint32_t sample_log2;         /* 0 or 2 */
    uint32_t pa_sc_aa_config;
    uint32_t pa_sc_mode_cntl_0;
    uint32_t pa_sc_centroid_priority_0;
    uint32_t pa_sc_centroid_priority_1;
    uint32_t pa_sc_sample_locs_x0y0;
    uint32_t pa_sc_sample_locs_x1y0;
    uint32_t pa_sc_sample_locs_x0y1;
    uint32_t pa_sc_sample_locs_x1y1;
    uint32_t pa_sc_aa_mask_x0y0_x1y0;
    uint32_t pa_sc_aa_mask_x0y1_x1y1;
    uint32_t db_eqaa;
    uint32_t db_alpha_to_mask;
    uint32_t cb_color0_attrib;
    uint32_t cb_color0_attrib3;
    uint32_t force_dst_alpha_1;
    uint32_t db_z_info;
    uint32_t db_stencil_info;
    int depth_active;
    uint32_t depth_format;
    uint32_t depth_width;
    uint32_t depth_height;
    uint32_t depth_sample_count;
    uint32_t depth_sw_mode;
    uint64_t depth_z_va;
    uint32_t depth_clear_bits;
    uint32_t depth_read_only;
} nvmtl_gfx11_ext_msaa_state;

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_encode_msaa_state(uint32_t color_width,
                                                         uint32_t color_height,
                                                         uint32_t sample_count,
                                                         const nvmtl_gfx11_ext_depth_desc *depth,
                                                         uint32_t force_dst_alpha_1,
                                                         nvmtl_gfx11_ext_msaa_state *out);
nvmtl_gfx11_ext_status nvmtl_gfx11_ext_encode_msaa_state_for_rt(const nvmtl_gfx11_ext_rt_desc *rt,
                                                                 const nvmtl_gfx11_ext_depth_desc *depth,
                                                                 nvmtl_gfx11_ext_msaa_state *out);
nvmtl_gfx11_ext_status nvmtl_gfx11_ext_validate_msaa_state(const nvmtl_gfx11_ext_msaa_state *st);
nvmtl_gfx11_ext_status nvmtl_gfx11_ext_emit_msaa_state(nvmtl_gfx11_ib *ib, const nvmtl_gfx11_ext_msaa_state *st);
nvmtl_gfx11_ext_status nvmtl_gfx11_ext_emit_msaa_restore_1x(nvmtl_gfx11_ib *ib);

/* 4x -> 1x resolve descriptor and emitters. */
typedef struct {
    nvmtl_gfx11_ext_rt_desc src;      /* must be 4x */
    nvmtl_gfx11_ext_rt_desc dst;      /* must be 1x, same dimensions/format */
    uint64_t src_span_bytes;          /* >= rt_min_span_bytes(src) */
    uint64_t dst_span_bytes;          /* >= rt_min_span_bytes(dst) */
} nvmtl_gfx11_ext_resolve_desc;

#define NVMTL_EXT_RESOLVE_DW 139u

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_validate_resolve(const nvmtl_gfx11_ext_resolve_desc *desc);
/* Emit 1x cold restore + CB0(dst) + viewport/scissor + fullscreen triangle + CB/GL2 flush (139 dw). */
nvmtl_gfx11_ext_status nvmtl_gfx11_ext_emit_resolve(nvmtl_gfx11_ib *ib,
                                                    const nvmtl_gfx11_ext_resolve_desc *desc,
                                                    uint32_t *ndw_out);

/* ---- Instanced & Indirect Draw PM4 ----------------------------------------------------------------------------- */
#define NVMTL_EXT_PKT3_SET_BASE                    0x11u
#define NVMTL_EXT_PKT3_INDEX_BUFFER_SIZE           0x13u
#define NVMTL_EXT_PKT3_DRAW_INDIRECT               0x24u
#define NVMTL_EXT_PKT3_DRAW_INDEX_INDIRECT         0x25u
#define NVMTL_EXT_PKT3_INDEX_BASE                  0x26u
#define NVMTL_EXT_PKT3_DRAW_INDEX_2                0x27u
#define NVMTL_EXT_PKT3_INDEX_TYPE_LEGACY           0x2Au

#define NVMTL_EXT_SET_BASE_INDEX_GRAPHICS          1u /* RADV/RadeonSI emit base_index=1 for graphics indirect */
#define NVMTL_EXT_DRAW_INDIRECT_PAYLOAD_DW         4u
#define NVMTL_EXT_DRAW_INDEX_INDIRECT_PAYLOAD_DW   4u
#define NVMTL_EXT_DRAW_INDIRECT_RECORD_BYTES       16u
#define NVMTL_EXT_DRAW_INDEX_INDIRECT_RECORD_BYTES 20u
#define NVMTL_EXT_MAX_INDIRECT_DRAWS               64u

#define NVMTL_EXT_V_0287F0_DI_SRC_SEL_DMA          0u
#define NVMTL_EXT_V_0287F0_DI_SRC_SEL_IMMEDIATE    1u
#define NVMTL_EXT_V_0287F0_DI_SRC_SEL_AUTO_INDEX   2u

#define NVMTL_EXT_R_03090C_VGT_INDEX_TYPE          0x0003090Cu
#define NVMTL_EXT_V_7A1_INDEX_TYPE                 2u
#define NVMTL_EXT_V_03090C_VGT_INDEX_16            0u
#define NVMTL_EXT_V_03090C_VGT_INDEX_32            1u
#define NVMTL_EXT_V_03090C_VGT_INDEX_8             2u

#define NVMTL_EXT_V_008958_DI_PT_POINTLIST         1u
#define NVMTL_EXT_V_008958_DI_PT_TRILIST           4u
#define NVMTL_EXT_V_008958_DI_PT_RECTLIST          17u
#define NVMTL_EXT_V_008958_DI_PT_MAX               17u

#define NVMTL_EXT_USER_DATA_GS_SLOT_MAX            (NVMTL_GFX11_MAX_USER_SGPRS - 2u) /* 14; pair fits 16 SGPRs */
/* SGPR location encoding (reg - SH_REG_BASE) >> 2 for SPI_SHADER_USER_DATA_GS_0 = 0xB230. */
#define NVMTL_EXT_GS_USER_DATA0_LOC                ((NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 - \
                                                     NVMTL_GFX11_SH_REG_BASE) >> 2) /* 0x8C */

typedef enum {
    NVMTL_GFX11_INDEX_NONE = 0,
    NVMTL_GFX11_INDEX_UINT16 = 1,
    NVMTL_GFX11_INDEX_UINT32 = 2,
    NVMTL_GFX11_INDEX_UINT8_UNSUPPORTED = 3,
} nvmtl_gfx11_ext_index_type;

typedef struct {
    uint64_t buffer_va;          /* indirect argument buffer VA; non-zero, 4B aligned, canonical */
    uint64_t buffer_size;        /* buffer size in bytes */
    uint32_t offset_bytes;       /* starting byte offset within buffer (4B aligned) */
    uint32_t stride_bytes;       /* per-draw record stride (4B aligned; >=16 non-indexed, >=20 indexed) */
    uint32_t draw_count;         /* number of indirect records (0 = clean no-op, emits 0 dwords) */
    nvmtl_gfx11_ext_index_type index_type; /* NONE (non-indexed), UINT16 or UINT32 indexed */
    uint32_t vs_user_data_slot;  /* NGG-VS user SGPR pair slot (0..14) for baseVertex/baseInstance */
    uint64_t index_buffer_va;    /* indexed only: IBO VA, non-zero, canonical, aligned to index size */
    uint64_t index_buffer_size;  /* indexed only: IBO byte size, multiple of index size, non-zero */
} nvmtl_gfx11_ext_indirect_desc;

/* Decoded/validated view of an extended render stream. */
typedef struct {
    uint32_t packet_count;
    uint32_t context_reg_writes;
    uint32_t sh_reg_writes;
    uint32_t uconfig_reg_writes;
    uint32_t event_writes;
    uint32_t release_mem_count;
    uint32_t acquire_mem_count;
    uint32_t pws_release_count;
    uint32_t pws_acquire_count;
    uint32_t eop_fence_count;
    uint32_t num_instances_count;
    uint32_t direct_draw_count;     /* DRAW_INDEX_AUTO packets */
    uint32_t draw_index2_count;     /* PKT3_DRAW_INDEX_2 packets */
    uint32_t indirect_draw_count;   /* DRAW_INDIRECT + DRAW_INDEX_INDIRECT packets */
    uint32_t draw_count;            /* total draw packets */
    uint32_t first_bad_dw;
    uint32_t last_num_instances;
    uint32_t direct_vertex_count;
    uint32_t direct_initiator;
    uint32_t last_prim_type;
    uint32_t last_out_prim_type;
    uint32_t last_vgt_index_type;   /* 0=UINT16, 1=UINT32, 0xFFFFFFFF = none */
    uint32_t index_buffer_size;     /* INDEX_BUFFER_SIZE word (max index count) */
    uint32_t last_base_index;       /* SET_BASE base_index */
    uint32_t indirect_data_offset;  /* last indirect packet data_offset */
    uint32_t indirect_vtx_loc;      /* last indirect baseVertex SH reg loc */
    uint32_t indirect_inst_loc;     /* last indirect baseInstance SH reg loc */
    uint32_t indirect_initiator;    /* last indirect draw initiator */
    uint32_t last_ge_indx_offset;   /* R_030928 GE_INDX_OFFSET value */
    uint32_t last_instance_base_id; /* R_030968 VGT_INSTANCE_BASE_ID value */
    uint32_t last_gs_user_data0;    /* SPI_SHADER_USER_DATA_GS_0 */
    uint32_t last_gs_user_data1;    /* SPI_SHADER_USER_DATA_GS_1 */
    uint32_t last_cb_color0_info;
    uint32_t last_cb_color0_attrib;
    uint32_t last_cb_color0_attrib2;
    uint32_t last_cb_color0_attrib3;
    uint32_t last_pa_sc_aa_config;
    uint32_t last_pa_sc_mode_cntl_0;
    uint32_t last_db_eqaa;
    uint32_t last_db_alpha_to_mask;
    uint32_t last_db_z_info;
    uint32_t last_db_stencil_info;
    uint32_t last_sample_locs_x0y0;
    uint32_t last_sample_locs_x1y0;
    uint32_t last_sample_locs_x0y1;
    uint32_t last_sample_locs_x1y1;
    uint32_t last_centroid_priority_0;
    uint32_t last_centroid_priority_1;
    uint32_t last_release_w1;
    uint32_t last_fence_w1;
    uint32_t last_fence_w2;
    uint32_t sample_count;          /* decoded 1 or 4 */
    uint64_t direct_base_va;        /* SET_BASE decoded 8B-aligned base VA */
    uint64_t index_base_va;         /* INDEX_BASE decoded VA */
    uint64_t last_fence_va;         /* 64-bit EOP fence VA */
    uint64_t last_fence_seq;        /* 64-bit EOP fence sequence */
    const char *error_reason;
    int saw_draw;
    int saw_num_instances;
    int saw_set_base;
    int saw_vgt_index_type;
    int saw_index_base;
    int saw_index_buffer_size;
    int saw_cb0;
    int saw_msaa_4x;
    int saw_msaa_1x_state;
    int saw_pws_release;
    int saw_pws_acquire;
    int saw_pws_gl2_wb;
    int saw_eop_fence;
    int saw_vgt_flush;
    int saw_cb_meta_flush;
    int saw_ts_flush;
    int saw_legacy_vs;
} nvmtl_gfx11_ext_draw_validate_info;

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_emit_num_instances(nvmtl_gfx11_ib *ib,
                                                          uint32_t instance_count,
                                                          uint32_t *ndw_out);
nvmtl_gfx11_ext_status nvmtl_gfx11_ext_emit_draw_offsets(nvmtl_gfx11_ib *ib,
                                                         uint32_t base_vertex,
                                                         uint32_t base_instance,
                                                         uint32_t vs_user_data_slot,
                                                         uint32_t *ndw_out);
nvmtl_gfx11_ext_status nvmtl_gfx11_ext_emit_indirect_draw(nvmtl_gfx11_ib *ib,
                                                          const nvmtl_gfx11_ext_indirect_desc *desc,
                                                          uint32_t *ndw_out);

nvmtl_gfx11_ext_status nvmtl_gfx11_ext_validate_draw_ib(const uint32_t *ib,
                                                        size_t ndw,
                                                        nvmtl_gfx11_ext_draw_validate_info *info_out);
nvmtl_gfx11_ext_status nvmtl_gfx11_ext_validate_msaa_ib(const uint32_t *ib,
                                                        size_t ndw,
                                                        const nvmtl_gfx11_ext_msaa_state *expect_state,
                                                        nvmtl_gfx11_ext_draw_validate_info *info_out);
nvmtl_gfx11_ext_status nvmtl_gfx11_ext_validate_resolve_ib(const uint32_t *ib,
                                                           size_t ndw,
                                                           const nvmtl_gfx11_ext_resolve_desc *expect_desc,
                                                           nvmtl_gfx11_ext_draw_validate_info *info_out);
nvmtl_gfx11_ext_status nvmtl_gfx11_ext_validate_indirect_ib(const uint32_t *ib,
                                                            size_t ndw,
                                                            const nvmtl_gfx11_ext_indirect_desc *expect_desc,
                                                            nvmtl_gfx11_ext_draw_validate_info *info_out);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_PM4_GFX11_RENDER_EXT_H */
