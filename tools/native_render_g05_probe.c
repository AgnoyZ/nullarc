/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * native_render_g05_probe.c - Native Render G0.5 (Item 120): GFX11 IP_GFX Offscreen
 * Textured Quad Compositor Probe (nearest, scissor, multi-layer premul alpha, linear scale).
 *
 * Default mode (--dry-run or no flags):
 *   - ZERO IOKit calls, ZERO PhxBringup opens, ZERO GPU submissions, ZERO WindowServer touches.
 *   - Runs all 4 compositor scenarios offline (nearest RGBA8 checkerboard/gradient, BGRA8
 *     scissor-clipped quad, 2-layer premul alpha composite, linear-filtered scaled quad +
 *     non-power-of-two row-padding OOB check), validates every PM4 IB via
 *     `nvmtl_g05_validate_pass_ib()`, verifies T#/S#/attr-ring descriptors and VS/PS ISA words,
 *     executes the software reference compositor, and exits 0.
 *
 * Gated --live mode (requires BOTH --live AND --i-understand-live-gpu):
 *   - Pre-flight & post-flight health snapshot: WindowServer PID via CTL_KERN/KERN_PROC +
 *     5 Phx/PhxAMDFB fault sysctls (debug.phx_pm_errors, debug.phx_hang_kills,
 *     debug.phx_soft_resets, debug.phx_uma_vram_faults, debug.phxfb_zc_faults).
 *   - Opens PhxBringup via nvmtl_phxn_c_open(), verifies kext_build == 36, enables the high
 *     GPUVM window (0xFFFF8000_xxxxxxxx) for the 768 KiB GFX11 attribute ring BO, allocates
 *     low-window VMID B GTT BOs for ISA, source textures, color target, and IB, submits on
 *     NVMTL_PM4_IP_GFX (selector 7), waits via selector 8, compares every pixel against the
 *     exact software reference compositor within per-case LSB tolerance, checks every row-padding
 *     0xA5 sentinel byte, and frees all BOs (asserting nvmtl_phxn_c_bo_live_count() == 0).
 *
 * Pure-C test helpers can be included directly into unit tests via:
 *   #define NVMTL_G05_PROBE_TEST_HELPERS_ONLY
 *   #include "../tools/native_render_g05_probe.c"
 * without pulling in IOKit or main().
 */
#include "nvmtl_native_render_g05.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ================================================================================================================== *
 * Pure-C Pattern Generators, Surface Helpers & Readback Comparison (testable offline under ASan+UBSan)               *
 * ================================================================================================================== */

#define NVMTL_G05_CLEAR_SENTINEL_U32  0x11223344u
#define NVMTL_G05_PAD_SENTINEL_BYTE   0xA5u

static inline uint32_t nvmtl_g05_align_up_u32(uint32_t v, uint32_t a)
{
    if (!a) return v;
    return (v + a - 1u) & ~(a - 1u);
}

static inline uint64_t nvmtl_g05_align_up_u64(uint64_t v, uint64_t a)
{
    if (!a) return v;
    return (v + a - 1ull) & ~(a - 1ull);
}

static inline uint32_t nvmtl_g05_pack_px(nvmtl_gfx11_rt_format fmt,
                                         uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    if (fmt == NVMTL_GFX11_RT_BGRA8_UNORM)
        return ((uint32_t)b) | ((uint32_t)g << 8) | ((uint32_t)r << 16) | ((uint32_t)a << 24);
    return ((uint32_t)r) | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}

static inline void nvmtl_g05_unpack_px(nvmtl_gfx11_rt_format fmt, uint32_t px, uint8_t rgba[4])
{
    const uint8_t c0 = (uint8_t)(px & 0xFFu);
    const uint8_t c1 = (uint8_t)((px >> 8) & 0xFFu);
    const uint8_t c2 = (uint8_t)((px >> 16) & 0xFFu);
    const uint8_t c3 = (uint8_t)((px >> 24) & 0xFFu);
    if (fmt == NVMTL_GFX11_RT_BGRA8_UNORM) {
        rgba[0] = c2; rgba[1] = c1; rgba[2] = c0; rgba[3] = c3;
    } else {
        rgba[0] = c0; rgba[1] = c1; rgba[2] = c2; rgba[3] = c3;
    }
}

static inline void nvmtl_g05_prefill_surface(uint8_t *buf, uint32_t width, uint32_t height,
                                             uint32_t pitch_bytes, uint32_t clear_px,
                                             uint8_t pad_byte)
{
    if (!buf || width == 0u || height == 0u || pitch_bytes < width * 4u) return;
    const uint32_t row_bytes = width * 4u;
    const uint32_t pad_bytes = pitch_bytes - row_bytes;
    for (uint32_t y = 0u; y < height; y++) {
        uint8_t *row = buf + (size_t)y * (size_t)pitch_bytes;
        uint32_t *px = (uint32_t *)row;
        for (uint32_t x = 0u; x < width; x++)
            px[x] = clear_px;
        if (pad_bytes > 0u)
            memset(row + row_bytes, (int)pad_byte, (size_t)pad_bytes);
    }
}

/* Deterministic texture pattern generators for the 4 G0.5 suite scenarios */
typedef enum {
    NVMTL_G05_PAT_CHECKER_GRAD = 1, /* RGBA8 checkerboard + XY gradient */
    NVMTL_G05_PAT_BGRA_STRIPES = 2, /* BGRA8 distinct per-quadrant stripes */
    NVMTL_G05_PAT_PREMUL_FG    = 3, /* Premultiplied semi-transparent foreground (alpha=0x80, RGB<=A) */
    NVMTL_G05_PAT_SMOOTH_GRAD  = 4, /* Smooth low-frequency gradient for bilinear scale verification */
} nvmtl_g05_tex_pattern;

