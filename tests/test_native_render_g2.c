/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * tests/test_native_render_g2.c - Comprehensive Offline ASan+UBSan Unit Test Suite
 * for Native Render G2: 3D Graphics Pipeline Prototype (GFX11 Depth/Stencil +
 * VBO/IBO + MRT CB_COLOR0..3 + Cold-State VRS/Attr-Ring/Scratch + Software 3D Z-Buffer
 * Golden Reference) (Item 159).
 *
 * Strictly 100% offline: ZERO IOKit calls, ZERO GPU submissions, ZERO live mutations.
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

/* ---- Test Fixture Constants -------------------------------------------------------------------------------------- */

#define G2_TEST_ATTR_RING_HI_FIRST  0xFFFF800000000000ull /* PhxBringup va_high_first -> BASE 0x80000000 */
#define G2_TEST_ATTR_RING_VA        0xFFFF800000200000ull
#define G2_TEST_ATTR_RING_BYTES     NVMTL_G2_ATTR_RING_DEFAULT_BYTES /* 768 KiB */
#define G2_TEST_VS_ISA_VA           0x000100010000ull
#define G2_TEST_PS_ISA_VA           0x000100020000ull
#define G2_TEST_VS_UBO_VA           0x000100030000ull
#define G2_TEST_PS_UBO_VA           0x000100031000ull
#define G2_TEST_VBO0_VA             0x000100040000ull
#define G2_TEST_VBO1_VA             0x000100042000ull
#define G2_TEST_VBO_TABLE_VA        0x000100048000ull
#define G2_TEST_IBO_VA              0x000100050000ull
#define G2_TEST_RT0_VA              0x000100100000ull
#define G2_TEST_RT1_VA              0x000100200000ull
#define G2_TEST_RT2_VA              0x000100300000ull
#define G2_TEST_RT3_VA              0x000100400000ull
#define G2_TEST_DEPTH_VA            0x000100500000ull
#define G2_TEST_STENCIL_VA          0x000100600000ull
#define G2_TEST_SCRATCH_VA          0x000100700000ull
#define G2_TEST_FENCE_VA            0x000100800000ull

/* ---- Fixture Helpers --------------------------------------------------------------------------------------------- */

static nvmtl_g2_color_target_t make_rt(uint64_t va, uint32_t w, uint32_t h,
                                       nvmtl_g2_color_format_t fmt, nvmtl_g2_blend_mode_t blend)
{
    nvmtl_g2_color_target_t rt;
    memset(&rt, 0, sizeof rt);
    const uint32_t bpp = nvmtl_g2_color_format_bpp(fmt);
    rt.gpu_va = va;
    rt.width = w;
    rt.height = h;
    rt.pitch_bytes = ((w * (bpp ? bpp : 4u)) + 255u) & ~255u;
    rt.format = fmt;
    rt.blend = blend;
    rt.write_mask = 0xFu;
    return rt;
}

static nvmtl_g2_draw_t make_base_3d_draw(uint32_t mrt_count, int indexed, nvmtl_g2_index_type_t idx_type)
{
    nvmtl_g2_draw_t d;
    memset(&d, 0, sizeof d);

    d.vs.isa_va = G2_TEST_VS_ISA_VA;
    d.vs.wave_size = 32u;
    d.vs.rsrc1 = 0x082C0003u;
    d.vs.rsrc2 = 0x00000014u; /* USER_SGPR=10, SCRATCH_EN=0 */
    d.vs.rsrc3 = 0x003FFFFDu;
    d.vs.rsrc4 = 0x01BF0001u;
    d.vs.vs_param_exports = 2u; /* color + normal/UV */
    d.vs.ubo_va = G2_TEST_VS_UBO_VA;
    d.vs.user_sgpr_count = 12u;

    d.ps.isa_va = G2_TEST_PS_ISA_VA;
    d.ps.wave_size = 32u;
    d.ps.rsrc1 = 0x002C0001u;
    d.ps.rsrc2 = 0x00000004u;
    d.ps.rsrc3 = 0x007F003Fu;
    d.ps.rsrc4 = 0x00020000u;
    d.ps.spi_ps_input_ena = NVMTL_S_0286CC_PERSP_CENTER_ENA(1u);
    d.ps.spi_ps_input_addr = NVMTL_S_0286CC_PERSP_CENTER_ENA(1u);
    d.ps.num_interp = 2u;
    d.ps.n_ps_input_cntl = 2u;
    d.ps.ps_input_cntl[0] = 0u;
    d.ps.ps_input_cntl[1] = 1u;
    d.ps.ubo_va = G2_TEST_PS_UBO_VA;
    d.ps.user_sgpr_count = 2u;

    uint32_t col_fmt = 0u;
    uint32_t sh_mask = 0u;
    for (uint32_t i = 0u; i < mrt_count; i++) {
        col_fmt |= (NVMTL_V_028714_SPI_SHADER_FP16_ABGR << (i * 4u));
        sh_mask |= (0xFu << (i * 4u));
    }
    d.ps.spi_shader_col_format = col_fmt;
    d.ps.cb_shader_mask = sh_mask;

    d.prim_type = NVMTL_G2_PRIM_TRILIST;
    d.vbo_count = 1u;
    d.vbos[0].gpu_va = G2_TEST_VBO0_VA;
    d.vbos[0].size_bytes = 4096u;
    d.vbos[0].stride_bytes = 32u;
    d.vbos[0].format = NVMTL_G2_VBO_FMT_R32G32B32A32_FLOAT;

    if (indexed) {
        d.index_type = idx_type;
        d.ibo_va = G2_TEST_IBO_VA;
        d.ibo_max_indices = 36u;
        d.vertex_or_index_count = 36u;
        d.base_vertex = 4;
    } else {
        d.index_type = NVMTL_G2_INDEX_NONE;
        d.vertex_or_index_count = 3u;
    }
    d.instance_count = 1u;
    d.first_instance = 0u;
    return d;
}

static nvmtl_g2_pass_desc_t make_base_3d_pass(const nvmtl_g2_draw_t *draw, uint32_t mrt_count,
                                              nvmtl_g2_depth_format_t dfmt)
{
    nvmtl_g2_pass_desc_t p;
    memset(&p, 0, sizeof p);
    p.color_target_count = mrt_count;
    const uint64_t rt_vas[4] = { G2_TEST_RT0_VA, G2_TEST_RT1_VA, G2_TEST_RT2_VA, G2_TEST_RT3_VA };
    for (uint32_t i = 0u; i < mrt_count && i < 4u; i++) {
        p.color_targets[i] = make_rt(rt_vas[i], 64u, 64u,
                                     (i == 1u) ? NVMTL_G2_COLOR_FMT_RGBA16_FLOAT : NVMTL_G2_COLOR_FMT_RGBA8_UNORM,
                                     (i == 0u) ? NVMTL_G2_BLEND_OPAQUE : NVMTL_G2_BLEND_PREMUL_SRCOVER);
    }

    p.depth_target.format = dfmt;
    if (dfmt != NVMTL_G2_DEPTH_FMT_NONE) {
        p.depth_target.z_gpu_va = G2_TEST_DEPTH_VA;
        p.depth_target.stencil_gpu_va = (dfmt == NVMTL_G2_DEPTH_FMT_D24S8 || dfmt == NVMTL_G2_DEPTH_FMT_D32F_S8)
                                            ? G2_TEST_STENCIL_VA : 0ull;
        p.depth_target.width = 64u;
        p.depth_target.height = 64u;
        p.depth_target.z_sw_mode = NVMTL_G2_ADDR_SW_64KB_Z_X;
        p.depth_target.s_sw_mode = NVMTL_G2_ADDR_SW_64KB_Z_X;
        p.depth_target.clear_depth = 1.0f;
        p.depth_target.clear_stencil = 0u;
    }

    p.sample_count = 1u;
    p.viewport.x = 0.0f;
    p.viewport.y = 0.0f;
    p.viewport.width = 64.0f;
    p.viewport.height = 64.0f;
    p.viewport.min_depth = 0.0f;
    p.viewport.max_depth = 1.0f;

    p.raster.cull_mode = NVMTL_G2_CULL_BACK;
    p.raster.front_face = NVMTL_G2_FRONT_FACE_CCW;

    p.depth_stencil.depth_test_enable = (dfmt != NVMTL_G2_DEPTH_FMT_NONE) ? 1 : 0;
    p.depth_stencil.depth_write_enable = (dfmt != NVMTL_G2_DEPTH_FMT_NONE) ? 1 : 0;
    p.depth_stencil.depth_compare_op = NVMTL_G2_CMP_LESS;

    p.attr_ring_va = G2_TEST_ATTR_RING_VA;
    p.attr_ring_bytes = G2_TEST_ATTR_RING_BYTES;
    p.fence_va = G2_TEST_FENCE_VA;
    p.fence_seq = 0x1122334455667788ull;

    p.draw_count = 1u;
    p.draws = draw;
    return p;
}

/* Helper: search an IB for a specific SET_CONTEXT_REG / SET_UCONFIG_REG / SET_SH_REG write. */
static int find_reg_write(const uint32_t *ib, size_t ndw, uint32_t target_reg, uint32_t *val_out)
{
    size_t pos = 0u;
    int found = 0;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (pos + 1u + payload > ndw) break;

        uint32_t space_base = 0u;
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) space_base = NVMTL_GFX11_CONTEXT_REG_BASE;
        else if (op == NVMTL_GFX11_PKT3_SET_SH_REG) space_base = NVMTL_GFX11_SH_REG_BASE;
        else if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG || op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX)
            space_base = NVMTL_GFX11_UCONFIG_REG_BASE;

        if (space_base != 0u && payload >= 2u) {
            const uint32_t base_reg = space_base + ((ib[pos + 1u] & 0xFFFFu) << 2);
            const uint32_t nvals = payload - 1u;
            for (uint32_t i = 0u; i < nvals; i++) {
                if (base_reg + i * 4u == target_reg) {
                    if (val_out) *val_out = ib[pos + 2u + i];
                    found = 1;
                }
            }
        }
        pos += 1u + payload;
    }
    return found;
}

/* ---- Test 1: Software 3D Depth-Test Occlusion (LESS / GREATER / depth-write OFF) --------------------------------- */

static void test_sw_depth_occlusion(void)
{
    const uint32_t W = 32u, H = 32u;
    uint8_t rt0[32u * 32u * 4u];
    float depth[32u * 32u];

    /* Two overlapping fullscreen-ish CW triangles covering the center (16, 16):
     *   - Near triangle (red, z = 0.25)
     *   - Far triangle  (blue, z = 0.75) */
    const nvmtl_g2_sw_vertex_t tri_near[3] = {
        { { -0.8f, -0.8f, 0.25f, 1.0f }, { 1.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 1.0f, 0.0f, 1.0f } },
        { {  0.8f, -0.8f, 0.25f, 1.0f }, { 1.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 1.0f, 0.0f, 1.0f } },
        { {  0.0f,  0.8f, 0.25f, 1.0f }, { 1.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 1.0f, 0.0f, 1.0f } },
    };
    const nvmtl_g2_sw_vertex_t tri_far[3] = {
        { { -0.8f, -0.8f, 0.75f, 1.0f }, { 0.0f, 0.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 0.0f, 1.0f } },
        { {  0.8f, -0.8f, 0.75f, 1.0f }, { 0.0f, 0.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 0.0f, 1.0f } },
        { {  0.0f,  0.8f, 0.75f, 1.0f }, { 0.0f, 0.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 0.0f, 1.0f } },
    };

    /* 1a. Draw NEAR first then FAR with CMP_LESS + depth_write ON -> NEAR (red) wins, Z=0.25 */
    memset(rt0, 0, sizeof rt0);
    for (uint32_t i = 0u; i < W * H; i++) depth[i] = 1.0f;

    nvmtl_g2_sw_mesh_t meshes_near_then_far[2] = {
        { tri_near, 3u, NULL, NULL, 0u, 0 },
        { tri_far,  3u, NULL, NULL, 0u, 0 },
    };
    nvmtl_g2_sw_scene_t scene;
    memset(&scene, 0, sizeof scene);
    scene.width = W;
    scene.height = H;
    scene.raster.cull_mode = NVMTL_G2_CULL_NONE;
    scene.depth_stencil.depth_test_enable = 1;
    scene.depth_stencil.depth_write_enable = 1;
    scene.depth_stencil.depth_compare_op = NVMTL_G2_CMP_LESS;
    scene.blend_rt0 = NVMTL_G2_BLEND_OPAQUE;
    scene.mesh_count = 2u;
    scene.meshes = meshes_near_then_far;

    CHECK(nvmtl_g2_sw_render_scene(&scene, rt0, NULL, depth, NULL) == NVMTL_G2_OK,
          "SW depth LESS near-then-far renders OK");
    const size_t cidx = 16u * W + 16u;
    CHECK(rt0[cidx * 4u + 0u] == 255u && rt0[cidx * 4u + 2u] == 0u,
          "SW depth LESS: near red triangle occludes later far blue triangle");
    CHECK(fabsf(depth[cidx] - 0.25f) < 1e-4f, "SW depth LESS: Z-buffer holds exact near Z=0.25");

    /* 1b. Draw FAR first then NEAR with CMP_GREATER (reverse-Z) -> FAR (z=0.75 > 0.25) wins */
    memset(rt0, 0, sizeof rt0);
    for (uint32_t i = 0u; i < W * H; i++) depth[i] = 0.0f;
    nvmtl_g2_sw_mesh_t meshes_far_then_near[2] = {
        { tri_far,  3u, NULL, NULL, 0u, 0 },
        { tri_near, 3u, NULL, NULL, 0u, 0 },
    };
    scene.depth_stencil.depth_compare_op = NVMTL_G2_CMP_GREATER;
    scene.meshes = meshes_far_then_near;
    CHECK(nvmtl_g2_sw_render_scene(&scene, rt0, NULL, depth, NULL) == NVMTL_G2_OK,
          "SW depth GREATER renders OK");
    CHECK(rt0[cidx * 4u + 0u] == 0u && rt0[cidx * 4u + 2u] == 255u,
          "SW depth GREATER: z=0.75 blue occludes z=0.25 red");
    CHECK(fabsf(depth[cidx] - 0.75f) < 1e-4f, "SW depth GREATER: Z-buffer holds exact Z=0.75");

    /* 1c. Depth-write OFF: draw NEAR first (z=0.25 < 1.0 passes, but Z stays 1.0),
     * then FAR (z=0.75 < 1.0 ALSO passes!) -> FAR overwrites color and Z remains 1.0 */
    memset(rt0, 0, sizeof rt0);
    for (uint32_t i = 0u; i < W * H; i++) depth[i] = 1.0f;
    scene.depth_stencil.depth_compare_op = NVMTL_G2_CMP_LESS;
    scene.depth_stencil.depth_write_enable = 0;
    scene.meshes = meshes_near_then_far;
    CHECK(nvmtl_g2_sw_render_scene(&scene, rt0, NULL, depth, NULL) == NVMTL_G2_OK,
          "SW depth write-OFF renders OK");
    CHECK(rt0[cidx * 4u + 0u] == 0u && rt0[cidx * 4u + 2u] == 255u,
          "SW depth write-OFF: far triangle overwrites near triangle because Z was not written");
    CHECK(fabsf(depth[cidx] - 1.0f) < 1e-6f, "SW depth write-OFF: Z-buffer unchanged at 1.0");
}

/* ---- Test 2: Indexed 3D Mesh (UINT16 & UINT32 PKT3_DRAW_INDEX_2 + base_vertex) ----------------------------------- */

