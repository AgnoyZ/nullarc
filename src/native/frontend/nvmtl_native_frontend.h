/*
 * NullArc - Item 338 (stage 3I) native Metal frontend adapter C ABI.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * This layer connects the production Objective-C strict frontend objects
 * (NVMTLDevice / NVMTLCommandQueue / NVMTLCommandBuffer / encoders and their
 * real 2I compute / 2L render captures) to the Item 337 (stage 3H) native
 * integration C ABI. It owns:
 *   - generation-tagged frontend handles for queues and logical command
 *     buffer submissions (stale handles fail closed with ERR_STALE);
 *   - extraction of the exact resource set from validated 2I/2L captures and
 *     transactional creation of the matching 3E resources;
 *   - immutable 3F plan creation, pre-submit validation and resource holding
 *     (3E lease + 3D record retain + adapter caller reference release);
 *   - 3D -> 3G submission through the real integration ABI, with completion
 *     delivered only after adapter locks are released and resource/plan
 *     retirement performed exactly once;
 *   - explicit error mapping between capture, 3D/3E/3F/3G and frontend status
 *     domains.
 *
 * The only injected leaves are the outermost device transport hook (behind a
 * real nvmtl_native_device) and outer completion/timeout/device-loss events.
 * This module never performs a real GPU submission and fails closed with
 * ERR_MISSING_BACKEND when the integration device/transport hook is absent.
 * It is pure C11 with no Objective-C, Metal, IOKit, Vulkan/RADV/Turnip,
 * metal2vulkan, libLLVM or dynamic-loader dependency.
 */
#ifndef NVMTL_NATIVE_FRONTEND_H
#define NVMTL_NATIVE_FRONTEND_H

#include <stddef.h>
#include <stdint.h>

#include "nullarc_native_integration.h"

#ifdef __cplusplus
extern "C" {
#endif

#include "nvmtl_native_frontend_status.h"

#define NVMTL_NATIVE_FRONTEND_MAX_RESOURCES NVMTL_NATIVE_PLAN_MAX_RESOURCES
#define NVMTL_NATIVE_FRONTEND_MAX_SOURCES   NVMTL_NATIVE_PLAN_MAX_PASSES

/* One ordered capture source, extracted unchanged from a real strict
 * NVMTLCommandBuffer (2I compute capture or 2L render capture). */
typedef struct {
    uint32_t kind; /* NVMTL_NATIVE_PLAN_PASS_COMPUTE or _RENDER */
    uint32_t reserved;
    const nvmtl_air_compute_capture_t *compute_capture;
    const nvmtl_air_render_capture_t *render_capture;
} nvmtl_native_frontend_source_t;

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    nvmtl_native_frontend_cmdbuf_handle_t cmdbuf;
    uint64_t objc_token;
    nvmtl_native_frontend_queue_handle_t queue;
    uint64_t queue_id;
    uint64_t seq;
    uint64_t backend_seqno;
    uint64_t plan_digest;
    nvmtl_n3d_plan_handle_t plan;
    nvmtl_native_queue_kind queue_kind;
    nvmtl_n3d_status_t status;
    nullarc_native_submission_state sync_state;
    nullarc_native_reason sync_reason;
    uint32_t timed_out_before_resolution;
    uint32_t pass_count;
    uint32_t op_count;
    uint32_t compute_passes;
    uint32_t render_passes;
    uint32_t resource_count;
    nvmtl_n3d_resource_handle_t resources[NVMTL_NATIVE_FRONTEND_MAX_RESOURCES];
    uint32_t reserved;
} nvmtl_native_frontend_terminal_event_t;

