/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * test_wave16_nm2_g2_core.c - Wave 16 W16-NM2 offline pure-C core coverage:
 *   - expanded GFX11 vertex-format V# matrix (Float/Half/Short/UChar/UShort/Int/UInt)
 *   - strict sampled T# metadata fail-closed + 2D-array + extra/depth formats + sampler compare
 *   - G0 color-clear format matrix (sRGB, R8, RG8, RGBA16F, RGBA32F) + 32-bit solid PS blob
 *   - LineStrip topology / VGT_GS_OUT_PRIM_TYPE parity
 *
 * Strictly offline: zero GPU submissions, zero IOKit/Vulkan/Metal calls.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_native_render_g1_exec.h"
#include "nvmtl_native_render_g2.h"
#include "nvmtl_pm4_gfx11_render.h"
#include "nvmtl_pm4_gfx11_tex.h"

static int g_pass;
static int g_fail;

#define CHECK(cond, msg)                                                             \
    do {                                                                             \
        if (cond) {                                                                  \
            g_pass++;                                                                \
        } else {                                                                     \
            g_fail++;                                                                \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));        \
        }                                                                            \
    } while (0)

static uint32_t dsel_1c(void)
{
    return NVMTL_G2_S_008F0C_DST_SEL_X(NVMTL_GFX11_SQ_SEL_X) |
           NVMTL_G2_S_008F0C_DST_SEL_Y(NVMTL_GFX11_SQ_SEL_0) |
           NVMTL_G2_S_008F0C_DST_SEL_Z(NVMTL_GFX11_SQ_SEL_0) |
           NVMTL_G2_S_008F0C_DST_SEL_W(NVMTL_GFX11_SQ_SEL_1);
}
static uint32_t dsel_2c(void)
{
    return NVMTL_G2_S_008F0C_DST_SEL_X(NVMTL_GFX11_SQ_SEL_X) |
           NVMTL_G2_S_008F0C_DST_SEL_Y(NVMTL_GFX11_SQ_SEL_Y) |
           NVMTL_G2_S_008F0C_DST_SEL_Z(NVMTL_GFX11_SQ_SEL_0) |
           NVMTL_G2_S_008F0C_DST_SEL_W(NVMTL_GFX11_SQ_SEL_1);
}
static uint32_t dsel_3c(void)
{
    return NVMTL_G2_S_008F0C_DST_SEL_X(NVMTL_GFX11_SQ_SEL_X) |
           NVMTL_G2_S_008F0C_DST_SEL_Y(NVMTL_GFX11_SQ_SEL_Y) |
           NVMTL_G2_S_008F0C_DST_SEL_Z(NVMTL_GFX11_SQ_SEL_Z) |
           NVMTL_G2_S_008F0C_DST_SEL_W(NVMTL_GFX11_SQ_SEL_1);
}
static uint32_t dsel_4c(void)
{
    return NVMTL_G2_S_008F0C_DST_SEL_X(NVMTL_GFX11_SQ_SEL_X) |
           NVMTL_G2_S_008F0C_DST_SEL_Y(NVMTL_GFX11_SQ_SEL_Y) |
           NVMTL_G2_S_008F0C_DST_SEL_Z(NVMTL_GFX11_SQ_SEL_Z) |
           NVMTL_G2_S_008F0C_DST_SEL_W(NVMTL_GFX11_SQ_SEL_W);
}

typedef struct {
    nvmtl_g2_vbo_format_t fmt;
    uint32_t hw;
    uint32_t elem;
    uint32_t dst_sel;
    int raw;
} vfmt_case;