static void test_indexed_3d_mesh_pm4_and_sw(void)
{
    uint32_t storage[1024];
    nvmtl_gfx11_ib ib;
    nvmtl_g2_eligibility_t elig;
    nvmtl_g2_validate_info_t vinfo;

    /* 2a. UINT16 indexed draw with base_vertex = 4 */
    nvmtl_g2_draw_t d16 = make_base_3d_draw(1u, 1, NVMTL_G2_INDEX_UINT16);
    nvmtl_g2_pass_desc_t p16 = make_base_3d_pass(&d16, 1u, NVMTL_G2_DEPTH_FMT_D32F);
    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));

    CHECK(nvmtl_g2_emit_pass(&ib, &p16, &elig) == NVMTL_G2_OK, "UINT16 indexed 3D pass emits OK");
    CHECK(elig.eligible == 1 && elig.needs_depth == 1 && elig.needs_attr_ring == 1,
          "UINT16 eligibility flags match");
    CHECK(nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vinfo) == NVMTL_G2_OK,
          "UINT16 indexed IB validates OK");
    CHECK(vinfo.draw_indexed_count == 1u && vinfo.draw_auto_count == 0u,
          "UINT16 IB emitted exactly 1 PKT3_DRAW_INDEX_2");
    CHECK(vinfo.saw_vgt_index_type && vinfo.last_vgt_index_type == NVMTL_G2_V_03090C_VGT_INDEX_16,
          "UINT16 VGT_INDEX_TYPE = VGT_INDEX_16 (0)");

    uint32_t indx_off = 0u;
    CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_R_030928_GE_INDX_OFFSET, &indx_off) && indx_off == 4u,
          "base_vertex=4 encoded in GE_INDX_OFFSET (R_030928)");

    /* 2b. UINT32 indexed draw with base_vertex = 12 */
    nvmtl_g2_draw_t d32 = make_base_3d_draw(1u, 1, NVMTL_G2_INDEX_UINT32);
    d32.base_vertex = 12;
    nvmtl_g2_pass_desc_t p32 = make_base_3d_pass(&d32, 1u, NVMTL_G2_DEPTH_FMT_D24S8);
    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));

    CHECK(nvmtl_g2_emit_pass(&ib, &p32, &elig) == NVMTL_G2_OK, "UINT32 + D24S8 indexed 3D pass emits OK");
    CHECK(nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vinfo) == NVMTL_G2_OK,
          "UINT32 + D24S8 indexed IB validates OK");
    CHECK(vinfo.last_vgt_index_type == NVMTL_G2_V_03090C_VGT_INDEX_32,
          "UINT32 VGT_INDEX_TYPE = VGT_INDEX_32 (1)");
    CHECK((vinfo.db_z_info_val & 0x3u) == NVMTL_G2_V_028040_Z_24 &&
          (vinfo.db_stencil_info_val & 0x1u) == NVMTL_G2_V_028044_STENCIL_8,
          "D24S8 DB_Z_INFO=Z_24 and DB_STENCIL_INFO=STENCIL_8");
    CHECK(vinfo.saw_db_flush_ts == 1, "DB-active pass emits GFX11 CACHE_FLUSH_AND_INV_TS");

    /* 2c. Software indexed mesh with base_vertex = 2 (UINT16 and UINT32) */
    const nvmtl_g2_sw_vertex_t verts[5] = {
        { { 0.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 0.0f, 1.0f }, { 0, 0, 0, 1 } }, /* padding 0 */
        { { 0.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 0.0f, 1.0f }, { 0, 0, 0, 1 } }, /* padding 1 */
        { { -0.9f, -0.9f, 0.5f, 1.0f }, { 0.0f, 1.0f, 0.0f, 1.0f }, { 1, 0, 1, 1 } },
        { {  0.9f, -0.9f, 0.5f, 1.0f }, { 0.0f, 1.0f, 0.0f, 1.0f }, { 1, 0, 1, 1 } },
        { {  0.0f,  0.9f, 0.5f, 1.0f }, { 0.0f, 1.0f, 0.0f, 1.0f }, { 1, 0, 1, 1 } },
    };
    const uint16_t idx16[3] = { 0u, 1u, 2u };
    const uint32_t idx32[3] = { 0u, 1u, 2u };
    uint8_t rt16[16u * 16u * 4u], rt32[16u * 16u * 4u];
    memset(rt16, 0, sizeof rt16);
    memset(rt32, 0, sizeof rt32);

    nvmtl_g2_sw_mesh_t m16 = { verts, 5u, idx16, NULL, 3u, 2 };
    nvmtl_g2_sw_mesh_t m32 = { verts, 5u, NULL, idx32, 3u, 2 };
    nvmtl_g2_sw_scene_t sc;
    memset(&sc, 0, sizeof sc);
    sc.width = 16u;
    sc.height = 16u;
    sc.mesh_count = 1u;
    sc.meshes = &m16;
    CHECK(nvmtl_g2_sw_render_scene(&sc, rt16, NULL, NULL, NULL) == NVMTL_G2_OK, "SW UINT16 base_vertex=2 OK");
    sc.meshes = &m32;
    CHECK(nvmtl_g2_sw_render_scene(&sc, rt32, NULL, NULL, NULL) == NVMTL_G2_OK, "SW UINT32 base_vertex=2 OK");
    CHECK(memcmp(rt16, rt32, sizeof rt16) == 0, "SW UINT16 and UINT32 indexed renders match bit-for-bit");
    CHECK(rt16[(8u * 16u + 8u) * 4u + 1u] == 255u, "SW indexed base_vertex=2 drew green triangle at center");
}

/* ---- Test 3: Backface Culling (CW / CCW / FRONT / BACK) in PM4 & Software Rasterizer ----------------------------- */

static void test_backface_culling(void)
{
    uint32_t storage[1024];
    nvmtl_gfx11_ib ib;
    nvmtl_g2_validate_info_t vinfo;

    /* PM4 PA_SU_SC_MODE_CNTL encoding check for CULL_BACK + CW */
    nvmtl_g2_draw_t d = make_base_3d_draw(1u, 0, NVMTL_G2_INDEX_NONE);
    nvmtl_g2_pass_desc_t p = make_base_3d_pass(&d, 1u, NVMTL_G2_DEPTH_FMT_NONE);
    p.raster.cull_mode = NVMTL_G2_CULL_BACK;
    p.raster.front_face = NVMTL_G2_FRONT_FACE_CW;
    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));

    CHECK(nvmtl_g2_emit_pass(&ib, &p, NULL) == NVMTL_G2_OK, "Cull BACK + CW pass emits OK");
    CHECK(nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vinfo) == NVMTL_G2_OK, "Cull BACK + CW IB validates OK");
    CHECK((vinfo.pa_su_sc_mode_cntl_val & NVMTL_G2_S_028814_CULL_BACK(1u)) != 0u &&
          (vinfo.pa_su_sc_mode_cntl_val & NVMTL_G2_S_028814_CULL_FRONT(1u)) == 0u &&
          (vinfo.pa_su_sc_mode_cntl_val & NVMTL_G2_S_028814_FACE(1u)) != 0u,
          "PA_SU_SC_MODE_CNTL encodes CULL_BACK=1, CULL_FRONT=0, FACE=1 (CW)");

    /* PM4 CULL_FRONT + CCW */
    p.raster.cull_mode = NVMTL_G2_CULL_FRONT;
    p.raster.front_face = NVMTL_G2_FRONT_FACE_CCW;
    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
    CHECK(nvmtl_g2_emit_pass(&ib, &p, NULL) == NVMTL_G2_OK, "Cull FRONT + CCW pass emits OK");
    CHECK(nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vinfo) == NVMTL_G2_OK, "Cull FRONT + CCW validates OK");
    CHECK((vinfo.pa_su_sc_mode_cntl_val & NVMTL_G2_S_028814_CULL_FRONT(1u)) != 0u &&
          (vinfo.pa_su_sc_mode_cntl_val & NVMTL_G2_S_028814_FACE(1u)) == 0u,
          "PA_SU_SC_MODE_CNTL encodes CULL_FRONT=1, FACE=0 (CCW)");

    /* Software culling under the Metal viewport convention (clip +Y up -> framebuffer y down, top-left origin;
     * the G2 emitter programs PA_CL_VPORT_YSCALE = -h/2 to match the RADV path's negative-height Vulkan
     * viewport). (-0.8,-0.8) -> (0.8,-0.8) -> (0,0.8) is CCW in clip space and therefore visually CCW in
     * screen space (screen area < 0 in y-down coordinates): CCW is front-facing for FACE=0. */
    const nvmtl_g2_sw_vertex_t ccw_tri[3] = {
        { { -0.8f, -0.8f, 0.5f, 1.0f }, { 1.0f, 1.0f, 1.0f, 1.0f }, { 0, 0, 0, 1 } },
        { {  0.8f, -0.8f, 0.5f, 1.0f }, { 1.0f, 1.0f, 1.0f, 1.0f }, { 0, 0, 0, 1 } },
        { {  0.0f,  0.8f, 0.5f, 1.0f }, { 1.0f, 1.0f, 1.0f, 1.0f }, { 0, 0, 0, 1 } },
    };
    nvmtl_g2_sw_mesh_t m = { ccw_tri, 3u, NULL, NULL, 0u, 0 };
    uint8_t rt[16u * 16u * 4u];
    const size_t c = (8u * 16u + 8u) * 4u;

    nvmtl_g2_sw_scene_t sc;
    memset(&sc, 0, sizeof sc);
    sc.width = 16u;
    sc.height = 16u;
    sc.mesh_count = 1u;
    sc.meshes = &m;

    /* Front=CCW, Cull=BACK -> CCW is front -> visible */
    memset(rt, 0, sizeof rt);
    sc.raster.front_face = NVMTL_G2_FRONT_FACE_CCW;
    sc.raster.cull_mode = NVMTL_G2_CULL_BACK;
    nvmtl_g2_sw_render_scene(&sc, rt, NULL, NULL, NULL);
    CHECK(rt[c] == 255u, "SW cull BACK + front CCW keeps CCW triangle");

    /* Front=CW, Cull=BACK -> CCW is back -> culled */
    memset(rt, 0, sizeof rt);
    sc.raster.front_face = NVMTL_G2_FRONT_FACE_CW;
    sc.raster.cull_mode = NVMTL_G2_CULL_BACK;
    nvmtl_g2_sw_render_scene(&sc, rt, NULL, NULL, NULL);
    CHECK(rt[c] == 0u, "SW cull BACK + front CW culls CCW triangle");

    /* Front=CCW, Cull=FRONT -> CCW is front -> culled */
    memset(rt, 0, sizeof rt);
    sc.raster.front_face = NVMTL_G2_FRONT_FACE_CCW;
    sc.raster.cull_mode = NVMTL_G2_CULL_FRONT;
    nvmtl_g2_sw_render_scene(&sc, rt, NULL, NULL, NULL);
    CHECK(rt[c] == 0u, "SW cull FRONT + front CCW culls CCW triangle");

    /* Front=CW, Cull=FRONT -> CCW is back -> visible */
    memset(rt, 0, sizeof rt);
    sc.raster.front_face = NVMTL_G2_FRONT_FACE_CW;
    sc.raster.cull_mode = NVMTL_G2_CULL_FRONT;
    nvmtl_g2_sw_render_scene(&sc, rt, NULL, NULL, NULL);
    CHECK(rt[c] == 255u, "SW cull FRONT + front CW keeps CCW triangle");

    /* Metal Y orientation: clip +Y (top) maps to framebuffer row 0, clip -Y to row h-1. A triangle confined to
     * clip y in [0.0, 0.9] (the top part of the screen) must leave the bottom row untouched. */
    const nvmtl_g2_sw_vertex_t top_tri[3] = {
        { { -0.9f, 0.0f, 0.5f, 1.0f }, { 0.0f, 1.0f, 0.0f, 1.0f }, { 0, 0, 0, 1 } },
        { {  0.9f, 0.0f, 0.5f, 1.0f }, { 0.0f, 1.0f, 0.0f, 1.0f }, { 0, 0, 0, 1 } },
        { {  0.0f, 0.9f, 0.5f, 1.0f }, { 0.0f, 1.0f, 0.0f, 1.0f }, { 0, 0, 0, 1 } },
    };
    nvmtl_g2_sw_mesh_t m_top = { top_tri, 3u, NULL, NULL, 0u, 0 };
    memset(rt, 0, sizeof rt);
    sc.raster.front_face = NVMTL_G2_FRONT_FACE_CCW;
    sc.raster.cull_mode = NVMTL_G2_CULL_NONE;
    sc.meshes = &m_top;
    nvmtl_g2_sw_render_scene(&sc, rt, NULL, NULL, NULL);
    CHECK(rt[(1u * 16u + 8u) * 4u + 1u] == 255u && rt[(15u * 16u + 8u) * 4u + 1u] == 0u,
          "SW viewport maps clip +Y to the top framebuffer row (Metal convention, YSCALE < 0)");
}

/* ---- Test 4: MRT 2-RT & 4-RT Simultaneous Color Targets (CB_COLOR0..3, Masks, Per-RT Blend) ---------------------- */

static void test_mrt_2rt_and_4rt(void)
{
    uint32_t storage[1024];
    nvmtl_gfx11_ib ib;
    nvmtl_g2_validate_info_t vinfo;

    /* 4a. 2-RT MRT PM4 */
    nvmtl_g2_draw_t d2 = make_base_3d_draw(2u, 1, NVMTL_G2_INDEX_UINT16);
    nvmtl_g2_pass_desc_t p2 = make_base_3d_pass(&d2, 2u, NVMTL_G2_DEPTH_FMT_D32F);
    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
    CHECK(nvmtl_g2_emit_pass(&ib, &p2, NULL) == NVMTL_G2_OK, "MRT 2-RT pass emits OK");
    CHECK(nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vinfo) == NVMTL_G2_OK, "MRT 2-RT IB validates OK");
    CHECK(vinfo.cb_target_mask_val == 0x000000FFu && vinfo.cb_shader_mask_val == 0x000000FFu,
          "MRT 2-RT CB_TARGET_MASK == CB_SHADER_MASK == 0xFF");
    CHECK(vinfo.cb_base_mask == 0x3u, "MRT 2-RT programmed CB_COLOR0_BASE and CB_COLOR1_BASE");

    /* 4b. 4-RT MRT PM4 with distinct per-RT blend modes */
    nvmtl_g2_draw_t d4 = make_base_3d_draw(4u, 1, NVMTL_G2_INDEX_UINT32);
    nvmtl_g2_pass_desc_t p4 = make_base_3d_pass(&d4, 4u, NVMTL_G2_DEPTH_FMT_D32F_S8);
    p4.color_targets[0].blend = NVMTL_G2_BLEND_OPAQUE;
    p4.color_targets[1].blend = NVMTL_G2_BLEND_PREMUL_SRCOVER;
    p4.color_targets[2].blend = NVMTL_G2_BLEND_SRC_ALPHA_OVER;
    p4.color_targets[3].blend = NVMTL_G2_BLEND_ADDITIVE;
    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));

    CHECK(nvmtl_g2_emit_pass(&ib, &p4, NULL) == NVMTL_G2_OK, "MRT 4-RT pass emits OK");
    CHECK(nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vinfo) == NVMTL_G2_OK, "MRT 4-RT IB validates OK");
    CHECK(vinfo.cb_target_mask_val == 0x0000FFFFu && vinfo.cb_shader_mask_val == 0x0000FFFFu,
          "MRT 4-RT CB_TARGET_MASK == CB_SHADER_MASK == 0xFFFF");
    CHECK(vinfo.cb_base_mask == 0xFu, "MRT 4-RT programmed all 4 CB_COLOR0..3_BASE registers");

    uint32_t b0 = 0xFFFFFFFFu, b1 = 0u, b2 = 0u, b3 = 0u;
    CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_G2_CB_BLEND_CONTROL(0u), &b0) && b0 == 0u,
          "MRT0 CB_BLEND0_CONTROL = opaque (0)");
    CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_G2_CB_BLEND_CONTROL(1u), &b1) &&
          (b1 & NVMTL_S_028780_ENABLE(1u)) != 0u, "MRT1 CB_BLEND1_CONTROL enabled (premul)");
    CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_G2_CB_BLEND_CONTROL(2u), &b2) &&
          (b2 & NVMTL_S_028780_ENABLE(1u)) != 0u && b2 != b1,
          "MRT2 CB_BLEND2_CONTROL distinct (src_alpha_over)");
    CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_G2_CB_BLEND_CONTROL(3u), &b3) &&
          (b3 & NVMTL_S_028780_ENABLE(1u)) != 0u && b3 != b1 && b3 != b2,
          "MRT3 CB_BLEND3_CONTROL distinct (additive)");

    /* 4c. Software 2-RT MRT simultaneous output with per-RT blend (RT0 opaque, RT1 additive) */
    uint8_t rt0[16u * 16u * 4u], rt1[16u * 16u * 4u];
    memset(rt0, 0, sizeof rt0);
    memset(rt1, 40, sizeof rt1); /* Pre-seed RT1 with 40 to verify additive blend */
    const nvmtl_g2_sw_vertex_t tri[3] = {
        { { -0.8f, -0.8f, 0.5f, 1.0f }, { 0.5f, 0.0f, 1.0f, 1.0f }, { 0.2f, 0.4f, 0.0f, 1.0f } },
        { {  0.8f, -0.8f, 0.5f, 1.0f }, { 0.5f, 0.0f, 1.0f, 1.0f }, { 0.2f, 0.4f, 0.0f, 1.0f } },
        { {  0.0f,  0.8f, 0.5f, 1.0f }, { 0.5f, 0.0f, 1.0f, 1.0f }, { 0.2f, 0.4f, 0.0f, 1.0f } },
    };
    nvmtl_g2_sw_mesh_t m = { tri, 3u, NULL, NULL, 0u, 0 };
    nvmtl_g2_sw_scene_t sc;
    memset(&sc, 0, sizeof sc);
    sc.width = 16u;
    sc.height = 16u;
    sc.blend_rt0 = NVMTL_G2_BLEND_OPAQUE;
    sc.blend_rt1 = NVMTL_G2_BLEND_ADDITIVE;
    sc.mesh_count = 1u;
    sc.meshes = &m;

    CHECK(nvmtl_g2_sw_render_scene(&sc, rt0, rt1, NULL, NULL) == NVMTL_G2_OK, "SW 2-RT MRT renders OK");
    const size_t c = (8u * 16u + 8u) * 4u;
    CHECK(rt0[c + 0u] == 128u && rt0[c + 2u] == 255u, "SW MRT0 opaque wrote expected purple (128,0,255)");
    CHECK(rt1[c + 0u] == 91u && rt1[c + 1u] == 142u, "SW MRT1 additive accumulated 40 + (51, 102) = (91, 142)");
}

