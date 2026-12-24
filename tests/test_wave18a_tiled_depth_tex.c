/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * tests/test_wave18a_tiled_depth_tex.c - Wave 18A-3 (Item 270) offline unit suite for the GFX11
 * sampled tiled-depth (`SW_64KB_Z_X`, SW_MODE=24) T# encoder and G1 exec entry point.
 *
 * Verified against Mesa (read-only external reference tree):
 *   - ac_descriptors.c ac_build_gfx10_texture_descriptor / ac_set_mutable_tex_desc_fields
 *   - gfx11addrlib.cpp ComputeSurfaceInfoMacroTiled / HwlComputePipeBankXor
 *   - core/addrlib2.cpp ComputeThinBlockDimension (64 KiB thin 2D block: D32F 128x128, D16 256x128)
 *   - addrtypes.h:251 ADDR_SW_64KB_Z_X = 24
 *
 * Strictly offline: zero GPU submissions, zero IOKit/Vulkan/Metal calls.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nvmtl_native_render_g1_exec.h"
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

/* 64 KiB-aligned high-window VMID B VA: 0xFFFF800000400000 & VA_MASK = 0x800000400000. */
#define T_VA        0xFFFF800000400000ull
#define T_VA_WORD0  0x00004000u /* (va >> 8) & 0xFFFFFFFF */
#define T_BASE_HI   0x80u       /* (va >> 40) & 0xFF */
#define T_DSEL_1C   0x00000204u /* DST_SEL X=4, Y=0, Z=0, W=1 */
#define T_SWMODE_24 0x01800000u /* 24 << 20 */
#define T_TYPE_2D   0x90000000u /* 9 << 28 */
#define T_W3_BASE   (T_DSEL_1C | T_SWMODE_24 | T_TYPE_2D)
#define T_W5        0x00400000u /* PERF_MOD = 4 << 20 */
#define T_FMT_D32F  (22u << 20)
#define T_FMT_D16   (7u << 20)

typedef struct {
    nvmtl_gfx11_tex_format fmt;
    uint32_t width;
    uint32_t height;
    uint32_t block_w;
    uint32_t block_h;
    uint32_t pitch_elements;
    uint32_t height_elements;
    uint64_t required_bytes;
    uint32_t word1;
    uint32_t word2;
} tiled_case;

/* Expected WORD0..7 literals are derived by hand from the GFX11 SQ_IMG_RSRC_WORD layout (Mesa
 * ac_descriptors.c:506-566) and intentionally do NOT use the encoder's own macros. */
static const tiled_case k_cases[] = {
    /* D32F 64x64: w_m1=h_m1=63 (WIDTH_LO=3, WIDTH_HI=0xF, HEIGHT=0x3F<<14). */
    { NVMTL_GFX11_TEX_FMT_D32_FLOAT, 64u, 64u, 128u, 128u, 128u, 128u, 65536ull,
      T_BASE_HI | T_FMT_D32F | 0xC0000000u, 0x000FC00Fu },
    /* D16 64x64. */
    { NVMTL_GFX11_TEX_FMT_D16_UNORM, 64u, 64u, 256u, 128u, 256u, 128u, 65536ull,
      T_BASE_HI | T_FMT_D16 | 0xC0000000u, 0x000FC00Fu },
    /* D32F 128x128: w_m1=h_m1=127 (WIDTH_LO=3, WIDTH_HI=0x1F, HEIGHT=0x1F<<14=0x7C000). */
    { NVMTL_GFX11_TEX_FMT_D32_FLOAT, 128u, 128u, 128u, 128u, 128u, 128u, 65536ull,
      T_BASE_HI | T_FMT_D32F | 0xC0000000u, 0x001FC01Fu },
    /* D16 128x128. */
    { NVMTL_GFX11_TEX_FMT_D16_UNORM, 128u, 128u, 256u, 128u, 256u, 128u, 65536ull,
      T_BASE_HI | T_FMT_D16 | 0xC0000000u, 0x001FC01Fu },
    /* D32F 256x128: w_m1=255 (WIDTH_LO=3, WIDTH_HI=0x3F), h_m1=127. */
    { NVMTL_GFX11_TEX_FMT_D32_FLOAT, 256u, 128u, 128u, 128u, 256u, 128u, 131072ull,
      T_BASE_HI | T_FMT_D32F | 0xC0000000u, 0x001FC03Fu },
    /* D16 256x128. */
    { NVMTL_GFX11_TEX_FMT_D16_UNORM, 256u, 128u, 256u, 128u, 256u, 128u, 65536ull,
      T_BASE_HI | T_FMT_D16 | 0xC0000000u, 0x001FC03Fu },
    /* D32F 65x65 (non-tile-multiple): w_m1=h_m1=64 (WIDTH_LO=0, WIDTH_HI=0x10, HEIGHT=0x10<<14). */
    { NVMTL_GFX11_TEX_FMT_D32_FLOAT, 65u, 65u, 128u, 128u, 128u, 128u, 65536ull,
      T_BASE_HI | T_FMT_D32F, 0x00100010u },
    /* D16 65x65 (non-tile-multiple): padded to 256x128 elements = 64 KiB. */
    { NVMTL_GFX11_TEX_FMT_D16_UNORM, 65u, 65u, 256u, 128u, 256u, 128u, 65536ull,
      T_BASE_HI | T_FMT_D16, 0x00100010u },
};

