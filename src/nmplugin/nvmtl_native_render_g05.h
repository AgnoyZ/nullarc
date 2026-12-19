/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_render_g05.h - Native Render G0.5 (Item 120): GFX11 (gfx1103 Phoenix)
 * IP_GFX Offscreen Textured Quad Compositor Prototype.
 *
 * Scope:
 *   - Pure C11, ZERO Objective-C, ZERO Vulkan, ZERO Mesa runtime dependencies,
 *     ZERO WindowServer dependencies, ZERO IOKit calls.
 *   - Builds on G0 (`nvmtl_pm4_gfx11_render.{h,c}`) and P2 (`nvmtl_pm4_gfx11_tex.{h,c}`)
 *     to encode multi-layer WindowServer-style 2D textured quad compositing passes on
 *     the GFX11 IP_GFX graphics ring:
 *       1. Textured Quad Pipeline (Wave32 NGG-VS + PS compiled via Mesa ACO for gfx1103):
 *          - 6-vertex 2-triangle `DI_PT_TRILIST` sub-rect quad generated from `vertex_id`
 *            (`v5`) using NDC bounds `(x0, y0, x1, y1)` and UV bounds `(u0, v0, u1, v1)`
 *            in NGG-VS user SGPRs (`SPI_SHADER_USER_DATA_GS_0..7`) + 4-dword GFX11
 *            attribute-ring `V#` in `SPI_SHADER_USER_DATA_GS_8..11`.
 *          - Exports interpolated `(u, v)` via the GFX11 hardware attribute ring
 *            (`R_031110_SPI_GS_THROTTLE_CNTL1..R_03111C_SPI_ATTRIBUTE_RING_SIZE`,
 *            `SPI_VS_OUT_CONFIG.NO_PC_EXPORT=0`, `VS_EXPORT_COUNT=0`,
 *            `SPI_PS_IN_CONTROL.NUM_INTERP=1`, `SPI_PS_INPUT_CNTL_0=0`).
 *          - Pixel Shader interpolates `attr0.{x,y}` (`lds_param_load` +
 *            `v_interp_p10/p2_f32_inreg`) and samples a 2D `SW_LINEAR` `RGBA8Unorm` or
 *            `BGRA8Unorm` texture using `image_sample_lz` with an 8-dword `T#` and
 *            4-dword `S#` bound directly in PS user SGPRs (`SPI_SHADER_USER_DATA_PS_0..11`).
 *       2. Per-quad Scissor Clipping (`PA_SC_WINDOW_SCISSOR_TL/BR`,
 *          `PA_SC_GENERIC_SCISSOR_TL/BR`, `PA_SC_VPORT_SCISSOR_0_TL/BR`).
 *       3. Multi-Layer Alpha Blending (`opaque`, `premul`, `srcalpha`) in a single
 *          offscreen render pass (supporting both solid-fill and textured-quad layers).
 *       4. Strict GFX11 cache coherency: pre-draw `ACQUIRE_MEM` GCR texture/L1/L2/I$/K$
 *          invalidation before sampling, and post-pass `VGT_FLUSH` + `FLUSH_AND_INV_CB_META`
 *          + PWS `RELEASE_MEM` (`FLUSH_AND_INV_CB_DATA_TS` + GLM/GL2 WB+INV + GLV/GL1 INV)
 *          + PWS `ACQUIRE_MEM` (`CP_ME`) so CPU readback sees final blended pixels with
 *          zero stale cache.
 *   - Also provides a deterministic CPU software reference compositor matching GFX11
 *     nearest/bilinear sampling, scissor clipping, and CB0 UNORM8 alpha blending for
 *     offline and live readback verification.
 */
#ifndef NVMTL_NATIVE_RENDER_G05_H
#define NVMTL_NATIVE_RENDER_G05_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_pm4_gfx11_render.h"
#include "nvmtl_pm4_gfx11_tex.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Additional GFX11 Registers & Bitfields verified against Mesa amdgfxregs.h ----------------------------------- */

