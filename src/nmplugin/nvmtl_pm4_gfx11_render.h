/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_pm4_gfx11_render.h - Standalone RDNA 3 (gfx1103 / Phoenix) IP_GFX offscreen
 * render PM4 encoder, reference Wave32 NGG-VS + PS blobs, and CP packet-walk validator.
 *
 * Scope: Native Render G0 Prototype (Item 116).
 *   - Pure C11, ZERO Objective-C, ZERO Vulkan, ZERO Mesa runtime dependencies,
 *     ZERO WindowServer dependencies, ZERO IOKit calls.
 *   - Encodes a complete, self-contained GFX11 IP_GFX command stream for a 1-CB
 *     SW_LINEAR 2D offscreen render pass (fullscreen triangle via NGG-VS + solid-color
 *     PS) into a caller-owned uint32_t buffer, and validates any GFX11 render IB
 *     fail-closed with a strict CP packet walker.
 *
 * Single source of truth for EVERY register address, bitfield shift/mask, enum, and
 * PM4 packet opcode: Mesa RADV / ac_cmdbuf / amdgfxregs.h / sid.h / amd_cp_packets_gfx11.h.
 *
 * Critical GFX11 architectural invariants verified against Mesa:
 *   1. NO legacy HW VS stage on GFX11: all vertex shading executes on the NGG (GS)
 *      stage using SPI_SHADER_PGM_LO_ES (R_00B320), SPI_SHADER_PGM_HI_ES (R_00B324),
 *      SPI_SHADER_PGM_RSRC1_GS..RSRC4_GS (R_00B228/R_00B22C/R_00B21C/R_00B204),
 *      VGT_SHADER_STAGES_EN (R_028B54) with ES_EN=REAL, PRIMGEN_EN=1, GS_W32_EN=1,
 *      PRIMGEN_PASSTHRU_EN=1, PRIMGEN_PASSTHRU_NO_MSG=1, plus GE_CNTL (R_03096C),
 *      GE_PC_ALLOC (R_030980), GE_MAX_OUTPUT_PER_SUBGROUP (R_0287FC), and
 *      GE_NGG_SUBGRP_CNTL (R_028B4C).
 *   2. GFX11 Phoenix APU (1 SE, 2 SA, 6 CU/SA = 12 CU, 4 RB, no dedicated VRAM):
 *      uses classic PKT3_SET_CONTEXT_REG (0x69), PKT3_SET_SH_REG (0x76),
 *      PKT3_SET_UCONFIG_REG (0x79), PKT3_SET_UCONFIG_REG_INDEX (0x7A) — Mesa's
 *      ac_gpu_info.c:1200 restricts PACKED pairs packets to GFX11 dGPUs only.
 *   3. GFX11 does NOT rely on PKT3_CLEAR_STATE (ac_gpu_info.c:1126 has_clear_state=false
 *      for >= GFX11; ac_cmdbuf.c:495 explicitly initializes the cleared context registers).
 *      PKT3_CONTEXT_CONTROL (0x28) initializes load/shadow enables cleanly.
 *   4. CB_COLOR0_INFO FORMAT on GFX11 is shifted by 0 (S_028C70_FORMAT_GFX11), NOT 2
 *      (GFX6-10.3), and CB_COLOR0_ATTRIB NUM_FRAGMENTS/FORCE_DST_ALPHA_1 live at bits
 *      [1:0] / [2] (S_028C74_*_GFX11). SW_LINEAR custom pitch is programmed in pixels
 *      via CB_COLOR0_ATTRIB2.MIP0_WIDTH with 256-byte row-pitch alignment.
 *   5. Post-draw CB + GL2 synchronization uses GFX11 PWS RELEASE_MEM
 *      (FLUSH_AND_INV_CB_DATA_TS + GLM/GL2 WB+INV + SEQ=FORWARD + PWS_ENABLE) paired
 *      with ACQUIRE_MEM (PWS_STAGE_SEL=CP_ME, PWS_COUNTER_SEL=TS_SELECT, PWS_ENA2=1,
 *      PWS_ENA=1) plus FLUSH_AND_INV_CB_META (ac_barrier.c:152-210).
 */
#ifndef NVMTL_PM4_GFX11_RENDER_H
#define NVMTL_PM4_GFX11_RENDER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- PM4 register-space bases and bounds (sid.h:18-23) ----------------------------------------------------------- */
#define NVMTL_GFX11_SH_REG_BASE          0x0000B000u /* SI_SH_REG_OFFSET */
#define NVMTL_GFX11_SH_REG_END           0x0000C000u /* SI_SH_REG_END */
#define NVMTL_GFX11_CONTEXT_REG_BASE     0x00028000u /* SI_CONTEXT_REG_OFFSET */
#define NVMTL_GFX11_CONTEXT_REG_END      0x00030000u /* SI_CONTEXT_REG_END */
#define NVMTL_GFX11_UCONFIG_REG_BASE     0x00030000u /* CIK_UCONFIG_REG_OFFSET */
#define NVMTL_GFX11_UCONFIG_REG_END      0x00040000u /* CIK_UCONFIG_REG_END */

#define NVMTL_GFX11_SH_IDX(reg)          (((uint32_t)(reg) - NVMTL_GFX11_SH_REG_BASE) >> 2)
#define NVMTL_GFX11_CTX_IDX(reg)         (((uint32_t)(reg) - NVMTL_GFX11_CONTEXT_REG_BASE) >> 2)
#define NVMTL_GFX11_UCFG_IDX(reg)        (((uint32_t)(reg) - NVMTL_GFX11_UCONFIG_REG_BASE) >> 2)

/* ---- PM4 Type-3 packet opcodes (sid.h:39-227, amd_cp_packets_gfx11.h) -------------------------------------------- */
#define NVMTL_GFX11_PKT3_TYPE3                    0x3u

#define NVMTL_GFX11_PKT3_NOP                      0x10u /* sid.h:39 */
#define NVMTL_GFX11_PKT3_CLEAR_STATE              0x12u /* sid.h:41 (not emitted on GFX11; validated if seen) */
#define NVMTL_GFX11_PKT3_DISPATCH_DIRECT          0x15u /* MEC/compute opcode — rejected in pure render IB */
#define NVMTL_GFX11_PKT3_DISPATCH_INDIRECT        0x16u /* MEC/compute opcode — rejected in pure render IB */
#define NVMTL_GFX11_PKT3_CONTEXT_CONTROL          0x28u /* sid.h:64, amd_cp_packets_gfx11.h:302 */
#define NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO          0x2Du /* sid.h:67 */
#define NVMTL_GFX11_PKT3_NUM_INSTANCES            0x2Fu /* sid.h:69 */
#define NVMTL_GFX11_PKT3_EVENT_WRITE              0x46u /* sid.h:128 */
#define NVMTL_GFX11_PKT3_RELEASE_MEM              0x49u /* amd_cp_packets_gfx11.h:1362 */
#define NVMTL_GFX11_PKT3_ACQUIRE_MEM              0x58u /* sid.h:204, amd_cp_packets_gfx11.h:30 */
#define NVMTL_GFX11_PKT3_SET_CONTEXT_REG          0x69u /* sid.h:212 */
#define NVMTL_GFX11_PKT3_SET_SH_REG               0x76u /* sid.h:213 */
#define NVMTL_GFX11_PKT3_SET_UCONFIG_REG          0x79u /* sid.h:215 */
#define NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX    0x7Au /* sid.h:216 */
#define NVMTL_GFX11_PKT3_SET_SH_REG_INDEX         0x9Bu /* sid.h:226 (MEC/compute — rejected in pure render IB) */

/* PKT3(op, payload_dwords): count field encodes (payload_dwords - 1).
 * For payload_dwords == 0 (e.g. NOP 0-payload), caller must use payload_dwords >= 1. */
#define NVMTL_GFX11_PKT3_HDR(op, payload_dwords) \
    ((NVMTL_GFX11_PKT3_TYPE3 << 30) | \
     (((uint32_t)(op) & 0xFFu) << 8) | \
     ((((uint32_t)(payload_dwords) - 1u) & 0x3FFFu) << 16))

