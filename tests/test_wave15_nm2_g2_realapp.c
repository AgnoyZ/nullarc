/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * tests/test_wave15_nm2_g2_realapp.c - Wave 15 W15-NM2 (Item 263) offline ASan/UBSan unit suite:
 *   - exhaustive Metal 1-source blend state -> GFX11 CB_BLENDn_CONTROL / SX_MRTn_BLEND_OPT matrix
 *     (15 factors x 5 ops, separate RGB/Alpha, MIN/MAX normalization, dual-source fail-closed),
 *   - per-draw dynamic raster state deltas (viewport/scissor/cull/winding/line-fill/blend-color/
 *     blend-state/CB_TARGET_MASK write mask) inside one G2 pass + IB validator,
 *   - multi-texture (up to 4 T#) + multi-sampler (up to 4 S#) pass classification, PS Set-0 BDA
 *     emission and validator acceptance.
 *
 * Strictly 100% offline: ZERO GPU calls, ZERO live mutations.
 */
#include "nvmtl_native_render_g2.h"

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

#define W15_ATTR_RING_VA   0xFFFF800000200000ull
#define W15_ATTR_RING_BYTES NVMTL_G2_ATTR_RING_DEFAULT_BYTES
#define W15_VS_ISA_VA      0x000100010000ull
#define W15_PS_ISA_VA      0x000100020000ull
#define W15_VS_UBO_VA      0x000100030000ull
#define W15_PS_UBO_VA      0x000100031000ull
#define W15_VBO_VA         0x000100040000ull
#define W15_RT0_VA         0x000100100000ull
#define W15_SET0_VA        0xFFFF800000500000ull

/* ---- Independent expected GFX11 tables (Mesa amdgfxregs.h GFX11, radv_translate_blend_*) ------------ */

static uint32_t mtl_factor_to_gfx11(uint32_t f)
{
    switch (f) {
    case 0u:  return 0u;   /* Zero */
    case 1u:  return 1u;   /* One */
    case 2u:  return 2u;   /* SourceColor */
    case 3u:  return 3u;   /* OneMinusSourceColor */
    case 4u:  return 4u;   /* SourceAlpha */
    case 5u:  return 5u;   /* OneMinusSourceAlpha */
    case 6u:  return 8u;   /* DestinationColor -> GFX11 DST_COLOR */
    case 7u:  return 9u;   /* OneMinusDestinationColor */
    case 8u:  return 6u;   /* DestinationAlpha -> GFX11 DST_ALPHA */
    case 9u:  return 7u;   /* OneMinusDestinationAlpha */
    case 10u: return 10u;  /* SourceAlphaSaturate */
    case 11u: return 11u;  /* BlendColor -> GFX11 CONSTANT_COLOR */
    case 12u: return 12u;  /* OneMinusBlendColor */
    case 13u: return 17u;  /* BlendAlpha -> GFX11 CONSTANT_ALPHA */
    case 14u: return 18u;  /* OneMinusBlendAlpha */
    default:  return 0xFFu;
    }
}

static uint32_t mtl_op_to_gfx11(uint32_t op)
{
    switch (op) {
    case 0u: return 0u; /* Add -> DST_PLUS_SRC */
    case 1u: return 1u; /* Subtract -> SRC_MINUS_DST */
    case 2u: return 4u; /* ReverseSubtract -> DST_MINUS_SRC */
    case 3u: return 2u; /* Min -> MIN_DST_SRC */
    case 4u: return 3u; /* Max -> MAX_DST_SRC */
    default: return 0xFFu;
    }
}

static uint32_t mtl_op_to_opt(uint32_t op)
{
    switch (op) {
    case 0u: return 1u; /* OPT_COMB_ADD */
    case 1u: return 2u; /* OPT_COMB_SUBTRACT */
    case 2u: return 5u; /* OPT_COMB_REVSUBTRACT */
    case 3u: return 3u; /* OPT_COMB_MIN */
    case 4u: return 4u; /* OPT_COMB_MAX */
    default: return 0xFFu;
    }
}

static uint32_t opt_factor(uint32_t f, int is_alpha)
{
    switch (f) {
    case 0u: return 0u;
    case 1u: return 1u;
    case 2u: return is_alpha ? 4u : 2u;
    case 3u: return is_alpha ? 5u : 3u;
    case 4u: return 4u;
    case 5u: return 5u;
    case 10u: return is_alpha ? 1u : 6u;
    default: return 7u;
    }
}

static int factor_uses_dst(uint32_t f)
{
    return f == 6u || f == 7u || f == 8u || f == 9u || f == 10u;
}

static void expect_blend(uint32_t sr, uint32_t dr, uint32_t srgbo, uint32_t sa, uint32_t da, uint32_t saop)
{
    nvmtl_g2_blend_state_t bs;
    memset(&bs, 0, sizeof bs);
    bs.enabled = 1;
    bs.src_rgb = sr; bs.dst_rgb = dr; bs.rgb_op = srgbo;
    bs.src_alpha = sa; bs.dst_alpha = da; bs.alpha_op = saop;
    uint32_t cb = 0u, sx = 0u;
    if (nvmtl_g2_encode_blend_state(&bs, &cb, &sx) != NVMTL_G2_OK) {
        g_fail++;
        fprintf(stderr, "FAIL: blend encode rejected valid state sr=%u dr=%u op=%u\n", sr, dr, srgbo);
        return;
    }
    uint32_t esr = sr, edr = dr, esa = sa, eda = da;
    if (srgbo == 3u || srgbo == 4u) esr = edr = 1u; /* MIN/MAX normalize */
    if (saop == 3u || saop == 4u) esa = eda = 1u;
    const uint32_t exp_cb =
        NVMTL_S_028780_COLOR_SRCBLEND(mtl_factor_to_gfx11(esr)) |
        NVMTL_S_028780_COLOR_COMB_FCN(mtl_op_to_gfx11(srgbo)) |
        NVMTL_S_028780_COLOR_DESTBLEND(mtl_factor_to_gfx11(edr)) |
        NVMTL_S_028780_ALPHA_SRCBLEND(mtl_factor_to_gfx11(esa)) |
        NVMTL_S_028780_ALPHA_COMB_FCN(mtl_op_to_gfx11(saop)) |
        NVMTL_S_028780_ALPHA_DESTBLEND(mtl_factor_to_gfx11(eda)) |
        NVMTL_S_028780_SEPARATE_ALPHA_BLEND(1u) | NVMTL_S_028780_ENABLE(1u);
    uint32_t osr = opt_factor(esr, 0), odr = opt_factor(edr, 0);
    uint32_t osa = opt_factor(esa, 1), oda = opt_factor(eda, 1);
    if (factor_uses_dst(esr)) odr = 7u;
    if (factor_uses_dst(esa)) oda = 7u;
    if (esr == 10u && (edr == 0u || edr == 4u || edr == 10u)) odr = 6u;
    const uint32_t exp_sx =
        NVMTL_S_028760_COLOR_SRC_OPT(osr) | NVMTL_S_028760_COLOR_DST_OPT(odr) |
        NVMTL_S_028760_COLOR_COMB_FCN(mtl_op_to_opt(srgbo)) |
        NVMTL_S_028760_ALPHA_SRC_OPT(osa) | NVMTL_S_028760_ALPHA_DST_OPT(oda) |
        NVMTL_S_028760_ALPHA_COMB_FCN(mtl_op_to_opt(saop));
    if (cb != exp_cb || sx != exp_sx) {
        g_fail++;
        fprintf(stderr, "FAIL: blend mismatch sr=%u dr=%u rop=%u sa=%u da=%u aop=%u cb=%08x/%08x sx=%08x/%08x\n",
                sr, dr, srgbo, sa, da, saop, cb, exp_cb, sx, exp_sx);
        return;
    }
    g_pass++;
}

static void test_blend_exhaustive(void)
{
    /* Disabled state. */
    {
        nvmtl_g2_blend_state_t off;
        memset(&off, 0, sizeof off);
        uint32_t cb = 99u, sx = 99u;
        CHECK(nvmtl_g2_encode_blend_state(&off, &cb, &sx) == NVMTL_G2_OK && cb == 0u &&
              sx == (NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_G2_V_028760_OPT_COMB_BLEND_DISABLED) |
                     NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_G2_V_028760_OPT_COMB_BLEND_DISABLED)),
              "blendingEnabled=0 encodes disabled CB_BLEND + BLEND_DISABLED SX opt");
    }
    /* 15 1-source factors x 5 ops with equal RGB/alpha. */
    for (uint32_t f = 0u; f <= 14u; f++)
        for (uint32_t op = 0u; op <= 4u; op++)
            expect_blend(f, f, op, f, f, op);

    /* Full RGB (sr, dr) x alpha (sa, da) cross with mixed ops. */
    const uint32_t ops[5] = { 0u, 1u, 2u, 3u, 4u };
    for (uint32_t sr = 0u; sr <= 14u; sr++) {
        for (uint32_t dr = 0u; dr <= 14u; dr++) {
            for (uint32_t sa = 0u; sa <= 14u; sa++) {
                const uint32_t da = (sr + dr + sa) % 15u;
                const uint32_t rop = ops[(sr + dr) % 5u];
                const uint32_t aop = ops[(sa + da + 1u) % 5u];
                expect_blend(sr, dr, rop, sa, da, aop);
            }
        }
    }

    /* Dual-source factors (Source1* 15..18) fail closed in every field. */
    for (uint32_t f = 15u; f <= 18u; f++) {
        for (uint32_t slot = 0u; slot < 4u; slot++) {
            nvmtl_g2_blend_state_t bs;
            memset(&bs, 0, sizeof bs);
            bs.enabled = 1;
            bs.src_rgb = 1u; bs.dst_rgb = 5u; bs.rgb_op = 0u;
            bs.src_alpha = 1u; bs.dst_alpha = 5u; bs.alpha_op = 0u;
            uint32_t *fields[4] = { &bs.src_rgb, &bs.dst_rgb, &bs.src_alpha, &bs.dst_alpha };
            *fields[slot] = f;
            uint32_t cb = 0u, sx = 0u;
            CHECK(nvmtl_g2_encode_blend_state(&bs, &cb, &sx) == NVMTL_G2_ERR_ARG,
                  "dual-source blender factor fails closed");
        }
    }
    /* Invalid op and invalid enabled value fail closed. */
    {
        nvmtl_g2_blend_state_t bs;
        memset(&bs, 0, sizeof bs);
        bs.enabled = 1;
        bs.src_rgb = 1u; bs.dst_rgb = 5u; bs.rgb_op = 5u;
        bs.src_alpha = 1u; bs.dst_alpha = 5u; bs.alpha_op = 0u;
        uint32_t cb = 0u, sx = 0u;
        CHECK(nvmtl_g2_encode_blend_state(&bs, &cb, &sx) == NVMTL_G2_ERR_ARG, "op > Max fails closed");
        bs.rgb_op = 0u;
        bs.enabled = 2;
        CHECK(nvmtl_g2_encode_blend_state(&bs, &cb, &sx) == NVMTL_G2_ERR_ARG, "enabled=2 fails closed");
    }
}

