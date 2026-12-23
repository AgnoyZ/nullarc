/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_pm4_gfx11_blit.h - Native Compute P3: Standalone GFX11 MEC (IP_COMPUTE) CP-DMA blit PM4 engine,
 * coherence planner, and strict CP packet-walk validator.
 *
 * Offline foundation (zero GPU submissions, zero kernel changes, kKextBuild=36). Every opcode, bitfield shift,
 * max transfer size, alignment requirement, and cache-coherency rule below was verified directly against the
 * project's Mesa GFX11 reference tree (mesa-min):
 *
 *   - PKT3_DMA_DATA opcode (0x50) and MEC word 1..6 layout:
 *       src/amd/common/sid.h:201
 *       src/amd/packets/pm4_it_opcodes_gfx11.h:48
 *       src/amd/packets/cp_pm4_table_data_gfx11.json (pm4_packets.mec.DMA_DATA)
 *       build/src/amd/common/amd_cp_packets_gfx11.h:3582-3646
 *       src/amd/vulkan/radv_cp_dma.c:49-103
 *   - PKT3_DMA_DATA_FILL_MULTI opcode (0x9A) and MEC layout (reference only; not emitted):
 *       src/amd/packets/pm4_it_opcodes_gfx11.h:70
 *       build/src/amd/common/amd_cp_packets_gfx11.h:3648-3675
 *   - GFX11 CP-DMA max transfer size per packet (32736 bytes = 32767 & ~31):
 *       src/amd/vulkan/radv_cp_dma.c:32,36-42
 *       src/gallium/drivers/radeonsi/si_cp_dma.c:24-32
 *     Note: although S_506_BYTE_COUNT is a 26-bit field (bits [25:0]), Mesa caps GFX11+ CP DMA at
 *     `32767 & ~(32 - 1) = 32736` bytes per packet (`cp_dma_max_byte_count`). We enforce this exact cap so a
 *     transfer never exceeds what GFX11 CP firmware / RADV validates.
 *   - MEC CP_SYNC rule (CRITICAL):
 *       src/amd/vulkan/radv_cp_dma.c:67-69   ("Sync flags. Only present for PFP/ME. MEC always sync.")
 *       src/gallium/drivers/radeonsi/si_cp_dma.c:58-60
 *       build/src/amd/common/amd_cp_packets_gfx11.h:3583-3611 (bit 31 is reserved66 on MEC!)
 *       src/amd/packets/cp_pm4_table_data_gfx11.json (mec.DMA_DATA word 2 bit 31 = reserved66)
 *     On GFX11 MEC (`IP_COMPUTE`), word 1 bit 31 (`S_501_CP_SYNC`) does NOT exist -- MEC always executes
 *     DMA_DATA synchronously and bit 31 is reserved! Setting bit 31 on a MEC packet is therefore forbidden (and
 *     rejected by the strict MEC validator). For back-to-back CP-DMA ops that may have a RAW dependency, word 6
 *     bit 30 (`S_506_RAW_WAIT`) IS valid on MEC (`radv_cp_dma.c:71-72`, `amd_cp_packets_gfx11.h:3638`).
 *   - L2 routing on GFX11 (`gfx1103` Phoenix):
 *       src/amd/common/ac_gpu_info.c:1234-1235 (`cp_dma_use_L2 = gfx_level >= GFX7 && gfx_level != GFX12`)
 *       src/amd/vulkan/radv_cp_dma.c:75-81,286-299,350-358
 *     On GFX11, CP-DMA copy uses `DST_SEL = V_501_DST_ADDR_USING_L2 (3)` and
 *     `SRC_SEL = V_501_SRC_ADDR_USING_L2 (3)`. CP-DMA fill uses `DST_SEL = V_501_DST_ADDR_USING_L2 (3)` and
 *     `SRC_SEL = V_501_DATA (2)` with the 32-bit replicated pattern in `SRC_ADDR_LO_OR_DATA` and `0` in
 *     `SRC_ADDR_HI`.
 *   - Alignment rules:
 *       Copy: GFX11 supports arbitrary byte-aligned src_va, dst_va, and byte size (no Carrizo/Stoney realign
 *             workaround needed: `radv_cp_dma.c:258`, `si_cp_dma.c:241`; `radv_meta_buffer.c:382-390`).
 *       Fill: GFX11 `PKT3_DMA_DATA` with `SRC_SEL = DATA` writes a 32-bit word (`src_lo`), so both `dst_va`
 *             and `size` MUST be 4-byte aligned (`radv_cp_dma.c:339`: `assert(va % 4 == 0 && size % 4 == 0)`,
 *             `radv_meta_buffer.c:270-271`, `si_cp_dma.c:150`). Unaligned fills fail closed with
 *             `NVMTL_BLIT_ERR_UNALIGNED` so the caller routes to RADV.
 *   - MEC Cache Coherence (`PKT3_EVENT_WRITE` + `PKT3_ACQUIRE_MEM`):
 *       src/amd/common/ac_barrier.c:81-122,289-301
 *       src/amd/common/ac_cmdbuf_cp.c:412-429 (`coher_size_hi = 0xFF` on MEC, `engine_flag = 0` on MEC)
 *       build/src/amd/common/amd_cp_packets_gfx11.h:3197-3215 (MEC ACQUIRE_MEM), 3677-3690 (MEC EVENT_WRITE)
 *       build/src/amd/common/amdgfxregs.h:1194-1250 (S_587_* GCR_CNTL bitfields)
 *     When a prior compute shader wrote a buffer and CP-DMA (via L2) reads/overwrites it:
 *       emit `EVENT_WRITE(CS_PARTIAL_FLUSH)` (drains CS waves so all stores reach L2) + `ACQUIRE_MEM`
 *       (GCR_CNTL invalidating GLK/GLV/GL1/GL2/GLM as configured).
 *     When CP-DMA (via L2) wrote a buffer and a subsequent compute shader will read it:
 *       emit `ACQUIRE_MEM` with GLK_INV | GLV_INV | GL1_INV (0x0380) or full compute GCR_CNTL (0xC381, the
 *       hardware-proven compute ring word from `nvmtl_pm4_compute.h`) so shader L0/L1 caches fetch the fresh
 *       L2 lines.
 *
 * Pure C11, zero dynamic allocation, zero locks, zero device/IOKit/Metal/Vulkan dependencies.
 */
#ifndef NVMTL_PM4_GFX11_BLIT_H
#define NVMTL_PM4_GFX11_BLIT_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_native_buf_coh.h"
#include "nvmtl_native_vmid.h"
#include "nvmtl_pm4_compute.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- GFX11 MEC PM4 Opcodes & Packet Constants (Mesa-verified) ------------------------------------------------ */

/* sid.h:201, pm4_it_opcodes_gfx11.h:48, amd_cp_packets_gfx11.h:3582 */
#define NVMTL_PKT3_OP_DMA_DATA                  0x50u
/* pm4_it_opcodes_gfx11.h:70, amd_cp_packets_gfx11.h:3648 (reference only; not emitted on MEC blit path) */
#define NVMTL_PKT3_OP_DMA_DATA_FILL_MULTI       0x9Au