static void test_vbo_format_matrix(void)
{
    static const vfmt_case cases[] = {
        { NVMTL_G2_VBO_FMT_R32_FLOAT,          22u, 4u,  0u /*4C*/, 0 },
        { NVMTL_G2_VBO_FMT_R16G16_FLOAT,       29u, 4u,  0u /*2C*/, 0 },
        { NVMTL_G2_VBO_FMT_R16G16B16_FLOAT,    57u, 6u,  0u /*3C*/, 0 },
        { NVMTL_G2_VBO_FMT_R16G16B16A16_FLOAT, 57u, 8u,  0u /*4C*/, 0 },
        { NVMTL_G2_VBO_FMT_R16G16_SINT,        28u, 4u,  0u, 0 },
        { NVMTL_G2_VBO_FMT_R16G16B16_SINT,     56u, 6u,  0u, 0 },
        { NVMTL_G2_VBO_FMT_R16G16B16A16_SINT,  56u, 8u,  0u, 0 },
        { NVMTL_G2_VBO_FMT_R16G16_SNORM,       24u, 4u,  0u, 0 },
        { NVMTL_G2_VBO_FMT_R16G16B16_SNORM,    52u, 6u,  0u, 0 },
        { NVMTL_G2_VBO_FMT_R16G16B16A16_SNORM, 52u, 8u,  0u, 0 },
        { NVMTL_G2_VBO_FMT_R8G8_UINT,          18u, 2u,  0u, 0 },
        { NVMTL_G2_VBO_FMT_R8G8B8_UINT,        46u, 3u,  0u, 0 },
        { NVMTL_G2_VBO_FMT_R8G8_UNORM,         14u, 2u,  0u, 0 },
        { NVMTL_G2_VBO_FMT_R8G8B8_UNORM,       42u, 3u,  0u, 0 },
        { NVMTL_G2_VBO_FMT_R16G16_UNORM,       23u, 4u,  0u, 0 },
        { NVMTL_G2_VBO_FMT_R16G16B16_UNORM,    51u, 6u,  0u, 0 },
        { NVMTL_G2_VBO_FMT_R16G16B16A16_UNORM, 51u, 8u,  0u, 0 },
        { NVMTL_G2_VBO_FMT_R16G16B16A16_UINT,  55u, 8u,  0u, 0 },
        { NVMTL_G2_VBO_FMT_R16G16B16_UINT,     55u, 6u,  0u, 0 },
        { NVMTL_G2_VBO_FMT_R32G32_SINT,        49u, 8u,  0u, 0 },
        { NVMTL_G2_VBO_FMT_R32G32B32_SINT,     59u, 12u, 0u, 0 },
        { NVMTL_G2_VBO_FMT_R32G32B32A32_SINT,  62u, 16u, 0u, 0 },
        { NVMTL_G2_VBO_FMT_R32G32_UINT,        48u, 8u,  0u, 0 },
        { NVMTL_G2_VBO_FMT_R32G32B32_UINT,     58u, 12u, 0u, 0 },
        { NVMTL_G2_VBO_FMT_R32G32B32A32_UINT,  61u, 16u, 0u, 0 },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const vfmt_case *c = &cases[i];
        nvmtl_g2_vbo_format_desc_t d;
        CHECK(nvmtl_g2_vbo_format_info(c->fmt, &d) == 1 && d.hw_format == c->hw &&
              d.elem_bytes == c->elem && d.dst_sel != 0u && d.is_raw == 0,
              "W16 V# format info decodes hw format / element size / dst_sel");
        nvmtl_g2_vbo_binding_t b;
        memset(&b, 0, sizeof b);
        b.gpu_va = 0xFFFF800001000000ull;
        b.stride_bytes = c->elem < 4u ? 4u : c->elem;
        b.size_bytes = 4096u;
        b.num_records = 16u;
        b.format = c->fmt;
        uint32_t vd[4] = { 0, 0, 0, 0 };
        CHECK(nvmtl_g2_build_vbo_vdesc(&b, vd) == NVMTL_G2_OK &&
              vd[0] == (uint32_t)b.gpu_va && vd[2] == 16u &&
              (vd[3] & NVMTL_G2_S_008F0C_FORMAT_GFX10(0x7Fu)) == NVMTL_G2_S_008F0C_FORMAT_GFX10(c->hw) &&
              (vd[3] & NVMTL_G2_S_008F0C_OOB_SELECT(0x3u)) == NVMTL_G2_S_008F0C_OOB_SELECT(NVMTL_G2_V_008F0C_OOB_STRUCTURED),
              "W16 V# descriptor carries the exact GFX11 format + structured OOB");
    }
    /* Exact dst_sel checks for representative widths. */
    nvmtl_g2_vbo_format_desc_t d;
    CHECK(nvmtl_g2_vbo_format_info(NVMTL_G2_VBO_FMT_R32_FLOAT, &d) && d.dst_sel == dsel_1c(), "Float -> X001 dst_sel");
    CHECK(nvmtl_g2_vbo_format_info(NVMTL_G2_VBO_FMT_R16G16_FLOAT, &d) && d.dst_sel == dsel_2c(), "Half2 -> XY01 dst_sel");
    CHECK(nvmtl_g2_vbo_format_info(NVMTL_G2_VBO_FMT_R16G16B16_FLOAT, &d) && d.dst_sel == dsel_3c(), "Half3 -> XYZ1 dst_sel");
    CHECK(nvmtl_g2_vbo_format_info(NVMTL_G2_VBO_FMT_R16G16B16A16_FLOAT, &d) && d.dst_sel == dsel_4c(), "Half4 -> XYZW dst_sel");
    CHECK(nvmtl_g2_vbo_format_info(NVMTL_G2_VBO_FMT_R8G8B8_UINT, &d) && d.dst_sel == dsel_3c(), "UChar3 -> XYZ1 dst_sel");
    CHECK(nvmtl_g2_vbo_format_info(NVMTL_G2_VBO_FMT_R32G32B32A32_UINT, &d) && d.dst_sel == dsel_4c(), "UInt4 -> XYZW dst_sel");

    /* Existing legacy formats keep exact old encodings. */
    CHECK(nvmtl_g2_vbo_format_info(NVMTL_G2_VBO_FMT_RAW_R32F, &d) && d.is_raw == 1 && d.hw_format == 22u && d.dst_sel == dsel_4c(),
          "RAW_R32F keeps OOB_RAW + XYZW");
    CHECK(nvmtl_g2_vbo_format_info(NVMTL_G2_VBO_FMT_R16G16_UINT, &d) && d.hw_format == 27u && d.dst_sel == dsel_2c(),
          "UShort2 -> 16_16_UINT XY01");
    CHECK(nvmtl_g2_vbo_format_info(NVMTL_G2_VBO_FMT_R8G8B8A8_UNORM, &d) && d.hw_format == 42u && d.dst_sel == dsel_4c(),
          "UChar4Normalized -> 8_8_8_8_UNORM XYZW");
    CHECK(nvmtl_g2_vbo_format_info((nvmtl_g2_vbo_format_t)999, &d) == 0, "unknown V# format refused");

    /* Stride smaller than element size fails closed for structured V#s. */
    nvmtl_g2_vbo_binding_t bad;
    memset(&bad, 0, sizeof bad);
    bad.gpu_va = 0xFFFF800001000000ull;
    bad.stride_bytes = 3u;
    bad.size_bytes = 64u;
    bad.format = NVMTL_G2_VBO_FMT_R16G16B16A16_FLOAT;
    uint32_t vd[4];
    CHECK(nvmtl_g2_build_vbo_vdesc(&bad, vd) == NVMTL_G2_ERR_ARG, "stride < elem_bytes refused");
}

