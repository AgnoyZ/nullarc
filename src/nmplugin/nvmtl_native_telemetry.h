/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_telemetry.h - Wave 14 (W14-NM2 / Item 250) structured
 * exit-time / on-demand telemetry summary for the opt-in native stack.
 *
 * Wave 16 (W16-NM3 / Item 266) extends the summary with real-app hit-rate
 * counters (G2 CB/pass totals, compile rejects, 13-bucket refusal histogram,
 * CB-level mixed-encoder / uncommitted-enqueue / event-overflow fallbacks,
 * multipass, blit, AIR->NIR graphics failures, auto-demotion state) and a
 * sanitized per-app identity (exact executable basename only; zero paths/PII).
 *
 * Pure C11 formatter (no driver/GPU dependencies) so the exact line format is
 * exercised offline. The driver collects the counters from the existing
 * subsystem accessors and emits one line on stderr when NVMTL_TELEMETRY_SUMMARY
 * is enabled:
 *
 *   NVMTL_TELEMETRY_SUMMARY=1     key=value single line (default when enabled)
 *   NVMTL_TELEMETRY_SUMMARY=json  single-line JSON object
 *   unset / 0 / anything else     disabled (strictly default-OFF)
 *
 * Backward compatibility: the 14 legacy counters and their KV/JSON key names
 * are emitted first, byte-for-byte unchanged. The Wave 16 keys are appended
 * and are emitted only when non-zero (and `app` only when non-empty) so a
 * fixed-size pre-Wave-16 consumer buffer still observes a complete legacy
 * line/object. `g2_pass_hit_rate_ppm` / `g2_cb_hit_rate_ppm` are integer
 * parts-per-million ratios (0 when the denominator is 0) emitted whenever the
 * corresponding attempt counter is non-zero.
 */
#ifndef NVMTL_NATIVE_TELEMETRY_H
#define NVMTL_NATIVE_TELEMETRY_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_TELEMETRY_ENV_SUMMARY "NVMTL_TELEMETRY_SUMMARY"
#define NVMTL_TELEMETRY_EVENT_NAME  "NVMTL_TELEMETRY_SUMMARY"

/* Number of G2 fail-closed refusal buckets (mask bits 0x1 .. 0x1000). */
#define NVMTL_NATIVE_TELEMETRY_G2_REASON_COUNT 13u
#define NVMTL_NATIVE_TELEMETRY_APP_MAX         64u

typedef enum {
    NVMTL_TELEMETRY_MODE_OFF = 0,
    NVMTL_TELEMETRY_MODE_KV = 1,
    NVMTL_TELEMETRY_MODE_JSON = 2
} nvmtl_native_telemetry_mode;

typedef enum {
    NVMTL_STRICT_STAGE_NONE = 0,
    NVMTL_STRICT_STAGE_DECODE = 1,
    NVMTL_STRICT_STAGE_GATEWAY = 2,
    NVMTL_STRICT_STAGE_FRONTEND = 3,
    NVMTL_STRICT_STAGE_COMPILE = 4,
    NVMTL_STRICT_STAGE_COMPUTE_CAPTURE = 5,
    NVMTL_STRICT_STAGE_RENDER_CAPTURE = 6,
    NVMTL_STRICT_STAGE_MULTIPASS = 7,
    NVMTL_STRICT_STAGE_CMDSCHED = 8,
    NVMTL_STRICT_STAGE_COUNT = 9
} nvmtl_strict_stage;

typedef struct {
    uint32_t valid;
    nvmtl_strict_stage stage;
    int32_t error_code;
    uint32_t block_id;
    uint32_t record_code;
    uint64_t bit_offset;
    uint32_t guard_reason;
    char detail_tag[48];
} nvmtl_strict_first_error;

typedef struct {
    nvmtl_strict_first_error first_error;
    uint64_t total_refusals;
    uint64_t stage_refusals[NVMTL_STRICT_STAGE_COUNT];
    uint64_t strict_pass_count;
    uint64_t silent_fallback_violations;
} nvmtl_strict_telemetry_snapshot;

