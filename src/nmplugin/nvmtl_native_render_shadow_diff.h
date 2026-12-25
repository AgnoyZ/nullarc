/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_render_shadow_diff.h - Native Render G1 (Item 173 / P5-2):
 * Opt-In Offscreen Shadow Pixel Diff Framework (Native G1 vs RADV reference).
 *
 * Pure C11, ZERO Objective-C, ZERO Vulkan, ZERO Mesa runtime, ZERO IOKit calls.
 * Compiles standalone under -std=c11 -Wall -Wextra -Werror with ASan+UBSan.
 *
 * STRICT DEFAULT-OFF CONTRACT:
 *   Shadow pixel diff is DISABLED by default (NVMTL_RENDER_SHADOW_DIFF unset or != "1").
 *   When disabled, nvmtl_g1_shadow_diff_enabled() resolves in a single acquire atomic load
 *   with zero extra GPU work and zero CPU pixel-comparison overhead.
 */
#ifndef NVMTL_NATIVE_RENDER_SHADOW_DIFF_H
#define NVMTL_NATIVE_RENDER_SHADOW_DIFF_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Environment Variable Names & Defaults ---------------------------------------------------------------------- */

#define NVMTL_G1_ENV_SHADOW_DIFF          "NVMTL_RENDER_SHADOW_DIFF"
#define NVMTL_G1_ENV_SHADOW_DIFF_TOL      "NVMTL_RENDER_SHADOW_DIFF_TOL"
#define NVMTL_G1_ENV_SHADOW_DIFF_MAX_LOGS "NVMTL_RENDER_SHADOW_DIFF_MAX_LOGS"

#define NVMTL_G1_SHADOW_DIFF_DEFAULT_TOL      1u   /* default max_delta <= 1 passes tolerance */
#define NVMTL_G1_SHADOW_DIFF_MAX_TOL          255u
#define NVMTL_G1_SHADOW_DIFF_MAX_SAMPLES      16u  /* bounded first-N sanitized mismatch coordinates */
#define NVMTL_G1_SHADOW_DIFF_DEFAULT_MAX_LOGS 32u  /* bounded diagnostic log lines per process */
#define NVMTL_G1_SHADOW_DIFF_MAX_LOGS_CAP     4096u

/* ---- Pixel Format & Descriptor Types ---------------------------------------------------------------------------- */

typedef enum {
    NVMTL_G1_DIFF_FMT_RGBA8 = 0, /* 4 bytes/pixel: R, G, B, A */
    NVMTL_G1_DIFF_FMT_BGRA8 = 1, /* 4 bytes/pixel: B, G, R, A */
} nvmtl_g1_shadow_diff_fmt;

typedef struct {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} nvmtl_g1_shadow_diff_rect;

typedef struct {
    const uint8_t *pixels;
    uint32_t       width;       /* image width in pixels (> 0) */
    uint32_t       height;      /* image height in pixels (> 0) */
    uint32_t       row_pitch;   /* bytes per row (>= width * 4; supports padded pitches e.g. 44800B) */
    size_t         buf_bytes;   /* backing allocation size in bytes (validated against (height-1)*row_pitch + width*4) */
    nvmtl_g1_shadow_diff_fmt format;
} nvmtl_g1_shadow_diff_image;

typedef struct {
    uint32_t x;
    uint32_t y;
    uint8_t  native_rgba[4]; /* canonical R,G,B,A channel order */
    uint8_t  ref_rgba[4];    /* canonical R,G,B,A channel order */
    uint8_t  delta_rgba[4];  /* |native - ref| per R,G,B,A channel */
} nvmtl_g1_shadow_diff_sample;

