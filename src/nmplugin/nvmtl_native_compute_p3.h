/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_compute_p3.h - Native Compute P3 (Item 180 / P6-3):
 *   1. GFX11 2D & 2D-Array writable storage texture (UAV image store) gating, SRD construction,
 *      and mandatory post-UAV-store L1/L2 coherency (`CS_PARTIAL_FLUSH` + `ACQUIRE_MEM` TCP/GL1/GL2
 *      writeback & invalidate, GCR_CNTL = 0x0000C381).
 *   2. Pure-C11 offline ABI bridge linking AIR -> NIR -> ACO compiled compute metadata (buffers +
 *      2D/2D-array sampled & UAV storage textures + dynamic LDS + atomics + Wave32 pin) directly
 *      into Native Compute P2/P3 PM4 command buffers.
 *   3. Real-world ML/LLM operator dispatch pattern validators & builders modeled after llama.cpp
 *      and MLX compute workloads:
 *        - RMSNorm / Softmax: 2D/1D grid + dynamic Threadgroup LDS reduction (`RSRC2.LDS_SIZE`) +
 *          chained dispatch barrier
 *        - Quantized Matmul / GEMV: multi-buffer read-only weights + output buffer + 2D
 *          `TGID_X/Y_EN` + `TIDIG_COMP_CNT` + Wave32 pin (`RSRC1/RSRC2` invariants)
 *        - Batched Token / MoE Indirect: multiple consecutive `PKT3_DISPATCH_INDIRECT`
 *          (`0xC0021602`, 3-payload 64-bit VA, zero `PKT3_SET_BASE`) + atomic counters + single EOP
 *        - 2D / 2D-Array Image Filter UAV: sampled input SRD + writable storage UAV SRD +
 *          post-UAV-store L1/L2 coherency flush
 *
 * STRICT DEFAULT-OFF SAFETY:
 *   - Default (`NVMTL_COMPUTE_BACKEND` unset or "radv") -> OFF, zero behavior change.
 *   - `NVMTL_NO_NATIVE_COMPUTE=1` kill switch           -> OFF, overrides everything.
 *   - Excluded system processes (`WindowServer`, etc.)  -> OFF, always.
 *   - P3 gate (`NVMTL_COMPUTE_P3=1` + `NVMTL_COMPUTE_BACKEND=native`) -> opt-in only.
 *   - Wave32 compute interlock is never weakened.
 *
 * Pure C11, zero Vulkan/ObjC/IOKit headers, strictly offline verifiable under ASan/UBSan.
 */
#ifndef NVMTL_NATIVE_COMPUTE_P3_H
#define NVMTL_NATIVE_COMPUTE_P3_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "nvmtl_compute_backend.h"
#include "nvmtl_pm4_compute.h"
#include "nvmtl_pm4_gfx11_tex.h"
#include "nvmtl_air_nir_loader.h"
#include "nvmtl_native_compute.h"
#include "nvmtl_native_buf_coh.h"
#include "nvmtl_native_async.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- P3 opt-in capability bits & environment gate --------------------------------------------------------------- */

#define NVMTL_NATIVE_P3_CAP_UAV_TEX2D       (1u << 0)
#define NVMTL_NATIVE_P3_CAP_UAV_TEX2D_ARRAY (1u << 1)
#define NVMTL_NATIVE_P3_CAP_UAV_COHERENCY   (1u << 2)
#define NVMTL_NATIVE_P3_CAP_AIR_P2_ABI      (1u << 3)
#define NVMTL_NATIVE_P3_CAP_LLM_PATTERNS    (1u << 4)
#define NVMTL_NATIVE_P3_CAP_ALL             (NVMTL_NATIVE_P3_CAP_UAV_TEX2D | \
                                             NVMTL_NATIVE_P3_CAP_UAV_TEX2D_ARRAY | \
                                             NVMTL_NATIVE_P3_CAP_UAV_COHERENCY | \
                                             NVMTL_NATIVE_P3_CAP_AIR_P2_ABI | \
                                             NVMTL_NATIVE_P3_CAP_LLM_PATTERNS)

