/*
 * Copyright (c) 2026 NullArc Contributors
 * SPDX-License-Identifier: MIT
 *
 * nullarc_native_sync.h - Native 3G submission completion, fences and resource
 * retirement notifications (C ABI v1, pure C11, no runtime/GPU dependencies).
 *
 * Boundary contract (shared with the 3D queue, 3E resource and 3F immutable plan
 * layers; this file owns 3G only):
 *   - Queues are identified by a non-zero uint64_t queue id owned by 3D.
 *   - Every attempted submission reserves a per-queue, strictly increasing,
 *     non-zero uint64_t sequence number (1, 2, ...) from this module.
 *   - Resources are non-zero uint64_t opaque handles with a non-zero generation
 *     in the high 32 bits (see nullarc_native_resource_handle_make()).
 *   - Immutable plans are non-zero uint64_t opaque handles owned by 3F; 0 means
 *     no plan reference.
 *   - The 3E/3F/3D layers are reached only through typed callbacks in
 *     nullarc_native_sync_ops. No callback is invoked while the engine lock is
 *     held, so callbacks may query or submit re-entrantly.
 *
 * State semantics (the four non-terminal/terminal distinctions):
 *   PENDING            reserved sequence, backend submission not confirmed yet.
 *   IN_FLIGHT          backend accepted the submission; completion pending.
 *   IN_FLIGHT_UNKNOWN  a timeout event arrived; GPU may still touch resources.
 *                      NOT terminal: no fence/completion callback fires and no
 *                      resource is retired until an authoritative terminal event
 *                      arrives (late completion, failure, device loss or abort).
 *   SUCCESS            terminal: GPU completed successfully; retire resources
 *                      with state SUCCESS, signal fence, invoke completion once.
 *   UNSUBMITTED        terminal: never submitted to the GPU (backend refusal or
 *                      a pending submission terminated before commit); retire
 *                      resources immediately and notify fence/completion once.
 *   TERMINATED         terminal: failed / device lost / aborted / shutdown;
 *                      retire resources once with the terminal reason, notify
 *                      fence/completion once.
 *
 * Duplicate terminal events (including a duplicate after UNSUBMITTED) are
 * ignored with NULLARC_NATIVE_SYNC_DUPLICATE and never re-fire callbacks or
 * re-retire resources. A repeated timeout while already IN_FLIGHT_UNKNOWN is
 * also ignored as a duplicate.
 *
 * Delivery order for a submission that reaches a terminal state exactly once:
 *   1. ops.resource_retire for each attached resource handle, in request order
 *   2. ops.plan_retire for the plan handle (when non-zero and callback present)
 *   3. submission on_fence callback (if attached)
 *   4. submission on_complete callback (if attached)
 *   5. ops.queue_progress when the queue's contiguous resolved watermark advances
 */
#ifndef NULLARC_NATIVE_SYNC_H
#define NULLARC_NATIVE_SYNC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NULLARC_NATIVE_SYNC_ABI_VERSION               1u
#define NULLARC_NATIVE_SYNC_DEFAULT_MAX_SUBMISSIONS  256u
#define NULLARC_NATIVE_SYNC_MAX_SUBMISSIONS          4096u
#define NULLARC_NATIVE_SYNC_DEFAULT_MAX_RESOURCES    16u
#define NULLARC_NATIVE_SYNC_MAX_RESOURCES            64u
#define NULLARC_NATIVE_SYNC_DEFAULT_MAX_QUEUES       16u
#define NULLARC_NATIVE_SYNC_MAX_QUEUES               64u

typedef uint64_t nullarc_native_queue_id;
typedef uint64_t nullarc_native_resource_handle;
typedef uint64_t nullarc_native_plan_handle;

/* Submission location: non-zero queue id + per-queue increasing sequence number. */
typedef struct {
    uint64_t queue_id;
    uint64_t seq;
} nullarc_native_submission_id;

typedef enum {
    NULLARC_NATIVE_SUBMISSION_PENDING = 0,
    NULLARC_NATIVE_SUBMISSION_IN_FLIGHT = 1,
    NULLARC_NATIVE_SUBMISSION_IN_FLIGHT_UNKNOWN = 2,
    NULLARC_NATIVE_SUBMISSION_SUCCESS = 3,
    NULLARC_NATIVE_SUBMISSION_UNSUBMITTED = 4,
    NULLARC_NATIVE_SUBMISSION_TERMINATED = 5
} nullarc_native_submission_state;

