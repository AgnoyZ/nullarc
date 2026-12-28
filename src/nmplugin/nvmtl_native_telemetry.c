/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_telemetry.c - Wave 14 (W14-NM2 / Item 250) structured
 * telemetry summary formatter + Wave 16 (W16-NM3 / Item 266) real-app
 * hit-rate / 13-bucket histogram extension. Pure C11, no driver/GPU
 * dependencies.
 */
#include "nvmtl_native_telemetry.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdatomic.h>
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

void nvmtl_native_telemetry_sanitize_app(const char *progname, char *out, size_t cap)
{
    if (!out || cap == 0u) return;
    out[0] = '\0';
    if (!progname || !progname[0]) return;
    /* Exact executable basename only: drop any directory prefix defensively so a
     * caller that passes a path can never leak host/user paths. */
    const char *base = progname;
    for (const char *p = progname; *p; p++) {
        if (*p == '/' || *p == '\\') base = p + 1;
    }
    if (!base[0]) return;
    size_t n = 0u;
    for (size_t i = 0u; base[i] && n + 1u < cap; i++) {
        const unsigned char c = (unsigned char)base[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.') {
            out[n++] = (char)c;
        } else {
            out[n++] = '_';
        }
    }
    out[n] = '\0';
}

static size_t telemetry_append(char *buf, size_t cap, size_t off, const char *fmt, ...)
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
    if (off + un >= cap) {
        buf[cap - 1u] = '\0';
        return cap - 1u;
    }
    return off + un;
}

