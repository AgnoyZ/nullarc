/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_pm4_gfx11_render.c - Standalone GFX11 (gfx1103 Phoenix) IP_GFX offscreen
 * render PM4 encoder, reference Wave32 NGG-VS/PS ISA blobs, and CP packet-walk validator.
 *
 * Pure C11, strictly offline (no IOKit, no Vulkan, no Mesa runtime, no WindowServer).
 */
#include "nvmtl_pm4_gfx11_render.h"

#include <string.h>

/* ---- Internal helpers -------------------------------------------------------------------------------------------- */

static uint32_t f32_to_u32(float f)
{
    uint32_t u = 0;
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
    if (reg < NVMTL_GFX11_CONTEXT_REG_BASE || reg >= NVMTL_GFX11_CONTEXT_REG_END || (reg & 3u) != 0)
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
    if (!vals || count == 0 || count > 64u) return NVMTL_GFX11_RENDER_ERR_ARG;
    if (reg < NVMTL_GFX11_CONTEXT_REG_BASE || (reg & 3u) != 0 ||
        reg + count * 4u > NVMTL_GFX11_CONTEXT_REG_END)
        return NVMTL_GFX11_RENDER_ERR_ARG;
    nvmtl_gfx11_render_status st = ib_reserve(ib, (size_t)count + 2u);
    if (st != NVMTL_GFX11_RENDER_OK) return st;
    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, count + 1u));
    ib_push(ib, NVMTL_GFX11_CTX_IDX(reg));
    for (uint32_t i = 0; i < count; i++)
        ib_push(ib, vals[i]);
    return NVMTL_GFX11_RENDER_OK;
}

static nvmtl_gfx11_render_status emit_sh_reg(nvmtl_gfx11_ib *ib, uint32_t reg, uint32_t val)
{
    if (reg < NVMTL_GFX11_SH_REG_BASE || reg >= NVMTL_GFX11_SH_REG_END || (reg & 3u) != 0)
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
    if (!vals || count == 0 || count > 64u) return NVMTL_GFX11_RENDER_ERR_ARG;
    if (reg < NVMTL_GFX11_SH_REG_BASE || (reg & 3u) != 0 ||
        reg + count * 4u > NVMTL_GFX11_SH_REG_END)
        return NVMTL_GFX11_RENDER_ERR_ARG;
    nvmtl_gfx11_render_status st = ib_reserve(ib, (size_t)count + 2u);
    if (st != NVMTL_GFX11_RENDER_OK) return st;
    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_SH_REG, count + 1u));
    ib_push(ib, NVMTL_GFX11_SH_IDX(reg));
    for (uint32_t i = 0; i < count; i++)
        ib_push(ib, vals[i]);
    return NVMTL_GFX11_RENDER_OK;
}

static nvmtl_gfx11_render_status emit_ucfg_reg(nvmtl_gfx11_ib *ib, uint32_t reg, uint32_t val)
{
    if (reg < NVMTL_GFX11_UCONFIG_REG_BASE || reg >= NVMTL_GFX11_UCONFIG_REG_END || (reg & 3u) != 0)
        return NVMTL_GFX11_RENDER_ERR_ARG;
    nvmtl_gfx11_render_status st = ib_reserve(ib, 3u);
    if (st != NVMTL_GFX11_RENDER_OK) return st;
    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG, 2u));
    ib_push(ib, NVMTL_GFX11_UCFG_IDX(reg));
    ib_push(ib, val);
    return NVMTL_GFX11_RENDER_OK;
}

static nvmtl_gfx11_render_status emit_ucfg_reg_idx(nvmtl_gfx11_ib *ib, uint32_t reg,
                                                   uint32_t idx, uint32_t val)
{
    if (reg < NVMTL_GFX11_UCONFIG_REG_BASE || reg >= NVMTL_GFX11_UCONFIG_REG_END || (reg & 3u) != 0)
        return NVMTL_GFX11_RENDER_ERR_ARG;
    if (idx == 0 || idx > 0xFu) return NVMTL_GFX11_RENDER_ERR_ARG;
    nvmtl_gfx11_render_status st = ib_reserve(ib, 3u);
    if (st != NVMTL_GFX11_RENDER_OK) return st;
    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX, 2u));
    ib_push(ib, NVMTL_GFX11_UCFG_IDX(reg) | (idx << 28));
    ib_push(ib, val);
    return NVMTL_GFX11_RENDER_OK;
}

/* Address sanity check: GPU VAs on GFX11 are 48-bit canonical (either low [0x10000..0x7FFFFFFFFFFF]
 * or high [0xFFFF800000000000..0xFFFFFFFFFFBFE000] per amdgpu_devices.c:2375,2406). Reject zero,
 * misaligned, or non-canonical 48-bit sign-extended addresses fail-closed. */
static int is_valid_gfx11_va(uint64_t va, uint32_t align)
{
    if (va == 0) return 0;
    if ((va & ((uint64_t)align - 1u)) != 0) return 0;
    const uint64_t upper = va >> 47;
    if (upper != 0ull && upper != 0x1FFFFull) return 0;
    return 1;
}

/* ---- Checked-in Reference GFX11 Wave32 Shaders (Mesa ACO, CHIP_PHOENIX / GFX11) ---------------------------------- *
 *
 * Compiled offline from NIR via Mesa's ac_nir_lower_ngg_nogs + ac_nir_lower_ps_late + aco_compile_shader
 * targeting GFX11 / CHIP_PHOENIX / Wave32 (see docs/NATIVE-RENDER-G0-PROTOTYPE.md for full disassembly):
 *
 * 1) Fullscreen-triangle NGG-VS (HW stage = AC_HW_NEXT_GEN_GEOMETRY_SHADER, Wave32, passthrough_no_msg=1):
 *    - Vertex 0 -> (-1, -1, 0, 1)
 *    - Vertex 1 -> ( 3, -1, 0, 1)
 *    - Vertex 2 -> (-1,  3, 0, 1)
 *    - Inputs: s3 = merged_wave_info, v0 = passthrough prim connectivity, v5 = vertex_id.
 *    - Exports: prim (early, en=0x1, done=1) then pos0 (v1..v4, done=1), terminated by s_endpgm + 5x s_code_end.
 *    - Metadata: code_dw=34, exec_bytes=116, num_vgprs=16 (VGPRS=1), wgp_mode=1, lds=0, user_sgprs=0, inst_pref=3.
 *
 * 2) Solid-color PS (HW stage = AC_HW_PIXEL_SHADER, Wave32):
 *    - Inputs: user SGPRs s0..s3 = float32 RGBA color, s4 = prim_mask; spi_ps_input_ena/addr = 0x2 (PERSP_CENTER).
 *    - Converts (s0,s1) and (s2,s3) with v_cvt_pkrtz_f16_f32 and exports FP16_ABGR to MRT0 (en=rg, done=1, vm=1).
 *    - Terminated by s_endpgm + 5x s_code_end.
 *    - Metadata: code_dw=12, exec_bytes=28, num_vgprs=16 (VGPRS=1), lds=0, user_sgprs=4, inst_pref=2.
 */
static const uint32_t k_ref_fullscreen_ngg_vs_isa[34] = {
    0xBFB50003u, 0x84008803u, 0xBF870009u, 0x937E00C1u,
    0xBFA50002u, 0xF8000941u, 0x80808000u, 0x95808003u,
    0xBF89FFF0u, 0xBF870009u, 0xBEFE0000u, 0xBFA50010u,
    0x36000A81u, 0x360A0A82u, 0xCA1000F2u, 0x04020080u,
    0xBF870003u, 0x7C8A0080u, 0xD4450000u, 0x02020A80u,
    0xD5010001u, 0x01A9FEF3u, 0x40400000u, 0xD5010002u,
    0x0001FEF3u, 0x40400000u, 0xF80008CFu, 0x04030201u,
    0xBFB00000u, 0xBF9F0000u, 0xBF9F0000u, 0xBF9F0000u,
    0xBF9F0000u, 0xBF9F0000u,
};

static const uint32_t k_ref_solid_ps_isa[12] = {
    0xD52F0000u, 0x02000200u, 0xD52F0001u, 0x02000602u,
    0xF8000803u, 0x80800100u, 0xBFB00000u, 0xBF9F0000u,
    0xBF9F0000u, 0xBF9F0000u, 0xBF9F0000u, 0xBF9F0000u,
};

/* Wave 16 W16-NM2: exact 32-bit FP32 solid-color PS (Wave32) for RGBA32Float clears. Hand-assembled with
 * Mesa's RDNA3 VALU encodings (src/amd/compiler/aco_assembler.cpp emit_vop1_instruction / emit_exp_instruction):
 *   v_mov_b32 v0, s0     (VOP1 op=0x01, vdst=0, src0=0x100)
 *   v_mov_b32 v1, s1     (VOP1 op=0x01, vdst=1, src0=0x101)
 *   v_mov_b32 v2, s2     (VOP1 op=0x01, vdst=2, src0=0x102)
 *   v_mov_b32 v3, s3     (VOP1 op=0x01, vdst=3, src0=0x103)
 *   exp mrt0 v0, v1, v2, v3 done        (GFX11 EXP: enabled_mask=0xF, done=1, dest=MRT0)
 *   s_endpgm + 5x s_code_end (0xBF9F0000) prefetch pad
 * RSrc metadata matches the FP16 solid PS (4 user SGPRs, Wave32). */
static const uint32_t k_ref_solid_ps_32abgr_isa[12] = {
    0x7E000300u, 0x7E020301u, 0x7E040302u, 0x7E060303u,
    0xF800080Fu, 0x03020100u, 0xBFB00000u, 0xBF9F0000u,
    0xBF9F0000u, 0xBF9F0000u, 0xBF9F0000u, 0xBF9F0000u,
};

/* Precomputed RSRC words verified against radv_shader.c:1880-1912, 2064-2072, 2332-2591:
 *   NGG-VS: RSRC1 = VGPRS(1) | FLOAT_MODE(0xC0) | DX10_CLAMP(1) | WGP_MODE(1) | GS_VGPR_COMP_CNT(0) = 0x082C0001
 *           RSRC2 = USER_SGPR(0) | ES_VGPR_COMP_CNT(0) | LDS_SIZE(0)                                = 0x00000000
 *           RSRC3 = CU_EN(0xFFFD) | WAVE_LIMIT(0x3F)  (CU1 masked for late_alloc)                   = 0x003FFFFD
 *           RSRC4 = CU_EN_GFX11(1) | LATE_ALLOC_GS(63) | INST_PREF_SIZE(3)                          = 0x01BF0001
 *   PS:     RSRC1 = VGPRS(1) | FLOAT_MODE(0xC0) | DX10_CLAMP(1)                                     = 0x002C0001
 *           RSRC2 = USER_SGPR(4)                                                                    = 0x00000008
 *           RSRC3 = CU_EN(0x003F) | WAVE_LIMIT(0x3F) | LDS_GROUP_SIZE_GFX11(1)  (6 CU/SA Phoenix)   = 0x007F003F
 *           RSRC4 = CU_EN(0x0000) | INST_PREF_SIZE(2)                                               = 0x00020000
 */
#define NVMTL_GFX11_REF_VS_RSRC1  0x082C0001u
#define NVMTL_GFX11_REF_VS_RSRC2  0x00000000u
#define NVMTL_GFX11_REF_VS_RSRC3  0x003FFFFDu
#define NVMTL_GFX11_REF_VS_RSRC4  0x01BF0001u