/* ---- Test 5: GFX11 Cold-State VRS Reset + 48-Bit High-VA SPI_ATTRIBUTE_RING_BASE (0x80000000) + Scratch ---------- */

static void test_cold_state_vrs_high_va_attr_ring_and_scratch(void)
{
    uint32_t storage[1024];
    nvmtl_gfx11_ib ib;
    nvmtl_g2_validate_info_t vinfo;

    nvmtl_g2_draw_t d = make_base_3d_draw(1u, 0, NVMTL_G2_INDEX_NONE);
    d.vs.rsrc2 |= 1u; /* SCRATCH_EN = 1 */
    nvmtl_g2_pass_desc_t p = make_base_3d_pass(&d, 1u, NVMTL_G2_DEPTH_FMT_D32F);
    p.attr_ring_va = G2_TEST_ATTR_RING_HI_FIRST; /* 0xFFFF800000000000 -> BASE must be 0x80000000 (NOT 0!) */
    p.scratch_va = G2_TEST_SCRATCH_VA;
    p.scratch_waves = 32u;
    p.scratch_bytes_per_wave = 2304u; /* 9 * 256B */

    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
    CHECK(nvmtl_g2_emit_pass(&ib, &p, NULL) == NVMTL_G2_OK,
          "Cold-state VRS + high-VA 0xFFFF800000000000 attr ring + scratch emits OK");
    CHECK(nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vinfo) == NVMTL_G2_OK,
          "Cold-state VRS + high-VA attr ring + scratch validates OK");

    CHECK(vinfo.saw_vrs_override_1x1 == 1 && vinfo.saw_ge_vrs_rate_1x1 == 1,
          "PR #113 PA_SC_VRS_OVERRIDE_CNTL=0 and GE_VRS_RATE=0 emitted before draw");
    CHECK(vinfo.saw_sample_locs_reset == 1,
          "PR #113 1x MSAA sample locations reset before draw");
    CHECK(vinfo.saw_attr_ring_base == 1 && vinfo.attr_ring_base_val == 0x80000000u,
          "SPI_ATTRIBUTE_RING_BASE encodes 0xFFFF800000000000 as VA[47:16] == 0x80000000");
    CHECK(vinfo.saw_spi_tmpring_size == 1 &&
          vinfo.spi_tmpring_size_val == (NVMTL_G2_S_0286E8_WAVES(32u) | NVMTL_G2_S_0286E8_WAVESIZE(9u)),
          "SPI_TMPRING_SIZE encodes waves=32 and wavesize=9 (2304B/256B)");

    uint32_t s_lo = 0u, s_hi = 0u;
    CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_G2_R_0286EC_SPI_GFX_SCRATCH_BASE_LO, &s_lo) &&
          s_lo == (uint32_t)(G2_TEST_SCRATCH_VA >> 8),
          "SPI_GFX_SCRATCH_BASE_LO matches scratch_va >> 8");
    CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_G2_R_0286F0_SPI_GFX_SCRATCH_BASE_HI, &s_hi) &&
          s_hi == (uint32_t)(G2_TEST_SCRATCH_VA >> 40),
          "SPI_GFX_SCRATCH_BASE_HI matches scratch_va >> 40");

    /* V# descriptor builder spot check */
    uint32_t vdesc[4] = { 0 };
    CHECK(nvmtl_g2_build_vbo_vdesc(&d.vbos[0], vdesc) == NVMTL_G2_OK, "VBO V# builds OK");
    CHECK(vdesc[0] == (uint32_t)(G2_TEST_VBO0_VA & 0xFFFFFFFFull) &&
          ((vdesc[1] >> 16) & 0x3FFFu) == 32u &&
          vdesc[2] == 4096u &&
          ((vdesc[3] >> 12) & 0x7Fu) == NVMTL_G2_V_008F0C_FMT_32_32_32_32_FLOAT,
          "VBO SQ_BUF_RSRC_WORD0..3 matches GFX11 spec");
}

/* ---- Test 6: Fail-Closed Rejection (MSAA, MRT=5, Bad Depth, Null VA, Tess/GS/Mesh, Corrupted IB) ----------------- */

static void test_fail_closed_rejections_and_validator(void)
{
    uint32_t storage[1024];
    nvmtl_gfx11_ib ib;
    nvmtl_g2_eligibility_t elig;
    nvmtl_g2_validate_info_t vinfo;

    nvmtl_g2_draw_t d = make_base_3d_draw(1u, 1, NVMTL_G2_INDEX_UINT16);
    nvmtl_g2_pass_desc_t p = make_base_3d_pass(&d, 1u, NVMTL_G2_DEPTH_FMT_D32F);

    /* 6a. Unsupported MSAA (2x and 4x) rejected fail-closed with zero IB dwords written.
     * Wave 14C fix #1: GFX11 MSAA requires a tiled addrlib surface (SW_64KB_R_X + 2D_MSAA T#);
     * G2 is 1x SW_LINEAR only, so both 2x and 4x fail closed to RADV. */
    nvmtl_g2_pass_desc_t p_msaa = p;
    p_msaa.sample_count = 2u;
    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
    CHECK(nvmtl_g2_emit_pass(&ib, &p_msaa, &elig) == NVMTL_G2_ERR_INELIGIBLE &&
          (elig.reject_mask & NVMTL_G2_REJECT_MSAA_UNSUPPORTED) != 0u && ib.ndw == 0u,
          "MSAA=2 rejected fail-closed with 0 dwords written");
    nvmtl_g2_pass_desc_t p_msaa4 = p;
    p_msaa4.sample_count = 4u;
    p_msaa4.color_targets[0].sample_count = 4u;
    p_msaa4.depth_target.sample_count = 4u;
    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
    CHECK(nvmtl_g2_emit_pass(&ib, &p_msaa4, &elig) == NVMTL_G2_ERR_INELIGIBLE &&
          (elig.reject_mask & NVMTL_G2_REJECT_MSAA_UNSUPPORTED) != 0u && ib.ndw == 0u,
          "MSAA=4 rejected fail-closed with 0 dwords written (GFX11 tiled MSAA required)");

    /* 6b. MRT = 5 rejected */
    nvmtl_g2_pass_desc_t p_mrt5 = p;
    p_mrt5.color_target_count = 5u;
    elig = nvmtl_g2_classify_pass(&p_mrt5);
    CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_MRT_COUNT) != 0u,
          "MRT=5 rejected with REJECT_MRT_COUNT");

    /* 6c. Unsupported depth format rejected */
    nvmtl_g2_pass_desc_t p_badz = p;
    p_badz.depth_target.format = (nvmtl_g2_depth_format_t)99;
    elig = nvmtl_g2_classify_pass(&p_badz);
    CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_DEPTH_FORMAT) != 0u,
          "Unsupported depth format rejected with REJECT_DEPTH_FORMAT");

    /* 6d. Null RT VA & null VS ISA VA rejected */
    nvmtl_g2_pass_desc_t p_nullva = p;
    p_nullva.color_targets[0].gpu_va = 0ull;
    nvmtl_g2_draw_t d_nullisa = d;
    d_nullisa.vs.isa_va = 0ull;
    p_nullva.draws = &d_nullisa;
    elig = nvmtl_g2_classify_pass(&p_nullva);
    CHECK(!elig.eligible &&
          (elig.reject_mask & NVMTL_G2_REJECT_COLOR_GEOMETRY) != 0u &&
          (elig.reject_mask & NVMTL_G2_REJECT_SHADER_META) != 0u,
          "Null RT VA and null VS ISA VA rejected");

    /* 6e. Tessellation / geometry / mesh stages rejected */
    nvmtl_g2_pass_desc_t p_mesh = p;
    p_mesh.has_mesh_shader = 1;
    elig = nvmtl_g2_classify_pass(&p_mesh);
    CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_UNSUPPORTED_STAGE) != 0u,
          "Mesh shader rejected with REJECT_UNSUPPORTED_STAGE");

    /* 6f. Corrupted IBs caught by nvmtl_g2_validate_ib() */
    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
    CHECK(nvmtl_g2_emit_pass(&ib, &p, NULL) == NVMTL_G2_OK, "Baseline IB emits for corruption tests");

    /* Mutate PA_SC_VRS_OVERRIDE_CNTL to non-zero (2x2 coarse override) -> validator MUST reject */
    uint32_t bad_vrs[1024];
    memcpy(bad_vrs, ib.buf, ib.ndw * sizeof(uint32_t));
    int patched = 0;
    for (size_t i = 0u; i + 2u < ib.ndw; i++) {
        if (bad_vrs[i] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 2u) &&
            bad_vrs[i + 1u] == NVMTL_GFX11_CTX_IDX(NVMTL_R_0283D0_PA_SC_VRS_OVERRIDE_CNTL)) {
            bad_vrs[i + 2u] = 0x00000051u; /* OVERRIDE + 2x2 */
            patched = 1;
            break;
        }
    }
    CHECK(patched == 1, "Found PA_SC_VRS_OVERRIDE_CNTL packet to corrupt");
    CHECK(nvmtl_g2_validate_ib(bad_vrs, ib.ndw, 1, &vinfo) == NVMTL_G2_ERR_VALIDATE,
          "Validator rejects IB with non-1x1 PA_SC_VRS_OVERRIDE_CNTL");

    /* Truncate tail EOP fence -> validator MUST reject */
    CHECK(nvmtl_g2_validate_ib(ib.buf, ib.ndw - 8u, 1, &vinfo) == NVMTL_G2_ERR_VALIDATE,
          "Validator rejects IB missing tail ACQUIRE_MEM EOP wait");

    /* Corrupt SPI_ATTRIBUTE_RING_BASE to 0 -> validator MUST reject */
    uint32_t bad_attr[1024];
    memcpy(bad_attr, ib.buf, ib.ndw * sizeof(uint32_t));
    int patched_attr = 0;
    for (size_t i = 0u; i + 5u < ib.ndw; i++) {
        if (bad_attr[i] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG, 5u) &&
            bad_attr[i + 1u] == NVMTL_GFX11_UCFG_IDX(NVMTL_G2_R_031110_SPI_GS_THROTTLE_CNTL1)) {
            bad_attr[i + 4u] = 0u; /* Zero SPI_ATTRIBUTE_RING_BASE */
            patched_attr = 1;
            break;
        }
    }
    CHECK(patched_attr == 1, "Found SPI_ATTRIBUTE_RING_BASE packet to corrupt");
    CHECK(nvmtl_g2_validate_ib(bad_attr, ib.ndw, 1, &vinfo) == NVMTL_G2_ERR_VALIDATE,
          "Validator rejects IB with zero SPI_ATTRIBUTE_RING_BASE when VS exports varyings");

    /* Corrupt VGT_INDEX_TYPE packet to NOP -> validator MUST reject DRAW_INDEX_2 without index type */
    uint32_t bad_idx[1024];
    memcpy(bad_idx, ib.buf, ib.ndw * sizeof(uint32_t));
    int patched_idx = 0;
    for (size_t i = 0u; i + 2u < ib.ndw; i++) {
        if (bad_idx[i] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX, 2u) &&
            (bad_idx[i + 1u] & 0xFFFFu) == NVMTL_GFX11_UCFG_IDX(NVMTL_G2_R_03090C_VGT_INDEX_TYPE)) {
            bad_idx[i] = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_NOP, 2u);
            bad_idx[i + 1u] = 0u;
            bad_idx[i + 2u] = 0u;
            patched_idx = 1;
            break;
        }
    }
    CHECK(patched_idx == 1, "Found VGT_INDEX_TYPE packet to strip");
    CHECK(nvmtl_g2_validate_ib(bad_idx, ib.ndw, 1, &vinfo) == NVMTL_G2_ERR_VALIDATE,
          "Validator rejects PKT3_DRAW_INDEX_2 without preceding VGT_INDEX_TYPE");

    /* Overflow rollback check: tiny buffer must leave ib.ndw untouched */
    uint32_t tiny[16];
    nvmtl_gfx11_ib_init(&ib, tiny, 16u);
    ib.ndw = 3u;
    CHECK(nvmtl_g2_emit_pass(&ib, &p, NULL) == NVMTL_G2_ERR_OVERFLOW && ib.ndw == 3u,
          "Buffer overflow rolls back ib.ndw atomically");

    /* CB_TARGET_MASK / CB_SHADER_MASK parity corruption -> validator MUST reject */
    uint32_t bad_mask[1024];
    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
    CHECK(nvmtl_g2_emit_pass(&ib, &p, NULL) == NVMTL_G2_OK, "Baseline IB emits for CB mask parity test");
    memcpy(bad_mask, ib.buf, ib.ndw * sizeof(uint32_t));
    int patched_mask = 0;
    for (size_t i = 0u; i + 2u < ib.ndw; i++) {
        if (bad_mask[i] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 2u) &&
            bad_mask[i + 1u] == NVMTL_GFX11_CTX_IDX(NVMTL_R_02823C_CB_SHADER_MASK)) {
            bad_mask[i + 2u] = 0u; /* Zero CB_SHADER_MASK while CB_TARGET_MASK=0xF */
            patched_mask = 1;
            break;
        }
    }
    CHECK(patched_mask == 1, "Found CB_SHADER_MASK packet to corrupt");
    CHECK(nvmtl_g2_validate_ib(bad_mask, ib.ndw, 1, &vinfo) == NVMTL_G2_ERR_VALIDATE,
          "Validator rejects CB_TARGET_MASK/CB_SHADER_MASK parity mismatch");

    /* DB_Z_INFO=0 while DB_DEPTH_CONTROL has Z_ENABLE=1 -> validator MUST reject */
    uint32_t bad_db[1024];
    memcpy(bad_db, ib.buf, ib.ndw * sizeof(uint32_t));
    int patched_db = 0;
    for (size_t i = 0u; i + 2u < ib.ndw; i++) {
        if (bad_db[i] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 2u) &&
            bad_db[i + 1u] == NVMTL_GFX11_CTX_IDX(NVMTL_R_028040_DB_Z_INFO) &&
            bad_db[i + 2u] != 0u) {
            bad_db[i + 2u] = 0u;
            patched_db = 1;
            break;
        }
    }
    CHECK(patched_db == 1, "Found active DB_Z_INFO packet to corrupt");
    CHECK(nvmtl_g2_validate_ib(bad_db, ib.ndw, 1, &vinfo) == NVMTL_G2_ERR_VALIDATE,
          "Validator rejects depth enabled with invalid DB_Z_INFO=0");

    /* Metal viewport Y convention: PA_CL_VPORT_YSCALE must be negative (-h/2) so clip +Y maps to the
     * framebuffer top; a mutated positive YSCALE (flipped image + inverted FACE winding) MUST be rejected. */
    uint32_t bad_vp[1024];
    memcpy(bad_vp, ib.buf, ib.ndw * sizeof(uint32_t));
    int patched_vp = 0;
    for (size_t i = 0u; i + 7u < ib.ndw; i++) {
        if (bad_vp[i] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 7u) &&
            bad_vp[i + 1u] == NVMTL_GFX11_CTX_IDX(NVMTL_R_02843C_PA_CL_VPORT_XSCALE)) {
            const float half_h = 0.5f * p.viewport.height;
            memcpy(&bad_vp[i + 4u], &half_h, sizeof half_h); /* YSCALE slot: +h/2 instead of -h/2 */
            patched_vp = 1;
            break;
        }
    }
    CHECK(patched_vp == 1, "Found PA_CL_VPORT_XSCALE transform packet to corrupt");
    CHECK(nvmtl_g2_validate_ib(bad_vp, ib.ndw, 1, &vinfo) == NVMTL_G2_ERR_VALIDATE,
          "Validator rejects positive PA_CL_VPORT_YSCALE (Metal clip +Y must map to viewport top)");
}

/* ---- Test 7: Stencil Test & Stencil Write Ops (PM4 + Software Golden Reference) ---------------------------------- */

