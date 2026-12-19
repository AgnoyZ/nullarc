/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * native_render_g1_probe.c - Native Render G1c (Item 152): Standalone Offscreen
 * IP_GFX Multi-Layer WindowServer Compositor Probe with Stage 3 Phase 9 VS/PS
 * Wave32 ISA Integration, Built-In PM4 IB Validator, Software Golden Compositor,
 * Row-Padding OOB Sentinel Verifier, and Strict Live-GPU Safety Gate.
 *
 * Default mode (--dry-run or no flags):
 *   - ZERO IOKit calls, ZERO PhxBringup opens, ZERO GPU submissions, ZERO WindowServer touches.
 *   - Runs all 4 WindowServer compositor scenes offline (`--suite`):
 *       1. `ws-desktop-bg-window`: Opaque solid desktop wallpaper + premultiplied textured
 *          foreground window with PA_SC scissor clip (BGRA8Unorm 256x256).
 *       2. `ws-three-layer-stack`: 3 overlapping layers (opaque background + semi-transparent
 *          mid-window + top-most clipped HUD overlay) exercising painter's-order premul
 *          blending + inter-draw coherency barriers (including non-256B-multiple width OOB
 *          row-padding sentinel verification in `--case` or embedded padding check).
 *       3. `ws-rounded-window-clip`: Multi-layer pass exercising the G1b rounded-rect SDF
 *          clip mask archetype (`gfx_vs_quad_pos_uv.ll` + `gfx_ps_rounded_rect_mask.ll`
 *          Stage 3 Phase 9 GFX11 Wave32 ISA + exact register contract, `KILL_ENABLE=1`).
 *       4. `ws-fallback-rejection`: Intentionally submits MSAA / depth-stencil / tiled pass
 *          to confirm `nvmtl_g1_exec_encode_pass()` refuses fail-closed with the exact
 *          `NVMTL_G1_FB_*` bitmask and 0 PM4 dwords emitted.
 *   - Validates every emitted PM4 IB through `nvmtl_g1_exec_validate_ib()` (explicitly
 *     testing `va_high_first = 0xFFFF800000000000` -> `SPI_ATTRIBUTE_RING_BASE = 0x80000000`),
 *     runs the deterministic software golden compositor, verifies row-padding 0xA5 OOB
 *     sentinels, and exits 0.
 *
 * Gated --live mode (requires BOTH --live AND --i-understand-live-gpu):
 *   - Calling `--live` without `--i-understand-live-gpu` refuses immediately with exit code 3
 *     without opening IOKit.
 *   - With explicit acknowledgement: snapshots WindowServer PID + all 7 Phx/PhxAMDFB/VCN fault
 *     sysctls (`phx_pm_errors`, `phx_hang_kills`, `phx_soft_resets`, `phx_uma_vram_faults`,
 *     `phxfb_zc_faults`, `phx_vcn_errors`, `phx_vcn_resets`) before/after each scene, verifies
 *     kext_build == 36, allocates VMID B BOs (target, source textures, split VS/PS UBOs, Set-0
 *     tables, high-window 768 KiB SPI_ATTRIBUTE_RING, 1 MiB GFX11 graphics scratch ring, ISA,
 *     64-bit fence, IB), validates every IB fail-closed before submit, verifies pixel-exact /
 *     within-tolerance readback + row-padding OOB sentinels + 64-bit fence retirement, and frees
 *     every BO (asserting 0 leaked BOs).
 *
 * Pure-C test helpers can be included directly into offline ASan+UBSan unit tests via:
 *   #define NVMTL_G1_PROBE_TEST_HELPERS_ONLY
 *   #include "../tools/native_render_g1_probe.c"
 * without pulling in IOKit or main().
 */
#include "nvmtl_native_render_g1_exec.h"
#include "nvmtl_native_render_g1_plan.h"
#include "nvmtl_pm4_gfx11_render.h"
#include "nvmtl_pm4_gfx11_tex.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ================================================================================================================== *
 * Verified Stage 3 Phase 9 GFX11 Wave32 ISA Blobs (Compiled via Mesa ACO for CHIP_PHOENIX / GFX1103)                 *
 * Cross-checked against docs/STAGE3-AIR-NIR-GRAPHICS-VS-PS.md §3 and nvmtl_native_render_g1_exec.c:184-270.          *
 * All four blobs terminate with GFX11 `s_endpgm` (0xBFB00000) and match exact Phase 9 RSRC1..4 & SPI/DB metadata.    *
 * ================================================================================================================== */

#define NVMTL_G1_PROBE_ENDPGM_OPCODE 0xBFB00000u

/* 1. gfx_vs_quad_pos_uv.ll (NGG-VS, Wave32, 150 dwords / 600 exec B, user_sgpr=6, params=1, attr_ring=1)
 *    RSRC: 082C0003 / 0000000D / 003FFFFF / 03800001 | vs_out_cfg=00000000 pos_fmt=00000004
 *    HW:   s[0:1]=ring_offsets, s2=gs_tg_info, s3=merged_wave_info, s4=tess_offchip_offset, s5=gs_attr_offset
 *    ABI:  USER_DATA_GS[0..1] (s[8:9])   = quad_uniforms BDA { float4 pos_rect_ndc, float4 uv_rect } (32B)
 *          USER_DATA_GS[2..5] (s[10:13]) = GFX11 SPI Attribute Ring 4-dw V# (stride=16B) */
static const uint32_t k_g1_phase9_quad_vs_isa[150] = {
    0xBE8E010Cu, 0xBE8C010Au, 0xBFB50003u, 0x84008803u, 0xBF870009u, 0x937E00C1u,
    0xBFA50002u, 0xF8000941u, 0x80808000u, 0x95808003u, 0xBF89FFF0u, 0xBF870009u,
    0xBEFE0000u, 0xBFA5006Cu, 0x7E000280u, 0xBF850001u, 0xDC5E0000u, 0x08080000u,
    0xDC5E0010u, 0x0C080000u, 0xD6100001u, 0x02060A9Au, 0xD6100005u, 0x02060AB4u,
    0xBF870002u, 0x7C8A0280u, 0xD4450001u, 0x02020A80u, 0xBF850005u, 0xDC690000u,
    0x007C0080u, 0xDC690004u, 0x007C0080u, 0xDC690008u, 0x007C0080u, 0xDC69000Cu,
    0x007C0080u, 0xDC690010u, 0x007C0080u, 0xDC690014u, 0x007C0080u, 0xDC510000u,
    0x027C0080u, 0x7E0C0280u, 0xBF890BF7u, 0xD5010005u, 0x00061709u, 0x02081508u,
    0xBF8907F7u, 0xCA501D0Cu, 0x000600F2u, 0xD5010001u, 0x00061F0Du, 0xBF8903F7u,
    0xDC690018u, 0x007C0280u, 0xDC510004u, 0x037C0080u, 0xBF8903F7u, 0xDC69001Cu,
    0x007C0380u, 0xDC510008u, 0x087C0080u, 0xBF8903F7u, 0xDC690020u, 0x007C0880u,
    0xDC51000Cu, 0x097C0080u, 0xBF8903F7u, 0xDC690024u, 0x007C0980u, 0xDC510010u,
    0x0A7C0080u, 0xBF8903F7u, 0xDC690028u, 0x007C0A80u, 0xDC510014u, 0x0B7C0080u,
    0xBF8903F7u, 0xBF850001u, 0xDC69002Cu, 0x007C0B80u, 0xDC750018u, 0x007C0480u,
    0xDC510018u, 0x0C7C0080u, 0xBF8903F7u, 0xDC690030u, 0x007C0C80u, 0xDC51001Cu,
    0x0D7C0080u, 0xBF8903F7u, 0xDC690034u, 0x007C0D80u, 0xDC510020u, 0x0E7C0080u,
    0xBF8903F7u, 0xDC690038u, 0x007C0E80u, 0xDC510024u, 0x0F7C0080u, 0xBF8903F7u,
    0xDC69003Cu, 0x007C0F80u, 0xDC510028u, 0x107C0080u, 0xBF8903F7u, 0xDC690040u,
    0x007C1080u, 0xDC51002Cu, 0x117C0080u, 0xBF8903F7u, 0xBF850001u, 0xDC690044u,
    0x007C1180u, 0xDC6D0040u, 0x007C0080u, 0xBF850001u, 0xDC5D0030u, 0x007C0080u,
    0xDC550040u, 0x047C0080u, 0x80018703u, 0xBF870499u, 0x8B01C801u, 0x95868001u,
    0xBF870009u, 0xBEFE0006u, 0xBFA5000Eu, 0x8B05FF05u, 0x00007FFFu, 0xBF8704A9u,
    0x84058905u, 0x9303FF03u, 0x00040018u, 0x84038503u, 0xBF870099u, 0xD71F0006u,
    0x020006C1u, 0x7E100306u, 0xBF8903F7u, 0xE0740000u, 0x05830408u, 0xBEFE0000u,
    0xBFA50004u, 0xBC7C0000u, 0xBF8907F7u, 0xF80008CFu, 0x03020100u, 0xBFB00000u,
};

/* 2. gfx_ps_solid_color.ll (PS, Wave32, 9 dwords / 36 exec B, user_sgpr=2, scratch=0)
 *    RSRC: 002C0001 / 00000004 / 007F003F / 00020000 | ps_in_ena=00000002 ps_in_ctrl=00008000 baryc=00020000
 *    ABI:  USER_DATA_PS[0..1] = float4 color_buf BDA (16B) */
static const uint32_t k_g1_phase9_solid_ps_isa[9] = {
    0x7E000280u, 0xDC5E0000u, 0x00000000u, 0xBF8903F7u, 0x5E000300u, 0x5E040702u,
    0xF8000803u, 0x80800200u, 0xBFB00000u,
};

/* 3. gfx_ps_textured_quad.ll (PS, Wave32, 63 dwords / 252 exec B, user_sgpr=4, interp=1, tex=1)
 *    RSRC: 022CC001 / 00000009 / 007F003F / 00040000 | ps_in_ena=00000002 ps_in_ctrl=00008001 baryc=00020000
 *    ABI:  USER_DATA_PS[0..1] = float4 tint_buf BDA (16B)
 *          USER_DATA_PS[2..3] = Set-0 descriptor table BDA (64B: 32B T# + 16B S#) */
static const uint32_t k_g1_phase9_textured_ps_isa[63] = {
    0xBF850001u, 0xF40C0201u, 0xF8000000u, 0xF4080401u, 0xF8000020u, 0xBE85007Eu,
    0xBEFE1C7Eu, 0xBEFD0004u, 0xCE0F0002u, 0xCE0F0103u, 0xCD000104u, 0x040A0102u,
    0xCD000000u, 0x040E0103u, 0xBF870002u, 0xCD010704u, 0x04120302u, 0xCD010705u,
    0x04020303u, 0xBF89FC07u, 0xF07C0F04u, 0x10020004u, 0x7E0A0280u, 0xBF850007u,
    0xDC690000u, 0x007C0580u, 0xDC690004u, 0x007C0580u, 0xDC690008u, 0x007C0580u,
    0xDC69000Cu, 0x007C0580u, 0xDC690010u, 0x007C0580u, 0xDC690014u, 0x007C0580u,
    0xDC690018u, 0x007C0580u, 0xDC69001Cu, 0x007C0580u, 0xDC5E0000u, 0x04000005u,
    0xBE86007Eu, 0xBF8907F7u, 0xDC750000u, 0x007C0080u, 0xBEFE0005u, 0xDC5D0000u,
    0x007C0080u, 0xBEFE0006u, 0xBF8903F7u, 0xCC214008u, 0x82020104u, 0xCC224008u,
    0x82020305u, 0xCC214009u, 0x82020506u, 0xCC224009u, 0x82020707u, 0xBEFE0005u,
    0xF8000803u, 0x80800908u, 0xBFB00000u,
};

/* 4. gfx_ps_rounded_rect_mask.ll (PS, Wave32, 60 dwords / 240 exec B, user_sgpr=2, discard=1, scratch=0)
 *    RSRC: 002CC001 / 00000004 / 007F003F / 00040000 | ps_in_ena=00000F00 db_ctrl=00000050 (KILL_ENABLE)
 *    ABI:  USER_DATA_PS[0..1] = rounded_rect_params BDA (48B):
 *            float4 geom   = { center_x, center_y, half_w, half_h }
 *            float4 rad_aa = { radius_px, inv_aa_width, 0, 0 }
 *            float4 color  = { r, g, b, a } (unpremultiplied; PS premultiplies by a * sdf_cov) */
static const uint32_t k_g1_phase9_rounded_rect_ps_isa[60] = {
    0xBE82007Eu, 0xBEFE1C7Eu, 0x7E040280u, 0xBF850002u, 0xDC5E0000u, 0x04000002u,
    0xDC5E0010u, 0x08000002u, 0xDC5E0020u, 0x0C000002u, 0xBE83007Eu, 0xBF890BF7u,
    0x0A080104u, 0xBF8907F7u, 0xC94C1106u, 0x06040305u, 0x080E1107u, 0xBF8700A2u,
    0xD5040104u, 0x02020D04u, 0xD5040105u, 0x02020F05u, 0xCA940A80u, 0x06020880u,
    0xD65E0004u, 0x02020B04u, 0xBF870092u, 0x10060703u, 0x56060D06u, 0xBF8700B1u,
    0x7E066703u, 0xBF880FFFu, 0x06060903u, 0x0A100708u, 0xBF870091u, 0x081010F0u,
    0xD5088009u, 0x02021109u, 0xBF870001u, 0x7D2C1280u, 0x91027E02u, 0xBF870009u,
    0x987E807Eu, 0xBFA1000Du, 0xBEFE0002u, 0xBF8903F7u, 0x101E130Fu, 0xBF8701B1u,
    0x101C1F0Eu, 0xCC214000u, 0x82021F0Cu, 0xCC224000u, 0x82021F0Du, 0x5E1C1F0Eu,
    0xF8000803u, 0x80800E00u, 0xBFB00000u, 0xF8000800u, 0x80808080u, 0xBFB00000u,
};

typedef struct {
    const char     *name;
    const uint32_t *dwords;
    uint32_t        ndw;
    uint32_t        exec_bytes;
    uint32_t        wave_size;
    uint32_t        user_sgprs;
} nvmtl_g1_probe_isa_blob;

static inline nvmtl_g1_probe_isa_blob nvmtl_g1_probe_get_phase9_quad_vs_isa(void)
{
    nvmtl_g1_probe_isa_blob b = {
        "gfx_vs_quad_pos_uv", k_g1_phase9_quad_vs_isa,
        (uint32_t)(sizeof(k_g1_phase9_quad_vs_isa) / sizeof(k_g1_phase9_quad_vs_isa[0])),
        600u, 32u, 6u
    };
    return b;
}

