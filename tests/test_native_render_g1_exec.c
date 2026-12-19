/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * tests/test_native_render_g1_exec.c - Comprehensive Offline ASan+UBSan Unit Test Suite
 * & Shadow WindowServer Frame Replay Simulator for Native Render G1a/G1b PM4 Executor
 * (Item 148).
 *
 * Strictly 100% offline: ZERO IOKit calls, ZERO GPU submissions, ZERO live system mutations.
 */
#include "nvmtl_native_render_g1_exec.h"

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

/* ---- Test Fixture Builders --------------------------------------------------------------------------------------- */

#define TEST_ATTR_RING_VA    0xFFFF800000100000ull
#define TEST_ATTR_RING_BYTES NVMTL_G1_ATTR_RING_DEFAULT_BYTES /* 768 KiB */
#define TEST_SCRATCH_VA      0x000100400000ull
#define TEST_SCRATCH_BYTES   (1024u * 1024u) /* 1 MiB >= 384 waves * 2304 B */
#define TEST_VS_ISA_VA       0x000100010000ull
#define TEST_SOLID_PS_VA     0x000100011000ull
#define TEST_TEX_PS_VA       0x000100012000ull
#define TEST_RRECT_PS_VA     0x000100013000ull
#define TEST_CUSTOM_VS_VA    0x000100014000ull
#define TEST_CUSTOM_PS_VA    0x000100015000ull
#define TEST_FENCE_VA        0x0001000F0000ull
#define TEST_UBO_VA          0x000100080000ull
#define TEST_SET0_VA         0xFFFF800000400000ull

static nvmtl_g1_gate_config make_gate(const char *mode, int allow_g1b)
{
    nvmtl_g1_gate_config g;
    nvmtl_g1_parse_gate_env("WindowServer", mode, "WindowServer", NULL, allow_g1b, &g);
    return g;
}

static nvmtl_g1_exec_shader_set make_phase9_shaders(void)
{
    nvmtl_g1_exec_shader_set sh;
    memset(&sh, 0, sizeof sh);
    nvmtl_g1_exec_init_phase9_quad_vs(&sh.quad_vs, TEST_VS_ISA_VA);
    nvmtl_g1_exec_init_phase9_solid_ps(&sh.solid_ps, TEST_SOLID_PS_VA);
    nvmtl_g1_exec_init_phase9_textured_ps(&sh.textured_ps, TEST_TEX_PS_VA);
    nvmtl_g1_exec_init_phase9_rounded_rect_ps(&sh.rounded_rect_ps, TEST_RRECT_PS_VA);
    nvmtl_g1_exec_init_phase9_quad_vs(&sh.custom_vs, TEST_CUSTOM_VS_VA);
    nvmtl_g1_exec_init_phase9_textured_ps(&sh.custom_ps, TEST_CUSTOM_PS_VA);
    return sh;
}

static nvmtl_g1_surface_desc make_surface(uint32_t sid, uint32_t w, uint32_t h,
                                          nvmtl_g1_pixel_format fmt,
                                          uint64_t vmid_b_va, int is_display)
{
    nvmtl_g1_surface_desc s;
    memset(&s, 0, sizeof s);
    uint32_t bpp = nvmtl_g1_format_bpp(fmt);
    if (bpp == 0u) bpp = 4u;
    s.surface_id = sid;
    s.plane = 0u;
    s.generation = is_display ? 9u : 0u;
    s.vmid_b_va = vmid_b_va;
    s.vmid_a_va = vmid_b_va + 0x0010000000ull; /* Distinct VMID A VA */
    s.width = w;
    s.height = h;
    s.row_pitch_bytes = ((w * bpp) + 255u) & ~255u;
    s.alloc_bytes = (uint64_t)s.row_pitch_bytes * (uint64_t)h;
    s.mip_level = 0u;
    s.slice = 0u;
    s.mip_count = 1u;
    s.array_length = 1u;
    s.sample_count = 1u;
    s.format = fmt;
    s.tiling = NVMTL_G1_TILING_LINEAR_IOSURFACE;
    s.tex_type = NVMTL_G1_TEX_2D;
    s.last_owner = NVMTL_G1_OWNER_NATIVE;
    s.is_iosurface = 1;
    s.is_display_target = is_display;
    s.surfshare_bound = is_display ? 1 : 0;
    return s;
}

static nvmtl_g1_sampler_desc make_sampler(nvmtl_g1_filter flt, nvmtl_g1_wrap wrap)
{
    nvmtl_g1_sampler_desc s;
    memset(&s, 0, sizeof s);
    s.min_filter = flt;
    s.mag_filter = flt;
    s.address_u = wrap;
    s.address_v = wrap;
    s.max_anisotropy = 1u;
    return s;
}

static nvmtl_g1_draw_desc make_solid_draw(nvmtl_g1_blend_kind blend,
                                          uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh)
{
    nvmtl_g1_draw_desc d;
    memset(&d, 0, sizeof d);
    d.pipeline.archetype = NVMTL_G1_SHADER_SOLID_FILL;
    d.pipeline.wave_size = 32u;
    d.pipeline.blend = blend;
    d.pipeline.color_write_mask = 0xFu;
    d.prim_type = NVMTL_G1_PRIM_TRIANGLE;
    d.vertex_or_index_count = 6u;
    d.instance_count = 1u;
    d.has_scissor = (sw > 0u && sh > 0u) ? 1 : 0;
    d.scissor.x = sx;
    d.scissor.y = sy;
    d.scissor.width = sw;
    d.scissor.height = sh;
    return d;
}

static nvmtl_g1_draw_desc make_textured_draw(uint32_t tex_sid, uint64_t tex_va,
                                             nvmtl_g1_pixel_format fmt,
                                             nvmtl_g1_blend_kind blend,
                                             nvmtl_g1_filter flt,
                                             uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh)
{
    nvmtl_g1_draw_desc d;
    memset(&d, 0, sizeof d);
    d.pipeline.archetype = NVMTL_G1_SHADER_TEXTURED_QUAD;
    d.pipeline.wave_size = 32u;
    d.pipeline.blend = blend;
    d.pipeline.color_write_mask = 0xFu;
    d.prim_type = NVMTL_G1_PRIM_TRIANGLE;
    d.vertex_or_index_count = 6u;
    d.instance_count = 1u;
    d.n_frag_textures = 1u;
    d.frag_textures[0] = make_surface(tex_sid, 512u, 256u, fmt, tex_va, 0);
    d.n_frag_samplers = 1u;
    d.frag_samplers[0] = make_sampler(flt, NVMTL_G1_WRAP_CLAMP_TO_EDGE);
    d.has_scissor = (sw > 0u && sh > 0u) ? 1 : 0;
    d.scissor.x = sx;
    d.scissor.y = sy;
    d.scissor.width = sw;
    d.scissor.height = sh;
    return d;
}

static nvmtl_g1_draw_desc make_rounded_rect_draw(nvmtl_g1_blend_kind blend,
                                                 uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh)
{
    nvmtl_g1_draw_desc d;
    memset(&d, 0, sizeof d);
    d.pipeline.archetype = NVMTL_G1_SHADER_ROUNDED_RECT_CLIP;
    d.pipeline.wave_size = 32u;
    d.pipeline.blend = blend;
    d.pipeline.color_write_mask = 0xFu;
    d.prim_type = NVMTL_G1_PRIM_TRIANGLE;
    d.vertex_or_index_count = 6u;
    d.instance_count = 1u;
    d.has_scissor = (sw > 0u && sh > 0u) ? 1 : 0;
    d.scissor.x = sx;
    d.scissor.y = sy;
    d.scissor.width = sw;
    d.scissor.height = sh;
    return d;
}

static nvmtl_g1_render_pass_desc make_pass(nvmtl_g1_pixel_format rt_fmt,
                                           nvmtl_g1_load_action load_act,
                                           uint64_t rt_va,
                                           const nvmtl_g1_draw_desc *draws,
                                           uint32_t draw_count)
{
    nvmtl_g1_render_pass_desc p;
    memset(&p, 0, sizeof p);
    p.color_attachment_count = 1u;
    p.color[0].surface = make_surface(101u, 2560u, 1600u, rt_fmt, rt_va, 1);
    p.color[0].load_action = load_act;
    p.color[0].store_action = NVMTL_G1_STORE_STORE;
    p.color[0].clear_color[0] = 0.08f;
    p.color[0].clear_color[1] = 0.12f;
    p.color[0].clear_color[2] = 0.20f;
    p.color[0].clear_color[3] = 1.0f;
    p.render_target_width = 2560u;
    p.render_target_height = 1600u;
    p.render_target_array_length = 1u;
    p.draw_count = draw_count;
    p.draws = draws;
    return p;
}

/* Helper to search emitted IB for specific context/uconfig/sh register writes. */
static int ib_find_reg_write(const uint32_t *ib, size_t ndw, uint32_t target_reg,
                             uint32_t *last_val_out, uint32_t *count_out)
{
    int found = 0;
    uint32_t cnt = 0u;
    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cf = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cf == 0x3FFFu) ? 0u : (cf + 1u);
        if (pos + 1u + (size_t)payload > ndw) break;

        uint32_t base = 0u;
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) base = NVMTL_GFX11_CONTEXT_REG_BASE;
        else if (op == NVMTL_GFX11_PKT3_SET_SH_REG) base = NVMTL_GFX11_SH_REG_BASE;
        else if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG || op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX)
            base = NVMTL_GFX11_UCONFIG_REG_BASE;

        if (base != 0u && payload >= 2u) {
            const uint32_t idx = ib[pos + 1u] & 0xFFFFu;
            const uint32_t nvals = payload - 1u;
            const uint32_t reg0 = base + (idx << 2);
            for (uint32_t i = 0u; i < nvals; i++) {
                if (reg0 + i * 4u == target_reg) {
                    found = 1;
                    cnt++;
                    if (last_val_out) *last_val_out = ib[pos + 2u + i];
                }
            }
        }
        pos += 1u + (size_t)payload;
    }
    if (count_out) *count_out = cnt;
    return found;
}

/* ---- Test 1: Phase 9 Shader Metadata & P2 T#/S#/Attr-Ring V# Pinning --------------------------------------------- */

