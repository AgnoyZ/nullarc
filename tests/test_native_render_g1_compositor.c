/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: MIT
 *
 * test_native_render_g1_compositor.c - Offline ASan+UBSan unit test suite for Item 173 (P5-2):
 *   1. Exact GFX11 CB_BLEND0_CONTROL / CB_COLOR_CONTROL / SX_MRT0_BLEND_OPT / CB_TARGET_MASK
 *      encoding across Replace, Premultiplied SrcOver, Straight Alpha, Additive, partial
 *      writeMask, and fail-closed rejection of unsupported blend factors/ops/logic ops.
 *   2. Overflow-safe dynamic scissor clamping (PA_SC_GENERIC_SCISSOR_TL/BR) + empty-scissor no-op.
 *   3. CB_COLOR0_INFO NUMBER_UNORM vs NUMBER_SRGB and COMP_SWAP BGRA vs RGBA validation.
 *   4. Multi-layer textured + solid quad compositing PM4 emission:
 *        - Per-draw blend + scissor + writeMask + texture/sampler switching,
 *        - Cold VRS 1x1 reset (PA_SC_VRS_OVERRIDE_CNTL=0, GE_VRS_RATE=0) & 1x sample-locs,
 *        - All 5 proven GFX11 hardware invariants verified on emitted IBs,
 *        - Fail-closed unsupported blend / unsupported format rejection with 0 GPU submits.
 *   5. Opt-in shadow pixel diff framework (nvmtl_native_render_shadow_diff.h/.c):
 *        - Default-OFF zero-overhead fast path (no comparison, no telemetry mutation),
 *        - Exact match, within-tolerance (max_delta <= 1), tolerance=0 strictness,
 *        - Padded row stride (e.g. 44800B), BGRA8 vs RGBA8 canonicalization,
 *        - ROI/scissor rect masking + clamping,
 *        - Mismatch bounding box + sanitized first-N coordinates,
 *        - Telemetry counters & sanitized formatters.
 *
 * ZERO live GPU submissions, ZERO IOKit calls, ZERO Metal/Vulkan calls.
 */
#define _POSIX_C_SOURCE 200809L

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_air_nir_loader.h"
#include "nvmtl_native_render_g1_runtime.h"
#include "nvmtl_native_render_shadow_diff.h"
#include "nvmtl_pm4_compute.h"
#include "nvmtl_pm4_gfx11_render.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (cond) {                                                                                \
            g_pass++;                                                                              \
        } else {                                                                                   \
            g_fail++;                                                                              \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));                      \
        }                                                                                          \
    } while (0)

/* ---- Test Helpers & Mock Compiler/Submit IO --------------------------------------------------------------------- */

#define C_ATTR_RING_VA  0xFFFF800000100000ull
#define C_ATTR_RING_SZ  0x00010000u
#define C_SET0_VA       0xFFFF800000200000ull
#define C_SCRATCH_VA    0x000100020000ull
#define C_RT_VA         0x000100040000ull
#define C_RT_VA_A       0x000200040000ull
#define C_TEX0_VA       0x000100080000ull
#define C_TEX0_VA_A     0x000200080000ull
#define C_TEX1_VA       0x0001000C0000ull
#define C_TEX1_VA_A     0x0002000C0000ull
#define C_VS_UBO_VA     0x000100100000ull
#define C_VS_UBO_VA_A   0x000200100000ull
#define C_PS_UBO_VA     0x000100110000ull
#define C_PS_UBO_VA_A   0x000200110000ull
#define C_FENCE_VA      0x000100120000ull
#define C_VS_ISA_VA     0x000100200000ull
#define C_SOLID_PS_VA   0x000100210000ull
#define C_TEX_PS_VA     0x000100220000ull

static uint8_t *alloc_isa3(uint32_t d0, uint32_t d1, uint32_t d2)
{
    uint8_t *p = (uint8_t *)malloc(12u);
    if (!p) return NULL;
    memcpy(p + 0u, &d0, 4u);
    memcpy(p + 4u, &d1, 4u);
    memcpy(p + 8u, &d2, 4u);
    return p;
}

typedef struct {
    int calls;
    int vs_calls;
    int solid_calls;
    int tex_calls;
} mock_comp_ctx;

static int mock_compile_fn(const char *air, uint32_t stage, int allow_textures,
                           nvmtl_g1_runtime_compiled_shader *out, void *ctx)
{
    mock_comp_ctx *mc = (mock_comp_ctx *)ctx;
    mc->calls++;
    (void)air;
    memset(out, 0, sizeof *out);
    out->stage = stage;
    out->wave_size = 32u;
    out->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    if (stage == NULLARC_AIR_NIR_STAGE_VERTEX) {
        mc->vs_calls++;
        out->isa = alloc_isa3(NVMTL_G1_NGG_VS_SGPR_PREFIX_DW0, 0xBF800000u, NVMTL_GFX11_S_ENDPGM);
        out->isa_bytes = 12u;
        out->rsrc1 = 0x082C0003u;
        out->rsrc2 = 0x0000000Du;
        out->rsrc3 = 0x003FFFFFu;
        out->rsrc4 = 0x03800001u;
        out->scratch_bytes_per_wave = 2304u;
        out->user_sgprs = 6u;
        out->spi_vs_out_config = 0u;
        out->spi_shader_pos_format = 4u;
        out->vs_param_exports = 1u;
        out->vs_has_attr_ring = 1u;
    } else if (allow_textures) {
        mc->tex_calls++;
        out->isa = alloc_isa3(0xBF800000u, 0xBF800000u, NVMTL_GFX11_S_ENDPGM);
        out->isa_bytes = 12u;
        out->rsrc1 = 0x022CC001u;
        out->rsrc2 = 0x00000009u;
        out->rsrc3 = 0x007F003Fu;
        out->rsrc4 = 0x00040000u;
        out->scratch_bytes_per_wave = 1024u;
        out->user_sgprs = 4u;
        out->has_textures = 1u;
        out->n_textures = 1u;
        out->n_samplers = 1u;
        out->spi_ps_input_ena = 2u;
        out->spi_ps_input_addr = 2u;
        out->spi_ps_in_control = 0x00008001u;
        out->spi_shader_col_format = 4u;
        out->cb_shader_mask = 0xFu;
        out->spi_baryc_cntl = NVMTL_G1_SPI_BARYC_CNTL_SAMPLE_LOC;
        out->db_shader_control = NVMTL_G1_DB_SHADER_Z_ORDER_EARLY_LATE;
        out->spi_ps_input_cntl_count = 1u;
        out->spi_ps_input_cntl[0] = 0u;
    } else {
        mc->solid_calls++;
        out->isa = alloc_isa3(0xBF800000u, 0xBF800000u, NVMTL_GFX11_S_ENDPGM);
        out->isa_bytes = 12u;
        out->rsrc1 = 0x002C0001u;
        out->rsrc2 = 0x00000004u;
        out->rsrc3 = 0x007F003Fu;
        out->rsrc4 = 0x00020000u;
        out->user_sgprs = 2u;
        out->spi_ps_input_ena = 2u;
        out->spi_ps_input_addr = 2u;
        out->spi_ps_in_control = 0x00008000u;
        out->spi_shader_col_format = 4u;
        out->cb_shader_mask = 0xFu;
        out->spi_baryc_cntl = NVMTL_G1_SPI_BARYC_CNTL_SAMPLE_LOC;
        out->db_shader_control = NVMTL_G1_DB_SHADER_Z_ORDER_EARLY_LATE;
    }
    return out->isa ? 0 : -1;
}