static void test_geometry_and_required_bytes(void)
{
    CHECK(NVMTL_GFX11_SW_64KB_Z_X == 24u, "ADDR_SW_64KB_Z_X == 24 (addrtypes.h:251)");
    CHECK(NVMTL_GFX11_TEX_TILED_VA_ALIGN == 0x10000u, "64 KiB tiled base align");
    CHECK(NVMTL_G1_EXEC_DEPTH_SW_64KB_Z_X == 24u, "G1 depth sw_mode constant == 24");

    for (size_t i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        const tiled_case *c = &k_cases[i];
        nvmtl_gfx11_tex_tiled64k_z_x_geometry g;
        memset(&g, 0xAA, sizeof g);
        const int ok = nvmtl_gfx11_tex_tiled64k_z_x_geometry_get(c->fmt, c->width, c->height, &g);
        CHECK(ok == 1 &&
                  g.block_width == c->block_w && g.block_height == c->block_h &&
                  g.pitch_elements == c->pitch_elements && g.height_elements == c->height_elements &&
                  g.slice_bytes == c->required_bytes,
              "SW_64KB_Z_X geometry matches addrlib ComputeThinBlockDimension + MacroTiled padding");
        CHECK(nvmtl_gfx11_tex_tiled64k_z_x_required_bytes(c->fmt, c->width, c->height) == c->required_bytes,
              "required_bytes matches geometry slice_bytes");
    }

    /* Additional non-tile-multiple / extreme shapes. */
    nvmtl_gfx11_tex_tiled64k_z_x_geometry g;
    CHECK(nvmtl_gfx11_tex_tiled64k_z_x_geometry_get(NVMTL_GFX11_TEX_FMT_D32_FLOAT, 1u, 1u, &g) == 1 &&
              g.pitch_elements == 128u && g.height_elements == 128u && g.slice_bytes == 65536ull,
          "D32F 1x1 pads to one 128x128 64 KiB tile");
    CHECK(nvmtl_gfx11_tex_tiled64k_z_x_geometry_get(NVMTL_GFX11_TEX_FMT_D16_UNORM, 1u, 1u, &g) == 1 &&
              g.pitch_elements == 256u && g.height_elements == 128u && g.slice_bytes == 65536ull,
          "D16 1x1 pads to one 256x128 64 KiB tile");
    CHECK(nvmtl_gfx11_tex_tiled64k_z_x_geometry_get(NVMTL_GFX11_TEX_FMT_D32_FLOAT, 129u, 1u, &g) == 1 &&
              g.pitch_elements == 256u && g.height_elements == 128u && g.slice_bytes == 131072ull,
          "D32F 129x1 pads pitch to 256");
    CHECK(nvmtl_gfx11_tex_tiled64k_z_x_geometry_get(NVMTL_GFX11_TEX_FMT_D16_UNORM, 257u, 129u, &g) == 1 &&
              g.pitch_elements == 512u && g.height_elements == 256u && g.slice_bytes == 262144ull,
          "D16 257x129 pads to 512x256 = 256 KiB");
    CHECK(nvmtl_gfx11_tex_tiled64k_z_x_geometry_get(NVMTL_GFX11_TEX_FMT_D32_FLOAT, 1025u, 1025u, &g) == 1 &&
              g.pitch_elements == 1152u && g.height_elements == 1152u && g.slice_bytes == 5308416ull,
          "D32F 1025x1025 pads to 1152x1152");
    CHECK(nvmtl_gfx11_tex_tiled64k_z_x_geometry_get(NVMTL_GFX11_TEX_FMT_D32_FLOAT, 16384u, 16384u, &g) == 1 &&
              g.slice_bytes == 1073741824ull,
          "D32F 16384x16384 max-dim surface accepted");
    CHECK(nvmtl_gfx11_tex_tiled64k_z_x_geometry_get(NVMTL_GFX11_TEX_FMT_D16_UNORM, 16384u, 16384u, &g) == 1 &&
              g.slice_bytes == 536870912ull,
          "D16 16384x16384 max-dim surface accepted");

    /* Invalid format / dimension inputs. */
    CHECK(nvmtl_gfx11_tex_tiled64k_z_x_geometry_get(NVMTL_GFX11_TEX_FMT_D32_FLOAT, 0u, 64u, &g) == 0,
          "width 0 refused");
    CHECK(nvmtl_gfx11_tex_tiled64k_z_x_geometry_get(NVMTL_GFX11_TEX_FMT_D32_FLOAT, 64u, 0u, &g) == 0,
          "height 0 refused");
    CHECK(nvmtl_gfx11_tex_tiled64k_z_x_geometry_get(NVMTL_GFX11_TEX_FMT_D32_FLOAT, 16385u, 64u, &g) == 0,
          "width > 16384 refused");
    CHECK(nvmtl_gfx11_tex_tiled64k_z_x_geometry_get(NVMTL_GFX11_TEX_FMT_D16_UNORM, 64u, 16385u, &g) == 0,
          "height > 16384 refused");
    CHECK(nvmtl_gfx11_tex_tiled64k_z_x_geometry_get(NVMTL_GFX11_TEX_FMT_R32_FLOAT, 64u, 64u, &g) == 0,
          "non-depth R32_FLOAT refused by geometry");
    CHECK(nvmtl_gfx11_tex_tiled64k_z_x_geometry_get(NVMTL_GFX11_TEX_FMT_INVALID, 64u, 64u, &g) == 0,
          "INVALID format refused by geometry");
    CHECK(nvmtl_gfx11_tex_tiled64k_z_x_required_bytes(NVMTL_GFX11_TEX_FMT_RGBA8_UNORM, 64u, 64u) == 0ull,
          "required_bytes 0 for non-depth format");
    CHECK(nvmtl_gfx11_tex_tiled64k_z_x_required_bytes(NVMTL_GFX11_TEX_FMT_D16_UNORM, 0u, 64u) == 0ull,
          "required_bytes 0 for zero width");
}

