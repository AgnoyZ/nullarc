/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_g2_backend_ops.h - Item 304 stage 3A: isolated pure-C backend
 * operation contract for Native Render G2 pipeline shapes.
 *
 * Stage 3A defines the checked handoff boundary only:
 *   - nvmtl_g2_backend_ops is an ABI-versioned table with a single stage 3A
 *     callback (commit_pipeline_shape) that a future standalone or RADV
 *     adapter implements. No production adapter is provided or wired here.
 *   - nvmtl_g2_backend_ops_check() validates the table without invoking it.
 *   - There is NO public entry point that accepts a caller-supplied/prebuilt
 *     nvmtl_g2_pipeline_shape: a mutable caller-owned shape is never trusted
 *     as commit input. The only handoff, nvmtl_g2_backend_build_and_commit(),
 *     builds a fresh checked stack-local shape from normalized Metal/AIR input
 *     and invokes commit_pipeline_shape only with that fresh local shape.
 *   - Unsupported or malformed input is rejected before any backend call.
 *     The caller-owned output remains a diagnostic snapshot only; if the ops
 *     table is invalid the stale output is invalidated first (BACKEND_OPS
 *     reject bit/reason), so an old successful snapshot cannot be mistaken
 *     for a current result.
 *
 * Pure C11, standard headers only. No Vulkan, SPIR-V, LLVM, RADV, translator,
 * IOKit or Metal includes/calls and no runtime caller yet. Stage 3B will extend
 * the adapter boundary without changing this ABI version's semantics.
 */
#ifndef NVMTL_G2_BACKEND_OPS_H
#define NVMTL_G2_BACKEND_OPS_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_g2_pipeline_shape.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_G2_BACKEND_OPS_ABI_VERSION 1u

typedef enum {
    NVMTL_G2_BACKEND_OK = 0,
    NVMTL_G2_BACKEND_ERR_ARG = -1,      /* null required argument */
    NVMTL_G2_BACKEND_ERR_OPS = -2,      /* malformed/unsupported ops table */
    NVMTL_G2_BACKEND_ERR_REJECTED = -3, /* shape rejected fail-closed; no backend call */
    NVMTL_G2_BACKEND_ERR_SHAPE = -4,    /* internal fresh-shape check failed; no backend call */
    NVMTL_G2_BACKEND_ERR_BACKEND = -5,  /* backend callback returned non-zero */
} nvmtl_g2_backend_status;

typedef struct nvmtl_g2_backend_ops {
    uint32_t abi_version;   /* must equal NVMTL_G2_BACKEND_OPS_ABI_VERSION */
    uint32_t struct_size;   /* caller sets sizeof(nvmtl_g2_backend_ops) */
    const char *name;       /* optional static diagnostic label */
    void *ctx;              /* opaque backend context */
    /* Stage 3A pipeline-shape handoff. Invoked only with a fresh checked stack-local shape
     * produced inside nvmtl_g2_backend_build_and_commit(); never with caller memory.
     * Returns 0 to accept. */
    int (*commit_pipeline_shape)(void *ctx, const nvmtl_g2_pipeline_shape *shape);
    uint32_t reserved[4];   /* must be zero for ABI v1 */
} nvmtl_g2_backend_ops;

/* Human-readable backend status name; never NULL. */
const char *nvmtl_g2_backend_status_name(int status);

/* Validate the ops table only (ABI version, struct size, callback presence, zero reserved words).
 * Never invokes the callback. Returns NVMTL_G2_BACKEND_OK or an error status. */
int nvmtl_g2_backend_ops_check(const nvmtl_g2_backend_ops *ops, char *err, size_t err_len);

/* Checked build + commit: validate ops, invalidate any stale output when ops are invalid,
 * build a fresh stack-local shape with nvmtl_g2_pipeline_shape_build(), copy the local
 * diagnostic snapshot to out_shape, revalidate the fresh local shape, and invoke
 * commit_pipeline_shape only when the fresh shape is eligible. Caller mutations to out_shape
 * can never reach the callback. Returns:
 *   NVMTL_G2_BACKEND_OK           fresh shape built and callback accepted;
 *   NVMTL_G2_BACKEND_ERR_OPS      invalid ops (out_shape invalidated with BACKEND_OPS);
 *   NVMTL_G2_BACKEND_ERR_REJECTED builder rejected normalized Metal/AIR input (no callback);
 *   NVMTL_G2_BACKEND_ERR_SHAPE    internal fresh-shape validation failed (no callback);
 *   NVMTL_G2_BACKEND_ERR_BACKEND  callback refused the fresh shape;
 *   NVMTL_G2_BACKEND_ERR_ARG      null required pointer. */
int nvmtl_g2_backend_build_and_commit(const nvmtl_g2_backend_ops *ops,
                                      const nvmtl_g2_metal_pipeline_desc *metal,
                                      const nvmtl_g2_air_metadata *air,
                                      nvmtl_g2_pipeline_shape *out_shape,
                                      char *err, size_t err_len);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_G2_BACKEND_OPS_H */
