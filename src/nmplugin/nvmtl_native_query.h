/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_query.h - Standalone pure-C11 GFX11 Occlusion Query
 * (MTLVisibilityResultMode / ZPASS_DONE) and GPU Timestamp / Pipeline-Stat
 * Counter Sample Buffer (MTLCounterSampleBuffer) engine.
 *
 * Scope (Item 190 / P8-5):
 *   - Pure C11, ZERO Vulkan, ZERO RADV, ZERO Mesa runtime, ZERO Objective-C,
 *     ZERO IOKit calls, strictly offline safe.
 *   - Occlusion Queries (MTLVisibilityResultBuffer):
 *       * Manages a bounded 64-bit aligned occlusion result heap where each
 *         query slot stores N_RB (default 4 for Phoenix gfx1103; configurable
 *         1..8) hardware ZPASS_DONE begin/end 64-bit pairs:
 *           slot_stride = rb_count * 16 bytes
 *           begin_va    = base_va + slot * slot_stride + 0   (RB0..RB{n-1} at +16*r)
 *           end_va      = base_va + slot * slot_stride + 8   (RB0..RB{n-1} at +16*r + 8)
 *       * Bit 63 of each 64-bit RB counter is the hardware valid bit; bits [62:0]
 *         hold the 63-bit Z-pass count (Mesa radv_query.c / ac_cmdbuf).
 *       * Begin PM4 sequence:
 *           SET_CONTEXT_REG (0x69) DB_COUNT_CONTROL (0x28004) with
 *             PERFECT_ZPASS_COUNTS=1 | SAMPLE_RATE=0 | ZPASS_ENABLE=1 |
 *             SLICE_EVEN_ENABLE=1 | SLICE_ODD_ENABLE=1
 *           EVENT_WRITE (0x46, 3 payload: ZPASS_DONE(1) | EVENT_INDEX(1),
 *             begin_va_lo, begin_va_hi)
 *       * End PM4 sequence:
 *           EVENT_WRITE (0x46, 3 payload: ZPASS_DONE(1) | EVENT_INDEX(1),
 *             end_va_lo, end_va_hi)
 *           SET_CONTEXT_REG (0x69) DB_COUNT_CONTROL (0x28004) = 0
 *       * Resolve helper supports Counting vs Boolean visibility modes, verifies
 *         valid-bit (bit 63) on every enabled RB (fail-closed if any missing),
 *         and computes exact 63-bit wrap-around deltas `(end - begin) & MASK63`.
 *   - GPU Timestamp & Pipeline-Stat Counter Sample Buffer (MTLCounterSampleBuffer):
 *       * Manages bounded 8-byte-aligned timestamp sample slots (64-bit GPU clock
 *         ticks) and optional pipeline-statistics begin/end pairs (11 x 64-bit
 *         counters per snapshot = 88 bytes, 176 bytes per begin/end pair).
 *       * Timestamp sampling PM4:
 *           PKT3_RELEASE_MEM (0x49, 7 payload, header 0xC0064900):
 *             GFX queue:     EVENT_TYPE=BOTTOM_OF_PIPE_TS (40), EVENT_INDEX=5
 *                            -> w1 = 0x00000528, w2 = DATA_SEL_TIMESTAMP (0x60000000)
 *             Compute queue: EVENT_TYPE=CS_DONE (47), EVENT_INDEX=6 (no GCR on GFX11)
 *                            -> w1 = 0x0000062F, w2 = DATA_SEL_TIMESTAMP (0x60000000)
 *           Never sets PWS_ENABLE=1 when DATA_SEL != 0.
 *       * Pipeline-stat sampling PM4 (GFX queue only):
 *           PKT3_EVENT_WRITE (0x46, 3 payload):
 *             EVENT_TYPE=SAMPLE_PIPELINESTAT (30) | EVENT_INDEX=2, addr_lo, addr_hi.
 *       * Optional PKT3_COPY_DATA (0x40, 5 payload, header 0xC0044000) helper for
 *         copying 64-bit resolved query/counter values between GPUVAs.
 *       * Timestamp resolution converts raw ticks at configurable `gpu_clock_hz`
 *         (default 100 MHz for Phoenix gfx1103) into monotonic nanoseconds using
 *         overflow-safe 128-bit integer arithmetic with optional `(cpu_ns_0, gpu_tick_0)`
 *         calibration anchor and `NVMTL_COUNTER_ERROR_VALUE` (`UINT64_MAX`) sentinel
 *         propagation for unsampled or invalid slots.
 */