static void test_exact_words(void)
{
    for (size_t i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        const tiled_case *c = &k_cases[i];
        nvmtl_gfx11_tex2d_tiled_depth_desc d;
        memset(&d, 0, sizeof d);
        d.gpu_va = T_VA;
        d.size_bytes = c->required_bytes;
        d.format = c->fmt;
        d.width = c->width;
        d.height = c->height;
        d.sw_mode = NVMTL_GFX11_SW_64KB_Z_X;
        d.pipe_bank_xor = 0u;

        uint32_t w[8];
        memset(w, 0xCC, sizeof w);
        const nvmtl_pm4_status st = nvmtl_pm4_write_gfx11_tex2d_tiled_depth(&d, w);
        const uint32_t expect[8] = {
            T_VA_WORD0,
            c->word1,
            c->word2,
            T_W3_BASE,
            0u,
            T_W5,
            0u,
            0u,
        };
        CHECK(st == NVMTL_PM4_OK && memcmp(w, expect, sizeof expect) == 0,
              "exact SQ_IMG_RSRC_WORD0..7 for SW_64KB_Z_X depth T#");

        /* Independent bit-field extraction checks. */
        CHECK((w[0] & 0xFFu) == 0u, "WORD0[7:0] tile_swizzle == 0 (64 KiB aligned VA)");
        CHECK((((uint64_t)w[0] << 8) | ((uint64_t)(w[1] & 0xFFu) << 40)) == (T_VA & NVMTL_PM4_VA_MASK),
              "WORD0 + WORD1.BASE_ADDRESS_HI reconstruct the 48-bit GPU VA");
        CHECK(((w[1] >> 16) & 0xFu) == 0u, "WORD1.MAX_MIP == 0");
        CHECK(((w[1] >> 20) & 0x1FFu) == ((c->fmt == NVMTL_GFX11_TEX_FMT_D32_FLOAT) ? 22u : 7u),
              "WORD1.FORMAT == 32_FLOAT(22) / 16_UNORM(7)");
        CHECK(((w[1] >> 30) & 0x3u) == ((c->width - 1u) & 3u), "WORD1.WIDTH_LO");
        CHECK((w[2] & 0x3FFFu) == ((c->width - 1u) >> 2), "WORD2.WIDTH_HI");
        CHECK(((w[2] >> 14) & 0xFFFFu) == (c->height - 1u), "WORD2.HEIGHT");
        CHECK((w[2] & 0x80000000u) == 0u, "WORD2.RESOURCE_LEVEL == 0 on GFX11");
        CHECK((w[3] & 0x7u) == 4u && ((w[3] >> 3) & 7u) == 0u &&
                  ((w[3] >> 6) & 7u) == 0u && ((w[3] >> 9) & 7u) == 1u,
              "WORD3 DST_SEL = (X, 0, 0, 1)");
        CHECK(((w[3] >> 12) & 0xFu) == 0u, "WORD3.BASE_LEVEL == 0");
        CHECK(((w[3] >> 16) & 0xFu) == 0u, "WORD3.LAST_LEVEL == 0");
        CHECK(((w[3] >> 20) & 0x1Fu) == 24u, "WORD3.SW_MODE == 24 (SW_64KB_Z_X)");
        CHECK(((w[3] >> 25) & 0x7u) == 0u, "WORD3.BC_SWIZZLE == XYZW(0)");
        CHECK(((w[3] >> 28) & 0xFu) == 9u, "WORD3.TYPE == SQ_RSRC_IMG_2D(9)");
        CHECK(w[4] == 0u, "WORD4 == 0 (no linear custom pitch; DEPTH=0 last layer; BASE_ARRAY=0)");
        CHECK(((w[5] >> 20) & 0x7u) == 4u && (w[5] & 0xFF00000Fu) == 0u,
              "WORD5 PERF_MOD=4, MIN_LOD_LO=0, ARRAY_PITCH(uav3d)=0");
        CHECK(w[6] == 0u && w[7] == 0u, "WORD6/WORD7 == 0 (uncompressed, no HTILE/DCC metadata)");
    }
}