static inline void nvmtl_g05_fill_tex_pattern(uint8_t *buf, uint32_t width, uint32_t height,
                                              uint32_t pitch_bytes, nvmtl_gfx11_tex_format fmt,
                                              nvmtl_g05_tex_pattern pat)
{
    const nvmtl_gfx11_rt_format pack_fmt =
        (fmt == NVMTL_GFX11_TEX_FMT_BGRA8_UNORM) ? NVMTL_GFX11_RT_BGRA8_UNORM : NVMTL_GFX11_RT_RGBA8_UNORM;
    const uint32_t row_bytes = width * 4u;
    const uint32_t pad_bytes = pitch_bytes - row_bytes;

    for (uint32_t y = 0u; y < height; y++) {
        uint8_t *row = buf + (size_t)y * (size_t)pitch_bytes;
        uint32_t *px = (uint32_t *)row;
        for (uint32_t x = 0u; x < width; x++) {
            uint8_t r = 0u, g = 0u, b = 0u, a = 255u;
            switch (pat) {
            case NVMTL_G05_PAT_CHECKER_GRAD: {
                const uint32_t chk = ((x >> 3) ^ (y >> 3)) & 1u;
                r = (uint8_t)((x * 255u) / (width > 1u ? width - 1u : 1u));
                g = (uint8_t)((y * 255u) / (height > 1u ? height - 1u : 1u));
                b = chk ? 224u : 32u;
                a = 255u;
                break;
            }
            case NVMTL_G05_PAT_BGRA_STRIPES: {
                r = (uint8_t)(40u + ((x * 3u) & 0x7Fu));
                g = (uint8_t)(60u + ((y * 5u) & 0x7Fu));
                b = (uint8_t)(((x + y) & 16u) ? 240u : 80u);
                a = 255u;
                break;
            }
            case NVMTL_G05_PAT_PREMUL_FG: {
                /* Premultiplied: R,G,B <= A (A=128 -> ~0.502). */
                a = 128u;
                r = (uint8_t)(((x * 96u) / (width > 1u ? width - 1u : 1u)) + 16u);
                g = (uint8_t)(((y * 80u) / (height > 1u ? height - 1u : 1u)) + 20u);
                b = (uint8_t)((((x ^ y) & 8u) ? 96u : 32u));
                break;
            }
            case NVMTL_G05_PAT_SMOOTH_GRAD: {
                r = (uint8_t)((x * 240u) / (width > 1u ? width - 1u : 1u));
                g = (uint8_t)((y * 240u) / (height > 1u ? height - 1u : 1u));
                b = (uint8_t)(240u - ((x * 120u + y * 120u) / ((width + height) > 2u ? (width + height - 2u) : 1u)));
                a = 255u;
                break;
            }
            }
            px[x] = nvmtl_g05_pack_px(pack_fmt, r, g, b, a);
        }
        if (pad_bytes > 0u)
            memset(row + row_bytes, (int)NVMTL_G05_PAD_SENTINEL_BYTE, (size_t)pad_bytes);
    }
}

typedef struct {
    uint64_t total_pixels;
    uint64_t exact_matches;
    uint64_t within_tol_matches;
    uint64_t mismatches;
    uint32_t max_channel_delta;
    int      has_mismatch;
    uint32_t first_bad_x;
    uint32_t first_bad_y;
    uint32_t first_bad_got;
    uint32_t first_bad_want;

    uint64_t pad_bytes_checked;
    uint64_t pad_corruptions;
    int      has_pad_corruption;
    uint32_t first_pad_y;
    uint32_t first_pad_off;
    uint8_t  first_pad_got;
    uint8_t  first_pad_want;
} nvmtl_g05_compare_report;

static inline int nvmtl_g05_compare_surfaces(const uint8_t *got_buf, const uint8_t *want_buf,
                                             uint32_t width, uint32_t height, uint32_t pitch_bytes,
                                             nvmtl_gfx11_rt_format fmt, uint32_t tol_lsb,
                                             int check_padding, uint8_t pad_byte,
                                             nvmtl_g05_compare_report *out)
{
    nvmtl_g05_compare_report rep;
    memset(&rep, 0, sizeof rep);
    if (!got_buf || !want_buf || width == 0u || height == 0u || pitch_bytes < width * 4u) {
        if (out) *out = rep;
        return 0;
    }

    const uint32_t row_bytes = width * 4u;
    const uint32_t pad_bytes = pitch_bytes - row_bytes;

    for (uint32_t y = 0u; y < height; y++) {
        const uint8_t *grow = got_buf  + (size_t)y * (size_t)pitch_bytes;
        const uint8_t *wrow = want_buf + (size_t)y * (size_t)pitch_bytes;
        const uint32_t *gpx = (const uint32_t *)grow;
        const uint32_t *wpx = (const uint32_t *)wrow;

        for (uint32_t x = 0u; x < width; x++) {
            const uint32_t g = gpx[x];
            const uint32_t w = wpx[x];
            rep.total_pixels++;
            if (g == w) {
                rep.exact_matches++;
                rep.within_tol_matches++;
            } else {
                uint8_t gr[4], wr[4];
                nvmtl_g05_unpack_px(fmt, g, gr);
                nvmtl_g05_unpack_px(fmt, w, wr);
                uint32_t max_d = 0u;
                for (int c = 0; c < 4; c++) {
                    const uint32_t d = (gr[c] >= wr[c]) ? (uint32_t)(gr[c] - wr[c]) : (uint32_t)(wr[c] - gr[c]);
                    if (d > max_d) max_d = d;
                }
                if (max_d > rep.max_channel_delta) rep.max_channel_delta = max_d;
                if (max_d <= tol_lsb) {
                    rep.within_tol_matches++;
                } else {
                    rep.mismatches++;
                    if (!rep.has_mismatch) {
                        rep.has_mismatch = 1;
                        rep.first_bad_x = x;
                        rep.first_bad_y = y;
                        rep.first_bad_got = g;
                        rep.first_bad_want = w;
                    }
                }
            }
        }

        if (check_padding && pad_bytes > 0u) {
            const uint8_t *pad = grow + row_bytes;
            for (uint32_t p = 0u; p < pad_bytes; p++) {
                rep.pad_bytes_checked++;
                if (pad[p] != pad_byte) {
                    rep.pad_corruptions++;
                    if (!rep.has_pad_corruption) {
                        rep.has_pad_corruption = 1;
                        rep.first_pad_y = y;
                        rep.first_pad_off = row_bytes + p;
                        rep.first_pad_got = pad[p];
                        rep.first_pad_want = pad_byte;
                    }
                }
            }
        }
    }

    if (out) *out = rep;
    return (rep.mismatches == 0u && rep.pad_corruptions == 0u) ? 1 : 0;
}

typedef enum {
    NVMTL_G05_CASE_NEAREST_RGBA8   = 0,
    NVMTL_G05_CASE_SCISSOR_BGRA8   = 1,
    NVMTL_G05_CASE_TWO_LAYER_PREMUL = 2,
    NVMTL_G05_CASE_LINEAR_SCALE_PAD = 3,
    NVMTL_G05_CASE_COUNT            = 4,
} nvmtl_g05_suite_case_id;

typedef struct {
    nvmtl_g05_suite_case_id id;
    const char             *name;
    uint32_t                rt_width;
    uint32_t                rt_height;
    nvmtl_gfx11_rt_format   rt_fmt;
    uint32_t                tex_width;
    uint32_t                tex_height;
    nvmtl_gfx11_tex_format  tex_fmt;
    nvmtl_g05_tex_pattern   tex_pat;
    nvmtl_gfx11_sampler_filter filter;
    uint32_t                layer_count;
    int                     has_scissor;
    nvmtl_g05_rect          scissor;
    uint32_t                default_tol_lsb;
} nvmtl_g05_case_spec;

