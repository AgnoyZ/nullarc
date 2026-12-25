/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * tests/test_wave18c_integration_cross_track.c - Wave 18C integration (Item 273) cross-track harness.
 *
 * Exercises the combined W18C-NM1 (compile-fc) + W18C-NM2 (g2 texture/BARYC) + W18C-NM3 (coherency/diag)
 * seams end-to-end, strictly offline (zero Metal/Vulkan/IOKit calls, zero GPU submissions):
 *   1. Shared GFX11 1x SPI_BARYC_CNTL whitelist agreement:
 *        - NM1 nvmtl_gfx11_spi_baryc_valid_1x_raw()/nvmtl_gfx11_spi_baryc_valid()
 *        - NM1 nvmtl_air_nir_gfx_layout_validate()
 *        - NM2 nvmtl_g2_runtime_validate_shader_invariants() / nvmtl_g2_runtime_compile_graphics_air()
 *        - NM2 nvmtl_g2_validate_ib_ex() (raw G2 IB) and nvmtl_g2_validate_multipass_ib()
 *        - NM3 nvmtl_mp_validate_ib() (unified multi-pass IB)
 *      on {SAMPLE 0x00020000, CENTER 0x00000000 + POS_FLOAT_ENA 0x00000F00} vs invalid bits
 *      (CENTROID 0x00010000, reserved 0x00030000, POS_FLOAT_ULC bit 20, FRONT_FACE_ALL_BITS bit 24),
 *      and CENTER without POS_FLOAT_ENA rejected at the compile/meta gates.
 *   2. NM1 -> NM2 -> NM3 value hand-off: accepts the NM1-compiled PS metadata (default CENTER +
 *      POS_FLOAT_ENA; the Python suite passes the real-dylib compile output), validates it through the
 *      NM2 G2 runtime compile/meta gates, encodes a 2DArray RGBA32Float T# (IMG_FMT=63 TYPE=13 DEPTH=2)
 *      and drives the NM3 coherency lifecycle (BOTH_CLEAN -> failed native attempt release(0) ->
 *      read-only RADV fallback desync==0 -> retry native attempt succeeds).
 *   3. NM3 mp-refuse skip reason contract (nvmtl_mp_note_skip_reason) + FC graduation gate parity
 *      (default-ON, FC=0 kill-switch overrides PHASE15=1), GFX_TEX_EXT default-OFF and the frozen
 *      4x MSAA fail-closed masks (0x400 / 0x800).
 */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_air_nir_abi.h"
#include "nvmtl_air_nir_gfx_layout.h"
#include "nvmtl_air_nir_loader.h"
#include "nvmtl_gfx11_spi_baryc.h"
#include "nvmtl_native_buf_coh.h"
#include "nvmtl_native_driver.h"
#include "nvmtl_native_render_g1_exec.h"
#include "nvmtl_native_render_g1_runtime.h"
#include "nvmtl_native_render_g2.h"
#include "nvmtl_native_render_g2_runtime.h"
#include "nvmtl_native_render_multipass.h"
#include "nvmtl_native_render_shadow_diff.h"
#include "nvmtl_pm4_gfx11_tex.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                          \
    do {                                                                          \
        if (cond) {                                                               \
            g_pass++;                                                             \
        } else {                                                                  \
            g_fail++;                                                             \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));     \
        }                                                                         \
    } while (0)

/* ---- Shared fixtures -------------------------------------------------------------------------------------------- */

#define W18C_VS_ISA_VA      0x000100010000ull
#define W18C_PS_ISA_VA      0x000100020000ull
#define W18C_VS_UBO_VA      0x000100030000ull
#define W18C_PS_UBO_VA      0x000100031000ull
#define W18C_VBO_VA         0x000100040000ull
#define W18C_RT0_VA         0x000100100000ull
#define W18C_ATTR_RING_VA   0xFFFF800000200000ull
#define W18C_FENCE_VA       0x000100800000ull
#define W18C_FENCE_SEQ      0x1122334455667788ull

#define W18C_POS_FLOAT_ENA  0x00000F02u /* POS_x/y/z/w_FLOAT_ENA | CENTER_ENA (NM1 real-dylib value) */

static uint32_t g_ps_isa[2] = { 0xBF9F0000u, 0xBFB00000u };

/* ---- NM1 layout fixture ----------------------------------------------------------------------------------------- */

static void init_layout_ps(nullarc_air_nir_graphics_result_t *r, uint32_t baryc, uint32_t ena)
{
    memset(r, 0, sizeof *r);
    r->struct_size = (uint32_t)sizeof *r;
    r->abi_version = NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION;
    r->stage = NULLARC_AIR_NIR_STAGE_FRAGMENT;
    r->reason = NULLARC_AIR_NIR_GFX_REASON_OK;
    r->isa = (uint8_t *)(void *)g_ps_isa;
    r->isa_bytes = (uint32_t)sizeof g_ps_isa;
    r->wave_size = 32u;
    r->rsrc2 = 0x00000001u; /* SCRATCH_EN */
    r->scratch_bytes_per_wave = 256u;
    r->spi_ps_input_ena = ena;
    r->spi_ps_input_addr = ena;
    r->spi_ps_in_control = 0x00008001u; /* PS_W32_EN | NUM_INTERP=1 */
    r->spi_shader_col_format = 0x00000004u;
    r->cb_shader_mask = 0x0000000Fu;
    r->spi_baryc_cntl = baryc;
    r->db_shader_control = 0x00000010u; /* EARLY_Z_THEN_LATE_Z */
    r->num_inputs = 2u;
    r->spi_ps_input_cntl_count = 1u;
    r->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    r->desc_table_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    r->attr_ring_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
}

/* ---- NM2 runtime meta fixture ----------------------------------------------------------------------------------- */