static void test_phase9_meta_and_descriptors(void)
{
    nvmtl_g1_exec_shader_set sh = make_phase9_shaders();
    CHECK(sh.quad_vs.wave_size == 32u && sh.quad_vs.rsrc1 == 0x082C0003u && sh.quad_vs.rsrc4 == 0x03800001u,
          "Phase 9 quad VS metadata pinned");
    CHECK(sh.solid_ps.spi_ps_input_ena == 0x2u && sh.solid_ps.spi_ps_in_control == 0x8000u &&
          sh.solid_ps.spi_baryc_cntl == 0x00020000u,
          "Phase 9 solid PS metadata pinned (including spi_baryc_cntl=0x00020000)");
    CHECK(sh.textured_ps.spi_ps_in_control == 0x8001u && sh.textured_ps.n_ps_input_cntl == 1u &&
          sh.textured_ps.has_textures == 1u && sh.textured_ps.spi_baryc_cntl == 0x00020000u,
          "Phase 9 textured PS metadata pinned (including spi_baryc_cntl=0x00020000)");
    CHECK(sh.rounded_rect_ps.spi_ps_input_ena == 0x0F02u &&
          sh.rounded_rect_ps.spi_ps_input_addr == 0x0F02u &&
          sh.rounded_rect_ps.db_shader_control == 0x50u &&
          sh.rounded_rect_ps.spi_baryc_cntl == 0x00000000u && sh.rounded_rect_ps.has_discard == 1u,
          "Phase 9 rounded-rect SDF PS metadata pinned (spi_ps_input_ena/addr=0x0F02, spi_baryc_cntl=0x00000000)");

    /* Attribute-ring V# encoding matches Mesa ac_build_attr_ring_descriptor(GFX11). */
    uint32_t vdesc[4] = { 0 };
    CHECK(nvmtl_g1_exec_build_attr_ring_vdesc(TEST_ATTR_RING_VA, TEST_ATTR_RING_BYTES, 1u, vdesc) == NVMTL_G1_EXEC_OK,
          "attr ring V# build succeeds");
    CHECK(vdesc[0] == 0x00100000u, "attr ring V# word0 lo VA");
    CHECK((vdesc[1] & 0xFFFFu) == 0x8000u && ((vdesc[1] >> 16) & 0x3FFFu) == 16u && (vdesc[1] >> 30) == 3u,
          "attr ring V# word1 hi/stride=16/swizzle=16B");
    CHECK(vdesc[2] == TEST_ATTR_RING_BYTES, "attr ring V# word2 size = 768 KiB");
    CHECK(vdesc[3] == 0x0043FFACu, "attr ring V# word3 matches ac_descriptors.c GFX11");

    /* Reject bad attribute ring (zero, low window, misaligned, oversized). */
    CHECK(nvmtl_g1_exec_build_attr_ring_vdesc(0ull, TEST_ATTR_RING_BYTES, 1u, vdesc) == NVMTL_G1_EXEC_ERR_ATTR_RING,
          "zero attr ring VA rejected");
    CHECK(nvmtl_g1_exec_build_attr_ring_vdesc(0x000100100000ull, TEST_ATTR_RING_BYTES, 1u, vdesc) == NVMTL_G1_EXEC_ERR_ATTR_RING,
          "low-window attr ring VA rejected");
    CHECK(nvmtl_g1_exec_build_attr_ring_vdesc(TEST_ATTR_RING_VA + 0x1000u, TEST_ATTR_RING_BYTES, 1u, vdesc) == NVMTL_G1_EXEC_ERR_ATTR_RING,
          "unaligned (<64KiB) attr ring VA rejected");
    CHECK(nvmtl_g1_exec_build_attr_ring_vdesc(TEST_ATTR_RING_VA, 0x2000000u, 1u, vdesc) == NVMTL_G1_EXEC_ERR_ATTR_RING,
          ">16MiB attr ring size rejected");

    /* P2 T# encoding across BGRA8, BGRA8_sRGB, RGBA8, BGR10A2, A8 mask, and S# sampler. */
    uint32_t t[8] = { 0 }, s[4] = { 0 };
    nvmtl_g1_surface_desc bgra = make_surface(1u, 320u, 200u, NVMTL_G1_FMT_BGRA8_UNORM, 0x000100200000ull, 0);
    CHECK(nvmtl_g1_exec_encode_tex_desc(&bgra, t) == NVMTL_G1_EXEC_OK, "BGRA8 T# encode OK");
    CHECK(t[0] == (uint32_t)(bgra.vmid_b_va >> 8), "BGRA8 T# word0 base>>8");
    CHECK(((t[1] >> 20) & 0x1FFu) == NVMTL_GFX11_IMG_FMT_8_8_8_8_UNORM, "BGRA8 T# format = 8_8_8_8_UNORM");

    nvmtl_g1_surface_desc bgr10 = make_surface(2u, 640u, 360u, NVMTL_G1_FMT_BGR10A2_UNORM, 0x000100300000ull, 0);
    CHECK(nvmtl_g1_exec_encode_tex_desc(&bgr10, t) == NVMTL_G1_EXEC_OK, "BGR10A2 T# encode OK");
    CHECK(((t[1] >> 20) & 0x1FFu) == 36u, "BGR10A2 T# format = GFX11_FORMAT_2_10_10_10_UNORM (36)");
    CHECK((t[3] & 0x0FFFu) == ((6u << 0) | (5u << 3) | (4u << 6) | (7u << 9)), "BGR10A2 T# ZYXW swizzle");

    nvmtl_g1_surface_desc a8 = make_surface(3u, 128u, 128u, NVMTL_G1_FMT_A8_UNORM, 0x000100400000ull, 0);
    CHECK(nvmtl_g1_exec_encode_tex_desc(&a8, t) == NVMTL_G1_EXEC_OK, "A8Unorm mask T# encode OK");
    CHECK((t[3] & 0x0FFFu) == ((0u << 0) | (0u << 3) | (0u << 6) | (4u << 9)), "A8Unorm T# (0,0,0,X) alpha swizzle");

    nvmtl_g1_sampler_desc samp = make_sampler(NVMTL_G1_FILTER_LINEAR, NVMTL_G1_WRAP_CLAMP_TO_EDGE);
    CHECK(nvmtl_g1_exec_encode_sampler_desc(&samp, s) == NVMTL_G1_EXEC_OK, "linear clamp S# encode OK");
    CHECK((s[0] & 0x7u) == NVMTL_GFX11_WRAP_CLAMP_TO_EDGE && ((s[2] >> 20) & 3u) == NVMTL_GFX11_FILTER_LINEAR,
          "S# wrap and linear filter bits verified");
}

/* ---- Test 2: Multi-Layer Compositor Pass (Clear + Solid + Textured + Rounded-Rect SDF) --------------------------- */

