/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_render_g1_runtime.c - Native Render G1a (Item 166): Runtime Opt-In
 * Offscreen Wiring, Graphics ABI v2 Compiler Hook, 5 GFX11 Hardware Invariant
 * Validators, Per-Encoder Metal Capture State, and Fail-Closed RADV Fallback Gate.
 *
 * Pure C11. Zero Objective-C, zero Vulkan, zero Mesa runtime, zero IOKit calls.
 * Compiles standalone under -std=c11 -Wall -Wextra -Werror with ASan+UBSan.
 */
#include "nvmtl_native_render_g1_runtime.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_air_nir_loader.h"
#include "nvmtl_pm4_compute.h"

/* Wave 18C W18C-NM2 (Item 273): shared GFX11 SPI_BARYC_CNTL whitelist. Binds to W18C-NM1's authoritative
 * header when present; the fallback keeps this translation unit standalone on origin/main. */
#if defined(__has_include)
#if __has_include("nvmtl_gfx11_spi_baryc.h")
#include "nvmtl_gfx11_spi_baryc.h"
#endif
#endif
#ifndef NVMTL_GFX11_SPI_BARYC_H
#define NVMTL_GFX11_SPI_BARYC_SAMPLE          0x00020000u
#define NVMTL_GFX11_SPI_BARYC_CENTER          0x00000000u
#define NVMTL_GFX11_SPI_BARYC_POS_FLOAT_MASK  0x00000F00u
#define NVMTL_GFX11_SPI_BARYC_VALID_MASK      0x00030000u
static inline __attribute__((unused)) int nvmtl_gfx11_spi_baryc_valid_1x_raw(uint32_t cntl) {
    return (cntl == NVMTL_GFX11_SPI_BARYC_SAMPLE ||
            cntl == NVMTL_GFX11_SPI_BARYC_CENTER) ? 1 : 0;
}
static inline int nvmtl_gfx11_spi_baryc_valid(uint32_t cntl, uint32_t spi_ps_input_ena) {
    if ((cntl & ~NVMTL_GFX11_SPI_BARYC_VALID_MASK) != 0u) return 0;
    if (cntl == NVMTL_GFX11_SPI_BARYC_SAMPLE) return 1;
    if (cntl == NVMTL_GFX11_SPI_BARYC_CENTER)
        return (spi_ps_input_ena & NVMTL_GFX11_SPI_BARYC_POS_FLOAT_MASK) != 0u;
    return 0;
}
#endif

/* Wave 15B (Item 264): keep the compiled-shader binding-map limits in lockstep with the AIR ABI/loader contract. */
_Static_assert(NVMTL_G1_MAX_TEX_SLOTS == NVMTL_AIR_NIR_MAX_TEX_SLOTS,
               "NVMTL_G1_MAX_TEX_SLOTS must match NVMTL_AIR_NIR_MAX_TEX_SLOTS");
_Static_assert(NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D == NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D,
               "texture slot kind 0 must match the AIR loader contract");
_Static_assert(NVMTL_G1_TEX_SLOT_KIND_SAMPLER == NVMTL_AIR_NIR_TEX_KIND_SAMPLER,
               "sampler slot kind 1 must match the AIR loader contract");

/* ---- Internal Helpers ------------------------------------------------------------------------------------------- */

static char *g1_rt_strdup(const char *s)
{
    if (!s) s = "";
    const size_t n = strlen(s) + 1u;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static const char *g1_rt_basename(const char *p)
{
    if (!p) return "";
    const char *slash = strrchr(p, '/');
    return slash ? slash + 1 : p;
}

static int g1_rt_canonical_va(uint64_t va)
{
    if (va == 0ull) return 0;
    const uint64_t upper = va >> 47;
    return (upper == 0ull || upper == 0x1FFFFull);
}

static int g1_rt_va_aligned(uint64_t va, uint32_t align)
{
    if (!g1_rt_canonical_va(va)) return 0;
    if (align > 1u && (va & ((uint64_t)align - 1ull)) != 0ull) return 0;
    return 1;
}

static int g1_rt_attr_ring_valid(uint64_t va, uint32_t bytes)
{
    if (!g1_rt_va_aligned(va, NVMTL_G1_ATTR_RING_ALIGN)) return 0;
    if ((uint32_t)(va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) return 0;
    if (bytes < NVMTL_G1_ATTR_RING_MIN_BYTES || bytes > NVMTL_G1_ATTR_RING_MAX_BYTES) return 0;
    if ((bytes & (NVMTL_G1_ATTR_RING_ALIGN - 1u)) != 0u) return 0;
    const uint64_t lo32 = va & 0xFFFFFFFFull;
    if (lo32 + (uint64_t)bytes > 0x100000000ull) return 0;
    return 1;
}

static uint32_t g1_rt_rd32(const uint8_t *p)
{
    uint32_t v = 0;
    memcpy(&v, p, sizeof v);
    return v;
}

/* ---- P5-2 (Item 173) WindowServer 2D Compositor Blend / Scissor / Format Encoders ------------------------------- */

int nvmtl_g1_runtime_mtl_write_mask_to_cb_target_mask(uint32_t mtl_write_mask, uint32_t *cb_target_mask_out)
{
    if (!cb_target_mask_out) return -1;
    if ((mtl_write_mask & ~0xFu) != 0u) {
        *cb_target_mask_out = 0u;
        return -1;
    }
    /* Metal MTLColorWriteMask: Alpha=1, Blue=2, Green=4, Red=8
     * GFX11 CB_TARGET_MASK:    Red=1,   Green=2, Blue=4, Alpha=8 (nibble 0). */
    const uint32_t cb_mask = ((mtl_write_mask & 8u) >> 3) |
                             ((mtl_write_mask & 4u) >> 1) |
                             ((mtl_write_mask & 2u) << 1) |
                             ((mtl_write_mask & 1u) << 3);
    *cb_target_mask_out = cb_mask;
    return 0;
}

static int g1_rt_is_dual_src_factor(uint32_t f)
{
    return (f >= NVMTL_G1_MTL_BLEND_SRC1_COLOR && f <= NVMTL_G1_MTL_BLEND_ONE_MINUS_SRC1_ALP);
}

static int g1_rt_is_const_color_factor(uint32_t f)
{
    return (f >= NVMTL_G1_MTL_BLEND_CONST_COLOR && f <= NVMTL_G1_MTL_BLEND_ONE_MINUS_CONST_ALP);
}

int nvmtl_g1_runtime_encode_blend_state(const nvmtl_g1_mtl_blend_desc *desc,
                                        nvmtl_g1_compositor_blend_regs *out)
{
    if (!desc || !out) return -1;
    memset(out, 0, sizeof *out);
    out->mode = NVMTL_G1_COMP_BLEND_UNSUPPORTED;

    if (desc->logic_op_enabled) return -1;

    uint32_t cb_target_mask = 0u;
    if (nvmtl_g1_runtime_mtl_write_mask_to_cb_target_mask(desc->mtl_write_mask, &cb_target_mask) != 0)
        return -1;

    const uint32_t cb_color_ctrl = NVMTL_S_028808_MODE(NVMTL_V_028808_CB_NORMAL) |
                                   NVMTL_S_028808_ROP3(NVMTL_V_028808_ROP3_COPY);

    if (!desc->blending_enabled) {
        out->mode = NVMTL_G1_COMP_BLEND_REPLACE;
        out->cb_blend0_control = 0u;
        out->cb_color_control = cb_color_ctrl;
        out->sx_mrt0_blend_opt =
            NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_BLEND_DISABLED) |
            NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_BLEND_DISABLED);
        out->cb_target_mask = cb_target_mask;
        return 0;
    }

    /* Fail closed on dual-source, constant blend color, and non-ADD operations (MIN/MAX/SUBTRACT). */
    if (g1_rt_is_dual_src_factor(desc->src_rgb) || g1_rt_is_dual_src_factor(desc->dst_rgb) ||
        g1_rt_is_dual_src_factor(desc->src_alpha) || g1_rt_is_dual_src_factor(desc->dst_alpha))
        return -1;
    if (g1_rt_is_const_color_factor(desc->src_rgb) || g1_rt_is_const_color_factor(desc->dst_rgb) ||
        g1_rt_is_const_color_factor(desc->src_alpha) || g1_rt_is_const_color_factor(desc->dst_alpha))
        return -1;
    if (desc->rgb_op != NVMTL_G1_MTL_BLEND_OP_ADD || desc->alpha_op != NVMTL_G1_MTL_BLEND_OP_ADD)
        return -1;

    /* 1. Source-over premultiplied: (ONE, ONE_MINUS_SRC_ALPHA, ADD) for RGB & Alpha. */
    if (desc->src_rgb == NVMTL_G1_MTL_BLEND_ONE &&
        desc->dst_rgb == NVMTL_G1_MTL_BLEND_ONE_MINUS_SRC_ALPHA &&
        desc->src_alpha == NVMTL_G1_MTL_BLEND_ONE &&
        desc->dst_alpha == NVMTL_G1_MTL_BLEND_ONE_MINUS_SRC_ALPHA) {
        out->mode = NVMTL_G1_COMP_BLEND_PREMUL_SRCOVER;
        out->cb_blend0_control =
            NVMTL_S_028780_COLOR_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
            NVMTL_S_028780_COLOR_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
            NVMTL_S_028780_COLOR_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
            NVMTL_S_028780_ALPHA_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
            NVMTL_S_028780_ALPHA_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
            NVMTL_S_028780_ALPHA_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
            NVMTL_S_028780_SEPARATE_ALPHA_BLEND(1u) |
            NVMTL_S_028780_ENABLE(1u);
        out->cb_color_control = cb_color_ctrl;
        out->sx_mrt0_blend_opt =
            NVMTL_S_028760_COLOR_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
            NVMTL_S_028760_COLOR_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
            NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD) |
            NVMTL_S_028760_ALPHA_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
            NVMTL_S_028760_ALPHA_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
            NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD);
        out->cb_target_mask = cb_target_mask;
        return 0;
    }

    /* 2. Straight alpha: RGB=(SRC_ALPHA, ONE_MINUS_SRC_ALPHA, ADD),
     *    Alpha=(ONE|SRC_ALPHA, ONE_MINUS_SRC_ALPHA, ADD). */
    if (desc->src_rgb == NVMTL_G1_MTL_BLEND_SRC_ALPHA &&
        desc->dst_rgb == NVMTL_G1_MTL_BLEND_ONE_MINUS_SRC_ALPHA &&
        (desc->src_alpha == NVMTL_G1_MTL_BLEND_ONE || desc->src_alpha == NVMTL_G1_MTL_BLEND_SRC_ALPHA) &&
        desc->dst_alpha == NVMTL_G1_MTL_BLEND_ONE_MINUS_SRC_ALPHA) {
        const uint32_t alpha_src = (desc->src_alpha == NVMTL_G1_MTL_BLEND_SRC_ALPHA)
                                       ? NVMTL_V_028780_BLEND_SRC_ALPHA
                                       : NVMTL_V_028780_BLEND_ONE;
        const uint32_t alpha_src_opt = (desc->src_alpha == NVMTL_G1_MTL_BLEND_SRC_ALPHA)
                                           ? NVMTL_V_028760_BLEND_OPT_PRESERVE_A1_IGNORE_A0
                                           : NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE;
        out->mode = NVMTL_G1_COMP_BLEND_STRAIGHT_ALPHA;
        out->cb_blend0_control =
            NVMTL_S_028780_COLOR_SRCBLEND(NVMTL_V_028780_BLEND_SRC_ALPHA) |
            NVMTL_S_028780_COLOR_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
            NVMTL_S_028780_COLOR_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
            NVMTL_S_028780_ALPHA_SRCBLEND(alpha_src) |
            NVMTL_S_028780_ALPHA_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
            NVMTL_S_028780_ALPHA_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
            NVMTL_S_028780_SEPARATE_ALPHA_BLEND(1u) |
            NVMTL_S_028780_ENABLE(1u);
        out->cb_color_control = cb_color_ctrl;
        out->sx_mrt0_blend_opt =
            NVMTL_S_028760_COLOR_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A1_IGNORE_A0) |
            NVMTL_S_028760_COLOR_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
            NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD) |
            NVMTL_S_028760_ALPHA_SRC_OPT(alpha_src_opt) |
            NVMTL_S_028760_ALPHA_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
            NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD);
        out->cb_target_mask = cb_target_mask;
        return 0;
    }

    /* 3. Additive: (ONE, ONE, ADD) for RGB & Alpha. */
    if (desc->src_rgb == NVMTL_G1_MTL_BLEND_ONE &&
        desc->dst_rgb == NVMTL_G1_MTL_BLEND_ONE &&
        desc->src_alpha == NVMTL_G1_MTL_BLEND_ONE &&
        desc->dst_alpha == NVMTL_G1_MTL_BLEND_ONE) {
        out->mode = NVMTL_G1_COMP_BLEND_ADDITIVE;
        out->cb_blend0_control =
            NVMTL_S_028780_COLOR_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
            NVMTL_S_028780_COLOR_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
            NVMTL_S_028780_COLOR_DESTBLEND(NVMTL_V_028780_BLEND_ONE) |
            NVMTL_S_028780_ALPHA_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
            NVMTL_S_028780_ALPHA_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
            NVMTL_S_028780_ALPHA_DESTBLEND(NVMTL_V_028780_BLEND_ONE) |
            NVMTL_S_028780_SEPARATE_ALPHA_BLEND(1u) |
            NVMTL_S_028780_ENABLE(1u);
        out->cb_color_control = cb_color_ctrl;
        out->sx_mrt0_blend_opt =
            NVMTL_S_028760_COLOR_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
            NVMTL_S_028760_COLOR_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
            NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD) |
            NVMTL_S_028760_ALPHA_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
            NVMTL_S_028760_ALPHA_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
            NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD);
        out->cb_target_mask = cb_target_mask;
        return 0;
    }

    return -1;
}

int nvmtl_g1_runtime_encode_scissor_regs(const nvmtl_g1_scissor *sc, uint32_t rt_w, uint32_t rt_h,
                                         nvmtl_g1_compositor_scissor_regs *out)
{
    if (!out || rt_w == 0u || rt_h == 0u ||
        rt_w > NVMTL_GFX11_RT_MAX_DIM || rt_h > NVMTL_GFX11_RT_MAX_DIM)
        return -1;
    memset(out, 0, sizeof *out);

    uint64_t x0 = sc ? (uint64_t)sc->x : 0ull;
    uint64_t y0 = sc ? (uint64_t)sc->y : 0ull;
    uint64_t x1 = sc ? ((uint64_t)sc->x + (uint64_t)sc->width) : (uint64_t)rt_w;
    uint64_t y1 = sc ? ((uint64_t)sc->y + (uint64_t)sc->height) : (uint64_t)rt_h;

    if (x0 > (uint64_t)rt_w) x0 = (uint64_t)rt_w;
    if (y0 > (uint64_t)rt_h) y0 = (uint64_t)rt_h;
    if (x1 > (uint64_t)rt_w) x1 = (uint64_t)rt_w;
    if (y1 > (uint64_t)rt_h) y1 = (uint64_t)rt_h;
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;

    out->x0 = (uint32_t)x0;
    out->y0 = (uint32_t)y0;
    out->x1 = (uint32_t)x1;
    out->y1 = (uint32_t)y1;
    out->pa_sc_generic_scissor_tl = NVMTL_G1_SCISSOR_TL(out->x0, out->y0);
    out->pa_sc_generic_scissor_br = NVMTL_G1_SCISSOR_BR(out->x1, out->y1);
    out->is_empty = (out->x1 <= out->x0 || out->y1 <= out->y0) ? 1 : 0;
    return 0;
}

int nvmtl_g1_runtime_encode_cb0_format(nvmtl_g1_pixel_format fmt,
                                       uint32_t spi_shader_col_format,
                                       nvmtl_g1_compositor_cb0_format_regs *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof *out);

    uint32_t num_type = NVMTL_G1_V_028C70_NUMBER_UNORM;
    uint32_t comp_swap = NVMTL_V_028C70_SWAP_STD;
    int is_srgb = 0;
    int is_bgra = 0;

    switch (fmt) {
    case NVMTL_G1_FMT_BGRA8_UNORM:
        num_type = NVMTL_G1_V_028C70_NUMBER_UNORM;
        comp_swap = NVMTL_V_028C70_SWAP_ALT;
        is_bgra = 1;
        break;
    case NVMTL_G1_FMT_RGBA8_UNORM:
        num_type = NVMTL_G1_V_028C70_NUMBER_UNORM;
        comp_swap = NVMTL_V_028C70_SWAP_STD;
        break;
    case NVMTL_G1_FMT_BGRA8_SRGB:
        num_type = NVMTL_G1_V_028C70_NUMBER_SRGB;
        comp_swap = NVMTL_V_028C70_SWAP_ALT;
        is_srgb = 1;
        is_bgra = 1;
        break;
    case NVMTL_G1_FMT_RGBA8_SRGB:
        num_type = NVMTL_G1_V_028C70_NUMBER_SRGB;
        comp_swap = NVMTL_V_028C70_SWAP_STD;
        is_srgb = 1;
        break;
    default:
        return -1;
    }

    const int is_fp16 = ((spi_shader_col_format & 0xFu) == NVMTL_V_028714_SPI_SHADER_FP16_ABGR);
    out->cb_color0_info = NVMTL_S_028C70_FORMAT_GFX11(NVMTL_G1_V_028C70_COLOR_8_8_8_8) |
                          NVMTL_S_028C70_NUMBER_TYPE(num_type) |
                          NVMTL_S_028C70_COMP_SWAP(comp_swap) |
                          NVMTL_S_028C70_BLEND_CLAMP(1u) |
                          NVMTL_S_028C70_SIMPLE_FLOAT(1u);
    out->sx_ps_downconvert = is_fp16 ? NVMTL_G1_V_028754_SX_RT_EXPORT_8_8_8_8
                                     : NVMTL_G1_V_028754_SX_RT_EXPORT_NO_CONV;
    /* Per Mesa ac_formats.c:881: NUMBER_SRGB leaves sx_blend_opt_epsilon == 0. */
    out->sx_blend_opt_epsilon = (is_fp16 && !is_srgb) ? NVMTL_G1_V_028758_8BIT_FORMAT_0_5 : 0u;
    out->is_srgb = is_srgb;
    out->is_bgra = is_bgra;
    return 0;
}