typedef struct {
    int      valid;             /* 1 when comparison succeeded cleanly; 0 on invalid arguments */
    int      exact_match;       /* 1 iff max_delta == 0 across all compared pixels */
    int      within_tolerance;  /* 1 iff max_delta <= tolerance across all compared pixels */
    uint32_t tolerance;         /* effective per-channel max_delta threshold used */

    /* Effective clamped ROI that was compared. */
    nvmtl_g1_shadow_diff_rect roi;

    uint64_t total_pixels;      /* total pixels evaluated in ROI */
    uint64_t exact_pixels;      /* pixels where all 4 channels matched identically */
    uint64_t within_tol_pixels; /* pixels where max(dr,dg,db,da) <= tolerance */
    uint64_t mismatched_pixels; /* pixels where max(dr,dg,db,da) > tolerance */

    uint8_t  channel_max_delta[4]; /* per-channel max |native - ref| in canonical R,G,B,A order */
    uint8_t  max_delta;            /* max over all 4 channels and all compared pixels */

    /* Bounding box of pixels exceeding tolerance (valid iff has_mismatch_bbox == 1). */
    int      has_mismatch_bbox;
    uint32_t bbox_min_x;
    uint32_t bbox_min_y;
    uint32_t bbox_max_x; /* inclusive */
    uint32_t bbox_max_y; /* inclusive */

    /* Bounded first-N mismatch coordinates exceeding tolerance (sanitized; no pointers/PII). */
    uint32_t                    sample_count;
    nvmtl_g1_shadow_diff_sample samples[NVMTL_G1_SHADOW_DIFF_MAX_SAMPLES];
} nvmtl_g1_shadow_diff_result;

typedef enum {
    NVMTL_G1_DIFF_SKIP_NONE               = 0,
    NVMTL_G1_DIFF_SKIP_DISABLED           = 1,
    NVMTL_G1_DIFF_SKIP_UNSUPPORTED_FMT    = 2,
    NVMTL_G1_DIFF_SKIP_NO_TARGET_GEOM     = 3,
    NVMTL_G1_DIFF_SKIP_ALLOC_FAILED       = 4,
    NVMTL_G1_DIFF_SKIP_NATIVE_SUBMIT_FAIL = 5,
    NVMTL_G1_DIFF_SKIP_NATIVE_WAIT_FAIL   = 6,
    NVMTL_G1_DIFF_SKIP_REF_READBACK_FAIL  = 7,
    NVMTL_G1_DIFF_SKIP_COMPARE_INVALID    = 8,
    /* Wave 15 W15-NM1: same-CB multi-pass sequence under NVMTL_RENDER_SHADOW_DIFF=1.
     * Shadow-diff isolates only the final color0 onto a shadow BO; native intermediate RTT passes would
     * still write the RADV-authoritative intermediate VMID-B VAs, so the whole CB fails closed to RADV. */
    NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED = 9,
    NVMTL_G1_DIFF_SKIP_REASON_COUNT       = 10,
} nvmtl_g1_shadow_diff_skip_reason;

typedef struct {
    uint64_t passes_compared;
    uint64_t passes_exact;
    uint64_t passes_within_tol;
    uint64_t passes_mismatched;
    uint64_t passes_skipped;
    uint64_t skip_reason_hist[NVMTL_G1_DIFF_SKIP_REASON_COUNT];
    uint32_t worst_max_delta;
} nvmtl_g1_shadow_diff_stats;

/* ---- Opt-In Gate & Fast Path (Default OFF = Zero Overhead) ------------------------------------------------------ */

/* -1 uninitialized, 0 disabled (default), 1 opt-in shadow pixel diff enabled. */
extern int nvmtl_g1_shadow_diff_state_cached;

int nvmtl_g1_shadow_diff_init_from_env(void);
void nvmtl_g1_shadow_diff_reset_cache(void);

/* Explicit configuration helper (for offline tests / deterministic tooling; no getenv). */
void nvmtl_g1_shadow_diff_configure(const char *enable_env, const char *tol_env, int reset_stats);

/* Pure env parser (no global state mutation). Returns 1 if enabled, 0 if disabled. */
int nvmtl_g1_shadow_diff_parse_env(const char *enable_env, const char *tol_env, uint32_t *tol_out);

