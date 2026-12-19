/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_render_g05.c - Native Render G0.5 (Item 120): GFX11 (gfx1103 Phoenix)
 * IP_GFX Offscreen Textured Quad Compositor Prototype.
 *
 * Pure C11, strictly offline (no Objective-C, no Vulkan, no Mesa runtime, no IOKit).
 */
#include "nvmtl_native_render_g05.h"

#include <math.h>
#include <string.h>

/* ---- Internal PM4 helpers ---------------------------------------------------------------------------------------- */

static uint32_t f32_to_u32(float f)
{
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof u);
    return u;
}

static nvmtl_gfx11_render_status ib_reserve(nvmtl_gfx11_ib *ib, size_t need)
{
    if (!ib || !ib->buf) return NVMTL_GFX11_RENDER_ERR_ARG;
    if (ib->ndw > ib->cap_dw || need > ib->cap_dw - ib->ndw)
        return NVMTL_GFX11_RENDER_ERR_OVERFLOW;
    return NVMTL_GFX11_RENDER_OK;
}

static inline void ib_push(nvmtl_gfx11_ib *ib, uint32_t w)
{
    ib->buf[ib->ndw++] = w;
}

static nvmtl_gfx11_render_status emit_ctx_reg(nvmtl_gfx11_ib *ib, uint32_t reg, uint32_t val)
{
    if (reg < NVMTL_GFX11_CONTEXT_REG_BASE || reg >= NVMTL_GFX11_CONTEXT_REG_END || (reg & 3u) != 0u)
        return NVMTL_GFX11_RENDER_ERR_ARG;
    nvmtl_gfx11_render_status st = ib_reserve(ib, 3u);
    if (st != NVMTL_GFX11_RENDER_OK) return st;
    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 2u));
    ib_push(ib, NVMTL_GFX11_CTX_IDX(reg));
    ib_push(ib, val);
    return NVMTL_GFX11_RENDER_OK;
}

static nvmtl_gfx11_render_status emit_ctx_reg_seq(nvmtl_gfx11_ib *ib, uint32_t reg,
                                                  const uint32_t *vals, uint32_t count)
{
    if (!vals || count == 0u || count > 64u) return NVMTL_GFX11_RENDER_ERR_ARG;
    if (reg < NVMTL_GFX11_CONTEXT_REG_BASE || (reg & 3u) != 0u ||
        reg + count * 4u > NVMTL_GFX11_CONTEXT_REG_END)
        return NVMTL_GFX11_RENDER_ERR_ARG;
    nvmtl_gfx11_render_status st = ib_reserve(ib, (size_t)count + 2u);
    if (st != NVMTL_GFX11_RENDER_OK) return st;
    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, count + 1u));
    ib_push(ib, NVMTL_GFX11_CTX_IDX(reg));
    for (uint32_t i = 0u; i < count; i++)
        ib_push(ib, vals[i]);
    return NVMTL_GFX11_RENDER_OK;
}

static nvmtl_gfx11_render_status emit_sh_reg(nvmtl_gfx11_ib *ib, uint32_t reg, uint32_t val)
{
    if (reg < NVMTL_GFX11_SH_REG_BASE || reg >= NVMTL_GFX11_SH_REG_END || (reg & 3u) != 0u)
        return NVMTL_GFX11_RENDER_ERR_ARG;
    nvmtl_gfx11_render_status st = ib_reserve(ib, 3u);
    if (st != NVMTL_GFX11_RENDER_OK) return st;
    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_SH_REG, 2u));
    ib_push(ib, NVMTL_GFX11_SH_IDX(reg));
    ib_push(ib, val);
    return NVMTL_GFX11_RENDER_OK;
}

static nvmtl_gfx11_render_status emit_sh_reg_seq(nvmtl_gfx11_ib *ib, uint32_t reg,
                                                 const uint32_t *vals, uint32_t count)
{
    if (!vals || count == 0u || count > 64u) return NVMTL_GFX11_RENDER_ERR_ARG;
    if (reg < NVMTL_GFX11_SH_REG_BASE || (reg & 3u) != 0u ||
        reg + count * 4u > NVMTL_GFX11_SH_REG_END)
        return NVMTL_GFX11_RENDER_ERR_ARG;
    nvmtl_gfx11_render_status st = ib_reserve(ib, (size_t)count + 2u);
    if (st != NVMTL_GFX11_RENDER_OK) return st;
    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_SH_REG, count + 1u));
    ib_push(ib, NVMTL_GFX11_SH_IDX(reg));
    for (uint32_t i = 0u; i < count; i++)
        ib_push(ib, vals[i]);
    return NVMTL_GFX11_RENDER_OK;
}

static nvmtl_gfx11_render_status emit_ucfg_reg(nvmtl_gfx11_ib *ib, uint32_t reg, uint32_t val)
{
    if (reg < NVMTL_GFX11_UCONFIG_REG_BASE || reg >= NVMTL_GFX11_UCONFIG_REG_END || (reg & 3u) != 0u)
        return NVMTL_GFX11_RENDER_ERR_ARG;
    nvmtl_gfx11_render_status st = ib_reserve(ib, 3u);
    if (st != NVMTL_GFX11_RENDER_OK) return st;
    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG, 2u));
    ib_push(ib, NVMTL_GFX11_UCFG_IDX(reg));
    ib_push(ib, val);
    return NVMTL_GFX11_RENDER_OK;
}

static nvmtl_gfx11_render_status emit_ucfg_reg_seq(nvmtl_gfx11_ib *ib, uint32_t reg,
                                                   const uint32_t *vals, uint32_t count)
{
    if (!vals || count == 0u || count > 64u) return NVMTL_GFX11_RENDER_ERR_ARG;
    if (reg < NVMTL_GFX11_UCONFIG_REG_BASE || (reg & 3u) != 0u ||
        reg + count * 4u > NVMTL_GFX11_UCONFIG_REG_END)
        return NVMTL_GFX11_RENDER_ERR_ARG;
    nvmtl_gfx11_render_status st = ib_reserve(ib, (size_t)count + 2u);
    if (st != NVMTL_GFX11_RENDER_OK) return st;
    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG, count + 1u));
    ib_push(ib, NVMTL_GFX11_UCFG_IDX(reg));
    for (uint32_t i = 0u; i < count; i++)
        ib_push(ib, vals[i]);
    return NVMTL_GFX11_RENDER_OK;
}

static int is_valid_gfx11_va(uint64_t va, uint32_t align)
{
    if (va == 0ull) return 0;
    if ((va & ((uint64_t)align - 1ull)) != 0ull) return 0;
    const uint64_t upper = va >> 47;
    if (upper != 0ull && upper != 0x1FFFFull) return 0;
    return 1;
}