/* PKT3(PKT3_DMA_DATA, 5, 0): 1 header dword + 6 payload dwords = 7 dwords total.
 * radv_cp_dma.c:85: `radeon_emit(PKT3(PKT3_DMA_DATA, 5, predicating));` */
#define NVMTL_GFX11_DMA_DATA_PAYLOAD_DWORDS     6u
#define NVMTL_GFX11_DMA_DATA_DWORDS             7u
#define NVMTL_PKT3_DMA_DATA_HEADER              NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_DMA_DATA, NVMTL_GFX11_DMA_DATA_PAYLOAD_DWORDS) /* 0xC0055000 */

/* MEC PKT3_DMA_DATA word 1 (dma_header) fields -- amd_cp_packets_gfx11.h:3583-3611 */
#define NVMTL_DMA_W1_SRC_CACHE_POLICY_SHIFT     13u
#define NVMTL_DMA_W1_SRC_CACHE_POLICY_MASK      0x00006000u
#define NVMTL_DMA_W1_DST_SEL_SHIFT              20u
#define NVMTL_DMA_W1_DST_SEL_MASK               0x00300000u
#define NVMTL_DMA_W1_DST_CACHE_POLICY_SHIFT     25u
#define NVMTL_DMA_W1_DST_CACHE_POLICY_MASK      0x06000000u
#define NVMTL_DMA_W1_SRC_SEL_SHIFT              29u
#define NVMTL_DMA_W1_SRC_SEL_MASK               0x60000000u
/* Bit 31 is S_501_CP_SYNC on PFP/ME (amd_cp_packets_gfx11.h:545), but RESERVED (reserved66) on MEC
 * (amd_cp_packets_gfx11.h:3583-3611, cp_pm4_table_data_gfx11.json, radv_cp_dma.c:67-69). */
#define NVMTL_DMA_W1_PFP_CP_SYNC_BIT            (1u << 31)
/* Bits allowed to be non-zero on GFX11 MEC word 1 (all other bits are reserved62..66 and must be 0). */
#define NVMTL_DMA_W1_MEC_VALID_MASK             (NVMTL_DMA_W1_SRC_CACHE_POLICY_MASK | \
                                                 NVMTL_DMA_W1_DST_SEL_MASK | \
                                                 NVMTL_DMA_W1_DST_CACHE_POLICY_MASK | \
                                                 NVMTL_DMA_W1_SRC_SEL_MASK)

/* Cache policy enum values (amd_cp_packets_gfx11.h:3587-3590, 3601-3604) */
#define NVMTL_DMA_CACHE_POLICY_LRU              0u
#define NVMTL_DMA_CACHE_POLICY_STREAM           1u
#define NVMTL_DMA_CACHE_POLICY_NOA              2u
#define NVMTL_DMA_CACHE_POLICY_BYPASS           3u

/* DST_SEL enum values (amd_cp_packets_gfx11.h:3594-3597) */
#define NVMTL_DMA_DST_SEL_ADDR_USING_DAS        0u
#define NVMTL_DMA_DST_SEL_GDS                   1u
#define NVMTL_DMA_DST_SEL_NOWHERE               2u
#define NVMTL_DMA_DST_SEL_ADDR_USING_L2         3u

/* SRC_SEL enum values (amd_cp_packets_gfx11.h:3608-3611) */
#define NVMTL_DMA_SRC_SEL_ADDR_USING_SAS        0u
#define NVMTL_DMA_SRC_SEL_GDS                   1u
#define NVMTL_DMA_SRC_SEL_DATA                  2u
#define NVMTL_DMA_SRC_SEL_ADDR_USING_L2         3u

#define NVMTL_DMA_W1_SRC_CACHE_POLICY(x)        ((((uint32_t)(x)) & 0x3u) << NVMTL_DMA_W1_SRC_CACHE_POLICY_SHIFT)
#define NVMTL_DMA_W1_DST_SEL(x)                 ((((uint32_t)(x)) & 0x3u) << NVMTL_DMA_W1_DST_SEL_SHIFT)
#define NVMTL_DMA_W1_DST_CACHE_POLICY(x)        ((((uint32_t)(x)) & 0x3u) << NVMTL_DMA_W1_DST_CACHE_POLICY_SHIFT)
#define NVMTL_DMA_W1_SRC_SEL(x)                 ((((uint32_t)(x)) & 0x3u) << NVMTL_DMA_W1_SRC_SEL_SHIFT)

/* Pre-composed MEC GFX11 L2-coherent dma_header words (cache policy = LRU = 0, CP_SYNC = 0 on MEC). */
#define NVMTL_DMA_W1_MEC_COPY_L2                (NVMTL_DMA_W1_DST_SEL(NVMTL_DMA_DST_SEL_ADDR_USING_L2) | \
                                                 NVMTL_DMA_W1_SRC_SEL(NVMTL_DMA_SRC_SEL_ADDR_USING_L2)) /* 0x60300000 */
#define NVMTL_DMA_W1_MEC_FILL_L2                (NVMTL_DMA_W1_DST_SEL(NVMTL_DMA_DST_SEL_ADDR_USING_L2) | \
                                                 NVMTL_DMA_W1_SRC_SEL(NVMTL_DMA_SRC_SEL_DATA))          /* 0x40300000 */

/* MEC PKT3_DMA_DATA word 6 (command) fields -- amd_cp_packets_gfx11.h:3616-3646 */
#define NVMTL_DMA_W6_BYTE_COUNT_SHIFT           0u
#define NVMTL_DMA_W6_BYTE_COUNT_MASK            0x03FFFFFFu /* 26-bit hardware field [25:0] */
#define NVMTL_DMA_W6_SAS_SHIFT                  26u         /* 0 = MEMORY, 1 = reserved on MEC */
#define NVMTL_DMA_W6_SAS_BIT                    (1u << 26)
#define NVMTL_DMA_W6_DAS_SHIFT                  27u         /* 0 = MEMORY, 1 = reserved on MEC */
#define NVMTL_DMA_W6_DAS_BIT                    (1u << 27)
#define NVMTL_DMA_W6_SAIC_SHIFT                 28u         /* 0 = INCREMENT, 1 = NO_INCREMENT */
#define NVMTL_DMA_W6_SAIC_BIT                   (1u << 28)
#define NVMTL_DMA_W6_DAIC_SHIFT                 29u         /* 0 = INCREMENT, 1 = NO_INCREMENT */
#define NVMTL_DMA_W6_DAIC_BIT                   (1u << 29)
#define NVMTL_DMA_W6_RAW_WAIT_SHIFT             30u
#define NVMTL_DMA_W6_RAW_WAIT_BIT               (1u << 30)
#define NVMTL_DMA_W6_DIS_WC_SHIFT               31u
#define NVMTL_DMA_W6_DIS_WC_BIT                 (1u << 31)

#define NVMTL_DMA_W6_BYTE_COUNT(x)              (((uint32_t)(x)) & NVMTL_DMA_W6_BYTE_COUNT_MASK)
#define NVMTL_DMA_W6_RAW_WAIT(x)                ((((uint32_t)(x)) & 0x1u) << NVMTL_DMA_W6_RAW_WAIT_SHIFT)
#define NVMTL_DMA_W6_DIS_WC(x)                  ((((uint32_t)(x)) & 0x1u) << NVMTL_DMA_W6_DIS_WC_SHIFT)

