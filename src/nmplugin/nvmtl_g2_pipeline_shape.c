/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_g2_pipeline_shape.c - Item 304 stage 3A: checked pure-C builder for the
 * backend-neutral G2 pipeline shape. No runtime/AIR/build/CI/gate dependencies.
 */
#include "nvmtl_g2_pipeline_shape.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static int shape_fail(nvmtl_g2_pipeline_shape *out, char *err, size_t err_len,
                      uint32_t bit, uint32_t reason, const char *fmt, ...)
{
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    buf[sizeof buf - 1u] = '\0';

    if (out) {
        out->reject_mask |= bit;
        out->reason = reason;
        out->eligible = 0u;
        memcpy(out->error, buf, sizeof out->error);
        out->error[sizeof out->error - 1u] = '\0';
    }
    if (err && err_len > 0u) {
        size_t n = strlen(buf);
        if (n >= err_len) n = err_len - 1u;
        memcpy(err, buf, n);
        err[n] = '\0';
    }
    return -1;
}

static const char *shape_reason_name(uint32_t reason)
{
    switch (reason) {
    case NVMTL_G2_SHAPE_REASON_OK:                  return "ok";
    case NVMTL_G2_SHAPE_REASON_NULL_ARG:            return "null argument";
    case NVMTL_G2_SHAPE_REASON_MALFORMED:           return "malformed descriptor";
    case NVMTL_G2_SHAPE_REASON_MSAA_UNSUPPORTED:    return "MSAA unsupported";
    case NVMTL_G2_SHAPE_REASON_MRT_COUNT:           return "unsupported MRT count";
    case NVMTL_G2_SHAPE_REASON_COLOR_FORMAT:        return "unsupported color format";
    case NVMTL_G2_SHAPE_REASON_WRITE_MASK:          return "invalid color write mask";
    case NVMTL_G2_SHAPE_REASON_BLEND:               return "unsupported blend state";
    case NVMTL_G2_SHAPE_REASON_RASTER:              return "invalid raster state";
    case NVMTL_G2_SHAPE_REASON_DEPTH_FORMAT:        return "unsupported depth format";
    case NVMTL_G2_SHAPE_REASON_DEPTH_GEOMETRY:      return "unsupported depth layout";
    case NVMTL_G2_SHAPE_REASON_DEPTH_STATE:         return "invalid depth/stencil state";
    case NVMTL_G2_SHAPE_REASON_UNSUPPORTED_STAGE:   return "unsupported pipeline stage";
    case NVMTL_G2_SHAPE_REASON_PIPELINE_FEATURE:    return "unsupported pipeline feature";
    case NVMTL_G2_SHAPE_REASON_VERTEX_DESC:         return "invalid vertex descriptor";
    case NVMTL_G2_SHAPE_REASON_SHADER_META:         return "invalid shader metadata";
    case NVMTL_G2_SHAPE_REASON_BUFFER_BINDING:      return "invalid buffer binding map";
    case NVMTL_G2_SHAPE_REASON_TEXTURE_DESC:        return "invalid texture metadata";
    case NVMTL_G2_SHAPE_REASON_BACKEND_OPS:         return "invalid backend ops";
    default:                                        return "unknown";
    }
}

const char *nvmtl_g2_shape_reason_name(uint32_t reason)
{
    return shape_reason_name(reason);
}

static int shape_map_color_format(uint32_t mtl_fmt, uint32_t *out_fmt, uint32_t *out_bpp)
{
    uint32_t fmt = NVMTL_G2_SHAPE_COLOR_FMT_NONE;
    uint32_t bpp = 0u;
    switch (mtl_fmt) {
    case NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_R8_UNORM:
        fmt = NVMTL_G2_SHAPE_COLOR_FMT_R8_UNORM; bpp = 1u; break;
    case NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_RG8_UNORM:
        fmt = NVMTL_G2_SHAPE_COLOR_FMT_RG8_UNORM; bpp = 2u; break;
    case NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_RGBA8_UNORM:
        fmt = NVMTL_G2_SHAPE_COLOR_FMT_RGBA8_UNORM; bpp = 4u; break;
    case NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_RGBA8_UNORM_SRGB:
        fmt = NVMTL_G2_SHAPE_COLOR_FMT_RGBA8_SRGB; bpp = 4u; break;
    case NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_BGRA8_UNORM:
        fmt = NVMTL_G2_SHAPE_COLOR_FMT_BGRA8_UNORM; bpp = 4u; break;
    case NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB:
        fmt = NVMTL_G2_SHAPE_COLOR_FMT_BGRA8_SRGB; bpp = 4u; break;
    case NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_RGBA16_FLOAT:
        fmt = NVMTL_G2_SHAPE_COLOR_FMT_RGBA16_FLOAT; bpp = 8u; break;
    case NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_RGBA32_FLOAT:
        fmt = NVMTL_G2_SHAPE_COLOR_FMT_RGBA32_FLOAT; bpp = 16u; break;
    default:
        return -1;
    }
    if (out_fmt) *out_fmt = fmt;
    if (out_bpp) *out_bpp = bpp;
    return 0;
}

typedef struct {
    uint32_t mtl;
    uint32_t vbo;
    uint32_t elem_bytes;
} shape_vfmt_entry;

