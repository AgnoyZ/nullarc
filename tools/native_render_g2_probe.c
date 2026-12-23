/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * native_render_g2_probe.c - Native Render G2 (Item 161): Standalone Offscreen
 * IP_GFX 3D Probe with Dual-Tree Verified Stage 3 3D Wave32 ISA Integration
 * (VBO BDA Vertex Shader + Vertex-Color PS + 2-RT MRT PS), Built-In PM4 IB
 * Validator, Software 3D Depth-Tested MRT Golden Rasterizer, and Strict
 * Live-GPU Safety Gate.
 *
 * Default mode (--dry-run or no flags):
 *   - ZERO IOKit calls, ZERO PhxBringup opens, ZERO GPU submissions, ZERO WindowServer touches.
 *   - Runs all 4 3D scenes offline (`--suite`):
 *       1. `3d-indexed-triangle-color`: Indexed VBO + 16-bit IBO (PKT3_DRAW_INDEX_2
 *          with nonzero base_vertex), interpolated vertex colors, CW/backface
 *          culling, single BGRA8Unorm 256x256 RT, validated against the software
 *          3D golden rasterizer.
 *       2. `3d-depth-occlusion`: Three overlapping triangles (z_far=0.8 blue first,
 *          z_near=0.2 red second, occluded z_behind=0.9 green third) using a D32F
 *          depth attachment (SW_64KB_Z_X, LESS compare, depth write on).
 *       3. `3d-mrt2-dual-target`: Simultaneous 2-RT MRT (MRT0 = vertex color,
 *          MRT1 = complementary (1-r, 1-g, 1-b, 1)), both BGRA8Unorm 256x256,
 *          CB_TARGET_MASK/CB_SHADER_MASK=0xFF, SPI_SHADER_COL_FORMAT=0x44.
 *       4. `3d-fallback-rejection`: Fail-closed gate rejecting MSAA 2x/4x and
 *          invalid SPI_PS_INPUT_ENA=0x0F00/0x1000 with 0 PM4 dwords emitted, and
 *          rejecting a merged PWS_ENABLE=1 + DATA_SEL=64BIT RELEASE_MEM packet
 *          in the strict CP validator.
 *   - Validates every emitted PM4 IB through `nvmtl_g2_validate_ib()` (explicitly
 *     checking `va_high_first = 0xFFFF800000000000` -> `SPI_ATTRIBUTE_RING_BASE
 *     = 0x80000000`, dynamic GE_PC_ALLOC OVERSUB_EN=0 for late_alloc=0, split
 *     PWS flush + 64-bit EOP fence ordering, SPI_BARYC_CNTL, DB SW_MODE=24), runs
 *     the deterministic software golden rasterizer, and exits 0.
 *
 * Gated --live mode (requires BOTH --live AND --i-understand-live-gpu):
 *   - Calling `--live` without `--i-understand-live-gpu` refuses immediately with exit code 3
 *     without opening IOKit.
 *   - With explicit acknowledgement: snapshots WindowServer PID + all 7 Phx/PhxAMDFB/VCN fault
 *     sysctls (`phx_pm_errors`, `phx_hang_kills`, `phx_soft_resets`, `phx_uma_vram_faults`,
 *     `phxfb_zc_faults`, `phx_vcn_errors`, `phx_vcn_resets`) before/after each scene, verifies
 *     kext_build == 36, allocates VMID B BOs (high-window 768 KiB SPI_ATTRIBUTE_RING, 2 MiB
 *     graphics scratch ring, ISA, VBO, IBO, 64 KiB-aligned D32F depth, BGRA8 RT(s), 64-bit
 *     fence, IB), validates every IB fail-closed before submit, verifies pixel-exact /
 *     within-tolerance readback + 64-bit fence retirement, and frees every BO (asserting 0
 *     leaked BOs).
 *
 * Pure-C test helpers can be included directly into offline ASan+UBSan unit tests via:
 *   #define NVMTL_G2_PROBE_TEST_HELPERS_ONLY
 *   #include "../tools/native_render_g2_probe.c"
 * without pulling in IOKit or main().
 */
#include "nvmtl_native_render_g2.h"
#include "nvmtl_pm4_gfx11_render.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ================================================================================================================== *
 * Dual-Tree Verified Stage 3 3D GFX11 Wave32 ISA Blobs (Mesa ACO CHIP_PHOENIX / GFX1103)                           *
 * Cross-checked on both `build-dbg` and `build` trees: 0 ACO diagnostics, 100% byte parity, existing 4 Phase 9      *
 * fixtures byte-identical. All three blobs terminate with GFX11 `s_endpgm` (0xBFB00000).                             *
 * ================================================================================================================== */

#define NVMTL_G2_PROBE_ENDPGM_OPCODE 0xBFB00000u

/* 1. gfx_vs_3d_vbo_color.ll (NGG-VS, Wave32, 156 dwords / 624 exec B, user_sgpr=6, params=1, attr_ring=1, scratch=3072)
 *    RSRC: 082C0003 / 0000000D / 003FFFFF / 03800001 (late_alloc=0 -> GE_PC_ALLOC OVERSUB_EN=0)
 *    Reads (pos.xyzw, color.rgba) from VBO BDA in USER_DATA_GS[0:1], exports pos0 + attr0 color to attr ring. */
static const uint32_t k_g2_3d_vs_vbo_color_isa[156] = {
    0xBE8E010Cu, 0xBE8C010Au, 0xBFB50003u, 0x84008803u, 0xBF870009u, 0x937E00C1u,
    0xBFA50002u, 0xF8000941u, 0x80808000u, 0x95808003u, 0xBF89FFF0u, 0xBF870009u,
    0xBEFE0000u, 0xBFA50073u, 0x300A0A85u, 0xBF850001u, 0xDC5E0000u, 0x00080005u,
    0xDC5E0010u, 0x04080005u, 0x7E100280u, 0xBF850007u, 0xDC690000u, 0x007C0880u,
    0xDC690004u, 0x007C0880u, 0xDC690008u, 0x007C0880u, 0xDC69000Cu, 0x007C0880u,
    0xDC690010u, 0x007C0880u, 0xDC690014u, 0x007C0880u, 0xDC690018u, 0x007C0880u,
    0xDC69001Cu, 0x007C0880u, 0xDC510000u, 0x097C0080u, 0xBF8903F7u, 0xDC690020u,
    0x007C0980u, 0xDC510004u, 0x0A7C0080u, 0xBF8903F7u, 0xDC690024u, 0x007C0A80u,
    0xDC510008u, 0x0B7C0080u, 0xBF8903F7u, 0xDC690028u, 0x007C0B80u, 0xDC51000Cu,
    0x0C7C0080u, 0xBF8903F7u, 0xDC69002Cu, 0x007C0C80u, 0xDC510010u, 0x0D7C0080u,
    0xBF8903F7u, 0xDC690030u, 0x007C0D80u, 0xDC510014u, 0x0E7C0080u, 0xBF8903F7u,
    0xDC690034u, 0x007C0E80u, 0xDC510018u, 0x0F7C0080u, 0xBF8903F7u, 0xDC690038u,
    0x007C0F80u, 0xDC51001Cu, 0x107C0080u, 0xBF8903F7u, 0xBF850001u, 0xDC69003Cu,
    0x007C1080u, 0xDC750020u, 0x007C0080u, 0xDC510020u, 0x117C0080u, 0xBF8903F7u,
    0xDC690040u, 0x007C1180u, 0xDC510024u, 0x127C0080u, 0xBF8903F7u, 0xDC690044u,
    0x007C1280u, 0xDC510028u, 0x137C0080u, 0xBF8903F7u, 0xDC690048u, 0x007C1380u,
    0xDC51002Cu, 0x147C0080u, 0xBF8903F7u, 0xDC69004Cu, 0x007C1480u, 0xDC510030u,
    0x157C0080u, 0xBF8903F7u, 0xDC690050u, 0x007C1580u, 0xDC510034u, 0x167C0080u,
    0xBF8903F7u, 0xDC690054u, 0x007C1680u, 0xDC510038u, 0x177C0080u, 0xBF8903F7u,
    0xDC690058u, 0x007C1780u, 0xDC51003Cu, 0x187C0080u, 0xBF8903F7u, 0xBF850001u,
    0xDC69005Cu, 0x007C1880u, 0xDC750050u, 0x007C0480u, 0xBF850001u, 0xDC5D0040u,
    0x007C0080u, 0xDC5D0050u, 0x047C0080u, 0x80018703u, 0xBF870499u, 0x8B01C801u,
    0x95868001u, 0xBF870009u, 0xBEFE0006u, 0xBFA5000Du, 0x8B05FF05u, 0x00007FFFu,
    0xBF8704A9u, 0x84058905u, 0x9303FF03u, 0x00040018u, 0x84038503u, 0xBF870009u,
    0xD71F0008u, 0x020006C1u, 0xBF8903F7u, 0xE0740000u, 0x05830408u, 0xBEFE0000u,
    0xBFA50004u, 0xBC7C0000u, 0xBF8907F7u, 0xF80008CFu, 0x03020100u, 0xBFB00000u,
};

/* 2. gfx_ps_3d_vertex_color.ll (PS, Wave32, 30 dwords / 120 exec B, user_sgpr=0, scratch=0)
 *    RSRC: 002CC001 / 00000000 / 007F003F / 00030000
 *    PS_INPUT_ENA/ADDR=0x00000002 (PERSP_CENTER), IN_CONTROL=0x00008001 (NUM_INTERP=1, PS_W32_EN=1),
 *    COL_FORMAT=0x04 (FP16_ABGR MRT0), CB_SHADER_MASK=0x0F, BARYC=0x00020000, DB_CTRL=0x00000010. */
static const uint32_t k_g2_3d_ps_vertex_color_isa[30] = {
    0xBEFE1C7Eu, 0xBEFD0000u, 0xCE0F0002u, 0xCE0F0103u, 0xCE0F0204u, 0xCE0F0305u,
    0xCD000306u, 0x040A0102u, 0xCD000208u, 0x040E0103u, 0xCD000109u, 0x04120104u,
    0xCD000000u, 0x04160105u, 0xBF870004u, 0xCC210007u, 0x041A02FAu, 0xFF04AA02u,
    0xCC220007u, 0x042202FAu, 0xFF04AA03u, 0xCC21000Au, 0x042602FAu, 0xFF04AA04u,
    0xCC22000Au, 0x040202FAu, 0xFF04AA05u, 0xF8000803u, 0x80800A07u, 0xBFB00000u,
};

/* 3. gfx_ps_3d_mrt2_color.ll (PS, Wave32, 152 dwords / 608 exec B, user_sgpr=0, scratch=3072)
 *    RSRC: 002C0003 / 00000001 / 007F003F / 00070000
 *    PS_INPUT_ENA/ADDR=0x00000002, COL_FORMAT=0x44 (FP16_ABGR MRT0+MRT1), CB_SHADER_MASK=0xFF,
 *    BARYC=0x00020000, DB_CTRL=0x00000010; exports mrt0 color + mrt1 (1-r, 1-g, 1-b, 1). */
static const uint32_t k_g2_3d_ps_mrt2_color_isa[152] = {
    0xBE81007Eu, 0xBEFE1C7Eu, 0xBEFD0000u, 0xCE0F0002u, 0xCE0F0103u, 0xCE0F0204u,
    0xCE0F0305u, 0x7E0E0280u, 0xCD000306u, 0x040A0102u, 0xCD000209u, 0x040E0103u,
    0xCD00010Au, 0x04120104u, 0xCD000000u, 0x04160105u, 0xBF8701C4u, 0xCD010708u,
    0x041A0302u, 0xCD010709u, 0x04260303u, 0xCD01070Au, 0x042A0304u, 0xCD01070Bu,
    0x04020305u, 0xC94A12F2u, 0x0D0C10F2u, 0xCA0A00F2u, 0x0F0E14F2u, 0xBF850007u,
    0xDC690000u, 0x007C0780u, 0xDC690004u, 0x007C0780u, 0xDC690008u, 0x007C0780u,
    0xDC69000Cu, 0x007C0780u, 0xDC690010u, 0x007C0780u, 0xDC690014u, 0x007C0780u,
    0xDC690018u, 0x007C0780u, 0xDC69001Cu, 0x007C0780u, 0xDC510000u, 0x107C0080u,
    0xBE82007Eu, 0xBF8903F7u, 0xDC690020u, 0x007C1080u, 0xDC510004u, 0x117C0080u,
    0xBF8903F7u, 0xDC690024u, 0x007C1180u, 0xDC510008u, 0x127C0080u, 0xBF8903F7u,
    0xDC690028u, 0x007C1280u, 0xDC51000Cu, 0x137C0080u, 0xBF8903F7u, 0xDC69002Cu,
    0x007C1380u, 0xDC510010u, 0x147C0080u, 0xBF8903F7u, 0xDC690030u, 0x007C1480u,
    0xDC510014u, 0x157C0080u, 0xBF8903F7u, 0xDC690034u, 0x007C1580u, 0xDC510018u,
    0x167C0080u, 0xBF8903F7u, 0xDC690038u, 0x007C1680u, 0xDC51001Cu, 0x177C0080u,
    0xBF8903F7u, 0xBF850001u, 0xDC69003Cu, 0x007C1780u, 0xDC750020u, 0x007C0880u,
    0xDC510020u, 0x187C0080u, 0xBF8903F7u, 0xDC690040u, 0x007C1880u, 0xDC510024u,
    0x197C0080u, 0xBF8903F7u, 0xDC690044u, 0x007C1980u, 0xDC510028u, 0x1A7C0080u,
    0xBF8903F7u, 0xDC690048u, 0x007C1A80u, 0xDC51002Cu, 0x1B7C0080u, 0xBF8903F7u,
    0xDC69004Cu, 0x007C1B80u, 0xDC510030u, 0x1C7C0080u, 0xBF8903F7u, 0xDC690050u,
    0x007C1C80u, 0xDC510034u, 0x1D7C0080u, 0xBF8903F7u, 0xDC690054u, 0x007C1D80u,
    0xDC510038u, 0x1E7C0080u, 0xBF8903F7u, 0xDC690058u, 0x007C1E80u, 0xDC51003Cu,
    0x1F7C0080u, 0xBF8903F7u, 0xBF850001u, 0xDC69005Cu, 0x007C1F80u, 0xDC750050u,
    0x007C0C80u, 0xBEFE0001u, 0xBF850001u, 0xDC5D0040u, 0x007C0080u, 0xDC5D0050u,
    0x047C0080u, 0xBEFE0002u, 0xBF8907F7u, 0x5E000300u, 0x5E040702u, 0xBF8903F7u,
    0x5E0C0F06u, 0x5E080B04u, 0xBEFE0001u, 0xF8000003u, 0x80800200u, 0xF8000813u,
    0x80800604u, 0xBFB00000u,
};