static void init_ps_meta(nvmtl_g1_runtime_compiled_shader *s, uint32_t baryc, uint32_t ena)
{
    memset(s, 0, sizeof *s);
    s->isa = (uint8_t *)(void *)g_ps_isa;
    s->isa_bytes = (uint32_t)sizeof g_ps_isa;
    s->stage = NULLARC_AIR_NIR_STAGE_FRAGMENT;
    s->wave_size = 32u;
    s->rsrc1 = 0x002C0001u;
    s->rsrc2 = 0x00000004u; /* SCRATCH_EN=0 */
    s->rsrc3 = 0x007F003Fu;
    s->rsrc4 = 0x00020000u;
    s->scratch_bytes_per_wave = 0u;
    s->user_sgprs = 0u;
    s->spi_ps_input_ena = ena;
    s->spi_ps_input_addr = ena;
    s->spi_ps_in_control = 0x00008000u; /* PS_W32_EN */
    s->spi_shader_col_format = 4u;
    s->cb_shader_mask = 0xFu;
    s->spi_baryc_cntl = baryc;
    s->db_shader_control = 0x00000010u;
    s->spi_ps_input_cntl_count = 0u;
    s->has_discard = 0u;
    s->has_textures = 0u;
    s->n_textures = 0u;
    s->n_samplers = 0u;
    s->desc_table_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    s->attr_ring_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    s->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    s->n_buffers = 0u;
    s->n_scalars = 0u;
}

/* ---- NM2 G2 compile hook fixture -------------------------------------------------------------------------------- */

typedef struct {
    uint32_t baryc;
    uint32_t ena;
    int calls;
} w18c_mock_ctx;

static int w18c_mock_compile(const char *air, uint32_t stage, int allow_textures,
                             nvmtl_g1_runtime_compiled_shader *out, void *vctx)
{
    (void)air;
    (void)allow_textures;
    w18c_mock_ctx *c = (w18c_mock_ctx *)vctx;
    if (!c || !out || stage != NULLARC_AIR_NIR_STAGE_FRAGMENT) return -1;
    c->calls++;
    uint32_t *isa = (uint32_t *)calloc(2u, sizeof(uint32_t));
    if (!isa) return -1;
    isa[0] = 0xD3D10000u;
    isa[1] = NVMTL_GFX11_S_ENDPGM;
    memset(out, 0, sizeof *out);
    out->isa = (uint8_t *)isa;
    out->isa_bytes = 8u;
    out->stage = stage;
    out->wave_size = 32u;
    out->rsrc1 = 0x002C0001u;
    out->rsrc2 = 0x00000004u;
    out->rsrc3 = 0x007F003Fu;
    out->rsrc4 = 0x00020000u;
    out->scratch_bytes_per_wave = 0u;
    out->user_sgprs = 0u;
    out->spi_ps_input_ena = c->ena;
    out->spi_ps_input_addr = c->ena;
    out->spi_ps_in_control = 0x00008000u;
    out->spi_shader_col_format = 4u;
    out->cb_shader_mask = 0xFu;
    out->spi_baryc_cntl = c->baryc;
    out->db_shader_control = 0x00000010u;
    out->spi_ps_input_cntl_count = 0u;
    out->has_discard = 0u;
    out->has_textures = 0u;
    out->n_textures = 0u;
    out->n_samplers = 0u;
    out->desc_table_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    out->attr_ring_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    out->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    out->n_buffers = 0u;
    out->n_scalars = 0u;
    return 0;
}

/* ---- NM2 G2 emitter fixtures ----------------------------------------------------------------------------------- */

static nvmtl_g2_color_target_t w18c_rt(uint64_t va, uint32_t w, uint32_t h, nvmtl_g2_color_format_t fmt)
{
    nvmtl_g2_color_target_t rt;
    memset(&rt, 0, sizeof rt);
    const uint32_t bpp = nvmtl_g2_color_format_bpp(fmt);
    rt.gpu_va = va;
    rt.width = w;
    rt.height = h;
    rt.pitch_bytes = ((w * (bpp ? bpp : 4u)) + 255u) & ~255u;
    rt.format = fmt;
    rt.blend = NVMTL_G2_BLEND_OPAQUE;
    rt.write_mask = 0xFu;
    return rt;
}

static nvmtl_g2_draw_t w18c_draw(uint32_t baryc, uint32_t ena)
{
    nvmtl_g2_draw_t d;
    memset(&d, 0, sizeof d);

    d.vs.isa_va = W18C_VS_ISA_VA;
    d.vs.wave_size = 32u;
    d.vs.rsrc1 = 0x082C0003u;
    d.vs.rsrc2 = 0x00000014u;
    d.vs.rsrc3 = 0x003FFFFDu;
    d.vs.rsrc4 = 0x01BF0001u;
    d.vs.vs_param_exports = 2u;
    d.vs.ubo_va = W18C_VS_UBO_VA;
    d.vs.user_sgpr_count = 12u;

    d.ps.isa_va = W18C_PS_ISA_VA;
    d.ps.wave_size = 32u;
    d.ps.rsrc1 = 0x002C0001u;
    d.ps.rsrc2 = 0x00000004u;
    d.ps.rsrc3 = 0x007F003Fu;
    d.ps.rsrc4 = 0x00020000u;
    d.ps.spi_ps_input_ena = ena;
    d.ps.spi_ps_input_addr = ena;
    d.ps.num_interp = 2u;
    d.ps.n_ps_input_cntl = 2u;
    d.ps.ps_input_cntl[0] = 0u;
    d.ps.ps_input_cntl[1] = 1u;
    d.ps.ubo_va = W18C_PS_UBO_VA;
    d.ps.user_sgpr_count = 2u;
    d.ps.spi_shader_col_format = NVMTL_V_028714_SPI_SHADER_FP16_ABGR;
    d.ps.cb_shader_mask = 0xFu;
    d.ps.spi_baryc_cntl = baryc;

    d.prim_type = NVMTL_G2_PRIM_TRILIST;
    d.vbo_count = 1u;
    d.vbos[0].gpu_va = W18C_VBO_VA;
    d.vbos[0].size_bytes = 4096u;
    d.vbos[0].stride_bytes = 32u;
    d.vbos[0].format = NVMTL_G2_VBO_FMT_R32G32B32A32_FLOAT;
    d.index_type = NVMTL_G2_INDEX_NONE;
    d.vertex_or_index_count = 3u;
    d.instance_count = 1u;
    return d;
}

