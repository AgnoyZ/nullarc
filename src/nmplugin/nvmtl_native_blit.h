/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_blit.h - Item 187 (P8-2): Standalone Native Metal Blit, Texture
 * Copy & Mipmap Engine (MTLBlitCommandEncoder decoupled from Vulkan/RADV).
 *
 * Pure C11, zero Vulkan/RADV/ObjC/IOKit/Metal dependencies, zero dynamic
 * allocation, zero locks. This module is the GFX11 MEC (IP_COMPUTE) blit and
 * mipmap encoder backend:
 *
 *   - fillBuffer             (PKT3_DMA_DATA SRC_SEL=DATA for 4-byte aligned spans,
 *                             compute-fill descriptor/dispatch for unaligned spans)
 *   - copyFromBuffer:toBuffer: (chunked PKT3_DMA_DATA L2->L2 copy, overlap fail-closed)
 *   - copyFromBuffer:toTexture: / copyFromTexture:toBuffer:
 *       linear SW_MODE=0 and 64KiB tiled SW_MODE=24 descriptors, 2D and 2D-array,
 *       all mip levels, common color/float/depth/BC formats. Contiguous linear
 *       copies take a direct chunked PKT3_DMA_DATA row-fast-path; all other
 *       copies emit a 16-dword compute-blit descriptor + DISPATCH_DIRECT plan,
 *       bracketed by CS_PARTIAL_FLUSH + ACQUIRE_MEM (GCR_CNTL = 0xC381).
 *   - copyFromTexture:toTexture:
 *       format-class view compatibility (RGBA8/BGRA8/sRGB class), IOSurface
 *       multi-plane + backing aliasing / self-overlap hazard detection.
 *   - generateMipmapsForTexture:
 *       chained level k -> k+1 compute MIP_GEN dispatches with an exact
 *       CS_PARTIAL_FLUSH + ACQUIRE_MEM (0xC381) barrier after every pass
 *       (total barriers == passes == array_length * (mip_levels - 1)).
 *   - synchronizeResource / optimizeContentsForGPUAccess / optimizeContentsForCPUAccess
 *       cache-coherency barriers.
 *
 * In addition to the encoder, this header declares:
 *   - a strict GFX11 MEC PM4 packet-walk verifier (Type-3 headers, whitelisted
 *     opcodes only, forbidden GFX/PFP/invalid opcode rejection, DMA_DATA byte
 *     count cap and alignment rules, descriptor/sequence validation, exact
 *     mipmap barrier accounting), and
 *   - a pure-C11 CPU reference evaluator for synthetic offline bit-exact
 *     verification of fills, buffer copies, texture copies and NPOT/sRGB
 *     mipmap generation.
 *
 * FAIL-CLOSED CONTRACT:
 *   - Every operation validates all arguments and computes its exact IB dword
 *     count BEFORE writing a single dword. On any validation error, or when the
 *     caller's IB lacks capacity, ctx->ib_dwords is left untouched and no
 *     partial packet is emitted.
 *   - Once an IB capacity overflow occurs, ctx->overflow latches (sticky) and
 *     all subsequent emit calls fail closed with NVMTL_NBLIT_ERR_IB_OVERFLOW
 *     until nvmtl_nblit_init() or nvmtl_nblit_reset() is called.
 *   - Rejection telemetry buckets: NVMTL_NBLIT_ERR_OVERLAP increments
 *     rejected_overlap_hazards; NVMTL_NBLIT_ERR_FORMAT_MISMATCH increments
 *     rejected_format_mismatch; every other error (including IB capacity
 *     overflow) increments rejected_invalid_args.
 *
 * NAME COLLISION NOTE:
 *   The older Native Compute P3 module (nvmtl_pm4_gfx11_blit.h) already defines
 *   `nvmtl_native_blit_stats` / `nvmtl_native_blit_stats_reset`. This module
 *   intentionally uses the `nvmtl_native_blit_*` type namespace only for
 *   nvmtl_native_blit_ctx / descriptors / telemetry and the `nvmtl_nblit_*`
 *   function prefix so both headers can be included in the same translation
 *   unit without collisions.
 *
 * Offline foundation only: kKextBuild remains 36; zero live GPU submissions,
 * zero kernel/system/EFI/AuxKC edits.
 */
#ifndef NVMTL_NATIVE_BLIT_H
#define NVMTL_NATIVE_BLIT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- GFX11 MEC PM4 opcodes, headers, and register indices -------------------
 *
 * All hardcoded packet words match NullArc's hardware-validated GFX11 MEC
 * conventions (nvmtl_pm4_compute.h / nvmtl_pm4_gfx11_blit.h: PKT3 header is
 * (3 << 30) | ((op & 0xFF) << 8) | (((payload_dwords - 1) & 0x3FFF) << 16)).
 */

#define NVMTL_NBLIT_PKT3_TYPE3                  0x3u
#define NVMTL_NBLIT_PKT3_HEADER(op, payload_dwords) \
    ((NVMTL_NBLIT_PKT3_TYPE3 << 30) | \
     (((uint32_t)(op) & 0xFFu) << 8) | \
     ((((uint32_t)(payload_dwords) - 1u) & 0x3FFFu) << 16))
#define NVMTL_NBLIT_PKT3_SHADER_TYPE_BIT        0x2u

/* Whitelisted MEC blit opcodes. */
#define NVMTL_NBLIT_PKT3_OP_NOP                 0x10u
#define NVMTL_NBLIT_PKT3_OP_DISPATCH_DIRECT     0x15u
#define NVMTL_NBLIT_PKT3_OP_EVENT_WRITE         0x46u
#define NVMTL_NBLIT_PKT3_OP_DMA_DATA            0x50u
#define NVMTL_NBLIT_PKT3_OP_ACQUIRE_MEM         0x58u
#define NVMTL_NBLIT_PKT3_OP_SET_SH_REG          0x76u