/* ---- Runtime Gate ---------------------------------------------------------------------------------------------- */

static pthread_mutex_t g1_rt_gate_lock = PTHREAD_MUTEX_INITIALIZER;
static nvmtl_g1_runtime_gate g1_rt_gate = {
    .gate = { .gate_refusal_mask = NVMTL_G1_FB_GATE_DISABLED },
    .active = 0,
    .process = "unknown"
};
int nvmtl_g1_runtime_state_cached = -1;

int nvmtl_g1_runtime_parse_gate(const char *progname,
                                const char *backend_env,
                                const char *allow_proc_env,
                                const char *kill_switch_env,
                                const char *allow_g1b_env,
                                nvmtl_g1_runtime_gate *out)
{
    if (!out) return 0;
    memset(out, 0, sizeof *out);

    const char *base = g1_rt_basename(progname);
    if (!base || !base[0]) base = "unknown";
    size_t n = strlen(base);
    if (n >= sizeof out->process) n = sizeof out->process - 1u;
    memcpy(out->process, base, n);
    out->process[n] = '\0';

    const int allow_g1b = (allow_g1b_env && strcmp(allow_g1b_env, "1") == 0) ? 1 : 0;
    nvmtl_g1_parse_gate_env(base, backend_env, allow_proc_env, kill_switch_env, allow_g1b, &out->gate);

    /* Strict runtime opt-in contract (stricter than the shadow profiler parser):
     *   backend must be exact "native" (requested & effective),
     *   kill switch must not be active,
     *   allowlist must be valid, non-empty, and explicitly match the exact process basename. */
    const int ok = (out->gate.requested_mode == NVMTL_G1_BACKEND_NATIVE) &&
                   (out->gate.effective_mode == NVMTL_G1_BACKEND_NATIVE) &&
                   !out->gate.kill_switch_active &&
                   !out->gate.allowlist_invalid &&
                   out->gate.n_allowed_procs > 0u &&
                   out->gate.process_allowed == 1;
    if (!ok) {
        out->active = 0;
        out->gate.effective_mode = NVMTL_G1_BACKEND_RADV;
        out->gate.gate_refusal_mask |= NVMTL_G1_FB_GATE_DISABLED;
        return 0;
    }
    out->active = 1;
    out->gate.gate_refusal_mask = NVMTL_G1_FB_NONE;
    return 1;
}

void nvmtl_g1_runtime_configure(const char *progname,
                                const char *backend_env,
                                const char *allow_proc_env,
                                const char *kill_switch_env,
                                const char *allow_g1b_env,
                                int reset_stats)
{
    nvmtl_g1_runtime_gate rg;
    const int active = nvmtl_g1_runtime_parse_gate(progname, backend_env, allow_proc_env,
                                                   kill_switch_env, allow_g1b_env, &rg);
    pthread_mutex_lock(&g1_rt_gate_lock);
    g1_rt_gate = rg;
    __atomic_store_n(&nvmtl_g1_runtime_state_cached, active ? 1 : 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g1_rt_gate_lock);
    if (reset_stats) nvmtl_g1_runtime_stats_reset();
}

int nvmtl_g1_runtime_init_from_env(void)
{
    const int cached = __atomic_load_n(&nvmtl_g1_runtime_state_cached, __ATOMIC_ACQUIRE);
    if (cached >= 0) return cached;

    const char *prog = getprogname();
    const char *backend = getenv(NVMTL_G1_ENV_RENDER_BACKEND);
    const char *allow = getenv(NVMTL_G1_ENV_ALLOW_PROC);
    const char *kill = getenv(NVMTL_G1_ENV_KILL_SWITCH);
    const char *g1b = getenv(NVMTL_G1_ENV_ALLOW_G1B);

    nvmtl_g1_runtime_gate rg;
    const int active = nvmtl_g1_runtime_parse_gate(prog, backend, allow, kill, g1b, &rg);
    pthread_mutex_lock(&g1_rt_gate_lock);
    g1_rt_gate = rg;
    __atomic_store_n(&nvmtl_g1_runtime_state_cached, active ? 1 : 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g1_rt_gate_lock);
    return active;
}

void nvmtl_g1_runtime_reset_cache(void)
{
    __atomic_store_n(&nvmtl_g1_runtime_state_cached, -1, __ATOMIC_RELEASE);
}

void nvmtl_g1_runtime_gate_get(nvmtl_g1_runtime_gate *out)
{
    if (!out) return;
    pthread_mutex_lock(&g1_rt_gate_lock);
    *out = g1_rt_gate;
    pthread_mutex_unlock(&g1_rt_gate_lock);
}

/* ---- Structured Telemetry Counters ------------------------------------------------------------------------------ */

static uint64_t g1_rt_st_attempts;
static uint64_t g1_rt_st_hits;
static uint64_t g1_rt_st_fallbacks;
static uint64_t g1_rt_st_air_attempts;
static uint64_t g1_rt_st_air_hits;
static uint64_t g1_rt_st_air_fallbacks;
static uint64_t g1_rt_st_fb_hist[NVMTL_G1_FB_REASON_COUNT];

void nvmtl_g1_runtime_stats_reset(void)
{
    __atomic_store_n(&g1_rt_st_attempts, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g1_rt_st_hits, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g1_rt_st_fallbacks, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g1_rt_st_air_attempts, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g1_rt_st_air_hits, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g1_rt_st_air_fallbacks, 0ull, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < (uint32_t)NVMTL_G1_FB_REASON_COUNT; i++)
        __atomic_store_n(&g1_rt_st_fb_hist[i], 0ull, __ATOMIC_RELEASE);
}

void nvmtl_g1_runtime_stats_get(nvmtl_g1_runtime_stats *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->native_render_attempts = __atomic_load_n(&g1_rt_st_attempts, __ATOMIC_ACQUIRE);
    out->native_render_hits = __atomic_load_n(&g1_rt_st_hits, __ATOMIC_ACQUIRE);
    out->native_render_fallbacks = __atomic_load_n(&g1_rt_st_fallbacks, __ATOMIC_ACQUIRE);
    out->graphics_air_nir_attempts = __atomic_load_n(&g1_rt_st_air_attempts, __ATOMIC_ACQUIRE);
    out->graphics_air_nir_hits = __atomic_load_n(&g1_rt_st_air_hits, __ATOMIC_ACQUIRE);
    out->graphics_air_nir_fallbacks = __atomic_load_n(&g1_rt_st_air_fallbacks, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < (uint32_t)NVMTL_G1_FB_REASON_COUNT; i++)
        out->fallback_reason_hist[i] = __atomic_load_n(&g1_rt_st_fb_hist[i], __ATOMIC_ACQUIRE);
}

void nvmtl_g1_runtime_note_attempt_hit(void)
{
    (void)__atomic_fetch_add(&g1_rt_st_hits, 1ull, __ATOMIC_RELAXED);
}

void nvmtl_g1_runtime_note_attempt_fallback(uint64_t fallback_mask)
{
    (void)__atomic_fetch_add(&g1_rt_st_fallbacks, 1ull, __ATOMIC_RELAXED);
    uint64_t m = fallback_mask;
    for (uint32_t i = 0; i < (uint32_t)NVMTL_G1_FB_REASON_COUNT && m != 0ull; i++, m >>= 1) {
        if ((m & 1ull) != 0ull)
            (void)__atomic_fetch_add(&g1_rt_st_fb_hist[i], 1ull, __ATOMIC_RELAXED);
    }
}

void nvmtl_g1_runtime_note_attempt_refusal(uint64_t fallback_mask)
{
    (void)__atomic_fetch_add(&g1_rt_st_attempts, 1ull, __ATOMIC_RELAXED);
    nvmtl_g1_runtime_note_attempt_fallback(fallback_mask);
}

static size_t g1_rt_append(char *buf, size_t cap, size_t off, const char *fmt, ...)
{
    if (!buf || cap == 0u) return 0u;
    if (off >= cap) return cap - 1u;
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(buf + off, cap - off, fmt, ap);
    va_end(ap);
    if (n < 0) {
        buf[cap - 1u] = '\0';
        return cap - 1u;
    }
    const size_t un = (size_t)n;
    if (off + un >= cap) return cap - 1u;
    return off + un;
}

size_t nvmtl_g1_runtime_format_stats(const nvmtl_g1_runtime_stats *st, char *buf, size_t buf_len)
{
    if (!buf || buf_len == 0u) return 0u;
    buf[0] = '\0';
    if (!st) return 0u;
    size_t off = 0u;
    off = g1_rt_append(buf, buf_len, off,
                       "native_render_attempts=%llu native_render_hits=%llu native_render_fallbacks=%llu "
                       "graphics_air_nir_attempts=%llu graphics_air_nir_hits=%llu graphics_air_nir_fallbacks=%llu",
                       (unsigned long long)st->native_render_attempts,
                       (unsigned long long)st->native_render_hits,
                       (unsigned long long)st->native_render_fallbacks,
                       (unsigned long long)st->graphics_air_nir_attempts,
                       (unsigned long long)st->graphics_air_nir_hits,
                       (unsigned long long)st->graphics_air_nir_fallbacks);
    for (uint32_t i = 0; i < (uint32_t)NVMTL_G1_FB_REASON_COUNT; i++) {
        if (st->fallback_reason_hist[i] != 0ull) {
            off = g1_rt_append(buf, buf_len, off, " fallback_reason_hist_%u=%llu", i,
                               (unsigned long long)st->fallback_reason_hist[i]);
        }
    }
    return off;
}

/* ---- Graphics ABI v2 Compiler Hook & Compiled Shader Metadata --------------------------------------------------- */

static pthread_mutex_t g1_rt_hook_lock = PTHREAD_MUTEX_INITIALIZER;
static nvmtl_g1_runtime_gfx_compile_fn g1_rt_gfx_hook;
static void *g1_rt_gfx_hook_ctx;

void nvmtl_g1_runtime_set_graphics_compiler_hook(nvmtl_g1_runtime_gfx_compile_fn fn, void *ctx)
{
    pthread_mutex_lock(&g1_rt_hook_lock);
    g1_rt_gfx_hook = fn;
    g1_rt_gfx_hook_ctx = ctx;
    pthread_mutex_unlock(&g1_rt_hook_lock);
}

void nvmtl_g1_runtime_compiled_shader_free(nvmtl_g1_runtime_compiled_shader *s)
{
    if (!s) return;
    free(s->isa);
    memset(s, 0, sizeof *s);
}

/* Copy a Graphics ABI v2 compile result into the driver's compiled-shader view. */
static int g1_rt_convert_graphics_result(const nullarc_air_nir_graphics_result_t *res, uint32_t stage,
                                         nvmtl_g1_runtime_compiled_shader *out)
{
    if (!res || !out) return -1;
    if (!res->isa || res->isa_bytes == 0u || (res->isa_bytes & 3u) != 0u ||
        res->isa_bytes > (size_t)UINT32_MAX) return -1;

    uint8_t *copy = (uint8_t *)malloc(res->isa_bytes);
    if (!copy) return -1;
    memcpy(copy, res->isa, res->isa_bytes);
    memset(out, 0, sizeof *out);
    out->isa = copy;
    out->isa_bytes = (uint32_t)res->isa_bytes;
    out->stage = stage;
    out->wave_size = res->wave_size;
    out->rsrc1 = res->rsrc1;
    out->rsrc2 = res->rsrc2;
    out->rsrc3 = res->rsrc3;
    out->rsrc4 = res->rsrc4;
    out->scratch_bytes_per_wave = res->scratch_bytes_per_wave;
    out->user_sgprs = res->user_sgprs;
    out->desc_table_sgpr_offset = res->desc_table_sgpr_offset;
    out->attr_ring_sgpr_offset = res->attr_ring_sgpr_offset;
    out->num_inputs = res->num_inputs;
    out->num_outputs = res->num_outputs;
    out->has_discard = res->has_discard;
    out->has_textures = res->has_textures;
    out->n_textures = res->n_textures;
    out->n_samplers = res->n_samplers;
    out->spi_vs_out_config = res->spi_vs_out_config;
    out->spi_shader_pos_format = res->spi_shader_pos_format;
    out->pa_cl_vs_out_cntl = res->pa_cl_vs_out_cntl;
    out->vs_param_exports = res->vs_param_exports;
    out->vs_has_attr_ring = res->vs_has_attr_ring;
    out->spi_ps_input_ena = res->spi_ps_input_ena;
    out->spi_ps_input_addr = res->spi_ps_input_addr;
    out->spi_ps_in_control = res->spi_ps_in_control;
    out->spi_shader_col_format = res->spi_shader_col_format;
    out->cb_shader_mask = res->cb_shader_mask;
    out->spi_baryc_cntl = res->spi_baryc_cntl;
    out->db_shader_control = res->db_shader_control;
    out->spi_ps_input_cntl_count = res->spi_ps_input_cntl_count;
    uint32_t n_cntl = res->spi_ps_input_cntl_count;
    if (n_cntl > NVMTL_G1_MAX_PS_INPUT_CNTL) n_cntl = NVMTL_G1_MAX_PS_INPUT_CNTL;
    for (uint32_t i = 0; i < n_cntl; i++)
        out->spi_ps_input_cntl[i] = res->spi_ps_input_cntl[i];
    out->arg_abi = res->arg_abi;
    out->arg_buffer_bytes = res->arg_buffer_bytes;
    out->n_buffers = res->n_buffers;
    out->n_scalars = res->n_scalars;
    out->n_arg_slots = res->n_arg_slots;
    out->has_base_instance_slot = 0u;
    for (uint32_t i = 0; i < res->n_arg_slots && i < NULLARC_AIR_NIR_MAX_SLOTS; i++)
        if (res->arg_slots[i].kind == NULLARC_AIR_NIR_SLOT_BASE_INSTANCE)
            out->has_base_instance_slot = 1u;
    return 0;
}

/* Thread-local diagnostic populated by g1_rt_loader_compile() / g1_rt_compile_impl() so callers
 * (including G2 refusal telemetry/logging) never lose the underlying Graphics ABI v2 loader error. */
static _Thread_local char g1_rt_tls_compile_err[NULLARC_AIR_NIR_DIAG_MAX];

const char *nvmtl_g1_runtime_last_compile_error(void)
{
    return g1_rt_tls_compile_err;
}

