/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_render_g1_plan.c - Pure C11 implementation of the Native Render G1
 * WindowServer eligibility classifier, fail-closed env/allowlist gate, IOSurface/VMID B
 * surface coherency & barrier planner, batch estimator, and telemetry collector.
 *
 * Strictly offline, pure C11 (<stddef.h>, <stdint.h>, <string.h>, <math.h> only).
 * Zero Objective-C, zero Vulkan, zero Mesa runtime, zero IOKit calls.
 */
#include "nvmtl_native_render_g1_plan.h"

#include <math.h>
#include <string.h>

/* ---- Internal GFX11 GCR/PWS hint constants (cross-checked with nvmtl_pm4_gfx11_render.h) ----------------------- */

#define G1_GCR_PRE_PASS_ACQUIRE   0x00014380u /* GL2_INV | GL1_INV | GLV_INV | GLK_INV | SEQ=FORWARD */
#define G1_GCR_INTER_DRAW_RAW     0x0001C3B0u /* GL2_WB | GL2_INV | GLM_WB | GLM_INV | GL1_INV | GLV_INV | SEQ=FORWARD */
#define G1_GCR_POST_PASS_RELEASE  0x8070352Du /* FLUSH_AND_INV_CB_DATA_TS | EOP | GLM_WB/INV | GL2_WB/INV | SEQ | PWS */

/* ---- Internal Helpers ------------------------------------------------------------------------------------------- */

static const char *g1_basename(const char *progname)
{
    if (!progname) return "";
    const char *slash = strrchr(progname, '/');
    return slash ? slash + 1 : progname;
}

static int g1_is_canonical_48bit_va(uint64_t va)
{
    if (va == 0) return 0;
    const uint64_t upper = va >> 47;
    return (upper == 0ull || upper == 0x1FFFFull);
}

static int g1_is_wildcard_token(const char *tok, size_t len)
{
    if (len == 1 && (tok[0] == '*' || tok[0] == '1')) return 1;
    if (len == 3 && memcmp(tok, "all", 3) == 0) return 1;
    if (len == 3 && memcmp(tok, "ALL", 3) == 0) return 1;
    if (len == 3 && memcmp(tok, "any", 3) == 0) return 1;
    for (size_t i = 0; i < len; i++) {
        if (tok[i] == '*' || tok[i] == '?') return 1;
    }
    return 0;
}

static nvmtl_g1_tier g1_max_tier(nvmtl_g1_tier a, nvmtl_g1_tier b)
{
    return (a >= b) ? a : b;
}

static int g1_surface_matches(const nvmtl_g1_surface_desc *a, const nvmtl_g1_surface_desc *b)
{
    if (!a || !b) return 0;
    if (a->is_iosurface && b->is_iosurface && a->surface_id != 0 && a->surface_id == b->surface_id &&
        a->plane == b->plane) {
        return 1;
    }
    if (a->vmid_b_va != 0 && b->vmid_b_va != 0 && a->vmid_b_va == b->vmid_b_va) {
        return 1;
    }
    return 0;
}

static int g1_barrier_push(nvmtl_g1_barrier_plan *plan,
                           nvmtl_g1_barrier_kind kind,
                           int32_t before_draw_index,
                           uint32_t surface_id,
                           uint32_t plane,
                           uint32_t gcr_cntl)
{
    if (!plan) return -1;
    if (plan->count >= NVMTL_G1_MAX_BARRIERS) {
        plan->overflow = 1;
        return -1;
    }
    nvmtl_g1_barrier_op *op = &plan->ops[plan->count++];
    op->kind = kind;
    op->before_draw_index = before_draw_index;
    op->surface_id = surface_id;
    op->plane = plane;
    op->gcr_cntl = gcr_cntl;
    return 0;
}

/* ---- Gate & Process Allowlist ----------------------------------------------------------------------------------- */

int nvmtl_g1_is_critical_process(const char *progname)
{
    const char *base = g1_basename(progname);
    if (!base[0]) return 1; /* Unknown identity treated conservatively as critical */
    if (strcmp(base, "WindowServer") == 0) return 1;
    if (strcmp(base, "loginwindow") == 0) return 1;
    if (strcmp(base, "CoreDisplay") == 0) return 1;
    if (strcmp(base, "Dock") == 0) return 1;
    if (strcmp(base, "WindowManager") == 0) return 1;
    return 0;
}

void nvmtl_g1_parse_gate_env(const char *progname,
                             const char *backend_env,
                             const char *allow_proc_env,
                             const char *kill_switch_env,
                             int allow_g1b,
                             nvmtl_g1_gate_config *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);

    out->allow_g1b = allow_g1b ? 1 : 0;
    const char *base = g1_basename(progname);
    out->process_critical = nvmtl_g1_is_critical_process(base);

    /* 1. Immediate kill switch takes precedence over everything. */
    if (kill_switch_env && strcmp(kill_switch_env, "1") == 0) {
        out->kill_switch_active = 1;
    }

    /* 2. Parse NVMTL_RENDER_BACKEND strictly (exact lowercase spellings only). */
    if (backend_env && strcmp(backend_env, "native") == 0) {
        out->requested_mode = NVMTL_G1_BACKEND_NATIVE;
    } else if (backend_env && strcmp(backend_env, "shadow") == 0) {
        out->requested_mode = NVMTL_G1_BACKEND_SHADOW;
    } else {
        out->requested_mode = NVMTL_G1_BACKEND_RADV;
    }

    /* 3. Parse NVMTL_RENDER_ALLOW_PROC (comma-separated exact process names; reject wildcards fail-closed). */
    if (allow_proc_env && allow_proc_env[0] != '\0') {
        const char *p = allow_proc_env;
        while (*p != '\0') {
            while (*p == ' ' || *p == '\t' || *p == ',') p++;
            if (*p == '\0') break;
            const char *start = p;
            while (*p != '\0' && *p != ',') p++;
            const char *end = p;
            while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--;
            const size_t len = (size_t)(end - start);

            if (len == 0 || len >= NVMTL_G1_MAX_PROC_NAME || g1_is_wildcard_token(start, len)) {
                out->allowlist_invalid = 1;
                out->n_allowed_procs = 0;
                out->process_allowed = 0;
                break;
            }
            if (out->n_allowed_procs >= NVMTL_G1_MAX_ALLOW_PROCS) {
                out->allowlist_invalid = 1;
                out->n_allowed_procs = 0;
                out->process_allowed = 0;
                break;
            }
            memcpy(out->allowed_procs[out->n_allowed_procs], start, len);
            out->allowed_procs[out->n_allowed_procs][len] = '\0';
            if (base[0] != '\0' && strlen(base) == len && memcmp(base, start, len) == 0) {
                out->process_allowed = 1;
            }
            out->n_allowed_procs++;
        }
    }

    /* 4. Effective mode resolution (strictly fail-closed).
     *    - Kill switch -> always RADV.
     *    - Requested RADV -> always RADV.
     *    - Malformed/wildcard allowlist -> always RADV (even for non-critical processes).
     *    - Critical process (WindowServer, etc.): MUST be explicitly matched in allowlist for NATIVE or SHADOW.
     *    - Non-critical process: if an allowlist is specified, it must match; if no allowlist is specified,
     *      only non-critical processes (e.g. standalone test harnesses) are allowed in SHADOW/NATIVE.
     */
    if (out->kill_switch_active || out->requested_mode == NVMTL_G1_BACKEND_RADV) {
        out->effective_mode = NVMTL_G1_BACKEND_RADV;
        out->gate_refusal_mask = NVMTL_G1_FB_GATE_DISABLED;
        return;
    }

    if (out->allowlist_invalid) {
        out->effective_mode = NVMTL_G1_BACKEND_RADV;
        out->gate_refusal_mask = NVMTL_G1_FB_GATE_DISABLED;
        return;
    }

    if (out->process_critical) {
        if (!out->process_allowed) {
            out->effective_mode = NVMTL_G1_BACKEND_RADV;
            out->gate_refusal_mask = NVMTL_G1_FB_GATE_DISABLED;
            return;
        }
    } else if (out->n_allowed_procs > 0 && !out->process_allowed) {
        out->effective_mode = NVMTL_G1_BACKEND_RADV;
        out->gate_refusal_mask = NVMTL_G1_FB_GATE_DISABLED;
        return;
    }

    out->effective_mode = out->requested_mode;
    out->gate_refusal_mask = NVMTL_G1_FB_NONE;
}