/* PKT3 header bit 1: SHADER_TYPE (0 = graphics, 1 = compute/MEC). */
#define NVMTL_GFX11_PKT3_SHADER_TYPE_COMPUTE      0x00000002u

/* ---- PKT3_CONTEXT_CONTROL words (amd_cp_packets_gfx11.h:302-339, radv_queue.c:701-703) --------------------------- */
#define NVMTL_GFX11_S_281_UPDATE_LOAD_ENABLES(x)     (((uint32_t)(x) & 0x1u) << 31)
#define NVMTL_GFX11_S_282_UPDATE_SHADOW_ENABLES(x)   (((uint32_t)(x) & 0x1u) << 31)

/* ---- PKT3_EVENT_WRITE fields (sid.h:128-146, amdgfxregs.h:14245-14304, ac_cmdbuf.h:372-383) ---------------------- */
#define NVMTL_GFX11_EVENT_TYPE(x)                 (((uint32_t)(x) & 0x3Fu) << 0)
#define NVMTL_GFX11_EVENT_INDEX(x)                (((uint32_t)(x) & 0x1Fu) << 8)

#define NVMTL_GFX11_V_028A90_PS_PARTIAL_FLUSH           16u /* amdgfxregs.h:14256, EVENT_INDEX=4 */
#define NVMTL_GFX11_V_028A90_CACHE_FLUSH_AND_INV_TS     20u /* amdgfxregs.h:14262 */
#define NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_DATA_TS   45u /* amdgfxregs.h:14292 */
#define NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_META      46u /* amdgfxregs.h:14293, EVENT_INDEX=0 */
#define NVMTL_GFX11_V_028A90_PIXEL_PIPE_STAT_CONTROL    56u /* amdgfxregs.h:14304, EVENT_INDEX=1 */

#define NVMTL_GFX11_PIXEL_PIPE_STAT_COUNTER_ID(x) (((uint32_t)(x) & 0x3Fu) << 3)  /* sid.h:138 */
#define NVMTL_GFX11_PIXEL_PIPE_STAT_STRIDE(x)     (((uint32_t)(x) & 0x3u)  << 9)  /* sid.h:139 */
#define NVMTL_GFX11_PIXEL_PIPE_STAT_INST_LO(x)    ((uint32_t)((x) << 11))          /* sid.h:145 */
#define NVMTL_GFX11_PIXEL_PIPE_STAT_INST_HI(x)    ((uint32_t)((x) >> 21))          /* sid.h:146 */

/* ---- PKT3_RELEASE_MEM word 1 fields (amd_cp_packets_gfx11.h:1362-1395, amdgfxregs.h:1120-1160) ------------------- */
#define NVMTL_GFX11_S_491_EVENT_TYPE(x)           (((uint32_t)(x) & 0x3Fu) << 0)
#define NVMTL_GFX11_S_491_EVENT_INDEX(x)          (((uint32_t)(x) & 0xFu)  << 8)
#define NVMTL_GFX11_V_491_END_OF_PIPE             5u
#define NVMTL_GFX11_S_491_GLM_WB(x)               (((uint32_t)(x) & 0x1u)  << 12)
#define NVMTL_GFX11_S_491_GLM_INV(x)              (((uint32_t)(x) & 0x1u)  << 13)
#define NVMTL_GFX11_S_491_GLV_INV(x)              (((uint32_t)(x) & 0x1u)  << 14)
#define NVMTL_GFX11_S_491_GL1_INV(x)              (((uint32_t)(x) & 0x1u)  << 15)
#define NVMTL_GFX11_S_491_GL2_INV(x)              (((uint32_t)(x) & 0x1u)  << 20)
#define NVMTL_GFX11_S_491_GL2_WB(x)               (((uint32_t)(x) & 0x1u)  << 21)
#define NVMTL_GFX11_S_491_SEQ(x)                  (((uint32_t)(x) & 0x3u)  << 22)
#define NVMTL_GFX11_V_491_SEQ_FORWARD             1u
#define NVMTL_GFX11_S_491_GLK_WB(x)               (((uint32_t)(x) & 0x1u)  << 24)
#define NVMTL_GFX11_S_491_GLK_INV(x)              (((uint32_t)(x) & 0x1u)  << 30)
#define NVMTL_GFX11_S_491_PWS_ENABLE(x)           (((uint32_t)(x) & 0x1u)  << 31)

/* ---- PKT3_ACQUIRE_MEM PWS + GCR fields (amd_cp_packets_gfx11.h:30-97, amdgfxregs.h:1200-1255) -------------------- */
#define NVMTL_GFX11_S_581A_ENGINE_SEL(x)          (((uint32_t)(x) & 0x1u)  << 31)
#define NVMTL_GFX11_V_581A_PREFETCH_PARSER        0u
#define NVMTL_GFX11_V_581A_MICRO_ENGINE           1u

#define NVMTL_GFX11_S_581B_PWS_STAGE_SEL(x)       (((uint32_t)(x) & 0x7u)  << 11)
#define NVMTL_GFX11_V_581B_CP_PFP                 4u
#define NVMTL_GFX11_V_581B_CP_ME                  5u
#define NVMTL_GFX11_S_581B_PWS_COUNTER_SEL(x)     (((uint32_t)(x) & 0x3u)  << 14)
#define NVMTL_GFX11_V_581B_TS_SELECT              0u
#define NVMTL_GFX11_S_581B_PWS_ENA2(x)            (((uint32_t)(x) & 0x1u)  << 17)
#define NVMTL_GFX11_S_581B_PWS_COUNT(x)           (((uint32_t)(x) & 0x3Fu) << 18)
#define NVMTL_GFX11_S_586B_PWS_ENA(x)             (((uint32_t)(x) & 0x1u)  << 31)

#define NVMTL_GFX11_S_587_GLM_WB(x)               (((uint32_t)(x) & 0x1u)  << 4)
#define NVMTL_GFX11_S_587_GLM_INV(x)              (((uint32_t)(x) & 0x1u)  << 5)
#define NVMTL_GFX11_S_587_GLK_INV(x)              (((uint32_t)(x) & 0x1u)  << 7)
#define NVMTL_GFX11_S_587_GLV_INV(x)              (((uint32_t)(x) & 0x1u)  << 8)
#define NVMTL_GFX11_S_587_GL1_INV(x)              (((uint32_t)(x) & 0x1u)  << 9)
#define NVMTL_GFX11_S_587_GL2_INV(x)              (((uint32_t)(x) & 0x1u)  << 14)
#define NVMTL_GFX11_S_587_GL2_WB(x)               (((uint32_t)(x) & 0x1u)  << 15)
#define NVMTL_GFX11_S_587_SEQ(x)                  (((uint32_t)(x) & 0x3u)  << 16)
#define NVMTL_GFX11_V_587_SEQ_FORWARD             1u

/* ---- SH Registers (0x00B000..0x00BFFF, amdgfxregs.h GFX11) ------------------------------------------------------- */
/* PS stage SH registers */
#define NVMTL_R_00B004_SPI_SHADER_PGM_RSRC4_PS    0x0000B004u /* amdgfxregs.h:7227 (gfx10..gfx115) */
#define NVMTL_R_00B018_SPI_SHADER_PGM_CHKSUM_PS   0x0000B018u /* amdgfxregs.h:7253 (gfx10..gfx115) */
#define NVMTL_R_00B01C_SPI_SHADER_PGM_RSRC3_PS    0x0000B01Cu /* amdgfxregs.h:7258 (gfx7..gfx115) */
#define NVMTL_R_00B020_SPI_SHADER_PGM_LO_PS       0x0000B020u /* amdgfxregs.h:7287 */
#define NVMTL_R_00B024_SPI_SHADER_PGM_HI_PS       0x0000B024u /* amdgfxregs.h:7288 */
#define NVMTL_R_00B028_SPI_SHADER_PGM_RSRC1_PS    0x0000B028u /* amdgfxregs.h:7292 */
#define NVMTL_R_00B02C_SPI_SHADER_PGM_RSRC2_PS    0x0000B02Cu /* amdgfxregs.h:7348 */
#define NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0  0x0000B030u /* amdgfxregs.h:7394 */
#define NVMTL_R_00B0C0_SPI_SHADER_REQ_CTRL_PS     0x0000B0C0u /* amdgfxregs.h:7426 */
#define NVMTL_R_00B0C8_SPI_SHADER_USER_ACCUM_PS_0 0x0000B0C8u /* ac_cmdbuf.c:447 */