/* SPI_PS_INPUT_CNTL_0 (R_028644, amdgfxregs.h:11839) */
#define NVMTL_R_028644_SPI_PS_INPUT_CNTL_0        0x00028644u
#define NVMTL_S_028644_OFFSET(x)                  (((uint32_t)(x) & 0x3Fu) << 0)
#define NVMTL_S_028644_DEFAULT_VAL(x)             (((uint32_t)(x) & 0x3u)  << 8)
#define NVMTL_S_028644_FLAT_SHADE(x)              (((uint32_t)(x) & 0x1u)  << 10)

/* GFX11 Attribute Ring UCONFIG registers (amdgfxregs.h:18633-18696, ac_cmdbuf_cp.c:295-310) */
#define NVMTL_R_031110_SPI_GS_THROTTLE_CNTL1      0x00031110u
#define NVMTL_R_031114_SPI_GS_THROTTLE_CNTL2      0x00031114u
#define NVMTL_R_031118_SPI_ATTRIBUTE_RING_BASE    0x00031118u
#define NVMTL_R_03111C_SPI_ATTRIBUTE_RING_SIZE    0x0003111Cu

#define NVMTL_GFX11_SPI_GS_THROTTLE_CNTL1_VAL     0x12355123u /* ac_cmdbuf_cp.c:304 */
#define NVMTL_GFX11_SPI_GS_THROTTLE_CNTL2_VAL     0x0001544Du /* ac_cmdbuf_cp.c:305 */

#define NVMTL_S_03111C_MEM_SIZE(x)                (((uint32_t)(x) & 0xFFu) << 0)
#define NVMTL_S_03111C_BIG_PAGE(x)                (((uint32_t)(x) & 0x1u)  << 16)
#define NVMTL_S_03111C_L1_POLICY(x)               (((uint32_t)(x) & 0x3u)  << 17)
#define NVMTL_S_03111C_L2_POLICY(x)               (((uint32_t)(x) & 0x3u)  << 19)
#define NVMTL_S_03111C_LLC_NOALLOC(x)             (((uint32_t)(x) & 0x1u)  << 21)

/* GFX11 Attribute Ring geometry constraints (Phoenix 1 SE, ac_gpu_info.c:1742-1750, ac_cmdbuf_cp.c:306) */
#define NVMTL_GFX11_ATTR_RING_ALIGN               0x00010000u /* 64 KiB (SPI_ATTRIBUTE_RING_BASE = VA[47:16]) */
#define NVMTL_GFX11_ATTR_RING_MIN_BYTES           0x00010000u /* 64 KiB */
#define NVMTL_GFX11_ATTR_RING_DEFAULT_BYTES       0x000C0000u /* 768 KiB (Phoenix 1 SE) */
#define NVMTL_GFX11_ATTR_RING_MAX_BYTES           0x01000000u /* 16 MiB */

/* Additional VGT event types (amdgfxregs.h:14282-14287) */
#define NVMTL_GFX11_V_028A90_VGT_FLUSH            36u
#define NVMTL_GFX11_V_028A90_BOTTOM_OF_PIPE_TS    40u

/* ACQUIRE_MEM GCR_CNTL extra bitfields (amdgfxregs.h:1194-1250) */
#define NVMTL_GFX11_S_587_GLI_INV(x)              (((uint32_t)(x) & 0x3u) << 0)
#define NVMTL_GFX11_V_587_GLI_ALL                 1u
#define NVMTL_GFX11_S_587_GLK_WB(x)               (((uint32_t)(x) & 0x1u) << 6)