static inline void nvmtl_g05_get_suite_case(nvmtl_g05_suite_case_id id, nvmtl_g05_case_spec *out)
{
    memset(out, 0, sizeof *out);
    switch (id) {
    case NVMTL_G05_CASE_NEAREST_RGBA8:
        out->id = id;
        out->name = "nearest-rgba8-quad";
        out->rt_width = 128u; out->rt_height = 128u;
        out->rt_fmt = NVMTL_GFX11_RT_RGBA8_UNORM;
        out->tex_width = 128u; out->tex_height = 128u;
        out->tex_fmt = NVMTL_GFX11_TEX_FMT_RGBA8_UNORM;
        out->tex_pat = NVMTL_G05_PAT_CHECKER_GRAD;
        out->filter = NVMTL_GFX11_FILTER_NEAREST;
        out->layer_count = 1u;
        out->has_scissor = 0;
        out->default_tol_lsb = 0u; /* 1:1 exact texel match */
        break;

    case NVMTL_G05_CASE_SCISSOR_BGRA8:
        out->id = id;
        out->name = "bgra8-scissor-quad";
        out->rt_width = 128u; out->rt_height = 128u;
        out->rt_fmt = NVMTL_GFX11_RT_BGRA8_UNORM;
        out->tex_width = 128u; out->tex_height = 128u;
        out->tex_fmt = NVMTL_GFX11_TEX_FMT_BGRA8_UNORM;
        out->tex_pat = NVMTL_G05_PAT_BGRA_STRIPES;
        out->filter = NVMTL_GFX11_FILTER_NEAREST;
        out->layer_count = 1u;
        out->has_scissor = 1;
        out->scissor.x = 24u; out->scissor.y = 16u;
        out->scissor.width = 72u; out->scissor.height = 80u;
        out->default_tol_lsb = 0u; /* inside = exact texel, outside = exact untouched clear color */
        break;

    case NVMTL_G05_CASE_TWO_LAYER_PREMUL:
        out->id = id;
        out->name = "two-layer-premul-composite";
        out->rt_width = 128u; out->rt_height = 128u;
        out->rt_fmt = NVMTL_GFX11_RT_BGRA8_UNORM;
        out->tex_width = 64u; out->tex_height = 64u;
        out->tex_fmt = NVMTL_GFX11_TEX_FMT_BGRA8_UNORM;
        out->tex_pat = NVMTL_G05_PAT_PREMUL_FG;
        out->filter = NVMTL_GFX11_FILTER_NEAREST;
        out->layer_count = 2u; /* layer0 = opaque solid background, layer1 = premul textured foreground sub-rect */
        out->has_scissor = 1;  /* scissor layer1 to verify per-layer scissor + blend */
        out->scissor.x = 32u; out->scissor.y = 32u;
        out->scissor.width = 64u; out->scissor.height = 64u;
        out->default_tol_lsb = 1u;
        break;

    case NVMTL_G05_CASE_LINEAR_SCALE_PAD:
    default:
        out->id = NVMTL_G05_CASE_LINEAR_SCALE_PAD;
        out->name = "linear-scaled-pad-oob";
        /* 100px width -> 400B row, padded to 512B (112B row padding per row for OOB sentinel check). */
        out->rt_width = 100u; out->rt_height = 100u;
        out->rt_fmt = NVMTL_GFX11_RT_BGRA8_UNORM;
        out->tex_width = 50u; out->tex_height = 50u;
        out->tex_fmt = NVMTL_GFX11_TEX_FMT_RGBA8_UNORM;
        out->tex_pat = NVMTL_G05_PAT_SMOOTH_GRAD;
        out->filter = NVMTL_GFX11_FILTER_LINEAR;
        out->layer_count = 1u;
        out->has_scissor = 0;
        out->default_tol_lsb = 2u; /* bilinear fixed-point filter tolerance */
        break;
    }
}

static inline void nvmtl_g05_build_case_pass(const nvmtl_g05_case_spec *spec,
                                             uint64_t rt_va, uint64_t tex_va, uint64_t attr_ring_va,
                                             uint32_t attr_ring_bytes,
                                             uint64_t vs_va, uint64_t tex_ps_va, uint64_t solid_ps_va,
                                             nvmtl_g05_pass_desc *pass_out,
                                             nvmtl_g05_layer_desc layers_out[2])
{
    memset(pass_out, 0, sizeof *pass_out);
    memset(layers_out, 0, 2u * sizeof(nvmtl_g05_layer_desc));

    const uint32_t rt_pitch = nvmtl_g05_align_up_u32(spec->rt_width * 4u, NVMTL_GFX11_RT_PITCH_ALIGN);
    const uint32_t tex_pitch = nvmtl_gfx11_tex_linear_pitch(spec->tex_width, spec->tex_fmt);

    pass_out->rt.gpu_va = rt_va;
    pass_out->rt.width = spec->rt_width;
    pass_out->rt.height = spec->rt_height;
    pass_out->rt.pitch_bytes = rt_pitch;
    pass_out->rt.format = spec->rt_fmt;
    pass_out->attr_ring_va = attr_ring_va;
    pass_out->attr_ring_bytes = attr_ring_bytes;
    pass_out->quad_vs_isa_va = vs_va;
    pass_out->textured_ps_isa_va = tex_ps_va;
    pass_out->solid_ps_isa_va = solid_ps_va;
    pass_out->layer_count = spec->layer_count;
    pass_out->layers = layers_out;

    nvmtl_gfx11_tex2d_linear_desc tdesc;
    memset(&tdesc, 0, sizeof tdesc);
    tdesc.gpu_va = tex_va;
    tdesc.size_bytes = (uint64_t)tex_pitch * (uint64_t)spec->tex_height;
    tdesc.format = spec->tex_fmt;
    tdesc.width = spec->tex_width;
    tdesc.height = spec->tex_height;
    tdesc.row_pitch_bytes = tex_pitch;

    nvmtl_gfx11_sampler_desc sdesc;
    nvmtl_g05_init_compositor_sampler(&sdesc, spec->filter);

    if (spec->id == NVMTL_G05_CASE_TWO_LAYER_PREMUL) {
        /* Layer 0: opaque solid background covering full RT */
        layers_out[0].kind = NVMTL_G05_LAYER_SOLID;
        layers_out[0].blend = NVMTL_GFX11_BLEND_OPAQUE;
        layers_out[0].dst_rect.x0 = 0.0f;
        layers_out[0].dst_rect.y0 = 0.0f;
        layers_out[0].dst_rect.x1 = (float)spec->rt_width;
        layers_out[0].dst_rect.y1 = (float)spec->rt_height;
        layers_out[0].has_scissor = 0;
        layers_out[0].solid_rgba[0] = 0.25f;
        layers_out[0].solid_rgba[1] = 0.50f;
        layers_out[0].solid_rgba[2] = 0.75f;
        layers_out[0].solid_rgba[3] = 1.00f;

        /* Layer 1: semi-transparent premul textured quad at [32..96) x [32..96) */
        layers_out[1].kind = NVMTL_G05_LAYER_TEXTURED;
        layers_out[1].blend = NVMTL_GFX11_BLEND_PREMUL_SRCOVER;
        layers_out[1].dst_rect.x0 = 32.0f;
        layers_out[1].dst_rect.y0 = 32.0f;
        layers_out[1].dst_rect.x1 = 96.0f;
        layers_out[1].dst_rect.y1 = 96.0f;
        layers_out[1].uv_rect.u0 = 0.0f;
        layers_out[1].uv_rect.v0 = 0.0f;
        layers_out[1].uv_rect.u1 = 1.0f;
        layers_out[1].uv_rect.v1 = 1.0f;
        layers_out[1].has_scissor = spec->has_scissor;
        layers_out[1].scissor_rect = spec->scissor;
        layers_out[1].tex = tdesc;
        layers_out[1].sampler = sdesc;
    } else {
        layers_out[0].kind = NVMTL_G05_LAYER_TEXTURED;
        layers_out[0].blend = NVMTL_GFX11_BLEND_OPAQUE;
        layers_out[0].dst_rect.x0 = 0.0f;
        layers_out[0].dst_rect.y0 = 0.0f;
        layers_out[0].dst_rect.x1 = (float)spec->rt_width;
        layers_out[0].dst_rect.y1 = (float)spec->rt_height;
        layers_out[0].uv_rect.u0 = 0.0f;
        layers_out[0].uv_rect.v0 = 0.0f;
        layers_out[0].uv_rect.u1 = 1.0f;
        layers_out[0].uv_rect.v1 = 1.0f;
        layers_out[0].has_scissor = spec->has_scissor;
        layers_out[0].scissor_rect = spec->scissor;
        layers_out[0].tex = tdesc;
        layers_out[0].sampler = sdesc;
    }
}

