/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * test_native_render_g1_shadow.c - Standalone ASan+UBSan Unit Test Suite for
 * Native Render G1b Read-Only Opt-In Shadow Dry-Run Profiler (Item 150).
 *
 * Strictly offline, pure C11 + pthreads. ZERO GPU submissions, ZERO IOKit,
 * ZERO live system mutations.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_native_render_g1_shadow.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                                            \
    do {                                                                                            \
        if (cond) {                                                                                 \
            g_pass++;                                                                               \
        } else {                                                                                    \
            g_fail++;                                                                               \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));                       \
        }                                                                                           \
    } while (0)

/* ---- Test Log Capture Sink --------------------------------------------------------------------------------------- */

#define TEST_MAX_LOGS 64
typedef struct {
    pthread_mutex_t lock;
    uint32_t        count;
    char            lines[TEST_MAX_LOGS][512];
} test_log_capture_t;

static test_log_capture_t g_logs = { .lock = PTHREAD_MUTEX_INITIALIZER };

static void test_log_reset(void)
{
    pthread_mutex_lock(&g_logs.lock);
    g_logs.count = 0u;
    memset(g_logs.lines, 0, sizeof g_logs.lines);
    pthread_mutex_unlock(&g_logs.lock);
}

static void test_log_sink(const char *line, void *user)
{
    test_log_capture_t *cap = (test_log_capture_t *)user;
    pthread_mutex_lock(&cap->lock);
    if (cap->count < TEST_MAX_LOGS) {
        snprintf(cap->lines[cap->count], sizeof cap->lines[cap->count], "%s", line ? line : "");
    }
    cap->count++;
    pthread_mutex_unlock(&cap->lock);
}

/* ---- Fixture Helpers --------------------------------------------------------------------------------------------- */

static nvmtl_g1_surface_desc make_linear_iosurface(uint32_t sid,
                                                   uint32_t w,
                                                   uint32_t h,
                                                   nvmtl_g1_pixel_format fmt,
                                                   uint64_t va_b,
                                                   int is_display)
{
    nvmtl_g1_surface_desc s;
    memset(&s, 0, sizeof s);
    uint32_t bpp = nvmtl_g1_format_bpp(fmt);
    if (bpp == 0u) bpp = 4u;
    uint32_t pitch = ((w * bpp) + 255u) & ~255u;

    s.surface_id = sid;
    s.plane = 0u;
    s.generation = is_display ? 7u : 0u;
    s.vmid_b_va = va_b;
    s.vmid_a_va = 0x0000001000000000ull + ((uint64_t)sid << 20);
    s.alloc_bytes = (uint64_t)pitch * (uint64_t)h;
    s.width = w;
    s.height = h;
    s.row_pitch_bytes = pitch;
    s.mip_level = 0u;
    s.slice = 0u;
    s.mip_count = 1u;
    s.array_length = 1u;
    s.sample_count = 1u;
    s.format = fmt;
    s.tiling = NVMTL_G1_TILING_LINEAR_IOSURFACE;
    s.tex_type = NVMTL_G1_TEX_2D;
    s.last_owner = NVMTL_G1_OWNER_RADV;
    s.is_iosurface = 1;
    s.is_display_target = is_display;
    s.surfshare_bound = is_display ? 1 : 0;
    s.has_storage_write = 0;
    return s;
}

static nvmtl_g1_color_attachment_desc make_color0(const nvmtl_g1_surface_desc *surf,
                                                  nvmtl_g1_load_action load_act,
                                                  nvmtl_g1_store_action store_act)
{
    nvmtl_g1_color_attachment_desc ca;
    memset(&ca, 0, sizeof ca);
    ca.surface = *surf;
    ca.load_action = load_act;
    ca.store_action = store_act;
    ca.clear_color[0] = 0.0f;
    ca.clear_color[1] = 0.0f;
    ca.clear_color[2] = 0.0f;
    ca.clear_color[3] = 1.0f;
    return ca;
}

static nvmtl_g1_pipeline_desc make_pipeline(nvmtl_g1_shader_archetype arch,
                                            nvmtl_g1_blend_kind blend)
{
    nvmtl_g1_pipeline_desc p;
    memset(&p, 0, sizeof p);
    p.archetype = arch;
    p.wave_size = 32u;
    p.blend = blend;
    p.color_write_mask = 0xFu;
    return p;
}