static void test_stencil_pm4_and_sw(void)
{
    uint32_t storage[1024];
    nvmtl_gfx11_ib ib;
    nvmtl_g2_validate_info_t vinfo;

    nvmtl_g2_draw_t d = make_base_3d_draw(1u, 1, NVMTL_G2_INDEX_UINT16);
    nvmtl_g2_pass_desc_t p = make_base_3d_pass(&d, 1u, NVMTL_G2_DEPTH_FMT_D24S8);
    p.depth_stencil.stencil_test_enable = 1;
    p.depth_stencil.backface_stencil_enable = 1;
    p.depth_stencil.front_stencil.compare_op = NVMTL_G2_CMP_ALWAYS;
    p.depth_stencil.front_stencil.fail_op = NVMTL_G2_STENCIL_OP_KEEP;
    p.depth_stencil.front_stencil.depth_fail_op = NVMTL_G2_STENCIL_OP_KEEP;
    p.depth_stencil.front_stencil.pass_op = NVMTL_G2_STENCIL_OP_REPLACE;
    p.depth_stencil.front_stencil.reference = 0x5Au;
    p.depth_stencil.front_stencil.read_mask = 0xFFu;
    p.depth_stencil.front_stencil.write_mask = 0xFFu;
    p.depth_stencil.back_stencil = p.depth_stencil.front_stencil;
    p.depth_stencil.back_stencil.compare_op = NVMTL_G2_CMP_EQUAL;

    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
    CHECK(nvmtl_g2_emit_pass(&ib, &p, NULL) == NVMTL_G2_OK, "D24S8 stencil pass emits OK");
    CHECK(nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vinfo) == NVMTL_G2_OK, "D24S8 stencil IB validates OK");
    CHECK((vinfo.db_depth_control_val & NVMTL_G2_S_028800_STENCIL_ENABLE(1u)) != 0u &&
          (vinfo.db_depth_control_val & NVMTL_G2_S_028800_BACKFACE_ENABLE(1u)) != 0u,
          "DB_DEPTH_CONTROL sets STENCIL_ENABLE and BACKFACE_ENABLE");

    uint32_t sref = 0u;
    CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_G2_R_028430_DB_STENCILREFMASK, &sref) &&
          (sref & 0xFFu) == 0x5Au, "DB_STENCILREFMASK encodes reference 0x5A");

    /* Software stencil write (pass 1 writes 0x5A to center) + stencil mask (pass 2 only draws where stencil == 0x5A) */
    uint8_t rt0[16u * 16u * 4u];
    float depth[16u * 16u];
    uint8_t stencil[16u * 16u];
    memset(rt0, 0, sizeof rt0);
    memset(stencil, 0, sizeof stencil);
    for (uint32_t i = 0u; i < 256u; i++) depth[i] = 1.0f;

    const nvmtl_g2_sw_vertex_t mask_tri[3] = {
        { { -0.5f, -0.5f, 0.5f, 1.0f }, { 0.2f, 0.2f, 0.2f, 1.0f }, { 0, 0, 0, 1 } },
        { {  0.5f, -0.5f, 0.5f, 1.0f }, { 0.2f, 0.2f, 0.2f, 1.0f }, { 0, 0, 0, 1 } },
        { {  0.0f,  0.5f, 0.5f, 1.0f }, { 0.2f, 0.2f, 0.2f, 1.0f }, { 0, 0, 0, 1 } },
    };
    const nvmtl_g2_sw_vertex_t full_tri[3] = {
        { { -1.0f, -1.0f, 0.4f, 1.0f }, { 1.0f, 1.0f, 0.0f, 1.0f }, { 0, 0, 0, 1 } },
        { {  3.0f, -1.0f, 0.4f, 1.0f }, { 1.0f, 1.0f, 0.0f, 1.0f }, { 0, 0, 0, 1 } },
        { { -1.0f,  3.0f, 0.4f, 1.0f }, { 1.0f, 1.0f, 0.0f, 1.0f }, { 0, 0, 0, 1 } },
    };
    nvmtl_g2_sw_mesh_t m_mask = { mask_tri, 3u, NULL, NULL, 0u, 0 };
    nvmtl_g2_sw_mesh_t m_full = { full_tri, 3u, NULL, NULL, 0u, 0 };
    nvmtl_g2_sw_scene_t sc;
    memset(&sc, 0, sizeof sc);
    sc.width = 16u;
    sc.height = 16u;
    /* Under the Metal viewport convention (clip +Y up -> framebuffer y down) the mask/full triangles are
     * visually CCW, i.e. front-facing with FACE=0 (CCW); the front stencil state (ALWAYS -> REPLACE 0x5A,
     * then EQUAL) applies to the draw. */
    sc.raster.front_face = NVMTL_G2_FRONT_FACE_CCW;
    sc.depth_stencil = p.depth_stencil;
    sc.mesh_count = 1u;
    sc.meshes = &m_mask;
    CHECK(nvmtl_g2_sw_render_scene(&sc, rt0, NULL, depth, stencil) == NVMTL_G2_OK,
          "SW stencil write pass OK");
    CHECK(stencil[8u * 16u + 8u] == 0x5Au && stencil[0] == 0u,
          "SW stencil wrote 0x5A inside mask triangle and 0 outside");

    sc.depth_stencil.front_stencil.compare_op = NVMTL_G2_CMP_EQUAL;
    sc.depth_stencil.front_stencil.pass_op = NVMTL_G2_STENCIL_OP_KEEP;
    sc.meshes = &m_full;
    CHECK(nvmtl_g2_sw_render_scene(&sc, rt0, NULL, depth, stencil) == NVMTL_G2_OK,
          "SW stencil EQUAL test pass OK");
    CHECK(rt0[(8u * 16u + 8u) * 4u + 0u] == 255u && rt0[(8u * 16u + 8u) * 4u + 1u] == 255u,
          "SW stencil EQUAL drew yellow inside mask");
    CHECK(rt0[0] == 0u && rt0[1] == 0u, "SW stencil EQUAL rejected corner pixel outside mask");
}

/* Helper: locate the last (active/final) dword index of a specific register value inside an IB. */
static int find_reg_value_dw(const uint32_t *ib, size_t ndw, uint32_t target_reg, size_t *dw_out)
{
    size_t pos = 0u;
    int found = 0;
    size_t last_dw = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (pos + 1u + payload > ndw) break;

        uint32_t space_base = 0u;
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) space_base = NVMTL_GFX11_CONTEXT_REG_BASE;
        else if (op == NVMTL_GFX11_PKT3_SET_SH_REG) space_base = NVMTL_GFX11_SH_REG_BASE;
        else if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG || op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX)
            space_base = NVMTL_GFX11_UCONFIG_REG_BASE;

        if (space_base != 0u && payload >= 2u) {
            const uint32_t base_reg = space_base + ((ib[pos + 1u] & 0xFFFFu) << 2);
            for (uint32_t i = 0u; i < payload - 1u; i++) {
                if (base_reg + i * 4u == target_reg) {
                    found = 1;
                    last_dw = pos + 2u + i;
                }
            }
        }
        pos += 1u + payload;
    }
    if (found && dw_out) *dw_out = last_dw;
    return found;
}

/* ---- Test 8: GFX11 Hardware Invariants (Dynamic GE_PC_ALLOC, Split PWS+Fence, SPI_PS, DB SW_MODE) ---------------- */