static void g1_rt_set_compile_err(const char *fmt, ...)
{
    if (!fmt) {
        g1_rt_tls_compile_err[0] = '\0';
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(g1_rt_tls_compile_err, sizeof g1_rt_tls_compile_err, fmt, ap);
    va_end(ap);
    g1_rt_tls_compile_err[sizeof g1_rt_tls_compile_err - 1u] = '\0';
}

/* Wave 18C W18C-NM2 (Item 273): thread-local formatted validator error so PS invariant failures can carry
 * exact SPI_BARYC_CNTL/SPI_PS_INPUT_ENA hex values without clobbering the compile error buffer. */
static _Thread_local char g1_rt_tls_validate_err[256];

static const char *g1_rt_validate_errf(const char *fmt, ...)
{
    if (!fmt) {
        g1_rt_tls_validate_err[0] = '\0';
        return g1_rt_tls_validate_err;
    }
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(g1_rt_tls_validate_err, sizeof g1_rt_tls_validate_err, fmt, ap);
    va_end(ap);
    g1_rt_tls_validate_err[sizeof g1_rt_tls_validate_err - 1u] = '\0';
    return g1_rt_tls_validate_err;
}

/* Loader-backed Graphics ABI v2 compile (never invokes the injectable test hook). When allow_g2_air_nir is
 * non-zero, uses the Wave 9A G2 bridge entry point, which admits NVMTL_RENDER_G2_AIR_NIR=1 in addition to
 * NVMTL_AIR_GRAPHICS_COMPILER=nir. Both paths fail closed on any refusal.
 * Wave 16 W16-NM3 (Item 266): when function-constant specializations are supplied, forwards them through the
 * existing `_ex` Graphics ABI v2 entry points; the loader's NVMTL_AIR_COMPILER_FC=1 gate still applies and any
 * FC refusal falls back fail-closed with zero dlopen on the default path. */
static int g1_rt_loader_compile(const char *air, uint32_t stage, int allow_textures, int allow_g2_air_nir,
                                const nullarc_air_nir_fc_spec_t *fc_specs, uint32_t fc_spec_count,
                                const char *fc_spec_str,
                                nvmtl_g1_runtime_compiled_shader *out)
{
    g1_rt_tls_compile_err[0] = '\0';
    if (!air || !out) {
        g1_rt_set_compile_err("null AIR or output pointer");
        return -1;
    }
    memset(out, 0, sizeof *out);

    nvmtl_air_nir_graphics_opts opts;
    memset(&opts, 0, sizeof opts);
    opts.stage = stage;
    opts.wave_size = 32u;
    opts.flags = allow_textures ? NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES : 0u;

    nullarc_air_nir_graphics_result_t res;
    memset(&res, 0, sizeof res);
    char err[NULLARC_AIR_NIR_DIAG_MAX];
    err[0] = '\0';
    const int has_fc = (fc_specs != NULL) || (fc_spec_count > 0u) || (fc_spec_str != NULL);
    int rc;
    if (has_fc) {
        rc = allow_g2_air_nir
                 ? nvmtl_air_nir_compile_graphics_g2_ex(air, &opts, fc_specs, fc_spec_count, fc_spec_str,
                                                        &res, err, sizeof err)
                 : nvmtl_air_nir_compile_graphics_ex(air, &opts, fc_specs, fc_spec_count, fc_spec_str,
                                                     &res, err, sizeof err);
    } else {
        rc = allow_g2_air_nir
                 ? nvmtl_air_nir_compile_graphics_g2(air, &opts, &res, err, sizeof err)
                 : nvmtl_air_nir_compile_graphics(air, &opts, &res, err, sizeof err);
    }
    if (rc != NULLARC_AIR_NIR_OK || res.reason != NULLARC_AIR_NIR_GFX_REASON_OK) {
        const char *detail = err[0] ? err : (res.diagnostic[0] ? res.diagnostic : "");
        if (detail[0])
            g1_rt_set_compile_err("loader rc=%d reason=%u: %s", rc, res.reason, detail);
        else
            g1_rt_set_compile_err("loader rc=%d reason=%u", rc, res.reason);
        nvmtl_air_nir_graphics_result_free(&res);
        return -1;
    }
    const int conv = g1_rt_convert_graphics_result(&res, stage, out);
    nvmtl_air_nir_graphics_result_free(&res);
    if (conv != 0) {
        g1_rt_set_compile_err("graphics compile result conversion failed");
        nvmtl_g1_runtime_compiled_shader_free(out);
        return -1;
    }

    /* Wave 15B (Item 264): recover the Metal binding indices the Graphics ABI v2 result does not carry. The dense
     * compiler buffer/texture/sampler slots are mapped back to [[buffer(N)]] / [[texture(N)]] / [[sampler(N)]] from
     * the AIR metadata; malformed metadata or any disagreement with the compiled counts fails closed. */
    nvmtl_air_nir_gfx_binding_map bmap;
    char berr[160];
    berr[0] = '\0';
    if (!nvmtl_air_nir_parse_graphics_bindings(air, stage, out->n_buffers, out->n_textures,
                                               out->n_samplers, &bmap, berr, sizeof berr)) {
        g1_rt_set_compile_err("graphics AIR binding metadata rejected: %s",
                              berr[0] ? berr : "invalid or disagrees with the compiled layout");
        nvmtl_g1_runtime_compiled_shader_free(out);
        return -1;
    }
    out->has_binding_map = 1u;
    out->buffer_unused_mask = bmap.buffer_unused_mask;
    memcpy(out->buffer_binding, bmap.buffer_binding, sizeof out->buffer_binding);
    out->tex_slot_count = bmap.n_tex_slots;
    for (uint32_t i = 0u; i < bmap.n_tex_slots && i < NVMTL_G1_MAX_TEX_SLOTS; i++) {
        out->tex_slots[i].kind = bmap.tex_slots[i].kind;
        out->tex_slots[i].metal_index = bmap.tex_slots[i].metal_index;
    }
    return 0;
}

/* Default Graphics ABI v2 compiler hook: calls nvmtl_air_nir_compile_graphics(), which is itself
 * default-OFF (requires NVMTL_AIR_GRAPHICS_COMPILER=nir) and never dlopens when not selected. */
static int g1_rt_default_compile(const char *air, uint32_t stage, int allow_textures,
                                 nvmtl_g1_runtime_compiled_shader *out, void *ctx)
{
    (void)ctx;
    return g1_rt_loader_compile(air, stage, allow_textures, 0, NULL, 0u, NULL, out);
}

static int g1_rt_compile_impl(const char *air, uint32_t stage, int allow_textures,
                              int allow_g2_air_nir, int use_hook,
                              const nullarc_air_nir_fc_spec_t *fc_specs, uint32_t fc_spec_count,
                              const char *fc_spec_str,
                              nvmtl_g1_runtime_compiled_shader *out)
{
    g1_rt_tls_compile_err[0] = '\0';
    (void)__atomic_fetch_add(&g1_rt_st_air_attempts, 1ull, __ATOMIC_RELAXED);
    if (!air || !air[0] || !out ||
        (stage != NULLARC_AIR_NIR_STAGE_VERTEX && stage != NULLARC_AIR_NIR_STAGE_FRAGMENT)) {
        if (out) memset(out, 0, sizeof *out);
        g1_rt_set_compile_err("invalid stage or empty AIR");
        (void)__atomic_fetch_add(&g1_rt_st_air_fallbacks, 1ull, __ATOMIC_RELAXED);
        return -1;
    }
    memset(out, 0, sizeof *out);

    int rc;
    if (use_hook) {
        pthread_mutex_lock(&g1_rt_hook_lock);
        nvmtl_g1_runtime_gfx_compile_fn fn = g1_rt_gfx_hook;
        void *ctx = g1_rt_gfx_hook_ctx;
        pthread_mutex_unlock(&g1_rt_hook_lock);
        rc = fn ? fn(air, stage, allow_textures, out, ctx)
                : g1_rt_default_compile(air, stage, allow_textures, out, NULL);
    } else {
        rc = g1_rt_loader_compile(air, stage, allow_textures, allow_g2_air_nir,
                                  fc_specs, fc_spec_count, fc_spec_str, out);
    }
    if (rc != 0 || !out->isa || out->isa_bytes == 0u || (out->isa_bytes & 3u) != 0u) {
        if (g1_rt_tls_compile_err[0] == '\0') {
            if (rc != 0)
                g1_rt_set_compile_err("graphics compile hook failed (rc=%d)", rc);
            else
                g1_rt_set_compile_err("compiled ISA empty or misaligned (bytes=%u)", out->isa_bytes);
        }
        nvmtl_g1_runtime_compiled_shader_free(out);
        (void)__atomic_fetch_add(&g1_rt_st_air_fallbacks, 1ull, __ATOMIC_RELAXED);
        return -1;
    }
    out->stage = stage;

    const char *verr = NULL;
    const int vok = (stage == NULLARC_AIR_NIR_STAGE_VERTEX)
                        ? nvmtl_g1_runtime_validate_vs(out, &verr)
                        : nvmtl_g1_runtime_validate_ps(out, &verr);
    if (vok != 0) {
        g1_rt_set_compile_err("%s", verr ? verr : "GFX11 shader invariant failed");
        nvmtl_g1_runtime_compiled_shader_free(out);
        (void)__atomic_fetch_add(&g1_rt_st_air_fallbacks, 1ull, __ATOMIC_RELAXED);
        return -1;
    }
    (void)__atomic_fetch_add(&g1_rt_st_air_hits, 1ull, __ATOMIC_RELAXED);
    return 0;
}

int nvmtl_g1_runtime_compile_graphics_air(const char *air, uint32_t stage, int allow_textures,
                                          nvmtl_g1_runtime_compiled_shader *out)
{
    return g1_rt_compile_impl(air, stage, allow_textures, 0, 1, NULL, 0u, NULL, out);
}

int nvmtl_g1_runtime_compile_graphics_air_direct(const char *air, uint32_t stage, int allow_textures,
                                                 int allow_g2_air_nir,
                                                 nvmtl_g1_runtime_compiled_shader *out)
{
    return g1_rt_compile_impl(air, stage, allow_textures, allow_g2_air_nir, 0, NULL, 0u, NULL, out);
}

/* Wave 16 W16-NM3 (Item 266): additive function-constant forwarding wrapper. Always routes through the direct
 * Graphics ABI v2 loader (never the injectable test hook). Non-empty FC specs require the loader's
 * NVMTL_AIR_COMPILER_FC=1 / NVMTL_AIR_COMPILER_PHASE15=1 opt-in; any refusal returns -1 fail-closed. */
int nvmtl_g1_runtime_compile_graphics_air_fc(const char *air, uint32_t stage, int allow_textures,
                                             int allow_g2_air_nir,
                                             const nullarc_air_nir_fc_spec_t *fc_specs, uint32_t fc_spec_count,
                                             const char *fc_spec_str,
                                             nvmtl_g1_runtime_compiled_shader *out)
{
    if (fc_spec_count > 0u && !fc_specs) {
        if (out) memset(out, 0, sizeof *out);
        g1_rt_set_compile_err("function constant specs pointer is null with non-zero count");
        return -1;
    }
    return g1_rt_compile_impl(air, stage, allow_textures, allow_g2_air_nir, 0,
                              fc_specs, fc_spec_count, fc_spec_str, out);
}

/* Pure FC opt-in gate mirror. Wave 18B (Item 272): delegate to the loader's single FC gate so G1 and G2
 * have identical fail-closed semantics: NVMTL_AIR_COMPILER_FC exact "1" opts in, exact "0" strictly
 * overrides NVMTL_AIR_COMPILER_PHASE15=1, otherwise PHASE15 exact "1" opts in; default OFF. */
int nvmtl_g1_runtime_fc_optin_enabled(const char *fc_env, const char *phase15_env)
{
    return nvmtl_air_nir_fc_selected(phase15_env, fc_env);
}

/* ---- GFX11 Hardware Invariant Validators ------------------------------------------------------------------------ */

int nvmtl_g1_runtime_spi_ps_input_valid(uint32_t v)
{
    if ((v & NVMTL_G1_SPI_PS_BARYC_OR_STIPPLE_MASK) == 0u) return 0;
    if ((v & NVMTL_G1_SPI_PS_POS_W_FLOAT_ENA) != 0u &&
        (v & NVMTL_G1_SPI_PS_PERSP_ANY_MASK) == 0u)
        return 0;
    return 1;
}

int nvmtl_g1_runtime_expected_ge_pc_alloc(uint32_t vs_rsrc4, uint32_t *out)
{
    if (!out) return -1;
    const uint32_t late_alloc = (vs_rsrc4 >> 16) & 0x7Fu;
    if (late_alloc != 0u) {
        *out = NVMTL_S_030980_OVERSUB_EN(1u) | NVMTL_S_030980_NUM_PC_LINES(255u);
    } else {
        *out = 0u;
    }
    return 0;
}

static int g1_rt_scratch_consistent(uint32_t rsrc2, uint32_t scratch_bytes_per_wave)
{
    const int en = ((rsrc2 & NVMTL_G1_RSRC2_SCRATCH_EN) != 0u);
    if (en) {
        if (scratch_bytes_per_wave == 0u) return 0;
        if ((scratch_bytes_per_wave & (NVMTL_G1_SCRATCH_WAVESIZE_GRANULARITY - 1u)) != 0u) return 0;
    } else if (scratch_bytes_per_wave != 0u) {
        return 0;
    }
    return 1;
}

int nvmtl_g1_runtime_validate_vs(const nvmtl_g1_runtime_compiled_shader *vs, const char **err)
{
    if (err) *err = NULL;
    if (!vs) { if (err) *err = "null VS"; return -1; }
    if (vs->wave_size != 32u) { if (err) *err = "VS not Wave32"; return -1; }
    if (!vs->isa || vs->isa_bytes < 8u || (vs->isa_bytes & 3u) != 0u) {
        if (err) *err = "VS ISA empty or misaligned";
        return -1;
    }
    const uint32_t first = g1_rt_rd32(vs->isa);
    const uint32_t last = g1_rt_rd32(vs->isa + (vs->isa_bytes - 4u));
    /* Classic NGG-VS (no [[stage_in]] vertex inputs, <=1 buffer BDA, 0 scalars) starts with the
     * s_mov_b32 ring_offsets prefix (0xBE8E010C). Multi-buffer / [[stage_in]] VS layouts place
     * the attribute ring or vertex-input table differently and ACO emits a different prologue.
     * A 0-buffer NGG-VS with an exported attribute-ring V# (Wave 14 fullscreen resolve VS) has no
     * ring_offsets prefix because s[0:1] carry the ring V#; ACO emits 0xBFB50003 there. Keep every
     * other 0-buffer prologue fail-closed so the classic prefix invariant still rejects bad ISA. */
    const int zero_buf_ngg = (vs->num_inputs == 0u && vs->n_buffers == 0u &&
                              vs->n_scalars == 0u && first == 0xBFB50003u);
    /* Wave 17B (Item 269): a VS declaring the Phase 18 base_instance USER_DATA slot places its
     * prologue moves differently (mirrors nvmtl_air_nir_gfx_layout.c gl_check_isa): skip the classic
     * s[0:1] ring_offsets prefix invariant instead of rejecting a valid base_instance shader. */
    const int classic_ngg = (vs->num_inputs == 0u && vs->n_buffers <= 1u &&
                             vs->n_scalars == 0u && !zero_buf_ngg && !vs->has_base_instance_slot);
    if (classic_ngg && first != NVMTL_G1_NGG_VS_SGPR_PREFIX_DW0) {
        if (err) *err = "NGG-VS ISA missing s[0:1] ring_offsets prefix";
        return -1;
    }
    if (last != NVMTL_GFX11_S_ENDPGM) {
        if (err) *err = "VS ISA missing s_endpgm terminator";
        return -1;
    }
    if (vs->user_sgprs > NVMTL_G1_EXEC_MAX_USER_SGPRS) {
        if (err) *err = "VS user_sgprs exceeds 16";
        return -1;
    }
    if ((vs->spi_shader_pos_format & 0xFu) == 0u) {
        if (err) *err = "VS SPI_SHADER_POS_FORMAT zero";
        return -1;
    }
    if (vs->vs_param_exports > 32u) {
        if (err) *err = "VS param exports exceeds 32";
        return -1;
    }
    if (!g1_rt_scratch_consistent(vs->rsrc2, vs->scratch_bytes_per_wave)) {
        if (err) *err = "VS scratch metadata inconsistent with RSRC2.SCRATCH_EN";
        return -1;
    }
    if (vs->arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT && vs->arg_abi != NULLARC_AIR_NIR_LAYOUT_ARG_TABLE) {
        if (err) *err = "VS invalid arg_abi";
        return -1;
    }
    if (vs->vs_has_attr_ring && vs->user_sgprs < 4u) {
        if (err) *err = "VS attr-ring V# requires >= 4 user SGPRs";
        return -1;
    }
    return 0;
}

int nvmtl_g1_runtime_validate_ps(const nvmtl_g1_runtime_compiled_shader *ps, const char **err)
{
    if (err) *err = NULL;
    if (!ps) { if (err) *err = "null PS"; return -1; }
    if (ps->wave_size != 32u) { if (err) *err = "PS not Wave32"; return -1; }
    if (!ps->isa || ps->isa_bytes < 4u || (ps->isa_bytes & 3u) != 0u) {
        if (err) *err = "PS ISA empty or misaligned";
        return -1;
    }
    const uint32_t n_dw = ps->isa_bytes / 4u;
    for (uint32_t i = 0; i < n_dw; i++) {
        if (g1_rt_rd32(ps->isa + (size_t)i * 4u) == NVMTL_G1_UNCONDITIONAL_DISCARD_DW) {
            if (err) *err = "PS ISA contains unconditional discard (exec_lo = 0)";
            return -1;
        }
    }
    const uint32_t last = g1_rt_rd32(ps->isa + (ps->isa_bytes - 4u));
    if (last != NVMTL_GFX11_S_ENDPGM) {
        if (err) *err = "PS ISA missing s_endpgm terminator";
        return -1;
    }
    if (ps->user_sgprs > NVMTL_G1_EXEC_MAX_USER_SGPRS) {
        if (err) *err = "PS user_sgprs exceeds 16";
        return -1;
    }
    if (!nvmtl_g1_runtime_spi_ps_input_valid(ps->spi_ps_input_ena) ||
        !nvmtl_g1_runtime_spi_ps_input_valid(ps->spi_ps_input_addr)) {
        if (err) *err = "PS SPI_PS_INPUT_ENA/ADDR violates Mesa GFX11 invariant";
        return -1;
    }
    /* Wave 18C W18C-NM2 (Item 273): GFX11 1x SPI_BARYC_CNTL whitelist (G1 parity: 0x00020000 always valid;
     * 0x00000000 only with POS_x/y/z/w_FLOAT_ENA; rounded_rect_ps uses 0 with ENA=0x0F02 -> passes). */
    if (!nvmtl_gfx11_spi_baryc_valid(ps->spi_baryc_cntl, ps->spi_ps_input_ena)) {
        if (err) *err = g1_rt_validate_errf(
            "PS SPI_BARYC_CNTL=0x%08x SPI_PS_INPUT_ENA=0x%08x invalid (allowed 0x00020000, or 0x00000000 with POS_FLOAT_ENA; "
            "n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
            ps->spi_baryc_cntl, ps->spi_ps_input_ena, ps->n_textures, ps->n_samplers,
            ps->n_buffers, ps->num_inputs, ps->user_sgprs);
        return -1;
    }
    if ((ps->spi_ps_in_control & 0x8000u) == 0u) {
        if (err) *err = "PS SPI_PS_IN_CONTROL missing PS_W32_EN";
        return -1;
    }
    if ((ps->spi_shader_col_format & 0xFu) == 0u) {
        if (err) *err = "PS SPI_SHADER_COL_FORMAT zero";
        return -1;
    }
    if ((ps->cb_shader_mask & 0xFu) == 0u) {
        if (err) *err = "PS CB_SHADER_MASK zero";
        return -1;
    }
    if (ps->spi_ps_input_cntl_count > NVMTL_G1_MAX_PS_INPUT_CNTL) {
        if (err) *err = "PS SPI_PS_INPUT_CNTL count exceeds 16";
        return -1;
    }
    if (!g1_rt_scratch_consistent(ps->rsrc2, ps->scratch_bytes_per_wave)) {
        if (err) *err = "PS scratch metadata inconsistent with RSRC2.SCRATCH_EN";
        return -1;
    }
    if (ps->arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT && ps->arg_abi != NULLARC_AIR_NIR_LAYOUT_ARG_TABLE) {
        if (err) *err = "PS invalid arg_abi";
        return -1;
    }
    if (ps->has_discard > 1u) {
        if (err) *err = "PS has_discard not boolean";
        return -1;
    }
    /* alpha_func=ALWAYS + EARLY_Z_THEN_LATE_Z: Z_ORDER field must be 0x10. */
    if ((ps->db_shader_control & NVMTL_G1_DB_SHADER_Z_ORDER_MASK) != NVMTL_G1_DB_SHADER_Z_ORDER_EARLY_LATE) {
        if (err) *err = "PS DB_SHADER_CONTROL Z_ORDER not EARLY_Z_THEN_LATE_Z (alpha_func != ALWAYS)";
        return -1;
    }
    /* KILL_ENABLE must be set iff the shader has discard. */
    const int kill = ((ps->db_shader_control & NVMTL_G1_DB_SHADER_KILL_ENABLE) != 0u);
    if (kill != (ps->has_discard != 0u)) {
        if (err) *err = "PS DB_SHADER_CONTROL KILL_ENABLE disagrees with has_discard";
        return -1;
    }
    if (!ps->has_textures && (ps->n_textures != 0u || ps->n_samplers != 0u)) {
        if (err) *err = "PS declares textures/samplers without has_textures";
        return -1;
    }
    if (ps->has_textures && ps->n_textures == 0u) {
        if (err) *err = "PS has_textures with zero texture bindings";
        return -1;
    }
    return 0;
}

/* Walk PKT3 packets and verify split PWS RELEASE_MEM vs 64-bit fence RELEASE_MEM.
 * Returns 0 valid, -1 invalid. */
int nvmtl_g1_runtime_check_release_mem_split(const uint32_t *ib, size_t ndw, const char **err)
{
    if (err) *err = NULL;
    if (!ib || ndw == 0u) {
        if (err) *err = "empty IB";
        return -1;
    }
    int saw_pws_release = 0;
    int saw_pws_acquire_after_release = 0;
    int saw_fence = 0;

    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t count_field = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload_dw = (op == NVMTL_GFX11_PKT3_NOP && count_field == 0x3FFFu) ? 0u : (count_field + 1u);
        if (payload_dw > ndw - pos - 1u) {
            if (err) *err = "truncated PM4 packet";
            return -1;
        }
        if (op == NVMTL_GFX11_PKT3_RELEASE_MEM) {
            if (payload_dw < 7u) {
                if (err) *err = "short RELEASE_MEM packet";
                return -1;
            }
            const uint32_t w1 = ib[pos + 1u];
            const uint32_t w2 = ib[pos + 2u];
            const int pws_en = ((w1 & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) != 0u);
            if (pws_en) {
                if (w2 != 0u || ib[pos + 3u] != 0u || ib[pos + 4u] != 0u ||
                    ib[pos + 5u] != 0u || ib[pos + 6u] != 0u || ib[pos + 7u] != 0u) {
                    if (err) *err = "PWS RELEASE_MEM has non-zero w2..w7 (combined PWS + data/fence)";
                    return -1;
                }
                saw_pws_release = 1;
                saw_pws_acquire_after_release = 0;
            } else {
                const uint32_t data_sel = (w2 >> 29) & 0x7u;
                if (data_sel == NVMTL_G1_V_492_DATA_64BIT) {
                    if (!saw_pws_release || !saw_pws_acquire_after_release) {
                        if (err) *err = "64-bit fence RELEASE_MEM not preceded by PWS RELEASE_MEM + PWS ACQUIRE_MEM";
                        return -1;
                    }
                    saw_fence = 1;
                }
            }
        } else if (op == NVMTL_GFX11_PKT3_ACQUIRE_MEM) {
            if (payload_dw < 7u) {
                if (err) *err = "short ACQUIRE_MEM packet";
                return -1;
            }
            const uint32_t w1 = ib[pos + 1u];
            const uint32_t w6 = ib[pos + 6u];
            const int is_pws = ((w1 & NVMTL_GFX11_S_581B_PWS_ENA2(1u)) != 0u) &&
                               ((w6 & NVMTL_GFX11_S_586B_PWS_ENA(1u)) != 0u);
            if (is_pws && saw_pws_release) saw_pws_acquire_after_release = 1;
        }
        pos += 1u + (size_t)payload_dw;
    }
    if (!saw_pws_release) {
        if (err) *err = "missing PWS RELEASE_MEM";
        return -1;
    }
    (void)saw_fence;
    return 0;
}

