/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * tests/test_native_render_g1_plan.c - Offline ASan+UBSan C11 unit tests for
 * nvmtl_native_render_g1_plan.{h,c} (Item 128).
 *
 * Zero IOKit, zero GPU submissions, zero live system touches.
 */
#include "nvmtl_native_render_g1_plan.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg) do {                                                        \
    if (cond) {                                                                      \
        g_pass++;                                                                    \
    } else {                                                                         \
        g_fail++;                                                                    \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));            \
    }                                                                                \
} while (0)

/* ---- Fixture builders ------------------------------------------------------------------------------------------- */

static nvmtl_g1_surface_desc make_iosurface(uint32_t sid, uint32_t w, uint32_t h,
                                            uint64_t vmid_b_va, int is_display)
{
    nvmtl_g1_surface_desc s;
    memset(&s, 0, sizeof s);
    s.surface_id = sid;
    s.plane = 0u;
    s.generation = is_display ? 7u : 0u;
    s.vmid_b_va = vmid_b_va;
    s.vmid_a_va = vmid_b_va + 0x0010000000ull; /* Distinct RADV VMID A address */
    s.width = w;
    s.height = h;
    s.row_pitch_bytes = ((w * 4u) + 255u) & ~255u;
    s.alloc_bytes = (uint64_t)s.row_pitch_bytes * (uint64_t)h;
    s.mip_level = 0u;
    s.slice = 0u;
    s.mip_count = 1u;
    s.array_length = 1u;
    s.sample_count = 1u;
    s.format = NVMTL_G1_FMT_BGRA8_UNORM;
    s.tiling = NVMTL_G1_TILING_LINEAR_IOSURFACE;
    s.tex_type = NVMTL_G1_TEX_2D;
    s.last_owner = NVMTL_G1_OWNER_NATIVE;
    s.is_iosurface = 1;
    s.is_display_target = is_display;
    s.surfshare_bound = is_display ? 1 : 0;
    s.has_storage_write = 0;
    return s;
}

static nvmtl_g1_sampler_desc make_linear_clamp_sampler(void)
{
    nvmtl_g1_sampler_desc samp;
    memset(&samp, 0, sizeof samp);
    samp.min_filter = NVMTL_G1_FILTER_LINEAR;
    samp.mag_filter = NVMTL_G1_FILTER_LINEAR;
    samp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    samp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    samp.max_anisotropy = 1u;
    samp.compare_enable = 0;
    samp.custom_border_color = 0;
    samp.unnormalized_coords = 0;
    return samp;
}

static nvmtl_g1_draw_desc make_textured_quad_draw(uint32_t tex_sid, uint64_t tex_va,
                                                  nvmtl_g1_blend_kind blend,
                                                  uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh)
{
    nvmtl_g1_draw_desc d;
    memset(&d, 0, sizeof d);
    d.pipeline.archetype = NVMTL_G1_SHADER_TEXTURED_QUAD;
    d.pipeline.wave_size = 32u;
    d.pipeline.blend = blend;
    d.pipeline.color_write_mask = 0xFu;
    d.prim_type = NVMTL_G1_PRIM_TRIANGLE;
    d.indexed = 1;
    d.vertex_or_index_count = 6u;
    d.instance_count = 1u;
    d.index_buf_va = 0x000100020000ull;
    d.index_buf_vmid_a = 0x000200020000ull;
    d.n_vertex_buffers = 1u;
    d.vertex_buf_va[0] = 0x000100030000ull;
    d.vertex_buf_vmid_a[0] = 0x000200030000ull;
    d.n_frag_textures = 1u;
    d.frag_textures[0] = make_iosurface(tex_sid, 512u, 512u, tex_va, 0);
    d.n_frag_samplers = 1u;
    d.frag_samplers[0] = make_linear_clamp_sampler();
    d.has_viewport = 1;
    d.viewport.origin_x = 0.0f;
    d.viewport.origin_y = 0.0f;
    d.viewport.width = 2560.0f;
    d.viewport.height = 1600.0f;
    d.viewport.znear = 0.0f;
    d.viewport.zfar = 1.0f;
    d.has_scissor = 1;
    d.scissor.x = sx;
    d.scissor.y = sy;
    d.scissor.width = sw;
    d.scissor.height = sh;
    return d;
}

static nvmtl_g1_draw_desc make_solid_fill_draw(void)
{
    nvmtl_g1_draw_desc d;
    memset(&d, 0, sizeof d);
    d.pipeline.archetype = NVMTL_G1_SHADER_SOLID_FILL;
    d.pipeline.wave_size = 32u;
    d.pipeline.blend = NVMTL_G1_BLEND_OPAQUE;
    d.pipeline.color_write_mask = 0xFu;
    d.prim_type = NVMTL_G1_PRIM_TRIANGLE;
    d.indexed = 0;
    d.vertex_or_index_count = 3u;
    d.instance_count = 1u;
    return d;
}

static nvmtl_g1_render_pass_desc make_compositor_pass(const nvmtl_g1_draw_desc *draws, uint32_t n_draws)
{
    nvmtl_g1_render_pass_desc pass;
    memset(&pass, 0, sizeof pass);
    pass.color_attachment_count = 1u;
    pass.color[0].surface = make_iosurface(42u, 2560u, 1600u, 0x000101000000ull, 1);
    pass.color[0].load_action = NVMTL_G1_LOAD_CLEAR;
    pass.color[0].store_action = NVMTL_G1_STORE_STORE;
    pass.color[0].clear_color[3] = 1.0f;
    pass.render_target_width = 2560u;
    pass.render_target_height = 1600u;
    pass.render_target_array_length = 1u;
    pass.draw_count = n_draws;
    pass.draws = draws;
    return pass;
}

