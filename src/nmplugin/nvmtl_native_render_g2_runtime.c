/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_render_g2_runtime.c - Native Render G2 (Item 171): Runtime Opt-In
 * Offscreen Wiring for 3D Metal passes (VBO/IBO + D32F/D32F_S8 Depth/Stencil +
 * MRT0/MRT1 + Metal API 3D Probe integration).
 *
 * Pure C11. Zero Objective-C, zero Vulkan, zero Mesa runtime, zero IOKit calls.
 * Compiles standalone under -std=c11 -Wall -Wextra -Werror with ASan+UBSan.
 */
#include "nvmtl_native_render_g2_runtime.h"

#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_air_nir_loader.h"
#include "nvmtl_pm4_compute.h"
#include "nvmtl_pm4_gfx11_render_ext.h"
#include "nvmtl_g2_resolve_air.h"

/* ---- Internal Helpers ------------------------------------------------------------------------------------------- */

static char *g2_rt_strdup(const char *s)
{
    if (!s) s = "";
    const size_t n = strlen(s) + 1u;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static int g2_rt_canonical_va(uint64_t va)
{
    if (va == 0ull) return 0;
    const uint64_t upper = va >> 47;
    return (upper == 0ull || upper == 0x1FFFFull);
}

static int g2_rt_va_aligned(uint64_t va, uint32_t align)
{
    if (!g2_rt_canonical_va(va)) return 0;
    if (align > 1u && (va & ((uint64_t)align - 1ull)) != 0ull) return 0;
    return 1;
}

static int g2_rt_attr_ring_valid(uint64_t va, uint32_t bytes)
{
    if (!g2_rt_va_aligned(va, NVMTL_G2_ATTR_RING_ALIGN)) return 0;
    if ((uint32_t)(va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) return 0;
    if (bytes < NVMTL_G2_ATTR_RING_MIN_BYTES || bytes > NVMTL_G2_ATTR_RING_MAX_BYTES) return 0;
    if ((bytes & (NVMTL_G2_ATTR_RING_ALIGN - 1u)) != 0u) return 0;
    const uint64_t lo32 = va & 0xFFFFFFFFull;
    if (lo32 + (uint64_t)bytes > 0x100000000ull) return 0;
    return 1;
}

static uint32_t g2_rt_f32_to_u32(float f)
{
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof u);
    return u;
}

/* ---- Runtime Gate ---------------------------------------------------------------------------------------------- */

static pthread_mutex_t g2_rt_gate_lock = PTHREAD_MUTEX_INITIALIZER;
static nvmtl_g2_runtime_gate g2_rt_gate = {
    .g1 = { .gate = { .gate_refusal_mask = NVMTL_G1_FB_GATE_DISABLED } },
    .g2_requested = 0,
    .active = 0,
    .process = "unknown"
};
int nvmtl_g2_runtime_state_cached = -1;

int nvmtl_g2_runtime_parse_gate(const char *progname,
                                const char *backend_env,
                                const char *allow_proc_env,
                                const char *kill_switch_env,
                                const char *g2_env,
                                const char *g2_enable_env,
                                nvmtl_g2_runtime_gate *out)
{
    if (!out) return 0;
    memset(out, 0, sizeof *out);

    const int g1_active = nvmtl_g1_runtime_parse_gate(progname, backend_env, allow_proc_env,
                                                      kill_switch_env, NULL, &out->g1);
    memcpy(out->process, out->g1.process, sizeof out->process);
    if (!out->process[0]) {
        memcpy(out->process, "unknown", 8u);
    }

    const int g2_req = ((g2_env && strcmp(g2_env, "1") == 0) ||
                        (g2_enable_env && strcmp(g2_enable_env, "1") == 0)) ? 1 : 0;
    out->g2_requested = g2_req;
    const int active = (g1_active && g2_req) ? 1 : 0;
    out->active = active;
    if (!active) {
        out->g1.active = 0;
        out->g1.gate.effective_mode = NVMTL_G1_BACKEND_RADV;
        out->g1.gate.gate_refusal_mask |= NVMTL_G1_FB_GATE_DISABLED;
        return 0;
    }
    out->g1.gate.gate_refusal_mask = NVMTL_G1_FB_NONE;
    return 1;
}

void nvmtl_g2_runtime_configure(const char *progname,
                                const char *backend_env,
                                const char *allow_proc_env,
                                const char *kill_switch_env,
                                const char *g2_env,
                                const char *g2_enable_env,
                                int reset_stats)
{
    nvmtl_g2_runtime_gate rg;
    const int active = nvmtl_g2_runtime_parse_gate(progname, backend_env, allow_proc_env,
                                                   kill_switch_env, g2_env, g2_enable_env, &rg);
    pthread_mutex_lock(&g2_rt_gate_lock);
    g2_rt_gate = rg;
    __atomic_store_n(&nvmtl_g2_runtime_state_cached, active ? 1 : 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g2_rt_gate_lock);
    if (reset_stats) nvmtl_g2_runtime_stats_reset();
}

int nvmtl_g2_runtime_init_from_env(void)
{
    const int cached = __atomic_load_n(&nvmtl_g2_runtime_state_cached, __ATOMIC_ACQUIRE);
    if (cached >= 0) return cached;

    const char *prog = getprogname();
    const char *backend = getenv(NVMTL_G1_ENV_RENDER_BACKEND);
    const char *allow = getenv(NVMTL_G1_ENV_ALLOW_PROC);
    const char *kill = getenv(NVMTL_G1_ENV_KILL_SWITCH);
    const char *g2 = getenv(NVMTL_G2_ENV_RENDER_G2);
    const char *g2en = getenv(NVMTL_G2_ENV_RENDER_G2_ENABLE);

    nvmtl_g2_runtime_gate rg;
    const int active = nvmtl_g2_runtime_parse_gate(prog, backend, allow, kill, g2, g2en, &rg);
    pthread_mutex_lock(&g2_rt_gate_lock);
    g2_rt_gate = rg;
    __atomic_store_n(&nvmtl_g2_runtime_state_cached, active ? 1 : 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g2_rt_gate_lock);
    return active;
}

void nvmtl_g2_runtime_reset_cache(void)
{
    __atomic_store_n(&nvmtl_g2_runtime_state_cached, -1, __ATOMIC_RELEASE);
}

void nvmtl_g2_runtime_gate_get(nvmtl_g2_runtime_gate *out)
{
    if (!out) return;
    pthread_mutex_lock(&g2_rt_gate_lock);
    *out = g2_rt_gate;
    pthread_mutex_unlock(&g2_rt_gate_lock);
}

/* ---- Structured Telemetry Counters ------------------------------------------------------------------------------ */

static uint64_t g2_rt_st_attempts;
static uint64_t g2_rt_st_submits;
static uint64_t g2_rt_st_fallbacks;
static uint64_t g2_rt_st_draws;
static uint64_t g2_rt_st_indexed_draws;
static uint64_t g2_rt_st_ds_draws;
static uint64_t g2_rt_st_mrt_draws;
static uint64_t g2_rt_st_compile_attempts;
static uint64_t g2_rt_st_compile_rejects;
static uint64_t g2_rt_st_textured_draws;
static uint64_t g2_rt_st_msaa_draws;
static uint64_t g2_rt_st_resolve_passes;
static uint64_t g2_rt_st_clear_passes;
static uint64_t g2_rt_st_air_nir_attempts;
static uint64_t g2_rt_st_air_nir_hits;
static uint64_t g2_rt_st_air_nir_fallbacks;
static uint64_t g2_rt_st_pipeline_switches;
static uint64_t g2_rt_st_state_switches;
static uint64_t g2_rt_st_fb_hist[NVMTL_G2_FB_REASON_COUNT];

void nvmtl_g2_runtime_stats_reset(void)
{
    __atomic_store_n(&g2_rt_st_attempts, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g2_rt_st_submits, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g2_rt_st_fallbacks, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g2_rt_st_draws, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g2_rt_st_indexed_draws, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g2_rt_st_ds_draws, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g2_rt_st_mrt_draws, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g2_rt_st_compile_attempts, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g2_rt_st_compile_rejects, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g2_rt_st_textured_draws, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g2_rt_st_msaa_draws, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g2_rt_st_resolve_passes, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g2_rt_st_clear_passes, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g2_rt_st_air_nir_attempts, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g2_rt_st_air_nir_hits, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g2_rt_st_air_nir_fallbacks, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g2_rt_st_pipeline_switches, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g2_rt_st_state_switches, 0ull, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < (uint32_t)NVMTL_G2_FB_REASON_COUNT; i++)
        __atomic_store_n(&g2_rt_st_fb_hist[i], 0ull, __ATOMIC_RELEASE);
}

void nvmtl_g2_runtime_stats_get(nvmtl_g2_runtime_stats *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->g2_attempts = __atomic_load_n(&g2_rt_st_attempts, __ATOMIC_ACQUIRE);
    out->g2_submits = __atomic_load_n(&g2_rt_st_submits, __ATOMIC_ACQUIRE);
    out->g2_fallbacks = __atomic_load_n(&g2_rt_st_fallbacks, __ATOMIC_ACQUIRE);
    out->g2_draws = __atomic_load_n(&g2_rt_st_draws, __ATOMIC_ACQUIRE);
    out->g2_indexed_draws = __atomic_load_n(&g2_rt_st_indexed_draws, __ATOMIC_ACQUIRE);
    out->g2_depth_stencil_draws = __atomic_load_n(&g2_rt_st_ds_draws, __ATOMIC_ACQUIRE);
    out->g2_mrt_draws = __atomic_load_n(&g2_rt_st_mrt_draws, __ATOMIC_ACQUIRE);
    out->g2_compile_attempts = __atomic_load_n(&g2_rt_st_compile_attempts, __ATOMIC_ACQUIRE);
    out->g2_compile_rejects = __atomic_load_n(&g2_rt_st_compile_rejects, __ATOMIC_ACQUIRE);
    out->g2_textured_draws = __atomic_load_n(&g2_rt_st_textured_draws, __ATOMIC_ACQUIRE);
    out->g2_msaa_draws = __atomic_load_n(&g2_rt_st_msaa_draws, __ATOMIC_ACQUIRE);
    out->g2_resolve_passes = __atomic_load_n(&g2_rt_st_resolve_passes, __ATOMIC_ACQUIRE);
    out->g2_clear_passes = __atomic_load_n(&g2_rt_st_clear_passes, __ATOMIC_ACQUIRE);
    out->g2_air_nir_attempts = __atomic_load_n(&g2_rt_st_air_nir_attempts, __ATOMIC_ACQUIRE);
    out->g2_air_nir_hits = __atomic_load_n(&g2_rt_st_air_nir_hits, __ATOMIC_ACQUIRE);
    out->g2_air_nir_fallbacks = __atomic_load_n(&g2_rt_st_air_nir_fallbacks, __ATOMIC_ACQUIRE);
    out->g2_pipeline_switches = __atomic_load_n(&g2_rt_st_pipeline_switches, __ATOMIC_ACQUIRE);
    out->g2_state_switches = __atomic_load_n(&g2_rt_st_state_switches, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < (uint32_t)NVMTL_G2_FB_REASON_COUNT; i++)
        out->fallback_reason_hist[i] = __atomic_load_n(&g2_rt_st_fb_hist[i], __ATOMIC_ACQUIRE);
}

void nvmtl_g2_runtime_note_attempt_hit(uint32_t draws, uint32_t indexed_draws,
                                       uint32_t depth_stencil_draws, uint32_t mrt_draws)
{
    (void)__atomic_fetch_add(&g2_rt_st_submits, 1ull, __ATOMIC_RELAXED);
    (void)__atomic_fetch_add(&g2_rt_st_draws, (uint64_t)draws, __ATOMIC_RELAXED);
    (void)__atomic_fetch_add(&g2_rt_st_indexed_draws, (uint64_t)indexed_draws, __ATOMIC_RELAXED);
    (void)__atomic_fetch_add(&g2_rt_st_ds_draws, (uint64_t)depth_stencil_draws, __ATOMIC_RELAXED);
    (void)__atomic_fetch_add(&g2_rt_st_mrt_draws, (uint64_t)mrt_draws, __ATOMIC_RELAXED);
}

void nvmtl_g2_runtime_note_closure_hit(uint32_t textured, uint32_t msaa, uint32_t resolve, uint32_t clear)
{
    if (textured) (void)__atomic_fetch_add(&g2_rt_st_textured_draws, (uint64_t)textured, __ATOMIC_RELAXED);
    if (msaa) (void)__atomic_fetch_add(&g2_rt_st_msaa_draws, (uint64_t)msaa, __ATOMIC_RELAXED);
    if (resolve) (void)__atomic_fetch_add(&g2_rt_st_resolve_passes, (uint64_t)resolve, __ATOMIC_RELAXED);
    if (clear) (void)__atomic_fetch_add(&g2_rt_st_clear_passes, (uint64_t)clear, __ATOMIC_RELAXED);
}

void nvmtl_g2_runtime_note_switch_hit(uint32_t pipeline_switches, uint32_t state_switches)
{
    if (pipeline_switches)
        (void)__atomic_fetch_add(&g2_rt_st_pipeline_switches, (uint64_t)pipeline_switches, __ATOMIC_RELAXED);
    if (state_switches)
        (void)__atomic_fetch_add(&g2_rt_st_state_switches, (uint64_t)state_switches, __ATOMIC_RELAXED);
}

void nvmtl_g2_runtime_note_attempt_fallback(uint64_t fallback_mask)
{
    (void)__atomic_fetch_add(&g2_rt_st_fallbacks, 1ull, __ATOMIC_RELAXED);
    uint64_t m = fallback_mask;
    for (uint32_t i = 0; i < (uint32_t)NVMTL_G2_FB_REASON_COUNT && m != 0ull; i++, m >>= 1) {
        if ((m & 1ull) != 0ull)
            (void)__atomic_fetch_add(&g2_rt_st_fb_hist[i], 1ull, __ATOMIC_RELAXED);
    }
}

void nvmtl_g2_runtime_note_attempt_refusal(uint64_t fallback_mask)
{
    (void)__atomic_fetch_add(&g2_rt_st_attempts, 1ull, __ATOMIC_RELAXED);
    nvmtl_g2_runtime_note_attempt_fallback(fallback_mask);
}

static size_t g2_rt_append(char *buf, size_t cap, size_t off, const char *fmt, ...)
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

size_t nvmtl_g2_runtime_format_stats(const nvmtl_g2_runtime_stats *st, char *buf, size_t buf_len)
{
    if (!buf || buf_len == 0u) return 0u;
    buf[0] = '\0';
    if (!st) return 0u;
    size_t off = 0u;
    off = g2_rt_append(buf, buf_len, off,
                       "g2_attempts=%llu g2_submits=%llu g2_fallbacks=%llu g2_draws=%llu "
                       "g2_indexed_draws=%llu g2_depth_stencil_draws=%llu g2_mrt_draws=%llu "
                       "g2_compile_attempts=%llu g2_compile_rejects=%llu "
                       "g2_textured_draws=%llu g2_msaa_draws=%llu g2_resolve_passes=%llu "
                       "g2_clear_passes=%llu g2_air_nir_attempts=%llu g2_air_nir_hits=%llu "
                       "g2_air_nir_fallbacks=%llu g2_pipeline_switches=%llu g2_state_switches=%llu",
                       (unsigned long long)st->g2_attempts,
                       (unsigned long long)st->g2_submits,
                       (unsigned long long)st->g2_fallbacks,
                       (unsigned long long)st->g2_draws,
                       (unsigned long long)st->g2_indexed_draws,
                       (unsigned long long)st->g2_depth_stencil_draws,
                       (unsigned long long)st->g2_mrt_draws,
                       (unsigned long long)st->g2_compile_attempts,
                       (unsigned long long)st->g2_compile_rejects,
                       (unsigned long long)st->g2_textured_draws,
                       (unsigned long long)st->g2_msaa_draws,
                       (unsigned long long)st->g2_resolve_passes,
                       (unsigned long long)st->g2_clear_passes,
                       (unsigned long long)st->g2_air_nir_attempts,
                       (unsigned long long)st->g2_air_nir_hits,
                       (unsigned long long)st->g2_air_nir_fallbacks,
                       (unsigned long long)st->g2_pipeline_switches,
                       (unsigned long long)st->g2_state_switches);
    static const char *const kHistKeys[NVMTL_G2_FB_REASON_COUNT] = {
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
    for (uint32_t i = 0; i < (uint32_t)NVMTL_G2_FB_REASON_COUNT; i++) {
        off = g2_rt_append(buf, buf_len, off, " %s=%llu", kHistKeys[i],
                           (unsigned long long)st->fallback_reason_hist[i]);
    }
    return off;
}

/* ---- Graphics ABI v2 Compiler Hook & G2 Shader Metadata Checks -------------------------------------------------- */

static _Thread_local char g2_rt_tls_compile_err[NULLARC_AIR_NIR_DIAG_MAX];
static pthread_mutex_t g2_rt_log_lock = PTHREAD_MUTEX_INITIALIZER;
static nvmtl_g2_runtime_log_fn g2_rt_log_hook = NULL;
static void *g2_rt_log_hook_ctx = NULL;

const char *nvmtl_g2_runtime_last_compile_error(void)
{
    return g2_rt_tls_compile_err;
}

static void g2_rt_set_compile_err(const char *fmt, ...)
{
    if (!fmt) {
        g2_rt_tls_compile_err[0] = '\0';
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(g2_rt_tls_compile_err, sizeof g2_rt_tls_compile_err, fmt, ap);
    va_end(ap);
    g2_rt_tls_compile_err[sizeof g2_rt_tls_compile_err - 1u] = '\0';
}

int nvmtl_g2_runtime_log_selected(const char *log_env)
{
    return (log_env && strcmp(log_env, "1") == 0) ? 1 : 0;
}

int nvmtl_g2_runtime_log_enabled(void)
{
    return nvmtl_g2_runtime_log_selected(getenv(NVMTL_G2_ENV_LOG));
}

void nvmtl_g2_runtime_set_log_hook(nvmtl_g2_runtime_log_fn fn, void *ctx)
{
    pthread_mutex_lock(&g2_rt_log_lock);
    g2_rt_log_hook = fn;
    g2_rt_log_hook_ctx = ctx;
    pthread_mutex_unlock(&g2_rt_log_lock);
}

static void g2_rt_emit_refusal_log(uint64_t mask, const char *why)
{
    pthread_mutex_lock(&g2_rt_log_lock);
    nvmtl_g2_runtime_log_fn hook = g2_rt_log_hook;
    void *ctx = g2_rt_log_hook_ctx;
    pthread_mutex_unlock(&g2_rt_log_lock);
    const int log_on = nvmtl_g2_runtime_log_enabled();
    if (!hook && !log_on) return;
    char line[768];
    (void)snprintf(line, sizeof line, "nvmtl-g2: refuse mask=0x%llx reason=%s",
                   (unsigned long long)mask, (why && why[0]) ? why : "unknown");
    line[sizeof line - 1u] = '\0';
    if (hook) hook(line, ctx);
    else fprintf(stderr, "%s\n", line);
}

void nvmtl_g2_runtime_set_graphics_compiler_hook(nvmtl_g1_runtime_gfx_compile_fn fn, void *ctx)
{
    nvmtl_g1_runtime_set_graphics_compiler_hook(fn, ctx);
}

int nvmtl_g2_runtime_air_nir_selected(const char *air_nir_env)
{
    return (air_nir_env && strcmp(air_nir_env, "1") == 0) ? 1 : 0;
}

int nvmtl_g2_runtime_air_nir_enabled(void)
{
    return nvmtl_g2_runtime_air_nir_selected(getenv(NVMTL_G2_ENV_AIR_NIR));
}

int nvmtl_g2_runtime_validate_shader_invariants(uint32_t stage,
                                                const nvmtl_g1_runtime_compiled_shader *sh,
                                                const char **err)
{
    if (err) *err = NULL;
    if (!sh) {
        if (err) *err = "null shader";
        return -1;
    }
    const char *verr = NULL;
    if (stage == NULLARC_AIR_NIR_STAGE_VERTEX) {
        /* Invariants 1/5: NGG-VS s[0:1] ring_offsets prefix, Wave32, endpgm, scratch parity. */
        if (nvmtl_g1_runtime_validate_vs(sh, &verr) != 0) {
            if (err) *err = verr ? verr : "VS GFX11 invariant failed";
            return -1;
        }
        /* Invariant 3: GE_PC_ALLOC derivation from RSRC4.LATE_ALLOC_GS must be encodable. */
        uint32_t ge_pc = 0u;
        if (nvmtl_g1_runtime_expected_ge_pc_alloc(sh->rsrc4, &ge_pc) != 0) {
            if (err) *err = "VS GE_PC_ALLOC derivation from RSRC4 failed";
            return -1;
        }
        /* G2 fixed VS binding layout: buffer BDAs at [0..2N-1], attribute ring at [2N..2N+3]. */
        if (sh->vs_param_exports > 0u) {
            if (!sh->vs_has_attr_ring) {
                if (err) *err = "VS exports varyings without GFX11 attribute ring";
                return -1;
            }
            if (sh->attr_ring_sgpr_offset != 2u * sh->n_buffers) {
                if (err) *err = "VS attr_ring_sgpr_offset must follow the buffer BDAs";
                return -1;
            }
        } else if (sh->vs_has_attr_ring ||
                   sh->attr_ring_sgpr_offset != NULLARC_AIR_NIR_GFX_SGPR_NONE) {
            if (err) *err = "VS declares attribute ring without varying exports";
            return -1;
        }
        /* Wave 10 W10-NM1: a VS with [[stage_in]] inputs needs the 2-dword vertex-input table BDA. */
        if (sh->num_inputs > 0u) {
            const uint32_t vin_off = 2u * sh->n_buffers + ((sh->vs_param_exports > 0u) ? 4u : 0u);
            if (sh->user_sgprs < vin_off + 2u) {
                if (err) *err = "VS stage_in inputs exceed the user-SGPR layout";
                return -1;
            }
        }
        return 0;
    }
    if (stage == NULLARC_AIR_NIR_STAGE_FRAGMENT) {
        /* Invariants 2/5: SPI_PS_INPUT_ENA/ADDR, Wave32, endpgm, discard, Z_ORDER/KILL_ENABLE parity. */
        if (nvmtl_g1_runtime_validate_ps(sh, &verr) != 0) {
            if (err) *err = verr ? verr : "PS GFX11 invariant failed";
            return -1;
        }
        if (sh->spi_baryc_cntl != NVMTL_G2_RUNTIME_SPI_BARYC_CNTL) {
            if (err) *err = "PS SPI_BARYC_CNTL must be 0x00020000";
            return -1;
        }
        if ((sh->spi_ps_in_control & 0x8000u) == 0u) {
            if (err) *err = "PS SPI_PS_IN_CONTROL missing PS_W32_EN";
            return -1;
        }
        /* G2 fixed PS binding layout: buffer BDAs at [0..2N-1], Set-0 table at [2N..2N+1] (N may be 0). */
        if (sh->has_textures) {
            if (sh->desc_table_sgpr_offset != 2u * sh->n_buffers) {
                if (err) *err = "PS desc_table_sgpr_offset must follow the buffer BDAs (2*n_buffers)";
                return -1;
            }
            if (sh->user_sgprs < 2u * sh->n_buffers + 2u) {
                if (err) *err = "PS textured shader requires 2*n_buffers + 2 user SGPRs";
                return -1;
            }
        } else if (sh->desc_table_sgpr_offset != NULLARC_AIR_NIR_GFX_SGPR_NONE) {
            if (err) *err = "PS declares Set-0 descriptor table without textures";
            return -1;
        }
        return 0;
    }
    if (err) *err = "unsupported shader stage";
    return -1;
}

static int g2_rt_compile_graphics_air_impl(const char *air, uint32_t stage,
                                           uint32_t max_textures, int allow_zero_buf_exports,
                                           nvmtl_g1_runtime_compiled_shader *out)
{
    g2_rt_tls_compile_err[0] = '\0';
    (void)__atomic_fetch_add(&g2_rt_st_compile_attempts, 1ull, __ATOMIC_RELAXED);
    if (!air || !air[0] || !out ||
        (stage != NULLARC_AIR_NIR_STAGE_VERTEX && stage != NULLARC_AIR_NIR_STAGE_FRAGMENT)) {
        if (out) memset(out, 0, sizeof *out);
        g2_rt_set_compile_err("invalid stage or empty AIR");
        (void)__atomic_fetch_add(&g2_rt_st_compile_rejects, 1ull, __ATOMIC_RELAXED);
        return -1;
    }
    memset(out, 0, sizeof *out);

    const int allow_tex = (stage == NULLARC_AIR_NIR_STAGE_FRAGMENT) ? 1 : 0;
    const int air_nir_bridge = nvmtl_g2_runtime_air_nir_enabled();
    int compile_rc;
    if (air_nir_bridge) {
        /* Wave 9A W9-NATIVE: explicit AIR -> NIR Graphics ABI v2 bridge. Bypasses any injectable hook and
         * requires the real loader/ABI v2 dylib; every refusal falls back fail-closed to RADV. */
        (void)__atomic_fetch_add(&g2_rt_st_air_nir_attempts, 1ull, __ATOMIC_RELAXED);
        compile_rc = nvmtl_g1_runtime_compile_graphics_air_direct(air, stage, allow_tex, 1, out);
        if (compile_rc == 0)
            (void)__atomic_fetch_add(&g2_rt_st_air_nir_hits, 1ull, __ATOMIC_RELAXED);
        else
            (void)__atomic_fetch_add(&g2_rt_st_air_nir_fallbacks, 1ull, __ATOMIC_RELAXED);
    } else {
        compile_rc = nvmtl_g1_runtime_compile_graphics_air(air, stage, allow_tex, out);
    }
    if (compile_rc != 0) {
        const char *g1err = nvmtl_g1_runtime_last_compile_error();
        g2_rt_set_compile_err("%s", (g1err && g1err[0]) ? g1err : "graphics compile rejected");
        (void)__atomic_fetch_add(&g2_rt_st_compile_rejects, 1ull, __ATOMIC_RELAXED);
        return -1;
    }

    int ok = 1;
    if (out->n_buffers > NVMTL_G2_MAX_BUFFER_SLOTS || out->user_sgprs == 1u || out->n_scalars != 0u ||
        out->arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT) {
        g2_rt_set_compile_err("unsupported G2 ABI layout (n_buf=%u n_scalars=%u user_sgprs=%u arg_abi=%u)",
                              out->n_buffers, out->n_scalars, out->user_sgprs, out->arg_abi);
        ok = 0;
    }
    if (ok && stage == NULLARC_AIR_NIR_STAGE_VERTEX) {
        /* VS textures remain unsupported; PS supports exactly one 2D texture + optional sampler. */
        if (out->has_textures || out->n_textures != 0u || out->n_samplers != 0u) {
            g2_rt_set_compile_err("VS textures/samplers unsupported");
            ok = 0;
        } else if (out->vs_param_exports > 0u && (out->user_sgprs < 2u * out->n_buffers + 4u ||
                                                  (!allow_zero_buf_exports &&
                                                   out->n_buffers == 0u && out->num_inputs == 0u))) {
            g2_rt_set_compile_err("VS attr-ring SGPR budget invalid (user_sgprs=%u n_buf=%u inputs=%u)",
                                  out->user_sgprs, out->n_buffers, out->num_inputs);
            ok = 0;
        } else if (out->n_buffers > 0u && out->user_sgprs < 2u * out->n_buffers) {
            g2_rt_set_compile_err("VS user_sgprs=%u < 2*n_buffers=%u", out->user_sgprs, 2u * out->n_buffers);
            ok = 0;
        }
    } else if (ok) {
        if (out->has_textures) {
            if (out->n_textures == 0u || out->n_textures > max_textures ||
                out->n_samplers > max_textures || out->n_samplers > out->n_textures ||
                out->user_sgprs < 2u * out->n_buffers + 2u) {
                g2_rt_set_compile_err("PS texture binding unsupported (n_tex=%u n_samp=%u n_buf=%u user_sgprs=%u max_tex=%u)",
                                      out->n_textures, out->n_samplers, out->n_buffers, out->user_sgprs, max_textures);
                ok = 0;
            }
        } else if (out->n_textures != 0u || out->n_samplers != 0u) {
            g2_rt_set_compile_err("PS declares textures/samplers without has_textures");
            ok = 0;
        }
        if (ok && out->spi_baryc_cntl != NVMTL_G2_RUNTIME_SPI_BARYC_CNTL) {
            g2_rt_set_compile_err("PS SPI_BARYC_CNTL=0x%08x != 0x%08x",
                                  out->spi_baryc_cntl, NVMTL_G2_RUNTIME_SPI_BARYC_CNTL);
            ok = 0;
        }
        if (ok && out->n_buffers > 0u && out->user_sgprs < 2u * out->n_buffers) {
            g2_rt_set_compile_err("PS user_sgprs=%u < 2*n_buffers=%u", out->user_sgprs, 2u * out->n_buffers);
            ok = 0;
        }
        if (ok && out->spi_ps_input_cntl_count > NVMTL_G2_MAX_PS_INPUT_CNTL) {
            g2_rt_set_compile_err("PS spi_ps_input_cntl_count=%u exceeds %u",
                                  out->spi_ps_input_cntl_count, NVMTL_G2_MAX_PS_INPUT_CNTL);
            ok = 0;
        }
    }
    /* Direct-layout user SGPR count must match the emitter's fixed BDA / attr-ring / Set-0 / vin-table layout. */
    const uint32_t want_user = 2u * out->n_buffers +
                               ((stage == NULLARC_AIR_NIR_STAGE_FRAGMENT && out->has_textures) ? 2u : 0u) +
                               ((stage == NULLARC_AIR_NIR_STAGE_VERTEX && out->vs_param_exports > 0u) ? 4u : 0u) +
                               ((stage == NULLARC_AIR_NIR_STAGE_VERTEX && out->num_inputs > 0u) ? 2u : 0u);
    if (ok && out->user_sgprs != want_user) {
        g2_rt_set_compile_err("G2 direct-layout user_sgprs mismatch (got %u want %u)", out->user_sgprs, want_user);
        ok = 0;
    }
    if (ok) {
        const char *verr = NULL;
        if (nvmtl_g2_runtime_validate_shader_invariants(stage, out, &verr) != 0) {
            g2_rt_set_compile_err("%s", verr ? verr : "G2 shader invariant failed");
            ok = 0;
        }
    }
    if (!ok) {
        nvmtl_g1_runtime_compiled_shader_free(out);
        (void)__atomic_fetch_add(&g2_rt_st_compile_rejects, 1ull, __ATOMIC_RELAXED);
        return -1;
    }
    return 0;
}

int nvmtl_g2_runtime_compile_graphics_air(const char *air, uint32_t stage,
                                          nvmtl_g1_runtime_compiled_shader *out)
{
    return g2_rt_compile_graphics_air_impl(air, stage, 1u, 0, out);
}

/* Wave 14 W14-NM1: internal 4x MSAA resolve shader compile. Admits the built-in fullscreen NGG-VS
 * (0 buffers, 1 exported varying via the attribute ring) and the 4-sample-plane resolve PS (4 T#s,
 * 0 samplers). All other G2 ABI / GFX11 invariants stay enforced. */
static int g2_rt_compile_resolve_air(const char *air, uint32_t stage,
                                     nvmtl_g1_runtime_compiled_shader *out)
{
    if (stage == NULLARC_AIR_NIR_STAGE_VERTEX)
        return g2_rt_compile_graphics_air_impl(air, stage, 0u, 1, out);
    return g2_rt_compile_graphics_air_impl(air, stage, NVMTL_G2_MAX_FRAG_TEXTURES, 0, out);
}

/* ---- Per-Encoder Metal 3D Capture State ------------------------------------------------------------------------- */

typedef struct {
    nvmtl_g2_runtime_pipeline desc;
    char *vs_air;
    char *ps_air;
} g2_rt_pipeline;

typedef struct {
    uint64_t va_b;
    uint64_t va_a;
    void    *native_buf;
    uint64_t size;
    uint64_t offset;
    uint32_t stride;
} g2_rt_buf_slot;

typedef struct {
    void    *nb;
    uint64_t va;
    uint64_t size;
} g2_rt_native_buf_ref;

typedef struct {
    uint64_t va;
    uint64_t size;
} g2_rt_poison_ref;

typedef struct {
    uint32_t cull_mode;
    uint32_t front_face_winding;
    int      line_fill;
    int      depth_bias;
    uint32_t depth_clip_mode;
    int      has_viewport;
    nvmtl_g2_viewport_t viewport;
    int      has_scissor;
    nvmtl_g2_scissor_t scissor;
    nvmtl_g2_runtime_depth_stencil ds;
} g2_rt_fixed_snapshot;

struct nvmtl_g2_runtime_capture {
    uint32_t color_attachment_count;
    int      has_depth_attachment;
    int      has_stencil_attachment;
    int      has_custom_sample_positions;
    uint32_t rt_width;
    uint32_t rt_height;
    uint32_t rt_array_length;
    int      has_visibility_buf;
    int      has_prior_radv_encoder;

    int      has_color[NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS];
    nvmtl_g2_runtime_color_attachment color[NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS];
    int      has_depth;
    nvmtl_g2_runtime_depth_attachment depth;

    int      has_pipeline;
    uint32_t cur_pipe_idx;
    g2_rt_pipeline pipes[NVMTL_G2_RUNTIME_MAX_PIPELINES];
    uint32_t n_pipes;
    int      pipe_overflow;

    nvmtl_g2_runtime_depth_stencil ds;
    int      has_viewport;
    nvmtl_g2_viewport_t viewport;
    int      has_scissor;
    nvmtl_g2_scissor_t scissor;
    uint32_t cull_mode;
    uint32_t front_face_winding;
    int      line_fill;
    int      depth_bias;
    uint32_t depth_clip_mode;
    float    blend_color[4];

    g2_rt_buf_slot vbufs[NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS];
    uint32_t vbuf_mask;
    g2_rt_buf_slot fbufs[NVMTL_G2_RUNTIME_MAX_FRAGMENT_BUFFERS];
    uint32_t fbuf_mask;
    uint32_t buf_oob;

    /* Wave 7C / P10-3b: fragment textures/samplers + selector-23 IOSurface VMID-B leases. */
    int                   has_frag_tex[NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES];
    nvmtl_g1_surface_desc frag_tex[NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES];
    uint32_t              frag_tex_mask;
    int                   frag_tex_oob;
    int                   has_frag_samp[NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS];
    nvmtl_g1_sampler_desc frag_samp[NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS];
    uint32_t              frag_samp_mask;
    int                   frag_samp_oob;
    nvmtl_iosurface_vmidb_cache *iosurf_cache_override;
    nvmtl_iosurface_vmidb_cache *iosurf_lease_caches[NVMTL_G2_RUNTIME_MAX_IOSURF_LEASES];
    nvmtl_iosurface_vmidb_lease  iosurf_leases[NVMTL_G2_RUNTIME_MAX_IOSURF_LEASES];
    uint32_t                     n_iosurf_leases;

    nvmtl_g2_runtime_draw_desc draws[NVMTL_G2_MAX_DRAWS];
    uint32_t draw_pipe_idx[NVMTL_G2_MAX_DRAWS];
    uint64_t draw_vs_ubo_va[NVMTL_G2_MAX_DRAWS];
    uint64_t draw_ps_ubo_va[NVMTL_G2_MAX_DRAWS];
    /* Wave 10 W10-NM1: all bound buffer slots are snapshotted per draw, not just slot 0. */
    g2_rt_buf_slot draw_vs_bufs[NVMTL_G2_MAX_DRAWS][NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS];
    uint32_t        draw_vs_buf_mask[NVMTL_G2_MAX_DRAWS];
    g2_rt_buf_slot draw_ps_bufs[NVMTL_G2_MAX_DRAWS][NVMTL_G2_RUNTIME_MAX_FRAGMENT_BUFFERS];
    uint32_t        draw_ps_buf_mask[NVMTL_G2_MAX_DRAWS];
    g2_rt_fixed_snapshot draw_fixed[NVMTL_G2_MAX_DRAWS];
    uint32_t draw_count;
    int      draw_overflow;
    int      finalized;
    uint64_t ineligible_mask;

    g2_rt_native_buf_ref native_bufs[NVMTL_G2_RUNTIME_MAX_NATIVE_BUFS];
    uint32_t n_native_bufs;
    int      native_buf_overflow;
    g2_rt_poison_ref poison[NVMTL_G2_RUNTIME_MAX_POISON];
    uint32_t n_poison;
    int      poison_overflow;
};

static void g2_rt_ds_defaults(nvmtl_g2_runtime_depth_stencil *ds)
{
    memset(ds, 0, sizeof *ds);
    ds->depth_compare_function = NVMTL_G2_MTL_CMP_ALWAYS;
    ds->front_compare = NVMTL_G2_MTL_CMP_ALWAYS;
    ds->back_compare = NVMTL_G2_MTL_CMP_ALWAYS;
    ds->front_read_mask = 0xFFu;
    ds->front_write_mask = 0xFFu;
    ds->back_read_mask = 0xFFu;
    ds->back_write_mask = 0xFFu;
}

static void g2_rt_capture_add_poison(nvmtl_g2_runtime_capture *cap, uint64_t va, uint64_t size)
{
    if (!cap || va == 0ull || size == 0ull) return;
    for (uint32_t i = 0; i < cap->n_poison; i++) {
        if (cap->poison[i].va == va && cap->poison[i].size == size) return;
    }
    if (cap->n_poison >= NVMTL_G2_RUNTIME_MAX_POISON) {
        cap->poison_overflow = 1;
        cap->ineligible_mask |= NVMTL_G2_FB_NULL_OR_MALFORMED;
        return;
    }
    cap->poison[cap->n_poison].va = va;
    cap->poison[cap->n_poison].size = size;
    cap->n_poison++;
}

nvmtl_g2_runtime_capture *nvmtl_g2_runtime_capture_create(void)
{
    nvmtl_g2_runtime_capture *cap = (nvmtl_g2_runtime_capture *)calloc(1, sizeof *cap);
    if (!cap) return NULL;
    cap->cur_pipe_idx = UINT32_MAX;
    g2_rt_ds_defaults(&cap->ds);
    cap->cull_mode = NVMTL_G2_MTL_CULL_NONE;
    cap->front_face_winding = NVMTL_G2_MTL_WINDING_CW;
    cap->depth_clip_mode = NVMTL_G2_MTL_CLIP_CLIP;
    for (uint32_t i = 0; i < NVMTL_G2_MAX_DRAWS; i++) cap->draw_pipe_idx[i] = UINT32_MAX;
    return cap;
}

void nvmtl_g2_runtime_capture_destroy(nvmtl_g2_runtime_capture *cap)
{
    if (!cap) return;
    for (uint32_t i = 0; i < cap->n_pipes; i++) {
        free(cap->pipes[i].vs_air);
        free(cap->pipes[i].ps_air);
    }
    for (uint32_t i = 0; i < cap->n_iosurf_leases; i++) {
        if (cap->iosurf_lease_caches[i] && cap->iosurf_leases[i].entry_id != 0ull)
            nvmtl_iosurface_vmidb_release(cap->iosurf_lease_caches[i], &cap->iosurf_leases[i]);
    }
    cap->n_iosurf_leases = 0u;
    free(cap);
}

void nvmtl_g2_runtime_capture_set_pass_info(nvmtl_g2_runtime_capture *cap,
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
    cap->color_attachment_count = color_attachment_count;
    cap->has_depth_attachment = has_depth_attachment ? 1 : 0;
    cap->has_stencil_attachment = has_stencil_attachment ? 1 : 0;
    cap->has_custom_sample_positions = has_custom_sample_positions ? 1 : 0;
    cap->rt_width = rt_width;
    cap->rt_height = rt_height;
    cap->rt_array_length = rt_array_length;
    cap->has_visibility_buf = has_visibility_buf ? 1 : 0;
    cap->has_prior_radv_encoder = has_prior_radv_encoder ? 1 : 0;

    if (color_attachment_count > NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS)
        cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_MRT;
    if (cap->has_custom_sample_positions || rt_array_length > 1u ||
        cap->has_visibility_buf || cap->has_prior_radv_encoder)
        cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((rt_width > NVMTL_GFX11_RT_MAX_DIM && rt_width != 0u) ||
        (rt_height > NVMTL_GFX11_RT_MAX_DIM && rt_height != 0u))
        cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_STATE;
}

static void g2_rt_capture_resolve_iosurface_vmidb(nvmtl_g2_runtime_capture *cap,
                                                  nvmtl_g1_surface_desc *surf);

void nvmtl_g2_runtime_capture_set_color_attachment(nvmtl_g2_runtime_capture *cap,
                                                   uint32_t index,
                                                   const nvmtl_g2_runtime_color_attachment *ca)
{
    if (!cap || cap->finalized) return;
    if (index >= NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS) {
        if (ca) cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_MRT;
        return;
    }
    if (!ca) {
        cap->has_color[index] = 0;
        memset(&cap->color[index], 0, sizeof cap->color[index]);
        return;
    }
    nvmtl_g2_runtime_color_attachment resolved = *ca;
    if (resolved.is_iosurface || resolved.iosurf.is_iosurface) {
        resolved.is_iosurface = 1;
        nvmtl_g1_surface_desc surf = resolved.iosurf;
        /* Never trust a caller-supplied synthetic VMID-B VA on an IOSurface. */
        surf.vmid_b_va = 0ull;
        if (!surf.is_iosurface ||
            surf.tiling != NVMTL_G1_TILING_LINEAR_IOSURFACE) {
            cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_STATE;
            resolved.gpu_va = 0ull;
            resolved.iosurf = surf;
        } else {
            g2_rt_capture_resolve_iosurface_vmidb(cap, &surf);
            if (surf.vmid_b_va == 0ull) {
                cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_STATE;
                resolved.gpu_va = 0ull;
                resolved.iosurf = surf;
            } else {
                resolved.gpu_va = surf.vmid_b_va;
                if (surf.row_pitch_bytes != 0u) resolved.pitch_bytes = surf.row_pitch_bytes;
                if (surf.width != 0u) resolved.width = surf.width;
                if (surf.height != 0u) resolved.height = surf.height;
                resolved.vmid_a_va = surf.vmid_a_va;
                resolved.vmid_a_bytes = surf.vmid_a_va ? surf.alloc_bytes : 0ull;
                resolved.iosurf = surf;
            }
        }
    }
    cap->has_color[index] = 1;
    cap->color[index] = resolved;
    if (resolved.vmid_a_va != 0ull && resolved.vmid_a_bytes != 0ull)
        g2_rt_capture_add_poison(cap, resolved.vmid_a_va, resolved.vmid_a_bytes);
    if (resolved.native_buf)
        nvmtl_g2_runtime_capture_add_native_buf(cap, resolved.native_buf,
                                                resolved.native_buf_va, resolved.native_buf_size);
    if (resolved.resolve_vmid_a_va != 0ull && resolved.resolve_vmid_a_bytes != 0ull)
        g2_rt_capture_add_poison(cap, resolved.resolve_vmid_a_va, resolved.resolve_vmid_a_bytes);
    if (resolved.resolve_native_buf)
        nvmtl_g2_runtime_capture_add_native_buf(cap, resolved.resolve_native_buf,
                                                resolved.resolve_native_buf_va,
                                                resolved.resolve_native_buf_size);
}

void nvmtl_g2_runtime_capture_set_depth_attachment(nvmtl_g2_runtime_capture *cap,
                                                   const nvmtl_g2_runtime_depth_attachment *da)
{
    if (!cap || cap->finalized) return;
    if (!da) {
        cap->has_depth = 0;
        memset(&cap->depth, 0, sizeof cap->depth);
        return;
    }
    cap->has_depth = da->present ? 1 : 0;
    cap->depth = *da;
    if (!da->present) return;
    if (da->z_vmid_a_va != 0ull && da->z_vmid_a_bytes != 0ull)
        g2_rt_capture_add_poison(cap, da->z_vmid_a_va, da->z_vmid_a_bytes);
    if (da->stencil_vmid_a_va != 0ull && da->stencil_vmid_a_bytes != 0ull)
        g2_rt_capture_add_poison(cap, da->stencil_vmid_a_va, da->stencil_vmid_a_bytes);
    if (da->z_native_buf)
        nvmtl_g2_runtime_capture_add_native_buf(cap, da->z_native_buf, da->z_native_buf_va, da->z_native_buf_size);
    if (da->stencil_native_buf)
        nvmtl_g2_runtime_capture_add_native_buf(cap, da->stencil_native_buf,
                                                da->stencil_native_buf_va, da->stencil_native_buf_size);
}

void nvmtl_g2_runtime_capture_set_pipeline(nvmtl_g2_runtime_capture *cap,
                                           const nvmtl_g2_runtime_pipeline *pipe,
                                           const char *vs_air,
                                           const char *ps_air)
{
    if (!cap || cap->finalized) return;
    if (!pipe) {
        cap->has_pipeline = 0;
        cap->cur_pipe_idx = UINT32_MAX;
        cap->ineligible_mask |= NVMTL_G2_FB_SHADER_COMPILE_REJECT;
        return;
    }
    if (pipe->has_tessellation || pipe->has_fbfetch || pipe->has_storage_write)
        cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if (pipe->sample_count != 1u && pipe->sample_count != 4u)
        cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_MSAA;
    if (pipe->color_attachment_count > NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS)
        cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_MRT;

    const char *vair = vs_air ? vs_air : "";
    const char *pair = ps_air ? ps_air : "";
    for (uint32_t i = 0; i < cap->n_pipes; i++) {
        if (memcmp(&cap->pipes[i].desc, pipe, sizeof *pipe) == 0 &&
            strcmp(cap->pipes[i].vs_air, vair) == 0 &&
            strcmp(cap->pipes[i].ps_air, pair) == 0) {
            cap->cur_pipe_idx = i;
            cap->has_pipeline = 1;
            return;
        }
    }
    if (cap->n_pipes >= NVMTL_G2_RUNTIME_MAX_PIPELINES) {
        cap->pipe_overflow = 1;
        cap->cur_pipe_idx = UINT32_MAX;
        cap->has_pipeline = 0;
        cap->ineligible_mask |= NVMTL_G2_FB_SHADER_COMPILE_REJECT;
        return;
    }
    char *vcopy = g2_rt_strdup(vair);
    char *pcopy = g2_rt_strdup(pair);
    if (!vcopy || !pcopy) {
        free(vcopy);
        free(pcopy);
        cap->cur_pipe_idx = UINT32_MAX;
        cap->has_pipeline = 0;
        cap->ineligible_mask |= NVMTL_G2_FB_SHADER_COMPILE_REJECT;
        return;
    }
    g2_rt_pipeline *e = &cap->pipes[cap->n_pipes];
    e->desc = *pipe;
    e->vs_air = vcopy;
    e->ps_air = pcopy;
    cap->cur_pipe_idx = cap->n_pipes;
    cap->has_pipeline = 1;
    cap->n_pipes++;
}

void nvmtl_g2_runtime_capture_set_depth_stencil(nvmtl_g2_runtime_capture *cap,
                                                const nvmtl_g2_runtime_depth_stencil *ds)
{
    if (!cap || cap->finalized) return;
    if (!ds) {
        g2_rt_ds_defaults(&cap->ds);
    } else {
        cap->ds = *ds;
    }
}

void nvmtl_g2_runtime_capture_set_stencil_reference(nvmtl_g2_runtime_capture *cap,
                                                    uint32_t front_ref, uint32_t back_ref)
{
    if (!cap || cap->finalized) return;
    cap->ds.front_reference = front_ref;
    cap->ds.back_reference = back_ref;
}

void nvmtl_g2_runtime_capture_set_viewport(nvmtl_g2_runtime_capture *cap,
                                           const nvmtl_g2_viewport_t *vp)
{
    if (!cap || !vp || cap->finalized) return;
    cap->viewport = *vp;
    cap->has_viewport = 1;
}

void nvmtl_g2_runtime_capture_set_scissor(nvmtl_g2_runtime_capture *cap,
                                          const nvmtl_g2_scissor_t *sc)
{
    if (!cap || !sc || cap->finalized) return;
    cap->scissor = *sc;
    cap->has_scissor = 1;
}

void nvmtl_g2_runtime_capture_set_cull_mode(nvmtl_g2_runtime_capture *cap, uint32_t cull_mode)
{
    if (!cap || cap->finalized) return;
    cap->cull_mode = cull_mode;
}

void nvmtl_g2_runtime_capture_set_front_facing_winding(nvmtl_g2_runtime_capture *cap, uint32_t winding)
{
    if (!cap || cap->finalized) return;
    cap->front_face_winding = winding;
}

void nvmtl_g2_runtime_capture_set_line_fill(nvmtl_g2_runtime_capture *cap, int line_fill)
{
    if (!cap || cap->finalized) return;
    cap->line_fill = line_fill ? 1 : 0;
    if (cap->line_fill) cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_STATE;
}

void nvmtl_g2_runtime_capture_set_depth_bias(nvmtl_g2_runtime_capture *cap, int enabled)
{
    if (!cap || cap->finalized) return;
    cap->depth_bias = enabled ? 1 : 0;
    if (cap->depth_bias) cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_STATE;
}

void nvmtl_g2_runtime_capture_set_depth_clip_mode(nvmtl_g2_runtime_capture *cap, uint32_t mode)
{
    if (!cap || cap->finalized) return;
    cap->depth_clip_mode = mode;
}

void nvmtl_g2_runtime_capture_set_blend_color(nvmtl_g2_runtime_capture *cap, const float rgba[4])
{
    if (!cap || !rgba || cap->finalized) return;
    memcpy(cap->blend_color, rgba, sizeof cap->blend_color);
    if (rgba[0] != 0.0f || rgba[1] != 0.0f || rgba[2] != 0.0f || rgba[3] != 0.0f)
        cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_STATE;
}

void nvmtl_g2_runtime_capture_set_vertex_buffer(nvmtl_g2_runtime_capture *cap,
                                                uint32_t slot,
                                                uint64_t va_b, uint64_t va_a,
                                                void *native_buf, uint64_t size,
                                                uint64_t offset, uint32_t stride)
{
    if (!cap || cap->finalized) return;
    if (slot >= NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS) {
        if (va_b != 0ull || va_a != 0ull || native_buf || size != 0ull) {
            cap->buf_oob = 1u;
            cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_STATE;
        }
        return;
    }
    g2_rt_buf_slot *s = &cap->vbufs[slot];
    if (va_b == 0ull && va_a == 0ull && !native_buf && size == 0ull && offset == 0ull && stride == 0u) {
        memset(s, 0, sizeof *s);
        cap->vbuf_mask &= ~(1u << slot);
        return;
    }
    s->va_b = va_b;
    s->va_a = va_a;
    s->native_buf = native_buf;
    s->size = size;
    s->offset = offset;
    s->stride = stride;
    cap->vbuf_mask |= (1u << slot);
    if (va_a != 0ull && size != 0ull) {
        const uint64_t psz = (offset < size) ? (size - offset) : size;
        g2_rt_capture_add_poison(cap, va_a, psz);
    }
    if (native_buf) {
        const uint64_t base_va = (va_b >= offset) ? (va_b - offset) : va_b;
        nvmtl_g2_runtime_capture_add_native_buf(cap, native_buf, base_va, size);
    }
}

void nvmtl_g2_runtime_capture_set_vertex_stride(nvmtl_g2_runtime_capture *cap,
                                                uint32_t slot, uint32_t stride)
{
    if (!cap || cap->finalized) return;
    if (slot >= NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS) {
        if (stride != 0u) cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_STATE;
        return;
    }
    cap->vbufs[slot].stride = stride;
}

void nvmtl_g2_runtime_capture_set_fragment_buffer(nvmtl_g2_runtime_capture *cap,
                                                  uint32_t slot,
                                                  uint64_t va_b, uint64_t va_a,
                                                  void *native_buf, uint64_t size,
                                                  uint64_t offset)
{
    if (!cap || cap->finalized) return;
    if (slot >= NVMTL_G2_RUNTIME_MAX_FRAGMENT_BUFFERS) {
        if (va_b != 0ull || va_a != 0ull || native_buf || size != 0ull) {
            cap->buf_oob = 1u;
            cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_STATE;
        }
        return;
    }
    g2_rt_buf_slot *s = &cap->fbufs[slot];
    if (va_b == 0ull && va_a == 0ull && !native_buf && size == 0ull && offset == 0ull) {
        memset(s, 0, sizeof *s);
        cap->fbuf_mask &= ~(1u << slot);
        return;
    }
    s->va_b = va_b;
    s->va_a = va_a;
    s->native_buf = native_buf;
    s->size = size;
    s->offset = offset;
    cap->fbuf_mask |= (1u << slot);
    if (va_a != 0ull && size != 0ull) {
        const uint64_t psz = (offset < size) ? (size - offset) : size;
        g2_rt_capture_add_poison(cap, va_a, psz);
    }
    if (native_buf) {
        const uint64_t base_va = (va_b >= offset) ? (va_b - offset) : va_b;
        nvmtl_g2_runtime_capture_add_native_buf(cap, native_buf, base_va, size);
    }
}

/* ---- Wave 7C / P10-3b: Fragment Textures/Samplers + Selector-23 IOSurface VMID-B Leases ---------- */

static nvmtl_iosurface_vmidb_cache *g_g2_iosurf_vmidb_cache = NULL;

void nvmtl_g2_runtime_set_iosurface_vmidb_cache(nvmtl_iosurface_vmidb_cache *cache)
{
    __atomic_store_n(&g_g2_iosurf_vmidb_cache, cache, __ATOMIC_RELEASE);
}

nvmtl_iosurface_vmidb_cache *nvmtl_g2_runtime_get_iosurface_vmidb_cache(void)
{
    return __atomic_load_n(&g_g2_iosurf_vmidb_cache, __ATOMIC_ACQUIRE);
}

void nvmtl_g2_runtime_capture_set_iosurface_vmidb_cache(nvmtl_g2_runtime_capture *cap,
                                                        nvmtl_iosurface_vmidb_cache *cache)
{
    if (!cap || cap->finalized) return;
    cap->iosurf_cache_override = cache;
}

static void g2_rt_capture_resolve_iosurface_vmidb(nvmtl_g2_runtime_capture *cap,
                                                  nvmtl_g1_surface_desc *surf)
{
    if (!cap || !surf || !surf->is_iosurface) return;
    surf->vmid_b_va = 0ull;
    if (surf->tiling != NVMTL_G1_TILING_LINEAR_IOSURFACE) {
        cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
        return;
    }
    nvmtl_iosurface_vmidb_cache *cache = cap->iosurf_cache_override
                                             ? cap->iosurf_cache_override
                                             : nvmtl_g2_runtime_get_iosurface_vmidb_cache();
    if (!cache) return; /* fail-closed: no selector-23 import cache attached */

    nvmtl_iosurface_vmidb_desc idesc;
    nvmtl_iosurface_vmidb_desc_from_g1_surface(surf, &idesc);
    nvmtl_iosurface_vmidb_lease lease;
    uint64_t fb_mask = NVMTL_G1_FB_NONE;
    const nvmtl_iosurface_vmidb_status st = nvmtl_iosurface_vmidb_acquire(cache, &idesc, &lease, &fb_mask);
    if (st != NVMTL_IOSURF_VMIDB_OK || lease.gpu_va == 0ull) {
        surf->vmid_b_va = 0ull;
        cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
        return;
    }
    for (uint32_t i = 0u; i < cap->n_iosurf_leases; i++) {
        if (cap->iosurf_lease_caches[i] == cache &&
            cap->iosurf_leases[i].entry_id == lease.entry_id) {
            nvmtl_iosurface_vmidb_release(cache, &lease);
            surf->vmid_b_va = cap->iosurf_leases[i].gpu_va;
            return;
        }
    }
    if (cap->n_iosurf_leases >= NVMTL_G2_RUNTIME_MAX_IOSURF_LEASES) {
        nvmtl_iosurface_vmidb_release(cache, &lease);
        surf->vmid_b_va = 0ull;
        cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
        return;
    }
    cap->iosurf_lease_caches[cap->n_iosurf_leases] = cache;
    cap->iosurf_leases[cap->n_iosurf_leases] = lease;
    cap->n_iosurf_leases++;
    surf->vmid_b_va = lease.gpu_va;
}

void nvmtl_g2_runtime_capture_set_frag_texture(nvmtl_g2_runtime_capture *cap,
                                               uint32_t slot,
                                               const nvmtl_g1_surface_desc *surf)
{
    if (!cap || cap->finalized) return;
    if (slot >= NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES) {
        if (surf) {
            cap->frag_tex_oob = 1;
            cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
        }
        return;
    }
    if (surf) {
        nvmtl_g1_surface_desc s = *surf;
        if (s.is_iosurface) g2_rt_capture_resolve_iosurface_vmidb(cap, &s);
        cap->frag_tex[slot] = s;
        cap->has_frag_tex[slot] = 1;
        cap->frag_tex_mask |= (1u << slot);
        if (s.vmid_a_va != 0ull && s.alloc_bytes != 0ull)
            g2_rt_capture_add_poison(cap, s.vmid_a_va, s.alloc_bytes);
    } else {
        memset(&cap->frag_tex[slot], 0, sizeof cap->frag_tex[slot]);
        cap->has_frag_tex[slot] = 0;
        cap->frag_tex_mask &= ~(1u << slot);
    }
}

void nvmtl_g2_runtime_capture_set_frag_sampler(nvmtl_g2_runtime_capture *cap,
                                               uint32_t slot,
                                               const nvmtl_g1_sampler_desc *samp)
{
    if (!cap || cap->finalized) return;
    if (slot >= NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS) {
        if (samp) {
            cap->frag_samp_oob = 1;
            cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
        }
        return;
    }
    if (samp) {
        cap->frag_samp[slot] = *samp;
        cap->has_frag_samp[slot] = 1;
        cap->frag_samp_mask |= (1u << slot);
    } else {
        memset(&cap->frag_samp[slot], 0, sizeof cap->frag_samp[slot]);
        cap->has_frag_samp[slot] = 0;
        cap->frag_samp_mask &= ~(1u << slot);
    }
}

uint32_t nvmtl_g2_runtime_capture_iosurface_lease_count(const nvmtl_g2_runtime_capture *cap)
{
    return cap ? cap->n_iosurf_leases : 0u;
}

int nvmtl_g2_runtime_capture_iosurface_lease_at(const nvmtl_g2_runtime_capture *cap, uint32_t idx,
                                                nvmtl_iosurface_vmidb_cache **cache_out,
                                                nvmtl_iosurface_vmidb_lease *lease_out)
{
    if (!cap || idx >= cap->n_iosurf_leases) return -1;
    if (cache_out) *cache_out = cap->iosurf_lease_caches[idx];
    if (lease_out) *lease_out = cap->iosurf_leases[idx];
    return 0;
}

void nvmtl_g2_runtime_capture_note_color_store_action(nvmtl_g2_runtime_capture *cap,
                                                      uint32_t index, uint32_t raw_store_action)
{
    if (!cap || cap->finalized) return;
    if (index >= NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS) return;
    if (!cap->has_color[index]) return;
    cap->color[index].store_action = raw_store_action;
    if (raw_store_action != NVMTL_G2_MTL_STORE_DONT_CARE &&
        raw_store_action != NVMTL_G2_MTL_STORE_STORE &&
        raw_store_action != NVMTL_G2_MTL_STORE_MULTISAMPLE_RESOLVE &&
        raw_store_action != NVMTL_G2_MTL_STORE_STORE_AND_MULTISAMPLE_RESOLVE)
        cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_STATE;
}

void nvmtl_g2_runtime_capture_note_depth_store_action(nvmtl_g2_runtime_capture *cap,
                                                      uint32_t raw_store_action)
{
    if (!cap || cap->finalized || !cap->has_depth) return;
    cap->depth.store_action = raw_store_action;
    if (raw_store_action != NVMTL_G2_MTL_STORE_DONT_CARE &&
        raw_store_action != NVMTL_G2_MTL_STORE_STORE)
        cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_STATE;
}

void nvmtl_g2_runtime_capture_note_stencil_store_action(nvmtl_g2_runtime_capture *cap,
                                                        uint32_t raw_store_action)
{
    if (!cap || cap->finalized || !cap->has_depth) return;
    cap->depth.stencil_store_action = raw_store_action;
    if (raw_store_action != NVMTL_G2_MTL_STORE_DONT_CARE &&
        raw_store_action != NVMTL_G2_MTL_STORE_STORE)
        cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_STATE;
}

void nvmtl_g2_runtime_capture_note_visibility_or_counter(nvmtl_g2_runtime_capture *cap,
                                                         int is_visibility, int is_counter)
{
    if (!cap || cap->finalized) return;
    if (is_visibility) cap->has_visibility_buf = 1;
    if (is_visibility || is_counter)
        cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_STATE;
}

void nvmtl_g2_runtime_capture_note_ineligible(nvmtl_g2_runtime_capture *cap, uint64_t fallback_mask)
{
    if (!cap || cap->finalized || fallback_mask == NVMTL_G2_FB_NONE) return;
    cap->ineligible_mask |= fallback_mask;
}

void nvmtl_g2_runtime_capture_add_native_buf(nvmtl_g2_runtime_capture *cap,
                                             void *native_buf, uint64_t va, uint64_t size)
{
    if (!cap || !native_buf || cap->finalized) return;
    for (uint32_t i = 0; i < cap->n_native_bufs; i++) {
        if (cap->native_bufs[i].nb == native_buf) return;
    }
    if (cap->n_native_bufs >= NVMTL_G2_RUNTIME_MAX_NATIVE_BUFS) {
        cap->native_buf_overflow = 1;
        cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_STATE;
        return;
    }
    cap->native_bufs[cap->n_native_bufs].nb = native_buf;
    cap->native_bufs[cap->n_native_bufs].va = va;
    cap->native_bufs[cap->n_native_bufs].size = size;
    cap->n_native_bufs++;
}

void nvmtl_g2_runtime_capture_record_draw(nvmtl_g2_runtime_capture *cap,
                                          const nvmtl_g2_runtime_draw_desc *draw)
{
    if (!cap || cap->finalized) return;
    if (!draw) {
        cap->ineligible_mask |= NVMTL_G2_FB_NULL_OR_MALFORMED;
        return;
    }
    if (cap->draw_overflow || cap->draw_count >= NVMTL_G2_MAX_DRAWS) {
        cap->draw_overflow = 1;
        cap->ineligible_mask |= NVMTL_G2_FB_NULL_OR_MALFORMED;
        return;
    }
    const uint32_t idx = cap->draw_count;
    cap->draws[idx] = *draw;

    g2_rt_fixed_snapshot snap;
    memset(&snap, 0, sizeof snap);
    snap.cull_mode = cap->cull_mode;
    snap.front_face_winding = cap->front_face_winding;
    snap.line_fill = cap->line_fill;
    snap.depth_bias = cap->depth_bias;
    snap.depth_clip_mode = cap->depth_clip_mode;
    snap.has_viewport = cap->has_viewport;
    if (cap->has_viewport) snap.viewport = cap->viewport;
    snap.has_scissor = cap->has_scissor;
    if (cap->has_scissor) snap.scissor = cap->scissor;
    snap.ds = cap->ds;
    cap->draw_fixed[idx] = snap;

    uint32_t pi = UINT32_MAX;
    if (cap->has_pipeline && cap->cur_pipe_idx < cap->n_pipes) {
        pi = cap->cur_pipe_idx;
    } else {
        cap->ineligible_mask |= NVMTL_G2_FB_SHADER_COMPILE_REJECT;
    }
    /* Wave 10 W10-NM1: a pass may switch pipelines between draws; each draw records its own pipeline. */
    cap->draw_pipe_idx[idx] = pi;

    memset(cap->draw_vs_bufs[idx], 0, sizeof cap->draw_vs_bufs[idx]);
    memset(cap->draw_ps_bufs[idx], 0, sizeof cap->draw_ps_bufs[idx]);
    cap->draw_vs_buf_mask[idx] = cap->vbuf_mask;
    cap->draw_ps_buf_mask[idx] = cap->fbuf_mask;
    for (uint32_t s = 0u; s < NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS; s++) {
        if ((cap->vbuf_mask & (1u << s)) != 0u) cap->draw_vs_bufs[idx][s] = cap->vbufs[s];
    }
    for (uint32_t s = 0u; s < NVMTL_G2_RUNTIME_MAX_FRAGMENT_BUFFERS; s++) {
        if ((cap->fbuf_mask & (1u << s)) != 0u) cap->draw_ps_bufs[idx][s] = cap->fbufs[s];
    }
    cap->draw_vs_ubo_va[idx] = ((cap->vbuf_mask & 1u) != 0u) ? cap->vbufs[0].va_b : 0ull;
    cap->draw_ps_ubo_va[idx] = ((cap->fbuf_mask & 1u) != 0u) ? cap->fbufs[0].va_b : 0ull;

    if (draw->indirect || draw->tessellation)
        cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if (draw->mtl_prim_type != NVMTL_G2_MTL_PRIM_POINT &&
        draw->mtl_prim_type != NVMTL_G2_MTL_PRIM_LINE &&
        draw->mtl_prim_type != NVMTL_G2_MTL_PRIM_TRIANGLE &&
        draw->mtl_prim_type != NVMTL_G2_MTL_PRIM_TRIANGLE_STRIP)
        cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if (draw->indexed && draw->mtl_index_type != NVMTL_G2_MTL_INDEX_UINT16 &&
        draw->mtl_index_type != NVMTL_G2_MTL_INDEX_UINT32)
        cap->ineligible_mask |= NVMTL_G2_FB_UNSUPPORTED_STATE;

    if (draw->indexed && draw->ibo_native_buf) {
        const uint64_t base_va = (draw->ibo_va_b >= draw->ibo_offset)
                                     ? (draw->ibo_va_b - draw->ibo_offset)
                                     : draw->ibo_va_b;
        nvmtl_g2_runtime_capture_add_native_buf(cap, draw->ibo_native_buf, base_va, draw->ibo_buf_size);
    }
    if (draw->ibo_va_a != 0ull && draw->ibo_buf_size != 0ull) {
        const uint64_t psz = (draw->ibo_offset < draw->ibo_buf_size)
                                 ? (draw->ibo_buf_size - draw->ibo_offset)
                                 : draw->ibo_buf_size;
        g2_rt_capture_add_poison(cap, draw->ibo_va_a, psz);
    }

    cap->draw_count++;
}

void nvmtl_g2_runtime_capture_end(nvmtl_g2_runtime_capture *cap)
{
    if (!cap || cap->finalized) return;
    cap->finalized = 1;
}

int nvmtl_g2_runtime_capture_has_draws(const nvmtl_g2_runtime_capture *cap)
{
    return cap && cap->draw_count > 0u;
}

size_t nvmtl_g2_runtime_capture_aux_bytes_needed(const nvmtl_g2_runtime_capture *cap)
{
    if (!cap || cap->draw_overflow) return 0u;
    size_t need = 0u;
    for (uint32_t i = 0u; i < cap->draw_count; i++) {
        const uint32_t pidx = cap->draw_pipe_idx[i];
        if (pidx >= cap->n_pipes) continue;
        const nvmtl_g2_runtime_pipeline *pd = &cap->pipes[pidx].desc;
        if (pd->vertex_attr_count > 0u || pd->has_vertex_descriptor)
            need += NVMTL_G2_RUNTIME_VIN_TABLE_BYTES + NVMTL_G2_RUNTIME_VBO_TABLE_BYTES;
    }
    return need;
}

uint64_t nvmtl_g2_runtime_capture_ineligible_mask(const nvmtl_g2_runtime_capture *cap)
{
    return cap ? cap->ineligible_mask : NVMTL_G2_FB_NULL_OR_MALFORMED;
}

uint32_t nvmtl_g2_runtime_capture_native_buf_count(const nvmtl_g2_runtime_capture *cap)
{
    return cap ? cap->n_native_bufs : 0u;
}

int nvmtl_g2_runtime_capture_native_buf_at(const nvmtl_g2_runtime_capture *cap, uint32_t idx,
                                           void **native_buf, uint64_t *va, uint64_t *size)
{
    if (!cap || idx >= cap->n_native_bufs) return -1;
    if (native_buf) *native_buf = cap->native_bufs[idx].nb;
    if (va) *va = cap->native_bufs[idx].va;
    if (size) *size = cap->native_bufs[idx].size;
    return 0;
}

int nvmtl_g2_runtime_capture_poison(const nvmtl_g2_runtime_capture *cap,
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

int nvmtl_g2_runtime_capture_surface_usage(const nvmtl_g2_runtime_capture *cap,
                                           nvmtl_g2_runtime_surface_usage *out)
{
    if (!cap || !out) return -1;
    memset(out, 0, sizeof *out);
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS; i++) {
        if (!cap->has_color[i]) continue;
        const nvmtl_g2_runtime_color_attachment *ca = &cap->color[i];
        out->color_va[n] = ca->gpu_va;
        const uint64_t span = (ca->height > 0u && ca->pitch_bytes > 0u)
                                  ? ((uint64_t)ca->height * (uint64_t)ca->pitch_bytes)
                                  : ca->native_buf_size;
        out->color_bytes[n] = span;
        out->color_width[n] = ca->width;
        out->color_height[n] = ca->height;
        out->color_pitch_bytes[n] = ca->pitch_bytes;
        out->color_format[n] = ca->format;
        n++;
    }
    out->color_count = n;
    if (cap->has_depth && cap->depth.present) {
        out->has_depth = (cap->depth.z_gpu_va != 0ull || cap->has_depth_attachment) ? 1 : 0;
        out->has_stencil = (cap->depth.stencil_gpu_va != 0ull || cap->has_stencil_attachment) ? 1 : 0;
        out->depth_va = cap->depth.z_gpu_va;
        out->depth_bytes = cap->depth.z_native_buf_size;
        out->stencil_va = cap->depth.stencil_gpu_va;
        out->stencil_bytes = cap->depth.stencil_native_buf_size;
    }
    for (uint32_t s = 0u; s < NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES; s++) {
        if ((cap->frag_tex_mask & (1u << s)) == 0u) continue;
        const nvmtl_g1_surface_desc *ts = &cap->frag_tex[s];
        if (ts->vmid_b_va == 0ull) continue;
        uint64_t span = ts->alloc_bytes;
        if (span == 0ull && ts->row_pitch_bytes != 0u && ts->height != 0u)
            span = (uint64_t)ts->row_pitch_bytes * (uint64_t)ts->height;
        if (span == 0ull) continue;
        int dup = 0;
        for (uint32_t k = 0u; k < out->sampled_count; k++) {
            if (out->sampled_va[k] == ts->vmid_b_va && out->sampled_bytes[k] == span) { dup = 1; break; }
        }
        if (!dup && out->sampled_count < (uint32_t)(sizeof(out->sampled_va) / sizeof(out->sampled_va[0]))) {
            out->sampled_va[out->sampled_count] = ts->vmid_b_va;
            out->sampled_bytes[out->sampled_count] = span;
            out->sampled_count++;
        }
    }
    return 0;
}

int nvmtl_g2_runtime_capture_color0_info(const nvmtl_g2_runtime_capture *cap,
                                         uint32_t *width_out,
                                         uint32_t *height_out,
                                         uint32_t *pitch_bytes_out,
                                         uint32_t *mtl_format_out,
                                         uint32_t *load_action_out,
                                         uint64_t *gpu_va_out,
                                         void **native_buf_out)
{
    if (!cap || !cap->has_color[0]) return -1;
    const nvmtl_g2_runtime_color_attachment *ca = &cap->color[0];
    if (width_out) *width_out = ca->width;
    if (height_out) *height_out = ca->height;
    if (pitch_bytes_out) *pitch_bytes_out = ca->pitch_bytes;
    if (mtl_format_out) *mtl_format_out = ca->format;
    if (load_action_out) *load_action_out = ca->load_action;
    if (gpu_va_out) *gpu_va_out = ca->gpu_va;
    if (native_buf_out) *native_buf_out = ca->native_buf;
    return 0;
}

int nvmtl_g2_runtime_capture_override_color0_va(nvmtl_g2_runtime_capture *cap,
                                                uint64_t shadow_gpu_va)
{
    if (!cap || !cap->has_color[0]) return -1;
    if (shadow_gpu_va == 0ull || (shadow_gpu_va & 255ull) != 0ull) return -1;
    /* Never bypass fail-closed checks: only redirect an already valid VMID-B target. */
    if (cap->color[0].gpu_va == 0ull) return -1;
    cap->color[0].gpu_va = shadow_gpu_va;
    return 0;
}

/* ---- GFX11 G2 Invariant Validator ------------------------------------------------------------------------------- */

#define G2_RT_MAX_EXP 192u

typedef struct {
    uint32_t reg;
    uint32_t val;
    uint8_t  kind; /* 0 context, 1 sh, 2 uconfig, 3 uconfig idx=1, 4 uconfig idx=2 */
} g2_rt_exp_reg;

typedef struct {
    g2_rt_exp_reg e[G2_RT_MAX_EXP];
    uint8_t  seen[G2_RT_MAX_EXP];
    uint32_t last[G2_RT_MAX_EXP];
    uint32_t n;
} g2_rt_exp_tbl;

static int g2_rt_tbl_add(g2_rt_exp_tbl *t, uint8_t kind, uint32_t reg, uint32_t val)
{
    if (!t || t->n >= G2_RT_MAX_EXP) return -1;
    t->e[t->n].kind = kind;
    t->e[t->n].reg = reg;
    t->e[t->n].val = val;
    t->seen[t->n] = 0;
    t->last[t->n] = 0u;
    t->n++;
    return 0;
}

static int g2_rt_tbl_find(const g2_rt_exp_tbl *t, uint8_t kind, uint32_t reg)
{
    if (!t) return -1;
    for (uint32_t i = 0; i < t->n; i++) {
        if (t->e[i].kind == kind && t->e[i].reg == reg) return (int)i;
    }
    return -1;
}

static int g2_rt_tbl_all_match(const g2_rt_exp_tbl *t)
{
    if (!t) return 0;
    for (uint32_t i = 0; i < t->n; i++) {
        if (!t->seen[i] || t->last[i] != t->e[i].val) return 0;
    }
    return 1;
}

static void g2_rt_encode_blend(nvmtl_g2_blend_mode_t blend, uint32_t *out_cb_blend, uint32_t *out_sx_opt)
{
    switch (blend) {
    case NVMTL_G2_BLEND_PREMUL_SRCOVER:
        *out_cb_blend = NVMTL_S_028780_COLOR_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
                        NVMTL_S_028780_COLOR_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                        NVMTL_S_028780_COLOR_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
                        NVMTL_S_028780_ALPHA_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
                        NVMTL_S_028780_ALPHA_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                        NVMTL_S_028780_ALPHA_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
                        NVMTL_S_028780_SEPARATE_ALPHA_BLEND(1u) |
                        NVMTL_S_028780_ENABLE(1u);
        *out_sx_opt = NVMTL_S_028760_COLOR_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                      NVMTL_S_028760_COLOR_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
                      NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD) |
                      NVMTL_S_028760_ALPHA_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                      NVMTL_S_028760_ALPHA_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
                      NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD);
        break;
    case NVMTL_G2_BLEND_SRC_ALPHA_OVER:
        *out_cb_blend = NVMTL_S_028780_COLOR_SRCBLEND(NVMTL_V_028780_BLEND_SRC_ALPHA) |
                        NVMTL_S_028780_COLOR_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                        NVMTL_S_028780_COLOR_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
                        NVMTL_S_028780_ALPHA_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
                        NVMTL_S_028780_ALPHA_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                        NVMTL_S_028780_ALPHA_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
                        NVMTL_S_028780_SEPARATE_ALPHA_BLEND(1u) |
                        NVMTL_S_028780_ENABLE(1u);
        *out_sx_opt = NVMTL_S_028760_COLOR_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A1_IGNORE_A0) |
                      NVMTL_S_028760_COLOR_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
                      NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD) |
                      NVMTL_S_028760_ALPHA_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                      NVMTL_S_028760_ALPHA_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
                      NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD);
        break;
    case NVMTL_G2_BLEND_ADDITIVE:
        *out_cb_blend = NVMTL_S_028780_COLOR_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
                        NVMTL_S_028780_COLOR_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                        NVMTL_S_028780_COLOR_DESTBLEND(NVMTL_V_028780_BLEND_ONE) |
                        NVMTL_S_028780_ALPHA_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
                        NVMTL_S_028780_ALPHA_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                        NVMTL_S_028780_ALPHA_DESTBLEND(NVMTL_V_028780_BLEND_ONE) |
                        NVMTL_S_028780_SEPARATE_ALPHA_BLEND(1u) |
                        NVMTL_S_028780_ENABLE(1u);
        *out_sx_opt = NVMTL_S_028760_COLOR_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                      NVMTL_S_028760_COLOR_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                      NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD) |
                      NVMTL_S_028760_ALPHA_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                      NVMTL_S_028760_ALPHA_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                      NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD);
        break;
    case NVMTL_G2_BLEND_OPAQUE:
    default:
        *out_cb_blend = 0u;
        *out_sx_opt = NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_BLEND_DISABLED) |
                      NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_BLEND_DISABLED);
        break;
    }
}

