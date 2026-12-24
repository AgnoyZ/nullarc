/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_render_g2.h - Native Render G2 (Item 159): Pure-C11 GFX11 (gfx1103 Phoenix)
 * 3D Graphics Pipeline Prototype (Depth/Stencil DB + VBO V# / IBO + MRT CB_COLOR0..3).
 *
 * Scope:
 *   - Pure C11, ZERO Objective-C, ZERO Vulkan, ZERO Mesa runtime, ZERO IOKit dependencies.
 *   - Extends NullArc's native GFX11 IP_GFX PM4 stack beyond 2D compositing (G0/G0.5/G1)
 *     into 3D graphics rendering:
 *       1. Depth / Stencil (DB):
 *          - DB_Z_INFO (R_028040), DB_STENCIL_INFO (R_028044), DB_Z_READ/WRITE_BASE
 *            (R_028048/R_028050 + HI R_028068/R_028070), DB_STENCIL_READ/WRITE_BASE
 *            (R_02804C/R_028054 + HI R_02806C/R_028074), DB_DEPTH_SIZE_XY (R_02801C),
 *            DB_DEPTH_VIEW (R_028008), DB_DEPTH_CONTROL (R_028800), DB_STENCIL_CONTROL
 *            (R_02842C), DB_STENCILREFMASK[_BF] (R_028430/R_028434), DB_RENDER_CONTROL
 *            (R_028000), DB_RENDER_OVERRIDE[_2] (R_02800C/R_028010), DB_SHADER_CONTROL
 *            (R_02880C), DB_DEPTH_CLEAR (R_02802C), DB_STENCIL_CLEAR (R_028028),
 *            DB_HTILE_SURFACE (R_028ABC).
 *       2. Vertex Buffer (V#) & Index Buffer (IBO):
 *          - GFX11 128-bit SQ_BUF_RSRC_WORD0..3 vertex buffer descriptors (structured /
 *            raw formats, OOB_SELECT, SWIZZLE_ENABLE_GFX11) + VBO descriptor table staging.
 *          - PA_CL_VTE_CNTL (R_028818), PA_CL_CLIP_CNTL (R_028810), PA_SU_SC_MODE_CNTL
 *            (R_028814: cull front/back, CW/CCW face winding, triangle fill mode),
 *            3D viewport transform (X/Y/Z scale & offset + ZMIN/ZMAX) and scissor.
 *          - Indexed 3D draws via GFX11 R_03090C_VGT_INDEX_TYPE (SET_UCONFIG_REG_INDEX
 *            idx=2, VGT_INDEX_16 / VGT_INDEX_32) + PKT3_DRAW_INDEX_2 (0x27, DI_SRC_SEL_DMA)
 *            with base_vertex (GE_INDX_OFFSET R_030928 + VS user SGPR) & instance_count,
 *            alongside non-indexed PKT3_DRAW_INDEX_AUTO (0x2D).
 *       3. Multiple Render Targets (MRT, CB_COLOR0..3):
 *          - Up to 4 simultaneous color targets (CB_COLORi_* at stride 0x3C for
 *            BASE/VIEW/INFO/ATTRIB/FDCC/DCC_BASE and stride 0x04 for
 *            BASE_EXT/DCC_BASE_EXT/ATTRIB2/ATTRIB3), CB_TARGET_MASK (R_028238),
 *            CB_SHADER_MASK (R_02823C), SPI_SHADER_COL_FORMAT (R_028714),
 *            SX_PS_DOWNCONVERT (R_028754), SX_BLEND_OPT_EPSILON (R_028758),
 *            per-RT CB_BLEND0..3_CONTROL (R_028780 + 4*i) and SX_MRT0..3_BLEND_OPT
 *            (R_028760 + 4*i).
 *       4. GFX11 Cold-State Safety Preamble (PR #113 + Scratch/Attr-Ring):
 *          - Explicit 1x1 VRS reset (PA_SC_VRS_OVERRIDE_CNTL=0, GE_VRS_RATE=0),
 *            1x MSAA centroid priority & pixel-center sample-loc reset,
 *            48-bit SPI_ATTRIBUTE_RING_BASE (VA[47:16], supporting 0xFFFF800000000000 ->
 *            0x80000000), SPI_TMPRING_SIZE (R_0286E8) + SPI_GFX_SCRATCH_BASE_LO/HI
 *            (R_0286EC/R_0286F0).
 *          - Post-pass DB + CB coherency flush: VGT_FLUSH + CACHE_FLUSH_AND_INV_TS (when
 *            DB active, per Mesa ac_barrier.c:130-133) or FLUSH_AND_INV_CB_META +
 *            FLUSH_AND_INV_CB_DATA_TS (color-only), followed by a PWS flush RELEASE_MEM
 *            (PWS_ENABLE=1, DATA_SEL=NONE, zero address/data), a PWS ACQUIRE_MEM (CP_ME),
 *            and (when fence_va != 0) a separate non-PWS 64-bit EOP fence RELEASE_MEM
 *            (PWS_ENABLE=0, DATA_SEL=64BIT, BOTTOM_OF_PIPE_TS). Never merged.
 *          - GFX11 DB SW_MODE audit: gfx11addrlib Gfx11ZSwModeMask allows only
 *            ADDR_SW_64KB_Z_X (24) / 256KB_Z_X (28); ADDR_SW_LINEAR (0) is unsupported
 *            for Z/S surfaces. G2 requires 64 KiB-aligned DB VAs and SW_64KB_Z_X (24).
 *       5. Fail-Closed Eligibility Gate, Strict CP Packet Validator, & Software 3D
 *          Depth-Tested MRT Golden Rasterizer for offline bit-exact verification.
 *
 * Every GFX11 register address, bitfield shift, enum value, and CP packet layout is
 * cross-checked directly against Mesa's amdgfxregs.h, amd_cp_packets_gfx11.h, sid.h,
 * ac_descriptors.c, ac_cmdbuf.c, ac_cmdbuf_cp.c, ac_barrier.c, and radv_cmd_buffer.c.
 */
#ifndef NVMTL_NATIVE_RENDER_G2_H
#define NVMTL_NATIVE_RENDER_G2_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_pm4_gfx11_render.h"
#include "nvmtl_pm4_gfx11_tex.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Verified GFX11 (gfx1103) G2 Register Addresses & Bitfields -------------------------------------------------- */

/* Limits */
#define NVMTL_G2_MAX_COLOR_TARGETS              4u   /* MRT CB_COLOR0..3 */
#define NVMTL_G2_MAX_VBOS                       8u   /* Per-draw V# vertex buffer bindings */
#define NVMTL_G2_MAX_BUFFER_SLOTS               8u   /* Wave 10 W10-NM1: per-stage buffer BDA slots (0..7) */
#define NVMTL_G2_MAX_VERTEX_ATTRS               16u  /* Wave 10 W10-NM1: bounded MTLVertexDescriptor attributes */
#define NVMTL_G2_MAX_DRAWS                      256u /* Wave 16 W16-NM2: raised 64 -> 256 with IB sizing bound */
#define NVMTL_G2_MAX_PS_INPUT_CNTL              16u  /* SPI_PS_INPUT_CNTL_0..15 */
/* Wave 17 W17-NM2 (Item 269): fragment T#/S# table capacity raised 4 -> 8 textures + 8 samplers.
 * Runtime capture already sized NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES/SAMPLERS at 8; the core pass
 * descriptor now admits the full 8 + 8 = 16 Set-0 table slots (32B each = 512B, well inside the
 * 1024B NVMTL_SET0_MIXED_MAX_BYTES contract and the 16 KiB runtime Set-0 staging slot). */
#define NVMTL_G2_MAX_FRAG_TEXTURES              8u   /* per-pass fragment T# table slots (0..8) */
#define NVMTL_G2_MAX_FRAG_SAMPLERS              8u   /* per-pass fragment S# table slots (0..8) */
#define NVMTL_G2_MAX_FRAG_TEX_SLOTS             (NVMTL_G2_MAX_FRAG_TEXTURES + NVMTL_G2_MAX_FRAG_SAMPLERS)
#define NVMTL_G2_FENCE_ALIGN                    8u

/* Additional PM4 opcodes (sid.h:63-65, amd_cp_packets_gfx11.h:623,1644) */
#define NVMTL_G2_PKT3_DRAW_INDEX_2              0x27u /* 5 payload dwords: max_size, addr_lo, addr_hi, count, init */
#define NVMTL_G2_PKT3_INDEX_TYPE_LEGACY         0x2Au /* GFX6-8 legacy opcode; GFX11 uses SET_UCONFIG_REG_INDEX idx=2 */

/* VGT_DRAW_INITIATOR (R_0287F0, amdgfxregs.h:12840-12855) */
#define NVMTL_G2_V_0287F0_DI_SRC_SEL_DMA        0u    /* Indexed draw via VGT DMA */
#define NVMTL_G2_V_0287F0_DI_SRC_SEL_AUTO_INDEX 2u    /* Non-indexed draw */
#define NVMTL_G2_S_0287F0_NOT_EOP(x)            (((uint32_t)(x) & 0x1u) << 5)

/* VGT_INDEX_TYPE (R_03090C, amdgfxregs.h:17685-17697; emitted via SET_UCONFIG_REG_INDEX idx=2 on GFX9+) */
#define NVMTL_G2_R_03090C_VGT_INDEX_TYPE        0x0003090Cu
#define NVMTL_G2_V_7A1_INDEX_TYPE               2u    /* amd_cp_packets_gfx11.h:1653 */
#define NVMTL_G2_V_03090C_VGT_INDEX_16          0u    /* amdgfxregs.h:17689 */
#define NVMTL_G2_V_03090C_VGT_INDEX_32          1u    /* amdgfxregs.h:17690 */
#define NVMTL_G2_V_03090C_VGT_INDEX_8           2u    /* amdgfxregs.h:17691 */

/* Additional VGT_PRIMITIVE_TYPE topologies (amdgfxregs.h:4112-4129) */
#define NVMTL_G2_V_008958_DI_PT_POINTLIST       1u
#define NVMTL_G2_V_008958_DI_PT_LINELIST        2u
#define NVMTL_G2_V_008958_DI_PT_LINESTRIP       3u
#define NVMTL_G2_V_008958_DI_PT_TRILIST         4u
#define NVMTL_G2_V_008958_DI_PT_TRISTRIP        6u

/* VGT_GS_OUT_PRIM_TYPE (R_030998, radv_cmd_buffer.c:257-259: point -> POINTLIST, line -> LINESTRIP, else TRISTRIP) */
#define NVMTL_G2_V_030998_POINTLIST             0u
#define NVMTL_G2_V_030998_LINESTRIP             1u
#define NVMTL_G2_V_030998_TRISTRIP              2u

/* GFX11 Attribute Ring UCONFIG registers (amdgfxregs.h:18633-18696, ac_cmdbuf_cp.c:295-310) */
#define NVMTL_G2_R_031110_SPI_GS_THROTTLE_CNTL1   0x00031110u
#define NVMTL_G2_R_031114_SPI_GS_THROTTLE_CNTL2   0x00031114u
#define NVMTL_G2_R_031118_SPI_ATTRIBUTE_RING_BASE 0x00031118u
#define NVMTL_G2_R_03111C_SPI_ATTRIBUTE_RING_SIZE 0x0003111Cu
#define NVMTL_G2_SPI_GS_THROTTLE_CNTL1_VAL        0x12355123u
#define NVMTL_G2_SPI_GS_THROTTLE_CNTL2_VAL        0x0001544Du
#define NVMTL_G2_ATTR_RING_BASE_ENCODE(va)        ((uint32_t)((uint64_t)(va) >> 16))
#define NVMTL_G2_ATTR_RING_ALIGN                  0x00010000u /* 64 KiB */
#define NVMTL_G2_ATTR_RING_MIN_BYTES              0x00010000u /* 64 KiB */
#define NVMTL_G2_ATTR_RING_DEFAULT_BYTES          0x000C0000u /* 768 KiB (Phoenix 1 SE) */
#define NVMTL_G2_ATTR_RING_MAX_BYTES              0x01000000u /* 16 MiB */
#define NVMTL_G2_S_03111C_MEM_SIZE(x)             (((uint32_t)(x) & 0xFFu) << 0)
#define NVMTL_G2_S_03111C_BIG_PAGE(x)             (((uint32_t)(x) & 0x1u)  << 16)
#define NVMTL_G2_S_03111C_L1_POLICY(x)            (((uint32_t)(x) & 0x3u)  << 17)

/* GFX11 Graphics Scratch Context Registers (amdgfxregs.h:12455-12466, ac_cmdbuf_cp.c:388-391) */
#define NVMTL_G2_R_0286E8_SPI_TMPRING_SIZE        0x000286E8u
#define NVMTL_G2_R_0286EC_SPI_GFX_SCRATCH_BASE_LO 0x000286ECu
#define NVMTL_G2_R_0286F0_SPI_GFX_SCRATCH_BASE_HI 0x000286F0u
#define NVMTL_G2_S_0286E8_WAVES(x)                (((uint32_t)(x) & 0xFFFu)   << 0)
#define NVMTL_G2_S_0286E8_WAVESIZE(x)             (((uint32_t)(x) & 0x3FFFFu) << 12)
#define NVMTL_G2_S_0286F0_DATA(x)                 (((uint32_t)(x) & 0xFFu)    << 0)

/* SPI_PS_INPUT_CNTL_0..15 (amdgfxregs.h:11839) */
#define NVMTL_G2_R_028644_SPI_PS_INPUT_CNTL_0     0x00028644u

/* SPI_INTERP_CONTROL_0 (R_0286D4, amdgfxregs.h:12363) point-sprite coordinate source.
 * Wave 17B (Item 269): Metal [[point_coord]] is top-left origin with 0 at the top, so PNT_SPRITE_ENA with
 * OVRD=(S,T,0,1) and TOP_1=0 (matches RADV radv_queue.c: "top to bottom - 1.0 at bottom"). */
#define NVMTL_G2_R_0286D4_SPI_INTERP_CONTROL_0    0x000286D4u
#define NVMTL_G2_S_0286D4_FLAT_SHADE_ENA(x)       (((uint32_t)(x) & 0x1u) << 0)
#define NVMTL_G2_S_0286D4_PNT_SPRITE_ENA(x)       (((uint32_t)(x) & 0x1u) << 1)
#define NVMTL_G2_S_0286D4_PNT_SPRITE_OVRD_X(x)    (((uint32_t)(x) & 0x7u) << 2)
#define NVMTL_G2_S_0286D4_PNT_SPRITE_OVRD_Y(x)    (((uint32_t)(x) & 0x7u) << 5)
#define NVMTL_G2_S_0286D4_PNT_SPRITE_OVRD_Z(x)    (((uint32_t)(x) & 0x7u) << 8)
#define NVMTL_G2_S_0286D4_PNT_SPRITE_OVRD_W(x)    (((uint32_t)(x) & 0x7u) << 11)
#define NVMTL_G2_S_0286D4_PNT_SPRITE_TOP_1(x)     (((uint32_t)(x) & 0x1u) << 14)
#define NVMTL_G2_V_0286D4_SPI_PNT_SPRITE_SEL_0    0u
#define NVMTL_G2_V_0286D4_SPI_PNT_SPRITE_SEL_1    1u
#define NVMTL_G2_V_0286D4_SPI_PNT_SPRITE_SEL_S    2u
#define NVMTL_G2_V_0286D4_SPI_PNT_SPRITE_SEL_T    3u
#define NVMTL_G2_SPI_INTERP_CONTROL_0_POINT_SPRITE \
    (NVMTL_G2_S_0286D4_FLAT_SHADE_ENA(1u) | NVMTL_G2_S_0286D4_PNT_SPRITE_ENA(1u) | \
     NVMTL_G2_S_0286D4_PNT_SPRITE_OVRD_X(NVMTL_G2_V_0286D4_SPI_PNT_SPRITE_SEL_S) | \
     NVMTL_G2_S_0286D4_PNT_SPRITE_OVRD_Y(NVMTL_G2_V_0286D4_SPI_PNT_SPRITE_SEL_T) | \
     NVMTL_G2_S_0286D4_PNT_SPRITE_OVRD_Z(NVMTL_G2_V_0286D4_SPI_PNT_SPRITE_SEL_0) | \
     NVMTL_G2_S_0286D4_PNT_SPRITE_OVRD_W(NVMTL_G2_V_0286D4_SPI_PNT_SPRITE_SEL_1) | \
     NVMTL_G2_S_0286D4_PNT_SPRITE_TOP_1(0u))
/* PA_SU_POINT_SIZE / PA_SU_POINT_MINMAX fallback window (8px), matching the G0/G1 emitters. With
 * PA_CL_VS_OUT_CNTL.USE_VTX_POINT_SIZE hardware uses the VS PSIZE export ([[point_size]]) instead. */
#define NVMTL_G2_PA_SU_POINT_SIZE_DEFAULT        (8u | (8u << 16))
#define NVMTL_G2_PA_SU_POINT_MINMAX_DEFAULT      (0xFFFFu << 16)
/* PA_CL_VS_OUT_CNTL.USE_VTX_POINT_SIZE (amdgfxregs.h:13390, bit 16): PA reads point size from the
 * VS PSIZE export, which lands in SPI_SHADER_POS_FORMAT POS1 (bits [7:4]). */
#define NVMTL_G2_S_02881C_USE_VTX_POINT_SIZE(x)  (((uint32_t)(x) & 0x1u) << 16)
/* Legacy synthetic VS descriptors that omit spi_shader_pos_format keep the pre-Wave 18A POS0=4COMP state. */
#define NVMTL_G2_SPI_SHADER_POS_FORMAT_DEFAULT \
    NVMTL_S_02870C_POS0_EXPORT_FORMAT(NVMTL_V_02870C_SPI_SHADER_4COMP)

/* GFX11 SPI_PS_INPUT_ENA / SPI_PS_INPUT_ADDR hardware invariants (radv_compute_spi_ps_input):
 *   1. At least one of PERSP_x (0..3), LINEAR_x (4..6), or LINE_STIPPLE_TEX_ENA (7) must be set.
 *   2. POS_W_FLOAT_ENA (bit 11) requires at least one PERSP_x bit (0..3). */
#define NVMTL_G2_SPI_PS_PERSP_ANY_MASK            0x0000000Fu
#define NVMTL_G2_SPI_PS_BARYC_OR_STIPPLE_MASK     0x000000FFu
#define NVMTL_G2_SPI_PS_POS_W_FLOAT_ENA           (1u << 11)

/* SPI_BARYC_CNTL POS_FLOAT_LOCATION (R_0286E0 bits [17:16], gfx11.json, radv_cmd_buffer.c:4883) */
#define NVMTL_G2_S_0286E0_POS_FLOAT_LOCATION(x)   (((uint32_t)(x) & 0x3u) << 16)
#define NVMTL_G2_V_0286E0_POS_FLOAT_LOCATION_CENTER   0u
#define NVMTL_G2_V_0286E0_POS_FLOAT_LOCATION_CENTROID 1u
#define NVMTL_G2_V_0286E0_POS_FLOAT_LOCATION_SAMPLE   2u

/* Depth / Stencil (DB) Context Registers (GFX11 layout, amdgfxregs.h:9408-11550, 12877-13075, radv_cmd_buffer.c:5205-5222) */
#define NVMTL_G2_R_028008_DB_DEPTH_VIEW           0x00028008u /* amdgfxregs.h:9514 */
#define NVMTL_G2_R_028014_DB_HTILE_DATA_BASE      0x00028014u /* amdgfxregs.h:9716 */
#define NVMTL_G2_R_02801C_DB_DEPTH_SIZE_XY        0x0002801Cu /* amdgfxregs.h:9772 (GFX10-11.5) */
#define NVMTL_G2_R_028028_DB_STENCIL_CLEAR        0x00028028u /* amdgfxregs.h:9810 */
#define NVMTL_G2_R_02802C_DB_DEPTH_CLEAR          0x0002802Cu /* amdgfxregs.h:9815 */
#define NVMTL_G2_R_028048_DB_Z_READ_BASE          0x00028048u /* amdgfxregs.h:10192 */
#define NVMTL_G2_R_02804C_DB_STENCIL_READ_BASE    0x0002804Cu /* amdgfxregs.h:10193 */
#define NVMTL_G2_R_028050_DB_Z_WRITE_BASE         0x00028050u /* amdgfxregs.h:10199 */
#define NVMTL_G2_R_028054_DB_STENCIL_WRITE_BASE   0x00028054u /* amdgfxregs.h:10201 */
#define NVMTL_G2_R_028068_DB_Z_READ_BASE_HI       0x00028068u /* amdgfxregs.h:10348 */
#define NVMTL_G2_R_02806C_DB_STENCIL_READ_BASE_HI 0x0002806Cu /* amdgfxregs.h:10419 */
#define NVMTL_G2_R_028070_DB_Z_WRITE_BASE_HI      0x00028070u /* amdgfxregs.h:10462 */
#define NVMTL_G2_R_028074_DB_STENCIL_WRITE_BASE_HI 0x00028074u /* amdgfxregs.h:10501 */
#define NVMTL_G2_R_028078_DB_HTILE_DATA_BASE_HI   0x00028078u /* amdgfxregs.h:10539 */
#define NVMTL_G2_R_028430_DB_STENCILREFMASK       0x00028430u /* amdgfxregs.h:11523 */
#define NVMTL_G2_R_028434_DB_STENCILREFMASK_BF    0x00028434u /* amdgfxregs.h:11537 */
#define NVMTL_G2_R_028ABC_DB_HTILE_SURFACE        0x00028ABCu /* amdgfxregs.h:14494 */

/* DB_DEPTH_VIEW (R_028008, amdgfxregs.h:9514-9535) */
#define NVMTL_G2_S_028008_SLICE_START(x)          (((uint32_t)(x) & 0x7FFu) << 0)
#define NVMTL_G2_S_028008_SLICE_START_HI(x)       (((uint32_t)(x) & 0x3u)   << 11)
#define NVMTL_G2_S_028008_SLICE_MAX(x)            (((uint32_t)(x) & 0x7FFu) << 13)
#define NVMTL_G2_S_028008_Z_READ_ONLY(x)          (((uint32_t)(x) & 0x1u)   << 24)
#define NVMTL_G2_S_028008_STENCIL_READ_ONLY(x)    (((uint32_t)(x) & 0x1u)   << 25)
#define NVMTL_G2_S_028008_MIPID_GFX9(x)           (((uint32_t)(x) & 0xFu)   << 26)
#define NVMTL_G2_S_028008_SLICE_MAX_HI(x)         (((uint32_t)(x) & 0x3u)   << 30)

/* DB_DEPTH_SIZE_XY (R_02801C, amdgfxregs.h:9765-9772) */
#define NVMTL_G2_S_02801C_X_MAX(x)                (((uint32_t)(x) & 0x3FFFu) << 0)
#define NVMTL_G2_S_02801C_Y_MAX(x)                (((uint32_t)(x) & 0x3FFFu) << 16)

/* DB_Z_INFO (R_028040, amdgfxregs.h:10053-10120, ac_descriptors.c:1035-1039) */
#define NVMTL_G2_S_028040_FORMAT(x)               (((uint32_t)(x) & 0x3u)  << 0)
#define NVMTL_G2_V_028040_Z_INVALID               0u
#define NVMTL_G2_V_028040_Z_16                    1u
#define NVMTL_G2_V_028040_Z_24                    2u
#define NVMTL_G2_V_028040_Z_32_FLOAT              3u
#define NVMTL_G2_S_028040_NUM_SAMPLES(x)          (((uint32_t)(x) & 0x3u)  << 2)
#define NVMTL_G2_S_028040_SW_MODE(x)              (((uint32_t)(x) & 0x1Fu) << 4)
#define NVMTL_G2_S_028040_MAXMIP(x)               (((uint32_t)(x) & 0xFu)  << 16)
#define NVMTL_G2_S_028040_ITERATE_256(x)          (((uint32_t)(x) & 0x1u)  << 20) /* Required =1 on GFX11 */
#define NVMTL_G2_S_028040_DECOMPRESS_ON_N_ZPLANES(x) (((uint32_t)(x) & 0xFu) << 23)
#define NVMTL_G2_S_028040_ALLOW_EXPCLEAR(x)       (((uint32_t)(x) & 0x1u)  << 27)
#define NVMTL_G2_S_028040_TILE_SURFACE_ENABLE(x)  (((uint32_t)(x) & 0x1u)  << 29)

/* DB_STENCIL_INFO (R_028044, amdgfxregs.h:10121-10190, ac_descriptors.c:1040-1042) */
#define NVMTL_G2_S_028044_FORMAT(x)               (((uint32_t)(x) & 0x1u)  << 0)
#define NVMTL_G2_V_028044_STENCIL_INVALID         0u
#define NVMTL_G2_V_028044_STENCIL_8               1u
#define NVMTL_G2_S_028044_SW_MODE(x)              (((uint32_t)(x) & 0x1Fu) << 4)
#define NVMTL_G2_S_028044_ITERATE_256(x)          (((uint32_t)(x) & 0x1u)  << 20) /* Required =1 on GFX11 */
#define NVMTL_G2_S_028044_ALLOW_EXPCLEAR(x)       (((uint32_t)(x) & 0x1u)  << 27)
#define NVMTL_G2_S_028044_TILE_STENCIL_DISABLE(x) (((uint32_t)(x) & 0x1u)  << 29)

/* DB_Z_READ/WRITE_BASE_HI & DB_STENCIL_READ/WRITE_BASE_HI (8-bit VA[47:40] = base_256b >> 32) */
#define NVMTL_G2_S_028068_BASE_HI(x)              (((uint32_t)(x) & 0xFFu) << 0)

/* DB_RENDER_CONTROL (R_028000, amdgfxregs.h:9408-9472)
 *
 * GFX11 hardware-clear-pass bits: DEPTH_CLEAR_ENABLE (bit 0) / STENCIL_CLEAR_ENABLE (bit 1) put the DB
 * into its clear-pass mode (the mode radeonsi's fast-clear blitter uses for a single clear draw and
 * clears immediately after, si_clear.c:1030/1073). They are NOT normal-render bits: leaving them set
 * overrides the depth/stencil test and write path of every subsequent draw. Mesa RADV never sets them
 * (radv_gfx11_emit_fb_ds_state emits only the compress-disable bits). G2 clears depth/stencil planes by
 * filling the host-mapped VMID-B plane (nvmtl_render_io_fill_native), so the G2 emitter MUST keep these
 * bits 0. The macros stay for register-level tests/audits. */
#define NVMTL_G2_S_028000_DEPTH_CLEAR_ENABLE(x)   (((uint32_t)(x) & 0x1u) << 0)
#define NVMTL_G2_S_028000_STENCIL_CLEAR_ENABLE(x) (((uint32_t)(x) & 0x1u) << 1)
#define NVMTL_G2_S_028000_STENCIL_COMPRESS_DISABLE(x) (((uint32_t)(x) & 0x1u) << 5)
#define NVMTL_G2_S_028000_DEPTH_COMPRESS_DISABLE(x)   (((uint32_t)(x) & 0x1u) << 6)
/* Exact value G2 programs for every active depth/stencil pass (HTILE off: compress disable only). */
#define NVMTL_G2_DB_RENDER_CONTROL_HTILE_OFF \
    (NVMTL_G2_S_028000_DEPTH_COMPRESS_DISABLE(1u) | NVMTL_G2_S_028000_STENCIL_COMPRESS_DISABLE(1u))

/* DB_RENDER_OVERRIDE (R_02800C, amdgfxregs.h:9540-9620) */
#define NVMTL_G2_S_02800C_FORCE_HIZ_ENABLE(x)     (((uint32_t)(x) & 0x3u) << 0)
#define NVMTL_G2_S_02800C_FORCE_HIS_ENABLE0(x)    (((uint32_t)(x) & 0x3u) << 2)
#define NVMTL_G2_S_02800C_FORCE_HIS_ENABLE1(x)    (((uint32_t)(x) & 0x3u) << 4)
#define NVMTL_G2_V_02800C_FORCE_OFF               0u
#define NVMTL_G2_V_02800C_FORCE_DISABLE           2u
#define NVMTL_G2_S_02800C_DISABLE_VIEWPORT_CLAMP(x) (((uint32_t)(x) & 0x1u) << 16)

/* DB_DEPTH_CONTROL (R_028800, amdgfxregs.h:12877-12915) */
#define NVMTL_G2_S_028800_STENCIL_ENABLE(x)       (((uint32_t)(x) & 0x1u) << 0)
#define NVMTL_G2_S_028800_Z_ENABLE(x)             (((uint32_t)(x) & 0x1u) << 1)
#define NVMTL_G2_S_028800_Z_WRITE_ENABLE(x)       (((uint32_t)(x) & 0x1u) << 2)
#define NVMTL_G2_S_028800_DEPTH_BOUNDS_ENABLE(x)  (((uint32_t)(x) & 0x1u) << 3)
#define NVMTL_G2_S_028800_ZFUNC(x)                (((uint32_t)(x) & 0x7u) << 4)
#define NVMTL_G2_S_028800_BACKFACE_ENABLE(x)      (((uint32_t)(x) & 0x1u) << 7)
#define NVMTL_G2_S_028800_STENCILFUNC(x)          (((uint32_t)(x) & 0x7u) << 8)
#define NVMTL_G2_S_028800_STENCILFUNC_BF(x)       (((uint32_t)(x) & 0x7u) << 20)

/* DB_STENCIL_CONTROL (R_02842C, amdgfxregs.h:11487-11521) */
#define NVMTL_G2_S_02842C_STENCILFAIL(x)          (((uint32_t)(x) & 0xFu) << 0)
#define NVMTL_G2_S_02842C_STENCILZPASS(x)         (((uint32_t)(x) & 0xFu) << 4)
#define NVMTL_G2_S_02842C_STENCILZFAIL(x)         (((uint32_t)(x) & 0xFu) << 8)
#define NVMTL_G2_S_02842C_STENCILFAIL_BF(x)       (((uint32_t)(x) & 0xFu) << 12)
#define NVMTL_G2_S_02842C_STENCILZPASS_BF(x)      (((uint32_t)(x) & 0xFu) << 16)
#define NVMTL_G2_S_02842C_STENCILZFAIL_BF(x)      (((uint32_t)(x) & 0xFu) << 20)

/* DB_STENCILREFMASK[_BF] (R_028430/R_028434, amdgfxregs.h:11523-11550) */
#define NVMTL_G2_S_028430_STENCILTESTVAL(x)       (((uint32_t)(x) & 0xFFu) << 0)
#define NVMTL_G2_S_028430_STENCILMASK(x)          (((uint32_t)(x) & 0xFFu) << 8)
#define NVMTL_G2_S_028430_STENCILWRITEMASK(x)     (((uint32_t)(x) & 0xFFu) << 16)
#define NVMTL_G2_S_028430_STENCILOPVAL(x)         (((uint32_t)(x) & 0xFFu) << 24)

/* DB_SHADER_CONTROL (R_02880C, amdgfxregs.h:13007-13045) */
#define NVMTL_G2_S_02880C_Z_EXPORT_ENABLE(x)      (((uint32_t)(x) & 0x1u) << 0)
#define NVMTL_G2_S_02880C_Z_ORDER(x)              (((uint32_t)(x) & 0x3u) << 4)
#define NVMTL_G2_V_02880C_LATE_Z                  0u
#define NVMTL_G2_V_02880C_EARLY_Z_THEN_LATE_Z     1u
#define NVMTL_G2_S_02880C_KILL_ENABLE(x)          (((uint32_t)(x) & 0x1u) << 6)
#define NVMTL_G2_S_02880C_DEPTH_BEFORE_SHADER(x)  (((uint32_t)(x) & 0x1u) << 12)

/* PA_CL_CLIP_CNTL (R_028810, amdgfxregs.h:13076-13155) */
#define NVMTL_G2_S_028810_DX_CLIP_SPACE_DEF(x)       (((uint32_t)(x) & 0x1u) << 19)
#define NVMTL_G2_S_028810_DX_RASTERIZATION_KILL(x)   (((uint32_t)(x) & 0x1u) << 22)
#define NVMTL_G2_S_028810_DX_LINEAR_ATTR_CLIP_ENA(x) (((uint32_t)(x) & 0x1u) << 24)
#define NVMTL_G2_S_028810_ZCLIP_NEAR_DISABLE(x)      (((uint32_t)(x) & 0x1u) << 26)
#define NVMTL_G2_S_028810_ZCLIP_FAR_DISABLE(x)       (((uint32_t)(x) & 0x1u) << 27)

/* PA_SU_SC_MODE_CNTL (R_028814, amdgfxregs.h:13168-13225, radv_cmd_buffer.c:13364-13372) */
#define NVMTL_G2_S_028814_CULL_FRONT(x)              (((uint32_t)(x) & 0x1u) << 0)
#define NVMTL_G2_S_028814_CULL_BACK(x)               (((uint32_t)(x) & 0x1u) << 1)
#define NVMTL_G2_S_028814_FACE(x)                    (((uint32_t)(x) & 0x1u) << 2) /* 0=CCW, 1=CW */
#define NVMTL_G2_S_028814_POLY_MODE(x)               (((uint32_t)(x) & 0x3u) << 3)
#define NVMTL_G2_S_028814_POLYMODE_FRONT_PTYPE(x)    (((uint32_t)(x) & 0x7u) << 5)
#define NVMTL_G2_S_028814_POLYMODE_BACK_PTYPE(x)     (((uint32_t)(x) & 0x7u) << 8)
#define NVMTL_G2_V_028814_X_DRAW_POINTS              0u   /* amdgfxregs.h:13186 */
#define NVMTL_G2_V_028814_X_DRAW_LINES               1u   /* amdgfxregs.h:13187 */
#define NVMTL_G2_V_028814_X_DRAW_TRIANGLES           2u
#define NVMTL_G2_V_028814_X_DISABLE_POLY_MODE        0u   /* amdgfxregs.h:13181 */
#define NVMTL_G2_V_028814_X_DUAL_MODE                1u   /* amdgfxregs.h:13182 */
#define NVMTL_G2_S_028814_PROVOKING_VTX_LAST(x)      (((uint32_t)(x) & 0x1u) << 19)
#define NVMTL_G2_S_028814_KEEP_TOGETHER_ENABLE(x)    (((uint32_t)(x) & 0x1u) << 24) /* gfx10-11 */

/* CB_BLEND_RED..ALPHA (R_028414..R_028420, amdgfxregs.h:11435-11438): 4 contiguous float32 regs. */
#define NVMTL_G2_R_028414_CB_BLEND_RED               0x00028414u
#define NVMTL_G2_R_028418_CB_BLEND_GREEN             0x00028418u
#define NVMTL_G2_R_02841C_CB_BLEND_BLUE              0x0002841Cu
#define NVMTL_G2_R_028420_CB_BLEND_ALPHA             0x00028420u

/* GFX11 CB_BLENDn_CONTROL factor encodings (amdgfxregs.h:12744-12770, >= GFX11 column).
 * 13..16 are the dual-source SRC1 factors: G2 fails those closed (see nvmtl_g2_encode_blend_state). */
#define NVMTL_G2_V_028780_BLEND_ZERO                         0u
#define NVMTL_G2_V_028780_BLEND_ONE                          1u
#define NVMTL_G2_V_028780_BLEND_SRC_COLOR                    2u
#define NVMTL_G2_V_028780_BLEND_ONE_MINUS_SRC_COLOR          3u
#define NVMTL_G2_V_028780_BLEND_SRC_ALPHA                    4u
#define NVMTL_G2_V_028780_BLEND_ONE_MINUS_SRC_ALPHA          5u
#define NVMTL_G2_V_028780_BLEND_DST_ALPHA                    6u
#define NVMTL_G2_V_028780_BLEND_ONE_MINUS_DST_ALPHA          7u
#define NVMTL_G2_V_028780_BLEND_DST_COLOR                    8u
#define NVMTL_G2_V_028780_BLEND_ONE_MINUS_DST_COLOR          9u
#define NVMTL_G2_V_028780_BLEND_SRC_ALPHA_SATURATE          10u
#define NVMTL_G2_V_028780_BLEND_CONSTANT_COLOR_GFX11        11u
#define NVMTL_G2_V_028780_BLEND_ONE_MINUS_CONSTANT_COLOR_GFX11 12u
#define NVMTL_G2_V_028780_BLEND_SRC1_COLOR_GFX11            13u /* dual-source: fail closed */
#define NVMTL_G2_V_028780_BLEND_INV_SRC1_COLOR_GFX11        14u /* dual-source: fail closed */
#define NVMTL_G2_V_028780_BLEND_SRC1_ALPHA_GFX11            15u /* dual-source: fail closed */
#define NVMTL_G2_V_028780_BLEND_INV_SRC1_ALPHA_GFX11        16u /* dual-source: fail closed */
#define NVMTL_G2_V_028780_BLEND_CONSTANT_ALPHA_GFX11        17u
#define NVMTL_G2_V_028780_BLEND_ONE_MINUS_CONSTANT_ALPHA_GFX11 18u

/* GFX11 CB_BLENDn_CONTROL COMB_FCN (amdgfxregs.h:12776-12780). */
#define NVMTL_G2_V_028780_COMB_DST_PLUS_SRC                  0u
#define NVMTL_G2_V_028780_COMB_SRC_MINUS_DST                 1u
#define NVMTL_G2_V_028780_COMB_MIN_DST_SRC                   2u
#define NVMTL_G2_V_028780_COMB_MAX_DST_SRC                   3u
#define NVMTL_G2_V_028780_COMB_DST_MINUS_SRC                 4u

/* GFX11 SX_MRTn_BLEND_OPT blend-optimization encodings (amdgfxregs.h:12702-12722, radv_pipeline_graphics.h). */
#define NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_NONE_IGNORE_ALL   0u
#define NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE   1u
#define NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_C1_IGNORE_C0      2u
#define NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_C0_IGNORE_C1      3u
#define NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_A1_IGNORE_A0      4u
#define NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1      5u
#define NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_NONE_IGNORE_A0    6u
#define NVMTL_G2_V_028760_BLEND_OPT_PRESERVE_NONE_IGNORE_NONE  7u
#define NVMTL_G2_V_028760_OPT_COMB_NONE                       0u
#define NVMTL_G2_V_028760_OPT_COMB_ADD                        1u
#define NVMTL_G2_V_028760_OPT_COMB_SUBTRACT                   2u
#define NVMTL_G2_V_028760_OPT_COMB_MIN                        3u
#define NVMTL_G2_V_028760_OPT_COMB_MAX                        4u
#define NVMTL_G2_V_028760_OPT_COMB_REVSUBTRACT                5u
#define NVMTL_G2_V_028760_OPT_COMB_BLEND_DISABLED             6u

/* Metal MTLBlendOperation / MTLBlendFactor raw values (numeric parity with <Metal/MTLRenderPipeline.h>). */
#define NVMTL_G2_MTL_BLEND_OP_ADD              0u
#define NVMTL_G2_MTL_BLEND_OP_SUBTRACT         1u
#define NVMTL_G2_MTL_BLEND_OP_REVERSE_SUBTRACT 2u
#define NVMTL_G2_MTL_BLEND_OP_MIN              3u
#define NVMTL_G2_MTL_BLEND_OP_MAX              4u

#define NVMTL_G2_MTL_BLEND_ZERO                         0u
#define NVMTL_G2_MTL_BLEND_ONE                          1u
#define NVMTL_G2_MTL_BLEND_SOURCE_COLOR                 2u
#define NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_COLOR       3u
#define NVMTL_G2_MTL_BLEND_SOURCE_ALPHA                 4u
#define NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA       5u
#define NVMTL_G2_MTL_BLEND_DESTINATION_COLOR            6u
#define NVMTL_G2_MTL_BLEND_ONE_MINUS_DESTINATION_COLOR  7u
#define NVMTL_G2_MTL_BLEND_DESTINATION_ALPHA            8u
#define NVMTL_G2_MTL_BLEND_ONE_MINUS_DESTINATION_ALPHA  9u
#define NVMTL_G2_MTL_BLEND_SOURCE_ALPHA_SATURATE       10u
#define NVMTL_G2_MTL_BLEND_BLEND_COLOR                 11u
#define NVMTL_G2_MTL_BLEND_ONE_MINUS_BLEND_COLOR       12u
#define NVMTL_G2_MTL_BLEND_BLEND_ALPHA                 13u
#define NVMTL_G2_MTL_BLEND_ONE_MINUS_BLEND_ALPHA       14u
#define NVMTL_G2_MTL_BLEND_SOURCE1_COLOR               15u /* dual-source: fail closed */
#define NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE1_COLOR     16u
#define NVMTL_G2_MTL_BLEND_SOURCE1_ALPHA               17u
#define NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE1_ALPHA     18u

/* PA_CL_VTE_CNTL (R_028818, amdgfxregs.h:13310-13340) */
#define NVMTL_G2_S_028818_VPORT_X_SCALE_ENA(x)       (((uint32_t)(x) & 0x1u) << 0)
#define NVMTL_G2_S_028818_VPORT_X_OFFSET_ENA(x)      (((uint32_t)(x) & 0x1u) << 1)
#define NVMTL_G2_S_028818_VPORT_Y_SCALE_ENA(x)       (((uint32_t)(x) & 0x1u) << 2)
#define NVMTL_G2_S_028818_VPORT_Y_OFFSET_ENA(x)      (((uint32_t)(x) & 0x1u) << 3)
#define NVMTL_G2_S_028818_VPORT_Z_SCALE_ENA(x)       (((uint32_t)(x) & 0x1u) << 4)
#define NVMTL_G2_S_028818_VPORT_Z_OFFSET_ENA(x)      (((uint32_t)(x) & 0x1u) << 5)
#define NVMTL_G2_S_028818_VTX_W0_FMT(x)              (((uint32_t)(x) & 0x1u) << 10)
#define NVMTL_G2_PA_CL_VTE_CNTL_3D_DEFAULT           0x0000043Fu

/* MRT CB_COLORi register offsets (GFX11: 0x3C stride for main regs, 0x04 stride for EXT/ATTRIB2/ATTRIB3) */
#define NVMTL_G2_CB_COLOR_STRIDE                     0x3Cu
#define NVMTL_G2_CB_COLOR_BASE(i)                    (NVMTL_R_028C60_CB_COLOR0_BASE + ((uint32_t)(i) * 0x3Cu))
#define NVMTL_G2_CB_COLOR_VIEW(i)                    (NVMTL_R_028C6C_CB_COLOR0_VIEW + ((uint32_t)(i) * 0x3Cu))
#define NVMTL_G2_CB_COLOR_INFO(i)                    (NVMTL_R_028C70_CB_COLOR0_INFO + ((uint32_t)(i) * 0x3Cu))
#define NVMTL_G2_CB_COLOR_ATTRIB(i)                  (NVMTL_R_028C74_CB_COLOR0_ATTRIB + ((uint32_t)(i) * 0x3Cu))
#define NVMTL_G2_CB_COLOR_FDCC_CONTROL(i)            (NVMTL_R_028C78_CB_COLOR0_FDCC_CONTROL + ((uint32_t)(i) * 0x3Cu))
#define NVMTL_G2_CB_COLOR_DCC_BASE(i)                (NVMTL_R_028C94_CB_COLOR0_DCC_BASE + ((uint32_t)(i) * 0x3Cu))
#define NVMTL_G2_CB_COLOR_BASE_EXT(i)                (NVMTL_R_028E40_CB_COLOR0_BASE_EXT + ((uint32_t)(i) * 4u))
#define NVMTL_G2_CB_COLOR_DCC_BASE_EXT(i)            (NVMTL_R_028EA0_CB_COLOR0_DCC_BASE_EXT + ((uint32_t)(i) * 4u))
#define NVMTL_G2_CB_COLOR_ATTRIB2(i)                 (NVMTL_R_028EC0_CB_COLOR0_ATTRIB2 + ((uint32_t)(i) * 4u))
#define NVMTL_G2_CB_COLOR_ATTRIB3(i)                 (NVMTL_R_028EE0_CB_COLOR0_ATTRIB3 + ((uint32_t)(i) * 4u))
#define NVMTL_G2_CB_BLEND_CONTROL(i)                 (NVMTL_R_028780_CB_BLEND0_CONTROL + ((uint32_t)(i) * 4u))
#define NVMTL_G2_SX_MRT_BLEND_OPT(i)                 (NVMTL_R_028760_SX_MRT0_BLEND_OPT + ((uint32_t)(i) * 4u))

/* Additional CB_COLOR_INFO format / number encodings (amdgfxregs.h:15845-15885) */
#define NVMTL_G2_V_028C70_COLOR_8                    1u   /* R8 */
#define NVMTL_G2_V_028C70_COLOR_8_8                  3u   /* RG8 */
#define NVMTL_G2_V_028C70_COLOR_8_8_8_8              10u
#define NVMTL_G2_V_028C70_COLOR_16_16_16_16          12u
#define NVMTL_G2_V_028C70_COLOR_32_32_32_32          14u
#define NVMTL_G2_V_028C70_NUMBER_UNORM               0u
#define NVMTL_G2_V_028C70_NUMBER_SRGB                6u
#define NVMTL_G2_V_028C70_NUMBER_FLOAT               7u
#define NVMTL_G2_S_028C70_ROUND_MODE(x)              (((uint32_t)(x) & 0x1u) << 18)

/* SQ_BUF_RSRC_WORD1 / WORD3 bitfields for GFX11 128-bit V# VBO descriptors (amdgfxregs.h:5446-5890) */
#define NVMTL_G2_S_008F04_BASE_ADDRESS_HI(x)         (((uint32_t)(x) & 0xFFFFu) << 0)
#define NVMTL_G2_S_008F04_STRIDE(x)                  (((uint32_t)(x) & 0x3FFFu) << 16)
#define NVMTL_G2_S_008F04_SWIZZLE_ENABLE_GFX11(x)    (((uint32_t)(x) & 0x3u)    << 30)
#define NVMTL_G2_S_008F0C_DST_SEL_X(x)               (((uint32_t)(x) & 0x7u)    << 0)
#define NVMTL_G2_S_008F0C_DST_SEL_Y(x)               (((uint32_t)(x) & 0x7u)    << 3)
#define NVMTL_G2_S_008F0C_DST_SEL_Z(x)               (((uint32_t)(x) & 0x7u)    << 6)
#define NVMTL_G2_S_008F0C_DST_SEL_W(x)               (((uint32_t)(x) & 0x7u)    << 9)
#define NVMTL_G2_S_008F0C_FORMAT_GFX10(x)            (((uint32_t)(x) & 0x7Fu)   << 12)
#define NVMTL_G2_S_008F0C_INDEX_STRIDE(x)            (((uint32_t)(x) & 0x3u)    << 21)
#define NVMTL_G2_S_008F0C_OOB_SELECT(x)              (((uint32_t)(x) & 0x3u)    << 28)
#define NVMTL_G2_V_008F0C_OOB_STRUCTURED_WITH_OFFSET 0u
#define NVMTL_G2_V_008F0C_OOB_STRUCTURED             1u
#define NVMTL_G2_V_008F0C_OOB_DISABLED               2u
#define NVMTL_G2_V_008F0C_OOB_RAW                    3u

/* GFX11 V# formats verified against amdgfxregs.h:5533-5615 */
#define NVMTL_G2_V_008F0C_FMT_32_FLOAT               22u
#define NVMTL_G2_V_008F0C_FMT_16_16_FLOAT            29u
#define NVMTL_G2_V_008F0C_FMT_8_8_8_8_UNORM          42u
#define NVMTL_G2_V_008F0C_FMT_32_32_FLOAT            50u
#define NVMTL_G2_V_008F0C_FMT_16_16_16_16_FLOAT      57u
#define NVMTL_G2_V_008F0C_FMT_32_32_32_FLOAT         60u
#define NVMTL_G2_V_008F0C_FMT_32_32_32_32_FLOAT      63u
/* Wave 10 W10-NM1: MTLVertexDescriptor scalar/integer V# formats (same GFX10/11 format table). */
#define NVMTL_G2_V_008F0C_FMT_32_UINT                20u
#define NVMTL_G2_V_008F0C_FMT_32_SINT                21u
#define NVMTL_G2_V_008F0C_FMT_16_16_UINT             27u
#define NVMTL_G2_V_008F0C_FMT_8_8_8_8_UINT           46u
/* Wave 16 W16-NM2: expanded V# format codes (amdgfxregs.h V_008F0C_GFX11_FORMAT_*). */
#define NVMTL_G2_V_008F0C_FMT_8_UNORM                1u
#define NVMTL_G2_V_008F0C_FMT_16_UNORM               7u
#define NVMTL_G2_V_008F0C_FMT_16_SNORM               8u
#define NVMTL_G2_V_008F0C_FMT_16_UINT                11u
#define NVMTL_G2_V_008F0C_FMT_16_SINT                12u
#define NVMTL_G2_V_008F0C_FMT_16_FLOAT               13u
#define NVMTL_G2_V_008F0C_FMT_8_8_UNORM              14u
#define NVMTL_G2_V_008F0C_FMT_8_8_UINT               18u
#define NVMTL_G2_V_008F0C_FMT_16_16_UNORM            23u
#define NVMTL_G2_V_008F0C_FMT_16_16_SNORM            24u
#define NVMTL_G2_V_008F0C_FMT_16_16_SINT             28u
#define NVMTL_G2_V_008F0C_FMT_16_16_16_16_UNORM      51u
#define NVMTL_G2_V_008F0C_FMT_16_16_16_16_SNORM      52u
#define NVMTL_G2_V_008F0C_FMT_16_16_16_16_UINT       55u
#define NVMTL_G2_V_008F0C_FMT_16_16_16_16_SINT       56u
#define NVMTL_G2_V_008F0C_FMT_32_32_UINT             48u
#define NVMTL_G2_V_008F0C_FMT_32_32_SINT             49u
#define NVMTL_G2_V_008F0C_FMT_32_32_32_UINT          58u
#define NVMTL_G2_V_008F0C_FMT_32_32_32_SINT          59u
#define NVMTL_G2_V_008F0C_FMT_32_32_32_32_UINT       61u
#define NVMTL_G2_V_008F0C_FMT_32_32_32_32_SINT       62u

/* Additional DB/CB barrier event types (amdgfxregs.h:14262-14293) */
#define NVMTL_G2_V_028A90_VGT_FLUSH                  36u
#define NVMTL_G2_V_028A90_BOTTOM_OF_PIPE_TS          40u
#define NVMTL_G2_V_028A90_FLUSH_AND_INV_DB_DATA_TS   43u
#define NVMTL_G2_V_028A90_FLUSH_AND_INV_DB_META      44u
#define NVMTL_G2_V_028A90_CACHE_FLUSH_AND_INV_TS     20u /* GFX11 combined CB+DB+meta flush (ac_barrier.c:130-133) */

/* RELEASE_MEM word 2 (DATA_CTL) fields (amd_cp_packets_gfx11.h:1397-1432) */
#define NVMTL_G2_S_492_DST_SEL(x)                    (((uint32_t)(x) & 0x3u) << 16)
#define NVMTL_G2_S_492_INT_SEL(x)                    (((uint32_t)(x) & 0x7u) << 24)
#define NVMTL_G2_S_492_DATA_SEL(x)                   (((uint32_t)(x) & 0x7u) << 29)
#define NVMTL_G2_V_492_DATA_NONE                     0u
#define NVMTL_G2_V_492_DATA_64BIT                    2u

/* ACQUIRE_MEM GCR_CNTL extra bitfields */
#define NVMTL_G2_S_587_GLI_INV(x)                    (((uint32_t)(x) & 0x3u) << 0)
#define NVMTL_G2_V_587_GLI_ALL                       1u
#define NVMTL_G2_S_587_GLK_WB(x)                     (((uint32_t)(x) & 0x1u) << 6)

/* Scissor TL/BR helper */
#define NVMTL_G2_SCISSOR_TL(x, y) \
    (((uint32_t)(x) & 0xFFFFu) | (((uint32_t)(y) & 0x7FFFu) << 16) | (1u << 31))
#define NVMTL_G2_SCISSOR_BR(x, y) \
    (((uint32_t)(x) & 0xFFFFu) | (((uint32_t)(y) & 0xFFFFu) << 16))

/* GFX11 Depth swizzle mode constants (addrtypes.h:227-255).
 * gfx11addrlib Gfx11ZSwModeMask = (1 << ADDR_SW_64KB_Z_X) | (1 << ADDR_SW_256KB_Z_X);
 * GFX11 DB hardware does NOT support ADDR_SW_LINEAR (0) for Z/S. G2 supports single-sample
 * SW_64KB_Z_X (24) with 64 KiB-aligned Z and stencil base VAs. */
#define NVMTL_G2_ADDR_SW_LINEAR                      0u /* NOT valid for GFX11 DB Z/S */
#define NVMTL_G2_ADDR_SW_64KB_Z_X                    24u /* Required GFX11 tiled Z/S mode */
#define NVMTL_G2_DEPTH_BASE_ALIGN                    0x00010000u /* 64 KiB (64KB_Z_X) */

/* ---- Public Enums & Status Codes --------------------------------------------------------------------------------- */

typedef enum {
    NVMTL_G2_OK = 0,
    NVMTL_G2_ERR_ARG,
    NVMTL_G2_ERR_INELIGIBLE,
    NVMTL_G2_ERR_OVERFLOW,
    NVMTL_G2_ERR_VALIDATE,
} nvmtl_g2_status_t;

/* Fail-closed eligibility rejection bitmask (0 = eligible for native G2 3D execution). */
typedef enum {
    NVMTL_G2_REJECT_NONE                 = 0u,
    NVMTL_G2_REJECT_NULL_PASS            = (1u << 0),
    NVMTL_G2_REJECT_MSAA_UNSUPPORTED     = (1u << 1),  /* sample_count != 1 */
    NVMTL_G2_REJECT_MRT_COUNT            = (1u << 2),  /* color_target_count == 0 or > 4 (without depth-only) */
    NVMTL_G2_REJECT_COLOR_FORMAT         = (1u << 3),  /* unsupported CB pixel format */
    NVMTL_G2_REJECT_COLOR_GEOMETRY       = (1u << 4),  /* bad VA / align / pitch / dim / mismatched MRT dims */
    NVMTL_G2_REJECT_DEPTH_FORMAT         = (1u << 5),  /* unsupported DB format */
    NVMTL_G2_REJECT_DEPTH_GEOMETRY       = (1u << 6),  /* bad depth/stencil VA, alignment, or dim mismatch */
    NVMTL_G2_REJECT_DEPTH_STATE          = (1u << 7),  /* depth/stencil test enabled without attachment, or bad op */
    NVMTL_G2_REJECT_VIEWPORT_SCISSOR     = (1u << 8),  /* non-finite viewport or out-of-bounds scissor */
    NVMTL_G2_REJECT_UNSUPPORTED_STAGE    = (1u << 9),  /* tessellation / geometry / mesh / task shaders present */
    NVMTL_G2_REJECT_ATTR_RING            = (1u << 10), /* missing/invalid 64KiB-aligned high-window attr ring */
    NVMTL_G2_REJECT_SCRATCH              = (1u << 11), /* shader SCRATCH_EN=1 without valid scratch VA/waves */
    NVMTL_G2_REJECT_DRAW_LIST            = (1u << 12), /* 0 draws or > NVMTL_G2_MAX_DRAWS */
    NVMTL_G2_REJECT_SHADER_META          = (1u << 13), /* null/misaligned ISA VA, non-Wave32, bad PS col_format */
    NVMTL_G2_REJECT_VBO_DESC             = (1u << 14), /* invalid VBO VA, count > 8, stride > 16383, zero size */
    NVMTL_G2_REJECT_IBO_DESC             = (1u << 15), /* invalid index type, null/misaligned IBO VA, 0 index count */
    NVMTL_G2_REJECT_BLEND_OR_RASTER      = (1u << 16), /* invalid blend/cull/winding/primitive topology */
    NVMTL_G2_REJECT_FENCE_VA             = (1u << 17), /* invalid/misaligned optional 64-bit fence VA */
    NVMTL_G2_REJECT_TEXTURE_DESC         = (1u << 18), /* invalid fragment texture/sampler binding or Set-0 table */
    NVMTL_G2_REJECT_RESOLVE              = (1u << 19), /* invalid MSAA resolve target/format/dims/VA */
    NVMTL_G2_REJECT_CLEAR                = (1u << 20), /* invalid clear action/clear value/unsupported clear target */
} nvmtl_g2_reject_bit_t;

typedef enum {
    NVMTL_G2_COLOR_FMT_NONE = 0,
    NVMTL_G2_COLOR_FMT_RGBA8_UNORM = 1,
    NVMTL_G2_COLOR_FMT_BGRA8_UNORM = 2,
    NVMTL_G2_COLOR_FMT_RGBA8_SRGB  = 3,
    NVMTL_G2_COLOR_FMT_RGBA16_FLOAT = 4,
    NVMTL_G2_COLOR_FMT_RGBA32_FLOAT = 5,
    /* Wave 14 W14-NM1: real-app format parity. */
    NVMTL_G2_COLOR_FMT_BGRA8_SRGB  = 6,
    NVMTL_G2_COLOR_FMT_R8_UNORM    = 7,
    NVMTL_G2_COLOR_FMT_RG8_UNORM   = 8,
} nvmtl_g2_color_format_t;

typedef enum {
    NVMTL_G2_DEPTH_FMT_NONE  = 0,
    NVMTL_G2_DEPTH_FMT_D32F  = 1, /* V_028040_Z_32_FLOAT, stencil disabled */
    NVMTL_G2_DEPTH_FMT_D24S8 = 2, /* V_028040_Z_24 + V_028044_STENCIL_8 (separate GFX11 stencil plane) */
    NVMTL_G2_DEPTH_FMT_D32F_S8 = 3, /* V_028040_Z_32_FLOAT + V_028044_STENCIL_8 */
    NVMTL_G2_DEPTH_FMT_D16   = 4, /* V_028040_Z_16 (MTLPixelFormatDepth16Unorm), stencil disabled */
} nvmtl_g2_depth_format_t;

/* Compare ops match GFX11 DB_DEPTH_CONTROL V_028800_FRAG_* encodings verbatim (0..7). */
typedef enum {
    NVMTL_G2_CMP_NEVER    = 0u,
    NVMTL_G2_CMP_LESS     = 1u,
    NVMTL_G2_CMP_EQUAL    = 2u,
    NVMTL_G2_CMP_LEQUAL   = 3u,
    NVMTL_G2_CMP_GREATER  = 4u,
    NVMTL_G2_CMP_NOTEQUAL = 5u,
    NVMTL_G2_CMP_GEQUAL   = 6u,
    NVMTL_G2_CMP_ALWAYS   = 7u,
} nvmtl_g2_compare_op_t;

/* Stencil ops match GFX11 DB_STENCIL_CONTROL V_02842C_STENCIL_* encodings verbatim. */
typedef enum {
    NVMTL_G2_STENCIL_OP_KEEP          = 0u,
    NVMTL_G2_STENCIL_OP_ZERO          = 1u,
    NVMTL_G2_STENCIL_OP_REPLACE       = 3u, /* V_02842C_STENCIL_REPLACE_TEST */
    NVMTL_G2_STENCIL_OP_INCR_CLAMP    = 5u, /* V_02842C_STENCIL_ADD_CLAMP */
    NVMTL_G2_STENCIL_OP_DECR_CLAMP    = 6u, /* V_02842C_STENCIL_SUB_CLAMP */
    NVMTL_G2_STENCIL_OP_INVERT        = 7u,
    NVMTL_G2_STENCIL_OP_INCR_WRAP     = 8u, /* V_02842C_STENCIL_ADD_WRAP */
    NVMTL_G2_STENCIL_OP_DECR_WRAP     = 9u, /* V_02842C_STENCIL_SUB_WRAP */
} nvmtl_g2_stencil_op_t;

typedef enum {
    NVMTL_G2_CULL_NONE  = 0u,
    NVMTL_G2_CULL_FRONT = 1u,
    NVMTL_G2_CULL_BACK  = 2u,
} nvmtl_g2_cull_mode_t;

typedef enum {
    NVMTL_G2_FRONT_FACE_CCW = 0u, /* PA_SU_SC_MODE_CNTL.FACE = 0 */
    NVMTL_G2_FRONT_FACE_CW  = 1u, /* PA_SU_SC_MODE_CNTL.FACE = 1 */
} nvmtl_g2_front_face_t;

typedef enum {
    NVMTL_G2_INDEX_NONE   = 0u,
    NVMTL_G2_INDEX_UINT16 = 1u,
    NVMTL_G2_INDEX_UINT32 = 2u,
} nvmtl_g2_index_type_t;

typedef enum {
    NVMTL_G2_PRIM_TRILIST  = NVMTL_G2_V_008958_DI_PT_TRILIST,
    NVMTL_G2_PRIM_TRISTRIP = NVMTL_G2_V_008958_DI_PT_TRISTRIP,
    NVMTL_G2_PRIM_LINELIST = NVMTL_G2_V_008958_DI_PT_LINELIST,
    NVMTL_G2_PRIM_LINESTRIP = NVMTL_G2_V_008958_DI_PT_LINESTRIP,
    NVMTL_G2_PRIM_POINTLIST = NVMTL_G2_V_008958_DI_PT_POINTLIST,
} nvmtl_g2_prim_type_t;

typedef enum {
    NVMTL_G2_BLEND_OPAQUE           = 0u,
    NVMTL_G2_BLEND_PREMUL_SRCOVER   = 1u,
    NVMTL_G2_BLEND_SRC_ALPHA_OVER   = 2u,
    NVMTL_G2_BLEND_ADDITIVE         = 3u,
} nvmtl_g2_blend_mode_t;

/* Full Metal 1-source blend state (RGB and Alpha equations, blendingEnabled=0 -> direct write).
 * Factors/ops use the raw Metal enum values above; nvmtl_g2_encode_blend_state() translates them to
 * the exact GFX11 CB_BLENDn_CONTROL + SX_MRTn_BLEND_OPT pair (radv_translate_blend_equation). */
typedef struct {
    int      enabled;
    uint32_t src_rgb, dst_rgb, rgb_op;
    uint32_t src_alpha, dst_alpha, alpha_op;
} nvmtl_g2_blend_state_t;

typedef enum {
    NVMTL_G2_VBO_FMT_RAW_R32F       = 0u, /* Raw byte-addressed VBO (OOB_RAW, FMT_32_FLOAT) */
    NVMTL_G2_VBO_FMT_R32G32_FLOAT   = 1u, /* MTLVertexFormatFloat2 */
    NVMTL_G2_VBO_FMT_R32G32B32_FLOAT = 2u, /* MTLVertexFormatFloat3 */
    NVMTL_G2_VBO_FMT_R32G32B32A32_FLOAT = 3u, /* MTLVertexFormatFloat4 */
    NVMTL_G2_VBO_FMT_R8G8B8A8_UNORM = 4u, /* MTLVertexFormatUChar4Normalized */
    NVMTL_G2_VBO_FMT_R16G16_UINT    = 5u, /* MTLVertexFormatUShort2 */
    NVMTL_G2_VBO_FMT_R32_UINT       = 6u, /* MTLVertexFormatUInt */
    NVMTL_G2_VBO_FMT_R32_SINT       = 7u, /* MTLVertexFormatInt */
    NVMTL_G2_VBO_FMT_R8G8B8A8_UINT  = 8u, /* MTLVertexFormatUChar4 */
    /* Wave 16 W16-NM2: expanded GFX11 VGT / Mesa ac_vtx_format matrix (appended to preserve enum ABI). */
    NVMTL_G2_VBO_FMT_R32_FLOAT            = 9u,  /* Float */
    NVMTL_G2_VBO_FMT_R16G16_FLOAT         = 10u, /* Half2 */
    NVMTL_G2_VBO_FMT_R16G16B16_FLOAT      = 11u, /* Half3 */
    NVMTL_G2_VBO_FMT_R16G16B16A16_FLOAT   = 12u, /* Half4 */
    NVMTL_G2_VBO_FMT_R16G16_SINT          = 13u, /* Short2 */
    NVMTL_G2_VBO_FMT_R16G16B16_SINT       = 14u, /* Short3 */
    NVMTL_G2_VBO_FMT_R16G16B16A16_SINT    = 15u, /* Short4 */
    NVMTL_G2_VBO_FMT_R16G16_SNORM         = 16u, /* Short2Normalized */
    NVMTL_G2_VBO_FMT_R16G16B16_SNORM      = 17u, /* Short3Normalized */
    NVMTL_G2_VBO_FMT_R16G16B16A16_SNORM   = 18u, /* Short4Normalized */
    NVMTL_G2_VBO_FMT_R8G8_UINT            = 19u, /* UChar2 */
    NVMTL_G2_VBO_FMT_R8G8B8_UINT          = 20u, /* UChar3 (4-comp hw format, dst XYZ1) */
    NVMTL_G2_VBO_FMT_R8G8_UNORM           = 21u, /* UChar2Normalized */
    NVMTL_G2_VBO_FMT_R8G8B8_UNORM         = 22u, /* UChar3Normalized (4-comp hw format, dst XYZ1) */
    NVMTL_G2_VBO_FMT_R16G16_UNORM         = 23u, /* UShort2Normalized */
    NVMTL_G2_VBO_FMT_R16G16B16_UNORM      = 24u, /* UShort3Normalized */
    NVMTL_G2_VBO_FMT_R16G16B16A16_UNORM   = 25u, /* UShort4Normalized */
    NVMTL_G2_VBO_FMT_R16G16B16A16_UINT    = 26u, /* UShort4 */
    NVMTL_G2_VBO_FMT_R32G32_SINT          = 27u, /* Int2 */
    NVMTL_G2_VBO_FMT_R32G32B32_SINT       = 28u, /* Int3 */
    NVMTL_G2_VBO_FMT_R32G32B32A32_SINT    = 29u, /* Int4 */
    NVMTL_G2_VBO_FMT_R32G32_UINT          = 30u, /* UInt2 */
    NVMTL_G2_VBO_FMT_R32G32B32_UINT       = 31u, /* UInt3 */
    NVMTL_G2_VBO_FMT_R32G32B32A32_UINT    = 32u, /* UInt4 */
    NVMTL_G2_VBO_FMT_R16G16B16_UINT       = 33u, /* UShort3 (4-comp hw format, dst XYZ1) */
    NVMTL_G2_VBO_FMT_COUNT                = 34u,
} nvmtl_g2_vbo_format_t;

/* Wave 16 W16-NM2: decoded GFX11 V# format metadata (amdgfxregs.h GFX11_FORMAT_* + Mesa ac_vtx_format_info). */
typedef struct {
    uint32_t hw_format;   /* V_008F0C_GFX11_FORMAT_* (7-bit) */
    uint32_t dst_sel;     /* packed S_008F0C_DST_SEL_X|Y|Z|W */
    uint32_t elem_bytes;  /* 1..16: attribute element byte footprint in the vertex layout */
    int      is_raw;      /* 1 for RAW_R32F (byte-addressed OOB_RAW default) */
    int      is_float32;  /* 1 for single 32-bit float RAW_R32F / R32_FLOAT */
} nvmtl_g2_vbo_format_desc_t;

/* Vertex step function values mirror raw Metal MTLVertexStepFunction (PerVertex=1, PerInstance=2). */
typedef enum {
    NVMTL_G2_VSTEP_PER_VERTEX   = 1u,
    NVMTL_G2_VSTEP_PER_INSTANCE = 2u,
} nvmtl_g2_vertex_step_t;

/* ---- Core G2 Pass & Draw Descriptors ----------------------------------------------------------------------------- */

typedef struct {
    uint64_t                gpu_va;           /* 256B-aligned SW_LINEAR GPU VA */
    uint32_t                width;            /* 1..16384 */
    uint32_t                height;           /* 1..16384 */
    uint32_t                pitch_bytes;      /* >= width*bpp, 256B aligned */
    nvmtl_g2_color_format_t format;
    nvmtl_g2_blend_mode_t   blend;
    uint8_t                 write_mask;       /* 4-bit RGBA channel mask (0x1..0xF; 0 defaults to 0xF) */
    int                     has_blend_state;  /* Wave 15 W15-NM2: use full blend_state instead of legacy blend */
    nvmtl_g2_blend_state_t  blend_state;
    uint32_t                sample_count;     /* 1 or 4 (0 = inherit pass->sample_count) */
    /* Optional 4x -> 1x resolve target (RT0 only; populated when has_resolve != 0). */
    int                     has_resolve;
    uint64_t                resolve_gpu_va;   /* 256B-aligned 1x linear resolve target VA */
    uint32_t                resolve_width;
    uint32_t                resolve_height;
    uint32_t                resolve_pitch_bytes;
    nvmtl_g2_color_format_t resolve_format;
} nvmtl_g2_color_target_t;

typedef struct {
    nvmtl_g2_depth_format_t format;           /* NONE, D32F, D24S8, or D32F_S8 */
    uint64_t                z_gpu_va;         /* 64 KiB-aligned Z plane GPU VA (SW_64KB_Z_X) */
    uint64_t                stencil_gpu_va;   /* 64 KiB-aligned S8 plane GPU VA (SW_64KB_Z_X) */
    uint32_t                width;            /* Must match color targets */
    uint32_t                height;           /* Must match color targets */
    uint32_t                z_sw_mode;        /* Must be 24 (SW_64KB_Z_X); 0 (linear) rejected on GFX11 */
    uint32_t                s_sw_mode;        /* Must be 24 (SW_64KB_Z_X); 0 (linear) rejected on GFX11 */
    float                   clear_depth;      /* [0.0..1.0], programmed into DB_DEPTH_CLEAR (documented; host fill clears) */
    uint8_t                 clear_stencil;    /* Programmed into DB_STENCIL_CLEAR (documented; host fill clears) */
    int                     z_read_only;      /* DB_DEPTH_VIEW.Z_READ_ONLY */
    int                     stencil_read_only;/* DB_DEPTH_VIEW.STENCIL_READ_ONLY */
    uint32_t                sample_count;     /* 1 or 4 (0 = inherit pass->sample_count) */
} nvmtl_g2_depth_target_t;

typedef struct {
    nvmtl_g2_compare_op_t   compare_op;
    nvmtl_g2_stencil_op_t   fail_op;
    nvmtl_g2_stencil_op_t   depth_fail_op;
    nvmtl_g2_stencil_op_t   pass_op;
    uint8_t                 reference;
    uint8_t                 read_mask;
    uint8_t                 write_mask;
} nvmtl_g2_stencil_face_t;

typedef struct {
    int                     depth_test_enable;
    int                     depth_write_enable;
    nvmtl_g2_compare_op_t   depth_compare_op;
    int                     stencil_test_enable;
    int                     backface_stencil_enable;
    nvmtl_g2_stencil_face_t front_stencil;
    nvmtl_g2_stencil_face_t back_stencil;
    int                     depth_clamp_enable;
} nvmtl_g2_depth_stencil_state_t;

typedef struct {
    float    x;
    float    y;
    float    width;
    float    height;
    float    min_depth; /* Typically 0.0f */
    float    max_depth; /* Typically 1.0f */
} nvmtl_g2_viewport_t;

typedef struct {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} nvmtl_g2_scissor_t;

typedef struct {
    nvmtl_g2_cull_mode_t    cull_mode;
    nvmtl_g2_front_face_t   front_face;
    int                     provoking_vtx_last;
    int                     line_fill; /* 1 = MTLTriangleFillModeLines (PA_SU_SC_MODE_CNTL POLY_MODE) */
} nvmtl_g2_raster_state_t;

typedef struct {
    uint64_t              gpu_va;       /* 4B-aligned VBO GPU VA (already includes any buffer offset) */
    uint32_t              size_bytes;   /* Non-zero buffer byte size (or record count for structured) */
    uint32_t              stride_bytes; /* 0..16383 bytes per vertex */
    nvmtl_g2_vbo_format_t format;
    uint32_t              num_records;  /* Wave 10 W10-NM1: explicit V# WORD2 NUM_RECORDS (0 => size_bytes) */
} nvmtl_g2_vbo_binding_t;

/* Wave 10 W10-NM1: bounded MTLVertexDescriptor attribute/layout metadata. */
typedef struct {
    uint32_t                location;      /* Metal attribute index 0..31 */
    uint32_t                buffer_index;  /* Vertex buffer slot 0..NVMTL_G2_MAX_BUFFER_SLOTS-1 */
    uint32_t                offset_bytes;  /* Byte offset within the interleaved layout stride */
    nvmtl_g2_vbo_format_t   format;
    nvmtl_g2_vertex_step_t  step_function;
    uint32_t                step_rate;
} nvmtl_g2_vertex_attr_t;

typedef struct {
    uint32_t                buffer_index;
    uint32_t                stride_bytes;
    nvmtl_g2_vertex_step_t  step_function;
    uint32_t                step_rate;
} nvmtl_g2_vertex_layout_t;

/* Wave 10 W10-NM1: full per-draw dynamic state snapshot (multi-pipeline/state switching). */
typedef struct {
    nvmtl_g2_viewport_t             viewport;
    int                             has_scissor;
    nvmtl_g2_scissor_t              scissor;
    nvmtl_g2_raster_state_t         raster;
    nvmtl_g2_depth_stencil_state_t  depth_stencil;
    nvmtl_g2_blend_mode_t           blend[NVMTL_G2_MAX_COLOR_TARGETS];
    uint8_t                         write_mask[NVMTL_G2_MAX_COLOR_TARGETS]; /* GFX11 RGBA mask (R=1,G=2,B=4,A=8) */
    /* Wave 15 W15-NM2: full per-target blend state + dynamic CB_BLEND_RED..ALPHA color. */
    int                             has_blend_state[NVMTL_G2_MAX_COLOR_TARGETS];
    nvmtl_g2_blend_state_t          blend_state[NVMTL_G2_MAX_COLOR_TARGETS];
    int                             has_blend_color;
    float                           blend_color[4];
} nvmtl_g2_draw_state_t;

typedef struct {
    uint64_t                isa_va;             /* 256B-aligned Wave32 NGG-VS ISA VA */
    uint32_t                wave_size;          /* Must be 32 */
    uint32_t                rsrc1;              /* SPI_SHADER_PGM_RSRC1_GS */
    uint32_t                rsrc2;              /* SPI_SHADER_PGM_RSRC2_GS */
    uint32_t                rsrc3;              /* SPI_SHADER_PGM_RSRC3_GS */
    uint32_t                rsrc4;              /* SPI_SHADER_PGM_RSRC4_GS */
    uint32_t                vs_param_exports;   /* 0..32 varyings exported to attribute ring */
    uint32_t                pa_cl_vs_out_cntl;  /* Wave 17B: compiled PA_CL_VS_OUT_CNTL (USE_VTX_POINT_SIZE) */
    uint32_t                spi_shader_pos_format; /* Wave 18A: compiled SPI_SHADER_POS_FORMAT (POS0/POS1 exports) */
    uint64_t                ubo_va;             /* Optional VS BDA in USER_DATA_GS_0..1 (buffer 0 / legacy) */
    uint32_t                user_sgpr_count;    /* 0..16 */
    /* Wave 10 W10-NM1: multi-buffer BDAs (buffer_vas[0..n_buffers-1]) + optional vertex-input table BDA. */
    uint32_t                n_buffers;          /* 0..NVMTL_G2_MAX_BUFFER_SLOTS (0 => legacy ubo_va) */
    uint64_t                buffer_vas[NVMTL_G2_MAX_BUFFER_SLOTS];
    uint64_t                vin_table_va;       /* Optional 32x16B vertex-input table BDA (USER_DATA_GS) */
} nvmtl_g2_vs_desc_t;

typedef struct {
    uint64_t                isa_va;             /* 256B-aligned Wave32 PS ISA VA */
    uint32_t                wave_size;          /* Must be 32 */
    uint32_t                rsrc1;              /* SPI_SHADER_PGM_RSRC1_PS */
    uint32_t                rsrc2;              /* SPI_SHADER_PGM_RSRC2_PS */
    uint32_t                rsrc3;              /* SPI_SHADER_PGM_RSRC3_PS */
    uint32_t                rsrc4;              /* SPI_SHADER_PGM_RSRC4_PS */
    uint32_t                spi_ps_input_ena;   /* Non-zero on GFX11 (e.g. PERSP_CENTER_ENA=0x2) */
    uint32_t                spi_ps_input_addr;  /* Must match ena */
    uint32_t                num_interp;         /* 0..32 interpolated varying inputs */
    uint32_t                spi_shader_col_format; /* Per-MRT nibble (bits [3:0]=MRT0 .. [15:12]=MRT3) */
    uint32_t                cb_shader_mask;     /* Per-MRT 4-bit mask (0xF for MRT0, 0xFF for MRT0..1, 0xFFFF for MRT0..3) */
    uint32_t                db_shader_control;  /* 0 -> default EARLY_Z_THEN_LATE_Z (0x10) */
    uint32_t                spi_baryc_cntl;     /* SPI_BARYC_CNTL (e.g. 0x00020000 POS_FLOAT_LOCATION=SAMPLE) */
    uint32_t                n_ps_input_cntl;    /* 0..16 */
    uint32_t                ps_input_cntl[NVMTL_G2_MAX_PS_INPUT_CNTL];
    uint64_t                ubo_va;             /* Optional split PS UBO BDA (written to USER_DATA_PS_0..1) */
    uint32_t                user_sgpr_count;    /* 0..16 */
    int                     has_discard;        /* Sets DB_SHADER_CONTROL.KILL_ENABLE */
    int                     exports_depth;      /* Sets DB_SHADER_CONTROL.Z_EXPORT_ENABLE + SPI_SHADER_Z_FORMAT */
    /* Wave 10 W10-NM1: multi-buffer BDAs (buffer_vas[0..n_buffers-1]). */
    uint32_t                n_buffers;          /* 0..NVMTL_G2_MAX_BUFFER_SLOTS (0 => legacy ubo_va) */
    uint64_t                buffer_vas[NVMTL_G2_MAX_BUFFER_SLOTS];
} nvmtl_g2_ps_desc_t;

typedef struct {
    nvmtl_g2_vs_desc_t      vs;
    nvmtl_g2_ps_desc_t      ps;
    nvmtl_g2_prim_type_t    prim_type;

    /* VBO descriptor table (up to 8 V# descriptors; optional table VA passed to VS user SGPRs). */
    uint32_t                vbo_count;
    nvmtl_g2_vbo_binding_t  vbos[NVMTL_G2_MAX_VBOS];
    uint64_t                vbo_table_va;       /* Optional GPU VA where V# descriptors reside (if vbo_count > 1) */

    /* Indexed vs non-indexed draw parameters */
    nvmtl_g2_index_type_t   index_type;         /* NONE -> DRAW_INDEX_AUTO; UINT16/UINT32 -> DRAW_INDEX_2 */
    uint64_t                ibo_va;             /* 2B (UINT16) or 4B (UINT32) aligned GPU VA */
    uint32_t                ibo_max_indices;    /* Allocated indices from ibo_va onward (for HW OOB clamping) */
    uint32_t                vertex_or_index_count;
    int32_t                 base_vertex;        /* Emitted to GE_INDX_OFFSET (R_030928) + VS user SGPR */
    uint32_t                instance_count;     /* >= 1 */
    uint32_t                first_instance;     /* Emitted to VGT_INSTANCE_BASE_ID (R_030968) */

    /* Wave 10 W10-NM1: optional per-draw dynamic state (has_draw_state==0 => inherit pass-level state). */
    int                     has_draw_state;
    nvmtl_g2_draw_state_t   state;

    /* Wave 10 W10-NM1: optional MTLVertexDescriptor ([[stage_in]]) metadata for this draw. */
    int                     has_vertex_descriptor;
    uint32_t                vertex_attr_count;
    nvmtl_g2_vertex_attr_t  vertex_attrs[NVMTL_G2_MAX_VERTEX_ATTRS];
    uint32_t                vertex_layout_count;
    nvmtl_g2_vertex_layout_t vertex_layouts[NVMTL_G2_MAX_BUFFER_SLOTS];

    /* Wave 10 W10-NM1: per-draw PS texture-table flag (Set-0 BDA placed after PS buffer BDAs). */
    int                     ps_uses_textures;

    /* Wave 18B W18B-NM1 (Item 272): per-draw PS Set-0 descriptor table VA override.
     * Zero-initialized defaults preserve pass-level behavior for all existing callers:
     *   ps_desc_table_va == 0    => inherit pass->set0_table_va.
     *   ps_desc_table_va != 0    => 64B-aligned high-window per-draw PS Set-0 table VA.
     *   ps_desc_table_dirty == 1 => force a SET_SH_REG re-emit of the PS descriptor-table
     *                               SGPR pair (SPI_SHADER_USER_DATA_PS_0 + off) before this draw. */
    uint64_t                ps_desc_table_va;
    uint32_t                ps_desc_table_dirty;
} nvmtl_g2_draw_t;

/* Wave 18B W18B-NM1 (Item 272): shared interface contract marker for per-draw PS Set-0 tables. */
#define NVMTL_G2_DRAW_HAS_PS_DESC_TABLE 1

typedef struct {
    /* Attachments */
    uint32_t                        color_target_count; /* 1..4 (or 0 if depth-only pass) */
    nvmtl_g2_color_target_t         color_targets[NVMTL_G2_MAX_COLOR_TARGETS];
    nvmtl_g2_depth_target_t         depth_target;

    /* Pipeline fixed-function state */
    uint32_t                        sample_count;       /* Must be 1 (MSAA > 1 rejected fail-closed) */
    nvmtl_g2_viewport_t             viewport;
    int                             has_scissor;        /* 0 = full target, 1 = use scissor */
    nvmtl_g2_scissor_t              scissor;
    nvmtl_g2_raster_state_t         raster;
    nvmtl_g2_depth_stencil_state_t  depth_stencil;
    /* Wave 15 W15-NM2: dynamic blend constants (CB_BLEND_RED..ALPHA); 0 when has_blend_color == 0. */
    int                             has_blend_color;
    float                           blend_color[4];

    /* Unsupported stage flags (non-zero -> fail-closed rejection) */
    int                             has_tessellation;
    int                             has_geometry_shader;
    int                             has_mesh_shader;

    /* GFX11 Attribute Ring (required whenever any draw exports varyings, or always recommended) */
    uint64_t                        attr_ring_va;       /* 64 KiB aligned high-window VA (0xFFFF8000_xxxx) */
    uint32_t                        attr_ring_bytes;    /* 64 KiB..16 MiB, multiple of 64 KiB */

    /* GFX11 Graphics Scratch Ring (SPI_TMPRING_SIZE + SPI_GFX_SCRATCH_BASE_LO/HI) */
    uint64_t                        scratch_va;         /* 256B aligned GPU VA (0 if no scratch needed) */
    uint32_t                        scratch_waves;      /* Per-SE wave count (0..4095) */
    uint32_t                        scratch_bytes_per_wave; /* Multiple of 256B on GFX11 */

    /* Optional separate non-PWS 64-bit EOP fence write RELEASE_MEM (after PWS flush + ACQUIRE) */
    uint64_t                        fence_va;           /* 8B aligned GPU VA (0 = PWS-only EOP) */
    uint64_t                        fence_seq;

    /* Wave 7C / P10-3b: optional fragment texture/sampler Set-0 descriptor table.
     * The PS USER_DATA_PS carries `set0_table_va` (64B-aligned high-window VMID-B Set-0 slot holding
     * n_frag_textures T# entries followed by n_frag_samplers S# entries, 32B per table slot).
     * Wave 17 W17-NM2: up to 8 T# + 8 S# (16 slots / 512B) in one table. */
    uint32_t                        n_frag_textures;    /* 0..NVMTL_G2_MAX_FRAG_TEXTURES */
    uint32_t                        n_frag_samplers;    /* 0..NVMTL_G2_MAX_FRAG_SAMPLERS */
    uint64_t                        set0_table_va;      /* 64B-aligned VMID-B Set-0 T#/S# table VA */

    /* Wave 14 W14-NM1: internal 4x MSAA resolve continuation pass marker. The runtime sets this on the
     * second pass of a 4x -> 1x resolve; it relaxes only the app-shader shape checks that the internal
     * fullscreen resolve VS/PS legitimately need (0-buffer NGG-VS with one exported varying + 4-texture PS). */
    int                             is_resolve_pass;

    /* Draw list */
    uint32_t                        draw_count;         /* 1..NVMTL_G2_MAX_DRAWS */
    const nvmtl_g2_draw_t          *draws;
} nvmtl_g2_pass_desc_t;

typedef struct {
    int      eligible;        /* 1 if reject_mask == 0, 0 otherwise */
    uint32_t reject_mask;     /* Bitmask of nvmtl_g2_reject_bit_t */
    int      needs_attr_ring; /* 1 if any draw has vs_param_exports > 0 */
    int      needs_depth;     /* 1 if depth_target.format != NONE */
    int      needs_stencil;   /* 1 if depth_target is D24S8 or D32F_S8 */
    int      needs_scratch;   /* 1 if scratch_bytes_per_wave > 0 or any shader has SCRATCH_EN */
    int      needs_msaa;      /* 1 if sample_count == 4 */
    int      needs_resolve;   /* 1 if RT0 has a 4x -> 1x resolve target */
    uint32_t sample_count;    /* 1 or 4 */
    uint32_t active_mrt_mask; /* Bit i set for each active CB_COLORi */
} nvmtl_g2_eligibility_t;

typedef struct {
    uint32_t    packet_count;
    uint32_t    context_reg_writes;
    uint32_t    sh_reg_writes;
    uint32_t    uconfig_reg_writes;
    uint32_t    draw_auto_count;
    uint32_t    draw_indexed_count;
    uint32_t    attr_ring_base_val;
    uint32_t    attr_ring_size_val;
    uint32_t    cb_target_mask_val;
    uint32_t    cb_shader_mask_val;
    uint32_t    db_z_info_val;
    uint32_t    db_stencil_info_val;
    uint32_t    db_depth_control_val;
    uint32_t    pa_su_sc_mode_cntl_val;
    uint32_t    spi_tmpring_size_val;
    uint32_t    last_vgt_index_type;
    uint32_t    cb_base_mask;         /* Bit i set when non-zero CB_COLORi_BASE seen */
    int         saw_context_control;
    int         saw_vrs_override_1x1;
    int         saw_ge_vrs_rate_1x1;
    int         saw_sample_locs_reset;
    int         saw_msaa_1x_state;
    int         saw_msaa_4x;
    uint32_t    sample_count;
    int         saw_attr_ring_base;
    int         saw_attr_ring_size;
    int         saw_spi_tmpring_size;
    int         saw_vgt_index_type;
    int         saw_vgt_flush;
    int         saw_eop_release;
    int         saw_eop_acquire;
    int         saw_eop_fence_write;
    int         saw_db_flush_ts;      /* CACHE_FLUSH_AND_INV_TS or FLUSH_AND_INV_DB_DATA_TS */
    int         saw_spi_baryc_cntl;
    uint32_t    spi_baryc_cntl_val;
    int         saw_spi_ps_input;
    uint32_t    last_ps_input_ena;
    uint32_t    last_ps_input_addr;
    int         saw_ge_pc_alloc;
    uint32_t    ge_pc_alloc_val;
    int         saw_eop_after_last_draw;
    int         saw_acq_after_last_draw;
    int         saw_fence_after_last_draw;
    uint32_t    draw_packet_count;
    uint32_t    pipeline_switch_count; /* Wave 10 W10-NM1: PGM_LO_ES/PS changed after a draw */
    uint32_t    state_delta_count;     /* Wave 10 W10-NM1: dynamic state register packets after a draw */
    uint32_t    first_bad_dw;
    const char *error_reason;
} nvmtl_g2_validate_info_t;

/* ---- Software 3D Depth-Tested MRT Golden Reference Types --------------------------------------------------------- */

typedef struct {
    float pos[4];     /* Clip-space (x, y, z, w) — w=1 for already-projected NDC */
    float color0[4];  /* Linear RGBA output for MRT0 (albedo / primary color) */
    float color1[4];  /* Linear RGBA output for MRT1 (normal / auxiliary / emission) */
} nvmtl_g2_sw_vertex_t;

typedef struct {
    const nvmtl_g2_sw_vertex_t *vertices;
    uint32_t                    vertex_count;
    const uint16_t             *indices_u16;  /* Optional 16-bit index buffer */
    const uint32_t             *indices_u32;  /* Optional 32-bit index buffer */
    uint32_t                    index_count;  /* Used when indices_u16 or indices_u32 != NULL */
    int32_t                     base_vertex;
} nvmtl_g2_sw_mesh_t;

typedef struct {
    uint32_t                       width;
    uint32_t                       height;
    nvmtl_g2_raster_state_t        raster;
    nvmtl_g2_depth_stencil_state_t depth_stencil;
    nvmtl_g2_blend_mode_t          blend_rt0;
    nvmtl_g2_blend_mode_t          blend_rt1;
    int                            has_scissor;
    nvmtl_g2_scissor_t             scissor;
    uint32_t                       mesh_count;
    const nvmtl_g2_sw_mesh_t      *meshes;
} nvmtl_g2_sw_scene_t;

/* ---- Public API -------------------------------------------------------------------------------------------------- */

const char *nvmtl_g2_status_name(nvmtl_g2_status_t st);

/* Return bytes-per-pixel for a supported G2 color format (4, 8, or 16), or 0 if invalid. */
uint32_t nvmtl_g2_color_format_bpp(nvmtl_g2_color_format_t fmt);

/* Wave 15 W15-NM2: translate a full Metal 1-source blend state into the exact GFX11
 * CB_BLENDn_CONTROL and SX_MRTn_BLEND_OPT register values (radv_translate_blend_equation).
 * Dual-source factors (Source1Color/Alpha 15..18) and out-of-range ops/factors fail closed
 * (NVMTL_G2_ERR_ARG) without touching the outputs. */
nvmtl_g2_status_t nvmtl_g2_encode_blend_state(const nvmtl_g2_blend_state_t *bs,
                                              uint32_t *out_cb_blend, uint32_t *out_sx_opt);

/* Decode a G2 vertex-buffer format into its GFX11 V# format code, DST_SEL swizzle, and element byte size.
 * Returns 1 if supported, 0 otherwise (out untouched on refusal). */
int nvmtl_g2_vbo_format_info(nvmtl_g2_vbo_format_t fmt, nvmtl_g2_vbo_format_desc_t *out);

/* Build a GFX11 128-bit V# buffer descriptor (SQ_BUF_RSRC_WORD0..3) for a vertex buffer binding. */
nvmtl_g2_status_t nvmtl_g2_build_vbo_vdesc(const nvmtl_g2_vbo_binding_t *vbo, uint32_t out_vdesc[4]);

/* Build a GFX11 128-bit SPI attribute-ring V# descriptor matching ac_build_attr_ring_descriptor(GFX11). */
nvmtl_g2_status_t nvmtl_g2_build_attr_ring_vdesc(uint64_t attr_ring_va, uint32_t attr_ring_bytes,
                                                 uint32_t num_params, uint32_t out_vdesc[4]);

/* Fail-closed eligibility gate for a G2 3D render pass. */
nvmtl_g2_eligibility_t nvmtl_g2_classify_pass(const nvmtl_g2_pass_desc_t *pass);

/* Emit a complete self-contained GFX11 IP_GFX 3D render pass IB (atomic rollback on error).
 * Runs nvmtl_g2_classify_pass() first and refuses any ineligible pass with zero IB dwords written. */
nvmtl_g2_status_t nvmtl_g2_emit_pass(nvmtl_gfx11_ib *ib, const nvmtl_g2_pass_desc_t *pass,
                                     nvmtl_g2_eligibility_t *elig_out);

/* Wave 14 W14-NM1: continuation-aware emitter. When emit_context_control == 0 the cold-state preamble
 * omits PKT3_CONTEXT_CONTROL so a resolve continuation pass can follow the main pass inside one IB. */
nvmtl_g2_status_t nvmtl_g2_emit_pass_ex(nvmtl_gfx11_ib *ib, const nvmtl_g2_pass_desc_t *pass,
                                        nvmtl_g2_eligibility_t *elig_out,
                                        int emit_context_control);

/* Strict fail-closed GFX11 IP_GFX CP packet-walk validator for G2 3D IBs.
 * Checks packet framing, non-compute, non-legacy-VS, 1x1 VRS & sample-loc reset before first draw,
 * GFX11 SPI_PS_INPUT_ENA/ADDR invariants (PERSP/LINEAR/STIPPLE required; POS_W requires PERSP),
 * non-zero 48-bit SPI_ATTRIBUTE_RING_BASE when VS exports > 0, CB_TARGET_MASK/CB_SHADER_MASK parity,
 * valid DB_Z_INFO/DB_STENCIL_INFO (format, ITERATE_256=1, SW_MODE!=0 linear) when active,
 * VGT_INDEX_TYPE preceding PKT3_DRAW_INDEX_2, RELEASE_MEM never merged PWS_ENABLE=1 with
 * DATA_SEL!=0, and post-draw VGT_FLUSH + PWS flush RELEASE_MEM + PWS ACQUIRE_MEM followed by
 * separate non-PWS 64-bit EOP fence RELEASE_MEM when required. */
nvmtl_g2_status_t nvmtl_g2_validate_ib(const uint32_t *ib, size_t ndw,
                                       int require_fence,
                                       nvmtl_g2_validate_info_t *info_out);

/* Wave 14 W14-NM1: continuation-aware validator. require_context_control == 0 admits a resolve
 * continuation slice that starts after the main pass's CONTEXT_CONTROL. */
nvmtl_g2_status_t nvmtl_g2_validate_ib_ex(const uint32_t *ib, size_t ndw,
                                          int require_fence, int require_context_control,
                                          nvmtl_g2_validate_info_t *info_out);

/* Wave 15 W15-NM1 (Item 262): strict same-CommandBuffer G2 multi-pass unified-IB validator.
 * Splits the concatenated G2 pass IB at each PKT3_CONTEXT_CONTROL pass preamble and re-validates
 * every pass segment through nvmtl_g2_validate_ib_ex() (1x-only CB_COLORi_ATTRIB.NUM_FRAGMENTS==0 /
 * PA_SC_AA_CONFIG != 4x invariant on every pass, VRS/sample-loc reset, split PWS/fence RELEASE_MEM).
 * Wave 18B W18B-NM1 (Item 272): each G2 pass segment may be preceded by 0..NVMTL_G2_MAX_CLEAR_PREFIXES_PER_PASS
 * G0 color-clear prefix segments (MTLLoadActionClear on MRT0..3); each clear-prefix segment is validated
 * strictly with nvmtl_pm4_gfx11_render_validate_ib() and only G2 pass segments count against
 * expected_passes. Every pass segment must begin with PKT3_CONTEXT_CONTROL at offset 0 of its own
 * segment, an inter-pass barrier (PWS ACQUIRE_MEM with GLV/GL1/GL2 invalidation + DB_DEPTH_CONTROL=0
 * cold reset after the pass's last draw) must precede each consecutive pass, exactly `expected_passes`
 * G2 passes must be present, and the single separate 64-bit EOP fence (if expect_fence) only at the CB
 * tail after the final draw. Returns NVMTL_G2_OK valid, NVMTL_G2_ERR_VALIDATE invalid with
 * info_out->error_reason populated. */
#define NVMTL_G2_MAX_MULTIPASS_PASSES 16u
/* Wave 18B W18B-NM1 (Item 272): maximum G0 color-clear prefix segments preceding one G2 pass (MRT0..3). */
#define NVMTL_G2_MAX_CLEAR_PREFIXES_PER_PASS 4u
typedef struct {
    uint32_t    pass_count;
    uint32_t    clear_prefix_count;    /* G0 color-clear prefix segments validated before G2 passes */
    uint32_t    draw_count;
    uint32_t    interpass_barrier_count;
    uint32_t    eop_fence_count;
    uint32_t    pws_release_count;
    uint32_t    pws_acquire_count;
    uint32_t    vrs_reset_count;
    uint32_t    db_reset_count;
    uint32_t    tail_nop_count;
    const char *error_reason;
} nvmtl_g2_multipass_validate_info;

nvmtl_g2_status_t nvmtl_g2_validate_multipass_ib(const uint32_t *ib, size_t ndw,
                                                 uint32_t expected_passes,
                                                 int expect_fence,
                                                 nvmtl_g2_multipass_validate_info *info_out);

/* Wave 14 W14-NM1: emit the GFX11 inter-pass barrier + cold-state isolation reset used between a
 * 4x MSAA main pass and its 1x resolve continuation pass (identical sequence to the multi-pass
 * coordinator: VGT_FLUSH + PWS CB/DB flush RELEASE_MEM + TCP/GL1/GL2/GLK/GLI invalidation ACQUIRE_MEM
 * + VRS/DB/CB/scissor/SPI_BARYC cold reset). Never merges PWS_ENABLE=1 with a 64-bit fence. */
nvmtl_g2_status_t nvmtl_g2_emit_interpass_barrier(nvmtl_gfx11_ib *ib, int flush_db,
                                                  uint32_t next_rt_width, uint32_t next_rt_height);

/* Deterministic CPU software 3D rasterizer with Z-buffer, stencil test, CW/CCW backface culling,
 * indexed/non-indexed meshes (with base_vertex), and simultaneous 2-RT MRT RGBA8 output.
 * Buffers:
 *   - rt0_rgba8: width * height * 4 bytes (required)
 *   - rt1_rgba8: width * height * 4 bytes (optional; pass NULL for single-RT)
 *   - depth_f32: width * height floats    (optional; required if depth_test_enable or depth_write_enable)
 *   - stencil_u8: width * height bytes    (optional; required if stencil_test_enable) */
nvmtl_g2_status_t nvmtl_g2_sw_render_scene(const nvmtl_g2_sw_scene_t *scene,
                                           uint8_t *rt0_rgba8,
                                           uint8_t *rt1_rgba8,
                                           float *depth_f32,
                                           uint8_t *stencil_u8);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_RENDER_G2_H */