static inline nvmtl_g1_probe_isa_blob nvmtl_g1_probe_get_phase9_solid_ps_isa(void)
{
    nvmtl_g1_probe_isa_blob b = {
        "gfx_ps_solid_color", k_g1_phase9_solid_ps_isa,
        (uint32_t)(sizeof(k_g1_phase9_solid_ps_isa) / sizeof(k_g1_phase9_solid_ps_isa[0])),
        36u, 32u, 2u
    };
    return b;
}

static inline nvmtl_g1_probe_isa_blob nvmtl_g1_probe_get_phase9_textured_ps_isa(void)
{
    nvmtl_g1_probe_isa_blob b = {
        "gfx_ps_textured_quad", k_g1_phase9_textured_ps_isa,
        (uint32_t)(sizeof(k_g1_phase9_textured_ps_isa) / sizeof(k_g1_phase9_textured_ps_isa[0])),
        252u, 32u, 4u
    };
    return b;
}

static inline nvmtl_g1_probe_isa_blob nvmtl_g1_probe_get_phase9_rounded_rect_ps_isa(void)
{
    nvmtl_g1_probe_isa_blob b = {
        "gfx_ps_rounded_rect_mask", k_g1_phase9_rounded_rect_ps_isa,
        (uint32_t)(sizeof(k_g1_phase9_rounded_rect_ps_isa) / sizeof(k_g1_phase9_rounded_rect_ps_isa[0])),
        240u, 32u, 2u
    };
    return b;
}

/* ================================================================================================================== *
 * Pure-C Surface Helpers, Uniform Layouts, Scene Specs & Software Golden Compositor (testable under ASan+UBSan)      *
 * ================================================================================================================== */

#define NVMTL_G1_PROBE_CLEAR_SENTINEL_U32  0x11223344u
#define NVMTL_G1_PROBE_PAD_SENTINEL_BYTE   0xA5u
#define NVMTL_G1_PROBE_MAX_SCENE_DRAWS     4u
#define NVMTL_G1_PROBE_MAX_SCENE_TEXTURES  2u

/* Stage 3 Phase 9 split VS/PS uniform buffer payloads (128B per draw slot inside the UBO BO):
 *   - `draw_aux[i].vs_ubo_va = ubo_base + i * 128 +  0` -> USER_DATA_GS[0..1] (VS reads {pos_rect_ndc, uv_rect} at +0)
 *   - `draw_aux[i].ps_ubo_va = ubo_base + i * 128 + 64` -> USER_DATA_PS[0..1] (PS reads color/tint/rrect params at +0)
 * Zero collision between NGG-VS and PS constant buffers on GFX11 hardware. */
typedef struct {
    float pos_rect_ndc[4]; /* (x0, y0, x1, y1) in clip-space NDC [-1..1] */
    float uv_rect[4];      /* (u0, v0, u1, v1) */
} nvmtl_g1_probe_vs_uniforms;

typedef struct {
    float geom[4];   /* (center_x, center_y, half_w, half_h) in pixel coordinates */
    float rad_aa[4]; /* (corner_radius_px, inv_aa_width, 0, 0) */
    float color[4];  /* unpremultiplied (r, g, b, a) */
} nvmtl_g1_probe_rrect_uniforms;

static inline uint32_t nvmtl_g1_probe_align_up_u32(uint32_t v, uint32_t a)
{
    if (!a) return v;
    return (v + a - 1u) & ~(a - 1u);
}

static inline uint64_t nvmtl_g1_probe_align_up_u64(uint64_t v, uint64_t a)
{
    if (!a) return v;
    return (v + a - 1ull) & ~(a - 1ull);
}

static inline float nvmtl_g1_probe_clamp01(float x)
{
    if (isnan(x) || x <= 0.0f) return 0.0f;
    if (x >= 1.0f) return 1.0f;
    return x;
}

static inline uint8_t nvmtl_g1_probe_quantize_unorm8(float x)
{
    const double scaled = floor((double)nvmtl_g1_probe_clamp01(x) * 255.0 + 0.5);
    if (scaled <= 0.0) return 0u;
    if (scaled >= 255.0) return 255u;
    return (uint8_t)scaled;
}

static inline uint32_t nvmtl_g1_probe_pack_px(nvmtl_g1_pixel_format fmt,
                                              uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    if (fmt == NVMTL_G1_FMT_BGRA8_UNORM || fmt == NVMTL_G1_FMT_BGRA8_SRGB)
        return ((uint32_t)b) | ((uint32_t)g << 8) | ((uint32_t)r << 16) | ((uint32_t)a << 24);
    return ((uint32_t)r) | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}

static inline void nvmtl_g1_probe_unpack_px(nvmtl_g1_pixel_format fmt, uint32_t px, uint8_t rgba[4])
{
    const uint8_t c0 = (uint8_t)(px & 0xFFu);
    const uint8_t c1 = (uint8_t)((px >> 8) & 0xFFu);
    const uint8_t c2 = (uint8_t)((px >> 16) & 0xFFu);
    const uint8_t c3 = (uint8_t)((px >> 24) & 0xFFu);
    if (fmt == NVMTL_G1_FMT_BGRA8_UNORM || fmt == NVMTL_G1_FMT_BGRA8_SRGB) {
        rgba[0] = c2; rgba[1] = c1; rgba[2] = c0; rgba[3] = c3;
    } else {
        rgba[0] = c0; rgba[1] = c1; rgba[2] = c2; rgba[3] = c3;
    }
}

static inline void nvmtl_g1_probe_prefill_surface(uint8_t *buf, uint32_t width, uint32_t height,
                                                  uint32_t pitch_bytes, uint32_t clear_px,
                                                  uint8_t pad_byte)
{
    if (!buf || width == 0u || height == 0u || pitch_bytes < width * 4u) return;
    const uint32_t row_bytes = width * 4u;
    const uint32_t pad_bytes = pitch_bytes - row_bytes;
    for (uint32_t y = 0u; y < height; y++) {
        uint8_t *row = buf + (size_t)y * (size_t)pitch_bytes;
        uint32_t *px = (uint32_t *)row;
        for (uint32_t x = 0u; x < width; x++)
            px[x] = clear_px;
        if (pad_bytes > 0u)
            memset(row + row_bytes, (int)pad_byte, (size_t)pad_bytes);
    }
}

typedef enum {
    NVMTL_G1_PROBE_PAT_WINDOW_PREMUL = 1, /* Semi-transparent premultiplied foreground window (A=0xC0) */
    NVMTL_G1_PROBE_PAT_HUD_OVERLAY   = 2, /* Semi-transparent premultiplied HUD badge (A=0xA0) */
} nvmtl_g1_probe_tex_pattern;

static inline void nvmtl_g1_probe_fill_tex_pattern(uint8_t *buf, uint32_t width, uint32_t height,
                                                   uint32_t pitch_bytes, nvmtl_g1_pixel_format fmt,
                                                   nvmtl_g1_probe_tex_pattern pat)
{
    if (!buf || width == 0u || height == 0u || pitch_bytes < width * 4u) return;
    const uint32_t row_bytes = width * 4u;
    const uint32_t pad_bytes = pitch_bytes - row_bytes;
    for (uint32_t y = 0u; y < height; y++) {
        uint8_t *row = buf + (size_t)y * (size_t)pitch_bytes;
        uint32_t *px = (uint32_t *)row;
        for (uint32_t x = 0u; x < width; x++) {
            uint8_t r = 0u, g = 0u, b = 0u, a = 255u;
            if (pat == NVMTL_G1_PROBE_PAT_WINDOW_PREMUL) {
                /* Premultiplied window surface (A=192 -> 0.753; RGB <= A). */
                const uint32_t titlebar = (y < 20u) ? 1u : 0u;
                a = 192u;
                if (titlebar) {
                    r = 160u; g = 164u; b = 172u;
                } else {
                    r = (uint8_t)(24u + ((x * 120u) / (width > 1u ? width - 1u : 1u)));
                    g = (uint8_t)(32u + ((y * 112u) / (height > 1u ? height - 1u : 1u)));
                    b = (uint8_t)((((x >> 4) ^ (y >> 4)) & 1u) ? 144u : 64u);
                }
            } else {
                /* Premultiplied HUD overlay surface (A=160 -> 0.627; RGB <= A). */
                a = 160u;
                r = (uint8_t)((((x >> 3) + (y >> 3)) & 1u) ? 148u : 48u);
                g = (uint8_t)(28u + ((x * 96u) / (width > 1u ? width - 1u : 1u)));
                b = (uint8_t)(120u - ((y * 64u) / (height > 1u ? height - 1u : 1u)));
            }
            px[x] = nvmtl_g1_probe_pack_px(fmt, r, g, b, a);
        }
        if (pad_bytes > 0u)
            memset(row + row_bytes, (int)NVMTL_G1_PROBE_PAD_SENTINEL_BYTE, (size_t)pad_bytes);
    }
}

/* ---- 4 WindowServer Multi-Layer Compositor Scenes ---------------------------------------------------------------- */

typedef enum {
    NVMTL_G1_SCENE_DESKTOP_BG_WINDOW  = 0, /* Opaque desktop wallpaper + premul textured window + PA_SC scissor */
    NVMTL_G1_SCENE_THREE_LAYER_STACK  = 1, /* 3 overlapping layers + painter's-order premul + inter-draw coherency */
    NVMTL_G1_SCENE_ROUNDED_WINDOW_CLIP = 2,/* G1b Stage 3 Phase 9 VS + rounded-rect SDF clip PS (KILL_ENABLE=1) */
    NVMTL_G1_SCENE_FALLBACK_REJECTION = 3, /* MSAA + depth-stencil + tiled pass -> fail-closed refusal (0 PM4 dw) */
    NVMTL_G1_SCENE_COUNT              = 4,
} nvmtl_g1_scene_id;

typedef struct {
    nvmtl_g1_scene_id       id;
    const char             *name;
    const char             *cli_key;
    uint32_t                rt_width;
    uint32_t                rt_height;
    nvmtl_g1_pixel_format   rt_fmt;
    int                     allow_g1b;
    int                     expect_fallback;
    uint64_t                expected_fb_bits;
    uint32_t                tex_count;
    uint32_t                tex_w[NVMTL_G1_PROBE_MAX_SCENE_TEXTURES];
    uint32_t                tex_h[NVMTL_G1_PROBE_MAX_SCENE_TEXTURES];
    nvmtl_g1_pixel_format   tex_fmt[NVMTL_G1_PROBE_MAX_SCENE_TEXTURES];
    nvmtl_g1_probe_tex_pattern tex_pat[NVMTL_G1_PROBE_MAX_SCENE_TEXTURES];
    uint32_t                default_tol_lsb;
} nvmtl_g1_scene_spec;

static inline void nvmtl_g1_probe_get_scene_spec(nvmtl_g1_scene_id id, nvmtl_g1_scene_spec *out)
{
    memset(out, 0, sizeof *out);
    switch (id) {
    case NVMTL_G1_SCENE_DESKTOP_BG_WINDOW:
        out->id = id;
        out->name = "ws-desktop-bg-window";
        out->cli_key = "desktop";
        out->rt_width = 256u;
        out->rt_height = 256u;
        out->rt_fmt = NVMTL_G1_FMT_BGRA8_UNORM;
        out->allow_g1b = 0;
        out->expect_fallback = 0;
        out->tex_count = 1u;
        out->tex_w[0] = 160u;
        out->tex_h[0] = 160u;
        out->tex_fmt[0] = NVMTL_G1_FMT_BGRA8_UNORM;
        out->tex_pat[0] = NVMTL_G1_PROBE_PAT_WINDOW_PREMUL;
        out->default_tol_lsb = 1u;
        break;

    case NVMTL_G1_SCENE_THREE_LAYER_STACK:
        out->id = id;
        out->name = "ws-three-layer-stack";
        out->cli_key = "stack";
        /* 200x200 BGRA8 -> 800B active row, 1024B 256B-aligned pitch (224B padding/row for OOB check). */
        out->rt_width = 200u;
        out->rt_height = 200u;
        out->rt_fmt = NVMTL_G1_FMT_BGRA8_UNORM;
        out->allow_g1b = 1; /* Enables CONST_ALPHA_OVER or G1b inter-draw coherency testing */
        out->expect_fallback = 0;
        out->tex_count = 2u;
        out->tex_w[0] = 128u;
        out->tex_h[0] = 128u;
        out->tex_fmt[0] = NVMTL_G1_FMT_BGRA8_UNORM;
        out->tex_pat[0] = NVMTL_G1_PROBE_PAT_WINDOW_PREMUL;
        out->tex_w[1] = 96u;
        out->tex_h[1] = 96u;
        out->tex_fmt[1] = NVMTL_G1_FMT_RGBA8_UNORM;
        out->tex_pat[1] = NVMTL_G1_PROBE_PAT_HUD_OVERLAY;
        out->default_tol_lsb = 2u;
        break;

    case NVMTL_G1_SCENE_ROUNDED_WINDOW_CLIP:
        out->id = id;
        out->name = "ws-rounded-window-clip";
        out->cli_key = "rounded";
        out->rt_width = 256u;
        out->rt_height = 256u;
        out->rt_fmt = NVMTL_G1_FMT_BGRA8_UNORM;
        out->allow_g1b = 1; /* G1b required for NVMTL_G1_SHADER_ROUNDED_RECT_CLIP */
        out->expect_fallback = 0;
        out->tex_count = 0u;
        out->default_tol_lsb = 2u; /* Analytic SDF AA coverage rounding tolerance */
        break;

    case NVMTL_G1_SCENE_FALLBACK_REJECTION:
    default:
        out->id = NVMTL_G1_SCENE_FALLBACK_REJECTION;
        out->name = "ws-fallback-rejection";
        out->cli_key = "fallback";
        out->rt_width = 256u;
        out->rt_height = 256u;
        out->rt_fmt = NVMTL_G1_FMT_BGRA8_UNORM;
        out->allow_g1b = 1;
        out->expect_fallback = 1;
        out->expected_fb_bits = NVMTL_G1_FB_MSAA | NVMTL_G1_FB_DEPTH_STENCIL | NVMTL_G1_FB_TILED_SURFACE;
        out->tex_count = 0u;
        out->default_tol_lsb = 0u;
        break;
    }
}