/* NGG (GS/ES) stage SH registers — GFX11 has NO legacy VS (0xB120); NGG-VS uses ES PGM + GS RSRC! */
#define NVMTL_R_00B200_SPI_SHADER_PGM_CHKSUM_GS   0x0000B200u /* amdgfxregs.h:7824 */
#define NVMTL_R_00B204_SPI_SHADER_PGM_RSRC4_GS    0x0000B204u /* amdgfxregs.h:7826 (gfx9..gfx115) */
#define NVMTL_R_00B21C_SPI_SHADER_PGM_RSRC3_GS    0x0000B21Cu /* amdgfxregs.h:7884 */
#define NVMTL_R_00B228_SPI_SHADER_PGM_RSRC1_GS    0x0000B228u /* amdgfxregs.h:7931 */
#define NVMTL_R_00B22C_SPI_SHADER_PGM_RSRC2_GS    0x0000B22Cu /* amdgfxregs.h:7990 */
#define NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0  0x0000B230u /* amdgfxregs.h:8033 */
#define NVMTL_R_00B2C8_SPI_SHADER_USER_ACCUM_ESGS_0 0x0000B2C8u /* ac_cmdbuf.c:476 */
#define NVMTL_R_00B320_SPI_SHADER_PGM_LO_ES       0x0000B320u /* amdgfxregs.h:8207 (gfx10..gfx115 NGG PGM_LO) */
#define NVMTL_R_00B324_SPI_SHADER_PGM_HI_ES       0x0000B324u /* amdgfxregs.h:8208 (gfx10..gfx115 NGG PGM_HI) */

/* Legacy VS SH register address — explicitly FORBIDDEN on GFX11! Checked by validator. */
#define NVMTL_R_00B120_SPI_SHADER_PGM_LO_VS_FORBIDDEN 0x0000B120u

/* HS/LS SH registers initialized in GFX11 preamble (ac_cmdbuf.c:483-491) */
#define NVMTL_R_00B41C_SPI_SHADER_PGM_RSRC3_HS    0x0000B41Cu
#define NVMTL_R_00B4C8_SPI_SHADER_USER_ACCUM_LSHS_0 0x0000B4C8u
#define NVMTL_R_00B524_SPI_SHADER_PGM_HI_LS       0x0000B524u

/* ---- Context Registers (0x028000..0x02FFFF, amdgfxregs.h GFX11) -------------------------------------------------- */
/* Depth/Stencil (disabled in G0) */
#define NVMTL_R_028000_DB_RENDER_CONTROL          0x00028000u /* amdgfxregs.h:9408 */
#define NVMTL_R_028004_DB_COUNT_CONTROL           0x00028004u /* amdgfxregs.h:9473 */
#define NVMTL_R_02800C_DB_RENDER_OVERRIDE         0x0002800Cu /* amdgfxregs.h:9540 */
#define NVMTL_R_028010_DB_RENDER_OVERRIDE2        0x00028010u /* amdgfxregs.h:9621 */
#define NVMTL_R_028040_DB_Z_INFO                  0x00028040u /* amdgfxregs.h:10053 */
#define NVMTL_R_028044_DB_STENCIL_INFO            0x00028044u /* amdgfxregs.h:10121 */
#define NVMTL_R_02807C_DB_RMI_L2_CACHE_CONTROL    0x0002807Cu /* ac_cmdbuf.c:521 */
#define NVMTL_R_02842C_DB_STENCIL_CONTROL         0x0002842Cu /* amdgfxregs.h:11487 */
#define NVMTL_R_028800_DB_DEPTH_CONTROL           0x00028800u /* amdgfxregs.h:12877 */
#define NVMTL_R_028804_DB_EQAA                    0x00028804u /* amdgfxregs.h:12916 */
#define NVMTL_R_02880C_DB_SHADER_CONTROL          0x0002880Cu /* amdgfxregs.h:13007 */
#define NVMTL_R_028B70_DB_ALPHA_TO_MASK           0x00028B70u /* amdgfxregs.h:14834 */