/* Explicitly forbidden / non-MEC opcodes rejected by the strict verifier. */
#define NVMTL_NBLIT_PKT3_OP_SET_BASE            0x11u
#define NVMTL_NBLIT_PKT3_OP_DISPATCH_INDIRECT   0x16u
#define NVMTL_NBLIT_PKT3_OP_DRAW_INDEX_2        0x27u
#define NVMTL_NBLIT_PKT3_OP_CONTEXT_CONTROL     0x28u
#define NVMTL_NBLIT_PKT3_OP_DRAW_INDEX_AUTO     0x2Du
#define NVMTL_NBLIT_PKT3_OP_INDIRECT_BUFFER     0x3Fu
#define NVMTL_NBLIT_PKT3_OP_PFP_SYNC_ME         0x42u
#define NVMTL_NBLIT_PKT3_OP_RELEASE_MEM         0x49u
#define NVMTL_NBLIT_PKT3_OP_SET_CONTEXT_REG     0x69u
#define NVMTL_NBLIT_PKT3_OP_SET_UCONFIG_REG     0x79u
#define NVMTL_NBLIT_PKT3_OP_DMA_DATA_FILL_MULTI 0x9Au
#define NVMTL_NBLIT_PKT3_OP_SET_SH_REG_INDEX    0x9Bu

/* GFX11 compute SH register indices (R_00Bxxx - 0xB000) >> 2. */
#define NVMTL_NBLIT_SH_REG_COMPUTE_NUM_THREAD_X 0x207u
#define NVMTL_NBLIT_SH_REG_COMPUTE_NUM_THREAD_Y 0x208u
#define NVMTL_NBLIT_SH_REG_COMPUTE_NUM_THREAD_Z 0x209u
#define NVMTL_NBLIT_SH_REG_COMPUTE_USER_DATA_0  0x240u
#define NVMTL_NBLIT_COMPUTE_USER_DATA_DWORDS    16u

/* Fixed 8x8x1 compute-blit thread group. */
#define NVMTL_NBLIT_THREAD_GROUP_X              8u
#define NVMTL_NBLIT_THREAD_GROUP_Y              8u
#define NVMTL_NBLIT_THREAD_GROUP_Z              1u
#define NVMTL_NBLIT_THREAD_GROUP_MAX            1024u

/* PKT3_SET_SH_REG headers (payload = register index + values; shader-type bit set). */
#define NVMTL_NBLIT_PKT3_SET_SH_REG_SINGLE_HEADER \
    (NVMTL_NBLIT_PKT3_HEADER(NVMTL_NBLIT_PKT3_OP_SET_SH_REG, 2) | NVMTL_NBLIT_PKT3_SHADER_TYPE_BIT) /* 0xC0017602 */
#define NVMTL_NBLIT_PKT3_SET_SH_REG_NUM_THREAD_HEADER \
    (NVMTL_NBLIT_PKT3_HEADER(NVMTL_NBLIT_PKT3_OP_SET_SH_REG, 4) | NVMTL_NBLIT_PKT3_SHADER_TYPE_BIT) /* 0xC0037602 */
#define NVMTL_NBLIT_PKT3_SET_SH_REG_USER_DATA_HEADER \
    (NVMTL_NBLIT_PKT3_HEADER(NVMTL_NBLIT_PKT3_OP_SET_SH_REG, \
                             NVMTL_NBLIT_COMPUTE_USER_DATA_DWORDS + 1u) | \
     NVMTL_NBLIT_PKT3_SHADER_TYPE_BIT) /* 0xC0107602 */
#define NVMTL_NBLIT_SET_SH_REG_NUM_THREAD_DWORDS     5u
#define NVMTL_NBLIT_SET_SH_REG_USER_DATA_DWORDS      18u

/* PKT3_DISPATCH_DIRECT: PKT3(0x15, 4) | shader bit = 0xC0031502 (5 dwords total). */
#define NVMTL_NBLIT_PKT3_DISPATCH_DIRECT_HEADER \
    (NVMTL_NBLIT_PKT3_HEADER(NVMTL_NBLIT_PKT3_OP_DISPATCH_DIRECT, 4) | NVMTL_NBLIT_PKT3_SHADER_TYPE_BIT) /* 0xC0031502 */
#define NVMTL_NBLIT_DISPATCH_DIRECT_DWORDS      5u
#define NVMTL_NBLIT_INIT_COMPUTE_SHADER_EN      (1u << 0)
#define NVMTL_NBLIT_INIT_FORCE_START_AT_000     (1u << 2)
#define NVMTL_NBLIT_INIT_ORDER_MODE             (1u << 6)
#define NVMTL_NBLIT_INIT_CS_W32_EN              (1u << 15)
/* Wave32 compute interlock initiator: CS_EN | FORCE_START_AT_000 | ORDER_MODE | CS_W32_EN. */
#define NVMTL_NBLIT_DISPATCH_INITIATOR_COMPUTE  0x00008045u

/* Total dwords for one compute dispatch plan:
 *   SET_SH_REG NUM_THREAD (5) + SET_SH_REG USER_DATA_0..15 (18) + DISPATCH_DIRECT (5) = 28. */
#define NVMTL_NBLIT_COMPUTE_DISPATCH_DWORDS \
    (NVMTL_NBLIT_SET_SH_REG_NUM_THREAD_DWORDS + \
     NVMTL_NBLIT_SET_SH_REG_USER_DATA_DWORDS + \
     NVMTL_NBLIT_DISPATCH_DIRECT_DWORDS) /* 28 */

/* ---- PKT3_DMA_DATA (0x50) MEC layout (GFX11, gfx1103) ---------------------- */

#define NVMTL_NBLIT_PKT3_DMA_DATA_HEADER        0xC0055000u /* PKT3(0x50, 5, pred=0) */
#define NVMTL_NBLIT_DMA_DATA_PAYLOAD_DWORDS     6u
#define NVMTL_NBLIT_DMA_DATA_DWORDS             7u

#define NVMTL_NBLIT_DMA_W1_SRC_CACHE_POLICY_SHIFT 13u
#define NVMTL_NBLIT_DMA_W1_SRC_CACHE_POLICY_MASK  0x00006000u
#define NVMTL_NBLIT_DMA_W1_DST_SEL_SHIFT        20u
#define NVMTL_NBLIT_DMA_W1_DST_SEL_MASK         0x00300000u
#define NVMTL_NBLIT_DMA_W1_DST_CACHE_POLICY_SHIFT 25u
#define NVMTL_NBLIT_DMA_W1_DST_CACHE_POLICY_MASK  0x06000000u
#define NVMTL_NBLIT_DMA_W1_SRC_SEL_SHIFT        29u
#define NVMTL_NBLIT_DMA_W1_SRC_SEL_MASK         0x60000000u
#define NVMTL_NBLIT_DMA_W1_PFP_CP_SYNC_BIT      (1u << 31) /* reserved on MEC; must be 0 */