typedef struct {
    const char     *name;
    const uint32_t *dwords;
    uint32_t        ndw;
    uint32_t        exec_bytes;
    uint32_t        wave_size;
    uint32_t        user_sgprs;
} nvmtl_g2_probe_isa_blob;

static inline nvmtl_g2_probe_isa_blob nvmtl_g2_probe_get_3d_vs_vbo_color_isa(void)
{
    nvmtl_g2_probe_isa_blob b = {
        "gfx_vs_3d_vbo_color", k_g2_3d_vs_vbo_color_isa,
        (uint32_t)(sizeof(k_g2_3d_vs_vbo_color_isa) / sizeof(k_g2_3d_vs_vbo_color_isa[0])),
        624u, 32u, 6u
    };
    return b;
}

static inline nvmtl_g2_probe_isa_blob nvmtl_g2_probe_get_3d_ps_vertex_color_isa(void)
{
    nvmtl_g2_probe_isa_blob b = {
        "gfx_ps_3d_vertex_color", k_g2_3d_ps_vertex_color_isa,
        (uint32_t)(sizeof(k_g2_3d_ps_vertex_color_isa) / sizeof(k_g2_3d_ps_vertex_color_isa[0])),
        120u, 32u, 0u
    };
    return b;
}

static inline nvmtl_g2_probe_isa_blob nvmtl_g2_probe_get_3d_ps_mrt2_color_isa(void)
{
    nvmtl_g2_probe_isa_blob b = {
        "gfx_ps_3d_mrt2_color", k_g2_3d_ps_mrt2_color_isa,
        (uint32_t)(sizeof(k_g2_3d_ps_mrt2_color_isa) / sizeof(k_g2_3d_ps_mrt2_color_isa[0])),
        608u, 32u, 0u
    };
    return b;
}

/* ISA blob offsets inside the 8 KiB ISA BO (256B aligned). */
#define NVMTL_G2_PROBE_VS3D_OFFSET       0x0000u
#define NVMTL_G2_PROBE_PS_VERTEX_OFFSET  0x0400u
#define NVMTL_G2_PROBE_PS_MRT2_OFFSET    0x0800u

/* ================================================================================================================== *
 * Pure-C Scene Layout, Metadata, Software Golden Rasterizer & Pixel Helpers (testable under ASan+UBSan)             *
 * ================================================================================================================== */

#define NVMTL_G2_PROBE_MAX_DRAWS          4u
#define NVMTL_G2_PROBE_MAX_RT             2u
#define NVMTL_G2_PROBE_MAX_SW_MESHES      4u
#define NVMTL_G2_PROBE_MAX_SW_VERTS       16u
#define NVMTL_G2_PROBE_MAX_VBO_VERTS      12u
#define NVMTL_G2_PROBE_MAX_IBO_U16        12u
#define NVMTL_G2_PROBE_ATTR_RING_BYTES    NVMTL_G2_ATTR_RING_DEFAULT_BYTES /* 768 KiB */
#define NVMTL_G2_PROBE_SCRATCH_WAVES      384u
#define NVMTL_G2_PROBE_SCRATCH_BYTES      3072u /* VS and MRT2 PS both have wave scratch = 3072 B */
#define NVMTL_G2_PROBE_SCRATCH_BO_BYTES   (2ull * 1024ull * 1024ull) /* 2 MiB >= 384 * 3072 = 1,179,648 B */
#define NVMTL_G2_PROBE_RT_WIDTH           256u
#define NVMTL_G2_PROBE_RT_HEIGHT          256u
#define NVMTL_G2_PROBE_RT_PITCH           1024u /* 256 px * 4 B, 256B aligned */
#define NVMTL_G2_PROBE_RT_BYTES           262144ull /* 256 * 256 * 4 */
#define NVMTL_G2_PROBE_DEPTH_BYTES        262144ull /* 256 * 256 * 4 (D32F) */

typedef struct {
    float pos[4];   /* clip-space (x, y, z, w) */
    float color[4]; /* vertex RGBA */
} nvmtl_g2_probe_vertex3d;
_Static_assert(sizeof(nvmtl_g2_probe_vertex3d) == 32u, "vertex3d must match AIR %struct.vtx3d (32 bytes)");

typedef enum {
    NVMTL_G2_SCENE_INDEXED_TRIANGLE_COLOR = 0,
    NVMTL_G2_SCENE_DEPTH_OCCLUSION        = 1,
    NVMTL_G2_SCENE_MRT2_DUAL_TARGET       = 2,
    NVMTL_G2_SCENE_FALLBACK_REJECTION     = 3,
    NVMTL_G2_SCENE_COUNT                  = 4,
} nvmtl_g2_scene_id;

typedef struct {
    nvmtl_g2_scene_id id;
    const char       *name;
    const char       *cli_key;
    uint32_t          rt_width;
    uint32_t          rt_height;
    uint32_t          rt_count;
    int               has_depth;
    int               expect_fallback;
    uint32_t          default_tol_lsb;
    float             clear_rgba[4];
} nvmtl_g2_scene_spec;

static inline void nvmtl_g2_probe_get_scene_spec(nvmtl_g2_scene_id id, nvmtl_g2_scene_spec *out)
{
    memset(out, 0, sizeof *out);
    out->id = id;
    out->rt_width = NVMTL_G2_PROBE_RT_WIDTH;
    out->rt_height = NVMTL_G2_PROBE_RT_HEIGHT;
    out->rt_count = 1u;
    out->clear_rgba[0] = 0.0f;
    out->clear_rgba[1] = 0.0f;
    out->clear_rgba[2] = 0.0f;
    out->clear_rgba[3] = 1.0f;
    out->default_tol_lsb = 2u;

    switch (id) {
    case NVMTL_G2_SCENE_INDEXED_TRIANGLE_COLOR:
        out->name = "3d-indexed-triangle-color";
        out->cli_key = "indexed";
        out->rt_count = 1u;
        out->has_depth = 0;
        out->expect_fallback = 0;
        break;
    case NVMTL_G2_SCENE_DEPTH_OCCLUSION:
        out->name = "3d-depth-occlusion";
        out->cli_key = "depth";
        out->rt_count = 1u;
        out->has_depth = 1;
        out->expect_fallback = 0;
        break;
    case NVMTL_G2_SCENE_MRT2_DUAL_TARGET:
        out->name = "3d-mrt2-dual-target";
        out->cli_key = "mrt2";
        out->rt_count = 2u;
        out->has_depth = 0;
        out->expect_fallback = 0;
        break;
    case NVMTL_G2_SCENE_FALLBACK_REJECTION:
    default:
        out->name = "3d-fallback-rejection";
        out->cli_key = "fallback";
        out->rt_count = 1u;
        out->has_depth = 0;
        out->expect_fallback = 1;
        break;
    }
}

typedef struct {
    uint64_t isa_va;                /* base VA of 8 KiB ISA BO (blobs at +0x0/+0x400/+0x800) */
    uint64_t vbo_va;
    uint64_t ibo_va;
    uint64_t rt_va[NVMTL_G2_PROBE_MAX_RT];
    uint64_t depth_va;
    uint64_t attr_ring_va;
    uint32_t attr_ring_bytes;
    uint64_t scratch_va;
    uint32_t scratch_waves;
    uint32_t scratch_bytes_per_wave;
    uint64_t fence_va;
    uint64_t fence_seq;
} nvmtl_g2_probe_vas;

typedef struct {
    nvmtl_g2_scene_spec    spec;
    nvmtl_g2_pass_desc_t   pass;
    nvmtl_g2_draw_t        draws[NVMTL_G2_PROBE_MAX_DRAWS];
    nvmtl_g2_probe_vertex3d vbo_data[NVMTL_G2_PROBE_MAX_VBO_VERTS];
    uint32_t               vbo_vertex_count;
    uint32_t               vbo_bytes;
    uint16_t               ibo_u16[NVMTL_G2_PROBE_MAX_IBO_U16];
    uint32_t               ibo_u16_count;
    uint32_t               ibo_bytes;

    nvmtl_g2_sw_scene_t    sw_scene;
    nvmtl_g2_sw_mesh_t     sw_meshes[NVMTL_G2_PROBE_MAX_SW_MESHES];
    nvmtl_g2_sw_vertex_t   sw_vertices[NVMTL_G2_PROBE_MAX_SW_VERTS];
    uint32_t               sw_mesh_count;
    uint32_t               rt_count;
    float                  clear_rgba[4];
} nvmtl_g2_probe_bundle;

/* Exact GFX11 metadata pinned from the dual-tree Stage 3 3D fixture outputs. */
static inline nvmtl_g2_vs_desc_t nvmtl_g2_probe_vs3d_desc(uint64_t isa_va, uint64_t vbo_va)
{
    nvmtl_g2_vs_desc_t v;
    memset(&v, 0, sizeof v);
    v.isa_va = isa_va;
    v.wave_size = 32u;
    v.rsrc1 = 0x082C0003u;
    v.rsrc2 = 0x0000000Du; /* SCRATCH_EN=1 (scratch=3072 B/wave) */
    v.rsrc3 = 0x003FFFFFu;
    v.rsrc4 = 0x03800001u; /* LATE_ALLOC_GS = 0 -> GE_PC_ALLOC OVERSUB_EN MUST be 0 */
    v.vs_param_exports = 1u;
    v.ubo_va = vbo_va; /* Vertex-buffer BDA in USER_DATA_GS[0:1] */
    v.user_sgpr_count = 6u; /* [0:1] VBO BDA + [2:5] attribute-ring V# */
    return v;
}

static inline nvmtl_g2_ps_desc_t nvmtl_g2_probe_ps_vertex_color_desc(uint64_t isa_va)
{
    nvmtl_g2_ps_desc_t p;
    memset(&p, 0, sizeof p);
    p.isa_va = isa_va;
    p.wave_size = 32u;
    p.rsrc1 = 0x002CC001u;
    p.rsrc2 = 0x00000000u;
    p.rsrc3 = 0x007F003Fu;
    p.rsrc4 = 0x00030000u;
    p.spi_ps_input_ena = 0x00000002u;  /* PERSP_CENTER_ENA */
    p.spi_ps_input_addr = 0x00000002u;
    p.num_interp = 1u;
    p.spi_shader_col_format = 0x00000004u; /* FP16_ABGR MRT0 */
    p.cb_shader_mask = 0x0000000Fu;
    p.db_shader_control = 0x00000010u;      /* EARLY_Z_THEN_LATE_Z */
    p.spi_baryc_cntl = NVMTL_G2_S_0286E0_POS_FLOAT_LOCATION(NVMTL_G2_V_0286E0_POS_FLOAT_LOCATION_SAMPLE);
    p.n_ps_input_cntl = 1u;
    p.ps_input_cntl[0] = 0u; /* varying_idx 0, persp center */
    p.ubo_va = 0ull;
    p.user_sgpr_count = 0u;
    return p;
}

static inline nvmtl_g2_ps_desc_t nvmtl_g2_probe_ps_mrt2_color_desc(uint64_t isa_va)
{
    nvmtl_g2_ps_desc_t p = nvmtl_g2_probe_ps_vertex_color_desc(isa_va);
    p.rsrc1 = 0x002C0003u;
    p.rsrc2 = 0x00000001u; /* SCRATCH_EN=1 (scratch=3072 B/wave) */
    p.rsrc3 = 0x007F003Fu;
    p.rsrc4 = 0x00070000u;
    p.spi_shader_col_format = 0x00000044u; /* FP16_ABGR MRT0 + MRT1 */
    p.cb_shader_mask = 0x000000FFu;
    return p;
}

static inline void nvmtl_g2_probe_sw_vertex_set(nvmtl_g2_sw_vertex_t *out, const float pos[4],
                                                const float col[4], int complement_rt1)
{
    memset(out, 0, sizeof *out);
    for (int c = 0; c < 4; c++) out->pos[c] = pos[c];
    for (int c = 0; c < 4; c++) out->color0[c] = col[c];
    if (complement_rt1) {
        out->color1[0] = 1.0f - col[0];
        out->color1[1] = 1.0f - col[1];
        out->color1[2] = 1.0f - col[2];
        out->color1[3] = 1.0f;
    } else {
        for (int c = 0; c < 4; c++) out->color1[c] = col[c];
    }
}

static inline void nvmtl_g2_probe_vbo_set(nvmtl_g2_probe_vertex3d *out, const float pos[4], const float col[4])
{
    for (int c = 0; c < 4; c++) { out->pos[c] = pos[c]; out->color[c] = col[c]; }
}

static inline void nvmtl_g2_probe_setup_common_pass(const nvmtl_g2_scene_spec *spec,
                                                    const nvmtl_g2_probe_vas *vas,
                                                    nvmtl_g2_probe_bundle *out)
{
    nvmtl_g2_pass_desc_t *p = &out->pass;

    p->color_target_count = spec->rt_count;
    for (uint32_t i = 0u; i < spec->rt_count && i < NVMTL_G2_PROBE_MAX_RT; i++) {
        nvmtl_g2_color_target_t *rt = &p->color_targets[i];
        memset(rt, 0, sizeof *rt);
        rt->gpu_va = vas->rt_va[i];
        rt->width = spec->rt_width;
        rt->height = spec->rt_height;
        rt->pitch_bytes = NVMTL_G2_PROBE_RT_PITCH;
        rt->format = NVMTL_G2_COLOR_FMT_BGRA8_UNORM;
        rt->blend = NVMTL_G2_BLEND_OPAQUE;
        rt->write_mask = 0xFu;
    }

    memset(&p->depth_target, 0, sizeof p->depth_target);
    if (spec->has_depth) {
        p->depth_target.format = NVMTL_G2_DEPTH_FMT_D32F;
        p->depth_target.z_gpu_va = vas->depth_va;
        p->depth_target.stencil_gpu_va = 0ull;
        p->depth_target.width = spec->rt_width;
        p->depth_target.height = spec->rt_height;
        p->depth_target.z_sw_mode = NVMTL_G2_ADDR_SW_64KB_Z_X; /* GFX11 requires 64KB_Z_X (24), never linear */
        p->depth_target.s_sw_mode = NVMTL_G2_ADDR_SW_64KB_Z_X;
        p->depth_target.clear_depth = 1.0f;
        p->depth_target.clear_stencil = 0u;
    }

    p->sample_count = 1u;
    p->viewport.x = 0.0f;
    p->viewport.y = 0.0f;
    p->viewport.width = (float)spec->rt_width;
    p->viewport.height = (float)spec->rt_height;
    p->viewport.min_depth = 0.0f;
    p->viewport.max_depth = 1.0f;
    p->has_scissor = 0;
    p->raster.cull_mode = NVMTL_G2_CULL_BACK;
    p->raster.front_face = NVMTL_G2_FRONT_FACE_CW; /* screen-space y-down: area > 0 = CW = front */
    p->raster.provoking_vtx_last = 0;

    memset(&p->depth_stencil, 0, sizeof p->depth_stencil);
    p->depth_stencil.depth_compare_op = NVMTL_G2_CMP_LESS;
    if (spec->has_depth) {
        p->depth_stencil.depth_test_enable = 1;
        p->depth_stencil.depth_write_enable = 1;
    }

    p->attr_ring_va = vas->attr_ring_va;
    p->attr_ring_bytes = vas->attr_ring_bytes;
    p->scratch_va = vas->scratch_va;
    p->scratch_waves = vas->scratch_waves;
    p->scratch_bytes_per_wave = vas->scratch_bytes_per_wave;
    p->fence_va = vas->fence_va;
    p->fence_seq = vas->fence_seq;
    p->draw_count = 0u;
    p->draws = out->draws;

    memset(&out->sw_scene, 0, sizeof out->sw_scene);
    out->sw_scene.width = spec->rt_width;
    out->sw_scene.height = spec->rt_height;
    out->sw_scene.raster = p->raster;
    out->sw_scene.depth_stencil = p->depth_stencil;
    out->sw_scene.blend_rt0 = NVMTL_G2_BLEND_OPAQUE;
    out->sw_scene.blend_rt1 = NVMTL_G2_BLEND_OPAQUE;
    out->sw_scene.has_scissor = 0;
    out->sw_scene.meshes = out->sw_meshes;
    out->rt_count = spec->rt_count;
    for (int c = 0; c < 4; c++) out->clear_rgba[c] = spec->clear_rgba[c];
}

