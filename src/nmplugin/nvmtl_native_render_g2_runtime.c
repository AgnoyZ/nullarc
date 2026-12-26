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
#include "nvmtl_g2_private_mirror.h"   /* Item 275: fail-closed A-authoritative Private G2 buffer mirror */
#include "nvmtl_g2_managed_mirror.h"   /* Item 287: ordered Managed G2 VMID-B snapshot mirror */
/* Item 315 stage 3C: checked pipeline-shape adapter and contextual shape->legacy FB mapper. */
#include "nvmtl_g2_runtime_adapter.h"
#include "nvmtl_g2_shape_fb_map.h"

#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_air_nir_loader.h"
#include "nvmtl_pm4_compute.h"
#include "nvmtl_pm4_gfx11_render_ext.h"

/* Wave 18C W18C-NM2 (Item 273): shared GFX11 SPI_BARYC_CNTL whitelist. Binds to W18C-NM1's authoritative
 * header when present; the fallback keeps this translation unit standalone on origin/main. */
#if defined(__has_include)
#if __has_include("nvmtl_gfx11_spi_baryc.h")
#include "nvmtl_gfx11_spi_baryc.h"
#endif
#endif
#ifndef NVMTL_GFX11_SPI_BARYC_H
#define NVMTL_GFX11_SPI_BARYC_SAMPLE          0x00020000u
#define NVMTL_GFX11_SPI_BARYC_CENTER          0x00000000u
#define NVMTL_GFX11_SPI_BARYC_POS_FLOAT_MASK  0x00000F00u
#define NVMTL_GFX11_SPI_BARYC_VALID_MASK      0x00030000u
static inline __attribute__((unused)) int nvmtl_gfx11_spi_baryc_valid_1x_raw(uint32_t cntl) {
    return (cntl == NVMTL_GFX11_SPI_BARYC_SAMPLE ||
            cntl == NVMTL_GFX11_SPI_BARYC_CENTER) ? 1 : 0;
}
static inline int nvmtl_gfx11_spi_baryc_valid(uint32_t cntl, uint32_t spi_ps_input_ena) {
    if ((cntl & ~NVMTL_GFX11_SPI_BARYC_VALID_MASK) != 0u) return 0;
    if (cntl == NVMTL_GFX11_SPI_BARYC_SAMPLE) return 1;
    if (cntl == NVMTL_GFX11_SPI_BARYC_CENTER)
        return (spi_ps_input_ena & NVMTL_GFX11_SPI_BARYC_POS_FLOAT_MASK) != 0u;
    return 0;
}
#endif

/* Wave 18C W18C-NM2 (Item 273): thread-local formatted invariant error buffer so compile/meta validation
 * diagnostics carry the exact BARYC/ENA hex values and binding counts without clobbering the compile error. */
static _Thread_local char g2_rt_tls_inv_err[320];

static const char *g2_rt_inv_errf(const char *fmt, ...)
{
    if (!fmt) {
        g2_rt_tls_inv_err[0] = '\0';
        return g2_rt_tls_inv_err;
    }
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(g2_rt_tls_inv_err, sizeof g2_rt_tls_inv_err, fmt, ap);
    va_end(ap);
    g2_rt_tls_inv_err[sizeof g2_rt_tls_inv_err - 1u] = '\0';
    return g2_rt_tls_inv_err;
}

/* Wave 17 W17-NM2 (Item 269): 8 T# + 8 S# = 16 Set-0 slots x 32B = 512B must fit both the runtime
 * Set-0 staging slot and the GFX11 mixed descriptor-table contract; core and runtime caps stay in lockstep. */
_Static_assert(NVMTL_G2_MAX_FRAG_TEXTURES == NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES,
               "G2 core/runtime fragment texture caps must match");
_Static_assert(NVMTL_G2_MAX_FRAG_SAMPLERS == NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS,
               "G2 core/runtime fragment sampler caps must match");
_Static_assert(NVMTL_G2_MAX_FRAG_TEX_SLOTS == NVMTL_G2_RUNTIME_MAX_FRAG_SLOTS,
               "G2 core/runtime fragment slot caps must match");
_Static_assert(NVMTL_G2_RUNTIME_MAX_FRAG_SLOTS * NVMTL_GFX11_TEX_DESC_BYTES <=
                   NVMTL_G1_RUNTIME_DEFAULT_SET0_BYTES,
               "G2 Set-0 table must fit the default runtime staging slot");
_Static_assert(NVMTL_G2_RUNTIME_MAX_FRAG_SLOTS * NVMTL_GFX11_TEX_DESC_BYTES <= NVMTL_SET0_MIXED_MAX_BYTES,
               "G2 Set-0 table must fit the GFX11 mixed descriptor-table limit");

/* Wave 17B (Item 269): vertex-format conversion staging bounds. */
#define G2_VIN_STAGE_ALIGN             16u
#define G2_VIN_CONVERT_MAX_VERTS       4096u
#define G2_VIN_CONVERT_MAX_BYTES       (1u << 20)
#define G2_VIN_CONVERT_MAX_TOTAL       (4u << 20)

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

static void g2_rt_emit_log_line(const char *line)
{
    if (!line) return;
    pthread_mutex_lock(&g2_rt_log_lock);
    nvmtl_g2_runtime_log_fn hook = g2_rt_log_hook;
    void *ctx = g2_rt_log_hook_ctx;
    pthread_mutex_unlock(&g2_rt_log_lock);
    const int log_on = nvmtl_g2_runtime_log_enabled();
    if (!hook && !log_on) return;
    if (hook) hook(line, ctx);
    else fprintf(stderr, "%s\n", line);
}

void nvmtl_g2_runtime_log_line(const char *line)
{
    g2_rt_emit_log_line(line);
}

