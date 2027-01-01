/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_render_g1_exec.c - Standalone Pure-C11 Native Render G1a/G1b Compositor
 * PM4 Executor, Built-in CP Packet Validator, Stage 3 Phase 9 VS/PS Binder, and
 * Shadow Dry-Run Profiler (Item 148).
 *
 * Pure C11 (<math.h>, <stdio.h>, <string.h> only). ZERO Objective-C, ZERO Vulkan,
 * ZERO Mesa runtime, ZERO IOKit calls, ZERO live GPU submissions.
 */
#include "nvmtl_native_render_g1_exec.h"
#include "nvmtl_air_nir_abi.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* ---- Internal Low-Level PM4 Emitters ----------------------------------------------------------------------------- */

static uint32_t g1_f32_to_u32(float f)
{
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof u);
    return u;
}

static nvmtl_g1_exec_status g1_ib_reserve(nvmtl_gfx11_ib *ib, size_t need)
{
    if (!ib || !ib->buf) return NVMTL_G1_EXEC_ERR_ARG;
    if (ib->ndw > ib->cap_dw || need > ib->cap_dw - ib->ndw)
        return NVMTL_G1_EXEC_ERR_OVERFLOW;
    return NVMTL_G1_EXEC_OK;
}

static inline void g1_ib_push(nvmtl_gfx11_ib *ib, uint32_t w)
{
    ib->buf[ib->ndw++] = w;
}

static nvmtl_g1_exec_status g1_emit_ctx_reg(nvmtl_gfx11_ib *ib, uint32_t reg, uint32_t val)
{
    if (reg < NVMTL_GFX11_CONTEXT_REG_BASE || reg >= NVMTL_GFX11_CONTEXT_REG_END || (reg & 3u) != 0u)
        return NVMTL_G1_EXEC_ERR_ARG;
    nvmtl_g1_exec_status st = g1_ib_reserve(ib, 3u);
    if (st != NVMTL_G1_EXEC_OK) return st;
    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 2u));
    g1_ib_push(ib, NVMTL_GFX11_CTX_IDX(reg));
    g1_ib_push(ib, val);
    return NVMTL_G1_EXEC_OK;
}

static nvmtl_g1_exec_status g1_emit_ctx_reg_seq(nvmtl_gfx11_ib *ib, uint32_t reg,
                                                const uint32_t *vals, uint32_t count)
{
    if (!vals || count == 0u || count > 64u) return NVMTL_G1_EXEC_ERR_ARG;
    if (reg < NVMTL_GFX11_CONTEXT_REG_BASE || (reg & 3u) != 0u ||
        reg + count * 4u > NVMTL_GFX11_CONTEXT_REG_END)
        return NVMTL_G1_EXEC_ERR_ARG;
    nvmtl_g1_exec_status st = g1_ib_reserve(ib, (size_t)count + 2u);
    if (st != NVMTL_G1_EXEC_OK) return st;
    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_CONTEXT_REG, count + 1u));
    g1_ib_push(ib, NVMTL_GFX11_CTX_IDX(reg));
    for (uint32_t i = 0u; i < count; i++)
        g1_ib_push(ib, vals[i]);
    return NVMTL_G1_EXEC_OK;
}

static nvmtl_g1_exec_status g1_emit_sh_reg(nvmtl_gfx11_ib *ib, uint32_t reg, uint32_t val)
{
    if (reg < NVMTL_GFX11_SH_REG_BASE || reg >= NVMTL_GFX11_SH_REG_END || (reg & 3u) != 0u)
        return NVMTL_G1_EXEC_ERR_ARG;
    nvmtl_g1_exec_status st = g1_ib_reserve(ib, 3u);
    if (st != NVMTL_G1_EXEC_OK) return st;
    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_SH_REG, 2u));
    g1_ib_push(ib, NVMTL_GFX11_SH_IDX(reg));
    g1_ib_push(ib, val);
    return NVMTL_G1_EXEC_OK;
}

static nvmtl_g1_exec_status g1_emit_sh_reg_seq(nvmtl_gfx11_ib *ib, uint32_t reg,
                                               const uint32_t *vals, uint32_t count)
{
    if (!vals || count == 0u || count > 64u) return NVMTL_G1_EXEC_ERR_ARG;
    if (reg < NVMTL_GFX11_SH_REG_BASE || (reg & 3u) != 0u ||
        reg + count * 4u > NVMTL_GFX11_SH_REG_END)
        return NVMTL_G1_EXEC_ERR_ARG;
    nvmtl_g1_exec_status st = g1_ib_reserve(ib, (size_t)count + 2u);
    if (st != NVMTL_G1_EXEC_OK) return st;
    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_SH_REG, count + 1u));
    g1_ib_push(ib, NVMTL_GFX11_SH_IDX(reg));
    for (uint32_t i = 0u; i < count; i++)
        g1_ib_push(ib, vals[i]);
    return NVMTL_G1_EXEC_OK;
}

static nvmtl_g1_exec_status g1_emit_ucfg_reg(nvmtl_gfx11_ib *ib, uint32_t reg, uint32_t val)
{
    if (reg < NVMTL_GFX11_UCONFIG_REG_BASE || reg >= NVMTL_GFX11_UCONFIG_REG_END || (reg & 3u) != 0u)
        return NVMTL_G1_EXEC_ERR_ARG;
    nvmtl_g1_exec_status st = g1_ib_reserve(ib, 3u);
    if (st != NVMTL_G1_EXEC_OK) return st;
    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG, 2u));
    g1_ib_push(ib, NVMTL_GFX11_UCFG_IDX(reg));
    g1_ib_push(ib, val);
    return NVMTL_G1_EXEC_OK;
}

static nvmtl_g1_exec_status g1_emit_ucfg_reg_seq(nvmtl_gfx11_ib *ib, uint32_t reg,
                                                 const uint32_t *vals, uint32_t count)
{
    if (!vals || count == 0u || count > 64u) return NVMTL_G1_EXEC_ERR_ARG;
    if (reg < NVMTL_GFX11_UCONFIG_REG_BASE || (reg & 3u) != 0u ||
        reg + count * 4u > NVMTL_GFX11_UCONFIG_REG_END)
        return NVMTL_G1_EXEC_ERR_ARG;
    nvmtl_g1_exec_status st = g1_ib_reserve(ib, (size_t)count + 2u);
    if (st != NVMTL_G1_EXEC_OK) return st;
    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG, count + 1u));
    g1_ib_push(ib, NVMTL_GFX11_UCFG_IDX(reg));
    for (uint32_t i = 0u; i < count; i++)
        g1_ib_push(ib, vals[i]);
    return NVMTL_G1_EXEC_OK;
}

static nvmtl_g1_exec_status g1_emit_ucfg_reg_idx(nvmtl_gfx11_ib *ib, uint32_t reg,
                                                 uint32_t idx, uint32_t val)
{
    if (reg < NVMTL_GFX11_UCONFIG_REG_BASE || reg >= NVMTL_GFX11_UCONFIG_REG_END || (reg & 3u) != 0u)
        return NVMTL_G1_EXEC_ERR_ARG;
    if (idx == 0u || idx > 0xFu) return NVMTL_G1_EXEC_ERR_ARG;
    nvmtl_g1_exec_status st = g1_ib_reserve(ib, 3u);
    if (st != NVMTL_G1_EXEC_OK) return st;
    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX, 2u));
    g1_ib_push(ib, NVMTL_GFX11_UCFG_IDX(reg) | (idx << 28));
    g1_ib_push(ib, val);
    return NVMTL_G1_EXEC_OK;
}

static int g1_is_valid_va(uint64_t va, uint32_t align)
{
    if (va == 0ull) return 0;
    if (align > 1u && (va & ((uint64_t)align - 1ull)) != 0ull) return 0;
    const uint64_t upper = va >> 47;
    return (upper == 0ull || upper == 0x1FFFFull);
}

static int g1_is_valid_va_span(uint64_t va, uint32_t align, uint32_t bytes)
{
    const uint64_t last = bytes - 1u;
    return g1_is_valid_va(va, align) && va <= UINT64_MAX - last &&
           g1_is_valid_va(va + last, 1u);
}

static int g1_is_valid_attr_ring(uint64_t va, uint32_t bytes)
{
    /* GFX11 SPI_ATTRIBUTE_RING_BASE (R_031118) encodes VA[47:16] = (uint32_t)(va >> 16)
     * per Mesa ac_cmdbuf_cp.c:306, requiring high GPUVM window (hi32 == 0xFFFF8000 on
     * PhxBringup), 64 KiB alignment, and size in [64 KiB..16 MiB]. lo32 == 0 (va_high_first
     * 0xFFFF800000000000) is valid and encodes to 0x80000000. */
    if (!g1_is_valid_va(va, NVMTL_G1_ATTR_RING_ALIGN)) return 0;
    if ((uint32_t)(va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) return 0;
    if (bytes < NVMTL_G1_ATTR_RING_MIN_BYTES || bytes > NVMTL_G1_ATTR_RING_MAX_BYTES) return 0;
    if ((bytes & (NVMTL_G1_ATTR_RING_ALIGN - 1u)) != 0u) return 0;
    const uint64_t lo32 = va & 0xFFFFFFFFull;
    if (lo32 + (uint64_t)bytes > 0x100000000ull) return 0;
    return 1;
}

/* ---- Status Name & Stage 3 Phase 9 Default Shader Initializers --------------------------------------------------- */

const char *nvmtl_g1_exec_status_name(nvmtl_g1_exec_status st)
{
    switch (st) {
    case NVMTL_G1_EXEC_OK:               return "ok";
    case NVMTL_G1_EXEC_ERR_ARG:          return "bad argument";
    case NVMTL_G1_EXEC_ERR_FALLBACK:     return "pre-flight gate failed closed (RADV fallback)";
    case NVMTL_G1_EXEC_ERR_BARRIER_PLAN: return "barrier planner overflow or failure";
    case NVMTL_G1_EXEC_ERR_ATTR_RING:    return "invalid or missing SPI attribute ring";
    case NVMTL_G1_EXEC_ERR_SHADER_META:  return "invalid VS/PS shader metadata or Wave32 violation";
    case NVMTL_G1_EXEC_ERR_TEX_DESC:     return "failed to encode P2 T#/S# descriptor";
    case NVMTL_G1_EXEC_ERR_FENCE:        return "invalid or misaligned fence VA";
    case NVMTL_G1_EXEC_ERR_SCRATCH:      return "invalid, missing, or undersized graphics scratch ring";
    case NVMTL_G1_EXEC_ERR_OVERFLOW:     return "IB buffer overflow";
    case NVMTL_G1_EXEC_ERR_VALIDATE:     return "IB validation failed";
    }
    return "unknown";
}

/* Register values cross-checked against docs/STAGE3-AIR-NIR-GRAPHICS-VS-PS.md §3
 * (dual-tree verified on Mesa build-dbg and release build for gfx1103 Wave32). */

void nvmtl_g1_exec_init_phase9_quad_vs(nvmtl_g1_exec_vs_shader *out, uint64_t isa_va)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->isa_va                = isa_va;
    out->wave_size             = 32u;
    out->rsrc1                 = 0x082C0003u;
    out->rsrc2                 = 0x0000000Du;
    out->rsrc3                 = 0x003FFFFFu;
    out->rsrc4                 = 0x03800001u;
    out->spi_vs_out_config     = 0x00000000u; /* VS_EXPORT_COUNT=0 (1 param), NO_PC_EXPORT=0 */
    out->spi_shader_pos_format = 0x00000004u; /* POS0 = 4COMP */
    out->pa_cl_vs_out_cntl     = 0x00000000u;
    out->vs_param_exports      = 1u;
    out->vs_has_attr_ring      = 1u;
    out->user_sgpr_count       = 6u;          /* 2-dw uniform buf BDA + 4-dw attr_ring V# */
    out->scratch_bytes_per_wave = 2304u;      /* Phase 9 gfx_vs_quad_pos_uv.ll (RSRC2=0x0D has SCRATCH_EN=1) */
}

void nvmtl_g1_exec_init_phase9_solid_ps(nvmtl_g1_exec_ps_shader *out, uint64_t isa_va)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->isa_va                = isa_va;
    out->wave_size             = 32u;
    out->rsrc1                 = 0x002C0001u;
    out->rsrc2                 = 0x00000004u;
    out->rsrc3                 = 0x007F003Fu;
    out->rsrc4                 = 0x00020000u;
    out->spi_ps_input_ena      = 0x00000002u; /* PERSP_CENTER_ENA */
    out->spi_ps_input_addr     = 0x00000002u;
    out->spi_ps_in_control     = 0x00008000u; /* NUM_INTERP=0 | PS_W32_EN=1 */
    out->spi_shader_col_format = NVMTL_V_028714_SPI_SHADER_FP16_ABGR;
    out->cb_shader_mask        = 0x0000000Fu;
    out->spi_baryc_cntl        = 0x00020000u; /* POS_FLOAT_LOCATION=2 (sample) when !ps_uses_frag_coord */
    out->db_shader_control     = 0x00000010u; /* EARLY_Z_THEN_LATE_Z */
    out->n_ps_input_cntl       = 0u;
    out->has_discard           = 0u;
    out->has_textures          = 0u;
    out->user_sgpr_count       = 2u;          /* 2-dw uniform buf BDA (or 4-dw inline RGBA) */
    out->scratch_bytes_per_wave = 0u;         /* Phase 9 gfx_ps_solid_color.ll (RSRC2=0x04, SCRATCH_EN=0) */
}

void nvmtl_g1_exec_init_phase9_textured_ps(nvmtl_g1_exec_ps_shader *out, uint64_t isa_va)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->isa_va                = isa_va;
    out->wave_size             = 32u;
    out->rsrc1                 = 0x022CC001u;
    out->rsrc2                 = 0x00000009u;
    out->rsrc3                 = 0x007F003Fu;
    out->rsrc4                 = 0x00040000u;
    out->spi_ps_input_ena      = 0x00000002u; /* PERSP_CENTER_ENA */
    out->spi_ps_input_addr     = 0x00000002u;
    out->spi_ps_in_control     = 0x00008001u; /* NUM_INTERP=1 | PS_W32_EN=1 */
    out->spi_shader_col_format = NVMTL_V_028714_SPI_SHADER_FP16_ABGR;
    out->cb_shader_mask        = 0x0000000Fu;
    out->spi_baryc_cntl        = 0x00020000u; /* POS_FLOAT_LOCATION=2 (sample) when !ps_uses_frag_coord */
    out->db_shader_control     = 0x00000010u; /* EARLY_Z_THEN_LATE_Z */
    out->n_ps_input_cntl       = 1u;
    out->ps_input_cntl[0]      = 0x00000000u; /* OFFSET=0, smooth perspective */
    out->has_discard           = 0u;
    out->has_textures          = 1u;
    out->user_sgpr_count       = 4u;          /* 2-dw uniform BDA + 2-dw Set-0 T#/S# BDA */
    out->scratch_bytes_per_wave = 1024u;      /* Phase 9 gfx_ps_textured_quad.ll (RSRC2=0x09 has SCRATCH_EN=1) */
}

void nvmtl_g1_exec_init_phase9_rounded_rect_ps(nvmtl_g1_exec_ps_shader *out, uint64_t isa_va)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->isa_va                = isa_va;
    out->wave_size             = 32u;
    out->rsrc1                 = 0x002CC001u;
    out->rsrc2                 = 0x00000004u;
    out->rsrc3                 = 0x007F003Fu;
    out->rsrc4                 = 0x00040000u;
    out->spi_ps_input_ena      = 0x00000F02u; /* PERSP_CENTER_ENA | POS_X/Y/Z/W_FLOAT_ENA (GFX11 invariant) */
    out->spi_ps_input_addr     = 0x00000F02u;
    out->spi_ps_in_control     = 0x00008000u; /* NUM_INTERP=0 | PS_W32_EN=1 */
    out->spi_shader_col_format = NVMTL_V_028714_SPI_SHADER_FP16_ABGR;
    out->cb_shader_mask        = 0x0000000Fu;
    out->spi_baryc_cntl        = 0x00000000u;
    out->db_shader_control     = 0x00000050u; /* EARLY_Z_THEN_LATE_Z | KILL_ENABLE (discard) */
    out->n_ps_input_cntl       = 0u;
    out->has_discard           = 1u;
    out->has_textures          = 0u;
    out->user_sgpr_count       = 2u;          /* 2-dw rounded-rect uniform buf BDA */
    out->scratch_bytes_per_wave = 0u;         /* Phase 9 gfx_ps_rounded_rect_mask.ll (RSRC2=0x04, SCRATCH_EN=0) */
}

/* ---- Attribute-Ring V# & P2 Texture/Sampler Descriptor Bridges --------------------------------------------------- */

nvmtl_g1_exec_status nvmtl_g1_exec_build_attr_ring_vdesc(uint64_t attr_ring_va,
                                                         uint32_t attr_ring_bytes,
                                                         uint32_t num_params,
                                                         uint32_t out_vdesc[4])
{
    if (!out_vdesc || num_params == 0u || num_params > 32u)
        return NVMTL_G1_EXEC_ERR_ARG;
    if (!g1_is_valid_attr_ring(attr_ring_va, attr_ring_bytes))
        return NVMTL_G1_EXEC_ERR_ATTR_RING;

    const uint32_t stride = 16u * num_params;
    out_vdesc[0] = (uint32_t)(attr_ring_va & 0xFFFFFFFFull);
    out_vdesc[1] = (uint32_t)((attr_ring_va >> 32) & 0xFFFFu) |
                   NVMTL_G1_ATTR_V_STRIDE(stride) |
                   NVMTL_G1_ATTR_V_SWIZZLE_EN(3u); /* 16B swizzle */
    out_vdesc[2] = attr_ring_bytes;
    out_vdesc[3] = NVMTL_G1_ATTR_V_DST_SEL_XYZW |
                   NVMTL_G1_ATTR_V_FORMAT(NVMTL_GFX11_IMG_FMT_32_32_32_32_FLOAT) |
                   NVMTL_G1_ATTR_V_INDEX_STRIDE(2u) | /* 32 elements */
                   NVMTL_G1_ATTR_V_OOB_SELECT(0u);    /* STRUCTURED_WITH_OFFSET */
    return NVMTL_G1_EXEC_OK;
}

nvmtl_g1_exec_status nvmtl_g1_exec_compute_tmpring_size(uint32_t scratch_bytes_per_wave,
                                                        uint32_t scratch_bytes,
                                                        uint32_t requested_waves,
                                                        uint32_t *tmpring_out)
{
    if (!tmpring_out) return NVMTL_G1_EXEC_ERR_ARG;
    *tmpring_out = 0u;

    if (scratch_bytes_per_wave == 0u) {
        if (scratch_bytes != 0u || requested_waves != 0u)
            return NVMTL_G1_EXEC_ERR_SCRATCH;
        return NVMTL_G1_EXEC_OK;
    }

    if ((scratch_bytes_per_wave & (NVMTL_G1_SCRATCH_WAVESIZE_GRANULARITY - 1u)) != 0u)
        return NVMTL_G1_EXEC_ERR_SCRATCH;
    const uint32_t wavesize_field = scratch_bytes_per_wave >> 8;
    if (wavesize_field == 0u || wavesize_field > 0x3FFFFu)
        return NVMTL_G1_EXEC_ERR_SCRATCH;

    if (scratch_bytes < scratch_bytes_per_wave)
        return NVMTL_G1_EXEC_ERR_SCRATCH;

    uint32_t waves = requested_waves;
    if (waves == 0u) {
        waves = scratch_bytes / scratch_bytes_per_wave;
        if (waves > NVMTL_G1_SCRATCH_DEFAULT_WAVES_PHOENIX)
            waves = NVMTL_G1_SCRATCH_DEFAULT_WAVES_PHOENIX;
    }
    if (waves == 0u || waves > NVMTL_G1_SCRATCH_MAX_WAVES_PER_SE)
        return NVMTL_G1_EXEC_ERR_SCRATCH;
    if ((uint64_t)waves * (uint64_t)scratch_bytes_per_wave > (uint64_t)scratch_bytes)
        return NVMTL_G1_EXEC_ERR_SCRATCH;

    /* GFX11 Phoenix has max_se = 1 so WAVES == waves (ac_shader_util.c:1075-1079). */
    *tmpring_out = NVMTL_G1_S_0286E8_WAVES(waves) | NVMTL_G1_S_0286E8_WAVESIZE(wavesize_field);
    return NVMTL_G1_EXEC_OK;
}