typedef struct {
    g2_rt_exp_tbl tbl;
    uint32_t vs_ud[NVMTL_GFX11_MAX_USER_SGPRS];
    uint32_t vs_ud_n;
    uint32_t ps_ud[NVMTL_GFX11_MAX_USER_SGPRS];
    uint32_t ps_ud_n;
    uint32_t ps_cntl[NVMTL_G2_MAX_PS_INPUT_CNTL];
    uint32_t ps_cntl_n;
    uint32_t ud_gs_last[NVMTL_GFX11_MAX_USER_SGPRS];
    uint32_t ud_gs_seen;
    uint32_t ud_ps_last[NVMTL_GFX11_MAX_USER_SGPRS];
    uint32_t ud_ps_seen;
    uint32_t cntl_last[NVMTL_G2_MAX_PS_INPUT_CNTL];
    uint32_t cntl_seen;
} g2_rt_draw_exp;

static int g2_rt_build_draw_exp(const nvmtl_g2_pass_desc_t *pass, const nvmtl_g2_draw_t *d,
                                g2_rt_draw_exp *de, const char **err)
{
    memset(de, 0, sizeof *de);
    if (!pass || !d) { if (err) *err = "null draw descriptor"; return -1; }

    const uint32_t vs_ud_max = NVMTL_GFX11_MAX_USER_SGPRS;
    if (d->vs.user_sgpr_count > vs_ud_max || d->vs.vs_param_exports > 32u ||
        d->vbo_count > NVMTL_G2_MAX_VBOS || d->ps.user_sgpr_count > vs_ud_max ||
        d->ps.n_ps_input_cntl > NVMTL_G2_MAX_PS_INPUT_CNTL) {
        if (err) *err = "invalid per-draw metadata bounds";
        return -1;
    }

    /* VS user SGPR layout identical to nvmtl_g2_emit_pass() (Wave 10 W10-NM1 multi-buffer). */
    const uint32_t vs_nb = (d->vs.n_buffers > 0u) ? d->vs.n_buffers
                              : ((d->vs.ubo_va != 0ull) ? 1u : 0u);
    for (uint32_t b = 0u; b < vs_nb && de->vs_ud_n + 2u <= vs_ud_max; b++) {
        const uint64_t va = (d->vs.n_buffers > 0u) ? d->vs.buffer_vas[b] : d->vs.ubo_va;
        de->vs_ud[de->vs_ud_n++] = (uint32_t)(va & 0xFFFFFFFFull);
        de->vs_ud[de->vs_ud_n++] = (uint32_t)(va >> 32);
    }
    if (d->vs.vs_param_exports > 0u) {
        uint32_t attr_v[4];
        if (nvmtl_g2_build_attr_ring_vdesc(pass->attr_ring_va, pass->attr_ring_bytes,
                                           d->vs.vs_param_exports, attr_v) != NVMTL_G2_OK) {
            if (err) *err = "invalid attr ring V# metadata";
            return -1;
        }
        const uint32_t off = 2u * vs_nb;
        if (off + 4u > vs_ud_max) { if (err) *err = "VS user SGPR attr-ring overflow"; return -1; }
        memcpy(&de->vs_ud[off], attr_v, sizeof attr_v);
        de->vs_ud_n = off + 4u;
    }
    if (d->vs.vin_table_va != 0ull) {
        if (de->vs_ud_n + 2u > vs_ud_max) { if (err) *err = "VS user SGPR vin-table overflow"; return -1; }
        de->vs_ud[de->vs_ud_n++] = (uint32_t)(d->vs.vin_table_va & 0xFFFFFFFFull);
        de->vs_ud[de->vs_ud_n++] = (uint32_t)(d->vs.vin_table_va >> 32);
    }
    if (d->vbo_count > 0u) {
        if (d->vbo_table_va != 0ull) {
            if (de->vs_ud_n + 2u <= vs_ud_max) {
                de->vs_ud[de->vs_ud_n++] = (uint32_t)(d->vbo_table_va & 0xFFFFFFFFull);
                de->vs_ud[de->vs_ud_n++] = (uint32_t)(d->vbo_table_va >> 32);
            }
        } else {
            const uint32_t inline_max = (vs_ud_max - de->vs_ud_n) / 4u;
            const uint32_t n_inline = (d->vbo_count < inline_max) ? d->vbo_count : inline_max;
            for (uint32_t v = 0u; v < n_inline; v++) {
                uint32_t vdesc[4];
                if (nvmtl_g2_build_vbo_vdesc(&d->vbos[v], vdesc) != NVMTL_G2_OK) {
                    if (err) *err = "invalid VBO V# descriptor metadata";
                    return -1;
                }
                memcpy(&de->vs_ud[de->vs_ud_n], vdesc, sizeof vdesc);
                de->vs_ud_n += 4u;
            }
        }
    }
    if (de->vs_ud_n + 2u <= vs_ud_max) {
        de->vs_ud[de->vs_ud_n++] = (uint32_t)d->base_vertex;
        de->vs_ud[de->vs_ud_n++] = d->first_instance;
    }
    if (d->vs.user_sgpr_count > de->vs_ud_n) de->vs_ud_n = d->vs.user_sgpr_count;

    /* PS user data layout identical to nvmtl_g2_emit_pass() (Wave 10 W10-NM1 multi-buffer + Set-0). */
    const uint32_t ps_nb = (d->ps.n_buffers > 0u) ? d->ps.n_buffers
                              : ((d->ps.ubo_va != 0ull) ? 1u : 0u);
    const int ps_tex = d->ps_uses_textures ? 1 : 0;
    if (ps_nb > 0u || d->ps.user_sgpr_count > 0u || ps_tex) {
        de->ps_ud_n = d->ps.user_sgpr_count;
        for (uint32_t b = 0u; b < ps_nb && (b * 2u + 1u) < vs_ud_max; b++) {
            const uint64_t va = (d->ps.n_buffers > 0u) ? d->ps.buffer_vas[b] : d->ps.ubo_va;
            de->ps_ud[b * 2u] = (uint32_t)(va & 0xFFFFFFFFull);
            de->ps_ud[b * 2u + 1u] = (uint32_t)(va >> 32);
            if (de->ps_ud_n < b * 2u + 2u) de->ps_ud_n = b * 2u + 2u;
        }
        if (ps_tex) {
            const uint32_t off = ps_nb * 2u;
            if (off + 2u > vs_ud_max) { if (err) *err = "PS Set-0 BDA overflow"; return -1; }
            de->ps_ud[off] = (uint32_t)(pass->set0_table_va & 0xFFFFFFFFull);
            de->ps_ud[off + 1u] = (uint32_t)(pass->set0_table_va >> 32);
            if (de->ps_ud_n < off + 2u) de->ps_ud_n = off + 2u;
        }
    }
    de->ps_cntl_n = d->ps.n_ps_input_cntl;
    for (uint32_t i = 0; i < de->ps_cntl_n; i++) de->ps_cntl[i] = d->ps.ps_input_cntl[i];

    g2_rt_exp_tbl *t = &de->tbl;
    int rc = 0;
    /* VS per-draw registers */
    rc |= g2_rt_tbl_add(t, 1u, NVMTL_R_00B320_SPI_SHADER_PGM_LO_ES, (uint32_t)(d->vs.isa_va >> 8));
    rc |= g2_rt_tbl_add(t, 1u, NVMTL_R_00B324_SPI_SHADER_PGM_HI_ES, (uint32_t)((d->vs.isa_va >> 40) & 0xFFu));
    rc |= g2_rt_tbl_add(t, 1u, NVMTL_R_00B228_SPI_SHADER_PGM_RSRC1_GS, d->vs.rsrc1);
    rc |= g2_rt_tbl_add(t, 1u, NVMTL_R_00B22C_SPI_SHADER_PGM_RSRC2_GS, d->vs.rsrc2);
    rc |= g2_rt_tbl_add(t, 1u, NVMTL_R_00B21C_SPI_SHADER_PGM_RSRC3_GS, d->vs.rsrc3);
    rc |= g2_rt_tbl_add(t, 1u, NVMTL_R_00B204_SPI_SHADER_PGM_RSRC4_GS, d->vs.rsrc4);
    rc |= g2_rt_tbl_add(t, 1u, NVMTL_R_00B200_SPI_SHADER_PGM_CHKSUM_GS, 0u);
    /* PS per-draw registers */
    rc |= g2_rt_tbl_add(t, 1u, NVMTL_R_00B020_SPI_SHADER_PGM_LO_PS, (uint32_t)(d->ps.isa_va >> 8));
    rc |= g2_rt_tbl_add(t, 1u, NVMTL_R_00B024_SPI_SHADER_PGM_HI_PS, (uint32_t)((d->ps.isa_va >> 40) & 0xFFu));
    rc |= g2_rt_tbl_add(t, 1u, NVMTL_R_00B028_SPI_SHADER_PGM_RSRC1_PS, d->ps.rsrc1);
    rc |= g2_rt_tbl_add(t, 1u, NVMTL_R_00B02C_SPI_SHADER_PGM_RSRC2_PS, d->ps.rsrc2);
    rc |= g2_rt_tbl_add(t, 1u, NVMTL_R_00B01C_SPI_SHADER_PGM_RSRC3_PS, d->ps.rsrc3);
    rc |= g2_rt_tbl_add(t, 1u, NVMTL_R_00B004_SPI_SHADER_PGM_RSRC4_PS, d->ps.rsrc4);
    rc |= g2_rt_tbl_add(t, 1u, NVMTL_R_00B018_SPI_SHADER_PGM_CHKSUM_PS, 0u);

    const uint32_t vs_out_cfg = (d->vs.vs_param_exports > 0u)
        ? NVMTL_S_0286C4_VS_EXPORT_COUNT(d->vs.vs_param_exports - 1u)
        : (NVMTL_S_0286C4_VS_EXPORT_COUNT(0u) | NVMTL_S_0286C4_NO_PC_EXPORT(1u));
    const uint32_t vgt_stages = NVMTL_S_028B54_ES_EN(NVMTL_V_028B54_ES_STAGE_REAL) |
                                NVMTL_S_028B54_PRIMGEN_EN(1u) |
                                NVMTL_S_028B54_MAX_PRIMGRP_IN_WAVE(2u) |
                                NVMTL_S_028B54_GS_W32_EN(1u) |
                                NVMTL_S_028B54_PRIMGEN_PASSTHRU_EN(1u) |
                                NVMTL_S_028B54_PRIMGEN_PASSTHRU_NO_MSG(1u);
    const uint32_t ge_cntl = NVMTL_S_03096C_PRIMS_PER_SUBGRP(128u) |
                             NVMTL_S_03096C_VERTS_PER_SUBGRP(128u) |
                             NVMTL_S_03096C_PRIM_GRP_SIZE_GFX11(252u);
    uint32_t exp_ge_pc = 0u;
    (void)nvmtl_g1_runtime_expected_ge_pc_alloc(d->vs.rsrc4, &exp_ge_pc);
    uint32_t db_sh_ctrl = d->ps.db_shader_control;
    if (db_sh_ctrl == 0u) {
        db_sh_ctrl = NVMTL_G2_S_02880C_Z_ORDER(d->ps.exports_depth ? NVMTL_G2_V_02880C_LATE_Z
                                                                   : NVMTL_G2_V_02880C_EARLY_Z_THEN_LATE_Z);
    }
    if (d->ps.has_discard) db_sh_ctrl |= NVMTL_G2_S_02880C_KILL_ENABLE(1u);
    if (d->ps.exports_depth) db_sh_ctrl |= NVMTL_G2_S_02880C_Z_EXPORT_ENABLE(1u);

    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_02881C_PA_CL_VS_OUT_CNTL, 0u);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028B90_VGT_GS_INSTANCE_CNT, NVMTL_S_028B90_CNT(1u));
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028A84_VGT_PRIMITIVEID_EN, 0u);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028708_SPI_SHADER_IDX_FORMAT,
                        NVMTL_S_028708_IDX0_EXPORT_FORMAT(NVMTL_V_028708_SPI_SHADER_1COMP));
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_02870C_SPI_SHADER_POS_FORMAT,
                        NVMTL_S_02870C_POS0_EXPORT_FORMAT(NVMTL_V_02870C_SPI_SHADER_4COMP));
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_0286C4_SPI_VS_OUT_CONFIG, vs_out_cfg);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_0287FC_GE_MAX_OUTPUT_PER_SUBGROUP,
                        NVMTL_S_0287FC_MAX_VERTS_PER_SUBGROUP(128u));
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028B4C_GE_NGG_SUBGRP_CNTL,
                        NVMTL_S_028B4C_PRIM_AMP_FACTOR(1u) | NVMTL_S_028B4C_THDS_PER_SUBGRP(0u));
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028B54_VGT_SHADER_STAGES_EN, vgt_stages);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_0286CC_SPI_PS_INPUT_ENA, d->ps.spi_ps_input_ena);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_0286D0_SPI_PS_INPUT_ADDR, d->ps.spi_ps_input_addr);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_0286D8_SPI_PS_IN_CONTROL,
                        NVMTL_S_0286D8_NUM_INTERP(d->ps.num_interp) | NVMTL_S_0286D8_PS_W32_EN(1u));
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_0286E0_SPI_BARYC_CNTL, d->ps.spi_baryc_cntl);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028710_SPI_SHADER_Z_FORMAT, d->ps.exports_depth ? 1u : 0u);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028714_SPI_SHADER_COL_FORMAT, d->ps.spi_shader_col_format);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_02823C_CB_SHADER_MASK, d->ps.cb_shader_mask);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_02880C_DB_SHADER_CONTROL, db_sh_ctrl);
    rc |= g2_rt_tbl_add(t, 2u, NVMTL_R_03096C_GE_CNTL, ge_cntl);
    rc |= g2_rt_tbl_add(t, 2u, NVMTL_R_030980_GE_PC_ALLOC, exp_ge_pc);
    rc |= g2_rt_tbl_add(t, 2u, NVMTL_R_030998_VGT_GS_OUT_PRIM_TYPE,
                        NVMTL_S_030998_OUTPRIM_TYPE(NVMTL_V_030998_TRISTRIP));
    rc |= g2_rt_tbl_add(t, 2u, NVMTL_R_030928_GE_INDX_OFFSET, (uint32_t)d->base_vertex);
    rc |= g2_rt_tbl_add(t, 2u, NVMTL_R_030968_VGT_INSTANCE_BASE_ID, d->first_instance);
    rc |= g2_rt_tbl_add(t, 3u, NVMTL_R_030908_VGT_PRIMITIVE_TYPE, (uint32_t)d->prim_type);
    if (d->index_type != NVMTL_G2_INDEX_NONE) {
        const uint32_t hw_idx = (d->index_type == NVMTL_G2_INDEX_UINT32)
                                    ? NVMTL_G2_V_03090C_VGT_INDEX_32
                                    : NVMTL_G2_V_03090C_VGT_INDEX_16;
        rc |= g2_rt_tbl_add(t, 4u, NVMTL_G2_R_03090C_VGT_INDEX_TYPE, hw_idx);
    }
    if (rc != 0) { if (err) *err = "expected register table overflow"; return -1; }
    return 0;
}

