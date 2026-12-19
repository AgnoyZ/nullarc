/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_scratch.h - GFX11 (RDNA 3 / Phoenix 780M) dynamic scratch ring
 * allocator and TMPRING / scratch-base register programming foundation.
 *
 * Pure C11, strictly offline: this module never opens a device, never touches a
 * GPU ring, and never performs I/O. It models the register-level contract Mesas
 * RADV/ACO uses for GFX11 scratch memory plus a deterministic high-water grow
 * policy with EOP-fence deferred retirement of replaced scratch BOs.
 *
 * GFX11 register and bitfield provenance (verified against Mesa
 * src/amd/registers/gfx11.json, src/amd/packets/cp_pm4_table_data_gfx11.json,
 * src/amd/common/ac_cmdbuf_cp.c and Linux gc_11_0_0_sh_mask.h):
 *
 *   - Graphics scratch context sequence (R_0286E8 + 3 contiguous regs,
 *     PKT3_SET_CONTEXT_REG 0x69 payload=4, header 0xC0036900, index 0x1BA):
 *       R_0286E8 SPI_TMPRING_SIZE        = WAVES | (WAVESIZE << 12)
 *       R_0286EC SPI_GFX_SCRATCH_BASE_LO = (uint32_t)(scratch_va >> 8)
 *       R_0286F0 SPI_GFX_SCRATCH_BASE_HI = (uint32_t)((scratch_va >> 40) & 0xFF)
 *
 *   - Compute scratch SH sequence:
 *       R_00B840 COMPUTE_DISPATCH_SCRATCH_BASE_LO (SH index 0x210)
 *       R_00B844 COMPUTE_DISPATCH_SCRATCH_BASE_HI (SH index 0x211)
 *       R_00B860 COMPUTE_TMPRING_SIZE             (SH index 0x218)
 *     The base pair is emitted with PKT3_SET_SH_REG (0x76) payload=3 plus the
 *     MEC shader-type bit (header 0xC0027602); TMPRING_SIZE uses payload=2 plus
 *     the shader-type bit (header 0xC0017602). No FLAT_SCRATCH user-data SGPR
 *     pair is required on GFX11: GFX11 compute derives per-wave scratch from
 *     COMPUTE_DISPATCH_SCRATCH_BASE_LO/HI + COMPUTE_TMPRING_SIZE.WAVESIZE.
 *
 *   - TMPRING word layout on GFX11:
 *       WAVES    bits [11:0]  (12 bits, per shader engine on GFX11)
 *       WAVESIZE bits [26:12] (15 bits, max 0x7FFF, in 256-byte units)
 *     Mesa ac_compute_scratch_wavesize() ORs the aligned per-wave byte size
 *     with 256 so the item count is odd (better memory-channel distribution).
 *     Therefore encoded_stride = bytes_per_wave | 256 and
 *     WAVESIZE = encoded_stride >> 8.
 *
 *   - Scratch VA alignment is 256 bytes (VA >> 8 granularity). The HI register
 *     holds VA bits [47:40] in bits [7:0]; canonical upper bits above bit 47 are
 *     ignored on the wire. A VA whose low 48 bits are zero addresses the null
 *     page and is refused fail-closed.
 */
#ifndef NVMTL_NATIVE_SCRATCH_H
#define NVMTL_NATIVE_SCRATCH_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- GFX11 register offsets (byte offsets, Mesa gc_11 / amdgfxregs) ------------------------------------------ */
#define NVMTL_SCRATCH_R_0286E8_SPI_TMPRING_SIZE                 0x000286E8u
#define NVMTL_SCRATCH_R_0286EC_SPI_GFX_SCRATCH_BASE_LO          0x000286ECu
#define NVMTL_SCRATCH_R_0286F0_SPI_GFX_SCRATCH_BASE_HI          0x000286F0u
#define NVMTL_SCRATCH_R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO 0x0000B840u
#define NVMTL_SCRATCH_R_00B844_COMPUTE_DISPATCH_SCRATCH_BASE_HI 0x0000B844u
#define NVMTL_SCRATCH_R_00B860_COMPUTE_TMPRING_SIZE             0x0000B860u