#ifndef NVMTL_NATIVE_QUERY_H
#define NVMTL_NATIVE_QUERY_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Limits & hardware constants ------------------------------------------------------------------------------- */

#define NVMTL_QUERY_PHOENIX_RB_COUNT          4u          /* Radeon 780M gfx1103 has 4 render backends */
#define NVMTL_QUERY_MAX_RB_COUNT              8u
#define NVMTL_QUERY_MAX_SLOTS                 65536u
#define NVMTL_QUERY_PHOENIX_CLOCK_HZ          100000000ull /* 100 MHz GPU timestamp counter */
#define NVMTL_COUNTER_ERROR_VALUE             UINT64_MAX   /* MTLCounterErrorValue sentinel */

#define NVMTL_QUERY_ZPASS_VALID_BIT           (1ull << 63)
#define NVMTL_QUERY_ZPASS_COUNT_MASK          0x7FFFFFFFFFFFFFFFull /* 63-bit counter wrap mask */
#define NVMTL_QUERY_OCCLUSION_RB_PAIR_BYTES   16ull /* 8-byte begin + 8-byte end per RB */

#define NVMTL_QUERY_PIPELINESTAT_COUNTERS     11u   /* GFX11 SAMPLE_PIPELINESTAT writes 11 x u64 */
#define NVMTL_QUERY_PIPELINESTAT_SNAP_BYTES   88ull /* 11 * 8 bytes */
#define NVMTL_QUERY_PIPELINESTAT_PAIR_BYTES   176ull /* begin(88B) + end(88B) */

#define NVMTL_QUERY_VA_LOW_LIMIT              (1ull << 47)
#define NVMTL_QUERY_VA_HIGH_BASE              0xFFFF800000000000ull

/* ---- GFX11 PM4 packet & register encodings --------------------------------------------------------------------- */

#define NVMTL_QUERY_PKT3_HEADER(op, payload_dwords) \
    ((3u << 30) | (((uint32_t)(op) & 0xFFu) << 8) | \
     ((((uint32_t)(payload_dwords) - 1u) & 0x3FFFu) << 16))

#define NVMTL_QUERY_PKT3_OP_COPY_DATA         0x40u
#define NVMTL_QUERY_PKT3_OP_EVENT_WRITE       0x46u
#define NVMTL_QUERY_PKT3_OP_RELEASE_MEM       0x49u
#define NVMTL_QUERY_PKT3_OP_SET_CONTEXT_REG   0x69u

#define NVMTL_QUERY_CONTEXT_REG_BASE          0x00028000u
#define NVMTL_QUERY_CTX_IDX(reg)              (((uint32_t)(reg) - NVMTL_QUERY_CONTEXT_REG_BASE) >> 2)

/* DB_COUNT_CONTROL (R_028004, amdgfxregs.h GFX11) */
#define NVMTL_QUERY_R_DB_COUNT_CONTROL        0x00028004u
#define NVMTL_QUERY_S_DB_ZPASS_INCREMENT_DISABLE(x) (((uint32_t)(x) & 0x1u) << 0)
#define NVMTL_QUERY_S_DB_PERFECT_ZPASS_COUNTS(x)    (((uint32_t)(x) & 0x1u) << 1)
#define NVMTL_QUERY_S_DB_SAMPLE_RATE(x)             (((uint32_t)(x) & 0x7u) << 4)
#define NVMTL_QUERY_S_DB_ZPASS_ENABLE(x)            (((uint32_t)(x) & 0x1u) << 7)
#define NVMTL_QUERY_S_DB_SLICE_EVEN_ENABLE(x)       (((uint32_t)(x) & 0x1u) << 8)
#define NVMTL_QUERY_S_DB_SLICE_ODD_ENABLE(x)        (((uint32_t)(x) & 0x1u) << 9)