/* ---- Pass / draw fixtures --------------------------------------------------------------------------------------- */

static nvmtl_g2_color_target_t mk_rt(uint64_t va, uint32_t w, uint32_t h, nvmtl_g2_color_format_t fmt)
{
    nvmtl_g2_color_target_t rt;
    memset(&rt, 0, sizeof rt);
    const uint32_t bpp = nvmtl_g2_color_format_bpp(fmt);
    rt.gpu_va = va;
    rt.width = w;
    rt.height = h;
    rt.pitch_bytes = ((w * bpp) + 255u) & ~255u;
    rt.format = fmt;
    rt.blend = NVMTL_G2_BLEND_OPAQUE;
    rt.write_mask = 0xFu;
    return rt;
}

static nvmtl_g2_draw_t mk_draw(uint32_t mrt_count)
{
    nvmtl_g2_draw_t d;
    memset(&d, 0, sizeof d);
    d.vs.isa_va = W15_VS_ISA_VA;
    d.vs.wave_size = 32u;
    d.vs.rsrc1 = 0x082C0003u;
    d.vs.rsrc2 = 0x00000014u;
    d.vs.rsrc3 = 0x003FFFFDu;
    d.vs.rsrc4 = 0x01BF0001u;
    d.vs.vs_param_exports = 2u;
    d.vs.ubo_va = W15_VS_UBO_VA;
    d.vs.user_sgpr_count = 6u;

    d.ps.isa_va = W15_PS_ISA_VA;
    d.ps.wave_size = 32u;
    d.ps.rsrc1 = 0x002C0001u;
    d.ps.rsrc2 = 0x00000004u;
    d.ps.rsrc3 = 0x007F003Fu;
    d.ps.rsrc4 = 0x00020000u;
    d.ps.spi_ps_input_ena = NVMTL_S_0286CC_PERSP_CENTER_ENA(1u);
    d.ps.spi_ps_input_addr = NVMTL_S_0286CC_PERSP_CENTER_ENA(1u);
    d.ps.num_interp = 2u;
    d.ps.n_ps_input_cntl = 2u;
    d.ps.ubo_va = W15_PS_UBO_VA;
    d.ps.user_sgpr_count = 2u;
    uint32_t col_fmt = 0u, sh_mask = 0u;
    for (uint32_t i = 0u; i < mrt_count; i++) {
        col_fmt |= (NVMTL_V_028714_SPI_SHADER_FP16_ABGR << (i * 4u));
        sh_mask |= (0xFu << (i * 4u));
    }
    d.ps.spi_shader_col_format = col_fmt;
    d.ps.cb_shader_mask = sh_mask;

    d.prim_type = NVMTL_G2_PRIM_TRILIST;
    d.vbo_count = 1u;
    d.vbos[0].gpu_va = W15_VBO_VA;
    d.vbos[0].size_bytes = 4096u;
    d.vbos[0].stride_bytes = 32u;
    d.vbos[0].format = NVMTL_G2_VBO_FMT_R32G32B32A32_FLOAT;
    d.vertex_or_index_count = 3u;
    d.instance_count = 1u;
    return d;
}