/* Parity table for g2_rt_map_vfmt() + nvmtl_g2_vbo_format_info() elem_bytes. */
static const shape_vfmt_entry k_vfmt_table[] = {
    { NVMTL_G2_SHAPE_MTL_VFMT_UCHAR2,              NVMTL_G2_SHAPE_VBO_FMT_R8G8_UINT,              2u },
    { NVMTL_G2_SHAPE_MTL_VFMT_UCHAR3,              NVMTL_G2_SHAPE_VBO_FMT_R8G8B8_UINT,            3u },
    { NVMTL_G2_SHAPE_MTL_VFMT_UCHAR4,              NVMTL_G2_SHAPE_VBO_FMT_R8G8B8A8_UINT,          4u },
    { NVMTL_G2_SHAPE_MTL_VFMT_UCHAR2_NORMALIZED,   NVMTL_G2_SHAPE_VBO_FMT_R8G8_UNORM,             2u },
    { NVMTL_G2_SHAPE_MTL_VFMT_UCHAR3_NORMALIZED,   NVMTL_G2_SHAPE_VBO_FMT_R8G8B8_UNORM,           3u },
    { NVMTL_G2_SHAPE_MTL_VFMT_UCHAR4_NORMALIZED,   NVMTL_G2_SHAPE_VBO_FMT_R8G8B8A8_UNORM,         4u },
    { NVMTL_G2_SHAPE_MTL_VFMT_USHORT2,             NVMTL_G2_SHAPE_VBO_FMT_R16G16_UINT,            4u },
    { NVMTL_G2_SHAPE_MTL_VFMT_USHORT3,             NVMTL_G2_SHAPE_VBO_FMT_R16G16B16_UINT,         6u },
    { NVMTL_G2_SHAPE_MTL_VFMT_USHORT4,             NVMTL_G2_SHAPE_VBO_FMT_R16G16B16A16_UINT,      8u },
    { NVMTL_G2_SHAPE_MTL_VFMT_SHORT2,              NVMTL_G2_SHAPE_VBO_FMT_R16G16_SINT,            4u },
    { NVMTL_G2_SHAPE_MTL_VFMT_SHORT3,              NVMTL_G2_SHAPE_VBO_FMT_R16G16B16_SINT,         6u },
    { NVMTL_G2_SHAPE_MTL_VFMT_SHORT4,              NVMTL_G2_SHAPE_VBO_FMT_R16G16B16A16_SINT,      8u },
    { NVMTL_G2_SHAPE_MTL_VFMT_USHORT2_NORMALIZED,  NVMTL_G2_SHAPE_VBO_FMT_R16G16_UNORM,           4u },
    { NVMTL_G2_SHAPE_MTL_VFMT_USHORT3_NORMALIZED,  NVMTL_G2_SHAPE_VBO_FMT_R16G16B16_UNORM,        6u },
    { NVMTL_G2_SHAPE_MTL_VFMT_USHORT4_NORMALIZED,  NVMTL_G2_SHAPE_VBO_FMT_R16G16B16A16_UNORM,     8u },
    { NVMTL_G2_SHAPE_MTL_VFMT_SHORT2_NORMALIZED,   NVMTL_G2_SHAPE_VBO_FMT_R16G16_SNORM,           4u },
    { NVMTL_G2_SHAPE_MTL_VFMT_SHORT3_NORMALIZED,   NVMTL_G2_SHAPE_VBO_FMT_R16G16B16_SNORM,        6u },
    { NVMTL_G2_SHAPE_MTL_VFMT_SHORT4_NORMALIZED,   NVMTL_G2_SHAPE_VBO_FMT_R16G16B16A16_SNORM,     8u },
    { NVMTL_G2_SHAPE_MTL_VFMT_HALF2,               NVMTL_G2_SHAPE_VBO_FMT_R16G16_FLOAT,           4u },
    { NVMTL_G2_SHAPE_MTL_VFMT_HALF3,               NVMTL_G2_SHAPE_VBO_FMT_R16G16B16_FLOAT,        6u },
    { NVMTL_G2_SHAPE_MTL_VFMT_HALF4,               NVMTL_G2_SHAPE_VBO_FMT_R16G16B16A16_FLOAT,     8u },
    { NVMTL_G2_SHAPE_MTL_VFMT_FLOAT,               NVMTL_G2_SHAPE_VBO_FMT_R32_FLOAT,              4u },
    { NVMTL_G2_SHAPE_MTL_VFMT_FLOAT2,              NVMTL_G2_SHAPE_VBO_FMT_R32G32_FLOAT,           8u },
    { NVMTL_G2_SHAPE_MTL_VFMT_FLOAT3,              NVMTL_G2_SHAPE_VBO_FMT_R32G32B32_FLOAT,       12u },
    { NVMTL_G2_SHAPE_MTL_VFMT_FLOAT4,              NVMTL_G2_SHAPE_VBO_FMT_R32G32B32A32_FLOAT,    16u },
    { NVMTL_G2_SHAPE_MTL_VFMT_INT,                 NVMTL_G2_SHAPE_VBO_FMT_R32_SINT,               4u },
    { NVMTL_G2_SHAPE_MTL_VFMT_INT2,                NVMTL_G2_SHAPE_VBO_FMT_R32G32_SINT,            8u },
    { NVMTL_G2_SHAPE_MTL_VFMT_INT3,                NVMTL_G2_SHAPE_VBO_FMT_R32G32B32_SINT,        12u },
    { NVMTL_G2_SHAPE_MTL_VFMT_INT4,                NVMTL_G2_SHAPE_VBO_FMT_R32G32B32A32_SINT,     16u },
    { NVMTL_G2_SHAPE_MTL_VFMT_UINT,                NVMTL_G2_SHAPE_VBO_FMT_R32_UINT,               4u },
    { NVMTL_G2_SHAPE_MTL_VFMT_UINT2,               NVMTL_G2_SHAPE_VBO_FMT_R32G32_UINT,            8u },
    { NVMTL_G2_SHAPE_MTL_VFMT_UINT3,               NVMTL_G2_SHAPE_VBO_FMT_R32G32B32_UINT,        12u },
    { NVMTL_G2_SHAPE_MTL_VFMT_UINT4,               NVMTL_G2_SHAPE_VBO_FMT_R32G32B32A32_UINT,     16u },
};

static int shape_map_vfmt(uint32_t mtl_fmt, uint32_t *out_vbo, uint32_t *out_elem)
{
    const size_t n = sizeof k_vfmt_table / sizeof k_vfmt_table[0];
    for (size_t i = 0u; i < n; i++) {
        if (k_vfmt_table[i].mtl == mtl_fmt) {
            if (out_vbo) *out_vbo = k_vfmt_table[i].vbo;
            if (out_elem) *out_elem = k_vfmt_table[i].elem_bytes;
            return 0;
        }
    }
    return -1;
}

static int shape_blend_factor_ok(uint32_t f)
{
    return (f <= NVMTL_G2_SHAPE_MTL_BLEND_ONE_MINUS_BLEND_ALPHA) ? 1 : 0; /* dual-source 15..18 refused */
}

static int shape_blend_op_ok(uint32_t op)
{
    return (op <= NVMTL_G2_SHAPE_MTL_BLEND_OP_MAX) ? 1 : 0;
}

static uint32_t shape_blend_mode_from_state(const nvmtl_g2_pipeline_shape_color *c)
{
    if (!c->blend_enabled) return NVMTL_G2_SHAPE_BLEND_OPAQUE;
    const int add = (c->rgb_op == NVMTL_G2_SHAPE_MTL_BLEND_OP_ADD) &&
                    (c->alpha_op == NVMTL_G2_SHAPE_MTL_BLEND_OP_ADD);
    if (add &&
        c->src_rgb == NVMTL_G2_SHAPE_MTL_BLEND_ONE &&
        c->dst_rgb == NVMTL_G2_SHAPE_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA &&
        c->src_alpha == NVMTL_G2_SHAPE_MTL_BLEND_ONE &&
        c->dst_alpha == NVMTL_G2_SHAPE_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA)
        return NVMTL_G2_SHAPE_BLEND_PREMUL_SRCOVER;
    if (add &&
        c->src_rgb == NVMTL_G2_SHAPE_MTL_BLEND_SOURCE_ALPHA &&
        c->dst_rgb == NVMTL_G2_SHAPE_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA &&
        c->src_alpha == NVMTL_G2_SHAPE_MTL_BLEND_ONE &&
        c->dst_alpha == NVMTL_G2_SHAPE_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA)
        return NVMTL_G2_SHAPE_BLEND_SRC_ALPHA_OVER;
    if (add &&
        c->src_rgb == NVMTL_G2_SHAPE_MTL_BLEND_ONE &&
        c->dst_rgb == NVMTL_G2_SHAPE_MTL_BLEND_ONE &&
        c->src_alpha == NVMTL_G2_SHAPE_MTL_BLEND_ONE &&
        c->dst_alpha == NVMTL_G2_SHAPE_MTL_BLEND_ONE)
        return NVMTL_G2_SHAPE_BLEND_ADDITIVE;
    return NVMTL_G2_SHAPE_BLEND_OPAQUE;
}

static int shape_map_stencil_op(uint32_t raw, uint32_t *out)
{
    switch (raw) {
    case NVMTL_G2_SHAPE_MTL_STENCIL_KEEP:       *out = NVMTL_G2_SHAPE_STENCIL_KEEP; return 0;
    case NVMTL_G2_SHAPE_MTL_STENCIL_ZERO:       *out = NVMTL_G2_SHAPE_STENCIL_ZERO; return 0;
    case NVMTL_G2_SHAPE_MTL_STENCIL_REPLACE:    *out = NVMTL_G2_SHAPE_STENCIL_REPLACE; return 0;
    case NVMTL_G2_SHAPE_MTL_STENCIL_INCR_CLAMP: *out = NVMTL_G2_SHAPE_STENCIL_INCR_CLAMP; return 0;
    case NVMTL_G2_SHAPE_MTL_STENCIL_DECR_CLAMP: *out = NVMTL_G2_SHAPE_STENCIL_DECR_CLAMP; return 0;
    case NVMTL_G2_SHAPE_MTL_STENCIL_INVERT:     *out = NVMTL_G2_SHAPE_STENCIL_INVERT; return 0;
    case NVMTL_G2_SHAPE_MTL_STENCIL_INCR_WRAP:  *out = NVMTL_G2_SHAPE_STENCIL_INCR_WRAP; return 0;
    case NVMTL_G2_SHAPE_MTL_STENCIL_DECR_WRAP:  *out = NVMTL_G2_SHAPE_STENCIL_DECR_WRAP; return 0;
    default: return -1;
    }
}