#define NVMTL_NBLIT_DMA_W1_MEC_VALID_MASK \
    (NVMTL_NBLIT_DMA_W1_SRC_CACHE_POLICY_MASK | \
     NVMTL_NBLIT_DMA_W1_DST_SEL_MASK | \
     NVMTL_NBLIT_DMA_W1_DST_CACHE_POLICY_MASK | \
     NVMTL_NBLIT_DMA_W1_SRC_SEL_MASK) /* 0x66306000 */

#define NVMTL_NBLIT_DMA_DST_SEL_ADDR_USING_L2   3u
#define NVMTL_NBLIT_DMA_SRC_SEL_DATA            2u
#define NVMTL_NBLIT_DMA_SRC_SEL_ADDR_USING_L2   3u

/* Pre-composed GFX11 MEC L2-coherent word 1 values (cache policies = LRU = 0). */
#define NVMTL_NBLIT_DMA_W1_MEC_COPY_L2          0x60300000u /* DST_SEL=3 (L2), SRC_SEL=3 (L2) */
#define NVMTL_NBLIT_DMA_W1_MEC_FILL_L2          0x40300000u /* DST_SEL=3 (L2), SRC_SEL=2 (DATA) */

#define NVMTL_NBLIT_DMA_W6_BYTE_COUNT_MASK      0x03FFFFFFu /* 26-bit hardware field [25:0] */
#define NVMTL_NBLIT_DMA_W6_SAS_BIT              (1u << 26)
#define NVMTL_NBLIT_DMA_W6_DAS_BIT              (1u << 27)
#define NVMTL_NBLIT_DMA_W6_SAIC_BIT             (1u << 28)
#define NVMTL_NBLIT_DMA_W6_DAIC_BIT             (1u << 29)
#define NVMTL_NBLIT_DMA_W6_RAW_WAIT_BIT         (1u << 30)
#define NVMTL_NBLIT_DMA_W6_DIS_WC_BIT           (1u << 31)
#define NVMTL_NBLIT_DMA_W6_ALLOWED_MASK \
    (NVMTL_NBLIT_DMA_W6_BYTE_COUNT_MASK | NVMTL_NBLIT_DMA_W6_RAW_WAIT_BIT) /* 0x43FFFFFF */
#define NVMTL_NBLIT_DMA_W6_FORBIDDEN_MASK \
    (NVMTL_NBLIT_DMA_W6_SAS_BIT | NVMTL_NBLIT_DMA_W6_DAS_BIT | \
     NVMTL_NBLIT_DMA_W6_SAIC_BIT | NVMTL_NBLIT_DMA_W6_DAIC_BIT | \
     NVMTL_NBLIT_DMA_W6_DIS_WC_BIT) /* 0xBC000000 */

/* GFX11 CP-DMA chunk cap (Mesa radv_cp_dma.c: 32767 & ~31 = 32736 bytes) and the
 * tighter radv transfer limit (1 << 21) - 4 = 2097148 bytes; 32736 satisfies all
 * limits (26-bit hardware mask 0x03FFFFFF as well). */
#define NVMTL_NBLIT_DMA_MAX_CHUNK_BYTES         32736u
#define NVMTL_NBLIT_DMA_TRANSFER_LIMIT_BYTES    ((1u << 21) - 4u) /* 2097148 */
#define NVMTL_NBLIT_DMA_FILL_ALIGN              4u

/* ---- EVENT_WRITE (CS_PARTIAL_FLUSH) + MEC ACQUIRE_MEM barriers ------------- */

#define NVMTL_NBLIT_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH 0xC0004600u /* PKT3(0x46, 0) */
#define NVMTL_NBLIT_EVENT_WRITE_CS_PARTIAL_FLUSH      0x00000407u /* EVENT_TYPE=7, INDEX=4 */
#define NVMTL_NBLIT_EVENT_WRITE_DWORDS                2u

#define NVMTL_NBLIT_PKT3_ACQUIRE_MEM_HEADER     0xC0065800u /* PKT3(0x58, 6) */
#define NVMTL_NBLIT_ACQUIRE_MEM_DWORDS          8u
#define NVMTL_NBLIT_MEC_ACQUIRE_COHER_SIZE      0xFFFFFFFFu
#define NVMTL_NBLIT_MEC_ACQUIRE_COHER_SIZE_HI   0x000000FFu /* 8-bit on MEC */
#define NVMTL_NBLIT_MEC_ACQUIRE_POLL_INTERVAL   0x0000000Au

#define NVMTL_NBLIT_GCR_GLI_INV_ALL             (1u << 0)
#define NVMTL_NBLIT_GCR_GLM_WB                  (1u << 4)
#define NVMTL_NBLIT_GCR_GLM_INV                 (1u << 5)
#define NVMTL_NBLIT_GCR_GLK_WB                  (1u << 6)
#define NVMTL_NBLIT_GCR_GLK_INV                 (1u << 7)
#define NVMTL_NBLIT_GCR_GLV_INV                 (1u << 8)
#define NVMTL_NBLIT_GCR_GL1_INV                 (1u << 9)
#define NVMTL_NBLIT_GCR_GL2_INV                 (1u << 14)
#define NVMTL_NBLIT_GCR_GL2_WB                  (1u << 15)
#define NVMTL_NBLIT_GCR_VALID_MASK              0x0007FFFFu

#define NVMTL_NBLIT_GCR_L0_L1_INV               0x00000380u
#define NVMTL_NBLIT_GCR_FULL_COMPUTE            0x0000C381u /* GLI|GLK|GLV|GL1|GL2_INV|GL2_WB */
#define NVMTL_NBLIT_GCR_FULL_WITH_GLM           0x0000C3B1u /* 0xC381 | GLM_WB | GLM_INV */

/* One barrier sequence: EVENT_WRITE(CS_PARTIAL_FLUSH) followed by ACQUIRE_MEM. */
#define NVMTL_NBLIT_BARRIER_PAIR_DWORDS \
    (NVMTL_NBLIT_EVENT_WRITE_DWORDS + NVMTL_NBLIT_ACQUIRE_MEM_DWORDS) /* 10 */

/* Proven 2-dword GFX11 IB tail terminator pair (legal only at the exact end). */
#define NVMTL_NBLIT_TAIL_NOP_WORD               0xFFFF1000u
#define NVMTL_NBLIT_TAIL_NOP_DWORDS             2u

/* ---- Texture / format constants ------------------------------------------- */

#define NVMTL_NBLIT_SW_MODE_LINEAR              0u
#define NVMTL_NBLIT_SW_MODE_64KB_Z_X            24u /* 64 KiB Z-X tiled (matches NVMTL_G2_ADDR_SW_64KB_Z_X) */

