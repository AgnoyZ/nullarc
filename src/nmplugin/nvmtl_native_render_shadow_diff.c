/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_render_shadow_diff.c - Native Render G1 (Item 173 / P5-2):
 * Opt-In Offscreen Shadow Pixel Diff Framework (Native G1 vs RADV reference).
 *
 * Pure C11 + POSIX pthreads. ZERO Objective-C, ZERO Vulkan, ZERO Mesa runtime,
 * ZERO IOKit calls, ZERO GPU submissions.
 */
#include "nvmtl_native_render_shadow_diff.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Global Cached Opt-In State & Telemetry --------------------------------------------------------------------- */

int nvmtl_g1_shadow_diff_state_cached = -1;

static pthread_mutex_t g_diff_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_diff_tol_cached = NVMTL_G1_SHADOW_DIFF_DEFAULT_TOL;
static uint32_t g_diff_max_logs_cached = NVMTL_G1_SHADOW_DIFF_DEFAULT_MAX_LOGS;
static uint32_t g_diff_logs_emitted;
static nvmtl_g1_shadow_diff_log_sink_fn g_diff_log_sink;
static void *g_diff_log_sink_user;

static uint64_t g_diff_passes_compared;
static uint64_t g_diff_passes_exact;
static uint64_t g_diff_passes_within_tol;
static uint64_t g_diff_passes_mismatched;
static uint64_t g_diff_passes_skipped;
static uint64_t g_diff_skip_hist[NVMTL_G1_DIFF_SKIP_REASON_COUNT];
static uint32_t g_diff_worst_max_delta;

/* ---- Environment Parsing & Configuration ------------------------------------------------------------------------ */

int nvmtl_g1_shadow_diff_parse_env(const char *enable_env, const char *tol_env, uint32_t *tol_out)
{
    uint32_t tol = NVMTL_G1_SHADOW_DIFF_DEFAULT_TOL;
    if (tol_env && tol_env[0] != '\0') {
        /* Reject leading signs / whitespace so only clean decimal integers in [0, 255] are accepted. */
        if (tol_env[0] >= '0' && tol_env[0] <= '9') {
            char *end = NULL;
            const unsigned long long v = strtoull(tol_env, &end, 10);
            if (end && end != tol_env && *end == '\0' && v <= (unsigned long long)NVMTL_G1_SHADOW_DIFF_MAX_TOL) {
                tol = (uint32_t)v;
            }
        }
    }
    if (tol_out) *tol_out = tol;
    return (enable_env && strcmp(enable_env, "1") == 0) ? 1 : 0;
}

void nvmtl_g1_shadow_diff_configure(const char *enable_env, const char *tol_env, int reset_stats)
{
    uint32_t tol = NVMTL_G1_SHADOW_DIFF_DEFAULT_TOL;
    const int enabled = nvmtl_g1_shadow_diff_parse_env(enable_env, tol_env, &tol);
    pthread_mutex_lock(&g_diff_lock);
    __atomic_store_n(&g_diff_tol_cached, tol, __ATOMIC_RELEASE);
    __atomic_store_n(&nvmtl_g1_shadow_diff_state_cached, enabled ? 1 : 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_diff_lock);
    if (reset_stats) nvmtl_g1_shadow_diff_stats_reset();
}