int nvmtl_g1_runtime_validate_ib_invariants(const uint32_t *ib, size_t ndw,
                                            const nvmtl_g1_exec_vs_shader *vs,
                                            const nvmtl_g1_exec_ps_shader *ps,
                                            const char **err)
{
    if (err) *err = NULL;
    if (!ib || ndw == 0u || !vs || !ps) {
        if (err) *err = "null IB or shader metadata";
        return -1;
    }
    const char *rerr = NULL;
    if (nvmtl_g1_runtime_check_release_mem_split(ib, ndw, &rerr) != 0) {
        if (err) *err = rerr ? rerr : "split RELEASE_MEM invariant failed";
        return -1;
    }

    uint32_t exp_ge_pc = 0u;
    (void)nvmtl_g1_runtime_expected_ge_pc_alloc(vs->rsrc4, &exp_ge_pc);
    int saw_ge_pc = 0;
    int saw_ena = 0, saw_addr = 0;
    int saw_ena_match = 0, saw_addr_match = 0, saw_ps_va_match = 0;
    int saw_vs = 0, saw_ps = 0;

    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t count_field = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload_dw = (op == NVMTL_GFX11_PKT3_NOP && count_field == 0x3FFFu) ? 0u : (count_field + 1u);
        if (payload_dw > ndw - pos - 1u) {
            if (err) *err = "truncated PM4 packet";
            return -1;
        }
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG || op == NVMTL_GFX11_PKT3_SET_SH_REG ||
            op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG || op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX) {
            if (payload_dw < 2u) {
                if (err) *err = "short register packet";
                return -1;
            }
            const uint32_t reg_idx = ib[pos + 1u] & 0xFFFFu;
            const uint32_t nvals = payload_dw - 1u;
            uint32_t base_reg = 0u;
            if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) base_reg = NVMTL_GFX11_CONTEXT_REG_BASE + (reg_idx << 2);
            else if (op == NVMTL_GFX11_PKT3_SET_SH_REG) base_reg = NVMTL_GFX11_SH_REG_BASE + (reg_idx << 2);
            else base_reg = NVMTL_GFX11_UCONFIG_REG_BASE + (reg_idx << 2);

            for (uint32_t i = 0u; i < nvals; i++) {
                const uint32_t r = base_reg + i * 4u;
                const uint32_t v = ib[pos + 2u + i];
                if (r == NVMTL_R_030980_GE_PC_ALLOC) {
                    if (v != exp_ge_pc) {
                        if (err) *err = "GE_PC_ALLOC does not match value derived from vs->rsrc4";
                        return -1;
                    }
                    saw_ge_pc = 1;
                } else if (r == NVMTL_R_0286CC_SPI_PS_INPUT_ENA) {
                    if (!nvmtl_g1_runtime_spi_ps_input_valid(v)) {
                        if (err) *err = "SPI_PS_INPUT_ENA violates Mesa GFX11 invariant";
                        return -1;
                    }
                    if (ps->spi_ps_input_ena != 0u && v == ps->spi_ps_input_ena) saw_ena_match = 1;
                    saw_ena = 1;
                } else if (r == NVMTL_R_0286D0_SPI_PS_INPUT_ADDR) {
                    if (!nvmtl_g1_runtime_spi_ps_input_valid(v)) {
                        if (err) *err = "SPI_PS_INPUT_ADDR violates Mesa GFX11 invariant";
                        return -1;
                    }
                    if (ps->spi_ps_input_addr != 0u && v == ps->spi_ps_input_addr) saw_addr_match = 1;
                    saw_addr = 1;
                } else if (r == NVMTL_R_00B320_SPI_SHADER_PGM_LO_ES || r == NVMTL_R_00B324_SPI_SHADER_PGM_HI_ES) {
                    /* validated after packet by collecting both halves below */
                } else if (r == NVMTL_R_00B020_SPI_SHADER_PGM_LO_PS || r == NVMTL_R_00B024_SPI_SHADER_PGM_HI_PS) {
                    /* validated after packet */
                }
            }

            /* Reconstruct VS/PS VAs written by this SET_SH_REG packet. */
            if (op == NVMTL_GFX11_PKT3_SET_SH_REG) {
                uint32_t es_lo = 0u, es_hi = 0u, ps_lo = 0u, ps_hi = 0u;
                int got_es_lo = 0, got_es_hi = 0, got_ps_lo = 0, got_ps_hi = 0;
                for (uint32_t i = 0u; i < nvals; i++) {
                    const uint32_t r = base_reg + i * 4u;
                    const uint32_t v = ib[pos + 2u + i];
                    if (r == NVMTL_R_00B320_SPI_SHADER_PGM_LO_ES) { es_lo = v; got_es_lo = 1; }
                    else if (r == NVMTL_R_00B324_SPI_SHADER_PGM_HI_ES) { es_hi = v; got_es_hi = 1; }
                    else if (r == NVMTL_R_00B020_SPI_SHADER_PGM_LO_PS) { ps_lo = v; got_ps_lo = 1; }
                    else if (r == NVMTL_R_00B024_SPI_SHADER_PGM_HI_PS) { ps_hi = v; got_ps_hi = 1; }
                }
                if (got_es_lo && got_es_hi) {
                    const uint64_t va = ((uint64_t)es_lo << 8) | ((uint64_t)(es_hi & 0xFFu) << 40);
                    if (!g1_rt_va_aligned(va, NVMTL_G1_ISA_VA_ALIGN) || va != vs->isa_va) {
                        if (err) *err = "VS shader VA in IB does not match metadata / 256B alignment";
                        return -1;
                    }
                    saw_vs = 1;
                }
                if (got_ps_lo && got_ps_hi) {
                    const uint64_t va = ((uint64_t)ps_lo << 8) | ((uint64_t)(ps_hi & 0xFFu) << 40);
                    if (!g1_rt_va_aligned(va, NVMTL_G1_ISA_VA_ALIGN)) {
                        if (err) *err = "PS shader VA in IB not 256B aligned";
                        return -1;
                    }
                    if (va == ps->isa_va) saw_ps_va_match = 1;
                    saw_ps = 1;
                }
            }
        }
        pos += 1u + (size_t)payload_dw;
    }

    if (!saw_ge_pc) {
        if (err) *err = "missing GE_PC_ALLOC write";
        return -1;
    }
    if (!saw_ena || !saw_addr) {
        if (err) *err = "missing SPI_PS_INPUT_ENA/ADDR writes";
        return -1;
    }
    if (!saw_vs || !saw_ps) {
        if (err) *err = "missing VS or PS shader VA writes";
        return -1;
    }
    if ((ps->spi_ps_input_ena != 0u && !saw_ena_match) ||
        (ps->spi_ps_input_addr != 0u && !saw_addr_match) ||
        (ps->isa_va != 0ull && !saw_ps_va_match)) {
        if (err) *err = "PS shader VA or SPI_PS_INPUT_ENA/ADDR does not match metadata";
        return -1;
    }
    return 0;
}

/* ---- Per-Encoder Metal Capture State ---------------------------------------------------------------------------- */

typedef struct {
    nvmtl_g1_pipeline_desc desc;
    int has_mtl_blend;
    nvmtl_g1_mtl_blend_desc mtl_blend;
    char *vs_air;
    char *ps_air;
} g1_rt_pipeline;

typedef struct {
    uint64_t va_b;
    uint64_t va_a;
    void    *native_buf;
    uint64_t size;
    uint64_t offset;
} g1_rt_buf_slot;

typedef struct {
    void    *nb;
    uint64_t va;
    uint64_t size;
} g1_rt_native_buf_ref;

typedef struct {
    uint64_t va;
    uint64_t size;
} g1_rt_poison_ref;

struct nvmtl_g1_runtime_capture {
    nvmtl_g1_render_pass_desc pass;
    nvmtl_g1_draw_desc draws[NVMTL_G1_MAX_DRAWS_PER_PASS];
    uint64_t draw_vs_ubo_va[NVMTL_G1_MAX_DRAWS_PER_PASS];
    uint64_t draw_ps_ubo_va[NVMTL_G1_MAX_DRAWS_PER_PASS];
    uint32_t draw_pipe_idx[NVMTL_G1_MAX_DRAWS_PER_PASS];
    uint32_t draw_count;
    int draw_overflow;
    int finalized;
    uint64_t ineligible_mask;

    /* Pipeline cache (AIR strings retained per unique pipeline state). */
    g1_rt_pipeline pipes[NVMTL_G1_RUNTIME_MAX_PIPELINES];
    uint32_t n_pipes;
    int pipe_overflow;
    nvmtl_g1_pipeline_desc cur_pipe;
    uint32_t cur_pipe_idx;
    int has_pipeline;

    /* Current encoder state. */
    nvmtl_g1_surface_desc frag_textures[NVMTL_G1_MAX_FRAG_TEXTURES];
    uint32_t frag_tex_mask;
    uint32_t frag_tex_oob;
    nvmtl_g1_sampler_desc frag_samplers[NVMTL_G1_MAX_FRAG_SAMPLERS];
    uint32_t frag_samp_mask;
    uint32_t frag_samp_oob;
    g1_rt_buf_slot vbufs[NVMTL_G1_MAX_VERTEX_BUFFERS];
    uint32_t vbuf_mask;
    g1_rt_buf_slot fbufs[NVMTL_G1_MAX_VERTEX_BUFFERS];
    uint32_t fbuf_mask;
    uint32_t buf_oob;
    int has_viewport;
    nvmtl_g1_viewport viewport;
    int has_scissor;
    nvmtl_g1_scissor scissor;
    int line_fill_mode;
    int depth_bias_enabled;
    float blend_color[4];
    int depth_test;
    int depth_write;
    int stencil;

    /* Native VMID B buffer references and VMID A poison ranges. */
    g1_rt_native_buf_ref native_bufs[NVMTL_G1_RUNTIME_MAX_NATIVE_BUFS];
    uint32_t n_native_bufs;
    int native_buf_overflow;
    g1_rt_poison_ref poison[NVMTL_G1_RUNTIME_MAX_POISON];
    uint32_t n_poison;
    int poison_overflow;

    /* Wave 7A / P10-3a: real IOSurface -> VMID-B imported BO leases pinned by this capture. */
    nvmtl_iosurface_vmidb_cache *iosurf_cache_override;
    nvmtl_iosurface_vmidb_cache *iosurf_lease_caches[NVMTL_G1_RUNTIME_MAX_IOSURF_LEASES];
    nvmtl_iosurface_vmidb_lease  iosurf_leases[NVMTL_G1_RUNTIME_MAX_IOSURF_LEASES];
    uint32_t n_iosurf_leases;
};

static nvmtl_iosurface_vmidb_cache *g_g1_iosurf_vmidb_cache = NULL;

void nvmtl_g1_runtime_set_iosurface_vmidb_cache(nvmtl_iosurface_vmidb_cache *cache)
{
    __atomic_store_n(&g_g1_iosurf_vmidb_cache, cache, __ATOMIC_RELEASE);
}

nvmtl_iosurface_vmidb_cache *nvmtl_g1_runtime_get_iosurface_vmidb_cache(void)
{
    return __atomic_load_n(&g_g1_iosurf_vmidb_cache, __ATOMIC_ACQUIRE);
}

void nvmtl_g1_runtime_capture_set_iosurface_vmidb_cache(nvmtl_g1_runtime_capture *cap,
                                                        nvmtl_iosurface_vmidb_cache *cache)
{
    if (!cap || cap->finalized) return;
    cap->iosurf_cache_override = cache;
}

static void g1_rt_capture_resolve_iosurface_vmidb(nvmtl_g1_runtime_capture *cap,
                                                  nvmtl_g1_surface_desc *surf)
{
    if (!cap || !surf || !surf->is_iosurface) return;

    /* Never trust a caller-supplied synthetic VMID-B VA on an IOSurface. Non-linear IOSurfaces
     * always fail closed with TILED_SURFACE / NO_VMIDB_VA. */
    surf->vmid_b_va = 0ull;
    if (surf->tiling != NVMTL_G1_TILING_LINEAR_IOSURFACE) {
        cap->ineligible_mask |= NVMTL_G1_FB_TILED_SURFACE | NVMTL_G1_FB_NO_VMIDB_VA;
        return;
    }

    nvmtl_iosurface_vmidb_cache *cache = cap->iosurf_cache_override
                                             ? cap->iosurf_cache_override
                                             : nvmtl_g1_runtime_get_iosurface_vmidb_cache();
    if (!cache) {
        /* No live selector-23 import cache attached: keep vmid_b_va == 0 (fail-closed NO_VMIDB_VA). */
        return;
    }

    nvmtl_iosurface_vmidb_desc idesc;
    nvmtl_iosurface_vmidb_desc_from_g1_surface(surf, &idesc);
    nvmtl_iosurface_vmidb_lease lease;
    uint64_t fb_mask = NVMTL_G1_FB_NONE;
    const nvmtl_iosurface_vmidb_status st = nvmtl_iosurface_vmidb_acquire(cache, &idesc, &lease, &fb_mask);
    if (st != NVMTL_IOSURF_VMIDB_OK || lease.gpu_va == 0ull) {
        surf->vmid_b_va = 0ull;
        cap->ineligible_mask |= (fb_mask != NVMTL_G1_FB_NONE) ? fb_mask : NVMTL_G1_FB_NO_VMIDB_VA;
        return;
    }

    /* Deduplicate leases already pinned by this capture so rebinding the same surface does not
     * double-pin or exhaust the capture's lease table. */
    for (uint32_t i = 0u; i < cap->n_iosurf_leases; i++) {
        if (cap->iosurf_lease_caches[i] == cache &&
            cap->iosurf_leases[i].entry_id == lease.entry_id) {
            nvmtl_iosurface_vmidb_release(cache, &lease);
            surf->vmid_b_va = cap->iosurf_leases[i].gpu_va;
            return;
        }
    }
    if (cap->n_iosurf_leases >= NVMTL_G1_RUNTIME_MAX_IOSURF_LEASES) {
        nvmtl_iosurface_vmidb_release(cache, &lease);
        surf->vmid_b_va = 0ull;
        cap->ineligible_mask |= NVMTL_G1_FB_UNSUPPORTED_LAYOUT | NVMTL_G1_FB_NO_VMIDB_VA;
        return;
    }
    cap->iosurf_lease_caches[cap->n_iosurf_leases] = cache;
    cap->iosurf_leases[cap->n_iosurf_leases] = lease;
    cap->n_iosurf_leases++;
    surf->vmid_b_va = lease.gpu_va;
}