static void g2_rt_emit_refusal_log(uint64_t mask, const char *why)
{
    char line[1024];
    (void)snprintf(line, sizeof line, "nvmtl-g2: refuse mask=0x%llx reason=%s",
                   (unsigned long long)mask, (why && why[0]) ? why : "unknown");
    line[sizeof line - 1u] = '\0';
    g2_rt_emit_log_line(line);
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
        if (!nvmtl_gfx11_spi_baryc_valid(sh->spi_baryc_cntl, sh->spi_ps_input_ena)) {
            if (err) *err = g2_rt_inv_errf(
                "PS SPI_BARYC_CNTL=0x%08x SPI_PS_INPUT_ENA=0x%08x invalid (allowed 0x00020000, or 0x00000000 with POS_FLOAT_ENA; "
                "n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
                sh->spi_baryc_cntl, sh->spi_ps_input_ena, sh->n_textures, sh->n_samplers,
                sh->n_buffers, sh->num_inputs, sh->user_sgprs);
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

/* Wave 16 W16-NM2: copy a Graphics ABI v2 compile result into the driver's compiled-shader view (mirrors the
 * G1 runtime converter; duplicated locally so the FC bridge path stays self-contained inside the G2 TU). */
static int g2_rt_convert_graphics_result(const nullarc_air_nir_graphics_result_t *res, uint32_t stage,
                                         nvmtl_g1_runtime_compiled_shader *out)
{
    if (!res || !out) return -1;
    if (!res->isa || res->isa_bytes == 0u || (res->isa_bytes & 3u) != 0u ||
        res->isa_bytes > (size_t)UINT32_MAX) return -1;

    uint8_t *copy = (uint8_t *)malloc(res->isa_bytes);
    if (!copy) return -1;
    memcpy(copy, res->isa, res->isa_bytes);
    memset(out, 0, sizeof *out);
    out->isa = copy;
    out->isa_bytes = (uint32_t)res->isa_bytes;
    out->stage = stage;
    out->wave_size = res->wave_size;
    out->rsrc1 = res->rsrc1;
    out->rsrc2 = res->rsrc2;
    out->rsrc3 = res->rsrc3;
    out->rsrc4 = res->rsrc4;
    out->scratch_bytes_per_wave = res->scratch_bytes_per_wave;
    out->user_sgprs = res->user_sgprs;
    out->desc_table_sgpr_offset = res->desc_table_sgpr_offset;
    out->attr_ring_sgpr_offset = res->attr_ring_sgpr_offset;
    out->num_inputs = res->num_inputs;
    out->num_outputs = res->num_outputs;
    out->has_discard = res->has_discard;
    out->has_textures = res->has_textures;
    out->n_textures = res->n_textures;
    out->n_samplers = res->n_samplers;
    out->spi_vs_out_config = res->spi_vs_out_config;
    out->spi_shader_pos_format = res->spi_shader_pos_format;
    out->pa_cl_vs_out_cntl = res->pa_cl_vs_out_cntl;
    out->vs_param_exports = res->vs_param_exports;
    out->vs_has_attr_ring = res->vs_has_attr_ring;
    out->spi_ps_input_ena = res->spi_ps_input_ena;
    out->spi_ps_input_addr = res->spi_ps_input_addr;
    out->spi_ps_in_control = res->spi_ps_in_control;
    out->spi_shader_col_format = res->spi_shader_col_format;
    out->cb_shader_mask = res->cb_shader_mask;
    out->spi_baryc_cntl = res->spi_baryc_cntl;
    out->db_shader_control = res->db_shader_control;
    out->spi_ps_input_cntl_count = res->spi_ps_input_cntl_count;
    uint32_t n_cntl = res->spi_ps_input_cntl_count;
    if (n_cntl > NVMTL_G1_MAX_PS_INPUT_CNTL) n_cntl = NVMTL_G1_MAX_PS_INPUT_CNTL;
    for (uint32_t i = 0; i < n_cntl; i++)
        out->spi_ps_input_cntl[i] = res->spi_ps_input_cntl[i];
    out->arg_abi = res->arg_abi;
    out->arg_buffer_bytes = res->arg_buffer_bytes;
    out->n_buffers = res->n_buffers;
    out->n_scalars = res->n_scalars;
    out->n_arg_slots = res->n_arg_slots;
    out->has_base_instance_slot = 0u;
    for (uint32_t i = 0; i < res->n_arg_slots && i < NULLARC_AIR_NIR_MAX_SLOTS; i++)
        if (res->arg_slots[i].kind == NULLARC_AIR_NIR_SLOT_BASE_INSTANCE)
            out->has_base_instance_slot = 1u;
    return 0;
}

/* Wave 16 W16-NM2 (I-1): FC-aware direct loader compile. Calls nvmtl_air_nir_compile_graphics_g2_ex() with the
 * typed FC specs and recovers the AIR binding map exactly like the non-FC direct path. Never invokes the
 * injectable test hook. Returns 0 on success, -1 fail-closed. */
static int g2_rt_compile_graphics_fc_direct(const char *air, uint32_t stage, int allow_textures,
                                            const nullarc_air_nir_fc_spec_t *fc_specs, uint32_t fc_spec_count,
                                            nvmtl_g1_runtime_compiled_shader *out)
{
    nvmtl_air_nir_graphics_opts opts;
    memset(&opts, 0, sizeof opts);
    opts.stage = stage;
    opts.wave_size = 32u;
    opts.flags = allow_textures ? NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES : 0u;

    nullarc_air_nir_graphics_result_t res;
    memset(&res, 0, sizeof res);
    char err[NULLARC_AIR_NIR_DIAG_MAX];
    err[0] = '\0';
    const int rc = nvmtl_air_nir_compile_graphics_g2_ex(air, &opts, fc_specs, fc_spec_count, NULL,
                                                        &res, err, sizeof err);
    if (rc != NULLARC_AIR_NIR_OK || res.reason != NULLARC_AIR_NIR_GFX_REASON_OK) {
        const char *detail = err[0] ? err : (res.diagnostic[0] ? res.diagnostic : "");
        if (detail[0])
            g2_rt_set_compile_err("loader rc=%d reason=%u: %s", rc, res.reason, detail);
        else
            g2_rt_set_compile_err("loader rc=%d reason=%u", rc, res.reason);
        nvmtl_air_nir_graphics_result_free(&res);
        return -1;
    }
    const int conv = g2_rt_convert_graphics_result(&res, stage, out);
    nvmtl_air_nir_graphics_result_free(&res);
    if (conv != 0) {
        g2_rt_set_compile_err("graphics compile result conversion failed");
        nvmtl_g1_runtime_compiled_shader_free(out);
        return -1;
    }
    nvmtl_air_nir_gfx_binding_map bmap;
    char berr[160];
    berr[0] = '\0';
    if (!nvmtl_air_nir_parse_graphics_bindings(air, stage, out->n_buffers, out->n_textures,
                                               out->n_samplers, &bmap, berr, sizeof berr)) {
        g2_rt_set_compile_err("graphics AIR binding metadata rejected: %s",
                              berr[0] ? berr : "invalid or disagrees with the compiled layout");
        nvmtl_g1_runtime_compiled_shader_free(out);
        return -1;
    }
    out->has_binding_map = 1u;
    out->buffer_unused_mask = bmap.buffer_unused_mask;
    memcpy(out->buffer_binding, bmap.buffer_binding, sizeof out->buffer_binding);
    out->tex_slot_count = bmap.n_tex_slots;
    for (uint32_t i = 0u; i < bmap.n_tex_slots && i < NVMTL_G1_MAX_TEX_SLOTS; i++) {
        out->tex_slots[i].kind = bmap.tex_slots[i].kind;
        out->tex_slots[i].metal_index = bmap.tex_slots[i].metal_index;
    }
    return 0;
}

/* Wave 17B (Item 269): texture/sampler table slot kind gate. TEXTURE_2D / SAMPLER are always admitted;
 * TEXTURE_2D_ARRAY (2) and DEPTH_2D (5) only under the loader's explicit GFX_TEX_EXT opt-in token. */
static int g2_rt_tex_kind_admitted(uint32_t kind)
{
    if (kind == NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D || kind == NVMTL_G1_TEX_SLOT_KIND_SAMPLER) return 1;
    if (!nvmtl_air_nir_gfx_tex_ext_enabled()) return 0;
    return kind == NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D_ARRAY || kind == NVMTL_G1_TEX_SLOT_KIND_DEPTH_2D;
}

/* Post-compile G2 ABI / binding-map / GFX11 invariant gate shared by the hook, bridge and FC paths. */
static int g2_rt_validate_compiled_air(uint32_t stage, nvmtl_g1_runtime_compiled_shader *out)
{
    int ok = 1;
    /* Wave 18B (Item 272): a stage may declare at most NVMTL_G2_MAX_BUFFER_SLOTS (8) buffers; their sparse
     * Metal indices may be any value in 0..30 and are remapped to compact G2 BDA slots 0..n-1. */
    if (out->n_buffers > NVMTL_G2_MAX_BUFFER_SLOTS) {
        g2_rt_set_compile_err("declared buffer bindings (%u) exceed the compact G2 BDA slot limit %u",
                              out->n_buffers, NVMTL_G2_MAX_BUFFER_SLOTS);
        ok = 0;
    }
    if (ok && (out->user_sgprs == 1u || out->n_scalars != 0u ||
               out->arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT)) {
        g2_rt_set_compile_err("unsupported G2 ABI layout (n_buf=%u n_scalars=%u user_sgprs=%u arg_abi=%u)",
                              out->n_buffers, out->n_scalars, out->user_sgprs, out->arg_abi);
        ok = 0;
    }
    if (ok && stage == NULLARC_AIR_NIR_STAGE_VERTEX) {
        /* VS textures remain unsupported; PS supports up to 8 2D textures + 8 samplers (Wave 17 W17-NM2). */
        if (out->has_textures || out->n_textures != 0u || out->n_samplers != 0u) {
            g2_rt_set_compile_err("VS textures/samplers unsupported (n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
                                  out->n_textures, out->n_samplers, out->n_buffers,
                                  out->num_inputs, out->user_sgprs);
            ok = 0;
        } else if (out->vs_param_exports > 0u && (out->user_sgprs < 2u * out->n_buffers + 4u ||
                                                  (out->n_buffers == 0u && out->num_inputs == 0u))) {
            g2_rt_set_compile_err("VS attr-ring SGPR budget invalid (user_sgprs=%u n_buf=%u n_inputs=%u n_tex=%u n_samp=%u)",
                                  out->user_sgprs, out->n_buffers, out->num_inputs,
                                  out->n_textures, out->n_samplers);
            ok = 0;
        } else if (out->n_buffers > 0u && out->user_sgprs < 2u * out->n_buffers) {
            g2_rt_set_compile_err("VS user_sgprs=%u < 2*n_buffers=%u (n_tex=%u n_samp=%u n_inputs=%u)",
                                  out->user_sgprs, 2u * out->n_buffers, out->n_textures,
                                  out->n_samplers, out->num_inputs);
            ok = 0;
        }
    } else if (ok) {
        if (out->has_textures) {
            if (out->n_textures < 1u || out->n_textures > NVMTL_G2_MAX_FRAG_TEXTURES ||
                out->n_samplers > NVMTL_G2_MAX_FRAG_SAMPLERS ||
                out->n_textures + out->n_samplers > NVMTL_G2_RUNTIME_MAX_FRAG_SLOTS ||
                out->user_sgprs < 2u * out->n_buffers + 2u) {
                g2_rt_set_compile_err("PS texture binding unsupported (n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
                                      out->n_textures, out->n_samplers, out->n_buffers,
                                      out->num_inputs, out->user_sgprs);
                ok = 0;
            }
        } else if (out->n_textures != 0u || out->n_samplers != 0u) {
            g2_rt_set_compile_err("PS declares textures/samplers without has_textures (n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
                                  out->n_textures, out->n_samplers, out->n_buffers,
                                  out->num_inputs, out->user_sgprs);
            ok = 0;
        }
        if (ok && !nvmtl_gfx11_spi_baryc_valid(out->spi_baryc_cntl, out->spi_ps_input_ena)) {
            g2_rt_set_compile_err("PS SPI_BARYC_CNTL=0x%08x SPI_PS_INPUT_ENA=0x%08x invalid (allowed 0x00020000, or 0x00000000 with POS_FLOAT_ENA; "
                                  "n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
                                  out->spi_baryc_cntl, out->spi_ps_input_ena, out->n_textures,
                                  out->n_samplers, out->n_buffers, out->num_inputs, out->user_sgprs);
            ok = 0;
        }
        if (ok && out->n_buffers > 0u && out->user_sgprs < 2u * out->n_buffers) {
            g2_rt_set_compile_err("PS user_sgprs=%u < 2*n_buffers=%u (n_tex=%u n_samp=%u n_inputs=%u)",
                                  out->user_sgprs, 2u * out->n_buffers, out->n_textures,
                                  out->n_samplers, out->num_inputs);
            ok = 0;
        }
        if (ok && out->spi_ps_input_cntl_count > NVMTL_G2_MAX_PS_INPUT_CNTL) {
            g2_rt_set_compile_err("PS spi_ps_input_cntl_count=%u exceeds %u (n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
                                  out->spi_ps_input_cntl_count, NVMTL_G2_MAX_PS_INPUT_CNTL,
                                  out->n_textures, out->n_samplers, out->n_buffers,
                                  out->num_inputs, out->user_sgprs);
            ok = 0;
        }
    }
    /* Direct-layout user SGPR count must match the emitter's fixed BDA / attr-ring / Set-0 / vin-table layout. */
    const uint32_t want_user = 2u * out->n_buffers +
                               ((stage == NULLARC_AIR_NIR_STAGE_FRAGMENT && out->has_textures) ? 2u : 0u) +
                               ((stage == NULLARC_AIR_NIR_STAGE_VERTEX && out->vs_param_exports > 0u) ? 4u : 0u) +
                               ((stage == NULLARC_AIR_NIR_STAGE_VERTEX && out->num_inputs > 0u) ? 2u : 0u) +
                               ((stage == NULLARC_AIR_NIR_STAGE_VERTEX && out->has_base_instance_slot) ? 2u : 0u);
    if (ok && out->user_sgprs != want_user) {
        g2_rt_set_compile_err("G2 direct-layout user_sgprs mismatch (got %u want %u; n_tex=%u n_samp=%u n_buf=%u n_inputs=%u)",
                              out->user_sgprs, want_user, out->n_textures, out->n_samplers,
                              out->n_buffers, out->num_inputs);
        ok = 0;
    }
    /* Wave 15B (Item 264): validate the parsed AIR binding map against the G2 slot limits and uniqueness contract. */
    if (ok && out->has_binding_map) {
        /* Item 285: the per-stage buffer_unused_mask must stay within the declared dense buffer slots. */
        const uint32_t valid_unused_bits = (out->n_buffers >= 32u) ? 0xFFFFFFFFu
                                                                   : ((1u << out->n_buffers) - 1u);
        if ((out->buffer_unused_mask & ~valid_unused_bits) != 0u) {
            g2_rt_set_compile_err("buffer_unused_mask=0x%08x exceeds declared buffer slots (%u)",
                                  out->buffer_unused_mask, out->n_buffers);
            ok = 0;
        }
        /* Wave 18B (Item 272): accept sparse Metal [[buffer(N)]] indices 0..30 with <= 8 declared buffers;
         * dense compiler slot b maps to compact G2 BDA slot b. > 8 declared or index >= 31 fails closed. */
        char berr[160];
        berr[0] = '\0';
        if (ok && nvmtl_air_nir_gfx_layout_validate_sparse_buffers(out->buffer_binding, out->n_buffers,
                                                                   NULL, berr, sizeof berr) != 0) {
            g2_rt_set_compile_err("buffer binding map rejected: %s",
                                  berr[0] ? berr : "sparse Metal buffer binding invalid");
            ok = 0;
        }
        if (ok && (out->tex_slot_count > NVMTL_G2_RUNTIME_MAX_FRAG_SLOTS ||
                   out->tex_slot_count != out->n_textures + out->n_samplers)) {
            g2_rt_set_compile_err("texture/sampler binding map inconsistent (slots=%u tex=%u samp=%u)",
                                  out->tex_slot_count, out->n_textures, out->n_samplers);
            ok = 0;
        }
        for (uint32_t k = 0u; ok && k < out->tex_slot_count; k++) {
            const uint32_t mi = out->tex_slots[k].metal_index;
            const uint32_t kind = out->tex_slots[k].kind;
            const uint32_t cap = (kind == NVMTL_G1_TEX_SLOT_KIND_SAMPLER)
                                     ? NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS
                                     : NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES;
            if (!g2_rt_tex_kind_admitted(kind)) {
                /* Distinct from the slot-limit diagnostic below: the binding index itself is fine, the
                 * kind (e.g. TEXTURE_2D_ARRAY/DEPTH_2D without the GFX_TEX_EXT opt-in) is not admitted. */
                g2_rt_set_compile_err("texture/sampler table slot kind %u is not admitted (requires GFX_TEX_EXT opt-in for 2D-array/depth2d)",
                                      kind);
                ok = 0;
            } else if (mi >= cap) {
                g2_rt_set_compile_err("texture/sampler [[%s(%u)]] binding exceeds G2 slot limit %u",
                                      kind == NVMTL_G1_TEX_SLOT_KIND_SAMPLER ? "sampler" : "texture",
                                      mi, cap);
                ok = 0;
            }
        }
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

int nvmtl_g2_runtime_compile_graphics_air_fc(const char *air, uint32_t stage,
                                             const void *fc_specs, uint32_t fc_specs_len,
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
    if (fc_specs_len > 0u && (!fc_specs || fc_specs_len > NULLARC_AIR_NIR_MAX_FC_SPECS)) {
        memset(out, 0, sizeof *out);
        g2_rt_set_compile_err("invalid function-constant specialization list (count=%u)", fc_specs_len);
        (void)__atomic_fetch_add(&g2_rt_st_compile_rejects, 1ull, __ATOMIC_RELAXED);
        return -1;
    }
    memset(out, 0, sizeof *out);

    const int allow_tex = (stage == NULLARC_AIR_NIR_STAGE_FRAGMENT) ? 1 : 0;
    const int air_nir_bridge = nvmtl_g2_runtime_air_nir_enabled();
    int compile_rc;
    if (fc_specs_len > 0u) {
        /* Wave 16 W16-NM2 (I-1): FC-specialized compile forwarded to nvmtl_air_nir_compile_graphics_g2_ex(). */
        (void)__atomic_fetch_add(&g2_rt_st_air_nir_attempts, 1ull, __ATOMIC_RELAXED);
        compile_rc = g2_rt_compile_graphics_fc_direct(air, stage, allow_tex,
                                                      (const nullarc_air_nir_fc_spec_t *)fc_specs,
                                                      fc_specs_len, out);
        if (compile_rc == 0)
            (void)__atomic_fetch_add(&g2_rt_st_air_nir_hits, 1ull, __ATOMIC_RELAXED);
        else
            (void)__atomic_fetch_add(&g2_rt_st_air_nir_fallbacks, 1ull, __ATOMIC_RELAXED);
    } else if (air_nir_bridge) {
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
        if (g2_rt_tls_compile_err[0] == '\0') {
            const char *g1err = nvmtl_g1_runtime_last_compile_error();
            g2_rt_set_compile_err("%s", (g1err && g1err[0]) ? g1err : "graphics compile rejected");
        }
        (void)__atomic_fetch_add(&g2_rt_st_compile_rejects, 1ull, __ATOMIC_RELAXED);
        return -1;
    }
    return g2_rt_validate_compiled_air(stage, out);
}

int nvmtl_g2_runtime_compile_graphics_air(const char *air, uint32_t stage,
                                          nvmtl_g1_runtime_compiled_shader *out)
{
    return nvmtl_g2_runtime_compile_graphics_air_fc(air, stage, NULL, 0u, out);
}

/* ---- Per-Encoder Metal 3D Capture State ------------------------------------------------------------------------- */

/* Item 294: bounded captured per-stage AIR buffer-slot metadata for the capture-only binding diagnostic. Filled
 * once from the captured AIR; `valid` requires strict stage+argument metadata presence. Never affects
 * validation/commit liveness (Item 285 keeps its own vs/ps_usage_valid + live mask). */
typedef struct {
    uint32_t valid;
    uint32_t n_buffers;   /* dense shader slots 0..n_buffers-1, bounded by NVMTL_G2_MAX_BUFFER_SLOTS */
    uint32_t unused_mask; /* bit b: dense shader slot b is explicit !"air.arg_unused" */
    uint32_t metal_index[NVMTL_G2_MAX_BUFFER_SLOTS]; /* dense shader slot -> Metal [[buffer(N)]] */
} g2_rt_buf_diag_meta;

typedef struct {
    nvmtl_g2_runtime_pipeline desc;
    char *vs_air;
    char *ps_air;
    /* Wave 16 W16-NM2 (I-1): owned copy of desc.fc_specs (fc_specs_count nullarc_air_nir_fc_spec_t entries). */
    void    *fc_specs_copy;
    uint32_t fc_specs_count;
    /* Wave 16 integration (Item 266): owned per-stage FC copies (override the shared list for that stage). */
    void    *fc_vs_copy;
    uint32_t fc_vs_count;
    void    *fc_ps_copy;
    uint32_t fc_ps_count;
    /* Wave 17B (Item 269): AIR `air.vertex_input` per-location lane types (parsed from vs_air once). */
    nvmtl_g2_vin_type vin_types[32];
    uint32_t vin_has_inputs;
    /* Item 285: bounded per-stage buffer-slot usage metadata parsed from the captured AIR before compilation.
     * *_usage_valid == 1 only when explicit !air.vertex/!air.fragment buffer metadata parsed cleanly; when 0
     * every bound slot is treated as live (fail closed) for capture/commit native-buffer acquisition. */
    uint32_t vs_usage_valid;
    uint32_t vs_live_metal_mask;   /* bit m: declared live VS [[buffer(m)]] slot */
    uint32_t ps_usage_valid;
    uint32_t ps_live_metal_mask;   /* bit m: declared live PS [[buffer(m)]] slot */
    /* Item 293: bounded PS fragment-texture liveness parsed from the captured AIR. When valid, a bound
     * fragment texture slot the PS never declares (AIR !"air.arg_unused" texture argument) is inert for
     * commit native-buffer acquisition and sampled-surface usage; when 0 every bound texture is live. */
    uint32_t ps_tex_usage_valid;
    uint32_t ps_live_tex_mask;     /* bit m: declared live PS [[texture(m)]] slot */
    /* Item 294: bounded per-stage captured buffer-slot metadata for the NVMTL_RENDER_G2_LOG diagnostic only. */
    g2_rt_buf_diag_meta vs_buf_diag;
    g2_rt_buf_diag_meta ps_buf_diag;
} g2_rt_pipeline;

typedef struct {
    uint64_t va_b;
    uint64_t va_a;
    void    *native_buf;
    uint64_t size;
    uint64_t offset;
    uint32_t stride;
    /* Item 275: MTLStorageModePrivate binding + opaque nvmtl_g2_pmirror * (NULL when the G2
     * private gate is off or the backing is a compute-P3-only private buffer). */
    uint8_t  is_private;
    void    *private_mirror;
    /* Item 287: MTLStorageModeManaged binding + opaque nvmtl_g2_mmirror * (NULL when the gate
     * is off or the ordered snapshot mirror is absent). */
    uint8_t  is_managed;
    void    *managed_mirror;
    /* Item 294: captured Metal storage class (NVMTL_G2_BUF_STORAGE_*); diagnostic metadata only. */
    uint8_t  storage_class;
} g2_rt_buf_slot;

#define G2_RT_NB_ORIGIN_OTHER   0x1u  /* attachment, IBO, sampled plane, explicit add: always live */
#define G2_RT_NB_ORIGIN_VS_BUF  0x2u  /* bound as a Metal vertex buffer slot */
#define G2_RT_NB_ORIGIN_PS_BUF  0x4u  /* bound as a Metal fragment buffer slot */

typedef struct {
    void    *nb;
    uint64_t va;
    uint64_t size;
    uint8_t  origin;   /* Item 285: OR of G2_RT_NB_ORIGIN_* */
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
    /* Wave 15 W15-NM2: per-draw blend constants snapshot (CB_BLEND_RED..ALPHA). */
    int      has_blend_color;
    float    blend_color[4];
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
    /* Wave 18C M2 follow-up (Item 277): color0 VA was redirected onto an isolated shadow-diff BO.
     * This native shadow submission must not claim coherency ownership of the user's original
     * RADV-authoritative G2 planes. */
    int      shadow_diff_override;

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
    int      has_blend_color;

    g2_rt_buf_slot vbufs[NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS];
    uint32_t vbuf_mask;
    g2_rt_buf_slot fbufs[NVMTL_G2_RUNTIME_MAX_FRAGMENT_BUFFERS];
    uint32_t fbuf_mask;
    uint32_t buf_oob;

    /* Wave 7C / P10-3b: fragment textures/samplers + selector-23 IOSurface VMID-B leases. */
    int                   has_frag_tex[NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES];
    nvmtl_g1_surface_desc frag_tex[NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES];
    /* Wave 16 W16-NM2: explicit GFX11 sampled/depth image format override (0 = derive from surf->format). */
    uint32_t              frag_tex_fmt[NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES];
    uint32_t              frag_tex_mask;
    int                   frag_tex_oob;
    int                   has_frag_samp[NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS];
    nvmtl_g1_sampler_desc frag_samp[NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS];
    /* Wave 16 W16-NM2: depth-compare function per sampler slot (MTLCompareFunction raw 0..7). */
    uint32_t              frag_samp_compare[NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS];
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
    /* Wave 18B (Item 272): per-draw fragment texture/sampler snapshots (a draw may bind different
     * textures/samplers than the next draw in the same encoder). */
    nvmtl_g1_surface_desc draw_frag_tex[NVMTL_G2_MAX_DRAWS][NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES];
    uint32_t              draw_frag_tex_fmt[NVMTL_G2_MAX_DRAWS][NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES];
    uint32_t              draw_frag_tex_mask[NVMTL_G2_MAX_DRAWS];
    nvmtl_g1_sampler_desc draw_frag_samp[NVMTL_G2_MAX_DRAWS][NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS];
    uint32_t              draw_frag_samp_compare[NVMTL_G2_MAX_DRAWS][NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS];
    uint32_t              draw_frag_samp_mask[NVMTL_G2_MAX_DRAWS];
    g2_rt_fixed_snapshot draw_fixed[NVMTL_G2_MAX_DRAWS];
    uint32_t draw_count;
    int      draw_overflow;
    int      finalized;
    uint64_t ineligible_mask;
    /* Wave 17 W17-NM2 (Item 269): additive structured sub-reason bitmask for ineligible_mask latches
     * (NVMTL_G2_CAP_DIAG_*). Never changes ineligible_mask or the frozen I-CAP refusal signatures. */
    uint64_t ineligible_reasons;
    /* Wave 18B (Item 272): bounded structured detail for the first rejected texture shape, out-of-range
     * buffer slot and attachment subresource. Purely additive; existing diag bit positions are unchanged. */
    int      tex_shape_valid;
    uint32_t tex_shape_slot;
    uint32_t tex_shape_type;
    uint32_t tex_shape_mips;
    uint32_t tex_shape_array;
    uint32_t tex_shape_samples;
    uint32_t tex_shape_format;
    /* Wave 18C W18C-NM2 (Item 273): bounded per-slot rejected-texture diagnostic log counter. */
    uint32_t tex_shape_logged;
    /* Wave 19 / Item 292: sampled-texture shape rejections deferred to encode-time PS liveness resolution. */
    uint32_t tex_shape_deferred_mask;
    uint32_t tex_shape_deferred_type[NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES];
    uint32_t tex_shape_deferred_mips[NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES];
    uint32_t tex_shape_deferred_array[NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES];
    uint32_t tex_shape_deferred_samples[NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES];
    uint32_t tex_shape_deferred_format[NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES];
    int      buf_oob_valid;
    uint32_t buf_oob_slot;
    uint32_t buf_oob_stage;   /* 0 = vertex, 1 = fragment */
    int      subres_valid;
    uint32_t subres_kind;     /* 0 = color, 1 = depth, 2 = stencil */
    uint32_t subres_index;
    uint32_t subres_level;
    uint32_t subres_slice;
    uint32_t subres_plane;

    g2_rt_native_buf_ref native_bufs[NVMTL_G2_RUNTIME_MAX_NATIVE_BUFS];
    uint32_t n_native_bufs;
    int      native_buf_overflow;
    g2_rt_poison_ref poison[NVMTL_G2_RUNTIME_MAX_POISON];
    uint32_t n_poison;
    int      poison_overflow;

    /* Wave 16 W16-NM2 (I-1): staged FC specs applied to the next pipeline capture. */
    void    *pending_fc_specs;
    uint32_t pending_fc_count;
    /* Wave 16 integration (Item 266): staged per-stage FC specs applied to the next pipeline capture. */
    void    *pending_fc_vs_specs;
    uint32_t pending_fc_vs_count;
    void    *pending_fc_ps_specs;
    uint32_t pending_fc_ps_count;
    /* Wave 16 W16-NM2 (I-3): exact bitmask of the most recent encode refusal on this capture. */
    uint32_t last_fail_mask;
};

/* ---- Item 285: bounded per-stage buffer-slot liveness (capture acquisition + encode validation) ----------------- */

/* Live Metal buffer slots produced by the compiled Graphics ABI layout. Synthetic hook shaders without a
 * binding map keep the dense identity mapping and have no unused bits (all declared slots live). */
static uint32_t g2_rt_compiled_live_metal_mask(const nvmtl_g1_runtime_compiled_shader *sc)
{
    if (!sc) return 0u;
    uint32_t mask = 0u;
    const uint32_t nb = (sc->n_buffers > NVMTL_G2_MAX_BUFFER_SLOTS) ? NVMTL_G2_MAX_BUFFER_SLOTS : sc->n_buffers;
    for (uint32_t b = 0u; b < nb; b++) {
        if (sc->has_binding_map && (sc->buffer_unused_mask & (1u << b)) != 0u) continue;
        const uint32_t slot = sc->has_binding_map ? sc->buffer_binding[b] : b;
        if (slot < 32u) mask |= (1u << slot);
    }
    return mask;
}

/* Cross-check capture-time buffer usage metadata against the strict compiled binding map. When the capture
 * parser succeeded, every compiled live slot must have been included in the capture liveness mask used for
 * commit acquisition; any disagreement fails closed before emit (no native read of an unacquired live slot). */
static int g2_rt_check_capture_usage(const g2_rt_pipeline *pl, int is_ps,
                                     const nvmtl_g1_runtime_compiled_shader *sc,
                                     const char **err)
{
    if (!pl || !sc) return 1;
    const int valid = is_ps ? (pl->ps_usage_valid != 0u) : (pl->vs_usage_valid != 0u);
    if (!valid) return 1;   /* fail-closed capture treated every bound slot as live */
    const uint32_t pre = is_ps ? pl->ps_live_metal_mask : pl->vs_live_metal_mask;
    const uint32_t live = g2_rt_compiled_live_metal_mask(sc);
    if ((live & ~pre) != 0u) {
        if (err) *err = is_ps ? "PS buffer usage metadata disagrees with the compiled layout"
                              : "VS buffer usage metadata disagrees with the compiled layout";
        return 0;
    }
    return 1;
}

/* Live Metal buffer-slot mask for one captured draw/stage. Unknown usage metadata (or an unknown pipeline)
 * fails closed as LIVE (all bound slots). Vertex-descriptor attribute slots are always added to VS liveness,
 * so index-buffer / vertex-descriptor liveness is independent of shader arg_unused metadata. */
static uint32_t g2_rt_draw_stage_live_mask(const nvmtl_g2_runtime_capture *cap, uint32_t draw_idx, int is_ps)
{
    if (!cap || draw_idx >= cap->draw_count) return 0u;
    const uint32_t pidx = cap->draw_pipe_idx[draw_idx];
    if (pidx >= cap->n_pipes) return 0xFFFFFFFFu;   /* fail closed */
    const g2_rt_pipeline *pl = &cap->pipes[pidx];
    if (is_ps)
        return pl->ps_usage_valid ? pl->ps_live_metal_mask : 0xFFFFFFFFu;
    uint32_t mask = pl->vs_usage_valid ? pl->vs_live_metal_mask : 0xFFFFFFFFu;
    const nvmtl_g2_runtime_pipeline *pd = &pl->desc;
    for (uint32_t a = 0u; a < pd->vertex_attr_count && a < NVMTL_G2_RUNTIME_MAX_VERTEX_ATTRS; a++) {
        const uint32_t bi = pd->vertex_attrs[a].buffer_index;
        if (bi < 32u) mask |= (1u << bi);
    }
    return mask;
}

static int g2_rt_native_buf_needed_by_live_slots(const nvmtl_g2_runtime_capture *cap, void *nb)
{
    if (!cap || !nb) return 0;
    const uint32_t nd = (cap->draw_count > NVMTL_G2_MAX_DRAWS) ? NVMTL_G2_MAX_DRAWS : cap->draw_count;
    for (uint32_t i = 0u; i < nd; i++) {
        const uint32_t vs_live = g2_rt_draw_stage_live_mask(cap, i, 0) & cap->draw_vs_buf_mask[i];
        for (uint32_t s = 0u; s < NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS; s++) {
            if ((vs_live & (1u << s)) != 0u && cap->draw_vs_bufs[i][s].native_buf == nb) return 1;
        }
        const uint32_t ps_live = g2_rt_draw_stage_live_mask(cap, i, 1) & cap->draw_ps_buf_mask[i];
        for (uint32_t s = 0u; s < NVMTL_G2_RUNTIME_MAX_FRAGMENT_BUFFERS; s++) {
            if ((ps_live & (1u << s)) != 0u && cap->draw_ps_bufs[i][s].native_buf == nb) return 1;
        }
    }
    return 0;
}

/* Live fragment-texture Metal slot mask for one captured draw (Item 293). Unknown AIR texture-usage
 * metadata or an unknown pipeline fails closed as LIVE (all bound texture slots). */
static uint32_t g2_rt_draw_live_texture_mask(const nvmtl_g2_runtime_capture *cap, uint32_t draw_idx)
{
    if (!cap || draw_idx >= cap->draw_count) return 0xFFFFFFFFu;
    const uint32_t pidx = cap->draw_pipe_idx[draw_idx];
    if (pidx >= cap->n_pipes) return 0xFFFFFFFFu;
    const g2_rt_pipeline *pl = &cap->pipes[pidx];
    return pl->ps_tex_usage_valid ? pl->ps_live_tex_mask : 0xFFFFFFFFu;
}

/* True when a capture native buffer belongs to an attachment, resolve target or indexed index buffer. These
 * origins are always live even if the same backing is also bound as an (unused) sampled texture. */
static int g2_rt_native_buf_is_attachment_or_ibo(const nvmtl_g2_runtime_capture *cap, void *nb)
{
    if (!cap || !nb) return 0;
    for (uint32_t i = 0u; i < NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS; i++) {
        if (!cap->has_color[i]) continue;
        if (cap->color[i].native_buf == nb || cap->color[i].resolve_native_buf == nb) return 1;
    }
    if (cap->has_depth && cap->depth.present) {
        if (cap->depth.z_native_buf == nb || cap->depth.stencil_native_buf == nb) return 1;
    }
    const uint32_t nd = (cap->draw_count > NVMTL_G2_MAX_DRAWS) ? NVMTL_G2_MAX_DRAWS : cap->draw_count;
    for (uint32_t i = 0u; i < nd; i++) {
        if (cap->draws[i].indexed && cap->draws[i].ibo_native_buf == nb) return 1;
    }
    return 0;
}

/* True when `nb` is referenced by a bound fragment texture slot of at least one draw that the compiled PS
 * actually declares live. Returns 1 also when a referenced slot has unknown liveness (fail closed). */
static int g2_rt_native_buf_needed_by_live_texture_slots(const nvmtl_g2_runtime_capture *cap, void *nb,
                                                         uint64_t va, uint64_t size)
{
    if (!cap || !nb) return 0;
    const uint32_t nd = (cap->draw_count > NVMTL_G2_MAX_DRAWS) ? NVMTL_G2_MAX_DRAWS : cap->draw_count;
    if (nd == 0u) return 1;   /* no draw liveness evidence: fail closed */
    int referenced = 0;
    int live = 0;
    for (uint32_t i = 0u; i < nd; i++) {
        const uint32_t live_tex = g2_rt_draw_live_texture_mask(cap, i);
        const uint32_t bound = cap->draw_frag_tex_mask[i];
        for (uint32_t s = 0u; s < NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES; s++) {
            if ((bound & (1u << s)) == 0u) continue;
            const nvmtl_g1_surface_desc *ts = &cap->draw_frag_tex[i][s];
            if (ts->vmid_b_va == 0ull || size == 0ull) continue;
            /* The sampled plane base VA is the native-buffer base (or base + texture back-buffer offset). */
            if (ts->vmid_b_va < va || (ts->vmid_b_va - va) >= size) continue;
            referenced = 1;
            if ((live_tex & (1u << s)) != 0u) live = 1;
        }
    }
    if (!referenced) return 1;   /* not a bound sampled texture: keep normal always-live behavior */
    return live;
}

/* Item 285 + Item 293: an attachment/IBO native buffer is always required; a buffer-slot-only native buffer
 * is required only when at least one draw binds it to a live shader-referenced slot (or a vertex-descriptor
 * attribute slot); a sampled-texture-only native buffer (e.g. SceneKit's bound 3-layer 2DArray argument the
 * PS marks !"air.arg_unused") is required only when a draw binds it to a live PS [[texture(N)]] slot.
 * Explicitly unused declared buffer/texture slots and undeclared extra bound slots are excluded, so commit
 * acquisition never refreshes/fences/acquires or refuses on them. */
static int g2_rt_commit_native_buf_needed(const nvmtl_g2_runtime_capture *cap, uint32_t idx)
{
    if (!cap || idx >= cap->n_native_bufs) return 0;
    const g2_rt_native_buf_ref *r = &cap->native_bufs[idx];
    if (!r->nb) return 0;
    if ((r->origin & G2_RT_NB_ORIGIN_OTHER) != 0u) {
        if (g2_rt_native_buf_is_attachment_or_ibo(cap, r->nb)) return 1;
        if ((r->origin & (G2_RT_NB_ORIGIN_VS_BUF | G2_RT_NB_ORIGIN_PS_BUF)) != 0u &&
            g2_rt_native_buf_needed_by_live_slots(cap, r->nb)) return 1;
        return g2_rt_native_buf_needed_by_live_texture_slots(cap, r->nb, r->va, r->size);
    }
    if (r->origin == 0u) return 1;   /* unknown origin fails closed */
    return g2_rt_native_buf_needed_by_live_slots(cap, r->nb);
}

/* ---- Wave 17 W17-NM2 (Item 269): Additive Capture Diagnostic Sub-Reasons ---------------------------------------- */

static const char *const g2_rt_cap_diag_names[NVMTL_G2_CAP_DIAG_COUNT] = {
    [NVMTL_G2_CAP_DIAG_BIT_CUSTOM_SAMPLE_POS]      = "custom_sample_pos",
    [NVMTL_G2_CAP_DIAG_BIT_RT_ARRAY]               = "rt_array",
    [NVMTL_G2_CAP_DIAG_BIT_VISIBILITY_BUF]         = "visibility_buf",
    [NVMTL_G2_CAP_DIAG_BIT_COUNTER_BUF]            = "counter_buf",
    [NVMTL_G2_CAP_DIAG_BIT_PRIOR_RADV_ENCODER]     = "prior_radv_encoder",
    [NVMTL_G2_CAP_DIAG_BIT_RT_DIM_OVERFLOW]        = "rt_dim_overflow",
    [NVMTL_G2_CAP_DIAG_BIT_MRT_OVERFLOW]           = "mrt_overflow",
    [NVMTL_G2_CAP_DIAG_BIT_IOSURFACE_TILING]       = "iosurface_tiling",
    [NVMTL_G2_CAP_DIAG_BIT_IOSURFACE_STATE]        = "iosurface_state",
    [NVMTL_G2_CAP_DIAG_BIT_IOSURFACE_VMIDB]        = "iosurface_vmidb",
    [NVMTL_G2_CAP_DIAG_BIT_IOSURFACE_LEASE]        = "iosurface_lease",
    [NVMTL_G2_CAP_DIAG_BIT_PIPELINE_NULL]          = "pipeline_null",
    [NVMTL_G2_CAP_DIAG_BIT_TESS_FBFETCH_STORAGE]   = "tess_fbfetch_storage",
    [NVMTL_G2_CAP_DIAG_BIT_SAMPLE_COUNT]           = "sample_count",
    [NVMTL_G2_CAP_DIAG_BIT_PIPELINE_FC_MALFORMED]  = "pipeline_fc_malformed",
    [NVMTL_G2_CAP_DIAG_BIT_PIPELINE_OVERFLOW]      = "pipeline_overflow",
    [NVMTL_G2_CAP_DIAG_BIT_DEPTH_BIAS]             = "depth_bias",
    [NVMTL_G2_CAP_DIAG_BIT_BLEND_COLOR_NONFINITE]  = "blend_color_nonfinite",
    [NVMTL_G2_CAP_DIAG_BIT_VBUF_SLOT_OOB]          = "vbuf_slot_oob",
    [NVMTL_G2_CAP_DIAG_BIT_FBUF_SLOT_OOB]          = "fbuf_slot_oob",
    [NVMTL_G2_CAP_DIAG_BIT_FRAG_TEX_SLOT_OOB]      = "frag_tex_slot_oob",
    [NVMTL_G2_CAP_DIAG_BIT_FRAG_SAMP_SLOT_OOB]     = "frag_samp_slot_oob",
    [NVMTL_G2_CAP_DIAG_BIT_SAMPLER_COMPARE_RANGE]  = "sampler_compare_range",
    [NVMTL_G2_CAP_DIAG_BIT_COLOR_STORE_ACTION]     = "color_store_action",
    [NVMTL_G2_CAP_DIAG_BIT_DEPTH_STORE_RESOLVE]    = "depth_store_resolve",
    [NVMTL_G2_CAP_DIAG_BIT_STENCIL_STORE_RESOLVE]  = "stencil_store_resolve",
    [NVMTL_G2_CAP_DIAG_BIT_NON2D_OR_MIP_TEX]       = "non2d_or_mip_tex",
    [NVMTL_G2_CAP_DIAG_BIT_SUBRESOURCE_STATE]      = "subresource_state",
    [NVMTL_G2_CAP_DIAG_BIT_DRAW_NULL]              = "draw_null",
    [NVMTL_G2_CAP_DIAG_BIT_DRAW_OVERFLOW]          = "draw_overflow",
    [NVMTL_G2_CAP_DIAG_BIT_DRAW_PIPELINE_MISSING]  = "draw_pipeline_missing",
    [NVMTL_G2_CAP_DIAG_BIT_DRAW_INDIRECT_TESS]     = "draw_indirect_tess",
    [NVMTL_G2_CAP_DIAG_BIT_DRAW_PRIM_TYPE]         = "draw_prim_type",
    [NVMTL_G2_CAP_DIAG_BIT_DRAW_INDEX_TYPE]        = "draw_index_type",
    [NVMTL_G2_CAP_DIAG_BIT_POISON_OVERFLOW]        = "poison_overflow",
    [NVMTL_G2_CAP_DIAG_BIT_NATIVE_BUF_OVERFLOW]    = "native_buf_overflow",
    [NVMTL_G2_CAP_DIAG_BIT_OTHER]                  = "other",
};

const char *nvmtl_g2_runtime_capture_diag_name(uint32_t bit_index)
{
    if (bit_index >= NVMTL_G2_CAP_DIAG_COUNT) return "unknown";
    const char *n = g2_rt_cap_diag_names[bit_index];
    return n ? n : "unknown";
}

uint64_t nvmtl_g2_runtime_capture_diag_reasons(const nvmtl_g2_runtime_capture *cap)
{
    return cap ? cap->ineligible_reasons : 0ull;
}

size_t nvmtl_g2_runtime_capture_format_diag(const nvmtl_g2_runtime_capture *cap,
                                            char *buf, size_t buf_len)
{
    if (!buf || buf_len == 0u) return 0u;
    buf[0] = '\0';
    if (!cap) return 0u;
    size_t off = 0u;
    off = g2_rt_append(buf, buf_len, off, "sub=0x%llx", (unsigned long long)cap->ineligible_reasons);
    if (cap->ineligible_reasons != 0ull) {
        off = g2_rt_append(buf, buf_len, off, " [");
        int first = 1;
        for (uint32_t i = 0u; i < NVMTL_G2_CAP_DIAG_COUNT; i++) {
            if ((cap->ineligible_reasons & (1ull << i)) == 0ull) continue;
            off = g2_rt_append(buf, buf_len, off, "%s%s", first ? "" : ",", g2_rt_cap_diag_names[i]);
            first = 0;
        }
        off = g2_rt_append(buf, buf_len, off, "]");
    }
    /* Wave 18B (Item 272): exact rejected texture shape / offending buffer slot / attachment subresource. */
    if (cap->tex_shape_valid) {
        off = g2_rt_append(buf, buf_len, off,
                           " tex={slot=%u type=%u mips=%u array=%u samples=%u format=%u}",
                           cap->tex_shape_slot, cap->tex_shape_type, cap->tex_shape_mips,
                           cap->tex_shape_array, cap->tex_shape_samples, cap->tex_shape_format);
    }
    if (cap->buf_oob_valid) {
        off = g2_rt_append(buf, buf_len, off, " buf_oob={stage=%s slot=%u}",
                           cap->buf_oob_stage ? "fragment" : "vertex", cap->buf_oob_slot);
    }
    if (cap->subres_valid) {
        static const char *const kSubresKind[3] = { "color", "depth", "stencil" };
        const char *kind = (cap->subres_kind < 3u) ? kSubresKind[cap->subres_kind] : "unknown";
        off = g2_rt_append(buf, buf_len, off,
                           " subres={kind=%s index=%u level=%u slice=%u plane=%u}",
                           kind, cap->subres_index, cap->subres_level, cap->subres_slice,
                           cap->subres_plane);
    }
    return off;
}

/* Latch an ineligible_mask bit and record the structured sub-reason. Logs one line per newly added
 * sub-reason only when NVMTL_RENDER_G2_LOG=1 (zero output when the log is unset/0). */
static void g2_rt_capture_latch(nvmtl_g2_runtime_capture *cap, uint64_t mask, uint64_t reason)
{
    if (!cap) return;
    const uint64_t prev_mask = cap->ineligible_mask;
    const uint64_t prev_reasons = cap->ineligible_reasons;
    cap->ineligible_mask |= mask;
    cap->ineligible_reasons |= reason;
    if (cap->ineligible_mask == prev_mask && cap->ineligible_reasons == prev_reasons) return;
    if (!nvmtl_g2_runtime_log_enabled()) return;
    char sub[384];
    nvmtl_g2_runtime_capture_format_diag(cap, sub, sizeof sub);
    char line[640];
    (void)snprintf(line, sizeof line, "nvmtl-g2: capture latch mask=0x%llx %s",
                   (unsigned long long)cap->ineligible_mask, sub);
    line[sizeof line - 1u] = '\0';
    g2_rt_emit_log_line(line);
}

/* Wave 18C W18C-NM2 (Item 273): bounded per-slot rejected-texture shape log under NVMTL_RENDER_G2_LOG=1.
 * The structured first-shape latch in the capture struct stays intact; this only makes sure later rejected
 * slots in the same capture are not silently swallowed (bounded to 8 lines per capture). */
#define G2_RT_TEX_SHAPE_LOG_MAX 8u
static void g2_rt_log_rejected_tex_shape(nvmtl_g2_runtime_capture *cap,
                                         uint32_t slot,
                                         uint32_t mtl_tex_type,
                                         uint32_t mip_levels,
                                         uint32_t array_length,
                                         uint32_t sample_count,
                                         uint32_t mtl_pixel_format)
{
    if (!cap || !nvmtl_g2_runtime_log_enabled()) return;
    if (cap->tex_shape_logged >= G2_RT_TEX_SHAPE_LOG_MAX) return;
    cap->tex_shape_logged++;
    char line[320];
    (void)snprintf(line, sizeof line,
                   "nvmtl-g2: rejected texture slot=%u type=%u mips=%u array=%u samples=%u format=%u",
                   slot, mtl_tex_type, mip_levels, array_length, sample_count, mtl_pixel_format);
    line[sizeof line - 1u] = '\0';
    g2_rt_emit_log_line(line);
}

/* ---- Item 294: capture-only bounded NVMTL_RENDER_G2_LOG VS/PS buffer-binding diagnostic -------------------------
 *
 * Read-only contract over already-captured metadata: per-stage AIR shader-slot/metal-index/unused metadata plus
 * the per-draw captured binding slots (offset/size/storage class). It never reads or prints raw GPU VAs, native
 * buffer pointers, Metal object identity, shader/argument names, or any unbounded data; it never acquires native
 * buffers and never calls validation/commit code. Exactly NVMTL_RENDER_G2_LOG=1 enables output (default OFF);
 * metadata that is missing/malformed fails closed as state=unknown without fabricating declared shader slots. */
#define G2_RT_BINDING_LOG_MAX_LINES 64u
#define G2_RT_BINDING_LOG_LINE_LEN  192u

typedef struct {
    char     seen[G2_RT_BINDING_LOG_MAX_LINES][G2_RT_BINDING_LOG_LINE_LEN];
    uint32_t n_seen;
    int      truncated;
} g2_rt_binding_log_ctx;

static const char *g2_rt_binding_storage_class(const g2_rt_buf_slot *s)
{
    if (!s) return "unknown";
    if (s->storage_class == NVMTL_G2_BUF_STORAGE_PRIVATE) return "private";
    if (s->storage_class == NVMTL_G2_BUF_STORAGE_MANAGED) return "managed";
    if (s->storage_class == NVMTL_G2_BUF_STORAGE_SHARED) return "shared";
    if (s->storage_class != NVMTL_G2_BUF_STORAGE_UNKNOWN) return "unknown";
    /* Fall back to the captured Item 275/287 flags when no explicit storage class was recorded. */
    if (s->is_private && s->is_managed) return "unknown";
    if (s->is_private) return "private";
    if (s->is_managed) return "managed";
    return "shared";
}

static void g2_rt_binding_log_line(g2_rt_binding_log_ctx *ctx, const char *line)
{
    if (!ctx || !line || ctx->truncated) return;
    for (uint32_t i = 0u; i < ctx->n_seen; i++) {
        if (strcmp(ctx->seen[i], line) == 0) return;   /* identical binding state already reported */
    }
    if (ctx->n_seen >= G2_RT_BINDING_LOG_MAX_LINES) {
        ctx->truncated = 1;
        return;
    }
    (void)snprintf(ctx->seen[ctx->n_seen], sizeof ctx->seen[ctx->n_seen], "%s", line);
    ctx->seen[ctx->n_seen][sizeof ctx->seen[ctx->n_seen] - 1u] = '\0';
    ctx->n_seen++;
    g2_rt_emit_log_line(ctx->seen[ctx->n_seen - 1u]);
}

static void g2_rt_binding_emit(g2_rt_binding_log_ctx *ctx, const char *stage, const char *slot_field,
                               const char *metal_field, uint64_t offset, uint64_t size,
                               const char *storage, const char *state)
{
    if (!ctx || ctx->truncated) return;
    char line[G2_RT_BINDING_LOG_LINE_LEN];
    (void)snprintf(line, sizeof line,
                   "nvmtl-g2: bind stage=%s slot=%s metal_index=%s offset=%llu size=%llu storage=%s state=%s",
                   stage, slot_field, metal_field, (unsigned long long)offset,
                   (unsigned long long)size, storage, state);
    line[sizeof line - 1u] = '\0';
    g2_rt_binding_log_line(ctx, line);
}

/* Item 295: captured Metal storage class of an indexed draw's IBO (diagnostic only). Explicit
 * ibo_storage_class wins; legacy callers without it fall back to the Item 275/287 flags and never
 * fabricate a storage class (ambiguous/unset -> unknown). */
static const char *g2_rt_ibo_storage_class(const nvmtl_g2_runtime_draw_desc *d)
{
    if (!d) return "unknown";
    if (d->ibo_storage_class == NVMTL_G2_BUF_STORAGE_PRIVATE) return "private";
    if (d->ibo_storage_class == NVMTL_G2_BUF_STORAGE_MANAGED) return "managed";
    if (d->ibo_storage_class == NVMTL_G2_BUF_STORAGE_SHARED) return "shared";
    if (d->ibo_storage_class != NVMTL_G2_BUF_STORAGE_UNKNOWN) return "unknown";
    if (d->ibo_is_private && d->ibo_is_managed) return "unknown";
    if (d->ibo_is_private) return "private";
    if (d->ibo_is_managed) return "managed";
    return "unknown";
}

/* Item 295: one bounded IBO row per indexed draw (non-indexed draws emit none). Captured facts only;
 * an indexed draw with no captured IBO size (indirect/tessellation stub) fails closed as state=unknown. */
static void g2_rt_binding_emit_ibo(g2_rt_binding_log_ctx *ctx, const nvmtl_g2_runtime_draw_desc *d)
{
    if (!ctx || !d || ctx->truncated || !d->indexed) return;
    char line[G2_RT_BINDING_LOG_LINE_LEN];
    if (d->ibo_buf_size == 0ull) {
        (void)snprintf(line, sizeof line,
                       "nvmtl-g2: bind stage=ibo offset=0 size=0 storage=none state=unknown");
    } else {
        (void)snprintf(line, sizeof line,
                       "nvmtl-g2: bind stage=ibo offset=%llu size=%llu storage=%s state=indexed",
                       (unsigned long long)d->ibo_offset, (unsigned long long)d->ibo_buf_size,
                       g2_rt_ibo_storage_class(d));
    }
    line[sizeof line - 1u] = '\0';
    g2_rt_binding_log_line(ctx, line);
}

static void g2_rt_binding_emit_stage(g2_rt_binding_log_ctx *ctx,
                                     const char *stage,
                                     const g2_rt_buf_slot *slots,
                                     uint32_t bound_mask,
                                     uint32_t slot_cap,
                                     const g2_rt_buf_diag_meta *meta)
{
    if (!ctx || !slots || ctx->truncated) return;
    if (slot_cap > NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS) slot_cap = NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS;
    int meta_ok = (meta && meta->valid != 0u && meta->n_buffers <= NVMTL_G2_MAX_BUFFER_SLOTS) ? 1 : 0;
    uint32_t declared_metal = 0u;
    if (meta_ok) {
        for (uint32_t b = 0u; b < meta->n_buffers; b++) {
            const uint32_t mi = meta->metal_index[b];
            if (mi >= slot_cap) { meta_ok = 0; break; }   /* malformed captured mapping: fail closed */
            declared_metal |= (1u << mi);
        }
    }
    if (meta_ok) {
        for (uint32_t b = 0u; b < meta->n_buffers && !ctx->truncated; b++) {
            const uint32_t mi = meta->metal_index[b];
            const int bound = (bound_mask & (1u << mi)) != 0 ? 1 : 0;
            const int unused = (meta->unused_mask & (1u << b)) != 0 ? 1 : 0;
            const g2_rt_buf_slot *s = &slots[mi];
            const char *state = unused ? "unused" : (bound ? "live" : "missing");
            char mibuf[16];
            (void)snprintf(mibuf, sizeof mibuf, "%u", mi);
            char slbuf[16];
            (void)snprintf(slbuf, sizeof slbuf, "%u", b);
            g2_rt_binding_emit(ctx, stage, slbuf, mibuf,
                               bound ? s->offset : 0ull, bound ? s->size : 0ull,
                               bound ? g2_rt_binding_storage_class(s) : "unbound", state);
        }
        const uint32_t undeclared = bound_mask & ~declared_metal;
        for (uint32_t s = 0u; s < slot_cap && !ctx->truncated; s++) {
            if ((undeclared & (1u << s)) == 0u) continue;
            char mibuf[16];
            (void)snprintf(mibuf, sizeof mibuf, "%u", s);
            g2_rt_binding_emit(ctx, stage, "none", mibuf, slots[s].offset, slots[s].size,
                               g2_rt_binding_storage_class(&slots[s]), "undeclared");
        }
        return;
    }
    /* Missing/malformed metadata fails closed: report only captured binding facts as state=unknown. */
    uint32_t bound_n = 0u;
    for (uint32_t s = 0u; s < slot_cap; s++) {
        if ((bound_mask & (1u << s)) != 0u) bound_n++;
    }
    if (bound_n == 0u) {
        g2_rt_binding_emit(ctx, stage, "unknown", "none", 0ull, 0ull, "none", "unknown");
        return;
    }
    for (uint32_t s = 0u; s < slot_cap && !ctx->truncated; s++) {
        if ((bound_mask & (1u << s)) == 0u) continue;
        char mibuf[16];
        (void)snprintf(mibuf, sizeof mibuf, "%u", s);
        g2_rt_binding_emit(ctx, stage, "unknown", mibuf, slots[s].offset, slots[s].size,
                           g2_rt_binding_storage_class(&slots[s]), "unknown");
    }
}

int nvmtl_g2_runtime_capture_log_buffer_bindings(const nvmtl_g2_runtime_capture *cap)
{
    if (!cap || !nvmtl_g2_runtime_log_enabled()) return 0;
    g2_rt_binding_log_ctx ctx;
    memset(&ctx, 0, sizeof ctx);
    const uint32_t nd = (cap->draw_count > NVMTL_G2_MAX_DRAWS) ? NVMTL_G2_MAX_DRAWS : cap->draw_count;
    for (uint32_t di = 0u; di < nd && !ctx.truncated; di++) {
        const uint32_t pidx = cap->draw_pipe_idx[di];
        const g2_rt_pipeline *pl = (pidx < cap->n_pipes) ? &cap->pipes[pidx] : NULL;
        g2_rt_binding_emit_stage(&ctx, "vs", cap->draw_vs_bufs[di], cap->draw_vs_buf_mask[di],
                                 NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS, pl ? &pl->vs_buf_diag : NULL);
        g2_rt_binding_emit_stage(&ctx, "ps", cap->draw_ps_bufs[di], cap->draw_ps_buf_mask[di],
                                 NVMTL_G2_RUNTIME_MAX_FRAGMENT_BUFFERS, pl ? &pl->ps_buf_diag : NULL);
        g2_rt_binding_emit_ibo(&ctx, &cap->draws[di]);
    }
    if (nd == 0u) {
        const g2_rt_pipeline *pl = (cap->has_pipeline && cap->cur_pipe_idx < cap->n_pipes)
                                       ? &cap->pipes[cap->cur_pipe_idx] : NULL;
        g2_rt_binding_emit_stage(&ctx, "vs", cap->vbufs, cap->vbuf_mask,
                                 NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS, pl ? &pl->vs_buf_diag : NULL);
        g2_rt_binding_emit_stage(&ctx, "ps", cap->fbufs, cap->fbuf_mask,
                                 NVMTL_G2_RUNTIME_MAX_FRAGMENT_BUFFERS, pl ? &pl->ps_buf_diag : NULL);
    }
    if (ctx.truncated) {
        char line[64];
        (void)snprintf(line, sizeof line, "nvmtl-g2: bind truncated max=%u", G2_RT_BINDING_LOG_MAX_LINES);
        line[sizeof line - 1u] = '\0';
        g2_rt_emit_log_line(line);
    }
    return (int)ctx.n_seen + (ctx.truncated ? 1 : 0);
}

/* ---- End Item 294 capture-only buffer-binding diagnostic ------------------------------------------------------ */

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
        g2_rt_capture_latch(cap, NVMTL_G2_FB_NULL_OR_MALFORMED, NVMTL_G2_CAP_DIAG_POISON_OVERFLOW);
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
        free(cap->pipes[i].fc_specs_copy);
        free(cap->pipes[i].fc_vs_copy);
        free(cap->pipes[i].fc_ps_copy);
    }
    free(cap->pending_fc_specs);
    cap->pending_fc_specs = NULL;
    cap->pending_fc_count = 0u;
    free(cap->pending_fc_vs_specs);
    cap->pending_fc_vs_specs = NULL;
    cap->pending_fc_vs_count = 0u;
    free(cap->pending_fc_ps_specs);
    cap->pending_fc_ps_specs = NULL;
    cap->pending_fc_ps_count = 0u;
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
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_MRT, NVMTL_G2_CAP_DIAG_MRT_OVERFLOW);
    if (cap->has_custom_sample_positions)
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_CUSTOM_SAMPLE_POS);
    if (rt_array_length > 1u)
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_RT_ARRAY);
    if (cap->has_visibility_buf)
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_VISIBILITY_BUF);
    if (cap->has_prior_radv_encoder)
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_PRIOR_RADV_ENCODER);
    if ((rt_width > NVMTL_GFX11_RT_MAX_DIM && rt_width != 0u) ||
        (rt_height > NVMTL_GFX11_RT_MAX_DIM && rt_height != 0u))
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_RT_DIM_OVERFLOW);
}

static void g2_rt_capture_resolve_iosurface_vmidb(nvmtl_g2_runtime_capture *cap,
                                                  nvmtl_g1_surface_desc *surf);

