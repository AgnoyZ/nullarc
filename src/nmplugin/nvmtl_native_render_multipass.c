/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_render_multipass.c - Native Render P6-2 (Item 179):
 * Unified Multi-Pass & RenderTarget-to-Texture Offscreen Rendering Coordinator
 * (G1 2D Compositor + G2 3D Pipeline + Inter-Pass Barriers + Opt-In Shadow Pixel Diff).
 *
 * Pure C11, ZERO Objective-C, ZERO Vulkan, ZERO Mesa runtime, ZERO IOKit calls.
 * Compiles standalone under -std=c11 -Wall -Wextra -Werror with ASan+UBSan.
 */

#include "nvmtl_native_render_multipass.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Wave 18C (Item 273): GFX11 1x SPI_BARYC_CNTL whitelist shared with W18C-NM1 (nvmtl_gfx11_spi_baryc.h).
 * When that header is not present yet (parallel-track branch), the identical contract is inlined here:
 *   {0x00000000 CENTER, 0x00020000 SAMPLE} are the only safe 1x values; every other bit fails closed. */
#if defined(__has_include)
#if __has_include("nvmtl_gfx11_spi_baryc.h")
#include "nvmtl_gfx11_spi_baryc.h"
#endif
#endif
#ifndef NVMTL_GFX11_SPI_BARYC_H
#define NVMTL_GFX11_SPI_BARYC_H
#define NVMTL_GFX11_SPI_BARYC_SAMPLE          0x00020000u
#define NVMTL_GFX11_SPI_BARYC_CENTER          0x00000000u
#define NVMTL_GFX11_SPI_BARYC_POS_FLOAT_MASK  0x00000F00u
#define NVMTL_GFX11_SPI_BARYC_VALID_MASK      0x00030000u
static inline __attribute__((unused)) int nvmtl_gfx11_spi_baryc_valid_1x_raw(uint32_t cntl) {
    return (cntl == NVMTL_GFX11_SPI_BARYC_SAMPLE ||
            cntl == NVMTL_GFX11_SPI_BARYC_CENTER) ? 1 : 0;
}
static inline __attribute__((unused)) int nvmtl_gfx11_spi_baryc_valid(uint32_t cntl, uint32_t spi_ps_input_ena) {
    if ((cntl & ~NVMTL_GFX11_SPI_BARYC_VALID_MASK) != 0u) return 0;
    if (cntl == NVMTL_GFX11_SPI_BARYC_SAMPLE) return 1;
    if (cntl == NVMTL_GFX11_SPI_BARYC_CENTER)
        return (spi_ps_input_ena & NVMTL_GFX11_SPI_BARYC_POS_FLOAT_MASK) != 0u;
    return 0;
}
#endif

/* ---- Thread-Local Diagnostic & Atomic Telemetry ----------------------------------------------------------------- */

static _Thread_local const char *mp_tls_err = NULL;
/* Wave 18B W18B-NM1 (Item 272): exact TLS fallback mask of the most recent mp_fail() refusal
 * (cleared at multipass entry/success) + current pass index for the NVMTL_RENDER_G2_LOG=1 line. */
static _Thread_local uint64_t mp_tls_fail_mask = 0ull;
static _Thread_local uint32_t mp_tls_pass_index = 0u;
/* Wave 18C (Item 273): formatted SPI_BARYC_CNTL rejection message (stable for the caller's info pointer). */
static _Thread_local char mp_tls_baryc_err[96];
static int mp_ranges_overlap(uint64_t a_va, uint64_t a_sz, uint64_t b_va, uint64_t b_sz);

static uint64_t mp_st_attempts = 0ull;
static uint64_t mp_st_submits = 0ull;
static uint64_t mp_st_fallbacks = 0ull;
static uint64_t mp_st_passes_emitted = 0ull;
static uint64_t mp_st_transitions_emitted = 0ull;
static uint64_t mp_st_rt_to_tex_edges = 0ull;
static uint64_t mp_st_reason_hist[NVMTL_MP_FB_REASON_COUNT];

const char *nvmtl_mp_last_error(void)
{
    return mp_tls_err ? mp_tls_err : "";
}

uint64_t nvmtl_mp_last_fail_mask(void)
{
    return mp_tls_fail_mask;
}

void nvmtl_mp_note_skip_reason(const char *reason)
{
    /* Wave 18C (Item 273): a non-encode skip (e.g. shadow-diff skips a same-CB multi-pass sequence) records
     * a truthful reason for the NVMTL_RENDER_G2_LOG=1 mp-refuse line. mp_mask stays 0x0 and multipass
     * fallback histograms/counters are untouched. reason must be a static literal string. */
    mp_tls_err = (reason && reason[0] != '\0') ? reason : "multipass skipped";
    mp_tls_fail_mask = 0ull;
    mp_tls_pass_index = 0u;
}

/* Wave 18B W18B-NM1 (Item 272): self-contained exact-"1" gate for multipass refusal logging.
 * Matches nvmtl_g2_runtime_log_enabled()'s exact strcmp(v, "1") == 0 semantics without a cross-file
 * dependency; unset, "0", "true", or any other value keeps the log silent. */
static int mp_log_enabled(void)
{
    const char *v = getenv("NVMTL_RENDER_G2_LOG");
    return (v && strcmp(v, "1") == 0) ? 1 : 0;
}

void nvmtl_mp_stats_reset(void)
{
    __atomic_store_n(&mp_st_attempts, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&mp_st_submits, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&mp_st_fallbacks, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&mp_st_passes_emitted, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&mp_st_transitions_emitted, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&mp_st_rt_to_tex_edges, 0ull, __ATOMIC_RELAXED);
    for (uint32_t i = 0u; i < NVMTL_MP_FB_REASON_COUNT; i++)
        __atomic_store_n(&mp_st_reason_hist[i], 0ull, __ATOMIC_RELAXED);
}

void nvmtl_mp_stats_get(nvmtl_mp_stats *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->multipass_attempts = __atomic_load_n(&mp_st_attempts, __ATOMIC_RELAXED);
    out->multipass_submits = __atomic_load_n(&mp_st_submits, __ATOMIC_RELAXED);
    out->multipass_fallbacks = __atomic_load_n(&mp_st_fallbacks, __ATOMIC_RELAXED);
    out->multipass_passes_emitted = __atomic_load_n(&mp_st_passes_emitted, __ATOMIC_RELAXED);
    out->multipass_transitions_emitted = __atomic_load_n(&mp_st_transitions_emitted, __ATOMIC_RELAXED);
    out->multipass_rt_to_tex_edges = __atomic_load_n(&mp_st_rt_to_tex_edges, __ATOMIC_RELAXED);
    for (uint32_t i = 0u; i < NVMTL_MP_FB_REASON_COUNT; i++)
        out->fallback_reason_hist[i] = __atomic_load_n(&mp_st_reason_hist[i], __ATOMIC_RELAXED);
}

static void mp_record_fallback_bits(uint64_t fallback_mask)
{
    (void)__atomic_fetch_add(&mp_st_fallbacks, 1ull, __ATOMIC_RELAXED);
    for (uint32_t i = 0u; i < NVMTL_MP_FB_REASON_COUNT; i++) {
        if ((fallback_mask & (1ull << i)) != 0ull)
            (void)__atomic_fetch_add(&mp_st_reason_hist[i], 1ull, __ATOMIC_RELAXED);
    }
}

void nvmtl_mp_note_refusal(uint64_t fallback_mask)
{
    (void)__atomic_fetch_add(&mp_st_attempts, 1ull, __ATOMIC_RELAXED);
    mp_record_fallback_bits(fallback_mask);
}

size_t nvmtl_mp_format_stats(const nvmtl_mp_stats *st, char *buf, size_t buf_len)
{
    if (!buf || buf_len == 0u) return 0u;
    if (!st) {
        buf[0] = '\0';
        return 0u;
    }
    int n = snprintf(
        buf, buf_len,
        "multipass_attempts=%" PRIu64 " multipass_submits=%" PRIu64
        " multipass_fallbacks=%" PRIu64 " multipass_passes_emitted=%" PRIu64
        " multipass_transitions_emitted=%" PRIu64 " multipass_rt_to_tex_edges=%" PRIu64
        " fb_gate_off=%" PRIu64 " fb_empty_or_overflow=%" PRIu64
        " fb_feedback_loop=%" PRIu64 " fb_pass_ineligible=%" PRIu64
        " fb_invariant_reject=%" PRIu64 " fb_mixed_unsupported=%" PRIu64
        " fb_io_or_submit=%" PRIu64 " fb_null_or_malformed=%" PRIu64
        " fb_commit_bridge_off=%" PRIu64,
        st->multipass_attempts, st->multipass_submits, st->multipass_fallbacks,
        st->multipass_passes_emitted, st->multipass_transitions_emitted,
        st->multipass_rt_to_tex_edges,
        st->fallback_reason_hist[NVMTL_MP_FB_BIT_GATE_OFF],
        st->fallback_reason_hist[NVMTL_MP_FB_BIT_EMPTY_OR_OVERFLOW],
        st->fallback_reason_hist[NVMTL_MP_FB_BIT_FEEDBACK_LOOP],
        st->fallback_reason_hist[NVMTL_MP_FB_BIT_PASS_INELIGIBLE],
        st->fallback_reason_hist[NVMTL_MP_FB_BIT_INVARIANT_REJECT],
        st->fallback_reason_hist[NVMTL_MP_FB_BIT_MIXED_UNSUPPORTED],
        st->fallback_reason_hist[NVMTL_MP_FB_BIT_IO_OR_SUBMIT],
        st->fallback_reason_hist[NVMTL_MP_FB_BIT_NULL_OR_MALFORMED],
        st->fallback_reason_hist[NVMTL_MP_FB_BIT_COMMIT_BRIDGE_OFF]);
    if (n < 0) {
        buf[0] = '\0';
        return 0u;
    }
    if ((size_t)n >= buf_len) {
        buf[buf_len - 1u] = '\0';
        return buf_len - 1u;
    }
    return (size_t)n;
}

/* ---- Wave 7C / P10-3b (Item 206): Live Multi-Pass Commit Bridge Gate ------------------------------------------- */

int nvmtl_mp_bridge_state_cached = -1;

int nvmtl_mp_bridge_parse_env(const char *enable_env)
{
    return (enable_env && enable_env[0] == '1' && enable_env[1] == '\0') ? 1 : 0;
}

int nvmtl_mp_bridge_parse_env_ex(const char *enable_env, int g2_optin_active)
{
    /* Wave 15 W15-NM1 (Item 262): NVMTL_RENDER_MULTIPASS is a kill switch / explicit override.
     *   "0"            -> OFF unconditionally (kill switch)
     *   "1"            -> ON (legacy explicit opt-in; G1/G2 native gates still required)
     *   unset/empty    -> default-ON iff the native G2 gate (NVMTL_RENDER_G2=1) is active
     *   any other value -> OFF (strict fail-closed) */
    if (enable_env && enable_env[0] != '\0') {
        if (enable_env[0] == '0' && enable_env[1] == '\0') return 0;
        if (enable_env[0] == '1' && enable_env[1] == '\0') return 1;
        return 0;
    }
    return g2_optin_active ? 1 : 0;
}

void nvmtl_mp_bridge_configure(const char *enable_env, int reset_stats)
{
    __atomic_store_n(&nvmtl_mp_bridge_state_cached,
                     nvmtl_mp_bridge_parse_env_ex(enable_env, nvmtl_g2_runtime_enabled()) ? 1 : 0,
                     __ATOMIC_RELEASE);
    if (reset_stats) nvmtl_mp_stats_reset();
}

int nvmtl_mp_bridge_init_from_env(void)
{
    const int st = nvmtl_mp_bridge_parse_env_ex(getenv(NVMTL_MP_ENV_RENDER_MULTIPASS),
                                                nvmtl_g2_runtime_enabled()) ? 1 : 0;
    __atomic_store_n(&nvmtl_mp_bridge_state_cached, st, __ATOMIC_RELEASE);
    return st;
}

void nvmtl_mp_bridge_reset_cache(void)
{
    __atomic_store_n(&nvmtl_mp_bridge_state_cached, -1, __ATOMIC_RELEASE);
}

/* ---- Shadow Pixel Diff Multi-Pass Report ------------------------------------------------------------------------ */

static const char *mp_pass_kind_name(nvmtl_mp_pass_kind k)
{
    switch (k) {
    case NVMTL_MP_PASS_G1: return "G1";
    case NVMTL_MP_PASS_G2: return "G2";
    case NVMTL_MP_PASS_COMPUTE: return "COMPUTE";
    case NVMTL_MP_PASS_BLIT: return "BLIT";
    default:               return "NONE";
    }
}

static int mp_u64_range_valid(uint64_t va, uint64_t bytes)
{
    return va != 0ull && bytes != 0ull && va <= UINT64_MAX - bytes;
}

static int mp_type3_ib_valid(const uint32_t *ib, uint32_t ndw)
{
    if (!ib || ndw == 0u || ndw > NVMTL_MP_MAX_IB_DWORDS) return 0;
    uint32_t off = 0u;
    while (off < ndw) {
        const uint32_t h = ib[off];
        if ((h >> 30) != 3u) return 0;
        const uint32_t payload = ((h >> 16) & 0x3FFFu) + 1u;
        if (payload == 0u || payload > ndw - off - 1u) return 0;
        off += payload + 1u;
    }
    return off == ndw;
}

int nvmtl_mp_compute_pass_validate(const nvmtl_mp_compute_pass_desc *desc)
{
    if (!desc || !mp_type3_ib_valid(desc->ib, desc->ib_dwords) ||
        desc->resource_count > NVMTL_MP_MAX_COMPUTE_RESOURCES ||
        (desc->requires_wave32 && desc->wave_size != 32u) ||
        (!desc->requires_wave32 && desc->wave_size != 0u && desc->wave_size != 32u && desc->wave_size != 64u))
        return -1;
    if (desc->resource_count > 0u && !desc->resources) return -1;
    for (uint32_t i = 0u; i < desc->resource_count; i++) {
        if (!mp_u64_range_valid(desc->resources[i].va, desc->resources[i].size_bytes) ||
            (desc->resources[i].is_write != 0 && desc->resources[i].is_write != 1)) return -1;
    }
    return 0;
}

