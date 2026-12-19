/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * test_native_render_g05.c - Strictly offline ASan+UBSan unit test suite for Native Render G0.5
 * (GFX11 IP_GFX Textured Quad Compositor Prototype, Item 120).
 *
 * ZERO IOKit calls, ZERO GPU submissions, ZERO WindowServer touches.
 */
#include "nvmtl_native_render_g05.h"

#define NVMTL_G05_PROBE_TEST_HELPERS_ONLY
#include "../tools/native_render_g05_probe.c"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (cond) {                                                                                \
            g_pass++;                                                                              \
        } else {                                                                                   \
            g_fail++;                                                                              \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
        }                                                                                          \
    } while (0)

#define CHECK_EQ_U32(got, want)                                                                    \
    do {                                                                                           \
        const uint32_t _g = (uint32_t)(got);                                                       \
        const uint32_t _w = (uint32_t)(want);                                                      \
        if (_g == _w) {                                                                            \
            g_pass++;                                                                              \
        } else {                                                                                   \
            g_fail++;                                                                              \
            fprintf(stderr, "FAIL %s:%d: %s == 0x%08X (want 0x%08X)\n",                            \
                    __FILE__, __LINE__, #got, _g, _w);                                             \
        }                                                                                          \
    } while (0)

/* Find the last value written to a context/SH/UCONFIG register in an IB. */
static int find_last_reg_write(const uint32_t *ib, size_t ndw, uint32_t target_reg, uint32_t *val_out)
{
    int found = 0;
    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (pos + 1u + payload > ndw) break;

        uint32_t base = 0u;
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) base = NVMTL_GFX11_CONTEXT_REG_BASE;
        else if (op == NVMTL_GFX11_PKT3_SET_SH_REG) base = NVMTL_GFX11_SH_REG_BASE;
        else if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG ||
                 op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX) base = NVMTL_GFX11_UCONFIG_REG_BASE;

        if (base && payload >= 2u) {
            const uint32_t reg_idx = ib[pos + 1u] & 0xFFFFu;
            const uint32_t nvals = payload - 1u;
            const uint32_t reg0 = base + (reg_idx << 2);
            for (uint32_t i = 0u; i < nvals; i++) {
                if (reg0 + i * 4u == target_reg) {
                    if (val_out) *val_out = ib[pos + 2u + i];
                    found = 1;
                }
            }
        }
        pos += 1u + payload;
    }
    return found;
}

/* 1. Verify Mesa GFX11 register pins & ACO Wave32 ISA invariants */
static void test_mesa_pins_and_isa(void)
{
    CHECK_EQ_U32(NVMTL_R_028644_SPI_PS_INPUT_CNTL_0, 0x00028644u);
    CHECK_EQ_U32(NVMTL_R_031110_SPI_GS_THROTTLE_CNTL1, 0x00031110u);
    CHECK_EQ_U32(NVMTL_R_031114_SPI_GS_THROTTLE_CNTL2, 0x00031114u);
    CHECK_EQ_U32(NVMTL_R_031118_SPI_ATTRIBUTE_RING_BASE, 0x00031118u);
    CHECK_EQ_U32(NVMTL_R_03111C_SPI_ATTRIBUTE_RING_SIZE, 0x0003111Cu);
    CHECK_EQ_U32(NVMTL_R_0283D0_PA_SC_VRS_OVERRIDE_CNTL, 0x000283D0u);
    CHECK_EQ_U32(NVMTL_R_03098C_GE_VRS_RATE, 0x0003098Cu);
    CHECK_EQ_U32(NVMTL_R_02882C_PA_SU_PRIM_FILTER_CNTL, 0x0002882Cu);
    CHECK_EQ_U32(NVMTL_R_028BD4_PA_SC_CENTROID_PRIORITY_0, 0x00028BD4u);
    CHECK_EQ_U32(NVMTL_R_028BF8_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0, 0x00028BF8u);
    CHECK_EQ_U32(NVMTL_R_028C08_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y0_0, 0x00028C08u);
    CHECK_EQ_U32(NVMTL_R_028C18_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y1_0, 0x00028C18u);
    CHECK_EQ_U32(NVMTL_R_028C28_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y1_0, 0x00028C28u);
    CHECK_EQ_U32(NVMTL_GFX11_V_028A90_VGT_FLUSH, 36u);
    CHECK_EQ_U32(NVMTL_GFX11_V_028A90_BOTTOM_OF_PIPE_TS, 40u);

    nvmtl_gfx11_ref_shader vs, ps;
    nvmtl_g05_get_ref_quad_ngg_vs(&vs);
    nvmtl_g05_get_ref_textured_ps(&ps);

    CHECK(vs.dwords != NULL);
    CHECK_EQ_U32(vs.ndw, 62u);
    CHECK_EQ_U32(vs.exec_bytes, 228u);
    CHECK_EQ_U32(vs.user_sgpr_count, 12u);
    CHECK_EQ_U32(vs.rsrc1, 0x082C0001u);
    CHECK_EQ_U32(vs.rsrc2, 0x00000018u);
    CHECK_EQ_U32(vs.rsrc3, 0x003FFFFDu);
    CHECK_EQ_U32(vs.rsrc4, 0x023F0001u);
    /* Verify ACO trailing s_endpgm + 5x s_code_end markers */
    CHECK_EQ_U32(vs.dwords[vs.ndw - 6u], NVMTL_GFX11_S_ENDPGM);
    for (uint32_t i = vs.ndw - 5u; i < vs.ndw; i++)
        CHECK_EQ_U32(vs.dwords[i], NVMTL_GFX11_S_CODE_END);
    /* Verify key GFX11 VS ISA words: buffer_store_dwordx4 idxen swizzled + s_waitcnt_vscnt + exp pos0 */
    CHECK_EQ_U32(vs.dwords[47], 0xE0740000u); /* MUBUF buffer_store_dwordx4 */
    CHECK_EQ_U32(vs.dwords[53], 0xBC7C0000u); /* s_waitcnt_vscnt null, 0 (GFX11 attr ring bug WA) */
    CHECK_EQ_U32(vs.dwords[54], 0xF80008CFu); /* exp pos0 done */

    CHECK(ps.dwords != NULL);
    CHECK_EQ_U32(ps.ndw, 31u);
    CHECK_EQ_U32(ps.exec_bytes, 104u);
    CHECK_EQ_U32(ps.user_sgpr_count, 12u);
    CHECK_EQ_U32(ps.rsrc1, 0x002C0001u);
    CHECK_EQ_U32(ps.rsrc2, 0x00000018u);
    CHECK_EQ_U32(ps.rsrc3, 0x007F003Fu);
    CHECK_EQ_U32(ps.rsrc4, 0x00030000u);
    CHECK_EQ_U32(ps.spi_ps_input_ena, 0x00000002u);
    CHECK_EQ_U32(ps.spi_ps_input_addr, 0x00000002u);
    CHECK_EQ_U32(ps.spi_shader_col_format, NVMTL_V_028714_SPI_SHADER_FP16_ABGR);
    /* Verify key GFX11 PS ISA words: s_wqm_b32, lds_param_load attr0.{x,y}, image_sample_lz, exp mrt0, s_endpgm */
    CHECK_EQ_U32(ps.dwords[1], 0xBEFE1C7Eu); /* s_wqm_b32 exec_lo, exec_lo */
    CHECK_EQ_U32(ps.dwords[3], 0xCE0F0002u); /* lds_param_load v2, attr0.x */
    CHECK_EQ_U32(ps.dwords[4], 0xCE0F0103u); /* lds_param_load v3, attr0.y */
    CHECK_EQ_U32(ps.dwords[16], 0xF07C0F04u);/* image_sample_lz dmask:0xf 2D */
    CHECK_EQ_U32(ps.dwords[17], 0x08000004u);/* rsrc=s[0:7] samp=s[8:11] vaddr=v4 vdata=v0 */
    CHECK_EQ_U32(ps.dwords[23], 0xF8000803u);/* exp mrt0 compr done vm */
    CHECK_EQ_U32(ps.dwords[ps.ndw - 6u], NVMTL_GFX11_S_ENDPGM);
    for (uint32_t i = ps.ndw - 5u; i < ps.ndw; i++)
        CHECK_EQ_U32(ps.dwords[i], NVMTL_GFX11_S_CODE_END);
}