static nvmtl_g1_sampler_desc make_linear_sampler(void)
{
    nvmtl_g1_sampler_desc s;
    memset(&s, 0, sizeof s);
    s.min_filter = NVMTL_G1_FILTER_LINEAR;
    s.mag_filter = NVMTL_G1_FILTER_LINEAR;
    s.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    s.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    s.max_anisotropy = 1u;
    return s;
}

/* ---- Test 1: Disabled-By-Default Zero-Overhead / Zero-Allocation Gate ------------------------------------------- */

static void test_disabled_default_gate(void)
{
    test_log_reset();
    nvmtl_g1_shadow_set_log_sink(test_log_sink, &g_logs);

    /* Unset or "0" -> strictly disabled */
    nvmtl_g1_shadow_configure("WindowServer", NULL, NULL, NULL, 1);
    CHECK(nvmtl_g1_shadow_enabled() == 0, "disabled when profile_env is NULL");
    CHECK(nvmtl_g1_shadow_encoder_create() == NULL, "encoder_create returns NULL when disabled (0 allocs)");

    nvmtl_g1_shadow_configure("WindowServer", "0", "10", NULL, 1);
    CHECK(nvmtl_g1_shadow_enabled() == 0, "disabled when profile_env is '0'");
    CHECK(nvmtl_g1_shadow_encoder_create() == NULL, "encoder_create returns NULL for '0'");

    nvmtl_g1_shadow_configure("WindowServer", "native", "10", NULL, 1);
    CHECK(nvmtl_g1_shadow_enabled() == 0, "non-'1' values fail closed to disabled");

    nvmtl_g1_shadow_note_frame_boundary();
    nvmtl_g1_shadow_flush_summary("exit", 0);
    CHECK(g_logs.count == 0u, "no logs emitted when disabled");

    nvmtl_g1_shadow_snapshot_t snap;
    nvmtl_g1_shadow_snapshot(&snap);
    CHECK(snap.enabled == 0, "snapshot reports disabled");
    CHECK(snap.encoder_allocs == 0u, "zero encoder allocations when disabled");
    CHECK(snap.gate.effective_mode == NVMTL_G1_BACKEND_RADV, "disabled gate effective_mode is RADV");
}

/* ---- Test 2: Enabled Read-Only Shadow Classification (G1a + G1b + Fallback Reasons) ------------------------------ */

