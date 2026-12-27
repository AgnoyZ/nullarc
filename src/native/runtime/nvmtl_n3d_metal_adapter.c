/*
 * NullArc native 3D runtime core (Item 331, stage 3D) - Metal frontend adapter implementation.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 * Copyright (c) 2026 NullArc Contributors
 */
#include "nvmtl_n3d_metal_adapter.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert((int)NVMTL_N3D_RUNTIME_ABI_VERSION == 1, "runtime ABI version");
_Static_assert((int)NVMTL_N3D_OPS_ABI_VERSION == 1, "ops ABI version");
_Static_assert(sizeof(nvmtl_n3d_submit_request_t) <= 256u, "submit request stays compact");

struct nvmtl_n3d_metal_adapter {
    nvmtl_n3d_device_handle_t device;
    nvmtl_n3d_metal_submit_fn_t submit;
    void *submit_ctx;
};

/* ---- Production status mapping --------------------------------------------------------------------------------- */

nvmtl_n3d_status_t nvmtl_n3d_metal_status_from_compute(nvmtl_air_compute_status_t status)
{
    if (status == NVMTL_AIR_COMPUTE_OK) return NVMTL_N3D_OK;
    switch (status) {
    case NVMTL_AIR_COMPUTE_ERR_ARG: return NVMTL_N3D_ERR_INVALID;
    case NVMTL_AIR_COMPUTE_ERR_NOMEM: return NVMTL_N3D_ERR_NOMEM;
    case NVMTL_AIR_COMPUTE_ERR_NVSC_MAGIC:
    case NVMTL_AIR_COMPUTE_ERR_NVSC_VERSION:
    case NVMTL_AIR_COMPUTE_ERR_NVSC_STAGE:
    case NVMTL_AIR_COMPUTE_ERR_NVSC_KIND:
    case NVMTL_AIR_COMPUTE_ERR_NVSC_SIZE:
    case NVMTL_AIR_COMPUTE_ERR_NVSC_FIELD:
    case NVMTL_AIR_COMPUTE_ERR_NVSC_ISA:
    case NVMTL_AIR_COMPUTE_ERR_NVSC_LAYOUT:
    case NVMTL_AIR_COMPUTE_ERR_NVSC_SUMMARY:
    case NVMTL_AIR_COMPUTE_ERR_BIND_INDEX:
    case NVMTL_AIR_COMPUTE_ERR_BIND_UNBOUND:
    case NVMTL_AIR_COMPUTE_ERR_BIND_ALIGN:
    case NVMTL_AIR_COMPUTE_ERR_BIND_BOUNDS:
    case NVMTL_AIR_COMPUTE_ERR_SCALAR_MISSING:
    case NVMTL_AIR_COMPUTE_ERR_SCALAR_BYTES:
    case NVMTL_AIR_COMPUTE_ERR_DISPATCH_GRID:
    case NVMTL_AIR_COMPUTE_ERR_DISPATCH_TG:
    case NVMTL_AIR_COMPUTE_ERR_DISPATCH_BOUNDS:
        return NVMTL_N3D_ERR_INVALID;
    case NVMTL_AIR_COMPUTE_ERR_PIPELINE:
    case NVMTL_AIR_COMPUTE_ERR_NO_PIPELINE:
    case NVMTL_AIR_COMPUTE_ERR_DISPATCH_PREP:
        return NVMTL_N3D_ERR_UNSUPPORTED;
    case NVMTL_AIR_COMPUTE_ERR_RESOURCE:
    case NVMTL_AIR_COMPUTE_ERR_RESOURCE_LIFETIME:
    case NVMTL_AIR_COMPUTE_ERR_BIND_LIFETIME:
        return NVMTL_N3D_ERR_STALE;
    case NVMTL_AIR_COMPUTE_ERR_RESOURCE_LIMIT:
    case NVMTL_AIR_COMPUTE_ERR_DISPATCH_LIMIT:
    case NVMTL_AIR_COMPUTE_ERR_CAPTURE_FULL:
        return NVMTL_N3D_ERR_OVERFLOW;
    case NVMTL_AIR_COMPUTE_ERR_CAPTURE_EMPTY:
    case NVMTL_AIR_COMPUTE_ERR_CAPTURE_INVALID:
        return NVMTL_N3D_ERR_STATE;
    default:
        return (status < 0) ? NVMTL_N3D_ERR_UNSUPPORTED : NVMTL_N3D_ERR_INVALID;
    }
}