const char *nvmtl_strict_stage_name(nvmtl_strict_stage stage);
void nvmtl_strict_telemetry_reset(void);
void nvmtl_strict_telemetry_note_pass(nvmtl_strict_stage stage);
void nvmtl_strict_telemetry_note_refusal(nvmtl_strict_stage stage,
                                         int32_t error_code,
                                         uint32_t block_id,
                                         uint32_t record_code,
                                         uint64_t bit_offset,
                                         uint32_t guard_reason,
                                         const char *detail_tag);
void nvmtl_strict_telemetry_note_silent_fallback_violation(nvmtl_strict_stage stage);
void nvmtl_strict_telemetry_snapshot_get(nvmtl_strict_telemetry_snapshot *out);
size_t nvmtl_strict_telemetry_format_kv(const nvmtl_strict_telemetry_snapshot *s,
                                        const char *app_or_tag, char *buf, size_t cap);
size_t nvmtl_strict_telemetry_format_json(const nvmtl_strict_telemetry_snapshot *s,
                                          const char *app_or_tag, char *buf, size_t cap);
size_t nvmtl_strict_telemetry_format(nvmtl_native_telemetry_mode mode,
                                     const nvmtl_strict_telemetry_snapshot *s,
                                     const char *app_or_tag, char *buf, size_t cap);

typedef struct {
    /* ---- Legacy Wave 14 counters (always emitted, unchanged key names) ---- */
    uint64_t g2_native_draws;
    uint64_t g2_radv_fallbacks;
    uint64_t air_nir_compute_hits;
    uint64_t air_nir_graphics_hits;
    uint64_t bus_takeover_commits;
    uint64_t bus_takeover_fallbacks;
    uint64_t present_native_attempts;
    uint64_t present_native_ok;
    uint64_t present_headless_rejects;
    uint64_t present_radv_fallbacks;
    uint64_t surfshare_exports;
    uint64_t surfshare_releases;
    uint64_t surfshare_live_end;
    uint64_t surfshare_peak_live;

    /* ---- Wave 16 W16-NM3 (Item 266) real-app telemetry ---- */
    char     app[NVMTL_NATIVE_TELEMETRY_APP_MAX]; /* sanitized exact progname, no path */
    uint64_t g2_attempts;                          /* G2 pass encode/submit attempts (runtime) */
    uint64_t g2_submits;                           /* G2 pass native submits (runtime) */
    uint64_t g2_pass_attempts;                     /* G2 pass attempts seen at commit (CB-level) */
    uint64_t g2_passes_native;                     /* G2 passes that submitted natively (CB-level) */
    uint64_t g2_cb_total;                          /* command buffers that attempted G2 */
    uint64_t g2_cb_native;                         /* command buffers with >=1 native G2 pass */
    uint64_t g2_compile_rejects;                   /* G2 VS/PS graphics compile refusals */
    /* 13-bucket refusal histogram, index i == mask bit (1 << i): 0x1..0x1000. */
    uint64_t g2_fallback_hist[NVMTL_NATIVE_TELEMETRY_G2_REASON_COUNT];
    uint64_t g2_cb_mixed_encoder_fallbacks;        /* G2 CB refused: render+blit/compute/multi-encoder */
    uint64_t g2_cb_uncommitted_enqueue_fallbacks;  /* G2 CB refused: uncommitted enqueued predecessor */
    uint64_t g2_cb_event_overflow_fallbacks;       /* G2 CB refused: >1 wait/signal event */
    uint64_t g2_coh_radv_boundaries;               /* G2-surface VMID-B planes crossing a RADV boundary */
    uint64_t g2_coh_desync_rejects;                /* native G2 commits refused fail-closed (coherency) */
    uint64_t multipass_attempts;
    uint64_t multipass_submits;
    uint64_t multipass_fallbacks;
    uint64_t multipass_passes_emitted;
    uint64_t multipass_transitions_emitted;
    uint64_t multipass_rt_to_tex_edges;
    uint64_t blit_native_ok;
    uint64_t blit_native_fallbacks;
    uint64_t blit_native_cb_submitted;
    uint64_t blit_native_bytes;
    uint64_t blit_copy_buf;
    uint64_t blit_fill_buf;
    uint64_t blit_buf_to_tex;
    uint64_t blit_tex_to_buf;
    uint64_t blit_tex_to_tex;
    uint64_t air_nir_graphics_unsupported_fallbacks;
    uint64_t air_nir_graphics_compile_failures;
    uint64_t native_fallback_forced;               /* 1 once auto-demotion latched RADV */
    uint64_t native_transport_failures;            /* native transport failures counted by resilience */
} nvmtl_native_telemetry_counters;