/* ---- VMID B Address & Format Helpers ---------------------------------------------------------------------------- */

uint64_t nvmtl_g1_check_vmidb_va(uint64_t vmid_b_va, uint64_t vmid_a_poison, uint32_t align)
{
    uint64_t fb = NVMTL_G1_FB_NONE;
    if (vmid_b_va == 0 || !g1_is_canonical_48bit_va(vmid_b_va)) {
        fb |= NVMTL_G1_FB_NO_VMIDB_VA;
    } else if (align > 1u && (vmid_b_va & ((uint64_t)align - 1u)) != 0) {
        fb |= NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
    }
    if (vmid_a_poison != 0 && vmid_b_va != 0 && vmid_b_va == vmid_a_poison) {
        fb |= NVMTL_G1_FB_VMID_A_POISON;
    }
    return fb;
}

uint32_t nvmtl_g1_format_bpp(nvmtl_g1_pixel_format fmt)
{
    switch (fmt) {
    case NVMTL_G1_FMT_A8_UNORM:
    case NVMTL_G1_FMT_R8_UNORM:
        return 1u;
    case NVMTL_G1_FMT_RG8_UNORM:
        return 2u;
    case NVMTL_G1_FMT_BGRA8_UNORM:
    case NVMTL_G1_FMT_BGRA8_SRGB:
    case NVMTL_G1_FMT_RGBA8_UNORM:
    case NVMTL_G1_FMT_RGBA8_SRGB:
    case NVMTL_G1_FMT_BGR10A2_UNORM:
    case NVMTL_G1_FMT_RGB10A2_UNORM:
    case NVMTL_G1_FMT_R32_FLOAT:
        return 4u;
    case NVMTL_G1_FMT_RGBA16_FLOAT:
        return 8u;
    case NVMTL_G1_FMT_INVALID:
    case NVMTL_G1_FMT_OTHER:
    default:
        return 0u;
    }
}

int nvmtl_g1_format_supported_rt(nvmtl_g1_pixel_format fmt, nvmtl_g1_tier *min_tier_out)
{
    switch (fmt) {
    case NVMTL_G1_FMT_BGRA8_UNORM:
    case NVMTL_G1_FMT_BGRA8_SRGB:
    case NVMTL_G1_FMT_RGBA8_UNORM:
    case NVMTL_G1_FMT_RGBA8_SRGB:
        if (min_tier_out) *min_tier_out = NVMTL_G1_TIER_G1A;
        return 1;
    case NVMTL_G1_FMT_BGR10A2_UNORM:
    case NVMTL_G1_FMT_RGB10A2_UNORM:
    case NVMTL_G1_FMT_RGBA16_FLOAT:
        if (min_tier_out) *min_tier_out = NVMTL_G1_TIER_G1B;
        return 1;
    default:
        if (min_tier_out) *min_tier_out = NVMTL_G1_TIER_NONE;
        return 0;
    }
}

int nvmtl_g1_format_supported_sampled(nvmtl_g1_pixel_format fmt, nvmtl_g1_tier *min_tier_out)
{
    switch (fmt) {
    case NVMTL_G1_FMT_BGRA8_UNORM:
    case NVMTL_G1_FMT_BGRA8_SRGB:
    case NVMTL_G1_FMT_RGBA8_UNORM:
    case NVMTL_G1_FMT_RGBA8_SRGB:
    case NVMTL_G1_FMT_A8_UNORM:
    case NVMTL_G1_FMT_R8_UNORM:
    case NVMTL_G1_FMT_RG8_UNORM:
        if (min_tier_out) *min_tier_out = NVMTL_G1_TIER_G1A;
        return 1;
    case NVMTL_G1_FMT_BGR10A2_UNORM:
    case NVMTL_G1_FMT_RGB10A2_UNORM:
    case NVMTL_G1_FMT_RGBA16_FLOAT:
    case NVMTL_G1_FMT_R32_FLOAT:
        if (min_tier_out) *min_tier_out = NVMTL_G1_TIER_G1B;
        return 1;
    default:
        if (min_tier_out) *min_tier_out = NVMTL_G1_TIER_NONE;
        return 0;
    }
}