static void test_multilayer_compositor_pass(void)
{
    nvmtl_g1_gate_config gate = make_gate("native", 1 /* allow_g1b for rounded-rect SDF */);
    nvmtl_g1_exec_shader_set sh = make_phase9_shaders();

    nvmtl_g1_draw_desc draws[3];
    draws[0] = make_solid_draw(NVMTL_G1_BLEND_OPAQUE, 0u, 0u, 2560u, 1600u);
    draws[1] = make_textured_draw(201u, 0x000100500000ull, NVMTL_G1_FMT_BGRA8_UNORM,
                                  NVMTL_G1_BLEND_PREMUL_SRCOVER, NVMTL_G1_FILTER_LINEAR,
                                  100u, 80u, 1200u, 900u);
    draws[2] = make_rounded_rect_draw(NVMTL_G1_BLEND_SRC_ALPHA_OVER, 200u, 150u, 800u, 600u);

    nvmtl_g1_exec_draw_aux aux[3];
    memset(aux, 0, sizeof aux);
    aux[0].dst_rect[2] = 2560.0f; aux[0].dst_rect[3] = 1600.0f;
    aux[0].color_rgba[0] = 0.1f; aux[0].color_rgba[1] = 0.2f; aux[0].color_rgba[2] = 0.3f; aux[0].color_rgba[3] = 1.0f;
    aux[0].vs_ubo_va = TEST_UBO_VA + 0u;
    aux[0].ps_ubo_va = TEST_UBO_VA + 64u;

    aux[1].dst_rect[0] = 100.0f; aux[1].dst_rect[1] = 80.0f; aux[1].dst_rect[2] = 1300.0f; aux[1].dst_rect[3] = 980.0f;
    aux[1].uv_rect[2] = 1.0f; aux[1].uv_rect[3] = 1.0f;
    aux[1].vs_ubo_va = TEST_UBO_VA + 256u;
    aux[1].ps_ubo_va = TEST_UBO_VA + 256u + 64u;
    aux[1].set0_table_va = TEST_SET0_VA;

    aux[2].dst_rect[0] = 200.0f; aux[2].dst_rect[1] = 150.0f; aux[2].dst_rect[2] = 1000.0f; aux[2].dst_rect[3] = 750.0f;
    aux[2].corner_radius_px = 12.0f;
    aux[2].vs_ubo_va = TEST_UBO_VA + 512u;
    aux[2].ps_ubo_va = TEST_UBO_VA + 512u + 64u;

    nvmtl_g1_render_pass_desc pass = make_pass(NVMTL_G1_FMT_BGRA8_UNORM, NVMTL_G1_LOAD_CLEAR,
                                               0x000101000000ull, draws, 3u);

    uint32_t ib_buf[2048];
    uint8_t set0_buf[256];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, ib_buf, 2048u);

    nvmtl_g1_exec_pass_input inp;
    memset(&inp, 0, sizeof inp);
    inp.gate = &gate;
    inp.pass = &pass;
    inp.draw_aux = aux;
    inp.shaders = &sh;
    inp.attr_ring_va = TEST_ATTR_RING_VA;
    inp.attr_ring_bytes = TEST_ATTR_RING_BYTES;
    inp.scratch_va = TEST_SCRATCH_VA;
    inp.scratch_bytes = TEST_SCRATCH_BYTES;
    inp.fence_va = TEST_FENCE_VA;
    inp.fence_seq = 0x0000000000000042ull;
    inp.set0_cpu_buf = set0_buf;
    inp.set0_cpu_cap = sizeof set0_buf;

    nvmtl_g1_exec_result res;
    nvmtl_g1_exec_status st = nvmtl_g1_exec_encode_pass(&ib, &inp, &res);
    CHECK(st == NVMTL_G1_EXEC_OK, "multi-layer solid+textured+rounded-rect pass encodes OK");
    CHECK(res.verdict.eligible == 1 && res.verdict.execute_native == 1, "verdict native eligible");
    CHECK(res.emitted_clear_quad == 1, "LOAD_CLEAR quad emitted");
    CHECK(res.draws_emitted == 4u, "1 clear + 3 draws = 4 draws emitted");
    CHECK(res.emitted_attr_ring == 1, "SPI_ATTRIBUTE_RING emitted");
    CHECK(res.emitted_fence_write == 1, "post-pass 64-bit fence write emitted");
    CHECK(res.set0_bytes_written == 64u, "Set-0 CPU staging wrote 64B T#+S# slice for textured draw");
    CHECK(res.ib_dwords_written == ib.ndw && ib.ndw > 450u, "IB dword count populated");

    /* Run built-in validator directly and verify all structural flags. */
    nvmtl_g1_exec_validate_info vinfo;
    CHECK(nvmtl_g1_exec_validate_ib(ib_buf, ib.ndw, 1, 1, &vinfo) == NVMTL_G1_EXEC_OK,
          "built-in validator accepts multi-layer G1 IB");
    CHECK(vinfo.base.draw_count == 4u, "validator saw 4 draws");
    CHECK(vinfo.saw_pre_pass_acquire == 1 && vinfo.pre_pass_acquire_count >= 1u,
          "validator saw pre-pass ACQUIRE_MEM");
    CHECK(vinfo.saw_attr_ring_base == 1 && vinfo.attr_ring_base_val == (uint32_t)(TEST_ATTR_RING_VA >> 16),
          "validator confirmed exact SPI_ATTRIBUTE_RING_BASE (0x31118) = VA[47:16] = 0x80000010");
    CHECK(vinfo.saw_attr_ring_size == 1 && vinfo.attr_ring_size_val == NVMTL_G1_SPI_ATTR_RING_SIZE_768K_VAL,
          "validator confirmed exact SPI_ATTRIBUTE_RING_SIZE (0x3111C) = 0x0002000B");
    CHECK(vinfo.saw_vgt_flush == 1 && vinfo.saw_post_pass_flush == 1,
          "validator confirmed VGT_FLUSH + CB/GL2 RELEASE_MEM + ACQUIRE_MEM");
    CHECK(vinfo.saw_fence_write == 1 && vinfo.last_fence_va == TEST_FENCE_VA,
          "validator confirmed 64-bit fence VA");
    CHECK(vinfo.saw_vs_wave32 == 1 && vinfo.saw_ps_wave32 == 1, "validator confirmed Wave32 interlock");
    CHECK(vinfo.saw_vrs_override_1x1 == 1 && vinfo.saw_ge_vrs_rate_1x1 == 1 &&
          vinfo.saw_prim_filter_1x == 1 && vinfo.saw_sample_locs_1x == 1,
          "validator confirmed PR #113 GFX11 cold-state VRS 1x1 + sample-loc reset");
    CHECK(vinfo.saw_tmpring_size == 1 && vinfo.saw_scratch_base == 1 &&
          vinfo.saw_any_scratch_en == 1 && vinfo.scratch_base_va == TEST_SCRATCH_VA &&
          vinfo.tmpring_size_val == res.tmpring_size_val &&
          NVMTL_G1_G_0286E8_WAVES(vinfo.tmpring_size_val) == NVMTL_G1_SCRATCH_DEFAULT_WAVES_PHOENIX &&
          NVMTL_G1_G_0286E8_WAVESIZE(vinfo.tmpring_size_val) == (2304u >> 8),
          "validator confirmed SPI_TMPRING_SIZE + SPI_GFX_SCRATCH_BASE_LO/HI for Phase 9 SCRATCH_EN=1");
    CHECK(vinfo.scissor_writes >= 8u && vinfo.blend_writes >= 4u, "per-draw scissor and blend writes present");

    /* Verify split VS/PS UBO BDAs reached USER_DATA_GS[0..1] vs USER_DATA_PS[0..1] without collision! */
    uint32_t gs_u0 = 0u, gs_u1 = 0u, ps_u0 = 0u, ps_u1 = 0u;
    CHECK(ib_find_reg_write(ib_buf, ib.ndw, NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0, &gs_u0, NULL) &&
          ib_find_reg_write(ib_buf, ib.ndw, NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 4u, &gs_u1, NULL) &&
          ib_find_reg_write(ib_buf, ib.ndw, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0, &ps_u0, NULL) &&
          ib_find_reg_write(ib_buf, ib.ndw, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 4u, &ps_u1, NULL),
          "VS and PS user-data UBO BDA registers emitted");
    const uint64_t last_gs_ubo = (uint64_t)gs_u0 | ((uint64_t)gs_u1 << 32);
    const uint64_t last_ps_ubo = (uint64_t)ps_u0 | ((uint64_t)ps_u1 << 32);
    CHECK(last_gs_ubo == aux[2].vs_ubo_va && last_ps_ubo == aux[2].ps_ubo_va && last_gs_ubo != last_ps_ubo,
          "split VS/PS UBO BDAs emitted cleanly to USER_DATA_GS[0..1] and USER_DATA_PS[0..1] with zero collision");

    /* Fix #3: Phase 9 quad VS has LATE_ALLOC_GS=0 (scratch enabled) -> GE_PC_ALLOC.OVERSUB_EN MUST be 0. */
    uint32_t ge_pc_alloc_val = 0xFFFFFFFFu;
    CHECK(ib_find_reg_write(ib_buf, ib.ndw, NVMTL_R_030980_GE_PC_ALLOC, &ge_pc_alloc_val, NULL) &&
          (ge_pc_alloc_val & 1u) == 0u,
          "GE_PC_ALLOC.OVERSUB_EN == 0 when VS LATE_ALLOC_GS == 0 (scratch deadlock prevention)");

    /* Fix #4: Post-pass PWS flush RELEASE_MEM (PWS_ENABLE=1, w2=0) and 64-bit fence RELEASE_MEM
     * (PWS_ENABLE=0, DATA_SEL=64BIT) MUST be separate packets. */
    uint32_t pws_rel_cnt = 0u, fence_rel_cnt = 0u, bad_combined = 0u;
    size_t pos = 0u;
    while (pos < ib.ndw) {
        const uint32_t hdr = ib_buf[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cf = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cf == 0x3FFFu) ? 0u : (cf + 1u);
        if (op == NVMTL_GFX11_PKT3_RELEASE_MEM && payload >= 7u) {
            const uint32_t w1 = ib_buf[pos + 1u];
            const uint32_t w2 = ib_buf[pos + 2u];
            const int pws_en = ((w1 & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) != 0u);
            const uint32_t dsel = (w2 >> 29) & 0x7u;
            if (pws_en && w2 != 0u) bad_combined++;
            if (pws_en && w2 == 0u) pws_rel_cnt++;
            if (!pws_en && dsel == NVMTL_G1_V_492_DATA_64BIT) fence_rel_cnt++;
        }
        pos += 1u + (size_t)payload;
    }
    CHECK(bad_combined == 0u && pws_rel_cnt >= 1u && fence_rel_cnt == 1u,
          "PWS RELEASE_MEM (w2=0) and 64-bit fence RELEASE_MEM (PWS=0) are strictly split");

    /* Verify validator rejects a combined PWS_ENABLE=1 + DATA_SEL=64BIT RELEASE_MEM packet. */
    uint32_t bad_ib[2048];
    memcpy(bad_ib, ib_buf, ib.ndw * sizeof(uint32_t));
    size_t bpos = 0u;
    while (bpos < ib.ndw) {
        const uint32_t hdr = bad_ib[bpos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cf = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cf == 0x3FFFu) ? 0u : (cf + 1u);
        if (op == NVMTL_GFX11_PKT3_RELEASE_MEM && (bad_ib[bpos + 1u] & NVMTL_GFX11_S_491_PWS_ENABLE(1u))) {
            bad_ib[bpos + 2u] = NVMTL_G1_S_492_DATA_SEL(NVMTL_G1_V_492_DATA_64BIT);
            break;
        }
        bpos += 1u + (size_t)payload;
    }
    nvmtl_g1_exec_validate_info bad_vinfo;
    CHECK(nvmtl_g1_exec_validate_ib(bad_ib, ib.ndw, 1, 1, &bad_vinfo) == NVMTL_G1_EXEC_ERR_VALIDATE,
          "validator rejects combined PWS_ENABLE=1 + DATA_SEL!=0 RELEASE_MEM");

    /* Fix #3: Verify non-scratch VS with LATE_ALLOC_GS > 0 emits GE_PC_ALLOC.OVERSUB_EN == 1. */
    nvmtl_g1_exec_shader_set sh_noscratch = sh;
    sh_noscratch.quad_vs.rsrc2 &= ~NVMTL_G1_RSRC2_SCRATCH_EN;
    sh_noscratch.quad_vs.scratch_bytes_per_wave = 0u;
    sh_noscratch.quad_vs.rsrc4 = (sh.quad_vs.rsrc4 & ~(0x7Fu << 16)) | (63u << 16);
    nvmtl_g1_draw_desc d_solid = make_solid_draw(NVMTL_G1_BLEND_OPAQUE, 0u, 0u, 640u, 480u);
    nvmtl_g1_render_pass_desc p_ns = make_pass(NVMTL_G1_FMT_BGRA8_UNORM, NVMTL_G1_LOAD_LOAD,
                                              0x000101000000ull, &d_solid, 1u);
    nvmtl_g1_exec_pass_input inp_ns = inp;
    inp_ns.pass = &p_ns;
    inp_ns.shaders = &sh_noscratch;
    inp_ns.draw_aux = &aux[0];
    inp_ns.scratch_va = 0ull;
    inp_ns.scratch_bytes = 0u;
    uint32_t ib_ns_buf[1024];
    nvmtl_gfx11_ib ib_ns;
    nvmtl_gfx11_ib_init(&ib_ns, ib_ns_buf, 1024u);
    nvmtl_g1_exec_result res_ns;
    CHECK(nvmtl_g1_exec_encode_pass(&ib_ns, &inp_ns, &res_ns) == NVMTL_G1_EXEC_OK,
          "non-scratch VS with LATE_ALLOC_GS=63 encodes OK");
    uint32_t ge_pc_ns = 0u;
    CHECK(ib_find_reg_write(ib_ns_buf, ib_ns.ndw, NVMTL_R_030980_GE_PC_ALLOC, &ge_pc_ns, NULL) &&
          (ge_pc_ns & 1u) == 1u && ((ge_pc_ns >> 1) & 0x3FFu) == 255u,
          "GE_PC_ALLOC.OVERSUB_EN == 1 and NUM_PC_LINES == 255 when LATE_ALLOC_GS > 0");

    /* Verify rounded-rect PS KILL_ENABLE (DB_SHADER_CONTROL = 0x50) was emitted. */
    uint32_t db_val = 0u;
    CHECK(ib_find_reg_write(ib_buf, ib.ndw, NVMTL_R_02880C_DB_SHADER_CONTROL, &db_val, NULL) && db_val == 0x50u,
          "rounded-rect SDF PS wrote DB_SHADER_CONTROL=0x50 (KILL_ENABLE)");
}

/* ---- Test 3: Format, Blend, Scissor, and Inline-SGPR Matrix ------------------------------------------------------ */

