/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_g2_shape_fb_map.c - Item 309 follow-up: pure-C exact shape reject to
 * legacy NVMTL_G2_FB_* fallback telemetry mapping.
 *
 * Pure C11; imports only libc string/format helpers. No runtime/backend calls,
 * no environment reads, no GPU/live access. Unwired; runtime behavior unchanged.
 */
#include "nvmtl_g2_shape_fb_map.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#if NVMTL_G2_SHAPE_FB_MAP_ABI_VERSION != 1u
#error "unsupported shape->FB map ABI version"
#endif

/* Keep the mapping compile-time aligned with the existing 13 fallback buckets. */
_Static_assert(NVMTL_G2_FB_REASON_COUNT == 13,
               "shape->FB map must preserve the existing 13 fallback buckets");
_Static_assert((NVMTL_G2_FB_UNSUPPORTED_MSAA & (NVMTL_G2_FB_UNSUPPORTED_MSAA - 1ull)) == 0ull,
               "MSAA bucket must be a single bit");
_Static_assert((NVMTL_G2_FB_UNSUPPORTED_RESOLVE & (NVMTL_G2_FB_UNSUPPORTED_RESOLVE - 1ull)) == 0ull,
               "resolve bucket must be a single bit");

#define SHAPE_FB_KNOWN_REJECT_MASK \
    (NVMTL_G2_SHAPE_REJECT_NULL_PASS | \
     NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED | \
     NVMTL_G2_SHAPE_REJECT_MRT_COUNT | \
     NVMTL_G2_SHAPE_REJECT_COLOR_FORMAT | \
     NVMTL_G2_SHAPE_REJECT_COLOR_GEOMETRY | \
     NVMTL_G2_SHAPE_REJECT_DEPTH_FORMAT | \
     NVMTL_G2_SHAPE_REJECT_DEPTH_GEOMETRY | \
     NVMTL_G2_SHAPE_REJECT_DEPTH_STATE | \
     NVMTL_G2_SHAPE_REJECT_VIEWPORT_SCISSOR | \
     NVMTL_G2_SHAPE_REJECT_UNSUPPORTED_STAGE | \
     NVMTL_G2_SHAPE_REJECT_ATTR_RING | \
     NVMTL_G2_SHAPE_REJECT_SCRATCH | \
     NVMTL_G2_SHAPE_REJECT_DRAW_LIST | \
     NVMTL_G2_SHAPE_REJECT_SHADER_META | \
     NVMTL_G2_SHAPE_REJECT_VBO_DESC | \
     NVMTL_G2_SHAPE_REJECT_IBO_DESC | \
     NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER | \
     NVMTL_G2_SHAPE_REJECT_FENCE_VA | \
     NVMTL_G2_SHAPE_REJECT_TEXTURE_DESC | \
     NVMTL_G2_SHAPE_REJECT_RESOLVE | \
     NVMTL_G2_SHAPE_REJECT_CLEAR | \
     NVMTL_G2_SHAPE_REJECT_PIPELINE_FEATURE | \
     NVMTL_G2_SHAPE_REJECT_MALFORMED | \
     NVMTL_G2_SHAPE_REJECT_BUFFER_BINDING | \
     NVMTL_G2_SHAPE_REJECT_BACKEND_OPS)

static void map_set_err(char *err, size_t err_len, const char *fmt, ...)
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

const char *nvmtl_g2_shape_fb_map_status_name(int status)
{
    switch (status) {
    case NVMTL_G2_SHAPE_FB_MAP_OK:                       return "ok";
    case NVMTL_G2_SHAPE_FB_MAP_ERR_ARG:                  return "null output mask";
    case NVMTL_G2_SHAPE_FB_MAP_ERR_UNKNOWN_REJECT_BIT:   return "unknown reject bit";
    case NVMTL_G2_SHAPE_FB_MAP_ERR_MISSING_CONTEXT:      return "missing legacy context";
    case NVMTL_G2_SHAPE_FB_MAP_ERR_MALFORMED_CONTEXT:    return "malformed legacy context";
    default:                                             return "unknown";
    }
}

uint32_t nvmtl_g2_shape_fb_known_reject_mask(void)
{
    return (uint32_t)SHAPE_FB_KNOWN_REJECT_MASK;
}

/* Map every reject bit except MSAA_UNSUPPORTED. Bits 0..20 mirror legacy
 * g2_rt_reject_bits_to_fb() exactly; bits 21..24 map the stage 3A extensions
 * onto existing buckets (documented in the header). */