/* Built scene bundle passed directly into `nvmtl_g1_exec_encode_pass()` and the software golden compositor. */
typedef struct {
    nvmtl_g1_gate_config       gate;
    nvmtl_g1_render_pass_desc  pass;
    nvmtl_g1_draw_desc         draws[NVMTL_G1_PROBE_MAX_SCENE_DRAWS];
    nvmtl_g1_exec_draw_aux     draw_aux[NVMTL_G1_PROBE_MAX_SCENE_DRAWS];
    nvmtl_g1_exec_shader_set   shaders;
    nvmtl_g1_exec_pass_input   input;
    /* Mapping from draw index -> scene texture index (-1 if draw has no texture, or -2 if self-RT RAW sample). */
    int                        draw_tex_slot[NVMTL_G1_PROBE_MAX_SCENE_DRAWS];
    /* Stage 3 Phase 9 CPU uniform payloads for each draw (written to UBO BO in live mode). */
    nvmtl_g1_probe_vs_uniforms    vs_ubo[NVMTL_G1_PROBE_MAX_SCENE_DRAWS];
    float                         ps_color_ubo[NVMTL_G1_PROBE_MAX_SCENE_DRAWS][4];
    nvmtl_g1_probe_rrect_uniforms ps_rrect_ubo[NVMTL_G1_PROBE_MAX_SCENE_DRAWS];
} nvmtl_g1_scene_bundle;

/* VA addresses required to materialize one scene bundle (synthetic in dry-run, real VMID B BOs in live). */
typedef struct {
    uint64_t rt_va;
    uint64_t tex_va[NVMTL_G1_PROBE_MAX_SCENE_TEXTURES];
    uint64_t attr_ring_va;
    uint32_t attr_ring_bytes;
    uint64_t scratch_va;   /* 256B-aligned VMID B graphics scratch ring BO for Phase 9 SCRATCH_EN=1 shaders */
    uint32_t scratch_bytes;
    uint64_t quad_vs_va;
    uint64_t solid_ps_va;
    uint64_t tex_ps_va;
    uint64_t rrect_ps_va;
    uint64_t ubo_va;       /* 4 KiB low-window BO holding split VS (+0) / PS (+64) uniform structs (128B stride) */
    uint64_t set0_va;      /* High-window or low-window 4 KiB BO holding 64B-aligned Set-0 T#/S# tables */
    uint64_t fence_va;     /* 8B-aligned 64-bit post-pass RELEASE_MEM fence VA */
    uint64_t fence_seq;
} nvmtl_g1_scene_vas;

static inline nvmtl_g1_surface_desc nvmtl_g1_probe_make_surface(uint32_t sid, uint32_t w, uint32_t h,
                                                                nvmtl_g1_pixel_format fmt,
                                                                uint64_t vmid_b_va, int is_display)
{
    nvmtl_g1_surface_desc s;
    memset(&s, 0, sizeof s);
    uint32_t bpp = nvmtl_g1_format_bpp(fmt);
    if (bpp == 0u) bpp = 4u;
    s.surface_id = sid;
    s.plane = 0u;
    s.generation = is_display ? 1u : 0u;
    s.vmid_b_va = vmid_b_va;
    s.vmid_a_va = 0ull; /* Offscreen VMID B BO: no VMID A alias */
    s.width = w;
    s.height = h;
    s.row_pitch_bytes = nvmtl_g1_probe_align_up_u32(w * bpp, NVMTL_G1_SURF_PITCH_ALIGN);
    s.alloc_bytes = (uint64_t)s.row_pitch_bytes * (uint64_t)h;
    s.mip_level = 0u;
    s.slice = 0u;
    s.mip_count = 1u;
    s.array_length = 1u;
    s.sample_count = 1u;
    s.format = fmt;
    s.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
    s.tex_type = NVMTL_G1_TEX_2D;
    s.last_owner = NVMTL_G1_OWNER_NATIVE;
    s.is_iosurface = 0;
    s.is_display_target = is_display;
    s.surfshare_bound = is_display ? 1 : 0;
    return s;
}

static inline nvmtl_g1_sampler_desc nvmtl_g1_probe_make_sampler(nvmtl_g1_filter flt)
{
    nvmtl_g1_sampler_desc s;
    memset(&s, 0, sizeof s);
    s.min_filter = flt;
    s.mag_filter = flt;
    s.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    s.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    s.max_anisotropy = 1u;
    return s;
}

static inline void nvmtl_g1_probe_fill_vs_ubo(nvmtl_g1_probe_vs_uniforms *u,
                                              const float dst_rect[4], const float uv_rect[4],
                                              uint32_t rt_w, uint32_t rt_h)
{
    const float inv_w = 2.0f / (float)rt_w;
    const float inv_h = 2.0f / (float)rt_h;
    u->pos_rect_ndc[0] = dst_rect[0] * inv_w - 1.0f;
    u->pos_rect_ndc[1] = dst_rect[1] * inv_h - 1.0f;
    u->pos_rect_ndc[2] = dst_rect[2] * inv_w - 1.0f;
    u->pos_rect_ndc[3] = dst_rect[3] * inv_h - 1.0f;
    u->uv_rect[0] = uv_rect[0];
    u->uv_rect[1] = uv_rect[1];
    u->uv_rect[2] = uv_rect[2];
    u->uv_rect[3] = uv_rect[3];
}