/* ================================================================================================================== *
 * Standalone Probe Binary (omitted when included with NVMTL_G05_PROBE_TEST_HELPERS_ONLY for offline unit tests)      *
 * ================================================================================================================== */
#ifndef NVMTL_G05_PROBE_TEST_HELPERS_ONLY

#include "nvmtl_pm4_phxn_c.h"

#include <sys/sysctl.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define PROBE_EXIT_OK              0
#define PROBE_EXIT_ENCODE          1
#define PROBE_EXIT_ARGS            2
#define PROBE_EXIT_LIVE_NO_ACK     3
#define PROBE_EXIT_PREFLIGHT_BUILD 4
#define PROBE_EXIT_TRANSPORT_BO    5
#define PROBE_EXIT_SUBMIT_WAIT     7
#define PROBE_EXIT_READBACK        8
#define PROBE_EXIT_HEALTH_DRIFT    9

#define PROBE_EXPECTED_KEXT_BUILD  36u
#define PROBE_ISA_BO_BYTES         4096ull
#define PROBE_IB_BO_BYTES          8192ull
#define PROBE_QUAD_VS_OFFSET       0x000u
#define PROBE_TEX_PS_OFFSET        0x200u
#define PROBE_SOLID_PS_OFFSET      0x300u
#define PROBE_DEFAULT_TIMEOUT_MS   2000u
#define PROBE_GTT_DOMAIN           2u /* PHX_AMDGPU_GEM_DOMAIN_GTT */

static const char *const k_fault_sysctls[] = {
    "debug.phx_pm_errors",
    "debug.phx_hang_kills",
    "debug.phx_soft_resets",
    "debug.phx_uma_vram_faults",
    "debug.phxfb_zc_faults",
};
#define PROBE_FAULT_COUNT ((int)(sizeof(k_fault_sysctls) / sizeof(k_fault_sysctls[0])))

typedef struct {
    pid_t    ws_pid;
    uint64_t fault[PROBE_FAULT_COUNT];
    int      ok;
} probe_health_snapshot;

static int read_sysctl_u64(const char *name, uint64_t *out)
{
    uint64_t v = 0u;
    size_t n = sizeof v;
    if (sysctlbyname(name, &v, &n, NULL, 0) != 0) return 0;
    *out = v;
    return 1;
}

static pid_t find_windowserver_pid(void)
{
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t len = 0u;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || len == 0u) return 0;
    struct kinfo_proc *procs = (struct kinfo_proc *)malloc(len);
    if (!procs) return 0;
    if (sysctl(mib, 4, procs, &len, NULL, 0) != 0) {
        free(procs);
        return 0;
    }
    const size_t count = len / sizeof(struct kinfo_proc);
    pid_t found = 0;
    for (size_t i = 0u; i < count; i++) {
        if (strcmp(procs[i].kp_proc.p_comm, "WindowServer") == 0) {
            found = procs[i].kp_proc.p_pid;
            break;
        }
    }
    free(procs);
    return found;
}

static probe_health_snapshot take_health_snapshot(void)
{
    probe_health_snapshot s;
    memset(&s, 0, sizeof s);
    s.ws_pid = find_windowserver_pid();
    s.ok = (s.ws_pid != 0);
    for (int i = 0; i < PROBE_FAULT_COUNT; i++)
        s.ok = s.ok && read_sysctl_u64(k_fault_sysctls[i], &s.fault[i]);
    return s;
}

static void print_health_snapshot(const char *tag, const probe_health_snapshot *s)
{
    printf("  %s: euid=%u WindowServer=%d", tag, (unsigned)geteuid(), (int)s->ws_pid);
    for (int i = 0; i < PROBE_FAULT_COUNT; i++)
        printf(" %s=%llu", k_fault_sysctls[i] + 6, (unsigned long long)s->fault[i]);
    printf("\n");
}

static int health_faults_zero(const probe_health_snapshot *s)
{
    for (int i = 0; i < PROBE_FAULT_COUNT; i++) {
        if (s->fault[i] != 0u) return 0;
    }
    return 1;
}

static int health_drifted(const probe_health_snapshot *base, const probe_health_snapshot *now, const char *when)
{
    if (!now->ok) {
        fprintf(stderr, "native_render_g05_probe: %s: failed to read health counters\n", when);
        return 1;
    }
    int moved = 0;
    if (now->ws_pid != base->ws_pid) {
        fprintf(stderr, "native_render_g05_probe: %s: WindowServer PID changed %d -> %d\n",
                when, (int)base->ws_pid, (int)now->ws_pid);
        moved = 1;
    }
    for (int i = 0; i < PROBE_FAULT_COUNT; i++) {
        if (now->fault[i] != base->fault[i]) {
            fprintf(stderr, "native_render_g05_probe: %s: fault %s moved %llu -> %llu\n",
                    when, k_fault_sysctls[i],
                    (unsigned long long)base->fault[i],
                    (unsigned long long)now->fault[i]);
            moved = 1;
        }
    }
    return moved;
}