static int g1_map_tex_format(nvmtl_g1_pixel_format fmt, nvmtl_gfx11_tex_format *out, int *is_a8)
{
    if (!out) return -1;
    if (is_a8) *is_a8 = 0;
    switch (fmt) {
    case NVMTL_G1_FMT_BGRA8_UNORM:  *out = NVMTL_GFX11_TEX_FMT_BGRA8_UNORM;  return 0;
    case NVMTL_G1_FMT_BGRA8_SRGB:   *out = NVMTL_GFX11_TEX_FMT_BGRA8_SRGB;   return 0;
    case NVMTL_G1_FMT_RGBA8_UNORM:  *out = NVMTL_GFX11_TEX_FMT_RGBA8_UNORM;  return 0;
    case NVMTL_G1_FMT_RGBA8_SRGB:   *out = NVMTL_GFX11_TEX_FMT_RGBA8_SRGB;   return 0;
    case NVMTL_G1_FMT_RGB10A2_UNORM:
    case NVMTL_G1_FMT_BGR10A2_UNORM:*out = NVMTL_GFX11_TEX_FMT_BGR10A2_UNORM;return 0;
    case NVMTL_G1_FMT_R32_FLOAT:    *out = NVMTL_GFX11_TEX_FMT_R32_FLOAT;    return 0;
    case NVMTL_G1_FMT_RGBA16_FLOAT: *out = NVMTL_GFX11_TEX_FMT_RGBA16_FLOAT; return 0;
    case NVMTL_G1_FMT_R8_UNORM:     *out = NVMTL_GFX11_TEX_FMT_R8_UNORM;     return 0;
    case NVMTL_G1_FMT_RG8_UNORM:    *out = NVMTL_GFX11_TEX_FMT_RG8_UNORM;    return 0;
    case NVMTL_G1_FMT_A8_UNORM:
        *out = NVMTL_GFX11_TEX_FMT_R8_UNORM;
        if (is_a8) *is_a8 = 1;
        return 0;
    default:
        return -1;
    }
}

/* Shared strict T# encoder. `is_2d_array` selects the SQ_RSRC_IMG_2D_ARRAY builder; otherwise 2D. */
static nvmtl_g1_exec_status g1_encode_tex_common(uint64_t vmid_b_va, uint64_t alloc_bytes,
                                                 uint32_t width, uint32_t height,
                                                 uint32_t row_pitch_bytes, uint32_t array_len,
                                                 int is_2d_array, nvmtl_gfx11_tex_format fmt,
                                                 int is_a8, uint32_t out_t[8])
{
    if (!out_t) return NVMTL_G1_EXEC_ERR_ARG;
    if (fmt <= NVMTL_GFX11_TEX_FMT_INVALID || fmt >= NVMTL_GFX11_TEX_FMT_COUNT)
        return NVMTL_G1_EXEC_ERR_TEX_DESC;

    uint32_t t[8];
    if (is_2d_array) {
        nvmtl_gfx11_tex2d_array_linear_desc d;
        memset(&d, 0, sizeof d);
        d.gpu_va = vmid_b_va;
        d.size_bytes = alloc_bytes;
        d.format = fmt;
        d.width = width;
        d.height = height;
        d.array_len = array_len;
        d.row_pitch_bytes = row_pitch_bytes;
        if (nvmtl_pm4_write_gfx11_tex2d_array_linear(&d, t) != NVMTL_PM4_OK)
            return NVMTL_G1_EXEC_ERR_TEX_DESC;
    } else {
        nvmtl_gfx11_tex2d_linear_desc d;
        memset(&d, 0, sizeof d);
        d.gpu_va = vmid_b_va;
        d.size_bytes = alloc_bytes;
        d.format = fmt;
        d.width = width;
        d.height = height;
        d.row_pitch_bytes = row_pitch_bytes;
        if (nvmtl_pm4_write_gfx11_tex2d_linear(&d, t) != NVMTL_PM4_OK)
            return NVMTL_G1_EXEC_ERR_TEX_DESC;
    }
    if (is_a8) {
        /* A8Unorm places channel 0 in W (alpha) and zeros RGB: DST_SEL = (0, 0, 0, X). */
        t[3] = (t[3] & ~0x0FFFu) |
               NVMTL_GFX11_T3_DST_SEL_X(NVMTL_GFX11_SQ_SEL_0) |
               NVMTL_GFX11_T3_DST_SEL_Y(NVMTL_GFX11_SQ_SEL_0) |
               NVMTL_GFX11_T3_DST_SEL_Z(NVMTL_GFX11_SQ_SEL_0) |
               NVMTL_GFX11_T3_DST_SEL_W(NVMTL_GFX11_SQ_SEL_X);
    }
    memcpy(out_t, t, sizeof t);
    return NVMTL_G1_EXEC_OK;
}

nvmtl_g1_exec_status nvmtl_g1_exec_encode_tex_desc_ex(const nvmtl_g1_exec_tex_desc_ex *t, uint32_t out_t[8])
{
    if (!t || !out_t) return NVMTL_G1_EXEC_ERR_ARG;
    /* Wave 18C W18C-NM2 (Item 273): a texture view with a nonzero base slice/mip level cannot be
     * described by the root-slice-0 T#; fail closed instead of silently sampling slice 0 / mip 0. */
    if (t->mip_level != 0u || t->slice != 0u) return NVMTL_G1_EXEC_ERR_TEX_DESC;
    /* Wave 18A-3: strictly linear-only. Tiled color/depth surfaces are refused here; only the explicit
     * SW_64KB_Z_X depth entry point below may emit a tiled T#. (0 = LINEAR_IOSURFACE default for zero-init.) */
    if (t->tiling != (uint32_t)NVMTL_G1_TILING_LINEAR_IOSURFACE &&
        t->tiling != (uint32_t)NVMTL_G1_TILING_LINEAR_BUFFER)
        return NVMTL_G1_EXEC_ERR_TEX_DESC;
    const uint32_t mips = t->mip_count ? t->mip_count : 1u;
    const uint32_t samples = t->sample_count ? t->sample_count : 1u;
    const uint32_t layers = t->array_length ? t->array_length : 1u;
    if (mips != 1u || samples != 1u) return NVMTL_G1_EXEC_ERR_TEX_DESC;
    if (t->tex_type != (uint32_t)NVMTL_G1_TEX_2D &&
        t->tex_type != (uint32_t)NVMTL_G1_TEX_2D_ARRAY)
        return NVMTL_G1_EXEC_ERR_TEX_DESC;
    const int is_array = (t->tex_type == (uint32_t)NVMTL_G1_TEX_2D_ARRAY);
    if (!is_array && layers != 1u) return NVMTL_G1_EXEC_ERR_TEX_DESC;
    if (is_array && (layers == 0u || layers > NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS))
        return NVMTL_G1_EXEC_ERR_TEX_DESC;

    /* Depth formats are single-layer 2D sampleable descriptors only; arrayed depth stays fail-closed. */
    const int is_depth_fmt = (t->format == NVMTL_GFX11_TEX_FMT_D32_FLOAT ||
                              t->format == NVMTL_GFX11_TEX_FMT_D16_UNORM);
    if (is_depth_fmt && (is_array || layers != 1u))
        return NVMTL_G1_EXEC_ERR_TEX_DESC;

    /* Depth buffers use the canonical linear pitch (row_pitch_bytes 0 derives it; a mismatching explicit
     * pitch fails closed). Non-depth 2D textures keep the explicit 256B-aligned custom pitch. */
    uint32_t pitch = t->row_pitch_bytes;
    if (is_depth_fmt) {
        const uint32_t canonical = nvmtl_gfx11_tex_linear_pitch(t->width, t->format);
        if (pitch == 0u) pitch = canonical;
        else if (canonical == 0u || pitch != canonical) return NVMTL_G1_EXEC_ERR_TEX_DESC;
    }
    if (pitch == 0u) return NVMTL_G1_EXEC_ERR_TEX_DESC;
    if (is_array && pitch != nvmtl_gfx11_tex_linear_pitch(t->width, t->format))
        return NVMTL_G1_EXEC_ERR_TEX_DESC;
    return g1_encode_tex_common(t->vmid_b_va, t->alloc_bytes, t->width, t->height,
                                pitch, layers, is_array, t->format, 0, out_t);
}

nvmtl_g1_exec_status nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(
    const nvmtl_g1_exec_tiled_depth_tex_desc_ex *t,
    uint32_t out_t[8])
{
    _Static_assert((uint32_t)NVMTL_G1_TILING_TILED_64KB_Z_X == NVMTL_G1_EXEC_DEPTH_SW_64KB_Z_X,
                   "NVMTL_G1_TILING_TILED_64KB_Z_X must carry GFX11 SW_MODE 24 (SW_64KB_Z_X)");
    if (!t || !out_t) return NVMTL_G1_EXEC_ERR_ARG;

    /* Wave 18C W18C-NM2 (Item 273): view base slice/mip offsets are never representable in the tiled T#. */
    if (t->mip_level != 0u || t->slice != 0u) return NVMTL_G1_EXEC_ERR_TEX_DESC;

    /* Strict fail-closed metadata contract: 2D, 1 mip, 1 layer, 1 sample, explicit depth format only. */
    const uint32_t mips = t->mip_count ? t->mip_count : 1u;
    const uint32_t samples = t->sample_count ? t->sample_count : 1u;
    const uint32_t layers = t->array_length ? t->array_length : 1u;
    if (mips != 1u || samples != 1u || layers != 1u) return NVMTL_G1_EXEC_ERR_TEX_DESC;
    if (t->tex_type != (uint32_t)NVMTL_G1_TEX_2D) return NVMTL_G1_EXEC_ERR_TEX_DESC;
    if (t->format != NVMTL_GFX11_TEX_FMT_D32_FLOAT && t->format != NVMTL_GFX11_TEX_FMT_D16_UNORM)
        return NVMTL_G1_EXEC_ERR_TEX_DESC;

    /* Producer DB surface metadata must match the GFX11 SW_64KB_Z_X contract. */
    if (t->depth_surface.sw_mode != NVMTL_G1_EXEC_DEPTH_SW_64KB_Z_X)
        return NVMTL_G1_EXEC_ERR_TEX_DESC;
    if (t->depth_surface.pipe_bank_xor != 0u) return NVMTL_G1_EXEC_ERR_TEX_DESC;
    if (t->depth_surface.db_iterate_256 != 1u) return NVMTL_G1_EXEC_ERR_TEX_DESC;

    nvmtl_gfx11_tex2d_tiled_depth_desc d;
    memset(&d, 0, sizeof d);
    d.gpu_va = t->vmid_b_va;
    d.size_bytes = t->alloc_bytes;
    d.format = t->format;
    d.width = t->width;
    d.height = t->height;
    d.sw_mode = t->depth_surface.sw_mode;
    d.pipe_bank_xor = t->depth_surface.pipe_bank_xor;

    uint32_t tmp[8];
    if (nvmtl_pm4_write_gfx11_tex2d_tiled_depth(&d, tmp) != NVMTL_PM4_OK)
        return NVMTL_G1_EXEC_ERR_TEX_DESC;
    memcpy(out_t, tmp, sizeof tmp);
    return NVMTL_G1_EXEC_OK;
}

nvmtl_g1_exec_status nvmtl_g1_exec_encode_tex_desc(const nvmtl_g1_surface_desc *surf, uint32_t out_t[8])
{
    if (!surf || !out_t) return NVMTL_G1_EXEC_ERR_ARG;
    /* Wave 18C W18C-NM2 (Item 273): reject texture-view base slice/mip offsets fail-closed. */
    if (surf->mip_level != 0u || surf->slice != 0u) return NVMTL_G1_EXEC_ERR_TEX_DESC;
    if (surf->tiling != NVMTL_G1_TILING_LINEAR_IOSURFACE &&
        surf->tiling != NVMTL_G1_TILING_LINEAR_BUFFER)
        return NVMTL_G1_EXEC_ERR_TEX_DESC;

    /* Wave 16 W16-NM2 correctness fix: the legacy encoder silently ignored mip/array/sample metadata and
     * always emitted a 1-mip 1-layer 2D T#. Strictly fail closed unless the metadata matches what the
     * encoder can actually describe (1 mip, 1 sample, 2D or 2D-array). */
    const uint32_t mips = surf->mip_count ? surf->mip_count : 1u;
    const uint32_t samples = surf->sample_count ? surf->sample_count : 1u;
    const uint32_t layers = surf->array_length ? surf->array_length : 1u;
    if (mips != 1u || samples != 1u) return NVMTL_G1_EXEC_ERR_TEX_DESC;
    const int lut = surf->tex_type == NVMTL_G1_TEX_1D_ARRAY;
    if (lut && (surf->format != NVMTL_G1_FMT_R32_FLOAT || surf->height != 1u || surf->array_length < 3u))
        return NVMTL_G1_EXEC_ERR_TEX_DESC;
    if (surf->tex_type != NVMTL_G1_TEX_2D && surf->tex_type != NVMTL_G1_TEX_2D_ARRAY && !lut)
        return NVMTL_G1_EXEC_ERR_TEX_DESC;
    const int is_array = surf->tex_type == NVMTL_G1_TEX_2D_ARRAY || lut;
    if (!is_array && layers != 1u) return NVMTL_G1_EXEC_ERR_TEX_DESC;
    if (is_array && (layers == 0u || layers > NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS))
        return NVMTL_G1_EXEC_ERR_TEX_DESC;

    nvmtl_gfx11_tex_format fmt;
    int is_a8 = 0;
    if (g1_map_tex_format(surf->format, &fmt, &is_a8) != 0)
        return NVMTL_G1_EXEC_ERR_TEX_DESC;
    nvmtl_g1_exec_status status = g1_encode_tex_common(surf->vmid_b_va, surf->alloc_bytes,
        surf->width, surf->height, surf->row_pitch_bytes, layers, is_array, fmt, is_a8, out_t);
    if (status != NVMTL_G1_EXEC_OK) return status;
    if (lut) {
        /* A linear 1D array shares the slice layout with a height-one 2D array.
         * WORD4 is last_layer (not pitch), and WORD3 TYPE is SQ_RSRC_IMG_1D_ARRAY. */
        out_t[3] = (out_t[3] & ~NVMTL_GFX11_T3_TYPE(15u)) | NVMTL_GFX11_T3_TYPE(12u);
    } else if (surf->format == NVMTL_G1_FMT_RGB10A2_UNORM) {
        out_t[3] = (out_t[3] & ~(0xFFFu | NVMTL_GFX11_T3_BC_SWIZZLE(7u))) |
            NVMTL_GFX11_T3_DST_SEL_X(NVMTL_GFX11_SQ_SEL_X) |
            NVMTL_GFX11_T3_DST_SEL_Y(NVMTL_GFX11_SQ_SEL_Y) |
            NVMTL_GFX11_T3_DST_SEL_Z(NVMTL_GFX11_SQ_SEL_Z) |
            NVMTL_GFX11_T3_DST_SEL_W(NVMTL_GFX11_SQ_SEL_W);
    }
    return NVMTL_G1_EXEC_OK;
}

static uint32_t g1_map_wrap(nvmtl_g1_wrap w, int *ok)
{
    switch (w) {
    case NVMTL_G1_WRAP_CLAMP_TO_EDGE:   return NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
    case NVMTL_G1_WRAP_REPEAT:          return NVMTL_GFX11_WRAP_REPEAT;
    case NVMTL_G1_WRAP_MIRROR_REPEAT:   return NVMTL_GFX11_WRAP_MIRRORED_REPEAT;
    case NVMTL_G1_WRAP_MIRROR_CLAMP_TO_EDGE: return NVMTL_GFX11_WRAP_MIRROR_CLAMP_TO_EDGE;
    case NVMTL_G1_WRAP_CLAMP_TO_ZERO:
    case NVMTL_G1_WRAP_CLAMP_TO_BORDER: return NVMTL_GFX11_WRAP_CLAMP_TO_BORDER;
    default:
        *ok = 0;
        return NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
    }
}

static nvmtl_g1_exec_status g1_encode_sampler(const nvmtl_g1_sampler_desc *samp,
                                               uint32_t depth_compare_func, int metal,
                                               uint32_t out_s[4])
{
    if (!samp || !out_s) return NVMTL_G1_EXEC_ERR_ARG;
    if (samp->min_filter > NVMTL_G1_FILTER_LINEAR || samp->mag_filter > NVMTL_G1_FILTER_LINEAR ||
        samp->custom_border_color || !isfinite(samp->min_lod) || !isfinite(samp->max_lod) ||
        samp->max_lod < samp->min_lod)
        return NVMTL_G1_EXEC_ERR_TEX_DESC;

    const int clamp_zero = samp->address_u == NVMTL_G1_WRAP_CLAMP_TO_ZERO ||
                          samp->address_v == NVMTL_G1_WRAP_CLAMP_TO_ZERO ||
                          samp->address_w == NVMTL_G1_WRAP_CLAMP_TO_ZERO;
    const int clamp_border = samp->address_u == NVMTL_G1_WRAP_CLAMP_TO_BORDER ||
                            samp->address_v == NVMTL_G1_WRAP_CLAMP_TO_BORDER ||
                            samp->address_w == NVMTL_G1_WRAP_CLAMP_TO_BORDER;
    /* Strict T0 formats have alpha, so Metal ClampToZero uses transparent black.
     * The hardware has a single border color for all three axes. */
    if (samp->border_color > NVMTL_GFX11_BORDER_OPAQUE_WHITE ||
        (clamp_zero && clamp_border && samp->border_color != NVMTL_GFX11_BORDER_TRANS_BLACK))
        return NVMTL_G1_EXEC_ERR_TEX_DESC;

    int ok = 1;
    const uint32_t u = g1_map_wrap(samp->address_u, &ok);
    const uint32_t v = g1_map_wrap(samp->address_v, &ok);
    const uint32_t w = g1_map_wrap(samp->address_w, &ok);
    if (!ok) return NVMTL_G1_EXEC_ERR_TEX_DESC;

    const nvmtl_gfx11_sampler_desc sd = {
        .address_u = u, .address_v = v, .address_w = w,
        .min_filter = (uint32_t)samp->min_filter, .mag_filter = (uint32_t)samp->mag_filter,
        .mip_filter = samp->mip_filter,
        .border_color = clamp_zero ? NVMTL_GFX11_BORDER_TRANS_BLACK : samp->border_color,
        .unnormalized_coords = samp->unnormalized_coords,
        .compare_enable = samp->compare_enable,
        .depth_compare_func = depth_compare_func,
        .max_anisotropy = samp->max_anisotropy,
        /* Metal NotMipmapped selects level 0. */
        .min_lod = samp->mip_filter ? samp->min_lod : 0.0f,
        .max_lod = samp->mip_filter ? samp->max_lod : 0.0f,
    };
    const nvmtl_pm4_status rc = metal ? nvmtl_pm4_write_gfx11_metal_sampler(&sd, out_s) :
                                       nvmtl_pm4_write_gfx11_sampler(&sd, out_s);
    return rc == NVMTL_PM4_OK ? NVMTL_G1_EXEC_OK : NVMTL_G1_EXEC_ERR_TEX_DESC;
}

nvmtl_g1_exec_status nvmtl_g1_exec_encode_sampler_desc_ex(const nvmtl_g1_sampler_desc *samp,
                                                          uint32_t depth_compare_func,
                                                          uint32_t out_s[4])
{
    return g1_encode_sampler(samp, depth_compare_func, 0, out_s);
}