static void test_va_alignment_and_alloc_bounds(void)
{
    nvmtl_gfx11_tex2d_tiled_depth_desc d;
    memset(&d, 0, sizeof d);
    d.gpu_va = T_VA;
    d.size_bytes = 65536ull;
    d.format = NVMTL_GFX11_TEX_FMT_D32_FLOAT;
    d.width = 64u;
    d.height = 64u;
    d.sw_mode = NVMTL_GFX11_SW_64KB_Z_X;

    uint32_t w[8];
    uint32_t sentinel[8];
    memset(sentinel, 0x5A, sizeof sentinel);

    /* Alignment: 64 KiB aligned accepted (high and low windows); anything coarser rejected. */
    memcpy(w, sentinel, sizeof w);
    CHECK(nvmtl_pm4_write_gfx11_tex2d_tiled_depth(&d, w) == NVMTL_PM4_OK, "64 KiB aligned high-window VA accepted");
    d.gpu_va = 0x000100410000ull; /* low-window, 0x410000 % 0x10000 == 0 */
    CHECK(nvmtl_pm4_write_gfx11_tex2d_tiled_depth(&d, w) == NVMTL_PM4_OK, "64 KiB aligned low-window VA accepted");

    static const uint64_t bad_vas[] = {
        0ull,
        0xFFFF800000400100ull, /* 256 B aligned only */
        0xFFFF800000401000ull, /* 4 KiB aligned */
        0xFFFF800000408000ull, /* 32 KiB aligned */
        0xFFFF80000040FFFFull, /* unaligned */
        0x000100400080ull,
    };
    for (size_t i = 0; i < sizeof(bad_vas) / sizeof(bad_vas[0]); i++) {
        d.gpu_va = bad_vas[i];
        memcpy(w, sentinel, sizeof w);
        CHECK(nvmtl_pm4_write_gfx11_tex2d_tiled_depth(&d, w) == NVMTL_PM4_ERR_ARG &&
                  memcmp(w, sentinel, sizeof w) == 0,
              "misaligned/zero VA fails closed, out untouched");
    }
    d.gpu_va = T_VA;

    /* alloc_bytes boundary for every case: required-1 refused, required accepted. */
    for (size_t i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        const tiled_case *c = &k_cases[i];
        d.format = c->fmt;
        d.width = c->width;
        d.height = c->height;
        d.size_bytes = c->required_bytes - 1ull;
        memcpy(w, sentinel, sizeof w);
        CHECK(nvmtl_pm4_write_gfx11_tex2d_tiled_depth(&d, w) == NVMTL_PM4_ERR_ARG &&
                  memcmp(w, sentinel, sizeof w) == 0,
              "alloc_bytes = required - 1 fails closed, out untouched");
        d.size_bytes = c->required_bytes;
        CHECK(nvmtl_pm4_write_gfx11_tex2d_tiled_depth(&d, w) == NVMTL_PM4_OK,
              "alloc_bytes == required accepted");
        d.size_bytes = c->required_bytes + 0x10000ull;
        CHECK(nvmtl_pm4_write_gfx11_tex2d_tiled_depth(&d, w) == NVMTL_PM4_OK,
              "alloc_bytes > required accepted");
    }
    d.size_bytes = 0ull;
    CHECK(nvmtl_pm4_write_gfx11_tex2d_tiled_depth(&d, w) == NVMTL_PM4_ERR_ARG, "zero alloc_bytes refused");
}

