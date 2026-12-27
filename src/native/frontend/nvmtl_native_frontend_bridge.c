/*
 * NullArc - Item 338 (stage 3I) strict Objective-C bridge C-side translation.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Compiled as a separate C translation unit so the full 3H/3D/3E headers are
 * never included beside NVMTLObjects.h (which defines a pre-existing enum
 * collision). It exposes only the lightweight plain-C bridge declared in
 * nvmtl_native_frontend_objc.h. No ObjC runtime, Metal, Vulkan/RADV/Turnip,
 * metal2vulkan, LLVM or dynamic-loader dependency exists here.
 */
#include "nvmtl_native_frontend_objc.h"
#include "nvmtl_native_frontend.h"

#include <stdio.h>
#include <string.h>

static struct nvmtl_native_frontend *g_bound_fe;

static void fe_bridge_terminal_listener(void *ctx,
                                        const nvmtl_native_frontend_terminal_event_t *ev)
{
    (void)ctx;
    if (!ev) return;
    nvmtl_native_frontend_objc_terminal_t out;
    memset(&out, 0, sizeof out);
    out.cmdbuf = ev->cmdbuf;
    out.objc_token = ev->objc_token;
    out.queue_id = ev->queue_id;
    out.seq = ev->seq;
    out.backend_seqno = ev->backend_seqno;
    out.plan_digest = ev->plan_digest;
    out.plan = ev->plan;
    out.status = (int64_t)ev->status;
    out.frontend_status = (int32_t)nvmtl_native_frontend_status_from_n3d(ev->status);
    out.timed_out_before_resolution = ev->timed_out_before_resolution;
    out.resource_count = ev->resource_count;
    for (uint32_t i = 0u; i < ev->resource_count && i < 32u; i++)
        out.resources[i] = ev->resources[i];
    (void)nvmtl_native_frontend_objc_terminal_message(&out, out.message,
                                                      sizeof out.message);
    nvmtl_native_frontend_objc_deliver_terminal(&out);
}

int nvmtl_native_frontend_objc_bridge_attach(struct nvmtl_native_frontend *fe)
{
    g_bound_fe = fe;
    if (!fe) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    return (int)nvmtl_native_frontend_set_terminal_listener(
        fe, fe, fe_bridge_terminal_listener);
}

struct nvmtl_native_frontend *nvmtl_native_frontend_objc_bridge_bound(void)
{
    return g_bound_fe;
}

int nvmtl_native_frontend_objc_ensure_queue(struct nvmtl_native_frontend *fe,
                                            uint64_t token, uint64_t *out_handle,
                                            char *err, size_t err_len)
{
    if (err && err_len) err[0] = '\0';
    if (!fe || !out_handle) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    *out_handle = NVMTL_NATIVE_FRONTEND_HANDLE_NONE;
    uint64_t h = NVMTL_NATIVE_FRONTEND_HANDLE_NONE;
    int rc = nvmtl_native_frontend_queue_lookup(fe, token, &h);
    if (rc == (int)NVMTL_NATIVE_FRONTEND_OK) {
        *out_handle = h;
        return rc;
    }
    return nvmtl_native_frontend_queue_register(fe, token, NVMTL_NATIVE_QUEUE_GFX, 0u,
                                                out_handle);
}