/* Wave 16: 13-bucket G2 refusal histogram keys (index == mask bit 0..12 == 0x1..0x1000). */
static const char *const kG2HistKeys[NVMTL_NATIVE_TELEMETRY_G2_REASON_COUNT] = {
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

typedef struct {
    const char *key;
    uint64_t    val;
} telemetry_u64_field;

static uint64_t telemetry_rate_ppm(uint64_t num, uint64_t den)
{
    if (den == 0ull) return 0ull;
    return (num * 1000000ull) / den;
}

/* Build the ordered list of Wave 16 conditional fields. Returns count. */
static size_t telemetry_collect_extra(const nvmtl_native_telemetry_counters *c,
                                      telemetry_u64_field *out, size_t cap)
{
    size_t n = 0u;
#define TEL_PUSH(k, v) do { if (n < cap) { out[n].key = (k); out[n].val = (v); n++; } } while (0)
    TEL_PUSH("g2_attempts", c->g2_attempts);
    TEL_PUSH("g2_submits", c->g2_submits);
    TEL_PUSH("g2_pass_attempts", c->g2_pass_attempts);
    TEL_PUSH("g2_passes_native", c->g2_passes_native);
    TEL_PUSH("g2_cb_total", c->g2_cb_total);
    TEL_PUSH("g2_cb_native", c->g2_cb_native);
    TEL_PUSH("g2_compile_rejects", c->g2_compile_rejects);
    if (c->g2_pass_attempts != 0ull)
        TEL_PUSH("g2_pass_hit_rate_ppm", telemetry_rate_ppm(c->g2_passes_native, c->g2_pass_attempts));
    if (c->g2_cb_total != 0ull)
        TEL_PUSH("g2_cb_hit_rate_ppm", telemetry_rate_ppm(c->g2_cb_native, c->g2_cb_total));
    for (uint32_t i = 0u; i < NVMTL_NATIVE_TELEMETRY_G2_REASON_COUNT; i++)
        TEL_PUSH(kG2HistKeys[i], c->g2_fallback_hist[i]);
    TEL_PUSH("g2_cb_mixed_encoder_fallbacks", c->g2_cb_mixed_encoder_fallbacks);
    TEL_PUSH("g2_cb_uncommitted_enqueue_fallbacks", c->g2_cb_uncommitted_enqueue_fallbacks);
    TEL_PUSH("g2_cb_event_overflow_fallbacks", c->g2_cb_event_overflow_fallbacks);
    TEL_PUSH("g2_coh_radv_boundaries", c->g2_coh_radv_boundaries);
    TEL_PUSH("g2_coh_desync_rejects", c->g2_coh_desync_rejects);
    TEL_PUSH("multipass_attempts", c->multipass_attempts);
    TEL_PUSH("multipass_submits", c->multipass_submits);
    TEL_PUSH("multipass_fallbacks", c->multipass_fallbacks);
    TEL_PUSH("multipass_passes_emitted", c->multipass_passes_emitted);
    TEL_PUSH("multipass_transitions_emitted", c->multipass_transitions_emitted);
    TEL_PUSH("multipass_rt_to_tex_edges", c->multipass_rt_to_tex_edges);
    TEL_PUSH("blit_native_ok", c->blit_native_ok);
    TEL_PUSH("blit_native_fallbacks", c->blit_native_fallbacks);
    TEL_PUSH("blit_native_cb_submitted", c->blit_native_cb_submitted);
    TEL_PUSH("blit_native_bytes", c->blit_native_bytes);
    TEL_PUSH("blit_copy_buf", c->blit_copy_buf);
    TEL_PUSH("blit_fill_buf", c->blit_fill_buf);
    TEL_PUSH("blit_buf_to_tex", c->blit_buf_to_tex);
    TEL_PUSH("blit_tex_to_buf", c->blit_tex_to_buf);
    TEL_PUSH("blit_tex_to_tex", c->blit_tex_to_tex);
    TEL_PUSH("air_nir_graphics_unsupported_fallbacks", c->air_nir_graphics_unsupported_fallbacks);
    TEL_PUSH("air_nir_graphics_compile_failures", c->air_nir_graphics_compile_failures);
    TEL_PUSH("native_fallback_forced", c->native_fallback_forced);
    TEL_PUSH("native_transport_failures", c->native_transport_failures);
#undef TEL_PUSH
    return n;
}

size_t nvmtl_native_telemetry_format_kv(const nvmtl_native_telemetry_counters *c,
                                        const char *tag, char *buf, size_t cap)
{
    if (!c || !buf || cap == 0u) return 0u;
    char t[48];
    telemetry_sanitize_tag(tag, t, sizeof t);
    buf[0] = '\0';
    size_t off = 0u;
    off = telemetry_append(
        buf, cap, off,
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

    char app[NVMTL_NATIVE_TELEMETRY_APP_MAX];
    nvmtl_native_telemetry_sanitize_app(c->app, app, sizeof app);
    if (app[0])
        off = telemetry_append(buf, cap, off, " app=%s", app);

    telemetry_u64_field fields[64];
    const size_t nf = telemetry_collect_extra(c, fields, sizeof fields / sizeof fields[0]);
    for (size_t i = 0u; i < nf; i++) {
        if (fields[i].val == 0ull) continue;
        off = telemetry_append(buf, cap, off, " %s=%llu", fields[i].key,
                               (unsigned long long)fields[i].val);
    }
    return off;
}

size_t nvmtl_native_telemetry_format_json(const nvmtl_native_telemetry_counters *c,
                                          const char *tag, char *buf, size_t cap)
{
    if (!c || !buf || cap == 0u) return 0u;
    char t[48];
    telemetry_sanitize_tag(tag, t, sizeof t);
    buf[0] = '\0';
    size_t off = 0u;
    off = telemetry_append(
        buf, cap, off,
        "{\"event\":\"%s\",\"tag\":\"%s\","
        "\"g2_native_draws\":%llu,\"g2_radv_fallbacks\":%llu,"
        "\"air_nir_compute_hits\":%llu,\"air_nir_graphics_hits\":%llu,"
        "\"bus_takeover_commits\":%llu,\"bus_takeover_fallbacks\":%llu,"
        "\"present_native_attempts\":%llu,\"present_native_ok\":%llu,"
        "\"present_headless_rejects\":%llu,\"present_radv_fallbacks\":%llu,"
        "\"surfshare_exports\":%llu,\"surfshare_releases\":%llu,"
        "\"surfshare_live_end\":%llu,\"surfshare_peak_live\":%llu",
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

    char app[NVMTL_NATIVE_TELEMETRY_APP_MAX];
    nvmtl_native_telemetry_sanitize_app(c->app, app, sizeof app);
    if (app[0])
        off = telemetry_append(buf, cap, off, ",\"app\":\"%s\"", app);

    telemetry_u64_field fields[64];
    const size_t nf = telemetry_collect_extra(c, fields, sizeof fields / sizeof fields[0]);
    for (size_t i = 0u; i < nf; i++) {
        if (fields[i].val == 0ull) continue;
        off = telemetry_append(buf, cap, off, ",\"%s\":%llu", fields[i].key,
                               (unsigned long long)fields[i].val);
    }
    off = telemetry_append(buf, cap, off, "}");
    return off;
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

/* ---- Wave 16 W16-NM3: command-buffer-level G2 counters (lock-free atomics) ---- */

static uint64_t g_tel_cb_total;
static uint64_t g_tel_cb_native;
static uint64_t g_tel_pass_attempts;
static uint64_t g_tel_passes_native;
static uint64_t g_tel_cb_mixed;
static uint64_t g_tel_cb_uncommitted;
static uint64_t g_tel_cb_event_overflow;

void nvmtl_native_telemetry_cb_stats_reset(void)
{
    __atomic_store_n(&g_tel_cb_total, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tel_cb_native, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tel_pass_attempts, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tel_passes_native, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tel_cb_mixed, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tel_cb_uncommitted, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tel_cb_event_overflow, 0ull, __ATOMIC_RELEASE);
}

void nvmtl_native_telemetry_cb_stats_get(nvmtl_native_telemetry_cb_stats *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->g2_cb_total = __atomic_load_n(&g_tel_cb_total, __ATOMIC_ACQUIRE);
    out->g2_cb_native = __atomic_load_n(&g_tel_cb_native, __ATOMIC_ACQUIRE);
    out->g2_pass_attempts = __atomic_load_n(&g_tel_pass_attempts, __ATOMIC_ACQUIRE);
    out->g2_passes_native = __atomic_load_n(&g_tel_passes_native, __ATOMIC_ACQUIRE);
    out->g2_cb_mixed_encoder_fallbacks = __atomic_load_n(&g_tel_cb_mixed, __ATOMIC_ACQUIRE);
    out->g2_cb_uncommitted_enqueue_fallbacks = __atomic_load_n(&g_tel_cb_uncommitted, __ATOMIC_ACQUIRE);
    out->g2_cb_event_overflow_fallbacks = __atomic_load_n(&g_tel_cb_event_overflow, __ATOMIC_ACQUIRE);
}

void nvmtl_native_telemetry_note_g2_cb(int native)
{
    (void)__atomic_fetch_add(&g_tel_cb_total, 1ull, __ATOMIC_RELAXED);
    if (native) (void)__atomic_fetch_add(&g_tel_cb_native, 1ull, __ATOMIC_RELAXED);
}

void nvmtl_native_telemetry_note_g2_passes(uint64_t attempted, uint64_t native)
{
    if (attempted) (void)__atomic_fetch_add(&g_tel_pass_attempts, attempted, __ATOMIC_RELAXED);
    if (native) (void)__atomic_fetch_add(&g_tel_passes_native, native, __ATOMIC_RELAXED);
}

void nvmtl_native_telemetry_note_g2_cb_fallback(uint32_t reasons)
{
    if (reasons & NVMTL_TELEMETRY_CB_FB_MIXED_ENCODER)
        (void)__atomic_fetch_add(&g_tel_cb_mixed, 1ull, __ATOMIC_RELAXED);
    if (reasons & NVMTL_TELEMETRY_CB_FB_UNCOMMITTED_ENQUEUE)
        (void)__atomic_fetch_add(&g_tel_cb_uncommitted, 1ull, __ATOMIC_RELAXED);
    if (reasons & NVMTL_TELEMETRY_CB_FB_EVENT_OVERFLOW)
        (void)__atomic_fetch_add(&g_tel_cb_event_overflow, 1ull, __ATOMIC_RELAXED);
}

/* ---- Strict-mode first-error telemetry ---- */

static _Atomic uint32_t g_strict_latched;
static _Atomic uint64_t g_strict_total_refusals;
static _Atomic uint64_t g_strict_stage_refusals[NVMTL_STRICT_STAGE_COUNT];
static _Atomic uint64_t g_strict_pass_count;
static _Atomic uint64_t g_strict_silent_fallback_violations;
static nvmtl_strict_first_error g_strict_first_error;

static int strict_stage_valid(nvmtl_strict_stage stage)
{
    return stage > NVMTL_STRICT_STAGE_NONE && stage < NVMTL_STRICT_STAGE_COUNT;
}

const char *nvmtl_strict_stage_name(nvmtl_strict_stage stage)
{
    static const char *const names[NVMTL_STRICT_STAGE_COUNT] = {
        "none", "decode", "gateway", "frontend", "compile",
        "compute_capture", "render_capture", "multipass", "cmdsched"
    };
    if ((unsigned)stage >= NVMTL_STRICT_STAGE_COUNT) return "none";
    return names[stage];
}

static void strict_sanitize_component(const char *src, char *out, size_t cap)
{
    if (!out || cap == 0u) return;
    out[0] = '\0';
    if (!src || !src[0]) return;
    const char *base = src;
    for (const char *p = src; *p; p++) {
        if (*p == '/' || *p == '\\') base = p + 1;
    }
    size_t n = 0u;
    for (size_t i = 0u; base[i] && n + 1u < cap; i++) {
        const unsigned char c = (unsigned char)base[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-')
            out[n++] = (char)c;
        else
            out[n++] = '_';
    }
    out[n] = '\0';
}

void nvmtl_strict_telemetry_reset(void)
{
    memset(&g_strict_first_error, 0, sizeof g_strict_first_error);
    atomic_store_explicit(&g_strict_latched, 0u, memory_order_release);
    atomic_store_explicit(&g_strict_total_refusals, 0ull, memory_order_release);
    atomic_store_explicit(&g_strict_pass_count, 0ull, memory_order_release);
    atomic_store_explicit(&g_strict_silent_fallback_violations, 0ull, memory_order_release);
    for (unsigned i = 0u; i < NVMTL_STRICT_STAGE_COUNT; i++)
        atomic_store_explicit(&g_strict_stage_refusals[i], 0ull, memory_order_release);
}

void nvmtl_strict_telemetry_note_pass(nvmtl_strict_stage stage)
{
    if (strict_stage_valid(stage))
        atomic_fetch_add_explicit(&g_strict_pass_count, 1ull, memory_order_relaxed);
}

void nvmtl_strict_telemetry_note_refusal(nvmtl_strict_stage stage,
                                         int32_t error_code, uint32_t block_id,
                                         uint32_t record_code, uint64_t bit_offset,
                                         uint32_t guard_reason, const char *detail_tag)
{
    atomic_fetch_add_explicit(&g_strict_total_refusals, 1ull, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_strict_stage_refusals[strict_stage_valid(stage) ? stage : NVMTL_STRICT_STAGE_NONE], 1ull, memory_order_relaxed);
    if (error_code == 0) return;
    uint32_t expected = 0u;
    if (atomic_compare_exchange_strong_explicit(&g_strict_latched, &expected, 2u,
                                                memory_order_acq_rel, memory_order_acquire)) {
        nvmtl_strict_first_error *e = &g_strict_first_error;
        memset(e, 0, sizeof *e);
        e->valid = 1u;
        e->stage = strict_stage_valid(stage) ? stage : NVMTL_STRICT_STAGE_NONE;
        e->error_code = error_code;
        e->block_id = block_id;
        e->record_code = record_code;
        e->bit_offset = bit_offset;
        e->guard_reason = guard_reason;
        strict_sanitize_component(detail_tag, e->detail_tag, sizeof e->detail_tag);
        atomic_store_explicit(&g_strict_latched, 1u, memory_order_release);
    }
}

void nvmtl_strict_telemetry_note_silent_fallback_violation(nvmtl_strict_stage stage)
{
    (void)stage;
    atomic_fetch_add_explicit(&g_strict_silent_fallback_violations, 1ull, memory_order_relaxed);
}

void nvmtl_strict_telemetry_snapshot_get(nvmtl_strict_telemetry_snapshot *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    uint32_t latch_state = atomic_load_explicit(&g_strict_latched, memory_order_acquire);
    while (latch_state == 2u)
        latch_state = atomic_load_explicit(&g_strict_latched, memory_order_acquire);
    if (latch_state == 1u)
        out->first_error = g_strict_first_error;
    out->total_refusals = atomic_load_explicit(&g_strict_total_refusals, memory_order_acquire);
    for (unsigned i = 0u; i < NVMTL_STRICT_STAGE_COUNT; i++)
        out->stage_refusals[i] = atomic_load_explicit(&g_strict_stage_refusals[i], memory_order_acquire);
    out->strict_pass_count = atomic_load_explicit(&g_strict_pass_count, memory_order_acquire);
    out->silent_fallback_violations = atomic_load_explicit(&g_strict_silent_fallback_violations, memory_order_acquire);
}

size_t nvmtl_strict_telemetry_format_kv(const nvmtl_strict_telemetry_snapshot *s,
                                        const char *app_or_tag, char *buf, size_t cap)
{
    if (!s || !buf || cap == 0u) return 0u;
    char tag[48], detail[48];
    strict_sanitize_component(app_or_tag, tag, sizeof tag);
    strict_sanitize_component(s->first_error.detail_tag, detail, sizeof detail);
    buf[0] = '\0';
    size_t off = 0u;
#define SKV(fmt, ...) do { off = telemetry_append(buf, cap, off, fmt, __VA_ARGS__); } while (0)
    SKV("%s tag=%s strict_first_error_valid=%u strict_first_error_stage=%s strict_first_error_code=%d strict_first_error_block=%u strict_first_error_record=%u strict_first_error_bit_offset=%llu strict_first_error_guard=%u strict_first_error_detail=%s strict_total_refusals=%llu", NVMTL_TELEMETRY_EVENT_NAME, tag, s->first_error.valid, nvmtl_strict_stage_name(s->first_error.stage), s->first_error.error_code, s->first_error.block_id, s->first_error.record_code, (unsigned long long)s->first_error.bit_offset, s->first_error.guard_reason, detail, (unsigned long long)s->total_refusals);
    for (unsigned i = 0u; i < NVMTL_STRICT_STAGE_COUNT; i++) SKV(" strict_stage_refusals_%s=%llu", nvmtl_strict_stage_name((nvmtl_strict_stage)i), (unsigned long long)s->stage_refusals[i]);
    SKV(" strict_pass_count=%llu strict_silent_fallback_violations=%llu", (unsigned long long)s->strict_pass_count, (unsigned long long)s->silent_fallback_violations);
#undef SKV
    return off;
}

size_t nvmtl_strict_telemetry_format_json(const nvmtl_strict_telemetry_snapshot *s,
                                          const char *app_or_tag, char *buf, size_t cap)
{
    if (!s || !buf || cap == 0u) return 0u;
    char tag[48], detail[48];
    strict_sanitize_component(app_or_tag, tag, sizeof tag);
    strict_sanitize_component(s->first_error.detail_tag, detail, sizeof detail);
    buf[0] = '\0';
    size_t off = 0u;
#define SJSON(fmt, ...) do { off = telemetry_append(buf, cap, off, fmt, __VA_ARGS__); } while (0)
    SJSON("{\"event\":\"%s\",\"tag\":\"%s\",\"first_error\":{\"valid\":%u,\"stage\":\"%s\",\"error_code\":%d,\"block_id\":%u,\"record_code\":%u,\"bit_offset\":%llu,\"guard_reason\":%u,\"detail_tag\":\"%s\"},\"total_refusals\":%llu,\"stage_refusals\":{", NVMTL_TELEMETRY_EVENT_NAME, tag, s->first_error.valid, nvmtl_strict_stage_name(s->first_error.stage), s->first_error.error_code, s->first_error.block_id, s->first_error.record_code, (unsigned long long)s->first_error.bit_offset, s->first_error.guard_reason, detail, (unsigned long long)s->total_refusals);
    for (unsigned i = 0u; i < NVMTL_STRICT_STAGE_COUNT; i++) SJSON("%s\"%s\":%llu", i ? "," : "", nvmtl_strict_stage_name((nvmtl_strict_stage)i), (unsigned long long)s->stage_refusals[i]);
    SJSON("},\"strict_pass_count\":%llu,\"silent_fallback_violations\":%llu}", (unsigned long long)s->strict_pass_count, (unsigned long long)s->silent_fallback_violations);
#undef SJSON
    return off;
}

size_t nvmtl_strict_telemetry_format(nvmtl_native_telemetry_mode mode,
                                     const nvmtl_strict_telemetry_snapshot *s,
                                     const char *app_or_tag, char *buf, size_t cap)
{
    if (buf && cap) buf[0] = '\0';
    if (mode == NVMTL_TELEMETRY_MODE_KV) return nvmtl_strict_telemetry_format_kv(s, app_or_tag, buf, cap);
    if (mode == NVMTL_TELEMETRY_MODE_JSON) return nvmtl_strict_telemetry_format_json(s, app_or_tag, buf, cap);
    return 0u;
}