static nvmtl_g2_pass_desc_t mk_pass(const nvmtl_g2_draw_t *draw, uint32_t mrt_count)
{
    nvmtl_g2_pass_desc_t p;
    memset(&p, 0, sizeof p);
    p.color_target_count = mrt_count;
    const uint64_t vas[4] = { W15_RT0_VA, W15_RT0_VA + 0x40000ull,
                              W15_RT0_VA + 0x80000ull, W15_RT0_VA + 0xC0000ull };
    for (uint32_t i = 0u; i < mrt_count && i < 4u; i++)
        p.color_targets[i] = mk_rt(vas[i], 64u, 64u, NVMTL_G2_COLOR_FMT_RGBA8_UNORM);
    p.sample_count = 1u;
    p.viewport.width = 64.0f;
    p.viewport.height = 64.0f;
    p.viewport.max_depth = 1.0f;
    p.raster.cull_mode = NVMTL_G2_CULL_BACK;
    p.raster.front_face = NVMTL_G2_FRONT_FACE_CCW;
    p.depth_stencil.depth_compare_op = NVMTL_G2_CMP_ALWAYS;
    p.attr_ring_va = W15_ATTR_RING_VA;
    p.attr_ring_bytes = W15_ATTR_RING_BYTES;
    p.draw_count = 1u;
    p.draws = draw;
    return p;
}