static inline void nvmtl_g1_probe_build_scene(const nvmtl_g1_scene_spec *spec,
                                              const nvmtl_g1_scene_vas *vas,
                                              void *set0_cpu_buf, size_t set0_cpu_cap,
                                              nvmtl_g1_scene_bundle *out)
{
    memset(out, 0, sizeof *out);
    for (uint32_t i = 0u; i < NVMTL_G1_PROBE_MAX_SCENE_DRAWS; i++)
        out->draw_tex_slot[i] = -1;

    /* Gate: explicit native opt-in for standalone probe process ("native_render_g1_probe"). */
    nvmtl_g1_parse_gate_env("native_render_g1_probe", "native", "native_render_g1_probe",
                            NULL, spec->allow_g1b, &out->gate);

    /* Bind Stage 3 Phase 9 GFX11 Wave32 shader metadata. */
    nvmtl_g1_exec_init_phase9_quad_vs(&out->shaders.quad_vs, vas->quad_vs_va);
    nvmtl_g1_exec_init_phase9_solid_ps(&out->shaders.solid_ps, vas->solid_ps_va);
    nvmtl_g1_exec_init_phase9_textured_ps(&out->shaders.textured_ps, vas->tex_ps_va);
    nvmtl_g1_exec_init_phase9_rounded_rect_ps(&out->shaders.rounded_rect_ps, vas->rrect_ps_va);
    nvmtl_g1_exec_init_phase9_quad_vs(&out->shaders.custom_vs, vas->quad_vs_va);
    nvmtl_g1_exec_init_phase9_textured_ps(&out->shaders.custom_ps, vas->tex_ps_va);

    /* Base render pass descriptor (single SW_LINEAR color target 0, LOAD_LOAD to preserve pre-fill sentinel). */
    out->pass.color_attachment_count = 1u;
    out->pass.color[0].surface = nvmtl_g1_probe_make_surface(
        100u + (uint32_t)spec->id, spec->rt_width, spec->rt_height, spec->rt_fmt, vas->rt_va, 0);
    out->pass.color[0].load_action = NVMTL_G1_LOAD_LOAD;
    out->pass.color[0].store_action = NVMTL_G1_STORE_STORE;
    out->pass.render_target_width = spec->rt_width;
    out->pass.render_target_height = spec->rt_height;
    out->pass.render_target_array_length = 1u;
    out->pass.draws = out->draws;

    /* Slot layout inside UBO BO: each draw gets 128B (VS UBO at +0, PS UBO at +64). */
    const uint64_t ubo_base = vas->ubo_va;
    const uint64_t set0_base = vas->set0_va;

    switch (spec->id) {
    case NVMTL_G1_SCENE_DESKTOP_BG_WINDOW: {
        out->pass.draw_count = 2u;

        /* Draw 0: Opaque solid desktop wallpaper covering full 256x256 RT. */
        nvmtl_g1_draw_desc *d0 = &out->draws[0];
        d0->pipeline.archetype = NVMTL_G1_SHADER_SOLID_FILL;
        d0->pipeline.wave_size = 32u;
        d0->pipeline.blend = NVMTL_G1_BLEND_OPAQUE;
        d0->pipeline.color_write_mask = 0xFu;
        d0->prim_type = NVMTL_G1_PRIM_TRIANGLE;
        d0->vertex_or_index_count = 6u;
        d0->instance_count = 1u;
        d0->has_scissor = 0;

        nvmtl_g1_exec_draw_aux *a0 = &out->draw_aux[0];
        a0->dst_rect[0] = 0.0f; a0->dst_rect[1] = 0.0f;
        a0->dst_rect[2] = (float)spec->rt_width; a0->dst_rect[3] = (float)spec->rt_height;
        a0->uv_rect[2] = 1.0f; a0->uv_rect[3] = 1.0f;
        a0->color_rgba[0] = 0.12f; a0->color_rgba[1] = 0.24f;
        a0->color_rgba[2] = 0.42f; a0->color_rgba[3] = 1.00f;
        a0->uniform_buf_va = ubo_base + 0u;
        a0->vs_ubo_va = ubo_base + 0u;
        a0->ps_ubo_va = ubo_base + 64u;
        nvmtl_g1_probe_fill_vs_ubo(&out->vs_ubo[0], a0->dst_rect, a0->uv_rect, spec->rt_width, spec->rt_height);
        memcpy(out->ps_color_ubo[0], a0->color_rgba, sizeof(out->ps_color_ubo[0]));

        /* Draw 1: Premultiplied textured foreground window [48..208)x[48..208) clipped by PA_SC scissor [64..192)x[56..200). */
        nvmtl_g1_draw_desc *d1 = &out->draws[1];
        d1->pipeline.archetype = NVMTL_G1_SHADER_TEXTURED_QUAD;
        d1->pipeline.wave_size = 32u;
        d1->pipeline.blend = NVMTL_G1_BLEND_PREMUL_SRCOVER;
        d1->pipeline.color_write_mask = 0xFu;
        d1->prim_type = NVMTL_G1_PRIM_TRIANGLE;
        d1->vertex_or_index_count = 6u;
        d1->instance_count = 1u;
        d1->n_frag_textures = 1u;
        d1->frag_textures[0] = nvmtl_g1_probe_make_surface(
            201u, spec->tex_w[0], spec->tex_h[0], spec->tex_fmt[0], vas->tex_va[0], 0);
        d1->n_frag_samplers = 1u;
        d1->frag_samplers[0] = nvmtl_g1_probe_make_sampler(NVMTL_G1_FILTER_NEAREST);
        d1->has_scissor = 1;
        d1->scissor.x = 64u; d1->scissor.y = 56u;
        d1->scissor.width = 128u; d1->scissor.height = 144u;

        nvmtl_g1_exec_draw_aux *a1 = &out->draw_aux[1];
        a1->dst_rect[0] = 48.0f; a1->dst_rect[1] = 48.0f;
        a1->dst_rect[2] = 208.0f; a1->dst_rect[3] = 208.0f;
        a1->uv_rect[0] = 0.0f; a1->uv_rect[1] = 0.0f;
        a1->uv_rect[2] = 1.0f; a1->uv_rect[3] = 1.0f;
        a1->color_rgba[0] = 1.0f; a1->color_rgba[1] = 1.0f;
        a1->color_rgba[2] = 1.0f; a1->color_rgba[3] = 1.0f;
        a1->uniform_buf_va = ubo_base + 128u;
        a1->vs_ubo_va = ubo_base + 128u;
        a1->ps_ubo_va = ubo_base + 128u + 64u;
        a1->set0_table_va = set0_base + 0u;
        out->draw_tex_slot[1] = 0;
        nvmtl_g1_probe_fill_vs_ubo(&out->vs_ubo[1], a1->dst_rect, a1->uv_rect, spec->rt_width, spec->rt_height);
        memcpy(out->ps_color_ubo[1], a1->color_rgba, sizeof(out->ps_color_ubo[1]));
        break;
    }

    case NVMTL_G1_SCENE_THREE_LAYER_STACK: {
        /* 3 overlapping compositor layers + an explicit inter-draw coherency barrier boundary:
         *   Draw 0: Opaque background solid fill (200x200).
         *   Draw 1: Semi-transparent premul textured mid-window [24..152)x[24..152) (tex 0).
         *   Draw 2: Clipped HUD overlay [72..168)x[72..168) with CONST_ALPHA_OVER (0.85) + scissor [80..160)x[80..156) (tex 1).
         *   Draw 3: Second CONST_ALPHA_OVER accent strip [80..160)x[80..92) with distinct blend_color (0.50) to
         *           trigger nvmtl_g1_plan_barriers()'s inter-draw PS_PARTIAL_FLUSH barrier. */
        out->pass.draw_count = 4u;

        /* Draw 0: Opaque desktop wallpaper */
        nvmtl_g1_draw_desc *d0 = &out->draws[0];
        d0->pipeline.archetype = NVMTL_G1_SHADER_SOLID_FILL;
        d0->pipeline.wave_size = 32u;
        d0->pipeline.blend = NVMTL_G1_BLEND_OPAQUE;
        d0->pipeline.color_write_mask = 0xFu;
        d0->prim_type = NVMTL_G1_PRIM_TRIANGLE;
        d0->vertex_or_index_count = 6u;
        d0->instance_count = 1u;

        nvmtl_g1_exec_draw_aux *a0 = &out->draw_aux[0];
        a0->dst_rect[0] = 0.0f; a0->dst_rect[1] = 0.0f;
        a0->dst_rect[2] = (float)spec->rt_width; a0->dst_rect[3] = (float)spec->rt_height;
        a0->uv_rect[2] = 1.0f; a0->uv_rect[3] = 1.0f;
        a0->color_rgba[0] = 0.10f; a0->color_rgba[1] = 0.16f;
        a0->color_rgba[2] = 0.26f; a0->color_rgba[3] = 1.00f;
        a0->uniform_buf_va = ubo_base + 0u;
        a0->vs_ubo_va = ubo_base + 0u;
        a0->ps_ubo_va = ubo_base + 64u;
        nvmtl_g1_probe_fill_vs_ubo(&out->vs_ubo[0], a0->dst_rect, a0->uv_rect, spec->rt_width, spec->rt_height);
        memcpy(out->ps_color_ubo[0], a0->color_rgba, sizeof(out->ps_color_ubo[0]));

        /* Draw 1: Semi-transparent premultiplied mid-window (128x128 BGRA8 tex 0) */
        nvmtl_g1_draw_desc *d1 = &out->draws[1];
        d1->pipeline.archetype = NVMTL_G1_SHADER_TEXTURED_QUAD;
        d1->pipeline.wave_size = 32u;
        d1->pipeline.blend = NVMTL_G1_BLEND_PREMUL_SRCOVER;
        d1->pipeline.color_write_mask = 0xFu;
        d1->prim_type = NVMTL_G1_PRIM_TRIANGLE;
        d1->vertex_or_index_count = 6u;
        d1->instance_count = 1u;
        d1->n_frag_textures = 1u;
        d1->frag_textures[0] = nvmtl_g1_probe_make_surface(
            301u, spec->tex_w[0], spec->tex_h[0], spec->tex_fmt[0], vas->tex_va[0], 0);
        d1->n_frag_samplers = 1u;
        d1->frag_samplers[0] = nvmtl_g1_probe_make_sampler(NVMTL_G1_FILTER_NEAREST);

        nvmtl_g1_exec_draw_aux *a1 = &out->draw_aux[1];
        a1->dst_rect[0] = 24.0f; a1->dst_rect[1] = 24.0f;
        a1->dst_rect[2] = 152.0f; a1->dst_rect[3] = 152.0f;
        a1->uv_rect[2] = 1.0f; a1->uv_rect[3] = 1.0f;
        a1->color_rgba[0] = 1.0f; a1->color_rgba[1] = 1.0f;
        a1->color_rgba[2] = 1.0f; a1->color_rgba[3] = 1.0f;
        a1->uniform_buf_va = ubo_base + 128u;
        a1->vs_ubo_va = ubo_base + 128u;
        a1->ps_ubo_va = ubo_base + 128u + 64u;
        a1->set0_table_va = set0_base + 0u;
        out->draw_tex_slot[1] = 0;
        nvmtl_g1_probe_fill_vs_ubo(&out->vs_ubo[1], a1->dst_rect, a1->uv_rect, spec->rt_width, spec->rt_height);
        memcpy(out->ps_color_ubo[1], a1->color_rgba, sizeof(out->ps_color_ubo[1]));

        /* Draw 2: Top-most clipped HUD overlay (96x96 RGBA8 tex 1) with CONST_ALPHA_OVER + scissor */
        nvmtl_g1_draw_desc *d2 = &out->draws[2];
        d2->pipeline.archetype = NVMTL_G1_SHADER_TEXTURED_QUAD;
        d2->pipeline.wave_size = 32u;
        d2->pipeline.blend = NVMTL_G1_BLEND_CONST_ALPHA_OVER;
        d2->pipeline.color_write_mask = 0xFu;
        d2->pipeline.uses_blend_color = 1;
        d2->blend_color[0] = 1.0f; d2->blend_color[1] = 1.0f;
        d2->blend_color[2] = 1.0f; d2->blend_color[3] = 0.75f;
        d2->prim_type = NVMTL_G1_PRIM_TRIANGLE;
        d2->vertex_or_index_count = 6u;
        d2->instance_count = 1u;
        d2->n_frag_textures = 1u;
        d2->frag_textures[0] = nvmtl_g1_probe_make_surface(
            302u, spec->tex_w[1], spec->tex_h[1], spec->tex_fmt[1], vas->tex_va[1], 0);
        d2->n_frag_samplers = 1u;
        d2->frag_samplers[0] = nvmtl_g1_probe_make_sampler(NVMTL_G1_FILTER_NEAREST);
        d2->has_scissor = 1;
        d2->scissor.x = 80u; d2->scissor.y = 80u;
        d2->scissor.width = 80u; d2->scissor.height = 76u;

        nvmtl_g1_exec_draw_aux *a2 = &out->draw_aux[2];
        a2->dst_rect[0] = 72.0f; a2->dst_rect[1] = 72.0f;
        a2->dst_rect[2] = 168.0f; a2->dst_rect[3] = 168.0f;
        a2->uv_rect[2] = 1.0f; a2->uv_rect[3] = 1.0f;
        a2->color_rgba[0] = 1.0f; a2->color_rgba[1] = 1.0f;
        a2->color_rgba[2] = 1.0f; a2->color_rgba[3] = 1.0f;
        a2->uniform_buf_va = ubo_base + 256u;
        a2->vs_ubo_va = ubo_base + 256u;
        a2->ps_ubo_va = ubo_base + 256u + 64u;
        a2->set0_table_va = set0_base + 64u;
        out->draw_tex_slot[2] = 1;
        nvmtl_g1_probe_fill_vs_ubo(&out->vs_ubo[2], a2->dst_rect, a2->uv_rect, spec->rt_width, spec->rt_height);
        memcpy(out->ps_color_ubo[2], a2->color_rgba, sizeof(out->ps_color_ubo[2]));

        /* Draw 3: HUD top accent strip with distinct CONST_ALPHA_OVER (0.50) -> forces inter-draw PS_PARTIAL_FLUSH */
        nvmtl_g1_draw_desc *d3 = &out->draws[3];
        d3->pipeline.archetype = NVMTL_G1_SHADER_SOLID_FILL;
        d3->pipeline.wave_size = 32u;
        d3->pipeline.blend = NVMTL_G1_BLEND_CONST_ALPHA_OVER;
        d3->pipeline.color_write_mask = 0xFu;
        d3->pipeline.uses_blend_color = 1;
        d3->blend_color[0] = 1.0f; d3->blend_color[1] = 1.0f;
        d3->blend_color[2] = 1.0f; d3->blend_color[3] = 0.50f;
        d3->prim_type = NVMTL_G1_PRIM_TRIANGLE;
        d3->vertex_or_index_count = 6u;
        d3->instance_count = 1u;
        d3->has_scissor = 1;
        d3->scissor.x = 80u; d3->scissor.y = 80u;
        d3->scissor.width = 80u; d3->scissor.height = 16u;

        nvmtl_g1_exec_draw_aux *a3 = &out->draw_aux[3];
        a3->dst_rect[0] = 80.0f; a3->dst_rect[1] = 80.0f;
        a3->dst_rect[2] = 160.0f; a3->dst_rect[3] = 96.0f;
        a3->uv_rect[2] = 1.0f; a3->uv_rect[3] = 1.0f;
        a3->color_rgba[0] = 0.90f; a3->color_rgba[1] = 0.40f;
        a3->color_rgba[2] = 0.15f; a3->color_rgba[3] = 1.00f;
        a3->uniform_buf_va = ubo_base + 384u;
        a3->vs_ubo_va = ubo_base + 384u;
        a3->ps_ubo_va = ubo_base + 384u + 64u;
        nvmtl_g1_probe_fill_vs_ubo(&out->vs_ubo[3], a3->dst_rect, a3->uv_rect, spec->rt_width, spec->rt_height);
        memcpy(out->ps_color_ubo[3], a3->color_rgba, sizeof(out->ps_color_ubo[3]));
        break;
    }

    case NVMTL_G1_SCENE_ROUNDED_WINDOW_CLIP: {
        /* 2-layer WindowServer rounded window pass:
         *   Draw 0: Opaque desktop wallpaper (256x256).
         *   Draw 1: Rounded-rect SDF clipped window card [36..220)x[44..212), corner_radius=20px,
         *           using Stage 3 Phase 9 `gfx_vs_quad_pos_uv` + `gfx_ps_rounded_rect_mask`
         *           (premultiplied RGBA export + `air.discard_fragment` outside corner radius). */
        out->pass.draw_count = 2u;

        nvmtl_g1_draw_desc *d0 = &out->draws[0];
        d0->pipeline.archetype = NVMTL_G1_SHADER_SOLID_FILL;
        d0->pipeline.wave_size = 32u;
        d0->pipeline.blend = NVMTL_G1_BLEND_OPAQUE;
        d0->pipeline.color_write_mask = 0xFu;
        d0->prim_type = NVMTL_G1_PRIM_TRIANGLE;
        d0->vertex_or_index_count = 6u;
        d0->instance_count = 1u;

        nvmtl_g1_exec_draw_aux *a0 = &out->draw_aux[0];
        a0->dst_rect[0] = 0.0f; a0->dst_rect[1] = 0.0f;
        a0->dst_rect[2] = (float)spec->rt_width; a0->dst_rect[3] = (float)spec->rt_height;
        a0->uv_rect[2] = 1.0f; a0->uv_rect[3] = 1.0f;
        a0->color_rgba[0] = 0.08f; a0->color_rgba[1] = 0.14f;
        a0->color_rgba[2] = 0.22f; a0->color_rgba[3] = 1.00f;
        a0->uniform_buf_va = ubo_base + 0u;
        a0->vs_ubo_va = ubo_base + 0u;
        a0->ps_ubo_va = ubo_base + 64u;
        nvmtl_g1_probe_fill_vs_ubo(&out->vs_ubo[0], a0->dst_rect, a0->uv_rect, spec->rt_width, spec->rt_height);
        memcpy(out->ps_color_ubo[0], a0->color_rgba, sizeof(out->ps_color_ubo[0]));

        nvmtl_g1_draw_desc *d1 = &out->draws[1];
        d1->pipeline.archetype = NVMTL_G1_SHADER_ROUNDED_RECT_CLIP;
        d1->pipeline.wave_size = 32u;
        d1->pipeline.blend = NVMTL_G1_BLEND_PREMUL_SRCOVER;
        d1->pipeline.color_write_mask = 0xFu;
        d1->prim_type = NVMTL_G1_PRIM_TRIANGLE;
        d1->vertex_or_index_count = 6u;
        d1->instance_count = 1u;
        d1->has_scissor = 1;
        d1->scissor.x = 32u; d1->scissor.y = 40u;
        d1->scissor.width = 192u; d1->scissor.height = 176u;

        nvmtl_g1_exec_draw_aux *a1 = &out->draw_aux[1];
        a1->dst_rect[0] = 36.0f; a1->dst_rect[1] = 44.0f;
        a1->dst_rect[2] = 220.0f; a1->dst_rect[3] = 212.0f;
        a1->uv_rect[2] = 1.0f; a1->uv_rect[3] = 1.0f;
        a1->color_rgba[0] = 0.88f; a1->color_rgba[1] = 0.90f;
        a1->color_rgba[2] = 0.94f; a1->color_rgba[3] = 0.92f;
        a1->corner_radius_px = 20.0f;
        a1->border_width_px = 0.0f;
        a1->uniform_buf_va = ubo_base + 128u;
        a1->vs_ubo_va = ubo_base + 128u;
        a1->ps_ubo_va = ubo_base + 128u + 64u;
        nvmtl_g1_probe_fill_vs_ubo(&out->vs_ubo[1], a1->dst_rect, a1->uv_rect, spec->rt_width, spec->rt_height);

        /* Match gfx_ps_rounded_rect_mask.ll exact uniform struct layout */
        out->ps_rrect_ubo[1].geom[0] = 0.5f * (a1->dst_rect[0] + a1->dst_rect[2]); /* center_x = 128.0 */
        out->ps_rrect_ubo[1].geom[1] = 0.5f * (a1->dst_rect[1] + a1->dst_rect[3]); /* center_y = 128.0 */
        out->ps_rrect_ubo[1].geom[2] = 0.5f * (a1->dst_rect[2] - a1->dst_rect[0]); /* half_w   =  92.0 */
        out->ps_rrect_ubo[1].geom[3] = 0.5f * (a1->dst_rect[3] - a1->dst_rect[1]); /* half_h   =  84.0 */
        out->ps_rrect_ubo[1].rad_aa[0] = a1->corner_radius_px;                     /* radius   =  20.0 */
        out->ps_rrect_ubo[1].rad_aa[1] = 1.0f;                                     /* inv_aa   =   1.0 */
        out->ps_rrect_ubo[1].rad_aa[2] = 0.0f;
        out->ps_rrect_ubo[1].rad_aa[3] = 0.0f;
        memcpy(out->ps_rrect_ubo[1].color, a1->color_rgba, sizeof(out->ps_rrect_ubo[1].color));
        break;
    }

    case NVMTL_G1_SCENE_FALLBACK_REJECTION:
    default: {
        /* Intentionally invalid for G1: 4x MSAA + depth/stencil attachment + optimal tiled RT.
         * Must be refused fail-closed by nvmtl_g1_exec_encode_pass() with 0 PM4 dwords emitted. */
        out->pass.color[0].surface.sample_count = 4u;
        out->pass.color[0].surface.tiling = NVMTL_G1_TILING_OPTIMAL_TILED;
        out->pass.has_depth_attachment = 1;
        out->pass.has_stencil_attachment = 1;
        out->pass.draw_count = 1u;

        nvmtl_g1_draw_desc *d0 = &out->draws[0];
        d0->pipeline.archetype = NVMTL_G1_SHADER_SOLID_FILL;
        d0->pipeline.wave_size = 32u;
        d0->pipeline.blend = NVMTL_G1_BLEND_OPAQUE;
        d0->pipeline.color_write_mask = 0xFu;
        d0->pipeline.uses_depth_test = 1;
        d0->prim_type = NVMTL_G1_PRIM_TRIANGLE;
        d0->vertex_or_index_count = 6u;
        d0->instance_count = 1u;
        break;
    }
    }

    out->input.gate = &out->gate;
    out->input.pass = &out->pass;
    out->input.draw_aux = out->draw_aux;
    out->input.shaders = &out->shaders;
    out->input.attr_ring_va = vas->attr_ring_va;
    out->input.attr_ring_bytes = vas->attr_ring_bytes;
    out->input.scratch_va = vas->scratch_va;
    out->input.scratch_bytes = vas->scratch_bytes;
    out->input.fence_va = vas->fence_va;
    out->input.fence_seq = vas->fence_seq;
    out->input.set0_cpu_buf = set0_cpu_buf;
    out->input.set0_cpu_cap = set0_cpu_cap;
}

/* ---- Software Golden Compositor Reference (Matches Phase 9 VS/PS + GFX11 CB0 Blending) --------------------------- */

typedef struct {
    const uint8_t        *pixels;
    uint32_t              width;
    uint32_t              height;
    uint32_t              row_pitch_bytes;
    nvmtl_g1_pixel_format format;
} nvmtl_g1_probe_sw_tex;

static inline void nvmtl_g1_probe_sw_unpack_rt(nvmtl_g1_pixel_format fmt, const uint8_t *px, float out[4])
{
    if (fmt == NVMTL_G1_FMT_BGRA8_UNORM || fmt == NVMTL_G1_FMT_BGRA8_SRGB) {
        out[0] = (float)px[2] / 255.0f;
        out[1] = (float)px[1] / 255.0f;
        out[2] = (float)px[0] / 255.0f;
        out[3] = (float)px[3] / 255.0f;
    } else {
        out[0] = (float)px[0] / 255.0f;
        out[1] = (float)px[1] / 255.0f;
        out[2] = (float)px[2] / 255.0f;
        out[3] = (float)px[3] / 255.0f;
    }
}