typedef struct {
    int submit_calls;
    uint32_t reg_calls;
    uint32_t last_ib[NVMTL_G1_RUNTIME_MAX_IB_DWORDS];
    uint32_t last_ib_dw;
} mock_io_ctx;

static int mock_reg_isa(void *ctx, const uint32_t *isa, uint32_t dwords, uint64_t *out_va)
{
    mock_io_ctx *m = (mock_io_ctx *)ctx;
    (void)isa; (void)dwords;
    const uint32_t n = m->reg_calls++;
    if (n == 0u) *out_va = C_VS_ISA_VA;
    else if (n == 1u) *out_va = C_SOLID_PS_VA;
    else *out_va = C_TEX_PS_VA;
    return 0;
}

static int mock_alloc_scratch(void *ctx, uint32_t bpw, uint32_t waves, uint64_t *va, uint32_t *bytes)
{
    (void)ctx;
    *va = C_SCRATCH_VA;
    *bytes = bpw * (waves ? waves : 1u);
    return 0;
}

static int mock_submit_ib(void *ctx, const uint32_t *ib, uint32_t dwords,
                          const uint64_t *pva, const uint64_t *psz, uint32_t np, uint64_t *seq)
{
    mock_io_ctx *m = (mock_io_ctx *)ctx;
    (void)pva; (void)psz; (void)np;
    m->submit_calls++;
    if (dwords <= NVMTL_G1_RUNTIME_MAX_IB_DWORDS) {
        memcpy(m->last_ib, ib, (size_t)dwords * sizeof(uint32_t));
        m->last_ib_dw = dwords;
    }
    *seq = (uint64_t)m->submit_calls;
    return 0;
}

static nvmtl_g1_surface_desc make_surf(uint64_t id, uint32_t w, uint32_t h,
                                       nvmtl_g1_pixel_format fmt, uint64_t va_b, uint64_t va_a)
{
    nvmtl_g1_surface_desc s;
    memset(&s, 0, sizeof s);
    s.surface_id = id;
    s.tex_type = NVMTL_G1_TEX_2D;
    s.format = fmt;
    s.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
    s.width = w;
    s.height = h;
    s.sample_count = 1u;
    s.array_length = 1u;
    s.row_pitch_bytes = ((w * 4u) + 255u) & ~255u;
    s.alloc_bytes = (uint64_t)s.row_pitch_bytes * (uint64_t)h;
    s.vmid_b_va = va_b;
    s.vmid_a_va = va_a;
    return s;
}

typedef struct {
    uint32_t cb_blend0[16];
    uint32_t n_cb_blend0;
    uint32_t cb_target_mask[16];
    uint32_t n_cb_target_mask;
    uint32_t cb_color_control[8];
    uint32_t n_cb_color_control;
    uint32_t cb_color0_info[8];
    uint32_t n_cb_color0_info;
    uint32_t gen_scissor_tl[16];
    uint32_t gen_scissor_br[16];
    uint32_t n_gen_scissor;
    uint32_t spi_baryc[8];
    uint32_t n_spi_baryc;
    uint32_t draws;
    int saw_vrs_override_zero;
    int saw_ge_vrs_zero;
    uint32_t sample_loc_zero_mask;
} ib_reg_trace;

static void trace_ib_regs(const uint32_t *ib, uint32_t ndw, ib_reg_trace *t)
{
    memset(t, 0, sizeof *t);
    size_t pos = 0u;
    while (pos < (size_t)ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t pay = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (1u + (size_t)pay > (size_t)ndw - pos) break;

        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG && pay >= 2u) {
            const uint32_t base = NVMTL_GFX11_CONTEXT_REG_BASE + ((ib[pos + 1u] & 0xFFFFu) << 2);
            const uint32_t nv = pay - 1u;
            for (uint32_t i = 0u; i < nv; i++) {
                const uint32_t r = base + i * 4u;
                const uint32_t v = ib[pos + 2u + i];
                if (r == NVMTL_R_028780_CB_BLEND0_CONTROL && t->n_cb_blend0 < 16u)
                    t->cb_blend0[t->n_cb_blend0++] = v;
                else if (r == NVMTL_R_028238_CB_TARGET_MASK && t->n_cb_target_mask < 16u)
                    t->cb_target_mask[t->n_cb_target_mask++] = v;
                else if (r == NVMTL_R_028808_CB_COLOR_CONTROL && t->n_cb_color_control < 8u)
                    t->cb_color_control[t->n_cb_color_control++] = v;
                else if (r == NVMTL_R_028C70_CB_COLOR0_INFO && t->n_cb_color0_info < 8u)
                    t->cb_color0_info[t->n_cb_color0_info++] = v;
                else if (r == NVMTL_R_0286E0_SPI_BARYC_CNTL && t->n_spi_baryc < 8u)
                    t->spi_baryc[t->n_spi_baryc++] = v;
                else if (r == NVMTL_R_0283D0_PA_SC_VRS_OVERRIDE_CNTL && v == 0u)
                    t->saw_vrs_override_zero = 1;
                else if (r == NVMTL_R_028BF8_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0 && v == 0u)
                    t->sample_loc_zero_mask |= 1u;
                else if (r == NVMTL_R_028C08_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y0_0 && v == 0u)
                    t->sample_loc_zero_mask |= 2u;
                else if (r == NVMTL_R_028C18_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y1_0 && v == 0u)
                    t->sample_loc_zero_mask |= 4u;
                else if (r == NVMTL_R_028C28_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y1_0 && v == 0u)
                    t->sample_loc_zero_mask |= 8u;
            }
            if (base == NVMTL_R_028240_PA_SC_GENERIC_SCISSOR_TL && nv == 2u && t->n_gen_scissor < 16u) {
                t->gen_scissor_tl[t->n_gen_scissor] = ib[pos + 2u];
                t->gen_scissor_br[t->n_gen_scissor] = ib[pos + 3u];
                t->n_gen_scissor++;
            }
        } else if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG && pay >= 2u) {
            const uint32_t base = NVMTL_GFX11_UCONFIG_REG_BASE + ((ib[pos + 1u] & 0xFFFFu) << 2);
            if (base == NVMTL_R_03098C_GE_VRS_RATE && ib[pos + 2u] == 0u)
                t->saw_ge_vrs_zero = 1;
        } else if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) {
            t->draws++;
        }
        pos += 1u + (size_t)pay;
    }
}