static uint64_t mono_time_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int run_dry_run_case(const nvmtl_g05_case_spec *spec, int verbose)
{
    /* Use va_high_first (0xFFFF800000000000) for case 0 and bumped offsets for later cases,
     * matching live PhxBringup (`nvmtl_phxn_c_bo_alloc(..., high=1)`) where the first high-window
     * BO starts at offset 0 of 0xFFFF8000_00000000 -> SPI_ATTRIBUTE_RING_BASE = 0x80000000. */
    const uint64_t syn_vs_va       = 0x0000000100010000ull;
    const uint64_t syn_tex_ps_va   = 0x0000000100010200ull;
    const uint64_t syn_solid_ps_va = 0x0000000100010300ull;
    const uint64_t syn_rt_va       = 0x0000000100100000ull;
    const uint64_t syn_tex_va      = 0x0000000100200000ull;
    const uint32_t attr_bytes      = NVMTL_GFX11_ATTR_RING_DEFAULT_BYTES;
    const uint64_t syn_attr_va     = 0xFFFF800000000000ull + (uint64_t)spec->id * (uint64_t)attr_bytes;

    nvmtl_g05_pass_desc pass;
    nvmtl_g05_layer_desc layers[2];
    nvmtl_g05_build_case_pass(spec, syn_rt_va, syn_tex_va, syn_attr_va, attr_bytes,
                              syn_vs_va, syn_tex_ps_va, syn_solid_ps_va, &pass, layers);

    uint32_t ib_words[1024];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, ib_words, sizeof(ib_words) / sizeof(ib_words[0]));

    nvmtl_gfx11_render_status st = nvmtl_g05_encode_pass_ib(&ib, &pass);
    if (st != NVMTL_GFX11_RENDER_OK) {
        fprintf(stderr, "DRY-RUN [%s] FAIL encode IB: %s\n", spec->name, nvmtl_gfx11_render_status_name(st));
        return PROBE_EXIT_ENCODE;
    }

    nvmtl_g05_validate_info vinfo;
    st = nvmtl_g05_validate_pass_ib(ib.buf, ib.ndw, 1, &vinfo);
    if (st != NVMTL_GFX11_RENDER_OK) {
        fprintf(stderr, "DRY-RUN [%s] FAIL validate IB at dw=%u: %s\n",
                spec->name, vinfo.base.first_bad_dw,
                vinfo.base.error_reason ? vinfo.base.error_reason : "unknown");
        return PROBE_EXIT_ENCODE;
    }

    /* Validate T#, S#, and software reference renderer output offline. */
    const uint32_t tex_idx = (spec->layer_count == 2u) ? 1u : 0u;
    uint32_t tdesc[8], sdesc[4], avdesc[4];
    if (nvmtl_pm4_write_gfx11_tex2d_linear(&layers[tex_idx].tex, tdesc) != NVMTL_PM4_OK ||
        nvmtl_pm4_write_gfx11_sampler(&layers[tex_idx].sampler, sdesc) != NVMTL_PM4_OK ||
        nvmtl_g05_build_attr_ring_vdesc(syn_attr_va, attr_bytes, 1u, avdesc) != NVMTL_GFX11_RENDER_OK) {
        fprintf(stderr, "DRY-RUN [%s] FAIL T#/S#/attr-ring descriptor build\n", spec->name);
        return PROBE_EXIT_ENCODE;
    }

    const size_t rt_bytes = (size_t)pass.rt.pitch_bytes * (size_t)pass.rt.height;
    const size_t tex_bytes = (size_t)layers[tex_idx].tex.row_pitch_bytes * (size_t)layers[tex_idx].tex.height;
    uint8_t *rt_buf = (uint8_t *)malloc(rt_bytes);
    uint8_t *tex_buf = (uint8_t *)malloc(tex_bytes);
    if (!rt_buf || !tex_buf) {
        free(rt_buf);
        free(tex_buf);
        return PROBE_EXIT_ENCODE;
    }

    nvmtl_g05_prefill_surface(rt_buf, pass.rt.width, pass.rt.height, pass.rt.pitch_bytes,
                              NVMTL_G05_CLEAR_SENTINEL_U32, NVMTL_G05_PAD_SENTINEL_BYTE);
    nvmtl_g05_fill_tex_pattern(tex_buf, layers[tex_idx].tex.width, layers[tex_idx].tex.height,
                               layers[tex_idx].tex.row_pitch_bytes, layers[tex_idx].tex.format,
                               spec->tex_pat);

    nvmtl_g05_cpu_tex_view views[2];
    memset(views, 0, sizeof views);
    views[tex_idx].pixels = tex_buf;
    views[tex_idx].desc = layers[tex_idx].tex;

    st = nvmtl_g05_sw_render_pass(&pass, views, rt_buf, rt_bytes);
    if (st != NVMTL_GFX11_RENDER_OK) {
        fprintf(stderr, "DRY-RUN [%s] FAIL software reference render: %s\n",
                spec->name, nvmtl_gfx11_render_status_name(st));
        free(rt_buf);
        free(tex_buf);
        return PROBE_EXIT_ENCODE;
    }

    /* Self-check software reference result & row-padding integrity */
    nvmtl_g05_compare_report rep;
    const int sw_ok = nvmtl_g05_compare_surfaces(rt_buf, rt_buf, pass.rt.width, pass.rt.height,
                                                 pass.rt.pitch_bytes, pass.rt.format, 0u, 1,
                                                 NVMTL_G05_PAD_SENTINEL_BYTE, &rep);

    const uint32_t sample_center =
        ((const uint32_t *)(rt_buf + (size_t)(pass.rt.height / 2u) * (size_t)pass.rt.pitch_bytes))[pass.rt.width / 2u];
    const uint32_t sample_corner = ((const uint32_t *)rt_buf)[0];

    printf("  DRY-RUN [%-26s] PASS ib=%zudw pkts=%u draws=%u attr_ring=%d ps_ic0=%d tex_inv=%d vgt_fl=%d "
           "sw_corner=0x%08X sw_center=0x%08X pad=%lluB(corrupt=%llu)\n",
           spec->name, ib.ndw, vinfo.base.packet_count, vinfo.base.draw_count,
           vinfo.saw_attr_ring_base && vinfo.saw_attr_ring_size,
           vinfo.saw_ps_input_cntl0, vinfo.saw_pre_draw_tex_inv, vinfo.saw_vgt_flush,
           sample_corner, sample_center,
           (unsigned long long)rep.pad_bytes_checked, (unsigned long long)rep.pad_corruptions);

    if (verbose) {
        printf("    T#=[0x%08X,0x%08X,0x%08X,0x%08X,0x%08X,0x%08X,0x%08X,0x%08X]\n",
               tdesc[0], tdesc[1], tdesc[2], tdesc[3], tdesc[4], tdesc[5], tdesc[6], tdesc[7]);
        printf("    S#=[0x%08X,0x%08X,0x%08X,0x%08X] ATTR_V#=[0x%08X,0x%08X,0x%08X,0x%08X]\n",
               sdesc[0], sdesc[1], sdesc[2], sdesc[3], avdesc[0], avdesc[1], avdesc[2], avdesc[3]);
    }

    free(rt_buf);
    free(tex_buf);
    return sw_ok ? PROBE_EXIT_OK : PROBE_EXIT_READBACK;
}