/* ---- Test 1: Env Gate & WindowServer Allowlist Safety ----------------------------------------------------------- */

static void test_gate_modes_and_allowlist(void)
{
    nvmtl_g1_gate_config g;

    /* Default unset -> RADV for both normal app and WindowServer */
    nvmtl_g1_parse_gate_env("my_app", NULL, NULL, NULL, 0, &g);
    CHECK(g.effective_mode == NVMTL_G1_BACKEND_RADV, "unset backend defaults to radv");
    CHECK(g.gate_refusal_mask == NVMTL_G1_FB_GATE_DISABLED, "unset gate sets GATE_DISABLED");

    nvmtl_g1_parse_gate_env("WindowServer", NULL, NULL, NULL, 0, &g);
    CHECK(g.effective_mode == NVMTL_G1_BACKEND_RADV, "WindowServer unset defaults to radv");
    CHECK(g.process_critical == 1, "WindowServer flagged critical");

    /* Explicit radv -> RADV */
    nvmtl_g1_parse_gate_env("my_app", "radv", "my_app", NULL, 0, &g);
    CHECK(g.effective_mode == NVMTL_G1_BACKEND_RADV, "explicit radv stays radv");

    /* Case sensitivity & garbage fail closed */
    nvmtl_g1_parse_gate_env("my_app", "Native", NULL, NULL, 0, &g);
    CHECK(g.effective_mode == NVMTL_G1_BACKEND_RADV, "capitalized Native fails closed to radv");
    nvmtl_g1_parse_gate_env("my_app", "1", NULL, NULL, 0, &g);
    CHECK(g.effective_mode == NVMTL_G1_BACKEND_RADV, "numeric 1 fails closed to radv");

    /* WindowServer with NVMTL_RENDER_BACKEND=native WITHOUT allowlist -> MUST STAY RADV */
    nvmtl_g1_parse_gate_env("WindowServer", "native", NULL, NULL, 0, &g);
    CHECK(g.effective_mode == NVMTL_G1_BACKEND_RADV, "WindowServer without allowlist refused");
    CHECK(g.requested_mode == NVMTL_G1_BACKEND_NATIVE, "requested_mode captured as native");

    /* WindowServer with full path /System/.../WindowServer still detected as critical */
    nvmtl_g1_parse_gate_env("/System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer",
                            "native", NULL, NULL, 0, &g);
    CHECK(g.process_critical == 1, "full path WindowServer flagged critical");
    CHECK(g.effective_mode == NVMTL_G1_BACKEND_RADV, "full path WindowServer without allowlist refused");

    /* Other critical system procs refused without explicit allowlist */
    const char *critical[] = { "loginwindow", "CoreDisplay", "Dock", "WindowManager", NULL, "" };
    for (size_t i = 0; i < sizeof(critical) / sizeof(critical[0]); i++) {
        nvmtl_g1_parse_gate_env(critical[i], "native", NULL, NULL, 0, &g);
        CHECK(g.effective_mode == NVMTL_G1_BACKEND_RADV, "critical/unknown proc refused without allowlist");
    }

    /* Wildcard allowlist tokens MUST be rejected fail-closed even for WindowServer or test apps */
    const char *bad_lists[] = { "*", "all", "ALL", "1", "WindowServer,*", "test_app,all", "Window*" };
    for (size_t i = 0; i < sizeof(bad_lists) / sizeof(bad_lists[0]); i++) {
        nvmtl_g1_parse_gate_env("WindowServer", "native", bad_lists[i], NULL, 0, &g);
        CHECK(g.allowlist_invalid == 1, "wildcard allowlist flagged invalid");
        CHECK(g.effective_mode == NVMTL_G1_BACKEND_RADV, "wildcard allowlist forces radv");
    }

    /* WindowServer explicitly allowlisted in native and shadow modes */
    nvmtl_g1_parse_gate_env("WindowServer", "shadow", "test_g1_app, WindowServer", NULL, 0, &g);
    CHECK(g.effective_mode == NVMTL_G1_BACKEND_SHADOW, "explicitly allowlisted WindowServer enters shadow");
    CHECK(g.process_allowed == 1 && g.n_allowed_procs == 2u, "allowlist parsed 2 procs");

    nvmtl_g1_parse_gate_env("WindowServer", "native", "WindowServer", NULL, 1, &g);
    CHECK(g.effective_mode == NVMTL_G1_BACKEND_NATIVE, "explicitly allowlisted WindowServer enters native");
    CHECK(g.allow_g1b == 1, "allow_g1b propagated");

    /* Kill switch overrides everything */
    nvmtl_g1_parse_gate_env("WindowServer", "native", "WindowServer", "1", 1, &g);
    CHECK(g.kill_switch_active == 1, "kill switch active");
    CHECK(g.effective_mode == NVMTL_G1_BACKEND_RADV, "kill switch forces radv");

    /* Non-critical test harness: allowed when no allowlist, or when listed; rejected when allowlist excludes it */
    nvmtl_g1_parse_gate_env("native_render_g1_harness", "native", NULL, NULL, 0, &g);
    CHECK(g.effective_mode == NVMTL_G1_BACKEND_NATIVE, "test harness allowed without allowlist");

    nvmtl_g1_parse_gate_env("native_render_g1_harness", "native", "other_app", NULL, 0, &g);
    CHECK(g.effective_mode == NVMTL_G1_BACKEND_RADV, "test harness rejected when excluded by allowlist");
}