static void test_writer_fail_closed(void)
{
    nvmtl_gfx11_tex2d_tiled_depth_desc base;
    memset(&base, 0, sizeof base);
    base.gpu_va = T_VA;
    base.size_bytes = 65536ull;
    base.format = NVMTL_GFX11_TEX_FMT_D32_FLOAT;
    base.width = 64u;
    base.height = 64u;
    base.sw_mode = NVMTL_GFX11_SW_64KB_Z_X;
    base.pipe_bank_xor = 0u;

    uint32_t w[8];
    uint32_t sentinel[8];
    memset(sentinel, 0x5A, sizeof sentinel);

    CHECK(nvmtl_pm4_write_gfx11_tex2d_tiled_depth(NULL, w) == NVMTL_PM4_ERR_ARG, "NULL desc refused");
    CHECK(nvmtl_pm4_write_gfx11_tex2d_tiled_depth(&base, NULL) == NVMTL_PM4_ERR_ARG, "NULL out refused");

    /* Non-depth formats, including R32_FLOAT which shares FORMAT code 22 with D32_FLOAT. */
    static const nvmtl_gfx11_tex_format bad_fmts[] = {
        NVMTL_GFX11_TEX_FMT_INVALID,
        NVMTL_GFX11_TEX_FMT_R8_UNORM,
        NVMTL_GFX11_TEX_FMT_R8_UINT,
        NVMTL_GFX11_TEX_FMT_RG16_FLOAT,
        NVMTL_GFX11_TEX_FMT_R16_FLOAT,
        NVMTL_GFX11_TEX_FMT_R32_FLOAT,
        NVMTL_GFX11_TEX_FMT_R32_UINT,
        NVMTL_GFX11_TEX_FMT_R32_SINT,
        NVMTL_GFX11_TEX_FMT_RGBA8_UNORM,
        NVMTL_GFX11_TEX_FMT_BGRA8_UNORM,
        NVMTL_GFX11_TEX_FMT_RGBA8_SRGB,
        NVMTL_GFX11_TEX_FMT_BGRA8_SRGB,
        NVMTL_GFX11_TEX_FMT_RGBA16_FLOAT,
        NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT,
        NVMTL_GFX11_TEX_FMT_BGR10A2_UNORM,
        NVMTL_GFX11_TEX_FMT_COUNT,
    };
    for (size_t i = 0; i < sizeof(bad_fmts) / sizeof(bad_fmts[0]); i++) {
        nvmtl_gfx11_tex2d_tiled_depth_desc d = base;
        d.format = bad_fmts[i];
        memcpy(w, sentinel, sizeof w);
        CHECK(nvmtl_pm4_write_gfx11_tex2d_tiled_depth(&d, w) == NVMTL_PM4_ERR_ARG &&
                  memcmp(w, sentinel, sizeof w) == 0,
              "non-depth format fails closed, out untouched");
    }

    /* sw_mode must be exactly 24. */
    static const uint32_t bad_sw[] = { 0u, 1u, 16u, 23u, 25u, 26u, 27u, 28u, 31u, 24u | 32u, 24u | 0x100u };
    for (size_t i = 0; i < sizeof(bad_sw) / sizeof(bad_sw[0]); i++) {
        nvmtl_gfx11_tex2d_tiled_depth_desc d = base;
        d.sw_mode = bad_sw[i];
        memcpy(w, sentinel, sizeof w);
        CHECK(nvmtl_pm4_write_gfx11_tex2d_tiled_depth(&d, w) == NVMTL_PM4_ERR_ARG &&
                  memcmp(w, sentinel, sizeof w) == 0,
              "sw_mode != 24 fails closed, out untouched");
    }

    /* pipe_bank_xor must be 0. */
    static const uint32_t bad_xor[] = { 1u, 2u, 0xFFu, 0x100u, 0xFFFFFFFFu };
    for (size_t i = 0; i < sizeof(bad_xor) / sizeof(bad_xor[0]); i++) {
        nvmtl_gfx11_tex2d_tiled_depth_desc d = base;
        d.pipe_bank_xor = bad_xor[i];
        memcpy(w, sentinel, sizeof w);
        CHECK(nvmtl_pm4_write_gfx11_tex2d_tiled_depth(&d, w) == NVMTL_PM4_ERR_ARG &&
                  memcmp(w, sentinel, sizeof w) == 0,
              "nonzero pipe_bank_xor fails closed, out untouched");
    }

    /* Dimension bounds. */
    static const uint32_t bad_dims[] = { 0u, 16385u, 0xFFFFFFFFu };
    for (size_t i = 0; i < sizeof(bad_dims) / sizeof(bad_dims[0]); i++) {
        nvmtl_gfx11_tex2d_tiled_depth_desc d = base;
        d.width = bad_dims[i];
        d.size_bytes = (1ull << 40);
        CHECK(nvmtl_pm4_write_gfx11_tex2d_tiled_depth(&d, w) == NVMTL_PM4_ERR_ARG,
              "out-of-range width fails closed");
        d = base;
        d.height = bad_dims[i];
        d.size_bytes = (1ull << 40);
        CHECK(nvmtl_pm4_write_gfx11_tex2d_tiled_depth(&d, w) == NVMTL_PM4_ERR_ARG,
              "out-of-range height fails closed");
    }
}