static void test_enabled_pass_classification(void)
{
    test_log_reset();
    nvmtl_g1_shadow_set_log_sink(test_log_sink, &g_logs);
    nvmtl_g1_shadow_configure("WindowServer", "1", "300", "1", 1);

    CHECK(nvmtl_g1_shadow_enabled() == 1, "enabled when profile_env is '1'");

    nvmtl_g1_shadow_snapshot_t snap;
    nvmtl_g1_shadow_snapshot(&snap);
    CHECK(snap.gate.effective_mode == NVMTL_G1_BACKEND_SHADOW,
          "shadow profiler ALWAYS configures SHADOW mode (never NATIVE)");
    CHECK(snap.log_every == NVMTL_G1_SHADOW_DEFAULT_LOG_EVERY, "default log_every is 300");

    /* Pass 1: Eligible G1a WindowServer compositor pass (BGRA8 IOSurface + solid + textured quad + scissor) */
    nvmtl_g1_shadow_encoder_t *e1 = nvmtl_g1_shadow_encoder_create();
    CHECK(e1 != NULL, "encoder created when enabled");

    nvmtl_g1_surface_desc rt = make_linear_iosurface(101u, 1920u, 1080u,
                                                     NVMTL_G1_FMT_BGRA8_UNORM,
                                                     0xFFFF800010100000ull, 1);
    nvmtl_g1_color_attachment_desc ca0 = make_color0(&rt, NVMTL_G1_LOAD_CLEAR, NVMTL_G1_STORE_STORE);
    nvmtl_g1_shadow_encoder_set_pass_info(e1, 1u, 0, 0, 0, 1920u, 1080u, 1u, 0, 0);
    nvmtl_g1_shadow_encoder_set_color0(e1, &ca0);

    nvmtl_g1_viewport vp = { 0.0f, 0.0f, 1920.0f, 1080.0f, 0.0f, 1.0f };
    nvmtl_g1_scissor sc = { 0u, 0u, 1920u, 1080u };
    nvmtl_g1_shadow_encoder_set_viewport(e1, &vp);
    nvmtl_g1_shadow_encoder_set_scissor(e1, &sc);

    nvmtl_g1_pipeline_desc solid_pipe = make_pipeline(NVMTL_G1_SHADER_SOLID_FILL, NVMTL_G1_BLEND_OPAQUE);
    nvmtl_g1_shadow_encoder_set_pipeline(e1, &solid_pipe);
    nvmtl_g1_shadow_encoder_record_draw(e1, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 6u, 1u, 0ull, 0ull);

    nvmtl_g1_surface_desc layer = make_linear_iosurface(102u, 800u, 600u,
                                                        NVMTL_G1_FMT_BGRA8_UNORM,
                                                        0xFFFF800010800000ull, 0);
    nvmtl_g1_sampler_desc samp = make_linear_sampler();
    nvmtl_g1_pipeline_desc tex_pipe = make_pipeline(NVMTL_G1_SHADER_TEXTURED_QUAD, NVMTL_G1_BLEND_PREMUL_SRCOVER);
    nvmtl_g1_shadow_encoder_set_frag_texture(e1, 0u, &layer);
    nvmtl_g1_shadow_encoder_set_frag_sampler(e1, 0u, &samp);
    nvmtl_g1_shadow_encoder_set_pipeline(e1, &tex_pipe);
    nvmtl_g1_scissor sc2 = { 100u, 100u, 800u, 600u };
    nvmtl_g1_shadow_encoder_set_scissor(e1, &sc2);
    nvmtl_g1_shadow_encoder_record_draw(e1, NVMTL_G1_PRIM_TRIANGLE_STRIP, 0, 0, 4u, 1u, 0ull, 0ull);

    nvmtl_g1_pass_verdict v1;
    nvmtl_g1_shadow_encoder_end(e1, &v1);
    nvmtl_g1_shadow_encoder_destroy(e1);

    CHECK(v1.eligible == 1, "Pass 1 (BGRA8 IOSurface solid+tex quad) is eligible");
    CHECK(v1.execute_native == 0, "SHADOW mode NEVER sets execute_native=1");
    CHECK(v1.required_tier == NVMTL_G1_TIER_G1A, "Pass 1 classified as G1a");
    CHECK(v1.fallback_mask == NVMTL_G1_FB_NONE, "Pass 1 fallback_mask == 0");
    CHECK(v1.total_draws == 2u && v1.eligible_draws == 2u, "Pass 1 has 2/2 eligible draws");

    /* Pass 2: Eligible G1b pass (BGR10A2 + rounded-rect clip shader) */
    nvmtl_g1_shadow_encoder_t *e2 = nvmtl_g1_shadow_encoder_create();
    nvmtl_g1_surface_desc rt10 = make_linear_iosurface(103u, 2560u, 1440u,
                                                       NVMTL_G1_FMT_BGR10A2_UNORM,
                                                       0xFFFF800011000000ull, 1);
    nvmtl_g1_color_attachment_desc ca10 = make_color0(&rt10, NVMTL_G1_LOAD_LOAD, NVMTL_G1_STORE_STORE);
    nvmtl_g1_shadow_encoder_set_pass_info(e2, 1u, 0, 0, 0, 2560u, 1440u, 1u, 0, 0);
    nvmtl_g1_shadow_encoder_set_color0(e2, &ca10);
    nvmtl_g1_pipeline_desc rr_pipe = make_pipeline(NVMTL_G1_SHADER_ROUNDED_RECT_CLIP, NVMTL_G1_BLEND_PREMUL_SRCOVER);
    nvmtl_g1_shadow_encoder_set_pipeline(e2, &rr_pipe);
    nvmtl_g1_shadow_encoder_record_draw(e2, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 6u, 1u, 0ull, 0ull);
    nvmtl_g1_pass_verdict v2;
    nvmtl_g1_shadow_encoder_end(e2, &v2);
    nvmtl_g1_shadow_encoder_destroy(e2);

    CHECK(v2.eligible == 1, "Pass 2 (BGR10A2 rounded-rect) is eligible");
    CHECK(v2.execute_native == 0, "Pass 2 execute_native == 0");
    CHECK(v2.required_tier == NVMTL_G1_TIER_G1B, "Pass 2 classified as G1b");

    /* Pass 3: Fallback pass (depth attachment + MSAA 4x + tiled surface) */
    nvmtl_g1_shadow_encoder_t *e3 = nvmtl_g1_shadow_encoder_create();
    nvmtl_g1_surface_desc rt_ms = rt;
    rt_ms.sample_count = 4u;
    rt_ms.tiling = NVMTL_G1_TILING_OPTIMAL_TILED;
    rt_ms.vmid_b_va = 0ull;
    nvmtl_g1_color_attachment_desc ca_ms = make_color0(&rt_ms, NVMTL_G1_LOAD_CLEAR, NVMTL_G1_STORE_MULTISAMPLE_RESOLVE);
    ca_ms.has_resolve_texture = 1;
    nvmtl_g1_shadow_encoder_set_pass_info(e3, 1u, 1, 1, 0, 1920u, 1080u, 1u, 0, 1);
    nvmtl_g1_shadow_encoder_set_color0(e3, &ca_ms);
    nvmtl_g1_shadow_encoder_set_depth_stencil(e3, 1, 1, 1);
    nvmtl_g1_shadow_encoder_set_pipeline(e3, &solid_pipe);
    nvmtl_g1_shadow_encoder_record_draw(e3, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 36u, 1u, 0ull, 0ull);
    nvmtl_g1_pass_verdict v3;
    nvmtl_g1_shadow_encoder_end(e3, &v3);
    nvmtl_g1_shadow_encoder_destroy(e3);

    CHECK(v3.eligible == 0, "Pass 3 (depth+MSAA+tiled) is ineligible");
    CHECK((v3.fallback_mask & NVMTL_G1_FB_DEPTH_STENCIL) != 0ull, "Pass 3 records DEPTH_STENCIL");
    CHECK((v3.fallback_mask & NVMTL_G1_FB_MSAA) != 0ull, "Pass 3 records MSAA");
    CHECK((v3.fallback_mask & NVMTL_G1_FB_TILED_SURFACE) != 0ull, "Pass 3 records TILED_SURFACE");
    CHECK((v3.fallback_mask & NVMTL_G1_FB_NO_VMIDB_VA) != 0ull, "Pass 3 records NO_VMIDB_VA");

    /* Pass 4: Abandoned encoder (destroyed without endEncoding) does not record pass or leak */
    nvmtl_g1_shadow_encoder_t *e4 = nvmtl_g1_shadow_encoder_create();
    nvmtl_g1_shadow_encoder_destroy(e4);

    nvmtl_g1_shadow_note_frame_boundary();
    nvmtl_g1_shadow_snapshot(&snap);
    CHECK(snap.profile.totals.passes_total == 3u, "3 finalized passes recorded");
    CHECK(snap.profile.totals.passes_shadow_eligible == 2u, "2 shadow-eligible passes");
    CHECK(snap.profile.totals.passes_native_ok == 0u, "0 native-executed passes");
    CHECK(snap.profile.totals.passes_fallback == 1u, "1 fallback pass");
    CHECK(snap.profile.totals.passes_tier_g1a == 1u, "1 G1a pass");
    CHECK(snap.profile.totals.passes_tier_g1b == 1u, "1 G1b pass");
    CHECK(snap.profile.totals.draws_total == 4u, "4 total draws");
    CHECK(snap.profile.totals.draws_eligible == 3u, "3 eligible draws");
    CHECK(snap.profile.est_ib_dwords_total > 0u, "estimated PM4 dwords > 0");
    CHECK(snap.encoder_allocs == 4u, "4 encoders allocated");
    CHECK(snap.encoder_abandons == 1u, "1 abandoned encoder tracked");
    CHECK(snap.total_scissor_updates == 2u, "2 scissor updates tracked");
    CHECK(snap.total_texture_binds == 1u, "1 texture bind tracked");
    CHECK(g_logs.count == 0u, "no periodic log yet before log_every=300");

    /* Flush summary and verify one-line format */
    nvmtl_g1_shadow_flush_summary("exit", 0);
    CHECK(g_logs.count == 1u, "exit flush emitted 1 summary line");
    CHECK(strstr(g_logs.lines[0], "g1_shadow(exit):") != NULL, "summary has g1_shadow(exit) prefix");
    CHECK(strstr(g_logs.lines[0], "passes=2/3") != NULL, "summary reports passes=2/3");
    CHECK(strstr(g_logs.lines[0], "draws=3/4") != NULL, "summary reports draws=3/4");
    CHECK(strstr(g_logs.lines[0], "est_pm4_dw=") != NULL, "summary reports estimated PM4 dwords");
    CHECK(strstr(g_logs.lines[0], "top3_fallback=[") != NULL, "summary reports top3_fallback");
}