static void test_format_blend_scissor_matrix(void)
{
    const nvmtl_g1_pixel_format fmts[4] = {
        NVMTL_G1_FMT_BGRA8_UNORM,
        NVMTL_G1_FMT_BGRA8_SRGB,
        NVMTL_G1_FMT_RGBA8_UNORM,
        NVMTL_G1_FMT_BGR10A2_UNORM,
    };
    const uint32_t expected_cb_fmt[4] = {
        NVMTL_G1_V_028C70_COLOR_8_8_8_8,
        NVMTL_G1_V_028C70_COLOR_8_8_8_8,
        NVMTL_G1_V_028C70_COLOR_8_8_8_8,
        NVMTL_G1_V_028C70_COLOR_2_10_10_10,
    };
    const uint32_t expected_num_type[4] = {
        NVMTL_G1_V_028C70_NUMBER_UNORM,
        NVMTL_G1_V_028C70_NUMBER_SRGB,
        NVMTL_G1_V_028C70_NUMBER_UNORM,
        NVMTL_G1_V_028C70_NUMBER_UNORM,
    };
    const uint32_t expected_swap[4] = {
        NVMTL_V_028C70_SWAP_ALT,
        NVMTL_V_028C70_SWAP_ALT,
        NVMTL_V_028C70_SWAP_STD,
        NVMTL_V_028C70_SWAP_ALT,
    };

    nvmtl_g1_gate_config gate = make_gate("native", 1 /* allow BGR10A2Unorm */);
    nvmtl_g1_exec_shader_set sh = make_phase9_shaders();
    const nvmtl_g1_blend_kind blends[3] = {
        NVMTL_G1_BLEND_OPAQUE,
        NVMTL_G1_BLEND_PREMUL_SRCOVER,
        NVMTL_G1_BLEND_SRC_ALPHA_OVER,
    };
    const uint32_t expected_cb_blend[3] = {
        0x00000000u,
        0x65010501u,
        0x65010504u,
    };

    for (int f = 0; f < 4; f++) {
        for (int b = 0; b < 3; b++) {
            nvmtl_g1_draw_desc d = make_textured_draw(300u + (uint32_t)f, 0x000102000000ull,
                                                      fmts[f], blends[b],
                                                      (b == 0) ? NVMTL_G1_FILTER_NEAREST : NVMTL_G1_FILTER_LINEAR,
                                                      32u * (uint32_t)(b + 1), 16u, 640u, 480u);
            d.prim_type = (b == 2) ? NVMTL_G1_PRIM_TRIANGLE_STRIP : NVMTL_G1_PRIM_TRIANGLE;
            nvmtl_g1_exec_draw_aux aux;
            memset(&aux, 0, sizeof aux);
            aux.emit_inline_tex_sgprs = (b == 1) ? 1 : 0; /* Exercise both inline G0.5 SGPRs and Set-0 BDA */
            aux.set0_table_va = TEST_SET0_VA;
            aux.uniform_buf_va = TEST_UBO_VA;

            nvmtl_g1_render_pass_desc pass = make_pass(fmts[f], NVMTL_G1_LOAD_LOAD,
                                                       0x000103000000ull, &d, 1u);
            uint32_t ib_buf[1024];
            nvmtl_gfx11_ib ib;
            nvmtl_gfx11_ib_init(&ib, ib_buf, 1024u);

            nvmtl_g1_exec_pass_input inp;
            memset(&inp, 0, sizeof inp);
            inp.gate = &gate;
            inp.pass = &pass;
            inp.draw_aux = &aux;
            inp.shaders = &sh;
            inp.attr_ring_va = TEST_ATTR_RING_VA;
            inp.attr_ring_bytes = TEST_ATTR_RING_BYTES;
            inp.scratch_va = TEST_SCRATCH_VA;
            inp.scratch_bytes = TEST_SCRATCH_BYTES;

            nvmtl_g1_exec_result res;
            CHECK(nvmtl_g1_exec_encode_pass(&ib, &inp, &res) == NVMTL_G1_EXEC_OK,
                  "format x blend x scissor pass encodes OK");

            uint32_t cb_info = 0u, cb_blend = 0u, sc_tl = 0u, sc_br = 0u;
            CHECK(ib_find_reg_write(ib_buf, ib.ndw, NVMTL_R_028C70_CB_COLOR0_INFO, &cb_info, NULL),
                  "CB_COLOR0_INFO present");
            CHECK((cb_info & 0x1Fu) == expected_cb_fmt[f], "CB_COLOR0_INFO FORMAT matches GFX11 spec");
            CHECK(((cb_info >> 8) & 0x7u) == expected_num_type[f], "CB_COLOR0_INFO NUMBER_TYPE matches");
            CHECK(((cb_info >> 11) & 0x3u) == expected_swap[f], "CB_COLOR0_INFO COMP_SWAP matches");

            CHECK(ib_find_reg_write(ib_buf, ib.ndw, NVMTL_R_028780_CB_BLEND0_CONTROL, &cb_blend, NULL) &&
                  cb_blend == expected_cb_blend[b],
                  "CB_BLEND0_CONTROL matches exact opaque/premul/srcalpha word");

            CHECK(ib_find_reg_write(ib_buf, ib.ndw, NVMTL_R_028240_PA_SC_GENERIC_SCISSOR_TL, &sc_tl, NULL) &&
                  ib_find_reg_write(ib_buf, ib.ndw, NVMTL_R_028244_PA_SC_GENERIC_SCISSOR_BR, &sc_br, NULL),
                  "PA_SC_GENERIC_SCISSOR_TL/BR emitted");
            CHECK(sc_tl == NVMTL_G1_SCISSOR_TL(d.scissor.x, d.scissor.y) &&
                  sc_br == NVMTL_G1_SCISSOR_BR(d.scissor.x + d.scissor.width, d.scissor.y + d.scissor.height),
                  "scissor TL/BR coordinates exact");
        }
    }
}

/* ---- Test 4: Inter-Draw Hazard Barrier Insertion (RAW & Constant Blend PS Flush) --------------------------------- */

static void test_inter_draw_hazard_barriers(void)
{
    nvmtl_g1_gate_config gate = make_gate("native", 1);
    nvmtl_g1_exec_shader_set sh = make_phase9_shaders();

    /* Draw 0 writes RT (surface 101, VA 0x104000000); Draw 1 samples surface 101 (RAW hazard!).
     * Draw 2 and Draw 3 use CONST_ALPHA_OVER with distinct blend colors -> PS_PARTIAL_FLUSH. */
    const uint64_t rt_va = 0x000104000000ull;
    nvmtl_g1_draw_desc draws[4];
    draws[0] = make_solid_draw(NVMTL_G1_BLEND_OPAQUE, 0u, 0u, 2560u, 1600u);
    draws[1] = make_textured_draw(101u, rt_va, NVMTL_G1_FMT_BGRA8_UNORM,
                                  NVMTL_G1_BLEND_PREMUL_SRCOVER, NVMTL_G1_FILTER_LINEAR,
                                  0u, 0u, 1280u, 800u);
    draws[2] = make_solid_draw(NVMTL_G1_BLEND_CONST_ALPHA_OVER, 0u, 0u, 500u, 500u);
    draws[2].blend_color[3] = 0.25f;
    draws[3] = make_solid_draw(NVMTL_G1_BLEND_CONST_ALPHA_OVER, 100u, 100u, 500u, 500u);
    draws[3].blend_color[3] = 0.75f;

    nvmtl_g1_render_pass_desc pass = make_pass(NVMTL_G1_FMT_BGRA8_UNORM, NVMTL_G1_LOAD_LOAD, rt_va, draws, 4u);

    uint32_t ib_buf[2048];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, ib_buf, 2048u);

    nvmtl_g1_exec_pass_input inp;
    memset(&inp, 0, sizeof inp);
    inp.gate = &gate;
    inp.pass = &pass;
    inp.shaders = &sh;
    inp.attr_ring_va = TEST_ATTR_RING_VA;
    inp.attr_ring_bytes = TEST_ATTR_RING_BYTES;
    inp.scratch_va = TEST_SCRATCH_VA;
    inp.scratch_bytes = TEST_SCRATCH_BYTES;

    nvmtl_g1_exec_result res;
    CHECK(nvmtl_g1_exec_encode_pass(&ib, &inp, &res) == NVMTL_G1_EXEC_OK,
          "pass with inter-draw RAW hazard & const-blend flush encodes OK");
    CHECK(res.barriers.inter_draw_raw_hazards == 1u && res.raw_barriers_emitted == 1u,
          "inter-draw RAW hazard detected and ACQUIRE/RELEASE barrier emitted");
    CHECK(res.ps_flushes_emitted == 1u, "inter-draw PS_PARTIAL_FLUSH emitted between distinct blend colors");

    nvmtl_g1_exec_validate_info vinfo;
    CHECK(nvmtl_g1_exec_validate_ib(ib_buf, ib.ndw, 1, 0, &vinfo) == NVMTL_G1_EXEC_OK,
          "validator accepts hazard-barrier IB");
    CHECK(vinfo.inter_draw_raw_count == 1u, "validator counted 1 inter-draw RAW CB/GL2 barrier");
    CHECK(vinfo.inter_draw_ps_flush_count == 1u, "validator counted 1 inter-draw PS_PARTIAL_FLUSH");
}

/* ---- Test 5: SPI_ATTRIBUTE_RING Validation Pass & Missing-Ring Rejection ----------------------------------------- */

