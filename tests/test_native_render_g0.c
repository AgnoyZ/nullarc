/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * test_native_render_g0.c - Offline ASan+UBSan unit test suite for Native Render G0 Prototype.
 *
 * Strictly CPU-only: ZERO IOKit calls, ZERO Vulkan, ZERO GPU submissions, ZERO WindowServer.
 * Pins every GFX11 register offset, bitfield encoding, reference Wave32 NGG-VS/PS metadata,
 * valid render IB construction across formats/blend modes/resolutions, and fail-closed
 * rejection of malformed/illegal inputs and CP packet streams.
 */
#include "nvmtl_pm4_gfx11_render.h"

#define NVMTL_G0_PROBE_TEST_HELPERS_ONLY
#include "../tools/native_render_g0_probe.c"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                                  \
    do {                                                                                  \
        if (cond) {                                                                       \
            g_pass++;                                                                     \
        } else {                                                                          \
            g_fail++;                                                                     \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));             \
        }                                                                                 \
    } while (0)

#define CHECK_EQ(a, b, msg)                                                               \
    do {                                                                                  \
        uint64_t _a = (uint64_t)(a);                                                      \
        uint64_t _b = (uint64_t)(b);                                                      \
        if (_a == _b) {                                                                   \
            g_pass++;                                                                     \
        } else {                                                                          \
            g_fail++;                                                                     \
            fprintf(stderr, "FAIL [%s:%d]: %s (got 0x%llX, expected 0x%llX)\n",           \
                    __FILE__, __LINE__, (msg),                                            \
                    (unsigned long long)_a, (unsigned long long)_b);                      \
        }                                                                                 \
    } while (0)

/* Find the last value written to a specific register address in a validated IB. */
static int find_reg_write(const uint32_t *ib, size_t ndw, uint32_t target_reg, uint32_t *val_out)
{
    int found = 0;
    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t count = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && count == 0x3FFFu) ? 0u : (count + 1u);
        if (pos + 1u + payload > ndw) break;

        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG ||
            op == NVMTL_GFX11_PKT3_SET_SH_REG ||
            op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG ||
            op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX) {
            const uint32_t base = (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) ? NVMTL_GFX11_CONTEXT_REG_BASE
                                : (op == NVMTL_GFX11_PKT3_SET_SH_REG)      ? NVMTL_GFX11_SH_REG_BASE
                                                                           : NVMTL_GFX11_UCONFIG_REG_BASE;
            const uint32_t start_reg = base + ((ib[pos + 1u] & 0xFFFFu) << 2);
            const uint32_t nvals = payload - 1u;
            for (uint32_t i = 0; i < nvals; i++) {
                if (start_reg + i * 4u == target_reg) {
                    if (val_out) *val_out = ib[pos + 2u + i];
                    found = 1;
                }
            }
        }
        pos += 1u + payload;
    }
    return found;
}