static int ib_reg_occurrences(const uint32_t *ib, size_t ndw, uint8_t kind, uint32_t reg,
                              uint32_t *vals, uint32_t max)
{
    uint32_t n = 0u;
    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (payload > ndw - pos - 1u) return -1;
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG || op == NVMTL_GFX11_PKT3_SET_SH_REG ||
            op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG || op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX) {
            if (payload < 2u) return -1;
            const uint32_t raw = ib[pos + 1u];
            const uint32_t idx = raw & 0xFFFFu;
            uint32_t base = 0u;
            uint8_t k = 0u;
            if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) {
                base = NVMTL_GFX11_CONTEXT_REG_BASE + idx * 4u; k = 0u;
            } else if (op == NVMTL_GFX11_PKT3_SET_SH_REG) {
                base = NVMTL_GFX11_SH_REG_BASE + idx * 4u; k = 1u;
            } else if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG) {
                base = NVMTL_GFX11_UCONFIG_REG_BASE + idx * 4u; k = 2u;
            } else {
                base = NVMTL_GFX11_UCONFIG_REG_BASE + idx * 4u;
                const uint32_t sel = raw >> 28;
                k = (sel == 1u) ? 3u : ((sel == 2u) ? 4u : 5u);
            }
            for (uint32_t i = 0u; i < payload - 1u; i++) {
                if (k == kind && base + i * 4u == reg && vals && n < max) vals[n++] = ib[pos + 2u + i];
            }
        }
        pos += 1u + (size_t)payload;
    }
    return (int)n;
}