/* Register-space bases used to derive PM4 packet register indices */
#define NVMTL_SCRATCH_CONTEXT_REG_BASE                          0x00028000u
#define NVMTL_SCRATCH_SH_REG_BASE                               0x0000B000u

#define NVMTL_SCRATCH_CTX_IDX_SPI_TMPRING_SIZE \
    ((NVMTL_SCRATCH_R_0286E8_SPI_TMPRING_SIZE - NVMTL_SCRATCH_CONTEXT_REG_BASE) >> 2) /* 0x1BA */
#define NVMTL_SCRATCH_SH_IDX_COMPUTE_SCRATCH_BASE_LO \
    ((NVMTL_SCRATCH_R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO - NVMTL_SCRATCH_SH_REG_BASE) >> 2) /* 0x210 */
#define NVMTL_SCRATCH_SH_IDX_COMPUTE_SCRATCH_BASE_HI \
    ((NVMTL_SCRATCH_R_00B844_COMPUTE_DISPATCH_SCRATCH_BASE_HI - NVMTL_SCRATCH_SH_REG_BASE) >> 2) /* 0x211 */
#define NVMTL_SCRATCH_SH_IDX_COMPUTE_TMPRING_SIZE \
    ((NVMTL_SCRATCH_R_00B860_COMPUTE_TMPRING_SIZE - NVMTL_SCRATCH_SH_REG_BASE) >> 2) /* 0x218 */

/* ---- GFX11 TMPRING_SIZE (R_0286E8 / R_00B860) word layout ---------------------------------------------------- */
#define NVMTL_SCRATCH_TMPRING_WAVES_SHIFT        0u
#define NVMTL_SCRATCH_TMPRING_WAVES_MASK         0x00000FFFu
#define NVMTL_SCRATCH_TMPRING_WAVES_MAX          0x00000FFFu
#define NVMTL_SCRATCH_TMPRING_WAVESIZE_SHIFT     12u
#define NVMTL_SCRATCH_TMPRING_WAVESIZE_BITS      15u
#define NVMTL_SCRATCH_TMPRING_WAVESIZE_MAX       0x00007FFFu
#define NVMTL_SCRATCH_TMPRING_WAVESIZE_MASK      0x07FFF000u

#define NVMTL_SCRATCH_TMPRING_WAVES(x)           (((uint32_t)(x) & NVMTL_SCRATCH_TMPRING_WAVES_MASK) << NVMTL_SCRATCH_TMPRING_WAVES_SHIFT)
#define NVMTL_SCRATCH_TMPRING_WAVESIZE(x)        (((uint32_t)(x) & NVMTL_SCRATCH_TMPRING_WAVESIZE_MAX) << NVMTL_SCRATCH_TMPRING_WAVESIZE_SHIFT)
#define NVMTL_SCRATCH_TMPRING_G_WAVES(v)         (((uint32_t)(v) >> NVMTL_SCRATCH_TMPRING_WAVES_SHIFT) & NVMTL_SCRATCH_TMPRING_WAVES_MASK)
#define NVMTL_SCRATCH_TMPRING_G_WAVESIZE(v)      (((uint32_t)(v) >> NVMTL_SCRATCH_TMPRING_WAVESIZE_SHIFT) & NVMTL_SCRATCH_TMPRING_WAVESIZE_MAX)

/* Scratch address and granule constants */
#define NVMTL_SCRATCH_GRANULE_BYTES              256u
#define NVMTL_SCRATCH_GRANULE_SHIFT              8u
#define NVMTL_SCRATCH_ALIGN_BYTES                256u
#define NVMTL_SCRATCH_BASE_HI_MASK               0xFFu
#define NVMTL_SCRATCH_GFX_BASE_REG_MASK          0xFFFFFFFFu
#define NVMTL_SCRATCH_MAX_STRIDE_FIELD           0x7FFFu
#define NVMTL_SCRATCH_MAX_STRIDE_BYTES           (NVMTL_SCRATCH_MAX_STRIDE_FIELD << NVMTL_SCRATCH_GRANULE_SHIFT) /* 8,388,352 B */