int nvmtl_mp_blit_pass_validate(const nvmtl_mp_blit_pass_desc *desc)
{
    if (!desc || !mp_type3_ib_valid(desc->ib, desc->ib_dwords) ||
        !mp_u64_range_valid(desc->src_va, desc->src_bytes) ||
        !mp_u64_range_valid(desc->dst_va, desc->dst_bytes)) return -1;
    if ((desc->src_va & 0xFFu) != 0u || (desc->dst_va & 0xFFu) != 0u) return -1;
    if (mp_ranges_overlap(desc->src_va, desc->src_bytes, desc->dst_va, desc->dst_bytes)) return -1;
    return 0;
}

static int mp_format_compatible(nvmtl_mp_color_format a, nvmtl_mp_color_format b)
{
    return (a == b) || ((a == NVMTL_MP_FORMAT_RGBA8 || a == NVMTL_MP_FORMAT_BGRA8) &&
                        (b == NVMTL_MP_FORMAT_RGBA8 || b == NVMTL_MP_FORMAT_BGRA8));
}

int nvmtl_mp_msaa_resolve_validate(const nvmtl_mp_msaa_resolve_desc *desc)
{
    if (!desc || desc->sample_count != 4u || desc->width == 0u || desc->height == 0u ||
        desc->width > 16384u || desc->height > 16384u || !mp_format_compatible(desc->src_format, desc->dst_format) ||
        !mp_u64_range_valid(desc->src_va, desc->src_bytes) || !mp_u64_range_valid(desc->dst_va, desc->dst_bytes) ||
        (desc->src_va & 0xFFFFu) != 0u || (desc->dst_va & 0xFFu) != 0u ||
        mp_ranges_overlap(desc->src_va, desc->src_bytes, desc->dst_va, desc->dst_bytes)) return -1;
    return 0;
}

void nvmtl_mp_shadow_diff_report_init(nvmtl_mp_shadow_diff_report *rep)
{
    if (!rep) return;
    memset(rep, 0, sizeof *rep);
    rep->tolerance = nvmtl_g1_shadow_diff_tolerance();
}

int nvmtl_mp_shadow_diff_record_pass(nvmtl_mp_shadow_diff_report *rep,
                                     uint32_t pass_index,
                                     nvmtl_mp_pass_kind mode,
                                     const nvmtl_g1_shadow_diff_image *native_img,
                                     const nvmtl_g1_shadow_diff_image *ref_img,
                                     const nvmtl_g1_shadow_diff_rect *roi)
{
    /* Fast path when default OFF: single acquire atomic load, zero pixel comparison work. */
    if (!nvmtl_g1_shadow_diff_enabled()) return 0;
    if (!rep || !native_img || !ref_img) return -1;
    if (mode != NVMTL_MP_PASS_G1 && mode != NVMTL_MP_PASS_G2) return -1;
    if (rep->pass_count >= NVMTL_MP_MAX_PASSES) return -1;

    nvmtl_g1_shadow_diff_result diff;
    memset(&diff, 0, sizeof diff);
    const int rc = nvmtl_g1_shadow_diff_compare_if_enabled(native_img, ref_img, roi, &diff);
    if (rc <= 0) return rc;

    nvmtl_mp_pass_diff_entry *e = &rep->entries[rep->pass_count++];
    memset(e, 0, sizeof *e);
    e->pass_index = pass_index;
    e->mode = mode;
    e->compared = 1;
    e->diff = diff;

    rep->compared_count++;
    rep->tolerance = diff.tolerance;
    if (diff.exact_match) rep->exact_passes++;
    if (diff.within_tolerance) rep->within_tol_passes++;
    else rep->mismatched_passes++;
    if ((uint32_t)diff.max_delta > rep->worst_max_delta)
        rep->worst_max_delta = (uint32_t)diff.max_delta;

    return 1;
}

static size_t mp_append_fmt(char *buf, size_t buf_len, size_t off, const char *s)
{
    if (!buf || buf_len == 0u || off >= buf_len - 1u || !s) return off;
    const size_t avail = (buf_len - 1u) - off;
    const size_t slen = strlen(s);
    const size_t copy = (slen < avail) ? slen : avail;
    memcpy(buf + off, s, copy);
    off += copy;
    buf[off] = '\0';
    return off;
}

size_t nvmtl_mp_shadow_diff_format_json(const nvmtl_mp_shadow_diff_report *rep,
                                        char *buf, size_t buf_len)
{
    if (!buf || buf_len == 0u) return 0u;
    buf[0] = '\0';
    if (!rep) return 0u;

    size_t off = 0u;
    char tmp[512];
    int n = snprintf(
        tmp, sizeof tmp,
        "{\"pass_count\":%" PRIu32 ",\"compared_count\":%" PRIu32
        ",\"exact_passes\":%" PRIu32 ",\"within_tol_passes\":%" PRIu32
        ",\"mismatched_passes\":%" PRIu32 ",\"worst_max_delta\":%" PRIu32
        ",\"tolerance\":%" PRIu32 ",\"passes\":[",
        rep->pass_count, rep->compared_count, rep->exact_passes,
        rep->within_tol_passes, rep->mismatched_passes, rep->worst_max_delta,
        rep->tolerance);
    if (n > 0) off = mp_append_fmt(buf, buf_len, off, tmp);

    const uint32_t count = (rep->pass_count <= NVMTL_MP_MAX_PASSES)
                               ? rep->pass_count
                               : NVMTL_MP_MAX_PASSES;
    for (uint32_t i = 0u; i < count; i++) {
        const nvmtl_mp_pass_diff_entry *e = &rep->entries[i];
        const nvmtl_g1_shadow_diff_result *d = &e->diff;
        if (i > 0u) off = mp_append_fmt(buf, buf_len, off, ",");

        if (d->has_mismatch_bbox) {
            n = snprintf(
                tmp, sizeof tmp,
                "{\"pass_index\":%" PRIu32 ",\"mode\":\"%s\",\"compared\":%s"
                ",\"exact_match\":%s,\"within_tol\":%s"
                ",\"total_pixels\":%" PRIu64 ",\"exact_pixels\":%" PRIu64
                ",\"within_tol_pixels\":%" PRIu64 ",\"mismatched_pixels\":%" PRIu64
                ",\"max_delta\":%u,\"channel_max_delta\":[%u,%u,%u,%u]"
                ",\"mismatch_bbox\":{\"min_x\":%" PRIu32 ",\"min_y\":%" PRIu32
                ",\"max_x\":%" PRIu32 ",\"max_y\":%" PRIu32 "}}",
                e->pass_index, mp_pass_kind_name(e->mode),
                e->compared ? "true" : "false",
                d->exact_match ? "true" : "false",
                d->within_tolerance ? "true" : "false",
                d->total_pixels, d->exact_pixels, d->within_tol_pixels,
                d->mismatched_pixels, (unsigned)d->max_delta,
                (unsigned)d->channel_max_delta[0], (unsigned)d->channel_max_delta[1],
                (unsigned)d->channel_max_delta[2], (unsigned)d->channel_max_delta[3],
                d->bbox_min_x, d->bbox_min_y, d->bbox_max_x, d->bbox_max_y);
        } else {
            n = snprintf(
                tmp, sizeof tmp,
                "{\"pass_index\":%" PRIu32 ",\"mode\":\"%s\",\"compared\":%s"
                ",\"exact_match\":%s,\"within_tol\":%s"
                ",\"total_pixels\":%" PRIu64 ",\"exact_pixels\":%" PRIu64
                ",\"within_tol_pixels\":%" PRIu64 ",\"mismatched_pixels\":%" PRIu64
                ",\"max_delta\":%u,\"channel_max_delta\":[%u,%u,%u,%u]"
                ",\"mismatch_bbox\":null}",
                e->pass_index, mp_pass_kind_name(e->mode),
                e->compared ? "true" : "false",
                d->exact_match ? "true" : "false",
                d->within_tolerance ? "true" : "false",
                d->total_pixels, d->exact_pixels, d->within_tol_pixels,
                d->mismatched_pixels, (unsigned)d->max_delta,
                (unsigned)d->channel_max_delta[0], (unsigned)d->channel_max_delta[1],
                (unsigned)d->channel_max_delta[2], (unsigned)d->channel_max_delta[3]);
        }
        if (n > 0) off = mp_append_fmt(buf, buf_len, off, tmp);
    }

    off = mp_append_fmt(buf, buf_len, off, "]}");
    return off;
}

size_t nvmtl_mp_shadow_diff_format_text(const nvmtl_mp_shadow_diff_report *rep,
                                        char *buf, size_t buf_len)
{
    if (!buf || buf_len == 0u) return 0u;
    buf[0] = '\0';
    if (!rep) return 0u;

    size_t off = 0u;
    char tmp[512];
    int n = snprintf(
        tmp, sizeof tmp,
        "multipass_shadow_diff passes=%" PRIu32 " compared=%" PRIu32
        " exact=%" PRIu32 " within_tol=%" PRIu32 " mismatched=%" PRIu32
        " worst_max_delta=%" PRIu32 " tol=%" PRIu32 "\n",
        rep->pass_count, rep->compared_count, rep->exact_passes,
        rep->within_tol_passes, rep->mismatched_passes,
        rep->worst_max_delta, rep->tolerance);
    if (n > 0) off = mp_append_fmt(buf, buf_len, off, tmp);

    const uint32_t count = (rep->pass_count <= NVMTL_MP_MAX_PASSES)
                               ? rep->pass_count
                               : NVMTL_MP_MAX_PASSES;
    for (uint32_t i = 0u; i < count; i++) {
        const nvmtl_mp_pass_diff_entry *e = &rep->entries[i];
        const nvmtl_g1_shadow_diff_result *d = &e->diff;
        if (d->has_mismatch_bbox) {
            n = snprintf(
                tmp, sizeof tmp,
                "  pass_index=%" PRIu32 " mode=%s exact_pixels=%" PRIu64 "/%" PRIu64
                " within_tol=%d max_delta=%u mismatch_bbox=[%" PRIu32 ",%" PRIu32
                "..%" PRIu32 ",%" PRIu32 "]\n",
                e->pass_index, mp_pass_kind_name(e->mode),
                d->exact_pixels, d->total_pixels,
                d->within_tolerance ? 1 : 0, (unsigned)d->max_delta,
                d->bbox_min_x, d->bbox_min_y, d->bbox_max_x, d->bbox_max_y);
        } else {
            n = snprintf(
                tmp, sizeof tmp,
                "  pass_index=%" PRIu32 " mode=%s exact_pixels=%" PRIu64 "/%" PRIu64
                " within_tol=%d max_delta=%u mismatch_bbox=none\n",
                e->pass_index, mp_pass_kind_name(e->mode),
                d->exact_pixels, d->total_pixels,
                d->within_tolerance ? 1 : 0, (unsigned)d->max_delta);
        }
        if (n > 0) off = mp_append_fmt(buf, buf_len, off, tmp);
    }
    return off;
}

/* ---- Multi-Pass Command Buffer Capture Coordinator -------------------------------------------------------------- */

typedef struct {
    nvmtl_mp_pass_kind        kind;
    nvmtl_g1_runtime_capture *g1;
    nvmtl_g2_runtime_capture *g2;
    int                       owned;
    uint32_t                 *mixed_ib;
    uint32_t                  mixed_ib_dwords;
    nvmtl_mp_resource_range   resources[NVMTL_MP_MAX_COMPUTE_RESOURCES];
    uint32_t                  resource_count;
    int                       requires_wave32;
    uint32_t                  wave_size;
    uint64_t                  src_va, src_bytes, dst_va, dst_bytes;
    nvmtl_mp_msaa_resolve_desc resolve;
    int                       has_resolve;
} mp_pass_slot;

typedef struct {
    void    *nb;
    uint64_t va;
    uint64_t size;
} mp_native_buf_ref;

struct nvmtl_mp_cb_capture {
    mp_pass_slot      passes[NVMTL_MP_MAX_PASSES];
    uint32_t          pass_count;
    int               has_g1;
    int               has_g2;
    uint64_t          ineligible_mask;
    mp_native_buf_ref native_bufs[NVMTL_MP_MAX_NATIVE_BUFS];
    uint32_t          n_native_bufs;
    int               native_buf_overflow;
};

static void mp_cb_add_native_buf(nvmtl_mp_cb_capture *cb, void *nb, uint64_t va, uint64_t size)
{
    if (!cb || !nb || va == 0ull || size == 0ull) return;
    for (uint32_t i = 0u; i < cb->n_native_bufs; i++) {
        if (cb->native_bufs[i].nb == nb) {
            if (size > cb->native_bufs[i].size) cb->native_bufs[i].size = size;
            return;
        }
    }
    if (cb->n_native_bufs >= NVMTL_MP_MAX_NATIVE_BUFS) {
        cb->native_buf_overflow = 1;
        cb->ineligible_mask |= NVMTL_MP_FB_EMPTY_OR_OVERFLOW;
        return;
    }
    cb->native_bufs[cb->n_native_bufs].nb = nb;
    cb->native_bufs[cb->n_native_bufs].va = va;
    cb->native_bufs[cb->n_native_bufs].size = size;
    cb->n_native_bufs++;
}

nvmtl_mp_cb_capture *nvmtl_mp_cb_capture_create(void)
{
    return (nvmtl_mp_cb_capture *)calloc(1u, sizeof(nvmtl_mp_cb_capture));
}

void nvmtl_mp_cb_capture_destroy(nvmtl_mp_cb_capture *cb)
{
    if (!cb) return;
    for (uint32_t i = 0u; i < cb->pass_count; i++) {
        free(cb->passes[i].mixed_ib);
        cb->passes[i].mixed_ib = NULL;
        if (!cb->passes[i].owned) continue;
        if (cb->passes[i].kind == NVMTL_MP_PASS_G1 && cb->passes[i].g1)
            nvmtl_g1_runtime_capture_destroy(cb->passes[i].g1);
        else if (cb->passes[i].kind == NVMTL_MP_PASS_G2 && cb->passes[i].g2)
            nvmtl_g2_runtime_capture_destroy(cb->passes[i].g2);
    }
    free(cb);
}

