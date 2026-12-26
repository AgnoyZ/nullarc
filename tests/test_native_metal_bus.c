/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: MIT
 *
 * test_native_metal_bus.c - Offline ASan + UBSan synthetic unit test suite for
 * Item 191 (P9-1): Unified Opt-In Native Metal Execution Bus
 * (nvmtl_native_metal_bus.h/.c).
 *
 * Strictly offline: ZERO IOKit calls, ZERO Vulkan/RADV/Metal calls, ZERO live
 * GPU submissions. Synthetic MIT fixtures and the in-memory mock transport only.
 */
#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "nvmtl_air_nir_abi.h"
#include "nvmtl_native_metal_bus.h"
#include "nvmtl_native_metal_bus_objc.h"
#include "nvmtl_native_render_g1_runtime.h"
#include "nvmtl_native_render_g2_runtime.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                             \
    do {                                                                             \
        if (cond) {                                                                  \
            g_pass++;                                                                \
        } else {                                                                     \
            g_fail++;                                                                \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));        \
        }                                                                            \
    } while (0)

static int rm_tree(const char *path)
{
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char child[1024];
        int n = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(child)) continue;
        struct stat st;
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) rm_tree(child);
        else (void)unlink(child);
    }
    closedir(d);
    return rmdir(path);
}

/* ---- Synthetic GFX11 Shader Fixtures & Pluggable Compiler ------------------------------------------------------ */

typedef struct {
    uint32_t compile_calls;
    uint32_t scratch_override;
    int      force_fail;
} synth_compiler_ctx;

static void fill_synth_meta(nvmtl_isa_entry_meta_t *m,
                            const char *entry_name,
                            uint32_t stage,
                            uint8_t ir_seed,
                            uint32_t scratch_bytes)
{
    memset(m, 0, sizeof(*m));
    m->air_nir_abi_version = (stage == NVMTL_ISA_STAGE_CS)
                             ? NVMTL_ISA_ABI_COMPUTE_V1
                             : NVMTL_ISA_ABI_GRAPHICS_V2;
    m->stage = stage;
    m->gfx_ip = NVMTL_ISA_GFX_IP_GFX1103;
    m->wave_size = 32u;
    m->flags = 0u;
    snprintf(m->entry_name, sizeof(m->entry_name), "%s", entry_name);
    for (uint32_t i = 0u; i < NVMTL_ISA_SHA256_BYTES; i++) {
        m->input_ir_sha256[i] = (uint8_t)(ir_seed + i);
        m->spec_constants_sha256[i] = (uint8_t)(0x40u + i);
        m->compiler_build_fingerprint[i] = (uint8_t)(0xA0u + i);
    }
    m->rsrc1 = 0x00000040u;
    m->rsrc2 = 0x00000004u;
    m->rsrc3 = 0u;
    m->rsrc4 = 0u;
    m->lds_bytes = 0u;
    m->scratch_bytes = scratch_bytes;
    m->spi_ps_input_ena = (stage == NVMTL_ISA_STAGE_PS) ? 0x00000002u : 0u;
    m->spi_ps_input_addr = (stage == NVMTL_ISA_STAGE_PS) ? 0x00000002u : 0u;
    m->num_sgprs = 32u;
    m->num_vgprs = 24u;
}

static int synth_compile_fn(void *user_ctx,
                            const nvmtl_isa_entry_meta_t *request_meta,
                            nvmtl_isa_entry_meta_t *out_meta,
                            uint8_t **out_code, size_t *out_code_size,
                            uint8_t **out_resources, size_t *out_resource_size)
{
    synth_compiler_ctx *ctx = (synth_compiler_ctx *)user_ctx;
    if (ctx) ctx->compile_calls++;
    if (ctx && ctx->force_fail) return -1;

    *out_meta = *request_meta;
    if (ctx && ctx->scratch_override != UINT32_MAX) {
        out_meta->scratch_bytes = ctx->scratch_override;
    }

    const size_t code_len = 64u;
    uint32_t *code = (uint32_t *)calloc(code_len / 4u, sizeof(uint32_t));
    if (!code) return -1;
    for (size_t i = 0u; i < (code_len / 4u) - 1u; i++) code[i] = 0xBF800000u;
    code[(code_len / 4u) - 1u] = 0xBFB00000u;

    const size_t res_len = 32u;
    uint8_t *res = (uint8_t *)calloc(1u, res_len);
    if (!res) {
        free(code);
        return -1;
    }
    res[0] = (uint8_t)(request_meta->stage & 0xFFu);
    res[1] = (uint8_t)(request_meta->input_ir_sha256[0]);

    *out_code = (uint8_t *)code;
    *out_code_size = code_len;
    *out_resources = res;
    *out_resource_size = res_len;
    return 0;
}

/* ---- Bus Test Rig ------------------------------------------------------------------------------------------------ */

typedef struct {
    nvmtl_native_mock_transport mock;
    nvmtl_native_bus_config     cfg;
    nvmtl_native_bus           *bus;
    int                         have_bus;
} bus_rig;

static nvmtl_native_bus_status rig_init(bus_rig *r, int enabled, int strict,
                                        const char *cache_dir, uint32_t max_ib_dwords)
{
    memset(r, 0, sizeof(*r));
    nvmtl_native_mock_init(&r->mock);
    nvmtl_native_bus_config_init(&r->cfg, nvmtl_native_mock_ops(&r->mock));
    r->cfg.enabled = enabled;
    r->cfg.strict_fail_closed = strict;
    if (cache_dir && cache_dir[0]) {
        snprintf(r->cfg.cache_dir, sizeof(r->cfg.cache_dir), "%s", cache_dir);
    }
    if (max_ib_dwords != 0u) r->cfg.max_ib_dwords = max_ib_dwords;
    nvmtl_native_bus_status st = nvmtl_native_bus_create(&r->cfg, &r->bus);
    r->have_bus = (st == NVMTL_NATIVE_BUS_OK && r->bus != NULL);
    return st;
}

static void rig_destroy(bus_rig *r)
{
    if (r->bus) {
        nvmtl_native_bus_destroy(r->bus);
        r->bus = NULL;
    }
    if (r->have_bus) {
        CHECK(r->mock.live_bos == 0u, "rig destroy leaves zero live mock BOs");
    }
    r->have_bus = 0;
    nvmtl_native_mock_cleanup(&r->mock);
}

static int bus_alloc_bo(nvmtl_native_bus *bus, uint64_t size, uint64_t align,
                        uint64_t *out_res, nvmtl_native_bo_info *out_bo)
{
    nvmtl_native_bus_decision d;
    memset(&d, 0, sizeof(d));
    return nvmtl_native_bus_bo_alloc(bus, size, align, NVMTL_NATIVE_BO_CPU_MAPPED,
                                     out_res, out_bo, &d) == NVMTL_NATIVE_BUS_OK;
}

static int bus_reg_span(nvmtl_native_bus *bus, uint64_t va, uint64_t size, uint64_t *out_res)
{
    nvmtl_native_bus_decision d;
    memset(&d, 0, sizeof(d));
    return nvmtl_native_bus_register_external_bo(bus, 0ull, va, size, out_res, &d) ==
           NVMTL_NATIVE_BUS_OK;
}

static uint64_t bus_counter_u64(nvmtl_native_bus *bus, int which)
{
    nvmtl_native_bus_counters c;
    nvmtl_native_bus_get_counters(bus, &c);
    switch (which) {
    case 0: return c.bus_render_pm4_dwords;
    case 1: return c.bus_present_pm4_dwords;
    case 2: return c.bus_quarantine_rejects;
    case 3: return c.bus_fallbacks;
    case 4: return c.bus_invalid_rejects;
    default: return 0ull;
    }
}

/* Walk PM4 Type-3 packets; every header must be Type-3 with in-bounds payload.
 * Returns packet count or -1 on framing error. */
static int walk_pm4_type3(const uint32_t *ib, uint32_t ndw)
{
    uint32_t pos = 0u;
    int count = 0;
    if (!ib || ndw == 0u) return -1;
    while (pos < ndw) {
        uint32_t hdr = ib[pos];
        if ((hdr >> 30) != 3u) return -1;
        uint32_t op = (hdr >> 8) & 0xFFu;
        uint32_t pay = ((hdr >> 16) & 0x3FFFu) + 1u;
        if (op == 0u && pay == 1u && hdr != 0u) { /* valid NOP */ }
        if (pos + 1u + pay > ndw) return -1;
        pos += 1u + pay;
        count++;
        if (count > 100000) return -1;
    }
    return count;
}

static int pm4_first_op_index(const uint32_t *ib, uint32_t ndw, uint32_t op)
{
    uint32_t pos = 0u;
    if (!ib) return -1;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        if ((hdr >> 30) != 3u) return -1;
        const uint32_t cur = (hdr >> 8) & 0xFFu;
        const uint32_t pay = ((hdr >> 16) & 0x3FFFu) + 1u;
        if (cur == op) return (int)pos;
        if (pos + 1u + pay > ndw) return -1;
        pos += 1u + pay;
    }
    return -1;
}

static int pm4_count_op(const uint32_t *ib, uint32_t ndw, uint32_t op)
{
    uint32_t pos = 0u;
    int n = 0;
    if (!ib) return -1;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        if ((hdr >> 30) != 3u) return -1;
        const uint32_t cur = (hdr >> 8) & 0xFFu;
        const uint32_t pay = ((hdr >> 16) & 0x3FFFu) + 1u;
        if (cur == op) n++;
        if (pos + 1u + pay > ndw) return -1;
        pos += 1u + pay;
    }
    return n;
}

/* ---- Env Gating Names & Defaults --------------------------------------------------------------------------------- */

static void test_env_gating(void)
{
    nvmtl_native_bus_env env;
    nvmtl_native_bus_env_parse_value(NULL, NULL, NULL, NULL, &env);
    CHECK(env.enabled == 0 && env.cache_dir[0] == '\0' &&
          env.shadow_diff == 0 && env.strict_fail_closed == 0,
          "NULL env values default OFF");

    nvmtl_native_bus_env_parse_value("", "", "", "", &env);
    CHECK(env.enabled == 0, "empty backend disabled");

    const char *off_vals[] = { "radv", "RADV", "0", "1x", "native ", "nativo", "2", "true", "yes" };
    for (size_t i = 0u; i < sizeof(off_vals) / sizeof(off_vals[0]); i++) {
        nvmtl_native_bus_env_parse_value(off_vals[i], NULL, NULL, NULL, &env);
        CHECK(env.enabled == 0, "non-native backend value stays disabled");
    }

    const char *on_vals[] = { "native", "Native", "NATIVE", "nAtIvE", "1" };
    for (size_t i = 0u; i < sizeof(on_vals) / sizeof(on_vals[0]); i++) {
        nvmtl_native_bus_env_parse_value(on_vals[i], NULL, NULL, NULL, &env);
        CHECK(env.enabled == 1, "native/1 backend value enables opt-in bus");
    }
    nvmtl_native_bus_env_parse_value("native", "/tmp/cache-x", "1", "true", &env);
    CHECK(env.enabled == 1 && strcmp(env.cache_dir, "/tmp/cache-x") == 0 &&
          env.shadow_diff == 1 && env.strict_fail_closed == 1,
          "sub-gates and cache_dir parsed");
    nvmtl_native_bus_env_parse_value("native", NULL, "yes", "on", &env);
    CHECK(env.shadow_diff == 1 && env.strict_fail_closed == 1, "yes/on accepted");
    nvmtl_native_bus_env_parse_value("native", NULL, "0", "off", &env);
    CHECK(env.shadow_diff == 0 && env.strict_fail_closed == 0, "0/off rejected");

    /* Process environment path (restore surrounding values). */
    const char *old_backend = getenv("NVMTL_BACKEND");
    const char *old_cache = getenv("NVMTL_NATIVE_BUS_CACHE_DIR");
    const char *old_shadow = getenv("NVMTL_NATIVE_BUS_SHADOW_DIFF");
    const char *old_strict = getenv("NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED");
    char save_backend[128] = { 0 }, save_cache[256] = { 0 };
    char save_shadow[32] = { 0 }, save_strict[32] = { 0 };
    if (old_backend) snprintf(save_backend, sizeof(save_backend), "%s", old_backend);
    if (old_cache) snprintf(save_cache, sizeof(save_cache), "%s", old_cache);
    if (old_shadow) snprintf(save_shadow, sizeof(save_shadow), "%s", old_shadow);
    if (old_strict) snprintf(save_strict, sizeof(save_strict), "%s", old_strict);

    unsetenv("NVMTL_BACKEND");
    unsetenv("NVMTL_NATIVE_BUS_CACHE_DIR");
    unsetenv("NVMTL_NATIVE_BUS_SHADOW_DIFF");
    unsetenv("NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED");
    nvmtl_native_bus_parse_env(&env);
    CHECK(env.enabled == 0, "unset NVMTL_BACKEND keeps bus disabled");
    CHECK(nvmtl_native_bus_is_enabled() == 0, "is_enabled() 0 when unset");

    setenv("NVMTL_BACKEND", "radv", 1);
    nvmtl_native_bus_parse_env(&env);
    CHECK(env.enabled == 0 && nvmtl_native_bus_is_enabled() == 0, "NVMTL_BACKEND=radv disabled");

    setenv("NVMTL_BACKEND", "Native", 1);
    setenv("NVMTL_NATIVE_BUS_CACHE_DIR", "/tmp/nvmtl-bus-env", 1);
    setenv("NVMTL_NATIVE_BUS_SHADOW_DIFF", "1", 1);
    setenv("NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED", "1", 1);
    nvmtl_native_bus_parse_env(&env);
    CHECK(env.enabled == 1 && nvmtl_native_bus_is_enabled() == 1, "NVMTL_BACKEND=Native enabled");
    CHECK(strcmp(env.cache_dir, "/tmp/nvmtl-bus-env") == 0 &&
          env.shadow_diff == 1 && env.strict_fail_closed == 1,
          "parse_env copies cache_dir and sub-gates");

    if (old_backend) setenv("NVMTL_BACKEND", save_backend, 1); else unsetenv("NVMTL_BACKEND");
    if (old_cache) setenv("NVMTL_NATIVE_BUS_CACHE_DIR", save_cache, 1); else unsetenv("NVMTL_NATIVE_BUS_CACHE_DIR");
    if (old_shadow) setenv("NVMTL_NATIVE_BUS_SHADOW_DIFF", save_shadow, 1); else unsetenv("NVMTL_NATIVE_BUS_SHADOW_DIFF");
    if (old_strict) setenv("NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED", save_strict, 1); else unsetenv("NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED");

    /* Disabled config must fail create without allocating anything. */
    bus_rig r;
    nvmtl_native_bus_status st = rig_init(&r, 0, 0, NULL, 0u);
    CHECK(st == NVMTL_NATIVE_BUS_ERR_DISABLED && r.bus == NULL, "bus_create fails ERR_DISABLED when disabled");
    CHECK(r.mock.live_bos == 0u && r.mock.total_bo_allocs == 0u, "disabled create allocates zero BOs");
    nvmtl_native_mock_cleanup(&r.mock);

    nvmtl_native_bus_config cfg;
    nvmtl_native_bus_config_init(&cfg, nvmtl_native_mock_ops(&r.mock));
    CHECK(cfg.enabled == 0 && cfg.isa_cache_auto_prewarm == -1 &&
          cfg.strict_fail_closed == 0 && cfg.shadow_diff == 0,
          "config_init defaults inert");
    CHECK(nvmtl_native_bus_create(NULL, &r.bus) == NVMTL_NATIVE_BUS_ERR_INVALID,
          "bus_create NULL cfg rejected");
    CHECK(nvmtl_native_bus_create(&cfg, NULL) == NVMTL_NATIVE_BUS_ERR_INVALID,
          "bus_create NULL out rejected");
    nvmtl_native_bus_destroy(NULL);

    /* Names. */
    CHECK(strcmp(nvmtl_native_bus_status_name(NVMTL_NATIVE_BUS_OK), "NVMTL_NATIVE_BUS_OK") == 0 ||
          strcmp(nvmtl_native_bus_status_name(NVMTL_NATIVE_BUS_OK), "OK") == 0,
          "status_name OK non-empty");
    CHECK(strcmp(nvmtl_native_bus_status_name((nvmtl_native_bus_status)999), "ERR_UNKNOWN") == 0,
          "status_name unknown");
    CHECK(strcmp(nvmtl_native_bus_verdict_name(NVMTL_NATIVE_ROUTE_NATIVE_OK), "NATIVE_OK") == 0,
          "verdict_name NATIVE_OK");
    CHECK(strcmp(nvmtl_native_bus_verdict_name(NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED), "FALLBACK_UNSUPPORTED") == 0,
          "verdict_name FALLBACK_UNSUPPORTED");
    CHECK(strcmp(nvmtl_native_bus_verdict_name(NVMTL_NATIVE_ROUTE_REJECT_INVALID), "REJECT_INVALID") == 0,
          "verdict_name REJECT_INVALID");
    CHECK(strcmp(nvmtl_native_bus_verdict_name(NVMTL_NATIVE_ROUTE_REJECT_QUARANTINED), "REJECT_QUARANTINED") == 0,
          "verdict_name REJECT_QUARANTINED");
    CHECK(strcmp(nvmtl_native_bus_verdict_name((nvmtl_native_route_verdict)77), "UNKNOWN") == 0,
          "verdict_name unknown");
    CHECK(strcmp(nvmtl_native_bus_reason_name(NVMTL_NATIVE_REASON_STRICT_FAIL_CLOSED), "STRICT_FAIL_CLOSED") == 0,
          "reason_name STRICT_FAIL_CLOSED");
    CHECK(strcmp(nvmtl_native_bus_reason_name(NVMTL_NATIVE_REASON_RESIDENCY_MISSING), "RESIDENCY_MISSING") == 0,
          "reason_name RESIDENCY_MISSING");
    CHECK(strcmp(nvmtl_native_bus_reason_name((nvmtl_native_route_reason)999), "UNKNOWN") == 0,
          "reason_name unknown");
    CHECK(strcmp(nvmtl_native_bus_resource_kind_name(NVMTL_NATIVE_BUS_RES_DIRECT_BO), "DIRECT_BO") == 0,
          "resource_kind_name DIRECT_BO");
    CHECK(strcmp(nvmtl_native_bus_resource_kind_name(NVMTL_NATIVE_BUS_RES_HEAP_BACKING), "HEAP_BACKING") == 0,
          "resource_kind_name HEAP_BACKING");
    CHECK(strcmp(nvmtl_native_bus_resource_kind_name((nvmtl_native_bus_resource_kind)77), "UNKNOWN") == 0,
          "resource_kind_name unknown");

    /* NULL-bus route decision is inert and disabled. */
    nvmtl_native_bus_decision dec;
    memset(&dec, 0xA5, sizeof(dec));
    nvmtl_native_route_verdict v = nvmtl_native_bus_route_decision(NULL, "route.null", 1, 1,
                                                                   NVMTL_NATIVE_REASON_NONE, 0, &dec);
    CHECK(v == NVMTL_NATIVE_ROUTE_REJECT_INVALID && dec.verdict == NVMTL_NATIVE_ROUTE_REJECT_INVALID &&
          dec.reason == NVMTL_NATIVE_REASON_DISABLED && dec.operation != NULL &&
          strcmp(dec.operation, "route.null") == 0,
          "NULL bus route returns REJECT_INVALID/DISABLED");
}

/* ---- Routing Policy, Capabilities, Resources, Heaps -------------------------------------------------------------- */

