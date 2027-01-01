/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_render_g1_exec.h - Native Render G1a (Item 148): Standalone Offscreen
 * G1 Compositor PM4 Executor, Built-in CP Packet Validator, Stage 3 Phase 9 VS/PS
 * Binding Contract, and Shadow Dry-Run Profiler.
 *
 * Pure C11, ZERO Objective-C, ZERO Vulkan, ZERO Mesa runtime, ZERO IOKit dependencies.
 * Compiles standalone under -std=c11 -Wall -Wextra -Werror with ASan+UBSan.
 *
 * Architecture & Safety Invariants:
 *   1. HARD PRE-FLIGHT GATE: nvmtl_g1_exec_encode_pass() ALWAYS invokes
 *      nvmtl_g1_classify_pass() and nvmtl_g1_plan_barriers() before emitting a single
 *      PM4 dword. Any fail-closed fallback bit causes an immediate atomic refusal with
 *      the exact fallback bitmask and zero IB bytes written.
 *   2. GFX11 (gfx1103 Phoenix) ATTRIBUTE RING INVARIANT: Always emits EOP idle wait +
 *      R_031110_SPI_GS_THROTTLE_CNTL1..R_03111C_SPI_ATTRIBUTE_RING_SIZE (`0x31118` /
 *      `0x3111C`) before the first draw when any varying/attribute export is active
 *      (and validates non-zero BASE/SIZE in nvmtl_g1_exec_validate_ib()) so the encoder
 *      can NEVER hit the G0.5 `dw=510` SPI attribute-ring omission.
 *   3. STAGE 3 PHASE 9 VS/PS METADATA COMPATIBILITY: Accepts Stage 3 Phase 9 register
 *      metadata (`RSRC1..4`, `SPI_VS_OUT_CONFIG`, `SPI_SHADER_POS_FORMAT`,
 *      `PA_CL_VS_OUT_CNTL`, `SPI_PS_INPUT_ENA/ADDR`, `SPI_PS_IN_CONTROL`,
 *      `SPI_SHADER_COL_FORMAT`, `CB_SHADER_MASK`, `SPI_BARYC_CNTL`,
 *      `DB_SHADER_CONTROL`, `SPI_PS_INPUT_CNTL_0..15`) directly for solid-fill,
 *      2D linear textured quad, and rounded-rect SDF clip mask shaders.
 *   4. ZERO-COPY DISPLAY HANDOFF & CACHE COHERENCY: Emits pre-pass ACQUIRE_MEM
 *      (I$/K$/L0/L1/L2 invalidate), inter-draw CB/GL2 RAW hazard barriers when flagged
 *      by nvmtl_g1_plan_barriers(), and post-pass VGT_FLUSH + FLUSH_AND_INV_CB_META +
 *      RELEASE_MEM (FLUSH_AND_INV_CB_DATA_TS + GLM/GL2 WB+INV + optional 64-bit fence
 *      write for PhxAccel display handoff) + PWS ACQUIRE_MEM.
 *   5. SHADOW DRY-RUN PROFILER: Read-only frame/pass profiler recording eligible vs
 *      fallback counts, estimated PM4 dword budget, tier split, and top fallback
 *      reason histogram — ready for a future read-only NVMTLObjects.m hook without
 *      altering a single rendered pixel.
 */
#ifndef NVMTL_NATIVE_RENDER_G1_EXEC_H
#define NVMTL_NATIVE_RENDER_G1_EXEC_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_native_render_g1_plan.h"
#include "nvmtl_pm4_gfx11_render.h"
#include "nvmtl_pm4_gfx11_tex.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Additional GFX11 Registers & Bitfields verified against Mesa amdgfxregs.h / amd_cp_packets_gfx11.h ---------- */

/* SPI_PS_INPUT_ENA / SPI_PS_INPUT_ADDR GFX11 hardware invariant masks
 * (Mesa src/amd/vulkan/radv_shader.c:3991-4019 radv_compute_spi_ps_input()):
 *  1. POS_W_FLOAT_ENA (bit 11) requires at least one PERSP_x barycentric bit (0..3).
 *  2. Every GFX11 PS must enable at least one of PERSP_x (0..3), LINEAR_x (4..6),
 *     or LINE_STIPPLE_TEX_ENA (7); POS_x/FRONT_FACE alone wedge SPI wave dispatch. */
#define NVMTL_G1_SPI_PS_PERSP_ANY_MASK              0x0000000Fu
#define NVMTL_G1_SPI_PS_BARYC_OR_STIPPLE_MASK       0x000000FFu
#define NVMTL_G1_SPI_PS_POS_W_FLOAT_ENA             (1u << 11)

/* SPI_PS_INPUT_CNTL_0..15 (R_028644 + 4*i, amdgfxregs.h:11839) */
#define NVMTL_G1_R_028644_SPI_PS_INPUT_CNTL_0       0x00028644u
#define NVMTL_G1_MAX_PS_INPUT_CNTL                  16u