static int g2_rt_build_pass_tbl(const nvmtl_g2_pass_desc_t *pass, g2_rt_exp_tbl *t)
{
    memset(t, 0, sizeof *t);
    int rc = 0;

    /* Scratch preamble */
    uint32_t tmpring = 0u, scratch_lo = 0u, scratch_hi = 0u;
    if (pass->scratch_bytes_per_wave > 0u || pass->scratch_va != 0ull) {
        tmpring = NVMTL_G2_S_0286E8_WAVES(pass->scratch_waves) |
                  NVMTL_G2_S_0286E8_WAVESIZE(pass->scratch_bytes_per_wave >> 8);
        scratch_lo = (uint32_t)(pass->scratch_va >> 8);
        scratch_hi = NVMTL_G2_S_0286F0_DATA((uint32_t)(pass->scratch_va >> 40));
    }
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_0286E8_SPI_TMPRING_SIZE, tmpring);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_0286EC_SPI_GFX_SCRATCH_BASE_LO, scratch_lo);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_0286F0_SPI_GFX_SCRATCH_BASE_HI, scratch_hi);

    /* Attribute ring UCONFIG */
    if (pass->attr_ring_va != 0ull) {
        const uint32_t attr_base = NVMTL_G2_ATTR_RING_BASE_ENCODE(pass->attr_ring_va);
        const uint32_t mem_size_64k = (pass->attr_ring_bytes >> 16) - 1u;
        const uint32_t attr_size = NVMTL_G2_S_03111C_MEM_SIZE(mem_size_64k) |
                                   NVMTL_G2_S_03111C_BIG_PAGE(0u) |
                                   NVMTL_G2_S_03111C_L1_POLICY(1u);
        rc |= g2_rt_tbl_add(t, 2u, NVMTL_G2_R_031110_SPI_GS_THROTTLE_CNTL1, NVMTL_G2_SPI_GS_THROTTLE_CNTL1_VAL);
        rc |= g2_rt_tbl_add(t, 2u, NVMTL_G2_R_031114_SPI_GS_THROTTLE_CNTL2, NVMTL_G2_SPI_GS_THROTTLE_CNTL2_VAL);
        rc |= g2_rt_tbl_add(t, 2u, NVMTL_G2_R_031118_SPI_ATTRIBUTE_RING_BASE, attr_base);
        rc |= g2_rt_tbl_add(t, 2u, NVMTL_G2_R_03111C_SPI_ATTRIBUTE_RING_SIZE, attr_size);
    }

    /* Constant MRT / CB attachment registers (per-target blend/mask live in the per-draw state table). */
    uint32_t sx_down = 0u, sx_eps = 0u;
    for (uint32_t i = 0u; i < NVMTL_G2_MAX_COLOR_TARGETS; i++) {
        if (i >= pass->color_target_count) {
            rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_CB_COLOR_INFO(i), 0u);
            continue;
        }
        const nvmtl_g2_color_target_t *rt = &pass->color_targets[i];
        const uint32_t bpp = nvmtl_g2_color_format_bpp(rt->format);
        if (bpp == 0u) return -1;
        uint32_t cb_fmt = NVMTL_G2_V_028C70_COLOR_8_8_8_8;
        uint32_t num_type = NVMTL_G2_V_028C70_NUMBER_UNORM;
        uint32_t comp_swap = NVMTL_V_028C70_SWAP_STD;
        uint32_t blend_clamp = 1u;
        uint32_t round_mode = 0u;
        uint32_t force_alpha1 = 0u;
        uint32_t mrt_downconv = NVMTL_V_028754_SX_RT_EXPORT_8_8_8_8;
        uint32_t mrt_eps = NVMTL_V_028758_8BIT_FORMAT_0_5;
        switch (rt->format) {
        case NVMTL_G2_COLOR_FMT_RGBA8_UNORM: break;
        case NVMTL_G2_COLOR_FMT_BGRA8_UNORM: comp_swap = NVMTL_V_028C70_SWAP_ALT; break;
        case NVMTL_G2_COLOR_FMT_RGBA8_SRGB:
            num_type = NVMTL_G2_V_028C70_NUMBER_SRGB; mrt_eps = 0u; break;
        case NVMTL_G2_COLOR_FMT_BGRA8_SRGB:
            num_type = NVMTL_G2_V_028C70_NUMBER_SRGB; comp_swap = NVMTL_V_028C70_SWAP_ALT;
            mrt_eps = 0u; break;
        case NVMTL_G2_COLOR_FMT_R8_UNORM:
            cb_fmt = NVMTL_G2_V_028C70_COLOR_8; force_alpha1 = 1u; break;
        case NVMTL_G2_COLOR_FMT_RG8_UNORM:
            cb_fmt = NVMTL_G2_V_028C70_COLOR_8_8; force_alpha1 = 1u; break;
        case NVMTL_G2_COLOR_FMT_RGBA16_FLOAT:
            cb_fmt = NVMTL_G2_V_028C70_COLOR_16_16_16_16;
            num_type = NVMTL_G2_V_028C70_NUMBER_FLOAT;
            blend_clamp = 0u; round_mode = 1u; mrt_downconv = 0u; mrt_eps = 0u;
            break;
        case NVMTL_G2_COLOR_FMT_RGBA32_FLOAT:
            cb_fmt = NVMTL_G2_V_028C70_COLOR_32_32_32_32;
            num_type = NVMTL_G2_V_028C70_NUMBER_FLOAT;
            blend_clamp = 0u; round_mode = 1u; mrt_downconv = 0u; mrt_eps = 0u;
            break;
        default: return -1;
        }
        const uint32_t cb_view = NVMTL_S_028C6C_SLICE_START(0u) |
                                 NVMTL_S_028C6C_SLICE_MAX_GFX10(0u) |
                                 NVMTL_S_028C6C_MIP_LEVEL_GFX10(0u);
        const uint32_t cb_info = NVMTL_S_028C70_FORMAT_GFX11(cb_fmt) |
                                 NVMTL_S_028C70_NUMBER_TYPE(num_type) |
                                 NVMTL_S_028C70_COMP_SWAP(comp_swap) |
                                 NVMTL_S_028C70_BLEND_CLAMP(blend_clamp) |
                                 NVMTL_S_028C70_SIMPLE_FLOAT(1u) |
                                 NVMTL_G2_S_028C70_ROUND_MODE(round_mode);
        const uint32_t sample_log2 = (pass->sample_count == 4u) ? 2u : 0u;
        const uint32_t cb_attrib = NVMTL_S_028C74_NUM_FRAGMENTS_GFX11(sample_log2) |
                                   NVMTL_S_028C74_FORCE_DST_ALPHA_1_GFX11(force_alpha1);
        const uint64_t base_256b = rt->gpu_va >> 8;
        const uint32_t cb_base = (uint32_t)(base_256b & 0xFFFFFFFFull);
        const uint32_t cb_base_ext = NVMTL_S_028E40_BASE_256B((uint32_t)(base_256b >> 32));
        const uint32_t pitch_px = rt->pitch_bytes / bpp;
        const uint32_t cb_attrib2 = NVMTL_S_028EC0_MIP0_HEIGHT(rt->height - 1u) |
                                    NVMTL_S_028EC0_MIP0_WIDTH(pitch_px - 1u) |
                                    NVMTL_S_028EC0_MAX_MIP(0u);
        const uint32_t cb_attrib3 = NVMTL_S_028EE0_MIP0_DEPTH(1u) |
                                    NVMTL_S_028EE0_COLOR_SW_MODE(NVMTL_ADDR_SW_LINEAR) |
                                    NVMTL_S_028EE0_RESOURCE_TYPE(NVMTL_ADDR_RSRC_TEX_2D);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_CB_COLOR_VIEW(i), cb_view);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_CB_COLOR_INFO(i), cb_info);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_CB_COLOR_ATTRIB(i), cb_attrib);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_CB_COLOR_FDCC_CONTROL(i), 0u);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_CB_COLOR_BASE(i), cb_base);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_CB_COLOR_BASE_EXT(i), cb_base_ext);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_CB_COLOR_DCC_BASE(i), 0u);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_CB_COLOR_DCC_BASE_EXT(i), 0u);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_CB_COLOR_ATTRIB2(i), cb_attrib2);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_CB_COLOR_ATTRIB3(i), cb_attrib3);
        sx_down |= (mrt_downconv << (i * 4u));
        sx_eps |= (mrt_eps << (i * 4u));
    }
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028808_CB_COLOR_CONTROL,
                        NVMTL_S_028808_MODE(NVMTL_V_028808_CB_NORMAL) |
                        NVMTL_S_028808_ROP3(NVMTL_V_028808_ROP3_COPY));
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028754_SX_PS_DOWNCONVERT, sx_down);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028758_SX_BLEND_OPT_EPSILON, sx_eps);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_02875C_SX_BLEND_OPT_CONTROL, 0u);

    /* Constant viewport/scissor scaffolding */
    const uint32_t rt_w = (pass->color_target_count > 0u) ? pass->color_targets[0].width : pass->depth_target.width;
    const uint32_t rt_h = (pass->color_target_count > 0u) ? pass->color_targets[0].height : pass->depth_target.height;
    const uint32_t full_br = (rt_w & 0xFFFFu) | ((rt_h & 0xFFFFu) << 16);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028030_PA_SC_SCREEN_SCISSOR_TL, 0u);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028034_PA_SC_SCREEN_SCISSOR_BR, full_br);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028818_PA_CL_VTE_CNTL, NVMTL_G2_PA_CL_VTE_CNTL_3D_DEFAULT);

    /* Constant depth / stencil attachment registers */
    const nvmtl_g2_depth_target_t *dt = &pass->depth_target;
    const int depth_active = (dt->format != NVMTL_G2_DEPTH_FMT_NONE);
    const int has_stencil = (dt->format == NVMTL_G2_DEPTH_FMT_D24S8 || dt->format == NVMTL_G2_DEPTH_FMT_D32F_S8);
    const uint32_t pass_sample_log2 = (pass->sample_count == 4u) ? 2u : 0u;
    if (!depth_active) {
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028000_DB_RENDER_CONTROL, 0u);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_02800C_DB_RENDER_OVERRIDE, 0u);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028040_DB_Z_INFO,
                            pass_sample_log2 ? NVMTL_G2_S_028040_NUM_SAMPLES(pass_sample_log2) : 0u);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028044_DB_STENCIL_INFO, 0u);
    } else {
        uint32_t db_z_fmt = NVMTL_G2_V_028040_Z_INVALID;
        uint32_t db_s_fmt = NVMTL_G2_V_028044_STENCIL_INVALID;
        if (dt->format == NVMTL_G2_DEPTH_FMT_D32F) {
            db_z_fmt = NVMTL_G2_V_028040_Z_32_FLOAT;
        } else if (dt->format == NVMTL_G2_DEPTH_FMT_D24S8) {
            db_z_fmt = NVMTL_G2_V_028040_Z_24;
            db_s_fmt = NVMTL_G2_V_028044_STENCIL_8;
        } else if (dt->format == NVMTL_G2_DEPTH_FMT_D32F_S8) {
            db_z_fmt = NVMTL_G2_V_028040_Z_32_FLOAT;
            db_s_fmt = NVMTL_G2_V_028044_STENCIL_8;
        } else if (dt->format == NVMTL_G2_DEPTH_FMT_D16) {
            db_z_fmt = NVMTL_G2_V_028040_Z_16;
        } else {
            return -1;
        }
        const uint64_t z_base_256b = dt->z_gpu_va >> 8;
        const uint64_t s_base_256b = has_stencil ? (dt->stencil_gpu_va >> 8) : 0ull;
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028000_DB_RENDER_CONTROL,
                            NVMTL_G2_DB_RENDER_CONTROL_HTILE_OFF); /* Wave 13 W13-NM1: normal-render mode, never clear-pass */
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_028008_DB_DEPTH_VIEW,
                            NVMTL_G2_S_028008_SLICE_START(0u) |
                            NVMTL_G2_S_028008_SLICE_MAX(0u) |
                            NVMTL_G2_S_028008_Z_READ_ONLY(dt->z_read_only ? 1u : 0u) |
                            NVMTL_G2_S_028008_STENCIL_READ_ONLY(dt->stencil_read_only ? 1u : 0u) |
                            NVMTL_G2_S_028008_MIPID_GFX9(0u));
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_02800C_DB_RENDER_OVERRIDE,
                            NVMTL_G2_S_02800C_FORCE_HIZ_ENABLE(NVMTL_G2_V_02800C_FORCE_DISABLE) |
                            NVMTL_G2_S_02800C_FORCE_HIS_ENABLE0(NVMTL_G2_V_02800C_FORCE_DISABLE) |
                            NVMTL_G2_S_02800C_FORCE_HIS_ENABLE1(NVMTL_G2_V_02800C_FORCE_DISABLE));
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028010_DB_RENDER_OVERRIDE2, 0u);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_028ABC_DB_HTILE_SURFACE, 0u);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_028014_DB_HTILE_DATA_BASE, 0u);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_02801C_DB_DEPTH_SIZE_XY,
                            NVMTL_G2_S_02801C_X_MAX(dt->width - 1u) |
                            NVMTL_G2_S_02801C_Y_MAX(dt->height - 1u));
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_028028_DB_STENCIL_CLEAR, (uint32_t)dt->clear_stencil);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_02802C_DB_DEPTH_CLEAR, g2_rt_f32_to_u32(dt->clear_depth));
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028040_DB_Z_INFO,
                            NVMTL_G2_S_028040_FORMAT(db_z_fmt) |
                            NVMTL_G2_S_028040_NUM_SAMPLES(pass_sample_log2) |
                            NVMTL_G2_S_028040_SW_MODE(dt->z_sw_mode) |
                            NVMTL_G2_S_028040_MAXMIP(0u) |
                            NVMTL_G2_S_028040_ITERATE_256(1u));
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028044_DB_STENCIL_INFO,
                            NVMTL_G2_S_028044_FORMAT(db_s_fmt) |
                            NVMTL_G2_S_028044_SW_MODE(has_stencil ? dt->s_sw_mode : 0u) |
                            NVMTL_G2_S_028044_ITERATE_256(1u) |
                            /* Wave 13 W13-NM1: Mesa ac_init_gfx9_ds_surface only sets TILE_STENCIL_DISABLE
                             * inside `if (state->htile_enabled)`. G2 always runs HTILE off, so the bit is 0
                             * for depth-only and stencil surfaces alike. */
                            NVMTL_G2_S_028044_TILE_STENCIL_DISABLE(0u));
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_028048_DB_Z_READ_BASE, (uint32_t)(z_base_256b & 0xFFFFFFFFull));
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_02804C_DB_STENCIL_READ_BASE, (uint32_t)(s_base_256b & 0xFFFFFFFFull));
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_028050_DB_Z_WRITE_BASE, (uint32_t)(z_base_256b & 0xFFFFFFFFull));
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_028054_DB_STENCIL_WRITE_BASE, (uint32_t)(s_base_256b & 0xFFFFFFFFull));
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_028068_DB_Z_READ_BASE_HI,
                            NVMTL_G2_S_028068_BASE_HI((uint32_t)(z_base_256b >> 32)));
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_02806C_DB_STENCIL_READ_BASE_HI,
                            NVMTL_G2_S_028068_BASE_HI((uint32_t)(s_base_256b >> 32)));
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_028070_DB_Z_WRITE_BASE_HI,
                            NVMTL_G2_S_028068_BASE_HI((uint32_t)(z_base_256b >> 32)));
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_028074_DB_STENCIL_WRITE_BASE_HI,
                            NVMTL_G2_S_028068_BASE_HI((uint32_t)(s_base_256b >> 32)));
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_028078_DB_HTILE_DATA_BASE_HI, 0u);
    }
    if (pass->sample_count == 4u) {
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028A48_PA_SC_MODE_CNTL_0, NVMTL_EXT_PA_SC_MODE_CNTL_0_4X);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028BE0_PA_SC_AA_CONFIG, NVMTL_EXT_PA_SC_AA_CONFIG_4X);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028804_DB_EQAA, NVMTL_EXT_DB_EQAA_4X);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028B70_DB_ALPHA_TO_MASK, NVMTL_EXT_DB_ALPHA_TO_MASK_4X);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028C38_PA_SC_AA_MASK_X0Y0_X1Y0, NVMTL_EXT_AA_MASK_ALL);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028C3C_PA_SC_AA_MASK_X0Y1_X1Y1, NVMTL_EXT_AA_MASK_ALL);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028BF8_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0, NVMTL_EXT_SAMPLE_LOCS_4X);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028C08_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y0_0, NVMTL_EXT_SAMPLE_LOCS_4X);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028C18_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y1_0, NVMTL_EXT_SAMPLE_LOCS_4X);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028C28_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y1_0, NVMTL_EXT_SAMPLE_LOCS_4X);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028BD4_PA_SC_CENTROID_PRIORITY_0, NVMTL_EXT_CENTROID_PRIORITY_4X);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028BD8_PA_SC_CENTROID_PRIORITY_1, NVMTL_EXT_CENTROID_PRIORITY_4X);
    } else {
        /* Wave 13 W13-NM1: 1x RADV parity: ALTERNATE_RBS_PER_TILE | VPORT_SCISSOR_ENABLE (0x22). */
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028A48_PA_SC_MODE_CNTL_0, NVMTL_EXT_PA_SC_MODE_CNTL_0_1X);
    }
    return (rc == 0) ? 0 : -1;
}