/* 2. Verify GFX11 attribute ring V#, T#, and S# descriptor packing */
static void test_descriptors(void)
{
    uint32_t vdesc[4] = { 0 };
    const uint64_t attr_va = 0xFFFF800000100000ull;
    const uint32_t attr_sz = NVMTL_GFX11_ATTR_RING_DEFAULT_BYTES; /* 768 KiB = 0xC0000 */

    CHECK_EQ_U32(nvmtl_g05_build_attr_ring_vdesc(attr_va, attr_sz, 1u, vdesc), NVMTL_GFX11_RENDER_OK);
    CHECK_EQ_U32(vdesc[0], 0x00100000u);
    /* word1: base_hi=0x8000 | stride=16 (<<16 -> 0x00100000) | swizzle_en=3 (<<30 -> 0xC0000000) */
    CHECK_EQ_U32(vdesc[1], 0xC0108000u);
    CHECK_EQ_U32(vdesc[2], 0x000C0000u);
    /* word3: DST_SEL=XYZW (0xFAC) | FORMAT=63 (<<12 -> 0x3F000) | INDEX_STRIDE=2 (<<21 -> 0x400000) | OOB=0 */
    CHECK_EQ_U32(vdesc[3], 0x0043FFACu);

    /* Reject low-window VA, misaligned VA, zero size, >16MiB size, wrap-around, bad param count */
    CHECK(nvmtl_g05_build_attr_ring_vdesc(0x0000000100100000ull, attr_sz, 1u, vdesc) != NVMTL_GFX11_RENDER_OK);
    CHECK(nvmtl_g05_build_attr_ring_vdesc(0xFFFF800000100100ull, attr_sz, 1u, vdesc) != NVMTL_GFX11_RENDER_OK);
    CHECK(nvmtl_g05_build_attr_ring_vdesc(attr_va, 0u, 1u, vdesc) != NVMTL_GFX11_RENDER_OK);
    CHECK(nvmtl_g05_build_attr_ring_vdesc(attr_va, 0x02000000u, 1u, vdesc) != NVMTL_GFX11_RENDER_OK);
    CHECK(nvmtl_g05_build_attr_ring_vdesc(0xFFFF8000FFFF0000ull, 0x20000u, 1u, vdesc) != NVMTL_GFX11_RENDER_OK);
    CHECK(nvmtl_g05_build_attr_ring_vdesc(attr_va, attr_sz, 0u, vdesc) != NVMTL_GFX11_RENDER_OK);

    /* Verify P2 T# (RGBA8 & BGRA8) + S# (nearest & linear) */
    nvmtl_gfx11_tex2d_linear_desc td;
    memset(&td, 0, sizeof td);
    td.gpu_va = 0x0000000100200000ull;
    td.width = 100u;
    td.height = 100u;
    td.row_pitch_bytes = nvmtl_gfx11_tex_linear_pitch(100u, NVMTL_GFX11_TEX_FMT_BGRA8_UNORM);
    td.size_bytes = (uint64_t)td.row_pitch_bytes * 100ull;
    td.format = NVMTL_GFX11_TEX_FMT_BGRA8_UNORM;
    CHECK_EQ_U32(td.row_pitch_bytes, 512u);

    uint32_t tdesc[8] = { 0 };
    CHECK_EQ_U32(nvmtl_pm4_write_gfx11_tex2d_linear(&td, tdesc), NVMTL_PM4_OK);
    CHECK_EQ_U32(tdesc[0], (uint32_t)(td.gpu_va >> 8));
    CHECK_EQ_U32(tdesc[4], 127u); /* 512/4 - 1 = 127 */

    nvmtl_gfx11_sampler_desc sd_near, sd_lin;
    nvmtl_g05_init_compositor_sampler(&sd_near, NVMTL_GFX11_FILTER_NEAREST);
    nvmtl_g05_init_compositor_sampler(&sd_lin, NVMTL_GFX11_FILTER_LINEAR);
    uint32_t s_near[4] = { 0 }, s_lin[4] = { 0 };
    CHECK_EQ_U32(nvmtl_pm4_write_gfx11_sampler(&sd_near, s_near), NVMTL_PM4_OK);
    CHECK_EQ_U32(nvmtl_pm4_write_gfx11_sampler(&sd_lin, s_lin), NVMTL_PM4_OK);
    /* Nearest sets TRUNC_COORD=1 (bit 27); linear sets TRUNC_COORD=0 and MAG/MIN=1 */
    CHECK((s_near[0] & (1u << 27)) != 0u);
    CHECK((s_lin[0] & (1u << 27)) == 0u);
    CHECK_EQ_U32((s_lin[2] >> 20) & 0xFu, 0x5u);
}

