/*
 * NullArc - Item 337 native integration C ABI: real 3D runtime + 3E resource
 * manager + 3F immutable plan + 3G sync/completion, bridged with explicit
 * generation-tagged handles, serialized 3E access and decoded completion
 * delivery.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * This module is the glue between the four independent offline layers:
 *   - 3D (nvmtl_n3d_runtime.h): Device / Queue / CommandBuffer lifecycle and
 *     per-queue FIFO completion;
 *   - 3E (nullarc_native_resources.h): Buffer / Texture / Heap ownership,
 *     leases, in-flight pins and retirement;
 *   - 3F (nvmtl_native_plan.h, nvmtl_native_plan_capture.h): immutable command
 *     plans built from real 2I compute / 2L render capture records;
 *   - 3G (nullarc_native_sync.h): per-queue submission sequences, timeout /
 *     duplicate / out-of-order handling, fences and retirement notifications.
 *
 * Only the two outermost leaves are injected by callers/tests:
 *   - the device transport behind nvmtl_native_device (for example the
 *     existing deterministic offline mock transport), and
 *   - backend completion events delivered through the event_* entry points.
 *
 * Everything between (3D/3E/3F/3G and the 2I/2L capture modules) is the real
 * implementation. This is an offline CPU integration boundary only: it does
 * not submit GPU work, does not wire the production Metal frontend, and does
 * not claim hardware or pixel acceptance.
 */
#ifndef NULLARC_NATIVE_INTEGRATION_H
#define NULLARC_NATIVE_INTEGRATION_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_n3d_runtime.h"
#include "nullarc_native_resources.h"
#include "nvmtl_native_plan_capture.h"
#include "nullarc_native_sync.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NULLARC_NATIVE_INTEG_ABI_VERSION 1u

/* Integration-specific negative statuses (do not collide with errno-style
 * layer statuses; functions returning a layer status return that layer's
 * values directly). */
enum {
    NULLARC_NATIVE_INTEG_OK = 0,
    NULLARC_NATIVE_INTEG_ERR_ARG = -100,
    NULLARC_NATIVE_INTEG_ERR_STATE = -101,
    NULLARC_NATIVE_INTEG_ERR_NOMEM = -102,
    NULLARC_NATIVE_INTEG_ERR_BUSY = -103,
    NULLARC_NATIVE_INTEG_ERR_CAPACITY = -104,
    NULLARC_NATIVE_INTEG_ERR_REENTRANT = -105,
    NULLARC_NATIVE_INTEG_ERR_FATAL = -106,
    NULLARC_NATIVE_INTEG_ERR_STALE = -107
};

typedef struct nullarc_native_integration nullarc_native_integration;

/* Outermost transport view of one concrete submission. The transport hook may
 * accept (return 0) or refuse (return non-zero). It may optionally report an
 * opaque backend sequence number through backend_seqno (0 -> use seq). */
typedef struct nullarc_native_integration_submit_info {
    uint32_t abi_version; /* NULLARC_NATIVE_INTEG_ABI_VERSION */
    uint32_t struct_size; /* sizeof(nullarc_native_integration_submit_info_t) */
    uint64_t queue_id;
    uint64_t seq;
    nvmtl_native_queue_kind queue_kind;
    nvmtl_n3d_cmdbuf_handle_t cmdbuf;
    nvmtl_n3d_plan_handle_t plan;
    uint64_t plan_digest;
    const nvmtl_n3d_resource_handle_t *resources; /* wire handles, no duplicates */
    uint32_t resource_count;
    uint32_t reserved;
    uint64_t backend_seqno; /* in/out: 0 means default seq */
} nullarc_native_integration_submit_info_t;