/* GFX11 Graphics Scratch Ring context registers (amdgfxregs.h:12455-12466, ac_cmdbuf_cp.c:382-397) */
#define NVMTL_G1_R_0286E8_SPI_TMPRING_SIZE          0x000286E8u
#define NVMTL_G1_R_0286EC_SPI_GFX_SCRATCH_BASE_LO   0x000286ECu
#define NVMTL_G1_R_0286F0_SPI_GFX_SCRATCH_BASE_HI   0x000286F0u
#define NVMTL_G1_S_0286E8_WAVES(x)                  (((uint32_t)(x) & 0xFFFu)   << 0)
#define NVMTL_G1_S_0286E8_WAVESIZE(x)               (((uint32_t)(x) & 0x3FFFFu) << 12)
#define NVMTL_G1_G_0286E8_WAVES(x)                  (((uint32_t)(x) >> 0)  & 0xFFFu)
#define NVMTL_G1_G_0286E8_WAVESIZE(x)               (((uint32_t)(x) >> 12) & 0x3FFFFu)
#define NVMTL_G1_SCRATCH_BASE_ALIGN                 256u        /* SPI_GFX_SCRATCH_BASE_LO = va >> 8 */
#define NVMTL_G1_SCRATCH_WAVESIZE_GRANULARITY       256u        /* GFX11 scratch_wavesize_granularity_shift = 8 */
#define NVMTL_G1_SCRATCH_MAX_WAVES_PER_SE           0xFFFu      /* 12-bit WAVES field (per SE on GFX11) */
#define NVMTL_G1_SCRATCH_DEFAULT_WAVES_PHOENIX      384u        /* 32 waves * 12 CUs (1 SE, 2 SA, 6 CU/SA) */

/* RSRC2 SCRATCH_EN bit (identical bit 0 on R_00B22C_SPI_SHADER_PGM_RSRC2_GS & R_00B02C_SPI_SHADER_PGM_RSRC2_PS) */
#define NVMTL_G1_RSRC2_SCRATCH_EN                   0x00000001u

/* GFX11 Attribute Ring UCONFIG registers (amdgfxregs.h:18633-18696, ac_cmdbuf_cp.c:295-310) */
#define NVMTL_G1_R_031110_SPI_GS_THROTTLE_CNTL1     0x00031110u
#define NVMTL_G1_R_031114_SPI_GS_THROTTLE_CNTL2     0x00031114u
#define NVMTL_G1_R_031118_SPI_ATTRIBUTE_RING_BASE   0x00031118u
#define NVMTL_G1_R_03111C_SPI_ATTRIBUTE_RING_SIZE   0x0003111Cu

#define NVMTL_G1_SPI_GS_THROTTLE_CNTL1_VAL          0x12355123u /* ac_cmdbuf_cp.c:304 */
#define NVMTL_G1_SPI_GS_THROTTLE_CNTL2_VAL          0x0001544Du /* ac_cmdbuf_cp.c:305 */

#define NVMTL_G1_S_03111C_MEM_SIZE(x)               (((uint32_t)(x) & 0xFFu) << 0)
#define NVMTL_G1_S_03111C_BIG_PAGE(x)               (((uint32_t)(x) & 0x1u)  << 16)
#define NVMTL_G1_S_03111C_L1_POLICY(x)              (((uint32_t)(x) & 0x3u)  << 17)

/* Exact GFX11 SPI_ATTRIBUTE_RING_BASE (R_031118) encoding per Mesa ac_cmdbuf_cp.c:306:
 * programs VA[47:16] = (uint32_t)(va >> 16) WITHOUT masking to 32 bits first, so PhxBringup's
 * va_high_first (0xFFFF800000000000) encodes cleanly as 0x80000000 (not 0). */
#define NVMTL_G1_ATTR_RING_BASE_ENCODE(va)          ((uint32_t)((uint64_t)(va) >> 16))
#define NVMTL_G1_ATTR_RING_BASE_HI16_EXPECTED       ((uint32_t)(NVMTL_PM4_DESC_PTR_HIGH & 0xFFFFu)) /* 0x8000 */
#define NVMTL_G1_SPI_ATTR_RING_SIZE_768K_VAL        0x0002000Bu /* MEM_SIZE(11) | BIG_PAGE(0) | L1_POLICY(1) */

/* GFX11 Phoenix (1 SE, gfx1103) attribute ring constraints (ac_gpu_info.c:1737-1748) */
#define NVMTL_G1_ATTR_RING_ALIGN                    0x00010000u /* 64 KiB (VA >> 16) */
#define NVMTL_G1_ATTR_RING_MIN_BYTES                0x00010000u /* 64 KiB */
#define NVMTL_G1_ATTR_RING_DEFAULT_BYTES            0x000C0000u /* 768 KiB (Phoenix 1 SE) */
#define NVMTL_G1_ATTR_RING_MAX_BYTES                0x01000000u /* 16 MiB */

/* Additional CB_COLOR0_INFO / SX_PS_DOWNCONVERT / CB_BLEND_RED constants (amdgfxregs.h GFX11) */
#define NVMTL_G1_R_028414_CB_BLEND_RED              0x00028414u /* CB_BLEND_RED..ALPHA (4 contiguous regs) */
#define NVMTL_G1_V_028C70_COLOR_2_10_10_10          9u          /* amdgfxregs.h:15845 (BGR10A2Unorm) */
#define NVMTL_G1_V_028C70_COLOR_8_8_8_8             10u         /* amdgfxregs.h:15846 */
#define NVMTL_G1_V_028C70_COLOR_16_16_16_16         12u         /* amdgfxregs.h:15848 (RGBA16Float) */
#define NVMTL_G1_V_028C70_NUMBER_UNORM              0u
#define NVMTL_G1_V_028C70_NUMBER_SRGB               6u          /* amdgfxregs.h:15884 */
#define NVMTL_G1_V_028C70_NUMBER_FLOAT              7u          /* amdgfxregs.h:15885 */

#define NVMTL_G1_V_028754_SX_RT_EXPORT_NO_CONV      0u
#define NVMTL_G1_V_028754_SX_RT_EXPORT_2_10_10_10   4u          /* amdgfxregs.h:12579 */
#define NVMTL_G1_V_028754_SX_RT_EXPORT_8_8_8_8      5u          /* amdgfxregs.h:12580 */
#define NVMTL_G1_V_028758_10BIT_FORMAT_0_5          2u          /* amdgfxregs.h:12615 */
#define NVMTL_G1_V_028758_8BIT_FORMAT_0_5           6u          /* amdgfxregs.h:12617 */