/* ---- GFX11 PM4 packet constants used for scratch programming ------------------------------------------------- */
#define NVMTL_SCRATCH_PKT3_TYPE3                 3u
#define NVMTL_SCRATCH_PKT3_OP_SET_CONTEXT_REG    0x69u
#define NVMTL_SCRATCH_PKT3_OP_SET_SH_REG         0x76u
#define NVMTL_SCRATCH_PKT3_SHADER_TYPE_BIT       0x2u /* PKT3_SHADER_TYPE_S(1) on MEC streams */

#define NVMTL_SCRATCH_PKT3_HDR(op, payload_dwords) \
    (((NVMTL_SCRATCH_PKT3_TYPE3 << 30) | \
      (((uint32_t)(op) & 0xFFu) << 8) | \
      ((((uint32_t)(payload_dwords) - 1u) & 0x3FFFu) << 16)))

#define NVMTL_SCRATCH_PKT3_SET_CONTEXT_REG_N4 \
    NVMTL_SCRATCH_PKT3_HDR(NVMTL_SCRATCH_PKT3_OP_SET_CONTEXT_REG, 4u)                         /* 0xC0036900 */
#define NVMTL_SCRATCH_PKT3_SET_SH_REG_N3_MEC \
    (NVMTL_SCRATCH_PKT3_HDR(NVMTL_SCRATCH_PKT3_OP_SET_SH_REG, 3u) | NVMTL_SCRATCH_PKT3_SHADER_TYPE_BIT) /* 0xC0027602 */
#define NVMTL_SCRATCH_PKT3_SET_SH_REG_N2_MEC \
    (NVMTL_SCRATCH_PKT3_HDR(NVMTL_SCRATCH_PKT3_OP_SET_SH_REG, 2u) | NVMTL_SCRATCH_PKT3_SHADER_TYPE_BIT) /* 0xC0017602 */

#define NVMTL_SCRATCH_GFX_CONFIG_DWORDS          5u  /* header + index + 3 contiguous context regs */
#define NVMTL_SCRATCH_COMPUTE_CONFIG_DWORDS      7u  /* base pair (4) + TMPRING_SIZE (3) */

/* ---- Phoenix 780M (gfx1103) defaults and bounds -------------------------------------------------------------- */
#define NVMTL_SCRATCH_PHOENIX_MAX_SE             1u
#define NVMTL_SCRATCH_PHOENIX_MAX_CU             12u
#define NVMTL_SCRATCH_PHOENIX_SIMD_PER_CU        2u
#define NVMTL_SCRATCH_PHOENIX_MAX_WAVES_PER_SIMD 16u
#define NVMTL_SCRATCH_PHOENIX_MAX_WAVES \
    (NVMTL_SCRATCH_PHOENIX_MAX_SE * NVMTL_SCRATCH_PHOENIX_MAX_CU * \
     NVMTL_SCRATCH_PHOENIX_SIMD_PER_CU * NVMTL_SCRATCH_PHOENIX_MAX_WAVES_PER_SIMD) /* 384 */

#define NVMTL_SCRATCH_DEFAULT_BUDGET_BYTES       (256ull * 1024ull * 1024ull) /* 256 MiB */
#define NVMTL_SCRATCH_MAX_RETIRED                16u /* matches the 16-slot async ring depth */