static inline void nvmtl_g1_probe_sw_pack_rt(nvmtl_g1_pixel_format fmt, const float in[4], uint8_t *px)
{
    const uint8_t r = nvmtl_g1_probe_quantize_unorm8(in[0]);
    const uint8_t g = nvmtl_g1_probe_quantize_unorm8(in[1]);
    const uint8_t b = nvmtl_g1_probe_quantize_unorm8(in[2]);
    const uint8_t a = nvmtl_g1_probe_quantize_unorm8(in[3]);
    if (fmt == NVMTL_G1_FMT_BGRA8_UNORM || fmt == NVMTL_G1_FMT_BGRA8_SRGB) {
        px[0] = b; px[1] = g; px[2] = r; px[3] = a;
    } else {
        px[0] = r; px[1] = g; px[2] = b; px[3] = a;
    }
}

static inline void nvmtl_g1_probe_sw_sample_tex(const nvmtl_g1_probe_sw_tex *tv,
                                                const nvmtl_g1_sampler_desc *samp,
                                                float u, float v, float out[4])
{
    const float w = (float)tv->width;
    const float h = (float)tv->height;
    const float unorm_u = (samp && samp->unnormalized_coords) ? u : (u * w);
    const float unorm_v = (samp && samp->unnormalized_coords) ? v : (v * h);

    if (!samp || (samp->min_filter == NVMTL_G1_FILTER_NEAREST && samp->mag_filter == NVMTL_G1_FILTER_NEAREST)) {
        int tx = (int)floorf(unorm_u);
        int ty = (int)floorf(unorm_v);
        if (tx < 0) tx = 0;
        if (tx >= (int)tv->width) tx = (int)tv->width - 1;
        if (ty < 0) ty = 0;
        if (ty >= (int)tv->height) ty = (int)tv->height - 1;
        const uint8_t *p = tv->pixels + (size_t)ty * (size_t)tv->row_pitch_bytes + (size_t)tx * 4u;
        nvmtl_g1_probe_sw_unpack_rt(tv->format, p, out);
        return;
    }

    const float fx = unorm_u - 0.5f;
    const float fy = unorm_v - 0.5f;
    const int x0 = (int)floorf(fx);
    const int y0 = (int)floorf(fy);
    const float a = fx - (float)x0;
    const float b = fy - (float)y0;
    const int xs[2] = { x0, x0 + 1 };
    const int ys[2] = { y0, y0 + 1 };
    float c[4][4];
    for (int iy = 0; iy < 2; iy++) {
        int cy = ys[iy];
        if (cy < 0) cy = 0;
        if (cy >= (int)tv->height) cy = (int)tv->height - 1;
        for (int ix = 0; ix < 2; ix++) {
            int cx = xs[ix];
            if (cx < 0) cx = 0;
            if (cx >= (int)tv->width) cx = (int)tv->width - 1;
            const uint8_t *p = tv->pixels + (size_t)cy * (size_t)tv->row_pitch_bytes + (size_t)cx * 4u;
            nvmtl_g1_probe_sw_unpack_rt(tv->format, p, c[iy * 2 + ix]);
        }
    }
    const float w00 = (1.0f - a) * (1.0f - b);
    const float w10 = a * (1.0f - b);
    const float w01 = (1.0f - a) * b;
    const float w11 = a * b;
    for (int ch = 0; ch < 4; ch++)
        out[ch] = c[0][ch] * w00 + c[1][ch] * w10 + c[2][ch] * w01 + c[3][ch] * w11;
}

static inline void nvmtl_g1_probe_sw_blend(nvmtl_g1_blend_kind mode,
                                           const float blend_color[4],
                                           const float src[4], const float dst[4],
                                           float out[4])
{
    const float sr = nvmtl_g1_probe_clamp01(src[0]);
    const float sg = nvmtl_g1_probe_clamp01(src[1]);
    const float sb = nvmtl_g1_probe_clamp01(src[2]);
    const float sa = nvmtl_g1_probe_clamp01(src[3]);

    switch (mode) {
    case NVMTL_G1_BLEND_OPAQUE:
        out[0] = sr; out[1] = sg; out[2] = sb; out[3] = sa;
        break;
    case NVMTL_G1_BLEND_PREMUL_SRCOVER: {
        const float inv = 1.0f - sa;
        out[0] = nvmtl_g1_probe_clamp01(sr + dst[0] * inv);
        out[1] = nvmtl_g1_probe_clamp01(sg + dst[1] * inv);
        out[2] = nvmtl_g1_probe_clamp01(sb + dst[2] * inv);
        out[3] = nvmtl_g1_probe_clamp01(sa + dst[3] * inv);
        break;
    }
    case NVMTL_G1_BLEND_SRC_ALPHA_OVER: {
        const float inv = 1.0f - sa;
        out[0] = nvmtl_g1_probe_clamp01(sr * sa + dst[0] * inv);
        out[1] = nvmtl_g1_probe_clamp01(sg * sa + dst[1] * inv);
        out[2] = nvmtl_g1_probe_clamp01(sb * sa + dst[2] * inv);
        out[3] = nvmtl_g1_probe_clamp01(sa + dst[3] * inv);
        break;
    }
    case NVMTL_G1_BLEND_CONST_ALPHA_OVER: {
        const float ca = blend_color ? nvmtl_g1_probe_clamp01(blend_color[3]) : 1.0f;
        const float inv = 1.0f - ca;
        out[0] = nvmtl_g1_probe_clamp01(sr * ca + dst[0] * inv);
        out[1] = nvmtl_g1_probe_clamp01(sg * ca + dst[1] * inv);
        out[2] = nvmtl_g1_probe_clamp01(sb * ca + dst[2] * inv);
        out[3] = nvmtl_g1_probe_clamp01(sa * ca + dst[3] * inv);
        break;
    }
    default:
        out[0] = dst[0]; out[1] = dst[1]; out[2] = dst[2]; out[3] = dst[3];
        break;
    }
}

/* Exact software mirror of `tests/fixtures/stage3_air/gfx_ps_rounded_rect_mask.ll`.
 * Returns 1 if pixel is emitted (out_rgba filled with premultiplied RGBA), 0 if discarded. */
static inline int nvmtl_g1_probe_sw_eval_rounded_rect(const nvmtl_g1_probe_rrect_uniforms *u,
                                                      float px, float py, float out_rgba[4])
{
    const float dx = fabsf(px - u->geom[0]);
    const float dy = fabsf(py - u->geom[1]);
    const float rad = u->rad_aa[0];
    const float inv_aa = u->rad_aa[1];
    const float qx = dx - (u->geom[2] - rad);
    const float qy = dy - (u->geom[3] - rad);
    const float ox = (qx > 0.0f) ? qx : 0.0f;
    const float oy = (qy > 0.0f) ? qy : 0.0f;
    const float out_d = sqrtf(ox * ox + oy * oy);
    const float qmax = (qx > qy) ? qx : qy;
    const float in_d = (qmax < 0.0f) ? qmax : 0.0f;
    const float sdf = out_d + in_d - rad;
    const float cov = nvmtl_g1_probe_clamp01((0.5f - sdf) * inv_aa);
    if (cov <= 0.0f) return 0; /* air.discard_fragment() */

    const float alpha = u->color[3] * cov;
    out_rgba[0] = u->color[0] * alpha;
    out_rgba[1] = u->color[1] * alpha;
    out_rgba[2] = u->color[2] * alpha;
    out_rgba[3] = alpha;
    return 1;
}

static inline int nvmtl_g1_probe_sw_render_scene(const nvmtl_g1_scene_bundle *bundle,
                                                 const nvmtl_g1_probe_sw_tex *tex_slots,
                                                 uint32_t tex_slot_count,
                                                 uint8_t *rt_buf, size_t rt_buf_bytes)
{
    if (!bundle || !rt_buf) return 0;
    const nvmtl_g1_surface_desc *rt = &bundle->pass.color[0].surface;
    const uint32_t rt_w = rt->width;
    const uint32_t rt_h = rt->height;
    const uint32_t rt_pitch = rt->row_pitch_bytes;
    if (rt_w == 0u || rt_h == 0u || (size_t)rt_pitch * (size_t)rt_h > rt_buf_bytes) return 0;

    if (bundle->pass.color[0].load_action == NVMTL_G1_LOAD_CLEAR) {
        for (uint32_t y = 0u; y < rt_h; y++) {
            uint8_t *row = rt_buf + (size_t)y * (size_t)rt_pitch;
            for (uint32_t x = 0u; x < rt_w; x++)
                nvmtl_g1_probe_sw_pack_rt(rt->format, bundle->pass.color[0].clear_color, row + (size_t)x * 4u);
        }
    }

    for (uint32_t i = 0u; i < bundle->pass.draw_count; i++) {
        const nvmtl_g1_draw_desc *d = &bundle->draws[i];
        const nvmtl_g1_exec_draw_aux *a = &bundle->draw_aux[i];
        uint32_t sc_x0 = d->has_scissor ? d->scissor.x : 0u;
        uint32_t sc_y0 = d->has_scissor ? d->scissor.y : 0u;
        uint32_t sc_x1 = d->has_scissor ? (d->scissor.x + d->scissor.width) : rt_w;
        uint32_t sc_y1 = d->has_scissor ? (d->scissor.y + d->scissor.height) : rt_h;
        if (sc_x0 > rt_w) sc_x0 = rt_w;
        if (sc_y0 > rt_h) sc_y0 = rt_h;
        if (sc_x1 > rt_w) sc_x1 = rt_w;
        if (sc_y1 > rt_h) sc_y1 = rt_h;

        const float x0 = a->dst_rect[0], y0 = a->dst_rect[1];
        const float x1 = a->dst_rect[2], y1 = a->dst_rect[3];
        const float dx = x1 - x0;
        const float dy = y1 - y0;
        if (dx <= 0.0f || dy <= 0.0f) return 0;
        const float u0 = a->uv_rect[0], v0 = a->uv_rect[1];
        const float du = a->uv_rect[2] - u0;
        const float dv = a->uv_rect[3] - v0;

        for (uint32_t y = sc_y0; y < sc_y1; y++) {
            const float py = (float)y + 0.5f;
            if (py < y0 || py >= y1) continue;
            uint8_t *row = rt_buf + (size_t)y * (size_t)rt_pitch;
            const float tv = v0 + ((py - y0) / dy) * dv;

            for (uint32_t x = sc_x0; x < sc_x1; x++) {
                const float px_c = (float)x + 0.5f;
                if (px_c < x0 || px_c >= x1) continue;

                float src_rgba[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                if (d->pipeline.archetype == NVMTL_G1_SHADER_SOLID_FILL) {
                    memcpy(src_rgba, a->color_rgba, sizeof src_rgba);
                } else if (d->pipeline.archetype == NVMTL_G1_SHADER_TEXTURED_QUAD) {
                    const int slot = bundle->draw_tex_slot[i];
                    if (slot < 0 || (uint32_t)slot >= tex_slot_count || !tex_slots[slot].pixels)
                        return 0;
                    const float tu = u0 + ((px_c - x0) / dx) * du;
                    float texel[4];
                    nvmtl_g1_probe_sw_sample_tex(&tex_slots[slot],
                                                 d->n_frag_samplers > 0u ? &d->frag_samplers[0] : NULL,
                                                 tu, tv, texel);
                    for (int ch = 0; ch < 4; ch++)
                        src_rgba[ch] = texel[ch] * a->color_rgba[ch];
                } else if (d->pipeline.archetype == NVMTL_G1_SHADER_ROUNDED_RECT_CLIP) {
                    if (!nvmtl_g1_probe_sw_eval_rounded_rect(&bundle->ps_rrect_ubo[i], px_c, py, src_rgba))
                        continue; /* Discarded pixel leaves RT untouched */
                } else {
                    return 0;
                }

                uint8_t *dst_px = row + (size_t)x * 4u;
                float dst_rgba[4];
                nvmtl_g1_probe_sw_unpack_rt(rt->format, dst_px, dst_rgba);

                float out_rgba[4];
                nvmtl_g1_probe_sw_blend(d->pipeline.blend, d->blend_color, src_rgba, dst_rgba, out_rgba);
                nvmtl_g1_probe_sw_pack_rt(rt->format, out_rgba, dst_px);
            }
        }
    }

    return 1;
}

/* ---- Pixel & Row-Padding OOB Comparison Report ------------------------------------------------------------------- */

typedef struct {
    uint64_t total_pixels;
    uint64_t exact_matches;
    uint64_t within_tol_matches;
    uint64_t mismatches;
    uint32_t max_channel_delta;
    int      has_mismatch;
    uint32_t first_bad_x;
    uint32_t first_bad_y;
    uint32_t first_bad_got;
    uint32_t first_bad_want;

    uint64_t pad_bytes_checked;
    uint64_t pad_corruptions;
    int      has_pad_corruption;
    uint32_t first_pad_y;
    uint32_t first_pad_off;
    uint8_t  first_pad_got;
    uint8_t  first_pad_want;
} nvmtl_g1_probe_compare_report;

static inline int nvmtl_g1_probe_compare_surfaces(const uint8_t *got_buf, const uint8_t *want_buf,
                                                  uint32_t width, uint32_t height, uint32_t pitch_bytes,
                                                  nvmtl_g1_pixel_format fmt, uint32_t tol_lsb,
                                                  int check_padding, uint8_t pad_byte,
                                                  nvmtl_g1_probe_compare_report *out)
{
    nvmtl_g1_probe_compare_report rep;
    memset(&rep, 0, sizeof rep);
    if (!got_buf || !want_buf || width == 0u || height == 0u || pitch_bytes < width * 4u) {
        if (out) *out = rep;
        return 0;
    }

    const uint32_t row_bytes = width * 4u;
    const uint32_t pad_bytes = pitch_bytes - row_bytes;

    for (uint32_t y = 0u; y < height; y++) {
        const uint8_t *grow = got_buf  + (size_t)y * (size_t)pitch_bytes;
        const uint8_t *wrow = want_buf + (size_t)y * (size_t)pitch_bytes;
        const uint32_t *gpx = (const uint32_t *)grow;
        const uint32_t *wpx = (const uint32_t *)wrow;

        for (uint32_t x = 0u; x < width; x++) {
            const uint32_t g = gpx[x];
            const uint32_t w = wpx[x];
            rep.total_pixels++;
            if (g == w) {
                rep.exact_matches++;
                rep.within_tol_matches++;
            } else {
                uint8_t gr[4], wr[4];
                nvmtl_g1_probe_unpack_px(fmt, g, gr);
                nvmtl_g1_probe_unpack_px(fmt, w, wr);
                uint32_t max_d = 0u;
                for (int c = 0; c < 4; c++) {
                    const uint32_t d = (gr[c] >= wr[c]) ? (uint32_t)(gr[c] - wr[c]) : (uint32_t)(wr[c] - gr[c]);
                    if (d > max_d) max_d = d;
                }
                if (max_d > rep.max_channel_delta) rep.max_channel_delta = max_d;
                if (max_d <= tol_lsb) {
                    rep.within_tol_matches++;
                } else {
                    rep.mismatches++;
                    if (!rep.has_mismatch) {
                        rep.has_mismatch = 1;
                        rep.first_bad_x = x;
                        rep.first_bad_y = y;
                        rep.first_bad_got = g;
                        rep.first_bad_want = w;
                    }
                }
            }
        }

        if (check_padding && pad_bytes > 0u) {
            const uint8_t *pad = grow + row_bytes;
            for (uint32_t p = 0u; p < pad_bytes; p++) {
                rep.pad_bytes_checked++;
                if (pad[p] != pad_byte) {
                    rep.pad_corruptions++;
                    if (!rep.has_pad_corruption) {
                        rep.has_pad_corruption = 1;
                        rep.first_pad_y = y;
                        rep.first_pad_off = row_bytes + p;
                        rep.first_pad_got = pad[p];
                        rep.first_pad_want = pad_byte;
                    }
                }
            }
        }
    }

    if (out) *out = rep;
    return (rep.mismatches == 0u && rep.pad_corruptions == 0u) ? 1 : 0;
}

/* Pure-C CLI parser shared between main() and unit tests. */
#define G1_PROBE_EXIT_OK              0
#define G1_PROBE_EXIT_ENCODE          1
#define G1_PROBE_EXIT_ARGS            2
#define G1_PROBE_EXIT_LIVE_NO_ACK     3
#define G1_PROBE_EXIT_PREFLIGHT_BUILD 4
#define G1_PROBE_EXIT_TRANSPORT_BO    5
#define G1_PROBE_EXIT_SUBMIT_WAIT     7
#define G1_PROBE_EXIT_READBACK        8
#define G1_PROBE_EXIT_HEALTH_DRIFT    9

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
    nvmtl_g1_scene_id single_id;
} nvmtl_g1_probe_cli_opts;