/* 3. Verify scissor validation & register encoding */
static void test_scissor_validation_and_emit(void)
{
    nvmtl_g05_rect r = { 16u, 24u, 64u, 48u };
    CHECK_EQ_U32(nvmtl_g05_validate_scissor(&r, 128u, 128u), NVMTL_GFX11_RENDER_OK);

    /* Reject zero-width, zero-height, out-of-bounds, overflow */
    nvmtl_g05_rect bad_w = { 0u, 0u, 0u, 10u };
    nvmtl_g05_rect bad_h = { 0u, 0u, 10u, 0u };
    nvmtl_g05_rect bad_oob_x = { 100u, 0u, 30u, 10u };
    nvmtl_g05_rect bad_oob_y = { 0u, 100u, 10u, 30u };
    nvmtl_g05_rect bad_ovf = { 0xFFFFFFFFu, 0u, 10u, 10u };
    CHECK(nvmtl_g05_validate_scissor(&bad_w, 128u, 128u) != NVMTL_GFX11_RENDER_OK);
    CHECK(nvmtl_g05_validate_scissor(&bad_h, 128u, 128u) != NVMTL_GFX11_RENDER_OK);
    CHECK(nvmtl_g05_validate_scissor(&bad_oob_x, 128u, 128u) != NVMTL_GFX11_RENDER_OK);
    CHECK(nvmtl_g05_validate_scissor(&bad_oob_y, 128u, 128u) != NVMTL_GFX11_RENDER_OK);
    CHECK(nvmtl_g05_validate_scissor(&bad_ovf, 128u, 128u) != NVMTL_GFX11_RENDER_OK);

    uint32_t words[32];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, words, 32u);
    CHECK_EQ_U32(nvmtl_g05_emit_scissor(&ib, &r, 128u, 128u), NVMTL_GFX11_RENDER_OK);

    uint32_t tl = 0u, br = 0u;
    const uint32_t expect_tl = NVMTL_GFX11_SCISSOR_TL(16u, 24u);
    const uint32_t expect_br = NVMTL_GFX11_SCISSOR_BR(80u, 72u);
    CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_028204_PA_SC_WINDOW_SCISSOR_TL, &tl));
    CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_028208_PA_SC_WINDOW_SCISSOR_BR, &br));
    CHECK_EQ_U32(tl, expect_tl);
    CHECK_EQ_U32(br, expect_br);
    CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_028240_PA_SC_GENERIC_SCISSOR_TL, &tl));
    CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_028244_PA_SC_GENERIC_SCISSOR_BR, &br));
    CHECK_EQ_U32(tl, expect_tl);
    CHECK_EQ_U32(br, expect_br);
    CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_028250_PA_SC_VPORT_SCISSOR_0_TL, &tl));
    CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_028254_PA_SC_VPORT_SCISSOR_0_BR, &br));
    CHECK_EQ_U32(tl, expect_tl);
    CHECK_EQ_U32(br, expect_br);
}