int nvmtl_g1_shadow_diff_init_from_env(void)
{
    const int cached = __atomic_load_n(&nvmtl_g1_shadow_diff_state_cached, __ATOMIC_ACQUIRE);
    if (cached >= 0) return cached;

    const char *en = getenv(NVMTL_G1_ENV_SHADOW_DIFF);
    const char *tol_s = getenv(NVMTL_G1_ENV_SHADOW_DIFF_TOL);
    const char *max_logs_s = getenv(NVMTL_G1_ENV_SHADOW_DIFF_MAX_LOGS);
    uint32_t tol = NVMTL_G1_SHADOW_DIFF_DEFAULT_TOL;
    uint32_t max_logs = NVMTL_G1_SHADOW_DIFF_DEFAULT_MAX_LOGS;
    if (max_logs_s && max_logs_s[0] >= '0' && max_logs_s[0] <= '9') {
        char *end = NULL;
        const unsigned long long v = strtoull(max_logs_s, &end, 10);
        if (end && end != max_logs_s && *end == '\0' && v <= (unsigned long long)NVMTL_G1_SHADOW_DIFF_MAX_LOGS_CAP) {
            max_logs = (uint32_t)v;
        }
    }
    const int enabled = nvmtl_g1_shadow_diff_parse_env(en, tol_s, &tol);

    pthread_mutex_lock(&g_diff_lock);
    __atomic_store_n(&g_diff_tol_cached, tol, __ATOMIC_RELEASE);
    __atomic_store_n(&g_diff_max_logs_cached, max_logs, __ATOMIC_RELEASE);
    __atomic_store_n(&nvmtl_g1_shadow_diff_state_cached, enabled ? 1 : 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_diff_lock);
    return enabled;
}

void nvmtl_g1_shadow_diff_reset_cache(void)
{
    pthread_mutex_lock(&g_diff_lock);
    __atomic_store_n(&g_diff_tol_cached, NVMTL_G1_SHADOW_DIFF_DEFAULT_TOL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_diff_max_logs_cached, NVMTL_G1_SHADOW_DIFF_DEFAULT_MAX_LOGS, __ATOMIC_RELEASE);
    __atomic_store_n(&nvmtl_g1_shadow_diff_state_cached, -1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_diff_lock);
}

uint32_t nvmtl_g1_shadow_diff_tolerance(void)
{
    if (__atomic_load_n(&nvmtl_g1_shadow_diff_state_cached, __ATOMIC_ACQUIRE) < 0)
        (void)nvmtl_g1_shadow_diff_init_from_env();
    return __atomic_load_n(&g_diff_tol_cached, __ATOMIC_ACQUIRE);
}

/* ---- Pure Pixel Comparison Core --------------------------------------------------------------------------------- */

static int g1_diff_validate_image(const nvmtl_g1_shadow_diff_image *img)
{
    if (!img || !img->pixels) return 0;
    if (img->width == 0u || img->height == 0u) return 0;
    if (img->format != NVMTL_G1_DIFF_FMT_RGBA8 && img->format != NVMTL_G1_DIFF_FMT_BGRA8) return 0;
    const uint64_t row_bytes = (uint64_t)img->width * 4ull;
    if ((uint64_t)img->row_pitch < row_bytes) return 0;
    if ((uint64_t)(img->height - 1u) > UINT64_MAX / (uint64_t)img->row_pitch) return 0;
    const uint64_t last_row_off = (uint64_t)(img->height - 1u) * (uint64_t)img->row_pitch;
    if (last_row_off > UINT64_MAX - row_bytes) return 0;
    const uint64_t required_bytes = last_row_off + row_bytes;
    if ((uint64_t)img->buf_bytes < required_bytes) return 0;
    return 1;
}

static inline void g1_diff_read_rgba(const uint8_t *p, nvmtl_g1_shadow_diff_fmt fmt, uint8_t out[4])
{
    if (fmt == NVMTL_G1_DIFF_FMT_BGRA8) {
        out[0] = p[2]; /* R */
        out[1] = p[1]; /* G */
        out[2] = p[0]; /* B */
        out[3] = p[3]; /* A */
    } else {
        out[0] = p[0]; /* R */
        out[1] = p[1]; /* G */
        out[2] = p[2]; /* B */
        out[3] = p[3]; /* A */
    }
}

static inline uint8_t g1_diff_abs_u8(uint8_t a, uint8_t b)
{
    return (a >= b) ? (uint8_t)(a - b) : (uint8_t)(b - a);
}