/* PA_SC / PA_SU / PA_CL viewport, scissor, rasterizer, clipper */
#define NVMTL_R_028030_PA_SC_SCREEN_SCISSOR_TL    0x00028030u /* amdgfxregs.h:9821 */
#define NVMTL_R_028034_PA_SC_SCREEN_SCISSOR_BR    0x00028034u /* amdgfxregs.h:9832 */
#define NVMTL_R_028200_PA_SC_WINDOW_OFFSET        0x00028200u /* amdgfxregs.h:10743 */
#define NVMTL_R_028204_PA_SC_WINDOW_SCISSOR_TL    0x00028204u /* amdgfxregs.h:10750 */
#define NVMTL_R_028208_PA_SC_WINDOW_SCISSOR_BR    0x00028208u /* amdgfxregs.h:10763 */
#define NVMTL_R_02820C_PA_SC_CLIPRECT_RULE        0x0002820Cu /* amdgfxregs.h:10770 */
#define NVMTL_R_028230_PA_SC_EDGERULE             0x00028230u /* amdgfxregs.h:10810 */
#define NVMTL_R_028234_PA_SU_HARDWARE_SCREEN_OFFSET 0x00028234u /* amdgfxregs.h:10832 */
#define NVMTL_R_028240_PA_SC_GENERIC_SCISSOR_TL   0x00028240u /* amdgfxregs.h:10889 */
#define NVMTL_R_028244_PA_SC_GENERIC_SCISSOR_BR   0x00028244u /* amdgfxregs.h:10902 */
#define NVMTL_R_028250_PA_SC_VPORT_SCISSOR_0_TL   0x00028250u /* amdgfxregs.h:10911 */
#define NVMTL_R_028254_PA_SC_VPORT_SCISSOR_0_BR   0x00028254u /* amdgfxregs.h:10924 */
#define NVMTL_R_0282D0_PA_SC_VPORT_ZMIN_0         0x000282D0u /* amdgfxregs.h:10962 */
#define NVMTL_R_0282D4_PA_SC_VPORT_ZMAX_0         0x000282D4u /* amdgfxregs.h:10964 */
#define NVMTL_R_02835C_PA_SC_TILE_STEERING_OVERRIDE 0x0002835Cu /* amdgfxregs.h:11168 */
#define NVMTL_R_0283D0_PA_SC_VRS_OVERRIDE_CNTL    0x000283D0u /* amdgfxregs.h:11265 (>= gfx11) */
#define NVMTL_R_0283E4_PA_SC_VRS_RATE_CACHE_CNTL  0x000283E4u /* ac_cmdbuf.c:500 */
#define NVMTL_R_02843C_PA_CL_VPORT_XSCALE         0x0002843Cu /* amdgfxregs.h:11552 */
#define NVMTL_R_028440_PA_CL_VPORT_XOFFSET        0x00028440u /* amdgfxregs.h:11553 */
#define NVMTL_R_028444_PA_CL_VPORT_YSCALE         0x00028444u /* amdgfxregs.h:11554 */
#define NVMTL_R_028448_PA_CL_VPORT_YOFFSET        0x00028448u /* amdgfxregs.h:11555 */
#define NVMTL_R_02844C_PA_CL_VPORT_ZSCALE         0x0002844Cu /* amdgfxregs.h:11556 */
#define NVMTL_R_028450_PA_CL_VPORT_ZOFFSET        0x00028450u /* amdgfxregs.h:11557 */
#define NVMTL_R_0287D4_PA_CL_POINT_X_RAD          0x000287D4u /* ac_cmdbuf.c:503 */
#define NVMTL_R_028810_PA_CL_CLIP_CNTL            0x00028810u /* amdgfxregs.h:13076 */
#define NVMTL_R_028814_PA_SU_SC_MODE_CNTL         0x00028814u /* amdgfxregs.h:13168 */
#define NVMTL_R_028818_PA_CL_VTE_CNTL             0x00028818u /* amdgfxregs.h:13310 */
#define NVMTL_R_02881C_PA_CL_VS_OUT_CNTL          0x0002881Cu /* amdgfxregs.h:13341 */
#define NVMTL_R_028820_PA_CL_NANINF_CNTL          0x00028820u /* ac_cmdbuf.c:507 */
#define NVMTL_R_028824_PA_SU_LINE_STIPPLE_CNTL    0x00028824u /* ac_cmdbuf.c:508 */
#define NVMTL_R_028828_PA_SU_LINE_STIPPLE_SCALE   0x00028828u /* radv_queue.c:814 */
#define NVMTL_R_02882C_PA_SU_PRIM_FILTER_CNTL     0x0002882Cu /* amdgfxregs.h:13555 */
#define NVMTL_R_028830_PA_SU_SMALL_PRIM_FILTER_CNTL 0x00028830u /* amdgfxregs.h:13589 */
#define NVMTL_R_028838_PA_CL_NGG_CNTL             0x00028838u /* amdgfxregs.h:13621 */
#define NVMTL_R_02883C_PA_SU_OVER_RASTERIZATION_CNTL 0x0002883Cu /* ac_cmdbuf.c:509 */
#define NVMTL_R_028840_PA_STEREO_CNTL             0x00028840u /* ac_cmdbuf.c:510 */
#define NVMTL_R_028848_PA_CL_VRS_CNTL             0x00028848u /* amdgfxregs.h:13676 */
#define NVMTL_R_028A00_PA_SU_POINT_SIZE           0x00028A00u /* amdgfxregs.h:13802 */
#define NVMTL_R_028A04_PA_SU_POINT_MINMAX         0x00028A04u /* amdgfxregs.h:13809 */
#define NVMTL_R_028A08_PA_SU_LINE_CNTL            0x00028A08u /* amdgfxregs.h:13816 */
#define NVMTL_R_028A0C_PA_SC_LINE_STIPPLE         0x00028A0Cu /* radv_cmd_buffer.c:13432 */
#define NVMTL_R_028A48_PA_SC_MODE_CNTL_0          0x00028A48u /* amdgfxregs.h:14023 */
#define NVMTL_R_028A4C_PA_SC_MODE_CNTL_1          0x00028A4Cu /* amdgfxregs.h:14048 */
#define NVMTL_R_028BD4_PA_SC_CENTROID_PRIORITY_0  0x00028BD4u /* amdgfxregs.h:15091 */
#define NVMTL_R_028BD8_PA_SC_CENTROID_PRIORITY_1  0x00028BD8u /* amdgfxregs.h:15116 */
#define NVMTL_R_028BDC_PA_SC_LINE_CNTL            0x00028BDCu /* amdgfxregs.h:15141 */
#define NVMTL_R_028BE0_PA_SC_AA_CONFIG            0x00028BE0u /* amdgfxregs.h:15157 */
#define NVMTL_R_028BE4_PA_SU_VTX_CNTL             0x00028BE4u /* amdgfxregs.h:15189 */
#define NVMTL_R_028BE8_PA_CL_GB_VERT_CLIP_ADJ     0x00028BE8u /* amdgfxregs.h:15211 */
#define NVMTL_R_028BEC_PA_CL_GB_VERT_DISC_ADJ     0x00028BECu /* amdgfxregs.h:15212 */
#define NVMTL_R_028BF0_PA_CL_GB_HORZ_CLIP_ADJ     0x00028BF0u /* amdgfxregs.h:15213 */
#define NVMTL_R_028BF4_PA_CL_GB_HORZ_DISC_ADJ     0x00028BF4u /* amdgfxregs.h:15239 */
#define NVMTL_R_028BF8_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0 0x00028BF8u /* amdgfxregs.h:15265 */
#define NVMTL_R_028C08_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y0_0 0x00028C08u /* amdgfxregs.h:15365 */
#define NVMTL_R_028C18_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y1_0 0x00028C18u /* amdgfxregs.h:15369 */
#define NVMTL_R_028C28_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y1_0 0x00028C28u /* amdgfxregs.h:15373 */
#define NVMTL_R_028C38_PA_SC_AA_MASK_X0Y0_X1Y0    0x00028C38u /* amdgfxregs.h:15377 */
#define NVMTL_R_028C3C_PA_SC_AA_MASK_X0Y1_X1Y1    0x00028C3Cu /* amdgfxregs.h:15384 */
#define NVMTL_R_028C40_PA_SC_SHADER_CONTROL       0x00028C40u /* amdgfxregs.h:15392 */
#define NVMTL_R_028C44_PA_SC_BINNER_CNTL_0        0x00028C44u /* amdgfxregs.h:15408 */
#define NVMTL_R_028C48_PA_SC_BINNER_CNTL_1        0x00028C48u /* amdgfxregs.h:15462 */
#define NVMTL_R_028C4C_PA_SC_CONSERVATIVE_RASTERIZATION_CNTL 0x00028C4Cu /* amdgfxregs.h:15512 */
#define NVMTL_R_028C50_PA_SC_NGG_MODE_CNTL        0x00028C50u /* amdgfxregs.h:15576 */
#define NVMTL_R_028C54_PA_SC_BINNER_CNTL_2        0x00028C54u /* amdgfxregs.h:15595 */

/* SPI context registers */
#define NVMTL_R_0286C4_SPI_VS_OUT_CONFIG          0x000286C4u /* amdgfxregs.h:12249 */
#define NVMTL_R_0286CC_SPI_PS_INPUT_ENA           0x000286CCu /* amdgfxregs.h:12264 */
#define NVMTL_R_0286D0_SPI_PS_INPUT_ADDR          0x000286D0u /* amdgfxregs.h:12313 */
#define NVMTL_R_0286D4_SPI_INTERP_CONTROL_0       0x000286D4u /* amdgfxregs.h:12363 */
#define NVMTL_R_0286D8_SPI_PS_IN_CONTROL          0x000286D8u /* amdgfxregs.h:12392 */
#define NVMTL_R_0286DC_SPI_BARYC_SSAA_CNTL        0x000286DCu /* ac_cmdbuf.c:502 */
#define NVMTL_R_0286E0_SPI_BARYC_CNTL             0x000286E0u /* amdgfxregs.h:12422 */
#define NVMTL_R_028708_SPI_SHADER_IDX_FORMAT      0x00028708u /* amdgfxregs.h:12467 */
#define NVMTL_R_02870C_SPI_SHADER_POS_FORMAT      0x0002870Cu /* amdgfxregs.h:12476 */
#define NVMTL_R_028710_SPI_SHADER_Z_FORMAT        0x00028710u /* amdgfxregs.h:12497 */
#define NVMTL_R_028714_SPI_SHADER_COL_FORMAT      0x00028714u /* amdgfxregs.h:12511 */

/* VGT / GE context registers */
#define NVMTL_R_0287FC_GE_MAX_OUTPUT_PER_SUBGROUP 0x000287FCu /* amdgfxregs.h:12873 */
#define NVMTL_R_028A18_VGT_HOS_MAX_TESS_LEVEL     0x00028A18u /* ac_cmdbuf.c:554 */
#define NVMTL_R_028A1C_VGT_HOS_MIN_TESS_LEVEL     0x00028A1Cu /* ac_cmdbuf.c:556 */
#define NVMTL_R_028A50_VGT_ENHANCE                0x00028A50u /* ac_cmdbuf.c:511 */
#define NVMTL_R_028A84_VGT_PRIMITIVEID_EN         0x00028A84u /* amdgfxregs.h:14222 */
#define NVMTL_R_028A8C_VGT_PRIMITIVEID_RESET      0x00028A8Cu /* ac_cmdbuf.c:512 */
#define NVMTL_R_028A98_VGT_DRAW_PAYLOAD_CNTL      0x00028A98u /* amdgfxregs.h:14333 */
#define NVMTL_R_028AAC_VGT_ESGS_RING_ITEMSIZE     0x00028AACu /* amdgfxregs.h:14478 */
#define NVMTL_R_028AB4_VGT_REUSE_OFF              0x00028AB4u /* amdgfxregs.h:14486 */
#define NVMTL_R_028B4C_GE_NGG_SUBGRP_CNTL         0x00028B4Cu /* amdgfxregs.h:14639 */
#define NVMTL_R_028B50_VGT_TESS_DISTRIBUTION      0x00028B50u /* amdgfxregs.h:14646 */
#define NVMTL_R_028B54_VGT_SHADER_STAGES_EN       0x00028B54u /* amdgfxregs.h:14665 */
#define NVMTL_R_028B90_VGT_GS_INSTANCE_CNT        0x00028B90u /* amdgfxregs.h:14866 */