/* ---- Test 1: Pin GFX11 register offsets & bitfields against Mesa amdgfxregs.h / sid.h ---------------------------- */
static void test_mesa_gfx11_register_pins(void)
{
    /* Register-space bases (sid.h:18-23) */
    CHECK_EQ(NVMTL_GFX11_SH_REG_BASE,      0x0000B000u, "SI_SH_REG_OFFSET");
    CHECK_EQ(NVMTL_GFX11_CONTEXT_REG_BASE, 0x00028000u, "SI_CONTEXT_REG_OFFSET");
    CHECK_EQ(NVMTL_GFX11_UCONFIG_REG_BASE, 0x00030000u, "CIK_UCONFIG_REG_OFFSET");

    /* PM4 opcodes (sid.h:39-226) */
    CHECK_EQ(NVMTL_GFX11_PKT3_CONTEXT_CONTROL,       0x28u, "PKT3_CONTEXT_CONTROL");
    CHECK_EQ(NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO,       0x2Du, "PKT3_DRAW_INDEX_AUTO");
    CHECK_EQ(NVMTL_GFX11_PKT3_NUM_INSTANCES,         0x2Fu, "PKT3_NUM_INSTANCES");
    CHECK_EQ(NVMTL_GFX11_PKT3_EVENT_WRITE,           0x46u, "PKT3_EVENT_WRITE");
    CHECK_EQ(NVMTL_GFX11_PKT3_RELEASE_MEM,           0x49u, "PKT3_RELEASE_MEM");
    CHECK_EQ(NVMTL_GFX11_PKT3_ACQUIRE_MEM,           0x58u, "PKT3_ACQUIRE_MEM");
    CHECK_EQ(NVMTL_GFX11_PKT3_SET_CONTEXT_REG,       0x69u, "PKT3_SET_CONTEXT_REG");
    CHECK_EQ(NVMTL_GFX11_PKT3_SET_SH_REG,            0x76u, "PKT3_SET_SH_REG");
    CHECK_EQ(NVMTL_GFX11_PKT3_SET_UCONFIG_REG,       0x79u, "PKT3_SET_UCONFIG_REG");
    CHECK_EQ(NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX, 0x7Au, "PKT3_SET_UCONFIG_REG_INDEX");

    /* Critical GFX11 NGG-VS (GS/ES) SH registers (amdgfxregs.h:7824-8208) */
    CHECK_EQ(NVMTL_R_00B320_SPI_SHADER_PGM_LO_ES,   0x00B320u, "R_00B320_SPI_SHADER_PGM_LO_ES");
    CHECK_EQ(NVMTL_R_00B324_SPI_SHADER_PGM_HI_ES,   0x00B324u, "R_00B324_SPI_SHADER_PGM_HI_ES");
    CHECK_EQ(NVMTL_R_00B228_SPI_SHADER_PGM_RSRC1_GS,0x00B228u, "R_00B228_SPI_SHADER_PGM_RSRC1_GS");
    CHECK_EQ(NVMTL_R_00B22C_SPI_SHADER_PGM_RSRC2_GS,0x00B22Cu, "R_00B22C_SPI_SHADER_PGM_RSRC2_GS");
    CHECK_EQ(NVMTL_R_00B21C_SPI_SHADER_PGM_RSRC3_GS,0x00B21Cu, "R_00B21C_SPI_SHADER_PGM_RSRC3_GS");
    CHECK_EQ(NVMTL_R_00B204_SPI_SHADER_PGM_RSRC4_GS,0x00B204u, "R_00B204_SPI_SHADER_PGM_RSRC4_GS");
    CHECK_EQ(NVMTL_R_00B200_SPI_SHADER_PGM_CHKSUM_GS,0x00B200u,"R_00B200_SPI_SHADER_PGM_CHKSUM_GS");
    CHECK_EQ(NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0,0x00B230u,"R_00B230_SPI_SHADER_USER_DATA_GS_0");

    /* Critical GFX11 PS SH registers (amdgfxregs.h:7227-7394) */
    CHECK_EQ(NVMTL_R_00B020_SPI_SHADER_PGM_LO_PS,   0x00B020u, "R_00B020_SPI_SHADER_PGM_LO_PS");
    CHECK_EQ(NVMTL_R_00B024_SPI_SHADER_PGM_HI_PS,   0x00B024u, "R_00B024_SPI_SHADER_PGM_HI_PS");
    CHECK_EQ(NVMTL_R_00B028_SPI_SHADER_PGM_RSRC1_PS,0x00B028u, "R_00B028_SPI_SHADER_PGM_RSRC1_PS");
    CHECK_EQ(NVMTL_R_00B02C_SPI_SHADER_PGM_RSRC2_PS,0x00B02Cu, "R_00B02C_SPI_SHADER_PGM_RSRC2_PS");
    CHECK_EQ(NVMTL_R_00B01C_SPI_SHADER_PGM_RSRC3_PS,0x00B01Cu, "R_00B01C_SPI_SHADER_PGM_RSRC3_PS");
    CHECK_EQ(NVMTL_R_00B004_SPI_SHADER_PGM_RSRC4_PS,0x00B004u, "R_00B004_SPI_SHADER_PGM_RSRC4_PS");
    CHECK_EQ(NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0,0x00B030u,"R_00B030_SPI_SHADER_USER_DATA_PS_0");

    /* GFX11 CB_COLOR0 layout (amdgfxregs.h:15740-16453) */
    CHECK_EQ(NVMTL_R_028C60_CB_COLOR0_BASE,         0x028C60u, "R_028C60_CB_COLOR0_BASE");
    CHECK_EQ(NVMTL_R_028C6C_CB_COLOR0_VIEW,         0x028C6Cu, "R_028C6C_CB_COLOR0_VIEW");
    CHECK_EQ(NVMTL_R_028C70_CB_COLOR0_INFO,         0x028C70u, "R_028C70_CB_COLOR0_INFO");
    CHECK_EQ(NVMTL_R_028C74_CB_COLOR0_ATTRIB,       0x028C74u, "R_028C74_CB_COLOR0_ATTRIB");
    CHECK_EQ(NVMTL_R_028C78_CB_COLOR0_FDCC_CONTROL, 0x028C78u, "R_028C78_CB_COLOR0_FDCC_CONTROL");
    CHECK_EQ(NVMTL_R_028E40_CB_COLOR0_BASE_EXT,     0x028E40u, "R_028E40_CB_COLOR0_BASE_EXT");
    CHECK_EQ(NVMTL_R_028EC0_CB_COLOR0_ATTRIB2,      0x028EC0u, "R_028EC0_CB_COLOR0_ATTRIB2");
    CHECK_EQ(NVMTL_R_028EE0_CB_COLOR0_ATTRIB3,      0x028EE0u, "R_028EE0_CB_COLOR0_ATTRIB3");

    /* GFX11 UCONFIG NGG & VGT registers */
    CHECK_EQ(NVMTL_R_030908_VGT_PRIMITIVE_TYPE,        0x030908u, "R_030908_VGT_PRIMITIVE_TYPE");
    CHECK_EQ(NVMTL_R_03092C_GE_MULTI_PRIM_IB_RESET_EN, 0x03092Cu, "R_03092C_GE_MULTI_PRIM_IB_RESET_EN");
    CHECK_EQ(NVMTL_R_03096C_GE_CNTL,                   0x03096Cu, "R_03096C_GE_CNTL");
    CHECK_EQ(NVMTL_R_030980_GE_PC_ALLOC,               0x030980u, "R_030980_GE_PC_ALLOC");
    CHECK_EQ(NVMTL_R_030998_VGT_GS_OUT_PRIM_TYPE,      0x030998u, "R_030998_VGT_GS_OUT_PRIM_TYPE (>= GFX11)");

    /* Bitfield encodings pinned to Mesa GFX11 shifts */
    const uint32_t cb_info_rgba = NVMTL_S_028C70_FORMAT_GFX11(NVMTL_V_028C70_COLOR_8_8_8_8) |
                                  NVMTL_S_028C70_NUMBER_TYPE(NVMTL_V_028C70_NUMBER_UNORM) |
                                  NVMTL_S_028C70_COMP_SWAP(NVMTL_V_028C70_SWAP_STD) |
                                  NVMTL_S_028C70_BLEND_CLAMP(1u) | NVMTL_S_028C70_SIMPLE_FLOAT(1u);
    CHECK_EQ(cb_info_rgba, 0x0002800Au, "CB_COLOR0_INFO RGBA8_UNORM GFX11 word");

    const uint32_t cb_info_bgra = NVMTL_S_028C70_FORMAT_GFX11(NVMTL_V_028C70_COLOR_8_8_8_8) |
                                  NVMTL_S_028C70_NUMBER_TYPE(NVMTL_V_028C70_NUMBER_UNORM) |
                                  NVMTL_S_028C70_COMP_SWAP(NVMTL_V_028C70_SWAP_ALT) |
                                  NVMTL_S_028C70_BLEND_CLAMP(1u) | NVMTL_S_028C70_SIMPLE_FLOAT(1u);
    CHECK_EQ(cb_info_bgra, 0x0002880Au, "CB_COLOR0_INFO BGRA8_UNORM GFX11 word");

    const uint32_t vgt_stages = NVMTL_S_028B54_ES_EN(NVMTL_V_028B54_ES_STAGE_REAL) |
                                NVMTL_S_028B54_PRIMGEN_EN(1u) |
                                NVMTL_S_028B54_MAX_PRIMGRP_IN_WAVE(2u) |
                                NVMTL_S_028B54_GS_W32_EN(1u) |
                                NVMTL_S_028B54_PRIMGEN_PASSTHRU_EN(1u) |
                                NVMTL_S_028B54_PRIMGEN_PASSTHRU_NO_MSG(1u);
    CHECK_EQ(vgt_stages, 0x06412010u, "VGT_SHADER_STAGES_EN GFX11 Wave32 NGG passthrough");

    const uint32_t ge_cntl = NVMTL_S_03096C_PRIMS_PER_SUBGRP(128u) |
                             NVMTL_S_03096C_VERTS_PER_SUBGRP(128u) |
                             NVMTL_S_03096C_PRIM_GRP_SIZE_GFX11(252u);
    CHECK_EQ(ge_cntl, 0x1F810080u, "GE_CNTL GFX11 128/128/252");
}