static void init_draw_state(nvmtl_g2_draw_state_t *st, const nvmtl_g2_pass_desc_t *p)
{
    memset(st, 0, sizeof *st);
    st->viewport = p->viewport;
    st->has_scissor = 0;
    st->raster = p->raster;
    st->depth_stencil.depth_compare_op = NVMTL_G2_CMP_ALWAYS;
    st->depth_stencil.front_stencil.compare_op = NVMTL_G2_CMP_ALWAYS;
    st->depth_stencil.back_stencil.compare_op = NVMTL_G2_CMP_ALWAYS;
    for (uint32_t i = 0u; i < NVMTL_G2_MAX_COLOR_TARGETS; i++) st->write_mask[i] = 0xFu;
}

static void test_dynamic_per_draw_state_deltas(void)
{
    nvmtl_g2_draw_t draws[3];
    for (uint32_t i = 0u; i < 3u; i++) draws[i] = mk_draw(1u);
    nvmtl_g2_pass_desc_t p = mk_pass(draws, 1u);
    p.draw_count = 3u;

    /* Draw 0: opaque, full viewport, line fill off. */
    draws[0].has_draw_state = 1;
    init_draw_state(&draws[0].state, &p);
    draws[0].state.has_scissor = 1;
    draws[0].state.scissor = (nvmtl_g2_scissor_t){ 0u, 0u, 64u, 64u };
    draws[0].state.blend_color[0] = 0.0f;

    /* Draw 1: split viewport + scissor, cull front, CW winding, line fill, premul blend + blend color. */
    draws[1].has_draw_state = 1;
    init_draw_state(&draws[1].state, &p);
    draws[1].state.viewport = (nvmtl_g2_viewport_t){ 0.0f, 0.0f, 32.0f, 32.0f, 0.0f, 1.0f };
    draws[1].state.has_scissor = 1;
    draws[1].state.scissor = (nvmtl_g2_scissor_t){ 0u, 0u, 32u, 32u };
    draws[1].state.raster.cull_mode = NVMTL_G2_CULL_FRONT;
    draws[1].state.raster.front_face = NVMTL_G2_FRONT_FACE_CW;
    draws[1].state.raster.line_fill = 1;
    draws[1].state.has_blend_state[0] = 1;
    draws[1].state.blend_state[0] = (nvmtl_g2_blend_state_t){
        .enabled = 1,
        .src_rgb = NVMTL_G2_MTL_BLEND_BLEND_COLOR, .dst_rgb = NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA,
        .rgb_op = NVMTL_G2_MTL_BLEND_OP_ADD,
        .src_alpha = NVMTL_G2_MTL_BLEND_ONE, .dst_alpha = NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA,
        .alpha_op = NVMTL_G2_MTL_BLEND_OP_ADD,
    };
    draws[1].state.has_blend_color = 1;
    draws[1].state.blend_color[0] = 0.25f; draws[1].state.blend_color[1] = 0.5f;
    draws[1].state.blend_color[2] = 0.75f; draws[1].state.blend_color[3] = 1.0f;
    draws[1].state.write_mask[0] = 0x7u; /* RGB only */

    /* Draw 2: opposite quadrant viewport, cull off, subtract blend + alpha write mask. */
    draws[2].has_draw_state = 1;
    init_draw_state(&draws[2].state, &p);
    draws[2].state.viewport = (nvmtl_g2_viewport_t){ 32.0f, 32.0f, 32.0f, 32.0f, 0.0f, 1.0f };
    draws[2].state.has_scissor = 1;
    draws[2].state.scissor = (nvmtl_g2_scissor_t){ 32u, 32u, 32u, 32u };
    draws[2].state.raster.cull_mode = NVMTL_G2_CULL_NONE;
    draws[2].state.raster.front_face = NVMTL_G2_FRONT_FACE_CCW;
    draws[2].state.has_blend_state[0] = 1;
    draws[2].state.blend_state[0] = (nvmtl_g2_blend_state_t){
        .enabled = 1,
        .src_rgb = NVMTL_G2_MTL_BLEND_SOURCE_ALPHA, .dst_rgb = NVMTL_G2_MTL_BLEND_ONE,
        .rgb_op = NVMTL_G2_MTL_BLEND_OP_MAX,
        .src_alpha = NVMTL_G2_MTL_BLEND_ONE, .dst_alpha = NVMTL_G2_MTL_BLEND_ZERO,
        .alpha_op = NVMTL_G2_MTL_BLEND_OP_ADD,
    };
    draws[2].state.has_blend_color = 1;
    draws[2].state.blend_color[0] = 0.0f; draws[2].state.blend_color[1] = 0.0f;
    draws[2].state.blend_color[2] = 0.0f; draws[2].state.blend_color[3] = 0.0f;
    draws[2].state.write_mask[0] = 0x8u; /* Alpha only */

    nvmtl_gfx11_ib ib;
    uint32_t buf[65536u];
    memset(buf, 0, sizeof buf);
    nvmtl_gfx11_ib_init(&ib, buf, sizeof buf / sizeof buf[0]);
    nvmtl_g2_eligibility_t elig;
    nvmtl_g2_status_t est = nvmtl_g2_emit_pass(&ib, &p, &elig);
    if (est != NVMTL_G2_OK) fprintf(stderr, "dynamic emit failed: %s\n", nvmtl_g2_status_name(est));
    CHECK(est == NVMTL_G2_OK, "multi-draw dynamic state pass emits");

    nvmtl_g2_validate_info_t vi;
    memset(&vi, 0, sizeof vi);
    CHECK(nvmtl_g2_validate_ib_ex(buf, ib.ndw, 0, 1, &vi) == NVMTL_G2_OK &&
          vi.draw_packet_count == 3u && vi.state_delta_count >= 6u,
          "validated IB carries 3 draws and per-draw state deltas");

    /* Distinct per-draw values reached the hardware registers. */
    uint32_t vals[16];
    int n_sc = ib_reg_occurrences(buf, ib.ndw, 0u, NVMTL_R_028814_PA_SU_SC_MODE_CNTL, vals, 16);
    CHECK(n_sc >= 3, "PA_SU_SC_MODE_CNTL rewritten per draw (fill/cull/winding)");
    int saw_line_fill = 0, saw_cull_front = 0, saw_cull_none = 0;
    for (int i = 0; i < n_sc && i < 16; i++) {
        if ((vals[i] & NVMTL_G2_S_028814_POLY_MODE(3u)) == NVMTL_G2_S_028814_POLY_MODE(1u) &&
            (vals[i] & NVMTL_G2_S_028814_POLYMODE_FRONT_PTYPE(7u)) == NVMTL_G2_S_028814_POLYMODE_FRONT_PTYPE(1u))
            saw_line_fill = 1;
        if ((vals[i] & NVMTL_G2_S_028814_CULL_FRONT(1u)) != 0u) saw_cull_front = 1;
        if ((vals[i] & NVMTL_G2_S_028814_CULL_BACK(1u)) == 0u &&
            (vals[i] & NVMTL_G2_S_028814_CULL_FRONT(1u)) == 0u) saw_cull_none = 1;
    }
    CHECK(saw_line_fill && saw_cull_front && saw_cull_none,
          "PA_SU_SC_MODE_CNTL encodes line-fill, cull-front and cull-none across draws");

    int n_bc = ib_reg_occurrences(buf, ib.ndw, 0u, NVMTL_G2_R_028414_CB_BLEND_RED, vals, 16);
    CHECK(n_bc >= 2, "CB_BLEND_RED rewritten when per-draw blend color changes");
    uint32_t f025 = 0u;
    memcpy(&f025, &(float){ 0.25f }, 4u);
    int saw_bc = 0;
    for (int i = 0; i < n_bc && i < 16; i++) if (vals[i] == f025) saw_bc = 1;
    CHECK(saw_bc, "CB_BLEND_RED carries draw 1 blend color 0.25f");

    int n_cb = ib_reg_occurrences(buf, ib.ndw, 0u, NVMTL_G2_CB_BLEND_CONTROL(0u), vals, 16);
    CHECK(n_cb >= 3, "CB_BLEND0_CONTROL rewritten per draw when blend state changes");

    int n_tm = ib_reg_occurrences(buf, ib.ndw, 0u, NVMTL_R_028238_CB_TARGET_MASK, vals, 16);
    CHECK(n_tm >= 3 && vals[n_tm - 1] == 0x8u, "CB_TARGET_MASK tracks per-draw write mask (final 0x8)");

    /* Invalid blend state (dual-source) rejects the pass fail-closed. */
    draws[2].state.blend_state[0].src_rgb = NVMTL_G2_MTL_BLEND_SOURCE1_COLOR;
    nvmtl_g2_eligibility_t bad = nvmtl_g2_classify_pass(&p);
    CHECK(!bad.eligible && (bad.reject_mask & NVMTL_G2_REJECT_BLEND_OR_RASTER) != 0u,
          "dual-source per-draw blend state rejects pass fail-closed");
}