/* CB / SX context registers */
#define NVMTL_R_028238_CB_TARGET_MASK             0x00028238u /* amdgfxregs.h:10839 */
#define NVMTL_R_02823C_CB_SHADER_MASK             0x0002823Cu /* amdgfxregs.h:10864 */
#define NVMTL_R_028410_CB_RMI_GL2_CACHE_CONTROL   0x00028410u /* amdgfxregs.h:11374 */
#define NVMTL_R_028424_CB_FDCC_CONTROL            0x00028424u /* amdgfxregs.h:11467 */
#define NVMTL_R_028428_CB_COVERAGE_OUT_CONTROL    0x00028428u /* amdgfxregs.h:11474 */
#define NVMTL_R_028750_SX_PS_DOWNCONVERT_CONTROL  0x00028750u /* amdgfxregs.h:12546 */
#define NVMTL_R_028754_SX_PS_DOWNCONVERT          0x00028754u /* amdgfxregs.h:12571 */
#define NVMTL_R_028758_SX_BLEND_OPT_EPSILON       0x00028758u /* amdgfxregs.h:12610 */
#define NVMTL_R_02875C_SX_BLEND_OPT_CONTROL       0x0002875Cu /* amdgfxregs.h:12646 */
#define NVMTL_R_028760_SX_MRT0_BLEND_OPT          0x00028760u /* amdgfxregs.h:12698 */
#define NVMTL_R_028780_CB_BLEND0_CONTROL          0x00028780u /* amdgfxregs.h:12740 */
#define NVMTL_R_028808_CB_COLOR_CONTROL           0x00028808u /* amdgfxregs.h:12953 */

/* CB_COLOR0 surface registers (GFX11 layout, radv_cmd_buffer.c:4955-4966) */
#define NVMTL_R_028C60_CB_COLOR0_BASE             0x00028C60u /* amdgfxregs.h:15740 */
#define NVMTL_R_028C6C_CB_COLOR0_VIEW             0x00028C6Cu /* amdgfxregs.h:15787 */
#define NVMTL_R_028C70_CB_COLOR0_INFO             0x00028C70u /* amdgfxregs.h:15825 */
#define NVMTL_R_028C74_CB_COLOR0_ATTRIB           0x00028C74u /* amdgfxregs.h:15949 */
#define NVMTL_R_028C78_CB_COLOR0_FDCC_CONTROL     0x00028C78u /* amdgfxregs.h:16065 */
#define NVMTL_R_028C94_CB_COLOR0_DCC_BASE         0x00028C94u /* amdgfxregs.h:16133 */
#define NVMTL_R_028E40_CB_COLOR0_BASE_EXT         0x00028E40u /* amdgfxregs.h:16323 */
#define NVMTL_R_028EA0_CB_COLOR0_DCC_BASE_EXT     0x00028EA0u /* amdgfxregs.h:16356 */
#define NVMTL_R_028EC0_CB_COLOR0_ATTRIB2          0x00028EC0u /* amdgfxregs.h:16367 */
#define NVMTL_R_028EE0_CB_COLOR0_ATTRIB3          0x00028EE0u /* amdgfxregs.h:16453 */

/* ---- UCONFIG Registers (0x030000..0x03FFFF, amdgfxregs.h GFX11) -------------------------------------------------- */
#define NVMTL_R_030908_VGT_PRIMITIVE_TYPE         0x00030908u /* amdgfxregs.h:17644 (emitted via SET_UCONFIG_REG_INDEX idx=1) */
#define NVMTL_R_030924_GE_MIN_VTX_INDX            0x00030924u /* amdgfxregs.h:17703 */
#define NVMTL_R_030928_GE_INDX_OFFSET             0x00030928u /* amdgfxregs.h:17705 */
#define NVMTL_R_03092C_GE_MULTI_PRIM_IB_RESET_EN  0x0003092Cu /* amdgfxregs.h:17707 */
#define NVMTL_R_030964_GE_MAX_VTX_INDX            0x00030964u /* amdgfxregs.h:17816 */
#define NVMTL_R_030968_VGT_INSTANCE_BASE_ID       0x00030968u /* amdgfxregs.h:17817 */
#define NVMTL_R_03096C_GE_CNTL                    0x0003096Cu /* amdgfxregs.h:17818 */
#define NVMTL_R_03097C_GE_STEREO_CNTL             0x0003097Cu /* amdgfxregs.h:17855 */
#define NVMTL_R_030980_GE_PC_ALLOC                0x00030980u /* amdgfxregs.h:17868 */
#define NVMTL_R_030988_GE_USER_VGPR_EN            0x00030988u /* amdgfxregs.h:17889 */
#define NVMTL_R_03098C_GE_VRS_RATE                0x0003098Cu /* amdgfxregs.h:17903 (>= gfx103) */
#define NVMTL_R_030998_VGT_GS_OUT_PRIM_TYPE       0x00030998u /* amdgfxregs.h:17921 (>= gfx11 uconfig!) */
#define NVMTL_R_030A00_PA_SU_LINE_STIPPLE_VALUE   0x00030A00u /* ac_cmdbuf.c:613 */
#define NVMTL_R_030A04_PA_SC_LINE_STIPPLE_STATE   0x00030A04u /* ac_cmdbuf.c:614 */

/* ---- Bitfield helper macros (verbatim shifts/masks from amdgfxregs.h GFX11) -------------------------------------- */
/* VGT_PRIMITIVE_TYPE & DRAW_INDEX_AUTO */
#define NVMTL_V_008958_DI_PT_TRILIST              4u  /* amdgfxregs.h:4116 */
#define NVMTL_V_008958_DI_PT_RECTLIST             17u /* amdgfxregs.h:4129 */
#define NVMTL_V_0287F0_DI_SRC_SEL_AUTO_INDEX      2u  /* amdgfxregs.h:12843 */

/* VGT_GS_OUT_PRIM_TYPE (R_030998, >= GFX11) */
#define NVMTL_S_030998_OUTPRIM_TYPE(x)            (((uint32_t)(x) & 0x3Fu) << 0)
#define NVMTL_V_030998_TRISTRIP                   2u  /* amdgfxregs.h:17924 */

/* GE_MULTI_PRIM_IB_RESET_EN (R_03092C) */
#define NVMTL_S_03092C_DISABLE_FOR_AUTO_INDEX(x)  (((uint32_t)(x) & 0x1u) << 2) /* amdgfxregs.h:17713 */

/* PA_SC_VRS_OVERRIDE_CNTL (R_0283D0, >= GFX11, amdgfxregs.h:11265-11295) & GE_VRS_RATE (R_03098C) */
#define NVMTL_S_0283D0_VRS_OVERRIDE_RATE_COMBINER_MODE(x) (((uint32_t)(x) & 0x7u) << 0)
#define NVMTL_V_0283D0_SC_VRS_COMB_MODE_PASSTHRU          0u
#define NVMTL_V_0283D0_SC_VRS_COMB_MODE_OVERRIDE          1u
#define NVMTL_V_0283D0_SC_VRS_COMB_MODE_MIN               2u
#define NVMTL_S_0283D0_VRS_RATE(x)                        (((uint32_t)(x) & 0xFu) << 4)
#define NVMTL_V_0283D0_VRS_SHADING_RATE_1X1               0u
#define NVMTL_S_0283D0_VRS_SURFACE_ENABLE(x)              (((uint32_t)(x) & 0x1u) << 12)
#define NVMTL_S_02882C_XMAX_RIGHT_EXCLUSION(x)            (((uint32_t)(x) & 0x1u) << 30)
#define NVMTL_S_02882C_YMAX_BOTTOM_EXCLUSION(x)           (((uint32_t)(x) & 0x1u) << 31)
#define NVMTL_S_03098C_RATE_X(x)                          (((uint32_t)(x) & 0x3u) << 0)
#define NVMTL_S_03098C_RATE_Y(x)                          (((uint32_t)(x) & 0x3u) << 4)