/* GFX11 constant alpha blend factors (amdgfxregs.h:12756-12771, GFX11 encoding) */
#define NVMTL_G1_V_028780_BLEND_CONST_ALPHA_GFX11   17u         /* V_028780_BLEND_CONSTANT_ALPHA_GFX11 */
#define NVMTL_G1_V_028780_BLEND_INV_CONST_ALPHA_G11 18u         /* 1 - constant alpha on GFX11 */

/* Additional primitive & event types */
#define NVMTL_G1_V_008958_DI_PT_TRISTRIP            6u          /* amdgfxregs.h:4118 */
#define NVMTL_G1_V_028A90_VGT_FLUSH                 36u         /* amdgfxregs.h:14282 */
#define NVMTL_G1_V_028A90_BOTTOM_OF_PIPE_TS         40u         /* amdgfxregs.h:14286 */

/* ACQUIRE_MEM GCR_CNTL extra bitfields (amdgfxregs.h:1194-1250) */
#define NVMTL_G1_S_587_GLI_INV(x)                   (((uint32_t)(x) & 0x3u) << 0)
#define NVMTL_G1_V_587_GLI_ALL                      1u
#define NVMTL_G1_S_587_GLK_WB(x)                    (((uint32_t)(x) & 0x1u) << 6)

/* RELEASE_MEM word 2 (DATA_CTL) fields (amd_cp_packets_gfx11.h:1397-1432) */
#define NVMTL_G1_S_492_DST_SEL(x)                   (((uint32_t)(x) & 0x3u) << 16)
#define NVMTL_G1_V_492_DST_MEM                      0u          /* MEMORY_CONTROLLER */
#define NVMTL_G1_V_492_DST_TC_L2                    1u          /* TC_L2 */
#define NVMTL_G1_S_492_INT_SEL(x)                   (((uint32_t)(x) & 0x7u) << 24)
#define NVMTL_G1_V_492_INT_NONE                     0u
#define NVMTL_G1_S_492_DATA_SEL(x)                  (((uint32_t)(x) & 0x7u) << 29)
#define NVMTL_G1_V_492_DATA_NONE                    0u
#define NVMTL_G1_V_492_DATA_64BIT                   2u          /* SEND_64_BIT_DATA */

/* Scissor TL/BR helpers (amdgfxregs.h:10750-10926) */
#define NVMTL_G1_SCISSOR_TL(x, y) \
    (((uint32_t)(x) & 0xFFFFu) | (((uint32_t)(y) & 0x7FFFu) << 16) | (1u << 31))
#define NVMTL_G1_SCISSOR_BR(x, y) \
    (((uint32_t)(x) & 0xFFFFu) | (((uint32_t)(y) & 0xFFFFu) << 16))

/* SQ_BUF_RSRC attribute-ring V# descriptor bitfields (ac_descriptors.c:907-927) */
#define NVMTL_G1_ATTR_V_STRIDE(x)                   (((uint32_t)(x) & 0x3FFFu) << 16)
#define NVMTL_G1_ATTR_V_SWIZZLE_EN(x)               (((uint32_t)(x) & 0x3u)    << 30)
#define NVMTL_G1_ATTR_V_DST_SEL_XYZW                ((4u << 0) | (5u << 3) | (6u << 6) | (7u << 9))
#define NVMTL_G1_ATTR_V_FORMAT(x)                   (((uint32_t)(x) & 0x7Fu)   << 12)
#define NVMTL_G1_ATTR_V_INDEX_STRIDE(x)             (((uint32_t)(x) & 0x3u)    << 21)
#define NVMTL_G1_ATTR_V_OOB_SELECT(x)               (((uint32_t)(x) & 0x3u)    << 28)

/* Limits */
#define NVMTL_G1_EXEC_MAX_USER_SGPRS                16u
#define NVMTL_G1_EXEC_FENCE_ALIGN                   8u
#define NVMTL_G1_EXEC_MAX_SHADOW_HIST_TOP           8u

/* ---- Status Codes ------------------------------------------------------------------------------------------------ */

typedef enum {
    NVMTL_G1_EXEC_OK = 0,
    NVMTL_G1_EXEC_ERR_ARG,             /* Null pointer, invalid count, or malformed config */
    NVMTL_G1_EXEC_ERR_FALLBACK,        /* Pre-flight nvmtl_g1_classify_pass() failed closed; inspect fallback_mask */
    NVMTL_G1_EXEC_ERR_BARRIER_PLAN,    /* nvmtl_g1_plan_barriers() overflowed or failed */
    NVMTL_G1_EXEC_ERR_ATTR_RING,       /* Missing, misaligned, low-window, or out-of-range SPI attribute ring */
    NVMTL_G1_EXEC_ERR_SHADER_META,     /* Missing ISA VA, non-Wave32, or invalid Stage 3 VS/PS metadata */
    NVMTL_G1_EXEC_ERR_TEX_DESC,        /* Failed to encode P2 GFX11 T# or S# descriptor */
    NVMTL_G1_EXEC_ERR_FENCE,           /* Invalid/misaligned fence GPU VA */
    NVMTL_G1_EXEC_ERR_SCRATCH,         /* Invalid/missing/undersized graphics scratch BO for RSRC2.SCRATCH_EN=1 */
    NVMTL_G1_EXEC_ERR_OVERFLOW,        /* Caller IB buffer too small (atomic rollback: ndw unchanged) */
    NVMTL_G1_EXEC_ERR_VALIDATE,        /* Built-in IB validator rejected stream */
} nvmtl_g1_exec_status;

/* ---- Stage 3 Phase 9 Compatible GFX11 VS/PS Shader Metadata ------------------------------------------------------ */

typedef enum {
    NVMTL_G1_VS_USER_DATA_LEGACY = 0,
    NVMTL_G1_VS_USER_DATA_MATRIX_VERTEX_INPUT_TABLE = 1
} nvmtl_g1_vs_user_data_layout;