#define NVMTL_QUERY_DB_COUNT_CONTROL_ENABLE \
    (NVMTL_QUERY_S_DB_PERFECT_ZPASS_COUNTS(1u) | \
     NVMTL_QUERY_S_DB_ZPASS_ENABLE(1u) | \
     NVMTL_QUERY_S_DB_SLICE_EVEN_ENABLE(1u) | \
     NVMTL_QUERY_S_DB_SLICE_ODD_ENABLE(1u))   /* 0x00000382 */
#define NVMTL_QUERY_DB_COUNT_CONTROL_DISABLE  0x00000000u

/* EVENT_WRITE types & indices (sid.h / gfx11.json) */
#define NVMTL_QUERY_EVENT_TYPE(x)             (((uint32_t)(x) & 0x3Fu) << 0)
#define NVMTL_QUERY_EVENT_INDEX(x)            (((uint32_t)(x) & 0x1Fu) << 8)

#define NVMTL_QUERY_EVENT_ZPASS_DONE          1u   /* V_028A90_ZPASS_DONE */
#define NVMTL_QUERY_EVENT_SAMPLE_PIPELINESTAT 30u  /* V_028A90_SAMPLE_PIPELINESTAT */
#define NVMTL_QUERY_EVENT_INDEX_ZPASS_DONE    1u
#define NVMTL_QUERY_EVENT_INDEX_PIPELINESTAT  2u

#define NVMTL_QUERY_EVENT_WORD_ZPASS_DONE \
    (NVMTL_QUERY_EVENT_TYPE(NVMTL_QUERY_EVENT_ZPASS_DONE) | \
     NVMTL_QUERY_EVENT_INDEX(NVMTL_QUERY_EVENT_INDEX_ZPASS_DONE))         /* 0x00000101 */
#define NVMTL_QUERY_EVENT_WORD_PIPELINESTAT \
    (NVMTL_QUERY_EVENT_TYPE(NVMTL_QUERY_EVENT_SAMPLE_PIPELINESTAT) | \
     NVMTL_QUERY_EVENT_INDEX(NVMTL_QUERY_EVENT_INDEX_PIPELINESTAT))       /* 0x0000021E */

/* RELEASE_MEM timestamp packet words (aligned with nvmtl_native_sync.h & submit.cpp) */
#define NVMTL_QUERY_PKT3_RELEASE_MEM_N7 \
    NVMTL_QUERY_PKT3_HEADER(NVMTL_QUERY_PKT3_OP_RELEASE_MEM, 7u)          /* 0xC0064900 */
#define NVMTL_QUERY_W1_BOTTOM_OF_PIPE_TS      0x00000528u /* event 40 (BOTTOM_OF_PIPE_TS), index 5 */
#define NVMTL_QUERY_W1_CS_DONE                0x0000062Fu /* event 47 (CS_DONE), index 6 (no GCR on GFX11) */
#define NVMTL_QUERY_W2_DATA_SEL_TIMESTAMP     0x60000000u /* DATA_SEL=3 (64-bit GPU clock), DST_SEL=MEM, PWS=0 */

/* COPY_DATA packet words (aligned with tools/phxctl/mesboot.c) */
#define NVMTL_QUERY_PKT3_COPY_DATA_N5 \
    NVMTL_QUERY_PKT3_HEADER(NVMTL_QUERY_PKT3_OP_COPY_DATA, 5u)            /* 0xC0044000 */
#define NVMTL_QUERY_COPY_SRC_MEM_TC_L2        2u
#define NVMTL_QUERY_COPY_DST_MEM              5u
#define NVMTL_QUERY_COPY_COUNT_64BIT          (1u << 16)
#define NVMTL_QUERY_COPY_WR_CONFIRM           (1u << 20)
#define NVMTL_QUERY_COPY_FLAGS_MEM64 \
    (NVMTL_QUERY_COPY_SRC_MEM_TC_L2 | (NVMTL_QUERY_COPY_DST_MEM << 8) | \
     NVMTL_QUERY_COPY_COUNT_64BIT | NVMTL_QUERY_COPY_WR_CONFIRM)          /* 0x00110502 */