static void test_g1_exec_tiled_depth_entry(void)
{
    nvmtl_g1_exec_tiled_depth_tex_desc_ex t;
    memset(&t, 0, sizeof t);
    t.vmid_b_va = T_VA;
    t.alloc_bytes = 65536ull;
    t.width = 64u;
    t.height = 64u;
    t.mip_count = 1u;
    t.array_length = 1u;
    t.sample_count = 1u;
    t.tex_type = (uint32_t)NVMTL_G1_TEX_2D;
    t.format = NVMTL_GFX11_TEX_FMT_D32_FLOAT;
    t.depth_surface.sw_mode = NVMTL_G1_EXEC_DEPTH_SW_64KB_Z_X;
    t.depth_surface.pipe_bank_xor = 0u;
    t.depth_surface.db_iterate_256 = 1u;

    uint32_t w[8];
    uint32_t sentinel[8];
    memset(sentinel, 0x5A, sizeof sentinel);

    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(NULL, w) == NVMTL_G1_EXEC_ERR_ARG, "NULL desc refused");
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&t, NULL) == NVMTL_G1_EXEC_ERR_ARG, "NULL out refused");

    /* Zero-init mip/array/sample default to 1; each of the four target cases encodes exactly. */
    for (size_t i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        const tiled_case *c = &k_cases[i];
        nvmtl_g1_exec_tiled_depth_tex_desc_ex e = t;
        e.format = c->fmt;
        e.width = c->width;
        e.height = c->height;
        e.alloc_bytes = c->required_bytes;
        memset(w, 0xCC, sizeof w);
        const uint32_t expect[8] = { T_VA_WORD0, c->word1, c->word2, T_W3_BASE, 0u, T_W5, 0u, 0u };
        CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&e, w) == NVMTL_G1_EXEC_OK &&
                  memcmp(w, expect, sizeof expect) == 0,
              "G1 tiled-depth entry encodes exact SW_64KB_Z_X T#");
    }

    /* mip > 1, array > 1, MSAA > 1, non-2D types refused. */
    nvmtl_g1_exec_tiled_depth_tex_desc_ex b = t;
    b.mip_count = 2u;
    memcpy(w, sentinel, sizeof w);
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC &&
              memcmp(w, sentinel, sizeof w) == 0,
          "mip_count > 1 refused, out untouched");
    b = t; b.array_length = 2u;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "array_length > 1 refused");
    b = t; b.sample_count = 2u;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "sample_count 2 (MSAA) refused");
    b = t; b.sample_count = 4u;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "sample_count 4 (MSAA) refused");
    static const uint32_t bad_types[] = {
        NVMTL_G1_TEX_2D_ARRAY, NVMTL_G1_TEX_2D_MS, NVMTL_G1_TEX_3D, NVMTL_G1_TEX_CUBE, NVMTL_G1_TEX_1D,
    };
    for (size_t i = 0; i < sizeof(bad_types) / sizeof(bad_types[0]); i++) {
        b = t;
        b.tex_type = bad_types[i];
        CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
              "non-2D tex_type refused");
    }

    /* Non-depth formats refused. */
    b = t; b.format = NVMTL_GFX11_TEX_FMT_R32_FLOAT;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "R32_FLOAT (same FORMAT code as D32F) refused");
    b = t; b.format = NVMTL_GFX11_TEX_FMT_RGBA8_UNORM;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "RGBA8 color format refused");
    b = t; b.format = NVMTL_GFX11_TEX_FMT_D16_UNORM;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_OK,
          "D16_UNORM accepted");

    /* Producer metadata strictness: sw_mode != 24, pipe_bank_xor != 0, db_iterate_256 != 1 refused. */
    b = t; b.depth_surface.sw_mode = 0u;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "depth sw_mode LINEAR(0) refused");
    b = t; b.depth_surface.sw_mode = 28u;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "depth sw_mode 256KB_Z_X(28) refused");
    b = t; b.depth_surface.pipe_bank_xor = 1u;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "nonzero pipe_bank_xor refused");
    b = t; b.depth_surface.db_iterate_256 = 0u;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "db_iterate_256 == 0 refused");
    b = t; b.depth_surface.db_iterate_256 = 2u;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "db_iterate_256 == 2 refused");

    /* VA alignment and alloc bounds through the G1 entry point. */
    b = t; b.vmid_b_va = T_VA + 0x1000ull;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "non-64KiB-aligned VA refused");
    b = t; b.alloc_bytes = 65535ull;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "undersized alloc_bytes refused");
    b = t; b.width = 65u; b.height = 65u; b.alloc_bytes = 65535ull;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "non-tile-multiple 65x65 still requires full 64 KiB tile");
    b.alloc_bytes = 65536ull;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&b, w) == NVMTL_G1_EXEC_OK,
          "non-tile-multiple 65x65 accepted with 64 KiB tile bytes");
}