/* GFX11 CP-DMA chunking limit and alignments (radv_cp_dma.c:32,36-42; si_cp_dma.c:24-32):
 *   unsigned max = gfx_level >= GFX11 ? 32767 : ...;
 *   return max & ~(SI_CPDMA_ALIGNMENT - 1);   // 32767 & ~31 = 32736 bytes
 */
#define NVMTL_GFX11_CPDMA_ALIGNMENT             32u
#define NVMTL_GFX11_CPDMA_RAW_MAX_BYTES         32767u
#define NVMTL_GFX11_CPDMA_MAX_BYTES             (NVMTL_GFX11_CPDMA_RAW_MAX_BYTES & ~(NVMTL_GFX11_CPDMA_ALIGNMENT - 1u)) /* 32736 */
#define NVMTL_GFX11_CPDMA_FILL_ALIGN            4u          /* radv_cp_dma.c:339: va % 4 == 0 && size % 4 == 0 */

/* ---- GFX11 MEC ACQUIRE_MEM GCR_CNTL bits (amdgfxregs.h:1194-1250, ac_barrier.c:81-122) ----------------------- */

#define NVMTL_GCR_GLI_INV_ALL                   (1u << 0)   /* S_587_GLI_INV(V_587_GLI_ALL=1) [1:0] */
#define NVMTL_GCR_GLM_WB                        (1u << 4)   /* S_587_GLM_WB(1) */
#define NVMTL_GCR_GLM_INV                       (1u << 5)   /* S_587_GLM_INV(1) */
#define NVMTL_GCR_GLK_WB                        (1u << 6)   /* S_587_GLK_WB(1) */
#define NVMTL_GCR_GLK_INV                       (1u << 7)   /* S_587_GLK_INV(1)  - scalar L0 */
#define NVMTL_GCR_GLV_INV                       (1u << 8)   /* S_587_GLV_INV(1)  - vector L0 */
#define NVMTL_GCR_GL1_INV                       (1u << 9)   /* S_587_GL1_INV(1)  - shader array L1 */
#define NVMTL_GCR_GL2_INV                       (1u << 14)  /* S_587_GL2_INV(1)  - L2 invalidate */
#define NVMTL_GCR_GL2_WB                        (1u << 15)  /* S_587_GL2_WB(1)   - L2 writeback */
#define NVMTL_GCR_VALID_MASK                    0x0007FFFFu /* amd_cp_packets_gfx11.h:3213: 19-bit GCR_CNTL [18:0] */

/* Post-CP-DMA (L2-coherent) -> Compute shader visibility:
 * CP-DMA wrote through L2 (`DST_ADDR_USING_L2`), so L2 holds the new bytes. Subsequent compute shaders only
 * need their private L0 (scalar GLK, vector GLV) and shader-array L1 (GL1) invalidated (`ac_barrier.c:86-99`). */
#define NVMTL_BLIT_GCR_L0_L1_INV                (NVMTL_GCR_GLK_INV | NVMTL_GCR_GLV_INV | NVMTL_GCR_GL1_INV) /* 0x0380 */

/* Full compute-ring GCR_CNTL word proven on live gfx1103 MEC ring (nvmtl_pm4_compute.h:197):
 * GLI_INV(1) | GLK_INV | GLV_INV | GL1_INV | GL2_INV | GL2_WB = 0xC381. */
#define NVMTL_BLIT_GCR_FULL_COMPUTE             NVMTL_ACQUIRE_GCR_CNTL /* 0xC381 */

/* Full compute + metadata cache flush/invalidate (ac_barrier.c:81-122 when AC_BARRIER_INV_L2 is set on GFX11):
 * GLI_INV(1) | GLM_WB | GLM_INV | GLK_INV | GLV_INV | GL1_INV | GL2_INV | GL2_WB = 0xC3B1. */
#define NVMTL_BLIT_GCR_FULL_WITH_GLM            (NVMTL_BLIT_GCR_FULL_COMPUTE | NVMTL_GCR_GLM_WB | NVMTL_GCR_GLM_INV) /* 0xC3B1 */

/* MEC ACQUIRE_MEM word 3 (COHER_SIZE_HI) is 8-bit 0xFF on MEC (ac_cmdbuf_cp.c:417, amd_cp_packets_gfx11.h:3200). */
#define NVMTL_MEC_ACQUIRE_COHER_SIZE            0xFFFFFFFFu
#define NVMTL_MEC_ACQUIRE_COHER_SIZE_HI         0x000000FFu
#define NVMTL_MEC_ACQUIRE_HEADER                NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_ACQUIRE_MEM, 7) /* 0xC0065800 */

/* ---- Blit Status Codes --------------------------------------------------------------------------------------- */

typedef enum {
    NVMTL_BLIT_OK = 0,
    NVMTL_BLIT_ERR_ARG,             /* NULL pointer or invalid enum/op */
    NVMTL_BLIT_ERR_ZERO_VA,         /* zero GPU virtual address */
    NVMTL_BLIT_ERR_VA_OVERFLOW,     /* va + size wraps uint64_t */
    NVMTL_BLIT_ERR_VMID_POISON,     /* address hit registered VMID A poison range */
    NVMTL_BLIT_ERR_VMID_FOREIGN,    /* address outside registered VMID B arena */
    NVMTL_BLIT_ERR_OVERLAP,         /* Metal copyFromBuffer forbids overlapping src/dst ranges */
    NVMTL_BLIT_ERR_UNALIGNED,       /* fillBuffer dst_va or size is not 4-byte aligned (fail-closed to RADV) */
    NVMTL_BLIT_ERR_IB_OVERFLOW,     /* caller's IB buffer is too small (nothing partial left behind) */
    NVMTL_BLIT_ERR_INVALID_IB,      /* CP packet-walk validator rejected malformed/unsafe IB */
    NVMTL_BLIT_ERR_TOO_MANY_OPS     /* plan exceeds NVMTL_BLIT_PLAN_MAX_OPS */
} nvmtl_blit_status;

const char *nvmtl_blit_status_name(nvmtl_blit_status s);

/* ---- Coherency Flags for Standalone Emitters ----------------------------------------------------------------- */

/* Pre/post barrier controls for nvmtl_pm4_gfx11_emit_copy_buffer / fill_buffer. */
#define NVMTL_BLIT_FLAG_NONE                    0u
/* Prior compute shaders may have written src/dst: emit EVENT_WRITE(CS_PARTIAL_FLUSH) + ACQUIRE_MEM before DMA. */
#define NVMTL_BLIT_FLAG_SYNC_BEFORE_COMPUTE     (1u << 0)
/* Subsequent compute shaders will read dst: emit ACQUIRE_MEM (L0/L1 inv) after DMA. */
#define NVMTL_BLIT_FLAG_SYNC_AFTER_COMPUTE      (1u << 1)
/* Use full compute GCR_CNTL (0xC381, including L2 WB+INV) for post-DMA ACQUIRE_MEM instead of L0/L1-only (0x0380). */
#define NVMTL_BLIT_FLAG_FULL_L2_FLUSH_AFTER     (1u << 2)
/* Set S_506_RAW_WAIT(1) on the first DMA packet to serialize against any preceding in-flight CP-DMA write. */
#define NVMTL_BLIT_FLAG_RAW_WAIT                (1u << 3)
/* Reject any unknown flag bits fail-closed. */
#define NVMTL_BLIT_FLAGS_VALID_MASK             (NVMTL_BLIT_FLAG_SYNC_BEFORE_COMPUTE | \
                                                 NVMTL_BLIT_FLAG_SYNC_AFTER_COMPUTE  | \
                                                 NVMTL_BLIT_FLAG_FULL_L2_FLUSH_AFTER | \
                                                 NVMTL_BLIT_FLAG_RAW_WAIT)