/* Packet dword sizes */
#define NVMTL_QUERY_OCCLUSION_BEGIN_DWORDS    7u /* SET_CONTEXT_REG(3) + EVENT_WRITE(4) */
#define NVMTL_QUERY_OCCLUSION_END_DWORDS      7u /* EVENT_WRITE(4) + SET_CONTEXT_REG(3) */
#define NVMTL_QUERY_TIMESTAMP_DWORDS          8u /* RELEASE_MEM(8) */
#define NVMTL_QUERY_PIPELINESTAT_DWORDS       4u /* EVENT_WRITE(4) */
#define NVMTL_QUERY_COPY_DATA_DWORDS          6u /* COPY_DATA(6) */

/* ---- Status codes ---------------------------------------------------------------------------------------------- */

typedef enum {
    NVMTL_QUERY_OK = 0,
    NVMTL_QUERY_ERR_ARG = -22,          /* NULL pointer, invalid enum, zero clock, bad RB mask */
    NVMTL_QUERY_ERR_RANGE = -34,        /* slot index or range out of bounds / overflow */
    NVMTL_QUERY_ERR_ALIGN = -14,        /* VA non-canonical, zero, or misaligned */
    NVMTL_QUERY_ERR_OVERFLOW = -84,     /* PM4 output buffer too small or arithmetic overflow */
    NVMTL_QUERY_ERR_NOT_READY = -11,    /* ZPASS_DONE valid bit (bit 63) missing on an active RB */
    NVMTL_QUERY_ERR_DOMAIN = -45,       /* unsupported queue domain (e.g. pipelinestat on compute) */
    NVMTL_QUERY_ERR_STATE = -1          /* invalid query state (e.g. begin while already active) */
} nvmtl_query_status;

const char *nvmtl_query_status_name(nvmtl_query_status st);

/* ---- Enums ----------------------------------------------------------------------------------------------------- */

/* Metal MTLVisibilityResultMode */
typedef enum {
    NVMTL_VISIBILITY_DISABLED = 0,
    NVMTL_VISIBILITY_BOOLEAN = 1,       /* resolves to 0 or 1 */
    NVMTL_VISIBILITY_COUNTING = 2       /* resolves to exact total passing sample count */
} nvmtl_visibility_mode;

typedef enum {
    NVMTL_QUERY_QUEUE_GFX = 0,
    NVMTL_QUERY_QUEUE_COMPUTE = 1
} nvmtl_query_queue_kind;

/* GFX11 SAMPLE_PIPELINESTAT 11 x u64 counter order (Mesa radv_query.c) */
typedef enum {
    NVMTL_PSTAT_PS_INVOCATIONS = 0,
    NVMTL_PSTAT_C_PRIMITIVES = 1,
    NVMTL_PSTAT_C_INVOCATIONS = 2,
    NVMTL_PSTAT_VS_INVOCATIONS = 3,
    NVMTL_PSTAT_GS_INVOCATIONS = 4,
    NVMTL_PSTAT_GS_PRIMITIVES = 5,
    NVMTL_PSTAT_IA_PRIMITIVES = 6,
    NVMTL_PSTAT_IA_VERTICES = 7,
    NVMTL_PSTAT_HS_INVOCATIONS = 8,
    NVMTL_PSTAT_DS_INVOCATIONS = 9,
    NVMTL_PSTAT_CS_INVOCATIONS = 10
} nvmtl_pipelinestat_index;

/* ---- PM4 output buffer ----------------------------------------------------------------------------------------- */

typedef struct {
    uint32_t *dwords;
    size_t    capacity_dwords;
    size_t    count_dwords;
} nvmtl_query_pm4_buf;

/* ---- Occlusion Query Heap (MTLVisibilityResultBuffer) ---------------------------------------------------------- */

typedef struct {
    uint64_t base_gpu_va;       /* 8-byte aligned canonical 48-bit GPUVA */
    uint32_t slot_count;        /* 1..NVMTL_QUERY_MAX_SLOTS */
    uint32_t rb_count;          /* 0 -> NVMTL_QUERY_PHOENIX_RB_COUNT (4); 1..8 */
    uint32_t active_rb_mask;    /* 0 -> all rb_count RBs enabled ((1u << rb_count) - 1) */
    uint32_t slot_stride_bytes; /* computed: rb_count * 16 */
    uint64_t total_bytes;       /* computed: slot_count * slot_stride_bytes */
} nvmtl_occlusion_heap;

