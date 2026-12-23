/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * tests/test_wave16_nm3_telemetry.c - Wave 16 W16-NM3 (Item 266) offline telemetry formatter checks:
 *   - legacy Wave 14 KV/JSON keys and fixed-size (1024-byte) consumer compatibility,
 *   - Wave 16 per-app hit-rate, 13-bucket refusal histogram, CB-level fallback and subsystem keys,
 *   - sanitized app identity (exact basename only; zero paths/PII),
 *   - CB-level telemetry module counters.
 *
 * Strictly offline: zero driver/GPU/Metal calls.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_native_telemetry.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

static const char *const kHistKeys[13] = {
    "g2_fallback_gate_off",
    "g2_fallback_depth_unaligned_or_linear",
    "g2_fallback_unsupported_mrt",
    "g2_fallback_unsupported_format",
    "g2_fallback_unsupported_state",
    "g2_fallback_shader_compile_reject",
    "g2_fallback_invariant_reject",
    "g2_fallback_null_or_malformed",
    "g2_fallback_io_or_submit",
    "g2_fallback_unsupported_texture",
    "g2_fallback_unsupported_msaa",
    "g2_fallback_unsupported_resolve",
    "g2_fallback_unsupported_clear",
};

static void fill_legacy(nvmtl_native_telemetry_counters *c)
{
    memset(c, 0, sizeof *c);
    c->g2_native_draws = 13ull;
    c->g2_radv_fallbacks = 2ull;
    c->air_nir_compute_hits = 4ull;
    c->air_nir_graphics_hits = 7ull;
    c->bus_takeover_commits = 3ull;
    c->bus_takeover_fallbacks = 1ull;
    c->present_native_attempts = 60ull;
    c->present_native_ok = 60ull;
    c->present_headless_rejects = 2ull;
    c->present_radv_fallbacks = 2ull;
    c->surfshare_exports = 9ull;
    c->surfshare_releases = 9ull;
    c->surfshare_live_end = 0ull;
    c->surfshare_peak_live = 4ull;
}

static void fill_full(nvmtl_native_telemetry_counters *c)
{
    fill_legacy(c);
    snprintf(c->app, sizeof c->app, "Probe.App");
    c->g2_attempts = 11ull;
    c->g2_submits = 7ull;
    c->g2_pass_attempts = 4ull;
    c->g2_passes_native = 3ull;
    c->g2_cb_total = 5ull;
    c->g2_cb_native = 2ull;
    c->g2_compile_rejects = 6ull;
    for (uint32_t i = 0u; i < 13u; i++) c->g2_fallback_hist[i] = (uint64_t)(i + 1u);
    c->g2_cb_mixed_encoder_fallbacks = 17ull;
    c->g2_cb_uncommitted_enqueue_fallbacks = 18ull;
    c->g2_cb_event_overflow_fallbacks = 19ull;
    c->g2_coh_radv_boundaries = 20ull;
    c->g2_coh_desync_rejects = 21ull;
    c->multipass_attempts = 22ull;
    c->multipass_submits = 23ull;
    c->multipass_fallbacks = 24ull;
    c->multipass_passes_emitted = 25ull;
    c->multipass_transitions_emitted = 26ull;
    c->multipass_rt_to_tex_edges = 27ull;
    c->blit_native_ok = 28ull;
    c->blit_native_fallbacks = 29ull;
    c->blit_native_cb_submitted = 30ull;
    c->blit_native_bytes = 31ull;
    c->blit_copy_buf = 32ull;
    c->blit_fill_buf = 33ull;
    c->blit_buf_to_tex = 34ull;
    c->blit_tex_to_buf = 35ull;
    c->blit_tex_to_tex = 36ull;
    c->air_nir_graphics_unsupported_fallbacks = 37ull;
    c->air_nir_graphics_compile_failures = 38ull;
    c->native_fallback_forced = 1ull;
    c->native_transport_failures = 2ull;
}