/* GFX11 post-UAV-store coherency GCR bits verified against nvmtl_pm4_compute.h:
 *   GLI_INV(0) | GLK_INV(7) | GLV_INV(8) | GL1_INV(9) | GL2_INV(14) | GL2_WB(15) == 0x0000C381.
 *   TCP/GL1 vector cache invalidate (GLV_INV | GL1_INV) + GL2 writeback/invalidate (GL2_WB | GL2_INV). */
#define NVMTL_P3_UAV_COHERENCY_GCR_CNTL     NVMTL_ACQUIRE_GCR_CNTL /* 0x0000C381u */
#define NVMTL_P3_UAV_COHERENCY_DWORDS       (NVMTL_EVENT_WRITE_DWORDS + NVMTL_ACQUIRE_MEM_DWORDS) /* 10 */

typedef enum {
    NVMTL_NATIVE_P3_REJECT_NONE = 0,
    NVMTL_NATIVE_P3_REJECT_DISABLED,
    NVMTL_NATIVE_P3_REJECT_KILL_SWITCH,
    NVMTL_NATIVE_P3_REJECT_UAV_READ_ONLY,
    NVMTL_NATIVE_P3_REJECT_UAV_TYPE,
    NVMTL_NATIVE_P3_REJECT_UAV_FORMAT_SRGB,
    NVMTL_NATIVE_P3_REJECT_UAV_FORMAT_UNSUPPORTED,
    NVMTL_NATIVE_P3_REJECT_UAV_MSAA,
    NVMTL_NATIVE_P3_REJECT_UAV_MIP,
    NVMTL_NATIVE_P3_REJECT_UAV_ALIGNMENT,
    NVMTL_NATIVE_P3_REJECT_UAV_BOUNDS,
    NVMTL_NATIVE_P3_REJECT_UAV_COHERENCY_MISSING,
    NVMTL_NATIVE_P3_REJECT_AIR_ABI_MISMATCH,
    NVMTL_NATIVE_P3_REJECT_WAVE64_INTERLOCK,
    NVMTL_NATIVE_P3_REJECT_LDS_OVERFLOW,
    NVMTL_NATIVE_P3_REJECT_PATTERN_INVALID,
    NVMTL_NATIVE_P3_REJECT_PRIVATE_NO_VA,
    NVMTL_NATIVE_P3_REJECT_PRIVATE_BOUNDS,
    NVMTL_NATIVE_P3_REJECT_PRIVATE_DESYNC,
    NVMTL_NATIVE_P3_REJECT_TEX_STORAGE_MODE,
    NVMTL_NATIVE_P3_REJECT_REASON_COUNT
} nvmtl_native_p3_reject;

/* Human-readable P3 reject reason name; never NULL. */
const char *nvmtl_native_p3_reject_name(nvmtl_native_p3_reject r);

/* Map a low-level GFX11 UAV validation status into the corresponding P3 reject reason. */
nvmtl_native_p3_reject nvmtl_native_p3_reject_from_uav(nvmtl_gfx11_uav_status st);

/* Pure environment gate for offline testing and runtime opt-in checks.
 * Returns 1 only when:
 *   - kill_env is NOT "1"
 *   - progname is NOT excluded (`WindowServer`, `loginwindow`, `CoreDisplay`, `Dock`, `WindowManager`)
 *   - backend_env is exact "native"
 *   - p3_env is exact "1" */
int nvmtl_native_p3_enabled_env(const char *progname,
                                const char *backend_env,
                                const char *p3_env,
                                const char *kill_env,
                                nvmtl_native_p3_reject *why);