/* Mirrors the VS register metadata exported by tools/stage3_air_nir_poc/air_nir_abi.h (Phase 9)
 * so compiled AIR->NIR->ACO NGG-VS shaders plug directly into the G1a/G1b executor with zero translation. */
typedef struct {
    uint64_t isa_va;                 /* 256B-aligned VMID B GPU VA of Wave32 NGG-VS ISA */
    uint32_t wave_size;              /* Must be 32 (GFX11 Wave32 interlock) */
    uint32_t rsrc1;                  /* SPI_SHADER_PGM_RSRC1_GS */
    uint32_t rsrc2;                  /* SPI_SHADER_PGM_RSRC2_GS */
    uint32_t rsrc3;                  /* SPI_SHADER_PGM_RSRC3_GS */
    uint32_t rsrc4;                  /* SPI_SHADER_PGM_RSRC4_GS */
    uint32_t spi_vs_out_config;      /* SPI_VS_OUT_CONFIG (VS_EXPORT_COUNT / NO_PC_EXPORT) */
    uint32_t spi_shader_pos_format;  /* SPI_SHADER_POS_FORMAT (must be non-zero, e.g. 4 = 4COMP) */
    uint32_t pa_cl_vs_out_cntl;      /* PA_CL_VS_OUT_CNTL */
    uint32_t vs_param_exports;       /* Exported varying count (0..32) */
    uint32_t vs_has_attr_ring;       /* 1 if shader writes to GFX11 SPI attribute ring */
    uint32_t user_sgpr_count;        /* Expected user SGPR count (0..16) */
    uint32_t scratch_bytes_per_wave; /* Per-wave scratch requirement in bytes (256B multiple when RSRC2.SCRATCH_EN=1) */
    nvmtl_g1_vs_user_data_layout user_data_layout;
} nvmtl_g1_exec_vs_shader;

/* Mirrors the PS register metadata exported by tools/stage3_air_nir_poc/air_nir_abi.h (Phase 9). */
typedef struct {
    uint64_t isa_va;                 /* 256B-aligned VMID B GPU VA of Wave32 PS ISA */
    uint32_t wave_size;              /* Must be 32 (GFX11 Wave32 interlock) */
    uint32_t rsrc1;                  /* SPI_SHADER_PGM_RSRC1_PS */
    uint32_t rsrc2;                  /* SPI_SHADER_PGM_RSRC2_PS */
    uint32_t rsrc3;                  /* SPI_SHADER_PGM_RSRC3_PS */
    uint32_t rsrc4;                  /* SPI_SHADER_PGM_RSRC4_PS */
    uint32_t spi_ps_input_ena;       /* SPI_PS_INPUT_ENA (non-zero on GFX11) */
    uint32_t spi_ps_input_addr;      /* SPI_PS_INPUT_ADDR (non-zero on GFX11) */
    uint32_t spi_ps_in_control;      /* SPI_PS_IN_CONTROL (NUM_INTERP | PS_W32_EN) */
    uint32_t spi_shader_col_format;  /* SPI_SHADER_COL_FORMAT (e.g. FP16_ABGR = 4) */
    uint32_t cb_shader_mask;         /* CB_SHADER_MASK (0xF for MRT0) */
    uint32_t spi_baryc_cntl;         /* SPI_BARYC_CNTL */
    uint32_t db_shader_control;      /* DB_SHADER_CONTROL (Z_ORDER | KILL_ENABLE) */
    uint32_t n_ps_input_cntl;        /* 0..16 SPI_PS_INPUT_CNTL_i entries */
    uint32_t ps_input_cntl[NVMTL_G1_MAX_PS_INPUT_CNTL];
    uint32_t has_discard;            /* 1 if shader executes nir_demote / air.discard_fragment */
    uint32_t has_textures;           /* 1 if shader samples Set-0 T#/S# or inline T#/S# */
    uint32_t user_sgpr_count;        /* Expected user SGPR count (0..16) */
    uint32_t scratch_bytes_per_wave; /* Per-wave scratch requirement in bytes (256B multiple when RSRC2.SCRATCH_EN=1) */
} nvmtl_g1_exec_ps_shader;

/* Bound shader library for one G1 compositor pass (fixed G1a/G1b archetypes + optional Stage 3 custom pair). */
typedef struct {
    nvmtl_g1_exec_vs_shader quad_vs;          /* Quad/rect NGG-VS (used for clear + solid + textured + rounded-rect) */
    nvmtl_g1_exec_ps_shader solid_ps;         /* Solid-color fill PS (also used for LOAD_CLEAR fullscreen quad) */
    nvmtl_g1_exec_ps_shader textured_ps;      /* 2D linear textured quad PS */
    nvmtl_g1_exec_ps_shader rounded_rect_ps;  /* Rounded-rect SDF clip mask PS (Phase 9 compatible) */
    nvmtl_g1_exec_vs_shader custom_vs;        /* Optional Stage 3 AIR->NIR NGG-VS (for NVMTL_G1_SHADER_AIR_NIR_GFX) */
    nvmtl_g1_exec_ps_shader custom_ps;        /* Optional Stage 3 AIR->NIR PS (for NVMTL_G1_SHADER_AIR_NIR_GFX) */
} nvmtl_g1_exec_shader_set;

/* ---- Per-Draw Uniform Payload & Pass Execution Context ----------------------------------------------------------- */

/* Optional per-draw compositor payload (rect/UV/color/rounded-rect SDF params + Set-0 table VA).
 * Passed as a parallel array draws_aux[0..pass->draw_count-1], or NULL to derive defaults from
 * pass->draws[i] (fullscreen rect, unit UV [0,1], opaque white). */