/* ---- Test 1: Blend State, WriteMask, Scissor, and CB0 Format Encoders ------------------------------------------- */

static void test_blend_scissor_and_cb0_encoders(void)
{
    /* Write mask Metal (R=8,G=4,B=2,A=1) -> GFX11 CB_TARGET_MASK (R=1,G=2,B=4,A=8). */
    uint32_t cm = 0u;
    CHECK(nvmtl_g1_runtime_mtl_write_mask_to_cb_target_mask(NVMTL_G1_MTL_WRITE_MASK_ALL, &cm) == 0 && cm == 0xFu,
          "writeMask All -> 0xF");
    CHECK(nvmtl_g1_runtime_mtl_write_mask_to_cb_target_mask(NVMTL_G1_MTL_WRITE_MASK_RGB, &cm) == 0 && cm == 0x7u,
          "writeMask RGB (0xE) -> GFX11 0x7 (R|G|B)");
    CHECK(nvmtl_g1_runtime_mtl_write_mask_to_cb_target_mask(NVMTL_G1_MTL_WRITE_MASK_RED, &cm) == 0 && cm == 0x1u,
          "writeMask Red (0x8) -> GFX11 0x1");
    CHECK(nvmtl_g1_runtime_mtl_write_mask_to_cb_target_mask(NVMTL_G1_MTL_WRITE_MASK_ALPHA, &cm) == 0 && cm == 0x8u,
          "writeMask Alpha (0x1) -> GFX11 0x8");
    CHECK(nvmtl_g1_runtime_mtl_write_mask_to_cb_target_mask(NVMTL_G1_MTL_WRITE_MASK_NONE, &cm) == 0 && cm == 0x0u,
          "writeMask None (0x0) -> GFX11 0x0");
    CHECK(nvmtl_g1_runtime_mtl_write_mask_to_cb_target_mask(0x10u, &cm) != 0,
          "out-of-range writeMask rejected");

    nvmtl_g1_mtl_blend_desc bd;
    nvmtl_g1_compositor_blend_regs br;

    /* 1. Blend OFF (replace). */
    memset(&bd, 0, sizeof bd);
    bd.blending_enabled = 0;
    bd.mtl_write_mask = NVMTL_G1_MTL_WRITE_MASK_ALL;
    CHECK(nvmtl_g1_runtime_encode_blend_state(&bd, &br) == 0 &&
          br.mode == NVMTL_G1_COMP_BLEND_REPLACE &&
          br.cb_blend0_control == 0x00000000u &&
          br.cb_color_control == 0x00CC0010u &&
          br.cb_target_mask == 0xFu,
          "Blend OFF encodes exact CB_BLEND0=0, CB_COLOR_CONTROL=0x00CC0010");

    /* 2. Premultiplied SrcOver: (ONE, ONE_MINUS_SRC_ALPHA, ADD). */
    memset(&bd, 0, sizeof bd);
    bd.blending_enabled = 1;
    bd.rgb_op = NVMTL_G1_MTL_BLEND_OP_ADD;
    bd.alpha_op = NVMTL_G1_MTL_BLEND_OP_ADD;
    bd.src_rgb = NVMTL_G1_MTL_BLEND_ONE;
    bd.dst_rgb = NVMTL_G1_MTL_BLEND_ONE_MINUS_SRC_ALPHA;
    bd.src_alpha = NVMTL_G1_MTL_BLEND_ONE;
    bd.dst_alpha = NVMTL_G1_MTL_BLEND_ONE_MINUS_SRC_ALPHA;
    bd.mtl_write_mask = NVMTL_G1_MTL_WRITE_MASK_ALL;
    CHECK(nvmtl_g1_runtime_encode_blend_state(&bd, &br) == 0 &&
          br.mode == NVMTL_G1_COMP_BLEND_PREMUL_SRCOVER &&
          br.cb_blend0_control == 0x65010501u &&
          br.cb_color_control == 0x00CC0010u &&
          br.cb_target_mask == 0xFu,
          "Premul SrcOver encodes exact CB_BLEND0=0x65010501");

    /* 3. Straight Alpha (alpha_src=ONE and alpha_src=SRC_ALPHA) + RGB-only writeMask. */
    bd.src_rgb = NVMTL_G1_MTL_BLEND_SRC_ALPHA;
    bd.dst_rgb = NVMTL_G1_MTL_BLEND_ONE_MINUS_SRC_ALPHA;
    bd.src_alpha = NVMTL_G1_MTL_BLEND_ONE;
    bd.dst_alpha = NVMTL_G1_MTL_BLEND_ONE_MINUS_SRC_ALPHA;
    bd.mtl_write_mask = NVMTL_G1_MTL_WRITE_MASK_RGB;
    CHECK(nvmtl_g1_runtime_encode_blend_state(&bd, &br) == 0 &&
          br.mode == NVMTL_G1_COMP_BLEND_STRAIGHT_ALPHA &&
          br.cb_blend0_control == 0x65010504u &&
          br.cb_target_mask == 0x7u,
          "Straight Alpha (a_src=ONE) + RGB mask encodes CB_BLEND0=0x65010504, mask=0x7");

    bd.src_alpha = NVMTL_G1_MTL_BLEND_SRC_ALPHA;
    CHECK(nvmtl_g1_runtime_encode_blend_state(&bd, &br) == 0 &&
          br.mode == NVMTL_G1_COMP_BLEND_STRAIGHT_ALPHA &&
          br.cb_blend0_control == 0x65040504u,
          "Straight Alpha (a_src=SRC_ALPHA) encodes CB_BLEND0=0x65040504");

    /* 4. Additive: (ONE, ONE, ADD). */
    bd.src_rgb = NVMTL_G1_MTL_BLEND_ONE;
    bd.dst_rgb = NVMTL_G1_MTL_BLEND_ONE;
    bd.src_alpha = NVMTL_G1_MTL_BLEND_ONE;
    bd.dst_alpha = NVMTL_G1_MTL_BLEND_ONE;
    bd.mtl_write_mask = NVMTL_G1_MTL_WRITE_MASK_ALL;
    CHECK(nvmtl_g1_runtime_encode_blend_state(&bd, &br) == 0 &&
          br.mode == NVMTL_G1_COMP_BLEND_ADDITIVE &&
          br.cb_blend0_control == 0x61010101u &&
          br.cb_color_control == 0x00CC0010u &&
          br.cb_target_mask == 0xFu,
          "Additive encodes exact CB_BLEND0=0x61010101");

    /* 5. Fail-closed unsupported blends: dual-source, MIN/MAX/SUBTRACT, logic op, const color. */
    bd.src_rgb = NVMTL_G1_MTL_BLEND_SRC1_COLOR;
    CHECK(nvmtl_g1_runtime_encode_blend_state(&bd, &br) != 0, "Dual-source blend rejected");
    bd.src_rgb = NVMTL_G1_MTL_BLEND_ONE;
    bd.rgb_op = NVMTL_G1_MTL_BLEND_OP_MIN;
    CHECK(nvmtl_g1_runtime_encode_blend_state(&bd, &br) != 0, "MIN blend op rejected");
    bd.rgb_op = NVMTL_G1_MTL_BLEND_OP_MAX;
    CHECK(nvmtl_g1_runtime_encode_blend_state(&bd, &br) != 0, "MAX blend op rejected");
    bd.rgb_op = NVMTL_G1_MTL_BLEND_OP_SUBTRACT;
    CHECK(nvmtl_g1_runtime_encode_blend_state(&bd, &br) != 0, "SUBTRACT blend op rejected");
    bd.rgb_op = NVMTL_G1_MTL_BLEND_OP_ADD;
    bd.src_rgb = NVMTL_G1_MTL_BLEND_CONST_ALPHA;
    CHECK(nvmtl_g1_runtime_encode_blend_state(&bd, &br) != 0, "Const-color blend rejected");
    bd.src_rgb = NVMTL_G1_MTL_BLEND_ONE;
    bd.logic_op_enabled = 1;
    CHECK(nvmtl_g1_runtime_encode_blend_state(&bd, &br) != 0, "Logic op rejected");

    /* 6. Dynamic Scissor clamping & empty detection. */
    nvmtl_g1_compositor_scissor_regs sr;
    nvmtl_g1_scissor sc = { 10u, 20u, 30u, 40u };
    CHECK(nvmtl_g1_runtime_encode_scissor_regs(&sc, 128u, 128u, &sr) == 0 &&
          !sr.is_empty && sr.x0 == 10u && sr.y0 == 20u && sr.x1 == 40u && sr.y1 == 60u &&
          sr.pa_sc_generic_scissor_tl == (10u | (20u << 16) | (1u << 31)) &&
          sr.pa_sc_generic_scissor_br == (40u | (60u << 16)),
          "Scissor exact PA_SC_GENERIC_SCISSOR_TL/BR encoding");

    /* Clamping with huge overflow-inducing width/height. */
    nvmtl_g1_scissor sc_oob = { 100u, 120u, UINT32_MAX, UINT32_MAX };
    CHECK(nvmtl_g1_runtime_encode_scissor_regs(&sc_oob, 128u, 128u, &sr) == 0 &&
          !sr.is_empty && sr.x0 == 100u && sr.y0 == 120u && sr.x1 == 128u && sr.y1 == 128u,
          "Scissor overflow clamps cleanly to RT bounds");

    /* Empty scissor (zero width or start >= RT dim). */
    nvmtl_g1_scissor sc_zero = { 16u, 16u, 0u, 32u };
    CHECK(nvmtl_g1_runtime_encode_scissor_regs(&sc_zero, 128u, 128u, &sr) == 0 && sr.is_empty == 1,
          "Zero-width scissor flagged empty");
    nvmtl_g1_scissor sc_outside = { 200u, 10u, 30u, 30u };
    CHECK(nvmtl_g1_runtime_encode_scissor_regs(&sc_outside, 128u, 128u, &sr) == 0 && sr.is_empty == 1,
          "Out-of-bounds scissor flagged empty");
    CHECK(nvmtl_g1_runtime_encode_scissor_regs(NULL, 0u, 64u, &sr) != 0,
          "Zero RT dim rejected by scissor encoder");

    /* 7. CB0 format validation: UNORM vs sRGB, BGRA vs RGBA, fail-closed unsupported. */
    nvmtl_g1_compositor_cb0_format_regs cf;
    CHECK(nvmtl_g1_runtime_encode_cb0_format(NVMTL_G1_FMT_RGBA8_UNORM, 4u, &cf) == 0 &&
          cf.cb_color0_info == 0x0002800Au && !cf.is_srgb && !cf.is_bgra &&
          cf.sx_blend_opt_epsilon == 6u,
          "RGBA8Unorm CB_COLOR0_INFO=0x0002800A (NUMBER_UNORM, SWAP_STD)");
    CHECK(nvmtl_g1_runtime_encode_cb0_format(NVMTL_G1_FMT_BGRA8_UNORM, 4u, &cf) == 0 &&
          cf.cb_color0_info == 0x0002880Au && !cf.is_srgb && cf.is_bgra &&
          cf.sx_blend_opt_epsilon == 6u,
          "BGRA8Unorm CB_COLOR0_INFO=0x0002880A (NUMBER_UNORM, SWAP_ALT)");
    CHECK(nvmtl_g1_runtime_encode_cb0_format(NVMTL_G1_FMT_RGBA8_SRGB, 4u, &cf) == 0 &&
          cf.cb_color0_info == 0x0002860Au && cf.is_srgb && !cf.is_bgra &&
          cf.sx_blend_opt_epsilon == 0u,
          "RGBA8Unorm_sRGB CB_COLOR0_INFO=0x0002860A (NUMBER_SRGB, eps=0)");
    CHECK(nvmtl_g1_runtime_encode_cb0_format(NVMTL_G1_FMT_BGRA8_SRGB, 4u, &cf) == 0 &&
          cf.cb_color0_info == 0x00028E0Au && cf.is_srgb && cf.is_bgra &&
          cf.sx_blend_opt_epsilon == 0u,
          "BGRA8Unorm_sRGB CB_COLOR0_INFO=0x00028E0A (NUMBER_SRGB, eps=0)");
    CHECK(nvmtl_g1_runtime_encode_cb0_format(NVMTL_G1_FMT_RGBA16_FLOAT, 4u, &cf) != 0,
          "RGBA16Float fails closed on 2D compositor CB0 encoder");
    CHECK(nvmtl_g1_runtime_encode_cb0_format(NVMTL_G1_FMT_BGR10A2_UNORM, 4u, &cf) != 0,
          "BGR10A2Unorm fails closed on 2D compositor CB0 encoder");
}