static void test_legacy_compat(void)
{
    nvmtl_native_telemetry_counters c;
    fill_legacy(&c);

    /* Pre-Wave-16 fixed-size 1024-byte KV/JSON consumer buffers stay complete when new counters are zero. */
    char kv[1024];
    const size_t kn = nvmtl_native_telemetry_format_kv(&c, "exit", kv, sizeof kv);
    CHECK(kn > 0u && kn < sizeof kv);
    CHECK(strncmp(kv, "NVMTL_TELEMETRY_SUMMARY tag=exit ", 33) == 0);
    static const char *const legacy_kv[] = {
        "g2_native_draws=13", "g2_radv_fallbacks=2", "air_nir_compute_hits=4",
        "air_nir_graphics_hits=7", "bus_takeover_commits=3", "bus_takeover_fallbacks=1",
        "present_native_attempts=60", "present_native_ok=60", "present_headless_rejects=2",
        "present_radv_fallbacks=2", "surfshare_exports=9", "surfshare_releases=9",
        "surfshare_live_end=0", "surfshare_peak_live=4"
    };
    for (size_t i = 0u; i < sizeof legacy_kv / sizeof legacy_kv[0]; i++)
        CHECK(strstr(kv, legacy_kv[i]) != NULL);
    /* Zero-valued Wave 16 keys are omitted. */
    CHECK(strstr(kv, "g2_attempts=") == NULL);
    CHECK(strstr(kv, "g2_fallback_") == NULL);
    CHECK(strstr(kv, " app=") == NULL);

    char js[1024];
    const size_t jn = nvmtl_native_telemetry_format_json(&c, "live/../probe", js, sizeof js);
    CHECK(jn > 0u && jn < sizeof js);
    CHECK(js[0] == '{' && js[jn - 1u] == '}');
    CHECK(strstr(js, "\"event\":\"NVMTL_TELEMETRY_SUMMARY\"") != NULL);
    CHECK(strstr(js, "\"tag\":\"live____probe\"") != NULL);
    CHECK(strstr(js, "\"g2_native_draws\":13") != NULL);
    CHECK(strstr(js, "\"surfshare_peak_live\":4") != NULL);
    CHECK(strstr(js, "g2_fallback_") == NULL);
    CHECK(strchr(kv, '\n') == NULL && strchr(js, '\n') == NULL);
}