int nvmtl_native_frontend_objc_commit(struct nvmtl_native_frontend *fe,
                                      uint64_t queue_handle, uint64_t objc_token,
                                      const nvmtl_native_frontend_objc_source_t *sources,
                                      uint32_t source_count,
                                      nvmtl_native_frontend_objc_commit_result_t *out,
                                      char *err, size_t err_len)
{
    if (err && err_len) err[0] = '\0';
    if (out) memset(out, 0, sizeof(*out));
    if (!fe || !sources || source_count == 0u || !out || source_count > 16u) {
        if (err && err_len) snprintf(err, err_len, "invalid bridge commit arguments");
        return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    }
    nvmtl_native_frontend_source_t srcs[16];
    memset(srcs, 0, sizeof srcs);
    for (uint32_t i = 0u; i < source_count; i++) {
        if (sources[i].kind == NVMTL_NATIVE_FRONTEND_OBJC_KIND_COMPUTE) {
            srcs[i].kind = NVMTL_NATIVE_PLAN_PASS_COMPUTE;
            srcs[i].compute_capture = (const nvmtl_air_compute_capture_t *)sources[i].capture;
        } else if (sources[i].kind == NVMTL_NATIVE_FRONTEND_OBJC_KIND_RENDER) {
            srcs[i].kind = NVMTL_NATIVE_PLAN_PASS_RENDER;
            srcs[i].render_capture = (const nvmtl_air_render_capture_t *)sources[i].capture;
        } else {
            if (err && err_len) snprintf(err, err_len, "unknown bridge source kind");
            return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
        }
    }
    nvmtl_native_frontend_commit_desc_t desc;
    memset(&desc, 0, sizeof desc);
    desc.abi_version = NVMTL_NATIVE_FRONTEND_ABI_VERSION;
    desc.struct_size = (uint32_t)sizeof desc;
    desc.queue = queue_handle;
    desc.objc_token = objc_token;
    desc.sources = srcs;
    desc.source_count = source_count;
    nvmtl_native_frontend_commit_result_t res;
    memset(&res, 0, sizeof res);
    char local_err[256];
    local_err[0] = 0;
    int rc = nvmtl_native_frontend_commit(fe, &desc, &res, local_err, sizeof local_err);
    out->abi_version = (uint32_t)NVMTL_NATIVE_FRONTEND_ABI_VERSION;
    out->struct_size = (uint32_t)sizeof(*out);
    out->accepted = res.accepted;
    out->status = rc;
    out->terminal_status = (int64_t)res.terminal_status;
    out->cmdbuf = res.cmdbuf;
    out->queue = res.queue;
    out->queue_id = res.queue_id;
    out->seq = res.seq;
    out->backend_seqno = res.backend_seqno;
    out->plan_digest = res.plan_digest;
    out->plan = res.plan;
    out->pass_count = res.pass_count;
    out->op_count = res.op_count;
    out->compute_passes = res.compute_passes;
    out->render_passes = res.render_passes;
    out->resource_count = res.resource_count;
    snprintf(out->err, sizeof out->err, "%s", local_err[0] ? local_err : "");
    if (err && err_len) snprintf(err, err_len, "%s", out->err);
    return rc;
}

int nvmtl_native_frontend_objc_cmdbuf_destroy(struct nvmtl_native_frontend *fe,
                                              uint64_t handle)
{
    if (!fe) return (int)NVMTL_NATIVE_FRONTEND_ERR_STALE;
    return nvmtl_native_frontend_cmdbuf_destroy(fe, handle);
}

int nvmtl_native_frontend_objc_queue_detach_token(struct nvmtl_native_frontend *fe,
                                                  uint64_t token)
{
    if (!fe || token == 0u) return (int)NVMTL_NATIVE_FRONTEND_ERR_INVALID;
    return nvmtl_native_frontend_queue_detach_token(fe, token);
}

int nvmtl_native_frontend_objc_queue_destroy(struct nvmtl_native_frontend *fe,
                                             uint64_t handle)
{
    if (!fe) return (int)NVMTL_NATIVE_FRONTEND_ERR_STALE;
    return nvmtl_native_frontend_queue_destroy(fe, handle);
}

const char *nvmtl_native_frontend_objc_status_name(int64_t status)
{
    return nvmtl_n3d_status_name((nvmtl_n3d_status_t)status);
}

const char *nvmtl_native_frontend_objc_frontend_status_name(int32_t status)
{
    return nvmtl_native_frontend_status_str((nvmtl_native_frontend_status_t)status);
}

int nvmtl_native_frontend_objc_terminal_message(const nvmtl_native_frontend_objc_terminal_t *ev,
                                                char *buf, size_t buf_len)
{
    if (!buf || buf_len == 0u) return -1;
    if (!ev) {
        snprintf(buf, buf_len, "native frontend terminal event missing");
        return -1;
    }
    if (ev->status == 0) {
        buf[0] = '\0';
        return 0;
    }
    nvmtl_native_frontend_status_t fst =
        nvmtl_native_frontend_status_from_n3d((nvmtl_n3d_status_t)ev->status);
    snprintf(buf, buf_len,
             "native frontend submission failed (%s/%s; queue=0x%llx seq=%llu); no GPU submission performed",
             nvmtl_native_frontend_status_str(fst),
             nvmtl_n3d_status_name((nvmtl_n3d_status_t)ev->status),
             (unsigned long long)ev->queue_id, (unsigned long long)ev->seq);
    return 0;
}