/* Active tolerance threshold (0..255, defaults to NVMTL_G1_SHADOW_DIFF_DEFAULT_TOL). */
uint32_t nvmtl_g1_shadow_diff_tolerance(void);

static inline int nvmtl_g1_shadow_diff_enabled(void)
{
    const int st = __atomic_load_n(&nvmtl_g1_shadow_diff_state_cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(st >= 0, 1)) return st;
    return nvmtl_g1_shadow_diff_init_from_env();
}

/* ---- Pure Pixel Comparison API ---------------------------------------------------------------------------------- */

/* Compare two RGBA8/BGRA8 offscreen pixel buffers (native_img vs ref_img) unconditionally.
 * Supports arbitrary padded row pitches (e.g. 44800B), mixed RGBA8 vs BGRA8 canonicalization,
 * optional ROI/scissor rect (NULL compares full image; out-of-bounds ROI is clamped cleanly),
 * and configurable per-channel tolerance (0..255). Does NOT mutate global telemetry counters.
 * Returns 0 on valid comparison (check out->within_tolerance / out->exact_match), -1 on invalid args. */
int nvmtl_g1_shadow_diff_compare(const nvmtl_g1_shadow_diff_image *native_img,
                                 const nvmtl_g1_shadow_diff_image *ref_img,
                                 const nvmtl_g1_shadow_diff_rect *roi,
                                 uint32_t tolerance,
                                 nvmtl_g1_shadow_diff_result *out);

/* Opt-in runtime entry point: returns 0 immediately (zero work, zero telemetry change) when
 * NVMTL_RENDER_SHADOW_DIFF != 1. When enabled, runs nvmtl_g1_shadow_diff_compare() using the
 * configured NVMTL_RENDER_SHADOW_DIFF_TOL and updates global telemetry counters.
 * Returns 1 if compared (check out->within_tolerance), 0 if disabled (skipped), -1 on invalid args. */
int nvmtl_g1_shadow_diff_compare_if_enabled(const nvmtl_g1_shadow_diff_image *native_img,
                                            const nvmtl_g1_shadow_diff_image *ref_img,
                                            const nvmtl_g1_shadow_diff_rect *roi,
                                            nvmtl_g1_shadow_diff_result *out);

/* ---- Telemetry Counters & Sanitized Formatter ------------------------------------------------------------------- */

void nvmtl_g1_shadow_diff_stats_reset(void);
void nvmtl_g1_shadow_diff_stats_get(nvmtl_g1_shadow_diff_stats *out);
void nvmtl_g1_shadow_diff_record_result(const nvmtl_g1_shadow_diff_result *res);

/* Format telemetry summary as "passes_compared=... passes_exact=... ..." (always NUL-terminated). */
size_t nvmtl_g1_shadow_diff_format_stats(const nvmtl_g1_shadow_diff_stats *st,
                                         char *buf, size_t buf_len);

/* Format a single comparison result as a sanitized one-line summary (no pointers or PII). */
size_t nvmtl_g1_shadow_diff_format_result(const nvmtl_g1_shadow_diff_result *res,
                                          char *buf, size_t buf_len);

/* Record a skipped/fallback shadow-diff attempt in global telemetry. */
void nvmtl_g1_shadow_diff_record_skip(nvmtl_g1_shadow_diff_skip_reason reason);
const char *nvmtl_g1_shadow_diff_skip_reason_name(nvmtl_g1_shadow_diff_skip_reason reason);

/* Wave 18C (Item 273): static human-readable skip reason naming the exact skip enum, for the
 * NVMTL_RENDER_G2_LOG=1 nvmtl-g2: mp-refuse reason= field. Always returns a non-empty static literal. */
const char *nvmtl_g1_shadow_diff_skip_reason_str(uint32_t skip_code);

/* ---- Live G1/G2 Commit-Path Shadow-Diff Coordinator (Wave 7A / P10-3a) ------------------------------------------ */

typedef void (*nvmtl_g1_shadow_diff_log_sink_fn)(const char *line, void *user);