/* 4. Encode, validate, and verify registers across all 4 G0.5 suite cases + multi-layer blends */
static void test_suite_encode_and_validate(void)
{
    const uint64_t vs_va       = 0x0000000100010000ull;
    const uint64_t tex_ps_va   = 0x0000000100010200ull;
    const uint64_t solid_ps_va = 0x0000000100010300ull;
    const uint64_t rt_va       = 0x0000000100100000ull;
    const uint64_t tex_va      = 0x0000000100200000ull;
    const uint32_t attr_bytes  = NVMTL_GFX11_ATTR_RING_DEFAULT_BYTES;

    for (int i = 0; i < (int)NVMTL_G05_CASE_COUNT; i++) {
        /* Case 0 uses va_high_first = 0xFFFF800000000000 (exact live first high-window BO VA);
         * subsequent cases step by attr_bytes to mirror nvmtl_phxn_c_bo_alloc(..., high=1). */
        const uint64_t attr_va = 0xFFFF800000000000ull + (uint64_t)i * (uint64_t)attr_bytes;

        nvmtl_g05_case_spec spec;
        nvmtl_g05_get_suite_case((nvmtl_g05_suite_case_id)i, &spec);

        nvmtl_g05_pass_desc pass;
        nvmtl_g05_layer_desc layers[2];
        nvmtl_g05_build_case_pass(&spec, rt_va, tex_va, attr_va, attr_bytes,
                                  vs_va, tex_ps_va, solid_ps_va, &pass, layers);

        uint32_t words[1024];
        nvmtl_gfx11_ib ib;
        nvmtl_gfx11_ib_init(&ib, words, 1024u);

        CHECK_EQ_U32(nvmtl_g05_encode_pass_ib(&ib, &pass), NVMTL_GFX11_RENDER_OK);

        nvmtl_g05_validate_info vi;
        CHECK_EQ_U32(nvmtl_g05_validate_pass_ib(ib.buf, ib.ndw, 1, &vi), NVMTL_GFX11_RENDER_OK);
        CHECK_EQ_U32(vi.base.draw_count, spec.layer_count);
        CHECK(vi.saw_attr_ring_base);
        CHECK(vi.saw_attr_ring_size);
        CHECK(vi.saw_ps_input_cntl0);
        CHECK(vi.saw_vs_param_export);
        CHECK(vi.saw_ps_num_interp);
        CHECK(vi.saw_pre_draw_tex_inv);
        CHECK(vi.saw_vgt_flush);
        CHECK(vi.saw_vrs_override_1x1);
        CHECK(vi.saw_ge_vrs_rate_1x1);
        CHECK(vi.gs_user_data_writes == spec.layer_count * 12u);

        /* Verify cold-state VRS & 1x sample-location registers are explicitly reset before draw
         * (prevents inheriting RADV's 2x2 flat-shading VRS override on shared GFX ring, Item 125). */
        uint32_t reg_val = 0u;
        CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_0283D0_PA_SC_VRS_OVERRIDE_CNTL, &reg_val));
        CHECK_EQ_U32(reg_val, 0x00000000u);
        CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_03098C_GE_VRS_RATE, &reg_val));
        CHECK_EQ_U32(reg_val, 0x00000000u);
        CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_028848_PA_CL_VRS_CNTL, &reg_val));
        CHECK_EQ_U32(reg_val, 0x00000000u);
        CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_02882C_PA_SU_PRIM_FILTER_CNTL, &reg_val));
        CHECK_EQ_U32(reg_val, 0xC0000000u);
        CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_028BD4_PA_SC_CENTROID_PRIORITY_0, &reg_val));
        CHECK_EQ_U32(reg_val, 0x00000000u);
        CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_028BD8_PA_SC_CENTROID_PRIORITY_1, &reg_val));
        CHECK_EQ_U32(reg_val, 0x00000000u);
        CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_028BF8_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0, &reg_val));
        CHECK_EQ_U32(reg_val, 0x00000000u);
        CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_028C08_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y0_0, &reg_val));
        CHECK_EQ_U32(reg_val, 0x00000000u);
        CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_028C18_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y1_0, &reg_val));
        CHECK_EQ_U32(reg_val, 0x00000000u);
        CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_028C28_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y1_0, &reg_val));
        CHECK_EQ_U32(reg_val, 0x00000000u);

        /* Verify exact SPI_ATTRIBUTE_RING_BASE (VA[47:16] = 0x8000xxxx per ac_cmdbuf_cp.c:306),
         * SPI_ATTRIBUTE_RING_SIZE, SPI_VS_OUT_CONFIG, PA_CL_VS_OUT_CNTL, and SPI_PS_INPUT_CNTL_0 */
        CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_031110_SPI_GS_THROTTLE_CNTL1, &reg_val));
        CHECK_EQ_U32(reg_val, NVMTL_GFX11_SPI_GS_THROTTLE_CNTL1_VAL);
        CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_031114_SPI_GS_THROTTLE_CNTL2, &reg_val));
        CHECK_EQ_U32(reg_val, NVMTL_GFX11_SPI_GS_THROTTLE_CNTL2_VAL);
        CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_031118_SPI_ATTRIBUTE_RING_BASE, &reg_val));
        CHECK_EQ_U32(reg_val, (uint32_t)(attr_va >> 16));
        CHECK_EQ_U32(reg_val >> 16, 0x8000u);
        CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_03111C_SPI_ATTRIBUTE_RING_SIZE, &reg_val));
        CHECK_EQ_U32(reg_val, ((attr_bytes >> 16) - 1u) | NVMTL_S_03111C_L1_POLICY(1u));
        CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_02881C_PA_CL_VS_OUT_CNTL, &reg_val));
        CHECK_EQ_U32(reg_val, 0x00000000u);
        CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_0286C4_SPI_VS_OUT_CONFIG, &reg_val));
        CHECK_EQ_U32(reg_val, 0x00000000u); /* VS_EXPORT_COUNT=0 (1 param), NO_PC_EXPORT=0 */
        CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_028644_SPI_PS_INPUT_CNTL_0, &reg_val));
        CHECK_EQ_U32(reg_val, 0x00000000u);

        if (spec.id == NVMTL_G05_CASE_TWO_LAYER_PREMUL) {
            /* Last draw is premul blend (0x65010501) */
            CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_028780_CB_BLEND0_CONTROL, &reg_val));
            CHECK_EQ_U32(reg_val, 0x65010501u);
            CHECK_EQ_U32(vi.ps_user_data_writes, 4u + 12u); /* layer0 solid(4) + layer1 textured(12) */
        } else if (spec.id == NVMTL_G05_CASE_SCISSOR_BGRA8) {
            CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_028204_PA_SC_WINDOW_SCISSOR_TL, &reg_val));
            CHECK_EQ_U32(reg_val, NVMTL_GFX11_SCISSOR_TL(24u, 16u));
            CHECK(find_last_reg_write(ib.buf, ib.ndw, NVMTL_R_028208_PA_SC_WINDOW_SCISSOR_BR, &reg_val));
            CHECK_EQ_U32(reg_val, NVMTL_GFX11_SCISSOR_BR(96u, 96u));
        }
    }
}