int nvmtl_g1_shadow_diff_compare(const nvmtl_g1_shadow_diff_image *native_img,
                                 const nvmtl_g1_shadow_diff_image *ref_img,
                                 const nvmtl_g1_shadow_diff_rect *roi,
                                 uint32_t tolerance,
                                 nvmtl_g1_shadow_diff_result *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof *out);

    if (!g1_diff_validate_image(native_img) || !g1_diff_validate_image(ref_img)) return -1;
    if (native_img->width != ref_img->width || native_img->height != ref_img->height) return -1;
    if (tolerance > NVMTL_G1_SHADOW_DIFF_MAX_TOL) return -1;

    const uint32_t w = native_img->width;
    const uint32_t h = native_img->height;

    uint64_t x0 = roi ? (uint64_t)roi->x : 0ull;
    uint64_t y0 = roi ? (uint64_t)roi->y : 0ull;
    uint64_t x1 = roi ? ((uint64_t)roi->x + (uint64_t)roi->width) : (uint64_t)w;
    uint64_t y1 = roi ? ((uint64_t)roi->y + (uint64_t)roi->height) : (uint64_t)h;

    if (x0 > (uint64_t)w) x0 = (uint64_t)w;
    if (y0 > (uint64_t)h) y0 = (uint64_t)h;
    if (x1 > (uint64_t)w) x1 = (uint64_t)w;
    if (y1 > (uint64_t)h) y1 = (uint64_t)h;
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;

    out->valid = 1;
    out->tolerance = tolerance;
    out->roi.x = (uint32_t)x0;
    out->roi.y = (uint32_t)y0;
    out->roi.width = (uint32_t)(x1 - x0);
    out->roi.height = (uint32_t)(y1 - y0);

    uint64_t total = 0ull;
    uint64_t exact = 0ull;
    uint64_t within = 0ull;
    uint64_t mism = 0ull;
    uint8_t ch_max[4] = { 0u, 0u, 0u, 0u };
    uint8_t overall_max = 0u;

    int has_bbox = 0;
    uint32_t min_x = UINT32_MAX, min_y = UINT32_MAX, max_x = 0u, max_y = 0u;
    uint32_t n_samples = 0u;

    for (uint32_t y = (uint32_t)y0; y < (uint32_t)y1; y++) {
        const uint8_t *nrow = native_img->pixels + (size_t)y * (size_t)native_img->row_pitch;
        const uint8_t *rrow = ref_img->pixels + (size_t)y * (size_t)ref_img->row_pitch;
        for (uint32_t x = (uint32_t)x0; x < (uint32_t)x1; x++) {
            uint8_t n_rgba[4], r_rgba[4], d_rgba[4];
            g1_diff_read_rgba(nrow + (size_t)x * 4u, native_img->format, n_rgba);
            g1_diff_read_rgba(rrow + (size_t)x * 4u, ref_img->format, r_rgba);

            uint8_t px_max = 0u;
            for (int c = 0; c < 4; c++) {
                d_rgba[c] = g1_diff_abs_u8(n_rgba[c], r_rgba[c]);
                if (d_rgba[c] > ch_max[c]) ch_max[c] = d_rgba[c];
                if (d_rgba[c] > px_max) px_max = d_rgba[c];
            }
            if (px_max > overall_max) overall_max = px_max;

            total++;
            if (px_max == 0u) {
                exact++;
                within++;
            } else if ((uint32_t)px_max <= tolerance) {
                within++;
            } else {
                mism++;
                if (!has_bbox) {
                    has_bbox = 1;
                    min_x = max_x = x;
                    min_y = max_y = y;
                } else {
                    if (x < min_x) min_x = x;
                    if (y < min_y) min_y = y;
                    if (x > max_x) max_x = x;
                    if (y > max_y) max_y = y;
                }
                if (n_samples < NVMTL_G1_SHADOW_DIFF_MAX_SAMPLES) {
                    nvmtl_g1_shadow_diff_sample *s = &out->samples[n_samples++];
                    s->x = x;
                    s->y = y;
                    memcpy(s->native_rgba, n_rgba, 4u);
                    memcpy(s->ref_rgba, r_rgba, 4u);
                    memcpy(s->delta_rgba, d_rgba, 4u);
                }
            }
        }
    }

    out->total_pixels = total;
    out->exact_pixels = exact;
    out->within_tol_pixels = within;
    out->mismatched_pixels = mism;
    memcpy(out->channel_max_delta, ch_max, 4u);
    out->max_delta = overall_max;
    out->exact_match = (overall_max == 0u) ? 1 : 0;
    out->within_tolerance = ((uint32_t)overall_max <= tolerance) ? 1 : 0;
    out->has_mismatch_bbox = has_bbox;
    if (has_bbox) {
        out->bbox_min_x = min_x;
        out->bbox_min_y = min_y;
        out->bbox_max_x = max_x;
        out->bbox_max_y = max_y;
    }
    out->sample_count = n_samples;
    return 0;
}