/* ---- Test 2: Reference Wave32 NGG-VS + PS ISA & RSRC metadata sanity --------------------------------------------- */
static void test_reference_shaders_metadata(void)
{
    nvmtl_gfx11_ref_shader vs, ps;
    nvmtl_gfx11_get_ref_fullscreen_ngg_vs(&vs);
    nvmtl_gfx11_get_ref_solid_ps(&ps);

    CHECK(vs.dwords != NULL && vs.ndw == 34u, "ref NGG-VS ISA has 34 dwords");
    CHECK_EQ(vs.exec_bytes, 116u, "ref NGG-VS exec_bytes == 116");
    CHECK_EQ(vs.dwords[28], NVMTL_GFX11_S_ENDPGM, "ref NGG-VS ends executable code with s_endpgm");
    for (uint32_t i = 29; i < 34; i++)
        CHECK_EQ(vs.dwords[i], NVMTL_GFX11_S_CODE_END, "ref NGG-VS trailing s_code_end pad");
    CHECK_EQ(vs.rsrc1, 0x082C0001u, "ref NGG-VS RSRC1_GS");
    CHECK_EQ(vs.rsrc2, 0x00000000u, "ref NGG-VS RSRC2_GS");
    CHECK_EQ(vs.rsrc3, 0x003FFFFDu, "ref NGG-VS RSRC3_GS (CU1 masked for late_alloc)");
    CHECK_EQ(vs.rsrc4, 0x01BF0001u, "ref NGG-VS RSRC4_GS (late_alloc=63, inst_pref=3)");

    CHECK(ps.dwords != NULL && ps.ndw == 12u, "ref PS ISA has 12 dwords");
    CHECK_EQ(ps.exec_bytes, 28u, "ref PS exec_bytes == 28");
    CHECK_EQ(ps.dwords[6], NVMTL_GFX11_S_ENDPGM, "ref PS ends executable code with s_endpgm");
    for (uint32_t i = 7; i < 12; i++)
        CHECK_EQ(ps.dwords[i], NVMTL_GFX11_S_CODE_END, "ref PS trailing s_code_end pad");
    CHECK_EQ(ps.rsrc1, 0x002C0001u, "ref PS RSRC1_PS");
    CHECK_EQ(ps.rsrc2, 0x00000008u, "ref PS RSRC2_PS (4 user SGPRs)");
    CHECK_EQ(ps.rsrc3, 0x007F003Fu, "ref PS RSRC3_PS (6 CU/SA Phoenix, LDS_GROUP_SIZE=1)");
    CHECK_EQ(ps.rsrc4, 0x00020000u, "ref PS RSRC4_PS (inst_pref=2)");
    CHECK_EQ(ps.spi_ps_input_ena, 0x2u, "ref PS spi_ps_input_ena non-zero (PERSP_CENTER)");
    CHECK_EQ(ps.spi_shader_col_format, NVMTL_V_028714_SPI_SHADER_FP16_ABGR, "ref PS FP16_ABGR export");
}

/* ---- Test 3: Valid IB builds across formats, blend modes, and resolutions ---------------------------------------- */
static void test_valid_render_ib_matrix(void)
{
    const struct {
        uint32_t w;
        uint32_t h;
        uint32_t pitch;
        nvmtl_gfx11_rt_format fmt;
        nvmtl_gfx11_blend_mode blend;
        uint64_t rt_va;
        uint32_t expect_cb_info;
        uint32_t expect_blend0;
    } cases[] = {
        { 64u,   64u,   256u,   NVMTL_GFX11_RT_RGBA8_UNORM, NVMTL_GFX11_BLEND_OPAQUE,         0x0000000100100000ull, 0x0002800Au, 0x00000000u },
        { 256u,  256u,  1024u,  NVMTL_GFX11_RT_BGRA8_UNORM, NVMTL_GFX11_BLEND_OPAQUE,         0x0000000100200000ull, 0x0002880Au, 0x00000000u },
        { 256u,  256u,  1280u,  NVMTL_GFX11_RT_BGRA8_UNORM, NVMTL_GFX11_BLEND_PREMUL_SRCOVER, 0x0000000200400000ull, 0x0002880Au, 0x65010501u },
        { 1920u, 1080u, 7680u,  NVMTL_GFX11_RT_BGRA8_UNORM, NVMTL_GFX11_BLEND_SRC_ALPHA_OVER, 0x0000000300000000ull, 0x0002880Au, 0x65010504u },
        { 2560u, 1600u, 10240u, NVMTL_GFX11_RT_RGBA8_UNORM, NVMTL_GFX11_BLEND_PREMUL_SRCOVER, 0xFFFF800010000000ull, 0x0002800Au, 0x65010501u },
    };

    const float color[4] = { 0.1f, 0.4f, 0.8f, 0.9f };
    const uint64_t vs_va = 0x0000000100010000ull;
    const uint64_t ps_va = 0x0000000100010100ull;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        nvmtl_gfx11_rt_desc rt = {
            .gpu_va = cases[i].rt_va,
            .width = cases[i].w,
            .height = cases[i].h,
            .pitch_bytes = cases[i].pitch,
            .format = cases[i].fmt,
        };
        nvmtl_gfx11_render_draw_desc draw;
        CHECK_EQ(nvmtl_gfx11_init_solid_fullscreen_draw(&draw, &rt, cases[i].blend, vs_va, ps_va, color),
                 NVMTL_GFX11_RENDER_OK, "init solid fullscreen draw succeeds");

        uint32_t storage[512];
        nvmtl_gfx11_ib ib;
        nvmtl_gfx11_ib_init(&ib, storage, 512u);
        CHECK_EQ(nvmtl_gfx11_encode_render_ib(&ib, &draw), NVMTL_GFX11_RENDER_OK, "encode render IB succeeds");
        CHECK(ib.ndw > 100u && ib.ndw < 512u, "encoded IB dword count within bounds");

        nvmtl_gfx11_validate_info vi;
        CHECK_EQ(nvmtl_pm4_gfx11_render_validate_ib(ib.buf, ib.ndw, &vi),
                 NVMTL_GFX11_RENDER_OK, "CP-walk validator accepts encoded IB");
        CHECK_EQ(vi.saw_context_control, 1, "validator saw CONTEXT_CONTROL");
        CHECK_EQ(vi.saw_cb0, 1, "validator saw CB0");
        CHECK_EQ(vi.saw_ngg_gs, 1, "validator saw NGG-GS");
        CHECK_EQ(vi.saw_ps, 1, "validator saw PS");
        CHECK_EQ(vi.saw_draw, 1, "validator saw DRAW");
        CHECK_EQ(vi.saw_cb_flush, 1, "validator saw CB flush");
        CHECK_EQ(vi.draw_count, 1u, "validator draw_count == 1");

        /* Spot-check programmed registers in the emitted stream */
        uint32_t v = 0u;
        CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_R_028C70_CB_COLOR0_INFO, &v), "found CB_COLOR0_INFO");
        CHECK_EQ(v, cases[i].expect_cb_info, "CB_COLOR0_INFO matches format");

        CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_R_028780_CB_BLEND0_CONTROL, &v), "found CB_BLEND0_CONTROL");
        CHECK_EQ(v, cases[i].expect_blend0, "CB_BLEND0_CONTROL matches blend preset");

        CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_R_028C60_CB_COLOR0_BASE, &v), "found CB_COLOR0_BASE");
        CHECK_EQ(v, (uint32_t)((cases[i].rt_va >> 8) & 0xFFFFFFFFull), "CB_COLOR0_BASE low bits");

        CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_R_028E40_CB_COLOR0_BASE_EXT, &v), "found CB_COLOR0_BASE_EXT");
        CHECK_EQ(v, (uint32_t)((cases[i].rt_va >> 40) & 0xFFull), "CB_COLOR0_BASE_EXT high bits");

        const uint32_t expect_attr2 = NVMTL_S_028EC0_MIP0_HEIGHT(cases[i].h - 1u) |
                                      NVMTL_S_028EC0_MIP0_WIDTH((cases[i].pitch / 4u) - 1u);
        CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_R_028EC0_CB_COLOR0_ATTRIB2, &v), "found CB_COLOR0_ATTRIB2");
        CHECK_EQ(v, expect_attr2, "CB_COLOR0_ATTRIB2 carries custom linear pitch in MIP0_WIDTH");

        CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_R_028B54_VGT_SHADER_STAGES_EN, &v), "found VGT_SHADER_STAGES_EN");
        CHECK_EQ(v, 0x06412010u, "VGT_SHADER_STAGES_EN enables GFX11 Wave32 NGG passthrough");
    }
}