/* ---- Low-Level Packet & Sizing Helpers ----------------------------------------------------------------------- */

/* Number of PKT3_DMA_DATA chunks required to transfer `size` bytes under GFX11's 32736-byte cap.
 * Returns 0 when size == 0. */
uint64_t nvmtl_pm4_gfx11_blit_chunk_count(uint64_t size);

/* Replicate an 8-bit Metal fillBuffer pattern into a 32-bit CP-DMA fill dword (val * 0x01010101u). */
static inline uint32_t nvmtl_pm4_gfx11_fill_pattern32(uint8_t value)
{
    return (uint32_t)value * 0x01010101u;
}

/* Check whether two half-open ranges [a_va, a_va + a_size) and [b_va, b_va + b_size) overlap.
 * Returns 0 if either size is 0 or ranges are disjoint; 1 if overlapping or if either range overflows uint64_t. */
int nvmtl_pm4_gfx11_ranges_overlap(uint64_t a_va, uint64_t a_size, uint64_t b_va, uint64_t b_size);

/* Validate a buffer range [va, va + size) against uint64 overflow and optional VMID B arena / VMID A poison.
 * When `arena` is non-NULL, the ENTIRE range [va, va + size) must reside inside a single live VMID B BO.
 * When `poison` is non-NULL, neither endpoint nor any part of the range may intersect a VMID A poison range. */
nvmtl_blit_status nvmtl_pm4_gfx11_validate_range(uint64_t va, uint64_t size,
                                                 const nvmtl_native_arena *arena,
                                                 const nvmtl_native_poison *poison);

/* Exact IB dword count for a single copy or fill operation (0 when size == 0 and no barriers are requested).
 * Returns NVMTL_BLIT_OK and sets *out_dwords, or an error if the parameters are invalid or dword count overflows size_t. */
nvmtl_blit_status nvmtl_pm4_gfx11_copy_estimate_dwords(uint64_t src_va, uint64_t dst_va,
                                                       uint64_t size, uint32_t flags,
                                                       size_t *out_dwords);

nvmtl_blit_status nvmtl_pm4_gfx11_fill_estimate_dwords(uint64_t dst_va, uint64_t size,
                                                       uint32_t flags, size_t *out_dwords);

/* Emit a GFX11 MEC EVENT_WRITE(CS_PARTIAL_FLUSH) (2 dwords). Atomic: leaves cmd untouched on overflow. */
nvmtl_blit_status nvmtl_pm4_gfx11_emit_cs_partial_flush(nvmtl_pm4_cmd *c);

/* Emit a GFX11 MEC ACQUIRE_MEM (8 dwords) with the given GCR_CNTL word (must be non-zero and fit bits [18:0]).
 * Word 1 is 0 (MEC reserved), word 3 is 0xFF (MEC 8-bit COHER_SIZE_HI), word 6 is 0x0A (POLL_INTERVAL).
 * Atomic: leaves cmd untouched on error/overflow. */
nvmtl_blit_status nvmtl_pm4_gfx11_emit_mec_acquire_mem(nvmtl_pm4_cmd *c, uint32_t gcr_cntl);

/* Emit a GFX11 MEC CP-DMA buffer copy (`PKT3_DMA_DATA`, L2-coherent, chunked at 32736 bytes).
 * - Zero-byte copy with flags == 0 emits 0 dwords and returns NVMTL_BLIT_OK (after validating VAs are non-zero).
 * - Rejects overlapping [src_va, src_va+size) and [dst_va, dst_va+size) fail-closed with NVMTL_BLIT_ERR_OVERLAP.
 * - Rejects uint64 VA wraparound and zero VAs.
 * - Atomic: on any error, `c->count_dwords` is left completely unchanged. */
nvmtl_blit_status nvmtl_pm4_gfx11_emit_copy_buffer(nvmtl_pm4_cmd *c,
                                                   uint64_t src_va, uint64_t dst_va,
                                                   uint64_t size, uint32_t flags);

/* Emit a GFX11 MEC CP-DMA buffer fill (`PKT3_DMA_DATA`, SRC_SEL=DATA, DST_SEL=L2, chunked at 32736 bytes).
 * - Metal `fillBuffer:range:value:` supplies an 8-bit `value`, replicated to `value * 0x01010101u`.
 * - Enforces Mesa/hardware 4-byte alignment on BOTH `dst_va` and `size` (radv_cp_dma.c:339); unaligned requests
 *   fail closed with NVMTL_BLIT_ERR_UNALIGNED so the caller falls back to RADV.
 * - Zero-byte fill with aligned non-zero dst_va and flags == 0 emits 0 dwords and returns NVMTL_BLIT_OK.
 * - Atomic: on any error, `c->count_dwords` is left completely unchanged. */
nvmtl_blit_status nvmtl_pm4_gfx11_emit_fill_buffer(nvmtl_pm4_cmd *c,
                                                   uint64_t dst_va, uint64_t size,
                                                   uint8_t value, uint32_t flags);

/* ---- Batch Blit Planner & P0 Coherence Contract Helper ------------------------------------------------------- */

#define NVMTL_BLIT_PLAN_MAX_OPS 128u

typedef enum {
    NVMTL_BLIT_OP_COPY = 1,
    NVMTL_BLIT_OP_FILL = 2,
    NVMTL_BLIT_OP_BARRIER_BEFORE_COMPUTE = 3, /* CS_PARTIAL_FLUSH + full compute ACQUIRE_MEM (0xC381) */
    NVMTL_BLIT_OP_BARRIER_AFTER_COMPUTE  = 4  /* ACQUIRE_MEM (L0/L1 inv 0x0380, or 0xC381 if full_l2_flush) */
} nvmtl_blit_op_kind;

typedef struct {
    nvmtl_blit_op_kind kind;
    uint64_t           src_va;        /* COPY only */
    uint64_t           dst_va;        /* COPY and FILL */
    uint64_t           size;          /* COPY and FILL */
    uint8_t            fill_value;    /* FILL only */
    int                raw_wait;      /* COPY/FILL: set S_506_RAW_WAIT on first chunk */
    int                full_l2_flush; /* BARRIER_AFTER_COMPUTE: emit 0xC381 instead of 0x0380 */
} nvmtl_blit_op;