static void g1_rt_capture_add_poison(nvmtl_g1_runtime_capture *cap, uint64_t va, uint64_t size)
{
    if (!cap || va == 0ull || size == 0ull) return;
    for (uint32_t i = 0; i < cap->n_poison; i++) {
        if (cap->poison[i].va == va && cap->poison[i].size == size) return;
    }
    if (cap->n_poison >= NVMTL_G1_RUNTIME_MAX_POISON) {
        cap->poison_overflow = 1;
        cap->ineligible_mask |= NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
        return;
    }
    cap->poison[cap->n_poison].va = va;
    cap->poison[cap->n_poison].size = size;
    cap->n_poison++;
}

nvmtl_g1_runtime_capture *nvmtl_g1_runtime_capture_create(void)
{
    nvmtl_g1_runtime_capture *cap = (nvmtl_g1_runtime_capture *)calloc(1, sizeof *cap);
    if (!cap) return NULL;
    cap->cur_pipe_idx = UINT32_MAX;
    for (uint32_t i = 0; i < NVMTL_G1_MAX_DRAWS_PER_PASS; i++) cap->draw_pipe_idx[i] = UINT32_MAX;
    return cap;
}

void nvmtl_g1_runtime_capture_destroy(nvmtl_g1_runtime_capture *cap)
{
    if (!cap) return;
    for (uint32_t i = 0; i < cap->n_iosurf_leases; i++) {
        if (cap->iosurf_lease_caches[i] && cap->iosurf_leases[i].entry_id != 0ull) {
            nvmtl_iosurface_vmidb_release(cap->iosurf_lease_caches[i], &cap->iosurf_leases[i]);
        }
    }
    cap->n_iosurf_leases = 0u;
    for (uint32_t i = 0; i < cap->n_pipes; i++) {
        free(cap->pipes[i].vs_air);
        free(cap->pipes[i].ps_air);
    }
    free(cap);
}

void nvmtl_g1_runtime_capture_set_pass_info(nvmtl_g1_runtime_capture *cap,
                                            uint32_t color_attachment_count,
                                            int has_depth_attachment,
                                            int has_stencil_attachment,
                                            int has_custom_sample_positions,
                                            uint32_t rt_width,
                                            uint32_t rt_height,
                                            uint32_t rt_array_length,
                                            int has_visibility_buf,
                                            int has_prior_radv_encoder)
{
    if (!cap || cap->finalized) return;
    cap->pass.color_attachment_count = color_attachment_count;
    cap->pass.has_depth_attachment = has_depth_attachment ? 1 : 0;
    cap->pass.has_stencil_attachment = has_stencil_attachment ? 1 : 0;
    cap->pass.has_custom_sample_positions = has_custom_sample_positions ? 1 : 0;
    cap->pass.render_target_width = rt_width;
    cap->pass.render_target_height = rt_height;
    cap->pass.render_target_array_length = rt_array_length;
    cap->pass.has_visibility_query = has_visibility_buf ? 1 : 0;
    cap->pass.has_prior_radv_encoder_in_cb = has_prior_radv_encoder ? 1 : 0;
}

void nvmtl_g1_runtime_capture_set_color0(nvmtl_g1_runtime_capture *cap,
                                         const nvmtl_g1_color_attachment_desc *ca0)
{
    if (!cap || !ca0 || cap->finalized) return;
    nvmtl_g1_color_attachment_desc c = *ca0;
    /* Resolve real selector-23 VMID-B mapping for linear IOSurfaces when an import cache is
     * attached; fail closed (vmid_b_va = 0) if detached, non-linear, or import fails. */
    if (c.surface.is_iosurface)
        g1_rt_capture_resolve_iosurface_vmidb(cap, &c.surface);
    cap->pass.color[0] = c;
    if (c.surface.vmid_a_va != 0ull && c.surface.alloc_bytes != 0ull)
        g1_rt_capture_add_poison(cap, c.surface.vmid_a_va, c.surface.alloc_bytes);
}

void nvmtl_g1_runtime_capture_set_pipeline_blend(nvmtl_g1_runtime_capture *cap,
                                                 const nvmtl_g1_pipeline_desc *pipe,
                                                 const nvmtl_g1_mtl_blend_desc *blend_desc,
                                                 const char *vs_air,
                                                 const char *ps_air)
{
    if (!cap || cap->finalized) return;
    if (!pipe) {
        cap->has_pipeline = 0;
        cap->cur_pipe_idx = UINT32_MAX;
        cap->ineligible_mask |= NVMTL_G1_FB_UNSUPPORTED_SHADER;
        return;
    }
    const char *vair = vs_air ? vs_air : "";
    const char *pair = ps_air ? ps_air : "";
    const int has_b = blend_desc ? 1 : 0;
    nvmtl_g1_mtl_blend_desc bnorm;
    memset(&bnorm, 0, sizeof bnorm);
    if (blend_desc) bnorm = *blend_desc;

    for (uint32_t i = 0; i < cap->n_pipes; i++) {
        if (memcmp(&cap->pipes[i].desc, pipe, sizeof(*pipe)) == 0 &&
            cap->pipes[i].has_mtl_blend == has_b &&
            (!has_b || memcmp(&cap->pipes[i].mtl_blend, &bnorm, sizeof bnorm) == 0) &&
            strcmp(cap->pipes[i].vs_air, vair) == 0 &&
            strcmp(cap->pipes[i].ps_air, pair) == 0) {
            cap->cur_pipe = *pipe;
            cap->cur_pipe_idx = i;
            cap->has_pipeline = 1;
            return;
        }
    }
    if (cap->n_pipes >= NVMTL_G1_RUNTIME_MAX_PIPELINES) {
        cap->pipe_overflow = 1;
        cap->cur_pipe = *pipe;
        cap->cur_pipe_idx = UINT32_MAX;
        cap->has_pipeline = 0;
        cap->ineligible_mask |= NVMTL_G1_FB_UNSUPPORTED_SHADER;
        return;
    }
    char *vcopy = g1_rt_strdup(vair);
    char *pcopy = g1_rt_strdup(pair);
    if (!vcopy || !pcopy) {
        free(vcopy);
        free(pcopy);
        cap->cur_pipe = *pipe;
        cap->cur_pipe_idx = UINT32_MAX;
        cap->has_pipeline = 0;
        cap->ineligible_mask |= NVMTL_G1_FB_UNSUPPORTED_SHADER;
        return;
    }
    g1_rt_pipeline *e = &cap->pipes[cap->n_pipes];
    e->desc = *pipe;
    e->has_mtl_blend = has_b;
    e->mtl_blend = bnorm;
    e->vs_air = vcopy;
    e->ps_air = pcopy;
    cap->cur_pipe = *pipe;
    cap->cur_pipe_idx = cap->n_pipes;
    cap->has_pipeline = 1;
    cap->n_pipes++;
}

void nvmtl_g1_runtime_capture_set_pipeline(nvmtl_g1_runtime_capture *cap,
                                           const nvmtl_g1_pipeline_desc *pipe,
                                           const char *vs_air,
                                           const char *ps_air)
{
    nvmtl_g1_runtime_capture_set_pipeline_blend(cap, pipe, NULL, vs_air, ps_air);
}

void nvmtl_g1_runtime_capture_set_depth_stencil(nvmtl_g1_runtime_capture *cap,
                                                int depth_test, int depth_write, int stencil_active)
{
    if (!cap || cap->finalized) return;
    cap->depth_test = depth_test ? 1 : 0;
    cap->depth_write = depth_write ? 1 : 0;
    cap->stencil = stencil_active ? 1 : 0;
}

void nvmtl_g1_runtime_capture_set_viewport(nvmtl_g1_runtime_capture *cap,
                                           const nvmtl_g1_viewport *vp)
{
    if (!cap || !vp || cap->finalized) return;
    cap->viewport = *vp;
    cap->has_viewport = 1;
}

void nvmtl_g1_runtime_capture_set_scissor(nvmtl_g1_runtime_capture *cap,
                                          const nvmtl_g1_scissor *sc)
{
    if (!cap || !sc || cap->finalized) return;
    cap->scissor = *sc;
    cap->has_scissor = 1;
}

void nvmtl_g1_runtime_capture_set_blend_color(nvmtl_g1_runtime_capture *cap,
                                              const float rgba[4])
{
    if (!cap || !rgba || cap->finalized) return;
    memcpy(cap->blend_color, rgba, sizeof cap->blend_color);
}

void nvmtl_g1_runtime_capture_set_raster_flags(nvmtl_g1_runtime_capture *cap,
                                               int line_fill_mode, int depth_bias_enabled)
{
    if (!cap || cap->finalized) return;
    if (line_fill_mode >= 0) cap->line_fill_mode = line_fill_mode ? 1 : 0;
    if (depth_bias_enabled >= 0) cap->depth_bias_enabled = depth_bias_enabled ? 1 : 0;
}

void nvmtl_g1_runtime_capture_set_frag_texture(nvmtl_g1_runtime_capture *cap,
                                               uint32_t slot,
                                               const nvmtl_g1_surface_desc *surf)
{
    if (!cap || cap->finalized) return;
    if (slot >= NVMTL_G1_MAX_FRAG_TEXTURES) {
        if (surf) {
            cap->frag_tex_oob = 1u;
            cap->ineligible_mask |= NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
        }
        return;
    }
    if (surf) {
        nvmtl_g1_surface_desc s = *surf;
        if (s.is_iosurface)
            g1_rt_capture_resolve_iosurface_vmidb(cap, &s);
        cap->frag_textures[slot] = s;
        cap->frag_tex_mask |= (1u << slot);
        if (s.vmid_a_va != 0ull && s.alloc_bytes != 0ull)
            g1_rt_capture_add_poison(cap, s.vmid_a_va, s.alloc_bytes);
    } else {
        memset(&cap->frag_textures[slot], 0, sizeof cap->frag_textures[slot]);
        cap->frag_tex_mask &= ~(1u << slot);
    }
}

void nvmtl_g1_runtime_capture_set_frag_sampler(nvmtl_g1_runtime_capture *cap,
                                               uint32_t slot,
                                               const nvmtl_g1_sampler_desc *samp)
{
    if (!cap || cap->finalized) return;
    if (slot >= NVMTL_G1_MAX_FRAG_SAMPLERS) {
        if (samp) {
            cap->frag_samp_oob = 1u;
            cap->ineligible_mask |= NVMTL_G1_FB_UNSUPPORTED_SAMPLER;
        }
        return;
    }
    if (samp) {
        cap->frag_samplers[slot] = *samp;
        cap->frag_samp_mask |= (1u << slot);
    } else {
        memset(&cap->frag_samplers[slot], 0, sizeof cap->frag_samplers[slot]);
        cap->frag_samp_mask &= ~(1u << slot);
    }
}

static void g1_rt_capture_set_buf_slot(nvmtl_g1_runtime_capture *cap, g1_rt_buf_slot *slots,
                                       uint32_t *mask, uint32_t slot, uint64_t va_b, uint64_t va_a,
                                       void *native_buf, uint64_t size, uint64_t offset)
{
    if (slot >= NVMTL_G1_MAX_VERTEX_BUFFERS) {
        cap->buf_oob = 1u;
        cap->ineligible_mask |= NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
        return;
    }
    if (va_b == 0ull && va_a == 0ull && !native_buf && size == 0ull) {
        memset(&slots[slot], 0, sizeof slots[slot]);
        *mask &= ~(1u << slot);
        return;
    }
    slots[slot].va_b = va_b;
    slots[slot].va_a = va_a;
    slots[slot].native_buf = native_buf;
    slots[slot].size = size;
    slots[slot].offset = offset;
    *mask |= (1u << slot);
    if (va_a != 0ull && size != 0ull) {
        const uint64_t psz = (offset < size) ? (size - offset) : size;
        g1_rt_capture_add_poison(cap, va_a, psz);
    }
    if (native_buf) {
        const uint64_t base_va = (va_b >= offset) ? (va_b - offset) : va_b;
        nvmtl_g1_runtime_capture_add_native_buf(cap, native_buf, base_va, size);
    }
}

void nvmtl_g1_runtime_capture_set_vertex_buffer(nvmtl_g1_runtime_capture *cap,
                                                uint32_t slot,
                                                uint64_t va_b, uint64_t va_a,
                                                void *native_buf, uint64_t size, uint64_t offset)
{
    if (!cap || cap->finalized) return;
    g1_rt_capture_set_buf_slot(cap, cap->vbufs, &cap->vbuf_mask, slot, va_b, va_a, native_buf, size, offset);
}

void nvmtl_g1_runtime_capture_set_fragment_buffer(nvmtl_g1_runtime_capture *cap,
                                                  uint32_t slot,
                                                  uint64_t va_b, uint64_t va_a,
                                                  void *native_buf, uint64_t size, uint64_t offset)
{
    if (!cap || cap->finalized) return;
    g1_rt_capture_set_buf_slot(cap, cap->fbufs, &cap->fbuf_mask, slot, va_b, va_a, native_buf, size, offset);
}

void nvmtl_g1_runtime_capture_note_visibility_or_counter(nvmtl_g1_runtime_capture *cap,
                                                         int is_visibility, int is_counter)
{
    if (!cap || cap->finalized) return;
    if (is_visibility) cap->pass.has_visibility_query = 1;
    if (is_counter) cap->pass.has_counter_sample = 1;
    if (is_visibility || is_counter) cap->ineligible_mask |= NVMTL_G1_FB_VISIBILITY_OR_QUERY;
}

void nvmtl_g1_runtime_capture_note_store_action0(nvmtl_g1_runtime_capture *cap,
                                                 nvmtl_g1_store_action store_action)
{
    if (!cap || cap->finalized) return;
    cap->pass.color[0].store_action = store_action;
}

void nvmtl_g1_runtime_capture_note_ineligible(nvmtl_g1_runtime_capture *cap, uint64_t fallback_mask)
{
    if (!cap || cap->finalized || fallback_mask == NVMTL_G1_FB_NONE) return;
    cap->ineligible_mask |= fallback_mask;
}

void nvmtl_g1_runtime_capture_add_native_buf(nvmtl_g1_runtime_capture *cap,
                                             void *native_buf, uint64_t va, uint64_t size)
{
    if (!cap || !native_buf || cap->finalized) return;
    for (uint32_t i = 0; i < cap->n_native_bufs; i++) {
        if (cap->native_bufs[i].nb == native_buf) return;
    }
    if (cap->n_native_bufs >= NVMTL_G1_RUNTIME_MAX_NATIVE_BUFS) {
        cap->native_buf_overflow = 1;
        cap->ineligible_mask |= NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
        return;
    }
    cap->native_bufs[cap->n_native_bufs].nb = native_buf;
    cap->native_bufs[cap->n_native_bufs].va = va;
    cap->native_bufs[cap->n_native_bufs].size = size;
    cap->n_native_bufs++;
}