/* Validate one surface descriptor (render target or sampled texture). */
static uint64_t g1_validate_surface(const nvmtl_g1_gate_config *gate,
                                    const nvmtl_g1_surface_desc *s,
                                    int is_render_target,
                                    nvmtl_g1_tier *tier_io)
{
    uint64_t fb = NVMTL_G1_FB_NONE;
    if (!s) return NVMTL_G1_FB_NULL_OR_MALFORMED;

    /* MSAA check */
    if (s->sample_count != 1u || s->tex_type == NVMTL_G1_TEX_2D_MS) {
        fb |= NVMTL_G1_FB_MSAA;
    }

    /* Tiling check: G1 requires SW_LINEAR (IOSurface host-backed/shared or linear VMID B buffer) */
    if (s->tiling != NVMTL_G1_TILING_LINEAR_IOSURFACE && s->tiling != NVMTL_G1_TILING_LINEAR_BUFFER) {
        fb |= NVMTL_G1_FB_TILED_SURFACE;
    }

    /* Format check */
    nvmtl_g1_tier fmt_tier = NVMTL_G1_TIER_NONE;
    const int fmt_ok = is_render_target
                           ? nvmtl_g1_format_supported_rt(s->format, &fmt_tier)
                           : nvmtl_g1_format_supported_sampled(s->format, &fmt_tier);
    const uint32_t bpp = nvmtl_g1_format_bpp(s->format);
    if (!fmt_ok || bpp == 0u) {
        fb |= NVMTL_G1_FB_UNSUPPORTED_FMT;
    } else {
        if (fmt_tier == NVMTL_G1_TIER_G1B && (!gate || !gate->allow_g1b)) {
            fb |= NVMTL_G1_FB_UNSUPPORTED_FMT;
        } else if (tier_io) {
            *tier_io = g1_max_tier(*tier_io, fmt_tier);
        }
    }

    const int lut = !is_render_target && s->tex_type == NVMTL_G1_TEX_1D_ARRAY &&
        s->format == NVMTL_G1_FMT_R32_FLOAT && s->height == 1u &&
        s->array_length >= 3u && s->array_length <= 2048u;
    /* Geometry, mip 0, 256B linear pitch and backing span. */
    if (s->tex_type != NVMTL_G1_TEX_2D && !lut) {
        fb |= NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
    }
    if (s->width == 0u || s->height == 0u || s->width > NVMTL_G1_SURF_MAX_DIM || s->height > NVMTL_G1_SURF_MAX_DIM) {
        fb |= NVMTL_G1_FB_NULL_OR_MALFORMED;
    }
    if (s->mip_level != 0u || s->slice != 0u ||
        (s->mip_count != 0u && s->mip_count != 1u) ||
        (!lut && s->array_length != 0u && s->array_length != 1u)) {
        fb |= NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
    }
    if (bpp > 0u) {
        const uint64_t min_row = (uint64_t)s->width * (uint64_t)bpp;
        if (s->row_pitch_bytes == 0u ||
            (s->row_pitch_bytes & (NVMTL_G1_SURF_PITCH_ALIGN - 1u)) != 0u ||
            (uint64_t)s->row_pitch_bytes < min_row ||
            (s->row_pitch_bytes % bpp) != 0u ||
            (lut && s->row_pitch_bytes != ((min_row + 255u) & ~255ull))) {
            fb |= NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
        } else if (s->height > 0u) {
            const uint64_t required_bytes = (uint64_t)s->row_pitch_bytes * s->height *
                (lut ? s->array_length : 1u);
            if (s->alloc_bytes < required_bytes) {
                fb |= NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
            }
        }
    }

    /* VMID B GPU VA & VMID A poison check */
    fb |= nvmtl_g1_check_vmidb_va(s->vmid_b_va, s->vmid_a_va, NVMTL_G1_SURF_VA_ALIGN);

    /* Storage image write check */
    if (!is_render_target && s->has_storage_write) {
        fb |= NVMTL_G1_FB_STORAGE_TEX_WRITE;
    }

    /* Display-bound IOSurface render target MUST hold a selector-23 surfshare binding/generation so
     * ARM/COMPOSITE publication preserves exact display ordering (see docs/WINDOWSERVER-NATIVE-RENDER-AUDIT.md). */
    if (is_render_target && s->is_iosurface && s->is_display_target) {
        if (!s->surfshare_bound || s->surface_id == 0u || s->generation == 0u) {
            fb |= NVMTL_G1_FB_SURFSHARE_UNBOUND;
        }
    }

    return fb;
}

static uint64_t g1_validate_sampler(const nvmtl_g1_sampler_desc *s, int air)
{
    uint64_t fb = NVMTL_G1_FB_NONE;
    if (!s) return NVMTL_G1_FB_NULL_OR_MALFORMED;
    if (s->min_filter != NVMTL_G1_FILTER_NEAREST && s->min_filter != NVMTL_G1_FILTER_LINEAR)
        fb |= NVMTL_G1_FB_UNSUPPORTED_SAMPLER;
    if (s->mag_filter != NVMTL_G1_FILTER_NEAREST && s->mag_filter != NVMTL_G1_FILTER_LINEAR)
        fb |= NVMTL_G1_FB_UNSUPPORTED_SAMPLER;
    if (s->address_u >= NVMTL_G1_WRAP_UNSUPPORTED || s->address_v >= NVMTL_G1_WRAP_UNSUPPORTED ||
        s->address_w >= NVMTL_G1_WRAP_UNSUPPORTED)
        fb |= NVMTL_G1_FB_UNSUPPORTED_SAMPLER;
    if (s->custom_border_color || s->max_anisotropy > (air ? 16u : 1u) ||
        s->compare_function > 7u || s->compare_enable != (s->compare_function != 0u) ||
        (!air && s->compare_enable))
        fb |= NVMTL_G1_FB_UNSUPPORTED_SAMPLER;
    return fb;
}

/* ---- Per-Draw Classifier ---------------------------------------------------------------------------------------- */