typedef struct nullarc_native_integration_config {
    uint32_t abi_version; /* NULLARC_NATIVE_INTEG_ABI_VERSION */
    uint32_t struct_size; /* sizeof(nullarc_native_integration_config_t) */
    nvmtl_native_device *device; /* required real device layer, caller-owned */

    /* 0 selects the layer defaults. */
    uint32_t max_resources;
    uint32_t max_leases;
    uint32_t max_usage_entries;
    uint32_t max_resource_queues;
    uint32_t max_plans;
    uint32_t max_queues;
    uint32_t max_sync_submissions;
    uint32_t max_sync_resources;
    uint32_t max_sync_queues;

    /* Optional outermost device transport acceptance hook (NULL = accept). */
    int (*transport_submit)(void *ctx, nullarc_native_integration_submit_info_t *info);
    void *transport_ctx;

    /* Notification observers (optional; must not call mutating integration
     * APIs from inside a callback). */
    void *observer_ctx;
    void (*on_resource_reclaimed)(void *ctx, const nullarc_native_res_reclaim_event *event);
    void (*on_sync_completion)(void *ctx, const nullarc_native_completion_event *event);
    void (*on_3d_terminal)(void *ctx, nvmtl_n3d_cmdbuf_handle_t cmdbuf,
                           const nvmtl_n3d_submission_id_t *id,
                           nvmtl_native_queue_kind queue_kind,
                           nvmtl_n3d_status_t status);
    void (*on_queue_progress)(void *ctx, const nullarc_native_queue_progress *progress);
    void (*on_3f_completion)(void *ctx, const nvmtl_native_completion_t *completion);

    uint32_t reserved[4];
} nullarc_native_integration_config_t;

/* One ordered source pass for plan construction. Capture records come from the
 * real 2I (compute) or 2L (render) capture modules; the arrays map their
 * non-zero capture resource ids to 3E resources through wire handles. */
typedef struct nullarc_native_integration_source {
    uint32_t kind; /* NVMTL_NATIVE_PLAN_PASS_COMPUTE or _RENDER */
    uint32_t reserved;
    const nvmtl_air_compute_capture_t *compute_capture;
    const nvmtl_air_render_capture_t *render_capture;
    const uint64_t *capture_resource_ids;
    const nvmtl_n3d_resource_handle_t *resource_handles;
    size_t map_count;
} nullarc_native_integration_source_t;

typedef struct nullarc_native_integration_plan_info {
    uint32_t abi_version;
    uint32_t struct_size;
    nvmtl_n3d_plan_handle_t handle;
    uint64_t digest;
    uint32_t pass_count;
    uint32_t op_count;
    uint32_t resource_count;
    uint32_t compute_passes;
    uint32_t render_passes;
    uint32_t ref_count;
    uint32_t owner_live;
    uint32_t reserved;
} nullarc_native_integration_plan_info_t;

typedef struct nullarc_native_integration_submission_info {
    uint32_t abi_version;
    uint32_t struct_size;
    uint64_t queue_id;
    uint64_t seq;
    uint64_t backend_seqno;
    nvmtl_n3d_cmdbuf_handle_t cmdbuf;
    nvmtl_n3d_plan_handle_t plan;
    nullarc_native_submission_state sync_state;
    nullarc_native_reason sync_reason;
    uint32_t timed_out_before_resolution;
    uint32_t terminal_delivered_to_3d;
    nvmtl_n3d_status_t d3_status;
    uint32_t reserved;
} nullarc_native_integration_submission_info_t;

typedef struct nullarc_native_integration_stats {
    uint64_t three_e_calls;
    uint64_t three_e_max_depth;
    uint64_t three_e_reentry_rejections;
    uint64_t three_e_reclaim_notifications;

    uint64_t plan_ops_validate_calls;
    uint64_t plan_ops_retain_calls;
    uint64_t plan_ops_release_calls;
    uint64_t resource_ops_validate_calls;
    uint64_t resource_ops_retain_calls;
    uint64_t resource_ops_release_calls;

    uint64_t sync_validate_resource_calls;
    uint64_t sync_validate_plan_calls;
    uint64_t sync_resource_retire_calls;
    uint64_t sync_plan_retire_calls;
    uint64_t sync_resource_retire_errors;
    uint64_t sync_plan_retire_errors;
    uint64_t sync_queue_progress_calls;
    uint64_t sync_queue_progress_errors;
    uint64_t sync_on_complete_calls;
    uint64_t sync_on_fence_calls;

    uint64_t submit_provider_calls;
    uint64_t submit_provider_rejections;
    uint64_t transport_submits;
    uint64_t transport_accepts;
    uint64_t transport_refusals;

    uint64_t sync_terminal_success;
    uint64_t sync_terminal_unsubmitted;
    uint64_t sync_terminal_terminated;
    uint64_t sync_terminal_device_lost;
    uint64_t sync_duplicate_events;
    uint64_t sync_timeouts;
    uint64_t sync_timed_out_resolved;
    uint64_t sync_out_of_order_held;

    uint64_t d3_queue_complete_ok;
    uint64_t d3_queue_complete_rejected;
    uint64_t d3_terminal_notifications;
    uint64_t d3_device_latch_lost;
    uint64_t d3_terminal_events_after_lost;

    uint64_t plan_objects_created;
    uint64_t plan_objects_destroyed;
    uint64_t queue_objects_created;
    uint64_t queue_objects_destroyed;
    uint64_t three_f_completions;
    uint64_t fatal_errors;
    uint32_t active_plans;
    uint32_t active_queues;
    uint32_t reserved;
} nullarc_native_integration_stats_t;