static inline int nvmtl_g2_probe_build_scene(const nvmtl_g2_scene_spec *spec,
                                             const nvmtl_g2_probe_vas *vas,
                                             nvmtl_g2_probe_bundle *out)
{
    if (!spec || !vas || !out) return 0;
    memset(out, 0, sizeof *out);
    out->spec = *spec;
    nvmtl_g2_probe_setup_common_pass(spec, vas, out);

    const uint64_t vs_va = vas->isa_va + NVMTL_G2_PROBE_VS3D_OFFSET;
    const uint64_t ps_vertex_va = vas->isa_va + NVMTL_G2_PROBE_PS_VERTEX_OFFSET;
    const uint64_t ps_mrt2_va = vas->isa_va + NVMTL_G2_PROBE_PS_MRT2_OFFSET;

    /* Scene 4 reuses the valid Scene 1 layout as its mutation base for fail-closed checks. */
    const nvmtl_g2_scene_id shape = spec->expect_fallback ? NVMTL_G2_SCENE_INDEXED_TRIANGLE_COLOR : spec->id;

    if (shape == NVMTL_G2_SCENE_INDEXED_TRIANGLE_COLOR) {
        /* Vertices are in Metal clip space (+Y up; the G2 pass programs PA_CL_VPORT_YSCALE = -h/2, matching the
         * RADV path's negative-height Vulkan viewport, so clip +Y is the framebuffer TOP and PA_SU_SC_MODE_CNTL
         * FACE=1 (CW) means visually clockwise on screen).
         * VBO[0] is unused padding (base_vertex=1); VBO[1..3] front screen-space CW triangle (top-left);
         * VBO[4..6] screen-space CCW backface triangle (bottom-right, culled). */
        const float fpos[3][4] = {
            { -0.8f,  0.8f, 0.5f, 1.0f },
            {  0.2f,  0.8f, 0.5f, 1.0f },
            { -0.8f, -0.2f, 0.5f, 1.0f },
        };
        const float fcol[3][4] = {
            { 1.0f, 0.0f, 0.0f, 1.0f },
            { 0.0f, 1.0f, 0.0f, 1.0f },
            { 0.0f, 0.0f, 1.0f, 1.0f },
        };
        const float bpos[3][4] = {
            { 0.8f,  0.8f, 0.5f, 1.0f },
            { 0.2f, -0.8f, 0.5f, 1.0f },
            { 0.8f, -0.8f, 0.5f, 1.0f },
        };
        const float bcol[3][4] = {
            { 1.0f, 1.0f, 0.0f, 1.0f },
            { 1.0f, 0.0f, 1.0f, 1.0f },
            { 0.0f, 1.0f, 1.0f, 1.0f },
        };

        memset(&out->vbo_data[0], 0, sizeof out->vbo_data[0]);
        nvmtl_g2_probe_sw_vertex_set(&out->sw_vertices[0], out->vbo_data[0].pos, out->vbo_data[0].color, 0);
        for (int i = 0; i < 3; i++) {
            nvmtl_g2_probe_vbo_set(&out->vbo_data[1 + i], fpos[i], fcol[i]);
            nvmtl_g2_probe_sw_vertex_set(&out->sw_vertices[1 + i], fpos[i], fcol[i], 0);
            nvmtl_g2_probe_vbo_set(&out->vbo_data[4 + i], bpos[i], bcol[i]);
            nvmtl_g2_probe_sw_vertex_set(&out->sw_vertices[4 + i], bpos[i], bcol[i], 0);
        }
        out->vbo_vertex_count = 7u;
        out->vbo_bytes = 7u * (uint32_t)sizeof(nvmtl_g2_probe_vertex3d);
        out->sw_mesh_count = 0u;
        out->sw_scene.mesh_count = 0u;
        {
            uint32_t n = 0u;
            /* base_vertex=1 maps {0,1,2} -> {1,2,3} (front) and {3,4,5} -> {4,5,6} (back, culled). */
            out->ibo_u16[n++] = 0u; out->ibo_u16[n++] = 1u; out->ibo_u16[n++] = 2u;
            out->ibo_u16[n++] = 3u; out->ibo_u16[n++] = 4u; out->ibo_u16[n++] = 5u;
            out->ibo_u16_count = n;
            out->ibo_bytes = n * 2u;
        }

        nvmtl_g2_draw_t *d = &out->draws[0];
        memset(d, 0, sizeof *d);
        d->vs = nvmtl_g2_probe_vs3d_desc(vs_va, vas->vbo_va);
        d->ps = nvmtl_g2_probe_ps_vertex_color_desc(ps_vertex_va);
        d->prim_type = NVMTL_G2_PRIM_TRILIST;
        d->vbo_count = 0u;
        d->index_type = NVMTL_G2_INDEX_UINT16;
        d->ibo_va = vas->ibo_va;
        d->ibo_max_indices = out->ibo_u16_count;
        d->vertex_or_index_count = out->ibo_u16_count;
        d->base_vertex = 1;
        d->instance_count = 1u;
        d->first_instance = 0u;
        out->pass.draw_count = 1u;

        nvmtl_g2_sw_mesh_t *m = &out->sw_meshes[0];
        memset(m, 0, sizeof *m);
        m->vertices = out->sw_vertices;
        m->vertex_count = 7u;
        m->indices_u16 = out->ibo_u16;
        m->indices_u32 = NULL;
        m->index_count = out->ibo_u16_count;
        m->base_vertex = 1;
        out->sw_mesh_count = 1u;
        out->sw_scene.mesh_count = 1u;
    } else if (shape == NVMTL_G2_SCENE_DEPTH_OCCLUSION) {
        /* Draw 0: z_far=0.8 blue large triangle; Draw 1: z_near=0.2 red small triangle;
         * Draw 2: z_behind=0.9 green large triangle (must fail LESS test everywhere). */
        const float a_vals[3] = { 0.8f, 0.4f, 0.8f };
        const float z_vals[3] = { 0.8f, 0.2f, 0.9f };
        const float cols[3][4] = {
            { 0.0f, 0.0f, 1.0f, 1.0f },
            { 1.0f, 0.0f, 0.0f, 1.0f },
            { 0.0f, 1.0f, 0.0f, 1.0f },
        };
        for (int d = 0; d < 3; d++) {
            const float a = a_vals[d];
            const float z = z_vals[d];
            /* Metal clip space (+Y up): clip -a is the framebuffer top under PA_CL_VPORT_YSCALE = -h/2, so the
             * triangle covers top-left / top-right / bottom-centre on screen (visually clockwise = front). */
            const float pos[3][4] = {
                { -a,  a, z, 1.0f },
                {  a,  a, z, 1.0f },
                { 0.0f, -a, z, 1.0f },
            };
            for (int v = 0; v < 3; v++) {
                const int idx = d * 3 + v;
                nvmtl_g2_probe_vbo_set(&out->vbo_data[idx], pos[v], cols[d]);
                nvmtl_g2_probe_sw_vertex_set(&out->sw_vertices[idx], pos[v], cols[d], 0);
            }
            nvmtl_g2_draw_t *dr = &out->draws[d];
            memset(dr, 0, sizeof *dr);
            dr->vs = nvmtl_g2_probe_vs3d_desc(vs_va, vas->vbo_va + (uint64_t)d * 3ull * sizeof(nvmtl_g2_probe_vertex3d));
            dr->ps = nvmtl_g2_probe_ps_vertex_color_desc(ps_vertex_va);
            dr->prim_type = NVMTL_G2_PRIM_TRILIST;
            dr->vbo_count = 0u;
            dr->index_type = NVMTL_G2_INDEX_NONE;
            dr->vertex_or_index_count = 3u;
            dr->base_vertex = 0;
            dr->instance_count = 1u;
            dr->first_instance = 0u;

            nvmtl_g2_sw_mesh_t *m = &out->sw_meshes[d];
            memset(m, 0, sizeof *m);
            m->vertices = &out->sw_vertices[d * 3];
            m->vertex_count = 3u;
            m->indices_u16 = NULL;
            m->indices_u32 = NULL;
            m->index_count = 0u;
            m->base_vertex = 0;
        }
        out->vbo_vertex_count = 9u;
        out->vbo_bytes = 9u * (uint32_t)sizeof(nvmtl_g2_probe_vertex3d);
        out->pass.draw_count = 3u;
        out->sw_mesh_count = 3u;
        out->sw_scene.mesh_count = 3u;
        out->sw_scene.blend_rt0 = NVMTL_G2_BLEND_OPAQUE;
    } else if (shape == NVMTL_G2_SCENE_MRT2_DUAL_TARGET) {
        /* Metal clip space (+Y up): clip +Y is the framebuffer top (PA_CL_VPORT_YSCALE = -h/2). */
        const float pos[3][4] = {
            { -0.7f,  0.7f, 0.5f, 1.0f },
            {  0.7f,  0.7f, 0.5f, 1.0f },
            {  0.0f, -0.7f, 0.5f, 1.0f },
        };
        const float col[3][4] = {
            { 1.0f, 0.0f, 0.0f, 1.0f },
            { 0.0f, 1.0f, 0.0f, 1.0f },
            { 0.0f, 0.0f, 1.0f, 1.0f },
        };
        for (int v = 0; v < 3; v++) {
            nvmtl_g2_probe_vbo_set(&out->vbo_data[v], pos[v], col[v]);
            nvmtl_g2_probe_sw_vertex_set(&out->sw_vertices[v], pos[v], col[v], 1);
        }
        out->vbo_vertex_count = 3u;
        out->vbo_bytes = 3u * (uint32_t)sizeof(nvmtl_g2_probe_vertex3d);

        nvmtl_g2_draw_t *d = &out->draws[0];
        memset(d, 0, sizeof *d);
        d->vs = nvmtl_g2_probe_vs3d_desc(vs_va, vas->vbo_va);
        d->ps = nvmtl_g2_probe_ps_mrt2_color_desc(ps_mrt2_va);
        d->prim_type = NVMTL_G2_PRIM_TRILIST;
        d->vbo_count = 0u;
        d->index_type = NVMTL_G2_INDEX_NONE;
        d->vertex_or_index_count = 3u;
        d->base_vertex = 0;
        d->instance_count = 1u;
        d->first_instance = 0u;
        out->pass.draw_count = 1u;

        nvmtl_g2_sw_mesh_t *m = &out->sw_meshes[0];
        memset(m, 0, sizeof *m);
        m->vertices = out->sw_vertices;
        m->vertex_count = 3u;
        m->indices_u16 = NULL;
        m->indices_u32 = NULL;
        m->index_count = 0u;
        m->base_vertex = 0;
        out->sw_mesh_count = 1u;
        out->sw_scene.mesh_count = 1u;
    } else {
        return 0; /* unreachable for shape */
    }
    return 1;
}

static inline void nvmtl_g2_probe_make_fake_vas(const nvmtl_g2_scene_spec *spec, nvmtl_g2_probe_vas *vas)
{
    memset(vas, 0, sizeof *vas);
    vas->isa_va               = 0x0000000100010000ull;
    vas->vbo_va               = 0x0000000100020000ull;
    vas->ibo_va               = 0x0000000100030000ull;
    vas->rt_va[0]             = 0x0000000100100000ull;
    vas->rt_va[1]             = 0x0000000100200000ull;
    vas->depth_va             = 0x0000000100300000ull; /* 64 KiB aligned */
    vas->attr_ring_bytes      = NVMTL_G2_PROBE_ATTR_RING_BYTES;
    vas->attr_ring_va         = 0xFFFF800000000000ull + (uint64_t)spec->id * (uint64_t)vas->attr_ring_bytes;
    vas->scratch_va           = 0x0000000100400000ull;
    vas->scratch_waves        = NVMTL_G2_PROBE_SCRATCH_WAVES;
    vas->scratch_bytes_per_wave = NVMTL_G2_PROBE_SCRATCH_BYTES;
    vas->fence_va             = 0x0000000100500000ull;
    vas->fence_seq            = 0x0000016100000001ull + (uint64_t)spec->id;
}

static inline uint8_t nvmtl_g2_probe_quantize_unorm8(float x)
{
    if (isnan(x) || x <= 0.0f) return 0u;
    if (x >= 1.0f) return 255u;
    const float c = x * 255.0f + 0.5f;
    if (c <= 0.0f) return 0u;
    if (c >= 255.0f) return 255u;
    return (uint8_t)c;
}

static inline void nvmtl_g2_probe_fill_clear_rgba(uint8_t *buf, uint32_t width, uint32_t height,
                                                  const float clear_rgba[4])
{
    const uint8_t px[4] = {
        nvmtl_g2_probe_quantize_unorm8(clear_rgba[0]),
        nvmtl_g2_probe_quantize_unorm8(clear_rgba[1]),
        nvmtl_g2_probe_quantize_unorm8(clear_rgba[2]),
        nvmtl_g2_probe_quantize_unorm8(clear_rgba[3]),
    };
    const size_t n = (size_t)width * (size_t)height;
    for (size_t i = 0u; i < n; i++) {
        buf[i * 4u + 0u] = px[0];
        buf[i * 4u + 1u] = px[1];
        buf[i * 4u + 2u] = px[2];
        buf[i * 4u + 3u] = px[3];
    }
}