int nvmtl_g1_shadow_diff_compare_if_enabled(const nvmtl_g1_shadow_diff_image *native_img,
                                            const nvmtl_g1_shadow_diff_image *ref_img,
                                            const nvmtl_g1_shadow_diff_rect *roi,
                                            nvmtl_g1_shadow_diff_result *out)
{
    if (!nvmtl_g1_shadow_diff_enabled()) {
        if (out) memset(out, 0, sizeof *out);
        return 0;
    }
    const uint32_t tol = nvmtl_g1_shadow_diff_tolerance();
    nvmtl_g1_shadow_diff_result local;
    nvmtl_g1_shadow_diff_result *dst = out ? out : &local;
    if (nvmtl_g1_shadow_diff_compare(native_img, ref_img, roi, tol, dst) != 0)
        return -1;
    nvmtl_g1_shadow_diff_record_result(dst);
    return 1;
}

/* ---- Telemetry & Sanitized Formatters --------------------------------------------------------------------------- */

void nvmtl_g1_shadow_diff_stats_reset(void)
{
    pthread_mutex_lock(&g_diff_lock);
    g_diff_passes_compared = 0ull;
    g_diff_passes_exact = 0ull;
    g_diff_passes_within_tol = 0ull;
    g_diff_passes_mismatched = 0ull;
    g_diff_passes_skipped = 0ull;
    memset(g_diff_skip_hist, 0, sizeof g_diff_skip_hist);
    g_diff_worst_max_delta = 0u;
    g_diff_logs_emitted = 0u;
    pthread_mutex_unlock(&g_diff_lock);
}

void nvmtl_g1_shadow_diff_stats_get(nvmtl_g1_shadow_diff_stats *out)
{
    if (!out) return;
    pthread_mutex_lock(&g_diff_lock);
    out->passes_compared = g_diff_passes_compared;
    out->passes_exact = g_diff_passes_exact;
    out->passes_within_tol = g_diff_passes_within_tol;
    out->passes_mismatched = g_diff_passes_mismatched;
    out->passes_skipped = g_diff_passes_skipped;
    memcpy(out->skip_reason_hist, g_diff_skip_hist, sizeof out->skip_reason_hist);
    out->worst_max_delta = g_diff_worst_max_delta;
    pthread_mutex_unlock(&g_diff_lock);
}

void nvmtl_g1_shadow_diff_record_skip(nvmtl_g1_shadow_diff_skip_reason reason)
{
    const uint32_t idx = ((unsigned)reason < (unsigned)NVMTL_G1_DIFF_SKIP_REASON_COUNT)
                             ? (uint32_t)reason
                             : (uint32_t)NVMTL_G1_DIFF_SKIP_NONE;
    pthread_mutex_lock(&g_diff_lock);
    g_diff_passes_skipped++;
    g_diff_skip_hist[idx]++;
    pthread_mutex_unlock(&g_diff_lock);
}