void nullarc_native_integration_config_init(nullarc_native_integration_config_t *config,
                                            nvmtl_native_device *device);
int nullarc_native_integration_create(const nullarc_native_integration_config_t *config,
                                      nullarc_native_integration **out,
                                      char *err, size_t err_len);
/* Fails closed with NULLARC_NATIVE_INTEG_ERR_BUSY while any integration queue,
 * plan, resource, lease or in-flight usage is live; the caller must drain and
 * release everything first (that check is part of the leak verification). */
int nullarc_native_integration_destroy(nullarc_native_integration *integ);
int nullarc_native_integration_get_stats(nullarc_native_integration *integ,
                                         nullarc_native_integration_stats_t *out_stats);

/* ---- Handle translation (explicit C ABI normalization) -------------------- */
/* 3E uses (generation << 32) | index with a zero-based index. The unified
 * 3D/3F/3G boundary requires a non-zero low slot. The integration wire handle
 * is (generation << 32) | (index + 1): generation bits are preserved byte for
 * byte and the slot is shifted by one so 3E slot 0 becomes a valid unified
 * handle. */
nvmtl_n3d_resource_handle_t
nullarc_native_integration_wire_from_resource(nullarc_native_res_handle handle);
int nullarc_native_integration_resource_from_wire(nvmtl_n3d_resource_handle_t wire,
                                                  nullarc_native_res_handle *out_handle);

/* ---- 3E resource wrappers (caller-serialized + non-reentrant) ------------- */
int nullarc_native_integration_buffer_create(nullarc_native_integration *integ,
                                             uint64_t size, uint64_t alignment, uint32_t flags,
                                             nvmtl_n3d_resource_handle_t *out_handle);
int nullarc_native_integration_texture_create(nullarc_native_integration *integ,
                                              const nullarc_native_res_texture_desc *desc,
                                              nvmtl_n3d_resource_handle_t *out_handle);
int nullarc_native_integration_heap_create(nullarc_native_integration *integ,
                                           const nullarc_native_res_heap_desc *desc,
                                           nvmtl_n3d_resource_handle_t *out_handle);
int nullarc_native_integration_heap_alloc_buffer(nullarc_native_integration *integ,
                                                 nvmtl_n3d_resource_handle_t heap_wire,
                                                 const nullarc_native_res_buffer_desc *desc,
                                                 nvmtl_heap_hazard_mode hazard,
                                                 nvmtl_n3d_resource_handle_t *out_handle);
int nullarc_native_integration_resource_retain(nullarc_native_integration *integ,
                                               nvmtl_n3d_resource_handle_t wire);
int nullarc_native_integration_resource_release(nullarc_native_integration *integ,
                                                nvmtl_n3d_resource_handle_t wire);
int nullarc_native_integration_resource_validate(nullarc_native_integration *integ,
                                                 nvmtl_n3d_resource_handle_t wire);
int nullarc_native_integration_resource_query(nullarc_native_integration *integ,
                                              nvmtl_n3d_resource_handle_t wire,
                                              nullarc_native_res_info *out_info);
int nullarc_native_integration_resource_heap_query(nullarc_native_integration *integ,
                                                   nvmtl_n3d_resource_handle_t heap_wire,
                                                   nullarc_native_res_heap_info *out_info);
void nullarc_native_integration_resource_stats(nullarc_native_integration *integ,
                                               nullarc_native_res_stats *out_stats);

/* ---- 3D queue wrappers ---------------------------------------------------- */
int nullarc_native_integration_queue_create(nullarc_native_integration *integ,
                                            nvmtl_native_queue_kind queue_kind,
                                            uint32_t max_in_flight,
                                            nvmtl_n3d_queue_handle_t *out_queue,
                                            char *err, size_t err_len);
int nullarc_native_integration_queue_destroy(nullarc_native_integration *integ,
                                             nvmtl_n3d_queue_handle_t queue);
int nullarc_native_integration_queue_info(nullarc_native_integration *integ,
                                          nvmtl_n3d_queue_handle_t queue,
                                          nvmtl_n3d_queue_info_t *out_info);