/* ---- Status -------------------------------------------------------------------------------------------------- */
typedef enum {
    NVMTL_SCRATCH_OK = 0,
    NVMTL_SCRATCH_ERR_ARG,          /* null pointer or malformed argument */
    NVMTL_SCRATCH_ERR_ALIGN,        /* unaligned, non-256B VA or per-wave size */
    NVMTL_SCRATCH_ERR_WAVES,        /* wave count out of hardware/tmpring range */
    NVMTL_SCRATCH_ERR_WAVESIZE,     /* encoded stride exceeds the 15-bit WAVESIZE field */
    NVMTL_SCRATCH_ERR_OVERFLOW,     /* arithmetic or address-range overflow */
    NVMTL_SCRATCH_ERR_BUDGET,       /* request exceeds the configured scratch budget */
    NVMTL_SCRATCH_ERR_TOO_SMALL,    /* candidate BO smaller than required bytes */
    NVMTL_SCRATCH_ERR_VA_ZERO,      /* scratch base VA has zero low-48 address bits */
    NVMTL_SCRATCH_ERR_ALIAS,        /* candidate VA overlaps a live or deferred BO */
    NVMTL_SCRATCH_ERR_RETIRED_FULL, /* deferred retirement queue is full */
    NVMTL_SCRATCH_ERR_CAPACITY,     /* output PM4 buffer too small (nothing written) */
    NVMTL_SCRATCH_ERR_CONFIG,       /* invalid GPU geometry/budget configuration */
} nvmtl_scratch_status;

const char *nvmtl_scratch_status_name(nvmtl_scratch_status s);

/* ---- GPU geometry -------------------------------------------------------------------------------------------- */
typedef struct {
    uint32_t max_se;                    /* shader engines (Phoenix 780M = 1) */
    uint32_t max_cu;                    /* compute units (Phoenix 780M = 12) */
    uint32_t simd_per_cu;               /* SIMD units per CU (RDNA3 = 2) */
    uint32_t max_waves_per_simd;        /* resident waves per SIMD (RDNA3 = 16) */
    uint32_t wavesize_granularity;      /* bytes (GFX11 = 256) */
    uint32_t wavesize_granularity_shift;/* 8 */
    uint32_t max_wavesize_256b;         /* GFX11 WAVESIZE field max = 0x7FFF */
    uint64_t max_budget_bytes;          /* default = 256 MiB */
} nvmtl_scratch_gpu_info;

/* Fill `out` with the verified Radeon 780M / gfx1103 defaults. */
nvmtl_scratch_status nvmtl_scratch_gpu_info_phoenix(nvmtl_scratch_gpu_info *out);
/* Return total resident wave capacity across all shader engines (384 by default). */
uint32_t nvmtl_scratch_max_waves(const nvmtl_scratch_gpu_info *gpu);

/* ---- Pure per-wave / register encoding helpers --------------------------------------------------------------- */

/* Round a raw per-wave byte requirement up to the GFX11 256-byte granule.
 * Rejects raw==0, raw > NVMTL_SCRATCH_MAX_STRIDE_BYTES (before rounding) or overflow. */
nvmtl_scratch_status nvmtl_scratch_align_wavesize(uint32_t raw_bytes_per_wave,
                                                  uint32_t *aligned_out);

/* Compute Mesa's GFX11 odd-item encoded stride: `aligned_bytes_per_wave | 256`.
 * Rejects zero, unaligned values and strides whose WAVESIZE field exceeds 0x7FFF. */
nvmtl_scratch_status nvmtl_scratch_encoded_stride(uint32_t aligned_bytes_per_wave,
                                                  uint32_t *stride_out);

/* Encode R_0286E8_SPI_TMPRING_SIZE / R_00B860_COMPUTE_TMPRING_SIZE.
 * `bytes_per_wave` must be a non-zero multiple of 256.
 * `requested_waves` == 0 selects the GPU's full resident wave capacity;
 * > capacity is refused fail-closed. GFX11 WAVES is per shader engine. */
nvmtl_scratch_status nvmtl_scratch_encode_tmpring(const nvmtl_scratch_gpu_info *gpu,
                                                  uint32_t bytes_per_wave,
                                                  uint32_t requested_waves,
                                                  uint32_t *tmpring_out,
                                                  uint32_t *waves_enc_out);