static int is_valid_attr_ring(uint64_t va, uint32_t bytes)
{
    /* GFX11 SPI_ATTRIBUTE_RING_BASE programs VA[47:16] = (uint32_t)(va >> 16) (ac_cmdbuf_cp.c:299,306),
     * and the attribute-ring V# + hardware ring live in PhxBringup's high GPUVM window
     * (hi32 == 0xFFFF8000, so VA[47:32] == 0x8000 -> BASE == 0x8000xxxx, always non-zero even at
     * va_high_first == 0xFFFF800000000000). Must be 64 KiB aligned and 64 KiB..16 MiB. */
    if (!is_valid_gfx11_va(va, NVMTL_GFX11_ATTR_RING_ALIGN)) return 0;
    if ((uint32_t)(va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) return 0;
    if (bytes < NVMTL_GFX11_ATTR_RING_MIN_BYTES || bytes > NVMTL_GFX11_ATTR_RING_MAX_BYTES) return 0;
    if ((bytes & (NVMTL_GFX11_ATTR_RING_ALIGN - 1u)) != 0u) return 0;
    /* Ensure [va, va + bytes) does not wrap past 32-bit high-window aperture. */
    const uint64_t lo32 = va & 0xFFFFFFFFull;
    if (lo32 + (uint64_t)bytes > 0x100000000ull) return 0;
    return 1;
}

/* ---- Checked-in Reference GFX11 Wave32 Shaders (Compiled via Mesa ACO for CHIP_PHOENIX / GFX11) ------------------ *
 *
 * 1) Textured-Quad NGG-VS (`k_g05_quad_ngg_vs_isa`, 62 dwords / 228 exec bytes):
 *    Compiled via Mesa NIR `ac_nir_lower_ngg_nogs` (passthrough=1, early_prim_export=1, has_param_exports=1,
 *    has_attr_ring=1, has_attr_ring_wait_bug=1) + `aco_compile_shader` (GFX11 / CHIP_PHOENIX / Wave32).
 *    - System SGPRs: s3 = merged_wave_info, s5 = gs_attr_offset.
 *    - User SGPRs (SPI_SHADER_USER_DATA_GS_0..11 -> s8..s19, USER_SGPR=12):
 *        s8..s11:  NDC rect (x0, y0, x1, y1)
 *        s12..s15: UV rect  (u0, v0, u1, v1)
 *        s16..s19: GFX11 attribute-ring 4-dword V# (stride=16B, swizzle_enable=3 [16B], index_stride=2 [32])
 *    - Generates 6 vertices (2 triangles, DI_PT_TRILIST) from v5 (vertex_id):
 *        x_sel = (0x1A >> vid) & 1, y_sel = (0x34 >> vid) & 1
 *        v0=(x0,y0,u0,v0), v1=(x1,y0,u1,v0), v2=(x0,y1,u0,v1),
 *        v3=(x1,y0,u1,v0), v4=(x1,y1,u1,v1), v5=(x0,y1,u0,v1).
 *    - Writes (u, v, 0, 1) via `buffer_store_dwordx4 s[16:19], v0, s5, v[4:7] idxen swizzled`,
 *      waits `s_waitcnt_vscnt null, 0` (GFX11 `has_attr_ring_wait_bug` workaround), then `exp pos0 done`.
 *    - Metadata: vgprs=16 (VGPRS=1), sgprs=108, wgp=1, lds=0, user_sgprs=12, inst_pref=4.
 *
 * 2) Textured-Quad PS (`k_g05_textured_ps_isa`, 31 dwords / 104 exec bytes):
 *    Compiled via Mesa NIR `ac_nir_lower_fs_input_loads` + `ac_nir_lower_ps_late` (FP16_ABGR) +
 *    `aco_compile_shader` (GFX11 / CHIP_PHOENIX / Wave32).
 *    - User SGPRs (SPI_SHADER_USER_DATA_PS_0..11 -> s0..s11, USER_SGPR=12):
 *        s0..s7:   8-dword GFX11 T# (SQ_IMG_RSRC_WORD0..7)
 *        s8..s11:  4-dword GFX11 S# (SQ_IMG_SAMP_WORD0..3)
 *    - System SGPR: s12 = prim_mask. System VGPRs: v0..v1 = persp_center barycentrics.
 *    - Executes `s_wqm_b32`, `lds_param_load attr0.{x,y}`, `v_interp_p10/p2_f32_inreg`,
 *      `image_sample_lz v[0:3], v[4:5], s[0:7], s[8:11] dmask:0xf dim:SQ_RSRC_IMG_2D`,
 *      `s_waitcnt vmcnt(0)`, `v_cvt_pkrtz_f16_f32`, `exp mrt0 compr done vm`.
 *    - Metadata: vgprs=16 (VGPRS=1), sgprs=108, lds=0, user_sgprs=12, num_interp=1,
 *      spi_ps_input_ena=0x2, spi_ps_input_addr=0x2, inst_pref=3.
 */
static const uint32_t k_g05_quad_ngg_vs_isa[62] = {
    0xBFB50003u, 0x84008803u, 0xBF870009u, 0x937E00C1u,
    0xBFA50002u, 0xF8000941u, 0x80808000u, 0x95808003u,
    0xBF89FFF0u, 0xBF870009u, 0xBEFE0000u, 0xBFA50017u,
    0xD5190000u, 0x02013505u, 0xD5190005u, 0x02016905u,
    0x7E02020Au, 0xBE8200F2u, 0xBF870123u, 0xCA24000Eu,
    0x03000081u, 0x360A0A81u, 0x7C8A0080u, 0xD4450001u,
    0x02020A80u, 0xCA10000Fu, 0x0502000Bu, 0x02020208u,
    0x0208060Cu, 0xBF870003u, 0xD5010002u, 0x00060409u,
    0xD5010005u, 0x00060A0Du, 0xBE810080u, 0x80038703u,
    0xBF870499u, 0x8B03C803u, 0x95868003u, 0xBF870009u,
    0xBEFE0006u, 0xBFA50007u, 0x9305FF05u, 0x000F0000u,
    0xD71F0000u, 0x020100C1u, 0x84058905u, 0xE0740000u,
    0x05840400u, 0xBEFE0000u, 0xBFA50005u, 0xCA100002u,
    0x03000001u, 0xBC7C0000u, 0xF80008CFu, 0x03000201u,
    0xBFB00000u, 0xBF9F0000u, 0xBF9F0000u, 0xBF9F0000u,
    0xBF9F0000u, 0xBF9F0000u,
};

static const uint32_t k_g05_textured_ps_isa[31] = {
    0xBE8D007Eu, 0xBEFE1C7Eu, 0xBEFD000Cu, 0xCE0F0002u,
    0xCE0F0103u, 0xBE8E007Eu, 0xCD000104u, 0x040A0102u,
    0xCD000000u, 0x040E0103u, 0xBF870002u, 0xCD010704u,
    0x04120302u, 0xCD010705u, 0x04020303u, 0xBEFE000Du,
    0xF07C0F04u, 0x08000004u, 0xBEFE000Eu, 0xBF8903F7u,
    0x5E000300u, 0x5E040702u, 0xBEFE000Du, 0xF8000803u,
    0x80800200u, 0xBFB00000u, 0xBF9F0000u, 0xBF9F0000u,
    0xBF9F0000u, 0xBF9F0000u, 0xBF9F0000u,
};

#define NVMTL_G05_QUAD_VS_RSRC1  0x082C0001u /* VGPRS=1 | FLOAT_MODE=0xC0 | DX10_CLAMP=1 | WGP_MODE=1 */
#define NVMTL_G05_QUAD_VS_RSRC2  0x00000018u /* USER_SGPR=12 (12 << 1) | ES_VGPR_COMP_CNT=0 | LDS=0 */
#define NVMTL_G05_QUAD_VS_RSRC3  0x003FFFFDu /* CU_EN=0xFFFD | WAVE_LIMIT=0x3F */
#define NVMTL_G05_QUAD_VS_RSRC4  0x023F0001u /* CU_EN_GFX11=1 | LATE_ALLOC_GS=63 | INST_PREF_SIZE=4 */

#define NVMTL_G05_TEX_PS_RSRC1   0x002C0001u /* VGPRS=1 | FLOAT_MODE=0xC0 | DX10_CLAMP=1 */
#define NVMTL_G05_TEX_PS_RSRC2   0x00000018u /* USER_SGPR=12 (12 << 1) */
#define NVMTL_G05_TEX_PS_RSRC3   0x007F003Fu /* CU_EN=0x003F (6 CU/SA) | WAVE_LIMIT=0x3F | LDS_GROUP_SIZE=1 */
#define NVMTL_G05_TEX_PS_RSRC4   0x00030000u /* CU_EN=0 | INST_PREF_SIZE=3 */

void nvmtl_g05_get_ref_quad_ngg_vs(nvmtl_gfx11_ref_shader *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->dwords = k_g05_quad_ngg_vs_isa;
    out->ndw = (uint32_t)(sizeof(k_g05_quad_ngg_vs_isa) / sizeof(k_g05_quad_ngg_vs_isa[0]));
    out->exec_bytes = 228u;
    out->rsrc1 = NVMTL_G05_QUAD_VS_RSRC1;
    out->rsrc2 = NVMTL_G05_QUAD_VS_RSRC2;
    out->rsrc3 = NVMTL_G05_QUAD_VS_RSRC3;
    out->rsrc4 = NVMTL_G05_QUAD_VS_RSRC4;
    out->user_sgpr_count = 12u;
}

void nvmtl_g05_get_ref_textured_ps(nvmtl_gfx11_ref_shader *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->dwords = k_g05_textured_ps_isa;
    out->ndw = (uint32_t)(sizeof(k_g05_textured_ps_isa) / sizeof(k_g05_textured_ps_isa[0]));
    out->exec_bytes = 104u;
    out->rsrc1 = NVMTL_G05_TEX_PS_RSRC1;
    out->rsrc2 = NVMTL_G05_TEX_PS_RSRC2;
    out->rsrc3 = NVMTL_G05_TEX_PS_RSRC3;
    out->rsrc4 = NVMTL_G05_TEX_PS_RSRC4;
    out->spi_ps_input_ena = NVMTL_S_0286CC_PERSP_CENTER_ENA(1u);
    out->spi_ps_input_addr = NVMTL_S_0286CC_PERSP_CENTER_ENA(1u);
    out->spi_shader_col_format = NVMTL_V_028714_SPI_SHADER_FP16_ABGR;
    out->user_sgpr_count = 12u;
}

/* ---- Helper Builders --------------------------------------------------------------------------------------------- */

nvmtl_gfx11_render_status nvmtl_g05_build_attr_ring_vdesc(uint64_t attr_ring_va, uint32_t attr_ring_bytes,
                                                          uint32_t num_params, uint32_t out_vdesc[4])
{
    if (!out_vdesc || num_params == 0u || num_params > 32u)
        return NVMTL_GFX11_RENDER_ERR_ARG;
    if (!is_valid_attr_ring(attr_ring_va, attr_ring_bytes))
        return NVMTL_GFX11_RENDER_ERR_ARG;

    /* Matches ac_build_attr_ring_descriptor(GFX11, has_desc_resource_level=false, va, size, stride=16*num_params)
     * in Mesa src/amd/common/ac_descriptors.c:907-927 + radv_nir_lower_abi.c:113-116. */
    const uint32_t stride = 16u * num_params;
    out_vdesc[0] = (uint32_t)(attr_ring_va & 0xFFFFFFFFull);
    out_vdesc[1] = (uint32_t)((attr_ring_va >> 32) & 0xFFFFu) |
                   NVMTL_GFX11_ATTR_V_STRIDE(stride) |
                   NVMTL_GFX11_ATTR_V_SWIZZLE_EN(3u); /* 16B swizzle */
    out_vdesc[2] = attr_ring_bytes;
    out_vdesc[3] = NVMTL_GFX11_ATTR_V_DST_SEL_XYZW |
                   NVMTL_GFX11_ATTR_V_FORMAT(NVMTL_GFX11_IMG_FMT_32_32_32_32_FLOAT) |
                   NVMTL_GFX11_ATTR_V_INDEX_STRIDE(2u) | /* 32 elements */
                   NVMTL_GFX11_ATTR_V_OOB_SELECT(0u);    /* STRUCTURED_WITH_OFFSET */
    return NVMTL_GFX11_RENDER_OK;
}

void nvmtl_g05_init_compositor_sampler(nvmtl_gfx11_sampler_desc *out, nvmtl_gfx11_sampler_filter filter)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->address_u = NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
    out->address_v = NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
    out->address_w = NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
    out->mag_filter = (uint32_t)filter;
    out->min_filter = (uint32_t)filter;
    out->mip_filter = NVMTL_GFX11_MIP_NONE;
    out->border_color = NVMTL_GFX11_BORDER_TRANS_BLACK;
    out->unnormalized_coords = 0;
    out->compare_enable = 0;
    out->max_anisotropy = 1u;
    out->min_lod = 0.0f;
    out->max_lod = 0.0f;
}