static void test_tex_desc_strict_and_formats(void)
{
    nvmtl_g1_surface_desc s;
    memset(&s, 0, sizeof s);
    s.vmid_b_va = 0xFFFF800000400000ull;
    s.width = 64u;
    s.height = 32u;
    s.row_pitch_bytes = 256u;
    s.alloc_bytes = 256ull * 32ull;
    s.mip_count = 1u;
    s.array_length = 1u;
    s.sample_count = 1u;
    s.format = NVMTL_G1_FMT_BGRA8_UNORM;
    s.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
    s.tex_type = NVMTL_G1_TEX_2D;

    uint32_t t[8];
    CHECK(nvmtl_g1_exec_encode_tex_desc(&s, t) == NVMTL_G1_EXEC_OK, "2D 1-mip 1-sample T# ok");
    CHECK((t[3] & 0xF0000000u) == NVMTL_GFX11_T3_TYPE(NVMTL_GFX11_SQ_RSRC_IMG_2D), "2D TYPE=9");

    /* 2D array: TYPE=13 and DEPTH=layers-1. */
    nvmtl_g1_surface_desc a = s;
    a.tex_type = NVMTL_G1_TEX_2D_ARRAY;
    a.array_length = 4u;
    a.alloc_bytes = 256ull * 32ull * 4ull;
    memset(t, 0xAA, sizeof t);
    CHECK(nvmtl_g1_exec_encode_tex_desc(&a, t) == NVMTL_G1_EXEC_OK, "2D-array T# ok");
    CHECK((t[3] & 0xF0000000u) == NVMTL_GFX11_T3_TYPE(NVMTL_GFX11_SQ_RSRC_IMG_2D_ARRAY) &&
          (t[4] & 0x1FFFu) == 3u, "2D-array TYPE=13 DEPTH=layers-1");

    /* Strict metadata fail-closed (previously silently ignored). */
    nvmtl_g1_surface_desc b = s;
    uint32_t sentinel[8];
    memset(sentinel, 0x5A, sizeof sentinel);
    b.mip_count = 2u;
    memcpy(t, sentinel, sizeof t);
    CHECK(nvmtl_g1_exec_encode_tex_desc(&b, t) == NVMTL_G1_EXEC_ERR_TEX_DESC &&
          memcmp(t, sentinel, sizeof t) == 0, "mip_count > 1 fails closed, out untouched");
    b = s; b.sample_count = 4u;
    CHECK(nvmtl_g1_exec_encode_tex_desc(&b, t) == NVMTL_G1_EXEC_ERR_TEX_DESC, "sample_count > 1 fails closed");
    b = s; b.array_length = 2u; b.tex_type = NVMTL_G1_TEX_2D;
    CHECK(nvmtl_g1_exec_encode_tex_desc(&b, t) == NVMTL_G1_EXEC_ERR_TEX_DESC, "array_length > 1 on 2D fails closed");
    b = s; b.tex_type = NVMTL_G1_TEX_2D_MS;
    CHECK(nvmtl_g1_exec_encode_tex_desc(&b, t) == NVMTL_G1_EXEC_ERR_TEX_DESC, "2D_MS tex_type fails closed");
    b = s; b.tex_type = NVMTL_G1_TEX_3D;
    CHECK(nvmtl_g1_exec_encode_tex_desc(&b, t) == NVMTL_G1_EXEC_ERR_TEX_DESC, "3D tex_type fails closed");
    b = s; b.tex_type = NVMTL_G1_TEX_CUBE;
    CHECK(nvmtl_g1_exec_encode_tex_desc(&b, t) == NVMTL_G1_EXEC_ERR_TEX_DESC, "CUBE tex_type fails closed");
    b = s; b.tex_type = NVMTL_G1_TEX_1D;
    CHECK(nvmtl_g1_exec_encode_tex_desc(&b, t) == NVMTL_G1_EXEC_ERR_TEX_DESC, "1D tex_type fails closed");
    b = a; b.array_length = NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS + 1u;
    CHECK(nvmtl_g1_exec_encode_tex_desc(&b, t) == NVMTL_G1_EXEC_ERR_TEX_DESC, "array_length > 8192 fails closed");
    b = a; b.row_pitch_bytes = 512u; /* non-canonical for 64x BGRA8 (canonical 256) */
    b.alloc_bytes = 512ull * 32ull * 4ull;
    CHECK(nvmtl_g1_exec_encode_tex_desc(&b, t) == NVMTL_G1_EXEC_ERR_TEX_DESC, "2D-array non-canonical pitch fails closed");

    /* Extended explicit-format T# builder: extra sampled + depth formats. */
    static const struct { nvmtl_gfx11_tex_format fmt; uint32_t img_fmt; uint32_t bpp; } fmts[] = {
        { NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT, 63u, 16u },
        { NVMTL_GFX11_TEX_FMT_R16_FLOAT,    13u, 2u },
        { NVMTL_GFX11_TEX_FMT_RG16_FLOAT,   29u, 4u },
        { NVMTL_GFX11_TEX_FMT_R32_FLOAT,    22u, 4u },
        { NVMTL_GFX11_TEX_FMT_BGRA8_SRGB,   66u, 4u },
        { NVMTL_GFX11_TEX_FMT_RGBA8_SRGB,   66u, 4u },
        { NVMTL_GFX11_TEX_FMT_BGR10A2_UNORM, 36u, 4u },
        { NVMTL_GFX11_TEX_FMT_D32_FLOAT,    22u, 4u },
        { NVMTL_GFX11_TEX_FMT_D16_UNORM,    7u,  2u },
    };
    for (size_t i = 0; i < sizeof(fmts) / sizeof(fmts[0]); i++) {
        nvmtl_g1_exec_tex_desc_ex e;
        memset(&e, 0, sizeof e);
        const uint32_t pitch = (64u * fmts[i].bpp + 255u) & ~255u;
        e.vmid_b_va = 0xFFFF800000400000ull;
        e.width = 64u;
        e.height = 32u;
        e.row_pitch_bytes = (fmts[i].fmt == NVMTL_GFX11_TEX_FMT_D32_FLOAT ||
                             fmts[i].fmt == NVMTL_GFX11_TEX_FMT_D16_UNORM) ? 0u : pitch;
        e.alloc_bytes = (uint64_t)pitch * 32ull;
        e.mip_count = 1u;
        e.array_length = 1u;
        e.sample_count = 1u;
        e.tex_type = NVMTL_G1_TEX_2D;
        e.format = fmts[i].fmt;
        CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&e, t) == NVMTL_G1_EXEC_OK &&
              ((t[1] >> 20) & 0x1FFu) == fmts[i].img_fmt,
              "extended T# format encodes exact GFX11 image format");
    }
    /* Depth arrays / non-canonical depth pitch fail closed. */
    nvmtl_g1_exec_tex_desc_ex de;
    memset(&de, 0, sizeof de);
    de.vmid_b_va = 0xFFFF800000400000ull;
    de.width = 64u; de.height = 32u; de.alloc_bytes = 8192ull;
    de.mip_count = 1u; de.array_length = 1u; de.sample_count = 1u;
    de.tex_type = NVMTL_G1_TEX_2D_ARRAY; de.format = NVMTL_GFX11_TEX_FMT_D32_FLOAT;
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&de, t) == NVMTL_G1_EXEC_ERR_TEX_DESC, "depth 2D-array refused");
    de.tex_type = NVMTL_G1_TEX_2D; de.row_pitch_bytes = 512u;
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&de, t) == NVMTL_G1_EXEC_ERR_TEX_DESC, "depth non-canonical pitch refused");
    de.row_pitch_bytes = 0u; de.mip_count = 2u;
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&de, t) == NVMTL_G1_EXEC_ERR_TEX_DESC, "depth mip_count > 1 refused");
}