nvmtl_g1_exec_status nvmtl_g1_exec_encode_sampler_desc(const nvmtl_g1_sampler_desc *samp, uint32_t out_s[4])
{
    if (!samp) return NVMTL_G1_EXEC_ERR_ARG;
    return g1_encode_sampler(samp, samp->compare_function, 1, out_s);
}

/* ---- GFX11 IP_GFX Building Blocks -------------------------------------------------------------------------------- */

static nvmtl_g1_exec_status g1_emit_preamble(nvmtl_gfx11_ib *ib)
{
    nvmtl_g1_exec_status st;

    /* 1. PKT3_CONTEXT_CONTROL (radv_queue.c:701-703). */
    st = g1_ib_reserve(ib, 3u);
    if (st != NVMTL_G1_EXEC_OK) return st;
    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_CONTEXT_CONTROL, 2u));
    g1_ib_push(ib, NVMTL_GFX11_S_281_UPDATE_LOAD_ENABLES(1u));
    g1_ib_push(ib, NVMTL_GFX11_S_282_UPDATE_SHADOW_ENABLES(1u));

    /* 2. SH stage defaults (ac_cmdbuf.c:438-492). */
    const uint32_t zeros4[4] = { 0u, 0u, 0u, 0u };
    if ((st = g1_emit_sh_reg(ib, NVMTL_R_00B0C0_SPI_SHADER_REQ_CTRL_PS, 0x00000007u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_sh_reg_seq(ib, NVMTL_R_00B0C8_SPI_SHADER_USER_ACCUM_PS_0, zeros4, 4u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_sh_reg_seq(ib, NVMTL_R_00B2C8_SPI_SHADER_USER_ACCUM_ESGS_0, zeros4, 4u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_sh_reg(ib, NVMTL_R_00B41C_SPI_SHADER_PGM_RSRC3_HS, 0x003FFFFFu)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_sh_reg_seq(ib, NVMTL_R_00B4C8_SPI_SHADER_USER_ACCUM_LSHS_0, zeros4, 4u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_sh_reg(ib, NVMTL_R_00B524_SPI_SHADER_PGM_HI_LS, 0u)) != NVMTL_G1_EXEC_OK) return st;

    /* 3. GFX11 context registers explicitly initialized in lieu of CLEAR_STATE (ac_cmdbuf.c:494-597). */
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028200_PA_SC_WINDOW_OFFSET, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_02820C_PA_SC_CLIPRECT_RULE, 0x0000FFFFu)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028230_PA_SC_EDGERULE, 0xAAAAAAAAu)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028234_PA_SU_HARDWARE_SCREEN_OFFSET, 0u)) != NVMTL_G1_EXEC_OK) return st;
    const uint32_t gen_scissor[2] = { (1u << 31), (16384u | (16384u << 16)) };
    if ((st = g1_emit_ctx_reg_seq(ib, NVMTL_R_028240_PA_SC_GENERIC_SCISSOR_TL, gen_scissor, 2u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_02835C_PA_SC_TILE_STEERING_OVERRIDE, 0u)) != NVMTL_G1_EXEC_OK) return st;
    /* Explicitly reset GFX11 VRS override/surface rate (PR #113, radv_cmd_buffer.c:4252-4305):
     * RADV's allow_flat_shading sets PA_SC_VRS_OVERRIDE_CNTL to OVERRIDE + 2x2 (0x51) on flat-shaded
     * WindowServer draws. On a shared GFX11 ring without CLEAR_STATE, leaving this register uninitialized
     * causes G1 draws to inherit 2x2 coarse shading. Force PASSTHRU + 1x1 + VRS_SURFACE_ENABLE=0. */
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_0283D0_PA_SC_VRS_OVERRIDE_CNTL,
                              NVMTL_S_0283D0_VRS_OVERRIDE_RATE_COMBINER_MODE(NVMTL_V_0283D0_SC_VRS_COMB_MODE_PASSTHRU) |
                              NVMTL_S_0283D0_VRS_RATE(NVMTL_V_0283D0_VRS_SHADING_RATE_1X1) |
                              NVMTL_S_0283D0_VRS_SURFACE_ENABLE(0u))) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_0283E4_PA_SC_VRS_RATE_CACHE_CNTL, 0u)) != NVMTL_G1_EXEC_OK) return st;

    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_02807C_DB_RMI_L2_CACHE_CONTROL, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028410_CB_RMI_GL2_CACHE_CONTROL, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028424_CB_FDCC_CONTROL, 0x00000200u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028428_CB_COVERAGE_OUT_CONTROL, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028750_SX_PS_DOWNCONVERT_CONTROL, 0x000000FFu)) != NVMTL_G1_EXEC_OK) return st;

    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_0286D4_SPI_INTERP_CONTROL_0, 0x0000086Bu)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_0286DC_SPI_BARYC_SSAA_CNTL, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_0286E0_SPI_BARYC_CNTL, 0u)) != NVMTL_G1_EXEC_OK) return st;

    if ((st = g1_emit_ctx_reg_seq(ib, NVMTL_R_0287D4_PA_CL_POINT_X_RAD, zeros4, 4u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028810_PA_CL_CLIP_CNTL, 0x01080000u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028814_PA_SU_SC_MODE_CNTL, 0x00000240u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028818_PA_CL_VTE_CNTL, 0x0000043Fu)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028820_PA_CL_NANINF_CNTL, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028824_PA_SU_LINE_STIPPLE_CNTL, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028828_PA_SU_LINE_STIPPLE_SCALE, 0x3F800000u)) != NVMTL_G1_EXEC_OK) return st;
    /* PA_SU_PRIM_FILTER_CNTL: 1x default exclusion flags = 0xC0000000 (PR #113, radv_device.c:1055-1058). */
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_02882C_PA_SU_PRIM_FILTER_CNTL,
                              NVMTL_S_02882C_XMAX_RIGHT_EXCLUSION(1u) |
                              NVMTL_S_02882C_YMAX_BOTTOM_EXCLUSION(1u))) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028830_PA_SU_SMALL_PRIM_FILTER_CNTL, 0x00000041u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028838_PA_CL_NGG_CNTL, 0x00000078u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_02883C_PA_SU_OVER_RASTERIZATION_CNTL, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028840_PA_STEREO_CNTL, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028848_PA_CL_VRS_CNTL, 0u)) != NVMTL_G1_EXEC_OK) return st;

    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028A00_PA_SU_POINT_SIZE, (8u | (8u << 16)))) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028A04_PA_SU_POINT_MINMAX, (0xFFFFu << 16))) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028A08_PA_SU_LINE_CNTL, 8u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028A0C_PA_SC_LINE_STIPPLE, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028A48_PA_SC_MODE_CNTL_0, 0x00000002u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028A4C_PA_SC_MODE_CNTL_1, 0u)) != NVMTL_G1_EXEC_OK) return st;
    /* 1x MSAA centroid priority & pixel-center (0,0) sample locations (PR #113, radv_device.c:1016-1067). */
    const uint32_t zeros2[2] = { 0u, 0u };
    if ((st = g1_emit_ctx_reg_seq(ib, NVMTL_R_028BD4_PA_SC_CENTROID_PRIORITY_0, zeros2, 2u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028BDC_PA_SC_LINE_CNTL, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028BE0_PA_SC_AA_CONFIG, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028BE4_PA_SU_VTX_CNTL, 0x0000002Du)) != NVMTL_G1_EXEC_OK) return st;
    const uint32_t gb_ones[4] = { 0x3F800000u, 0x3F800000u, 0x3F800000u, 0x3F800000u };
    if ((st = g1_emit_ctx_reg_seq(ib, NVMTL_R_028BE8_PA_CL_GB_VERT_CLIP_ADJ, gb_ones, 4u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028BF8_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028C08_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y0_0, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028C18_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y1_0, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028C28_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y1_0, 0u)) != NVMTL_G1_EXEC_OK) return st;
    const uint32_t aa_full[2] = { 0xFFFFFFFFu, 0xFFFFFFFFu };
    if ((st = g1_emit_ctx_reg_seq(ib, NVMTL_R_028C38_PA_SC_AA_MASK_X0Y0_X1Y0, aa_full, 2u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028C40_PA_SC_SHADER_CONTROL, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028C44_PA_SC_BINNER_CNTL_0, 0x00000003u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028C48_PA_SC_BINNER_CNTL_1, (16u | (1023u << 16)))) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028C4C_PA_SC_CONSERVATIVE_RASTERIZATION_CNTL, 0x00100000u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028C50_PA_SC_NGG_MODE_CNTL, 16u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028C54_PA_SC_BINNER_CNTL_2, 0u)) != NVMTL_G1_EXEC_OK) return st;

    /* 4. Depth/Stencil explicitly disabled (G1 color-only 2D compositor pass). */
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028000_DB_RENDER_CONTROL, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028004_DB_COUNT_CONTROL, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_02800C_DB_RENDER_OVERRIDE, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028010_DB_RENDER_OVERRIDE2, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028040_DB_Z_INFO, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028044_DB_STENCIL_INFO, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_02842C_DB_STENCIL_CONTROL, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028800_DB_DEPTH_CONTROL, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028804_DB_EQAA, 0x00130000u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_02880C_DB_SHADER_CONTROL, 0x00000010u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028B70_DB_ALPHA_TO_MASK, 0u)) != NVMTL_G1_EXEC_OK) return st;

    /* 5. VGT defaults. */
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028A18_VGT_HOS_MAX_TESS_LEVEL, g1_f32_to_u32(64.0f))) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028A1C_VGT_HOS_MIN_TESS_LEVEL, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028A50_VGT_ENHANCE, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028A8C_VGT_PRIMITIVEID_RESET, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028A98_VGT_DRAW_PAYLOAD_CNTL, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028AAC_VGT_ESGS_RING_ITEMSIZE, 1u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028AB4_VGT_REUSE_OFF, 0u)) != NVMTL_G1_EXEC_OK) return st;
    const uint32_t tess_dist = (128u << 0) | (128u << 8) | (128u << 16) | (24u << 24) | (6u << 29);
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028B50_VGT_TESS_DISTRIBUTION, tess_dist)) != NVMTL_G1_EXEC_OK) return st;

    /* 6. UCONFIG defaults. */
    if ((st = g1_emit_ucfg_reg(ib, NVMTL_R_030924_GE_MIN_VTX_INDX, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ucfg_reg(ib, NVMTL_R_030928_GE_INDX_OFFSET, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ucfg_reg(ib, NVMTL_R_03092C_GE_MULTI_PRIM_IB_RESET_EN,
                               NVMTL_S_03092C_DISABLE_FOR_AUTO_INDEX(1u))) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ucfg_reg(ib, NVMTL_R_030964_GE_MAX_VTX_INDX, 0xFFFFFFFFu)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ucfg_reg(ib, NVMTL_R_030968_VGT_INSTANCE_BASE_ID, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ucfg_reg(ib, NVMTL_R_03097C_GE_STEREO_CNTL, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ucfg_reg(ib, NVMTL_R_030988_GE_USER_VGPR_EN, 0u)) != NVMTL_G1_EXEC_OK) return st;
    /* GE_VRS_RATE: explicit 1x1 per-draw VRS rate (PR #113, radv_cmd_buffer.c:4815). */
    if ((st = g1_emit_ucfg_reg(ib, NVMTL_R_03098C_GE_VRS_RATE,
                               NVMTL_S_03098C_RATE_X(0u) | NVMTL_S_03098C_RATE_Y(0u))) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ucfg_reg(ib, NVMTL_R_030A00_PA_SU_LINE_STIPPLE_VALUE, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ucfg_reg(ib, NVMTL_R_030A04_PA_SC_LINE_STIPPLE_STATE, 0u)) != NVMTL_G1_EXEC_OK) return st;

    /* 7. Phoenix 4-RB PIXEL_PIPE_STAT_CONTROL (ac_cmdbuf.c:616-625). */
    st = g1_ib_reserve(ib, 4u);
    if (st != NVMTL_G1_EXEC_OK) return st;
    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_EVENT_WRITE, 3u));
    g1_ib_push(ib, NVMTL_GFX11_EVENT_TYPE(NVMTL_GFX11_V_028A90_PIXEL_PIPE_STAT_CONTROL) |
                   NVMTL_GFX11_EVENT_INDEX(1u));
    g1_ib_push(ib, NVMTL_GFX11_PIXEL_PIPE_STAT_COUNTER_ID(0u) |
                   NVMTL_GFX11_PIXEL_PIPE_STAT_STRIDE(2u) |
                   NVMTL_GFX11_PIXEL_PIPE_STAT_INST_LO(NVMTL_GFX11_PHOENIX_RB_MASK));
    g1_ib_push(ib, NVMTL_GFX11_PIXEL_PIPE_STAT_INST_HI(NVMTL_GFX11_PHOENIX_RB_MASK));

    return NVMTL_G1_EXEC_OK;
}

static nvmtl_g1_exec_status g1_emit_pre_pass_acquire_mem(nvmtl_gfx11_ib *ib)
{
    /* GFX11 pre-pass ACQUIRE_MEM: invalidate I$, K$, VMEM/Tex L0 (GLV), GL1, GL2, GLM in CP_ME. */
    nvmtl_g1_exec_status st = g1_ib_reserve(ib, 8u);
    if (st != NVMTL_G1_EXEC_OK) return st;

    const uint32_t gcr_cntl = NVMTL_G1_S_587_GLI_INV(NVMTL_G1_V_587_GLI_ALL) |
                              NVMTL_GFX11_S_587_GLM_WB(1u) |
                              NVMTL_GFX11_S_587_GLM_INV(1u) |
                              NVMTL_GFX11_S_587_GLK_INV(1u) |
                              NVMTL_GFX11_S_587_GLV_INV(1u) |
                              NVMTL_GFX11_S_587_GL1_INV(1u) |
                              NVMTL_GFX11_S_587_GL2_INV(1u) |
                              NVMTL_GFX11_S_587_GL2_WB(1u) |
                              NVMTL_GFX11_S_587_SEQ(NVMTL_GFX11_V_587_SEQ_FORWARD);

    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_ACQUIRE_MEM, 7u));
    g1_ib_push(ib, NVMTL_GFX11_S_581A_ENGINE_SEL(NVMTL_GFX11_V_581A_MICRO_ENGINE));
    g1_ib_push(ib, 0xFFFFFFFFu);
    g1_ib_push(ib, 0x00FFFFFFu);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, 0x0000000Au);
    g1_ib_push(ib, gcr_cntl);
    return NVMTL_G1_EXEC_OK;
}

static nvmtl_g1_exec_status g1_emit_attr_ring(nvmtl_gfx11_ib *ib, uint64_t attr_ring_va, uint32_t attr_ring_bytes)
{
    if (!g1_is_valid_attr_ring(attr_ring_va, attr_ring_bytes))
        return NVMTL_G1_EXEC_ERR_ATTR_RING;

    /* Per radv_queue.c:618-626 & ac_cmdbuf_cp.c:295-310:
     *   1. Wait for EOP idle via BOTTOM_OF_PIPE_TS PWS before changing SPI_ATTRIBUTE_RING_BASE/SIZE.
     *   2. Program R_031110..R_03111C (SPI_GS_THROTTLE_CNTL1/2, SPI_ATTRIBUTE_RING_BASE, SPI_ATTRIBUTE_RING_SIZE).
     */
    nvmtl_g1_exec_status st = g1_ib_reserve(ib, 8u + 8u + 6u);
    if (st != NVMTL_G1_EXEC_OK) return st;

    const uint32_t rel_w1 = NVMTL_GFX11_S_491_EVENT_TYPE(NVMTL_G1_V_028A90_BOTTOM_OF_PIPE_TS) |
                            NVMTL_GFX11_S_491_EVENT_INDEX(NVMTL_GFX11_V_491_END_OF_PIPE) |
                            NVMTL_GFX11_S_491_PWS_ENABLE(1u);
    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u));
    g1_ib_push(ib, rel_w1);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, 0u);

    const uint32_t acq_w1 = NVMTL_GFX11_S_581B_PWS_STAGE_SEL(NVMTL_GFX11_V_581B_CP_ME) |
                            NVMTL_GFX11_S_581B_PWS_COUNTER_SEL(NVMTL_GFX11_V_581B_TS_SELECT) |
                            NVMTL_GFX11_S_581B_PWS_ENA2(1u) |
                            NVMTL_GFX11_S_581B_PWS_COUNT(0u);
    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_ACQUIRE_MEM, 7u));
    g1_ib_push(ib, acq_w1);
    g1_ib_push(ib, 0xFFFFFFFFu);
    g1_ib_push(ib, 0x01FFFFFFu);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, NVMTL_GFX11_S_586B_PWS_ENA(1u));
    g1_ib_push(ib, 0u);

    const uint32_t mem_size_64k_m1 = (attr_ring_bytes >> 16) - 1u;
    const uint32_t ring_regs[4] = {
        NVMTL_G1_SPI_GS_THROTTLE_CNTL1_VAL,
        NVMTL_G1_SPI_GS_THROTTLE_CNTL2_VAL,
        NVMTL_G1_ATTR_RING_BASE_ENCODE(attr_ring_va), /* Exact VA[47:16] = (uint32_t)(va >> 16) */
        NVMTL_G1_S_03111C_MEM_SIZE(mem_size_64k_m1) |
            NVMTL_G1_S_03111C_BIG_PAGE(0u) |
            NVMTL_G1_S_03111C_L1_POLICY(1u),
    };
    return g1_emit_ucfg_reg_seq(ib, NVMTL_G1_R_031110_SPI_GS_THROTTLE_CNTL1, ring_regs, 4u);
}

static nvmtl_g1_exec_status g1_emit_gfx_scratch(nvmtl_gfx11_ib *ib, uint64_t scratch_va, uint32_t tmpring_size)
{
    /* Mesa ac_cmdbuf_cp.c:387-391 (GFX11): contiguous 3-reg context sequence:
     *   R_0286E8_SPI_TMPRING_SIZE      = tmpring_size (0 when scratch disabled)
     *   R_0286EC_SPI_GFX_SCRATCH_BASE_LO = (uint32_t)(scratch_va >> 8)
     *   R_0286F0_SPI_GFX_SCRATCH_BASE_HI = (uint32_t)((scratch_va >> 40) & 0xFFu)
     * Always emitted pre-draw so GFX11 never trips on stale RADV SPI_TMPRING_SIZE across the shared ring. */
    const uint32_t regs[3] = {
        tmpring_size,
        (tmpring_size != 0u) ? (uint32_t)(scratch_va >> 8) : 0u,
        (tmpring_size != 0u) ? (uint32_t)((scratch_va >> 40) & 0xFFu) : 0u,
    };
    return g1_emit_ctx_reg_seq(ib, NVMTL_G1_R_0286E8_SPI_TMPRING_SIZE, regs, 3u);
}

static nvmtl_g1_exec_status g1_emit_viewport(nvmtl_gfx11_ib *ib, uint32_t rt_w, uint32_t rt_h,
                                             const nvmtl_g1_viewport *vp)
{
    nvmtl_g1_exec_status st;
    const float ox = vp ? vp->origin_x : 0.0f;
    const float oy = vp ? vp->origin_y : 0.0f;
    const float w  = vp ? vp->width    : (float)rt_w;
    const float h  = vp ? vp->height   : (float)rt_h;
    const float zn = vp ? vp->znear    : 0.0f;
    const float zf = vp ? vp->zfar     : 1.0f;

    const float zmin = (zn < zf) ? zn : zf;
    const float zmax = (zn < zf) ? zf : zn;
    const uint32_t zrange[2] = { g1_f32_to_u32(zmin), g1_f32_to_u32(zmax) };
    if ((st = g1_emit_ctx_reg_seq(ib, NVMTL_R_0282D0_PA_SC_VPORT_ZMIN_0, zrange, 2u)) != NVMTL_G1_EXEC_OK)
        return st;

    const float half_w = 0.5f * w;
    const float half_h = 0.5f * h;
    const uint32_t vp_xform[6] = {
        g1_f32_to_u32(half_w),
        g1_f32_to_u32(ox + half_w),
        g1_f32_to_u32(half_h),
        g1_f32_to_u32(oy + half_h),
        g1_f32_to_u32(zf - zn),
        g1_f32_to_u32(zn),
    };
    return g1_emit_ctx_reg_seq(ib, NVMTL_R_02843C_PA_CL_VPORT_XSCALE, vp_xform, 6u);
}