/* 5. Negative fail-closed tests for encoder & G0.5 validator */
static void test_negative_fail_closed(void)
{
    nvmtl_g05_case_spec spec;
    nvmtl_g05_get_suite_case(NVMTL_G05_CASE_NEAREST_RGBA8, &spec);

    nvmtl_g05_pass_desc pass;
    nvmtl_g05_layer_desc layers[2];
    nvmtl_g05_build_case_pass(&spec,
                              0x0000000100100000ull, 0x0000000100200000ull,
                              0xFFFF800000100000ull, NVMTL_GFX11_ATTR_RING_DEFAULT_BYTES,
                              0x0000000100010000ull, 0x0000000100010200ull, 0x0000000100010300ull,
                              &pass, layers);

    uint32_t words[1024];
    nvmtl_gfx11_ib ib;

    /* Too-small IB rolls back ndw atomically */
    nvmtl_gfx11_ib_init(&ib, words, 120u);
    CHECK_EQ_U32(nvmtl_g05_encode_pass_ib(&ib, &pass), NVMTL_GFX11_RENDER_ERR_OVERFLOW);
    CHECK_EQ_U32((uint32_t)ib.ndw, 0u);

    /* Reject low-window attr_ring_va */
    nvmtl_g05_pass_desc bad = pass;
    bad.attr_ring_va = 0x0000000100300000ull;
    nvmtl_gfx11_ib_init(&ib, words, 1024u);
    CHECK(nvmtl_g05_encode_pass_ib(&ib, &bad) != NVMTL_GFX11_RENDER_OK);
    CHECK_EQ_U32((uint32_t)ib.ndw, 0u);

    /* Reject inverted dst_rect */
    nvmtl_g05_layer_desc bad_layer = layers[0];
    bad_layer.dst_rect.x1 = bad_layer.dst_rect.x0;
    bad = pass;
    bad.layers = &bad_layer;
    nvmtl_gfx11_ib_init(&ib, words, 1024u);
    CHECK_EQ_U32(nvmtl_g05_encode_pass_ib(&ib, &bad), NVMTL_GFX11_RENDER_ERR_DRAW);

    /* Reject unsupported texture format (e.g. R32_UINT in G0.5 RGBA8/BGRA8 compositor) */
    bad_layer = layers[0];
    bad_layer.tex.format = NVMTL_GFX11_TEX_FMT_R32_UINT;
    bad = pass;
    bad.layers = &bad_layer;
    nvmtl_gfx11_ib_init(&ib, words, 1024u);
    CHECK_EQ_U32(nvmtl_g05_encode_pass_ib(&ib, &bad), NVMTL_GFX11_RENDER_ERR_RT_FORMAT);

    /* Reject out-of-bounds scissor */
    bad_layer = layers[0];
    bad_layer.has_scissor = 1;
    bad_layer.scissor_rect.x = 120u;
    bad_layer.scissor_rect.y = 0u;
    bad_layer.scissor_rect.width = 16u;
    bad_layer.scissor_rect.height = 16u;
    bad = pass;
    bad.layers = &bad_layer;
    nvmtl_gfx11_ib_init(&ib, words, 1024u);
    CHECK(nvmtl_g05_encode_pass_ib(&ib, &bad) != NVMTL_GFX11_RENDER_OK);

    /* Validator rejects a G0 solid IB when expect_textured=1 (no attr ring / no param export / no tex inv) */
    nvmtl_gfx11_render_draw_desc g0_draw;
    const float rgba[4] = { 0.25f, 0.50f, 0.75f, 1.0f };
    CHECK_EQ_U32(nvmtl_gfx11_init_solid_fullscreen_draw(&g0_draw, &pass.rt, NVMTL_GFX11_BLEND_OPAQUE,
                                                        0x0000000100010000ull, 0x0000000100010100ull, rgba),
                 NVMTL_GFX11_RENDER_OK);
    nvmtl_gfx11_ib_init(&ib, words, 1024u);
    CHECK_EQ_U32(nvmtl_gfx11_encode_render_ib(&ib, &g0_draw), NVMTL_GFX11_RENDER_OK);
    nvmtl_g05_validate_info vi;
    CHECK_EQ_U32(nvmtl_g05_validate_pass_ib(ib.buf, ib.ndw, 1, &vi), NVMTL_GFX11_RENDER_ERR_VALIDATE);

    /* Validator rejects a corrupted SPI_ATTRIBUTE_RING_BASE (zero or missing high-window 0x8000 upper 16 bits,
     * regression test for Wave 4 dw=510 bug where (attr_va & 0xFFFFFFFF) >> 16 dropped VA[47:32]). */
    nvmtl_gfx11_ib_init(&ib, words, 1024u);
    CHECK_EQ_U32(nvmtl_g05_encode_pass_ib(&ib, &pass), NVMTL_GFX11_RENDER_OK);
    size_t ring_base_dw = 0u;
    for (size_t pos = 0u; pos + 6u <= ib.ndw; ) {
        const uint32_t hdr = ib.buf[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG && payload == 5u &&
            NVMTL_GFX11_UCONFIG_REG_BASE + ((ib.buf[pos + 1u] & 0xFFFFu) << 2) == NVMTL_R_031110_SPI_GS_THROTTLE_CNTL1) {
            ring_base_dw = pos + 4u; /* +0=hdr, +1=idx, +2=CNTL1, +3=CNTL2, +4=RING_BASE */
            break;
        }
        pos += 1u + payload;
    }
    CHECK(ring_base_dw != 0u);
    const uint32_t saved_ring_base = ib.buf[ring_base_dw];
    CHECK_EQ_U32(saved_ring_base, 0x80000010u);
    /* Corrupted to truncated low-32 shift 0x00000010 (missing 0x8000 high-window bits) -> MUST FAIL */
    ib.buf[ring_base_dw] = 0x00000010u;
    CHECK_EQ_U32(nvmtl_g05_validate_pass_ib(ib.buf, ib.ndw, 1, &vi), NVMTL_GFX11_RENDER_ERR_VALIDATE);
    /* Corrupted to 0x00000000 -> MUST FAIL */
    ib.buf[ring_base_dw] = 0x00000000u;
    CHECK_EQ_U32(nvmtl_g05_validate_pass_ib(ib.buf, ib.ndw, 1, &vi), NVMTL_GFX11_RENDER_ERR_VALIDATE);
    /* Restored -> PASS */
    ib.buf[ring_base_dw] = saved_ring_base;
    CHECK_EQ_U32(nvmtl_g05_validate_pass_ib(ib.buf, ib.ndw, 1, &vi), NVMTL_GFX11_RENDER_OK);

    /* Validator rejects non-zero PA_SC_VRS_OVERRIDE_CNTL (e.g. RADV 2x2 flat-shading VRS 0x00000051)
     * and non-zero GE_VRS_RATE (Item 125 regression test). */
    size_t vrs_override_dw = 0u, ge_vrs_dw = 0u;
    for (size_t pos = 0u; pos < ib.ndw; ) {
        const uint32_t hdr = ib.buf[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG && payload >= 2u) {
            const uint32_t r0 = NVMTL_GFX11_CONTEXT_REG_BASE + ((ib.buf[pos + 1u] & 0xFFFFu) << 2);
            for (uint32_t k = 0u; k + 1u < payload; k++) {
                if (r0 + k * 4u == NVMTL_R_0283D0_PA_SC_VRS_OVERRIDE_CNTL)
                    vrs_override_dw = pos + 2u + k;
            }
        } else if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG && payload >= 2u) {
            const uint32_t r0 = NVMTL_GFX11_UCONFIG_REG_BASE + ((ib.buf[pos + 1u] & 0xFFFFu) << 2);
            for (uint32_t k = 0u; k + 1u < payload; k++) {
                if (r0 + k * 4u == NVMTL_R_03098C_GE_VRS_RATE)
                    ge_vrs_dw = pos + 2u + k;
            }
        }
        pos += 1u + payload;
    }
    CHECK(vrs_override_dw != 0u);
    CHECK(ge_vrs_dw != 0u);
    ib.buf[vrs_override_dw] = NVMTL_S_0283D0_VRS_OVERRIDE_RATE_COMBINER_MODE(NVMTL_V_0283D0_SC_VRS_COMB_MODE_OVERRIDE) |
                              NVMTL_S_0283D0_VRS_RATE(5u); /* 2x2 VRS override (0x51) */
    CHECK_EQ_U32(nvmtl_g05_validate_pass_ib(ib.buf, ib.ndw, 1, &vi), NVMTL_GFX11_RENDER_ERR_VALIDATE);
    ib.buf[vrs_override_dw] = 0u;
    CHECK_EQ_U32(nvmtl_g05_validate_pass_ib(ib.buf, ib.ndw, 1, &vi), NVMTL_GFX11_RENDER_OK);

    ib.buf[ge_vrs_dw] = NVMTL_S_03098C_RATE_X(1u) | NVMTL_S_03098C_RATE_Y(1u); /* 2x2 per-draw VRS */
    CHECK_EQ_U32(nvmtl_g05_validate_pass_ib(ib.buf, ib.ndw, 1, &vi), NVMTL_GFX11_RENDER_ERR_VALIDATE);
    ib.buf[ge_vrs_dw] = 0u;
    CHECK_EQ_U32(nvmtl_g05_validate_pass_ib(ib.buf, ib.ndw, 1, &vi), NVMTL_GFX11_RENDER_OK);
}