static int shape_spi_ps_input_valid(uint32_t v)
{
    if ((v & NVMTL_G2_SHAPE_SPI_PS_INPUT_LOW_MASK) == 0u) return 0;
    if ((v & NVMTL_G2_SHAPE_SPI_PS_POS_W_FLOAT_ENA) != 0u &&
        (v & NVMTL_G2_SHAPE_SPI_PS_PERSP_ANY_MASK) == 0u)
        return 0;
    return 1;
}

static int shape_spi_baryc_valid(uint32_t cntl, uint32_t spi_ps_input_ena)
{
    if ((cntl & ~NVMTL_G2_SHAPE_SPI_BARYC_VALID_MASK) != 0u) return 0;
    if (cntl == NVMTL_G2_SHAPE_SPI_BARYC_SAMPLE) return 1;
    if (cntl == NVMTL_G2_SHAPE_SPI_BARYC_CENTER)
        return (spi_ps_input_ena & NVMTL_G2_SHAPE_SPI_BARYC_POS_FLOAT_MASK) != 0u;
    return 0;
}

static int shape_build_stage(const nvmtl_g2_air_stage_meta *in, uint32_t want_stage,
                             nvmtl_g2_pipeline_shape *out, nvmtl_g2_pipeline_shape_shader *dst,
                             char *err, size_t err_len)
{
    if (in->stage != want_stage)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                          NVMTL_G2_SHAPE_REASON_SHADER_META,
                          "AIR stage %u does not match %s stage %u", in->stage,
                          want_stage == NVMTL_G2_SHAPE_STAGE_VERTEX ? "vertex" : "fragment",
                          want_stage);
    if (in->wave_size != 32u)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                          NVMTL_G2_SHAPE_REASON_SHADER_META,
                          "shader must be Wave32 (wave_size=%u)", in->wave_size);
    if (in->n_buffers > NVMTL_G2_SHAPE_MAX_BUFFERS)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                          NVMTL_G2_SHAPE_REASON_SHADER_META,
                          "declared buffer bindings (%u) exceed %u", in->n_buffers,
                          NVMTL_G2_SHAPE_MAX_BUFFERS);
    if (in->n_scalars != 0u || in->arg_abi != NVMTL_G2_SHAPE_ARG_ABI_DIRECT)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                          NVMTL_G2_SHAPE_REASON_SHADER_META,
                          "G2 requires direct argument layout with zero scalars (abi=%u scalars=%u)",
                          in->arg_abi, in->n_scalars);
    if (in->user_sgprs > NVMTL_G2_SHAPE_MAX_USER_SGPRS || in->user_sgprs == 1u)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                          NVMTL_G2_SHAPE_REASON_SHADER_META,
                          "unsupported user SGPR count %u", in->user_sgprs);
    if (in->num_inputs > NVMTL_G2_SHAPE_MAX_PARAM_EXPORTS ||
        in->num_outputs > NVMTL_G2_SHAPE_MAX_PARAM_EXPORTS)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                          NVMTL_G2_SHAPE_REASON_SHADER_META,
                          "shader I/O count out of bounds (inputs=%u outputs=%u)",
                          in->num_inputs, in->num_outputs);
    if (in->has_base_instance_slot > 1u)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                          NVMTL_G2_SHAPE_REASON_MALFORMED,
                          "has_base_instance_slot must be 0 or 1");
    if (in->has_discard > 1u)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                          NVMTL_G2_SHAPE_REASON_SHADER_META,
                          "has_discard must be 0 or 1");
    if (in->has_buffer_bindings > 1u)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                          NVMTL_G2_SHAPE_REASON_MALFORMED,
                          "has_buffer_bindings must be 0 or 1");

    /* Scratch metadata consistency (mirrors G1/G2 validate: SCRATCH_EN iff bytes != 0, 256B aligned). */
    {
        const int scratch_en = ((in->rsrc2 & NVMTL_G2_SHAPE_RSRC2_SCRATCH_EN) != 0u) ? 1 : 0;
        if (scratch_en) {
            if (in->scratch_bytes_per_wave == 0u ||
                (in->scratch_bytes_per_wave & (NVMTL_G2_SHAPE_SCRATCH_GRANULARITY - 1u)) != 0u)
                return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                                  NVMTL_G2_SHAPE_REASON_SHADER_META,
                                  "scratch_bytes_per_wave=%u invalid for RSRC2.SCRATCH_EN=1",
                                  in->scratch_bytes_per_wave);
        } else if (in->scratch_bytes_per_wave != 0u) {
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                              NVMTL_G2_SHAPE_REASON_SHADER_META,
                              "scratch_bytes_per_wave=%u requires RSRC2.SCRATCH_EN=1",
                              in->scratch_bytes_per_wave);
        }
    }

    /* Resolve and validate the sparse Metal buffer binding map. */
    uint32_t resolved_binding[NVMTL_G2_SHAPE_MAX_BUFFERS];
    memset(resolved_binding, 0, sizeof resolved_binding);
    if (in->has_buffer_bindings) {
        const uint32_t valid_mask = (in->n_buffers >= 32u) ? 0xFFFFFFFFu
                                                            : ((1u << in->n_buffers) - 1u);
        if ((in->buffer_unused_mask & ~valid_mask) != 0u)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_BUFFER_BINDING,
                              NVMTL_G2_SHAPE_REASON_BUFFER_BINDING,
                              "buffer_unused_mask=0x%08x exceeds declared buffer slots (%u)",
                              in->buffer_unused_mask, in->n_buffers);
        uint32_t seen = 0u;
        for (uint32_t b = 0u; b < in->n_buffers; b++) {
            const uint32_t mi = in->buffer_binding[b];
            if (mi >= NVMTL_G2_SHAPE_MAX_VERTEX_LAYOUTS) {
                return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_BUFFER_BINDING,
                                  NVMTL_G2_SHAPE_REASON_BUFFER_BINDING,
                                  "buffer slot %u maps to out-of-range Metal index %u", b, mi);
            }
            if ((seen & (1u << mi)) != 0u) {
                return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_BUFFER_BINDING,
                                  NVMTL_G2_SHAPE_REASON_BUFFER_BINDING,
                                  "duplicate Metal buffer index %u in binding map", mi);
            }
            seen |= (1u << mi);
            resolved_binding[b] = mi;
        }
    } else {
        if (in->buffer_unused_mask != 0u)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_BUFFER_BINDING,
                              NVMTL_G2_SHAPE_REASON_BUFFER_BINDING,
                              "buffer_unused_mask requires has_buffer_bindings=1");
        for (uint32_t b = 0u; b < in->n_buffers; b++) resolved_binding[b] = b;
    }

    /* Copy normalized metadata into the output snapshot. */
    dst->stage = in->stage;
    dst->wave_size = in->wave_size;
    dst->rsrc1 = in->rsrc1;
    dst->rsrc2 = in->rsrc2;
    dst->rsrc3 = in->rsrc3;
    dst->rsrc4 = in->rsrc4;
    dst->scratch_bytes_per_wave = in->scratch_bytes_per_wave;
    dst->user_sgprs = in->user_sgprs;
    dst->num_inputs = in->num_inputs;
    dst->num_outputs = in->num_outputs;
    dst->has_discard = in->has_discard;
    dst->has_textures = in->has_textures;
    dst->n_textures = in->n_textures;
    dst->n_samplers = in->n_samplers;
    dst->spi_vs_out_config = in->spi_vs_out_config;
    dst->spi_shader_pos_format = in->spi_shader_pos_format;
    dst->pa_cl_vs_out_cntl = in->pa_cl_vs_out_cntl;
    dst->vs_param_exports = in->vs_param_exports;
    dst->vs_has_attr_ring = in->vs_has_attr_ring;
    dst->attr_ring_sgpr_offset = in->attr_ring_sgpr_offset;
    dst->desc_table_sgpr_offset = in->desc_table_sgpr_offset;
    dst->spi_ps_input_ena = in->spi_ps_input_ena;
    dst->spi_ps_input_addr = in->spi_ps_input_addr;
    dst->spi_ps_in_control = in->spi_ps_in_control;
    dst->num_interp = (in->stage == NVMTL_G2_SHAPE_STAGE_FRAGMENT)
                          ? (in->spi_ps_in_control & NVMTL_G2_SHAPE_SPI_PS_NUM_INTERP_MASK)
                          : 0u;
    dst->spi_shader_col_format = in->spi_shader_col_format;
    dst->cb_shader_mask = in->cb_shader_mask;
    dst->spi_baryc_cntl = in->spi_baryc_cntl;
    dst->db_shader_control = in->db_shader_control;
    dst->spi_ps_input_cntl_count = in->spi_ps_input_cntl_count;
    for (uint32_t i = 0u; i < NVMTL_G2_SHAPE_MAX_PS_INPUT_CNTL; i++)
        dst->spi_ps_input_cntl[i] = in->spi_ps_input_cntl[i];
    dst->has_base_instance_slot = in->has_base_instance_slot;
    dst->n_buffers = in->n_buffers;
    for (uint32_t b = 0u; b < NVMTL_G2_SHAPE_MAX_BUFFERS; b++)
        dst->buffer_binding[b] = resolved_binding[b];
    dst->buffer_unused_mask = in->buffer_unused_mask;

    if (want_stage == NVMTL_G2_SHAPE_STAGE_VERTEX) {
        if (in->has_textures || in->n_textures != 0u || in->n_samplers != 0u)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_TEXTURE_DESC,
                              NVMTL_G2_SHAPE_REASON_TEXTURE_DESC,
                              "G2 forbids VS texture/sampler bindings");
        if (in->vs_param_exports > NVMTL_G2_SHAPE_MAX_PARAM_EXPORTS)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                              NVMTL_G2_SHAPE_REASON_SHADER_META,
                              "VS param exports %u exceeds %u", in->vs_param_exports,
                              NVMTL_G2_SHAPE_MAX_PARAM_EXPORTS);
        if (in->vs_has_attr_ring > 1u)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                              NVMTL_G2_SHAPE_REASON_MALFORMED,
                              "vs_has_attr_ring must be 0 or 1");
        if (in->vs_param_exports > 0u) {
            if (!in->vs_has_attr_ring)
                return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                                  NVMTL_G2_SHAPE_REASON_SHADER_META,
                                  "VS exports varyings without GFX11 attribute ring");
            if (in->attr_ring_sgpr_offset != 2u * in->n_buffers)
                return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                                  NVMTL_G2_SHAPE_REASON_SHADER_META,
                                  "VS attr_ring_sgpr_offset=%u must equal 2*n_buffers=%u",
                                  in->attr_ring_sgpr_offset, 2u * in->n_buffers);
            if (in->n_buffers == 0u && in->num_inputs == 0u)
                return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                                  NVMTL_G2_SHAPE_REASON_SHADER_META,
                                  "VS attr-ring export requires buffer BDAs or stage_in inputs");
        } else if (in->vs_has_attr_ring || in->attr_ring_sgpr_offset != NVMTL_G2_SHAPE_GFX_SGPR_NONE) {
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                              NVMTL_G2_SHAPE_REASON_SHADER_META,
                              "VS declares attribute ring without varying exports");
        }
        if (in->vs_has_attr_ring && in->user_sgprs < 4u)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                              NVMTL_G2_SHAPE_REASON_SHADER_META,
                              "VS attr-ring V# requires >= 4 user SGPRs");

        const uint32_t eff_pos = in->spi_shader_pos_format
                                     ? in->spi_shader_pos_format
                                     : NVMTL_G2_SHAPE_SPI_POS_DEFAULT;
        if ((eff_pos & NVMTL_G2_SHAPE_SPI_POS0_MASK) == 0u)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                              NVMTL_G2_SHAPE_REASON_SHADER_META,
                              "SPI_SHADER_POS_FORMAT=0x%08x requires non-zero POS0 export", eff_pos);
        if ((in->pa_cl_vs_out_cntl & NVMTL_G2_SHAPE_PA_CL_VS_OUT_USE_VTX_POINT_SIZE) != 0u &&
            (eff_pos & NVMTL_G2_SHAPE_SPI_POS1_MASK) == 0u)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                              NVMTL_G2_SHAPE_REASON_SHADER_META,
                              "PA_CL_VS_OUT_CNTL.USE_VTX_POINT_SIZE requires SPI_SHADER_POS_FORMAT POS1 export");
        dst->spi_shader_pos_format = eff_pos;

        const uint32_t want_user = 2u * in->n_buffers +
                                   ((in->vs_param_exports > 0u) ? 4u : 0u) +
                                   ((in->num_inputs > 0u) ? 2u : 0u) +
                                   ((in->has_base_instance_slot != 0u) ? 2u : 0u);
        if (in->user_sgprs != want_user)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                              NVMTL_G2_SHAPE_REASON_SHADER_META,
                              "VS direct-layout user_sgprs=%u does not match expected %u",
                              in->user_sgprs, want_user);
        dst->num_interp = 0u;
        return 0;
    }

    /* Fragment stage metadata invariants (mirror g2_rt_validate_compiled_air +
     * nvmtl_g2_runtime_validate_shader_invariants + g2_rt_validate_shader_meta). */
    if (!shape_spi_ps_input_valid(in->spi_ps_input_ena) ||
        !shape_spi_ps_input_valid(in->spi_ps_input_addr))
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                          NVMTL_G2_SHAPE_REASON_SHADER_META,
                          "PS SPI_PS_INPUT_ENA/ADDR invalid (ena=0x%08x addr=0x%08x)",
                          in->spi_ps_input_ena, in->spi_ps_input_addr);
    if (!shape_spi_baryc_valid(in->spi_baryc_cntl, in->spi_ps_input_ena))
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                          NVMTL_G2_SHAPE_REASON_SHADER_META,
                          "PS SPI_BARYC_CNTL=0x%08x SPI_PS_INPUT_ENA=0x%08x invalid",
                          in->spi_baryc_cntl, in->spi_ps_input_ena);
    if ((in->spi_ps_in_control & NVMTL_G2_SHAPE_SPI_PS_W32_EN) == 0u)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                          NVMTL_G2_SHAPE_REASON_SHADER_META,
                          "PS SPI_PS_IN_CONTROL missing PS_W32_EN");
    if ((in->spi_shader_col_format & 0xFu) == 0u || (in->cb_shader_mask & 0xFu) == 0u)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                          NVMTL_G2_SHAPE_REASON_SHADER_META,
                          "PS SPI_SHADER_COL_FORMAT/CB_SHADER_MASK low nibble must be non-zero");
    if (in->spi_ps_input_cntl_count > NVMTL_G2_SHAPE_MAX_PS_INPUT_CNTL)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                          NVMTL_G2_SHAPE_REASON_SHADER_META,
                          "PS spi_ps_input_cntl_count=%u exceeds %u",
                          in->spi_ps_input_cntl_count, NVMTL_G2_SHAPE_MAX_PS_INPUT_CNTL);
    if ((in->db_shader_control & NVMTL_G2_SHAPE_DB_SHADER_Z_ORDER_MASK) !=
        NVMTL_G2_SHAPE_DB_SHADER_Z_ORDER_EARLY_LATE)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                          NVMTL_G2_SHAPE_REASON_SHADER_META,
                          "PS DB_SHADER_CONTROL=0x%08x Z_ORDER is not EARLY_Z_THEN_LATE_Z",
                          in->db_shader_control);
    {
        const int kill = ((in->db_shader_control & NVMTL_G2_SHAPE_DB_SHADER_KILL_ENABLE) != 0u) ? 1 : 0;
        if (kill != (in->has_discard != 0u))
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                              NVMTL_G2_SHAPE_REASON_SHADER_META,
                              "PS DB_SHADER_CONTROL KILL_ENABLE disagrees with has_discard");
    }
    if (in->has_textures > 1u)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                          NVMTL_G2_SHAPE_REASON_MALFORMED,
                          "has_textures must be 0 or 1");
    if (in->has_textures) {
        if (in->n_textures < 1u || in->n_textures > NVMTL_G2_SHAPE_MAX_FRAG_TEXTURES ||
            in->n_samplers > NVMTL_G2_SHAPE_MAX_FRAG_SAMPLERS ||
            in->n_textures + in->n_samplers > NVMTL_G2_SHAPE_MAX_FRAG_SLOTS)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_TEXTURE_DESC,
                              NVMTL_G2_SHAPE_REASON_TEXTURE_DESC,
                              "PS texture counts invalid (tex=%u samp=%u)",
                              in->n_textures, in->n_samplers);
        if (in->desc_table_sgpr_offset != 2u * in->n_buffers)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                              NVMTL_G2_SHAPE_REASON_SHADER_META,
                              "PS desc_table_sgpr_offset=%u must equal 2*n_buffers=%u",
                              in->desc_table_sgpr_offset, 2u * in->n_buffers);
    } else {
        if (in->n_textures != 0u || in->n_samplers != 0u)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_TEXTURE_DESC,
                              NVMTL_G2_SHAPE_REASON_TEXTURE_DESC,
                              "PS declares textures/samplers without has_textures");
        if (in->desc_table_sgpr_offset != NVMTL_G2_SHAPE_GFX_SGPR_NONE)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                              NVMTL_G2_SHAPE_REASON_SHADER_META,
                              "PS declares Set-0 descriptor table without textures");
    }
    {
        const uint32_t want_user = 2u * in->n_buffers + (in->has_textures ? 2u : 0u);
        if (in->user_sgprs != want_user)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                              NVMTL_G2_SHAPE_REASON_SHADER_META,
                              "PS direct-layout user_sgprs=%u does not match expected %u",
                              in->user_sgprs, want_user);
    }
    return 0;
}