int nvmtl_mp_cb_capture_add_g1_pass(nvmtl_mp_cb_capture *cb,
                                    nvmtl_g1_runtime_capture *g1_cap,
                                    int take_ownership)
{
    if (!cb || !g1_cap) {
        if (cb) cb->ineligible_mask |= NVMTL_MP_FB_NULL_OR_MALFORMED;
        return -1;
    }
    if (cb->pass_count >= NVMTL_MP_MAX_PASSES) {
        cb->ineligible_mask |= NVMTL_MP_FB_EMPTY_OR_OVERFLOW;
        return -1;
    }
    mp_pass_slot *slot = &cb->passes[cb->pass_count++];
    slot->kind = NVMTL_MP_PASS_G1;
    slot->g1 = g1_cap;
    slot->g2 = NULL;
    slot->owned = take_ownership ? 1 : 0;
    cb->has_g1 = 1;

    const uint32_t nb_n = nvmtl_g1_runtime_capture_native_buf_count(g1_cap);
    for (uint32_t i = 0u; i < nb_n; i++) {
        void *nb = NULL;
        uint64_t va = 0ull, sz = 0ull;
        if (nvmtl_g1_runtime_capture_native_buf_at(g1_cap, i, &nb, &va, &sz) == 0)
            mp_cb_add_native_buf(cb, nb, va, sz);
    }
    return 0;
}

int nvmtl_mp_cb_capture_add_g2_pass(nvmtl_mp_cb_capture *cb,
                                    nvmtl_g2_runtime_capture *g2_cap,
                                    int take_ownership)
{
    if (!cb || !g2_cap) {
        if (cb) cb->ineligible_mask |= NVMTL_MP_FB_NULL_OR_MALFORMED;
        return -1;
    }
    if (cb->pass_count >= NVMTL_MP_MAX_PASSES) {
        cb->ineligible_mask |= NVMTL_MP_FB_EMPTY_OR_OVERFLOW;
        return -1;
    }
    mp_pass_slot *slot = &cb->passes[cb->pass_count++];
    slot->kind = NVMTL_MP_PASS_G2;
    slot->g1 = NULL;
    slot->g2 = g2_cap;
    slot->owned = take_ownership ? 1 : 0;
    cb->has_g2 = 1;

    const uint32_t nb_n = nvmtl_g2_runtime_capture_native_buf_count(g2_cap);
    for (uint32_t i = 0u; i < nb_n; i++) {
        void *nb = NULL;
        uint64_t va = 0ull, sz = 0ull;
        if (nvmtl_g2_runtime_capture_native_buf_at(g2_cap, i, &nb, &va, &sz) == 0)
            mp_cb_add_native_buf(cb, nb, va, sz);
    }
    return 0;
}

int nvmtl_mp_cb_capture_add_compute_pass(nvmtl_mp_cb_capture *cb,
                                         const nvmtl_mp_compute_pass_desc *desc)
{
    if (!cb || !desc || nvmtl_mp_compute_pass_validate(desc) != 0 ||
        cb->pass_count >= NVMTL_MP_MAX_PASSES) {
        if (cb) cb->ineligible_mask |= (cb->pass_count >= NVMTL_MP_MAX_PASSES) ?
            NVMTL_MP_FB_EMPTY_OR_OVERFLOW : NVMTL_MP_FB_PASS_INELIGIBLE;
        return -1;
    }
    mp_pass_slot *slot = &cb->passes[cb->pass_count++];
    memset(slot, 0, sizeof *slot);
    slot->kind = NVMTL_MP_PASS_COMPUTE;
    slot->mixed_ib = (uint32_t *)malloc((size_t)desc->ib_dwords * sizeof(uint32_t));
    if (!slot->mixed_ib) { cb->pass_count--; cb->ineligible_mask |= NVMTL_MP_FB_EMPTY_OR_OVERFLOW; return -1; }
    memcpy(slot->mixed_ib, desc->ib, (size_t)desc->ib_dwords * sizeof(uint32_t));
    slot->mixed_ib_dwords = desc->ib_dwords;
    slot->resource_count = desc->resource_count;
    if (desc->resource_count > 0u) memcpy(slot->resources, desc->resources,
                                          (size_t)desc->resource_count * sizeof(slot->resources[0]));
    slot->requires_wave32 = desc->requires_wave32;
    slot->wave_size = desc->wave_size;
    return 0;
}

int nvmtl_mp_cb_capture_add_blit_pass(nvmtl_mp_cb_capture *cb,
                                      const nvmtl_mp_blit_pass_desc *desc)
{
    if (!cb || !desc || nvmtl_mp_blit_pass_validate(desc) != 0 ||
        cb->pass_count >= NVMTL_MP_MAX_PASSES) {
        if (cb) cb->ineligible_mask |= (cb->pass_count >= NVMTL_MP_MAX_PASSES) ?
            NVMTL_MP_FB_EMPTY_OR_OVERFLOW : NVMTL_MP_FB_PASS_INELIGIBLE;
        return -1;
    }
    mp_pass_slot *slot = &cb->passes[cb->pass_count++];
    memset(slot, 0, sizeof *slot);
    slot->kind = NVMTL_MP_PASS_BLIT;
    slot->mixed_ib = (uint32_t *)malloc((size_t)desc->ib_dwords * sizeof(uint32_t));
    if (!slot->mixed_ib) { cb->pass_count--; cb->ineligible_mask |= NVMTL_MP_FB_EMPTY_OR_OVERFLOW; return -1; }
    memcpy(slot->mixed_ib, desc->ib, (size_t)desc->ib_dwords * sizeof(uint32_t));
    slot->mixed_ib_dwords = desc->ib_dwords;
    slot->src_va = desc->src_va; slot->src_bytes = desc->src_bytes;
    slot->dst_va = desc->dst_va; slot->dst_bytes = desc->dst_bytes;
    return 0;
}

int nvmtl_mp_cb_capture_attach_msaa_resolve(nvmtl_mp_cb_capture *cb,
                                            uint32_t pass_index,
                                            const nvmtl_mp_msaa_resolve_desc *desc)
{
    if (!cb || !desc || pass_index >= cb->pass_count ||
        (cb->passes[pass_index].kind != NVMTL_MP_PASS_G2 &&
         cb->passes[pass_index].kind != NVMTL_MP_PASS_BLIT) ||
        nvmtl_mp_msaa_resolve_validate(desc) != 0) {
        if (cb) cb->ineligible_mask |= NVMTL_MP_FB_PASS_INELIGIBLE;
        return -1;
    }
    cb->passes[pass_index].resolve = *desc;
    cb->passes[pass_index].has_resolve = 1;
    return 0;
}

void nvmtl_mp_cb_capture_note_ineligible(nvmtl_mp_cb_capture *cb, uint64_t fallback_mask)
{
    if (!cb) return;
    cb->ineligible_mask |= (fallback_mask != 0ull) ? fallback_mask : NVMTL_MP_FB_MIXED_UNSUPPORTED;
}

uint32_t nvmtl_mp_cb_capture_pass_count(const nvmtl_mp_cb_capture *cb)
{
    return cb ? cb->pass_count : 0u;
}

nvmtl_mp_pass_kind nvmtl_mp_cb_capture_pass_kind_at(const nvmtl_mp_cb_capture *cb, uint32_t index)
{
    if (!cb || index >= cb->pass_count) return NVMTL_MP_PASS_NONE;
    return cb->passes[index].kind;
}

uint64_t nvmtl_mp_cb_capture_ineligible_mask(const nvmtl_mp_cb_capture *cb)
{
    return cb ? cb->ineligible_mask : NVMTL_MP_FB_NULL_OR_MALFORMED;
}

int nvmtl_mp_cb_capture_has_g2_pass(const nvmtl_mp_cb_capture *cb)
{
    return cb ? cb->has_g2 : 0;
}

int nvmtl_mp_cb_capture_has_g1_pass(const nvmtl_mp_cb_capture *cb)
{
    return cb ? cb->has_g1 : 0;
}

uint32_t nvmtl_mp_cb_capture_g2_pass_count(const nvmtl_mp_cb_capture *cb)
{
    if (!cb) return 0u;
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < cb->pass_count; i++)
        if (cb->passes[i].kind == NVMTL_MP_PASS_G2) n++;
    return n;
}

uint32_t nvmtl_mp_cb_capture_g1_pass_count(const nvmtl_mp_cb_capture *cb)
{
    if (!cb) return 0u;
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < cb->pass_count; i++)
        if (cb->passes[i].kind == NVMTL_MP_PASS_G1) n++;
    return n;
}

uint64_t nvmtl_mp_cb_capture_g2_ineligible_mask(const nvmtl_mp_cb_capture *cb)
{
    if (!cb) return NVMTL_G2_FB_NONE;
    uint64_t m = NVMTL_G2_FB_NONE;
    for (uint32_t i = 0u; i < cb->pass_count; i++) {
        if (cb->passes[i].kind != NVMTL_MP_PASS_G2 || !cb->passes[i].g2) continue;
        /* Wave 16 integration (Item 266): OR the exact capture-level mask with W16-NM2 I-3's encode-time
         * last_fail_mask() so a pass that fails during G2 encode keeps its precise refusal bucket. */
        m |= nvmtl_g2_runtime_capture_ineligible_mask(cb->passes[i].g2);
        m |= (uint64_t)nvmtl_g2_runtime_last_fail_mask(cb->passes[i].g2);
    }
    return m;
}

uint32_t nvmtl_mp_cb_capture_native_buf_count(const nvmtl_mp_cb_capture *cb)
{
    return cb ? cb->n_native_bufs : 0u;
}

int nvmtl_mp_cb_capture_native_buf_at(const nvmtl_mp_cb_capture *cb, uint32_t idx,
                                      void **native_buf, uint64_t *va, uint64_t *size)
{
    if (!cb || idx >= cb->n_native_bufs) return -1;
    if (native_buf) *native_buf = cb->native_bufs[idx].nb;
    if (va) *va = cb->native_bufs[idx].va;
    if (size) *size = cb->native_bufs[idx].size;
    return 0;
}

static int mp_append_dedup_poison(uint64_t *out_va, uint64_t *out_sz, uint32_t *io_n, uint32_t max,
                                  uint64_t va, uint64_t sz)
{
    if (va == 0ull || sz == 0ull) return 0;
    for (uint32_t i = 0u; i < *io_n; i++) {
        if (out_va[i] == va) {
            if (sz > out_sz[i]) out_sz[i] = sz;
            return 0;
        }
    }
    if (*io_n >= max) return -1;
    out_va[*io_n] = va;
    out_sz[*io_n] = sz;
    (*io_n)++;
    return 0;
}

int nvmtl_mp_cb_capture_poison(const nvmtl_mp_cb_capture *cb,
                               uint64_t *va, uint64_t *size, uint32_t max)
{
    if (!cb) return -1;
    uint32_t total = 0u;
    uint64_t p_va[NVMTL_G2_RUNTIME_MAX_POISON];
    uint64_t p_sz[NVMTL_G2_RUNTIME_MAX_POISON];

    for (uint32_t i = 0u; i < cb->pass_count; i++) {
        int n = -1;
        if (cb->passes[i].kind == NVMTL_MP_PASS_G1 && cb->passes[i].g1) {
            n = nvmtl_g1_runtime_capture_poison(cb->passes[i].g1, p_va, p_sz, NVMTL_G1_RUNTIME_MAX_POISON);
        } else if (cb->passes[i].kind == NVMTL_MP_PASS_G2 && cb->passes[i].g2) {
            n = nvmtl_g2_runtime_capture_poison(cb->passes[i].g2, p_va, p_sz, NVMTL_G2_RUNTIME_MAX_POISON);
        }
        if (n < 0) return -1;
        for (int j = 0; j < n; j++) {
            if ((!va || !size) && max > 0u) return -1;
            if (mp_append_dedup_poison(va, size, &total, max, p_va[j], p_sz[j]) != 0)
                return -1;
        }
    }
    return (int)total;
}

/* ---- Wave 7C / P10-3b: Multi-Pass VMID-B Lease Collection & Final-Pass Shadow-Diff Accessors ------------------- */

uint32_t nvmtl_mp_cb_capture_iosurface_lease_count(const nvmtl_mp_cb_capture *cb)
{
    if (!cb) return 0u;
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < cb->pass_count; i++) {
        const mp_pass_slot *slot = &cb->passes[i];
        if (slot->kind == NVMTL_MP_PASS_G1 && slot->g1) {
            const uint32_t k = nvmtl_g1_runtime_capture_iosurface_lease_count(slot->g1);
            for (uint32_t j = 0u; j < k; j++) {
                nvmtl_iosurface_vmidb_cache *c = NULL;
                nvmtl_iosurface_vmidb_lease l;
                memset(&l, 0, sizeof l);
                if (nvmtl_g1_runtime_capture_iosurface_lease_at(slot->g1, j, &c, &l) != 0) continue;
                int dup = 0;
                for (uint32_t p = 0u; p < i && !dup; p++) {
                    const mp_pass_slot *ps = &cb->passes[p];
                    if (ps->kind != NVMTL_MP_PASS_G1 || !ps->g1) continue;
                    const uint32_t pk = nvmtl_g1_runtime_capture_iosurface_lease_count(ps->g1);
                    for (uint32_t q = 0u; q < pk; q++) {
                        nvmtl_iosurface_vmidb_cache *pc = NULL;
                        nvmtl_iosurface_vmidb_lease pl;
                        memset(&pl, 0, sizeof pl);
                        if (nvmtl_g1_runtime_capture_iosurface_lease_at(ps->g1, q, &pc, &pl) == 0 &&
                            pc == c && pl.entry_id == l.entry_id) { dup = 1; break; }
                    }
                }
                if (!dup) n++;
            }
        } else if (slot->kind == NVMTL_MP_PASS_G2 && slot->g2) {
            const uint32_t k = nvmtl_g2_runtime_capture_iosurface_lease_count(slot->g2);
            for (uint32_t j = 0u; j < k; j++) {
                nvmtl_iosurface_vmidb_cache *c = NULL;
                nvmtl_iosurface_vmidb_lease l;
                memset(&l, 0, sizeof l);
                if (nvmtl_g2_runtime_capture_iosurface_lease_at(slot->g2, j, &c, &l) != 0) continue;
                int dup = 0;
                for (uint32_t p = 0u; p < i && !dup; p++) {
                    const mp_pass_slot *ps = &cb->passes[p];
                    if (ps->kind != NVMTL_MP_PASS_G2 || !ps->g2) continue;
                    const uint32_t pk = nvmtl_g2_runtime_capture_iosurface_lease_count(ps->g2);
                    for (uint32_t q = 0u; q < pk; q++) {
                        nvmtl_iosurface_vmidb_cache *pc = NULL;
                        nvmtl_iosurface_vmidb_lease pl;
                        memset(&pl, 0, sizeof pl);
                        if (nvmtl_g2_runtime_capture_iosurface_lease_at(ps->g2, q, &pc, &pl) == 0 &&
                            pc == c && pl.entry_id == l.entry_id) { dup = 1; break; }
                    }
                }
                if (!dup) n++;
            }
        }
    }
    return n;
}