int nullarc_native_integration_device_stats(nullarc_native_integration *integ,
                                            nvmtl_n3d_stats_t *out_stats);
int nullarc_native_integration_device_lost_status(nullarc_native_integration *integ,
                                                  nvmtl_n3d_status_t *out_status);

/* 3D command-buffer commit wrapper: runs the real 3D commit and then drains any
 * already-terminal 3G outcome (for example a transport-refused submission) to
 * the 3D queue. Begin/record/end/state/destroy call the real 3D C ABI directly. */
int nullarc_native_integration_cmdbuf_commit(nullarc_native_integration *integ,
                                             nvmtl_n3d_cmdbuf_handle_t cmdbuf,
                                             nvmtl_n3d_submission_id_t *out_id);
int nullarc_native_integration_flush(nullarc_native_integration *integ);

/* ---- 3F immutable plans --------------------------------------------------- */
int nullarc_native_integration_plan_create(nullarc_native_integration *integ,
                                           const nullarc_native_integration_source_t *sources,
                                           size_t source_count,
                                           nvmtl_n3d_plan_handle_t *out_plan,
                                           char *err, size_t err_len);
int nullarc_native_integration_plan_destroy(nullarc_native_integration *integ,
                                            nvmtl_n3d_plan_handle_t plan);
int nullarc_native_integration_plan_validate(nullarc_native_integration *integ,
                                             nvmtl_n3d_plan_handle_t plan,
                                             char *err, size_t err_len);
int nullarc_native_integration_plan_info(nullarc_native_integration *integ,
                                         nvmtl_n3d_plan_handle_t plan,
                                         nullarc_native_integration_plan_info_t *out_info);
int nullarc_native_integration_plan_digest(nullarc_native_integration *integ,
                                           nvmtl_n3d_plan_handle_t plan,
                                           uint64_t *out_digest);
/* Secondary 3F submission path: routes nvmtl_native_plan_submit() through the
 * integration's 3D queue_ops/completion_ops adapters into the same 3D -> 3G
 * pipeline. The immutable plan must have been created by plan_create(). */
int nullarc_native_integration_plan_submit_3f(nullarc_native_integration *integ,
                                              nvmtl_n3d_plan_handle_t plan,
                                              nvmtl_n3d_queue_handle_t queue,
                                              nvmtl_native_submission_t *out_submission,
                                              char *err, size_t err_len);

/* ---- Outer completion / timeout / termination event injection ------------- */
int nullarc_native_integration_event_success(nullarc_native_integration *integ,
                                             uint64_t queue_id, uint64_t seq,
                                             uint64_t backend_seqno);
int nullarc_native_integration_event_failure(nullarc_native_integration *integ,
                                             uint64_t queue_id, uint64_t seq,
                                             uint64_t backend_seqno,
                                             nullarc_native_reason reason);
int nullarc_native_integration_event_timeout(nullarc_native_integration *integ,
                                             uint64_t queue_id, uint64_t seq);
int nullarc_native_integration_event_device_lost(nullarc_native_integration *integ);
int nullarc_native_integration_terminate_submission(nullarc_native_integration *integ,
                                                    uint64_t queue_id, uint64_t seq,
                                                    nullarc_native_reason reason);
int nullarc_native_integration_terminate_queue(nullarc_native_integration *integ,
                                               uint64_t queue_id,
                                               nullarc_native_reason reason);
int nullarc_native_integration_terminate_all(nullarc_native_integration *integ,
                                             nullarc_native_reason reason);

/* ---- Queries -------------------------------------------------------------- */
int nullarc_native_integration_submission_info(nullarc_native_integration *integ,
                                               uint64_t queue_id, uint64_t seq,
                                               nullarc_native_integration_submission_info_t *out_info);
int nullarc_native_integration_sync_stats(nullarc_native_integration *integ,
                                          nullarc_native_sync_stats *out_stats);
int nullarc_native_integration_sync_submission_info(nullarc_native_integration *integ,
                                                    uint64_t queue_id, uint64_t seq,
                                                    nullarc_native_submission_info *out_info);
int nullarc_native_integration_sync_fence_info(nullarc_native_integration *integ,
                                               uint64_t queue_id, uint64_t seq,
                                               nullarc_native_fence_info *out_info);

#ifdef __cplusplus
}
#endif

#endif /* NULLARC_NATIVE_INTEGRATION_H */