static inline int nvmtl_g1_probe_parse_cli(int argc, char **argv, nvmtl_g1_probe_cli_opts *out,
                                           const char **bad_arg_out)
{
    memset(out, 0, sizeof *out);
    out->suite_mode = 1;
    out->check_padding = 1;
    out->tol_override = -1;
    out->timeout_ms = 2000u;
    out->single_id = NVMTL_G1_SCENE_DESKTOP_BG_WINDOW;
    if (bad_arg_out) *bad_arg_out = NULL;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            out->show_help = 1;
            return G1_PROBE_EXIT_OK;
        } else if (strcmp(a, "--dry-run") == 0) {
            out->live_flag = 0;
        } else if (strcmp(a, "--verbose") == 0 || strcmp(a, "-v") == 0) {
            out->verbose = 1;
        } else if (strcmp(a, "--suite") == 0) {
            out->suite_mode = 1;
            out->explicit_scene = 0;
        } else if ((strcmp(a, "--scene") == 0 || strcmp(a, "--case") == 0) && i + 1 < argc) {
            const char *s = argv[++i];
            if (strcmp(s, "desktop") == 0 || strcmp(s, "ws-desktop-bg-window") == 0)
                out->single_id = NVMTL_G1_SCENE_DESKTOP_BG_WINDOW;
            else if (strcmp(s, "stack") == 0 || strcmp(s, "ws-three-layer-stack") == 0)
                out->single_id = NVMTL_G1_SCENE_THREE_LAYER_STACK;
            else if (strcmp(s, "rounded") == 0 || strcmp(s, "ws-rounded-window-clip") == 0)
                out->single_id = NVMTL_G1_SCENE_ROUNDED_WINDOW_CLIP;
            else if (strcmp(s, "fallback") == 0 || strcmp(s, "ws-fallback-rejection") == 0)
                out->single_id = NVMTL_G1_SCENE_FALLBACK_REJECTION;
            else {
                if (bad_arg_out) *bad_arg_out = s;
                return G1_PROBE_EXIT_ARGS;
            }
            out->explicit_scene = 1;
            out->suite_mode = 0;
        } else if (strcmp(a, "--tol") == 0 && i + 1 < argc) {
            long t = strtol(argv[++i], NULL, 10);
            if (t < 0 || t > 255) {
                if (bad_arg_out) *bad_arg_out = argv[i];
                return G1_PROBE_EXIT_ARGS;
            }
            out->tol_override = (int)t;
        } else if (strcmp(a, "--no-pad-check") == 0) {
            out->check_padding = 0;
        } else if (strcmp(a, "--timeout-ms") == 0 && i + 1 < argc) {
            unsigned long ms = strtoul(argv[++i], NULL, 10);
            if (ms == 0ul || ms > 10000ul) {
                if (bad_arg_out) *bad_arg_out = argv[i];
                return G1_PROBE_EXIT_ARGS;
            }
            out->timeout_ms = (uint32_t)ms;
        } else if (strcmp(a, "--live") == 0) {
            out->live_flag = 1;
        } else if (strcmp(a, "--i-understand-live-gpu") == 0) {
            out->live_ack = 1;
        } else {
            if (bad_arg_out) *bad_arg_out = a;
            return G1_PROBE_EXIT_ARGS;
        }
    }

    if (out->live_flag && !out->live_ack)
        return G1_PROBE_EXIT_LIVE_NO_ACK;
    return G1_PROBE_EXIT_OK;
}

/* ================================================================================================================== *
 * Standalone Probe Binary (omitted when included with NVMTL_G1_PROBE_TEST_HELPERS_ONLY for offline ASan+UBSan tests) *
 * ================================================================================================================== */
#ifndef NVMTL_G1_PROBE_TEST_HELPERS_ONLY

#include "nvmtl_pm4_phxn_c.h"