/* Initialize an occlusion query heap descriptor and validate VA bounds / alignment. */
nvmtl_query_status nvmtl_occlusion_heap_init(nvmtl_occlusion_heap *heap,
                                             uint64_t base_gpu_va,
                                             uint32_t slot_count,
                                             uint32_t rb_count,
                                             uint32_t active_rb_mask);

/* Compute the begin and end GPUVAs for occlusion slot `slot_index`. */
nvmtl_query_status nvmtl_occlusion_slot_vas(const nvmtl_occlusion_heap *heap,
                                            uint32_t slot_index,
                                            uint64_t *begin_va_out,
                                            uint64_t *end_va_out);

/* Emit GFX11 PM4 begin-query (DB_COUNT_CONTROL enable + EVENT_WRITE ZPASS_DONE -> begin_va).
 * Atomic on error: pm4_out->count_dwords unchanged on failure. */
nvmtl_query_status nvmtl_occlusion_emit_begin_pm4(const nvmtl_occlusion_heap *heap,
                                                  uint32_t slot_index,
                                                  nvmtl_query_pm4_buf *pm4_out);

/* Emit GFX11 PM4 end-query (EVENT_WRITE ZPASS_DONE -> end_va + DB_COUNT_CONTROL disable). */
nvmtl_query_status nvmtl_occlusion_emit_end_pm4(const nvmtl_occlusion_heap *heap,
                                                uint32_t slot_index,
                                                nvmtl_query_pm4_buf *pm4_out);

/* Resolve raw multi-RB ZPASS_DONE memory (`raw_slot_bytes`, size >= heap->slot_stride_bytes)
 * for one slot in Boolean or Counting mode.
 * Fails closed with NVMTL_QUERY_ERR_NOT_READY if any active RB is missing bit 63 on either
 * its begin or end word. Handles 63-bit counter wrap-around cleanly. */
nvmtl_query_status nvmtl_occlusion_resolve_slot(const nvmtl_occlusion_heap *heap,
                                                const void *raw_slot_bytes,
                                                size_t raw_slot_len,
                                                nvmtl_visibility_mode mode,
                                                uint64_t *result_out);

/* ---- Timestamp & Pipeline-Stat Counter Sample Buffer (MTLCounterSampleBuffer) ---------------------------------- */

typedef struct {
    uint64_t timestamp_base_va;    /* 8-byte aligned canonical 48-bit GPUVA for timestamp slots */
    uint32_t timestamp_slot_count; /* 1..NVMTL_QUERY_MAX_SLOTS */
    uint64_t gpu_clock_hz;         /* 0 -> NVMTL_QUERY_PHOENIX_CLOCK_HZ (100 MHz) */

    /* Optional pipeline statistics backing memory (0 = disabled) */
    uint64_t pipelinestat_base_va; /* 8-byte aligned canonical 48-bit GPUVA when enabled */
    uint32_t pipelinestat_slot_count; /* 0..NVMTL_QUERY_MAX_SLOTS */
} nvmtl_counter_sample_buffer;

/* Optional host-GPU clock calibration anchor:
 *   resolved_ns = cpu_ns_0 + ticks_to_ns(gpu_tick - gpu_tick_0)  (signed delta clamped/checked). */
typedef struct {
    int      calibrated;     /* 0 => raw GPU monotonic ns from tick 0; 1 => anchored to (cpu_ns_0, gpu_tick_0) */
    uint64_t cpu_ns_0;       /* host monotonic nanoseconds at anchor */
    uint64_t gpu_tick_0;     /* raw GPU clock tick at anchor */
} nvmtl_clock_calibration;

/* Initialize a counter sample buffer descriptor with strict VA/alignment/overflow checks. */
nvmtl_query_status nvmtl_counter_buffer_init(nvmtl_counter_sample_buffer *csb,
                                             uint64_t timestamp_base_va,
                                             uint32_t timestamp_slot_count,
                                             uint64_t gpu_clock_hz,
                                             uint64_t pipelinestat_base_va,
                                             uint32_t pipelinestat_slot_count);