void nvmtl_g1_classify_draw(const nvmtl_g1_gate_config *gate,
                            const nvmtl_g1_draw_desc *draw,
                            nvmtl_g1_draw_verdict *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);

    if (!draw) {
        out->fallback_mask = NVMTL_G1_FB_NULL_OR_MALFORMED;
        return;
    }

    uint64_t fb = NVMTL_G1_FB_NONE;
    nvmtl_g1_tier req_tier = NVMTL_G1_TIER_G1A;
    const nvmtl_g1_pipeline_desc *p = &draw->pipeline;

    /* 1. Wave32 interlock (non-negotiable on RDNA 3 gfx1103) */
    if (p->wave_size != 32u) {
        fb |= NVMTL_G1_FB_WAVE64_INTERLOCK;
    }

    /* 2. Depth/stencil, framebuffer fetch, storage writes, tessellation */
    if (p->uses_depth_test || p->uses_depth_write || p->uses_stencil) {
        fb |= NVMTL_G1_FB_DEPTH_STENCIL;
    }
    if (p->uses_fbfetch) {
        fb |= NVMTL_G1_FB_FRAMEBUFFER_FETCH;
    }
    if (p->uses_storage_write) {
        fb |= NVMTL_G1_FB_STORAGE_TEX_WRITE;
    }
    if (p->is_tessellation) {
        fb |= NVMTL_G1_FB_UNSUPPORTED_PRIMITIVE;
    }

    /* 3. Shader archetype & tier mapping */
    switch (p->archetype) {
    case NVMTL_G1_SHADER_SOLID_FILL:
    case NVMTL_G1_SHADER_TEXTURED_QUAD:
        req_tier = g1_max_tier(req_tier, NVMTL_G1_TIER_G1A);
        break;
    case NVMTL_G1_SHADER_TEXTURED_QUAD_MASK:
    case NVMTL_G1_SHADER_ROUNDED_RECT_CLIP:
    case NVMTL_G1_SHADER_GAUSSIAN_BLUR:
    case NVMTL_G1_SHADER_COLOR_SPACE_TONEMAP:
    case NVMTL_G1_SHADER_AIR_NIR_GFX:
        if (!gate || !gate->allow_g1b) {
            fb |= NVMTL_G1_FB_UNSUPPORTED_SHADER;
        } else {
            req_tier = g1_max_tier(req_tier, NVMTL_G1_TIER_G1B);
        }
        break;
    case NVMTL_G1_SHADER_UNKNOWN:
    case NVMTL_G1_SHADER_UNSUPPORTED:
    default:
        fb |= NVMTL_G1_FB_UNSUPPORTED_SHADER;
        break;
    }

    /* If ISA addresses are explicitly supplied (required for AIR_NIR_GFX), verify 256B VMID B alignment */
    if (p->archetype == NVMTL_G1_SHADER_AIR_NIR_GFX) {
        if (p->vs_isa_va == 0ull || p->ps_isa_va == 0ull) {
            fb |= NVMTL_G1_FB_NO_VMIDB_VA;
        }
    }
    if (p->vs_isa_va != 0ull) {
        fb |= nvmtl_g1_check_vmidb_va(p->vs_isa_va, 0ull, NVMTL_G1_ISA_VA_ALIGN);
    }
    if (p->ps_isa_va != 0ull) {
        fb |= nvmtl_g1_check_vmidb_va(p->ps_isa_va, 0ull, NVMTL_G1_ISA_VA_ALIGN);
    }

    /* 4. Blend state & color write mask */
    if (p->color_write_mask != 0xFu) {
        fb |= NVMTL_G1_FB_UNSUPPORTED_BLEND;
    }
    switch (p->blend) {
    case NVMTL_G1_BLEND_OPAQUE:
    case NVMTL_G1_BLEND_PREMUL_SRCOVER:
    case NVMTL_G1_BLEND_SRC_ALPHA_OVER:
        if (p->uses_blend_color) {
            fb |= NVMTL_G1_FB_UNSUPPORTED_BLEND;
        }
        break;
    case NVMTL_G1_BLEND_CONST_ALPHA_OVER:
        if (!gate || !gate->allow_g1b) {
            fb |= NVMTL_G1_FB_UNSUPPORTED_BLEND;
        } else {
            req_tier = g1_max_tier(req_tier, NVMTL_G1_TIER_G1B);
        }
        break;
    case NVMTL_G1_BLEND_DUAL_SRC:
    case NVMTL_G1_BLEND_CUSTOM:
    default:
        fb |= NVMTL_G1_FB_UNSUPPORTED_BLEND;
        break;
    }

    /* 5. Primitive type, indirect draw, instancing, index & vertex buffers */
    if (draw->indirect) {
        fb |= NVMTL_G1_FB_UNSUPPORTED_PRIMITIVE;
    }
    if (draw->prim_type != NVMTL_G1_PRIM_TRIANGLE && draw->prim_type != NVMTL_G1_PRIM_TRIANGLE_STRIP) {
        fb |= NVMTL_G1_FB_UNSUPPORTED_PRIMITIVE;
    }
    if (draw->vertex_or_index_count == 0u || draw->instance_count == 0u) {
        fb |= NVMTL_G1_FB_NULL_OR_MALFORMED;
    } else if (draw->instance_count > 1u && (!gate || !gate->allow_g1b)) {
        fb |= NVMTL_G1_FB_UNSUPPORTED_PRIMITIVE;
    }

    if (draw->indexed) {
        fb |= nvmtl_g1_check_vmidb_va(draw->index_buf_va, draw->index_buf_vmid_a, 4u);
    }

    if (draw->n_vertex_buffers > NVMTL_G1_MAX_VERTEX_BUFFERS) {
        fb |= NVMTL_G1_FB_NULL_OR_MALFORMED;
    } else {
        for (uint32_t i = 0; i < draw->n_vertex_buffers; i++) {
            fb |= nvmtl_g1_check_vmidb_va(draw->vertex_buf_va[i], draw->vertex_buf_vmid_a[i], 4u);
        }
    }

    /* 6. Rasterizer state (fill mode, depth bias, viewport, scissor) */
    if (draw->line_fill_mode || draw->depth_bias_enabled) {
        fb |= NVMTL_G1_FB_UNSUPPORTED_RASTER;
    }
    if (draw->has_viewport) {
        if (!isfinite(draw->viewport.origin_x) || !isfinite(draw->viewport.origin_y) ||
            !isfinite(draw->viewport.width) || !isfinite(draw->viewport.height) ||
            !isfinite(draw->viewport.znear) || !isfinite(draw->viewport.zfar) ||
            draw->viewport.width <= 0.0f || draw->viewport.height <= 0.0f) {
            fb |= NVMTL_G1_FB_UNSUPPORTED_RASTER;
        }
    }
    if (draw->has_scissor) {
        if (draw->scissor.x > NVMTL_G1_SURF_MAX_DIM || draw->scissor.y > NVMTL_G1_SURF_MAX_DIM ||
            draw->scissor.width > NVMTL_G1_SURF_MAX_DIM || draw->scissor.height > NVMTL_G1_SURF_MAX_DIM) {
            fb |= NVMTL_G1_FB_UNSUPPORTED_RASTER;
        }
    }

    /* 7. Fragment textures & samplers */
    if (draw->n_frag_textures > NVMTL_G1_MAX_FRAG_TEXTURES || draw->n_frag_samplers > NVMTL_G1_MAX_FRAG_SAMPLERS) {
        fb |= NVMTL_G1_FB_NULL_OR_MALFORMED;
    } else {
        if (p->archetype == NVMTL_G1_SHADER_TEXTURED_QUAD && draw->n_frag_textures != 1u) {
            fb |= NVMTL_G1_FB_UNSUPPORTED_SHADER;
        }
        for (uint32_t i = 0; i < draw->n_frag_textures; i++) {
            if (draw->frag_textures[i].tex_type == NVMTL_G1_TEX_1D_ARRAY &&
                (p->archetype != NVMTL_G1_SHADER_AIR_NIR_GFX || i != 1u))
                fb |= NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
            fb |= g1_validate_surface(gate, &draw->frag_textures[i], 0, &req_tier);
        }
        for (uint32_t i = 0; i < draw->n_frag_samplers; i++) {
            fb |= g1_validate_sampler(&draw->frag_samplers[i], p->archetype == NVMTL_G1_SHADER_AIR_NIR_GFX);
        }
    }

    out->fallback_mask = fb;
    if (fb == NVMTL_G1_FB_NONE) {
        out->eligible = 1;
        out->required_tier = req_tier;
    } else {
        out->eligible = 0;
        out->required_tier = NVMTL_G1_TIER_NONE;
    }
}