#define NVMTL_NBLIT_TEX_MAX_DIM                 16384u
#define NVMTL_NBLIT_TEX_MAX_MIP_LEVELS          16u
#define NVMTL_NBLIT_TEX_MAX_ARRAY_SLICES        8192u
#define NVMTL_NBLIT_TEX_LINEAR_ALIGN            256u
#define NVMTL_NBLIT_TEX_PITCH_ALIGN             256u
#define NVMTL_NBLIT_TEX_TILED_ALIGN             65536u /* 64 KiB */
#define NVMTL_NBLIT_IOSURFACE_ALIGN             64u
#define NVMTL_NBLIT_IOSURFACE_PITCH_ALIGN       64u
#define NVMTL_NBLIT_IOSURFACE_MAX_PLANES        4u

/* Bit 0 of nvmtl_native_blit_texture.flags: texture is an IOSurface plane. */
#define NVMTL_BLIT_TEX_IOSURFACE                (1u << 0)
#define NVMTL_NBLIT_TEX_FLAGS_VALID_MASK        NVMTL_BLIT_TEX_IOSURFACE

/* GFX11 IMG_DATA_FORMAT encodings (cross-checked against nvmtl_pm4_gfx11_tex.h). */
#define NVMTL_NBLIT_GFX11_FMT_8_UNORM           1u
#define NVMTL_NBLIT_GFX11_FMT_8_8_UNORM         14u
#define NVMTL_NBLIT_GFX11_FMT_32_UINT           20u
#define NVMTL_NBLIT_GFX11_FMT_32_FLOAT          22u
#define NVMTL_NBLIT_GFX11_FMT_8_8_8_8_UNORM     42u
#define NVMTL_NBLIT_GFX11_FMT_16_16_16_16_FLOAT 57u
#define NVMTL_NBLIT_GFX11_FMT_32_32_32_32_FLOAT 63u
#define NVMTL_NBLIT_GFX11_FMT_8_8_8_8_SRGB      66u
#define NVMTL_NBLIT_GFX11_FMT_BC1_UNORM         169u
#define NVMTL_NBLIT_GFX11_FMT_BC3_UNORM         173u
#define NVMTL_NBLIT_GFX11_FMT_BC7_UNORM         181u

/* ---- Status codes ---------------------------------------------------------- */

typedef enum {
    NVMTL_NBLIT_OK = 0,
    NVMTL_NBLIT_ERR_ARG,             /* NULL pointer, bad enum/dim/flags, zero GPU VA */
    NVMTL_NBLIT_ERR_ZERO_LENGTH,     /* zero copy / fill / rect extent */
    NVMTL_NBLIT_ERR_OOB,             /* range/slice/level/rect/backing size out of bounds */
    NVMTL_NBLIT_ERR_OVERFLOW,        /* uint64/uint32 arithmetic or descriptor field overflow */
    NVMTL_NBLIT_ERR_ALIGN,           /* VA or BC block alignment violation */
    NVMTL_NBLIT_ERR_PITCH,           /* bytesPerRow / bytesPerImage validation failure */
    NVMTL_NBLIT_ERR_OVERLAP,         /* overlapping src/dst ranges, self-overlap, or alias hazard */
    NVMTL_NBLIT_ERR_FORMAT,          /* invalid/unsupported pixel format */
    NVMTL_NBLIT_ERR_FORMAT_MISMATCH, /* texture-to-texture pixel format class incompatible */
    NVMTL_NBLIT_ERR_MIPMAP,          /* mip_levels <= 1 or exceeds geometry/hardware limit */
    NVMTL_NBLIT_ERR_SAMPLE_COUNT,    /* multisampled texture or mismatched sample counts */
    NVMTL_NBLIT_ERR_TYPE,            /* unsupported texture type / depth extent */
    NVMTL_NBLIT_ERR_IB_OVERFLOW,     /* caller IB capacity too small (atomic, sticky latch) */
    NVMTL_NBLIT_ERR_INVALID_IB,      /* PM4 verifier rejected malformed/forbidden IB */
    NVMTL_NBLIT_ERR_UNSUPPORTED_OP   /* not representable in the hardware-safe CP-DMA path */
} nvmtl_native_blit_status;

const char *nvmtl_nblit_status_name(nvmtl_native_blit_status status);

/* ---- Pixel formats, descriptors, and compatibility metadata ---------------- */

typedef enum {
    NVMTL_NBLIT_FMT_INVALID = 0,
    NVMTL_NBLIT_FMT_R8_UNORM,
    NVMTL_NBLIT_FMT_RG8_UNORM,
    NVMTL_NBLIT_FMT_RGBA8_UNORM,
    NVMTL_NBLIT_FMT_RGBA8_UNORM_SRGB,
    NVMTL_NBLIT_FMT_BGRA8_UNORM,
    NVMTL_NBLIT_FMT_BGRA8_UNORM_SRGB,
    NVMTL_NBLIT_FMT_RGBA16_FLOAT,
    NVMTL_NBLIT_FMT_RGBA32_FLOAT,
    NVMTL_NBLIT_FMT_R32_UINT,
    NVMTL_NBLIT_FMT_R32_FLOAT,
    NVMTL_NBLIT_FMT_D32_FLOAT,
    NVMTL_NBLIT_FMT_BC1_RGBA_UNORM,
    NVMTL_NBLIT_FMT_BC3_RGBA_UNORM,
    NVMTL_NBLIT_FMT_BC7_RGBA_UNORM,
    NVMTL_NBLIT_FMT_COUNT
} nvmtl_native_blit_format;

/* Copy-compatibility classes: identical class => view-compatible copy allowed. */
#define NVMTL_NBLIT_COPY_CLASS_NONE             0u
#define NVMTL_NBLIT_COPY_CLASS_RGBA8           1u /* RGBA8/BGRA8, linear/sRGB */
#define NVMTL_NBLIT_COPY_CLASS_R8              2u
#define NVMTL_NBLIT_COPY_CLASS_RG8             3u
#define NVMTL_NBLIT_COPY_CLASS_RGBA16F         4u
#define NVMTL_NBLIT_COPY_CLASS_RGBA32F         5u
#define NVMTL_NBLIT_COPY_CLASS_R32_UINT        6u
#define NVMTL_NBLIT_COPY_CLASS_R32_FLOAT       7u
#define NVMTL_NBLIT_COPY_CLASS_D32_FLOAT       8u
#define NVMTL_NBLIT_COPY_CLASS_BC1             9u
#define NVMTL_NBLIT_COPY_CLASS_BC3             10u
#define NVMTL_NBLIT_COPY_CLASS_BC7             11u