static void test_gfx11_hw_invariants(void)
{
    uint32_t storage[2048];
    nvmtl_gfx11_ib ib;
    nvmtl_g2_eligibility_t elig;
    nvmtl_g2_validate_info_t vinfo;

    nvmtl_g2_draw_t d = make_base_3d_draw(1u, 1, NVMTL_G2_INDEX_UINT16);
    nvmtl_g2_pass_desc_t p = make_base_3d_pass(&d, 1u, NVMTL_G2_DEPTH_FMT_D32F);

    /* 8a. Dynamic GE_PC_ALLOC: late_alloc>0 -> OVERSUB_EN=1, NUM_PC_LINES=255 */
    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
    CHECK(nvmtl_g2_emit_pass(&ib, &p, NULL) == NVMTL_G2_OK, "GE_PC_ALLOC baseline pass emits OK");
    uint32_t pc_val = 0xFFFFFFFFu;
    CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_R_030980_GE_PC_ALLOC, &pc_val) &&
          (pc_val & NVMTL_S_030980_OVERSUB_EN(1u)) != 0u &&
          (pc_val & NVMTL_S_030980_NUM_PC_LINES(0x3FFu)) == NVMTL_S_030980_NUM_PC_LINES(255u),
          "GE_PC_ALLOC late_alloc=63 sets OVERSUB_EN=1 and NUM_PC_LINES=255");

    /* late_alloc == 0 -> OVERSUB_EN MUST be 0 and NUM_PC_LINES == 0 */
    nvmtl_g2_draw_t d_no_late = d;
    d_no_late.vs.rsrc4 = d.vs.rsrc4 & ~(0x7Fu << 16); /* clear LATE_ALLOC_GS bits [22:16], keep other bits */
    d_no_late.vs.rsrc4 &= ~0x00FF0000u;
    d_no_late.vs.rsrc4 |= 0x01800001u; /* low bits nonzero, LATE_ALLOC_GS == 0 */
    nvmtl_g2_pass_desc_t p_no_late = make_base_3d_pass(&d_no_late, 1u, NVMTL_G2_DEPTH_FMT_NONE);
    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
    CHECK(nvmtl_g2_emit_pass(&ib, &p_no_late, NULL) == NVMTL_G2_OK, "GE_PC_ALLOC late_alloc=0 pass emits OK");
    pc_val = 0xFFFFFFFFu;
    CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_R_030980_GE_PC_ALLOC, &pc_val) && pc_val == 0u,
          "GE_PC_ALLOC late_alloc=0 emits OVERSUB_EN=0 and NUM_PC_LINES=0");
    CHECK(nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vinfo) == NVMTL_G2_OK &&
          vinfo.saw_ge_pc_alloc == 1 && vinfo.ge_pc_alloc_val == 0u,
          "Validator tracks GE_PC_ALLOC value 0 for late_alloc=0");

    /* 8b. Split PWS flush + PWS ACQUIRE + separate non-PWS 64-bit fence ordering */
    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
    CHECK(nvmtl_g2_emit_pass(&ib, &p, NULL) == NVMTL_G2_OK, "Split flush+fence baseline pass emits OK");
    CHECK(nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vinfo) == NVMTL_G2_OK &&
          vinfo.saw_eop_after_last_draw == 1 && vinfo.saw_acq_after_last_draw == 1 &&
          vinfo.saw_fence_after_last_draw == 1 && vinfo.saw_eop_fence_write == 1,
          "Validator confirms PWS flush -> ACQUIRE -> non-PWS fence ordering after last draw");

    /* Walk post-draw packets and verify exact split structure */
    size_t last_draw_end = 0u;
    for (size_t pos = 0u; pos < ib.ndw; ) {
        const uint32_t hdr = ib.buf[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO || op == NVMTL_G2_PKT3_DRAW_INDEX_2)
            last_draw_end = pos + 1u + payload;
        pos += 1u + payload;
    }
    CHECK(last_draw_end > 0u && last_draw_end < ib.ndw, "Located last draw for post-draw teardown check");

    size_t release_pos[4] = { 0 };
    uint32_t release_w1[4] = { 0 }, release_w2[4] = { 0 };
    int n_releases = 0;
    size_t acq_pos = 0u;
    int n_acq = 0;
    for (size_t pos = last_draw_end; pos < ib.ndw; ) {
        const uint32_t hdr = ib.buf[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (op == NVMTL_GFX11_PKT3_RELEASE_MEM && n_releases < 4) {
            release_pos[n_releases] = pos;
            release_w1[n_releases] = ib.buf[pos + 1u];
            release_w2[n_releases] = ib.buf[pos + 2u];
            n_releases++;
        } else if (op == NVMTL_GFX11_PKT3_ACQUIRE_MEM) {
            acq_pos = pos;
            n_acq++;
        }
        pos += 1u + payload;
    }
    CHECK(n_releases == 2 && n_acq == 1, "Post-draw teardown emits exactly 2 RELEASE_MEM + 1 ACQUIRE_MEM");
    if (n_releases == 2 && n_acq == 1) {
        const size_t rel_a = release_pos[0], rel_b = release_pos[1];
        const uint32_t wa1 = release_w1[0], wa2 = release_w2[0];
        const uint32_t wb1 = release_w1[1], wb2 = release_w2[1];
        CHECK(rel_a < acq_pos && acq_pos < rel_b, "Ordering is Packet A (PWS flush) < ACQUIRE_MEM < Packet B (fence)");
        CHECK((wa1 & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) != 0u && wa2 == 0u &&
              (wa1 & NVMTL_GFX11_S_491_EVENT_TYPE(0x3Fu)) == NVMTL_G2_V_028A90_CACHE_FLUSH_AND_INV_TS &&
              (wa1 & NVMTL_GFX11_S_491_EVENT_INDEX(0xFu)) == NVMTL_GFX11_S_491_EVENT_INDEX(NVMTL_GFX11_V_491_END_OF_PIPE) &&
              (wa1 & NVMTL_GFX11_S_491_GL2_WB(1u)) != 0u && (wa1 & NVMTL_GFX11_S_491_GL2_INV(1u)) != 0u,
              "Packet A is PWS flush CACHE_FLUSH_AND_INV_TS with w2=0");
        int a_payload_zero = 1;
        for (size_t k = 3u; k <= 7u; k++) if (ib.buf[rel_a + k] != 0u) a_payload_zero = 0;
        CHECK(a_payload_zero, "Packet A PWS flush payload address/data/fence dwords are all zero");
        CHECK((ib.buf[acq_pos + 1u] & NVMTL_GFX11_S_581B_PWS_ENA2(1u)) != 0u &&
              (ib.buf[acq_pos + 6u] & NVMTL_GFX11_S_586B_PWS_ENA(1u)) != 0u,
              "ACQUIRE_MEM sets PWS_ENA2 and PWS_ENA");
        CHECK((wb1 & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) == 0u &&
              (wb1 & NVMTL_GFX11_S_491_EVENT_TYPE(0x3Fu)) == NVMTL_G2_V_028A90_BOTTOM_OF_PIPE_TS &&
              wb2 == (NVMTL_G2_S_492_DST_SEL(0u) | NVMTL_G2_S_492_INT_SEL(0u) |
                      NVMTL_G2_S_492_DATA_SEL(NVMTL_G2_V_492_DATA_64BIT)),
              "Packet B is non-PWS BOTTOM_OF_PIPE_TS DATA_SEL=64BIT");
        CHECK(ib.buf[rel_b + 3u] == (uint32_t)(G2_TEST_FENCE_VA & 0xFFFFFFFFull) &&
              ib.buf[rel_b + 4u] == (uint32_t)(G2_TEST_FENCE_VA >> 32) &&
              ib.buf[rel_b + 5u] == (uint32_t)(0x1122334455667788ull & 0xFFFFFFFFull) &&
              ib.buf[rel_b + 6u] == (uint32_t)(0x1122334455667788ull >> 32) && ib.buf[rel_b + 7u] == 0u,
              "Packet B writes 64-bit fence VA + 64-bit seq");
    }

    /* Color-only pass with fence: flush event is FLUSH_AND_INV_CB_DATA_TS, split still exact */
    d_no_late.ps.spi_shader_col_format = NVMTL_V_028714_SPI_SHADER_FP16_ABGR;
    d_no_late.ps.cb_shader_mask = 0xFu;
    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
    CHECK(nvmtl_g2_emit_pass(&ib, &p_no_late, NULL) == NVMTL_G2_OK &&
          nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vinfo) == NVMTL_G2_OK,
          "Color-only split PWS flush + fence pass validates OK");
    CHECK(vinfo.saw_db_flush_ts == 0 && vinfo.saw_fence_after_last_draw == 1,
          "Color-only split pass sets fence flag without DB flush TS");

    /* No fence_va -> exactly one PWS flush RELEASE_MEM and zero fence release */
    nvmtl_g2_pass_desc_t p_nofence = p;
    p_nofence.fence_va = 0ull;
    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
    CHECK(nvmtl_g2_emit_pass(&ib, &p_nofence, NULL) == NVMTL_G2_OK, "No-fence pass emits OK");
    CHECK(nvmtl_g2_validate_ib(ib.buf, ib.ndw, 0, &vinfo) == NVMTL_G2_OK &&
          vinfo.saw_eop_fence_write == 0 && vinfo.saw_fence_after_last_draw == 0,
          "No-fence pass validates with require_fence=0 and emits no fence RELEASE_MEM");
    CHECK(nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vinfo) == NVMTL_G2_ERR_VALIDATE,
          "No-fence pass rejected when require_fence=1");

    /* 8c. Merged PWS + 64-bit fence RELEASE_MEM MUST be rejected (emitted IB corruption + packet-level) */
    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
    CHECK(nvmtl_g2_emit_pass(&ib, &p, NULL) == NVMTL_G2_OK, "Baseline pass emits for merged-RELEASE_MEM corruption");
    uint32_t merged_ib[1024];
    memcpy(merged_ib, ib.buf, ib.ndw * sizeof(uint32_t));
    int patched_merged = 0;
    {
        int saw_draw_pkt = 0;
        for (size_t pos = 0u; pos + 1u + 7u <= ib.ndw; ) {
            const uint32_t hdr = ib.buf[pos];
            const uint32_t op = (hdr >> 8) & 0xFFu;
            const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
            const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
            if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO || op == NVMTL_G2_PKT3_DRAW_INDEX_2)
                saw_draw_pkt = 1;
            if (saw_draw_pkt && op == NVMTL_GFX11_PKT3_RELEASE_MEM && payload == 7u &&
                (ib.buf[pos + 1u] & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) != 0u &&
                ib.buf[pos + 2u] == 0u) {
                merged_ib[pos + 2u] = NVMTL_G2_S_492_DATA_SEL(NVMTL_G2_V_492_DATA_64BIT);
                merged_ib[pos + 3u] = (uint32_t)(G2_TEST_FENCE_VA & 0xFFFFFFFFull);
                merged_ib[pos + 4u] = (uint32_t)(G2_TEST_FENCE_VA >> 32);
                patched_merged = 1;
                break;
            }
            pos += 1u + payload;
        }
    }
    CHECK(patched_merged == 1, "Found post-draw PWS flush RELEASE_MEM packet to merge fence into");
    CHECK(nvmtl_g2_validate_ib(merged_ib, ib.ndw, 1, &vinfo) == NVMTL_G2_ERR_VALIDATE &&
          vinfo.error_reason && strstr(vinfo.error_reason, "combine PWS_ENABLE=1") != NULL,
          "Validator rejects merged PWS_ENABLE=1 + DATA_SEL=64BIT RELEASE_MEM");

    /* Packet-level: standalone merged PWS+fence packet fails with exact reason */
    const uint32_t merged_pkt[8] = {
        NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u),
        NVMTL_GFX11_S_491_EVENT_TYPE(NVMTL_G2_V_028A90_BOTTOM_OF_PIPE_TS) |
            NVMTL_GFX11_S_491_EVENT_INDEX(NVMTL_GFX11_V_491_END_OF_PIPE) |
            NVMTL_GFX11_S_491_PWS_ENABLE(1u),
        NVMTL_G2_S_492_DST_SEL(0u) | NVMTL_G2_S_492_INT_SEL(0u) |
            NVMTL_G2_S_492_DATA_SEL(NVMTL_G2_V_492_DATA_64BIT),
        0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u, 0u,
    };
    CHECK(nvmtl_g2_validate_ib(merged_pkt, 8u, 0, &vinfo) == NVMTL_G2_ERR_VALIDATE &&
          vinfo.error_reason && strstr(vinfo.error_reason, "combine PWS_ENABLE=1") != NULL,
          "Packet-level validator rejects PWS_ENABLE=1 with DATA_SEL=64BIT");

    /* Fence RELEASE_MEM moved before PWS ACQUIRE_MEM MUST be rejected as out-of-order */
    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
    CHECK(nvmtl_g2_emit_pass(&ib, &p, NULL) == NVMTL_G2_OK, "Baseline pass emits for ordering swap test");
    uint32_t swapped_ib[1024];
    memcpy(swapped_ib, ib.buf, ib.ndw * sizeof(uint32_t));
    int swapped = 0;
    {
        size_t acq = 0u, fence = 0u;
        for (size_t pos = 0u; pos + 8u <= ib.ndw; ) {
            const uint32_t hdr = ib.buf[pos];
            const uint32_t op = (hdr >> 8) & 0xFFu;
            const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
            const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
            if (op == NVMTL_GFX11_PKT3_ACQUIRE_MEM &&
                (ib.buf[pos + 1u] & NVMTL_GFX11_S_581B_PWS_ENA2(1u)) != 0u)
                acq = pos;
            if (op == NVMTL_GFX11_PKT3_RELEASE_MEM &&
                (ib.buf[pos + 1u] & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) == 0u &&
                ((ib.buf[pos + 2u] >> 29) & 0x7u) == NVMTL_G2_V_492_DATA_64BIT)
                fence = pos;
            pos += 1u + payload;
        }
        if (acq != 0u && fence == acq + 8u) {
            memcpy(&swapped_ib[acq], &ib.buf[fence], 8u * sizeof(uint32_t));
            memcpy(&swapped_ib[fence], &ib.buf[acq], 8u * sizeof(uint32_t));
            swapped = 1;
        }
    }
    CHECK(swapped == 1, "Located PWS ACQUIRE + fence RELEASE_MEM pair to swap");
    CHECK(nvmtl_g2_validate_ib(swapped_ib, ib.ndw, 1, &vinfo) == NVMTL_G2_ERR_VALIDATE &&
          vinfo.error_reason && strstr(vinfo.error_reason, "must follow PWS flush") != NULL,
          "Validator rejects 64-bit fence RELEASE_MEM before PWS ACQUIRE_MEM");

    /* 8d. SPI_PS_INPUT_ENA / SPI_PS_INPUT_ADDR GFX11 invariants (classify + validator) */
    nvmtl_g2_pass_desc_t p_bad = p;
    nvmtl_g2_draw_t d_bad = d;
    uint32_t orig_ena = d_bad.ps.spi_ps_input_ena;
    uint32_t orig_addr = d_bad.ps.spi_ps_input_addr;
    p_bad.draws = &d_bad;

    d_bad.ps.spi_ps_input_ena = 0x0F00u; /* POS_x only, no PERSP/LINEAR/STIPPLE */
    d_bad.ps.spi_ps_input_addr = orig_addr;
    elig = nvmtl_g2_classify_pass(&p_bad);
    CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_SHADER_META) != 0u,
          "Classify rejects SPI_PS_INPUT_ENA=0x0F00");

    d_bad.ps.spi_ps_input_ena = orig_ena;
    d_bad.ps.spi_ps_input_addr = 0x0F00u;
    elig = nvmtl_g2_classify_pass(&p_bad);
    CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_SHADER_META) != 0u,
          "Classify rejects SPI_PS_INPUT_ADDR=0x0F00");

    d_bad.ps.spi_ps_input_ena = 0x1000u; /* POS_W_FLOAT_ENA without PERSP_x */
    d_bad.ps.spi_ps_input_addr = orig_addr;
    elig = nvmtl_g2_classify_pass(&p_bad);
    CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_SHADER_META) != 0u,
          "Classify rejects SPI_PS_INPUT_ENA=0x1000 (POS_W without PERSP)");

    d_bad.ps.spi_ps_input_ena = 0x0880u; /* POS_W (bit 11 = 0x800) + STIPPLE only, no PERSP_x */
    d_bad.ps.spi_ps_input_addr = orig_addr;
    elig = nvmtl_g2_classify_pass(&p_bad);
    CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_SHADER_META) != 0u,
          "Classify rejects SPI_PS_INPUT_ENA=0x0880 (POS_W + STIPPLE without PERSP)");

    d_bad.ps.spi_ps_input_ena = 0x00000F02u; /* PERSP all + PERSP_CENTER: valid */
    d_bad.ps.spi_ps_input_addr = 0x00000F02u;
    elig = nvmtl_g2_classify_pass(&p_bad);
    CHECK(elig.eligible && elig.reject_mask == NVMTL_G2_REJECT_NONE,
          "Classify accepts valid SPI_PS_INPUT_ENA/ADDR=0x00000F02");

    d_bad.ps.spi_ps_input_ena = 0x00001002u; /* POS_W with PERSP_CENTER: valid */
    d_bad.ps.spi_ps_input_addr = 0x00000002u;
    elig = nvmtl_g2_classify_pass(&p_bad);
    CHECK(elig.eligible, "Classify accepts POS_W_FLOAT_ENA with PERSP_CENTER");

    /* Validator rejects corrupted emitted SPI_PS_INPUT_ENA=0x0F00 */
    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
    CHECK(nvmtl_g2_emit_pass(&ib, &p, NULL) == NVMTL_G2_OK, "Baseline pass emits for SPI_PS validator test");
    uint32_t bad_spi[1024];
    memcpy(bad_spi, ib.buf, ib.ndw * sizeof(uint32_t));
    size_t ena_dw = 0u;
    CHECK(find_reg_value_dw(bad_spi, ib.ndw, NVMTL_R_0286CC_SPI_PS_INPUT_ENA, &ena_dw),
          "Found SPI_PS_INPUT_ENA value dword");
    bad_spi[ena_dw] = 0x0F00u;
    CHECK(nvmtl_g2_validate_ib(bad_spi, ib.ndw, 1, &vinfo) == NVMTL_G2_ERR_VALIDATE &&
          vinfo.error_reason && strstr(vinfo.error_reason, "SPI_PS_INPUT_ENA") != NULL,
          "Validator rejects IB with SPI_PS_INPUT_ENA=0x0F00");

    memcpy(bad_spi, ib.buf, ib.ndw * sizeof(uint32_t));
    size_t addr_dw = 0u;
    CHECK(find_reg_value_dw(bad_spi, ib.ndw, NVMTL_R_0286D0_SPI_PS_INPUT_ADDR, &addr_dw),
          "Found SPI_PS_INPUT_ADDR value dword");
    bad_spi[addr_dw] = 0x1000u;
    CHECK(nvmtl_g2_validate_ib(bad_spi, ib.ndw, 1, &vinfo) == NVMTL_G2_ERR_VALIDATE &&
          vinfo.error_reason && strstr(vinfo.error_reason, "SPI_PS_INPUT_ADDR") != NULL,
          "Validator rejects IB with SPI_PS_INPUT_ADDR=0x1000");

    /* 8e. SPI_BARYC_CNTL emission + tracking */
    CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_R_0286E0_SPI_BARYC_CNTL, &pc_val) && pc_val == 0u,
          "SPI_BARYC_CNTL emitted (default 0)");
    nvmtl_g2_draw_t d_baryc = d;
    d_baryc.ps.spi_baryc_cntl = NVMTL_G2_S_0286E0_POS_FLOAT_LOCATION(NVMTL_G2_V_0286E0_POS_FLOAT_LOCATION_SAMPLE);
    nvmtl_g2_pass_desc_t p_baryc = make_base_3d_pass(&d_baryc, 1u, NVMTL_G2_DEPTH_FMT_NONE);
    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
    CHECK(nvmtl_g2_emit_pass(&ib, &p_baryc, NULL) == NVMTL_G2_OK &&
          nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vinfo) == NVMTL_G2_OK,
          "SPI_BARYC_CNTL POS_FLOAT_LOCATION=SAMPLE pass validates OK");
    CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_R_0286E0_SPI_BARYC_CNTL, &pc_val) &&
          pc_val == 0x00020000u && vinfo.saw_spi_baryc_cntl == 1 && vinfo.spi_baryc_cntl_val == 0x00020000u,
          "SPI_BARYC_CNTL encodes POS_FLOAT_LOCATION=SAMPLE as 0x00020000");

    /* 8f. GFX11 DB SW_MODE=24 (SW_64KB_Z_X) requirement + 64 KiB VA alignment */
    nvmtl_g2_pass_desc_t p_depth = p;
    p_depth.depth_target.z_sw_mode = NVMTL_G2_ADDR_SW_LINEAR;
    elig = nvmtl_g2_classify_pass(&p_depth);
    CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_DEPTH_GEOMETRY) != 0u,
          "Classify rejects GFX11 DB Z SW_MODE=0 (SW_LINEAR)");

    p_depth = p;
    p_depth.depth_target.z_gpu_va = G2_TEST_DEPTH_VA + 0x00008000ull; /* 32 KiB, not 64 KiB aligned */
    elig = nvmtl_g2_classify_pass(&p_depth);
    CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_DEPTH_GEOMETRY) != 0u,
          "Classify rejects non-64KiB-aligned DB Z base VA");

    nvmtl_g2_pass_desc_t p_st = make_base_3d_pass(&d, 1u, NVMTL_G2_DEPTH_FMT_D24S8);
    p_st.depth_target.s_sw_mode = NVMTL_G2_ADDR_SW_LINEAR;
    elig = nvmtl_g2_classify_pass(&p_st);
    CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_DEPTH_GEOMETRY) != 0u,
          "Classify rejects GFX11 DB stencil SW_MODE=0 (SW_LINEAR)");

    p_st = make_base_3d_pass(&d, 1u, NVMTL_G2_DEPTH_FMT_D24S8);
    p_st.depth_target.stencil_gpu_va = G2_TEST_STENCIL_VA + 0x00004000ull;
    elig = nvmtl_g2_classify_pass(&p_st);
    CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_DEPTH_GEOMETRY) != 0u,
          "Classify rejects non-64KiB-aligned DB stencil base VA");

    /* Validator rejects DB_Z_INFO SW_MODE=0 (linear) with valid format/ITERATE_256 */
    nvmtl_g2_pass_desc_t p_db = make_base_3d_pass(&d, 1u, NVMTL_G2_DEPTH_FMT_D32F);
    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
    CHECK(nvmtl_g2_emit_pass(&ib, &p_db, NULL) == NVMTL_G2_OK, "Depth pass emits for DB SW_MODE validator test");
    uint32_t bad_sw[1024];
    memcpy(bad_sw, ib.buf, ib.ndw * sizeof(uint32_t));
    size_t zinfo_dw = 0u;
    CHECK(find_reg_value_dw(bad_sw, ib.ndw, NVMTL_R_028040_DB_Z_INFO, &zinfo_dw),
          "Found DB_Z_INFO value dword");
    bad_sw[zinfo_dw] &= ~NVMTL_G2_S_028040_SW_MODE(0x1Fu);
    CHECK(nvmtl_g2_validate_ib(bad_sw, ib.ndw, 1, &vinfo) == NVMTL_G2_ERR_VALIDATE &&
          vinfo.error_reason && strstr(vinfo.error_reason, "DB_Z_INFO SW_MODE=0") != NULL,
          "Validator rejects DB_Z_INFO SW_MODE=0 (SW_LINEAR)");

    /* Validator rejects D24S8 DB_STENCIL_INFO SW_MODE=0 */
    p_st = make_base_3d_pass(&d, 1u, NVMTL_G2_DEPTH_FMT_D24S8);
    nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
    CHECK(nvmtl_g2_emit_pass(&ib, &p_st, NULL) == NVMTL_G2_OK, "D24S8 pass emits for stencil SW_MODE validator test");
    memcpy(bad_sw, ib.buf, ib.ndw * sizeof(uint32_t));
    size_t sinfo_dw = 0u;
    CHECK(find_reg_value_dw(bad_sw, ib.ndw, NVMTL_R_028044_DB_STENCIL_INFO, &sinfo_dw),
          "Found DB_STENCIL_INFO value dword");
    bad_sw[sinfo_dw] &= ~NVMTL_G2_S_028044_SW_MODE(0x1Fu);
    CHECK(nvmtl_g2_validate_ib(bad_sw, ib.ndw, 1, &vinfo) == NVMTL_G2_ERR_VALIDATE &&
          vinfo.error_reason && strstr(vinfo.error_reason, "DB_STENCIL_INFO SW_MODE=0") != NULL,
          "Validator rejects DB_STENCIL_INFO SW_MODE=0 (SW_LINEAR)");
}

/* ---- Wave 14 W14-NM1: New formats, Depth16Unorm, inter-pass barrier & resolve continuation PM4 -------------- */

