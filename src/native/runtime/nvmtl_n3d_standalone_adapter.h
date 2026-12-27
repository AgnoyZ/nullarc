/*
 * NullArc native 3D runtime core (Item 331, stage 3D) - 2N standalone build adapter.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 * Copyright (c) 2026 NullArc Contributors
 *
 * Real compilable adapter entry for the 2N independent standalone build. It
 * connects the runtime core's injected submit boundary to the existing pure-C
 * production standalone device/queue modules (nvmtl_native_device.h and
 * nvmtl_native_cmdsched.h) without Vulkan, RADV/Turnip, LLVM, translator,
 * IOKit or dynamic-loader dependencies:
 *   - the runtime core's injected submit callback translates a
 *     nvmtl_n3d_submit_request_t into the production nvmtl_native_submit_desc
 *     shape through a caller-injected encode callback (2N plan -> PM4 IB +
 *     referenced BO handles), submits it through
 *     nvmtl_native_cmdsched_submit(), and forwards the production scheduler's
 *     asynchronous completion callback back to nvmtl_n3d_queue_complete() by
 *     the runtime queue id + sequence identity;
 *   - nvmtl_n3d_standalone_adapter_poll() drives
 *     nvmtl_native_cmdsched_poll_completions() and latches runtime device loss
 *     if the production scheduler reports a fatal poll status.
 *
 * Adjacent 3E (resource), 3F (immutable plan) and 3G (completion notification)
 * callback tables are forwarded to the runtime device config unchanged.
 */
#ifndef NVMTL_N3D_STANDALONE_ADAPTER_H
#define NVMTL_N3D_STANDALONE_ADAPTER_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_n3d_runtime.h"
#include "nvmtl_native_device.h"
#include "nvmtl_native_cmdsched.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_N3D_STANDALONE_ADAPTER_ABI_VERSION 1u

/* Caller-injected 2N plan -> production scheduler submission descriptor encoder.
 * The callback fills the IB dwords, referenced BO handles and optional dependency fields of out_desc and
 * returns 0 on success or a negative nvmtl_n3d_status_t-compatible error. The adapter always overwrites
 * out_desc->queue_kind, out_desc->callback and out_desc->user_ctx with its own runtime identity bridge. */
typedef int (*nvmtl_n3d_standalone_encode_fn_t)(void *ctx,
                                                const nvmtl_n3d_submit_request_t *request,
                                                nvmtl_native_submit_desc *out_desc,
                                                char *err, size_t err_len);

typedef struct nvmtl_n3d_standalone_adapter_config {
    uint32_t abi_version; /* NVMTL_N3D_STANDALONE_ADAPTER_ABI_VERSION */
    uint32_t struct_size; /* sizeof(nvmtl_n3d_standalone_adapter_config_t) */
    const char *name;
    nvmtl_native_cmdsched *cmdsched;         /* required production scheduler (caller-owned, outlives adapter) */
    void *encode_ctx;
    nvmtl_n3d_standalone_encode_fn_t encode; /* required injected submission encoder */
    nvmtl_n3d_plan_ops_t plan;               /* optional 3F table */
    nvmtl_n3d_resource_ops_t resource;       /* optional 3E table */
    nvmtl_n3d_notify_ops_t notify;           /* optional 3G table */
    uint32_t flags;                          /* must be 0 */
    uint32_t reserved[4];
} nvmtl_n3d_standalone_adapter_config_t;

typedef struct nvmtl_n3d_standalone_adapter nvmtl_n3d_standalone_adapter_t;

nvmtl_n3d_status_t nvmtl_n3d_standalone_status_from_native(nvmtl_native_status status);

nvmtl_n3d_status_t nvmtl_n3d_standalone_adapter_create(
    const nvmtl_n3d_standalone_adapter_config_t *config,
    nvmtl_n3d_standalone_adapter_t **out_adapter,
    char *err, size_t err_len);

/* Destroys the wrapped runtime device first; returns NVMTL_N3D_ERR_BUSY and keeps the adapter alive while
 * live queues remain. Does not destroy the caller-owned nvmtl_native_cmdsched. */
nvmtl_n3d_status_t nvmtl_n3d_standalone_adapter_destroy(nvmtl_n3d_standalone_adapter_t *adapter);

nvmtl_n3d_device_handle_t nvmtl_n3d_standalone_adapter_device(
    const nvmtl_n3d_standalone_adapter_t *adapter);

/* Drives nvmtl_native_cmdsched_poll_completions(). Completed production submissions invoke the adapter's
 * completion bridge, which advances the matching runtime command buffer and 3G notification in strict
 * queue sequence order. A fatal scheduler poll error is propagated to the runtime device as lost. */
nvmtl_n3d_status_t nvmtl_n3d_standalone_adapter_poll(nvmtl_n3d_standalone_adapter_t *adapter,
                                                     nvmtl_native_poll_result *out_result);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_N3D_STANDALONE_ADAPTER_H */