typedef struct {
    nvmtl_blit_op ops[NVMTL_BLIT_PLAN_MAX_OPS];
    uint32_t      n_ops;
    int           emit_tail_nops; /* if non-zero, append proven 2-dword 0xFFFF1000 tail (standalone blit IB) */
} nvmtl_pm4_gfx11_blit_plan;

void nvmtl_pm4_gfx11_blit_plan_init(nvmtl_pm4_gfx11_blit_plan *plan, int emit_tail_nops);

nvmtl_blit_status nvmtl_pm4_gfx11_blit_plan_add_copy(nvmtl_pm4_gfx11_blit_plan *plan,
                                                     uint64_t src_va, uint64_t dst_va,
                                                     uint64_t size, int raw_wait);

nvmtl_blit_status nvmtl_pm4_gfx11_blit_plan_add_fill(nvmtl_pm4_gfx11_blit_plan *plan,
                                                     uint64_t dst_va, uint64_t size,
                                                     uint8_t value, int raw_wait);

nvmtl_blit_status nvmtl_pm4_gfx11_blit_plan_add_barrier_before_compute(nvmtl_pm4_gfx11_blit_plan *plan);

nvmtl_blit_status nvmtl_pm4_gfx11_blit_plan_add_barrier_after_compute(nvmtl_pm4_gfx11_blit_plan *plan,
                                                                      int full_l2_flush);

/* Validate every op in the plan (addresses, alignment, overlap, VMID B arena, VMID A poison) and compute the
 * exact IB dword count without writing any packets. `arena` and `poison` are optional (may be NULL). */
nvmtl_blit_status nvmtl_pm4_gfx11_blit_estimate_dwords(const nvmtl_pm4_gfx11_blit_plan *plan,
                                                       const nvmtl_native_arena *arena,
                                                       const nvmtl_native_poison *poison,
                                                       size_t *out_dwords);

/* Emit an entire validated blit plan into `c`, then run `nvmtl_pm4_gfx11_blit_validate_ib` (and optional VMID A
 * poison scan) over the newly emitted region. Atomic: on any failure, `c->count_dwords` is rolled back. */
nvmtl_blit_status nvmtl_pm4_gfx11_blit_plan_emit(nvmtl_pm4_cmd *c,
                                                 const nvmtl_pm4_gfx11_blit_plan *plan,
                                                 const nvmtl_native_arena *arena,
                                                 const nvmtl_native_poison *poison,
                                                 size_t *out_emitted_dwords);

/* ---- P0 Zero-Copy Coherence Helpers (compatible with nvmtl_native_buf_coh.h without modifying it) ------------
 *
 * A native MEC CP-DMA blit executes in VMID B on the same IP_COMPUTE ring as native compute dispatches:
 *   - Copy(src -> dst): reads VMID B `src` (acquires native ref; syncs A->B first if `src` is NVMTL_COH_RADV),
 *     writes VMID B `dst` (acquires native ref; syncs A->B first if partial overwrite and `dst` is NVMTL_COH_RADV,
 *     or marks VMID B authoritative on full overwrite). On retirement, `src` releases with gpu_wrote=0 and `dst`
 *     releases with gpu_wrote=1 (making `dst` NVMTL_COH_NATIVE).
 *   - Fill(dst): writes VMID B `dst` (if partial fill and `dst` is NVMTL_COH_RADV, caller must sync A->B first so
 *     untouched bytes are preserved; on full-buffer overwrite, sync-in can be skipped and `dst` transitions
 *     directly to NVMTL_COH_NATIVE). On retirement, `dst` releases with gpu_wrote=1.
 *
 * These pure-C helpers drive `nvmtl_buf_coh` using only the public inline API in `nvmtl_native_buf_coh.h`. */
typedef struct {
    int src_need_sync_in; /* 1 => caller must copy RADV(A) -> Native(B) for src before submit */
    int dst_need_sync_in; /* 1 => caller must copy RADV(A) -> Native(B) for dst before submit */
} nvmtl_blit_coh_acquire_result;

/* Acquire P0 coherence refs for a native MEC copy (`src_coh` and `dst_coh` may alias if distinct ranges of the
 * same MTLBuffer, in which case only one native ref is acquired). `dst_full_overwrite` is 1 iff the copy covers
 * the entire destination buffer (skipping a redundant A->B sync-in when dst was RADV-dirty). */
nvmtl_blit_status nvmtl_blit_coh_acquire_copy(nvmtl_buf_coh *src_coh, nvmtl_buf_coh *dst_coh,
                                              int dst_full_overwrite,
                                              nvmtl_blit_coh_acquire_result *out_res);

/* Acquire P0 coherence ref for a native MEC fill. `dst_full_overwrite` is 1 iff the fill covers the entire buffer. */
nvmtl_blit_status nvmtl_blit_coh_acquire_fill(nvmtl_buf_coh *dst_coh, int dst_full_overwrite,
                                              int *out_dst_need_sync_in);

/* Release P0 coherence refs when the native MEC blit submission retires. `succeeded` is 1 if GPU finished OK.
 * Sets `*out_free_src` / `*out_free_dst` to 1 when a deferred BO free may now execute. */
void nvmtl_blit_coh_release_copy(nvmtl_buf_coh *src_coh, nvmtl_buf_coh *dst_coh, int succeeded,
                                 int *out_free_src, int *out_free_dst);

void nvmtl_blit_coh_release_fill(nvmtl_buf_coh *dst_coh, int succeeded, int *out_free_dst);

/* ---- Strict CP Packet-Walk Validator ------------------------------------------------------------------------- */

/* Flags controlling strict IB validation rules. */
#define NVMTL_BLIT_VALIDATE_NONE                0u
/* Require the IB to end with the proven 2-dword 0xFFFF1000 NOP terminator pair. */
#define NVMTL_BLIT_VALIDATE_REQUIRE_TAIL_NOPS   (1u << 0)
/* Require at least one PKT3_DMA_DATA packet in the walked slice. */
#define NVMTL_BLIT_VALIDATE_REQUIRE_DMA_OP      (1u << 1)
/* Allow compute dispatch packets (SET_SH_REG, SET_UCONFIG_REG, SET_SH_REG_INDEX, DISPATCH_DIRECT,
 * DISPATCH_INDIRECT) in the same IB for mixed blit+compute validation. */
#define NVMTL_BLIT_VALIDATE_ALLOW_COMPUTE       (1u << 2)

typedef struct {
    uint32_t dma_packets;
    uint32_t copy_packets;
    uint32_t fill_packets;
    uint32_t acquire_mem_packets;
    uint32_t event_write_packets;
    uint32_t compute_packets;
    uint32_t nop_packets;
    uint64_t total_dma_bytes;
} nvmtl_blit_ib_stats;