static void test_wave14_formats_depth16_and_resolve_pm4(void)
{
    uint32_t storage[8192];
    nvmtl_gfx11_ib ib;
    nvmtl_g2_eligibility_t elig;

    /* Format bpp + CB_COLOR_INFO parity for the Wave 14 real-app formats. */
    CHECK(nvmtl_g2_color_format_bpp(NVMTL_G2_COLOR_FMT_BGRA8_SRGB) == 4u &&
          nvmtl_g2_color_format_bpp(NVMTL_G2_COLOR_FMT_R8_UNORM) == 1u &&
          nvmtl_g2_color_format_bpp(NVMTL_G2_COLOR_FMT_RG8_UNORM) == 2u,
          "W14 color format bpp: BGRA8 sRGB=4, R8=1, RG8=2");
    {
        nvmtl_g2_draw_t d = make_base_3d_draw(1u, 0, NVMTL_G2_INDEX_NONE);
        nvmtl_g2_pass_desc_t p = make_base_3d_pass(&d, 1u, NVMTL_G2_DEPTH_FMT_NONE);
        p.fence_va = 0ull;
        p.color_targets[0] = make_rt(G2_TEST_RT0_VA, 64u, 64u, NVMTL_G2_COLOR_FMT_BGRA8_SRGB,
                                     NVMTL_G2_BLEND_OPAQUE);
        nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
        CHECK(nvmtl_g2_emit_pass(&ib, &p, &elig) == NVMTL_G2_OK, "BGRA8 sRGB pass emits");
        uint32_t info = 0u, attrib = 0u;
        CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_G2_CB_COLOR_INFO(0u), &info) &&
              info == (NVMTL_S_028C70_FORMAT_GFX11(NVMTL_G2_V_028C70_COLOR_8_8_8_8) |
                       NVMTL_S_028C70_NUMBER_TYPE(NVMTL_G2_V_028C70_NUMBER_SRGB) |
                       NVMTL_S_028C70_COMP_SWAP(NVMTL_V_028C70_SWAP_ALT) |
                       NVMTL_S_028C70_BLEND_CLAMP(1u) |
                       NVMTL_S_028C70_SIMPLE_FLOAT(1u)),
              "BGRA8 sRGB CB_COLOR0_INFO: FORMAT 8_8_8_8 + NUMBER_SRGB + SWAP_ALT");
        CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_G2_CB_COLOR_ATTRIB(0u), &attrib) &&
              attrib == 0u, "BGRA8 sRGB CB_COLOR0_ATTRIB no force-alpha/num-fragments");

        p.color_targets[0] = make_rt(G2_TEST_RT0_VA, 64u, 64u, NVMTL_G2_COLOR_FMT_R8_UNORM,
                                     NVMTL_G2_BLEND_OPAQUE);
        nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
        CHECK(nvmtl_g2_emit_pass(&ib, &p, &elig) == NVMTL_G2_OK, "R8 pass emits");
        CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_G2_CB_COLOR_INFO(0u), &info) &&
              info == (NVMTL_S_028C70_FORMAT_GFX11(NVMTL_G2_V_028C70_COLOR_8) |
                       NVMTL_S_028C70_NUMBER_TYPE(NVMTL_G2_V_028C70_NUMBER_UNORM) |
                       NVMTL_S_028C70_COMP_SWAP(NVMTL_V_028C70_SWAP_STD) |
                       NVMTL_S_028C70_BLEND_CLAMP(1u) |
                       NVMTL_S_028C70_SIMPLE_FLOAT(1u)),
              "R8 CB_COLOR0_INFO: FORMAT COLOR_8 + UNORM");
        CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_G2_CB_COLOR_ATTRIB(0u), &attrib) &&
              attrib == NVMTL_S_028C74_FORCE_DST_ALPHA_1_GFX11(1u),
              "R8 CB_COLOR0_ATTRIB.FORCE_DST_ALPHA_1=1");

        p.color_targets[0] = make_rt(G2_TEST_RT0_VA, 64u, 64u, NVMTL_G2_COLOR_FMT_RG8_UNORM,
                                     NVMTL_G2_BLEND_OPAQUE);
        nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
        CHECK(nvmtl_g2_emit_pass(&ib, &p, &elig) == NVMTL_G2_OK, "RG8 pass emits");
        CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_G2_CB_COLOR_INFO(0u), &info) &&
              info == (NVMTL_S_028C70_FORMAT_GFX11(NVMTL_G2_V_028C70_COLOR_8_8) |
                       NVMTL_S_028C70_NUMBER_TYPE(NVMTL_G2_V_028C70_NUMBER_UNORM) |
                       NVMTL_S_028C70_COMP_SWAP(NVMTL_V_028C70_SWAP_STD) |
                       NVMTL_S_028C70_BLEND_CLAMP(1u) |
                       NVMTL_S_028C70_SIMPLE_FLOAT(1u)),
              "RG8 CB_COLOR0_INFO: FORMAT COLOR_8_8 + UNORM");
        CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_G2_CB_COLOR_ATTRIB(0u), &attrib) &&
              attrib == NVMTL_S_028C74_FORCE_DST_ALPHA_1_GFX11(1u),
              "RG8 CB_COLOR0_ATTRIB.FORCE_DST_ALPHA_1=1");

        p.color_targets[0] = make_rt(G2_TEST_RT0_VA, 64u, 64u, NVMTL_G2_COLOR_FMT_RGBA16_FLOAT,
                                     NVMTL_G2_BLEND_OPAQUE);
        nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
        CHECK(nvmtl_g2_emit_pass(&ib, &p, &elig) == NVMTL_G2_OK, "RGBA16F pass emits");
        CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_G2_CB_COLOR_INFO(0u), &info) &&
              info == (NVMTL_S_028C70_FORMAT_GFX11(NVMTL_G2_V_028C70_COLOR_16_16_16_16) |
                       NVMTL_S_028C70_NUMBER_TYPE(NVMTL_G2_V_028C70_NUMBER_FLOAT) |
                       NVMTL_S_028C70_COMP_SWAP(NVMTL_V_028C70_SWAP_STD) |
                       NVMTL_S_028C70_BLEND_CLAMP(0u) |
                       NVMTL_S_028C70_SIMPLE_FLOAT(1u) |
                       NVMTL_G2_S_028C70_ROUND_MODE(1u)),
              "RGBA16F CB_COLOR0_INFO: FORMAT 16_16_16_16 + FLOAT + ROUND_MODE");
    }

    /* Depth16Unorm: classify, DB_Z_INFO Z_16, DB_STENCIL_INFO, 4x rejected. */
    {
        nvmtl_g2_draw_t d = make_base_3d_draw(1u, 0, NVMTL_G2_INDEX_NONE);
        nvmtl_g2_pass_desc_t p = make_base_3d_pass(&d, 1u, NVMTL_G2_DEPTH_FMT_D16);
        p.fence_va = 0ull;
        elig = nvmtl_g2_classify_pass(&p);
        CHECK(elig.eligible && elig.needs_depth == 1 && elig.needs_stencil == 0,
              "W14 Depth16Unorm eligible depth-only");
        nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
        CHECK(nvmtl_g2_emit_pass(&ib, &p, &elig) == NVMTL_G2_OK, "W14 Depth16Unorm pass emits");
        uint32_t zinfo = 0u, sinfo = 0u;
        CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_R_028040_DB_Z_INFO, &zinfo) &&
              zinfo == (NVMTL_G2_S_028040_FORMAT(NVMTL_G2_V_028040_Z_16) |
                        NVMTL_G2_S_028040_NUM_SAMPLES(0u) |
                        NVMTL_G2_S_028040_SW_MODE(NVMTL_G2_ADDR_SW_64KB_Z_X) |
                        NVMTL_G2_S_028040_ITERATE_256(1u)),
              "W14 Depth16Unorm DB_Z_INFO = Z_16 + SW_64KB_Z_X + ITERATE_256");
        CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_R_028044_DB_STENCIL_INFO, &sinfo) &&
              sinfo == NVMTL_G2_S_028044_ITERATE_256(1u),
              "W14 Depth16Unorm DB_STENCIL_INFO invalid + ITERATE_256");

        p.sample_count = 4u;
        p.color_targets[0].sample_count = 4u;
        elig = nvmtl_g2_classify_pass(&p);
        CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_MSAA_UNSUPPORTED) != 0u,
              "W14 Depth16Unorm 4x MSAA rejected fail-closed");
    }

    /* Wave 14C fix #1: 4x MSAA (with or without resolve) is rejected fail-closed with 0 dwords.
     * G2's linear SW_LINEAR color path cannot host GFX11's FMASK-free tiled MSAA surface. */
    {
        nvmtl_g2_draw_t md = make_base_3d_draw(1u, 0, NVMTL_G2_INDEX_NONE);
        nvmtl_g2_pass_desc_t mp4 = make_base_3d_pass(&md, 1u, NVMTL_G2_DEPTH_FMT_NONE);
        mp4.fence_va = 0ull;
        mp4.fence_seq = 0ull;
        mp4.sample_count = 4u;
        mp4.color_targets[0].sample_count = 4u;
        nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
        elig = nvmtl_g2_classify_pass(&mp4);
        CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_MSAA_UNSUPPORTED) != 0u &&
              nvmtl_g2_emit_pass(&ib, &mp4, &elig) == NVMTL_G2_ERR_INELIGIBLE && ib.ndw == 0u,
              "W14C 4x MSAA main pass rejected fail-closed with 0 dwords");
        mp4.color_targets[0].has_resolve = 1;
        mp4.color_targets[0].resolve_gpu_va = G2_TEST_RT1_VA;
        mp4.color_targets[0].resolve_width = 64u;
        mp4.color_targets[0].resolve_height = 64u;
        mp4.color_targets[0].resolve_pitch_bytes = 256u;
        mp4.color_targets[0].resolve_format = mp4.color_targets[0].format;
        nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
        elig = nvmtl_g2_classify_pass(&mp4);
        CHECK(!elig.eligible &&
              (elig.reject_mask & NVMTL_G2_REJECT_MSAA_UNSUPPORTED) != 0u &&
              (elig.reject_mask & NVMTL_G2_REJECT_RESOLVE) != 0u &&
              nvmtl_g2_emit_pass(&ib, &mp4, &elig) == NVMTL_G2_ERR_INELIGIBLE && ib.ndw == 0u,
              "W14C 4x MSAA resolve rejected fail-closed with 0 dwords (MSAA + RESOLVE bits)");
    }

    /* 1x pass + inter-pass barrier + 1x continuation pass in one IB (generic emitter primitives
     * retained for future tiled-MSAA work; G2 runtime never emits 4x MSAA or a resolve suffix). */
    {
        nvmtl_g2_draw_t md = make_base_3d_draw(1u, 0, NVMTL_G2_INDEX_NONE);
        nvmtl_g2_pass_desc_t mp = make_base_3d_pass(&md, 1u, NVMTL_G2_DEPTH_FMT_NONE);
        mp.fence_va = 0ull;
        mp.fence_seq = 0ull;
        mp.sample_count = 1u;
        mp.color_targets[0].sample_count = 1u;
        mp.color_targets[0].has_resolve = 0;

        nvmtl_gfx11_ib_init(&ib, storage, sizeof(storage) / sizeof(storage[0]));
        CHECK(nvmtl_g2_emit_pass(&ib, &mp, &elig) == NVMTL_G2_OK && elig.eligible &&
              elig.sample_count == 1u && !elig.needs_msaa && !elig.needs_resolve,
              "W14C 1x main pass emits before continuation barrier");
        const size_t main_ndw = ib.ndw;

        CHECK(nvmtl_g2_emit_interpass_barrier(&ib, 0, 64u, 64u) == NVMTL_G2_OK,
              "W14C inter-pass barrier emits after 1x pass");
        /* Scan barrier packets: PWS release CB flush, full-invalidation ACQUIRE_MEM, cold reset. */
        int saw_barrier_rel = 0, saw_barrier_inv = 0;
        for (size_t i = main_ndw; i + 8u < ib.ndw; i++) {
            if (ib.buf[i] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u)) {
                const uint32_t w1 = ib.buf[i + 1u];
                if ((w1 & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) != 0u &&
                    (w1 & 0x3Fu) == NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_DATA_TS &&
                    ib.buf[i + 2u] == 0u && ib.buf[i + 3u] == 0u && ib.buf[i + 7u] == 0u)
                    saw_barrier_rel = 1;
            }
            if (ib.buf[i] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_ACQUIRE_MEM, 7u)) {
                const uint32_t gcr = ib.buf[i + 7u];
                const uint32_t want = NVMTL_GFX11_S_587_SEQ(NVMTL_GFX11_V_587_SEQ_FORWARD) |
                                      NVMTL_G2_S_587_GLI_INV(NVMTL_G2_V_587_GLI_ALL) |
                                      NVMTL_GFX11_S_587_GLK_INV(1u) |
                                      NVMTL_GFX11_S_587_GLV_INV(1u) |
                                      NVMTL_GFX11_S_587_GL1_INV(1u) |
                                      NVMTL_GFX11_S_587_GL2_INV(1u);
                if ((gcr & want) == want) saw_barrier_inv = 1;
            }
        }
        CHECK(saw_barrier_rel, "W14 barrier emits PWS CB flush RELEASE_MEM with w2..w7=0");
        CHECK(saw_barrier_inv, "W14 barrier emits TCP/GL1/GL2/GLK/GLI invalidation ACQUIRE_MEM");
        uint32_t v = 0u;
        CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_R_0283D0_PA_SC_VRS_OVERRIDE_CNTL, &v) && v == 0u &&
              find_reg_write(ib.buf, ib.ndw, NVMTL_R_03098C_GE_VRS_RATE, &v) && v == 0u &&
              find_reg_write(ib.buf, ib.ndw, NVMTL_R_028800_DB_DEPTH_CONTROL, &v) && v == 0u &&
              find_reg_write(ib.buf, ib.ndw, NVMTL_R_028040_DB_Z_INFO, &v) && v == 0u &&
              find_reg_write(ib.buf, ib.ndw, NVMTL_R_0286E0_SPI_BARYC_CNTL, &v) && v == 0x00020000u,
              "W14 barrier cold-state reset (VRS/DB_Z/BARYC)");

        /* Resolve continuation pass: 0-buffer export VS, 4-texture 0-sampler PS, 1x RT. */
        nvmtl_g2_draw_t rd = make_base_3d_draw(1u, 0, NVMTL_G2_INDEX_NONE);
        rd.vs.n_buffers = 0u;
        rd.vs.ubo_va = 0ull;
        rd.vs.user_sgpr_count = 4u;
        rd.vs.vs_param_exports = 1u;
        rd.ps.n_buffers = 0u;
        rd.ps.ubo_va = 0ull;
        rd.ps.user_sgpr_count = 2u;
        rd.ps.num_interp = 1u;
        rd.ps.n_ps_input_cntl = 1u;
        rd.ps.ps_input_cntl[0] = 0u;
        rd.ps.spi_shader_col_format = 4u;
        rd.ps.cb_shader_mask = 0xFu;
        rd.ps.spi_baryc_cntl = 0x00020000u;
        rd.vbo_count = 0u;
        rd.ps_uses_textures = 1;

        nvmtl_g2_pass_desc_t rp;
        memset(&rp, 0, sizeof rp);
        rp.color_target_count = 1u;
        rp.color_targets[0] = make_rt(G2_TEST_RT1_VA, 64u, 64u, NVMTL_G2_COLOR_FMT_RGBA8_UNORM,
                                      NVMTL_G2_BLEND_OPAQUE);
        rp.color_targets[0].sample_count = 1u;
        rp.color_targets[0].has_resolve = 0;
        rp.depth_target.format = NVMTL_G2_DEPTH_FMT_NONE;
        rp.sample_count = 1u;
        rp.viewport = mp.viewport;
        rp.has_scissor = 0;
        rp.raster.cull_mode = NVMTL_G2_CULL_NONE;
        rp.raster.front_face = NVMTL_G2_FRONT_FACE_CCW;
        rp.raster.provoking_vtx_last = 0;
        rp.depth_stencil.depth_compare_op = NVMTL_G2_CMP_ALWAYS;
        rp.depth_stencil.front_stencil.compare_op = NVMTL_G2_CMP_ALWAYS;
        rp.depth_stencil.front_stencil.fail_op = NVMTL_G2_STENCIL_OP_KEEP;
        rp.depth_stencil.front_stencil.depth_fail_op = NVMTL_G2_STENCIL_OP_KEEP;
        rp.depth_stencil.front_stencil.pass_op = NVMTL_G2_STENCIL_OP_KEEP;
        rp.depth_stencil.front_stencil.read_mask = 0xFFu;
        rp.depth_stencil.front_stencil.write_mask = 0xFFu;
        rp.depth_stencil.back_stencil = rp.depth_stencil.front_stencil;
        rp.attr_ring_va = G2_TEST_ATTR_RING_VA;
        rp.attr_ring_bytes = G2_TEST_ATTR_RING_BYTES;
        rp.fence_va = 0ull;
        rp.fence_seq = 0ull;
        rp.n_frag_textures = 4u;
        rp.n_frag_samplers = 0u;
        rp.set0_table_va = 0xFFFF800000300000ull;
        rp.is_resolve_pass = 1;
        rp.draw_count = 1u;
        rp.draws = &rd;

        nvmtl_g2_eligibility_t relig;
        memset(&relig, 0, sizeof relig);
        const size_t res_start = ib.ndw;
        const nvmtl_g2_status_t rest = nvmtl_g2_emit_pass_ex(&ib, &rp, &relig, 0);
        CHECK(rest == NVMTL_G2_OK && relig.eligible && relig.sample_count == 1u,
              "W14 resolve continuation pass emits (continuation, no CONTEXT_CONTROL)");
        int res_cc = 0;
        for (size_t i = res_start; i < ib.ndw; ) {
            const uint32_t hdr = ib.buf[i];
            const uint32_t op = (hdr >> 8) & 0xFFu;
            const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
            const uint32_t pay = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
            if (op == NVMTL_GFX11_PKT3_CONTEXT_CONTROL) res_cc = 1;
            i += 1u + pay;
        }
        CHECK(res_cc == 0, "W14 resolve continuation emits no second PKT3_CONTEXT_CONTROL");

        /* Whole combined IB validates with exactly one CONTEXT_CONTROL and 1x state on both draws. */
        nvmtl_g2_validate_info_t vinfo;
        const nvmtl_g2_status_t vst = nvmtl_g2_validate_ib_ex(ib.buf, ib.ndw, 0, 1, &vinfo);
        if (vst != NVMTL_G2_OK) fprintf(stderr, "W14C combined validate: %s\n", vinfo.error_reason ? vinfo.error_reason : "?");
        CHECK(vst == NVMTL_G2_OK && vinfo.draw_packet_count == 2u &&
              vinfo.saw_msaa_4x == 0 && vinfo.saw_msaa_1x_state == 1 &&
              vinfo.sample_count == 1u && vinfo.saw_context_control == 1,
              "W14C combined 1x main + barrier + 1x continuation IB passes core validator");

        /* Resolve draw uses CB0=resolve target, NUM_FRAGMENTS=0, USER_DATA_PS[0:1]=Set-0 table. */
        uint32_t last_cb0 = 0u, ps_ud0 = 0u, ps_ud1 = 0u;
        for (size_t i = 0u; i + 2u < ib.ndw; i++) {
            if (ib.buf[i] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 2u) &&
                ib.buf[i + 1u] == NVMTL_GFX11_CTX_IDX(NVMTL_G2_CB_COLOR_BASE(0u)))
                last_cb0 = ib.buf[i + 2u];
        }
        CHECK(last_cb0 == (uint32_t)((G2_TEST_RT1_VA >> 8) & 0xFFFFFFFFull),
              "W14 resolve draw CB_COLOR0_BASE = resolve target");
        CHECK(find_reg_write(ib.buf + res_start, ib.ndw - res_start, NVMTL_G2_CB_COLOR_ATTRIB(0u), &v) &&
              (v & 3u) == 0u, "W14 resolve CB_COLOR0_ATTRIB NUM_FRAGMENTS=0 (1x)");
        CHECK(find_reg_write(ib.buf + res_start, ib.ndw - res_start,
                             NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0, &ps_ud0) &&
              find_reg_write(ib.buf + res_start, ib.ndw - res_start,
                             NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 4u, &ps_ud1) &&
              ps_ud0 == (uint32_t)(rp.set0_table_va & 0xFFFFFFFFull) &&
              ps_ud1 == (uint32_t)(rp.set0_table_va >> 32),
              "W14 resolve PS USER_DATA_PS[0:1] = resolve Set-0 T# table BDA");

        /* Validator rejects any 4x MSAA state (defence-in-depth for the 1x-only G2 IB contract). */
        {
            uint32_t bad_ib[8192];
            memcpy(bad_ib, ib.buf, ib.ndw * sizeof(uint32_t));
            size_t dw = 0u;
            CHECK(find_reg_value_dw(bad_ib, ib.ndw, NVMTL_R_028BE0_PA_SC_AA_CONFIG, &dw),
                  "W14C found PA_SC_AA_CONFIG value dword");
            bad_ib[dw] = 0x2020C002u; /* PA_SC_AA_CONFIG 4x MSAA */
            nvmtl_g2_validate_info_t bvi;
            CHECK(nvmtl_g2_validate_ib_ex(bad_ib, ib.ndw, 0, 1, &bvi) == NVMTL_G2_ERR_VALIDATE &&
                  bvi.error_reason && strstr(bvi.error_reason, "4x MSAA") != NULL,
                  "W14C validator rejects tampered 4x MSAA PA_SC_AA_CONFIG");
            memcpy(bad_ib, ib.buf, ib.ndw * sizeof(uint32_t));
            CHECK(find_reg_value_dw(bad_ib, ib.ndw, NVMTL_R_028BF8_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0, &dw),
                  "W14C found sample-loc value dword");
            bad_ib[dw] = 0x622AE6AEu; /* standard 4x sample locations */
            CHECK(nvmtl_g2_validate_ib_ex(bad_ib, ib.ndw, 0, 1, &bvi) == NVMTL_G2_ERR_VALIDATE &&
                  bvi.error_reason && strstr(bvi.error_reason, "4x MSAA") != NULL,
                  "W14C validator rejects tampered 4x MSAA sample locations");
            memcpy(bad_ib, ib.buf, ib.ndw * sizeof(uint32_t));
            CHECK(find_reg_value_dw(bad_ib, ib.ndw, NVMTL_G2_CB_COLOR_ATTRIB(0u), &dw),
                  "W14C found CB_COLOR0_ATTRIB value dword");
            bad_ib[dw] = NVMTL_S_028C74_NUM_FRAGMENTS_GFX11(2u);
            CHECK(nvmtl_g2_validate_ib_ex(bad_ib, ib.ndw, 0, 1, &bvi) == NVMTL_G2_ERR_VALIDATE &&
                  bvi.error_reason && strstr(bvi.error_reason, "NUM_FRAGMENTS") != NULL,
                  "W14C validator rejects tampered 4x CB_COLOR0_ATTRIB.NUM_FRAGMENTS");
        }

        /* Fail-closed resolve shape boundaries. */
        nvmtl_g2_pass_desc_t bad = rp;
        bad.n_frag_textures = 1u;
        elig = nvmtl_g2_classify_pass(&bad);
        CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_RESOLVE) != 0u,
              "W14 resolve pass with !=4 textures rejected");
        bad = rp;
        bad.n_frag_samplers = 1u;
        elig = nvmtl_g2_classify_pass(&bad);
        CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_RESOLVE) != 0u,
              "W14 resolve pass with a sampler rejected");
        bad = rp;
        bad.sample_count = 4u;
        elig = nvmtl_g2_classify_pass(&bad);
        CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_RESOLVE) != 0u,
              "W14 resolve pass with 4x sample count rejected");
        bad = rp;
        bad.depth_target.format = NVMTL_G2_DEPTH_FMT_D16;
        bad.depth_target.z_gpu_va = G2_TEST_DEPTH_VA;
        bad.depth_target.width = 64u;
        bad.depth_target.height = 64u;
        bad.depth_target.z_sw_mode = NVMTL_G2_ADDR_SW_64KB_Z_X;
        elig = nvmtl_g2_classify_pass(&bad);
        CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_RESOLVE) != 0u,
              "W14 resolve pass with depth attachment rejected");
    }
}