/* ---- Test 2: Eligible Compositor Passes (Single & Multi-Layer G1a + G1b + Shadow) ------------------------------- */

static void test_eligible_compositor_passes(void)
{
    nvmtl_g1_gate_config gate_g1a, gate_g1b, gate_shadow;
    nvmtl_g1_parse_gate_env("WindowServer", "native", "WindowServer", NULL, 0, &gate_g1a);
    nvmtl_g1_parse_gate_env("WindowServer", "native", "WindowServer", NULL, 1, &gate_g1b);
    nvmtl_g1_parse_gate_env("WindowServer", "shadow", "WindowServer", NULL, 0, &gate_shadow);

    /* Multi-layer WindowServer pass: background solid fill + 3 premul textured window quads with scissor */
    nvmtl_g1_draw_desc draws[4];
    draws[0] = make_solid_fill_draw();
    draws[1] = make_textured_quad_draw(101u, 0x000102000000ull, NVMTL_G1_BLEND_PREMUL_SRCOVER, 0u, 0u, 1280u, 800u);
    draws[2] = make_textured_quad_draw(102u, 0x000103000000ull, NVMTL_G1_BLEND_PREMUL_SRCOVER, 400u, 200u, 1000u, 700u);
    draws[3] = make_textured_quad_draw(103u, 0x000104000000ull, NVMTL_G1_BLEND_SRC_ALPHA_OVER, 0u, 0u, 2560u, 48u);

    nvmtl_g1_render_pass_desc pass = make_compositor_pass(draws, 4u);
    nvmtl_g1_pass_verdict v;
    nvmtl_g1_classify_pass(&gate_g1a, &pass, &v);

    CHECK(v.eligible == 1, "multi-layer premul BGRA8 compositor pass eligible");
    CHECK(v.execute_native == 1, "executes native in NATIVE mode");
    CHECK(v.required_tier == NVMTL_G1_TIER_G1A, "classified as G1a tier");
    CHECK(v.fallback_mask == NVMTL_G1_FB_NONE, "zero fallback bits");
    CHECK(v.eligible_draws == 4u && v.g1a_draws == 4u && v.g1b_draws == 0u, "4/4 G1a draws counted");
    CHECK(v.requires_clear_draw == 1, "LOAD_CLEAR flags clear draw");
    CHECK(v.first_bad_draw == UINT32_MAX, "no bad draw index");

    /* Shadow mode: eligible == 1, execute_native == 0 */
    nvmtl_g1_classify_pass(&gate_shadow, &pass, &v);
    CHECK(v.eligible == 1 && v.execute_native == 0, "shadow mode qualifies pass without executing native");

    /* Clear-only pass (0 draws + LOAD_CLEAR) is eligible on G1a */
    nvmtl_g1_render_pass_desc clear_only = make_compositor_pass(NULL, 0u);
    nvmtl_g1_classify_pass(&gate_g1a, &clear_only, &v);
    CHECK(v.eligible == 1 && v.execute_native == 1 && v.requires_clear_draw == 1, "clear-only pass eligible");

    /* G1b pass: BGR10A2Unorm display target + rounded-rect clip + Gaussian blur + AIR->NIR GFX shader */
    nvmtl_g1_draw_desc g1b_draws[3];
    g1b_draws[0] = make_textured_quad_draw(201u, 0x000105000000ull, NVMTL_G1_BLEND_PREMUL_SRCOVER, 0u, 0u, 2560u, 1600u);
    g1b_draws[0].pipeline.archetype = NVMTL_G1_SHADER_ROUNDED_RECT_CLIP;
    g1b_draws[1] = make_textured_quad_draw(202u, 0x000106000000ull, NVMTL_G1_BLEND_CONST_ALPHA_OVER, 100u, 100u, 800u, 600u);
    g1b_draws[1].pipeline.archetype = NVMTL_G1_SHADER_GAUSSIAN_BLUR;
    g1b_draws[1].pipeline.uses_blend_color = 1;
    g1b_draws[1].blend_color[3] = 0.85f;
    g1b_draws[2] = make_textured_quad_draw(203u, 0x000107000000ull, NVMTL_G1_BLEND_PREMUL_SRCOVER, 0u, 0u, 2560u, 1600u);
    g1b_draws[2].pipeline.archetype = NVMTL_G1_SHADER_AIR_NIR_GFX;
    g1b_draws[2].pipeline.vs_isa_va = 0x000100100000ull;
    g1b_draws[2].pipeline.ps_isa_va = 0x000100101000ull;

    nvmtl_g1_render_pass_desc pass_g1b = make_compositor_pass(g1b_draws, 3u);
    pass_g1b.color[0].surface.format = NVMTL_G1_FMT_BGR10A2_UNORM;

    /* Rejected under G1a-only gate */
    nvmtl_g1_classify_pass(&gate_g1a, &pass_g1b, &v);
    CHECK(v.eligible == 0 && v.execute_native == 0, "G1b pass refused when allow_g1b == 0");
    CHECK((v.fallback_mask & NVMTL_G1_FB_UNSUPPORTED_FMT) != 0, "BGR10A2 refused without G1b");
    CHECK((v.fallback_mask & NVMTL_G1_FB_UNSUPPORTED_SHADER) != 0, "G1b shaders refused without G1b");
    CHECK((v.fallback_mask & NVMTL_G1_FB_UNSUPPORTED_BLEND) != 0, "const-alpha blend refused without G1b");

    /* Accepted under G1b gate */
    nvmtl_g1_classify_pass(&gate_g1b, &pass_g1b, &v);
    CHECK(v.eligible == 1 && v.execute_native == 1, "G1b pass accepted when allow_g1b == 1");
    CHECK(v.required_tier == NVMTL_G1_TIER_G1B, "classified as G1b tier");
    CHECK(v.g1b_draws == 3u, "all 3 draws accounted as G1b");

    /* Batch planner estimate on 4-draw G1a pass */
    nvmtl_g1_classify_pass(&gate_g1a, &pass, &v);
    nvmtl_g1_batch_plan batch;
    CHECK(nvmtl_g1_plan_batch(&pass, &v, &batch) == 0, "batch planner succeeds");
    CHECK(batch.total_draws == 4u, "batch total_draws == 4");
    CHECK(batch.pipeline_switches == 3u, "batch coalesces draws[1] and draws[2] identical pipeline+blend");
    CHECK(batch.scissor_switches == 3u, "3 distinct scissor rects");
    CHECK(batch.texture_rebinds == 3u, "3 distinct textures");
    CHECK(batch.unique_surfaces == 4u, "1 RT + 3 source textures = 4 unique surfaces");
    CHECK(batch.estimated_ib_dwords > 400u, "estimated IB size realistic");
    CHECK(batch.estimated_set0_bytes == 192u, "3 textured draws * 64B aligned Set-0 slice");
}

