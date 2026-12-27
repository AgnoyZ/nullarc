/*
 * NullArc native 3D runtime core (Item 331, stage 3D) - unified C ABI.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 * Copyright (c) 2026 NullArc Contributors
 *
 * Independent native 3D runtime object core: Device -> Queue -> CommandBuffer
 * lifecycle, state transitions, per-queue submission sequencing and error
 * propagation. This layer owns runtime objects and queue submission order only.
 *
 * Adjacent layers are reached through typed callbacks supplied by the caller:
 *   - submit provider (injected): performs actual queue submission for one
 *     immutable command buffer payload (Metal frontend / 2N standalone build or
 *     a test double);
 *   - 3F plan ops: validate/retain/release immutable plan handles; the runtime
 *     never parses or mutates plan data;
 *   - 3E resource ops: validate/retain/release generation-tagged opaque resource
 *     handles; the runtime keeps no resource table;
 *   - 3G notify ops: terminal completion/error notification; the runtime keeps
 *     no fences, timelines, events or completion engine.
 *
 * Boundary conventions:
 *   - Existing compatible production types are reused: nvmtl_native_queue_kind
 *     and the compatible negative nvmtl_native_status values.
 *   - Objects and resources use nonzero generation-tagged uint64_t opaque
 *     handles encoded as (generation << 32) | (slot_index + 1), matching the
 *     existing nvmtl_native_bo_info.handle convention. Resources are owned by
 *     the 3E resource layer; this module only validates handle shape and
 *     forwards handles to 3E callbacks.
 *   - A submission is identified by a nonzero uint64_t queue id (equal to the
 *     live queue handle) and a strictly ascending uint64_t sequence per queue
 *     (first accepted submission == 1). Sequence 0 denotes "no sequence
 *     allocated" in terminal error notifications.
 *   - All entry points are thread-safe (serialized through a recursive runtime
 *     lock) and all callbacks are invoked with the runtime lock held; callbacks
 *     may reenter the runtime on the same thread but must not block waiting on
 *     another thread that calls the runtime. A callback must not destroy the
 *     object whose operation is currently executing.
 *
 * No Vulkan/Turnip/RADV, metal2vulkan, LLVM, translator, IOKit, Metal framework
 * or Rust dependency exists in this module.
 */
#ifndef NVMTL_N3D_RUNTIME_H
#define NVMTL_N3D_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_native_device.h" /* nvmtl_native_queue_kind, compatible status values */

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_N3D_RUNTIME_ABI_VERSION        1u
#define NVMTL_N3D_OPS_ABI_VERSION            1u
#define NVMTL_N3D_SUBMIT_REQUEST_ABI_VERSION 1u
#define NVMTL_N3D_RECORD_ABI_VERSION         1u

#define NVMTL_N3D_MAX_RECORDS             32u
#define NVMTL_N3D_MAX_RESOURCES           64u
#define NVMTL_N3D_DEFAULT_MAX_IN_FLIGHT   64u
#define NVMTL_N3D_MAX_IN_FLIGHT_LIMIT     1024u

/* ---- Status codes ----------------------------------------------------------------------------------------------
 * Negative values are compatible with nvmtl_native_status where the values overlap (see the static assertions in
 * nvmtl_n3d_runtime.c). NVMTL_N3D_ERR_STATE uses the unused negative EALREADY value for state-machine misuse
 * (including repeated submit/commit and out-of-order/duplicate completion). */