/* Wave 18A-3 (Item 270): GFX11 sampled tiled-depth (SW_64KB_Z_X, SW_MODE=24) T#. Pins the exact SQ_IMG_RSRC
 * WORD0..7 layout, DB producer constant parity, and the strict fail-closed boundary of the explicit tiled-depth
 * entry point, plus confirmation that the linear-only encode_tex_desc_ex still rejects tiled surfaces. */
static void test_wave18a_tiled_depth_tsharp(void)
{
    /* DB_Z_INFO / backing-plan constants must agree with the sampled T# encoder contract. */
    CHECK(NVMTL_GFX11_SW_64KB_Z_X == 24u && NVMTL_G2_ADDR_SW_64KB_Z_X == 24u &&
              NVMTL_G1_EXEC_DEPTH_SW_64KB_Z_X == 24u,
          "W18A-3 SW_64KB_Z_X == 24 across DB/T#/G1 contracts");
    CHECK(NVMTL_GFX11_TEX_TILED_VA_ALIGN == 0x10000u &&
              NVMTL_G2_DEPTH_BASE_ALIGN == NVMTL_GFX11_TEX_TILED_VA_ALIGN,
          "W18A-3 tiled T# VA alignment == 64 KiB DB depth base alignment");

    const uint64_t va = 0xFFFF800000400000ull;
    static const struct {
        nvmtl_gfx11_tex_format fmt;
        uint32_t width;
        uint32_t height;
        uint64_t bytes;
        uint32_t word1;
        uint32_t word2;
    } cases[] = {
        { NVMTL_GFX11_TEX_FMT_D32_FLOAT, 64u, 64u, 65536ull, 0xC1600080u, 0x000FC00Fu },
        { NVMTL_GFX11_TEX_FMT_D16_UNORM, 64u, 64u, 65536ull, 0xC0700080u, 0x000FC00Fu },
        { NVMTL_GFX11_TEX_FMT_D32_FLOAT, 65u, 65u, 65536ull, 0x01600080u, 0x00100010u },
        { NVMTL_GFX11_TEX_FMT_D16_UNORM, 65u, 65u, 65536ull, 0x00700080u, 0x00100010u },
        { NVMTL_GFX11_TEX_FMT_D32_FLOAT, 256u, 128u, 131072ull, 0xC1600080u, 0x001FC03Fu },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        nvmtl_g1_exec_tiled_depth_tex_desc_ex t;
        memset(&t, 0, sizeof t);
        t.vmid_b_va = va;
        t.alloc_bytes = cases[i].bytes;
        t.width = cases[i].width;
        t.height = cases[i].height;
        t.mip_count = 1u;
        t.array_length = 1u;
        t.sample_count = 1u;
        t.tex_type = (uint32_t)NVMTL_G1_TEX_2D;
        t.format = cases[i].fmt;
        t.depth_surface.sw_mode = 24u;
        t.depth_surface.pipe_bank_xor = 0u;
        t.depth_surface.db_iterate_256 = 1u;
        uint32_t w[8];
        memset(w, 0xCC, sizeof w);
        const uint32_t expect[8] = {
            0x00004000u, cases[i].word1, cases[i].word2, 0x91800204u, 0u, 0x00400000u, 0u, 0u
        };
        CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&t, w) == NVMTL_G1_EXEC_OK &&
                  memcmp(w, expect, sizeof expect) == 0,
              "W18A-3 exact SW_64KB_Z_X D32F/D16 WORD0..7");
        CHECK(((w[3] >> 20) & 0x1Fu) == 24u && ((w[3] >> 28) & 0xFu) == 9u &&
                  (w[3] & 0x7u) == 4u && ((w[3] >> 9) & 7u) == 1u &&
                  w[4] == 0u && w[6] == 0u && w[7] == 0u,
              "W18A-3 tiled depth T# SW_MODE=24 TYPE=2D DST_SEL=X,0,0,1 WORD4/6/7=0");
    }

    /* Fail-closed matrix. */
    nvmtl_g1_exec_tiled_depth_tex_desc_ex base;
    memset(&base, 0, sizeof base);
    base.vmid_b_va = va;
    base.alloc_bytes = 65536ull;
    base.width = 64u;
    base.height = 64u;
    base.mip_count = 1u;
    base.array_length = 1u;
    base.sample_count = 1u;
    base.tex_type = (uint32_t)NVMTL_G1_TEX_2D;
    base.format = NVMTL_GFX11_TEX_FMT_D32_FLOAT;
    base.depth_surface.sw_mode = 24u;
    base.depth_surface.db_iterate_256 = 1u;

    uint32_t w[8];
    uint32_t sentinel[8];
    memset(sentinel, 0x5A, sizeof sentinel);
    nvmtl_g1_exec_tiled_depth_tex_desc_ex b;

    b = base; b.format = NVMTL_GFX11_TEX_FMT_R32_FLOAT;
    memcpy(w, sentinel, sizeof w);
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC &&
              memcmp(w, sentinel, sizeof w) == 0,
          "W18A-3 non-depth format refused, out untouched");
    b = base; b.format = NVMTL_GFX11_TEX_FMT_RGBA8_UNORM;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "W18A-3 color format refused");
    b = base; b.depth_surface.sw_mode = 0u;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "W18A-3 sw_mode 0 refused");
    b = base; b.depth_surface.sw_mode = 28u;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "W18A-3 sw_mode 28 refused");
    b = base; b.vmid_b_va = va + 0x1000ull;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "W18A-3 misaligned VA refused");
    b = base; b.alloc_bytes = 65535ull;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "W18A-3 insufficient alloc_bytes refused");
    b = base; b.mip_count = 2u;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "W18A-3 mip > 1 refused");
    b = base; b.array_length = 2u;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "W18A-3 array > 1 refused");
    b = base; b.sample_count = 4u;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "W18A-3 MSAA > 1 refused");
    b = base; b.depth_surface.db_iterate_256 = 0u;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "W18A-3 db_iterate_256 != 1 refused");
    b = base; b.depth_surface.pipe_bank_xor = 4u;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "W18A-3 nonzero pipe_bank_xor refused");

    /* Linear-only encode_tex_desc_ex keeps rejecting tiled surfaces (color and depth). */
    nvmtl_g1_exec_tex_desc_ex ex;
    memset(&ex, 0, sizeof ex);
    ex.vmid_b_va = va;
    ex.width = 64u; ex.height = 64u;
    ex.row_pitch_bytes = 256u;
    ex.alloc_bytes = 256ull * 64ull;
    ex.mip_count = 1u; ex.array_length = 1u; ex.sample_count = 1u;
    ex.tex_type = (uint32_t)NVMTL_G1_TEX_2D;
    ex.format = NVMTL_GFX11_TEX_FMT_RGBA8_UNORM;
    ex.tiling = (uint32_t)NVMTL_G1_TILING_LINEAR_BUFFER;
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&ex, w) == NVMTL_G1_EXEC_OK &&
              ((w[3] >> 20) & 0x1Fu) == 0u,
          "W18A-3 linear color ex accepted with SW_MODE=0");
    ex.tiling = (uint32_t)NVMTL_G1_TILING_OPTIMAL_TILED;
    memcpy(w, sentinel, sizeof w);
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&ex, w) == NVMTL_G1_EXEC_ERR_TEX_DESC &&
              memcmp(w, sentinel, sizeof w) == 0,
          "W18A-3 tiled color surface still refused by linear-only ex");
    ex.format = NVMTL_GFX11_TEX_FMT_D32_FLOAT;
    ex.row_pitch_bytes = 0u;
    ex.alloc_bytes = 65536ull;
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&ex, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "W18A-3 tiled depth refused by linear-only ex");
    ex.tiling = (uint32_t)NVMTL_G1_TILING_LINEAR_IOSURFACE;
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&ex, w) == NVMTL_G1_EXEC_OK &&
              ((w[3] >> 20) & 0x1Fu) == 0u,
          "W18A-3 linear depth ex still accepted with SW_MODE=0");
}