int nvmtl_mp_cb_capture_iosurface_lease_at(const nvmtl_mp_cb_capture *cb, uint32_t idx,
                                           nvmtl_iosurface_vmidb_cache **cache_out,
                                           nvmtl_iosurface_vmidb_lease *lease_out)
{
    if (!cb) return -1;
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < cb->pass_count; i++) {
        const mp_pass_slot *slot = &cb->passes[i];
        uint32_t k = 0u;
        if (slot->kind == NVMTL_MP_PASS_G1 && slot->g1)
            k = nvmtl_g1_runtime_capture_iosurface_lease_count(slot->g1);
        else if (slot->kind == NVMTL_MP_PASS_G2 && slot->g2)
            k = nvmtl_g2_runtime_capture_iosurface_lease_count(slot->g2);
        for (uint32_t j = 0u; j < k; j++) {
            nvmtl_iosurface_vmidb_cache *c = NULL;
            nvmtl_iosurface_vmidb_lease l;
            memset(&l, 0, sizeof l);
            if (slot->kind == NVMTL_MP_PASS_G1)
                (void)nvmtl_g1_runtime_capture_iosurface_lease_at(slot->g1, j, &c, &l);
            else
                (void)nvmtl_g2_runtime_capture_iosurface_lease_at(slot->g2, j, &c, &l);
            int dup = 0;
            for (uint32_t p = 0u; p < i && !dup; p++) {
                const mp_pass_slot *ps = &cb->passes[p];
                uint32_t pk = 0u;
                if (ps->kind == NVMTL_MP_PASS_G1 && ps->g1)
                    pk = nvmtl_g1_runtime_capture_iosurface_lease_count(ps->g1);
                else if (ps->kind == NVMTL_MP_PASS_G2 && ps->g2)
                    pk = nvmtl_g2_runtime_capture_iosurface_lease_count(ps->g2);
                for (uint32_t q = 0u; q < pk; q++) {
                    nvmtl_iosurface_vmidb_cache *pc = NULL;
                    nvmtl_iosurface_vmidb_lease pl;
                    memset(&pl, 0, sizeof pl);
                    if (ps->kind == NVMTL_MP_PASS_G1)
                        (void)nvmtl_g1_runtime_capture_iosurface_lease_at(ps->g1, q, &pc, &pl);
                    else
                        (void)nvmtl_g2_runtime_capture_iosurface_lease_at(ps->g2, q, &pc, &pl);
                    if (pc == c && pl.entry_id == l.entry_id) { dup = 1; break; }
                }
            }
            if (dup) continue;
            if (n == idx) {
                if (cache_out) *cache_out = c;
                if (lease_out) *lease_out = l;
                return 0;
            }
            n++;
        }
    }
    return -1;
}

int nvmtl_mp_cb_capture_last_color0_info(const nvmtl_mp_cb_capture *cb,
                                         int *is_g2_out,
                                         uint32_t *width_out,
                                         uint32_t *height_out,
                                         uint32_t *pitch_bytes_out,
                                         uint32_t *fmt_raw_out,
                                         uint32_t *load_action_out,
                                         uint64_t *gpu_va_out)
{
    if (!cb || cb->pass_count == 0u) return -1;
    const mp_pass_slot *slot = &cb->passes[cb->pass_count - 1u];
    if (slot->kind == NVMTL_MP_PASS_G1 && slot->g1) {
        uint32_t w = 0u, h = 0u, pitch = 0u;
        uint64_t alloc = 0ull, va = 0ull;
        nvmtl_g1_pixel_format gf = NVMTL_G1_FMT_INVALID;
        nvmtl_g1_load_action la = NVMTL_G1_LOAD_DONT_CARE;
        if (nvmtl_g1_runtime_capture_color0_info(slot->g1, &w, &h, &pitch, &alloc, &gf, &la, &va) != 0)
            return -1;
        if (is_g2_out) *is_g2_out = 0;
        if (width_out) *width_out = w;
        if (height_out) *height_out = h;
        if (pitch_bytes_out) *pitch_bytes_out = pitch;
        if (fmt_raw_out) *fmt_raw_out = (uint32_t)gf;
        if (load_action_out) *load_action_out = (uint32_t)la;
        if (gpu_va_out) *gpu_va_out = va;
        return 0;
    }
    if (slot->kind == NVMTL_MP_PASS_G2 && slot->g2) {
        uint32_t w = 0u, h = 0u, pitch = 0u, mtl_fmt = 0u, la = 0u;
        uint64_t va = 0ull;
        if (nvmtl_g2_runtime_capture_color0_info(slot->g2, &w, &h, &pitch, &mtl_fmt, &la, &va, NULL) != 0)
            return -1;
        if (is_g2_out) *is_g2_out = 1;
        if (width_out) *width_out = w;
        if (height_out) *height_out = h;
        if (pitch_bytes_out) *pitch_bytes_out = pitch;
        if (fmt_raw_out) *fmt_raw_out = mtl_fmt;
        if (load_action_out) *load_action_out = la;
        if (gpu_va_out) *gpu_va_out = va;
        return 0;
    }
    return -1;
}

int nvmtl_mp_cb_capture_override_last_color0_va(nvmtl_mp_cb_capture *cb,
                                                uint64_t shadow_gpu_va,
                                                uint64_t shadow_bytes)
{
    if (!cb || cb->pass_count == 0u) return -1;
    mp_pass_slot *slot = &cb->passes[cb->pass_count - 1u];
    if (slot->kind == NVMTL_MP_PASS_G1 && slot->g1)
        return nvmtl_g1_runtime_capture_override_color0_va(slot->g1, shadow_gpu_va, shadow_bytes);
    if (slot->kind == NVMTL_MP_PASS_G2 && slot->g2)
        return nvmtl_g2_runtime_capture_override_color0_va(slot->g2, shadow_gpu_va, shadow_bytes);
    return -1;
}

/* ---- Low-Level PM4 Emit Helpers --------------------------------------------------------------------------------- */

static int mp_ib_emit(nvmtl_gfx11_ib *ib, uint32_t dw)
{
    if (!ib || !ib->buf || ib->ndw >= ib->cap_dw) return -1;
    ib->buf[ib->ndw++] = dw;
    return 0;
}

static int mp_ib_set_ctx_reg(nvmtl_gfx11_ib *ib, uint32_t reg, uint32_t val)
{
    if (reg < NVMTL_GFX11_CONTEXT_REG_BASE || reg >= NVMTL_GFX11_CONTEXT_REG_END) return -1;
    if (mp_ib_emit(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 2u)) != 0) return -1;
    if (mp_ib_emit(ib, NVMTL_GFX11_CTX_IDX(reg)) != 0) return -1;
    if (mp_ib_emit(ib, val) != 0) return -1;
    return 0;
}

static int mp_ib_set_ctx_reg2(nvmtl_gfx11_ib *ib, uint32_t reg, uint32_t v0, uint32_t v1)
{
    if (reg < NVMTL_GFX11_CONTEXT_REG_BASE || reg + 4u >= NVMTL_GFX11_CONTEXT_REG_END) return -1;
    if (mp_ib_emit(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 3u)) != 0) return -1;
    if (mp_ib_emit(ib, NVMTL_GFX11_CTX_IDX(reg)) != 0) return -1;
    if (mp_ib_emit(ib, v0) != 0) return -1;
    if (mp_ib_emit(ib, v1) != 0) return -1;
    return 0;
}

static int mp_ib_set_ucfg_reg(nvmtl_gfx11_ib *ib, uint32_t reg, uint32_t val)
{
    if (reg < NVMTL_GFX11_UCONFIG_REG_BASE || reg >= NVMTL_GFX11_UCONFIG_REG_END) return -1;
    if (mp_ib_emit(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG, 2u)) != 0) return -1;
    if (mp_ib_emit(ib, NVMTL_GFX11_UCFG_IDX(reg)) != 0) return -1;
    if (mp_ib_emit(ib, val) != 0) return -1;
    return 0;
}

static int mp_ib_event_write(nvmtl_gfx11_ib *ib, uint32_t event_type, uint32_t event_index)
{
    if (mp_ib_emit(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_EVENT_WRITE, 1u)) != 0) return -1;
    if (mp_ib_emit(ib, NVMTL_GFX11_EVENT_TYPE(event_type) | NVMTL_GFX11_EVENT_INDEX(event_index)) != 0) return -1;
    return 0;
}

static int mp_ib_pws_release_mem(nvmtl_gfx11_ib *ib, int flush_db)
{
    const uint32_t ev = flush_db ? NVMTL_GFX11_V_028A90_CACHE_FLUSH_AND_INV_TS
                                 : NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_DATA_TS;
    const uint32_t w1 = NVMTL_GFX11_S_491_EVENT_TYPE(ev) |
                        NVMTL_GFX11_S_491_EVENT_INDEX(NVMTL_GFX11_V_491_END_OF_PIPE) |
                        NVMTL_GFX11_S_491_GLM_WB(1u) |
                        NVMTL_GFX11_S_491_GLM_INV(1u) |
                        NVMTL_GFX11_S_491_GLV_INV(1u) |
                        NVMTL_GFX11_S_491_GL1_INV(1u) |
                        NVMTL_GFX11_S_491_GL2_INV(1u) |
                        NVMTL_GFX11_S_491_GL2_WB(1u) |
                        NVMTL_GFX11_S_491_SEQ(NVMTL_GFX11_V_491_SEQ_FORWARD) |
                        NVMTL_GFX11_S_491_PWS_ENABLE(1u);
    if (mp_ib_emit(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u)) != 0) return -1;
    if (mp_ib_emit(ib, w1) != 0) return -1;
    /* PWS RELEASE_MEM MUST have w2..w7 == 0 (never merged with 64-bit fence). */
    for (uint32_t i = 0u; i < 6u; i++) {
        if (mp_ib_emit(ib, 0u) != 0) return -1;
    }
    return 0;
}

static int mp_ib_pws_acquire_mem(nvmtl_gfx11_ib *ib, uint32_t gcr_cntl)
{
    const uint32_t w1 = NVMTL_GFX11_S_581B_PWS_STAGE_SEL(NVMTL_GFX11_V_581B_CP_ME) |
                        NVMTL_GFX11_S_581B_PWS_COUNTER_SEL(NVMTL_GFX11_V_581B_TS_SELECT) |
                        NVMTL_GFX11_S_581B_PWS_ENA2(1u) |
                        NVMTL_GFX11_S_581B_PWS_COUNT(0u);
    const uint32_t w6 = NVMTL_GFX11_S_586B_PWS_ENA(1u);

    if (mp_ib_emit(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_ACQUIRE_MEM, 7u)) != 0) return -1;
    if (mp_ib_emit(ib, w1) != 0) return -1;
    if (mp_ib_emit(ib, 0xFFFFFFFFu) != 0) return -1;
    if (mp_ib_emit(ib, 0x00FFFFFFu) != 0) return -1;
    if (mp_ib_emit(ib, 0u) != 0) return -1;
    if (mp_ib_emit(ib, 0u) != 0) return -1;
    if (mp_ib_emit(ib, w6) != 0) return -1;
    if (mp_ib_emit(ib, gcr_cntl) != 0) return -1;
    return 0;
}

static int mp_ib_eop_fence_release_mem(nvmtl_gfx11_ib *ib, uint64_t fence_va, uint64_t fence_seq)
{
    if (fence_va == 0ull || (fence_va & (NVMTL_G2_FENCE_ALIGN - 1ull)) != 0ull) return -1;
    const uint32_t w1 = NVMTL_GFX11_S_491_EVENT_TYPE(NVMTL_G1_V_028A90_BOTTOM_OF_PIPE_TS) |
                        NVMTL_GFX11_S_491_EVENT_INDEX(NVMTL_GFX11_V_491_END_OF_PIPE) |
                        NVMTL_GFX11_S_491_SEQ(NVMTL_GFX11_V_491_SEQ_FORWARD);
    const uint32_t w2 = NVMTL_G1_S_492_DST_SEL(NVMTL_G1_V_492_DST_MEM) |
                        NVMTL_G1_S_492_INT_SEL(NVMTL_G1_V_492_INT_NONE) |
                        NVMTL_G1_S_492_DATA_SEL(NVMTL_G1_V_492_DATA_64BIT);
    if (mp_ib_emit(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u)) != 0) return -1;
    if (mp_ib_emit(ib, w1) != 0) return -1;
    if (mp_ib_emit(ib, w2) != 0) return -1;
    if (mp_ib_emit(ib, (uint32_t)(fence_va & 0xFFFFFFFFull)) != 0) return -1;
    if (mp_ib_emit(ib, (uint32_t)(fence_va >> 32)) != 0) return -1;
    if (mp_ib_emit(ib, (uint32_t)(fence_seq & 0xFFFFFFFFull)) != 0) return -1;
    if (mp_ib_emit(ib, (uint32_t)(fence_seq >> 32)) != 0) return -1;
    if (mp_ib_emit(ib, 0u) != 0) return -1;
    return 0;
}

/* ---- Inter-Pass Barrier & Final Flush/Fence Emission ------------------------------------------------------------ */

