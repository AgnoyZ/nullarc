/*
 * NullArc native 3D runtime core (Item 331, stage 3D) - Metal frontend adapter.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 * Copyright (c) 2026 NullArc Contributors
 *
 * Real compilable C ABI adapter entry for the Metal frontend layer. It links
 * the runtime core against the existing production Metal strict-capture
 * contracts (nvmtl_air_compute_capture.h / nvmtl_air_render_capture.h, status
 * enums and the stage 3A nvmtl_g2_backend_ops.h ABI-v1 status domain) and:
 *   - creates a runtime device whose injected submit provider is supplied by
 *     the Metal frontend (nvmtl_n3d_metal_submit_fn_t);
 *   - maps production strict-capture / G2 backend statuses to and from
 *     nvmtl_n3d_status_t so frontend errors propagate into the runtime command
 *     buffer state machine (nvmtl_n3d_cmdbuf_record / nvmtl_n3d_cmdbuf_fail);
 *   - records an already-validated strict capture (or poisons the command
 *     buffer on a frontend validation error) through the immutable plan handle
 *     supplied by the 3F plan layer.
 *
 * No Objective-C runtime, Metal framework, Vulkan/RADV, LLVM, IOKit or dynamic
 * loader call is made here; the C ABI is callable directly from the existing
 * C / C++ / Objective-C frontend translation units.
 */
#ifndef NVMTL_N3D_METAL_ADAPTER_H
#define NVMTL_N3D_METAL_ADAPTER_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_n3d_runtime.h"
#include "nvmtl_air_compute_capture.h"
#include "nvmtl_air_render_capture.h"
#include "nvmtl_g2_backend_ops.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_N3D_METAL_ADAPTER_ABI_VERSION 1u

typedef int (*nvmtl_n3d_metal_submit_fn_t)(void *ctx, const nvmtl_n3d_submit_request_t *request);

typedef struct nvmtl_n3d_metal_adapter_config {
    uint32_t abi_version; /* NVMTL_N3D_METAL_ADAPTER_ABI_VERSION */
    uint32_t struct_size; /* sizeof(nvmtl_n3d_metal_adapter_config_t) */
    const char *name;
    void *submit_ctx;
    nvmtl_n3d_metal_submit_fn_t submit; /* required injected submit callback */
    nvmtl_n3d_plan_ops_t plan;          /* optional 3F table */
    nvmtl_n3d_resource_ops_t resource;  /* optional 3E table */
    nvmtl_n3d_notify_ops_t notify;      /* optional 3G table */
    uint32_t flags;                     /* must be 0 */
    uint32_t reserved[4];
} nvmtl_n3d_metal_adapter_config_t;

typedef struct nvmtl_n3d_metal_adapter nvmtl_n3d_metal_adapter_t;

/* ---- Production status mapping (frontend error propagation) ----------------------------------------------------- */

nvmtl_n3d_status_t nvmtl_n3d_metal_status_from_compute(nvmtl_air_compute_status_t status);
nvmtl_n3d_status_t nvmtl_n3d_metal_status_from_render(nvmtl_air_render_status_t status);
nvmtl_n3d_status_t nvmtl_n3d_metal_status_from_g2_backend(nvmtl_g2_backend_status status);

/* Informational reverse mapping to the closest production status domain. */
int nvmtl_n3d_metal_status_to_compute(nvmtl_n3d_status_t status); /* returns nvmtl_air_compute_status_t */
int nvmtl_n3d_metal_status_to_render(nvmtl_n3d_status_t status);  /* returns nvmtl_air_render_status_t */
int nvmtl_n3d_metal_status_to_g2_backend(nvmtl_n3d_status_t status);

/* ---- Adapter lifecycle ----------------------------------------------------------------------------------------- */

nvmtl_n3d_status_t nvmtl_n3d_metal_adapter_create(const nvmtl_n3d_metal_adapter_config_t *config,
                                                  nvmtl_n3d_metal_adapter_t **out_adapter,
                                                  char *err, size_t err_len);

/* Destroys the wrapped runtime device first. Returns NVMTL_N3D_ERR_BUSY and keeps the adapter alive when the
 * device still has live queues; frees the adapter only after the device is destroyed. */
nvmtl_n3d_status_t nvmtl_n3d_metal_adapter_destroy(nvmtl_n3d_metal_adapter_t *adapter);

nvmtl_n3d_device_handle_t nvmtl_n3d_metal_adapter_device(const nvmtl_n3d_metal_adapter_t *adapter);

/* ---- Strict capture commit entry ------------------------------------------------------------------------------- */

typedef enum {
    NVMTL_N3D_METAL_CAPTURE_NONE = 0,
    NVMTL_N3D_METAL_CAPTURE_COMPUTE = 1,
    NVMTL_N3D_METAL_CAPTURE_RENDER = 2
} nvmtl_n3d_metal_capture_kind_t;

typedef struct nvmtl_n3d_metal_capture_record {
    uint32_t abi_version; /* NVMTL_N3D_METAL_ADAPTER_ABI_VERSION */
    uint32_t struct_size; /* sizeof(nvmtl_n3d_metal_capture_record_t) */
    nvmtl_n3d_metal_capture_kind_t kind;
    uint64_t frontend_token; /* forwarded as the record payload to the injected submit callback */
    nvmtl_n3d_plan_handle_t plan; /* immutable 3F plan handle (required when capture_status == 0) */
    const nvmtl_n3d_resource_handle_t *resources;
    uint32_t resource_count;
    int capture_status; /* NVMTL_AIR_COMPUTE_OK / NVMTL_AIR_RENDER_OK (0) or a production strict-capture error */
    uint32_t reserved[4];
} nvmtl_n3d_metal_capture_record_t;

/* For capture_status == 0: records the immutable plan/resource handles into the target command buffer through
 * nvmtl_n3d_cmdbuf_record(). For a production capture error: maps it to nvmtl_n3d_status_t and poisons the
 * command buffer with nvmtl_n3d_cmdbuf_fail(), so commit propagates the error through the runtime/3G path with
 * no submit callback and no queue sequence. Command-buffer state errors are returned unchanged. */
nvmtl_n3d_status_t nvmtl_n3d_metal_adapter_record_capture(
    nvmtl_n3d_cmdbuf_handle_t cmdbuf, const nvmtl_n3d_metal_capture_record_t *record);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_N3D_METAL_ADAPTER_H */