/* Wave 10 W10-NM1: expected per-draw dynamic-state register table (viewport/scissor/raster/depth-stencil/blend). */
static int g2_rt_build_state_tbl(const nvmtl_g2_pass_desc_t *pass, const nvmtl_g2_draw_t *d, g2_rt_exp_tbl *t)
{
    memset(t, 0, sizeof *t);
    int rc = 0;
    nvmtl_g2_draw_state_t st;
    if (d && d->has_draw_state) {
        st = d->state;
    } else {
        memset(&st, 0, sizeof st);
        st.viewport = pass->viewport;
        st.has_scissor = pass->has_scissor;
        st.scissor = pass->scissor;
        st.raster = pass->raster;
        st.depth_stencil = pass->depth_stencil;
        for (uint32_t i = 0u; i < NVMTL_G2_MAX_COLOR_TARGETS; i++) {
            if (i < pass->color_target_count) {
                st.blend[i] = pass->color_targets[i].blend;
                st.write_mask[i] = pass->color_targets[i].write_mask;
            }
        }
    }
    const uint32_t rt_w = (pass->color_target_count > 0u) ? pass->color_targets[0].width : pass->depth_target.width;
    const uint32_t rt_h = (pass->color_target_count > 0u) ? pass->color_targets[0].height : pass->depth_target.height;
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_0282D0_PA_SC_VPORT_ZMIN_0, g2_rt_f32_to_u32(st.viewport.min_depth));
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_0282D4_PA_SC_VPORT_ZMAX_0, g2_rt_f32_to_u32(st.viewport.max_depth));
    const float half_w = 0.5f * st.viewport.width;
    const float half_h = 0.5f * st.viewport.height;
    const float z_scale = st.viewport.max_depth - st.viewport.min_depth;
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_02843C_PA_CL_VPORT_XSCALE, g2_rt_f32_to_u32(half_w));
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028440_PA_CL_VPORT_XOFFSET, g2_rt_f32_to_u32(st.viewport.x + half_w));
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028444_PA_CL_VPORT_YSCALE, g2_rt_f32_to_u32(half_h));
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028448_PA_CL_VPORT_YOFFSET, g2_rt_f32_to_u32(st.viewport.y + half_h));
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_02844C_PA_CL_VPORT_ZSCALE, g2_rt_f32_to_u32(z_scale));
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028450_PA_CL_VPORT_ZOFFSET, g2_rt_f32_to_u32(st.viewport.min_depth));
    const uint32_t sc_x0 = st.has_scissor ? st.scissor.x : 0u;
    const uint32_t sc_y0 = st.has_scissor ? st.scissor.y : 0u;
    const uint32_t sc_x1 = st.has_scissor ? (st.scissor.x + st.scissor.width) : rt_w;
    const uint32_t sc_y1 = st.has_scissor ? (st.scissor.y + st.scissor.height) : rt_h;
    const uint32_t sc_tl = NVMTL_G2_SCISSOR_TL(sc_x0, sc_y0);
    const uint32_t sc_br = NVMTL_G2_SCISSOR_BR(sc_x1, sc_y1);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028204_PA_SC_WINDOW_SCISSOR_TL, sc_tl);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028208_PA_SC_WINDOW_SCISSOR_BR, sc_br);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028240_PA_SC_GENERIC_SCISSOR_TL, sc_tl);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028244_PA_SC_GENERIC_SCISSOR_BR, sc_br);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028250_PA_SC_VPORT_SCISSOR_0_TL, sc_tl);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028254_PA_SC_VPORT_SCISSOR_0_BR, sc_br);
    const uint32_t clip_cntl = NVMTL_G2_S_028810_DX_CLIP_SPACE_DEF(1u) |
                               NVMTL_G2_S_028810_DX_LINEAR_ATTR_CLIP_ENA(1u) |
                               NVMTL_G2_S_028810_ZCLIP_NEAR_DISABLE(st.depth_stencil.depth_clamp_enable ? 1u : 0u) |
                               NVMTL_G2_S_028810_ZCLIP_FAR_DISABLE(st.depth_stencil.depth_clamp_enable ? 1u : 0u);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028810_PA_CL_CLIP_CNTL, clip_cntl);
    const uint32_t sc_mode = NVMTL_G2_S_028814_CULL_FRONT((st.raster.cull_mode == NVMTL_G2_CULL_FRONT) ? 1u : 0u) |
                             NVMTL_G2_S_028814_CULL_BACK((st.raster.cull_mode == NVMTL_G2_CULL_BACK) ? 1u : 0u) |
                             NVMTL_G2_S_028814_FACE((uint32_t)st.raster.front_face) |
                             NVMTL_G2_S_028814_POLYMODE_FRONT_PTYPE(NVMTL_G2_V_028814_X_DRAW_TRIANGLES) |
                             NVMTL_G2_S_028814_POLYMODE_BACK_PTYPE(NVMTL_G2_V_028814_X_DRAW_TRIANGLES) |
                             NVMTL_G2_S_028814_PROVOKING_VTX_LAST(st.raster.provoking_vtx_last ? 1u : 0u);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028814_PA_SU_SC_MODE_CNTL, sc_mode);
    if (pass->depth_target.format != NVMTL_G2_DEPTH_FMT_NONE) {
        const nvmtl_g2_depth_stencil_state_t *ds = &st.depth_stencil;
        const nvmtl_g2_stencil_face_t *sf = &ds->front_stencil;
        const nvmtl_g2_stencil_face_t *sb = ds->backface_stencil_enable ? &ds->back_stencil : &ds->front_stencil;
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028800_DB_DEPTH_CONTROL,
                            NVMTL_G2_S_028800_STENCIL_ENABLE(ds->stencil_test_enable ? 1u : 0u) |
                            NVMTL_G2_S_028800_Z_ENABLE(ds->depth_test_enable ? 1u : 0u) |
                            NVMTL_G2_S_028800_Z_WRITE_ENABLE((ds->depth_test_enable && ds->depth_write_enable) ? 1u : 0u) |
                            NVMTL_G2_S_028800_ZFUNC((uint32_t)ds->depth_compare_op) |
                            NVMTL_G2_S_028800_BACKFACE_ENABLE(ds->backface_stencil_enable ? 1u : 0u) |
                            NVMTL_G2_S_028800_STENCILFUNC(ds->stencil_test_enable ? (uint32_t)sf->compare_op : 0u) |
                            NVMTL_G2_S_028800_STENCILFUNC_BF(ds->stencil_test_enable ? (uint32_t)sb->compare_op : 0u));
        const uint32_t db_s_ctrl = ds->stencil_test_enable
            ? (NVMTL_G2_S_02842C_STENCILFAIL((uint32_t)sf->fail_op) |
               NVMTL_G2_S_02842C_STENCILZPASS((uint32_t)sf->pass_op) |
               NVMTL_G2_S_02842C_STENCILZFAIL((uint32_t)sf->depth_fail_op) |
               NVMTL_G2_S_02842C_STENCILFAIL_BF((uint32_t)sb->fail_op) |
               NVMTL_G2_S_02842C_STENCILZPASS_BF((uint32_t)sb->pass_op) |
               NVMTL_G2_S_02842C_STENCILZFAIL_BF((uint32_t)sb->depth_fail_op))
            : 0u;
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_02842C_DB_STENCIL_CONTROL, db_s_ctrl);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_028430_DB_STENCILREFMASK,
                            NVMTL_G2_S_028430_STENCILTESTVAL(sf->reference) |
                            NVMTL_G2_S_028430_STENCILMASK(sf->read_mask) |
                            NVMTL_G2_S_028430_STENCILWRITEMASK(sf->write_mask) |
                            NVMTL_G2_S_028430_STENCILOPVAL(1u));
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_028434_DB_STENCILREFMASK_BF,
                            NVMTL_G2_S_028430_STENCILTESTVAL(sb->reference) |
                            NVMTL_G2_S_028430_STENCILMASK(sb->read_mask) |
                            NVMTL_G2_S_028430_STENCILWRITEMASK(sb->write_mask) |
                            NVMTL_G2_S_028430_STENCILOPVAL(1u));
    } else {
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028800_DB_DEPTH_CONTROL, 0u);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_02842C_DB_STENCIL_CONTROL, 0u);
    }
    uint32_t cb_target_mask = 0u;
    uint32_t cb_blend[4], sx_opt[4];
    for (uint32_t i = 0u; i < NVMTL_G2_MAX_COLOR_TARGETS; i++) {
        if (i < pass->color_target_count) {
            const uint32_t mask4 = (st.write_mask[i] == 0u) ? 0xFu : ((uint32_t)st.write_mask[i] & 0xFu);
            cb_target_mask |= (mask4 << (i * 4u));
            g2_rt_encode_blend(st.blend[i], &cb_blend[i], &sx_opt[i]);
        } else {
            g2_rt_encode_blend(NVMTL_G2_BLEND_OPAQUE, &cb_blend[i], &sx_opt[i]);
        }
    }
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028238_CB_TARGET_MASK, cb_target_mask);
    for (uint32_t i = 0u; i < 4u; i++) {
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_CB_BLEND_CONTROL(i), cb_blend[i]);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_SX_MRT_BLEND_OPT(i), sx_opt[i]);
    }
    return (rc == 0) ? 0 : -1;
}

static int g2_rt_validate_shader_meta(const nvmtl_g2_pass_desc_t *pass,
                                      const nvmtl_g2_draw_t *d,
                                      const nvmtl_g1_runtime_compiled_shader *vs,
                                      const nvmtl_g1_runtime_compiled_shader *ps,
                                      const char **err)
{
    const char *verr = NULL;
    if (!vs || !ps) { if (err) *err = "missing compiled VS/PS metadata"; return -1; }
    if (nvmtl_g1_runtime_validate_vs(vs, &verr) != 0) {
        if (err) *err = verr ? verr : "VS invariant failed";
        return -1;
    }
    if (nvmtl_g1_runtime_validate_ps(ps, &verr) != 0) {
        if (err) *err = verr ? verr : "PS invariant failed";
        return -1;
    }
    if (vs->has_textures || vs->n_textures != 0u || vs->n_samplers != 0u) {
        if (err) *err = "G2 forbids VS texture/sampler bindings";
        return -1;
    }
    if (ps->has_textures) {
        const uint32_t want_tex = pass->is_resolve_pass ? 4u : 1u;
        if (pass->n_frag_textures != want_tex || ps->n_textures != want_tex ||
            ps->n_samplers > (pass->is_resolve_pass ? 0u : 1u) ||
            ps->user_sgprs < 2u * ps->n_buffers + 2u) {
            if (err) *err = pass->is_resolve_pass
                ? "G2 resolve PS requires 4 textures, 0 samplers, and Set-0 user SGPRs"
                : "G2 textured PS requires 1 texture, <=1 sampler, and Set-0 user SGPRs";
            return -1;
        }
        if (!g2_rt_va_aligned(pass->set0_table_va, 64u) ||
            (uint32_t)(pass->set0_table_va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) {
            if (err) *err = "G2 textured PS requires a valid 64B-aligned Set-0 table BDA";
            return -1;
        }
    } else if (ps->n_textures != 0u || ps->n_samplers != 0u) {
        if (err) *err = "G2 PS binds textures/samplers without has_textures";
        return -1;
    }
    if ((ps->has_textures != 0u) != (d->ps_uses_textures != 0u)) {
        if (err) *err = "G2 per-draw PS texture flag disagrees with compiled metadata";
        return -1;
    }
    if (vs->n_buffers > NVMTL_G2_MAX_BUFFER_SLOTS || ps->n_buffers > NVMTL_G2_MAX_BUFFER_SLOTS ||
        vs->user_sgprs == 1u || ps->user_sgprs == 1u) {
        if (err) *err = "G2 supports at most 8 buffer BDAs and never exactly 1 user SGPR";
        return -1;
    }
    if (vs->n_scalars != 0u || ps->n_scalars != 0u ||
        vs->arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT || ps->arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT) {
        if (err) *err = "G2 requires direct argument layout with zero scalar arguments";
        return -1;
    }
    if (vs->vs_param_exports > 0u && (vs->user_sgprs < 2u * vs->n_buffers + 4u ||
                                      (!pass->is_resolve_pass &&
                                       vs->n_buffers == 0u && vs->num_inputs == 0u))) {
        if (err) *err = "VS attr-ring export requires buffer BDAs + 4 attr-ring user SGPRs";
        return -1;
    }
    if (ps->spi_baryc_cntl != NVMTL_G2_RUNTIME_SPI_BARYC_CNTL) {
        if (err) *err = "PS SPI_BARYC_CNTL must be 0x00020000";
        return -1;
    }
    if (vs->wave_size != 32u || ps->wave_size != 32u) {
        if (err) *err = "G2 requires Wave32 VS/PS";
        return -1;
    }
    if (vs->rsrc1 != d->vs.rsrc1 || vs->rsrc2 != d->vs.rsrc2 ||
        vs->rsrc3 != d->vs.rsrc3 || vs->rsrc4 != d->vs.rsrc4 ||
        vs->wave_size != d->vs.wave_size || vs->user_sgprs != d->vs.user_sgpr_count ||
        vs->vs_param_exports != d->vs.vs_param_exports) {
        if (err) *err = "VS descriptor disagrees with compiled metadata";
        return -1;
    }
    if (ps->rsrc1 != d->ps.rsrc1 || ps->rsrc2 != d->ps.rsrc2 ||
        ps->rsrc3 != d->ps.rsrc3 || ps->rsrc4 != d->ps.rsrc4 ||
        ps->wave_size != d->ps.wave_size || ps->user_sgprs != d->ps.user_sgpr_count ||
        ps->spi_ps_input_ena != d->ps.spi_ps_input_ena ||
        ps->spi_ps_input_addr != d->ps.spi_ps_input_addr ||
        ps->spi_shader_col_format != d->ps.spi_shader_col_format ||
        ps->cb_shader_mask != d->ps.cb_shader_mask ||
        ps->spi_baryc_cntl != d->ps.spi_baryc_cntl ||
        ps->db_shader_control != d->ps.db_shader_control ||
        ps->spi_ps_input_cntl_count != d->ps.n_ps_input_cntl ||
        ((ps->has_discard != 0u) != (d->ps.has_discard != 0u))) {
        if (err) *err = "PS descriptor disagrees with compiled metadata";
        return -1;
    }
    if (d->ps.num_interp != (ps->spi_ps_in_control & 0x3Fu)) {
        if (err) *err = "PS num_interp disagrees with SPI_PS_IN_CONTROL";
        return -1;
    }
    for (uint32_t i = 0; i < d->ps.n_ps_input_cntl && i < NVMTL_G2_MAX_PS_INPUT_CNTL; i++) {
        if (d->ps.ps_input_cntl[i] != ps->spi_ps_input_cntl[i]) {
            if (err) *err = "PS input control table disagrees with compiled metadata";
            return -1;
        }
    }
    if ((vs->user_sgprs >= 2u && d->vs.ubo_va == 0ull && vs->n_buffers > 0u) ||
        (ps->user_sgprs >= 2u && d->ps.ubo_va == 0ull && ps->n_buffers > 0u)) {
        if (err) *err = "shader requires a 64-bit user data BDA but ubo_va is zero";
        return -1;
    }
    if (vs->n_buffers > 0u && ((d->vs.n_buffers ? d->vs.n_buffers : (d->vs.ubo_va != 0ull ? 1u : 0u)) != vs->n_buffers ||
                               vs->user_sgprs < 2u * vs->n_buffers)) {
        if (err) *err = "VS buffer BDAs disagree with compiled metadata";
        return -1;
    }
    if (ps->n_buffers > 0u && ((d->ps.n_buffers ? d->ps.n_buffers : (d->ps.ubo_va != 0ull ? 1u : 0u)) != ps->n_buffers ||
                               ps->user_sgprs < 2u * ps->n_buffers)) {
        if (err) *err = "PS buffer BDAs disagree with compiled metadata";
        return -1;
    }
    /* MRT parity */
    if (pass->color_target_count == 1u) {
        if ((ps->spi_shader_col_format & ~0xFu) != 0u || (ps->spi_shader_col_format & 0xFu) == 0u ||
            (ps->cb_shader_mask & ~0xFu) != 0u || (ps->cb_shader_mask & 0xFu) == 0u) {
            if (err) *err = "single-RT PS col_format/cb_mask must be a non-zero low nibble only";
            return -1;
        }
    } else if (pass->color_target_count == 2u) {
        if (ps->spi_shader_col_format != 0x44u || ps->cb_shader_mask != 0xFFu) {
            if (err) *err = "2-RT PS requires SPI_SHADER_COL_FORMAT=0x44 and CB_SHADER_MASK=0xFF";
            return -1;
        }
    } else {
        if (err) *err = "G2 runtime supports 1 or 2 color targets";
        return -1;
    }
    return 0;
}

static int g2_rt_acc_add(g2_rt_exp_tbl *t, uint8_t kind, uint32_t reg, uint32_t val)
{
    const int i = g2_rt_tbl_find(t, kind, reg);
    if (i >= 0) { t->e[i].val = val; return 0; }
    return g2_rt_tbl_add(t, kind, reg, val);
}

static void g2_rt_acc_write(g2_rt_exp_tbl *t, uint8_t kind, uint32_t reg, uint32_t val)
{
    for (uint32_t i = 0u; i < t->n; i++) {
        if (t->e[i].kind == kind && t->e[i].reg == reg) {
            t->last[i] = val;
            t->seen[i] = 1u;
        }
    }
}

static int g2_rt_acc_check(const g2_rt_exp_tbl *acc, const g2_rt_exp_tbl *want,
                          const char *what, const char **err)
{
    for (uint32_t i = 0u; i < want->n; i++) {
        const int j = g2_rt_tbl_find(acc, want->e[i].kind, want->e[i].reg);
        if (j < 0 || !acc->seen[j] || acc->last[j] != want->e[i].val) {
            if (err) *err = what;
            return -1;
        }
    }
    return 0;
}

int nvmtl_g2_runtime_validate_ib_invariants(const uint32_t *ib, size_t ndw,
                                            const nvmtl_g2_pass_desc_t *pass,
                                            const nvmtl_g1_runtime_compiled_shader *const *vs_shaders,
                                            const nvmtl_g1_runtime_compiled_shader *const *ps_shaders,
                                            uint32_t draw_count, const char **err)
{
    return nvmtl_g2_runtime_validate_ib_invariants_ex(ib, ndw, pass, vs_shaders, ps_shaders,
                                                      draw_count, 1, err);
}

int nvmtl_g2_runtime_validate_ib_invariants_ex(const uint32_t *ib, size_t ndw,
                                               const nvmtl_g2_pass_desc_t *pass,
                                               const nvmtl_g1_runtime_compiled_shader *const *vs_shaders,
                                               const nvmtl_g1_runtime_compiled_shader *const *ps_shaders,
                                               uint32_t draw_count, int require_context_control,
                                               const char **err)
{
    if (err) *err = NULL;
    if (!ib || ndw == 0u || !pass || !vs_shaders || !ps_shaders ||
        draw_count == 0u || draw_count > NVMTL_G2_MAX_DRAWS ||
        draw_count != pass->draw_count || !pass->draws) {
        if (err) *err = "null or malformed IB/pass/shader metadata";
        return -1;
    }
    if (pass->color_target_count == 0u || pass->color_target_count > NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS) {
        if (err) *err = "G2 runtime requires 1 or 2 color targets";
        return -1;
    }
    if (pass->sample_count != 0u && pass->sample_count != 1u && pass->sample_count != 4u) {
        if (err) *err = "G2 runtime supports only 1x or 4x MSAA sample_count";
        return -1;
    }
    for (uint32_t i = 0; i < pass->color_target_count; i++) {
        const nvmtl_g2_color_target_t *rt = &pass->color_targets[i];
        if (rt->sample_count != 0u && rt->sample_count != pass->sample_count) {
            if (err) *err = "G2 color target sample_count disagrees with pass sample_count";
            return -1;
        }
        if (rt->has_resolve) {
            if (pass->sample_count != 4u || rt->sample_count != 4u || rt->format != rt->resolve_format ||
                rt->resolve_width != rt->width || rt->resolve_height != rt->height ||
                !g2_rt_va_aligned(rt->resolve_gpu_va, NVMTL_GFX11_RT_BASE_ALIGN)) {
                if (err) *err = "G2 resolve target metadata invalid";
                return -1;
            }
        }
    }
    if (pass->depth_target.format != NVMTL_G2_DEPTH_FMT_NONE &&
        pass->depth_target.sample_count != 0u && pass->depth_target.sample_count != pass->sample_count) {
        if (err) *err = "G2 depth target sample_count disagrees with pass sample_count";
        return -1;
    }
    if (!g2_rt_va_aligned(pass->attr_ring_va, NVMTL_G2_ATTR_RING_ALIGN) ||
        !g2_rt_attr_ring_valid(pass->attr_ring_va, pass->attr_ring_bytes)) {
        if (err) *err = "invalid G2 attribute ring";
        return -1;
    }
    if (pass->depth_target.format != NVMTL_G2_DEPTH_FMT_NONE) {
        if (pass->depth_target.z_sw_mode != NVMTL_G2_ADDR_SW_64KB_Z_X ||
            !g2_rt_va_aligned(pass->depth_target.z_gpu_va, NVMTL_G2_DEPTH_BASE_ALIGN)) {
            if (err) *err = "GFX11 DB requires SW_64KB_Z_X (24) and 64 KiB aligned Z VA";
            return -1;
        }
        if (pass->depth_target.format == NVMTL_G2_DEPTH_FMT_D32F_S8 ||
            pass->depth_target.format == NVMTL_G2_DEPTH_FMT_D24S8) {
            if (pass->depth_target.s_sw_mode != NVMTL_G2_ADDR_SW_64KB_Z_X ||
                !g2_rt_va_aligned(pass->depth_target.stencil_gpu_va, NVMTL_G2_DEPTH_BASE_ALIGN)) {
                if (err) *err = "GFX11 DB stencil requires SW_64KB_Z_X (24) and 64 KiB aligned S VA";
                return -1;
            }
        }
    }

    /* Core G2 validator: framing, VRS/sample-loc resets, CB parity, DB SW_MODE/align, draw payloads, split EOP. */
    nvmtl_g2_validate_info_t vinfo;
    if (nvmtl_g2_validate_ib_ex(ib, ndw, pass->fence_va != 0ull ? 1 : 0,
                                require_context_control, &vinfo) != NVMTL_G2_OK) {
        if (err) *err = vinfo.error_reason ? vinfo.error_reason : "core G2 validator rejected IB";
        return -1;
    }
    const char *rerr = NULL;
    if (nvmtl_g1_runtime_check_release_mem_split(ib, ndw, &rerr) != 0) {
        if (err) *err = rerr ? rerr : "split PWS/fence RELEASE_MEM invariant failed";
        return -1;
    }
    nvmtl_g2_eligibility_t elig = nvmtl_g2_classify_pass(pass);
    if (!elig.eligible || elig.reject_mask != NVMTL_G2_REJECT_NONE) {
        if (err) *err = "G2 pass failed fail-closed eligibility classification";
        return -1;
    }

    for (uint32_t i = 0; i < draw_count; i++) {
        if (g2_rt_validate_shader_meta(pass, &pass->draws[i], vs_shaders[i], ps_shaders[i], err) != 0)
            return -1;
        if (!g2_rt_va_aligned(pass->draws[i].vs.isa_va, NVMTL_GFX11_ISA_ALIGN) ||
            !g2_rt_va_aligned(pass->draws[i].ps.isa_va, NVMTL_GFX11_ISA_ALIGN)) {
            if (err) *err = "VS/PS ISA VA not 256B aligned";
            return -1;
        }
    }

    g2_rt_exp_tbl pass_tbl;
    if (g2_rt_build_pass_tbl(pass, &pass_tbl) != 0) {
        if (err) *err = "failed to build expected pass register table";
        return -1;
    }

    /* Wave 10 W10-NM1: build every draw's expected pipeline/state tables and their accumulated unions. */
    g2_rt_draw_exp *des = (g2_rt_draw_exp *)calloc(draw_count, sizeof(g2_rt_draw_exp));
    g2_rt_exp_tbl *state_tbls = (g2_rt_exp_tbl *)calloc(draw_count, sizeof(g2_rt_exp_tbl));
    if (!des || !state_tbls) {
        free(des); free(state_tbls);
        if (err) *err = "expected-table allocation failed";
        return -1;
    }
    g2_rt_exp_tbl acc_pipe, acc_state;
    memset(&acc_pipe, 0, sizeof acc_pipe);
    memset(&acc_state, 0, sizeof acc_state);
    int rc = 0;
    for (uint32_t i = 0u; i < draw_count; i++) {
        if (g2_rt_build_draw_exp(pass, &pass->draws[i], &des[i], err) != 0) { rc = -1; goto done; }
        if (g2_rt_build_state_tbl(pass, &pass->draws[i], &state_tbls[i]) != 0) { if (err) *err = "failed to build expected state table"; rc = -1; goto done; }
        for (uint32_t k = 0u; k < des[i].tbl.n; k++)
            if (g2_rt_acc_add(&acc_pipe, des[i].tbl.e[k].kind, des[i].tbl.e[k].reg, des[i].tbl.e[k].val) != 0) { if (err) *err = "pipeline table overflow"; rc = -1; goto done; }
        for (uint32_t k = 0u; k < state_tbls[i].n; k++)
            if (g2_rt_acc_add(&acc_state, state_tbls[i].e[k].kind, state_tbls[i].e[k].reg, state_tbls[i].e[k].val) != 0) { if (err) *err = "state table overflow"; rc = -1; goto done; }
    }

    uint32_t cur_draw = 0u;
    int has_num_inst = 0;
    uint32_t pending_num_inst = 0u;
    uint32_t auto_draws = 0u, idx_draws = 0u;
    uint32_t cntl_last[NVMTL_G2_MAX_PS_INPUT_CNTL];
    uint32_t cntl_seen = 0u;
    memset(cntl_last, 0, sizeof cntl_last);

    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload_dw = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (payload_dw > ndw - pos - 1u) {
            if (err) *err = "truncated PM4 packet in invariant walk";
            rc = -1; goto done;
        }
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG || op == NVMTL_GFX11_PKT3_SET_SH_REG ||
            op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG || op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX) {
            if (payload_dw < 2u) {
                if (err) *err = "short register packet in invariant walk";
                rc = -1; goto done;
            }
            if (cur_draw >= draw_count) {
                if (err) *err = "register write after the last draw";
                rc = -1; goto done;
            }
            const uint32_t raw_idx = ib[pos + 1u];
            const uint32_t nvals = payload_dw - 1u;
            const uint32_t idx = raw_idx & 0xFFFFu;
            uint32_t base_reg = 0u;
            uint8_t kind = 0u;
            uint32_t sel = 0u;
            if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) {
                base_reg = NVMTL_GFX11_CONTEXT_REG_BASE + idx * 4u;
                kind = 0u;
            } else if (op == NVMTL_GFX11_PKT3_SET_SH_REG) {
                base_reg = NVMTL_GFX11_SH_REG_BASE + idx * 4u;
                kind = 1u;
            } else if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG) {
                base_reg = NVMTL_GFX11_UCONFIG_REG_BASE + idx * 4u;
                kind = 2u;
            } else {
                base_reg = NVMTL_GFX11_UCONFIG_REG_BASE + idx * 4u;
                sel = raw_idx >> 28;
                kind = (sel == 1u) ? 3u : ((sel == 2u) ? 4u : 5u);
            }
            g2_rt_draw_exp *de = &des[cur_draw];
            for (uint32_t i = 0u; i < nvals; i++) {
                const uint32_t r = base_reg + i * 4u;
                const uint32_t v = ib[pos + 2u + i];
                if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG && r == NVMTL_R_030908_VGT_PRIMITIVE_TYPE) {
                    if (err) *err = "VGT_PRIMITIVE_TYPE must use SET_UCONFIG_REG_INDEX idx=1";
                    rc = -1; goto done;
                }
                if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX && r == NVMTL_R_030908_VGT_PRIMITIVE_TYPE && sel != 1u) {
                    if (err) *err = "VGT_PRIMITIVE_TYPE must use UCONFIG index 1";
                    rc = -1; goto done;
                }
                if (kind == 1u && r >= NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 &&
                    r < NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + NVMTL_GFX11_MAX_USER_SGPRS * 4u) {
                    const uint32_t k = (r - NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0) / 4u;
                    if (k >= de->vs_ud_n) { if (err) *err = "unexpected USER_DATA_GS index"; rc = -1; goto done; }
                    de->ud_gs_last[k] = v;
                    de->ud_gs_seen |= (1u << k);
                    continue;
                }
                if (kind == 1u && r >= NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 &&
                    r < NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + NVMTL_GFX11_MAX_USER_SGPRS * 4u) {
                    const uint32_t k = (r - NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0) / 4u;
                    if (k >= de->ps_ud_n) { if (err) *err = "unexpected USER_DATA_PS index"; rc = -1; goto done; }
                    de->ud_ps_last[k] = v;
                    de->ud_ps_seen |= (1u << k);
                    continue;
                }
                if (kind == 0u && r >= NVMTL_G2_R_028644_SPI_PS_INPUT_CNTL_0 &&
                    r < NVMTL_G2_R_028644_SPI_PS_INPUT_CNTL_0 + NVMTL_G2_MAX_PS_INPUT_CNTL * 4u) {
                    const uint32_t k = (r - NVMTL_G2_R_028644_SPI_PS_INPUT_CNTL_0) / 4u;
                    if (k >= de->ps_cntl_n) { if (err) *err = "unexpected SPI_PS_INPUT_CNTL index"; rc = -1; goto done; }
                    cntl_last[k] = v;
                    cntl_seen |= (1u << k);
                    continue;
                }
                g2_rt_acc_write(&pass_tbl, kind, r, v);
                g2_rt_acc_write(&acc_pipe, kind, r, v);
                g2_rt_acc_write(&acc_state, kind, r, v);
            }
        } else if (op == NVMTL_GFX11_PKT3_NUM_INSTANCES) {
            if (payload_dw == 1u) {
                has_num_inst = 1;
                pending_num_inst = ib[pos + 1u];
            }
        } else if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO || op == NVMTL_G2_PKT3_DRAW_INDEX_2) {
            if (cur_draw >= draw_count) {
                if (err) *err = "more draw packets than draw_count";
                rc = -1; goto done;
            }
            if (!g2_rt_tbl_all_match(&pass_tbl)) {
                if (err) *err = "pass-level register missing or mismatched before draw";
                rc = -1; goto done;
            }
            g2_rt_draw_exp *de = &des[cur_draw];
            if (g2_rt_acc_check(&acc_pipe, &de->tbl, "per-draw pipeline register missing or mismatched before draw", err) != 0) { rc = -1; goto done; }
            if (g2_rt_acc_check(&acc_state, &state_tbls[cur_draw], "per-draw state register missing or mismatched before draw", err) != 0) { rc = -1; goto done; }
            const uint32_t gs_req = (de->vs_ud_n == 32u) ? 0xFFFFFFFFu : ((1u << de->vs_ud_n) - 1u);
            if ((de->ud_gs_seen & gs_req) != gs_req) {
                if (err) *err = "missing USER_DATA_GS write for draw";
                rc = -1; goto done;
            }
            for (uint32_t k = 0u; k < de->vs_ud_n; k++) {
                if (de->ud_gs_last[k] != de->vs_ud[k]) {
                    if (err) *err = "USER_DATA_GS value mismatch";
                    rc = -1; goto done;
                }
            }
            if (de->ps_ud_n > 0u) {
                const uint32_t ps_req = (de->ps_ud_n == 32u) ? 0xFFFFFFFFu : ((1u << de->ps_ud_n) - 1u);
                if ((de->ud_ps_seen & ps_req) != ps_req) {
                    if (err) *err = "missing USER_DATA_PS write for draw";
                    rc = -1; goto done;
                }
                for (uint32_t k = 0u; k < de->ps_ud_n; k++) {
                    if (de->ud_ps_last[k] != de->ps_ud[k]) {
                        if (err) *err = "USER_DATA_PS value mismatch";
                        rc = -1; goto done;
                    }
                }
            }
            if (de->ps_cntl_n > 0u) {
                const uint32_t c_req = (1u << de->ps_cntl_n) - 1u;
                if ((cntl_seen & c_req) != c_req) {
                    if (err) *err = "missing SPI_PS_INPUT_CNTL write for draw";
                    rc = -1; goto done;
                }
                for (uint32_t k = 0u; k < de->ps_cntl_n; k++) {
                    if (cntl_last[k] != de->ps_cntl[k]) {
                        if (err) *err = "SPI_PS_INPUT_CNTL value mismatch";
                        rc = -1; goto done;
                    }
                }
            }
            const nvmtl_g2_draw_t *d = &pass->draws[cur_draw];
            if (!has_num_inst || pending_num_inst != d->instance_count) {
                if (err) *err = "NUM_INSTANCES missing or disagrees with draw";
                rc = -1; goto done;
            }
            if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) {
                if (d->index_type != NVMTL_G2_INDEX_NONE ||
                    ib[pos + 1u] != d->vertex_or_index_count ||
                    ib[pos + 2u] != NVMTL_G2_V_0287F0_DI_SRC_SEL_AUTO_INDEX) {
                    if (err) *err = "DRAW_INDEX_AUTO payload mismatch";
                    rc = -1; goto done;
                }
                auto_draws++;
            } else {
                if (d->index_type == NVMTL_G2_INDEX_NONE ||
                    ib[pos + 1u] != d->ibo_max_indices ||
                    ib[pos + 2u] != (uint32_t)(d->ibo_va & 0xFFFFFFFFull) ||
                    ib[pos + 3u] != (uint32_t)(d->ibo_va >> 32) ||
                    ib[pos + 4u] != d->vertex_or_index_count ||
                    ib[pos + 5u] != NVMTL_G2_V_0287F0_DI_SRC_SEL_DMA) {
                    if (err) *err = "DRAW_INDEX_2 payload mismatch";
                    rc = -1; goto done;
                }
                idx_draws++;
            }
            cur_draw++;
            has_num_inst = 0;
            pending_num_inst = 0u;
            if (cur_draw < draw_count) {
                /* Reset per-draw USER_DATA expectations; pipeline/state tables stay accumulated (delta emission). */
                des[cur_draw].ud_gs_seen = 0u;
                des[cur_draw].ud_ps_seen = 0u;
            }
        }
        pos += 1u + (size_t)payload_dw;
    }

    if (cur_draw != draw_count || auto_draws + idx_draws != draw_count) {
        if (err) *err = "draw packet count disagrees with draw_count";
        rc = -1; goto done;
    }
    if (!g2_rt_tbl_all_match(&pass_tbl)) {
        if (err) *err = "pass-level register missing or mismatched after walk";
        rc = -1; goto done;
    }
    rc = 0;