nvmtl_gfx11_render_status nvmtl_g05_validate_scissor(const nvmtl_g05_rect *scissor,
                                                     uint32_t rt_width, uint32_t rt_height)
{
    if (!scissor) return NVMTL_GFX11_RENDER_ERR_ARG;
    if (rt_width == 0u || rt_height == 0u ||
        rt_width > NVMTL_GFX11_RT_MAX_DIM || rt_height > NVMTL_GFX11_RT_MAX_DIM)
        return NVMTL_GFX11_RENDER_ERR_RT_DIM;
    if (scissor->width == 0u || scissor->height == 0u)
        return NVMTL_GFX11_RENDER_ERR_ARG;
    if ((uint64_t)scissor->x + (uint64_t)scissor->width > (uint64_t)rt_width)
        return NVMTL_GFX11_RENDER_ERR_ARG;
    if ((uint64_t)scissor->y + (uint64_t)scissor->height > (uint64_t)rt_height)
        return NVMTL_GFX11_RENDER_ERR_ARG;
    return NVMTL_GFX11_RENDER_OK;
}

static nvmtl_gfx11_render_status validate_rt_desc(const nvmtl_gfx11_rt_desc *rt)
{
    if (!rt) return NVMTL_GFX11_RENDER_ERR_ARG;
    if (!is_valid_gfx11_va(rt->gpu_va, NVMTL_GFX11_RT_BASE_ALIGN))
        return NVMTL_GFX11_RENDER_ERR_RT_VA;
    if (rt->width == 0u || rt->height == 0u ||
        rt->width > NVMTL_GFX11_RT_MAX_DIM || rt->height > NVMTL_GFX11_RT_MAX_DIM)
        return NVMTL_GFX11_RENDER_ERR_RT_DIM;
    if (rt->format != NVMTL_GFX11_RT_RGBA8_UNORM && rt->format != NVMTL_GFX11_RT_BGRA8_UNORM)
        return NVMTL_GFX11_RENDER_ERR_RT_FORMAT;
    if ((uint64_t)rt->pitch_bytes < (uint64_t)rt->width * 4ull ||
        (rt->pitch_bytes & (NVMTL_GFX11_RT_PITCH_ALIGN - 1u)) != 0u)
        return NVMTL_GFX11_RENDER_ERR_RT_PITCH;
    const uint32_t pitch_pixels = rt->pitch_bytes / 4u;
    if (pitch_pixels == 0u || pitch_pixels > NVMTL_GFX11_RT_MAX_DIM)
        return NVMTL_GFX11_RENDER_ERR_RT_PITCH;
    return NVMTL_GFX11_RENDER_OK;
}

static nvmtl_gfx11_render_status validate_layer(const nvmtl_g05_layer_desc *l,
                                                const nvmtl_gfx11_rt_desc *rt,
                                                int *needs_tex_ps, int *needs_solid_ps)
{
    if (!l || !rt) return NVMTL_GFX11_RENDER_ERR_ARG;
    if (l->kind != NVMTL_G05_LAYER_SOLID && l->kind != NVMTL_G05_LAYER_TEXTURED)
        return NVMTL_GFX11_RENDER_ERR_ARG;
    if (l->blend != NVMTL_GFX11_BLEND_OPAQUE &&
        l->blend != NVMTL_GFX11_BLEND_PREMUL_SRCOVER &&
        l->blend != NVMTL_GFX11_BLEND_SRC_ALPHA_OVER)
        return NVMTL_GFX11_RENDER_ERR_BLEND_MODE;

    if (!isfinite(l->dst_rect.x0) || !isfinite(l->dst_rect.y0) ||
        !isfinite(l->dst_rect.x1) || !isfinite(l->dst_rect.y1) ||
        l->dst_rect.x1 <= l->dst_rect.x0 || l->dst_rect.y1 <= l->dst_rect.y0)
        return NVMTL_GFX11_RENDER_ERR_DRAW;

    if (l->has_scissor != 0 && l->has_scissor != 1)
        return NVMTL_GFX11_RENDER_ERR_ARG;
    if (l->has_scissor) {
        nvmtl_gfx11_render_status st = nvmtl_g05_validate_scissor(&l->scissor_rect, rt->width, rt->height);
        if (st != NVMTL_GFX11_RENDER_OK) return st;
    }

    if (l->kind == NVMTL_G05_LAYER_SOLID) {
        for (int c = 0; c < 4; c++) {
            if (!isfinite(l->solid_rgba[c])) return NVMTL_GFX11_RENDER_ERR_ARG;
        }
        if (needs_solid_ps) *needs_solid_ps = 1;
    } else {
        if (!isfinite(l->uv_rect.u0) || !isfinite(l->uv_rect.v0) ||
            !isfinite(l->uv_rect.u1) || !isfinite(l->uv_rect.v1))
            return NVMTL_GFX11_RENDER_ERR_ARG;
        /* G0.5 textured quad compositor supports 2D SW_LINEAR RGBA8Unorm & BGRA8Unorm sources. */
        if (l->tex.format != NVMTL_GFX11_TEX_FMT_RGBA8_UNORM &&
            l->tex.format != NVMTL_GFX11_TEX_FMT_BGRA8_UNORM)
            return NVMTL_GFX11_RENDER_ERR_RT_FORMAT;
        uint32_t tmp_t[8], tmp_s[4];
        if (nvmtl_pm4_write_gfx11_tex2d_linear(&l->tex, tmp_t) != NVMTL_PM4_OK)
            return NVMTL_GFX11_RENDER_ERR_ARG;
        if (nvmtl_pm4_write_gfx11_sampler(&l->sampler, tmp_s) != NVMTL_PM4_OK)
            return NVMTL_GFX11_RENDER_ERR_ARG;
        if (needs_tex_ps) *needs_tex_ps = 1;
    }
    return NVMTL_GFX11_RENDER_OK;
}

/* ---- Individual PM4 Emitters ------------------------------------------------------------------------------------- */

nvmtl_gfx11_render_status nvmtl_g05_emit_attr_ring(nvmtl_gfx11_ib *ib, uint64_t attr_ring_va,
                                                   uint32_t attr_ring_bytes)
{
    if (!ib) return NVMTL_GFX11_RENDER_ERR_ARG;
    if (!is_valid_attr_ring(attr_ring_va, attr_ring_bytes))
        return NVMTL_GFX11_RENDER_ERR_ARG;

    /* Per radv_queue.c:618-626: wait for EOP idle via BOTTOM_OF_PIPE_TS PWS before changing
     * SPI_ATTRIBUTE_RING_BASE/SIZE, then emit the 4 consecutive UCONFIG registers (ac_cmdbuf_cp.c:303-309). */
    nvmtl_gfx11_render_status st = ib_reserve(ib, 8u + 8u + 6u);
    if (st != NVMTL_GFX11_RENDER_OK) return st;

    const uint32_t rel_w1 = NVMTL_GFX11_S_491_EVENT_TYPE(NVMTL_GFX11_V_028A90_BOTTOM_OF_PIPE_TS) |
                            NVMTL_GFX11_S_491_EVENT_INDEX(NVMTL_GFX11_V_491_END_OF_PIPE) |
                            NVMTL_GFX11_S_491_PWS_ENABLE(1u);
    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u));
    ib_push(ib, rel_w1);
    ib_push(ib, 0u);
    ib_push(ib, 0u);
    ib_push(ib, 0u);
    ib_push(ib, 0u);
    ib_push(ib, 0u);
    ib_push(ib, 0u);

    const uint32_t acq_w1 = NVMTL_GFX11_S_581B_PWS_STAGE_SEL(NVMTL_GFX11_V_581B_CP_ME) |
                            NVMTL_GFX11_S_581B_PWS_COUNTER_SEL(NVMTL_GFX11_V_581B_TS_SELECT) |
                            NVMTL_GFX11_S_581B_PWS_ENA2(1u) |
                            NVMTL_GFX11_S_581B_PWS_COUNT(0u);
    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_ACQUIRE_MEM, 7u));
    ib_push(ib, acq_w1);
    ib_push(ib, 0xFFFFFFFFu);
    ib_push(ib, 0x01FFFFFFu);
    ib_push(ib, 0u);
    ib_push(ib, 0u);
    ib_push(ib, NVMTL_GFX11_S_586B_PWS_ENA(1u));
    ib_push(ib, 0u);

    /* 1. GFX11 SPI_ATTRIBUTE_RING_BASE programs VA[47:16] = (uint32_t)(attr_ring_va >> 16)
     * (ac_cmdbuf_cp.c:306, matching GFX11 48-bit GPUVM address space where the 64 KiB-aligned
     * attribute ring BO lives in the high window 0xFFFF8000_xxxxxxxx -> BASE = 0x8000xxxx).
     * Never mask off bits [47:32], or VA = 0xFFFF800000000000 collapses to 0x00000000! */
    const uint32_t mem_size_64k_m1 = (attr_ring_bytes >> 16) - 1u;
    const uint32_t ring_regs[4] = {
        NVMTL_GFX11_SPI_GS_THROTTLE_CNTL1_VAL,
        NVMTL_GFX11_SPI_GS_THROTTLE_CNTL2_VAL,
        (uint32_t)(attr_ring_va >> 16),
        NVMTL_S_03111C_MEM_SIZE(mem_size_64k_m1) |
            NVMTL_S_03111C_BIG_PAGE(0u) |
            NVMTL_S_03111C_L1_POLICY(1u),
    };
    return emit_ucfg_reg_seq(ib, NVMTL_R_031110_SPI_GS_THROTTLE_CNTL1, ring_regs, 4u);
}

