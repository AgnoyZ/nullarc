/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_cmdsched.h - Standalone GFX + Compute multi-queue native command scheduler
 * (Item 186 / P8-1).
 *
 * Pure C11, completely decoupled from VkQueue/RADV/Vulkan. Built on top of
 * nvmtl_native_device.h:
 *
 *   - Two independent hardware queues (NVMTL_NATIVE_QUEUE_GFX and
 *     NVMTL_NATIVE_QUEUE_COMPUTE), each with its own monotonic 64-bit timeline
 *     fence sequence, dedicated 64-bit EOP fence GPUVA slot, and contiguous
 *     ring IB slab BO of 256-byte (64-dword) aligned slots. In-flight slots are
 *     never overwritten; full rings return NVMTL_NATIVE_ERR_BUSY (backpressure).
 *
 *   - Every submission is validated fail-closed before touching the transport:
 *     non-empty IB, dword limit (user IB + 8-dword trailing EOP fence),
 *     GFX11 PM4 Type-3 framing walk (reject type != 3, reserved opcode 0,
 *     truncated payloads, max-count NOP terminators), and referenced BO handle
 *     validation. Referenced BOs are pinned on submit and unpinned on
 *     completion; a BO unref'd while pinned stays alive until its last pin is
 *     released at retirement.
 *
 *   - Each submission appends a trailing 64-bit RELEASE_MEM EOP fence packet
 *     (8 dwords) writing the new queue sequence to the queue's fence VA:
 *       GFX queue:     header 0xC0064900, w1 0x00400528 (BOTTOM_OF_PIPE_TS /
 *                      END_OF_PIPE / SEQ forward, non-PWS), w2 0x40000000.
 *       Compute queue: header 0xC0064900, w1 0x06603514 (GCR flush/inv),
 *                      w2 0x40000000 (DATA_SEL=64-bit).
 *     Optional cross-queue dependency waits `(dep_queue, dep_seq)` are resolved
 *     through wait_seq before the IB is emitted.
 *
 *   - Bounded per-queue retirement queues store
 *     (submit_seq, ib_slot, pinned BO list, callback, user_ctx). Polling or a
 *     successful wait advances completed_seq, unpins/frees deferred BOs,
 *     recycles slots, and invokes callbacks in strict FIFO sequence order per
 *     queue. Queues retire independently (batched / out-of-order across queues).
 *
 *   - wait_seq() tracks consecutive timeouts per queue; once the configurable
 *     threshold is reached it captures a structured nvmtl_native_hang_diag
 *     snapshot, latches scheduler + device quarantine through
 *     transport.reset_or_quarantine(), and returns NVMTL_NATIVE_ERR_DEVICE_LOST.
 *     All subsequent submit/poll/wait calls fail closed with DEVICE_LOST while
 *     destroy() still releases every pin, ring BO, and fence BO exactly once.
 */
#ifndef NVMTL_NATIVE_CMDSCHED_H
#define NVMTL_NATIVE_CMDSCHED_H

#include "nvmtl_native_device.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Encoding constants ---------------------------------------------------------------------------------------- */

#define NVMTL_NATIVE_EOP_FENCE_DWORDS      8u
#define NVMTL_NATIVE_IB_SLOT_ALIGN_DWORDS  64u  /* 256 B, GFX11 CP/MEC IB start alignment */
#define NVMTL_NATIVE_RELEASE_MEM_HEADER    0xC0064900u /* PKT3(op=0x49 RELEASE_MEM, 7 payload dwords) */
#define NVMTL_NATIVE_GFX_EOP_W1            0x00400528u /* BOTTOM_OF_PIPE_TS(40) | END_OF_PIPE(5)<<8 | SEQ_FORWARD(1)<<22 */
#define NVMTL_NATIVE_MEC_EOP_W1            0x06603514u /* GCR flush/inv SEQ forward, non-PWS (nvmtl_pm4_compute.c) */
#define NVMTL_NATIVE_EOP_W2                0x40000000u /* DATA_SEL(2) = 64-bit data write */