typedef struct {
    float    dst_rect[4];            /* Pixel-space destination quad (x0, y0, x1, y1); all 0 -> full RT */
    float    uv_rect[4];             /* Normalized UV rect (u0, v0, u1, v1); all 0 -> (0,0,1,1) */
    float    color_rgba[4];          /* Solid color / tint / rounded-rect fill RGBA */
    float    corner_radius_px;       /* Rounded-rect SDF corner radius in pixels */
    float    border_width_px;        /* Rounded-rect border width in pixels (0 = filled) */
    uint64_t uniform_buf_va;         /* Legacy/shared VMID B uniform buffer BDA (fallback when vs_ubo_va/ps_ubo_va == 0) */
    uint64_t vs_ubo_va;              /* Split VS uniform buffer BDA for USER_DATA_GS[0..1] (0 -> fallback to uniform_buf_va) */
    uint64_t ps_ubo_va;              /* Split PS uniform buffer BDA for USER_DATA_PS[0..1] (0 -> fallback to uniform_buf_va) */
    uint64_t set0_table_va;          /* Optional VMID B Set-0 descriptor table VA (if 0, inline T#/S# or default) */
    int      emit_inline_tex_sgprs;  /* 1 = pack P2 8-dw T# + 4-dw S# directly into PS USER_DATA_0..11 (G0.5 style) */
    int ps_direct_table;            /* Strict sampled PS uses buffer pointer pairs followed by its table pointer. */
    uint32_t ps_direct_buffer_count;
    uint64_t ps_direct_buffer_va[8];
    uint64_t vs_direct_buffer_va[3]; /* Strict AIR VS buffer addresses for USER_DATA_GS[0..5] */
    uint64_t vs_vertex_input_table_va; /* 16-byte-aligned table GPU VA for the matrix/table layout */
} nvmtl_g1_exec_draw_aux;

/* Full execution inputs for one G1 compositor pass. */
typedef struct {
    const nvmtl_g1_gate_config      *gate;            /* Pre-flight gate config (must allow NATIVE execution) */
    const nvmtl_g1_render_pass_desc *pass;            /* Validated G1 pass descriptor from nvmtl_native_render_g1_plan.h */
    const nvmtl_g1_exec_draw_aux    *draw_aux;        /* Optional per-draw rect/UV/color/Set-0 aux array (pass->draw_count) */
    const nvmtl_g1_exec_shader_set  *shaders;         /* Bound GFX11 Wave32 VS/PS shader set */

    /* Mandatory GFX11 VMID B SPI Attribute Ring backing (64 KiB aligned, high window 0xFFFF8000_xxxx, 64 KiB..16 MiB). */
    uint64_t                         attr_ring_va;
    uint32_t                         attr_ring_bytes;

    /* GFX11 Graphics Scratch Ring backing (R_0286E8_SPI_TMPRING_SIZE + R_0286EC/F0_SPI_GFX_SCRATCH_BASE_LO/HI).
     * Mandatory (256B aligned, non-zero, sized for waves * max_scratch_bytes_per_wave) whenever any bound VS/PS
     * shader in the pass has RSRC2.SCRATCH_EN=1. When all shaders have SCRATCH_EN=0 and scratch_va==0, the
     * encoder explicitly programs SPI_TMPRING_SIZE=0 and SCRATCH_BASE_LO/HI=0 to clear stale RADV scratch state. */
    uint64_t                         scratch_va;
    uint32_t                         scratch_bytes;
    uint32_t                         scratch_waves;  /* 0 -> auto-derive from scratch_bytes / max_bytes_per_wave (capped to 384) */

    /* Optional post-pass 64-bit fence write inside RELEASE_MEM for PhxAccel zero-copy display handoff.
     * When fence_va != 0, RELEASE_MEM writes fence_seq (64-bit) to fence_va (8B aligned VMID B VA). */
    uint64_t                         fence_va;
    uint64_t                         fence_seq;

    /* Optional caller-provided Set-0 staging scratch (if non-NULL, populated with P2 T#/S# descriptors for
     * textured draws when emit_inline_tex_sgprs == 0). */
    void                            *set0_cpu_buf;
    size_t                           set0_cpu_cap;

    /* Optional split VS/PS UBO VAs used by the auto-emitted LOAD_CLEAR fullscreen quad when
     * color[0].load_action == NVMTL_G1_LOAD_CLEAR and solid_ps/quad_vs read UBOs (user_sgpr_count != 4). */
    uint64_t                         clear_vs_ubo_va;
    uint64_t                         clear_ps_ubo_va;
} nvmtl_g1_exec_pass_input;

/* Execution / encoding outcome report. */
typedef struct {
    nvmtl_g1_exec_status    status;
    nvmtl_g1_pass_verdict   verdict;          /* Exact output of pre-flight nvmtl_g1_classify_pass() */
    nvmtl_g1_barrier_plan   barriers;         /* Exact output of nvmtl_g1_plan_barriers() */
    nvmtl_g1_batch_plan     batch;            /* Exact output of nvmtl_g1_plan_batch() */
    uint32_t                ib_dwords_written;
    uint32_t                draws_emitted;    /* Includes clear quad draw when requires_clear_draw == 1 */
    uint32_t                raw_barriers_emitted;
    uint32_t                ps_flushes_emitted;
    uint32_t                set0_bytes_written;
    uint32_t                tmpring_size_val; /* Exact R_0286E8_SPI_TMPRING_SIZE value emitted */
    int                     emitted_attr_ring;
    int                     emitted_scratch_ring;
    int                     emitted_clear_quad;
    int                     emitted_fence_write;
} nvmtl_g1_exec_result;

/* ---- Built-In GFX11 G1a IB Validator Diagnostics ----------------------------------------------------------------- */