/* Strict live P3 environment gate (Item 197 / P10-1): requires every nvmtl_native_p3_enabled_env()
 * check PLUS the explicit Wave32 compute interlock (`wave_env` == exact "32"). Any unset/Wave64/invalid
 * wave size fails closed with NVMTL_NATIVE_P3_REJECT_WAVE64_INTERLOCK. */
int nvmtl_native_p3_live_enabled_env(const char *progname,
                                     const char *backend_env,
                                     const char *p3_env,
                                     const char *wave_env,
                                     const char *kill_env,
                                     nvmtl_native_p3_reject *why);

/* ---- P3 Live Routing: Private Buffers, 2D-Array UAVs & Async Submit Bridge (Item 197 / P10-1) ------------------- */

/* Validate a bound MTLStorageModePrivate buffer for P3 native compute admission.
 * Fail-closed whenever P3 opt-in is off, size/offset violates NVMTL_NATIVE_P3_PRIVATE_BUF_MAX_BYTES,
 * the buffer lacks a valid aligned VMID B VA/handle/host backing, or coherency was desynchronized.
 * Returns 1 if admitted, 0 on fail-closed refusal (writing *out_reject if non-NULL). */
int nvmtl_native_p3_check_private_buf(int p3_optin, uint64_t buf_size, uint64_t offset,
                                      uint64_t native_va, uint32_t native_handle,
                                      const void *native_host, int coherent,
                                      nvmtl_native_p3_reject *out_reject);

/* Validate a Metal texture for native compute recording under P3 opt-in (admitting bounded Private
 * 2D / 2D-Array textures ONLY when p3_optin == 1). Returns 1 if admitted, 0 on fail-closed refusal. */
int nvmtl_native_p3_check_tex_record(int p3_optin, int is_private, int is_2d_array, uint32_t array_len,
                                     nvmtl_gfx11_tex_format format, uint32_t width, uint32_t height,
                                     uint32_t mips, uint32_t samples, nvmtl_native_p3_reject *out_reject);

/* Populate a Set-0 mixed storage texture entry (2D or 2D-Array UAV) and set dispatch P3 coherency flags
 * (`p3_uav_store`, `p3_uav_trailing_flush`, `uav_writable`, `p3_uav_strict`). When `p3_on == 0`, preserves
 * P2 2D storage behavior byte-for-byte and refuses 2D-Array storage textures fail-closed.
 * Returns 1 on success, 0 on fail-closed refusal (leaving *out_reject populated). */
int nvmtl_native_p3_populate_uav_entry(nvmtl_native_async_set0_entry *e,
                                       nvmtl_native_async_dispatch *ad,
                                       uint32_t binding, uint32_t buffer_index,
                                       nvmtl_gfx11_tex_format format,
                                       uint32_t width, uint32_t height,
                                       uint32_t array_len, uint32_t row_pitch_bytes,
                                       int is_array, int writable, int p3_on,
                                       nvmtl_native_p3_reject *out_reject);

typedef struct {
    uint32_t p3_dispatches;
    uint32_t uav_2d_dispatches;
    uint32_t uav_2d_array_dispatches;
    uint32_t coherency_flushes;
    uint32_t trailing_flushes;
} nvmtl_native_p3_submit_summary;

/* Live P3 async submission router: enforces Wave32 interlock across every dispatch, strictly validates
 * all P3 UAV descriptors (2D & 2D-Array) and trailing flush invariants, delegates to
 * nvmtl_native_async_submit(), and updates process-wide P3 telemetry counters. Fails closed without
 * submitting anything on any violation. */
nvmtl_pm4_status nvmtl_native_p3_async_submit(nvmtl_native_async *rt,
                                              const nvmtl_native_async_submit_desc *desc,
                                              uint32_t n_private_bufs,
                                              nvmtl_native_p3_reject *out_reject,
                                              nvmtl_native_p3_submit_summary *out_summary,
                                              uint64_t *out_seqno);

/* ---- P3 UAV Storage Texture Coherency Emission & Verification --------------------------------------------------- */