static nvmtl_g2_pass_desc_t w18c_pass(const nvmtl_g2_draw_t *d, int with_fence)
{
    nvmtl_g2_pass_desc_t p;
    memset(&p, 0, sizeof p);
    p.color_target_count = 1u;
    p.color_targets[0] = w18c_rt(W18C_RT0_VA, 64u, 64u, NVMTL_G2_COLOR_FMT_RGBA8_UNORM);
    p.depth_target.format = NVMTL_G2_DEPTH_FMT_NONE;
    p.sample_count = 1u;
    p.viewport.x = 0.0f;
    p.viewport.y = 0.0f;
    p.viewport.width = 64.0f;
    p.viewport.height = 64.0f;
    p.viewport.min_depth = 0.0f;
    p.viewport.max_depth = 1.0f;
    p.raster.cull_mode = NVMTL_G2_CULL_BACK;
    p.raster.front_face = NVMTL_G2_FRONT_FACE_CCW;
    p.attr_ring_va = W18C_ATTR_RING_VA;
    p.attr_ring_bytes = NVMTL_G2_ATTR_RING_DEFAULT_BYTES;
    if (with_fence) {
        p.fence_va = W18C_FENCE_VA;
        p.fence_seq = W18C_FENCE_SEQ;
    }
    p.draw_count = 1u;
    p.draws = d;
    return p;
}

static int w18c_emit_one_pass(uint32_t baryc, uint32_t ena, int with_fence,
                              uint32_t *out, size_t out_cap, size_t *out_ndw)
{
    nvmtl_g2_draw_t d = w18c_draw(baryc, ena);
    nvmtl_g2_pass_desc_t p = w18c_pass(&d, with_fence);
    uint32_t *tmp = (uint32_t *)calloc(4096u, sizeof(uint32_t));
    if (!tmp) return -1;
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, tmp, 4096u);
    const nvmtl_g2_status_t st = nvmtl_g2_emit_pass(&ib, &p, NULL);
    int ok = -1;
    if (st == NVMTL_G2_OK && ib.ndw > 0u && ib.ndw <= out_cap) {
        memcpy(out, ib.buf, ib.ndw * sizeof(uint32_t));
        *out_ndw = ib.ndw;
        ok = 0;
    }
    free(tmp);
    return ok;
}

static int w18c_emit_two_pass(uint32_t baryc, uint32_t ena, uint32_t *out, size_t out_cap, size_t *out_ndw)
{
    nvmtl_g2_draw_t d = w18c_draw(baryc, ena);
    nvmtl_g2_pass_desc_t p = w18c_pass(&d, 0);
    uint32_t *s1 = (uint32_t *)calloc(4096u, sizeof(uint32_t));
    uint32_t *s2 = (uint32_t *)calloc(4096u, sizeof(uint32_t));
    uint32_t *sb = (uint32_t *)calloc(4096u, sizeof(uint32_t));
    if (!s1 || !s2 || !sb) {
        free(s1); free(s2); free(sb);
        return -1;
    }
    nvmtl_gfx11_ib b1, b2, bb;
    nvmtl_gfx11_ib_init(&b1, s1, 4096u);
    nvmtl_gfx11_ib_init(&b2, s2, 4096u);
    nvmtl_gfx11_ib_init(&bb, sb, 4096u);
    int ok = (nvmtl_g2_emit_pass(&b1, &p, NULL) == NVMTL_G2_OK &&
              nvmtl_g2_emit_pass(&b2, &p, NULL) == NVMTL_G2_OK &&
              nvmtl_g2_emit_interpass_barrier(&bb, 0, 64u, 64u) == NVMTL_G2_OK);
    int rc = -1;
    if (ok && b1.ndw > 0u && b2.ndw > 0u && bb.ndw > 0u &&
        b1.ndw + bb.ndw + b2.ndw <= out_cap) {
        memcpy(out, b1.buf, b1.ndw * sizeof(uint32_t));
        memcpy(out + b1.ndw, bb.buf, bb.ndw * sizeof(uint32_t));
        memcpy(out + b1.ndw + bb.ndw, b2.buf, b2.ndw * sizeof(uint32_t));
        *out_ndw = b1.ndw + bb.ndw + b2.ndw;
        rc = 0;
    }
    free(s1); free(s2); free(sb);
    return rc;
}

/* Rewrite every SPI_BARYC_CNTL register write in the IB to `val`; returns how many were patched. */
static uint32_t w18c_patch_baryc_writes(uint32_t *ib, size_t ndw, uint32_t val)
{
    uint32_t n = 0u;
    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (payload > ndw - pos - 1u) break;
        if ((op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG || op == NVMTL_GFX11_PKT3_SET_SH_REG ||
             op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG || op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX) &&
            payload >= 2u) {
            uint32_t base = 0u;
            if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG)
                base = NVMTL_GFX11_CONTEXT_REG_BASE + ((ib[pos + 1u] & 0xFFFFu) << 2);
            else if (op == NVMTL_GFX11_PKT3_SET_SH_REG)
                base = NVMTL_GFX11_SH_REG_BASE + ((ib[pos + 1u] & 0xFFFFu) << 2);
            else
                base = NVMTL_GFX11_UCONFIG_REG_BASE + ((ib[pos + 1u] & 0xFFFFu) << 2);
            const uint32_t nvals = payload - 1u;
            for (uint32_t i = 0u; i < nvals; i++) {
                if (base + i * 4u == NVMTL_R_0286E0_SPI_BARYC_CNTL) {
                    ib[pos + 2u + i] = val;
                    n++;
                }
            }
        }
        pos += 1u + payload;
    }
    return n;
}