void nvmtl_g2_runtime_capture_set_color_attachment(nvmtl_g2_runtime_capture *cap,
                                                   uint32_t index,
                                                   const nvmtl_g2_runtime_color_attachment *ca)
{
    if (!cap || cap->finalized) return;
    if (index >= NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS) {
        if (ca) g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_MRT, NVMTL_G2_CAP_DIAG_MRT_OVERFLOW);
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
            g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_IOSURFACE_TILING);
            resolved.gpu_va = 0ull;
            resolved.iosurf = surf;
        } else {
            g2_rt_capture_resolve_iosurface_vmidb(cap, &surf);
            if (surf.vmid_b_va == 0ull) {
                g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_IOSURFACE_VMIDB);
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

/* Wave 16 W16-NM2 (I-1): deep-copy `count` nullarc_air_nir_fc_spec_t entries. Returns 0 on success
 * (including count == 0 => *out = NULL), -1 on malformed/overflow/allocation failure. */
static int g2_rt_fc_copy(const void *specs, uint32_t count, void **out, uint32_t *out_count)
{
    if (out) *out = NULL;
    if (out_count) *out_count = 0u;
    if (count == 0u) return 0;
    if (!specs || !out || !out_count || count > NULLARC_AIR_NIR_MAX_FC_SPECS) return -1;
    const size_t bytes = (size_t)count * sizeof(nullarc_air_nir_fc_spec_t);
    void *copy = malloc(bytes);
    if (!copy) return -1;
    memcpy(copy, specs, bytes);
    *out = copy;
    *out_count = count;
    return 0;
}

static int g2_rt_fc_equal(const void *a, uint32_t a_n, const void *b, uint32_t b_n)
{
    if (a_n != b_n) return 0;
    if (a_n == 0u) return 1;
    if (!a || !b) return 0;
    return memcmp(a, b, (size_t)a_n * sizeof(nullarc_air_nir_fc_spec_t)) == 0;
}

static int g2_rt_pipe_matches(const g2_rt_pipeline *e, const nvmtl_g2_runtime_pipeline *pipe,
                              const char *vs_air, const char *ps_air,
                              const void *fc_specs, uint32_t fc_count,
                              const void *vs_specs, uint32_t vs_count,
                              const void *ps_specs, uint32_t ps_count)
{
    if (!e || !pipe) return 0;
    if (strcmp(e->vs_air ? e->vs_air : "", vs_air ? vs_air : "") != 0 ||
        strcmp(e->ps_air ? e->ps_air : "", ps_air ? ps_air : "") != 0)
        return 0;
    /* Compare all descriptor fields before the trailing FC pointer/len pairs. */
    const size_t base = offsetof(nvmtl_g2_runtime_pipeline, fc_specs);
    if (memcmp(&e->desc, pipe, base) != 0) return 0;
    if (!g2_rt_fc_equal(e->fc_specs_copy, e->fc_specs_count, fc_specs, fc_count)) return 0;
    if (!g2_rt_fc_equal(e->fc_vs_copy, e->fc_vs_count, vs_specs, vs_count)) return 0;
    return g2_rt_fc_equal(e->fc_ps_copy, e->fc_ps_count, ps_specs, ps_count);
}

/* Item 285: parse bounded per-stage buffer usage metadata from captured AIR. On any missing/malformed/ambiguous
 * metadata the stage stays usage_valid == 0 so capture/commit acquisition fails closed as live (all bound slots). */
static void g2_rt_pipeline_parse_buffer_usage(const char *air, uint32_t stage,
                                              uint32_t *valid_out, uint32_t *live_mask_out,
                                              g2_rt_buf_diag_meta *diag_out)
{
    if (valid_out) *valid_out = 0u;
    if (live_mask_out) *live_mask_out = 0u;
    if (diag_out) memset(diag_out, 0, sizeof *diag_out);
    if (!air || !air[0] || !valid_out || !live_mask_out) return;
    nvmtl_air_nir_gfx_buffer_usage u;
    char err[128];
    err[0] = '\0';
    if (!nvmtl_air_nir_parse_graphics_buffer_usage(air, stage, &u, err, sizeof err)) return;
    if (!u.has_buffer_bindings || u.n_buffers > NVMTL_G2_MAX_BUFFER_SLOTS) return;
    uint32_t live = 0u;
    for (uint32_t b = 0u; b < u.n_buffers; b++) {
        if ((u.buffer_unused_mask & (1u << b)) != 0u) continue;
        const uint32_t slot = u.buffer_binding[b];
        if (slot >= 32u) return;   /* malformed slot mapping: usage unknown */
        live |= (1u << slot);
    }
    *valid_out = 1u;
    *live_mask_out = live;
    /* Item 294: diagnostic metadata is strict about the argument metadata list; missing/malformed stays
     * valid == 0 so the capture-only diagnostic emits state=unknown instead of fabricating declared slots. */
    if (!diag_out || !nvmtl_air_nir_graphics_arg_list_present(air, stage)) return;
    uint32_t bits = (u.n_buffers >= 32u) ? 0xFFFFFFFFu : ((1u << u.n_buffers) - 1u);
    diag_out->n_buffers = u.n_buffers;
    diag_out->unused_mask = u.buffer_unused_mask & bits;
    for (uint32_t b = 0u; b < u.n_buffers; b++) diag_out->metal_index[b] = u.buffer_binding[b];
    diag_out->valid = 1u;
}

/* Item 293: parse PS fragment texture liveness from captured AIR (no compiled counts needed). Missing or
 * malformed metadata leaves valid == 0 so every bound texture stays live (fail-closed capture/commit). */
static void g2_rt_pipeline_parse_texture_usage(const char *air, uint32_t stage,
                                               uint32_t *valid_out, uint32_t *live_mask_out)
{
    if (valid_out) *valid_out = 0u;
    if (live_mask_out) *live_mask_out = 0u;
    if (!air || !air[0] || !valid_out || !live_mask_out) return;
    uint32_t tm = 0u, sm = 0u;
    char err[128];
    err[0] = '\0';
    if (!nvmtl_air_nir_parse_graphics_texture_usage(air, stage, &tm, &sm, err, sizeof err)) return;
    const uint32_t bits = (1u << NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES) - 1u;
    *valid_out = 1u;
    *live_mask_out = tm & bits;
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
        g2_rt_capture_latch(cap, NVMTL_G2_FB_SHADER_COMPILE_REJECT, NVMTL_G2_CAP_DIAG_PIPELINE_NULL);
        free(cap->pending_fc_specs);
        cap->pending_fc_specs = NULL;
        cap->pending_fc_count = 0u;
        free(cap->pending_fc_vs_specs);
        cap->pending_fc_vs_specs = NULL;
        cap->pending_fc_vs_count = 0u;
        free(cap->pending_fc_ps_specs);
        cap->pending_fc_ps_specs = NULL;
        cap->pending_fc_ps_count = 0u;
        return;
    }
    if (pipe->has_tessellation || pipe->has_fbfetch || pipe->has_storage_write)
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_TESS_FBFETCH_STORAGE);
    if (pipe->sample_count != 1u && pipe->sample_count != 4u)
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_MSAA, NVMTL_G2_CAP_DIAG_SAMPLE_COUNT);
    if (pipe->color_attachment_count > NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS)
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_MRT, NVMTL_G2_CAP_DIAG_MRT_OVERFLOW);

    /* Wave 16 W16-NM2 (I-1): FC specs may arrive inline on `pipe` or staged via set_pipeline_fc().
     * Wave 16 integration (Item 266): per-stage tables (inline or staged) take precedence for that stage. */
    const void *fc_src = (pipe->fc_specs != NULL && pipe->fc_specs_len > 0u) ? pipe->fc_specs : NULL;
    uint32_t fc_n = fc_src ? pipe->fc_specs_len : 0u;
    if (!fc_src && cap->pending_fc_count > 0u) {
        fc_src = cap->pending_fc_specs;
        fc_n = cap->pending_fc_count;
    }
    const void *vs_src = (pipe->fc_specs_vs != NULL && pipe->fc_specs_vs_len > 0u) ? pipe->fc_specs_vs : NULL;
    uint32_t vs_n = vs_src ? pipe->fc_specs_vs_len : 0u;
    if (!vs_src && cap->pending_fc_vs_count > 0u) {
        vs_src = cap->pending_fc_vs_specs;
        vs_n = cap->pending_fc_vs_count;
    }
    const void *ps_src = (pipe->fc_specs_ps != NULL && pipe->fc_specs_ps_len > 0u) ? pipe->fc_specs_ps : NULL;
    uint32_t ps_n = ps_src ? pipe->fc_specs_ps_len : 0u;
    if (!ps_src && cap->pending_fc_ps_count > 0u) {
        ps_src = cap->pending_fc_ps_specs;
        ps_n = cap->pending_fc_ps_count;
    }
    if ((pipe->fc_specs != NULL) != (pipe->fc_specs_len > 0u) ||
        (pipe->fc_specs_vs != NULL) != (pipe->fc_specs_vs_len > 0u) ||
        (pipe->fc_specs_ps != NULL) != (pipe->fc_specs_ps_len > 0u) ||
        fc_n > NULLARC_AIR_NIR_MAX_FC_SPECS || vs_n > NULLARC_AIR_NIR_MAX_FC_SPECS ||
        ps_n > NULLARC_AIR_NIR_MAX_FC_SPECS) {
        g2_rt_capture_latch(cap, NVMTL_G2_FB_SHADER_COMPILE_REJECT, NVMTL_G2_CAP_DIAG_PIPELINE_FC_MALFORMED);
        cap->has_pipeline = 0;
        cap->cur_pipe_idx = UINT32_MAX;
        free(cap->pending_fc_specs);
        cap->pending_fc_specs = NULL;
        cap->pending_fc_count = 0u;
        free(cap->pending_fc_vs_specs);
        cap->pending_fc_vs_specs = NULL;
        cap->pending_fc_vs_count = 0u;
        free(cap->pending_fc_ps_specs);
        cap->pending_fc_ps_specs = NULL;
        cap->pending_fc_ps_count = 0u;
        return;
    }

    const char *vair = vs_air ? vs_air : "";
    const char *pair = ps_air ? ps_air : "";
    for (uint32_t i = 0; i < cap->n_pipes; i++) {
        if (g2_rt_pipe_matches(&cap->pipes[i], pipe, vair, pair, fc_src, fc_n, vs_src, vs_n, ps_src, ps_n)) {
            cap->cur_pipe_idx = i;
            cap->has_pipeline = 1;
            free(cap->pending_fc_specs);
            cap->pending_fc_specs = NULL;
            cap->pending_fc_count = 0u;
            free(cap->pending_fc_vs_specs);
            cap->pending_fc_vs_specs = NULL;
            cap->pending_fc_vs_count = 0u;
            free(cap->pending_fc_ps_specs);
            cap->pending_fc_ps_specs = NULL;
            cap->pending_fc_ps_count = 0u;
            return;
        }
    }
    if (cap->n_pipes >= NVMTL_G2_RUNTIME_MAX_PIPELINES) {
        cap->pipe_overflow = 1;
        cap->cur_pipe_idx = UINT32_MAX;
        cap->has_pipeline = 0;
        g2_rt_capture_latch(cap, NVMTL_G2_FB_SHADER_COMPILE_REJECT, NVMTL_G2_CAP_DIAG_PIPELINE_OVERFLOW);
        free(cap->pending_fc_specs);
        cap->pending_fc_specs = NULL;
        cap->pending_fc_count = 0u;
        free(cap->pending_fc_vs_specs);
        cap->pending_fc_vs_specs = NULL;
        cap->pending_fc_vs_count = 0u;
        free(cap->pending_fc_ps_specs);
        cap->pending_fc_ps_specs = NULL;
        cap->pending_fc_ps_count = 0u;
        return;
    }
    char *vcopy = g2_rt_strdup(vair);
    char *pcopy = g2_rt_strdup(pair);
    void *fc_copy = NULL;
    uint32_t fc_copy_n = 0u;
    void *vs_copy = NULL;
    uint32_t vs_copy_n = 0u;
    void *ps_copy = NULL;
    uint32_t ps_copy_n = 0u;
    if (!vcopy || !pcopy || g2_rt_fc_copy(fc_src, fc_n, &fc_copy, &fc_copy_n) != 0 ||
        g2_rt_fc_copy(vs_src, vs_n, &vs_copy, &vs_copy_n) != 0 ||
        g2_rt_fc_copy(ps_src, ps_n, &ps_copy, &ps_copy_n) != 0) {
        free(vcopy);
        free(pcopy);
        free(fc_copy);
        free(vs_copy);
        free(ps_copy);
        cap->cur_pipe_idx = UINT32_MAX;
        cap->has_pipeline = 0;
        g2_rt_capture_latch(cap, NVMTL_G2_FB_SHADER_COMPILE_REJECT, NVMTL_G2_CAP_DIAG_OTHER);
        free(cap->pending_fc_specs);
        cap->pending_fc_specs = NULL;
        cap->pending_fc_count = 0u;
        free(cap->pending_fc_vs_specs);
        cap->pending_fc_vs_specs = NULL;
        cap->pending_fc_vs_count = 0u;
        free(cap->pending_fc_ps_specs);
        cap->pending_fc_ps_specs = NULL;
        cap->pending_fc_ps_count = 0u;
        return;
    }
    g2_rt_pipeline *e = &cap->pipes[cap->n_pipes];
    memset(e, 0, sizeof *e);
    e->desc = *pipe;
    e->desc.fc_specs = fc_copy;
    e->desc.fc_specs_len = fc_copy_n;
    e->desc.fc_specs_vs = vs_copy;
    e->desc.fc_specs_vs_len = vs_copy_n;
    e->desc.fc_specs_ps = ps_copy;
    e->desc.fc_specs_ps_len = ps_copy_n;
    e->vs_air = vcopy;
    e->ps_air = pcopy;
    e->vin_has_inputs = nvmtl_g2_vin_parse_air_inputs(vcopy, e->vin_types);
    g2_rt_pipeline_parse_buffer_usage(vcopy, NULLARC_AIR_NIR_STAGE_VERTEX,
                                      &e->vs_usage_valid, &e->vs_live_metal_mask, &e->vs_buf_diag);
    g2_rt_pipeline_parse_buffer_usage(pcopy, NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                      &e->ps_usage_valid, &e->ps_live_metal_mask, &e->ps_buf_diag);
    g2_rt_pipeline_parse_texture_usage(pcopy, NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                       &e->ps_tex_usage_valid, &e->ps_live_tex_mask);
    e->fc_specs_copy = fc_copy;
    e->fc_specs_count = fc_copy_n;
    e->fc_vs_copy = vs_copy;
    e->fc_vs_count = vs_copy_n;
    e->fc_ps_copy = ps_copy;
    e->fc_ps_count = ps_copy_n;
    cap->cur_pipe_idx = cap->n_pipes;
    cap->has_pipeline = 1;
    cap->n_pipes++;
    free(cap->pending_fc_specs);
    cap->pending_fc_specs = NULL;
    cap->pending_fc_count = 0u;
    free(cap->pending_fc_vs_specs);
    cap->pending_fc_vs_specs = NULL;
    cap->pending_fc_vs_count = 0u;
    free(cap->pending_fc_ps_specs);
    cap->pending_fc_ps_specs = NULL;
    cap->pending_fc_ps_count = 0u;
}

void nvmtl_g2_runtime_set_pipeline_fc(nvmtl_g2_runtime_capture *cap,
                                      const void *fc_specs, uint32_t fc_specs_len)
{
    if (!cap || cap->finalized) return;
    void *copy = NULL;
    uint32_t n = 0u;
    if (g2_rt_fc_copy(fc_specs, fc_specs_len, &copy, &n) != 0) {
        g2_rt_capture_latch(cap, NVMTL_G2_FB_SHADER_COMPILE_REJECT, NVMTL_G2_CAP_DIAG_PIPELINE_FC_MALFORMED);
        return;
    }
    if (cap->has_pipeline && cap->cur_pipe_idx < cap->n_pipes) {
        g2_rt_pipeline *p = &cap->pipes[cap->cur_pipe_idx];
        free(p->fc_specs_copy);
        p->fc_specs_copy = copy;
        p->fc_specs_count = n;
        p->desc.fc_specs = copy;
        p->desc.fc_specs_len = n;
        return;
    }
    free(cap->pending_fc_specs);
    cap->pending_fc_specs = copy;
    cap->pending_fc_count = n;
}

void nvmtl_g2_runtime_set_pipeline_fc_stage(nvmtl_g2_runtime_capture *cap, uint32_t stage,
                                            const void *fc_specs, uint32_t fc_specs_len)
{
    if (!cap || cap->finalized) return;
    if (stage != NULLARC_AIR_NIR_STAGE_VERTEX && stage != NULLARC_AIR_NIR_STAGE_FRAGMENT) {
        g2_rt_capture_latch(cap, NVMTL_G2_FB_SHADER_COMPILE_REJECT, NVMTL_G2_CAP_DIAG_PIPELINE_FC_MALFORMED);
        return;
    }
    void *copy = NULL;
    uint32_t n = 0u;
    if (g2_rt_fc_copy(fc_specs, fc_specs_len, &copy, &n) != 0) {
        g2_rt_capture_latch(cap, NVMTL_G2_FB_SHADER_COMPILE_REJECT, NVMTL_G2_CAP_DIAG_PIPELINE_FC_MALFORMED);
        return;
    }
    const int is_ps = (stage == NULLARC_AIR_NIR_STAGE_FRAGMENT);
    if (cap->has_pipeline && cap->cur_pipe_idx < cap->n_pipes) {
        g2_rt_pipeline *p = &cap->pipes[cap->cur_pipe_idx];
        if (is_ps) {
            free(p->fc_ps_copy);
            p->fc_ps_copy = copy;
            p->fc_ps_count = n;
            p->desc.fc_specs_ps = copy;
            p->desc.fc_specs_ps_len = n;
        } else {
            free(p->fc_vs_copy);
            p->fc_vs_copy = copy;
            p->fc_vs_count = n;
            p->desc.fc_specs_vs = copy;
            p->desc.fc_specs_vs_len = n;
        }
        return;
    }
    if (is_ps) {
        free(cap->pending_fc_ps_specs);
        cap->pending_fc_ps_specs = copy;
        cap->pending_fc_ps_count = n;
    } else {
        free(cap->pending_fc_vs_specs);
        cap->pending_fc_vs_specs = copy;
        cap->pending_fc_vs_count = n;
    }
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
    /* Wave 15 W15-NM2: MTLTriangleFillModeLines is encoded natively via PA_SU_SC_MODE_CNTL. */
}

void nvmtl_g2_runtime_capture_set_depth_bias(nvmtl_g2_runtime_capture *cap, int enabled)
{
    if (!cap || cap->finalized) return;
    cap->depth_bias = enabled ? 1 : 0;
    if (cap->depth_bias)
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_DEPTH_BIAS);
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
    /* Wave 15 W15-NM2: CB_BLEND_RED..ALPHA are programmed natively; non-finite values fail closed. */
    if (!isfinite(rgba[0]) || !isfinite(rgba[1]) || !isfinite(rgba[2]) || !isfinite(rgba[3])) {
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_BLEND_COLOR_NONFINITE);
        return;
    }
    cap->has_blend_color = (rgba[0] != 0.0f || rgba[1] != 0.0f ||
                            rgba[2] != 0.0f || rgba[3] != 0.0f) ? 1 : 0;
}

static void g2_rt_capture_add_native_buf_origin(nvmtl_g2_runtime_capture *cap,
                                                void *native_buf, uint64_t va, uint64_t size,
                                                uint8_t origin);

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
            if (!cap->buf_oob_valid) {
                cap->buf_oob_valid = 1;
                cap->buf_oob_slot = slot;
                cap->buf_oob_stage = 0u;
            }
            g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_VBUF_SLOT_OOB);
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
    s->storage_class = NVMTL_G2_BUF_STORAGE_UNKNOWN;
    cap->vbuf_mask |= (1u << slot);
    if (va_a != 0ull && size != 0ull) {
        const uint64_t psz = (offset < size) ? (size - offset) : size;
        g2_rt_capture_add_poison(cap, va_a, psz);
    }
    if (native_buf) {
        const uint64_t base_va = (va_b >= offset) ? (va_b - offset) : va_b;
        g2_rt_capture_add_native_buf_origin(cap, native_buf, base_va, size, G2_RT_NB_ORIGIN_VS_BUF);
    }
}

void nvmtl_g2_runtime_capture_set_vertex_stride(nvmtl_g2_runtime_capture *cap,
                                                uint32_t slot, uint32_t stride)
{
    if (!cap || cap->finalized) return;
    if (slot >= NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS) {
        if (stride != 0u) {
            if (!cap->buf_oob_valid) {
                cap->buf_oob_valid = 1;
                cap->buf_oob_slot = slot;
                cap->buf_oob_stage = 0u;
            }
            g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_VBUF_SLOT_OOB);
        }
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
            if (!cap->buf_oob_valid) {
                cap->buf_oob_valid = 1;
                cap->buf_oob_slot = slot;
                cap->buf_oob_stage = 1u;
            }
            g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_FBUF_SLOT_OOB);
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
    s->storage_class = NVMTL_G2_BUF_STORAGE_UNKNOWN;
    cap->fbuf_mask |= (1u << slot);
    if (va_a != 0ull && size != 0ull) {
        const uint64_t psz = (offset < size) ? (size - offset) : size;
        g2_rt_capture_add_poison(cap, va_a, psz);
    }
    if (native_buf) {
        const uint64_t base_va = (va_b >= offset) ? (va_b - offset) : va_b;
        g2_rt_capture_add_native_buf_origin(cap, native_buf, base_va, size, G2_RT_NB_ORIGIN_PS_BUF);
    }
}

void nvmtl_g2_runtime_capture_mark_private_mirror(nvmtl_g2_runtime_capture *cap,
                                                  int is_fragment, uint32_t slot,
                                                  void *private_mirror)
{
    if (!cap || cap->finalized) return;
    if (is_fragment) {
        if (slot >= NVMTL_G2_RUNTIME_MAX_FRAGMENT_BUFFERS) return;
        if ((cap->fbuf_mask & (1u << slot)) == 0u) return;
        cap->fbufs[slot].is_private = 1u;
        cap->fbufs[slot].private_mirror = private_mirror;
    } else {
        if (slot >= NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS) return;
        if ((cap->vbuf_mask & (1u << slot)) == 0u) return;
        cap->vbufs[slot].is_private = 1u;
        cap->vbufs[slot].private_mirror = private_mirror;
    }
}

void nvmtl_g2_runtime_capture_mark_managed_mirror(nvmtl_g2_runtime_capture *cap,
                                                  int is_fragment, uint32_t slot,
                                                  void *managed_mirror)
{
    if (!cap || cap->finalized) return;
    if (is_fragment) {
        if (slot >= NVMTL_G2_RUNTIME_MAX_FRAGMENT_BUFFERS) return;
        if ((cap->fbuf_mask & (1u << slot)) == 0u) return;
        cap->fbufs[slot].is_managed = 1u;
        cap->fbufs[slot].managed_mirror = managed_mirror;
    } else {
        if (slot >= NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS) return;
        if ((cap->vbuf_mask & (1u << slot)) == 0u) return;
        cap->vbufs[slot].is_managed = 1u;
        cap->vbufs[slot].managed_mirror = managed_mirror;
    }
}

void nvmtl_g2_runtime_capture_mark_buffer_storage(nvmtl_g2_runtime_capture *cap,
                                                  int is_fragment, uint32_t slot,
                                                  uint32_t storage_class)
{
    if (!cap || cap->finalized) return;
    if (storage_class > NVMTL_G2_BUF_STORAGE_PRIVATE) storage_class = NVMTL_G2_BUF_STORAGE_UNKNOWN;
    if (is_fragment) {
        if (slot >= NVMTL_G2_RUNTIME_MAX_FRAGMENT_BUFFERS) return;
        if ((cap->fbuf_mask & (1u << slot)) == 0u) return;
        cap->fbufs[slot].storage_class = (uint8_t)storage_class;
    } else {
        if (slot >= NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS) return;
        if ((cap->vbuf_mask & (1u << slot)) == 0u) return;
        cap->vbufs[slot].storage_class = (uint8_t)storage_class;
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
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_TEXTURE, NVMTL_G2_CAP_DIAG_IOSURFACE_TILING);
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
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_TEXTURE, NVMTL_G2_CAP_DIAG_IOSURFACE_VMIDB);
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
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_TEXTURE, NVMTL_G2_CAP_DIAG_IOSURFACE_LEASE);
        return;
    }
    cap->iosurf_lease_caches[cap->n_iosurf_leases] = cache;
    cap->iosurf_leases[cap->n_iosurf_leases] = lease;
    cap->n_iosurf_leases++;
    surf->vmid_b_va = lease.gpu_va;
}

void nvmtl_g2_runtime_capture_set_frag_texture_ex(nvmtl_g2_runtime_capture *cap,
                                                  uint32_t slot,
                                                  const nvmtl_g1_surface_desc *surf,
                                                  uint32_t gfx_tex_format)
{
    if (!cap || cap->finalized) return;
    if (slot >= NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES) {
        if (surf) {
            cap->frag_tex_oob = 1;
            g2_rt_log_rejected_tex_shape(cap, slot, (uint32_t)surf->tex_type, surf->mip_count,
                                         surf->array_length, surf->sample_count, (uint32_t)surf->format);
            if (!cap->tex_shape_valid) {
                /* Wave 18B (Item 272): best-effort shape detail for an out-of-range texture slot. */
                cap->tex_shape_valid = 1;
                cap->tex_shape_slot = slot;
                cap->tex_shape_type = (uint32_t)surf->tex_type;
                cap->tex_shape_mips = surf->mip_count;
                cap->tex_shape_array = surf->array_length;
                cap->tex_shape_samples = surf->sample_count;
                cap->tex_shape_format = (uint32_t)surf->format;
            }
            g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_TEXTURE, NVMTL_G2_CAP_DIAG_FRAG_TEX_SLOT_OOB);
        }
        return;
    }
    cap->tex_shape_deferred_mask &= ~(1u << slot);
    if (surf) {
        nvmtl_g1_surface_desc s = *surf;
        if (s.is_iosurface) g2_rt_capture_resolve_iosurface_vmidb(cap, &s);
        cap->frag_tex[slot] = s;
        cap->frag_tex_fmt[slot] = gfx_tex_format;
        cap->has_frag_tex[slot] = 1;
        cap->frag_tex_mask |= (1u << slot);
        if (s.vmid_a_va != 0ull && s.alloc_bytes != 0ull)
            g2_rt_capture_add_poison(cap, s.vmid_a_va, s.alloc_bytes);
    } else {
        memset(&cap->frag_tex[slot], 0, sizeof cap->frag_tex[slot]);
        cap->frag_tex_fmt[slot] = 0u;
        cap->has_frag_tex[slot] = 0;
        cap->frag_tex_mask &= ~(1u << slot);
    }
}

void nvmtl_g2_runtime_capture_set_frag_texture(nvmtl_g2_runtime_capture *cap,
                                               uint32_t slot,
                                               const nvmtl_g1_surface_desc *surf)
{
    nvmtl_g2_runtime_capture_set_frag_texture_ex(cap, slot, surf, 0u);
}

nvmtl_gfx11_tex_format nvmtl_g2_runtime_tex_format_from_mtl(uint32_t mtl_pixel_format)
{
    switch (mtl_pixel_format) {
    case NVMTL_G2_MTL_PIXEL_FORMAT_R8_UNORM:     return NVMTL_GFX11_TEX_FMT_R8_UNORM;
    case NVMTL_G2_MTL_PIXEL_FORMAT_R8_UINT:      return NVMTL_GFX11_TEX_FMT_R8_UINT;
    case NVMTL_G2_MTL_PIXEL_FORMAT_RG8_UNORM:    return NVMTL_GFX11_TEX_FMT_RG8_UNORM;
    case NVMTL_G2_MTL_PIXEL_FORMAT_R16_FLOAT:    return NVMTL_GFX11_TEX_FMT_R16_FLOAT;
    case NVMTL_G2_MTL_PIXEL_FORMAT_RG16_FLOAT:   return NVMTL_GFX11_TEX_FMT_RG16_FLOAT;
    case NVMTL_G2_MTL_PIXEL_FORMAT_R32_FLOAT:    return NVMTL_GFX11_TEX_FMT_R32_FLOAT;
    case NVMTL_G2_MTL_PIXEL_FORMAT_R32_UINT:     return NVMTL_GFX11_TEX_FMT_R32_UINT;
    case NVMTL_G2_MTL_PIXEL_FORMAT_R32_SINT:     return NVMTL_GFX11_TEX_FMT_R32_SINT;
    case NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM:  return NVMTL_GFX11_TEX_FMT_RGBA8_UNORM;
    case NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM:  return NVMTL_GFX11_TEX_FMT_BGRA8_UNORM;
    case NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM_SRGB: return NVMTL_GFX11_TEX_FMT_RGBA8_SRGB;
    case NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB: return NVMTL_GFX11_TEX_FMT_BGRA8_SRGB;
    case NVMTL_G2_MTL_PIXEL_FORMAT_RGBA16_FLOAT: return NVMTL_GFX11_TEX_FMT_RGBA16_FLOAT;
    case NVMTL_G2_MTL_PIXEL_FORMAT_RGBA32_FLOAT: return NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT;
    case NVMTL_G2_MTL_PIXEL_FORMAT_BGR10A2_UNORM: return NVMTL_GFX11_TEX_FMT_BGR10A2_UNORM;
    case NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT: return NVMTL_GFX11_TEX_FMT_D32_FLOAT;
    case NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH16_UNORM: return NVMTL_GFX11_TEX_FMT_D16_UNORM;
    default: return NVMTL_GFX11_TEX_FMT_INVALID;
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
            g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_TEXTURE, NVMTL_G2_CAP_DIAG_FRAG_SAMP_SLOT_OOB);
        }
        return;
    }
    if (samp) {
        cap->frag_samp[slot] = *samp;
        cap->has_frag_samp[slot] = 1;
        cap->frag_samp_mask |= (1u << slot);
    } else {
        memset(&cap->frag_samp[slot], 0, sizeof cap->frag_samp[slot]);
        cap->frag_samp_compare[slot] = 0u;
        cap->has_frag_samp[slot] = 0;
        cap->frag_samp_mask &= ~(1u << slot);
    }
}

void nvmtl_g2_runtime_capture_set_frag_sampler_compare(nvmtl_g2_runtime_capture *cap,
                                                       uint32_t slot,
                                                       uint32_t mtl_compare_function)
{
    if (!cap || cap->finalized) return;
    if (slot >= NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS) {
        if (mtl_compare_function != 0u) {
            cap->frag_samp_oob = 1;
            g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_TEXTURE, NVMTL_G2_CAP_DIAG_FRAG_SAMP_SLOT_OOB);
        }
        return;
    }
    if (mtl_compare_function > 7u) {
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_TEXTURE, NVMTL_G2_CAP_DIAG_SAMPLER_COMPARE_RANGE);
        cap->frag_samp_compare[slot] = 0u;
        return;
    }
    cap->frag_samp_compare[slot] = mtl_compare_function;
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
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_COLOR_STORE_ACTION);
}

void nvmtl_g2_runtime_capture_note_depth_store_action(nvmtl_g2_runtime_capture *cap,
                                                      uint32_t raw_store_action)
{
    if (!cap || cap->finalized || !cap->has_depth) return;
    cap->depth.store_action = raw_store_action;
    if (raw_store_action != NVMTL_G2_MTL_STORE_DONT_CARE &&
        raw_store_action != NVMTL_G2_MTL_STORE_STORE)
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_DEPTH_STORE_RESOLVE);
}

void nvmtl_g2_runtime_capture_note_stencil_store_action(nvmtl_g2_runtime_capture *cap,
                                                        uint32_t raw_store_action)
{
    if (!cap || cap->finalized || !cap->has_depth) return;
    cap->depth.stencil_store_action = raw_store_action;
    if (raw_store_action != NVMTL_G2_MTL_STORE_DONT_CARE &&
        raw_store_action != NVMTL_G2_MTL_STORE_STORE)
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_STENCIL_STORE_RESOLVE);
}

void nvmtl_g2_runtime_capture_note_visibility_or_counter(nvmtl_g2_runtime_capture *cap,
                                                         int is_visibility, int is_counter)
{
    if (!cap || cap->finalized) return;
    if (is_visibility) cap->has_visibility_buf = 1;
    if (is_visibility)
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_VISIBILITY_BUF);
    else if (is_counter)
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_COUNTER_BUF);
}

void nvmtl_g2_runtime_capture_note_ineligible(nvmtl_g2_runtime_capture *cap, uint64_t fallback_mask)
{
    if (!cap || cap->finalized || fallback_mask == NVMTL_G2_FB_NONE) return;
    /* ObjC-side guard mapping: the sampled-texture metadata guard (mipmapped/arrayed/MSAA/non-2D)
     * reports UNSUPPORTED_TEXTURE; the attachment-subresource / prior-RADV guards report
     * UNSUPPORTED_STATE. Preserve the caller's exact mask while recording a structured sub-reason. */
    uint64_t reasons = 0ull;
    if ((fallback_mask & NVMTL_G2_FB_UNSUPPORTED_TEXTURE) != 0ull)
        reasons |= NVMTL_G2_CAP_DIAG_NON2D_OR_MIP_TEX;
    if ((fallback_mask & NVMTL_G2_FB_UNSUPPORTED_STATE) != 0ull)
        reasons |= NVMTL_G2_CAP_DIAG_SUBRESOURCE_STATE;
    if (reasons == 0ull) reasons = NVMTL_G2_CAP_DIAG_OTHER;
    g2_rt_capture_latch(cap, fallback_mask, reasons);
}

void nvmtl_g2_runtime_capture_note_texture_shape(nvmtl_g2_runtime_capture *cap,
                                                 uint32_t slot,
                                                 uint32_t mtl_tex_type,
                                                 uint32_t mip_levels,
                                                 uint32_t array_length,
                                                 uint32_t sample_count,
                                                 uint32_t mtl_pixel_format)
{
    if (!cap || cap->finalized) return;
    g2_rt_log_rejected_tex_shape(cap, slot, mtl_tex_type, mip_levels, array_length,
                                 sample_count, mtl_pixel_format);
    if (cap->tex_shape_valid) return; /* bounded: keep the first offending shape */
    cap->tex_shape_valid = 1;
    cap->tex_shape_slot = slot;
    cap->tex_shape_type = mtl_tex_type;
    cap->tex_shape_mips = mip_levels;
    cap->tex_shape_array = array_length;
    cap->tex_shape_samples = sample_count;
    cap->tex_shape_format = mtl_pixel_format;
}

void nvmtl_g2_runtime_capture_note_texture_shape_deferred(nvmtl_g2_runtime_capture *cap,
                                                          uint32_t slot,
                                                          uint32_t mtl_tex_type,
                                                          uint32_t mip_levels,
                                                          uint32_t array_length,
                                                          uint32_t sample_count,
                                                          uint32_t mtl_pixel_format)
{
    if (!cap || cap->finalized || slot >= NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES) return;
    cap->tex_shape_deferred_mask |= (1u << slot);
    cap->tex_shape_deferred_type[slot] = mtl_tex_type;
    cap->tex_shape_deferred_mips[slot] = mip_levels;
    cap->tex_shape_deferred_array[slot] = array_length;
    cap->tex_shape_deferred_samples[slot] = sample_count;
    cap->tex_shape_deferred_format[slot] = mtl_pixel_format;
}