nvmtl_n3d_status_t nvmtl_n3d_metal_status_from_render(nvmtl_air_render_status_t status)
{
    if (status == NVMTL_AIR_RENDER_OK) return NVMTL_N3D_OK;
    switch (status) {
    case NVMTL_AIR_RENDER_ERR_ARG: return NVMTL_N3D_ERR_INVALID;
    case NVMTL_AIR_RENDER_ERR_NOMEM: return NVMTL_N3D_ERR_NOMEM;
    case NVMTL_AIR_RENDER_ERR_NVSC_MAGIC:
    case NVMTL_AIR_RENDER_ERR_NVSC_VERSION:
    case NVMTL_AIR_RENDER_ERR_NVSC_STAGE:
    case NVMTL_AIR_RENDER_ERR_NVSC_KIND:
    case NVMTL_AIR_RENDER_ERR_NVSC_SIZE:
    case NVMTL_AIR_RENDER_ERR_NVSC_FIELD:
    case NVMTL_AIR_RENDER_ERR_NVSC_ISA:
    case NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT:
    case NVMTL_AIR_RENDER_ERR_NVSC_SUMMARY:
    case NVMTL_AIR_RENDER_ERR_BIND_INDEX:
    case NVMTL_AIR_RENDER_ERR_BIND_UNBOUND:
    case NVMTL_AIR_RENDER_ERR_BIND_ALIGN:
    case NVMTL_AIR_RENDER_ERR_BIND_BOUNDS:
    case NVMTL_AIR_RENDER_ERR_TARGET_FORMAT:
    case NVMTL_AIR_RENDER_ERR_TARGET_DIM:
    case NVMTL_AIR_RENDER_ERR_TARGET_PITCH:
    case NVMTL_AIR_RENDER_ERR_TARGET_BOUNDS:
    case NVMTL_AIR_RENDER_ERR_VIEWPORT:
    case NVMTL_AIR_RENDER_ERR_SCISSOR:
    case NVMTL_AIR_RENDER_ERR_DRAW_TYPE:
    case NVMTL_AIR_RENDER_ERR_DRAW_RANGE:
    case NVMTL_AIR_RENDER_ERR_DRAW_INSTANCE:
        return NVMTL_N3D_ERR_INVALID;
    case NVMTL_AIR_RENDER_ERR_PIPELINE:
    case NVMTL_AIR_RENDER_ERR_NO_PIPELINE:
    case NVMTL_AIR_RENDER_ERR_PIPELINE_STAGE:
    case NVMTL_AIR_RENDER_ERR_PIPELINE_INTERFACE:
    case NVMTL_AIR_RENDER_ERR_DRAW_PREP:
        return NVMTL_N3D_ERR_UNSUPPORTED;
    case NVMTL_AIR_RENDER_ERR_RESOURCE:
    case NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME:
    case NVMTL_AIR_RENDER_ERR_BIND_LIFETIME:
        return NVMTL_N3D_ERR_STALE;
    case NVMTL_AIR_RENDER_ERR_RESOURCE_LIMIT:
    case NVMTL_AIR_RENDER_ERR_DRAW_LIMIT:
    case NVMTL_AIR_RENDER_ERR_CAPTURE_FULL:
        return NVMTL_N3D_ERR_OVERFLOW;
    case NVMTL_AIR_RENDER_ERR_PASS_INVALID:
    case NVMTL_AIR_RENDER_ERR_PASS_STATE:
    case NVMTL_AIR_RENDER_ERR_ORDER:
    case NVMTL_AIR_RENDER_ERR_ENDED:
    case NVMTL_AIR_RENDER_ERR_CAPTURE_EMPTY:
    case NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID:
        return NVMTL_N3D_ERR_STATE;
    default:
        return (status < 0) ? NVMTL_N3D_ERR_UNSUPPORTED : NVMTL_N3D_ERR_INVALID;
    }
}