static inline void nvmtl_g2_probe_fill_clear_bgra_mem(uint8_t *buf, uint32_t width, uint32_t height,
                                                      const float clear_rgba[4])
{
    const uint8_t px[4] = {
        nvmtl_g2_probe_quantize_unorm8(clear_rgba[0]),
        nvmtl_g2_probe_quantize_unorm8(clear_rgba[1]),
        nvmtl_g2_probe_quantize_unorm8(clear_rgba[2]),
        nvmtl_g2_probe_quantize_unorm8(clear_rgba[3]),
    };
    const size_t n = (size_t)width * (size_t)height;
    for (size_t i = 0u; i < n; i++) {
        buf[i * 4u + 0u] = px[2]; /* B */
        buf[i * 4u + 1u] = px[1]; /* G */
        buf[i * 4u + 2u] = px[0]; /* R */
        buf[i * 4u + 3u] = px[3]; /* A */
    }
}

static inline void nvmtl_g2_probe_fill_depth_one(uint8_t *depth_mem, size_t bytes)
{
    /* All 32-bit words equal 1.0f; uniform across any GFX11 64KB_Z_X swizzle permutation. */
    const uint32_t one = 0x3F800000u;
    const size_t n = bytes / 4u;
    uint32_t *w = (uint32_t *)depth_mem;
    for (size_t i = 0u; i < n; i++) w[i] = one;
}

static inline int nvmtl_g2_probe_depth_buffer_changed(const uint8_t *depth_mem, size_t bytes)
{
    const uint32_t one = 0x3F800000u;
    const size_t n = bytes / 4u;
    const uint32_t *w = (const uint32_t *)depth_mem;
    for (size_t i = 0u; i < n; i++) {
        if (w[i] != one) return 1;
    }
    return 0;
}

static inline nvmtl_g2_status_t nvmtl_g2_probe_render_golden(const nvmtl_g2_probe_bundle *b,
                                                             uint8_t *rt0_rgba, uint8_t *rt1_rgba,
                                                             float *depth_f32)
{
    if (!b || !rt0_rgba) return NVMTL_G2_ERR_ARG;
    const uint32_t w = b->spec.rt_width;
    const uint32_t h = b->spec.rt_height;
    nvmtl_g2_probe_fill_clear_rgba(rt0_rgba, w, h, b->clear_rgba);
    if (rt1_rgba) nvmtl_g2_probe_fill_clear_rgba(rt1_rgba, w, h, b->clear_rgba);
    if (depth_f32) {
        const size_t n = (size_t)w * (size_t)h;
        for (size_t i = 0u; i < n; i++) depth_f32[i] = 1.0f;
    }
    if (b->spec.expect_fallback) return NVMTL_G2_OK;
    return nvmtl_g2_sw_render_scene(&b->sw_scene, rt0_rgba, (b->rt_count > 1u) ? rt1_rgba : NULL,
                                    depth_f32, NULL);
}

static inline const uint8_t *nvmtl_g2_probe_px_rgba(const uint8_t *buf, uint32_t w, uint32_t x, uint32_t y)
{
    return buf + (((size_t)y * (size_t)w + (size_t)x) * 4u);
}

static inline int nvmtl_g2_probe_check_golden(const nvmtl_g2_probe_bundle *b,
                                              const uint8_t *rt0_rgba, const uint8_t *rt1_rgba,
                                              const float *depth_f32,
                                              char *why, size_t why_len)
{
    if (why && why_len) why[0] = 0;
    const uint32_t w = b->spec.rt_width;
    const uint8_t clear[4] = {
        nvmtl_g2_probe_quantize_unorm8(b->clear_rgba[0]),
        nvmtl_g2_probe_quantize_unorm8(b->clear_rgba[1]),
        nvmtl_g2_probe_quantize_unorm8(b->clear_rgba[2]),
        nvmtl_g2_probe_quantize_unorm8(b->clear_rgba[3]),
    };
    if (b->spec.expect_fallback) return 1;

    if (b->spec.id == NVMTL_G2_SCENE_INDEXED_TRIANGLE_COLOR) {
        const uint8_t *front = nvmtl_g2_probe_px_rgba(rt0_rgba, w, 60u, 60u);
        const uint8_t *culled = nvmtl_g2_probe_px_rgba(rt0_rgba, w, 205u, 160u);
        if (front[0] == clear[0] && front[1] == clear[1] && front[2] == clear[2]) {
            if (why && why_len) snprintf(why, why_len, "scene1 front pixel (60,60) untouched");
            return 0;
        }
        if (front[3] != 255u) {
            if (why && why_len) snprintf(why, why_len, "scene1 front pixel alpha=%u", (unsigned)front[3]);
            return 0;
        }
        for (int c = 0; c < 4; c++) {
            if (culled[c] != clear[c]) {
                if (why && why_len) snprintf(why, why_len, "scene1 culled backface pixel (205,160) changed ch%d=%u",
                                             c, (unsigned)culled[c]);
                return 0;
            }
        }
        return 1;
    }

    if (b->spec.id == NVMTL_G2_SCENE_DEPTH_OCCLUSION) {
        const uint8_t *center = nvmtl_g2_probe_px_rgba(rt0_rgba, w, 128u, 128u);
        const uint8_t *ring = nvmtl_g2_probe_px_rgba(rt0_rgba, w, 60u, 50u);
        const uint8_t *corner = nvmtl_g2_probe_px_rgba(rt0_rgba, w, 10u, 10u);
        if (!(center[0] == 255u && center[1] == 0u && center[2] == 0u && center[3] == 255u)) {
            if (why && why_len) snprintf(why, why_len, "scene2 center not near red: (%u,%u,%u,%u)",
                                         center[0], center[1], center[2], center[3]);
            return 0;
        }
        if (!(ring[0] == 0u && ring[1] == 0u && ring[2] == 255u && ring[3] == 255u)) {
            if (why && why_len) snprintf(why, why_len, "scene2 ring not far blue: (%u,%u,%u,%u)",
                                         ring[0], ring[1], ring[2], ring[3]);
            return 0;
        }
        for (int c = 0; c < 4; c++) {
            if (corner[c] != clear[c]) {
                if (why && why_len) snprintf(why, why_len, "scene2 background pixel changed ch%d", c);
                return 0;
            }
        }
        if (depth_f32) {
            const float dz_c = depth_f32[(size_t)128u * (size_t)w + 128u];
            const float dz_r = depth_f32[(size_t)50u * (size_t)w + 60u];
            const float dz_b = depth_f32[(size_t)10u * (size_t)w + 10u];
            if (fabsf(dz_c - 0.2f) > 0.01f || fabsf(dz_r - 0.8f) > 0.01f || fabsf(dz_b - 1.0f) > 1e-6f) {
                if (why && why_len) snprintf(why, why_len, "scene2 depth center=%.4f ring=%.4f bg=%.4f",
                                             (double)dz_c, (double)dz_r, (double)dz_b);
                return 0;
            }
        }
        return 1;
    }

    if (b->spec.id == NVMTL_G2_SCENE_MRT2_DUAL_TARGET) {
        const uint8_t *c0 = nvmtl_g2_probe_px_rgba(rt0_rgba, w, 128u, 128u);
        const uint8_t *c1 = nvmtl_g2_probe_px_rgba(rt1_rgba, w, 128u, 128u);
        const uint8_t *bg0 = nvmtl_g2_probe_px_rgba(rt0_rgba, w, 10u, 10u);
        const uint8_t *bg1 = nvmtl_g2_probe_px_rgba(rt1_rgba, w, 10u, 10u);
        if (c0[0] == clear[0] && c0[1] == clear[1] && c0[2] == clear[2] && c0[3] == clear[3]) {
            if (why && why_len) snprintf(why, why_len, "scene3 MRT0 center untouched");
            return 0;
        }
        if (c1[0] == 0u && c1[1] == 0u && c1[2] == 0u && c1[3] == 0u) {
            if (why && why_len) snprintf(why, why_len, "scene3 MRT1 center all zero");
            return 0;
        }
        for (int c = 0; c < 3; c++) {
            const int sum = (int)c0[c] + (int)c1[c];
            if (sum < 254 || sum > 256) {
                if (why && why_len) snprintf(why, why_len, "scene3 MRT complement ch%d sum=%d (%u+%u)",
                                             c, sum, (unsigned)c0[c], (unsigned)c1[c]);
                return 0;
            }
        }
        if (c0[3] != 255u || c1[3] != 255u) {
            if (why && why_len) snprintf(why, why_len, "scene3 MRT alphas=%u,%u", c0[3], c1[3]);
            return 0;
        }
        for (int c = 0; c < 4; c++) {
            if (bg0[c] != clear[c] || bg1[c] != clear[c]) {
                if (why && why_len) snprintf(why, why_len, "scene3 MRT background changed ch%d", c);
                return 0;
            }
        }
        return 1;
    }

    return 1;
}

typedef struct {
    uint64_t total_pixels;
    uint64_t exact_matches;
    uint64_t within_tol_matches;
    uint64_t mismatches;
    uint32_t max_channel_delta;
    int      has_mismatch;
    uint32_t first_bad_x;
    uint32_t first_bad_y;
    uint32_t first_bad_got;  /* 0xAARRGGBB decoded from comparison order (r|g<<8|b<<16|a<<24) */
    uint32_t first_bad_want;
} nvmtl_g2_probe_compare_report;

/* Compare hardware BGRA8 memory against software golden RGBA8 pixels within tol_lsb per channel. */
static inline int nvmtl_g2_probe_compare_bgra_to_rgba(const uint8_t *hw_bgra, const uint8_t *sw_rgba,
                                                      uint32_t width, uint32_t height, uint32_t tol_lsb,
                                                      nvmtl_g2_probe_compare_report *out)
{
    nvmtl_g2_probe_compare_report rep;
    memset(&rep, 0, sizeof rep);
    if (!hw_bgra || !sw_rgba || width == 0u || height == 0u) {
        if (out) *out = rep;
        return 0;
    }
    const size_t n = (size_t)width * (size_t)height;
    for (size_t i = 0u; i < n; i++) {
        const uint8_t *h = hw_bgra + i * 4u;
        const uint8_t *s = sw_rgba + i * 4u;
        const uint8_t rgba[4] = { h[2], h[1], h[0], h[3] };
        rep.total_pixels++;
        uint32_t max_d = 0u;
        for (int c = 0; c < 4; c++) {
            const uint32_t d = (rgba[c] >= s[c]) ? (uint32_t)(rgba[c] - s[c]) : (uint32_t)(s[c] - rgba[c]);
            if (d > max_d) max_d = d;
        }
        if (max_d == 0u) {
            rep.exact_matches++;
            rep.within_tol_matches++;
        } else {
            if (max_d > rep.max_channel_delta) rep.max_channel_delta = max_d;
            if (max_d <= tol_lsb) {
                rep.within_tol_matches++;
            } else {
                rep.mismatches++;
                if (!rep.has_mismatch) {
                    rep.has_mismatch = 1;
                    rep.first_bad_x = (uint32_t)(i % (size_t)width);
                    rep.first_bad_y = (uint32_t)(i / (size_t)width);
                    rep.first_bad_got = (uint32_t)rgba[0] | ((uint32_t)rgba[1] << 8) |
                                        ((uint32_t)rgba[2] << 16) | ((uint32_t)rgba[3] << 24);
                    rep.first_bad_want = (uint32_t)s[0] | ((uint32_t)s[1] << 8) |
                                         ((uint32_t)s[2] << 16) | ((uint32_t)s[3] << 24);
                }
            }
        }
    }
    if (out) *out = rep;
    return (rep.mismatches == 0u) ? 1 : 0;
}

static inline uint32_t nvmtl_g2_probe_pack_rgba(const uint8_t px[4])
{
    return (uint32_t)px[0] | ((uint32_t)px[1] << 8) | ((uint32_t)px[2] << 16) | ((uint32_t)px[3] << 24);
}