uint32_t nvmtl_g2_runtime_capture_deferred_texture_mask(const nvmtl_g2_runtime_capture *cap)
{
    return cap ? cap->tex_shape_deferred_mask : 0u;
}

void nvmtl_g2_runtime_capture_note_attachment_subresource(nvmtl_g2_runtime_capture *cap,
                                                          uint32_t kind,
                                                          uint32_t index,
                                                          uint32_t level,
                                                          uint32_t slice,
                                                          uint32_t depth_plane)
{
    if (!cap || cap->finalized) return;
    if (cap->subres_valid) return; /* bounded: keep the first offending subresource */
    cap->subres_valid = 1;
    cap->subres_kind = kind;
    cap->subres_index = index;
    cap->subres_level = level;
    cap->subres_slice = slice;
    cap->subres_plane = depth_plane;
}

static void g2_rt_capture_add_native_buf_origin(nvmtl_g2_runtime_capture *cap,
                                                void *native_buf, uint64_t va, uint64_t size,
                                                uint8_t origin)
{
    if (!cap || !native_buf || cap->finalized) return;
    for (uint32_t i = 0; i < cap->n_native_bufs; i++) {
        if (cap->native_bufs[i].nb == native_buf) {
            cap->native_bufs[i].origin |= origin;
            return;
        }
    }
    if (cap->n_native_bufs >= NVMTL_G2_RUNTIME_MAX_NATIVE_BUFS) {
        cap->native_buf_overflow = 1;
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_NATIVE_BUF_OVERFLOW);
        return;
    }
    cap->native_bufs[cap->n_native_bufs].nb = native_buf;
    cap->native_bufs[cap->n_native_bufs].va = va;
    cap->native_bufs[cap->n_native_bufs].size = size;
    cap->native_bufs[cap->n_native_bufs].origin = origin ? origin : G2_RT_NB_ORIGIN_OTHER;
    cap->n_native_bufs++;
}

void nvmtl_g2_runtime_capture_add_native_buf(nvmtl_g2_runtime_capture *cap,
                                             void *native_buf, uint64_t va, uint64_t size)
{
    g2_rt_capture_add_native_buf_origin(cap, native_buf, va, size, G2_RT_NB_ORIGIN_OTHER);
}

void nvmtl_g2_runtime_capture_record_draw(nvmtl_g2_runtime_capture *cap,
                                          const nvmtl_g2_runtime_draw_desc *draw)
{
    if (!cap || cap->finalized) return;
    if (!draw) {
        g2_rt_capture_latch(cap, NVMTL_G2_FB_NULL_OR_MALFORMED, NVMTL_G2_CAP_DIAG_DRAW_NULL);
        return;
    }
    if (cap->draw_overflow || cap->draw_count >= NVMTL_G2_MAX_DRAWS) {
        cap->draw_overflow = 1;
        g2_rt_capture_latch(cap, NVMTL_G2_FB_NULL_OR_MALFORMED, NVMTL_G2_CAP_DIAG_DRAW_OVERFLOW);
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
    snap.has_blend_color = cap->has_blend_color;
    memcpy(snap.blend_color, cap->blend_color, sizeof snap.blend_color);
    cap->draw_fixed[idx] = snap;

    uint32_t pi = UINT32_MAX;
    if (cap->has_pipeline && cap->cur_pipe_idx < cap->n_pipes) {
        pi = cap->cur_pipe_idx;
    } else {
        g2_rt_capture_latch(cap, NVMTL_G2_FB_SHADER_COMPILE_REJECT, NVMTL_G2_CAP_DIAG_DRAW_PIPELINE_MISSING);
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

    /* Wave 18B (Item 272): snapshot fragment textures/samplers per draw (not only the last-bound state). */
    cap->draw_frag_tex_mask[idx] = cap->frag_tex_mask;
    for (uint32_t s = 0u; s < NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES; s++) {
        if ((cap->frag_tex_mask & (1u << s)) != 0u) {
            cap->draw_frag_tex[idx][s] = cap->frag_tex[s];
            cap->draw_frag_tex_fmt[idx][s] = cap->frag_tex_fmt[s];
        } else {
            memset(&cap->draw_frag_tex[idx][s], 0, sizeof cap->draw_frag_tex[idx][s]);
            cap->draw_frag_tex_fmt[idx][s] = 0u;
        }
    }
    cap->draw_frag_samp_mask[idx] = cap->frag_samp_mask;
    for (uint32_t s = 0u; s < NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS; s++) {
        cap->draw_frag_samp_compare[idx][s] = cap->frag_samp_compare[s];
        if ((cap->frag_samp_mask & (1u << s)) != 0u)
            cap->draw_frag_samp[idx][s] = cap->frag_samp[s];
        else
            memset(&cap->draw_frag_samp[idx][s], 0, sizeof cap->draw_frag_samp[idx][s]);
    }

    if (draw->indirect || draw->tessellation)
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_DRAW_INDIRECT_TESS);
    if (draw->mtl_prim_type != NVMTL_G2_MTL_PRIM_POINT &&
        draw->mtl_prim_type != NVMTL_G2_MTL_PRIM_LINE &&
        draw->mtl_prim_type != NVMTL_G2_MTL_PRIM_LINE_STRIP &&
        draw->mtl_prim_type != NVMTL_G2_MTL_PRIM_TRIANGLE &&
        draw->mtl_prim_type != NVMTL_G2_MTL_PRIM_TRIANGLE_STRIP)
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_DRAW_PRIM_TYPE);
    if (draw->indexed && draw->mtl_index_type != NVMTL_G2_MTL_INDEX_UINT16 &&
        draw->mtl_index_type != NVMTL_G2_MTL_INDEX_UINT32)
        g2_rt_capture_latch(cap, NVMTL_G2_FB_UNSUPPORTED_STATE, NVMTL_G2_CAP_DIAG_DRAW_INDEX_TYPE);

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
        const g2_rt_pipeline *pl = &cap->pipes[pidx];
        const nvmtl_g2_runtime_pipeline *pd = &pl->desc;
        if (pd->vertex_attr_count > 0u || pd->has_vertex_descriptor) {
            /* Wave 18A (Item 270): mirror the encoder's 16-byte VIN table start alignment. */
            need = (need + (G2_VIN_STAGE_ALIGN - 1u)) & ~(size_t)(G2_VIN_STAGE_ALIGN - 1u);
            need += NVMTL_G2_RUNTIME_VIN_TABLE_BYTES;
            /* Wave 17B (Item 269): reserve aux space for vertex-format conversion staging (non-direct
             * AIR-typed attributes of non-indexed draws). Encode fails closed if the budget is exceeded. */
            if (pl->vin_has_inputs > 0u) {
                const nvmtl_g2_runtime_draw_desc *dd = &cap->draws[i];
                for (uint32_t a = 0u; a < pd->vertex_attr_count; a++) {
                    const nvmtl_g2_runtime_vertex_attr *at = &pd->vertex_attrs[a];
                    if (at->attribute_index >= 32u) continue;
                    const nvmtl_g2_vin_type *vt = &pl->vin_types[at->attribute_index];
                    if (!vt->present || !vt->valid || nvmtl_g2_vin_format_direct(at->format, vt)) continue;
                    if (dd->indexed || dd->vertex_start != 0ull || dd->vertex_count == 0u ||
                        dd->vertex_count > G2_VIN_CONVERT_MAX_VERTS) continue;
                    if (at->buffer_index >= NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS ||
                        !pd->vertex_layouts[at->buffer_index].present ||
                        pd->vertex_layouts[at->buffer_index].step_function != NVMTL_G2_MTL_VSTEP_PER_VERTEX)
                        continue;
                    const uint32_t rec = nvmtl_g2_vin_record_bytes(vt);
                    if (rec == 0u) continue;
                    need = (need + (G2_VIN_STAGE_ALIGN - 1u)) & ~(size_t)(G2_VIN_STAGE_ALIGN - 1u);
                    const size_t add = (size_t)dd->vertex_count * (size_t)rec;
                    if (need + add <= (size_t)G2_VIN_CONVERT_MAX_TOTAL) need += add;
                    /* Wave 18A (Item 270): align the cursor after each staged conversion block. */
                    need = (need + (G2_VIN_STAGE_ALIGN - 1u)) & ~(size_t)(G2_VIN_STAGE_ALIGN - 1u);
                }
            }
            need += NVMTL_G2_RUNTIME_VBO_TABLE_BYTES;
        }
    }
    return need;
}

uint64_t nvmtl_g2_runtime_capture_ineligible_mask(const nvmtl_g2_runtime_capture *cap)
{
    return cap ? cap->ineligible_mask : NVMTL_G2_FB_NULL_OR_MALFORMED;
}

uint32_t nvmtl_g2_runtime_capture_native_buf_count(const nvmtl_g2_runtime_capture *cap)
{
    if (!cap) return 0u;
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < cap->n_native_bufs; i++)
        if (g2_rt_commit_native_buf_needed(cap, i)) n++;
    return n;
}

int nvmtl_g2_runtime_capture_native_buf_at(const nvmtl_g2_runtime_capture *cap, uint32_t idx,
                                           void **native_buf, uint64_t *va, uint64_t *size)
{
    if (!cap) return -1;
    uint32_t seen = 0u;
    for (uint32_t i = 0u; i < cap->n_native_bufs; i++) {
        if (!g2_rt_commit_native_buf_needed(cap, i)) continue;
        if (seen == idx) {
            if (native_buf) *native_buf = cap->native_bufs[i].nb;
            if (va) *va = cap->native_bufs[i].va;
            if (size) *size = cap->native_bufs[i].size;
            return 0;
        }
        seen++;
    }
    return -1;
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
    /* Wave 18B (Item 272): include every per-draw snapshot texture (not only the last-bound encoder state).
     * Item 293: bound-but-undeclared texture slots (PS AIR !"air.arg_unused" arguments) are inert and are
     * excluded from sampled-surface usage / feedback-loop hazards. Unknown metadata keeps every slot live. */
    const uint32_t n_tex_src = (cap->draw_count > 0u) ? cap->draw_count : 1u;
    for (uint32_t di = 0u; di < n_tex_src; di++) {
        uint32_t tmask = (cap->draw_count > 0u) ? cap->draw_frag_tex_mask[di] : cap->frag_tex_mask;
        if (cap->draw_count > 0u)
            tmask &= g2_rt_draw_live_texture_mask(cap, di);
        for (uint32_t s = 0u; s < NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES; s++) {
            if ((tmask & (1u << s)) == 0u) continue;
            const nvmtl_g1_surface_desc *ts = (cap->draw_count > 0u) ? &cap->draw_frag_tex[di][s]
                                                                     : &cap->frag_tex[s];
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

/* Wave 14C fix #1: size and eligibility of an isolated shadow-diff color0 BO. The shadow BO must
 * cover every byte the native pass writes (pitch * height). MSAA / resolve targets are refused:
 * the G2 shadow-diff path only models a 1x linear color0, and a 4x MSAA shadow BO sized for one
 * plane would leave the remaining sample-plane VAs unmapped in VMID B (GPUVM fault -> ring hang). */
int nvmtl_g2_runtime_capture_color0_shadow_span(const nvmtl_g2_runtime_capture *cap,
                                                uint64_t *span_out)
{
    if (!cap || !span_out || !cap->has_color[0]) return -1;
    const nvmtl_g2_runtime_color_attachment *ca = &cap->color[0];
    if (ca->sample_count != 1u) return -1;
    if (ca->has_resolve ||
        ca->store_action == NVMTL_G2_MTL_STORE_MULTISAMPLE_RESOLVE ||
        ca->store_action == NVMTL_G2_MTL_STORE_STORE_AND_MULTISAMPLE_RESOLVE)
        return -1;
    if (ca->gpu_va == 0ull || ca->pitch_bytes == 0u || ca->height == 0u) return -1;
    if ((uint64_t)ca->pitch_bytes > UINT64_MAX / (uint64_t)ca->height) return -1;
    const uint64_t span = (uint64_t)ca->pitch_bytes * (uint64_t)ca->height;
    if (span == 0ull) return -1;
    *span_out = span;
    return 0;
}

int nvmtl_g2_runtime_capture_override_color0_va(nvmtl_g2_runtime_capture *cap,
                                                uint64_t shadow_gpu_va,
                                                uint64_t shadow_bytes)
{
    if (!cap || !cap->has_color[0]) return -1;
    if (shadow_gpu_va == 0ull || (shadow_gpu_va & 255ull) != 0ull) return -1;
    /* Never bypass fail-closed checks: only redirect an already valid VMID-B target, and only a
     * 1x non-resolve color0 whose backing span fits inside the shadow BO (matches G1's
     * shadow_bytes >= alloc_bytes contract). */
    uint64_t need = 0ull;
    if (nvmtl_g2_runtime_capture_color0_shadow_span(cap, &need) != 0) return -1;
    if (shadow_bytes < need) return -1;
    cap->color[0].gpu_va = shadow_gpu_va;
    cap->shadow_diff_override = 1;
    return 0;
}

int nvmtl_g2_runtime_capture_shadow_diff_active(const nvmtl_g2_runtime_capture *cap)
{
    return (cap && cap->shadow_diff_override) ? 1 : 0;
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
            /* Wave 18B integration (Item 272): match the emitter's effective per-draw Set-0 table VA
             * (Track A's ps_desc_table_va override, 0 = inherit pass->set0_table_va). */
            uint64_t ps_tbl_va = pass->set0_table_va;
#ifdef NVMTL_G2_DRAW_HAS_PS_DESC_TABLE
            if (d->ps_desc_table_va != 0ull) ps_tbl_va = d->ps_desc_table_va;
#endif
            de->ps_ud[off] = (uint32_t)(ps_tbl_va & 0xFFFFFFFFull);
            de->ps_ud[off + 1u] = (uint32_t)(ps_tbl_va >> 32);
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

    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_02881C_PA_CL_VS_OUT_CNTL, d->vs.pa_cl_vs_out_cntl);
    /* Wave 17B (Item 269): point-sprite ctx regs + compiled PA_CL_VS_OUT_CNTL (USE_VTX_POINT_SIZE). */
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_0286D4_SPI_INTERP_CONTROL_0,
                        NVMTL_G2_SPI_INTERP_CONTROL_0_POINT_SPRITE);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028A00_PA_SU_POINT_SIZE, NVMTL_G2_PA_SU_POINT_SIZE_DEFAULT);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028A04_PA_SU_POINT_MINMAX, NVMTL_G2_PA_SU_POINT_MINMAX_DEFAULT);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028B90_VGT_GS_INSTANCE_CNT, NVMTL_S_028B90_CNT(1u));
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028A84_VGT_PRIMITIVEID_EN, 0u);
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028708_SPI_SHADER_IDX_FORMAT,
                        NVMTL_S_028708_IDX0_EXPORT_FORMAT(NVMTL_V_028708_SPI_SHADER_1COMP));
    /* Wave 18A (Item 270): carry the compiled VS SPI_SHADER_POS_FORMAT (POS0=4COMP | POS1=4COMP when
     * the VS exports [[point_size]]); legacy descriptors that omit it keep POS0=4COMP. */
    const uint32_t vs_pos_fmt = d->vs.spi_shader_pos_format
        ? d->vs.spi_shader_pos_format : NVMTL_G2_SPI_SHADER_POS_FORMAT_DEFAULT;
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_02870C_SPI_SHADER_POS_FORMAT, vs_pos_fmt);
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
    const uint32_t outprim = (d->prim_type == NVMTL_G2_PRIM_POINTLIST)
                                 ? NVMTL_G2_V_030998_POINTLIST
                                 : ((d->prim_type == NVMTL_G2_PRIM_LINELIST ||
                                     d->prim_type == NVMTL_G2_PRIM_LINESTRIP)
                                        ? NVMTL_G2_V_030998_LINESTRIP
                                        : NVMTL_G2_V_030998_TRISTRIP);
    rc |= g2_rt_tbl_add(t, 2u, NVMTL_R_030998_VGT_GS_OUT_PRIM_TYPE,
                        NVMTL_S_030998_OUTPRIM_TYPE(outprim));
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
        /* Wave 14C fix #1: G2 runtime is 1x-only (NUM_FRAGMENTS=0). */
        const uint32_t cb_attrib = NVMTL_S_028C74_NUM_FRAGMENTS_GFX11(0u) |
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
    const uint32_t pass_sample_log2 = 0u; /* Wave 14C fix #1: 1x only */
    if (!depth_active) {
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028000_DB_RENDER_CONTROL, 0u);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_02800C_DB_RENDER_OVERRIDE, 0u);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028040_DB_Z_INFO, 0u);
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
    /* Wave 13 W13-NM1: 1x RADV parity: ALTERNATE_RBS_PER_TILE | VPORT_SCISSOR_ENABLE (0x22).
     * Wave 14C fix #1: G2 is 1x-only; 4x MSAA state is never emitted or accepted. */
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028A48_PA_SC_MODE_CNTL_0, NVMTL_EXT_PA_SC_MODE_CNTL_0_1X);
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
                st.has_blend_state[i] = pass->color_targets[i].has_blend_state;
                if (st.has_blend_state[i]) st.blend_state[i] = pass->color_targets[i].blend_state;
            }
        }
        if (pass->has_blend_color) {
            st.has_blend_color = 1;
            memcpy(st.blend_color, pass->blend_color, sizeof st.blend_color);
        }
    }
    if (!st.has_blend_color && pass->has_blend_color) {
        st.has_blend_color = 1;
        memcpy(st.blend_color, pass->blend_color, sizeof st.blend_color);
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
    /* Metal clip space is +Y up; the viewport Y axis runs downward from viewport.y (Metal's originY is the top
     * edge). Negative YSCALE mirrors the RADV path's negative-height Vulkan viewport and keeps the winding/FACE
     * semantics consistent with Metal. */
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028444_PA_CL_VPORT_YSCALE, g2_rt_f32_to_u32(-half_h));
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
    const uint32_t sc_ptype = st.raster.line_fill ? NVMTL_G2_V_028814_X_DRAW_LINES
                                                  : NVMTL_G2_V_028814_X_DRAW_TRIANGLES;
    const uint32_t sc_mode = NVMTL_G2_S_028814_CULL_FRONT((st.raster.cull_mode == NVMTL_G2_CULL_FRONT) ? 1u : 0u) |
                             NVMTL_G2_S_028814_CULL_BACK((st.raster.cull_mode == NVMTL_G2_CULL_BACK) ? 1u : 0u) |
                             NVMTL_G2_S_028814_FACE((uint32_t)st.raster.front_face) |
                             NVMTL_G2_S_028814_POLY_MODE(st.raster.line_fill ? NVMTL_G2_V_028814_X_DUAL_MODE
                                                                            : NVMTL_G2_V_028814_X_DISABLE_POLY_MODE) |
                             NVMTL_G2_S_028814_POLYMODE_FRONT_PTYPE(sc_ptype) |
                             NVMTL_G2_S_028814_POLYMODE_BACK_PTYPE(sc_ptype) |
                             NVMTL_G2_S_028814_PROVOKING_VTX_LAST(st.raster.provoking_vtx_last ? 1u : 0u) |
                             NVMTL_G2_S_028814_KEEP_TOGETHER_ENABLE(st.raster.line_fill ? 1u : 0u);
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
            if (st.has_blend_state[i]) {
                if (nvmtl_g2_encode_blend_state(&st.blend_state[i], &cb_blend[i], &sx_opt[i]) != NVMTL_G2_OK)
                    return -1;
            } else {
                g2_rt_encode_blend(st.blend[i], &cb_blend[i], &sx_opt[i]);
            }
        } else {
            g2_rt_encode_blend(NVMTL_G2_BLEND_OPAQUE, &cb_blend[i], &sx_opt[i]);
        }
    }
    rc |= g2_rt_tbl_add(t, 0u, NVMTL_R_028238_CB_TARGET_MASK, cb_target_mask);
    for (uint32_t i = 0u; i < 4u; i++) {
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_CB_BLEND_CONTROL(i), cb_blend[i]);
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_SX_MRT_BLEND_OPT(i), sx_opt[i]);
    }
    if (st.has_blend_color) {
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_028414_CB_BLEND_RED, g2_rt_f32_to_u32(st.blend_color[0]));
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_028418_CB_BLEND_GREEN, g2_rt_f32_to_u32(st.blend_color[1]));
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_02841C_CB_BLEND_BLUE, g2_rt_f32_to_u32(st.blend_color[2]));
        rc |= g2_rt_tbl_add(t, 0u, NVMTL_G2_R_028420_CB_BLEND_ALPHA, g2_rt_f32_to_u32(st.blend_color[3]));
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
        if (ps->n_textures < 1u || ps->n_textures > NVMTL_G2_MAX_FRAG_TEXTURES ||
            ps->n_samplers > NVMTL_G2_MAX_FRAG_SAMPLERS ||
            ps->n_textures + ps->n_samplers > NVMTL_G2_RUNTIME_MAX_FRAG_SLOTS ||
            pass->n_frag_textures != ps->n_textures ||
            pass->n_frag_samplers > ps->n_samplers ||
            ps->user_sgprs < 2u * ps->n_buffers + 2u) {
            if (err) *err = g2_rt_inv_errf(
                "G2 textured PS requires bound textures == compiled textures, <= samplers, and Set-0 user SGPRs "
                "(n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u bound_tex=%u bound_samp=%u)",
                ps->n_textures, ps->n_samplers, ps->n_buffers, ps->num_inputs, ps->user_sgprs,
                pass->n_frag_textures, pass->n_frag_samplers);
            return -1;
        }
        if (!g2_rt_va_aligned(pass->set0_table_va, 64u) ||
            (uint32_t)(pass->set0_table_va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) {
            if (err) *err = g2_rt_inv_errf(
                "G2 textured PS requires a valid 64B-aligned Set-0 table BDA (n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
                ps->n_textures, ps->n_samplers, ps->n_buffers, ps->num_inputs, ps->user_sgprs);
            return -1;
        }
    } else if (ps->n_textures != 0u || ps->n_samplers != 0u) {
        if (err) *err = g2_rt_inv_errf(
            "G2 PS binds textures/samplers without has_textures (n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
            ps->n_textures, ps->n_samplers, ps->n_buffers, ps->num_inputs, ps->user_sgprs);
        return -1;
    }
    if ((ps->has_textures != 0u) != (d->ps_uses_textures != 0u)) {
        if (err) *err = g2_rt_inv_errf(
            "G2 per-draw PS texture flag disagrees with compiled metadata (n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
            ps->n_textures, ps->n_samplers, ps->n_buffers, ps->num_inputs, ps->user_sgprs);
        return -1;
    }
    if (vs->n_buffers > NVMTL_G2_MAX_BUFFER_SLOTS || ps->n_buffers > NVMTL_G2_MAX_BUFFER_SLOTS ||
        vs->user_sgprs == 1u || ps->user_sgprs == 1u) {
        if (err) *err = g2_rt_inv_errf(
            "G2 supports at most 8 buffer BDAs and never exactly 1 user SGPR (ps: n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
            ps->n_textures, ps->n_samplers, ps->n_buffers, ps->num_inputs, ps->user_sgprs);
        return -1;
    }
    if (vs->n_scalars != 0u || ps->n_scalars != 0u ||
        vs->arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT || ps->arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT) {
        if (err) *err = g2_rt_inv_errf(
            "G2 requires direct argument layout with zero scalar arguments (ps: n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
            ps->n_textures, ps->n_samplers, ps->n_buffers, ps->num_inputs, ps->user_sgprs);
        return -1;
    }
    if (vs->vs_param_exports > 0u && (vs->user_sgprs < 2u * vs->n_buffers + 4u ||
                                      (vs->n_buffers == 0u && vs->num_inputs == 0u))) {
        if (err) *err = g2_rt_inv_errf(
            "VS attr-ring export requires buffer BDAs + 4 attr-ring user SGPRs (vs: n_buf=%u n_inputs=%u user_sgprs=%u; ps: n_tex=%u n_samp=%u)",
            vs->n_buffers, vs->num_inputs, vs->user_sgprs, ps->n_textures, ps->n_samplers);
        return -1;
    }
    if (!nvmtl_gfx11_spi_baryc_valid(ps->spi_baryc_cntl, ps->spi_ps_input_ena)) {
        if (err) *err = g2_rt_inv_errf(
            "PS SPI_BARYC_CNTL=0x%08x SPI_PS_INPUT_ENA=0x%08x invalid (allowed 0x00020000, or 0x00000000 with POS_FLOAT_ENA; "
            "n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
            ps->spi_baryc_cntl, ps->spi_ps_input_ena, ps->n_textures, ps->n_samplers,
            ps->n_buffers, ps->num_inputs, ps->user_sgprs);
        return -1;
    }
    if (vs->wave_size != 32u || ps->wave_size != 32u) {
        if (err) *err = g2_rt_inv_errf(
            "G2 requires Wave32 VS/PS (vs=%u ps=%u; n_tex=%u n_samp=%u n_buf=%u n_inputs=%u user_sgprs=%u)",
            vs->wave_size, ps->wave_size, ps->n_textures, ps->n_samplers, ps->n_buffers,
            ps->num_inputs, ps->user_sgprs);
        return -1;
    }
    const uint32_t vs_pos_fmt = vs->spi_shader_pos_format;
    const uint32_t d_vs_pos_fmt = d->vs.spi_shader_pos_format
        ? d->vs.spi_shader_pos_format : NVMTL_G2_SPI_SHADER_POS_FORMAT_DEFAULT;
    if (vs->rsrc1 != d->vs.rsrc1 || vs->rsrc2 != d->vs.rsrc2 ||
        vs->rsrc3 != d->vs.rsrc3 || vs->rsrc4 != d->vs.rsrc4 ||
        vs->wave_size != d->vs.wave_size || vs->user_sgprs != d->vs.user_sgpr_count ||
        vs->vs_param_exports != d->vs.vs_param_exports ||
        vs->pa_cl_vs_out_cntl != d->vs.pa_cl_vs_out_cntl ||
        vs_pos_fmt != d_vs_pos_fmt) {
        if (err) *err = "VS descriptor disagrees with compiled metadata";
        return -1;
    }
    /* Wave 18A (Item 270): SPI_SHADER_POS_FORMAT must export POS0; USE_VTX_POINT_SIZE makes the PA read
     * the point size from the POS1 export slot, so a disabled POS1 would rasterise a zero-size point. */
    if ((d_vs_pos_fmt & NVMTL_S_02870C_POS0_EXPORT_FORMAT(0xFu)) == 0u) {
        if (err) *err = "G2 SPI_SHADER_POS_FORMAT requires a non-zero POS0 export";
        return -1;
    }
    if ((d->vs.pa_cl_vs_out_cntl & NVMTL_G2_S_02881C_USE_VTX_POINT_SIZE(1u)) != 0u &&
        (d_vs_pos_fmt & NVMTL_G2_S_02870C_POS1_EXPORT_FORMAT(0xFu)) == 0u) {
        if (err) *err = "G2 PA_CL_VS_OUT_CNTL.USE_VTX_POINT_SIZE requires SPI_SHADER_POS_FORMAT POS1 export";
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
    /* MRT parity (Wave 16 W16-NM2: generalised 1..4 targets). Single-RT keeps the legacy low-nibble rule;
     * 2..4 RT passes require the compiled FP16_ABGR per-MRT col_format (0x44/0x444/0x4444) and the matching
     * full CB_SHADER_MASK (0xFF/0xFFF/0xFFFF), matching the AIR->NIR Graphics ABI v2 front end. */
    if (pass->color_target_count == 1u) {
        if ((ps->spi_shader_col_format & ~0xFu) != 0u || (ps->spi_shader_col_format & 0xFu) == 0u ||
            (ps->cb_shader_mask & ~0xFu) != 0u || (ps->cb_shader_mask & 0xFu) == 0u) {
            if (err) *err = "single-RT PS col_format/cb_mask must be a non-zero low nibble only";
            return -1;
        }
    } else if (pass->color_target_count >= 2u && pass->color_target_count <= NVMTL_G2_MAX_COLOR_TARGETS) {
        uint32_t exp_col = 0u, exp_mask = 0u;
        for (uint32_t i = 0u; i < pass->color_target_count; i++) {
            exp_col |= (4u << (i * 4u));
            exp_mask |= (0xFu << (i * 4u));
        }
        if (ps->spi_shader_col_format != exp_col || ps->cb_shader_mask != exp_mask) {
            if (err) *err = "2..4-RT PS requires per-MRT SPI_SHADER_COL_FORMAT=4 and full CB_SHADER_MASK";
            return -1;
        }
    } else {
        if (err) *err = "G2 runtime supports 1..4 color targets";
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
        if (err) *err = "G2 runtime requires 1..4 color targets";
        return -1;
    }
    if (pass->sample_count != 0u && pass->sample_count != 1u) {
        if (err) *err = "G2 runtime supports only 1x (MSAA fails closed to RADV)";
        return -1;
    }
    for (uint32_t i = 0; i < pass->color_target_count; i++) {
        const nvmtl_g2_color_target_t *rt = &pass->color_targets[i];
        if (rt->sample_count != 0u && rt->sample_count != pass->sample_count) {
            if (err) *err = "G2 color target sample_count disagrees with pass sample_count";
            return -1;
        }
        if (rt->has_resolve) {
            if (err) *err = "G2 resolve target unsupported (GFX11 tiled MSAA required)";
            return -1;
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

/* Item 284: Private G2 bound-slice validation for VS/PS (and indexed IBO) slots.
 * Enforces the 16-byte Private G2 mirror alignment contract on the base VA and on every
 * bound VA (base + offset), canonical 48-bit VAs, non-overflowing declared-size/offset
 * arithmetic, and the declared span remaining inside one canonical range before the
 * mirror policy checks base/len/capacity consistency and coherency. Every refusal latches
 * the mirror's sticky DESYNC via nvmtl_g2_pmirror_latch() and has no copy/fence/ref side
 * effect (nvmtl_g2_pmirror_prepare_native_read() validates before any refresh). */
/* Item 287: Managed G2 bound-slice validation. Mirrors the Item 284 Private contract: 16-byte
 * base/bound VA alignment, canonical 48-bit VAs, non-overflowing declared-size/offset arithmetic
 * and declared span containment inside one canonical range, then managed-mirror consistency. */
static nvmtl_g2_mmirror_status g2_rt_managed_slice_validate(nvmtl_g2_mmirror *m,
                                                             uint64_t va_b,
                                                             uint64_t declared_size,
                                                             uint64_t offset)
{
    if (!m) return NVMTL_G2_MMIRROR_ERR_ARG;
    if (m->sticky_desync || m->state == (uint8_t)NVMTL_G2_MMIRROR_STATE_DESYNC)
        return NVMTL_G2_MMIRROR_ERR_DESYNC;
    const uint64_t align_mask = (uint64_t)NVMTL_G2_MMIRROR_VA_ALIGN - 1ull;
    if (m->b_va == 0ull || (m->b_va & align_mask) != 0ull ||
        va_b == 0ull || (va_b & align_mask) != 0ull ||
        (offset & align_mask) != 0ull)
        return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_VA_ALIGN16);
    if (!g2_rt_canonical_va(m->b_va) || !g2_rt_canonical_va(va_b))
        return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_VA_NONCANONICAL);
    if (declared_size == 0ull)
        return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_SIZE_MISMATCH);
    if (offset >= declared_size)
        return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_BOUNDS);
    const uint64_t span = declared_size - offset;
    if (va_b > UINT64_MAX - span)
        return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_BOUNDS);
    const uint64_t last = va_b + (span - 1ull);
    if (!g2_rt_canonical_va(last) || ((last >> 47) != (va_b >> 47)))
        return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_BOUNDS);
    return nvmtl_g2_mmirror_validate_binding(m, va_b, declared_size, offset);
}

static nvmtl_g2_pmirror_status g2_rt_private_slice_validate(nvmtl_g2_pmirror *m,
                                                             uint64_t va_b,
                                                             uint64_t declared_size,
                                                             uint64_t offset)
{
    if (!m) return NVMTL_G2_PMIRROR_ERR_ARG;
    if (m->sticky_desync || m->state == (uint8_t)NVMTL_G2_PMIRROR_STATE_DESYNC)
        return NVMTL_G2_PMIRROR_ERR_DESYNC;
    const uint64_t align_mask = (uint64_t)NVMTL_G2_PMIRROR_VA_ALIGN - 1ull;
    if (m->b_va == 0ull || (m->b_va & align_mask) != 0ull ||
        va_b == 0ull || (va_b & align_mask) != 0ull ||
        (offset & align_mask) != 0ull)
        return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_VA_ALIGN16);
    if (!g2_rt_canonical_va(m->b_va) || !g2_rt_canonical_va(va_b))
        return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_VA_NONCANONICAL);
    if (declared_size == 0ull)
        return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_SIZE_MISMATCH);
    if (offset >= declared_size)
        return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_BOUNDS);
    const uint64_t span = declared_size - offset;
    if (va_b > UINT64_MAX - span)
        return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_BOUNDS);
    const uint64_t last = va_b + (span - 1ull);
    if (!g2_rt_canonical_va(last) || ((last >> 47) != (va_b >> 47)))
        return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_BOUNDS);
    return nvmtl_g2_pmirror_validate_binding(m, va_b, declared_size, offset);
}

/* Item 275: validate one bound native buffer slice. Non-private buffers keep the existing
 * fail-closed check. A MTLStorageModePrivate slot is G2-admissible ONLY with a G2 private
 * mirror (A-authoritative, read-only B; never a compute-P3-only backing): 16-byte/canonical/
 * non-overflowing VA, declared-size/bounds and sticky-coherency validation is enforced by
 * g2_rt_private_slice_validate(), which delegates mirror consistency to
 * nvmtl_g2_pmirror_validate_binding() and latches DESYNC on every refusal. */