/* ---- Test 3: Periodic Log Interval Throttling & Top-3 Fallback Ranking ------------------------------------------- */

static void test_periodic_interval_and_top3(void)
{
    test_log_reset();
    nvmtl_g1_shadow_set_log_sink(test_log_sink, &g_logs);
    nvmtl_g1_shadow_configure("WindowServer", "1", "5", "1", 1);

    nvmtl_g1_surface_desc rt = make_linear_iosurface(201u, 1280u, 720u,
                                                     NVMTL_G1_FMT_BGRA8_UNORM,
                                                     0xFFFF800020000000ull, 0);
    nvmtl_g1_pipeline_desc solid = make_pipeline(NVMTL_G1_SHADER_SOLID_FILL, NVMTL_G1_BLEND_OPAQUE);

    /* Emit 12 passes: should trigger exactly 2 periodic summaries (at pass 5 and pass 10).
     * Construct distinct fallback counts so top 3 are deterministic:
     *   - depth_stencil: 5 times
     *   - unsupported_primitive (indirect): 4 times
     *   - visibility_or_query: 3 times
     *   - multi_color_attach: 1 time (4th -> excluded from top3) */
    for (uint32_t i = 0u; i < 12u; i++) {
        nvmtl_g1_shadow_encoder_t *e = nvmtl_g1_shadow_encoder_create();
        nvmtl_g1_color_attachment_desc ca = make_color0(&rt, NVMTL_G1_LOAD_CLEAR, NVMTL_G1_STORE_STORE);
        const uint32_t ncol = (i == 0u) ? 2u : 1u;
        const int has_depth = (i < 5u) ? 1 : 0;
        const int is_indirect = (i >= 1u && i < 5u) ? 1 : 0;
        const int has_vis = (i >= 2u && i < 5u) ? 1 : 0;
        nvmtl_g1_shadow_encoder_set_pass_info(e, ncol, has_depth, 0, 0, 1280u, 720u, 1u, has_vis, 0);
        nvmtl_g1_shadow_encoder_set_color0(e, &ca);
        nvmtl_g1_shadow_encoder_set_pipeline(e, &solid);
        nvmtl_g1_shadow_encoder_record_draw(e, NVMTL_G1_PRIM_TRIANGLE, 0, is_indirect, 6u, 1u, 0ull, 0ull);
        nvmtl_g1_shadow_encoder_end(e, NULL);
        nvmtl_g1_shadow_encoder_destroy(e);
    }

    CHECK(g_logs.count == 2u, "log_every=5 over 12 passes emitted exactly 2 periodic summaries");
    CHECK(strstr(g_logs.lines[0], "passes=0/5") != NULL, "first periodic log at pass 5");
    CHECK(strstr(g_logs.lines[1], "passes=5/10") != NULL, "second periodic log at pass 10");
    CHECK(strstr(g_logs.lines[1], "top3_fallback=[depth_stencil:5,unsupported_primitive:4,visibility_or_query:3]") != NULL,
          "top3_fallback lists exact top-3 reasons in descending order");
    CHECK(strstr(g_logs.lines[1], "multi_color_attach") == NULL,
          "4th fallback reason is omitted from top3_fallback");

    /* Verify log_every=0 suppresses periodic logs completely (exit-only mode) */
    test_log_reset();
    nvmtl_g1_shadow_configure("WindowServer", "1", "0", "1", 1);
    for (uint32_t i = 0u; i < 10u; i++) {
        nvmtl_g1_shadow_encoder_t *e = nvmtl_g1_shadow_encoder_create();
        nvmtl_g1_color_attachment_desc ca = make_color0(&rt, NVMTL_G1_LOAD_CLEAR, NVMTL_G1_STORE_STORE);
        nvmtl_g1_shadow_encoder_set_pass_info(e, 1u, 0, 0, 0, 1280u, 720u, 1u, 0, 0);
        nvmtl_g1_shadow_encoder_set_color0(e, &ca);
        nvmtl_g1_shadow_encoder_set_pipeline(e, &solid);
        nvmtl_g1_shadow_encoder_record_draw(e, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 6u, 1u, 0ull, 0ull);
        nvmtl_g1_shadow_encoder_end(e, NULL);
        nvmtl_g1_shadow_encoder_destroy(e);
    }
    CHECK(g_logs.count == 0u, "log_every=0 emits 0 periodic logs");
    nvmtl_g1_shadow_flush_summary("exit", 0);
    CHECK(g_logs.count == 1u, "log_every=0 still emits summary on exit flush");
}