/* Emit the exact 10-dword GFX11 post-UAV-store L1/L2 coherency sequence into `cmd`:
 *   1. PKT3_EVENT_WRITE(CS_PARTIAL_FLUSH) (`0xC0004600, 0x0407`)
 *   2. PKT3_ACQUIRE_MEM (`0xC0065800`, GCR_CNTL = `0x0000C381` = GLI/GLK/GLV/GL1/GL2 inv + GL2 wb)
 * Leaves `cmd` untouched on overflow or invalid arguments. */
nvmtl_pm4_status nvmtl_native_p3_emit_uav_coherency(nvmtl_pm4_cmd *cmd);

/* Emit a complete P3 single-IB batch with P2 dynamic LDS + atomics + P3 UAV storage texture post-write
 * coherency. When any dispatch `i` has `p3_meta[i].has_uav_store != 0`:
 *   - validates every UAV descriptor in `p3_meta[i].uavs[0..n_uavs-1]` fail-closed (type, format,
 *     writable, alignment, pitch, slice stride, bounds) before emitting a single dword;
 *   - enforces a post-UAV-store `CS_PARTIAL_FLUSH + ACQUIRE_MEM (0xC381)` before any subsequent
 *     dispatch `i + 1` (even if the caller omitted `barriers[i + 1]`), and appends a trailing
 *     post-UAV-store flush before the 0xFFFF1000 terminator when `p3_meta[i].require_trailing_flush`
 *     is set so subsequent blit/readback/CPU passes always observe fresh image-store writes. */
#define NVMTL_NATIVE_P3_MAX_UAVS_PER_DISPATCH 8u

typedef struct {
    nvmtl_native_p2_dispatch_meta p2;
    uint32_t                      n_uavs;
    nvmtl_gfx11_uav_tex_desc      uavs[NVMTL_NATIVE_P3_MAX_UAVS_PER_DISPATCH];
    int                           has_uav_store;          /* 1 if dispatch executes image_store / tex.write */
    int                           require_trailing_flush; /* 1 to emit post-store flush after final dispatch */
} nvmtl_native_p3_dispatch_meta;

typedef struct {
    nvmtl_native_batch_result base;
    uint32_t                  p3_uav_dispatches;
    uint32_t                  p3_uav_srds_built;
    uint32_t                  p3_uav_coherency_flushes;
    uint32_t                  uav_srds[NVMTL_NATIVE_P3_MAX_UAVS_PER_DISPATCH][8];
    uint32_t                  uav_srd_count;
} nvmtl_native_p3_batch_result;

nvmtl_pm4_status nvmtl_native_submit_batch_p3(const nvmtl_pm4_transport *t, uint32_t ctx_id,
                                              const nvmtl_native_batch_request *req,
                                              const nvmtl_native_p3_dispatch_meta *p3_meta,
                                              nvmtl_native_p3_reject *out_reject,
                                              nvmtl_native_p3_batch_result *out);

/* ---- P3 AIR -> NIR + P2/P3 End-to-End ABI Bridge ---------------------------------------------------------------- */

/* Combines a compiled AIR -> NIR -> ACO compute shader (`compiled`), its runtime buffer/scalar/table
 * bindings (`bindings`), optional P2 dynamic threadgroup LDS + atomic metadata, and optional P3 2D /
 * 2D-Array writable storage UAV descriptors into a validated Stage 1C PM4 dispatch plus materialized
 * Set-0 T#/S# descriptor table (when `compiled->has_textures != 0`).
 *
 * Fail-closed checks performed before touching any output:
 *   - Wave32 pin (`compiled->wave_size == 32`, `RSRC1` valid, NN interlock respected)
 *   - AIR layout integrity (buffers, scalars, overflow arg table, Set-0 T#/S# table offsets & counts)
 *   - Every AIR `access_write == 1` texture slot is validated through `nvmtl_pm4_write_gfx11_uav_tex_srd()`
 *     (rejecting sRGB, MSAA, non-2D/2DArray, read-only, misaligned pitch/slice stride, OOB)
 *   - Dynamic LDS packing + `COMPUTE_PGM_RSRC2.LDS_SIZE` 512-byte block patching (<= 64 KiB)
 *   - Atomics op gate (`nvmtl_native_p2_check_atomic`)
 *   - Final `nvmtl_pm4_stage1c_validate()` check on the emitted dispatch */