typedef enum {
    NVMTL_N3D_OK              = 0,
    NVMTL_N3D_ERR_INVALID     = -22, /* EINVAL: malformed argument, handle or record descriptor */
    NVMTL_N3D_ERR_NOMEM       = -12, /* ENOMEM */
    NVMTL_N3D_ERR_BUSY        = -16, /* EBUSY: destroy while live children exist, or queue in-flight limit */
    NVMTL_N3D_ERR_STATE       = -37, /* EALREADY: invalid state transition, repeated commit, bad completion order */
    NVMTL_N3D_ERR_STALE       = -70, /* ESTALE: stale/foreign/destroyed handle */
    NVMTL_N3D_ERR_DEVICE_LOST = -19, /* ENODEV: device lost/quarantined */
    NVMTL_N3D_ERR_TRANSPORT   = -5,  /* EIO: injected submit provider failure */
    NVMTL_N3D_ERR_UNSUPPORTED = -45, /* ENOTSUP: plan layer rejected an immutable plan */
    NVMTL_N3D_ERR_OVERFLOW    = -84, /* EOVERFLOW: capacity/handle/sequence exhaustion */
    NVMTL_N3D_ERR_TIMEOUT     = -60  /* ETIMEDOUT: backend timeout propagated from completion status */
} nvmtl_n3d_status_t;

/* ---- Generation-tagged opaque handles -------------------------------------------------------------------------- */

typedef uint64_t nvmtl_n3d_handle_t;
typedef nvmtl_n3d_handle_t nvmtl_n3d_device_handle_t;
typedef nvmtl_n3d_handle_t nvmtl_n3d_queue_handle_t;
typedef nvmtl_n3d_handle_t nvmtl_n3d_cmdbuf_handle_t;
typedef nvmtl_n3d_handle_t nvmtl_n3d_resource_handle_t;
typedef nvmtl_n3d_handle_t nvmtl_n3d_plan_handle_t;

/* Nonzero queue identifier and per-queue ascending sequence. */
typedef uint64_t nvmtl_n3d_queue_id_t;
typedef uint64_t nvmtl_n3d_submit_seq_t;

typedef struct nvmtl_n3d_submission_id {
    nvmtl_n3d_queue_id_t     queue_id; /* nonzero */
    nvmtl_n3d_submit_seq_t   seq;      /* nonzero for accepted submissions; 0 = not allocated */
} nvmtl_n3d_submission_id_t;

#define NVMTL_N3D_HANDLE_NONE ((nvmtl_n3d_handle_t)0)

static inline uint32_t nvmtl_n3d_handle_generation(nvmtl_n3d_handle_t handle)
{
    return (uint32_t)(handle >> 32);
}

static inline uint32_t nvmtl_n3d_handle_index(nvmtl_n3d_handle_t handle)
{
    return (uint32_t)(handle & 0xFFFFFFFFu);
}

static inline int nvmtl_n3d_handle_is_valid(nvmtl_n3d_handle_t handle)
{
    return handle != 0u && nvmtl_n3d_handle_generation(handle) != 0u &&
           nvmtl_n3d_handle_index(handle) != 0u;
}

/* Make a generation-tagged opaque resource/plan handle in the existing BO handle encoding:
 * (generation << 32) | (slot_index + 1). `generation` must be nonzero and `slot_index` must not be UINT32_MAX. */
static inline nvmtl_n3d_resource_handle_t nvmtl_n3d_resource_handle_make(uint32_t generation,
                                                                         uint32_t slot_index)
{
    if (generation == 0u || slot_index == UINT32_MAX) return NVMTL_N3D_HANDLE_NONE;
    return ((uint64_t)generation << 32) | (uint64_t)(slot_index + 1u);
}

static inline int nvmtl_n3d_resource_handle_is_valid(nvmtl_n3d_resource_handle_t handle)
{
    return nvmtl_n3d_handle_is_valid(handle);
}

static inline int nvmtl_n3d_plan_handle_is_valid(nvmtl_n3d_plan_handle_t handle)
{
    return nvmtl_n3d_handle_is_valid(handle);
}

/* ---- Submission handoff ---------------------------------------------------------------------------------------- */

typedef void (*nvmtl_n3d_complete_fn_t)(void *ctx, nvmtl_n3d_queue_id_t queue_id,
                                        nvmtl_n3d_submit_seq_t seq, int status);