#define NVMTL_GFX11_REF_PS_RSRC1  0x002C0001u
#define NVMTL_GFX11_REF_PS_RSRC2  0x00000008u
#define NVMTL_GFX11_REF_PS_RSRC3  0x007F003Fu
#define NVMTL_GFX11_REF_PS_RSRC4  0x00020000u

/* ---- Public utility API ------------------------------------------------------------------------------------------ */

const char *nvmtl_gfx11_render_status_name(nvmtl_gfx11_render_status st)
{
    switch (st) {
    case NVMTL_GFX11_RENDER_OK:             return "ok";
    case NVMTL_GFX11_RENDER_ERR_ARG:        return "bad argument";
    case NVMTL_GFX11_RENDER_ERR_OVERFLOW:   return "IB buffer overflow";
    case NVMTL_GFX11_RENDER_ERR_RT_VA:      return "invalid or misaligned render target VA";
    case NVMTL_GFX11_RENDER_ERR_RT_DIM:     return "render target dimensions out of range";
    case NVMTL_GFX11_RENDER_ERR_RT_PITCH:   return "render target pitch too small or misaligned";
    case NVMTL_GFX11_RENDER_ERR_RT_FORMAT:  return "unsupported render target format";
    case NVMTL_GFX11_RENDER_ERR_BLEND_MODE: return "unsupported blend mode";
    case NVMTL_GFX11_RENDER_ERR_SHADER_VA:  return "invalid or misaligned shader ISA VA";
    case NVMTL_GFX11_RENDER_ERR_SHADER_META:return "invalid shader metadata or user SGPR count";
    case NVMTL_GFX11_RENDER_ERR_DRAW:       return "invalid draw parameters";
    case NVMTL_GFX11_RENDER_ERR_VALIDATE:   return "IB validation failed";
    }
    return "unknown";
}

void nvmtl_gfx11_ib_init(nvmtl_gfx11_ib *ib, uint32_t *storage, size_t cap_dw)
{
    if (!ib) return;
    ib->buf = storage;
    ib->cap_dw = storage ? cap_dw : 0u;
    ib->ndw = 0u;
}

void nvmtl_gfx11_get_ref_fullscreen_ngg_vs(nvmtl_gfx11_ref_shader *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->dwords = k_ref_fullscreen_ngg_vs_isa;
    out->ndw = (uint32_t)(sizeof(k_ref_fullscreen_ngg_vs_isa) / sizeof(k_ref_fullscreen_ngg_vs_isa[0]));
    out->exec_bytes = 116u;
    out->rsrc1 = NVMTL_GFX11_REF_VS_RSRC1;
    out->rsrc2 = NVMTL_GFX11_REF_VS_RSRC2;
    out->rsrc3 = NVMTL_GFX11_REF_VS_RSRC3;
    out->rsrc4 = NVMTL_GFX11_REF_VS_RSRC4;
    out->user_sgpr_count = 0u;
}

void nvmtl_gfx11_get_ref_solid_ps(nvmtl_gfx11_ref_shader *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->dwords = k_ref_solid_ps_isa;
    out->ndw = (uint32_t)(sizeof(k_ref_solid_ps_isa) / sizeof(k_ref_solid_ps_isa[0]));
    out->exec_bytes = 28u;
    out->rsrc1 = NVMTL_GFX11_REF_PS_RSRC1;
    out->rsrc2 = NVMTL_GFX11_REF_PS_RSRC2;
    out->rsrc3 = NVMTL_GFX11_REF_PS_RSRC3;
    out->rsrc4 = NVMTL_GFX11_REF_PS_RSRC4;
    out->spi_ps_input_ena = NVMTL_S_0286CC_PERSP_CENTER_ENA(1u);
    out->spi_ps_input_addr = NVMTL_S_0286CC_PERSP_CENTER_ENA(1u);
    out->spi_shader_col_format = NVMTL_V_028714_SPI_SHADER_FP16_ABGR;
    out->user_sgpr_count = 4u;
}

void nvmtl_gfx11_get_ref_solid_ps_32abgr(nvmtl_gfx11_ref_shader *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->dwords = k_ref_solid_ps_32abgr_isa;
    out->ndw = (uint32_t)(sizeof(k_ref_solid_ps_32abgr_isa) / sizeof(k_ref_solid_ps_32abgr_isa[0]));
    out->exec_bytes = 28u;
    out->rsrc1 = NVMTL_GFX11_REF_PS_RSRC1;
    out->rsrc2 = NVMTL_GFX11_REF_PS_RSRC2;
    out->rsrc3 = NVMTL_GFX11_REF_PS_RSRC3;
    out->rsrc4 = NVMTL_GFX11_REF_PS_RSRC4;
    out->spi_ps_input_ena = NVMTL_S_0286CC_PERSP_CENTER_ENA(1u);
    out->spi_ps_input_addr = NVMTL_S_0286CC_PERSP_CENTER_ENA(1u);
    out->spi_shader_col_format = 9u; /* V_028714_SPI_SHADER_32_ABGR */
    out->user_sgpr_count = 4u;
}

/* Wave 16 W16-NM2: per-format CB_COLOR0_INFO / RB+ configuration matching Mesa ac_formats.c:
 *   ac_get_cb_format + ac_get_cb_number_type + ac_translate_colorswap + ac_set_sx_downconvert_state_for_mrt. */
typedef struct {
    uint32_t bpp;
    uint32_t cb_format;    /* V_028C70_COLOR_* (GFX11 FORMAT field, shift 0) */
    uint32_t number_type;  /* V_028C70_NUMBER_* */
    uint32_t comp_swap;    /* V_028C70_SWAP_* */
    uint32_t blend_clamp;
    uint32_t round_mode;
    uint32_t force_alpha1; /* CB_COLOR0_ATTRIB.FORCE_DST_ALPHA_1_GFX11 */
} rt_format_info;

static int get_rt_format_info(nvmtl_gfx11_rt_format fmt, rt_format_info *out)
{
    if (!out) return 0;
    rt_format_info fi;
    memset(&fi, 0, sizeof fi);
    switch (fmt) {
    case NVMTL_GFX11_RT_RGBA8_UNORM:
        fi.bpp = 4u; fi.cb_format = NVMTL_V_028C70_COLOR_8_8_8_8;
        fi.number_type = NVMTL_V_028C70_NUMBER_UNORM; fi.comp_swap = NVMTL_V_028C70_SWAP_STD;
        fi.blend_clamp = 1u;
        break;
    case NVMTL_GFX11_RT_BGRA8_UNORM:
        fi.bpp = 4u; fi.cb_format = NVMTL_V_028C70_COLOR_8_8_8_8;
        fi.number_type = NVMTL_V_028C70_NUMBER_UNORM; fi.comp_swap = NVMTL_V_028C70_SWAP_ALT;
        fi.blend_clamp = 1u;
        break;
    case NVMTL_GFX11_RT_RGBA8_SRGB:
        fi.bpp = 4u; fi.cb_format = NVMTL_V_028C70_COLOR_8_8_8_8;
        fi.number_type = NVMTL_V_028C70_NUMBER_SRGB; fi.comp_swap = NVMTL_V_028C70_SWAP_STD;
        fi.blend_clamp = 1u;
        break;
    case NVMTL_GFX11_RT_BGRA8_SRGB:
        fi.bpp = 4u; fi.cb_format = NVMTL_V_028C70_COLOR_8_8_8_8;
        fi.number_type = NVMTL_V_028C70_NUMBER_SRGB; fi.comp_swap = NVMTL_V_028C70_SWAP_ALT;
        fi.blend_clamp = 1u;
        break;
    case NVMTL_GFX11_RT_R8_UNORM:
        fi.bpp = 1u; fi.cb_format = NVMTL_V_028C70_COLOR_8;
        fi.number_type = NVMTL_V_028C70_NUMBER_UNORM; fi.comp_swap = NVMTL_V_028C70_SWAP_STD;
        fi.blend_clamp = 1u; fi.force_alpha1 = 1u;
        break;
    case NVMTL_GFX11_RT_RG8_UNORM:
        fi.bpp = 2u; fi.cb_format = NVMTL_V_028C70_COLOR_8_8;
        fi.number_type = NVMTL_V_028C70_NUMBER_UNORM; fi.comp_swap = NVMTL_V_028C70_SWAP_STD;
        fi.blend_clamp = 1u; fi.force_alpha1 = 1u;
        break;
    case NVMTL_GFX11_RT_RGBA16_FLOAT:
        fi.bpp = 8u; fi.cb_format = NVMTL_V_028C70_COLOR_16_16_16_16;
        fi.number_type = NVMTL_V_028C70_NUMBER_FLOAT; fi.comp_swap = NVMTL_V_028C70_SWAP_STD;
        fi.blend_clamp = 0u; fi.round_mode = 1u;
        break;
    case NVMTL_GFX11_RT_RGBA32_FLOAT:
        fi.bpp = 16u; fi.cb_format = NVMTL_V_028C70_COLOR_32_32_32_32;
        fi.number_type = NVMTL_V_028C70_NUMBER_FLOAT; fi.comp_swap = NVMTL_V_028C70_SWAP_STD;
        fi.blend_clamp = 0u; fi.round_mode = 1u;
        break;
    default:
        return 0;
    }
    *out = fi;
    return 1;
}

static nvmtl_gfx11_render_status validate_rt_desc(const nvmtl_gfx11_rt_desc *rt)
{
    if (!rt) return NVMTL_GFX11_RENDER_ERR_ARG;
    if (!is_valid_gfx11_va(rt->gpu_va, NVMTL_GFX11_RT_BASE_ALIGN))
        return NVMTL_GFX11_RENDER_ERR_RT_VA;
    if (rt->width == 0 || rt->height == 0 ||
        rt->width > NVMTL_GFX11_RT_MAX_DIM || rt->height > NVMTL_GFX11_RT_MAX_DIM)
        return NVMTL_GFX11_RENDER_ERR_RT_DIM;
    rt_format_info fi;
    if (!get_rt_format_info(rt->format, &fi))
        return NVMTL_GFX11_RENDER_ERR_RT_FORMAT;
    const uint64_t min_pitch = (uint64_t)rt->width * (uint64_t)fi.bpp;
    if ((uint64_t)rt->pitch_bytes < min_pitch)
        return NVMTL_GFX11_RENDER_ERR_RT_PITCH;
    if ((rt->pitch_bytes & (NVMTL_GFX11_RT_PITCH_ALIGN - 1u)) != 0)
        return NVMTL_GFX11_RENDER_ERR_RT_PITCH;
    if ((rt->pitch_bytes % fi.bpp) != 0u)
        return NVMTL_GFX11_RENDER_ERR_RT_PITCH;
    /* MIP0_WIDTH encodes (pitch_pixels - 1) in 14 bits -> max 16384 pixels. */
    const uint32_t pitch_pixels = rt->pitch_bytes / fi.bpp;
    if (pitch_pixels == 0 || pitch_pixels > NVMTL_GFX11_RT_MAX_DIM)
        return NVMTL_GFX11_RENDER_ERR_RT_PITCH;
    return NVMTL_GFX11_RENDER_OK;
}