nvmtl_gfx11_render_status nvmtl_g05_emit_tex_cache_inv(nvmtl_gfx11_ib *ib)
{
    /* GFX11 ACQUIRE_MEM (ac_cmdbuf_cp.c:412-429, ac_barrier.c:82-122):
     * Invalidate I$ (GLI_ALL), K$ (GLK_INV), VMEM/Texture L0 (GLV_INV), GL1 (GL1_INV),
     * GL2 (GL2_INV | GL2_WB), and metadata cache (GLM_INV | GLM_WB) in CP_ME before sampling. */
    nvmtl_gfx11_render_status st = ib_reserve(ib, 8u);
    if (st != NVMTL_GFX11_RENDER_OK) return st;

    const uint32_t gcr_cntl = NVMTL_GFX11_S_587_GLI_INV(NVMTL_GFX11_V_587_GLI_ALL) |
                              NVMTL_GFX11_S_587_GLM_WB(1u) |
                              NVMTL_GFX11_S_587_GLM_INV(1u) |
                              NVMTL_GFX11_S_587_GLK_INV(1u) |
                              NVMTL_GFX11_S_587_GLV_INV(1u) |
                              NVMTL_GFX11_S_587_GL1_INV(1u) |
                              NVMTL_GFX11_S_587_GL2_INV(1u) |
                              NVMTL_GFX11_S_587_GL2_WB(1u) |
                              NVMTL_GFX11_S_587_SEQ(NVMTL_GFX11_V_587_SEQ_FORWARD);

    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_ACQUIRE_MEM, 7u));
    ib_push(ib, NVMTL_GFX11_S_581A_ENGINE_SEL(NVMTL_GFX11_V_581A_MICRO_ENGINE));
    ib_push(ib, 0xFFFFFFFFu); /* CP_COHER_SIZE */
    ib_push(ib, 0x00FFFFFFu); /* CP_COHER_SIZE_HI (GFX11 IP_GFX) */
    ib_push(ib, 0u);          /* CP_COHER_BASE */
    ib_push(ib, 0u);          /* CP_COHER_BASE_HI */
    ib_push(ib, 0x0000000Au); /* POLL_INTERVAL */
    ib_push(ib, gcr_cntl);    /* GCR_CNTL */
    return NVMTL_GFX11_RENDER_OK;
}

nvmtl_gfx11_render_status nvmtl_g05_emit_scissor(nvmtl_gfx11_ib *ib, const nvmtl_g05_rect *scissor,
                                                 uint32_t rt_width, uint32_t rt_height)
{
    nvmtl_gfx11_render_status st = nvmtl_g05_validate_scissor(scissor, rt_width, rt_height);
    if (st != NVMTL_GFX11_RENDER_OK) return st;

    const uint32_t tl = NVMTL_GFX11_SCISSOR_TL(scissor->x, scissor->y);
    const uint32_t br = NVMTL_GFX11_SCISSOR_BR(scissor->x + scissor->width,
                                               scissor->y + scissor->height);
    const uint32_t pair[2] = { tl, br };

    /* Program all three scissor stages consistently (WINDOW, GENERIC, VPORT_0) so clipping is
     * enforced unconditionally across GFX11 PA_SC. */
    if ((st = emit_ctx_reg_seq(ib, NVMTL_R_028204_PA_SC_WINDOW_SCISSOR_TL, pair, 2u)) != NVMTL_GFX11_RENDER_OK)
        return st;
    if ((st = emit_ctx_reg_seq(ib, NVMTL_R_028240_PA_SC_GENERIC_SCISSOR_TL, pair, 2u)) != NVMTL_GFX11_RENDER_OK)
        return st;
    return emit_ctx_reg_seq(ib, NVMTL_R_028250_PA_SC_VPORT_SCISSOR_0_TL, pair, 2u);
}

nvmtl_gfx11_render_status nvmtl_g05_emit_blend_state(nvmtl_gfx11_ib *ib, nvmtl_gfx11_blend_mode blend)
{
    uint32_t cb_blend0 = 0u;
    uint32_t sx_mrt0_blend_opt = 0u;

    switch (blend) {
    case NVMTL_GFX11_BLEND_OPAQUE:
        cb_blend0 = 0u;
        sx_mrt0_blend_opt = NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_BLEND_DISABLED) |
                            NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_BLEND_DISABLED);
        break;
    case NVMTL_GFX11_BLEND_PREMUL_SRCOVER:
        cb_blend0 = NVMTL_S_028780_COLOR_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
                    NVMTL_S_028780_COLOR_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                    NVMTL_S_028780_COLOR_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
                    NVMTL_S_028780_ALPHA_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
                    NVMTL_S_028780_ALPHA_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                    NVMTL_S_028780_ALPHA_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
                    NVMTL_S_028780_SEPARATE_ALPHA_BLEND(1u) |
                    NVMTL_S_028780_ENABLE(1u);
        sx_mrt0_blend_opt = NVMTL_S_028760_COLOR_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                            NVMTL_S_028760_COLOR_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
                            NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD) |
                            NVMTL_S_028760_ALPHA_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                            NVMTL_S_028760_ALPHA_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
                            NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD);
        break;
    case NVMTL_GFX11_BLEND_SRC_ALPHA_OVER:
        cb_blend0 = NVMTL_S_028780_COLOR_SRCBLEND(NVMTL_V_028780_BLEND_SRC_ALPHA) |
                    NVMTL_S_028780_COLOR_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                    NVMTL_S_028780_COLOR_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
                    NVMTL_S_028780_ALPHA_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
                    NVMTL_S_028780_ALPHA_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                    NVMTL_S_028780_ALPHA_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
                    NVMTL_S_028780_SEPARATE_ALPHA_BLEND(1u) |
                    NVMTL_S_028780_ENABLE(1u);
        sx_mrt0_blend_opt = NVMTL_S_028760_COLOR_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A1_IGNORE_A0) |
                            NVMTL_S_028760_COLOR_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
                            NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD) |
                            NVMTL_S_028760_ALPHA_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                            NVMTL_S_028760_ALPHA_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
                            NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD);
        break;
    default:
        return NVMTL_GFX11_RENDER_ERR_BLEND_MODE;
    }

    nvmtl_gfx11_render_status st = emit_ctx_reg(ib, NVMTL_R_028780_CB_BLEND0_CONTROL, cb_blend0);
    if (st != NVMTL_GFX11_RENDER_OK) return st;
    return emit_ctx_reg(ib, NVMTL_R_028760_SX_MRT0_BLEND_OPT, sx_mrt0_blend_opt);
}

nvmtl_gfx11_render_status nvmtl_g05_emit_pass_flush(nvmtl_gfx11_ib *ib)
{
    /* 2 (VGT_FLUSH) + 2 (FLUSH_AND_INV_CB_META) + 8 (RELEASE_MEM PWS) + 8 (ACQUIRE_MEM PWS) = 20 dwords */
    nvmtl_gfx11_render_status st = ib_reserve(ib, 20u);
    if (st != NVMTL_GFX11_RENDER_OK) return st;

    /* 1. VGT_FLUSH (EVENT_INDEX=0) for clean geometry teardown */
    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_EVENT_WRITE, 1u));
    ib_push(ib, NVMTL_GFX11_EVENT_TYPE(NVMTL_GFX11_V_028A90_VGT_FLUSH) |
                NVMTL_GFX11_EVENT_INDEX(0u));

    /* 2. FLUSH_AND_INV_CB_META (EVENT_INDEX=0) */
    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_EVENT_WRITE, 1u));
    ib_push(ib, NVMTL_GFX11_EVENT_TYPE(NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_META) |
                NVMTL_GFX11_EVENT_INDEX(0u));

    /* 3. RELEASE_MEM (PWS): FLUSH_AND_INV_CB_DATA_TS + GLM WB/INV + GLV/GL1 INV + GL2 WB/INV + SEQ=FWD + PWS */
    const uint32_t rel_w1 = NVMTL_GFX11_S_491_EVENT_TYPE(NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_DATA_TS) |
                            NVMTL_GFX11_S_491_EVENT_INDEX(NVMTL_GFX11_V_491_END_OF_PIPE) |
                            NVMTL_GFX11_S_491_GLM_WB(1u) |
                            NVMTL_GFX11_S_491_GLM_INV(1u) |
                            NVMTL_GFX11_S_491_GLV_INV(1u) |
                            NVMTL_GFX11_S_491_GL1_INV(1u) |
                            NVMTL_GFX11_S_491_GL2_INV(1u) |
                            NVMTL_GFX11_S_491_GL2_WB(1u) |
                            NVMTL_GFX11_S_491_SEQ(NVMTL_GFX11_V_491_SEQ_FORWARD) |
                            NVMTL_GFX11_S_491_PWS_ENABLE(1u);
    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u));
    ib_push(ib, rel_w1);
    ib_push(ib, 0u);
    ib_push(ib, 0u);
    ib_push(ib, 0u);
    ib_push(ib, 0u);
    ib_push(ib, 0u);
    ib_push(ib, 0u);

    /* 4. ACQUIRE_MEM (PWS): wait in CP_ME for last TS event */
    const uint32_t acq_w1 = NVMTL_GFX11_S_581B_PWS_STAGE_SEL(NVMTL_GFX11_V_581B_CP_ME) |
                            NVMTL_GFX11_S_581B_PWS_COUNTER_SEL(NVMTL_GFX11_V_581B_TS_SELECT) |
                            NVMTL_GFX11_S_581B_PWS_ENA2(1u) |
                            NVMTL_GFX11_S_581B_PWS_COUNT(0u);
    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_ACQUIRE_MEM, 7u));
    ib_push(ib, acq_w1);
    ib_push(ib, 0xFFFFFFFFu);
    ib_push(ib, 0x01FFFFFFu);
    ib_push(ib, 0u);
    ib_push(ib, 0u);
    ib_push(ib, NVMTL_GFX11_S_586B_PWS_ENA(1u));
    ib_push(ib, 0u);

    return NVMTL_GFX11_RENDER_OK;
}