typedef struct nvmtl_n3d_submit_entry {
    nvmtl_n3d_plan_handle_t plan;
    uint64_t payload;                              /* opaque frontend/plan token, forwarded verbatim */
    const nvmtl_n3d_resource_handle_t *resources;  /* valid only during the submit callback */
    uint32_t resource_count;
    uint32_t reserved;
} nvmtl_n3d_submit_entry_t;

typedef struct nvmtl_n3d_submit_request {
    uint32_t abi_version; /* NVMTL_N3D_SUBMIT_REQUEST_ABI_VERSION */
    uint32_t struct_size; /* sizeof(nvmtl_n3d_submit_request_t) */
    nvmtl_n3d_queue_id_t queue_id;
    nvmtl_n3d_submit_seq_t seq;
    nvmtl_native_queue_kind queue_kind;
    nvmtl_n3d_cmdbuf_handle_t cmdbuf;
    const nvmtl_n3d_submit_entry_t *entries;
    uint32_t entry_count;
    /* Completion bridge offered to the submit provider. The provider may call completion_cb from any thread,
     * including synchronously inside submit(), at most once per accepted sequence. completion_cb(NULL, queue_id,
     * seq, status) is equivalent to nvmtl_n3d_queue_complete(queue_id, seq, status). status is a
     * nvmtl_n3d_status_t-compatible int (0 = success, negative = failure). */
    void *completion_ctx;
    nvmtl_n3d_complete_fn_t completion_cb;
    uint32_t reserved[4];
} nvmtl_n3d_submit_request_t;

/* ---- Typed adjacent-layer callback tables (3E / 3F / 3G / submit provider) -------------------------------------- */

/* 3F: immutable plan layer. The runtime never parses or mutates plan data. If retain is supplied, release must be
 * supplied too; retain is paired with exactly one release for each recorded plan. */
typedef struct nvmtl_n3d_plan_ops {
    uint32_t abi_version; /* NVMTL_N3D_OPS_ABI_VERSION */
    uint32_t struct_size; /* sizeof(nvmtl_n3d_plan_ops_t) */
    const char *name;
    void *ctx;
    int (*validate)(void *ctx, nvmtl_n3d_plan_handle_t plan, nvmtl_native_queue_kind queue_kind,
                    char *err, size_t err_len);
    int (*retain)(void *ctx, nvmtl_n3d_plan_handle_t plan);
    void (*release)(void *ctx, nvmtl_n3d_plan_handle_t plan);
    uint32_t reserved[4];
} nvmtl_n3d_plan_ops_t;

/* 3E: resource layer. The runtime keeps no resource table; handles are generation-tagged opaque values owned by
 * 3E and are validated/retained/released exclusively through these callbacks (when supplied). */
typedef struct nvmtl_n3d_resource_ops {
    uint32_t abi_version;
    uint32_t struct_size;
    const char *name;
    void *ctx;
    int (*validate)(void *ctx, nvmtl_n3d_resource_handle_t resource);
    int (*retain)(void *ctx, nvmtl_n3d_resource_handle_t resource);
    void (*release)(void *ctx, nvmtl_n3d_resource_handle_t resource);
    uint32_t reserved[4];
} nvmtl_n3d_resource_ops_t;

/* 3G: completion and notification layer. on_terminal is invoked exactly once per terminal command buffer outcome
 * with status == NVMTL_N3D_OK for success and a negative status for failure. id->seq is 0 when no queue sequence
 * was allocated (encoding error, lost device or rejected submit provider). */
typedef struct nvmtl_n3d_notify_ops {
    uint32_t abi_version;
    uint32_t struct_size;
    const char *name;
    void *ctx;
    void (*on_terminal)(void *ctx, nvmtl_n3d_cmdbuf_handle_t cmdbuf,
                        const nvmtl_n3d_submission_id_t *id,
                        nvmtl_native_queue_kind queue_kind,
                        nvmtl_n3d_status_t status);
    uint32_t reserved[4];
} nvmtl_n3d_notify_ops_t;