int nvmtl_mp_emit_interpass_barrier(nvmtl_gfx11_ib *ib, const nvmtl_mp_transition_desc *tr)
{
    if (!ib || !ib->buf || !tr) return -1;
    if (tr->from_kind == NVMTL_MP_PASS_NONE || tr->to_kind == NVMTL_MP_PASS_NONE) return -1;

    const size_t saved_ndw = ib->ndw;
    if (tr->flush_cs) {
        const uint32_t event = (tr->to_kind == NVMTL_MP_PASS_COMPUTE &&
                                tr->from_kind != NVMTL_MP_PASS_COMPUTE) ?
                               NVMTL_GFX11_V_028A90_PS_PARTIAL_FLUSH : NVMTL_GFX11_V_028A90_CS_PARTIAL_FLUSH;
        if (mp_ib_event_write(ib, event, 0u) != 0) goto rollback;
    }

    /* 1. Drain VGT and CB metadata if not using combined CACHE_FLUSH_AND_INV_TS. */
    if (mp_ib_event_write(ib, NVMTL_G1_V_028A90_VGT_FLUSH, 0u) != 0) goto rollback;
    if (!tr->flush_db) {
        if (mp_ib_event_write(ib, NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_META, 0u) != 0) goto rollback;
    }

    /* 2. PWS RELEASE_MEM: flush CB (+ DB when Pass N used depth/stencil) and writeback/inv GL2. */
    if (mp_ib_pws_release_mem(ib, tr->flush_db ? 1 : 0) != 0) goto rollback;

    /* 3. PWS ACQUIRE_MEM: stall CP_ME on TS_SELECT and invalidate TCP (GLV) + GL1 + GL2 (+ I$/K$)
     * so Pass N+1 texture samplers read fresh Pass N offscreen RT pixels cleanly. */
    uint32_t gcr = NVMTL_GFX11_S_587_SEQ(NVMTL_GFX11_V_587_SEQ_FORWARD);
    if (tr->inv_tcp_gl1_gl2 || tr->gcr_inv) {
        gcr |= NVMTL_G1_S_587_GLI_INV(NVMTL_G1_V_587_GLI_ALL) |
               NVMTL_GFX11_S_587_GLK_INV(1u) |
               NVMTL_MP_INTERPASS_GCR_INV_MASK;
    }
    if (tr->gcr_wb) gcr |= NVMTL_GFX11_S_587_GL2_WB(1u);
    if (mp_ib_pws_acquire_mem(ib, gcr) != 0) goto rollback;

    /* 4. Cold-state isolation reset across pass boundaries:
     *    - VRS 1x1 (PA_SC_VRS_OVERRIDE_CNTL=0, GE_VRS_RATE=0),
     *    - DB_DEPTH_CONTROL=0, DB_Z_INFO=0, DB_STENCIL_INFO=0, DB_STENCIL_CONTROL=0,
     *    - CB_BLEND0_CONTROL=0, CB_BLEND1_CONTROL=0, CB_COLOR_CONTROL=CB_NORMAL|ROP3_COPY,
     *      CB_TARGET_MASK=0xF,
     *    - PA_SC_GENERIC_SCISSOR_TL/BR reset to next pass RT bounds (or 16384x16384),
     *    - SPI_BARYC_CNTL=0x00020000 (POS_FLOAT_LOCATION=SAMPLE GFX11 invariant). */
    if (tr->cold_state_reset &&
        (tr->to_kind == NVMTL_MP_PASS_G1 || tr->to_kind == NVMTL_MP_PASS_G2)) {
        if (mp_ib_set_ctx_reg(ib, NVMTL_R_0283D0_PA_SC_VRS_OVERRIDE_CNTL, 0u) != 0) goto rollback;
        if (mp_ib_set_ucfg_reg(ib, NVMTL_R_03098C_GE_VRS_RATE, 0u) != 0) goto rollback;

        if (mp_ib_set_ctx_reg(ib, NVMTL_R_028800_DB_DEPTH_CONTROL, 0u) != 0) goto rollback;
        if (mp_ib_set_ctx_reg(ib, NVMTL_R_028040_DB_Z_INFO, 0u) != 0) goto rollback;
        if (mp_ib_set_ctx_reg(ib, NVMTL_R_028044_DB_STENCIL_INFO, 0u) != 0) goto rollback;
        if (mp_ib_set_ctx_reg(ib, NVMTL_R_02842C_DB_STENCIL_CONTROL, 0u) != 0) goto rollback;

        if (mp_ib_set_ctx_reg(ib, NVMTL_R_028780_CB_BLEND0_CONTROL, 0u) != 0) goto rollback;
        if (mp_ib_set_ctx_reg(ib, NVMTL_G2_CB_BLEND_CONTROL(1u), 0u) != 0) goto rollback;
        const uint32_t cb_cc = NVMTL_S_028808_MODE(NVMTL_V_028808_CB_NORMAL) |
                               NVMTL_S_028808_ROP3(NVMTL_V_028808_ROP3_COPY);
        if (mp_ib_set_ctx_reg(ib, NVMTL_R_028808_CB_COLOR_CONTROL, cb_cc) != 0) goto rollback;
        if (mp_ib_set_ctx_reg(ib, NVMTL_R_028238_CB_TARGET_MASK, 0xFu) != 0) goto rollback;

        const uint32_t sw = (tr->rt_width_next > 0u && tr->rt_width_next <= NVMTL_GFX11_RT_MAX_DIM)
                                ? tr->rt_width_next
                                : NVMTL_GFX11_RT_MAX_DIM;
        const uint32_t sh = (tr->rt_height_next > 0u && tr->rt_height_next <= NVMTL_GFX11_RT_MAX_DIM)
                                ? tr->rt_height_next
                                : NVMTL_GFX11_RT_MAX_DIM;
        if (mp_ib_set_ctx_reg2(ib, NVMTL_R_028240_PA_SC_GENERIC_SCISSOR_TL,
                               NVMTL_G1_SCISSOR_TL(0u, 0u),
                               NVMTL_G1_SCISSOR_BR(sw, sh)) != 0) goto rollback;

        if (mp_ib_set_ctx_reg(ib, NVMTL_R_0286E0_SPI_BARYC_CNTL,
                              NVMTL_G1_SPI_BARYC_CNTL_SAMPLE_LOC) != 0) goto rollback;
    }

    return 0;

rollback:
    ib->ndw = saved_ndw;
    return -1;
}

int nvmtl_mp_emit_final_flush_and_fence(nvmtl_gfx11_ib *ib,
                                        int last_pass_used_db,
                                        uint64_t fence_va,
                                        uint64_t fence_seq)
{
    if (!ib || !ib->buf) return -1;
    if (fence_va != 0ull && (fence_va & (NVMTL_G2_FENCE_ALIGN - 1ull)) != 0ull) return -1;

    const size_t saved_ndw = ib->ndw;

    if (mp_ib_event_write(ib, NVMTL_G1_V_028A90_VGT_FLUSH, 0u) != 0) goto rollback;
    if (!last_pass_used_db) {
        if (mp_ib_event_write(ib, NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_META, 0u) != 0) goto rollback;
    }
    if (mp_ib_pws_release_mem(ib, last_pass_used_db ? 1 : 0) != 0) goto rollback;

    /* Final PWS ACQUIRE_MEM: wait in CP_ME for the PWS RELEASE_MEM flush above (GCR_CNTL=0,
     * matching G1/G2 post-pass flush semantics; the RELEASE_MEM already flushes/invalidates GLV/GL1/GL2/GLM). */
    if (mp_ib_pws_acquire_mem(ib, 0u) != 0) goto rollback;

    if (fence_va != 0ull) {
        if (mp_ib_eop_fence_release_mem(ib, fence_va, fence_seq) != 0) goto rollback;
    }
    return 0;

rollback:
    ib->ndw = saved_ndw;
    return -1;
}

/* ---- Unified Multi-Pass IB Validator (All 7 GFX11 Hardware Invariants) ------------------------------------------ */

typedef struct {
    int armed;
    int saw_vrs_ctx;
    int saw_vrs_ge;
    int saw_db;
    int saw_blend;
    int saw_scissor_tl;
    int saw_scissor_br;
    int saw_baryc;
} mp_transition_tracker;

static int mp_tracker_complete(const mp_transition_tracker *t)
{
    return t->armed && t->saw_vrs_ctx && t->saw_vrs_ge && t->saw_db &&
           t->saw_blend && t->saw_scissor_tl && t->saw_scissor_br && t->saw_baryc;
}

