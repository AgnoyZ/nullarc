/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_telemetry.h - Wave 14 (W14-NM2 / Item 250) structured
 * exit-time / on-demand telemetry summary for the opt-in native stack.
 *
 * Pure C11 formatter (no driver/GPU dependencies) so the exact line format is
 * exercised offline. The driver collects the counters from the existing
 * subsystem accessors and emits one line on stderr when NVMTL_TELEMETRY_SUMMARY
 * is enabled:
 *
 *   NVMTL_TELEMETRY_SUMMARY=1     key=value single line (default when enabled)
 *   NVMTL_TELEMETRY_SUMMARY=json  single-line JSON object
 *   unset / 0 / anything else     disabled (strictly default-OFF)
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

typedef enum {
    NVMTL_TELEMETRY_MODE_OFF = 0,
    NVMTL_TELEMETRY_MODE_KV = 1,
    NVMTL_TELEMETRY_MODE_JSON = 2
} nvmtl_native_telemetry_mode;

typedef struct {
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
} nvmtl_native_telemetry_counters;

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
