/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * tests/test_wave16_nm3_mixed_cb.c - Wave 16 W16-NM3 (Item 266) offline exact-refusal-mask & CB telemetry suite:
 *   1. Every G2 refusal mask bit 0x1..0x1000 maps to its own 13-bucket histogram entry through
 *      nvmtl_g2_runtime_capture_note_ineligible() / nvmtl_g2_runtime_capture_ineligible_mask().
 *   2. A combined capture mask is preserved exactly (no collapse to 0x10) and increments every matching bucket.
 *   3. The telemetry counters built from nvmtl_g2_runtime_stats + CB telemetry expose the exact 13 histogram
 *      buckets, hit-rate ratios and CB-level mixed-encoder/uncommitted/event-overflow reasons.
 *   4. The additive FC wrapper fails closed on invalid arguments and the FC opt-in mirror is exact-"1" only.
 *
 * Strictly offline: pure C runtime/telemetry, zero driver/GPU/Metal calls.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_native_render_g2_runtime.h"
#include "nvmtl_native_render_g1_runtime.h"
#include "nvmtl_native_telemetry.h"
#include "nvmtl_native_driver.h"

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

static nvmtl_g2_runtime_capture *make_capture(void)
{
    nvmtl_g2_runtime_capture *cap = nvmtl_g2_runtime_capture_create();
    if (!cap) return NULL;
    nvmtl_g2_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 128u, 128u, 1u, 0, 0);
    return cap;
}

static void test_exact_mask_buckets(void)
{
    nvmtl_g2_runtime_stats_reset();

    /* One capture per mask bit: exact mask, exact single histogram bucket. */
    for (uint32_t i = 0u; i < 13u; i++) {
        nvmtl_g2_runtime_capture *cap = make_capture();
        CHECK(cap != NULL);
        if (!cap) return;
        const uint64_t bit = 1ull << i;
        nvmtl_g2_runtime_capture_note_ineligible(cap, bit);
        CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == bit);
        nvmtl_g2_runtime_capture_end(cap);
        nvmtl_g2_runtime_note_attempt_refusal(nvmtl_g2_runtime_capture_ineligible_mask(cap));
        nvmtl_g2_runtime_capture_destroy(cap);
    }
    nvmtl_g2_runtime_stats st;
    nvmtl_g2_runtime_stats_get(&st);
    CHECK(st.g2_attempts == 13ull);
    CHECK(st.g2_fallbacks == 13ull);
    for (uint32_t i = 0u; i < 13u; i++) CHECK(st.fallback_reason_hist[i] == 1ull);

    /* Combined mask: preserved bit-for-bit (never collapsed to UNSUPPORTED_STATE 0x10). */
    nvmtl_g2_runtime_capture *cap = make_capture();
    CHECK(cap != NULL);
    if (cap) {
        const uint64_t combo = NVMTL_G2_FB_UNSUPPORTED_TEXTURE | NVMTL_G2_FB_UNSUPPORTED_CLEAR;
        nvmtl_g2_runtime_capture_note_ineligible(cap, combo);
        CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == combo);
        /* A second call ORs rather than overwrites. */
        nvmtl_g2_runtime_capture_note_ineligible(cap, NVMTL_G2_FB_SHADER_COMPILE_REJECT);
        CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) ==
              (combo | NVMTL_G2_FB_SHADER_COMPILE_REJECT));
        /* Zero mask is a no-op. */
        nvmtl_g2_runtime_capture_note_ineligible(cap, NVMTL_G2_FB_NONE);
        CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) ==
              (combo | NVMTL_G2_FB_SHADER_COMPILE_REJECT));
        nvmtl_g2_runtime_capture_end(cap);
        nvmtl_g2_runtime_note_attempt_refusal(nvmtl_g2_runtime_capture_ineligible_mask(cap));
        nvmtl_g2_runtime_capture_destroy(cap);
    }
    nvmtl_g2_runtime_stats_get(&st);
    CHECK(st.fallback_reason_hist[NVMTL_G2_FB_BIT_UNSUPPORTED_TEXTURE] == 2ull);
    CHECK(st.fallback_reason_hist[NVMTL_G2_FB_BIT_UNSUPPORTED_CLEAR] == 2ull);
    CHECK(st.fallback_reason_hist[NVMTL_G2_FB_BIT_SHADER_COMPILE_REJECT] == 2ull);
    CHECK(st.fallback_reason_hist[NVMTL_G2_FB_BIT_UNSUPPORTED_STATE] == 1ull);
    CHECK(st.g2_fallbacks == 14ull);

    /* Telemetry mapping: the exact 13 buckets + face-value attempts/submits flow into KV/JSON. */
    nvmtl_native_telemetry_counters c;
    memset(&c, 0, sizeof c);
    c.g2_attempts = st.g2_attempts;
    c.g2_submits = st.g2_submits;
    c.g2_compile_rejects = st.g2_compile_rejects;
    c.g2_radv_fallbacks = st.g2_fallbacks;
    c.g2_native_draws = st.g2_draws;
    for (uint32_t i = 0u; i < 13u; i++) c.g2_fallback_hist[i] = st.fallback_reason_hist[i];
    c.g2_pass_attempts = 3ull;
    c.g2_passes_native = 2ull;
    c.g2_cb_total = 1ull;
    c.g2_cb_native = 1ull;
    char kv[4096];
    CHECK(nvmtl_native_telemetry_format_kv(&c, "exit", kv, sizeof kv) > 0u);
    CHECK(strstr(kv, " g2_attempts=14 ") != NULL);
    CHECK(strstr(kv, "g2_fallback_unsupported_texture=2") != NULL);
    CHECK(strstr(kv, "g2_fallback_unsupported_clear=2") != NULL);
    CHECK(strstr(kv, "g2_fallback_shader_compile_reject=2") != NULL);
    CHECK(strstr(kv, "g2_fallback_unsupported_state=1") != NULL);
    CHECK(strstr(kv, "g2_fallback_gate_off=1") != NULL);
    CHECK(strstr(kv, "g2_pass_hit_rate_ppm=666666") != NULL);
    char js[4096];
    CHECK(nvmtl_native_telemetry_format_json(&c, "exit", js, sizeof js) > 0u);
    for (uint32_t i = 0u; i < 13u; i++) {
        char jtok[128];
        snprintf(jtok, sizeof jtok, "\"%s\":", kHistKeys[i]);
        CHECK(strstr(js, jtok) != NULL);
    }
}