static nvmtl_g1_exec_status g1_emit_screen_scissor(nvmtl_gfx11_ib *ib, uint32_t rt_w, uint32_t rt_h)
{
    const uint32_t br = NVMTL_G1_SCISSOR_BR(rt_w, rt_h);
    const uint32_t screen_sc[2] = { 0u, br };
    return g1_emit_ctx_reg_seq(ib, NVMTL_R_028030_PA_SC_SCREEN_SCISSOR_TL, screen_sc, 2u);
}

static nvmtl_g1_exec_status g1_emit_scissor(nvmtl_gfx11_ib *ib, const nvmtl_g1_scissor *sc,
                                            uint32_t rt_w, uint32_t rt_h)
{
    /* Clamp scissor rectangle to render target bounds (Metal clips scissor against RT). */
    uint32_t x0 = sc ? sc->x : 0u;
    uint32_t y0 = sc ? sc->y : 0u;
    uint32_t x1 = sc ? (sc->x + sc->width) : rt_w;
    uint32_t y1 = sc ? (sc->y + sc->height) : rt_h;
    if (x0 > rt_w) x0 = rt_w;
    if (y0 > rt_h) y0 = rt_h;
    if (x1 > rt_w) x1 = rt_w;
    if (y1 > rt_h) y1 = rt_h;
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;

    const uint32_t pair[2] = {
        NVMTL_G1_SCISSOR_TL(x0, y0),
        NVMTL_G1_SCISSOR_BR(x1, y1),
    };

    nvmtl_g1_exec_status st;
    if ((st = g1_emit_ctx_reg_seq(ib, NVMTL_R_028204_PA_SC_WINDOW_SCISSOR_TL, pair, 2u)) != NVMTL_G1_EXEC_OK)
        return st;
    if ((st = g1_emit_ctx_reg_seq(ib, NVMTL_R_028240_PA_SC_GENERIC_SCISSOR_TL, pair, 2u)) != NVMTL_G1_EXEC_OK)
        return st;
    return g1_emit_ctx_reg_seq(ib, NVMTL_R_028250_PA_SC_VPORT_SCISSOR_0_TL, pair, 2u);
}

static nvmtl_g1_exec_status g1_emit_blend(nvmtl_gfx11_ib *ib, nvmtl_g1_blend_kind blend,
                                          const float blend_color[4])
{
    uint32_t cb_blend0 = 0u;
    uint32_t sx_opt = 0u;
    int emit_const_rgba = 0;

    switch (blend) {
    case NVMTL_G1_BLEND_OPAQUE:
        cb_blend0 = 0u;
        sx_opt = NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_BLEND_DISABLED) |
                 NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_BLEND_DISABLED);
        break;
    case NVMTL_G1_BLEND_PREMUL_SRCOVER:
        cb_blend0 = NVMTL_S_028780_COLOR_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
                    NVMTL_S_028780_COLOR_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                    NVMTL_S_028780_COLOR_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
                    NVMTL_S_028780_ALPHA_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
                    NVMTL_S_028780_ALPHA_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                    NVMTL_S_028780_ALPHA_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
                    NVMTL_S_028780_SEPARATE_ALPHA_BLEND(1u) |
                    NVMTL_S_028780_ENABLE(1u);
        sx_opt = NVMTL_S_028760_COLOR_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                 NVMTL_S_028760_COLOR_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
                 NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD) |
                 NVMTL_S_028760_ALPHA_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                 NVMTL_S_028760_ALPHA_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
                 NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD);
        break;
    case NVMTL_G1_BLEND_SRC_ALPHA_OVER:
        cb_blend0 = NVMTL_S_028780_COLOR_SRCBLEND(NVMTL_V_028780_BLEND_SRC_ALPHA) |
                    NVMTL_S_028780_COLOR_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                    NVMTL_S_028780_COLOR_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
                    NVMTL_S_028780_ALPHA_SRCBLEND(NVMTL_V_028780_BLEND_ONE) |
                    NVMTL_S_028780_ALPHA_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                    NVMTL_S_028780_ALPHA_DESTBLEND(NVMTL_V_028780_BLEND_ONE_MINUS_SRC_ALPHA) |
                    NVMTL_S_028780_SEPARATE_ALPHA_BLEND(1u) |
                    NVMTL_S_028780_ENABLE(1u);
        sx_opt = NVMTL_S_028760_COLOR_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A1_IGNORE_A0) |
                 NVMTL_S_028760_COLOR_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
                 NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD) |
                 NVMTL_S_028760_ALPHA_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                 NVMTL_S_028760_ALPHA_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_A0_IGNORE_A1) |
                 NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD);
        break;
    case NVMTL_G1_BLEND_CONST_ALPHA_OVER:
        cb_blend0 = NVMTL_S_028780_COLOR_SRCBLEND(NVMTL_G1_V_028780_BLEND_CONST_ALPHA_GFX11) |
                    NVMTL_S_028780_COLOR_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                    NVMTL_S_028780_COLOR_DESTBLEND(NVMTL_G1_V_028780_BLEND_INV_CONST_ALPHA_G11) |
                    NVMTL_S_028780_ALPHA_SRCBLEND(NVMTL_G1_V_028780_BLEND_CONST_ALPHA_GFX11) |
                    NVMTL_S_028780_ALPHA_COMB_FCN(NVMTL_V_028780_COMB_DST_PLUS_SRC) |
                    NVMTL_S_028780_ALPHA_DESTBLEND(NVMTL_G1_V_028780_BLEND_INV_CONST_ALPHA_G11) |
                    NVMTL_S_028780_SEPARATE_ALPHA_BLEND(1u) |
                    NVMTL_S_028780_ENABLE(1u);
        sx_opt = NVMTL_S_028760_COLOR_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                 NVMTL_S_028760_COLOR_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                 NVMTL_S_028760_COLOR_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD) |
                 NVMTL_S_028760_ALPHA_SRC_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                 NVMTL_S_028760_ALPHA_DST_OPT(NVMTL_V_028760_BLEND_OPT_PRESERVE_ALL_IGNORE_NONE) |
                 NVMTL_S_028760_ALPHA_COMB_FCN(NVMTL_V_028760_OPT_COMB_ADD);
        emit_const_rgba = 1;
        break;
    default:
        return NVMTL_G1_EXEC_ERR_ARG;
    }

    nvmtl_g1_exec_status st;
    if (emit_const_rgba && blend_color) {
        const uint32_t rgba[4] = {
            g1_f32_to_u32(blend_color[0]),
            g1_f32_to_u32(blend_color[1]),
            g1_f32_to_u32(blend_color[2]),
            g1_f32_to_u32(blend_color[3]),
        };
        if ((st = g1_emit_ctx_reg_seq(ib, NVMTL_G1_R_028414_CB_BLEND_RED, rgba, 4u)) != NVMTL_G1_EXEC_OK)
            return st;
    }

    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028780_CB_BLEND0_CONTROL, cb_blend0)) != NVMTL_G1_EXEC_OK)
        return st;
    return g1_emit_ctx_reg(ib, NVMTL_R_028760_SX_MRT0_BLEND_OPT, sx_opt);
}

static nvmtl_g1_exec_status g1_emit_cb0(nvmtl_gfx11_ib *ib, const nvmtl_g1_surface_desc *rt,
                                        uint32_t spi_shader_col_format)
{
    uint32_t cb_fmt = 0u;
    uint32_t num_type = NVMTL_G1_V_028C70_NUMBER_UNORM;
    uint32_t comp_swap = NVMTL_V_028C70_SWAP_STD;
    uint32_t sx_downconvert = NVMTL_G1_V_028754_SX_RT_EXPORT_NO_CONV;
    uint32_t sx_epsilon = 0u;
    uint32_t bpp = nvmtl_g1_format_bpp(rt->format);
    const int is_fp16_export = ((spi_shader_col_format & 0xFu) == NVMTL_V_028714_SPI_SHADER_FP16_ABGR);

    switch (rt->format) {
    case NVMTL_G1_FMT_BGRA8_UNORM:
        cb_fmt = NVMTL_G1_V_028C70_COLOR_8_8_8_8;
        num_type = NVMTL_G1_V_028C70_NUMBER_UNORM;
        comp_swap = NVMTL_V_028C70_SWAP_ALT;
        if (is_fp16_export) {
            sx_downconvert = NVMTL_G1_V_028754_SX_RT_EXPORT_8_8_8_8;
            sx_epsilon = NVMTL_G1_V_028758_8BIT_FORMAT_0_5;
        }
        break;
    case NVMTL_G1_FMT_BGRA8_SRGB:
        cb_fmt = NVMTL_G1_V_028C70_COLOR_8_8_8_8;
        num_type = NVMTL_G1_V_028C70_NUMBER_SRGB;
        comp_swap = NVMTL_V_028C70_SWAP_ALT;
        if (is_fp16_export) {
            /* Per Mesa ac_formats.c:881: NUMBER_SRGB leaves sx_blend_opt_epsilon == 0. */
            sx_downconvert = NVMTL_G1_V_028754_SX_RT_EXPORT_8_8_8_8;
            sx_epsilon = 0u;
        }
        break;
    case NVMTL_G1_FMT_RGBA8_UNORM:
        cb_fmt = NVMTL_G1_V_028C70_COLOR_8_8_8_8;
        num_type = NVMTL_G1_V_028C70_NUMBER_UNORM;
        comp_swap = NVMTL_V_028C70_SWAP_STD;
        if (is_fp16_export) {
            sx_downconvert = NVMTL_G1_V_028754_SX_RT_EXPORT_8_8_8_8;
            sx_epsilon = NVMTL_G1_V_028758_8BIT_FORMAT_0_5;
        }
        break;
    case NVMTL_G1_FMT_RGBA8_SRGB:
        cb_fmt = NVMTL_G1_V_028C70_COLOR_8_8_8_8;
        num_type = NVMTL_G1_V_028C70_NUMBER_SRGB;
        comp_swap = NVMTL_V_028C70_SWAP_STD;
        if (is_fp16_export) {
            sx_downconvert = NVMTL_G1_V_028754_SX_RT_EXPORT_8_8_8_8;
            sx_epsilon = 0u;
        }
        break;
    case NVMTL_G1_FMT_RGB10A2_UNORM:
    case NVMTL_G1_FMT_BGR10A2_UNORM:
        cb_fmt = NVMTL_G1_V_028C70_COLOR_2_10_10_10;
        num_type = NVMTL_G1_V_028C70_NUMBER_UNORM;
        comp_swap = rt->format == NVMTL_G1_FMT_BGR10A2_UNORM ? NVMTL_V_028C70_SWAP_ALT : NVMTL_V_028C70_SWAP_STD;
        if (is_fp16_export) {
            sx_downconvert = NVMTL_G1_V_028754_SX_RT_EXPORT_2_10_10_10;
            sx_epsilon = NVMTL_G1_V_028758_10BIT_FORMAT_0_5;
        }
        break;
    case NVMTL_G1_FMT_RGBA16_FLOAT:
        cb_fmt = NVMTL_G1_V_028C70_COLOR_16_16_16_16;
        num_type = NVMTL_G1_V_028C70_NUMBER_FLOAT;
        comp_swap = NVMTL_V_028C70_SWAP_STD;
        sx_downconvert = NVMTL_G1_V_028754_SX_RT_EXPORT_NO_CONV;
        sx_epsilon = 0u;
        break;
    default:
        return NVMTL_G1_EXEC_ERR_ARG;
    }

    if (bpp == 0u || (rt->row_pitch_bytes % bpp) != 0u)
        return NVMTL_G1_EXEC_ERR_ARG;
    const uint32_t pitch_pixels = rt->row_pitch_bytes / bpp;
    if (pitch_pixels == 0u || pitch_pixels > NVMTL_GFX11_RT_MAX_DIM)
        return NVMTL_G1_EXEC_ERR_ARG;

    const uint32_t blend_clamp = (num_type == NVMTL_G1_V_028C70_NUMBER_FLOAT) ? 0u : 1u;
    const uint32_t cb_color0_view = NVMTL_S_028C6C_SLICE_START(0u) |
                                    NVMTL_S_028C6C_SLICE_MAX_GFX10(0u) |
                                    NVMTL_S_028C6C_MIP_LEVEL_GFX10(0u);
    const uint32_t cb_color0_info = NVMTL_S_028C70_FORMAT_GFX11(cb_fmt) |
                                    NVMTL_S_028C70_NUMBER_TYPE(num_type) |
                                    NVMTL_S_028C70_COMP_SWAP(comp_swap) |
                                    NVMTL_S_028C70_BLEND_CLAMP(blend_clamp) |
                                    NVMTL_S_028C70_SIMPLE_FLOAT(1u);
    const uint32_t cb_color0_attrib = NVMTL_S_028C74_NUM_FRAGMENTS_GFX11(0u) |
                                      NVMTL_S_028C74_FORCE_DST_ALPHA_1_GFX11(0u);
    const uint32_t cb_color0_fdcc = 0u;

    const uint64_t base_256b = rt->vmid_b_va >> 8;
    const uint32_t cb_color0_base = (uint32_t)(base_256b & 0xFFFFFFFFull);
    const uint32_t cb_color0_base_ext = NVMTL_S_028E40_BASE_256B((uint32_t)(base_256b >> 32));
    const uint32_t cb_color0_attrib2 = NVMTL_S_028EC0_MIP0_HEIGHT(rt->height - 1u) |
                                       NVMTL_S_028EC0_MIP0_WIDTH(pitch_pixels - 1u) |
                                       NVMTL_S_028EC0_MAX_MIP(0u);
    const uint32_t cb_color0_attrib3 = NVMTL_S_028EE0_MIP0_DEPTH(1u) |
                                       NVMTL_S_028EE0_COLOR_SW_MODE(NVMTL_ADDR_SW_LINEAR) |
                                       NVMTL_S_028EE0_RESOURCE_TYPE(NVMTL_ADDR_RSRC_TEX_2D);

    nvmtl_g1_exec_status st;
    const uint32_t cb_seq[4] = { cb_color0_view, cb_color0_info, cb_color0_attrib, cb_color0_fdcc };
    if ((st = g1_emit_ctx_reg_seq(ib, NVMTL_R_028C6C_CB_COLOR0_VIEW, cb_seq, 4u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028C60_CB_COLOR0_BASE, cb_color0_base)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028E40_CB_COLOR0_BASE_EXT, cb_color0_base_ext)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028C94_CB_COLOR0_DCC_BASE, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028EA0_CB_COLOR0_DCC_BASE_EXT, 0u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028EC0_CB_COLOR0_ATTRIB2, cb_color0_attrib2)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028EE0_CB_COLOR0_ATTRIB3, cb_color0_attrib3)) != NVMTL_G1_EXEC_OK) return st;

    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028238_CB_TARGET_MASK, 0x0000000Fu)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_02823C_CB_SHADER_MASK, 0x0000000Fu)) != NVMTL_G1_EXEC_OK) return st;
    const uint32_t cb_color_ctrl = NVMTL_S_028808_MODE(NVMTL_V_028808_CB_NORMAL) |
                                   NVMTL_S_028808_ROP3(NVMTL_V_028808_ROP3_COPY);
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028808_CB_COLOR_CONTROL, cb_color_ctrl)) != NVMTL_G1_EXEC_OK) return st;

    const uint32_t sx_seq[3] = { sx_downconvert, sx_epsilon, 0u };
    return g1_emit_ctx_reg_seq(ib, NVMTL_R_028754_SX_PS_DOWNCONVERT, sx_seq, 3u);
}

static nvmtl_g1_exec_status g1_validate_vs_meta(const nvmtl_g1_exec_vs_shader *vs)
{
    if (!vs) return NVMTL_G1_EXEC_ERR_SHADER_META;
    if (vs->wave_size != 32u) return NVMTL_G1_EXEC_ERR_SHADER_META;
    if (!g1_is_valid_va(vs->isa_va, NVMTL_GFX11_ISA_ALIGN)) return NVMTL_G1_EXEC_ERR_SHADER_META;
    if (vs->user_sgpr_count > NVMTL_G1_EXEC_MAX_USER_SGPRS) return NVMTL_G1_EXEC_ERR_SHADER_META;
    if ((vs->spi_shader_pos_format & 0xFu) == 0u) return NVMTL_G1_EXEC_ERR_SHADER_META;
    if (vs->vs_param_exports > 32u) return NVMTL_G1_EXEC_ERR_SHADER_META;
    if (vs->user_data_layout != NVMTL_G1_VS_USER_DATA_LEGACY &&
        (vs->user_data_layout != NVMTL_G1_VS_USER_DATA_MATRIX_VERTEX_INPUT_TABLE ||
         vs->user_sgpr_count != 8u || vs->vs_has_attr_ring != 1u || vs->vs_param_exports != 1u))
        return NVMTL_G1_EXEC_ERR_SHADER_META;
    const int rsrc_scratch = ((vs->rsrc2 & NVMTL_G1_RSRC2_SCRATCH_EN) != 0u);
    if (rsrc_scratch && (vs->scratch_bytes_per_wave == 0u ||
                         (vs->scratch_bytes_per_wave & (NVMTL_G1_SCRATCH_WAVESIZE_GRANULARITY - 1u)) != 0u))
        return NVMTL_G1_EXEC_ERR_SHADER_META;
    if (!rsrc_scratch && vs->scratch_bytes_per_wave != 0u)
        return NVMTL_G1_EXEC_ERR_SHADER_META;
    return NVMTL_G1_EXEC_OK;
}

static int g1_spi_ps_input_valid(uint32_t v)
{
    /* GFX11 hardware invariants (radv_compute_spi_ps_input):
     *  1. At least one of PERSP_x (0..3), LINEAR_x (4..6), or LINE_STIPPLE_TEX_ENA (7).
     *  2. POS_W_FLOAT_ENA (bit 11) requires at least one PERSP_x bit (0..3). */
    if ((v & NVMTL_G1_SPI_PS_BARYC_OR_STIPPLE_MASK) == 0u) return 0;
    if ((v & NVMTL_G1_SPI_PS_POS_W_FLOAT_ENA) != 0u &&
        (v & NVMTL_G1_SPI_PS_PERSP_ANY_MASK) == 0u)
        return 0;
    return 1;
}

static nvmtl_g1_exec_status g1_validate_ps_meta(const nvmtl_g1_exec_ps_shader *ps)
{
    if (!ps) return NVMTL_G1_EXEC_ERR_SHADER_META;
    if (ps->wave_size != 32u) return NVMTL_G1_EXEC_ERR_SHADER_META;
    if (!g1_is_valid_va(ps->isa_va, NVMTL_GFX11_ISA_ALIGN)) return NVMTL_G1_EXEC_ERR_SHADER_META;
    if (ps->user_sgpr_count > NVMTL_G1_EXEC_MAX_USER_SGPRS) return NVMTL_G1_EXEC_ERR_SHADER_META;
    if (!g1_spi_ps_input_valid(ps->spi_ps_input_ena) ||
        !g1_spi_ps_input_valid(ps->spi_ps_input_addr))
        return NVMTL_G1_EXEC_ERR_SHADER_META;
    if ((ps->spi_ps_in_control & NVMTL_S_0286D8_PS_W32_EN(1u)) == 0u) return NVMTL_G1_EXEC_ERR_SHADER_META;
    if ((ps->spi_shader_col_format & 0xFu) == 0u) return NVMTL_G1_EXEC_ERR_SHADER_META;
    if ((ps->cb_shader_mask & 0xFu) == 0u) return NVMTL_G1_EXEC_ERR_SHADER_META;
    if (ps->n_ps_input_cntl > NVMTL_G1_MAX_PS_INPUT_CNTL) return NVMTL_G1_EXEC_ERR_SHADER_META;
    const int rsrc_scratch = ((ps->rsrc2 & NVMTL_G1_RSRC2_SCRATCH_EN) != 0u);
    if (rsrc_scratch && (ps->scratch_bytes_per_wave == 0u ||
                         (ps->scratch_bytes_per_wave & (NVMTL_G1_SCRATCH_WAVESIZE_GRANULARITY - 1u)) != 0u))
        return NVMTL_G1_EXEC_ERR_SHADER_META;
    if (!rsrc_scratch && ps->scratch_bytes_per_wave != 0u)
        return NVMTL_G1_EXEC_ERR_SHADER_META;
    return NVMTL_G1_EXEC_OK;
}