static void test_attr_ring_validation_and_rejection(void)
{
    nvmtl_g1_gate_config gate = make_gate("native", 0);
    nvmtl_g1_exec_shader_set sh = make_phase9_shaders();
    nvmtl_g1_draw_desc d = make_textured_draw(401u, 0x000105000000ull, NVMTL_G1_FMT_BGRA8_UNORM,
                                              NVMTL_G1_BLEND_PREMUL_SRCOVER, NVMTL_G1_FILTER_LINEAR,
                                              0u, 0u, 1280u, 800u);
    nvmtl_g1_render_pass_desc pass = make_pass(NVMTL_G1_FMT_BGRA8_UNORM, NVMTL_G1_LOAD_LOAD,
                                               0x000106000000ull, &d, 1u);

    uint32_t ib_buf[1024];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, ib_buf, 1024u);

    /* 5a. Encoder refuses missing/zero attribute ring cleanly with 0 dwords written. */
    nvmtl_g1_exec_pass_input inp;
    memset(&inp, 0, sizeof inp);
    inp.gate = &gate;
    inp.pass = &pass;
    inp.shaders = &sh;
    inp.attr_ring_va = 0ull;
    inp.attr_ring_bytes = TEST_ATTR_RING_BYTES;
    inp.scratch_va = TEST_SCRATCH_VA;
    inp.scratch_bytes = TEST_SCRATCH_BYTES;

    nvmtl_g1_exec_result res;
    CHECK(nvmtl_g1_exec_encode_pass(&ib, &inp, &res) == NVMTL_G1_EXEC_ERR_ATTR_RING && ib.ndw == 0u,
          "encoder refuses missing SPI_ATTRIBUTE_RING VA without writing partial PM4");

    /* 5b. Verify PhxBringup va_high_first (0xFFFF800000000000) encodes R_031118 = 0x80000000 (NOT 0!)
     *     and R_031110..03111C match Mesa RADV GFX11 (ac_cmdbuf_cp.c:303-309) verbatim. */
    const uint64_t va_high_first = 0xFFFF800000000000ull;
    inp.attr_ring_va = va_high_first;
    nvmtl_gfx11_ib_init(&ib, ib_buf, 1024u);
    CHECK(nvmtl_g1_exec_encode_pass(&ib, &inp, &res) == NVMTL_G1_EXEC_OK,
          "va_high_first (0xFFFF800000000000) attr ring encodes OK");
    uint32_t r10 = 0u, r14 = 0u, r18 = 0u, r1c = 0u;
    CHECK(ib_find_reg_write(ib_buf, ib.ndw, NVMTL_G1_R_031110_SPI_GS_THROTTLE_CNTL1, &r10, NULL) && r10 == 0x12355123u,
          "R_031110 SPI_GS_THROTTLE_CNTL1 == 0x12355123");
    CHECK(ib_find_reg_write(ib_buf, ib.ndw, NVMTL_G1_R_031114_SPI_GS_THROTTLE_CNTL2, &r14, NULL) && r14 == 0x0001544Du,
          "R_031114 SPI_GS_THROTTLE_CNTL2 == 0x0001544D");
    CHECK(ib_find_reg_write(ib_buf, ib.ndw, NVMTL_G1_R_031118_SPI_ATTRIBUTE_RING_BASE, &r18, NULL) && r18 == 0x80000000u,
          "R_031118 SPI_ATTRIBUTE_RING_BASE == (uint32_t)(0xFFFF800000000000 >> 16) == 0x80000000");
    CHECK(ib_find_reg_write(ib_buf, ib.ndw, NVMTL_G1_R_03111C_SPI_ATTRIBUTE_RING_SIZE, &r1c, NULL) && r1c == 0x0002000Bu,
          "R_03111C SPI_ATTRIBUTE_RING_SIZE == 0x0002000B (768 KiB, L1_POLICY=1)");

    /* Verify validator rejects truncated 32-bit-masked R_031118 (missing VA[47:32] high bits 0x8000). */
    nvmtl_g1_exec_validate_info vinfo;
    CHECK(nvmtl_g1_exec_validate_ib(ib_buf, ib.ndw, 1, 0, &vinfo) == NVMTL_G1_EXEC_OK &&
          vinfo.attr_ring_base_val == 0x80000000u && vinfo.attr_ring_size_val == 0x0002000Bu,
          "validator accepts va_high_first (0x80000000) attr ring");

    /* 5c. Produce valid IB at TEST_ATTR_RING_VA, then mutate SPI_ATTRIBUTE_RING_BASE (0x31118) and verify rejections. */
    inp.attr_ring_va = TEST_ATTR_RING_VA;
    nvmtl_gfx11_ib_init(&ib, ib_buf, 1024u);
    CHECK(nvmtl_g1_exec_encode_pass(&ib, &inp, &res) == NVMTL_G1_EXEC_OK,
          "valid attr ring IB encodes OK");

    uint32_t corrupted[1024];
    memcpy(corrupted, ib_buf, ib.ndw * sizeof(uint32_t));
    int patched = 0;
    size_t pos = 0u;
    while (pos < ib.ndw) {
        const uint32_t hdr = corrupted[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cf = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cf == 0x3FFFu) ? 0u : (cf + 1u);
        if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG && payload == 5u &&
            (corrupted[pos + 1u] & 0xFFFFu) == NVMTL_GFX11_UCFG_IDX(NVMTL_G1_R_031110_SPI_GS_THROTTLE_CNTL1)) {
            /* Case 1: zero out SPI_ATTRIBUTE_RING_BASE value (ib[pos + 4]). */
            corrupted[pos + 4u] = 0u;
            patched = 1;
            break;
        }
        pos += 1u + (size_t)payload;
    }
    CHECK(patched == 1, "located R_031110..R_03111C packet in emitted IB");

    CHECK(nvmtl_g1_exec_validate_ib(corrupted, ib.ndw, 1, 0, &vinfo) == NVMTL_G1_EXEC_ERR_VALIDATE,
          "validator rejects zero SPI_ATTRIBUTE_RING_BASE (0x31118)");

    /* Case 1b: 32-bit-masked SPI_ATTRIBUTE_RING_BASE (0x00000010 instead of 0x80000010) rejected! */
    memcpy(corrupted, ib_buf, ib.ndw * sizeof(uint32_t));
    corrupted[pos + 4u] = (uint32_t)((TEST_ATTR_RING_VA & 0xFFFFFFFFull) >> 16);
    CHECK(nvmtl_g1_exec_validate_ib(corrupted, ib.ndw, 1, 0, &vinfo) == NVMTL_G1_EXEC_ERR_VALIDATE,
          "validator rejects 32-bit-truncated SPI_ATTRIBUTE_RING_BASE missing VA[47:32] (0x8000)");

    /* Case 2: completely strip the R_031110..R_03111C packet by turning it into a NOP -> simulates G0.5 dw=510 bug! */
    memcpy(corrupted, ib_buf, ib.ndw * sizeof(uint32_t));
    corrupted[pos] = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_NOP, 5u);
    CHECK(nvmtl_g1_exec_validate_ib(corrupted, ib.ndw, 1, 0, &vinfo) == NVMTL_G1_EXEC_ERR_VALIDATE,
          "validator catches omitted SPI_ATTRIBUTE_RING_BASE/SIZE (prevents G0.5 dw=510 regression)");

    /* Case 3: strip post-pass VGT_FLUSH -> validator must reject! */
    memcpy(corrupted, ib_buf, ib.ndw * sizeof(uint32_t));
    int patched_vgt = 0;
    pos = 0u;
    while (pos < ib.ndw) {
        const uint32_t hdr = corrupted[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cf = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cf == 0x3FFFu) ? 0u : (cf + 1u);
        if (op == NVMTL_GFX11_PKT3_EVENT_WRITE && payload == 1u &&
            (corrupted[pos + 1u] & 0x3Fu) == NVMTL_G1_V_028A90_VGT_FLUSH) {
            corrupted[pos] = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_NOP, 1u);
            patched_vgt = 1;
            break;
        }
        pos += 1u + (size_t)payload;
    }
    CHECK(patched_vgt == 1, "located VGT_FLUSH event packet");
    CHECK(nvmtl_g1_exec_validate_ib(corrupted, ib.ndw, 1, 0, &vinfo) == NVMTL_G1_EXEC_ERR_VALIDATE,
          "validator rejects missing post-pass VGT_FLUSH");

    /* Case 4: require_fence=1 fails when fence was not emitted. */
    CHECK(nvmtl_g1_exec_validate_ib(ib_buf, ib.ndw, 1, 1, &vinfo) == NVMTL_G1_EXEC_ERR_VALIDATE,
          "validator rejects missing fence write when require_fence=1");

    /* Case 5: truncated IB rejected cleanly by validator. */
    CHECK(nvmtl_g1_exec_validate_ib(ib_buf, ib.ndw - 5u, 1, 0, &vinfo) == NVMTL_G1_EXEC_ERR_VALIDATE,
          "validator rejects truncated IB");

    /* Case 6: zero VS/PS shader VA rejected cleanly by validator. */
    memcpy(corrupted, ib_buf, ib.ndw * sizeof(uint32_t));
    int patched_pgm = 0;
    pos = 0u;
    while (pos < ib.ndw) {
        const uint32_t hdr = corrupted[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cf = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cf == 0x3FFFu) ? 0u : (cf + 1u);
        if (op == NVMTL_GFX11_PKT3_SET_SH_REG && payload >= 3u &&
            (corrupted[pos + 1u] & 0xFFFFu) == NVMTL_GFX11_SH_IDX(NVMTL_R_00B320_SPI_SHADER_PGM_LO_ES)) {
            corrupted[pos + 2u] = 0u;
            corrupted[pos + 3u] = 0u;
            patched_pgm = 1;
            break;
        }
        pos += 1u + (size_t)payload;
    }
    CHECK(patched_pgm == 1, "located SPI_SHADER_PGM_LO/HI_ES packet");
    CHECK(nvmtl_g1_exec_validate_ib(corrupted, ib.ndw, 1, 0, &vinfo) == NVMTL_G1_EXEC_ERR_VALIDATE,
          "validator rejects zero VS shader VA");

    /* Case 7: clearing PS_W32_EN (Wave64) rejected by validator. */
    memcpy(corrupted, ib_buf, ib.ndw * sizeof(uint32_t));
    int patched_w32 = 0;
    pos = 0u;
    while (pos < ib.ndw) {
        const uint32_t hdr = corrupted[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cf = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cf == 0x3FFFu) ? 0u : (cf + 1u);
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG && payload == 2u &&
            (corrupted[pos + 1u] & 0xFFFFu) == NVMTL_GFX11_CTX_IDX(NVMTL_R_0286D8_SPI_PS_IN_CONTROL)) {
            corrupted[pos + 2u] &= ~NVMTL_S_0286D8_PS_W32_EN(1u);
            patched_w32 = 1;
            break;
        }
        pos += 1u + (size_t)payload;
    }
    CHECK(patched_w32 == 1, "located SPI_PS_IN_CONTROL packet");
    CHECK(nvmtl_g1_exec_validate_ib(corrupted, ib.ndw, 1, 0, &vinfo) == NVMTL_G1_EXEC_ERR_VALIDATE,
          "validator rejects Wave64 PS (missing PS_W32_EN)");

    /* Case 8: PR #113 VRS cold-state regression guard — setting PA_SC_VRS_OVERRIDE_CNTL to RADV's 0x51 rejected! */
    memcpy(corrupted, ib_buf, ib.ndw * sizeof(uint32_t));
    int patched_vrs = 0;
    pos = 0u;
    while (pos < ib.ndw) {
        const uint32_t hdr = corrupted[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cf = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cf == 0x3FFFu) ? 0u : (cf + 1u);
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG && payload == 2u &&
            (corrupted[pos + 1u] & 0xFFFFu) == NVMTL_GFX11_CTX_IDX(NVMTL_R_0283D0_PA_SC_VRS_OVERRIDE_CNTL)) {
            corrupted[pos + 2u] = 0x51u; /* RADV allow_flat_shading 2x2 override */
            patched_vrs = 1;
            break;
        }
        pos += 1u + (size_t)payload;
    }
    CHECK(patched_vrs == 1, "located PA_SC_VRS_OVERRIDE_CNTL packet");
    CHECK(nvmtl_g1_exec_validate_ib(corrupted, ib.ndw, 1, 0, &vinfo) == NVMTL_G1_EXEC_ERR_VALIDATE,
          "validator rejects non-zero PA_SC_VRS_OVERRIDE_CNTL (0x51)");

    /* Case 9: non-zero GE_VRS_RATE rejected by validator! */
    memcpy(corrupted, ib_buf, ib.ndw * sizeof(uint32_t));
    int patched_ge_vrs = 0;
    pos = 0u;
    while (pos < ib.ndw) {
        const uint32_t hdr = corrupted[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cf = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cf == 0x3FFFu) ? 0u : (cf + 1u);
        if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG && payload == 2u &&
            (corrupted[pos + 1u] & 0xFFFFu) == NVMTL_GFX11_UCFG_IDX(NVMTL_R_03098C_GE_VRS_RATE)) {
            corrupted[pos + 2u] = 0x11u;
            patched_ge_vrs = 1;
            break;
        }
        pos += 1u + (size_t)payload;
    }
    CHECK(patched_ge_vrs == 1, "located GE_VRS_RATE packet");
    CHECK(nvmtl_g1_exec_validate_ib(corrupted, ib.ndw, 1, 0, &vinfo) == NVMTL_G1_EXEC_ERR_VALIDATE,
          "validator rejects non-zero GE_VRS_RATE");

    /* Case 10: zeroing SPI_TMPRING_SIZE when RSRC2.SCRATCH_EN=1 rejected by validator! */
    memcpy(corrupted, ib_buf, ib.ndw * sizeof(uint32_t));
    int patched_tmp = 0;
    pos = 0u;
    while (pos < ib.ndw) {
        const uint32_t hdr = corrupted[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cf = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cf == 0x3FFFu) ? 0u : (cf + 1u);
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG && payload == 4u &&
            (corrupted[pos + 1u] & 0xFFFFu) == NVMTL_GFX11_CTX_IDX(NVMTL_G1_R_0286E8_SPI_TMPRING_SIZE)) {
            corrupted[pos + 2u] = 0u;
            patched_tmp = 1;
            break;
        }
        pos += 1u + (size_t)payload;
    }
    CHECK(patched_tmp == 1, "located SPI_TMPRING_SIZE..SCRATCH_BASE_HI packet");
    CHECK(nvmtl_g1_exec_validate_ib(corrupted, ib.ndw, 1, 0, &vinfo) == NVMTL_G1_EXEC_ERR_VALIDATE,
          "validator rejects zero SPI_TMPRING_SIZE when draw has RSRC2.SCRATCH_EN=1");
}