/* VGT_SHADER_STAGES_EN (R_028B54, amdgfxregs.h:14665) */
#define NVMTL_S_028B54_ES_EN(x)                   (((uint32_t)(x) & 0x3u) << 3)
#define NVMTL_V_028B54_ES_STAGE_REAL              2u
#define NVMTL_S_028B54_PRIMGEN_EN(x)              (((uint32_t)(x) & 0x1u) << 13)
#define NVMTL_S_028B54_MAX_PRIMGRP_IN_WAVE(x)     (((uint32_t)(x) & 0xFu) << 15)
#define NVMTL_S_028B54_GS_W32_EN(x)               (((uint32_t)(x) & 0x1u) << 22)
#define NVMTL_S_028B54_PRIMGEN_PASSTHRU_EN(x)     (((uint32_t)(x) & 0x1u) << 25)
#define NVMTL_S_028B54_PRIMGEN_PASSTHRU_NO_MSG(x) (((uint32_t)(x) & 0x1u) << 26)

/* GE_CNTL (R_03096C, amdgfxregs.h:17818) */
#define NVMTL_S_03096C_PRIMS_PER_SUBGRP(x)        (((uint32_t)(x) & 0x1FFu) << 0)
#define NVMTL_S_03096C_VERTS_PER_SUBGRP(x)        (((uint32_t)(x) & 0x1FFu) << 9)
#define NVMTL_S_03096C_PRIM_GRP_SIZE_GFX11(x)     (((uint32_t)(x) & 0x1FFu) << 21)

/* GE_PC_ALLOC (R_030980, amdgfxregs.h:17868) */
#define NVMTL_S_030980_OVERSUB_EN(x)              (((uint32_t)(x) & 0x1u) << 0)
#define NVMTL_S_030980_NUM_PC_LINES(x)            (((uint32_t)(x) & 0x3FFu) << 1)

/* GE_MAX_OUTPUT_PER_SUBGROUP (R_0287FC) & GE_NGG_SUBGRP_CNTL (R_028B4C) & VGT_GS_INSTANCE_CNT (R_028B90) */
#define NVMTL_S_0287FC_MAX_VERTS_PER_SUBGROUP(x)  (((uint32_t)(x) & 0x3FFu) << 0)
#define NVMTL_S_028B4C_PRIM_AMP_FACTOR(x)         (((uint32_t)(x) & 0x1FFu) << 0)
#define NVMTL_S_028B4C_THDS_PER_SUBGRP(x)         (((uint32_t)(x) & 0x1FFu) << 9)
#define NVMTL_S_028B90_CNT(x)                     (((uint32_t)(x) & 0x7Fu)  << 2)

/* SPI_SHADER_IDX_FORMAT / POS_FORMAT / Z_FORMAT / COL_FORMAT / VS_OUT_CONFIG */
#define NVMTL_S_028708_IDX0_EXPORT_FORMAT(x)      (((uint32_t)(x) & 0xFu) << 0)
#define NVMTL_V_028708_SPI_SHADER_1COMP           1u
#define NVMTL_S_02870C_POS0_EXPORT_FORMAT(x)      (((uint32_t)(x) & 0xFu) << 0)
/* Wave 18A (Item 270): GFX11 SPI_SHADER_POS_FORMAT packs POS0 at [3:0], POS1 at [7:4] (amdgfxregs.h:12485). */
#define NVMTL_G2_S_02870C_POS1_EXPORT_FORMAT(x)   (((uint32_t)(x) & 0xFu) << 4)
#define NVMTL_V_02870C_SPI_SHADER_4COMP           4u
#if defined(__cplusplus)
static_assert(NVMTL_S_02870C_POS0_EXPORT_FORMAT(0xFu) == 0x0000000Fu,
              "SPI_SHADER_POS_FORMAT POS0 must occupy bits [3:0]");
static_assert(NVMTL_G2_S_02870C_POS1_EXPORT_FORMAT(0xFu) == 0x000000F0u,
              "SPI_SHADER_POS_FORMAT POS1 must occupy bits [7:4]");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(NVMTL_S_02870C_POS0_EXPORT_FORMAT(0xFu) == 0x0000000Fu,
               "SPI_SHADER_POS_FORMAT POS0 must occupy bits [3:0]");
_Static_assert(NVMTL_G2_S_02870C_POS1_EXPORT_FORMAT(0xFu) == 0x000000F0u,
               "SPI_SHADER_POS_FORMAT POS1 must occupy bits [7:4]");
#endif
#define NVMTL_S_028714_COL0_EXPORT_FORMAT(x)      (((uint32_t)(x) & 0xFu) << 0)
#define NVMTL_V_028714_SPI_SHADER_FP16_ABGR       4u
#define NVMTL_V_028714_SPI_SHADER_32_ABGR         9u
#define NVMTL_S_0286C4_VS_EXPORT_COUNT(x)         (((uint32_t)(x) & 0x1Fu) << 1)
#define NVMTL_S_0286C4_NO_PC_EXPORT(x)            (((uint32_t)(x) & 0x1u)  << 7)

/* SPI_PS_INPUT_ENA / ADDR / IN_CONTROL */
#define NVMTL_S_0286CC_PERSP_CENTER_ENA(x)        (((uint32_t)(x) & 0x1u)  << 1)
#define NVMTL_S_0286CC_LINE_STIPPLE_TEX_ENA(x)    (((uint32_t)(x) & 0x1u)  << 7)
#define NVMTL_S_0286D8_NUM_INTERP(x)              (((uint32_t)(x) & 0x3Fu) << 0)
#define NVMTL_S_0286D8_PS_W32_EN(x)               (((uint32_t)(x) & 0x1u)  << 15)

/* CB_COLOR0_* bitfields (amdgfxregs.h:15787-16465, GFX11) */
#define NVMTL_S_028C6C_SLICE_START(x)             (((uint32_t)(x) & 0x1FFFu) << 0)
#define NVMTL_S_028C6C_SLICE_MAX_GFX10(x)         (((uint32_t)(x) & 0x1FFFu) << 13)
#define NVMTL_S_028C6C_MIP_LEVEL_GFX10(x)         (((uint32_t)(x) & 0xFu)    << 26)

#define NVMTL_S_028C70_FORMAT_GFX11(x)            (((uint32_t)(x) & 0x1Fu) << 0)
#define NVMTL_V_028C70_COLOR_8                   1u   /* R8 */
#define NVMTL_V_028C70_COLOR_8_8                 3u   /* RG8 */
#define NVMTL_V_028C70_COLOR_8_8_8_8             10u
#define NVMTL_V_028C70_COLOR_16_16_16_16         12u
#define NVMTL_V_028C70_COLOR_32_32_32_32         14u
#define NVMTL_S_028C70_NUMBER_TYPE(x)             (((uint32_t)(x) & 0x7u)  << 8)
#define NVMTL_V_028C70_NUMBER_UNORM              0u
#define NVMTL_V_028C70_NUMBER_SRGB               6u
#define NVMTL_V_028C70_NUMBER_FLOAT              7u
#define NVMTL_S_028C70_COMP_SWAP(x)               (((uint32_t)(x) & 0x3u)  << 11)
#define NVMTL_V_028C70_SWAP_STD                  0u /* RGBA8 */
#define NVMTL_V_028C70_SWAP_ALT                  1u /* BGRA8 */
#define NVMTL_S_028C70_BLEND_CLAMP(x)             (((uint32_t)(x) & 0x1u)  << 15)
#define NVMTL_S_028C70_SIMPLE_FLOAT(x)            (((uint32_t)(x) & 0x1u)  << 17)
#define NVMTL_S_028C70_ROUND_MODE(x)              (((uint32_t)(x) & 0x1u)  << 18)