int nvmtl_mp_validate_ib(const uint32_t *ib, size_t ndw,
                         uint32_t expected_transitions,
                         int expect_fence,
                         nvmtl_mp_ib_validate_info *info_out)
{
    nvmtl_mp_ib_validate_info info;
    memset(&info, 0, sizeof info);
    info.total_dwords = (uint32_t)ndw;

    if (!ib || ndw == 0u) {
        info.error_reason = "empty multi-pass IB";
        if (info_out) *info_out = info;
        return -1;
    }

    /* Invariant 2: strict split PWS RELEASE_MEM vs 64-bit EOP fence RELEASE_MEM. */
    const char *split_err = NULL;
    if (nvmtl_g1_runtime_check_release_mem_split(ib, ndw, &split_err) != 0) {
        info.error_reason = split_err ? split_err : "RELEASE_MEM PWS/fence split violation";
        if (info_out) *info_out = info;
        return -1;
    }

    int saw_pws_rel_since_draw = 0;
    int saw_pws_acq_since_rel = 0;
    int saw_fence_since_draw = 0;
    int pending_vrs_ctx = 0;
    int pending_vrs_ge = 0;
    int saw_baryc_write = 0;
    uint32_t cur_baryc_cntl = 0u;
    uint32_t complete_transitions_before_draw = 0u;
    mp_transition_tracker trk;
    memset(&trk, 0, sizeof trk);

    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t pkt_type = (hdr >> 30) & 0x3u;
        if (pkt_type != NVMTL_GFX11_PKT3_TYPE3) {
            info.error_reason = "non-Type3 PM4 packet in multi-pass IB";
            if (info_out) *info_out = info;
            return -1;
        }
        if ((hdr & NVMTL_GFX11_PKT3_SHADER_TYPE_COMPUTE) != 0u) {
            info.error_reason = "compute SHADER_TYPE packet forbidden in render IB";
            if (info_out) *info_out = info;
            return -1;
        }
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t count_field = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload_dw = (op == NVMTL_GFX11_PKT3_NOP && count_field == 0x3FFFu)
                                        ? 0u
                                        : (count_field + 1u);
        if (payload_dw > ndw - pos - 1u) {
            info.error_reason = "truncated PM4 packet in multi-pass IB";
            if (info_out) *info_out = info;
            return -1;
        }
        info.total_packets++;

        /* Invariant 1: forbid compute opcodes in graphics render IB. */
        if (op == NVMTL_GFX11_PKT3_DISPATCH_DIRECT ||
            op == NVMTL_GFX11_PKT3_DISPATCH_INDIRECT ||
            op == NVMTL_GFX11_PKT3_SET_SH_REG_INDEX) {
            info.error_reason = "compute opcode forbidden in graphics render IB";
            if (info_out) *info_out = info;
            return -1;
        }

        if (op == NVMTL_GFX11_PKT3_NOP) {
            if (hdr == NVMTL_PM4_VERIFIED_CLEAR_NOP) info.tail_nop_count++;
        } else if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO || op == NVMTL_G2_PKT3_DRAW_INDEX_2) {
            if (info.eop_fence_count > 0u) {
                info.error_reason = "draw emitted after final 64-bit EOP fence RELEASE_MEM";
                if (info_out) *info_out = info;
                return -1;
            }
            /* Invariant 5: effective SPI_BARYC_CNTL at every draw must be in the GFX11 1x whitelist
             * {0x00000000 CENTER, 0x00020000 SAMPLE}. (G1/G2 cold-state preambles reset SPI_BARYC_CNTL
             * to 0x00020000; the PS pipeline programs either value before each draw.) */
            if (!saw_baryc_write || !nvmtl_gfx11_spi_baryc_valid_1x_raw(cur_baryc_cntl)) {
                (void)snprintf(mp_tls_baryc_err, sizeof mp_tls_baryc_err,
                               "SPI_BARYC_CNTL=0x%08x not in {0x00000000, 0x00020000} (GFX11 1x invariant)",
                               (unsigned)cur_baryc_cntl);
                info.error_reason = mp_tls_baryc_err;
                if (info_out) *info_out = info;
                return -1;
            }
            if (mp_tracker_complete(&trk)) {
                complete_transitions_before_draw++;
                memset(&trk, 0, sizeof trk);
            }
            if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) info.draw_auto_count++;
            else info.draw_index2_count++;
            saw_pws_rel_since_draw = 0;
            saw_pws_acq_since_rel = 0;
            saw_fence_since_draw = 0;
        } else if (op == NVMTL_GFX11_PKT3_RELEASE_MEM) {
            if (payload_dw < 7u) {
                info.error_reason = "short RELEASE_MEM packet";
                if (info_out) *info_out = info;
                return -1;
            }
            const uint32_t w1 = ib[pos + 1u];
            const uint32_t w2 = ib[pos + 2u];
            const int pws_en = ((w1 & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) != 0u);
            if (pws_en) {
                const uint32_t ev = w1 & 0x3Fu;
                info.pws_release_count++;
                if (ev == NVMTL_GFX11_V_028A90_CACHE_FLUSH_AND_INV_TS)
                    info.pws_cb_db_flush_count++;
                else if (ev == NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_DATA_TS)
                    info.pws_cb_only_flush_count++;
                saw_pws_rel_since_draw = 1;
                saw_pws_acq_since_rel = 0;
            } else {
                const uint32_t data_sel = (w2 >> 29) & 0x7u;
                if (data_sel == NVMTL_G1_V_492_DATA_64BIT) {
                    info.eop_fence_count++;
                    saw_fence_since_draw = 1;
                }
            }
        } else if (op == NVMTL_GFX11_PKT3_ACQUIRE_MEM) {
            if (payload_dw < 7u) {
                info.error_reason = "short ACQUIRE_MEM packet";
                if (info_out) *info_out = info;
                return -1;
            }
            const uint32_t w1 = ib[pos + 1u];
            const uint32_t w6 = ib[pos + 6u];
            const uint32_t gcr = ib[pos + 7u];
            const int is_pws = ((w1 & NVMTL_GFX11_S_581B_PWS_ENA2(1u)) != 0u) &&
                               ((w6 & NVMTL_GFX11_S_586B_PWS_ENA(1u)) != 0u);
            if (is_pws) {
                info.pws_acquire_count++;
                if (saw_pws_rel_since_draw) saw_pws_acq_since_rel = 1;
                if (saw_pws_rel_since_draw &&
                    (gcr & NVMTL_MP_INTERPASS_GCR_INV_MASK) == NVMTL_MP_INTERPASS_GCR_INV_MASK) {
                    info.interpass_tex_inv_count++;
                    /* Arm transition tracker if we already emitted at least one draw (pass boundary). */
                    if ((info.draw_auto_count + info.draw_index2_count) > 0u) {
                        memset(&trk, 0, sizeof trk);
                        trk.armed = 1;
                    }
                }
            }
        } else if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG ||
                   op == NVMTL_GFX11_PKT3_SET_SH_REG ||
                   op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG ||
                   op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX) {
            if (payload_dw < 2u) {
                info.error_reason = "short register write packet";
                if (info_out) *info_out = info;
                return -1;
            }
            const uint32_t reg_idx = ib[pos + 1u] & 0xFFFFu;
            const uint32_t nvals = payload_dw - 1u;
            uint32_t base_reg = 0u;
            uint32_t space_end = 0u;
            if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) {
                base_reg = NVMTL_GFX11_CONTEXT_REG_BASE + (reg_idx << 2);
                space_end = NVMTL_GFX11_CONTEXT_REG_END;
            } else if (op == NVMTL_GFX11_PKT3_SET_SH_REG) {
                base_reg = NVMTL_GFX11_SH_REG_BASE + (reg_idx << 2);
                space_end = NVMTL_GFX11_SH_REG_END;
            } else {
                base_reg = NVMTL_GFX11_UCONFIG_REG_BASE + (reg_idx << 2);
                space_end = NVMTL_GFX11_UCONFIG_REG_END;
            }
            if (base_reg >= space_end || (uint64_t)base_reg + (uint64_t)nvals * 4ull > (uint64_t)space_end) {
                info.error_reason = "register address out of range";
                if (info_out) *info_out = info;
                return -1;
            }

            for (uint32_t i = 0u; i < nvals; i++) {
                const uint32_t r = base_reg + i * 4u;
                const uint32_t v = ib[pos + 2u + i];

                /* Invariant 1: forbid legacy VS PGM on GFX11. */
                if (op == NVMTL_GFX11_PKT3_SET_SH_REG &&
                    r == NVMTL_R_00B120_SPI_SHADER_PGM_LO_VS_FORBIDDEN) {
                    info.error_reason = "legacy VS register 0xB120 forbidden on GFX11";
                    if (info_out) *info_out = info;
                    return -1;
                }

                /* Invariant 4: SPI_PS_INPUT_ENA / ADDR Mesa dual invariants. */
                if (r == NVMTL_R_0286CC_SPI_PS_INPUT_ENA || r == NVMTL_R_0286D0_SPI_PS_INPUT_ADDR) {
                    if (!nvmtl_g1_runtime_spi_ps_input_valid(v)) {
                        info.error_reason = "SPI_PS_INPUT_ENA/ADDR violates GFX11 Mesa invariant";
                        if (info_out) *info_out = info;
                        return -1;
                    }
                }

                /* Invariant 5: track SPI_BARYC_CNTL writes; the effective value at every draw must be in
                 * the GFX11 1x whitelist {0x00000000 CENTER, 0x00020000 SAMPLE}. */
                if (r == NVMTL_R_0286E0_SPI_BARYC_CNTL) {
                    saw_baryc_write = 1;
                    cur_baryc_cntl = v;
                    if (nvmtl_gfx11_spi_baryc_valid_1x_raw(v)) {
                        info.baryc_invariant_count++;
                        if (trk.armed) trk.saw_baryc = 1;
                    }
                }

                /* Invariant 6: DB_Z_INFO / DB_STENCIL_INFO SW_MODE==24 & ITERATE_256=1 + 64 KiB DB VA align. */
                if (r == NVMTL_R_028040_DB_Z_INFO) {
                    const uint32_t fmt = v & 0x3u;
                    if (fmt != NVMTL_G2_V_028040_Z_INVALID) {
                        const uint32_t sw_mode = (v >> 4) & 0x1Fu;
                        const uint32_t iter256 = (v >> 20) & 0x1u;
                        if (sw_mode != NVMTL_G2_ADDR_SW_64KB_Z_X || iter256 != 1u) {
                            info.error_reason = "DB_Z_INFO active without SW_MODE=24 or ITERATE_256=1";
                            if (info_out) *info_out = info;
                            return -1;
                        }
                        info.db_sw_mode24_count++;
                    }
                } else if (r == NVMTL_R_028044_DB_STENCIL_INFO) {
                    const uint32_t fmt = v & 0x1u;
                    if (fmt != NVMTL_G2_V_028044_STENCIL_INVALID) {
                        const uint32_t sw_mode = (v >> 4) & 0x1Fu;
                        const uint32_t iter256 = (v >> 20) & 0x1u;
                        if (sw_mode != NVMTL_G2_ADDR_SW_64KB_Z_X || iter256 != 1u) {
                            info.error_reason = "DB_STENCIL_INFO active without SW_MODE=24 or ITERATE_256=1";
                            if (info_out) *info_out = info;
                            return -1;
                        }
                    }
                } else if (r == NVMTL_G2_R_028048_DB_Z_READ_BASE ||
                           r == NVMTL_G2_R_028050_DB_Z_WRITE_BASE ||
                           r == NVMTL_G2_R_02804C_DB_STENCIL_READ_BASE ||
                           r == NVMTL_G2_R_028054_DB_STENCIL_WRITE_BASE) {
                    /* Register holds VA >> 8; 64 KiB alignment requires low 8 bits == 0. */
                    if (v != 0u && (v & 0xFFu) != 0u) {
                        info.error_reason = "DB Z/Stencil base VA is not 64 KiB aligned";
                        if (info_out) *info_out = info;
                        return -1;
                    }
                }

                /* Invariant 3: Cold-state reset register tracking. */
                if (r == NVMTL_R_0283D0_PA_SC_VRS_OVERRIDE_CNTL && v == 0u) {
                    pending_vrs_ctx = 1;
                    if (trk.armed) trk.saw_vrs_ctx = 1;
                    if (pending_vrs_ctx && pending_vrs_ge) {
                        info.vrs_reset_count++;
                        pending_vrs_ctx = 0;
                        pending_vrs_ge = 0;
                    }
                } else if (r == NVMTL_R_03098C_GE_VRS_RATE && v == 0u) {
                    pending_vrs_ge = 1;
                    if (trk.armed) trk.saw_vrs_ge = 1;
                    if (pending_vrs_ctx && pending_vrs_ge) {
                        info.vrs_reset_count++;
                        pending_vrs_ctx = 0;
                        pending_vrs_ge = 0;
                    }
                } else if (r == NVMTL_R_028800_DB_DEPTH_CONTROL && v == 0u) {
                    info.db_reset_count++;
                    if (trk.armed) trk.saw_db = 1;
                } else if (r == NVMTL_R_028780_CB_BLEND0_CONTROL && v == 0u) {
                    info.blend_reset_count++;
                    if (trk.armed) trk.saw_blend = 1;
                } else if (r == NVMTL_R_028240_PA_SC_GENERIC_SCISSOR_TL) {
                    info.scissor_reset_count++;
                    if (trk.armed) trk.saw_scissor_tl = 1;
                } else if (r == NVMTL_R_028244_PA_SC_GENERIC_SCISSOR_BR) {
                    if (trk.armed) trk.saw_scissor_br = 1;
                }
            }
        }

        pos += 1u + (size_t)payload_dw;
    }

    if ((info.draw_auto_count + info.draw_index2_count) == 0u) {
        info.error_reason = "multi-pass IB contains zero draws";
        if (info_out) *info_out = info;
        return -1;
    }

    if (complete_transitions_before_draw < expected_transitions) {
        info.error_reason = "missing inter-pass barrier (TCP/GL1/GL2 inv + cold-state reset)";
        if (info_out) *info_out = info;
        return -1;
    }

    /* Invariant 7: post-final-draw PWS flush + ACQUIRE_MEM (+ optional single separate 64-bit fence). */
    if (!saw_pws_rel_since_draw || !saw_pws_acq_since_rel) {
        info.error_reason = "missing final post-pass PWS RELEASE_MEM + ACQUIRE_MEM";
        if (info_out) *info_out = info;
        return -1;
    }
    if (expect_fence) {
        if (info.eop_fence_count != 1u || !saw_fence_since_draw) {
            info.error_reason = "expected exactly 1 final separate 64-bit EOP fence RELEASE_MEM";
            if (info_out) *info_out = info;
            return -1;
        }
    } else if (info.eop_fence_count != 0u) {
        info.error_reason = "unexpected 64-bit EOP fence RELEASE_MEM when fence_va == 0";
        if (info_out) *info_out = info;
        return -1;
    }

    if (info_out) *info_out = info;
    return 0;
}

/* ---- Hazard & Dependency Helpers -------------------------------------------------------------------------------- */

static int mp_ranges_overlap(uint64_t a_va, uint64_t a_sz, uint64_t b_va, uint64_t b_sz)
{
    if (a_va == 0ull || b_va == 0ull) return 0;
    if (a_va == b_va) return 1;
    if (a_sz == 0ull || b_sz == 0ull) return 0;
    const uint64_t a_end = (UINT64_MAX - a_va < a_sz) ? UINT64_MAX : (a_va + a_sz);
    const uint64_t b_end = (UINT64_MAX - b_va < b_sz) ? UINT64_MAX : (b_va + b_sz);
    return (a_va < b_end && b_va < a_end) ? 1 : 0;
}

static size_t mp_align_up(size_t v, size_t align)
{
    if (align <= 1u) return v;
    const size_t rem = v % align;
    return rem == 0u ? v : (v + (align - rem));
}

typedef struct {
    uint64_t va;
    uint64_t bytes;
} mp_rt_range;

typedef struct {
    nvmtl_mp_pass_kind kind;
    int                used_db;
    uint32_t           rt_width;
    uint32_t           rt_height;
    int                samples_prior_rt;
} mp_pass_meta;

static int mp_mixed_hazard(const mp_pass_slot *a, const mp_pass_slot *b)
{
    if (!a || !b) return 0;
    if (a->kind == NVMTL_MP_PASS_COMPUTE) {
        for (uint32_t i = 0u; i < a->resource_count; i++) {
            for (uint32_t j = 0u; b->kind == NVMTL_MP_PASS_COMPUTE && j < b->resource_count; j++)
                if ((a->resources[i].is_write || b->resources[j].is_write) &&
                    mp_ranges_overlap(a->resources[i].va, a->resources[i].size_bytes,
                                      b->resources[j].va, b->resources[j].size_bytes)) return 1;
            if (b->kind == NVMTL_MP_PASS_BLIT &&
                ((a->resources[i].is_write && mp_ranges_overlap(a->resources[i].va, a->resources[i].size_bytes, b->src_va, b->src_bytes)) ||
                 mp_ranges_overlap(a->resources[i].va, a->resources[i].size_bytes, b->dst_va, b->dst_bytes))) return 1;
        }
    }
    if (a->kind == NVMTL_MP_PASS_BLIT && b->kind == NVMTL_MP_PASS_COMPUTE)
        for (uint32_t j = 0u; j < b->resource_count; j++)
            if (mp_ranges_overlap(a->dst_va, a->dst_bytes, b->resources[j].va, b->resources[j].size_bytes)) return 1;
    if (a->kind == NVMTL_MP_PASS_BLIT && b->kind == NVMTL_MP_PASS_BLIT)
        return mp_ranges_overlap(a->dst_va, a->dst_bytes, b->src_va, b->src_bytes) ||
               mp_ranges_overlap(a->dst_va, a->dst_bytes, b->dst_va, b->dst_bytes);
    return 0;
}

static int mp_fail(nvmtl_mp_submit_result *res_out, uint64_t mask, const char *msg)
{
    mp_tls_err = msg;
    mp_tls_fail_mask = mask;
    if (res_out) res_out->fallback_mask |= mask;
    mp_record_fallback_bits(mask);
    if (mp_log_enabled()) {
        fprintf(stderr, "nvmtl-g2: mp-refuse mp_mask=0x%llx pass=%u reason=%s\n",
                (unsigned long long)mask, mp_tls_pass_index,
                (msg && msg[0] != '\0') ? msg : "unknown");
    }
    return -1;
}

/* ---- Unified Multi-Pass Encode & Submit Coordinator ------------------------------------------------------------- */

