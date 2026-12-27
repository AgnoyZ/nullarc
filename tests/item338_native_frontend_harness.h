/*
 * NullArc - Item 338 native frontend offline test harness plain-C boundary.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Compiled separately from the ObjC test so native 3E/3D headers never mix
 * with NVMTLObjects.h. Only the outermost mock device transport and outer
 * completion/timeout/device-loss events are injected here; no GPU, IOKit,
 * Metal device init or real submission is performed.
 */
#ifndef ITEM338_NATIVE_FRONTEND_HARNESS_H
#define ITEM338_NATIVE_FRONTEND_HARNESS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ITEM338_MAX_RECORDS 512

typedef struct item338_harness item338_harness;

typedef struct {
    int transport_calls;
    int transport_accepts;
    int transport_refusals;
    uint64_t last_digest;
    uint64_t last_queue;
    uint64_t last_seq;
    uint64_t last_backend_seqno;
    uint32_t last_resource_count;
    int terminal_events;
    int sync_events;
    int reclaim_events;
    int qp_events;
    int f3_events;
    int observer_queries_ok;
    int observer_query_attempts;
} item338_harness_counters;

typedef struct {
    uint64_t cmdbuf;
    uint64_t objc_token;
    uint64_t queue_id;
    uint64_t seq;
    uint64_t backend_seqno;
    uint64_t plan_digest;
    uint64_t plan;
    int64_t status;
    uint32_t timed_out_before_resolution;
    uint32_t pass_count;
    uint32_t op_count;
    uint32_t compute_passes;
    uint32_t render_passes;
    uint32_t resource_count;
    uint64_t resources[32];
} item338_terminal_record;

typedef struct {
    uint64_t queue_id;
    uint64_t seq;
    uint64_t backend_seqno;
    int32_t state;
    int32_t reason;
    uint32_t timed_out_before_resolution;
    uint32_t resource_count;
} item338_sync_record;

typedef struct {
    uint64_t handle;
    int32_t kind;
    int32_t reclaim_kind;
    uint32_t terminal_state;
    uint32_t terminal_reason;
    uint64_t queue_id;
    uint64_t seq;
} item338_reclaim_record;

typedef struct {
    uint64_t queue_id;
    uint64_t resolved_through_seq;
    uint64_t active_count;
    uint32_t all_success;
} item338_qp_record;

typedef struct {
    int32_t state;
    int32_t submission_state;
    int32_t reason;
    uint32_t timed_out_before_resolution;
    uint64_t queue_id;
    uint64_t seq;
    uint64_t backend_seqno;
    uint64_t plan_handle;
} item338_fence_info;

typedef struct {
    int32_t sync_state;
    int32_t sync_reason;
    int32_t d3_status;
    uint32_t timed_out_before_resolution;
    uint32_t terminal_delivered_to_3d;
} item338_submission_info;

typedef struct {
    int32_t state;
    uint32_t pending;
    uint32_t terminal;
    uint32_t plan_destroyed;
    uint64_t queue_id;
    uint64_t seq;
    uint64_t backend_seqno;
    uint64_t plan;
    uint64_t plan_digest;
    uint32_t pass_count;
    uint32_t op_count;
    uint32_t compute_passes;
    uint32_t render_passes;
    uint32_t resource_count;
    uint64_t resources[32];
} item338_cmdbuf_info;

typedef struct {
    uint64_t queue_id;
    int32_t queue_kind;
    uint32_t max_in_flight;
    uint32_t in_flight;
    uint64_t last_submitted_seq;
    uint64_t last_completed_seq;
    uint64_t submitted_count;
    uint64_t completed_count;
    uint64_t failed_count;
} item338_queue_info;

typedef struct {
    uint64_t commits_accepted;
    uint64_t commits_rejected;
    uint64_t stale_handles;
    uint64_t missing_backend_rejections;
    uint64_t terminal_events;
    uint64_t duplicate_terminal_events;
    uint64_t plan_destroys;
    uint64_t plan_destroy_errors;
    uint64_t resources_created;
    uint64_t resource_release_errors;
    uint64_t reuses_generation_bumps;
    uint64_t notifications_dispatched;
    uint64_t notifications_while_locked;
    uint64_t observer_reentry_calls;
    uint64_t max_cmdbuf_entries_used;
    uint64_t notes_overflow;
} item338_frontend_stats;