typedef enum {
    NULLARC_NATIVE_REASON_NONE = 0,
    NULLARC_NATIVE_REASON_SUBMIT_REFUSED = 1,   /* UNSUBMITTED */
    NULLARC_NATIVE_REASON_TIMEOUT = 2,          /* IN_FLIGHT_UNKNOWN only */
    NULLARC_NATIVE_REASON_GPU_ERROR = 3,        /* TERMINATED */
    NULLARC_NATIVE_REASON_DEVICE_LOST = 4,      /* TERMINATED */
    NULLARC_NATIVE_REASON_ABORTED = 5,          /* TERMINATED */
    NULLARC_NATIVE_REASON_QUEUE_DESTROYED = 6,  /* TERMINATED */
    NULLARC_NATIVE_REASON_SHUTDOWN = 7          /* TERMINATED */
} nullarc_native_reason;

typedef enum {
    NULLARC_NATIVE_FENCE_PENDING = 0,
    NULLARC_NATIVE_FENCE_IN_FLIGHT_UNKNOWN = 1,
    NULLARC_NATIVE_FENCE_SIGNALED = 2,
    NULLARC_NATIVE_FENCE_UNSUBMITTED = 3,
    NULLARC_NATIVE_FENCE_ERROR = 4
} nullarc_native_fence_state;

typedef enum {
    NULLARC_NATIVE_SYNC_OK = 0,
    NULLARC_NATIVE_SYNC_DUPLICATE = 1,     /* duplicate/late event ignored; no side effect */
    NULLARC_NATIVE_SYNC_ERR_ARG = -1,
    NULLARC_NATIVE_SYNC_ERR_STATE = -2,    /* transition invalid for the current state */
    NULLARC_NATIVE_SYNC_ERR_NOT_FOUND = -3,
    NULLARC_NATIVE_SYNC_ERR_CAPACITY = -4,
    NULLARC_NATIVE_SYNC_ERR_RESOURCE = -5, /* invalid/rejected/duplicate resource handle */
    NULLARC_NATIVE_SYNC_ERR_PLAN = -6,     /* immutable plan rejected by 3F validator */
    NULLARC_NATIVE_SYNC_ERR_SEQ = -7,      /* backend seqno mismatch */
    NULLARC_NATIVE_SYNC_ERR_MEMORY = -8
} nullarc_native_sync_status;

/* ---- Resource handle helpers (generation in bits 63..32, index in 31..0) ---- */

nullarc_native_resource_handle nullarc_native_resource_handle_make(uint32_t index, uint32_t generation);
uint32_t nullarc_native_resource_handle_index(nullarc_native_resource_handle handle);
uint32_t nullarc_native_resource_handle_generation(nullarc_native_resource_handle handle);
int nullarc_native_resource_handle_is_valid(nullarc_native_resource_handle handle);

/* ---- Notification payloads (abi_version/struct_size filled by the library) ---- */

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    uint64_t queue_id;
    uint64_t seq;
    uint64_t backend_seqno;
    uint64_t plan_handle;
    nullarc_native_resource_handle resource; /* 0 for plan retirement */
    uint32_t timed_out_before_resolution;
    uint32_t reserved;
    nullarc_native_submission_state state;
    nullarc_native_reason reason;
} nullarc_native_retirement;

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    uint64_t queue_id;
    uint64_t seq;
    uint64_t backend_seqno;
    uint64_t plan_handle;
    uint32_t resource_count;
    uint32_t timed_out_before_resolution;
    nullarc_native_submission_state state; /* terminal: SUCCESS/UNSUBMITTED/TERMINATED */
    nullarc_native_reason reason;
} nullarc_native_completion_event;

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    uint64_t queue_id;
    uint64_t seq;
    uint64_t backend_seqno;
    uint64_t plan_handle;
    uint32_t timed_out_before_resolution;
    uint32_t reserved;
    nullarc_native_fence_state state; /* query: any state; callback: terminal only */
    nullarc_native_submission_state submission_state;
    nullarc_native_reason reason;
} nullarc_native_fence_info;

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    uint64_t queue_id;
    uint64_t resolved_through_seq;
    uint64_t active_count;
    uint32_t all_success; /* 1 iff every resolved seq in 1..resolved_through_seq was SUCCESS */
    uint32_t reserved;
} nullarc_native_queue_progress;