/* ---- 1. Shared BARYC whitelist agreement ----------------------------------------------------------------------- */

static void test_baryc_whitelist_agreement(void)
{
    static const uint32_t bad_baryc[] = {
        0x00010000u, /* CENTROID */
        0x00030000u, /* reserved */
        0x00100000u, /* POS_FLOAT_ULC bit 20 */
        0x01000000u, /* FRONT_FACE_ALL_BITS bit 24 */
        0x000A0000u,
        0x00020001u,
        0xFFFFFFFFu,
    };
    char err[320];

    /* NM1 pure predicates. */
    CHECK(nvmtl_gfx11_spi_baryc_valid_1x_raw(NVMTL_GFX11_SPI_BARYC_SAMPLE) == 1,
          "NM1 raw whitelist accepts SAMPLE 0x00020000");
    CHECK(nvmtl_gfx11_spi_baryc_valid_1x_raw(NVMTL_GFX11_SPI_BARYC_CENTER) == 1,
          "NM1 raw whitelist accepts CENTER 0x00000000");
    for (size_t i = 0; i < sizeof bad_baryc / sizeof bad_baryc[0]; i++) {
        CHECK(nvmtl_gfx11_spi_baryc_valid_1x_raw(bad_baryc[i]) == 0,
              "NM1 raw whitelist rejects non-whitelist SPI_BARYC_CNTL bits");
        CHECK(nvmtl_gfx11_spi_baryc_valid(bad_baryc[i], W18C_POS_FLOAT_ENA) == 0,
              "NM1 ENA-aware whitelist rejects non-whitelist SPI_BARYC_CNTL bits");
    }
    CHECK(nvmtl_gfx11_spi_baryc_valid(NVMTL_GFX11_SPI_BARYC_SAMPLE, 0x00000002u) == 1,
          "NM1 ENA-aware whitelist accepts SAMPLE with CENTER-only ENA");
    CHECK(nvmtl_gfx11_spi_baryc_valid(NVMTL_GFX11_SPI_BARYC_CENTER, W18C_POS_FLOAT_ENA) == 1,
          "NM1 ENA-aware whitelist accepts CENTER with POS_FLOAT_ENA");
    CHECK(nvmtl_gfx11_spi_baryc_valid(NVMTL_GFX11_SPI_BARYC_CENTER, 0x00000002u) == 0,
          "NM1 ENA-aware whitelist rejects CENTER without POS_FLOAT_ENA");

    /* NM1 gfx_layout validator. */
    nullarc_air_nir_graphics_result_t r;
    init_layout_ps(&r, NVMTL_GFX11_SPI_BARYC_SAMPLE, 0x00000002u);
    err[0] = '\0';
    CHECK(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err) == 0,
          "NM1 layout validator accepts SAMPLE");
    init_layout_ps(&r, NVMTL_GFX11_SPI_BARYC_CENTER, W18C_POS_FLOAT_ENA);
    err[0] = '\0';
    CHECK(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err) == 0,
          "NM1 layout validator accepts CENTER + POS_FLOAT_ENA");
    init_layout_ps(&r, NVMTL_GFX11_SPI_BARYC_CENTER, 0x00000002u);
    err[0] = '\0';
    CHECK(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err) == -1 &&
          strstr(err, "PS SPI_BARYC_CNTL=0x00000000") != NULL &&
          strstr(err, "SPI_PS_INPUT_ENA=0x00000002") != NULL &&
          strstr(err, "allowed 0x00020000, or 0x00000000 with POS_FLOAT_ENA") != NULL,
          "NM1 layout validator rejects CENTER without POS_FLOAT_ENA with hex diag");
    for (size_t i = 0; i < sizeof bad_baryc / sizeof bad_baryc[0]; i++) {
        char want[64];
        init_layout_ps(&r, bad_baryc[i], W18C_POS_FLOAT_ENA);
        err[0] = '\0';
        snprintf(want, sizeof want, "PS SPI_BARYC_CNTL=0x%08x", bad_baryc[i]);
        CHECK(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err) == -1 &&
              strstr(err, want) != NULL,
              "NM1 layout validator rejects non-whitelist SPI_BARYC_CNTL bits");
    }

    /* NM2 G2 runtime shader metadata gate (validate_shader_invariants). */
    nvmtl_g1_runtime_compiled_shader ps;
    const char *verr = NULL;
    init_ps_meta(&ps, NVMTL_GFX11_SPI_BARYC_SAMPLE, 0x00000002u);
    CHECK(nvmtl_g2_runtime_validate_shader_invariants(NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps, &verr) == 0,
          "NM2 runtime meta gate accepts SAMPLE");
    init_ps_meta(&ps, NVMTL_GFX11_SPI_BARYC_CENTER, W18C_POS_FLOAT_ENA);
    CHECK(nvmtl_g2_runtime_validate_shader_invariants(NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps, &verr) == 0,
          "NM2 runtime meta gate accepts CENTER + POS_FLOAT_ENA");
    init_ps_meta(&ps, NVMTL_GFX11_SPI_BARYC_CENTER, 0x00000002u);
    verr = NULL;
    CHECK(nvmtl_g2_runtime_validate_shader_invariants(NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps, &verr) == -1 &&
          verr && strstr(verr, "PS SPI_BARYC_CNTL=0x00000000") != NULL &&
          strstr(verr, "SPI_PS_INPUT_ENA=0x00000002") != NULL &&
          strstr(verr, "n_tex=") != NULL,
          "NM2 runtime meta gate rejects CENTER without POS_FLOAT_ENA");
    for (size_t i = 0; i < sizeof bad_baryc / sizeof bad_baryc[0]; i++) {
        char want[64];
        init_ps_meta(&ps, bad_baryc[i], W18C_POS_FLOAT_ENA);
        verr = NULL;
        snprintf(want, sizeof want, "PS SPI_BARYC_CNTL=0x%08x", bad_baryc[i]);
        CHECK(nvmtl_g2_runtime_validate_shader_invariants(NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps, &verr) == -1 &&
              verr && strstr(verr, want) != NULL,
              "NM2 runtime meta gate rejects non-whitelist SPI_BARYC_CNTL bits");
    }

    /* NM2 G2 runtime compile hook gate. */
    unsetenv("NVMTL_RENDER_G2_AIR_NIR");
    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    {
        w18c_mock_ctx mc;
        nvmtl_g1_runtime_compiled_shader out;
        memset(&mc, 0, sizeof mc);
        mc.baryc = NVMTL_GFX11_SPI_BARYC_SAMPLE;
        mc.ena = 0x00000002u;
        nvmtl_g1_runtime_set_graphics_compiler_hook(w18c_mock_compile, &mc);
        memset(&out, 0, sizeof out);
        CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == 0 &&
              out.spi_baryc_cntl == NVMTL_GFX11_SPI_BARYC_SAMPLE,
              "NM2 runtime compile gate accepts SAMPLE");
        nvmtl_g1_runtime_compiled_shader_free(&out);

        mc.baryc = NVMTL_GFX11_SPI_BARYC_CENTER;
        mc.ena = W18C_POS_FLOAT_ENA;
        memset(&out, 0, sizeof out);
        CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == 0 &&
              out.spi_baryc_cntl == NVMTL_GFX11_SPI_BARYC_CENTER &&
              out.spi_ps_input_ena == W18C_POS_FLOAT_ENA,
              "NM2 runtime compile gate accepts CENTER + POS_FLOAT_ENA");
        nvmtl_g1_runtime_compiled_shader_free(&out);

        mc.baryc = NVMTL_GFX11_SPI_BARYC_CENTER;
        mc.ena = 0x00000002u;
        memset(&out, 0, sizeof out);
        CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == -1 &&
              strstr(nvmtl_g2_runtime_last_compile_error(), "PS SPI_BARYC_CNTL=0x00000000") != NULL &&
              strstr(nvmtl_g2_runtime_last_compile_error(), "SPI_PS_INPUT_ENA=0x00000002") != NULL,
              "NM2 runtime compile gate rejects CENTER without POS_FLOAT_ENA");

        for (size_t i = 0; i < sizeof bad_baryc / sizeof bad_baryc[0]; i++) {
            char want[64];
            mc.baryc = bad_baryc[i];
            mc.ena = W18C_POS_FLOAT_ENA;
            memset(&out, 0, sizeof out);
            snprintf(want, sizeof want, "PS SPI_BARYC_CNTL=0x%08x", bad_baryc[i]);
            CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == -1 &&
                  strstr(nvmtl_g2_runtime_last_compile_error(), want) != NULL,
                  "NM2 runtime compile gate rejects non-whitelist SPI_BARYC_CNTL bits");
        }
        nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    }

    /* NM2 raw G2 IB validator + multipass validator + NM3 multipass validator. */
    uint32_t *ib = (uint32_t *)calloc(20000u, sizeof(uint32_t));
    uint32_t *tamper = (uint32_t *)calloc(20000u, sizeof(uint32_t));
    CHECK(ib && tamper, "W18C-INT IB scratch buffers allocated");
    if (ib && tamper) {
        size_t ndw = 0u;
        nvmtl_g2_validate_info_t vi;
        nvmtl_g2_multipass_validate_info mvi;
        nvmtl_mp_ib_validate_info mpvi;

        /* Single-pass raw G2 IB: SAMPLE valid. */
        CHECK(w18c_emit_one_pass(NVMTL_GFX11_SPI_BARYC_SAMPLE, 0x00000002u, 1, ib, 20000u, &ndw) == 0,
              "NM2 raw G2 emitter emits SAMPLE pass");
        CHECK(nvmtl_g2_validate_ib_ex(ib, ndw, 1, 1, &vi) == NVMTL_G2_OK,
              "NM2 raw IB validator accepts SAMPLE");

        /* Single-pass raw G2 IB: CENTER + POS_FLOAT_ENA valid. */
        CHECK(w18c_emit_one_pass(NVMTL_GFX11_SPI_BARYC_CENTER, W18C_POS_FLOAT_ENA, 1, ib, 20000u, &ndw) == 0,
              "NM2 raw G2 emitter emits CENTER + POS_FLOAT_ENA pass");
        CHECK(nvmtl_g2_validate_ib_ex(ib, ndw, 1, 1, &vi) == NVMTL_G2_OK &&
              vi.saw_spi_baryc_cntl == 1 && vi.spi_baryc_cntl_val == NVMTL_GFX11_SPI_BARYC_CENTER,
              "NM2 raw IB validator accepts CENTER 0x00000000");

        /* Single-pass raw G2 IB: invalid bits rejected with the whitelist message. */
        CHECK(w18c_emit_one_pass(NVMTL_GFX11_SPI_BARYC_SAMPLE, 0x00000002u, 1, ib, 20000u, &ndw) == 0,
              "NM2 raw G2 emitter emits baseline pass for tamper");
        for (size_t i = 0; i < sizeof bad_baryc / sizeof bad_baryc[0]; i++) {
            memcpy(tamper, ib, ndw * sizeof(uint32_t));
            CHECK(w18c_patch_baryc_writes(tamper, ndw, bad_baryc[i]) > 0u,
                  "NM2 raw IB has SPI_BARYC_CNTL writes to tamper");
            nvmtl_g2_validate_info_t bvi;
            memset(&bvi, 0, sizeof bvi);
            CHECK(nvmtl_g2_validate_ib_ex(tamper, ndw, 1, 1, &bvi) == NVMTL_G2_ERR_VALIDATE &&
                  bvi.error_reason &&
                  strstr(bvi.error_reason, "SPI_BARYC_CNTL not in {0x00000000, 0x00020000}") != NULL,
                  "NM2 raw IB validator rejects non-whitelist SPI_BARYC_CNTL bits");
        }

        /* Two-pass unified IB: SAMPLE; validated by both NM2 multipass and NM3 multipass validators. */
        CHECK(w18c_emit_two_pass(NVMTL_GFX11_SPI_BARYC_SAMPLE, 0x00000002u, ib, 20000u, &ndw) == 0,
              "W18C-INT two-pass SAMPLE unified IB emitted");
        memset(&mvi, 0, sizeof mvi);
        CHECK(nvmtl_g2_validate_multipass_ib(ib, ndw, 2u, 0, &mvi) == NVMTL_G2_OK &&
              mvi.pass_count == 2u && mvi.clear_prefix_count == 0u,
              "NM2 G2 multipass validator accepts SAMPLE 2-pass IB");
        memset(&mpvi, 0, sizeof mpvi);
        CHECK(nvmtl_mp_validate_ib(ib, ndw, 1u, 0, &mpvi) == 0 && mpvi.baryc_invariant_count > 0u,
              "NM3 multipass validator accepts SAMPLE 2-pass IB");

        /* Two-pass unified IB: CENTER + POS_FLOAT_ENA; both validators accept. */
        CHECK(w18c_emit_two_pass(NVMTL_GFX11_SPI_BARYC_CENTER, W18C_POS_FLOAT_ENA, ib, 20000u, &ndw) == 0,
              "W18C-INT two-pass CENTER unified IB emitted");
        memset(&mvi, 0, sizeof mvi);
        CHECK(nvmtl_g2_validate_multipass_ib(ib, ndw, 2u, 0, &mvi) == NVMTL_G2_OK,
              "NM2 G2 multipass validator accepts CENTER 0x00000000");
        memset(&mpvi, 0, sizeof mpvi);
        CHECK(nvmtl_mp_validate_ib(ib, ndw, 1u, 0, &mpvi) == 0 && mpvi.baryc_invariant_count > 0u,
              "NM3 multipass validator accepts CENTER 0x00000000");

        /* Two-pass unified IB: tamper baryc to invalid bits; both validators reject. */
        CHECK(w18c_emit_two_pass(NVMTL_GFX11_SPI_BARYC_SAMPLE, 0x00000002u, ib, 20000u, &ndw) == 0,
              "W18C-INT two-pass baseline unified IB emitted for tamper");
        for (size_t i = 0; i < sizeof bad_baryc / sizeof bad_baryc[0]; i++) {
            memcpy(tamper, ib, ndw * sizeof(uint32_t));
            CHECK(w18c_patch_baryc_writes(tamper, ndw, bad_baryc[i]) > 0u,
                  "W18C-INT unified IB has SPI_BARYC_CNTL writes to tamper");
            nvmtl_g2_multipass_validate_info bmvi;
            nvmtl_mp_ib_validate_info bmpvi;
            memset(&bmvi, 0, sizeof bmvi);
            memset(&bmpvi, 0, sizeof bmpvi);
            CHECK(nvmtl_g2_validate_multipass_ib(tamper, ndw, 2u, 0, &bmvi) == NVMTL_G2_ERR_VALIDATE &&
                  bmvi.error_reason &&
                  strstr(bmvi.error_reason, "SPI_BARYC_CNTL not in {0x00000000, 0x00020000}") != NULL,
                  "NM2 G2 multipass validator rejects non-whitelist SPI_BARYC_CNTL bits");
            const int mprc = nvmtl_mp_validate_ib(tamper, ndw, 1u, 0, &bmpvi);
            char want[96];
            snprintf(want, sizeof want, "SPI_BARYC_CNTL=0x%08x not in {0x00000000, 0x00020000}", bad_baryc[i]);
            CHECK(mprc == -1 && bmpvi.error_reason != NULL && strstr(bmpvi.error_reason, want) != NULL,
                  "NM3 multipass validator rejects non-whitelist SPI_BARYC_CNTL bits with hex value");
        }
    }
    free(ib);
    free(tamper);
}