static inline int nvmtl_g2_probe_check_vinfo(const nvmtl_g2_scene_spec *spec,
                                             const nvmtl_g2_validate_info_t *vinfo,
                                             uint64_t attr_ring_va,
                                             char *why, size_t why_len)
{
    if (why && why_len) why[0] = 0;
    const uint32_t want_ring_base = NVMTL_G2_ATTR_RING_BASE_ENCODE(attr_ring_va);
    if (vinfo->attr_ring_base_val != want_ring_base) {
        if (why && why_len) snprintf(why, why_len, "SPI_ATTRIBUTE_RING_BASE=0x%08X expected 0x%08X",
                                     vinfo->attr_ring_base_val, want_ring_base);
        return 0;
    }
    if (!vinfo->saw_spi_baryc_cntl || vinfo->spi_baryc_cntl_val != 0x00020000u) {
        if (why && why_len) snprintf(why, why_len, "SPI_BARYC_CNTL=0x%08X expected 0x00020000",
                                     vinfo->spi_baryc_cntl_val);
        return 0;
    }
    if (!vinfo->saw_ge_pc_alloc || vinfo->ge_pc_alloc_val != 0u) {
        if (why && why_len) snprintf(why, why_len, "GE_PC_ALLOC=0x%08X expected 0 (late_alloc=0 -> OVERSUB_EN=0)",
                                     vinfo->ge_pc_alloc_val);
        return 0;
    }
    if (!vinfo->saw_spi_ps_input || vinfo->last_ps_input_ena != 0x00000002u ||
        vinfo->last_ps_input_addr != 0x00000002u) {
        if (why && why_len) snprintf(why, why_len, "SPI_PS_INPUT ena=0x%08X addr=0x%08X",
                                     vinfo->last_ps_input_ena, vinfo->last_ps_input_addr);
        return 0;
    }
    if (!vinfo->saw_vgt_flush || !vinfo->saw_eop_after_last_draw ||
        !vinfo->saw_acq_after_last_draw || !vinfo->saw_fence_after_last_draw ||
        !vinfo->saw_eop_fence_write) {
        if (why && why_len) snprintf(why, why_len, "split PWS+fence ordering incomplete (flush=%d eop=%d acq=%d fence=%d)",
                                     vinfo->saw_vgt_flush, vinfo->saw_eop_after_last_draw,
                                     vinfo->saw_acq_after_last_draw, vinfo->saw_fence_after_last_draw);
        return 0;
    }
    if (spec->id == NVMTL_G2_SCENE_INDEXED_TRIANGLE_COLOR) {
        if (vinfo->draw_indexed_count != 1u || vinfo->last_vgt_index_type != NVMTL_G2_V_03090C_VGT_INDEX_16) {
            if (why && why_len) snprintf(why, why_len, "scene1 indexed draw count=%u idx_type=%u",
                                         vinfo->draw_indexed_count, vinfo->last_vgt_index_type);
            return 0;
        }
        if (vinfo->cb_target_mask_val != 0xFu || vinfo->cb_shader_mask_val != 0xFu) {
            if (why && why_len) snprintf(why, why_len, "scene1 CB masks target=0x%X shader=0x%X",
                                         vinfo->cb_target_mask_val, vinfo->cb_shader_mask_val);
            return 0;
        }
    } else if (spec->id == NVMTL_G2_SCENE_DEPTH_OCCLUSION) {
        const uint32_t zfmt = vinfo->db_z_info_val & 0x3u;
        const uint32_t zsw = (vinfo->db_z_info_val >> 4) & 0x1Fu;
        if (zfmt != NVMTL_G2_V_028040_Z_32_FLOAT || zsw != NVMTL_G2_ADDR_SW_64KB_Z_X ||
            (vinfo->db_z_info_val & NVMTL_G2_S_028040_ITERATE_256(1u)) == 0u) {
            if (why && why_len) snprintf(why, why_len, "scene2 DB_Z_INFO=0x%08X fmt=%u sw_mode=%u iterate256=%u",
                                         vinfo->db_z_info_val, zfmt, zsw,
                                         (vinfo->db_z_info_val & NVMTL_G2_S_028040_ITERATE_256(1u)) != 0u);
            return 0;
        }
        if ((vinfo->db_stencil_info_val & 0x1u) != NVMTL_G2_V_028044_STENCIL_INVALID) {
            if (why && why_len) snprintf(why, why_len, "scene2 DB_STENCIL_INFO=0x%08X expected stencil invalid",
                                         vinfo->db_stencil_info_val);
            return 0;
        }
        if ((vinfo->db_depth_control_val & (NVMTL_G2_S_028800_Z_ENABLE(1u) |
                                            NVMTL_G2_S_028800_Z_WRITE_ENABLE(1u))) !=
            (NVMTL_G2_S_028800_Z_ENABLE(1u) | NVMTL_G2_S_028800_Z_WRITE_ENABLE(1u)) ||
            (vinfo->db_depth_control_val & NVMTL_G2_S_028800_ZFUNC(7u)) != NVMTL_G2_S_028800_ZFUNC(NVMTL_G2_CMP_LESS)) {
            if (why && why_len) snprintf(why, why_len, "scene2 DB_DEPTH_CONTROL=0x%08X", vinfo->db_depth_control_val);
            return 0;
        }
        if (!vinfo->saw_db_flush_ts) {
            if (why && why_len) snprintf(why, why_len, "scene2 missing GFX11 DB flush event");
            return 0;
        }
        if (vinfo->draw_auto_count != 3u || vinfo->cb_target_mask_val != 0xFu || vinfo->cb_shader_mask_val != 0xFu) {
            if (why && why_len) snprintf(why, why_len, "scene2 draw_auto=%u cb target=0x%X shader=0x%X",
                                         vinfo->draw_auto_count, vinfo->cb_target_mask_val, vinfo->cb_shader_mask_val);
            return 0;
        }
    } else if (spec->id == NVMTL_G2_SCENE_MRT2_DUAL_TARGET) {
        if (vinfo->cb_target_mask_val != 0xFFu || vinfo->cb_shader_mask_val != 0xFFu ||
            (vinfo->cb_base_mask & 0x3u) != 0x3u) {
            if (why && why_len) snprintf(why, why_len, "scene3 MRT masks target=0x%X shader=0x%X cb_bases=0x%X",
                                         vinfo->cb_target_mask_val, vinfo->cb_shader_mask_val, vinfo->cb_base_mask);
            return 0;
        }
    }
    return 1;
}

/* Patch the last PWS_ENABLE=1 RELEASE_MEM packet into a forbidden merged PWS + 64-bit fence packet. */
static inline int nvmtl_g2_probe_patch_merged_pws_fence(uint32_t *ib, size_t ndw, uint32_t *out_dw)
{
    if (!ib || ndw == 0u) return 0;
    size_t pos = 0u;
    int last_pws = -1;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        if ((hdr >> 30) != NVMTL_GFX11_PKT3_TYPE3) return 0;
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload_dw = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (pos + 1u + (size_t)payload_dw > ndw) return 0;
        if (op == NVMTL_GFX11_PKT3_RELEASE_MEM && payload_dw == 7u) {
            const uint32_t w1 = ib[pos + 1u];
            if ((w1 & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) != 0u) last_pws = (int)pos;
        }
        pos += 1u + (size_t)payload_dw;
    }
    if (last_pws < 0) return 0;
    ib[(size_t)last_pws + 2u] = NVMTL_G2_S_492_DST_SEL(0u) |
                                NVMTL_G2_S_492_INT_SEL(0u) |
                                NVMTL_G2_S_492_DATA_SEL(NVMTL_G2_V_492_DATA_64BIT);
    if (out_dw) *out_dw = (uint32_t)last_pws;
    return 1;
}

static inline int nvmtl_g2_probe_expect_ineligible(const nvmtl_g2_pass_desc_t *pass,
                                                   uint32_t want_mask,
                                                   nvmtl_g2_status_t *out_st,
                                                   uint32_t *out_mask,
                                                   size_t *out_ndw)
{
    uint32_t words[512];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, words, sizeof(words) / sizeof(words[0]));
    nvmtl_g2_eligibility_t elig;
    memset(&elig, 0, sizeof elig);
    const nvmtl_g2_status_t st = nvmtl_g2_emit_pass(&ib, pass, &elig);
    if (out_st) *out_st = st;
    if (out_mask) *out_mask = elig.reject_mask;
    if (out_ndw) *out_ndw = ib.ndw;
    return (st == NVMTL_G2_ERR_INELIGIBLE && (elig.reject_mask & want_mask) == want_mask && ib.ndw == 0u) ? 1 : 0;
}

typedef struct {
    int      msaa_ok;
    int      spi_0f00_ok;
    int      spi_1000_ok;
    int      merged_pws_ok;
    uint32_t msaa_mask;
    uint32_t spi_0f00_mask;
    uint32_t spi_1000_mask;
    uint32_t merged_dw;
    uint32_t merged_reason_ok;
} nvmtl_g2_probe_fallback_result;

static inline int nvmtl_g2_probe_run_fallback_checks(const nvmtl_g2_probe_vas *vas,
                                                     nvmtl_g2_probe_fallback_result *res)
{
    nvmtl_g2_probe_fallback_result local;
    memset(&local, 0, sizeof local);
    nvmtl_g2_scene_spec s1;
    nvmtl_g2_probe_get_scene_spec(NVMTL_G2_SCENE_INDEXED_TRIANGLE_COLOR, &s1);
    nvmtl_g2_probe_bundle base;
    if (!nvmtl_g2_probe_build_scene(&s1, vas, &base)) {
        if (res) *res = local;
        return 0;
    }

    /* 1. Unsupported MSAA (2x) -> NVMTL_G2_REJECT_MSAA_UNSUPPORTED, 0 dwords.
     * Wave 14C fix #1: G2 is 1x-only, so 4x MSAA also fails closed (the probe keeps 2x here). */
    {
        nvmtl_g2_pass_desc_t p = base.pass;
        nvmtl_g2_status_t st = NVMTL_G2_OK;
        size_t ndw = 0u;
        p.sample_count = 2u;
        local.msaa_ok = nvmtl_g2_probe_expect_ineligible(&p, NVMTL_G2_REJECT_MSAA_UNSUPPORTED,
                                                         &st, &local.msaa_mask, &ndw);
    }

    /* 2. SPI_PS_INPUT_ENA/ADDR = 0x0F00 (no PERSP/LINEAR/STIPPLE) -> SHADER_META, 0 dwords. */
    {
        nvmtl_g2_draw_t bad_draw = base.draws[0];
        nvmtl_g2_pass_desc_t p = base.pass;
        bad_draw.ps.spi_ps_input_ena = 0x00000F00u;
        bad_draw.ps.spi_ps_input_addr = 0x00000F00u;
        p.draws = &bad_draw;
        p.draw_count = 1u;
        local.spi_0f00_ok = nvmtl_g2_probe_expect_ineligible(&p, NVMTL_G2_REJECT_SHADER_META,
                                                             NULL, &local.spi_0f00_mask, NULL);
    }

    /* 3. SPI_PS_INPUT_ENA/ADDR = 0x1000 (no low-byte barycentric/stipple enable) -> SHADER_META, 0 dwords. */
    {
        nvmtl_g2_draw_t bad_draw = base.draws[0];
        nvmtl_g2_pass_desc_t p = base.pass;
        bad_draw.ps.spi_ps_input_ena = 0x00001000u;
        bad_draw.ps.spi_ps_input_addr = 0x00001000u;
        p.draws = &bad_draw;
        p.draw_count = 1u;
        local.spi_1000_ok = nvmtl_g2_probe_expect_ineligible(&p, NVMTL_G2_REJECT_SHADER_META,
                                                             NULL, &local.spi_1000_mask, NULL);
    }

    /* 4. Merged PWS_ENABLE=1 + DATA_SEL=64BIT RELEASE_MEM must be rejected by nvmtl_g2_validate_ib. */
    {
        uint32_t words[4096];
        nvmtl_gfx11_ib ib;
        nvmtl_gfx11_ib_init(&ib, words, sizeof(words) / sizeof(words[0]));
        if (nvmtl_g2_emit_pass(&ib, &base.pass, NULL) == NVMTL_G2_OK) {
            nvmtl_g2_validate_info_t vin;
            if (nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vin) == NVMTL_G2_OK) {
                uint32_t patch_dw = 0u;
                if (nvmtl_g2_probe_patch_merged_pws_fence(ib.buf, ib.ndw, &patch_dw)) {
                    local.merged_dw = patch_dw;
                    memset(&vin, 0, sizeof vin);
                    const nvmtl_g2_status_t vst = nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vin);
                    if (vst == NVMTL_G2_ERR_VALIDATE && vin.error_reason &&
                        strstr(vin.error_reason, "never combine PWS_ENABLE=1") != NULL &&
                        vin.first_bad_dw == patch_dw) {
                        local.merged_pws_ok = 1;
                        local.merged_reason_ok = 1u;
                    }
                }
            }
        }
    }

    if (res) *res = local;
    return local.msaa_ok && local.spi_0f00_ok && local.spi_1000_ok && local.merged_pws_ok;
}

/* Pure-C CLI parser shared between main() and unit tests. */
#define NVMTL_G2_PROBE_EXIT_OK              0
#define NVMTL_G2_PROBE_EXIT_ENCODE          1
#define NVMTL_G2_PROBE_EXIT_ARGS            2
#define NVMTL_G2_PROBE_EXIT_LIVE_NO_ACK     3
#define NVMTL_G2_PROBE_EXIT_PREFLIGHT_BUILD 4
#define NVMTL_G2_PROBE_EXIT_TRANSPORT_BO    5
#define NVMTL_G2_PROBE_EXIT_SUBMIT_WAIT     7
#define NVMTL_G2_PROBE_EXIT_READBACK        8
#define NVMTL_G2_PROBE_EXIT_HEALTH_DRIFT    9

typedef struct {
    int               live_flag;
    int               live_ack;
    int               suite_mode;
    int               explicit_scene;
    int               verbose;
    int               check_padding;
    int               tol_override;
    int               show_help;
    uint32_t          timeout_ms;
    nvmtl_g2_scene_id single_id;
} nvmtl_g2_probe_cli_opts;

static inline int nvmtl_g2_probe_parse_cli(int argc, char **argv, nvmtl_g2_probe_cli_opts *out,
                                           const char **bad_arg_out)
{
    memset(out, 0, sizeof *out);
    out->suite_mode = 1;
    out->check_padding = 1;
    out->tol_override = -1;
    out->timeout_ms = 2000u;
    out->single_id = NVMTL_G2_SCENE_INDEXED_TRIANGLE_COLOR;
    if (bad_arg_out) *bad_arg_out = NULL;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            out->show_help = 1;
            return NVMTL_G2_PROBE_EXIT_OK;
        } else if (strcmp(a, "--dry-run") == 0) {
            out->live_flag = 0;
        } else if (strcmp(a, "--verbose") == 0 || strcmp(a, "-v") == 0) {
            out->verbose = 1;
        } else if (strcmp(a, "--suite") == 0) {
            out->suite_mode = 1;
            out->explicit_scene = 0;
        } else if ((strcmp(a, "--scene") == 0 || strcmp(a, "--case") == 0) && i + 1 < argc) {
            const char *s = argv[++i];
            if (strcmp(s, "indexed") == 0 || strcmp(s, "tri") == 0 ||
                strcmp(s, "3d-indexed-triangle-color") == 0)
                out->single_id = NVMTL_G2_SCENE_INDEXED_TRIANGLE_COLOR;
            else if (strcmp(s, "depth") == 0 || strcmp(s, "occlusion") == 0 ||
                     strcmp(s, "3d-depth-occlusion") == 0)
                out->single_id = NVMTL_G2_SCENE_DEPTH_OCCLUSION;
            else if (strcmp(s, "mrt2") == 0 || strcmp(s, "mrt") == 0 || strcmp(s, "dual") == 0 ||
                     strcmp(s, "3d-mrt2-dual-target") == 0)
                out->single_id = NVMTL_G2_SCENE_MRT2_DUAL_TARGET;
            else if (strcmp(s, "fallback") == 0 || strcmp(s, "reject") == 0 ||
                     strcmp(s, "3d-fallback-rejection") == 0)
                out->single_id = NVMTL_G2_SCENE_FALLBACK_REJECTION;
            else {
                if (bad_arg_out) *bad_arg_out = s;
                return NVMTL_G2_PROBE_EXIT_ARGS;
            }
            out->explicit_scene = 1;
            out->suite_mode = 0;
        } else if (strcmp(a, "--tol") == 0 && i + 1 < argc) {
            long t = strtol(argv[++i], NULL, 10);
            if (t < 0 || t > 255) {
                if (bad_arg_out) *bad_arg_out = argv[i];
                return NVMTL_G2_PROBE_EXIT_ARGS;
            }
            out->tol_override = (int)t;
        } else if (strcmp(a, "--no-pad-check") == 0) {
            out->check_padding = 0;
        } else if (strcmp(a, "--timeout-ms") == 0 && i + 1 < argc) {
            unsigned long ms = strtoul(argv[++i], NULL, 10);
            if (ms == 0ul || ms > 10000ul) {
                if (bad_arg_out) *bad_arg_out = argv[i];
                return NVMTL_G2_PROBE_EXIT_ARGS;
            }
            out->timeout_ms = (uint32_t)ms;
        } else if (strcmp(a, "--live") == 0) {
            out->live_flag = 1;
        } else if (strcmp(a, "--i-understand-live-gpu") == 0) {
            out->live_ack = 1;
        } else {
            if (bad_arg_out) *bad_arg_out = a;
            return NVMTL_G2_PROBE_EXIT_ARGS;
        }
    }

    if (out->live_flag && !out->live_ack)
        return NVMTL_G2_PROBE_EXIT_LIVE_NO_ACK;
    return NVMTL_G2_PROBE_EXIT_OK;
}