/* Helper: collect every value written to target_reg across the IB in emission order. */
static uint32_t collect_reg_writes(const uint32_t *ib, size_t ndw, uint32_t target_reg,
                                   uint32_t *vals, uint32_t max)
{
    uint32_t n = 0u;
    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (pos + 1u + payload > ndw) break;
        uint32_t space_base = 0u;
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) space_base = NVMTL_GFX11_CONTEXT_REG_BASE;
        else if (op == NVMTL_GFX11_PKT3_SET_SH_REG) space_base = NVMTL_GFX11_SH_REG_BASE;
        else if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG || op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX)
            space_base = NVMTL_GFX11_UCONFIG_REG_BASE;
        if (space_base != 0u && payload >= 2u) {
            const uint32_t base = space_base + ((ib[pos + 1u] & 0xFFFFu) << 2);
            for (uint32_t i = 0u; i < payload - 1u; i++) {
                if (base + i * 4u == target_reg && n < max) vals[n++] = ib[pos + 2u + i];
            }
        }
        pos += 1u + payload;
    }
    return n;
}

/* ---- Wave 18A (Item 270): SPI_SHADER_POS_FORMAT emission (initial + per-draw pipeline switch) --------------- */

static void test_wave18a_pos_format_emit(void)
{
    uint32_t storage[2048];
    nvmtl_gfx11_ib ib;
    nvmtl_g2_eligibility_t elig;
    uint32_t vals[8];
    uint32_t v = 0u;

    /* Initial emission: legacy descriptor without the field keeps POS0_4COMP; compiled value emitted verbatim. */
    nvmtl_g2_draw_t d0 = make_base_3d_draw(1u, 0, NVMTL_G2_INDEX_NONE);
    nvmtl_g2_pass_desc_t p0 = make_base_3d_pass(&d0, 1u, NVMTL_G2_DEPTH_FMT_NONE);
    nvmtl_gfx11_ib_init(&ib, storage, sizeof storage / sizeof storage[0]);
    CHECK(nvmtl_g2_emit_pass(&ib, &p0, &elig) == NVMTL_G2_OK, "W18A default pass emits");
    CHECK(collect_reg_writes(ib.buf, ib.ndw, NVMTL_R_02870C_SPI_SHADER_POS_FORMAT, vals, 8u) == 1u &&
          vals[0] == 0x00000004u,
          "W18A initial SPI_SHADER_POS_FORMAT defaults to POS0=4COMP (0x04)");

    nvmtl_g2_draw_t dp = d0;
    dp.vs.spi_shader_pos_format = 0x00000044u;
    dp.vs.pa_cl_vs_out_cntl = 0x01210000u;
    nvmtl_g2_pass_desc_t pp = make_base_3d_pass(&dp, 1u, NVMTL_G2_DEPTH_FMT_NONE);
    nvmtl_gfx11_ib_init(&ib, storage, sizeof storage / sizeof storage[0]);
    CHECK(nvmtl_g2_emit_pass(&ib, &pp, &elig) == NVMTL_G2_OK, "W18A point-size pass emits");
    CHECK(collect_reg_writes(ib.buf, ib.ndw, NVMTL_R_02870C_SPI_SHADER_POS_FORMAT, vals, 8u) == 1u &&
          vals[0] == 0x00000044u,
          "W18A compiled SPI_SHADER_POS_FORMAT 0x44 (POS0|POS1=4COMP) is emitted");
    CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_R_02881C_PA_CL_VS_OUT_CNTL, &v) && v == 0x01210000u,
          "W18A point-size pass still emits compiled PA_CL_VS_OUT_CNTL");

    /* Per-draw switch: 0x04 -> 0x44 -> 0x04 across three draws with draw state present. */
    nvmtl_g2_draw_t sw[3];
    sw[0] = make_base_3d_draw(1u, 0, NVMTL_G2_INDEX_NONE);
    sw[0].vs.spi_shader_pos_format = 0x00000004u;
    sw[1] = sw[0];
    sw[1].vs.spi_shader_pos_format = 0x00000044u;
    sw[1].vs.pa_cl_vs_out_cntl = 0x01210000u;
    sw[2] = sw[0];
    nvmtl_g2_pass_desc_t ps = make_base_3d_pass(&sw[0], 1u, NVMTL_G2_DEPTH_FMT_NONE);
    ps.draw_count = 3u;
    ps.draws = sw;
    for (uint32_t i = 0u; i < 3u; i++) {
        nvmtl_g2_draw_state_t st;
        memset(&st, 0, sizeof st);
        st.viewport = ps.viewport;
        st.has_scissor = ps.has_scissor;
        st.scissor = ps.scissor;
        st.raster = ps.raster;
        st.depth_stencil = ps.depth_stencil;
        for (uint32_t m = 0u; m < NVMTL_G2_MAX_COLOR_TARGETS; m++) {
            if (m < ps.color_target_count) {
                st.blend[m] = ps.color_targets[m].blend;
                st.write_mask[m] = ps.color_targets[m].write_mask;
                st.has_blend_state[m] = ps.color_targets[m].has_blend_state;
                if (st.has_blend_state[m]) st.blend_state[m] = ps.color_targets[m].blend_state;
            } else {
                st.blend[m] = NVMTL_G2_BLEND_OPAQUE;
            }
        }
        sw[i].has_draw_state = 1;
        sw[i].state = st;
    }
    nvmtl_gfx11_ib_init(&ib, storage, sizeof storage / sizeof storage[0]);
    CHECK(nvmtl_g2_emit_pass(&ib, &ps, &elig) == NVMTL_G2_OK,
          "W18A multi-draw pipeline-switch pass emits and self-validates");
    CHECK(collect_reg_writes(ib.buf, ib.ndw, NVMTL_R_02870C_SPI_SHADER_POS_FORMAT, vals, 8u) == 3u &&
          vals[0] == 0x00000004u && vals[1] == 0x00000044u && vals[2] == 0x00000004u,
          "W18A per-draw SPI_SHADER_POS_FORMAT switches 0x04 -> 0x44 -> 0x04 across draws");
}

/* ---- Wave 18B W18B-NM1 (Item 272): Per-Draw PS Set-0 Descriptor Table VA Overrides ----------------------------- */