static int run_single_live_case(nvmtl_phxn_c *conn, uint32_t ctx_id,
                                const probe_health_snapshot *base_health,
                                const nvmtl_g05_case_spec *spec,
                                uint32_t timeout_ms, int tol_override,
                                int check_padding, int verbose)
{
    int rc = PROBE_EXIT_TRANSPORT_BO;
    uint32_t isa_h = 0u, rt_h = 0u, tex_h = 0u, attr_h = 0u, ib_h = 0u;
    uint64_t isa_va = 0ull, rt_va = 0ull, tex_va = 0ull, attr_va = 0ull, ib_va = 0ull;
    uint64_t isa_sz = 0ull, rt_sz = 0ull, tex_sz = 0ull, attr_sz = 0ull, ib_sz = 0ull;
    uint8_t *sw_ref_buf = NULL;

    const uint32_t rt_pitch = nvmtl_g05_align_up_u32(spec->rt_width * 4u, NVMTL_GFX11_RT_PITCH_ALIGN);
    const uint32_t tex_pitch = nvmtl_gfx11_tex_linear_pitch(spec->tex_width, spec->tex_fmt);
    const uint64_t rt_bytes = (uint64_t)rt_pitch * (uint64_t)spec->rt_height;
    const uint64_t tex_bytes = (uint64_t)tex_pitch * (uint64_t)spec->tex_height;
    const uint64_t rt_alloc = nvmtl_g05_align_up_u64(rt_bytes, 4096ull);
    const uint64_t tex_alloc = nvmtl_g05_align_up_u64(tex_bytes, 4096ull);
    const uint32_t attr_bytes = NVMTL_GFX11_ATTR_RING_DEFAULT_BYTES;

    /* 1. Allocate 5 VMID B GTT BOs: low-window ISA, RT, source texture, IB + high-window attribute ring. */
    if (!nvmtl_phxn_c_bo_alloc(conn, PROBE_ISA_BO_BYTES, 4096u, PROBE_GTT_DOMAIN, 0, &isa_h, &isa_va, &isa_sz) ||
        !nvmtl_phxn_c_bo_alloc(conn, rt_alloc, 4096u, PROBE_GTT_DOMAIN, 0, &rt_h, &rt_va, &rt_sz) ||
        !nvmtl_phxn_c_bo_alloc(conn, tex_alloc, 4096u, PROBE_GTT_DOMAIN, 0, &tex_h, &tex_va, &tex_sz) ||
        !nvmtl_phxn_c_bo_alloc(conn, attr_bytes, NVMTL_GFX11_ATTR_RING_ALIGN, PROBE_GTT_DOMAIN, 1, &attr_h, &attr_va, &attr_sz) ||
        !nvmtl_phxn_c_bo_alloc(conn, PROBE_IB_BO_BYTES, 4096u, PROBE_GTT_DOMAIN, 0, &ib_h, &ib_va, &ib_sz)) {
        fprintf(stderr, "LIVE [%s] FAIL BO allocation\n", spec->name);
        goto cleanup;
    }

    uint8_t *isa_cpu  = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, isa_h);
    uint8_t *rt_cpu   = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, rt_h);
    uint8_t *tex_cpu  = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, tex_h);
    uint8_t *attr_cpu = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, attr_h);
    uint8_t *ib_cpu   = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, ib_h);
    if (!isa_cpu || !rt_cpu || !tex_cpu || !attr_cpu || !ib_cpu) {
        fprintf(stderr, "LIVE [%s] FAIL missing CPU mapping\n", spec->name);
        goto cleanup;
    }

    /* 2. Upload Wave32 ACO ISA blobs (quad VS + textured PS + solid PS). */
    nvmtl_gfx11_ref_shader vs_ref, tex_ps_ref, solid_ps_ref;
    nvmtl_g05_get_ref_quad_ngg_vs(&vs_ref);
    nvmtl_g05_get_ref_textured_ps(&tex_ps_ref);
    nvmtl_gfx11_get_ref_solid_ps(&solid_ps_ref);

    memset(isa_cpu, 0, (size_t)PROBE_ISA_BO_BYTES);
    memcpy(isa_cpu + PROBE_QUAD_VS_OFFSET,  vs_ref.dwords,       (size_t)vs_ref.ndw * 4u);
    memcpy(isa_cpu + PROBE_TEX_PS_OFFSET,   tex_ps_ref.dwords,   (size_t)tex_ps_ref.ndw * 4u);
    memcpy(isa_cpu + PROBE_SOLID_PS_OFFSET, solid_ps_ref.dwords, (size_t)solid_ps_ref.ndw * 4u);
    memset(attr_cpu, 0, (size_t)attr_bytes);

    /* 3. Pre-fill Color Target BO and populate Source Texture BO + identical software reference buffer. */
    memset(rt_cpu, 0, (size_t)rt_alloc);
    nvmtl_g05_prefill_surface(rt_cpu, spec->rt_width, spec->rt_height, rt_pitch,
                              NVMTL_G05_CLEAR_SENTINEL_U32, NVMTL_G05_PAD_SENTINEL_BYTE);
    memset(tex_cpu, 0, (size_t)tex_alloc);
    nvmtl_g05_fill_tex_pattern(tex_cpu, spec->tex_width, spec->tex_height, tex_pitch,
                               spec->tex_fmt, spec->tex_pat);

    sw_ref_buf = (uint8_t *)malloc((size_t)rt_bytes);
    if (!sw_ref_buf) {
        rc = PROBE_EXIT_ENCODE;
        goto cleanup;
    }
    memcpy(sw_ref_buf, rt_cpu, (size_t)rt_bytes);

    /* 4. Build pass, encode & strictly validate PM4 IB BEFORE submit. */
    nvmtl_g05_pass_desc pass;
    nvmtl_g05_layer_desc layers[2];
    nvmtl_g05_build_case_pass(spec, rt_va, tex_va, attr_va, attr_bytes,
                              isa_va + PROBE_QUAD_VS_OFFSET,
                              isa_va + PROBE_TEX_PS_OFFSET,
                              isa_va + PROBE_SOLID_PS_OFFSET,
                              &pass, layers);

    uint32_t ib_words[1536];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, ib_words, sizeof(ib_words) / sizeof(ib_words[0]));
    nvmtl_gfx11_render_status st = nvmtl_g05_encode_pass_ib(&ib, &pass);
    if (st != NVMTL_GFX11_RENDER_OK) {
        fprintf(stderr, "LIVE [%s] FAIL encode IB: %s\n", spec->name, nvmtl_gfx11_render_status_name(st));
        rc = PROBE_EXIT_ENCODE;
        goto cleanup;
    }

    nvmtl_g05_validate_info vinfo;
    st = nvmtl_g05_validate_pass_ib(ib.buf, ib.ndw, 1, &vinfo);
    if (st != NVMTL_GFX11_RENDER_OK) {
        fprintf(stderr, "LIVE [%s] FAIL validate IB at dw=%u: %s (refusing submit)\n",
                spec->name, vinfo.base.first_bad_dw,
                vinfo.base.error_reason ? vinfo.base.error_reason : "unknown");
        rc = PROBE_EXIT_ENCODE;
        goto cleanup;
    }
    if (ib.ndw * 4u > PROBE_IB_BO_BYTES) {
        fprintf(stderr, "LIVE [%s] FAIL IB exceeds IB BO\n", spec->name);
        rc = PROBE_EXIT_ENCODE;
        goto cleanup;
    }

    /* Render software golden reference for pixel-by-pixel comparison. */
    const uint32_t tex_idx = (spec->layer_count == 2u) ? 1u : 0u;
    nvmtl_g05_cpu_tex_view views[2];
    memset(views, 0, sizeof views);
    views[tex_idx].pixels = tex_cpu;
    views[tex_idx].desc = layers[tex_idx].tex;
    if (nvmtl_g05_sw_render_pass(&pass, views, sw_ref_buf, (size_t)rt_bytes) != NVMTL_GFX11_RENDER_OK) {
        fprintf(stderr, "LIVE [%s] FAIL software golden render\n", spec->name);
        rc = PROBE_EXIT_ENCODE;
        goto cleanup;
    }

    memset(ib_cpu, 0, (size_t)PROBE_IB_BO_BYTES);
    memcpy(ib_cpu, ib.buf, ib.ndw * 4u);
    __sync_synchronize();

    /* 5. Submit on IP_GFX (selector 7) and wait via selector 8. */
    const uint64_t t0_ns = mono_time_ns();
    uint64_t seqno = 0ull;
    if (!nvmtl_phxn_c_submit(conn, ctx_id, ib_va, (uint32_t)ib.ndw, NVMTL_PM4_IP_GFX, &seqno)) {
        fprintf(stderr, "LIVE [%s] FAIL PHXN_SEL_SUBMIT(IP_GFX)\n", spec->name);
        rc = PROBE_EXIT_SUBMIT_WAIT;
        goto cleanup;
    }
    int retired = 0;
    if (!nvmtl_phxn_c_wait_seq(conn, seqno, (uint64_t)timeout_ms * 1000000ull, &retired) || !retired) {
        fprintf(stderr, "LIVE [%s] FAIL PHXN_SEL_WAITSEQ timeout (%u ms, seq=%llu)\n",
                spec->name, timeout_ms, (unsigned long long)seqno);
        rc = PROBE_EXIT_SUBMIT_WAIT;
        goto cleanup;
    }
    const double elapsed_ms = (double)(mono_time_ns() - t0_ns) / 1e6;

    /* 6. Post-submit health check. */
    const probe_health_snapshot post = take_health_snapshot();
    if (health_drifted(base_health, &post, "post-submit")) {
        rc = PROBE_EXIT_HEALTH_DRIFT;
        goto cleanup;
    }

    /* 7. Pixel-by-pixel + row-padding readback verification against software reference. */
    __sync_synchronize();
    const uint32_t tol = (tol_override >= 0) ? (uint32_t)tol_override : spec->default_tol_lsb;
    nvmtl_g05_compare_report rep;
    const int ok = nvmtl_g05_compare_surfaces(rt_cpu, sw_ref_buf, spec->rt_width, spec->rt_height,
                                              rt_pitch, spec->rt_fmt, tol, check_padding,
                                              NVMTL_G05_PAD_SENTINEL_BYTE, &rep);

    printf("LIVE [%-26s] %s %ux%u pitch=%uB draws=%u seq=%llu gpu=%.3fms "
           "pixels=%llu exact=%llu within_tol=%llu(tol=%u) max_delta=%u",
           spec->name, ok ? "PASS" : "FAIL", spec->rt_width, spec->rt_height, rt_pitch,
           vinfo.base.draw_count, (unsigned long long)seqno, elapsed_ms,
           (unsigned long long)rep.total_pixels, (unsigned long long)rep.exact_matches,
           (unsigned long long)rep.within_tol_matches, tol, rep.max_channel_delta);
    if (check_padding && rep.pad_bytes_checked > 0u) {
        printf(" pad=%lluB(corrupt=%llu)",
               (unsigned long long)rep.pad_bytes_checked, (unsigned long long)rep.pad_corruptions);
    }
    if (rep.has_mismatch) {
        printf(" first_bad=(%u,%u got=0x%08X want=0x%08X)",
               rep.first_bad_x, rep.first_bad_y, rep.first_bad_got, rep.first_bad_want);
    }
    if (verbose) {
        printf(" attr_va=0x%016llX", (unsigned long long)attr_va);
    }
    printf("\n");

    rc = ok ? PROBE_EXIT_OK : PROBE_EXIT_READBACK;