/* ---- Internal stage binders for G0.5 (supporting param_exports=1 and num_interp=1) ------------------------------- */

static nvmtl_gfx11_render_status emit_g05_ngg_vs_pipeline(nvmtl_gfx11_ib *ib,
                                                          uint64_t quad_vs_isa_va,
                                                          const nvmtl_gfx11_ref_shader *vs_ref,
                                                          uint32_t param_exports)
{
    nvmtl_gfx11_render_status st;
    if (!is_valid_gfx11_va(quad_vs_isa_va, NVMTL_GFX11_ISA_ALIGN))
        return NVMTL_GFX11_RENDER_ERR_SHADER_VA;

    const uint32_t pgm_es[2] = {
        (uint32_t)(quad_vs_isa_va >> 8),
        (uint32_t)((quad_vs_isa_va >> 40) & 0xFFu),
    };
    if ((st = emit_sh_reg_seq(ib, NVMTL_R_00B320_SPI_SHADER_PGM_LO_ES, pgm_es, 2u)) != NVMTL_GFX11_RENDER_OK) return st;

    const uint32_t rsrc12[2] = { vs_ref->rsrc1, vs_ref->rsrc2 };
    if ((st = emit_sh_reg_seq(ib, NVMTL_R_00B228_SPI_SHADER_PGM_RSRC1_GS, rsrc12, 2u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_sh_reg(ib, NVMTL_R_00B21C_SPI_SHADER_PGM_RSRC3_GS, vs_ref->rsrc3)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_sh_reg(ib, NVMTL_R_00B204_SPI_SHADER_PGM_RSRC4_GS, vs_ref->rsrc4)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_sh_reg(ib, NVMTL_R_00B200_SPI_SHADER_PGM_CHKSUM_GS, 0u)) != NVMTL_GFX11_RENDER_OK) return st;

    if ((st = emit_ctx_reg(ib, NVMTL_R_02881C_PA_CL_VS_OUT_CNTL, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028B90_VGT_GS_INSTANCE_CNT, NVMTL_S_028B90_CNT(1u))) != NVMTL_GFX11_RENDER_OK)
        return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028A84_VGT_PRIMITIVEID_EN, 0u)) != NVMTL_GFX11_RENDER_OK) return st;

    const uint32_t idx_pos[2] = {
        NVMTL_S_028708_IDX0_EXPORT_FORMAT(NVMTL_V_028708_SPI_SHADER_1COMP),
        NVMTL_S_02870C_POS0_EXPORT_FORMAT(NVMTL_V_02870C_SPI_SHADER_4COMP),
    };
    if ((st = emit_ctx_reg_seq(ib, NVMTL_R_028708_SPI_SHADER_IDX_FORMAT, idx_pos, 2u)) != NVMTL_GFX11_RENDER_OK)
        return st;

    /* SPI_VS_OUT_CONFIG (radv_shader.c:1875-1878):
     *   num_params = max(param_exports, 1), VS_EXPORT_COUNT = num_params - 1,
     *   NO_PC_EXPORT = (param_exports == 0) ? 1 : 0. */
    const uint32_t vs_out_cfg = NVMTL_S_0286C4_VS_EXPORT_COUNT(param_exports > 0u ? (param_exports - 1u) : 0u) |
                                NVMTL_S_0286C4_NO_PC_EXPORT(param_exports == 0u ? 1u : 0u);
    if ((st = emit_ctx_reg(ib, NVMTL_R_0286C4_SPI_VS_OUT_CONFIG, vs_out_cfg)) != NVMTL_GFX11_RENDER_OK)
        return st;

    if ((st = emit_ctx_reg(ib, NVMTL_R_0287FC_GE_MAX_OUTPUT_PER_SUBGROUP,
                           NVMTL_S_0287FC_MAX_VERTS_PER_SUBGROUP(128u))) != NVMTL_GFX11_RENDER_OK)
        return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028B4C_GE_NGG_SUBGRP_CNTL,
                           NVMTL_S_028B4C_PRIM_AMP_FACTOR(1u) | NVMTL_S_028B4C_THDS_PER_SUBGRP(0u))) != NVMTL_GFX11_RENDER_OK)
        return st;

    const uint32_t vgt_stages = NVMTL_S_028B54_ES_EN(NVMTL_V_028B54_ES_STAGE_REAL) |
                                NVMTL_S_028B54_PRIMGEN_EN(1u) |
                                NVMTL_S_028B54_MAX_PRIMGRP_IN_WAVE(2u) |
                                NVMTL_S_028B54_GS_W32_EN(1u) |
                                NVMTL_S_028B54_PRIMGEN_PASSTHRU_EN(1u) |
                                NVMTL_S_028B54_PRIMGEN_PASSTHRU_NO_MSG(1u);
    if ((st = emit_ctx_reg(ib, NVMTL_R_028B54_VGT_SHADER_STAGES_EN, vgt_stages)) != NVMTL_GFX11_RENDER_OK) return st;

    const uint32_t ge_cntl = NVMTL_S_03096C_PRIMS_PER_SUBGRP(128u) |
                             NVMTL_S_03096C_VERTS_PER_SUBGRP(128u) |
                             NVMTL_S_03096C_PRIM_GRP_SIZE_GFX11(252u);
    if ((st = emit_ucfg_reg(ib, NVMTL_R_03096C_GE_CNTL, ge_cntl)) != NVMTL_GFX11_RENDER_OK) return st;

    const uint32_t ge_pc_alloc = NVMTL_S_030980_OVERSUB_EN(1u) | NVMTL_S_030980_NUM_PC_LINES(255u);
    return emit_ucfg_reg(ib, NVMTL_R_030980_GE_PC_ALLOC, ge_pc_alloc);
}

static nvmtl_gfx11_render_status emit_g05_ps_pipeline(nvmtl_gfx11_ib *ib,
                                                      uint64_t ps_isa_va,
                                                      const nvmtl_gfx11_ref_shader *ps_ref,
                                                      uint32_t num_interp)
{
    nvmtl_gfx11_render_status st;
    if (!is_valid_gfx11_va(ps_isa_va, NVMTL_GFX11_ISA_ALIGN))
        return NVMTL_GFX11_RENDER_ERR_SHADER_VA;

    const uint32_t ps_pgm[4] = {
        (uint32_t)(ps_isa_va >> 8),
        (uint32_t)((ps_isa_va >> 40) & 0xFFu),
        ps_ref->rsrc1,
        ps_ref->rsrc2,
    };
    if ((st = emit_sh_reg_seq(ib, NVMTL_R_00B020_SPI_SHADER_PGM_LO_PS, ps_pgm, 4u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_sh_reg(ib, NVMTL_R_00B01C_SPI_SHADER_PGM_RSRC3_PS, ps_ref->rsrc3)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_sh_reg(ib, NVMTL_R_00B004_SPI_SHADER_PGM_RSRC4_PS, ps_ref->rsrc4)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_sh_reg(ib, NVMTL_R_00B018_SPI_SHADER_PGM_CHKSUM_PS, 0u)) != NVMTL_GFX11_RENDER_OK) return st;

    const uint32_t ps_in_ena_addr[2] = { ps_ref->spi_ps_input_ena, ps_ref->spi_ps_input_addr };
    if ((st = emit_ctx_reg_seq(ib, NVMTL_R_0286CC_SPI_PS_INPUT_ENA, ps_in_ena_addr, 2u)) != NVMTL_GFX11_RENDER_OK)
        return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_0286D8_SPI_PS_IN_CONTROL,
                           NVMTL_S_0286D8_NUM_INTERP(num_interp) | NVMTL_S_0286D8_PS_W32_EN(1u))) != NVMTL_GFX11_RENDER_OK)
        return st;

    if (num_interp > 0u) {
        /* attr0 = param 0 (smooth perspective interpolation of UV, OFFSET=0, FLAT_SHADE=0) */
        if ((st = emit_ctx_reg(ib, NVMTL_R_028644_SPI_PS_INPUT_CNTL_0,
                               NVMTL_S_028644_OFFSET(0u) | NVMTL_S_028644_FLAT_SHADE(0u))) != NVMTL_GFX11_RENDER_OK)
            return st;
    }

    const uint32_t z_col[2] = { 0u, ps_ref->spi_shader_col_format };
    return emit_ctx_reg_seq(ib, NVMTL_R_028710_SPI_SHADER_Z_FORMAT, z_col, 2u);
}

/* ---- Full G0.5 Multi-Layer Compositor Pass Encoder --------------------------------------------------------------- */