void nvmtl_g1_runtime_capture_record_draw(nvmtl_g1_runtime_capture *cap,
                                          nvmtl_g1_prim_type prim_type,
                                          int indexed, int indirect,
                                          uint32_t vertex_or_index_count,
                                          uint32_t instance_count,
                                          uint64_t index_buf_va, uint64_t index_buf_vmid_a,
                                          uint64_t vertex_start, uint64_t base_instance)
{
    if (!cap || cap->finalized) return;
    if (cap->draw_overflow || cap->draw_count >= NVMTL_G1_MAX_DRAWS_PER_PASS) {
        cap->draw_overflow = 1;
        cap->ineligible_mask |= NVMTL_G1_FB_NULL_OR_MALFORMED;
        return;
    }
    const uint32_t idx = cap->draw_count;
    nvmtl_g1_draw_desc *d = &cap->draws[idx];
    memset(d, 0, sizeof *d);

    d->pipeline = cap->cur_pipe;
    if (cap->depth_test) d->pipeline.uses_depth_test = 1;
    if (cap->depth_write) d->pipeline.uses_depth_write = 1;
    if (cap->stencil) d->pipeline.uses_stencil = 1;

    d->prim_type = prim_type;
    d->indexed = indexed ? 1 : 0;
    d->indirect = indirect ? 1 : 0;
    d->vertex_or_index_count = vertex_or_index_count;
    d->instance_count = instance_count;
    d->index_buf_va = index_buf_va;
    d->index_buf_vmid_a = index_buf_vmid_a;

    /* Compact bound vertex buffers (always retained so uniform-buffer VAs are available). */
    uint32_t nvb = 0u;
    for (uint32_t s = 0u; s < NVMTL_G1_MAX_VERTEX_BUFFERS; s++) {
        if ((cap->vbuf_mask & (1u << s)) != 0u) {
            d->vertex_buf_va[nvb] = cap->vbufs[s].va_b;
            d->vertex_buf_vmid_a[nvb] = cap->vbufs[s].va_a;
            nvb++;
        }
    }
    d->n_vertex_buffers = cap->buf_oob ? (NVMTL_G1_MAX_VERTEX_BUFFERS + 1u) : nvb;

    /* Compact bound fragment textures & samplers. */
    uint32_t nft = 0u;
    int has_mask_tex = 0;
    for (uint32_t s = 0u; s < NVMTL_G1_MAX_FRAG_TEXTURES; s++) {
        if ((cap->frag_tex_mask & (1u << s)) != 0u) {
            d->frag_textures[nft] = cap->frag_textures[s];
            if (d->frag_textures[nft].format == NVMTL_G1_FMT_A8_UNORM ||
                d->frag_textures[nft].format == NVMTL_G1_FMT_R8_UNORM) {
                has_mask_tex = 1;
            }
            nft++;
        }
    }
    d->n_frag_textures = cap->frag_tex_oob ? (NVMTL_G1_MAX_FRAG_TEXTURES + 1u) : nft;

    uint32_t nfs = 0u;
    for (uint32_t s = 0u; s < NVMTL_G1_MAX_FRAG_SAMPLERS; s++) {
        if ((cap->frag_samp_mask & (1u << s)) != 0u) {
            d->frag_samplers[nfs++] = cap->frag_samplers[s];
        }
    }
    d->n_frag_samplers = cap->frag_samp_oob ? (NVMTL_G1_MAX_FRAG_SAMPLERS + 1u) : nfs;

    /* Refine archetype using actual bound fragment textures. */
    if (d->pipeline.archetype == NVMTL_G1_SHADER_TEXTURED_QUAD && nft == 2u && has_mask_tex) {
        d->pipeline.archetype = NVMTL_G1_SHADER_TEXTURED_QUAD_MASK;
    } else if (d->pipeline.archetype == NVMTL_G1_SHADER_SOLID_FILL && nft == 1u) {
        d->pipeline.archetype = NVMTL_G1_SHADER_TEXTURED_QUAD;
    } else if (d->pipeline.archetype == NVMTL_G1_SHADER_SOLID_FILL && nft == 2u && has_mask_tex) {
        d->pipeline.archetype = NVMTL_G1_SHADER_TEXTURED_QUAD_MASK;
    }

    d->has_viewport = cap->has_viewport;
    if (cap->has_viewport) d->viewport = cap->viewport;
    d->has_scissor = cap->has_scissor;
    if (cap->has_scissor) d->scissor = cap->scissor;
    d->line_fill_mode = cap->line_fill_mode;
    d->depth_bias_enabled = cap->depth_bias_enabled;
    memcpy(d->blend_color, cap->blend_color, sizeof d->blend_color);

    if (!cap->has_pipeline || cap->cur_pipe_idx >= cap->n_pipes) {
        cap->draw_pipe_idx[idx] = UINT32_MAX;
        cap->ineligible_mask |= NVMTL_G1_FB_UNSUPPORTED_SHADER;
    } else {
        cap->draw_pipe_idx[idx] = cap->cur_pipe_idx;
    }

    /* Uniform buffer VAs: slot 0 when bound, else lowest bound slot. */
    uint64_t vs_ubo = 0ull, ps_ubo = 0ull;
    for (uint32_t s = 0u; s < NVMTL_G1_MAX_VERTEX_BUFFERS; s++) {
        if ((cap->vbuf_mask & (1u << s)) != 0u) { vs_ubo = cap->vbufs[s].va_b; break; }
    }
    for (uint32_t s = 0u; s < NVMTL_G1_MAX_VERTEX_BUFFERS; s++) {
        if ((cap->fbuf_mask & (1u << s)) != 0u) { ps_ubo = cap->fbufs[s].va_b; break; }
    }
    cap->draw_vs_ubo_va[idx] = vs_ubo;
    cap->draw_ps_ubo_va[idx] = ps_ubo;

    /* G1a executor only emits auto-indexed non-instanced draws from vertex 0. */
    if (indexed || indirect) cap->ineligible_mask |= NVMTL_G1_FB_UNSUPPORTED_PRIMITIVE;
    if (vertex_start != 0ull || base_instance != 0ull) cap->ineligible_mask |= NVMTL_G1_FB_UNSUPPORTED_PRIMITIVE;
    if (instance_count > 1u) cap->ineligible_mask |= NVMTL_G1_FB_UNSUPPORTED_PRIMITIVE;
    if (prim_type != NVMTL_G1_PRIM_TRIANGLE && prim_type != NVMTL_G1_PRIM_TRIANGLE_STRIP)
        cap->ineligible_mask |= NVMTL_G1_FB_UNSUPPORTED_PRIMITIVE;

    cap->draw_count++;
}

void nvmtl_g1_runtime_capture_end(nvmtl_g1_runtime_capture *cap)
{
    if (!cap || cap->finalized) return;
    cap->finalized = 1;
    cap->pass.draws = (cap->draw_count > 0u) ? cap->draws : NULL;
    cap->pass.draw_count = cap->draw_overflow ? (NVMTL_G1_MAX_DRAWS_PER_PASS + 1u) : cap->draw_count;
}

void nvmtl_g1_runtime_capture_frag_tex_stats(const nvmtl_g1_runtime_capture *cap,
                                             uint32_t *n_textures_out, int *has_mask_out)
{
    uint32_t n = 0u;
    int has_mask = 0;
    if (cap) {
        for (uint32_t s = 0u; s < NVMTL_G1_MAX_FRAG_TEXTURES; s++) {
            if ((cap->frag_tex_mask & (1u << s)) != 0u) {
                n++;
                if (cap->frag_textures[s].format == NVMTL_G1_FMT_A8_UNORM ||
                    cap->frag_textures[s].format == NVMTL_G1_FMT_R8_UNORM)
                    has_mask = 1;
            }
        }
    }
    if (n_textures_out) *n_textures_out = n;
    if (has_mask_out) *has_mask_out = has_mask;
}

int nvmtl_g1_runtime_capture_has_draws(const nvmtl_g1_runtime_capture *cap)
{
    return cap && cap->draw_count > 0u;
}

uint64_t nvmtl_g1_runtime_capture_ineligible_mask(const nvmtl_g1_runtime_capture *cap)
{
    return cap ? cap->ineligible_mask : NVMTL_G1_FB_NULL_OR_MALFORMED;
}

uint32_t nvmtl_g1_runtime_capture_native_buf_count(const nvmtl_g1_runtime_capture *cap)
{
    return cap ? cap->n_native_bufs : 0u;
}

int nvmtl_g1_runtime_capture_native_buf_at(const nvmtl_g1_runtime_capture *cap, uint32_t idx,
                                           void **native_buf, uint64_t *va, uint64_t *size)
{
    if (!cap || idx >= cap->n_native_bufs) return -1;
    if (native_buf) *native_buf = cap->native_bufs[idx].nb;
    if (va) *va = cap->native_bufs[idx].va;
    if (size) *size = cap->native_bufs[idx].size;
    return 0;
}

uint32_t nvmtl_g1_runtime_capture_iosurface_lease_count(const nvmtl_g1_runtime_capture *cap)
{
    return cap ? cap->n_iosurf_leases : 0u;
}

int nvmtl_g1_runtime_capture_iosurface_lease_at(const nvmtl_g1_runtime_capture *cap, uint32_t idx,
                                                nvmtl_iosurface_vmidb_cache **cache_out,
                                                nvmtl_iosurface_vmidb_lease *lease_out)
{
    if (!cap || idx >= cap->n_iosurf_leases) return -1;
    if (cache_out) *cache_out = cap->iosurf_lease_caches[idx];
    if (lease_out) *lease_out = cap->iosurf_leases[idx];
    return 0;
}

int nvmtl_g1_runtime_capture_color0_info(const nvmtl_g1_runtime_capture *cap,
                                         uint32_t *width_out,
                                         uint32_t *height_out,
                                         uint32_t *row_pitch_out,
                                         uint64_t *alloc_bytes_out,
                                         nvmtl_g1_pixel_format *fmt_out,
                                         nvmtl_g1_load_action *load_action_out,
                                         uint64_t *vmid_b_va_out)
{
    if (!cap || cap->pass.color_attachment_count != 1u) return -1;
    const nvmtl_g1_color_attachment_desc *c0 = &cap->pass.color[0];
    if (width_out) *width_out = c0->surface.width;
    if (height_out) *height_out = c0->surface.height;
    if (row_pitch_out) *row_pitch_out = c0->surface.row_pitch_bytes;
    if (alloc_bytes_out) *alloc_bytes_out = c0->surface.alloc_bytes;
    if (fmt_out) *fmt_out = c0->surface.format;
    if (load_action_out) *load_action_out = c0->load_action;
    if (vmid_b_va_out) *vmid_b_va_out = c0->surface.vmid_b_va;
    return 0;
}

int nvmtl_g1_runtime_capture_override_color0_va(nvmtl_g1_runtime_capture *cap,
                                                uint64_t shadow_gpu_va,
                                                uint64_t shadow_bytes)
{
    if (!cap || cap->pass.color_attachment_count != 1u) return -1;
    if (shadow_gpu_va == 0ull || (shadow_gpu_va & (NVMTL_G1_SURF_VA_ALIGN - 1ull)) != 0ull) return -1;
    nvmtl_g1_surface_desc *s = &cap->pass.color[0].surface;
    /* Never bypass fail-closed checks: only redirect an already valid VMID-B target. */
    if (s->vmid_b_va == 0ull) return -1;
    if (shadow_bytes < s->alloc_bytes) return -1;
    s->vmid_b_va = shadow_gpu_va;
    return 0;
}

int nvmtl_g1_runtime_capture_poison(const nvmtl_g1_runtime_capture *cap,
                                    uint64_t *va, uint64_t *size, uint32_t max)
{
    if (!cap || cap->poison_overflow || cap->n_poison > max) return -1;
    if (cap->n_poison > 0u && (!va || !size)) return -1;
    for (uint32_t i = 0; i < cap->n_poison; i++) {
        va[i] = cap->poison[i].va;
        size[i] = cap->poison[i].size;
    }
    return (int)cap->n_poison;
}

int nvmtl_g1_runtime_capture_surface_usage(const nvmtl_g1_runtime_capture *cap,
                                           nvmtl_g1_runtime_surface_usage *out)
{
    if (!cap || !out) return -1;
    memset(out, 0, sizeof *out);
    if (cap->pass.color_attachment_count >= 1u) {
        const nvmtl_g1_surface_desc *rt = &cap->pass.color[0].surface;
        out->rt_va = rt->vmid_b_va;
        out->rt_bytes = rt->alloc_bytes;
        out->rt_width = rt->width;
        out->rt_height = rt->height;
        out->rt_pitch_bytes = rt->row_pitch_bytes;
        out->rt_format = rt->format;
    }
    out->has_depth = cap->pass.has_depth_attachment;
    out->has_stencil = cap->pass.has_stencil_attachment;

    for (uint32_t i = 0u; i < cap->draw_count && i < NVMTL_G1_MAX_DRAWS_PER_PASS; i++) {
        const nvmtl_g1_draw_desc *d = &cap->draws[i];
        const uint32_t ntex = (d->n_frag_textures <= NVMTL_G1_MAX_FRAG_TEXTURES)
                                  ? d->n_frag_textures
                                  : NVMTL_G1_MAX_FRAG_TEXTURES;
        for (uint32_t t = 0u; t < ntex; t++) {
            const uint64_t tva = d->frag_textures[t].vmid_b_va;
            const uint64_t tsz = d->frag_textures[t].alloc_bytes;
            if (tva == 0ull) continue;
            int dup = 0;
            for (uint32_t k = 0u; k < out->sampled_count; k++) {
                if (out->sampled_va[k] == tva && out->sampled_bytes[k] == tsz) {
                    dup = 1;
                    break;
                }
            }
            if (!dup && out->sampled_count < NVMTL_G1_MAX_DRAWS_PER_PASS) {
                out->sampled_va[out->sampled_count] = tva;
                out->sampled_bytes[out->sampled_count] = tsz;
                out->sampled_count++;
            }
        }
    }
    return 0;
}

/* ---- Encode & Submit Bridge ------------------------------------------------------------------------------------ */

static void g1_rt_fill_vs(nvmtl_g1_exec_vs_shader *dst, const nvmtl_g1_runtime_compiled_shader *src, uint64_t isa_va)
{
    memset(dst, 0, sizeof *dst);
    dst->isa_va = isa_va;
    dst->wave_size = src->wave_size;
    dst->rsrc1 = src->rsrc1;
    dst->rsrc2 = src->rsrc2;
    dst->rsrc3 = src->rsrc3;
    dst->rsrc4 = src->rsrc4;
    dst->spi_vs_out_config = src->spi_vs_out_config;
    dst->spi_shader_pos_format = src->spi_shader_pos_format;
    dst->pa_cl_vs_out_cntl = src->pa_cl_vs_out_cntl;
    dst->vs_param_exports = src->vs_param_exports;
    dst->vs_has_attr_ring = src->vs_has_attr_ring;
    dst->user_sgpr_count = src->user_sgprs;
    dst->scratch_bytes_per_wave = src->scratch_bytes_per_wave;
}

static void g1_rt_fill_ps(nvmtl_g1_exec_ps_shader *dst, const nvmtl_g1_runtime_compiled_shader *src, uint64_t isa_va)
{
    memset(dst, 0, sizeof *dst);
    dst->isa_va = isa_va;
    dst->wave_size = src->wave_size;
    dst->rsrc1 = src->rsrc1;
    dst->rsrc2 = src->rsrc2;
    dst->rsrc3 = src->rsrc3;
    dst->rsrc4 = src->rsrc4;
    dst->spi_ps_input_ena = src->spi_ps_input_ena;
    dst->spi_ps_input_addr = src->spi_ps_input_addr;
    dst->spi_ps_in_control = src->spi_ps_in_control;
    dst->spi_shader_col_format = src->spi_shader_col_format;
    dst->cb_shader_mask = src->cb_shader_mask;
    dst->spi_baryc_cntl = src->spi_baryc_cntl;
    dst->db_shader_control = src->db_shader_control;
    uint32_t n = src->spi_ps_input_cntl_count;
    if (n > NVMTL_G1_MAX_PS_INPUT_CNTL) n = NVMTL_G1_MAX_PS_INPUT_CNTL;
    dst->n_ps_input_cntl = n;
    for (uint32_t i = 0; i < n; i++) dst->ps_input_cntl[i] = src->spi_ps_input_cntl[i];
    dst->has_discard = src->has_discard;
    dst->has_textures = src->has_textures;
    dst->user_sgpr_count = src->user_sgprs;
    dst->scratch_bytes_per_wave = src->scratch_bytes_per_wave;
}

static int g1_rt_register_isa(const nvmtl_g1_runtime_submit_io *io,
                              const nvmtl_g1_runtime_compiled_shader *c,
                              uint64_t *out_va)
{
    if (!io || !io->register_isa || !c || !c->isa || c->isa_bytes < 4u || (c->isa_bytes & 3u) != 0u)
        return -1;
    const uint32_t dwords = c->isa_bytes / 4u;
    uint64_t va = 0ull;
    const int rc = io->register_isa(io->ctx, (const uint32_t *)(const void *)c->isa, dwords, &va);
    if (rc != 0 || !g1_rt_va_aligned(va, NVMTL_G1_ISA_VA_ALIGN)) return -1;
    *out_va = va;
    return 0;
}

static uint64_t g1_rt_exec_err_to_mask(nvmtl_g1_exec_status st, uint64_t fallback_mask)
{
    switch (st) {
    case NVMTL_G1_EXEC_OK: return NVMTL_G1_FB_NONE;
    case NVMTL_G1_EXEC_ERR_ARG: return NVMTL_G1_FB_NULL_OR_MALFORMED;
    case NVMTL_G1_EXEC_ERR_FALLBACK:
        return fallback_mask ? fallback_mask : NVMTL_G1_FB_GATE_DISABLED;
    case NVMTL_G1_EXEC_ERR_SHADER_META: return NVMTL_G1_FB_UNSUPPORTED_SHADER;
    case NVMTL_G1_EXEC_ERR_TEX_DESC: return NVMTL_G1_FB_UNSUPPORTED_FMT;
    case NVMTL_G1_EXEC_ERR_FENCE: return NVMTL_G1_FB_NO_VMIDB_VA;
    case NVMTL_G1_EXEC_ERR_ATTR_RING:
    case NVMTL_G1_EXEC_ERR_SCRATCH:
    case NVMTL_G1_EXEC_ERR_OVERFLOW:
    case NVMTL_G1_EXEC_ERR_BARRIER_PLAN:
    case NVMTL_G1_EXEC_ERR_VALIDATE:
    default:
        return NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
    }
}

/* Helper: derive an nvmtl_g1_compositor_blend_regs from a captured draw/pipeline.
 * When the pipeline was registered with nvmtl_g1_runtime_capture_set_pipeline_blend(),
 * encode directly from the raw Metal descriptor (supports Replace, Premul SrcOver,
 * Straight Alpha, Additive, and partial writeMask; fails closed on unsupported blends).
 * Otherwise, map the legacy nvmtl_g1_pipeline_desc.blend + color_write_mask. */
static int g1_rt_resolve_draw_blend(const nvmtl_g1_draw_desc *d,
                                    const g1_rt_pipeline *p,
                                    nvmtl_g1_compositor_blend_regs *out)
{
    if (!d || !p || !out) return -1;
    if (p->has_mtl_blend) {
        return nvmtl_g1_runtime_encode_blend_state(&p->mtl_blend, out);
    }
    nvmtl_g1_mtl_blend_desc bd;
    memset(&bd, 0, sizeof bd);
    bd.mtl_write_mask = (uint32_t)d->pipeline.color_write_mask;
    bd.rgb_op = NVMTL_G1_MTL_BLEND_OP_ADD;
    bd.alpha_op = NVMTL_G1_MTL_BLEND_OP_ADD;
    switch (d->pipeline.blend) {
    case NVMTL_G1_BLEND_OPAQUE:
        bd.blending_enabled = 0;
        break;
    case NVMTL_G1_BLEND_PREMUL_SRCOVER:
        bd.blending_enabled = 1;
        bd.src_rgb = NVMTL_G1_MTL_BLEND_ONE;
        bd.dst_rgb = NVMTL_G1_MTL_BLEND_ONE_MINUS_SRC_ALPHA;
        bd.src_alpha = NVMTL_G1_MTL_BLEND_ONE;
        bd.dst_alpha = NVMTL_G1_MTL_BLEND_ONE_MINUS_SRC_ALPHA;
        break;
    case NVMTL_G1_BLEND_SRC_ALPHA_OVER:
        bd.blending_enabled = 1;
        bd.src_rgb = NVMTL_G1_MTL_BLEND_SRC_ALPHA;
        bd.dst_rgb = NVMTL_G1_MTL_BLEND_ONE_MINUS_SRC_ALPHA;
        bd.src_alpha = NVMTL_G1_MTL_BLEND_ONE;
        bd.dst_alpha = NVMTL_G1_MTL_BLEND_ONE_MINUS_SRC_ALPHA;
        break;
    default:
        return -1;
    }
    return nvmtl_g1_runtime_encode_blend_state(&bd, out);
}