#define NVMTL_NATIVE_SCHED_MAX_RING_SLOTS       64u
#define NVMTL_NATIVE_SCHED_MAX_PINNED_BOS       64u
#define NVMTL_NATIVE_SCHED_MAX_RETIRE_DEPTH     128u
#define NVMTL_NATIVE_SCHED_DEFAULT_RING_SLOTS   8u
#define NVMTL_NATIVE_SCHED_DEFAULT_MAX_IB_DWORDS 4096u
#define NVMTL_NATIVE_SCHED_DEFAULT_PINNED_BOS   32u
#define NVMTL_NATIVE_SCHED_DEFAULT_HANG_THRESHOLD 2u
#define NVMTL_NATIVE_SCHED_DEFAULT_TIMEOUT_NS   1000000000ull /* 1 s */

#define NVMTL_NATIVE_PM4_TYPE3          3u
#define NVMTL_NATIVE_PM4_OP_NOP         0x10u
#define NVMTL_NATIVE_PM4_OP_RELEASE_MEM 0x49u
#define NVMTL_NATIVE_PM4_OP_ACQUIRE_MEM 0x58u

/* ---- Configuration & public types ------------------------------------------------------------------------------ */

typedef enum {
    NVMTL_NATIVE_HANG_REASON_NONE = 0,
    NVMTL_NATIVE_HANG_REASON_WAIT_TIMEOUT = 1,     /* consecutive wait_seq timeouts hit threshold */
    NVMTL_NATIVE_HANG_REASON_TRANSPORT_ERROR = 2,  /* fatal transport error observing the queue */
    NVMTL_NATIVE_HANG_REASON_DEVICE_LOST = 3,      /* device already quarantined externally */
    NVMTL_NATIVE_HANG_REASON_EXPLICIT = 4          /* explicit cmdsched_quarantine() */
} nvmtl_native_hang_reason;

typedef enum {
    NVMTL_NATIVE_ERR_GUARDRAIL_WAVE32 = -1001,
    NVMTL_NATIVE_ERR_GUARDRAIL_UMA_COH = -1002,
    NVMTL_NATIVE_ERR_GUARDRAIL_DISPATCH = -1003,
    NVMTL_NATIVE_ERR_GUARDRAIL_PM4 = -1004
} nvmtl_native_guardrail_error;

typedef struct {
    int enforce_wave32_interlock;
    int enforce_uma_coherency;
    uint32_t max_threads_per_group;
    uint32_t max_waves;
} nvmtl_native_gfx11_guardrail_policy;

typedef struct {
    int is_compute;
    uint32_t wave_size;
    uint32_t threads_per_group;
    uint32_t grid_x, grid_y, grid_z;
    int has_coherency_packet;
    const uint64_t *bo_gpuvas;
    uint32_t n_bo_gpuvas;
} nvmtl_native_guardrail_submission;

const char *nvmtl_native_hang_reason_name(nvmtl_native_hang_reason reason);

typedef struct {
    nvmtl_native_device *device;     /* required, caller-owned device created by nvmtl_native_device_create() */
    uint32_t ring_slot_count;        /* 0 -> 8; 1..64 256-byte-aligned IB slots per queue */
    uint32_t max_ib_dwords;          /* 0 -> min(device cap, 4096); >= 16; includes the 8-dword EOP fence */
    uint32_t max_pinned_bos;         /* 0 -> 32; 1..64 referenced BO handles per submission */
    uint32_t retire_depth;           /* 0 -> ring_slot_count; 1..128 and >= ring_slot_count */
    uint32_t hang_timeout_threshold; /* 0 -> 2; 1..1024 consecutive wait_seq timeouts before quarantine */
    uint64_t default_timeout_ns;     /* 0 -> 1s; used when a wait/dependency passes timeout_ns == 0 */
    uint32_t flags;                  /* reserved, must be 0 */
} nvmtl_native_cmdsched_config;

typedef struct nvmtl_native_cmdsched nvmtl_native_cmdsched;

typedef void (*nvmtl_native_submit_cb)(void *user_ctx, nvmtl_native_queue_kind queue_kind,
                                       uint64_t submit_seq, nvmtl_native_status status);