const char *nvmtl_g1_shadow_diff_skip_reason_name(nvmtl_g1_shadow_diff_skip_reason reason)
{
    switch (reason) {
    case NVMTL_G1_DIFF_SKIP_NONE:               return "none";
    case NVMTL_G1_DIFF_SKIP_DISABLED:           return "disabled";
    case NVMTL_G1_DIFF_SKIP_UNSUPPORTED_FMT:    return "unsupported_fmt";
    case NVMTL_G1_DIFF_SKIP_NO_TARGET_GEOM:     return "no_target_geom";
    case NVMTL_G1_DIFF_SKIP_ALLOC_FAILED:       return "alloc_failed";
    case NVMTL_G1_DIFF_SKIP_NATIVE_SUBMIT_FAIL: return "native_submit_fail";
    case NVMTL_G1_DIFF_SKIP_NATIVE_WAIT_FAIL:   return "native_wait_fail";
    case NVMTL_G1_DIFF_SKIP_REF_READBACK_FAIL:  return "ref_readback_fail";
    case NVMTL_G1_DIFF_SKIP_COMPARE_INVALID:    return "compare_invalid";
    case NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED: return "multipass_unsupported";
    default:                                    return "unknown";
    }
}

/* Wave 18C (Item 273): static skip-reason string used for the NVMTL_RENDER_G2_LOG=1 mp-refuse line.
 * Names the exact skip enum so a shadow-diff refusal that never reached multipass encode still reports a
 * non-empty, truthful reason (mp_mask=0x0 g2_mask=0x0). Never returns NULL or "". */
const char *nvmtl_g1_shadow_diff_skip_reason_str(uint32_t skip_code)
{
    switch (skip_code) {
    case (uint32_t)NVMTL_G1_DIFF_SKIP_DISABLED:
        return "shadow-diff disabled (NVMTL_G1_DIFF_SKIP_DISABLED)";
    case (uint32_t)NVMTL_G1_DIFF_SKIP_UNSUPPORTED_FMT:
        return "shadow-diff unsupported color0 format (NVMTL_G1_DIFF_SKIP_UNSUPPORTED_FMT)";
    case (uint32_t)NVMTL_G1_DIFF_SKIP_NO_TARGET_GEOM:
        return "shadow-diff target geometry unavailable (NVMTL_G1_DIFF_SKIP_NO_TARGET_GEOM)";
    case (uint32_t)NVMTL_G1_DIFF_SKIP_ALLOC_FAILED:
        return "shadow-diff shadow BO allocation failed (NVMTL_G1_DIFF_SKIP_ALLOC_FAILED)";
    case (uint32_t)NVMTL_G1_DIFF_SKIP_NATIVE_SUBMIT_FAIL:
        return "shadow-diff native submit failed (NVMTL_G1_DIFF_SKIP_NATIVE_SUBMIT_FAIL)";
    case (uint32_t)NVMTL_G1_DIFF_SKIP_NATIVE_WAIT_FAIL:
        return "shadow-diff native wait failed (NVMTL_G1_DIFF_SKIP_NATIVE_WAIT_FAIL)";
    case (uint32_t)NVMTL_G1_DIFF_SKIP_REF_READBACK_FAIL:
        return "shadow-diff RADV reference readback failed (NVMTL_G1_DIFF_SKIP_REF_READBACK_FAIL)";
    case (uint32_t)NVMTL_G1_DIFF_SKIP_COMPARE_INVALID:
        return "shadow-diff comparison invalid (NVMTL_G1_DIFF_SKIP_COMPARE_INVALID)";
    case (uint32_t)NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED:
        return "shadow-diff skips same-CB multi-pass sequences (NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED)";
    case (uint32_t)NVMTL_G1_DIFF_SKIP_NONE:
    default:
        return "shadow-diff skipped (NVMTL_G1_DIFF_SKIP_NONE)";
    }
}

void nvmtl_g1_shadow_diff_set_log_sink(nvmtl_g1_shadow_diff_log_sink_fn fn, void *user)
{
    pthread_mutex_lock(&g_diff_lock);
    g_diff_log_sink = fn;
    g_diff_log_sink_user = user;
    pthread_mutex_unlock(&g_diff_lock);
}

void nvmtl_g1_shadow_diff_set_max_logs(uint32_t max_logs)
{
    if (max_logs > NVMTL_G1_SHADOW_DIFF_MAX_LOGS_CAP)
        max_logs = NVMTL_G1_SHADOW_DIFF_MAX_LOGS_CAP;
    pthread_mutex_lock(&g_diff_lock);
    __atomic_store_n(&g_diff_max_logs_cached, max_logs, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_diff_lock);
}