/* Walk every PM4 packet in `ib[0..dwords-1]` under strict GFX11 MEC rules:
 *   - Rejects non-type-3 packets, truncated packets, and unknown/GFX-only opcodes (e.g. PKT3_SET_BASE,
 *     PKT3_PFP_SYNC_ME, PKT3_DRAW_*, PKT3_SET_CONTEXT_REG).
 *   - For PKT3_DMA_DATA (0x50):
 *       * requires payload == 6 dwords (header == 0xC0055000, count field == 5, predicate == 0);
 *       * requires word 1 reserved bits == 0, including bit 31 (PFP/ME CP_SYNC is reserved on MEC!);
 *       * requires DST_SEL == DST_ADDR_USING_L2 (3) and SRC_SEL in {SRC_ADDR_USING_L2 (3), DATA (2)};
 *       * requires word 6 SAS == 0, DAS == 0, SAIC == 0, DAIC == 0, DIS_WC == 0;
 *       * requires 1 <= BYTE_COUNT <= NVMTL_GFX11_CPDMA_MAX_BYTES (32736);
 *       * for copy (SRC_SEL == L2): non-zero src/dst VAs, no uint64 wrap on src+len or dst+len, no overlap;
 *       * for fill (SRC_SEL == DATA): SRC_ADDR_HI == 0, non-zero 4-byte-aligned dst VA, 4-byte-multiple
 *         BYTE_COUNT, no uint64 wrap on dst+len;
 *       * optional `arena`/`poison` enforcement on every DMA source/destination range.
 *   - For PKT3_ACQUIRE_MEM (0x58):
 *       * requires payload == 7 dwords (header == 0xC0065800), word 1 == 0 (MEC), word 3 <= 0xFF (8-bit MEC
 *         COHER_SIZE_HI), non-zero GCR_CNTL within bits [18:0].
 *   - For PKT3_EVENT_WRITE (0x46):
 *       * requires payload == 1 dword and exact CS_PARTIAL_FLUSH word (0x0407).
 *   - For PKT3_NOP (0x10):
 *       * 0xFFFF1000 accepted ONLY as the final 2-dword tail pair.
 * On failure, sets `*bad_at` (when non-NULL) to the offending dword index and returns NVMTL_BLIT_ERR_INVALID_IB
 * (or NVMTL_BLIT_ERR_VMID_POISON / NVMTL_BLIT_ERR_VMID_FOREIGN / NVMTL_BLIT_ERR_ARG). */
nvmtl_blit_status nvmtl_pm4_gfx11_blit_validate_ib(const uint32_t *ib, size_t dwords,
                                                   uint32_t validate_flags,
                                                   const nvmtl_native_arena *arena,
                                                   const nvmtl_native_poison *poison,
                                                   nvmtl_blit_ib_stats *out_stats,
                                                   size_t *bad_at);

/* ---- P3B: Opt-in Env Gate, Fail-Closed Eligibility, Telemetry & 2D Linear Sub-Rect Helpers ------------------- */

typedef enum {
    NVMTL_BLIT_BACKEND_RADV   = 0,  /* default when unset or "radv"; 100% unchanged RADV blit path */
    NVMTL_BLIT_BACKEND_NATIVE = 1   /* opt-in GFX11 MEC CP-DMA blit on the shared VMID B compute ring */
} nvmtl_blit_backend;

typedef enum {
    NVMTL_BLIT_FB_NONE = 0,         /* eligible / not a fallback */
    NVMTL_BLIT_FB_DISABLED,         /* NVMTL_BLIT_BACKEND unset, "radv", or unrecognized */
    NVMTL_BLIT_FB_EXCLUDED_PROCESS, /* WindowServer / loginwindow / CoreDisplay / Dock / WindowManager */
    NVMTL_BLIT_FB_NOT_INITIALISED,  /* native VMID B runtime could not open or submit */
    NVMTL_BLIT_FB_MISSING_GPUVA,    /* buffer/texture backing lacks a live persistent VMID B BO/GPUVA */
    NVMTL_BLIT_FB_TILED,            /* texture is optimal-tiled, IOSurface, view, alias, or non-linear */
    NVMTL_BLIT_FB_UNSUPPORTED_FMT,  /* compressed, depth-stencil, or unsupported pixel format / bpp mismatch */
    NVMTL_BLIT_FB_MULTISAMPLE,      /* sample_count > 1 */
    NVMTL_BLIT_FB_TEXTURE_TYPE,     /* not MTLTextureType2D (e.g. 1D, 3D, cube, array, texture buffer) */
    NVMTL_BLIT_FB_MIP_LEVEL,        /* mip level != 0 or texture has mipmapLevelCount > 1 */
    NVMTL_BLIT_FB_ARRAY_SLICE,      /* array slice != 0, depth/z != 0/1, or arrayLength > 1 */
    NVMTL_BLIT_FB_UNALIGNED,        /* fillBuffer dst/size not 4B-aligned */
    NVMTL_BLIT_FB_OVERLAP,          /* overlapping src/dst ranges (or uint64 wrap / OOB) */
    NVMTL_BLIT_FB_INELIGIBLE_OP,    /* unsupported blit encoder op (e.g. generateMipmaps, resolveCounters) */
    NVMTL_BLIT_FB_LIMIT,            /* exceeds max batched ops, max buffer bindings, or IB capacity */
    NVMTL_BLIT_FB_VMID_GATE,        /* VMID A poison hit or address outside VMID B arena */
    NVMTL_BLIT_FB_REASON_COUNT
} nvmtl_blit_fallback_reason;

typedef struct {
    uint64_t blits_native_ok;
    uint64_t blits_native_fallback;
    uint64_t blits_native_fallback_reasons[NVMTL_BLIT_FB_REASON_COUNT];
    uint64_t blits_native_copy_buf;
    uint64_t blits_native_fill_buf;
    uint64_t blits_native_buf_to_tex;
    uint64_t blits_native_tex_to_buf;
    uint64_t blits_native_tex_to_tex;
    uint64_t blits_native_cb_submitted;
    uint64_t blits_native_bytes;
} NVMTLNativeBlitStats;

typedef NVMTLNativeBlitStats nvmtl_native_blit_stats;

/* Parse NVMTL_BLIT_BACKEND. Only the exact lowercase string "native" enables native blits; NULL, empty, "radv",
 * or any other string returns NVMTL_BLIT_BACKEND_RADV (fail-closed). */
static inline nvmtl_blit_backend nvmtl_blit_backend_parse(const char *value)
{
    if (value && strcmp(value, "native") == 0) return NVMTL_BLIT_BACKEND_NATIVE;
    return NVMTL_BLIT_BACKEND_RADV;
}

/* Full per-process selection for NVMTL_BLIT_BACKEND. Excluded compositor/graphics processes always stay on RADV
 * regardless of env value. */
static inline nvmtl_blit_backend nvmtl_blit_backend_select(const char *progname, const char *env_value,
                                                           nvmtl_blit_fallback_reason *why)
{
    if (why) *why = NVMTL_BLIT_FB_NONE;
    if (nvmtl_compute_backend_excluded_process(progname)) {
        if (why && nvmtl_blit_backend_parse(env_value) == NVMTL_BLIT_BACKEND_NATIVE)
            *why = NVMTL_BLIT_FB_EXCLUDED_PROCESS;
        return NVMTL_BLIT_BACKEND_RADV;
    }
    if (nvmtl_blit_backend_parse(env_value) != NVMTL_BLIT_BACKEND_NATIVE) {
        if (why && env_value && env_value[0]) *why = NVMTL_BLIT_FB_DISABLED;
        return NVMTL_BLIT_BACKEND_RADV;
    }
    return NVMTL_BLIT_BACKEND_NATIVE;
}