typedef struct {
    nvmtl_gfx11_validate_info base;             /* Base G0 CP packet walker diagnostics */
    uint32_t                  attr_ring_base_val;
    uint32_t                  attr_ring_size_val;
    uint32_t                  tmpring_size_val;
    uint64_t                  scratch_base_va;
    uint32_t                  pre_pass_acquire_count;
    uint32_t                  inter_draw_raw_count;
    uint32_t                  inter_draw_ps_flush_count;
    uint32_t                  vgt_flush_count;
    uint32_t                  scissor_writes;
    uint32_t                  blend_writes;
    uint32_t                  ps_input_cntl_writes;
    uint32_t                  fence_release_count;
    uint64_t                  last_vs_isa_va;
    uint64_t                  last_ps_isa_va;
    uint64_t                  last_fence_va;
    int                       saw_attr_ring_base;
    int                       saw_attr_ring_size;
    int                       saw_vrs_override_1x1;
    int                       saw_ge_vrs_rate_1x1;
    int                       saw_prim_filter_1x;
    int                       saw_sample_locs_1x;
    int                       saw_tmpring_size;
    int                       saw_scratch_base;
    int                       saw_any_scratch_en;
    int                       saw_pre_pass_acquire;
    int                       saw_vgt_flush;
    int                       saw_post_pass_flush;
    int                       saw_fence_write;
    int                       saw_vs_wave32;
    int                       saw_ps_wave32;
    uint32_t                  last_ps_input_ena;
    uint32_t                  last_ps_input_addr;
    uint32_t                  first_bad_dw;
    const char               *error_reason;
} nvmtl_g1_exec_validate_info;

/* ---- Shadow Dry-Run Profiler (Read-Only WindowServer / Frame Telemetry) ------------------------------------------ */

typedef struct {
    nvmtl_g1_fallback_bit bit;
    uint64_t              count;
} nvmtl_g1_shadow_reason_rank;

typedef struct {
    uint64_t           frames_total;
    uint64_t           frames_fully_eligible;      /* Frames where 100% of render passes qualified for native G1 */
    uint64_t           frames_partially_eligible;  /* Frames with >=1 eligible pass and >=1 fallback pass */
    uint64_t           frames_all_fallback;        /* Frames where 0 render passes qualified */

    uint64_t           cur_frame_passes;
    uint64_t           cur_frame_eligible_passes;
    uint64_t           cur_frame_draws;
    uint64_t           cur_frame_eligible_draws;
    uint64_t           cur_frame_est_ib_dwords;
    uint64_t           cur_frame_est_set0_bytes;
    int                in_frame;

    nvmtl_g1_telemetry totals;                     /* Cumulative pass/draw/tier/barrier/reason histogram */
    uint64_t           est_ib_dwords_total;        /* Cumulative estimated PM4 IB dwords across eligible passes */
    uint64_t           est_set0_bytes_total;       /* Cumulative estimated Set-0 bytes across eligible passes */
    uint64_t           max_frame_ib_dwords;        /* Peak single-frame estimated PM4 IB dword budget */
    uint64_t           max_pass_ib_dwords;         /* Peak single-pass estimated PM4 IB dword budget */
} nvmtl_g1_shadow_profile_t;

/* ---- Public API -------------------------------------------------------------------------------------------------- */

const char *nvmtl_g1_exec_status_name(nvmtl_g1_exec_status st);

/* Populate default Stage 3 Phase 9 compatible shader descriptors (using the verified Phase 9
 * register values from docs/STAGE3-AIR-NIR-GRAPHICS-VS-PS.md §3 for quad VS, solid PS,
 * textured PS, and rounded-rect SDF clip mask PS). Caller provides 256B-aligned VMID B ISA VAs. */
void nvmtl_g1_exec_init_phase9_quad_vs(nvmtl_g1_exec_vs_shader *out, uint64_t isa_va);
void nvmtl_g1_exec_init_phase9_solid_ps(nvmtl_g1_exec_ps_shader *out, uint64_t isa_va);
void nvmtl_g1_exec_init_phase9_textured_ps(nvmtl_g1_exec_ps_shader *out, uint64_t isa_va);
void nvmtl_g1_exec_init_phase9_rounded_rect_ps(nvmtl_g1_exec_ps_shader *out, uint64_t isa_va);

/* Build a 4-dword GFX11 SPI Attribute Ring V# descriptor matching ac_build_attr_ring_descriptor(GFX11). */
nvmtl_g1_exec_status nvmtl_g1_exec_build_attr_ring_vdesc(uint64_t attr_ring_va,
                                                         uint32_t attr_ring_bytes,
                                                         uint32_t num_params,
                                                         uint32_t out_vdesc[4]);

/* Compute GFX11 R_0286E8_SPI_TMPRING_SIZE word matching Mesa ac_get_scratch_tmpring_size(GFX11, 1 SE).
 * Returns NVMTL_G1_EXEC_OK with *tmpring_out = 0 when scratch_bytes_per_wave == 0; otherwise validates
 * 256B granularity, wave count [1..4095], and buffer capacity >= waves * scratch_bytes_per_wave. */
nvmtl_g1_exec_status nvmtl_g1_exec_compute_tmpring_size(uint32_t scratch_bytes_per_wave,
                                                        uint32_t scratch_bytes,
                                                        uint32_t requested_waves,
                                                        uint32_t *tmpring_out);