static int shape_build_depth(const nvmtl_g2_metal_pipeline_desc *metal,
                             nvmtl_g2_pipeline_shape *out, char *err, size_t err_len)
{
    uint32_t depth_fmt = NVMTL_G2_SHAPE_DEPTH_FMT_NONE;
    uint32_t has_stencil = 0u;
    const uint32_t df = metal->depth_pixel_format;
    const uint32_t sf = metal->stencil_pixel_format;
    const uint32_t sep = metal->stencil_separate;

    if (sep > 1u)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                          NVMTL_G2_SHAPE_REASON_MALFORMED, "stencil_separate must be 0 or 1");
    if (df == 0u) {
        if (sf != 0u || sep != 0u)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_DEPTH_FORMAT,
                              NVMTL_G2_SHAPE_REASON_DEPTH_FORMAT,
                              "stencil attachment declared without a depth attachment");
    } else if (df == NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH32_FLOAT) {
        if (sf == 0u && !sep) {
            depth_fmt = NVMTL_G2_SHAPE_DEPTH_FMT_D32F;
            has_stencil = 0u;
        } else if (sf == NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_STENCIL8) {
            if (!sep)
                return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_DEPTH_GEOMETRY,
                                  NVMTL_G2_SHAPE_REASON_DEPTH_FORMAT,
                                  "D32F_S8 requires a separate 64 KiB-aligned stencil plane");
            depth_fmt = NVMTL_G2_SHAPE_DEPTH_FMT_D32F_S8;
            has_stencil = 1u;
        } else if (sf == NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH24_UNORM_STENCIL8 ||
                   sf == NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8) {
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_DEPTH_GEOMETRY,
                              NVMTL_G2_SHAPE_REASON_DEPTH_FORMAT,
                              "combined depth/stencil format must be split into separate planes");
        } else {
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_DEPTH_FORMAT,
                              NVMTL_G2_SHAPE_REASON_DEPTH_FORMAT,
                              "unsupported stencil attachment format %u", sf);
        }
    } else if (df == NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8) {
        if (sep && (sf == 0u || sf == NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_STENCIL8 ||
                    sf == NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8)) {
            depth_fmt = NVMTL_G2_SHAPE_DEPTH_FMT_D32F_S8;
            has_stencil = 1u;
        } else {
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_DEPTH_GEOMETRY,
                              NVMTL_G2_SHAPE_REASON_DEPTH_GEOMETRY,
                              "combined Depth32Float_Stencil8 must be split into separate planes");
        }
    } else if (df == NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH24_UNORM_STENCIL8) {
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_DEPTH_GEOMETRY,
                          NVMTL_G2_SHAPE_REASON_DEPTH_GEOMETRY,
                          "combined Depth24Unorm_Stencil8 is unsupported on GFX11 DB");
    } else if (df == NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH16_UNORM) {
        if (sf == 0u && !sep) {
            depth_fmt = NVMTL_G2_SHAPE_DEPTH_FMT_D16;
            has_stencil = 0u;
        } else {
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_DEPTH_FORMAT,
                              NVMTL_G2_SHAPE_REASON_DEPTH_FORMAT,
                              "Depth16Unorm does not support a stencil attachment");
        }
    } else {
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_DEPTH_FORMAT,
                          NVMTL_G2_SHAPE_REASON_DEPTH_FORMAT,
                          "unsupported depth attachment format %u", df);
    }

    const nvmtl_g2_shape_depth_stencil_in *ds = &metal->depth_stencil;
    if (ds->depth_write_enable > 1u || ds->stencil_active > 1u || ds->backface_stencil_enable > 1u)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                          NVMTL_G2_SHAPE_REASON_MALFORMED,
                          "depth/stencil boolean flags must be 0 or 1");
    if (ds->depth_compare_function > 7u || ds->front_compare > 7u || ds->back_compare > 7u ||
        ds->front_read_mask > 0xFFu || ds->front_write_mask > 0xFFu ||
        ds->back_read_mask > 0xFFu || ds->back_write_mask > 0xFFu)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_DEPTH_STATE,
                          NVMTL_G2_SHAPE_REASON_DEPTH_STATE,
                          "invalid depth/stencil compare or mask");

    nvmtl_g2_pipeline_shape_depth *d = &out->depth;
    memset(d, 0, sizeof *d);
    d->depth_format = depth_fmt;
    d->has_stencil = has_stencil;
    d->depth_compare_op = NVMTL_G2_SHAPE_CMP_ALWAYS;
    d->front.compare_op = NVMTL_G2_SHAPE_CMP_ALWAYS;
    d->front.fail_op = NVMTL_G2_SHAPE_STENCIL_KEEP;
    d->front.depth_fail_op = NVMTL_G2_SHAPE_STENCIL_KEEP;
    d->front.pass_op = NVMTL_G2_SHAPE_STENCIL_KEEP;
    d->front.read_mask = 0xFFu;
    d->front.write_mask = 0xFFu;
    d->back = d->front;

    if (depth_fmt == NVMTL_G2_SHAPE_DEPTH_FMT_NONE) {
        if (ds->depth_write_enable || ds->depth_compare_function != NVMTL_G2_SHAPE_MTL_CMP_ALWAYS ||
            ds->stencil_active)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_DEPTH_STATE,
                              NVMTL_G2_SHAPE_REASON_DEPTH_STATE,
                              "depth/stencil state without depth attachment");
        return 0;
    }
    if (metal->depth_clip_mode != NVMTL_G2_SHAPE_MTL_CLIP_CLIP &&
        metal->depth_clip_mode != NVMTL_G2_SHAPE_MTL_CLIP_CLAMP)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_DEPTH_STATE,
                          NVMTL_G2_SHAPE_REASON_DEPTH_STATE,
                          "invalid depth clip mode %u", metal->depth_clip_mode);

    const int depth_test = (ds->depth_write_enable ||
                            ds->depth_compare_function != NVMTL_G2_SHAPE_MTL_CMP_ALWAYS) ? 1 : 0;
    d->depth_test_enable = (uint32_t)depth_test;
    d->depth_write_enable = (depth_test && ds->depth_write_enable) ? 1u : 0u;
    d->depth_compare_op = ds->depth_compare_function;
    d->depth_clamp_enable = (metal->depth_clip_mode == NVMTL_G2_SHAPE_MTL_CLIP_CLAMP) ? 1u : 0u;

    if (!ds->stencil_active)
        return 0;
    if (depth_fmt != NVMTL_G2_SHAPE_DEPTH_FMT_D32F_S8)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_DEPTH_STATE,
                          NVMTL_G2_SHAPE_REASON_DEPTH_STATE,
                          "stencil test requires separate D32F_S8 attachment");
    if (ds->front_reference > 0xFFu || ds->back_reference > 0xFFu)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_DEPTH_STATE,
                          NVMTL_G2_SHAPE_REASON_DEPTH_STATE,
                          "stencil reference exceeds 8 bits");

    uint32_t ff = 0u, fz = 0u, fp = 0u, bf = 0u, bz = 0u, bp = 0u;
    if (shape_map_stencil_op(ds->front_fail, &ff) != 0 ||
        shape_map_stencil_op(ds->front_depth_fail, &fz) != 0 ||
        shape_map_stencil_op(ds->front_pass, &fp) != 0 ||
        shape_map_stencil_op(ds->back_fail, &bf) != 0 ||
        shape_map_stencil_op(ds->back_depth_fail, &bz) != 0 ||
        shape_map_stencil_op(ds->back_pass, &bp) != 0)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_DEPTH_STATE,
                          NVMTL_G2_SHAPE_REASON_DEPTH_STATE,
                          "invalid stencil operation");

    int bface = ds->backface_stencil_enable ? 1 : 0;
    if (!bface &&
        (ds->back_compare != ds->front_compare || ds->back_fail != ds->front_fail ||
         ds->back_depth_fail != ds->front_depth_fail || ds->back_pass != ds->front_pass ||
         ds->back_read_mask != ds->front_read_mask ||
         ds->back_write_mask != ds->front_write_mask ||
         ds->back_reference != ds->front_reference))
        bface = 1;

    d->stencil_test_enable = 1u;
    d->backface_stencil_enable = (uint32_t)bface;
    d->front.compare_op = ds->front_compare;
    d->front.fail_op = ff;
    d->front.depth_fail_op = fz;
    d->front.pass_op = fp;
    d->front.reference = ds->front_reference;
    d->front.read_mask = ds->front_read_mask;
    d->front.write_mask = ds->front_write_mask;
    if (bface) {
        d->back.compare_op = ds->back_compare;
        d->back.fail_op = bf;
        d->back.depth_fail_op = bz;
        d->back.pass_op = bp;
        d->back.reference = ds->back_reference;
        d->back.read_mask = ds->back_read_mask;
        d->back.write_mask = ds->back_write_mask;
    } else {
        d->back = d->front;
    }
    return 0;
}