uint32_t nvmtl_g1_shadow_diff_max_logs(void)
{
    if (__atomic_load_n(&nvmtl_g1_shadow_diff_state_cached, __ATOMIC_ACQUIRE) < 0)
        (void)nvmtl_g1_shadow_diff_init_from_env();
    return __atomic_load_n(&g_diff_max_logs_cached, __ATOMIC_ACQUIRE);
}

static void g1_diff_emit_log(const char *line)
{
    if (!line || !line[0]) return;
    nvmtl_g1_shadow_diff_log_sink_fn fn = NULL;
    void *user = NULL;
    int use_default = 0;
    pthread_mutex_lock(&g_diff_lock);
    const uint32_t cap = __atomic_load_n(&g_diff_max_logs_cached, __ATOMIC_ACQUIRE);
    if (g_diff_logs_emitted < cap) {
        g_diff_logs_emitted++;
        fn = g_diff_log_sink;
        user = g_diff_log_sink_user;
        /* No sink registered (standalone probe / offline test): emit to stderr so the structured line is
         * observable. The plugin installs its nvlog sink, which takes precedence. */
        if (!fn) use_default = 1;
    }
    pthread_mutex_unlock(&g_diff_lock);
    if (fn) {
        fn(line, user);
    } else if (use_default) {
        fprintf(stderr, "%s\n", line);
        fflush(stderr);
    }
}

void nvmtl_g1_shadow_diff_record_result(const nvmtl_g1_shadow_diff_result *res)
{
    if (!res || !res->valid) return;
    pthread_mutex_lock(&g_diff_lock);
    g_diff_passes_compared++;
    if (res->exact_match) g_diff_passes_exact++;
    if (res->within_tolerance) g_diff_passes_within_tol++;
    else g_diff_passes_mismatched++;
    if ((uint32_t)res->max_delta > g_diff_worst_max_delta)
        g_diff_worst_max_delta = (uint32_t)res->max_delta;
    pthread_mutex_unlock(&g_diff_lock);
}

static size_t g1_diff_append(char *buf, size_t cap, size_t off, const char *fmt, ...)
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

size_t nvmtl_g1_shadow_diff_format_stats(const nvmtl_g1_shadow_diff_stats *st,
                                         char *buf, size_t buf_len)
{
    if (!buf || buf_len == 0u) return 0u;
    buf[0] = '\0';
    if (!st) return 0u;
    return g1_diff_append(buf, buf_len, 0u,
                          "passes_compared=%llu passes_exact=%llu passes_within_tol=%llu "
                          "passes_mismatched=%llu passes_skipped=%llu worst_max_delta=%u",
                          (unsigned long long)st->passes_compared,
                          (unsigned long long)st->passes_exact,
                          (unsigned long long)st->passes_within_tol,
                          (unsigned long long)st->passes_mismatched,
                          (unsigned long long)st->passes_skipped,
                          st->worst_max_delta);
}