static void test_linear_ex_remains_linear_only(void)
{
    /* encode_tex_desc_ex must refuse tiled surfaces (color and depth) and stay SW_LINEAR for linear ones. */
    nvmtl_g1_exec_tex_desc_ex e;
    memset(&e, 0, sizeof e);
    e.vmid_b_va = T_VA;
    e.width = 64u;
    e.height = 64u;
    e.row_pitch_bytes = 256u;
    e.alloc_bytes = 256ull * 64ull;
    e.mip_count = 1u;
    e.array_length = 1u;
    e.sample_count = 1u;
    e.tex_type = (uint32_t)NVMTL_G1_TEX_2D;
    e.format = NVMTL_GFX11_TEX_FMT_RGBA8_UNORM;
    e.tiling = (uint32_t)NVMTL_G1_TILING_LINEAR_BUFFER;

    uint32_t w[8];
    uint32_t sentinel[8];
    memset(sentinel, 0x5A, sizeof sentinel);

    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&e, w) == NVMTL_G1_EXEC_OK &&
              ((w[3] >> 20) & 0x1Fu) == 0u,
          "linear color ex accepted with SW_MODE=0");

    e.tiling = (uint32_t)NVMTL_G1_TILING_OPTIMAL_TILED;
    memcpy(w, sentinel, sizeof w);
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&e, w) == NVMTL_G1_EXEC_ERR_TEX_DESC &&
              memcmp(w, sentinel, sizeof w) == 0,
          "tiled color surface refused by linear-only ex, out untouched");
    e.tiling = (uint32_t)NVMTL_G1_TILING_PRIVATE_COPY;
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&e, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "PRIVATE_COPY surface refused by linear-only ex");

    /* Depth through the linear-only ex: tiled refused, linear accepted with SW_MODE=0. */
    e.format = NVMTL_GFX11_TEX_FMT_D32_FLOAT;
    e.row_pitch_bytes = 0u;
    e.alloc_bytes = 65536ull;
    e.tiling = (uint32_t)NVMTL_G1_TILING_OPTIMAL_TILED;
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&e, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "tiled depth refused by linear-only ex");
    e.tiling = (uint32_t)NVMTL_G1_TILING_LINEAR_IOSURFACE;
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&e, w) == NVMTL_G1_EXEC_OK &&
              ((w[3] >> 20) & 0x1Fu) == 0u && ((w[3] >> 28) & 0xFu) == 9u,
          "linear depth ex accepted with SW_MODE=0");

    /* Direct linear writer unchanged: SW_MODE=0, WORD4 carries canonical pitch (64 px -> 63). */
    nvmtl_gfx11_tex2d_linear_desc ld;
    memset(&ld, 0, sizeof ld);
    ld.gpu_va = T_VA;
    ld.size_bytes = 65536ull;
    ld.format = NVMTL_GFX11_TEX_FMT_D32_FLOAT;
    ld.width = 64u;
    ld.height = 64u;
    ld.row_pitch_bytes = 256u;
    CHECK(nvmtl_pm4_write_gfx11_tex2d_linear(&ld, w) == NVMTL_PM4_OK &&
              ((w[3] >> 20) & 0x1Fu) == 0u && (w[4] & 0x1FFFu) == 63u,
          "nvmtl_pm4_write_gfx11_tex2d_linear remains SW_LINEAR with custom pitch");

    /* Tiled vs linear differ ONLY in WORD3.SW_MODE and WORD4. */
    nvmtl_gfx11_tex2d_tiled_depth_desc td;
    memset(&td, 0, sizeof td);
    td.gpu_va = T_VA;
    td.size_bytes = 65536ull;
    td.format = NVMTL_GFX11_TEX_FMT_D32_FLOAT;
    td.width = 64u;
    td.height = 64u;
    td.sw_mode = NVMTL_GFX11_SW_64KB_Z_X;
    uint32_t tw[8];
    CHECK(nvmtl_pm4_write_gfx11_tex2d_tiled_depth(&td, tw) == NVMTL_PM4_OK,
          "tiled depth 64x64 encodes");
    CHECK(tw[0] == w[0] && tw[1] == w[1] && tw[2] == w[2] && tw[5] == w[5] &&
              tw[6] == w[6] && tw[7] == w[7],
          "tiled vs linear WORD0/1/2/5/6/7 identical");
    CHECK((tw[3] ^ w[3]) == (24u << 20) && tw[4] == 0u,
          "tiled vs linear differ only in WORD3.SW_MODE (0 -> 24) and WORD4 (pitch -> 0)");
}

/* Wave 18A-4 (Item 270) integration seam: the sw-mode-carrying tiling enum value is fail-closed in the
 * G1 planner/runtime and the linear-only T# entry points. */