/* ---- Typed callbacks to/from adjacent layers ---------------------------------- */

typedef int (*nullarc_native_resource_validate_fn)(void *ctx, nullarc_native_resource_handle resource);
typedef int (*nullarc_native_plan_validate_fn)(void *ctx, nullarc_native_plan_handle plan);

typedef void (*nullarc_native_resource_retire_fn)(void *ctx, nullarc_native_resource_handle resource,
                                                  const nullarc_native_retirement *info);
typedef void (*nullarc_native_plan_retire_fn)(void *ctx, nullarc_native_plan_handle plan,
                                              const nullarc_native_retirement *info);
typedef void (*nullarc_native_completion_fn)(void *user, const nullarc_native_completion_event *event);
typedef void (*nullarc_native_fence_fn)(void *user, const nullarc_native_fence_info *info);
typedef void (*nullarc_native_queue_progress_fn)(void *ctx, const nullarc_native_queue_progress *progress);

/* Engine-level callbacks (one shared ctx). 3D supplies queue_progress, 3E supplies
 * validate_resource/resource_retire, 3F supplies validate_plan/plan_retire. Any
 * callback may be NULL except that resource_retire is required to attach resources. */
typedef struct {
    void *ctx;
    nullarc_native_resource_validate_fn validate_resource;
    nullarc_native_resource_retire_fn resource_retire;
    nullarc_native_plan_validate_fn validate_plan;
    nullarc_native_plan_retire_fn plan_retire;
    nullarc_native_queue_progress_fn queue_progress;
    uint32_t reserved[4]; /* must be zero */
} nullarc_native_sync_ops;

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t max_submissions;
    uint32_t max_resources_per_submission;
    uint32_t max_queues;
    uint32_t flags; /* must be zero */
    nullarc_native_sync_ops ops;
} nullarc_native_sync_config;

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    uint64_t queue_id;
    uint64_t plan_handle;
    const nullarc_native_resource_handle *resources;
    uint32_t resource_count;
    uint32_t flags; /* must be zero */
    nullarc_native_completion_fn on_complete;
    void *complete_user;
    nullarc_native_fence_fn on_fence;
    void *fence_user;
} nullarc_native_submit_desc;

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    uint64_t queue_id;
    uint64_t seq;
    uint64_t backend_seqno;
    uint64_t plan_handle;
    uint32_t resource_count;
    uint32_t timed_out_before_resolution;
    nullarc_native_submission_state state;
    nullarc_native_reason reason;
} nullarc_native_submission_info;

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    uint64_t queue_id;
    uint64_t next_seq;
    uint64_t resolved_through_seq;
    uint64_t active_count;
    uint64_t created_total;
    uint64_t submitted_total;
    uint64_t resolved_total;
    uint32_t all_success;
    uint32_t reserved;
} nullarc_native_queue_info;

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    uint64_t submissions_created;
    uint64_t submissions_submitted;
    uint64_t submissions_unsubmitted;
    uint64_t submissions_success;
    uint64_t submissions_terminated;
    uint64_t pending_submissions;
    uint64_t in_flight_submissions;
    uint64_t in_flight_unknown_submissions;
    uint64_t timeouts;
    uint64_t repeated_timeouts;
    uint64_t duplicate_completions;
    uint64_t seq_mismatch_rejections;
    uint64_t device_lost_events;
    uint64_t resource_retire_notifications;
    uint64_t plan_retire_notifications;
    uint64_t fence_notifications;
    uint64_t completion_notifications;
    uint64_t queue_progress_notifications;
} nullarc_native_sync_stats;

typedef struct nullarc_native_sync nullarc_native_sync;

/* ---- Engine lifecycle --------------------------------------------------------- */