/* ---- 2. NM1 -> NM2 -> NM3 value hand-off ----------------------------------------------------------------------- */

static void test_nm1_nm2_nm3_handoff(uint32_t nm1_baryc, uint32_t nm1_ena)
{
    char err[320];
    const int nm1_ok = nvmtl_gfx11_spi_baryc_valid(nm1_baryc, nm1_ena);
    CHECK(nm1_ok == 1, "W18C-INT NM1-compiled PS value satisfies the shared BARYC whitelist");

    /* NM1 layout validator accepts the exact compiled metadata. */
    nullarc_air_nir_graphics_result_t r;
    init_layout_ps(&r, nm1_baryc, nm1_ena);
    err[0] = '\0';
    CHECK(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err) == 0,
          "W18C-INT NM1-compiled PS metadata passes NM1 layout validate");

    /* NM2 G2 runtime meta gate + compile hook accept the exact compiled metadata. */
    nvmtl_g1_runtime_compiled_shader ps;
    const char *verr = NULL;
    init_ps_meta(&ps, nm1_baryc, nm1_ena);
    CHECK(nvmtl_g2_runtime_validate_shader_invariants(NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps, &verr) == 0,
          "W18C-INT NM1-compiled PS metadata passes NM2 runtime validate_shader_invariants");

    unsetenv("NVMTL_RENDER_G2_AIR_NIR");
    w18c_mock_ctx mc;
    memset(&mc, 0, sizeof mc);
    mc.baryc = nm1_baryc;
    mc.ena = nm1_ena;
    nvmtl_g1_runtime_set_graphics_compiler_hook(w18c_mock_compile, &mc);
    nvmtl_g1_runtime_compiled_shader out;
    memset(&out, 0, sizeof out);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == 0 &&
          out.spi_baryc_cntl == nm1_baryc && out.spi_ps_input_ena == nm1_ena,
          "W18C-INT NM1-compiled PS metadata passes NM2 G2 runtime compile gate");
    nvmtl_g1_runtime_compiled_shader_free(&out);
    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);

    /* NM2 T# 2DArray RGBA32Float encode (IMG_FMT=63, TYPE=13, DEPTH=2). */
    nvmtl_g1_exec_tex_desc_ex ex;
    uint32_t xt[8];
    memset(&ex, 0, sizeof ex);
    ex.vmid_b_va = 0xFFFF800000400000ull;
    ex.width = 16u;
    ex.height = 16u;
    ex.row_pitch_bytes = 256u;
    ex.mip_count = 1u;
    ex.array_length = 3u;
    ex.sample_count = 1u;
    ex.tex_type = NVMTL_G1_TEX_2D_ARRAY;
    ex.format = NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT;
    ex.tiling = (uint32_t)NVMTL_G1_TILING_LINEAR_BUFFER;
    ex.alloc_bytes = 256ull * 16ull * 3ull;
    ex.mip_level = 0u;
    ex.slice = 0u;
    memset(xt, 0, sizeof xt);
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&ex, xt) == NVMTL_G1_EXEC_OK &&
          ((xt[1] >> 20) & 0x1FFu) == 63u &&
          ((xt[3] >> 28) & 0xFu) == 13u &&
          (xt[4] & 0x1FFFu) == 2u,
          "W18C-INT NM2 T# 2DArray RGBA32Float encodes IMG_FMT=63 TYPE=13 DEPTH=2");
    ex.slice = 1u;
    uint32_t xt_sent[8];
    memset(xt_sent, 0x5A, sizeof xt_sent);
    memset(xt, 0x5A, sizeof xt);
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&ex, xt) == NVMTL_G1_EXEC_ERR_TEX_DESC &&
          memcmp(xt, xt_sent, sizeof xt) == 0,
          "W18C-INT NM2 T# encoder rejects nonzero view slice fail-closed (out untouched)");

    /* NM3 coherency lifecycle: BOTH_CLEAN -> failed native attempt release(0) -> read-only RADV fallback
     * (desync stays 0) -> retry native attempt succeeds. */
    nvmtl_buf_coh coh;
    nvmtl_coh_init(&coh);
    int fail_closed = 0;
    CHECK(coh.state == NVMTL_COH_BOTH_CLEAN && fail_closed == 0,
          "W18C-INT coherency starts BOTH_CLEAN with desync clear");
    nvmtl_g2_surface_coh_action act = nvmtl_g2_coh_native_acquire(&coh, 0, &fail_closed);
    CHECK(act == NVMTL_G2_COH_OK && coh.state == NVMTL_COH_NATIVE && coh.in_flight_native_refs == 1u &&
          fail_closed == 0,
          "W18C-INT clean native attempt acquires the VMID-B plane");
    /* The native compile/validate/encode fails before submission: release with gpu_wrote = 0. */
    (void)nvmtl_coh_native_release(&coh, 0);
    CHECK(coh.state == NVMTL_COH_BOTH_CLEAN && coh.in_flight_native_refs == 0u,
          "W18C-INT failed native attempt release(0) restores BOTH_CLEAN (no stale NATIVE)");
    /* RADV fallback submission is positively proven read-only (radv_wrote = 0) with no RADV alias. */
    act = nvmtl_g2_coh_radv_before(&coh, 0, &fail_closed);
    CHECK(act == NVMTL_G2_COH_OK && fail_closed == 0,
          "W18C-INT read-only RADV fallback enters the boundary without a copy");
    act = nvmtl_g2_coh_radv_after(&coh, 0, 0, &fail_closed);
    CHECK(act == NVMTL_G2_COH_OK && fail_closed == 0 && coh.state == NVMTL_COH_BOTH_CLEAN,
          "W18C-INT read-only RADV fallback keeps desync == 0 and BOTH_CLEAN");
    /* Retry: the native attempt succeeds and writes VMID-B. */
    act = nvmtl_g2_coh_native_acquire(&coh, 0, &fail_closed);
    CHECK(act == NVMTL_G2_COH_OK && nvmtl_g2_coh_native_usable(&coh, fail_closed) == 1 &&
          fail_closed == 0,
          "W18C-INT retry native attempt is usable after the read-only RADV fallback");
    (void)nvmtl_coh_native_release(&coh, 1);
    CHECK(coh.state == NVMTL_COH_NATIVE && coh.in_flight_native_refs == 0u,
          "W18C-INT successful retry native write commits NATIVE state");

    /* Fail-closed control: a RADV write without an alias latches desync and blocks native reuse. */
    nvmtl_buf_coh bad;
    nvmtl_coh_init(&bad);
    int bad_fc = 0;
    (void)nvmtl_g2_coh_radv_before(&bad, 0, &bad_fc);
    (void)nvmtl_g2_coh_radv_after(&bad, 1, 0, &bad_fc);
    CHECK(bad_fc == 1 && nvmtl_g2_coh_native_usable(&bad, bad_fc) == 0,
          "W18C-INT RADV write without alias latches desync and refuses native reuse");
}