int nvmtl_mp_encode_and_submit(const nvmtl_mp_cb_capture *cb,
                               const nvmtl_mp_submit_io *io,
                               nvmtl_mp_submit_result *res_out)
{
    mp_tls_err = NULL;
    mp_tls_fail_mask = 0ull;
    mp_tls_pass_index = 0u;
    if (res_out) memset(res_out, 0, sizeof *res_out);
    (void)__atomic_fetch_add(&mp_st_attempts, 1ull, __ATOMIC_RELAXED);

    if (!cb || !io || !res_out || !io->submit_ib)
        return mp_fail(res_out, NVMTL_MP_FB_NULL_OR_MALFORMED, "null capture, io, result, or submit_ib");
    /* Wave 16 integration (Item 266): clear any stale thread-local G2 refusal mask before encoding passes so
     * nvmtl_mp_cb_capture_g2_ineligible_mask() only observes masks recorded by this multipass attempt. */
    nvmtl_g2_runtime_reset_last_fail_mask();

    /* 1. Strict default-OFF opt-in gates: G1 always required; G2 additionally required if any G2 pass exists. */
    if (!nvmtl_g1_runtime_enabled())
        return mp_fail(res_out, NVMTL_MP_FB_GATE_OFF, "native render G1 gate is OFF");
    if (cb->has_g2 && !nvmtl_g2_runtime_enabled())
        return mp_fail(res_out, NVMTL_MP_FB_GATE_OFF, "native render G2 gate is OFF for sequence containing G2 pass");

    /* 2. Check latched CB ineligibility (e.g. mixed unsupported encoder) and pass bounds. */
    if (cb->ineligible_mask != NVMTL_MP_FB_NONE)
        return mp_fail(res_out, cb->ineligible_mask, "command buffer marked ineligible (mixed/unsupported encoder)");
    if (cb->native_buf_overflow)
        return mp_fail(res_out, NVMTL_MP_FB_EMPTY_OR_OVERFLOW, "native buffer tracking overflow");
    if (cb->pass_count == 0u || cb->pass_count > NVMTL_MP_MAX_PASSES)
        return mp_fail(res_out, NVMTL_MP_FB_EMPTY_OR_OVERFLOW, "empty or overflowing pass count");
    if (io->fence_va != 0ull && (io->fence_va & (NVMTL_G2_FENCE_ALIGN - 1ull)) != 0ull)
        return mp_fail(res_out, NVMTL_MP_FB_NULL_OR_MALFORMED, "fence_va not 8-byte aligned");

    /* 3. Pre-flight cross-pass hazard & RT-to-texture dependency scan (ZERO GPU submissions on any hazard). */
    mp_rt_range written_rts[NVMTL_MP_MAX_PASSES * NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS];
    uint32_t n_written_rts = 0u;
    mp_pass_meta meta[NVMTL_MP_MAX_PASSES];
    memset(meta, 0, sizeof meta);

    for (uint32_t i = 0u; i < cb->pass_count; i++) {
        const mp_pass_slot *slot = &cb->passes[i];
        mp_tls_pass_index = i;
        meta[i].kind = slot->kind;
        if (slot->has_resolve && nvmtl_mp_msaa_resolve_validate(&slot->resolve) != 0)
            return mp_fail(res_out, NVMTL_MP_FB_INVARIANT_REJECT, "invalid msaa resolve");
        if (slot->kind == NVMTL_MP_PASS_COMPUTE) {
            nvmtl_mp_compute_pass_desc d = { slot->mixed_ib, slot->mixed_ib_dwords, slot->resources,
                                             slot->resource_count, slot->requires_wave32, slot->wave_size };
            if (nvmtl_mp_compute_pass_validate(&d) != 0)
                return mp_fail(res_out, NVMTL_MP_FB_INVARIANT_REJECT, "invalid compute pass");
            continue;
        }
        if (slot->kind == NVMTL_MP_PASS_BLIT) {
            nvmtl_mp_blit_pass_desc d = { slot->mixed_ib, slot->mixed_ib_dwords, slot->src_va, slot->src_bytes,
                                          slot->dst_va, slot->dst_bytes };
            if (nvmtl_mp_blit_pass_validate(&d) != 0)
                return mp_fail(res_out, NVMTL_MP_FB_PASS_INELIGIBLE, "invalid blit pass");
            continue;
        }

        if (slot->kind == NVMTL_MP_PASS_G1) {
            if (!slot->g1)
                return mp_fail(res_out, NVMTL_MP_FB_NULL_OR_MALFORMED, "null G1 pass capture");
            if (nvmtl_g1_runtime_capture_ineligible_mask(slot->g1) != 0ull)
                return mp_fail(res_out, NVMTL_MP_FB_PASS_INELIGIBLE, "G1 pass marked ineligible");

            nvmtl_g1_runtime_surface_usage su;
            if (nvmtl_g1_runtime_capture_surface_usage(slot->g1, &su) != 0)
                return mp_fail(res_out, NVMTL_MP_FB_NULL_OR_MALFORMED, "failed to inspect G1 surface usage");

            meta[i].used_db = (su.has_depth || su.has_stencil) ? 1 : 0;
            meta[i].rt_width = su.rt_width;
            meta[i].rt_height = su.rt_height;

            /* Feedback-loop check: active RT VA range must NEVER overlap any sampled input texture. */
            for (uint32_t k = 0u; k < su.sampled_count; k++) {
                if (mp_ranges_overlap(su.rt_va, su.rt_bytes, su.sampled_va[k], su.sampled_bytes[k]))
                    return mp_fail(res_out, NVMTL_MP_FB_FEEDBACK_LOOP,
                                   "feedback loop hazard: active color RT bound as sampled input texture in same pass");
                for (uint32_t w = 0u; w < n_written_rts; w++) {
                    if (mp_ranges_overlap(written_rts[w].va, written_rts[w].bytes,
                                          su.sampled_va[k], su.sampled_bytes[k])) {
                        meta[i].samples_prior_rt = 1;
                    }
                }
            }
            if (su.rt_va != 0ull && n_written_rts < (uint32_t)(sizeof(written_rts) / sizeof(written_rts[0]))) {
                written_rts[n_written_rts].va = su.rt_va;
                written_rts[n_written_rts].bytes = su.rt_bytes;
                n_written_rts++;
            }
        } else if (slot->kind == NVMTL_MP_PASS_G2) {
            if (!slot->g2)
                return mp_fail(res_out, NVMTL_MP_FB_NULL_OR_MALFORMED, "null G2 pass capture");
            if (nvmtl_g2_runtime_capture_ineligible_mask(slot->g2) != 0ull)
                return mp_fail(res_out, NVMTL_MP_FB_PASS_INELIGIBLE, "G2 pass marked ineligible");

            nvmtl_g2_runtime_surface_usage su;
            if (nvmtl_g2_runtime_capture_surface_usage(slot->g2, &su) != 0)
                return mp_fail(res_out, NVMTL_MP_FB_NULL_OR_MALFORMED, "failed to inspect G2 surface usage");

            meta[i].used_db = (su.has_depth || su.has_stencil) ? 1 : 0;
            if (su.color_count > 0u) {
                meta[i].rt_width = su.color_width[0];
                meta[i].rt_height = su.color_height[0];
            }

            /* Wave 14 W14-NM1: G2 RT-to-texture dependency & same-pass feedback-loop checks. */
            for (uint32_t k = 0u; k < su.sampled_count; k++) {
                for (uint32_t c = 0u; c < su.color_count; c++) {
                    if (mp_ranges_overlap(su.color_va[c], su.color_bytes[c],
                                          su.sampled_va[k], su.sampled_bytes[k]))
                        return mp_fail(res_out, NVMTL_MP_FB_FEEDBACK_LOOP,
                                       "feedback loop hazard: G2 active color RT bound as sampled texture in same pass");
                }
                if (su.has_depth && su.depth_va != 0ull &&
                    mp_ranges_overlap(su.depth_va, su.depth_bytes, su.sampled_va[k], su.sampled_bytes[k]))
                    return mp_fail(res_out, NVMTL_MP_FB_FEEDBACK_LOOP,
                                   "feedback loop hazard: G2 active depth target bound as sampled texture in same pass");
                if (su.has_stencil && su.stencil_va != 0ull &&
                    mp_ranges_overlap(su.stencil_va, su.stencil_bytes, su.sampled_va[k], su.sampled_bytes[k]))
                    return mp_fail(res_out, NVMTL_MP_FB_FEEDBACK_LOOP,
                                   "feedback loop hazard: G2 active stencil target bound as sampled texture in same pass");
                for (uint32_t w = 0u; w < n_written_rts; w++) {
                    if (mp_ranges_overlap(written_rts[w].va, written_rts[w].bytes,
                                          su.sampled_va[k], su.sampled_bytes[k])) {
                        meta[i].samples_prior_rt = 1;
                    }
                }
            }

            /* Same-pass attachment aliasing hazard checks (MRT0 vs MRT1, depth/stencil vs color or each other). */
            if (su.color_count >= 2u &&
                mp_ranges_overlap(su.color_va[0], su.color_bytes[0], su.color_va[1], su.color_bytes[1])) {
                return mp_fail(res_out, NVMTL_MP_FB_FEEDBACK_LOOP,
                               "hazard: G2 MRT0 and MRT1 color targets overlap VA range");
            }
            if (su.has_depth && su.depth_va != 0ull) {
                for (uint32_t c = 0u; c < su.color_count; c++) {
                    if (mp_ranges_overlap(su.depth_va, su.depth_bytes, su.color_va[c], su.color_bytes[c]))
                        return mp_fail(res_out, NVMTL_MP_FB_FEEDBACK_LOOP,
                                       "hazard: G2 depth target overlaps color RT VA range");
                }
            }
            if (su.has_stencil && su.stencil_va != 0ull) {
                for (uint32_t c = 0u; c < su.color_count; c++) {
                    if (mp_ranges_overlap(su.stencil_va, su.stencil_bytes, su.color_va[c], su.color_bytes[c]))
                        return mp_fail(res_out, NVMTL_MP_FB_FEEDBACK_LOOP,
                                       "hazard: G2 stencil target overlaps color RT VA range");
                }
                if (su.has_depth && su.depth_va != 0ull &&
                    mp_ranges_overlap(su.depth_va, su.depth_bytes, su.stencil_va, su.stencil_bytes)) {
                    return mp_fail(res_out, NVMTL_MP_FB_FEEDBACK_LOOP,
                                   "hazard: G2 depth and stencil targets overlap VA range");
                }
            }
            for (uint32_t c = 0u; c < su.color_count; c++) {
                if (su.color_va[c] != 0ull &&
                    n_written_rts < (uint32_t)(sizeof(written_rts) / sizeof(written_rts[0]))) {
                    written_rts[n_written_rts].va = su.color_va[c];
                    written_rts[n_written_rts].bytes = su.color_bytes[c];
                    n_written_rts++;
                }
            }
            /* Wave 18B W18B-NM1 (Item 272): track depth/stencil RT writes in written_rts so a
             * prior-depth -> sampled-depth edge (e.g. compare_sampler_shadow / gfx_tex_ext_formats)
             * increments samples_prior_rt / rt_to_texture_edge accurately alongside color-RT edges.
             * The inter-pass TCP/GL1/GL2 barrier invalidations remain unconditional. */
            if (su.has_depth && su.depth_va != 0ull &&
                n_written_rts < (uint32_t)(sizeof(written_rts) / sizeof(written_rts[0]))) {
                written_rts[n_written_rts].va = su.depth_va;
                written_rts[n_written_rts].bytes = su.depth_bytes;
                n_written_rts++;
            }
            if (su.has_stencil && su.stencil_va != 0ull &&
                n_written_rts < (uint32_t)(sizeof(written_rts) / sizeof(written_rts[0]))) {
                written_rts[n_written_rts].va = su.stencil_va;
                written_rts[n_written_rts].bytes = su.stencil_bytes;
                n_written_rts++;
            }
        } else {
            return mp_fail(res_out, NVMTL_MP_FB_NULL_OR_MALFORMED, "unknown pass kind");
        }
    }

    /* 4. Allocate unified IB buffer and per-pass scratch staging buffer. */
    uint32_t *unified_buf = (uint32_t *)calloc((size_t)NVMTL_MP_MAX_IB_DWORDS, sizeof(uint32_t));
    const size_t pass_cap = (size_t)NVMTL_G2_RUNTIME_MAX_IB_DWORDS;
    uint32_t *pass_buf = (uint32_t *)calloc(pass_cap, sizeof(uint32_t));
    if (!unified_buf || !pass_buf) {
        free(unified_buf);
        free(pass_buf);
        return mp_fail(res_out, NVMTL_MP_FB_EMPTY_OR_OVERFLOW, "out of memory allocating multi-pass IB");
    }

    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, unified_buf, (size_t)(NVMTL_MP_MAX_IB_DWORDS - 2u));

    size_t set0_off = 0u;
    uint32_t g1_count = 0u, g2_count = 0u, total_draws = 0u;
    uint32_t transitions_emitted = 0u, rt_to_tex_transitions = 0u;
    /* Wave 15 W15-NM1: aggregate G2 pass telemetry for accurate g2_native_draws accounting. */
    uint32_t g2_draws = 0u, g2_indexed_draws = 0u, g2_ds_draws = 0u, g2_mrt_draws = 0u;
    uint32_t g2_textured_draws = 0u, g2_resolve_passes = 0u, g2_clear_passes = 0u;
    uint32_t g2_pipe_switches = 0u, g2_state_switches = 0u;
    int last_used_db = 0;

    for (uint32_t i = 0u; i < cb->pass_count; i++) {
        const mp_pass_slot *slot = &cb->passes[i];
        size_t pass_ndw = 0u;
        mp_tls_pass_index = i;

        if (slot->kind == NVMTL_MP_PASS_COMPUTE || slot->kind == NVMTL_MP_PASS_BLIT) {
            pass_ndw = slot->mixed_ib_dwords;
            if (pass_ndw == 0u || pass_ndw > pass_cap || !mp_type3_ib_valid(slot->mixed_ib, slot->mixed_ib_dwords)) {
                free(unified_buf);
                free(pass_buf);
                return mp_fail(res_out, NVMTL_MP_FB_INVARIANT_REJECT, "mixed pass IB validation failed");
            }
            memcpy(pass_buf, slot->mixed_ib, pass_ndw * sizeof(uint32_t));
        } else if (slot->kind == NVMTL_MP_PASS_G1) {
            nvmtl_g1_runtime_submit_io g1_io;
            memset(&g1_io, 0, sizeof g1_io);
            g1_io.register_isa = io->register_isa;
            g1_io.alloc_scratch = io->alloc_scratch;
            g1_io.ctx = io->ctx;
            g1_io.attr_ring_va = io->attr_ring_va;
            g1_io.attr_ring_bytes = io->attr_ring_bytes;
            if (io->set0_cpu_buf && io->set0_va != 0ull && set0_off < io->set0_cap) {
                g1_io.set0_va = io->set0_va + (uint64_t)set0_off;
                g1_io.set0_cpu_buf = (uint8_t *)io->set0_cpu_buf + set0_off;
                g1_io.set0_cap = io->set0_cap - set0_off;
            }
            /* Suppress per-pass 64-bit fence; coordinator emits single final EOP fence at end. */
            g1_io.fence_va = 0ull;
            g1_io.fence_seq = 0ull;

            nvmtl_g1_runtime_submit_result g1_res;
            uint64_t g1_fail = 0ull;
            if (nvmtl_g1_runtime_encode_pass_ib(slot->g1, &g1_io, pass_buf, pass_cap,
                                                &pass_ndw, &g1_res, &g1_fail) != 0) {
                free(unified_buf);
                free(pass_buf);
                return mp_fail(res_out, NVMTL_MP_FB_PASS_INELIGIBLE, "G1 pass encode/validation failed");
            }
            if (g1_res.set0_bytes_written > 0u) {
                set0_off += mp_align_up((size_t)g1_res.set0_bytes_written,
                                        (size_t)NVMTL_G1_RUNTIME_SET0_SLOT_BYTES);
                if (set0_off > io->set0_cap) {
                    free(unified_buf);
                    free(pass_buf);
                    return mp_fail(res_out, NVMTL_MP_FB_IO_OR_SUBMIT, "Set-0 staging buffer overflow across G1 passes");
                }
            }
            g1_count++;
            total_draws += g1_res.draws_emitted;
        } else {
            nvmtl_g2_runtime_submit_io g2_io;
            memset(&g2_io, 0, sizeof g2_io);
            g2_io.register_isa = io->register_isa;
            g2_io.alloc_scratch = io->alloc_scratch;
            g2_io.fill_native = io->fill_native;
            g2_io.ctx = io->ctx;
            g2_io.attr_ring_va = io->attr_ring_va;
            g2_io.attr_ring_bytes = io->attr_ring_bytes;
            if (io->set0_cpu_buf && io->set0_va != 0ull && set0_off < io->set0_cap) {
                g2_io.set0_va = io->set0_va + (uint64_t)set0_off;
                g2_io.set0_cpu_buf = (uint8_t *)io->set0_cpu_buf + set0_off;
                g2_io.set0_cap = io->set0_cap - set0_off;
            }
            /* Suppress per-pass 64-bit fence; coordinator emits single final EOP fence at end. */
            g2_io.fence_va = 0ull;
            g2_io.fence_seq = 0ull;

            nvmtl_g2_runtime_submit_result g2_res;
            uint64_t g2_fail = 0ull;
            if (nvmtl_g2_runtime_encode_pass_ib(slot->g2, &g2_io, pass_buf, pass_cap,
                                                &pass_ndw, &g2_res, &g2_fail) != 0) {
                free(unified_buf);
                free(pass_buf);
                const uint64_t mp_reason = (g2_fail == NVMTL_G2_FB_INVARIANT_REJECT)
                                               ? NVMTL_MP_FB_INVARIANT_REJECT
                                               : NVMTL_MP_FB_PASS_INELIGIBLE;
                const char *g2_err = nvmtl_g2_runtime_last_error();
                return mp_fail(res_out, mp_reason,
                               (g2_err && g2_err[0] != '\0') ? g2_err : "G2 pass encode/validation failed");
            }
            if (g2_res.set0_bytes_written > 0u) {
                set0_off += mp_align_up((size_t)g2_res.set0_bytes_written, 64u);
                if (set0_off > io->set0_cap) {
                    free(unified_buf);
                    free(pass_buf);
                    return mp_fail(res_out, NVMTL_MP_FB_IO_OR_SUBMIT, "Set-0 staging buffer overflow across G2 passes");
                }
            }
            g2_count++;
            total_draws += g2_res.draws_emitted;
            g2_draws += g2_res.draws_emitted;
            g2_indexed_draws += g2_res.indexed_draws;
            g2_ds_draws += g2_res.depth_stencil_draws;
            g2_mrt_draws += g2_res.mrt_draws;
            g2_textured_draws += g2_res.textured;
            g2_resolve_passes += g2_res.resolve_emitted;
            g2_clear_passes += g2_res.clear_emitted;
            g2_pipe_switches += g2_res.pipeline_switches;
            g2_state_switches += g2_res.state_switches;
        }

        if (pass_ndw == 0u || pass_ndw > ib.cap_dw - ib.ndw) {
            free(unified_buf);
            free(pass_buf);
            return mp_fail(res_out, NVMTL_MP_FB_EMPTY_OR_OVERFLOW, "unified multi-pass IB capacity overflow");
        }
        memcpy(ib.buf + ib.ndw, pass_buf, pass_ndw * sizeof(uint32_t));
        ib.ndw += pass_ndw;
        last_used_db = meta[i].used_db;

        /* 5. Emit GFX11 inter-pass barrier + cold-state isolation reset between Pass i and Pass i+1. */
        if (i + 1u < cb->pass_count) {
            nvmtl_mp_transition_desc tr;
            memset(&tr, 0, sizeof tr);
            tr.from_pass_index = i;
            tr.to_pass_index = i + 1u;
            tr.from_kind = meta[i].kind;
            tr.to_kind = meta[i + 1u].kind;
            tr.flush_cb = 1;
            tr.flush_db = meta[i].used_db ? 1 : 0;
            tr.flush_cs = ((cb->passes[i + 1u].kind == NVMTL_MP_PASS_COMPUTE &&
                            slot->kind != NVMTL_MP_PASS_COMPUTE) ||
                           (slot->kind == NVMTL_MP_PASS_COMPUTE &&
                            cb->passes[i + 1u].kind != NVMTL_MP_PASS_COMPUTE) ||
                           (slot->kind == NVMTL_MP_PASS_COMPUTE &&
                            cb->passes[i + 1u].kind == NVMTL_MP_PASS_COMPUTE &&
                            mp_mixed_hazard(slot, &cb->passes[i + 1u])));
            tr.gcr_wb = (tr.flush_cs || slot->has_resolve || slot->kind == NVMTL_MP_PASS_BLIT ||
                         cb->passes[i + 1u].kind == NVMTL_MP_PASS_BLIT) ? 1 : 0;
            tr.inv_tcp_gl1_gl2 = 1;
            tr.gcr_inv = (tr.flush_cs || slot->has_resolve || tr.inv_tcp_gl1_gl2) ? 1 : 0;
            tr.rt_to_texture_edge = meta[i + 1u].samples_prior_rt ? 1 : 0;
            tr.cold_state_reset = (tr.to_kind == NVMTL_MP_PASS_G1 || tr.to_kind == NVMTL_MP_PASS_G2) ? 1 : 0;
            tr.rt_width_next = meta[i + 1u].rt_width;
            tr.rt_height_next = meta[i + 1u].rt_height;

            if (nvmtl_mp_emit_interpass_barrier(&ib, &tr) != 0) {
                free(unified_buf);
                free(pass_buf);
                return mp_fail(res_out, NVMTL_MP_FB_EMPTY_OR_OVERFLOW, "inter-pass barrier IB overflow");
            }
            res_out->transitions[transitions_emitted] = tr;
            transitions_emitted++;
            if (tr.rt_to_texture_edge) rt_to_tex_transitions++;
        }
    }

    free(pass_buf);
    pass_buf = NULL;

    /* 6. Emit final post-sequence PWS flush + separate 64-bit EOP fence RELEASE_MEM. */
    if (nvmtl_mp_emit_final_flush_and_fence(&ib, last_used_db, io->fence_va, io->fence_seq) != 0) {
        free(unified_buf);
        return mp_fail(res_out, NVMTL_MP_FB_EMPTY_OR_OVERFLOW, "final flush/fence emission failed");
    }

    /* 7. Append the two verified tail NOPs required by the raw-IB submitter. */
    unified_buf[ib.ndw] = NVMTL_PM4_VERIFIED_CLEAR_NOP;
    unified_buf[ib.ndw + 1u] = NVMTL_PM4_VERIFIED_CLEAR_NOP;
    const uint32_t total_dwords = (uint32_t)(ib.ndw + 2u);

    /* 8. Full unified IB validation across all passes & transitions (all 7 GFX11 invariants). */
    nvmtl_mp_ib_validate_info vinfo;
    if (nvmtl_mp_validate_ib(unified_buf, (size_t)total_dwords,
                             transitions_emitted,
                             io->fence_va != 0ull ? 1 : 0,
                             &vinfo) != 0) {
        free(unified_buf);
        res_out->validate_info = vinfo;
        return mp_fail(res_out, NVMTL_MP_FB_INVARIANT_REJECT,
                       vinfo.error_reason ? vinfo.error_reason : "multi-pass IB validator rejected stream");
    }

    /* 8b. Wave 15 W15-NM1: strict G2 multi-pass validator parity. When the whole sequence is G2
     * passes, independently split the IB at each PKT3_CONTEXT_CONTROL pass preamble, re-validate
     * every pass segment with the core G2 validator (1x-only invariant, EOP/PWS split), verify an
     * inter-pass barrier (VGT_FLUSH + PWS RELEASE_MEM + full-inv PWS ACQUIRE_MEM + DB cold reset)
     * sits between every consecutive pass, and confirm the single 64-bit EOP fence only at CB tail. */
    if (g1_count == 0u && g2_count == cb->pass_count && cb->pass_count >= 2u) {
        nvmtl_g2_multipass_validate_info g2vinfo;
        if (nvmtl_g2_validate_multipass_ib(unified_buf, (size_t)total_dwords,
                                           cb->pass_count, io->fence_va != 0ull ? 1 : 0,
                                           &g2vinfo) != 0) {
            free(unified_buf);
            return mp_fail(res_out, NVMTL_MP_FB_INVARIANT_REJECT,
                           g2vinfo.error_reason ? g2vinfo.error_reason
                                                : "G2 multi-pass validator rejected stream");
        }
    }

    /* 9. Collect deduplicated VMID A poison ranges across all passes and submit once. */
    uint64_t p_va[NVMTL_MP_MAX_POISON];
    uint64_t p_sz[NVMTL_MP_MAX_POISON];
    const int n_poison = nvmtl_mp_cb_capture_poison(cb, p_va, p_sz, NVMTL_MP_MAX_POISON);
    if (n_poison < 0) {
        free(unified_buf);
        return mp_fail(res_out, NVMTL_MP_FB_EMPTY_OR_OVERFLOW, "multi-pass poison range overflow");
    }

    uint64_t seqno = 0ull;
    const int sret = io->submit_ib(io->ctx, unified_buf, total_dwords,
                                   n_poison > 0 ? p_va : NULL,
                                   n_poison > 0 ? p_sz : NULL,
                                   (uint32_t)n_poison, &seqno);
    free(unified_buf);
    if (sret != 0)
        return mp_fail(res_out, NVMTL_MP_FB_IO_OR_SUBMIT, "multi-pass raw IB submission failed");

    (void)__atomic_fetch_add(&mp_st_submits, 1ull, __ATOMIC_RELAXED);
    (void)__atomic_fetch_add(&mp_st_passes_emitted, (uint64_t)cb->pass_count, __ATOMIC_RELAXED);
    (void)__atomic_fetch_add(&mp_st_transitions_emitted, (uint64_t)transitions_emitted, __ATOMIC_RELAXED);
    (void)__atomic_fetch_add(&mp_st_rt_to_tex_edges, (uint64_t)rt_to_tex_transitions, __ATOMIC_RELAXED);

    /* Wave 15 W15-NM1: account multi-pass G2 draws in the G2 telemetry so g2_native_draws reflects
     * native multi-pass commits accurately (one attempt/submit per committed sequence, all draws). */
    if (g2_count > 0u && g2_draws > 0u) {
        nvmtl_g2_runtime_note_attempt_hit(g2_draws, g2_indexed_draws, g2_ds_draws, g2_mrt_draws);
        nvmtl_g2_runtime_note_switch_hit(g2_pipe_switches, g2_state_switches);
        nvmtl_g2_runtime_note_closure_hit(g2_textured_draws, 0u, g2_resolve_passes, g2_clear_passes);
    }

    res_out->seqno = seqno;
    res_out->pass_count = cb->pass_count;
    res_out->g1_pass_count = g1_count;
    res_out->g2_pass_count = g2_count;
    res_out->transitions_emitted = transitions_emitted;
    res_out->rt_to_texture_transitions = rt_to_tex_transitions;
    res_out->total_draws = total_draws;
    res_out->g2_draws = g2_draws;
    res_out->g2_indexed_draws = g2_indexed_draws;
    res_out->g2_depth_stencil_draws = g2_ds_draws;
    res_out->g2_mrt_draws = g2_mrt_draws;
    res_out->g2_textured_draws = g2_textured_draws;
    res_out->ib_dwords = total_dwords;
    res_out->set0_bytes_written = (uint32_t)set0_off;
    res_out->fallback_mask = NVMTL_MP_FB_NONE;
    res_out->validate_info = vinfo;
    mp_tls_fail_mask = 0ull;
    mp_tls_pass_index = 0u;
    return 0;
}