size_t nvmtl_g1_shadow_diff_format_result(const nvmtl_g1_shadow_diff_result *res,
                                          char *buf, size_t buf_len)
{
    if (!buf || buf_len == 0u) return 0u;
    buf[0] = '\0';
    if (!res || !res->valid) return g1_diff_append(buf, buf_len, 0u, "status=invalid");
    size_t off = 0u;
    off = g1_diff_append(buf, buf_len, off,
                         "status=%s roi=%u,%u+%ux%u pixels=%llu exact=%llu within_tol=%llu "
                         "mismatched=%llu tol=%u max_delta=%u ch_delta=%u,%u,%u,%u",
                         res->exact_match ? "exact" : (res->within_tolerance ? "within_tol" : "mismatch"),
                         res->roi.x, res->roi.y, res->roi.width, res->roi.height,
                         (unsigned long long)res->total_pixels,
                         (unsigned long long)res->exact_pixels,
                         (unsigned long long)res->within_tol_pixels,
                         (unsigned long long)res->mismatched_pixels,
                         res->tolerance, (unsigned)res->max_delta,
                         (unsigned)res->channel_max_delta[0],
                         (unsigned)res->channel_max_delta[1],
                         (unsigned)res->channel_max_delta[2],
                         (unsigned)res->channel_max_delta[3]);
    if (res->has_mismatch_bbox) {
        off = g1_diff_append(buf, buf_len, off, " bbox=%u,%u..%u,%u samples=%u",
                             res->bbox_min_x, res->bbox_min_y, res->bbox_max_x, res->bbox_max_y,
                             res->sample_count);
        if (res->sample_count > 0u) {
            const nvmtl_g1_shadow_diff_sample *s0 = &res->samples[0];
            off = g1_diff_append(buf, buf_len, off,
                                 " first=(%u,%u) nat=%u,%u,%u,%u ref=%u,%u,%u,%u",
                                 s0->x, s0->y,
                                 (unsigned)s0->native_rgba[0], (unsigned)s0->native_rgba[1],
                                 (unsigned)s0->native_rgba[2], (unsigned)s0->native_rgba[3],
                                 (unsigned)s0->ref_rgba[0], (unsigned)s0->ref_rgba[1],
                                 (unsigned)s0->ref_rgba[2], (unsigned)s0->ref_rgba[3]);
        }
    }
    return off;
}

size_t nvmtl_g1_shadow_diff_format_live_line(nvmtl_g1_shadow_diff_backend backend,
                                             const nvmtl_g1_shadow_diff_result *res,
                                             char *buf, size_t buf_len)
{
    if (!buf || buf_len == 0u) return 0u;
    buf[0] = '\0';
    const char *tag = (backend == NVMTL_G1_DIFF_BACKEND_G2) ? "g2" : "g1";
    char summary[320];
    nvmtl_g1_shadow_diff_format_result(res, summary, sizeof summary);
    const int n = snprintf(buf, buf_len, "shadow-diff[%s]: %s", tag, summary);
    if (n < 0) { buf[0] = '\0'; return 0u; }
    if ((size_t)n >= buf_len) { buf[buf_len - 1u] = '\0'; return buf_len - 1u; }
    return (size_t)n;
}

int nvmtl_g1_shadow_diff_fmt_from_g1(uint32_t g1_fmt, nvmtl_g1_shadow_diff_fmt *out)
{
    if (!out) return -1;
    switch (g1_fmt) {
    case 1u: /* NVMTL_G1_FMT_BGRA8_UNORM */
    case 2u: /* NVMTL_G1_FMT_BGRA8_SRGB */
        *out = NVMTL_G1_DIFF_FMT_BGRA8;
        return 0;
    case 3u: /* NVMTL_G1_FMT_RGBA8_UNORM */
    case 4u: /* NVMTL_G1_FMT_RGBA8_SRGB */
        *out = NVMTL_G1_DIFF_FMT_RGBA8;
        return 0;
    default:
        return -1;
    }
}

int nvmtl_g1_shadow_diff_fmt_from_mtl(uint32_t mtl_fmt, nvmtl_g1_shadow_diff_fmt *out)
{
    if (!out) return -1;
    switch (mtl_fmt) {
    case 70u: /* MTLPixelFormatRGBA8Unorm */
    case 71u: /* MTLPixelFormatRGBA8Unorm_sRGB */
        *out = NVMTL_G1_DIFF_FMT_RGBA8;
        return 0;
    case 80u: /* MTLPixelFormatBGRA8Unorm */
    case 81u: /* MTLPixelFormatBGRA8Unorm_sRGB */
        *out = NVMTL_G1_DIFF_FMT_BGRA8;
        return 0;
    default:
        return -1;
    }
}