/* Helper: rewrite an emitted G1a IB to apply per-draw P5-2 compositor extensions
 * (CB_BLEND0_CONTROL, SX_MRT0_BLEND_OPT, CB_TARGET_MASK, and clamped PA_SC_*_SCISSOR_TL/BR)
 * while preserving every other GFX11 packet, cold VRS/sample-loc reset, and inter-draw barrier.
 * Expects exec_draw_count draws in src_ib (same order as draw_regs[0..exec_draw_count-1]). */
static int g1_rt_patch_compositor_ib(const uint32_t *src_ib, size_t src_ndw,
                                     const nvmtl_g1_compositor_blend_regs *draw_blends,
                                     const nvmtl_g1_compositor_scissor_regs *draw_scissors,
                                     uint32_t draw_count,
                                     uint32_t *dst_ib, size_t dst_cap, size_t *dst_ndw_out)
{
    if (!src_ib || !dst_ib || !dst_ndw_out || !draw_blends || !draw_scissors) return -1;
    size_t pos = 0u;
    size_t out = 0u;
    uint32_t draw_idx = 0u;

    while (pos < src_ndw) {
        const uint32_t hdr = src_ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t count_field = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload_dw = (op == NVMTL_GFX11_PKT3_NOP && count_field == 0x3FFFu) ? 0u : (count_field + 1u);
        const size_t pkt_dw = 1u + (size_t)payload_dw;
        if (pkt_dw > src_ndw - pos) return -1;

        int handled = 0;
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG && payload_dw >= 2u && draw_idx < draw_count) {
            const uint32_t reg_idx = src_ib[pos + 1u] & 0xFFFFu;
            const uint32_t nvals = payload_dw - 1u;
            const uint32_t base_reg = NVMTL_GFX11_CONTEXT_REG_BASE + (reg_idx << 2);

            if (nvals == 1u && base_reg == NVMTL_R_028780_CB_BLEND0_CONTROL) {
                /* Emit updated CB_BLEND0_CONTROL + per-draw CB_TARGET_MASK. */
                if (out + 6u > dst_cap) return -1;
                dst_ib[out++] = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 2u);
                dst_ib[out++] = NVMTL_GFX11_CTX_IDX(NVMTL_R_028780_CB_BLEND0_CONTROL);
                dst_ib[out++] = draw_blends[draw_idx].cb_blend0_control;
                dst_ib[out++] = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 2u);
                dst_ib[out++] = NVMTL_GFX11_CTX_IDX(NVMTL_R_028238_CB_TARGET_MASK);
                dst_ib[out++] = draw_blends[draw_idx].cb_target_mask;
                handled = 1;
            } else if (nvals == 1u && base_reg == NVMTL_R_028760_SX_MRT0_BLEND_OPT) {
                if (out + 3u > dst_cap) return -1;
                dst_ib[out++] = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 2u);
                dst_ib[out++] = NVMTL_GFX11_CTX_IDX(NVMTL_R_028760_SX_MRT0_BLEND_OPT);
                dst_ib[out++] = draw_blends[draw_idx].sx_mrt0_blend_opt;
                handled = 1;
            } else if (nvals == 2u &&
                       (base_reg == NVMTL_R_028204_PA_SC_WINDOW_SCISSOR_TL ||
                        base_reg == NVMTL_R_028240_PA_SC_GENERIC_SCISSOR_TL ||
                        base_reg == NVMTL_R_028250_PA_SC_VPORT_SCISSOR_0_TL)) {
                /* Only patch per-draw scissor writes (preamble writes generic scissor before CB0,
                 * where value is 0x80000000 / 16384x16384). Detect per-draw writes after CB0
                 * by matching WINDOW/VPORT or non-16384 GENERIC. */
                const int is_preamble_gen = (base_reg == NVMTL_R_028240_PA_SC_GENERIC_SCISSOR_TL &&
                                             src_ib[pos + 2u] == (1u << 31) &&
                                             src_ib[pos + 3u] == (16384u | (16384u << 16)));
                if (!is_preamble_gen) {
                    if (out + 4u > dst_cap) return -1;
                    dst_ib[out++] = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 3u);
                    dst_ib[out++] = src_ib[pos + 1u];
                    dst_ib[out++] = draw_scissors[draw_idx].pa_sc_generic_scissor_tl;
                    dst_ib[out++] = draw_scissors[draw_idx].pa_sc_generic_scissor_br;
                    handled = 1;
                }
            }
        }

        if (!handled) {
            if (out + pkt_dw > dst_cap) return -1;
            memcpy(dst_ib + out, src_ib + pos, pkt_dw * sizeof(uint32_t));
            out += pkt_dw;
        }
        if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) {
            draw_idx++;
        }
        pos += pkt_dw;
    }

    if (draw_idx != draw_count) return -1;
    *dst_ndw_out = out;
    return 0;
}

