/*
 * Copyright (c) 2026 NullArc Contributors
 * SPDX-License-Identifier: MIT
 *
 * nullarc_native_sync_g2.h - Adapter between the existing native render G2
 * commit/completion interfaces and the 3G native sync tracker (C ABI v1).
 *
 * The adapter consumes the existing compatible types from the native driver
 * contract headers (nvmtl_drv_complete_fn, nvmtl_pm4_status, nvmtl_cb_fault,
 * nvmtl_g2_runtime_capture, nvmtl_g2_plane_usage_rec) without linking the
 * driver, Vulkan/RADV, translator or LLVM code. The caller injects a commit
 * bridge with the exact nvmtl_vk_native_render_g2_commit_ex2 signature:
 *
 *     adapter_config.commit_ex2 = nvmtl_vk_native_render_g2_commit_ex2;
 *
 * or a thin wrapper over nvmtl_vk_native_render_g2_commit_ex() /
 * nvmtl_vk_native_render_g2_commit() (passing NULL/0 plane fields). All events
 * here are host-injected; the adapter never issues an ioctl or GPU command.
 *
 * Semantics preserved from the existing G2 commit contract:
 *   - commit_ex2 returns 0: submitted. The tracker record was committed as
 *     IN_FLIGHT; later completion (including a completion delivered re-entrantly
 *     before commit_ex2 returns) is routed through the tracker exactly once.
 *   - commit_ex2 returns non-zero (-1 fallback/refusal): UNSUBMITTED. Tracker
 *     resources are retired immediately once with state UNSUBMITTED, the legacy
 *     nvmtl_drv_complete_fn user callback is NOT invoked, and the completion
 *     signal event is NOT signaled.
 *   - Completion status NVMTL_PM4_OK -> tracker SUCCESS; on success the optional
 *     signal_completion_event hook is invoked once before the user callback.
 *   - Other nvmtl_pm4_status values -> tracker TERMINATED (GPU_ERROR).
 *   - nvmtl_cb_fault TIMEOUT -> tracker IN_FLIGHT_UNKNOWN: no resource release,
 *     no signal, no user callback. nvmtl_cb_fault LOST -> TERMINATED
 *     DEVICE_LOST. Other faults -> TERMINATED GPU_ERROR.
 *   - On UNSUBMITTED tracker completion notifications the adapter is silent
 *     (legacy G2 contract has no completion callback on fallback).
 */
#ifndef NULLARC_NATIVE_SYNC_G2_H
#define NULLARC_NATIVE_SYNC_G2_H

#include <stdint.h>

#include "nullarc_native_sync.h"
#include "../../nmplugin/nvmtl_completion.h"
#include "../../nmplugin/nvmtl_native_driver.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NULLARC_NATIVE_G2_ADAPTER_ABI_VERSION 1u

typedef enum {
    NULLARC_NATIVE_G2_OK = 0,
    NULLARC_NATIVE_G2_UNSUBMITTED = -1,   /* backend refused; tracker recorded UNSUBMITTED */
    NULLARC_NATIVE_G2_ERR_ARG = -2,
    NULLARC_NATIVE_G2_ERR_TRACKER = -3    /* submit_begin rejected; nothing submitted */
} nullarc_native_g2_status;

/* Exact signature of nvmtl_vk_native_render_g2_commit_ex2(). */
typedef int (*nullarc_native_g2_commit_ex2_fn)(
    nvmtl_g2_runtime_capture *cap,
    void *wait_event, uint64_t wait_value, int wait_satisfied,
    void *signal_event, uint64_t signal_value,
    const nvmtl_g2_plane_usage_rec *planes, uint32_t n_planes,
    nvmtl_drv_complete_fn on_complete, void *user);

/* Existing driver parity: the Metal/MTLSharedEvent signal is only advanced on
 * successful completion (NVMTL_PM4_OK), exactly once. */
typedef void (*nullarc_native_g2_event_signal_fn)(void *ctx, void *event, uint64_t value);

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    nullarc_native_sync *sync; /* borrowed; must outlive the adapter */
    nullarc_native_g2_commit_ex2_fn commit_ex2; /* required injected commit hook */
    nullarc_native_g2_event_signal_fn signal_completion_event; /* optional */
    void *event_ctx;
    uint32_t reserved[4]; /* must be zero */
} nullarc_native_g2_adapter_config;

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    uint64_t queue_id;
    uint64_t plan_handle;
    const nullarc_native_resource_handle *resources;
    uint32_t resource_count;
    uint32_t flags; /* must be zero */
    /* Fields forwarded 1:1 to commit_ex2() (wait/signal event adaptation). */
    nvmtl_g2_runtime_capture *capture;
    void *wait_event;
    uint64_t wait_value;
    int wait_satisfied;
    void *signal_event;
    uint64_t signal_value;
    const nvmtl_g2_plane_usage_rec *planes;
    uint32_t n_planes;
    /* Legacy G2 completion callback and 3G fence listener. */
    nvmtl_drv_complete_fn on_complete;
    void *complete_user;
    nullarc_native_fence_fn on_fence;
    void *fence_user;
} nullarc_native_g2_submit_request;

typedef struct nullarc_native_g2_adapter nullarc_native_g2_adapter;

void nullarc_native_g2_adapter_config_init(nullarc_native_g2_adapter_config *config);
void nullarc_native_g2_submit_request_init(nullarc_native_g2_submit_request *request);

nullarc_native_g2_adapter *nullarc_native_g2_adapter_create(
    const nullarc_native_g2_adapter_config *config);
void nullarc_native_g2_adapter_destroy(nullarc_native_g2_adapter *adapter);

/* Begin tracking + invoke the injected G2 commit hook. The adapter must outlive
 * every backend completion callback for submissions it accepted. */
nullarc_native_g2_status nullarc_native_g2_adapter_submit(
    nullarc_native_g2_adapter *adapter,
    const nullarc_native_g2_submit_request *request,
    nullarc_native_submission_id *out_id);

/* Inject an explicit completion fault for a submission (e.g. wait timeout or
 * device loss reported by the wait path). */
nullarc_native_sync_status nullarc_native_g2_adapter_note_fault(
    nullarc_native_g2_adapter *adapter,
    nullarc_native_submission_id id,
    uint64_t backend_seqno,
    nvmtl_cb_fault fault);

/* Map an MTLCommandBufferError code through nvmtl_cb_fault_from_metal_error()
 * and inject the classification (0 = success). */
nullarc_native_sync_status nullarc_native_g2_adapter_note_metal_error(
    nullarc_native_g2_adapter *adapter,
    nullarc_native_submission_id id,
    uint64_t backend_seqno,
    int metal_error_code);

/* Authoritative device loss: terminally resolves all tracked submissions with
 * DEVICE_LOST (retire resources/fences/completion once each). */
nullarc_native_sync_status nullarc_native_g2_adapter_note_device_lost(
    nullarc_native_g2_adapter *adapter);

const char *nullarc_native_g2_status_name(nullarc_native_g2_status status);

#ifdef __cplusplus
}
#endif

#endif /* NULLARC_NATIVE_SYNC_G2_H */