/* ---- Test 4: Fail-closed encoder parameter validation ------------------------------------------------------------ */
static void test_encoder_fail_closed(void)
{
    const float rgba[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
    const uint64_t ok_va = 0x0000000100100000ull;
    const uint64_t vs_va = 0x0000000100010000ull;
    const uint64_t ps_va = 0x0000000100010100ull;
    nvmtl_gfx11_render_draw_desc draw;

    /* 1. Zero RT VA */
    nvmtl_gfx11_rt_desc bad = { 0ull, 256u, 256u, 1024u, NVMTL_GFX11_RT_BGRA8_UNORM };
    CHECK_EQ(nvmtl_gfx11_init_solid_fullscreen_draw(&draw, &bad, NVMTL_GFX11_BLEND_OPAQUE, vs_va, ps_va, rgba),
             NVMTL_GFX11_RENDER_ERR_RT_VA, "reject zero RT VA");

    /* 2. Misaligned RT VA (< 256B) */
    bad.gpu_va = ok_va + 128u;
    CHECK_EQ(nvmtl_gfx11_init_solid_fullscreen_draw(&draw, &bad, NVMTL_GFX11_BLEND_OPAQUE, vs_va, ps_va, rgba),
             NVMTL_GFX11_RENDER_ERR_RT_VA, "reject 128B misaligned RT VA");

    /* 3. Non-canonical 48-bit VA */
    bad.gpu_va = 0x1234000100100000ull;
    CHECK_EQ(nvmtl_gfx11_init_solid_fullscreen_draw(&draw, &bad, NVMTL_GFX11_BLEND_OPAQUE, vs_va, ps_va, rgba),
             NVMTL_GFX11_RENDER_ERR_RT_VA, "reject non-canonical RT VA");

    /* 4. Zero / oversized dimensions */
    bad = (nvmtl_gfx11_rt_desc){ ok_va, 0u, 256u, 1024u, NVMTL_GFX11_RT_BGRA8_UNORM };
    CHECK_EQ(nvmtl_gfx11_init_solid_fullscreen_draw(&draw, &bad, NVMTL_GFX11_BLEND_OPAQUE, vs_va, ps_va, rgba),
             NVMTL_GFX11_RENDER_ERR_RT_DIM, "reject width == 0");

    bad = (nvmtl_gfx11_rt_desc){ ok_va, 256u, 16385u, 1024u, NVMTL_GFX11_RT_BGRA8_UNORM };
    CHECK_EQ(nvmtl_gfx11_init_solid_fullscreen_draw(&draw, &bad, NVMTL_GFX11_BLEND_OPAQUE, vs_va, ps_va, rgba),
             NVMTL_GFX11_RENDER_ERR_RT_DIM, "reject height > 16384");

    /* 5. Invalid pitch (too small or unaligned) */
    bad = (nvmtl_gfx11_rt_desc){ ok_va, 256u, 256u, 512u, NVMTL_GFX11_RT_BGRA8_UNORM };
    CHECK_EQ(nvmtl_gfx11_init_solid_fullscreen_draw(&draw, &bad, NVMTL_GFX11_BLEND_OPAQUE, vs_va, ps_va, rgba),
             NVMTL_GFX11_RENDER_ERR_RT_PITCH, "reject pitch < width*4");

    bad = (nvmtl_gfx11_rt_desc){ ok_va, 256u, 256u, 1028u, NVMTL_GFX11_RT_BGRA8_UNORM };
    CHECK_EQ(nvmtl_gfx11_init_solid_fullscreen_draw(&draw, &bad, NVMTL_GFX11_BLEND_OPAQUE, vs_va, ps_va, rgba),
             NVMTL_GFX11_RENDER_ERR_RT_PITCH, "reject pitch not multiple of 256B");

    /* 6. Unsupported format & blend mode */
    bad = (nvmtl_gfx11_rt_desc){ ok_va, 256u, 256u, 1024u, (nvmtl_gfx11_rt_format)99 };
    CHECK_EQ(nvmtl_gfx11_init_solid_fullscreen_draw(&draw, &bad, NVMTL_GFX11_BLEND_OPAQUE, vs_va, ps_va, rgba),
             NVMTL_GFX11_RENDER_ERR_RT_FORMAT, "reject unsupported RT format");

    bad.format = NVMTL_GFX11_RT_RGBA8_UNORM;
    CHECK_EQ(nvmtl_gfx11_init_solid_fullscreen_draw(&draw, &bad, (nvmtl_gfx11_blend_mode)7, vs_va, ps_va, rgba),
             NVMTL_GFX11_RENDER_ERR_BLEND_MODE, "reject unsupported blend mode");

    /* 7. Misaligned shader ISA VA */
    CHECK_EQ(nvmtl_gfx11_init_solid_fullscreen_draw(&draw, &bad, NVMTL_GFX11_BLEND_OPAQUE, vs_va + 4u, ps_va, rgba),
             NVMTL_GFX11_RENDER_ERR_SHADER_VA, "reject misaligned VS ISA VA");
    CHECK_EQ(nvmtl_gfx11_init_solid_fullscreen_draw(&draw, &bad, NVMTL_GFX11_BLEND_OPAQUE, vs_va, 0ull, rgba),
             NVMTL_GFX11_RENDER_ERR_SHADER_VA, "reject zero PS ISA VA");

    /* 8. Buffer overflow restores ndw atomically */
    CHECK_EQ(nvmtl_gfx11_init_solid_fullscreen_draw(&draw, &bad, NVMTL_GFX11_BLEND_OPAQUE, vs_va, ps_va, rgba),
             NVMTL_GFX11_RENDER_OK, "valid draw setup");
    uint32_t tiny[32];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, tiny, 32u);
    CHECK_EQ(nvmtl_gfx11_encode_render_ib(&ib, &draw), NVMTL_GFX11_RENDER_ERR_OVERFLOW, "reject too-small IB buffer");
    CHECK_EQ(ib.ndw, 0u, "overflow rolls back ib->ndw");
}