static nvmtl_g1_exec_status g1_emit_vs_pipeline(nvmtl_gfx11_ib *ib, const nvmtl_g1_exec_vs_shader *vs)
{
    nvmtl_g1_exec_status st = g1_validate_vs_meta(vs);
    if (st != NVMTL_G1_EXEC_OK) return st;

    const uint32_t pgm_es[2] = {
        (uint32_t)(vs->isa_va >> 8),
        (uint32_t)((vs->isa_va >> 40) & 0xFFu),
    };
    if ((st = g1_emit_sh_reg_seq(ib, NVMTL_R_00B320_SPI_SHADER_PGM_LO_ES, pgm_es, 2u)) != NVMTL_G1_EXEC_OK) return st;

    const uint32_t rsrc12[2] = { vs->rsrc1, vs->rsrc2 };
    if ((st = g1_emit_sh_reg_seq(ib, NVMTL_R_00B228_SPI_SHADER_PGM_RSRC1_GS, rsrc12, 2u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_sh_reg(ib, NVMTL_R_00B21C_SPI_SHADER_PGM_RSRC3_GS, vs->rsrc3)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_sh_reg(ib, NVMTL_R_00B204_SPI_SHADER_PGM_RSRC4_GS, vs->rsrc4)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_sh_reg(ib, NVMTL_R_00B200_SPI_SHADER_PGM_CHKSUM_GS, 0u)) != NVMTL_G1_EXEC_OK) return st;

    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_02881C_PA_CL_VS_OUT_CNTL, vs->pa_cl_vs_out_cntl)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028B90_VGT_GS_INSTANCE_CNT, NVMTL_S_028B90_CNT(1u))) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028A84_VGT_PRIMITIVEID_EN, 0u)) != NVMTL_G1_EXEC_OK) return st;

    const uint32_t idx_pos[2] = {
        NVMTL_S_028708_IDX0_EXPORT_FORMAT(NVMTL_V_028708_SPI_SHADER_1COMP),
        vs->spi_shader_pos_format,
    };
    if ((st = g1_emit_ctx_reg_seq(ib, NVMTL_R_028708_SPI_SHADER_IDX_FORMAT, idx_pos, 2u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_0286C4_SPI_VS_OUT_CONFIG, vs->spi_vs_out_config)) != NVMTL_G1_EXEC_OK) return st;

    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_0287FC_GE_MAX_OUTPUT_PER_SUBGROUP,
                              NVMTL_S_0287FC_MAX_VERTS_PER_SUBGROUP(128u))) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028B4C_GE_NGG_SUBGRP_CNTL,
                              NVMTL_S_028B4C_PRIM_AMP_FACTOR(1u) | NVMTL_S_028B4C_THDS_PER_SUBGRP(0u))) != NVMTL_G1_EXEC_OK)
        return st;

    const uint32_t vgt_stages = NVMTL_S_028B54_ES_EN(NVMTL_V_028B54_ES_STAGE_REAL) |
                                NVMTL_S_028B54_PRIMGEN_EN(1u) |
                                NVMTL_S_028B54_MAX_PRIMGRP_IN_WAVE(2u) |
                                NVMTL_S_028B54_GS_W32_EN(1u) |
                                NVMTL_S_028B54_PRIMGEN_PASSTHRU_EN(1u) |
                                NVMTL_S_028B54_PRIMGEN_PASSTHRU_NO_MSG(1u);
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_028B54_VGT_SHADER_STAGES_EN, vgt_stages)) != NVMTL_G1_EXEC_OK) return st;

    const uint32_t ge_cntl = NVMTL_S_03096C_PRIMS_PER_SUBGRP(128u) |
                             NVMTL_S_03096C_VERTS_PER_SUBGRP(128u) |
                             NVMTL_S_03096C_PRIM_GRP_SIZE_GFX11(252u);
    if ((st = g1_emit_ucfg_reg(ib, NVMTL_R_03096C_GE_CNTL, ge_cntl)) != NVMTL_G1_EXEC_OK) return st;

    const uint32_t late_alloc = (vs->rsrc4 >> 16) & 0x7Fu;
    const uint32_t oversub_pc_lines = late_alloc ? 256u : 0u; /* matches RADV: late_alloc ? pc_lines/4 : 0 */
    const uint32_t ge_pc_alloc = NVMTL_S_030980_OVERSUB_EN(oversub_pc_lines > 0u ? 1u : 0u) |
                                 NVMTL_S_030980_NUM_PC_LINES(oversub_pc_lines > 0u ? oversub_pc_lines - 1u : 0u);
    return g1_emit_ucfg_reg(ib, NVMTL_R_030980_GE_PC_ALLOC, ge_pc_alloc);
}

static nvmtl_g1_exec_status g1_emit_ps_pipeline(nvmtl_gfx11_ib *ib, const nvmtl_g1_exec_ps_shader *ps)
{
    nvmtl_g1_exec_status st = g1_validate_ps_meta(ps);
    if (st != NVMTL_G1_EXEC_OK) return st;

    const uint32_t ps_pgm[4] = {
        (uint32_t)(ps->isa_va >> 8),
        (uint32_t)((ps->isa_va >> 40) & 0xFFu),
        ps->rsrc1,
        ps->rsrc2,
    };
    if ((st = g1_emit_sh_reg_seq(ib, NVMTL_R_00B020_SPI_SHADER_PGM_LO_PS, ps_pgm, 4u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_sh_reg(ib, NVMTL_R_00B01C_SPI_SHADER_PGM_RSRC3_PS, ps->rsrc3)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_sh_reg(ib, NVMTL_R_00B004_SPI_SHADER_PGM_RSRC4_PS, ps->rsrc4)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_sh_reg(ib, NVMTL_R_00B018_SPI_SHADER_PGM_CHKSUM_PS, 0u)) != NVMTL_G1_EXEC_OK) return st;

    const uint32_t ps_in_ena_addr[2] = { ps->spi_ps_input_ena, ps->spi_ps_input_addr };
    if ((st = g1_emit_ctx_reg_seq(ib, NVMTL_R_0286CC_SPI_PS_INPUT_ENA, ps_in_ena_addr, 2u)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_0286D8_SPI_PS_IN_CONTROL, ps->spi_ps_in_control)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_0286E0_SPI_BARYC_CNTL, ps->spi_baryc_cntl)) != NVMTL_G1_EXEC_OK) return st;

    if (ps->n_ps_input_cntl > 0u) {
        if ((st = g1_emit_ctx_reg_seq(ib, NVMTL_G1_R_028644_SPI_PS_INPUT_CNTL_0,
                                      ps->ps_input_cntl, ps->n_ps_input_cntl)) != NVMTL_G1_EXEC_OK)
            return st;
    }

    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_02823C_CB_SHADER_MASK, ps->cb_shader_mask)) != NVMTL_G1_EXEC_OK) return st;
    if ((st = g1_emit_ctx_reg(ib, NVMTL_R_02880C_DB_SHADER_CONTROL, ps->db_shader_control)) != NVMTL_G1_EXEC_OK) return st;

    const uint32_t z_col[2] = { 0u, ps->spi_shader_col_format };
    return g1_emit_ctx_reg_seq(ib, NVMTL_R_028710_SPI_SHADER_Z_FORMAT, z_col, 2u);
}

static nvmtl_g1_exec_status g1_emit_draw_auto(nvmtl_gfx11_ib *ib, nvmtl_g1_prim_type prim,
                                              uint32_t vertex_count, uint32_t instance_count)
{
    uint32_t di_pt = NVMTL_V_008958_DI_PT_TRILIST;
    if (prim == NVMTL_G1_PRIM_TRIANGLE_STRIP) {
        di_pt = NVMTL_G1_V_008958_DI_PT_TRISTRIP;
    } else if (prim != NVMTL_G1_PRIM_TRIANGLE) {
        return NVMTL_G1_EXEC_ERR_ARG;
    }
    if (vertex_count == 0u || instance_count == 0u)
        return NVMTL_G1_EXEC_ERR_ARG;

    nvmtl_g1_exec_status st;
    if ((st = g1_emit_ucfg_reg_idx(ib, NVMTL_R_030908_VGT_PRIMITIVE_TYPE, 1u, di_pt)) != NVMTL_G1_EXEC_OK)
        return st;
    if ((st = g1_emit_ucfg_reg(ib, NVMTL_R_030998_VGT_GS_OUT_PRIM_TYPE,
                               NVMTL_S_030998_OUTPRIM_TYPE(NVMTL_V_030998_TRISTRIP))) != NVMTL_G1_EXEC_OK)
        return st;

    st = g1_ib_reserve(ib, 5u);
    if (st != NVMTL_G1_EXEC_OK) return st;
    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_NUM_INSTANCES, 1u));
    g1_ib_push(ib, instance_count);

    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO, 2u));
    g1_ib_push(ib, vertex_count);
    g1_ib_push(ib, NVMTL_V_0287F0_DI_SRC_SEL_AUTO_INDEX);
    return NVMTL_G1_EXEC_OK;
}

static nvmtl_g1_exec_status g1_emit_inter_draw_raw_barrier(nvmtl_gfx11_ib *ib)
{
    /* Flush CB0 + GL2 writeback/invalidate + texture L0/L1 invalidate before a draw samples
     * pixels written by an earlier draw (or clear) in the same render pass. */
    nvmtl_g1_exec_status st = g1_ib_reserve(ib, 2u + 8u + 8u);
    if (st != NVMTL_G1_EXEC_OK) return st;

    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_EVENT_WRITE, 1u));
    g1_ib_push(ib, NVMTL_GFX11_EVENT_TYPE(NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_META) |
                   NVMTL_GFX11_EVENT_INDEX(0u));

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
    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u));
    g1_ib_push(ib, rel_w1);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, 0u);

    /* Wait for CB flush in CP_ME and invalidate texture/L1/L2 read paths via GCR_CNTL. */
    const uint32_t acq_w1 = NVMTL_GFX11_S_581B_PWS_STAGE_SEL(NVMTL_GFX11_V_581B_CP_ME) |
                            NVMTL_GFX11_S_581B_PWS_COUNTER_SEL(NVMTL_GFX11_V_581B_TS_SELECT) |
                            NVMTL_GFX11_S_581B_PWS_ENA2(1u) |
                            NVMTL_GFX11_S_581B_PWS_COUNT(0u);
    const uint32_t gcr_inv = NVMTL_GFX11_S_587_GLV_INV(1u) |
                             NVMTL_GFX11_S_587_GL1_INV(1u) |
                             NVMTL_GFX11_S_587_GL2_INV(1u) |
                             NVMTL_GFX11_S_587_SEQ(NVMTL_GFX11_V_587_SEQ_FORWARD);
    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_ACQUIRE_MEM, 7u));
    g1_ib_push(ib, acq_w1);
    g1_ib_push(ib, 0xFFFFFFFFu);
    g1_ib_push(ib, 0x01FFFFFFu);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, NVMTL_GFX11_S_586B_PWS_ENA(1u));
    g1_ib_push(ib, gcr_inv);
    return NVMTL_G1_EXEC_OK;
}

static nvmtl_g1_exec_status g1_emit_inter_draw_ps_flush(nvmtl_gfx11_ib *ib)
{
    nvmtl_g1_exec_status st = g1_ib_reserve(ib, 2u);
    if (st != NVMTL_G1_EXEC_OK) return st;
    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_EVENT_WRITE, 1u));
    g1_ib_push(ib, NVMTL_GFX11_EVENT_TYPE(NVMTL_GFX11_V_028A90_PS_PARTIAL_FLUSH) |
                   NVMTL_GFX11_EVENT_INDEX(4u));
    return NVMTL_G1_EXEC_OK;
}

static nvmtl_g1_exec_status g1_emit_post_pass_flush_and_fence(nvmtl_gfx11_ib *ib,
                                                              uint64_t fence_va,
                                                              uint64_t fence_seq)
{
    /* VGT_FLUSH (2) + FLUSH_AND_INV_CB_META (2) + PWS RELEASE_MEM (8) + ACQUIRE_MEM PWS (8)
     * + optional separate 64-bit fence RELEASE_MEM (8 when fence_va != 0).
     * Never combine PWS_ENABLE=1 with DATA_SEL!=0 in the same RELEASE_MEM (Mesa ac_cmdbuf_cp.c). */
    const size_t need = (fence_va != 0ull) ? 28u : 20u;
    nvmtl_g1_exec_status st = g1_ib_reserve(ib, need);
    if (st != NVMTL_G1_EXEC_OK) return st;

    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_EVENT_WRITE, 1u));
    g1_ib_push(ib, NVMTL_GFX11_EVENT_TYPE(NVMTL_G1_V_028A90_VGT_FLUSH) |
                   NVMTL_GFX11_EVENT_INDEX(0u));

    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_EVENT_WRITE, 1u));
    g1_ib_push(ib, NVMTL_GFX11_EVENT_TYPE(NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_META) |
                   NVMTL_GFX11_EVENT_INDEX(0u));

    /* 1) PWS flush RELEASE_MEM: CB data flush+inv, GLM WB/INV, GLV/GL1 INV, GL2 WB/INV,
     *    SEQ=FWD, PWS_ENABLE=1, rel_w2=0, addr=0, data=0 (matches live-proven G0.5). */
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

    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u));
    g1_ib_push(ib, rel_w1);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, 0u);

    const uint32_t acq_w1 = NVMTL_GFX11_S_581B_PWS_STAGE_SEL(NVMTL_GFX11_V_581B_CP_ME) |
                            NVMTL_GFX11_S_581B_PWS_COUNTER_SEL(NVMTL_GFX11_V_581B_TS_SELECT) |
                            NVMTL_GFX11_S_581B_PWS_ENA2(1u) |
                            NVMTL_GFX11_S_581B_PWS_COUNT(0u);
    g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_ACQUIRE_MEM, 7u));
    g1_ib_push(ib, acq_w1);
    g1_ib_push(ib, 0xFFFFFFFFu);
    g1_ib_push(ib, 0x01FFFFFFu);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, 0u);
    g1_ib_push(ib, NVMTL_GFX11_S_586B_PWS_ENA(1u));
    g1_ib_push(ib, 0u);

    /* 2) Optional separate 64-bit fence RELEASE_MEM: BOTTOM_OF_PIPE_TS, PWS_ENABLE=0,
     *    DST_SEL=MEM, DATA_SEL=SEND_64_BIT_DATA for PhxAccel zero-copy handoff. */
    if (fence_va != 0ull) {
        const uint32_t fence_w1 = NVMTL_GFX11_S_491_EVENT_TYPE(NVMTL_G1_V_028A90_BOTTOM_OF_PIPE_TS) |
                                  NVMTL_GFX11_S_491_EVENT_INDEX(NVMTL_GFX11_V_491_END_OF_PIPE) |
                                  NVMTL_GFX11_S_491_PWS_ENABLE(0u);
        const uint32_t fence_w2 = NVMTL_G1_S_492_DST_SEL(NVMTL_G1_V_492_DST_MEM) |
                                  NVMTL_G1_S_492_INT_SEL(NVMTL_G1_V_492_INT_NONE) |
                                  NVMTL_G1_S_492_DATA_SEL(NVMTL_G1_V_492_DATA_64BIT);
        g1_ib_push(ib, NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u));
        g1_ib_push(ib, fence_w1);
        g1_ib_push(ib, fence_w2);
        g1_ib_push(ib, (uint32_t)(fence_va & 0xFFFFFFFFull));
        g1_ib_push(ib, (uint32_t)(fence_va >> 32));
        g1_ib_push(ib, (uint32_t)(fence_seq & 0xFFFFFFFFull));
        g1_ib_push(ib, (uint32_t)(fence_seq >> 32));
        g1_ib_push(ib, 0u);
    }

    return NVMTL_G1_EXEC_OK;
}

/* ---- Shader Selection & User-Data Packing ------------------------------------------------------------------------ */

static const nvmtl_g1_exec_vs_shader *g1_select_vs(const nvmtl_g1_exec_shader_set *sh,
                                                   const nvmtl_g1_draw_desc *d)
{
    if (d->pipeline.archetype == NVMTL_G1_SHADER_AIR_NIR_GFX && sh->custom_vs.isa_va != 0ull)
        return &sh->custom_vs;
    return &sh->quad_vs;
}

static const nvmtl_g1_exec_ps_shader *g1_select_ps(const nvmtl_g1_exec_shader_set *sh,
                                                   const nvmtl_g1_draw_desc *d)
{
    switch (d->pipeline.archetype) {
    case NVMTL_G1_SHADER_SOLID_FILL:
        return &sh->solid_ps;
    case NVMTL_G1_SHADER_TEXTURED_QUAD:
    case NVMTL_G1_SHADER_TEXTURED_QUAD_MASK:
        return &sh->textured_ps;
    case NVMTL_G1_SHADER_ROUNDED_RECT_CLIP:
        return &sh->rounded_rect_ps;
    case NVMTL_G1_SHADER_AIR_NIR_GFX:
    case NVMTL_G1_SHADER_GAUSSIAN_BLUR:
    case NVMTL_G1_SHADER_COLOR_SPACE_TONEMAP:
        return &sh->custom_ps;
    default:
        return NULL;
    }
}

static uint64_t g1_select_vs_ubo_va(const nvmtl_g1_exec_draw_aux *aux)
{
    if (!aux) return 0ull;
    if (aux->vs_ubo_va != 0ull) return aux->vs_ubo_va;
    return aux->uniform_buf_va;
}

static uint64_t g1_select_ps_ubo_va(const nvmtl_g1_exec_draw_aux *aux)
{
    if (!aux) return 0ull;
    if (aux->ps_ubo_va != 0ull) return aux->ps_ubo_va;
    return aux->uniform_buf_va;
}