static uint64_t map_reject_bits(uint32_t reject_mask, uint64_t msaa_fb)
{
    uint64_t fb = NVMTL_G2_FB_NONE;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_NULL_PASS) != 0u)
        fb |= NVMTL_G2_FB_NULL_OR_MALFORMED;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED) != 0u)
        fb |= msaa_fb;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_MRT_COUNT) != 0u)
        fb |= NVMTL_G2_FB_UNSUPPORTED_MRT;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_COLOR_FORMAT) != 0u)
        fb |= NVMTL_G2_FB_UNSUPPORTED_FORMAT;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_COLOR_GEOMETRY) != 0u)
        fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_DEPTH_FORMAT) != 0u)
        fb |= NVMTL_G2_FB_UNSUPPORTED_FORMAT;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_DEPTH_GEOMETRY) != 0u)
        fb |= NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_DEPTH_STATE) != 0u)
        fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_VIEWPORT_SCISSOR) != 0u)
        fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_UNSUPPORTED_STAGE) != 0u)
        fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_ATTR_RING) != 0u)
        fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_SCRATCH) != 0u)
        fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_DRAW_LIST) != 0u)
        fb |= NVMTL_G2_FB_NULL_OR_MALFORMED;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_SHADER_META) != 0u)
        fb |= NVMTL_G2_FB_SHADER_COMPILE_REJECT;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_VBO_DESC) != 0u)
        fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_IBO_DESC) != 0u)
        fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER) != 0u)
        fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_FENCE_VA) != 0u)
        fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_TEXTURE_DESC) != 0u)
        fb |= NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_RESOLVE) != 0u)
        fb |= NVMTL_G2_FB_UNSUPPORTED_RESOLVE;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_CLEAR) != 0u)
        fb |= NVMTL_G2_FB_UNSUPPORTED_CLEAR;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_PIPELINE_FEATURE) != 0u)
        fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_MALFORMED) != 0u)
        fb |= NVMTL_G2_FB_NULL_OR_MALFORMED;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_BUFFER_BINDING) != 0u)
        fb |= NVMTL_G2_FB_SHADER_COMPILE_REJECT;
    if ((reject_mask & NVMTL_G2_SHAPE_REJECT_BACKEND_OPS) != 0u)
        fb |= NVMTL_G2_FB_INVARIANT_REJECT;
    return fb;
}

/* Legacy preflight resolve/MSAA bucket from captured context:
 *   - pipeline sample_count not in {1, 4} (0 -> 1): legacy capture latches
 *     NVMTL_G2_FB_UNSUPPORTED_MSAA (0x400) before preflight regardless of
 *     resolve (e.g. 2x/8x are refused at capture);
 *   - sample_count == 4 (the only captured MSAA count admitted by legacy
 *     capture): any color resolve -> RESOLVE 0x800, otherwise MSAA 0x400
 *     (legacy returns before inspecting depth resolve);
 *   - sample_count == 1: RT0 color resolve -> MSAA 0x400 (legacy i==0
 *     "resolve action requires 4x source"), higher color RT resolve ->
 *     RESOLVE 0x800 (legacy i!=0), otherwise depth/stencil resolve -> 0x800.
 * Returns NVMTL_G2_FB_NONE when context has no legacy resolve/MSAA reject. */
static uint64_t legacy_resolve_msaa_fb(const nvmtl_g2_shape_fb_context *ctx)
{
    const uint32_t sc = ctx->sample_count ? ctx->sample_count : 1u;
    if (sc != 1u) {
        if (sc != 4u) return (uint64_t)NVMTL_G2_FB_UNSUPPORTED_MSAA;
        return ctx->color_resolve_mask
                   ? (uint64_t)NVMTL_G2_FB_UNSUPPORTED_RESOLVE
                   : (uint64_t)NVMTL_G2_FB_UNSUPPORTED_MSAA;
    }
    if ((ctx->color_resolve_mask & 1u) != 0u)
        return (uint64_t)NVMTL_G2_FB_UNSUPPORTED_MSAA;
    if ((ctx->color_resolve_mask & ~1u) != 0u)
        return (uint64_t)NVMTL_G2_FB_UNSUPPORTED_RESOLVE;
    if (ctx->depth_resolve_requested != 0u)
        return (uint64_t)NVMTL_G2_FB_UNSUPPORTED_RESOLVE;
    return NVMTL_G2_FB_NONE;
}

static int context_is_malformed(const nvmtl_g2_shape_fb_context *ctx)
{
    if (!ctx) return 0;
    if ((ctx->known & ~NVMTL_G2_SHAPE_FB_CTX_KNOWN_MASK) != 0u) return 1;
    if ((ctx->known & NVMTL_G2_SHAPE_FB_CTX_COLOR_RESOLVE_KNOWN) != 0u &&
        (ctx->color_resolve_mask & ~NVMTL_G2_SHAPE_FB_COLOR_RESOLVE_VALID_MASK) != 0u)
        return 1;
    if ((ctx->known & NVMTL_G2_SHAPE_FB_CTX_DEPTH_RESOLVE_KNOWN) != 0u &&
        ctx->depth_resolve_requested > 1u)
        return 1;
    return 0;
}