/* ---- Test 4: Draw Overflow, Blend/Enum/Archetype Mappers, and Edge Cases ---------------------------------------- */

static void test_mappers_and_overflow(void)
{
    /* Pixel format mappings */
    CHECK(nvmtl_g1_shadow_map_mtl_pixel_format(80u) == NVMTL_G1_FMT_BGRA8_UNORM, "BGRA8Unorm -> 80");
    CHECK(nvmtl_g1_shadow_map_mtl_pixel_format(81u) == NVMTL_G1_FMT_BGRA8_SRGB, "BGRA8Unorm_sRGB -> 81");
    CHECK(nvmtl_g1_shadow_map_mtl_pixel_format(70u) == NVMTL_G1_FMT_RGBA8_UNORM, "RGBA8Unorm -> 70");
    CHECK(nvmtl_g1_shadow_map_mtl_pixel_format(71u) == NVMTL_G1_FMT_RGBA8_SRGB, "RGBA8Unorm_sRGB -> 71");
    CHECK(nvmtl_g1_shadow_map_mtl_pixel_format(94u) == NVMTL_G1_FMT_BGR10A2_UNORM, "BGR10A2Unorm -> 94");
    CHECK(nvmtl_g1_shadow_map_mtl_pixel_format(115u) == NVMTL_G1_FMT_RGBA16_FLOAT, "RGBA16Float -> 115");
    CHECK(nvmtl_g1_shadow_map_mtl_pixel_format(1u) == NVMTL_G1_FMT_A8_UNORM, "A8Unorm -> 1");
    CHECK(nvmtl_g1_shadow_map_mtl_pixel_format(10u) == NVMTL_G1_FMT_R8_UNORM, "R8Unorm -> 10");
    CHECK(nvmtl_g1_shadow_map_mtl_pixel_format(252u) == NVMTL_G1_FMT_OTHER, "Depth32Float -> OTHER");

    /* Blend classification */
    int uses_bc = 0;
    CHECK(nvmtl_g1_shadow_classify_mtl_blend(0, 0, 0, 1, 0, 1, 0, &uses_bc) == NVMTL_G1_BLEND_OPAQUE && !uses_bc,
          "blending disabled -> OPAQUE");
    CHECK(nvmtl_g1_shadow_classify_mtl_blend(1, 0, 0, 1, 5, 1, 5, &uses_bc) == NVMTL_G1_BLEND_PREMUL_SRCOVER && !uses_bc,
          "(One, OneMinusSrcAlpha) -> PREMUL_SRCOVER");
    CHECK(nvmtl_g1_shadow_classify_mtl_blend(1, 0, 0, 4, 5, 1, 5, &uses_bc) == NVMTL_G1_BLEND_SRC_ALPHA_OVER && !uses_bc,
          "(SrcAlpha, OneMinusSrcAlpha) -> SRC_ALPHA_OVER");
    CHECK(nvmtl_g1_shadow_classify_mtl_blend(1, 0, 0, 13, 14, 13, 14, &uses_bc) == NVMTL_G1_BLEND_CONST_ALPHA_OVER && uses_bc,
          "(BlendAlpha, OneMinusBlendAlpha) -> CONST_ALPHA_OVER + uses_blend_color");
    CHECK(nvmtl_g1_shadow_classify_mtl_blend(1, 0, 0, 15, 5, 1, 5, &uses_bc) == NVMTL_G1_BLEND_DUAL_SRC,
          "Source1Color -> DUAL_SRC");
    CHECK(nvmtl_g1_shadow_classify_mtl_blend(1, 1, 0, 1, 5, 1, 5, &uses_bc) == NVMTL_G1_BLEND_CUSTOM,
          "Subtract op -> CUSTOM");

    /* Archetype inference */
    CHECK(nvmtl_g1_shadow_infer_archetype("ca_quad_vs", "ca_solid_fill_fs", 0u, 0, 0, 0) == NVMTL_G1_SHADER_SOLID_FILL,
          "solid fill archetype inferred");
    CHECK(nvmtl_g1_shadow_infer_archetype("quad_vs", "composite_layer_fs", 1u, 0, 0, 0) == NVMTL_G1_SHADER_TEXTURED_QUAD,
          "textured quad archetype inferred");
    CHECK(nvmtl_g1_shadow_infer_archetype("quad_vs", "glyph_mask_fs", 2u, 1, 0, 0) == NVMTL_G1_SHADER_TEXTURED_QUAD_MASK,
          "masked quad archetype inferred");
    CHECK(nvmtl_g1_shadow_infer_archetype("quad_vs", "rounded_rect_sdf_fs", 0u, 0, 0, 0) == NVMTL_G1_SHADER_ROUNDED_RECT_CLIP,
          "rounded-rect archetype inferred");
    CHECK(nvmtl_g1_shadow_infer_archetype("quad_vs", "gaussian_blur_h", 1u, 0, 0, 0) == NVMTL_G1_SHADER_GAUSSIAN_BLUR,
          "gaussian blur archetype inferred");
    CHECK(nvmtl_g1_shadow_infer_archetype("pbr_mesh_vs", "pbr_metallic_fs", 3u, 0, 1, 0) == NVMTL_G1_SHADER_UNSUPPORTED,
          "3D PBR mesh shader conservatively UNSUPPORTED");
    CHECK(nvmtl_g1_shadow_infer_archetype("quad_vs", "solid_fill", 0u, 0, 0, 1) == NVMTL_G1_SHADER_UNSUPPORTED,
          "tessellation pipeline conservatively UNSUPPORTED");

    /* Draw count overflow (> NVMTL_G1_MAX_DRAWS_PER_PASS) fails closed without buffer overrun */
    test_log_reset();
    nvmtl_g1_shadow_configure("WindowServer", "1", "300", "1", 1);
    nvmtl_g1_shadow_encoder_t *e = nvmtl_g1_shadow_encoder_create();
    nvmtl_g1_surface_desc rt = make_linear_iosurface(301u, 640u, 480u,
                                                     NVMTL_G1_FMT_BGRA8_UNORM,
                                                     0xFFFF800030000000ull, 0);
    nvmtl_g1_color_attachment_desc ca = make_color0(&rt, NVMTL_G1_LOAD_CLEAR, NVMTL_G1_STORE_STORE);
    nvmtl_g1_pipeline_desc solid = make_pipeline(NVMTL_G1_SHADER_SOLID_FILL, NVMTL_G1_BLEND_OPAQUE);
    nvmtl_g1_shadow_encoder_set_pass_info(e, 1u, 0, 0, 0, 640u, 480u, 1u, 0, 0);
    nvmtl_g1_shadow_encoder_set_color0(e, &ca);
    nvmtl_g1_shadow_encoder_set_pipeline(e, &solid);
    for (uint32_t i = 0u; i < NVMTL_G1_MAX_DRAWS_PER_PASS + 17u; i++) {
        nvmtl_g1_shadow_encoder_record_draw(e, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 6u, 1u, 0ull, 0ull);
    }
    nvmtl_g1_pass_verdict v;
    nvmtl_g1_shadow_encoder_end(e, &v);
    nvmtl_g1_shadow_encoder_destroy(e);
    CHECK(v.eligible == 0, "draw overflow pass fails closed");
    CHECK((v.fallback_mask & NVMTL_G1_FB_NULL_OR_MALFORMED) != 0ull, "draw overflow sets NULL_OR_MALFORMED");

    nvmtl_g1_shadow_snapshot_t snap;
    nvmtl_g1_shadow_snapshot(&snap);
    CHECK(snap.draw_overflow_passes == 1u, "draw overflow pass counter incremented");

    /* Small buffer formatting safety (no truncation overflow) */
    char tiny[24];
    size_t n = nvmtl_g1_shadow_format_oneline(&snap, "test", tiny, sizeof tiny);
    CHECK(n == sizeof(tiny) - 1u && tiny[sizeof(tiny) - 1u] == '\0', "tiny summary buffer NUL-terminated safely");
}