static nvmtl_g1_exec_status g1_emit_vs_user_data(nvmtl_gfx11_ib *ib,
                                                 const nvmtl_g1_exec_vs_shader *vs,
                                                 const nvmtl_g1_exec_draw_aux *aux,
                                                 uint32_t rt_w, uint32_t rt_h,
                                                 const uint32_t attr_vdesc[4])
{
    uint32_t ud[NVMTL_G1_EXEC_MAX_USER_SGPRS];
    memset(ud, 0, sizeof ud);
    uint32_t cnt = 0u;

    /* Determine pixel-space destination rect and UV rect (defaulting to full RT / unit UV). */
    float x0 = 0.0f, y0 = 0.0f, x1 = (float)rt_w, y1 = (float)rt_h;
    float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
    if (aux) {
        if (aux->dst_rect[2] > aux->dst_rect[0] && aux->dst_rect[3] > aux->dst_rect[1]) {
            x0 = aux->dst_rect[0];
            y0 = aux->dst_rect[1];
            x1 = aux->dst_rect[2];
            y1 = aux->dst_rect[3];
        }
        if (aux->uv_rect[0] != 0.0f || aux->uv_rect[1] != 0.0f ||
            aux->uv_rect[2] != 0.0f || aux->uv_rect[3] != 0.0f) {
            u0 = aux->uv_rect[0];
            v0 = aux->uv_rect[1];
            u1 = aux->uv_rect[2];
            v1 = aux->uv_rect[3];
        }
    }

    if (vs->user_data_layout == NVMTL_G1_VS_USER_DATA_MATRIX_VERTEX_INPUT_TABLE) {
        ud[0] = (uint32_t)aux->vs_ubo_va;
        ud[1] = (uint32_t)(aux->vs_ubo_va >> 32);
        memcpy(ud + 2u, attr_vdesc, 4u * sizeof *ud);
        ud[6] = (uint32_t)aux->vs_vertex_input_table_va;
        ud[7] = (uint32_t)(aux->vs_vertex_input_table_va >> 32);
        cnt = 8u;
    } else if (vs->user_sgpr_count == 10u && vs->vs_has_attr_ring) {
        /* Three direct buffer addresses followed by the attribute-ring V#. */
        for (uint32_t i = 0; i < 3u; i++) {
            const uint64_t va = aux->vs_direct_buffer_va[i];
            ud[2u * i] = (uint32_t)va;
            ud[2u * i + 1u] = (uint32_t)(va >> 32);
        }
        memcpy(ud + 6u, attr_vdesc, 4u * sizeof *ud);
        cnt = 10u;
    } else if (vs->user_sgpr_count == 6u && vs->vs_has_attr_ring) {
        /* Stage 3 Phase 9 gfx_vs_quad_pos_uv ABI: [0..1] split VS UBO BDA, [2..5] attr_ring V#. */
        const uint64_t vs_ubo = g1_select_vs_ubo_va(aux);
        ud[0] = (uint32_t)(vs_ubo & 0xFFFFFFFFull);
        ud[1] = (uint32_t)(vs_ubo >> 32);
        ud[2] = attr_vdesc[0];
        ud[3] = attr_vdesc[1];
        ud[4] = attr_vdesc[2];
        ud[5] = attr_vdesc[3];
        cnt = 6u;
    } else if (vs->user_sgpr_count == 12u && vs->vs_has_attr_ring) {
        /* G0.5 inline-SGPR quad VS ABI: [0..3] NDC rect, [4..7] UV rect, [8..11] attr_ring V#. */
        const float inv_w = 2.0f / (float)rt_w;
        const float inv_h = 2.0f / (float)rt_h;
        ud[0] = g1_f32_to_u32(x0 * inv_w - 1.0f);
        ud[1] = g1_f32_to_u32(y0 * inv_h - 1.0f);
        ud[2] = g1_f32_to_u32(x1 * inv_w - 1.0f);
        ud[3] = g1_f32_to_u32(y1 * inv_h - 1.0f);
        ud[4] = g1_f32_to_u32(u0);
        ud[5] = g1_f32_to_u32(v0);
        ud[6] = g1_f32_to_u32(u1);
        ud[7] = g1_f32_to_u32(v1);
        ud[8] = attr_vdesc[0];
        ud[9] = attr_vdesc[1];
        ud[10] = attr_vdesc[2];
        ud[11] = attr_vdesc[3];
        cnt = 12u;
    } else if (vs->user_sgpr_count > 0u) {
        /* Generic Stage 3 VS ABI: split VS UBO BDA in [0..1], trailing 4-dw attr_ring V# if vs_has_attr_ring. */
        cnt = vs->user_sgpr_count;
        if (cnt > NVMTL_G1_EXEC_MAX_USER_SGPRS) return NVMTL_G1_EXEC_ERR_SHADER_META;
        const uint64_t vs_ubo = g1_select_vs_ubo_va(aux);
        if (cnt >= 2u) {
            ud[0] = (uint32_t)(vs_ubo & 0xFFFFFFFFull);
            ud[1] = (uint32_t)(vs_ubo >> 32);
        }
        if (vs->vs_has_attr_ring && cnt >= 4u) {
            const uint32_t base = cnt - 4u;
            ud[base + 0u] = attr_vdesc[0];
            ud[base + 1u] = attr_vdesc[1];
            ud[base + 2u] = attr_vdesc[2];
            ud[base + 3u] = attr_vdesc[3];
        }
    }

    if (cnt == 0u) return NVMTL_G1_EXEC_OK;
    return g1_emit_sh_reg_seq(ib, NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0, ud, cnt);
}

static nvmtl_g1_exec_status g1_emit_ps_user_data_for_draw(nvmtl_gfx11_ib *ib,
                                                          const nvmtl_g1_draw_desc *d,
                                                          const nvmtl_g1_exec_ps_shader *ps,
                                                          const nvmtl_g1_exec_draw_aux *aux,
                                                          uint8_t *set0_cursor,
                                                          size_t set0_rem,
                                                          uint32_t *set0_used_out)
{
    uint32_t ud[NVMTL_G1_EXEC_MAX_USER_SGPRS];
    memset(ud, 0, sizeof ud);
    uint32_t cnt = 0u;

    if (aux && aux->ps_direct_table) {
        const uint32_t nbuf = aux->ps_direct_buffer_count;
        const uint32_t ntex = d->n_frag_textures;
        if (d->pipeline.archetype != NVMTL_G1_SHADER_AIR_NIR_GFX || !ps->has_textures ||
            nbuf > sizeof aux->ps_direct_buffer_va / sizeof aux->ps_direct_buffer_va[0] ||
            2u * (nbuf + 1u) > NVMTL_G1_EXEC_MAX_USER_SGPRS ||
            ps->user_sgpr_count != 2u * (nbuf + 1u) ||
            !ntex || ntex > 2u || d->n_frag_samplers != 1u ||
            d->frag_textures[0].tex_type != NVMTL_G1_TEX_2D ||
            (ntex == 2u && d->frag_textures[1].tex_type != NVMTL_G1_TEX_1D_ARRAY) ||
            aux->emit_inline_tex_sgprs || aux->ps_ubo_va || !set0_cursor || !set0_used_out)
            return NVMTL_G1_EXEC_ERR_SHADER_META;
        const uint32_t bytes = ((ntex + 1u) * NVMTL_G1_DIRECT_DESC_SLOT_BYTES + 63u) & ~63u;
        if (set0_rem < bytes || !g1_is_valid_va_span(aux->set0_table_va, 64u, bytes))
            return NVMTL_G1_EXEC_ERR_SHADER_META;
        for (uint32_t i = 0; i < nbuf; i++) {
            const uint64_t va = aux->ps_direct_buffer_va[i];
            if (!g1_is_valid_va_span(va, 4u, 4u)) return NVMTL_G1_EXEC_ERR_SHADER_META;
            ud[2u * i] = (uint32_t)va;
            ud[2u * i + 1u] = (uint32_t)(va >> 32);
        }
        ud[2u * nbuf] = (uint32_t)aux->set0_table_va;
        ud[2u * nbuf + 1u] = (uint32_t)(aux->set0_table_va >> 32);
        memset(set0_cursor, 0, bytes);
        for (uint32_t i = 0; i < ntex; i++) {
            uint32_t tex[8];
            const nvmtl_g1_exec_status st = nvmtl_g1_exec_encode_tex_desc(&d->frag_textures[i], tex);
            if (st != NVMTL_G1_EXEC_OK) return st;
            memcpy(set0_cursor + i * NVMTL_G1_DIRECT_DESC_SLOT_BYTES, tex, sizeof tex);
        }
        uint32_t sampler[4];
        const nvmtl_g1_exec_status st = nvmtl_g1_exec_encode_sampler_desc(&d->frag_samplers[0], sampler);
        if (st != NVMTL_G1_EXEC_OK) return st;
        memcpy(set0_cursor + ntex * NVMTL_G1_DIRECT_DESC_SLOT_BYTES, sampler, sizeof sampler);
        *set0_used_out = bytes;
        return g1_emit_sh_reg_seq(ib, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0, ud, ps->user_sgpr_count);
    }

    /* Encode P2 T# and S# descriptors whenever the draw binds textures/samplers. */
    uint32_t t_desc[8] = { 0 };
    uint32_t s_desc[4] = { 0 };
    int have_tex = 0;
    if (d->n_frag_textures > 0u) {
        nvmtl_g1_exec_status st = nvmtl_g1_exec_encode_tex_desc(&d->frag_textures[0], t_desc);
        if (st != NVMTL_G1_EXEC_OK) return st;
        if (d->n_frag_samplers > 0u) {
            st = nvmtl_g1_exec_encode_sampler_desc(&d->frag_samplers[0], s_desc);
            if (st != NVMTL_G1_EXEC_OK) return st;
        } else {
            nvmtl_g1_sampler_desc def_samp;
            memset(&def_samp, 0, sizeof def_samp);
            def_samp.min_filter = NVMTL_G1_FILTER_LINEAR;
            def_samp.mag_filter = NVMTL_G1_FILTER_LINEAR;
            def_samp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
            def_samp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
            def_samp.max_anisotropy = 1u;
            st = nvmtl_g1_exec_encode_sampler_desc(&def_samp, s_desc);
            if (st != NVMTL_G1_EXEC_OK) return st;
        }
        have_tex = 1;

        /* Also validate any secondary fragment textures/samplers (e.g. A8/R8 mask texture). */
        for (uint32_t t = 1u; t < d->n_frag_textures; t++) {
            uint32_t extra_t[8];
            st = nvmtl_g1_exec_encode_tex_desc(&d->frag_textures[t], extra_t);
            if (st != NVMTL_G1_EXEC_OK) return st;
        }
        for (uint32_t s = 1u; s < d->n_frag_samplers; s++) {
            uint32_t extra_s[4];
            st = nvmtl_g1_exec_encode_sampler_desc(&d->frag_samplers[s], extra_s);
            if (st != NVMTL_G1_EXEC_OK) return st;
        }
    }

    if (have_tex && aux && aux->emit_inline_tex_sgprs) {
        /* G0.5 direct-SGPR textured PS layout: [0..7] T#, [8..11] S#. */
        memcpy(&ud[0], t_desc, sizeof t_desc);
        memcpy(&ud[8], s_desc, sizeof s_desc);
        cnt = 12u;
    } else if (have_tex) {
        /* Stage 3 Phase 9 Set-0 table layout: [0..1] split PS UBO BDA, [2..3] Set-0 T#/S# table BDA. */
        if (set0_cursor && set0_rem >= 64u) {
            memset(set0_cursor, 0, 64u);
            memcpy(set0_cursor + 0u, t_desc, 32u);
            memcpy(set0_cursor + 32u, s_desc, 16u);
            if (set0_used_out) *set0_used_out = 64u;
        }
        const uint64_t ps_ubo = g1_select_ps_ubo_va(aux);
        const uint64_t set0_va = (aux && aux->set0_table_va != 0ull) ? aux->set0_table_va : 0ull;
        ud[0] = (uint32_t)(ps_ubo & 0xFFFFFFFFull);
        ud[1] = (uint32_t)(ps_ubo >> 32);
        ud[2] = (uint32_t)(set0_va & 0xFFFFFFFFull);
        ud[3] = (uint32_t)(set0_va >> 32);
        cnt = (ps->user_sgpr_count >= 4u) ? ps->user_sgpr_count : 4u;
        if (cnt > NVMTL_G1_EXEC_MAX_USER_SGPRS) return NVMTL_G1_EXEC_ERR_SHADER_META;
    } else if (d->pipeline.archetype == NVMTL_G1_SHADER_SOLID_FILL && ps->user_sgpr_count == 4u) {
        /* Inline 4-float RGBA constant color (G0 solid PS layout). */
        const float r = aux ? aux->color_rgba[0] : 1.0f;
        const float g = aux ? aux->color_rgba[1] : 1.0f;
        const float b = aux ? aux->color_rgba[2] : 1.0f;
        const float a = aux ? aux->color_rgba[3] : 1.0f;
        ud[0] = g1_f32_to_u32(r);
        ud[1] = g1_f32_to_u32(g);
        ud[2] = g1_f32_to_u32(b);
        ud[3] = g1_f32_to_u32(a);
        cnt = 4u;
    } else if (ps->user_sgpr_count > 0u) {
        /* Stage 3 Phase 9 split PS UBO BDA layout (solid_color / rounded_rect_mask / custom). */
        const uint64_t ps_ubo = g1_select_ps_ubo_va(aux);
        ud[0] = (uint32_t)(ps_ubo & 0xFFFFFFFFull);
        ud[1] = (uint32_t)(ps_ubo >> 32);
        if (d->pipeline.archetype == NVMTL_G1_SHADER_ROUNDED_RECT_CLIP && ps->user_sgpr_count >= 4u && aux) {
            ud[2] = g1_f32_to_u32(aux->corner_radius_px);
            ud[3] = g1_f32_to_u32(aux->border_width_px);
        }
        cnt = ps->user_sgpr_count;
        if (cnt > NVMTL_G1_EXEC_MAX_USER_SGPRS) return NVMTL_G1_EXEC_ERR_SHADER_META;
    }

    if (cnt == 0u) return NVMTL_G1_EXEC_OK;
    return g1_emit_sh_reg_seq(ib, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0, ud, cnt);
}

/* ---- Standalone G1a/G1b Pass PM4 Encoder ------------------------------------------------------------------------- */