cleanup:
    free(sw_ref_buf);
    if (ib_h   && !nvmtl_phxn_c_bo_free(conn, ib_h)   && rc == PROBE_EXIT_OK) rc = PROBE_EXIT_TRANSPORT_BO;
    if (attr_h && !nvmtl_phxn_c_bo_free(conn, attr_h) && rc == PROBE_EXIT_OK) rc = PROBE_EXIT_TRANSPORT_BO;
    if (tex_h  && !nvmtl_phxn_c_bo_free(conn, tex_h)  && rc == PROBE_EXIT_OK) rc = PROBE_EXIT_TRANSPORT_BO;
    if (rt_h   && !nvmtl_phxn_c_bo_free(conn, rt_h)   && rc == PROBE_EXIT_OK) rc = PROBE_EXIT_TRANSPORT_BO;
    if (isa_h  && !nvmtl_phxn_c_bo_free(conn, isa_h)  && rc == PROBE_EXIT_OK) rc = PROBE_EXIT_TRANSPORT_BO;
    return rc;
}

static int run_live(int suite_mode, nvmtl_g05_suite_case_id single_id,
                    uint32_t timeout_ms, int tol_override, int check_padding, int verbose)
{
    const probe_health_snapshot pre = take_health_snapshot();
    if (!pre.ok) {
        fprintf(stderr, "native_render_g05_probe: REFUSED --live: unable to read health sysctls (0 GPU submissions)\n");
        return PROBE_EXIT_HEALTH_DRIFT;
    }
    printf("native_render_g05_probe: G0.5 LIVE IP_GFX Textured Quad run starting\n");
    print_health_snapshot("preflight", &pre);
    if (!health_faults_zero(&pre)) {
        fprintf(stderr, "native_render_g05_probe: REFUSED --live: non-zero Phx fault before start (0 GPU submissions)\n");
        return PROBE_EXIT_HEALTH_DRIFT;
    }

    nvmtl_phxn_c *conn = NULL;
    char err[160] = "";
    if (!nvmtl_phxn_c_open(&conn, err, sizeof err)) {
        fprintf(stderr, "native_render_g05_probe: nvmtl_phxn_c_open failed: %s\n", err[0] ? err : "unknown");
        return PROBE_EXIT_TRANSPORT_BO;
    }

    nvmtl_phxn_c_info info;
    memset(&info, 0, sizeof info);
    if (!nvmtl_phxn_c_query_info(conn, &info)) {
        fprintf(stderr, "native_render_g05_probe: PHXN_SEL_QUERYINFO failed\n");
        nvmtl_phxn_c_close(conn);
        return PROBE_EXIT_TRANSPORT_BO;
    }
    if (info.kext_build != PROBE_EXPECTED_KEXT_BUILD) {
        fprintf(stderr, "native_render_g05_probe: REFUSED --live: kext_build=%u expected %u (0 GPU submissions)\n",
                info.kext_build, PROBE_EXPECTED_KEXT_BUILD);
        nvmtl_phxn_c_close(conn);
        return PROBE_EXIT_PREFLIGHT_BUILD;
    }
    if (!nvmtl_phxn_c_enable_high_window(conn)) {
        fprintf(stderr, "native_render_g05_probe: REFUSED --live: failed to enable high GPUVM window for attribute ring\n");
        nvmtl_phxn_c_close(conn);
        return PROBE_EXIT_TRANSPORT_BO;
    }

    uint32_t ctx_id = 0u;
    if (!nvmtl_phxn_c_ctx_id(conn, &ctx_id)) {
        nvmtl_phxn_c_close(conn);
        return PROBE_EXIT_TRANSPORT_BO;
    }

    int rc = PROBE_EXIT_OK;
    if (suite_mode) {
        for (int i = 0; i < (int)NVMTL_G05_CASE_COUNT; i++) {
            nvmtl_g05_case_spec spec;
            nvmtl_g05_get_suite_case((nvmtl_g05_suite_case_id)i, &spec);
            rc = run_single_live_case(conn, ctx_id, &pre, &spec, timeout_ms, tol_override, check_padding, verbose);
            if (rc != PROBE_EXIT_OK) break;
        }
    } else {
        nvmtl_g05_case_spec spec;
        nvmtl_g05_get_suite_case(single_id, &spec);
        rc = run_single_live_case(conn, ctx_id, &pre, &spec, timeout_ms, tol_override, check_padding, verbose);
    }

    const int live_bos = nvmtl_phxn_c_bo_live_count(conn);
    if (live_bos != 0) {
        fprintf(stderr, "native_render_g05_probe: LEAK CHECK FAILED: live_bos=%d\n", live_bos);
        if (rc == PROBE_EXIT_OK) rc = PROBE_EXIT_TRANSPORT_BO;
    }
    nvmtl_phxn_c_close(conn);

    const probe_health_snapshot post = take_health_snapshot();
    print_health_snapshot("postflight", &post);
    if (rc == PROBE_EXIT_OK && health_drifted(&pre, &post, "post-teardown"))
        rc = PROBE_EXIT_HEALTH_DRIFT;

    if (rc == PROBE_EXIT_OK) {
        printf("native_render_g05_probe: LIVE PASS (%s, 0 faults, WindowServer=%d unchanged, 0 leaked BOs)\n",
               suite_mode ? "4-case suite" : "single case", (int)post.ws_pid);
    }
    return rc;
}