/* Optional diagnostic log sink (receives bounded sanitized one-line diff summaries). */
void nvmtl_g1_shadow_diff_set_log_sink(nvmtl_g1_shadow_diff_log_sink_fn fn, void *user);
void nvmtl_g1_shadow_diff_set_max_logs(uint32_t max_logs);
uint32_t nvmtl_g1_shadow_diff_max_logs(void);

typedef enum {
    NVMTL_G1_DIFF_BACKEND_G1 = 0,
    NVMTL_G1_DIFF_BACKEND_G2 = 1,
} nvmtl_g1_shadow_diff_backend;

/* Format the exact structured live line "shadow-diff[g1|g2]: <result summary>". This is the canonical
 * telemetry form used by the live coordinator, probes and tests. Always NUL-terminated; returns length. */
size_t nvmtl_g1_shadow_diff_format_live_line(nvmtl_g1_shadow_diff_backend backend,
                                             const nvmtl_g1_shadow_diff_result *res,
                                             char *buf, size_t buf_len);

typedef struct {
    nvmtl_g1_shadow_diff_backend backend;
    uint32_t                     width;
    uint32_t                     height;
    uint32_t                     row_pitch;
    size_t                       buf_bytes;
    nvmtl_g1_shadow_diff_fmt     format;
    const uint8_t               *native_pixels;
    const uint8_t               *ref_pixels;
    uint32_t                     ref_row_pitch;  /* 0 => same as row_pitch */
    size_t                       ref_buf_bytes;  /* 0 => same as buf_bytes */
    nvmtl_g1_shadow_diff_fmt     ref_format;     /* format of ref_pixels (supports mixed RGBA8/BGRA8) */
    int                          has_roi;
    nvmtl_g1_shadow_diff_rect    roi;
} nvmtl_g1_shadow_diff_live_input;

/* Live-commit coordinator callbacks: isolates native rendering onto a shadow render target while
 * preserving the authoritative RADV output, waits on native fence completion, reads back both
 * buffers, runs nvmtl_g1_shadow_diff_compare_if_enabled(), updates telemetry, and emits a bounded
 * sanitized diagnostic log line (first mismatch coordinate included on failure). */
typedef struct {
    /* Wait for native GPU submission completion; return 0 on success, nonzero on error/timeout. */
    int (*wait_native)(void *ctx);
    /* Populate native_pixels/ref_pixels (and optional ref pitch/size/format); return 0 on success. */
    int (*readback_pair)(void *ctx, nvmtl_g1_shadow_diff_live_input *io);
    /* Optional cleanup called unconditionally before coordinator returns. */
    void (*cleanup)(void *ctx);
    void *ctx;
} nvmtl_g1_shadow_diff_live_ops;

/* Execute the live shadow-diff evaluation after RADV has completed authoritatively.
 * Returns:
 *   1 if comparison ran (inspect out_res->exact_match / out_res->within_tolerance),
 *   0 if shadow-diff is disabled (zero work),
 *  -1 if skipped due to wait/readback/validation failure (records exact skip reason). */
int nvmtl_g1_shadow_diff_run_live(const nvmtl_g1_shadow_diff_live_ops *ops,
                                  nvmtl_g1_shadow_diff_backend backend,
                                  nvmtl_g1_shadow_diff_result *out_res,
                                  nvmtl_g1_shadow_diff_skip_reason *out_skip);

/* Map G1 pixel format / Metal MTLPixelFormat (70=RGBA8Unorm, 71=RGBA8Unorm_sRGB, 80=BGRA8Unorm,
 * 81=BGRA8Unorm_sRGB) to shadow-diff 8-bit format. Returns 0 on success, -1 if unsupported. */
int nvmtl_g1_shadow_diff_fmt_from_g1(uint32_t g1_fmt, nvmtl_g1_shadow_diff_fmt *out);
int nvmtl_g1_shadow_diff_fmt_from_mtl(uint32_t mtl_fmt, nvmtl_g1_shadow_diff_fmt *out);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_RENDER_SHADOW_DIFF_H */