static int g2_rt_slot_native_backing_ok(const g2_rt_buf_slot *s, const char *stage,
                                        uint32_t metal_slot, const char **err)
{
    if (err) *err = stage;
    if (s && s->is_managed) {
        if (!s->managed_mirror) {
            (void)snprintf(g2_rt_tls_err_buf, sizeof g2_rt_tls_err_buf,
                           "%s buffer binding lacks valid aligned native VMID B backing "
                           "(managed slot=%u; G2 managed snapshot mirror absent)", stage, metal_slot);
            g2_rt_tls_err_buf[sizeof g2_rt_tls_err_buf - 1u] = '\0';
            if (err) *err = g2_rt_tls_err_buf;
            return 0;
        }
        if (!s->native_buf) {
            (void)snprintf(g2_rt_tls_err_buf, sizeof g2_rt_tls_err_buf,
                           "%s buffer binding lacks valid aligned native VMID B backing", stage);
            g2_rt_tls_err_buf[sizeof g2_rt_tls_err_buf - 1u] = '\0';
            if (err) *err = g2_rt_tls_err_buf;
            return 0;
        }
        const nvmtl_g2_mmirror_status mst = g2_rt_managed_slice_validate(
            (nvmtl_g2_mmirror *)s->managed_mirror, s->va_b, s->size, s->offset);
        if (mst != NVMTL_G2_MMIRROR_OK) {
            (void)snprintf(g2_rt_tls_err_buf, sizeof g2_rt_tls_err_buf,
                           "%s managed buffer mirror refused: %s (slot=%u offset=%llu size=%llu)",
                           stage, nvmtl_g2_mmirror_status_name(mst), metal_slot,
                           (unsigned long long)s->offset, (unsigned long long)s->size);
            g2_rt_tls_err_buf[sizeof g2_rt_tls_err_buf - 1u] = '\0';
            if (err) *err = g2_rt_tls_err_buf;
            return 0;
        }
        return 1;
    }
    if (!s || !s->native_buf) {
        (void)snprintf(g2_rt_tls_err_buf, sizeof g2_rt_tls_err_buf,
                       "%s buffer binding lacks valid aligned native VMID B backing", stage);
        g2_rt_tls_err_buf[sizeof g2_rt_tls_err_buf - 1u] = '\0';
        if (err) *err = g2_rt_tls_err_buf;
        return 0;
    }
    if (s->is_private) {
        if (!s->private_mirror) {
            (void)snprintf(g2_rt_tls_err_buf, sizeof g2_rt_tls_err_buf,
                           "%s buffer binding lacks valid aligned native VMID B backing "
                           "(private slot=%u; G2 private mirror absent)", stage, metal_slot);
            g2_rt_tls_err_buf[sizeof g2_rt_tls_err_buf - 1u] = '\0';
            if (err) *err = g2_rt_tls_err_buf;
            return 0;
        }
        const nvmtl_g2_pmirror_status pst = g2_rt_private_slice_validate(
            (nvmtl_g2_pmirror *)s->private_mirror, s->va_b, s->size, s->offset);
        if (pst != NVMTL_G2_PMIRROR_OK) {
            (void)snprintf(g2_rt_tls_err_buf, sizeof g2_rt_tls_err_buf,
                           "%s private buffer mirror refused: %s (slot=%u offset=%llu size=%llu)",
                           stage, nvmtl_g2_pmirror_status_name(pst), metal_slot,
                           (unsigned long long)s->offset, (unsigned long long)s->size);
            g2_rt_tls_err_buf[sizeof g2_rt_tls_err_buf - 1u] = '\0';
            if (err) *err = g2_rt_tls_err_buf;
            return 0;
        }
        return 1;
    }
    if (!g2_rt_va_aligned(s->va_b, 4u) || s->size == 0ull || s->offset >= s->size) {
        (void)snprintf(g2_rt_tls_err_buf, sizeof g2_rt_tls_err_buf,
                       "%s buffer binding lacks valid aligned native VMID B backing", stage);
        g2_rt_tls_err_buf[sizeof g2_rt_tls_err_buf - 1u] = '\0';
        if (err) *err = g2_rt_tls_err_buf;
        return 0;
    }
    return 1;
}

static _Thread_local int g2_rt_suppress_telemetry = 0;
static _Thread_local uint64_t g2_rt_last_fail_mask = NVMTL_G2_FB_NONE;

static int g2_rt_fail(uint64_t mask, const char *why)
{
    g2_rt_tls_err = why;
    g2_rt_last_fail_mask = mask ? mask : NVMTL_G2_FB_UNSUPPORTED_STATE;
    if (!g2_rt_suppress_telemetry) {
        nvmtl_g2_runtime_note_attempt_fallback(g2_rt_last_fail_mask);
    }
    /* Wave 18B (Item 272): pass-level refusal diagnostics are emitted under NVMTL_RENDER_G2_LOG=1 even
     * when telemetry is suppressed (multipass sub-encodes), without double-counting fallback telemetry. */
    if (!g2_rt_suppress_telemetry || nvmtl_g2_runtime_log_enabled()) {
        g2_rt_emit_refusal_log(g2_rt_last_fail_mask, why);
    }
    return -1;
}

uint32_t nvmtl_g2_runtime_last_fail_mask(const nvmtl_g2_runtime_capture *cap)
{
    if (cap && cap->last_fail_mask != 0u) return cap->last_fail_mask;
    return (uint32_t)g2_rt_last_fail_mask;
}

void nvmtl_g2_runtime_reset_last_fail_mask(void)
{
    g2_rt_last_fail_mask = NVMTL_G2_FB_NONE;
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
        mips != 1u || dep != 1u)
        return 0;
    const int is_2d = (mtl_tex_type == NVMTL_G2_MTL_TEX_TYPE_2D);
    const int is_2d_array = (mtl_tex_type == NVMTL_G2_MTL_TEX_TYPE_2D_ARRAY);
    /* 1D / cube / 3D / MSAA types stay fail-closed; a non-array type must have exactly 1 layer. */
    if (!is_2d && !is_2d_array) return 0;
    if (is_2d && layers != 1u) return 0;

    /* Depth/stencil attachments: strictly 1x D32F and split D32F_S8 (1x Z + S8 planes) with GFX11
     * DB SW_MODE=24 (SW_64KB_Z_X) and 64 KiB alignment. Depth16Unorm 1x is supported; 4x MSAA
     * depth/color is refused (Wave 14C fix #1: GFX11 MSAA requires tiled addrlib surface geometry,
     * which the linear G2 path cannot model; 4x MSAA fails closed to RADV). */
    if (mtl_pixel_format == NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT) {
        if (!(mtl_tex_type == NVMTL_G2_MTL_TEX_TYPE_2D && sc == 1u))
            return 0;
        const uint64_t tw = g2_rt_align_up_u64((uint64_t)width, 128ull);
        const uint64_t th = g2_rt_align_up_u64((uint64_t)height, 128ull);
        if (tw == 0ull || th == 0ull || tw > UINT64_MAX / th) return 0;
        const uint64_t px = tw * th;
        if (px > UINT64_MAX / 4ull) return 0;
        const uint64_t z_bytes = g2_rt_align_up_u64(px * 4ull, (uint64_t)NVMTL_G2_DEPTH_BASE_ALIGN);
        if (z_bytes == 0ull || z_bytes > NVMTL_G2_SURFACE_BACKING_MAX_BYTES) return 0;
        out->eligible = 1;
        out->is_depth = 1;
        out->has_stencil = 0;
        out->align_bytes = NVMTL_G2_DEPTH_BASE_ALIGN;
        out->sw_mode = NVMTL_G2_ADDR_SW_64KB_Z_X;
        out->pitch_bytes = 0u;
        out->primary_bytes = z_bytes;
        out->secondary_bytes = 0ull;
        out->array_length = layers;
        out->slice_stride_bytes = 0u;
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
        out->array_length = layers;
        out->slice_stride_bytes = 0u;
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
        out->array_length = layers;
        out->slice_stride_bytes = 0u;
        return 1;
    }

    /* Wave 14C fix #1: 4x MSAA color backing is refused. GFX11 MSAA color is FMASK-free tiled
     * (SW_64KB_R_X etc.) and sampled via SQ_RSRC_IMG_2D_MSAA; a linear sample-plane layout is
     * not a valid GFX11 MSAA surface, so the whole 4x path fails closed to RADV. */
    if (sc != 1u) return 0;

    /* Wave 16 W16-NM2 interface I-2: 1x linear color surface backing plan. Supported color formats are
     * SW_LINEAR 256B-pitched VMID-B planes (align_bytes=256, sw_mode=0). 4x MSAA stays refused above.
     * Wave 17 integration (Item 269): linear 2D-array color textures (MTLTextureType2DArray, 1-mip, 1-sample,
     * 2..NVMTL_G2_SURFACE_MAX_ARRAY_LAYERS layers) get slice_stride = pitch * height (256B aligned) and
     * primary_bytes = slice_stride * layers, capped at NVMTL_G2_SURFACE_BACKING_MAX_BYTES. */
    if (is_2d_array && (layers < 2u || layers > NVMTL_G2_SURFACE_MAX_ARRAY_LAYERS)) return 0;
    const nvmtl_g2_color_format_t cf = g2_rt_map_color_format(mtl_pixel_format);
    if (cf != NVMTL_G2_COLOR_FMT_NONE) {
        const uint32_t bpp = nvmtl_g2_color_format_bpp(cf);
        if (bpp == 0u) return 0;
        const uint64_t tight = (uint64_t)width * (uint64_t)bpp;
        const uint64_t pitch = g2_rt_align_up_u64(tight, (uint64_t)NVMTL_GFX11_RT_PITCH_ALIGN);
        if (pitch == 0ull || pitch > (uint64_t)UINT32_MAX) return 0;
        const uint64_t pitch_px = pitch / (uint64_t)bpp;
        if (pitch_px == 0ull || pitch_px > (uint64_t)NVMTL_GFX11_RT_MAX_DIM) return 0;
        if (pitch > UINT64_MAX / (uint64_t)height) return 0;
        const uint64_t slice_stride = pitch * (uint64_t)height;
        if (slice_stride == 0ull || slice_stride > NVMTL_G2_SURFACE_BACKING_MAX_BYTES ||
            slice_stride > (uint64_t)UINT32_MAX)
            return 0;
        if (slice_stride > UINT64_MAX / (uint64_t)layers) return 0;
        const uint64_t bytes = slice_stride * (uint64_t)layers;
        if (bytes == 0ull || bytes > NVMTL_G2_SURFACE_BACKING_MAX_BYTES) return 0;
        out->eligible = 1;
        out->is_depth = 0;
        out->has_stencil = 0;
        out->align_bytes = NVMTL_GFX11_RT_BASE_ALIGN; /* 256 */
        out->sw_mode = NVMTL_G2_ADDR_SW_LINEAR;       /* 0 */
        out->pitch_bytes = (uint32_t)pitch;
        out->primary_bytes = bytes;
        out->secondary_bytes = 0ull;
        out->array_length = layers;
        out->slice_stride_bytes = is_2d_array ? (uint32_t)slice_stride : 0u;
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
    case NVMTL_G2_MTL_PRIM_LINE_STRIP: *out = NVMTL_G2_PRIM_LINESTRIP; return 0;
    case NVMTL_G2_MTL_PRIM_TRIANGLE: *out = NVMTL_G2_PRIM_TRILIST; return 0;
    case NVMTL_G2_MTL_PRIM_TRIANGLE_STRIP: *out = NVMTL_G2_PRIM_TRISTRIP; return 0;
    default: return -1;
    }
}

/* Map a Metal pipeline color-attachment blend descriptor to the full G2 blend state.
 * Dual-source factors (Source1* 15..18) and out-of-range ops/factors fail closed (-1). */
static int g2_rt_map_blend_state(const nvmtl_g2_runtime_pipeline *pd, uint32_t idx,
                                 nvmtl_g2_blend_state_t *out)
{
    if (!pd || !out || idx >= NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS) return -1;
    memset(out, 0, sizeof *out);
    if (pd->color_blending_enabled[idx] == 0u) {
        out->enabled = 0;
        return 0;
    }
    out->enabled = 1;
    out->src_rgb = pd->color_src_rgb[idx];
    out->dst_rgb = pd->color_dst_rgb[idx];
    out->rgb_op = pd->color_rgb_op[idx];
    out->src_alpha = pd->color_src_alpha[idx];
    out->dst_alpha = pd->color_dst_alpha[idx];
    out->alpha_op = pd->color_alpha_op[idx];
    uint32_t cb = 0u, sx = 0u;
    if (nvmtl_g2_encode_blend_state(out, &cb, &sx) != NVMTL_G2_OK) return -1;
    return 0;
}

static int g2_rt_map_blend(const nvmtl_g2_runtime_pipeline *pd, uint32_t idx,
                           nvmtl_g2_blend_mode_t *out)
{
    nvmtl_g2_blend_state_t bs;
    if (g2_rt_map_blend_state(pd, idx, &bs) != 0) return -1;
    if (!bs.enabled) { *out = NVMTL_G2_BLEND_OPAQUE; return 0; }
    const int add = bs.rgb_op == NVMTL_G2_MTL_BLEND_OP_ADD && bs.alpha_op == NVMTL_G2_MTL_BLEND_OP_ADD;
    if (add && bs.src_rgb == NVMTL_G2_MTL_BLEND_ONE && bs.dst_rgb == NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA &&
        bs.src_alpha == NVMTL_G2_MTL_BLEND_ONE && bs.dst_alpha == NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA) {
        *out = NVMTL_G2_BLEND_PREMUL_SRCOVER;
        return 0;
    }
    if (add && bs.src_rgb == NVMTL_G2_MTL_BLEND_SOURCE_ALPHA && bs.dst_rgb == NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA &&
        bs.src_alpha == NVMTL_G2_MTL_BLEND_ONE && bs.dst_alpha == NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA) {
        *out = NVMTL_G2_BLEND_SRC_ALPHA_OVER;
        return 0;
    }
    if (add && bs.src_rgb == NVMTL_G2_MTL_BLEND_ONE && bs.dst_rgb == NVMTL_G2_MTL_BLEND_ONE &&
        bs.src_alpha == NVMTL_G2_MTL_BLEND_ONE && bs.dst_alpha == NVMTL_G2_MTL_BLEND_ONE) {
        *out = NVMTL_G2_BLEND_ADDITIVE;
        return 0;
    }
    /* Full state carries the exact equation; legacy enum is advisory only. */
    *out = NVMTL_G2_BLEND_OPAQUE;
    return 0;
}

/* Item 315 stage 3C: emitter/classifier reject-mask domain. nvmtl_g2_classify_pass() and the G2 emitter
 * return nvmtl_g2_reject_bit_t bits 0..20. The stage 3A pipeline shape has a distinct domain (bits 0..24,
 * with context-resolved MSAA and extra stage 3A bits) and MUST be mapped through
 * nvmtl_g2_shape_reject_to_fb() with explicit legacy resolve/MSAA context. Bits 0..20 are the only domain
 * shared between the two; the legacy emitter mapping is kept for the classifier/emitter only and never
 * receives a shape reject mask. */
#define G2_RT_EMITTER_REJECT_MASK \
    ((1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5) | (1u << 6) | \
     (1u << 7) | (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13) | \
     (1u << 14) | (1u << 15) | (1u << 16) | (1u << 17) | (1u << 18) | (1u << 19) | (1u << 20))