static void test_full_keys_and_histogram(void)
{
    nvmtl_native_telemetry_counters c;
    fill_full(&c);
    char kv[4096];
    const size_t kn = nvmtl_native_telemetry_format_kv(&c, "exit", kv, sizeof kv);
    CHECK(kn > 0u && kn < sizeof kv);
    char js[4096];
    const size_t jn = nvmtl_native_telemetry_format_json(&c, "exit", js, sizeof js);
    CHECK(jn > 0u && jn < sizeof js);
    CHECK(js[0] == '{' && js[jn - 1u] == '}');

    /* App identity: exact sanitized executable name only. */
    CHECK(strstr(kv, " app=Probe.App") != NULL);
    CHECK(strstr(js, "\"app\":\"Probe.App\"") != NULL);

    struct { const char *key; unsigned long long val; } fields[] = {
        { "g2_attempts", 11ull }, { "g2_submits", 7ull }, { "g2_pass_attempts", 4ull },
        { "g2_passes_native", 3ull }, { "g2_cb_total", 5ull }, { "g2_cb_native", 2ull },
        { "g2_compile_rejects", 6ull },
        { "g2_pass_hit_rate_ppm", 750000ull }, { "g2_cb_hit_rate_ppm", 400000ull },
        { "g2_cb_mixed_encoder_fallbacks", 17ull }, { "g2_cb_uncommitted_enqueue_fallbacks", 18ull },
        { "g2_cb_event_overflow_fallbacks", 19ull },
        { "g2_coh_radv_boundaries", 20ull }, { "g2_coh_desync_rejects", 21ull },
        { "multipass_attempts", 22ull }, { "multipass_submits", 23ull }, { "multipass_fallbacks", 24ull },
        { "multipass_passes_emitted", 25ull }, { "multipass_transitions_emitted", 26ull },
        { "multipass_rt_to_tex_edges", 27ull },
        { "blit_native_ok", 28ull }, { "blit_native_fallbacks", 29ull },
        { "blit_native_cb_submitted", 30ull }, { "blit_native_bytes", 31ull },
        { "blit_copy_buf", 32ull }, { "blit_fill_buf", 33ull }, { "blit_buf_to_tex", 34ull },
        { "blit_tex_to_buf", 35ull }, { "blit_tex_to_tex", 36ull },
        { "air_nir_graphics_unsupported_fallbacks", 37ull },
        { "air_nir_graphics_compile_failures", 38ull },
        { "native_fallback_forced", 1ull }, { "native_transport_failures", 2ull },
    };
    for (size_t i = 0u; i < sizeof fields / sizeof fields[0]; i++) {
        char tok[128];
        snprintf(tok, sizeof tok, " %s=%llu", fields[i].key, fields[i].val);
        if (!strstr(kv, tok)) {
            g_failures++;
            fprintf(stderr, "FAIL [%s:%d]: KV missing %s\n", __FILE__, __LINE__, tok);
        }
        g_checks++;
        char jtok[128];
        snprintf(jtok, sizeof jtok, ",\"%s\":%llu", fields[i].key, fields[i].val);
        if (!strstr(js, jtok)) {
            g_failures++;
            fprintf(stderr, "FAIL [%s:%d]: JSON missing %s\n", __FILE__, __LINE__, jtok);
        }
        g_checks++;
    }

    /* 13-bucket histogram: every mask bucket 0x1..0x1000 has its own clean key and exact value. */
    for (uint32_t i = 0u; i < 13u; i++) {
        char jtok[128];
        snprintf(jtok, sizeof jtok, ",\"%s\":%u", kHistKeys[i], (unsigned)(i + 1u));
        CHECK(strstr(js, jtok) != NULL);
        char kvtok[128];
        snprintf(kvtok, sizeof kvtok, " %s=%u", kHistKeys[i], (unsigned)(i + 1u));
        CHECK(strstr(kv, kvtok) != NULL);
    }
    /* Every JSON key is present exactly once for the 13 buckets. */
    size_t hist_occ = 0u;
    for (uint32_t i = 0u; i < 13u; i++) {
        const char *p = js;
        while ((p = strstr(p, kHistKeys[i])) != NULL) { hist_occ++; p++; }
    }
    CHECK(hist_occ == 13u);

    /* Zero PII: no path separators, no home directory tokens. */
    CHECK(strchr(kv, '/') == NULL);
    CHECK(strchr(js, '/') == NULL);
    CHECK(strstr(kv, "Users") == NULL && strstr(js, "Users") == NULL);
    CHECK(strstr(kv, "g2_fallback_unsupported_state=5") != NULL);

    /* Hit-rate denominator-zero: key omitted. */
    nvmtl_native_telemetry_counters z = c;
    z.g2_pass_attempts = 0ull;
    z.g2_passes_native = 0ull;
    z.g2_cb_total = 0ull;
    z.g2_cb_native = 0ull;
    char kv2[4096];
    CHECK(nvmtl_native_telemetry_format_kv(&z, "exit", kv2, sizeof kv2) > 0u);
    CHECK(strstr(kv2, "g2_pass_hit_rate_ppm") == NULL);
    CHECK(strstr(kv2, "g2_cb_hit_rate_ppm") == NULL);
}

static void test_app_sanitization(void)
{
    char out[64];
    nvmtl_native_telemetry_sanitize_app("Users/example/MyApp", out, sizeof out);
    CHECK(strcmp(out, "MyApp") == 0);
    nvmtl_native_telemetry_sanitize_app("dir/sub\\probe name", out, sizeof out);
    CHECK(strcmp(out, "probe_name") == 0);
    nvmtl_native_telemetry_sanitize_app("", out, sizeof out);
    CHECK(out[0] == '\0');
    nvmtl_native_telemetry_sanitize_app(NULL, out, sizeof out);
    CHECK(out[0] == '\0');
    nvmtl_native_telemetry_sanitize_app("WindowServer", out, sizeof out);
    CHECK(strcmp(out, "WindowServer") == 0);

    /* A path passed in the app field is reduced to the basename before formatting. */
    nvmtl_native_telemetry_counters c;
    fill_legacy(&c);
    snprintf(c.app, sizeof c.app, "Users/example/Secret App");
    char kv[1024];
    CHECK(nvmtl_native_telemetry_format_kv(&c, "exit", kv, sizeof kv) > 0u);
    CHECK(strstr(kv, "app=Secret_App") != NULL);
    CHECK(strchr(kv, '/') == NULL);
    CHECK(strstr(kv, "someone") == NULL);
}