typedef struct {
    const char *name;
    uint32_t bytes_per_pixel;       /* 0 for block-compressed formats */
    uint32_t block_width;           /* 1 (uncompressed) or 4 (BC) */
    uint32_t block_height;          /* 1 (uncompressed) or 4 (BC) */
    uint32_t bytes_per_block;       /* bytes per pixel for uncompressed, 8/16 for BC */
    uint8_t  bytes_per_pixel_or_block; /* 1,2,4,8,16 */
    uint8_t  is_compressed;
    uint8_t  is_srgb;
    uint8_t  is_depth_stencil;
    uint8_t  is_integer;
    uint8_t  is_float;
    uint8_t  mipmap_eligible;       /* color-renderable/filterable for generateMipmaps */
    uint8_t  copy_class;            /* NVMTL_NBLIT_COPY_CLASS_* */
    uint16_t gfx11_img_format;      /* GFX11 IMG_DATA_FORMAT / shader data format code */
    uint8_t  gfx11_bc_swizzle;      /* 0 = XYZW, 4 = ZYXW (BGRA8) */
    uint8_t  is_bgra;               /* BGRA8 component order in memory */
} nvmtl_native_blit_format_info;

/* Returns NULL for invalid/out-of-range format IDs. */
const nvmtl_native_blit_format_info *nvmtl_nblit_format_info(nvmtl_native_blit_format format);

/* 1 iff both formats are valid and share a view-compatible copy class. */
int nvmtl_nblit_formats_copy_compatible(nvmtl_native_blit_format src,
                                        nvmtl_native_blit_format dst);

/* ---- Resource descriptors -------------------------------------------------- */

typedef struct {
    uint64_t gpu_va;      /* non-zero GPU VA of buffer base */
    uint64_t size_bytes;  /* total size in bytes (>= 1) */
} nvmtl_native_blit_buffer;

typedef enum {
    NVMTL_NBLIT_TEX_TYPE_INVALID = 0,
    NVMTL_NBLIT_TEX_TYPE_2D = 1,
    NVMTL_NBLIT_TEX_TYPE_2D_ARRAY = 2,
    NVMTL_NBLIT_TEX_TYPE_CUBE = 3,    /* rejected fail-closed (unsupported) */
    NVMTL_NBLIT_TEX_TYPE_3D = 4,      /* rejected fail-closed (unsupported) */
    NVMTL_NBLIT_TEX_TYPE_2D_MS = 5    /* rejected fail-closed (ERR_SAMPLE_COUNT) */
} nvmtl_native_blit_texture_type;

typedef struct {
    uint64_t gpu_va;           /* backing base VA (align: 256B linear, 64KiB tiled, 64B IOSurface) */
    uint64_t size_bytes;       /* backing allocation size in bytes */
    uint32_t width;            /* base mip width 1..16384 */
    uint32_t height;           /* base mip height 1..16384 */
    uint32_t depth;            /* must be 1 for 2D / 2D_ARRAY */
    uint32_t array_length;     /* 1 for 2D; 1..8192 for 2D_ARRAY */
    uint32_t mip_levels;       /* 1..min(16, floor(log2(max(w,h))) + 1) */
    uint32_t sample_count;     /* must be 1 */
    uint32_t sw_mode;          /* NVMTL_NBLIT_SW_MODE_LINEAR (0) or NVMTL_NBLIT_SW_MODE_64KB_Z_X (24) */
    uint32_t flags;            /* NVMTL_BLIT_TEX_IOSURFACE */
    uint32_t plane;            /* IOSurface plane index (0..3); 0 for non-IOSurface */
    uint32_t surface_id;       /* non-zero IOSurface identity for IOSurface textures */
    uint32_t bytes_per_row;    /* row pitch; 0 = canonical auto (forbidden for tiled/IOSurface) */
    uint32_t bytes_per_image;  /* slice stride; 0 = canonical auto (restricted for IOSurface/tiled) */
    nvmtl_native_blit_format format;
    nvmtl_native_blit_texture_type type;
} nvmtl_native_blit_texture;

/* Texture layout for one (slice, level) subresource. All offsets are relative to
 * texture base VA for *_offset fields, or absolute GPU VAs for gpu_va. */
typedef struct {
    uint32_t width;            /* level width  = max(1, width >> level) */
    uint32_t height;           /* level height = max(1, height >> level) */
    uint32_t block_width;      /* 1 or 4 */
    uint32_t block_height;     /* 1 or 4 */
    uint32_t bytes_per_block;  /* bytes per pixel or per BC block */
    uint32_t blocks_x;         /* ceil(width / block_width) */
    uint32_t blocks_y;         /* ceil(height / block_height) */
    uint32_t row_bytes;        /* blocks_x * bytes_per_block */
    uint32_t row_pitch;        /* stride between block rows in bytes */
    uint64_t level_offset;     /* byte offset of this level from texture base */
    uint64_t level_size;       /* row_pitch * blocks_y */
    uint64_t level_slot_size;  /* aligned slot size reserved for this level */
    uint64_t chain_size;       /* total bytes of all mip levels in one slice */
    uint64_t slice_stride;     /* byte stride between array slices */
    uint64_t slice_offset;     /* slice * slice_stride */
    uint64_t gpu_va;           /* tex->gpu_va + slice_offset + level_offset */
    uint64_t total_size;       /* slice_stride * array_length */
    uint32_t sw_mode;
    uint32_t is_tiled;
} nvmtl_native_blit_tex_layout;

/* Validate a texture descriptor and compute its layout for (slice, level).
 * Out-parameter is untouched on error. */
nvmtl_native_blit_status nvmtl_nblit_texture_layout_get(const nvmtl_native_blit_texture *tex,
                                                        uint32_t slice, uint32_t level,
                                                        nvmtl_native_blit_tex_layout *out_layout);

/* ---- Mipmap flags ---------------------------------------------------------- */

#define NVMTL_NBLIT_MIP_FLAG_NONE               0u
/* Force sRGB linearization for box filtering (valid only for sRGB formats). */
#define NVMTL_NBLIT_MIP_FLAG_SRGB_LINEAR        (1u << 0)
/* Disable sRGB linearization on sRGB formats (naive gamma-space average). */
#define NVMTL_NBLIT_MIP_FLAG_NO_SRGB_LINEAR     (1u << 1)
#define NVMTL_NBLIT_MIP_FLAGS_VALID_MASK \
    (NVMTL_NBLIT_MIP_FLAG_SRGB_LINEAR | NVMTL_NBLIT_MIP_FLAG_NO_SRGB_LINEAR)