/* Map a G1 pixel format + surface descriptor into a P2 GFX11 2D linear T# (8 dwords) using
 * nvmtl_pm4_write_gfx11_tex2d_linear(), with A8Unorm swizzle fixup (0,0,0,X) and BGR10A2Unorm support.
 *
 * Wave 16 W16-NM2 fail-closed metadata contract: the input surface metadata is strictly validated BEFORE
 * any descriptor is written. Supported shapes are exactly:
 *   - NVMTL_G1_TEX_2D        with array_length 0/1 (SW_LINEAR 2D, 1 mip, 1 sample)
 *   - NVMTL_G1_TEX_2D_ARRAY  with array_length 1..8192 (SQ_RSRC_IMG_2D_ARRAY, DEPTH=layers-1,
 *                            canonical linear row pitch = align(width*bpp, 256))
 * Any mip_count > 1, sample_count > 1, unsupported tex_type (2D_MS/3D/CUBE/1D), array_length > 1 on a
 * non-array type, or array_length 0 / > 8192 on an array type fails closed (NVMTL_G1_EXEC_ERR_TEX_DESC)
 * without touching out_t. */
nvmtl_g1_exec_status nvmtl_g1_exec_encode_tex_desc(const nvmtl_g1_surface_desc *surf, uint32_t out_t[8]);

/* Wave 16 W16-NM2: extended sampled-texture T# descriptor with an explicit GFX11 image format. Admits the
 * extra sampled formats that the G1 pixel-format enum cannot name (RGBA32Float, R16Float, RG16Float, R32Float,
 * BGR10A2Unorm, BGRA8/RGBA8 sRGB) plus sampleable linear depth formats (D32Float / D16Unorm). Strict
 * 1-mip / 1-sample / 2D-or-2D-array fail-closed validation identical to nvmtl_g1_exec_encode_tex_desc().
 * Depth formats are admitted only as 2D (not arrays).
 *
 * Wave 18A-3: strictly linear-only. `tiling` must be NVMTL_G1_TILING_LINEAR_IOSURFACE (0, also the zero-init
 * default) or NVMTL_G1_TILING_LINEAR_BUFFER (1); NVMTL_G1_TILING_OPTIMAL_TILED (2) / PRIVATE_COPY (3) are
 * refused fail-closed. Tiled surfaces must go through the explicit SW_64KB_Z_X depth entry point below. */
typedef struct {
    uint64_t               vmid_b_va;
    uint64_t               alloc_bytes;
    uint32_t               width;
    uint32_t               height;
    uint32_t               row_pitch_bytes;
    uint32_t               mip_count;      /* 0 or 1 */
    uint32_t               array_length;   /* 0/1 for 2D; 1..8192 for 2D array */
    uint32_t               sample_count;   /* 0 or 1 */
    uint32_t               tex_type;       /* nvmtl_g1_tex_type value */
    nvmtl_gfx11_tex_format format;         /* explicit GFX11 sampled/depth image format */
    uint32_t               tiling;         /* nvmtl_g1_surface_tiling; linear only (0 = LINEAR_IOSURFACE default) */
    /* Wave 18C W18C-NM2 (Item 273): texture-view base offsets. The T# encoder can only describe the
     * root slice 0 / mip 0; any nonzero offset fails closed (NVMTL_G1_EXEC_ERR_TEX_DESC). */
    uint32_t               mip_level;      /* must be 0 */
    uint32_t               slice;          /* must be 0 */
} nvmtl_g1_exec_tex_desc_ex;

nvmtl_g1_exec_status nvmtl_g1_exec_encode_tex_desc_ex(const nvmtl_g1_exec_tex_desc_ex *t, uint32_t out_t[8]);

/* Wave 18A-3 (Item 270): GFX11 sampled tiled-depth T# (`SW_64KB_Z_X`, SW_MODE = 24).
 *
 * Producer-surface metadata mirroring the G2 DB depth plane that wrote the tiled surface
 * (nvmtl_g2_depth_target_t / DB_Z_INFO in nvmtl_native_render_g2.c):
 *   sw_mode        : must be NVMTL_G1_EXEC_DEPTH_SW_64KB_Z_X (24); SW_LINEAR (0) and any other mode refused.
 *   pipe_bank_xor  : must be 0 (GFX11 addrlib HwlComputePipeBankXor() always returns 0; tile_swizzle = 0).
 *   db_iterate_256 : must be 1 (G2 programs DB_Z_INFO.ITERATE_256 = 1 on GFX11; 0 is a producer mismatch).
 *
 * `nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex` admits ONLY:
 *   - format D32_FLOAT or D16_UNORM (no color, no combined depth/stencil),
 *   - tex_type NVMTL_G1_TEX_2D, 1 mip, 1 layer (non-array), 1 sample,
 *   - 64 KiB-aligned vmid_b_va (NVMTL_GFX11_TEX_TILED_VA_ALIGN),
 *   - alloc_bytes >= nvmtl_gfx11_tex_tiled64k_z_x_required_bytes(format, width, height).
 * Every other input fails closed (NVMTL_G1_EXEC_ERR_TEX_DESC) without touching out_t. */
#define NVMTL_G1_EXEC_DEPTH_SW_64KB_Z_X NVMTL_GFX11_SW_64KB_Z_X /* 24 */

typedef struct {
    uint32_t sw_mode;         /* must be NVMTL_G1_EXEC_DEPTH_SW_64KB_Z_X (24) */
    uint32_t pipe_bank_xor;   /* must be 0 */
    uint32_t db_iterate_256;  /* must be 1 */
} nvmtl_g1_exec_depth_surface_meta;

typedef struct {
    uint64_t                        vmid_b_va;      /* 64 KiB-aligned VMID B GPU VA */
    uint64_t                        alloc_bytes;    /* >= required SW_64KB_Z_X tiled surface bytes */
    uint32_t                        width;          /* 1..16384 */
    uint32_t                        height;         /* 1..16384 */
    uint32_t                        mip_count;      /* 0 or 1 */
    uint32_t                        array_length;   /* 0 or 1 */
    uint32_t                        sample_count;   /* 0 or 1 */
    uint32_t                        tex_type;       /* must be NVMTL_G1_TEX_2D */
    nvmtl_gfx11_tex_format          format;         /* D32_FLOAT or D16_UNORM only */
    nvmtl_g1_exec_depth_surface_meta depth_surface; /* producer DB surface metadata (24 / 0 / 1) */
    uint32_t                        mip_level;      /* must be 0 (Wave 18C W18C-NM2 view guard) */
    uint32_t                        slice;          /* must be 0 (Wave 18C W18C-NM2 view guard) */
} nvmtl_g1_exec_tiled_depth_tex_desc_ex;