/* ---- Per-Render-Pass Classifier --------------------------------------------------------------------------------- */

void nvmtl_g1_classify_pass(const nvmtl_g1_gate_config *gate,
                            const nvmtl_g1_render_pass_desc *pass,
                            nvmtl_g1_pass_verdict *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->first_bad_draw = UINT32_MAX;

    uint64_t fb = NVMTL_G1_FB_NONE;
    nvmtl_g1_tier req_tier = NVMTL_G1_TIER_G1A;

    /* 1. Gate check: if effective_mode is RADV, latch GATE_DISABLED immediately,
     *    but still record pass/draw diagnostics if a valid pass descriptor was provided?
     *    Fail-closed contract: when the gate is disabled (default RADV), never execute native,
     *    and report NVMTL_G1_FB_GATE_DISABLED. */
    if (!gate || gate->effective_mode == NVMTL_G1_BACKEND_RADV) {
        out->fallback_mask = NVMTL_G1_FB_GATE_DISABLED;
        if (pass) out->total_draws = pass->draw_count;
        return;
    }

    /* 2. Pass structural checks */
    if (!pass) {
        out->fallback_mask = NVMTL_G1_FB_NULL_OR_MALFORMED;
        return;
    }
    out->total_draws = pass->draw_count;

    if (pass->color_attachment_count != 1u) {
        fb |= NVMTL_G1_FB_MULTI_COLOR_ATTACH;
    }
    if (pass->has_depth_attachment || pass->has_stencil_attachment) {
        fb |= NVMTL_G1_FB_DEPTH_STENCIL;
    }
    if (pass->has_custom_sample_positions) {
        fb |= NVMTL_G1_FB_MSAA;
    }
    if (pass->render_target_array_length > 1u) {
        fb |= NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
    }
    if (pass->has_visibility_query || pass->has_counter_sample) {
        fb |= NVMTL_G1_FB_VISIBILITY_OR_QUERY;
    }

    /* 3. Color attachment 0 validation */
    if (pass->color_attachment_count >= 1u && pass->color_attachment_count <= NVMTL_G1_MAX_COLOR_ATTACHMENTS) {
        const nvmtl_g1_color_attachment_desc *ca = &pass->color[0];
        if (ca->has_resolve_texture) {
            fb |= NVMTL_G1_FB_MSAA;
        }
        if (ca->load_action != NVMTL_G1_LOAD_DONT_CARE &&
            ca->load_action != NVMTL_G1_LOAD_LOAD &&
            ca->load_action != NVMTL_G1_LOAD_CLEAR) {
            fb |= NVMTL_G1_FB_UNSUPPORTED_LOAD_STORE;
        }
        if (ca->store_action != NVMTL_G1_STORE_STORE && ca->store_action != NVMTL_G1_STORE_DONT_CARE) {
            fb |= NVMTL_G1_FB_UNSUPPORTED_LOAD_STORE;
        }
        if (ca->load_action == NVMTL_G1_LOAD_CLEAR) {
            out->requires_clear_draw = 1;
            for (int c = 0; c < 4; c++) {
                if (!isfinite(ca->clear_color[c])) {
                    fb |= NVMTL_G1_FB_NULL_OR_MALFORMED;
                }
            }
        }
        fb |= g1_validate_surface(gate, &ca->surface, 1, &req_tier);

        if (pass->render_target_width > 0u && pass->render_target_width > ca->surface.width) {
            fb |= NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
        }
        if (pass->render_target_height > 0u && pass->render_target_height > ca->surface.height) {
            fb |= NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
        }
    } else if (pass->color_attachment_count > NVMTL_G1_MAX_COLOR_ATTACHMENTS) {
        fb |= NVMTL_G1_FB_NULL_OR_MALFORMED;
    }

    /* 4. Draw list validation */
    if (pass->draw_count > NVMTL_G1_MAX_DRAWS_PER_PASS) {
        fb |= NVMTL_G1_FB_NULL_OR_MALFORMED;
    } else if (pass->draw_count == 0u) {
        /* A clear-only pass (0 draws + LOAD_CLEAR) is eligible on G1a; a 0-draw pass with
         * no clear is an empty no-op pass that we keep on RADV to avoid edge-case divergence. */
        if (!(pass->color_attachment_count == 1u && pass->color[0].load_action == NVMTL_G1_LOAD_CLEAR)) {
            fb |= NVMTL_G1_FB_NULL_OR_MALFORMED;
        }
    } else if (!pass->draws) {
        fb |= NVMTL_G1_FB_NULL_OR_MALFORMED;
    } else {
        for (uint32_t i = 0; i < pass->draw_count; i++) {
            nvmtl_g1_draw_verdict dv;
            nvmtl_g1_classify_draw(gate, &pass->draws[i], &dv);
            if (dv.eligible) {
                out->eligible_draws++;
                if (dv.required_tier == NVMTL_G1_TIER_G1A) out->g1a_draws++;
                else if (dv.required_tier == NVMTL_G1_TIER_G1B) out->g1b_draws++;
                req_tier = g1_max_tier(req_tier, dv.required_tier);
            } else {
                if (out->first_bad_draw == UINT32_MAX) {
                    out->first_bad_draw = i;
                }
                fb |= dv.fallback_mask;
            }
        }
    }

    out->fallback_mask = fb;
    if (fb == NVMTL_G1_FB_NONE) {
        out->eligible = 1;
        out->required_tier = req_tier;
        out->execute_native = (gate->effective_mode == NVMTL_G1_BACKEND_NATIVE) ? 1 : 0;
    } else {
        out->eligible = 0;
        out->required_tier = NVMTL_G1_TIER_NONE;
        out->execute_native = 0;
    }
}

/* ---- IOSurface / VMID B Coherency & Barrier Planner ------------------------------------------------------------- */