/* ---- Test 5: Multithreaded Concurrency Stress (4 Threads x 40 Encoders) ------------------------------------------ */

typedef struct {
    uint32_t tid;
    uint32_t iterations;
} mt_arg_t;

static void *mt_worker(void *arg)
{
    const mt_arg_t *a = (const mt_arg_t *)arg;
    nvmtl_g1_surface_desc rt = make_linear_iosurface(400u + a->tid, 1024u, 768u,
                                                     NVMTL_G1_FMT_BGRA8_UNORM,
                                                     0xFFFF800040000000ull + ((uint64_t)a->tid << 24), 0);
    nvmtl_g1_color_attachment_desc ca = make_color0(&rt, NVMTL_G1_LOAD_CLEAR, NVMTL_G1_STORE_STORE);
    nvmtl_g1_pipeline_desc solid = make_pipeline(NVMTL_G1_SHADER_SOLID_FILL, NVMTL_G1_BLEND_OPAQUE);
    nvmtl_g1_scissor sc = { 0u, 0u, 1024u, 768u };
    const float bc[4] = { 1.0f, 1.0f, 1.0f, 0.5f };

    for (uint32_t i = 0u; i < a->iterations; i++) {
        nvmtl_g1_shadow_encoder_t *e = nvmtl_g1_shadow_encoder_create();
        if (!e) continue;
        const int make_fallback = ((i % 4u) == 0u) ? 1 : 0;
        nvmtl_g1_shadow_encoder_set_pass_info(e, 1u, make_fallback, 0, 0, 1024u, 768u, 1u, 0, 0);
        nvmtl_g1_shadow_encoder_set_color0(e, &ca);
        nvmtl_g1_shadow_encoder_set_scissor(e, &sc);
        nvmtl_g1_shadow_encoder_set_blend_color(e, bc);
        nvmtl_g1_shadow_encoder_set_pipeline(e, &solid);
        nvmtl_g1_shadow_encoder_record_draw(e, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 6u, 1u, 0ull, 0ull);
        nvmtl_g1_shadow_encoder_end(e, NULL);
        nvmtl_g1_shadow_encoder_destroy(e);
    }
    return NULL;
}