/* ---- Test 2: Multi-Layer 2D Compositor Pass PM4 Emission & All 5 GFX11 Invariants ------------------------------- */

static void test_multilayer_compositor_pm4(void)
{
    mock_comp_ctx mc;
    mock_io_ctx mio;
    memset(&mc, 0, sizeof mc);
    memset(&mio, 0, sizeof mio);
    nvmtl_g1_runtime_set_graphics_compiler_hook(mock_compile_fn, &mc);
    nvmtl_g1_runtime_configure("comp_probe", "native", "comp_probe", NULL, NULL, 1);

    uint8_t set0[16384];
    nvmtl_g1_runtime_submit_io io;
    memset(&io, 0, sizeof io);
    io.register_isa = mock_reg_isa;
    io.alloc_scratch = mock_alloc_scratch;
    io.submit_ib = mock_submit_ib;
    io.ctx = &mio;
    io.attr_ring_va = C_ATTR_RING_VA;
    io.attr_ring_bytes = C_ATTR_RING_SZ;
    io.set0_va = C_SET0_VA;
    io.set0_cpu_buf = set0;
    io.set0_cap = sizeof set0;
    io.fence_va = C_FENCE_VA;
    io.fence_seq = 0x1122334455667788ull;

    /* 4-draw multi-layer pass (with 1 extra empty-scissor draw that must be cleanly skipped):
     *   Draw 0: Opaque wallpaper textured quad (Replace, full scissor 64x64, mask=All, tex0)
     *   Draw 1: Translucent window textured quad (Premul SrcOver, scissor 8,8+48x48, mask=All, tex1)
     *   Draw 2: Empty-scissor draw (16,16+0x16 -> skipped cleanly!)
     *   Draw 3: Straight-alpha badge solid quad (Straight Alpha, scissor 20,20+24x24, mask=RGB)
     *   Draw 4: Additive glow solid quad (Additive, scissor 100,100+40x40 -> clamped to empty or 48,48+40x40 clamped to 48..64) */
    nvmtl_g1_runtime_capture *cap = nvmtl_g1_runtime_capture_create();
    nvmtl_g1_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    nvmtl_g1_color_attachment_desc ca;
    memset(&ca, 0, sizeof ca);
    ca.surface = make_surf(1u, 64u, 64u, NVMTL_G1_FMT_BGRA8_SRGB, C_RT_VA, C_RT_VA_A);
    ca.load_action = NVMTL_G1_LOAD_DONT_CARE;
    ca.store_action = NVMTL_G1_STORE_STORE;
    nvmtl_g1_runtime_capture_set_color0(cap, &ca);

    nvmtl_g1_viewport vp = { 0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f };
    nvmtl_g1_runtime_capture_set_viewport(cap, &vp);
    nvmtl_g1_runtime_capture_set_vertex_buffer(cap, 0u, C_VS_UBO_VA, C_VS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_set_fragment_buffer(cap, 0u, C_PS_UBO_VA, C_PS_UBO_VA_A, NULL, 4096u, 0u);

    nvmtl_g1_sampler_desc samp;
    memset(&samp, 0, sizeof samp);
    samp.min_filter = NVMTL_G1_FILTER_LINEAR;
    samp.mag_filter = NVMTL_G1_FILTER_LINEAR;
    samp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    samp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    samp.max_anisotropy = 1u;

    /* Layer 0: Wallpaper (textured, Replace). */
    nvmtl_g1_surface_desc tex0 = make_surf(2u, 64u, 64u, NVMTL_G1_FMT_BGRA8_UNORM, C_TEX0_VA, C_TEX0_VA_A);
    nvmtl_g1_pipeline_desc p0;
    memset(&p0, 0, sizeof p0);
    p0.archetype = NVMTL_G1_SHADER_TEXTURED_QUAD;
    p0.wave_size = 32u;
    p0.blend = NVMTL_G1_BLEND_OPAQUE;
    p0.color_write_mask = 0xFu;
    nvmtl_g1_mtl_blend_desc b0 = { 0, 0, 0, 1, 0, 1, 0, NVMTL_G1_MTL_WRITE_MASK_ALL, 0 };
    nvmtl_g1_runtime_capture_set_pipeline_blend(cap, &p0, &b0, "air:vs", "air:ps-tex");
    nvmtl_g1_runtime_capture_set_frag_texture(cap, 0u, &tex0);
    nvmtl_g1_runtime_capture_set_frag_sampler(cap, 0u, &samp);
    nvmtl_g1_scissor sc0 = { 0u, 0u, 64u, 64u };
    nvmtl_g1_runtime_capture_set_scissor(cap, &sc0);
    nvmtl_g1_runtime_capture_record_draw(cap, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 6u, 1u, 0ull, 0ull, 0ull, 0ull);

    /* Layer 1: Window surface (different texture tex1, Premul SrcOver, inner scissor). */
    nvmtl_g1_surface_desc tex1 = make_surf(3u, 64u, 64u, NVMTL_G1_FMT_RGBA8_UNORM, C_TEX1_VA, C_TEX1_VA_A);
    nvmtl_g1_pipeline_desc p1 = p0;
    p1.blend = NVMTL_G1_BLEND_PREMUL_SRCOVER;
    nvmtl_g1_mtl_blend_desc b1 = { 1, 0, 0, 1, 5, 1, 5, NVMTL_G1_MTL_WRITE_MASK_ALL, 0 };
    nvmtl_g1_runtime_capture_set_pipeline_blend(cap, &p1, &b1, "air:vs", "air:ps-tex");
    nvmtl_g1_runtime_capture_set_frag_texture(cap, 0u, &tex1);
    nvmtl_g1_scissor sc1 = { 8u, 8u, 48u, 48u };
    nvmtl_g1_runtime_capture_set_scissor(cap, &sc1);
    nvmtl_g1_runtime_capture_record_draw(cap, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 6u, 1u, 0ull, 0ull, 0ull, 0ull);

    /* Layer 2 (empty scissor no-op — must be skipped cleanly). */
    nvmtl_g1_scissor sc_empty = { 16u, 16u, 0u, 20u };
    nvmtl_g1_runtime_capture_set_scissor(cap, &sc_empty);
    nvmtl_g1_runtime_capture_record_draw(cap, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 6u, 1u, 0ull, 0ull, 0ull, 0ull);

    /* Layer 3: Badge overlay (solid PS, Straight Alpha, RGB-only writeMask). */
    nvmtl_g1_runtime_capture_set_frag_texture(cap, 0u, NULL);
    nvmtl_g1_runtime_capture_set_frag_sampler(cap, 0u, NULL);
    nvmtl_g1_pipeline_desc p2;
    memset(&p2, 0, sizeof p2);
    p2.archetype = NVMTL_G1_SHADER_SOLID_FILL;
    p2.wave_size = 32u;
    p2.blend = NVMTL_G1_BLEND_SRC_ALPHA_OVER;
    p2.color_write_mask = NVMTL_G1_MTL_WRITE_MASK_RGB;
    nvmtl_g1_mtl_blend_desc b2 = { 1, 0, 0, 4, 5, 1, 5, NVMTL_G1_MTL_WRITE_MASK_RGB, 0 };
    nvmtl_g1_runtime_capture_set_pipeline_blend(cap, &p2, &b2, "air:vs", "air:ps-solid");
    nvmtl_g1_scissor sc2 = { 20u, 20u, 24u, 24u };
    nvmtl_g1_runtime_capture_set_scissor(cap, &sc2);
    nvmtl_g1_runtime_capture_record_draw(cap, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 6u, 1u, 0ull, 0ull, 0ull, 0ull);

    /* Layer 4: Additive highlight (solid PS, Additive, scissor clamped at RT right/bottom edge). */
    nvmtl_g1_pipeline_desc p3 = p2;
    p3.blend = NVMTL_G1_BLEND_CUSTOM;
    p3.color_write_mask = NVMTL_G1_MTL_WRITE_MASK_ALL;
    nvmtl_g1_mtl_blend_desc b3 = { 1, 0, 0, 1, 1, 1, 1, NVMTL_G1_MTL_WRITE_MASK_ALL, 0 };
    nvmtl_g1_runtime_capture_set_pipeline_blend(cap, &p3, &b3, "air:vs", "air:ps-solid");
    nvmtl_g1_scissor sc3 = { 48u, 48u, 100u, 100u }; /* clamped to 48..64 */
    nvmtl_g1_runtime_capture_set_scissor(cap, &sc3);
    nvmtl_g1_runtime_capture_record_draw(cap, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 6u, 1u, 0ull, 0ull, 0ull, 0ull);

    nvmtl_g1_runtime_capture_end(cap);

    nvmtl_g1_runtime_submit_result res;
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io, &res) == 0,
          "Multi-layer compositor pass encodes & submits cleanly");
    CHECK(mio.submit_calls == 1 && res.draws_emitted == 4u,
          "4 active draws emitted (empty-scissor draw skipped)");
    CHECK(res.set0_bytes_written == 128u,
          "2 distinct textured draws write 128 bytes of Set-0 T#/S# descriptors");

    /* Inspect exact emitted register sequence in the IB (excluding 2 tail NOPs). */
    ib_reg_trace tr;
    trace_ib_regs(mio.last_ib, mio.last_ib_dw - 2u, &tr);
    CHECK(tr.draws == 4u, "IB contains 4 DRAW_INDEX_AUTO packets");
    CHECK(tr.saw_vrs_override_zero == 1 && tr.saw_ge_vrs_zero == 1 && tr.sample_loc_zero_mask == 0xFu,
          "Cold VRS 1x1 reset & 1x sample-locs preserved");
    CHECK(tr.n_cb_color_control >= 1u && tr.cb_color_control[0] == 0x00CC0010u,
          "CB_COLOR_CONTROL == 0x00CC0010 (CB_NORMAL | ROP3=0xCC)");
    CHECK(tr.n_cb_color0_info >= 1u && tr.cb_color0_info[0] == 0x00028E0Au,
          "BGRA8_sRGB emits exact CB_COLOR0_INFO=0x00028E0A (NUMBER_SRGB)");
    CHECK(tr.n_cb_blend0 == 4u &&
          tr.cb_blend0[0] == 0x00000000u &&
          tr.cb_blend0[1] == 0x65010501u &&
          tr.cb_blend0[2] == 0x65010504u &&
          tr.cb_blend0[3] == 0x61010101u,
          "Per-draw CB_BLEND0_CONTROL transitions Replace -> Premul -> Straight -> Additive");
    /* cb_target_mask[0] is pass-level CB0 init (0xF); draws emit indices 1..4. */
    CHECK(tr.n_cb_target_mask == 5u &&
          tr.cb_target_mask[1] == 0xFu &&
          tr.cb_target_mask[2] == 0xFu &&
          tr.cb_target_mask[3] == 0x7u &&
          tr.cb_target_mask[4] == 0xFu,
          "Per-draw CB_TARGET_MASK switches 0xF -> 0xF -> 0x7 (RGB) -> 0xF");
    /* gen_scissor[0] is preamble 16384x16384; draws emit indices 1..4. */
    CHECK(tr.n_gen_scissor == 5u &&
          tr.gen_scissor_tl[1] == (0u | (0u << 16) | (1u << 31)) &&
          tr.gen_scissor_br[1] == (64u | (64u << 16)) &&
          tr.gen_scissor_tl[2] == (8u | (8u << 16) | (1u << 31)) &&
          tr.gen_scissor_br[2] == (56u | (56u << 16)) &&
          tr.gen_scissor_tl[3] == (20u | (20u << 16) | (1u << 31)) &&
          tr.gen_scissor_br[3] == (44u | (44u << 16)) &&
          tr.gen_scissor_tl[4] == (48u | (48u << 16) | (1u << 31)) &&
          tr.gen_scissor_br[4] == (64u | (64u << 16)),
          "Per-draw PA_SC_GENERIC_SCISSOR_TL/BR matches exact & clamped dirty rects");
    /* SPI_BARYC_CNTL invariant (0x00020000 emitted for PS stages). */
    int saw_baryc_sample = 0;
    for (uint32_t i = 0; i < tr.n_spi_baryc; i++) {
        if (tr.spi_baryc[i] == NVMTL_G1_SPI_BARYC_CNTL_SAMPLE_LOC) saw_baryc_sample = 1;
    }
    CHECK(saw_baryc_sample == 1, "SPI_BARYC_CNTL = 0x00020000 invariant present in emitted IB");

    /* Split RELEASE_MEM invariant holds with 64-bit fence. */
    const char *serr = NULL;
    CHECK(nvmtl_g1_runtime_check_release_mem_split(mio.last_ib, mio.last_ib_dw - 2u, &serr) == 0,
          "Split PWS RELEASE_MEM + ACQUIRE_MEM + 64-bit fence invariant passes");

    nvmtl_g1_runtime_capture_destroy(cap);

    /* Fail-closed test: unsupported MIN blend op must perform 0 submissions & report UNSUPPORTED_BLEND. */
    nvmtl_g1_runtime_stats_reset();
    memset(&mio, 0, sizeof mio);
    cap = nvmtl_g1_runtime_capture_create();
    nvmtl_g1_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    ca.surface = make_surf(10u, 64u, 64u, NVMTL_G1_FMT_BGRA8_UNORM, C_RT_VA, C_RT_VA_A);
    nvmtl_g1_runtime_capture_set_color0(cap, &ca);
    nvmtl_g1_mtl_blend_desc bad_min = { 1, NVMTL_G1_MTL_BLEND_OP_MIN, NVMTL_G1_MTL_BLEND_OP_MIN,
                                        1, 1, 1, 1, NVMTL_G1_MTL_WRITE_MASK_ALL, 0 };
    nvmtl_g1_runtime_capture_set_pipeline_blend(cap, &p2, &bad_min, "air:vs", "air:ps-solid");
    nvmtl_g1_runtime_capture_set_vertex_buffer(cap, 0u, C_VS_UBO_VA, C_VS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_set_fragment_buffer(cap, 0u, C_PS_UBO_VA, C_PS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_record_draw(cap, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 6u, 1u, 0ull, 0ull, 0ull, 0ull);
    nvmtl_g1_runtime_capture_end(cap);
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io, &res) != 0 && mio.submit_calls == 0,
          "Unsupported MIN blend fails closed with 0 GPU submits");
    nvmtl_g1_runtime_stats st;
    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.fallback_reason_hist[NVMTL_G1_FB_BIT_UNSUPPORTED_BLEND] == 1u,
          "Unsupported MIN blend records UNSUPPORTED_BLEND telemetry");
    nvmtl_g1_runtime_capture_destroy(cap);

    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    nvmtl_g1_runtime_configure(NULL, NULL, NULL, NULL, NULL, 1);
}