/* Injected submit provider (Metal frontend / 2N standalone build / offline test double).
 * submit() returns 0 when the submission is accepted, or a negative nvmtl_n3d_status-compatible error.
 * The request pointer and its entries/resources arrays are valid only for the duration of the call. */
typedef struct nvmtl_n3d_submit_ops {
    uint32_t abi_version;
    uint32_t struct_size;
    const char *name;
    void *ctx;
    int (*submit)(void *ctx, const nvmtl_n3d_submit_request_t *request);
    uint32_t reserved[4];
} nvmtl_n3d_submit_ops_t;

typedef struct nvmtl_n3d_device_config {
    uint32_t abi_version; /* NVMTL_N3D_RUNTIME_ABI_VERSION */
    uint32_t struct_size; /* sizeof(nvmtl_n3d_device_config_t) */
    const char *name;
    nvmtl_n3d_submit_ops_t submit;     /* required; submit.submit != NULL */
    nvmtl_n3d_plan_ops_t plan;         /* optional 3F table (all zero = disabled) */
    nvmtl_n3d_resource_ops_t resource; /* optional 3E table (all zero = disabled) */
    nvmtl_n3d_notify_ops_t notify;     /* optional 3G table (all zero = disabled) */
    uint32_t flags;                    /* must be 0 */
    uint32_t reserved[4];
} nvmtl_n3d_device_config_t;

/* ---- Queue, command buffer and statistics ---------------------------------------------------------------------- */

typedef struct nvmtl_n3d_queue_config {
    uint32_t abi_version;
    uint32_t struct_size;
    nvmtl_native_queue_kind queue_kind; /* NVMTL_NATIVE_QUEUE_GFX or NVMTL_NATIVE_QUEUE_COMPUTE */
    uint32_t max_in_flight;             /* 0 -> NVMTL_N3D_DEFAULT_MAX_IN_FLIGHT; 1..NVMTL_N3D_MAX_IN_FLIGHT_LIMIT */
    uint32_t flags;                     /* must be 0 */
    uint32_t reserved[4];
} nvmtl_n3d_queue_config_t;

typedef struct nvmtl_n3d_queue_info {
    nvmtl_n3d_queue_id_t queue_id;
    nvmtl_native_queue_kind queue_kind;
    uint32_t max_in_flight;
    uint32_t in_flight;
    nvmtl_n3d_submit_seq_t last_submitted_seq;
    nvmtl_n3d_submit_seq_t last_completed_seq;
    uint64_t submitted_count;
    uint64_t completed_count;
    uint64_t failed_count;
    uint64_t rejected_commit_count;
} nvmtl_n3d_queue_info_t;

typedef enum {
    NVMTL_N3D_CMDBUF_STATE_CREATED   = 0,
    NVMTL_N3D_CMDBUF_STATE_RECORDING = 1,
    NVMTL_N3D_CMDBUF_STATE_RECORDED  = 2,
    NVMTL_N3D_CMDBUF_STATE_COMMITTED = 3,
    NVMTL_N3D_CMDBUF_STATE_COMPLETED = 4,
    NVMTL_N3D_CMDBUF_STATE_ERROR     = 5
} nvmtl_n3d_cmdbuf_state_t;

typedef struct nvmtl_n3d_record_desc {
    uint32_t abi_version; /* NVMTL_N3D_RECORD_ABI_VERSION */
    uint32_t struct_size; /* sizeof(nvmtl_n3d_record_desc_t) */
    nvmtl_n3d_plan_handle_t plan; /* required nonzero generation-tagged immutable plan handle */
    uint64_t payload;             /* opaque token forwarded to the submit provider */
    const nvmtl_n3d_resource_handle_t *resources; /* optional generation-tagged 3E handles */
    uint32_t resource_count;
    uint32_t reserved[4];
} nvmtl_n3d_record_desc_t;