/* ---- Wave 7C / P10-3b (Item 206): Live Multi-Pass Commit Bridge ------------------------------------------------ */

int nvmtl_mp_bridge_commit(const nvmtl_mp_cb_capture *cb,
                           const nvmtl_mp_bridge_io *bio,
                           nvmtl_mp_submit_result *res_out)
{
    if (res_out) memset(res_out, 0, sizeof *res_out);
    if (!cb || !bio || !bio->io.submit_ib) {
        nvmtl_mp_note_refusal(NVMTL_MP_FB_NULL_OR_MALFORMED);
        mp_tls_err = "null capture, bridge io, or submit callback";
        mp_tls_fail_mask = NVMTL_MP_FB_NULL_OR_MALFORMED;
        return -1;
    }
    if (!nvmtl_mp_bridge_enabled()) {
        /* Opt-in gate default OFF: fail closed to RADV with explicit telemetry. */
        nvmtl_mp_note_refusal(NVMTL_MP_FB_COMMIT_BRIDGE_OFF);
        mp_tls_err = "NVMTL_RENDER_MULTIPASS != 1 (multi-pass commit bridge disabled)";
        mp_tls_fail_mask = NVMTL_MP_FB_COMMIT_BRIDGE_OFF;
        return -1;
    }
    if (bio->retain_resources) {
        if (bio->retain_resources(bio->ctx, cb) != 0) {
            nvmtl_mp_note_refusal(NVMTL_MP_FB_IO_OR_SUBMIT);
            mp_tls_err = "failed to retain multi-pass native VMID-B buffers or IOSurface leases";
            mp_tls_fail_mask = NVMTL_MP_FB_IO_OR_SUBMIT;
            return -1;
        }
    }
    const int rc = nvmtl_mp_encode_and_submit(cb, &bio->io, res_out);
    if (rc != 0) {
        if (bio->release_resources) bio->release_resources(bio->ctx, 0);
        return -1;
    }
    return 0;
}