static void test_multi_texture_sampler_pass(void)
{
    nvmtl_g2_draw_t draw = mk_draw(1u);
    draw.ps_uses_textures = 1;
    draw.ps.user_sgpr_count = 4u; /* 1 buffer BDA (2) + Set-0 table BDA (2) */
    nvmtl_g2_pass_desc_t p = mk_pass(&draw, 1u);
    p.n_frag_textures = 4u;
    p.n_frag_samplers = 4u;
    p.set0_table_va = W15_SET0_VA;

    nvmtl_g2_eligibility_t elig = nvmtl_g2_classify_pass(&p);
    CHECK(elig.eligible, "4 T# + 4 S# pass classifies eligible");

    nvmtl_gfx11_ib ib;
    uint32_t buf[65536u];
    memset(buf, 0, sizeof buf);
    nvmtl_gfx11_ib_init(&ib, buf, sizeof buf / sizeof buf[0]);
    nvmtl_g2_status_t est = nvmtl_g2_emit_pass(&ib, &p, &elig);
    if (est != NVMTL_G2_OK) fprintf(stderr, "multitex emit failed: %s\n", nvmtl_g2_status_name(est));
    CHECK(est == NVMTL_G2_OK, "4 T# + 4 S# pass emits");

    /* PS USER_DATA_PS[2:3] carries the Set-0 table BDA after the 1 buffer BDA at [0:1]. */
    uint32_t ud_lo[4], ud_hi[4];
    int nlo = ib_reg_occurrences(buf, ib.ndw, 1u, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 8u, ud_lo, 4);
    int nhi = ib_reg_occurrences(buf, ib.ndw, 1u, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 12u, ud_hi, 4);
    CHECK(nlo >= 1 && nhi >= 1 &&
          ud_lo[nlo - 1] == (uint32_t)(W15_SET0_VA & 0xFFFFFFFFull) &&
          ud_hi[nhi - 1] == (uint32_t)(W15_SET0_VA >> 32),
          "PS USER_DATA_PS[2:3] = Set-0 table BDA lo/hi");

    nvmtl_g2_validate_info_t vi;
    CHECK(nvmtl_g2_validate_ib_ex(buf, ib.ndw, 0, 1, &vi) == NVMTL_G2_OK, "multitex IB validates");

    /* Over-limit texture/sampler counts fail closed. */
    p.n_frag_textures = NVMTL_G2_MAX_FRAG_TEXTURES + 1u;
    elig = nvmtl_g2_classify_pass(&p);
    CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_TEXTURE_DESC) != 0u,
          "5 fragment textures reject fail-closed");
    p.n_frag_textures = 4u;
    p.n_frag_samplers = NVMTL_G2_MAX_FRAG_TEXTURES + 1u;
    elig = nvmtl_g2_classify_pass(&p);
    CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_TEXTURE_DESC) != 0u,
          "5 fragment samplers reject fail-closed");
    p.n_frag_textures = 0u; p.n_frag_samplers = 0u;
    p.set0_table_va = 0ull;
}