/* ---- Structured telemetry -------------------------------------------------- */

typedef struct {
    uint64_t fill_ops;
    uint64_t buf_to_buf_ops;
    uint64_t buf_to_tex_ops;
    uint64_t tex_to_buf_ops;
    uint64_t tex_to_tex_ops;
    uint64_t mipmap_chains;
    uint64_t mipmap_levels_generated;
    uint64_t dma_chunks_emitted;
    uint64_t barriers_emitted;
    uint64_t sync_ops;
    uint64_t rejected_invalid_args;
    uint64_t rejected_overlap_hazards;
    uint64_t rejected_format_mismatch;
    uint64_t bytes_transferred_total;
} nvmtl_native_blit_telemetry;

/* ---- Encoder context ------------------------------------------------------- */

typedef struct {
    uint32_t *ib;                 /* caller-owned IB dword array */
    size_t    ib_capacity_dwords; /* capacity in dwords */
    size_t    ib_dwords;          /* committed dwords written so far */
    int       overflow;           /* sticky fail-closed latch after IB capacity overflow */
    nvmtl_native_blit_telemetry telemetry;
    /* Hardware-safe default: the encoder emits ONLY the verified CP-DMA envelope
     * (PKT3_DMA_DATA + EVENT_WRITE(CS_PARTIAL_FLUSH) + ACQUIRE_MEM(0xC381)). The
     * 16-dword compute-blit DISPATCH_DIRECT plan has no verified blit shader ISA
     * and no COMPUTE_PGM_LO/HI/RSRC/RESOURCE_LIMITS setup, so it is disabled by
     * default and fails closed with NVMTL_NBLIT_ERR_UNSUPPORTED_OP. Offline
     * planner/descriptor tests may opt in explicitly; no live caller sets this. */
    int       allow_unverified_compute_plan;
    /* Set by the bus when earlier packets already exist in the submitted IB: the
     * first PKT3_DMA_DATA chunk of this op carries RAW_WAIT (S_506) to serialize
     * against the preceding op's CP-DMA writes. */
    int       force_raw_wait_first_dma;
} nvmtl_native_blit_ctx;

/* Initialize/reset context. `ib` may be NULL only when ib_capacity_dwords == 0. */
nvmtl_native_blit_status nvmtl_nblit_init(nvmtl_native_blit_ctx *ctx,
                                          uint32_t *ib, size_t ib_capacity_dwords);
void nvmtl_nblit_reset(nvmtl_native_blit_ctx *ctx);
int nvmtl_nblit_get_telemetry(const nvmtl_native_blit_ctx *ctx,
                              nvmtl_native_blit_telemetry *out_telemetry);
size_t nvmtl_nblit_remaining_dwords(const nvmtl_native_blit_ctx *ctx);

/* Append the proven 2-dword 0xFFFF1000 GFX11 tail terminator pair. Atomic. */
nvmtl_native_blit_status nvmtl_nblit_emit_tail_nops(nvmtl_native_blit_ctx *ctx);

/* ---- Blit encoder operations (MTLBlitCommandEncoder) ----------------------- */

/* fillBuffer:range:value:
 *   Validates non-zero length, buffer bounds and uint64 overflow. 4-byte-aligned
 *   (dst_va, length) uses chunked PKT3_DMA_DATA fills + trailing barrier pair.
 *   Unaligned spans need a compute shader that does not exist and fail closed
 *   with NVMTL_NBLIT_ERR_UNSUPPORTED_OP in the default hardware-safe mode. */
nvmtl_native_blit_status nvmtl_nblit_fill_buffer(nvmtl_native_blit_ctx *ctx,
                                                 const nvmtl_native_blit_buffer *buf,
                                                 uint64_t offset, uint64_t length,
                                                 uint8_t value);

/* copyFromBuffer:toBuffer:offset: ...:
 *   Chunked PKT3_DMA_DATA copy (32736 bytes/chunk) + trailing barrier pair.
 *   Overlapping src/dst ranges (including same VA) fail closed with ERR_OVERLAP.
 *   Same-buffer disjoint copies set RAW_WAIT on the first chunk. */
nvmtl_native_blit_status nvmtl_nblit_copy_buffer(nvmtl_native_blit_ctx *ctx,
                                                 const nvmtl_native_blit_buffer *src_buf,
                                                 uint64_t src_offset,
                                                 const nvmtl_native_blit_buffer *dst_buf,
                                                 uint64_t dst_offset, uint64_t size);

/* copyFromBuffer:...toTexture:...: 2D / 2D-array, linear or SW_MODE=24 tiled.
 * Contiguous linear full-level copies take the direct chunked PKT3_DMA_DATA
 * fast-path; padded/sub-rect linear uncompressed copies emit row-wise
 * PKT3_DMA_DATA with pre/post CS_PARTIAL_FLUSH + ACQUIRE_MEM (0xC381) barriers.
 * Tiled/compressed/compute-only cases fail closed with
 * NVMTL_NBLIT_ERR_UNSUPPORTED_OP in the default hardware-safe mode. */
nvmtl_native_blit_status nvmtl_nblit_copy_buffer_to_texture(
    nvmtl_native_blit_ctx *ctx,
    const nvmtl_native_blit_buffer *src_buf,
    uint64_t src_offset,
    uint64_t src_bytes_per_row,
    uint64_t src_bytes_per_image,
    const nvmtl_native_blit_texture *dst_tex,
    uint32_t dst_slice, uint32_t dst_level,
    uint32_t dst_x, uint32_t dst_y, uint32_t dst_z,
    uint32_t width, uint32_t height, uint32_t depth);

/* copyFromTexture:...toBuffer:...: symmetric texture -> buffer copy. */
nvmtl_native_blit_status nvmtl_nblit_copy_texture_to_buffer(
    nvmtl_native_blit_ctx *ctx,
    const nvmtl_native_blit_texture *src_tex,
    uint32_t src_slice, uint32_t src_level,
    uint32_t src_x, uint32_t src_y, uint32_t src_z,
    uint32_t width, uint32_t height, uint32_t depth,
    const nvmtl_native_blit_buffer *dst_buf,
    uint64_t dst_offset,
    uint64_t dst_bytes_per_row,
    uint64_t dst_bytes_per_image);