typedef struct {
    nvmtl_native_queue_kind queue_kind;
    const uint32_t *ib;              /* GFX11 PM4 Type-3 IB dwords (without trailing EOP fence) */
    uint32_t ib_dwords;              /* nonzero; user dwords + 8 <= max_ib_dwords */
    const uint64_t *bo_handles;      /* referenced BOs pinned for the lifetime of this IB */
    uint32_t n_bo_handles;           /* 0..max_pinned_bos; implies bo_handles != NULL when > 0 */
    int has_dependency;              /* optional pre-submit wait on (dep_queue, dep_seq) */
    nvmtl_native_queue_kind dep_queue;
    uint64_t dep_seq;
    uint64_t dep_timeout_ns;         /* 0 -> cfg.default_timeout_ns */
    nvmtl_native_submit_cb callback; /* optional, invoked in strict FIFO order on completion */
    void *user_ctx;
    const nvmtl_native_guardrail_submission *guardrails;
} nvmtl_native_submit_desc;

typedef struct {
    nvmtl_native_queue_kind queue_kind;
    uint64_t fence_bo_handle;
    uint64_t fence_va;               /* 64-bit EOP fence slot (8-byte aligned) */
    uint64_t ring_bo_handle;
    uint64_t ring_va;
    uint64_t ring_bytes;
    uint32_t ring_slot_count;
    uint32_t slot_stride_bytes;      /* multiple of 256 B */
    uint32_t max_ib_dwords;
    uint32_t active_slot_count;      /* slots still owned by in-flight submissions */
    uint32_t pending_retirements;
    uint64_t last_submitted_seq;
    uint64_t completed_seq;
    uint32_t consecutive_timeouts;
    uint64_t ring_wraps;
} nvmtl_native_queue_info;

typedef struct {
    uint64_t gfx_completed_seq;
    uint64_t compute_completed_seq;
    uint32_t gfx_retired;
    uint32_t compute_retired;
    uint32_t callbacks_invoked;
} nvmtl_native_poll_result;

typedef struct {
    nvmtl_native_queue_kind queue_kind;
    uint64_t wait_target_seq;
    uint64_t last_submitted_seq;
    uint64_t last_completed_seq;
    uint64_t stuck_submit_seq;
    uint64_t stuck_ib_va;
    uint32_t stuck_ib_dwords;        /* includes trailing 8-dword EOP fence */
    uint32_t stuck_ib_slot;
    uint32_t pinned_bo_count;        /* pins held by the stuck submission */
    uint32_t pending_pinned_total;   /* pins across all pending retirements on the queue */
    uint32_t consecutive_timeouts;
    uint32_t timeout_threshold;
    uint64_t timeout_ns;
    nvmtl_native_status failure_status;
    nvmtl_native_hang_reason failure_reason;
    char failure_reason_text[64];    /* sanitized fixed description, never contains host data */
} nvmtl_native_hang_diag;

typedef struct {
    uint64_t submits_ok;
    uint64_t submits_rejected;       /* every rejected submit (validation/dep/ring/transport/quarantine) */
    uint64_t reject_empty_ib;
    uint64_t reject_malformed_ib;
    uint64_t reject_oversized_ib;
    uint64_t reject_invalid_bo;
    uint64_t reject_ring_full;
    uint64_t reject_dependency;
    uint64_t reject_quarantined;
    uint64_t submits_fail_transport;
    uint64_t completed_submissions;
    uint64_t callbacks_invoked;
    uint64_t pins_acquired;
    uint64_t pins_released;
    uint64_t wait_ok;
    uint64_t wait_timeouts;
    uint64_t wait_errors;
    uint64_t dependencies_waited;
    uint64_t hang_quarantines;
    uint64_t post_quarantine_rejects;
    uint64_t ring_wraps;             /* global sum of per-queue cursor wraps */
    uint64_t retire_unpin_errors;
    uint64_t retire_slot_errors;
    uint64_t guardrail_rejections;
    nvmtl_native_guardrail_error last_guardrail_rejection;
} nvmtl_native_cmdsched_stats;

/* ---- EOP fence packet emitter ---------------------------------------------------------------------------------- */

/* Writes the 8-dword trailing 64-bit EOP RELEASE_MEM packet for fence_va/fence_seq. Rejects invalid queue,
 * zero/unaligned/non-canonical fence VA, or zero sequence. */
nvmtl_native_status nvmtl_native_emit_eop_fence(nvmtl_native_queue_kind queue_kind,
                                                uint32_t out_dw[NVMTL_NATIVE_EOP_FENCE_DWORDS],
                                                uint64_t fence_va, uint64_t fence_seq);

