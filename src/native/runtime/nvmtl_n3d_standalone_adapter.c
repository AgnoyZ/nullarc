/*
 * NullArc native 3D runtime core (Item 331, stage 3D) - 2N standalone build adapter implementation.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 * Copyright (c) 2026 NullArc Contributors
 */
#include "nvmtl_n3d_standalone_adapter.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    nvmtl_n3d_queue_handle_t queue_handle;
    nvmtl_n3d_submit_seq_t runtime_seq;
} n3d_standalone_pending_t;

struct nvmtl_n3d_standalone_adapter {
    nvmtl_n3d_device_handle_t device;
    nvmtl_native_cmdsched *cmdsched;
    void *encode_ctx;
    nvmtl_n3d_standalone_encode_fn_t encode;
};

nvmtl_n3d_status_t nvmtl_n3d_standalone_status_from_native(nvmtl_native_status status)
{
    switch (status) {
    case NVMTL_NATIVE_OK:            return NVMTL_N3D_OK;
    case NVMTL_NATIVE_ERR_INVALID:   return NVMTL_N3D_ERR_INVALID;
    case NVMTL_NATIVE_ERR_NOMEM:     return NVMTL_N3D_ERR_NOMEM;
    case NVMTL_NATIVE_ERR_BUSY:      return NVMTL_N3D_ERR_BUSY;
    case NVMTL_NATIVE_ERR_TIMEOUT:   return NVMTL_N3D_ERR_TIMEOUT;
    case NVMTL_NATIVE_ERR_STALE:     return NVMTL_N3D_ERR_STALE;
    case NVMTL_NATIVE_ERR_OVERFLOW:  return NVMTL_N3D_ERR_OVERFLOW;
    case NVMTL_NATIVE_ERR_DEVICE_LOST: return NVMTL_N3D_ERR_DEVICE_LOST;
    case NVMTL_NATIVE_ERR_TRANSPORT: return NVMTL_N3D_ERR_TRANSPORT;
    case NVMTL_NATIVE_ERR_UNSUPPORTED: return NVMTL_N3D_ERR_UNSUPPORTED;
    case NVMTL_NATIVE_ERR_VA_OVERLAP: return NVMTL_N3D_ERR_INVALID;
    default:
        return ((int)status < 0) ? NVMTL_N3D_ERR_TRANSPORT : NVMTL_N3D_ERR_INVALID;
    }
}

static void n3d_standalone_cmdsched_complete(void *user_ctx, nvmtl_native_queue_kind queue_kind,
                                             uint64_t submit_seq, nvmtl_native_status status)
{
    (void)queue_kind;
    (void)submit_seq;
    n3d_standalone_pending_t *p = (n3d_standalone_pending_t *)user_ctx;
    if (!p) return;
    nvmtl_n3d_status_t st = nvmtl_n3d_standalone_status_from_native(status);
    (void)nvmtl_n3d_queue_complete((nvmtl_n3d_queue_handle_t)p->queue_handle, p->runtime_seq, st);
    free(p);
}

static int n3d_standalone_submit_bridge(void *ctx, const nvmtl_n3d_submit_request_t *request)
{
    nvmtl_n3d_standalone_adapter_t *adapter = (nvmtl_n3d_standalone_adapter_t *)ctx;
    if (!adapter || !adapter->encode || !adapter->cmdsched || !request)
        return NVMTL_N3D_ERR_INVALID;
    nvmtl_native_submit_desc desc;
    memset(&desc, 0, sizeof(desc));
    char eerr[128];
    eerr[0] = '\0';
    int erc = adapter->encode(adapter->encode_ctx, request, &desc, eerr, sizeof(eerr));
    if (erc != 0) {
        return (erc < 0) ? erc : (int)NVMTL_N3D_ERR_TRANSPORT;
    }
    if (!desc.ib || desc.ib_dwords == 0u) return NVMTL_N3D_ERR_INVALID;

    n3d_standalone_pending_t *pending =
        (n3d_standalone_pending_t *)calloc(1u, sizeof(*pending));
    if (!pending) return NVMTL_N3D_ERR_NOMEM;
    pending->queue_handle = (nvmtl_n3d_queue_handle_t)request->queue_id;
    pending->runtime_seq = request->seq;
    desc.queue_kind = request->queue_kind;
    desc.callback = n3d_standalone_cmdsched_complete;
    desc.user_ctx = pending;

    uint64_t native_seq = 0u;
    nvmtl_native_status nst = nvmtl_native_cmdsched_submit(adapter->cmdsched, &desc, &native_seq);
    if (nst != NVMTL_NATIVE_OK) {
        free(pending);
        return (int)nvmtl_n3d_standalone_status_from_native(nst);
    }
    return 0;
}

