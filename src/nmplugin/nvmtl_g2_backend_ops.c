/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_g2_backend_ops.c - Item 304 stage 3A: checked backend-ops boundary.
 * Pure C11, standard headers only; no runtime/AIR/backend dependencies.
 */
#include "nvmtl_g2_backend_ops.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static void backend_set_err(char *err, size_t err_len, const char *fmt, ...)
{
    if (!err || err_len == 0u) return;
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    buf[sizeof buf - 1u] = '\0';
    size_t n = strlen(buf);
    if (n >= err_len) n = err_len - 1u;
    memcpy(err, buf, n);
    err[n] = '\0';
}

const char *nvmtl_g2_backend_status_name(int status)
{
    switch (status) {
    case NVMTL_G2_BACKEND_OK:           return "ok";
    case NVMTL_G2_BACKEND_ERR_ARG:      return "null argument";
    case NVMTL_G2_BACKEND_ERR_OPS:      return "invalid backend ops";
    case NVMTL_G2_BACKEND_ERR_REJECTED: return "pipeline shape rejected";
    case NVMTL_G2_BACKEND_ERR_SHAPE:    return "invalid pipeline shape";
    case NVMTL_G2_BACKEND_ERR_BACKEND:  return "backend callback refused";
    default:                            return "unknown";
    }
}

int nvmtl_g2_backend_ops_check(const nvmtl_g2_backend_ops *ops, char *err, size_t err_len)
{
    if (err && err_len > 0u) err[0] = '\0';
    if (!ops) {
        backend_set_err(err, err_len, "null backend ops table");
        return NVMTL_G2_BACKEND_ERR_ARG;
    }
    if (ops->abi_version != NVMTL_G2_BACKEND_OPS_ABI_VERSION) {
        backend_set_err(err, err_len, "unsupported backend ops ABI version %u", ops->abi_version);
        return NVMTL_G2_BACKEND_ERR_OPS;
    }
    if (ops->struct_size != (uint32_t)sizeof(*ops)) {
        backend_set_err(err, err_len, "backend ops struct_size %u does not match %u",
                        ops->struct_size, (uint32_t)sizeof(*ops));
        return NVMTL_G2_BACKEND_ERR_OPS;
    }
    if (!ops->commit_pipeline_shape) {
        backend_set_err(err, err_len, "backend ops commit_pipeline_shape callback is null");
        return NVMTL_G2_BACKEND_ERR_OPS;
    }
    for (uint32_t i = 0u; i < 4u; i++) {
        if (ops->reserved[i] != 0u) {
            backend_set_err(err, err_len, "backend ops reserved[%u] must be zero for ABI v1", i);
            return NVMTL_G2_BACKEND_ERR_OPS;
        }
    }
    return NVMTL_G2_BACKEND_OK;
}

int nvmtl_g2_backend_submit_shape(const nvmtl_g2_backend_ops *ops,
                                  const nvmtl_g2_pipeline_shape *shape,
                                  char *err, size_t err_len)
{
    const int ops_rc = nvmtl_g2_backend_ops_check(ops, err, err_len);
    if (ops_rc != NVMTL_G2_BACKEND_OK) return ops_rc;
    if (!shape) {
        backend_set_err(err, err_len, "null pipeline shape");
        return NVMTL_G2_BACKEND_ERR_ARG;
    }
    if (shape->abi_version != NVMTL_G2_PIPELINE_SHAPE_ABI_VERSION ||
        shape->struct_size != (uint32_t)sizeof(*shape)) {
        backend_set_err(err, err_len, "pipeline shape ABI/size mismatch (abi=%u size=%u)",
                        shape->abi_version, shape->struct_size);
        return NVMTL_G2_BACKEND_ERR_SHAPE;
    }
    if (!shape->eligible || shape->reject_mask != NVMTL_G2_SHAPE_REJECT_NONE ||
        shape->reason != NVMTL_G2_SHAPE_REASON_OK) {
        backend_set_err(err, err_len, "pipeline shape is not eligible (reject=0x%08x reason=%s)",
                        shape->reject_mask, nvmtl_g2_shape_reason_name(shape->reason));
        return NVMTL_G2_BACKEND_ERR_REJECTED;
    }
    const int rc = ops->commit_pipeline_shape(ops->ctx, shape);
    if (rc != 0) {
        backend_set_err(err, err_len, "backend commit_pipeline_shape refused (rc=%d)", rc);
        return NVMTL_G2_BACKEND_ERR_BACKEND;
    }
    if (err && err_len > 0u) err[0] = '\0';
    return NVMTL_G2_BACKEND_OK;
}

int nvmtl_g2_backend_build_and_commit(const nvmtl_g2_backend_ops *ops,
                                      const nvmtl_g2_metal_pipeline_desc *metal,
                                      const nvmtl_g2_air_metadata *air,
                                      nvmtl_g2_pipeline_shape *out_shape,
                                      char *err, size_t err_len)
{
    const int ops_rc = nvmtl_g2_backend_ops_check(ops, err, err_len);
    if (ops_rc != NVMTL_G2_BACKEND_OK) return ops_rc;
    if (!out_shape) {
        backend_set_err(err, err_len, "null pipeline shape output");
        return NVMTL_G2_BACKEND_ERR_ARG;
    }
    if (nvmtl_g2_pipeline_shape_build(metal, air, out_shape, err, err_len) != 0)
        return NVMTL_G2_BACKEND_ERR_REJECTED;
    return nvmtl_g2_backend_submit_shape(ops, out_shape, err, err_len);
}