int nvmtl_g1_plan_barriers(const nvmtl_g1_render_pass_desc *pass,
                           const nvmtl_g1_pass_verdict *verdict,
                           nvmtl_g1_barrier_plan *plan_out)
{
    if (!plan_out) return -1;
    memset(plan_out, 0, sizeof *plan_out);

    if (!pass || !verdict || !verdict->eligible || pass->color_attachment_count != 1u) {
        return -1;
    }

    const nvmtl_g1_surface_desc *rt = &pass->color[0].surface;

    /* 1. RADV (VMID A) -> Native (VMID B) pre-pass drain if any prior RADV encoder exists in the CB
     *    OR if the render target (when loaded) or any sampled texture was last written by RADV. */
    int need_radv_drain = pass->has_prior_radv_encoder_in_cb || pass->has_shared_event_wait;
    if (!need_radv_drain && pass->color[0].load_action == NVMTL_G1_LOAD_LOAD &&
        rt->last_owner == NVMTL_G1_OWNER_RADV) {
        need_radv_drain = 1;
    }
    if (!need_radv_drain && pass->draws) {
        for (uint32_t i = 0; i < pass->draw_count && !need_radv_drain; i++) {
            for (uint32_t t = 0; t < pass->draws[i].n_frag_textures; t++) {
                if (pass->draws[i].frag_textures[t].last_owner == NVMTL_G1_OWNER_RADV) {
                    need_radv_drain = 1;
                    break;
                }
            }
        }
    }
    if (need_radv_drain) {
        plan_out->needs_radv_drain_before = 1;
        if (g1_barrier_push(plan_out, NVMTL_G1_BARRIER_RADV_TO_NATIVE_DRAIN, -1,
                            rt->surface_id, rt->plane, 0u) != 0) {
            return -1;
        }
    }

    /* 2. Pre-pass ACQUIRE_MEM: invalidate L0/L1/GL2 caches before reading IOSurface textures
     *    or loading pre-existing render target contents. */
    if (g1_barrier_push(plan_out, NVMTL_G1_BARRIER_PRE_PASS_ACQUIRE_MEM, -1,
                        rt->surface_id, rt->plane, G1_GCR_PRE_PASS_ACQUIRE) != 0) {
        return -1;
    }

    /* 3. Inter-draw hazard analysis:
     *    - Read-after-write (RAW) hazard: if draw i samples the pass's own render target surface
     *      (after either a clear draw or an earlier draw i-1 wrote to it), emit a full
     *      FLUSH_AND_INV_CB_META + PWS RELEASE_MEM + ACQUIRE_MEM before draw i so texture L1/GL2
     *      sees CB0's latest pixels.
     *    - Blend/state serialization hazard: when transitioning from OPAQUE to a blended draw
     *      (or between distinct blend modes) on the same CB0, GFX11 RB preserves in-order color
     *      blending on a single MRT without a full flush, EXCEPT when switching between
     *      constant-blend-color values, where we emit PS_PARTIAL_FLUSH to guarantee state isolation. */
    int rt_written = verdict->requires_clear_draw ? 1 : 0;
    int prev_has_const_blend = 0;
    float prev_blend_color[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

    for (uint32_t i = 0; i < pass->draw_count; i++) {
        const nvmtl_g1_draw_desc *d = &pass->draws[i];
        int raw_hazard = 0;
        if (rt_written) {
            for (uint32_t t = 0; t < d->n_frag_textures; t++) {
                if (g1_surface_matches(rt, &d->frag_textures[t])) {
                    raw_hazard = 1;
                    break;
                }
            }
        }
        if (raw_hazard) {
            plan_out->inter_draw_raw_hazards++;
            if (g1_barrier_push(plan_out, NVMTL_G1_BARRIER_INTER_DRAW_CB_GL2_RAW, (int32_t)i,
                                rt->surface_id, rt->plane, G1_GCR_INTER_DRAW_RAW) != 0) {
                return -1;
            }
        } else if (i > 0u && d->pipeline.blend == NVMTL_G1_BLEND_CONST_ALPHA_OVER && prev_has_const_blend) {
            if (memcmp(prev_blend_color, d->blend_color, sizeof prev_blend_color) != 0) {
                if (g1_barrier_push(plan_out, NVMTL_G1_BARRIER_INTER_DRAW_PS_FLUSH, (int32_t)i,
                                    rt->surface_id, rt->plane, 0u) != 0) {
                    return -1;
                }
            }
        }

        rt_written = 1;
        if (d->pipeline.blend == NVMTL_G1_BLEND_CONST_ALPHA_OVER) {
            prev_has_const_blend = 1;
            memcpy(prev_blend_color, d->blend_color, sizeof prev_blend_color);
        } else {
            prev_has_const_blend = 0;
        }
    }

    /* 4. Post-pass CB + GL2 release (always emitted on GFX11 SW_LINEAR color targets so CPU/DCN/RADV
     *    observers see coherent pixels after IP_GFX fence retirement). */
    const int32_t post_idx = (int32_t)pass->draw_count;
    if (g1_barrier_push(plan_out, NVMTL_G1_BARRIER_POST_PASS_CB_RELEASE, post_idx,
                        rt->surface_id, rt->plane, G1_GCR_POST_PASS_RELEASE) != 0) {
        return -1;
    }

    /* 5. Cross-encoder Native -> RADV handoff if a subsequent RADV encoder or shared-event signal exists. */
    if (pass->has_following_radv_encoder_in_cb || pass->has_shared_event_signal) {
        plan_out->needs_radv_drain_after = 1;
        if (g1_barrier_push(plan_out, NVMTL_G1_BARRIER_NATIVE_TO_RADV_HANDOFF, post_idx,
                            rt->surface_id, rt->plane, 0u) != 0) {
            return -1;
        }
    }

    /* 6. PhxAccel zero-copy display present fence handoff (selector 22 ready mark + selector 23
     *    ARM/COMPOSITE exact-receipt ordering) when writing a display-bound IOSurface. */
    if (rt->is_iosurface && rt->is_display_target && pass->color[0].store_action == NVMTL_G1_STORE_STORE) {
        plan_out->needs_present_handoff = 1;
        plan_out->present_surface_id = rt->surface_id;
        plan_out->present_plane = rt->plane;
        plan_out->present_generation = rt->generation;
        if (g1_barrier_push(plan_out, NVMTL_G1_BARRIER_PHXACCEL_PRESENT_FENCE, post_idx,
                            rt->surface_id, rt->plane, 0u) != 0) {
            return -1;
        }
    }

    return 0;
}

/* ---- Encoder Batch Planner -------------------------------------------------------------------------------------- */

int nvmtl_g1_plan_batch(const nvmtl_g1_render_pass_desc *pass,
                        const nvmtl_g1_pass_verdict *verdict,
                        nvmtl_g1_batch_plan *batch_out)
{
    if (!batch_out) return -1;
    memset(batch_out, 0, sizeof *batch_out);

    if (!pass || !verdict || !verdict->eligible || pass->color_attachment_count != 1u) {
        return -1;
    }

    /* Baseline GFX11 preamble + CB0 + post-pass CB flush (~400 dwords, verified against G0 IB of 435 dw). */
    uint32_t est_dw = 380u;
    uint32_t set0_bytes = 0u;

    if (verdict->requires_clear_draw) {
        est_dw += 64u; /* Fullscreen clear triangle state + draw */
    }

    nvmtl_g1_surface_desc seen[NVMTL_G1_MAX_SURFACES];
    uint32_t n_seen = 0u;
    seen[n_seen++] = pass->color[0].surface;

    nvmtl_g1_shader_archetype last_arch = NVMTL_G1_SHADER_UNKNOWN;
    nvmtl_g1_blend_kind last_blend = NVMTL_G1_BLEND_CUSTOM;
    int has_last_scissor = 0;
    nvmtl_g1_scissor last_scissor = { 0, 0, 0, 0 };
    int has_last_vp = 0;
    nvmtl_g1_viewport last_vp = { 0, 0, 0, 0, 0, 0 };
    uint64_t last_tex0_va = 0ull;

    batch_out->total_draws = pass->draw_count;

    for (uint32_t i = 0; i < pass->draw_count; i++) {
        const nvmtl_g1_draw_desc *d = &pass->draws[i];

        if (i == 0u || d->pipeline.archetype != last_arch || d->pipeline.blend != last_blend) {
            batch_out->pipeline_switches++;
            est_dw += 36u;
            last_arch = d->pipeline.archetype;
            last_blend = d->pipeline.blend;
        }

        if (d->has_scissor) {
            if (!has_last_scissor || memcmp(&last_scissor, &d->scissor, sizeof last_scissor) != 0) {
                batch_out->scissor_switches++;
                est_dw += 6u;
                last_scissor = d->scissor;
                has_last_scissor = 1;
            }
        }

        if (d->has_viewport) {
            if (!has_last_vp || memcmp(&last_vp, &d->viewport, sizeof last_vp) != 0) {
                batch_out->viewport_switches++;
                est_dw += 14u;
                last_vp = d->viewport;
                has_last_vp = 1;
            }
        }

        if (d->n_frag_textures > 0u) {
            const uint64_t va0 = d->frag_textures[0].vmid_b_va;
            if (va0 != last_tex0_va) {
                batch_out->texture_rebinds++;
                est_dw += 6u;
                last_tex0_va = va0;
            }
            /* Each draw with textures gets a 64B-aligned Set-0 slice (32B per T# + 16B per S#). */
            uint32_t raw_set0 = d->n_frag_textures * 32u + d->n_frag_samplers * 16u;
            uint32_t aligned_set0 = (raw_set0 + 63u) & ~63u;
            if (aligned_set0 == 0u) aligned_set0 = 64u;
            set0_bytes += aligned_set0;
        }

        for (uint32_t t = 0; t < d->n_frag_textures; t++) {
            int found = 0;
            for (uint32_t k = 0; k < n_seen; k++) {
                if (g1_surface_matches(&seen[k], &d->frag_textures[t])) {
                    found = 1;
                    break;
                }
            }
            if (!found && n_seen < NVMTL_G1_MAX_SURFACES) {
                seen[n_seen++] = d->frag_textures[t];
            }
        }

        /* Draw packet + user data SGPRs */
        est_dw += d->indexed ? 14u : 8u;
    }

    batch_out->unique_surfaces = n_seen;
    batch_out->estimated_ib_dwords = est_dw;
    batch_out->estimated_set0_bytes = set0_bytes;
    return 0;
}

/* ---- Telemetry -------------------------------------------------------------------------------------------------- */

void nvmtl_g1_telemetry_reset(nvmtl_g1_telemetry *t)
{
    if (t) memset(t, 0, sizeof *t);
}

void nvmtl_g1_telemetry_record(nvmtl_g1_telemetry *t,
                               const nvmtl_g1_pass_verdict *verdict,
                               const nvmtl_g1_barrier_plan *barriers)
{
    if (!t || !verdict) return;
    t->passes_total++;
    t->draws_total += verdict->total_draws;
    t->draws_eligible += verdict->eligible_draws;
    t->draws_g1a += verdict->g1a_draws;
    t->draws_g1b += verdict->g1b_draws;
    if (verdict->total_draws >= verdict->eligible_draws) {
        t->draws_fallback += (verdict->total_draws - verdict->eligible_draws);
    }

    if (verdict->execute_native) {
        t->passes_native_ok++;
    } else if (verdict->eligible) {
        t->passes_shadow_eligible++;
    } else {
        t->passes_fallback++;
    }

    if (verdict->eligible) {
        if (verdict->required_tier == NVMTL_G1_TIER_G1A) t->passes_tier_g1a++;
        else if (verdict->required_tier == NVMTL_G1_TIER_G1B) t->passes_tier_g1b++;
    }

    for (uint32_t b = 0; b < (uint32_t)NVMTL_G1_FB_REASON_COUNT; b++) {
        if ((verdict->fallback_mask & (1ull << b)) != 0ull) {
            t->fallback_reason_hist[b]++;
        }
    }

    if (barriers) {
        for (uint32_t i = 0; i < barriers->count; i++) {
            switch (barriers->ops[i].kind) {
            case NVMTL_G1_BARRIER_PRE_PASS_ACQUIRE_MEM:
                t->barriers_pre_pass++;
                break;
            case NVMTL_G1_BARRIER_INTER_DRAW_CB_GL2_RAW:
                t->barriers_inter_draw_raw++;
                break;
            case NVMTL_G1_BARRIER_POST_PASS_CB_RELEASE:
                t->barriers_post_pass++;
                break;
            case NVMTL_G1_BARRIER_RADV_TO_NATIVE_DRAIN:
            case NVMTL_G1_BARRIER_NATIVE_TO_RADV_HANDOFF:
                t->barriers_radv_handoff++;
                break;
            case NVMTL_G1_BARRIER_PHXACCEL_PRESENT_FENCE:
                t->barriers_present_handoff++;
                break;
            case NVMTL_G1_BARRIER_INTER_DRAW_PS_FLUSH:
            case NVMTL_G1_BARRIER_NONE:
            default:
                break;
            }
        }
    }
}

/* ---- Diagnostic String Formatters ------------------------------------------------------------------------------- */

const char *nvmtl_g1_backend_mode_name(nvmtl_g1_backend_mode mode)
{
    switch (mode) {
    case NVMTL_G1_BACKEND_RADV:   return "radv";
    case NVMTL_G1_BACKEND_SHADOW: return "shadow";
    case NVMTL_G1_BACKEND_NATIVE: return "native";
    default:                      return "unknown";
    }
}

const char *nvmtl_g1_tier_name(nvmtl_g1_tier tier)
{
    switch (tier) {
    case NVMTL_G1_TIER_NONE: return "none";
    case NVMTL_G1_TIER_G1A:  return "g1a";
    case NVMTL_G1_TIER_G1B:  return "g1b";
    default:                 return "unknown";
    }
}

const char *nvmtl_g1_fallback_bit_name(nvmtl_g1_fallback_bit bit)
{
    switch (bit) {
    case NVMTL_G1_FB_BIT_GATE_DISABLED:          return "gate_disabled";
    case NVMTL_G1_FB_BIT_NULL_OR_MALFORMED:      return "null_or_malformed";
    case NVMTL_G1_FB_BIT_MULTI_COLOR_ATTACH:     return "multi_color_attach";
    case NVMTL_G1_FB_BIT_MSAA:                   return "msaa";
    case NVMTL_G1_FB_BIT_DEPTH_STENCIL:          return "depth_stencil";
    case NVMTL_G1_FB_BIT_TILED_SURFACE:          return "tiled_surface";
    case NVMTL_G1_FB_BIT_UNSUPPORTED_FMT:        return "unsupported_fmt";
    case NVMTL_G1_FB_BIT_UNSUPPORTED_LOAD_STORE: return "unsupported_load_store";
    case NVMTL_G1_FB_BIT_UNSUPPORTED_LAYOUT:     return "unsupported_layout";
    case NVMTL_G1_FB_BIT_NO_VMIDB_VA:            return "no_vmidb_va";
    case NVMTL_G1_FB_BIT_VMID_A_POISON:          return "vmid_a_poison";
    case NVMTL_G1_FB_BIT_UNSUPPORTED_SHADER:     return "unsupported_shader";
    case NVMTL_G1_FB_BIT_UNSUPPORTED_BLEND:      return "unsupported_blend";
    case NVMTL_G1_FB_BIT_UNSUPPORTED_SAMPLER:    return "unsupported_sampler";
    case NVMTL_G1_FB_BIT_UNSUPPORTED_PRIMITIVE:  return "unsupported_primitive";
    case NVMTL_G1_FB_BIT_UNSUPPORTED_RASTER:     return "unsupported_raster";
    case NVMTL_G1_FB_BIT_FRAMEBUFFER_FETCH:      return "framebuffer_fetch";
    case NVMTL_G1_FB_BIT_STORAGE_TEX_WRITE:      return "storage_tex_write";
    case NVMTL_G1_FB_BIT_VISIBILITY_OR_QUERY:    return "visibility_or_query";
    case NVMTL_G1_FB_BIT_SURFSHARE_UNBOUND:      return "surfshare_unbound";
    case NVMTL_G1_FB_BIT_WAVE64_INTERLOCK:       return "wave64_interlock";
    case NVMTL_G1_FB_BIT_BARRIER_OVERFLOW:       return "barrier_overflow";
    case NVMTL_G1_FB_REASON_COUNT:
    default:                                     return "unknown";
    }
}

const char *nvmtl_g1_barrier_kind_name(nvmtl_g1_barrier_kind kind)
{
    switch (kind) {
    case NVMTL_G1_BARRIER_NONE:                   return "none";
    case NVMTL_G1_BARRIER_RADV_TO_NATIVE_DRAIN:   return "radv_to_native_drain";
    case NVMTL_G1_BARRIER_PRE_PASS_ACQUIRE_MEM:   return "pre_pass_acquire_mem";
    case NVMTL_G1_BARRIER_INTER_DRAW_CB_GL2_RAW:  return "inter_draw_cb_gl2_raw";
    case NVMTL_G1_BARRIER_INTER_DRAW_PS_FLUSH:    return "inter_draw_ps_flush";
    case NVMTL_G1_BARRIER_POST_PASS_CB_RELEASE:   return "post_pass_cb_release";
    case NVMTL_G1_BARRIER_NATIVE_TO_RADV_HANDOFF: return "native_to_radv_handoff";
    case NVMTL_G1_BARRIER_PHXACCEL_PRESENT_FENCE: return "phxaccel_present_fence";
    default:                                      return "unknown";
    }
}

const char *nvmtl_g1_format_name(nvmtl_g1_pixel_format fmt)
{
    switch (fmt) {
    case NVMTL_G1_FMT_INVALID:       return "invalid";
    case NVMTL_G1_FMT_BGRA8_UNORM:   return "BGRA8Unorm";
    case NVMTL_G1_FMT_BGRA8_SRGB:    return "BGRA8Unorm_sRGB";
    case NVMTL_G1_FMT_RGBA8_UNORM:   return "RGBA8Unorm";
    case NVMTL_G1_FMT_RGBA8_SRGB:    return "RGBA8Unorm_sRGB";
    case NVMTL_G1_FMT_BGR10A2_UNORM: return "BGR10A2Unorm";
    case NVMTL_G1_FMT_RGBA16_FLOAT:  return "RGBA16Float";
    case NVMTL_G1_FMT_A8_UNORM:      return "A8Unorm";
    case NVMTL_G1_FMT_R8_UNORM:      return "R8Unorm";
    case NVMTL_G1_FMT_RG8_UNORM:     return "RG8Unorm";
    case NVMTL_G1_FMT_OTHER:         return "other";
    default:                         return "unknown";
    }
}

const char *nvmtl_g1_shader_archetype_name(nvmtl_g1_shader_archetype arch)
{
    switch (arch) {
    case NVMTL_G1_SHADER_UNKNOWN:             return "unknown";
    case NVMTL_G1_SHADER_SOLID_FILL:          return "solid_fill";
    case NVMTL_G1_SHADER_TEXTURED_QUAD:       return "textured_quad";
    case NVMTL_G1_SHADER_TEXTURED_QUAD_MASK:  return "textured_quad_mask";
    case NVMTL_G1_SHADER_ROUNDED_RECT_CLIP:   return "rounded_rect_clip";
    case NVMTL_G1_SHADER_GAUSSIAN_BLUR:       return "gaussian_blur";
    case NVMTL_G1_SHADER_COLOR_SPACE_TONEMAP: return "color_space_tonemap";
    case NVMTL_G1_SHADER_AIR_NIR_GFX:         return "air_nir_gfx";
    case NVMTL_G1_SHADER_UNSUPPORTED:         return "unsupported";
    default:                                  return "unknown";
    }
}

size_t nvmtl_g1_format_fallback_mask(uint64_t mask, char *buf, size_t buf_len)
{
    if (!buf || buf_len == 0u) return 0u;
    if (mask == NVMTL_G1_FB_NONE) {
        const char *none = "none";
        size_t n = strlen(none);
        if (n >= buf_len) n = buf_len - 1u;
        memcpy(buf, none, n);
        buf[n] = '\0';
        return n;
    }
    size_t pos = 0u;
    for (uint32_t b = 0; b < (uint32_t)NVMTL_G1_FB_REASON_COUNT; b++) {
        if ((mask & (1ull << b)) == 0ull) continue;
        const char *name = nvmtl_g1_fallback_bit_name((nvmtl_g1_fallback_bit)b);
        const size_t nlen = strlen(name);
        if (pos > 0u) {
            if (pos + 1u < buf_len) buf[pos++] = ',';
            else break;
        }
        size_t copy = nlen;
        if (pos + copy >= buf_len) copy = buf_len - 1u - pos;
        if (copy > 0u) {
            memcpy(buf + pos, name, copy);
            pos += copy;
        }
        if (pos + 1u >= buf_len) break;
    }
    buf[pos] = '\0';
    return pos;
}