nvmtl_n3d_status_t nvmtl_n3d_metal_status_from_g2_backend(nvmtl_g2_backend_status status)
{
    switch (status) {
    case NVMTL_G2_BACKEND_OK:             return NVMTL_N3D_OK;
    case NVMTL_G2_BACKEND_ERR_ARG:        return NVMTL_N3D_ERR_INVALID;
    case NVMTL_G2_BACKEND_ERR_OPS:        return NVMTL_N3D_ERR_INVALID;
    case NVMTL_G2_BACKEND_ERR_REJECTED:   return NVMTL_N3D_ERR_UNSUPPORTED;
    case NVMTL_G2_BACKEND_ERR_SHAPE:      return NVMTL_N3D_ERR_INVALID;
    case NVMTL_G2_BACKEND_ERR_BACKEND:    return NVMTL_N3D_ERR_TRANSPORT;
    default:                              return NVMTL_N3D_ERR_UNSUPPORTED;
    }
}

int nvmtl_n3d_metal_status_to_compute(nvmtl_n3d_status_t status)
{
    switch (status) {
    case NVMTL_N3D_OK:              return (int)NVMTL_AIR_COMPUTE_OK;
    case NVMTL_N3D_ERR_INVALID:     return (int)NVMTL_AIR_COMPUTE_ERR_ARG;
    case NVMTL_N3D_ERR_NOMEM:       return (int)NVMTL_AIR_COMPUTE_ERR_NOMEM;
    case NVMTL_N3D_ERR_STALE:       return (int)NVMTL_AIR_COMPUTE_ERR_RESOURCE_LIFETIME;
    case NVMTL_N3D_ERR_OVERFLOW:    return (int)NVMTL_AIR_COMPUTE_ERR_CAPTURE_FULL;
    case NVMTL_N3D_ERR_STATE:       return (int)NVMTL_AIR_COMPUTE_ERR_CAPTURE_INVALID;
    case NVMTL_N3D_ERR_UNSUPPORTED: return (int)NVMTL_AIR_COMPUTE_ERR_PIPELINE;
    case NVMTL_N3D_ERR_TRANSPORT:   return (int)NVMTL_AIR_COMPUTE_ERR_DISPATCH_PREP;
    case NVMTL_N3D_ERR_DEVICE_LOST: return (int)NVMTL_AIR_COMPUTE_ERR_DISPATCH_PREP;
    case NVMTL_N3D_ERR_BUSY:        return (int)NVMTL_AIR_COMPUTE_ERR_CAPTURE_FULL;
    case NVMTL_N3D_ERR_TIMEOUT:     return (int)NVMTL_AIR_COMPUTE_ERR_DISPATCH_PREP;
    default:                        return (int)NVMTL_AIR_COMPUTE_ERR_ARG;
    }
}