nvmtl_n3d_status_t nvmtl_n3d_standalone_adapter_create(
    const nvmtl_n3d_standalone_adapter_config_t *config,
    nvmtl_n3d_standalone_adapter_t **out_adapter,
    char *err, size_t err_len)
{
    if (err && err_len > 0u) err[0] = '\0';
    if (!config || !out_adapter)
        return NVMTL_N3D_ERR_INVALID;
    *out_adapter = NULL;
    if (config->abi_version != NVMTL_N3D_STANDALONE_ADAPTER_ABI_VERSION ||
        config->struct_size != (uint32_t)sizeof(nvmtl_n3d_standalone_adapter_config_t) ||
        config->flags != 0u || config->reserved[0] != 0u || config->reserved[1] != 0u ||
        config->reserved[2] != 0u || config->reserved[3] != 0u) {
        if (err && err_len > 0u)
            (void)snprintf(err, err_len, "standalone_adapter: invalid config header");
        return NVMTL_N3D_ERR_INVALID;
    }
    if (!config->cmdsched || !config->encode) {
        if (err && err_len > 0u)
            (void)snprintf(err, err_len, "standalone_adapter: cmdsched and encode callback required");
        return NVMTL_N3D_ERR_INVALID;
    }

    nvmtl_n3d_standalone_adapter_t *adapter =
        (nvmtl_n3d_standalone_adapter_t *)calloc(1u, sizeof(*adapter));
    if (!adapter) return NVMTL_N3D_ERR_NOMEM;
    adapter->cmdsched = config->cmdsched;
    adapter->encode = config->encode;
    adapter->encode_ctx = config->encode_ctx;

    nvmtl_n3d_device_config_t dcfg;
    memset(&dcfg, 0, sizeof(dcfg));
    dcfg.abi_version = NVMTL_N3D_RUNTIME_ABI_VERSION;
    dcfg.struct_size = (uint32_t)sizeof(dcfg);
    dcfg.name = config->name;
    dcfg.submit.abi_version = NVMTL_N3D_OPS_ABI_VERSION;
    dcfg.submit.struct_size = (uint32_t)sizeof(dcfg.submit);
    dcfg.submit.name = config->name;
    dcfg.submit.ctx = adapter;
    dcfg.submit.submit = n3d_standalone_submit_bridge;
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

nvmtl_n3d_status_t nvmtl_n3d_standalone_adapter_destroy(nvmtl_n3d_standalone_adapter_t *adapter)
{
    if (!adapter) return NVMTL_N3D_ERR_INVALID;
    nvmtl_n3d_status_t st = nvmtl_n3d_device_destroy(adapter->device);
    if (st != NVMTL_N3D_OK) return st;
    adapter->device = NVMTL_N3D_HANDLE_NONE;
    free(adapter);
    return NVMTL_N3D_OK;
}

nvmtl_n3d_device_handle_t nvmtl_n3d_standalone_adapter_device(
    const nvmtl_n3d_standalone_adapter_t *adapter)
{
    return adapter ? adapter->device : NVMTL_N3D_HANDLE_NONE;
}

nvmtl_n3d_status_t nvmtl_n3d_standalone_adapter_poll(nvmtl_n3d_standalone_adapter_t *adapter,
                                                     nvmtl_native_poll_result *out_result)
{
    if (!adapter || !adapter->cmdsched) return NVMTL_N3D_ERR_INVALID;
    nvmtl_native_status nst = nvmtl_native_cmdsched_poll_completions(adapter->cmdsched, out_result);
    nvmtl_n3d_status_t st = nvmtl_n3d_standalone_status_from_native(nst);
    if (st != NVMTL_N3D_OK) {
        (void)nvmtl_n3d_device_latch_lost(adapter->device, st);
    }
    return st;
}
