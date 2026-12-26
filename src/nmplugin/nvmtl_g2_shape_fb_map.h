/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_g2_shape_fb_map.h - Item 309 follow-up: pure-C exact mapping from
 * nvmtl_g2_pipeline_shape.reject_mask to the existing NVMTL_G2_FB_* fallback
 * telemetry buckets, preserving legacy resolve/MSAA bucket distinctions.
 *
 * Scope and isolation:
 *   - Pure C11, standard headers plus the pure-C shape/runtime bit contracts.
 *     No Vulkan, SPIR-V, LLVM, RADV, translator, IOKit, Metal framework,
 *     dlopen/dlsym, subprocess, environment, runtime or backend calls.
 *   - Unwired: no production file calls this mapper yet. Runtime behavior,
 *     default-OFF gates and draw activation are unchanged.
 *   - Legacy parity:
 *       * reject bits 0..20 keep the legacy g2_rt_reject_bits_to_fb() buckets,
 *         except MSAA_UNSUPPORTED which is resolved by explicit context as
 *         UNSUPPORTED_MSAA (0x400) or UNSUPPORTED_RESOLVE (0x800);
 *       * bits 21..24 map the stage 3A extensions to existing 13 buckets:
 *           PIPELINE_FEATURE -> UNSUPPORTED_STATE (tess/fbfetch/storage/depth bias
 *                               legacy capture latches),
 *           MALFORMED        -> NULL_OR_MALFORMED,
 *           BUFFER_BINDING   -> SHADER_COMPILE_REJECT (AIR binding metadata),
 *           BACKEND_OPS      -> INVARIANT_REJECT (internal contract failure);
 *       * unknown reject bits fail closed to INVARIANT_REJECT with an error
 *         status (known bits are still mapped);
 *       * combined reject bits OR their mapped buckets, preserving both 0x400
 *         and 0x800 when both are independently indicated.
 *   - Missing context:
 *       shape.reject_mask alone does not carry pipeline sample_count, per-color
 *       resolve texture/store-action requests or depth resolve requests. Legacy
 *       preflight chooses 0x400 vs 0x800 using that context (and returns 0x400
 *       for a resolve action on a 1x source). Provide it in
 *       nvmtl_g2_shape_fb_context with explicit known bits. Missing/malformed
 *       context never invents 0x400 or 0x800: it fails closed to INVARIANT_REJECT
 *       plus the legacy pre-resolve MSAA bucket (UNSUPPORTED_STATE) and returns
 *       an error status.
 *       Other legacy checks (attachment sample_count mismatches, load/store
 *       action validity, geometry/VA/native backing, depth/stencil store
 *       actions, ISA validation) are not represented in shape.reject_mask and
 *       are not synthesized here; callers must retain the legacy preflight
 *       checks for them.
 */
#ifndef NVMTL_G2_SHAPE_FB_MAP_H
#define NVMTL_G2_SHAPE_FB_MAP_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_g2_pipeline_shape.h"
#include "nvmtl_native_render_g2_runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_G2_SHAPE_FB_MAP_ABI_VERSION 1u
#define NVMTL_G2_SHAPE_FB_COLOR_RESOLVE_VALID_MASK 0xFu

/* Context field presence bits. All three are required for legacy parity;
 * unknown bits fail closed. */
#define NVMTL_G2_SHAPE_FB_CTX_SAMPLE_COUNT_KNOWN     (1u << 0)
#define NVMTL_G2_SHAPE_FB_CTX_COLOR_RESOLVE_KNOWN    (1u << 1)
#define NVMTL_G2_SHAPE_FB_CTX_DEPTH_RESOLVE_KNOWN    (1u << 2)
#define NVMTL_G2_SHAPE_FB_CTX_KNOWN_MASK \
    (NVMTL_G2_SHAPE_FB_CTX_SAMPLE_COUNT_KNOWN | \
     NVMTL_G2_SHAPE_FB_CTX_COLOR_RESOLVE_KNOWN | \
     NVMTL_G2_SHAPE_FB_CTX_DEPTH_RESOLVE_KNOWN)
#define NVMTL_G2_SHAPE_FB_CTX_REQUIRED NVMTL_G2_SHAPE_FB_CTX_KNOWN_MASK

typedef struct {
    uint32_t known;                   /* NVMTL_G2_SHAPE_FB_CTX_* presence bits */
    uint32_t sample_count;            /* pipeline rasterSampleCount; 0 treated as 1 */
    uint32_t color_resolve_mask;      /* bit i = active color target i requests resolve */
    uint32_t depth_resolve_requested; /* 0/1 = depth/stencil target requests resolve */
} nvmtl_g2_shape_fb_context;

typedef enum {
    NVMTL_G2_SHAPE_FB_MAP_OK = 0,
    NVMTL_G2_SHAPE_FB_MAP_ERR_ARG = -1,                  /* null out_fb_mask */
    NVMTL_G2_SHAPE_FB_MAP_ERR_UNKNOWN_REJECT_BIT = -2,   /* unknown reject bit; fail closed */
    NVMTL_G2_SHAPE_FB_MAP_ERR_MISSING_CONTEXT = -3,      /* required context not supplied */
    NVMTL_G2_SHAPE_FB_MAP_ERR_MALFORMED_CONTEXT = -4,    /* unknown/invalid context values */
} nvmtl_g2_shape_fb_map_status;

/* Human-readable mapping status name; never NULL. */
const char *nvmtl_g2_shape_fb_map_status_name(int status);

/* Bitmask of shape reject bits supported by the mapper (bits 0..24). */
uint32_t nvmtl_g2_shape_fb_known_reject_mask(void);

/* Pure mapping from shape.reject_mask + explicit legacy context to existing
 * NVMTL_G2_FB_* telemetry buckets. Returns:
 *   NVMTL_G2_SHAPE_FB_MAP_OK                  exact mapping written;
 *   NVMTL_G2_SHAPE_FB_MAP_ERR_ARG             out_fb_mask null;
 *   NVMTL_G2_SHAPE_FB_MAP_ERR_UNKNOWN_REJECT_BIT
 *                                             unknown reject bit present; known bits mapped
 *                                             and INVARIANT_REJECT added (fail closed);
 *   NVMTL_G2_SHAPE_FB_MAP_ERR_MISSING_CONTEXT required context absent; legacy-safe
 *                                             pre-resolve buckets + INVARIANT_REJECT;
 *   NVMTL_G2_SHAPE_FB_MAP_ERR_MALFORMED_CONTEXT
 *                                             unknown context flags/values or inconsistent
 *                                             MSAA context; fail closed.
 * On any non-OK result with non-NULL out_fb_mask, *out_fb_mask receives a
 * non-zero fail-closed bucket mask; err (when non-NULL) receives a bounded
 * diagnostic. With full context, a shape-eligible reject_mask of 0 can still
 * return a legacy resolve-only bucket (1x resolve action -> 0x400/0x800;
 * depth resolve -> 0x800), matching legacy preflight context decisions. */
int nvmtl_g2_shape_reject_to_fb(uint32_t reject_mask,
                                const nvmtl_g2_shape_fb_context *ctx,
                                uint64_t *out_fb_mask,
                                char *err, size_t err_len);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_G2_SHAPE_FB_MAP_H */