static int shape_build_vertex_desc(const nvmtl_g2_metal_pipeline_desc *metal,
                                   const nvmtl_g2_pipeline_shape_shader *vs,
                                   nvmtl_g2_pipeline_shape *out,
                                   char *err, size_t err_len)
{
    if (metal->has_vertex_descriptor > 1u)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                          NVMTL_G2_SHAPE_REASON_MALFORMED,
                          "has_vertex_descriptor must be 0 or 1");
    if (metal->vertex_attr_count > NVMTL_G2_SHAPE_MAX_VERTEX_ATTRS ||
        metal->vertex_layout_count > NVMTL_G2_SHAPE_MAX_VERTEX_LAYOUTS)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                          NVMTL_G2_SHAPE_REASON_VERTEX_DESC,
                          "vertex descriptor attribute/layout count exceeds the G2 bound");

    uint32_t present_count = 0u;
    for (uint32_t l = 0u; l < NVMTL_G2_SHAPE_MAX_VERTEX_LAYOUTS; l++) {
        const uint32_t p = metal->vertex_layouts[l].present;
        if (p > 1u)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                              NVMTL_G2_SHAPE_REASON_MALFORMED,
                              "vertex layout present flag must be 0 or 1");
        if (p) present_count++;
    }
    if (present_count != metal->vertex_layout_count)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                          NVMTL_G2_SHAPE_REASON_VERTEX_DESC,
                          "vertex layout count %u disagrees with %u present layouts",
                          metal->vertex_layout_count, present_count);

    const int vdesc_present = (metal->has_vertex_descriptor != 0u ||
                               metal->vertex_attr_count > 0u) ? 1 : 0;
    if (!vdesc_present) {
        if (present_count != 0u)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                              NVMTL_G2_SHAPE_REASON_VERTEX_DESC,
                              "vertex layouts declared without a vertex descriptor");
        out->has_vertex_descriptor = 0u;
        return 0;
    }
    if (metal->has_vertex_descriptor && metal->vertex_attr_count == 0u)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                          NVMTL_G2_SHAPE_REASON_VERTEX_DESC,
                          "vertex descriptor declared without attributes");
    if (metal->vertex_attr_count == 0u)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                          NVMTL_G2_SHAPE_REASON_VERTEX_DESC,
                          "vertex descriptor requires at least one attribute");
    if (metal->vertex_attr_count > NVMTL_G2_SHAPE_MAX_ACTIVE_ATTRS)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                          NVMTL_G2_SHAPE_REASON_VERTEX_DESC,
                          "vertex attribute count %u exceeds %u", metal->vertex_attr_count,
                          NVMTL_G2_SHAPE_MAX_ACTIVE_ATTRS);

    for (uint32_t l = 0u; l < NVMTL_G2_SHAPE_MAX_VERTEX_LAYOUTS; l++) {
        const nvmtl_g2_shape_vdesc_layout *ly = &metal->vertex_layouts[l];
        if (!ly->present) continue;
        if (ly->step_function != NVMTL_G2_SHAPE_MTL_VSTEP_PER_VERTEX &&
            ly->step_function != NVMTL_G2_SHAPE_MTL_VSTEP_PER_INSTANCE)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                              NVMTL_G2_SHAPE_REASON_VERTEX_DESC,
                              "unsupported vertex step function %u", ly->step_function);
        if (ly->step_rate != 1u)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                              NVMTL_G2_SHAPE_REASON_VERTEX_DESC,
                              "vertex stepRate must be 1");
        if (ly->stride_dynamic > 1u)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                              NVMTL_G2_SHAPE_REASON_VERTEX_DESC,
                              "stride_dynamic must be 0 or 1");
        if (!ly->stride_dynamic &&
            (ly->stride_bytes == 0u || ly->stride_bytes > 0x3FFFu))
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                              NVMTL_G2_SHAPE_REASON_VERTEX_DESC,
                              "vertex layout stride out of bounds");
    }

    uint32_t vd_compact_of[NVMTL_G2_SHAPE_MAX_VERTEX_LAYOUTS];
    for (uint32_t m = 0u; m < NVMTL_G2_SHAPE_MAX_VERTEX_LAYOUTS; m++)
        vd_compact_of[m] = NVMTL_G2_SHAPE_INVALID_SLOT;
    uint32_t compact_n = 0u;

    uint32_t loc_mask = 0u;
    for (uint32_t a = 0u; a < metal->vertex_attr_count; a++) {
        const nvmtl_g2_shape_vdesc_attr *at = &metal->vertex_attrs[a];
        if (at->attribute_index >= 32u || (loc_mask & (1u << at->attribute_index)) != 0u)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                              NVMTL_G2_SHAPE_REASON_VERTEX_DESC,
                              "duplicate/out-of-range vertex attribute location %u",
                              at->attribute_index);
        loc_mask |= (1u << at->attribute_index);
        if (at->buffer_index >= NVMTL_G2_SHAPE_MAX_VERTEX_LAYOUTS ||
            !metal->vertex_layouts[at->buffer_index].present)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                              NVMTL_G2_SHAPE_REASON_VERTEX_DESC,
                              "vertex attribute names an undeclared buffer layout %u",
                              at->buffer_index);
        uint32_t vbo_fmt = 0u, elem = 0u;
        if (shape_map_vfmt(at->format, &vbo_fmt, &elem) != 0)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                              NVMTL_G2_SHAPE_REASON_VERTEX_DESC,
                              "unsupported vertex attribute format %u", at->format);
        const nvmtl_g2_shape_vdesc_layout *ly = &metal->vertex_layouts[at->buffer_index];
        if (!ly->stride_dynamic) {
            if (at->offset_bytes >= ly->stride_bytes ||
                (uint64_t)at->offset_bytes + (uint64_t)elem > (uint64_t)ly->stride_bytes)
                return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                                  NVMTL_G2_SHAPE_REASON_VERTEX_DESC,
                                  "vertex attribute offset/stride out of bounds");
        }
        if (at->offset_bytes > 0x3FFFu)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                              NVMTL_G2_SHAPE_REASON_VERTEX_DESC,
                              "vertex attribute offset out of bounds");

        if (vd_compact_of[at->buffer_index] == NVMTL_G2_SHAPE_INVALID_SLOT) {
            if (compact_n >= NVMTL_G2_SHAPE_MAX_VBO_SLOTS)
                return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                                  NVMTL_G2_SHAPE_REASON_VERTEX_DESC,
                                  "vertex descriptor attributes exceed 8 Metal buffer slots");
            vd_compact_of[at->buffer_index] = compact_n++;
        }
        nvmtl_g2_pipeline_shape_vertex_attr *oa = &out->vertex_attrs[a];
        oa->location = at->attribute_index;
        oa->metal_buffer_index = at->buffer_index;
        oa->slot = vd_compact_of[at->buffer_index];
        oa->offset_bytes = at->offset_bytes;
        oa->vbo_format = vbo_fmt;
        oa->elem_bytes = elem;
        oa->step_function = ly->step_function;
        oa->step_rate = ly->step_rate;
    }
    out->vertex_attr_count = metal->vertex_attr_count;

    /* Union with the VS shader's declared (non-unused) dense buffer binding order. */
    for (uint32_t b = 0u; b < vs->n_buffers; b++) {
        if ((vs->buffer_unused_mask & (1u << b)) != 0u) continue;
        const uint32_t m = vs->buffer_binding[b];
        if (m >= NVMTL_G2_SHAPE_MAX_VERTEX_LAYOUTS)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_BUFFER_BINDING,
                              NVMTL_G2_SHAPE_REASON_BUFFER_BINDING,
                              "VS buffer slot %u Metal index %u out of range", b, m);
        if (vd_compact_of[m] == NVMTL_G2_SHAPE_INVALID_SLOT) {
            if (compact_n >= NVMTL_G2_SHAPE_MAX_VBO_SLOTS)
                return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                                  NVMTL_G2_SHAPE_REASON_VERTEX_DESC,
                                  "vertex descriptor + VS buffer bindings exceed 8 distinct Metal buffer slots");
            vd_compact_of[m] = compact_n++;
        }
    }

    uint32_t out_layouts = 0u;
    for (uint32_t m = 0u; m < NVMTL_G2_SHAPE_MAX_VERTEX_LAYOUTS; m++) {
        out->metal_slot[m] = vd_compact_of[m];
        if (vd_compact_of[m] == NVMTL_G2_SHAPE_INVALID_SLOT ||
            !metal->vertex_layouts[m].present)
            continue;
        if (out_layouts >= NVMTL_G2_SHAPE_MAX_VBO_SLOTS)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                              NVMTL_G2_SHAPE_REASON_VERTEX_DESC,
                              "active vertex layouts exceed 8 compact G2 slots");
        const nvmtl_g2_shape_vdesc_layout *ly = &metal->vertex_layouts[m];
        nvmtl_g2_pipeline_shape_vertex_layout *ol = &out->vertex_layouts[out_layouts++];
        ol->metal_buffer_index = m;
        ol->slot = vd_compact_of[m];
        ol->stride_dynamic = ly->stride_dynamic;
        ol->stride_bytes = ly->stride_dynamic ? 0u : ly->stride_bytes;
        ol->step_function = ly->step_function;
        ol->step_rate = ly->step_rate;
    }
    out->vertex_layout_count = out_layouts;
    out->has_vertex_descriptor = 1u;
    return 0;
}