/* ---- Test 5b: Clear-Only Pass (0 Draws + LOAD_CLEAR) & Stage 3 AIR_NIR_GFX Custom Shader ------------------------ */

static void test_clear_only_and_air_nir_custom(void)
{
    nvmtl_g1_gate_config gate_g1a = make_gate("native", 0);
    nvmtl_g1_gate_config gate_g1b = make_gate("native", 1);
    nvmtl_g1_exec_shader_set sh = make_phase9_shaders();

    /* Clear-only pass (0 draws + LOAD_CLEAR) is valid G1a and emits 1 fullscreen clear quad. */
    nvmtl_g1_render_pass_desc p_clear = make_pass(NVMTL_G1_FMT_BGRA8_UNORM, NVMTL_G1_LOAD_CLEAR,
                                                  0x00010A000000ull, NULL, 0u);
    uint32_t ib_buf[1024];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, ib_buf, 1024u);

    nvmtl_g1_exec_pass_input inp;
    memset(&inp, 0, sizeof inp);
    inp.gate = &gate_g1a;
    inp.pass = &p_clear;
    inp.shaders = &sh;
    inp.attr_ring_va = TEST_ATTR_RING_VA;
    inp.attr_ring_bytes = TEST_ATTR_RING_BYTES;
    inp.scratch_va = TEST_SCRATCH_VA;
    inp.scratch_bytes = TEST_SCRATCH_BYTES;

    nvmtl_g1_exec_result res;
    CHECK(nvmtl_g1_exec_encode_pass(&ib, &inp, &res) == NVMTL_G1_EXEC_OK, "clear-only G1a pass encodes OK");
    CHECK(res.emitted_clear_quad == 1 && res.draws_emitted == 1u, "clear-only pass emits exactly 1 clear quad");

    /* Stage 3 AIR_NIR_GFX custom VS/PS pair + RGBA16Float RT (G1b). */
    nvmtl_g1_draw_desc d_custom = make_textured_draw(601u, 0x00010B000000ull, NVMTL_G1_FMT_RGBA16_FLOAT,
                                                     NVMTL_G1_BLEND_PREMUL_SRCOVER, NVMTL_G1_FILTER_LINEAR,
                                                     0u, 0u, 1920u, 1080u);
    d_custom.pipeline.archetype = NVMTL_G1_SHADER_AIR_NIR_GFX;
    d_custom.pipeline.vs_isa_va = TEST_CUSTOM_VS_VA;
    d_custom.pipeline.ps_isa_va = TEST_CUSTOM_PS_VA;
    nvmtl_g1_render_pass_desc p_custom = make_pass(NVMTL_G1_FMT_RGBA16_FLOAT, NVMTL_G1_LOAD_LOAD,
                                                   0x00010C000000ull, &d_custom, 1u);
    nvmtl_gfx11_ib_init(&ib, ib_buf, 1024u);
    inp.gate = &gate_g1b;
    inp.pass = &p_custom;
    inp.fence_va = TEST_FENCE_VA;
    inp.fence_seq = 99ull;
    CHECK(nvmtl_g1_exec_encode_pass(&ib, &inp, &res) == NVMTL_G1_EXEC_OK,
          "Stage 3 AIR_NIR_GFX custom VS/PS + RGBA16Float pass encodes OK");

    nvmtl_g1_exec_validate_info vinfo;
    CHECK(nvmtl_g1_exec_validate_ib(ib_buf, ib.ndw, 1, 1, &vinfo) == NVMTL_G1_EXEC_OK,
          "validator accepts custom Stage 3 VS/PS IB");
    CHECK(vinfo.last_vs_isa_va == TEST_CUSTOM_VS_VA && vinfo.last_ps_isa_va == TEST_CUSTOM_PS_VA,
          "validator confirmed custom Stage 3 VS/PS ISA VAs");

    uint32_t cb_info = 0u, sx_down = 0xFFFFFFFFu;
    CHECK(ib_find_reg_write(ib_buf, ib.ndw, NVMTL_R_028C70_CB_COLOR0_INFO, &cb_info, NULL) &&
          (cb_info & 0x1Fu) == NVMTL_G1_V_028C70_COLOR_16_16_16_16 &&
          ((cb_info >> 8) & 0x7u) == NVMTL_G1_V_028C70_NUMBER_FLOAT,
          "RGBA16Float RT programmed as COLOR_16_16_16_16 + NUMBER_FLOAT");
    CHECK(ib_find_reg_write(ib_buf, ib.ndw, NVMTL_R_028754_SX_PS_DOWNCONVERT, &sx_down, NULL) && sx_down == 0u,
          "RGBA16Float disables SX downconvert (NO_CONVERSION=0)");

    /* Test 5c: Scratch ring fail-closed enforcement (missing/undersized scratch BO for SCRATCH_EN=1,
     * and clean SPI_TMPRING_SIZE=0 reset when all shaders have SCRATCH_EN=0). */
    nvmtl_g1_exec_pass_input inp_no_scratch = inp;
    inp_no_scratch.scratch_va = 0ull;
    inp_no_scratch.scratch_bytes = 0u;
    nvmtl_gfx11_ib_init(&ib, ib_buf, 1024u);
    CHECK(nvmtl_g1_exec_encode_pass(&ib, &inp_no_scratch, &res) == NVMTL_G1_EXEC_ERR_SCRATCH && ib.ndw == 0u,
          "missing scratch BO for SCRATCH_EN=1 shader fails closed with NVMTL_G1_EXEC_ERR_SCRATCH");

    /* Undersized scratch BO (< 2304B per wave) fails closed. */
    inp_no_scratch.scratch_va = TEST_SCRATCH_VA;
    inp_no_scratch.scratch_bytes = 1024u;
    nvmtl_gfx11_ib_init(&ib, ib_buf, 1024u);
    CHECK(nvmtl_g1_exec_encode_pass(&ib, &inp_no_scratch, &res) == NVMTL_G1_EXEC_ERR_SCRATCH && ib.ndw == 0u,
          "undersized scratch BO fails closed with NVMTL_G1_EXEC_ERR_SCRATCH");

    /* Zero-scratch shaders (SCRATCH_EN=0) encode cleanly with scratch_va=0 and emit SPI_TMPRING_SIZE=0. */
    nvmtl_g1_exec_shader_set sh_nosc = sh;
    sh_nosc.quad_vs.rsrc2 &= ~NVMTL_G1_RSRC2_SCRATCH_EN;
    sh_nosc.quad_vs.scratch_bytes_per_wave = 0u;
    sh_nosc.custom_vs.rsrc2 &= ~NVMTL_G1_RSRC2_SCRATCH_EN;
    sh_nosc.custom_vs.scratch_bytes_per_wave = 0u;
    sh_nosc.custom_ps.rsrc2 &= ~NVMTL_G1_RSRC2_SCRATCH_EN;
    sh_nosc.custom_ps.scratch_bytes_per_wave = 0u;
    inp_no_scratch.shaders = &sh_nosc;
    inp_no_scratch.scratch_va = 0ull;
    inp_no_scratch.scratch_bytes = 0u;
    nvmtl_gfx11_ib_init(&ib, ib_buf, 1024u);
    CHECK(nvmtl_g1_exec_encode_pass(&ib, &inp_no_scratch, &res) == NVMTL_G1_EXEC_OK &&
          res.tmpring_size_val == 0u && res.emitted_scratch_ring == 0,
          "SCRATCH_EN=0 pass encodes cleanly with explicit SPI_TMPRING_SIZE=0");
    uint32_t zero_tmp = 0xFFFFFFFFu;
    CHECK(ib_find_reg_write(ib_buf, ib.ndw, NVMTL_G1_R_0286E8_SPI_TMPRING_SIZE, &zero_tmp, NULL) && zero_tmp == 0u,
          "SCRATCH_EN=0 pass explicitly writes R_0286E8_SPI_TMPRING_SIZE = 0 to clear stale RADV state");

    /* Status name sanity & bad fence VA refusal. */
    CHECK(strcmp(nvmtl_g1_exec_status_name(NVMTL_G1_EXEC_OK), "ok") == 0, "status name ok");
    inp.fence_va = TEST_FENCE_VA + 4u; /* misaligned for 64-bit RELEASE_MEM fence */
    nvmtl_gfx11_ib_init(&ib, ib_buf, 1024u);
    CHECK(nvmtl_g1_exec_encode_pass(&ib, &inp, &res) == NVMTL_G1_EXEC_ERR_FENCE && ib.ndw == 0u,
          "misaligned 4B fence VA rejected fail-closed");
}