static inline int nvmtl_g2_probe_run_dry_scene(const nvmtl_g2_scene_spec *spec,
                                               int check_padding, int verbose)
{
    nvmtl_g2_probe_vas vas;
    nvmtl_g2_probe_make_fake_vas(spec, &vas);

    if (spec->expect_fallback) {
        nvmtl_g2_probe_fallback_result fr;
        const int ok = nvmtl_g2_probe_run_fallback_checks(&vas, &fr);
        if (!ok) {
            fprintf(stderr, "  DRY-RUN [%-22s] FAIL fail-closed gate (msaa=%d spi0f00=%d spi1000=%d merged=%d)\n",
                    spec->name, fr.msaa_ok, fr.spi_0f00_ok, fr.spi_1000_ok, fr.merged_pws_ok);
            return NVMTL_G2_PROBE_EXIT_ENCODE;
        }
        printf("  DRY-RUN [%-22s] PASS fail-closed: MSAA2x=0dw(mask=0x%X) SPI_PS_INPUT_ENA=0x0F00=0dw(mask=0x%X) "
               "SPI_PS_INPUT_ENA=0x1000=0dw(mask=0x%X) merged_PWS_fence=rejected(dw=%u)\n",
               spec->name, fr.msaa_mask, fr.spi_0f00_mask, fr.spi_1000_mask, fr.merged_dw);
        if (verbose) {
            printf("    status=%s reason_clean=%u (no GPU submission)\n",
                   nvmtl_g2_status_name(NVMTL_G2_ERR_INELIGIBLE), fr.merged_reason_ok);
        }
        (void)check_padding;
        return NVMTL_G2_PROBE_EXIT_OK;
    }

    nvmtl_g2_probe_bundle bundle;
    if (!nvmtl_g2_probe_build_scene(spec, &vas, &bundle)) {
        fprintf(stderr, "  DRY-RUN [%-22s] FAIL scene build\n", spec->name);
        return NVMTL_G2_PROBE_EXIT_ENCODE;
    }

    uint32_t ib_words[4096];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, ib_words, sizeof(ib_words) / sizeof(ib_words[0]));
    nvmtl_g2_eligibility_t elig;
    const nvmtl_g2_status_t st = nvmtl_g2_emit_pass(&ib, &bundle.pass, &elig);
    if (st != NVMTL_G2_OK || !elig.eligible) {
        fprintf(stderr, "  DRY-RUN [%-22s] FAIL encode: %s reject_mask=0x%X\n",
                spec->name, nvmtl_g2_status_name(st), elig.reject_mask);
        return NVMTL_G2_PROBE_EXIT_ENCODE;
    }

    nvmtl_g2_validate_info_t vinfo;
    const nvmtl_g2_status_t vst = nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vinfo);
    if (vst != NVMTL_G2_OK) {
        fprintf(stderr, "  DRY-RUN [%-22s] FAIL validate IB at dw=%u: %s\n",
                spec->name, vinfo.first_bad_dw, vinfo.error_reason ? vinfo.error_reason : "unknown");
        return NVMTL_G2_PROBE_EXIT_ENCODE;
    }
    char why[192];
    if (!nvmtl_g2_probe_check_vinfo(spec, &vinfo, vas.attr_ring_va, why, sizeof why)) {
        fprintf(stderr, "  DRY-RUN [%-22s] FAIL IB metadata: %s\n", spec->name, why);
        return NVMTL_G2_PROBE_EXIT_ENCODE;
    }

    const size_t img_bytes = (size_t)spec->rt_width * (size_t)spec->rt_height * 4u;
    uint8_t *rt0 = (uint8_t *)malloc(img_bytes);
    uint8_t *rt1 = (bundle.rt_count > 1u) ? (uint8_t *)malloc(img_bytes) : NULL;
    float *depth = spec->has_depth
        ? (float *)malloc((size_t)spec->rt_width * (size_t)spec->rt_height * sizeof(float))
        : NULL;
    int rc = NVMTL_G2_PROBE_EXIT_ENCODE;
    if (!rt0 || (bundle.rt_count > 1u && !rt1) || (spec->has_depth && !depth)) {
        fprintf(stderr, "  DRY-RUN [%-22s] FAIL golden allocation\n", spec->name);
        goto done;
    }

    if (nvmtl_g2_probe_render_golden(&bundle, rt0, rt1, depth) != NVMTL_G2_OK) {
        fprintf(stderr, "  DRY-RUN [%-22s] FAIL software golden rasterizer\n", spec->name);
        goto done;
    }
    if (!nvmtl_g2_probe_check_golden(&bundle, rt0, rt1, depth, why, sizeof why)) {
        fprintf(stderr, "  DRY-RUN [%-22s] FAIL golden check: %s\n", spec->name, why);
        goto done;
    }

    if (spec->id == NVMTL_G2_SCENE_INDEXED_TRIANGLE_COLOR) {
        const uint32_t c_front = nvmtl_g2_probe_pack_rgba(nvmtl_g2_probe_px_rgba(rt0, spec->rt_width, 60u, 60u));
        const uint32_t c_culled = nvmtl_g2_probe_pack_rgba(nvmtl_g2_probe_px_rgba(rt0, spec->rt_width, 205u, 160u));
        printf("  DRY-RUN [%-22s] PASS ib=%zudw pkts=%u idx_draws=%u vgt_idx=%u base_vtx=1 attr_base=0x%08X "
               "pc_alloc=0x%08X baryc=0x%08X fence_split=%d sw_front=0x%08X sw_culled=0x%08X\n",
               spec->name, ib.ndw, vinfo.packet_count, vinfo.draw_indexed_count,
               vinfo.last_vgt_index_type, vinfo.attr_ring_base_val, vinfo.ge_pc_alloc_val,
               vinfo.spi_baryc_cntl_val, vinfo.saw_fence_after_last_draw, c_front, c_culled);
    } else if (spec->id == NVMTL_G2_SCENE_DEPTH_OCCLUSION) {
        const uint32_t c_center = nvmtl_g2_probe_pack_rgba(nvmtl_g2_probe_px_rgba(rt0, spec->rt_width, 128u, 128u));
        const uint32_t c_ring = nvmtl_g2_probe_pack_rgba(nvmtl_g2_probe_px_rgba(rt0, spec->rt_width, 60u, 50u));
        const float dz_c = depth[(size_t)128u * (size_t)spec->rt_width + 128u];
        const float dz_r = depth[(size_t)50u * (size_t)spec->rt_width + 60u];
        printf("  DRY-RUN [%-22s] PASS ib=%zudw pkts=%u auto_draws=%u db_z_info=0x%08X sw_mode=24 "
               "attr_base=0x%08X pc_alloc=0x%08X baryc=0x%08X fence_split=%d sw_center=0x%08X sw_ring=0x%08X "
               "depth=%.2f/%.2f\n",
               spec->name, ib.ndw, vinfo.packet_count, vinfo.draw_auto_count, vinfo.db_z_info_val,
               vinfo.attr_ring_base_val, vinfo.ge_pc_alloc_val, vinfo.spi_baryc_cntl_val,
               vinfo.saw_fence_after_last_draw, c_center, c_ring, (double)dz_c, (double)dz_r);
    } else {
        const uint32_t c0 = nvmtl_g2_probe_pack_rgba(nvmtl_g2_probe_px_rgba(rt0, spec->rt_width, 128u, 128u));
        const uint32_t c1 = nvmtl_g2_probe_pack_rgba(nvmtl_g2_probe_px_rgba(rt1, spec->rt_width, 128u, 128u));
        printf("  DRY-RUN [%-22s] PASS ib=%zudw pkts=%u mrt=2 cb_target=0x%X cb_shader=0x%X cb_bases=0x%X "
               "col_fmt=0x44 attr_base=0x%08X pc_alloc=0x%08X baryc=0x%08X fence_split=%d "
               "sw_mrt0=0x%08X sw_mrt1=0x%08X\n",
               spec->name, ib.ndw, vinfo.packet_count, vinfo.cb_target_mask_val,
               vinfo.cb_shader_mask_val, vinfo.cb_base_mask, vinfo.attr_ring_base_val,
               vinfo.ge_pc_alloc_val, vinfo.spi_baryc_cntl_val, vinfo.saw_fence_after_last_draw,
               c0, c1);
    }
    if (verbose) {
        printf("    waves=32 scratch=%uB/wave x%u attr_ring=%uB eop=%d acq=%d fence=%d db_flush=%d "
               "spi_ps_input=0x%08X pad=%s\n",
               vas.scratch_bytes_per_wave, vas.scratch_waves, vas.attr_ring_bytes,
               vinfo.saw_eop_after_last_draw, vinfo.saw_acq_after_last_draw, vinfo.saw_fence_after_last_draw,
               vinfo.saw_db_flush_ts, vinfo.last_ps_input_ena,
               check_padding ? "none(256px exact)" : "off");
    }
    rc = NVMTL_G2_PROBE_EXIT_OK;

done:
    free(rt0);
    free(rt1);
    free(depth);
    return rc;
}

/* ================================================================================================================== *
 * Standalone Probe Binary (omitted when included with NVMTL_G2_PROBE_TEST_HELPERS_ONLY for offline ASan+UBSan tests) *
 * ================================================================================================================== */
#ifndef NVMTL_G2_PROBE_TEST_HELPERS_ONLY

#include "nvmtl_pm4_phxn_c.h"

#include <sys/sysctl.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define PROBE_EXPECTED_KEXT_BUILD  36u
#define PROBE_ISA_BO_BYTES         8192ull
#define PROBE_VBO_BO_BYTES         4096ull
#define PROBE_IBO_BO_BYTES         4096ull
#define PROBE_FENCE_BO_BYTES       4096ull
#define PROBE_IB_BO_BYTES          16384ull
#define PROBE_GTT_DOMAIN           2u /* PHX_AMDGPU_GEM_DOMAIN_GTT */

/* All 7 Phx / PhxAMDFB / VCN fault sysctls checked pre-flight, post-submit, and post-teardown. */
static const char *const k_fault_sysctls[] = {
    "debug.phx_pm_errors",
    "debug.phx_hang_kills",
    "debug.phx_soft_resets",
    "debug.phx_uma_vram_faults",
    "debug.phxfb_zc_faults",
    "debug.phx_vcn_errors",
    "debug.phx_vcn_resets",
};
#define PROBE_FAULT_COUNT ((int)(sizeof(k_fault_sysctls) / sizeof(k_fault_sysctls[0])))

typedef struct {
    pid_t    ws_pid;
    uint64_t fault[PROBE_FAULT_COUNT];
    int      ok;
} probe_health_snapshot;

static int read_sysctl_u64(const char *name, uint64_t *out)
{
    uint64_t v64 = 0u;
    size_t n = sizeof v64;
    if (sysctlbyname(name, &v64, &n, NULL, 0) != 0) return 0;
    if (n == sizeof(uint32_t)) {
        uint32_t v32 = 0u;
        memcpy(&v32, &v64, sizeof v32);
        *out = (uint64_t)v32;
        return 1;
    }
    if (n == sizeof(uint64_t)) {
        *out = v64;
        return 1;
    }
    return 0;
}

static pid_t find_windowserver_pid(void)
{
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t len = 0u;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || len == 0u) return 0;
    struct kinfo_proc *procs = (struct kinfo_proc *)malloc(len);
    if (!procs) return 0;
    if (sysctl(mib, 4, procs, &len, NULL, 0) != 0) {
        free(procs);
        return 0;
    }
    const size_t count = len / sizeof(struct kinfo_proc);
    pid_t found = 0;
    for (size_t i = 0u; i < count; i++) {
        if (strcmp(procs[i].kp_proc.p_comm, "WindowServer") == 0) {
            found = procs[i].kp_proc.p_pid;
            break;
        }
    }
    free(procs);
    return found;
}

static probe_health_snapshot take_health_snapshot(void)
{
    probe_health_snapshot s;
    memset(&s, 0, sizeof s);
    s.ws_pid = find_windowserver_pid();
    s.ok = (s.ws_pid != 0);
    for (int i = 0; i < PROBE_FAULT_COUNT; i++)
        s.ok = s.ok && read_sysctl_u64(k_fault_sysctls[i], &s.fault[i]);
    return s;
}

static void print_health_snapshot(const char *tag, const probe_health_snapshot *s)
{
    printf("  %s: euid=%u WindowServer=%d", tag, (unsigned)geteuid(), (int)s->ws_pid);
    for (int i = 0; i < PROBE_FAULT_COUNT; i++)
        printf(" %s=%llu", k_fault_sysctls[i] + 6, (unsigned long long)s->fault[i]);
    printf("\n");
}

static int health_faults_zero(const probe_health_snapshot *s)
{
    for (int i = 0; i < PROBE_FAULT_COUNT; i++) {
        if (s->fault[i] != 0u) return 0;
    }
    return 1;
}

static int health_drifted(const probe_health_snapshot *base, const probe_health_snapshot *now, const char *when)
{
    if (!now->ok) {
        fprintf(stderr, "native_render_g2_probe: %s: failed to read health counters\n", when);
        return 1;
    }
    int moved = 0;
    if (now->ws_pid != base->ws_pid) {
        fprintf(stderr, "native_render_g2_probe: %s: WindowServer PID changed %d -> %d\n",
                when, (int)base->ws_pid, (int)now->ws_pid);
        moved = 1;
    }
    for (int i = 0; i < PROBE_FAULT_COUNT; i++) {
        if (now->fault[i] != base->fault[i]) {
            fprintf(stderr, "native_render_g2_probe: %s: fault %s moved %llu -> %llu\n",
                    when, k_fault_sysctls[i],
                    (unsigned long long)base->fault[i],
                    (unsigned long long)now->fault[i]);
            moved = 1;
        }
    }
    return moved;
}