nvmtl_g1_exec_status nvmtl_g1_exec_encode_pass(nvmtl_gfx11_ib *ib,
                                               const nvmtl_g1_exec_pass_input *input,
                                               nvmtl_g1_exec_result *result_out)
{
    nvmtl_g1_exec_result local_res;
    memset(&local_res, 0, sizeof local_res);
    nvmtl_g1_exec_result *res = result_out ? result_out : &local_res;
    memset(res, 0, sizeof *res);

    if (!ib || !ib->buf || !input || !input->gate || !input->pass || !input->shaders) {
        res->status = NVMTL_G1_EXEC_ERR_ARG;
        return res->status;
    }

    /* 1. HARD PRE-FLIGHT GATE: invoke nvmtl_g1_classify_pass() BEFORE emitting a single dword.
     *    If ANY fallback bit is set OR execute_native == 0 (e.g., RADV or SHADOW mode), refuse cleanly. */
    nvmtl_g1_classify_pass(input->gate, input->pass, &res->verdict);
    if (!res->verdict.eligible || !res->verdict.execute_native ||
        res->verdict.fallback_mask != NVMTL_G1_FB_NONE) {
        res->status = NVMTL_G1_EXEC_ERR_FALLBACK;
        return res->status;
    }

    /* 2. Plan coherency barriers & batch estimate. */
    if (nvmtl_g1_plan_barriers(input->pass, &res->verdict, &res->barriers) != 0) {
        res->status = NVMTL_G1_EXEC_ERR_BARRIER_PLAN;
        return res->status;
    }
    (void)nvmtl_g1_plan_batch(input->pass, &res->verdict, &res->batch);

    /* 3. Validate mandatory GFX11 SPI Attribute Ring & optional fence VA before mutating `ib`. */
    if (!g1_is_valid_attr_ring(input->attr_ring_va, input->attr_ring_bytes)) {
        res->status = NVMTL_G1_EXEC_ERR_ATTR_RING;
        return res->status;
    }
    if (input->fence_va != 0ull && !g1_is_valid_va(input->fence_va, NVMTL_G1_EXEC_FENCE_ALIGN)) {
        res->status = NVMTL_G1_EXEC_ERR_FENCE;
        return res->status;
    }

    /* Pre-validate shaders required by clear quad and every draw in the pass, and collect peak
     * scratch_bytes_per_wave / SCRATCH_EN across all shaders bound by this pass. */
    uint32_t max_vs_params = 1u;
    uint32_t max_scratch_per_wave = 0u;
    int any_shader_scratch = 0;
    if (res->verdict.requires_clear_draw) {
        if (input->shaders->quad_vs.user_data_layout != NVMTL_G1_VS_USER_DATA_LEGACY ||
            g1_validate_vs_meta(&input->shaders->quad_vs) != NVMTL_G1_EXEC_OK ||
            g1_validate_ps_meta(&input->shaders->solid_ps) != NVMTL_G1_EXEC_OK) {
            res->status = NVMTL_G1_EXEC_ERR_SHADER_META;
            return res->status;
        }
        if (input->shaders->quad_vs.vs_param_exports > max_vs_params)
            max_vs_params = input->shaders->quad_vs.vs_param_exports;
        if ((input->shaders->quad_vs.rsrc2 & NVMTL_G1_RSRC2_SCRATCH_EN) != 0u) {
            any_shader_scratch = 1;
            if (input->shaders->quad_vs.scratch_bytes_per_wave > max_scratch_per_wave)
                max_scratch_per_wave = input->shaders->quad_vs.scratch_bytes_per_wave;
        }
        if ((input->shaders->solid_ps.rsrc2 & NVMTL_G1_RSRC2_SCRATCH_EN) != 0u) {
            any_shader_scratch = 1;
            if (input->shaders->solid_ps.scratch_bytes_per_wave > max_scratch_per_wave)
                max_scratch_per_wave = input->shaders->solid_ps.scratch_bytes_per_wave;
        }
    }
    for (uint32_t i = 0u; i < input->pass->draw_count; i++) {
        const nvmtl_g1_draw_desc *d = &input->pass->draws[i];
        const nvmtl_g1_exec_vs_shader *vs = g1_select_vs(input->shaders, d);
        const nvmtl_g1_exec_ps_shader *ps = g1_select_ps(input->shaders, d);
        if (g1_validate_vs_meta(vs) != NVMTL_G1_EXEC_OK ||
            g1_validate_ps_meta(ps) != NVMTL_G1_EXEC_OK) {
            res->status = NVMTL_G1_EXEC_ERR_SHADER_META;
            return res->status;
        }
        if (vs->user_data_layout == NVMTL_G1_VS_USER_DATA_MATRIX_VERTEX_INPUT_TABLE) {
            const nvmtl_g1_exec_draw_aux *aux = input->draw_aux ? &input->draw_aux[i] : NULL;
            if (d->pipeline.archetype != NVMTL_G1_SHADER_AIR_NIR_GFX || !aux ||
                !g1_is_valid_va_span(aux->vs_ubo_va, 16u, 64u) ||
                !g1_is_valid_va_span(aux->vs_vertex_input_table_va,
                                     NULLARC_AIR_NIR_VERTEX_INPUT_DESC_BYTES,
                                     NULLARC_AIR_NIR_VERTEX_INPUT_TABLE_BYTES)) {
                res->status = NVMTL_G1_EXEC_ERR_SHADER_META;
                return res->status;
            }
        } else if (vs->user_sgpr_count == 10u && vs->vs_has_attr_ring) {
            const nvmtl_g1_exec_draw_aux *aux = input->draw_aux ? &input->draw_aux[i] : NULL;
            if (d->pipeline.archetype != NVMTL_G1_SHADER_AIR_NIR_GFX ||
                vs->vs_param_exports != 1u || !aux ||
                !g1_is_valid_va(aux->vs_direct_buffer_va[0], 4u) ||
                !g1_is_valid_va(aux->vs_direct_buffer_va[1], 4u) ||
                !g1_is_valid_va(aux->vs_direct_buffer_va[2], 16u)) {
                res->status = NVMTL_G1_EXEC_ERR_SHADER_META;
                return res->status;
            }
        }
        if (vs->vs_param_exports > max_vs_params)
            max_vs_params = vs->vs_param_exports;
        if ((vs->rsrc2 & NVMTL_G1_RSRC2_SCRATCH_EN) != 0u) {
            any_shader_scratch = 1;
            if (vs->scratch_bytes_per_wave > max_scratch_per_wave)
                max_scratch_per_wave = vs->scratch_bytes_per_wave;
        }
        if ((ps->rsrc2 & NVMTL_G1_RSRC2_SCRATCH_EN) != 0u) {
            any_shader_scratch = 1;
            if (ps->scratch_bytes_per_wave > max_scratch_per_wave)
                max_scratch_per_wave = ps->scratch_bytes_per_wave;
        }
    }

    /* Fail-closed GFX11 graphics scratch ring validation:
     *   - If any bound shader has RSRC2.SCRATCH_EN=1, caller MUST supply a valid 256B-aligned
     *     scratch_va + sufficient scratch_bytes -> programmed into R_0286E8..R_0286F0.
     *   - If no shader uses scratch, reject partial/stray scratch_va/scratch_bytes unless all 0,
     *     and still explicitly emit SPI_TMPRING_SIZE=0 + SCRATCH_BASE=0 to wipe stale RADV state. */
    uint32_t tmpring_size = 0u;
    if (any_shader_scratch) {
        if (!g1_is_valid_va(input->scratch_va, NVMTL_G1_SCRATCH_BASE_ALIGN)) {
            res->status = NVMTL_G1_EXEC_ERR_SCRATCH;
            return res->status;
        }
        nvmtl_g1_exec_status sst = nvmtl_g1_exec_compute_tmpring_size(
            max_scratch_per_wave, input->scratch_bytes, input->scratch_waves, &tmpring_size);
        if (sst != NVMTL_G1_EXEC_OK) {
            res->status = sst;
            return sst;
        }
    } else if (input->scratch_va != 0ull || input->scratch_bytes != 0u || input->scratch_waves != 0u) {
        res->status = NVMTL_G1_EXEC_ERR_SCRATCH;
        return res->status;
    }

    uint32_t attr_vdesc[4];
    nvmtl_g1_exec_status st = nvmtl_g1_exec_build_attr_ring_vdesc(
        input->attr_ring_va, input->attr_ring_bytes, max_vs_params, attr_vdesc);
    if (st != NVMTL_G1_EXEC_OK) {
        res->status = st;
        return st;
    }

    const nvmtl_g1_surface_desc *rt = &input->pass->color[0].surface;
    const uint32_t rt_w = (input->pass->render_target_width > 0u) ? input->pass->render_target_width : rt->width;
    const uint32_t rt_h = (input->pass->render_target_height > 0u) ? input->pass->render_target_height : rt->height;

    const size_t saved_ndw = ib->ndw;
    uint32_t draws_emitted = 0u;
    uint32_t raw_barriers = 0u;
    uint32_t ps_flushes = 0u;
    uint32_t set0_written = 0u;

    /* 4. Emit GFX11 IP_GFX Preamble + Pre-pass ACQUIRE_MEM + Mandatory SPI Attribute Ring + SPI_TMPRING_SIZE. */
    if ((st = g1_emit_preamble(ib)) != NVMTL_G1_EXEC_OK) goto fail;
    if ((st = g1_emit_pre_pass_acquire_mem(ib)) != NVMTL_G1_EXEC_OK) goto fail;
    if ((st = g1_emit_attr_ring(ib, input->attr_ring_va, input->attr_ring_bytes)) != NVMTL_G1_EXEC_OK) goto fail;
    res->emitted_attr_ring = 1;
    if ((st = g1_emit_gfx_scratch(ib, input->scratch_va, tmpring_size)) != NVMTL_G1_EXEC_OK) goto fail;
    res->tmpring_size_val = tmpring_size;
    res->emitted_scratch_ring = (tmpring_size != 0u) ? 1 : 0;

    /* 5. Emit Screen Scissor, Default Viewport, and Color Target 0 (CB_COLOR0_*). */
    const uint32_t initial_col_fmt = res->verdict.requires_clear_draw
                                         ? input->shaders->solid_ps.spi_shader_col_format
                                         : g1_select_ps(input->shaders, &input->pass->draws[0])->spi_shader_col_format;
    if ((st = g1_emit_screen_scissor(ib, rt_w, rt_h)) != NVMTL_G1_EXEC_OK) goto fail;
    if ((st = g1_emit_viewport(ib, rt_w, rt_h, NULL)) != NVMTL_G1_EXEC_OK) goto fail;
    if ((st = g1_emit_cb0(ib, rt, initial_col_fmt)) != NVMTL_G1_EXEC_OK) goto fail;

    const nvmtl_g1_exec_vs_shader *bound_vs = NULL;
    const nvmtl_g1_exec_ps_shader *bound_ps = NULL;

    /* 6. Optional LOAD_CLEAR fullscreen quad draw (opaque, full-RT scissor). */
    if (res->verdict.requires_clear_draw) {
        const nvmtl_g1_exec_vs_shader *clear_vs = &input->shaders->quad_vs;
        const nvmtl_g1_exec_ps_shader *clear_ps = &input->shaders->solid_ps;
        if ((st = g1_emit_blend(ib, NVMTL_G1_BLEND_OPAQUE, NULL)) != NVMTL_G1_EXEC_OK) goto fail;
        if ((st = g1_emit_scissor(ib, NULL, rt_w, rt_h)) != NVMTL_G1_EXEC_OK) goto fail;
        if ((st = g1_emit_vs_pipeline(ib, clear_vs)) != NVMTL_G1_EXEC_OK) goto fail;
        bound_vs = clear_vs;
        if ((st = g1_emit_ps_pipeline(ib, clear_ps)) != NVMTL_G1_EXEC_OK) goto fail;
        bound_ps = clear_ps;

        nvmtl_g1_exec_draw_aux clear_aux;
        memset(&clear_aux, 0, sizeof clear_aux);
        clear_aux.dst_rect[2] = (float)rt_w;
        clear_aux.dst_rect[3] = (float)rt_h;
        clear_aux.uv_rect[2] = 1.0f;
        clear_aux.uv_rect[3] = 1.0f;
        clear_aux.vs_ubo_va = input->clear_vs_ubo_va;
        clear_aux.ps_ubo_va = input->clear_ps_ubo_va;
        memcpy(clear_aux.color_rgba, input->pass->color[0].clear_color, sizeof clear_aux.color_rgba);

        if ((st = g1_emit_vs_user_data(ib, clear_vs, &clear_aux, rt_w, rt_h, attr_vdesc)) != NVMTL_G1_EXEC_OK)
            goto fail;

        uint32_t clear_ps_ud[4] = { 0u, 0u, 0u, 0u };
        uint32_t clear_ud_cnt = 0u;
        if (clear_ps->user_sgpr_count == 4u) {
            /* G0 inline-SGPR solid PS: s0..s3 = float4 RGBA. */
            clear_ps_ud[0] = g1_f32_to_u32(clear_aux.color_rgba[0]);
            clear_ps_ud[1] = g1_f32_to_u32(clear_aux.color_rgba[1]);
            clear_ps_ud[2] = g1_f32_to_u32(clear_aux.color_rgba[2]);
            clear_ps_ud[3] = g1_f32_to_u32(clear_aux.color_rgba[3]);
            clear_ud_cnt = 4u;
        } else if (clear_ps->user_sgpr_count >= 2u) {
            /* Stage 3 Phase 9 UBO-backed solid PS: s[0:1] = clear_ps_ubo_va BDA. */
            clear_ps_ud[0] = (uint32_t)(clear_aux.ps_ubo_va & 0xFFFFFFFFull);
            clear_ps_ud[1] = (uint32_t)(clear_aux.ps_ubo_va >> 32);
            clear_ud_cnt = (clear_ps->user_sgpr_count <= 4u) ? clear_ps->user_sgpr_count : 4u;
        }
        if (clear_ud_cnt > 0u) {
            if ((st = g1_emit_sh_reg_seq(ib, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0,
                                         clear_ps_ud, clear_ud_cnt)) != NVMTL_G1_EXEC_OK)
                goto fail;
        }
        if ((st = g1_emit_draw_auto(ib, NVMTL_G1_PRIM_TRIANGLE, 6u, 1u)) != NVMTL_G1_EXEC_OK) goto fail;
        draws_emitted++;
        res->emitted_clear_quad = 1;
    }

    /* 7. Multi-layer compositor draw loop with planned inter-draw hazard barriers. */
    uint32_t vertex_start = 0u; /* GE_INDX_OFFSET is initialized in the preamble. */
    for (uint32_t i = 0u; i < input->pass->draw_count; i++) {
        const nvmtl_g1_draw_desc *d = &input->pass->draws[i];
        const nvmtl_g1_exec_draw_aux *aux = input->draw_aux ? &input->draw_aux[i] : NULL;

        /* Emit any inter-draw barriers scheduled before draw i by nvmtl_g1_plan_barriers(). */
        for (uint32_t b = 0u; b < res->barriers.count; b++) {
            const nvmtl_g1_barrier_op *op = &res->barriers.ops[b];
            if (op->before_draw_index != (int32_t)i) continue;
            if (op->kind == NVMTL_G1_BARRIER_INTER_DRAW_CB_GL2_RAW) {
                if ((st = g1_emit_inter_draw_raw_barrier(ib)) != NVMTL_G1_EXEC_OK) goto fail;
                raw_barriers++;
            } else if (op->kind == NVMTL_G1_BARRIER_INTER_DRAW_PS_FLUSH) {
                if ((st = g1_emit_inter_draw_ps_flush(ib)) != NVMTL_G1_EXEC_OK) goto fail;
                ps_flushes++;
            }
        }

        /* Per-draw viewport (if explicitly specified). */
        if (d->has_viewport) {
            if ((st = g1_emit_viewport(ib, rt_w, rt_h, &d->viewport)) != NVMTL_G1_EXEC_OK) goto fail;
        }

        /* Per-draw scissor (explicit scissor or full RT bounds). */
        if ((st = g1_emit_scissor(ib, d->has_scissor ? &d->scissor : NULL, rt_w, rt_h)) != NVMTL_G1_EXEC_OK)
            goto fail;

        /* Per-draw CB_BLEND0_CONTROL + SX_MRT0_BLEND_OPT (+ CB_BLEND_RED..ALPHA if const alpha). */
        if ((st = g1_emit_blend(ib, d->pipeline.blend, d->blend_color)) != NVMTL_G1_EXEC_OK) goto fail;

        /* VS & PS pipeline bindings (re-emitted on change). */
        const nvmtl_g1_exec_vs_shader *vs = g1_select_vs(input->shaders, d);
        const nvmtl_g1_exec_ps_shader *ps = g1_select_ps(input->shaders, d);
        if (vs != bound_vs) {
            if ((st = g1_emit_vs_pipeline(ib, vs)) != NVMTL_G1_EXEC_OK) goto fail;
            bound_vs = vs;
        }
        if (ps != bound_ps) {
            if ((st = g1_emit_ps_pipeline(ib, ps)) != NVMTL_G1_EXEC_OK) goto fail;
            bound_ps = ps;
        }

        /* Per-draw VS & PS user-data SGPRs (uniform rect, attr_ring V#, P2 T#/S# or Set-0 BDA). */
        if ((st = g1_emit_vs_user_data(ib, vs, aux, rt_w, rt_h, attr_vdesc)) != NVMTL_G1_EXEC_OK)
            goto fail;

        uint8_t *set0_ptr = NULL;
        size_t set0_rem = 0u;
        if (input->set0_cpu_buf && set0_written < input->set0_cpu_cap) {
            set0_ptr = (uint8_t *)input->set0_cpu_buf + set0_written;
            set0_rem = input->set0_cpu_cap - set0_written;
        }
        uint32_t draw_set0 = 0u;
        if ((st = g1_emit_ps_user_data_for_draw(ib, d, ps, aux, set0_ptr, set0_rem, &draw_set0)) != NVMTL_G1_EXEC_OK)
            goto fail;
        set0_written += draw_set0;

        if (d->vertex_start != vertex_start) {
            if ((st = g1_emit_ucfg_reg(ib, NVMTL_R_030928_GE_INDX_OFFSET, d->vertex_start)) != NVMTL_G1_EXEC_OK)
                goto fail;
            vertex_start = d->vertex_start;
        }
        if ((st = g1_emit_draw_auto(ib, d->prim_type, d->vertex_or_index_count, d->instance_count)) != NVMTL_G1_EXEC_OK)
            goto fail;
        draws_emitted++;
    }

    /* 8. Post-pass VGT_FLUSH + CB/GL2 RELEASE_MEM (+ optional 64-bit fence write) + PWS ACQUIRE_MEM. */
    if ((st = g1_emit_post_pass_flush_and_fence(ib, input->fence_va, input->fence_seq)) != NVMTL_G1_EXEC_OK)
        goto fail;

    /* 9. Built-in fail-closed self-validation before returning OK. */
    const size_t emitted_dw = ib->ndw - saved_ndw;
    nvmtl_g1_exec_validate_info vinfo;
    st = nvmtl_g1_exec_validate_ib(ib->buf + saved_ndw, emitted_dw,
                                   1 /* require_attr_ring */,
                                   input->fence_va != 0ull ? 1 : 0,
                                   &vinfo);
    if (st != NVMTL_G1_EXEC_OK) goto fail;

    res->status = NVMTL_G1_EXEC_OK;
    res->ib_dwords_written = (uint32_t)emitted_dw;
    res->draws_emitted = draws_emitted;
    res->raw_barriers_emitted = raw_barriers;
    res->ps_flushes_emitted = ps_flushes;
    res->set0_bytes_written = set0_written;
    res->emitted_fence_write = (input->fence_va != 0ull) ? 1 : 0;
    return NVMTL_G1_EXEC_OK;

fail:
    ib->ndw = saved_ndw;
    res->status = st;
    res->ib_dwords_written = 0u;
    res->draws_emitted = 0u;
    res->tmpring_size_val = 0u;
    res->emitted_attr_ring = 0;
    res->emitted_scratch_ring = 0;
    res->emitted_clear_quad = 0;
    res->emitted_fence_write = 0;
    return st;
}

/* ---- Built-In Fail-Closed GFX11 G1a/G1b IB Validator ------------------------------------------------------------- */

static nvmtl_g1_exec_status g1_fail_val(nvmtl_g1_exec_validate_info *info, uint32_t dw, const char *reason)
{
    info->first_bad_dw = dw;
    info->error_reason = reason;
    return NVMTL_G1_EXEC_ERR_VALIDATE;
}