int nvmtl_n3d_metal_status_to_render(nvmtl_n3d_status_t status)
{
    switch (status) {
    case NVMTL_N3D_OK:              return (int)NVMTL_AIR_RENDER_OK;
    case NVMTL_N3D_ERR_INVALID:     return (int)NVMTL_AIR_RENDER_ERR_ARG;
    case NVMTL_N3D_ERR_NOMEM:       return (int)NVMTL_AIR_RENDER_ERR_NOMEM;
    case NVMTL_N3D_ERR_STALE:       return (int)NVMTL_AIR_RENDER_ERR_RESOURCE_LIFETIME;
    case NVMTL_N3D_ERR_OVERFLOW:    return (int)NVMTL_AIR_RENDER_ERR_CAPTURE_FULL;
    case NVMTL_N3D_ERR_STATE:       return (int)NVMTL_AIR_RENDER_ERR_CAPTURE_INVALID;
    case NVMTL_N3D_ERR_UNSUPPORTED: return (int)NVMTL_AIR_RENDER_ERR_PIPELINE;
    case NVMTL_N3D_ERR_TRANSPORT:   return (int)NVMTL_AIR_RENDER_ERR_DRAW_PREP;
    case NVMTL_N3D_ERR_DEVICE_LOST: return (int)NVMTL_AIR_RENDER_ERR_PASS_INVALID;
    case NVMTL_N3D_ERR_BUSY:        return (int)NVMTL_AIR_RENDER_ERR_CAPTURE_FULL;
    case NVMTL_N3D_ERR_TIMEOUT:     return (int)NVMTL_AIR_RENDER_ERR_DRAW_PREP;
    default:                        return (int)NVMTL_AIR_RENDER_ERR_ARG;
    }
}

int nvmtl_n3d_metal_status_to_g2_backend(nvmtl_n3d_status_t status)
{
    switch (status) {
    case NVMTL_N3D_OK:              return (int)NVMTL_G2_BACKEND_OK;
    case NVMTL_N3D_ERR_INVALID:     return (int)NVMTL_G2_BACKEND_ERR_ARG;
    case NVMTL_N3D_ERR_UNSUPPORTED: return (int)NVMTL_G2_BACKEND_ERR_REJECTED;
    case NVMTL_N3D_ERR_TRANSPORT:   return (int)NVMTL_G2_BACKEND_ERR_BACKEND;
    default:                        return (int)NVMTL_G2_BACKEND_ERR_SHAPE;
    }
}

/* ---- Submit bridge and adapter lifecycle ----------------------------------------------------------------------- */

static int n3d_metal_submit_bridge(void *ctx, const nvmtl_n3d_submit_request_t *request)
{
    nvmtl_n3d_metal_adapter_t *adapter = (nvmtl_n3d_metal_adapter_t *)ctx;
    if (!adapter || !adapter->submit) return NVMTL_N3D_ERR_INVALID;
    return adapter->submit(adapter->submit_ctx, request);
}

nvmtl_n3d_status_t nvmtl_n3d_metal_adapter_create(const nvmtl_n3d_metal_adapter_config_t *config,
                                                  nvmtl_n3d_metal_adapter_t **out_adapter,
                                                  char *err, size_t err_len)
{
    if (err && err_len > 0u) err[0] = '\0';
    if (!config || !out_adapter)
        return NVMTL_N3D_ERR_INVALID;
    *out_adapter = NULL;
    if (config->abi_version != NVMTL_N3D_METAL_ADAPTER_ABI_VERSION ||
        config->struct_size != (uint32_t)sizeof(nvmtl_n3d_metal_adapter_config_t) ||
        config->flags != 0u || config->reserved[0] != 0u || config->reserved[1] != 0u ||
        config->reserved[2] != 0u || config->reserved[3] != 0u) {
        if (err && err_len > 0u) (void)snprintf(err, err_len, "metal_adapter: invalid config header");
        return NVMTL_N3D_ERR_INVALID;
    }
    if (!config->submit) {
        if (err && err_len > 0u) (void)snprintf(err, err_len, "metal_adapter: submit callback required");
        return NVMTL_N3D_ERR_INVALID;
    }

    nvmtl_n3d_metal_adapter_t *adapter = (nvmtl_n3d_metal_adapter_t *)calloc(1u, sizeof(*adapter));
    if (!adapter) return NVMTL_N3D_ERR_NOMEM;
    adapter->submit = config->submit;
    adapter->submit_ctx = config->submit_ctx;

    nvmtl_n3d_device_config_t dcfg;
    memset(&dcfg, 0, sizeof(dcfg));
    dcfg.abi_version = NVMTL_N3D_RUNTIME_ABI_VERSION;
    dcfg.struct_size = (uint32_t)sizeof(dcfg);
    dcfg.name = config->name;
    dcfg.submit.abi_version = NVMTL_N3D_OPS_ABI_VERSION;
    dcfg.submit.struct_size = (uint32_t)sizeof(dcfg.submit);
    dcfg.submit.name = config->name;
    dcfg.submit.ctx = adapter;
    dcfg.submit.submit = n3d_metal_submit_bridge;
    dcfg.plan = config->plan;
    dcfg.resource = config->resource;
    dcfg.notify = config->notify;

    nvmtl_n3d_device_handle_t device = NVMTL_N3D_HANDLE_NONE;
    nvmtl_n3d_status_t st = nvmtl_n3d_device_create(&dcfg, &device, err, err_len);
    if (st != NVMTL_N3D_OK) {
        free(adapter);
        return st;
    }
    adapter->device = device;
    *out_adapter = adapter;
    return NVMTL_N3D_OK;
}