#define NVMTL_S_028C74_NUM_FRAGMENTS_GFX11(x)     (((uint32_t)(x) & 0x3u)  << 0)
#define NVMTL_S_028C74_FORCE_DST_ALPHA_1_GFX11(x) (((uint32_t)(x) & 0x1u)  << 2)

#define NVMTL_S_028E40_BASE_256B(x)               (((uint32_t)(x) & 0xFFu)   << 0)
#define NVMTL_S_028EC0_MIP0_HEIGHT(x)             (((uint32_t)(x) & 0x3FFFu) << 0)
#define NVMTL_S_028EC0_MIP0_WIDTH(x)              (((uint32_t)(x) & 0x3FFFu) << 14)
#define NVMTL_S_028EC0_MAX_MIP(x)                 (((uint32_t)(x) & 0xFu)    << 28)

#define NVMTL_S_028EE0_MIP0_DEPTH(x)              (((uint32_t)(x) & 0x1FFFu) << 0)
#define NVMTL_S_028EE0_COLOR_SW_MODE(x)           (((uint32_t)(x) & 0x1Fu)   << 14)
#define NVMTL_S_028EE0_RESOURCE_TYPE(x)           (((uint32_t)(x) & 0x3u)    << 24)
#define NVMTL_ADDR_SW_LINEAR                      0u /* addrtypes.h:227 */
#define NVMTL_ADDR_RSRC_TEX_2D                    1u /* addrtypes.h:310 */

/* CB_COLOR_CONTROL (R_028808) & CB_BLEND0_CONTROL (R_028780) */
#define NVMTL_S_028808_MODE(x)                    (((uint32_t)(x) & 0x7u)  << 4)
#define NVMTL_V_028808_CB_NORMAL                  1u
#define NVMTL_S_028808_ROP3(x)                    (((uint32_t)(x) & 0xFFu) << 16)
#define NVMTL_V_028808_ROP3_COPY                  0xCCu

#define NVMTL_S_028780_COLOR_SRCBLEND(x)          (((uint32_t)(x) & 0x1Fu) << 0)
#define NVMTL_S_028780_COLOR_COMB_FCN(x)          (((uint32_t)(x) & 0x7u)  << 5)
#define NVMTL_S_028780_COLOR_DESTBLEND(x)         (((uint32_t)(x) & 0x1Fu) << 8)
#define NVMTL_S_028780_ALPHA_SRCBLEND(x)          (((uint32_t)(x) & 0x1Fu) << 16)
#define NVMTL_S_028780_ALPHA_COMB_FCN(x)          (((uint32_t)(x) & 0x7u)  << 21)
#define NVMTL_S_028780_ALPHA_DESTBLEND(x)         (((uint32_t)(x) & 0x1Fu) << 24)
#define NVMTL_S_028780_SEPARATE_ALPHA_BLEND(x)    (((uint32_t)(x) & 0x1u)  << 29)
#define NVMTL_S_028780_ENABLE(x)                  (((uint32_t)(x) & 0x1u)  << 30)
#define NVMTL_V_028780_BLEND_ONE                  1u
#define NVMTL_V_028780_BLEND_SRC_ALPHA            4u
#define NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA  5u
#define NVMTL_V_028780_COMB_DST_PLUS_SRC          0u

/* SX_PS_DOWNCONVERT / SX_BLEND_OPT_EPSILON / SX_MRT0_BLEND_OPT */
#define NVMTL_V_028754_SX_RT_EXPORT_8_8_8_8       5u /* amdgfxregs.h:12580 */
#define NVMTL_V_028758_8BIT_FORMAT_0_5            6u /* amdgfxregs.h:12617 */
#define NVMTL_S_028760_COLOR_SRC_OPT(x)           (((uint32_t)(x) & 0x7u) << 0)
#define NVMTL_S_028760_COLOR_DST_OPT(x)           (((uint32_t)(x) & 0x7u) << 4)
#define NVMTL_S_028760_COLOR_COMB_FCN(x)          (((uint32_t)(x) & 0x7u) << 8)
#define NVMTL_S_028760_ALPHA_SRC_OPT(x)           (((uint32_t)(x) & 0x7u) << 16)
#define NVMTL_S_028760_ALPHA_DST_OPT(x)           (((uint32_t)(x) & 0x7u) << 20)
#define NVMTL_S_028760_ALPHA_COMB_FCN(x)          (((uint32_t)(x) & 0x7u) << 24)
#define NVMTL_V_028760_OPT_COMB_ADD               1u
#define NVMTL_V_028760_OPT_COMB_BLEND_DISABLED    6u
#define NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE 1u
#define NVMTL_V_028760_BLEND_OPT_PRESERVE_A1_IGNORE_A0    4u
#define NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1    5u

/* ---- Hardware limits & alignment contracts (GFX11 Phoenix) ------------------------------------------------------- */
#define NVMTL_GFX11_RT_BASE_ALIGN                 256u   /* CB_COLOR0_BASE is va >> 8 */
#define NVMTL_GFX11_RT_PITCH_ALIGN                256u   /* ac_descriptors.c:1411: 256B linear pitch alignment */
#define NVMTL_GFX11_RT_MAX_DIM                    16384u /* 14-bit MIP0_WIDTH/HEIGHT + 1 */
#define NVMTL_GFX11_ISA_ALIGN                     256u   /* SPI_SHADER_PGM_LO is va >> 8 */
#define NVMTL_GFX11_S_ENDPGM                      0xBFB00000u /* RDNA 3 s_endpgm */
#define NVMTL_GFX11_S_CODE_END                    0xBF9F0000u /* ACO trailing s_code_end padding */
#define NVMTL_GFX11_MAX_USER_SGPRS                16u
#define NVMTL_GFX11_PHOENIX_RB_MASK               0xFull /* 4 render backends (amdgpu_devices.c:2371) */

/* ---- Public enums & types ---------------------------------------------------------------------------------------- */
typedef enum {
    NVMTL_GFX11_RENDER_OK = 0,
    NVMTL_GFX11_RENDER_ERR_ARG,
    NVMTL_GFX11_RENDER_ERR_OVERFLOW,
    NVMTL_GFX11_RENDER_ERR_RT_VA,
    NVMTL_GFX11_RENDER_ERR_RT_DIM,
    NVMTL_GFX11_RENDER_ERR_RT_PITCH,
    NVMTL_GFX11_RENDER_ERR_RT_FORMAT,
    NVMTL_GFX11_RENDER_ERR_BLEND_MODE,
    NVMTL_GFX11_RENDER_ERR_SHADER_VA,
    NVMTL_GFX11_RENDER_ERR_SHADER_META,
    NVMTL_GFX11_RENDER_ERR_DRAW,
    NVMTL_GFX11_RENDER_ERR_VALIDATE,
} nvmtl_gfx11_render_status;

typedef enum {
    NVMTL_GFX11_RT_RGBA8_UNORM = 1,
    NVMTL_GFX11_RT_BGRA8_UNORM = 2,
    /* Wave 16 W16-NM2: color clear format matrix (all SW_LINEAR 1x). */
    NVMTL_GFX11_RT_RGBA8_SRGB = 3,
    NVMTL_GFX11_RT_BGRA8_SRGB = 4,
    NVMTL_GFX11_RT_R8_UNORM = 5,
    NVMTL_GFX11_RT_RG8_UNORM = 6,
    NVMTL_GFX11_RT_RGBA16_FLOAT = 7,
    NVMTL_GFX11_RT_RGBA32_FLOAT = 8,
} nvmtl_gfx11_rt_format;

typedef enum {
    NVMTL_GFX11_BLEND_OPAQUE = 0,           /* blend disabled; direct write */
    NVMTL_GFX11_BLEND_PREMUL_SRCOVER = 1,   /* ONE + ONE_MINUS_SRC_ALPHA (WindowServer premul) */
    NVMTL_GFX11_BLEND_SRC_ALPHA_OVER = 2,   /* SRC_ALPHA + ONE_MINUS_SRC_ALPHA (straight alpha) */
} nvmtl_gfx11_blend_mode;