nvmtl_gfx11_render_status nvmtl_g05_encode_pass_ib(nvmtl_gfx11_ib *ib, const nvmtl_g05_pass_desc *pass)
{
    if (!ib || !pass || !pass->layers || pass->layer_count == 0u || pass->layer_count > NVMTL_G05_MAX_LAYERS)
        return NVMTL_GFX11_RENDER_ERR_ARG;

    nvmtl_gfx11_render_status st = validate_rt_desc(&pass->rt);
    if (st != NVMTL_GFX11_RENDER_OK) return st;

    if (!is_valid_attr_ring(pass->attr_ring_va, pass->attr_ring_bytes))
        return NVMTL_GFX11_RENDER_ERR_ARG;
    if (!is_valid_gfx11_va(pass->quad_vs_isa_va, NVMTL_GFX11_ISA_ALIGN))
        return NVMTL_GFX11_RENDER_ERR_SHADER_VA;

    int needs_tex_ps = 0, needs_solid_ps = 0;
    for (uint32_t i = 0u; i < pass->layer_count; i++) {
        st = validate_layer(&pass->layers[i], &pass->rt, &needs_tex_ps, &needs_solid_ps);
        if (st != NVMTL_GFX11_RENDER_OK) return st;
    }
    if (needs_tex_ps && !is_valid_gfx11_va(pass->textured_ps_isa_va, NVMTL_GFX11_ISA_ALIGN))
        return NVMTL_GFX11_RENDER_ERR_SHADER_VA;
    if (needs_solid_ps && !is_valid_gfx11_va(pass->solid_ps_isa_va, NVMTL_GFX11_ISA_ALIGN))
        return NVMTL_GFX11_RENDER_ERR_SHADER_VA;

    uint32_t attr_vdesc[4];
    st = nvmtl_g05_build_attr_ring_vdesc(pass->attr_ring_va, pass->attr_ring_bytes, 1u, attr_vdesc);
    if (st != NVMTL_GFX11_RENDER_OK) return st;

    nvmtl_gfx11_ref_shader vs_ref, tex_ps_ref, solid_ps_ref;
    nvmtl_g05_get_ref_quad_ngg_vs(&vs_ref);
    nvmtl_g05_get_ref_textured_ps(&tex_ps_ref);
    nvmtl_gfx11_get_ref_solid_ps(&solid_ps_ref);

    const size_t saved_ndw = ib->ndw;

    /* 1. GFX11 IP_GFX Preamble + Attribute Ring setup + Pre-draw texture/L1/L2/I$/K$ cache invalidation. */
    if ((st = nvmtl_gfx11_emit_preamble(ib)) != NVMTL_GFX11_RENDER_OK) goto fail;
    if ((st = nvmtl_g05_emit_attr_ring(ib, pass->attr_ring_va, pass->attr_ring_bytes)) != NVMTL_GFX11_RENDER_OK)
        goto fail;
    if ((st = nvmtl_g05_emit_tex_cache_inv(ib)) != NVMTL_GFX11_RENDER_OK) goto fail;

    /* 2. Viewport & initial full-RT CB0 binding (blend state updated per layer). */
    if ((st = nvmtl_gfx11_emit_viewport_scissor(ib, pass->rt.width, pass->rt.height)) != NVMTL_GFX11_RENDER_OK)
        goto fail;
    if ((st = nvmtl_gfx11_emit_cb0(ib, &pass->rt, pass->layers[0].blend,
                                   NVMTL_V_028714_SPI_SHADER_FP16_ABGR)) != NVMTL_GFX11_RENDER_OK)
        goto fail;

    /* 3. Bind G0.5 NGG-VS pipeline once (exports POS0 + attr0 UV to GFX11 attribute ring). */
    if ((st = emit_g05_ngg_vs_pipeline(ib, pass->quad_vs_isa_va, &vs_ref, 1u)) != NVMTL_GFX11_RENDER_OK)
        goto fail;

    /* 4. Emit per-layer state (blend, scissor, PS shader/user-data, GS user-data) and 6-vertex quad draw. */
    nvmtl_g05_layer_kind bound_ps_kind = (nvmtl_g05_layer_kind)0;
    const float inv_w = 2.0f / (float)pass->rt.width;
    const float inv_h = 2.0f / (float)pass->rt.height;

    for (uint32_t i = 0u; i < pass->layer_count; i++) {
        const nvmtl_g05_layer_desc *l = &pass->layers[i];

        /* Per-layer blend state (always emit explicitly so validator & hardware state stay unambiguous). */
        if ((st = nvmtl_g05_emit_blend_state(ib, l->blend)) != NVMTL_GFX11_RENDER_OK) goto fail;

        /* Per-layer scissor rect (explicit scissor or reset to full RT bounds). */
        nvmtl_g05_rect sc;
        if (l->has_scissor) {
            sc = l->scissor_rect;
        } else {
            sc.x = 0u;
            sc.y = 0u;
            sc.width = pass->rt.width;
            sc.height = pass->rt.height;
        }
        if ((st = nvmtl_g05_emit_scissor(ib, &sc, pass->rt.width, pass->rt.height)) != NVMTL_GFX11_RENDER_OK)
            goto fail;

        /* Convert pixel-space destination rect [0..W]x[0..H] to clip-space NDC [-1..1]x[-1..1].
         * Matches viewport XSCALE=W/2, XOFFSET=W/2, YSCALE=H/2, YOFFSET=H/2 (top-left origin). */
        const float ndc_x0 = l->dst_rect.x0 * inv_w - 1.0f;
        const float ndc_y0 = l->dst_rect.y0 * inv_h - 1.0f;
        const float ndc_x1 = l->dst_rect.x1 * inv_w - 1.0f;
        const float ndc_y1 = l->dst_rect.y1 * inv_h - 1.0f;

        const uint32_t gs_user_data[12] = {
            f32_to_u32(ndc_x0),
            f32_to_u32(ndc_y0),
            f32_to_u32(ndc_x1),
            f32_to_u32(ndc_y1),
            f32_to_u32(l->kind == NVMTL_G05_LAYER_TEXTURED ? l->uv_rect.u0 : 0.0f),
            f32_to_u32(l->kind == NVMTL_G05_LAYER_TEXTURED ? l->uv_rect.v0 : 0.0f),
            f32_to_u32(l->kind == NVMTL_G05_LAYER_TEXTURED ? l->uv_rect.u1 : 1.0f),
            f32_to_u32(l->kind == NVMTL_G05_LAYER_TEXTURED ? l->uv_rect.v1 : 1.0f),
            attr_vdesc[0],
            attr_vdesc[1],
            attr_vdesc[2],
            attr_vdesc[3],
        };
        if ((st = emit_sh_reg_seq(ib, NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0,
                                  gs_user_data, 12u)) != NVMTL_GFX11_RENDER_OK)
            goto fail;

        if (l->kind == NVMTL_G05_LAYER_TEXTURED) {
            if (bound_ps_kind != NVMTL_G05_LAYER_TEXTURED) {
                if ((st = emit_g05_ps_pipeline(ib, pass->textured_ps_isa_va, &tex_ps_ref, 1u)) != NVMTL_GFX11_RENDER_OK)
                    goto fail;
                bound_ps_kind = NVMTL_G05_LAYER_TEXTURED;
            }
            uint32_t ps_ud[12];
            if (nvmtl_pm4_write_gfx11_tex2d_linear(&l->tex, &ps_ud[0]) != NVMTL_PM4_OK) {
                st = NVMTL_GFX11_RENDER_ERR_ARG;
                goto fail;
            }
            if (nvmtl_pm4_write_gfx11_sampler(&l->sampler, &ps_ud[8]) != NVMTL_PM4_OK) {
                st = NVMTL_GFX11_RENDER_ERR_ARG;
                goto fail;
            }
            if ((st = emit_sh_reg_seq(ib, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0,
                                      ps_ud, 12u)) != NVMTL_GFX11_RENDER_OK)
                goto fail;
        } else {
            if (bound_ps_kind != NVMTL_G05_LAYER_SOLID) {
                if ((st = emit_g05_ps_pipeline(ib, pass->solid_ps_isa_va, &solid_ps_ref, 0u)) != NVMTL_GFX11_RENDER_OK)
                    goto fail;
                bound_ps_kind = NVMTL_G05_LAYER_SOLID;
            }
            const uint32_t ps_ud[4] = {
                f32_to_u32(l->solid_rgba[0]),
                f32_to_u32(l->solid_rgba[1]),
                f32_to_u32(l->solid_rgba[2]),
                f32_to_u32(l->solid_rgba[3]),
            };
            if ((st = emit_sh_reg_seq(ib, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0,
                                      ps_ud, 4u)) != NVMTL_GFX11_RENDER_OK)
                goto fail;
        }

        /* Draw 6 vertices (2 triangles covering dst_rect) via DI_PT_TRILIST */
        if ((st = nvmtl_gfx11_emit_draw_auto(ib, NVMTL_V_008958_DI_PT_TRILIST, 6u, 1u)) != NVMTL_GFX11_RENDER_OK)
            goto fail;
    }

    /* 5. Post-pass flush & teardown so CPU readback sees final blended pixels with zero stale cache. */
    if ((st = nvmtl_g05_emit_pass_flush(ib)) != NVMTL_GFX11_RENDER_OK) goto fail;

    return NVMTL_GFX11_RENDER_OK;

fail:
    ib->ndw = saved_ndw;
    return st;
}

/* ---- Strict Fail-Closed G0.5 CP Packet-Walk Validator ------------------------------------------------------------ */

static nvmtl_gfx11_render_status fail_g05(nvmtl_g05_validate_info *info, uint32_t dw, const char *reason)
{
    info->base.first_bad_dw = dw;
    info->base.error_reason = reason;
    return NVMTL_GFX11_RENDER_ERR_VALIDATE;
}

