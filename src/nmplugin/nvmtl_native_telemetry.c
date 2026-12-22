/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_telemetry.c - Wave 14 (W14-NM2 / Item 250) structured
 * telemetry summary formatter. Pure C11, no driver/GPU dependencies.
 */
#include "nvmtl_native_telemetry.h"

#include <stdio.h>
#include <string.h>

static void telemetry_sanitize_tag(const char *tag, char *out, size_t cap)
{
    if (!out || cap == 0u) return;
    const char *src = (tag && tag[0]) ? tag : "summary";
    size_t n = 0u;
    for (size_t i = 0u; src[i] && n + 1u < cap; i++) {
        const unsigned char c = (unsigned char)src[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-') {
            out[n++] = (char)c;
        } else {
            out[n++] = '_';
        }
    }
    out[n] = '\0';
}

static size_t telemetry_finish(char *buf, size_t cap, int n)
{
    if (n < 0) { if (cap) buf[0] = '\0'; return 0u; }
    if ((size_t)n >= cap) {
        buf[cap - 1u] = '\0';
        return cap - 1u;
    }
    return (size_t)n;
}

size_t nvmtl_native_telemetry_format_kv(const nvmtl_native_telemetry_counters *c,
                                        const char *tag, char *buf, size_t cap)
{
    if (!c || !buf || cap == 0u) return 0u;
    char t[48];
    telemetry_sanitize_tag(tag, t, sizeof t);
    const int n = snprintf(
        buf, cap,
        "%s tag=%s "
        "g2_native_draws=%llu g2_radv_fallbacks=%llu "
        "air_nir_compute_hits=%llu air_nir_graphics_hits=%llu "
        "bus_takeover_commits=%llu bus_takeover_fallbacks=%llu "
        "present_native_attempts=%llu present_native_ok=%llu "
        "present_headless_rejects=%llu present_radv_fallbacks=%llu "
        "surfshare_exports=%llu surfshare_releases=%llu "
        "surfshare_live_end=%llu surfshare_peak_live=%llu",
        NVMTL_TELEMETRY_EVENT_NAME, t,
        (unsigned long long)c->g2_native_draws,
        (unsigned long long)c->g2_radv_fallbacks,
        (unsigned long long)c->air_nir_compute_hits,
        (unsigned long long)c->air_nir_graphics_hits,
        (unsigned long long)c->bus_takeover_commits,
        (unsigned long long)c->bus_takeover_fallbacks,
        (unsigned long long)c->present_native_attempts,
        (unsigned long long)c->present_native_ok,
        (unsigned long long)c->present_headless_rejects,
        (unsigned long long)c->present_radv_fallbacks,
        (unsigned long long)c->surfshare_exports,
        (unsigned long long)c->surfshare_releases,
        (unsigned long long)c->surfshare_live_end,
        (unsigned long long)c->surfshare_peak_live);
    return telemetry_finish(buf, cap, n);
}

size_t nvmtl_native_telemetry_format_json(const nvmtl_native_telemetry_counters *c,
                                          const char *tag, char *buf, size_t cap)
{
    if (!c || !buf || cap == 0u) return 0u;
    char t[48];
    telemetry_sanitize_tag(tag, t, sizeof t);
    const int n = snprintf(
        buf, cap,
        "{\"event\":\"%s\",\"tag\":\"%s\","
        "\"g2_native_draws\":%llu,\"g2_radv_fallbacks\":%llu,"
        "\"air_nir_compute_hits\":%llu,\"air_nir_graphics_hits\":%llu,"
        "\"bus_takeover_commits\":%llu,\"bus_takeover_fallbacks\":%llu,"
        "\"present_native_attempts\":%llu,\"present_native_ok\":%llu,"
        "\"present_headless_rejects\":%llu,\"present_radv_fallbacks\":%llu,"
        "\"surfshare_exports\":%llu,\"surfshare_releases\":%llu,"
        "\"surfshare_live_end\":%llu,\"surfshare_peak_live\":%llu}",
        NVMTL_TELEMETRY_EVENT_NAME, t,
        (unsigned long long)c->g2_native_draws,
        (unsigned long long)c->g2_radv_fallbacks,
        (unsigned long long)c->air_nir_compute_hits,
        (unsigned long long)c->air_nir_graphics_hits,
        (unsigned long long)c->bus_takeover_commits,
        (unsigned long long)c->bus_takeover_fallbacks,
        (unsigned long long)c->present_native_attempts,
        (unsigned long long)c->present_native_ok,
        (unsigned long long)c->present_headless_rejects,
        (unsigned long long)c->present_radv_fallbacks,
        (unsigned long long)c->surfshare_exports,
        (unsigned long long)c->surfshare_releases,
        (unsigned long long)c->surfshare_live_end,
        (unsigned long long)c->surfshare_peak_live);
    return telemetry_finish(buf, cap, n);
}

size_t nvmtl_native_telemetry_format(nvmtl_native_telemetry_mode mode,
                                     const nvmtl_native_telemetry_counters *c,
                                     const char *tag, char *buf, size_t cap)
{
    if (buf && cap) buf[0] = '\0';
    if (mode == NVMTL_TELEMETRY_MODE_KV)
        return nvmtl_native_telemetry_format_kv(c, tag, buf, cap);
    if (mode == NVMTL_TELEMETRY_MODE_JSON)
        return nvmtl_native_telemetry_format_json(c, tag, buf, cap);
    return 0u;
}