static uint64_t mono_time_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int run_single_live_scene(nvmtl_phxn_c *conn, uint32_t ctx_id,
                                 const probe_health_snapshot *base_health,
                                 const nvmtl_g2_scene_spec *spec,
                                 uint32_t timeout_ms, int tol_override,
                                 int check_padding, int verbose)
{
    /* Fallback rejection scene never submits to hardware — confirm zero-dword fail-closed refusal. */
    if (spec->expect_fallback) {
        return nvmtl_g2_probe_run_dry_scene(spec, check_padding, verbose);
    }

    int rc = NVMTL_G2_PROBE_EXIT_TRANSPORT_BO;
    uint32_t isa_h = 0u, attr_h = 0u, scratch_h = 0u, vbo_h = 0u, ibo_h = 0u, fence_h = 0u, ib_h = 0u;
    uint32_t rt_h[NVMTL_G2_PROBE_MAX_RT] = { 0u, 0u };
    uint32_t depth_h = 0u;
    uint64_t isa_va = 0ull, attr_va = 0ull, scratch_va = 0ull, vbo_va = 0ull, ibo_va = 0ull;
    uint64_t fence_va = 0ull, ib_va = 0ull;
    uint64_t rt_va[NVMTL_G2_PROBE_MAX_RT] = { 0ull, 0ull };
    uint64_t depth_va = 0ull;
    uint64_t dummy_sz = 0ull;
    uint8_t *sw_rt0 = NULL, *sw_rt1 = NULL;
    float *sw_depth = NULL;

    const uint32_t attr_bytes = NVMTL_G2_PROBE_ATTR_RING_BYTES;

    /* 1. Allocate VMID B BOs (high-window attribute ring; low-window ISA, scratch, VBO, IBO, RT(s), depth, fence, IB). */
    if (!nvmtl_phxn_c_bo_alloc(conn, PROBE_ISA_BO_BYTES, 4096u, PROBE_GTT_DOMAIN, 0, &isa_h, &isa_va, &dummy_sz) ||
        !nvmtl_phxn_c_bo_alloc(conn, attr_bytes, NVMTL_G2_ATTR_RING_ALIGN, PROBE_GTT_DOMAIN, 1, &attr_h, &attr_va, &dummy_sz) ||
        !nvmtl_phxn_c_bo_alloc(conn, NVMTL_G2_PROBE_SCRATCH_BO_BYTES, 4096u, PROBE_GTT_DOMAIN, 0, &scratch_h, &scratch_va, &dummy_sz) ||
        !nvmtl_phxn_c_bo_alloc(conn, PROBE_VBO_BO_BYTES, 4096u, PROBE_GTT_DOMAIN, 0, &vbo_h, &vbo_va, &dummy_sz) ||
        !nvmtl_phxn_c_bo_alloc(conn, PROBE_IBO_BO_BYTES, 4096u, PROBE_GTT_DOMAIN, 0, &ibo_h, &ibo_va, &dummy_sz) ||
        !nvmtl_phxn_c_bo_alloc(conn, NVMTL_G2_PROBE_RT_BYTES, 4096u, PROBE_GTT_DOMAIN, 0, &rt_h[0], &rt_va[0], &dummy_sz) ||
        !nvmtl_phxn_c_bo_alloc(conn, PROBE_FENCE_BO_BYTES, 4096u, PROBE_GTT_DOMAIN, 0, &fence_h, &fence_va, &dummy_sz) ||
        !nvmtl_phxn_c_bo_alloc(conn, PROBE_IB_BO_BYTES, 4096u, PROBE_GTT_DOMAIN, 0, &ib_h, &ib_va, &dummy_sz)) {
        fprintf(stderr, "LIVE [%s] FAIL core BO allocation\n", spec->name);
        goto cleanup;
    }
    if (spec->rt_count > 1u &&
        !nvmtl_phxn_c_bo_alloc(conn, NVMTL_G2_PROBE_RT_BYTES, 4096u, PROBE_GTT_DOMAIN, 0,
                               &rt_h[1], &rt_va[1], &dummy_sz)) {
        fprintf(stderr, "LIVE [%s] FAIL MRT1 BO allocation\n", spec->name);
        goto cleanup;
    }
    if (spec->has_depth) {
        if (!nvmtl_phxn_c_bo_alloc(conn, NVMTL_G2_PROBE_DEPTH_BYTES, NVMTL_G2_DEPTH_BASE_ALIGN,
                                   PROBE_GTT_DOMAIN, 0, &depth_h, &depth_va, &dummy_sz)) {
            fprintf(stderr, "LIVE [%s] FAIL depth BO allocation\n", spec->name);
            goto cleanup;
        }
        if ((depth_va & (uint64_t)(NVMTL_G2_DEPTH_BASE_ALIGN - 1u)) != 0ull) {
            fprintf(stderr, "LIVE [%s] FAIL depth VA 0x%016llX not 64 KiB aligned\n",
                    spec->name, (unsigned long long)depth_va);
            goto cleanup;
        }
    }

    uint8_t *isa_cpu     = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, isa_h);
    uint8_t *attr_cpu    = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, attr_h);
    uint8_t *scratch_cpu = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, scratch_h);
    uint8_t *vbo_cpu     = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, vbo_h);
    uint8_t *ibo_cpu     = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, ibo_h);
    uint8_t *rt0_cpu     = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, rt_h[0]);
    uint64_t *fence_cpu  = (uint64_t *)nvmtl_phxn_c_bo_cpu_map(conn, fence_h);
    uint8_t *ib_cpu      = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, ib_h);
    uint8_t *rt1_cpu     = (spec->rt_count > 1u) ? (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, rt_h[1]) : NULL;
    uint8_t *depth_cpu   = spec->has_depth ? (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, depth_h) : NULL;
    if (!isa_cpu || !attr_cpu || !scratch_cpu || !vbo_cpu || !ibo_cpu || !rt0_cpu || !fence_cpu || !ib_cpu ||
        (spec->rt_count > 1u && !rt1_cpu) || (spec->has_depth && !depth_cpu)) {
        fprintf(stderr, "LIVE [%s] FAIL missing CPU mapping\n", spec->name);
        goto cleanup;
    }

    /* 2. Upload Stage 3 3D GFX11 Wave32 ISA blobs. */
    memset(isa_cpu, 0, (size_t)PROBE_ISA_BO_BYTES);
    memcpy(isa_cpu + NVMTL_G2_PROBE_VS3D_OFFSET, k_g2_3d_vs_vbo_color_isa, sizeof k_g2_3d_vs_vbo_color_isa);
    memcpy(isa_cpu + NVMTL_G2_PROBE_PS_VERTEX_OFFSET, k_g2_3d_ps_vertex_color_isa, sizeof k_g2_3d_ps_vertex_color_isa);
    memcpy(isa_cpu + NVMTL_G2_PROBE_PS_MRT2_OFFSET, k_g2_3d_ps_mrt2_color_isa, sizeof k_g2_3d_ps_mrt2_color_isa);
    memset(attr_cpu, 0, (size_t)attr_bytes);
    memset(scratch_cpu, 0, (size_t)NVMTL_G2_PROBE_SCRATCH_BO_BYTES);
    memset(fence_cpu, 0, (size_t)PROBE_FENCE_BO_BYTES);
    memset(vbo_cpu, 0, (size_t)PROBE_VBO_BO_BYTES);
    memset(ibo_cpu, 0, (size_t)PROBE_IBO_BO_BYTES);

    /* 3. Pre-fill color target BO(s) and depth BO (uniform 1.0f invariant under SW_64KB_Z_X). */
    memset(rt0_cpu, 0, (size_t)NVMTL_G2_PROBE_RT_BYTES);
    nvmtl_g2_probe_fill_clear_bgra_mem(rt0_cpu, spec->rt_width, spec->rt_height, spec->clear_rgba);
    if (rt1_cpu) {
        memset(rt1_cpu, 0, (size_t)NVMTL_G2_PROBE_RT_BYTES);
        nvmtl_g2_probe_fill_clear_bgra_mem(rt1_cpu, spec->rt_width, spec->rt_height, spec->clear_rgba);
    }
    if (depth_cpu) {
        memset(depth_cpu, 0, (size_t)NVMTL_G2_PROBE_DEPTH_BYTES);
        nvmtl_g2_probe_fill_depth_one(depth_cpu, (size_t)NVMTL_G2_PROBE_DEPTH_BYTES);
    }

    /* 4. Build scene bundle with live VAs, upload VBO/IBO, encode & strictly validate PM4 IB BEFORE submit. */
    const uint64_t expected_fence_seq = 0x0000016100001001ull + (uint64_t)spec->id;
    nvmtl_g2_probe_vas vas;
    memset(&vas, 0, sizeof vas);
    vas.isa_va                = isa_va;
    vas.vbo_va                = vbo_va;
    vas.ibo_va                = ibo_va;
    vas.rt_va[0]              = rt_va[0];
    vas.rt_va[1]              = rt_va[1];
    vas.depth_va              = depth_va;
    vas.attr_ring_va          = attr_va;
    vas.attr_ring_bytes       = attr_bytes;
    vas.scratch_va            = scratch_va;
    vas.scratch_waves         = NVMTL_G2_PROBE_SCRATCH_WAVES;
    vas.scratch_bytes_per_wave = NVMTL_G2_PROBE_SCRATCH_BYTES;
    vas.fence_va              = fence_va;
    vas.fence_seq             = expected_fence_seq;

    nvmtl_g2_probe_bundle bundle;
    if (!nvmtl_g2_probe_build_scene(spec, &vas, &bundle)) {
        fprintf(stderr, "LIVE [%s] FAIL scene build\n", spec->name);
        rc = NVMTL_G2_PROBE_EXIT_ENCODE;
        goto cleanup;
    }
    memcpy(vbo_cpu, bundle.vbo_data, bundle.vbo_bytes);
    if (bundle.ibo_bytes > 0u)
        memcpy(ibo_cpu, bundle.ibo_u16, bundle.ibo_bytes);

    uint32_t ib_words[4096];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, ib_words, sizeof(ib_words) / sizeof(ib_words[0]));
    nvmtl_g2_eligibility_t elig;
    const nvmtl_g2_status_t st = nvmtl_g2_emit_pass(&ib, &bundle.pass, &elig);
    if (st != NVMTL_G2_OK || !elig.eligible) {
        fprintf(stderr, "LIVE [%s] FAIL encode IB: %s reject_mask=0x%X\n",
                spec->name, nvmtl_g2_status_name(st), elig.reject_mask);
        rc = NVMTL_G2_PROBE_EXIT_ENCODE;
        goto cleanup;
    }

    nvmtl_g2_validate_info_t vinfo;
    const nvmtl_g2_status_t vst = nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vinfo);
    if (vst != NVMTL_G2_OK) {
        fprintf(stderr, "LIVE [%s] FAIL validate IB at dw=%u: %s (refusing submit)\n",
                spec->name, vinfo.first_bad_dw, vinfo.error_reason ? vinfo.error_reason : "unknown");
        rc = NVMTL_G2_PROBE_EXIT_ENCODE;
        goto cleanup;
    }
    char why[192];
    if (!nvmtl_g2_probe_check_vinfo(spec, &vinfo, attr_va, why, sizeof why)) {
        fprintf(stderr, "LIVE [%s] FAIL IB metadata: %s (refusing submit)\n", spec->name, why);
        rc = NVMTL_G2_PROBE_EXIT_ENCODE;
        goto cleanup;
    }
    if (ib.ndw * 4u > PROBE_IB_BO_BYTES) {
        fprintf(stderr, "LIVE [%s] FAIL IB exceeds IB BO\n", spec->name);
        rc = NVMTL_G2_PROBE_EXIT_ENCODE;
        goto cleanup;
    }

    /* 5. Software 3D golden reference (RGBA8) + golden check before submit. */
    const size_t img_bytes = (size_t)spec->rt_width * (size_t)spec->rt_height * 4u;
    sw_rt0 = (uint8_t *)malloc(img_bytes);
    sw_rt1 = (spec->rt_count > 1u) ? (uint8_t *)malloc(img_bytes) : NULL;
    sw_depth = spec->has_depth
        ? (float *)malloc((size_t)spec->rt_width * (size_t)spec->rt_height * sizeof(float))
        : NULL;
    if (!sw_rt0 || (spec->rt_count > 1u && !sw_rt1) || (spec->has_depth && !sw_depth)) {
        fprintf(stderr, "LIVE [%s] FAIL software golden allocation\n", spec->name);
        rc = NVMTL_G2_PROBE_EXIT_ENCODE;
        goto cleanup;
    }
    if (nvmtl_g2_probe_render_golden(&bundle, sw_rt0, sw_rt1, sw_depth) != NVMTL_G2_OK ||
        !nvmtl_g2_probe_check_golden(&bundle, sw_rt0, sw_rt1, sw_depth, why, sizeof why)) {
        fprintf(stderr, "LIVE [%s] FAIL software golden: %s\n", spec->name, why);
        rc = NVMTL_G2_PROBE_EXIT_ENCODE;
        goto cleanup;
    }

    memset(ib_cpu, 0, (size_t)PROBE_IB_BO_BYTES);
    memcpy(ib_cpu, ib.buf, ib.ndw * 4u);
    __sync_synchronize();

    /* 6. Submit on IP_GFX (selector 7) and wait via selector 8. */
    const uint64_t t0_ns = mono_time_ns();
    uint64_t seqno = 0ull;
    if (!nvmtl_phxn_c_submit(conn, ctx_id, ib_va, (uint32_t)ib.ndw, NVMTL_PM4_IP_GFX, &seqno)) {
        fprintf(stderr, "LIVE [%s] FAIL PHXN_SEL_SUBMIT(IP_GFX)\n", spec->name);
        rc = NVMTL_G2_PROBE_EXIT_SUBMIT_WAIT;
        goto cleanup;
    }
    int retired = 0;
    if (!nvmtl_phxn_c_wait_seq(conn, seqno, (uint64_t)timeout_ms * 1000000ull, &retired) || !retired) {
        fprintf(stderr, "LIVE [%s] FAIL PHXN_SEL_WAITSEQ timeout (%u ms, seq=%llu)\n",
                spec->name, timeout_ms, (unsigned long long)seqno);
        rc = NVMTL_G2_PROBE_EXIT_SUBMIT_WAIT;
        goto cleanup;
    }
    const double elapsed_ms = (double)(mono_time_ns() - t0_ns) / 1e6;

    /* 7. Post-submit health snapshot (WindowServer PID + all 7 Phx/PhxAMDFB/VCN fault sysctls). */
    const probe_health_snapshot post = take_health_snapshot();
    if (health_drifted(base_health, &post, "post-submit")) {
        rc = NVMTL_G2_PROBE_EXIT_HEALTH_DRIFT;
        goto cleanup;
    }

    /* 8. Readback verification: 64-bit fence + BGRA8 readback vs RGBA8 golden + depth-write proof. */
    __sync_synchronize();
    const uint64_t got_fence = *fence_cpu;
    const int fence_ok = (got_fence == expected_fence_seq);

    const uint32_t tol = (tol_override >= 0) ? (uint32_t)tol_override : spec->default_tol_lsb;
    nvmtl_g2_probe_compare_report rep0, rep1;
    memset(&rep1, 0, sizeof rep1);
    const int rt0_ok = nvmtl_g2_probe_compare_bgra_to_rgba(rt0_cpu, sw_rt0, spec->rt_width, spec->rt_height,
                                                           tol, &rep0);
    int rt1_ok = 1;
    if (spec->rt_count > 1u) {
        rt1_ok = nvmtl_g2_probe_compare_bgra_to_rgba(rt1_cpu, sw_rt1, spec->rt_width, spec->rt_height,
                                                     tol, &rep1);
    }
    int depth_ok = 1;
    if (depth_cpu) {
        depth_ok = nvmtl_g2_probe_depth_buffer_changed(depth_cpu, (size_t)NVMTL_G2_PROBE_DEPTH_BYTES);
    }
    const int ok = fence_ok && rt0_ok && rt1_ok && depth_ok;

    printf("LIVE [%-22s] %s %ux%u %s draws=%u seq=%llu gpu=%.3fms fence=%s "
           "rt0_pixels=%llu exact=%llu within_tol=%llu(tol=%u) max_delta=%u",
           spec->name, ok ? "PASS" : "FAIL", spec->rt_width, spec->rt_height,
           (spec->rt_count > 1u) ? "MRT2" : "MRT1", bundle.pass.draw_count,
           (unsigned long long)seqno, elapsed_ms, fence_ok ? "OK" : "MISMATCH",
           (unsigned long long)rep0.total_pixels, (unsigned long long)rep0.exact_matches,
           (unsigned long long)rep0.within_tol_matches, tol, rep0.max_channel_delta);
    if (rep0.has_mismatch) {
        printf(" rt0_first_bad=(%u,%u got=0x%08X want=0x%08X)",
               rep0.first_bad_x, rep0.first_bad_y, rep0.first_bad_got, rep0.first_bad_want);
    }
    if (spec->rt_count > 1u) {
        printf(" rt1_exact=%llu rt1_mismatches=%llu max_delta=%u",
               (unsigned long long)rep1.exact_matches,
               (unsigned long long)rep1.mismatches, rep1.max_channel_delta);
        if (rep1.has_mismatch) {
            printf(" rt1_first_bad=(%u,%u got=0x%08X want=0x%08X)",
                   rep1.first_bad_x, rep1.first_bad_y, rep1.first_bad_got, rep1.first_bad_want);
        }
    }
    if (depth_cpu) {
        printf(" depth_write=%s", depth_ok ? "OK" : "MISSING");
    }
    if (verbose) {
        printf(" attr_va=0x%016llX fence_got=0x%016llX pc_alloc=0x%08X baryc=0x%08X",
               (unsigned long long)attr_va, (unsigned long long)got_fence,
               vinfo.ge_pc_alloc_val, vinfo.spi_baryc_cntl_val);
    }
    printf("\n");

    rc = ok ? NVMTL_G2_PROBE_EXIT_OK : NVMTL_G2_PROBE_EXIT_READBACK;