static void test_cb_reason_counters(void)
{
    nvmtl_native_telemetry_cb_stats_reset();
    nvmtl_native_telemetry_note_g2_cb(0);
    nvmtl_native_telemetry_note_g2_passes(1ull, 0ull);
    const uint32_t r = nvmtl_native_g2_cb_fallback_reasons(1, 2, 0, 0, 0, 1, 0);
    CHECK(r == (NVMTL_NATIVE_CB_FB_MIXED_ENCODER | NVMTL_NATIVE_CB_FB_UNCOMMITTED_ENQUEUE));
    nvmtl_native_telemetry_note_g2_cb_fallback(r);
    nvmtl_native_telemetry_cb_stats s;
    nvmtl_native_telemetry_cb_stats_get(&s);
    CHECK(s.g2_cb_total == 1ull && s.g2_cb_native == 0ull);
    CHECK(s.g2_pass_attempts == 1ull && s.g2_passes_native == 0ull);
    CHECK(s.g2_cb_mixed_encoder_fallbacks == 1ull);
    CHECK(s.g2_cb_uncommitted_enqueue_fallbacks == 1ull);
    CHECK(s.g2_cb_event_overflow_fallbacks == 0ull);

    nvmtl_native_telemetry_note_g2_cb_fallback(NVMTL_TELEMETRY_CB_FB_EVENT_OVERFLOW);
    nvmtl_native_telemetry_cb_stats_get(&s);
    CHECK(s.g2_cb_event_overflow_fallbacks == 1ull);

    nvmtl_native_telemetry_counters c;
    memset(&c, 0, sizeof c);
    c.g2_cb_total = s.g2_cb_total;
    c.g2_cb_native = s.g2_cb_native;
    c.g2_pass_attempts = s.g2_pass_attempts;
    c.g2_passes_native = s.g2_passes_native;
    c.g2_cb_mixed_encoder_fallbacks = s.g2_cb_mixed_encoder_fallbacks;
    c.g2_cb_uncommitted_enqueue_fallbacks = s.g2_cb_uncommitted_enqueue_fallbacks;
    c.g2_cb_event_overflow_fallbacks = s.g2_cb_event_overflow_fallbacks;
    char kv[2048];
    CHECK(nvmtl_native_telemetry_format_kv(&c, "exit", kv, sizeof kv) > 0u);
    CHECK(strstr(kv, "g2_cb_total=1") != NULL);
    CHECK(strstr(kv, "g2_cb_mixed_encoder_fallbacks=1") != NULL);
    CHECK(strstr(kv, "g2_cb_uncommitted_enqueue_fallbacks=1") != NULL);
    CHECK(strstr(kv, "g2_cb_event_overflow_fallbacks=1") != NULL);
}

static void test_fc_wrapper_guards(void)
{
    CHECK(nvmtl_g1_runtime_fc_optin_enabled("1", NULL) == 1);
    CHECK(nvmtl_g1_runtime_fc_optin_enabled(NULL, "1") == 1);
    CHECK(nvmtl_g1_runtime_fc_optin_enabled("0", "0") == 0);
    /* Wave 18C (Item 273): empty/unset FC is graduated default-ON; exact FC="0" is the strict kill-switch. */
    CHECK(nvmtl_g1_runtime_fc_optin_enabled("", "yes") == 1);
    CHECK(nvmtl_g1_runtime_fc_optin_enabled(NULL, NULL) == 1);
    CHECK(nvmtl_g1_runtime_fc_optin_enabled("0", "1") == 0);
    CHECK(nvmtl_g1_runtime_fc_optin_enabled("11", "true") == 0);

    nvmtl_g1_runtime_compiled_shader out;
    memset(&out, 0, sizeof out);
    /* Null specs pointer with non-zero count is rejected before touching the loader. */
    CHECK(nvmtl_g1_runtime_compile_graphics_air_fc("", 0u, 1, 1, NULL, 1u, NULL, &out) == -1);
    CHECK(out.isa == NULL);
    CHECK(nvmtl_g1_runtime_compile_graphics_air_fc(NULL, 0u, 1, 1, NULL, 0u, NULL, &out) == -1);
}

int main(void)
{
    test_exact_mask_buckets();
    test_cb_reason_counters();
    test_fc_wrapper_guards();
    printf("test_wave16_nm3_mixed_cb: %d passed, %d failed (assertions=%d)\n",
           g_checks - g_failures, g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