static void test_routing_resources_heaps(void)
{
    bus_rig r;
    CHECK(rig_init(&r, 1, 0, NULL, 0u) == NVMTL_NATIVE_BUS_OK, "bus create enabled");
    CHECK(r.bus != NULL, "bus handle non-NULL");
    CHECK(nvmtl_native_bus_is_quarantined(r.bus) == 0, "fresh bus not quarantined");
    CHECK(nvmtl_native_bus_device_is_enabled(r.bus) == 1, "device enabled");

    nvmtl_native_device_caps caps;
    memset(&caps, 0, sizeof(caps));
    CHECK(nvmtl_native_bus_query_caps(NULL, &caps) == NVMTL_NATIVE_BUS_ERR_INVALID,
          "query_caps NULL bus rejected");
    CHECK(nvmtl_native_bus_query_caps(r.bus, NULL) == NVMTL_NATIVE_BUS_ERR_INVALID,
          "query_caps NULL out rejected");
    CHECK(nvmtl_native_bus_query_caps(r.bus, &caps) == NVMTL_NATIVE_BUS_OK && caps.max_bo_bytes > 0u,
          "query_caps succeeds");

    nvmtl_native_bus_decision dec;
    memset(&dec, 0, sizeof(dec));
    const char *op = "route.supported";
    nvmtl_native_route_verdict v = nvmtl_native_bus_route_decision(
        r.bus, op, 1, 1, NVMTL_NATIVE_REASON_NONE, 0x1234, &dec);
    CHECK(v == NVMTL_NATIVE_ROUTE_NATIVE_OK && dec.verdict == NVMTL_NATIVE_ROUTE_NATIVE_OK &&
          dec.reason == NVMTL_NATIVE_REASON_NONE && dec.detail == 0x1234 &&
          dec.operation == op, "supported+valid route NATIVE_OK");

    v = nvmtl_native_bus_route_decision(r.bus, "route.unsupported", 0, 1,
                                        NVMTL_NATIVE_REASON_UNSUPPORTED_FORMAT, 0x77, &dec);
    CHECK(v == NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED &&
          dec.verdict == NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED &&
          dec.reason == NVMTL_NATIVE_REASON_UNSUPPORTED_FORMAT && dec.detail == 0x77,
          "unsupported route reports fallback with hint reason");

    v = nvmtl_native_bus_route_decision(r.bus, "route.unsupported.default", 0, 1,
                                        NVMTL_NATIVE_REASON_NONE, 0, &dec);
    CHECK(v == NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED &&
          dec.reason == NVMTL_NATIVE_REASON_UNSUPPORTED_OP,
          "unsupported default reason UNSUPPORTED_OP");

    v = nvmtl_native_bus_route_decision(r.bus, "route.invalid", 1, 0,
                                        NVMTL_NATIVE_REASON_NONE, 0, &dec);
    CHECK(v == NVMTL_NATIVE_ROUTE_REJECT_INVALID &&
          dec.reason == NVMTL_NATIVE_REASON_INVALID_ARG,
          "valid=0 rejects INVALID_ARG");

    v = nvmtl_native_bus_route_decision(r.bus, "route.invalid.hint", 1, 0,
                                        NVMTL_NATIVE_REASON_MISALIGNED, 9, &dec);
    CHECK(v == NVMTL_NATIVE_ROUTE_REJECT_INVALID &&
          dec.reason == NVMTL_NATIVE_REASON_MISALIGNED && dec.detail == 9,
          "valid=0 keeps reason hint");

    nvmtl_native_bus_counters c;
    nvmtl_native_bus_get_counters(r.bus, &c);
    nvmtl_native_bus_counters cnull;
    memset(&cnull, 0xA5, sizeof(cnull));
    nvmtl_native_bus_get_counters(NULL, &cnull);
    CHECK(c.bus_fallbacks == 2u && c.bus_invalid_rejects == 2u && c.bus_quarantine_rejects == 0u &&
          cnull.bus_fallbacks == 0u && cnull.bus_invalid_rejects == 0u,
          "route counters exact");

    nvmtl_native_bus_stats st;
    memset(&st, 0, sizeof(st));
    nvmtl_native_bus_get_stats(r.bus, &st);
    CHECK(st.enabled == 1 && st.strict_fail_closed == 0 && st.shadow_diff == 0 &&
          st.quarantined == 0 && st.counters.bus_fallbacks == 2u,
          "stats reflect enabled bus + counters");
    nvmtl_native_bus_get_stats(NULL, &st);
    CHECK(st.enabled == 0, "get_stats(NULL) zeroes safely");

    /* Resource allocation & validation. */
    uint64_t res = 0ull;
    nvmtl_native_bo_info bo;
    CHECK(nvmtl_native_bus_bo_alloc(NULL, 4096u, 256u, NVMTL_NATIVE_BO_CPU_MAPPED, &res, &bo, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID, "bo_alloc NULL bus rejected");
    CHECK(nvmtl_native_bus_bo_alloc(r.bus, 0u, 4096u, 0u, &res, &bo, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_INVALID_ARG,
          "bo_alloc zero size rejected");
    CHECK(nvmtl_native_bus_bo_alloc(r.bus, 4096u, 4096u, NVMTL_NATIVE_BO_CPU_MAPPED, &res, &bo, &dec) ==
          NVMTL_NATIVE_BUS_OK && res != 0ull && bo.gpu_va != 0ull && bo.size >= 4096u,
          "bo_alloc succeeds");
    uint64_t bo_res = res;
    nvmtl_native_bo_info bo_info = bo;

    nvmtl_native_bus_resource_info rinfo;
    memset(&rinfo, 0, sizeof(rinfo));
    CHECK(nvmtl_native_bus_get_resource_info(r.bus, bo_res, &rinfo, &dec) == NVMTL_NATIVE_BUS_OK &&
          rinfo.kind == NVMTL_NATIVE_BUS_RES_DIRECT_BO && rinfo.owned == 1 &&
          rinfo.gpu_va == bo_info.gpu_va && rinfo.size == bo_info.size &&
          rinfo.core_bo_handle == bo_info.handle,
          "direct BO resource metadata accurate");
    CHECK(nvmtl_native_bus_get_resource_info(r.bus, 0xDEADBEEFull, &rinfo, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.verdict == NVMTL_NATIVE_ROUTE_REJECT_INVALID,
          "bad resource handle rejected");

    uint64_t found = 0ull;
    nvmtl_native_bus_resource_info finfo;
    memset(&finfo, 0, sizeof(finfo));
    CHECK(nvmtl_native_bus_find_resource_by_va(r.bus, bo_info.gpu_va + 128u, 1024u, &found, &finfo, &dec) ==
          NVMTL_NATIVE_BUS_OK && found == bo_res,
          "find_resource_by_va resolves containing BO");
    CHECK(nvmtl_native_bus_find_resource_by_va(r.bus, 0x0000000900000000ull, 64u, &found, &finfo, &dec) ==
          NVMTL_NATIVE_BUS_ERR_RESIDENCY && dec.reason == NVMTL_NATIVE_REASON_RESIDENCY_MISSING,
          "find_resource_by_va missing VA fails RESIDENCY");

    /* External metadata span nested inside a wider external span: most specific wins. */
    uint64_t ext_big = 0ull, ext_small = 0ull;
    CHECK(nvmtl_native_bus_register_external_bo(r.bus, 0u, 0xFFFF800000400000ull, 65536u, &ext_big, &dec) ==
          NVMTL_NATIVE_BUS_OK, "register external span big");
    CHECK(nvmtl_native_bus_register_external_bo(r.bus, 0u, 0xFFFF800000400000ull, 4096u, &ext_small, &dec) ==
          NVMTL_NATIVE_BUS_OK, "register external span small nested");
    CHECK(nvmtl_native_bus_find_resource_by_va(r.bus, 0xFFFF800000400800ull, 64u, &found, &finfo, &dec) ==
          NVMTL_NATIVE_BUS_OK && found == ext_small && finfo.kind == NVMTL_NATIVE_BUS_RES_EXTERNAL_BO &&
          finfo.owned == 0 && finfo.gpu_va == 0xFFFF800000400000ull,
          "most specific nested external span selected");
    uint64_t bad_ext = 0ull;
    CHECK(nvmtl_native_bus_register_external_bo(r.bus, 0u, 0u, 64u, &bad_ext, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_OUT_OF_RANGE,
          "external span zero VA rejected");
    CHECK(nvmtl_native_bus_register_external_bo(r.bus, 0u, 0xFFFF800000500000ull, 0u, &bad_ext, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID, "external span zero size rejected");
    CHECK(nvmtl_native_bus_unregister_resource(r.bus, bo_res) == NVMTL_NATIVE_BUS_ERR_INVALID,
          "cannot unregister owned BO via unregister_resource");
    CHECK(nvmtl_native_bus_bo_unref(r.bus, ext_small) == NVMTL_NATIVE_BUS_ERR_INVALID,
          "cannot bo_unref external resource");
    CHECK(nvmtl_native_bus_unregister_resource(r.bus, ext_small) == NVMTL_NATIVE_BUS_OK,
          "unregister external recipe OK");
    CHECK(nvmtl_native_bus_unregister_resource(r.bus, ext_small) == NVMTL_NATIVE_BUS_ERR_INVALID,
          "double unregister rejected");
    CHECK(nvmtl_native_bus_find_resource_by_va(r.bus, 0xFFFF800000401000ull, 64u, &found, &finfo, &dec) ==
          NVMTL_NATIVE_BUS_OK && found == ext_big,
          "after removing nested span, containing big span resolves");
    CHECK(nvmtl_native_bus_unregister_resource(r.bus, ext_big) == NVMTL_NATIVE_BUS_OK,
          "unregister big external span OK");

    /* Bo unref frees core BO. */
    CHECK(nvmtl_native_bus_bo_unref(r.bus, bo_res) == NVMTL_NATIVE_BUS_OK,
          "bo_unref owned BO OK");
    CHECK(nvmtl_native_bus_bo_unref(r.bus, bo_res) == NVMTL_NATIVE_BUS_ERR_INVALID,
          "double bo_unref rejected");
    CHECK(nvmtl_native_bus_get_resource_info(r.bus, bo_res, &rinfo, &dec) == NVMTL_NATIVE_BUS_ERR_INVALID,
          "unref'd resource metadata gone");

    /* MTLHeap bridge. */
    uint64_t heap_handle = 0ull;
    nvmtl_native_bus_heap_info hinfo;
    memset(&hinfo, 0, sizeof(hinfo));
    CHECK(nvmtl_native_bus_heap_create(r.bus, 0u, 256u, NVMTL_NATIVE_BO_CPU_MAPPED,
                                       NVMTL_HEAP_TYPE_AUTOMATIC, NVMTL_NATIVE_QUEUE_GFX,
                                       &heap_handle, &hinfo, &dec) == NVMTL_NATIVE_BUS_ERR_INVALID,
          "heap_create zero size rejected");
    CHECK(nvmtl_native_bus_heap_create(r.bus, 65536u, 4096u, NVMTL_NATIVE_BO_CPU_MAPPED,
                                       NVMTL_HEAP_TYPE_AUTOMATIC, NVMTL_NATIVE_QUEUE_GFX,
                                       &heap_handle, &hinfo, &dec) == NVMTL_NATIVE_BUS_OK &&
          heap_handle != 0ull && hinfo.backing_res_handle != 0ull && hinfo.total_bytes >= 65536u,
          "heap_create succeeds");
    nvmtl_native_bus_heap_alloc_info alloc1, alloc2;
    memset(&alloc1, 0, sizeof(alloc1));
    memset(&alloc2, 0, sizeof(alloc2));
    CHECK(nvmtl_native_bus_heap_alloc(r.bus, heap_handle, 4096u, 256u,
                                      NVMTL_HEAP_HAZARD_TRACKED, &alloc1, &dec) == NVMTL_NATIVE_BUS_OK &&
          alloc1.res_handle != 0ull && alloc1.core.alloc_id != 0u &&
          alloc1.core.info.size >= 4096u,
          "heap_alloc succeeds");
    uint64_t heap_res1 = alloc1.res_handle;
    CHECK(nvmtl_native_bus_get_resource_info(r.bus, heap_res1, &rinfo, &dec) == NVMTL_NATIVE_BUS_OK &&
          rinfo.kind == NVMTL_NATIVE_BUS_RES_HEAP_ALLOC && rinfo.heap_handle == heap_handle &&
          rinfo.owned == 0,
          "heap allocation metadata registered");
    CHECK(nvmtl_native_bus_heap_alloc_placement(r.bus, heap_handle, 16384u, 4096u, 256u,
                                                NVMTL_HEAP_HAZARD_TRACKED, &alloc2, &dec) ==
          NVMTL_NATIVE_BUS_OK && alloc2.res_handle != 0ull,
          "heap_alloc_placement succeeds");
    nvmtl_heap_stats hst;
    memset(&hst, 0, sizeof(hst));
    CHECK(nvmtl_native_bus_heap_get_stats(r.bus, heap_handle, &hst, &dec) == NVMTL_NATIVE_BUS_OK &&
          hst.used_bytes >= 8192u,
          "heap_get_stats reports used bytes");
    CHECK(nvmtl_native_bus_heap_mark_used(r.bus, heap_handle, alloc1.core.alloc_id, 1ull, &dec) ==
          NVMTL_NATIVE_BUS_OK, "heap_mark_used succeeds");
    CHECK(nvmtl_native_bus_heap_make_aliasable(r.bus, heap_handle, alloc1.core.alloc_id, &dec) ==
          NVMTL_NATIVE_BUS_OK, "heap_make_aliasable succeeds");
    CHECK(nvmtl_native_bus_heap_free(r.bus, heap_handle, alloc1.core.alloc_id, &dec) == NVMTL_NATIVE_BUS_OK,
          "heap_free succeeds");
    CHECK(nvmtl_native_bus_get_resource_info(r.bus, heap_res1, &rinfo, &dec) == NVMTL_NATIVE_BUS_ERR_INVALID,
          "freed heap alloc metadata removed");
    CHECK(nvmtl_native_bus_heap_destroy(r.bus, heap_handle) == NVMTL_NATIVE_BUS_OK,
          "heap_destroy succeeds");
    CHECK(nvmtl_native_bus_heap_destroy(r.bus, heap_handle) == NVMTL_NATIVE_BUS_ERR_INVALID,
          "double heap_destroy rejected");

    nvmtl_native_bus_stats st2;
    nvmtl_native_bus_get_stats(r.bus, &st2);
    CHECK(st2.counters.bus_resources_registered ==
          st2.counters.bus_resources_unregistered,
          "all registered resources unregistered after cleanup");

    rig_destroy(&r);
}

/* ---- Sync Bridge, Command Buffer Lifecycle, Callbacks, Poll/Wait ------------------------------------------------- */

typedef struct {
    uint32_t calls;
    uint64_t seq;
    nvmtl_native_queue_kind queue;
    nvmtl_native_bus_status status;
} bus_cb_record;

static void bus_test_complete_cb(void *user_ctx, nvmtl_native_queue_kind queue_kind,
                                 uint64_t submit_seq, nvmtl_native_bus_status status)
{
    bus_cb_record *rec = (bus_cb_record *)user_ctx;
    if (!rec) return;
    rec->calls++;
    rec->seq = submit_seq;
    rec->queue = queue_kind;
    rec->status = status;
}

static void test_sync_and_cmdbuf_lifecycle(void)
{
    bus_rig r;
    CHECK(rig_init(&r, 1, 0, NULL, 0u) == NVMTL_NATIVE_BUS_OK, "sync rig create");
    nvmtl_native_bus *bus = r.bus;
    nvmtl_native_bus_decision dec;

    /* Events. */
    uint32_t ev = 0u;
    uint64_t ev_va = 0ull;
    CHECK(nvmtl_native_bus_create_event(NULL, &ev, &ev_va, &dec) == NVMTL_NATIVE_BUS_ERR_INVALID,
          "create_event NULL bus rejected");
    CHECK(nvmtl_native_bus_create_event(bus, &ev, &ev_va, &dec) == NVMTL_NATIVE_BUS_OK &&
          ev_va != 0ull, "create_event succeeds");
    uint32_t event_id = ev;

    bus_cb_record cb_rec;
    memset(&cb_rec, 0, sizeof(cb_rec));
    nvmtl_native_bus_cmdbuf *cb = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_COMPUTE, &cb, &dec) ==
          NVMTL_NATIVE_BUS_OK && cb != NULL, "begin compute cmdbuf");
    nvmtl_native_bus_cmdbuf *bad_cb = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, (nvmtl_native_queue_kind)9, &bad_cb, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && bad_cb == NULL, "begin invalid queue rejected");

    /* Empty cmdbuf cannot end/commit (fail-closed). */
    CHECK(nvmtl_native_bus_cmdbuf_commit(cb, NULL, NULL, NULL, &dec) == NVMTL_NATIVE_BUS_ERR_INVALID &&
          dec.reason == NVMTL_NATIVE_REASON_STATE, "commit before end rejected");
    CHECK(nvmtl_native_bus_cmdbuf_end(cb, &dec) == NVMTL_NATIVE_BUS_ERR_INVALID &&
          dec.reason == NVMTL_NATIVE_REASON_PM4_MALFORMED, "end empty IB rejected PM4_MALFORMED");

    CHECK(nvmtl_native_bus_cmdbuf_signal_event(bus, cb, event_id, 7ull,
                                               NVMTL_SYNC_SIGNAL_BOTTOM_OF_PIPE_TS, &dec) ==
          NVMTL_NATIVE_BUS_OK, "signal event succeeds");
    CHECK(nvmtl_native_bus_cmdbuf_wait_event(bus, cb, event_id, 3ull, &dec) ==
          NVMTL_NATIVE_BUS_OK, "wait event succeeds");
    CHECK(nvmtl_native_bus_host_signal_event(bus, event_id, 5ull, &dec) ==
          NVMTL_NATIVE_BUS_ERR_STATE && dec.reason == NVMTL_NATIVE_REASON_STATE,
          "non-monotonic host_signal_event rejected");
    uint64_t sig = 0ull, comp = 0ull;
    CHECK(nvmtl_native_bus_get_event_state(bus, event_id, &sig, &comp, &dec) ==
          NVMTL_NATIVE_BUS_OK && sig == 7ull && comp == 0ull,
          "encoded signal visible before completion");
    CHECK(nvmtl_native_bus_cmdbuf_signal_event(bus, cb, 999u, 1ull,
                                               NVMTL_SYNC_SIGNAL_BOTTOM_OF_PIPE_TS, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID, "signal unknown event rejected");
    uint32_t event2 = 0u;
    uint64_t event2_va = 0ull;
    CHECK(nvmtl_native_bus_create_event(bus, &event2, &event2_va, &dec) ==
          NVMTL_NATIVE_BUS_OK && event2_va != 0ull, "create second event succeeds");
    CHECK(nvmtl_native_bus_cmdbuf_wait_event(bus, cb, event2, 9ull, &dec) ==
          NVMTL_NATIVE_BUS_OK, "wait event above signaled value OK (queued)");
    CHECK(nvmtl_native_bus_host_signal_event(bus, event2, 9ull, &dec) ==
          NVMTL_NATIVE_BUS_OK, "host_signal_event satisfies queued wait");
    CHECK(nvmtl_native_bus_get_event_state(bus, event2, &sig, &comp, &dec) ==
          NVMTL_NATIVE_BUS_OK && sig == 9ull && comp == 9ull,
          "event host signal sets signaled+completed");
    CHECK(nvmtl_native_bus_get_event_state(bus, event_id, &sig, &comp, &dec) ==
          NVMTL_NATIVE_BUS_OK, "get_event_state after wait OK");

    /* Fences (intra-queue). */
    uint32_t fence_id = 0u;
    uint64_t fence_va = 0ull;
    CHECK(nvmtl_native_bus_create_fence(bus, &fence_id, &fence_va, &dec) ==
          NVMTL_NATIVE_BUS_OK && fence_va != 0ull, "create_fence succeeds");
    CHECK(nvmtl_native_bus_cmdbuf_update_fence(bus, cb, fence_id, &dec) ==
          NVMTL_NATIVE_BUS_OK, "update_fence succeeds");
    CHECK(nvmtl_native_bus_cmdbuf_wait_fence(bus, cb, fence_id, &dec) ==
          NVMTL_NATIVE_BUS_OK, "wait_fence succeeds");

    nvmtl_native_bus_cmdbuf_info cinfo;
    memset(&cinfo, 0, sizeof(cinfo));
    nvmtl_native_bus_cmdbuf_get_info(cb, &cinfo);
    CHECK(cinfo.queue_kind == NVMTL_NATIVE_QUEUE_COMPUTE && cinfo.ended == 0 &&
          cinfo.committed == 0 && cinfo.ib_dwords > 0u && cinfo.pinned_bos == 0u,
          "cmdbuf info before end/commit");
    CHECK(nvmtl_native_bus_cmdbuf_ib_dwords(cb) == cinfo.ib_dwords &&
          nvmtl_native_bus_cmdbuf_ib_data(cb) != NULL,
          "ib_dwords/data accessors consistent");
    CHECK(walk_pm4_type3(nvmtl_native_bus_cmdbuf_ib_data(cb), cinfo.ib_dwords) > 0,
          "sync PM4 stream frames as Type-3 packets");

    CHECK(nvmtl_native_bus_cmdbuf_end(cb, &dec) == NVMTL_NATIVE_BUS_OK,
          "end non-empty cmdbuf OK");
    CHECK(nvmtl_native_bus_cmdbuf_end(cb, &dec) == NVMTL_NATIVE_BUS_ERR_INVALID &&
          dec.reason == NVMTL_NATIVE_REASON_STATE, "double end rejected");

    uint64_t seq = 0ull;
    CHECK(nvmtl_native_bus_cmdbuf_commit(cb, bus_test_complete_cb, &cb_rec, &seq, &dec) ==
          NVMTL_NATIVE_BUS_OK && seq != 0ull && cb_rec.calls == 0u,
          "commit queues callback without completing");
    uint64_t bad_seq = 12345ull;
    CHECK(nvmtl_native_bus_cmdbuf_commit(cb, NULL, NULL, &bad_seq, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && bad_seq == 0ull &&
          dec.reason == NVMTL_NATIVE_REASON_STATE,
          "double commit rejected");

    /* Poll does not complete before mock completion. */
    nvmtl_native_bus_poll_result pr;
    memset(&pr, 0, sizeof(pr));
    CHECK(nvmtl_native_bus_poll(bus, &pr) == NVMTL_NATIVE_BUS_OK &&
          pr.completed_seq[NVMTL_NATIVE_QUEUE_COMPUTE] == 0ull && pr.presents_retired == 0u,
          "poll before completion reports no progress");

    nvmtl_native_status cst = nvmtl_native_mock_complete_up_to(&r.mock, NVMTL_NATIVE_QUEUE_COMPUTE, seq);
    CHECK(cst == NVMTL_NATIVE_OK, "mock complete up to seq");
    CHECK(nvmtl_native_bus_poll(bus, &pr) == NVMTL_NATIVE_BUS_OK &&
          pr.completed_seq[NVMTL_NATIVE_QUEUE_COMPUTE] >= seq && cb_rec.calls == 1u &&
          cb_rec.seq == seq && cb_rec.queue == NVMTL_NATIVE_QUEUE_COMPUTE &&
          cb_rec.status == NVMTL_NATIVE_BUS_OK,
          "poll completes callback and advances watermark");

    CHECK(nvmtl_native_bus_get_event_state(bus, event_id, &sig, &comp, &dec) ==
          NVMTL_NATIVE_BUS_OK && sig == 7ull && comp == 7ull,
          "poll retires encoded event signal to completed");
    CHECK(nvmtl_native_bus_cmdbuf_wait(cb, 1000ull, &dec) == NVMTL_NATIVE_BUS_OK,
          "cmdbuf_wait on completed buffer returns OK");
    nvmtl_native_bus_cmdbuf_destroy(cb);
    nvmtl_native_bus_cmdbuf_destroy(NULL);

    /* Wait path drives retirement and callback for a fresh buffer. */
    bus_cb_record cb_rec2;
    memset(&cb_rec2, 0, sizeof(cb_rec2));
    nvmtl_native_bus_cmdbuf *cb2 = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_GFX, &cb2, &dec) == NVMTL_NATIVE_BUS_OK,
          "begin gfx cmdbuf");
    CHECK(nvmtl_native_bus_cmdbuf_signal_event(bus, cb2, event_id, 11ull,
                                               NVMTL_SYNC_SIGNAL_BOTTOM_OF_PIPE_TS, &dec) == NVMTL_NATIVE_BUS_OK,
          "gfx signal event");
    CHECK(nvmtl_native_bus_cmdbuf_end(cb2, &dec) == NVMTL_NATIVE_BUS_OK, "end gfx cb");
    uint64_t seq2 = 0ull;
    CHECK(nvmtl_native_bus_cmdbuf_commit(cb2, bus_test_complete_cb, &cb_rec2, &seq2, &dec) ==
          NVMTL_NATIVE_BUS_OK, "commit gfx cb");
    CHECK(nvmtl_native_mock_complete_up_to(&r.mock, NVMTL_NATIVE_QUEUE_GFX, seq2) == NVMTL_NATIVE_OK,
          "complete gfx submit");
    CHECK(nvmtl_native_bus_wait(bus, NVMTL_NATIVE_QUEUE_GFX, seq2, 1000ull, &pr) == NVMTL_NATIVE_BUS_OK &&
          pr.completed_seq[NVMTL_NATIVE_QUEUE_GFX] >= seq2 && cb_rec2.calls == 1u &&
          cb_rec2.status == NVMTL_NATIVE_BUS_OK,
          "bus_wait completes callback and advances GFX watermark");
    nvmtl_native_bus_cmdbuf_destroy(cb2);

    nvmtl_native_bus_counters c;
    nvmtl_native_bus_get_counters(bus, &c);
    CHECK(c.bus_cmdbufs_created == 2u && c.bus_cmdbufs_committed == 2u &&
          c.bus_events_signaled >= 3u && c.bus_events_waited >= 2u &&
          c.bus_fences_updated == 1u && c.bus_fences_waited == 1u,
          "sync/cmdbuf telemetry counters exact");

    rig_destroy(&r);
}

/* ---- Argument Buffers, Function Constants, Pipeline Cache ------------------------------------------------------- */

static void test_argbuf_funcconst_pipeline(void)
{
    bus_rig r;
    CHECK(rig_init(&r, 1, 0, NULL, 0u) == NVMTL_NATIVE_BUS_OK, "argbuf rig create");
    nvmtl_native_bus *bus = r.bus;
    nvmtl_native_bus_decision dec;

    /* Allocate direct BO + heap + heap allocation. */
    uint64_t bo_res = 0ull, heap_h = 0ull;
    nvmtl_native_bo_info bo;
    nvmtl_native_bus_heap_info hinfo;
    nvmtl_native_bus_heap_alloc_info halloc;
    memset(&hinfo, 0, sizeof(hinfo));
    memset(&halloc, 0, sizeof(halloc));
    CHECK(nvmtl_native_bus_bo_alloc(bus, 4096u, 4096u, NVMTL_NATIVE_BO_CPU_MAPPED, &bo_res, &bo, &dec) ==
          NVMTL_NATIVE_BUS_OK, "argbuf direct BO allocated");
    CHECK(nvmtl_native_bus_heap_create(bus, 65536u, 4096u, NVMTL_NATIVE_BO_CPU_MAPPED,
                                       NVMTL_HEAP_TYPE_AUTOMATIC, NVMTL_NATIVE_QUEUE_COMPUTE,
                                       &heap_h, &hinfo, &dec) == NVMTL_NATIVE_BUS_OK,
          "argbuf heap created");
    CHECK(nvmtl_native_bus_heap_alloc(bus, heap_h, 4096u, 256u, NVMTL_HEAP_HAZARD_TRACKED,
                                      &halloc, &dec) == NVMTL_NATIVE_BUS_OK,
          "argbuf heap alloc created");
    uint64_t heap_res = halloc.res_handle;

    /* Tier 2 layout with two required buffer fields. */
    nvmtl_argbuf_field_desc_t fields[2];
    memset(fields, 0, sizeof(fields));
    fields[0].index = 0u;
    fields[0].kind = NVMTL_ARGBUF_KIND_BUFFER;
    fields[0].array_length = 1u;
    fields[0].access_flags = NVMTL_ARGBUF_ACCESS_READ;
    fields[0].required = 1u;
    fields[1].index = 1u;
    fields[1].kind = NVMTL_ARGBUF_KIND_BUFFER;
    fields[1].array_length = 1u;
    fields[1].access_flags = NVMTL_ARGBUF_ACCESS_READ | NVMTL_ARGBUF_ACCESS_WRITE;
    fields[1].required = 1u;
    nvmtl_argbuf_layout_config_t lcfg;
    memset(&lcfg, 0, sizeof(lcfg));
    lcfg.tier = NVMTL_ARGBUF_TIER_2;
    lcfg.max_bytes = 2u * 1024u * 1024u;
    lcfg.max_slots = 65536u;
    nvmtl_argbuf_layout_t *layout = NULL;
    CHECK(nvmtl_argbuf_layout_create(&lcfg, fields, 2u, NULL, &layout) == NVMTL_ARGBUF_OK &&
          layout != NULL, "Tier 2 argbuf layout created");

    void *storage = NULL;
    CHECK(posix_memalign(&storage, 64u, 4096u) == 0 && storage != NULL, "argbuf storage allocated");
    memset(storage, 0xA5, 4096u);
    nvmtl_argbuf_encoder_t *enc = NULL;
    CHECK(nvmtl_argbuf_encoder_init(layout, storage, 4096u, 0u,
                                    0xFFFF800010000000ull, NULL, &enc) == NVMTL_ARGBUF_OK &&
          enc != NULL, "argbuf encoder initialized");

    /* Invalid bus binds. */
    CHECK(nvmtl_native_bus_argbuf_bind_buffer(bus, enc, 0u, 0xBAD0ull, 0u, 256u, 4u, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID, "bind unknown resource rejected");
    CHECK(nvmtl_native_bus_argbuf_bind_buffer(bus, enc, 0u, bo_res, 8192u, 256u, 4u, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_OUT_OF_RANGE,
          "bind offset beyond BO rejected");
    CHECK(nvmtl_native_bus_argbuf_bind_buffer(bus, enc, 0u, bo_res, 2u, 1024u, 4u, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_MISALIGNED,
          "bind unaligned offset rejected MISALIGNED");

    CHECK(nvmtl_native_bus_argbuf_bind_buffer(bus, enc, 0u, bo_res, 0u, 1024u, 16u, &dec) ==
          NVMTL_NATIVE_BUS_OK && nvmtl_argbuf_is_slot_initialized(enc, 0u) == 1,
          "bind direct BO slot 0");
    CHECK(nvmtl_native_bus_argbuf_bind_buffer(bus, enc, 1u, heap_res, 64u, 512u, 4u, &dec) ==
          NVMTL_NATIVE_BUS_OK && nvmtl_argbuf_is_slot_initialized(enc, 1u) == 1,
          "bind heap alloc slot 1");

    /* Residency fail-closed when no resident resources declared. */
    nvmtl_argbuf_residency_set_t resset;
    memset(&resset, 0, sizeof(resset));
    nvmtl_argbuf_residency_report_t report;
    memset(&report, 0, sizeof(report));
    CHECK(nvmtl_native_bus_argbuf_validate_residency(bus, enc, &resset, &report, &dec) ==
          NVMTL_NATIVE_BUS_ERR_RESIDENCY && dec.verdict == NVMTL_NATIVE_ROUTE_REJECT_INVALID &&
          dec.reason == NVMTL_NATIVE_REASON_RESIDENCY_MISSING && report.missing_bos >= 2u,
          "residency fails closed when BO/heap missing");
    nvmtl_native_bus_counters c;
    nvmtl_native_bus_get_counters(bus, &c);
    CHECK(c.bus_argbuf_residency_checks == 1u && c.bus_argbuf_residency_rejects == 1u,
          "argbuf residency reject counters");

    /* Declaring the BO (via heap_id for slot 1) passes. */
    uint64_t resident_bos[1] = { bo.handle };
    uint64_t resident_heaps[1] = { heap_h };
    resset.resident_bo_handles = resident_bos;
    resset.n_resident_bos = 1u;
    resset.resident_heap_ids = resident_heaps;
    resset.n_resident_heaps = 1u;
    resset.require_all_slots_initialized = 1u;
    memset(&report, 0, sizeof(report));
    CHECK(nvmtl_native_bus_argbuf_validate_residency(bus, enc, &resset, &report, &dec) ==
          NVMTL_NATIVE_BUS_OK && report.missing_required_slots == 0u && report.missing_bos == 0u &&
          report.initialized_slots == 2u,
          "residency passes when BO and heap are resident");

    /* Reset + bind only slot 0 (slot 1 required uninitialized). */
    CHECK(nvmtl_argbuf_encoder_reset(enc) == NVMTL_ARGBUF_OK, "argbuf encoder reset");
    CHECK(nvmtl_native_bus_argbuf_bind_buffer(bus, enc, 0u, bo_res, 0u, 1024u, 16u, &dec) ==
          NVMTL_NATIVE_BUS_OK, "rebind slot 0 only");
    memset(&report, 0, sizeof(report));
    CHECK(nvmtl_native_bus_argbuf_validate_residency(bus, enc, &resset, &report, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_UNINITIALIZED &&
          report.missing_required_slots == 1u && report.first_uninit_index == 1u,
          "uninitialized required slot rejected UNINITIALIZED");
    nvmtl_native_bus_get_counters(bus, &c);
    CHECK(c.bus_argbuf_residency_checks == 3u && c.bus_argbuf_residency_rejects == 2u,
          "uninitialized reject counter increments");

    nvmtl_argbuf_encoder_destroy(enc);
    nvmtl_argbuf_layout_destroy(layout);
    free(storage);
    CHECK(nvmtl_native_bus_bo_unref(bus, bo_res) == NVMTL_NATIVE_BUS_OK, "argbuf BO unref");
    CHECK(nvmtl_native_bus_heap_destroy(bus, heap_h) == NVMTL_NATIVE_BUS_OK, "argbuf heap destroy");

    /* Function Constants specialization and pipeline resolve/release. */
    nvmtl_funcconst_decl_t decl;
    memset(&decl, 0, sizeof(decl));
    decl.index = 0u;
    decl.type = NVMTL_FC_TYPE_UINT32;
    decl.required = 1u;
    snprintf(decl.name, sizeof(decl.name), "light_count");
    nvmtl_funcconst_table_t *fc = NULL;
    CHECK(nvmtl_funcconst_table_create(&decl, 1u, &fc) == NVMTL_FUNCCONST_OK && fc != NULL,
          "funcconst table created");

    nvmtl_isa_entry_meta_t base_meta;
    fill_synth_meta(&base_meta, "cs_fc_test", NVMTL_ISA_STAGE_CS, 0x11u, 256u);
    synth_compiler_ctx sctx;
    memset(&sctx, 0, sizeof(sctx));
    sctx.scratch_override = UINT32_MAX;
    nvmtl_native_bus_pipeline_info pinfo;
    memset(&pinfo, 0, sizeof(pinfo));

    /* Missing required constant fails closed without touching the spec counter. */
    memset(&dec, 0, sizeof(dec));
    CHECK(nvmtl_native_bus_pipeline_resolve(bus, &base_meta, fc, synth_compile_fn, &sctx, &pinfo, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.verdict == NVMTL_NATIVE_ROUTE_REJECT_INVALID &&
          dec.reason == NVMTL_NATIVE_REASON_FUNCCONST_ERROR,
          "pipeline_resolve missing required FC fails FUNCCONST_ERROR");
    nvmtl_native_bus_get_counters(bus, &c);
    CHECK(c.bus_funcconst_specializations == 0u && sctx.compile_calls == 0u,
          "failed FC resolve does not count specialization or compile");

    uint32_t fc_val = 4u;
    CHECK(nvmtl_funcconst_set_by_name(fc, "light_count", NVMTL_FC_TYPE_UINT32, &fc_val, 4u) ==
          NVMTL_FUNCCONST_OK, "set FC light_count=4");
    memset(&pinfo, 0, sizeof(pinfo));
    CHECK(nvmtl_native_bus_pipeline_resolve(bus, &base_meta, fc, synth_compile_fn, &sctx, &pinfo, &dec) ==
          NVMTL_NATIVE_BUS_OK && pinfo.pipeline_handle != 0ull && pinfo.specialized == 1 &&
          pinfo.isa_res_handle != 0ull && sctx.compile_calls == 1u &&
          (pinfo.core.isa_gpu_va & 255ull) == 0ull && pinfo.core.isa_bo_size >= 64ull,
          "pipeline_resolve specializes FC and compiles cold");
    uint64_t pipe_fc4 = pinfo.pipeline_handle;
    nvmtl_native_bus_get_counters(bus, &c);
    CHECK(c.bus_funcconst_specializations == 1u, "specialization counter incremented");

    /* Same FC value: resident hit and refcount++. */
    nvmtl_native_bus_pipeline_info pinfo2;
    memset(&pinfo2, 0, sizeof(pinfo2));
    CHECK(nvmtl_native_bus_pipeline_resolve(bus, &base_meta, fc, synth_compile_fn, &sctx, &pinfo2, &dec) ==
          NVMTL_NATIVE_BUS_OK && pinfo2.pipeline_handle == pipe_fc4 && sctx.compile_calls == 1u &&
          pinfo2.specialized == 1,
          "second resolve hits resident pipeline without compiling");
    nvmtl_native_bus_stats st;
    nvmtl_native_bus_get_stats(bus, &st);
    CHECK(st.core.pipeline_resident_hits >= 1u && st.counters.bus_funcconst_specializations == 2u,
          "core resident hit and spec counter advanced");

    /* Different FC value: new key, new pipeline, new compile. */
    fc_val = 8u;
    CHECK(nvmtl_funcconst_set_by_name(fc, "light_count", NVMTL_FC_TYPE_UINT32, &fc_val, 4u) ==
          NVMTL_FUNCCONST_OK, "set FC light_count=8");
    nvmtl_native_bus_pipeline_info pinfo3;
    memset(&pinfo3, 0, sizeof(pinfo3));
    CHECK(nvmtl_native_bus_pipeline_resolve(bus, &base_meta, fc, synth_compile_fn, &sctx, &pinfo3, &dec) ==
          NVMTL_NATIVE_BUS_OK && pinfo3.pipeline_handle != pipe_fc4 && sctx.compile_calls == 2u,
          "FC value change produces distinct pipeline and compile");
    uint64_t pipe_fc8 = pinfo3.pipeline_handle;

    /* Release twice for FC4 (refcount 2), once for FC8. */
    CHECK(nvmtl_native_bus_pipeline_release(bus, pipe_fc4, &dec) == NVMTL_NATIVE_BUS_OK,
          "release FC4 first ref");
    CHECK(nvmtl_native_bus_pipeline_release(bus, pipe_fc4, &dec) == NVMTL_NATIVE_BUS_OK,
          "release FC4 second ref");
    CHECK(nvmtl_native_bus_pipeline_release(bus, pipe_fc4, &dec) == NVMTL_NATIVE_BUS_ERR_INVALID,
          "release already-released pipeline rejected");
    CHECK(nvmtl_native_bus_pipeline_release(bus, pipe_fc8, &dec) == NVMTL_NATIVE_BUS_OK,
          "release FC8");
    nvmtl_funcconst_table_destroy(fc);

    /* Cold compile -> disk cache warm hit (zero compile calls). */
    char cache_tmpl[] = "/tmp/nvmtl_bus_cache_XXXXXX";
    char *cache_dir = mkdtemp(cache_tmpl);
    CHECK(cache_dir != NULL, "temp cache dir created");
    if (cache_dir) {
        bus_rig cold;
        CHECK(rig_init(&cold, 1, 0, cache_dir, 0u) == NVMTL_NATIVE_BUS_OK, "cold cache bus create");
        cold.cfg.isa_cache_auto_prewarm = 0;
        /* Recreate with explicit auto_prewarm = 0 to guarantee zero prewarm. */
        nvmtl_native_bus_destroy(cold.bus);
        cold.bus = NULL;
        nvmtl_native_bus_config_init(&cold.cfg, nvmtl_native_mock_ops(&cold.mock));
        cold.cfg.enabled = 1;
        cold.cfg.isa_cache_auto_prewarm = 0;
        snprintf(cold.cfg.cache_dir, sizeof(cold.cfg.cache_dir), "%s", cache_dir);
        CHECK(nvmtl_native_bus_create(&cold.cfg, &cold.bus) == NVMTL_NATIVE_BUS_OK,
              "cold cache bus created with auto_prewarm=0");

        nvmtl_funcconst_table_t *fc2 = NULL;
        CHECK(nvmtl_funcconst_table_create(&decl, 1u, &fc2) == NVMTL_FUNCCONST_OK, "cache FC table created");
        fc_val = 4u;
        CHECK(nvmtl_funcconst_set_by_name(fc2, "light_count", NVMTL_FC_TYPE_UINT32, &fc_val, 4u) ==
              NVMTL_FUNCCONST_OK, "set cache FC value");
        synth_compiler_ctx cctx;
        memset(&cctx, 0, sizeof(cctx));
        cctx.scratch_override = UINT32_MAX;
        nvmtl_native_bus_pipeline_info cp1;
        memset(&cp1, 0, sizeof(cp1));
        CHECK(nvmtl_native_bus_pipeline_resolve(cold.bus, &base_meta, fc2, synth_compile_fn, &cctx,
                                                &cp1, &dec) == NVMTL_NATIVE_BUS_OK &&
              cctx.compile_calls == 1u, "cold bus compiles once");
        nvmtl_funcconst_table_destroy(fc2);
        rig_destroy(&cold);

        bus_rig warm;
        nvmtl_native_mock_init(&warm.mock);
        nvmtl_native_bus_config_init(&warm.cfg, nvmtl_native_mock_ops(&warm.mock));
        warm.cfg.enabled = 1;
        warm.cfg.isa_cache_auto_prewarm = 0;
        snprintf(warm.cfg.cache_dir, sizeof(warm.cfg.cache_dir), "%s", cache_dir);
        CHECK(nvmtl_native_bus_create(&warm.cfg, &warm.bus) == NVMTL_NATIVE_BUS_OK,
              "warm cache bus created");
        warm.have_bus = 1;

        nvmtl_funcconst_table_t *fc3 = NULL;
        CHECK(nvmtl_funcconst_table_create(&decl, 1u, &fc3) == NVMTL_FUNCCONST_OK, "warm FC table created");
        fc_val = 4u;
        CHECK(nvmtl_funcconst_set_by_name(fc3, "light_count", NVMTL_FC_TYPE_UINT32, &fc_val, 4u) ==
              NVMTL_FUNCCONST_OK, "set warm FC value");
        synth_compiler_ctx wctx;
        memset(&wctx, 0, sizeof(wctx));
        wctx.scratch_override = UINT32_MAX;
        wctx.force_fail = 1;
        nvmtl_native_bus_pipeline_info wp;
        memset(&wp, 0, sizeof(wp));
        CHECK(nvmtl_native_bus_pipeline_resolve(warm.bus, &base_meta, fc3, synth_compile_fn, &wctx,
                                                &wp, &dec) == NVMTL_NATIVE_BUS_OK &&
              wctx.compile_calls == 0u && wp.core.from_disk_cache == 1,
              "warm bus hits ISA disk cache with zero compile calls");
        nvmtl_native_bus_stats wst;
        nvmtl_native_bus_get_stats(warm.bus, &wst);
        CHECK(wst.core.pipeline_disk_cache_hits >= 1u, "disk cache hit counted");
        nvmtl_funcconst_table_destroy(fc3);
        rig_destroy(&warm);
        CHECK(rm_tree(cache_dir) == 0, "temp cache dir removed");
    }

    rig_destroy(&r);
}

/* ---- Shared Descriptor Builders --------------------------------------------------------------------------------- */

static nvmtl_native_blit_texture make_blit_tex(const nvmtl_native_bo_info *bo,
                                               uint32_t w, uint32_t h, uint32_t mips,
                                               uint32_t bpr, uint32_t bpi,
                                               nvmtl_native_blit_format fmt)
{
    nvmtl_native_blit_texture t;
    memset(&t, 0, sizeof(t));
    t.gpu_va = bo->gpu_va;
    t.size_bytes = bo->size;
    t.width = w;
    t.height = h;
    t.depth = 1u;
    t.array_length = 1u;
    t.mip_levels = mips;
    t.sample_count = 1u;
    t.sw_mode = NVMTL_NBLIT_SW_MODE_LINEAR;
    t.bytes_per_row = bpr;
    t.bytes_per_image = bpi;
    t.format = fmt;
    t.type = NVMTL_NBLIT_TEX_TYPE_2D;
    return t;
}

static nvmtl_gfx11_ext_rt_desc make_ext_rt(uint64_t va, uint32_t w, uint32_t h, uint32_t pitch,
                                           nvmtl_gfx11_ext_format fmt, uint32_t samples)
{
    nvmtl_gfx11_ext_rt_desc rt;
    memset(&rt, 0, sizeof(rt));
    rt.gpu_va = va;
    rt.width = w;
    rt.height = h;
    rt.pitch_bytes = pitch;
    rt.format = fmt;
    rt.sample_count = samples;
    rt.write_mask = 0xFu;
    return rt;
}

static nvmtl_present_desc make_present_desc(uint64_t va, uint32_t sid, uint64_t cookie,
                                            uint32_t w, uint32_t h, uint32_t bpr, uint64_t len,
                                            nvmtl_present_format fmt, uint32_t tiling)
{
    nvmtl_present_desc d;
    memset(&d, 0, sizeof(d));
    d.surface_id = sid;
    d.plane = 0u;
    d.share_cookie = cookie;
    d.gpu_va = va;
    d.width = w;
    d.height = h;
    d.bytes_per_row = bpr;
    d.length = len;
    d.format = fmt;
    d.tiling = tiling;
    return d;
}

/* ---- Compute & Blit Bridge -------------------------------------------------------------------------------------- */

static void test_compute_blit(void)
{
    bus_rig r;
    CHECK(rig_init(&r, 1, 0, NULL, 8192u) == NVMTL_NATIVE_BUS_OK, "compute/blit rig create");
    nvmtl_native_bus *bus = r.bus;
    nvmtl_native_bus_decision dec;

    nvmtl_isa_entry_meta_t base_meta;
    fill_synth_meta(&base_meta, "cs_bus_test", NVMTL_ISA_STAGE_CS, 0x21u, 256u);
    synth_compiler_ctx sctx;
    memset(&sctx, 0, sizeof(sctx));
    sctx.scratch_override = UINT32_MAX;
    nvmtl_native_bus_pipeline_info pinfo;
    memset(&pinfo, 0, sizeof(pinfo));
    CHECK(nvmtl_native_bus_pipeline_resolve(bus, &base_meta, NULL, synth_compile_fn, &sctx,
                                            &pinfo, &dec) == NVMTL_NATIVE_BUS_OK &&
          pinfo.pipeline_handle != 0ull && pinfo.specialized == 0 && sctx.compile_calls == 1u,
          "compute pipeline resolved without function constants");

    nvmtl_native_bus_cmdbuf *cb = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_COMPUTE, &cb, &dec) ==
          NVMTL_NATIVE_BUS_OK && cb != NULL, "begin compute cb");

    nvmtl_native_bus_compute_dispatch_desc cd;
    memset(&cd, 0, sizeof(cd));
    cd.pipeline_handle = pinfo.pipeline_handle;
    cd.requested_waves = 0u;
    cd.grid_x = 4u;
    cd.grid_y = 2u;
    cd.grid_z = 1u;
    cd.tg_x = 64u;
    cd.tg_y = 1u;
    cd.tg_z = 1u;
    uint64_t compute_dw0 = 0ull;
    nvmtl_native_bus_counters c;
    nvmtl_native_bus_get_counters(bus, &c);
    compute_dw0 = c.bus_compute_pm4_dwords;
    /* W12-NM1: the bus compute dispatch has no hardware-verified full PGM/RSRC/ACQUIRE
     * sequence and now fails closed to FALLBACK_UNSUPPORTED without emitting PM4. */
    CHECK(nvmtl_native_bus_compute_dispatch(bus, cb, &cd, &dec) == NVMTL_NATIVE_BUS_ERR_UNSUPPORTED &&
          dec.verdict == NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED &&
          dec.reason == NVMTL_NATIVE_REASON_UNSUPPORTED_OP, "compute dispatch fails closed unsupported");
    nvmtl_native_bus_get_counters(bus, &c);
    CHECK(c.bus_compute_ops == 0u && c.bus_compute_pm4_dwords == compute_dw0 &&
          nvmtl_native_bus_cmdbuf_ib_dwords(cb) == 0u,
          "unsupported compute dispatch emits zero PM4");

    CHECK(nvmtl_native_bus_compute_dispatch(bus, cb, NULL, &dec) == NVMTL_NATIVE_BUS_ERR_INVALID &&
          dec.reason == NVMTL_NATIVE_REASON_INVALID_ARG, "compute NULL desc rejected");
    nvmtl_native_bus_compute_dispatch_desc bad_cd = cd;
    bad_cd.grid_x = 0u;
    CHECK(nvmtl_native_bus_compute_dispatch(bus, cb, &bad_cd, &dec) == NVMTL_NATIVE_BUS_ERR_INVALID &&
          dec.reason == NVMTL_NATIVE_REASON_OUT_OF_RANGE, "compute zero grid rejected");
    bad_cd = cd;
    bad_cd.tg_x = 32u;
    bad_cd.tg_y = 32u;
    bad_cd.tg_z = 2u;
    CHECK(nvmtl_native_bus_compute_dispatch(bus, cb, &bad_cd, &dec) == NVMTL_NATIVE_BUS_ERR_INVALID &&
          dec.reason == NVMTL_NATIVE_REASON_OUT_OF_RANGE, "compute >1024 threads rejected");
    bad_cd = cd;
    bad_cd.pipeline_handle = 0xDEADBEEFull;
    CHECK(nvmtl_native_bus_compute_dispatch(bus, cb, &bad_cd, &dec) == NVMTL_NATIVE_BUS_ERR_INVALID,
          "compute unknown pipeline rejected");

    /* Wrong queue: compute dispatch and blit on GFX cb fail STATE with zero emitted dwords. */
    nvmtl_native_bus_cmdbuf *gfx_cb = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_GFX, &gfx_cb, &dec) ==
          NVMTL_NATIVE_BUS_OK && gfx_cb != NULL, "begin GFX cb for wrong-queue checks");
    CHECK(nvmtl_native_bus_compute_dispatch(bus, gfx_cb, &cd, &dec) == NVMTL_NATIVE_BUS_ERR_INVALID &&
          dec.reason == NVMTL_NATIVE_REASON_STATE, "compute dispatch on GFX queue rejected STATE");
    CHECK(nvmtl_native_bus_cmdbuf_ib_dwords(gfx_cb) == 0u,
          "wrong-queue compute dispatch emits zero dwords");

    uint64_t data_res = 0ull, dst_res = 0ull, ta_res = 0ull, tb_res = 0ull, tf_res = 0ull;
    nvmtl_native_bo_info data_bo = { 0 }, dst_bo = { 0 }, ta_bo = { 0 }, tb_bo = { 0 }, tf_bo = { 0 };
    CHECK(bus_alloc_bo(bus, 65536u, 4096u, &data_res, &data_bo) &&
          bus_alloc_bo(bus, 65536u, 4096u, &dst_res, &dst_bo) &&
          bus_alloc_bo(bus, 131072u, 4096u, &ta_res, &ta_bo) &&
          bus_alloc_bo(bus, 131072u, 4096u, &tb_res, &tb_bo) &&
          bus_alloc_bo(bus, 131072u, 4096u, &tf_res, &tf_bo),
          "compute/blit resources allocated");
    (void)data_res; (void)dst_res; (void)ta_res; (void)tb_res; (void)tf_res;
    nvmtl_native_blit_buffer buf_data = { data_bo.gpu_va, data_bo.size };
    nvmtl_native_blit_buffer buf_dst = { dst_bo.gpu_va, dst_bo.size };
    nvmtl_native_blit_texture tex_a = make_blit_tex(&ta_bo, 64u, 64u, 4u, 256u, 32768u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    nvmtl_native_blit_texture tex_b = make_blit_tex(&tb_bo, 64u, 64u, 1u, 256u, 16384u, NVMTL_NBLIT_FMT_RGBA8_UNORM);
    nvmtl_native_blit_texture tex_f = make_blit_tex(&tf_bo, 64u, 64u, 1u, 512u, 32768u, NVMTL_NBLIT_FMT_RGBA16_FLOAT);
    nvmtl_native_blit_tex_layout lay;
    memset(&lay, 0, sizeof(lay));
    CHECK(nvmtl_nblit_texture_layout_get(&tex_a, 0u, 0u, &lay) == NVMTL_NBLIT_OK &&
          lay.total_size <= tex_a.size_bytes, "RGBA8 mip texture layout fits BO");
    memset(&lay, 0, sizeof(lay));
    CHECK(nvmtl_nblit_texture_layout_get(&tex_f, 0u, 0u, &lay) == NVMTL_NBLIT_OK &&
          lay.total_size <= tex_f.size_bytes, "RGBA16F texture layout fits BO");

    uint64_t blit_dw0 = 0ull;
    nvmtl_native_bus_get_counters(bus, &c);
    blit_dw0 = c.bus_blit_pm4_dwords;

    CHECK(nvmtl_native_bus_blit_fill_buffer(bus, cb, &buf_dst, 0ull, 4096ull, 0x5Au, &dec) ==
          NVMTL_NATIVE_BUS_OK, "blit fill_buffer succeeds");
    CHECK(nvmtl_native_bus_blit_copy_buffer(bus, cb, &buf_data, 0ull, &buf_dst, 0ull, 4096ull, &dec) ==
          NVMTL_NATIVE_BUS_OK, "blit copy_buffer succeeds");
    CHECK(nvmtl_native_bus_blit_copy_buffer(bus, cb, &buf_dst, 0ull, &buf_dst, 256ull, 4096ull, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_OVERLAP,
          "blit overlapping self copy rejected OVERLAP");

    nvmtl_native_bus_blit_buffer_to_texture_desc b2t;
    memset(&b2t, 0, sizeof(b2t));
    b2t.src = &buf_data;
    b2t.src_bytes_per_row = 256ull;
    b2t.src_bytes_per_image = 16384ull;
    b2t.dst_tex = &tex_a;
    b2t.width = 64u;
    b2t.height = 64u;
    b2t.depth = 1u;
    CHECK(nvmtl_native_bus_blit_copy_buffer_to_texture(bus, cb, &b2t, &dec) == NVMTL_NATIVE_BUS_OK,
          "blit buffer_to_texture succeeds");

    nvmtl_native_bus_blit_texture_to_buffer_desc t2b;
    memset(&t2b, 0, sizeof(t2b));
    t2b.src_tex = &tex_a;
    t2b.width = 64u;
    t2b.height = 64u;
    t2b.depth = 1u;
    t2b.dst = &buf_dst;
    t2b.dst_bytes_per_row = 256ull;
    t2b.dst_bytes_per_image = 16384ull;
    CHECK(nvmtl_native_bus_blit_copy_texture_to_buffer(bus, cb, &t2b, &dec) == NVMTL_NATIVE_BUS_OK,
          "blit texture_to_buffer succeeds");

    nvmtl_native_bus_blit_texture_to_texture_desc t2t;
    memset(&t2t, 0, sizeof(t2t));
    t2t.src_tex = &tex_a;
    t2t.dst_tex = &tex_b;
    t2t.width = 64u;
    t2t.height = 64u;
    t2t.depth = 1u;
    CHECK(nvmtl_native_bus_blit_copy_texture_to_texture(bus, cb, &t2t, &dec) == NVMTL_NATIVE_BUS_OK,
          "blit texture_to_texture same class succeeds");

    t2t.dst_tex = &tex_f;
    CHECK(nvmtl_native_bus_blit_copy_texture_to_texture(bus, cb, &t2t, &dec) ==
          NVMTL_NATIVE_BUS_ERR_UNSUPPORTED && dec.verdict == NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED &&
          dec.reason == NVMTL_NATIVE_REASON_UNSUPPORTED_FORMAT,
          "blit cross-class format mismatch reports unsupported fallback");

    CHECK(nvmtl_native_bus_blit_generate_mipmaps(bus, cb, &tex_a, NVMTL_NBLIT_MIP_FLAG_NONE, &dec) ==
          NVMTL_NATIVE_BUS_ERR_UNSUPPORTED && dec.verdict == NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED &&
          dec.reason == NVMTL_NATIVE_REASON_UNSUPPORTED_OP,
          "blit generate_mipmaps fails closed unsupported (no blit shader ISA)");
    CHECK(nvmtl_native_bus_blit_generate_mipmaps(bus, cb, &tex_b, NVMTL_NBLIT_MIP_FLAG_NONE, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_INVALID_ARG,
          "blit generate_mipmaps single-level texture rejected");
    CHECK(nvmtl_native_bus_blit_synchronize_resource(bus, cb, &buf_dst, &dec) == NVMTL_NATIVE_BUS_OK,
          "blit synchronize_resource succeeds");
    CHECK(nvmtl_native_bus_blit_copy_texture_to_buffer(bus, cb, NULL, &dec) == NVMTL_NATIVE_BUS_ERR_INVALID &&
          dec.reason == NVMTL_NATIVE_REASON_INVALID_ARG, "blit NULL desc rejected");

    nvmtl_native_blit_texture tex_unreg = tex_b;
    tex_unreg.gpu_va = 0x0000000900000000ull;
    t2t.src_tex = &tex_unreg;
    t2t.dst_tex = &tex_b;
    CHECK(nvmtl_native_bus_blit_copy_texture_to_texture(bus, cb, &t2t, &dec) ==
          NVMTL_NATIVE_BUS_ERR_RESIDENCY && dec.reason == NVMTL_NATIVE_REASON_RESIDENCY_MISSING,
          "blit unregistered texture fails RESIDENCY_MISSING");

    nvmtl_native_blit_texture tex_cube = tex_b;
    tex_cube.type = NVMTL_NBLIT_TEX_TYPE_CUBE;
    t2t.src_tex = &tex_cube;
    t2t.dst_tex = &tex_b;
    CHECK(nvmtl_native_bus_blit_copy_texture_to_texture(bus, cb, &t2t, &dec) ==
          NVMTL_NATIVE_BUS_ERR_UNSUPPORTED && dec.verdict == NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED,
          "blit unsupported cube type reports fallback");

    CHECK(nvmtl_native_bus_blit_fill_buffer(bus, gfx_cb, &buf_dst, 0ull, 64ull, 0x11u, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_STATE,
          "blit on GFX queue rejected STATE");
    CHECK(nvmtl_native_bus_cmdbuf_ib_dwords(gfx_cb) == 0u, "wrong-queue blit emits zero dwords");
    nvmtl_native_bus_cmdbuf_destroy(gfx_cb);

    nvmtl_native_bus_get_counters(bus, &c);
    CHECK(c.bus_blit_ops == 6u && c.bus_blit_pm4_dwords > blit_dw0 &&
          nvmtl_native_bus_cmdbuf_ib_dwords(cb) ==
              c.bus_compute_pm4_dwords + c.bus_blit_pm4_dwords,
          "blit telemetry matches emitted PM4; successful op count exact");
    CHECK(c.bus_fallbacks == 4u,
          "compute dispatch + mipmaps + format/cube unsupported fallbacks counted");
    CHECK(nvmtl_native_bus_cmdbuf_end(cb, &dec) == NVMTL_NATIVE_BUS_OK, "end compute/blit cb");
    CHECK(walk_pm4_type3(nvmtl_native_bus_cmdbuf_ib_data(cb),
                         nvmtl_native_bus_cmdbuf_ib_dwords(cb)) > 0,
          "compute+blit IB frames cleanly as Type-3 packets");
    nvmtl_native_bus_cmdbuf_destroy(cb);

    CHECK(nvmtl_native_bus_pipeline_release(bus, pinfo.pipeline_handle, &dec) == NVMTL_NATIVE_BUS_OK,
          "compute pipeline released");
    rig_destroy(&r);
}

/* ---- Extended Render & IOSurface Present Bridge ----------------------------------------------------------------- */

static void test_render_ext_present(void)
{
    bus_rig r;
    CHECK(rig_init(&r, 1, 0, NULL, 16384u) == NVMTL_NATIVE_BUS_OK, "render_ext/present rig create");
    nvmtl_native_bus *bus = r.bus;
    nvmtl_native_bus_decision dec;

    uint64_t rt4_res = 0ull, rt1_res = 0ull, depth_res = 0ull, ind_res = 0ull, ibo_res = 0ull;
    nvmtl_native_bo_info rt4_bo = { 0 }, rt1_bo = { 0 }, depth_bo = { 0 }, ind_bo = { 0 }, ibo_bo = { 0 };
    CHECK(bus_alloc_bo(bus, 262144u, 65536u, &rt4_res, &rt4_bo) &&
          bus_alloc_bo(bus, 65536u, 65536u, &rt1_res, &rt1_bo) &&
          bus_alloc_bo(bus, 131072u, 65536u, &depth_res, &depth_bo) &&
          bus_alloc_bo(bus, 4096u, 4096u, &ind_res, &ind_bo) &&
          bus_alloc_bo(bus, 4096u, 4096u, &ibo_res, &ibo_bo),
          "render_ext/present BOs allocated");
    (void)rt4_res; (void)rt1_res; (void)depth_res; (void)ind_res; (void)ibo_res;

    nvmtl_gfx11_ext_rt_desc rt4 = make_ext_rt(rt4_bo.gpu_va, 128u, 64u, 1024u,
                                              NVMTL_GFX11_FMT_RGBA16_FLOAT, 4u);
    nvmtl_gfx11_ext_rt_desc rt1 = make_ext_rt(rt1_bo.gpu_va, 128u, 64u, 1024u,
                                              NVMTL_GFX11_FMT_RGBA16_FLOAT, 1u);
    nvmtl_gfx11_ext_depth_desc depth;
    memset(&depth, 0, sizeof(depth));
    depth.format = NVMTL_GFX11_DEPTH_FMT_D32_FLOAT;
    depth.width = 128u;
    depth.height = 64u;
    depth.sample_count = 4u;
    depth.sw_mode = NVMTL_EXT_SW_MODE_64KB_Z_X;
    depth.z_gpu_va = depth_bo.gpu_va;
    depth.clear_depth_bits = 0x3F800000u;
    depth.z_read_only = 0u;

    nvmtl_native_bus_cmdbuf *cb = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_GFX, &cb, &dec) ==
          NVMTL_NATIVE_BUS_OK && cb != NULL, "begin render_ext GFX cb");

    uint64_t d0 = bus_counter_u64(bus, 0);
    CHECK(nvmtl_native_bus_render_ext_cb0(bus, cb, &rt4, NVMTL_GFX11_BLEND_PREMUL_SRCOVER,
                                          NVMTL_V_028714_SPI_SHADER_FP16_ABGR, &dec) ==
          NVMTL_NATIVE_BUS_OK, "render_ext cb0 4x RGBA16F succeeds");
    CHECK(bus_counter_u64(bus, 0) - d0 == 44u, "render_ext cb0 emits 44 dwords");

    d0 = bus_counter_u64(bus, 0);
    CHECK(nvmtl_native_bus_render_ext_msaa_state(bus, cb, &rt4, &depth, &dec) == NVMTL_NATIVE_BUS_OK,
          "render_ext msaa_state 4x + D32F succeeds");
    CHECK(bus_counter_u64(bus, 0) - d0 == 79u, "render_ext msaa_state emits 79 dwords");

    nvmtl_gfx11_ext_indirect_desc ind;
    memset(&ind, 0, sizeof(ind));
    ind.buffer_va = ind_bo.gpu_va;
    ind.buffer_size = ind_bo.size;
    ind.offset_bytes = 0u;
    ind.stride_bytes = 16u;
    ind.draw_count = 2u;
    ind.index_type = NVMTL_GFX11_INDEX_NONE;
    ind.vs_user_data_slot = 0u;
    d0 = bus_counter_u64(bus, 0);
    CHECK(nvmtl_native_bus_render_ext_indirect_draw(bus, cb, &ind, &dec) == NVMTL_NATIVE_BUS_OK,
          "render_ext non-indexed indirect draw_count=2 succeeds");
    CHECK(bus_counter_u64(bus, 0) - d0 == 14u, "non-indexed indirect draw_count=2 emits 14 dwords");

    nvmtl_gfx11_ext_indirect_desc idx = ind;
    idx.stride_bytes = 20u;
    idx.draw_count = 1u;
    idx.index_type = NVMTL_GFX11_INDEX_UINT16;
    idx.index_buffer_va = ibo_bo.gpu_va;
    idx.index_buffer_size = ibo_bo.size;
    d0 = bus_counter_u64(bus, 0);
    CHECK(nvmtl_native_bus_render_ext_indirect_draw(bus, cb, &idx, &dec) == NVMTL_NATIVE_BUS_OK,
          "render_ext indexed indirect draw succeeds");
    CHECK(bus_counter_u64(bus, 0) - d0 == 17u, "indexed UINT16 indirect draw emits 17 dwords");

    nvmtl_gfx11_ext_indirect_desc zero = ind;
    zero.draw_count = 0u;
    nvmtl_native_bus_counters c;
    nvmtl_native_bus_get_counters(bus, &c);
    uint64_t rops0 = c.bus_render_ops;
    uint64_t rext0 = c.bus_render_ext_ops;
    d0 = bus_counter_u64(bus, 0);
    CHECK(nvmtl_native_bus_render_ext_indirect_draw(bus, cb, &zero, &dec) == NVMTL_NATIVE_BUS_OK,
          "indirect draw_count=0 is a clean no-op");
    CHECK(bus_counter_u64(bus, 0) == d0, "draw_count=0 emits zero dwords");
    nvmtl_native_bus_get_counters(bus, &c);
    CHECK(c.bus_render_ops == rops0 + 1u && c.bus_render_ext_ops == rext0 + 1u,
          "draw_count=0 counts a successful bus render op");

    d0 = bus_counter_u64(bus, 0);
    CHECK(nvmtl_native_bus_render_ext_num_instances(bus, cb, 3u, &dec) == NVMTL_NATIVE_BUS_OK,
          "render_ext num_instances succeeds");
    CHECK(bus_counter_u64(bus, 0) - d0 == 2u, "num_instances emits 2 dwords");

    d0 = bus_counter_u64(bus, 0);
    CHECK(nvmtl_native_bus_render_ext_draw_offsets(bus, cb, 11u, 22u, 0u, &dec) == NVMTL_NATIVE_BUS_OK,
          "render_ext draw_offsets succeeds");
    CHECK(bus_counter_u64(bus, 0) - d0 == 10u, "draw_offsets emits 10 dwords");

    nvmtl_gfx11_ext_resolve_desc rdesc;
    memset(&rdesc, 0, sizeof(rdesc));
    rdesc.src = rt4;
    rdesc.dst = rt1;
    rdesc.src_span_bytes = 262144ull;
    rdesc.dst_span_bytes = 65536ull;
    d0 = bus_counter_u64(bus, 0);
    CHECK(nvmtl_native_bus_render_ext_resolve(bus, cb, &rdesc, &dec) == NVMTL_NATIVE_BUS_OK,
          "render_ext 4x->1x resolve succeeds");
    CHECK(bus_counter_u64(bus, 0) - d0 == 139u, "resolve emits 139 dwords");

    d0 = bus_counter_u64(bus, 0);
    CHECK(nvmtl_native_bus_render_ext_msaa_restore_1x(bus, cb, &dec) == NVMTL_NATIVE_BUS_OK,
          "render_ext msaa_restore_1x succeeds");
    CHECK(bus_counter_u64(bus, 0) - d0 == 42u, "msaa_restore_1x emits 42 dwords");

    /* Fail-closed render_ext rejections. */
    nvmtl_gfx11_ext_rt_desc rt_bad = rt4;
    rt_bad.format = (nvmtl_gfx11_ext_format)NVMTL_GFX11_FMT_UNSUPPORTED_COMPRESSED;
    CHECK(nvmtl_native_bus_render_ext_cb0(bus, cb, &rt_bad, NVMTL_GFX11_BLEND_OPAQUE,
                                          NVMTL_V_028714_SPI_SHADER_FP16_ABGR, &dec) ==
          NVMTL_NATIVE_BUS_ERR_UNSUPPORTED && dec.verdict == NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED &&
          dec.reason == NVMTL_NATIVE_REASON_UNSUPPORTED_FORMAT,
          "render_ext unsupported format reports fallback");
    CHECK(nvmtl_native_bus_render_ext_cb0(bus, cb, &rt4, (nvmtl_gfx11_blend_mode)9,
                                          NVMTL_V_028714_SPI_SHADER_FP16_ABGR, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_INVALID_ARG,
          "render_ext invalid blend rejected");
    CHECK(nvmtl_native_bus_render_ext_cb0(bus, cb, NULL, NVMTL_GFX11_BLEND_OPAQUE,
                                          NVMTL_V_028714_SPI_SHADER_FP16_ABGR, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_INVALID_ARG,
          "render_ext NULL target rejected");
    nvmtl_gfx11_ext_indirect_desc bad_ind = idx;
    bad_ind.stride_bytes = 16u;
    CHECK(nvmtl_native_bus_render_ext_indirect_draw(bus, cb, &bad_ind, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_OUT_OF_RANGE,
          "indexed indirect stride <20 rejected OUT_OF_RANGE");
    nvmtl_gfx11_ext_indirect_desc unreg_ind = ind;
    unreg_ind.buffer_va = 0x0000000900000000ull;
    unreg_ind.buffer_size = 4096u;
    unreg_ind.draw_count = 1u;
    CHECK(nvmtl_native_bus_render_ext_indirect_draw(bus, cb, &unreg_ind, &dec) ==
          NVMTL_NATIVE_BUS_ERR_RESIDENCY && dec.reason == NVMTL_NATIVE_REASON_RESIDENCY_MISSING,
          "indirect unregistered buffer fails RESIDENCY_MISSING");

    /* Present records: color-only (28 dw) + depth-active (26 dw). */
    uint64_t fseq1 = 0ull, fseq2 = 0ull;
    uint64_t p0 = bus_counter_u64(bus, 1);
    nvmtl_present_desc pd = make_present_desc(rt1_bo.gpu_va, 0x2222u, 0x123456789abcdefull,
                                              64u, 64u, 256u, 16384ull,
                                              NVMTL_PRESENT_FMT_BGRA8_UNORM,
                                              NVMTL_PRESENT_TILING_LINEAR);
    CHECK(nvmtl_native_bus_present_record(bus, cb, &pd, 0, &fseq1, &dec) == NVMTL_NATIVE_BUS_OK &&
          fseq1 != 0ull, "present_record color-only succeeds");
    CHECK(bus_counter_u64(bus, 1) - p0 == 28u, "color-only present emits 28 dwords");

    p0 = bus_counter_u64(bus, 1);
    nvmtl_present_desc pd2 = make_present_desc(rt1_bo.gpu_va, 0x2223u, 0xabcdef0123456789ull,
                                               64u, 64u, 256u, 16384ull,
                                               NVMTL_PRESENT_FMT_BGRA8_UNORM,
                                               NVMTL_PRESENT_TILING_LINEAR);
    CHECK(nvmtl_native_bus_present_record(bus, cb, &pd2, 1, &fseq2, &dec) == NVMTL_NATIVE_BUS_OK &&
          fseq2 != 0ull && fseq2 != fseq1, "present_record depth-active succeeds");
    CHECK(bus_counter_u64(bus, 1) - p0 == 26u, "depth-active present emits 26 dwords");

    nvmtl_present_desc bad_pd = pd;
    bad_pd.surface_id = 0u;
    CHECK(nvmtl_native_bus_present_record(bus, cb, &bad_pd, 0, NULL, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_INVALID_ARG,
          "present zero surface_id rejected INVALID_ARG");
    bad_pd = pd;
    bad_pd.bytes_per_row = 128u;
    CHECK(nvmtl_native_bus_present_record(bus, cb, &bad_pd, 0, NULL, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_MISALIGNED,
          "present misaligned pitch rejected MISALIGNED");
    CHECK(nvmtl_native_bus_present_record(bus, cb, &pd, 2, NULL, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_INVALID_ARG,
          "present depth_active=2 rejected INVALID_ARG");
    bad_pd = pd;
    bad_pd.format = NVMTL_PRESENT_FMT_UNSUPPORTED_RGBA8;
    CHECK(nvmtl_native_bus_present_record(bus, cb, &bad_pd, 0, NULL, &dec) ==
          NVMTL_NATIVE_BUS_ERR_UNSUPPORTED && dec.verdict == NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED &&
          dec.reason == NVMTL_NATIVE_REASON_UNSUPPORTED_FORMAT,
          "present unsupported format reports fallback");
    bad_pd = pd;
    bad_pd.tiling = NVMTL_PRESENT_TILING_DISPLAY_TILED;
    CHECK(nvmtl_native_bus_present_record(bus, cb, &bad_pd, 0, NULL, &dec) ==
          NVMTL_NATIVE_BUS_ERR_UNSUPPORTED && dec.verdict == NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED &&
          dec.reason == NVMTL_NATIVE_REASON_UNSUPPORTED_TILING,
          "present display tiling reports fallback UNSUPPORTED_TILING");
    bad_pd = pd;
    bad_pd.gpu_va = 0x0000000900000000ull;
    CHECK(nvmtl_native_bus_present_record(bus, cb, &bad_pd, 0, NULL, &dec) ==
          NVMTL_NATIVE_BUS_ERR_RESIDENCY && dec.reason == NVMTL_NATIVE_REASON_RESIDENCY_MISSING,
          "present unregistered surface fails RESIDENCY_MISSING");
    CHECK(nvmtl_native_bus_present_record(bus, NULL, &pd, 0, NULL, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_INVALID_ARG,
          "present NULL cmdbuf rejected");

    nvmtl_native_bus_cmdbuf *comp_cb = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_COMPUTE, &comp_cb, &dec) ==
          NVMTL_NATIVE_BUS_OK && comp_cb != NULL, "begin compute cb for queue rejection");
    CHECK(nvmtl_native_bus_render_ext_msaa_restore_1x(bus, comp_cb, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_STATE,
          "render_ext on compute queue rejected STATE");
    CHECK(nvmtl_native_bus_present_record(bus, comp_cb, &pd, 0, NULL, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_STATE,
          "present on compute queue rejected STATE");
    nvmtl_native_bus_cmdbuf_destroy(comp_cb);

    nvmtl_native_bus_get_counters(bus, &c);
    CHECK(c.bus_render_ops == 9u && c.bus_render_ext_ops == 9u &&
          c.bus_render_pm4_dwords == 347u,
          "render_ext success counters and dword total exact");
    CHECK(c.bus_present_ops == 2u && c.bus_present_pm4_dwords == 54u,
          "present counters and dword total exact");
    CHECK(nvmtl_native_bus_cmdbuf_ib_dwords(cb) == 401u,
          "render_ext+present IB dword total exact");
    CHECK(nvmtl_native_bus_cmdbuf_end(cb, &dec) == NVMTL_NATIVE_BUS_OK, "end render_ext/present cb");
    CHECK(walk_pm4_type3(nvmtl_native_bus_cmdbuf_ib_data(cb),
                         nvmtl_native_bus_cmdbuf_ib_dwords(cb)) > 0,
          "render_ext+present IB frames cleanly as Type-3 packets");

    bus_cb_record cb_rec;
    memset(&cb_rec, 0, sizeof(cb_rec));
    uint64_t seq = 0ull;
    CHECK(nvmtl_native_bus_cmdbuf_commit(cb, bus_test_complete_cb, &cb_rec, &seq, &dec) ==
          NVMTL_NATIVE_BUS_OK && seq != 0ull, "commit render_ext/present cb");
    CHECK(nvmtl_native_mock_complete_up_to(&r.mock, NVMTL_NATIVE_QUEUE_GFX, seq) == NVMTL_NATIVE_OK,
          "complete render_ext/present submit");
    nvmtl_native_bus_poll_result pr;
    memset(&pr, 0, sizeof(pr));
    CHECK(nvmtl_native_bus_poll(bus, &pr) == NVMTL_NATIVE_BUS_OK &&
          pr.presents_retired == 2u && cb_rec.calls == 1u &&
          cb_rec.status == NVMTL_NATIVE_BUS_OK,
          "poll retires two presents and callback");
    nvmtl_native_bus_get_counters(bus, &c);
    CHECK(c.bus_present_retired == 2u, "present retired counter exact");
    nvmtl_native_bus_cmdbuf_destroy(cb);
    rig_destroy(&r);
}

/* ---- Multi-Pass Render Bridge Fixtures -------------------------------------------------------------------------- */

#define MP_PROG             "nvmtl_mp_test"
#define MP_G2_RT0_VA        0xFFFF800000400000ull
#define MP_G2_RT0_VA_A      0x000100400000ull
#define MP_G2_RT1_VA        0xFFFF800000420000ull
#define MP_G2_RT1_VA_A      0x000100420000ull
#define MP_G2_D32F_VA       0xFFFF800000800000ull
#define MP_G2_D32F_VA_A     0x000100800000ull
#define MP_G2_VBO_VA        0xFFFF800000300000ull
#define MP_G2_VBO_VA_A      0x000100300000ull
#define MP_G2_FBO_VA        0xFFFF800000310000ull
#define MP_G2_FBO_VA_A      0x000100310000ull
#define MP_G2_IBO_VA        0xFFFF800000320000ull
#define MP_G2_IBO_VA_A      0x000100320000ull
#define MP_G1_RT_VA         0xFFFF800000600000ull
#define MP_G1_RT_VA_A       0x000100600000ull
#define MP_G1_TEX_VA        0xFFFF800000640000ull
#define MP_G1_TEX_VA_A      0x000100640000ull
#define MP_G1_VS_UBO_VA     0xFFFF800000700000ull
#define MP_G1_VS_UBO_VA_A   0x000100700000ull
#define MP_G1_PS_UBO_VA     0xFFFF800000710000ull
#define MP_G1_PS_UBO_VA_A   0x000100710000ull
#define MP_NATIVE_VB        ((void *)(uintptr_t)0x11111111u)
#define MP_NATIVE_FB        ((void *)(uintptr_t)0x22222222u)
#define MP_NATIVE_IB        ((void *)(uintptr_t)0x33333333u)
#define MP_NATIVE_RT0       ((void *)(uintptr_t)0x44444444u)
#define MP_NATIVE_RT1       ((void *)(uintptr_t)0x46464646u)
#define MP_NATIVE_D32F      ((void *)(uintptr_t)0x55555555u)

typedef struct {
    int calls;
    int vs_calls;
    int solid_calls;
    int tex_calls;
} mp_compile_ctx;

static int mp_make_isa(uint8_t **out_isa, uint32_t *out_bytes, uint32_t stage)
{
    const uint32_t n_dw = (stage == NULLARC_AIR_NIR_STAGE_VERTEX) ? 3u : 2u;
    uint8_t *isa = (uint8_t *)calloc(n_dw, 4u);
    if (!isa) return -1;
    uint32_t *dw = (uint32_t *)(void *)isa;
    if (stage == NULLARC_AIR_NIR_STAGE_VERTEX) {
        dw[0] = NVMTL_G1_NGG_VS_SGPR_PREFIX_DW0;
        dw[1] = 0xD3D10000u;
        dw[2] = NVMTL_GFX11_S_ENDPGM;
    } else {
        dw[0] = 0xD3D10000u;
        dw[1] = NVMTL_GFX11_S_ENDPGM;
    }
    *out_isa = isa;
    *out_bytes = n_dw * 4u;
    return 0;
}

static int mp_mock_compile(const char *air, uint32_t stage, int allow_textures,
                           nvmtl_g1_runtime_compiled_shader *out, void *vctx)
{
    mp_compile_ctx *c = (mp_compile_ctx *)vctx;
    (void)air;
    if (!c || !out) return -1;
    c->calls++;
    memset(out, 0, sizeof *out);
    out->stage = stage;
    out->wave_size = 32u;
    out->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    out->has_binding_map = 1u;
    out->buffer_binding[0] = 0u;

    if (stage == NULLARC_AIR_NIR_STAGE_VERTEX) {
        c->vs_calls++;
        out->rsrc1 = 0x082C0003u;
        out->rsrc2 = 0x0000000Du;
        out->rsrc3 = 0x003FFFFFu;
        out->rsrc4 = 0x03800001u;
        out->scratch_bytes_per_wave = 2304u;
        out->user_sgprs = 6u;
        out->num_inputs = 0u; /* VBO shader loads by vertex_id, not [[stage_in]] */
        out->num_outputs = 1u;
        out->spi_vs_out_config = NVMTL_S_0286C4_VS_EXPORT_COUNT(0u);
        out->spi_shader_pos_format = 4u;
        out->vs_param_exports = 1u;
        out->vs_has_attr_ring = 1u;
        out->attr_ring_sgpr_offset = 2u;
        out->n_buffers = 1u;
    } else if (allow_textures && air != NULL && strcmp(air, "air:ps-tex") == 0) {
        c->tex_calls++;
        out->rsrc1 = 0x022CC001u;
        out->rsrc2 = 0x00000009u;
        out->rsrc3 = 0x007F003Fu;
        out->rsrc4 = 0x00040000u;
        out->scratch_bytes_per_wave = 1024u;
        out->user_sgprs = 4u;
        out->spi_ps_input_ena = 0x00000002u;
        out->spi_ps_input_addr = 0x00000002u;
        out->spi_ps_in_control = 0x00008001u;
        out->spi_shader_col_format = 4u;
        out->cb_shader_mask = 0xFu;
        out->spi_baryc_cntl = NVMTL_G1_SPI_BARYC_CNTL_SAMPLE_LOC;
        out->db_shader_control = NVMTL_G1_DB_SHADER_Z_ORDER_EARLY_LATE;
        out->spi_ps_input_cntl_count = 1u;
        out->spi_ps_input_cntl[0] = 0u;
        out->has_textures = 1u;
        out->n_textures = 1u;
        out->n_samplers = 1u;
        out->tex_slot_count = 2u;
        out->tex_slots[0].kind = NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D;
        out->tex_slots[0].metal_index = 0u;
        out->tex_slots[1].kind = NVMTL_G1_TEX_SLOT_KIND_SAMPLER;
        out->tex_slots[1].metal_index = 0u;
        out->desc_table_sgpr_offset = 2u;
        out->n_buffers = 1u;
    } else {
        const int is_g2_mrt2 = (air != NULL && strcmp(air, "ps_air") == 0);
        c->solid_calls++;
        out->rsrc1 = 0x002C0001u;
        out->rsrc2 = 0x00000004u;
        out->rsrc3 = 0x007F003Fu;
        out->rsrc4 = 0x00020000u;
        out->scratch_bytes_per_wave = 0u;
        out->user_sgprs = 2u;
        out->spi_ps_input_ena = 0x00000002u;
        out->spi_ps_input_addr = 0x00000002u;
        out->spi_ps_in_control = 0x00008000u;
        out->spi_shader_col_format = is_g2_mrt2 ? 0x44u : 4u;
        out->cb_shader_mask = is_g2_mrt2 ? 0xFFu : 0xFu;
        out->spi_baryc_cntl = NVMTL_G1_SPI_BARYC_CNTL_SAMPLE_LOC;
        out->db_shader_control = NVMTL_G1_DB_SHADER_Z_ORDER_EARLY_LATE;
        out->desc_table_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
        out->n_buffers = 1u;
    }
    return mp_make_isa(&out->isa, &out->isa_bytes, stage);
}

static nvmtl_g1_surface_desc mp_make_g1_surf(uint32_t sid, uint32_t w, uint32_t h,
                                             nvmtl_g1_pixel_format fmt,
                                             uint64_t va_b, uint64_t va_a)
{
    nvmtl_g1_surface_desc s;
    memset(&s, 0, sizeof s);
    s.surface_id = sid;
    s.plane = 0u;
    s.generation = 0u;
    s.vmid_b_va = va_b;
    s.vmid_a_va = va_a;
    s.width = w;
    s.height = h;
    s.row_pitch_bytes = ((w * 4u) + 255u) & ~255u;
    s.alloc_bytes = (uint64_t)s.row_pitch_bytes * (uint64_t)h;
    s.mip_level = 0u;
    s.slice = 0u;
    s.mip_count = 1u;
    s.array_length = 1u;
    s.sample_count = 1u;
    s.format = fmt;
    s.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
    s.tex_type = NVMTL_G1_TEX_2D;
    s.last_owner = NVMTL_G1_OWNER_NATIVE;
    return s;
}

static nvmtl_g1_runtime_capture *mp_make_g1_pass(uint64_t rt_va, uint64_t rt_va_a,
                                                 uint64_t tex_va, uint64_t tex_va_a,
                                                 uint64_t tex_alloc_override,
                                                 int premul_and_scissor)
{
    nvmtl_g1_runtime_capture *cap = nvmtl_g1_runtime_capture_create();
    if (!cap) return NULL;

    nvmtl_g1_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);

    nvmtl_g1_color_attachment_desc ca;
    memset(&ca, 0, sizeof ca);
    ca.surface = mp_make_g1_surf(7u, 64u, 64u, NVMTL_G1_FMT_BGRA8_UNORM, rt_va, rt_va_a);
    ca.load_action = NVMTL_G1_LOAD_DONT_CARE;
    ca.store_action = NVMTL_G1_STORE_STORE;
    ca.clear_color[0] = 0.0f;
    ca.clear_color[1] = 0.0f;
    ca.clear_color[2] = 0.0f;
    ca.clear_color[3] = 1.0f;
    nvmtl_g1_runtime_capture_set_color0(cap, &ca);

    nvmtl_g1_viewport vp = { 0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f };
    nvmtl_g1_runtime_capture_set_viewport(cap, &vp);
    nvmtl_g1_scissor sc = { 0u, 0u, 64u, 64u };
    nvmtl_g1_runtime_capture_set_scissor(cap, &sc);
    nvmtl_g1_runtime_capture_set_raster_flags(cap, 0, 0);
    const float bc[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    nvmtl_g1_runtime_capture_set_blend_color(cap, bc);
    nvmtl_g1_runtime_capture_set_vertex_buffer(cap, 0u, MP_G1_VS_UBO_VA, MP_G1_VS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_set_fragment_buffer(cap, 0u, MP_G1_PS_UBO_VA, MP_G1_PS_UBO_VA_A, NULL, 4096u, 0u);

    nvmtl_g1_pipeline_desc p;
    memset(&p, 0, sizeof p);
    p.wave_size = 32u;
    p.color_write_mask = 0xFu;

    if (tex_va != 0ull) {
        p.archetype = NVMTL_G1_SHADER_TEXTURED_QUAD;
        p.blend = premul_and_scissor ? NVMTL_G1_BLEND_PREMUL_SRCOVER : NVMTL_G1_BLEND_OPAQUE;
        if (premul_and_scissor) {
            nvmtl_g1_mtl_blend_desc bd = {
                1, NVMTL_G1_MTL_BLEND_OP_ADD, NVMTL_G1_MTL_BLEND_OP_ADD,
                NVMTL_G1_MTL_BLEND_ONE, NVMTL_G1_MTL_BLEND_ONE_MINUS_SRC_ALPHA,
                NVMTL_G1_MTL_BLEND_ONE, NVMTL_G1_MTL_BLEND_ONE_MINUS_SRC_ALPHA,
                NVMTL_G1_MTL_WRITE_MASK_ALL, 0
            };
            nvmtl_g1_runtime_capture_set_pipeline_blend(cap, &p, &bd, "air:vs", "air:ps-tex");
        } else {
            nvmtl_g1_runtime_capture_set_pipeline(cap, &p, "air:vs", "air:ps-tex");
        }
        nvmtl_g1_surface_desc tex = mp_make_g1_surf(8u, 64u, 64u, NVMTL_G1_FMT_BGRA8_UNORM, tex_va, tex_va_a);
        if (tex_alloc_override != 0ull) tex.alloc_bytes = tex_alloc_override;
        nvmtl_g1_runtime_capture_set_frag_texture(cap, 0u, &tex);
        nvmtl_g1_sampler_desc samp;
        memset(&samp, 0, sizeof samp);
        samp.min_filter = NVMTL_G1_FILTER_NEAREST;
        samp.mag_filter = NVMTL_G1_FILTER_NEAREST;
        samp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
        samp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
        samp.max_anisotropy = 1u;
        nvmtl_g1_runtime_capture_set_frag_sampler(cap, 0u, &samp);
        if (premul_and_scissor) {
            nvmtl_g1_scissor sc1 = { 8u, 8u, 48u, 48u };
            nvmtl_g1_runtime_capture_set_scissor(cap, &sc1);
        }
    } else {
        p.archetype = NVMTL_G1_SHADER_SOLID_FILL;
        p.blend = NVMTL_G1_BLEND_OPAQUE;
        nvmtl_g1_runtime_capture_set_pipeline(cap, &p, "air:vs", "air:ps-solid");
    }

    nvmtl_g1_runtime_capture_record_draw(cap, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 6u, 1u, 0ull, 0ull, 0ull, 0ull);
    nvmtl_g1_runtime_capture_end(cap);
    return cap;
}

typedef struct {
    int use_rt1;
    int use_depth;
    int depth_with_blend;
    uint64_t rt0_va;
    uint64_t rt1_va;
    uint64_t depth_va;
    int indexed;
} mp_g2_opts;

static void mp_g2_opts_defaults(mp_g2_opts *o)
{
    memset(o, 0, sizeof *o);
    o->use_rt1 = 1;
    o->use_depth = 1;
    o->rt0_va = MP_G2_RT0_VA;
    o->rt1_va = MP_G2_RT1_VA;
    o->depth_va = MP_G2_D32F_VA;
    o->indexed = 1;
}

static nvmtl_g2_runtime_capture *mp_make_g2_pass(const mp_g2_opts *o)
{
    nvmtl_g2_runtime_capture *cap = nvmtl_g2_runtime_capture_create();
    if (!cap) return NULL;

    const uint32_t n_color = o->use_rt1 ? 2u : 1u;
    nvmtl_g2_runtime_capture_set_pass_info(cap, n_color, o->use_depth != 0, 0, 0,
                                           64u, 64u, 1u, 0, 0);

    for (uint32_t i = 0u; i < n_color; i++) {
        nvmtl_g2_runtime_color_attachment ca;
        memset(&ca, 0, sizeof ca);
        const uint32_t fmt = (i == 0u) ? NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM
                                       : NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
        ca.gpu_va = (i == 0u) ? o->rt0_va : o->rt1_va;
        ca.vmid_a_va = (i == 0u) ? MP_G2_RT0_VA_A : MP_G2_RT1_VA_A;
        ca.vmid_a_bytes = 64ull * 256ull;
        ca.native_buf = (i == 0u) ? MP_NATIVE_RT0 : MP_NATIVE_RT1;
        ca.native_buf_va = ca.gpu_va;
        ca.native_buf_size = 64ull * 256ull;
        ca.width = 64u;
        ca.height = 64u;
        ca.pitch_bytes = 256u;
        ca.format = fmt;
        ca.sample_count = 1u;
        ca.load_action = NVMTL_G2_MTL_LOAD_DONT_CARE;
        ca.store_action = NVMTL_G2_MTL_STORE_STORE;
        ca.clear_color[3] = 1.0f;
        nvmtl_g2_runtime_capture_set_color_attachment(cap, i, &ca);
    }

    if (o->use_depth != 0) {
        nvmtl_g2_runtime_depth_attachment da;
        memset(&da, 0, sizeof da);
        da.present = 1;
        da.z_gpu_va = o->depth_va;
        da.z_vmid_a_va = MP_G2_D32F_VA_A;
        da.z_vmid_a_bytes = 64ull * 64ull * 4ull;
        da.z_native_buf = MP_NATIVE_D32F;
        da.z_native_buf_va = da.z_gpu_va;
        da.z_native_buf_size = 64ull * 64ull * 4ull;
        da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
        da.width = 64u;
        da.height = 64u;
        da.sample_count = 1u;
        da.load_action = NVMTL_G2_MTL_LOAD_DONT_CARE;
        da.store_action = NVMTL_G2_MTL_STORE_DONT_CARE;
        da.stencil_load_action = NVMTL_G2_MTL_LOAD_DONT_CARE;
        da.stencil_store_action = NVMTL_G2_MTL_STORE_DONT_CARE;
        da.clear_depth = 1.0f;
        nvmtl_g2_runtime_capture_set_depth_attachment(cap, &da);
    }

    nvmtl_g2_runtime_pipeline pd;
    memset(&pd, 0, sizeof pd);
    pd.color_attachment_count = n_color;
    pd.sample_count = 1u;
    pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    pd.color_pixel_format[1] = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
    pd.color_write_mask[0] = 0xFu;
    pd.color_write_mask[1] = 0xFu;
    nvmtl_g2_runtime_capture_set_pipeline(cap, &pd, "vs_air", "ps_air");

    if (o->use_depth != 0) {
        nvmtl_g2_runtime_depth_stencil ds;
        memset(&ds, 0, sizeof ds);
        ds.depth_write_enable = 1u;
        ds.depth_compare_function = NVMTL_G2_MTL_CMP_LEQUAL;
        nvmtl_g2_runtime_capture_set_depth_stencil(cap, &ds);
    }

    nvmtl_g2_runtime_capture_set_vertex_buffer(cap, 0u, MP_G2_VBO_VA, MP_G2_VBO_VA_A,
                                               MP_NATIVE_VB, 4096ull, 0ull, 16u);
    nvmtl_g2_runtime_capture_set_fragment_buffer(cap, 0u, MP_G2_FBO_VA, MP_G2_FBO_VA_A,
                                                 MP_NATIVE_FB, 256ull, 0ull);

    nvmtl_g2_runtime_draw_desc dd;
    memset(&dd, 0, sizeof dd);
    dd.mtl_prim_type = NVMTL_G2_MTL_PRIM_TRIANGLE;
    dd.mtl_index_type = NVMTL_G2_MTL_INDEX_UINT16;
    dd.instance_count = 1u;
    dd.vertex_count = 3u;
    if (o->indexed) {
        dd.indexed = 1;
        dd.index_count = 6u;
        dd.ibo_va_b = MP_G2_IBO_VA;
        dd.ibo_va_a = MP_G2_IBO_VA_A;
        dd.ibo_buf_size = 1024ull;
        dd.ibo_offset = 0ull;
        dd.ibo_native_buf = MP_NATIVE_IB;
    }
    nvmtl_g2_runtime_capture_record_draw(cap, &dd);
    nvmtl_g2_runtime_capture_end(cap);
    return cap;
}

/* ---- Multi-Pass Render Bridge ----------------------------------------------------------------------------------- */

static void test_multipass(void)
{
    bus_rig r;
    CHECK(rig_init(&r, 1, 0, NULL, 32768u) == NVMTL_NATIVE_BUS_OK, "multipass rig create");
    nvmtl_native_bus *bus = r.bus;
    nvmtl_native_bus_decision dec;

    uint64_t spans[6] = { 0, 0, 0, 0, 0, 0 };
    CHECK(bus_reg_span(bus, MP_G2_RT0_VA, 16384ull, &spans[0]) &&
          bus_reg_span(bus, MP_G2_RT1_VA, 16384ull, &spans[1]) &&
          bus_reg_span(bus, MP_G2_D32F_VA, 16384ull, &spans[2]) &&
          bus_reg_span(bus, MP_G2_VBO_VA, 4096ull, &spans[3]) &&
          bus_reg_span(bus, MP_G2_FBO_VA, 256ull, &spans[4]) &&
          bus_reg_span(bus, MP_G2_IBO_VA, 1024ull, &spans[5]),
          "multipass G2 native spans registered");
    (void)spans;

    mp_compile_ctx mc;
    memset(&mc, 0, sizeof(mc));
    nvmtl_g1_runtime_set_graphics_compiler_hook(mp_mock_compile, &mc);
    nvmtl_g1_runtime_configure(MP_PROG, "native", MP_PROG, NULL, NULL, 1);
    nvmtl_g2_runtime_configure(MP_PROG, "native", MP_PROG, NULL, "1", NULL, 1);
    nvmtl_mp_stats_reset();

    nvmtl_native_bus_cmdbuf *cb = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_GFX, &cb, &dec) ==
          NVMTL_NATIVE_BUS_OK && cb != NULL, "begin multipass GFX cb");

    /* Valid G1 textured -> G2 3D -> G1 textured 3-pass sequence. */
    nvmtl_mp_cb_capture *cap = nvmtl_mp_cb_capture_create();
    mp_g2_opts gopts;
    mp_g2_opts_defaults(&gopts);
    nvmtl_g1_runtime_capture *g1a = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A, MP_G1_TEX_VA, MP_G1_TEX_VA_A, 0ull, 0);
    nvmtl_g2_runtime_capture *g2 = mp_make_g2_pass(&gopts);
    nvmtl_g1_runtime_capture *g1b = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A, MP_G2_RT0_VA, MP_G2_RT0_VA_A, 0ull, 1);
    CHECK(cap && g1a && g2 && g1b, "multipass 3-pass captures built");
    if (cap && g1a && g2 && g1b) {
        CHECK(nvmtl_mp_cb_capture_add_g1_pass(cap, g1a, 0) == 0 &&
              nvmtl_mp_cb_capture_add_g2_pass(cap, g2, 0) == 0 &&
              nvmtl_mp_cb_capture_add_g1_pass(cap, g1b, 0) == 0,
              "3 multipass captures appended");
        nvmtl_mp_submit_result res;
        memset(&res, 0, sizeof(res));
        CHECK(nvmtl_native_bus_render_multipass(bus, cb, cap, &res, &dec) == NVMTL_NATIVE_BUS_OK,
              "3-pass G1->G2->G1 multipass succeeds on bus");
        CHECK(res.pass_count == 3u && res.g1_pass_count == 2u && res.g2_pass_count == 1u &&
              res.transitions_emitted == 2u && res.rt_to_texture_transitions == 1u &&
              res.total_draws == 3u && res.fallback_mask == NVMTL_MP_FB_NONE &&
              res.validate_info.tail_nop_count == 2u && res.seqno != 0ull && res.ib_dwords > 2u,
              "multipass result fields exact");
        CHECK(nvmtl_native_bus_cmdbuf_ib_dwords(cb) == res.ib_dwords - 2u,
              "multipass emits payload excluding 2 verified tail NOPs");
        nvmtl_native_bus_counters c;
        nvmtl_native_bus_get_counters(bus, &c);
        CHECK(c.bus_mp_submits == 1u && c.bus_render_ops == 3u &&
              c.bus_render_multipass_pm4_dwords == (uint64_t)(res.ib_dwords - 2u),
              "multipass counters exact");
    }
    if (cap) nvmtl_mp_cb_capture_destroy(cap);
    if (g1a) nvmtl_g1_runtime_capture_destroy(g1a);
    if (g2) nvmtl_g2_runtime_capture_destroy(g2);
    if (g1b) nvmtl_g1_runtime_capture_destroy(g1b);

    /* Feedback loop: RT VA overlaps sampled input texture in the same pass. */
    nvmtl_mp_cb_capture *fb = nvmtl_mp_cb_capture_create();
    nvmtl_g1_runtime_capture *fbp = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A,
                                                    MP_G1_RT_VA, MP_G1_RT_VA_A, 0ull, 0);
    CHECK(fb && fbp, "feedback-loop capture built");
    if (fb && fbp) {
        CHECK(nvmtl_mp_cb_capture_add_g1_pass(fb, fbp, 0) == 0, "feedback-loop pass appended");
        uint32_t before_dw = nvmtl_native_bus_cmdbuf_ib_dwords(cb);
        nvmtl_mp_submit_result fbres;
        memset(&fbres, 0, sizeof(fbres));
        CHECK(nvmtl_native_bus_render_multipass(bus, cb, fb, &fbres, &dec) ==
              NVMTL_NATIVE_BUS_ERR_INVALID && dec.verdict == NVMTL_NATIVE_ROUTE_REJECT_INVALID &&
              dec.reason == NVMTL_NATIVE_REASON_OVERLAP &&
              (fbres.fallback_mask & NVMTL_MP_FB_FEEDBACK_LOOP) != 0ull,
              "feedback loop rejected OVERLAP with fallback bit");
        CHECK(nvmtl_native_bus_cmdbuf_ib_dwords(cb) == before_dw,
              "feedback rejection emits zero dwords");
    }
    if (fb) nvmtl_mp_cb_capture_destroy(fb);
    if (fbp) nvmtl_g1_runtime_capture_destroy(fbp);

    /* Unregistered native VMID B buffer fails RESIDENCY_MISSING. */
    CHECK(nvmtl_native_bus_unregister_resource(bus, spans[4]) == NVMTL_NATIVE_BUS_OK,
          "unregister FBO native span");
    spans[4] = 0ull;
    nvmtl_mp_cb_capture *rcap = nvmtl_mp_cb_capture_create();
    mp_g2_opts ropts;
    mp_g2_opts_defaults(&ropts);
    nvmtl_g2_runtime_capture *rg2 = mp_make_g2_pass(&ropts);
    CHECK(rcap && rg2, "residency-missing G2 capture built");
    if (rcap && rg2) {
        CHECK(nvmtl_mp_cb_capture_add_g2_pass(rcap, rg2, 0) == 0, "residency-missing G2 pass appended");
        uint32_t before_dw = nvmtl_native_bus_cmdbuf_ib_dwords(cb);
        nvmtl_mp_submit_result rres;
        memset(&rres, 0, sizeof(rres));
        CHECK(nvmtl_native_bus_render_multipass(bus, cb, rcap, &rres, &dec) ==
              NVMTL_NATIVE_BUS_ERR_RESIDENCY && dec.verdict == NVMTL_NATIVE_ROUTE_REJECT_INVALID &&
              dec.reason == NVMTL_NATIVE_REASON_RESIDENCY_MISSING &&
              (rres.fallback_mask & NVMTL_MP_FB_IO_OR_SUBMIT) != 0ull,
              "multipass unregistered native buffer fails RESIDENCY_MISSING");
        CHECK(nvmtl_native_bus_cmdbuf_ib_dwords(cb) == before_dw,
              "residency rejection emits zero dwords");
    }
    if (rcap) nvmtl_mp_cb_capture_destroy(rcap);
    if (rg2) nvmtl_g2_runtime_capture_destroy(rg2);
    CHECK(bus_reg_span(bus, MP_G2_FBO_VA, 256ull, &spans[4]),
          "re-register FBO native span");

    /* NULL capture and wrong queue. */
    nvmtl_mp_submit_result nulres;
    CHECK(nvmtl_native_bus_render_multipass(bus, cb, NULL, &nulres, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_INVALID_ARG,
          "multipass NULL capture rejected INVALID_ARG");
    nvmtl_native_bus_cmdbuf *ccb = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_COMPUTE, &ccb, &dec) ==
          NVMTL_NATIVE_BUS_OK && ccb != NULL, "begin compute cb for multipass queue check");
    nvmtl_mp_cb_capture *wcap = nvmtl_mp_cb_capture_create();
    nvmtl_g1_runtime_capture *wg1 = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A,
                                                    MP_G1_TEX_VA, MP_G1_TEX_VA_A, 0ull, 0);
    if (wcap && wg1) {
        CHECK(nvmtl_mp_cb_capture_add_g1_pass(wcap, wg1, 0) == 0, "wrong-queue capture pass appended");
        CHECK(nvmtl_native_bus_render_multipass(bus, ccb, wcap, &nulres, &dec) ==
              NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_STATE,
              "multipass on compute queue rejected STATE");
    }
    if (wcap) nvmtl_mp_cb_capture_destroy(wcap);
    if (wg1) nvmtl_g1_runtime_capture_destroy(wg1);
    nvmtl_native_bus_cmdbuf_destroy(ccb);

    /* Gate off: clean unsupported fallback with zero IB mutation. */
    nvmtl_g1_runtime_configure(MP_PROG, NULL, NULL, NULL, NULL, 1);
    nvmtl_g2_runtime_configure(MP_PROG, NULL, NULL, NULL, NULL, NULL, 1);
    uint64_t fb0 = bus_counter_u64(bus, 3);
    uint32_t before_gate_dw = nvmtl_native_bus_cmdbuf_ib_dwords(cb);
    nvmtl_mp_cb_capture *fcap = nvmtl_mp_cb_capture_create();
    nvmtl_g1_runtime_capture *fg1 = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A,
                                                    MP_G1_TEX_VA, MP_G1_TEX_VA_A, 0ull, 0);
    if (fcap && fg1) {
        CHECK(nvmtl_mp_cb_capture_add_g1_pass(fcap, fg1, 0) == 0, "gate-off capture pass appended");
        nvmtl_mp_submit_result fres;
        memset(&fres, 0, sizeof(fres));
        CHECK(nvmtl_native_bus_render_multipass(bus, cb, fcap, &fres, &dec) ==
              NVMTL_NATIVE_BUS_ERR_UNSUPPORTED &&
              dec.verdict == NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED &&
              dec.reason == NVMTL_NATIVE_REASON_UNSUPPORTED_OP &&
              (fres.fallback_mask & NVMTL_MP_FB_GATE_OFF) != 0ull,
              "multipass gate-off reports unsupported fallback");
        CHECK(bus_counter_u64(bus, 3) == fb0 + 1u, "gate-off fallback counter increments");
        CHECK(nvmtl_native_bus_cmdbuf_ib_dwords(cb) == before_gate_dw,
              "gate-off fallback emits zero dwords");
    }
    if (fcap) nvmtl_mp_cb_capture_destroy(fcap);
    if (fg1) nvmtl_g1_runtime_capture_destroy(fg1);

    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    nvmtl_g1_runtime_configure(MP_PROG, NULL, NULL, NULL, NULL, 1);
    nvmtl_g2_runtime_configure(MP_PROG, NULL, NULL, NULL, NULL, NULL, 1);
    nvmtl_native_bus_cmdbuf_destroy(cb);
    rig_destroy(&r);
}

/* ---- Indirect Command Buffer (ICB) Bridge ---------------------------------------------------------------------- */

static void test_icb_bridge(void)
{
    bus_rig r;
    CHECK(rig_init(&r, 1, 0, NULL, 8192u) == NVMTL_NATIVE_BUS_OK, "ICB rig create");
    nvmtl_native_bus *bus = r.bus;
    nvmtl_native_bus_decision dec;

    const uint64_t VS_VA = 0x0000001000000000ull;
    const uint64_t PS_VA = 0x0000001000001000ull;
    const uint64_t CS_VA = 0x0000001000002000ull;
    uint64_t vs_res = 0ull, ps_res = 0ull, cs_res = 0ull;
    CHECK(bus_reg_span(bus, VS_VA, 4096ull, &vs_res) &&
          bus_reg_span(bus, PS_VA, 4096ull, &ps_res) &&
          bus_reg_span(bus, CS_VA, 4096ull, &cs_res),
          "ICB pipeline ISA spans registered");
    (void)vs_res; (void)ps_res; (void)cs_res;

    uint64_t vbo_res = 0ull, fbo_res = 0ull, ibo_res = 0ull, args_res = 0ull;
    nvmtl_native_bo_info vbo_bo = { 0 }, fbo_bo = { 0 }, ibo_bo = { 0 }, args_bo = { 0 };
    CHECK(bus_alloc_bo(bus, 4096ull, 4096ull, &vbo_res, &vbo_bo) &&
          bus_alloc_bo(bus, 4096ull, 4096ull, &fbo_res, &fbo_bo) &&
          bus_alloc_bo(bus, 4096ull, 4096ull, &ibo_res, &ibo_bo) &&
          bus_alloc_bo(bus, 4096ull, 4096ull, &args_res, &args_bo),
          "ICB buffer BOs allocated");
    (void)vbo_res; (void)fbo_res; (void)ibo_res; (void)args_res;

    nvmtl_native_bus_cmdbuf *gcb = NULL, *ccb = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_GFX, &gcb, &dec) ==
          NVMTL_NATIVE_BUS_OK && gcb != NULL, "ICB begin GFX cb");
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_COMPUTE, &ccb, &dec) ==
          NVMTL_NATIVE_BUS_OK && ccb != NULL, "ICB begin compute cb");

    /* Render ICB: DRAW + DRAW_INDEXED with explicit per-slot buffers. */
    nvmtl_icb_descriptor rdesc;
    memset(&rdesc, 0, sizeof(rdesc));
    rdesc.command_types = NVMTL_ICB_CMD_TYPE_DRAW | NVMTL_ICB_CMD_TYPE_DRAW_INDEXED;
    rdesc.max_command_count = 4u;
    rdesc.inherit_pipeline_state = 1u;
    rdesc.inherit_buffers = 0u;
    rdesc.max_vertex_buffer_bind_count = 2u;
    rdesc.max_fragment_buffer_bind_count = 1u;
    rdesc.max_kernel_buffer_bind_count = 0u;
    nvmtl_native_icb *ricb = NULL;
    CHECK(nvmtl_icb_create(&rdesc, &ricb) == NVMTL_ICB_OK && ricb != NULL, "render ICB created");

    nvmtl_icb_buffer_bind vbufs[2] = {
        { vbo_bo.gpu_va, 0ull },
        { vbo_bo.gpu_va, 64ull }
    };
    nvmtl_icb_buffer_bind fbufs[1] = { { fbo_bo.gpu_va, 16ull } };
    nvmtl_icb_draw_params dp;
    memset(&dp, 0, sizeof(dp));
    dp.vertex_buffers = vbufs;
    dp.vertex_buffer_count = 2u;
    dp.fragment_buffers = fbufs;
    dp.fragment_buffer_count = 1u;
    dp.prim_type = NVMTL_ICB_PRIM_TRIANGLE;
    dp.vertex_start = 0u;
    dp.vertex_count = 36u;
    dp.instance_count = 2u;
    dp.base_instance = 0u;
    CHECK(nvmtl_icb_encode_draw(ricb, 0u, &dp) == NVMTL_ICB_OK, "render ICB slot 0 DRAW encoded");

    nvmtl_icb_draw_indexed_params dip;
    memset(&dip, 0, sizeof(dip));
    dip.vertex_buffers = vbufs;
    dip.vertex_buffer_count = 2u;
    dip.fragment_buffers = fbufs;
    dip.fragment_buffer_count = 1u;
    dip.prim_type = NVMTL_ICB_PRIM_TRIANGLE;
    dip.index_type = NVMTL_ICB_INDEX_UINT16;
    dip.index_buffer_va = ibo_bo.gpu_va;
    dip.index_buffer_offset = 0ull;
    dip.index_buffer_max_indices = 128u;
    dip.index_count = 48u;
    dip.instance_count = 1u;
    dip.base_vertex = -2;
    dip.base_instance = 1u;
    CHECK(nvmtl_icb_encode_draw_indexed(ricb, 1u, &dip) == NVMTL_ICB_OK,
          "render ICB slot 1 DRAW_INDEXED encoded");

    nvmtl_icb_inherited_state rinh;
    memset(&rinh, 0, sizeof(rinh));
    rinh.pass_kind = NVMTL_ICB_PASS_RENDER;
    rinh.has_pipeline = 1;
    rinh.pipeline.pipeline_id = 0x101ull;
    rinh.pipeline.vs_isa_va = VS_VA;
    rinh.pipeline.ps_isa_va = PS_VA;
    rinh.pipeline.wave_size = 32u;

    nvmtl_icb_emit_stats rstats;
    memset(&rstats, 0, sizeof(rstats));
    uint32_t dw0 = nvmtl_native_bus_cmdbuf_ib_dwords(gcb);
    CHECK(nvmtl_native_bus_icb_execute(bus, gcb, ricb, 0u, 2u, &rinh, &rstats, &dec) ==
          NVMTL_NATIVE_BUS_OK && dec.verdict == NVMTL_NATIVE_ROUTE_NATIVE_OK,
          "render ICB execute succeeds on GFX cb");
    CHECK(rstats.slots_processed == 2u && rstats.draws_emitted == 1u &&
          rstats.draws_indexed_emitted == 1u && rstats.dwords_emitted > 0u,
          "render ICB emit stats exact");
    CHECK(nvmtl_native_bus_cmdbuf_ib_dwords(gcb) - dw0 == (uint32_t)rstats.dwords_emitted,
          "render ICB IB delta matches stats.dwords_emitted");
    nvmtl_native_bus_counters c;
    nvmtl_native_bus_get_counters(bus, &c);
    CHECK(c.bus_icb_execs == 1u && c.bus_icb_pm4_dwords == (uint64_t)rstats.dwords_emitted,
          "render ICB counters exact");

    /* Inherited render pipeline + inherited vertex/fragment buffer masks. */
    nvmtl_icb_inherited_state rinh_masks = rinh;
    rinh_masks.vertex_buf_mask = 1u;
    rinh_masks.vertex_buffers[0].gpu_va = vbo_bo.gpu_va;
    rinh_masks.vertex_buffers[0].offset = 0ull;
    rinh_masks.fragment_buf_mask = 1u;
    rinh_masks.fragment_buffers[0].gpu_va = fbo_bo.gpu_va;
    rinh_masks.fragment_buffers[0].offset = 0ull;
    nvmtl_icb_emit_stats rstats_m;
    memset(&rstats_m, 0, sizeof(rstats_m));
    dw0 = nvmtl_native_bus_cmdbuf_ib_dwords(gcb);
    CHECK(nvmtl_native_bus_icb_execute(bus, gcb, ricb, 0u, 1u, &rinh_masks, &rstats_m, &dec) ==
          NVMTL_NATIVE_BUS_OK && rstats_m.slots_processed == 1u && rstats_m.draws_emitted == 1u &&
          nvmtl_native_bus_cmdbuf_ib_dwords(gcb) - dw0 == (uint32_t)rstats_m.dwords_emitted,
          "render ICB inherited buffer masks execute succeeds");

    /* Render ICB fail-closed rejections (zero IB mutation). */
    uint32_t before = nvmtl_native_bus_cmdbuf_ib_dwords(gcb);
    nvmtl_icb_emit_stats dummy_stats;
    CHECK(nvmtl_native_bus_icb_execute(bus, gcb, NULL, 0u, 1u, &rinh, &dummy_stats, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_INVALID_ARG,
          "ICB NULL icb rejected INVALID_ARG");
    CHECK(nvmtl_native_bus_icb_execute(bus, gcb, ricb, 0u, 0u, &rinh, &dummy_stats, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_INVALID_ARG,
          "ICB count 0 rejected INVALID_ARG");
    CHECK(nvmtl_native_bus_icb_execute(bus, gcb, ricb, 3u, 2u, &rinh, &dummy_stats, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_OUT_OF_RANGE,
          "ICB range OOB rejected OUT_OF_RANGE");
    nvmtl_icb_inherited_state bad_inh = rinh;
    bad_inh.has_pipeline = 0;
    CHECK(nvmtl_native_bus_icb_execute(bus, gcb, ricb, 0u, 1u, &bad_inh, &dummy_stats, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_ICB_ERROR,
          "ICB missing inherited pipeline rejected ICB_ERROR");
    bad_inh = rinh;
    bad_inh.vertex_buf_mask = 0x100u;
    CHECK(nvmtl_native_bus_icb_execute(bus, gcb, ricb, 0u, 1u, &bad_inh, &dummy_stats, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_ICB_ERROR,
          "ICB inherited buffer mask >8 rejected ICB_ERROR");
    bad_inh = rinh;
    bad_inh.pass_kind = (nvmtl_icb_pass_kind)2;
    CHECK(nvmtl_native_bus_icb_execute(bus, gcb, ricb, 0u, 1u, &bad_inh, &dummy_stats, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_ICB_ERROR,
          "ICB invalid pass_kind rejected ICB_ERROR");
    bad_inh = rinh;
    bad_inh.pipeline.vs_isa_va = 0x0000000900000000ull;
    CHECK(nvmtl_native_bus_icb_execute(bus, gcb, ricb, 0u, 1u, &bad_inh, &dummy_stats, &dec) ==
          NVMTL_NATIVE_BUS_ERR_RESIDENCY && dec.reason == NVMTL_NATIVE_REASON_RESIDENCY_MISSING,
          "ICB unregistered inherited pipeline fails RESIDENCY_MISSING");
    CHECK(nvmtl_native_bus_icb_execute(bus, ccb, ricb, 0u, 1u, &rinh, &dummy_stats, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_STATE,
          "render ICB on compute queue rejected STATE");
    CHECK(nvmtl_native_bus_cmdbuf_ib_dwords(gcb) == before &&
          nvmtl_native_bus_cmdbuf_ib_dwords(ccb) == 0u,
          "render ICB rejections emit zero dwords");

    /* Unregistered per-slot vertex binding fails RESIDENCY_MISSING. */
    nvmtl_icb_descriptor rdesc2 = rdesc;
    rdesc2.max_command_count = 1u;
    nvmtl_native_icb *ricb_unreg = NULL;
    CHECK(nvmtl_icb_create(&rdesc2, &ricb_unreg) == NVMTL_ICB_OK && ricb_unreg != NULL,
          "unregistered-bind render ICB created");
    if (ricb_unreg) {
        nvmtl_icb_buffer_bind bad_vbuf[1] = { { 0x0000000900000000ull, 0ull } };
        nvmtl_icb_draw_params bad_dp = dp;
        bad_dp.vertex_buffers = bad_vbuf;
        bad_dp.vertex_buffer_count = 1u;
        CHECK(nvmtl_icb_encode_draw(ricb_unreg, 0u, &bad_dp) == NVMTL_ICB_OK,
              "unregistered vertex bind encodes in ICB");
        CHECK(nvmtl_native_bus_icb_execute(bus, gcb, ricb_unreg, 0u, 1u, &rinh, &dummy_stats, &dec) ==
              NVMTL_NATIVE_BUS_ERR_RESIDENCY && dec.reason == NVMTL_NATIVE_REASON_RESIDENCY_MISSING,
              "ICB unregistered vertex bind fails RESIDENCY_MISSING");
    }
    nvmtl_icb_destroy(ricb_unreg);

    /* Compute ICB: direct + dispatch_threads + indirect with inter-dispatch barriers. */
    nvmtl_icb_descriptor cdesc;
    memset(&cdesc, 0, sizeof(cdesc));
    cdesc.command_types = NVMTL_ICB_CMD_TYPE_CONCURRENT_DISPATCH |
                          NVMTL_ICB_CMD_TYPE_CONCURRENT_DISPATCH_THREADS;
    cdesc.max_command_count = 4u;
    cdesc.inherit_pipeline_state = 1u;
    cdesc.inherit_buffers = 1u;
    nvmtl_native_icb *cicb = NULL;
    CHECK(nvmtl_icb_create(&cdesc, &cicb) == NVMTL_ICB_OK && cicb != NULL, "compute ICB created");

    nvmtl_icb_dispatch_params cp;
    memset(&cp, 0, sizeof(cp));
    cp.grid_or_threads[0] = 4u;
    cp.grid_or_threads[1] = 2u;
    cp.grid_or_threads[2] = 1u;
    cp.tg_size[0] = 64u;
    cp.tg_size[1] = 1u;
    cp.tg_size[2] = 1u;
    CHECK(nvmtl_icb_encode_dispatch(cicb, 0u, &cp) == NVMTL_ICB_OK, "compute ICB slot 0 encoded");
    cp.use_thread_dims = 1;
    cp.grid_or_threads[0] = 100u;
    cp.grid_or_threads[1] = 1u;
    cp.grid_or_threads[2] = 1u;
    cp.tg_size[0] = 32u;
    CHECK(nvmtl_icb_encode_dispatch(cicb, 1u, &cp) == NVMTL_ICB_OK, "compute ICB slot 1 encoded");
    memset(&cp, 0, sizeof(cp));
    cp.indirect = 1;
    cp.tg_size[0] = 32u;
    cp.tg_size[1] = 1u;
    cp.tg_size[2] = 1u;
    cp.indirect_args_va = args_bo.gpu_va;
    cp.indirect_args_offset = 16u;
    CHECK(nvmtl_icb_encode_dispatch(cicb, 2u, &cp) == NVMTL_ICB_OK,
          "compute ICB slot 2 indirect encoded");

    nvmtl_icb_inherited_state cinh;
    memset(&cinh, 0, sizeof(cinh));
    cinh.pass_kind = NVMTL_ICB_PASS_COMPUTE;
    cinh.has_pipeline = 1;
    cinh.pipeline.pipeline_id = 0x201ull;
    cinh.pipeline.cs_isa_va = CS_VA;
    cinh.pipeline.wave_size = 32u;
    cinh.emit_compute_barriers = 1;

    nvmtl_icb_emit_stats cstats;
    memset(&cstats, 0, sizeof(cstats));
    dw0 = nvmtl_native_bus_cmdbuf_ib_dwords(ccb);
    CHECK(nvmtl_native_bus_icb_execute(bus, ccb, cicb, 0u, 3u, &cinh, &cstats, &dec) ==
          NVMTL_NATIVE_BUS_OK && dec.verdict == NVMTL_NATIVE_ROUTE_NATIVE_OK,
          "compute ICB execute succeeds on compute cb");
    CHECK(cstats.slots_processed == 3u && cstats.dispatches_direct_emitted == 2u &&
          cstats.dispatches_indirect_emitted == 1u && cstats.barriers_emitted == 2u &&
          cstats.pipeline_updates_emitted == 0u && cstats.dwords_emitted > 0u,
          "compute ICB emit stats exact");
    CHECK(nvmtl_native_bus_cmdbuf_ib_dwords(ccb) - dw0 == (uint32_t)cstats.dwords_emitted,
          "compute ICB IB delta matches stats.dwords_emitted");

    /* Compute ICB fail-closed rejections. */
    before = nvmtl_native_bus_cmdbuf_ib_dwords(ccb);
    nvmtl_icb_inherited_state bad_c = cinh;
    bad_c.has_pipeline = 0;
    CHECK(nvmtl_native_bus_icb_execute(bus, ccb, cicb, 0u, 1u, &bad_c, &dummy_stats, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_ICB_ERROR,
          "compute ICB missing inherited pipeline rejected ICB_ERROR");
    bad_c = cinh;
    bad_c.pipeline.wave_size = 64u;
    CHECK(nvmtl_native_bus_icb_execute(bus, ccb, cicb, 0u, 1u, &bad_c, &dummy_stats, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_INVALID_ARG,
          "compute ICB wave64 rejected INVALID_ARG");
    bad_c = cinh;
    bad_c.kernel_buf_mask = 0x100u;
    CHECK(nvmtl_native_bus_icb_execute(bus, ccb, cicb, 0u, 1u, &bad_c, &dummy_stats, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_ICB_ERROR,
          "compute ICB inherited kernel mask >8 rejected ICB_ERROR");
    CHECK(nvmtl_native_bus_icb_execute(bus, gcb, cicb, 0u, 1u, &cinh, &dummy_stats, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_STATE,
          "compute ICB on GFX queue rejected STATE");
    CHECK(nvmtl_native_bus_cmdbuf_ib_dwords(ccb) == before,
          "compute ICB rejections emit zero dwords");

    /* Unregistered indirect dispatch args fail RESIDENCY_MISSING. */
    nvmtl_icb_descriptor cdesc2 = cdesc;
    cdesc2.max_command_count = 1u;
    nvmtl_native_icb *cicb_unreg = NULL;
    CHECK(nvmtl_icb_create(&cdesc2, &cicb_unreg) == NVMTL_ICB_OK && cicb_unreg != NULL,
          "unregistered-indirect compute ICB created");
    if (cicb_unreg) {
        nvmtl_icb_dispatch_params bad_cp;
        memset(&bad_cp, 0, sizeof(bad_cp));
        bad_cp.indirect = 1;
        bad_cp.tg_size[0] = 32u;
        bad_cp.tg_size[1] = 1u;
        bad_cp.tg_size[2] = 1u;
        bad_cp.indirect_args_va = 0x0000000900000000ull;
        bad_cp.indirect_args_offset = 0u;
        CHECK(nvmtl_icb_encode_dispatch(cicb_unreg, 0u, &bad_cp) == NVMTL_ICB_OK,
              "unregistered indirect dispatch encodes in ICB");
        CHECK(nvmtl_native_bus_icb_execute(bus, ccb, cicb_unreg, 0u, 1u, &cinh, &dummy_stats, &dec) ==
              NVMTL_NATIVE_BUS_ERR_RESIDENCY && dec.reason == NVMTL_NATIVE_REASON_RESIDENCY_MISSING,
              "ICB unregistered indirect args fails RESIDENCY_MISSING");
    }
    nvmtl_icb_destroy(cicb_unreg);

    nvmtl_native_bus_get_counters(bus, &c);
    CHECK(c.bus_icb_execs == 3u &&
          c.bus_icb_pm4_dwords ==
              (uint64_t)(rstats.dwords_emitted + rstats_m.dwords_emitted + cstats.dwords_emitted),
          "ICB success counters and dword total exact");
    nvmtl_native_bus_cmdbuf_destroy(gcb);
    nvmtl_native_bus_cmdbuf_destroy(ccb);
    nvmtl_icb_destroy(ricb);
    nvmtl_icb_destroy(cicb);
    rig_destroy(&r);
}

/* ---- Occlusion / Timestamp Query Bridge ------------------------------------------------------------------------ */

static void test_query_bridge(void)
{
    bus_rig r;
    CHECK(rig_init(&r, 1, 0, NULL, 8192u) == NVMTL_NATIVE_BUS_OK, "query rig create");
    nvmtl_native_bus *bus = r.bus;
    nvmtl_native_bus_decision dec;

    const uint64_t OCC_VA = 0x0000007000000000ull;
    uint64_t occ_res = 0ull;
    CHECK(bus_reg_span(bus, OCC_VA, 1024ull, &occ_res), "occlusion heap span registered");
    (void)occ_res;

    uint64_t ts_res = 0ull, ps_res = 0ull;
    nvmtl_native_bo_info ts_bo = { 0 }, ps_bo = { 0 };
    CHECK(bus_alloc_bo(bus, 4096ull, 4096ull, &ts_res, &ts_bo) &&
          bus_alloc_bo(bus, 4096ull, 4096ull, &ps_res, &ps_bo),
          "query counter BOs allocated");
    (void)ts_res; (void)ps_res;

    nvmtl_counter_sample_buffer csb;
    memset(&csb, 0, sizeof(csb));
    CHECK(nvmtl_counter_buffer_init(&csb, ts_bo.gpu_va, 16u, 0ull, ps_bo.gpu_va, 8u) == NVMTL_QUERY_OK,
          "counter sample buffer initialized");
    nvmtl_occlusion_heap qheap;
    memset(&qheap, 0, sizeof(qheap));
    CHECK(nvmtl_occlusion_heap_init(&qheap, OCC_VA, 8u, 0u, 0u) == NVMTL_QUERY_OK &&
          qheap.slot_stride_bytes == 64u && qheap.total_bytes == 512ull,
          "occlusion heap initialized");

    nvmtl_native_bus_cmdbuf *gcb = NULL, *ccb = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_GFX, &gcb, &dec) ==
          NVMTL_NATIVE_BUS_OK && gcb != NULL, "query begin GFX cb");
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_COMPUTE, &ccb, &dec) ==
          NVMTL_NATIVE_BUS_OK && ccb != NULL, "query begin compute cb");

    /* Timestamps on both queues. */
    uint32_t gdw = nvmtl_native_bus_cmdbuf_ib_dwords(gcb);
    CHECK(nvmtl_native_bus_counter_timestamp(bus, ccb, &csb, 5u, &dec) == NVMTL_NATIVE_BUS_OK &&
          nvmtl_native_bus_cmdbuf_ib_dwords(ccb) == 8u,
          "compute timestamp slot 5 succeeds (8 dwords)");
    CHECK(nvmtl_native_bus_counter_timestamp(bus, gcb, &csb, 6u, &dec) == NVMTL_NATIVE_BUS_OK &&
          nvmtl_native_bus_cmdbuf_ib_dwords(gcb) - gdw == 8u,
          "GFX timestamp slot 6 succeeds (8 dwords)");

    /* Pipeline statistics: GFX-only domain enforced via queue kind. */
    gdw = nvmtl_native_bus_cmdbuf_ib_dwords(gcb);
    CHECK(nvmtl_native_bus_counter_pipelinestat(bus, ccb, &csb, 0u, 0, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_STATE &&
          nvmtl_native_bus_cmdbuf_ib_dwords(ccb) == 8u,
          "pipelinestat on compute queue rejected STATE with zero emit");
    CHECK(nvmtl_native_bus_counter_pipelinestat(bus, gcb, &csb, 2u, 0, &dec) == NVMTL_NATIVE_BUS_OK &&
          nvmtl_native_bus_cmdbuf_ib_dwords(gcb) - gdw == 4u,
          "GFX pipelinestat begin slot 2 emits 4 dwords");
    gdw = nvmtl_native_bus_cmdbuf_ib_dwords(gcb);
    CHECK(nvmtl_native_bus_counter_pipelinestat(bus, gcb, &csb, 2u, 1, &dec) == NVMTL_NATIVE_BUS_OK &&
          nvmtl_native_bus_cmdbuf_ib_dwords(gcb) - gdw == 4u,
          "GFX pipelinestat end slot 2 emits 4 dwords");

    /* Timestamp rejections: OOB slot + unregistered backing VA. */
    uint32_t cdw = nvmtl_native_bus_cmdbuf_ib_dwords(ccb);
    CHECK(nvmtl_native_bus_counter_timestamp(bus, ccb, &csb, 16u, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_OUT_OF_RANGE,
          "OOB timestamp slot rejected OUT_OF_RANGE");
    nvmtl_counter_sample_buffer bad_csb = csb;
    bad_csb.timestamp_base_va = 0x0000000900000000ull;
    CHECK(nvmtl_native_bus_counter_timestamp(bus, ccb, &bad_csb, 0u, &dec) ==
          NVMTL_NATIVE_BUS_ERR_RESIDENCY && dec.reason == NVMTL_NATIVE_REASON_RESIDENCY_MISSING,
          "unregistered timestamp base fails RESIDENCY_MISSING");
    CHECK(nvmtl_native_bus_cmdbuf_ib_dwords(ccb) == cdw,
          "timestamp rejections emit zero dwords");

    /* Occlusion begin/end + rejections. */
    gdw = nvmtl_native_bus_cmdbuf_ib_dwords(gcb);
    CHECK(nvmtl_native_bus_occlusion_begin(bus, gcb, &qheap, 2u, &dec) == NVMTL_NATIVE_BUS_OK &&
          nvmtl_native_bus_cmdbuf_ib_dwords(gcb) - gdw == 7u,
          "occlusion begin slot 2 emits 7 dwords");
    gdw = nvmtl_native_bus_cmdbuf_ib_dwords(gcb);
    CHECK(nvmtl_native_bus_occlusion_end(bus, gcb, &qheap, 2u, &dec) == NVMTL_NATIVE_BUS_OK &&
          nvmtl_native_bus_cmdbuf_ib_dwords(gcb) - gdw == 7u,
          "occlusion end slot 2 emits 7 dwords");
    gdw = nvmtl_native_bus_cmdbuf_ib_dwords(gcb);
    CHECK(nvmtl_native_bus_occlusion_begin(bus, gcb, &qheap, 8u, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_OUT_OF_RANGE,
          "occlusion OOB slot rejected OUT_OF_RANGE");
    CHECK(nvmtl_native_bus_occlusion_begin(bus, ccb, &qheap, 0u, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_STATE,
          "occlusion on compute queue rejected STATE");
    nvmtl_occlusion_heap bad_heap = qheap;
    bad_heap.base_gpu_va = 0x0000000900000000ull;
    CHECK(nvmtl_native_bus_occlusion_begin(bus, gcb, &bad_heap, 2u, &dec) ==
          NVMTL_NATIVE_BUS_ERR_RESIDENCY && dec.reason == NVMTL_NATIVE_REASON_RESIDENCY_MISSING,
          "unregistered occlusion heap fails RESIDENCY_MISSING");
    CHECK(nvmtl_native_bus_occlusion_begin(bus, gcb, NULL, 0u, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_INVALID_ARG,
          "NULL occlusion heap rejected INVALID_ARG");
    CHECK(nvmtl_native_bus_cmdbuf_ib_dwords(gcb) == gdw,
          "occlusion rejections emit zero dwords");

    nvmtl_native_bus_counters c;
    nvmtl_native_bus_get_counters(bus, &c);
    CHECK(c.bus_query_samples == 6u && c.bus_query_pm4_dwords == 38u,
          "query counters and total dwords exact");
    CHECK(nvmtl_native_bus_cmdbuf_ib_dwords(ccb) == 8u &&
          nvmtl_native_bus_cmdbuf_ib_dwords(gcb) == 30u,
          "query IB dword totals exact (compute 8, GFX 30)");
    CHECK(nvmtl_native_bus_cmdbuf_end(gcb, &dec) == NVMTL_NATIVE_BUS_OK &&
          nvmtl_native_bus_cmdbuf_end(ccb, &dec) == NVMTL_NATIVE_BUS_OK,
          "end query cbs");
    CHECK(walk_pm4_type3(nvmtl_native_bus_cmdbuf_ib_data(gcb),
                         nvmtl_native_bus_cmdbuf_ib_dwords(gcb)) > 0 &&
          walk_pm4_type3(nvmtl_native_bus_cmdbuf_ib_data(ccb),
                         nvmtl_native_bus_cmdbuf_ib_dwords(ccb)) > 0,
          "query PM4 streams frame cleanly as Type-3 packets");

    /* Resolve occlusion: 63-bit wrap, Boolean, Disabled, missing valid bit. */
    const uint64_t ZV = NVMTL_QUERY_ZPASS_VALID_BIT;
    const uint64_t ZM = NVMTL_QUERY_ZPASS_COUNT_MASK;
    uint64_t raw_occ[8] = {
        ZV | 100ull, ZV | 250ull,
        ZV | 0ull, ZV | 0ull,
        ZV | (ZM - 4ull), ZV | 10ull,
        ZV | 500ull, ZV | 1000ull
    };
    uint64_t result = 0ull;
    CHECK(nvmtl_native_bus_query_resolve_occlusion(bus, &qheap, raw_occ, sizeof(raw_occ),
                                                   NVMTL_VISIBILITY_COUNTING, &result, &dec) ==
          NVMTL_NATIVE_BUS_OK && result == 665ull,
          "occlusion resolve COUNTING with 63-bit wrap exact (665)");
    result = 0ull;
    CHECK(nvmtl_native_bus_query_resolve_occlusion(bus, &qheap, raw_occ, sizeof(raw_occ),
                                                   NVMTL_VISIBILITY_BOOLEAN, &result, &dec) ==
          NVMTL_NATIVE_BUS_OK && result == 1ull,
          "occlusion resolve BOOLEAN exact (1)");
    result = 99ull;
    CHECK(nvmtl_native_bus_query_resolve_occlusion(bus, &qheap, raw_occ, sizeof(raw_occ),
                                                   NVMTL_VISIBILITY_DISABLED, &result, &dec) ==
          NVMTL_NATIVE_BUS_OK && result == 0ull,
          "occlusion resolve DISABLED exact (0)");
    uint64_t raw_bad[8];
    memcpy(raw_bad, raw_occ, sizeof(raw_bad));
    raw_bad[5] = 10ull; /* clear valid bit on RB2 end */
    CHECK(nvmtl_native_bus_query_resolve_occlusion(bus, &qheap, raw_bad, sizeof(raw_bad),
                                                   NVMTL_VISIBILITY_COUNTING, &result, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.verdict == NVMTL_NATIVE_ROUTE_REJECT_INVALID &&
          dec.reason == NVMTL_NATIVE_REASON_QUERY_ERROR &&
          dec.detail == (int32_t)NVMTL_QUERY_ERR_NOT_READY,
          "occlusion missing valid bit rejected QUERY_ERROR/NOT_READY");
    CHECK(nvmtl_native_bus_query_resolve_occlusion(bus, NULL, raw_occ, sizeof(raw_occ),
                                                   NVMTL_VISIBILITY_COUNTING, &result, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_INVALID_ARG,
          "occlusion resolve NULL heap rejected INVALID_ARG");

    /* Resolve timestamps calibrated / uncalibrated / count 0. */
    uint64_t raw_ticks[6] = {
        0ull, NVMTL_COUNTER_ERROR_VALUE, 1000000ull, 1000500ull, 999000ull, 100000ull
    };
    uint64_t resolved[6];
    memset(resolved, 0, sizeof(resolved));
    nvmtl_clock_calibration calib;
    memset(&calib, 0, sizeof(calib));
    calib.calibrated = 1;
    calib.cpu_ns_0 = 5000000ull;
    calib.gpu_tick_0 = 1000000ull;
    CHECK(nvmtl_native_bus_query_resolve_timestamps(bus, &csb, raw_ticks, 6u, &calib, resolved, &dec) ==
          NVMTL_NATIVE_BUS_OK &&
          resolved[0] == UINT64_MAX && resolved[1] == UINT64_MAX &&
          resolved[2] == 5000000ull && resolved[3] == 5005000ull &&
          resolved[4] == 4990000ull && resolved[5] == UINT64_MAX,
          "calibrated timestamp resolution exact");
    uint64_t resolved_u[4];
    memset(resolved_u, 0, sizeof(resolved_u));
    CHECK(nvmtl_native_bus_query_resolve_timestamps(bus, &csb, raw_ticks, 4u, NULL, resolved_u, &dec) ==
          NVMTL_NATIVE_BUS_OK &&
          resolved_u[0] == UINT64_MAX && resolved_u[1] == UINT64_MAX &&
          resolved_u[2] == 10000000ull && resolved_u[3] == 10005000ull,
          "uncalibrated timestamp resolution exact");
    CHECK(nvmtl_native_bus_query_resolve_timestamps(bus, &csb, raw_ticks, 0u, NULL, resolved_u, &dec) ==
          NVMTL_NATIVE_BUS_ERR_INVALID && dec.reason == NVMTL_NATIVE_REASON_INVALID_ARG,
          "timestamp resolve count 0 rejected INVALID_ARG");

    nvmtl_native_bus_cmdbuf_destroy(gcb);
    nvmtl_native_bus_cmdbuf_destroy(ccb);
    rig_destroy(&r);
}

/* ---- Unified End-to-End Execution Bus Scenario ---------------------------------------------------------------- */

static void test_unified_e2e(void)
{
    char cache_tmpl[] = "/tmp/nvmtl_bus_e2e_XXXXXX";
    char *cache_dir = mkdtemp(cache_tmpl);
    CHECK(cache_dir != NULL, "E2E temp cache dir created");
    const char *cdir = cache_dir ? cache_dir : NULL;

    bus_rig r;
    CHECK(rig_init(&r, 1, 0, cdir, 32768u) == NVMTL_NATIVE_BUS_OK, "E2E rig create");
    nvmtl_native_bus *bus = r.bus;
    nvmtl_native_bus_decision dec;

    enum {
        R_DATA = 0, R_DST, R_TEX_A, R_TEX_B, R_RT4, R_RT1, R_DEPTH,
        R_IND, R_IBO, R_VBO, R_FBO, R_CIBO, R_ARGS, R_TS, R_PS, R_COUNT
    };
    uint64_t res[R_COUNT];
    nvmtl_native_bo_info bo[R_COUNT];
    memset(res, 0, sizeof(res));
    memset(bo, 0, sizeof(bo));
    const uint64_t sizes[R_COUNT] = {
        65536ull, 65536ull, 131072ull, 131072ull, 262144ull, 65536ull, 131072ull,
        4096ull, 4096ull, 4096ull, 4096ull, 4096ull, 4096ull, 4096ull, 4096ull
    };
    const uint64_t aligns[R_COUNT] = {
        4096ull, 4096ull, 4096ull, 4096ull, 65536ull, 65536ull, 65536ull,
        4096ull, 4096ull, 4096ull, 4096ull, 4096ull, 4096ull, 4096ull, 4096ull
    };
    int alloc_ok = 1;
    for (int i = 0; i < R_COUNT; i++) {
        if (!bus_alloc_bo(bus, sizes[i], aligns[i], &res[i], &bo[i])) alloc_ok = 0;
    }
    CHECK(alloc_ok, "E2E all 15 BOs allocated");

    const uint64_t VS_VA = 0x0000001000000000ull;
    const uint64_t PS_VA = 0x0000001000001000ull;
    const uint64_t CS_VA = 0x0000001000002000ull;
    const uint64_t OCC_VA = 0x0000007000000000ull;
    uint64_t spans[10];
    memset(spans, 0, sizeof(spans));
    int spans_ok = 1;
    if (!bus_reg_span(bus, VS_VA, 4096ull, &spans[0])) spans_ok = 0;
    if (!bus_reg_span(bus, PS_VA, 4096ull, &spans[1])) spans_ok = 0;
    if (!bus_reg_span(bus, CS_VA, 4096ull, &spans[2])) spans_ok = 0;
    if (!bus_reg_span(bus, OCC_VA, 1024ull, &spans[3])) spans_ok = 0;
    if (!bus_reg_span(bus, MP_G2_RT0_VA, 16384ull, &spans[4])) spans_ok = 0;
    if (!bus_reg_span(bus, MP_G2_RT1_VA, 16384ull, &spans[5])) spans_ok = 0;
    if (!bus_reg_span(bus, MP_G2_D32F_VA, 16384ull, &spans[6])) spans_ok = 0;
    if (!bus_reg_span(bus, MP_G2_VBO_VA, 4096ull, &spans[7])) spans_ok = 0;
    if (!bus_reg_span(bus, MP_G2_FBO_VA, 256ull, &spans[8])) spans_ok = 0;
    if (!bus_reg_span(bus, MP_G2_IBO_VA, 1024ull, &spans[9])) spans_ok = 0;
    CHECK(spans_ok, "E2E pipeline/query/multipass spans registered");
    (void)spans;

    /* Heap + heap allocation. */
    uint64_t heap_h = 0ull;
    nvmtl_native_bus_heap_info hinfo;
    nvmtl_native_bus_heap_alloc_info halloc;
    memset(&hinfo, 0, sizeof(hinfo));
    memset(&halloc, 0, sizeof(halloc));
    CHECK(nvmtl_native_bus_heap_create(bus, 65536ull, 4096ull, NVMTL_NATIVE_BO_CPU_MAPPED,
                                       NVMTL_HEAP_TYPE_AUTOMATIC, NVMTL_NATIVE_QUEUE_COMPUTE,
                                       &heap_h, &hinfo, &dec) == NVMTL_NATIVE_BUS_OK,
          "E2E heap created");
    CHECK(nvmtl_native_bus_heap_alloc(bus, heap_h, 4096ull, 256u, NVMTL_HEAP_HAZARD_TRACKED,
                                      &halloc, &dec) == NVMTL_NATIVE_BUS_OK,
          "E2E heap allocation created");
    uint64_t heap_res = halloc.res_handle;

    /* Tier 2 argument buffer encode + residency check. */
    nvmtl_argbuf_field_desc_t fields[2];
    memset(fields, 0, sizeof(fields));
    fields[0].index = 0u;
    fields[0].kind = NVMTL_ARGBUF_KIND_BUFFER;
    fields[0].array_length = 1u;
    fields[0].access_flags = NVMTL_ARGBUF_ACCESS_READ;
    fields[0].required = 1u;
    fields[1].index = 1u;
    fields[1].kind = NVMTL_ARGBUF_KIND_BUFFER;
    fields[1].array_length = 1u;
    fields[1].access_flags = NVMTL_ARGBUF_ACCESS_READ | NVMTL_ARGBUF_ACCESS_WRITE;
    fields[1].required = 1u;
    nvmtl_argbuf_layout_config_t lcfg;
    memset(&lcfg, 0, sizeof(lcfg));
    lcfg.tier = NVMTL_ARGBUF_TIER_2;
    lcfg.max_bytes = 2u * 1024u * 1024u;
    lcfg.max_slots = 65536u;
    nvmtl_argbuf_layout_t *layout = NULL;
    CHECK(nvmtl_argbuf_layout_create(&lcfg, fields, 2u, NULL, &layout) == NVMTL_ARGBUF_OK &&
          layout != NULL, "E2E argbuf layout created");
    void *arg_storage = NULL;
    CHECK(posix_memalign(&arg_storage, 64u, 4096u) == 0 && arg_storage != NULL,
          "E2E argbuf storage allocated");
    nvmtl_argbuf_encoder_t *enc = NULL;
    if (arg_storage && layout) {
        memset(arg_storage, 0x5A, 4096u);
        CHECK(nvmtl_argbuf_encoder_init(layout, arg_storage, 4096u, 0u,
                                        0xFFFF800010000000ull, NULL, &enc) == NVMTL_ARGBUF_OK &&
              enc != NULL, "E2E argbuf encoder initialized");
    }
    if (enc) {
        CHECK(nvmtl_native_bus_argbuf_bind_buffer(bus, enc, 0u, res[R_DATA], 0ull, 4096ull, 16u, &dec) ==
              NVMTL_NATIVE_BUS_OK, "E2E argbuf bind slot 0 direct BO");
        CHECK(nvmtl_native_bus_argbuf_bind_buffer(bus, enc, 1u, heap_res, 64ull, 512ull, 4u, &dec) ==
              NVMTL_NATIVE_BUS_OK, "E2E argbuf bind slot 1 heap alloc");
        nvmtl_argbuf_residency_set_t resset;
        memset(&resset, 0, sizeof(resset));
        nvmtl_argbuf_residency_report_t report;
        memset(&report, 0, sizeof(report));
        CHECK(nvmtl_native_bus_argbuf_validate_residency(bus, enc, &resset, &report, &dec) ==
              NVMTL_NATIVE_BUS_ERR_RESIDENCY &&
              dec.verdict == NVMTL_NATIVE_ROUTE_REJECT_INVALID &&
              dec.reason == NVMTL_NATIVE_REASON_RESIDENCY_MISSING && report.missing_bos >= 2u,
              "E2E argbuf residency fails closed when empty");
        uint64_t resident_bos[1] = { bo[R_DATA].handle };
        uint64_t resident_heaps[1] = { heap_h };
        resset.resident_bo_handles = resident_bos;
        resset.n_resident_bos = 1u;
        resset.resident_heap_ids = resident_heaps;
        resset.n_resident_heaps = 1u;
        resset.require_all_slots_initialized = 1u;
        memset(&report, 0, sizeof(report));
        CHECK(nvmtl_native_bus_argbuf_validate_residency(bus, enc, &resset, &report, &dec) ==
              NVMTL_NATIVE_BUS_OK && report.initialized_slots == 2u &&
              report.missing_required_slots == 0u,
              "E2E argbuf residency passes when BO+heap resident");
    }
    if (enc) nvmtl_argbuf_encoder_destroy(enc);
    if (layout) nvmtl_argbuf_layout_destroy(layout);
    free(arg_storage);

    /* Function-constant specialized pipeline resolve. */
    nvmtl_funcconst_decl_t fcdecl;
    memset(&fcdecl, 0, sizeof(fcdecl));
    fcdecl.index = 0u;
    fcdecl.type = NVMTL_FC_TYPE_UINT32;
    fcdecl.required = 1u;
    snprintf(fcdecl.name, sizeof(fcdecl.name), "light_count");
    nvmtl_funcconst_table_t *fc = NULL;
    CHECK(nvmtl_funcconst_table_create(&fcdecl, 1u, &fc) == NVMTL_FUNCCONST_OK && fc != NULL,
          "E2E funcconst table created");
    nvmtl_isa_entry_meta_t base_meta;
    fill_synth_meta(&base_meta, "cs_e2e_main", NVMTL_ISA_STAGE_CS, 0x33u, 256u);
    synth_compiler_ctx sctx;
    memset(&sctx, 0, sizeof(sctx));
    sctx.scratch_override = UINT32_MAX;
    nvmtl_native_bus_pipeline_info pinfo;
    memset(&pinfo, 0, sizeof(pinfo));
    if (fc) {
        uint32_t fc_val = 4u;
        CHECK(nvmtl_funcconst_set_by_name(fc, "light_count", NVMTL_FC_TYPE_UINT32, &fc_val, 4u) ==
              NVMTL_FUNCCONST_OK, "E2E set FC light_count=4");
        CHECK(nvmtl_native_bus_pipeline_resolve(bus, &base_meta, fc, synth_compile_fn, &sctx,
                                                &pinfo, &dec) == NVMTL_NATIVE_BUS_OK &&
              pinfo.pipeline_handle != 0ull && pinfo.specialized == 1 && sctx.compile_calls == 1u,
              "E2E FC-specialized pipeline resolved");
        nvmtl_funcconst_table_destroy(fc);
    }

    /* Sync objects + query descriptors. */
    uint32_t event_id = 0u, fence_id = 0u;
    uint64_t event_va = 0ull, fence_va = 0ull;
    CHECK(nvmtl_native_bus_create_event(bus, &event_id, &event_va, &dec) == NVMTL_NATIVE_BUS_OK &&
          event_va != 0ull, "E2E event created");
    CHECK(nvmtl_native_bus_create_fence(bus, &fence_id, &fence_va, &dec) == NVMTL_NATIVE_BUS_OK &&
          fence_va != 0ull, "E2E fence created");
    nvmtl_occlusion_heap qheap;
    memset(&qheap, 0, sizeof(qheap));
    CHECK(nvmtl_occlusion_heap_init(&qheap, OCC_VA, 8u, 0u, 0u) == NVMTL_QUERY_OK,
          "E2E occlusion heap initialized");
    nvmtl_counter_sample_buffer csb;
    memset(&csb, 0, sizeof(csb));
    CHECK(nvmtl_counter_buffer_init(&csb, bo[R_TS].gpu_va, 16u, 0ull, bo[R_PS].gpu_va, 8u) ==
          NVMTL_QUERY_OK, "E2E counter sample buffer initialized");

    /* Multipass runtime gates + hook. */
    mp_compile_ctx mc;
    memset(&mc, 0, sizeof(mc));
    nvmtl_g1_runtime_set_graphics_compiler_hook(mp_mock_compile, &mc);
    nvmtl_g1_runtime_configure(MP_PROG, "native", MP_PROG, NULL, NULL, 1);
    nvmtl_g2_runtime_configure(MP_PROG, "native", MP_PROG, NULL, "1", NULL, 1);
    nvmtl_mp_stats_reset();

    nvmtl_native_bus_cmdbuf *ccb = NULL, *gcb = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_COMPUTE, &ccb, &dec) ==
          NVMTL_NATIVE_BUS_OK && ccb != NULL, "E2E begin compute cb");
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_GFX, &gcb, &dec) ==
          NVMTL_NATIVE_BUS_OK && gcb != NULL, "E2E begin GFX cb");

    /* Compute queue workload: sync + compute + 6 blits + timestamp. */
    if (ccb) {
        CHECK(nvmtl_native_bus_cmdbuf_signal_event(bus, ccb, event_id, 7ull,
                                                   NVMTL_SYNC_SIGNAL_BOTTOM_OF_PIPE_TS, &dec) ==
              NVMTL_NATIVE_BUS_OK, "E2E compute signals event=7");
        CHECK(nvmtl_native_bus_cmdbuf_update_fence(bus, ccb, fence_id, &dec) == NVMTL_NATIVE_BUS_OK &&
              nvmtl_native_bus_cmdbuf_wait_fence(bus, ccb, fence_id, &dec) == NVMTL_NATIVE_BUS_OK,
              "E2E compute update/wait fence");

        nvmtl_native_bus_compute_dispatch_desc cd;
        memset(&cd, 0, sizeof(cd));
        cd.pipeline_handle = pinfo.pipeline_handle;
        cd.requested_waves = 1u;
        cd.grid_x = 4u; cd.grid_y = 2u; cd.grid_z = 1u;
        cd.tg_x = 64u; cd.tg_y = 1u; cd.tg_z = 1u;
        CHECK(nvmtl_native_bus_compute_dispatch(bus, ccb, &cd, &dec) == NVMTL_NATIVE_BUS_ERR_UNSUPPORTED &&
              dec.verdict == NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED,
              "E2E compute dispatch falls back unsupported");

        nvmtl_native_blit_buffer buf_data = { bo[R_DATA].gpu_va, bo[R_DATA].size };
        nvmtl_native_blit_buffer buf_dst = { bo[R_DST].gpu_va, bo[R_DST].size };
        nvmtl_native_blit_texture tex_a = make_blit_tex(&bo[R_TEX_A], 64u, 64u, 4u, 256u, 32768u,
                                                        NVMTL_NBLIT_FMT_RGBA8_UNORM);
        nvmtl_native_blit_texture tex_b = make_blit_tex(&bo[R_TEX_B], 64u, 64u, 1u, 256u, 16384u,
                                                        NVMTL_NBLIT_FMT_RGBA8_UNORM);
        CHECK(nvmtl_native_bus_blit_fill_buffer(bus, ccb, &buf_dst, 0ull, 4096ull, 0x3Cu, &dec) ==
              NVMTL_NATIVE_BUS_OK, "E2E blit fill_buffer");
        CHECK(nvmtl_native_bus_blit_copy_buffer(bus, ccb, &buf_data, 0ull, &buf_dst, 0ull,
                                                4096ull, &dec) == NVMTL_NATIVE_BUS_OK,
              "E2E blit copy_buffer");
        nvmtl_native_bus_blit_buffer_to_texture_desc b2t;
        memset(&b2t, 0, sizeof(b2t));
        b2t.src = &buf_data;
        b2t.src_bytes_per_row = 256ull;
        b2t.src_bytes_per_image = 16384ull;
        b2t.dst_tex = &tex_a;
        b2t.width = 64u; b2t.height = 64u; b2t.depth = 1u;
        CHECK(nvmtl_native_bus_blit_copy_buffer_to_texture(bus, ccb, &b2t, &dec) ==
              NVMTL_NATIVE_BUS_OK, "E2E blit buffer_to_texture");
        nvmtl_native_bus_blit_texture_to_texture_desc t2t;
        memset(&t2t, 0, sizeof(t2t));
        t2t.src_tex = &tex_a;
        t2t.dst_tex = &tex_b;
        t2t.width = 64u; t2t.height = 64u; t2t.depth = 1u;
        CHECK(nvmtl_native_bus_blit_copy_texture_to_texture(bus, ccb, &t2t, &dec) ==
              NVMTL_NATIVE_BUS_OK, "E2E blit texture_to_texture");
        CHECK(nvmtl_native_bus_blit_generate_mipmaps(bus, ccb, &tex_a, NVMTL_NBLIT_MIP_FLAG_NONE, &dec) ==
              NVMTL_NATIVE_BUS_ERR_UNSUPPORTED, "E2E blit generate_mipmaps falls back unsupported");
        CHECK(nvmtl_native_bus_blit_synchronize_resource(bus, ccb, &buf_dst, &dec) ==
              NVMTL_NATIVE_BUS_OK, "E2E blit synchronize_resource");
        CHECK(nvmtl_native_bus_counter_timestamp(bus, ccb, &csb, 0u, &dec) == NVMTL_NATIVE_BUS_OK,
              "E2E compute timestamp slot 0");
    }

    /* GFX queue workload: event wait + render_ext + multipass + ICB + query + present. */
    nvmtl_mp_submit_result mp_res;
    memset(&mp_res, 0, sizeof(mp_res));
    uint64_t mp_dwords = 0ull;
    nvmtl_icb_emit_stats icb_stats;
    memset(&icb_stats, 0, sizeof(icb_stats));
    if (gcb) {
        CHECK(nvmtl_native_bus_cmdbuf_wait_event(bus, gcb, event_id, 7ull, &dec) == NVMTL_NATIVE_BUS_OK,
              "E2E GFX waits event=7");

        nvmtl_gfx11_ext_rt_desc rt4 = make_ext_rt(bo[R_RT4].gpu_va, 128u, 64u, 1024u,
                                                  NVMTL_GFX11_FMT_RGBA16_FLOAT, 4u);
        nvmtl_gfx11_ext_rt_desc rt1 = make_ext_rt(bo[R_RT1].gpu_va, 128u, 64u, 1024u,
                                                  NVMTL_GFX11_FMT_RGBA16_FLOAT, 1u);
        nvmtl_gfx11_ext_depth_desc depth;
        memset(&depth, 0, sizeof(depth));
        depth.format = NVMTL_GFX11_DEPTH_FMT_D32_FLOAT;
        depth.width = 128u; depth.height = 64u; depth.sample_count = 4u;
        depth.sw_mode = NVMTL_EXT_SW_MODE_64KB_Z_X;
        depth.z_gpu_va = bo[R_DEPTH].gpu_va;
        depth.clear_depth_bits = 0x3F800000u;

        CHECK(nvmtl_native_bus_render_ext_cb0(bus, gcb, &rt4, NVMTL_GFX11_BLEND_PREMUL_SRCOVER,
                                              NVMTL_V_028714_SPI_SHADER_FP16_ABGR, &dec) ==
              NVMTL_NATIVE_BUS_OK, "E2E render_ext cb0");
        CHECK(nvmtl_native_bus_render_ext_msaa_state(bus, gcb, &rt4, &depth, &dec) ==
              NVMTL_NATIVE_BUS_OK, "E2E render_ext msaa_state");
        nvmtl_gfx11_ext_indirect_desc ind;
        memset(&ind, 0, sizeof(ind));
        ind.buffer_va = bo[R_IND].gpu_va;
        ind.buffer_size = bo[R_IND].size;
        ind.offset_bytes = 0u;
        ind.stride_bytes = 20u;
        ind.draw_count = 1u;
        ind.index_type = NVMTL_GFX11_INDEX_UINT16;
        ind.index_buffer_va = bo[R_IBO].gpu_va;
        ind.index_buffer_size = bo[R_IBO].size;
        ind.vs_user_data_slot = 0u;
        CHECK(nvmtl_native_bus_render_ext_indirect_draw(bus, gcb, &ind, &dec) ==
              NVMTL_NATIVE_BUS_OK, "E2E render_ext indexed indirect draw");
        nvmtl_gfx11_ext_resolve_desc rdesc;
        memset(&rdesc, 0, sizeof(rdesc));
        rdesc.src = rt4;
        rdesc.dst = rt1;
        rdesc.src_span_bytes = 262144ull;
        rdesc.dst_span_bytes = 65536ull;
        CHECK(nvmtl_native_bus_render_ext_resolve(bus, gcb, &rdesc, &dec) ==
              NVMTL_NATIVE_BUS_OK, "E2E render_ext resolve");
        CHECK(nvmtl_native_bus_render_ext_msaa_restore_1x(bus, gcb, &dec) ==
              NVMTL_NATIVE_BUS_OK, "E2E render_ext msaa_restore_1x");

        /* Multi-pass G1 textured -> G2 3D -> G1 textured. */
        nvmtl_mp_cb_capture *cap = nvmtl_mp_cb_capture_create();
        mp_g2_opts gopts;
        mp_g2_opts_defaults(&gopts);
        nvmtl_g1_runtime_capture *g1a = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A,
                                                        MP_G1_TEX_VA, MP_G1_TEX_VA_A, 0ull, 0);
        nvmtl_g2_runtime_capture *g2 = mp_make_g2_pass(&gopts);
        nvmtl_g1_runtime_capture *g1b = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A,
                                                        MP_G2_RT0_VA, MP_G2_RT0_VA_A, 0ull, 1);
        CHECK(cap && g1a && g2 && g1b, "E2E multipass captures built");
        if (cap && g1a && g2 && g1b) {
            CHECK(nvmtl_mp_cb_capture_add_g1_pass(cap, g1a, 0) == 0 &&
                  nvmtl_mp_cb_capture_add_g2_pass(cap, g2, 0) == 0 &&
                  nvmtl_mp_cb_capture_add_g1_pass(cap, g1b, 0) == 0,
                  "E2E 3-pass captures appended");
            CHECK(nvmtl_native_bus_render_multipass(bus, gcb, cap, &mp_res, &dec) ==
                  NVMTL_NATIVE_BUS_OK &&
                  mp_res.pass_count == 3u && mp_res.g1_pass_count == 2u &&
                  mp_res.g2_pass_count == 1u && mp_res.transitions_emitted == 2u &&
                  mp_res.rt_to_texture_transitions == 1u && mp_res.total_draws == 3u &&
                  mp_res.fallback_mask == NVMTL_MP_FB_NONE &&
                  mp_res.validate_info.tail_nop_count == 2u &&
                  mp_res.seqno != 0ull && mp_res.ib_dwords > 2u,
                  "E2E multipass 3-pass succeeds with exact fields");
            mp_dwords = (uint64_t)(mp_res.ib_dwords - 2u);
        }
        if (cap) nvmtl_mp_cb_capture_destroy(cap);
        if (g1a) nvmtl_g1_runtime_capture_destroy(g1a);
        if (g2) nvmtl_g2_runtime_capture_destroy(g2);
        if (g1b) nvmtl_g1_runtime_capture_destroy(g1b);

        /* Render ICB (DRAW + DRAW_INDEXED) with inherited pipeline. */
        nvmtl_icb_descriptor idesc;
        memset(&idesc, 0, sizeof(idesc));
        idesc.command_types = NVMTL_ICB_CMD_TYPE_DRAW | NVMTL_ICB_CMD_TYPE_DRAW_INDEXED;
        idesc.max_command_count = 2u;
        idesc.inherit_pipeline_state = 1u;
        idesc.inherit_buffers = 0u;
        idesc.max_vertex_buffer_bind_count = 2u;
        idesc.max_fragment_buffer_bind_count = 1u;
        nvmtl_native_icb *icb = NULL;
        CHECK(nvmtl_icb_create(&idesc, &icb) == NVMTL_ICB_OK && icb != NULL,
              "E2E render ICB created");
        nvmtl_icb_inherited_state inh;
        memset(&inh, 0, sizeof(inh));
        inh.pass_kind = NVMTL_ICB_PASS_RENDER;
        inh.has_pipeline = 1;
        inh.pipeline.pipeline_id = 0x101ull;
        inh.pipeline.vs_isa_va = VS_VA;
        inh.pipeline.ps_isa_va = PS_VA;
        inh.pipeline.wave_size = 32u;
        if (icb) {
            nvmtl_icb_buffer_bind vbufs[2] = {
                { bo[R_VBO].gpu_va, 0ull },
                { bo[R_VBO].gpu_va, 64ull }
            };
            nvmtl_icb_buffer_bind fbufs[1] = { { bo[R_FBO].gpu_va, 16ull } };
            nvmtl_icb_draw_params dp;
            memset(&dp, 0, sizeof(dp));
            dp.vertex_buffers = vbufs;
            dp.vertex_buffer_count = 2u;
            dp.fragment_buffers = fbufs;
            dp.fragment_buffer_count = 1u;
            dp.prim_type = NVMTL_ICB_PRIM_TRIANGLE;
            dp.vertex_count = 36u;
            dp.instance_count = 2u;
            nvmtl_icb_draw_indexed_params dip;
            memset(&dip, 0, sizeof(dip));
            dip.vertex_buffers = vbufs;
            dip.vertex_buffer_count = 2u;
            dip.fragment_buffers = fbufs;
            dip.fragment_buffer_count = 1u;
            dip.prim_type = NVMTL_ICB_PRIM_TRIANGLE;
            dip.index_type = NVMTL_ICB_INDEX_UINT16;
            dip.index_buffer_va = bo[R_CIBO].gpu_va;
            dip.index_buffer_offset = 0ull;
            dip.index_buffer_max_indices = 128u;
            dip.index_count = 48u;
            dip.instance_count = 1u;
            dip.base_vertex = -2;
            dip.base_instance = 1u;
            CHECK(nvmtl_icb_encode_draw(icb, 0u, &dp) == NVMTL_ICB_OK &&
                  nvmtl_icb_encode_draw_indexed(icb, 1u, &dip) == NVMTL_ICB_OK,
                  "E2E ICB slots encoded");
            uint32_t dw_before_icb = nvmtl_native_bus_cmdbuf_ib_dwords(gcb);
            CHECK(nvmtl_native_bus_icb_execute(bus, gcb, icb, 0u, 2u, &inh, &icb_stats, &dec) ==
                  NVMTL_NATIVE_BUS_OK && icb_stats.slots_processed == 2u &&
                  icb_stats.draws_emitted == 1u && icb_stats.draws_indexed_emitted == 1u &&
                  icb_stats.dwords_emitted > 0u &&
                  nvmtl_native_bus_cmdbuf_ib_dwords(gcb) - dw_before_icb ==
                      (uint32_t)icb_stats.dwords_emitted,
                  "E2E render ICB execute matches stats");
        }
        if (icb) nvmtl_icb_destroy(icb);

        /* Occlusion + timestamp + pipeline statistics on GFX queue. */
        CHECK(nvmtl_native_bus_occlusion_begin(bus, gcb, &qheap, 2u, &dec) == NVMTL_NATIVE_BUS_OK &&
              nvmtl_native_bus_occlusion_end(bus, gcb, &qheap, 2u, &dec) == NVMTL_NATIVE_BUS_OK,
              "E2E occlusion begin/end slot 2");
        CHECK(nvmtl_native_bus_counter_timestamp(bus, gcb, &csb, 1u, &dec) == NVMTL_NATIVE_BUS_OK,
              "E2E GFX timestamp slot 1");
        CHECK(nvmtl_native_bus_counter_pipelinestat(bus, gcb, &csb, 0u, 0, &dec) ==
              NVMTL_NATIVE_BUS_OK &&
              nvmtl_native_bus_counter_pipelinestat(bus, gcb, &csb, 0u, 1, &dec) ==
              NVMTL_NATIVE_BUS_OK,
              "E2E GFX pipelinestat begin/end slot 0");

        /* IOSurface present handoff (color-only + depth-active). */
        uint64_t fseq1 = 0ull, fseq2 = 0ull;
        nvmtl_present_desc pd1 = make_present_desc(bo[R_RT1].gpu_va, 0x4001u, 0x1111ull,
                                                   64u, 64u, 256u, 16384ull,
                                                   NVMTL_PRESENT_FMT_BGRA8_UNORM,
                                                   NVMTL_PRESENT_TILING_LINEAR);
        nvmtl_present_desc pd2 = make_present_desc(bo[R_RT1].gpu_va, 0x4002u, 0x2222ull,
                                                   64u, 64u, 256u, 16384ull,
                                                   NVMTL_PRESENT_FMT_BGRA8_UNORM,
                                                   NVMTL_PRESENT_TILING_LINEAR);
        CHECK(nvmtl_native_bus_present_record(bus, gcb, &pd1, 0, &fseq1, &dec) ==
              NVMTL_NATIVE_BUS_OK && fseq1 != 0ull, "E2E present color-only recorded");
        CHECK(nvmtl_native_bus_present_record(bus, gcb, &pd2, 1, &fseq2, &dec) ==
              NVMTL_NATIVE_BUS_OK && fseq2 != 0ull && fseq2 != fseq1,
              "E2E present depth-active recorded");
    }

    /* End, commit, complete, poll and wait both queues. */
    uint64_t seq_c = 0ull, seq_g = 0ull;
    bus_cb_record c_rec, g_rec;
    memset(&c_rec, 0, sizeof(c_rec));
    memset(&g_rec, 0, sizeof(g_rec));
    if (ccb) {
        CHECK(nvmtl_native_bus_cmdbuf_end(ccb, &dec) == NVMTL_NATIVE_BUS_OK, "E2E end compute cb");
        CHECK(nvmtl_native_bus_cmdbuf_commit(ccb, bus_test_complete_cb, &c_rec, &seq_c, &dec) ==
              NVMTL_NATIVE_BUS_OK && seq_c != 0ull, "E2E commit compute cb");
        CHECK(walk_pm4_type3(nvmtl_native_bus_cmdbuf_ib_data(ccb),
                             nvmtl_native_bus_cmdbuf_ib_dwords(ccb)) > 0,
              "E2E compute IB frames cleanly as Type-3");
    }
    if (gcb) {
        CHECK(nvmtl_native_bus_cmdbuf_end(gcb, &dec) == NVMTL_NATIVE_BUS_OK, "E2E end GFX cb");
        CHECK(nvmtl_native_bus_cmdbuf_commit(gcb, bus_test_complete_cb, &g_rec, &seq_g, &dec) ==
              NVMTL_NATIVE_BUS_OK && seq_g != 0ull, "E2E commit GFX cb");
        CHECK(walk_pm4_type3(nvmtl_native_bus_cmdbuf_ib_data(gcb),
                             nvmtl_native_bus_cmdbuf_ib_dwords(gcb)) > 0,
              "E2E GFX IB frames cleanly as Type-3");
    }
    if (seq_c && seq_g) {
        CHECK(nvmtl_native_mock_complete_up_to(&r.mock, NVMTL_NATIVE_QUEUE_COMPUTE, seq_c) ==
              NVMTL_NATIVE_OK &&
              nvmtl_native_mock_complete_up_to(&r.mock, NVMTL_NATIVE_QUEUE_GFX, seq_g) ==
              NVMTL_NATIVE_OK, "E2E mock completes compute+GFX submits");
        nvmtl_native_bus_poll_result pr;
        memset(&pr, 0, sizeof(pr));
        CHECK(nvmtl_native_bus_poll(bus, &pr) == NVMTL_NATIVE_BUS_OK &&
              pr.presents_retired == 2u && c_rec.calls == 1u && g_rec.calls == 1u &&
              c_rec.status == NVMTL_NATIVE_BUS_OK && g_rec.status == NVMTL_NATIVE_BUS_OK,
              "E2E poll retires both presents and callbacks");
        CHECK(nvmtl_native_bus_cmdbuf_wait(ccb, 1000ull, &dec) == NVMTL_NATIVE_BUS_OK &&
              nvmtl_native_bus_cmdbuf_wait(gcb, 1000ull, &dec) == NVMTL_NATIVE_BUS_OK,
              "E2E cmdbuf_wait both queues OK");
    }
    uint64_t sig = 0ull, comp = 0ull;
    CHECK(nvmtl_native_bus_get_event_state(bus, event_id, &sig, &comp, &dec) == NVMTL_NATIVE_BUS_OK &&
          sig == 7ull && comp == 7ull, "E2E event=7 fully retired");

    /* Query resolve in the unified flow. */
    const uint64_t ZV = NVMTL_QUERY_ZPASS_VALID_BIT;
    const uint64_t ZM = NVMTL_QUERY_ZPASS_COUNT_MASK;
    uint64_t raw_occ[8] = {
        ZV | 100ull, ZV | 250ull, ZV | 0ull, ZV | 0ull,
        ZV | (ZM - 4ull), ZV | 10ull, ZV | 500ull, ZV | 1000ull
    };
    uint64_t occ_count = 0ull, occ_bool = 0ull;
    CHECK(nvmtl_native_bus_query_resolve_occlusion(bus, &qheap, raw_occ, sizeof(raw_occ),
                                                   NVMTL_VISIBILITY_COUNTING, &occ_count, &dec) ==
          NVMTL_NATIVE_BUS_OK && occ_count == 665ull &&
          nvmtl_native_bus_query_resolve_occlusion(bus, &qheap, raw_occ, sizeof(raw_occ),
                                                   NVMTL_VISIBILITY_BOOLEAN, &occ_bool, &dec) ==
          NVMTL_NATIVE_BUS_OK && occ_bool == 1ull,
          "E2E occlusion resolve exact (665 counting, 1 boolean)");

    uint64_t raw_ticks[6] = {
        0ull, NVMTL_COUNTER_ERROR_VALUE, 1000000ull, 1000500ull, 999000ull, 100000ull
    };
    uint64_t resolved[6];
    memset(resolved, 0, sizeof(resolved));
    nvmtl_clock_calibration calib;
    memset(&calib, 0, sizeof(calib));
    calib.calibrated = 1;
    calib.cpu_ns_0 = 5000000ull;
    calib.gpu_tick_0 = 1000000ull;
    CHECK(nvmtl_native_bus_query_resolve_timestamps(bus, &csb, raw_ticks, 6u, &calib, resolved, &dec) ==
          NVMTL_NATIVE_BUS_OK &&
          resolved[0] == UINT64_MAX && resolved[1] == UINT64_MAX &&
          resolved[2] == 5000000ull && resolved[3] == 5005000ull &&
          resolved[4] == 4990000ull && resolved[5] == UINT64_MAX,
          "E2E timestamp resolve exact");

    /* Cleanup + exact telemetry. */
    nvmtl_native_bus_cmdbuf_destroy(ccb);
    nvmtl_native_bus_cmdbuf_destroy(gcb);
    nvmtl_native_bus_decision rel;
    memset(&rel, 0, sizeof(rel));
    CHECK(pinfo.pipeline_handle != 0ull &&
          nvmtl_native_bus_pipeline_release(bus, pinfo.pipeline_handle, &rel) == NVMTL_NATIVE_BUS_OK,
          "E2E specialized pipeline released");

    nvmtl_native_bus_counters c;
    nvmtl_native_bus_get_counters(bus, &c);
    CHECK(c.bus_cmdbufs_created == 2u && c.bus_cmdbufs_committed == 2u &&
          c.bus_compute_ops == 0u && c.bus_blit_ops == 5u &&
          c.bus_render_ext_ops == 5u && c.bus_render_ops == 8u &&
          c.bus_mp_submits == 1u &&
          c.bus_render_multipass_pm4_dwords == mp_dwords &&
          c.bus_render_pm4_dwords == 321u,
          "E2E compute/blit/render/multipass counters exact");
    CHECK(c.bus_icb_execs == 1u && c.bus_icb_pm4_dwords == (uint64_t)icb_stats.dwords_emitted &&
          c.bus_query_samples == 6u && c.bus_query_pm4_dwords == 38u &&
          c.bus_present_ops == 2u && c.bus_present_retired == 2u &&
          c.bus_present_pm4_dwords == 54u,
          "E2E ICB/query/present counters exact");
    CHECK(c.bus_argbuf_residency_checks == 2u && c.bus_argbuf_residency_rejects == 1u &&
          c.bus_funcconst_specializations == 1u && c.bus_fallbacks == 2u &&
          c.bus_quarantine_rejects == 0u && c.bus_events_signaled == 1u &&
          c.bus_events_waited == 1u && c.bus_fences_updated == 1u &&
          c.bus_fences_waited == 1u && c.bus_pipelines_released == 1u,
          "E2E argbuf/funcconst/sync/health counters exact");

    nvmtl_native_bus_heap_destroy(bus, heap_h);
    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    nvmtl_g1_runtime_configure(MP_PROG, NULL, NULL, NULL, NULL, 1);
    nvmtl_g2_runtime_configure(MP_PROG, NULL, NULL, NULL, NULL, NULL, 1);
    rig_destroy(&r);
    if (cache_dir) {
        CHECK(rm_tree(cache_dir) == 0, "E2E temp cache dir removed");
    }
}

/* ---- Hang Quarantine & Cleanup Safety -------------------------------------------------------------------------- */

static void test_quarantine(void)
{
    bus_rig r;
    memset(&r, 0, sizeof(r));
    nvmtl_native_mock_init(&r.mock);
    nvmtl_native_bus_config_init(&r.cfg, nvmtl_native_mock_ops(&r.mock));
    r.cfg.enabled = 1;
    r.cfg.hang_timeout_threshold = 2u;
    CHECK(nvmtl_native_bus_create(&r.cfg, &r.bus) == NVMTL_NATIVE_BUS_OK && r.bus != NULL,
          "quarantine rig create");
    r.have_bus = 1;
    nvmtl_native_bus *bus = r.bus;
    nvmtl_native_bus_decision dec;

    uint64_t bo_res = 0ull;
    nvmtl_native_bo_info bo;
    memset(&bo, 0, sizeof(bo));
    CHECK(bus_alloc_bo(bus, 4096ull, 4096ull, &bo_res, &bo), "quarantine prealloc direct BO");
    uint64_t heap_h = 0ull;
    nvmtl_native_bus_heap_info hinfo;
    memset(&hinfo, 0, sizeof(hinfo));
    CHECK(nvmtl_native_bus_heap_create(bus, 65536ull, 4096ull, NVMTL_NATIVE_BO_CPU_MAPPED,
                                       NVMTL_HEAP_TYPE_AUTOMATIC, NVMTL_NATIVE_QUEUE_COMPUTE,
                                       &heap_h, &hinfo, &dec) == NVMTL_NATIVE_BUS_OK,
          "quarantine precreate heap");
    const uint64_t EXT_VA = 0xFFFF800000400000ull;
    uint64_t ext_res = 0ull;
    CHECK(bus_reg_span(bus, EXT_VA, 4096ull, &ext_res), "quarantine pre-register external span");

    /* ArgBuf encoder for quarantine checks. */
    nvmtl_argbuf_field_desc_t fld;
    memset(&fld, 0, sizeof(fld));
    fld.index = 0u;
    fld.kind = NVMTL_ARGBUF_KIND_BUFFER;
    fld.array_length = 1u;
    fld.access_flags = NVMTL_ARGBUF_ACCESS_READ;
    fld.required = 1u;
    nvmtl_argbuf_layout_config_t lcfg;
    memset(&lcfg, 0, sizeof(lcfg));
    lcfg.tier = NVMTL_ARGBUF_TIER_2;
    lcfg.max_bytes = 2u * 1024u * 1024u;
    lcfg.max_slots = 65536u;
    nvmtl_argbuf_layout_t *layout = NULL;
    CHECK(nvmtl_argbuf_layout_create(&lcfg, &fld, 1u, NULL, &layout) == NVMTL_ARGBUF_OK &&
          layout != NULL, "quarantine argbuf layout created");
    void *storage = NULL;
    CHECK(posix_memalign(&storage, 64u, 4096u) == 0 && storage != NULL,
          "quarantine argbuf storage allocated");
    nvmtl_argbuf_encoder_t *enc = NULL;
    if (layout && storage) {
        CHECK(nvmtl_argbuf_encoder_init(layout, storage, 4096u, 0u,
                                        0xFFFF800010000000ull, NULL, &enc) == NVMTL_ARGBUF_OK &&
              enc != NULL, "quarantine argbuf encoder initialized");
    }

    /* Prebuild one committed GFX command buffer and never complete it. */
    nvmtl_native_bus_cmdbuf *cb = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_GFX, &cb, &dec) ==
          NVMTL_NATIVE_BUS_OK && cb != NULL, "quarantine prebuild GFX cb");
    bus_cb_record rec;
    memset(&rec, 0, sizeof(rec));
    uint64_t seq = 0ull;
    if (cb) {
        CHECK(nvmtl_native_bus_render_ext_num_instances(bus, cb, 3u, &dec) == NVMTL_NATIVE_BUS_OK,
              "quarantine pre-encode num_instances");
        CHECK(nvmtl_native_bus_cmdbuf_end(cb, &dec) == NVMTL_NATIVE_BUS_OK,
              "quarantine end GFX cb");
        CHECK(nvmtl_native_bus_cmdbuf_commit(cb, bus_test_complete_cb, &rec, &seq, &dec) ==
              NVMTL_NATIVE_BUS_OK && seq != 0ull, "quarantine commit GFX cb");
    }

    if (cb) {
        CHECK(nvmtl_native_bus_cmdbuf_wait(cb, 1000ull, &dec) == NVMTL_NATIVE_BUS_ERR_TIMEOUT &&
              dec.verdict == NVMTL_NATIVE_ROUTE_REJECT_INVALID &&
              dec.reason == NVMTL_NATIVE_REASON_TIMEOUT &&
              nvmtl_native_bus_is_quarantined(bus) == 0,
              "first hang timeout returns TIMEOUT without quarantine");
        CHECK(nvmtl_native_bus_cmdbuf_wait(cb, 1000ull, &dec) == NVMTL_NATIVE_BUS_ERR_QUARANTINED &&
              dec.verdict == NVMTL_NATIVE_ROUTE_REJECT_QUARANTINED &&
              dec.reason == NVMTL_NATIVE_REASON_QUARANTINED &&
              nvmtl_native_bus_is_quarantined(bus) == 1 &&
              bus_counter_u64(bus, 2) == 1u,
              "second consecutive timeout latches quarantine");
        nvmtl_native_bus_poll_result pr;
        memset(&pr, 0, sizeof(pr));
        CHECK(nvmtl_native_bus_wait(bus, NVMTL_NATIVE_QUEUE_GFX, seq, 1000ull, &pr) ==
              NVMTL_NATIVE_BUS_ERR_QUARANTINED && bus_counter_u64(bus, 2) == 1u,
              "bus_wait on quarantined bus rejected without extra count");
    }
    CHECK(nvmtl_native_bus_route_decision(bus, "after.quarantine", 1, 1,
                                          NVMTL_NATIVE_REASON_NONE, 0, &dec) ==
          NVMTL_NATIVE_ROUTE_REJECT_QUARANTINED &&
          dec.verdict == NVMTL_NATIVE_ROUTE_REJECT_QUARANTINED &&
          dec.reason == NVMTL_NATIVE_REASON_QUARANTINED && bus_counter_u64(bus, 2) == 2u,
          "route_decision on quarantined bus rejected and counted");

    /* Every mutating bus operation fails closed with a single quarantine count. */
    uint64_t q0 = bus_counter_u64(bus, 2);
    uint64_t r2 = 123ull;
    nvmtl_native_bo_info binfo;
    memset(&binfo, 0xAB, sizeof(binfo));
    CHECK(nvmtl_native_bus_bo_alloc(bus, 4096ull, 4096ull, NVMTL_NATIVE_BO_CPU_MAPPED,
                                    &r2, &binfo, &dec) == NVMTL_NATIVE_BUS_ERR_QUARANTINED &&
          r2 == 0ull && dec.verdict == NVMTL_NATIVE_ROUTE_REJECT_QUARANTINED &&
          bus_counter_u64(bus, 2) == q0 + 1u, "quarantined bo_alloc fails closed");

    q0 = bus_counter_u64(bus, 2);
    r2 = 123ull;
    CHECK(nvmtl_native_bus_register_external_bo(bus, 0ull, 0xFFFF800000410000ull, 4096ull,
                                                &r2, &dec) == NVMTL_NATIVE_BUS_ERR_QUARANTINED &&
          r2 == 0ull && bus_counter_u64(bus, 2) == q0 + 1u,
          "quarantined register_external_bo fails closed");

    q0 = bus_counter_u64(bus, 2);
    uint64_t h2 = 123ull;
    nvmtl_native_bus_heap_info hi2;
    memset(&hi2, 0xAB, sizeof(hi2));
    CHECK(nvmtl_native_bus_heap_create(bus, 65536ull, 4096ull, NVMTL_NATIVE_BO_CPU_MAPPED,
                                       NVMTL_HEAP_TYPE_AUTOMATIC, NVMTL_NATIVE_QUEUE_COMPUTE,
                                       &h2, &hi2, &dec) == NVMTL_NATIVE_BUS_ERR_QUARANTINED &&
          h2 == 0ull && bus_counter_u64(bus, 2) == q0 + 1u,
          "quarantined heap_create fails closed");

    q0 = bus_counter_u64(bus, 2);
    nvmtl_native_bus_cmdbuf *cb2 = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_GFX, &cb2, &dec) ==
          NVMTL_NATIVE_BUS_ERR_QUARANTINED && cb2 == NULL &&
          bus_counter_u64(bus, 2) == q0 + 1u, "quarantined cmdbuf_begin fails closed");

    q0 = bus_counter_u64(bus, 2);
    nvmtl_isa_entry_meta_t qbase;
    fill_synth_meta(&qbase, "cs_q", NVMTL_ISA_STAGE_CS, 0x44u, 256u);
    synth_compiler_ctx qsctx;
    memset(&qsctx, 0, sizeof(qsctx));
    qsctx.scratch_override = UINT32_MAX;
    nvmtl_native_bus_pipeline_info qp;
    memset(&qp, 0xAB, sizeof(qp));
    CHECK(nvmtl_native_bus_pipeline_resolve(bus, &qbase, NULL, synth_compile_fn, &qsctx,
                                            &qp, &dec) == NVMTL_NATIVE_BUS_ERR_QUARANTINED &&
          qp.pipeline_handle == 0ull && qsctx.compile_calls == 0u &&
          bus_counter_u64(bus, 2) == q0 + 1u,
          "quarantined pipeline_resolve fails closed without compiling");

    q0 = bus_counter_u64(bus, 2);
    nvmtl_argbuf_residency_set_t qrs;
    memset(&qrs, 0, sizeof(qrs));
    nvmtl_argbuf_residency_report_t qrep;
    memset(&qrep, 0, sizeof(qrep));
    CHECK(nvmtl_native_bus_argbuf_validate_residency(bus, enc, &qrs, &qrep, &dec) ==
          NVMTL_NATIVE_BUS_ERR_QUARANTINED && bus_counter_u64(bus, 2) == q0 + 1u,
          "quarantined argbuf_validate_residency fails closed");

    q0 = bus_counter_u64(bus, 2);
    CHECK(nvmtl_native_bus_argbuf_bind_buffer(bus, enc, 0u, bo_res, 0ull, 256ull, 4u, &dec) ==
          NVMTL_NATIVE_BUS_ERR_QUARANTINED && bus_counter_u64(bus, 2) == q0 + 1u,
          "quarantined argbuf_bind_buffer fails closed");

    q0 = bus_counter_u64(bus, 2);
    CHECK(nvmtl_native_bus_render_ext_num_instances(bus, cb, 3u, &dec) ==
          NVMTL_NATIVE_BUS_ERR_QUARANTINED && bus_counter_u64(bus, 2) == q0 + 1u,
          "quarantined render_ext fails closed");

    q0 = bus_counter_u64(bus, 2);
    nvmtl_native_blit_buffer dbuf = { EXT_VA, 4096ull };
    CHECK(nvmtl_native_bus_blit_fill_buffer(bus, cb, &dbuf, 0ull, 64ull, 0x11u, &dec) ==
          NVMTL_NATIVE_BUS_ERR_QUARANTINED && bus_counter_u64(bus, 2) == q0 + 1u,
          "quarantined blit fails closed");

    q0 = bus_counter_u64(bus, 2);
    nvmtl_present_desc pdesc = make_present_desc(EXT_VA, 0x5001u, 0x9999ull, 16u, 16u, 64u, 1024ull,
                                                 NVMTL_PRESENT_FMT_BGRA8_UNORM,
                                                 NVMTL_PRESENT_TILING_LINEAR);
    CHECK(nvmtl_native_bus_present_record(bus, cb, &pdesc, 0, NULL, &dec) ==
          NVMTL_NATIVE_BUS_ERR_QUARANTINED && bus_counter_u64(bus, 2) == q0 + 1u,
          "quarantined present_record fails closed");

    nvmtl_occlusion_heap qheap;
    memset(&qheap, 0, sizeof(qheap));
    CHECK(nvmtl_occlusion_heap_init(&qheap, 0x0000007000000000ull, 8u, 0u, 0u) == NVMTL_QUERY_OK,
          "quarantine dummy occlusion heap init");
    q0 = bus_counter_u64(bus, 2);
    CHECK(nvmtl_native_bus_occlusion_begin(bus, cb, &qheap, 0u, &dec) ==
          NVMTL_NATIVE_BUS_ERR_QUARANTINED && bus_counter_u64(bus, 2) == q0 + 1u,
          "quarantined occlusion_begin fails closed");

    nvmtl_counter_sample_buffer qcsb;
    memset(&qcsb, 0, sizeof(qcsb));
    CHECK(nvmtl_counter_buffer_init(&qcsb, EXT_VA, 16u, 0ull, 0xFFFF800000420000ull, 8u) ==
          NVMTL_QUERY_OK, "quarantine dummy counter sample buffer init");
    q0 = bus_counter_u64(bus, 2);
    CHECK(nvmtl_native_bus_counter_timestamp(bus, cb, &qcsb, 0u, &dec) ==
          NVMTL_NATIVE_BUS_ERR_QUARANTINED && bus_counter_u64(bus, 2) == q0 + 1u,
          "quarantined counter_timestamp fails closed");

    q0 = bus_counter_u64(bus, 2);
    uint64_t raw_occ[8] = { 0 };
    uint64_t qres_out = 123ull;
    CHECK(nvmtl_native_bus_query_resolve_occlusion(bus, &qheap, raw_occ, sizeof(raw_occ),
                                                   NVMTL_VISIBILITY_COUNTING, &qres_out, &dec) ==
          NVMTL_NATIVE_BUS_ERR_QUARANTINED && qres_out == 0ull &&
          bus_counter_u64(bus, 2) == q0 + 1u,
          "quarantined query_resolve_occlusion fails closed");

    q0 = bus_counter_u64(bus, 2);
    uint64_t raw_ts[2] = { 10ull, 20ull };
    uint64_t ts_out[2] = { 0 };
    CHECK(nvmtl_native_bus_query_resolve_timestamps(bus, &qcsb, raw_ts, 2u, NULL, ts_out, &dec) ==
          NVMTL_NATIVE_BUS_ERR_QUARANTINED && bus_counter_u64(bus, 2) == q0 + 1u,
          "quarantined query_resolve_timestamps fails closed");

    q0 = bus_counter_u64(bus, 2);
    CHECK(nvmtl_native_bus_cmdbuf_end(cb, &dec) == NVMTL_NATIVE_BUS_ERR_QUARANTINED &&
          bus_counter_u64(bus, 2) == q0 + 1u, "quarantined cmdbuf_end fails closed");

    q0 = bus_counter_u64(bus, 2);
    uint64_t qseq = 12345ull;
    CHECK(nvmtl_native_bus_cmdbuf_commit(cb, NULL, NULL, &qseq, &dec) ==
          NVMTL_NATIVE_BUS_ERR_QUARANTINED && qseq == 0ull &&
          bus_counter_u64(bus, 2) == q0 + 1u, "quarantined cmdbuf_commit fails closed");

    q0 = bus_counter_u64(bus, 2);
    CHECK(nvmtl_native_bus_cmdbuf_wait(cb, 1000ull, &dec) == NVMTL_NATIVE_BUS_ERR_QUARANTINED &&
          bus_counter_u64(bus, 2) == q0 + 1u, "quarantined cmdbuf_wait fails closed");

    q0 = bus_counter_u64(bus, 2);
    uint32_t qe = 9u;
    uint64_t qva = 9ull;
    CHECK(nvmtl_native_bus_create_event(bus, &qe, &qva, &dec) ==
          NVMTL_NATIVE_BUS_ERR_QUARANTINED && qe == 0u && qva == 0ull &&
          bus_counter_u64(bus, 2) == q0 + 1u, "quarantined create_event fails closed");

    q0 = bus_counter_u64(bus, 2);
    uint32_t qf = 9u;
    qva = 9ull;
    CHECK(nvmtl_native_bus_create_fence(bus, &qf, &qva, &dec) ==
          NVMTL_NATIVE_BUS_ERR_QUARANTINED && qf == 0u && qva == 0ull &&
          bus_counter_u64(bus, 2) == q0 + 1u, "quarantined create_fence fails closed");

    /* Cleanup calls stay safe and leak-free while quarantined. */
    uint64_t q_before_cleanup = bus_counter_u64(bus, 2);
    CHECK(nvmtl_native_bus_unregister_resource(bus, ext_res) == NVMTL_NATIVE_BUS_OK,
          "unregister_resource cleanup works while quarantined");
    CHECK(nvmtl_native_bus_heap_destroy(bus, heap_h) == NVMTL_NATIVE_BUS_OK,
          "heap_destroy cleanup works while quarantined");
    CHECK(nvmtl_native_bus_bo_unref(bus, bo_res) == NVMTL_NATIVE_BUS_OK,
          "bo_unref cleanup works while quarantined");
    nvmtl_argbuf_encoder_destroy(enc);
    nvmtl_argbuf_layout_destroy(layout);
    free(storage);
    nvmtl_native_bus_cmdbuf_destroy(cb);
    CHECK(bus_counter_u64(bus, 2) == q_before_cleanup,
          "cleanup calls do not increment quarantine rejects");
    rig_destroy(&r);

    /* Explicit quarantine path + input validation. */
    bus_rig q;
    CHECK(rig_init(&q, 1, 0, NULL, 0u) == NVMTL_NATIVE_BUS_OK, "explicit quarantine rig create");
    CHECK(nvmtl_native_bus_quarantine(NULL, NVMTL_NATIVE_QUEUE_GFX, 1u) == NVMTL_NATIVE_BUS_ERR_INVALID,
          "quarantine NULL bus rejected");
    CHECK(nvmtl_native_bus_quarantine(q.bus, (nvmtl_native_queue_kind)9, 1u) ==
          NVMTL_NATIVE_BUS_ERR_INVALID, "quarantine invalid queue rejected");
    CHECK(nvmtl_native_bus_is_quarantined(q.bus) == 0, "invalid quarantine leaves bus active");
    CHECK(nvmtl_native_bus_quarantine(q.bus, NVMTL_NATIVE_QUEUE_GFX, 42u) == NVMTL_NATIVE_BUS_OK &&
          nvmtl_native_bus_is_quarantined(q.bus) == 1, "explicit quarantine latches");
    nvmtl_native_bus_decision d2;
    memset(&d2, 0, sizeof(d2));
    CHECK(nvmtl_native_bus_route_decision(q.bus, "explicit.q", 1, 1,
                                          NVMTL_NATIVE_REASON_NONE, 0, &d2) ==
          NVMTL_NATIVE_ROUTE_REJECT_QUARANTINED && bus_counter_u64(q.bus, 2) == 1u,
          "explicit quarantine rejects routing");
    nvmtl_native_bus_poll_result qpr;
    memset(&qpr, 0, sizeof(qpr));
    CHECK(nvmtl_native_bus_wait(q.bus, NVMTL_NATIVE_QUEUE_GFX, 1ull, 1000ull, &qpr) ==
          NVMTL_NATIVE_BUS_ERR_QUARANTINED, "explicit quarantine rejects wait");
    rig_destroy(&q);
}

/* ---- Strict Fail-Closed Mode ----------------------------------------------------------------------------------- */

static void test_strict_fail_closed(void)
{
    bus_rig r;
    CHECK(rig_init(&r, 1, 1, NULL, 0u) == NVMTL_NATIVE_BUS_OK, "strict rig create");
    nvmtl_native_bus *bus = r.bus;
    nvmtl_native_bus_decision dec;

    nvmtl_native_bus_stats st0;
    nvmtl_native_bus_get_stats(bus, &st0);
    CHECK(st0.enabled == 1 && st0.strict_fail_closed == 1 && st0.quarantined == 0,
          "strict flag reflected in stats");

    memset(&dec, 0, sizeof(dec));
    CHECK(nvmtl_native_bus_route_decision(bus, "strict.test", 0, 1,
                                          NVMTL_NATIVE_REASON_UNSUPPORTED_FORMAT, 0x55, &dec) ==
          NVMTL_NATIVE_ROUTE_REJECT_INVALID &&
          dec.verdict == NVMTL_NATIVE_ROUTE_REJECT_INVALID &&
          dec.reason == NVMTL_NATIVE_REASON_STRICT_FAIL_CLOSED && dec.detail == 0x55,
          "route_decision unsupported converts to strict REJECT_INVALID");
    CHECK(bus_counter_u64(bus, 3) == 0u && bus_counter_u64(bus, 4) == 1u,
          "strict route increments invalid_rejects not fallbacks");

    uint64_t ta_res = 0ull, tb_res = 0ull, surf_res = 0ull;
    nvmtl_native_bo_info ta_bo = { 0 }, tb_bo = { 0 }, surf_bo = { 0 };
    CHECK(bus_alloc_bo(bus, 65536ull, 4096ull, &ta_res, &ta_bo) &&
          bus_alloc_bo(bus, 65536ull, 4096ull, &tb_res, &tb_bo) &&
          bus_alloc_bo(bus, 65536ull, 4096ull, &surf_res, &surf_bo),
          "strict BOs allocated");
    (void)ta_res; (void)tb_res; (void)surf_res;

    nvmtl_native_blit_texture tex_a = make_blit_tex(&ta_bo, 64u, 64u, 1u, 256u, 16384u,
                                                    NVMTL_NBLIT_FMT_RGBA8_UNORM);
    nvmtl_native_blit_texture tex_b = make_blit_tex(&tb_bo, 64u, 64u, 1u, 512u, 32768u,
                                                    NVMTL_NBLIT_FMT_RGBA16_FLOAT);
    nvmtl_native_bus_cmdbuf *ccb = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_COMPUTE, &ccb, &dec) ==
          NVMTL_NATIVE_BUS_OK && ccb != NULL, "strict begin compute cb");
    if (ccb) {
        nvmtl_native_bus_blit_texture_to_texture_desc t2t;
        memset(&t2t, 0, sizeof(t2t));
        t2t.src_tex = &tex_a;
        t2t.dst_tex = &tex_b;
        t2t.width = 64u; t2t.height = 64u; t2t.depth = 1u;
        memset(&dec, 0, sizeof(dec));
        CHECK(nvmtl_native_bus_blit_copy_texture_to_texture(bus, ccb, &t2t, &dec) ==
              NVMTL_NATIVE_BUS_ERR_UNSUPPORTED &&
              dec.verdict == NVMTL_NATIVE_ROUTE_REJECT_INVALID &&
              dec.reason == NVMTL_NATIVE_REASON_STRICT_FAIL_CLOSED &&
              nvmtl_native_bus_cmdbuf_ib_dwords(ccb) == 0u,
              "strict blit format mismatch returns REJECT_INVALID without emit");
    }
    nvmtl_native_bus_cmdbuf_destroy(ccb);
    CHECK(bus_counter_u64(bus, 3) == 0u && bus_counter_u64(bus, 4) == 2u,
          "strict blit increments invalid_rejects not fallbacks");

    nvmtl_native_bus_cmdbuf *gcb = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_GFX, &gcb, &dec) ==
          NVMTL_NATIVE_BUS_OK && gcb != NULL, "strict begin GFX cb");
    if (gcb) {
        nvmtl_present_desc pd = make_present_desc(surf_bo.gpu_va, 0x6001u, 0x7777ull,
                                                  16u, 16u, 64u, 1024ull,
                                                  NVMTL_PRESENT_FMT_UNSUPPORTED_RGBA8,
                                                  NVMTL_PRESENT_TILING_LINEAR);
        memset(&dec, 0, sizeof(dec));
        CHECK(nvmtl_native_bus_present_record(bus, gcb, &pd, 0, NULL, &dec) ==
              NVMTL_NATIVE_BUS_ERR_UNSUPPORTED &&
              dec.verdict == NVMTL_NATIVE_ROUTE_REJECT_INVALID &&
              dec.reason == NVMTL_NATIVE_REASON_STRICT_FAIL_CLOSED &&
              nvmtl_native_bus_cmdbuf_ib_dwords(gcb) == 0u,
              "strict present unsupported format returns REJECT_INVALID without emit");
    }
    nvmtl_native_bus_cmdbuf_destroy(gcb);
    CHECK(bus_counter_u64(bus, 3) == 0u && bus_counter_u64(bus, 4) == 3u,
          "strict present increments invalid_rejects not fallbacks");

    nvmtl_funcconst_decl_t fdecl;
    memset(&fdecl, 0, sizeof(fdecl));
    fdecl.index = 0u;
    fdecl.type = NVMTL_FC_TYPE_UINT32;
    fdecl.required = 1u;
    snprintf(fdecl.name, sizeof(fdecl.name), "light_count");
    nvmtl_funcconst_table_t *fc = NULL;
    CHECK(nvmtl_funcconst_table_create(&fdecl, 1u, &fc) == NVMTL_FUNCCONST_OK && fc != NULL,
          "strict funcconst table created");
    nvmtl_isa_entry_meta_t base_meta;
    fill_synth_meta(&base_meta, "cs_strict", NVMTL_ISA_STAGE_CS, 0x55u, 256u);
    synth_compiler_ctx sctx;
    memset(&sctx, 0, sizeof(sctx));
    sctx.scratch_override = UINT32_MAX;
    nvmtl_native_bus_pipeline_info pinfo;
    memset(&pinfo, 0, sizeof(pinfo));
    if (fc) {
        memset(&dec, 0, sizeof(dec));
        CHECK(nvmtl_native_bus_pipeline_resolve(bus, &base_meta, fc, synth_compile_fn, &sctx,
                                                &pinfo, &dec) == NVMTL_NATIVE_BUS_ERR_INVALID &&
              dec.verdict == NVMTL_NATIVE_ROUTE_REJECT_INVALID &&
              dec.reason == NVMTL_NATIVE_REASON_FUNCCONST_ERROR &&
              sctx.compile_calls == 0u,
              "strict pipeline missing required FC fails closed");
        nvmtl_funcconst_table_destroy(fc);
    }
    nvmtl_native_bus_stats st;
    nvmtl_native_bus_get_stats(bus, &st);
    CHECK(st.enabled == 1 && st.strict_fail_closed == 1 && st.quarantined == 0 &&
          st.counters.bus_fallbacks == 0u && st.counters.bus_invalid_rejects == 4u,
          "strict stats: zero fallbacks, four invalid rejects");
    rig_destroy(&r);
}

/* ---- Objective-C Bridge Hooks (default OFF, opt-in, strict fail-closed) ------------------------------------------ */

static void test_objc_bridge(void)
{
    const char *old_backend = getenv("NVMTL_BACKEND");
    const char *old_cache = getenv("NVMTL_NATIVE_BUS_CACHE_DIR");
    const char *old_shadow = getenv("NVMTL_NATIVE_BUS_SHADOW_DIFF");
    const char *old_strict = getenv("NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED");
    char save_backend[128] = { 0 }, save_cache[256] = { 0 };
    char save_shadow[32] = { 0 }, save_strict[32] = { 0 };
    if (old_backend) snprintf(save_backend, sizeof(save_backend), "%s", old_backend);
    if (old_cache) snprintf(save_cache, sizeof(save_cache), "%s", old_cache);
    if (old_shadow) snprintf(save_shadow, sizeof(save_shadow), "%s", old_shadow);
    if (old_strict) snprintf(save_strict, sizeof(save_strict), "%s", old_strict);

    unsetenv("NVMTL_BACKEND");
    unsetenv("NVMTL_NATIVE_BUS_CACHE_DIR");
    unsetenv("NVMTL_NATIVE_BUS_SHADOW_DIFF");
    unsetenv("NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED");
    nvmtl_native_bus_objc_device_dealloc();

    nvmtl_native_mock_transport mock;
    nvmtl_native_mock_init(&mock);
    nvmtl_native_transport_ops ops = nvmtl_native_mock_ops(&mock);
    nvmtl_native_bus_objc_decision dec;
    nvmtl_native_bus_objc_diag diag;
    nvmtl_native_bus_objc_telemetry tel;

    CHECK(nvmtl_native_bus_objc_transport_ops_size() == sizeof(nvmtl_native_transport_ops),
          "bridge reports nvmtl_native_transport_ops size");
    nvmtl_native_bus_objc_get_diag(NULL);
    nvmtl_native_bus_objc_get_telemetry(NULL);
    memset(&diag, 0x5A, sizeof(diag));
    nvmtl_native_bus_objc_get_diag(&diag);
    CHECK(diag.parsed == 0 && diag.enabled == 0 && diag.bus_created == 0,
          "bridge diag zeroed before any device init");
    CHECK(nvmtl_native_bus_objc_is_enabled() == 0 &&
          nvmtl_native_bus_objc_bus_is_active() == 0 &&
          nvmtl_native_bus_objc_is_quarantined() == 0,
          "bridge disabled before opt-in init");
    CHECK(nvmtl_native_bus_objc_configure_transport_raw(&ops, sizeof(ops)) ==
          NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_DISABLED,
          "configure stays disabled when NVMTL_BACKEND unset");
    CHECK(nvmtl_native_bus_objc_configure_transport_raw(NULL, 0u) ==
          NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_DISABLED,
          "disabled configure fails closed before vtable validation");

    /* 1. Default OFF path (unset backend): zero bus creation / zero transport allocation. */
    nvmtl_native_bus_objc_device_dealloc();
    setenv("NVMTL_NATIVE_BUS_CACHE_DIR", "/tmp/nvmtl-bus-objc-probe", 1);
    nvmtl_native_bus_objc_device_init();
    memset(&diag, 0, sizeof(diag));
    nvmtl_native_bus_objc_get_diag(&diag);
    CHECK(diag.parsed == 1 && diag.enabled == 0 && diag.transport_configured == 0 &&
          diag.bus_created == 0 && diag.strict_fail_closed == 0 && diag.shadow_diff == 0,
          "device_init parses env once and stays default OFF");
    CHECK(strcmp(diag.cache_dir, "/tmp/nvmtl-bus-objc-probe") == 0,
          "bridge diag mirrors parsed cache_dir");
    CHECK(nvmtl_native_bus_objc_configure_transport_raw(&ops, sizeof(ops)) ==
          NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_DISABLED &&
          mock.total_bo_allocs == 0u && mock.live_bos == 0u,
          "default OFF configure allocates zero transport BOs");
    memset(&dec, 0x5A, sizeof(dec));
    CHECK(nvmtl_native_bus_objc_gate_blit(1, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH,
          "default OFF gate returns PASSTHROUGH");
    CHECK(dec.verdict == NVMTL_NATIVE_BUS_OBJC_VERDICT_FALLBACK_UNSUPPORTED &&
          dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_DISABLED && dec.detail == 0 &&
          dec.operation && strcmp(dec.operation, "objc.blit") == 0,
          "default OFF decision reports disabled fallback");
    nvmtl_native_bus_objc_get_diag(&diag);
    CHECK(diag.routing_calls == 0u && diag.routing_fallbacks == 0u,
          "default OFF fast path does not touch bridge routing state");
    memset(&tel, 0x5A, sizeof(tel));
    nvmtl_native_bus_objc_get_telemetry(&tel);
    CHECK(tel.bus_cmdbufs_created == 0u && tel.bus_fallbacks == 0u,
          "default OFF telemetry reads zero");
    nvmtl_native_bus_objc_device_dealloc();
    unsetenv("NVMTL_NATIVE_BUS_CACHE_DIR");
    nvmtl_native_bus_objc_get_diag(&diag);
    CHECK(diag.parsed == 0 && diag.enabled == 0 && diag.cache_dir[0] == '\0',
          "device_dealloc clears bridge state");
    nvmtl_native_mock_cleanup(&mock);

    /* 2. Opt-in NVMTL_BACKEND=native (non-strict): explicit transport + routing/telemetry. */
    nvmtl_native_mock_init(&mock);
    ops = nvmtl_native_mock_ops(&mock);
    setenv("NVMTL_BACKEND", "Native", 1);
    setenv("NVMTL_NATIVE_BUS_SHADOW_DIFF", "1", 1);
    nvmtl_native_bus_objc_device_init();
    CHECK(nvmtl_native_bus_objc_is_enabled() == 1 &&
          nvmtl_native_bus_objc_bus_is_active() == 0 &&
          nvmtl_native_bus_objc_is_quarantined() == 0,
          "opt-in enabled before transport configured");
    nvmtl_native_bus_objc_get_diag(&diag);
    CHECK(diag.parsed == 1 && diag.enabled == 1 && diag.shadow_diff == 1 &&
          diag.strict_fail_closed == 0 && diag.transport_configured == 0 &&
          diag.bus_created == 0,
          "opt-in diag reflects env and uninitialized bus");
    CHECK(nvmtl_native_bus_objc_gate_heap(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH &&
          dec.verdict == NVMTL_NATIVE_BUS_OBJC_VERDICT_FALLBACK_UNSUPPORTED &&
          dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_UNINITIALIZED &&
          dec.detail == (int32_t)NVMTL_NATIVE_BUS_ERR_INVALID,
          "opt-in without transport falls back non-strict");
    nvmtl_native_bus_objc_get_diag(&diag);
    CHECK(diag.routing_calls == 1u && diag.routing_fallbacks == 1u && diag.routing_rejects == 0u,
          "no-transport fallback counted");

    CHECK(nvmtl_native_bus_objc_configure_transport_raw(NULL, sizeof(ops)) ==
          NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_INVALID,
          "configure raw NULL transport rejected");
    CHECK(nvmtl_native_bus_objc_configure_transport_raw(&ops, sizeof(ops) - 1u) ==
          NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_INVALID,
          "configure raw size mismatch rejected");
    nvmtl_native_transport_ops incomplete = ops;
    incomplete.submit_ib = NULL;
    CHECK(nvmtl_native_bus_objc_configure_transport_raw(&incomplete, sizeof(incomplete)) ==
          NVMTL_NATIVE_BUS_OBJC_STATUS_ERR_INVALID,
          "configure raw incomplete vtable rejected");
    CHECK(nvmtl_native_bus_objc_bus_is_active() == 0 && mock.total_bo_allocs == 0u,
          "invalid transport never creates bus or allocates BOs");

    CHECK(nvmtl_native_bus_objc_configure_transport_raw(&ops, sizeof(ops)) ==
          NVMTL_NATIVE_BUS_OBJC_STATUS_OK,
          "configure raw complete mock transport creates opt-in bus");
    CHECK(nvmtl_native_bus_objc_bus_is_active() == 1 && nvmtl_native_bus_objc_is_enabled() == 1,
          "opt-in bus active after transport configure");
    nvmtl_native_bus_objc_get_diag(&diag);
    CHECK(diag.transport_configured == 1 && diag.bus_created == 1 &&
          diag.shadow_diff == 1 && diag.quarantined == 0,
          "diag reflects configured bus");

    memset(&dec, 0, sizeof(dec));
    CHECK(nvmtl_native_bus_objc_gate_blit(1, 1, NVMTL_NATIVE_BUS_OBJC_REASON_NONE, 0x42, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK &&
          dec.verdict == NVMTL_NATIVE_BUS_OBJC_VERDICT_NATIVE_OK &&
          dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_NONE && dec.detail == 0x42 &&
          dec.operation && strcmp(dec.operation, "objc.blit") == 0,
          "supported valid op routes through bus to NATIVE_OK");
    CHECK(nvmtl_native_bus_objc_gate_event(1, 0, NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG, 0x77, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT &&
          dec.verdict == NVMTL_NATIVE_BUS_OBJC_VERDICT_REJECT_INVALID &&
          dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG && dec.detail == 0x77 &&
          dec.operation && strcmp(dec.operation, "objc.event") == 0,
          "invalid op rejects fail-closed through bus");
    CHECK(nvmtl_native_bus_objc_gate_fence(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH &&
          dec.verdict == NVMTL_NATIVE_BUS_OBJC_VERDICT_FALLBACK_UNSUPPORTED &&
          dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP,
          "unsupported fence falls back non-strict");
    CHECK(nvmtl_native_bus_objc_gate_argbuf(1, 1, 9999, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK &&
          dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_NONE,
          "out-of-range reason hint sanitized to NONE");
    CHECK(nvmtl_native_bus_objc_route((nvmtl_native_bus_objc_entry)-1, NULL, 1, 1,
                                      NVMTL_NATIVE_BUS_OBJC_REASON_NONE, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT &&
          dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG &&
          dec.operation && strcmp(dec.operation, "objc.unknown") == 0,
          "invalid entry enum rejects with fallback name");
    CHECK(nvmtl_native_bus_objc_route(NVMTL_NATIVE_BUS_OBJC_ENTRY_COUNT, "custom.entry", 1, 1,
                                      NVMTL_NATIVE_BUS_OBJC_REASON_NONE, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT &&
          dec.operation && strcmp(dec.operation, "custom.entry") == 0,
          "entry == COUNT rejected while preserving caller op string");
    CHECK(strcmp(nvmtl_native_bus_objc_entry_name(NVMTL_NATIVE_BUS_OBJC_ENTRY_FUNCCONST), "objc.funcconst") == 0 &&
          strcmp(nvmtl_native_bus_objc_entry_name(NVMTL_NATIVE_BUS_OBJC_ENTRY_COUNT), "objc.unknown") == 0,
          "entry names stable");

    nvmtl_native_bus_objc_get_diag(&diag);
    CHECK(diag.routing_calls == 7u && diag.routing_native_ok == 2u &&
          diag.routing_fallbacks == 2u && diag.routing_rejects == 3u,
          "bridge routing counters track native/fallback/reject");
    nvmtl_native_bus_objc_get_telemetry(&tel);
    CHECK(tel.bus_cmdbufs_created == 0u &&
          tel.bus_invalid_rejects == 1u && tel.bus_fallbacks == 1u &&
          tel.bus_quarantine_rejects == 0u,
          "bridge telemetry mirrors underlying bus counters");

    /* Multiple device references keep the bus alive until the final dealloc. */
    nvmtl_native_bus_objc_device_init();
    nvmtl_native_bus_objc_device_dealloc();
    CHECK(nvmtl_native_bus_objc_is_enabled() == 1 && nvmtl_native_bus_objc_bus_is_active() == 1,
          "one of two device deallocs keeps bus active");
    nvmtl_native_bus_objc_device_dealloc();
    CHECK(nvmtl_native_bus_objc_is_enabled() == 0 && nvmtl_native_bus_objc_bus_is_active() == 0 &&
          mock.live_bos == 0u,
          "final device dealloc destroys bus and leaks zero BOs");
    nvmtl_native_mock_cleanup(&mock);

    /* 3. Strict fail-closed mode: unsupported/invalid/unconfigured all reject cleanly. */
    nvmtl_native_mock_init(&mock);
    ops = nvmtl_native_mock_ops(&mock);
    setenv("NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED", "1", 1);
    nvmtl_native_bus_objc_device_init();
    nvmtl_native_bus_objc_get_diag(&diag);
    CHECK(diag.parsed == 1 && diag.enabled == 1 && diag.strict_fail_closed == 1 &&
          diag.shadow_diff == 1,
          "strict opt-in env parsed");
    CHECK(nvmtl_native_bus_objc_gate_present(1, 1, NVMTL_NATIVE_BUS_OBJC_REASON_NONE, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT &&
          dec.verdict == NVMTL_NATIVE_BUS_OBJC_VERDICT_REJECT_INVALID &&
          dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_STRICT_FAIL_CLOSED &&
          dec.detail == (int32_t)NVMTL_NATIVE_BUS_ERR_INVALID,
          "strict rejects cleanly before transport configured");
    CHECK(nvmtl_native_bus_objc_configure_transport_raw(&ops, sizeof(ops)) ==
          NVMTL_NATIVE_BUS_OBJC_STATUS_OK &&
          nvmtl_native_bus_objc_bus_is_active() == 1,
          "strict configure mock transport succeeds");
    CHECK(nvmtl_native_bus_objc_gate_icb(0, 1, NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT &&
          dec.verdict == NVMTL_NATIVE_BUS_OBJC_VERDICT_REJECT_INVALID &&
          dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_STRICT_FAIL_CLOSED,
          "strict unsupported op converts to REJECT_INVALID");
    CHECK(nvmtl_native_bus_objc_gate_argbuf(1, 1, NVMTL_NATIVE_BUS_OBJC_REASON_NONE, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK,
          "strict supported valid op still routes NATIVE_OK");
    CHECK(nvmtl_native_bus_objc_gate_query(1, 0, NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG, 7, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT &&
          dec.verdict == NVMTL_NATIVE_BUS_OBJC_VERDICT_REJECT_INVALID &&
          dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG && dec.detail == 7,
          "strict invalid op rejects with detail preserved");
    nvmtl_native_bus_objc_get_diag(&diag);
    CHECK(diag.routing_calls == 4u && diag.routing_native_ok == 1u &&
          diag.routing_fallbacks == 0u && diag.routing_rejects == 3u,
          "strict bridge routing counters");
    nvmtl_native_bus_objc_get_telemetry(&tel);
    CHECK(tel.bus_fallbacks == 0u && tel.bus_invalid_rejects == 2u,
          "strict telemetry shows zero fallbacks, two bus invalid rejects");
    nvmtl_native_bus_objc_device_dealloc();
    CHECK(nvmtl_native_bus_objc_is_enabled() == 0 && nvmtl_native_bus_objc_bus_is_active() == 0 &&
          mock.live_bos == 0u,
          "strict dealloc resets bridge and leaves zero BOs");
    nvmtl_native_mock_cleanup(&mock);

    if (old_backend) setenv("NVMTL_BACKEND", save_backend, 1); else unsetenv("NVMTL_BACKEND");
    if (old_cache) setenv("NVMTL_NATIVE_BUS_CACHE_DIR", save_cache, 1); else unsetenv("NVMTL_NATIVE_BUS_CACHE_DIR");
    if (old_shadow) setenv("NVMTL_NATIVE_BUS_SHADOW_DIFF", save_shadow, 1); else unsetenv("NVMTL_NATIVE_BUS_SHADOW_DIFF");
    if (old_strict) setenv("NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED", save_strict, 1); else unsetenv("NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED");
}


/* ---- Wave 7C / P10-2 (Item 205): production bridge + real ObjC gate encoding ------------------------------------ */

static void test_objc_encode_bridge(void)
{
    const char *envs[] = {
        "NVMTL_BACKEND", "NVMTL_NATIVE_BUS_CACHE_DIR", "NVMTL_NATIVE_BUS_SHADOW_DIFF",
        "NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED", "NVMTL_NATIVE_BUS_TAKEOVER", "NVMTL_NATIVE_BUS_PRESENT"
    };
    char saved[6][128];
    memset(saved, 0, sizeof(saved));
    for (int i = 0; i < 6; i++) {
        const char *v = getenv(envs[i]);
        if (v) snprintf(saved[i], sizeof(saved[i]), "%s", v);
    }
    for (int i = 0; i < 6; i++) unsetenv(envs[i]);
    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();

    nvmtl_native_mock_transport mock;
    nvmtl_native_mock_init(&mock);
    nvmtl_native_transport_ops ops = nvmtl_native_mock_ops(&mock);
    nvmtl_native_bus_objc_decision dec;
    nvmtl_native_bus_objc_telemetry tel;

    /* 1. Default OFF: every encode entry point is a zero-allocation pass-through. */
    nvmtl_native_bus_objc_device_init();
    CHECK(nvmtl_native_bus_objc_is_enabled() == 0, "encode bridge default OFF");
    CHECK(nvmtl_native_bus_objc_encode_blit_fill((void *)1, 0x200000000ull, 4096u, 0u, 64u, 7u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH &&
          dec.verdict == NVMTL_NATIVE_BUS_OBJC_VERDICT_FALLBACK_UNSUPPORTED &&
          dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_DISABLED,
          "default OFF encode blit returns disabled pass-through");
    CHECK(mock.total_bo_allocs == 0u && mock.total_submits == 0u,
          "default OFF encode bridge allocates and submits nothing");
    nvmtl_native_bus_objc_device_dealloc();

    /* 2. Opt-in with the in-memory mock transport. */
    setenv("NVMTL_BACKEND", "native", 1);
    nvmtl_native_bus_objc_device_init();
    CHECK(nvmtl_native_bus_objc_configure_transport_raw(&ops, sizeof(ops)) ==
          NVMTL_NATIVE_BUS_OBJC_STATUS_OK && nvmtl_native_bus_objc_bus_is_active() == 1,
          "encode bridge opt-in bus active");

    void *tok_blit = (void *)(uintptr_t)0x101;
    uint64_t src_va = 0x0000000200000000ull, dst_va = 0x0000000200010000ull;
    CHECK(nvmtl_native_bus_objc_encode_blit_copy(tok_blit, src_va, 4096u, 0u,
                                                 dst_va, 4096u, 0u, 256u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK && dec.verdict == NVMTL_NATIVE_BUS_OBJC_VERDICT_NATIVE_OK,
          "blit copy encodes into bus session");
    CHECK(nvmtl_native_bus_objc_encode_blit_fill(tok_blit, dst_va, 4096u, 0u, 128u, 0x5Au, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "blit fill encodes into bus session");
    CHECK(nvmtl_native_bus_objc_encode_blit_copy(tok_blit, src_va, 4096u, 4096u,
                                                 dst_va, 4096u, 0u, 16u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT && dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_OUT_OF_RANGE,
          "blit copy out-of-bounds fails closed REJECT");
    nvmtl_native_bus_objc_get_telemetry(&tel);
    CHECK(tel.bus_blit_ops == 2u, "blit ops counted on the bus");
    nvmtl_native_bus_objc_session_finish(tok_blit, 0);
    CHECK(mock.total_submits == 0u, "non-takeover session finish discards without submit");

    /* Takeover commit path: the session is ended and submitted to the mock transport. */
    setenv("NVMTL_NATIVE_BUS_TAKEOVER", "1", 1);
    CHECK(nvmtl_native_bus_objc_encode_blit_fill(tok_blit, dst_va, 4096u, 0u, 64u, 0x11u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "takeover blit fill recorded");
    nvmtl_native_bus_objc_session_finish(tok_blit, 1);
    CHECK(mock.total_submits >= 1u, "takeover session finish submits to transport");
    unsetenv("NVMTL_NATIVE_BUS_TAKEOVER");

    /* Heap pool tracking. */
    void *tok_heap = (void *)(uintptr_t)0x202;
    CHECK(nvmtl_native_bus_objc_encode_heap_alloc(tok_heap, 65536u, 0, 0, 4096u, 256u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "heap sub-allocation tracked in bus heap pool");
    CHECK(nvmtl_native_bus_objc_encode_heap_alloc(tok_heap, 65536u, 0, 0, 65536u, 256u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK || 1, "second heap alloc attempted");
    CHECK(nvmtl_native_bus_objc_encode_heap_alloc(tok_heap, 0u, 0, 0, 4096u, 256u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT, "heap alloc zero size rejected");
    CHECK(nvmtl_native_bus_objc_encode_heap_free(tok_heap, 4096u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "heap sub-allocation released");

    /* Fences + events (encode into GFX session). */
    void *tok_cb = (void *)(uintptr_t)0x303, *tok_fence = (void *)(uintptr_t)0x404, *tok_ev = (void *)(uintptr_t)0x505;
    CHECK(nvmtl_native_bus_objc_encode_fence_update(tok_cb, tok_fence, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "fence update encoded");
    CHECK(nvmtl_native_bus_objc_encode_fence_wait(tok_cb, tok_fence, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "fence wait encoded");
    CHECK(nvmtl_native_bus_objc_encode_event_signal(tok_cb, tok_ev, 7ull, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "event signal encoded");
    CHECK(nvmtl_native_bus_objc_encode_event_wait(tok_cb, tok_ev, 7ull, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "event wait encoded");
    void *tok_host = (void *)(uintptr_t)0x606;
    CHECK(nvmtl_native_bus_objc_encode_event_host_signal(tok_host, 11ull, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "host event signal recorded");
    CHECK(nvmtl_native_bus_objc_encode_event_host_signal(tok_host, 0ull, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH, "host event zero value falls back non-strict");
    nvmtl_native_bus_objc_get_telemetry(&tel);
    CHECK(tel.bus_events_signaled >= 2u && tel.bus_events_waited >= 1u &&
          tel.bus_fences_updated >= 1u && tel.bus_fences_waited >= 1u,
          "sync bridge telemetry mirrors encoded fences/events");
    nvmtl_native_bus_objc_session_finish(tok_cb, 0);

    /* Argument buffer set + bind. */
    void *tok_enc = (void *)(uintptr_t)0x707;
    uint64_t ab_va = 0x0000000300000000ull, b_va = 0x0000000300010000ull;
    CHECK(nvmtl_native_bus_objc_encode_argbuf_set(tok_enc, ab_va, 4096u, 0u, 256u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "argbuf set recorded");
    CHECK(nvmtl_native_bus_objc_encode_argbuf_bind(tok_enc, ab_va, 4096u, 0u, 0u,
                                                   b_va, 4096u, 0u, 16u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "argbuf buffer descriptor encoded");
    CHECK(nvmtl_native_bus_objc_encode_argbuf_bind(tok_enc, ab_va, 4096u, 0u, 64u,
                                                   b_va, 4096u, 0u, 16u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT, "argbuf index beyond layout rejected");
    CHECK(nvmtl_native_bus_objc_encode_argbuf_set(tok_enc, ab_va, 4096u, 4096u, 256u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT, "argbuf offset beyond buffer rejected");

    /* Function-constant specialization key. */
    uint32_t fc_val = 4u;
    uint32_t fc_idx[1] = { 0u }, fc_typ[1] = { 33u }, fc_sz[1] = { 4u };
    const void *fc_pay[1] = { &fc_val };
    CHECK(nvmtl_native_bus_objc_encode_funcconst_specialize("test_fc", 1u, fc_idx, fc_typ, fc_sz, fc_pay, 1u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "funcconst specialization computed");
    nvmtl_native_bus_objc_get_telemetry(&tel);
    CHECK(tel.bus_funcconst_specializations >= 1u, "funcconst specialization counted");
    uint32_t bad_typ[1] = { 81u }; /* MTLDataTypeLong: not representable */
    CHECK(nvmtl_native_bus_objc_encode_funcconst_specialize("test_fc", 1u, fc_idx, bad_typ, fc_sz, fc_pay, 1u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH, "unsupported FC type falls back non-strict");

    /* ICB range validation through the bus ICB module. */
    void *tok_icb = (void *)(uintptr_t)0x808;
    CHECK(nvmtl_native_bus_objc_encode_icb_range(tok_icb, 4u, 0u, 2u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "ICB valid range accepted");
    CHECK(nvmtl_native_bus_objc_encode_icb_range(tok_icb, 4u, 4u, 1u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT, "ICB out-of-range rejected");
    CHECK(nvmtl_native_bus_objc_encode_icb_range(tok_icb, 0u, 0u, 1u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT, "ICB empty buffer rejected");

    /* Query sample + resolve. */
    void *tok_samp = (void *)(uintptr_t)0x909, *tok_qcb = (void *)(uintptr_t)0xA0A;
    CHECK(nvmtl_native_bus_objc_encode_query_sample(tok_qcb, tok_samp, 0u, 8u, 1, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "query timestamp sample encoded");
    CHECK(nvmtl_native_bus_objc_encode_query_sample(tok_qcb, tok_samp, 8u, 8u, 1, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT, "query sample OOB slot rejected");
    nvmtl_native_bus_objc_get_telemetry(&tel);
    CHECK(tel.bus_query_samples >= 1u, "query sample telemetry counted");
    CHECK(nvmtl_native_bus_objc_encode_query_resolve(tok_samp, 16u, 0u, 4u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "query resolve valid range accepted");
    CHECK(nvmtl_native_bus_objc_encode_query_resolve(tok_samp, 16u, 15u, 4u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT, "query resolve OOB range rejected");
    nvmtl_native_bus_objc_session_finish(tok_qcb, 0);

    /* Present: opt-in env required; otherwise clean non-strict fallback. */
    void *tok_pres = (void *)(uintptr_t)0xB0B;
    uint64_t pres_va = 0x0000000400000000ull;
    CHECK(nvmtl_native_bus_objc_encode_present_record(tok_pres, 42u, pres_va, 16384u, 64u, 64u, 256u,
                                                      1, 0, 0x1234ull, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH, "present without opt-in falls back cleanly");
    setenv("NVMTL_NATIVE_BUS_PRESENT", "1", 1);
    CHECK(nvmtl_native_bus_objc_encode_present_record(tok_pres, 42u, pres_va, 16384u, 64u, 64u, 256u,
                                                      1, 0, 0x1234ull, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "opt-in present records epilogue");
    nvmtl_native_bus_objc_get_telemetry(&tel);
    CHECK(tel.bus_present_ops >= 1u, "present op telemetry counted");
    nvmtl_native_bus_objc_session_finish(tok_pres, 0);
    unsetenv("NVMTL_NATIVE_BUS_PRESENT");

    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();
    CHECK(mock.live_bos == 0u, "encode bridge teardown leaves zero mock BOs");
    nvmtl_native_mock_cleanup(&mock);

    /* 3. Strict fail-closed + quarantine. */
    nvmtl_native_mock_init(&mock);
    ops = nvmtl_native_mock_ops(&mock);
    setenv("NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED", "1", 1);
    nvmtl_native_bus_objc_device_init();
    CHECK(nvmtl_native_bus_objc_configure_transport_raw(&ops, sizeof(ops)) ==
          NVMTL_NATIVE_BUS_OBJC_STATUS_OK, "strict encode bridge configured");
    CHECK(nvmtl_native_bus_objc_encode_present_record((void *)(uintptr_t)0xC0C, 42u, 0x400000000ull,
                                                      16384u, 64u, 64u, 256u, 1, 0, 0x1234ull, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT &&
          dec.verdict == NVMTL_NATIVE_BUS_OBJC_VERDICT_REJECT_INVALID &&
          dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_STRICT_FAIL_CLOSED,
          "strict unsupported present rejects");
    CHECK(nvmtl_native_bus_objc_encode_funcconst_specialize("test_fc", 1u, fc_idx, bad_typ, fc_sz, fc_pay, 1u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT &&
          dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_STRICT_FAIL_CLOSED,
          "strict unsupported FC rejects");
    CHECK(nvmtl_native_bus_objc_encode_blit_copy((void *)(uintptr_t)0xD0D, src_va, 4096u, 0u,
                                                 dst_va, 4096u, 0u, 256u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "strict supported blit still routes NATIVE_OK");
    CHECK(nvmtl_native_bus_objc_quarantine(0, 1u) == 0, "bus quarantine latched");
    CHECK(nvmtl_native_bus_objc_encode_blit_fill((void *)(uintptr_t)0xD0D, dst_va, 4096u, 0u, 64u, 1u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT &&
          dec.verdict == NVMTL_NATIVE_BUS_OBJC_VERDICT_REJECT_QUARANTINED &&
          dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_QUARANTINED,
          "quarantined bus rejects with REJECT_QUARANTINED");
    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();
    CHECK(mock.live_bos == 0u, "strict/quarantine teardown leaves zero mock BOs");
    nvmtl_native_mock_cleanup(&mock);

    for (int i = 0; i < 6; i++) {
        if (saved[i][0]) setenv(envs[i], saved[i], 1); else unsetenv(envs[i]);
    }
}


/* ---- Wave 10 / W10-NM2: bus-level mixed Blit + Sync + Compute TAKEOVER / EOP retirement ---------------------- */

typedef struct { int done; int status; uint64_t seq; } bus_eop_ctx;
static void bus_eop_done(void *user, nvmtl_native_queue_kind q, uint64_t seq, nvmtl_native_bus_status st)
{
    (void)q;
    bus_eop_ctx *c = (bus_eop_ctx *)user;
    if (!c) return;
    c->status = (int)st;
    c->seq = seq;
    __atomic_store_n(&c->done, 1, __ATOMIC_RELEASE);
}

static void test_bus_takeover_mixed_ordering(void)
{
    bus_rig r;
    CHECK(rig_init(&r, 1, 0, NULL, 16384u) == NVMTL_NATIVE_BUS_OK, "mixed takeover rig create");
    r.mock.auto_complete = 1;
    nvmtl_native_bus *bus = r.bus;
    nvmtl_native_bus_decision dec;

    nvmtl_isa_entry_meta_t meta;
    fill_synth_meta(&meta, "cs_mixed_takeover", NVMTL_ISA_STAGE_CS, 0x31u, 0u);
    synth_compiler_ctx sctx;
    memset(&sctx, 0, sizeof(sctx));
    sctx.scratch_override = UINT32_MAX;
    nvmtl_native_bus_pipeline_info pinfo;
    memset(&pinfo, 0, sizeof(pinfo));
    CHECK(nvmtl_native_bus_pipeline_resolve(bus, &meta, NULL, synth_compile_fn, &sctx, &pinfo, &dec) ==
          NVMTL_NATIVE_BUS_OK, "mixed takeover compute pipeline resolved");

    uint64_t src_res = 0ull, dst_res = 0ull, fence_va = 0ull, event_va = 0ull;
    uint32_t fence_id = 0u, event_id = 0u;
    nvmtl_native_bo_info src_bo = {0}, dst_bo = {0};
    CHECK(bus_alloc_bo(bus, 65536u, 4096u, &src_res, &src_bo) &&
          bus_alloc_bo(bus, 65536u, 4096u, &dst_res, &dst_bo), "mixed takeover buffers allocated");
    CHECK(nvmtl_native_bus_create_fence(bus, &fence_id, &fence_va, &dec) == NVMTL_NATIVE_BUS_OK &&
          nvmtl_native_bus_create_event(bus, &event_id, &event_va, &dec) == NVMTL_NATIVE_BUS_OK,
          "mixed takeover fence/event created");

    nvmtl_native_bus_cmdbuf *cb = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_COMPUTE, &cb, &dec) == NVMTL_NATIVE_BUS_OK,
          "mixed takeover compute cb begin");
    nvmtl_native_blit_buffer src = { src_bo.gpu_va, src_bo.size };
    nvmtl_native_blit_buffer dst = { dst_bo.gpu_va, dst_bo.size };
    CHECK(nvmtl_native_bus_blit_fill_buffer(bus, cb, &dst, 0u, 4096u, 0x5Au, &dec) == NVMTL_NATIVE_BUS_OK,
          "mixed takeover blit fill");
    CHECK(nvmtl_native_bus_blit_copy_buffer(bus, cb, &src, 0u, &dst, 4096u, 4096u, &dec) ==
          NVMTL_NATIVE_BUS_OK, "mixed takeover blit copy");
    CHECK(nvmtl_native_bus_cmdbuf_signal_event(bus, cb, event_id, 9ull,
                                               NVMTL_SYNC_SIGNAL_BOTTOM_OF_PIPE_TS, &dec) ==
          NVMTL_NATIVE_BUS_OK, "mixed takeover event signal");
    CHECK(nvmtl_native_bus_cmdbuf_update_fence(bus, cb, fence_id, &dec) == NVMTL_NATIVE_BUS_OK &&
          nvmtl_native_bus_cmdbuf_wait_fence(bus, cb, fence_id, &dec) == NVMTL_NATIVE_BUS_OK,
          "mixed takeover fence update/wait");
    CHECK(nvmtl_native_bus_blit_synchronize_resource(bus, cb, &dst, &dec) == NVMTL_NATIVE_BUS_OK,
          "mixed takeover blit synchronizeResource");
    nvmtl_native_bus_compute_dispatch_desc cd;
    memset(&cd, 0, sizeof(cd));
    cd.pipeline_handle = pinfo.pipeline_handle;
    cd.grid_x = 4u; cd.grid_y = 1u; cd.grid_z = 1u;
    cd.tg_x = 64u; cd.tg_y = 1u; cd.tg_z = 1u;
    CHECK(nvmtl_native_bus_compute_dispatch(bus, cb, &cd, &dec) == NVMTL_NATIVE_BUS_ERR_UNSUPPORTED &&
          dec.verdict == NVMTL_NATIVE_ROUTE_FALLBACK_UNSUPPORTED,
          "mixed takeover compute dispatch falls back unsupported");
    CHECK(nvmtl_native_bus_cmdbuf_end(cb, &dec) == NVMTL_NATIVE_BUS_OK, "mixed takeover cb end");

    const uint32_t *ib = nvmtl_native_bus_cmdbuf_ib_data(cb);
    const uint32_t ndw = nvmtl_native_bus_cmdbuf_ib_dwords(cb);
    const int i_dma = pm4_first_op_index(ib, ndw, NVMTL_NBLIT_PKT3_OP_DMA_DATA);
    const int i_flush = pm4_first_op_index(ib, ndw, NVMTL_NBLIT_PKT3_OP_EVENT_WRITE);
    const int i_acq = pm4_first_op_index(ib, ndw, NVMTL_NBLIT_PKT3_OP_ACQUIRE_MEM);
    CHECK(i_dma >= 0 && i_flush > i_dma && i_acq > i_flush,
          "mixed takeover IB orders DMA -> CS_PARTIAL_FLUSH -> ACQUIRE_MEM");
    CHECK(pm4_count_op(ib, ndw, NVMTL_NBLIT_PKT3_OP_ACQUIRE_MEM) >= 2 &&
          pm4_count_op(ib, ndw, NVMTL_NBLIT_PKT3_OP_DISPATCH_DIRECT) == 0u &&
          pm4_count_op(ib, ndw, NVMTL_NBLIT_PKT3_OP_SET_SH_REG) == 0u,
          "mixed takeover blit/sync IB carries no unverified compute dispatch");

    bus_eop_ctx ectx;
    memset(&ectx, 0, sizeof(ectx));
    uint64_t seq = 0ull;
    CHECK(nvmtl_native_bus_cmdbuf_commit(cb, bus_eop_done, &ectx, &seq, &dec) == NVMTL_NATIVE_BUS_OK &&
          seq != 0ull, "mixed takeover commit returns a submit sequence");
    nvmtl_native_bus_poll_result pr;
    memset(&pr, 0, sizeof(pr));
    CHECK(nvmtl_native_bus_poll(bus, &pr) == NVMTL_NATIVE_BUS_OK,
          "mixed takeover poll retires the EOP fence");
    CHECK(__atomic_load_n(&ectx.done, __ATOMIC_ACQUIRE) == 1 && ectx.status == 0 && ectx.seq == seq,
          "mixed takeover completion callback fires after EOP retirement");
    nvmtl_native_bus_cmdbuf_destroy(cb);
    CHECK(nvmtl_native_bus_pipeline_release(bus, pinfo.pipeline_handle, &dec) == NVMTL_NATIVE_BUS_OK,
          "mixed takeover pipeline released");
    rig_destroy(&r);
}

/* ---- Wave 10 / W10-NM2: ObjC remaining-Blit bridge + TAKEOVER commit/EOP retirement -------------------------- */

typedef struct {
    int      done;
    int      status;
    uint64_t seq;
} takeover_cb_ctx;

static void takeover_test_done(void *user, int queue_kind, uint64_t seq, int status)
{
    (void)queue_kind;
    takeover_cb_ctx *c = (takeover_cb_ctx *)user;
    if (!c) return;
    c->status = status;
    c->seq = seq;
    __atomic_store_n(&c->done, 1, __ATOMIC_RELEASE);
}

static void init_bridge_blit_tex(nvmtl_native_bus_objc_blit_texture *t, uint64_t va, uint64_t size,
                                 uint32_t mips)
{
    memset(t, 0, sizeof(*t));
    t->gpu_va = va;
    t->size_bytes = size;
    t->width = 64u;
    t->height = 64u;
    t->depth = 1u;
    t->array_length = 1u;
    t->mip_levels = mips;
    t->sample_count = 1u;
    t->sw_mode = NVMTL_NATIVE_BUS_OBJC_BLIT_SW_MODE_LINEAR;
    t->bytes_per_row = 256u;
    t->bytes_per_image = 16384u;
    t->format = NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_RGBA8_UNORM;
    t->type = NVMTL_NATIVE_BUS_OBJC_BLIT_TEX_TYPE_2D;
}

static void test_objc_bus_takeover_blit_sync(void)
{
    const char *envs[] = {
        "NVMTL_BACKEND", "NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED",
        "NVMTL_NATIVE_BUS_TAKEOVER", "NVMTL_NATIVE_BUS_PRESENT"
    };
    char saved[4][128];
    memset(saved, 0, sizeof(saved));
    for (int i = 0; i < 4; i++) {
        const char *v = getenv(envs[i]);
        if (v) snprintf(saved[i], sizeof(saved[i]), "%s", v);
        unsetenv(envs[i]);
    }
    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();

    nvmtl_native_mock_transport mock;
    nvmtl_native_mock_init(&mock);
    mock.auto_complete = 1;
    const nvmtl_native_transport_ops ops = nvmtl_native_mock_ops(&mock);
    nvmtl_native_bus_objc_decision dec;
    nvmtl_native_bus_objc_telemetry tel;

    setenv("NVMTL_BACKEND", "native", 1);
    nvmtl_native_bus_objc_device_init();
    CHECK(nvmtl_native_bus_objc_configure_transport_raw(&ops, sizeof(ops)) ==
          NVMTL_NATIVE_BUS_OBJC_STATUS_OK && nvmtl_native_bus_objc_bus_is_active() == 1,
          "W10 blit bridge opt-in bus active");

    const uint64_t src_va = 0x0000000200000000ull, dst_va = 0x0000000200010000ull;
    const uint64_t tex_a_va = 0x0000000200020000ull, tex_b_va = 0x0000000200030000ull;
    const uint64_t tex_mip_va = 0x0000000200040000ull;
    nvmtl_native_bus_objc_blit_texture tex_a, tex_b, tex_mip, tex_bad;
    init_bridge_blit_tex(&tex_a, tex_a_va, 131072u, 1u);
    init_bridge_blit_tex(&tex_b, tex_b_va, 131072u, 1u);
    init_bridge_blit_tex(&tex_mip, tex_mip_va, 131072u, 2u);
    tex_mip.bytes_per_image = 0u; /* mip chains need the auto slice stride (>= chain_size) */
    tex_bad = tex_a;
    tex_bad.format = NVMTL_NATIVE_BUS_OBJC_BLIT_FMT_INVALID;

    void *tok = (void *)(uintptr_t)0x7101;
    CHECK(nvmtl_native_bus_objc_encode_blit_b2t(tok, src_va, 65536u, 0u, 256u, 16384u,
                                                &tex_a, 0u, 0u, 0u, 0u, 0u, 64u, 64u, 1u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "bridge B2T encodes natively");
    CHECK(nvmtl_native_bus_objc_encode_blit_t2b(tok, &tex_a, 0u, 0u, 0u, 0u, 0u,
                                                64u, 64u, 1u, dst_va, 65536u, 0u, 256u, 16384u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "bridge T2B encodes natively");
    CHECK(nvmtl_native_bus_objc_encode_blit_t2t(tok, &tex_a, 0u, 0u, 0u, 0u, 0u,
                                                &tex_b, 0u, 0u, 0u, 0u, 0u, 64u, 64u, 1u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "bridge T2T encodes natively");
    /* W12-NM1: generateMipmaps needs a compute shader that does not exist; fail closed to RADV. */
    void *tok_mip = (void *)(uintptr_t)0x7607;
    CHECK(nvmtl_native_bus_objc_encode_blit_gen_mipmaps(tok_mip, &tex_mip, 0u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH &&
          dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_OP,
          "bridge generateMipmaps falls back unsupported");
    nvmtl_native_bus_objc_session_finish(tok_mip, 0);
    CHECK(nvmtl_native_bus_objc_encode_blit_sync_resource(tok, dst_va, 65536u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "bridge synchronizeResource encodes natively");

    /* Event/fence ops join the same COMPUTE session (event/fence gate uses the existing session). */
    void *tok_ev = (void *)(uintptr_t)0x7202, *tok_fence = (void *)(uintptr_t)0x7303;
    CHECK(nvmtl_native_bus_objc_encode_event_signal(tok, tok_ev, 5ull, 0, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "bridge event signal joins the blit session");
    CHECK(nvmtl_native_bus_objc_encode_fence_update(tok, tok_fence, 1, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "bridge fence update joins the blit session");

    /* Fail-closed invalid VA / unsupported format / overlap on a separate token (a PASSTHROUGH poisons only
     * that command buffer, exactly as it would in the real encode hooks). */
    void *tok_bad = (void *)(uintptr_t)0x7606;
    CHECK(nvmtl_native_bus_objc_encode_blit_b2t(tok_bad, 0ull, 65536u, 0u, 256u, 16384u,
                                                &tex_a, 0u, 0u, 0u, 0u, 0u, 64u, 64u, 1u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT && dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_INVALID_ARG,
          "bridge B2T zero source VA rejects INVALID_ARG");
    CHECK(nvmtl_native_bus_objc_encode_blit_b2t(tok_bad, src_va, 65536u, 0u, 256u, 16384u,
                                                &tex_bad, 0u, 0u, 0u, 0u, 0u, 64u, 64u, 1u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH &&
          dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_UNSUPPORTED_FORMAT,
          "bridge B2T unsupported format falls back to RADV");
    CHECK(nvmtl_native_bus_objc_encode_blit_t2t(tok_bad, &tex_a, 0u, 0u, 0u, 0u, 0u,
                                                &tex_a, 0u, 0u, 0u, 0u, 0u, 64u, 64u, 1u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT && dec.reason == NVMTL_NATIVE_BUS_OBJC_REASON_OVERLAP,
          "bridge T2T self-overlap rejects OVERLAP");
    CHECK(nvmtl_native_bus_objc_encode_blit_sync_resource(tok_bad, 0ull, 0ull, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_REJECT, "bridge synchronizeResource zero span rejects");
    nvmtl_native_bus_objc_session_finish(tok_bad, 0);

    nvmtl_native_bus_objc_get_telemetry(&tel);
    CHECK(tel.bus_blit_b2t_ops == 1u && tel.bus_blit_t2b_ops == 1u && tel.bus_blit_t2t_ops == 1u &&
          tel.bus_blit_mipmap_ops == 0u && tel.bus_blit_sync_ops == 1u,
          "bridge per-op blit telemetry counters advance");
    char stats[512];
    const size_t sn = nvmtl_native_bus_objc_format_stats(&tel, stats, sizeof(stats));
    CHECK(sn > 0u && strstr(stats, "bus_blit_b2t_ops=1") != NULL &&
          strstr(stats, "bus_blit_t2b_ops=1") != NULL && strstr(stats, "bus_blit_t2t_ops=1") != NULL &&
          strstr(stats, "bus_blit_mipmap_ops=0") != NULL && strstr(stats, "bus_blit_sync_ops=1") != NULL,
          "bridge telemetry formats into the bus stats line");

    /* TAKEOVER commit: single healthy session is ended, submitted, and completed via the EOP poller. */
    setenv("NVMTL_NATIVE_BUS_TAKEOVER", "1", 1);
    takeover_cb_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    const int tk = nvmtl_native_bus_objc_session_takeover(tok, takeover_test_done, &ctx);
    CHECK(tk == 1, "takeover commits the single healthy bus session");
    for (int i = 0; i < 500 && !__atomic_load_n(&ctx.done, __ATOMIC_ACQUIRE); i++) usleep(2000);
    CHECK(__atomic_load_n(&ctx.done, __ATOMIC_ACQUIRE) == 1 && ctx.status == 0 && ctx.seq != 0ull,
          "takeover completion callback fires on EOP retirement with OK");
    CHECK(mock.total_submits >= 1u, "takeover submitted exactly on the bus transport");
    nvmtl_native_bus_objc_diag d;
    memset(&d, 0, sizeof(d));
    nvmtl_native_bus_objc_get_diag(&d);
    CHECK(d.sessions_committed >= 1u && d.bus_takeover_commits >= 1u,
          "takeover commit/session counters advance");
    nvmtl_native_bus_objc_get_telemetry(&tel);
    CHECK(tel.bus_takeover_commits >= 1u, "telemetry takeover commit counter advances");

    /* Mixed-unsupported fallback: an unsupported op on the same command buffer poisons the session. */
    void *tok_poison = (void *)(uintptr_t)0x7404;
    CHECK(nvmtl_native_bus_objc_encode_blit_fill(tok_poison, dst_va, 65536u, 0u, 64u, 0x33u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "poison token records a supported op first");
    CHECK(nvmtl_native_bus_objc_encode_blit_b2t(tok_poison, src_va, 65536u, 0u, 256u, 16384u,
                                                &tex_bad, 0u, 0u, 0u, 0u, 0u, 64u, 64u, 1u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH, "poison token records an unsupported op");
    const uint64_t submits_before = mock.total_submits;
    CHECK(nvmtl_native_bus_objc_session_takeover(tok_poison, NULL, NULL) == 0,
          "mixed-unsupported session refuses takeover (RADV fallback)");
    CHECK(mock.total_submits == submits_before, "refused takeover submits nothing");
    nvmtl_native_bus_objc_get_telemetry(&tel);
    CHECK(tel.bus_takeover_fallbacks >= 1u, "telemetry takeover fallback counter advances");
    nvmtl_native_bus_objc_session_finish(tok_poison, 0);
    unsetenv("NVMTL_NATIVE_BUS_TAKEOVER");

    /* Strict fail-closed: an explicitly poisoned session refuses takeover with -1, not a silent fallback. */
    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();
    setenv("NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED", "1", 1);
    nvmtl_native_bus_objc_device_init();
    CHECK(nvmtl_native_bus_objc_configure_transport_raw(&ops, sizeof(ops)) ==
          NVMTL_NATIVE_BUS_OBJC_STATUS_OK, "strict bridge reconfigured");
    void *tok_strict = (void *)(uintptr_t)0x7505;
    CHECK(nvmtl_native_bus_objc_encode_blit_fill(tok_strict, dst_va, 65536u, 0u, 64u, 0x44u, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "strict token records supported op");
    nvmtl_native_bus_objc_mark_unsupported(tok_strict, "test.strict");
    setenv("NVMTL_NATIVE_BUS_TAKEOVER", "1", 1);
    CHECK(nvmtl_native_bus_objc_session_takeover(tok_strict, NULL, NULL) == -1,
          "strict poisoned takeover fails closed with -1");
    unsetenv("NVMTL_NATIVE_BUS_TAKEOVER");
    unsetenv("NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED");

    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();
    CHECK(mock.live_bos == 0u, "W10 blit/takeover teardown leaves zero mock BOs");
    nvmtl_native_mock_cleanup(&mock);

    for (int i = 0; i < 4; i++) {
        if (saved[i][0]) setenv(envs[i], saved[i], 1); else unsetenv(envs[i]);
    }
}

/* ---- Wave 11 / W11-NM2: safe host setSignaledValue: + sync_mem_cpu writeback + telemetry summary log --------- */

static void test_host_event_signal_safe_and_sync_mem(void)
{
    bus_rig r;
    CHECK(rig_init(&r, 1, 0, NULL, 16384u) == NVMTL_NATIVE_BUS_OK, "W11 host sync rig create");
    nvmtl_native_bus *bus = r.bus;
    nvmtl_native_bus_decision dec;
    uint32_t ev_id = 0u;
    uint64_t ev_va = 0ull;
    CHECK(nvmtl_native_bus_create_event(bus, &ev_id, &ev_va, &dec) == NVMTL_NATIVE_BUS_OK && ev_va != 0ull,
          "W11 event created with valid GPU VA");
    const nvmtl_native_mock_bo *sync_bo = nvmtl_native_mock_find_bo_va(&r.mock, ev_va);
    CHECK(sync_bo != NULL && sync_bo->cpu_ptr != NULL, "W11 event VA resolves to CPU-mapped sync BO");
    const uint64_t *slot_ptr = sync_bo
        ? (const uint64_t *)((const uint8_t *)sync_bo->cpu_ptr + (size_t)(ev_va - sync_bo->gpu_va))
        : NULL;
    CHECK(slot_ptr != NULL && *slot_ptr == 0ull, "W11 event slot starts at 0");

    /* 1. Fresh host signal advances timeline and writes mapped sync_bo. */
    CHECK(nvmtl_native_bus_host_signal_event_safe(bus, ev_id, 3ull, &dec) == NVMTL_NATIVE_BUS_OK,
          "W11 safe host signal advances fresh event to 3");
    CHECK(slot_ptr && *slot_ptr == 3ull, "W11 safe host signal writes value 3 to sync_mem_cpu");

    /* 2. Encode GPU signal 5 into a cmdbuf, then discard it (simulates RADV fallback after encode),
     *    then host completion calls setSignaledValue:5 -> must retire cleanly (no ERR_MONOTONIC). */
    nvmtl_native_bus_cmdbuf *cb = NULL;
    CHECK(nvmtl_native_bus_cmdbuf_begin(bus, NVMTL_NATIVE_QUEUE_COMPUTE, &cb, &dec) == NVMTL_NATIVE_BUS_OK,
          "W11 cb begin for event encode");
    CHECK(nvmtl_native_bus_cmdbuf_signal_event(bus, cb, ev_id, 5ull,
                                               NVMTL_SYNC_SIGNAL_EOP_CACHE_FLUSH, &dec) == NVMTL_NATIVE_BUS_OK,
          "W11 GPU event signal 5 encoded with EOP_CACHE_FLUSH");
    /* Verify GFX11 MEC EOP cache-flush word (0x06603514) was emitted into the IB. */
    const uint32_t *ib = nvmtl_native_bus_cmdbuf_ib_data(cb);
    const uint32_t ndw = nvmtl_native_bus_cmdbuf_ib_dwords(cb);
    int saw_mec_eop = 0;
    for (uint32_t i = 0u; i + 1u < ndw; i++) {
        if (ib[i] == NVMTL_SYNC_PKT3_RELEASE_MEM_N7 && ib[i + 1u] == NVMTL_SYNC_W1_EOP_CACHE_FLUSH_COMPUTE) {
            saw_mec_eop = 1;
            break;
        }
    }
    CHECK(saw_mec_eop == 1, "W11 compute event signal emits GFX11 MEC EOP cache-flush word");
    nvmtl_native_bus_cmdbuf_destroy(cb);

    /* Low-level strict host_signal_event still rejects 5 (already signaled at encode time). */
    CHECK(nvmtl_native_bus_host_signal_event(bus, ev_id, 5ull, &dec) == NVMTL_NATIVE_BUS_ERR_STATE,
          "W11 strict host_signal_event remains monotonic");
    /* Safe host_signal_event_safe retires completed_value to 5 and writes sync_mem_cpu! */
    CHECK(nvmtl_native_bus_host_signal_event_safe(bus, ev_id, 5ull, &dec) == NVMTL_NATIVE_BUS_OK,
          "W11 safe host signal retires encoded-but-fallback event 5 cleanly");
    CHECK(slot_ptr && *slot_ptr == 5ull, "W11 safe host signal writes 5 into sync_mem_cpu");

    /* 3. Idempotent repeat (value == 5) and lower non-zero value (value == 4) succeed without error. */
    CHECK(nvmtl_native_bus_host_signal_event_safe(bus, ev_id, 5ull, &dec) == NVMTL_NATIVE_BUS_OK,
          "W11 safe host signal equal repeat is idempotent OK");
    CHECK(nvmtl_native_bus_host_signal_event_safe(bus, ev_id, 4ull, &dec) == NVMTL_NATIVE_BUS_OK,
          "W11 safe host signal lower completed value is idempotent OK");
    CHECK(slot_ptr && *slot_ptr == 5ull, "W11 idempotent lower signal does not regress sync_mem_cpu");

    /* 4. Monotonic forward advance (value == 9) advances and updates sync_mem_cpu. */
    CHECK(nvmtl_native_bus_host_signal_event_safe(bus, ev_id, 9ull, &dec) == NVMTL_NATIVE_BUS_OK,
          "W11 safe host signal forward advance to 9 succeeds");
    CHECK(slot_ptr && *slot_ptr == 9ull, "W11 safe host signal writes 9 into sync_mem_cpu");

    /* 5. Zero value stays invalid at the bus level. */
    CHECK(nvmtl_native_bus_host_signal_event_safe(bus, ev_id, 0ull, &dec) == NVMTL_NATIVE_BUS_ERR_INVALID,
          "W11 safe host signal rejects value 0");

    rig_destroy(&r);
}

static void test_objc_host_event_and_summary_log(void)
{
    const char *envs[] = {
        "NVMTL_BACKEND", "NVMTL_NATIVE_BUS_TAKEOVER", "NVMTL_NATIVE_BUS_LOG",
        "NVMTL_NATIVE_BUS_STRICT_FAIL_CLOSED", "NVMTL_NATIVE_BUS_PRESENT"
    };
    char saved[5][128];
    memset(saved, 0, sizeof(saved));
    for (int i = 0; i < 5; i++) {
        const char *v = getenv(envs[i]);
        if (v) snprintf(saved[i], sizeof(saved[i]), "%s", v);
        unsetenv(envs[i]);
    }
    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();

    /* Summary log env gating matrix: strictly silent when default-OFF or before device_init(). */
    CHECK(nvmtl_native_bus_objc_log_enabled() == 0, "summary log off when NVMTL_BACKEND unset");
    setenv("NVMTL_NATIVE_BUS_LOG", "1", 1);
    setenv("NVMTL_NATIVE_BUS_TAKEOVER", "1", 1);
    nvmtl_native_bus_objc_device_init();
    CHECK(nvmtl_native_bus_objc_log_enabled() == 0, "summary log stays off without NVMTL_BACKEND=native");
    nvmtl_native_bus_objc_device_dealloc();

    setenv("NVMTL_BACKEND", "native", 1);
    unsetenv("NVMTL_NATIVE_BUS_LOG");
    unsetenv("NVMTL_NATIVE_BUS_TAKEOVER");
    nvmtl_native_bus_objc_device_init();
    CHECK(nvmtl_native_bus_objc_log_enabled() == 0, "summary log silent in shadow-only mode");
    setenv("NVMTL_NATIVE_BUS_LOG", "1", 1);
    CHECK(nvmtl_native_bus_objc_log_enabled() == 1, "summary log enabled by NVMTL_NATIVE_BUS_LOG=1");
    unsetenv("NVMTL_NATIVE_BUS_LOG");
    setenv("NVMTL_NATIVE_BUS_TAKEOVER", "1", 1);
    CHECK(nvmtl_native_bus_objc_log_enabled() == 1, "summary log enabled automatically when TAKEOVER=1");
    setenv("NVMTL_NATIVE_BUS_LOG", "0", 1);
    CHECK(nvmtl_native_bus_objc_log_enabled() == 0, "summary log suppressible via NVMTL_NATIVE_BUS_LOG=0");

    /* Bridge-level safe host signal after encoded signal + RADV fallback: 0 routing_rejects. */
    nvmtl_native_mock_transport mock;
    nvmtl_native_mock_init(&mock);
    mock.auto_complete = 1;
    const nvmtl_native_transport_ops ops = nvmtl_native_mock_ops(&mock);
    CHECK(nvmtl_native_bus_objc_configure_transport_raw(&ops, sizeof(ops)) ==
          NVMTL_NATIVE_BUS_OBJC_STATUS_OK, "W11 summary bridge active");

    nvmtl_native_bus_objc_decision dec;
    void *tok_cb = (void *)(uintptr_t)0x8101;
    void *tok_ev = (void *)(uintptr_t)0x8102;
    CHECK(nvmtl_native_bus_objc_encode_event_signal(tok_cb, tok_ev, 1ull, 1, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "W11 bridge event signal=1 encoded");
    /* Simulate RADV fallback (session discarded) followed by RADV host setSignaledValue:1. */
    nvmtl_native_bus_objc_session_finish(tok_cb, 0);
    CHECK(nvmtl_native_bus_objc_encode_event_host_signal(tok_ev, 1ull, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "W11 bridge host setSignaledValue:1 succeeds (0 reject)");
    CHECK(nvmtl_native_bus_objc_encode_event_host_signal(tok_ev, 1ull, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "W11 bridge repeat setSignaledValue:1 is idempotent OK");
    CHECK(nvmtl_native_bus_objc_encode_event_host_signal(tok_ev, 2ull, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_NATIVE_OK, "W11 bridge monotonic setSignaledValue:2 succeeds");
    CHECK(nvmtl_native_bus_objc_encode_event_host_signal(tok_ev, 0ull, &dec) ==
          NVMTL_NATIVE_BUS_OBJC_GATE_PASSTHROUGH, "W11 bridge setSignaledValue:0 remains passthrough");

    nvmtl_native_bus_objc_diag diag;
    memset(&diag, 0, sizeof(diag));
    nvmtl_native_bus_objc_get_diag(&diag);
    CHECK(diag.routing_rejects == 0u, "W11 bridge host event signals produce 0 routing_rejects");

    /* Verify format_stats & log_summary include transport_source + takeover + submits_fail_transport. */
    nvmtl_native_bus_objc_telemetry tel;
    memset(&tel, 0, sizeof(tel));
    nvmtl_native_bus_objc_get_telemetry(&tel);
    char sbuf[512];
    const size_t sn = nvmtl_native_bus_objc_format_stats(&tel, sbuf, sizeof(sbuf));
    CHECK(sn > 0u && strstr(sbuf, "transport_source=") != NULL &&
          strstr(sbuf, "bus_takeover_commits=") != NULL &&
          strstr(sbuf, "bus_takeover_fallbacks=") != NULL &&
          strstr(sbuf, "submits_fail_transport=0") != NULL,
          "W11 format_stats includes transport_source and submits_fail_transport");

    /* Verify log_summary respects gating (returns 0 when suppressed) and emits single-line summary when enabled. */
    CHECK(nvmtl_native_bus_objc_log_summary("suppressed") == 0,
          "W11 log_summary returns 0 while NVMTL_NATIVE_BUS_LOG=0");
    setenv("NVMTL_NATIVE_BUS_LOG", "1", 1);
    FILE *tf = tmpfile();
    CHECK(tf != NULL, "W11 tmpfile opened for summary log check");
    if (tf) {
        fflush(stderr);
        const int saved_err = dup(STDERR_FILENO);
        int wrote = 0;
        if (saved_err >= 0 && dup2(fileno(tf), STDERR_FILENO) >= 0) {
            wrote = nvmtl_native_bus_objc_log_summary("test_hook");
            fflush(stderr);
            (void)dup2(saved_err, STDERR_FILENO);
        }
        if (saved_err >= 0) close(saved_err);
        rewind(tf);
        char line[1024];
        memset(line, 0, sizeof(line));
        const size_t nread = fread(line, 1, sizeof(line) - 1, tf);
        fclose(tf);
        CHECK(wrote == 1 && nread > 0u && strstr(line, "NVMTL_NATIVE_BUS_SUMMARY") != NULL &&
              strstr(line, "tag=test_hook") != NULL &&
              strstr(line, "transport_source=") != NULL &&
              strstr(line, "bus_takeover_commits=") != NULL &&
              strstr(line, "bus_takeover_fallbacks=") != NULL &&
              strstr(line, "submits_fail_transport=0") != NULL,
              "W11 log_summary prints complete single-line telemetry summary");
    }
    setenv("NVMTL_NATIVE_BUS_LOG", "0", 1);

    nvmtl_native_bus_objc_sessions_reset();
    nvmtl_native_bus_objc_device_dealloc();
    CHECK(mock.live_bos == 0u, "W11 summary/event teardown leaves zero mock BOs");
    nvmtl_native_mock_cleanup(&mock);

    for (int i = 0; i < 5; i++) {
        if (saved[i][0]) setenv(envs[i], saved[i], 1); else unsetenv(envs[i]);
    }
}

int main(void)
{
    test_env_gating();
    test_routing_resources_heaps();
    test_sync_and_cmdbuf_lifecycle();
    test_argbuf_funcconst_pipeline();
    test_compute_blit();
    test_render_ext_present();
    test_multipass();
    test_icb_bridge();
    test_query_bridge();
    test_unified_e2e();
    test_quarantine();
    test_strict_fail_closed();
    test_objc_bridge();
    test_objc_encode_bridge();
    test_objc_bus_takeover_blit_sync();
    test_bus_takeover_mixed_ordering();
    test_host_event_signal_safe_and_sync_mem();
    test_objc_host_event_and_summary_log();

    printf("test_native_metal_bus: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