static int g1_rt_encode_pass_internal(const nvmtl_g1_runtime_capture *cap,
                                      const nvmtl_g1_runtime_submit_io *io,
                                      int require_submit_cb,
                                      uint32_t *ib_out,
                                      size_t ib_cap_dw,
                                      size_t *ib_ndw_out,
                                      nvmtl_g1_runtime_submit_result *res_out,
                                      uint64_t *fail_mask_out)
{
    if (res_out) memset(res_out, 0, sizeof *res_out);
    if (ib_ndw_out) *ib_ndw_out = 0u;
    if (fail_mask_out) *fail_mask_out = NVMTL_G1_FB_NONE;
    if (!cap || !io || !res_out || !ib_out || !ib_ndw_out || ib_cap_dw == 0u) {
        if (fail_mask_out) *fail_mask_out = NVMTL_G1_FB_NULL_OR_MALFORMED;
        return -1;
    }

    uint64_t fail_mask = NVMTL_G1_FB_NULL_OR_MALFORMED;
    uint32_t *ib_buf = NULL;
    uint32_t *patched_ib = NULL;
    nvmtl_g1_exec_draw_aux *aux = NULL;
    nvmtl_g1_draw_desc *exec_draws = NULL;
    nvmtl_g1_compositor_blend_regs *draw_blends = NULL;
    nvmtl_g1_compositor_scissor_regs *draw_scissors = NULL;
    uint32_t *draw_src_idx = NULL;
    nvmtl_g1_runtime_compiled_shader vs_c, solid_c, tex_c;
    memset(&vs_c, 0, sizeof vs_c);
    memset(&solid_c, 0, sizeof solid_c);
    memset(&tex_c, 0, sizeof tex_c);
    int have_solid = 0, have_tex = 0;

    if (!nvmtl_g1_runtime_enabled()) {
        fail_mask = NVMTL_G1_FB_GATE_DISABLED;
        goto fail;
    }
    nvmtl_g1_runtime_gate rg;
    nvmtl_g1_runtime_gate_get(&rg);
    if (!rg.active || rg.gate.effective_mode != NVMTL_G1_BACKEND_NATIVE) {
        fail_mask = NVMTL_G1_FB_GATE_DISABLED;
        goto fail;
    }
    if (cap->ineligible_mask != NVMTL_G1_FB_NONE) {
        fail_mask = cap->ineligible_mask;
        goto fail;
    }
    if (cap->draw_overflow) {
        fail_mask = NVMTL_G1_FB_NULL_OR_MALFORMED;
        goto fail;
    }
    if (!io->register_isa || !io->alloc_scratch || (require_submit_cb && !io->submit_ib)) {
        fail_mask = NVMTL_G1_FB_NULL_OR_MALFORMED;
        goto fail;
    }
    if (cap->draw_count == 0u || cap->draw_count > NVMTL_G1_MAX_DRAWS_PER_PASS) {
        fail_mask = NVMTL_G1_FB_NULL_OR_MALFORMED;
        goto fail;
    }

    /* 1. Validate color target format & pass-level invariants first so unsupported formats/MSAA/depth
     *    always report their exact fallback reason before per-draw blend/scissor refinement. */
    nvmtl_g1_render_pass_desc pass = cap->pass;
    pass.draws = (cap->draw_count > 0u) ? (nvmtl_g1_draw_desc *)cap->draws : NULL;
    pass.draw_count = cap->draw_count;

    const nvmtl_g1_surface_desc *rt_surf = &cap->pass.color[0].surface;
    const uint32_t rt_w = (cap->pass.render_target_width > 0u) ? cap->pass.render_target_width : rt_surf->width;
    const uint32_t rt_h = (cap->pass.render_target_height > 0u) ? cap->pass.render_target_height : rt_surf->height;

    exec_draws = (nvmtl_g1_draw_desc *)calloc(cap->draw_count, sizeof *exec_draws);
    draw_blends = (nvmtl_g1_compositor_blend_regs *)calloc(cap->draw_count, sizeof *draw_blends);
    draw_scissors = (nvmtl_g1_compositor_scissor_regs *)calloc(cap->draw_count, sizeof *draw_scissors);
    draw_src_idx = (uint32_t *)calloc(cap->draw_count, sizeof *draw_src_idx);
    if (!exec_draws || !draw_blends || !draw_scissors || !draw_src_idx) {
        fail_mask = NVMTL_G1_FB_NULL_OR_MALFORMED;
        goto fail;
    }

    int need_compositor_patch = 0;
    uint32_t active_draws = 0u;
    int saw_unsupported_blend = 0;
    for (uint32_t i = 0u; i < cap->draw_count; i++) {
        const nvmtl_g1_draw_desc *d = &cap->draws[i];
        const uint32_t pi = cap->draw_pipe_idx[i];
        if (pi >= cap->n_pipes) {
            fail_mask = NVMTL_G1_FB_UNSUPPORTED_SHADER;
            goto fail;
        }
        const g1_rt_pipeline *p = &cap->pipes[pi];

        nvmtl_g1_compositor_blend_regs bregs;
        if (g1_rt_resolve_draw_blend(d, p, &bregs) != 0) {
            saw_unsupported_blend = 1;
            memset(&bregs, 0, sizeof bregs);
            bregs.mode = NVMTL_G1_COMP_BLEND_UNSUPPORTED;
        }
        /* Validate & clamp scissor against RT bounds (overflow-safe). */
        nvmtl_g1_compositor_scissor_regs sregs;
        if (rt_w > 0u && rt_h > 0u && rt_w <= NVMTL_GFX11_RT_MAX_DIM && rt_h <= NVMTL_GFX11_RT_MAX_DIM) {
            if (nvmtl_g1_runtime_encode_scissor_regs(d->has_scissor ? &d->scissor : NULL,
                                                     rt_w, rt_h, &sregs) != 0) {
                fail_mask = NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
                goto fail;
            }
            if (sregs.is_empty) {
                /* Zero-area scissor draw is a clean no-op; skip emitting it. */
                continue;
            }
        } else {
            memset(&sregs, 0, sizeof sregs);
        }

        nvmtl_g1_draw_desc nd = *d;
        if (!saw_unsupported_blend) {
            /* If P5-2 extended blend (Additive, straight alpha with alpha_src=SRC_ALPHA) or partial
             * writeMask is used, normalize the classifier copy to a G1a-accepted blend/mask so
             * nvmtl_g1_classify_pass() still validates every other invariant (surface, tiling,
             * MSAA, depth, primitive, sampler, format) and then g1_rt_patch_compositor_ib() writes
             * the exact GFX11 CB_BLEND0_CONTROL, SX_MRT0_BLEND_OPT, and CB_TARGET_MASK. */
            const int is_ext_blend = (bregs.mode == NVMTL_G1_COMP_BLEND_ADDITIVE) ||
                                     (bregs.mode == NVMTL_G1_COMP_BLEND_STRAIGHT_ALPHA &&
                                      p->has_mtl_blend && p->mtl_blend.src_alpha == NVMTL_G1_MTL_BLEND_SRC_ALPHA);
            const int is_partial_mask = (bregs.cb_target_mask != 0xFu);
            if (is_ext_blend || is_partial_mask || d->has_scissor) {
                need_compositor_patch = 1;
            }
            if (bregs.mode == NVMTL_G1_COMP_BLEND_ADDITIVE) {
                nd.pipeline.blend = NVMTL_G1_BLEND_PREMUL_SRCOVER;
            } else if (bregs.mode == NVMTL_G1_COMP_BLEND_STRAIGHT_ALPHA) {
                nd.pipeline.blend = NVMTL_G1_BLEND_SRC_ALPHA_OVER;
            } else if (bregs.mode == NVMTL_G1_COMP_BLEND_PREMUL_SRCOVER) {
                nd.pipeline.blend = NVMTL_G1_BLEND_PREMUL_SRCOVER;
            } else {
                nd.pipeline.blend = NVMTL_G1_BLEND_OPAQUE;
            }
            nd.pipeline.color_write_mask = 0xFu;
        }

        exec_draws[active_draws] = nd;
        draw_blends[active_draws] = bregs;
        draw_scissors[active_draws] = sregs;
        draw_src_idx[active_draws] = i;
        active_draws++;
    }

    if (active_draws == 0u) {
        /* All draws had empty/zero-area scissors: fail closed cleanly without submitting an empty IB. */
        fail_mask = NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
        goto fail;
    }

    pass.draws = exec_draws;
    pass.draw_count = active_draws;

    nvmtl_g1_gate_config gate = rg.gate;
    nvmtl_g1_pass_verdict verdict;
    memset(&verdict, 0, sizeof verdict);
    nvmtl_g1_classify_pass(&gate, &pass, &verdict);
    res_out->verdict = verdict;
    if (!verdict.eligible || !verdict.execute_native || verdict.fallback_mask != NVMTL_G1_FB_NONE) {
        fail_mask = verdict.fallback_mask ? verdict.fallback_mask : NVMTL_G1_FB_GATE_DISABLED;
        if (saw_unsupported_blend) fail_mask |= NVMTL_G1_FB_UNSUPPORTED_BLEND;
        goto fail;
    }
    if (saw_unsupported_blend) {
        fail_mask = NVMTL_G1_FB_UNSUPPORTED_BLEND;
        goto fail;
    }
    /* The offscreen runtime path executes G1a archetypes only. Even when NVMTL_RENDER_ALLOW_G1B=1
     * lets a G1b format/blend/archetype pass classification, keep it fail-closed on RADV. */
    if (verdict.required_tier != NVMTL_G1_TIER_G1A) {
        fail_mask = NVMTL_G1_FB_UNSUPPORTED_SHADER;
        if (pass.color_attachment_count >= 1u &&
            (pass.color[0].surface.format == NVMTL_G1_FMT_BGR10A2_UNORM ||
             pass.color[0].surface.format == NVMTL_G1_FMT_RGBA16_FLOAT))
            fail_mask = NVMTL_G1_FB_UNSUPPORTED_FMT;
        goto fail;
    }
    /* Explicit CB0 format validation for the 4 supported 8-bit UNORM/sRGB targets. */
    nvmtl_g1_compositor_cb0_format_regs cb0_fmt_check;
    if (nvmtl_g1_runtime_encode_cb0_format(pass.color[0].surface.format,
                                           NVMTL_V_028714_SPI_SHADER_FP16_ABGR,
                                           &cb0_fmt_check) != 0) {
        fail_mask = NVMTL_G1_FB_UNSUPPORTED_FMT;
        goto fail;
    }
    if (verdict.requires_clear_draw) {
        fail_mask = NVMTL_G1_FB_UNSUPPORTED_LOAD_STORE;
        goto fail;
    }
    if (pass.draw_count == 0u || pass.draw_count > NVMTL_G1_MAX_DRAWS_PER_PASS) {
        fail_mask = NVMTL_G1_FB_NULL_OR_MALFORMED;
        goto fail;
    }
    if (!g1_rt_attr_ring_valid(io->attr_ring_va, io->attr_ring_bytes)) {
        fail_mask = NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
        goto fail;
    }
    if (io->fence_va != 0ull && !g1_rt_va_aligned(io->fence_va, NVMTL_G1_EXEC_FENCE_ALIGN)) {
        fail_mask = NVMTL_G1_FB_NO_VMIDB_VA;
        goto fail;
    }

    /* 1. Shader analysis across all active draws: only G1a solid-fill and 1-texture quad archetypes. */
    const char *vs_air = NULL;
    const char *solid_air = NULL;
    const char *tex_air = NULL;
    int need_solid = 0, need_tex = 0;
    for (uint32_t i = 0u; i < pass.draw_count; i++) {
        const nvmtl_g1_draw_desc *d = &pass.draws[i];
        const uint32_t orig_i = draw_src_idx[i];
        const uint32_t pi = cap->draw_pipe_idx[orig_i];
        if (pi >= cap->n_pipes) {
            fail_mask = NVMTL_G1_FB_UNSUPPORTED_SHADER;
            goto fail;
        }
        const g1_rt_pipeline *p = &cap->pipes[pi];
        if (!p->vs_air || !p->vs_air[0] || !p->ps_air || !p->ps_air[0]) {
            fail_mask = NVMTL_G1_FB_UNSUPPORTED_SHADER;
            goto fail;
        }
        if (!vs_air) vs_air = p->vs_air;
        else if (strcmp(vs_air, p->vs_air) != 0) {
            fail_mask = NVMTL_G1_FB_UNSUPPORTED_SHADER;
            goto fail;
        }
        const nvmtl_g1_shader_archetype arch = d->pipeline.archetype;
        if (arch == NVMTL_G1_SHADER_SOLID_FILL) {
            if (d->n_frag_textures != 0u || d->n_frag_samplers != 0u) {
                fail_mask = NVMTL_G1_FB_UNSUPPORTED_SHADER;
                goto fail;
            }
            if (!solid_air) solid_air = p->ps_air;
            else if (strcmp(solid_air, p->ps_air) != 0) {
                fail_mask = NVMTL_G1_FB_UNSUPPORTED_SHADER;
                goto fail;
            }
            need_solid = 1;
        } else if (arch == NVMTL_G1_SHADER_TEXTURED_QUAD) {
            if (d->n_frag_textures != 1u) {
                fail_mask = NVMTL_G1_FB_UNSUPPORTED_SHADER;
                goto fail;
            }
            if (d->n_frag_samplers > 1u) {
                fail_mask = NVMTL_G1_FB_UNSUPPORTED_SAMPLER;
                goto fail;
            }
            if (!tex_air) tex_air = p->ps_air;
            else if (strcmp(tex_air, p->ps_air) != 0) {
                fail_mask = NVMTL_G1_FB_UNSUPPORTED_SHADER;
                goto fail;
            }
            need_tex = 1;
        } else {
            fail_mask = NVMTL_G1_FB_UNSUPPORTED_SHADER;
            goto fail;
        }
    }

    /* 2. Compile VS/PS through Graphics ABI v2 hook (default OFF / fail-closed). */
    if (nvmtl_g1_runtime_compile_graphics_air(vs_air, NULLARC_AIR_NIR_STAGE_VERTEX, 0, &vs_c) != 0) {
        fail_mask = NVMTL_G1_FB_UNSUPPORTED_SHADER;
        goto fail;
    }
    if (need_solid) {
        if (nvmtl_g1_runtime_compile_graphics_air(solid_air, NULLARC_AIR_NIR_STAGE_FRAGMENT, 0, &solid_c) != 0) {
            fail_mask = NVMTL_G1_FB_UNSUPPORTED_SHADER;
            goto fail;
        }
        /* user_sgprs == 4 selects the executor's inline constant-color path, which would ignore the
         * shader's real uniform buffer; user_sgprs < 2 cannot carry a 64-bit UBO BDA. */
        if (solid_c.user_sgprs == 4u || solid_c.user_sgprs < 2u) {
            fail_mask = NVMTL_G1_FB_UNSUPPORTED_SHADER;
            goto fail;
        }
        have_solid = 1;
    }
    if (need_tex) {
        if (nvmtl_g1_runtime_compile_graphics_air(tex_air, NULLARC_AIR_NIR_STAGE_FRAGMENT, 1, &tex_c) != 0) {
            fail_mask = NVMTL_G1_FB_UNSUPPORTED_SHADER;
            goto fail;
        }
        if (tex_c.user_sgprs < 4u || !tex_c.has_textures || tex_c.n_textures == 0u) {
            fail_mask = NVMTL_G1_FB_UNSUPPORTED_SHADER;
            goto fail;
        }
        have_tex = 1;
    }

    /* 3. Register ISA into VMID B. */
    uint64_t vs_va = 0ull, solid_va = 0ull, tex_va = 0ull;
    if (g1_rt_register_isa(io, &vs_c, &vs_va) != 0) {
        fail_mask = NVMTL_G1_FB_UNSUPPORTED_SHADER;
        goto fail;
    }
    if (have_solid && g1_rt_register_isa(io, &solid_c, &solid_va) != 0) {
        fail_mask = NVMTL_G1_FB_UNSUPPORTED_SHADER;
        goto fail;
    }
    if (have_tex && g1_rt_register_isa(io, &tex_c, &tex_va) != 0) {
        fail_mask = NVMTL_G1_FB_UNSUPPORTED_SHADER;
        goto fail;
    }

    nvmtl_g1_exec_shader_set sh;
    memset(&sh, 0, sizeof sh);
    g1_rt_fill_vs(&sh.quad_vs, &vs_c, vs_va);
    if (have_solid) g1_rt_fill_ps(&sh.solid_ps, &solid_c, solid_va);
    if (have_tex) g1_rt_fill_ps(&sh.textured_ps, &tex_c, tex_va);

    /* 4. Graphics scratch ring (only when any bound shader has SCRATCH_EN). */
    uint32_t max_scratch = 0u;
    if ((sh.quad_vs.rsrc2 & NVMTL_G1_RSRC2_SCRATCH_EN) != 0u && sh.quad_vs.scratch_bytes_per_wave > max_scratch)
        max_scratch = sh.quad_vs.scratch_bytes_per_wave;
    if (have_solid && (sh.solid_ps.rsrc2 & NVMTL_G1_RSRC2_SCRATCH_EN) != 0u &&
        sh.solid_ps.scratch_bytes_per_wave > max_scratch)
        max_scratch = sh.solid_ps.scratch_bytes_per_wave;
    if (have_tex && (sh.textured_ps.rsrc2 & NVMTL_G1_RSRC2_SCRATCH_EN) != 0u &&
        sh.textured_ps.scratch_bytes_per_wave > max_scratch)
        max_scratch = sh.textured_ps.scratch_bytes_per_wave;

    uint64_t scratch_va = 0ull;
    uint32_t scratch_bytes = 0u;
    if (max_scratch > 0u) {
        const int rc = io->alloc_scratch(io->ctx, max_scratch, NVMTL_G1_SCRATCH_DEFAULT_WAVES_PHOENIX,
                                         &scratch_va, &scratch_bytes);
        if (rc != 0 || !g1_rt_va_aligned(scratch_va, NVMTL_G1_SCRATCH_BASE_ALIGN) ||
            scratch_bytes < max_scratch) {
            fail_mask = NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
            goto fail;
        }
    }

    /* 5. Per-draw uniform/set-0 payload. */
    aux = (nvmtl_g1_exec_draw_aux *)calloc(pass.draw_count, sizeof *aux);
    if (!aux) {
        fail_mask = NVMTL_G1_FB_NULL_OR_MALFORMED;
        goto fail;
    }
    uint32_t set0_slot = 0u;
    const int vs_needs_ubo = (vs_c.user_sgprs >= 2u) &&
                             !(vs_c.user_sgprs == 12u && vs_c.vs_has_attr_ring);
    for (uint32_t i = 0u; i < pass.draw_count; i++) {
        const uint32_t orig_i = draw_src_idx[i];
        aux[i].dst_rect[0] = 0.0f;
        aux[i].dst_rect[1] = 0.0f;
        aux[i].dst_rect[2] = 0.0f;
        aux[i].dst_rect[3] = 0.0f;
        aux[i].uv_rect[0] = 0.0f;
        aux[i].uv_rect[1] = 0.0f;
        aux[i].uv_rect[2] = 0.0f;
        aux[i].uv_rect[3] = 0.0f;
        aux[i].color_rgba[0] = 1.0f;
        aux[i].color_rgba[1] = 1.0f;
        aux[i].color_rgba[2] = 1.0f;
        aux[i].color_rgba[3] = 1.0f;
        aux[i].vs_ubo_va = cap->draw_vs_ubo_va[orig_i];
        aux[i].ps_ubo_va = cap->draw_ps_ubo_va[orig_i];

        if (vs_needs_ubo && aux[i].vs_ubo_va == 0ull) {
            fail_mask = NVMTL_G1_FB_NO_VMIDB_VA;
            goto fail;
        }
        const nvmtl_g1_shader_archetype arch = pass.draws[i].pipeline.archetype;
        if (arch == NVMTL_G1_SHADER_SOLID_FILL) {
            if (solid_c.user_sgprs >= 2u && aux[i].ps_ubo_va == 0ull) {
                fail_mask = NVMTL_G1_FB_NO_VMIDB_VA;
                goto fail;
            }
        } else {
            if (tex_c.user_sgprs >= 2u && aux[i].ps_ubo_va == 0ull) {
                fail_mask = NVMTL_G1_FB_NO_VMIDB_VA;
                goto fail;
            }
            if (io->set0_va == 0ull || (io->set0_va & (NVMTL_G1_RUNTIME_SET0_SLOT_BYTES - 1u)) != 0ull ||
                (uint32_t)(io->set0_va >> 32) != NVMTL_PM4_DESC_PTR_HIGH ||
                !io->set0_cpu_buf) {
                fail_mask = NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
                goto fail;
            }
            const size_t need_bytes = (size_t)NVMTL_G1_RUNTIME_SET0_SLOT_BYTES * (size_t)(set0_slot + 1u);
            if (io->set0_cap < need_bytes) {
                fail_mask = NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
                goto fail;
            }
            aux[i].set0_table_va = io->set0_va + (uint64_t)NVMTL_G1_RUNTIME_SET0_SLOT_BYTES * (uint64_t)set0_slot;
            set0_slot++;
        }
    }

    /* 6. Encode the pass through the standalone G1a PM4 executor. */
    ib_buf = (uint32_t *)malloc((size_t)NVMTL_G1_RUNTIME_MAX_IB_DWORDS * sizeof(uint32_t));
    if (!ib_buf) {
        fail_mask = NVMTL_G1_FB_NULL_OR_MALFORMED;
        goto fail;
    }
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, ib_buf, (size_t)(NVMTL_G1_RUNTIME_MAX_IB_DWORDS - 2u));
    if (io->set0_cpu_buf && io->set0_cap > 0u) memset(io->set0_cpu_buf, 0, io->set0_cap);

    nvmtl_g1_exec_pass_input pin;
    memset(&pin, 0, sizeof pin);
    pin.gate = &gate;
    pin.pass = &pass;
    pin.draw_aux = aux;
    pin.shaders = &sh;
    pin.attr_ring_va = io->attr_ring_va;
    pin.attr_ring_bytes = io->attr_ring_bytes;
    pin.scratch_va = scratch_va;
    pin.scratch_bytes = scratch_bytes;
    pin.scratch_waves = 0u;
    pin.fence_va = io->fence_va;
    pin.fence_seq = io->fence_seq;
    pin.set0_cpu_buf = io->set0_cpu_buf;
    pin.set0_cpu_cap = io->set0_cap;
    pin.clear_vs_ubo_va = 0ull;
    pin.clear_ps_ubo_va = 0ull;

    nvmtl_g1_exec_result eres;
    memset(&eres, 0, sizeof eres);
    const nvmtl_g1_exec_status est = nvmtl_g1_exec_encode_pass(&ib, &pin, &eres);
    res_out->exec = eres;
    if (est != NVMTL_G1_EXEC_OK) {
        fail_mask = g1_rt_exec_err_to_mask(est, eres.verdict.fallback_mask);
        goto fail;
    }

    uint32_t *final_ib = ib_buf;
    size_t final_ndw = ib.ndw;

    if (need_compositor_patch) {
        patched_ib = (uint32_t *)malloc((size_t)NVMTL_G1_RUNTIME_MAX_IB_DWORDS * sizeof(uint32_t));
        if (!patched_ib) {
            fail_mask = NVMTL_G1_FB_NULL_OR_MALFORMED;
            goto fail;
        }
        size_t p_ndw = 0u;
        if (g1_rt_patch_compositor_ib(ib_buf, ib.ndw, draw_blends, draw_scissors, pass.draw_count,
                                      patched_ib, (size_t)(NVMTL_G1_RUNTIME_MAX_IB_DWORDS - 2u), &p_ndw) != 0) {
            fail_mask = NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
            goto fail;
        }
        nvmtl_g1_exec_validate_info pvinfo;
        if (nvmtl_g1_exec_validate_ib(patched_ib, p_ndw, 1, io->fence_va != 0ull ? 1 : 0, &pvinfo) != NVMTL_G1_EXEC_OK) {
            fail_mask = NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
            goto fail;
        }
        final_ib = patched_ib;
        final_ndw = p_ndw;
    }

    if (final_ndw > ib_cap_dw || final_ndw > (size_t)(NVMTL_G1_RUNTIME_MAX_IB_DWORDS - 2u)) {
        fail_mask = NVMTL_G1_FB_UNSUPPORTED_LAYOUT;
        goto fail;
    }

    /* 7. Independent re-validation of all emitted GFX11 hardware invariants (for every bound PS). */
    const char *verr = NULL;
    if (have_solid &&
        nvmtl_g1_runtime_validate_ib_invariants(final_ib, final_ndw, &sh.quad_vs, &sh.solid_ps, &verr) != 0) {
        fail_mask = NVMTL_G1_FB_UNSUPPORTED_SHADER;
        goto fail;
    }
    if (have_tex &&
        nvmtl_g1_runtime_validate_ib_invariants(final_ib, final_ndw, &sh.quad_vs, &sh.textured_ps, &verr) != 0) {
        fail_mask = NVMTL_G1_FB_UNSUPPORTED_SHADER;
        goto fail;
    }

    memcpy(ib_out, final_ib, final_ndw * sizeof(uint32_t));
    *ib_ndw_out = final_ndw;

    res_out->seqno = 0ull;
    res_out->ib_dwords = (uint32_t)final_ndw;
    res_out->draws_emitted = eres.draws_emitted;
    res_out->set0_bytes_written = eres.set0_bytes_written;
    res_out->exec = eres;
    res_out->exec.ib_dwords_written = (uint32_t)final_ndw;
    res_out->verdict = eres.verdict;

    free(ib_buf);
    free(patched_ib);
    free(aux);
    free(exec_draws);
    free(draw_blends);
    free(draw_scissors);
    free(draw_src_idx);
    nvmtl_g1_runtime_compiled_shader_free(&vs_c);
    nvmtl_g1_runtime_compiled_shader_free(&solid_c);
    nvmtl_g1_runtime_compiled_shader_free(&tex_c);
    return 0;

fail:
    if (fail_mask_out) *fail_mask_out = fail_mask;
    free(ib_buf);
    free(patched_ib);
    free(aux);
    free(exec_draws);
    free(draw_blends);
    free(draw_scissors);
    free(draw_src_idx);
    nvmtl_g1_runtime_compiled_shader_free(&vs_c);
    nvmtl_g1_runtime_compiled_shader_free(&solid_c);
    nvmtl_g1_runtime_compiled_shader_free(&tex_c);
    return -1;
}

int nvmtl_g1_runtime_encode_pass_ib(const nvmtl_g1_runtime_capture *cap,
                                    const nvmtl_g1_runtime_submit_io *io,
                                    uint32_t *ib_out,
                                    size_t ib_cap_dw,
                                    size_t *ib_ndw_out,
                                    nvmtl_g1_runtime_submit_result *res_out,
                                    uint64_t *fail_mask_out)
{
    return g1_rt_encode_pass_internal(cap, io, 0, ib_out, ib_cap_dw, ib_ndw_out, res_out, fail_mask_out);
}

int nvmtl_g1_runtime_encode_and_submit(const nvmtl_g1_runtime_capture *cap,
                                       const nvmtl_g1_runtime_submit_io *io,
                                       nvmtl_g1_runtime_submit_result *res_out)
{
    (void)__atomic_fetch_add(&g1_rt_st_attempts, 1ull, __ATOMIC_RELAXED);
    if (res_out) memset(res_out, 0, sizeof *res_out);
    if (!cap || !io || !res_out) {
        nvmtl_g1_runtime_note_attempt_fallback(NVMTL_G1_FB_NULL_OR_MALFORMED);
        return -1;
    }

    uint32_t *ib_buf = (uint32_t *)malloc((size_t)NVMTL_G1_RUNTIME_MAX_IB_DWORDS * sizeof(uint32_t));
    if (!ib_buf) {
        nvmtl_g1_runtime_note_attempt_fallback(NVMTL_G1_FB_NULL_OR_MALFORMED);
        return -1;
    }

    size_t final_ndw = 0u;
    uint64_t fail_mask = NVMTL_G1_FB_NULL_OR_MALFORMED;
    if (g1_rt_encode_pass_internal(cap, io, 1, ib_buf,
                                   (size_t)(NVMTL_G1_RUNTIME_MAX_IB_DWORDS - 2u),
                                   &final_ndw, res_out, &fail_mask) != 0) {
        free(ib_buf);
        nvmtl_g1_runtime_note_attempt_fallback(fail_mask);
        return -1;
    }

    /* 8. Append the two verified tail NOPs required by the async raw-IB submitter. */
    ib_buf[final_ndw] = NVMTL_PM4_VERIFIED_CLEAR_NOP;
    ib_buf[final_ndw + 1u] = NVMTL_PM4_VERIFIED_CLEAR_NOP;
    const uint32_t total_dwords = (uint32_t)(final_ndw + 2u);

    /* 9. Collect VMID A poison ranges and submit. */
    uint64_t p_va[NVMTL_G1_RUNTIME_MAX_POISON];
    uint64_t p_sz[NVMTL_G1_RUNTIME_MAX_POISON];
    const int n_poison = nvmtl_g1_runtime_capture_poison(cap, p_va, p_sz, NVMTL_G1_RUNTIME_MAX_POISON);
    if (n_poison < 0) {
        free(ib_buf);
        nvmtl_g1_runtime_note_attempt_fallback(NVMTL_G1_FB_UNSUPPORTED_LAYOUT);
        return -1;
    }
    uint64_t seqno = 0ull;
    const int sret = io->submit_ib(io->ctx, ib_buf, total_dwords,
                                   n_poison > 0 ? p_va : NULL, n_poison > 0 ? p_sz : NULL,
                                   (uint32_t)n_poison, &seqno);
    free(ib_buf);
    if (sret != 0) {
        nvmtl_g1_runtime_note_attempt_fallback(NVMTL_G1_FB_UNSUPPORTED_LAYOUT);
        return -1;
    }

    nvmtl_g1_runtime_note_attempt_hit();
    res_out->seqno = seqno;
    res_out->ib_dwords = total_dwords;
    return 0;
}