/* copyFromTexture:...toTexture:...: format-class compatible texture copy
 * (RGBA8/BGRA8/sRGB class, or identical format), 2D / 2D-array, linear or
 * tiled, IOSurface multi-plane aware. Incompatible formats fail with
 * ERR_FORMAT_MISMATCH; mismatched/MSAA sample counts fail with
 * ERR_SAMPLE_COUNT; overlapping sub-rects or aliased backing regions fail
 * closed with ERR_OVERLAP. Identical-format linear copies emit row-wise
 * PKT3_DMA_DATA bracketed by pre/post barrier pairs; other valid copies fail
 * closed with NVMTL_NBLIT_ERR_UNSUPPORTED_OP unless the offline planner opt-in
 * is set. */
nvmtl_native_blit_status nvmtl_nblit_copy_texture_to_texture(
    nvmtl_native_blit_ctx *ctx,
    const nvmtl_native_blit_texture *src_tex,
    uint32_t src_slice, uint32_t src_level,
    uint32_t src_x, uint32_t src_y, uint32_t src_z,
    const nvmtl_native_blit_texture *dst_tex,
    uint32_t dst_slice, uint32_t dst_level,
    uint32_t dst_x, uint32_t dst_y, uint32_t dst_z,
    uint32_t width, uint32_t height, uint32_t depth);

/* generateMipmapsForTexture:
 *   Validates mip_levels <= 1 (ERR_MIPMAP), depth/stencil/compressed/integer
 *   formats (ERR_FORMAT) and MSAA (ERR_SAMPLE_COUNT). Downsampling needs a
 *   compute shader that does not exist, so the default hardware-safe mode
 *   fails closed with NVMTL_NBLIT_ERR_UNSUPPORTED_OP; the offline descriptor
 *   planner opt-in retains the chained MIP_GEN plan for tooling. */
nvmtl_native_blit_status nvmtl_nblit_generate_mipmaps(nvmtl_native_blit_ctx *ctx,
                                                      const nvmtl_native_blit_texture *tex,
                                                      uint32_t flags);

/* synchronizeResource: emits CS_PARTIAL_FLUSH + ACQUIRE_MEM (0xC381). */
nvmtl_native_blit_status nvmtl_nblit_synchronize_resource(nvmtl_native_blit_ctx *ctx,
                                                          const nvmtl_native_blit_buffer *buf);

/* optimizeContentsForGPUAccess: validates texture layout, emits ACQUIRE_MEM (0xC381). */
nvmtl_native_blit_status nvmtl_nblit_optimize_contents_for_gpu_access(
    nvmtl_native_blit_ctx *ctx, const nvmtl_native_blit_texture *tex);

/* optimizeContentsForCPUAccess: validates texture layout, emits
 * CS_PARTIAL_FLUSH + ACQUIRE_MEM (0xC3B1: GLM WB/INV + full L2/L1/L0 flush). */
nvmtl_native_blit_status nvmtl_nblit_optimize_contents_for_cpu_access(
    nvmtl_native_blit_ctx *ctx, const nvmtl_native_blit_texture *tex);

/* ---- Compute-blit 16-dword descriptor (USER_DATA_0..15) -------------------- */

#define NVMTL_NBLIT_DESC_MAGIC                  0xA7u
#define NVMTL_NBLIT_DESC_VERSION                1u
#define NVMTL_NBLIT_DESC_DWORDS                 16u

typedef enum {
    NVMTL_NBLIT_DESC_OP_NONE = 0,
    NVMTL_NBLIT_DESC_OP_FILL = 1,
    NVMTL_NBLIT_DESC_OP_BUF_TO_TEX = 2,
    NVMTL_NBLIT_DESC_OP_TEX_TO_BUF = 3,
    NVMTL_NBLIT_DESC_OP_TEX_TO_TEX = 4,
    NVMTL_NBLIT_DESC_OP_MIP_GEN = 5
} nvmtl_nblit_desc_op;

typedef struct {
    uint32_t magic;
    uint32_t version;
    nvmtl_nblit_desc_op op;
    uint32_t src_format;
    uint32_t dst_format;
    uint32_t width;         /* FILL: fill_length bits [31:0] */
    uint32_t height;        /* FILL: fill_length bits [63:32] */
    uint32_t depth;         /* MIP_GEN: array_length; copies: 1 */
    uint32_t mip_levels;
    uint32_t sample_count;
    uint32_t fill_value;    /* FILL only */
    uint32_t src_x, src_y;
    uint32_t dst_x, dst_y;
    uint32_t src_level, dst_level;
    uint32_t src_slice, dst_slice;
    uint32_t src_bytes_per_row, src_bytes_per_image;
    uint32_t dst_bytes_per_row, dst_bytes_per_image;
    uint64_t src_va, dst_va;
    uint64_t fill_length;   /* FILL only */
    uint32_t src_sw_mode, dst_sw_mode;
    uint32_t src_plane, dst_plane;
    uint32_t src_iosurface, dst_iosurface;
    uint32_t srgb_linear;
    uint32_t unaligned_fill;
} nvmtl_native_blit_desc;

/* Decode the 16 USER_DATA descriptor dwords. Validates magic/version/op. */
nvmtl_native_blit_status nvmtl_nblit_decode_desc(const uint32_t dwords[16],
                                                 nvmtl_native_blit_desc *out_desc);

/* ---- Strict PM4 IB verifier ------------------------------------------------- */

typedef struct {
    uint32_t total_packets;
    uint32_t nop_packets;
    uint32_t tail_nop_pairs;
    uint32_t dma_packets;
    uint32_t copy_dma_packets;
    uint32_t fill_dma_packets;
    uint32_t event_write_packets;
    uint32_t acquire_mem_packets;
    uint32_t c381_acquire_mem_packets;
    uint32_t c3b1_acquire_mem_packets;
    uint32_t set_sh_reg_packets;
    uint32_t dispatch_direct_packets;
    uint32_t compute_fill_dispatches;
    uint32_t compute_blit_dispatches; /* BUF_TO_TEX + TEX_TO_BUF + TEX_TO_TEX */
    uint32_t compute_buf_to_tex_dispatches;
    uint32_t compute_tex_to_buf_dispatches;
    uint32_t compute_tex_to_tex_dispatches;
    uint32_t mipmap_dispatches;
    uint32_t mipmap_barriers;         /* barrier pairs following MIP_GEN dispatches */
    uint32_t barrier_pairs;           /* CS_PARTIAL_FLUSH + ACQUIRE_MEM pairs */
    uint32_t standalone_acquire_mem;  /* ACQUIRE_MEM not preceded by CS_PARTIAL_FLUSH */
    uint32_t barriers_total;          /* barrier_pairs + standalone_acquire_mem */
    uint32_t mipmap_mip_levels;       /* mip_levels field of emitted MIP_GEN descriptors */
    uint32_t mipmap_array_length;     /* array_length field of emitted MIP_GEN descriptors */
    uint32_t mipmap_srgb_linear;      /* 1 if MIP_GEN descriptors set sRGB linearization */
    uint32_t mipmap_chains_verified;  /* number of complete MIP_GEN chains walked */
    uint32_t mipmap_chain_complete;   /* 1 if every slice/level pass was seen in order */
    uint64_t dma_bytes_total;
    uint64_t fill_dma_bytes_total;
    uint64_t copy_dma_bytes_total;
    int      saw_tail_nop_pair;
} nvmtl_native_blit_ib_verify_info;