static void test_sampler_compare(void)
{
    nvmtl_g1_sampler_desc sp;
    memset(&sp, 0, sizeof sp);
    sp.min_filter = NVMTL_G1_FILTER_LINEAR;
    sp.mag_filter = NVMTL_G1_FILTER_LINEAR;
    sp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    sp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    sp.max_anisotropy = 1u;
    sp.compare_enable = 0;

    uint32_t s[4];
    CHECK(nvmtl_g1_exec_encode_sampler_desc(&sp, s) == NVMTL_G1_EXEC_OK &&
          ((s[0] >> 12) & 7u) == 0u, "non-compare sampler S# has DEPTH_COMPARE_FUNC=0");

    sp.compare_enable = 1;
    CHECK(nvmtl_g1_exec_encode_sampler_desc(&sp, s) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "compare_enable without compare function fails closed");
    for (uint32_t cmp = 1u; cmp <= 7u; cmp++) {
        memset(s, 0, sizeof s);
        CHECK(nvmtl_g1_exec_encode_sampler_desc_ex(&sp, cmp, s) == NVMTL_G1_EXEC_OK &&
              ((s[0] >> 12) & 7u) == cmp, "compare sampler S# encodes DEPTH_COMPARE_FUNC");
    }
    CHECK(nvmtl_g1_exec_encode_sampler_desc_ex(&sp, 0u, s) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "compare_enable with func 0 refused");
    sp.compare_enable = 0;
    CHECK(nvmtl_g1_exec_encode_sampler_desc_ex(&sp, 3u, s) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "non-compare sampler with non-zero compare func refused");
}