/* ---- Test 3: Every Single Fail-Closed Fallback Reason Individually & Combined ----------------------------------- */

static void test_all_fallback_reasons(void)
{
    nvmtl_g1_gate_config gate;
    nvmtl_g1_parse_gate_env("WindowServer", "native", "WindowServer", NULL, 0, &gate);
    nvmtl_g1_pass_verdict v;

    /* 0. GATE_DISABLED */
    {
        nvmtl_g1_gate_config radv_gate;
        nvmtl_g1_parse_gate_env("WindowServer", "radv", "WindowServer", NULL, 0, &radv_gate);
        nvmtl_g1_draw_desc d = make_solid_fill_draw();
        nvmtl_g1_render_pass_desc p = make_compositor_pass(&d, 1u);
        nvmtl_g1_classify_pass(&radv_gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_GATE_DISABLED), "FB_GATE_DISABLED");
    }

    /* 1. NULL_OR_MALFORMED */
    {
        nvmtl_g1_classify_pass(&gate, NULL, &v);
        CHECK(!v.eligible && (v.fallback_mask & NVMTL_G1_FB_NULL_OR_MALFORMED), "FB_NULL_OR_MALFORMED (null pass)");

        nvmtl_g1_render_pass_desc p = make_compositor_pass(NULL, 0u);
        p.color[0].load_action = NVMTL_G1_LOAD_LOAD; /* 0 draws without clear */
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask & NVMTL_G1_FB_NULL_OR_MALFORMED), "FB_NULL_OR_MALFORMED (empty load pass)");
    }

    /* 2. MULTI_COLOR_ATTACH */
    {
        nvmtl_g1_draw_desc d = make_solid_fill_draw();
        nvmtl_g1_render_pass_desc p = make_compositor_pass(&d, 1u);
        p.color_attachment_count = 2u;
        p.color[1] = p.color[0];
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_MULTI_COLOR_ATTACH), "FB_MULTI_COLOR_ATTACH");
    }

    /* 3. MSAA (sample_count=4, resolveTexture, custom sample positions) */
    {
        nvmtl_g1_draw_desc d = make_solid_fill_draw();
        nvmtl_g1_render_pass_desc p = make_compositor_pass(&d, 1u);
        p.color[0].surface.sample_count = 4u;
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_MSAA), "FB_MSAA (sampleCount=4)");

        p = make_compositor_pass(&d, 1u);
        p.color[0].has_resolve_texture = 1;
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_MSAA), "FB_MSAA (resolveTexture)");

        p = make_compositor_pass(&d, 1u);
        p.has_custom_sample_positions = 1;
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_MSAA), "FB_MSAA (custom sample positions)");
    }

    /* 4. DEPTH_STENCIL (pass attachment + pipeline test/stencil) */
    {
        nvmtl_g1_draw_desc d = make_solid_fill_draw();
        nvmtl_g1_render_pass_desc p = make_compositor_pass(&d, 1u);
        p.has_depth_attachment = 1;
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_DEPTH_STENCIL), "FB_DEPTH_STENCIL (pass)");

        p = make_compositor_pass(&d, 1u);
        d.pipeline.uses_stencil = 1;
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_DEPTH_STENCIL), "FB_DEPTH_STENCIL (pipeline)");
    }

    /* 5. TILED_SURFACE (optimal tiled RT or private-copy sampled texture) */
    {
        nvmtl_g1_draw_desc d = make_solid_fill_draw();
        nvmtl_g1_render_pass_desc p = make_compositor_pass(&d, 1u);
        p.color[0].surface.tiling = NVMTL_G1_TILING_OPTIMAL_TILED;
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_TILED_SURFACE), "FB_TILED_SURFACE (RT)");

        nvmtl_g1_draw_desc td = make_textured_quad_draw(50u, 0x000108000000ull, NVMTL_G1_BLEND_OPAQUE, 0, 0, 100, 100);
        td.frag_textures[0].tiling = NVMTL_G1_TILING_PRIVATE_COPY;
        p = make_compositor_pass(&td, 1u);
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_TILED_SURFACE), "FB_TILED_SURFACE (sampled tex)");
    }

    /* 6. UNSUPPORTED_FMT */
    {
        nvmtl_g1_draw_desc d = make_solid_fill_draw();
        nvmtl_g1_render_pass_desc p = make_compositor_pass(&d, 1u);
        p.color[0].surface.format = NVMTL_G1_FMT_OTHER;
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_UNSUPPORTED_FMT), "FB_UNSUPPORTED_FMT");
    }

    /* 7. UNSUPPORTED_LOAD_STORE */
    {
        nvmtl_g1_draw_desc d = make_solid_fill_draw();
        nvmtl_g1_render_pass_desc p = make_compositor_pass(&d, 1u);
        p.color[0].store_action = NVMTL_G1_STORE_MULTISAMPLE_RESOLVE;
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_UNSUPPORTED_LOAD_STORE), "FB_UNSUPPORTED_LOAD_STORE");
    }

    /* 8. UNSUPPORTED_LAYOUT (pitch unaligned, mip > 0, array > 1, alloc_bytes too small) */
    {
        nvmtl_g1_draw_desc d = make_solid_fill_draw();
        nvmtl_g1_render_pass_desc p = make_compositor_pass(&d, 1u);
        p.color[0].surface.row_pitch_bytes += 64u; /* Not 256B aligned */
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_UNSUPPORTED_LAYOUT), "FB_UNSUPPORTED_LAYOUT (pitch)");

        p = make_compositor_pass(&d, 1u);
        p.color[0].surface.mip_level = 1u;
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_UNSUPPORTED_LAYOUT), "FB_UNSUPPORTED_LAYOUT (mip)");

        p = make_compositor_pass(&d, 1u);
        p.color[0].surface.alloc_bytes -= 4096u;
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_UNSUPPORTED_LAYOUT), "FB_UNSUPPORTED_LAYOUT (alloc OOB)");
    }

    /* 9. NO_VMIDB_VA & 10. VMID_A_POISON */
    {
        nvmtl_g1_draw_desc d = make_solid_fill_draw();
        nvmtl_g1_render_pass_desc p = make_compositor_pass(&d, 1u);
        p.color[0].surface.vmid_b_va = 0ull;
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_NO_VMIDB_VA), "FB_NO_VMIDB_VA");

        p = make_compositor_pass(&d, 1u);
        p.color[0].surface.vmid_b_va = p.color[0].surface.vmid_a_va; /* VMID A address leaked */
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_VMID_A_POISON), "FB_VMID_A_POISON");
    }

    /* 11. UNSUPPORTED_SHADER */
    {
        nvmtl_g1_draw_desc d = make_solid_fill_draw();
        d.pipeline.archetype = NVMTL_G1_SHADER_UNSUPPORTED;
        nvmtl_g1_render_pass_desc p = make_compositor_pass(&d, 1u);
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_UNSUPPORTED_SHADER), "FB_UNSUPPORTED_SHADER");
    }

    /* 12. UNSUPPORTED_BLEND (dual-src, partial write mask) */
    {
        nvmtl_g1_draw_desc d = make_solid_fill_draw();
        d.pipeline.blend = NVMTL_G1_BLEND_DUAL_SRC;
        nvmtl_g1_render_pass_desc p = make_compositor_pass(&d, 1u);
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_UNSUPPORTED_BLEND), "FB_UNSUPPORTED_BLEND (dual-src)");

        d = make_solid_fill_draw();
        d.pipeline.color_write_mask = 0x7u; /* RGB only */
        p = make_compositor_pass(&d, 1u);
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_UNSUPPORTED_BLEND), "FB_UNSUPPORTED_BLEND (writeMask)");
    }

    /* 13. UNSUPPORTED_SAMPLER */
    {
        nvmtl_g1_draw_desc d = make_textured_quad_draw(60u, 0x000109000000ull, NVMTL_G1_BLEND_OPAQUE, 0, 0, 64, 64);
        d.frag_samplers[0].max_anisotropy = 4u;
        nvmtl_g1_render_pass_desc p = make_compositor_pass(&d, 1u);
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_UNSUPPORTED_SAMPLER), "FB_UNSUPPORTED_SAMPLER (aniso)");

        d = make_textured_quad_draw(60u, 0x000109000000ull, NVMTL_G1_BLEND_OPAQUE, 0, 0, 64, 64);
        d.frag_samplers[0].compare_enable = 1;
        p = make_compositor_pass(&d, 1u);
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_UNSUPPORTED_SAMPLER), "FB_UNSUPPORTED_SAMPLER (compare)");
    }

    /* 14. UNSUPPORTED_PRIMITIVE (indirect, line strip, instancing in G1a) */
    {
        nvmtl_g1_draw_desc d = make_solid_fill_draw();
        d.indirect = 1;
        nvmtl_g1_render_pass_desc p = make_compositor_pass(&d, 1u);
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_UNSUPPORTED_PRIMITIVE), "FB_UNSUPPORTED_PRIMITIVE (indirect)");

        d = make_solid_fill_draw();
        d.prim_type = NVMTL_G1_PRIM_LINE_STRIP;
        p = make_compositor_pass(&d, 1u);
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_UNSUPPORTED_PRIMITIVE), "FB_UNSUPPORTED_PRIMITIVE (line)");
    }

    /* 15. UNSUPPORTED_RASTER (line fill, NaN viewport) */
    {
        nvmtl_g1_draw_desc d = make_solid_fill_draw();
        d.line_fill_mode = 1;
        nvmtl_g1_render_pass_desc p = make_compositor_pass(&d, 1u);
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_UNSUPPORTED_RASTER), "FB_UNSUPPORTED_RASTER (line fill)");

        d = make_solid_fill_draw();
        d.has_viewport = 1;
        d.viewport.width = NAN;
        d.viewport.height = 100.0f;
        p = make_compositor_pass(&d, 1u);
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_UNSUPPORTED_RASTER), "FB_UNSUPPORTED_RASTER (NaN vp)");
    }

    /* 16. FRAMEBUFFER_FETCH */
    {
        nvmtl_g1_draw_desc d = make_solid_fill_draw();
        d.pipeline.uses_fbfetch = 1;
        nvmtl_g1_render_pass_desc p = make_compositor_pass(&d, 1u);
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_FRAMEBUFFER_FETCH), "FB_FRAMEBUFFER_FETCH");
    }

    /* 17. STORAGE_TEX_WRITE */
    {
        nvmtl_g1_draw_desc d = make_solid_fill_draw();
        d.pipeline.uses_storage_write = 1;
        nvmtl_g1_render_pass_desc p = make_compositor_pass(&d, 1u);
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_STORAGE_TEX_WRITE), "FB_STORAGE_TEX_WRITE");
    }

    /* 18. VISIBILITY_OR_QUERY */
    {
        nvmtl_g1_draw_desc d = make_solid_fill_draw();
        nvmtl_g1_render_pass_desc p = make_compositor_pass(&d, 1u);
        p.has_visibility_query = 1;
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_VISIBILITY_OR_QUERY), "FB_VISIBILITY_OR_QUERY");
    }

    /* 19. SURFSHARE_UNBOUND */
    {
        nvmtl_g1_draw_desc d = make_solid_fill_draw();
        nvmtl_g1_render_pass_desc p = make_compositor_pass(&d, 1u);
        p.color[0].surface.surfshare_bound = 0;
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_SURFSHARE_UNBOUND), "FB_SURFSHARE_UNBOUND");
    }

    /* 20. WAVE64_INTERLOCK */
    {
        nvmtl_g1_draw_desc d = make_solid_fill_draw();
        d.pipeline.wave_size = 64u;
        nvmtl_g1_render_pass_desc p = make_compositor_pass(&d, 1u);
        nvmtl_g1_classify_pass(&gate, &p, &v);
        CHECK(!v.eligible && (v.fallback_mask == NVMTL_G1_FB_WAVE64_INTERLOCK), "FB_WAVE64_INTERLOCK");
    }

    /* Combined multi-reason failure + first_bad_draw + human-readable formatter */
    {
        nvmtl_g1_draw_desc draws[2];
        draws[0] = make_solid_fill_draw(); /* eligible */
        draws[1] = make_textured_quad_draw(77u, 0ull, NVMTL_G1_BLEND_DUAL_SRC, 0, 0, 100, 100);
        draws[1].pipeline.wave_size = 64u;
        draws[1].pipeline.uses_fbfetch = 1;
        nvmtl_g1_render_pass_desc p = make_compositor_pass(draws, 2u);
        p.has_depth_attachment = 1;
        nvmtl_g1_classify_pass(&gate, &p, &v);

        const uint64_t expected = NVMTL_G1_FB_DEPTH_STENCIL |
                                  NVMTL_G1_FB_NO_VMIDB_VA |
                                  NVMTL_G1_FB_UNSUPPORTED_BLEND |
                                  NVMTL_G1_FB_WAVE64_INTERLOCK |
                                  NVMTL_G1_FB_FRAMEBUFFER_FETCH;
        CHECK(!v.eligible && !v.execute_native, "combined failure falls back");
        CHECK(v.fallback_mask == expected, "combined fallback bitmask exact");
        CHECK(v.first_bad_draw == 1u && v.eligible_draws == 1u, "first_bad_draw == 1, eligible_draws == 1");

        char buf[256];
        size_t len = nvmtl_g1_format_fallback_mask(v.fallback_mask, buf, sizeof buf);
        CHECK(len > 0 && strstr(buf, "depth_stencil") && strstr(buf, "no_vmidb_va") &&
              strstr(buf, "unsupported_blend") && strstr(buf, "framebuffer_fetch") &&
              strstr(buf, "wave64_interlock"),
              "fallback mask formatter names all reasons");
    }
}