typedef struct {
    uint32_t abi_version; /* NVMTL_NATIVE_FRONTEND_ABI_VERSION */
    uint32_t struct_size; /* sizeof(nvmtl_native_frontend_config_t) */
    nvmtl_native_device *device; /* required real device layer, caller-owned */
    int (*transport_submit)(void *ctx, nullarc_native_integration_submit_info_t *info);
    void *transport_ctx;

    uint32_t max_resources;
    uint32_t max_leases;
    uint32_t max_usage_entries;
    uint32_t max_resource_queues;
    uint32_t max_plans;
    uint32_t max_queues;
    uint32_t max_sync_submissions;
    uint32_t max_sync_resources;
    uint32_t max_sync_queues;
    uint32_t max_cmdbufs; /* 0 -> 256 */

    void *observer_ctx;
    void (*on_terminal)(void *ctx, const nvmtl_native_frontend_terminal_event_t *event);
    void (*on_sync_completion)(void *ctx, const nullarc_native_completion_event *event);
    void (*on_resource_reclaimed)(void *ctx, const nullarc_native_res_reclaim_event *event);
    void (*on_queue_progress)(void *ctx, const nullarc_native_queue_progress *progress);
    void (*on_3f_completion)(void *ctx, const nvmtl_native_completion_t *completion);
    uint32_t reserved[4];
} nvmtl_native_frontend_config_t;

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    nvmtl_native_frontend_queue_handle_t queue;
    uint64_t objc_token;
    const nvmtl_native_frontend_source_t *sources;
    uint32_t source_count;
    uint32_t flags; /* must be 0 */
    uint32_t reserved[4];
} nvmtl_native_frontend_commit_desc_t;

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    nvmtl_native_frontend_cmdbuf_handle_t cmdbuf;
    nvmtl_native_frontend_queue_handle_t queue;
    uint64_t queue_id;
    uint64_t seq;
    uint64_t backend_seqno;
    uint64_t plan_digest;
    nvmtl_n3d_plan_handle_t plan;
    nvmtl_n3d_status_t terminal_status;
    uint32_t accepted; /* 1: pending in the 3D/3G pipeline; 0: immediate terminal/refused */
    uint32_t pass_count;
    uint32_t op_count;
    uint32_t compute_passes;
    uint32_t render_passes;
    uint32_t resource_count;
    nvmtl_n3d_resource_handle_t resources[NVMTL_NATIVE_FRONTEND_MAX_RESOURCES];
    uint32_t reserved[2];
} nvmtl_native_frontend_commit_result_t;

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    nvmtl_native_frontend_cmdbuf_handle_t cmdbuf;
    nvmtl_native_frontend_queue_handle_t queue;
    uint64_t objc_token;
    uint64_t queue_id;
    uint64_t seq;
    uint64_t backend_seqno;
    uint64_t plan_digest;
    nvmtl_n3d_plan_handle_t plan;
    nvmtl_n3d_status_t terminal_status;
    uint32_t state;          /* NVMTL_N3D_CMDBUF_STATE_* */
    uint32_t pending;
    uint32_t terminal;
    uint32_t plan_destroyed;
    uint32_t pass_count;
    uint32_t op_count;
    uint32_t compute_passes;
    uint32_t render_passes;
    uint32_t resource_count;
    nvmtl_n3d_resource_handle_t resources[NVMTL_NATIVE_FRONTEND_MAX_RESOURCES];
} nvmtl_native_frontend_cmdbuf_info_t;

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
} nvmtl_native_frontend_stats_t;

struct nvmtl_native_frontend;

void nvmtl_native_frontend_config_init(nvmtl_native_frontend_config_t *config);
int nvmtl_native_frontend_create(const nvmtl_native_frontend_config_t *config,
                                 struct nvmtl_native_frontend **out,
                                 char *err, size_t err_len);
/* Fails closed with ERR_BUSY while any frontend queue/cmdbuf handle is live or
 * the integration layer still has active plans/resources/usages. */
int nvmtl_native_frontend_destroy(struct nvmtl_native_frontend *fe);

const char *nvmtl_native_frontend_status_str(nvmtl_native_frontend_status_t status);
nvmtl_native_frontend_status_t nvmtl_native_frontend_status_from_n3d(nvmtl_n3d_status_t status);
nvmtl_n3d_status_t nvmtl_native_frontend_status_to_n3d(nvmtl_native_frontend_status_t status);
nvmtl_native_frontend_status_t
nvmtl_native_frontend_status_from_capture(uint32_t source_kind, int capture_status);

/* Queue registry: ObjC command queue token -> generation-tagged frontend
 * handle + real 3D queue created through the integration ABI. Registering the
 * same live token is idempotent for the same queue kind. */
int nvmtl_native_frontend_queue_register(struct nvmtl_native_frontend *fe,
                                         uint64_t objc_token,
                                         nvmtl_native_queue_kind kind,
                                         uint32_t max_in_flight,
                                         nvmtl_native_frontend_queue_handle_t *out);
int nvmtl_native_frontend_queue_lookup(struct nvmtl_native_frontend *fe,
                                       uint64_t objc_token,
                                       nvmtl_native_frontend_queue_handle_t *out);
int nvmtl_native_frontend_queue_detach_token(struct nvmtl_native_frontend *fe,
                                             uint64_t objc_token);
int nvmtl_native_frontend_queue_destroy(struct nvmtl_native_frontend *fe,
                                        nvmtl_native_frontend_queue_handle_t queue);
int nvmtl_native_frontend_queue_info(struct nvmtl_native_frontend *fe,
                                     nvmtl_native_frontend_queue_handle_t queue,
                                     nvmtl_n3d_queue_info_t *out_info);