typedef struct {
    uint64_t              gpu_va;           /* 256-byte aligned GPU VA of SW_LINEAR 2D surface */
    uint32_t              width;            /* 1..16384 pixels */
    uint32_t              height;           /* 1..16384 pixels */
    uint32_t              pitch_bytes;      /* >= width*bpp, multiple of 256 bytes and bpp */
    nvmtl_gfx11_rt_format format;           /* RGBA8/BGRA8 UNORM+SRGB, R8, RG8, RGBA16F, RGBA32F */
} nvmtl_gfx11_rt_desc;

typedef struct {
    uint64_t gpu_va;                        /* 256-byte aligned GPU VA of ISA bytes */
    uint32_t rsrc1;                         /* SPI_SHADER_PGM_RSRC1_{GS,PS} */
    uint32_t rsrc2;                         /* SPI_SHADER_PGM_RSRC2_{GS,PS} */
    uint32_t rsrc3;                         /* SPI_SHADER_PGM_RSRC3_{GS,PS} */
    uint32_t rsrc4;                         /* SPI_SHADER_PGM_RSRC4_{GS,PS} */
    uint32_t user_data[NVMTL_GFX11_MAX_USER_SGPRS];
    uint32_t user_data_count;               /* 0..16 */
} nvmtl_gfx11_shader_binding;

typedef struct {
    nvmtl_gfx11_rt_desc        rt;
    nvmtl_gfx11_blend_mode     blend;
    nvmtl_gfx11_shader_binding ngg_vs;      /* GFX11 NGG-VS (HW GS/ES stage) */
    nvmtl_gfx11_shader_binding ps;          /* GFX11 PS stage */
    uint32_t                   spi_ps_input_ena;   /* non-zero required by HW (e.g. PERSP_CENTER_ENA=0x2) */
    uint32_t                   spi_ps_input_addr;  /* matches spi_ps_input_ena */
    uint32_t                   spi_shader_col_format; /* e.g. V_028714_SPI_SHADER_FP16_ABGR (4) */
    uint32_t                   vertex_count;       /* e.g. 3 for fullscreen triangle */
    uint32_t                   instance_count;     /* e.g. 1 */
    uint32_t                   prim_type;          /* V_008958_DI_PT_TRILIST (4) */
} nvmtl_gfx11_render_draw_desc;

typedef struct {
    uint32_t *buf;
    size_t    cap_dw;
    size_t    ndw;
} nvmtl_gfx11_ib;

typedef struct {
    uint32_t packet_count;
    uint32_t context_reg_writes;
    uint32_t sh_reg_writes;
    uint32_t uconfig_reg_writes;
    uint32_t draw_count;
    uint32_t first_bad_dw;
    int      saw_context_control;
    int      saw_cb0;
    int      saw_ngg_gs;
    int      saw_ps;
    int      saw_draw;
    int      saw_cb_flush;
    const char *error_reason;
} nvmtl_gfx11_validate_info;

/* Reference GFX11 Wave32 shaders compiled offline via Mesa ACO for Phoenix (gfx1103). */
typedef struct {
    const uint32_t *dwords;
    uint32_t        ndw;
    uint32_t        exec_bytes;
    uint32_t        rsrc1;
    uint32_t        rsrc2;
    uint32_t        rsrc3;
    uint32_t        rsrc4;
    uint32_t        spi_ps_input_ena;
    uint32_t        spi_ps_input_addr;
    uint32_t        spi_shader_col_format;
    uint32_t        user_sgpr_count;
} nvmtl_gfx11_ref_shader;

/* ---- Public API -------------------------------------------------------------------------------------------------- */

const char *nvmtl_gfx11_render_status_name(nvmtl_gfx11_render_status st);

void nvmtl_gfx11_ib_init(nvmtl_gfx11_ib *ib, uint32_t *storage, size_t cap_dw);

/* Reference GFX11 Wave32 fullscreen-triangle NGG-VS and solid-color PS metadata + ISA blobs. */
void nvmtl_gfx11_get_ref_fullscreen_ngg_vs(nvmtl_gfx11_ref_shader *out);
void nvmtl_gfx11_get_ref_solid_ps(nvmtl_gfx11_ref_shader *out);
/* Wave 16 W16-NM2: exact 32-bit FP32 solid-color PS (v_mov_b32 v0..v3, s0..s3; exp mrt0 32_ABGR) for
 * RGBA32Float clears, mirroring RADV's SPI_SHADER_32_ABGR export path. */
void nvmtl_gfx11_get_ref_solid_ps_32abgr(nvmtl_gfx11_ref_shader *out);

/* Populate a solid-color fullscreen-triangle draw descriptor using the reference shaders.
 * rgba[4] holds float32 RGBA components passed to PS user SGPRs s0..s3. */
nvmtl_gfx11_render_status nvmtl_gfx11_init_solid_fullscreen_draw(
    nvmtl_gfx11_render_draw_desc *out,
    const nvmtl_gfx11_rt_desc *rt,
    nvmtl_gfx11_blend_mode blend,
    uint64_t vs_isa_va,
    uint64_t ps_isa_va,
    const float rgba[4]);

/* Wave 16 W16-NM2: format-aware solid draw init. `spi_col_format` selects the matching reference PS export
 * format: FP16_ABGR (4) for all 8-bit/16-bit formats, 32_ABGR (9) for RGBA32Float (mismatch fails closed). */
nvmtl_gfx11_render_status nvmtl_gfx11_init_solid_fullscreen_draw_ex(
    nvmtl_gfx11_render_draw_desc *out,
    const nvmtl_gfx11_rt_desc *rt,
    nvmtl_gfx11_blend_mode blend,
    uint64_t vs_isa_va,
    uint64_t ps_isa_va,
    const float rgba[4],
    uint32_t spi_col_format);

/* Encode building blocks (also usable individually). */
nvmtl_gfx11_render_status nvmtl_gfx11_emit_preamble(nvmtl_gfx11_ib *ib);
/* Wave 14 W14-NM1: same cold-state preamble; emit_context_control == 0 omits PKT3_CONTEXT_CONTROL
 * for a continuation pass (e.g. the 4x MSAA resolve suffix) inside an IB that already emitted one. */
nvmtl_gfx11_render_status nvmtl_gfx11_emit_preamble_ex(nvmtl_gfx11_ib *ib, int emit_context_control);
nvmtl_gfx11_render_status nvmtl_gfx11_emit_viewport_scissor(nvmtl_gfx11_ib *ib, uint32_t width, uint32_t height);
nvmtl_gfx11_render_status nvmtl_gfx11_emit_cb0(nvmtl_gfx11_ib *ib, const nvmtl_gfx11_rt_desc *rt,
                                               nvmtl_gfx11_blend_mode blend, uint32_t spi_shader_col_format);
nvmtl_gfx11_render_status nvmtl_gfx11_emit_ngg_vs(nvmtl_gfx11_ib *ib, const nvmtl_gfx11_shader_binding *vs);
nvmtl_gfx11_render_status nvmtl_gfx11_emit_ps(nvmtl_gfx11_ib *ib, const nvmtl_gfx11_shader_binding *ps,
                                              uint32_t spi_ps_input_ena, uint32_t spi_ps_input_addr,
                                              uint32_t spi_shader_col_format);
nvmtl_gfx11_render_status nvmtl_gfx11_emit_draw_auto(nvmtl_gfx11_ib *ib, uint32_t prim_type,
                                                     uint32_t vertex_count, uint32_t instance_count);
nvmtl_gfx11_render_status nvmtl_gfx11_emit_cb_flush(nvmtl_gfx11_ib *ib);

/* Encode a complete standalone G0 offscreen render IB (preamble + viewport/scissor + CB0 + NGG-VS + PS + draw + flush). */
nvmtl_gfx11_render_status nvmtl_gfx11_encode_render_ib(nvmtl_gfx11_ib *ib, const nvmtl_gfx11_render_draw_desc *desc);

/* Strict fail-closed GFX11 IP_GFX CP packet-walk validator. */
nvmtl_gfx11_render_status nvmtl_pm4_gfx11_render_validate_ib(const uint32_t *ib, size_t ndw,
                                                             nvmtl_gfx11_validate_info *info_out);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_PM4_GFX11_RENDER_H */