/* 6. Software compositor golden math: nearest 1:1, scissor preservation, premul + srcalpha blend, bilinear scale + padding */
static void test_software_compositor_golden(void)
{
    /* Case A: 1:1 Nearest RGBA8 exact texel identity */
    {
        nvmtl_g05_case_spec spec;
        nvmtl_g05_get_suite_case(NVMTL_G05_CASE_NEAREST_RGBA8, &spec);
        nvmtl_g05_pass_desc pass;
        nvmtl_g05_layer_desc layers[2];
        nvmtl_g05_build_case_pass(&spec, 0x0000000100100000ull, 0x0000000100200000ull,
                                  0xFFFF800000100000ull, NVMTL_GFX11_ATTR_RING_DEFAULT_BYTES,
                                  0x0000000100010000ull, 0x0000000100010200ull, 0x0000000100010300ull,
                                  &pass, layers);

        const size_t rt_sz = (size_t)pass.rt.pitch_bytes * pass.rt.height;
        const size_t tx_sz = (size_t)layers[0].tex.row_pitch_bytes * layers[0].tex.height;
        uint8_t *rt_buf = (uint8_t *)malloc(rt_sz);
        uint8_t *tx_buf = (uint8_t *)malloc(tx_sz);
        CHECK(rt_buf && tx_buf);

        nvmtl_g05_prefill_surface(rt_buf, pass.rt.width, pass.rt.height, pass.rt.pitch_bytes,
                                  NVMTL_G05_CLEAR_SENTINEL_U32, NVMTL_G05_PAD_SENTINEL_BYTE);
        nvmtl_g05_fill_tex_pattern(tx_buf, layers[0].tex.width, layers[0].tex.height,
                                   layers[0].tex.row_pitch_bytes, layers[0].tex.format, spec.tex_pat);

        nvmtl_g05_cpu_tex_view view = { tx_buf, layers[0].tex };
        CHECK_EQ_U32(nvmtl_g05_sw_render_pass(&pass, &view, rt_buf, rt_sz), NVMTL_GFX11_RENDER_OK);

        nvmtl_g05_compare_report rep;
        CHECK(nvmtl_g05_compare_surfaces(rt_buf, tx_buf, pass.rt.width, pass.rt.height,
                                         pass.rt.pitch_bytes, pass.rt.format, 0u, 1,
                                         NVMTL_G05_PAD_SENTINEL_BYTE, &rep));
        CHECK_EQ_U32((uint32_t)rep.exact_matches, pass.rt.width * pass.rt.height);
        free(rt_buf);
        free(tx_buf);
    }

    /* Case B: BGRA8 Scissor clipping preserves outside pixels untouched, exact inside */
    {
        nvmtl_g05_case_spec spec;
        nvmtl_g05_get_suite_case(NVMTL_G05_CASE_SCISSOR_BGRA8, &spec);
        nvmtl_g05_pass_desc pass;
        nvmtl_g05_layer_desc layers[2];
        nvmtl_g05_build_case_pass(&spec, 0x0000000100100000ull, 0x0000000100200000ull,
                                  0xFFFF800000100000ull, NVMTL_GFX11_ATTR_RING_DEFAULT_BYTES,
                                  0x0000000100010000ull, 0x0000000100010200ull, 0x0000000100010300ull,
                                  &pass, layers);

        const size_t rt_sz = (size_t)pass.rt.pitch_bytes * pass.rt.height;
        const size_t tx_sz = (size_t)layers[0].tex.row_pitch_bytes * layers[0].tex.height;
        uint8_t *rt_buf = (uint8_t *)malloc(rt_sz);
        uint8_t *tx_buf = (uint8_t *)malloc(tx_sz);
        CHECK(rt_buf && tx_buf);

        nvmtl_g05_prefill_surface(rt_buf, pass.rt.width, pass.rt.height, pass.rt.pitch_bytes,
                                  NVMTL_G05_CLEAR_SENTINEL_U32, NVMTL_G05_PAD_SENTINEL_BYTE);
        nvmtl_g05_fill_tex_pattern(tx_buf, layers[0].tex.width, layers[0].tex.height,
                                   layers[0].tex.row_pitch_bytes, layers[0].tex.format, spec.tex_pat);

        nvmtl_g05_cpu_tex_view view = { tx_buf, layers[0].tex };
        CHECK_EQ_U32(nvmtl_g05_sw_render_pass(&pass, &view, rt_buf, rt_sz), NVMTL_GFX11_RENDER_OK);

        uint32_t inside_ok = 0u, outside_ok = 0u;
        for (uint32_t y = 0u; y < pass.rt.height; y++) {
            const uint32_t *rrow = (const uint32_t *)(rt_buf + (size_t)y * pass.rt.pitch_bytes);
            const uint32_t *trow = (const uint32_t *)(tx_buf + (size_t)y * layers[0].tex.row_pitch_bytes);
            for (uint32_t x = 0u; x < pass.rt.width; x++) {
                const int in_sc = (x >= spec.scissor.x && x < spec.scissor.x + spec.scissor.width &&
                                   y >= spec.scissor.y && y < spec.scissor.y + spec.scissor.height);
                if (in_sc) {
                    if (rrow[x] == trow[x]) inside_ok++;
                } else {
                    if (rrow[x] == NVMTL_G05_CLEAR_SENTINEL_U32) outside_ok++;
                }
            }
        }
        CHECK_EQ_U32(inside_ok, spec.scissor.width * spec.scissor.height);
        CHECK_EQ_U32(outside_ok, pass.rt.width * pass.rt.height - spec.scissor.width * spec.scissor.height);
        free(rt_buf);
        free(tx_buf);
    }

    /* Case C: 2-Layer Premultiplied Alpha Composite + Linear Scaled Row-Padding OOB Protection */
    {
        nvmtl_g05_case_spec spec;
        nvmtl_g05_get_suite_case(NVMTL_G05_CASE_TWO_LAYER_PREMUL, &spec);
        nvmtl_g05_pass_desc pass;
        nvmtl_g05_layer_desc layers[2];
        nvmtl_g05_build_case_pass(&spec, 0x0000000100100000ull, 0x0000000100200000ull,
                                  0xFFFF800000100000ull, NVMTL_GFX11_ATTR_RING_DEFAULT_BYTES,
                                  0x0000000100010000ull, 0x0000000100010200ull, 0x0000000100010300ull,
                                  &pass, layers);

        const size_t rt_sz = (size_t)pass.rt.pitch_bytes * pass.rt.height;
        const size_t tx_sz = (size_t)layers[1].tex.row_pitch_bytes * layers[1].tex.height;
        uint8_t *rt_buf = (uint8_t *)malloc(rt_sz);
        uint8_t *tx_buf = (uint8_t *)malloc(tx_sz);
        CHECK(rt_buf && tx_buf);

        nvmtl_g05_prefill_surface(rt_buf, pass.rt.width, pass.rt.height, pass.rt.pitch_bytes,
                                  NVMTL_G05_CLEAR_SENTINEL_U32, NVMTL_G05_PAD_SENTINEL_BYTE);
        nvmtl_g05_fill_tex_pattern(tx_buf, layers[1].tex.width, layers[1].tex.height,
                                   layers[1].tex.row_pitch_bytes, layers[1].tex.format, spec.tex_pat);

        nvmtl_g05_cpu_tex_view views[2];
        memset(views, 0, sizeof views);
        views[1].pixels = tx_buf;
        views[1].desc = layers[1].tex;

        CHECK_EQ_U32(nvmtl_g05_sw_render_pass(&pass, views, rt_buf, rt_sz), NVMTL_GFX11_RENDER_OK);

        /* Outside layer 1 [0,0] must equal opaque layer 0 BGRA(64,128,191,255) -> 0xFF4080BF */
        const uint32_t bg_px = nvmtl_g05_pack_px(NVMTL_GFX11_RT_BGRA8_UNORM, 64u, 128u, 191u, 255u);
        CHECK_EQ_U32(((const uint32_t *)rt_buf)[0], bg_px);

        /* Inside layer 1 [32,32] -> texel (0,0) has R=16,G=20,B=32,A=128 over bg (64,128,191,255):
         * premul out = src + dst * (1 - 128/255): R~48, G~84, B~127, A=255 */
        const uint32_t mid_px = ((const uint32_t *)(rt_buf + 32u * pass.rt.pitch_bytes))[32];
        uint8_t got_rgba[4];
        nvmtl_g05_unpack_px(NVMTL_GFX11_RT_BGRA8_UNORM, mid_px, got_rgba);
        CHECK(got_rgba[0] >= 47u && got_rgba[0] <= 49u);
        CHECK(got_rgba[1] >= 83u && got_rgba[1] <= 85u);
        CHECK(got_rgba[2] >= 126u && got_rgba[2] <= 128u);
        CHECK_EQ_U32(got_rgba[3], 255u);

        free(rt_buf);
        free(tx_buf);
    }

    /* Case D: Linear-scaled 50x50 -> 100x100 with 112B/row padding sentinel check + mismatch detector */
    {
        nvmtl_g05_case_spec spec;
        nvmtl_g05_get_suite_case(NVMTL_G05_CASE_LINEAR_SCALE_PAD, &spec);
        nvmtl_g05_pass_desc pass;
        nvmtl_g05_layer_desc layers[2];
        nvmtl_g05_build_case_pass(&spec, 0x0000000100100000ull, 0x0000000100200000ull,
                                  0xFFFF800000100000ull, NVMTL_GFX11_ATTR_RING_DEFAULT_BYTES,
                                  0x0000000100010000ull, 0x0000000100010200ull, 0x0000000100010300ull,
                                  &pass, layers);

        const size_t rt_sz = (size_t)pass.rt.pitch_bytes * pass.rt.height;
        const size_t tx_sz = (size_t)layers[0].tex.row_pitch_bytes * layers[0].tex.height;
        uint8_t *rt_buf = (uint8_t *)malloc(rt_sz);
        uint8_t *tx_buf = (uint8_t *)malloc(tx_sz);
        CHECK(rt_buf && tx_buf);

        nvmtl_g05_prefill_surface(rt_buf, pass.rt.width, pass.rt.height, pass.rt.pitch_bytes,
                                  NVMTL_G05_CLEAR_SENTINEL_U32, NVMTL_G05_PAD_SENTINEL_BYTE);
        nvmtl_g05_fill_tex_pattern(tx_buf, layers[0].tex.width, layers[0].tex.height,
                                   layers[0].tex.row_pitch_bytes, layers[0].tex.format, spec.tex_pat);

        nvmtl_g05_cpu_tex_view view = { tx_buf, layers[0].tex };
        CHECK_EQ_U32(nvmtl_g05_sw_render_pass(&pass, &view, rt_buf, rt_sz), NVMTL_GFX11_RENDER_OK);

        nvmtl_g05_compare_report rep;
        CHECK(nvmtl_g05_compare_surfaces(rt_buf, rt_buf, pass.rt.width, pass.rt.height,
                                         pass.rt.pitch_bytes, pass.rt.format, 0u, 1,
                                         NVMTL_G05_PAD_SENTINEL_BYTE, &rep));
        CHECK_EQ_U32((uint32_t)rep.pad_bytes_checked, (512u - 400u) * 100u);
        CHECK_EQ_U32((uint32_t)rep.pad_corruptions, 0u);

        /* Inject 1-byte padding corruption and verify compare catches it */
        rt_buf[5u * pass.rt.pitch_bytes + 404u] = 0x00u;
        CHECK(!nvmtl_g05_compare_surfaces(rt_buf, rt_buf, pass.rt.width, pass.rt.height,
                                          pass.rt.pitch_bytes, pass.rt.format, 0u, 1,
                                          NVMTL_G05_PAD_SENTINEL_BYTE, &rep));
        CHECK_EQ_U32((uint32_t)rep.pad_corruptions, 1u);
        CHECK_EQ_U32(rep.first_pad_y, 5u);
        CHECK_EQ_U32(rep.first_pad_off, 404u);

        free(rt_buf);
        free(tx_buf);
    }
}

int main(void)
{
    test_mesa_pins_and_isa();
    test_descriptors();
    test_scissor_validation_and_emit();
    test_suite_encode_and_validate();
    test_negative_fail_closed();
    test_software_compositor_golden();

    printf("test_native_render_g05: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