static int find_ctx_reg(const uint32_t *ib, size_t ndw, uint32_t reg, uint32_t *out)
{
    size_t pos = 0;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (payload > ndw - pos - 1u) return -1;
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) {
            const uint32_t base = NVMTL_GFX11_CONTEXT_REG_BASE + ((ib[pos + 1u] & 0xFFFFu) << 2);
            for (uint32_t i = 0; i + 1u < payload; i++) {
                if (base + i * 4u == reg) { *out = ib[pos + 2u + i]; return 0; }
            }
        }
        pos += 1u + payload;
    }
    return -1;
}

static void test_g0_clear_formats_and_32abgr(void)
{
    nvmtl_gfx11_ref_shader vs, ps16, ps32;
    nvmtl_gfx11_get_ref_fullscreen_ngg_vs(&vs);
    nvmtl_gfx11_get_ref_solid_ps(&ps16);
    nvmtl_gfx11_get_ref_solid_ps_32abgr(&ps32);
    CHECK(ps16.ndw == 12u && ps16.spi_shader_col_format == 4u, "FP16 solid PS shape unchanged");
    CHECK(ps32.ndw == 12u && ps32.exec_bytes == 28u && ps32.spi_shader_col_format == 9u &&
          ps32.dwords[0] == 0x7E000300u && ps32.dwords[1] == 0x7E020301u &&
          ps32.dwords[2] == 0x7E040302u && ps32.dwords[3] == 0x7E060303u &&
          ps32.dwords[4] == 0xF800080Fu && ps32.dwords[5] == 0x03020100u &&
          ps32.dwords[6] == NVMTL_GFX11_S_ENDPGM && ps32.dwords[11] == NVMTL_GFX11_S_CODE_END,
          "32-bit FP32 solid PS: 4x v_mov_b32 + exp mrt0 32_ABGR + s_endpgm + s_code_end pad");

    const uint64_t vs_va = 0x0000000100010000ull;
    const uint64_t ps_va = 0x0000000100020000ull;
    const float rgba[4] = { 0.1f, 0.2f, 0.3f, 1.0f };

    static const struct {
        nvmtl_gfx11_rt_format fmt;
        uint32_t bpp;
        uint32_t cb_fmt;
        uint32_t num_type;
        uint32_t swap;
        uint32_t clamp;
        uint32_t round;
        uint32_t force_a1;
        uint32_t sx_dc;
        uint32_t sx_eps;
        uint32_t spi;
    } cases[] = {
        { NVMTL_GFX11_RT_RGBA8_UNORM,  4u, 10u, 0u, 0u, 1u, 0u, 0u, 5u, 6u, 4u },
        { NVMTL_GFX11_RT_BGRA8_UNORM,  4u, 10u, 0u, 1u, 1u, 0u, 0u, 5u, 6u, 4u },
        { NVMTL_GFX11_RT_RGBA8_SRGB,   4u, 10u, 6u, 0u, 1u, 0u, 0u, 5u, 0u, 4u },
        { NVMTL_GFX11_RT_BGRA8_SRGB,   4u, 10u, 6u, 1u, 1u, 0u, 0u, 5u, 0u, 4u },
        { NVMTL_GFX11_RT_R8_UNORM,     1u, 1u,  0u, 0u, 1u, 0u, 1u, 5u, 6u, 4u },
        { NVMTL_GFX11_RT_RG8_UNORM,    2u, 3u,  0u, 0u, 1u, 0u, 1u, 5u, 6u, 4u },
        { NVMTL_GFX11_RT_RGBA16_FLOAT, 8u, 12u, 7u, 0u, 0u, 1u, 0u, 0u, 0u, 4u },
        { NVMTL_GFX11_RT_RGBA32_FLOAT, 16u, 14u, 7u, 0u, 0u, 1u, 0u, 0u, 0u, 9u },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        nvmtl_gfx11_rt_desc rt;
        memset(&rt, 0, sizeof rt);
        rt.gpu_va = 0xFFFF800000200000ull;
        rt.width = 64u;
        rt.height = 32u;
        rt.pitch_bytes = ((64u * cases[i].bpp + 255u) & ~255u);
        rt.format = cases[i].fmt;
        nvmtl_gfx11_render_draw_desc dd;
        CHECK(nvmtl_gfx11_init_solid_fullscreen_draw_ex(&dd, &rt, NVMTL_GFX11_BLEND_OPAQUE,
                                                        vs_va, ps_va, rgba, cases[i].spi) ==
              NVMTL_GFX11_RENDER_OK, "G0 solid draw descriptor accepts format");
        CHECK(dd.spi_shader_col_format == cases[i].spi, "G0 draw carries selected SPI export format");

        uint32_t ibbuf[2048];
        nvmtl_gfx11_ib ib;
        nvmtl_gfx11_ib_init(&ib, ibbuf, sizeof(ibbuf) / sizeof(ibbuf[0]));
        CHECK(nvmtl_gfx11_encode_render_ib(&ib, &dd) == NVMTL_GFX11_RENDER_OK, "G0 clear IB encodes");
        nvmtl_gfx11_validate_info vi;
        CHECK(nvmtl_pm4_gfx11_render_validate_ib(ib.buf, ib.ndw, &vi) == NVMTL_GFX11_RENDER_OK,
              "G0 clear IB passes validator");
        uint32_t v = 0u;
        const uint32_t exp_info = NVMTL_S_028C70_FORMAT_GFX11(cases[i].cb_fmt) |
                                  NVMTL_S_028C70_NUMBER_TYPE(cases[i].num_type) |
                                  NVMTL_S_028C70_COMP_SWAP(cases[i].swap) |
                                  NVMTL_S_028C70_BLEND_CLAMP(cases[i].clamp) |
                                  NVMTL_S_028C70_SIMPLE_FLOAT(1u) |
                                  NVMTL_S_028C70_ROUND_MODE(cases[i].round);
        CHECK(find_ctx_reg(ib.buf, ib.ndw, NVMTL_R_028C70_CB_COLOR0_INFO, &v) == 0 && v == exp_info,
              "G0 CB_COLOR0_INFO matches format (incl. NUMBER_SRGB / NUMBER_FLOAT)");
        CHECK(find_ctx_reg(ib.buf, ib.ndw, NVMTL_R_028C74_CB_COLOR0_ATTRIB, &v) == 0 &&
              v == NVMTL_S_028C74_FORCE_DST_ALPHA_1_GFX11(cases[i].force_a1),
              "G0 CB_COLOR0_ATTRIB FORCE_DST_ALPHA_1 parity");
        CHECK(find_ctx_reg(ib.buf, ib.ndw, NVMTL_R_028754_SX_PS_DOWNCONVERT, &v) == 0 &&
              (v & 0xFu) == cases[i].sx_dc, "G0 SX_PS_DOWNCONVERT parity");
        CHECK(find_ctx_reg(ib.buf, ib.ndw, NVMTL_R_028758_SX_BLEND_OPT_EPSILON, &v) == 0 &&
              (v & 0xFu) == cases[i].sx_eps, "G0 SX_BLEND_OPT_EPSILON parity (0 for sRGB/float)");
    }
    /* Format/export mismatches fail closed. */
    nvmtl_gfx11_rt_desc rt32;
    memset(&rt32, 0, sizeof rt32);
    rt32.gpu_va = 0xFFFF800000200000ull; rt32.width = 16u; rt32.height = 16u;
    rt32.pitch_bytes = 256u; rt32.format = NVMTL_GFX11_RT_RGBA32_FLOAT;
    nvmtl_gfx11_render_draw_desc dd;
    CHECK(nvmtl_gfx11_init_solid_fullscreen_draw_ex(&dd, &rt32, NVMTL_GFX11_BLEND_OPAQUE, vs_va, ps_va, rgba, 4u) ==
          NVMTL_GFX11_RENDER_ERR_SHADER_META, "RGBA32F with FP16_ABGR export refused");
    nvmtl_gfx11_rt_desc rt8 = rt32;
    rt8.format = NVMTL_GFX11_RT_RGBA8_UNORM; rt8.pitch_bytes = 256u;
    CHECK(nvmtl_gfx11_init_solid_fullscreen_draw_ex(&dd, &rt8, NVMTL_GFX11_BLEND_OPAQUE, vs_va, ps_va, rgba, 9u) ==
          NVMTL_GFX11_RENDER_ERR_SHADER_META, "8-bit RT with 32_ABGR export refused");
}