static void test_pass_level_blend_state_and_color(void)
{
    nvmtl_g2_draw_t draw = mk_draw(1u);
    nvmtl_g2_pass_desc_t p = mk_pass(&draw, 1u);
    p.color_targets[0].has_blend_state = 1;
    p.color_targets[0].blend_state = (nvmtl_g2_blend_state_t){
        .enabled = 1,
        .src_rgb = NVMTL_G2_MTL_BLEND_ONE, .dst_rgb = NVMTL_G2_MTL_BLEND_ONE,
        .rgb_op = NVMTL_G2_MTL_BLEND_OP_ADD,
        .src_alpha = NVMTL_G2_MTL_BLEND_ONE, .dst_alpha = NVMTL_G2_MTL_BLEND_ONE,
        .alpha_op = NVMTL_G2_MTL_BLEND_OP_ADD,
    };
    p.color_targets[0].write_mask = 0x7u;
    p.has_blend_color = 1;
    p.blend_color[0] = 0.125f; p.blend_color[1] = 0.25f;
    p.blend_color[2] = 0.5f; p.blend_color[3] = 1.0f;

    nvmtl_gfx11_ib ib;
    uint32_t buf[65536u];
    memset(buf, 0, sizeof buf);
    nvmtl_gfx11_ib_init(&ib, buf, sizeof buf / sizeof buf[0]);
    nvmtl_g2_status_t est = nvmtl_g2_emit_pass(&ib, &p, NULL);
    CHECK(est == NVMTL_G2_OK, "pass-level full blend state + blend color emits");

    uint32_t vals[8];
    int nbc = ib_reg_occurrences(buf, ib.ndw, 0u, NVMTL_G2_R_028418_CB_BLEND_GREEN, vals, 8);
    uint32_t f025 = 0u;
    memcpy(&f025, &(float){ 0.25f }, 4u);
    CHECK(nbc >= 1 && vals[nbc - 1] == f025, "pass-level CB_BLEND_GREEN = 0.25f");

    nvmtl_g2_validate_info_t vi;
    CHECK(nvmtl_g2_validate_ib_ex(buf, ib.ndw, 0, 1, &vi) == NVMTL_G2_OK, "pass blend state IB validates");

    /* Non-finite blend color rejects the pass fail-closed. */
    p.blend_color[1] = NAN;
    nvmtl_g2_eligibility_t bad = nvmtl_g2_classify_pass(&p);
    CHECK(!bad.eligible && (bad.reject_mask & NVMTL_G2_REJECT_BLEND_OR_RASTER) != 0u,
          "non-finite blend color rejects pass fail-closed");
}

int main(void)
{
    test_blend_exhaustive();
    test_dynamic_per_draw_state_deltas();
    test_multi_texture_sampler_pass();
    test_pass_level_blend_state_and_color();
    printf("test_wave15_nm2_g2_realapp: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