/* ---- Scheduler lifecycle --------------------------------------------------------------------------------------- */

/* Create/destroy both queues. Allocates one fence BO and one CPU-mapped ring slab BO per queue through the
 * device layer; any allocation failure rolls back every previously allocated BO and returns the status. */
nvmtl_native_status nvmtl_native_cmdsched_create(const nvmtl_native_cmdsched_config *cfg,
                                                 nvmtl_native_cmdsched **out_sched);
void nvmtl_native_cmdsched_destroy(nvmtl_native_cmdsched *sched);

/* ---- Submission, polling, waiting, diagnostics ----------------------------------------------------------------- */

/* Validate, optionally wait on a cross-queue dependency, pin referenced BOs, copy the IB into the next free
 * ring slot, append the trailing EOP fence, and submit through the device transport. On success writes the new
 * monotonic 64-bit sequence to *out_seq. Failures consume no sequence number and leave no pins held. */
nvmtl_native_status nvmtl_native_cmdsched_submit(nvmtl_native_cmdsched *sched,
                                                 const nvmtl_native_submit_desc *desc,
                                                 uint64_t *out_seq);
nvmtl_native_status nvmtl_native_cmdsched_validate_guardrails(
    const nvmtl_native_gfx11_guardrail_policy *policy,
    const nvmtl_native_guardrail_submission *submission,
    const uint32_t *ib, uint32_t ib_dwords);
nvmtl_native_status nvmtl_native_cmdsched_set_guardrails(
    nvmtl_native_cmdsched *sched, const nvmtl_native_gfx11_guardrail_policy *policy);

/* Non-blocking rollup for both queues (GFX then COMPUTE): query fences, retire completed submissions in strict
 * FIFO order, release pins/recycle IB slots, and invoke completion callbacks. */
nvmtl_native_status nvmtl_native_cmdsched_poll_completions(nvmtl_native_cmdsched *sched,
                                                           nvmtl_native_poll_result *out_result);

/* Wait for queue_kind to reach target_seq (must be 1..last_submitted_seq). Consecutive timeouts increment the
 * queue streak; once the threshold is hit a structured hang snapshot is captured, scheduler + device quarantine
 * latch fail-closed, transport.reset_or_quarantine() is invoked, and NVMTL_NATIVE_ERR_DEVICE_LOST is returned.
 * Below threshold a timeout returns NVMTL_NATIVE_ERR_TIMEOUT. Success retires completed entries/callbacks. */
nvmtl_native_status nvmtl_native_cmdsched_wait_seq(nvmtl_native_cmdsched *sched,
                                                   nvmtl_native_queue_kind queue_kind,
                                                   uint64_t target_seq, uint64_t timeout_ns);

/* Explicit quarantine path (same latch/diagnostic behavior as a hang threshold breach). Returns OK when newly
 * latched, or DEVICE_LOST if already quarantined. */
nvmtl_native_status nvmtl_native_cmdsched_quarantine(nvmtl_native_cmdsched *sched,
                                                     nvmtl_native_queue_kind queue_kind,
                                                     uint32_t reason_code);

int nvmtl_native_cmdsched_is_quarantined(const nvmtl_native_cmdsched *sched);

/* Returns 1 and copies the captured hang snapshot if a quarantine/hang occurred; otherwise zeroes out_diag and
 * returns 0. The first snapshot is preserved across subsequent failures. */
int nvmtl_native_cmdsched_get_hang_diag(const nvmtl_native_cmdsched *sched,
                                        nvmtl_native_hang_diag *out_diag);

void nvmtl_native_cmdsched_get_stats(const nvmtl_native_cmdsched *sched,
                                     nvmtl_native_cmdsched_stats *out_stats);
nvmtl_native_status nvmtl_native_cmdsched_get_queue_info(const nvmtl_native_cmdsched *sched,
                                                         nvmtl_native_queue_kind queue_kind,
                                                         nvmtl_native_queue_info *out_info);
uint64_t nvmtl_native_cmdsched_completed_seq(const nvmtl_native_cmdsched *sched,
                                             nvmtl_native_queue_kind queue_kind);
uint64_t nvmtl_native_cmdsched_last_submitted_seq(const nvmtl_native_cmdsched *sched,
                                                  nvmtl_native_queue_kind queue_kind);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_CMDSCHED_H */
