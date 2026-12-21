/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_sync.h - Cross-queue native Metal synchronization foundation:
 * MTLEvent / MTLSharedEvent 64-bit monotonic timeline state machine with
 * fail-closed cycle/self-deadlock detection, intra-queue MTLFence tracking,
 * and GFX11 PM4 packet emitters (RELEASE_MEM, WAIT_REG_MEM / WAIT_REG_MEM64,
 * PWS RELEASE_MEM + ACQUIRE_MEM, EVENT_WRITE CS_PARTIAL_FLUSH + ACQUIRE_MEM).
 *
 * Pure C11, strictly offline: no device, no ring submission, no I/O.
 *
 * GFX11 packet/bitfield provenance (verified against Mesas
 * src/amd/packets/cp_pm4_table_data_gfx11.json, src/amd/common/ac_cmdbuf_cp.c,
 * src/amd/common/sid.h and the repo's proven G1/compute emitters):
 *
 *   PKT3 header: (3u << 30) | (op << 8) | ((payload_dwords - 1) << 16).
 *
 *   RELEASE_MEM (op 0x49, 7 payload dwords, header 0xC0064900):
 *     DW0 event_type[5:0] | wait_sync[7] | event_index[11:8] |
 *         gcr_cntl[24:12] | cache_policy[26:25] | execute[29:28] |
 *         glk_inv[30] | pws_enable[31]
 *     DW1 dst_sel[17:16] | int_sel[26:24] | data_sel[31:29] (2 = 64-bit)
 *     DW2/3 address lo/hi (8-byte aligned 64-bit timeline VA)
 *     DW4/5 data lo/hi (64-bit timeline value)
 *     DW6 int_ctxid = 0
 *     Event index is 5 for *_TS events and 6 for CS_DONE/PS_DONE.
 *     PWS_ENABLE must never be combined with DATA_SEL != 0.
 *     GFX11 does not support GCR cache-flush bits on CS_DONE/PS_DONE; cache
 *     flush flags are only used with CACHE_FLUSH_AND_INV_TS_EVENT (20).
 *
 *   WAIT_REG_MEM (op 0x3C, 6 payload dwords, header 0xC0053C00):
 *     DW0 function[2:0]=5 (GE) | mem_space[5:4]=1 (memory) | operation[7:6]=0
 *         -> 0x15
 *     DW1/2 address lo/hi, DW3 reference (32-bit), DW4 mask (32-bit),
 *     DW5 poll_interval[15:0].
 *
 *   WAIT_REG_MEM64 (op 0x93, 8 payload dwords, header 0xC0079300):
 *     DW0 = 0x15, DW1/2 address lo/hi (8B aligned),
 *     DW3/4 reference 64-bit, DW5/6 mask 64-bit, DW7 poll_interval[15:0].
 *
 *   MTLFence (intra-queue coherency):
 *     GFX:    PWS RELEASE_MEM (FLUSH_AND_INV_CB_DATA_TS | EOP | GLM/GLV/GL1/
 *             GL2 INV + GL2 WB | SEQ_FWD | PWS_ENABLE, 8 dwords) followed by
 *             PWS ACQUIRE_MEM in CP_ME (8 dwords) = 16 dwords.
 *     COMPUTE: EVENT_WRITE(CS_PARTIAL_FLUSH, 2 dwords) followed by ACQUIRE_MEM
 *             with GCR_CNTL 0xC381 (8 dwords) = 10 dwords.
 */
#ifndef NVMTL_NATIVE_SYNC_H
#define NVMTL_NATIVE_SYNC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- GFX11 PM4 opcodes and packet headers --------------------------------------------------------------------- */
#define NVMTL_SYNC_PKT3_HEADER(op, payload_dwords) \
    (((3u << 30) | (((uint32_t)(op) & 0xFFu) << 8) | \
      ((((uint32_t)(payload_dwords) - 1u) & 0x3FFFu) << 16)))

#define NVMTL_SYNC_PKT3_OP_RELEASE_MEM       0x49u
#define NVMTL_SYNC_PKT3_OP_WAIT_REG_MEM      0x3Cu
#define NVMTL_SYNC_PKT3_OP_WAIT_REG_MEM64    0x93u
#define NVMTL_SYNC_PKT3_OP_EVENT_WRITE       0x46u
#define NVMTL_SYNC_PKT3_OP_ACQUIRE_MEM       0x58u

#define NVMTL_SYNC_PKT3_RELEASE_MEM_N7 \
    NVMTL_SYNC_PKT3_HEADER(NVMTL_SYNC_PKT3_OP_RELEASE_MEM, 7u)      /* 0xC0064900 */
#define NVMTL_SYNC_PKT3_WAIT_REG_MEM_N6 \
    NVMTL_SYNC_PKT3_HEADER(NVMTL_SYNC_PKT3_OP_WAIT_REG_MEM, 6u)     /* 0xC0053C00 */
#define NVMTL_SYNC_PKT3_WAIT_REG_MEM64_N8 \
    NVMTL_SYNC_PKT3_HEADER(NVMTL_SYNC_PKT3_OP_WAIT_REG_MEM64, 8u)   /* 0xC0079300 */
#define NVMTL_SYNC_PKT3_EVENT_WRITE_N1 \
    NVMTL_SYNC_PKT3_HEADER(NVMTL_SYNC_PKT3_OP_EVENT_WRITE, 1u)      /* 0xC0004600 */
#define NVMTL_SYNC_PKT3_ACQUIRE_MEM_N7 \
    NVMTL_SYNC_PKT3_HEADER(NVMTL_SYNC_PKT3_OP_ACQUIRE_MEM, 7u)      /* 0xC0065800 */

/* ---- RELEASE_MEM event types, indices, and GCR bitfields ------------------------------------------------------ */
#define NVMTL_SYNC_EVENT_TYPE_CS_PARTIAL_FLUSH          7u
#define NVMTL_SYNC_EVENT_TYPE_CACHE_FLUSH_AND_INV_TS    20u
#define NVMTL_SYNC_EVENT_TYPE_VGT_FLUSH                 36u
#define NVMTL_SYNC_EVENT_TYPE_BOTTOM_OF_PIPE_TS         40u
#define NVMTL_SYNC_EVENT_TYPE_FLUSH_AND_INV_CB_DATA_TS  45u
#define NVMTL_SYNC_EVENT_TYPE_FLUSH_AND_INV_CB_META     46u
#define NVMTL_SYNC_EVENT_TYPE_CS_DONE                   47u
#define NVMTL_SYNC_EVENT_TYPE_PS_DONE                   48u

#define NVMTL_SYNC_EVENT_INDEX_END_OF_PIPE              5u
#define NVMTL_SYNC_EVENT_INDEX_SHADER_DONE              6u
#define NVMTL_SYNC_EVENT_INDEX_PARTIAL_FLUSH            4u

#define NVMTL_SYNC_S_491_EVENT_TYPE(x)    (((uint32_t)(x) & 0x3Fu) << 0)
#define NVMTL_SYNC_S_491_EVENT_INDEX(x)   (((uint32_t)(x) & 0xFu) << 8)
#define NVMTL_SYNC_S_491_GLM_WB(x)        (((uint32_t)(x) & 0x1u) << 12)
#define NVMTL_SYNC_S_491_GLM_INV(x)       (((uint32_t)(x) & 0x1u) << 13)
#define NVMTL_SYNC_S_491_GLV_INV(x)       (((uint32_t)(x) & 0x1u) << 14)
#define NVMTL_SYNC_S_491_GL1_INV(x)       (((uint32_t)(x) & 0x1u) << 15)
#define NVMTL_SYNC_S_491_GL2_INV(x)       (((uint32_t)(x) & 0x1u) << 20)
#define NVMTL_SYNC_S_491_GL2_WB(x)        (((uint32_t)(x) & 0x1u) << 21)
#define NVMTL_SYNC_S_491_SEQ(x)           (((uint32_t)(x) & 0x3u) << 22)
#define NVMTL_SYNC_V_491_SEQ_FORWARD      1u
#define NVMTL_SYNC_S_491_CACHE_POLICY(x)  (((uint32_t)(x) & 0x3u) << 25)
#define NVMTL_SYNC_V_491_CACHE_BYPASS     3u
#define NVMTL_SYNC_S_491_PWS_ENABLE(x)    (((uint32_t)(x) & 0x1u) << 31)

/* RELEASE_MEM timeline event words (PWS_ENABLE = 0, DATA_SEL = 64-bit).
 *   BOTTOM_OF_PIPE_TS: event 40, index 5                      -> 0x00000528
 *   CS_DONE:           event 47, index 6 (no GCR on GFX11)    -> 0x0000062F
 *   EOP cache flush:   event 20, index 5, GLM WB/INV, GL2 WB,
 *                      SEQ forward, cache policy bypass (3)   -> 0x06603514
 *     GFX additionally invalidates GLV, GL1 and GL2            -> 0x0670F514 */
#define NVMTL_SYNC_W1_BOTTOM_OF_PIPE_TS         0x00000528u
#define NVMTL_SYNC_W1_CS_DONE                   0x0000062Fu
#define NVMTL_SYNC_W1_EOP_CACHE_FLUSH_COMPUTE   0x06603514u
#define NVMTL_SYNC_W1_EOP_CACHE_FLUSH_GFX       0x0670F514u

#define NVMTL_SYNC_RELEASE_DATA_SEL_64          0x40000000u /* DST_SEL=MEM, INT_SEL=NONE, DATA_SEL=64-bit */
#define NVMTL_SYNC_SIGNAL_DWORDS                8u

/* ---- WAIT_REG_MEM / WAIT_REG_MEM64 ---------------------------------------------------------------------------- */
#define NVMTL_SYNC_WAIT_FUNC_GE                 5u
#define NVMTL_SYNC_WAIT_MEM_SPACE_MEMORY        1u
#define NVMTL_SYNC_WAIT_CTRL_GE_MEMORY          (NVMTL_SYNC_WAIT_FUNC_GE | (NVMTL_SYNC_WAIT_MEM_SPACE_MEMORY << 4)) /* 0x15 */
#define NVMTL_SYNC_WAIT_POLL_MIN                1u
#define NVMTL_SYNC_WAIT_POLL_MAX                0xFFFFu
#define NVMTL_SYNC_WAIT_POLL_DEFAULT            4u /* Mesa ac_emit_cp_wait_mem */
#define NVMTL_SYNC_WAIT_REG_MEM_DWORDS          7u
#define NVMTL_SYNC_WAIT_REG_MEM64_DWORDS        9u

/* ---- MTLFence PM4 words --------------------------------------------------------------------------------------- */
#define NVMTL_SYNC_EVENT_WRITE_CS_PARTIAL_FLUSH_WORD 0x00000407u /* event 7 | index 4 << 8 */
#define NVMTL_SYNC_PWS_RELEASE_W1_GFX \
    (NVMTL_SYNC_S_491_EVENT_TYPE(NVMTL_SYNC_EVENT_TYPE_FLUSH_AND_INV_CB_DATA_TS) | \
     NVMTL_SYNC_S_491_EVENT_INDEX(NVMTL_SYNC_EVENT_INDEX_END_OF_PIPE) | \
     NVMTL_SYNC_S_491_GLM_WB(1u) | NVMTL_SYNC_S_491_GLM_INV(1u) | \
     NVMTL_SYNC_S_491_GLV_INV(1u) | NVMTL_SYNC_S_491_GL1_INV(1u) | \
     NVMTL_SYNC_S_491_GL2_INV(1u) | NVMTL_SYNC_S_491_GL2_WB(1u) | \
     NVMTL_SYNC_S_491_SEQ(NVMTL_SYNC_V_491_SEQ_FORWARD) | \
     NVMTL_SYNC_S_491_PWS_ENABLE(1u))                        /* 0x8070F52D */
#define NVMTL_SYNC_PWS_ACQUIRE_W1_GFX           0x00022800u /* CP_ME(5)<<11 | PWS_ENA2(1)<<17 */
#define NVMTL_SYNC_PWS_ACQUIRE_W6_GFX           0x80000000u /* PWS_ENA(1)<<31 */
#define NVMTL_SYNC_ACQUIRE_GCR_CNTL_DEFAULT     0x0000C381u
#define NVMTL_SYNC_ACQUIRE_POLL_INTERVAL        0x0000000Au
#define NVMTL_SYNC_FENCE_DWORDS_GFX             16u
#define NVMTL_SYNC_FENCE_DWORDS_COMPUTE         10u

/* ---- Limits --------------------------------------------------------------------------------------------------- */
#define NVMTL_SYNC_MAX_QUEUES                   8u
#define NVMTL_SYNC_MAX_EVENTS                   8u
#define NVMTL_SYNC_MAX_FENCES                   16u
#define NVMTL_SYNC_MAX_PENDING_WAITS            16u /* per queue */
#define NVMTL_SYNC_MAX_SIGNAL_RECORDS           64u /* per event, uncompleted prefix */

/* ---- Status --------------------------------------------------------------------------------------------------- */
typedef enum {
    NVMTL_SYNC_OK = 0,
    NVMTL_SYNC_ERR_ARG,          /* null pointer / bad enum / zero wait value */
    NVMTL_SYNC_ERR_DOMAIN,       /* domain not supported by GFX11 PM4 emitters */
    NVMTL_SYNC_ERR_ALIGN,        /* timeline/fence VA zero or not 8-byte aligned */
    NVMTL_SYNC_ERR_OVERFLOW,     /* PM4 output buffer too small (nothing written) */
    NVMTL_SYNC_ERR_MONOTONIC,    /* signal/host value <= signaled value */
    NVMTL_SYNC_ERR_DEADLOCK,     /* timeline dependency cycle or self-deadlock */
    NVMTL_SYNC_ERR_NOT_FOUND,    /* queue / event / fence id not registered */
    NVMTL_SYNC_ERR_ORDER,        /* retire out of order / fence wait before update */
    NVMTL_SYNC_ERR_FENCE_SCOPE,  /* MTLFence used from a different queue */
    NVMTL_SYNC_ERR_CAPACITY,     /* fixed table exhausted */
} nvmtl_sync_status;

const char *nvmtl_sync_status_name(nvmtl_sync_status s);
const char *nvmtl_sync_domain_name(uint32_t domain);

/* ---- Queue domains -------------------------------------------------------------------------------------------- */
typedef enum {
    NVMTL_SYNC_DOMAIN_GFX = 0,
    NVMTL_SYNC_DOMAIN_COMPUTE = 1,
    NVMTL_SYNC_DOMAIN_SDMA = 2,
    NVMTL_SYNC_DOMAIN_VCN = 3,
} nvmtl_sync_domain;

/* 1 for GFX/COMPUTE (GFX11 PM4 emit supported), 0 for SDMA/VCN or unknown. */
int nvmtl_sync_domain_supports_pm4(uint32_t domain);

/* ---- Signal types --------------------------------------------------------------------------------------------- */
typedef enum {
    NVMTL_SYNC_SIGNAL_BOTTOM_OF_PIPE_TS = 0, /* 0x00000528, end-of-pipe timestamp event */
    NVMTL_SYNC_SIGNAL_CS_DONE = 1,           /* 0x0000062F, compute shader completion */
    NVMTL_SYNC_SIGNAL_EOP_CACHE_FLUSH = 2,   /* event 20 + GCR flush (GFX 0x0670F514, COMPUTE 0x06603514) */
} nvmtl_sync_signal_type;

/* ---- Pure GFX11 PM4 emitters ---------------------------------------------------------------------------------- */
/* Atomic on error: output buffer is untouched and *out_count (if non-NULL) is 0. */

/* Emit 8-dword RELEASE_MEM writing 64-bit `value` to 8-byte aligned `timeline_va`. */
nvmtl_sync_status nvmtl_sync_emit_signal_pm4(nvmtl_sync_domain domain,
                                             nvmtl_sync_signal_type type,
                                             uint64_t timeline_va,
                                             uint64_t value,
                                             uint32_t *out_dwords,
                                             size_t cap_dwords,
                                             size_t *out_count);

/* Emit WAIT_REG_MEM (7 dwords) when `ref_value` and high mask bits fit in 32
 * bits, otherwise WAIT_REG_MEM64 (9 dwords), polling until (mem & mask64) >=
 * ref_value (FUNCTION=GE, MEM_SPACE=memory). `poll_interval` must be 1..65535. */
nvmtl_sync_status nvmtl_sync_emit_wait_pm4(nvmtl_sync_domain domain,
                                           uint64_t timeline_va,
                                           uint64_t ref_value,
                                           uint64_t mask64,
                                           uint32_t poll_interval,
                                           uint32_t *out_dwords,
                                           size_t cap_dwords,
                                           size_t *out_count);

/* Emit the intra-queue MTLFence packet sequence:
 *   GFX     : 16 dwords (PWS RELEASE_MEM + PWS ACQUIRE_MEM in CP_ME)
 *   COMPUTE : 10 dwords (EVENT_WRITE CS_PARTIAL_FLUSH + ACQUIRE_MEM 0xC381) */
nvmtl_sync_status nvmtl_sync_emit_fence_pm4(nvmtl_sync_domain domain,
                                            uint32_t *out_dwords,
                                            size_t cap_dwords,
                                            size_t *out_count);

/* ---- Timeline / fence state machine --------------------------------------------------------------------------- */
typedef struct {
    int      used;
    uint32_t queue_idx;
    uint64_t value;
} nvmtl_sync_signal_record;

typedef struct {
    int      used;
    uint32_t event_id;
    uint64_t required_value;
} nvmtl_sync_wait_entry;

typedef struct {
    uint32_t domain;
    uint32_t pending_wait_count;
    nvmtl_sync_wait_entry pending[NVMTL_SYNC_MAX_PENDING_WAITS];
} nvmtl_sync_queue;

typedef struct {
    int      used;
    uint64_t gpu_va;
    uint64_t signaled_value;
    uint64_t completed_value;
    uint32_t signaling_queue;         /* last queue that enqueued a signal, or UINT32_MAX */
    uint64_t last_signal_by_queue[NVMTL_SYNC_MAX_QUEUES];
    nvmtl_sync_signal_record records[NVMTL_SYNC_MAX_SIGNAL_RECORDS];
    uint32_t record_count;            /* uncompleted signal records, enqueue order */
    uint64_t signal_count;
    uint64_t wait_count;
    uint64_t satisfied_count;
} nvmtl_sync_event;

typedef struct {
    int      used;
    uint64_t gpu_va;
    int      owner_assigned;
    uint32_t owner_queue;
    uint64_t update_count;
    uint64_t wait_count;
} nvmtl_sync_fence;

typedef struct {
    uint32_t queue_count;
    nvmtl_sync_queue queues[NVMTL_SYNC_MAX_QUEUES];
    nvmtl_sync_event events[NVMTL_SYNC_MAX_EVENTS];
    nvmtl_sync_fence fences[NVMTL_SYNC_MAX_FENCES];
    /* telemetry */
    uint64_t signals_total;
    uint64_t waits_total;
    uint64_t waits_satisfied;
    uint64_t host_signals_total;
    uint64_t retires_total;
    uint64_t deadlock_rejections;
    uint64_t monotonic_rejections;
    uint64_t fence_updates_total;
    uint64_t fence_waits_total;
    uint64_t pm4_dwords_emitted;
} nvmtl_sync_engine;

typedef struct {
    uint32_t queue_count;
    uint32_t event_count;
    uint32_t fence_count;
    uint64_t signals_total;
    uint64_t waits_total;
    uint64_t waits_satisfied;
    uint64_t host_signals_total;
    uint64_t retires_total;
    uint64_t deadlock_rejections;
    uint64_t monotonic_rejections;
    uint64_t fence_updates_total;
    uint64_t fence_waits_total;
    uint64_t pm4_dwords_emitted;
} nvmtl_sync_stats;

void nvmtl_sync_engine_init(nvmtl_sync_engine *e);

/* Register a queue in one of the four domains. */
nvmtl_sync_status nvmtl_sync_add_queue(nvmtl_sync_engine *e, nvmtl_sync_domain domain,
                                       uint32_t *queue_idx_out);

/* Register a timeline event / shared event backed by an 8-byte aligned GPU VA. */
nvmtl_sync_status nvmtl_sync_add_event(nvmtl_sync_engine *e, uint64_t gpu_va,
                                       uint32_t *event_id_out);
/* Register an intra-queue MTLFence backed by an 8-byte aligned GPU VA. */
nvmtl_sync_status nvmtl_sync_add_fence(nvmtl_sync_engine *e, uint64_t gpu_va,
                                       uint32_t *fence_id_out);

/* Enqueue a GPU signal of `value` on `event_id` from `queue_idx`.
 * Strictly monotonic (value > signaled_value). Fails ERR_DEADLOCK (and rolls
 * back completely) if the queue already waits on this event or if the new
 * signal would close a cross-queue wait-for cycle. */
nvmtl_sync_status nvmtl_sync_signal(nvmtl_sync_engine *e, uint32_t queue_idx,
                                    uint32_t event_id, uint64_t value);

/* Enqueue a GPU wait for `event_id` >= `value` on `queue_idx` (value > 0).
 * Immediately satisfied (no pending entry) when completed_value >= value or
 * when this queue already signaled >= value earlier in its own program order.
 * Otherwise records a pending wait and fails ERR_DEADLOCK (with rollback) if
 * the resulting wait-for graph contains a cycle (including a self-wait whose
 * only satisfying signal is issued later by the same queue). */
nvmtl_sync_status nvmtl_sync_wait(nvmtl_sync_engine *e, uint32_t queue_idx,
                                  uint32_t event_id, uint64_t value);

/* Complete the earliest uncompleted enqueued signal whose value == value.
 * Advances completed_value, prunes completed signal records, and removes every
 * pending wait across all queues whose required value <= completed_value. */
nvmtl_sync_status nvmtl_sync_retire_signal(nvmtl_sync_engine *e, uint32_t event_id,
                                           uint64_t value);

/* CPU-side MTLSharedEvent signaledValue update: immediately completes `value`
 * (must be > signaled_value), prunes records <= value, and releases pending
 * waits with required <= value. */
nvmtl_sync_status nvmtl_sync_host_signal(nvmtl_sync_engine *e, uint32_t event_id,
                                         uint64_t value);

/* Metal host-side setSignaledValue: completion/advance helper (Wave 11 / W11-NM2):
 *   - value > signaled_value: advances both signaled_value and completed_value (same as host_signal).
 *   - completed_value < value <= signaled_value: retires completed_value to `value`, prunes records
 *     <= value, and releases pending waits (handles RADV-fallback completion of an event already
 *     encoded into a bus session without a false ERR_MONOTONIC rejection).
 *   - value <= completed_value (value > 0): idempotent no-op returning NVMTL_SYNC_OK.
 * Sets *out_advanced to 1 when completed_value advanced (so the caller writes `value` into the
 * mapped sync BO for GPU WAIT_REG_MEM64 visibility), else 0. */
nvmtl_sync_status nvmtl_sync_host_complete_or_signal(nvmtl_sync_engine *e, uint32_t event_id,
                                                     uint64_t value, int *out_advanced);

/* Intra-queue MTLFence state. A fence is bound to the first queue that updates
 * it; updates/waits from any other queue fail ERR_FENCE_SCOPE. A wait before
 * any update fails ERR_ORDER. */
nvmtl_sync_status nvmtl_sync_fence_update(nvmtl_sync_engine *e, uint32_t queue_idx,
                                          uint32_t fence_id);
nvmtl_sync_status nvmtl_sync_fence_wait(nvmtl_sync_engine *e, uint32_t queue_idx,
                                        uint32_t fence_id);

/* Atomic queue-bound wrappers: validate + emit PM4 into a scratch buffer,
 * verify caller capacity, then commit state. On any error the caller's PM4
 * buffer is untouched and *out_count is 0; state is rolled back/unchanged. */
nvmtl_sync_status nvmtl_sync_queue_signal(nvmtl_sync_engine *e, uint32_t queue_idx,
                                          uint32_t event_id, uint64_t value,
                                          nvmtl_sync_signal_type type,
                                          uint32_t *out_dwords, size_t cap_dwords,
                                          size_t *out_count);

nvmtl_sync_status nvmtl_sync_queue_wait(nvmtl_sync_engine *e, uint32_t queue_idx,
                                        uint32_t event_id, uint64_t value,
                                        uint64_t mask64, uint32_t poll_interval,
                                        uint32_t *out_dwords, size_t cap_dwords,
                                        size_t *out_count);

nvmtl_sync_status nvmtl_sync_queue_fence(nvmtl_sync_engine *e, uint32_t queue_idx,
                                         uint32_t fence_id, int is_update,
                                         uint32_t *out_dwords, size_t cap_dwords,
                                         size_t *out_count);

/* Read-only helpers. */
uint32_t nvmtl_sync_pending_wait_count(const nvmtl_sync_engine *e, uint32_t queue_idx);
nvmtl_sync_status nvmtl_sync_get_event_state(const nvmtl_sync_engine *e, uint32_t event_id,
                                             uint64_t *signaled_out, uint64_t *completed_out);
nvmtl_sync_status nvmtl_sync_get_fence_state(const nvmtl_sync_engine *e, uint32_t fence_id,
                                             uint64_t *updates_out, uint64_t *waits_out);
void nvmtl_sync_get_stats(const nvmtl_sync_engine *e, nvmtl_sync_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_NATIVE_SYNC_H */