const char *nvmtl_blit_fallback_reason_name(nvmtl_blit_fallback_reason r);

static inline void nvmtl_native_blit_stats_reset(nvmtl_native_blit_stats *s)
{
    if (s) memset(s, 0, sizeof *s);
}

static inline void nvmtl_native_blit_stats_note_fallback(nvmtl_native_blit_stats *s,
                                                         nvmtl_blit_fallback_reason r)
{
    if (!s) return;
    if (r >= NVMTL_BLIT_FB_REASON_COUNT) r = NVMTL_BLIT_FB_INELIGIBLE_OP;
    s->blits_native_fallback++;
    s->blits_native_fallback_reasons[r]++;
}

/* Pure-C 2D linear texture blit geometry descriptor (no ObjC/Metal/Vulkan dependencies). */
typedef struct {
    uint64_t gpu_va;        /* base VMID B GPUVA of backing buffer */
    uint64_t buf_size;      /* total backing buffer size in bytes */
    uint64_t base_offset;   /* byte offset of texel (0,0) in backing buffer */
    uint32_t bytes_per_row; /* linear row stride in bytes */
    uint32_t width;         /* texture width in pixels */
    uint32_t height;        /* texture height in pixels */
    uint32_t bpp;           /* bytes per pixel (1, 2, 4, 8, or 16) */
    uint32_t mip_levels;    /* total mip levels (must be 1) */
    uint32_t array_length;  /* total array slices (must be 1) */
    uint32_t sample_count;  /* MSAA sample count (must be 1) */
    int      is_2d;         /* 1 iff plain MTLTextureType2D */
    int      is_linear;     /* 1 iff directly backed by a linear VMID B buffer (not tiled/bufCopy/IOSurface) */
    int      is_compressed; /* 1 if block-compressed (bw > 1 || bh > 1) */
    int      is_depth_stencil; /* 1 if depth or stencil format */
    int      format_supported; /* 1 if pixel format maps to a supported GFX11 linear color format */
} nvmtl_blit_tex2d_info;

typedef struct {
    uint64_t src_va;        /* VMID B GPUVA of row 0 start */
    uint64_t dst_va;        /* VMID B GPUVA of row 0 start */
    uint64_t src_stride;    /* bytes between consecutive source rows */
    uint64_t dst_stride;    /* bytes between consecutive destination rows */
    uint64_t row_bytes;     /* width * bpp */
    uint32_t rows;          /* height */
    uint64_t total_bytes;   /* row_bytes * rows */
    int      contiguous;    /* 1 iff src_stride == row_bytes && dst_stride == row_bytes (single 1D copy!) */
} nvmtl_blit_2d_span;

/* Validate a 2D linear texture descriptor for a subresource (slice, level) and rectangle (ox, oy, oz, w, h, d).
 * Returns NVMTL_BLIT_FB_NONE when eligible, or the exact fail-closed fallback reason. */
nvmtl_blit_fallback_reason nvmtl_blit_check_tex2d_rect(const nvmtl_blit_tex2d_info *tex,
                                                       uint32_t slice, uint32_t level,
                                                       uint32_t ox, uint32_t oy, uint32_t oz,
                                                       uint32_t w, uint32_t h, uint32_t d);

/* Wave 17 W17-NM1 (Item 269): build/validate a pure-C 2D linear blit descriptor for a G2 surface plane
 * (_g2NativeBuf SW_LINEAR color texture). Accepts only a plain level-0/slice-0 1x 2D linear texture with a
 * live VMID-B VA, a 256B-aligned row pitch covering the plane, and a supported GFX11 linear color format.
 * Fail-closed (non-NONE reason, out->is_linear == 0) when !is_linear, non-2D, non-zero base level/slice,
 * mip/array/MSAA/depth/compressed, unsupported format, missing VA/pitch, or pitch/span out of bounds. */
nvmtl_blit_fallback_reason nvmtl_blit_describe_g2_linear_tex2d(uint64_t gpu_va, uint64_t buf_size,
                                                              uint32_t bytes_per_row,
                                                              uint32_t width, uint32_t height,
                                                              uint32_t bpp,
                                                              int is_2d, int is_linear,
                                                              uint32_t base_level, uint32_t base_slice,
                                                              uint32_t mip_levels, uint32_t array_length,
                                                              uint32_t sample_count,
                                                              int is_compressed, int is_depth_stencil,
                                                              int format_supported,
                                                              nvmtl_blit_tex2d_info *out_info);

/* Compute and validate the exact 1D/2D linear byte span for Buffer -> 2D Linear Texture. */
nvmtl_blit_fallback_reason nvmtl_blit_plan_buf_to_tex2d(uint64_t buf_va, uint64_t buf_size,
                                                        uint64_t buf_offset, uint64_t buf_bpr,
                                                        uint64_t buf_bpi,
                                                        const nvmtl_blit_tex2d_info *dst_tex,
                                                        uint32_t dst_slice, uint32_t dst_level,
                                                        uint32_t dx, uint32_t dy, uint32_t dz,
                                                        uint32_t w, uint32_t h, uint32_t d,
                                                        nvmtl_blit_2d_span *out_span);

/* Compute and validate the exact 1D/2D linear byte span for 2D Linear Texture -> Buffer. */
nvmtl_blit_fallback_reason nvmtl_blit_plan_tex2d_to_buf(const nvmtl_blit_tex2d_info *src_tex,
                                                        uint32_t src_slice, uint32_t src_level,
                                                        uint32_t sx, uint32_t sy, uint32_t sz,
                                                        uint32_t w, uint32_t h, uint32_t d,
                                                        uint64_t buf_va, uint64_t buf_size,
                                                        uint64_t buf_offset, uint64_t buf_bpr,
                                                        uint64_t buf_bpi,
                                                        nvmtl_blit_2d_span *out_span);

/* Compute and validate the exact 1D/2D linear byte span for 2D Linear Texture -> 2D Linear Texture.
 * `same_format` must be non-zero (matching pixel format / bpp). Rejects overlapping ranges fail-closed. */
nvmtl_blit_fallback_reason nvmtl_blit_plan_tex2d_to_tex2d(const nvmtl_blit_tex2d_info *src_tex,
                                                          uint32_t src_slice, uint32_t src_level,
                                                          uint32_t sx, uint32_t sy, uint32_t sz,
                                                          uint32_t w, uint32_t h, uint32_t d,
                                                          const nvmtl_blit_tex2d_info *dst_tex,
                                                          uint32_t dst_slice, uint32_t dst_level,
                                                          uint32_t dx, uint32_t dy, uint32_t dz,
                                                          int same_format,
                                                          nvmtl_blit_2d_span *out_span);

/* Exact IB dword count to emit a 2D linear span (coalesces contiguous spans into one 1D copy). */
nvmtl_blit_status nvmtl_pm4_gfx11_span2d_estimate_dwords(const nvmtl_blit_2d_span *span,
                                                         int raw_wait,
                                                         size_t *out_dwords);

/* Emit a 2D linear span as 1 or `rows` CP-DMA copy ops (without emitting extra barriers). Atomic on failure. */
nvmtl_blit_status nvmtl_pm4_gfx11_emit_span2d(nvmtl_pm4_cmd *c,
                                              const nvmtl_blit_2d_span *span,
                                              int raw_wait);