#include <sys/sysctl.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define PROBE_EXPECTED_KEXT_BUILD  36u
#define PROBE_ISA_BO_BYTES         8192ull
#define PROBE_UBO_BO_BYTES         4096ull
#define PROBE_SET0_BO_BYTES        4096ull
#define PROBE_FENCE_BO_BYTES       4096ull
#define PROBE_SCRATCH_BO_BYTES     (1024ull * 1024ull) /* 1 MiB >= 384 waves * 2304 B (884,736 B) */
#define PROBE_IB_BO_BYTES          16384ull
#define PROBE_QUAD_VS_OFFSET       0x0000u
#define PROBE_SOLID_PS_OFFSET      0x0400u
#define PROBE_TEX_PS_OFFSET        0x0800u
#define PROBE_RRECT_PS_OFFSET      0x0C00u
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
        fprintf(stderr, "native_render_g1_probe: %s: failed to read health counters\n", when);
        return 1;
    }
    int moved = 0;
    if (now->ws_pid != base->ws_pid) {
        fprintf(stderr, "native_render_g1_probe: %s: WindowServer PID changed %d -> %d\n",
                when, (int)base->ws_pid, (int)now->ws_pid);
        moved = 1;
    }
    for (int i = 0; i < PROBE_FAULT_COUNT; i++) {
        if (now->fault[i] != base->fault[i]) {
            fprintf(stderr, "native_render_g1_probe: %s: fault %s moved %llu -> %llu\n",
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

static int run_dry_run_scene(const nvmtl_g1_scene_spec *spec, int check_padding, int verbose)
{
    /* Place scene 0's SPI_ATTRIBUTE_RING at exact va_high_first (0xFFFF800000000000) so the
     * VA[47:16] encoding (0x80000000) is always explicitly exercised offline. */
    nvmtl_g1_scene_vas vas;
    memset(&vas, 0, sizeof vas);
    vas.rt_va           = 0x0000000100100000ull;
    vas.tex_va[0]       = 0x0000000100200000ull;
    vas.tex_va[1]       = 0x0000000100300000ull;
    vas.attr_ring_bytes = NVMTL_G1_ATTR_RING_DEFAULT_BYTES; /* 768 KiB */
    vas.attr_ring_va    = 0xFFFF800000000000ull + (uint64_t)spec->id * (uint64_t)vas.attr_ring_bytes;
    vas.scratch_bytes   = (uint32_t)PROBE_SCRATCH_BO_BYTES; /* 1 MiB for Phase 9 SCRATCH_EN=1 shaders */
    vas.scratch_va      = 0x0000000100400000ull;
    vas.quad_vs_va      = 0x0000000100010000ull + PROBE_QUAD_VS_OFFSET;
    vas.solid_ps_va     = 0x0000000100010000ull + PROBE_SOLID_PS_OFFSET;
    vas.tex_ps_va       = 0x0000000100010000ull + PROBE_TEX_PS_OFFSET;
    vas.rrect_ps_va     = 0x0000000100010000ull + PROBE_RRECT_PS_OFFSET;
    vas.ubo_va          = 0x0000000100020000ull;
    vas.set0_va         = 0xFFFF800000400000ull;
    vas.fence_va        = 0x0000000100030000ull;
    vas.fence_seq       = 0x0000015200000001ull + (uint64_t)spec->id;

    uint8_t set0_scratch[PROBE_SET0_BO_BYTES];
    memset(set0_scratch, 0, sizeof set0_scratch);

    nvmtl_g1_scene_bundle bundle;
    nvmtl_g1_probe_build_scene(spec, &vas, set0_scratch, sizeof set0_scratch, &bundle);

    uint32_t ib_words[2048];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, ib_words, sizeof(ib_words) / sizeof(ib_words[0]));

    nvmtl_g1_exec_result eres;
    nvmtl_g1_exec_status st = nvmtl_g1_exec_encode_pass(&ib, &bundle.input, &eres);

    if (spec->expect_fallback) {
        if (st != NVMTL_G1_EXEC_ERR_FALLBACK || ib.ndw != 0u || eres.ib_dwords_written != 0u) {
            fprintf(stderr, "  DRY-RUN [%-22s] FAIL expected fail-closed fallback (got st=%s ib=%zu)\n",
                    spec->name, nvmtl_g1_exec_status_name(st), ib.ndw);
            return G1_PROBE_EXIT_ENCODE;
        }
        if ((eres.verdict.fallback_mask & spec->expected_fb_bits) != spec->expected_fb_bits) {
            fprintf(stderr, "  DRY-RUN [%-22s] FAIL fallback mask 0x%llX missing expected 0x%llX\n",
                    spec->name, (unsigned long long)eres.verdict.fallback_mask,
                    (unsigned long long)spec->expected_fb_bits);
            return G1_PROBE_EXIT_ENCODE;
        }
        char mask_str[256];
        nvmtl_g1_format_fallback_mask(eres.verdict.fallback_mask, mask_str, sizeof mask_str);
        printf("  DRY-RUN [%-22s] PASS fail-closed refused ib=0dw mask=0x%llX (%s)\n",
               spec->name, (unsigned long long)eres.verdict.fallback_mask, mask_str);
        return G1_PROBE_EXIT_OK;
    }

    if (st != NVMTL_G1_EXEC_OK) {
        char mask_str[256];
        nvmtl_g1_format_fallback_mask(eres.verdict.fallback_mask, mask_str, sizeof mask_str);
        fprintf(stderr, "  DRY-RUN [%-22s] FAIL encode: %s (fb=0x%llX %s)\n",
                spec->name, nvmtl_g1_exec_status_name(st),
                (unsigned long long)eres.verdict.fallback_mask, mask_str);
        return G1_PROBE_EXIT_ENCODE;
    }

    nvmtl_g1_exec_validate_info vinfo;
    st = nvmtl_g1_exec_validate_ib(ib.buf, ib.ndw, 1, 1, &vinfo);
    if (st != NVMTL_G1_EXEC_OK) {
        fprintf(stderr, "  DRY-RUN [%-22s] FAIL validate IB at dw=%u: %s\n",
                spec->name, vinfo.first_bad_dw, vinfo.error_reason ? vinfo.error_reason : "unknown");
        return G1_PROBE_EXIT_ENCODE;
    }
    const uint32_t expected_ring_base = NVMTL_G1_ATTR_RING_BASE_ENCODE(vas.attr_ring_va);
    if (vinfo.attr_ring_base_val != expected_ring_base) {
        fprintf(stderr, "  DRY-RUN [%-22s] FAIL SPI_ATTRIBUTE_RING_BASE=0x%08X expected 0x%08X\n",
                spec->name, vinfo.attr_ring_base_val, expected_ring_base);
        return G1_PROBE_EXIT_ENCODE;
    }

    /* Allocate CPU RT & source textures and run the deterministic software golden compositor. */
    const uint32_t rt_pitch = bundle.pass.color[0].surface.row_pitch_bytes;
    const size_t rt_bytes = (size_t)rt_pitch * (size_t)spec->rt_height;
    uint8_t *rt_buf = (uint8_t *)malloc(rt_bytes);
    uint8_t *tex_bufs[NVMTL_G1_PROBE_MAX_SCENE_TEXTURES] = { NULL, NULL };
    nvmtl_g1_probe_sw_tex sw_tex[NVMTL_G1_PROBE_MAX_SCENE_TEXTURES];
    memset(sw_tex, 0, sizeof sw_tex);

    int rc = G1_PROBE_EXIT_ENCODE;
    if (!rt_buf) goto done;

    nvmtl_g1_probe_prefill_surface(rt_buf, spec->rt_width, spec->rt_height, rt_pitch,
                                   NVMTL_G1_PROBE_CLEAR_SENTINEL_U32, NVMTL_G1_PROBE_PAD_SENTINEL_BYTE);

    for (uint32_t t = 0u; t < spec->tex_count; t++) {
        const uint32_t tp = nvmtl_g1_probe_align_up_u32(spec->tex_w[t] * 4u, NVMTL_G1_SURF_PITCH_ALIGN);
        const size_t tb = (size_t)tp * (size_t)spec->tex_h[t];
        tex_bufs[t] = (uint8_t *)malloc(tb);
        if (!tex_bufs[t]) goto done;
        nvmtl_g1_probe_fill_tex_pattern(tex_bufs[t], spec->tex_w[t], spec->tex_h[t], tp,
                                        spec->tex_fmt[t], spec->tex_pat[t]);
        sw_tex[t].pixels = tex_bufs[t];
        sw_tex[t].width = spec->tex_w[t];
        sw_tex[t].height = spec->tex_h[t];
        sw_tex[t].row_pitch_bytes = tp;
        sw_tex[t].format = spec->tex_fmt[t];
    }

    if (!nvmtl_g1_probe_sw_render_scene(&bundle, sw_tex, spec->tex_count, rt_buf, rt_bytes)) {
        fprintf(stderr, "  DRY-RUN [%-22s] FAIL software golden compositor\n", spec->name);
        goto done;
    }

    nvmtl_g1_probe_compare_report rep;
    const int sw_ok = nvmtl_g1_probe_compare_surfaces(
        rt_buf, rt_buf, spec->rt_width, spec->rt_height, rt_pitch, spec->rt_fmt, 0u,
        check_padding, NVMTL_G1_PROBE_PAD_SENTINEL_BYTE, &rep);

    const uint32_t sample_corner = ((const uint32_t *)rt_buf)[0];
    const uint32_t sample_center =
        ((const uint32_t *)(rt_buf + (size_t)(spec->rt_height / 2u) * (size_t)rt_pitch))[spec->rt_width / 2u];

    printf("  DRY-RUN [%-22s] PASS tier=%s ib=%zudw pkts=%u draws=%u ps_fl=%u attr_base=0x%08X "
           "vrs=%d tmpring=0x%08X fence=%d w32=%d sw_corner=0x%08X sw_center=0x%08X pad=%lluB(corrupt=%llu)\n",
           spec->name, nvmtl_g1_tier_name(eres.verdict.required_tier), ib.ndw,
           vinfo.base.packet_count, eres.draws_emitted, vinfo.inter_draw_ps_flush_count,
           vinfo.attr_ring_base_val,
           vinfo.saw_vrs_override_1x1 && vinfo.saw_ge_vrs_rate_1x1,
           vinfo.tmpring_size_val,
           vinfo.saw_fence_write,
           vinfo.saw_vs_wave32 && vinfo.saw_ps_wave32,
           sample_corner, sample_center,
           (unsigned long long)rep.pad_bytes_checked, (unsigned long long)rep.pad_corruptions);

    if (verbose) {
        printf("    barriers=%u set0=%uB scissor_writes=%u blend_writes=%u ps_ic_writes=%u\n",
               eres.barriers.count, eres.set0_bytes_written,
               vinfo.scissor_writes, vinfo.blend_writes, vinfo.ps_input_cntl_writes);
    }

    rc = sw_ok ? G1_PROBE_EXIT_OK : G1_PROBE_EXIT_READBACK;

done:
    free(rt_buf);
    for (uint32_t t = 0u; t < NVMTL_G1_PROBE_MAX_SCENE_TEXTURES; t++)
        free(tex_bufs[t]);
    return rc;
}

static int run_single_live_scene(nvmtl_phxn_c *conn, uint32_t ctx_id,
                                 const probe_health_snapshot *base_health,
                                 const nvmtl_g1_scene_spec *spec,
                                 uint32_t timeout_ms, int tol_override,
                                 int check_padding, int verbose)
{
    /* Fallback rejection scene never submits to hardware — confirm zero-dword fail-closed refusal. */
    if (spec->expect_fallback) {
        return run_dry_run_scene(spec, check_padding, verbose);
    }

    int rc = G1_PROBE_EXIT_TRANSPORT_BO;
    uint32_t isa_h = 0u, rt_h = 0u, attr_h = 0u, scratch_h = 0u, ubo_h = 0u, set0_h = 0u, fence_h = 0u, ib_h = 0u;
    uint32_t tex_h[NVMTL_G1_PROBE_MAX_SCENE_TEXTURES] = { 0u, 0u };
    uint64_t isa_va = 0ull, rt_va = 0ull, attr_va = 0ull, scratch_va = 0ull, ubo_va = 0ull, set0_va = 0ull, fence_va = 0ull, ib_va = 0ull;
    uint64_t tex_va[NVMTL_G1_PROBE_MAX_SCENE_TEXTURES] = { 0ull, 0ull };
    uint64_t dummy_sz = 0ull;
    uint8_t *sw_ref_buf = NULL;

    const uint32_t rt_pitch = nvmtl_g1_probe_align_up_u32(spec->rt_width * 4u, NVMTL_G1_SURF_PITCH_ALIGN);
    const uint64_t rt_bytes = (uint64_t)rt_pitch * (uint64_t)spec->rt_height;
    const uint64_t rt_alloc = nvmtl_g1_probe_align_up_u64(rt_bytes, 4096ull);
    const uint32_t attr_bytes = NVMTL_G1_ATTR_RING_DEFAULT_BYTES;

    /* 1. Allocate VMID B BOs (high-window attribute ring + Set-0 table; low-window ISA, RT, scratch, UBO, fence, IB, textures). */
    if (!nvmtl_phxn_c_bo_alloc(conn, PROBE_ISA_BO_BYTES, 4096u, PROBE_GTT_DOMAIN, 0, &isa_h, &isa_va, &dummy_sz) ||
        !nvmtl_phxn_c_bo_alloc(conn, rt_alloc, 4096u, PROBE_GTT_DOMAIN, 0, &rt_h, &rt_va, &dummy_sz) ||
        !nvmtl_phxn_c_bo_alloc(conn, attr_bytes, NVMTL_G1_ATTR_RING_ALIGN, PROBE_GTT_DOMAIN, 1, &attr_h, &attr_va, &dummy_sz) ||
        !nvmtl_phxn_c_bo_alloc(conn, PROBE_SCRATCH_BO_BYTES, 4096u, PROBE_GTT_DOMAIN, 0, &scratch_h, &scratch_va, &dummy_sz) ||
        !nvmtl_phxn_c_bo_alloc(conn, PROBE_UBO_BO_BYTES, 4096u, PROBE_GTT_DOMAIN, 0, &ubo_h, &ubo_va, &dummy_sz) ||
        !nvmtl_phxn_c_bo_alloc(conn, PROBE_SET0_BO_BYTES, 4096u, PROBE_GTT_DOMAIN, 1, &set0_h, &set0_va, &dummy_sz) ||
        !nvmtl_phxn_c_bo_alloc(conn, PROBE_FENCE_BO_BYTES, 4096u, PROBE_GTT_DOMAIN, 0, &fence_h, &fence_va, &dummy_sz) ||
        !nvmtl_phxn_c_bo_alloc(conn, PROBE_IB_BO_BYTES, 4096u, PROBE_GTT_DOMAIN, 0, &ib_h, &ib_va, &dummy_sz)) {
        fprintf(stderr, "LIVE [%s] FAIL core BO allocation\n", spec->name);
        goto cleanup;
    }

    for (uint32_t t = 0u; t < spec->tex_count; t++) {
        const uint32_t tp = nvmtl_g1_probe_align_up_u32(spec->tex_w[t] * 4u, NVMTL_G1_SURF_PITCH_ALIGN);
        const uint64_t ta = nvmtl_g1_probe_align_up_u64((uint64_t)tp * (uint64_t)spec->tex_h[t], 4096ull);
        if (!nvmtl_phxn_c_bo_alloc(conn, ta, 4096u, PROBE_GTT_DOMAIN, 0, &tex_h[t], &tex_va[t], &dummy_sz)) {
            fprintf(stderr, "LIVE [%s] FAIL texture %u BO allocation\n", spec->name, t);
            goto cleanup;
        }
    }

    uint8_t *isa_cpu     = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, isa_h);
    uint8_t *rt_cpu      = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, rt_h);
    uint8_t *attr_cpu    = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, attr_h);
    uint8_t *scratch_cpu = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, scratch_h);
    uint8_t *ubo_cpu     = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, ubo_h);
    uint8_t *set0_cpu    = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, set0_h);
    uint64_t *fence_cpu  = (uint64_t *)nvmtl_phxn_c_bo_cpu_map(conn, fence_h);
    uint8_t *ib_cpu      = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, ib_h);
    if (!isa_cpu || !rt_cpu || !attr_cpu || !scratch_cpu || !ubo_cpu || !set0_cpu || !fence_cpu || !ib_cpu) {
        fprintf(stderr, "LIVE [%s] FAIL missing CPU mapping\n", spec->name);
        goto cleanup;
    }

    /* 2. Upload Stage 3 Phase 9 GFX11 Wave32 ISA blobs. */
    memset(isa_cpu, 0, (size_t)PROBE_ISA_BO_BYTES);
    memcpy(isa_cpu + PROBE_QUAD_VS_OFFSET,  k_g1_phase9_quad_vs_isa,        sizeof k_g1_phase9_quad_vs_isa);
    memcpy(isa_cpu + PROBE_SOLID_PS_OFFSET, k_g1_phase9_solid_ps_isa,       sizeof k_g1_phase9_solid_ps_isa);
    memcpy(isa_cpu + PROBE_TEX_PS_OFFSET,   k_g1_phase9_textured_ps_isa,    sizeof k_g1_phase9_textured_ps_isa);
    memcpy(isa_cpu + PROBE_RRECT_PS_OFFSET, k_g1_phase9_rounded_rect_ps_isa, sizeof k_g1_phase9_rounded_rect_ps_isa);
    memset(attr_cpu, 0, (size_t)attr_bytes);
    memset(scratch_cpu, 0, (size_t)PROBE_SCRATCH_BO_BYTES);
    memset(ubo_cpu, 0, (size_t)PROBE_UBO_BO_BYTES);
    memset(set0_cpu, 0, (size_t)PROBE_SET0_BO_BYTES);
    memset(fence_cpu, 0, (size_t)PROBE_FENCE_BO_BYTES);

    /* 3. Pre-fill Color Target BO + Source Texture BOs + software reference RT. */
    memset(rt_cpu, 0, (size_t)rt_alloc);
    nvmtl_g1_probe_prefill_surface(rt_cpu, spec->rt_width, spec->rt_height, rt_pitch,
                                   NVMTL_G1_PROBE_CLEAR_SENTINEL_U32, NVMTL_G1_PROBE_PAD_SENTINEL_BYTE);

    nvmtl_g1_probe_sw_tex sw_tex[NVMTL_G1_PROBE_MAX_SCENE_TEXTURES];
    memset(sw_tex, 0, sizeof sw_tex);
    for (uint32_t t = 0u; t < spec->tex_count; t++) {
        uint8_t *tcpu = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(conn, tex_h[t]);
        if (!tcpu) goto cleanup;
        const uint32_t tp = nvmtl_g1_probe_align_up_u32(spec->tex_w[t] * 4u, NVMTL_G1_SURF_PITCH_ALIGN);
        const uint64_t ta = nvmtl_g1_probe_align_up_u64((uint64_t)tp * (uint64_t)spec->tex_h[t], 4096ull);
        memset(tcpu, 0, (size_t)ta);
        nvmtl_g1_probe_fill_tex_pattern(tcpu, spec->tex_w[t], spec->tex_h[t], tp,
                                        spec->tex_fmt[t], spec->tex_pat[t]);
        sw_tex[t].pixels = tcpu;
        sw_tex[t].width = spec->tex_w[t];
        sw_tex[t].height = spec->tex_h[t];
        sw_tex[t].row_pitch_bytes = tp;
        sw_tex[t].format = spec->tex_fmt[t];
    }

    sw_ref_buf = (uint8_t *)malloc((size_t)rt_bytes);
    if (!sw_ref_buf) {
        rc = G1_PROBE_EXIT_ENCODE;
        goto cleanup;
    }
    memcpy(sw_ref_buf, rt_cpu, (size_t)rt_bytes);

    /* 4. Build scene bundle, populate UBO/Set-0 BOs, encode & strictly validate PM4 IB BEFORE submit. */
    const uint64_t expected_fence_seq = 0x0000015200001001ull + (uint64_t)spec->id;
    nvmtl_g1_scene_vas vas;
    memset(&vas, 0, sizeof vas);
    vas.rt_va           = rt_va;
    vas.tex_va[0]       = tex_va[0];
    vas.tex_va[1]       = tex_va[1];
    vas.attr_ring_va    = attr_va;
    vas.attr_ring_bytes = attr_bytes;
    vas.scratch_va      = scratch_va;
    vas.scratch_bytes   = (uint32_t)PROBE_SCRATCH_BO_BYTES;
    vas.quad_vs_va      = isa_va + PROBE_QUAD_VS_OFFSET;
    vas.solid_ps_va     = isa_va + PROBE_SOLID_PS_OFFSET;
    vas.tex_ps_va       = isa_va + PROBE_TEX_PS_OFFSET;
    vas.rrect_ps_va     = isa_va + PROBE_RRECT_PS_OFFSET;
    vas.ubo_va          = ubo_va;
    vas.set0_va         = set0_va;
    vas.fence_va        = fence_va;
    vas.fence_seq       = expected_fence_seq;

    nvmtl_g1_scene_bundle bundle;
    nvmtl_g1_probe_build_scene(spec, &vas, set0_cpu, PROBE_SET0_BO_BYTES, &bundle);

    /* Upload per-draw VS + PS uniforms into UBO BO (stride 128B: VS at +0, PS at +64). */
    for (uint32_t i = 0u; i < bundle.pass.draw_count; i++) {
        memcpy(ubo_cpu + (size_t)i * 128u + 0u, &bundle.vs_ubo[i], sizeof(bundle.vs_ubo[i]));
        if (bundle.draws[i].pipeline.archetype == NVMTL_G1_SHADER_ROUNDED_RECT_CLIP) {
            memcpy(ubo_cpu + (size_t)i * 128u + 64u, &bundle.ps_rrect_ubo[i], sizeof(bundle.ps_rrect_ubo[i]));
        } else {
            memcpy(ubo_cpu + (size_t)i * 128u + 64u, bundle.ps_color_ubo[i], sizeof(bundle.ps_color_ubo[i]));
        }
    }

    uint32_t ib_words[2048];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, ib_words, sizeof(ib_words) / sizeof(ib_words[0]));

    nvmtl_g1_exec_result eres;
    nvmtl_g1_exec_status st = nvmtl_g1_exec_encode_pass(&ib, &bundle.input, &eres);
    if (st != NVMTL_G1_EXEC_OK) {
        fprintf(stderr, "LIVE [%s] FAIL encode IB: %s\n", spec->name, nvmtl_g1_exec_status_name(st));
        rc = G1_PROBE_EXIT_ENCODE;
        goto cleanup;
    }

    nvmtl_g1_exec_validate_info vinfo;
    st = nvmtl_g1_exec_validate_ib(ib.buf, ib.ndw, 1, 1, &vinfo);
    if (st != NVMTL_G1_EXEC_OK) {
        fprintf(stderr, "LIVE [%s] FAIL validate IB at dw=%u: %s (refusing submit)\n",
                spec->name, vinfo.first_bad_dw, vinfo.error_reason ? vinfo.error_reason : "unknown");
        rc = G1_PROBE_EXIT_ENCODE;
        goto cleanup;
    }
    if (ib.ndw * 4u > PROBE_IB_BO_BYTES) {
        fprintf(stderr, "LIVE [%s] FAIL IB exceeds IB BO\n", spec->name);
        rc = G1_PROBE_EXIT_ENCODE;
        goto cleanup;
    }

    if (!nvmtl_g1_probe_sw_render_scene(&bundle, sw_tex, spec->tex_count, sw_ref_buf, (size_t)rt_bytes)) {
        fprintf(stderr, "LIVE [%s] FAIL software golden render\n", spec->name);
        rc = G1_PROBE_EXIT_ENCODE;
        goto cleanup;
    }

    memset(ib_cpu, 0, (size_t)PROBE_IB_BO_BYTES);
    memcpy(ib_cpu, ib.buf, ib.ndw * 4u);
    __sync_synchronize();

    /* 5. Submit on IP_GFX (selector 7) and wait via selector 8. */
    const uint64_t t0_ns = mono_time_ns();
    uint64_t seqno = 0ull;
    if (!nvmtl_phxn_c_submit(conn, ctx_id, ib_va, (uint32_t)ib.ndw, NVMTL_PM4_IP_GFX, &seqno)) {
        fprintf(stderr, "LIVE [%s] FAIL PHXN_SEL_SUBMIT(IP_GFX)\n", spec->name);
        rc = G1_PROBE_EXIT_SUBMIT_WAIT;
        goto cleanup;
    }
    int retired = 0;
    if (!nvmtl_phxn_c_wait_seq(conn, seqno, (uint64_t)timeout_ms * 1000000ull, &retired) || !retired) {
        fprintf(stderr, "LIVE [%s] FAIL PHXN_SEL_WAITSEQ timeout (%u ms, seq=%llu)\n",
                spec->name, timeout_ms, (unsigned long long)seqno);
        rc = G1_PROBE_EXIT_SUBMIT_WAIT;
        goto cleanup;
    }
    const double elapsed_ms = (double)(mono_time_ns() - t0_ns) / 1e6;

    /* 6. Post-submit health snapshot (WindowServer PID + all 7 Phx/PhxAMDFB/VCN fault sysctls). */
    const probe_health_snapshot post = take_health_snapshot();
    if (health_drifted(base_health, &post, "post-submit")) {
        rc = G1_PROBE_EXIT_HEALTH_DRIFT;
        goto cleanup;
    }

    /* 7. Readback verification: 64-bit fence + pixel-exact/tolerance comparison + row-padding 0xA5 OOB check. */
    __sync_synchronize();
    const uint64_t got_fence = *fence_cpu;
    const int fence_ok = (got_fence == expected_fence_seq);

    const uint32_t tol = (tol_override >= 0) ? (uint32_t)tol_override : spec->default_tol_lsb;
    nvmtl_g1_probe_compare_report rep;
    const int pix_ok = nvmtl_g1_probe_compare_surfaces(
        rt_cpu, sw_ref_buf, spec->rt_width, spec->rt_height, rt_pitch, spec->rt_fmt, tol,
        check_padding, NVMTL_G1_PROBE_PAD_SENTINEL_BYTE, &rep);
    const int ok = fence_ok && pix_ok;

    printf("LIVE [%-22s] %s %ux%u pitch=%uB draws=%u seq=%llu gpu=%.3fms fence=%s "
           "pixels=%llu exact=%llu within_tol=%llu(tol=%u) max_delta=%u",
           spec->name, ok ? "PASS" : "FAIL", spec->rt_width, spec->rt_height, rt_pitch,
           eres.draws_emitted, (unsigned long long)seqno, elapsed_ms,
           fence_ok ? "OK" : "MISMATCH",
           (unsigned long long)rep.total_pixels, (unsigned long long)rep.exact_matches,
           (unsigned long long)rep.within_tol_matches, tol, rep.max_channel_delta);
    if (check_padding && rep.pad_bytes_checked > 0u) {
        printf(" pad=%lluB(corrupt=%llu)",
               (unsigned long long)rep.pad_bytes_checked, (unsigned long long)rep.pad_corruptions);
    }
    if (rep.has_mismatch) {
        printf(" first_bad=(%u,%u got=0x%08X want=0x%08X)",
               rep.first_bad_x, rep.first_bad_y, rep.first_bad_got, rep.first_bad_want);
    }
    if (verbose) {
        printf(" attr_va=0x%016llX fence_got=0x%016llX",
               (unsigned long long)attr_va, (unsigned long long)got_fence);
    }
    printf("\n");

    rc = ok ? G1_PROBE_EXIT_OK : G1_PROBE_EXIT_READBACK;