nvmtl_gfx11_render_status nvmtl_g05_validate_pass_ib(const uint32_t *ib, size_t ndw,
                                                     int expect_textured,
                                                     nvmtl_g05_validate_info *info_out)
{
    nvmtl_g05_validate_info local;
    memset(&local, 0, sizeof local);
    nvmtl_g05_validate_info *info = info_out ? info_out : &local;
    memset(info, 0, sizeof *info);

    /* First run the strict base GFX11 IP_GFX validator (verifies packet bounds, no compute/MEC,
     * no legacy VS, CB0, NGG-VS, PS, draw ordering, and post-draw CB+GL2 flush). */
    nvmtl_gfx11_render_status st = nvmtl_pm4_gfx11_render_validate_ib(ib, ndw, &info->base);
    if (st != NVMTL_GFX11_RENDER_OK)
        return st;

    /* Second pass: verify G0.5-specific compositor registers, attribute ring, cache inv, and teardown. */
    int saw_draw_yet = 0;
    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t count_field = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload_dw = (op == NVMTL_GFX11_PKT3_NOP && count_field == 0x3FFFu) ? 0u : (count_field + 1u);

        switch (op) {
        case NVMTL_GFX11_PKT3_SET_CONTEXT_REG: {
            const uint32_t reg_idx = ib[pos + 1u] & 0xFFFFu;
            const uint32_t nvals = payload_dw - 1u;
            const uint32_t base_reg = NVMTL_GFX11_CONTEXT_REG_BASE + (reg_idx << 2);
            for (uint32_t i = 0u; i < nvals; i++) {
                const uint32_t r = base_reg + i * 4u;
                const uint32_t v = ib[pos + 2u + i];
                if (r == NVMTL_R_028644_SPI_PS_INPUT_CNTL_0) {
                    info->ps_input_cntl_writes++;
                    info->saw_ps_input_cntl0 = 1;
                } else if (r == NVMTL_R_0286C4_SPI_VS_OUT_CONFIG) {
                    if ((v & NVMTL_S_0286C4_NO_PC_EXPORT(1u)) == 0u)
                        info->saw_vs_param_export = 1;
                } else if (r == NVMTL_R_0286D8_SPI_PS_IN_CONTROL) {
                    if ((v & 0x3Fu) >= 1u)
                        info->saw_ps_num_interp = 1;
                } else if (r == NVMTL_R_028204_PA_SC_WINDOW_SCISSOR_TL ||
                           r == NVMTL_R_028208_PA_SC_WINDOW_SCISSOR_BR ||
                           r == NVMTL_R_028240_PA_SC_GENERIC_SCISSOR_TL ||
                           r == NVMTL_R_028244_PA_SC_GENERIC_SCISSOR_BR ||
                           r == NVMTL_R_028250_PA_SC_VPORT_SCISSOR_0_TL ||
                           r == NVMTL_R_028254_PA_SC_VPORT_SCISSOR_0_BR) {
                    info->scissor_writes++;
                } else if (r == NVMTL_R_028780_CB_BLEND0_CONTROL) {
                    info->blend_writes++;
                } else if (r == NVMTL_R_0283D0_PA_SC_VRS_OVERRIDE_CNTL) {
                    if (!saw_draw_yet) {
                        /* Must disable VRS override & VRS surface (PASSTHRU + 1x1 + VRS_SURFACE_ENABLE=0 -> 0)
                         * so textured draws never inherit RADV's 2x2 flat-shading VRS override. */
                        if (v != 0u)
                            return fail_g05(info, (uint32_t)pos,
                                            "PA_SC_VRS_OVERRIDE_CNTL non-zero (must disable coarse VRS override)");
                        info->saw_vrs_override_1x1 = 1;
                    }
                }
            }
            break;
        }
        case NVMTL_GFX11_PKT3_SET_SH_REG: {
            const uint32_t reg_idx = ib[pos + 1u] & 0xFFFFu;
            const uint32_t nvals = payload_dw - 1u;
            const uint32_t base_reg = NVMTL_GFX11_SH_REG_BASE + (reg_idx << 2);
            for (uint32_t i = 0u; i < nvals; i++) {
                const uint32_t r = base_reg + i * 4u;
                if (r >= NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 &&
                    r < NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 16u * 4u)
                    info->ps_user_data_writes++;
                else if (r >= NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 &&
                         r < NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 16u * 4u)
                    info->gs_user_data_writes++;
            }
            break;
        }
        case NVMTL_GFX11_PKT3_SET_UCONFIG_REG:
        case NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX: {
            const uint32_t reg_idx = ib[pos + 1u] & 0xFFFFu;
            const uint32_t nvals = payload_dw - 1u;
            const uint32_t base_reg = NVMTL_GFX11_UCONFIG_REG_BASE + (reg_idx << 2);
            for (uint32_t i = 0u; i < nvals; i++) {
                const uint32_t r = base_reg + i * 4u;
                const uint32_t v = ib[pos + 2u + i];
                if (r >= NVMTL_R_031110_SPI_GS_THROTTLE_CNTL1 &&
                    r <= NVMTL_R_03111C_SPI_ATTRIBUTE_RING_SIZE) {
                    info->attr_ring_writes++;
                    if (r == NVMTL_R_031118_SPI_ATTRIBUTE_RING_BASE) {
                        if (saw_draw_yet)
                            return fail_g05(info, (uint32_t)pos, "SPI_ATTRIBUTE_RING_BASE written after draw");
                        /* Must carry VA[47:16] in the high GPUVM window (bits [31:16] == 0x8000,
                         * matching PhxBringup address32_hi = 0xFFFF8000 >> 0 & 0xFFFF). */
                        if (v == 0u || ((v >> 16) != (NVMTL_PM4_DESC_PTR_HIGH & 0xFFFFu)))
                            return fail_g05(info, (uint32_t)pos,
                                            "SPI_ATTRIBUTE_RING_BASE missing high-window VA[47:16] (0x8000xxxx)");
                        info->saw_attr_ring_base = 1;
                    } else if (r == NVMTL_R_03111C_SPI_ATTRIBUTE_RING_SIZE) {
                        if (saw_draw_yet)
                            return fail_g05(info, (uint32_t)pos, "SPI_ATTRIBUTE_RING_SIZE written after draw");
                        if ((v & NVMTL_S_03111C_L1_POLICY(3u)) != 0u) info->saw_attr_ring_size = 1;
                    }
                } else if (r == NVMTL_R_03098C_GE_VRS_RATE) {
                    if (!saw_draw_yet) {
                        if (v != 0u)
                            return fail_g05(info, (uint32_t)pos,
                                            "GE_VRS_RATE non-zero (must program 1x1 per-draw VRS rate)");
                        info->saw_ge_vrs_rate_1x1 = 1;
                    }
                }
            }
            break;
        }
        case NVMTL_GFX11_PKT3_ACQUIRE_MEM: {
            const uint32_t gcr = ib[pos + 7u];
            if (!saw_draw_yet) {
                const uint32_t req = NVMTL_GFX11_S_587_GLV_INV(1u) |
                                     NVMTL_GFX11_S_587_GL1_INV(1u) |
                                     NVMTL_GFX11_S_587_GL2_INV(1u);
                if ((gcr & req) == req) {
                    info->pre_draw_tex_inv_count++;
                    info->saw_pre_draw_tex_inv = 1;
                }
            }
            break;
        }
        case NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO:
            saw_draw_yet = 1;
            break;
        case NVMTL_GFX11_PKT3_EVENT_WRITE: {
            const uint32_t ev = ib[pos + 1u] & 0x3Fu;
            if (saw_draw_yet && ev == NVMTL_GFX11_V_028A90_VGT_FLUSH) {
                info->vgt_flush_count++;
                info->saw_vgt_flush = 1;
            }
            break;
        }
        default:
            break;
        }

        pos += 1u + (size_t)payload_dw;
    }

    if (!info->saw_pre_draw_tex_inv)
        return fail_g05(info, (uint32_t)ndw, "G0.5 IB missing pre-draw ACQUIRE_MEM texture/L1/L2 invalidation");
    if (!info->saw_vrs_override_1x1 || !info->saw_ge_vrs_rate_1x1)
        return fail_g05(info, (uint32_t)ndw,
                        "G0.5 IB missing pre-draw VRS 1x1 reset (PA_SC_VRS_OVERRIDE_CNTL / GE_VRS_RATE)");
    if (!info->saw_vgt_flush)
        return fail_g05(info, (uint32_t)ndw, "G0.5 IB missing post-draw VGT_FLUSH teardown event");

    if (expect_textured) {
        if (!info->saw_attr_ring_base || !info->saw_attr_ring_size)
            return fail_g05(info, (uint32_t)ndw, "G0.5 textured IB missing GFX11 SPI_ATTRIBUTE_RING setup");
        if (!info->saw_vs_param_export)
            return fail_g05(info, (uint32_t)ndw, "G0.5 textured IB missing VS param export (NO_PC_EXPORT=0)");
        if (!info->saw_ps_num_interp || !info->saw_ps_input_cntl0)
            return fail_g05(info, (uint32_t)ndw, "G0.5 textured IB missing SPI_PS_IN_CONTROL.NUM_INTERP>=1 or SPI_PS_INPUT_CNTL_0");
    }

    return NVMTL_GFX11_RENDER_OK;
}

/* ---- Software Reference Compositor ------------------------------------------------------------------------------- */

static float clamp01(float x)
{
    if (isnan(x) || x <= 0.0f) return 0.0f;
    if (x >= 1.0f) return 1.0f;
    return x;
}

static uint8_t quantize_unorm8(float x)
{
    const double scaled = floor((double)clamp01(x) * 255.0 + 0.5);
    if (scaled <= 0.0) return 0u;
    if (scaled >= 255.0) return 255u;
    return (uint8_t)scaled;
}