static void test_wave18b_per_draw_ps_desc_table(void)
{
    uint32_t storage[8192];
    nvmtl_gfx11_ib ib;
    nvmtl_g2_eligibility_t elig;
    nvmtl_g2_validate_info_t vinfo;

    CHECK(NVMTL_G2_DRAW_HAS_PS_DESC_TABLE == 1, "W18B shared contract NVMTL_G2_DRAW_HAS_PS_DESC_TABLE == 1");

    const uint64_t tbl_base = 0xFFFF800000300000ull; /* 64B-aligned high-window Set-0 table */
    const uint32_t n_draws = 7u;
    nvmtl_g2_draw_t draws[7];
    for (uint32_t i = 0u; i < n_draws; i++) {
        draws[i] = make_base_3d_draw(1u, 0, NVMTL_G2_INDEX_NONE);
        draws[i].ps.n_buffers = 0u;
        draws[i].ps.ubo_va = 0ull;
        draws[i].ps.user_sgpr_count = 2u; /* one PS Set-0 descriptor-table SGPR pair */
        draws[i].ps_uses_textures = 1;
        draws[i].ps_desc_table_va = tbl_base + (uint64_t)i * 64ull;
        draws[i].ps_desc_table_dirty = 0u;
    }
    /* Draw 4 reuses Draw 3's VA but forces a dirty re-emit (dirty flag path). */
    draws[4].ps_desc_table_va = draws[3].ps_desc_table_va;
    draws[4].ps_desc_table_dirty = 1u;

    nvmtl_g2_pass_desc_t p = make_base_3d_pass(&draws[0], 1u, NVMTL_G2_DEPTH_FMT_NONE);
    p.draw_count = n_draws;
    p.draws = draws;
    p.n_frag_textures = 7u;
    p.n_frag_samplers = 0u;
    p.set0_table_va = tbl_base;

    elig = nvmtl_g2_classify_pass(&p);
    CHECK(elig.eligible && elig.reject_mask == 0u, "W18B 7-draw per-draw Set-0 pass is eligible");

    nvmtl_gfx11_ib_init(&ib, storage, sizeof storage / sizeof storage[0]);
    CHECK(nvmtl_g2_emit_pass(&ib, &p, &elig) == NVMTL_G2_OK, "W18B 7-draw per-draw Set-0 pass emits");
    CHECK(nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vinfo) == NVMTL_G2_OK,
          "W18B G2 IB validator accepts per-draw PS Set-0 SGPR updates");

    /* Walk the emitted IB: record the effective PS Set-0 table VA in force at each draw. */
    uint64_t seen_va[16];
    uint32_t seen_n = 0u;
    uint32_t cur_lo = 0u, cur_hi = 0u;
    int have_pair = 0;
    size_t pos = 0u;
    while (pos < ib.ndw) {
        const uint32_t hdr = ib.buf[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t pay = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (pay > ib.ndw - pos - 1u) break;
        if (op == NVMTL_GFX11_PKT3_SET_SH_REG && pay >= 2u) {
            const uint32_t base = NVMTL_GFX11_SH_REG_BASE + ((ib.buf[pos + 1u] & 0xFFFFu) << 2);
            const uint32_t nv = pay - 1u;
            for (uint32_t i = 0u; i < nv; i++) {
                const uint32_t r = base + i * 4u;
                const uint32_t v = ib.buf[pos + 2u + i];
                if (r == NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0) { cur_lo = v; have_pair = 1; }
                else if (r == NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 4u) cur_hi = v;
            }
        } else if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO || op == NVMTL_G2_PKT3_DRAW_INDEX_2) {
            if (have_pair && seen_n < 16u)
                seen_va[seen_n++] = ((uint64_t)cur_hi << 32) | (uint64_t)cur_lo;
        }
        pos += 1u + pay;
    }
    CHECK(seen_n == n_draws, "W18B emitted 7 draws with PS Set-0 table pairs");
    uint32_t ok = 0u;
    for (uint32_t i = 0u; i < n_draws && i < seen_n; i++) {
        if (seen_va[i] == draws[i].ps_desc_table_va) ok++;
    }
    CHECK(ok == n_draws, "W18B each of the 7 draws emits its exact per-draw Set-0 table VA");

    /* Zero-initialized override inherits pass->set0_table_va (100% backward compatible). */
    nvmtl_g2_draw_t d_inh = make_base_3d_draw(1u, 0, NVMTL_G2_INDEX_NONE);
    d_inh.ps.n_buffers = 0u;
    d_inh.ps.ubo_va = 0ull;
    d_inh.ps.user_sgpr_count = 2u;
    d_inh.ps_uses_textures = 1;
    d_inh.ps_desc_table_va = 0ull;
    d_inh.ps_desc_table_dirty = 0u;
    nvmtl_g2_pass_desc_t p_inh = make_base_3d_pass(&d_inh, 1u, NVMTL_G2_DEPTH_FMT_NONE);
    p_inh.n_frag_textures = 1u;
    p_inh.set0_table_va = tbl_base + 0x1000ull;
    nvmtl_gfx11_ib_init(&ib, storage, sizeof storage / sizeof storage[0]);
    CHECK(nvmtl_g2_emit_pass(&ib, &p_inh, &elig) == NVMTL_G2_OK, "W18B inherit pass emits");
    uint32_t lo_v = 0u, hi_v = 0u;
    CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0, &lo_v) &&
          find_reg_write(ib.buf, ib.ndw, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 4u, &hi_v) &&
          lo_v == (uint32_t)(p_inh.set0_table_va & 0xFFFFFFFFull) &&
          hi_v == (uint32_t)(p_inh.set0_table_va >> 32),
          "W18B zero per-draw table inherits pass->set0_table_va (backward compatible)");

    /* PS buffer BDA + Set-0 table layout: override emits the pair at SPI_SHADER_USER_DATA_PS_0 + 2*4. */
    nvmtl_g2_draw_t d_buf = make_base_3d_draw(1u, 0, NVMTL_G2_INDEX_NONE);
    d_buf.ps.n_buffers = 1u;
    d_buf.ps.buffer_vas[0] = G2_TEST_PS_UBO_VA;
    d_buf.ps.ubo_va = G2_TEST_PS_UBO_VA;
    d_buf.ps.user_sgpr_count = 4u; /* 1 buffer BDA + 1 Set-0 table pair */
    d_buf.ps_uses_textures = 1;
    d_buf.ps_desc_table_va = tbl_base + 0x200ull;
    d_buf.ps_desc_table_dirty = 1u;
    nvmtl_g2_pass_desc_t p_buf = make_base_3d_pass(&d_buf, 1u, NVMTL_G2_DEPTH_FMT_NONE);
    p_buf.n_frag_textures = 1u;
    p_buf.set0_table_va = tbl_base;
    nvmtl_gfx11_ib_init(&ib, storage, sizeof storage / sizeof storage[0]);
    CHECK(nvmtl_g2_emit_pass(&ib, &p_buf, &elig) == NVMTL_G2_OK,
          "W18B 1-buffer + per-draw Set-0 table pass emits");
    {
        uint32_t buf_lo = 0u, tbl_lo = 0u, tbl_hi = 0u;
        CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0, &buf_lo) &&
              buf_lo == (uint32_t)(G2_TEST_PS_UBO_VA & 0xFFFFFFFFull),
              "W18B PS buffer BDA remains at USER_DATA_PS_0");
        CHECK(find_reg_write(ib.buf, ib.ndw, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 8u, &tbl_lo) &&
              find_reg_write(ib.buf, ib.ndw, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 12u, &tbl_hi) &&
              tbl_lo == (uint32_t)((tbl_base + 0x200ull) & 0xFFFFFFFFull) &&
              tbl_hi == (uint32_t)((tbl_base + 0x200ull) >> 32),
              "W18B per-draw Set-0 table pair emitted at USER_DATA_PS_0 + 2*4 (after buffer BDA)");
    }

    /* Negative: misaligned per-draw VA rejected by classifier + emitter (fail closed). */
    nvmtl_g2_draw_t d_bad = d_inh;
    d_bad.ps_desc_table_va = tbl_base + 32ull; /* 32B misaligned */
    nvmtl_g2_pass_desc_t p_bad = make_base_3d_pass(&d_bad, 1u, NVMTL_G2_DEPTH_FMT_NONE);
    p_bad.n_frag_textures = 1u;
    p_bad.set0_table_va = tbl_base;
    elig = nvmtl_g2_classify_pass(&p_bad);
    CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_TEXTURE_DESC) != 0u,
          "W18B classifier rejects 32B-misaligned per-draw ps_desc_table_va");
    nvmtl_gfx11_ib_init(&ib, storage, sizeof storage / sizeof storage[0]);
    CHECK(nvmtl_g2_emit_pass(&ib, &p_bad, &elig) != NVMTL_G2_OK,
          "W18B emitter refuses misaligned per-draw ps_desc_table_va");

    /* Negative: dirty zero table VA (no per-draw and no pass-level table) rejected. */
    nvmtl_g2_draw_t d_zero = d_inh;
    d_zero.ps_desc_table_va = 0ull;
    d_zero.ps_desc_table_dirty = 1u;
    nvmtl_g2_pass_desc_t p_zero = make_base_3d_pass(&d_zero, 1u, NVMTL_G2_DEPTH_FMT_NONE);
    p_zero.n_frag_textures = 0u;
    p_zero.set0_table_va = 0ull;
    elig = nvmtl_g2_classify_pass(&p_zero);
    CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_TEXTURE_DESC) != 0u,
          "W18B classifier rejects dirty zero PS Set-0 table VA");

    /* Negative: IB validator rejects a tampered zero PS Set-0 table pair. Wave 18B integration:
     * misaligned per-draw table VAs stay fail-closed in the metadata-aware classifier + emitter
     * (asserted above); the raw IB validator cannot distinguish a textured PS's trailing Set-0
     * pair from a non-textured PS's trailing buffer BDA, which is only 4B aligned. */
    nvmtl_gfx11_ib_init(&ib, storage, sizeof storage / sizeof storage[0]);
    CHECK(nvmtl_g2_emit_pass(&ib, &p, &elig) == NVMTL_G2_OK, "W18B baseline 7-draw pass re-emits");
    {
        uint32_t *copy = (uint32_t *)malloc(ib.ndw * sizeof(uint32_t));
        CHECK(copy != NULL, "W18B validator tamper buffer allocated");
        if (copy) {
            memcpy(copy, ib.buf, ib.ndw * sizeof(uint32_t));
            size_t lo_dw = 0u, hi_dw = 0u;
            const int have_lo = find_reg_value_dw(copy, ib.ndw, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0, &lo_dw);
            const int have_hi = find_reg_value_dw(copy, ib.ndw, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 4u, &hi_dw);
            CHECK(have_lo && have_hi, "W18B located PS Set-0 table pair for tamper");
            if (have_lo) {
                copy[lo_dw] = 0u;
                if (have_hi) copy[hi_dw] = 0u;
                CHECK(nvmtl_g2_validate_ib(copy, ib.ndw, 1, &vinfo) == NVMTL_G2_ERR_VALIDATE &&
                      vinfo.error_reason && strstr(vinfo.error_reason, "is zero") != NULL,
                      "W18B G2 validator rejects zero PS Set-0 table VA");
            }
            free(copy);
        }
    }

    /* Wave 18B integration regression: a non-textured PS with a 4B-aligned (not 64B-aligned)
     * high-window buffer BDA validates; the trailing PS user-data pair is a buffer BDA, not a
     * Set-0 table, so the 64B table-alignment rule must not falsely reject it. */
    {
        const uint64_t ps_buf_va = 0xFFFF800000310004ull; /* 4B aligned, not 64B aligned */
        nvmtl_g2_draw_t d_nt = make_base_3d_draw(1u, 0, NVMTL_G2_INDEX_NONE);
        d_nt.ps.n_buffers = 1u;
        d_nt.ps.buffer_vas[0] = ps_buf_va;
        d_nt.ps.ubo_va = ps_buf_va;
        d_nt.ps.user_sgpr_count = 2u;
        d_nt.ps_uses_textures = 0;
        nvmtl_g2_pass_desc_t p_nt = make_base_3d_pass(&d_nt, 1u, NVMTL_G2_DEPTH_FMT_NONE);
        p_nt.n_frag_textures = 0u;
        p_nt.set0_table_va = 0ull;
        elig = nvmtl_g2_classify_pass(&p_nt);
        CHECK(elig.eligible && elig.reject_mask == 0u,
              "W18B non-textured PS 4B-aligned high-window buffer BDA is eligible");
        nvmtl_gfx11_ib_init(&ib, storage, sizeof storage / sizeof storage[0]);
        CHECK(nvmtl_g2_emit_pass(&ib, &p_nt, &elig) == NVMTL_G2_OK,
              "W18B non-textured PS 4B-aligned high-window buffer BDA emits and self-validates");
    }
}

/* Patch every value dword of a register inside an IB; returns the number of writes patched. */
static int patch_all_reg_values(uint32_t *ib, size_t ndw, uint32_t target_reg, uint32_t new_val)
{
    size_t pos = 0u;
    int n = 0;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (pos + 1u + payload > ndw) break;
        uint32_t space_base = 0u;
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) space_base = NVMTL_GFX11_CONTEXT_REG_BASE;
        else if (op == NVMTL_GFX11_PKT3_SET_SH_REG) space_base = NVMTL_GFX11_SH_REG_BASE;
        else if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG || op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX)
            space_base = NVMTL_GFX11_UCONFIG_REG_BASE;
        if (space_base != 0u && payload >= 2u) {
            const uint32_t base_reg = space_base + ((ib[pos + 1u] & 0xFFFFu) << 2);
            for (uint32_t i = 0u; i < payload - 1u; i++) {
                if (base_reg + i * 4u == target_reg) { ib[pos + 2u + i] = new_val; n++; }
            }
        }
        pos += 1u + payload;
    }
    return n;
}

/* Wave 18C W18C-NM2 (Item 273): GFX11 1x SPI_BARYC_CNTL whitelist {0x00000000, 0x00020000}. */
static void test_wave18c_spi_baryc_whitelist(void)
{
    uint32_t storage[4096];
    uint32_t work[4096];
    nvmtl_gfx11_ib ib;
    nvmtl_g2_validate_info_t vinfo;

    /* Raw IB validator: both whitelist values accepted and recorded. */
    static const uint32_t good[] = { 0x00000000u, 0x00020000u };
    for (size_t i = 0u; i < sizeof good / sizeof good[0]; i++) {
        nvmtl_g2_draw_t d = make_base_3d_draw(1u, 0, NVMTL_G2_INDEX_NONE);
        d.ps.spi_baryc_cntl = good[i];
        if (good[i] == 0x00000000u) {
            d.ps.spi_ps_input_ena = 0x00000F02u;
            d.ps.spi_ps_input_addr = 0x00000F02u;
        }
        nvmtl_g2_pass_desc_t p = make_base_3d_pass(&d, 1u, NVMTL_G2_DEPTH_FMT_NONE);
        nvmtl_gfx11_ib_init(&ib, storage, sizeof storage / sizeof storage[0]);
        CHECK(nvmtl_g2_emit_pass(&ib, &p, NULL) == NVMTL_G2_OK &&
              nvmtl_g2_validate_ib_ex(ib.buf, ib.ndw, 1, 1, &vinfo) == NVMTL_G2_OK &&
              vinfo.saw_spi_baryc_cntl == 1 && vinfo.spi_baryc_cntl_val == good[i],
              "W18C raw IB validator accepts whitelist SPI_BARYC_CNTL");
    }

    /* Invalid bits: CENTROID (0x10000), reserved (0x30000), POS_FLOAT_ULC (bit 20), FRONT_FACE_ALL_BITS (bit 24). */
    static const uint32_t bad[] = { 0x00010000u, 0x00030000u, 0x00100000u, 0x01000000u, 0x000A0000u };
    {
        nvmtl_g2_draw_t d = make_base_3d_draw(1u, 0, NVMTL_G2_INDEX_NONE);
        d.ps.spi_baryc_cntl = 0x00020000u;
        nvmtl_g2_pass_desc_t p = make_base_3d_pass(&d, 1u, NVMTL_G2_DEPTH_FMT_NONE);
        nvmtl_gfx11_ib_init(&ib, storage, sizeof storage / sizeof storage[0]);
        CHECK(nvmtl_g2_emit_pass(&ib, &p, NULL) == NVMTL_G2_OK &&
              nvmtl_g2_validate_ib_ex(ib.buf, ib.ndw, 1, 1, &vinfo) == NVMTL_G2_OK,
              "W18C baseline pass emits for raw BARYC tamper tests");
        for (size_t i = 0u; i < sizeof bad / sizeof bad[0]; i++) {
            memcpy(work, ib.buf, ib.ndw * sizeof(uint32_t));
            CHECK(patch_all_reg_values(work, ib.ndw, NVMTL_R_0286E0_SPI_BARYC_CNTL, bad[i]) > 0,
                  "W18C patched SPI_BARYC_CNTL value dword");
            CHECK(nvmtl_g2_validate_ib_ex(work, ib.ndw, 1, 1, &vinfo) == NVMTL_G2_ERR_VALIDATE &&
                  vinfo.error_reason &&
                  strstr(vinfo.error_reason, "SPI_BARYC_CNTL not in {0x00000000, 0x00020000}") != NULL,
                  "W18C raw IB validator rejects non-whitelist SPI_BARYC_CNTL");
        }
    }

    /* Multipass validator: accept SAMPLE (0x00020000) and CENTER (0x00000000); reject invalid bits. */
    static const uint32_t mp_vals[2] = { 0x00020000u, 0x00000000u };
    for (size_t i = 0u; i < 2u; i++) {
        nvmtl_g2_draw_t md = make_base_3d_draw(1u, 0, NVMTL_G2_INDEX_NONE);
        md.ps.spi_baryc_cntl = mp_vals[i];
        if (mp_vals[i] == 0x00000000u) {
            md.ps.spi_ps_input_ena = 0x00000F02u;
            md.ps.spi_ps_input_addr = 0x00000F02u;
        }
        nvmtl_g2_pass_desc_t mp = make_base_3d_pass(&md, 1u, NVMTL_G2_DEPTH_FMT_NONE);
        mp.fence_va = 0ull;
        mp.fence_seq = 0ull;
        uint32_t s1[2048], s2[2048], comb[8192];
        nvmtl_gfx11_ib b1, b2, mib;
        nvmtl_gfx11_ib_init(&b1, s1, sizeof s1 / sizeof s1[0]);
        nvmtl_gfx11_ib_init(&b2, s2, sizeof s2 / sizeof s2[0]);
        CHECK(nvmtl_g2_emit_pass(&b1, &mp, NULL) == NVMTL_G2_OK &&
              nvmtl_g2_emit_pass(&b2, &mp, NULL) == NVMTL_G2_OK,
              "W18C multipass pass emits for BARYC whitelist test");
        memcpy(comb, b1.buf, b1.ndw * sizeof(uint32_t));
        nvmtl_gfx11_ib_init(&mib, comb + b1.ndw, sizeof comb / sizeof comb[0] - b1.ndw);
        const nvmtl_g2_status_t bst = nvmtl_g2_emit_interpass_barrier(&mib, 0, 64u, 64u);
        size_t total = b1.ndw + mib.ndw;
        memcpy(comb + total, b2.buf, b2.ndw * sizeof(uint32_t));
        total += b2.ndw;
        nvmtl_g2_multipass_validate_info mvi;
        memset(&mvi, 0, sizeof mvi);
        const nvmtl_g2_status_t mrc = (bst == NVMTL_G2_OK && total <= sizeof comb / sizeof comb[0])
            ? nvmtl_g2_validate_multipass_ib(comb, total, 2u, 0, &mvi) : NVMTL_G2_ERR_VALIDATE;
        if (mrc != NVMTL_G2_OK) fprintf(stderr, "W18C multipass baryc 0x%x failed: %s\n",
                                        mp_vals[i], mvi.error_reason ? mvi.error_reason : "(null)");
        CHECK(bst == NVMTL_G2_OK && mrc == NVMTL_G2_OK && mvi.pass_count == 2u && mvi.draw_count == 2u,
              "W18C multipass validator accepts whitelist SPI_BARYC_CNTL");
        if (i == 0u) {
            /* Tamper every BARYC write to an invalid bit pattern -> multipass validator fails closed. */
            uint32_t tcomb[8192];
            memcpy(tcomb, comb, total * sizeof(uint32_t));
            CHECK(patch_all_reg_values(tcomb, total, NVMTL_R_0286E0_SPI_BARYC_CNTL, 0x00010000u) > 0,
                  "W18C patched multipass SPI_BARYC_CNTL writes");
            nvmtl_g2_multipass_validate_info badvi;
            memset(&badvi, 0, sizeof badvi);
            CHECK(nvmtl_g2_validate_multipass_ib(tcomb, total, 2u, 0, &badvi) != NVMTL_G2_OK &&
                  badvi.error_reason &&
                  strstr(badvi.error_reason, "SPI_BARYC_CNTL not in {0x00000000, 0x00020000}") != NULL,
                  "W18C multipass validator rejects non-whitelist SPI_BARYC_CNTL");
        }
    }
}

int main(void)
{
    test_sw_depth_occlusion();
    test_indexed_3d_mesh_pm4_and_sw();
    test_backface_culling();
    test_mrt_2rt_and_4rt();
    test_cold_state_vrs_high_va_attr_ring_and_scratch();
    test_fail_closed_rejections_and_validator();
    test_stencil_pm4_and_sw();
    test_gfx11_hw_invariants();
    test_wave14_formats_depth16_and_resolve_pm4();
    test_wave18a_pos_format_emit();
    test_wave18b_per_draw_ps_desc_table();
    test_wave18c_spi_baryc_whitelist();

    printf("test_native_render_g2: %d passed, %d failed\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