cleanup:
    free(sw_ref_buf);
    if (ib_h    && !nvmtl_phxn_c_bo_free(conn, ib_h)    && rc == G1_PROBE_EXIT_OK) rc = G1_PROBE_EXIT_TRANSPORT_BO;
    if (fence_h && !nvmtl_phxn_c_bo_free(conn, fence_h) && rc == G1_PROBE_EXIT_OK) rc = G1_PROBE_EXIT_TRANSPORT_BO;
    if (set0_h    && !nvmtl_phxn_c_bo_free(conn, set0_h)    && rc == G1_PROBE_EXIT_OK) rc = G1_PROBE_EXIT_TRANSPORT_BO;
    if (ubo_h     && !nvmtl_phxn_c_bo_free(conn, ubo_h)     && rc == G1_PROBE_EXIT_OK) rc = G1_PROBE_EXIT_TRANSPORT_BO;
    if (scratch_h && !nvmtl_phxn_c_bo_free(conn, scratch_h) && rc == G1_PROBE_EXIT_OK) rc = G1_PROBE_EXIT_TRANSPORT_BO;
    if (attr_h    && !nvmtl_phxn_c_bo_free(conn, attr_h)    && rc == G1_PROBE_EXIT_OK) rc = G1_PROBE_EXIT_TRANSPORT_BO;
    for (int t = (int)NVMTL_G1_PROBE_MAX_SCENE_TEXTURES - 1; t >= 0; t--) {
        if (tex_h[t] && !nvmtl_phxn_c_bo_free(conn, tex_h[t]) && rc == G1_PROBE_EXIT_OK)
            rc = G1_PROBE_EXIT_TRANSPORT_BO;
    }
    if (rt_h    && !nvmtl_phxn_c_bo_free(conn, rt_h)    && rc == G1_PROBE_EXIT_OK) rc = G1_PROBE_EXIT_TRANSPORT_BO;
    if (isa_h   && !nvmtl_phxn_c_bo_free(conn, isa_h)   && rc == G1_PROBE_EXIT_OK) rc = G1_PROBE_EXIT_TRANSPORT_BO;
    return rc;
}

static int run_live(const nvmtl_g1_probe_cli_opts *opts)
{
    const probe_health_snapshot pre = take_health_snapshot();
    if (!pre.ok) {
        fprintf(stderr, "native_render_g1_probe: REFUSED --live: unable to read health sysctls (0 GPU submissions)\n");
        return G1_PROBE_EXIT_HEALTH_DRIFT;
    }
    printf("native_render_g1_probe: G1c LIVE IP_GFX Multi-Layer Compositor run starting\n");
    print_health_snapshot("preflight", &pre);
    if (!health_faults_zero(&pre)) {
        fprintf(stderr, "native_render_g1_probe: REFUSED --live: non-zero Phx fault before start (0 GPU submissions)\n");
        return G1_PROBE_EXIT_HEALTH_DRIFT;
    }

    nvmtl_phxn_c *conn = NULL;
    char err[160] = "";
    if (!nvmtl_phxn_c_open(&conn, err, sizeof err)) {
        fprintf(stderr, "native_render_g1_probe: nvmtl_phxn_c_open failed: %s\n", err[0] ? err : "unknown");
        return G1_PROBE_EXIT_TRANSPORT_BO;
    }

    nvmtl_phxn_c_info info;
    memset(&info, 0, sizeof info);
    if (!nvmtl_phxn_c_query_info(conn, &info)) {
        fprintf(stderr, "native_render_g1_probe: PHXN_SEL_QUERYINFO failed\n");
        nvmtl_phxn_c_close(conn);
        return G1_PROBE_EXIT_TRANSPORT_BO;
    }
    if (info.kext_build != PROBE_EXPECTED_KEXT_BUILD) {
        fprintf(stderr, "native_render_g1_probe: REFUSED --live: kext_build=%u expected %u (0 GPU submissions)\n",
                info.kext_build, PROBE_EXPECTED_KEXT_BUILD);
        nvmtl_phxn_c_close(conn);
        return G1_PROBE_EXIT_PREFLIGHT_BUILD;
    }
    if (!nvmtl_phxn_c_enable_high_window(conn)) {
        fprintf(stderr, "native_render_g1_probe: REFUSED --live: failed to enable high GPUVM window\n");
        nvmtl_phxn_c_close(conn);
        return G1_PROBE_EXIT_TRANSPORT_BO;
    }

    uint32_t ctx_id = 0u;
    if (!nvmtl_phxn_c_ctx_id(conn, &ctx_id)) {
        nvmtl_phxn_c_close(conn);
        return G1_PROBE_EXIT_TRANSPORT_BO;
    }

    int rc = G1_PROBE_EXIT_OK;
    if (!opts->explicit_scene && opts->suite_mode) {
        for (int i = 0; i < (int)NVMTL_G1_SCENE_COUNT; i++) {
            nvmtl_g1_scene_spec spec;
            nvmtl_g1_probe_get_scene_spec((nvmtl_g1_scene_id)i, &spec);
            rc = run_single_live_scene(conn, ctx_id, &pre, &spec,
                                       opts->timeout_ms, opts->tol_override,
                                       opts->check_padding, opts->verbose);
            if (rc != G1_PROBE_EXIT_OK) break;
        }
    } else {
        nvmtl_g1_scene_spec spec;
        nvmtl_g1_probe_get_scene_spec(opts->single_id, &spec);
        rc = run_single_live_scene(conn, ctx_id, &pre, &spec,
                                   opts->timeout_ms, opts->tol_override,
                                   opts->check_padding, opts->verbose);
    }

    const int live_bos = nvmtl_phxn_c_bo_live_count(conn);
    if (live_bos != 0) {
        fprintf(stderr, "native_render_g1_probe: LEAK CHECK FAILED: live_bos=%d\n", live_bos);
        if (rc == G1_PROBE_EXIT_OK) rc = G1_PROBE_EXIT_TRANSPORT_BO;
    }
    nvmtl_phxn_c_close(conn);

    const probe_health_snapshot post = take_health_snapshot();
    print_health_snapshot("postflight", &post);
    if (rc == G1_PROBE_EXIT_OK && health_drifted(&pre, &post, "post-teardown"))
        rc = G1_PROBE_EXIT_HEALTH_DRIFT;

    if (rc == G1_PROBE_EXIT_OK) {
        printf("native_render_g1_probe: LIVE PASS (%s, 0 faults, WindowServer=%d unchanged, 0 leaked BOs)\n",
               (!opts->explicit_scene && opts->suite_mode) ? "4-scene suite" : "single scene",
               (int)post.ws_pid);
    }
    return rc;
}

static void print_usage(const char *argv0)
{
    printf("Usage: %s [--dry-run] [--verbose] [--suite]\n"
           "          [--scene desktop|stack|rounded|fallback]\n"
           "          [--tol N] [--no-pad-check] [--timeout-ms N]\n"
           "          [--live --i-understand-live-gpu]\n"
           "\n"
           "Default mode is strictly --dry-run (0 IOKit calls, 0 GPU submissions).\n"
           "Live hardware execution requires BOTH --live AND --i-understand-live-gpu.\n",
           argv0);
}

int main(int argc, char **argv)
{
    nvmtl_g1_probe_cli_opts opts;
    const char *bad_arg = NULL;
    const int cli_rc = nvmtl_g1_probe_parse_cli(argc, argv, &opts, &bad_arg);
    if (opts.show_help) {
        print_usage(argv[0]);
        return G1_PROBE_EXIT_OK;
    }
    if (cli_rc == G1_PROBE_EXIT_LIVE_NO_ACK) {
        fprintf(stderr,
                "native_render_g1_probe: REFUSED --live without --i-understand-live-gpu "
                "(0 IOKit calls, 0 GPU submissions).\n");
        return G1_PROBE_EXIT_LIVE_NO_ACK;
    }
    if (cli_rc != G1_PROBE_EXIT_OK) {
        fprintf(stderr, "native_render_g1_probe: invalid option or argument '%s'\n",
                bad_arg ? bad_arg : "?");
        print_usage(argv[0]);
        return cli_rc;
    }

    if (opts.live_flag) {
        return run_live(&opts);
    }

    const nvmtl_g1_probe_isa_blob vs_isa = nvmtl_g1_probe_get_phase9_quad_vs_isa();
    const nvmtl_g1_probe_isa_blob sps_isa = nvmtl_g1_probe_get_phase9_solid_ps_isa();
    const nvmtl_g1_probe_isa_blob tps_isa = nvmtl_g1_probe_get_phase9_textured_ps_isa();
    const nvmtl_g1_probe_isa_blob rps_isa = nvmtl_g1_probe_get_phase9_rounded_rect_ps_isa();

    printf("native_render_g1_probe: DRY-RUN (0 IOKit calls, 0 GPU submissions)\n");
    printf("  Stage 3 Phase 9 GFX11 Wave32 ISA: %s=%udw(%uB) %s=%udw(%uB) %s=%udw(%uB) %s=%udw(%uB)\n",
           vs_isa.name, vs_isa.ndw, vs_isa.exec_bytes,
           sps_isa.name, sps_isa.ndw, sps_isa.exec_bytes,
           tps_isa.name, tps_isa.ndw, tps_isa.exec_bytes,
           rps_isa.name, rps_isa.ndw, rps_isa.exec_bytes);

    int rc = G1_PROBE_EXIT_OK;
    int passed = 0;
    int total = 0;
    if (opts.explicit_scene) {
        nvmtl_g1_scene_spec spec;
        nvmtl_g1_probe_get_scene_spec(opts.single_id, &spec);
        total = 1;
        rc = run_dry_run_scene(&spec, opts.check_padding, opts.verbose);
        if (rc == G1_PROBE_EXIT_OK) passed = 1;
    } else {
        total = (int)NVMTL_G1_SCENE_COUNT;
        for (int i = 0; i < (int)NVMTL_G1_SCENE_COUNT; i++) {
            nvmtl_g1_scene_spec spec;
            nvmtl_g1_probe_get_scene_spec((nvmtl_g1_scene_id)i, &spec);
            rc = run_dry_run_scene(&spec, opts.check_padding, opts.verbose);
            if (rc != G1_PROBE_EXIT_OK) break;
            passed++;
        }
    }

    if (rc == G1_PROBE_EXIT_OK) {
        printf("native_render_g1_probe: DRY-RUN PASS (%d/%d scenes, 0 IOKit calls, 0 GPU submissions)\n",
               passed, total);
    }
    return rc;
}
#endif /* !NVMTL_G1_PROBE_TEST_HELPERS_ONLY */