static void test_integration_tiling_fail_closed(void)
{
    CHECK((uint32_t)NVMTL_G1_TILING_TILED_64KB_Z_X == 24u &&
              (uint32_t)NVMTL_G1_TILING_TILED_64KB_Z_X == NVMTL_GFX11_SW_64KB_Z_X,
          "W18A-4 tiling enum carries GFX11 SW_64KB_Z_X (24)");

    /* Legacy and explicit linear T# entry points refuse the tiled-depth tiling. */
    nvmtl_g1_exec_tex_desc_ex ex;
    memset(&ex, 0, sizeof ex);
    ex.vmid_b_va = T_VA;
    ex.alloc_bytes = 65536ull;
    ex.width = 64u;
    ex.height = 64u;
    ex.row_pitch_bytes = 0u;
    ex.mip_count = 1u;
    ex.array_length = 1u;
    ex.sample_count = 1u;
    ex.tex_type = (uint32_t)NVMTL_G1_TEX_2D;
    ex.format = NVMTL_GFX11_TEX_FMT_D32_FLOAT;
    ex.tiling = (uint32_t)NVMTL_G1_TILING_TILED_64KB_Z_X;
    uint32_t w[8];
    uint32_t sentinel[8];
    memset(sentinel, 0x5A, sizeof sentinel);
    memcpy(w, sentinel, sizeof w);
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&ex, w) == NVMTL_G1_EXEC_ERR_TEX_DESC &&
              memcmp(w, sentinel, sizeof w) == 0,
          "W18A-4 linear-only ex refuses TILED_64KB_Z_X depth, out untouched");

    nvmtl_g1_surface_desc surf;
    memset(&surf, 0, sizeof surf);
    surf.vmid_b_va = T_VA;
    surf.alloc_bytes = 65536ull;
    surf.width = 64u;
    surf.height = 64u;
    surf.mip_count = 1u;
    surf.array_length = 1u;
    surf.sample_count = 1u;
    surf.tex_type = NVMTL_G1_TEX_2D;
    surf.format = NVMTL_G1_FMT_OTHER;
    surf.tiling = NVMTL_G1_TILING_TILED_64KB_Z_X;
    CHECK(nvmtl_g1_exec_encode_tex_desc(&surf, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "W18A-4 legacy T# encoder refuses TILED_64KB_Z_X");

    /* G1 classifier keeps the tiling fail-closed under NVMTL_G1_FB_TILED_SURFACE. */
    nvmtl_g1_gate_config gate;
    nvmtl_g1_parse_gate_env("native_render_g1_harness", "native", NULL, NULL, 0, &gate);

    nvmtl_g1_draw_desc dd;
    memset(&dd, 0, sizeof dd);
    dd.pipeline.archetype = NVMTL_G1_SHADER_TEXTURED_QUAD;
    dd.pipeline.wave_size = 32u;
    dd.pipeline.blend = NVMTL_G1_BLEND_OPAQUE;
    dd.pipeline.color_write_mask = 0xFu;
    dd.prim_type = NVMTL_G1_PRIM_TRIANGLE;
    dd.vertex_or_index_count = 3u;
    dd.instance_count = 1u;
    dd.n_frag_textures = 1u;
    dd.frag_textures[0] = surf;
    dd.frag_textures[0].format = NVMTL_G1_FMT_BGRA8_UNORM;
    dd.frag_textures[0].row_pitch_bytes = 256u;
    dd.n_frag_samplers = 1u;
    dd.frag_samplers[0].min_filter = NVMTL_G1_FILTER_NEAREST;
    dd.frag_samplers[0].mag_filter = NVMTL_G1_FILTER_NEAREST;
    dd.frag_samplers[0].address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    dd.frag_samplers[0].address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    dd.frag_samplers[0].max_anisotropy = 1u;
    nvmtl_g1_draw_verdict dv;
    nvmtl_g1_classify_draw(&gate, &dd, &dv);
    CHECK(!dv.eligible && (dv.fallback_mask & NVMTL_G1_FB_TILED_SURFACE) != 0u,
          "W18A-4 G1 classifier keeps TILED_64KB_Z_X sampled texture fail-closed");

    nvmtl_g1_render_pass_desc rp;
    memset(&rp, 0, sizeof rp);
    rp.color_attachment_count = 1u;
    rp.render_target_width = 64u;
    rp.render_target_height = 64u;
    rp.render_target_array_length = 1u;
    rp.color[0].surface = surf;
    rp.color[0].surface.format = NVMTL_G1_FMT_BGRA8_UNORM;
    rp.color[0].surface.row_pitch_bytes = 0u;
    rp.color[0].surface.alloc_bytes = 65536ull;
    rp.color[0].load_action = NVMTL_G1_LOAD_CLEAR;
    rp.color[0].store_action = NVMTL_G1_STORE_STORE;
    nvmtl_g1_pass_verdict pv;
    nvmtl_g1_classify_pass(&gate, &rp, &pv);
    CHECK(!pv.eligible && (pv.fallback_mask & NVMTL_G1_FB_TILED_SURFACE) != 0u,
          "W18A-4 G1 classifier keeps TILED_64KB_Z_X render target fail-closed");
}

int main(void)
{
    test_geometry_and_required_bytes();
    test_exact_words();
    test_va_alignment_and_alloc_bounds();
    test_writer_fail_closed();
    test_g1_exec_tiled_depth_entry();
    test_linear_ex_remains_linear_only();
    test_integration_tiling_fail_closed();
    printf("test_wave18a_tiled_depth_tex: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