/* ---- Test 5: Fail-closed CP packet-walk validator tests ---------------------------------------------------------- */
static void test_validator_fail_closed(void)
{
    const float rgba[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
    nvmtl_gfx11_rt_desc rt = { 0x0000000100100000ull, 256u, 256u, 1024u, NVMTL_GFX11_RT_BGRA8_UNORM };
    nvmtl_gfx11_render_draw_desc draw;
    CHECK_EQ(nvmtl_gfx11_init_solid_fullscreen_draw(&draw, &rt, NVMTL_GFX11_BLEND_OPAQUE,
                                                    0x0000000100010000ull, 0x0000000100010100ull, rgba),
             NVMTL_GFX11_RENDER_OK, "baseline draw init");

    uint32_t base_ib[512];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, base_ib, 512u);
    CHECK_EQ(nvmtl_gfx11_encode_render_ib(&ib, &draw), NVMTL_GFX11_RENDER_OK, "baseline IB encode");
    const size_t full_ndw = ib.ndw;

    nvmtl_gfx11_validate_info vi;

    /* 1. Empty / NULL IB */
    CHECK_EQ(nvmtl_pm4_gfx11_render_validate_ib(NULL, 10u, &vi), NVMTL_GFX11_RENDER_ERR_VALIDATE, "reject NULL IB");
    CHECK_EQ(nvmtl_pm4_gfx11_render_validate_ib(base_ib, 0u, &vi), NVMTL_GFX11_RENDER_ERR_VALIDATE, "reject empty IB");

    /* 2. Truncated IB (missing last dword & missing entire flush) */
    CHECK_EQ(nvmtl_pm4_gfx11_render_validate_ib(base_ib, full_ndw - 1u, &vi),
             NVMTL_GFX11_RENDER_ERR_VALIDATE, "reject IB truncated by 1 dword");
    CHECK_EQ(nvmtl_pm4_gfx11_render_validate_ib(base_ib, full_ndw - 18u, &vi),
             NVMTL_GFX11_RENDER_ERR_VALIDATE, "reject IB missing post-draw CB flush");

    /* 3. Corrupted packet header (Type-2 / bad type) */
    uint32_t mut[512];
    memcpy(mut, base_ib, full_ndw * sizeof(uint32_t));
    mut[0] = 0x80000000u; /* Type-2 packet */
    CHECK_EQ(nvmtl_pm4_gfx11_render_validate_ib(mut, full_ndw, &vi),
             NVMTL_GFX11_RENDER_ERR_VALIDATE, "reject non-Type3 packet header");

    /* 4. MEC compute shader_type bit set on IP_GFX render IB */
    memcpy(mut, base_ib, full_ndw * sizeof(uint32_t));
    mut[0] |= NVMTL_GFX11_PKT3_SHADER_TYPE_COMPUTE;
    CHECK_EQ(nvmtl_pm4_gfx11_render_validate_ib(mut, full_ndw, &vi),
             NVMTL_GFX11_RENDER_ERR_VALIDATE, "reject SHADER_TYPE=compute bit on IP_GFX IB");

    /* 5. MEC-only opcode injection (PKT3_DISPATCH_DIRECT appended) */
    memcpy(mut, base_ib, full_ndw * sizeof(uint32_t));
    mut[full_ndw + 0u] = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_DISPATCH_DIRECT, 4u);
    mut[full_ndw + 1u] = 1u;
    mut[full_ndw + 2u] = 1u;
    mut[full_ndw + 3u] = 1u;
    mut[full_ndw + 4u] = 0x8001u;
    CHECK_EQ(nvmtl_pm4_gfx11_render_validate_ib(mut, full_ndw + 5u, &vi),
             NVMTL_GFX11_RENDER_ERR_VALIDATE, "reject MEC DISPATCH_DIRECT opcode injection");

    /* 6. Legacy HW VS SH register injection (0xB120 forbidden on GFX11) */
    memcpy(mut, base_ib, full_ndw * sizeof(uint32_t));
    mut[full_ndw + 0u] = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_SH_REG, 2u);
    mut[full_ndw + 1u] = NVMTL_GFX11_SH_IDX(NVMTL_R_00B120_SPI_SHADER_PGM_LO_VS_FORBIDDEN);
    mut[full_ndw + 2u] = 0x1000u;
    CHECK_EQ(nvmtl_pm4_gfx11_render_validate_ib(mut, full_ndw + 3u, &vi),
             NVMTL_GFX11_RENDER_ERR_VALIDATE, "reject forbidden legacy HW VS SH register on GFX11");

    /* 7. PKT3_CLEAR_STATE rejected on GFX11 */
    memcpy(mut, base_ib, full_ndw * sizeof(uint32_t));
    mut[full_ndw + 0u] = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_CLEAR_STATE, 1u);
    mut[full_ndw + 1u] = 0u;
    CHECK_EQ(nvmtl_pm4_gfx11_render_validate_ib(mut, full_ndw + 2u, &vi),
             NVMTL_GFX11_RENDER_ERR_VALIDATE, "reject PKT3_CLEAR_STATE on GFX11");

    /* 8. Missing NGG-VS (skip nvmtl_gfx11_emit_ngg_vs) rejected at draw */
    nvmtl_gfx11_ib partial;
    nvmtl_gfx11_ib_init(&partial, mut, 512u);
    CHECK_EQ(nvmtl_gfx11_emit_preamble(&partial), NVMTL_GFX11_RENDER_OK, "partial preamble");
    CHECK_EQ(nvmtl_gfx11_emit_viewport_scissor(&partial, 256u, 256u), NVMTL_GFX11_RENDER_OK, "partial vp");
    CHECK_EQ(nvmtl_gfx11_emit_cb0(&partial, &rt, NVMTL_GFX11_BLEND_OPAQUE, draw.spi_shader_col_format),
             NVMTL_GFX11_RENDER_OK, "partial cb0");
    CHECK_EQ(nvmtl_gfx11_emit_ps(&partial, &draw.ps, draw.spi_ps_input_ena,
                                 draw.spi_ps_input_addr, draw.spi_shader_col_format),
             NVMTL_GFX11_RENDER_OK, "partial ps");
    CHECK_EQ(nvmtl_gfx11_emit_draw_auto(&partial, draw.prim_type, 3u, 1u), NVMTL_GFX11_RENDER_OK, "partial draw");
    CHECK_EQ(nvmtl_gfx11_emit_cb_flush(&partial), NVMTL_GFX11_RENDER_OK, "partial flush");
    CHECK_EQ(nvmtl_pm4_gfx11_render_validate_ib(partial.buf, partial.ndw, &vi),
             NVMTL_GFX11_RENDER_ERR_VALIDATE, "reject IB missing NGG-VS before draw");

    /* 9. Missing PS rejected at draw */
    nvmtl_gfx11_ib_init(&partial, mut, 512u);
    CHECK_EQ(nvmtl_gfx11_emit_preamble(&partial), NVMTL_GFX11_RENDER_OK, "no-ps preamble");
    CHECK_EQ(nvmtl_gfx11_emit_cb0(&partial, &rt, NVMTL_GFX11_BLEND_OPAQUE, draw.spi_shader_col_format),
             NVMTL_GFX11_RENDER_OK, "no-ps cb0");
    CHECK_EQ(nvmtl_gfx11_emit_ngg_vs(&partial, &draw.ngg_vs), NVMTL_GFX11_RENDER_OK, "no-ps ngg-vs");
    CHECK_EQ(nvmtl_gfx11_emit_draw_auto(&partial, draw.prim_type, 3u, 1u), NVMTL_GFX11_RENDER_OK, "no-ps draw");
    CHECK_EQ(nvmtl_gfx11_emit_cb_flush(&partial), NVMTL_GFX11_RENDER_OK, "no-ps flush");
    CHECK_EQ(nvmtl_pm4_gfx11_render_validate_ib(partial.buf, partial.ndw, &vi),
             NVMTL_GFX11_RENDER_ERR_VALIDATE, "reject IB missing PS before draw");

    /* 10. Missing draw rejected even with preamble + state + flush */
    nvmtl_gfx11_ib_init(&partial, mut, 512u);
    CHECK_EQ(nvmtl_gfx11_emit_preamble(&partial), NVMTL_GFX11_RENDER_OK, "no-draw preamble");
    CHECK_EQ(nvmtl_gfx11_emit_cb0(&partial, &rt, NVMTL_GFX11_BLEND_OPAQUE, draw.spi_shader_col_format),
             NVMTL_GFX11_RENDER_OK, "no-draw cb0");
    CHECK_EQ(nvmtl_gfx11_emit_ngg_vs(&partial, &draw.ngg_vs), NVMTL_GFX11_RENDER_OK, "no-draw ngg-vs");
    CHECK_EQ(nvmtl_gfx11_emit_ps(&partial, &draw.ps, draw.spi_ps_input_ena,
                                 draw.spi_ps_input_addr, draw.spi_shader_col_format),
             NVMTL_GFX11_RENDER_OK, "no-draw ps");
    CHECK_EQ(nvmtl_gfx11_emit_cb_flush(&partial), NVMTL_GFX11_RENDER_OK, "no-draw flush");
    CHECK_EQ(nvmtl_pm4_gfx11_render_validate_ib(partial.buf, partial.ndw, &vi),
             NVMTL_GFX11_RENDER_ERR_VALIDATE, "reject IB with no DRAW_INDEX_AUTO");
}