typedef struct {
    uint64_t three_e_max_depth;
    uint64_t three_e_reentry_rejections;
    uint64_t plan_objects_created;
    uint64_t plan_objects_destroyed;
    uint64_t queue_objects_created;
    uint64_t queue_objects_destroyed;
    uint64_t plan_ops_retain_calls;
    uint64_t plan_ops_release_calls;
    uint64_t resource_ops_retain_calls;
    uint64_t resource_ops_release_calls;
    uint64_t sync_terminal_success;
    uint64_t sync_terminal_unsubmitted;
    uint64_t sync_terminal_terminated;
    uint64_t sync_terminal_device_lost;
    uint64_t sync_duplicate_events;
    uint64_t sync_timeouts;
    uint64_t sync_timed_out_resolved;
    uint64_t sync_out_of_order_held;
    uint64_t sync_on_complete_calls;
    uint64_t sync_on_fence_calls;
    uint64_t d3_queue_complete_ok;
    uint64_t d3_queue_complete_rejected;
    uint64_t d3_terminal_notifications;
    uint64_t d3_device_latch_lost;
    uint64_t transport_submits;
    uint64_t transport_accepts;
    uint64_t transport_refusals;
    uint64_t fatal_errors;
    uint32_t active_plans;
    uint32_t active_queues;
} item338_integration_stats;

typedef struct {
    uint64_t buffers_created;
    uint64_t textures_created;
    uint64_t buffers_reclaimed;
    uint64_t textures_reclaimed;
    uint64_t submissions_acquired;
    uint64_t submission_bindings_acquired;
    uint64_t submission_bindings_retired;
    uint64_t completion_notifications;
    uint64_t completion_duplicates;
    uint64_t reclaim_notifications;
    uint64_t pins_ok;
    uint64_t pins_failed;
    uint64_t unpins_ok;
    uint64_t unpins_failed;
    uint32_t active_resources;
    uint32_t active_leases;
    uint32_t active_usages;
    uint32_t active_heaps;
} item338_resource_stats;

int item338_harness_init(item338_harness **out, char *err, size_t err_len);
int item338_harness_close(item338_harness *h);
void *item338_harness_adapter(item338_harness *h);
int item338_harness_probe_missing_backend(char *err, size_t err_len);

int item338_harness_set_refuse_next(item338_harness *h, int count);
int item338_harness_set_refuse_all(item338_harness *h, int refuse_all);
int item338_harness_set_backend_seqno(item338_harness *h, uint64_t backend_seqno);
int item338_harness_set_reentry_probe(item338_harness *h, int enabled);

int item338_harness_counters_get(item338_harness *h, item338_harness_counters *out);
int item338_harness_terminal_count(item338_harness *h);
int item338_harness_terminal_get(item338_harness *h, int index, item338_terminal_record *out);
int item338_harness_sync_count(item338_harness *h);
int item338_harness_sync_get(item338_harness *h, int index, item338_sync_record *out);
int item338_harness_reclaim_count(item338_harness *h);
int item338_harness_reclaim_get(item338_harness *h, int index, item338_reclaim_record *out);
int item338_harness_qp_count(item338_harness *h);
int item338_harness_qp_get(item338_harness *h, int index, item338_qp_record *out);

int item338_harness_event_success(item338_harness *h, uint64_t q, uint64_t seq,
                                  uint64_t backend_seqno);
int item338_harness_event_failure(item338_harness *h, uint64_t q, uint64_t seq,
                                  uint64_t backend_seqno, int32_t reason);
int item338_harness_event_timeout(item338_harness *h, uint64_t q, uint64_t seq);
int item338_harness_event_device_lost(item338_harness *h);
int item338_harness_terminate_submission(item338_harness *h, uint64_t q, uint64_t seq,
                                         int32_t reason);
int item338_harness_terminate_queue(item338_harness *h, uint64_t q, int32_t reason);
int item338_harness_terminate_all(item338_harness *h, int32_t reason);

int item338_harness_frontend_stats(item338_harness *h, item338_frontend_stats *out);
int item338_harness_integration_stats(item338_harness *h, item338_integration_stats *out);
int item338_harness_resource_stats(item338_harness *h, item338_resource_stats *out);
int item338_harness_fence_info(item338_harness *h, uint64_t q, uint64_t seq,
                               item338_fence_info *out);
int item338_harness_submission_info(item338_harness *h, uint64_t q, uint64_t seq,
                                    item338_submission_info *out);
int item338_harness_cmdbuf_info(item338_harness *h, uint64_t handle,
                                item338_cmdbuf_info *out);
int item338_harness_cmdbuf_destroy(item338_harness *h, uint64_t handle);
int item338_harness_plan_validate(item338_harness *h, uint64_t handle,
                                  char *err, size_t err_len);
int item338_harness_queue_info(item338_harness *h, uint64_t handle,
                               item338_queue_info *out);
int item338_harness_queue_destroy(item338_harness *h, uint64_t handle);
int item338_harness_queue_lookup(item338_harness *h, uint64_t token, uint64_t *out_handle);
int item338_harness_queue_register(item338_harness *h, uint64_t token,
                                   uint64_t *out_handle);
int item338_harness_set_terminal_listener_hook(item338_harness *h, int enable_bridge);
int item338_harness_adapter_destroy_expect_busy(item338_harness *h);
int item338_harness_device_lost_status(item338_harness *h);

#ifdef __cplusplus
}
#endif

#endif