/* SQ_BUF_RSRC word1/word3 helpers for GFX11 Attribute Ring V# (amdgfxregs.h:5448-5872, ac_descriptors.c:907-927) */
#define NVMTL_GFX11_ATTR_V_STRIDE(x)              (((uint32_t)(x) & 0x3FFFu) << 16)
#define NVMTL_GFX11_ATTR_V_SWIZZLE_EN(x)          (((uint32_t)(x) & 0x3u)    << 30)
#define NVMTL_GFX11_ATTR_V_DST_SEL_XYZW           ((4u << 0) | (5u << 3) | (6u << 6) | (7u << 9))
#define NVMTL_GFX11_ATTR_V_FORMAT(x)              (((uint32_t)(x) & 0x7Fu)   << 12)
#define NVMTL_GFX11_ATTR_V_INDEX_STRIDE(x)        (((uint32_t)(x) & 0x3u)    << 21)
#define NVMTL_GFX11_ATTR_V_OOB_SELECT(x)          (((uint32_t)(x) & 0x3u)    << 28)

/* Scissor TL/BR helpers (amdgfxregs.h:10750-10926, GFX11) */
#define NVMTL_GFX11_SCISSOR_TL(x, y) \
    (((uint32_t)(x) & 0xFFFFu) | (((uint32_t)(y) & 0x7FFFu) << 16) | (1u << 31))
#define NVMTL_GFX11_SCISSOR_BR(x, y) \
    (((uint32_t)(x) & 0xFFFFu) | (((uint32_t)(y) & 0xFFFFu) << 16))

/* Maximum layers in a single G0.5 render pass */
#define NVMTL_G05_MAX_LAYERS                      16u

/* ---- G0.5 Types -------------------------------------------------------------------------------------------------- */

typedef enum {
    NVMTL_G05_LAYER_SOLID    = 1, /* Solid-color sub-rect quad (optional scissor + blend) */
    NVMTL_G05_LAYER_TEXTURED = 2, /* 2D linear RGBA8/BGRA8 textured quad (nearest/linear, optional scissor + blend) */
} nvmtl_g05_layer_kind;

typedef struct {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} nvmtl_g05_rect;

typedef struct {
    float x0; /* destination rect left in pixels   [0..rt.width] */
    float y0; /* destination rect top in pixels    [0..rt.height] */
    float x1; /* destination rect right in pixels  (must be > x0) */
    float y1; /* destination rect bottom in pixels (must be > y0) */
} nvmtl_g05_frect;

typedef struct {
    float u0; /* normalized texture U at x0 (typically 0.0f) */
    float v0; /* normalized texture V at y0 (typically 0.0f) */
    float u1; /* normalized texture U at x1 (typically 1.0f) */
    float v1; /* normalized texture V at y1 (typically 1.0f) */
} nvmtl_g05_uv_rect;

typedef struct {
    nvmtl_g05_layer_kind          kind;
    nvmtl_gfx11_blend_mode        blend;
    nvmtl_g05_frect               dst_rect;      /* pixel-space quad bounds on render target */
    nvmtl_g05_uv_rect             uv_rect;       /* normalized UV bounds (used by TEXTURED; defaults if all 0 -> invalid) */
    int                           has_scissor;   /* 0 = full RT scissor, 1 = clip to scissor_rect */
    nvmtl_g05_rect                scissor_rect;  /* validated within [0..rt.width] x [0..rt.height] */
    float                         solid_rgba[4]; /* used when kind == NVMTL_G05_LAYER_SOLID */
    nvmtl_gfx11_tex2d_linear_desc tex;           /* used when kind == NVMTL_G05_LAYER_TEXTURED (RGBA8/BGRA8) */
    nvmtl_gfx11_sampler_desc      sampler;       /* used when kind == NVMTL_G05_LAYER_TEXTURED */
} nvmtl_g05_layer_desc;

typedef struct {
    nvmtl_gfx11_rt_desc        rt;
    uint64_t                   attr_ring_va;       /* 64 KiB aligned high-window VA (hi32 == 0xFFFF8000) */
    uint32_t                   attr_ring_bytes;    /* 64 KiB..16 MiB, multiple of 64 KiB */
    uint64_t                   quad_vs_isa_va;     /* 256B aligned VA of k_g05_quad_ngg_vs_isa */
    uint64_t                   textured_ps_isa_va; /* 256B aligned VA of k_g05_textured_ps_isa (required if any TEXTURED layer) */
    uint64_t                   solid_ps_isa_va;    /* 256B aligned VA of G0 solid PS (required if any SOLID layer) */
    uint32_t                   layer_count;        /* 1..NVMTL_G05_MAX_LAYERS */
    const nvmtl_g05_layer_desc *layers;
} nvmtl_g05_pass_desc;