/* Strict GFX11 MEC PM4 packet-walk verifier.
 * Whitelisted packets: tail NOP pair, PKT3_DMA_DATA, PKT3_EVENT_WRITE
 * (CS_PARTIAL_FLUSH), PKT3_ACQUIRE_MEM (MEC layout, GCR 0xC381/0xC3B1),
 * PKT3_SET_SH_REG (NUM_THREAD / USER_DATA_0..15), PKT3_DISPATCH_DIRECT.
 * Rejects Type-0/1/2 headers, predicate bit, truncated packets, forbidden
 * opcodes (SET_BASE, PFP_SYNC_ME, SET_CONTEXT_REG, DMA_DATA_FILL_MULTI, draw
 * opcodes, unknown opcodes), malformed DMA_DATA (MEC bit 31 CP_SYNC, reserved
 * bits, bad selectors, forbidden word 6 bits, byte_count 0 or >32736, unaligned
 * fill, overlapping copy), malformed ACQUIRE_MEM/EVENT_WRITE, out-of-order
 * compute triplets, missing pre/post compute barriers, and missing inter-level
 * mipmap barriers. */
nvmtl_native_blit_status nvmtl_nblit_verify_ib(const uint32_t *ib, size_t dwords,
                                               nvmtl_native_blit_ib_verify_info *out_info,
                                               size_t *bad_at);

/* Hardware-safe verifier used by the live bus: same packet walk as verify_ib, and
 * additionally rejects any compute-dispatch plan packet (SET_SH_REG / DISPATCH_DIRECT)
 * because no verified blit shader ISA exists. Returns NVMTL_NBLIT_ERR_UNSUPPORTED_OP
 * when compute packets are present, otherwise the verify_ib result. */
nvmtl_native_blit_status nvmtl_nblit_verify_ib_safe(const uint32_t *ib, size_t dwords,
                                                    nvmtl_native_blit_ib_verify_info *out_info,
                                                    size_t *bad_at);

/* Verify a pure generateMipmaps IB: expected dispatches and barrier pairs are
 * exactly array_length * (mip_levels - 1), descriptors match mip_levels and
 * array_length, and no DMA/other compute ops are present. */
nvmtl_native_blit_status nvmtl_nblit_verify_mipmap_chain(const uint32_t *ib, size_t dwords,
                                                         uint32_t mip_levels,
                                                         uint32_t array_length,
                                                         nvmtl_native_blit_ib_verify_info *out_info,
                                                         size_t *bad_at);

/* ---- Pure-C11 reference CPU evaluator (synthetic offline bit-exact tests) --- */

/* Reference storage for textures is caller-owned; offsets use the same layout
 * math as the encoder (nvmtl_nblit_texture_layout_get) relative to the backing
 * array base. For SW_MODE=24 tiled textures the reference operates on the
 * logical row-major slot layout (tile-aligned level offsets/pitches), while the
 * encoder emits the SW_MODE=24 descriptor for hardware tile addressing. */
nvmtl_native_blit_status nvmtl_nblit_ref_fill_buffer(uint8_t *buf, size_t buf_size,
                                                     uint64_t offset, uint64_t length,
                                                     uint8_t value);

nvmtl_native_blit_status nvmtl_nblit_ref_copy_buffer(uint8_t *dst, size_t dst_size,
                                                     uint64_t dst_offset,
                                                     const uint8_t *src, size_t src_size,
                                                     uint64_t src_offset, uint64_t length);

nvmtl_native_blit_status nvmtl_nblit_ref_copy_buffer_to_texture(
    const uint8_t *src, size_t src_size, uint64_t src_offset,
    uint64_t src_bytes_per_row, uint64_t src_bytes_per_image,
    const nvmtl_native_blit_texture *dst_tex, uint8_t *dst_tex_data, size_t dst_tex_data_size,
    uint32_t dst_slice, uint32_t dst_level,
    uint32_t dst_x, uint32_t dst_y, uint32_t dst_z,
    uint32_t width, uint32_t height, uint32_t depth);

nvmtl_native_blit_status nvmtl_nblit_ref_copy_texture_to_buffer(
    const nvmtl_native_blit_texture *src_tex, const uint8_t *src_tex_data, size_t src_tex_data_size,
    uint32_t src_slice, uint32_t src_level,
    uint32_t src_x, uint32_t src_y, uint32_t src_z,
    uint32_t width, uint32_t height, uint32_t depth,
    uint8_t *dst, size_t dst_size, uint64_t dst_offset,
    uint64_t dst_bytes_per_row, uint64_t dst_bytes_per_image);

nvmtl_native_blit_status nvmtl_nblit_ref_copy_texture_to_texture(
    const nvmtl_native_blit_texture *src_tex, const uint8_t *src_tex_data, size_t src_tex_data_size,
    uint32_t src_slice, uint32_t src_level,
    uint32_t src_x, uint32_t src_y, uint32_t src_z,
    const nvmtl_native_blit_texture *dst_tex, uint8_t *dst_tex_data, size_t dst_tex_data_size,
    uint32_t dst_slice, uint32_t dst_level,
    uint32_t dst_x, uint32_t dst_y, uint32_t dst_z,
    uint32_t width, uint32_t height, uint32_t depth);

nvmtl_native_blit_status nvmtl_nblit_ref_generate_mipmaps(
    const nvmtl_native_blit_texture *tex, uint8_t *tex_data, size_t tex_data_size,
    uint32_t flags);

/* Expose half-float conversion helpers for deterministic test verification. */
float nvmtl_nblit_half_to_float(uint16_t half_bits);
uint16_t nvmtl_nblit_float_to_half(float value);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_BLIT_H */