/* ---- Test 6: Fail-Closed Pre-Flight Refusal (MSAA / Depth-Stencil / Tiled / Shadow / Wave64) --------------------- */

static void test_fail_closed_preflight_refusals(void)
{
    nvmtl_g1_gate_config gate_native = make_gate("native", 0);
    nvmtl_g1_gate_config gate_shadow = make_gate("shadow", 0);
    nvmtl_g1_gate_config gate_radv   = make_gate("radv", 0);
    nvmtl_g1_exec_shader_set sh = make_phase9_shaders();

    uint32_t ib_buf[1024];
    memset(ib_buf, 0xCC, sizeof ib_buf);
    nvmtl_gfx11_ib ib;

    nvmtl_g1_draw_desc d = make_solid_draw(NVMTL_G1_BLEND_OPAQUE, 0u, 0u, 2560u, 1600u);
    nvmtl_g1_render_pass_desc base_pass = make_pass(NVMTL_G1_FMT_BGRA8_UNORM, NVMTL_G1_LOAD_LOAD,
                                                    0x000107000000ull, &d, 1u);

    nvmtl_g1_exec_pass_input inp;
    memset(&inp, 0, sizeof inp);
    inp.shaders = &sh;
    inp.attr_ring_va = TEST_ATTR_RING_VA;
    inp.attr_ring_bytes = TEST_ATTR_RING_BYTES;
    inp.scratch_va = TEST_SCRATCH_VA;
    inp.scratch_bytes = TEST_SCRATCH_BYTES;

    nvmtl_g1_exec_result res;

    /* 6a. RADV gate -> refuses with GATE_DISABLED, 0 dwords written. */
    nvmtl_gfx11_ib_init(&ib, ib_buf, 1024u);
    inp.gate = &gate_radv;
    inp.pass = &base_pass;
    CHECK(nvmtl_g1_exec_encode_pass(&ib, &inp, &res) == NVMTL_G1_EXEC_ERR_FALLBACK &&
          (res.verdict.fallback_mask & NVMTL_G1_FB_GATE_DISABLED) != 0ull && ib.ndw == 0u,
          "RADV gate refuses emission with GATE_DISABLED and 0 dwords");

    /* 6b. SHADOW gate -> eligible==1, execute_native==0 -> refuses PM4 emission! */
    nvmtl_gfx11_ib_init(&ib, ib_buf, 1024u);
    inp.gate = &gate_shadow;
    CHECK(nvmtl_g1_exec_encode_pass(&ib, &inp, &res) == NVMTL_G1_EXEC_ERR_FALLBACK &&
          res.verdict.eligible == 1 && res.verdict.execute_native == 0 && ib.ndw == 0u,
          "SHADOW mode refuses PM4 emission (strictly read-only)");

    /* 6c. MSAA surface -> refuses with NVMTL_G1_FB_MSAA and 0 dwords written. */
    nvmtl_g1_render_pass_desc p_msaa = base_pass;
    p_msaa.color[0].surface.sample_count = 4u;
    nvmtl_gfx11_ib_init(&ib, ib_buf, 1024u);
    inp.gate = &gate_native;
    inp.pass = &p_msaa;
    CHECK(nvmtl_g1_exec_encode_pass(&ib, &inp, &res) == NVMTL_G1_EXEC_ERR_FALLBACK &&
          (res.verdict.fallback_mask & NVMTL_G1_FB_MSAA) != 0ull && ib.ndw == 0u,
          "MSAA pass fails closed with exact NVMTL_G1_FB_MSAA bitmask");

    /* 6d. Depth/Stencil attachment -> refuses with NVMTL_G1_FB_DEPTH_STENCIL. */
    nvmtl_g1_render_pass_desc p_ds = base_pass;
    p_ds.has_depth_attachment = 1;
    nvmtl_gfx11_ib_init(&ib, ib_buf, 1024u);
    inp.pass = &p_ds;
    CHECK(nvmtl_g1_exec_encode_pass(&ib, &inp, &res) == NVMTL_G1_EXEC_ERR_FALLBACK &&
          (res.verdict.fallback_mask & NVMTL_G1_FB_DEPTH_STENCIL) != 0ull && ib.ndw == 0u,
          "depth/stencil pass fails closed with NVMTL_G1_FB_DEPTH_STENCIL");

    /* 6e. Tiled surface -> refuses with NVMTL_G1_FB_TILED_SURFACE. */
    nvmtl_g1_render_pass_desc p_tiled = base_pass;
    p_tiled.color[0].surface.tiling = NVMTL_G1_TILING_OPTIMAL_TILED;
    nvmtl_gfx11_ib_init(&ib, ib_buf, 1024u);
    inp.pass = &p_tiled;
    CHECK(nvmtl_g1_exec_encode_pass(&ib, &inp, &res) == NVMTL_G1_EXEC_ERR_FALLBACK &&
          (res.verdict.fallback_mask & NVMTL_G1_FB_TILED_SURFACE) != 0ull && ib.ndw == 0u,
          "optimal-tiled pass fails closed with NVMTL_G1_FB_TILED_SURFACE");

    /* 6f. Wave64 interlock violation -> refuses with NVMTL_G1_FB_WAVE64_INTERLOCK. */
    nvmtl_g1_draw_desc d_w64 = d;
    d_w64.pipeline.wave_size = 64u;
    nvmtl_g1_render_pass_desc p_w64 = make_pass(NVMTL_G1_FMT_BGRA8_UNORM, NVMTL_G1_LOAD_LOAD,
                                                0x000107000000ull, &d_w64, 1u);
    nvmtl_gfx11_ib_init(&ib, ib_buf, 1024u);
    inp.pass = &p_w64;
    CHECK(nvmtl_g1_exec_encode_pass(&ib, &inp, &res) == NVMTL_G1_EXEC_ERR_FALLBACK &&
          (res.verdict.fallback_mask & NVMTL_G1_FB_WAVE64_INTERLOCK) != 0ull && ib.ndw == 0u,
          "Wave64 draw fails closed with NVMTL_G1_FB_WAVE64_INTERLOCK");

    /* 6g. Buffer overflow / truncation safety: atomic rollback restores ib.ndw and never overruns cap. */
    uint32_t small_buf[128];
    const uint32_t canary = 0xDEADBEEFu;
    small_buf[127] = canary;
    nvmtl_gfx11_ib_init(&ib, small_buf, 127u);
    ib.ndw = 10u; /* Pre-existing dwords must remain intact on rollback */
    inp.pass = &base_pass;
    CHECK(nvmtl_g1_exec_encode_pass(&ib, &inp, &res) == NVMTL_G1_EXEC_ERR_OVERFLOW,
          "undersized IB buffer returns NVMTL_G1_EXEC_ERR_OVERFLOW");
    CHECK(ib.ndw == 10u && small_buf[127] == canary,
          "atomic rollback preserves prior ib.ndw and never overwrites past cap_dw");

    /* Verify buffer wasn't touched by any failed pre-flight call (0xCCCCCCCC intact at ib_buf[0]). */
    CHECK(ib_buf[0] == 0xCCCCCCCCu, "failed pre-flight calls never wrote a single dword into IB");
}

/* ---- Test 7: Shadow Dry-Run Profiler & Simulated WindowServer Frame Replay --------------------------------------- */