/* ---- 3. NM3 skip reason + FC graduation + GFX_TEX_EXT + MSAA fail-closed --------------------------------------- */

static void test_skip_reason_fc_and_msaa(void)
{
    /* NM3 mp-refuse skip reason: non-empty reason naming the exact enum, fail mask 0, histograms untouched. */
    nvmtl_mp_stats_reset();
    const char *reason = nvmtl_g1_shadow_diff_skip_reason_str((uint32_t)NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED);
    CHECK(reason != NULL && strstr(reason, "NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED") != NULL,
          "W18C-INT shadow-diff skip reason string names its exact enum");
    nvmtl_mp_note_skip_reason(reason);
    nvmtl_mp_stats st;
    memset(&st, 0, sizeof st);
    nvmtl_mp_stats_get(&st);
    CHECK(nvmtl_mp_last_error()[0] != '\0' &&
          strstr(nvmtl_mp_last_error(), "NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED") != NULL,
          "W18C-INT nvmtl_mp_note_skip_reason publishes a non-empty mp-refuse reason");
    CHECK(nvmtl_mp_last_fail_mask() == 0ull,
          "W18C-INT nvmtl_mp_note_skip_reason keeps nvmtl_mp_last_fail_mask() == 0");
    CHECK(st.multipass_attempts == 0ull && st.multipass_fallbacks == 0ull,
          "W18C-INT nvmtl_mp_note_skip_reason leaves multipass histograms untouched");

    /* FC graduation gate: default-ON; exact FC=0 kill-switch overrides PHASE15=1. */
    struct { const char *p15; const char *fc; int want; } const gate[] = {
        { NULL, NULL, 1 },
        { "0", NULL, 1 },
        { "1", NULL, 1 },
        { NULL, "0", 0 },
        { "1", "0", 0 },
        { NULL, "1", 1 },
        { "1", "1", 1 },
        { NULL, "true", 0 },
        { "1", "true", 1 },
        { "0", "1", 1 },
    };
    for (size_t i = 0; i < sizeof gate / sizeof gate[0]; i++) {
        const int g2 = nvmtl_air_nir_fc_selected(gate[i].p15, gate[i].fc);
        const int g1 = nvmtl_g1_runtime_fc_optin_enabled(gate[i].fc, gate[i].p15);
        CHECK(g2 == gate[i].want && g1 == g2,
              "W18C-INT FC gate parity: default-ON and exact FC=0 kill-switch overrides PHASE15=1");
    }
    /* GFX_TEX_EXT stays exact-"1" default-OFF (not graduated). */
    CHECK(nvmtl_air_nir_gfx_tex_ext_selected(NULL) == 0 &&
          nvmtl_air_nir_gfx_tex_ext_selected("0") == 0 &&
          nvmtl_air_nir_gfx_tex_ext_selected("yes") == 0 &&
          nvmtl_air_nir_gfx_tex_ext_selected("1") == 1,
          "W18C-INT GFX_TEX_EXT stays exact-\"1\" default-OFF");

    /* Frozen 4x MSAA fail-closed masks (0x400 / 0x800) and capture ineligible-mask latching. */
    CHECK(NVMTL_G2_FB_UNSUPPORTED_MSAA == 0x400ull,
          "W18C-INT NVMTL_G2_FB_UNSUPPORTED_MSAA stays 0x400");
    CHECK(NVMTL_G2_FB_UNSUPPORTED_RESOLVE == 0x800ull,
          "W18C-INT NVMTL_G2_FB_UNSUPPORTED_RESOLVE stays 0x800");
    CHECK(NVMTL_G2_RUNTIME_SPI_BARYC_CNTL == NVMTL_GFX11_SPI_BARYC_SAMPLE,
          "W18C-INT G2 runtime default SPI_BARYC_CNTL stays SAMPLE 0x00020000");
    nvmtl_g2_runtime_capture *cap = nvmtl_g2_runtime_capture_create();
    CHECK(cap != NULL, "W18C-INT G2 capture allocated for MSAA mask check");
    if (cap) {
        CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == 0ull,
              "W18C-INT G2 capture starts with zero ineligible mask");
        nvmtl_g2_runtime_capture_note_ineligible(cap, NVMTL_G2_FB_UNSUPPORTED_MSAA);
        CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == 0x400ull,
              "W18C-INT 4x MSAA unsupported latches 0x400");
        nvmtl_g2_runtime_capture_note_ineligible(cap, NVMTL_G2_FB_UNSUPPORTED_RESOLVE);
        CHECK((nvmtl_g2_runtime_capture_ineligible_mask(cap) & (0x400ull | 0x800ull)) == (0x400ull | 0x800ull),
              "W18C-INT 4x MSAA resolve unsupported latches 0x800");
        nvmtl_g2_runtime_capture_destroy(cap);
    }
}

int main(int argc, char **argv)
{
    uint32_t nm1_baryc = NVMTL_GFX11_SPI_BARYC_CENTER;
    uint32_t nm1_ena = W18C_POS_FLOAT_ENA;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--nm1-baryc") == 0 && i + 1 < argc) {
            nm1_baryc = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "--nm1-ena") == 0 && i + 1 < argc) {
            nm1_ena = (uint32_t)strtoul(argv[++i], NULL, 0);
        }
    }

    test_baryc_whitelist_agreement();
    test_nm1_nm2_nm3_handoff(nm1_baryc, nm1_ena);
    test_skip_reason_fc_and_msaa();

    printf("test_wave18c_integration_cross_track: %d passed, %d failed (nm1 baryc=0x%08x ena=0x%08x)\n",
           g_pass, g_fail, nm1_baryc, nm1_ena);
    return (g_fail == 0) ? 0 : 1;
}