done:
    free(des);
    free(state_tbls);
    return rc;
}

/* ---- Encode & Submit Bridge ------------------------------------------------------------------------------------ */

static _Thread_local const char *g2_rt_tls_err;
static _Thread_local char g2_rt_tls_err_buf[512];

const char *nvmtl_g2_runtime_last_error(void)
{
    return g2_rt_tls_err ? g2_rt_tls_err : "";
}

static _Thread_local int g2_rt_suppress_telemetry = 0;
static _Thread_local uint64_t g2_rt_last_fail_mask = NVMTL_G2_FB_NONE;

static int g2_rt_fail(uint64_t mask, const char *why)
{
    g2_rt_tls_err = why;
    g2_rt_last_fail_mask = mask ? mask : NVMTL_G2_FB_UNSUPPORTED_STATE;
    if (!g2_rt_suppress_telemetry) {
        nvmtl_g2_runtime_note_attempt_fallback(g2_rt_last_fail_mask);
        g2_rt_emit_refusal_log(g2_rt_last_fail_mask, why);
    }
    return -1;
}

static nvmtl_g2_color_format_t g2_rt_map_color_format(uint32_t mtl_fmt)
{
    switch (mtl_fmt) {
    case NVMTL_G2_MTL_PIXEL_FORMAT_R8_UNORM: return NVMTL_G2_COLOR_FMT_R8_UNORM;
    case NVMTL_G2_MTL_PIXEL_FORMAT_RG8_UNORM: return NVMTL_G2_COLOR_FMT_RG8_UNORM;
    case NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM: return NVMTL_G2_COLOR_FMT_RGBA8_UNORM;
    case NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM_SRGB: return NVMTL_G2_COLOR_FMT_RGBA8_SRGB;
    case NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM: return NVMTL_G2_COLOR_FMT_BGRA8_UNORM;
    case NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB: return NVMTL_G2_COLOR_FMT_BGRA8_SRGB;
    case NVMTL_G2_MTL_PIXEL_FORMAT_RGBA16_FLOAT: return NVMTL_G2_COLOR_FMT_RGBA16_FLOAT;
    case NVMTL_G2_MTL_PIXEL_FORMAT_RGBA32_FLOAT: return NVMTL_G2_COLOR_FMT_RGBA32_FLOAT;
    default: return NVMTL_G2_COLOR_FMT_NONE;
    }
}

/* Depth16Unorm host clear pattern: Metal clearDepth is a double in [0,1]; UNORM16 quantization is
 * round-to-nearest. A cleared SW_64KB_Z_X plane is one repeated 16-bit element, so the fill is invariant
 * under the element permutation (same argument as the D32F/S8 host clears). */
static uint32_t g2_rt_depth16_clear_pattern(float depth)
{
    if (!(depth > 0.0f)) return 0u;
    if (depth >= 1.0f) return 0xFFFFu;
    const float scaled = depth * 65535.0f + 0.5f;
    uint32_t v = (uint32_t)scaled;
    if (v > 0xFFFFu) v = 0xFFFFu;
    return v;
}

static uint64_t g2_rt_align_up_u64(uint64_t v, uint64_t a)
{
    if (a <= 1ull) return v;
    if (v > UINT64_MAX - (a - 1ull)) return 0ull;
    return (v + (a - 1ull)) & ~(a - 1ull);
}

int nvmtl_g2_runtime_plan_surface_backing(uint32_t mtl_tex_type,
                                          uint32_t mtl_pixel_format,
                                          uint32_t width,
                                          uint32_t height,
                                          uint32_t sample_count,
                                          uint32_t array_length,
                                          uint32_t mip_levels,
                                          uint32_t depth,
                                          nvmtl_g2_surface_backing_plan *out)
{
    if (!out) return 0;
    memset(out, 0, sizeof *out);
    const uint32_t sc = sample_count ? sample_count : 1u;
    const uint32_t layers = array_length ? array_length : 1u;
    const uint32_t mips = mip_levels ? mip_levels : 1u;
    const uint32_t dep = depth ? depth : 1u;
    if (width == 0u || height == 0u || width > NVMTL_GFX11_RT_MAX_DIM || height > NVMTL_GFX11_RT_MAX_DIM ||
        layers != 1u || mips != 1u || dep != 1u)
        return 0;

    /* Depth/stencil attachments: strictly D32F (1x/4x) and split D32F_S8 (1x Z + S8 planes) with GFX11
     * DB SW_MODE=24 (SW_64KB_Z_X) and 64 KiB alignment. Depth16Unorm and Depth24Unorm_Stencil8 fail closed. */
    if (mtl_pixel_format == NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT) {
        if (!((mtl_tex_type == NVMTL_G2_MTL_TEX_TYPE_2D && sc == 1u) ||
              (mtl_tex_type == NVMTL_G2_MTL_TEX_TYPE_2D_MULTISAMPLE && sc == 4u)))
            return 0;
        const uint64_t tw = g2_rt_align_up_u64((uint64_t)width, 128ull);
        const uint64_t th = g2_rt_align_up_u64((uint64_t)height, 128ull);
        if (tw == 0ull || th == 0ull || tw > UINT64_MAX / th) return 0;
        const uint64_t px = tw * th;
        const uint64_t mul = 4ull * (uint64_t)sc;
        if (px > UINT64_MAX / mul) return 0;
        const uint64_t z_bytes = g2_rt_align_up_u64(px * mul, (uint64_t)NVMTL_G2_DEPTH_BASE_ALIGN);
        if (z_bytes == 0ull || z_bytes > NVMTL_G2_SURFACE_BACKING_MAX_BYTES) return 0;
        out->eligible = 1;
        out->is_depth = 1;
        out->has_stencil = 0;
        out->align_bytes = NVMTL_G2_DEPTH_BASE_ALIGN;
        out->sw_mode = NVMTL_G2_ADDR_SW_64KB_Z_X;
        out->pitch_bytes = 0u;
        out->primary_bytes = z_bytes;
        out->secondary_bytes = 0ull;
        return 1;
    }
    if (mtl_pixel_format == NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8) {
        if (mtl_tex_type != NVMTL_G2_MTL_TEX_TYPE_2D || sc != 1u) return 0;
        const uint64_t tw = g2_rt_align_up_u64((uint64_t)width, 128ull);
        const uint64_t th = g2_rt_align_up_u64((uint64_t)height, 128ull);
        const uint64_t stw = g2_rt_align_up_u64((uint64_t)width, 256ull);
        const uint64_t sth = g2_rt_align_up_u64((uint64_t)height, 256ull);
        if (tw == 0ull || th == 0ull || stw == 0ull || sth == 0ull) return 0;
        if (tw > UINT64_MAX / th || (tw * th) > UINT64_MAX / 4ull || stw > UINT64_MAX / sth) return 0;
        const uint64_t z_bytes = g2_rt_align_up_u64(tw * th * 4ull, (uint64_t)NVMTL_G2_DEPTH_BASE_ALIGN);
        const uint64_t s_bytes = g2_rt_align_up_u64(stw * sth, (uint64_t)NVMTL_G2_DEPTH_BASE_ALIGN);
        if (z_bytes == 0ull || s_bytes == 0ull ||
            z_bytes > NVMTL_G2_SURFACE_BACKING_MAX_BYTES ||
            s_bytes > NVMTL_G2_SURFACE_BACKING_MAX_BYTES - z_bytes)
            return 0;
        out->eligible = 1;
        out->is_depth = 1;
        out->has_stencil = 1;
        out->align_bytes = NVMTL_G2_DEPTH_BASE_ALIGN;
        out->sw_mode = NVMTL_G2_ADDR_SW_64KB_Z_X;
        out->pitch_bytes = 0u;
        out->primary_bytes = z_bytes;
        out->secondary_bytes = s_bytes;
        return 1;
    }

    /* Wave 14 W14-NM1: Depth16Unorm (Z_16) 1x 2D, SW_64KB_Z_X, 64 KiB-aligned plane. The 64 KiB Z_X tile
     * holds 32768 16-bit elements; align to the conservative 256x256 element footprint (128 KiB) so either
     * 256x128 or 128x256 tile orientation is fully covered. Cleared planes are a repeated 16-bit element. */
    if (mtl_pixel_format == NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH16_UNORM) {
        if (!(mtl_tex_type == NVMTL_G2_MTL_TEX_TYPE_2D && sc == 1u)) return 0;
        const uint64_t tw = g2_rt_align_up_u64((uint64_t)width, 256ull);
        const uint64_t th = g2_rt_align_up_u64((uint64_t)height, 256ull);
        if (tw == 0ull || th == 0ull || tw > UINT64_MAX / th) return 0;
        const uint64_t px = tw * th;
        if (px > UINT64_MAX / 2ull) return 0;
        const uint64_t z_bytes = g2_rt_align_up_u64(px * 2ull, (uint64_t)NVMTL_G2_DEPTH_BASE_ALIGN);
        if (z_bytes == 0ull || z_bytes > NVMTL_G2_SURFACE_BACKING_MAX_BYTES) return 0;
        out->eligible = 1;
        out->is_depth = 1;
        out->has_stencil = 0;
        out->align_bytes = NVMTL_G2_DEPTH_BASE_ALIGN;
        out->sw_mode = NVMTL_G2_ADDR_SW_64KB_Z_X;
        out->pitch_bytes = 0u;
        out->primary_bytes = z_bytes;
        out->secondary_bytes = 0ull;
        return 1;
    }

    /* 4x MSAA color attachment backing (256B-aligned linear row pitch, 64 KiB-aligned total span). */
    if (mtl_tex_type == NVMTL_G2_MTL_TEX_TYPE_2D_MULTISAMPLE && sc == 4u) {
        const nvmtl_g2_color_format_t cf = g2_rt_map_color_format(mtl_pixel_format);
        if (cf == NVMTL_G2_COLOR_FMT_NONE) return 0;
        const uint32_t bpp = nvmtl_g2_color_format_bpp(cf);
        if (bpp == 0u) return 0;
        const uint64_t pitch = g2_rt_align_up_u64((uint64_t)width * (uint64_t)bpp,
                                                  (uint64_t)NVMTL_GFX11_RT_PITCH_ALIGN);
        if (pitch == 0ull || pitch > UINT32_MAX || (pitch % bpp) != 0ull ||
            (pitch / bpp) == 0ull || (pitch / bpp) > NVMTL_GFX11_RT_MAX_DIM)
            return 0;
        if (pitch > UINT64_MAX / (uint64_t)height) return 0;
        const uint64_t slice = pitch * (uint64_t)height;
        if (slice > UINT64_MAX / 4ull) return 0;
        const uint64_t total = g2_rt_align_up_u64(slice * 4ull, (uint64_t)NVMTL_G2_DEPTH_BASE_ALIGN);
        if (total == 0ull || total > NVMTL_G2_SURFACE_BACKING_MAX_BYTES) return 0;
        out->eligible = 1;
        out->is_depth = 0;
        out->has_stencil = 0;
        out->align_bytes = NVMTL_G2_DEPTH_BASE_ALIGN;
        out->sw_mode = NVMTL_G2_ADDR_SW_LINEAR;
        out->pitch_bytes = (uint32_t)pitch;
        out->primary_bytes = total;
        out->secondary_bytes = 0ull;
        return 1;
    }
    return 0;
}

static int g2_rt_map_stencil_op(uint32_t mtl_op, uint32_t *out)
{
    if (!out) return -1;
    switch (mtl_op) {
    case NVMTL_G2_MTL_STENCIL_KEEP: *out = (uint32_t)NVMTL_G2_STENCIL_OP_KEEP; return 0;
    case NVMTL_G2_MTL_STENCIL_ZERO: *out = (uint32_t)NVMTL_G2_STENCIL_OP_ZERO; return 0;
    case NVMTL_G2_MTL_STENCIL_REPLACE: *out = (uint32_t)NVMTL_G2_STENCIL_OP_REPLACE; return 0;
    case NVMTL_G2_MTL_STENCIL_INCR_CLAMP: *out = (uint32_t)NVMTL_G2_STENCIL_OP_INCR_CLAMP; return 0;
    case NVMTL_G2_MTL_STENCIL_DECR_CLAMP: *out = (uint32_t)NVMTL_G2_STENCIL_OP_DECR_CLAMP; return 0;
    case NVMTL_G2_MTL_STENCIL_INVERT: *out = (uint32_t)NVMTL_G2_STENCIL_OP_INVERT; return 0;
    case NVMTL_G2_MTL_STENCIL_INCR_WRAP: *out = (uint32_t)NVMTL_G2_STENCIL_OP_INCR_WRAP; return 0;
    case NVMTL_G2_MTL_STENCIL_DECR_WRAP: *out = (uint32_t)NVMTL_G2_STENCIL_OP_DECR_WRAP; return 0;
    default: return -1;
    }
}

static int g2_rt_map_prim(uint32_t mtl_prim, nvmtl_g2_prim_type_t *out)
{
    if (!out) return -1;
    switch (mtl_prim) {
    case NVMTL_G2_MTL_PRIM_POINT: *out = NVMTL_G2_PRIM_POINTLIST; return 0;
    case NVMTL_G2_MTL_PRIM_LINE: *out = NVMTL_G2_PRIM_LINELIST; return 0;
    case NVMTL_G2_MTL_PRIM_TRIANGLE: *out = NVMTL_G2_PRIM_TRILIST; return 0;
    case NVMTL_G2_MTL_PRIM_TRIANGLE_STRIP: *out = NVMTL_G2_PRIM_TRISTRIP; return 0;
    default: return -1;
    }
}

/* Metal MTLBlendOperationAdd == 0; MTLBlendFactor One == 1, SrcAlpha == 4, OneMinusSrcAlpha == 5. */
static int g2_rt_map_blend(const nvmtl_g2_runtime_pipeline *pd, uint32_t idx,
                           nvmtl_g2_blend_mode_t *out)
{
    if (!pd || !out || idx >= NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS) return -1;
    if (pd->color_blending_enabled[idx] == 0u) {
        *out = NVMTL_G2_BLEND_OPAQUE;
        return 0;
    }
    if (pd->color_rgb_op[idx] != 0u || pd->color_alpha_op[idx] != 0u) return -1;
    const uint32_t sr = pd->color_src_rgb[idx];
    const uint32_t dr = pd->color_dst_rgb[idx];
    const uint32_t sa = pd->color_src_alpha[idx];
    const uint32_t da = pd->color_dst_alpha[idx];
    if (sr == 1u && dr == 5u && sa == 1u && da == 5u) {
        *out = NVMTL_G2_BLEND_PREMUL_SRCOVER;
        return 0;
    }
    if (sr == 4u && dr == 5u && sa == 1u && da == 5u) {
        *out = NVMTL_G2_BLEND_SRC_ALPHA_OVER;
        return 0;
    }
    if (sr == 1u && dr == 1u && sa == 1u && da == 1u) {
        *out = NVMTL_G2_BLEND_ADDITIVE;
        return 0;
    }
    return -1;
}

static uint64_t g2_rt_reject_bits_to_fb(uint32_t reject_mask)
{
    uint64_t fb = NVMTL_G2_FB_NONE;
    if ((reject_mask & NVMTL_G2_REJECT_NULL_PASS) != 0u) fb |= NVMTL_G2_FB_NULL_OR_MALFORMED;
    if ((reject_mask & NVMTL_G2_REJECT_MSAA_UNSUPPORTED) != 0u) fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_REJECT_MRT_COUNT) != 0u) fb |= NVMTL_G2_FB_UNSUPPORTED_MRT;
    if ((reject_mask & NVMTL_G2_REJECT_COLOR_FORMAT) != 0u) fb |= NVMTL_G2_FB_UNSUPPORTED_FORMAT;
    if ((reject_mask & NVMTL_G2_REJECT_DEPTH_FORMAT) != 0u) fb |= NVMTL_G2_FB_UNSUPPORTED_FORMAT;
    if ((reject_mask & NVMTL_G2_REJECT_COLOR_GEOMETRY) != 0u) fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_REJECT_DEPTH_GEOMETRY) != 0u) fb |= NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR;
    if ((reject_mask & NVMTL_G2_REJECT_DEPTH_STATE) != 0u) fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_REJECT_VIEWPORT_SCISSOR) != 0u) fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_REJECT_UNSUPPORTED_STAGE) != 0u) fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_REJECT_ATTR_RING) != 0u) fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_REJECT_SCRATCH) != 0u) fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_REJECT_DRAW_LIST) != 0u) fb |= NVMTL_G2_FB_NULL_OR_MALFORMED;
    if ((reject_mask & NVMTL_G2_REJECT_SHADER_META) != 0u) fb |= NVMTL_G2_FB_SHADER_COMPILE_REJECT;
    if ((reject_mask & NVMTL_G2_REJECT_VBO_DESC) != 0u) fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_REJECT_IBO_DESC) != 0u) fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_REJECT_BLEND_OR_RASTER) != 0u) fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_REJECT_FENCE_VA) != 0u) fb |= NVMTL_G2_FB_UNSUPPORTED_STATE;
    if ((reject_mask & NVMTL_G2_REJECT_TEXTURE_DESC) != 0u) fb |= NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
    if ((reject_mask & NVMTL_G2_REJECT_RESOLVE) != 0u) fb |= NVMTL_G2_FB_UNSUPPORTED_RESOLVE;
    if ((reject_mask & NVMTL_G2_REJECT_CLEAR) != 0u) fb |= NVMTL_G2_FB_UNSUPPORTED_CLEAR;
    return fb;
}

static int g2_rt_register_isa(const nvmtl_g2_runtime_submit_io *io,
                              const nvmtl_g1_runtime_compiled_shader *sh,
                              uint64_t *out_va)
{
    if (!io || !io->register_isa || !sh || !out_va) return -1;
    if (!sh->isa || sh->isa_bytes == 0u || (sh->isa_bytes & 3u) != 0u) return -1;
    if ((((uintptr_t)sh->isa) & 3u) != 0u) return -1;
    uint64_t va = 0ull;
    const uint32_t dwords = sh->isa_bytes / 4u;
    if (io->register_isa(io->ctx, (const uint32_t *)(const void *)sh->isa, dwords, &va) != 0) return -1;
    if (!g2_rt_va_aligned(va, NVMTL_G2_RUNTIME_ISA_VA_ALIGN)) return -1;
    *out_va = va;
    return 0;
}

static int g2_rt_map_g0_format(uint32_t mtl_fmt, nvmtl_gfx11_rt_format *out)
{
    if (!out) return -1;
    switch (mtl_fmt) {
    case NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM:
    case NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM_SRGB:
        *out = NVMTL_GFX11_RT_RGBA8_UNORM;
        return 0;
    case NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM:
    case NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB:
        *out = NVMTL_GFX11_RT_BGRA8_UNORM;
        return 0;
    default:
        return -1;
    }
}

/* Emit a verified G0 solid fullscreen clear draw for RT0 (1x RGBA8/BGRA8 LOAD_CLEAR). */
static int g2_rt_emit_color_clear_prefix(const nvmtl_g2_runtime_submit_io *io,
                                         const nvmtl_g2_runtime_color_attachment *ca,
                                         nvmtl_gfx11_ib *ib,
                                         uint64_t *fail_mask, const char **fail_msg)
{
    nvmtl_gfx11_rt_format g0fmt;
    if (g2_rt_map_g0_format(ca->format, &g0fmt) != 0) {
        *fail_mask = NVMTL_G2_FB_UNSUPPORTED_CLEAR;
        *fail_msg = "color clear unsupported for pixel format";
        return -1;
    }
    if (!io->register_isa) {
        *fail_mask = NVMTL_G2_FB_UNSUPPORTED_CLEAR;
        *fail_msg = "color clear requires ISA registration callback";
        return -1;
    }
    nvmtl_gfx11_ref_shader vs_ref, ps_ref;
    nvmtl_gfx11_get_ref_fullscreen_ngg_vs(&vs_ref);
    nvmtl_gfx11_get_ref_solid_ps(&ps_ref);
    uint64_t vs_va = 0ull, ps_va = 0ull;
    if (io->register_isa(io->ctx, vs_ref.dwords, vs_ref.ndw, &vs_va) != 0 ||
        io->register_isa(io->ctx, ps_ref.dwords, ps_ref.ndw, &ps_va) != 0 ||
        !g2_rt_va_aligned(vs_va, NVMTL_GFX11_ISA_ALIGN) ||
        !g2_rt_va_aligned(ps_va, NVMTL_GFX11_ISA_ALIGN)) {
        *fail_mask = NVMTL_G2_FB_IO_OR_SUBMIT;
        *fail_msg = "color clear reference ISA registration failed";
        return -1;
    }
    nvmtl_gfx11_rt_desc rt;
    memset(&rt, 0, sizeof rt);
    rt.gpu_va = ca->gpu_va;
    rt.width = ca->width;
    rt.height = ca->height;
    rt.pitch_bytes = ca->pitch_bytes;
    rt.format = g0fmt;
    nvmtl_gfx11_render_draw_desc dd;
    memset(&dd, 0, sizeof dd);
    const nvmtl_gfx11_render_status rst =
        nvmtl_gfx11_init_solid_fullscreen_draw(&dd, &rt, NVMTL_GFX11_BLEND_OPAQUE, vs_va, ps_va, ca->clear_color);
    if (rst != NVMTL_GFX11_RENDER_OK) {
        *fail_mask = NVMTL_G2_FB_UNSUPPORTED_CLEAR;
        *fail_msg = "color clear draw descriptor rejected";
        return -1;
    }
    const size_t saved = ib->ndw;
    const nvmtl_gfx11_render_status est = nvmtl_gfx11_encode_render_ib(ib, &dd);
    if (est != NVMTL_GFX11_RENDER_OK) {
        ib->ndw = saved;
        *fail_mask = (est == NVMTL_GFX11_RENDER_ERR_OVERFLOW) ? NVMTL_G2_FB_NULL_OR_MALFORMED
                                                              : NVMTL_G2_FB_UNSUPPORTED_CLEAR;
        *fail_msg = "color clear prefix encode failed";
        return -1;
    }
    nvmtl_gfx11_validate_info vinfo;
    if (nvmtl_pm4_gfx11_render_validate_ib(ib->buf + saved, ib->ndw - saved, &vinfo) != NVMTL_GFX11_RENDER_OK) {
        ib->ndw = saved;
        *fail_mask = NVMTL_G2_FB_INVARIANT_REJECT;
        *fail_msg = vinfo.error_reason ? vinfo.error_reason : "color clear prefix invariant rejection";
        return -1;
    }
    return 0;
}

/* Wave 14 W14-NM1: map a G2 color format to the matching GFX11 T# image format for MSAA sample-plane
 * texelFetch. Every G2 color format has an exact linear 2D T# format; sRGB descriptors decode to linear so
 * the resolve averages in linear space and the sRGB resolve target re-encodes on CB write. */
static int g2_rt_map_tex_format(nvmtl_g2_color_format_t fmt, nvmtl_gfx11_tex_format *out)
{
    if (!out) return -1;
    switch (fmt) {
    case NVMTL_G2_COLOR_FMT_RGBA8_UNORM:  *out = NVMTL_GFX11_TEX_FMT_RGBA8_UNORM; return 0;
    case NVMTL_G2_COLOR_FMT_BGRA8_UNORM:  *out = NVMTL_GFX11_TEX_FMT_BGRA8_UNORM; return 0;
    case NVMTL_G2_COLOR_FMT_RGBA8_SRGB:   *out = NVMTL_GFX11_TEX_FMT_RGBA8_SRGB; return 0;
    case NVMTL_G2_COLOR_FMT_BGRA8_SRGB:   *out = NVMTL_GFX11_TEX_FMT_BGRA8_SRGB; return 0;
    case NVMTL_G2_COLOR_FMT_RGBA16_FLOAT: *out = NVMTL_GFX11_TEX_FMT_RGBA16_FLOAT; return 0;
    case NVMTL_G2_COLOR_FMT_RGBA32_FLOAT: *out = NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT; return 0;
    case NVMTL_G2_COLOR_FMT_R8_UNORM:     *out = NVMTL_GFX11_TEX_FMT_R8_UNORM; return 0;
    case NVMTL_G2_COLOR_FMT_RG8_UNORM:    *out = NVMTL_GFX11_TEX_FMT_RG8_UNORM; return 0;
    default: return -1;
    }
}

/* Encode one of the four linear sample-split 4x MSAA color planes as a 2D SW_LINEAR T# descriptor.
 * GFX11 linear MSAA color uses sample-split planes: sample s lives at base + s * pitch_bytes * height,
 * each plane a valid 2D linear image of width x height with the same row pitch. */
static int g2_rt_build_msaa_plane_tdesc(const nvmtl_g2_color_target_t *src, uint32_t plane,
                                        uint32_t out_t[8], uint64_t *plane_va_out)
{
    if (!src || !out_t || plane >= 4u) return -1;
    const uint32_t bpp = nvmtl_g2_color_format_bpp(src->format);
    nvmtl_gfx11_tex_format texfmt;
    if (bpp == 0u || g2_rt_map_tex_format(src->format, &texfmt) != 0) return -1;
    if (src->width == 0u || src->height == 0u || src->pitch_bytes == 0u) return -1;
    if ((uint64_t)src->pitch_bytes > UINT64_MAX / (uint64_t)src->height) return -1;
    const uint64_t plane_bytes = (uint64_t)src->pitch_bytes * (uint64_t)src->height;
    if (plane_bytes > UINT64_MAX / 4ull) return -1;
    const uint64_t span = plane_bytes * 4ull;
    if (src->gpu_va > UINT64_MAX - span) return -1;
    const uint64_t plane_va = src->gpu_va + (uint64_t)plane * plane_bytes;
    if ((plane_va & (NVMTL_GFX11_TEX_VA_ALIGN - 1u)) != 0u) return -1;
    nvmtl_gfx11_tex2d_linear_desc td;
    memset(&td, 0, sizeof td);
    td.gpu_va = plane_va;
    td.size_bytes = plane_bytes;
    td.format = texfmt;
    td.width = src->width;
    td.height = src->height;
    td.row_pitch_bytes = src->pitch_bytes;
    if (nvmtl_pm4_write_gfx11_tex2d_linear(&td, out_t) != NVMTL_PM4_OK) return -1;
    if (plane_va_out) *plane_va_out = plane_va;
    return 0;
}

/* ---- Wave 10 W10-NM1: vertex descriptor / per-draw state helpers ---------------------------------------------- */

static int g2_rt_map_vfmt(uint32_t fmt, nvmtl_g2_vbo_format_t *out, uint32_t *elem)
{
    if (!out || !elem) return -1;
    switch (fmt) {
    case NVMTL_G2_MTL_VFMT_UCHAR4:            *out = NVMTL_G2_VBO_FMT_R8G8B8A8_UINT;     *elem = 4u;  return 0;
    case NVMTL_G2_MTL_VFMT_FLOAT2:            *out = NVMTL_G2_VBO_FMT_R32G32_FLOAT;        *elem = 8u;  return 0;
    case NVMTL_G2_MTL_VFMT_FLOAT3:            *out = NVMTL_G2_VBO_FMT_R32G32B32_FLOAT;     *elem = 12u; return 0;
    case NVMTL_G2_MTL_VFMT_FLOAT4:            *out = NVMTL_G2_VBO_FMT_R32G32B32A32_FLOAT;  *elem = 16u; return 0;
    case NVMTL_G2_MTL_VFMT_UCHAR4_NORMALIZED: *out = NVMTL_G2_VBO_FMT_R8G8B8A8_UNORM;    *elem = 4u;  return 0;
    case NVMTL_G2_MTL_VFMT_USHORT2:           *out = NVMTL_G2_VBO_FMT_R16G16_UINT;       *elem = 4u;  return 0;
    case NVMTL_G2_MTL_VFMT_UINT:              *out = NVMTL_G2_VBO_FMT_R32_UINT;          *elem = 4u;  return 0;
    case NVMTL_G2_MTL_VFMT_INT:               *out = NVMTL_G2_VBO_FMT_R32_SINT;          *elem = 4u;  return 0;
    default: return -1;
    }
}