typedef struct {
    nvmtl_gfx11_validate_info base;
    uint32_t                  attr_ring_writes;
    uint32_t                  ps_input_cntl_writes;
    uint32_t                  scissor_writes;
    uint32_t                  blend_writes;
    uint32_t                  ps_user_data_writes;
    uint32_t                  gs_user_data_writes;
    uint32_t                  pre_draw_tex_inv_count;
    uint32_t                  vgt_flush_count;
    int                       saw_attr_ring_base;
    int                       saw_attr_ring_size;
    int                       saw_ps_input_cntl0;
    int                       saw_vs_param_export;
    int                       saw_ps_num_interp;
    int                       saw_pre_draw_tex_inv;
    int                       saw_vgt_flush;
    int                       saw_vrs_override_1x1;
    int                       saw_ge_vrs_rate_1x1;
} nvmtl_g05_validate_info;

/* ---- Reference GFX11 Wave32 Shaders (Mesa ACO, CHIP_PHOENIX / GFX11) --------------------------------------------- */

/* 6-vertex 2-triangle sub-rect NGG-VS exporting POS0 + attr0.{x,y} (UV) to GFX11 attribute ring.
 * User SGPRs (SPI_SHADER_USER_DATA_GS_0..11, count=12):
 *   [0..3]: NDC rect (x0, y0, x1, y1)
 *   [4..7]: UV rect  (u0, v0, u1, v1)
 *   [8..11]: GFX11 attribute-ring 4-dword V# (stride = 16 B for 1 param) */
void nvmtl_g05_get_ref_quad_ngg_vs(nvmtl_gfx11_ref_shader *out);

/* Wave32 textured PS interpolating attr0.{x,y} and sampling 2D texture via image_sample_lz -> FP16_ABGR MRT0.
 * User SGPRs (SPI_SHADER_USER_DATA_PS_0..11, count=12):
 *   [0..7]:  8-dword GFX11 T# (SQ_IMG_RSRC_WORD0..7)
 *   [8..11]: 4-dword GFX11 S# (SQ_IMG_SAMP_WORD0..3) */
void nvmtl_g05_get_ref_textured_ps(nvmtl_gfx11_ref_shader *out);

/* ---- Helper Builders --------------------------------------------------------------------------------------------- */

/* Build the 4-dword GFX11 attribute-ring V# descriptor matching ac_build_attr_ring_descriptor(GFX11, ...)
 * with per-vertex stride = 16 * num_params (num_params >= 1). Fail-closed on misaligned/invalid VA or size. */
nvmtl_gfx11_render_status nvmtl_g05_build_attr_ring_vdesc(uint64_t attr_ring_va, uint32_t attr_ring_bytes,
                                                          uint32_t num_params, uint32_t out_vdesc[4]);

/* Initialize a standard 2D compositor sampler (nearest or linear filter, clamp-to-edge, 1 mip). */
void nvmtl_g05_init_compositor_sampler(nvmtl_gfx11_sampler_desc *out, nvmtl_gfx11_sampler_filter filter);

/* Validate a scissor rectangle against render target bounds (fail-closed on empty or out-of-bounds rects). */
nvmtl_gfx11_render_status nvmtl_g05_validate_scissor(const nvmtl_g05_rect *scissor,
                                                     uint32_t rt_width, uint32_t rt_height);

/* ---- Individual PM4 Emitters ------------------------------------------------------------------------------------- */

/* Emit GFX11 attribute ring UCONFIG registers (SPI_GS_THROTTLE_CNTL1/2, SPI_ATTRIBUTE_RING_BASE/SIZE)
 * preceded by BOTTOM_OF_PIPE_TS PWS idle wait (radv_queue.c:606-627, ac_cmdbuf_cp.c:295-310). */