/* ---- Test 4: Barrier Planning (RAW Hazard, RADV<->Native Handoff, PhxAccel Present Fence) ----------------------- */

static void test_barrier_planning_and_telemetry(void)
{
    nvmtl_g1_gate_config gate;
    nvmtl_g1_parse_gate_env("WindowServer", "native", "WindowServer", NULL, 1, &gate);

    /* Pass with:
     *   - Prior RADV encoder in same CB (needs RADV->Native drain)
     *   - Draw 0: writes display target IOSurface 42
     *   - Draw 1: samples IOSurface 42 (inter-draw RAW hazard!)
     *   - Draw 2: constant blend color A
     *   - Draw 3: constant blend color B (inter-draw PS_PARTIAL_FLUSH)
     *   - Following RADV encoder in same CB (needs Native->RADV handoff)
     *   - Display target stored (needs PhxAccel present fence handoff)
     */
    nvmtl_g1_draw_desc draws[4];
    draws[0] = make_solid_fill_draw();
    draws[1] = make_textured_quad_draw(42u, 0x000101000000ull, NVMTL_G1_BLEND_PREMUL_SRCOVER, 0, 0, 2560, 1600);
    draws[2] = make_textured_quad_draw(99u, 0x00010A000000ull, NVMTL_G1_BLEND_CONST_ALPHA_OVER, 0, 0, 500, 500);
    draws[2].pipeline.uses_blend_color = 1;
    draws[2].blend_color[3] = 0.5f;
    draws[3] = make_textured_quad_draw(99u, 0x00010A000000ull, NVMTL_G1_BLEND_CONST_ALPHA_OVER, 0, 0, 500, 500);
    draws[3].pipeline.uses_blend_color = 1;
    draws[3].blend_color[3] = 0.9f;

    nvmtl_g1_render_pass_desc pass = make_compositor_pass(draws, 4u);
    pass.has_prior_radv_encoder_in_cb = 1;
    pass.has_following_radv_encoder_in_cb = 1;

    nvmtl_g1_pass_verdict v;
    nvmtl_g1_classify_pass(&gate, &pass, &v);
    CHECK(v.eligible == 1 && v.execute_native == 1, "barrier test pass eligible");

    nvmtl_g1_barrier_plan bp;
    CHECK(nvmtl_g1_plan_barriers(&pass, &v, &bp) == 0, "barrier planner succeeds");
    CHECK(bp.needs_radv_drain_before == 1, "RADV->Native drain planned");
    CHECK(bp.needs_radv_drain_after == 1, "Native->RADV handoff planned");
    CHECK(bp.needs_present_handoff == 1, "PhxAccel present fence handoff planned");
    CHECK(bp.present_surface_id == 42u && bp.present_generation == 7u, "present surface/generation captured");
    CHECK(bp.inter_draw_raw_hazards == 1u, "exact 1 inter-draw RAW hazard detected");

    /* Verify exact ordered sequence of 7 barriers */
    CHECK(bp.count == 7u, "7 planned barrier ops in exact order");
    CHECK(bp.ops[0].kind == NVMTL_G1_BARRIER_RADV_TO_NATIVE_DRAIN && bp.ops[0].before_draw_index == -1,
          "op 0: pre-pass RADV->Native drain");
    CHECK(bp.ops[1].kind == NVMTL_G1_BARRIER_PRE_PASS_ACQUIRE_MEM && bp.ops[1].before_draw_index == -1,
          "op 1: pre-pass ACQUIRE_MEM");
    CHECK(bp.ops[2].kind == NVMTL_G1_BARRIER_INTER_DRAW_CB_GL2_RAW && bp.ops[2].before_draw_index == 1,
          "op 2: inter-draw RAW CB+GL2 flush before draw 1");
    CHECK(bp.ops[3].kind == NVMTL_G1_BARRIER_INTER_DRAW_PS_FLUSH && bp.ops[3].before_draw_index == 3,
          "op 3: inter-draw PS_PARTIAL_FLUSH before draw 3");
    CHECK(bp.ops[4].kind == NVMTL_G1_BARRIER_POST_PASS_CB_RELEASE && bp.ops[4].before_draw_index == 4,
          "op 4: post-pass CB+GL2 RELEASE_MEM");
    CHECK(bp.ops[5].kind == NVMTL_G1_BARRIER_NATIVE_TO_RADV_HANDOFF && bp.ops[5].before_draw_index == 4,
          "op 5: post-pass Native->RADV handoff");
    CHECK(bp.ops[6].kind == NVMTL_G1_BARRIER_PHXACCEL_PRESENT_FENCE && bp.ops[6].before_draw_index == 4,
          "op 6: post-pass PhxAccel present fence");

    /* Owner-triggered RADV->Native drain when a sampled texture was last written by RADV */
    nvmtl_g1_draw_desc d_radv_tex = make_textured_quad_draw(88u, 0x00010B000000ull, NVMTL_G1_BLEND_OPAQUE, 0, 0, 256, 256);
    d_radv_tex.frag_textures[0].last_owner = NVMTL_G1_OWNER_RADV;
    nvmtl_g1_render_pass_desc p_radv_tex = make_compositor_pass(&d_radv_tex, 1u);
    p_radv_tex.color[0].surface.is_display_target = 0;
    nvmtl_g1_classify_pass(&gate, &p_radv_tex, &v);
    nvmtl_g1_barrier_plan bp2;
    CHECK(nvmtl_g1_plan_barriers(&p_radv_tex, &v, &bp2) == 0, "owner-driven barrier plan succeeds");
    CHECK(bp2.needs_radv_drain_before == 1, "RADV-owned sampled texture triggers RADV->Native drain");
    CHECK(bp2.needs_radv_drain_after == 0 && bp2.needs_present_handoff == 0, "offscreen pass omits present/RADV-after");

    /* Telemetry accumulation across native, shadow, and fallback passes */
    nvmtl_g1_telemetry tel;
    nvmtl_g1_telemetry_reset(&tel);
    nvmtl_g1_classify_pass(&gate, &pass, &v);
    nvmtl_g1_telemetry_record(&tel, &v, &bp);

    nvmtl_g1_gate_config shadow_gate;
    nvmtl_g1_parse_gate_env("WindowServer", "shadow", "WindowServer", NULL, 0, &shadow_gate);
    nvmtl_g1_draw_desc d_simple = make_solid_fill_draw();
    nvmtl_g1_render_pass_desc p_simple = make_compositor_pass(&d_simple, 1u);
    nvmtl_g1_classify_pass(&shadow_gate, &p_simple, &v);
    nvmtl_g1_telemetry_record(&tel, &v, NULL);

    p_simple.has_depth_attachment = 1;
    nvmtl_g1_classify_pass(&gate, &p_simple, &v);
    nvmtl_g1_telemetry_record(&tel, &v, NULL);

    CHECK(tel.passes_total == 3u, "telemetry recorded 3 passes");
    CHECK(tel.passes_native_ok == 1u, "1 native pass");
    CHECK(tel.passes_shadow_eligible == 1u, "1 shadow-eligible pass");
    CHECK(tel.passes_fallback == 1u, "1 fallback pass");
    CHECK(tel.passes_tier_g1a == 1u && tel.passes_tier_g1b == 1u, "tier breakdown 1 G1a + 1 G1b");
    CHECK(tel.fallback_reason_hist[NVMTL_G1_FB_BIT_DEPTH_STENCIL] == 1u, "histogram recorded depth_stencil");
    CHECK(tel.barriers_inter_draw_raw == 1u && tel.barriers_present_handoff == 1u && tel.barriers_radv_handoff == 2u,
          "barrier telemetry counters exact");

    /* Refusal on ineligible pass passed to barrier/batch planner */
    CHECK(nvmtl_g1_plan_barriers(&p_simple, &v, &bp2) == -1, "barrier planner refuses ineligible pass");
    nvmtl_g1_batch_plan batch_bad;
    CHECK(nvmtl_g1_plan_batch(&p_simple, &v, &batch_bad) == -1, "batch planner refuses ineligible pass");

    /* Helper name & format coverage */
    CHECK(strcmp(nvmtl_g1_backend_mode_name(NVMTL_G1_BACKEND_NATIVE), "native") == 0, "backend name native");
    CHECK(strcmp(nvmtl_g1_tier_name(NVMTL_G1_TIER_G1A), "g1a") == 0, "tier name g1a");
    CHECK(strcmp(nvmtl_g1_tier_name(NVMTL_G1_TIER_G1B), "g1b") == 0, "tier name g1b");
    CHECK(strcmp(nvmtl_g1_format_name(NVMTL_G1_FMT_BGR10A2_UNORM), "BGR10A2Unorm") == 0, "format name BGR10A2");
    CHECK(strcmp(nvmtl_g1_barrier_kind_name(NVMTL_G1_BARRIER_PHXACCEL_PRESENT_FENCE), "phxaccel_present_fence") == 0,
          "barrier name present fence");
    CHECK(strcmp(nvmtl_g1_shader_archetype_name(NVMTL_G1_SHADER_ROUNDED_RECT_CLIP), "rounded_rect_clip") == 0,
          "shader name rounded_rect_clip");
    CHECK(nvmtl_g1_format_bpp(NVMTL_G1_FMT_RGBA16_FLOAT) == 8u, "RGBA16Float bpp == 8");
    CHECK(nvmtl_g1_format_bpp(NVMTL_G1_FMT_A8_UNORM) == 1u, "A8Unorm bpp == 1");
    CHECK(nvmtl_g1_format_supported_rt(NVMTL_G1_FMT_A8_UNORM, NULL) == 0, "A8Unorm not RT-eligible in G1");
    CHECK(nvmtl_g1_format_supported_sampled(NVMTL_G1_FMT_A8_UNORM, NULL) == 1, "A8Unorm sampled-eligible in G1a");

    /* Buffer truncation safety for fallback mask formatter */
    char tiny[12];
    size_t tlen = nvmtl_g1_format_fallback_mask(NVMTL_G1_FB_MSAA | NVMTL_G1_FB_DEPTH_STENCIL, tiny, sizeof tiny);
    CHECK(tlen < sizeof tiny && tiny[tlen] == '\0', "tiny buffer NUL-terminated safely");

    char none_buf[16];
    nvmtl_g1_format_fallback_mask(NVMTL_G1_FB_NONE, none_buf, sizeof none_buf);
    CHECK(strcmp(none_buf, "none") == 0, "empty fallback mask formats as none");
}

int main(void)
{
    test_gate_modes_and_allowlist();
    test_eligible_compositor_passes();
    test_all_fallback_reasons();
    test_barrier_planning_and_telemetry();

    printf("test_native_render_g1_plan: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