static nvmtl_gfx11_render_status validate_shader_binding(const nvmtl_gfx11_shader_binding *sh)
{
    if (!sh) return NVMTL_GFX11_RENDER_ERR_ARG;
    if (!is_valid_gfx11_va(sh->gpu_va, NVMTL_GFX11_ISA_ALIGN))
        return NVMTL_GFX11_RENDER_ERR_SHADER_VA;
    if (sh->user_data_count > NVMTL_GFX11_MAX_USER_SGPRS)
        return NVMTL_GFX11_RENDER_ERR_SHADER_META;
    return NVMTL_GFX11_RENDER_OK;
}

nvmtl_gfx11_render_status nvmtl_gfx11_init_solid_fullscreen_draw_ex(
    nvmtl_gfx11_render_draw_desc *out,
    const nvmtl_gfx11_rt_desc *rt,
    nvmtl_gfx11_blend_mode blend,
    uint64_t vs_isa_va,
    uint64_t ps_isa_va,
    const float rgba[4],
    uint32_t spi_col_format)
{
    if (!out || !rt || !rgba) return NVMTL_GFX11_RENDER_ERR_ARG;
    nvmtl_gfx11_render_status st = validate_rt_desc(rt);
    if (st != NVMTL_GFX11_RENDER_OK) return st;
    if (blend != NVMTL_GFX11_BLEND_OPAQUE &&
        blend != NVMTL_GFX11_BLEND_PREMUL_SRCOVER &&
        blend != NVMTL_GFX11_BLEND_SRC_ALPHA_OVER)
        return NVMTL_GFX11_RENDER_ERR_BLEND_MODE;
    if (!is_valid_gfx11_va(vs_isa_va, NVMTL_GFX11_ISA_ALIGN) ||
        !is_valid_gfx11_va(ps_isa_va, NVMTL_GFX11_ISA_ALIGN))
        return NVMTL_GFX11_RENDER_ERR_SHADER_VA;
    /* Export format must match the reference PS shape (FP16_ABGR for 8/16-bit, 32_ABGR for RGBA32F). */
    const uint32_t want_spi = (rt->format == NVMTL_GFX11_RT_RGBA32_FLOAT)
                                  ? 9u /* V_028714_SPI_SHADER_32_ABGR */
                                  : NVMTL_V_028714_SPI_SHADER_FP16_ABGR;
    if ((spi_col_format & ~0xFu) != 0u || spi_col_format != want_spi)
        return NVMTL_GFX11_RENDER_ERR_SHADER_META;

    nvmtl_gfx11_ref_shader vs_ref, ps_ref;
    nvmtl_gfx11_get_ref_fullscreen_ngg_vs(&vs_ref);
    if (spi_col_format == 9u) nvmtl_gfx11_get_ref_solid_ps_32abgr(&ps_ref);
    else nvmtl_gfx11_get_ref_solid_ps(&ps_ref);

    memset(out, 0, sizeof *out);
    out->rt = *rt;
    out->blend = blend;

    out->ngg_vs.gpu_va = vs_isa_va;
    out->ngg_vs.rsrc1 = vs_ref.rsrc1;
    out->ngg_vs.rsrc2 = vs_ref.rsrc2;
    out->ngg_vs.rsrc3 = vs_ref.rsrc3;
    out->ngg_vs.rsrc4 = vs_ref.rsrc4;
    out->ngg_vs.user_data_count = 0u;

    out->ps.gpu_va = ps_isa_va;
    out->ps.rsrc1 = ps_ref.rsrc1;
    out->ps.rsrc2 = ps_ref.rsrc2;
    out->ps.rsrc3 = ps_ref.rsrc3;
    out->ps.rsrc4 = ps_ref.rsrc4;
    out->ps.user_data[0] = f32_to_u32(rgba[0]);
    out->ps.user_data[1] = f32_to_u32(rgba[1]);
    out->ps.user_data[2] = f32_to_u32(rgba[2]);
    out->ps.user_data[3] = f32_to_u32(rgba[3]);
    out->ps.user_data_count = 4u;

    out->spi_ps_input_ena = ps_ref.spi_ps_input_ena;
    out->spi_ps_input_addr = ps_ref.spi_ps_input_addr;
    out->spi_shader_col_format = spi_col_format;
    out->vertex_count = 3u;
    out->instance_count = 1u;
    out->prim_type = NVMTL_V_008958_DI_PT_TRILIST;
    return NVMTL_GFX11_RENDER_OK;
}

nvmtl_gfx11_render_status nvmtl_gfx11_init_solid_fullscreen_draw(
    nvmtl_gfx11_render_draw_desc *out,
    const nvmtl_gfx11_rt_desc *rt,
    nvmtl_gfx11_blend_mode blend,
    uint64_t vs_isa_va,
    uint64_t ps_isa_va,
    const float rgba[4])
{
    return nvmtl_gfx11_init_solid_fullscreen_draw_ex(out, rt, blend, vs_isa_va, ps_isa_va, rgba,
                                                     NVMTL_V_028714_SPI_SHADER_FP16_ABGR);
}

/* ---- Stage 1: GFX11 Phoenix IP_GFX Preamble (radv_queue.c:700-825, ac_cmdbuf.c:438-625) ------------------------- */

nvmtl_gfx11_render_status nvmtl_gfx11_emit_preamble(nvmtl_gfx11_ib *ib)
{
    return nvmtl_gfx11_emit_preamble_ex(ib, 1);
}