typedef struct {
    const nvmtl_air_nir_compiled  *compiled;
    const nvmtl_air_nir_bindings  *bindings;

    /* Optional P2 dynamic LDS & atomics attached to this AIR dispatch. */
    int                            has_dynamic_lds;
    nvmtl_native_p2_lds_state      dynamic_lds;
    nvmtl_native_atomic_op         atomic_op;
    int                            atomic_shared_buffer;
    int                            has_prior_atomic_hazard;
    int                            has_coherency_barrier;

    /* Optional texture/sampler runtime descriptors matching `compiled->tex_slots[0..n_tex_slots-1]`.
     * Required when `compiled->has_textures != 0`. For `access_write == 1` slots, `uav_desc` is
     * validated and encoded via `nvmtl_pm4_write_gfx11_uav_tex_srd()`. */
    uint32_t                       n_tex_bindings;
    struct {
        uint32_t                        kind;      /* NVMTL_AIR_NIR_TEX_KIND_* */
        int                             writable;  /* 1 for UAV storage image */
        nvmtl_gfx11_tex2d_linear_desc   srv_2d;
        nvmtl_gfx11_tex2d_array_linear_desc srv_2d_array;
        nvmtl_gfx11_uav_tex_desc        uav;
        nvmtl_gfx11_sampler_desc        sampler;
    } tex_bindings[NVMTL_AIR_NIR_MAX_TEX_SLOTS];
} nvmtl_native_p3_air_bridge_req;

typedef struct {
    nvmtl_pm4_stage1c_dispatch dispatch;
    uint32_t                   total_lds_bytes;
    uint32_t                   lds_blocks_gfx11;
    uint32_t                   uav_write_slots;
    uint32_t                   srv_read_slots;
    uint32_t                   sampler_slots;
    int                        needs_post_uav_coherency;
    uint32_t                   desc_table_bytes;
    uint8_t                    desc_table[NVMTL_SET0_MIXED_MAX_BYTES];
} nvmtl_native_p3_air_bridge_out;

nvmtl_pm4_status nvmtl_native_p3_air_prepare(const nvmtl_native_p3_air_bridge_req *req,
                                             nvmtl_native_p3_air_bridge_out *out,
                                             nvmtl_native_p3_reject *out_reject,
                                             char *err, size_t err_len);

/* ---- P3 ML/LLM Operator Pattern Validators (llama.cpp / MLX) ---------------------------------------------------- */

typedef enum {
    NVMTL_P3_PATTERN_RMSNORM_SOFTMAX = 1, /* 1D/2D grid + dynamic LDS reduction + chained barrier */
    NVMTL_P3_PATTERN_QUANT_MATMUL    = 2, /* multi-buf weights + output + 2D TGID_X/Y + TIDIG + Wave32 */
    NVMTL_P3_PATTERN_MOE_INDIRECT    = 3, /* >=2 consecutive PKT3_DISPATCH_INDIRECT + atomics + 1 EOP */
    NVMTL_P3_PATTERN_UAV_IMG_FILTER  = 4  /* sampled input SRD + writable 2D/2D-Array UAV + post-write flush */
} nvmtl_native_p3_pattern_kind;