int nvmtl_g2_pipeline_shape_build(const nvmtl_g2_metal_pipeline_desc *metal,
                                  const nvmtl_g2_air_metadata *air,
                                  nvmtl_g2_pipeline_shape *out,
                                  char *err, size_t err_len)
{
    if (out) {
        memset(out, 0, sizeof *out);
        out->abi_version = NVMTL_G2_PIPELINE_SHAPE_ABI_VERSION;
        out->struct_size = (uint32_t)sizeof *out;
        out->eligible = 0u;
        out->reject_mask = NVMTL_G2_SHAPE_REJECT_NONE;
        out->reason = NVMTL_G2_SHAPE_REASON_OK;
        for (uint32_t m = 0u; m < NVMTL_G2_SHAPE_MAX_VERTEX_LAYOUTS; m++)
            out->metal_slot[m] = NVMTL_G2_SHAPE_INVALID_SLOT;
    }
    if (err && err_len > 0u) err[0] = '\0';
    if (!out) {
        if (err && err_len > 0u) {
            const char *msg = "null pipeline shape output";
            size_t n = strlen(msg);
            if (n >= err_len) n = err_len - 1u;
            memcpy(err, msg, n);
            err[n] = '\0';
        }
        return -1;
    }
    if (!metal || !air)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_NULL_PASS,
                          NVMTL_G2_SHAPE_REASON_NULL_ARG,
                          "null normalized Metal pipeline descriptor or AIR metadata");

    /* Unsupported pipeline features fail closed before any state is shaped. */
    if (metal->has_tessellation)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_UNSUPPORTED_STAGE,
                          NVMTL_G2_SHAPE_REASON_UNSUPPORTED_STAGE,
                          "tessellation stages are unsupported on native G2");
    if (metal->has_fbfetch || metal->has_storage_write || metal->has_depth_bias)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_PIPELINE_FEATURE,
                          NVMTL_G2_SHAPE_REASON_PIPELINE_FEATURE,
                          "unsupported pipeline feature (fbfetch=%u storage=%u depth_bias=%u)",
                          metal->has_fbfetch, metal->has_storage_write, metal->has_depth_bias);

    /* Sample count: existing runtime treats 0 as 1; any non-1 count fails closed (incl. 4x MSAA). */
    const uint32_t sample_count = metal->sample_count ? metal->sample_count : 1u;
    if (sample_count != 1u)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED,
                          NVMTL_G2_SHAPE_REASON_MSAA_UNSUPPORTED,
                          "native linear G2 supports 1x only (sample_count=%u); MSAA fails closed to RADV",
                          sample_count);
    out->sample_count = 1u;

    if (metal->color_attachment_count == 0u ||
        metal->color_attachment_count > NVMTL_G2_SHAPE_MAX_COLOR_TARGETS)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_MRT_COUNT,
                          NVMTL_G2_SHAPE_REASON_MRT_COUNT,
                          "G2 requires 1..4 color attachments (got %u)",
                          metal->color_attachment_count);
    out->color_target_count = metal->color_attachment_count;
    out->active_mrt_mask = (1u << out->color_target_count) - 1u;

    /* Color attachment format / write mask / blend state. */
    for (uint32_t i = 0u; i < out->color_target_count; i++) {
        uint32_t fmt = 0u, bpp = 0u;
        if (shape_map_color_format(metal->color_pixel_format[i], &fmt, &bpp) != 0)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_COLOR_FORMAT,
                              NVMTL_G2_SHAPE_REASON_COLOR_FORMAT,
                              "unsupported color attachment %u pixel format %u",
                              i, metal->color_pixel_format[i]);
        const uint32_t raw_mask = metal->color_write_mask[i];
        if ((raw_mask & ~0xFu) != 0u || raw_mask == 0u)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER,
                              NVMTL_G2_SHAPE_REASON_WRITE_MASK,
                              "color write mask 0x%x invalid for attachment %u", raw_mask, i);
        /* Metal MTLColorWriteMask: A=1, B=2, G=4, R=8 -> G2 R=1,G=2,B=4,A=8. */
        const uint32_t g2_mask = ((raw_mask & 8u) >> 3) | ((raw_mask & 4u) >> 1) |
                                 ((raw_mask & 2u) << 1) | ((raw_mask & 1u) << 3);

        nvmtl_g2_pipeline_shape_color *c = &out->color[i];
        c->format = fmt;
        c->bpp = bpp;
        c->write_mask = g2_mask;
        c->blend_enabled = 0u;
        c->blend_mode = NVMTL_G2_SHAPE_BLEND_OPAQUE;

        const uint32_t ben = metal->color_blending_enabled[i];
        if (ben > 1u)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                              NVMTL_G2_SHAPE_REASON_MALFORMED,
                              "color_blending_enabled[%u] must be 0 or 1", i);
        if (ben) {
            const uint32_t factors[4] = {
                metal->color_src_rgb[i], metal->color_dst_rgb[i],
                metal->color_src_alpha[i], metal->color_dst_alpha[i],
            };
            for (uint32_t k = 0u; k < 4u; k++) {
                if (!shape_blend_factor_ok(factors[k]))
                    return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER,
                                      NVMTL_G2_SHAPE_REASON_BLEND,
                                      "unsupported blend factor %u on attachment %u", factors[k], i);
            }
            if (!shape_blend_op_ok(metal->color_rgb_op[i]) ||
                !shape_blend_op_ok(metal->color_alpha_op[i]))
                return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER,
                                  NVMTL_G2_SHAPE_REASON_BLEND,
                                  "unsupported blend operation on attachment %u", i);
            c->blend_enabled = 1u;
            c->src_rgb = metal->color_src_rgb[i];
            c->dst_rgb = metal->color_dst_rgb[i];
            c->rgb_op = metal->color_rgb_op[i];
            c->src_alpha = metal->color_src_alpha[i];
            c->dst_alpha = metal->color_dst_alpha[i];
            c->alpha_op = metal->color_alpha_op[i];
            c->blend_mode = shape_blend_mode_from_state(c);
        }
    }

    /* Raster state. */
    if (metal->cull_mode > NVMTL_G2_SHAPE_MTL_CULL_BACK)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER,
                          NVMTL_G2_SHAPE_REASON_RASTER,
                          "invalid cull mode %u", metal->cull_mode);
    if (metal->front_face_winding == NVMTL_G2_SHAPE_MTL_WINDING_CW)
        out->front_face = NVMTL_G2_SHAPE_FRONT_FACE_CW;
    else if (metal->front_face_winding == NVMTL_G2_SHAPE_MTL_WINDING_CCW)
        out->front_face = NVMTL_G2_SHAPE_FRONT_FACE_CCW;
    else
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER,
                          NVMTL_G2_SHAPE_REASON_RASTER,
                          "invalid front-facing winding %u", metal->front_face_winding);
    out->cull_mode = metal->cull_mode;
    if (metal->line_fill > 1u)
        return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER,
                          NVMTL_G2_SHAPE_REASON_RASTER,
                          "invalid line_fill %u", metal->line_fill);
    out->line_fill = metal->line_fill;

    if (shape_build_depth(metal, out, err, err_len) != 0) return -1;

    /* VS/PS AIR metadata. */
    if (shape_build_stage(&air->vs, NVMTL_G2_SHAPE_STAGE_VERTEX, out, &out->vs,
                          err, err_len) != 0)
        return -1;
    if (shape_build_stage(&air->ps, NVMTL_G2_SHAPE_STAGE_FRAGMENT, out, &out->ps,
                          err, err_len) != 0)
        return -1;

    /* MRT shader output parity (mirrors g2_rt_validate_shader_meta). */
    if (out->color_target_count == 1u) {
        if ((out->ps.spi_shader_col_format & ~0xFu) != 0u ||
            (out->ps.spi_shader_col_format & 0xFu) == 0u ||
            (out->ps.cb_shader_mask & ~0xFu) != 0u ||
            (out->ps.cb_shader_mask & 0xFu) == 0u)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                              NVMTL_G2_SHAPE_REASON_SHADER_META,
                              "single-RT PS col_format/cb_mask must be a non-zero low nibble only");
    } else {
        uint32_t exp_col = 0u, exp_mask = 0u;
        for (uint32_t i = 0u; i < out->color_target_count; i++) {
            exp_col |= (4u << (i * 4u));
            exp_mask |= (0xFu << (i * 4u));
        }
        if (out->ps.spi_shader_col_format != exp_col || out->ps.cb_shader_mask != exp_mask)
            return shape_fail(out, err, err_len, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                              NVMTL_G2_SHAPE_REASON_SHADER_META,
                              "2..4-RT PS requires per-MRT SPI_SHADER_COL_FORMAT=4 and full CB_SHADER_MASK");
    }

    if (shape_build_vertex_desc(metal, &out->vs, out, err, err_len) != 0) return -1;

    out->needs_attr_ring = (out->vs.vs_param_exports > 0u) ? 1u : 0u;
    const uint32_t vs_scratch = ((out->vs.rsrc2 & NVMTL_G2_SHAPE_RSRC2_SCRATCH_EN) != 0u)
                                    ? out->vs.scratch_bytes_per_wave : 0u;
    const uint32_t ps_scratch = ((out->ps.rsrc2 & NVMTL_G2_SHAPE_RSRC2_SCRATCH_EN) != 0u)
                                    ? out->ps.scratch_bytes_per_wave : 0u;
    out->scratch_bytes_per_wave = (vs_scratch > ps_scratch) ? vs_scratch : ps_scratch;
    out->needs_scratch = (out->scratch_bytes_per_wave > 0u) ? 1u : 0u;

    out->eligible = 1u;
    out->reject_mask = NVMTL_G2_SHAPE_REJECT_NONE;
    out->reason = NVMTL_G2_SHAPE_REASON_OK;
    out->error[0] = '\0';
    if (err && err_len > 0u) err[0] = '\0';
    return 0;
}