nvmtl_gfx11_render_status nvmtl_gfx11_emit_preamble_ex(nvmtl_gfx11_ib *ib, int emit_context_control)
{
    nvmtl_gfx11_render_status st;

    /* 1. PKT3_CONTEXT_CONTROL (radv_queue.c:701-703): update load/shadow enables, all load/shadow bits 0.
     * Note: GFX11 does NOT use PKT3_CLEAR_STATE (ac_gpu_info.c:1126 has_clear_state=false for >= GFX11).
     * A continuation pass (resolve suffix) omits it: the IB already emitted the update at its start. */
    if (emit_context_control) {
        st = ib_reserve(ib, 3u);
        if (st != NVMTL_GFX11_RENDER_OK) return st;
        ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_CONTEXT_CONTROL, 2u));
        ib_push(ib, NVMTL_GFX11_S_281_UPDATE_LOAD_ENABLES(1u));
        ib_push(ib, NVMTL_GFX11_S_282_UPDATE_SHADOW_ENABLES(1u));
    }

    /* 2. SH stage defaults (ac_cmdbuf.c:438-492) */
    const uint32_t zeros4[4] = { 0u, 0u, 0u, 0u };
    /* SPI_SHADER_REQ_CTRL_PS: SOFT_GROUPING_EN(1) | NUMBER_OF_REQUESTS_PER_CU(3) = 0x7 */
    if ((st = emit_sh_reg(ib, NVMTL_R_00B0C0_SPI_SHADER_REQ_CTRL_PS, 0x00000007u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_sh_reg_seq(ib, NVMTL_R_00B0C8_SPI_SHADER_USER_ACCUM_PS_0, zeros4, 4u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_sh_reg_seq(ib, NVMTL_R_00B2C8_SPI_SHADER_USER_ACCUM_ESGS_0, zeros4, 4u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* HS/LS defaults (tessellation unused in G0) */
    if ((st = emit_sh_reg(ib, NVMTL_R_00B41C_SPI_SHADER_PGM_RSRC3_HS, 0x003FFFFFu)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_sh_reg_seq(ib, NVMTL_R_00B4C8_SPI_SHADER_USER_ACCUM_LSHS_0, zeros4, 4u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_sh_reg(ib, NVMTL_R_00B524_SPI_SHADER_PGM_HI_LS, 0u)) != NVMTL_GFX11_RENDER_OK) return st;

    /* 3. GFX11 context registers explicitly initialized in lieu of CLEAR_STATE (ac_cmdbuf.c:494-597, radv_queue.c:725-824) */
    if ((st = emit_ctx_reg(ib, NVMTL_R_028200_PA_SC_WINDOW_OFFSET, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_02820C_PA_SC_CLIPRECT_RULE, 0x0000FFFFu)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028230_PA_SC_EDGERULE, 0xAAAAAAAAu)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028234_PA_SU_HARDWARE_SCREEN_OFFSET, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* GENERIC_SCISSOR: WINDOW_OFFSET_DISABLE(1), BR=(16384, 16384) */
    const uint32_t gen_scissor[2] = { (1u << 31), (16384u | (16384u << 16)) };
    if ((st = emit_ctx_reg_seq(ib, NVMTL_R_028240_PA_SC_GENERIC_SCISSOR_TL, gen_scissor, 2u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_02835C_PA_SC_TILE_STEERING_OVERRIDE, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* Explicitly disable GFX11 VRS override/surface rate (radv_cmd_buffer.c:4252-4305):
     * RADV's allow_flat_shading optimization sets PA_SC_VRS_OVERRIDE_CNTL to OVERRIDE + 2x2
     * on flat-shaded draws (e.g. WindowServer clears/solid rects). On a shared GFX ring without
     * CLEAR_STATE, leaving this register uninitialized causes the first draw in an IB to inherit
     * 2x2 coarse shading (exactly 1/4 pixels match on 1:1 textured quads, sampling the (1,1)
     * bottom-right texel of each 2x2 block). Force PASSTHRU + 1x1 + VRS_SURFACE_ENABLE=0. */
    if ((st = emit_ctx_reg(ib, NVMTL_R_0283D0_PA_SC_VRS_OVERRIDE_CNTL,
                           NVMTL_S_0283D0_VRS_OVERRIDE_RATE_COMBINER_MODE(NVMTL_V_0283D0_SC_VRS_COMB_MODE_PASSTHRU) |
                           NVMTL_S_0283D0_VRS_RATE(NVMTL_V_0283D0_VRS_SHADING_RATE_1X1) |
                           NVMTL_S_0283D0_VRS_SURFACE_ENABLE(0u))) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_0283E4_PA_SC_VRS_RATE_CACHE_CNTL, 0u)) != NVMTL_GFX11_RENDER_OK) return st;

    /* CB/DB GL2 cache control: LRU write + LRU read (0) for clean cache behavior (ac_cmdbuf.c:408-427, 521-546) */
    if ((st = emit_ctx_reg(ib, NVMTL_R_02807C_DB_RMI_L2_CACHE_CONTROL, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028410_CB_RMI_GL2_CACHE_CONTROL, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* CB_FDCC_CONTROL: DISABLE_CONSTANT_ENCODE_SINGLE(1) = (1<<9) = 0x200 (radv_queue.c:823) */
    if ((st = emit_ctx_reg(ib, NVMTL_R_028424_CB_FDCC_CONTROL, 0x00000200u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028428_CB_COVERAGE_OUT_CONTROL, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028750_SX_PS_DOWNCONVERT_CONTROL, 0x000000FFu)) != NVMTL_GFX11_RENDER_OK) return st;

    /* SPI interpolation & barycentric defaults (radv_queue.c:772-778, ac_cmdbuf.c:502) */
    /* SPI_INTERP_CONTROL_0: FLAT_SHADE_ENA(1)|PNT_SPRITE_ENA(1)|OVRD_X(S=2)|OVRD_Y(T=3)|OVRD_Z(0)|OVRD_W(1) = 0x086B */
    if ((st = emit_ctx_reg(ib, NVMTL_R_0286D4_SPI_INTERP_CONTROL_0, 0x0000086Bu)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_0286DC_SPI_BARYC_SSAA_CNTL, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* SPI_BARYC_CNTL: POS_FLOAT_ULC=0, POS_FLOAT_LOCATION=SAMPLE (2) -> 0x00020000.
     * Wave 18B W18B-NM1 (Item 272): matches the GFX11 G1/G2/multipass sample invariant so a
     * G0 color-clear prefix draw validates cleanly inside a same-CB multi-pass G2 IB. */
    if ((st = emit_ctx_reg(ib, NVMTL_R_0286E0_SPI_BARYC_CNTL, 0x00020000u)) != NVMTL_GFX11_RENDER_OK) return st;

    /* PA point/clip/raster defaults (ac_cmdbuf.c:503-514, radv_queue.c:740-814, radv_cmd_buffer.c:13364-13444) */
    if ((st = emit_ctx_reg_seq(ib, NVMTL_R_0287D4_PA_CL_POINT_X_RAD, zeros4, 4u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* PA_CL_CLIP_CNTL: DX_CLIP_SPACE_DEF(1, bit19) | DX_LINEAR_ATTR_CLIP_ENA(1, bit24) = 0x01080000 */
    if ((st = emit_ctx_reg(ib, NVMTL_R_028810_PA_CL_CLIP_CNTL, 0x01080000u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* PA_SU_SC_MODE_CNTL: no cull, POLYMODE_FRONT/BACK_PTYPE=TRIANGLES(2<<5 | 2<<8) = 0x240 */
    if ((st = emit_ctx_reg(ib, NVMTL_R_028814_PA_SU_SC_MODE_CNTL, 0x00000240u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* PA_CL_VTE_CNTL: VTX_W0_FMT(1<<10) | VPORT_X/Y/Z SCALE+OFFSET (0x3F) = 0x043F (radv_queue.c:791-794) */
    if ((st = emit_ctx_reg(ib, NVMTL_R_028818_PA_CL_VTE_CNTL, 0x0000043Fu)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028820_PA_CL_NANINF_CNTL, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028824_PA_SU_LINE_STIPPLE_CNTL, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028828_PA_SU_LINE_STIPPLE_SCALE, 0x3F800000u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* PA_SU_PRIM_FILTER_CNTL: 1x default exclusion flags (radv_device.c:1055-1058) */
    if ((st = emit_ctx_reg(ib, NVMTL_R_02882C_PA_SU_PRIM_FILTER_CNTL,
                           NVMTL_S_02882C_XMAX_RIGHT_EXCLUSION(1u) |
                           NVMTL_S_02882C_YMAX_BOTTOM_EXCLUSION(1u))) != NVMTL_GFX11_RENDER_OK) return st;
    /* PA_SU_SMALL_PRIM_FILTER_CNTL: SMALL_PRIM_FILTER_ENABLE(1) | SC_1XMSAA_COMPATIBLE_DISABLE(1<<6) = 0x41 */
    if ((st = emit_ctx_reg(ib, NVMTL_R_028830_PA_SU_SMALL_PRIM_FILTER_CNTL, 0x00000041u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* PA_CL_NGG_CNTL: VERTEX_REUSE_DEPTH(30 << 2) = 0x78 (radv_queue.c:739-741) */
    if ((st = emit_ctx_reg(ib, NVMTL_R_028838_PA_CL_NGG_CNTL, 0x00000078u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_02883C_PA_SU_OVER_RASTERIZATION_CNTL, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028840_PA_STEREO_CNTL, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028848_PA_CL_VRS_CNTL, 0u)) != NVMTL_GFX11_RENDER_OK) return st;

    /* PA_SU point/line + PA_SC mode/AA/guardband (radv_queue.c:744-783, ac_cmdbuf.c:554-594) */
    if ((st = emit_ctx_reg(ib, NVMTL_R_028A00_PA_SU_POINT_SIZE, (8u | (8u << 16)))) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028A04_PA_SU_POINT_MINMAX, (0xFFFFu << 16))) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028A08_PA_SU_LINE_CNTL, 8u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028A0C_PA_SC_LINE_STIPPLE, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* PA_SC_MODE_CNTL_0: VPORT_SCISSOR_ENABLE(1<<1) = 0x2, MSAA_ENABLE=0 */
    if ((st = emit_ctx_reg(ib, NVMTL_R_028A48_PA_SC_MODE_CNTL_0, 0x00000002u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* PA_SC_MODE_CNTL_1: WALK_ALIGN8_PRIM_FITS_ST(1<<2) | WALK_FENCE_ENABLE(1<<3) | WALK_FENCE_SIZE(3<<4) = 0x3C */
    if ((st = emit_ctx_reg(ib, NVMTL_R_028A4C_PA_SC_MODE_CNTL_1, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* 1x MSAA centroid priority & pixel-center (0,0) sample locations (radv_device.c:1016-1067) */
    const uint32_t zeros2[2] = { 0u, 0u };
    if ((st = emit_ctx_reg_seq(ib, NVMTL_R_028BD4_PA_SC_CENTROID_PRIORITY_0, zeros2, 2u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028BDC_PA_SC_LINE_CNTL, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028BE0_PA_SC_AA_CONFIG, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* PA_SU_VTX_CNTL: PIX_CENTER(1) | ROUND_MODE(ROUND_TO_EVEN=2<<1) | QUANT_MODE(1/256=5<<3) = 0x2D */
    if ((st = emit_ctx_reg(ib, NVMTL_R_028BE4_PA_SU_VTX_CNTL, 0x0000002Du)) != NVMTL_GFX11_RENDER_OK) return st;
    const uint32_t gb_ones[4] = { 0x3F800000u, 0x3F800000u, 0x3F800000u, 0x3F800000u };
    if ((st = emit_ctx_reg_seq(ib, NVMTL_R_028BE8_PA_CL_GB_VERT_CLIP_ADJ, gb_ones, 4u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028BF8_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028C08_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y0_0, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028C18_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y1_0, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028C28_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y1_0, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    const uint32_t aa_full[2] = { 0xFFFFFFFFu, 0xFFFFFFFFu };
    if ((st = emit_ctx_reg_seq(ib, NVMTL_R_028C38_PA_SC_AA_MASK_X0Y0_X1Y0, aa_full, 2u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028C40_PA_SC_SHADER_CONTROL, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* Disable PBB binning cleanly in G0: BINNING_MODE=BINNING_DISABLED(3) (amdgfxregs.h:15416) */
    if ((st = emit_ctx_reg(ib, NVMTL_R_028C44_PA_SC_BINNER_CNTL_0, 0x00000003u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* PA_SC_BINNER_CNTL_1: MAX_ALLOC_COUNT(16) | MAX_PRIM_PER_BATCH(1023<<16) (ac_cmdbuf.c:574-576, ac_gpu_info.c:1337) */
    if ((st = emit_ctx_reg(ib, NVMTL_R_028C48_PA_SC_BINNER_CNTL_1, (16u | (1023u << 16)))) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028C4C_PA_SC_CONSERVATIVE_RASTERIZATION_CNTL, 0x00100000u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* PA_SC_NGG_MODE_CNTL: MAX_DEALLOCS_IN_WAVE(16) on GFX11 (ac_cmdbuf.c:593-594) */
    if ((st = emit_ctx_reg(ib, NVMTL_R_028C50_PA_SC_NGG_MODE_CNTL, 16u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028C54_PA_SC_BINNER_CNTL_2, 0u)) != NVMTL_GFX11_RENDER_OK) return st;

    /* 4. Depth/Stencil explicitly disabled (G0 color-only 2D pass) */
    if ((st = emit_ctx_reg(ib, NVMTL_R_028000_DB_RENDER_CONTROL, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028004_DB_COUNT_CONTROL, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_02800C_DB_RENDER_OVERRIDE, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028010_DB_RENDER_OVERRIDE2, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028040_DB_Z_INFO, 0u)) != NVMTL_GFX11_RENDER_OK) return st;        /* Z_INVALID=0 */
    if ((st = emit_ctx_reg(ib, NVMTL_R_028044_DB_STENCIL_INFO, 0u)) != NVMTL_GFX11_RENDER_OK) return st;  /* STENCIL_INVALID=0 */
    if ((st = emit_ctx_reg(ib, NVMTL_R_02842C_DB_STENCIL_CONTROL, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028800_DB_DEPTH_CONTROL, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* DB_EQAA: HIGH_QUALITY_INTERSECTIONS(1<<16) | INCOHERENT_EQAA_READS(1<<17) | STATIC_ANCHOR_ASSOCIATIONS(1<<20) = 0x130000 */
    if ((st = emit_ctx_reg(ib, NVMTL_R_028804_DB_EQAA, 0x00130000u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* DB_SHADER_CONTROL: Z_ORDER=EARLY_Z_THEN_LATE_Z(1<<4) = 0x10 (radv_shader.c:2018-2031) */
    if ((st = emit_ctx_reg(ib, NVMTL_R_02880C_DB_SHADER_CONTROL, 0x00000010u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028B70_DB_ALPHA_TO_MASK, 0u)) != NVMTL_GFX11_RENDER_OK) return st;

    /* 5. VGT misc defaults (ac_cmdbuf.c:511-513, 554-565) */
    if ((st = emit_ctx_reg(ib, NVMTL_R_028A18_VGT_HOS_MAX_TESS_LEVEL, f32_to_u32(64.0f))) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028A1C_VGT_HOS_MIN_TESS_LEVEL, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028A50_VGT_ENHANCE, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028A8C_VGT_PRIMITIVEID_RESET, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028A98_VGT_DRAW_PAYLOAD_CNTL, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028AAC_VGT_ESGS_RING_ITEMSIZE, 1u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028AB4_VGT_REUSE_OFF, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* VGT_TESS_DISTRIBUTION GFX11: ACCUM_ISOLINE(128)|ACCUM_TRI(128<<8)|ACCUM_QUAD(128<<16)|DONUT(24<<24)|TRAP(6<<29) */
    const uint32_t tess_dist = (128u << 0) | (128u << 8) | (128u << 16) | (24u << 24) | (6u << 29);
    if ((st = emit_ctx_reg(ib, NVMTL_R_028B50_VGT_TESS_DISTRIBUTION, tess_dist)) != NVMTL_GFX11_RENDER_OK) return st;

    /* 6. UCONFIG preamble defaults (ac_cmdbuf.c:599-615) */
    if ((st = emit_ucfg_reg(ib, NVMTL_R_030924_GE_MIN_VTX_INDX, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ucfg_reg(ib, NVMTL_R_030928_GE_INDX_OFFSET, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* GE_MULTI_PRIM_IB_RESET_EN: DISABLE_FOR_AUTO_INDEX(1) = 0x4 (ac_cmdbuf.c:606) */
    if ((st = emit_ucfg_reg(ib, NVMTL_R_03092C_GE_MULTI_PRIM_IB_RESET_EN,
                            NVMTL_S_03092C_DISABLE_FOR_AUTO_INDEX(1u))) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ucfg_reg(ib, NVMTL_R_030964_GE_MAX_VTX_INDX, 0xFFFFFFFFu)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ucfg_reg(ib, NVMTL_R_030968_VGT_INSTANCE_BASE_ID, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ucfg_reg(ib, NVMTL_R_03097C_GE_STEREO_CNTL, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ucfg_reg(ib, NVMTL_R_030988_GE_USER_VGPR_EN, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    /* GE_VRS_RATE: explicit 1x1 per-draw VRS rate (rate_x=0, rate_y=0, radv_cmd_buffer.c:4815) */
    if ((st = emit_ucfg_reg(ib, NVMTL_R_03098C_GE_VRS_RATE,
                            NVMTL_S_03098C_RATE_X(0u) | NVMTL_S_03098C_RATE_Y(0u))) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ucfg_reg(ib, NVMTL_R_030A00_PA_SU_LINE_STIPPLE_VALUE, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ucfg_reg(ib, NVMTL_R_030A04_PA_SC_LINE_STIPPLE_STATE, 0u)) != NVMTL_GFX11_RENDER_OK) return st;

    /* 7. GFX11 PIXEL_PIPE_STAT_CONTROL for Phoenix's 4 render backends (ac_cmdbuf.c:616-625) */
    st = ib_reserve(ib, 4u);
    if (st != NVMTL_GFX11_RENDER_OK) return st;
    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_EVENT_WRITE, 3u));
    ib_push(ib, NVMTL_GFX11_EVENT_TYPE(NVMTL_GFX11_V_028A90_PIXEL_PIPE_STAT_CONTROL) |
                NVMTL_GFX11_EVENT_INDEX(1u));
    ib_push(ib, NVMTL_GFX11_PIXEL_PIPE_STAT_COUNTER_ID(0u) |
                NVMTL_GFX11_PIXEL_PIPE_STAT_STRIDE(2u) |
                NVMTL_GFX11_PIXEL_PIPE_STAT_INST_LO(NVMTL_GFX11_PHOENIX_RB_MASK));
    ib_push(ib, NVMTL_GFX11_PIXEL_PIPE_STAT_INST_HI(NVMTL_GFX11_PHOENIX_RB_MASK));

    return NVMTL_GFX11_RENDER_OK;
}

/* ---- Stage 2: Viewport & Scissors (radv_cmd_buffer.c:4511-4616) -------------------------------------------------- */

nvmtl_gfx11_render_status nvmtl_gfx11_emit_viewport_scissor(nvmtl_gfx11_ib *ib, uint32_t width, uint32_t height)
{
    nvmtl_gfx11_render_status st;
    if (width == 0 || height == 0 || width > NVMTL_GFX11_RT_MAX_DIM || height > NVMTL_GFX11_RT_MAX_DIM)
        return NVMTL_GFX11_RENDER_ERR_RT_DIM;

    const uint32_t br = (width & 0xFFFFu) | ((height & 0xFFFFu) << 16);
    const uint32_t tl_wo_dis = (1u << 31); /* WINDOW_OFFSET_DISABLE=1, TL=(0,0) */

    /* Screen scissor: TL=(0,0), BR=(width,height) */
    const uint32_t screen_sc[2] = { 0u, br };
    if ((st = emit_ctx_reg_seq(ib, NVMTL_R_028030_PA_SC_SCREEN_SCISSOR_TL, screen_sc, 2u)) != NVMTL_GFX11_RENDER_OK)
        return st;

    /* Window scissor: WINDOW_OFFSET_DISABLE=1, TL=(0,0), BR=(width,height) */
    const uint32_t win_sc[2] = { tl_wo_dis, br };
    if ((st = emit_ctx_reg_seq(ib, NVMTL_R_028204_PA_SC_WINDOW_SCISSOR_TL, win_sc, 2u)) != NVMTL_GFX11_RENDER_OK)
        return st;

    /* Viewport 0 scissor: WINDOW_OFFSET_DISABLE=1, TL=(0,0), BR=(width,height) */
    const uint32_t vp_sc[2] = { tl_wo_dis, br };
    if ((st = emit_ctx_reg_seq(ib, NVMTL_R_028250_PA_SC_VPORT_SCISSOR_0_TL, vp_sc, 2u)) != NVMTL_GFX11_RENDER_OK)
        return st;

    /* Viewport 0 Z range: [0.0, 1.0] */
    const uint32_t zrange[2] = { f32_to_u32(0.0f), f32_to_u32(1.0f) };
    if ((st = emit_ctx_reg_seq(ib, NVMTL_R_0282D0_PA_SC_VPORT_ZMIN_0, zrange, 2u)) != NVMTL_GFX11_RENDER_OK)
        return st;

    /* Viewport 0 transform: NDC [-1..1]x[-1..1] -> [0..width]x[0..height], Z [0..1] (radv_pipeline_graphics.c:636-649) */
    const float half_w = 0.5f * (float)width;
    const float half_h = 0.5f * (float)height;
    const uint32_t vp_xform[6] = {
        f32_to_u32(half_w), /* XSCALE */
        f32_to_u32(half_w), /* XOFFSET */
        f32_to_u32(half_h), /* YSCALE */
        f32_to_u32(half_h), /* YOFFSET */
        f32_to_u32(1.0f),   /* ZSCALE */
        f32_to_u32(0.0f),   /* ZOFFSET */
    };
    return emit_ctx_reg_seq(ib, NVMTL_R_02843C_PA_CL_VPORT_XSCALE, vp_xform, 6u);
}

/* ---- Stage 3: CB0 Color Target & Blend State (ac_descriptors.c:1305-1512, radv_cmd_buffer.c:4955-4966) ----------- */

nvmtl_gfx11_render_status nvmtl_gfx11_emit_cb0(nvmtl_gfx11_ib *ib, const nvmtl_gfx11_rt_desc *rt,
                                               nvmtl_gfx11_blend_mode blend, uint32_t spi_shader_col_format)
{
    nvmtl_gfx11_render_status st = validate_rt_desc(rt);
    if (st != NVMTL_GFX11_RENDER_OK) return st;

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

    rt_format_info fi;
    if (!get_rt_format_info(rt->format, &fi)) return NVMTL_GFX11_RENDER_ERR_RT_FORMAT;
    const uint32_t cb_color0_view = NVMTL_S_028C6C_SLICE_START(0u) |
                                    NVMTL_S_028C6C_SLICE_MAX_GFX10(0u) |
                                    NVMTL_S_028C6C_MIP_LEVEL_GFX10(0u);
    const uint32_t cb_color0_info = NVMTL_S_028C70_FORMAT_GFX11(fi.cb_format) |
                                    NVMTL_S_028C70_NUMBER_TYPE(fi.number_type) |
                                    NVMTL_S_028C70_COMP_SWAP(fi.comp_swap) |
                                    NVMTL_S_028C70_BLEND_CLAMP(fi.blend_clamp) |
                                    NVMTL_S_028C70_SIMPLE_FLOAT(1u) |
                                    NVMTL_S_028C70_ROUND_MODE(fi.round_mode);
    const uint32_t cb_color0_attrib = NVMTL_S_028C74_NUM_FRAGMENTS_GFX11(0u) |
                                      NVMTL_S_028C74_FORCE_DST_ALPHA_1_GFX11(fi.force_alpha1);
    const uint32_t cb_color0_fdcc = 0u; /* DCC disabled for SW_LINEAR */

    const uint64_t base_256b = rt->gpu_va >> 8;
    const uint32_t cb_color0_base = (uint32_t)(base_256b & 0xFFFFFFFFull);
    const uint32_t cb_color0_base_ext = NVMTL_S_028E40_BASE_256B((uint32_t)(base_256b >> 32));
    const uint32_t pitch_pixels = rt->pitch_bytes / fi.bpp;
    const uint32_t cb_color0_attrib2 = NVMTL_S_028EC0_MIP0_HEIGHT(rt->height - 1u) |
                                       NVMTL_S_028EC0_MIP0_WIDTH(pitch_pixels - 1u) |
                                       NVMTL_S_028EC0_MAX_MIP(0u);
    const uint32_t cb_color0_attrib3 = NVMTL_S_028EE0_MIP0_DEPTH(1u) |
                                       NVMTL_S_028EE0_COLOR_SW_MODE(NVMTL_ADDR_SW_LINEAR) |
                                       NVMTL_S_028EE0_RESOURCE_TYPE(NVMTL_ADDR_RSRC_TEX_2D);

    /* Emit CB_COLOR0_* sequence verbatim from radv_cmd_buffer.c:4955-4966 */
    const uint32_t cb_seq[4] = { cb_color0_view, cb_color0_info, cb_color0_attrib, cb_color0_fdcc };
    if ((st = emit_ctx_reg_seq(ib, NVMTL_R_028C6C_CB_COLOR0_VIEW, cb_seq, 4u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028C60_CB_COLOR0_BASE, cb_color0_base)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028E40_CB_COLOR0_BASE_EXT, cb_color0_base_ext)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028C94_CB_COLOR0_DCC_BASE, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028EA0_CB_COLOR0_DCC_BASE_EXT, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028EC0_CB_COLOR0_ATTRIB2, cb_color0_attrib2)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028EE0_CB_COLOR0_ATTRIB3, cb_color0_attrib3)) != NVMTL_GFX11_RENDER_OK) return st;

    /* CB masks, CB_COLOR_CONTROL, CB_BLEND0_CONTROL */
    if ((st = emit_ctx_reg(ib, NVMTL_R_028238_CB_TARGET_MASK, 0x0000000Fu)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_02823C_CB_SHADER_MASK, 0x0000000Fu)) != NVMTL_GFX11_RENDER_OK) return st;
    const uint32_t cb_color_ctrl = NVMTL_S_028808_MODE(NVMTL_V_028808_CB_NORMAL) |
                                   NVMTL_S_028808_ROP3(NVMTL_V_028808_ROP3_COPY);
    if ((st = emit_ctx_reg(ib, NVMTL_R_028808_CB_COLOR_CONTROL, cb_color_ctrl)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028780_CB_BLEND0_CONTROL, cb_blend0)) != NVMTL_GFX11_RENDER_OK) return st;

    /* RB+ / SX downconvert + blend opt (ac_formats.c:870-879, radv_cmd_buffer.c:3185-3187, 13536).
     * Mirrors ac_set_sx_downconvert_state_for_mrt(): only the FP16_ABGR export needs the 8-bit RB+ downconvert
     * (SRGB RTs keep epsilon 0); 16F/32F/32_ABGR exports need no downconvert. */
    uint32_t sx_downconvert = 0u;
    uint32_t sx_epsilon = 0u;
    if ((spi_shader_col_format & 0xFu) == NVMTL_V_028714_SPI_SHADER_FP16_ABGR) {
        if (fi.cb_format == NVMTL_V_028C70_COLOR_8 ||
            fi.cb_format == NVMTL_V_028C70_COLOR_8_8 ||
            fi.cb_format == NVMTL_V_028C70_COLOR_8_8_8_8) {
            sx_downconvert = NVMTL_V_028754_SX_RT_EXPORT_8_8_8_8;
            if (fi.number_type != NVMTL_V_028C70_NUMBER_SRGB)
                sx_epsilon = NVMTL_V_028758_8BIT_FORMAT_0_5;
        }
    }
    const uint32_t sx_seq[3] = { sx_downconvert, sx_epsilon, 0u };
    if ((st = emit_ctx_reg_seq(ib, NVMTL_R_028754_SX_PS_DOWNCONVERT, sx_seq, 3u)) != NVMTL_GFX11_RENDER_OK) return st;
    return emit_ctx_reg(ib, NVMTL_R_028760_SX_MRT0_BLEND_OPT, sx_mrt0_blend_opt);
}

/* ---- Stage 4: GFX11 NGG-VS (HW GS/ES Stage) Binding (radv_cmd_buffer.c:3416-3535, 4172-4196) --------------------- */

nvmtl_gfx11_render_status nvmtl_gfx11_emit_ngg_vs(nvmtl_gfx11_ib *ib, const nvmtl_gfx11_shader_binding *vs)
{
    nvmtl_gfx11_render_status st = validate_shader_binding(vs);
    if (st != NVMTL_GFX11_RENDER_OK) return st;

    /* Program address: SPI_SHADER_PGM_LO_ES / HI_ES (R_00B320 / R_00B324, radv_shader.c:2130) */
    const uint32_t pgm_es[2] = { (uint32_t)(vs->gpu_va >> 8), (uint32_t)((vs->gpu_va >> 40) & 0xFFu) };
    if ((st = emit_sh_reg_seq(ib, NVMTL_R_00B320_SPI_SHADER_PGM_LO_ES, pgm_es, 2u)) != NVMTL_GFX11_RENDER_OK) return st;

    /* RSRC1/2/3/4_GS (radv_cmd_buffer.c:3417-3422, 3526) */
    const uint32_t rsrc12[2] = { vs->rsrc1, vs->rsrc2 };
    if ((st = emit_sh_reg_seq(ib, NVMTL_R_00B228_SPI_SHADER_PGM_RSRC1_GS, rsrc12, 2u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_sh_reg(ib, NVMTL_R_00B21C_SPI_SHADER_PGM_RSRC3_GS, vs->rsrc3)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_sh_reg(ib, NVMTL_R_00B204_SPI_SHADER_PGM_RSRC4_GS, vs->rsrc4)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_sh_reg(ib, NVMTL_R_00B200_SPI_SHADER_PGM_CHKSUM_GS, 0u)) != NVMTL_GFX11_RENDER_OK) return st;

    /* Optional NGG-VS user SGPRs (SPI_SHADER_USER_DATA_GS_0..) */
    if (vs->user_data_count > 0u) {
        if ((st = emit_sh_reg_seq(ib, NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0,
                                  vs->user_data, vs->user_data_count)) != NVMTL_GFX11_RENDER_OK)
            return st;
    }

    /* NGG pipeline state context registers (radv_cmd_buffer.c:3472-3486, radv_shader.c:1877-1964) */
    if ((st = emit_ctx_reg(ib, NVMTL_R_02881C_PA_CL_VS_OUT_CNTL, 0u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028B90_VGT_GS_INSTANCE_CNT, NVMTL_S_028B90_CNT(1u))) != NVMTL_GFX11_RENDER_OK)
        return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028A84_VGT_PRIMITIVEID_EN, 0u)) != NVMTL_GFX11_RENDER_OK) return st;

    /* SPI_SHADER_IDX_FORMAT (1COMP) + SPI_SHADER_POS_FORMAT (POS0=4COMP) */
    const uint32_t idx_pos[2] = {
        NVMTL_S_028708_IDX0_EXPORT_FORMAT(NVMTL_V_028708_SPI_SHADER_1COMP),
        NVMTL_S_02870C_POS0_EXPORT_FORMAT(NVMTL_V_02870C_SPI_SHADER_4COMP),
    };
    if ((st = emit_ctx_reg_seq(ib, NVMTL_R_028708_SPI_SHADER_IDX_FORMAT, idx_pos, 2u)) != NVMTL_GFX11_RENDER_OK)
        return st;

    /* SPI_VS_OUT_CONFIG: 0 param exports -> VS_EXPORT_COUNT(0) | NO_PC_EXPORT(1) */
    if ((st = emit_ctx_reg(ib, NVMTL_R_0286C4_SPI_VS_OUT_CONFIG,
                           NVMTL_S_0286C4_VS_EXPORT_COUNT(0u) | NVMTL_S_0286C4_NO_PC_EXPORT(1u))) != NVMTL_GFX11_RENDER_OK)
        return st;

    /* GE_MAX_OUTPUT_PER_SUBGROUP (128 verts) & GE_NGG_SUBGRP_CNTL (PRIM_AMP_FACTOR=1) */
    if ((st = emit_ctx_reg(ib, NVMTL_R_0287FC_GE_MAX_OUTPUT_PER_SUBGROUP,
                           NVMTL_S_0287FC_MAX_VERTS_PER_SUBGROUP(128u))) != NVMTL_GFX11_RENDER_OK)
        return st;
    if ((st = emit_ctx_reg(ib, NVMTL_R_028B4C_GE_NGG_SUBGRP_CNTL,
                           NVMTL_S_028B4C_PRIM_AMP_FACTOR(1u) | NVMTL_S_028B4C_THDS_PER_SUBGRP(0u))) != NVMTL_GFX11_RENDER_OK)
        return st;

    /* VGT_SHADER_STAGES_EN (radv_cmd_buffer.c:4172-4196):
     *   ES_EN=REAL(2) | PRIMGEN_EN(1) | MAX_PRIMGRP_IN_WAVE(2) | GS_W32_EN(1) |
     *   PRIMGEN_PASSTHRU_EN(1) | PRIMGEN_PASSTHRU_NO_MSG(1) */
    const uint32_t vgt_stages = NVMTL_S_028B54_ES_EN(NVMTL_V_028B54_ES_STAGE_REAL) |
                                NVMTL_S_028B54_PRIMGEN_EN(1u) |
                                NVMTL_S_028B54_MAX_PRIMGRP_IN_WAVE(2u) |
                                NVMTL_S_028B54_GS_W32_EN(1u) |
                                NVMTL_S_028B54_PRIMGEN_PASSTHRU_EN(1u) |
                                NVMTL_S_028B54_PRIMGEN_PASSTHRU_NO_MSG(1u);
    if ((st = emit_ctx_reg(ib, NVMTL_R_028B54_VGT_SHADER_STAGES_EN, vgt_stages)) != NVMTL_GFX11_RENDER_OK) return st;

    /* UCONFIG NGG registers: GE_CNTL (R_03096C) & GE_PC_ALLOC (R_030980) (radv_cmd_buffer.c:3514, 3531) */
    const uint32_t ge_cntl = NVMTL_S_03096C_PRIMS_PER_SUBGRP(128u) |
                             NVMTL_S_03096C_VERTS_PER_SUBGRP(128u) |
                             NVMTL_S_03096C_PRIM_GRP_SIZE_GFX11(252u);
    if ((st = emit_ucfg_reg(ib, NVMTL_R_03096C_GE_CNTL, ge_cntl)) != NVMTL_GFX11_RENDER_OK) return st;

    /* Phoenix pc_lines = 1024 -> oversub_pc_lines = 256 -> OVERSUB_EN(1) | NUM_PC_LINES(255) (radv_shader.c:1900,1912) */
    const uint32_t ge_pc_alloc = NVMTL_S_030980_OVERSUB_EN(1u) | NVMTL_S_030980_NUM_PC_LINES(255u);
    return emit_ucfg_reg(ib, NVMTL_R_030980_GE_PC_ALLOC, ge_pc_alloc);
}

/* ---- Stage 5: GFX11 Pixel Shader Binding (radv_cmd_buffer.c:4038-4093, 12689) ------------------------------------ */

nvmtl_gfx11_render_status nvmtl_gfx11_emit_ps(nvmtl_gfx11_ib *ib, const nvmtl_gfx11_shader_binding *ps,
                                              uint32_t spi_ps_input_ena, uint32_t spi_ps_input_addr,
                                              uint32_t spi_shader_col_format)
{
    nvmtl_gfx11_render_status st = validate_shader_binding(ps);
    if (st != NVMTL_GFX11_RENDER_OK) return st;

    /* GFX11 hardware requires at least one of PERSP_*, LINEAR_*, or LINE_STIPPLE_TEX enabled (radv_shader.c:3999) */
    if ((spi_ps_input_ena & 0x00FFu) == 0u || (spi_ps_input_addr & 0x00FFu) == 0u)
        return NVMTL_GFX11_RENDER_ERR_SHADER_META;
    if ((spi_shader_col_format & 0xFu) == 0u)
        return NVMTL_GFX11_RENDER_ERR_SHADER_META;

    /* PGM_LO_PS, PGM_HI_PS, RSRC1_PS, RSRC2_PS (4 consecutive SH regs, radv_cmd_buffer.c:4081-4085) */
    const uint32_t ps_pgm[4] = {
        (uint32_t)(ps->gpu_va >> 8),
        (uint32_t)((ps->gpu_va >> 40) & 0xFFu),
        ps->rsrc1,
        ps->rsrc2,
    };
    if ((st = emit_sh_reg_seq(ib, NVMTL_R_00B020_SPI_SHADER_PGM_LO_PS, ps_pgm, 4u)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_sh_reg(ib, NVMTL_R_00B01C_SPI_SHADER_PGM_RSRC3_PS, ps->rsrc3)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_sh_reg(ib, NVMTL_R_00B004_SPI_SHADER_PGM_RSRC4_PS, ps->rsrc4)) != NVMTL_GFX11_RENDER_OK) return st;
    if ((st = emit_sh_reg(ib, NVMTL_R_00B018_SPI_SHADER_PGM_CHKSUM_PS, 0u)) != NVMTL_GFX11_RENDER_OK) return st;

    /* PS user SGPRs (SPI_SHADER_USER_DATA_PS_0..): solid RGBA color in G0 (or future P2 T#/S# table VA) */
    if (ps->user_data_count > 0u) {
        if ((st = emit_sh_reg_seq(ib, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0,
                                  ps->user_data, ps->user_data_count)) != NVMTL_GFX11_RENDER_OK)
            return st;
    }

    /* SPI PS input & export format registers */
    const uint32_t ps_in_ena_addr[2] = { spi_ps_input_ena, spi_ps_input_addr };
    if ((st = emit_ctx_reg_seq(ib, NVMTL_R_0286CC_SPI_PS_INPUT_ENA, ps_in_ena_addr, 2u)) != NVMTL_GFX11_RENDER_OK)
        return st;
    /* SPI_PS_IN_CONTROL: NUM_INTERP=0, PS_W32_EN=1 (bit 15) */
    if ((st = emit_ctx_reg(ib, NVMTL_R_0286D8_SPI_PS_IN_CONTROL,
                           NVMTL_S_0286D8_NUM_INTERP(0u) | NVMTL_S_0286D8_PS_W32_EN(1u))) != NVMTL_GFX11_RENDER_OK)
        return st;
    /* SPI_SHADER_Z_FORMAT (0) + SPI_SHADER_COL_FORMAT */
    const uint32_t z_col[2] = { 0u, spi_shader_col_format };
    return emit_ctx_reg_seq(ib, NVMTL_R_028710_SPI_SHADER_Z_FORMAT, z_col, 2u);
}

/* ---- Stage 6: Draw Emission (radv_cmd_buffer.c:4688, 3807, 11672, 14356) ----------------------------------------- */

nvmtl_gfx11_render_status nvmtl_gfx11_emit_draw_auto(nvmtl_gfx11_ib *ib, uint32_t prim_type,
                                                     uint32_t vertex_count, uint32_t instance_count)
{
    nvmtl_gfx11_render_status st;
    if (vertex_count == 0u || instance_count == 0u)
        return NVMTL_GFX11_RENDER_ERR_DRAW;
    if (prim_type != NVMTL_V_008958_DI_PT_TRILIST && prim_type != NVMTL_V_008958_DI_PT_RECTLIST)
        return NVMTL_GFX11_RENDER_ERR_DRAW;

    /* VGT_PRIMITIVE_TYPE via PKT3_SET_UCONFIG_REG_INDEX idx=1 (radv_cmd_buffer.c:4688, ac_cmdbuf.h:321) */
    if ((st = emit_ucfg_reg_idx(ib, NVMTL_R_030908_VGT_PRIMITIVE_TYPE, 1u, prim_type)) != NVMTL_GFX11_RENDER_OK)
        return st;

    /* VGT_GS_OUT_PRIM_TYPE on GFX11 is UCONFIG R_030998 (radv_cmd_buffer.c:3807): TRISTRIP for triangles */
    if ((st = emit_ucfg_reg(ib, NVMTL_R_030998_VGT_GS_OUT_PRIM_TYPE,
                            NVMTL_S_030998_OUTPRIM_TYPE(NVMTL_V_030998_TRISTRIP))) != NVMTL_GFX11_RENDER_OK)
        return st;

    /* PKT3_NUM_INSTANCES (2 dwords) + PKT3_DRAW_INDEX_AUTO (3 dwords) */
    st = ib_reserve(ib, 5u);
    if (st != NVMTL_GFX11_RENDER_OK) return st;

    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_NUM_INSTANCES, 1u));
    ib_push(ib, instance_count);

    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO, 2u));
    ib_push(ib, vertex_count);
    ib_push(ib, NVMTL_V_0287F0_DI_SRC_SEL_AUTO_INDEX);
    return NVMTL_GFX11_RENDER_OK;
}

/* ---- Stage 7: Post-Draw CB + GL2 Flush Barrier (ac_barrier.c:152-210, ac_cmdbuf_cp.c:165-234) -------------------- */

nvmtl_gfx11_render_status nvmtl_gfx11_emit_cb_flush(nvmtl_gfx11_ib *ib)
{
    /* 2 (EVENT_WRITE FLUSH_AND_INV_CB_META) + 8 (RELEASE_MEM PWS) + 8 (ACQUIRE_MEM PWS) = 18 dwords */
    nvmtl_gfx11_render_status st = ib_reserve(ib, 18u);
    if (st != NVMTL_GFX11_RENDER_OK) return st;

    /* 1. EVENT_WRITE(FLUSH_AND_INV_CB_META): required on GFX11 alongside FLUSH_AND_INV_CB_DATA_TS (ac_barrier.c:152) */
    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_EVENT_WRITE, 1u));
    ib_push(ib, NVMTL_GFX11_EVENT_TYPE(NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_META) |
                NVMTL_GFX11_EVENT_INDEX(0u));

    /* 2. RELEASE_MEM (PWS): FLUSH_AND_INV_CB_DATA_TS | EOP(5) | GLM_WB | GLM_INV | GL2_INV | GL2_WB | SEQ=FWD | PWS */
    const uint32_t rel_w1 = NVMTL_GFX11_S_491_EVENT_TYPE(NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_DATA_TS) |
                            NVMTL_GFX11_S_491_EVENT_INDEX(NVMTL_GFX11_V_491_END_OF_PIPE) |
                            NVMTL_GFX11_S_491_GLM_WB(1u) |
                            NVMTL_GFX11_S_491_GLM_INV(1u) |
                            NVMTL_GFX11_S_491_GL2_INV(1u) |
                            NVMTL_GFX11_S_491_GL2_WB(1u) |
                            NVMTL_GFX11_S_491_SEQ(NVMTL_GFX11_V_491_SEQ_FORWARD) |
                            NVMTL_GFX11_S_491_PWS_ENABLE(1u);
    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u));
    ib_push(ib, rel_w1);
    ib_push(ib, 0u); /* DST_SEL / INT_SEL / DATA_SEL = 0 (PWS-only, no memory fence write) */
    ib_push(ib, 0u); /* ADDRESS_LO */
    ib_push(ib, 0u); /* ADDRESS_HI */
    ib_push(ib, 0u); /* DATA_LO */
    ib_push(ib, 0u); /* DATA_HI */
    ib_push(ib, 0u); /* INT_CTXID */

    /* 3. ACQUIRE_MEM (PWS): wait in CP_ME for last TS event (count=0) (ac_cmdbuf_cp.c:166-176) */
    const uint32_t acq_w1 = NVMTL_GFX11_S_581B_PWS_STAGE_SEL(NVMTL_GFX11_V_581B_CP_ME) |
                            NVMTL_GFX11_S_581B_PWS_COUNTER_SEL(NVMTL_GFX11_V_581B_TS_SELECT) |
                            NVMTL_GFX11_S_581B_PWS_ENA2(1u) |
                            NVMTL_GFX11_S_581B_PWS_COUNT(0u);
    ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_ACQUIRE_MEM, 7u));
    ib_push(ib, acq_w1);
    ib_push(ib, 0xFFFFFFFFu); /* GCR_SIZE */
    ib_push(ib, 0x01FFFFFFu); /* GCR_SIZE_HI */
    ib_push(ib, 0u);          /* GCR_BASE_LO */
    ib_push(ib, 0u);          /* GCR_BASE_HI */
    ib_push(ib, NVMTL_GFX11_S_586B_PWS_ENA(1u));
    ib_push(ib, 0u);          /* GCR_CNTL (already performed in RELEASE_MEM) */

    return NVMTL_GFX11_RENDER_OK;
}

/* ---- Full G0 Render IB Builder ----------------------------------------------------------------------------------- */

nvmtl_gfx11_render_status nvmtl_gfx11_encode_render_ib(nvmtl_gfx11_ib *ib, const nvmtl_gfx11_render_draw_desc *desc)
{
    if (!ib || !desc) return NVMTL_GFX11_RENDER_ERR_ARG;

    const size_t saved_ndw = ib->ndw;
    nvmtl_gfx11_render_status st;

    if ((st = nvmtl_gfx11_emit_preamble(ib)) != NVMTL_GFX11_RENDER_OK) goto fail;
    if ((st = nvmtl_gfx11_emit_viewport_scissor(ib, desc->rt.width, desc->rt.height)) != NVMTL_GFX11_RENDER_OK) goto fail;
    if ((st = nvmtl_gfx11_emit_cb0(ib, &desc->rt, desc->blend, desc->spi_shader_col_format)) != NVMTL_GFX11_RENDER_OK) goto fail;
    if ((st = nvmtl_gfx11_emit_ngg_vs(ib, &desc->ngg_vs)) != NVMTL_GFX11_RENDER_OK) goto fail;
    if ((st = nvmtl_gfx11_emit_ps(ib, &desc->ps, desc->spi_ps_input_ena,
                                  desc->spi_ps_input_addr, desc->spi_shader_col_format)) != NVMTL_GFX11_RENDER_OK) goto fail;
    if ((st = nvmtl_gfx11_emit_draw_auto(ib, desc->prim_type, desc->vertex_count, desc->instance_count)) != NVMTL_GFX11_RENDER_OK) goto fail;
    if ((st = nvmtl_gfx11_emit_cb_flush(ib)) != NVMTL_GFX11_RENDER_OK) goto fail;

    return NVMTL_GFX11_RENDER_OK;

fail:
    ib->ndw = saved_ndw;
    return st;
}

/* ---- Strict Fail-Closed GFX11 IP_GFX CP Packet-Walk Validator ---------------------------------------------------- */

static nvmtl_gfx11_render_status fail_val(nvmtl_gfx11_validate_info *info, uint32_t dw, const char *reason)
{
    info->first_bad_dw = dw;
    info->error_reason = reason;
    return NVMTL_GFX11_RENDER_ERR_VALIDATE;
}

nvmtl_gfx11_render_status nvmtl_pm4_gfx11_render_validate_ib(const uint32_t *ib, size_t ndw,
                                                             nvmtl_gfx11_validate_info *info_out)
{
    nvmtl_gfx11_validate_info local;
    memset(&local, 0, sizeof local);
    nvmtl_gfx11_validate_info *info = info_out ? info_out : &local;
    memset(info, 0, sizeof *info);

    if (!ib || ndw == 0u)
        return fail_val(info, 0u, "empty or null IB");

    int saw_cb0_base = 0, saw_cb0_info = 0, saw_cb0_attrib2 = 0, saw_cb0_attrib3 = 0;
    int saw_es_pgm = 0, saw_gs_rsrc1 = 0, saw_gs_rsrc2 = 0, saw_vgt_stages_ngg = 0, saw_ge_cntl = 0;
    int saw_ps_pgm = 0, saw_ps_rsrc1 = 0, saw_ps_rsrc2 = 0, saw_ps_in_ctrl = 0, saw_col_fmt = 0;
    int saw_vgt_prim = 0, saw_num_inst = 0;
    int saw_rel_cb_ts = 0, saw_acq_after_draw = 0;

    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t type = hdr >> 30;
        if (type != NVMTL_GFX11_PKT3_TYPE3)
            return fail_val(info, (uint32_t)pos, "non-Type3 PM4 packet");

        /* Bit 1 is SHADER_TYPE (1 = compute/MEC). Reject MEC-flagged packets on GFX render IB. */
        if ((hdr & NVMTL_GFX11_PKT3_SHADER_TYPE_COMPUTE) != 0u)
            return fail_val(info, (uint32_t)pos, "compute/MEC shader_type bit set on IP_GFX render IB");

        /* Bit 0 is predicate, bits [7:2] reserved/must be 0 in standard GFX11 packets. */
        if ((hdr & 0x000000FCu) != 0u)
            return fail_val(info, (uint32_t)pos, "reserved header bits set");

        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t count_field = (hdr >> 16) & 0x3FFFu;
        /* Special case: 0xFFFF1000 is 1-dword NOP (count_field == 0x3FFF, 0 payload). */
        uint32_t payload_dw = (op == NVMTL_GFX11_PKT3_NOP && count_field == 0x3FFFu) ? 0u : (count_field + 1u);
        if (pos + 1u + (size_t)payload_dw > ndw)
            return fail_val(info, (uint32_t)pos, "truncated packet exceeds IB length");

        info->packet_count++;

        switch (op) {
        case NVMTL_GFX11_PKT3_NOP:
            break;

        case NVMTL_GFX11_PKT3_CONTEXT_CONTROL:
            if (payload_dw != 2u)
                return fail_val(info, (uint32_t)pos, "CONTEXT_CONTROL must have 2 payload dwords");
            if (info->saw_draw)
                return fail_val(info, (uint32_t)pos, "CONTEXT_CONTROL emitted after draw");
            info->saw_context_control = 1;
            break;

        case NVMTL_GFX11_PKT3_CLEAR_STATE:
            /* GFX11 does not use CLEAR_STATE (ac_gpu_info.c:1126 has_clear_state=false). Reject fail-closed. */
            return fail_val(info, (uint32_t)pos, "PKT3_CLEAR_STATE unsupported on GFX11");

        case NVMTL_GFX11_PKT3_DISPATCH_DIRECT:
        case NVMTL_GFX11_PKT3_DISPATCH_INDIRECT:
        case NVMTL_GFX11_PKT3_SET_SH_REG_INDEX:
            return fail_val(info, (uint32_t)pos, "MEC/compute-only packet rejected on IP_GFX render IB");

        case NVMTL_GFX11_PKT3_SET_CONTEXT_REG: {
            if (payload_dw < 2u)
                return fail_val(info, (uint32_t)pos, "SET_CONTEXT_REG needs reg offset + >=1 value");
            const uint32_t raw_idx = ib[pos + 1u];
            const uint32_t reg_idx = raw_idx & 0xFFFFu;
            if ((raw_idx & 0x0FFF0000u) != 0u)
                return fail_val(info, (uint32_t)pos, "SET_CONTEXT_REG reserved index bits set");
            const uint32_t nvals = payload_dw - 1u;
            const uint32_t base_reg = NVMTL_GFX11_CONTEXT_REG_BASE + (reg_idx << 2);
            if (base_reg < NVMTL_GFX11_CONTEXT_REG_BASE ||
                base_reg + nvals * 4u > NVMTL_GFX11_CONTEXT_REG_END)
                return fail_val(info, (uint32_t)pos, "SET_CONTEXT_REG address out of context space");

            info->context_reg_writes += nvals;
            for (uint32_t i = 0; i < nvals; i++) {
                const uint32_t r = base_reg + i * 4u;
                const uint32_t v = ib[pos + 2u + i];
                if (r == NVMTL_R_028C60_CB_COLOR0_BASE) {
                    if (v != 0u) saw_cb0_base = 1;
                } else if (r == NVMTL_R_028C70_CB_COLOR0_INFO) {
                    if ((v & 0x1Fu) != 0u) saw_cb0_info = 1;
                } else if (r == NVMTL_R_028EC0_CB_COLOR0_ATTRIB2) {
                    saw_cb0_attrib2 = 1;
                } else if (r == NVMTL_R_028EE0_CB_COLOR0_ATTRIB3) {
                    saw_cb0_attrib3 = 1;
                } else if (r == NVMTL_R_028B54_VGT_SHADER_STAGES_EN) {
                    /* GFX11 NGG-VS requires PRIMGEN_EN (bit 13) and GS_W32_EN (bit 22) */
                    if ((v & NVMTL_S_028B54_PRIMGEN_EN(1u)) == 0u)
                        return fail_val(info, (uint32_t)pos, "VGT_SHADER_STAGES_EN missing PRIMGEN_EN on GFX11");
                    saw_vgt_stages_ngg = 1;
                } else if (r == NVMTL_R_0286D8_SPI_PS_IN_CONTROL) {
                    saw_ps_in_ctrl = 1;
                } else if (r == NVMTL_R_028714_SPI_SHADER_COL_FORMAT) {
                    if ((v & 0xFu) != 0u) saw_col_fmt = 1;
                }
            }
            break;
        }

        case NVMTL_GFX11_PKT3_SET_SH_REG: {
            if (payload_dw < 2u)
                return fail_val(info, (uint32_t)pos, "SET_SH_REG needs reg offset + >=1 value");
            const uint32_t raw_idx = ib[pos + 1u];
            if ((raw_idx & 0xFFFF0000u) != 0u)
                return fail_val(info, (uint32_t)pos, "SET_SH_REG reserved index bits set");
            const uint32_t nvals = payload_dw - 1u;
            const uint32_t base_reg = NVMTL_GFX11_SH_REG_BASE + (raw_idx << 2);
            if (base_reg < NVMTL_GFX11_SH_REG_BASE ||
                base_reg + nvals * 4u > NVMTL_GFX11_SH_REG_END)
                return fail_val(info, (uint32_t)pos, "SET_SH_REG address out of SH space");

            info->sh_reg_writes += nvals;
            for (uint32_t i = 0; i < nvals; i++) {
                const uint32_t r = base_reg + i * 4u;
                /* Reject legacy HW VS registers (0xB100..0xB1FF) on GFX11! */
                if (r >= 0x0000B100u && r < 0x0000B200u)
                    return fail_val(info, (uint32_t)pos, "legacy HW VS SH register forbidden on GFX11 (use NGG GS/ES)");
                /* Reject compute SH registers (0xB800..0xBFFF) on pure render IB! */
                if (r >= 0x0000B800u)
                    return fail_val(info, (uint32_t)pos, "compute SH register forbidden on IP_GFX render IB");

                if (r == NVMTL_R_00B320_SPI_SHADER_PGM_LO_ES) saw_es_pgm = 1;
                else if (r == NVMTL_R_00B228_SPI_SHADER_PGM_RSRC1_GS) saw_gs_rsrc1 = 1;
                else if (r == NVMTL_R_00B22C_SPI_SHADER_PGM_RSRC2_GS) saw_gs_rsrc2 = 1;
                else if (r == NVMTL_R_00B020_SPI_SHADER_PGM_LO_PS) saw_ps_pgm = 1;
                else if (r == NVMTL_R_00B028_SPI_SHADER_PGM_RSRC1_PS) saw_ps_rsrc1 = 1;
                else if (r == NVMTL_R_00B02C_SPI_SHADER_PGM_RSRC2_PS) saw_ps_rsrc2 = 1;
            }
            break;
        }

        case NVMTL_GFX11_PKT3_SET_UCONFIG_REG:
        case NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX: {
            if (payload_dw < 2u)
                return fail_val(info, (uint32_t)pos, "SET_UCONFIG_REG needs reg offset + >=1 value");
            const uint32_t raw_idx = ib[pos + 1u];
            const uint32_t reg_idx = raw_idx & 0xFFFFu;
            const uint32_t idx_sel = raw_idx >> 28;
            if ((raw_idx & 0x0FFF0000u) != 0u)
                return fail_val(info, (uint32_t)pos, "SET_UCONFIG_REG reserved index bits set");
            if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG && idx_sel != 0u)
                return fail_val(info, (uint32_t)pos, "SET_UCONFIG_REG unexpected index bits");
            if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX && idx_sel == 0u)
                return fail_val(info, (uint32_t)pos, "SET_UCONFIG_REG_INDEX requires non-zero index");
            const uint32_t nvals = payload_dw - 1u;
            const uint32_t base_reg = NVMTL_GFX11_UCONFIG_REG_BASE + (reg_idx << 2);
            if (base_reg < NVMTL_GFX11_UCONFIG_REG_BASE ||
                base_reg + nvals * 4u > NVMTL_GFX11_UCONFIG_REG_END)
                return fail_val(info, (uint32_t)pos, "SET_UCONFIG_REG address out of UCONFIG space");

            info->uconfig_reg_writes += nvals;
            for (uint32_t i = 0; i < nvals; i++) {
                const uint32_t r = base_reg + i * 4u;
                if (r == NVMTL_R_030908_VGT_PRIMITIVE_TYPE) saw_vgt_prim = 1;
                else if (r == NVMTL_R_03096C_GE_CNTL) saw_ge_cntl = 1;
            }
            break;
        }

        case NVMTL_GFX11_PKT3_NUM_INSTANCES:
            if (payload_dw != 1u || ib[pos + 1u] == 0u)
                return fail_val(info, (uint32_t)pos, "NUM_INSTANCES must have 1 non-zero payload dword");
            saw_num_inst = 1;
            break;

        case NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO:
            if (payload_dw != 2u)
                return fail_val(info, (uint32_t)pos, "DRAW_INDEX_AUTO must have 2 payload dwords");
            if (ib[pos + 1u] == 0u)
                return fail_val(info, (uint32_t)pos, "DRAW_INDEX_AUTO vertex_count is 0");
            if ((ib[pos + 2u] & 0x3u) != NVMTL_V_0287F0_DI_SRC_SEL_AUTO_INDEX)
                return fail_val(info, (uint32_t)pos, "DRAW_INDEX_AUTO initiator missing DI_SRC_SEL_AUTO_INDEX");

            /* Ordering invariants before draw */
            if (!info->saw_context_control)
                return fail_val(info, (uint32_t)pos, "draw emitted before CONTEXT_CONTROL preamble");
            if (!(saw_cb0_base && saw_cb0_info && saw_cb0_attrib2 && saw_cb0_attrib3))
                return fail_val(info, (uint32_t)pos, "draw emitted with incomplete CB0 state");
            if (!(saw_es_pgm && saw_gs_rsrc1 && saw_gs_rsrc2 && saw_vgt_stages_ngg && saw_ge_cntl))
                return fail_val(info, (uint32_t)pos, "draw emitted with incomplete GFX11 NGG-VS (GS/ES) state");
            if (!(saw_ps_pgm && saw_ps_rsrc1 && saw_ps_rsrc2 && saw_ps_in_ctrl && saw_col_fmt))
                return fail_val(info, (uint32_t)pos, "draw emitted with incomplete PS state");
            if (!saw_vgt_prim || !saw_num_inst)
                return fail_val(info, (uint32_t)pos, "draw emitted without VGT_PRIMITIVE_TYPE or NUM_INSTANCES");

            info->saw_draw = 1;
            info->draw_count++;
            /* Reset flush markers so every draw must be followed by a flush */
            saw_rel_cb_ts = 0;
            saw_acq_after_draw = 0;
            break;

        case NVMTL_GFX11_PKT3_EVENT_WRITE:
            if (payload_dw != 1u && payload_dw != 3u)
                return fail_val(info, (uint32_t)pos, "EVENT_WRITE unexpected payload length");
            break;

        case NVMTL_GFX11_PKT3_RELEASE_MEM: {
            if (payload_dw != 7u)
                return fail_val(info, (uint32_t)pos, "RELEASE_MEM must have 7 payload dwords");
            const uint32_t w1 = ib[pos + 1u];
            const uint32_t ev_type = w1 & 0x3Fu;
            if (info->saw_draw &&
                (ev_type == NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_DATA_TS ||
                 ev_type == NVMTL_GFX11_V_028A90_CACHE_FLUSH_AND_INV_TS) &&
                (w1 & NVMTL_GFX11_S_491_GL2_WB(1u)) != 0u) {
                saw_rel_cb_ts = 1;
            }
            break;
        }

        case NVMTL_GFX11_PKT3_ACQUIRE_MEM: {
            if (payload_dw != 7u)
                return fail_val(info, (uint32_t)pos, "ACQUIRE_MEM must have 7 payload dwords");
            if (info->saw_draw) {
                const uint32_t w1 = ib[pos + 1u];
                const uint32_t w6 = ib[pos + 6u];
                const uint32_t w7 = ib[pos + 7u];
                const int is_pws = ((w1 & NVMTL_GFX11_S_581B_PWS_ENA2(1u)) != 0u) &&
                                   ((w6 & NVMTL_GFX11_S_586B_PWS_ENA(1u)) != 0u);
                const int is_gcr_wb = (w7 & NVMTL_GFX11_S_587_GL2_WB(1u)) != 0u;
                if (is_pws || is_gcr_wb)
                    saw_acq_after_draw = 1;
            }
            break;
        }

        default:
            return fail_val(info, (uint32_t)pos, "unknown or disallowed PM4 opcode on IP_GFX render IB");
        }

        pos += 1u + (size_t)payload_dw;
    }

    info->saw_cb0 = (saw_cb0_base && saw_cb0_info && saw_cb0_attrib2 && saw_cb0_attrib3);
    info->saw_ngg_gs = (saw_es_pgm && saw_gs_rsrc1 && saw_gs_rsrc2 && saw_vgt_stages_ngg && saw_ge_cntl);
    info->saw_ps = (saw_ps_pgm && saw_ps_rsrc1 && saw_ps_rsrc2 && saw_ps_in_ctrl && saw_col_fmt);
    info->saw_cb_flush = (saw_rel_cb_ts && saw_acq_after_draw);

    if (!info->saw_draw)
        return fail_val(info, (uint32_t)ndw, "render IB contains no DRAW_INDEX_AUTO");
    if (!info->saw_cb_flush)
        return fail_val(info, (uint32_t)ndw, "render IB missing post-draw CB+GL2 flush (RELEASE_MEM + ACQUIRE_MEM)");

    return NVMTL_GFX11_RENDER_OK;
}