/* Compute required backing-BO bytes = total_waves * encoded_stride, with overflow
 * and budget checks. Optional outputs may be NULL. */
nvmtl_scratch_status nvmtl_scratch_required_bytes(const nvmtl_scratch_gpu_info *gpu,
                                                  uint32_t bytes_per_wave,
                                                  uint32_t requested_waves,
                                                  uint64_t *required_out,
                                                  uint32_t *stride_out,
                                                  uint32_t *waves_out);

/* Encode scratch base VA into (LO = va >> 8, HI = (va >> 40) & 0xFF).
 * Rejects zero, non-256B alignment and a VA whose low 48 bits are zero. */
nvmtl_scratch_status nvmtl_scratch_encode_base_va(uint64_t scratch_va,
                                                  uint32_t *base_lo_out,
                                                  uint32_t *base_hi_out);

/* ---- Allocator ----------------------------------------------------------------------------------------------- */
typedef struct {
    int      enabled;                   /* 0 = scratch disabled (TMPRING_SIZE = 0, base = 0) */
    uint64_t va;                        /* 256B-aligned scratch BO GPU VA */
    uint64_t bo_size_bytes;             /* backing BO byte length */
    uint32_t requested_bytes_per_wave;  /* caller's 256B-aligned per-wave request */
    uint32_t requested_waves;           /* caller's requested wave count (0 => hardware max) */
    uint32_t bytes_per_wave;            /* effective encoded per-wave stride bytes */
    uint32_t stride_bytes;              /* encoded odd stride = bytes_per_wave | 256 */
    uint32_t waves;                     /* effective total waves backed by the BO */
    uint32_t waves_per_se;              /* WAVES field value (waves / max_se) */
    uint32_t tmpring_word;              /* exact R_0286E8 / R_00B860 register word */
    uint32_t base_lo;                   /* exact SPI/COMPUTE scratch base LO word */
    uint32_t base_hi;                   /* exact SPI/COMPUTE scratch base HI word */
    int      grew;                      /* 1 if this acquire allocated a new active BO */
} nvmtl_scratch_binding;

typedef struct {
    int      has_active;
    uint64_t va;
    uint64_t size_bytes;
    uint32_t bytes_per_wave;
    uint32_t stride_bytes;
    uint32_t waves;
    uint32_t waves_per_se;
    uint32_t tmpring_word;
    uint32_t base_lo;
    uint32_t base_hi;
    uint64_t bound_fence;               /* latest submission fence referencing this BO */
} nvmtl_scratch_bo;

typedef struct {
    int      used;
    nvmtl_scratch_bo bo;
    uint64_t retire_fence;              /* BO may be released once completed_fence >= this */
} nvmtl_scratch_retired_entry;

typedef struct {
    nvmtl_scratch_gpu_info gpu;
    uint64_t budget_bytes;              /* active budget (default gpu.max_budget_bytes) */
    uint64_t completed_fence;           /* highest fence observed complete */
    int      has_active;
    nvmtl_scratch_bo active;
    nvmtl_scratch_retired_entry retired[NVMTL_SCRATCH_MAX_RETIRED];
    uint32_t retired_count;
    /* telemetry */
    uint64_t peak_active_bytes;
    uint64_t peak_live_bytes;           /* active + pending-retired bytes */
    uint64_t grow_count;
    uint64_t reuse_count;
    uint64_t freed_bo_count;
    uint64_t reject_count;
    uint64_t retired_pending_bytes;
    uint32_t max_waves_seen;
    uint32_t max_stride_bytes_seen;
} nvmtl_scratch_allocator;

typedef struct {
    int      active;
    uint64_t active_va;
    uint64_t active_bytes;
    uint32_t active_stride_bytes;
    uint32_t active_waves;
    uint32_t active_tmpring_word;
    uint32_t retired_pending_count;
    uint64_t retired_pending_bytes;
    uint64_t peak_bytes;
    uint64_t peak_live_bytes;
    uint64_t grow_count;
    uint64_t reuse_count;
    uint64_t freed_bo_count;
    uint64_t reject_count;
    uint32_t max_waves_seen;
    uint32_t max_stride_bytes_seen;
    uint64_t completed_fence;
} nvmtl_scratch_stats;