/* Validate a pipeline's vertex descriptor and normalize its layouts for fast per-draw use. */
static int g2_rt_validate_vdesc(const nvmtl_g2_runtime_pipeline *pd, const char **msg)
{
    if (pd->vertex_attr_count > NVMTL_G2_RUNTIME_MAX_VERTEX_ATTRS ||
        pd->vertex_attr_count > NVMTL_G2_MAX_VBOS ||
        pd->vertex_layout_count > NVMTL_G2_MAX_BUFFER_SLOTS) {
        if (msg) *msg = "vertex descriptor attribute/layout count exceeds the G2 bound";
        return -1;
    }
    uint32_t layout_mask = 0u;
    for (uint32_t l = 0u; l < NVMTL_G2_MAX_BUFFER_SLOTS; l++) {
        const nvmtl_g2_runtime_vertex_layout *ly = &pd->vertex_layouts[l];
        if (!ly->present) continue;
        if (ly->step_function != NVMTL_G2_MTL_VSTEP_PER_VERTEX &&
            ly->step_function != NVMTL_G2_MTL_VSTEP_PER_INSTANCE) {
            if (msg) *msg = "unsupported vertex step function"; return -1;
        }
        if (ly->step_rate != 1u) { if (msg) *msg = "vertex stepRate must be 1"; return -1; }
        if (!ly->stride_dynamic && (ly->stride_bytes == 0u || ly->stride_bytes > 0x3FFFu)) {
            if (msg) *msg = "vertex layout stride out of bounds"; return -1;
        }
        if (layout_mask & (1u << l)) { if (msg) *msg = "duplicate vertex layout slot"; return -1; }
        layout_mask |= (1u << l);
    }
    uint32_t loc_mask = 0u;
    for (uint32_t a = 0u; a < pd->vertex_attr_count; a++) {
        const nvmtl_g2_runtime_vertex_attr *at = &pd->vertex_attrs[a];
        nvmtl_g2_vbo_format_t vf; uint32_t eb;
        if (at->attribute_index >= 32u || (loc_mask & (1u << at->attribute_index)) != 0u) {
            if (msg) *msg = "duplicate/out-of-range vertex attribute location"; return -1;
        }
        loc_mask |= (1u << at->attribute_index);
        if (at->buffer_index >= NVMTL_G2_MAX_BUFFER_SLOTS ||
            !pd->vertex_layouts[at->buffer_index].present) {
            if (msg) *msg = "vertex attribute names an undeclared buffer layout"; return -1;
        }
        if (g2_rt_map_vfmt(at->format, &vf, &eb) != 0) { if (msg) *msg = "unsupported vertex attribute format"; return -1; }
        const nvmtl_g2_runtime_vertex_layout *ly = &pd->vertex_layouts[at->buffer_index];
        if (!ly->stride_dynamic) {
            if (at->offset >= ly->stride_bytes ||
                (uint64_t)at->offset + (uint64_t)eb > (uint64_t)ly->stride_bytes) {
                if (msg) *msg = "vertex attribute offset/stride out of bounds"; return -1;
            }
        }
        if (at->offset > 0x3FFFu) { if (msg) *msg = "vertex attribute offset out of bounds"; return -1; }
    }
    return 0;
}

/* Convert a raw Metal depth/stencil state into G2 pass/draw state (identical rules at pass and per-draw level). */
static int g2_rt_convert_ds(const nvmtl_g2_runtime_depth_stencil *ds, uint32_t clip_mode,
                            nvmtl_g2_depth_format_t g2df, int has_depth_att,
                            nvmtl_g2_depth_stencil_state_t *out, const char **msg)
{
    memset(out, 0, sizeof *out);
    if (ds->depth_compare_function > 7u || ds->front_compare > 7u || ds->back_compare > 7u ||
        ds->front_read_mask > 0xFFu || ds->front_write_mask > 0xFFu ||
        ds->back_read_mask > 0xFFu || ds->back_write_mask > 0xFFu) {
        if (msg) *msg = "invalid depth/stencil compare or mask";
        return -1;
    }
    if (!has_depth_att) {
        if (ds->depth_write_enable || ds->depth_compare_function != NVMTL_G2_MTL_CMP_ALWAYS || ds->stencil_active) {
            if (msg) *msg = "depth/stencil state without attachment";
            return -1;
        }
        out->depth_test_enable = 0;
        out->depth_write_enable = 0;
        out->depth_compare_op = NVMTL_G2_CMP_ALWAYS;
        out->depth_clamp_enable = 0;
        out->stencil_test_enable = 0;
        out->backface_stencil_enable = 0;
        out->front_stencil.compare_op = NVMTL_G2_CMP_ALWAYS;
        out->front_stencil.fail_op = NVMTL_G2_STENCIL_OP_KEEP;
        out->front_stencil.depth_fail_op = NVMTL_G2_STENCIL_OP_KEEP;
        out->front_stencil.pass_op = NVMTL_G2_STENCIL_OP_KEEP;
        out->front_stencil.read_mask = 0xFFu;
        out->front_stencil.write_mask = 0xFFu;
        out->back_stencil = out->front_stencil;
        return 0;
    }
    if (clip_mode != NVMTL_G2_MTL_CLIP_CLIP && clip_mode != NVMTL_G2_MTL_CLIP_CLAMP) {
        if (msg) *msg = "invalid depth clip mode";
        return -1;
    }
    const int depth_test = (ds->depth_write_enable || ds->depth_compare_function != NVMTL_G2_MTL_CMP_ALWAYS) ? 1 : 0;
    out->depth_test_enable = depth_test;
    out->depth_write_enable = (depth_test && ds->depth_write_enable) ? 1 : 0;
    out->depth_compare_op = (nvmtl_g2_compare_op_t)ds->depth_compare_function;
    out->depth_clamp_enable = (clip_mode == NVMTL_G2_MTL_CLIP_CLAMP) ? 1 : 0;
    if (ds->stencil_active) {
        if (g2df != NVMTL_G2_DEPTH_FMT_D32F_S8) { if (msg) *msg = "stencil test requires separate D32F_S8 attachment"; return -1; }
        if (ds->front_reference > 0xFFu || ds->back_reference > 0xFFu) { if (msg) *msg = "stencil reference exceeds 8 bits"; return -1; }
        uint32_t ff = 0u, fz = 0u, fp = 0u, bf_op = 0u, bz = 0u, bp = 0u;
        if (g2_rt_map_stencil_op(ds->front_fail, &ff) != 0 || g2_rt_map_stencil_op(ds->front_depth_fail, &fz) != 0 ||
            g2_rt_map_stencil_op(ds->front_pass, &fp) != 0 || g2_rt_map_stencil_op(ds->back_fail, &bf_op) != 0 ||
            g2_rt_map_stencil_op(ds->back_depth_fail, &bz) != 0 || g2_rt_map_stencil_op(ds->back_pass, &bp) != 0) {
            if (msg) *msg = "invalid stencil op";
            return -1;
        }
        int bface = ds->backface_stencil_enable ? 1 : 0;
        if (!bface && (ds->back_compare != ds->front_compare || ds->back_fail != ds->front_fail ||
                       ds->back_depth_fail != ds->front_depth_fail || ds->back_pass != ds->front_pass ||
                       ds->back_read_mask != ds->front_read_mask || ds->back_write_mask != ds->front_write_mask ||
                       ds->back_reference != ds->front_reference))
            bface = 1;
        out->stencil_test_enable = 1;
        out->backface_stencil_enable = bface;
        out->front_stencil.compare_op = (nvmtl_g2_compare_op_t)ds->front_compare;
        out->front_stencil.fail_op = (nvmtl_g2_stencil_op_t)ff;
        out->front_stencil.depth_fail_op = (nvmtl_g2_stencil_op_t)fz;
        out->front_stencil.pass_op = (nvmtl_g2_stencil_op_t)fp;
        out->front_stencil.reference = (uint8_t)ds->front_reference;
        out->front_stencil.read_mask = (uint8_t)ds->front_read_mask;
        out->front_stencil.write_mask = (uint8_t)ds->front_write_mask;
        if (bface) {
            out->back_stencil.compare_op = (nvmtl_g2_compare_op_t)ds->back_compare;
            out->back_stencil.fail_op = (nvmtl_g2_stencil_op_t)bf_op;
            out->back_stencil.depth_fail_op = (nvmtl_g2_stencil_op_t)bz;
            out->back_stencil.pass_op = (nvmtl_g2_stencil_op_t)bp;
            out->back_stencil.reference = (uint8_t)ds->back_reference;
            out->back_stencil.read_mask = (uint8_t)ds->back_read_mask;
            out->back_stencil.write_mask = (uint8_t)ds->back_write_mask;
        } else {
            out->back_stencil = out->front_stencil;
        }
    } else {
        out->stencil_test_enable = 0;
        out->backface_stencil_enable = 0;
        out->front_stencil.compare_op = NVMTL_G2_CMP_ALWAYS;
        out->front_stencil.fail_op = NVMTL_G2_STENCIL_OP_KEEP;
        out->front_stencil.depth_fail_op = NVMTL_G2_STENCIL_OP_KEEP;
        out->front_stencil.pass_op = NVMTL_G2_STENCIL_OP_KEEP;
        out->front_stencil.read_mask = 0xFFu;
        out->front_stencil.write_mask = 0xFFu;
        out->back_stencil = out->front_stencil;
    }
    return 0;
}

static int g2_rt_cull_from_raw(uint32_t cull, nvmtl_g2_raster_state_t *r, const char **msg)
{
    if (cull > NVMTL_G2_MTL_CULL_BACK) { if (msg) *msg = "invalid cull mode"; return -1; }
    r->cull_mode = (nvmtl_g2_cull_mode_t)cull;
    return 0;
}

static int g2_rt_winding_from_raw(uint32_t w, nvmtl_g2_raster_state_t *r, const char **msg)
{
    if (w == NVMTL_G2_MTL_WINDING_CW) r->front_face = NVMTL_G2_FRONT_FACE_CW;
    else if (w == NVMTL_G2_MTL_WINDING_CCW) r->front_face = NVMTL_G2_FRONT_FACE_CCW;
    else { if (msg) *msg = "invalid front-facing winding"; return -1; }
    return 0;
}

static int g2_rt_viewport_scissor_from_fixed(const nvmtl_g2_runtime_capture *cap, uint32_t rt_w, uint32_t rt_h,
                                             uint32_t idx, nvmtl_g2_draw_state_t *st, const char **msg)
{
    const g2_rt_fixed_snapshot *snap = &cap->draw_fixed[idx];
    if (snap->has_viewport) {
        const nvmtl_g2_viewport_t *vp = &snap->viewport;
        if (!isfinite(vp->x) || !isfinite(vp->y) || !isfinite(vp->width) || !isfinite(vp->height) ||
            !isfinite(vp->min_depth) || !isfinite(vp->max_depth) || vp->width <= 0.0f || vp->height <= 0.0f ||
            vp->min_depth < 0.0f || vp->max_depth > 1.0f || vp->min_depth > vp->max_depth) {
            if (msg) *msg = "invalid viewport"; return -1;
        }
        st->viewport = *vp;
    } else {
        st->viewport.x = 0.0f; st->viewport.y = 0.0f;
        st->viewport.width = (float)rt_w; st->viewport.height = (float)rt_h;
        st->viewport.min_depth = 0.0f; st->viewport.max_depth = 1.0f;
    }
    if (snap->has_scissor) {
        const nvmtl_g2_scissor_t *sc = &snap->scissor;
        if (rt_w == 0u || rt_h == 0u || sc->width == 0u || sc->height == 0u ||
            (uint64_t)sc->x + (uint64_t)sc->width > (uint64_t)rt_w ||
            (uint64_t)sc->y + (uint64_t)sc->height > (uint64_t)rt_h) {
            if (msg) *msg = "scissor out of bounds"; return -1;
        }
        st->has_scissor = 1;
        st->scissor = *sc;
    } else {
        st->has_scissor = 0;
    }
    return 0;
}