void nullarc_native_sync_config_init(nullarc_native_sync_config *config);
void nullarc_native_submit_desc_init(nullarc_native_submit_desc *desc);
nullarc_native_sync *nullarc_native_sync_create(const nullarc_native_sync_config *config);
/* Terminates every non-terminal submission with SHUTDOWN (delivering callbacks once)
 * and frees the engine. Callbacks must not create new submissions during destroy. */
int nullarc_native_sync_destroy(nullarc_native_sync *sync);

/* ---- Submission lifecycle ----------------------------------------------------- */

/* Reserve the next per-queue sequence number and attach callbacks/resources. State PENDING. */
nullarc_native_sync_status nullarc_native_sync_submit_begin(nullarc_native_sync *sync,
                                                            const nullarc_native_submit_desc *desc,
                                                            nullarc_native_submission_id *out_id);
/* PENDING -> IN_FLIGHT after the backend accepted the submission. */
nullarc_native_sync_status nullarc_native_sync_submit_commit(nullarc_native_sync *sync,
                                                             nullarc_native_submission_id id,
                                                             uint64_t backend_seqno);
/* PENDING -> UNSUBMITTED when the backend refused/fallbacked before submission. */
nullarc_native_sync_status nullarc_native_sync_submit_refuse(nullarc_native_sync *sync,
                                                             nullarc_native_submission_id id);

/* ---- Injected completion / timeout / termination events ----------------------- */

nullarc_native_sync_status nullarc_native_sync_event_success(nullarc_native_sync *sync,
                                                             nullarc_native_submission_id id,
                                                             uint64_t backend_seqno);
nullarc_native_sync_status nullarc_native_sync_event_failure(nullarc_native_sync *sync,
                                                             nullarc_native_submission_id id,
                                                             uint64_t backend_seqno,
                                                             nullarc_native_reason reason);
/* IN_FLIGHT -> IN_FLIGHT_UNKNOWN. Timeout never retires resources or fires terminal callbacks. */
nullarc_native_sync_status nullarc_native_sync_event_timeout(nullarc_native_sync *sync,
                                                             nullarc_native_submission_id id);
/* Authoritative device loss: terminally resolves every non-terminal submission. */
nullarc_native_sync_status nullarc_native_sync_event_device_lost(nullarc_native_sync *sync);
nullarc_native_sync_status nullarc_native_sync_terminate_submission(nullarc_native_sync *sync,
                                                                    nullarc_native_submission_id id,
                                                                    nullarc_native_reason reason);
nullarc_native_sync_status nullarc_native_sync_terminate_queue(nullarc_native_sync *sync,
                                                               nullarc_native_queue_id queue_id,
                                                               nullarc_native_reason reason);
nullarc_native_sync_status nullarc_native_sync_terminate_all(nullarc_native_sync *sync,
                                                             nullarc_native_reason reason);

/* ---- Queries / diagnostics ---------------------------------------------------- */

nullarc_native_sync_status nullarc_native_sync_submission_query(nullarc_native_sync *sync,
                                                                nullarc_native_submission_id id,
                                                                nullarc_native_submission_info *out);
nullarc_native_sync_status nullarc_native_sync_fence_query(nullarc_native_sync *sync,
                                                           nullarc_native_submission_id id,
                                                           nullarc_native_fence_info *out);
nullarc_native_sync_status nullarc_native_sync_queue_query(nullarc_native_sync *sync,
                                                           nullarc_native_queue_id queue_id,
                                                           nullarc_native_queue_info *out);
nullarc_native_sync_status nullarc_native_sync_get_stats(nullarc_native_sync *sync,
                                                         nullarc_native_sync_stats *out);

uint32_t nullarc_native_sync_abi_version(void);
const char *nullarc_native_sync_status_name(nullarc_native_sync_status status);
const char *nullarc_native_sync_state_name(nullarc_native_submission_state state);
const char *nullarc_native_sync_reason_name(nullarc_native_reason reason);
const char *nullarc_native_sync_fence_state_name(nullarc_native_fence_state state);
int nullarc_native_sync_state_is_terminal(nullarc_native_submission_state state);

#ifdef __cplusplus
}
#endif

#endif /* NULLARC_NATIVE_SYNC_H */