nvmtl_g1_exec_status nvmtl_g1_exec_validate_ib(const uint32_t *ib,
                                               size_t ndw,
                                               int require_attr_ring,
                                               int require_fence,
                                               nvmtl_g1_exec_validate_info *info_out)
{
    nvmtl_g1_exec_validate_info local;
    memset(&local, 0, sizeof local);
    nvmtl_g1_exec_validate_info *info = info_out ? info_out : &local;
    memset(info, 0, sizeof *info);

    if (!ib || ndw == 0u)
        return g1_fail_val(info, 0u, "empty or null IB");

    /* Pass 1: base GFX11 IP_GFX CP packet framing & invariant verification (reuses G0 validator). */
    nvmtl_gfx11_render_status base_st = nvmtl_pm4_gfx11_render_validate_ib(ib, ndw, &info->base);
    if (base_st != NVMTL_GFX11_RENDER_OK) {
        return g1_fail_val(info, info->base.first_bad_dw,
                           info->base.error_reason ? info->base.error_reason : "base GFX11 IB validation failed");
    }

    /* Pass 2: G1a/G1b invariants — pre-draw VRS 1x1 reset, 1x sample-locs, SPI_TMPRING_SIZE/scratch consistency,
     * pre-pass ACQUIRE_MEM, SPI_ATTRIBUTE_RING_BASE/SIZE (0x31118/0x3111C), valid 256B-aligned VS/PS shader VAs,
     * Wave32 flags, inter-draw barriers, VGT_FLUSH, and optional fence. */
    uint32_t es_lo = 0u, es_hi = 0u;
    uint32_t ps_lo = 0u, ps_hi = 0u;
    uint32_t gs_rsrc2 = 0u, ps_rsrc2 = 0u;
    uint32_t scratch_lo = 0u, scratch_hi = 0u;
    int saw_es_lo = 0, saw_es_hi = 0, saw_ps_lo = 0, saw_ps_hi = 0;
    int saw_scratch_lo = 0, saw_scratch_hi = 0;
    uint32_t sample_loc_mask = 0u;
    int saw_draw_yet = 0;
    int saw_vgt_flush_after_last_draw = 0;
    int saw_rel_after_last_draw = 0;
    int saw_acq_after_last_draw = 0;
    int saw_fence_after_last_draw = 0;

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
                if (r == NVMTL_R_028B54_VGT_SHADER_STAGES_EN) {
                    if ((v & NVMTL_S_028B54_GS_W32_EN(1u)) == 0u)
                        return g1_fail_val(info, (uint32_t)pos, "VGT_SHADER_STAGES_EN missing GS_W32_EN (Wave32 interlock)");
                    info->saw_vs_wave32 = 1;
                } else if (r == NVMTL_R_0286CC_SPI_PS_INPUT_ENA) {
                    if (!g1_spi_ps_input_valid(v))
                        return g1_fail_val(info, (uint32_t)pos,
                                           "SPI_PS_INPUT_ENA violates GFX11 invariant (requires PERSP_x/LINEAR_x/STIPPLE; POS_W requires PERSP_x)");
                    info->last_ps_input_ena = v;
                } else if (r == NVMTL_R_0286D0_SPI_PS_INPUT_ADDR) {
                    if (!g1_spi_ps_input_valid(v))
                        return g1_fail_val(info, (uint32_t)pos,
                                           "SPI_PS_INPUT_ADDR violates GFX11 invariant (requires PERSP_x/LINEAR_x/STIPPLE; POS_W requires PERSP_x)");
                    info->last_ps_input_addr = v;
                } else if (r == NVMTL_R_0286D8_SPI_PS_IN_CONTROL) {
                    if ((v & NVMTL_S_0286D8_PS_W32_EN(1u)) == 0u)
                        return g1_fail_val(info, (uint32_t)pos, "SPI_PS_IN_CONTROL missing PS_W32_EN (Wave32 interlock)");
                    info->saw_ps_wave32 = 1;
                } else if (r == NVMTL_R_0283D0_PA_SC_VRS_OVERRIDE_CNTL) {
                    if (!saw_draw_yet) {
                        if (v != 0u)
                            return g1_fail_val(info, (uint32_t)pos,
                                               "PA_SC_VRS_OVERRIDE_CNTL non-zero (must reset RADV 2x2 VRS override to 1x1 PASSTHRU)");
                        info->saw_vrs_override_1x1 = 1;
                    }
                } else if (r == NVMTL_R_02882C_PA_SU_PRIM_FILTER_CNTL) {
                    if (!saw_draw_yet && v == 0xC0000000u)
                        info->saw_prim_filter_1x = 1;
                } else if (r == NVMTL_R_028BF8_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0 && !saw_draw_yet && v == 0u) {
                    sample_loc_mask |= 1u << 0;
                } else if (r == NVMTL_R_028C08_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y0_0 && !saw_draw_yet && v == 0u) {
                    sample_loc_mask |= 1u << 1;
                } else if (r == NVMTL_R_028C18_PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y1_0 && !saw_draw_yet && v == 0u) {
                    sample_loc_mask |= 1u << 2;
                } else if (r == NVMTL_R_028C28_PA_SC_AA_SAMPLE_LOCS_PIXEL_X1Y1_0 && !saw_draw_yet && v == 0u) {
                    sample_loc_mask |= 1u << 3;
                } else if (r == NVMTL_G1_R_0286E8_SPI_TMPRING_SIZE) {
                    if (saw_draw_yet)
                        return g1_fail_val(info, (uint32_t)pos, "SPI_TMPRING_SIZE (0x286E8) written after draw");
                    info->tmpring_size_val = v;
                    info->saw_tmpring_size = 1;
                } else if (r == NVMTL_G1_R_0286EC_SPI_GFX_SCRATCH_BASE_LO) {
                    if (saw_draw_yet)
                        return g1_fail_val(info, (uint32_t)pos, "SPI_GFX_SCRATCH_BASE_LO (0x286EC) written after draw");
                    scratch_lo = v;
                    saw_scratch_lo = 1;
                } else if (r == NVMTL_G1_R_0286F0_SPI_GFX_SCRATCH_BASE_HI) {
                    if (saw_draw_yet)
                        return g1_fail_val(info, (uint32_t)pos, "SPI_GFX_SCRATCH_BASE_HI (0x286F0) written after draw");
                    scratch_hi = v;
                    saw_scratch_hi = 1;
                } else if (r >= NVMTL_G1_R_028644_SPI_PS_INPUT_CNTL_0 &&
                           r < NVMTL_G1_R_028644_SPI_PS_INPUT_CNTL_0 + NVMTL_G1_MAX_PS_INPUT_CNTL * 4u) {
                    info->ps_input_cntl_writes++;
                } else if (r == NVMTL_R_028240_PA_SC_GENERIC_SCISSOR_TL ||
                           r == NVMTL_R_028244_PA_SC_GENERIC_SCISSOR_BR) {
                    info->scissor_writes++;
                } else if (r == NVMTL_R_028780_CB_BLEND0_CONTROL) {
                    info->blend_writes++;
                }
            }
            if (sample_loc_mask == 0xFu) info->saw_sample_locs_1x = 1;
            break;
        }

        case NVMTL_GFX11_PKT3_SET_SH_REG: {
            const uint32_t reg_idx = ib[pos + 1u] & 0xFFFFu;
            const uint32_t nvals = payload_dw - 1u;
            const uint32_t base_reg = NVMTL_GFX11_SH_REG_BASE + (reg_idx << 2);
            for (uint32_t i = 0u; i < nvals; i++) {
                const uint32_t r = base_reg + i * 4u;
                const uint32_t v = ib[pos + 2u + i];
                if (r == NVMTL_R_00B320_SPI_SHADER_PGM_LO_ES) { es_lo = v; saw_es_lo = 1; }
                else if (r == NVMTL_R_00B324_SPI_SHADER_PGM_HI_ES) { es_hi = v; saw_es_hi = 1; }
                else if (r == NVMTL_R_00B020_SPI_SHADER_PGM_LO_PS) { ps_lo = v; saw_ps_lo = 1; }
                else if (r == NVMTL_R_00B024_SPI_SHADER_PGM_HI_PS) { ps_hi = v; saw_ps_hi = 1; }
                else if (r == NVMTL_R_00B22C_SPI_SHADER_PGM_RSRC2_GS) { gs_rsrc2 = v; }
                else if (r == NVMTL_R_00B02C_SPI_SHADER_PGM_RSRC2_PS) { ps_rsrc2 = v; }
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
                if (r == NVMTL_G1_R_031118_SPI_ATTRIBUTE_RING_BASE) {
                    if (saw_draw_yet)
                        return g1_fail_val(info, (uint32_t)pos, "SPI_ATTRIBUTE_RING_BASE (0x31118) written after draw");
                    if (v == 0u)
                        return g1_fail_val(info, (uint32_t)pos, "SPI_ATTRIBUTE_RING_BASE (0x31118) is zero");
                    if ((v >> 16) != NVMTL_G1_ATTR_RING_BASE_HI16_EXPECTED)
                        return g1_fail_val(info, (uint32_t)pos, "SPI_ATTRIBUTE_RING_BASE (0x31118) missing VA[47:32] high-window bits (0x8000)");
                    info->attr_ring_base_val = v;
                    info->saw_attr_ring_base = 1;
                } else if (r == NVMTL_G1_R_03111C_SPI_ATTRIBUTE_RING_SIZE) {
                    if (saw_draw_yet)
                        return g1_fail_val(info, (uint32_t)pos, "SPI_ATTRIBUTE_RING_SIZE (0x3111C) written after draw");
                    if (v == 0u || (v & NVMTL_G1_S_03111C_L1_POLICY(3u)) == 0u)
                        return g1_fail_val(info, (uint32_t)pos, "SPI_ATTRIBUTE_RING_SIZE (0x3111C) invalid or zero");
                    info->attr_ring_size_val = v;
                    info->saw_attr_ring_size = 1;
                } else if (r == NVMTL_R_03098C_GE_VRS_RATE) {
                    if (!saw_draw_yet) {
                        if (v != 0u)
                            return g1_fail_val(info, (uint32_t)pos,
                                               "GE_VRS_RATE non-zero (must program 1x1 per-draw VRS rate)");
                        info->saw_ge_vrs_rate_1x1 = 1;
                    }
                }
            }
            break;
        }

        case NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO: {
            if (!saw_es_lo || !saw_es_hi || !saw_ps_lo || !saw_ps_hi)
                return g1_fail_val(info, (uint32_t)pos, "draw emitted with incomplete VS/PS PGM_LO/HI");
            const uint64_t vs_va = ((uint64_t)es_lo << 8) | ((uint64_t)(es_hi & 0xFFu) << 40);
            const uint64_t ps_va = ((uint64_t)ps_lo << 8) | ((uint64_t)(ps_hi & 0xFFu) << 40);
            if (vs_va == 0ull || ps_va == 0ull)
                return g1_fail_val(info, (uint32_t)pos, "draw emitted with zero VS or PS shader VA");
            info->last_vs_isa_va = vs_va;
            info->last_ps_isa_va = ps_va;

            if (require_attr_ring && (!info->saw_attr_ring_base || !info->saw_attr_ring_size))
                return g1_fail_val(info, (uint32_t)pos, "draw emitted before SPI_ATTRIBUTE_RING_BASE/SIZE (0x31118/0x3111C)");

            if (!info->saw_tmpring_size)
                return g1_fail_val(info, (uint32_t)pos, "draw emitted before SPI_TMPRING_SIZE (0x286E8)");

            const int draw_needs_scratch =
                ((gs_rsrc2 & NVMTL_G1_RSRC2_SCRATCH_EN) != 0u) ||
                ((ps_rsrc2 & NVMTL_G1_RSRC2_SCRATCH_EN) != 0u);
            if (draw_needs_scratch) {
                info->saw_any_scratch_en = 1;
                const uint32_t tw = NVMTL_G1_G_0286E8_WAVES(info->tmpring_size_val);
                const uint32_t ts = NVMTL_G1_G_0286E8_WAVESIZE(info->tmpring_size_val);
                const uint64_t s_va = ((uint64_t)scratch_lo << 8) | ((uint64_t)(scratch_hi & 0xFFu) << 40);
                if (tw == 0u || ts == 0u || !saw_scratch_lo || !saw_scratch_hi || s_va == 0ull)
                    return g1_fail_val(info, (uint32_t)pos,
                                       "draw with RSRC2.SCRATCH_EN=1 missing valid SPI_TMPRING_SIZE or SPI_GFX_SCRATCH_BASE_LO/HI");
            }

            if (saw_draw_yet && saw_rel_after_last_draw && saw_acq_after_last_draw) {
                /* A full CB/GL2 release+acquire occurred between two draws -> inter-draw RAW hazard barrier. */
                info->inter_draw_raw_count++;
            }
            saw_draw_yet = 1;
            saw_vgt_flush_after_last_draw = 0;
            saw_rel_after_last_draw = 0;
            saw_acq_after_last_draw = 0;
            saw_fence_after_last_draw = 0;
            break;
        }

        case NVMTL_GFX11_PKT3_EVENT_WRITE: {
            const uint32_t ev = ib[pos + 1u] & 0x3Fu;
            if (saw_draw_yet && ev == NVMTL_G1_V_028A90_VGT_FLUSH) {
                info->vgt_flush_count++;
                info->saw_vgt_flush = 1;
                saw_vgt_flush_after_last_draw = 1;
            } else if (saw_draw_yet && ev == NVMTL_GFX11_V_028A90_PS_PARTIAL_FLUSH) {
                info->inter_draw_ps_flush_count++;
            }
            break;
        }

        case NVMTL_GFX11_PKT3_RELEASE_MEM: {
            const uint32_t w1 = ib[pos + 1u];
            const uint32_t w2 = ib[pos + 2u];
            const uint32_t ev_type = w1 & 0x3Fu;
            const int pws_en = ((w1 & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) != 0u);
            const uint32_t data_sel = (w2 >> 29) & 0x7u;
            if (pws_en && (data_sel != 0u || w2 != 0u))
                return g1_fail_val(info, (uint32_t)pos,
                                   "RELEASE_MEM must never combine PWS_ENABLE=1 with non-zero DST/INT/DATA_SEL");
            if (saw_draw_yet &&
                ev_type == NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_DATA_TS &&
                (w1 & NVMTL_GFX11_S_491_GL2_WB(1u)) != 0u &&
                (w1 & NVMTL_GFX11_S_491_GL2_INV(1u)) != 0u) {
                saw_rel_after_last_draw = 1;
            }
            if (saw_draw_yet && !pws_en && data_sel == NVMTL_G1_V_492_DATA_64BIT &&
                (ev_type == NVMTL_G1_V_028A90_BOTTOM_OF_PIPE_TS ||
                 ev_type == NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_DATA_TS)) {
                const uint64_t fva = (uint64_t)ib[pos + 3u] | ((uint64_t)ib[pos + 4u] << 32);
                if (!g1_is_valid_va(fva, NVMTL_G1_EXEC_FENCE_ALIGN))
                    return g1_fail_val(info, (uint32_t)pos, "RELEASE_MEM fence VA invalid or unaligned");
                info->fence_release_count++;
                info->last_fence_va = fva;
                info->saw_fence_write = 1;
                saw_fence_after_last_draw = 1;
            }
            break;
        }

        case NVMTL_GFX11_PKT3_ACQUIRE_MEM: {
            const uint32_t w1 = ib[pos + 1u];
            const uint32_t w6 = ib[pos + 6u];
            const uint32_t w7 = ib[pos + 7u];
            if (!saw_draw_yet) {
                const uint32_t req = NVMTL_GFX11_S_587_GLV_INV(1u) |
                                     NVMTL_GFX11_S_587_GL1_INV(1u) |
                                     NVMTL_GFX11_S_587_GL2_INV(1u);
                if ((w7 & req) == req) {
                    info->pre_pass_acquire_count++;
                    info->saw_pre_pass_acquire = 1;
                }
            } else {
                const int is_pws = ((w1 & NVMTL_GFX11_S_581B_PWS_ENA2(1u)) != 0u) &&
                                   ((w6 & NVMTL_GFX11_S_586B_PWS_ENA(1u)) != 0u);
                if (is_pws) saw_acq_after_last_draw = 1;
            }
            break;
        }

        default:
            break;
        }

        pos += 1u + (size_t)payload_dw;
    }

    if (saw_scratch_lo && saw_scratch_hi) {
        info->saw_scratch_base = 1;
        info->scratch_base_va = ((uint64_t)scratch_lo << 8) | ((uint64_t)(scratch_hi & 0xFFu) << 40);
    }
    info->saw_post_pass_flush = (saw_vgt_flush_after_last_draw && saw_rel_after_last_draw && saw_acq_after_last_draw);

    if (!info->saw_vrs_override_1x1 || !info->saw_ge_vrs_rate_1x1)
        return g1_fail_val(info, (uint32_t)ndw,
                           "missing pre-draw GFX11 VRS 1x1 reset (PA_SC_VRS_OVERRIDE_CNTL / GE_VRS_RATE)");
    if (!info->saw_tmpring_size)
        return g1_fail_val(info, (uint32_t)ndw, "missing pre-draw SPI_TMPRING_SIZE (0x286E8)");
    if (!info->saw_any_scratch_en && (info->tmpring_size_val != 0u || info->scratch_base_va != 0ull))
        return g1_fail_val(info, (uint32_t)ndw, "non-zero SPI_TMPRING_SIZE/SCRATCH_BASE when no draw sets SCRATCH_EN");
    if (!info->saw_pre_pass_acquire)
        return g1_fail_val(info, (uint32_t)ndw, "missing pre-pass ACQUIRE_MEM (texture/L1/L2 invalidate)");
    if (require_attr_ring && (!info->saw_attr_ring_base || !info->saw_attr_ring_size))
        return g1_fail_val(info, (uint32_t)ndw, "missing GFX11 SPI_ATTRIBUTE_RING_BASE/SIZE (0x31118/0x3111C)");
    if (!info->saw_vs_wave32 || !info->saw_ps_wave32)
        return g1_fail_val(info, (uint32_t)ndw, "Wave32 interlock not satisfied for VS/PS");
    if (!info->saw_post_pass_flush)
        return g1_fail_val(info, (uint32_t)ndw, "missing post-pass VGT_FLUSH + CB/GL2 RELEASE_MEM + ACQUIRE_MEM");
    if (require_fence && !saw_fence_after_last_draw)
        return g1_fail_val(info, (uint32_t)ndw, "missing post-pass 64-bit fence write in RELEASE_MEM");

    return NVMTL_G1_EXEC_OK;
}

/* ---- Shadow Dry-Run Profiler ------------------------------------------------------------------------------------- */

void nvmtl_g1_shadow_profile_init(nvmtl_g1_shadow_profile_t *prof)
{
    if (!prof) return;
    memset(prof, 0, sizeof *prof);
}

void nvmtl_g1_shadow_profile_begin_frame(nvmtl_g1_shadow_profile_t *prof)
{
    if (!prof) return;
    prof->cur_frame_passes = 0u;
    prof->cur_frame_eligible_passes = 0u;
    prof->cur_frame_draws = 0u;
    prof->cur_frame_eligible_draws = 0u;
    prof->cur_frame_est_ib_dwords = 0u;
    prof->cur_frame_est_set0_bytes = 0u;
    prof->in_frame = 1;
}

void nvmtl_g1_shadow_profile_record_pass(nvmtl_g1_shadow_profile_t *prof,
                                         const nvmtl_g1_gate_config *gate,
                                         const nvmtl_g1_render_pass_desc *pass,
                                         nvmtl_g1_pass_verdict *verdict_out)
{
    if (!prof) return;

    nvmtl_g1_pass_verdict v;
    nvmtl_g1_classify_pass(gate, pass, &v);
    if (verdict_out) *verdict_out = v;

    nvmtl_g1_barrier_plan bplan;
    const nvmtl_g1_barrier_plan *bplan_ptr = NULL;
    uint32_t pass_ib_dw = 0u;
    uint32_t pass_set0_bytes = 0u;

    if (v.eligible && pass) {
        if (nvmtl_g1_plan_barriers(pass, &v, &bplan) == 0) {
            bplan_ptr = &bplan;
        }
        nvmtl_g1_batch_plan batch;
        if (nvmtl_g1_plan_batch(pass, &v, &batch) == 0) {
            /* Add ~22 dwords for mandatory SPI_ATTRIBUTE_RING setup + 18 dwords per RAW barrier. */
            pass_ib_dw = batch.estimated_ib_dwords + 22u + (bplan_ptr ? (bplan.inter_draw_raw_hazards * 18u) : 0u);
            pass_set0_bytes = batch.estimated_set0_bytes;
        }
    }

    nvmtl_g1_telemetry_record(&prof->totals, &v, bplan_ptr);

    prof->est_ib_dwords_total += pass_ib_dw;
    prof->est_set0_bytes_total += pass_set0_bytes;
    if (pass_ib_dw > prof->max_pass_ib_dwords)
        prof->max_pass_ib_dwords = pass_ib_dw;

    if (prof->in_frame) {
        prof->cur_frame_passes++;
        if (v.eligible) prof->cur_frame_eligible_passes++;
        prof->cur_frame_draws += v.total_draws;
        prof->cur_frame_eligible_draws += v.eligible_draws;
        prof->cur_frame_est_ib_dwords += pass_ib_dw;
        prof->cur_frame_est_set0_bytes += pass_set0_bytes;
    }
}

void nvmtl_g1_shadow_profile_end_frame(nvmtl_g1_shadow_profile_t *prof)
{
    if (!prof || !prof->in_frame) return;
    prof->frames_total++;
    if (prof->cur_frame_passes > 0u) {
        if (prof->cur_frame_eligible_passes == prof->cur_frame_passes) {
            prof->frames_fully_eligible++;
        } else if (prof->cur_frame_eligible_passes > 0u) {
            prof->frames_partially_eligible++;
        } else {
            prof->frames_all_fallback++;
        }
    } else {
        prof->frames_all_fallback++;
    }

    if (prof->cur_frame_est_ib_dwords > prof->max_frame_ib_dwords)
        prof->max_frame_ib_dwords = prof->cur_frame_est_ib_dwords;
    prof->in_frame = 0;
}

uint32_t nvmtl_g1_shadow_profile_top_reasons(const nvmtl_g1_shadow_profile_t *prof,
                                             nvmtl_g1_shadow_reason_rank *out,
                                             uint32_t max_out)
{
    if (!prof || !out || max_out == 0u) return 0u;

    nvmtl_g1_shadow_reason_rank all[NVMTL_G1_FB_REASON_COUNT];
    uint32_t n = 0u;
    for (uint32_t b = 0u; b < (uint32_t)NVMTL_G1_FB_REASON_COUNT; b++) {
        if (prof->totals.fallback_reason_hist[b] > 0u) {
            all[n].bit = (nvmtl_g1_fallback_bit)b;
            all[n].count = prof->totals.fallback_reason_hist[b];
            n++;
        }
    }

    /* Stable insertion sort descending by count (ties broken by ascending bit index). */
    for (uint32_t i = 1u; i < n; i++) {
        nvmtl_g1_shadow_reason_rank key = all[i];
        uint32_t j = i;
        while (j > 0u && all[j - 1u].count < key.count) {
            all[j] = all[j - 1u];
            j--;
        }
        all[j] = key;
    }

    if (n > max_out) n = max_out;
    for (uint32_t i = 0u; i < n; i++)
        out[i] = all[i];
    return n;
}

size_t nvmtl_g1_shadow_profile_format_summary(const nvmtl_g1_shadow_profile_t *prof,
                                              char *buf,
                                              size_t buf_len)
{
    if (!prof || !buf || buf_len == 0u) return 0u;

    const uint64_t elig_passes = prof->totals.passes_native_ok + prof->totals.passes_shadow_eligible;
    const double pass_pct = (prof->totals.passes_total > 0u)
                                ? (100.0 * (double)elig_passes / (double)prof->totals.passes_total)
                                : 0.0;
    const double draw_pct = (prof->totals.draws_total > 0u)
                                ? (100.0 * (double)prof->totals.draws_eligible / (double)prof->totals.draws_total)
                                : 0.0;

    int w = snprintf(buf, buf_len,
                     "G1 Shadow Profile: frames=%llu (full=%llu partial=%llu fallback=%llu) "
                     "passes=%llu/%llu (%.1f%%, g1a=%llu g1b=%llu) "
                     "draws=%llu/%llu (%.1f%%) est_ib_dw=%llu (max_frame=%llu max_pass=%llu)",
                     (unsigned long long)prof->frames_total,
                     (unsigned long long)prof->frames_fully_eligible,
                     (unsigned long long)prof->frames_partially_eligible,
                     (unsigned long long)prof->frames_all_fallback,
                     (unsigned long long)elig_passes,
                     (unsigned long long)prof->totals.passes_total,
                     pass_pct,
                     (unsigned long long)prof->totals.passes_tier_g1a,
                     (unsigned long long)prof->totals.passes_tier_g1b,
                     (unsigned long long)prof->totals.draws_eligible,
                     (unsigned long long)prof->totals.draws_total,
                     draw_pct,
                     (unsigned long long)prof->est_ib_dwords_total,
                     (unsigned long long)prof->max_frame_ib_dwords,
                     (unsigned long long)prof->max_pass_ib_dwords);

    if (w < 0) {
        buf[0] = '\0';
        return 0u;
    }
    size_t pos = ((size_t)w < buf_len) ? (size_t)w : (buf_len - 1u);

    nvmtl_g1_shadow_reason_rank top[4];
    const uint32_t ntop = nvmtl_g1_shadow_profile_top_reasons(prof, top, 4u);
    if (ntop > 0u && pos + 1u < buf_len) {
        int a = snprintf(buf + pos, buf_len - pos, " top_fallback=[");
        if (a > 0) pos += ((size_t)a < buf_len - pos) ? (size_t)a : (buf_len - 1u - pos);
        for (uint32_t i = 0u; i < ntop && pos + 1u < buf_len; i++) {
            a = snprintf(buf + pos, buf_len - pos, "%s%s:%llu",
                         (i > 0u) ? "," : "",
                         nvmtl_g1_fallback_bit_name(top[i].bit),
                         (unsigned long long)top[i].count);
            if (a > 0) pos += ((size_t)a < buf_len - pos) ? (size_t)a : (buf_len - 1u - pos);
        }
        if (pos + 1u < buf_len) {
            buf[pos++] = ']';
            buf[pos] = '\0';
        }
    }

    return pos;
}