int nvmtl_g1_shadow_diff_run_live(const nvmtl_g1_shadow_diff_live_ops *ops,
                                  nvmtl_g1_shadow_diff_backend backend,
                                  nvmtl_g1_shadow_diff_result *out_res,
                                  nvmtl_g1_shadow_diff_skip_reason *out_skip)
{
    if (out_res) memset(out_res, 0, sizeof *out_res);
    if (out_skip) *out_skip = NVMTL_G1_DIFF_SKIP_NONE;

    if (!nvmtl_g1_shadow_diff_enabled()) {
        if (ops && ops->cleanup) ops->cleanup(ops->ctx);
        if (out_skip) *out_skip = NVMTL_G1_DIFF_SKIP_DISABLED;
        return 0;
    }

    const char *tag = (backend == NVMTL_G1_DIFF_BACKEND_G2) ? "g2" : "g1";
    if (!ops || !ops->wait_native || !ops->readback_pair) {
        nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_COMPARE_INVALID);
        if (out_skip) *out_skip = NVMTL_G1_DIFF_SKIP_COMPARE_INVALID;
        if (ops && ops->cleanup) ops->cleanup(ops->ctx);
        return -1;
    }

    if (ops->wait_native(ops->ctx) != 0) {
        nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_NATIVE_WAIT_FAIL);
        if (out_skip) *out_skip = NVMTL_G1_DIFF_SKIP_NATIVE_WAIT_FAIL;
        char line[192];
        snprintf(line, sizeof line, "shadow-diff[%s]: skipped reason=%s",
                 tag, nvmtl_g1_shadow_diff_skip_reason_name(NVMTL_G1_DIFF_SKIP_NATIVE_WAIT_FAIL));
        g1_diff_emit_log(line);
        if (ops->cleanup) ops->cleanup(ops->ctx);
        return -1;
    }

    nvmtl_g1_shadow_diff_live_input io;
    memset(&io, 0, sizeof io);
    io.backend = backend;
    if (ops->readback_pair(ops->ctx, &io) != 0 || !io.native_pixels || !io.ref_pixels) {
        nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_REF_READBACK_FAIL);
        if (out_skip) *out_skip = NVMTL_G1_DIFF_SKIP_REF_READBACK_FAIL;
        char line[192];
        snprintf(line, sizeof line, "shadow-diff[%s]: skipped reason=%s",
                 tag, nvmtl_g1_shadow_diff_skip_reason_name(NVMTL_G1_DIFF_SKIP_REF_READBACK_FAIL));
        g1_diff_emit_log(line);
        if (ops->cleanup) ops->cleanup(ops->ctx);
        return -1;
    }

    nvmtl_g1_shadow_diff_image nat_img;
    nat_img.pixels = io.native_pixels;
    nat_img.width = io.width;
    nat_img.height = io.height;
    nat_img.row_pitch = io.row_pitch;
    nat_img.buf_bytes = io.buf_bytes;
    nat_img.format = io.format;

    nvmtl_g1_shadow_diff_image ref_img;
    ref_img.pixels = io.ref_pixels;
    ref_img.width = io.width;
    ref_img.height = io.height;
    ref_img.row_pitch = io.ref_row_pitch ? io.ref_row_pitch : io.row_pitch;
    ref_img.buf_bytes = io.ref_buf_bytes ? io.ref_buf_bytes : io.buf_bytes;
    ref_img.format = io.ref_format;

    nvmtl_g1_shadow_diff_result local_res;
    nvmtl_g1_shadow_diff_result *dst = out_res ? out_res : &local_res;
    const int rc = nvmtl_g1_shadow_diff_compare_if_enabled(
        &nat_img, &ref_img, io.has_roi ? &io.roi : NULL, dst);
    if (ops->cleanup) ops->cleanup(ops->ctx);

    if (rc != 1) {
        nvmtl_g1_shadow_diff_record_skip(NVMTL_G1_DIFF_SKIP_COMPARE_INVALID);
        if (out_skip) *out_skip = NVMTL_G1_DIFF_SKIP_COMPARE_INVALID;
        char line[192];
        snprintf(line, sizeof line, "shadow-diff[%s]: skipped reason=%s",
                 tag, nvmtl_g1_shadow_diff_skip_reason_name(NVMTL_G1_DIFF_SKIP_COMPARE_INVALID));
        g1_diff_emit_log(line);
        return -1;
    }

    char line[384];
    nvmtl_g1_shadow_diff_format_live_line(backend, dst, line, sizeof line);
    g1_diff_emit_log(line);
    return 1;
}