static void test_linestrip_and_outprim(void)
{
    /* Minimal G2 pass with 1 draw, topology LineStrip. */
    nvmtl_g2_pass_desc_t p;
    memset(&p, 0, sizeof p);
    p.color_target_count = 1u;
    p.sample_count = 1u;
    p.color_targets[0].gpu_va = 0xFFFF800000200000ull;
    p.color_targets[0].width = 64u;
    p.color_targets[0].height = 64u;
    p.color_targets[0].pitch_bytes = 256u;
    p.color_targets[0].format = NVMTL_G2_COLOR_FMT_RGBA8_UNORM;
    p.color_targets[0].blend = NVMTL_G2_BLEND_OPAQUE;
    p.color_targets[0].write_mask = 0xFu;
    p.color_targets[0].sample_count = 1u;
    p.viewport.x = 0.0f; p.viewport.y = 0.0f; p.viewport.width = 64.0f; p.viewport.height = 64.0f;
    p.viewport.min_depth = 0.0f; p.viewport.max_depth = 1.0f;
    p.attr_ring_va = 0xFFFF800000100000ull;
    p.attr_ring_bytes = NVMTL_G2_ATTR_RING_DEFAULT_BYTES;
    p.draw_count = 1u;
    nvmtl_g2_draw_t d;
    memset(&d, 0, sizeof d);
    d.vs.isa_va = 0x0000000100010000ull;
    d.vs.wave_size = 32u;
    d.vs.rsrc1 = 0x082C0003u; d.vs.rsrc2 = 0x0000000Cu; d.vs.rsrc3 = 0x003FFFFFu; d.vs.rsrc4 = 0x03800001u;
    d.vs.user_sgpr_count = 2u;
    d.vs.n_buffers = 1u;
    d.vs.buffer_vas[0] = 0xFFFF800000300000ull;
    d.vs.vs_param_exports = 1u;
    d.ps.isa_va = 0x0000000100020000ull;
    d.ps.wave_size = 32u;
    d.ps.rsrc1 = 0x002C0001u; d.ps.rsrc2 = 0x00000004u; d.ps.rsrc3 = 0x007F003Fu; d.ps.rsrc4 = 0x00020000u;
    d.ps.spi_ps_input_ena = 2u; d.ps.spi_ps_input_addr = 2u;
    d.ps.spi_shader_col_format = 4u; d.ps.cb_shader_mask = 0x0Fu;
    d.ps.spi_baryc_cntl = 0x00020000u;
    d.ps.db_shader_control = 0x10u;
    d.ps.user_sgpr_count = 0u;
    d.prim_type = NVMTL_G2_PRIM_LINESTRIP;
    d.index_type = NVMTL_G2_INDEX_NONE;
    d.vertex_or_index_count = 2u;
    d.instance_count = 1u;
    p.draws = &d;
    nvmtl_g2_eligibility_t elig = nvmtl_g2_classify_pass(&p);
    CHECK(elig.eligible, "LineStrip pass classified eligible");
    uint32_t ibbuf[4096];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, ibbuf, sizeof(ibbuf) / sizeof(ibbuf[0]));
    nvmtl_g2_eligibility_t e2;
    CHECK(nvmtl_g2_emit_pass(&ib, &p, &e2) == NVMTL_G2_OK, "LineStrip pass emits");
    nvmtl_g2_validate_info_t vi;
    CHECK(nvmtl_g2_validate_ib(ib.buf, ib.ndw, 0, &vi) == NVMTL_G2_OK, "LineStrip pass validates");
    /* VGT_PRIMITIVE_TYPE=LINESTRIP(3), VGT_GS_OUT_PRIM_TYPE=LINESTRIP(1). */
    int saw_pt = 0, saw_out = 0;
    for (size_t i = 0; i < ib.ndw; ) {
        const uint32_t hdr = ib.buf[i];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG || op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX) {
            const uint32_t base = NVMTL_GFX11_UCONFIG_REG_BASE + ((ib.buf[i + 1u] & 0xFFFFu) << 2);
            for (uint32_t k = 0; k + 1u < payload; k++) {
                if (base + k * 4u == NVMTL_R_030908_VGT_PRIMITIVE_TYPE &&
                    ib.buf[i + 2u + k] == NVMTL_G2_V_008958_DI_PT_LINESTRIP) saw_pt = 1;
                if (base + k * 4u == NVMTL_R_030998_VGT_GS_OUT_PRIM_TYPE &&
                    ib.buf[i + 2u + k] == NVMTL_S_030998_OUTPRIM_TYPE(NVMTL_G2_V_030998_LINESTRIP)) saw_out = 1;
            }
        }
        i += 1u + payload;
    }
    CHECK(saw_pt && saw_out, "LineStrip emits VGT_PRIMITIVE_TYPE=LINESTRIP and VGT_GS_OUT_PRIM_TYPE=LINESTRIP");
    /* Point/Line topologies select POINTLIST / LINESTRIP outprim. */
    d.prim_type = NVMTL_G2_PRIM_POINTLIST;
    nvmtl_gfx11_ib_init(&ib, ibbuf, sizeof(ibbuf) / sizeof(ibbuf[0]));
    CHECK(nvmtl_g2_emit_pass(&ib, &p, &e2) == NVMTL_G2_OK, "PointList emits");
    uint32_t outv = 0u;
    for (size_t i = 0; i < ib.ndw; ) {
        const uint32_t hdr = ib.buf[i];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG) {
            const uint32_t base = NVMTL_GFX11_UCONFIG_REG_BASE + ((ib.buf[i + 1u] & 0xFFFFu) << 2);
            for (uint32_t k = 0; k + 1u < payload; k++)
                if (base + k * 4u == NVMTL_R_030998_VGT_GS_OUT_PRIM_TYPE) outv = ib.buf[i + 2u + k];
        }
        i += 1u + payload;
    }
    CHECK(outv == NVMTL_S_030998_OUTPRIM_TYPE(NVMTL_G2_V_030998_POINTLIST), "PointList emits POINTLIST outprim");
}

int main(void)
{
    test_vbo_format_matrix();
    test_tex_desc_strict_and_formats();
    test_wave18a_tiled_depth_tsharp();
    test_sampler_compare();
    test_g0_clear_formats_and_32abgr();
    test_linestrip_and_outprim();
    printf("test_wave16_nm2_g2_core: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
