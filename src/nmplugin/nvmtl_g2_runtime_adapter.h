/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_g2_runtime_adapter.h - Item 309 stage 3B: production adapter from
 * the actual captured G2 runtime descriptor + Graphics ABI v2 AIR metadata
 * producers into the backend-neutral pipeline-shape / backend-ops boundary.
 *
 * Scope and isolation:
 *   - Consumes only already-captured plain-data producer structs:
 *       * nvmtl_g2_runtime_pipeline        (Objective-C setRenderPipelineState
 *                                           capture -> nvmtl_g2_runtime_capture_set_pipeline)
 *       * nvmtl_g2_runtime_depth_stencil   (setDepthStencilState capture)
 *       * nvmtl_g2_runtime_depth_attachment (render-pass attachment capture)
 *       * nvmtl_g1_runtime_compiled_shader (Graphics ABI v2 compile result + parsed
 *                                           !air.vertex / !air.fragment binding map)
 *   - Performs no Vulkan, SPIR-V, LLVM, translator, RADV, IOKit, Metal framework,
 *     dlopen/dlsym, subprocess or environment reads/calls. The translation unit
 *     imports only libc memory/string formatting symbols.
 *   - Missing producer metadata (unset shader stage, missing parsed AIR binding
 *     map, missing depth-attachment format, missing compiled shader) is rejected
 *     fail-closed with an explicit shape reject bit/reason; no defaults are
 *     invented to keep an unshaped pipeline alive.
 *   - The in-tree commit adapter copies the fresh stack-local shape into
 *     caller-owned nvmtl_g2_committed_shape storage; it never retains the
 *     transient callback pointer.
 *   - This module is not yet called by nvmtl_native_render_g2_runtime.c: the
 *     default RADV/compat path, fallback telemetry and the default-OFF
 *     standalone G2 gate are unchanged. No runtime independence claim is made.
 */
#ifndef NVMTL_G2_RUNTIME_ADAPTER_H
#define NVMTL_G2_RUNTIME_ADAPTER_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_g2_backend_ops.h"
#include "nvmtl_g2_pipeline_shape.h"
#include "nvmtl_native_render_g1_runtime.h"
#include "nvmtl_native_render_g2_runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_G2_ADAPTER_ABI_VERSION 1u

typedef enum {
    NVMTL_G2_ADAPTER_OK = 0,
    NVMTL_G2_ADAPTER_ERR_ARG = -1,              /* null required pointer */
    NVMTL_G2_ADAPTER_ERR_MISSING_METADATA = -2, /* required producer metadata absent */
    NVMTL_G2_ADAPTER_ERR_MALFORMED = -3,        /* inconsistent producer state */
} nvmtl_g2_adapter_status;

/* Producer-side captured state. All pointers refer to the existing plain-data
 * structs populated by the capture / compile producers; fields are read only. */
typedef struct {
    /* Captured MTLRenderPipelineDescriptor projection (color attachments, sample
     * count, unsupported features, vertex descriptor, FC bindings are not shape inputs). */
    const nvmtl_g2_runtime_pipeline *pipeline;
    /* Captured MTLDepthStencilState projection (nvmtl_g2_runtime_capture_set_depth_stencil). */
    const nvmtl_g2_runtime_depth_stencil *depth_stencil;
    /* Captured per-draw fixed-state snapshot values (g2_rt_fixed_snapshot). */
    uint32_t depth_clip_mode;    /* raw MTLDepthClipMode from setDepthClipMode */
    uint32_t cull_mode;          /* raw MTLCullMode value */
    uint32_t front_face_winding; /* raw MTLWinding value */
    int      line_fill;          /* captured setTriangleFillMode lines flag (0/1) */
    int      depth_bias;         /* captured setDepthBias enable flag (0/1) */
    /* Render-pass attachment descriptors from nvmtl_g2_runtime_capture_set_pass_info
     * and nvmtl_g2_runtime_capture_set_depth_attachment. */
    uint32_t declares_depth_attachment;
    uint32_t declares_stencil_attachment;
    const nvmtl_g2_runtime_depth_attachment *depth_attachment;
    /* Compiled Graphics ABI v2 VS/PS metadata from
     * nvmtl_g2_runtime_compile_graphics_air[_fc] (stage set by the converter). */
    const nvmtl_g1_runtime_compiled_shader *vs;
    const nvmtl_g1_runtime_compiled_shader *ps;
} nvmtl_g2_runtime_adapter_input;

/* Normalized builder input produced from the producer structs above. */
typedef struct {
    nvmtl_g2_metal_pipeline_desc metal;
    nvmtl_g2_air_metadata air;
} nvmtl_g2_normalized_pipeline;

/* Caller-owned committed copy of the validated fresh pipeline shape. It stores
 * values only (never the transient stack-local callback pointer). */
typedef struct {
    uint32_t abi_version;    /* NVMTL_G2_ADAPTER_ABI_VERSION after init */
    uint32_t valid;          /* 1 iff the last commit callback accepted a shape */
    uint32_t callback_calls; /* entry count of nvmtl_g2_commit_shape_copy */
    uint32_t commit_count;   /* accepted commits */
    nvmtl_g2_pipeline_shape shape;
} nvmtl_g2_committed_shape;

const char *nvmtl_g2_adapter_status_name(int status);

/* Reset a committed-shape record (clears stale shape/valid/counters, sets ABI). */
void nvmtl_g2_committed_shape_init(nvmtl_g2_committed_shape *committed);

/* In-tree production nvmtl_g2_backend_ops adapter: commit_pipeline_shape
 * validates the fresh shape and copies it by value into `dst`. Returns non-zero
 * (and leaves dst->valid == 0) for null/malformed/ineligible shapes. Never
 * retains `shape` or `dst` pointers beyond the call. */
int nvmtl_g2_commit_shape_copy(void *ctx, const nvmtl_g2_pipeline_shape *shape);

/* Populate an ABI-v1 ops table backed by nvmtl_g2_commit_shape_copy().
 * Initializes `dst` (when non-NULL) and clears its stale state. */
void nvmtl_g2_backend_ops_init_store(nvmtl_g2_backend_ops *ops,
                                     nvmtl_g2_committed_shape *dst,
                                     const char *name);

/* Convert actual captured producer structs into normalized Metal descriptor +
 * AIR metadata inputs. Returns 0 on success. On failure returns a negative
 * nvmtl_g2_adapter_status, writes a bounded diagnostic into err, and leaves
 * `out` zeroed. Missing metadata is rejected, never defaulted. */
int nvmtl_g2_runtime_adapter_normalize(const nvmtl_g2_runtime_adapter_input *in,
                                       nvmtl_g2_normalized_pipeline *out,
                                       char *err, size_t err_len);

/* Full production path: normalize captured producer structs, build the fresh
 * checked shape through nvmtl_g2_backend_build_and_commit() with the in-tree
 * store adapter, copy the result into caller-owned `committed`, and publish the
 * diagnostic snapshot in `out_shape`. On any failure `committed->valid == 0`
 * and stale committed state is invalidated; unsupported/malformed input returns
 * NVMTL_G2_BACKEND_ERR_REJECTED with zero backend callback invocations. */
int nvmtl_g2_runtime_adapter_build_and_commit(const nvmtl_g2_runtime_adapter_input *in,
                                              nvmtl_g2_committed_shape *committed,
                                              nvmtl_g2_pipeline_shape *out_shape,
                                              char *err, size_t err_len);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_G2_RUNTIME_ADAPTER_H */