typedef struct nvmtl_n3d_stats {
    uint64_t queues_created;
    uint64_t cmdbufs_created;
    uint64_t commits_accepted;
    uint64_t commits_rejected_state;
    uint64_t commits_rejected_lost;
    uint64_t commits_rejected_busy;
    uint64_t submit_calls;
    uint64_t submit_failures;
    uint64_t completions_accepted;
    uint64_t completions_rejected;
    uint64_t notifications_fired;
    uint64_t plans_retained;
    uint64_t plans_released;
    uint64_t resources_retained;
    uint64_t resources_released;
    uint64_t device_lost_latches;
    uint64_t failed_on_lost;
} nvmtl_n3d_stats_t;

/* ---- Human-readable names -------------------------------------------------------------------------------------- */

const char *nvmtl_n3d_status_name(nvmtl_n3d_status_t status);
const char *nvmtl_n3d_cmdbuf_state_name(nvmtl_n3d_cmdbuf_state_t state);

/* ---- Device lifecycle ------------------------------------------------------------------------------------------ */

nvmtl_n3d_status_t nvmtl_n3d_device_create(const nvmtl_n3d_device_config_t *config,
                                           nvmtl_n3d_device_handle_t *out_device,
                                           char *err, size_t err_len);

/* Refuses with NVMTL_N3D_ERR_BUSY while any queue handle created by this device is still live (and therefore
 * while any command buffer or pending submission exists). Repeated destroy returns NVMTL_N3D_ERR_STALE. */
nvmtl_n3d_status_t nvmtl_n3d_device_destroy(nvmtl_n3d_device_handle_t device);

/* Fail-closed device-lost latch. Marks every still-pending submission on every queue of the device as failed in
 * strict FIFO order with `reason` (notifying 3G for each), and rejects subsequent queue/command-buffer work with
 * that status. Idempotent: the first latched reason wins; later calls return NVMTL_N3D_OK without re-notifying. */
nvmtl_n3d_status_t nvmtl_n3d_device_latch_lost(nvmtl_n3d_device_handle_t device,
                                               nvmtl_n3d_status_t reason);

/* Writes the latched status into *out_lost_status (NVMTL_N3D_OK when healthy). */
nvmtl_n3d_status_t nvmtl_n3d_device_lost_status(nvmtl_n3d_device_handle_t device,
                                                nvmtl_n3d_status_t *out_lost_status);

nvmtl_n3d_status_t nvmtl_n3d_device_stats(nvmtl_n3d_device_handle_t device,
                                          nvmtl_n3d_stats_t *out_stats);

/* ---- Queue lifecycle and ordering ------------------------------------------------------------------------------ */

nvmtl_n3d_status_t nvmtl_n3d_queue_create(nvmtl_n3d_device_handle_t device,
                                          const nvmtl_n3d_queue_config_t *config,
                                          nvmtl_n3d_queue_handle_t *out_queue,
                                          char *err, size_t err_len);

/* Refuses with NVMTL_N3D_ERR_BUSY while the queue has pending in-flight submissions or live command buffer
 * handles. A command buffer destroyed while pending keeps the queue busy until it completes/fails. */
nvmtl_n3d_status_t nvmtl_n3d_queue_destroy(nvmtl_n3d_queue_handle_t queue);

/* Returns the nonzero queue id == live queue handle. */
nvmtl_n3d_status_t nvmtl_n3d_queue_get_id(nvmtl_n3d_queue_handle_t queue,
                                          nvmtl_n3d_queue_id_t *out_id);

nvmtl_n3d_status_t nvmtl_n3d_queue_info(nvmtl_n3d_queue_handle_t queue,
                                        nvmtl_n3d_queue_info_t *out_info);

/* Report backend completion for an accepted submission. Completions must arrive in strict FIFO sequence order
 * per queue (seq == last_completed_seq + 1); duplicate, out-of-order, unknown or stale completions are rejected
 * with NVMTL_N3D_ERR_STATE without altering queue/cb state. status must be NVMTL_N3D_OK or a recognized negative
 * nvmtl_n3d_status_t. A completion with NVMTL_N3D_ERR_DEVICE_LOST also latches device loss. */