/* Commit a single source or an ordered multi-pass source sequence. All
 * captures are validated first, all resources are created transactionally,
 * the immutable 3F plan is built + validated, the 3D command buffer records and
 * commits it, and only then are the adapter caller references released while
 * the 3D record retain + 3F lease keep the resources alive. */
int nvmtl_native_frontend_commit(struct nvmtl_native_frontend *fe,
                                 const nvmtl_native_frontend_commit_desc_t *desc,
                                 nvmtl_native_frontend_commit_result_t *out,
                                 char *err, size_t err_len);
int nvmtl_native_frontend_cmdbuf_info(struct nvmtl_native_frontend *fe,
                                      nvmtl_native_frontend_cmdbuf_handle_t cmdbuf,
                                      nvmtl_native_frontend_cmdbuf_info_t *out_info);
/* Invalidates the frontend handle immediately. A pending submission keeps its
 * internal record, resources and plan until terminal completion, which still
 * reports the original handle once. */
int nvmtl_native_frontend_cmdbuf_destroy(struct nvmtl_native_frontend *fe,
                                         nvmtl_native_frontend_cmdbuf_handle_t cmdbuf);
int nvmtl_native_frontend_plan_validate(struct nvmtl_native_frontend *fe,
                                        nvmtl_native_frontend_cmdbuf_handle_t cmdbuf,
                                        char *err, size_t err_len);

/* Outer completion/timeout/device-loss event injection (test/harness side).
 * Returns 0 (OK), 1 (NULLARC_NATIVE_SYNC_DUPLICATE) or a negative 3G status. */
int nvmtl_native_frontend_event_success(struct nvmtl_native_frontend *fe,
                                        uint64_t queue_id, uint64_t seq,
                                        uint64_t backend_seqno);
int nvmtl_native_frontend_event_failure(struct nvmtl_native_frontend *fe,
                                        uint64_t queue_id, uint64_t seq,
                                        uint64_t backend_seqno,
                                        nullarc_native_reason reason);
int nvmtl_native_frontend_event_timeout(struct nvmtl_native_frontend *fe,
                                        uint64_t queue_id, uint64_t seq);
int nvmtl_native_frontend_event_device_lost(struct nvmtl_native_frontend *fe);
int nvmtl_native_frontend_terminate_submission(struct nvmtl_native_frontend *fe,
                                               uint64_t queue_id, uint64_t seq,
                                               nullarc_native_reason reason);
int nvmtl_native_frontend_terminate_queue(struct nvmtl_native_frontend *fe,
                                          uint64_t queue_id,
                                          nullarc_native_reason reason);
int nvmtl_native_frontend_terminate_all(struct nvmtl_native_frontend *fe,
                                        nullarc_native_reason reason);
int nvmtl_native_frontend_flush(struct nvmtl_native_frontend *fe);

/* Queries / statistics. */
int nvmtl_native_frontend_get_stats(struct nvmtl_native_frontend *fe,
                                    nvmtl_native_frontend_stats_t *out_stats);
int nvmtl_native_frontend_integration_stats(struct nvmtl_native_frontend *fe,
                                            nullarc_native_integration_stats_t *out_stats);
int nvmtl_native_frontend_resource_stats(struct nvmtl_native_frontend *fe,
                                         nullarc_native_res_stats *out_stats);
int nvmtl_native_frontend_submission_info(struct nvmtl_native_frontend *fe,
                                          uint64_t queue_id, uint64_t seq,
                                          nullarc_native_integration_submission_info_t *out_info);
int nvmtl_native_frontend_sync_stats(struct nvmtl_native_frontend *fe,
                                     nullarc_native_sync_stats *out_stats);
int nvmtl_native_frontend_sync_fence_info(struct nvmtl_native_frontend *fe,
                                          uint64_t queue_id, uint64_t seq,
                                          nullarc_native_fence_info *out_info);
int nvmtl_native_frontend_device_lost_status(struct nvmtl_native_frontend *fe,
                                             nvmtl_n3d_status_t *out_status);

/* Internal terminal listener used by the strict ObjC bridge; called outside
 * adapter locks after all state transitions for the terminal are complete. */
typedef void (*nvmtl_native_frontend_terminal_listener_fn)(
    void *ctx, const nvmtl_native_frontend_terminal_event_t *event);
int nvmtl_native_frontend_set_terminal_listener(struct nvmtl_native_frontend *fe,
                                                void *ctx,
                                                nvmtl_native_frontend_terminal_listener_fn listener);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_NATIVE_FRONTEND_H */