static int g2_rt_encode_pass_internal(const nvmtl_g2_runtime_capture *cap,
                                      const nvmtl_g2_runtime_submit_io *io,
                                      int require_submit_cb,
                                      uint32_t *ib_out,
                                      size_t ib_cap_dw,
                                      size_t *ib_ndw_out,
                                      nvmtl_g2_runtime_submit_result *res_out,
                                      uint64_t *fail_mask_out)
{
    g2_rt_tls_err = NULL;
    g2_rt_last_fail_mask = NVMTL_G2_FB_NONE;
    if (res_out) memset(res_out, 0, sizeof *res_out);
    if (ib_ndw_out) *ib_ndw_out = 0u;
    if (fail_mask_out) *fail_mask_out = NVMTL_G2_FB_NONE;

    if (!cap || !io || !res_out || !ib_out || !ib_ndw_out || ib_cap_dw == 0u) {
        const int r = g2_rt_fail(NVMTL_G2_FB_NULL_OR_MALFORMED, "null capture/io/result");
        if (fail_mask_out) *fail_mask_out = g2_rt_last_fail_mask;
        return r;
    }

    nvmtl_g2_runtime_gate rg;
    nvmtl_g2_runtime_gate_get(&rg);
    if (!nvmtl_g2_runtime_enabled() || !rg.active || !rg.g2_requested ||
        rg.g1.gate.effective_mode != NVMTL_G1_BACKEND_NATIVE) {
        const int r = g2_rt_fail(NVMTL_G2_FB_GATE_OFF, "G2 opt-in gate inactive");
        if (fail_mask_out) *fail_mask_out = g2_rt_last_fail_mask;
        return r;
    }

    if (cap->ineligible_mask != NVMTL_G2_FB_NONE) {
        const int r = g2_rt_fail(cap->ineligible_mask, "capture marked ineligible");
        if (fail_mask_out) *fail_mask_out = g2_rt_last_fail_mask;
        return r;
    }
    if (!cap->finalized) {
        const int r = g2_rt_fail(NVMTL_G2_FB_NULL_OR_MALFORMED, "capture not finalized");
        if (fail_mask_out) *fail_mask_out = g2_rt_last_fail_mask;
        return r;
    }
    if (!io->register_isa || !io->alloc_scratch || (require_submit_cb && !io->submit_ib)) {
        const int r = g2_rt_fail(NVMTL_G2_FB_NULL_OR_MALFORMED, "missing submit callbacks");
        if (fail_mask_out) *fail_mask_out = g2_rt_last_fail_mask;
        return r;
    }
    if (!g2_rt_attr_ring_valid(io->attr_ring_va, io->attr_ring_bytes))
        return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "invalid attribute ring");
    if (io->fence_va != 0ull && !g2_rt_va_aligned(io->fence_va, NVMTL_G2_FENCE_ALIGN))
        return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "misaligned fence VA");
    if (cap->draw_overflow || cap->draw_count == 0u || cap->draw_count > NVMTL_G2_MAX_DRAWS)
        return g2_rt_fail(NVMTL_G2_FB_NULL_OR_MALFORMED, "invalid draw list");
    if (!cap->has_pipeline || cap->pipe_overflow || cap->n_pipes == 0u)
        return g2_rt_fail(NVMTL_G2_FB_SHADER_COMPILE_REJECT, "missing pipeline");
    const uint32_t first_pipe = cap->draw_pipe_idx[0];
    if (first_pipe >= cap->n_pipes)
        return g2_rt_fail(NVMTL_G2_FB_SHADER_COMPILE_REJECT, "draw references an unknown pipeline");
    const g2_rt_pipeline *pipe = &cap->pipes[first_pipe];
    const nvmtl_g2_runtime_pipeline *pd = &pipe->desc;
    if (!pipe->vs_air || !pipe->vs_air[0] || !pipe->ps_air || !pipe->ps_air[0])
        return g2_rt_fail(NVMTL_G2_FB_SHADER_COMPILE_REJECT, "missing shader AIR");

    uint64_t fail_mask = NVMTL_G2_FB_NONE;
    const char *fail_msg = "G2 encode failure";
    nvmtl_g1_runtime_compiled_shader *vs_cs = NULL, *ps_cs = NULL;
    uint64_t *vs_isa_va = NULL, *ps_isa_va = NULL;
    int *pipe_used = NULL, *pipe_compiled = NULL;
    /* Wave 14 W14-NM1: 4x MSAA resolve continuation shaders/pass. */
    nvmtl_g1_runtime_compiled_shader rv_cs, rp_cs;
    memset(&rv_cs, 0, sizeof rv_cs);
    memset(&rp_cs, 0, sizeof rp_cs);
    int have_rv = 0, have_rp = 0;
    uint64_t rv_isa_va = 0ull, rp_isa_va = 0ull;
    uint64_t resolve_set0_va = 0ull;
    nvmtl_g2_pass_desc_t resolve_pass;
    nvmtl_g2_draw_t resolve_draw;
    memset(&resolve_pass, 0, sizeof resolve_pass);
    memset(&resolve_draw, 0, sizeof resolve_draw);

    /* ---- Attachments & fixed-function pass state ------------------------------------------------------------ */
    const int has_c0 = cap->has_color[0] != 0;
    const int has_c1 = cap->has_color[1] != 0;
    if (!has_c0 && has_c1)
        return g2_rt_fail(NVMTL_G2_FB_NULL_OR_MALFORMED, "color attachment 1 without attachment 0");
    const uint32_t n_att = (has_c0 ? 1u : 0u) + (has_c1 ? 1u : 0u);
    if (cap->color_attachment_count > NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS || n_att == 0u ||
        n_att > NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS)
        return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_MRT, "G2 runtime requires 1 or 2 color attachments");
    if (cap->color_attachment_count != 0u && cap->color_attachment_count != n_att)
        return g2_rt_fail(NVMTL_G2_FB_NULL_OR_MALFORMED, "color attachment count mismatch");
    if (pd->color_attachment_count > NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS)
        return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_MRT, "pipeline declares >2 color attachments");
    if (pd->color_attachment_count != n_att)
        return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "pipeline color attachment count mismatch");
    if (cap->has_depth_attachment != 0 && !(cap->has_depth && cap->depth.present))
        return g2_rt_fail(NVMTL_G2_FB_NULL_OR_MALFORMED, "depth attachment descriptor without capture");
    if (cap->has_stencil_attachment != 0 && !(cap->has_depth && cap->depth.present))
        return g2_rt_fail(NVMTL_G2_FB_NULL_OR_MALFORMED, "stencil attachment descriptor without capture");

    nvmtl_g2_pass_desc_t pass;
    memset(&pass, 0, sizeof pass);
    pass.color_target_count = n_att;
    const uint32_t sc = pd->sample_count ? pd->sample_count : 1u;
    if (sc != 1u && sc != 4u)
        return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_MSAA, "unsupported MSAA sample count (only 1x and 4x)");
    pass.sample_count = sc;
    int need_color_clear = 0;
    int need_resolve = 0;
    int need_any_clear = 0;

    uint32_t rt_w = 0u, rt_h = 0u;
    for (uint32_t i = 0u; i < n_att; i++) {
        const nvmtl_g2_runtime_color_attachment *ca = &cap->color[i];
        if (ca->sample_count != 0u && ca->sample_count != sc)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_MSAA, "color attachment sample_count mismatch");
        if (ca->load_action != NVMTL_G2_MTL_LOAD_DONT_CARE &&
            ca->load_action != NVMTL_G2_MTL_LOAD_LOAD &&
            ca->load_action != NVMTL_G2_MTL_LOAD_CLEAR)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_CLEAR, "unsupported color load action");
        if (ca->store_action != NVMTL_G2_MTL_STORE_DONT_CARE &&
            ca->store_action != NVMTL_G2_MTL_STORE_STORE &&
            ca->store_action != NVMTL_G2_MTL_STORE_MULTISAMPLE_RESOLVE &&
            ca->store_action != NVMTL_G2_MTL_STORE_STORE_AND_MULTISAMPLE_RESOLVE)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_RESOLVE, "unsupported color store action");
        const nvmtl_g2_color_format_t cf = g2_rt_map_color_format(ca->format);
        if (cf == NVMTL_G2_COLOR_FMT_NONE)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_FORMAT, "unsupported color attachment format");
        if (pd->color_pixel_format[i] != ca->format)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_FORMAT, "pipeline color format != attachment format");
        if (!g2_rt_va_aligned(ca->gpu_va, NVMTL_GFX11_RT_BASE_ALIGN))
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "color attachment VA unaligned");
        if (ca->width == 0u || ca->height == 0u || ca->width > NVMTL_GFX11_RT_MAX_DIM ||
            ca->height > NVMTL_GFX11_RT_MAX_DIM)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "color attachment dims invalid");
        if (cap->rt_width != 0u && cap->rt_width != ca->width)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "render target width mismatch");
        if (cap->rt_height != 0u && cap->rt_height != ca->height)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "render target height mismatch");
        if (i == 0u) {
            rt_w = ca->width;
            rt_h = ca->height;
        } else if (ca->width != rt_w || ca->height != rt_h) {
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "MRT dimension mismatch");
        }
        const uint32_t bpp = nvmtl_g2_color_format_bpp(cf);
        if (bpp == 0u || (uint64_t)ca->pitch_bytes < (uint64_t)ca->width * (uint64_t)bpp ||
            (ca->pitch_bytes & (NVMTL_GFX11_RT_PITCH_ALIGN - 1u)) != 0u ||
            (ca->pitch_bytes % bpp) != 0u) {
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "color attachment pitch invalid");
        }
        const uint32_t pitch_px = ca->pitch_bytes / bpp;
        if (pitch_px == 0u || pitch_px > NVMTL_GFX11_RT_MAX_DIM)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "color attachment pitch exceeds 16384 px");

        const uint32_t raw_mask = pd->color_write_mask[i];
        if ((raw_mask & ~0xFu) != 0u)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "invalid color write mask");
        /* Metal MTLColorWriteMask: Alpha=1, Blue=2, Green=4, Red=8 -> GFX11 CB_TARGET_MASK R=1,G=2,B=4,A=8. */
        const uint32_t g2_mask = ((raw_mask & 8u) >> 3) | ((raw_mask & 4u) >> 1) |
                                 ((raw_mask & 2u) << 1) | ((raw_mask & 1u) << 3);
        if (g2_mask == 0u)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "zero color write mask unsupported");
        nvmtl_g2_blend_mode_t blend = NVMTL_G2_BLEND_OPAQUE;
        if (g2_rt_map_blend(pd, i, &blend) != 0)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "unsupported color blend state");

        pass.color_targets[i].gpu_va = ca->gpu_va;
        pass.color_targets[i].width = ca->width;
        pass.color_targets[i].height = ca->height;
        pass.color_targets[i].pitch_bytes = ca->pitch_bytes;
        pass.color_targets[i].format = cf;
        pass.color_targets[i].blend = blend;
        pass.color_targets[i].write_mask = (uint8_t)g2_mask;
        pass.color_targets[i].sample_count = sc;

        if (ca->load_action == NVMTL_G2_MTL_LOAD_CLEAR) {
            for (int k = 0; k < 4; k++) {
                if (!isfinite(ca->clear_color[k]))
                    return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_CLEAR, "non-finite color clear value");
            }
            if (i != 0u)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_CLEAR, "MRT1 clear unsupported (RT0 only)");
            if (sc != 1u)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_CLEAR, "MSAA color clear unsupported");
            if (ca->format != NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM &&
                ca->format != NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_CLEAR, "color clear format unsupported");
            need_color_clear = 1;
            need_any_clear = 1;
        }

        const int want_resolve = (ca->has_resolve != 0) ||
                                 ca->store_action == NVMTL_G2_MTL_STORE_MULTISAMPLE_RESOLVE ||
                                 ca->store_action == NVMTL_G2_MTL_STORE_STORE_AND_MULTISAMPLE_RESOLVE;
        if (want_resolve) {
            if (i != 0u)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_RESOLVE, "MRT1 resolve unsupported (RT0 only)");
            if (sc != 4u)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_MSAA, "resolve action requires 4x MSAA source");
            if (!ca->has_resolve)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_RESOLVE, "resolve store action without resolveTexture");
            const nvmtl_g2_color_format_t rcf = g2_rt_map_color_format(ca->resolve_format);
            if (rcf == NVMTL_G2_COLOR_FMT_NONE || rcf != cf)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_RESOLVE, "resolve target format mismatch");
            if (ca->resolve_width != ca->width || ca->resolve_height != ca->height)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_RESOLVE, "resolve target dimensions mismatch");
            if (!g2_rt_va_aligned(ca->resolve_gpu_va, NVMTL_GFX11_RT_BASE_ALIGN))
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_RESOLVE, "resolve target VA unaligned");
            if (ca->resolve_pitch_bytes < ca->width * bpp ||
                (ca->resolve_pitch_bytes & (NVMTL_GFX11_RT_PITCH_ALIGN - 1u)) != 0u ||
                (ca->resolve_pitch_bytes % bpp) != 0u ||
                (ca->resolve_pitch_bytes / bpp) == 0u ||
                (ca->resolve_pitch_bytes / bpp) > NVMTL_GFX11_RT_MAX_DIM)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_RESOLVE, "resolve target pitch invalid");
            const uint64_t dst_span = (uint64_t)ca->resolve_pitch_bytes * (uint64_t)ca->resolve_height;
            const uint64_t src_span = (uint64_t)ca->pitch_bytes * (uint64_t)ca->height * 4ull;
            if (!ca->native_buf || ca->native_buf_size < src_span)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_RESOLVE,
                                  "4x MSAA source lacks native VMID-B backing span for 4 sample planes");
            if (ca->resolve_native_buf && ca->resolve_native_buf_size < dst_span)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_RESOLVE, "resolve target lacks native VMID-B backing span");
            if (ca->resolve_gpu_va < ca->gpu_va + src_span && ca->gpu_va < ca->resolve_gpu_va + dst_span)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_RESOLVE, "resolve target aliases 4x source range");
            pass.color_targets[0].has_resolve = 1;
            pass.color_targets[0].resolve_gpu_va = ca->resolve_gpu_va;
            pass.color_targets[0].resolve_width = ca->resolve_width;
            pass.color_targets[0].resolve_height = ca->resolve_height;
            pass.color_targets[0].resolve_pitch_bytes = ca->resolve_pitch_bytes;
            pass.color_targets[0].resolve_format = rcf;
            need_resolve = 1;
        }
    }

    /* Depth / stencil attachment. */
    const int has_depth_att = (cap->has_depth && cap->depth.present) ? 1 : 0;
    nvmtl_g2_depth_format_t g2df = NVMTL_G2_DEPTH_FMT_NONE;
    if (has_depth_att) {
        const nvmtl_g2_runtime_depth_attachment *da = &cap->depth;
        if (da->has_resolve)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_RESOLVE, "depth/stencil resolve unsupported");
        if (da->sample_count != 0u && da->sample_count != sc)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_MSAA, "depth attachment sample_count mismatch");
        if (da->load_action != NVMTL_G2_MTL_LOAD_DONT_CARE &&
            da->load_action != NVMTL_G2_MTL_LOAD_LOAD &&
            da->load_action != NVMTL_G2_MTL_LOAD_CLEAR)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_CLEAR, "unsupported depth load action");
        if (da->store_action != NVMTL_G2_MTL_STORE_DONT_CARE &&
            da->store_action != NVMTL_G2_MTL_STORE_STORE)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_RESOLVE, "depth store action unsupported");
        if (da->stencil_load_action != NVMTL_G2_MTL_LOAD_DONT_CARE &&
            da->stencil_load_action != NVMTL_G2_MTL_LOAD_LOAD &&
            da->stencil_load_action != NVMTL_G2_MTL_LOAD_CLEAR)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_CLEAR, "unsupported stencil load action");
        if (da->stencil_store_action != NVMTL_G2_MTL_STORE_DONT_CARE &&
            da->stencil_store_action != NVMTL_G2_MTL_STORE_STORE)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_RESOLVE, "stencil store action unsupported");

        const uint32_t dfmt = da->format;
        const uint32_t sfmt = da->stencil_format;
        const int sep = da->stencil_separate ? 1 : 0;
        if (dfmt == NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT) {
            if (sfmt == 0u && !sep && da->stencil_gpu_va == 0ull) {
                g2df = NVMTL_G2_DEPTH_FMT_D32F;
            } else if (sfmt == NVMTL_G2_MTL_PIXEL_FORMAT_STENCIL8) {
                if (!sep || da->stencil_gpu_va == 0ull)
                    return g2_rt_fail(NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR,
                                      "D32F_S8 requires a separate 64 KiB-aligned stencil plane");
                g2df = NVMTL_G2_DEPTH_FMT_D32F_S8;
            } else if (sfmt == NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH24_UNORM_STENCIL8 ||
                       sfmt == NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8) {
                return g2_rt_fail(NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR,
                                  "combined D32F_S8 format is unsupported on GFX11 DB");
            } else if (cap->has_stencil_attachment != 0 || sfmt != 0u) {
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_FORMAT, "unsupported stencil attachment format");
            } else {
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_FORMAT, "unsupported depth attachment format");
            }
        } else if (dfmt == NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8) {
            /* GFX11 DB requires separate 64 KiB-aligned SW_64KB_Z_X Z and S8 planes. Accept a
             * Metal Depth32Float_Stencil8 attachment only when the backing has been split into
             * two distinct planes (stencil_separate != 0 and z_gpu_va != stencil_gpu_va); keep
             * unsplit combined surfaces fail-closed. */
            if (sep && da->z_gpu_va != 0ull && da->stencil_gpu_va != 0ull &&
                da->z_gpu_va != da->stencil_gpu_va &&
                (sfmt == 0u || sfmt == NVMTL_G2_MTL_PIXEL_FORMAT_STENCIL8 ||
                 sfmt == NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8)) {
                g2df = NVMTL_G2_DEPTH_FMT_D32F_S8;
            } else {
                return g2_rt_fail(NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR,
                                  "combined depth/stencil formats must be split into separate planes");
            }
        } else if (dfmt == NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH24_UNORM_STENCIL8) {
            return g2_rt_fail(NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR,
                              "combined depth/stencil formats must be split into separate planes");
        } else if (dfmt == NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH16_UNORM) {
            /* Wave 14 W14-NM1: Depth16Unorm -> DB_Z_INFO Z_16, depth-only (no stencil plane). */
            if (sfmt == 0u && !sep && da->stencil_gpu_va == 0ull &&
                cap->has_stencil_attachment == 0) {
                g2df = NVMTL_G2_DEPTH_FMT_D16;
            } else if (cap->has_stencil_attachment != 0 || sfmt != 0u || sep) {
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_FORMAT,
                                  "Depth16Unorm does not support a stencil attachment");
            } else {
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_FORMAT, "unsupported depth attachment format");
            }
        } else {
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_FORMAT, "unsupported depth attachment format");
        }
        if (!g2_rt_va_aligned(da->z_gpu_va, NVMTL_G2_DEPTH_BASE_ALIGN))
            return g2_rt_fail(NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR,
                              "GFX11 DB requires 64 KiB-aligned Z VA (SW_64KB_Z_X)");
        if (g2df == NVMTL_G2_DEPTH_FMT_D32F_S8 &&
            !g2_rt_va_aligned(da->stencil_gpu_va, NVMTL_G2_DEPTH_BASE_ALIGN))
            return g2_rt_fail(NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR,
                              "GFX11 DB requires 64 KiB-aligned S VA (SW_64KB_Z_X)");
        if (da->width == 0u || da->height == 0u || da->width > NVMTL_GFX11_RT_MAX_DIM ||
            da->height > NVMTL_GFX11_RT_MAX_DIM)
            return g2_rt_fail(NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR, "depth attachment dims invalid");
        if (n_att > 0u && (da->width != rt_w || da->height != rt_h))
            return g2_rt_fail(NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR, "depth attachment dims mismatch color");
        if (!isfinite(da->clear_depth))
            return g2_rt_fail(NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR, "non-finite clear depth");
        if (sc == 4u && g2df != NVMTL_G2_DEPTH_FMT_D32F)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_MSAA, "MSAA depth supports D32F only");
        if (da->stencil_load_action == NVMTL_G2_MTL_LOAD_CLEAR && g2df != NVMTL_G2_DEPTH_FMT_D32F_S8)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_CLEAR,
                              "stencil clear requires a separate D32F_S8 stencil plane");
        if (da->load_action == NVMTL_G2_MTL_LOAD_CLEAR || da->stencil_load_action == NVMTL_G2_MTL_LOAD_CLEAR)
            need_any_clear = 1;

        /* Wave 12 W12-NM2 + Wave 13 W13-NM1: honour MTLLoadActionClear by filling the host-mapped
         * VMID-B depth/stencil plane itself.
         *
         * G2 programs the DB with HTILE off (DB_HTILE_SURFACE=0, DB_HTILE_DATA_BASE=0, and
         * DB_Z_INFO.TILE_SURFACE_ENABLE=0), so it cannot use the DB hardware clear path. Crucially,
         * DB_RENDER_CONTROL.DEPTH_CLEAR_ENABLE / STENCIL_CLEAR_ENABLE must NOT be set to request a
         * clear: on GFX11 those bits switch the DB into its clear-pass mode and override the normal
         * depth/stencil test and write path of every draw in the pass (the live Gate 5b failure).
         * Mesa RADV never sets them; radeonsi only sets them around a single blitter clear draw
         * (si_clear.c:1030/1073). The plane is cleared here, before submission, instead.
         *
         * A cleared plane holds one repeated element, so the write is invariant under the
         * SW_64KB_Z_X element permutation and needs no tiling maths. A Clear action without a
         * host-mapped plane or without the fill bridge MUST fail closed -- silently skipping the
         * fill would draw against the allocator's zero-fill (depth 0.0 -> every Less fragment
         * rejected; stencil 0 vs a non-zero reference -> every Equal fragment rejected). */
        if (da->load_action == NVMTL_G2_MTL_LOAD_CLEAR) {
            if (!da->z_native_buf)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_CLEAR,
                                  "depth clear requires a host-mapped native VMID-B Z plane");
            if (!io->fill_native)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_CLEAR,
                                  "depth clear requires the host plane-fill bridge (no GPU depth clear exists without HTILE)");
            uint32_t depth_bits = 0u;
            if (g2df == NVMTL_G2_DEPTH_FMT_D16) {
                depth_bits = g2_rt_depth16_clear_pattern(da->clear_depth);
                if (io->fill_native(io->ctx, da->z_native_buf, 0ull, da->z_native_buf_size,
                                    2u, depth_bits) != 0)
                    return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_CLEAR, "depth plane clear fill failed");
            } else {
                {
                    const float cd = da->clear_depth;
                    memcpy(&depth_bits, &cd, sizeof depth_bits);
                }
                if (io->fill_native(io->ctx, da->z_native_buf, 0ull, da->z_native_buf_size,
                                4u, depth_bits) != 0)
                    return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_CLEAR, "depth plane clear fill failed");
            }
        }
        if (da->stencil_load_action == NVMTL_G2_MTL_LOAD_CLEAR) {
            if (!da->stencil_native_buf)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_CLEAR,
                                  "stencil clear requires a host-mapped native VMID-B S8 plane");
            if (!io->fill_native)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_CLEAR,
                                  "stencil clear requires the host plane-fill bridge (no GPU stencil clear exists without HTILE)");
            if (io->fill_native(io->ctx, da->stencil_native_buf, 0ull, da->stencil_native_buf_size,
                                1u, (uint32_t)da->clear_stencil) != 0)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_CLEAR, "stencil plane clear fill failed");
        }

        pass.depth_target.format = g2df;
        pass.depth_target.z_gpu_va = da->z_gpu_va;
        pass.depth_target.stencil_gpu_va = (g2df == NVMTL_G2_DEPTH_FMT_D32F_S8) ? da->stencil_gpu_va : 0ull;
        pass.depth_target.width = da->width;
        pass.depth_target.height = da->height;
        pass.depth_target.z_sw_mode = NVMTL_G2_ADDR_SW_64KB_Z_X;
        pass.depth_target.s_sw_mode = (g2df == NVMTL_G2_DEPTH_FMT_D32F_S8) ? NVMTL_G2_ADDR_SW_64KB_Z_X : 0u;
        pass.depth_target.clear_depth = da->clear_depth;
        pass.depth_target.clear_stencil = da->clear_stencil;
        pass.depth_target.z_read_only = da->z_read_only ? 1 : 0;
        pass.depth_target.stencil_read_only = (g2df == NVMTL_G2_DEPTH_FMT_D32F_S8 && da->stencil_read_only) ? 1 : 0;
        pass.depth_target.sample_count = sc;
        if (n_att == 0u) {
            rt_w = da->width;
            rt_h = da->height;
        }
    }

    /* Depth/stencil test state (pass-level reflects draw 0; per-draw deltas follow). */
    const nvmtl_g2_runtime_depth_stencil *ds = &cap->draw_fixed[0].ds;
    if (ds->depth_compare_function > 7u || ds->front_compare > 7u || ds->back_compare > 7u ||
        ds->front_read_mask > 0xFFu || ds->front_write_mask > 0xFFu ||
        ds->back_read_mask > 0xFFu || ds->back_write_mask > 0xFFu)
        return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "invalid depth/stencil compare or mask");

    if (!has_depth_att) {
        if (ds->depth_write_enable || ds->depth_compare_function != NVMTL_G2_MTL_CMP_ALWAYS ||
            ds->stencil_active)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "depth/stencil state without attachment");
        pass.depth_stencil.depth_test_enable = 0;
        pass.depth_stencil.depth_write_enable = 0;
        pass.depth_stencil.depth_compare_op = NVMTL_G2_CMP_ALWAYS;
        pass.depth_stencil.depth_clamp_enable = 0;
        pass.depth_stencil.stencil_test_enable = 0;
        pass.depth_stencil.backface_stencil_enable = 0;
        pass.depth_stencil.front_stencil.compare_op = NVMTL_G2_CMP_ALWAYS;
        pass.depth_stencil.front_stencil.fail_op = NVMTL_G2_STENCIL_OP_KEEP;
        pass.depth_stencil.front_stencil.depth_fail_op = NVMTL_G2_STENCIL_OP_KEEP;
        pass.depth_stencil.front_stencil.pass_op = NVMTL_G2_STENCIL_OP_KEEP;
        pass.depth_stencil.front_stencil.reference = 0u;
        pass.depth_stencil.front_stencil.read_mask = 0xFFu;
        pass.depth_stencil.front_stencil.write_mask = 0xFFu;
        pass.depth_stencil.back_stencil = pass.depth_stencil.front_stencil;
    } else {
        if (cap->draw_fixed[0].depth_clip_mode != NVMTL_G2_MTL_CLIP_CLIP &&
            cap->draw_fixed[0].depth_clip_mode != NVMTL_G2_MTL_CLIP_CLAMP)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "invalid depth clip mode");
        const int depth_test = (ds->depth_write_enable ||
                                ds->depth_compare_function != NVMTL_G2_MTL_CMP_ALWAYS) ? 1 : 0;
        pass.depth_stencil.depth_test_enable = depth_test;
        pass.depth_stencil.depth_write_enable = (depth_test && ds->depth_write_enable) ? 1 : 0;
        pass.depth_stencil.depth_compare_op = (nvmtl_g2_compare_op_t)ds->depth_compare_function;
        pass.depth_stencil.depth_clamp_enable = (cap->draw_fixed[0].depth_clip_mode == NVMTL_G2_MTL_CLIP_CLAMP) ? 1 : 0;

        if (ds->stencil_active) {
            if (g2df != NVMTL_G2_DEPTH_FMT_D32F_S8)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "stencil test requires separate D32F_S8 attachment");
            if (ds->front_reference > 0xFFu || ds->back_reference > 0xFFu)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "stencil reference exceeds 8 bits");
            uint32_t ff = 0u, fz = 0u, fp = 0u, bf_op = 0u, bz = 0u, bp = 0u;
            if (g2_rt_map_stencil_op(ds->front_fail, &ff) != 0 ||
                g2_rt_map_stencil_op(ds->front_depth_fail, &fz) != 0 ||
                g2_rt_map_stencil_op(ds->front_pass, &fp) != 0 ||
                g2_rt_map_stencil_op(ds->back_fail, &bf_op) != 0 ||
                g2_rt_map_stencil_op(ds->back_depth_fail, &bz) != 0 ||
                g2_rt_map_stencil_op(ds->back_pass, &bp) != 0)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "invalid stencil op");
            int bface = ds->backface_stencil_enable ? 1 : 0;
            if (!bface &&
                (ds->back_compare != ds->front_compare || ds->back_fail != ds->front_fail ||
                 ds->back_depth_fail != ds->front_depth_fail || ds->back_pass != ds->front_pass ||
                 ds->back_read_mask != ds->front_read_mask ||
                 ds->back_write_mask != ds->front_write_mask ||
                 ds->back_reference != ds->front_reference))
                bface = 1;
            pass.depth_stencil.stencil_test_enable = 1;
            pass.depth_stencil.backface_stencil_enable = bface;
            pass.depth_stencil.front_stencil.compare_op = (nvmtl_g2_compare_op_t)ds->front_compare;
            pass.depth_stencil.front_stencil.fail_op = (nvmtl_g2_stencil_op_t)ff;
            pass.depth_stencil.front_stencil.depth_fail_op = (nvmtl_g2_stencil_op_t)fz;
            pass.depth_stencil.front_stencil.pass_op = (nvmtl_g2_stencil_op_t)fp;
            pass.depth_stencil.front_stencil.reference = (uint8_t)ds->front_reference;
            pass.depth_stencil.front_stencil.read_mask = (uint8_t)ds->front_read_mask;
            pass.depth_stencil.front_stencil.write_mask = (uint8_t)ds->front_write_mask;
            if (bface) {
                pass.depth_stencil.back_stencil.compare_op = (nvmtl_g2_compare_op_t)ds->back_compare;
                pass.depth_stencil.back_stencil.fail_op = (nvmtl_g2_stencil_op_t)bf_op;
                pass.depth_stencil.back_stencil.depth_fail_op = (nvmtl_g2_stencil_op_t)bz;
                pass.depth_stencil.back_stencil.pass_op = (nvmtl_g2_stencil_op_t)bp;
                pass.depth_stencil.back_stencil.reference = (uint8_t)ds->back_reference;
                pass.depth_stencil.back_stencil.read_mask = (uint8_t)ds->back_read_mask;
                pass.depth_stencil.back_stencil.write_mask = (uint8_t)ds->back_write_mask;
            } else {
                pass.depth_stencil.back_stencil = pass.depth_stencil.front_stencil;
            }
        } else {
            pass.depth_stencil.stencil_test_enable = 0;
            pass.depth_stencil.backface_stencil_enable = 0;
            pass.depth_stencil.front_stencil.compare_op = NVMTL_G2_CMP_ALWAYS;
            pass.depth_stencil.front_stencil.fail_op = NVMTL_G2_STENCIL_OP_KEEP;
            pass.depth_stencil.front_stencil.depth_fail_op = NVMTL_G2_STENCIL_OP_KEEP;
            pass.depth_stencil.front_stencil.pass_op = NVMTL_G2_STENCIL_OP_KEEP;
            pass.depth_stencil.front_stencil.reference = 0u;
            pass.depth_stencil.front_stencil.read_mask = 0xFFu;
            pass.depth_stencil.front_stencil.write_mask = 0xFFu;
            pass.depth_stencil.back_stencil = pass.depth_stencil.front_stencil;
        }
    }

    /* Rasterizer / viewport / scissor (pass-level reflects draw 0; per-draw deltas follow). */
    if (cap->draw_fixed[0].cull_mode > NVMTL_G2_MTL_CULL_BACK)
        return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "invalid cull mode");
    pass.raster.cull_mode = (nvmtl_g2_cull_mode_t)cap->draw_fixed[0].cull_mode;
    if (cap->draw_fixed[0].front_face_winding == NVMTL_G2_MTL_WINDING_CW)
        pass.raster.front_face = NVMTL_G2_FRONT_FACE_CW;
    else if (cap->draw_fixed[0].front_face_winding == NVMTL_G2_MTL_WINDING_CCW)
        pass.raster.front_face = NVMTL_G2_FRONT_FACE_CCW;
    else
        return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "invalid front-facing winding");
    pass.raster.provoking_vtx_last = 0;
    pass.has_tessellation = 0;
    pass.has_geometry_shader = 0;
    pass.has_mesh_shader = 0;

    if (cap->draw_fixed[0].has_viewport) {
        const nvmtl_g2_viewport_t *vp = &cap->draw_fixed[0].viewport;
        if (!isfinite(vp->x) || !isfinite(vp->y) || !isfinite(vp->width) || !isfinite(vp->height) ||
            !isfinite(vp->min_depth) || !isfinite(vp->max_depth) || vp->width <= 0.0f ||
            vp->height <= 0.0f || vp->min_depth < 0.0f || vp->max_depth > 1.0f ||
            vp->min_depth > vp->max_depth)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "invalid viewport");
        pass.viewport = *vp;
    } else {
        pass.viewport.x = 0.0f;
        pass.viewport.y = 0.0f;
        pass.viewport.width = (float)rt_w;
        pass.viewport.height = (float)rt_h;
        pass.viewport.min_depth = 0.0f;
        pass.viewport.max_depth = 1.0f;
    }
    if (cap->draw_fixed[0].has_scissor) {
        const nvmtl_g2_scissor_t *sc = &cap->draw_fixed[0].scissor;
        if (rt_w == 0u || rt_h == 0u || sc->width == 0u || sc->height == 0u ||
            (uint64_t)sc->x + (uint64_t)sc->width > (uint64_t)rt_w ||
            (uint64_t)sc->y + (uint64_t)sc->height > (uint64_t)rt_h)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "scissor out of bounds");
        pass.has_scissor = 1;
        pass.scissor = *sc;
    } else {
        pass.has_scissor = 0;
    }

    /* ---- Compile shaders for every pipeline referenced by a draw ---------------------------------------------- */
    vs_cs = (nvmtl_g1_runtime_compiled_shader *)calloc(cap->n_pipes, sizeof(*vs_cs));
    ps_cs = (nvmtl_g1_runtime_compiled_shader *)calloc(cap->n_pipes, sizeof(*ps_cs));
    vs_isa_va = (uint64_t *)calloc(cap->n_pipes, sizeof(uint64_t));
    ps_isa_va = (uint64_t *)calloc(cap->n_pipes, sizeof(uint64_t));
    pipe_used = (int *)calloc(cap->n_pipes, sizeof(int));
    pipe_compiled = (int *)calloc(cap->n_pipes, sizeof(int));
    if (!vs_cs || !ps_cs || !vs_isa_va || !ps_isa_va || !pipe_used || !pipe_compiled) {
        free(vs_cs); free(ps_cs); free(vs_isa_va); free(ps_isa_va); free(pipe_used); free(pipe_compiled);
        fail_mask = NVMTL_G2_FB_NULL_OR_MALFORMED;
        fail_msg = "pipeline compile array allocation failed";
        goto fail;
    }
    for (uint32_t i = 0u; i < cap->draw_count; i++) {
        const uint32_t pidx = cap->draw_pipe_idx[i];
        if (pidx >= cap->n_pipes) {
            fail_mask = NVMTL_G2_FB_SHADER_COMPILE_REJECT;
            fail_msg = "draw references an unknown pipeline";
            goto fail;
        }
        pipe_used[pidx] = 1;
    }

    uint32_t max_scratch = 0u;
    const nvmtl_g1_runtime_compiled_shader *ps_texc = NULL;
    for (uint32_t pidx = 0u; pidx < cap->n_pipes; pidx++) {
        if (!pipe_used[pidx]) continue;
        const g2_rt_pipeline *pl = &cap->pipes[pidx];
        const nvmtl_g2_runtime_pipeline *pdi = &pl->desc;
        if (!pl->vs_air || !pl->vs_air[0] || !pl->ps_air || !pl->ps_air[0]) {
            fail_mask = NVMTL_G2_FB_SHADER_COMPILE_REJECT;
            fail_msg = "missing shader AIR";
            goto fail;
        }
        if (pdi->has_vertex_descriptor && pdi->vertex_attr_count == 0u) {
            fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
            fail_msg = "vertex descriptor declared without attributes";
            goto fail;
        }
        if (pdi->has_vertex_descriptor || pdi->vertex_attr_count > 0u) {
            const char *vmsg = NULL;
            if (g2_rt_validate_vdesc(pdi, &vmsg) != 0) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                fail_msg = vmsg ? vmsg : "unsupported vertex descriptor";
                goto fail;
            }
        }
        if (nvmtl_g2_runtime_compile_graphics_air(pl->vs_air, NULLARC_AIR_NIR_STAGE_VERTEX, &vs_cs[pidx]) != 0) {
            fail_mask = NVMTL_G2_FB_SHADER_COMPILE_REJECT;
            const char *cerr = nvmtl_g2_runtime_last_compile_error();
            if (cerr && cerr[0]) {
                (void)snprintf(g2_rt_tls_err_buf, sizeof g2_rt_tls_err_buf,
                               "VS Graphics ABI v2 compile rejected: %s", cerr);
                g2_rt_tls_err_buf[sizeof g2_rt_tls_err_buf - 1u] = '\0';
                fail_msg = g2_rt_tls_err_buf;
            } else {
                fail_msg = "VS Graphics ABI v2 compile rejected";
            }
            goto fail;
        }
        if (nvmtl_g2_runtime_compile_graphics_air(pl->ps_air, NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps_cs[pidx]) != 0) {
            fail_mask = NVMTL_G2_FB_SHADER_COMPILE_REJECT;
            const char *cerr = nvmtl_g2_runtime_last_compile_error();
            if (cerr && cerr[0]) {
                (void)snprintf(g2_rt_tls_err_buf, sizeof g2_rt_tls_err_buf,
                               "PS Graphics ABI v2 compile rejected: %s", cerr);
                g2_rt_tls_err_buf[sizeof g2_rt_tls_err_buf - 1u] = '\0';
                fail_msg = g2_rt_tls_err_buf;
            } else {
                fail_msg = "PS Graphics ABI v2 compile rejected";
            }
            goto fail;
        }
        if (ps_cs[pidx].spi_ps_input_cntl_count > NVMTL_G2_MAX_PS_INPUT_CNTL) {
            fail_mask = NVMTL_G2_FB_SHADER_COMPILE_REJECT;
            fail_msg = "PS SPI_PS_INPUT_CNTL count exceeds 16";
            goto fail;
        }
        if (!ps_texc && ps_cs[pidx].has_textures) ps_texc = &ps_cs[pidx];
        if ((vs_cs[pidx].rsrc2 & NVMTL_G1_RSRC2_SCRATCH_EN) != 0u && vs_cs[pidx].scratch_bytes_per_wave > max_scratch)
            max_scratch = vs_cs[pidx].scratch_bytes_per_wave;
        if ((ps_cs[pidx].rsrc2 & NVMTL_G1_RSRC2_SCRATCH_EN) != 0u && ps_cs[pidx].scratch_bytes_per_wave > max_scratch)
            max_scratch = ps_cs[pidx].scratch_bytes_per_wave;
        /* Pipeline attachment compatibility (format / count / sample / write-mask / blend). */
        if (pdi->color_attachment_count != n_att) {
            fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
            fail_msg = "pipeline color attachment count mismatch";
            goto fail;
        }
        const uint32_t psc = pdi->sample_count ? pdi->sample_count : 1u;
        if (psc != sc) {
            fail_mask = NVMTL_G2_FB_UNSUPPORTED_MSAA;
            fail_msg = "pipelines in one G2 pass disagree on sample_count";
            goto fail;
        }
        for (uint32_t ci = 0u; ci < n_att; ci++) {
            if (pdi->color_pixel_format[ci] != cap->color[ci].format) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_FORMAT;
                fail_msg = "pipeline color format != attachment format";
                goto fail;
            }
            const uint32_t raw_mask = pdi->color_write_mask[ci];
            if ((raw_mask & ~0xFu) != 0u) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                fail_msg = "invalid color write mask";
                goto fail;
            }
            const uint32_t g2_mask = ((raw_mask & 8u) >> 3) | ((raw_mask & 4u) >> 1) |
                                     ((raw_mask & 2u) << 1) | ((raw_mask & 1u) << 3);
            if (g2_mask == 0u) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                fail_msg = "zero color write mask unsupported";
                goto fail;
            }
            nvmtl_g2_blend_mode_t bm;
            if (g2_rt_map_blend(pdi, ci, &bm) != 0) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                fail_msg = "unsupported color blend state";
                goto fail;
            }
        }
        pipe_compiled[pidx] = 1;
    }

    /* Wave 14 W14-NM1: compile the built-in 4x MSAA resolve fullscreen VS + 4-plane box-filter PS through
     * the same Graphics ABI v2 compiler path. Any refusal fails the pass closed before ISA registration. */
    if (need_resolve) {
        if (g2_rt_compile_resolve_air(nvmtl_g2_resolve_vs_air, NULLARC_AIR_NIR_STAGE_VERTEX, &rv_cs) != 0) {
            fail_mask = NVMTL_G2_FB_SHADER_COMPILE_REJECT;
            fail_msg = "4x MSAA resolve VS Graphics ABI v2 compile rejected";
            goto fail;
        }
        have_rv = 1;
        if (g2_rt_compile_resolve_air(nvmtl_g2_resolve_ps_air, NULLARC_AIR_NIR_STAGE_FRAGMENT, &rp_cs) != 0) {
            fail_mask = NVMTL_G2_FB_SHADER_COMPILE_REJECT;
            const char *cerr = nvmtl_g2_runtime_last_compile_error();
            if (cerr && cerr[0]) {
                (void)snprintf(g2_rt_tls_err_buf, sizeof g2_rt_tls_err_buf,
                               "4x MSAA resolve PS Graphics ABI v2 compile rejected: %s", cerr);
                g2_rt_tls_err_buf[sizeof g2_rt_tls_err_buf - 1u] = '\0';
                fail_msg = g2_rt_tls_err_buf;
            } else {
                fail_msg = "4x MSAA resolve PS Graphics ABI v2 compile rejected";
            }
            goto fail;
        }
        have_rp = 1;
        if ((rv_cs.rsrc2 & NVMTL_G1_RSRC2_SCRATCH_EN) != 0u && rv_cs.scratch_bytes_per_wave > max_scratch)
            max_scratch = rv_cs.scratch_bytes_per_wave;
        if ((rp_cs.rsrc2 & NVMTL_G1_RSRC2_SCRATCH_EN) != 0u && rp_cs.scratch_bytes_per_wave > max_scratch)
            max_scratch = rp_cs.scratch_bytes_per_wave;
    }
    if (max_scratch > 0u && (max_scratch & 255u) != 0u) {
        fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
        fail_msg = "shader scratch_bytes_per_wave not 256B aligned";
        goto fail;
    }
    pass.attr_ring_va = io->attr_ring_va;
    pass.attr_ring_bytes = io->attr_ring_bytes;
    pass.fence_va = io->fence_va;
    pass.fence_seq = io->fence_seq;

    /* ---- Wave 7C / P10-3b: fragment texture/sampler Set-0 T#/S# descriptors ------------------------------- */
    if (cap->frag_tex_oob || cap->frag_samp_oob) {
        fail_mask = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
        fail_msg = "fragment texture/sampler slot index out of bounds";
        goto fail;
    }
    uint32_t n_tex_bound = 0u, n_samp_bound = 0u, tex_slot = 0u, samp_slot = 0u;
    for (uint32_t s = 0u; s < NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES; s++) {
        if ((cap->frag_tex_mask & (1u << s)) != 0u) { if (n_tex_bound == 0u) tex_slot = s; n_tex_bound++; }
    }
    for (uint32_t s = 0u; s < NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS; s++) {
        if ((cap->frag_samp_mask & (1u << s)) != 0u) { if (n_samp_bound == 0u) samp_slot = s; n_samp_bound++; }
    }
    if (ps_texc) {
        if (!ps_texc->has_textures || ps_texc->n_textures != 1u || ps_texc->n_samplers > 1u) {
            fail_mask = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
            fail_msg = "PS texture/sampler metadata unsupported (requires 1 texture + <=1 sampler)";
            goto fail;
        }
        if (n_tex_bound != 1u || n_samp_bound > 1u) {
            fail_mask = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
            fail_msg = "textured PS requires exactly one fragment texture and at most one sampler";
            goto fail;
        }
        if (io->set0_va == 0ull || (io->set0_va & 63ull) != 0ull ||
            (uint32_t)(io->set0_va >> 32) != NVMTL_PM4_DESC_PTR_HIGH ||
            !io->set0_cpu_buf || io->set0_cap < 64u) {
            fail_mask = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
            fail_msg = "textured G2 pass requires a 64B-aligned high-window Set-0 staging slot";
            goto fail;
        }
        uint32_t t_desc[8] = { 0u };
        uint32_t s_desc[4] = { 0u };
        if (nvmtl_g1_exec_encode_tex_desc(&cap->frag_tex[tex_slot], t_desc) != NVMTL_G1_EXEC_OK) {
            fail_mask = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
            fail_msg = "fragment texture T# encode rejected (unsupported format/tiling/VMID-B VA)";
            goto fail;
        }
        if (n_samp_bound == 1u) {
            if (nvmtl_g1_exec_encode_sampler_desc(&cap->frag_samp[samp_slot], s_desc) != NVMTL_G1_EXEC_OK) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
                fail_msg = "fragment sampler S# encode rejected";
                goto fail;
            }
        } else {
            nvmtl_g1_sampler_desc def_samp;
            memset(&def_samp, 0, sizeof def_samp);
            def_samp.min_filter = NVMTL_G1_FILTER_LINEAR;
            def_samp.mag_filter = NVMTL_G1_FILTER_LINEAR;
            def_samp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
            def_samp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
            def_samp.max_anisotropy = 1u;
            if (nvmtl_g1_exec_encode_sampler_desc(&def_samp, s_desc) != NVMTL_G1_EXEC_OK) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
                fail_msg = "default sampler S# encode rejected";
                goto fail;
            }
        }
        uint8_t *slot_cpu = (uint8_t *)io->set0_cpu_buf;
        memset(slot_cpu, 0, 64u);
        memcpy(slot_cpu + 0u, t_desc, 32u);
        memcpy(slot_cpu + 32u, s_desc, 16u);
        pass.n_frag_textures = 1u;
        pass.n_frag_samplers = n_samp_bound;
        pass.set0_table_va = io->set0_va;
        res_out->set0_bytes_written = 64u;
    } else if (n_tex_bound != 0u) {
        fail_mask = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
        fail_msg = "fragment texture bound to a PS without texture declarations";
        goto fail;
    }

    /* Wave 14 W14-NM1: resolve Set-0 table with four 2D T# descriptors (sample planes 0..3 at +0/+32/+64/+96). */
    if (need_resolve) {
        const uint32_t main_set0_bytes = (ps_texc != NULL) ? 64u : 0u;
        const uint32_t res_off = (main_set0_bytes + 63u) & ~63u;
        const uint32_t res_need = res_off + 128u;
        if (io->set0_va == 0ull || (io->set0_va & 63ull) != 0ull ||
            (uint32_t)(io->set0_va >> 32) != NVMTL_PM4_DESC_PTR_HIGH ||
            !io->set0_cpu_buf || io->set0_cap < res_need) {
            fail_mask = NVMTL_G2_FB_UNSUPPORTED_RESOLVE;
            fail_msg = "4x MSAA resolve requires a 64B-aligned high-window Set-0 staging slot (128B T# table)";
            goto fail;
        }
        uint8_t *rcpu = (uint8_t *)io->set0_cpu_buf + res_off;
        memset(rcpu, 0, 128u);
        for (uint32_t plane = 0u; plane < 4u; plane++) {
            uint32_t tdesc[8] = { 0u };
            if (g2_rt_build_msaa_plane_tdesc(&pass.color_targets[0], plane, tdesc, NULL) != 0) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_RESOLVE;
                fail_msg = "4x MSAA sample-plane T# encode rejected";
                goto fail;
            }
            memcpy(rcpu + (size_t)plane * 32u, tdesc, 32u);
        }
        resolve_set0_va = io->set0_va + (uint64_t)res_off;
        res_out->set0_bytes_written = res_need;
    }

    /* ---- Per-draw descriptors -------------------------------------------------------------------------------- */
    nvmtl_g2_draw_t draws[NVMTL_G2_MAX_DRAWS];
    memset(draws, 0, sizeof draws);
    const nvmtl_g1_runtime_compiled_shader *vs_ptrs[NVMTL_G2_MAX_DRAWS];
    const nvmtl_g1_runtime_compiled_shader *ps_ptrs[NVMTL_G2_MAX_DRAWS];
    const uint32_t draw_count = cap->draw_count;
    uint32_t indexed_count = 0u;
    uint32_t pipeline_switches = 0u, state_switches = 0u;
    uint32_t aux_used = 0u;
    nvmtl_g2_draw_state_t prev_state;
    memset(&prev_state, 0, sizeof prev_state);

    for (uint32_t i = 0u; i < draw_count; i++) {
        const nvmtl_g2_runtime_draw_desc *dd = &cap->draws[i];
        nvmtl_g2_draw_t *d = &draws[i];
        const uint32_t pidx = cap->draw_pipe_idx[i];
        if (pidx >= cap->n_pipes || !pipe_compiled[pidx]) {
            fail_mask = NVMTL_G2_FB_SHADER_COMPILE_REJECT;
            fail_msg = "draw references an uncompiled pipeline";
            goto fail;
        }
        const nvmtl_g1_runtime_compiled_shader *vsc = &vs_cs[pidx];
        const nvmtl_g1_runtime_compiled_shader *psc = &ps_cs[pidx];
        const nvmtl_g2_runtime_pipeline *pdi = &cap->pipes[pidx].desc;
        vs_ptrs[i] = vsc;
        ps_ptrs[i] = psc;

        if (dd->indirect || dd->tessellation) {
            fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
            fail_msg = "indirect/tessellation draws unsupported";
            goto fail;
        }
        nvmtl_g2_prim_type_t prim;
        if (g2_rt_map_prim(dd->mtl_prim_type, &prim) != 0) {
            fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
            fail_msg = "unsupported primitive topology";
            goto fail;
        }
        if (dd->instance_count == 0u) {
            fail_mask = NVMTL_G2_FB_NULL_OR_MALFORMED;
            fail_msg = "zero instance count";
            goto fail;
        }
        if (dd->base_instance > 0xFFFFFFFFull) {
            fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
            fail_msg = "base_instance exceeds 32 bits";
            goto fail;
        }

        /* Per-draw dynamic state. */
        nvmtl_g2_draw_state_t st;
        memset(&st, 0, sizeof st);
        const char *smsg = NULL;
        if (g2_rt_viewport_scissor_from_fixed(cap, rt_w, rt_h, i, &st, &smsg) != 0 ||
            g2_rt_cull_from_raw(cap->draw_fixed[i].cull_mode, &st.raster, &smsg) != 0 ||
            g2_rt_winding_from_raw(cap->draw_fixed[i].front_face_winding, &st.raster, &smsg) != 0 ||
            g2_rt_convert_ds(&cap->draw_fixed[i].ds, cap->draw_fixed[i].depth_clip_mode, g2df, has_depth_att,
                             &st.depth_stencil, &smsg) != 0) {
            fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
            fail_msg = smsg ? smsg : "unsupported per-draw state";
            goto fail;
        }
        for (uint32_t m = 0u; m < NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS; m++) {
            const uint32_t raw_mask = pdi->color_write_mask[m];
            if ((raw_mask & ~0xFu) != 0u) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "invalid color write mask"; goto fail;
            }
            const uint32_t g2_mask = ((raw_mask & 8u) >> 3) | ((raw_mask & 4u) >> 1) |
                                     ((raw_mask & 2u) << 1) | ((raw_mask & 1u) << 3);
            st.write_mask[m] = (uint8_t)g2_mask;
            if (g2_rt_map_blend(pdi, m, &st.blend[m]) != 0) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "unsupported color blend state"; goto fail;
            }
        }
        d->has_draw_state = 1;
        d->state = st;
        if (i > 0u) {
            if (cap->draw_pipe_idx[i] != cap->draw_pipe_idx[i - 1u]) pipeline_switches++;
            if (memcmp(&prev_state.viewport, &st.viewport, sizeof st.viewport) != 0 ||
                prev_state.has_scissor != st.has_scissor ||
                (st.has_scissor && memcmp(&prev_state.scissor, &st.scissor, sizeof st.scissor) != 0) ||
                memcmp(&prev_state.raster, &st.raster, sizeof st.raster) != 0 ||
                memcmp(&prev_state.depth_stencil, &st.depth_stencil, sizeof st.depth_stencil) != 0 ||
                memcmp(prev_state.blend, st.blend, sizeof st.blend) != 0 ||
                memcmp(prev_state.write_mask, st.write_mask, sizeof st.write_mask) != 0)
                state_switches++;
        }
        prev_state = st;

        /* VS buffer BDAs. Allowed slots = declared BDA slots ∪ vertex-descriptor layout slots. */
        const uint32_t vs_nb = vsc->n_buffers;
        const uint32_t ps_nb = psc->n_buffers;
        if (vs_nb > NVMTL_G2_MAX_BUFFER_SLOTS || ps_nb > NVMTL_G2_MAX_BUFFER_SLOTS) {
            fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "shader declares too many buffer BDAs"; goto fail;
        }
        uint32_t vs_allowed = (vs_nb >= 32u) ? 0xFFFFFFFFu : ((1u << vs_nb) - 1u);
        const int has_vdesc = (pdi->vertex_attr_count > 0u || pdi->has_vertex_descriptor) ? 1 : 0;
        if (has_vdesc) {
            for (uint32_t l = 0u; l < NVMTL_G2_MAX_BUFFER_SLOTS; l++)
                if (pdi->vertex_layouts[l].present) vs_allowed |= (1u << l);
        }
        const uint32_t vs_mask = cap->draw_vs_buf_mask[i];
        const uint32_t ps_mask = cap->draw_ps_buf_mask[i];
        /* Zero-buffer shaders ignore unused bound slots (legacy Metal behaviour); a shader that declares
         * buffers (or a vertex descriptor) is held strictly to those slots. */
        if (vs_nb > 0u || has_vdesc) {
            if ((vs_mask & ~vs_allowed) != 0u) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                fail_msg = "bound vertex buffer slot exceeds the shader's declared buffers";
                goto fail;
            }
        }
        if (vs_nb > 0u) {
            for (uint32_t b = 0u; b < vs_nb; b++) {
                if ((vs_mask & (1u << b)) == 0u) {
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "missing declared VS buffer BDA"; goto fail;
                }
            }
        }
        memset(d->vs.buffer_vas, 0, sizeof d->vs.buffer_vas);
        d->vs.n_buffers = vs_nb;
        for (uint32_t b = 0u; b < vs_nb; b++) {
            const g2_rt_buf_slot *vb = &cap->draw_vs_bufs[i][b];
            if (!vb->native_buf || !g2_rt_va_aligned(vb->va_b, 4u) || vb->size == 0ull || vb->offset >= vb->size) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                fail_msg = "VS buffer binding lacks valid aligned native VMID B backing";
                goto fail;
            }
            d->vs.buffer_vas[b] = vb->va_b;
        }
        d->vs.ubo_va = (vs_nb > 0u) ? d->vs.buffer_vas[0] : 0ull;
        if (!has_vdesc && vs_nb > 0u) {
            const g2_rt_buf_slot *vb0 = &cap->draw_vs_bufs[i][0];
            if (vb0->stride == 0u || vb0->stride > 16383u) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "vertex buffer stride invalid"; goto fail;
            }
            if ((uint64_t)vb0->stride > vb0->size - vb0->offset) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "vertex buffer smaller than one vertex stride"; goto fail;
            }
            if (!dd->indexed &&
                (dd->vertex_start > UINT64_MAX - (uint64_t)dd->vertex_count ||
                 dd->vertex_start + (uint64_t)dd->vertex_count >
                     (uint64_t)((vb0->size - vb0->offset) / vb0->stride) ||
                 dd->vertex_start + (uint64_t)dd->vertex_count > 0x7FFFFFFFull)) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "non-indexed vertex range exceeds VBO bounds"; goto fail;
            }
        }

        /* PS buffer BDAs. */
        const uint32_t ps_allowed = (ps_nb >= 32u) ? 0xFFFFFFFFu : ((1u << ps_nb) - 1u);
        if (ps_nb > 0u && (ps_mask & ~ps_allowed) != 0u) {
            fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
            fail_msg = "bound fragment buffer slot exceeds the shader's declared buffers";
            goto fail;
        }
        for (uint32_t b = 0u; b < ps_nb; b++) {
            if ((ps_mask & (1u << b)) == 0u) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "missing declared PS buffer BDA"; goto fail;
            }
        }
        memset(d->ps.buffer_vas, 0, sizeof d->ps.buffer_vas);
        d->ps.n_buffers = ps_nb;
        for (uint32_t b = 0u; b < ps_nb; b++) {
            const g2_rt_buf_slot *fb = &cap->draw_ps_bufs[i][b];
            if (!fb->native_buf || !g2_rt_va_aligned(fb->va_b, 4u) || fb->size == 0ull || fb->offset >= fb->size) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                fail_msg = "PS buffer binding lacks valid aligned native VMID B backing";
                goto fail;
            }
            d->ps.buffer_vas[b] = fb->va_b;
        }
        d->ps.ubo_va = (ps_nb > 0u) ? d->ps.buffer_vas[0] : 0ull;
        d->ps_uses_textures = psc->has_textures ? 1 : 0;

        /* Indexed / non-indexed draw parameters. */
        if (!dd->indexed) {
            if (dd->vertex_count == 0u) {
                fail_mask = NVMTL_G2_FB_NULL_OR_MALFORMED; fail_msg = "zero vertex count"; goto fail;
            }
            if (dd->vertex_start > 0x7FFFFFFFull) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "vertex_start exceeds INT32_MAX"; goto fail;
            }
            d->index_type = NVMTL_G2_INDEX_NONE;
            d->ibo_va = 0ull;
            d->ibo_max_indices = 0u;
            d->vertex_or_index_count = dd->vertex_count;
            d->base_vertex = (int32_t)dd->vertex_start;
        } else {
            if (dd->mtl_index_type != NVMTL_G2_MTL_INDEX_UINT16 &&
                dd->mtl_index_type != NVMTL_G2_MTL_INDEX_UINT32) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "unsupported index type"; goto fail;
            }
            if (dd->index_count == 0u) {
                fail_mask = NVMTL_G2_FB_NULL_OR_MALFORMED; fail_msg = "zero index count"; goto fail;
            }
            if (dd->base_vertex < 0 || dd->base_vertex > 0x7FFFFFFFll) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "base_vertex out of int32 range"; goto fail;
            }
            if (!dd->ibo_native_buf) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "index buffer lacks native VMID B backing"; goto fail;
            }
            const uint32_t elem = (dd->mtl_index_type == NVMTL_G2_MTL_INDEX_UINT32) ? 4u : 2u;
            if (!g2_rt_va_aligned(dd->ibo_va_b, elem) || (dd->ibo_offset % elem) != 0u ||
                dd->ibo_buf_size == 0ull || dd->ibo_offset >= dd->ibo_buf_size) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "index buffer VA/offset invalid"; goto fail;
            }
            const uint64_t avail = dd->ibo_buf_size - dd->ibo_offset;
            const uint64_t need = (uint64_t)dd->index_count * (uint64_t)elem;
            if (avail < need) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "index count exceeds index buffer range"; goto fail;
            }
            uint64_t max_idx = avail / elem;
            if (max_idx > 0xFFFFFFFFull) max_idx = 0xFFFFFFFFull;
            if (max_idx < dd->index_count) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "index buffer max index count invalid"; goto fail;
            }
            d->index_type = (elem == 4u) ? NVMTL_G2_INDEX_UINT32 : NVMTL_G2_INDEX_UINT16;
            d->ibo_va = dd->ibo_va_b;
            d->ibo_max_indices = (uint32_t)max_idx;
            d->vertex_or_index_count = dd->index_count;
            d->base_vertex = (int32_t)dd->base_vertex;
            indexed_count++;
        }

        /* Vertex descriptor -> per-attribute V# descriptors + optional vertex-input table. */
        d->has_vertex_descriptor = has_vdesc;
        d->vertex_attr_count = 0u;
        d->vbo_count = 0u;
        d->vbo_table_va = 0ull;
        d->vs.vin_table_va = 0ull;
        if (has_vdesc) {
            for (uint32_t a = 0u; a < pdi->vertex_attr_count; a++) {
                const nvmtl_g2_runtime_vertex_attr *at = &pdi->vertex_attrs[a];
                nvmtl_g2_vbo_format_t vf; uint32_t eb;
                if (g2_rt_map_vfmt(at->format, &vf, &eb) != 0 || at->attribute_index >= 32u ||
                    at->buffer_index >= NVMTL_G2_MAX_BUFFER_SLOTS ||
                    !pdi->vertex_layouts[at->buffer_index].present) {
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "unsupported vertex attribute/formats"; goto fail;
                }
                const nvmtl_g2_runtime_vertex_layout *ly = &pdi->vertex_layouts[at->buffer_index];
                const g2_rt_buf_slot *vb = &cap->draw_vs_bufs[i][at->buffer_index];
                if ((cap->draw_vs_buf_mask[i] & (1u << at->buffer_index)) == 0u || !vb->native_buf ||
                    !g2_rt_va_aligned(vb->va_b, 4u) || vb->size == 0ull || vb->offset >= vb->size) {
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "vertex descriptor buffer lacks native backing"; goto fail;
                }
                const uint32_t stride = ly->stride_dynamic ? vb->stride : ly->stride_bytes;
                if (stride == 0u || stride > 0x3FFFu) {
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "vertex descriptor stride invalid"; goto fail;
                }
                if ((uint64_t)at->offset >= (uint64_t)stride ||
                    (uint64_t)at->offset + (uint64_t)eb > (uint64_t)stride) {
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "vertex attribute offset/stride out of bounds"; goto fail;
                }
                const uint64_t avail = vb->size - vb->offset;
                if (avail < (uint64_t)stride) {
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "vertex buffer smaller than one layout stride"; goto fail;
                }
                const uint64_t num_rec = avail / (uint64_t)stride;
                if (num_rec == 0ull || num_rec > 0xFFFFFFFFull) {
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "vertex record bounds invalid"; goto fail;
                }
                if (ly->step_function == NVMTL_G2_MTL_VSTEP_PER_INSTANCE && (uint64_t)dd->instance_count > num_rec) {
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "per-instance vertex range exceeds VBO bounds"; goto fail;
                }
                const uint64_t gpu = vb->va_b + (uint64_t)at->offset;
                if (!g2_rt_va_aligned(gpu, 4u)) {
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "vertex attribute VA unaligned"; goto fail;
                }
                nvmtl_g2_vbo_binding_t bind;
                memset(&bind, 0, sizeof bind);
                bind.gpu_va = gpu;
                bind.size_bytes = (uint32_t)num_rec;
                bind.stride_bytes = stride;
                bind.format = vf;
                bind.num_records = (uint32_t)num_rec;
                d->vbos[d->vbo_count++] = bind;
                d->vertex_attrs[d->vertex_attr_count].location = at->attribute_index;
                d->vertex_attrs[d->vertex_attr_count].buffer_index = at->buffer_index;
                d->vertex_attrs[d->vertex_attr_count].offset_bytes = at->offset;
                d->vertex_attrs[d->vertex_attr_count].format = vf;
                d->vertex_attrs[d->vertex_attr_count].step_function = (nvmtl_g2_vertex_step_t)ly->step_function;
                d->vertex_attrs[d->vertex_attr_count].step_rate = ly->step_rate;
                d->vertex_attr_count++;
            }
            for (uint32_t l = 0u; l < NVMTL_G2_MAX_BUFFER_SLOTS; l++) {
                if (pdi->vertex_layouts[l].present)
                    d->vertex_layouts[d->vertex_layout_count++] = (nvmtl_g2_vertex_layout_t){
                        .buffer_index = l,
                        .stride_bytes = pdi->vertex_layouts[l].stride_dynamic ? cap->draw_vs_bufs[i][l].stride
                                                                             : pdi->vertex_layouts[l].stride_bytes,
                        .step_function = (nvmtl_g2_vertex_step_t)pdi->vertex_layouts[l].step_function,
                        .step_rate = pdi->vertex_layouts[l].step_rate };
            }
            const uint32_t vs_base = 2u * vs_nb + ((vsc->vs_param_exports > 0u) ? 4u : 0u);
            const int need_vin = (vsc->num_inputs > 0u) ? 1 : 0;
            if (need_vin) {
                if (io->aux_va == 0ull || (io->aux_va & 63ull) != 0ull || !io->aux_cpu_buf ||
                    io->aux_cap < aux_used + NVMTL_G2_RUNTIME_VIN_TABLE_BYTES) {
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                    fail_msg = "vertex stage_in requires a 64B-aligned aux staging slot";
                    goto fail;
                }
                uint8_t *tab = (uint8_t *)io->aux_cpu_buf + aux_used;
                memset(tab, 0, NVMTL_G2_RUNTIME_VIN_TABLE_BYTES);
                for (uint32_t a = 0u; a < d->vertex_attr_count; a++) {
                    const nvmtl_g2_vertex_attr_t *at = &d->vertex_attrs[a];
                    if (at->location >= 32u) continue;
                    uint8_t *e = tab + (size_t)at->location * 16u;
                    const uint64_t bva = cap->draw_vs_bufs[i][at->buffer_index].va_b;
                    uint32_t stride = 0u;
                    for (uint32_t l = 0u; l < d->vertex_layout_count; l++)
                        if (d->vertex_layouts[l].buffer_index == at->buffer_index) stride = d->vertex_layouts[l].stride_bytes;
                    memcpy(e + 0u, &bva, 8u);
                    memcpy(e + 8u, &stride, 4u);
                    memcpy(e + 12u, &at->offset_bytes, 4u);
                }
                d->vs.vin_table_va = io->aux_va + aux_used;
                aux_used += NVMTL_G2_RUNTIME_VIN_TABLE_BYTES;
            }
            const uint32_t inline_words = 16u - (vs_base + (need_vin ? 2u : 0u) + 2u);
            if (d->vbo_count > inline_words / 4u) {
                if (io->aux_va == 0ull || !io->aux_cpu_buf ||
                    io->aux_cap < aux_used + NVMTL_G2_RUNTIME_VBO_TABLE_BYTES) {
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                    fail_msg = "VBO V# table requires an aux staging slot";
                    goto fail;
                }
                uint8_t *vtab = (uint8_t *)io->aux_cpu_buf + aux_used;
                for (uint32_t v = 0u; v < d->vbo_count; v++) {
                    uint32_t vdesc[4];
                    if (nvmtl_g2_build_vbo_vdesc(&d->vbos[v], vdesc) != NVMTL_G2_OK) {
                        fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "VBO V# build failed"; goto fail;
                    }
                    memcpy(vtab + (size_t)v * 16u, vdesc, 16u);
                }
                d->vbo_table_va = io->aux_va + aux_used;
                aux_used += NVMTL_G2_RUNTIME_VBO_TABLE_BYTES;
            }
        } else if (vsc->num_inputs > 0u) {
            fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
            fail_msg = "VS declares stage_in inputs without a vertex descriptor";
            goto fail;
        }

        d->prim_type = prim;
        d->instance_count = dd->instance_count;
        d->first_instance = (uint32_t)dd->base_instance;

        d->vs.isa_va = 0ull;
        d->vs.wave_size = vsc->wave_size;
        d->vs.rsrc1 = vsc->rsrc1;
        d->vs.rsrc2 = vsc->rsrc2;
        d->vs.rsrc3 = vsc->rsrc3;
        d->vs.rsrc4 = vsc->rsrc4;
        d->vs.vs_param_exports = vsc->vs_param_exports;
        d->vs.user_sgpr_count = vsc->user_sgprs;

        d->ps.isa_va = 0ull;
        d->ps.wave_size = psc->wave_size;
        d->ps.rsrc1 = psc->rsrc1;
        d->ps.rsrc2 = psc->rsrc2;
        d->ps.rsrc3 = psc->rsrc3;
        d->ps.rsrc4 = psc->rsrc4;
        d->ps.spi_ps_input_ena = psc->spi_ps_input_ena;
        d->ps.spi_ps_input_addr = psc->spi_ps_input_addr;
        d->ps.num_interp = psc->spi_ps_in_control & 0x3Fu;
        d->ps.spi_shader_col_format = psc->spi_shader_col_format;
        d->ps.cb_shader_mask = psc->cb_shader_mask;
        d->ps.db_shader_control = psc->db_shader_control;
        d->ps.spi_baryc_cntl = psc->spi_baryc_cntl;
        d->ps.n_ps_input_cntl = psc->spi_ps_input_cntl_count;
        for (uint32_t k = 0u; k < psc->spi_ps_input_cntl_count && k < NVMTL_G2_MAX_PS_INPUT_CNTL; k++)
            d->ps.ps_input_cntl[k] = psc->spi_ps_input_cntl[k];
        d->ps.user_sgpr_count = psc->user_sgprs;
        d->ps.has_discard = psc->has_discard ? 1 : 0;
        d->ps.exports_depth = 0;

        const char *verr = NULL;
        if (g2_rt_validate_shader_meta(&pass, d, vsc, psc, &verr) != 0) {
            fail_mask = NVMTL_G2_FB_INVARIANT_REJECT;
            fail_msg = verr ? verr : "shader metadata invariant failed";
            goto fail;
        }
    }
    pass.draw_count = draw_count;
    pass.draws = draws;
    res_out->pipeline_switches = pipeline_switches;
    res_out->state_switches = state_switches;
    res_out->aux_bytes_written = aux_used;

    /* ---- Register compiled ISA in VMID B + allocate scratch ring (only after ALL state/descriptor checks) ---- */
    for (uint32_t pidx = 0u; pidx < cap->n_pipes; pidx++) {
        if (!pipe_compiled[pidx]) continue;
        if (g2_rt_register_isa(io, &vs_cs[pidx], &vs_isa_va[pidx]) != 0 ||
            g2_rt_register_isa(io, &ps_cs[pidx], &ps_isa_va[pidx]) != 0) {
            fail_mask = NVMTL_G2_FB_IO_OR_SUBMIT;
            fail_msg = "register_isa failed or returned misaligned VA";
            goto fail;
        }
    }
    if (need_resolve) {
        if (g2_rt_register_isa(io, &rv_cs, &rv_isa_va) != 0 ||
            g2_rt_register_isa(io, &rp_cs, &rp_isa_va) != 0) {
            fail_mask = NVMTL_G2_FB_IO_OR_SUBMIT;
            fail_msg = "resolve register_isa failed or returned misaligned VA";
            goto fail;
        }
    }
    if (max_scratch > 0u) {
        uint64_t scratch_va = 0ull;
        uint32_t scratch_bytes = 0u;
        if (io->alloc_scratch(io->ctx, max_scratch, NVMTL_G2_RUNTIME_DEFAULT_SCRATCH_WAVES,
                              &scratch_va, &scratch_bytes) != 0 ||
            !g2_rt_va_aligned(scratch_va, 256u) ||
            (uint64_t)scratch_bytes <
                (uint64_t)max_scratch * (uint64_t)NVMTL_G2_RUNTIME_DEFAULT_SCRATCH_WAVES) {
            fail_mask = NVMTL_G2_FB_IO_OR_SUBMIT;
            fail_msg = "alloc_scratch failed or returned undersized/unaligned scratch";
            goto fail;
        }
        pass.scratch_va = scratch_va;
        pass.scratch_waves = NVMTL_G2_RUNTIME_DEFAULT_SCRATCH_WAVES;
        pass.scratch_bytes_per_wave = max_scratch;
    }
    for (uint32_t i = 0u; i < draw_count; i++) {
        const uint32_t pidx = cap->draw_pipe_idx[i];
        draws[i].vs.isa_va = vs_isa_va[pidx];
        draws[i].ps.isa_va = ps_isa_va[pidx];
    }

    /* Wave 14 W14-NM1: build the 1x resolve continuation pass descriptor. */
    if (need_resolve) {
        const nvmtl_g2_color_target_t *src = &pass.color_targets[0];
        resolve_pass.color_target_count = 1u;
        resolve_pass.color_targets[0].gpu_va = src->resolve_gpu_va;
        resolve_pass.color_targets[0].width = src->resolve_width;
        resolve_pass.color_targets[0].height = src->resolve_height;
        resolve_pass.color_targets[0].pitch_bytes = src->resolve_pitch_bytes;
        resolve_pass.color_targets[0].format = src->resolve_format;
        resolve_pass.color_targets[0].blend = NVMTL_G2_BLEND_OPAQUE;
        resolve_pass.color_targets[0].write_mask = 0xFu;
        resolve_pass.color_targets[0].sample_count = 1u;
        resolve_pass.color_targets[0].has_resolve = 0;
        resolve_pass.depth_target.format = NVMTL_G2_DEPTH_FMT_NONE;
        resolve_pass.sample_count = 1u;
        resolve_pass.viewport.x = 0.0f;
        resolve_pass.viewport.y = 0.0f;
        resolve_pass.viewport.width = (float)src->resolve_width;
        resolve_pass.viewport.height = (float)src->resolve_height;
        resolve_pass.viewport.min_depth = 0.0f;
        resolve_pass.viewport.max_depth = 1.0f;
        resolve_pass.has_scissor = 0;
        resolve_pass.raster.cull_mode = NVMTL_G2_CULL_NONE;
        resolve_pass.raster.front_face = NVMTL_G2_FRONT_FACE_CCW;
        resolve_pass.raster.provoking_vtx_last = 0;
        resolve_pass.depth_stencil.depth_test_enable = 0;
        resolve_pass.depth_stencil.depth_write_enable = 0;
        resolve_pass.depth_stencil.depth_compare_op = NVMTL_G2_CMP_ALWAYS;
        resolve_pass.depth_stencil.stencil_test_enable = 0;
        resolve_pass.depth_stencil.backface_stencil_enable = 0;
        resolve_pass.depth_stencil.front_stencil.compare_op = NVMTL_G2_CMP_ALWAYS;
        resolve_pass.depth_stencil.front_stencil.fail_op = NVMTL_G2_STENCIL_OP_KEEP;
        resolve_pass.depth_stencil.front_stencil.depth_fail_op = NVMTL_G2_STENCIL_OP_KEEP;
        resolve_pass.depth_stencil.front_stencil.pass_op = NVMTL_G2_STENCIL_OP_KEEP;
        resolve_pass.depth_stencil.front_stencil.read_mask = 0xFFu;
        resolve_pass.depth_stencil.front_stencil.write_mask = 0xFFu;
        resolve_pass.depth_stencil.back_stencil = resolve_pass.depth_stencil.front_stencil;
        resolve_pass.attr_ring_va = io->attr_ring_va;
        resolve_pass.attr_ring_bytes = io->attr_ring_bytes;
        resolve_pass.scratch_va = pass.scratch_va;
        resolve_pass.scratch_waves = pass.scratch_waves;
        resolve_pass.scratch_bytes_per_wave = pass.scratch_bytes_per_wave;
        resolve_pass.fence_va = io->fence_va;
        resolve_pass.fence_seq = io->fence_seq;
        resolve_pass.n_frag_textures = 4u;
        resolve_pass.n_frag_samplers = 0u;
        resolve_pass.set0_table_va = resolve_set0_va;
        resolve_pass.is_resolve_pass = 1;
        resolve_pass.draw_count = 1u;
        resolve_pass.draws = &resolve_draw;

        resolve_draw.vs.isa_va = rv_isa_va;
        resolve_draw.vs.wave_size = rv_cs.wave_size;
        resolve_draw.vs.rsrc1 = rv_cs.rsrc1;
        resolve_draw.vs.rsrc2 = rv_cs.rsrc2;
        resolve_draw.vs.rsrc3 = rv_cs.rsrc3;
        resolve_draw.vs.rsrc4 = rv_cs.rsrc4;
        resolve_draw.vs.vs_param_exports = rv_cs.vs_param_exports;
        resolve_draw.vs.user_sgpr_count = rv_cs.user_sgprs;
        resolve_draw.vs.n_buffers = 0u;
        resolve_draw.vs.ubo_va = 0ull;
        resolve_draw.vs.vin_table_va = 0ull;

        resolve_draw.ps.isa_va = rp_isa_va;
        resolve_draw.ps.wave_size = rp_cs.wave_size;
        resolve_draw.ps.rsrc1 = rp_cs.rsrc1;
        resolve_draw.ps.rsrc2 = rp_cs.rsrc2;
        resolve_draw.ps.rsrc3 = rp_cs.rsrc3;
        resolve_draw.ps.rsrc4 = rp_cs.rsrc4;
        resolve_draw.ps.spi_ps_input_ena = rp_cs.spi_ps_input_ena;
        resolve_draw.ps.spi_ps_input_addr = rp_cs.spi_ps_input_addr;
        resolve_draw.ps.num_interp = rp_cs.spi_ps_in_control & 0x3Fu;
        resolve_draw.ps.spi_shader_col_format = rp_cs.spi_shader_col_format;
        resolve_draw.ps.cb_shader_mask = rp_cs.cb_shader_mask;
        resolve_draw.ps.db_shader_control = rp_cs.db_shader_control;
        resolve_draw.ps.spi_baryc_cntl = rp_cs.spi_baryc_cntl;
        resolve_draw.ps.n_ps_input_cntl = rp_cs.spi_ps_input_cntl_count;
        for (uint32_t k = 0u; k < rp_cs.spi_ps_input_cntl_count && k < NVMTL_G2_MAX_PS_INPUT_CNTL; k++)
            resolve_draw.ps.ps_input_cntl[k] = rp_cs.spi_ps_input_cntl[k];
        resolve_draw.ps.user_sgpr_count = rp_cs.user_sgprs;
        resolve_draw.ps.n_buffers = 0u;
        resolve_draw.ps.ubo_va = 0ull;
        resolve_draw.ps.has_discard = rp_cs.has_discard ? 1 : 0;
        resolve_draw.ps.exports_depth = 0;
        resolve_draw.ps_uses_textures = 1;
        resolve_draw.prim_type = NVMTL_G2_PRIM_TRILIST;
        resolve_draw.index_type = NVMTL_G2_INDEX_NONE;
        resolve_draw.vertex_or_index_count = 3u;
        resolve_draw.instance_count = 1u;
        resolve_draw.first_instance = 0u;
        resolve_draw.base_vertex = 0;
        resolve_draw.vbo_count = 0u;
        resolve_draw.has_draw_state = 0;
        resolve_draw.has_vertex_descriptor = 0;

        const char *rmerr = NULL;
        if (g2_rt_validate_shader_meta(&resolve_pass, &resolve_draw, &rv_cs, &rp_cs, &rmerr) != 0) {
            fail_mask = NVMTL_G2_FB_INVARIANT_REJECT;
            fail_msg = rmerr ? rmerr : "resolve shader metadata invariant failed";
            goto fail;
        }
    }

    /* ---- Classify, emit, re-validate every GFX11 invariant --------------------------------------------------- */
    nvmtl_g2_eligibility_t elig = nvmtl_g2_classify_pass(&pass);
    if (!elig.eligible || elig.reject_mask != 0u) {
        const uint64_t fb = g2_rt_reject_bits_to_fb(elig.reject_mask);
        fail_mask = fb ? fb : NVMTL_G2_FB_UNSUPPORTED_STATE;
        fail_msg = "G2 pass classification rejected";
        goto fail;
    }

    uint32_t *ib_buf = (uint32_t *)calloc((size_t)NVMTL_G2_RUNTIME_MAX_IB_DWORDS, sizeof(uint32_t));
    if (!ib_buf) {
        fail_mask = NVMTL_G2_FB_NULL_OR_MALFORMED;
        fail_msg = "IB allocation failed";
        goto fail;
    }
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, ib_buf, (size_t)(NVMTL_G2_RUNTIME_MAX_IB_DWORDS - 2u));

    /* Optional verified G0 solid fullscreen clear prefix (MTLLoadActionClear on 1x RT0). */
    if (need_color_clear) {
        if (g2_rt_emit_color_clear_prefix(io, &cap->color[0], &ib, &fail_mask, &fail_msg) != 0) {
            free(ib_buf);
            goto fail;
        }
    }
    const size_t pass_start = ib.ndw;
    const uint64_t final_fence_va = pass.fence_va;
    if (need_resolve) {
        /* The final 64-bit EOP fence belongs to the resolve continuation pass; the main pass still emits
         * its PWS flush + ACQUIRE pair (split PWS/fence invariant preserved). */
        pass.fence_va = 0ull;
        pass.fence_seq = 0ull;
    }
    nvmtl_g2_eligibility_t elig2;
    memset(&elig2, 0, sizeof elig2);
    const nvmtl_g2_status_t est = nvmtl_g2_emit_pass(&ib, &pass, &elig2);
    if (est != NVMTL_G2_OK) {
        if (est == NVMTL_G2_ERR_OVERFLOW) {
            fail_mask = NVMTL_G2_FB_NULL_OR_MALFORMED;
            fail_msg = "G2 IB capacity overflow";
        } else if (est == NVMTL_G2_ERR_INELIGIBLE || !elig2.eligible) {
            const uint64_t fb = g2_rt_reject_bits_to_fb(elig2.reject_mask);
            fail_mask = fb ? fb : NVMTL_G2_FB_UNSUPPORTED_STATE;
            fail_msg = "G2 emitter classified pass ineligible";
        } else {
            fail_mask = NVMTL_G2_FB_INVARIANT_REJECT;
            fail_msg = "G2 emitter self-validation failed";
        }
        free(ib_buf);
        goto fail;
    }
    const size_t pass_ndw = ib.ndw - pass_start;
    if (ib.ndw > ib_cap_dw || ib.ndw > (size_t)(NVMTL_G2_RUNTIME_MAX_IB_DWORDS - 2u)) {
        free(ib_buf);
        fail_mask = NVMTL_G2_FB_NULL_OR_MALFORMED;
        fail_msg = "G2 IB exceeds capacity";
        goto fail;
    }
    const char *verr = NULL;
    if (nvmtl_g2_runtime_validate_ib_invariants(ib.buf + pass_start, pass_ndw, &pass, vs_ptrs, ps_ptrs,
                                               draw_count, &verr) != 0) {
        free(ib_buf);
        fail_mask = NVMTL_G2_FB_INVARIANT_REJECT;
        fail_msg = verr ? verr : "G2 invariant validator rejected emitted IB";
        goto fail;
    }

    /* Wave 14 W14-NM1: optional validated 4x -> 1x GFX11 resolve continuation pass. */
    if (need_resolve) {
        if (nvmtl_g2_emit_interpass_barrier(&ib, elig2.needs_depth ? 1 : 0,
                                            resolve_pass.color_targets[0].width,
                                            resolve_pass.color_targets[0].height) != NVMTL_G2_OK) {
            free(ib_buf);
            fail_mask = NVMTL_G2_FB_NULL_OR_MALFORMED;
            fail_msg = "resolve inter-pass barrier IB overflow";
            goto fail;
        }
        const size_t res_start = ib.ndw;
        nvmtl_g2_eligibility_t relig;
        memset(&relig, 0, sizeof relig);
        const nvmtl_g2_status_t rest = nvmtl_g2_emit_pass_ex(&ib, &resolve_pass, &relig, 0);
        if (rest != NVMTL_G2_OK) {
            free(ib_buf);
            if (rest == NVMTL_G2_ERR_OVERFLOW) {
                fail_mask = NVMTL_G2_FB_NULL_OR_MALFORMED;
                fail_msg = "resolve continuation IB capacity overflow";
            } else if (rest == NVMTL_G2_ERR_INELIGIBLE || !relig.eligible) {
                const uint64_t fb = g2_rt_reject_bits_to_fb(relig.reject_mask);
                fail_mask = fb ? fb : NVMTL_G2_FB_UNSUPPORTED_RESOLVE;
                fail_msg = "resolve continuation pass classified ineligible";
            } else {
                fail_mask = NVMTL_G2_FB_INVARIANT_REJECT;
                fail_msg = "resolve continuation emitter self-validation failed";
            }
            goto fail;
        }
        const size_t res_ndw = ib.ndw - res_start;
        const nvmtl_g1_runtime_compiled_shader *rvs[1] = { &rv_cs };
        const nvmtl_g1_runtime_compiled_shader *rps[1] = { &rp_cs };
        const char *rverr = NULL;
        if (nvmtl_g2_runtime_validate_ib_invariants_ex(ib.buf + res_start, res_ndw, &resolve_pass,
                                                       rvs, rps, 1u, 0, &rverr) != 0) {
            free(ib_buf);
            fail_mask = NVMTL_G2_FB_INVARIANT_REJECT;
            fail_msg = rverr ? rverr : "resolve invariant validator rejected emitted suffix";
            goto fail;
        }
        nvmtl_g2_validate_info_t vwhole;
        if (nvmtl_g2_validate_ib_ex(ib.buf + pass_start, ib.ndw - pass_start,
                                    final_fence_va != 0ull ? 1 : 0, 1, &vwhole) != NVMTL_G2_OK) {
            free(ib_buf);
            fail_mask = NVMTL_G2_FB_INVARIANT_REJECT;
            fail_msg = vwhole.error_reason ? vwhole.error_reason : "combined resolve IB validation failed";
            goto fail;
        }
    }
    if (ib.ndw > ib_cap_dw || ib.ndw > (size_t)(NVMTL_G2_RUNTIME_MAX_IB_DWORDS - 2u)) {
        free(ib_buf);
        fail_mask = NVMTL_G2_FB_NULL_OR_MALFORMED;
        fail_msg = "G2 IB with clear/resolve exceeds capacity";
        goto fail;
    }

    memcpy(ib_out, ib.buf, ib.ndw * sizeof(uint32_t));
    *ib_ndw_out = ib.ndw;

    const uint32_t ds_draws = has_depth_att ? draw_count : 0u;
    const uint32_t mrt_draws = (n_att == 2u) ? draw_count : 0u;
    res_out->seqno = 0ull;
    res_out->ib_dwords = (uint32_t)ib.ndw;
    res_out->draws_emitted = draw_count;
    res_out->indexed_draws = indexed_count;
    res_out->depth_stencil_draws = ds_draws;
    res_out->mrt_draws = mrt_draws;
    res_out->sample_count = sc;
    res_out->textured = (pass.n_frag_textures > 0u) ? draw_count : 0u;
    res_out->resolve_emitted = need_resolve ? 1u : 0u;
    res_out->clear_emitted = need_any_clear ? 1u : 0u;
    res_out->elig = elig2;

    free(ib_buf);
    if (have_rv) nvmtl_g1_runtime_compiled_shader_free(&rv_cs);
    if (have_rp) nvmtl_g1_runtime_compiled_shader_free(&rp_cs);
    if (vs_cs) for (uint32_t pidx = 0u; pidx < cap->n_pipes; pidx++) nvmtl_g1_runtime_compiled_shader_free(&vs_cs[pidx]);
    if (ps_cs) for (uint32_t pidx = 0u; pidx < cap->n_pipes; pidx++) nvmtl_g1_runtime_compiled_shader_free(&ps_cs[pidx]);
    free(vs_cs); free(ps_cs); free(vs_isa_va); free(ps_isa_va); free(pipe_used); free(pipe_compiled);
    return 0;