/* ---- Test 6: G0B pixel packing/unpacking, blend math, pitch padding, and mismatch detection --------------------- */
static void test_g0b_pixel_packing_and_blend_math(void)
{
    /* 1. Exact UNORM8 quantization & clamping */
    CHECK_EQ(nvmtl_g0_unorm8(-0.5f), 0u, "unorm8 clamps negative to 0");
    CHECK_EQ(nvmtl_g0_unorm8(0.0f), 0u, "unorm8 0.0 -> 0");
    CHECK_EQ(nvmtl_g0_unorm8(0.25f), 64u, "unorm8 0.25 -> 64 (round half up 63.75)");
    CHECK_EQ(nvmtl_g0_unorm8(0.50f), 128u, "unorm8 0.50 -> 128 (round half up 127.5)");
    CHECK_EQ(nvmtl_g0_unorm8(0.75f), 191u, "unorm8 0.75 -> 191 (191.25)");
    CHECK_EQ(nvmtl_g0_unorm8(1.00f), 255u, "unorm8 1.00 -> 255");
    CHECK_EQ(nvmtl_g0_unorm8(1.75f), 255u, "unorm8 clamps >1 to 255");

    /* 2. BGRA8_UNORM vs RGBA8_UNORM channel packing & round-trip unpacking */
    const uint32_t rgba_px = nvmtl_g0_pack_pixel(NVMTL_GFX11_RT_RGBA8_UNORM, 0x11u, 0x22u, 0x33u, 0x44u);
    const uint32_t bgra_px = nvmtl_g0_pack_pixel(NVMTL_GFX11_RT_BGRA8_UNORM, 0x11u, 0x22u, 0x33u, 0x44u);
    CHECK_EQ(rgba_px, 0x44332211u, "RGBA8_UNORM little-endian pack [R,G,B,A]");
    CHECK_EQ(bgra_px, 0x44112233u, "BGRA8_UNORM little-endian pack [B,G,R,A]");

    uint8_t ch[4] = { 0, 0, 0, 0 };
    nvmtl_g0_unpack_pixel(NVMTL_GFX11_RT_RGBA8_UNORM, rgba_px, ch);
    CHECK_EQ(ch[0], 0x11u, "RGBA8 unpack R");
    CHECK_EQ(ch[1], 0x22u, "RGBA8 unpack G");
    CHECK_EQ(ch[2], 0x33u, "RGBA8 unpack B");
    CHECK_EQ(ch[3], 0x44u, "RGBA8 unpack A");

    nvmtl_g0_unpack_pixel(NVMTL_GFX11_RT_BGRA8_UNORM, bgra_px, ch);
    CHECK_EQ(ch[0], 0x11u, "BGRA8 unpack R");
    CHECK_EQ(ch[1], 0x22u, "BGRA8 unpack G");
    CHECK_EQ(ch[2], 0x33u, "BGRA8 unpack B");
    CHECK_EQ(ch[3], 0x44u, "BGRA8 unpack A");

    /* 3. Opaque expectation ignores background */
    const float bg[4] = { 0.25f, 0.50f, 0.75f, 1.00f }; /* quantized dst: (64, 128, 191, 255) */
    const float fg_opaque[4] = { 0.25f, 0.50f, 0.75f, 1.00f };
    uint8_t exp_rgba[4] = { 0 };
    uint32_t exp_px = nvmtl_g0_expected_pixel(NVMTL_GFX11_RT_BGRA8_UNORM, NVMTL_GFX11_BLEND_OPAQUE,
                                              bg, fg_opaque, exp_rgba);
    CHECK_EQ(exp_rgba[0], 64u,  "opaque R=64");
    CHECK_EQ(exp_rgba[1], 128u, "opaque G=128");
    CHECK_EQ(exp_rgba[2], 191u, "opaque B=191");
    CHECK_EQ(exp_rgba[3], 255u, "opaque A=255");
    CHECK_EQ(exp_px, 0xFF4080BFu, "opaque BGRA8 packed word");

    exp_px = nvmtl_g0_expected_pixel(NVMTL_GFX11_RT_RGBA8_UNORM, NVMTL_GFX11_BLEND_OPAQUE,
                                     bg, fg_opaque, exp_rgba);
    CHECK_EQ(exp_px, 0xFFBF8040u, "opaque RGBA8 packed word");

    /* 4. Premultiplied source-over over non-zero background:
     *    src = (0.40, 0.20, 0.10, 0.50), dst_unorm = (64/255, 128/255, 191/255, 1.0)
     *    out = src + dst * (1 - 0.5):
     *      R: (0.40 + (64/255)*0.5) * 255 = 102 + 32 = 134
     *      G: (0.20 + (128/255)*0.5) * 255 = 51 + 64 = 115
     *      B: (0.10 + (191/255)*0.5) * 255 = 25.5 + 95.5 = 121
     *      A: (0.50 + 1.0*0.5) * 255 = 255 */
    const float fg_premul[4] = { 0.40f, 0.20f, 0.10f, 0.50f };
    exp_px = nvmtl_g0_expected_pixel(NVMTL_GFX11_RT_BGRA8_UNORM, NVMTL_GFX11_BLEND_PREMUL_SRCOVER,
                                     bg, fg_premul, exp_rgba);
    CHECK_EQ(exp_rgba[0], 134u, "premul R=134");
    CHECK_EQ(exp_rgba[1], 115u, "premul G=115");
    CHECK_EQ(exp_rgba[2], 121u, "premul B=121");
    CHECK_EQ(exp_rgba[3], 255u, "premul A=255");
    CHECK_EQ(exp_px, nvmtl_g0_pack_pixel(NVMTL_GFX11_RT_BGRA8_UNORM, 134u, 115u, 121u, 255u),
             "premul BGRA8 packed word");

    /* 5. Straight-alpha source-over over non-zero background:
     *    src = (0.80, 0.40, 0.20, 0.50), dst_unorm = (64/255, 128/255, 191/255, 1.0)
     *    out_rgb = src_rgb * 0.5 + dst_rgb * 0.5 -> identical to premul above: (134, 115, 121, 255) */
    const float fg_srcalpha[4] = { 0.80f, 0.40f, 0.20f, 0.50f };
    uint8_t exp_sa[4] = { 0 };
    const uint32_t exp_sa_px = nvmtl_g0_expected_pixel(NVMTL_GFX11_RT_BGRA8_UNORM,
                                                       NVMTL_GFX11_BLEND_SRC_ALPHA_OVER,
                                                       bg, fg_srcalpha, exp_sa);
    CHECK_EQ(exp_sa[0], 134u, "srcalpha R=134");
    CHECK_EQ(exp_sa[1], 115u, "srcalpha G=115");
    CHECK_EQ(exp_sa[2], 121u, "srcalpha B=121");
    CHECK_EQ(exp_sa[3], 255u, "srcalpha A=255");
    CHECK_EQ(exp_sa_px, exp_px, "srcalpha(2*rgb, 0.5) matches premul(rgb, 0.5)");

    /* Partial alpha dst check: dst_a = 0.5 -> quantized 128/255 = 0.5019608..., src_a = 0.5
     * -> out_a = 0.5 + (128/255)*0.5 = 0.7509804 -> *255 = 191.5 (exact in IEEE float: 191.5f
     *    becomes 191.49999... when float 128.0f/255.0f rounds down slightly -> floor(191.99999) = 191).
     * Verify exact double/float quantization: 0.5 + 0.5 * (128.0f/255.0f) = 0.750980377... * 255 = 191.499996 -> 191.
     * And test dst_a = 0.6 (153/255 = 0.6 exact) -> 0.5 + 0.6*0.5 = 0.8 -> 204 exact! */
    const float bg_a60[4] = { 0.0f, 0.0f, 0.0f, 0.60f };
    (void)nvmtl_g0_expected_pixel(NVMTL_GFX11_RT_RGBA8_UNORM, NVMTL_GFX11_BLEND_SRC_ALPHA_OVER,
                                  bg_a60, fg_srcalpha, exp_sa);
    CHECK_EQ(exp_sa[3], 204u, "srcalpha alpha channel combines src_a + dst_a*(1-src_a) (0.5 + 0.6*0.5 = 0.8 -> 204)");
}