cleanup:
    free(sw_depth);
    free(sw_rt1);
    free(sw_rt0);
    if (depth_h && !nvmtl_phxn_c_bo_free(conn, depth_h) && rc == NVMTL_G2_PROBE_EXIT_OK)
        rc = NVMTL_G2_PROBE_EXIT_TRANSPORT_BO;
    if (rt_h[1] && !nvmtl_phxn_c_bo_free(conn, rt_h[1]) && rc == NVMTL_G2_PROBE_EXIT_OK)
        rc = NVMTL_G2_PROBE_EXIT_TRANSPORT_BO;
    if (rt_h[0] && !nvmtl_phxn_c_bo_free(conn, rt_h[0]) && rc == NVMTL_G2_PROBE_EXIT_OK)
        rc = NVMTL_G2_PROBE_EXIT_TRANSPORT_BO;
    if (ib_h && !nvmtl_phxn_c_bo_free(conn, ib_h) && rc == NVMTL_G2_PROBE_EXIT_OK)
        rc = NVMTL_G2_PROBE_EXIT_TRANSPORT_BO;
    if (fence_h && !nvmtl_phxn_c_bo_free(conn, fence_h) && rc == NVMTL_G2_PROBE_EXIT_OK)
        rc = NVMTL_G2_PROBE_EXIT_TRANSPORT_BO;
    if (ibo_h && !nvmtl_phxn_c_bo_free(conn, ibo_h) && rc == NVMTL_G2_PROBE_EXIT_OK)
        rc = NVMTL_G2_PROBE_EXIT_TRANSPORT_BO;
    if (vbo_h && !nvmtl_phxn_c_bo_free(conn, vbo_h) && rc == NVMTL_G2_PROBE_EXIT_OK)
        rc = NVMTL_G2_PROBE_EXIT_TRANSPORT_BO;
    if (scratch_h && !nvmtl_phxn_c_bo_free(conn, scratch_h) && rc == NVMTL_G2_PROBE_EXIT_OK)
        rc = NVMTL_G2_PROBE_EXIT_TRANSPORT_BO;
    if (attr_h && !nvmtl_phxn_c_bo_free(conn, attr_h) && rc == NVMTL_G2_PROBE_EXIT_OK)
        rc = NVMTL_G2_PROBE_EXIT_TRANSPORT_BO;
    if (isa_h && !nvmtl_phxn_c_bo_free(conn, isa_h) && rc == NVMTL_G2_PROBE_EXIT_OK)
        rc = NVMTL_G2_PROBE_EXIT_TRANSPORT_BO;
    return rc;
}

static int run_live(const nvmtl_g2_probe_cli_opts *opts)
{
    const probe_health_snapshot pre = take_health_snapshot();
    if (!pre.ok) {
        fprintf(stderr, "native_render_g2_probe: REFUSED --live: unable to read health sysctls (0 GPU submissions)\n");
        return NVMTL_G2_PROBE_EXIT_HEALTH_DRIFT;
    }
    printf("native_render_g2_probe: G2 LIVE IP_GFX 3D run starting\n");
    print_health_snapshot("preflight", &pre);
    if (!health_faults_zero(&pre)) {
        fprintf(stderr, "native_render_g2_probe: REFUSED --live: non-zero Phx fault before start (0 GPU submissions)\n");
        return NVMTL_G2_PROBE_EXIT_HEALTH_DRIFT;
    }

    nvmtl_phxn_c *conn = NULL;
    char err[160] = "";
    if (!nvmtl_phxn_c_open(&conn, err, sizeof err)) {
        fprintf(stderr, "native_render_g2_probe: nvmtl_phxn_c_open failed: %s\n", err[0] ? err : "unknown");
        return NVMTL_G2_PROBE_EXIT_TRANSPORT_BO;
    }

    nvmtl_phxn_c_info info;
    memset(&info, 0, sizeof info);
    if (!nvmtl_phxn_c_query_info(conn, &info)) {
        fprintf(stderr, "native_render_g2_probe: PHXN_SEL_QUERYINFO failed\n");
        nvmtl_phxn_c_close(conn);
        return NVMTL_G2_PROBE_EXIT_TRANSPORT_BO;
    }
    if (info.kext_build != PROBE_EXPECTED_KEXT_BUILD) {
        fprintf(stderr, "native_render_g2_probe: REFUSED --live: kext_build=%u expected %u (0 GPU submissions)\n",
                info.kext_build, PROBE_EXPECTED_KEXT_BUILD);
        nvmtl_phxn_c_close(conn);
        return NVMTL_G2_PROBE_EXIT_PREFLIGHT_BUILD;
    }
    if (!nvmtl_phxn_c_enable_high_window(conn)) {
        fprintf(stderr, "native_render_g2_probe: REFUSED --live: failed to enable high GPUVM window\n");
        nvmtl_phxn_c_close(conn);
        return NVMTL_G2_PROBE_EXIT_TRANSPORT_BO;
    }

    uint32_t ctx_id = 0u;
    if (!nvmtl_phxn_c_ctx_id(conn, &ctx_id)) {
        nvmtl_phxn_c_close(conn);
        return NVMTL_G2_PROBE_EXIT_TRANSPORT_BO;
    }

    int rc = NVMTL_G2_PROBE_EXIT_OK;
    if (!opts->explicit_scene && opts->suite_mode) {
        for (int i = 0; i < (int)NVMTL_G2_SCENE_COUNT; i++) {
            nvmtl_g2_scene_spec spec;
            nvmtl_g2_probe_get_scene_spec((nvmtl_g2_scene_id)i, &spec);
            rc = run_single_live_scene(conn, ctx_id, &pre, &spec,
                                       opts->timeout_ms, opts->tol_override,
                                       opts->check_padding, opts->verbose);
            if (rc != NVMTL_G2_PROBE_EXIT_OK) break;
        }
    } else {
        nvmtl_g2_scene_spec spec;
        nvmtl_g2_probe_get_scene_spec(opts->single_id, &spec);
        rc = run_single_live_scene(conn, ctx_id, &pre, &spec,
                                   opts->timeout_ms, opts->tol_override,
                                   opts->check_padding, opts->verbose);
    }

    const int live_bos = nvmtl_phxn_c_bo_live_count(conn);
    if (live_bos != 0) {
        fprintf(stderr, "native_render_g2_probe: LEAK CHECK FAILED: live_bos=%d\n", live_bos);
        if (rc == NVMTL_G2_PROBE_EXIT_OK) rc = NVMTL_G2_PROBE_EXIT_TRANSPORT_BO;
    }
    nvmtl_phxn_c_close(conn);

    const probe_health_snapshot post = take_health_snapshot();
    print_health_snapshot("postflight", &post);
    if (rc == NVMTL_G2_PROBE_EXIT_OK && health_drifted(&pre, &post, "post-teardown"))
        rc = NVMTL_G2_PROBE_EXIT_HEALTH_DRIFT;

    if (rc == NVMTL_G2_PROBE_EXIT_OK) {
        printf("native_render_g2_probe: LIVE PASS (%s, 0 faults, WindowServer=%d unchanged, 0 leaked BOs)\n",
               (!opts->explicit_scene && opts->suite_mode) ? "4-scene suite" : "single scene",
               (int)post.ws_pid);
    }
    return rc;
}

static void print_usage(const char *argv0)
{
    printf("Usage: %s [--dry-run] [--verbose] [--suite]\n"
           "          [--scene indexed|depth|mrt2|fallback]\n"
           "          [--tol N] [--no-pad-check] [--timeout-ms N]\n"
           "          [--live --i-understand-live-gpu]\n"
           "\n"
           "Default mode is strictly --dry-run (0 IOKit calls, 0 GPU submissions).\n"
           "Live hardware execution requires BOTH --live AND --i-understand-live-gpu.\n",
           argv0);
}

int main(int argc, char **argv)
{
    nvmtl_g2_probe_cli_opts opts;
    const char *bad_arg = NULL;
    const int cli_rc = nvmtl_g2_probe_parse_cli(argc, argv, &opts, &bad_arg);
    if (opts.show_help) {
        print_usage(argv[0]);
        return NVMTL_G2_PROBE_EXIT_OK;
    }
    if (cli_rc == NVMTL_G2_PROBE_EXIT_LIVE_NO_ACK) {
        fprintf(stderr,
                "native_render_g2_probe: REFUSED --live without --i-understand-live-gpu "
                "(0 IOKit calls, 0 GPU submissions).\n");
        return NVMTL_G2_PROBE_EXIT_LIVE_NO_ACK;
    }
    if (cli_rc != NVMTL_G2_PROBE_EXIT_OK) {
        fprintf(stderr, "native_render_g2_probe: invalid option or argument '%s'\n",
                bad_arg ? bad_arg : "?");
        print_usage(argv[0]);
        return cli_rc;
    }

    if (opts.live_flag) {
        return run_live(&opts);
    }

    const nvmtl_g2_probe_isa_blob vs_isa = nvmtl_g2_probe_get_3d_vs_vbo_color_isa();
    const nvmtl_g2_probe_isa_blob psv_isa = nvmtl_g2_probe_get_3d_ps_vertex_color_isa();
    const nvmtl_g2_probe_isa_blob psm_isa = nvmtl_g2_probe_get_3d_ps_mrt2_color_isa();

    printf("native_render_g2_probe: DRY-RUN (0 IOKit calls, 0 GPU submissions)\n");
    printf("  Stage 3 3D GFX11 Wave32 ISA: %s=%udw(%uB) %s=%udw(%uB) %s=%udw(%uB)\n",
           vs_isa.name, vs_isa.ndw, vs_isa.exec_bytes,
           psv_isa.name, psv_isa.ndw, psv_isa.exec_bytes,
           psm_isa.name, psm_isa.ndw, psm_isa.exec_bytes);
    printf("  G2 ABI: VS late_alloc=0 -> GE_PC_ALLOC=0x00000000(OVERSUB_EN=0) DB_SW_MODE=24(SW_64KB_Z_X) "
           "PWS flush + 64-bit EOP fence split\n");

    int rc = NVMTL_G2_PROBE_EXIT_OK;
    int passed = 0;
    int total = 0;
    if (opts.explicit_scene) {
        nvmtl_g2_scene_spec spec;
        nvmtl_g2_probe_get_scene_spec(opts.single_id, &spec);
        total = 1;
        rc = nvmtl_g2_probe_run_dry_scene(&spec, opts.check_padding, opts.verbose);
        if (rc == NVMTL_G2_PROBE_EXIT_OK) passed = 1;
    } else {
        total = (int)NVMTL_G2_SCENE_COUNT;
        for (int i = 0; i < (int)NVMTL_G2_SCENE_COUNT; i++) {
            nvmtl_g2_scene_spec spec;
            nvmtl_g2_probe_get_scene_spec((nvmtl_g2_scene_id)i, &spec);
            rc = nvmtl_g2_probe_run_dry_scene(&spec, opts.check_padding, opts.verbose);
            if (rc != NVMTL_G2_PROBE_EXIT_OK) break;
            passed++;
        }
    }

    if (rc == NVMTL_G2_PROBE_EXIT_OK) {
        printf("native_render_g2_probe: DRY-RUN PASS (%d/%d scenes, 0 IOKit calls, 0 GPU submissions)\n",
               passed, total);
    }
    return rc;
}
#endif /* !NVMTL_G2_PROBE_TEST_HELPERS_ONLY */