/* Command-buffer-level G2 counters owned by the telemetry module (lock-free atomics). */
typedef struct {
    uint64_t g2_cb_total;
    uint64_t g2_cb_native;
    uint64_t g2_pass_attempts;
    uint64_t g2_passes_native;
    uint64_t g2_cb_mixed_encoder_fallbacks;
    uint64_t g2_cb_uncommitted_enqueue_fallbacks;
    uint64_t g2_cb_event_overflow_fallbacks;
} nvmtl_native_telemetry_cb_stats;

/* CB-level fallback reason bits for nvmtl_native_telemetry_note_g2_cb_fallback(). */
#define NVMTL_TELEMETRY_CB_FB_MIXED_ENCODER        (1u << 0)
#define NVMTL_TELEMETRY_CB_FB_UNCOMMITTED_ENQUEUE  (1u << 1)
#define NVMTL_TELEMETRY_CB_FB_EVENT_OVERFLOW       (1u << 2)

void nvmtl_native_telemetry_cb_stats_reset(void);
void nvmtl_native_telemetry_cb_stats_get(nvmtl_native_telemetry_cb_stats *out);
void nvmtl_native_telemetry_note_g2_cb(int native);
void nvmtl_native_telemetry_note_g2_passes(uint64_t attempted, uint64_t native);
void nvmtl_native_telemetry_note_g2_cb_fallback(uint32_t reasons);

/* Sanitize an executable identity into `out` (basename only, [A-Za-z0-9_.-], other bytes '_').
 * Never emits a path separator or a personal path. Always NUL-terminates when cap > 0. */
void nvmtl_native_telemetry_sanitize_app(const char *progname, char *out, size_t cap);

/* Parse NVMTL_TELEMETRY_SUMMARY. Only "1"/"kv" (KV) and "json" (JSON) enable
 * output; everything else stays OFF. NULL-safe. */
static inline nvmtl_native_telemetry_mode nvmtl_native_telemetry_mode_parse(const char *env)
{
    if (!env || !env[0]) return NVMTL_TELEMETRY_MODE_OFF;
    if ((env[0] == '1' && env[1] == '\0') ||
        (env[0] == 'k' && env[1] == 'v' && env[2] == '\0'))
        return NVMTL_TELEMETRY_MODE_KV;
    if (env[0] == 'j' && env[1] == 's' && env[2] == 'o' && env[3] == 'n' && env[4] == '\0')
        return NVMTL_TELEMETRY_MODE_JSON;
    return NVMTL_TELEMETRY_MODE_OFF;
}

static inline int nvmtl_native_telemetry_enabled(const char *env)
{
    return nvmtl_native_telemetry_mode_parse(env) != NVMTL_TELEMETRY_MODE_OFF;
}

/* Format one complete single line (no trailing newline) into `buf`.
 * `tag` is sanitized to [A-Za-z0-9_-]; other characters become '_'.
 * Returns bytes written excluding NUL, or 0 on bad arguments / zero cap.
 * Always NUL-terminates when cap > 0. */
size_t nvmtl_native_telemetry_format_kv(const nvmtl_native_telemetry_counters *c,
                                        const char *tag, char *buf, size_t cap);
size_t nvmtl_native_telemetry_format_json(const nvmtl_native_telemetry_counters *c,
                                          const char *tag, char *buf, size_t cap);

/* Mode-dispatched formatter (OFF returns 0 and leaves buf empty). */
size_t nvmtl_native_telemetry_format(nvmtl_native_telemetry_mode mode,
                                     const nvmtl_native_telemetry_counters *c,
                                     const char *tag, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_NATIVE_TELEMETRY_H */