static void test_cb_counters_and_modes(void)
{
    nvmtl_native_telemetry_cb_stats_reset();
    nvmtl_native_telemetry_cb_stats s;
    nvmtl_native_telemetry_cb_stats_get(&s);
    CHECK(s.g2_cb_total == 0ull && s.g2_cb_native == 0ull && s.g2_pass_attempts == 0ull);

    nvmtl_native_telemetry_note_g2_cb(1);
    nvmtl_native_telemetry_note_g2_cb(0);
    nvmtl_native_telemetry_note_g2_cb(1);
    nvmtl_native_telemetry_note_g2_passes(3ull, 2ull);
    nvmtl_native_telemetry_note_g2_passes(1ull, 0ull);
    nvmtl_native_telemetry_note_g2_cb_fallback(NVMTL_TELEMETRY_CB_FB_MIXED_ENCODER |
                                               NVMTL_TELEMETRY_CB_FB_UNCOMMITTED_ENQUEUE);
    nvmtl_native_telemetry_note_g2_cb_fallback(NVMTL_TELEMETRY_CB_FB_EVENT_OVERFLOW);
    nvmtl_native_telemetry_cb_stats_get(&s);
    CHECK(s.g2_cb_total == 3ull && s.g2_cb_native == 2ull);
    CHECK(s.g2_pass_attempts == 4ull && s.g2_passes_native == 2ull);
    CHECK(s.g2_cb_mixed_encoder_fallbacks == 1ull);
    CHECK(s.g2_cb_uncommitted_enqueue_fallbacks == 1ull);
    CHECK(s.g2_cb_event_overflow_fallbacks == 1ull);

    nvmtl_native_telemetry_counters c;
    fill_legacy(&c);
    c.g2_cb_total = s.g2_cb_total;
    c.g2_cb_native = s.g2_cb_native;
    c.g2_pass_attempts = s.g2_pass_attempts;
    c.g2_passes_native = s.g2_passes_native;
    c.g2_cb_mixed_encoder_fallbacks = s.g2_cb_mixed_encoder_fallbacks;
    c.g2_cb_uncommitted_enqueue_fallbacks = s.g2_cb_uncommitted_enqueue_fallbacks;
    c.g2_cb_event_overflow_fallbacks = s.g2_cb_event_overflow_fallbacks;
    char kv[2048];
    CHECK(nvmtl_native_telemetry_format_kv(&c, "exit", kv, sizeof kv) > 0u);
    CHECK(strstr(kv, "g2_cb_hit_rate_ppm=666666") != NULL); /* 2/3 */
    CHECK(strstr(kv, "g2_pass_hit_rate_ppm=500000") != NULL); /* 2/4 */
    CHECK(strstr(kv, "g2_cb_mixed_encoder_fallbacks=1") != NULL);

    /* Mode parse + truncation still NUL-terminate. */
    CHECK(nvmtl_native_telemetry_mode_parse(NULL) == NVMTL_TELEMETRY_MODE_OFF);
    CHECK(nvmtl_native_telemetry_mode_parse("1") == NVMTL_TELEMETRY_MODE_KV);
    CHECK(nvmtl_native_telemetry_mode_parse("json") == NVMTL_TELEMETRY_MODE_JSON);
    char off[16];
    memset(off, 'X', sizeof off);
    CHECK(nvmtl_native_telemetry_format(NVMTL_TELEMETRY_MODE_OFF, &c, "x", off, sizeof off) == 0u);
    CHECK(off[0] == '\0');
    char tiny[8];
    const size_t tn = nvmtl_native_telemetry_format_kv(&c, "exit", tiny, sizeof tiny);
    CHECK(tn == sizeof tiny - 1u && tiny[sizeof tiny - 1u] == '\0');
    CHECK(nvmtl_native_telemetry_format_json(NULL, "x", kv, sizeof kv) == 0u);
}

int main(void)
{
    test_legacy_compat();
    test_full_keys_and_histogram();
    test_app_sanitization();
    test_cb_counters_and_modes();
    printf("test_wave16_nm3_telemetry: %d passed, %d failed (assertions=%d)\n",
           g_checks - g_failures, g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