int nvmtl_g2_shape_reject_to_fb(uint32_t reject_mask,
                                const nvmtl_g2_shape_fb_context *ctx,
                                uint64_t *out_fb_mask,
                                char *err, size_t err_len)
{
    (void)NVMTL_G2_SHAPE_FB_MAP_ABI_VERSION;
    if (err && err_len > 0u) err[0] = '\0';
    if (!out_fb_mask) {
        map_set_err(err, err_len, "null fallback mask output");
        return NVMTL_G2_SHAPE_FB_MAP_ERR_ARG;
    }
    *out_fb_mask = NVMTL_G2_FB_NONE;

    const uint32_t known_bits = nvmtl_g2_shape_fb_known_reject_mask();
    const uint32_t unknown_bits = reject_mask & ~known_bits;
    const uint64_t safe_fb = map_reject_bits(reject_mask & known_bits,
                                             (uint64_t)NVMTL_G2_FB_UNSUPPORTED_STATE);
    const int ctx_malformed = context_is_malformed(ctx);
    const int ctx_missing = (!ctx) ||
                            ((ctx->known & NVMTL_G2_SHAPE_FB_CTX_REQUIRED) !=
                             NVMTL_G2_SHAPE_FB_CTX_REQUIRED);

    if (ctx_malformed) {
        /* Unknown flags/values or inconsistent context: fail closed. */
        *out_fb_mask = safe_fb | (uint64_t)NVMTL_G2_FB_INVARIANT_REJECT;
        map_set_err(err, err_len,
                    "malformed legacy resolve/MSAA context (known=0x%08x resolve=0x%x depth=%u)",
                    ctx ? ctx->known : 0u, ctx ? ctx->color_resolve_mask : 0u,
                    ctx ? ctx->depth_resolve_requested : 0u);
        return NVMTL_G2_SHAPE_FB_MAP_ERR_MALFORMED_CONTEXT;
    }

    if (unknown_bits != 0u) {
        /* Known bits still map exactly when full context is available; unknown
         * bits add the fail-closed invariant bucket. */
        uint64_t fb = safe_fb;
        if (!ctx_missing) {
            const uint64_t ctx_fb = legacy_resolve_msaa_fb(ctx);
            if ((reject_mask & NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED) != 0u && ctx_fb == NVMTL_G2_FB_NONE) {
                fb = safe_fb;
            } else {
                fb = map_reject_bits(reject_mask & known_bits, ctx_fb);
                if ((reject_mask & NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED) == 0u && reject_mask == 0u)
                    fb |= ctx_fb;
            }
        }
        *out_fb_mask = fb | (uint64_t)NVMTL_G2_FB_INVARIANT_REJECT;
        map_set_err(err, err_len, "unknown shape reject bits 0x%08x fail closed",
                    unknown_bits);
        return NVMTL_G2_SHAPE_FB_MAP_ERR_UNKNOWN_REJECT_BIT;
    }

    if (ctx_missing) {
        /* Do not guess 0x400 vs 0x800 without sample_count/resolve context. */
        *out_fb_mask = safe_fb | (uint64_t)NVMTL_G2_FB_INVARIANT_REJECT;
        map_set_err(err, err_len,
                    "missing legacy resolve/MSAA context (need sample_count+color_resolve+depth_resolve)");
        return NVMTL_G2_SHAPE_FB_MAP_ERR_MISSING_CONTEXT;
    }

    const uint64_t ctx_fb = legacy_resolve_msaa_fb(ctx);
    const int has_msaa = (reject_mask & NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED) != 0u;
    if (has_msaa && ctx_fb == NVMTL_G2_FB_NONE) {
        /* Shape reports MSAA rejection but context says 1x with no resolve:
         * inconsistent context; fail closed rather than inventing a bucket. */
        *out_fb_mask = safe_fb | (uint64_t)NVMTL_G2_FB_INVARIANT_REJECT;
        map_set_err(err, err_len,
                    "MSAA reject_bit inconsistent with 1x no-resolve context");
        return NVMTL_G2_SHAPE_FB_MAP_ERR_MALFORMED_CONTEXT;
    }

    uint64_t fb = map_reject_bits(reject_mask, ctx_fb);
    /* Context-only legacy resolve/MSAA decision applies when shape is eligible
     * (mask 0) or reports the MSAA bucket. When shape reports another reject
     * bit, that shape bit is authoritative (e.g. pipeline feature precedes
     * sample_count in both legacy capture latch and shape builder). */
    if (reject_mask == 0u)
        fb |= ctx_fb;
    *out_fb_mask = fb;
    return NVMTL_G2_SHAPE_FB_MAP_OK;
}