/* Compute the GPUVA of timestamp slot `slot_index`. */
nvmtl_query_status nvmtl_counter_timestamp_va(const nvmtl_counter_sample_buffer *csb,
                                              uint32_t slot_index,
                                              uint64_t *va_out);

/* Compute the begin and end GPUVAs of pipeline-stat slot `slot_index`. */
nvmtl_query_status nvmtl_counter_pipelinestat_vas(const nvmtl_counter_sample_buffer *csb,
                                                  uint32_t slot_index,
                                                  uint64_t *begin_va_out,
                                                  uint64_t *end_va_out);

/* Emit GFX11 RELEASE_MEM 64-bit GPU timestamp write (8 dwords) on GFX or COMPUTE queue. */
nvmtl_query_status nvmtl_counter_emit_timestamp_pm4(const nvmtl_counter_sample_buffer *csb,
                                                    nvmtl_query_queue_kind queue_kind,
                                                    uint32_t slot_index,
                                                    nvmtl_query_pm4_buf *pm4_out);

/* Emit GFX11 SAMPLE_PIPELINESTAT begin (is_end=0) or end (is_end=1) EVENT_WRITE (4 dwords).
 * Graphics queue only; fails NVMTL_QUERY_ERR_DOMAIN on compute queue. */
nvmtl_query_status nvmtl_counter_emit_pipelinestat_pm4(const nvmtl_counter_sample_buffer *csb,
                                                       nvmtl_query_queue_kind queue_kind,
                                                       uint32_t slot_index,
                                                       int is_end,
                                                       nvmtl_query_pm4_buf *pm4_out);

/* Emit GFX11 PKT3_COPY_DATA (6 dwords) copying 64 bits from `src_va` to `dst_va`. */
nvmtl_query_status nvmtl_query_emit_copy_data64_pm4(uint64_t src_va,
                                                    uint64_t dst_va,
                                                    nvmtl_query_pm4_buf *pm4_out);

/* Convert a 64-bit tick delta into nanoseconds using overflow-safe 128-bit math:
 *   ns = floor((delta_ticks * 1e9) / gpu_clock_hz).
 * Returns NVMTL_QUERY_ERR_OVERFLOW if the resulting nanoseconds exceed UINT64_MAX - 1
 * (UINT64_MAX is reserved for NVMTL_COUNTER_ERROR_VALUE). */
nvmtl_query_status nvmtl_query_ticks_to_ns(uint64_t delta_ticks,
                                           uint64_t gpu_clock_hz,
                                           uint64_t *ns_out);

/* Resolve `count` raw 64-bit GPU timestamps from `raw_ticks[0..count-1]` into
 * `resolved_ns_out[0..count-1]`.
 *   - Any slot whose raw tick is `0` (unsampled) or `NVMTL_COUNTER_ERROR_VALUE` (`UINT64_MAX`)
 *     resolves to `NVMTL_COUNTER_ERROR_VALUE`.
 *   - If `calib` is non-NULL and `calib->calibrated != 0`, anchors against `(cpu_ns_0, gpu_tick_0)`
 *     handling both forward and backward (pre-anchor) timestamps without unsigned underflow.
 *     If a calibrated timestamp would underflow below 0 ns or overflow >= UINT64_MAX, that slot
 *     resolves to `NVMTL_COUNTER_ERROR_VALUE`. */
nvmtl_query_status nvmtl_query_resolve_timestamps(const nvmtl_counter_sample_buffer *csb,
                                                  const uint64_t *raw_ticks,
                                                  uint32_t count,
                                                  const nvmtl_clock_calibration *calib,
                                                  uint64_t *resolved_ns_out);

/* Resolve one pipeline-statistics begin/end pair (`raw_pair_bytes`, >= 176 bytes)
 * into 11 unsigned 64-bit counter deltas (with standard 64-bit modular wrap subtraction). */
nvmtl_query_status nvmtl_query_resolve_pipelinestat(const void *raw_pair_bytes,
                                                    size_t raw_pair_len,
                                                    uint64_t deltas_out[NVMTL_QUERY_PIPELINESTAT_COUNTERS]);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_NATIVE_QUERY_H */