typedef struct {
    nvmtl_native_p3_pattern_kind kind;
    uint32_t                     dispatch_direct_count;
    uint32_t                     dispatch_indirect_count;
    uint32_t                     set_base_count;
    uint32_t                     cs_partial_flush_count;
    uint32_t                     acquire_mem_c381_count;
    uint32_t                     rsrc1_first;
    uint32_t                     rsrc2_first;
    uint32_t                     lds_blocks_max;
    int                          wave32_all_dispatches;
    int                          has_tgid_xy;
    uint32_t                     tidig_comp_cnt;
    int                          has_trailing_uav_flush;
} nvmtl_native_p3_ib_audit;

/* Walk a finalized GFX11 MEC PM4 IB (passing `nvmtl_pm4_validate_ib()`) and extract all P3 audit
 * metrics needed to prove ML/LLM operator invariants offline. */
nvmtl_pm4_status nvmtl_native_p3_audit_ib(const uint32_t *ib, size_t n_dwords,
                                          nvmtl_native_p3_ib_audit *out);

/* Validate an audited IB against one of the four real-world llama.cpp / MLX operator contracts:
 *   - RMSNORM_SOFTMAX: >= 2 dispatches, dynamic LDS blocks > 0 (<= 128), Wave32, >= 1 inter-dispatch
 *                      CS_PARTIAL_FLUSH + ACQUIRE_MEM (0xC381) barrier.
 *   - QUANT_MATMUL:    >= 1 direct dispatch, Wave32, TGID_X_EN | TGID_Y_EN set, TIDIG_COMP_CNT >= 1,
 *                      zero PKT3_SET_BASE.
 *   - MOE_INDIRECT:    >= 2 PKT3_DISPATCH_INDIRECT (0xC0021602), zero PKT3_SET_BASE, Wave32,
 *                      >= 1 CS_PARTIAL_FLUSH + ACQUIRE_MEM (0xC381) barrier.
 *   - UAV_IMG_FILTER:  >= 1 dispatch, Wave32, post-UAV-store CS_PARTIAL_FLUSH + ACQUIRE_MEM (0xC381)
 *                      present (either inter-dispatch or trailing before 0xFFFF1000 tail). */
nvmtl_native_p3_reject nvmtl_native_p3_verify_pattern(nvmtl_native_p3_pattern_kind kind,
                                                      const nvmtl_native_p3_ib_audit *audit);

/* ---- P3 Telemetry ----------------------------------------------------------------------------------------------- */

typedef struct {
    uint64_t dispatches_p3_uav_2d;
    uint64_t dispatches_p3_uav_2d_array;
    uint64_t p3_uav_coherency_flushes;
    uint64_t p3_air_bridge_dispatches;
    uint64_t p3_pattern_verified[5]; /* indexed by nvmtl_native_p3_pattern_kind (1..4) */
    uint64_t p3_rejects[NVMTL_NATIVE_P3_REJECT_REASON_COUNT];
    uint64_t dispatches_p3_live;
    uint64_t p3_private_buf_hits;
    uint64_t p3_private_tex_hits;
    uint64_t p3_trailing_flushes;
} nvmtl_native_p3_stats;

static inline void nvmtl_native_p3_stats_reset(nvmtl_native_p3_stats *s)
{
    if (s) memset(s, 0, sizeof *s);
}

static inline void nvmtl_native_p3_stats_note_reject(nvmtl_native_p3_stats *s, nvmtl_native_p3_reject r)
{
    if (s && r > NVMTL_NATIVE_P3_REJECT_NONE && r < NVMTL_NATIVE_P3_REJECT_REASON_COUNT)
        s->p3_rejects[r]++;
}

/* Process-wide thread-safe live P3 telemetry accessors. */
void nvmtl_native_p3_live_stats_get(nvmtl_native_p3_stats *out);
void nvmtl_native_p3_live_stats_reset(void);
void nvmtl_native_p3_live_stats_note_reject(nvmtl_native_p3_reject r);
void nvmtl_native_p3_live_stats_note_private_tex(uint64_t n);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_COMPUTE_P3_H */