static uint64_t g2_rt_emitter_reject_bits_to_fb(uint32_t reject_mask)
{
    if ((reject_mask & ~G2_RT_EMITTER_REJECT_MASK) != 0u)
        return NVMTL_G2_FB_INVARIANT_REJECT; /* out-of-domain emitter bits fail closed */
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

/* Fill the explicit legacy resolve/MSAA context from the actual captured pass/pipeline state. */
static void g2_rt_fill_shape_fb_context(const nvmtl_g2_runtime_capture *cap,
                                        const nvmtl_g2_runtime_pipeline *pd,
                                        nvmtl_g2_shape_fb_context *ctx)
{
    if (!ctx) return;
    memset(ctx, 0, sizeof *ctx);
    ctx->known = NVMTL_G2_SHAPE_FB_CTX_REQUIRED;
    ctx->sample_count = pd ? pd->sample_count : 1u;
    uint32_t cres = 0u;
    if (cap) {
        for (uint32_t i = 0u; i < NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS; i++) {
            if (!cap->has_color[i]) continue;
            const nvmtl_g2_runtime_color_attachment *ca = &cap->color[i];
            if (ca->has_resolve ||
                ca->store_action == NVMTL_G2_MTL_STORE_MULTISAMPLE_RESOLVE ||
                ca->store_action == NVMTL_G2_MTL_STORE_STORE_AND_MULTISAMPLE_RESOLVE)
                cres |= (1u << i);
        }
        if (cap->has_depth && cap->depth.present) {
            const nvmtl_g2_runtime_depth_attachment *da = &cap->depth;
            if (da->has_resolve ||
                da->store_action == NVMTL_G2_MTL_STORE_MULTISAMPLE_RESOLVE ||
                da->store_action == NVMTL_G2_MTL_STORE_STORE_AND_MULTISAMPLE_RESOLVE ||
                da->stencil_store_action == NVMTL_G2_MTL_STORE_MULTISAMPLE_RESOLVE ||
                da->stencil_store_action == NVMTL_G2_MTL_STORE_STORE_AND_MULTISAMPLE_RESOLVE)
                ctx->depth_resolve_requested = 1u;
        }
    }
    ctx->color_resolve_mask = cres;
}

/* Fresh committed shape sanity check before construction/emission. */
static int g2_rt_committed_shape_usable(const nvmtl_g2_pipeline_shape *s, uint32_t n_att)
{
    if (!s) return 0;
    if (s->abi_version != NVMTL_G2_PIPELINE_SHAPE_ABI_VERSION ||
        s->struct_size != (uint32_t)sizeof *s)
        return 0;
    if (!s->eligible || s->reject_mask != NVMTL_G2_SHAPE_REJECT_NONE ||
        s->reason != NVMTL_G2_SHAPE_REASON_OK)
        return 0;
    if (s->sample_count != 1u || s->color_target_count != n_att ||
        s->color_target_count == 0u || s->color_target_count > NVMTL_G2_SHAPE_MAX_COLOR_TARGETS)
        return 0;
    if (s->active_mrt_mask != ((1u << s->color_target_count) - 1u))
        return 0;
    return 1;
}

/* Shape -> G2 state helpers. Actual pass/draw construction consumes these committed values. */
static void g2_rt_shape_blend_state(const nvmtl_g2_pipeline_shape_color *c,
                                    nvmtl_g2_blend_state_t *out)
{
    memset(out, 0, sizeof *out);
    if (!c) return;
    out->enabled = c->blend_enabled ? 1 : 0;
    if (!out->enabled) return;
    out->src_rgb = c->src_rgb;
    out->dst_rgb = c->dst_rgb;
    out->rgb_op = c->rgb_op;
    out->src_alpha = c->src_alpha;
    out->dst_alpha = c->dst_alpha;
    out->alpha_op = c->alpha_op;
}

static void g2_rt_shape_stencil_face(const nvmtl_g2_pipeline_shape_stencil_face *in,
                                     nvmtl_g2_stencil_face_t *out)
{
    out->compare_op = (nvmtl_g2_compare_op_t)in->compare_op;
    out->fail_op = (nvmtl_g2_stencil_op_t)in->fail_op;
    out->depth_fail_op = (nvmtl_g2_stencil_op_t)in->depth_fail_op;
    out->pass_op = (nvmtl_g2_stencil_op_t)in->pass_op;
    out->reference = (uint8_t)in->reference;
    out->read_mask = (uint8_t)in->read_mask;
    out->write_mask = (uint8_t)in->write_mask;
}

static void g2_rt_shape_depth_state(const nvmtl_g2_pipeline_shape_depth *sd,
                                    nvmtl_g2_depth_stencil_state_t *out)
{
    memset(out, 0, sizeof *out);
    if (!sd) return;
    out->depth_test_enable = (int)sd->depth_test_enable;
    out->depth_write_enable = (int)sd->depth_write_enable;
    out->depth_compare_op = (nvmtl_g2_compare_op_t)sd->depth_compare_op;
    out->stencil_test_enable = (int)sd->stencil_test_enable;
    out->backface_stencil_enable = (int)sd->backface_stencil_enable;
    out->depth_clamp_enable = (int)sd->depth_clamp_enable;
    g2_rt_shape_stencil_face(&sd->front, &out->front_stencil);
    g2_rt_shape_stencil_face(&sd->back, &out->back_stencil);
}

static void g2_rt_shape_raster_state(const nvmtl_g2_pipeline_shape *s, nvmtl_g2_raster_state_t *out)
{
    out->cull_mode = (nvmtl_g2_cull_mode_t)s->cull_mode;
    out->front_face = (nvmtl_g2_front_face_t)s->front_face;
    out->provoking_vtx_last = 0;
    out->line_fill = (int)s->line_fill;
}

/* Build + commit a fresh checked pipeline shape for one captured draw from the real producer structs.
 * Returns 0 with a usable committed snapshot in `committed`; on rejection returns -1, writes the
 * contextual legacy NVMTL_G2_FB_* mask to *fail_mask and a bounded diagnostic to g2_rt_tls_err_buf. */
static int g2_rt_commit_shape_for_draw(const nvmtl_g2_runtime_capture *cap, uint32_t draw_idx,
                                       const nvmtl_g1_runtime_compiled_shader *vs,
                                       const nvmtl_g1_runtime_compiled_shader *ps,
                                       nvmtl_g2_committed_shape *committed,
                                       uint64_t *fail_mask)
{
    if (!cap || !committed || !fail_mask || draw_idx >= cap->draw_count) return -1;
    *fail_mask = NVMTL_G2_FB_NONE;
    const uint32_t pidx = cap->draw_pipe_idx[draw_idx];
    if (pidx >= cap->n_pipes) return -1;
    const g2_rt_pipeline *pl = &cap->pipes[pidx];
    const nvmtl_g2_runtime_pipeline *pd = &pl->desc;
    const g2_rt_fixed_snapshot *fx = &cap->draw_fixed[draw_idx];

    nvmtl_g2_runtime_adapter_input in;
    memset(&in, 0, sizeof in);
    in.pipeline = pd;
    in.depth_stencil = &fx->ds;
    in.depth_clip_mode = fx->depth_clip_mode;
    in.cull_mode = fx->cull_mode;
    in.front_face_winding = fx->front_face_winding;
    in.line_fill = fx->line_fill ? 1 : 0;
    in.depth_bias = fx->depth_bias ? 1 : 0;
    in.declares_depth_attachment = cap->has_depth_attachment ? 1u : 0u;
    in.declares_stencil_attachment = cap->has_stencil_attachment ? 1u : 0u;
    in.depth_attachment = (cap->has_depth && cap->depth.present) ? &cap->depth : NULL;
    in.vs = vs;
    in.ps = ps;

    nvmtl_g2_pipeline_shape diag_shape;
    memset(&diag_shape, 0, sizeof diag_shape);
    char aerr[256];
    aerr[0] = '\0';
    const int rc = nvmtl_g2_runtime_adapter_build_and_commit(&in, committed, &diag_shape,
                                                             aerr, sizeof aerr);
    if (rc == NVMTL_G2_BACKEND_OK && committed->valid &&
        diag_shape.eligible && diag_shape.reject_mask == NVMTL_G2_SHAPE_REJECT_NONE &&
        committed->shape.eligible && committed->shape.reject_mask == NVMTL_G2_SHAPE_REJECT_NONE &&
        diag_shape.abi_version == committed->shape.abi_version &&
        diag_shape.struct_size == committed->shape.struct_size &&
        diag_shape.color_target_count == committed->shape.color_target_count &&
        diag_shape.sample_count == committed->shape.sample_count)
        return 0;

    uint32_t reject_mask = diag_shape.reject_mask;
    if (reject_mask == 0u) reject_mask = NVMTL_G2_SHAPE_REJECT_BACKEND_OPS;
    nvmtl_g2_shape_fb_context fb_ctx;
    g2_rt_fill_shape_fb_context(cap, pd, &fb_ctx);
    uint64_t fb = NVMTL_G2_FB_NONE;
    char merr[160];
    merr[0] = '\0';
    const int mrc = nvmtl_g2_shape_reject_to_fb(reject_mask, &fb_ctx, &fb, merr, sizeof merr);
    if (mrc != NVMTL_G2_SHAPE_FB_MAP_OK) fb |= NVMTL_G2_FB_INVARIANT_REJECT;
    if (fb == NVMTL_G2_FB_NONE) fb = NVMTL_G2_FB_INVARIANT_REJECT;
    *fail_mask = fb;
    const char *smsg = diag_shape.error[0] ? diag_shape.error : (aerr[0] ? aerr : "pipeline shape rejected");
    (void)snprintf(g2_rt_tls_err_buf, sizeof g2_rt_tls_err_buf,
                   "G2 pipeline shape rejected (draw=%u shape=0x%08x fb=0x%llx map=%s): %s%s%s",
                   draw_idx, reject_mask, (unsigned long long)fb,
                   nvmtl_g2_shape_fb_map_status_name(mrc), smsg,
                   merr[0] ? " | " : "", merr);
    g2_rt_tls_err_buf[sizeof g2_rt_tls_err_buf - 1u] = '\0';
    return -1;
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

/* Wave 16 W16-NM2: map a G2 color attachment MTLPixelFormat to the G0 clear RT format and required
 * solid-color PS export format (FP16_ABGR for 8/16-bit, 32_ABGR for RGBA32Float). */
static int g2_rt_map_g0_format(uint32_t mtl_fmt, nvmtl_gfx11_rt_format *out, uint32_t *out_spi)
{
    if (!out || !out_spi) return -1;
    switch (mtl_fmt) {
    case NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM:
        *out = NVMTL_GFX11_RT_RGBA8_UNORM; *out_spi = NVMTL_V_028714_SPI_SHADER_FP16_ABGR; return 0;
    case NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM_SRGB:
        *out = NVMTL_GFX11_RT_RGBA8_SRGB; *out_spi = NVMTL_V_028714_SPI_SHADER_FP16_ABGR; return 0;
    case NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM:
        *out = NVMTL_GFX11_RT_BGRA8_UNORM; *out_spi = NVMTL_V_028714_SPI_SHADER_FP16_ABGR; return 0;
    case NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB:
        *out = NVMTL_GFX11_RT_BGRA8_SRGB; *out_spi = NVMTL_V_028714_SPI_SHADER_FP16_ABGR; return 0;
    case NVMTL_G2_MTL_PIXEL_FORMAT_R8_UNORM:
        *out = NVMTL_GFX11_RT_R8_UNORM; *out_spi = NVMTL_V_028714_SPI_SHADER_FP16_ABGR; return 0;
    case NVMTL_G2_MTL_PIXEL_FORMAT_RG8_UNORM:
        *out = NVMTL_GFX11_RT_RG8_UNORM; *out_spi = NVMTL_V_028714_SPI_SHADER_FP16_ABGR; return 0;
    case NVMTL_G2_MTL_PIXEL_FORMAT_RGBA16_FLOAT:
        *out = NVMTL_GFX11_RT_RGBA16_FLOAT; *out_spi = NVMTL_V_028714_SPI_SHADER_FP16_ABGR; return 0;
    case NVMTL_G2_MTL_PIXEL_FORMAT_RGBA32_FLOAT:
        *out = NVMTL_GFX11_RT_RGBA32_FLOAT; *out_spi = 9u /* V_028714_SPI_SHADER_32_ABGR */; return 0;
    default:
        return -1;
    }
}

/* Emit a verified G0 solid fullscreen clear draw for one 1x SW_LINEAR color target (RT0..RT3).
 *
 * Metal sRGB clear semantics vs GFX11 CB_COLOR_INFO.NUMBER_TYPE:
 *   - MTLClearColor is specified in linear RGBA space. Metal/RADV clear the sRGB target by converting the
 *     linear clear value through the fixed-function RB+ export + CB sRGB encoder, not by writing the raw
 *     linear bytes. GFX11 expresses this with CB_COLOR0_INFO.NUMBER_TYPE = NUMBER_SRGB (6) on the
 *     8_8_8_8 target; the solid PS exports the linear clear color (FP16_ABGR, same v_cvt_pkrtz_f16_f32 path
 *     RADV's meta clear shader uses) and the CB applies linear -> sRGB encoding on write. SX downconvert is
 *     SX_RT_EXPORT_8_8_8_8 with epsilon 0 for sRGB (Mesa ac_set_sx_downconvert_state_for_mrt). This is
 *     bit-identical to the RADV meta clear path for the same VkClearColorValue (which is the float32
 *     clearColor passed to the GPU).
 *   - RGBA16Float / RGBA32Float use CB NUMBER_FLOAT; 8/16-bit UNORM clears use the same linear->UNORM RB+
 *     downconvert path as RADV (8BIT_FORMAT_0_5 epsilon for non-sRGB 8-bit targets).
 *   - RGBA32Float uses the exact 32-bit FP32 solid PS (SPI_SHADER_32_ABGR) so float32 clear values are
 *     written without an intermediate FP16 quantization, matching RADV's SPI_SHADER_32_ABGR selection.
 * Each RT with LoadActionClear is cleared by its own standalone G0 segment targeting that RT's VA/format. */
static int g2_rt_emit_color_clear_prefix(const nvmtl_g2_runtime_submit_io *io,
                                         const nvmtl_g2_runtime_color_attachment *ca,
                                         nvmtl_gfx11_ib *ib,
                                         uint64_t *fail_mask, const char **fail_msg)
{
    nvmtl_gfx11_rt_format g0fmt;
    uint32_t spi_fmt = 0u;
    if (g2_rt_map_g0_format(ca->format, &g0fmt, &spi_fmt) != 0) {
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
    if (spi_fmt == 9u) nvmtl_gfx11_get_ref_solid_ps_32abgr(&ps_ref);
    else nvmtl_gfx11_get_ref_solid_ps(&ps_ref);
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
        nvmtl_gfx11_init_solid_fullscreen_draw_ex(&dd, &rt, NVMTL_GFX11_BLEND_OPAQUE, vs_va, ps_va,
                                                  ca->clear_color, spi_fmt);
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

/* ---- Wave 17B (Item 269): AIR-typed vertex-input layout + Metal vertex-format conversion ---------------- */


enum {
    G2_VIN_CLS_F16 = 1,
    G2_VIN_CLS_F32,
    G2_VIN_CLS_UINT,    /* non-normalized unsigned integer (8/16/32) */
    G2_VIN_CLS_SINT,    /* non-normalized signed integer (8/16/32) */
    G2_VIN_CLS_UNORM,   /* normalized unsigned integer -> float [0,1] (8/16) */
    G2_VIN_CLS_SNORM,   /* normalized signed integer -> float [-1,1] (8/16) */
};

typedef struct {
    uint32_t comps;  /* stored component count (1..4) */
    uint32_t bytes;  /* stored scalar byte width (1/2/4) */
    uint32_t cls;    /* G2_VIN_CLS_* */
} g2_vin_fmt_info;

/* Raw Metal MTLVertexFormat table (matches g2_rt_map_vfmt / NVMTL_G2_MTL_VFMT_*). */
static int g2_vin_fmt_info_get(uint32_t mtl_fmt, g2_vin_fmt_info *out)
{
    if (!out) return 0;
    g2_vin_fmt_info f;
    memset(&f, 0, sizeof f);
    switch (mtl_fmt) {
    case NVMTL_G2_MTL_VFMT_UCHAR2:             f.comps = 2; f.bytes = 1; f.cls = G2_VIN_CLS_UINT; break;
    case NVMTL_G2_MTL_VFMT_UCHAR3:             f.comps = 3; f.bytes = 1; f.cls = G2_VIN_CLS_UINT; break;
    case NVMTL_G2_MTL_VFMT_UCHAR4:             f.comps = 4; f.bytes = 1; f.cls = G2_VIN_CLS_UINT; break;
    case NVMTL_G2_MTL_VFMT_UCHAR2_NORMALIZED:  f.comps = 2; f.bytes = 1; f.cls = G2_VIN_CLS_UNORM; break;
    case NVMTL_G2_MTL_VFMT_UCHAR3_NORMALIZED:  f.comps = 3; f.bytes = 1; f.cls = G2_VIN_CLS_UNORM; break;
    case NVMTL_G2_MTL_VFMT_UCHAR4_NORMALIZED:  f.comps = 4; f.bytes = 1; f.cls = G2_VIN_CLS_UNORM; break;
    case NVMTL_G2_MTL_VFMT_USHORT2:            f.comps = 2; f.bytes = 2; f.cls = G2_VIN_CLS_UINT; break;
    case NVMTL_G2_MTL_VFMT_USHORT3:            f.comps = 3; f.bytes = 2; f.cls = G2_VIN_CLS_UINT; break;
    case NVMTL_G2_MTL_VFMT_USHORT4:            f.comps = 4; f.bytes = 2; f.cls = G2_VIN_CLS_UINT; break;
    case NVMTL_G2_MTL_VFMT_SHORT2:             f.comps = 2; f.bytes = 2; f.cls = G2_VIN_CLS_SINT; break;
    case NVMTL_G2_MTL_VFMT_SHORT3:             f.comps = 3; f.bytes = 2; f.cls = G2_VIN_CLS_SINT; break;
    case NVMTL_G2_MTL_VFMT_SHORT4:             f.comps = 4; f.bytes = 2; f.cls = G2_VIN_CLS_SINT; break;
    case NVMTL_G2_MTL_VFMT_USHORT2_NORMALIZED: f.comps = 2; f.bytes = 2; f.cls = G2_VIN_CLS_UNORM; break;
    case NVMTL_G2_MTL_VFMT_USHORT3_NORMALIZED: f.comps = 3; f.bytes = 2; f.cls = G2_VIN_CLS_UNORM; break;
    case NVMTL_G2_MTL_VFMT_USHORT4_NORMALIZED: f.comps = 4; f.bytes = 2; f.cls = G2_VIN_CLS_UNORM; break;
    case NVMTL_G2_MTL_VFMT_SHORT2_NORMALIZED:  f.comps = 2; f.bytes = 2; f.cls = G2_VIN_CLS_SNORM; break;
    case NVMTL_G2_MTL_VFMT_SHORT3_NORMALIZED:  f.comps = 3; f.bytes = 2; f.cls = G2_VIN_CLS_SNORM; break;
    case NVMTL_G2_MTL_VFMT_SHORT4_NORMALIZED:  f.comps = 4; f.bytes = 2; f.cls = G2_VIN_CLS_SNORM; break;
    case NVMTL_G2_MTL_VFMT_HALF2:              f.comps = 2; f.bytes = 2; f.cls = G2_VIN_CLS_F16; break;
    case NVMTL_G2_MTL_VFMT_HALF3:              f.comps = 3; f.bytes = 2; f.cls = G2_VIN_CLS_F16; break;
    case NVMTL_G2_MTL_VFMT_HALF4:              f.comps = 4; f.bytes = 2; f.cls = G2_VIN_CLS_F16; break;
    case NVMTL_G2_MTL_VFMT_FLOAT:              f.comps = 1; f.bytes = 4; f.cls = G2_VIN_CLS_F32; break;
    case NVMTL_G2_MTL_VFMT_FLOAT2:             f.comps = 2; f.bytes = 4; f.cls = G2_VIN_CLS_F32; break;
    case NVMTL_G2_MTL_VFMT_FLOAT3:             f.comps = 3; f.bytes = 4; f.cls = G2_VIN_CLS_F32; break;
    case NVMTL_G2_MTL_VFMT_FLOAT4:             f.comps = 4; f.bytes = 4; f.cls = G2_VIN_CLS_F32; break;
    case NVMTL_G2_MTL_VFMT_INT:                f.comps = 1; f.bytes = 4; f.cls = G2_VIN_CLS_SINT; break;
    case NVMTL_G2_MTL_VFMT_INT2:               f.comps = 2; f.bytes = 4; f.cls = G2_VIN_CLS_SINT; break;
    case NVMTL_G2_MTL_VFMT_INT3:               f.comps = 3; f.bytes = 4; f.cls = G2_VIN_CLS_SINT; break;
    case NVMTL_G2_MTL_VFMT_INT4:               f.comps = 4; f.bytes = 4; f.cls = G2_VIN_CLS_SINT; break;
    case NVMTL_G2_MTL_VFMT_UINT:               f.comps = 1; f.bytes = 4; f.cls = G2_VIN_CLS_UINT; break;
    case NVMTL_G2_MTL_VFMT_UINT2:              f.comps = 2; f.bytes = 4; f.cls = G2_VIN_CLS_UINT; break;
    case NVMTL_G2_MTL_VFMT_UINT3:              f.comps = 3; f.bytes = 4; f.cls = G2_VIN_CLS_UINT; break;
    case NVMTL_G2_MTL_VFMT_UINT4:              f.comps = 4; f.bytes = 4; f.cls = G2_VIN_CLS_UINT; break;
    default: return 0;
    }
    *out = f;
    return 1;
}

static uint16_t g2_vin_f32_to_f16_bits(float f)
{
    uint32_t x;
    memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    const int32_t exp = (int32_t)((x >> 23) & 0xFFu);
    uint32_t mant = x & 0x7FFFFFu;
    if (exp == 0xFF) return (uint16_t)(sign | 0x7C00u | (mant ? 0x200u : 0u));
    int32_t he = exp - 127 + 15;
    if (he >= 31) return (uint16_t)(sign | 0x7C00u);
    if (he <= 0) {
        if (he < -10) return (uint16_t)sign;
        mant |= 0x800000u;
        const int shift = 14 - he;
        uint32_t hm = mant >> shift;
        const uint32_t rem = mant & ((1u << shift) - 1u);
        const uint32_t half = 1u << (shift - 1);
        if (rem > half || (rem == half && (hm & 1u))) hm++;
        return (uint16_t)(sign | hm);
    }
    uint32_t hm = mant >> 13;
    const uint32_t rem = mant & 0x1FFFu;
    if (rem > 0x1000u || (rem == 0x1000u && (hm & 1u))) {
        hm++;
        if (hm == 0x400u) {
            hm = 0u;
            he++;
            if (he >= 31) return (uint16_t)(sign | 0x7C00u);
        }
    }
    return (uint16_t)(sign | ((uint32_t)he << 10) | hm);
}

static float g2_vin_f16_bits_to_f32(uint16_t h)
{
    const uint32_t sign = ((uint32_t)(h & 0x8000u)) << 16;
    int32_t exp = (int32_t)((h >> 10) & 0x1Fu);
    uint32_t mant = h & 0x3FFu;
    uint32_t x;
    if (exp == 0) {
        if (mant == 0u) {
            x = sign;
        } else {
            exp = 1;
            while ((mant & 0x400u) == 0u) { mant <<= 1; exp--; }
            mant &= 0x3FFu;
            x = sign | ((uint32_t)(exp + 112) << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        x = sign | 0x7F800000u | (mant << 13);
    } else {
        x = sign | ((uint32_t)(exp + 112) << 23) | (mant << 13);
    }
    float f;
    memcpy(&f, &x, 4);
    return f;
}

static uint32_t g2_vin_rd_u(const uint8_t *p, uint32_t bytes)
{
    if (bytes == 1u) return p[0];
    if (bytes == 2u) return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void g2_vin_wr_u(uint8_t *p, uint32_t bytes, uint32_t v)
{
    for (uint32_t k = 0u; k < bytes; k++) p[k] = (uint8_t)(v >> (8u * k));
}

static int32_t g2_vin_rd_s(const uint8_t *p, uint32_t bytes)
{
    uint32_t u = g2_vin_rd_u(p, bytes);
    if (bytes == 1u) return (int8_t)(u & 0xFFu);
    if (bytes == 2u) return (int16_t)(u & 0xFFFFu);
    int32_t s;
    memcpy(&s, &u, 4);
    return s;
}

int nvmtl_g2_vin_type_parse_name(const char *type_name, nvmtl_g2_vin_type *out)
{
    if (!out) return 0;
    memset(out, 0, sizeof *out);
    if (!type_name || !type_name[0]) return 0;
    const char *t = type_name;
    uint32_t kind = 0u;
    if (strncmp(t, "float", 5) == 0 || strncmp(t, "half", 4) == 0) kind = NVMTL_G2_VIN_KIND_FLOAT;
    else if (strncmp(t, "uint", 4) == 0 || strncmp(t, "ushort", 6) == 0 ||
             strncmp(t, "uchar", 5) == 0 || strncmp(t, "bool", 4) == 0) kind = NVMTL_G2_VIN_KIND_UINT;
    else if (strncmp(t, "int", 3) == 0 || strncmp(t, "short", 5) == 0 ||
             strncmp(t, "char", 4) == 0) kind = NVMTL_G2_VIN_KIND_SINT;
    else return 0;
    uint32_t bits = 32u;
    if (strncmp(t, "ushort", 6) == 0 || strncmp(t, "short", 5) == 0 || strncmp(t, "half", 4) == 0)
        bits = 16u;
    else if (strncmp(t, "uchar", 5) == 0 || strncmp(t, "char", 4) == 0 || strncmp(t, "bool", 4) == 0)
        bits = 8u;
    const size_t n = strlen(t);
    uint32_t comps = 1u;
    const char last = t[n - 1u];
    if (last >= '2' && last <= '4') comps = (uint32_t)(last - '0');
    out->present = 1u;
    out->valid = 1u;
    out->comps = comps;
    out->bits = bits;
    out->kind = kind;
    return 1;
}

uint32_t nvmtl_g2_vin_parse_air_inputs(const char *air, nvmtl_g2_vin_type by_loc[32])
{
    if (by_loc) memset(by_loc, 0, sizeof(nvmtl_g2_vin_type) * 32u);
    if (!air) return 0u;
    uint32_t seen = 0u;
    const char *p = air;
    while ((p = strstr(p, "\"air.vertex_input\"")) != NULL) {
        seen++;
        /* Enclosing metadata node: nearest preceding "!{" .. matching "}". */
        const char *q = p;
        while (q > air && !(q[-1] == '!' && q[0] == '{')) q--;
        if (q <= air || q[-1] != '!' || q[0] != '{') { p += 18; continue; }
        int depth = 0;
        const char *end = NULL;
        for (const char *r = q; *r; r++) {
            if (*r == '{') depth++;
            else if (*r == '}') { depth--; if (depth == 0) { end = r; break; } }
        }
        if (!end) { p += 18; continue; }
        const size_t nlen = (size_t)(end - q) + 1u;
        char node[1024];
        const size_t copy = nlen < sizeof node - 1u ? nlen : sizeof node - 1u;
        memcpy(node, q, copy);
        node[copy] = '\0';
        p = end + 1;
        if (strstr(node, "\"air.arg_unused\"")) continue;
        /* Location: `"air.location_index", i32 <loc> ...` */
        const char *li = strstr(node, "\"air.location_index\"");
        if (!li) continue;
        const char *s = strstr(li, "i32");
        if (!s) continue;
        s += 3;
        while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r' || *s == ',') s++;
        char *ep = NULL;
        long loc = strtol(s, &ep, 10);
        if (ep == s || loc < 0 || loc >= 32) continue;
        /* Type name: `"air.arg_type_name", !"<type>"` */
        const char *tn = strstr(node, "\"air.arg_type_name\"");
        if (!tn) continue;
        const char *ts = strchr(tn + 19, '"');
        if (!ts) continue;
        ts++;
        const char *te = strchr(ts, '"');
        if (!te) continue;
        char name[32];
        const size_t nn = (size_t)(te - ts);
        if (nn == 0u || nn >= sizeof name) continue;
        memcpy(name, ts, nn);
        name[nn] = '\0';
        nvmtl_g2_vin_type vt;
        memset(&vt, 0, sizeof vt);
        if (!nvmtl_g2_vin_type_parse_name(name, &vt)) {
            vt.present = 1u;
            vt.valid = 0u;
        }
        if (by_loc) by_loc[loc] = vt;
    }
    return seen;
}

int nvmtl_g2_vin_format_direct(uint32_t mtl_fmt, const nvmtl_g2_vin_type *t)
{
    if (!t || !t->present) return 1; /* attribute not consumed by the AIR stage_in metadata */
    if (!t->valid) return 0;
    g2_vin_fmt_info fi;
    if (!g2_vin_fmt_info_get(mtl_fmt, &fi)) return 0;
    if (t->comps > fi.comps) return 0; /* missing components need the Metal default fill */
    switch (fi.cls) {
    case G2_VIN_CLS_F16:  return t->kind == NVMTL_G2_VIN_KIND_FLOAT && t->bits == 16u;
    case G2_VIN_CLS_F32:  return t->kind == NVMTL_G2_VIN_KIND_FLOAT && t->bits == 32u;
    case G2_VIN_CLS_UINT: return t->kind == NVMTL_G2_VIN_KIND_UINT && t->bits == fi.bytes * 8u;
    case G2_VIN_CLS_SINT: return t->kind == NVMTL_G2_VIN_KIND_SINT && t->bits == fi.bytes * 8u;
    case G2_VIN_CLS_UNORM:
    case G2_VIN_CLS_SNORM: return 0; /* normalized -> float conversion always required */
    default: return 0;
    }
}

uint32_t nvmtl_g2_vin_record_bytes(const nvmtl_g2_vin_type *t)
{
    if (!t || !t->valid || t->comps < 1u || t->comps > 4u) return 0u;
    if (t->bits != 8u && t->bits != 16u && t->bits != 32u) return 0u;
    return t->comps * (t->bits / 8u);
}

int nvmtl_g2_vin_format_convert(uint32_t mtl_fmt, const nvmtl_g2_vin_type *t,
                                const uint8_t *src, uint8_t *dst)
{
    if (!t || !t->valid || !src || !dst) return -1;
    const uint32_t rec = nvmtl_g2_vin_record_bytes(t);
    if (rec == 0u) return -1;
    g2_vin_fmt_info fi;
    if (!g2_vin_fmt_info_get(mtl_fmt, &fi)) return -1;
    const uint32_t lane_bytes = t->bits / 8u;
    memset(dst, 0, rec);
    for (uint32_t c = 0u; c < t->comps; c++) {
        const int present = (c < fi.comps) ? 1 : 0;
        const uint8_t *sp = present ? (src + (size_t)c * fi.bytes) : NULL;
        const int is_w = (c == 3u);
        /* Semantic value: class F* / UNORM / SNORM -> float; SINT/UINT -> integer (signed/unsigned). */
        int cls = fi.cls;
        float fv = 0.0f;
        int64_t iv = 0;
        unsigned uv = 0u;
        const int default_one = is_w ? 1 : 0;
        switch (cls) {
        case G2_VIN_CLS_F16: {
            const uint16_t hb = present ? (uint16_t)g2_vin_rd_u(sp, 2u)
                                        : (default_one ? (uint16_t)0x3C00u : 0u);
            fv = g2_vin_f16_bits_to_f32(hb);
            break;
        }
        case G2_VIN_CLS_F32: {
            uint32_t x = present ? g2_vin_rd_u(sp, 4u) : (default_one ? 0x3F800000u : 0u);
            memcpy(&fv, &x, 4);
            break;
        }
        case G2_VIN_CLS_UNORM: {
            const uint32_t mx = (fi.bytes == 1u) ? 255u : 65535u;
            const uint32_t u = present ? g2_vin_rd_u(sp, fi.bytes) : (default_one ? mx : 0u);
            fv = (float)u / (float)mx;
            break;
        }
        case G2_VIN_CLS_SNORM: {
            const int32_t mx = (fi.bytes == 1u) ? 127 : 32767;
            const int32_t sv = present ? g2_vin_rd_s(sp, fi.bytes) : (default_one ? mx : 0);
            fv = (float)sv / (float)mx;
            if (fv < -1.0f) fv = -1.0f;
            if (fv > 1.0f) fv = 1.0f;
            break;
        }
        case G2_VIN_CLS_SINT: {
            iv = present ? (int64_t)g2_vin_rd_s(sp, fi.bytes) : (default_one ? 1 : 0);
            break;
        }
        case G2_VIN_CLS_UINT: {
            uv = present ? g2_vin_rd_u(sp, fi.bytes) : (default_one ? 1u : 0u);
            break;
        }
        default:
            return -1;
        }
        uint8_t *dp = dst + (size_t)c * lane_bytes;
        if (t->kind == NVMTL_G2_VIN_KIND_FLOAT) {
            if (cls == G2_VIN_CLS_SINT || cls == G2_VIN_CLS_UINT) return -1;
            if (t->bits == 32u) {
                uint32_t x;
                memcpy(&x, &fv, 4);
                g2_vin_wr_u(dp, 4u, x);
            } else if (t->bits == 16u) {
                g2_vin_wr_u(dp, 2u, g2_vin_f32_to_f16_bits(fv));
            } else {
                return -1;
            }
        } else if (t->kind == NVMTL_G2_VIN_KIND_SINT) {
            if (cls == G2_VIN_CLS_UNORM || cls == G2_VIN_CLS_SNORM ||
                cls == G2_VIN_CLS_F16 || cls == G2_VIN_CLS_F32) return -1;
            if (fi.cls != G2_VIN_CLS_SINT) return -1;
            if (t->bits < fi.bytes * 8u) return -1;
            if (t->bits == 32u && (iv < INT32_MIN || iv > INT32_MAX)) return -1;
            g2_vin_wr_u(dp, lane_bytes, (uint32_t)(int32_t)iv);
        } else if (t->kind == NVMTL_G2_VIN_KIND_UINT) {
            if (cls == G2_VIN_CLS_UNORM || cls == G2_VIN_CLS_SNORM ||
                cls == G2_VIN_CLS_F16 || cls == G2_VIN_CLS_F32) return -1;
            if (fi.cls != G2_VIN_CLS_UINT) return -1;
            if (t->bits < fi.bytes * 8u) return -1;
            if (t->bits == 32u && uv > UINT32_MAX) return -1;
            g2_vin_wr_u(dp, lane_bytes, uv);
        } else {
            return -1;
        }
    }
    return (int)rec;
}

/* ---- Wave 10 W10-NM1: vertex descriptor / per-draw state helpers ---------------------------------------------- */

static int g2_rt_map_vfmt(uint32_t fmt, nvmtl_g2_vbo_format_t *out, uint32_t *elem)
{
    if (!out || !elem) return -1;
    nvmtl_g2_vbo_format_t vf;
    switch (fmt) {
    case NVMTL_G2_MTL_VFMT_UCHAR2:            vf = NVMTL_G2_VBO_FMT_R8G8_UINT; break;
    case NVMTL_G2_MTL_VFMT_UCHAR3:            vf = NVMTL_G2_VBO_FMT_R8G8B8_UINT; break;
    case NVMTL_G2_MTL_VFMT_UCHAR4:            vf = NVMTL_G2_VBO_FMT_R8G8B8A8_UINT; break;
    case NVMTL_G2_MTL_VFMT_UCHAR2_NORMALIZED: vf = NVMTL_G2_VBO_FMT_R8G8_UNORM; break;
    case NVMTL_G2_MTL_VFMT_UCHAR3_NORMALIZED: vf = NVMTL_G2_VBO_FMT_R8G8B8_UNORM; break;
    case NVMTL_G2_MTL_VFMT_UCHAR4_NORMALIZED: vf = NVMTL_G2_VBO_FMT_R8G8B8A8_UNORM; break;
    case NVMTL_G2_MTL_VFMT_USHORT2:           vf = NVMTL_G2_VBO_FMT_R16G16_UINT; break;
    case NVMTL_G2_MTL_VFMT_USHORT3:           vf = NVMTL_G2_VBO_FMT_R16G16B16_UINT; break;
    case NVMTL_G2_MTL_VFMT_USHORT4:           vf = NVMTL_G2_VBO_FMT_R16G16B16A16_UINT; break;
    case NVMTL_G2_MTL_VFMT_SHORT2:            vf = NVMTL_G2_VBO_FMT_R16G16_SINT; break;
    case NVMTL_G2_MTL_VFMT_SHORT3:            vf = NVMTL_G2_VBO_FMT_R16G16B16_SINT; break;
    case NVMTL_G2_MTL_VFMT_SHORT4:            vf = NVMTL_G2_VBO_FMT_R16G16B16A16_SINT; break;
    case NVMTL_G2_MTL_VFMT_USHORT2_NORMALIZED: vf = NVMTL_G2_VBO_FMT_R16G16_UNORM; break;
    case NVMTL_G2_MTL_VFMT_USHORT3_NORMALIZED: vf = NVMTL_G2_VBO_FMT_R16G16B16_UNORM; break;
    case NVMTL_G2_MTL_VFMT_USHORT4_NORMALIZED: vf = NVMTL_G2_VBO_FMT_R16G16B16A16_UNORM; break;
    case NVMTL_G2_MTL_VFMT_SHORT2_NORMALIZED:  vf = NVMTL_G2_VBO_FMT_R16G16_SNORM; break;
    case NVMTL_G2_MTL_VFMT_SHORT3_NORMALIZED:  vf = NVMTL_G2_VBO_FMT_R16G16B16_SNORM; break;
    case NVMTL_G2_MTL_VFMT_SHORT4_NORMALIZED:  vf = NVMTL_G2_VBO_FMT_R16G16B16A16_SNORM; break;
    case NVMTL_G2_MTL_VFMT_HALF2:             vf = NVMTL_G2_VBO_FMT_R16G16_FLOAT; break;
    case NVMTL_G2_MTL_VFMT_HALF3:             vf = NVMTL_G2_VBO_FMT_R16G16B16_FLOAT; break;
    case NVMTL_G2_MTL_VFMT_HALF4:             vf = NVMTL_G2_VBO_FMT_R16G16B16A16_FLOAT; break;
    case NVMTL_G2_MTL_VFMT_FLOAT:             vf = NVMTL_G2_VBO_FMT_R32_FLOAT; break;
    case NVMTL_G2_MTL_VFMT_FLOAT2:            vf = NVMTL_G2_VBO_FMT_R32G32_FLOAT; break;
    case NVMTL_G2_MTL_VFMT_FLOAT3:            vf = NVMTL_G2_VBO_FMT_R32G32B32_FLOAT; break;
    case NVMTL_G2_MTL_VFMT_FLOAT4:            vf = NVMTL_G2_VBO_FMT_R32G32B32A32_FLOAT; break;
    case NVMTL_G2_MTL_VFMT_INT:               vf = NVMTL_G2_VBO_FMT_R32_SINT; break;
    case NVMTL_G2_MTL_VFMT_INT2:              vf = NVMTL_G2_VBO_FMT_R32G32_SINT; break;
    case NVMTL_G2_MTL_VFMT_INT3:              vf = NVMTL_G2_VBO_FMT_R32G32B32_SINT; break;
    case NVMTL_G2_MTL_VFMT_INT4:              vf = NVMTL_G2_VBO_FMT_R32G32B32A32_SINT; break;
    case NVMTL_G2_MTL_VFMT_UINT:              vf = NVMTL_G2_VBO_FMT_R32_UINT; break;
    case NVMTL_G2_MTL_VFMT_UINT2:             vf = NVMTL_G2_VBO_FMT_R32G32_UINT; break;
    case NVMTL_G2_MTL_VFMT_UINT3:             vf = NVMTL_G2_VBO_FMT_R32G32B32_UINT; break;
    case NVMTL_G2_MTL_VFMT_UINT4:             vf = NVMTL_G2_VBO_FMT_R32G32B32A32_UINT; break;
    default: return -1;
    }
    nvmtl_g2_vbo_format_desc_t d;
    if (!nvmtl_g2_vbo_format_info(vf, &d) || d.elem_bytes == 0u) return -1;
    *out = vf;
    *elem = d.elem_bytes;
    return 0;
}

/* Validate a pipeline's vertex descriptor and normalize its layouts for fast per-draw use. */
static int g2_rt_validate_vdesc(const nvmtl_g2_runtime_pipeline *pd, const char **msg)
{
    /* Wave 18B (Item 272): layouts are captured for Metal bufferIndex 0..30 and remapped to compact G2
     * slots 0..7 at encode time; the attribute cap (8) and layout count cap stay bounded. */
    if (pd->vertex_attr_count > NVMTL_G2_RUNTIME_MAX_VERTEX_ATTRS ||
        pd->vertex_attr_count > NVMTL_G2_MAX_VBOS ||
        pd->vertex_layout_count > NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS) {
        if (msg) *msg = "vertex descriptor attribute/layout count exceeds the G2 bound";
        return -1;
    }
    uint32_t layout_mask = 0u;
    for (uint32_t l = 0u; l < NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS; l++) {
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
        if (at->buffer_index >= NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS ||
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

/* Wave 18B (Item 272): bounded, read-only shadow compile diagnostic. When NVMTL_RENDER_G2_LOG=1 and a capture
 * is ineligible, compile each captured pipeline's VS/PS (never registering ISA or submitting anything) so the
 * next layer of compile-level blockers is observable behind capture rejection. Zero overhead when the log is
 * unset/0. */
static void g2_rt_shadow_compile_diagnose(const nvmtl_g2_runtime_capture *cap)
{
    if (!cap || !nvmtl_g2_runtime_log_enabled()) return;
    const uint32_t np = cap->n_pipes;
    for (uint32_t pidx = 0u; pidx < np; pidx++) {
        const g2_rt_pipeline *pl = &cap->pipes[pidx];
        const void *vs_fc = pl->fc_vs_count > 0u ? pl->fc_vs_copy : pl->fc_specs_copy;
        const uint32_t vs_fc_n = pl->fc_vs_count > 0u ? pl->fc_vs_count : pl->fc_specs_count;
        const void *ps_fc = pl->fc_ps_count > 0u ? pl->fc_ps_copy : pl->fc_specs_copy;
        const uint32_t ps_fc_n = pl->fc_ps_count > 0u ? pl->fc_ps_count : pl->fc_specs_count;
        int vs_ok = 0, ps_ok = 0;
        char vs_err[160] = "-", ps_err[160] = "-";
        if (pl->vs_air && pl->vs_air[0]) {
            nvmtl_g1_runtime_compiled_shader sh;
            memset(&sh, 0, sizeof sh);
            const int rc = vs_fc_n > 0u
                ? nvmtl_g2_runtime_compile_graphics_air_fc(pl->vs_air, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                           vs_fc, vs_fc_n, &sh)
                : nvmtl_g2_runtime_compile_graphics_air(pl->vs_air, NULLARC_AIR_NIR_STAGE_VERTEX, &sh);
            if (rc == 0) {
                vs_ok = 1;
                nvmtl_g1_runtime_compiled_shader_free(&sh);
            } else {
                const char *e = nvmtl_g2_runtime_last_compile_error();
                (void)snprintf(vs_err, sizeof vs_err, "%s", (e && e[0]) ? e : "compile rejected");
            }
        }
        if (pl->ps_air && pl->ps_air[0]) {
            nvmtl_g1_runtime_compiled_shader sh;
            memset(&sh, 0, sizeof sh);
            const int rc = ps_fc_n > 0u
                ? nvmtl_g2_runtime_compile_graphics_air_fc(pl->ps_air, NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                                           ps_fc, ps_fc_n, &sh)
                : nvmtl_g2_runtime_compile_graphics_air(pl->ps_air, NULLARC_AIR_NIR_STAGE_FRAGMENT, &sh);
            if (rc == 0) {
                ps_ok = 1;
                nvmtl_g1_runtime_compiled_shader_free(&sh);
            } else {
                const char *e = nvmtl_g2_runtime_last_compile_error();
                (void)snprintf(ps_err, sizeof ps_err, "%s", (e && e[0]) ? e : "compile rejected");
            }
        }
        char line[640];
        (void)snprintf(line, sizeof line,
                       "nvmtl-g2: shadow-compile pipe=%u vs=%s ps=%s vs_err=\"%s\" ps_err=\"%s\"",
                       pidx, vs_ok ? "ok" : "reject", ps_ok ? "ok" : "reject", vs_err, ps_err);
        line[sizeof line - 1u] = '\0';
        g2_rt_emit_log_line(line);
    }
}

/* Wave 19 / Item 292: declared [[texture(N)]] / [[sampler(N)]] Metal slot masks for a compiled PS. Unused
 * !"air.arg_unused" arguments occupy no binding slot, so a bound-but-undeclared texture/sampler is inert
 * (Metal semantics) and is pruned before Set-0 table construction. */
static uint32_t g2_rt_compiled_live_slot_mask(const nvmtl_g1_runtime_compiled_shader *psc, int want_sampler)
{
    if (!psc || !psc->has_textures) return 0u;
    const uint32_t cap = want_sampler ? NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS
                                      : NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES;
    const uint32_t cap_bits = (cap >= 31u) ? 0xFFFFFFFFu : ((1u << cap) - 1u);
    uint32_t m = 0u;
    if (psc->has_binding_map) {
        for (uint32_t k = 0u; k < psc->tex_slot_count && k < NVMTL_G1_MAX_TEX_SLOTS; k++) {
            const int is_samp = (psc->tex_slots[k].kind == NVMTL_G1_TEX_SLOT_KIND_SAMPLER) ? 1 : 0;
            if (is_samp != (want_sampler ? 1 : 0)) continue;
            const uint32_t mi = psc->tex_slots[k].metal_index;
            if (mi < cap) m |= (1u << mi);
        }
    } else if (want_sampler) {
        for (uint32_t i = 0u; i < psc->n_samplers && i < cap; i++) m |= (1u << i);
    } else {
        for (uint32_t i = 0u; i < psc->n_textures && i < cap; i++) m |= (1u << i);
    }
    return m & cap_bits;
}

/* Wave 18B (Item 272): build the Set-0 T#/S# descriptor table bytes for one draw's PS + texture/sampler
 * snapshot. Up to 8 T# + 8 S# in one Set-0 table (16 slots x 32B = 512B). Wave 15B (Item 264): table slot
 * order and the Metal [[texture(N)]] / [[sampler(N)]] indices come from the parsed AIR binding map, so
 * interleaved or sparse bindings pack exactly where the compiled shader loads them. Legacy synthetic hook
 * shaders keep the dense textures-then-samplers layout with Metal indices contiguous from slot 0.
 * Returns 0 on success (*table_bytes_out written), -1 fail-closed with *fail_mask_out / *fail_msg_out. */
static int g2_rt_build_set0_table(const nvmtl_g1_runtime_compiled_shader *psc,
                                  const nvmtl_g1_surface_desc *frag_tex,
                                  const uint32_t *frag_tex_fmt, uint32_t frag_tex_mask,
                                  const nvmtl_g1_sampler_desc *frag_samp,
                                  const uint32_t *frag_samp_compare, uint32_t frag_samp_mask,
                                  uint8_t *table_cpu, uint32_t table_cap,
                                  uint32_t *table_bytes_out,
                                  uint64_t *fail_mask_out, const char **fail_msg_out)
{
    if (!psc || !frag_tex || !frag_tex_fmt || !frag_samp || !frag_samp_compare ||
        !table_cpu || !table_bytes_out || !fail_mask_out || !fail_msg_out) {
        if (fail_mask_out) *fail_mask_out = NVMTL_G2_FB_NULL_OR_MALFORMED;
        if (fail_msg_out) *fail_msg_out = "Set-0 table build arguments invalid";
        return -1;
    }
    *fail_mask_out = NVMTL_G2_FB_NONE;
    *fail_msg_out = NULL;
    uint32_t n_tex_bound = 0u, n_samp_bound = 0u;
    for (uint32_t s = 0u; s < NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES; s++) {
        if ((frag_tex_mask & (1u << s)) != 0u) n_tex_bound++;
    }
    for (uint32_t s = 0u; s < NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS; s++) {
        if ((frag_samp_mask & (1u << s)) != 0u) n_samp_bound++;
    }
    if (!psc->has_textures || psc->n_textures < 1u ||
        psc->n_textures > NVMTL_G2_MAX_FRAG_TEXTURES ||
        psc->n_samplers > NVMTL_G2_MAX_FRAG_SAMPLERS ||
        psc->n_textures + psc->n_samplers > NVMTL_G2_RUNTIME_MAX_FRAG_SLOTS) {
        *fail_mask_out = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
        *fail_msg_out = "PS texture/sampler metadata unsupported (requires 1..8 textures + 0..8 samplers)";
        return -1;
    }
    const uint32_t n_slots = psc->n_textures + psc->n_samplers;
    nvmtl_g1_tex_slot_binding slot_map[NVMTL_G2_RUNTIME_MAX_FRAG_SLOTS];
    memset(slot_map, 0, sizeof slot_map);
    if (psc->has_binding_map) {
        if (psc->tex_slot_count != n_slots || psc->tex_slot_count > NVMTL_G2_RUNTIME_MAX_FRAG_SLOTS) {
            *fail_mask_out = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
            *fail_msg_out = "PS texture/sampler binding map is inconsistent";
            return -1;
        }
        uint32_t tex_decl_mask = 0u, samp_decl_mask = 0u;
        for (uint32_t k = 0u; k < n_slots; k++) {
            const uint32_t mi = psc->tex_slots[k].metal_index;
            const uint32_t kind = psc->tex_slots[k].kind;
            if (!g2_rt_tex_kind_admitted(kind)) {
                *fail_mask_out = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
                *fail_msg_out = "PS texture/sampler table slot kind is not admitted";
                return -1;
            }
            const uint32_t mi_cap = (kind == NVMTL_G1_TEX_SLOT_KIND_SAMPLER)
                                        ? NVMTL_G2_RUNTIME_MAX_FRAG_SAMPLERS
                                        : NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES;
            if (mi >= mi_cap) {
                *fail_mask_out = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
                *fail_msg_out = "PS texture/sampler Metal binding index exceeds the G2 slot limit";
                return -1;
            }
            if (kind != NVMTL_G1_TEX_SLOT_KIND_SAMPLER) tex_decl_mask |= (1u << mi);
            else samp_decl_mask |= (1u << mi);
            slot_map[k] = psc->tex_slots[k];
        }
        uint32_t nt = 0u, ns = 0u;
        for (uint32_t s = 0u; s < NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES; s++) {
            if ((tex_decl_mask & (1u << s)) != 0u) nt++;
            if ((samp_decl_mask & (1u << s)) != 0u) ns++;
        }
        if (nt != psc->n_textures || ns != psc->n_samplers) {
            *fail_mask_out = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
            *fail_msg_out = "PS texture/sampler binding map disagrees with compiled counts";
            return -1;
        }
        if (n_tex_bound != psc->n_textures || (frag_tex_mask & ~tex_decl_mask) != 0u) {
            *fail_mask_out = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
            *fail_msg_out = "textured PS requires exactly its declared fragment textures bound";
            return -1;
        }
        if (n_samp_bound > psc->n_samplers || (frag_samp_mask & ~samp_decl_mask) != 0u) {
            *fail_mask_out = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
            *fail_msg_out = "fragment sampler binding is not declared by the PS";
            return -1;
        }
    } else {
        if (n_tex_bound != psc->n_textures || n_samp_bound > psc->n_samplers) {
            *fail_mask_out = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
            *fail_msg_out = "textured PS requires all compiled fragment textures bound and at most n_samplers samplers";
            return -1;
        }
        for (uint32_t s = 0u; s < n_tex_bound; s++) {
            if ((frag_tex_mask & (1u << s)) == 0u) {
                *fail_mask_out = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
                *fail_msg_out = "fragment texture binding slots must be contiguous from slot 0";
                return -1;
            }
        }
        for (uint32_t s = 0u; s < n_samp_bound; s++) {
            if ((frag_samp_mask & (1u << s)) == 0u) {
                *fail_mask_out = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
                *fail_msg_out = "fragment sampler binding slots must be contiguous from slot 0";
                return -1;
            }
        }
        for (uint32_t t = 0u; t < psc->n_textures; t++) {
            slot_map[t].kind = NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D;
            slot_map[t].metal_index = t;
        }
        for (uint32_t j = 0u; j < psc->n_samplers; j++) {
            slot_map[psc->n_textures + j].kind = NVMTL_G1_TEX_SLOT_KIND_SAMPLER;
            slot_map[psc->n_textures + j].metal_index = j;
        }
    }
    const size_t table_bytes = (size_t)n_slots * NVMTL_GFX11_TEX_DESC_BYTES;
    if (table_bytes == 0u || table_bytes > (size_t)table_cap) {
        *fail_mask_out = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
        *fail_msg_out = "Set-0 table exceeds the staging slot";
        return -1;
    }
    memset(table_cpu, 0, table_bytes);
    for (uint32_t k = 0u; k < n_slots; k++) {
        const size_t off = (size_t)k * NVMTL_GFX11_TEX_DESC_BYTES;
        const uint32_t mi = slot_map[k].metal_index;
        if (slot_map[k].kind != NVMTL_G1_TEX_SLOT_KIND_SAMPLER) {
            uint32_t t_desc[8] = { 0u };
            const nvmtl_g1_surface_desc *ts = &frag_tex[mi];
            nvmtl_g1_exec_status tst;
            const uint32_t ov = frag_tex_fmt[mi];
            /* Wave 17 integration (Item 269): an explicit slice_stride_bytes supplied for a 2D-array
             * sampled texture must match the canonical linear pitch * height the T# encoder derives. */
            const uint32_t n_layers = ts->array_length ? ts->array_length : 1u;
            const int stride_ok = nvmtl_g2_tex_slice_stride_ok(n_layers, ts->row_pitch_bytes, ts->height,
                                                              ts->slice_stride_bytes);
            if (ov != 0u) {
                if (ts->tiling == NVMTL_G1_TILING_TILED_64KB_Z_X &&
                    (ov == (uint32_t)NVMTL_GFX11_TEX_FMT_D32_FLOAT ||
                     ov == (uint32_t)NVMTL_GFX11_TEX_FMT_D16_UNORM)) {
                    /* Wave 18A-4 (Item 270): private G2 SW_64KB_Z_X depth plane sampled through the
                     * explicit tiled-depth T# seam. Producer DB metadata is fixed (SW_MODE 24,
                     * pipe_bank_xor 0, ITERATE_256 1); only D32F/D16 are admitted here and every other
                     * tiled tiling/format stays fail-closed below. */
                    _Static_assert((uint32_t)NVMTL_G1_TILING_TILED_64KB_Z_X ==
                                       NVMTL_G1_EXEC_DEPTH_SW_64KB_Z_X,
                                   "tiled-depth tiling enum must carry SW_MODE 24");
                    nvmtl_g1_exec_tiled_depth_tex_desc_ex td;
                    memset(&td, 0, sizeof td);
                    td.vmid_b_va = ts->vmid_b_va;
                    td.alloc_bytes = ts->alloc_bytes;
                    td.width = ts->width;
                    td.height = ts->height;
                    td.mip_count = ts->mip_count;
                    td.array_length = ts->array_length;
                    td.sample_count = ts->sample_count;
                    td.tex_type = (uint32_t)ts->tex_type;
                    td.format = (nvmtl_gfx11_tex_format)ov;
                    td.depth_surface.sw_mode = NVMTL_G1_EXEC_DEPTH_SW_64KB_Z_X; /* 24 */
                    td.depth_surface.pipe_bank_xor = 0u;
                    td.depth_surface.db_iterate_256 = 1u;
                    td.mip_level = ts->mip_level;
                    td.slice = ts->slice;
                    tst = nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&td, t_desc);
                } else if (!stride_ok ||
                    (ts->tiling != NVMTL_G1_TILING_LINEAR_IOSURFACE &&
                     ts->tiling != NVMTL_G1_TILING_LINEAR_BUFFER)) {
                    tst = NVMTL_G1_EXEC_ERR_TEX_DESC;
                } else {
                    nvmtl_g1_exec_tex_desc_ex ex;
                    memset(&ex, 0, sizeof ex);
                    ex.vmid_b_va = ts->vmid_b_va;
                    ex.alloc_bytes = ts->alloc_bytes;
                    ex.width = ts->width;
                    ex.height = ts->height;
                    ex.row_pitch_bytes = ts->row_pitch_bytes;
                    ex.mip_count = ts->mip_count;
                    ex.array_length = ts->array_length;
                    ex.sample_count = ts->sample_count;
                    ex.tex_type = (uint32_t)ts->tex_type;
                    ex.format = (nvmtl_gfx11_tex_format)ov;
                    ex.tiling = (uint32_t)ts->tiling;
                    /* Wave 18C W18C-NM2 (Item 273): defense-in-depth — views with a nonzero slice/mip
                     * level must fail closed inside the T# encoder, never silently sample slice 0/mip 0. */
                    ex.mip_level = ts->mip_level;
                    ex.slice = ts->slice;
                    tst = nvmtl_g1_exec_encode_tex_desc_ex(&ex, t_desc);
                }
            } else {
                tst = stride_ok ? nvmtl_g1_exec_encode_tex_desc(ts, t_desc)
                                : NVMTL_G1_EXEC_ERR_TEX_DESC;
            }
            if (tst != NVMTL_G1_EXEC_OK) {
                static _Thread_local char g2_rt_tls_t_desc_err[512];
                (void)snprintf(g2_rt_tls_t_desc_err, sizeof g2_rt_tls_t_desc_err,
                               "fragment texture T# encode rejected slot=%u ov_fmt=%u tiling=%u %ux%u pitch=%u "
                               "array=%u alloc=%llu vmid_b=%d stride_ok=%d tex_type=%u slice=%u mip=%u",
                               mi, ov, (uint32_t)ts->tiling, ts->width, ts->height,
                               ts->row_pitch_bytes, ts->array_length,
                               (unsigned long long)ts->alloc_bytes,
                               ts->vmid_b_va != 0ull ? 1 : 0, stride_ok,
                               (uint32_t)ts->tex_type, ts->slice, ts->mip_level);
                g2_rt_tls_t_desc_err[sizeof g2_rt_tls_t_desc_err - 1u] = '\0';
                *fail_mask_out = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
                *fail_msg_out = g2_rt_tls_t_desc_err;
                return -1;
            }
            memcpy(table_cpu + off, t_desc, 32u);
        } else {
            uint32_t s_desc[4] = { 0u };
            nvmtl_g1_sampler_desc def_samp;
            const nvmtl_g1_sampler_desc *use = NULL;
            if ((frag_samp_mask & (1u << mi)) != 0u) {
                use = &frag_samp[mi];
            } else {
                memset(&def_samp, 0, sizeof def_samp);
                def_samp.min_filter = NVMTL_G1_FILTER_LINEAR;
                def_samp.mag_filter = NVMTL_G1_FILTER_LINEAR;
                def_samp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
                def_samp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
                def_samp.max_anisotropy = 1u;
                use = &def_samp;
            }
            if (nvmtl_g1_exec_encode_sampler_desc_ex(use, frag_samp_compare[mi], s_desc) != NVMTL_G1_EXEC_OK) {
                *fail_mask_out = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
                *fail_msg_out = "fragment sampler S# encode rejected";
                return -1;
            }
            memcpy(table_cpu + off, s_desc, 16u);
        }
    }
    *table_bytes_out = (uint32_t)table_bytes;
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
        /* Wave 17 W17-NM2: surface the exact structured capture sub-reasons in the refusal log/error.
         * Wave 18B (Item 272): when NVMTL_RENDER_G2_LOG=1, also run a read-only shadow compile diagnostic
         * so compile-level blockers behind the capture rejection are visible (never submits). */
        g2_rt_shadow_compile_diagnose(cap);
        char diag[384];
        nvmtl_g2_runtime_capture_format_diag(cap, diag, sizeof diag);
        (void)snprintf(g2_rt_tls_err_buf, sizeof g2_rt_tls_err_buf,
                       "capture marked ineligible %s", diag);
        g2_rt_tls_err_buf[sizeof g2_rt_tls_err_buf - 1u] = '\0';
        const int r = g2_rt_fail(cap->ineligible_mask, g2_rt_tls_err_buf);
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

    /* Wave 19 / Item 292: resolve deferred sampled-texture shape rejections against each draw's PS declared
     * texture slots before compilation. A bound texture the PS never declares (e.g. SceneKit's
     * !"air.arg_unused" texture2d_array bindings) is inert; a live declared slot keeps the historical
     * fail-closed UNSUPPORTED_TEXTURE / non2d_or_mip_tex verdict. Unknown AIR metadata stays all-live. */
    if (cap->tex_shape_deferred_mask != 0u) {
        const uint32_t frag_bits = (1u << NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES) - 1u;
        uint32_t live_tex_mask[NVMTL_G2_RUNTIME_MAX_PIPELINES];
        uint8_t live_tex_known[NVMTL_G2_RUNTIME_MAX_PIPELINES];
        memset(live_tex_known, 0, sizeof live_tex_known);
        for (uint32_t pidx = 0u; pidx < cap->n_pipes; pidx++) live_tex_mask[pidx] = frag_bits;
        for (uint32_t di = 0u; di < cap->draw_count; di++) {
            const uint32_t pidx = cap->draw_pipe_idx[di];
            if (pidx >= cap->n_pipes) continue;
            if (!live_tex_known[pidx]) {
                live_tex_known[pidx] = 1u;
                const g2_rt_pipeline *lpl = &cap->pipes[pidx];
                uint32_t tm = 0u, sm = 0u;
                char terr[160];
                terr[0] = '\0';
                if (lpl->ps_air && lpl->ps_air[0] &&
                    nvmtl_air_nir_parse_graphics_texture_usage(lpl->ps_air,
                                                               NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                                               &tm, &sm, terr, sizeof terr))
                    live_tex_mask[pidx] = tm & frag_bits;
            }
            const uint32_t bad_live = cap->tex_shape_deferred_mask &
                                      cap->draw_frag_tex_mask[di] & live_tex_mask[pidx];
            if (bad_live == 0u) continue;
            uint32_t sl = 0u;
            while (sl < NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES && (bad_live & (1u << sl)) == 0u) sl++;
            nvmtl_g2_runtime_capture *mcap = (nvmtl_g2_runtime_capture *)cap;
            if (sl < NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES) {
                mcap->tex_shape_valid = 1;
                mcap->tex_shape_slot = sl;
                mcap->tex_shape_type = mcap->tex_shape_deferred_type[sl];
                mcap->tex_shape_mips = mcap->tex_shape_deferred_mips[sl];
                mcap->tex_shape_array = mcap->tex_shape_deferred_array[sl];
                mcap->tex_shape_samples = mcap->tex_shape_deferred_samples[sl];
                mcap->tex_shape_format = mcap->tex_shape_deferred_format[sl];
            }
            g2_rt_capture_latch(mcap, NVMTL_G2_FB_UNSUPPORTED_TEXTURE, NVMTL_G2_CAP_DIAG_NON2D_OR_MIP_TEX);
            char diag[384];
            nvmtl_g2_runtime_capture_format_diag(cap, diag, sizeof diag);
            (void)snprintf(g2_rt_tls_err_buf, sizeof g2_rt_tls_err_buf,
                           "sampled texture shape rejected on live PS slot: %s", diag);
            g2_rt_tls_err_buf[sizeof g2_rt_tls_err_buf - 1u] = '\0';
            const int r = g2_rt_fail(cap->ineligible_mask, g2_rt_tls_err_buf);
            if (fail_mask_out) *fail_mask_out = g2_rt_last_fail_mask;
            return r;
        }
    }

    uint64_t fail_mask = NVMTL_G2_FB_NONE;
    const char *fail_msg = "G2 encode failure";
    nvmtl_g1_runtime_compiled_shader *vs_cs = NULL, *ps_cs = NULL;
    uint64_t *vs_isa_va = NULL, *ps_isa_va = NULL;
    int *pipe_used = NULL, *pipe_compiled = NULL;
    nvmtl_g2_draw_t *draws = NULL;
    const nvmtl_g1_runtime_compiled_shader **vs_ptrs = NULL;
    const nvmtl_g1_runtime_compiled_shader **ps_ptrs = NULL;
    uint64_t *draw_set0_va = NULL; /* Wave 18B: per-draw PS Set-0 table VA plan */
    /* Item 315 stage 3C: fresh committed pipeline shape per draw from the checked adapter. */
    nvmtl_g2_committed_shape *committed_shapes = NULL;

    /* ---- Attachments & fixed-function pass state ------------------------------------------------------------ */
    /* Wave 16 W16-NM2: MRT0..MRT3 with contiguous active attachments starting at RT0. */
    uint32_t n_att = 0u;
    int saw_gap = 0;
    for (uint32_t i = 0u; i < NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS; i++) {
        if (cap->has_color[i]) {
            if (i != n_att) saw_gap = 1;
            n_att = i + 1u;
        }
    }
    if (!cap->has_color[0] && n_att != 0u)
        return g2_rt_fail(NVMTL_G2_FB_NULL_OR_MALFORMED, "color attachment without attachment 0");
    if (saw_gap)
        return g2_rt_fail(NVMTL_G2_FB_NULL_OR_MALFORMED, "non-contiguous color attachment slot");
    if (cap->color_attachment_count > NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS || n_att == 0u ||
        n_att > NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS)
        return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_MRT, "G2 runtime requires 1..4 color attachments");
    if (cap->color_attachment_count != 0u && cap->color_attachment_count != n_att)
        return g2_rt_fail(NVMTL_G2_FB_NULL_OR_MALFORMED, "color attachment count mismatch");
    if (pd->color_attachment_count > NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS)
        return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_MRT, "pipeline declares >4 color attachments");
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
    /* Wave 14C fix #1 (Item 254): GFX11 MSAA color has no FMASK/CMASK and must use a tiled addrlib
     * surface (SW_64KB_R_X/S_X/D_X) read through an SQ_RSRC_IMG_2D_MSAA T# (TYPE=14). G2 only models
     * 1x SW_LINEAR 2D surfaces and has no addrlib MSAA pitch/slice/epitch geometry, so every MSAA
     * sample_count fails closed to RADV. A 4x -> 1x resolve keeps the UNSUPPORTED_RESOLVE (0x800)
     * fallback mask that already passed 4096/4096 on the 780M with 0 faults in Wave 12/13. */
    if (sc != 1u) {
        int wants_resolve = 0;
        for (uint32_t i = 0u; i < n_att; i++) {
            const nvmtl_g2_runtime_color_attachment *ca = &cap->color[i];
            if (ca->has_resolve ||
                ca->store_action == NVMTL_G2_MTL_STORE_MULTISAMPLE_RESOLVE ||
                ca->store_action == NVMTL_G2_MTL_STORE_STORE_AND_MULTISAMPLE_RESOLVE)
                wants_resolve = 1;
        }
        return g2_rt_fail(wants_resolve ? NVMTL_G2_FB_UNSUPPORTED_RESOLVE : NVMTL_G2_FB_UNSUPPORTED_MSAA,
                          wants_resolve
                              ? "4x MSAA resolve requires tiled GFX11 MSAA surface geometry (SW_64KB_R_X + SQ_RSRC_IMG_2D_MSAA); native linear G2 fails closed to RADV"
                              : "GFX11 MSAA requires tiled surface geometry; native linear G2 fails closed to RADV");
    }
    pass.sample_count = sc;
    uint32_t color_clear_mask = 0u;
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
        nvmtl_g2_blend_state_t bstate;
        if (g2_rt_map_blend_state(pd, i, &bstate) != 0)
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "unsupported color blend state");

        pass.color_targets[i].gpu_va = ca->gpu_va;
        pass.color_targets[i].width = ca->width;
        pass.color_targets[i].height = ca->height;
        pass.color_targets[i].pitch_bytes = ca->pitch_bytes;
        pass.color_targets[i].format = cf;
        pass.color_targets[i].blend = blend;
        pass.color_targets[i].has_blend_state = 1;
        pass.color_targets[i].blend_state = bstate;
        pass.color_targets[i].write_mask = (uint8_t)g2_mask;
        pass.color_targets[i].sample_count = sc;

        if (ca->load_action == NVMTL_G2_MTL_LOAD_CLEAR) {
            for (int k = 0; k < 4; k++) {
                if (!isfinite(ca->clear_color[k]))
                    return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_CLEAR, "non-finite color clear value");
            }
            if (sc != 1u)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_CLEAR, "MSAA color clear unsupported");
            nvmtl_gfx11_rt_format g0chk;
            uint32_t g0spi;
            if (g2_rt_map_g0_format(ca->format, &g0chk, &g0spi) != 0)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_CLEAR, "color clear format unsupported");
            color_clear_mask |= (1u << i);
            need_any_clear = 1;
        }

        const int want_resolve = (ca->has_resolve != 0) ||
                                 ca->store_action == NVMTL_G2_MTL_STORE_MULTISAMPLE_RESOLVE ||
                                 ca->store_action == NVMTL_G2_MTL_STORE_STORE_AND_MULTISAMPLE_RESOLVE;
        if (want_resolve) {
            if (i != 0u)
                return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_RESOLVE, "MRT1 resolve unsupported (RT0 only)");
            /* Wave 14C fix #1: sc is 1 here (4x already failed closed above); a resolve store
             * action on a 1x source is invalid and keeps the pre-Wave-14 UNSUPPORTED_MSAA mask. */
            return g2_rt_fail(NVMTL_G2_FB_UNSUPPORTED_MSAA, "resolve action requires 4x MSAA source");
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
        if (n_att > 0u && (da->width != rt_w || da->height != rt_h)) {
            /* Wave 17 W17-NM2: log the exact depth WxH vs color WxH on the dims mismatch. */
            (void)snprintf(g2_rt_tls_err_buf, sizeof g2_rt_tls_err_buf,
                           "depth attachment dims mismatch color (depth=%ux%u color=%ux%u)",
                           da->width, da->height, rt_w, rt_h);
            g2_rt_tls_err_buf[sizeof g2_rt_tls_err_buf - 1u] = '\0';
            return g2_rt_fail(NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR, g2_rt_tls_err_buf);
        }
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
    /* Wave 15 W15-NM2: pass-level blend constants reflect draw 0; per-draw deltas follow. */
    if (cap->draw_fixed[0].has_blend_color) {
        pass.has_blend_color = 1;
        memcpy(pass.blend_color, cap->draw_fixed[0].blend_color, sizeof pass.blend_color);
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
    free(draws); free(vs_ptrs); free(ps_ptrs);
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
        const void *vs_fc = pl->fc_vs_count > 0u ? pl->fc_vs_copy : pl->fc_specs_copy;
        const uint32_t vs_fc_n = pl->fc_vs_count > 0u ? pl->fc_vs_count : pl->fc_specs_count;
        const void *ps_fc = pl->fc_ps_count > 0u ? pl->fc_ps_copy : pl->fc_specs_copy;
        const uint32_t ps_fc_n = pl->fc_ps_count > 0u ? pl->fc_ps_count : pl->fc_specs_count;
        const int vs_rc = vs_fc_n > 0u
            ? nvmtl_g2_runtime_compile_graphics_air_fc(pl->vs_air, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                       vs_fc, vs_fc_n, &vs_cs[pidx])
            : nvmtl_g2_runtime_compile_graphics_air(pl->vs_air, NULLARC_AIR_NIR_STAGE_VERTEX, &vs_cs[pidx]);
        if (vs_rc != 0) {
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
        const int ps_rc = ps_fc_n > 0u
            ? nvmtl_g2_runtime_compile_graphics_air_fc(pl->ps_air, NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                                       ps_fc, ps_fc_n, &ps_cs[pidx])
            : nvmtl_g2_runtime_compile_graphics_air(pl->ps_air, NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps_cs[pidx]);
        if (ps_rc != 0) {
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

    /* ---- Item 315 stage 3C: fresh checked pipeline shape commit from real captured producers ----------------
     * Early preflight above already retained every legacy early check (attachments, load/store, 4x MSAA gates,
     * VA/backing/geometry, compile and descriptor invariants). Now that the matching compiled Graphics ABI v2
     * VS/PS metadata exists, build+commit one fresh shape per draw through the production adapter and consume
     * the committed values for pass/draw construction and eligibility before any ISA registration or emission.
     * Any rejection (including a malformed/unknown context) fails closed with zero submissions. */
    committed_shapes = (nvmtl_g2_committed_shape *)calloc(cap->draw_count, sizeof *committed_shapes);
    if (!committed_shapes) {
        fail_mask = NVMTL_G2_FB_NULL_OR_MALFORMED;
        fail_msg = "committed shape array allocation failed";
        goto fail;
    }
    max_scratch = 0u;
    for (uint32_t i = 0u; i < cap->draw_count; i++) {
        const uint32_t pidx = cap->draw_pipe_idx[i];
        if (pidx >= cap->n_pipes || !pipe_compiled[pidx]) {
            fail_mask = NVMTL_G2_FB_SHADER_COMPILE_REJECT;
            fail_msg = "draw references an uncompiled pipeline";
            goto fail;
        }
        /* Preserve the legacy per-draw fixed-state checks and their fallback mask/error precedence
         * before the definitive committed-shape gate. */
        {
            const g2_rt_fixed_snapshot *fx = &cap->draw_fixed[i];
            nvmtl_g2_draw_state_t legacy_st;
            memset(&legacy_st, 0, sizeof legacy_st);
            const char *smsg = NULL;
            if (g2_rt_cull_from_raw(fx->cull_mode, &legacy_st.raster, &smsg) != 0 ||
                g2_rt_winding_from_raw(fx->front_face_winding, &legacy_st.raster, &smsg) != 0 ||
                g2_rt_convert_ds(&fx->ds, fx->depth_clip_mode, g2df, has_depth_att,
                                 &legacy_st.depth_stencil, &smsg) != 0) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                fail_msg = smsg ? smsg : "unsupported per-draw state";
                goto fail;
            }
        }
        uint64_t shape_fb = NVMTL_G2_FB_NONE;
        nvmtl_g2_committed_shape_init(&committed_shapes[i]);
        if (g2_rt_commit_shape_for_draw(cap, i, &vs_cs[pidx], &ps_cs[pidx],
                                        &committed_shapes[i], &shape_fb) != 0) {
            fail_mask = shape_fb ? shape_fb : NVMTL_G2_FB_INVARIANT_REJECT;
            fail_msg = g2_rt_tls_err_buf;
            goto fail;
        }
        if (!g2_rt_committed_shape_usable(&committed_shapes[i].shape, n_att)) {
            fail_mask = NVMTL_G2_FB_INVARIANT_REJECT;
            fail_msg = "committed G2 pipeline shape failed pre-construction validation";
            goto fail;
        }
        if (committed_shapes[i].shape.scratch_bytes_per_wave > max_scratch)
            max_scratch = committed_shapes[i].shape.scratch_bytes_per_wave;
    }

    /* Apply committed shape pass state before encoding. Attachment geometry/VA/backing fields stay from the
     * legacy preflight above; all shape-owned pass state (formats, blend, write mask, depth/stencil, raster) is
     * overwritten from the freshly committed draw-0 shape. */
    {
        const nvmtl_g2_pipeline_shape *s0 = &committed_shapes[0].shape;
        if ((has_depth_att != 0) != (s0->depth.depth_format != NVMTL_G2_SHAPE_DEPTH_FMT_NONE) ||
            (has_depth_att && s0->depth.depth_format != (uint32_t)g2df)) {
            fail_mask = NVMTL_G2_FB_INVARIANT_REJECT;
            fail_msg = "committed G2 shape depth format disagrees with captured attachment";
            goto fail;
        }
        for (uint32_t ci = 0u; ci < n_att; ci++) {
            if (s0->color[ci].format != (uint32_t)g2_rt_map_color_format(cap->color[ci].format)) {
                fail_mask = NVMTL_G2_FB_INVARIANT_REJECT;
                fail_msg = "committed G2 shape color format disagrees with captured attachment";
                goto fail;
            }
        }
        pass.sample_count = s0->sample_count;
        for (uint32_t ci = 0u; ci < n_att; ci++) {
            const nvmtl_g2_pipeline_shape_color *sc0 = &s0->color[ci];
            pass.color_targets[ci].format = (nvmtl_g2_color_format_t)sc0->format;
            pass.color_targets[ci].blend = (nvmtl_g2_blend_mode_t)sc0->blend_mode;
            g2_rt_shape_blend_state(sc0, &pass.color_targets[ci].blend_state);
            pass.color_targets[ci].has_blend_state = 1;
            pass.color_targets[ci].write_mask = (uint8_t)sc0->write_mask;
            pass.color_targets[ci].sample_count = s0->sample_count;
        }
        if (has_depth_att) {
            const uint32_t sformat = s0->depth.depth_format;
            pass.depth_target.format = (nvmtl_g2_depth_format_t)sformat;
            pass.depth_target.stencil_gpu_va = (sformat == NVMTL_G2_SHAPE_DEPTH_FMT_D32F_S8)
                                                   ? cap->depth.stencil_gpu_va : 0ull;
            pass.depth_target.s_sw_mode = (sformat == NVMTL_G2_SHAPE_DEPTH_FMT_D32F_S8)
                                              ? NVMTL_G2_ADDR_SW_64KB_Z_X : 0u;
            pass.depth_target.sample_count = s0->sample_count;
        }
        g2_rt_shape_depth_state(&s0->depth, &pass.depth_stencil);
        g2_rt_shape_raster_state(s0, &pass.raster);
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

    /* ---- Wave 7C / P10-3b + Wave 18B (Item 272): per-draw fragment texture/sampler Set-0 T#/S# tables --- */
    if (cap->frag_tex_oob || cap->frag_samp_oob) {
        fail_mask = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
        fail_msg = "fragment texture/sampler slot index out of bounds";
        goto fail;
    }
    const uint32_t draw_count = cap->draw_count;
    /* Per-draw 64B-aligned Set-0 table plan: allocate distinct tables inside the pass's Set-0 staging slot
     * for draws whose PS + texture/sampler snapshot differs from the pass default. Identical states share one
     * table (so single-state passes keep the historical table size). */
    draw_set0_va = (uint64_t *)calloc(draw_count ? draw_count : 1u, sizeof(uint64_t));
    if (!draw_set0_va) {
        fail_mask = NVMTL_G2_FB_NULL_OR_MALFORMED;
        fail_msg = "per-draw Set-0 table plan allocation failed";
        goto fail;
    }
    uint32_t pass_n_samp_min = UINT32_MAX;
    int any_textured = 0;
    {
        uint8_t cand[NVMTL_G2_RUNTIME_MAX_FRAG_SLOTS * NVMTL_GFX11_TEX_DESC_BYTES];
        struct { uint32_t off; uint32_t bytes; } built[NVMTL_G2_MAX_DRAWS];
        uint32_t n_built = 0u;
        size_t cursor = 0u;
        uint64_t pass_table_va = 0ull;
        for (uint32_t i = 0u; i < draw_count; i++) {
            const uint32_t pidx = cap->draw_pipe_idx[i];
            if (pidx >= cap->n_pipes || !pipe_compiled[pidx]) {
                fail_mask = NVMTL_G2_FB_SHADER_COMPILE_REJECT;
                fail_msg = "draw references an uncompiled pipeline";
                goto fail;
            }
            const nvmtl_g1_runtime_compiled_shader *psc = &ps_cs[pidx];
            if (!psc->has_textures) continue;
            any_textured = 1;
            if (psc->n_samplers < pass_n_samp_min) pass_n_samp_min = psc->n_samplers;
            uint32_t tbytes = 0u;
            uint64_t fmask = NVMTL_G2_FB_NONE;
            const char *fmsg = NULL;
            /* Wave 19 / Item 292: Metal semantics prune bound-but-undeclared texture/sampler slots
             * (e.g. SceneKit unused texture args); only slots the compiled PS declares enter Set-0. */
            const uint32_t eff_tex_mask = cap->draw_frag_tex_mask[i] &
                                          g2_rt_compiled_live_slot_mask(psc, 0);
            const uint32_t eff_samp_mask = cap->draw_frag_samp_mask[i] &
                                           g2_rt_compiled_live_slot_mask(psc, 1);
            if (g2_rt_build_set0_table(psc, cap->draw_frag_tex[i], cap->draw_frag_tex_fmt[i],
                                       eff_tex_mask, cap->draw_frag_samp[i],
                                       cap->draw_frag_samp_compare[i], eff_samp_mask,
                                       cand, (uint32_t)sizeof cand, &tbytes, &fmask, &fmsg) != 0) {
                fail_mask = fmask ? fmask : NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
                fail_msg = fmsg ? fmsg : "Set-0 table build failed";
                goto fail;
            }
            if (io->set0_va == 0ull || (io->set0_va & 63ull) != 0ull ||
                (uint32_t)(io->set0_va >> 32) != NVMTL_PM4_DESC_PTR_HIGH ||
                !io->set0_cpu_buf || io->set0_cap < 64u || io->set0_cap < tbytes) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
                fail_msg = "textured G2 pass requires a 64B-aligned high-window Set-0 staging slot sized for all slots";
                goto fail;
            }
            uint32_t reuse_off = UINT32_MAX;
            for (uint32_t t = 0u; t < n_built; t++) {
                if (built[t].bytes == tbytes &&
                    memcmp((const uint8_t *)io->set0_cpu_buf + built[t].off, cand, tbytes) == 0) {
                    reuse_off = built[t].off;
                    break;
                }
            }
            if (reuse_off == UINT32_MAX) {
                const size_t off = (cursor + 63u) & ~(size_t)63u;
                if (off + (size_t)tbytes > io->set0_cap || off > (size_t)UINT32_MAX ||
                    n_built >= NVMTL_G2_MAX_DRAWS) {
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
                    fail_msg = "Set-0 staging capacity exceeded by per-draw descriptor tables";
                    goto fail;
                }
                memcpy((uint8_t *)io->set0_cpu_buf + off, cand, tbytes);
                built[n_built].off = (uint32_t)off;
                built[n_built].bytes = tbytes;
                n_built++;
                cursor = off + (size_t)tbytes;
                reuse_off = (uint32_t)off;
            }
            const uint64_t tva = io->set0_va + (uint64_t)reuse_off;
            draw_set0_va[i] = tva;
            if (pass_table_va == 0ull) pass_table_va = tva;
        }
        if (any_textured) {
            if (!ps_texc || !ps_texc->has_textures) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_TEXTURE;
                fail_msg = "textured draw lacks compiled PS texture metadata";
                goto fail;
            }
            pass.n_frag_textures = ps_texc->n_textures;
            pass.n_frag_samplers = (pass_n_samp_min == UINT32_MAX) ? 0u : pass_n_samp_min;
            pass.set0_table_va = pass_table_va;
            res_out->set0_bytes_written = (uint32_t)((cursor + 63u) & ~(size_t)63u);
            res_out->draw_ps_desc_table_count = n_built;
            for (uint32_t i = 0u; i < draw_count && i < NVMTL_G2_MAX_DRAWS; i++)
                res_out->draw_ps_desc_table_va[i] = draw_set0_va[i];
        }
    }

    /* ---- Per-draw descriptors -------------------------------------------------------------------------------- */
    draws = (nvmtl_g2_draw_t *)calloc(NVMTL_G2_MAX_DRAWS, sizeof(nvmtl_g2_draw_t));
    vs_ptrs = (const nvmtl_g1_runtime_compiled_shader **)calloc(NVMTL_G2_MAX_DRAWS, sizeof(*vs_ptrs));
    ps_ptrs = (const nvmtl_g1_runtime_compiled_shader **)calloc(NVMTL_G2_MAX_DRAWS, sizeof(*ps_ptrs));
    if (!draws || !vs_ptrs || !ps_ptrs) {
        fail_mask = NVMTL_G2_FB_NULL_OR_MALFORMED;
        fail_msg = "per-draw descriptor allocation failed";
        goto fail;
    }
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
        const g2_rt_pipeline *pl = &cap->pipes[pidx];
        /* Item 315 stage 3C: this draw's freshly committed checked shape drives construction. */
        const nvmtl_g2_pipeline_shape *shape = &committed_shapes[i].shape;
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

        /* Per-draw dynamic state. Shape-covered raster/depth-stencil/blend/write-mask values come from the
         * freshly committed shape; viewport/scissor and dynamic blend constants remain capture snapshot state. */
        nvmtl_g2_draw_state_t st;
        memset(&st, 0, sizeof st);
        const char *smsg = NULL;
        if (g2_rt_viewport_scissor_from_fixed(cap, rt_w, rt_h, i, &st, &smsg) != 0) {
            fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
            fail_msg = smsg ? smsg : "unsupported per-draw state";
            goto fail;
        }
        g2_rt_shape_raster_state(shape, &st.raster);
        g2_rt_shape_depth_state(&shape->depth, &st.depth_stencil);
        st.has_blend_color = cap->draw_fixed[i].has_blend_color ? 1 : 0;
        memcpy(st.blend_color, cap->draw_fixed[i].blend_color, sizeof st.blend_color);
        for (uint32_t m = 0u; m < NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS; m++) {
            const nvmtl_g2_pipeline_shape_color *sc = &shape->color[m];
            st.write_mask[m] = (uint8_t)sc->write_mask;
            st.blend[m] = (nvmtl_g2_blend_mode_t)sc->blend_mode;
            g2_rt_shape_blend_state(sc, &st.blend_state[m]);
            st.has_blend_state[m] = 1;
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
                memcmp(prev_state.write_mask, st.write_mask, sizeof st.write_mask) != 0 ||
                memcmp(prev_state.blend_state, st.blend_state, sizeof st.blend_state) != 0 ||
                memcmp(prev_state.has_blend_state, st.has_blend_state, sizeof st.has_blend_state) != 0 ||
                prev_state.has_blend_color != st.has_blend_color ||
                memcmp(prev_state.blend_color, st.blend_color, sizeof st.blend_color) != 0)
                state_switches++;
        }
        prev_state = st;

        /* VS/PS buffer BDAs. Wave 15B (Item 264) + Wave 18B (Item 272): sparse Metal [[buffer(N)]] indices
         * come from the parsed AIR binding map and map to compact G2 BDA slots 0..n-1 (buffer_vas[b]);
         * legacy synthetic hook shaders keep the dense identity mapping [0..n_buffers-1]. Bound-but-
         * undeclared Metal slots are pruned (ignored), matching Metal semantics.
         * Item 285: explicit !"air.arg_unused" declared slots stay dense (compiled layout counts them) but are
         * never required, never validated (no Private mirror refusal/DESYNC latch) and never use a bound slot's
         * BDA; they receive a safe aligned placeholder BDA from a validated live slot or attachment target.
         * Missing/malformed/ambiguous usage metadata stays live (mask bit 0). */
        const uint32_t vs_nb = shape->vs.n_buffers;
        const uint32_t ps_nb = shape->ps.n_buffers;
        if (vs_nb > NVMTL_G2_MAX_BUFFER_SLOTS || ps_nb > NVMTL_G2_MAX_BUFFER_SLOTS) {
            fail_mask = NVMTL_G2_FB_INVARIANT_REJECT;
            fail_msg = "committed shape buffer BDAs exceed the G2 slot limit";
            goto fail;
        }
        const uint32_t vs_mask = cap->draw_vs_buf_mask[i];
        const uint32_t ps_mask = cap->draw_ps_buf_mask[i];
        /* Preserve the legacy compiled unused-mask mirror as a consistency check; construction consumes
         * the freshly committed shape mask (equal to the compiled map for real producer metadata). */
        const uint32_t vs_unused_raw = vsc->has_binding_map ? vsc->buffer_unused_mask : 0u;
        const uint32_t ps_unused_raw = psc->has_binding_map ? psc->buffer_unused_mask : 0u;
        const uint32_t vs_unused = shape->vs.buffer_unused_mask;
        const uint32_t ps_unused = shape->ps.buffer_unused_mask;
        const uint32_t vs_unused_legacy = (vs_nb >= 32u) ? vs_unused_raw
                                                         : (vs_unused_raw & ((1u << vs_nb) - 1u));
        const uint32_t ps_unused_legacy = (ps_nb >= 32u) ? ps_unused_raw
                                                         : (ps_unused_raw & ((1u << ps_nb) - 1u));
        if (vs_unused != vs_unused_legacy || ps_unused != ps_unused_legacy) {
            fail_mask = NVMTL_G2_FB_INVARIANT_REJECT;
            fail_msg = "committed shape buffer unused mask disagrees with compiled metadata";
            goto fail;
        }
        const char *uerr = NULL;
        if (!g2_rt_check_capture_usage(pl, 0, vsc, &uerr) ||
            !g2_rt_check_capture_usage(pl, 1, psc, &uerr)) {
            fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
            fail_msg = uerr ? uerr : "buffer usage metadata disagrees with the compiled layout";
            goto fail;
        }
        uint32_t vs_decl[NVMTL_G2_MAX_BUFFER_SLOTS];
        uint32_t ps_decl[NVMTL_G2_MAX_BUFFER_SLOTS];
        uint64_t vs_live_va = 0ull, ps_live_va = 0ull;
        int vs_have_live = 0, ps_have_live = 0;
        for (uint32_t b = 0u; b < vs_nb; b++) {
            const uint32_t slot = shape->vs.buffer_binding[b];
            if (slot >= NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                fail_msg = "VS buffer binding index exceeds the Metal buffer range 0..31";
                goto fail;
            }
            vs_decl[b] = slot;
            if ((vs_unused & (1u << b)) != 0u) continue;   /* explicit unused declared slot: never required/validated */
            if ((vs_mask & (1u << slot)) == 0u) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                (void)snprintf(g2_rt_tls_err_buf, sizeof g2_rt_tls_err_buf,
                               "missing declared VS buffer BDA (slot=%u metal_index=%u vs_mask=0x%08x "
                               "unused_mask=0x%08x n_buf=%u)",
                               b, slot, vs_mask, vs_unused, vs_nb);
                g2_rt_tls_err_buf[sizeof g2_rt_tls_err_buf - 1u] = '\0';
                fail_msg = g2_rt_tls_err_buf;
                goto fail;
            }
            const g2_rt_buf_slot *vb = &cap->draw_vs_bufs[i][slot];
            const char *berr = NULL;
            if (!g2_rt_slot_native_backing_ok(vb, "VS", slot, &berr)) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                fail_msg = berr ? berr : "VS buffer binding lacks valid aligned native VMID B backing";
                goto fail;
            }
            if (!vs_have_live) { vs_live_va = vb->va_b; vs_have_live = 1; }
        }
        for (uint32_t b = 0u; b < ps_nb; b++) {
            const uint32_t slot = shape->ps.buffer_binding[b];
            if (slot >= NVMTL_G2_RUNTIME_MAX_FRAGMENT_BUFFERS) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                fail_msg = "PS buffer binding index exceeds the Metal buffer range 0..31";
                goto fail;
            }
            ps_decl[b] = slot;
            if ((ps_unused & (1u << b)) != 0u) continue;   /* explicit unused declared slot: never required/validated */
            if ((ps_mask & (1u << slot)) == 0u) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                (void)snprintf(g2_rt_tls_err_buf, sizeof g2_rt_tls_err_buf,
                               "missing declared PS buffer BDA (slot=%u metal_index=%u ps_mask=0x%08x "
                               "unused_mask=0x%08x n_buf=%u)",
                               b, slot, ps_mask, ps_unused, ps_nb);
                g2_rt_tls_err_buf[sizeof g2_rt_tls_err_buf - 1u] = '\0';
                fail_msg = g2_rt_tls_err_buf;
                goto fail;
            }
            const g2_rt_buf_slot *fb = &cap->draw_ps_bufs[i][slot];
            const char *berr = NULL;
            if (!g2_rt_slot_native_backing_ok(fb, "PS", slot, &berr)) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                fail_msg = berr ? berr : "PS buffer binding lacks valid aligned native VMID B backing";
                goto fail;
            }
            if (!ps_have_live) { ps_live_va = fb->va_b; ps_have_live = 1; }
        }
        /* Safe placeholder BDA for explicit unused slots: a validated live buffer VA from the same stage
         * first, then the other stage's validated live buffer VA, then a validated attachment target VA.
         * Never a zero/unbacked VA and never an invalid Private binding's VA. */
        uint64_t safe_attachment_va = 0ull;
        if (pass.color_target_count > 0u)
            safe_attachment_va = pass.color_targets[0].gpu_va;
        if (safe_attachment_va == 0ull && cap->has_depth)
            safe_attachment_va = cap->depth.z_gpu_va;
        if (safe_attachment_va == 0ull && cap->has_depth)
            safe_attachment_va = cap->depth.stencil_gpu_va;
        const uint64_t vs_safe_va = vs_have_live ? vs_live_va
                                  : (ps_have_live ? ps_live_va : safe_attachment_va);
        const uint64_t ps_safe_va = ps_have_live ? ps_live_va
                                  : (vs_have_live ? vs_live_va : safe_attachment_va);
        if (vs_safe_va == 0ull || ps_safe_va == 0ull ||
            !g2_rt_va_aligned(vs_safe_va, 4u) || !g2_rt_va_aligned(ps_safe_va, 4u)) {
            fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
            fail_msg = "no safe placeholder BDA available for unused buffer slot";
            goto fail;
        }
        memset(d->vs.buffer_vas, 0, sizeof d->vs.buffer_vas);
        d->vs.n_buffers = vs_nb;
        for (uint32_t b = 0u; b < vs_nb; b++) {
            if ((vs_unused & (1u << b)) != 0u)
                d->vs.buffer_vas[b] = vs_safe_va;
            else
                d->vs.buffer_vas[b] = cap->draw_vs_bufs[i][vs_decl[b]].va_b;
        }
        d->vs.ubo_va = (vs_nb > 0u) ? d->vs.buffer_vas[0] : 0ull;
        const int has_vdesc = shape->has_vertex_descriptor ? 1 : 0;
        /* Compact slot remap for vertex-descriptor layouts is precomputed and validated by the committed
         * shape (`metal_slot[0..30]` / `vertex_layouts[]`): attributes first, then VS declared non-unused
         * buffers in dense order. Verify the committed mapping is usable before consuming it. */
        if (has_vdesc) {
            for (uint32_t a = 0u; a < shape->vertex_attr_count; a++) {
                if (shape->vertex_attrs[a].slot >= NVMTL_G2_MAX_BUFFER_SLOTS) {
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                    fail_msg = "vertex descriptor + VS buffer bindings exceed 8 distinct Metal buffer slots";
                    goto fail;
                }
            }
            for (uint32_t b = 0u; b < vs_nb; b++) {
                if ((vs_unused & (1u << b)) != 0u) continue; /* unused arg owns no vertex layout */
                const uint32_t m = shape->vs.buffer_binding[b];
                if (m >= NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS ||
                    shape->metal_slot[m] >= NVMTL_G2_MAX_BUFFER_SLOTS) {
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                    fail_msg = "vertex descriptor + VS buffer bindings exceed 8 distinct Metal buffer slots";
                    goto fail;
                }
            }
        }
        if (!has_vdesc && vs_nb > 0u && (vs_unused & 1u) == 0u) {
            const uint32_t slot0 = vs_decl[0];
            const g2_rt_buf_slot *vb0 = &cap->draw_vs_bufs[i][slot0];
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

        /* PS buffer BDAs (same sparse [[buffer(N)]] mapping as VS; bound-but-undeclared slots are pruned;
         * !"air.arg_unused" slots keep a dense compiled slot but require no live Metal binding). */
        memset(d->ps.buffer_vas, 0, sizeof d->ps.buffer_vas);
        d->ps.n_buffers = ps_nb;
        for (uint32_t b = 0u; b < ps_nb; b++) {
            if ((ps_unused & (1u << b)) != 0u)
                d->ps.buffer_vas[b] = ps_safe_va;
            else
                d->ps.buffer_vas[b] = cap->draw_ps_bufs[i][ps_decl[b]].va_b;
        }
        d->ps.ubo_va = (ps_nb > 0u) ? d->ps.buffer_vas[0] : 0ull;
        d->ps_uses_textures = shape->ps.has_textures ? 1 : 0;
#ifdef NVMTL_G2_DRAW_HAS_PS_DESC_TABLE
        /* Track A per-draw Set-0 table override: 0/0 keeps the pass-level pass->set0_table_va. */
        d->ps_desc_table_va = draw_set0_va ? draw_set0_va[i] : 0ull;
        d->ps_desc_table_dirty = (d->ps_desc_table_va != 0ull &&
                                  d->ps_desc_table_va != pass.set0_table_va) ? 1u : 0u;
#endif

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
            if (dd->ibo_is_managed) {
                if (!dd->ibo_managed_mirror) {
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                    fail_msg = "index buffer managed binding lacks valid aligned native VMID B backing "
                               "(G2 managed snapshot mirror absent)";
                    goto fail;
                }
                if (!dd->ibo_native_buf) {
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                    fail_msg = "index buffer lacks native VMID B backing";
                    goto fail;
                }
                const nvmtl_g2_mmirror_status mst = g2_rt_managed_slice_validate(
                    (nvmtl_g2_mmirror *)dd->ibo_managed_mirror, dd->ibo_va_b,
                    dd->ibo_buf_size, dd->ibo_offset);
                if (mst != NVMTL_G2_MMIRROR_OK) {
                    (void)snprintf(g2_rt_tls_err_buf, sizeof g2_rt_tls_err_buf,
                                   "index managed buffer mirror refused: %s (offset=%llu size=%llu)",
                                   nvmtl_g2_mmirror_status_name(mst),
                                   (unsigned long long)dd->ibo_offset,
                                   (unsigned long long)dd->ibo_buf_size);
                    g2_rt_tls_err_buf[sizeof g2_rt_tls_err_buf - 1u] = '\0';
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                    fail_msg = g2_rt_tls_err_buf;
                    goto fail;
                }
            } else if (!dd->ibo_native_buf) {
                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "index buffer lacks native VMID B backing"; goto fail;
            }
            if (dd->ibo_is_private) {
                if (!dd->ibo_private_mirror) {
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                    fail_msg = "index buffer private binding lacks valid aligned native VMID B backing "
                               "(G2 private mirror absent)";
                    goto fail;
                }
                const nvmtl_g2_pmirror_status pst = g2_rt_private_slice_validate(
                    (nvmtl_g2_pmirror *)dd->ibo_private_mirror, dd->ibo_va_b,
                    dd->ibo_buf_size, dd->ibo_offset);
                if (pst != NVMTL_G2_PMIRROR_OK) {
                    (void)snprintf(g2_rt_tls_err_buf, sizeof g2_rt_tls_err_buf,
                                   "index private buffer mirror refused: %s (offset=%llu size=%llu)",
                                   nvmtl_g2_pmirror_status_name(pst),
                                   (unsigned long long)dd->ibo_offset,
                                   (unsigned long long)dd->ibo_buf_size);
                    g2_rt_tls_err_buf[sizeof g2_rt_tls_err_buf - 1u] = '\0';
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                    fail_msg = g2_rt_tls_err_buf;
                    goto fail;
                }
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
            if (shape->vertex_attr_count != pdi->vertex_attr_count ||
                shape->vertex_attr_count > NVMTL_G2_MAX_VBOS ||
                shape->vertex_layout_count > NVMTL_G2_MAX_BUFFER_SLOTS) {
                fail_mask = NVMTL_G2_FB_INVARIANT_REJECT;
                fail_msg = "committed shape vertex descriptor disagrees with the captured descriptor";
                goto fail;
            }
            uint32_t shape_layout_of[NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS];
            for (uint32_t m = 0u; m < NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS; m++)
                shape_layout_of[m] = UINT32_MAX;
            for (uint32_t l = 0u; l < shape->vertex_layout_count; l++) {
                const uint32_t m = shape->vertex_layouts[l].metal_buffer_index;
                if (m >= NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS) {
                    fail_mask = NVMTL_G2_FB_INVARIANT_REJECT;
                    fail_msg = "committed shape vertex layout buffer index out of range";
                    goto fail;
                }
                shape_layout_of[m] = l;
            }
            for (uint32_t a = 0u; a < shape->vertex_attr_count; a++) {
                const nvmtl_g2_pipeline_shape_vertex_attr *sa = &shape->vertex_attrs[a];
                const uint32_t metal_bi = sa->metal_buffer_index;
                if (sa->location >= 32u || metal_bi >= NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS ||
                    shape_layout_of[metal_bi] == UINT32_MAX ||
                    sa->slot != shape->metal_slot[metal_bi] ||
                    sa->slot >= NVMTL_G2_MAX_BUFFER_SLOTS) {
                    fail_mask = NVMTL_G2_FB_INVARIANT_REJECT;
                    fail_msg = "committed shape vertex attribute mapping invalid";
                    goto fail;
                }
                const nvmtl_g2_pipeline_shape_vertex_layout *ly = &shape->vertex_layouts[shape_layout_of[metal_bi]];
                const nvmtl_g2_vbo_format_t vf = (nvmtl_g2_vbo_format_t)sa->vbo_format;
                const uint32_t eb = sa->elem_bytes;
                const g2_rt_buf_slot *vb = &cap->draw_vs_bufs[i][metal_bi];
                const char *berr = NULL;
                if ((cap->draw_vs_buf_mask[i] & (1u << metal_bi)) == 0u ||
                    !g2_rt_slot_native_backing_ok(vb, "vertex descriptor", metal_bi, &berr)) {
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                    fail_msg = berr ? berr : "vertex descriptor buffer lacks native backing";
                    goto fail;
                }
                const uint32_t stride = ly->stride_dynamic ? vb->stride : ly->stride_bytes;
                if (stride == 0u || stride > 0x3FFFu) {
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "vertex descriptor stride invalid"; goto fail;
                }
                if ((uint64_t)sa->offset_bytes >= (uint64_t)stride ||
                    (uint64_t)sa->offset_bytes + (uint64_t)eb > (uint64_t)stride) {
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
                if (ly->step_function == NVMTL_G2_SHAPE_MTL_VSTEP_PER_INSTANCE && (uint64_t)dd->instance_count > num_rec) {
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE; fail_msg = "per-instance vertex range exceeds VBO bounds"; goto fail;
                }
                const uint64_t gpu = vb->va_b + (uint64_t)sa->offset_bytes;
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
                d->vertex_attrs[d->vertex_attr_count].location = sa->location;
                d->vertex_attrs[d->vertex_attr_count].buffer_index = sa->slot;
                d->vertex_attrs[d->vertex_attr_count].offset_bytes = sa->offset_bytes;
                d->vertex_attrs[d->vertex_attr_count].format = vf;
                d->vertex_attrs[d->vertex_attr_count].step_function = (nvmtl_g2_vertex_step_t)sa->step_function;
                d->vertex_attrs[d->vertex_attr_count].step_rate = sa->step_rate;
                d->vertex_attr_count++;
            }
            /* Active layouts were already emitted in ascending Metal index order with compact G2 slots. */
            for (uint32_t l = 0u; l < shape->vertex_layout_count; l++) {
                const nvmtl_g2_pipeline_shape_vertex_layout *sl = &shape->vertex_layouts[l];
                if (sl->slot >= NVMTL_G2_MAX_BUFFER_SLOTS ||
                    sl->metal_buffer_index >= NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS ||
                    shape_layout_of[sl->metal_buffer_index] == UINT32_MAX) {
                    fail_mask = NVMTL_G2_FB_INVARIANT_REJECT;
                    fail_msg = "committed shape vertex layout slot invalid";
                    goto fail;
                }
                d->vertex_layouts[d->vertex_layout_count++] = (nvmtl_g2_vertex_layout_t){
                    .buffer_index = sl->slot,
                    .stride_bytes = sl->stride_dynamic ? cap->draw_vs_bufs[i][sl->metal_buffer_index].stride
                                                       : sl->stride_bytes,
                    .step_function = (nvmtl_g2_vertex_step_t)sl->step_function,
                    .step_rate = sl->step_rate };
            }
            const uint32_t vs_base = 2u * vs_nb + ((shape->vs.vs_param_exports > 0u) ? 4u : 0u);
            const int need_vin = (shape->vs.num_inputs > 0u) ? 1 : 0;
            if (need_vin) {
                /* Wave 18A (Item 270): each aux allocation (VIN table, staged conversion records, VBO
                 * V# table) is 16-byte aligned; the previous draw's staged records can end at 8 mod 16. */
                const uint32_t tab_off = (aux_used + (G2_VIN_STAGE_ALIGN - 1u)) &
                                         ~(G2_VIN_STAGE_ALIGN - 1u);
                if (io->aux_va == 0ull || (io->aux_va & 63ull) != 0ull || !io->aux_cpu_buf ||
                    io->aux_cap < tab_off + NVMTL_G2_RUNTIME_VIN_TABLE_BYTES) {
                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                    fail_msg = "vertex stage_in requires a 64B-aligned aux staging slot";
                    goto fail;
                }
                aux_used = tab_off + NVMTL_G2_RUNTIME_VIN_TABLE_BYTES;
                uint8_t *tab = (uint8_t *)io->aux_cpu_buf + tab_off;
                memset(tab, 0, NVMTL_G2_RUNTIME_VIN_TABLE_BYTES);
                for (uint32_t a = 0u; a < d->vertex_attr_count; a++) {
                    const nvmtl_g2_vertex_attr_t *at = &d->vertex_attrs[a];
                    if (at->location >= 32u) continue;
                    uint8_t *e = tab + (size_t)at->location * 16u;
                    /* Wave 18B (Item 272): d->vertex_attrs[].buffer_index is the compact G2 slot; the committed
                     * shape carries the sparse Metal buffer index for the same attribute entry. */
                    const uint32_t metal_bi = (a < shape->vertex_attr_count)
                                                  ? shape->vertex_attrs[a].metal_buffer_index
                                                  : at->buffer_index;
                    if (metal_bi >= NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS) {
                        fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                        fail_msg = "vertex input table buffer index out of range";
                        goto fail;
                    }
                    const g2_rt_buf_slot *vb = &cap->draw_vs_bufs[i][metal_bi];
                    uint64_t bva = vb->va_b;
                    uint32_t stride = 0u;
                    uint32_t off = at->offset_bytes;
                    for (uint32_t l = 0u; l < d->vertex_layout_count; l++)
                        if (d->vertex_layouts[l].buffer_index == at->buffer_index) stride = d->vertex_layouts[l].stride_bytes;
                    /* Wave 17B (Item 269): the unchanged AIR->NIR stage_in lowering loads raw lanes typed by
                     * the AIR argument and ignores the V# format/DST_SEL. When the Metal vertex format does not
                     * match that raw layout (3-component W=1 / 2-component Z=0 / normalized conversion), stage
                     * converted per-vertex records in the aux VMID-B slot and point this vin-table entry at
                     * them. Legacy synthetic hook shaders (no air.vertex_input metadata) keep the raw path. */
                    if (pl->vin_has_inputs > 0u) {
                        /* d->vertex_attrs stores the VBO format enum; the raw MTLVertexFormat lives in the
                         * pipeline descriptor's parallel attribute entry. */
                        const uint32_t raw_fmt = (a < pdi->vertex_attr_count) ? pdi->vertex_attrs[a].format : 0u;
                        if (a >= shape->vertex_attr_count ||
                            shape->vertex_attrs[a].location != at->location ||
                            shape->vertex_attrs[a].metal_buffer_index != metal_bi ||
                            pdi->vertex_attrs[a].attribute_index != at->location ||
                            pdi->vertex_attrs[a].buffer_index != metal_bi) {
                            fail_mask = NVMTL_G2_FB_INVARIANT_REJECT;
                            fail_msg = "committed shape vertex attribute ordering disagrees with the capture";
                            goto fail;
                        }
                        const nvmtl_g2_vin_type *vt = &pl->vin_types[at->location];
                        if (vt->present && !vt->valid) {
                            fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                            fail_msg = "AIR vertex-input type is unsupported";
                            goto fail;
                        }
                        if (vt->present && !nvmtl_g2_vin_format_direct(raw_fmt, vt)) {
                            const uint32_t rec = nvmtl_g2_vin_record_bytes(vt);
                            g2_vin_fmt_info fi;
                            const uint32_t stored = g2_vin_fmt_info_get(raw_fmt, &fi) ? fi.comps * fi.bytes : 0u;
                            if (rec == 0u || stored == 0u) {
                                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                                fail_msg = "vertex format conversion metadata invalid";
                                goto fail;
                            }
                            const int per_vertex = shape->vertex_attrs[a].step_function ==
                                                   NVMTL_G2_SHAPE_MTL_VSTEP_PER_VERTEX;
                            void *host = io->native_buf_host ? io->native_buf_host(io->ctx, vb->native_buf) : NULL;
                            if (dd->indexed || dd->vertex_start != 0ull || !per_vertex || stride == 0u ||
                                dd->vertex_count == 0u || dd->vertex_count > G2_VIN_CONVERT_MAX_VERTS || !host) {
                                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                                fail_msg = "vertex format conversion stage unsupported (indexed/range/host)";
                                goto fail;
                            }
                            const uint64_t avail = vb->size - vb->offset;
                            const uint64_t need_end = (uint64_t)(dd->vertex_count - 1u) * (uint64_t)stride +
                                                      (uint64_t)at->offset_bytes + (uint64_t)stored;
                            if (need_end > avail) {
                                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                                fail_msg = "vertex format conversion range exceeds VBO bounds";
                                goto fail;
                            }
                            const uint64_t stage_bytes = (uint64_t)dd->vertex_count * (uint64_t)rec;
                            const uint32_t stage_off = (aux_used + (G2_VIN_STAGE_ALIGN - 1u)) &
                                                       ~(G2_VIN_STAGE_ALIGN - 1u);
                            if (stage_bytes > (uint64_t)G2_VIN_CONVERT_MAX_BYTES ||
                                (uint64_t)stage_off + stage_bytes > (uint64_t)G2_VIN_CONVERT_MAX_TOTAL ||
                                (uint64_t)stage_off + stage_bytes > (uint64_t)io->aux_cap) {
                                fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                                fail_msg = "vertex format conversion exceeds aux staging budget";
                                goto fail;
                            }
                            uint8_t *dst_base = (uint8_t *)io->aux_cpu_buf + stage_off;
                            for (uint32_t v = 0u; v < dd->vertex_count; v++) {
                                const uint8_t *src = (const uint8_t *)host + (size_t)vb->offset +
                                                     (size_t)at->offset_bytes + (size_t)v * (size_t)stride;
                                uint8_t *dst = dst_base + (size_t)v * (size_t)rec;
                                if (nvmtl_g2_vin_format_convert(raw_fmt, vt, src, dst) != (int)rec) {
                                    fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
                                    fail_msg = "vertex format conversion failed";
                                    goto fail;
                                }
                            }
                            aux_used = (stage_off + (uint32_t)stage_bytes + (G2_VIN_STAGE_ALIGN - 1u)) &
                                       ~(G2_VIN_STAGE_ALIGN - 1u);
                            bva = io->aux_va + (uint64_t)stage_off;
                            stride = rec;
                            off = 0u;
                        }
                    }
                    memcpy(e + 0u, &bva, 8u);
                    memcpy(e + 8u, &stride, 4u);
                    memcpy(e + 12u, &off, 4u);
                }
                d->vs.vin_table_va = io->aux_va + tab_off;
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
        } else if (shape->vs.num_inputs > 0u) {
            fail_mask = NVMTL_G2_FB_UNSUPPORTED_STATE;
            fail_msg = "VS declares stage_in inputs without a vertex descriptor";
            goto fail;
        }

        d->prim_type = prim;
        d->instance_count = dd->instance_count;
        d->first_instance = (uint32_t)dd->base_instance;

        d->vs.isa_va = 0ull;
        d->vs.wave_size = shape->vs.wave_size;
        d->vs.rsrc1 = shape->vs.rsrc1;
        d->vs.rsrc2 = shape->vs.rsrc2;
        d->vs.rsrc3 = shape->vs.rsrc3;
        d->vs.rsrc4 = shape->vs.rsrc4;
        d->vs.vs_param_exports = shape->vs.vs_param_exports;
        d->vs.pa_cl_vs_out_cntl = shape->vs.pa_cl_vs_out_cntl;
        d->vs.spi_shader_pos_format = shape->vs.spi_shader_pos_format
            ? shape->vs.spi_shader_pos_format : NVMTL_G2_SPI_SHADER_POS_FORMAT_DEFAULT;
        d->vs.user_sgpr_count = shape->vs.user_sgprs;

        d->ps.isa_va = 0ull;
        d->ps.wave_size = shape->ps.wave_size;
        d->ps.rsrc1 = shape->ps.rsrc1;
        d->ps.rsrc2 = shape->ps.rsrc2;
        d->ps.rsrc3 = shape->ps.rsrc3;
        d->ps.rsrc4 = shape->ps.rsrc4;
        d->ps.spi_ps_input_ena = shape->ps.spi_ps_input_ena;
        d->ps.spi_ps_input_addr = shape->ps.spi_ps_input_addr;
        d->ps.num_interp = shape->ps.num_interp;
        d->ps.spi_shader_col_format = shape->ps.spi_shader_col_format;
        d->ps.cb_shader_mask = shape->ps.cb_shader_mask;
        d->ps.db_shader_control = shape->ps.db_shader_control;
        d->ps.spi_baryc_cntl = shape->ps.spi_baryc_cntl;
        d->ps.n_ps_input_cntl = shape->ps.spi_ps_input_cntl_count;
        for (uint32_t k = 0u; k < shape->ps.spi_ps_input_cntl_count && k < NVMTL_G2_MAX_PS_INPUT_CNTL; k++)
            d->ps.ps_input_cntl[k] = shape->ps.spi_ps_input_cntl[k];
        d->ps.user_sgpr_count = shape->ps.user_sgprs;
        d->ps.has_discard = shape->ps.has_discard ? 1 : 0;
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

    /* ---- Classify, emit, re-validate every GFX11 invariant --------------------------------------------------- */
    nvmtl_g2_eligibility_t elig = nvmtl_g2_classify_pass(&pass);
    if (!elig.eligible || elig.reject_mask != 0u) {
        const uint64_t fb = g2_rt_emitter_reject_bits_to_fb(elig.reject_mask);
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
    /* Wave 16 W16-NM2: per-RT G0 solid clear segments for every color target with LoadActionClear (MRT0..3). */
    for (uint32_t ci = 0u; ci < n_att; ci++) {
        if ((color_clear_mask & (1u << ci)) == 0u) continue;
        if (g2_rt_emit_color_clear_prefix(io, &cap->color[ci], &ib, &fail_mask, &fail_msg) != 0) {
            free(ib_buf);
            goto fail;
        }
    }
    const size_t pass_start = ib.ndw;
    nvmtl_g2_eligibility_t elig2;
    memset(&elig2, 0, sizeof elig2);
    /* Wave 15C: the G2 pass keeps its own self-contained cold-state preamble + PKT3_CONTEXT_CONTROL even after a
     * G0 color-clear prefix. On GFX11 CONTEXT_CONTROL only writes the load/shadow enable registers to 0 (payload
     * 0x80000000, 0x80000000, the RADV radv_queue.c convention); it is idempotent and resets no state, so the
     * second packet is legal mid-IB, and each segment stays independently validated (prefix via
     * nvmtl_pm4_gfx11_render_validate_ib, pass via nvmtl_g2_validate_ib_ex with CONTEXT_CONTROL required). */
    const nvmtl_g2_status_t est = nvmtl_g2_emit_pass(&ib, &pass, &elig2);
    if (est != NVMTL_G2_OK) {
        if (est == NVMTL_G2_ERR_OVERFLOW) {
            fail_mask = NVMTL_G2_FB_NULL_OR_MALFORMED;
            fail_msg = "G2 IB capacity overflow";
        } else if (est == NVMTL_G2_ERR_INELIGIBLE || !elig2.eligible) {
            const uint64_t fb = g2_rt_emitter_reject_bits_to_fb(elig2.reject_mask);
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

    if (ib.ndw > ib_cap_dw || ib.ndw > (size_t)(NVMTL_G2_RUNTIME_MAX_IB_DWORDS - 2u)) {
        free(ib_buf);
        fail_mask = NVMTL_G2_FB_NULL_OR_MALFORMED;
        fail_msg = "G2 IB with clear exceeds capacity";
        goto fail;
    }

    memcpy(ib_out, ib.buf, ib.ndw * sizeof(uint32_t));
    *ib_ndw_out = ib.ndw;

    const uint32_t ds_draws = has_depth_att ? draw_count : 0u;
    const uint32_t mrt_draws = (n_att >= 2u) ? draw_count : 0u;
    res_out->seqno = 0ull;
    res_out->ib_dwords = (uint32_t)ib.ndw;
    res_out->draws_emitted = draw_count;
    res_out->indexed_draws = indexed_count;
    res_out->depth_stencil_draws = ds_draws;
    res_out->mrt_draws = mrt_draws;
    res_out->sample_count = sc;
    res_out->textured = (pass.n_frag_textures > 0u) ? draw_count : 0u;
    res_out->resolve_emitted = 0u; /* Wave 14C fix #1: native 4x MSAA resolve fails closed to RADV */
    res_out->clear_emitted = need_any_clear ? 1u : 0u;
    res_out->elig = elig2;

    free(ib_buf);
    if (vs_cs) for (uint32_t pidx = 0u; pidx < cap->n_pipes; pidx++) nvmtl_g1_runtime_compiled_shader_free(&vs_cs[pidx]);
    if (ps_cs) for (uint32_t pidx = 0u; pidx < cap->n_pipes; pidx++) nvmtl_g1_runtime_compiled_shader_free(&ps_cs[pidx]);
    free(vs_cs); free(ps_cs); free(vs_isa_va); free(ps_isa_va); free(pipe_used); free(pipe_compiled);
    free(draws); free(vs_ptrs); free(ps_ptrs);
    free(draw_set0_va);
    free(committed_shapes);
    return 0;

fail:
    g2_rt_tls_err = fail_msg;
    g2_rt_last_fail_mask = fail_mask ? fail_mask : NVMTL_G2_FB_UNSUPPORTED_STATE;
    if (fail_mask_out) *fail_mask_out = g2_rt_last_fail_mask;
    if (!g2_rt_suppress_telemetry) {
        nvmtl_g2_runtime_note_attempt_fallback(g2_rt_last_fail_mask);
    }
    /* Wave 18B (Item 272): refusal diagnostics under NVMTL_RENDER_G2_LOG=1 even when telemetry is suppressed. */
    if (!g2_rt_suppress_telemetry || nvmtl_g2_runtime_log_enabled()) {
        g2_rt_emit_refusal_log(g2_rt_last_fail_mask, fail_msg);
    }
    if (vs_cs) for (uint32_t pidx = 0u; pidx < cap->n_pipes; pidx++) nvmtl_g1_runtime_compiled_shader_free(&vs_cs[pidx]);
    if (ps_cs) for (uint32_t pidx = 0u; pidx < cap->n_pipes; pidx++) nvmtl_g1_runtime_compiled_shader_free(&ps_cs[pidx]);
    free(vs_cs); free(ps_cs); free(vs_isa_va); free(ps_isa_va); free(pipe_used); free(pipe_compiled);
    free(draws); free(vs_ptrs); free(ps_ptrs);
    free(draw_set0_va);
    free(committed_shapes);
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
    if (cap) {
        nvmtl_g2_runtime_capture *mcap = (nvmtl_g2_runtime_capture *)cap;
        mcap->last_fail_mask = (uint32_t)(rc != 0 ? g2_rt_last_fail_mask : NVMTL_G2_FB_NONE);
    }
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
    ((nvmtl_g2_runtime_capture *)cap)->last_fail_mask = 0u;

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
    ((nvmtl_g2_runtime_capture *)cap)->last_fail_mask =
        (uint32_t)(enc_rc != 0 ? g2_rt_last_fail_mask : NVMTL_G2_FB_NONE);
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
    if (sret != 0) {
        const int r = g2_rt_fail(NVMTL_G2_FB_IO_OR_SUBMIT, "raw IB submit failed");
        ((nvmtl_g2_runtime_capture *)cap)->last_fail_mask = (uint32_t)g2_rt_last_fail_mask;
        return r;
    }

    nvmtl_g2_runtime_note_attempt_hit(res_out->draws_emitted, res_out->indexed_draws,
                                      res_out->depth_stencil_draws, res_out->mrt_draws);
    nvmtl_g2_runtime_note_switch_hit(res_out->pipeline_switches, res_out->state_switches);
    nvmtl_g2_runtime_note_closure_hit(res_out->textured, 0u,
                                      res_out->resolve_emitted, res_out->clear_emitted);
    res_out->seqno = seqno;
    res_out->ib_dwords = total_dwords;
    return 0;
}