static void test_multithreaded_aggregation(void)
{
    test_log_reset();
    nvmtl_g1_shadow_set_log_sink(test_log_sink, &g_logs);
    nvmtl_g1_shadow_configure("WindowServer", "1", "80", "1", 1);

    pthread_t th[4];
    mt_arg_t args[4];
    for (uint32_t t = 0u; t < 4u; t++) {
        args[t].tid = t;
        args[t].iterations = 40u;
        CHECK(pthread_create(&th[t], NULL, mt_worker, &args[t]) == 0, "spawn shadow stress thread");
    }
    for (uint32_t t = 0u; t < 4u; t++) {
        pthread_join(th[t], NULL);
    }

    nvmtl_g1_shadow_snapshot_t snap;
    nvmtl_g1_shadow_snapshot(&snap);
    CHECK(snap.profile.totals.passes_total == 160u, "4x40=160 concurrent passes aggregated losslessly");
    CHECK(snap.profile.totals.passes_shadow_eligible == 120u, "120 eligible passes under concurrency");
    CHECK(snap.profile.totals.passes_fallback == 40u, "40 fallback passes under concurrency");
    CHECK(snap.profile.totals.draws_total == 160u, "160 total draws under concurrency");
    CHECK(snap.total_scissor_updates == 160u, "160 scissor updates aggregated");
    CHECK(snap.total_blend_updates == 160u, "160 blend color updates aggregated");
    CHECK(g_logs.count == 2u, "log_every=80 over 160 concurrent passes emitted exactly 2 periodic summaries");

    /* Disable before exit so atexit() stays quiet after test passes */
    nvmtl_g1_shadow_configure("WindowServer", "0", NULL, NULL, 1);
}

int main(void)
{
    test_disabled_default_gate();
    test_enabled_pass_classification();
    test_periodic_interval_and_top3();
    test_mappers_and_overflow();
    test_multithreaded_aggregation();

    printf("test_native_render_g1_shadow: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