/* ---- Test 3: Shadow Pixel Diff Framework (Default OFF, Stride 44800B, ROI, BBox, Telemetry) --------------------- */

static void test_shadow_pixel_diff(void)
{
    /* Env parser & default-OFF behavior. */
    uint32_t tol = 99u;
    CHECK(nvmtl_g1_shadow_diff_parse_env(NULL, NULL, &tol) == 0 && tol == 1u,
          "unset shadow diff env => disabled, default tol=1");
    CHECK(nvmtl_g1_shadow_diff_parse_env("0", "0", &tol) == 0 && tol == 0u,
          "env=0 disabled, tol=0 parsed");
    CHECK(nvmtl_g1_shadow_diff_parse_env("true", "3", &tol) == 0 && tol == 3u,
          "non-exact 'true' stays disabled");
    CHECK(nvmtl_g1_shadow_diff_parse_env("1", "255", &tol) == 1 && tol == 255u,
          "exact '1' enabled, tol=255 accepted");
    CHECK(nvmtl_g1_shadow_diff_parse_env("1", "256", &tol) == 1 && tol == 1u,
          "tol > 255 falls back to default 1");
    CHECK(nvmtl_g1_shadow_diff_parse_env("1", "-1", &tol) == 1 && tol == 1u,
          "negative tol falls back to default 1");

    /* Default OFF fast path: compare_if_enabled does zero work and records zero telemetry. */
    nvmtl_g1_shadow_diff_configure(NULL, NULL, 1);
    CHECK(nvmtl_g1_shadow_diff_enabled() == 0, "default shadow diff is OFF");

    const uint32_t w = 16u, h = 8u, pitch = 44800u; /* realistic padded WindowServer row pitch */
    const size_t buf_sz = (size_t)h * (size_t)pitch;
    uint8_t *nat = (uint8_t *)calloc(1u, buf_sz);
    uint8_t *ref = (uint8_t *)calloc(1u, buf_sz);
    CHECK(nat != NULL && ref != NULL, "allocate 44800B-padded test surfaces");

    /* Fill valid pixels + distinct garbage in padding bytes (must be ignored by diff!). */
    for (uint32_t y = 0u; y < h; y++) {
        uint8_t *nr = nat + (size_t)y * pitch;
        uint8_t *rr = ref + (size_t)y * pitch;
        for (uint32_t x = 0u; x < w; x++) {
            /* nat is BGRA8 (B,G,R,A), ref is RGBA8 (R,G,B,A) representing the exact same color! */
            const uint8_t r = (uint8_t)(10u + x * 8u);
            const uint8_t g = (uint8_t)(20u + y * 16u);
            const uint8_t b = (uint8_t)(100u + x * 4u);
            const uint8_t a = 255u;
            nr[x * 4u + 0u] = b; nr[x * 4u + 1u] = g; nr[x * 4u + 2u] = r; nr[x * 4u + 3u] = a;
            rr[x * 4u + 0u] = r; rr[x * 4u + 1u] = g; rr[x * 4u + 2u] = b; rr[x * 4u + 3u] = a;
        }
        /* Poison stride padding beyond width*4 differently in nat vs ref. */
        memset(nr + w * 4u, 0x5Au, 64u);
        memset(rr + w * 4u, 0xA5u, 64u);
    }

    nvmtl_g1_shadow_diff_image img_nat = { nat, w, h, pitch, buf_sz, NVMTL_G1_DIFF_FMT_BGRA8 };
    nvmtl_g1_shadow_diff_image img_ref = { ref, w, h, pitch, buf_sz, NVMTL_G1_DIFF_FMT_RGBA8 };
    nvmtl_g1_shadow_diff_result dr;

    CHECK(nvmtl_g1_shadow_diff_compare_if_enabled(&img_nat, &img_ref, NULL, &dr) == 0 && dr.valid == 0,
          "compare_if_enabled is a zero-op when OFF");
    nvmtl_g1_shadow_diff_stats dst;
    nvmtl_g1_shadow_diff_stats_get(&dst);
    CHECK(dst.passes_compared == 0ull, "zero telemetry recorded when OFF");

    /* Enable shadow diff with default tol=1. */
    nvmtl_g1_shadow_diff_configure("1", "1", 1);
    CHECK(nvmtl_g1_shadow_diff_enabled() == 1 && nvmtl_g1_shadow_diff_tolerance() == 1u,
          "shadow diff enabled with tol=1");

    /* 1. Exact match across 44800B-padded BGRA8 vs RGBA8 buffers (padding ignored). */
    CHECK(nvmtl_g1_shadow_diff_compare_if_enabled(&img_nat, &img_ref, NULL, &dr) == 1 &&
          dr.valid == 1 && dr.exact_match == 1 && dr.within_tolerance == 1 &&
          dr.total_pixels == (uint64_t)(w * h) && dr.exact_pixels == dr.total_pixels &&
          dr.mismatched_pixels == 0ull && dr.max_delta == 0u && !dr.has_mismatch_bbox,
          "44800B-padded BGRA8 vs RGBA8 exact match ignores row padding");

    /* 2. Inject +-1 delta at (3,2): passes tol=1, fails tol=0. */
    nat[2u * pitch + 3u * 4u + 1u] += 1u; /* G channel +1 */
    CHECK(nvmtl_g1_shadow_diff_compare_if_enabled(&img_nat, &img_ref, NULL, &dr) == 1 &&
          dr.exact_match == 0 && dr.within_tolerance == 1 &&
          dr.exact_pixels == (uint64_t)(w * h - 1u) &&
          dr.within_tol_pixels == (uint64_t)(w * h) &&
          dr.mismatched_pixels == 0ull &&
          dr.max_delta == 1u && dr.channel_max_delta[1] == 1u &&
          dr.channel_max_delta[0] == 0u && !dr.has_mismatch_bbox,
          "max_delta=1 passes default tol=1");

    CHECK(nvmtl_g1_shadow_diff_compare(&img_nat, &img_ref, NULL, 0u, &dr) == 0 &&
          dr.within_tolerance == 0 && dr.mismatched_pixels == 1ull &&
          dr.has_mismatch_bbox == 1 &&
          dr.bbox_min_x == 3u && dr.bbox_max_x == 3u &&
          dr.bbox_min_y == 2u && dr.bbox_max_y == 2u &&
          dr.sample_count == 1u && dr.samples[0].x == 3u && dr.samples[0].y == 2u &&
          dr.samples[0].delta_rgba[1] == 1u,
          "max_delta=1 fails strict tol=0 with exact bbox & sample");

    /* 3. Inject large mismatch at (1,1) and (14,6) and verify ROI masking & mismatch bbox. */
    nat[1u * pitch + 1u * 4u + 2u] ^= 0x20u; /* R delta 32 at (1,1) */
    nat[6u * pitch + 14u * 4u + 0u] ^= 0x10u; /* B delta 16 at (14,6) */

    /* ROI covering only [4..12) x [2..5) excludes both large mismatches -> passes tol=1! */
    nvmtl_g1_shadow_diff_rect roi_clean = { 4u, 2u, 8u, 3u };
    CHECK(nvmtl_g1_shadow_diff_compare(&img_nat, &img_ref, &roi_clean, 1u, &dr) == 0 &&
          dr.exact_match == 1 && dr.within_tolerance == 1 && dr.total_pixels == 24ull,
          "ROI masking excludes out-of-ROI mismatches");

    /* Full comparison detects both mismatches with exact bounding box (1,1)..(14,6). */
    CHECK(nvmtl_g1_shadow_diff_compare_if_enabled(&img_nat, &img_ref, NULL, &dr) == 1 &&
          dr.within_tolerance == 0 && dr.mismatched_pixels == 2ull &&
          dr.max_delta == 32u && dr.channel_max_delta[0] == 32u && dr.channel_max_delta[2] == 16u &&
          dr.has_mismatch_bbox == 1 &&
          dr.bbox_min_x == 1u && dr.bbox_min_y == 1u &&
          dr.bbox_max_x == 14u && dr.bbox_max_y == 6u &&
          dr.sample_count == 2u &&
          dr.samples[0].x == 1u && dr.samples[0].y == 1u &&
          dr.samples[1].x == 14u && dr.samples[1].y == 6u,
          "Mismatch bounding box and first-N samples exact");

    /* Telemetry summary & sanitized formatting. */
    nvmtl_g1_shadow_diff_stats_get(&dst);
    CHECK(dst.passes_compared == 3ull && dst.passes_exact == 1ull &&
          dst.passes_within_tol == 2ull && dst.passes_mismatched == 1ull &&
          dst.worst_max_delta == 32u,
          "Telemetry aggregates exact/within_tol/mismatched/worst_max_delta");

    char line[512];
    CHECK(nvmtl_g1_shadow_diff_format_stats(&dst, line, sizeof line) > 0u &&
          strstr(line, "passes_compared=3") != NULL &&
          strstr(line, "worst_max_delta=32") != NULL,
          "format_stats outputs structured telemetry");
    CHECK(nvmtl_g1_shadow_diff_format_result(&dr, line, sizeof line) > 0u &&
          strstr(line, "status=mismatch") != NULL &&
          strstr(line, "bbox=1,1..14,6") != NULL,
          "format_result outputs sanitized bbox & summary");

    /* Invalid image guards (undersized buffer, pitch < width*4, mismatched dims, tol > 255). */
    nvmtl_g1_shadow_diff_image bad_img = img_nat;
    bad_img.row_pitch = w * 4u - 1u;
    CHECK(nvmtl_g1_shadow_diff_compare(&bad_img, &img_ref, NULL, 1u, &dr) != 0, "short pitch rejected");
    bad_img = img_nat;
    bad_img.buf_bytes = buf_sz - pitch;
    CHECK(nvmtl_g1_shadow_diff_compare(&bad_img, &img_ref, NULL, 1u, &dr) != 0, "short buf_bytes rejected");
    bad_img = img_nat;
    bad_img.width = w - 1u;
    CHECK(nvmtl_g1_shadow_diff_compare(&bad_img, &img_ref, NULL, 1u, &dr) != 0, "dim mismatch rejected");
    CHECK(nvmtl_g1_shadow_diff_compare(&img_nat, &img_ref, NULL, 256u, &dr) != 0, "tol>255 rejected");

    nvmtl_g1_shadow_diff_configure(NULL, NULL, 1);
    free(nat);
    free(ref);
}

int main(void)
{
    test_blend_scissor_and_cb0_encoders();
    test_multilayer_compositor_pm4();
    test_shadow_pixel_diff();

    printf("test_native_render_g1_compositor: passed=%d failed=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