static void test_shadow_windowserver_frame_replay(void)
{
    nvmtl_g1_gate_config gate_shadow = make_gate("shadow", 0 /* G1a census */);
    nvmtl_g1_shadow_profile_t prof;
    nvmtl_g1_shadow_profile_init(&prof);

    /* Simulate 4 realistic WindowServer compositor frames in read-only SHADOW mode:
     *   Frame 0: 100% G1a eligible (clear + solid backdrop + 3 textured window quads).
     *   Frame 1: Mixed (1 eligible G1a pass + 1 fallback pass with depth/stencil 3D transform).
     *   Frame 2: Mixed (1 eligible G1a pass + 1 fallback pass with tiled MSAA surface + 1 rounded-rect G1b shader).
     *   Frame 3: All fallback (1 tiled surface pass + 1 depth/stencil pass).
     */
    nvmtl_g1_draw_desc g1a_draws[4];
    g1a_draws[0] = make_solid_draw(NVMTL_G1_BLEND_OPAQUE, 0u, 0u, 2560u, 1600u);
    g1a_draws[1] = make_textured_draw(501u, 0x000108000000ull, NVMTL_G1_FMT_BGRA8_UNORM,
                                      NVMTL_G1_BLEND_PREMUL_SRCOVER, NVMTL_G1_FILTER_LINEAR,
                                      40u, 40u, 1200u, 800u);
    g1a_draws[2] = make_textured_draw(502u, 0x000108400000ull, NVMTL_G1_FMT_BGRA8_UNORM,
                                      NVMTL_G1_BLEND_PREMUL_SRCOVER, NVMTL_G1_FILTER_LINEAR,
                                      600u, 200u, 1400u, 900u);
    g1a_draws[3] = make_textured_draw(503u, 0x000108800000ull, NVMTL_G1_FMT_RGBA8_UNORM,
                                      NVMTL_G1_BLEND_SRC_ALPHA_OVER, NVMTL_G1_FILTER_NEAREST,
                                      0u, 0u, 2560u, 48u);
    nvmtl_g1_render_pass_desc p_elig = make_pass(NVMTL_G1_FMT_BGRA8_UNORM, NVMTL_G1_LOAD_CLEAR,
                                                 0x000109000000ull, g1a_draws, 4u);

    nvmtl_g1_render_pass_desc p_ds = p_elig;
    p_ds.has_depth_attachment = 1;

    nvmtl_g1_render_pass_desc p_tiled_msaa = p_elig;
    p_tiled_msaa.color[0].surface.tiling = NVMTL_G1_TILING_OPTIMAL_TILED;
    p_tiled_msaa.color[0].surface.sample_count = 4u;

    nvmtl_g1_draw_desc g1b_draw = make_rounded_rect_draw(NVMTL_G1_BLEND_PREMUL_SRCOVER, 100u, 100u, 600u, 400u);
    nvmtl_g1_render_pass_desc p_rrect = make_pass(NVMTL_G1_FMT_BGRA8_UNORM, NVMTL_G1_LOAD_LOAD,
                                                  0x000109000000ull, &g1b_draw, 1u);

    nvmtl_g1_render_pass_desc p_tiled_only = p_elig;
    p_tiled_only.color[0].surface.tiling = NVMTL_G1_TILING_OPTIMAL_TILED;

    /* Frame 0: fully eligible */
    nvmtl_g1_shadow_profile_begin_frame(&prof);
    nvmtl_g1_pass_verdict v0;
    nvmtl_g1_shadow_profile_record_pass(&prof, &gate_shadow, &p_elig, &v0);
    CHECK(v0.eligible == 1 && v0.execute_native == 0, "Frame 0 pass shadow-eligible, never native-executed");
    nvmtl_g1_shadow_profile_end_frame(&prof);

    /* Frame 1: partially eligible */
    nvmtl_g1_shadow_profile_begin_frame(&prof);
    nvmtl_g1_shadow_profile_record_pass(&prof, &gate_shadow, &p_elig, NULL);
    nvmtl_g1_shadow_profile_record_pass(&prof, &gate_shadow, &p_ds, NULL);
    nvmtl_g1_shadow_profile_end_frame(&prof);

    /* Frame 2: partially eligible */
    nvmtl_g1_shadow_profile_begin_frame(&prof);
    nvmtl_g1_shadow_profile_record_pass(&prof, &gate_shadow, &p_elig, NULL);
    nvmtl_g1_shadow_profile_record_pass(&prof, &gate_shadow, &p_tiled_msaa, NULL);
    nvmtl_g1_shadow_profile_record_pass(&prof, &gate_shadow, &p_rrect, NULL);
    nvmtl_g1_shadow_profile_end_frame(&prof);

    /* Frame 3: all fallback */
    nvmtl_g1_shadow_profile_begin_frame(&prof);
    nvmtl_g1_shadow_profile_record_pass(&prof, &gate_shadow, &p_tiled_only, NULL);
    nvmtl_g1_shadow_profile_record_pass(&prof, &gate_shadow, &p_ds, NULL);
    nvmtl_g1_shadow_profile_end_frame(&prof);

    CHECK(prof.frames_total == 4u, "shadow profiler recorded 4 frames");
    CHECK(prof.frames_fully_eligible == 1u, "1 fully eligible frame");
    CHECK(prof.frames_partially_eligible == 2u, "2 partially eligible frames");
    CHECK(prof.frames_all_fallback == 1u, "1 all-fallback frame");
    CHECK(prof.totals.passes_total == 8u, "8 total passes observed");
    CHECK(prof.totals.passes_shadow_eligible == 3u && prof.totals.passes_native_ok == 0u,
          "3 shadow-eligible passes, 0 native executions");
    CHECK(prof.totals.passes_fallback == 5u, "5 fallback passes");
    CHECK(prof.totals.passes_tier_g1a == 3u, "3 G1a-tier passes");
    CHECK(prof.est_ib_dwords_total > 1500u && prof.max_frame_ib_dwords >= prof.max_pass_ib_dwords,
          "estimated PM4 dword budget accumulated across eligible passes");

    /* Top fallback reason ranking: depth_stencil (2) and tiled_surface (2) ahead of msaa (1) and unsupported_shader (1). */
    nvmtl_g1_shadow_reason_rank top[8];
    uint32_t ntop = nvmtl_g1_shadow_profile_top_reasons(&prof, top, 8u);
    CHECK(ntop == 4u, "4 distinct fallback reasons in histogram");
    CHECK(top[0].count == 2u && top[1].count == 2u && top[2].count == 1u && top[3].count == 1u,
          "top fallback reasons sorted descending");
    CHECK(top[0].bit == NVMTL_G1_FB_BIT_DEPTH_STENCIL && top[1].bit == NVMTL_G1_FB_BIT_TILED_SURFACE,
          "top-2 blockers are depth_stencil and tiled_surface");

    char summary[512];
    size_t slen = nvmtl_g1_shadow_profile_format_summary(&prof, summary, sizeof summary);
    CHECK(slen > 40u && strstr(summary, "frames=4") != NULL && strstr(summary, "depth_stencil:2") != NULL,
          "shadow summary formatter includes frame counts and top fallback histogram");

    /* Small buffer truncation safety for summary formatter. */
    char tiny[16];
    size_t tlen = nvmtl_g1_shadow_profile_format_summary(&prof, tiny, sizeof tiny);
    CHECK(tlen < sizeof tiny && tiny[tlen] == '\0', "summary formatter safely NUL-terminates on small buffer");

    printf("  %s\n", summary);
}

static void test_gfx11_spi_ps_input_invariant(void)
{
    nvmtl_g1_gate_config gate = make_gate("native", 1 /* allow_g1b */);
    nvmtl_g1_exec_shader_set sh = make_phase9_shaders();
    CHECK(sh.rounded_rect_ps.spi_ps_input_ena == 0x0F02u &&
          sh.rounded_rect_ps.spi_ps_input_addr == 0x0F02u,
          "rounded_rect_ps defaults to GFX11-valid SPI_PS_INPUT_ENA/ADDR=0x0F02");

    nvmtl_g1_draw_desc draw = make_rounded_rect_draw(NVMTL_G1_BLEND_SRC_ALPHA_OVER, 32u, 40u, 192u, 176u);
    nvmtl_g1_exec_draw_aux aux;
    memset(&aux, 0, sizeof aux);
    aux.dst_rect[0] = 36.0f; aux.dst_rect[1] = 44.0f; aux.dst_rect[2] = 220.0f; aux.dst_rect[3] = 212.0f;
    aux.corner_radius_px = 20.0f;
    aux.vs_ubo_va = TEST_UBO_VA + 0u;
    aux.ps_ubo_va = TEST_UBO_VA + 64u;

    nvmtl_g1_render_pass_desc pass = make_pass(NVMTL_G1_FMT_BGRA8_UNORM, NVMTL_G1_LOAD_DONT_CARE,
                                               0x000101000000ull, &draw, 1u);

    uint32_t buf[2048];
    nvmtl_g1_exec_validate_info vi;
    nvmtl_g1_exec_result res;
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, buf, sizeof buf / sizeof buf[0]);

    nvmtl_g1_exec_pass_input in;
    memset(&in, 0, sizeof in);
    in.gate = &gate;
    in.pass = &pass;
    in.draw_aux = &aux;
    in.shaders = &sh;
    in.attr_ring_va = TEST_ATTR_RING_VA;
    in.attr_ring_bytes = TEST_ATTR_RING_BYTES;
    in.scratch_va = TEST_SCRATCH_VA;
    in.scratch_bytes = TEST_SCRATCH_BYTES;

    /* 1. Valid rounded-rect PS (0x0F02) emits and passes IB validator. */
    CHECK(nvmtl_g1_exec_encode_pass(&ib, &in, &res) == NVMTL_G1_EXEC_OK,
          "rounded_rect_ps (0x0F02) encodes OK");
    CHECK(nvmtl_g1_exec_validate_ib(buf, ib.ndw, 1, 0, &vi) == NVMTL_G1_EXEC_OK &&
          vi.last_ps_input_ena == 0x0F02u && vi.last_ps_input_addr == 0x0F02u,
          "rounded_rect_ps (0x0F02) validates OK and records SPI_PS_INPUT_ENA/ADDR");

    /* 2. Negative tests: invalid SPI_PS_INPUT_ENA / ADDR rejected by both emit and validator. */
    const uint32_t bad_masks[] = { 0x00000F00u, 0x00001000u, 0x00000000u, 0x00000820u };
    for (size_t i = 0; i < sizeof bad_masks / sizeof bad_masks[0]; i++) {
        const uint32_t bad = bad_masks[i];
        nvmtl_g1_exec_shader_set bad_sh = sh;
        bad_sh.rounded_rect_ps.spi_ps_input_ena = bad;
        bad_sh.rounded_rect_ps.spi_ps_input_addr = bad;
        nvmtl_g1_exec_pass_input bad_in = in;
        bad_in.shaders = &bad_sh;
        uint32_t bad_buf[2048];
        nvmtl_gfx11_ib bad_ib;
        nvmtl_gfx11_ib_init(&bad_ib, bad_buf, sizeof bad_buf / sizeof bad_buf[0]);
        CHECK(nvmtl_g1_exec_encode_pass(&bad_ib, &bad_in, &res) == NVMTL_G1_EXEC_ERR_SHADER_META &&
              bad_ib.ndw == 0u,
              "invalid SPI_PS_INPUT_ENA/ADDR rejected atomically by encoder");

        /* Also tamper a valid IB in-place for ENA and ADDR separately and confirm validator rejects. */
        uint32_t tampered[2048];
        memcpy(tampered, buf, ib.ndw * sizeof(uint32_t));
        size_t pos = 0u;
        int patched_ena = 0, patched_addr = 0;
        while (pos < ib.ndw) {
            uint32_t hdr = tampered[pos];
            uint32_t op = (hdr >> 8) & 0xFFu;
            uint32_t cnt = (hdr >> 16) & 0x3FFFu;
            uint32_t plen = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
            if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) {
                uint32_t base = NVMTL_GFX11_CONTEXT_REG_BASE + ((tampered[pos + 1u] & 0xFFFFu) << 2);
                for (uint32_t j = 0u; j + 1u < plen; j++) {
                    uint32_t r = base + j * 4u;
                    if (r == NVMTL_R_0286CC_SPI_PS_INPUT_ENA) { tampered[pos + 2u + j] = bad; patched_ena = 1; }
                }
            }
            pos += 1u + (size_t)plen;
        }
        CHECK(patched_ena && nvmtl_g1_exec_validate_ib(tampered, ib.ndw, 1, 0, &vi) != NVMTL_G1_EXEC_OK,
              "validator rejects tampered SPI_PS_INPUT_ENA");

        memcpy(tampered, buf, ib.ndw * sizeof(uint32_t));
        pos = 0u;
        while (pos < ib.ndw) {
            uint32_t hdr = tampered[pos];
            uint32_t op = (hdr >> 8) & 0xFFu;
            uint32_t cnt = (hdr >> 16) & 0x3FFFu;
            uint32_t plen = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
            if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) {
                uint32_t base = NVMTL_GFX11_CONTEXT_REG_BASE + ((tampered[pos + 1u] & 0xFFFFu) << 2);
                for (uint32_t j = 0u; j + 1u < plen; j++) {
                    uint32_t r = base + j * 4u;
                    if (r == NVMTL_R_0286D0_SPI_PS_INPUT_ADDR) { tampered[pos + 2u + j] = bad; patched_addr = 1; }
                }
            }
            pos += 1u + (size_t)plen;
        }
        CHECK(patched_addr && nvmtl_g1_exec_validate_ib(tampered, ib.ndw, 1, 0, &vi) != NVMTL_G1_EXEC_OK,
              "validator rejects tampered SPI_PS_INPUT_ADDR");
    }
}

int main(void)
{
    test_phase9_meta_and_descriptors();
    test_gfx11_spi_ps_input_invariant();
    test_multilayer_compositor_pass();
    test_format_blend_scissor_matrix();
    test_inter_draw_hazard_barriers();
    test_attr_ring_validation_and_rejection();
    test_clear_only_and_air_nir_custom();
    test_fail_closed_preflight_refusals();
    test_shadow_windowserver_frame_replay();

    printf("test_native_render_g1_exec: %d passed, %d failed\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