/* ---- P3B Cross-Backend Queue-Order Fence Helper (pure C, lock-free) -----------------------------------------
 *
 * When a process enables `NVMTL_BLIT_BACKEND=native` (or `NVMTL_COMPUTE_BACKEND=native`), a single Metal
 * command queue can carry mixed command buffers across two independent execution backends:
 *   - RADV (VMID A, executed asynchronously by `nvmtl.execution` via `_queue->_reservations`), and
 *   - Native MEC (VMID B, submitted directly to `nvmtl_native_async`).
 *
 * A native commit bypasses `_queue->_reservations`. If an earlier RADV command buffer on the same queue has
 * been committed (`nvmtl_pending_buffers`) but has not yet reached `nvmtl_native_radv_before` / `after` (so
 * `in_flight_radv_refs` is still 0 on the shared buffers), an immediate native submit would race ahead of the
 * queued RADV command buffer on the GPU: e.g. `Blit1 (native) -> Compute (RADV) -> Blit2 (native)` would run
 * `Blit2` before `Compute`, reading uninitialized zeros instead of the compute output.
 *
 * `nvmtl_blit_decide_queue_order()` encodes the exact decision rule so both `NVMTLObjects.m` and offline
 * ASan/UBSan unit tests exercise the identical ordering contract:
 *   - Returns `NVMTL_BLIT_ORDER_DRAIN_RADV_THEN_NATIVE` when at least one earlier committed RADV command
 *     buffer on the same queue (or a prior committed reservation ahead of this CB) is still pending before
 *     a native submission may proceed.
 *   - Returns `NVMTL_BLIT_ORDER_KEEP_ON_RADV` when the CB itself mixes blit + compute/render or sits behind
 *     an uncommitted explicit `-enqueue` reservation.
 *   - Returns `NVMTL_BLIT_ORDER_RUN_NATIVE_NOW` on pure-native streams (0 pending RADV CBs) so pure native
 *     chains incur zero wait overhead. */
typedef struct {
    uint32_t pending_radv_cbs_on_queue; /* earlier RADV CBs on the same MTLCommandQueue not yet completed */
    int      has_prior_reservation;     /* 1 if another CB already holds a queue reservation ahead of self */
    int      has_uncommitted_prior;     /* 1 if a prior enqueued reservation is not yet committed */
    int      is_mixed_cb_fallback;      /* 1 if this CB itself mixes blit + compute/render (must stay RADV) */
} nvmtl_blit_queue_order_state;

typedef enum {
    NVMTL_BLIT_ORDER_RUN_NATIVE_NOW = 0,     /* no earlier RADV work on queue: submit native immediately */
    NVMTL_BLIT_ORDER_DRAIN_RADV_THEN_NATIVE, /* earlier RADV CB(s) pending on queue: wait them before native submit */
    NVMTL_BLIT_ORDER_KEEP_ON_RADV            /* mixed CB or uncommitted prior enqueue: keep CB on RADV */
} nvmtl_blit_queue_order_action;

static inline nvmtl_blit_queue_order_action
nvmtl_blit_decide_queue_order(const nvmtl_blit_queue_order_state *st)
{
    if (!st || st->is_mixed_cb_fallback) return NVMTL_BLIT_ORDER_KEEP_ON_RADV;
    if (st->pending_radv_cbs_on_queue > 0u)
        return NVMTL_BLIT_ORDER_DRAIN_RADV_THEN_NATIVE;
    if (st->has_uncommitted_prior)
        return NVMTL_BLIT_ORDER_KEEP_ON_RADV;
    if (st->has_prior_reservation)
        return NVMTL_BLIT_ORDER_DRAIN_RADV_THEN_NATIVE;
    return NVMTL_BLIT_ORDER_RUN_NATIVE_NOW;
}

/* ---- Unaligned fillBuffer Decomposition Planner (pure C, lock-free) ------------------------------------------
 *
 * Metal `-[MTLBlitCommandEncoder fillBuffer:range:value:]` accepts arbitrary byte offset and length
 * (no alignment requirement), whereas Vulkan `vkCmdFillBuffer` (and GFX11 CP-DMA `SRC_SEL=DATA`) strictly
 * require both `dstOffset` and `size` to be 4-byte aligned.
 *
 * `nvmtl_blit_plan_unaligned_fill()` decomposes any validated range `[offset, offset + length)` inside
 * `buf_size` into at most three disjoint sub-ranges:
 *   1. `head_len` bytes at `head_off` (0..3 bytes when `offset` is not 4B-aligned, or entire small range
 *      when it sits inside a single 4B-unaligned span without a 4B-aligned interior),
 *   2. `mid_len` bytes at `mid_off` (always 4B-aligned offset AND 4B-multiple length -> `vkCmdFillBuffer`),
 *   3. `tail_len` bytes at `tail_off` (0..3 trailing bytes after the aligned interior).
 *
 * Callers emit `head` and `tail` via staged `vkCmdCopyBuffer` (which supports arbitrary byte offsets and
 * byte lengths on Vulkan/RADV) and `mid` via `vkCmdFillBuffer`, preserving strict GPU queue ordering for
 * Shared, Managed, and Private buffers alike without CPU/GPU races. */
typedef struct {
    uint64_t head_off;
    uint64_t head_len; /* 0..3 bytes (or <= length when no aligned middle exists; always <= 6) */
    uint64_t mid_off;
    uint64_t mid_len;  /* 4-byte aligned offset and 4-byte multiple length (0 when none) */
    uint64_t tail_off;
    uint64_t tail_len; /* 0..3 bytes */
    int      needs_staging; /* 1 iff head_len > 0 || tail_len > 0 */
} nvmtl_blit_fill_plan;

static inline int nvmtl_blit_plan_unaligned_fill(uint64_t buf_size, uint64_t offset, uint64_t length,
                                                 nvmtl_blit_fill_plan *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    if (offset > buf_size || length > buf_size - offset) return -1;
    if (length == 0u) return 0;

    if (((offset | length) & 3u) == 0u) {
        out->mid_off = offset;
        out->mid_len = length;
        out->needs_staging = 0;
        return 0;
    }

    const uint64_t end = offset + length;
    const uint64_t aligned_start = (offset + 3u) & ~(uint64_t)3u;
    const uint64_t aligned_end = end & ~(uint64_t)3u;

    if (aligned_start >= aligned_end) {
        /* Entire range fits in a single small unaligned span (1..6 bytes, no 4B-aligned middle). */
        out->head_off = offset;
        out->head_len = length;
        out->needs_staging = 1;
        return 0;
    }

    if (aligned_start > offset) {
        out->head_off = offset;
        out->head_len = aligned_start - offset;
    }
    out->mid_off = aligned_start;
    out->mid_len = aligned_end - aligned_start;
    if (end > aligned_end) {
        out->tail_off = aligned_end;
        out->tail_len = end - aligned_end;
    }
    out->needs_staging = (out->head_len > 0u || out->tail_len > 0u) ? 1 : 0;
    return 0;
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_PM4_GFX11_BLIT_H */