nvmtl_g1_exec_status nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(
    const nvmtl_g1_exec_tiled_depth_tex_desc_ex *t,
    uint32_t out_t[8]);

/* Map a G1 sampler descriptor into a P2 GFX11 S# (4 dwords) using nvmtl_pm4_write_gfx11_sampler(). */
nvmtl_g1_exec_status nvmtl_g1_exec_encode_sampler_desc(const nvmtl_g1_sampler_desc *samp, uint32_t out_s[4]);

/* Wave 16 W16-NM2: sampler encoder with an explicit Metal/GFX11 compare function (MTLCompareFunction raw
 * value 0..7; 0 = Never/disabled). compare_enable == 1 requires depth_compare_func in 1..7; compare_enable
 * == 0 requires depth_compare_func == 0. Any mismatch fails closed. */
nvmtl_g1_exec_status nvmtl_g1_exec_encode_sampler_desc_ex(const nvmtl_g1_sampler_desc *samp,
                                                          uint32_t depth_compare_func,
                                                          uint32_t out_s[4]);

/* Standalone G1a/G1b compositor pass PM4 encoder.
 *   1. Runs nvmtl_g1_classify_pass() first — if ANY fallback bit is set (or effective_mode != NATIVE),
 *      returns NVMTL_G1_EXEC_ERR_FALLBACK immediately without touching `ib`.
 *   2. Runs nvmtl_g1_plan_barriers() and nvmtl_g1_plan_batch().
 *   3. Emits full GFX11 IP_GFX PM4 command stream with atomic rollback on overflow or error.
 *   4. Self-checks the emitted IB via nvmtl_g1_exec_validate_ib() before returning OK. */
nvmtl_g1_exec_status nvmtl_g1_exec_encode_pass(nvmtl_gfx11_ib *ib,
                                               const nvmtl_g1_exec_pass_input *input,
                                               nvmtl_g1_exec_result *result_out);

/* Strict fail-closed GFX11 G1a/G1b IB validator.
 * Checks:
 *   - All base GFX11 IP_GFX CP packet framing, alignment, non-compute, non-legacy-VS invariants,
 *   - Pre-draw GFX11 cold-state VRS 1x1 reset (`PA_SC_VRS_OVERRIDE_CNTL == 0`, `GE_VRS_RATE == 0`),
 *   - Pre-draw `SPI_TMPRING_SIZE` (0x286E8) + `SPI_GFX_SCRATCH_BASE_LO/HI` (0x286EC/F0) consistency
 *     with `RSRC2_{GS,PS}.SCRATCH_EN`,
 *   - Pre-pass ACQUIRE_MEM texture/L1/L2 invalidation before first draw,
 *   - Mandatory non-zero SPI_ATTRIBUTE_RING_BASE (0x31118) with high-window VA[47:16] (`0x8000xxxx`)
 *     & SPI_ATTRIBUTE_RING_SIZE (0x3111C) before first draw,
 *   - Valid non-zero 256B-aligned VS (ES_LO/HI) and PS (PS_LO/HI) shader VAs & Wave32 flags,
 *   - Optional expected fence write in RELEASE_MEM (when require_fence != 0),
 *   - Post-pass VGT_FLUSH + CB/GL2 RELEASE_MEM + ACQUIRE_MEM flush after the final draw. */
nvmtl_g1_exec_status nvmtl_g1_exec_validate_ib(const uint32_t *ib,
                                               size_t ndw,
                                               int require_attr_ring,
                                               int require_fence,
                                               nvmtl_g1_exec_validate_info *info_out);

/* ---- Shadow Dry-Run Profiler API --------------------------------------------------------------------------------- */

void nvmtl_g1_shadow_profile_init(nvmtl_g1_shadow_profile_t *prof);
void nvmtl_g1_shadow_profile_begin_frame(nvmtl_g1_shadow_profile_t *prof);

/* Observe one render pass in read-only shadow mode (never emits PM4, never mutates GPU state).
 * Runs nvmtl_g1_classify_pass(), nvmtl_g1_plan_barriers(), and nvmtl_g1_plan_batch() on eligible passes,
 * accumulating per-frame and cumulative metrics and fallback histograms.
 * If `verdict_out` is non-NULL, copies the pass verdict. */
void nvmtl_g1_shadow_profile_record_pass(nvmtl_g1_shadow_profile_t *prof,
                                         const nvmtl_g1_gate_config *gate,
                                         const nvmtl_g1_render_pass_desc *pass,
                                         nvmtl_g1_pass_verdict *verdict_out);

void nvmtl_g1_shadow_profile_end_frame(nvmtl_g1_shadow_profile_t *prof);

/* Extract top-K fallback reasons sorted descending by count (ties broken by bit index).
 * Returns number of non-zero reasons written (<= max_out). */
uint32_t nvmtl_g1_shadow_profile_top_reasons(const nvmtl_g1_shadow_profile_t *prof,
                                             nvmtl_g1_shadow_reason_rank *out,
                                             uint32_t max_out);

/* Format a concise human-readable multi-line summary report into `buf` (always NUL-terminated).
 * Returns bytes written excluding NUL. */
size_t nvmtl_g1_shadow_profile_format_summary(const nvmtl_g1_shadow_profile_t *prof,
                                              char *buf,
                                              size_t buf_len);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_RENDER_G1_EXEC_H */