/* Initialize `a` with Phoenix 780M defaults when `gpu == NULL`; an explicit
 * `gpu` is validated fail-closed. */
nvmtl_scratch_status nvmtl_scratch_init(nvmtl_scratch_allocator *a,
                                        const nvmtl_scratch_gpu_info *gpu);

/* Install a stricter/equal budget (rejects 0 or > gpu.max_budget_bytes). */
nvmtl_scratch_status nvmtl_scratch_set_budget(nvmtl_scratch_allocator *a,
                                              uint64_t budget_bytes);

/* Acquire a scratch binding for a submission.
 *
 *   bytes_per_wave == 0   disables scratch (`out->enabled = 0`, tmpring/base 0)
 *                         without disturbing an existing active BO.
 *   Otherwise:
 *     - If the active BO already satisfies (stride <= active.stride_bytes &&
 *       requested_waves <= active.waves), the high-water BO is reused, its
 *       bound_fence is raised to max(bound_fence, submit_fence), and the
 *       existing TMPRING/base encoding is returned (`grew = 0`). WAVESIZE is
 *       intentionally never shrunk for a live BO.
 *     - Otherwise a new BO must be supplied (candidate_va, candidate_bo_bytes).
 *       The candidate is validated (256B VA alignment, nonzero low-48 address,
 *       bo_size >= required bytes, bo_size <= budget, no VA overlap with the
 *       active BO or any pending-retired BO, retirement queue capacity).
 *       The previous active BO is freed immediately if its bound_fence is
 *       already <= completed_fence, otherwise queued in the deferred
 *       retirement list keyed by its bound_fence.
 */
nvmtl_scratch_status nvmtl_scratch_acquire(nvmtl_scratch_allocator *a,
                                           uint32_t bytes_per_wave,
                                           uint32_t requested_waves,
                                           uint64_t candidate_va,
                                           uint64_t candidate_bo_bytes,
                                           uint64_t submit_fence,
                                           nvmtl_scratch_binding *out);

/* Advance the completed fence and release every retired BO whose retire_fence
 * is <= completed_fence. Monotonic: a lower value never regresses state. */
nvmtl_scratch_status nvmtl_scratch_complete(nvmtl_scratch_allocator *a,
                                            uint64_t completed_fence);

/* Emit the 5-dword GFX11 graphics scratch context sequence:
 *   SET_CONTEXT_REG(0x69, 4) index 0x1BA -> TMPRING_SIZE, BASE_LO, BASE_HI.
 * If `b->enabled == 0`, emits zeros to clear stale RADV scratch state.
 * On any error (including capacity), `out_dwords` is left untouched and
 * `*out_count` (when non-NULL) is 0. */
nvmtl_scratch_status nvmtl_scratch_emit_gfx_config(const nvmtl_scratch_binding *b,
                                                   uint32_t *out_dwords,
                                                   size_t cap_dwords,
                                                   size_t *out_count);

/* Emit the 7-dword GFX11 compute scratch state:
 *   SET_SH_REG(0x76, 3)|S index 0x210 -> BASE_LO, BASE_HI
 *   SET_SH_REG(0x76, 2)|S index 0x218 -> TMPRING_SIZE
 * If `b->enabled == 0`, emits zero base + zero TMPRING_SIZE. */
nvmtl_scratch_status nvmtl_scratch_emit_compute_config(const nvmtl_scratch_binding *b,
                                                       uint32_t *out_dwords,
                                                       size_t cap_dwords,
                                                       size_t *out_count);

void nvmtl_scratch_get_stats(const nvmtl_scratch_allocator *a,
                             nvmtl_scratch_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_NATIVE_SCRATCH_H */