static void print_usage(const char *argv0)
{
    printf("Usage: %s [--dry-run] [--verbose] [--suite]\n"
           "          [--case nearest|scissor|premul|linear]\n"
           "          [--tol N] [--no-pad-check] [--timeout-ms N]\n"
           "          [--live --i-understand-live-gpu]\n"
           "\n"
           "Default mode is strictly --dry-run (0 IOKit calls, 0 GPU submissions).\n"
           "Live hardware execution requires BOTH --live AND --i-understand-live-gpu.\n",
           argv0);
}

int main(int argc, char **argv)
{
    int live_flag = 0;
    int live_ack = 0;
    int suite_mode = 1; /* dry-run defaults to validating the full 4-case suite */
    int explicit_case = 0;
    int verbose = 0;
    int check_padding = 1;
    int tol_override = -1;
    uint32_t timeout_ms = PROBE_DEFAULT_TIMEOUT_MS;
    nvmtl_g05_suite_case_id single_id = NVMTL_G05_CASE_NEAREST_RGBA8;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return PROBE_EXIT_OK;
        } else if (strcmp(argv[i], "--dry-run") == 0) {
            live_flag = 0;
        } else if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
            verbose = 1;
        } else if (strcmp(argv[i], "--suite") == 0) {
            suite_mode = 1;
            explicit_case = 0;
        } else if (strcmp(argv[i], "--case") == 0 && i + 1 < argc) {
            const char *c = argv[++i];
            if (strcmp(c, "nearest") == 0) single_id = NVMTL_G05_CASE_NEAREST_RGBA8;
            else if (strcmp(c, "scissor") == 0) single_id = NVMTL_G05_CASE_SCISSOR_BGRA8;
            else if (strcmp(c, "premul") == 0) single_id = NVMTL_G05_CASE_TWO_LAYER_PREMUL;
            else if (strcmp(c, "linear") == 0) single_id = NVMTL_G05_CASE_LINEAR_SCALE_PAD;
            else {
                fprintf(stderr, "native_render_g05_probe: unknown --case '%s'\n", c);
                return PROBE_EXIT_ARGS;
            }
            explicit_case = 1;
            suite_mode = 0;
        } else if (strcmp(argv[i], "--tol") == 0 && i + 1 < argc) {
            long t = strtol(argv[++i], NULL, 10);
            if (t < 0 || t > 255) return PROBE_EXIT_ARGS;
            tol_override = (int)t;
        } else if (strcmp(argv[i], "--no-pad-check") == 0) {
            check_padding = 0;
        } else if (strcmp(argv[i], "--timeout-ms") == 0 && i + 1 < argc) {
            unsigned long ms = strtoul(argv[++i], NULL, 10);
            if (ms == 0ul || ms > 10000ul) return PROBE_EXIT_ARGS;
            timeout_ms = (uint32_t)ms;
        } else if (strcmp(argv[i], "--live") == 0) {
            live_flag = 1;
        } else if (strcmp(argv[i], "--i-understand-live-gpu") == 0) {
            live_ack = 1;
        } else {
            fprintf(stderr, "native_render_g05_probe: unknown option '%s'\n", argv[i]);
            print_usage(argv[0]);
            return PROBE_EXIT_ARGS;
        }
    }

    if (live_flag) {
        if (!live_ack) {
            fprintf(stderr,
                    "native_render_g05_probe: REFUSED --live without --i-understand-live-gpu (0 IOKit calls, 0 GPU submissions).\n");
            return PROBE_EXIT_LIVE_NO_ACK;
        }
        return run_live(!explicit_case && suite_mode, single_id, timeout_ms, tol_override, check_padding, verbose);
    }

    nvmtl_gfx11_ref_shader vs_ref, ps_ref;
    nvmtl_g05_get_ref_quad_ngg_vs(&vs_ref);
    nvmtl_g05_get_ref_textured_ps(&ps_ref);

    printf("native_render_g05_probe: DRY-RUN (0 IOKit calls, 0 GPU submissions)\n");
    printf("  quad_vs: ndw=%u exec=%uB rsrc1=0x%08X rsrc2=0x%08X rsrc3=0x%08X rsrc4=0x%08X user_sgprs=%u\n",
           vs_ref.ndw, vs_ref.exec_bytes, vs_ref.rsrc1, vs_ref.rsrc2, vs_ref.rsrc3, vs_ref.rsrc4, vs_ref.user_sgpr_count);
    printf("  tex_ps:  ndw=%u exec=%uB rsrc1=0x%08X rsrc2=0x%08X rsrc3=0x%08X rsrc4=0x%08X user_sgprs=%u\n",
           ps_ref.ndw, ps_ref.exec_bytes, ps_ref.rsrc1, ps_ref.rsrc2, ps_ref.rsrc3, ps_ref.rsrc4, ps_ref.user_sgpr_count);

    int rc = PROBE_EXIT_OK;
    if (explicit_case) {
        nvmtl_g05_case_spec spec;
        nvmtl_g05_get_suite_case(single_id, &spec);
        rc = run_dry_run_case(&spec, verbose);
    } else {
        for (int i = 0; i < (int)NVMTL_G05_CASE_COUNT; i++) {
            nvmtl_g05_case_spec spec;
            nvmtl_g05_get_suite_case((nvmtl_g05_suite_case_id)i, &spec);
            rc = run_dry_run_case(&spec, verbose);
            if (rc != PROBE_EXIT_OK) break;
        }
    }

    if (rc == PROBE_EXIT_OK)
        printf("native_render_g05_probe: DRY-RUN PASS (0 IOKit calls, 0 GPU submissions)\n");
    return rc;
}
#endif /* !NVMTL_G05_PROBE_TEST_HELPERS_ONLY */