nvmtl_n3d_status_t nvmtl_n3d_metal_adapter_destroy(nvmtl_n3d_metal_adapter_t *adapter)
{
    if (!adapter) return NVMTL_N3D_ERR_INVALID;
    nvmtl_n3d_status_t st = nvmtl_n3d_device_destroy(adapter->device);
    if (st != NVMTL_N3D_OK) return st;
    adapter->device = NVMTL_N3D_HANDLE_NONE;
    free(adapter);
    return NVMTL_N3D_OK;
}

nvmtl_n3d_device_handle_t nvmtl_n3d_metal_adapter_device(const nvmtl_n3d_metal_adapter_t *adapter)
{
    return adapter ? adapter->device : NVMTL_N3D_HANDLE_NONE;
}

/* ---- Strict capture record entry ------------------------------------------------------------------------------- */

nvmtl_n3d_status_t nvmtl_n3d_metal_adapter_record_capture(
    nvmtl_n3d_cmdbuf_handle_t cmdbuf, const nvmtl_n3d_metal_capture_record_t *record)
{
    if (!record) return NVMTL_N3D_ERR_INVALID;
    if (record->abi_version != NVMTL_N3D_METAL_ADAPTER_ABI_VERSION ||
        record->struct_size != (uint32_t)sizeof(nvmtl_n3d_metal_capture_record_t) ||
        record->reserved[0] != 0u || record->reserved[1] != 0u ||
        record->reserved[2] != 0u || record->reserved[3] != 0u)
        return NVMTL_N3D_ERR_INVALID;
    if (record->kind != NVMTL_N3D_METAL_CAPTURE_COMPUTE &&
        record->kind != NVMTL_N3D_METAL_CAPTURE_RENDER)
        return NVMTL_N3D_ERR_INVALID;

    if (record->capture_status != 0) {
        nvmtl_n3d_status_t mapped = (record->kind == NVMTL_N3D_METAL_CAPTURE_COMPUTE)
            ? nvmtl_n3d_metal_status_from_compute((nvmtl_air_compute_status_t)record->capture_status)
            : nvmtl_n3d_metal_status_from_render((nvmtl_air_render_status_t)record->capture_status);
        if (mapped == NVMTL_N3D_OK) mapped = NVMTL_N3D_ERR_INVALID;
        nvmtl_n3d_status_t failst = nvmtl_n3d_cmdbuf_fail(cmdbuf, mapped);
        if (failst != NVMTL_N3D_OK) return failst;
        return mapped;
    }

    nvmtl_n3d_record_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.abi_version = NVMTL_N3D_RECORD_ABI_VERSION;
    desc.struct_size = (uint32_t)sizeof(desc);
    desc.plan = record->plan;
    desc.payload = record->frontend_token;
    desc.resources = record->resources;
    desc.resource_count = record->resource_count;
    return nvmtl_n3d_cmdbuf_record(cmdbuf, &desc);
}