nvmtl_gfx11_render_status nvmtl_g05_emit_attr_ring(nvmtl_gfx11_ib *ib, uint64_t attr_ring_va,
                                                   uint32_t attr_ring_bytes);

/* Emit pre-draw GFX11 ACQUIRE_MEM GCR invalidation for textures, L1, L2, K$, and I$ before PS sampling. */
nvmtl_gfx11_render_status nvmtl_g05_emit_tex_cache_inv(nvmtl_gfx11_ib *ib);

/* Emit scissor registers (PA_SC_WINDOW_SCISSOR_TL/BR, PA_SC_GENERIC_SCISSOR_TL/BR,
 * PA_SC_VPORT_SCISSOR_0_TL/BR) clipped to `scissor` (validated inside [0..rt_w]x[0..rt_h]). */
nvmtl_gfx11_render_status nvmtl_g05_emit_scissor(nvmtl_gfx11_ib *ib, const nvmtl_g05_rect *scissor,
                                                 uint32_t rt_width, uint32_t rt_height);

/* Emit blend state update (CB_BLEND0_CONTROL + SX_MRT0_BLEND_OPT) for a layer inside an active pass. */
nvmtl_gfx11_render_status nvmtl_g05_emit_blend_state(nvmtl_gfx11_ib *ib, nvmtl_gfx11_blend_mode blend);

/* Emit post-pass teardown barrier: VGT_FLUSH + FLUSH_AND_INV_CB_META + PWS RELEASE_MEM
 * (FLUSH_AND_INV_CB_DATA_TS + GLM_WB/INV + GL2_WB/INV + GLV_INV + GL1_INV) + PWS ACQUIRE_MEM (CP_ME). */
nvmtl_gfx11_render_status nvmtl_g05_emit_pass_flush(nvmtl_gfx11_ib *ib);

/* ---- Full G0.5 Multi-Layer Compositor Pass Encoder & Validator --------------------------------------------------- */

/* Encode a complete standalone G0.5 multi-layer offscreen compositor pass IB (atomic rollback on error). */
nvmtl_gfx11_render_status nvmtl_g05_encode_pass_ib(nvmtl_gfx11_ib *ib, const nvmtl_g05_pass_desc *pass);

/* Strict fail-closed CP packet-walk validator for G0.5 multi-layer textured quad IBs.
 * Requires every G0 invariant PLUS attribute ring setup (if textured), SPI_PS_INPUT_CNTL_0,
 * pre-draw texture cache invalidation, and post-pass VGT_FLUSH + CB/GL2 flush. */
nvmtl_gfx11_render_status nvmtl_g05_validate_pass_ib(const uint32_t *ib, size_t ndw,
                                                     int expect_textured,
                                                     nvmtl_g05_validate_info *info_out);

/* ---- Offline Software Reference Compositor (for golden verification & unit tests) -------------------------------- */

typedef struct {
    const uint8_t                *pixels; /* CPU pointer to source texture pixels (required for TEXTURED layers) */
    nvmtl_gfx11_tex2d_linear_desc desc;
} nvmtl_g05_cpu_tex_view;

/* Execute a G0.5 compositor pass in software on a caller-owned SW_LINEAR render target buffer `rt_buf`.
 * `src_views[i]` supplies the CPU pixel backing for `pass->layers[i]` when `kind == NVMTL_G05_LAYER_TEXTURED`
 * (ignored for SOLID layers). Preserves pixels outside each layer's dst_rect and scissor_rect and never
 * touches row-padding bytes [width*4..pitch_bytes). */
nvmtl_gfx11_render_status nvmtl_g05_sw_render_pass(const nvmtl_g05_pass_desc *pass,
                                                   const nvmtl_g05_cpu_tex_view *src_views,
                                                   uint8_t *rt_buf,
                                                   size_t rt_buf_bytes);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_RENDER_G05_H */