nvmtl_n3d_status_t nvmtl_n3d_queue_complete(nvmtl_n3d_queue_handle_t queue,
                                            nvmtl_n3d_submit_seq_t seq,
                                            nvmtl_n3d_status_t status);

/* ---- Command buffer state machine ------------------------------------------------------------------------------ */

nvmtl_n3d_status_t nvmtl_n3d_cmdbuf_create(nvmtl_n3d_queue_handle_t queue,
                                           uint32_t flags,
                                           nvmtl_n3d_cmdbuf_handle_t *out_cmdbuf,
                                           char *err, size_t err_len);

/* Invalidates the handle immediately. Pending submissions keep their internal record until completion; an
 * uncommitted or terminal command buffer is released immediately (after active callbacks return). */
nvmtl_n3d_status_t nvmtl_n3d_cmdbuf_destroy(nvmtl_n3d_cmdbuf_handle_t cmdbuf);

/* CREATED -> RECORDING. Fails closed with NVMTL_N3D_ERR_DEVICE_LOST if the device is lost. */
nvmtl_n3d_status_t nvmtl_n3d_cmdbuf_begin(nvmtl_n3d_cmdbuf_handle_t cmdbuf);

/* RECORDING only. Validates the immutable plan handle (shape + 3F validate callback) and every resource handle
 * (shape + 3E validate callback), retains through 3F/3E callbacks when supplied, and appends one record. Any
 * failure during RECORDING records the first error as sticky state and returns it; later record/end/commit calls
 * propagate that sticky status (no submit callback and no queue sequence are consumed). */
nvmtl_n3d_status_t nvmtl_n3d_cmdbuf_record(nvmtl_n3d_cmdbuf_handle_t cmdbuf,
                                           const nvmtl_n3d_record_desc_t *desc);

/* Record an encoding/frontend error without submitting. Allowed in CREATED/RECORDING/RECORDED; the first error
 * is kept as sticky status. Returns NVMTL_N3D_ERR_STATE after commit/terminal states. */
nvmtl_n3d_status_t nvmtl_n3d_cmdbuf_fail(nvmtl_n3d_cmdbuf_handle_t cmdbuf,
                                         nvmtl_n3d_status_t status);

/* RECORDING -> RECORDED. With a sticky error, transitions to RECORDED and returns that error. An empty
 * command buffer (no records, no sticky error) is rejected with NVMTL_N3D_ERR_STATE and stays RECORDING. */
nvmtl_n3d_status_t nvmtl_n3d_cmdbuf_end(nvmtl_n3d_cmdbuf_handle_t cmdbuf);

/* RECORDED only. Repeated commit on any already-committed/terminal command buffer returns
 * NVMTL_N3D_ERR_STATE, invokes no submit callback and consumes no sequence.
 * On success writes the nonzero queue_id and accepted seq to *out_id (optional) and returns NVMTL_N3D_OK.
 * busy: returns NVMTL_N3D_ERR_BUSY and leaves the command buffer RECORDED when the queue in-flight FIFO is full.
 * sticky error / lost device / provider rejection: transitions to ERROR, releases retained references, invokes
 * 3G terminal notification with a failing status and, when no sequence was accepted, id.seq == 0. */
nvmtl_n3d_status_t nvmtl_n3d_cmdbuf_commit(nvmtl_n3d_cmdbuf_handle_t cmdbuf,
                                           nvmtl_n3d_submission_id_t *out_id);

nvmtl_n3d_status_t nvmtl_n3d_cmdbuf_state(nvmtl_n3d_cmdbuf_handle_t cmdbuf,
                                          nvmtl_n3d_cmdbuf_state_t *out_state);

/* Returns the sticky/terminal status (NVMTL_N3D_OK while healthy and not terminal, or the terminal outcome). */
nvmtl_n3d_status_t nvmtl_n3d_cmdbuf_status(nvmtl_n3d_cmdbuf_handle_t cmdbuf,
                                           nvmtl_n3d_status_t *out_status);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_N3D_RUNTIME_H */