static void test_g0b_readback_verifier_and_padding(void)
{
    /* Use non-256B-multiple width (30px = 120B active, 256B pitch -> 136B row padding per row). */
    const uint32_t w = 30u;
    const uint32_t h = 12u;
    const uint32_t pitch = 256u;
    uint8_t *surf = (uint8_t *)calloc(h, pitch);
    CHECK(surf != NULL, "allocate test surface");
    if (!surf) return;

    const uint32_t want = nvmtl_g0_pack_pixel(NVMTL_GFX11_RT_BGRA8_UNORM, 64u, 128u, 191u, 255u);
    nvmtl_g0_prefill_surface(surf, w, h, pitch, want, NVMTL_G0_PAD_SENTINEL_BYTE);

    /* 1. Clean exact match + clean padding passes with tol=0 */
    nvmtl_g0_readback_report rep;
    CHECK_EQ(nvmtl_g0_verify_surface(surf, w, h, pitch, NVMTL_GFX11_RT_BGRA8_UNORM,
                                     want, 0u, 1, NVMTL_G0_PAD_SENTINEL_BYTE, &rep),
             1, "clean surface passes exact verification");
    CHECK_EQ(rep.total_pixels, (uint64_t)w * (uint64_t)h, "total_pixels == w*h");
    CHECK_EQ(rep.exact_matches, (uint64_t)w * (uint64_t)h, "exact_matches == w*h");
    CHECK_EQ(rep.within_tol_matches, (uint64_t)w * (uint64_t)h, "within_tol_matches == w*h");
    CHECK_EQ(rep.mismatches, 0u, "0 mismatches on clean surface");
    CHECK_EQ(rep.max_channel_delta, 0u, "max_channel_delta == 0");
    CHECK_EQ(rep.pad_bytes_checked, (uint64_t)h * (uint64_t)(pitch - w * 4u), "checked all row padding bytes");
    CHECK_EQ(rep.pad_corruptions, 0u, "0 padding corruptions");

    /* 2. Single pixel off by 1 LSB: passes at tol=1, fails at tol=0 with exact (x, y) */
    const uint32_t off1 = nvmtl_g0_pack_pixel(NVMTL_GFX11_RT_BGRA8_UNORM, 65u, 128u, 191u, 255u);
    ((uint32_t *)(surf + 5u * pitch))[17u] = off1;

    CHECK_EQ(nvmtl_g0_verify_surface(surf, w, h, pitch, NVMTL_GFX11_RT_BGRA8_UNORM,
                                     want, 1u, 1, NVMTL_G0_PAD_SENTINEL_BYTE, &rep),
             1, "+1 LSB pixel passes with tol=1");
    CHECK_EQ(rep.exact_matches, (uint64_t)w * (uint64_t)h - 1u, "exact_matches decremented by 1");
    CHECK_EQ(rep.within_tol_matches, (uint64_t)w * (uint64_t)h, "within_tol_matches still full");
    CHECK_EQ(rep.max_channel_delta, 1u, "max_channel_delta reports 1");

    CHECK_EQ(nvmtl_g0_verify_surface(surf, w, h, pitch, NVMTL_GFX11_RT_BGRA8_UNORM,
                                     want, 0u, 1, NVMTL_G0_PAD_SENTINEL_BYTE, &rep),
             0, "+1 LSB pixel fails with tol=0");
    CHECK_EQ(rep.mismatches, 1u, "1 mismatch caught");
    CHECK_EQ(rep.has_mismatch, 1, "has_mismatch set");
    CHECK_EQ(rep.first_bad_x, 17u, "first_bad_x == 17");
    CHECK_EQ(rep.first_bad_y, 5u, "first_bad_y == 5");
    CHECK_EQ(rep.first_bad_got, off1, "first_bad_got matches corrupted pixel");
    CHECK_EQ(rep.first_bad_want, want, "first_bad_want matches expected pixel");

    /* Restore pixel and corrupt 1 row-padding byte at (y=7, byte offset = w*4 + 3) */
    ((uint32_t *)(surf + 5u * pitch))[17u] = want;
    surf[7u * pitch + w * 4u + 3u] = 0x5Au;

    CHECK_EQ(nvmtl_g0_verify_surface(surf, w, h, pitch, NVMTL_GFX11_RT_BGRA8_UNORM,
                                     want, 1u, 1, NVMTL_G0_PAD_SENTINEL_BYTE, &rep),
             0, "row-padding OOB corruption detected when check_padding=1");
    CHECK_EQ(rep.mismatches, 0u, "active pixels unaffected");
    CHECK_EQ(rep.has_pad_corruption, 1, "has_pad_corruption set");
    CHECK_EQ(rep.pad_corruptions, 1u, "exact 1 padding byte corruption");
    CHECK_EQ(rep.first_pad_y, 7u, "first_pad_y == 7");
    CHECK_EQ(rep.first_pad_off, w * 4u + 3u, "first_pad_off == w*4 + 3");
    CHECK_EQ(rep.first_pad_got, 0x5Au, "first_pad_got == 0x5A");
    CHECK_EQ(rep.first_pad_want, NVMTL_G0_PAD_SENTINEL_BYTE, "first_pad_want == 0xA5");

    /* When check_padding=0, active pixels still pass */
    CHECK_EQ(nvmtl_g0_verify_surface(surf, w, h, pitch, NVMTL_GFX11_RT_BGRA8_UNORM,
                                     want, 0u, 0, NVMTL_G0_PAD_SENTINEL_BYTE, &rep),
             1, "check_padding=0 ignores row-padding bytes");

    free(surf);
}

int main(void)
{
    test_mesa_gfx11_register_pins();
    test_reference_shaders_metadata();
    test_valid_render_ib_matrix();
    test_encoder_fail_closed();
    test_validator_fail_closed();
    test_g0b_pixel_packing_and_blend_math();
    test_g0b_readback_verifier_and_padding();

    printf("test_native_render_g0: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