static void unpack_rt_rgba(nvmtl_gfx11_rt_format fmt, const uint8_t *px, float out[4])
{
    if (fmt == NVMTL_GFX11_RT_BGRA8_UNORM) {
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

static void pack_rt_rgba(nvmtl_gfx11_rt_format fmt, const float in[4], uint8_t *px)
{
    const uint8_t r = quantize_unorm8(in[0]);
    const uint8_t g = quantize_unorm8(in[1]);
    const uint8_t b = quantize_unorm8(in[2]);
    const uint8_t a = quantize_unorm8(in[3]);
    if (fmt == NVMTL_GFX11_RT_BGRA8_UNORM) {
        px[0] = b;
        px[1] = g;
        px[2] = r;
        px[3] = a;
    } else {
        px[0] = r;
        px[1] = g;
        px[2] = b;
        px[3] = a;
    }
}

static int wrap_texel_coord(int idx, int dim, uint32_t wrap_mode)
{
    if (dim <= 1) return 0;
    switch (wrap_mode) {
    case NVMTL_GFX11_WRAP_REPEAT: {
        int m = idx % dim;
        return m < 0 ? (m + dim) : m;
    }
    case NVMTL_GFX11_WRAP_MIRRORED_REPEAT: {
        int period = 2 * dim;
        int m = idx % period;
        if (m < 0) m += period;
        return m < dim ? m : (period - 1 - m);
    }
    case NVMTL_GFX11_WRAP_CLAMP_TO_EDGE:
    case NVMTL_GFX11_WRAP_MIRROR_CLAMP_TO_EDGE:
    default:
        if (idx < 0) return 0;
        if (idx >= dim) return dim - 1;
        return idx;
    }
}

static void fetch_texel_rgba(const nvmtl_g05_cpu_tex_view *tv, int tx, int ty,
                             uint32_t wrap_u, uint32_t wrap_v, float out[4])
{
    const int cx = wrap_texel_coord(tx, (int)tv->desc.width, wrap_u);
    const int cy = wrap_texel_coord(ty, (int)tv->desc.height, wrap_v);
    const uint8_t *p = tv->pixels + (size_t)cy * (size_t)tv->desc.row_pitch_bytes + (size_t)cx * 4u;
    if (tv->desc.format == NVMTL_GFX11_TEX_FMT_BGRA8_UNORM) {
        out[0] = (float)p[2] / 255.0f;
        out[1] = (float)p[1] / 255.0f;
        out[2] = (float)p[0] / 255.0f;
        out[3] = (float)p[3] / 255.0f;
    } else {
        out[0] = (float)p[0] / 255.0f;
        out[1] = (float)p[1] / 255.0f;
        out[2] = (float)p[2] / 255.0f;
        out[3] = (float)p[3] / 255.0f;
    }
}

static void sample_tex2d_sw(const nvmtl_g05_cpu_tex_view *tv, const nvmtl_gfx11_sampler_desc *samp,
                            float u, float v, float out[4])
{
    const float w = (float)tv->desc.width;
    const float h = (float)tv->desc.height;
    const float unorm_u = samp->unnormalized_coords ? u : (u * w);
    const float unorm_v = samp->unnormalized_coords ? v : (v * h);

    if (samp->mag_filter == NVMTL_GFX11_FILTER_NEAREST && samp->min_filter == NVMTL_GFX11_FILTER_NEAREST) {
        const int tx = (int)floorf(unorm_u);
        const int ty = (int)floorf(unorm_v);
        fetch_texel_rgba(tv, tx, ty, samp->address_u, samp->address_v, out);
        return;
    }

    /* Standard Vulkan / GFX11 bilinear filter: center at (unorm_u - 0.5, unorm_v - 0.5). */
    const float fx = unorm_u - 0.5f;
    const float fy = unorm_v - 0.5f;
    const int x0 = (int)floorf(fx);
    const int y0 = (int)floorf(fy);
    const float a = fx - (float)x0;
    const float b = fy - (float)y0;

    float c00[4], c10[4], c01[4], c11[4];
    fetch_texel_rgba(tv, x0,     y0,     samp->address_u, samp->address_v, c00);
    fetch_texel_rgba(tv, x0 + 1, y0,     samp->address_u, samp->address_v, c10);
    fetch_texel_rgba(tv, x0,     y0 + 1, samp->address_u, samp->address_v, c01);
    fetch_texel_rgba(tv, x0 + 1, y0 + 1, samp->address_u, samp->address_v, c11);

    const float w00 = (1.0f - a) * (1.0f - b);
    const float w10 = a * (1.0f - b);
    const float w01 = (1.0f - a) * b;
    const float w11 = a * b;
    for (int c = 0; c < 4; c++) {
        out[c] = c00[c] * w00 + c10[c] * w10 + c01[c] * w01 + c11[c] * w11;
    }
}

static void blend_rgba_sw(nvmtl_gfx11_blend_mode mode, const float src[4], const float dst[4], float out[4])
{
    const float sr = clamp01(src[0]);
    const float sg = clamp01(src[1]);
    const float sb = clamp01(src[2]);
    const float sa = clamp01(src[3]);

    if (mode == NVMTL_GFX11_BLEND_OPAQUE) {
        out[0] = sr;
        out[1] = sg;
        out[2] = sb;
        out[3] = sa;
    } else if (mode == NVMTL_GFX11_BLEND_PREMUL_SRCOVER) {
        const float inv = 1.0f - sa;
        out[0] = clamp01(sr + dst[0] * inv);
        out[1] = clamp01(sg + dst[1] * inv);
        out[2] = clamp01(sb + dst[2] * inv);
        out[3] = clamp01(sa + dst[3] * inv);
    } else {
        const float inv = 1.0f - sa;
        out[0] = clamp01(sr * sa + dst[0] * inv);
        out[1] = clamp01(sg * sa + dst[1] * inv);
        out[2] = clamp01(sb * sa + dst[2] * inv);
        out[3] = clamp01(sa + dst[3] * inv);
    }
}

nvmtl_gfx11_render_status nvmtl_g05_sw_render_pass(const nvmtl_g05_pass_desc *pass,
                                                   const nvmtl_g05_cpu_tex_view *src_views,
                                                   uint8_t *rt_buf,
                                                   size_t rt_buf_bytes)
{
    if (!pass || !pass->layers || !rt_buf || pass->layer_count == 0u || pass->layer_count > NVMTL_G05_MAX_LAYERS)
        return NVMTL_GFX11_RENDER_ERR_ARG;

    nvmtl_gfx11_render_status st = validate_rt_desc(&pass->rt);
    if (st != NVMTL_GFX11_RENDER_OK) return st;

    const uint64_t need_rt = (uint64_t)pass->rt.pitch_bytes * (uint64_t)pass->rt.height;
    if ((uint64_t)rt_buf_bytes < need_rt)
        return NVMTL_GFX11_RENDER_ERR_OVERFLOW;

    for (uint32_t i = 0u; i < pass->layer_count; i++) {
        st = validate_layer(&pass->layers[i], &pass->rt, NULL, NULL);
        if (st != NVMTL_GFX11_RENDER_OK) return st;
        if (pass->layers[i].kind == NVMTL_G05_LAYER_TEXTURED) {
            if (!src_views || !src_views[i].pixels)
                return NVMTL_GFX11_RENDER_ERR_ARG;
            const uint64_t need_src = (uint64_t)src_views[i].desc.row_pitch_bytes * (uint64_t)src_views[i].desc.height;
            if (src_views[i].desc.width != pass->layers[i].tex.width ||
                src_views[i].desc.height != pass->layers[i].tex.height ||
                src_views[i].desc.format != pass->layers[i].tex.format ||
                src_views[i].desc.row_pitch_bytes != pass->layers[i].tex.row_pitch_bytes ||
                src_views[i].desc.size_bytes < need_src)
                return NVMTL_GFX11_RENDER_ERR_ARG;
        }
    }

    for (uint32_t i = 0u; i < pass->layer_count; i++) {
        const nvmtl_g05_layer_desc *l = &pass->layers[i];
        const uint32_t sc_x0 = l->has_scissor ? l->scissor_rect.x : 0u;
        const uint32_t sc_y0 = l->has_scissor ? l->scissor_rect.y : 0u;
        const uint32_t sc_x1 = l->has_scissor ? (l->scissor_rect.x + l->scissor_rect.width) : pass->rt.width;
        const uint32_t sc_y1 = l->has_scissor ? (l->scissor_rect.y + l->scissor_rect.height) : pass->rt.height;

        const float dx = l->dst_rect.x1 - l->dst_rect.x0;
        const float dy = l->dst_rect.y1 - l->dst_rect.y0;
        const float du = l->uv_rect.u1 - l->uv_rect.u0;
        const float dv = l->uv_rect.v1 - l->uv_rect.v0;

        for (uint32_t y = sc_y0; y < sc_y1; y++) {
            const float py = (float)y + 0.5f;
            if (py < l->dst_rect.y0 || py >= l->dst_rect.y1) continue;
            uint8_t *row = rt_buf + (size_t)y * (size_t)pass->rt.pitch_bytes;
            const float tv = l->uv_rect.v0 + ((py - l->dst_rect.y0) / dy) * dv;

            for (uint32_t x = sc_x0; x < sc_x1; x++) {
                const float px_c = (float)x + 0.5f;
                if (px_c < l->dst_rect.x0 || px_c >= l->dst_rect.x1) continue;

                float src_rgba[4];
                if (l->kind == NVMTL_G05_LAYER_TEXTURED) {
                    const float tu = l->uv_rect.u0 + ((px_c - l->dst_rect.x0) / dx) * du;
                    sample_tex2d_sw(&src_views[i], &l->sampler, tu, tv, src_rgba);
                } else {
                    src_rgba[0] = l->solid_rgba[0];
                    src_rgba[1] = l->solid_rgba[1];
                    src_rgba[2] = l->solid_rgba[2];
                    src_rgba[3] = l->solid_rgba[3];
                }

                uint8_t *dst_px = row + (size_t)x * 4u;
                float dst_rgba[4];
                unpack_rt_rgba(pass->rt.format, dst_px, dst_rgba);

                float out_rgba[4];
                blend_rgba_sw(l->blend, src_rgba, dst_rgba, out_rgba);
                pack_rt_rgba(pass->rt.format, out_rgba, dst_px);
            }
        }
    }

    return NVMTL_GFX11_RENDER_OK;
}