fail:
    g2_rt_tls_err = fail_msg;
    g2_rt_last_fail_mask = fail_mask ? fail_mask : NVMTL_G2_FB_UNSUPPORTED_STATE;
    if (fail_mask_out) *fail_mask_out = g2_rt_last_fail_mask;
    if (!g2_rt_suppress_telemetry) {
        nvmtl_g2_runtime_note_attempt_fallback(g2_rt_last_fail_mask);
        g2_rt_emit_refusal_log(g2_rt_last_fail_mask, fail_msg);
    }
    if (have_rv) nvmtl_g1_runtime_compiled_shader_free(&rv_cs);
    if (have_rp) nvmtl_g1_runtime_compiled_shader_free(&rp_cs);
    if (vs_cs) for (uint32_t pidx = 0u; pidx < cap->n_pipes; pidx++) nvmtl_g1_runtime_compiled_shader_free(&vs_cs[pidx]);
    if (ps_cs) for (uint32_t pidx = 0u; pidx < cap->n_pipes; pidx++) nvmtl_g1_runtime_compiled_shader_free(&ps_cs[pidx]);
    free(vs_cs); free(ps_cs); free(vs_isa_va); free(ps_isa_va); free(pipe_used); free(pipe_compiled);
    return -1;
}

int nvmtl_g2_runtime_encode_pass_ib(const nvmtl_g2_runtime_capture *cap,
                                    const nvmtl_g2_runtime_submit_io *io,
                                    uint32_t *ib_out,
                                    size_t ib_cap_dw,
                                    size_t *ib_ndw_out,
                                    nvmtl_g2_runtime_submit_result *res_out,
                                    uint64_t *fail_mask_out)
{
    const int saved = g2_rt_suppress_telemetry;
    g2_rt_suppress_telemetry = 1;
    const int rc = g2_rt_encode_pass_internal(cap, io, 0, ib_out, ib_cap_dw, ib_ndw_out, res_out, fail_mask_out);
    if (rc != 0 && fail_mask_out && *fail_mask_out == NVMTL_G2_FB_NONE)
        *fail_mask_out = g2_rt_last_fail_mask;
    g2_rt_suppress_telemetry = saved;
    return rc;
}

int nvmtl_g2_runtime_encode_and_submit(const nvmtl_g2_runtime_capture *cap,
                                       const nvmtl_g2_runtime_submit_io *io,
                                       nvmtl_g2_runtime_submit_result *res_out)
{
    g2_rt_tls_err = NULL;
    if (res_out) memset(res_out, 0, sizeof *res_out);
    (void)__atomic_fetch_add(&g2_rt_st_attempts, 1ull, __ATOMIC_RELAXED);

    if (!cap || !io || !res_out)
        return g2_rt_fail(NVMTL_G2_FB_NULL_OR_MALFORMED, "null capture/io/result");

    uint32_t *ib_buf = (uint32_t *)calloc((size_t)NVMTL_G2_RUNTIME_MAX_IB_DWORDS, sizeof(uint32_t));
    if (!ib_buf)
        return g2_rt_fail(NVMTL_G2_FB_NULL_OR_MALFORMED, "IB allocation failed");

    size_t ib_ndw = 0u;
    uint64_t fail_mask = NVMTL_G2_FB_NONE;
    const int saved = g2_rt_suppress_telemetry;
    g2_rt_suppress_telemetry = 0;
    const int enc_rc = g2_rt_encode_pass_internal(cap, io, 1, ib_buf,
                                                  (size_t)(NVMTL_G2_RUNTIME_MAX_IB_DWORDS - 2u),
                                                  &ib_ndw, res_out, &fail_mask);
    g2_rt_suppress_telemetry = saved;
    if (enc_rc != 0) {
        free(ib_buf);
        return -1;
    }

    ib_buf[ib_ndw] = NVMTL_PM4_VERIFIED_CLEAR_NOP;
    ib_buf[ib_ndw + 1u] = NVMTL_PM4_VERIFIED_CLEAR_NOP;
    const uint32_t total_dwords = (uint32_t)(ib_ndw + 2u);

    uint64_t p_va[NVMTL_G2_RUNTIME_MAX_POISON];
    uint64_t p_sz[NVMTL_G2_RUNTIME_MAX_POISON];
    const int n_poison = nvmtl_g2_runtime_capture_poison(cap, p_va, p_sz, NVMTL_G2_RUNTIME_MAX_POISON);
    if (n_poison < 0) {
        free(ib_buf);
        return g2_rt_fail(NVMTL_G2_FB_NULL_OR_MALFORMED, "poison range collection overflow");
    }
    uint64_t seqno = 0ull;
    const int sret = io->submit_ib(io->ctx, ib_buf, total_dwords,
                                   n_poison > 0 ? p_va : NULL, n_poison > 0 ? p_sz : NULL,
                                   (uint32_t)n_poison, &seqno);
    free(ib_buf);
    if (sret != 0)
        return g2_rt_fail(NVMTL_G2_FB_IO_OR_SUBMIT, "raw IB submit failed");

    nvmtl_g2_runtime_note_attempt_hit(res_out->draws_emitted, res_out->indexed_draws,
                                      res_out->depth_stencil_draws, res_out->mrt_draws);
    nvmtl_g2_runtime_note_switch_hit(res_out->pipeline_switches, res_out->state_switches);
    nvmtl_g2_runtime_note_closure_hit(res_out->textured, res_out->sample_count == 4u ? 1u : 0u,
                                      res_out->resolve_emitted, res_out->clear_emitted);
    res_out->seqno = seqno;
    res_out->ib_dwords = total_dwords;
    return 0;
}
