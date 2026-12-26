/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: MIT
 *
 * test_item304_g2_pipeline_shape.c - Item 304 stage 3A CPU-only parity and
 * fail-closed tests for nvmtl_g2_pipeline_shape / nvmtl_g2_backend_ops.
 *
 * No GPU, Metal, IOKit, Vulkan, SPIR-V, LLVM, RADV or translator calls. All
 * backend operations are CPU mocks; the only external headers included for
 * numeric parity are the existing pure-C G2 contracts (no runtime TU linked).
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nvmtl_g2_backend_ops.h"
#include "nvmtl_g2_pipeline_shape.h"
#include "nvmtl_gfx11_spi_baryc.h"
#include "nvmtl_native_render_g2_runtime.h"

/* ---- Compile-time parity with existing G2/AIR contracts ---------------------------------------------------------- */

#define ITEM304_STATIC_ASSERT(c, msg) _Static_assert((c), msg)
#define ITEM304_MTL_PARITY(name) \
    ITEM304_STATIC_ASSERT(NVMTL_G2_SHAPE_MTL_##name == NVMTL_G2_MTL_##name, "MTL parity: " #name)

ITEM304_MTL_PARITY(PIXEL_FORMAT_R8_UNORM);
ITEM304_MTL_PARITY(PIXEL_FORMAT_RG8_UNORM);
ITEM304_MTL_PARITY(PIXEL_FORMAT_RGBA8_UNORM);
ITEM304_MTL_PARITY(PIXEL_FORMAT_RGBA8_UNORM_SRGB);
ITEM304_MTL_PARITY(PIXEL_FORMAT_BGRA8_UNORM);
ITEM304_MTL_PARITY(PIXEL_FORMAT_BGRA8_UNORM_SRGB);
ITEM304_MTL_PARITY(PIXEL_FORMAT_RGBA16_FLOAT);
ITEM304_MTL_PARITY(PIXEL_FORMAT_RGBA32_FLOAT);
ITEM304_MTL_PARITY(PIXEL_FORMAT_DEPTH16_UNORM);
ITEM304_MTL_PARITY(PIXEL_FORMAT_DEPTH32_FLOAT);
ITEM304_MTL_PARITY(PIXEL_FORMAT_STENCIL8);
ITEM304_MTL_PARITY(PIXEL_FORMAT_DEPTH24_UNORM_STENCIL8);
ITEM304_MTL_PARITY(PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8);

ITEM304_MTL_PARITY(VFMT_UCHAR2);
ITEM304_MTL_PARITY(VFMT_UCHAR3);
ITEM304_MTL_PARITY(VFMT_UCHAR4);
ITEM304_MTL_PARITY(VFMT_UCHAR2_NORMALIZED);
ITEM304_MTL_PARITY(VFMT_UCHAR3_NORMALIZED);
ITEM304_MTL_PARITY(VFMT_UCHAR4_NORMALIZED);
ITEM304_MTL_PARITY(VFMT_USHORT2);
ITEM304_MTL_PARITY(VFMT_USHORT3);
ITEM304_MTL_PARITY(VFMT_USHORT4);
ITEM304_MTL_PARITY(VFMT_SHORT2);
ITEM304_MTL_PARITY(VFMT_SHORT3);
ITEM304_MTL_PARITY(VFMT_SHORT4);
ITEM304_MTL_PARITY(VFMT_USHORT2_NORMALIZED);
ITEM304_MTL_PARITY(VFMT_USHORT3_NORMALIZED);
ITEM304_MTL_PARITY(VFMT_USHORT4_NORMALIZED);
ITEM304_MTL_PARITY(VFMT_SHORT2_NORMALIZED);
ITEM304_MTL_PARITY(VFMT_SHORT3_NORMALIZED);
ITEM304_MTL_PARITY(VFMT_SHORT4_NORMALIZED);
ITEM304_MTL_PARITY(VFMT_HALF2);
ITEM304_MTL_PARITY(VFMT_HALF3);
ITEM304_MTL_PARITY(VFMT_HALF4);
ITEM304_MTL_PARITY(VFMT_FLOAT);
ITEM304_MTL_PARITY(VFMT_FLOAT2);
ITEM304_MTL_PARITY(VFMT_FLOAT3);
ITEM304_MTL_PARITY(VFMT_FLOAT4);
ITEM304_MTL_PARITY(VFMT_INT);
ITEM304_MTL_PARITY(VFMT_INT2);
ITEM304_MTL_PARITY(VFMT_INT3);
ITEM304_MTL_PARITY(VFMT_INT4);
ITEM304_MTL_PARITY(VFMT_UINT);
ITEM304_MTL_PARITY(VFMT_UINT2);
ITEM304_MTL_PARITY(VFMT_UINT3);
ITEM304_MTL_PARITY(VFMT_UINT4);
ITEM304_MTL_PARITY(VSTEP_PER_VERTEX);
ITEM304_MTL_PARITY(VSTEP_PER_INSTANCE);

ITEM304_MTL_PARITY(CMP_NEVER);
ITEM304_MTL_PARITY(CMP_LESS);
ITEM304_MTL_PARITY(CMP_EQUAL);
ITEM304_MTL_PARITY(CMP_LEQUAL);
ITEM304_MTL_PARITY(CMP_GREATER);
ITEM304_MTL_PARITY(CMP_NOTEQUAL);
ITEM304_MTL_PARITY(CMP_GEQUAL);
ITEM304_MTL_PARITY(CMP_ALWAYS);

ITEM304_MTL_PARITY(STENCIL_KEEP);
ITEM304_MTL_PARITY(STENCIL_ZERO);
ITEM304_MTL_PARITY(STENCIL_REPLACE);
ITEM304_MTL_PARITY(STENCIL_INCR_CLAMP);
ITEM304_MTL_PARITY(STENCIL_DECR_CLAMP);
ITEM304_MTL_PARITY(STENCIL_INVERT);
ITEM304_MTL_PARITY(STENCIL_INCR_WRAP);
ITEM304_MTL_PARITY(STENCIL_DECR_WRAP);

ITEM304_MTL_PARITY(WINDING_CW);
ITEM304_MTL_PARITY(WINDING_CCW);
ITEM304_MTL_PARITY(CULL_NONE);
ITEM304_MTL_PARITY(CULL_FRONT);
ITEM304_MTL_PARITY(CULL_BACK);
ITEM304_MTL_PARITY(CLIP_CLIP);
ITEM304_MTL_PARITY(CLIP_CLAMP);

ITEM304_MTL_PARITY(BLEND_OP_ADD);
ITEM304_MTL_PARITY(BLEND_OP_SUBTRACT);
ITEM304_MTL_PARITY(BLEND_OP_REVERSE_SUBTRACT);
ITEM304_MTL_PARITY(BLEND_OP_MIN);
ITEM304_MTL_PARITY(BLEND_OP_MAX);
ITEM304_MTL_PARITY(BLEND_ZERO);
ITEM304_MTL_PARITY(BLEND_ONE);
ITEM304_MTL_PARITY(BLEND_SOURCE_COLOR);
ITEM304_MTL_PARITY(BLEND_ONE_MINUS_SOURCE_COLOR);
ITEM304_MTL_PARITY(BLEND_SOURCE_ALPHA);
ITEM304_MTL_PARITY(BLEND_ONE_MINUS_SOURCE_ALPHA);
ITEM304_MTL_PARITY(BLEND_DESTINATION_COLOR);
ITEM304_MTL_PARITY(BLEND_ONE_MINUS_DESTINATION_COLOR);
ITEM304_MTL_PARITY(BLEND_DESTINATION_ALPHA);
ITEM304_MTL_PARITY(BLEND_ONE_MINUS_DESTINATION_ALPHA);
ITEM304_MTL_PARITY(BLEND_SOURCE_ALPHA_SATURATE);
ITEM304_MTL_PARITY(BLEND_BLEND_COLOR);
ITEM304_MTL_PARITY(BLEND_ONE_MINUS_BLEND_COLOR);
ITEM304_MTL_PARITY(BLEND_BLEND_ALPHA);
ITEM304_MTL_PARITY(BLEND_ONE_MINUS_BLEND_ALPHA);
ITEM304_MTL_PARITY(BLEND_SOURCE1_COLOR);
ITEM304_MTL_PARITY(BLEND_ONE_MINUS_SOURCE1_COLOR);
ITEM304_MTL_PARITY(BLEND_SOURCE1_ALPHA);
ITEM304_MTL_PARITY(BLEND_ONE_MINUS_SOURCE1_ALPHA);

#define ITEM304_G2_ENUM(name) \
    ITEM304_STATIC_ASSERT((int)NVMTL_G2_SHAPE_##name == (int)NVMTL_G2_##name, "G2 parity: " #name)
ITEM304_G2_ENUM(COLOR_FMT_NONE);
ITEM304_G2_ENUM(COLOR_FMT_RGBA8_UNORM);
ITEM304_G2_ENUM(COLOR_FMT_BGRA8_UNORM);
ITEM304_G2_ENUM(COLOR_FMT_RGBA8_SRGB);
ITEM304_G2_ENUM(COLOR_FMT_RGBA16_FLOAT);
ITEM304_G2_ENUM(COLOR_FMT_RGBA32_FLOAT);
ITEM304_G2_ENUM(COLOR_FMT_BGRA8_SRGB);
ITEM304_G2_ENUM(COLOR_FMT_R8_UNORM);
ITEM304_G2_ENUM(COLOR_FMT_RG8_UNORM);
ITEM304_STATIC_ASSERT((int)NVMTL_G2_SHAPE_DEPTH_FMT_NONE == (int)NVMTL_G2_DEPTH_FMT_NONE, "depth none parity");
ITEM304_STATIC_ASSERT((int)NVMTL_G2_SHAPE_DEPTH_FMT_D32F == (int)NVMTL_G2_DEPTH_FMT_D32F, "depth d32f parity");
ITEM304_STATIC_ASSERT((int)NVMTL_G2_SHAPE_DEPTH_FMT_D24S8 == (int)NVMTL_G2_DEPTH_FMT_D24S8, "depth d24s8 parity");
ITEM304_STATIC_ASSERT((int)NVMTL_G2_SHAPE_DEPTH_FMT_D32F_S8 == (int)NVMTL_G2_DEPTH_FMT_D32F_S8, "depth d32fs8 parity");
ITEM304_STATIC_ASSERT((int)NVMTL_G2_SHAPE_DEPTH_FMT_D16 == (int)NVMTL_G2_DEPTH_FMT_D16, "depth d16 parity");
ITEM304_G2_ENUM(CMP_NEVER);
ITEM304_G2_ENUM(CMP_LESS);
ITEM304_G2_ENUM(CMP_EQUAL);
ITEM304_G2_ENUM(CMP_LEQUAL);
ITEM304_G2_ENUM(CMP_GREATER);
ITEM304_G2_ENUM(CMP_NOTEQUAL);
ITEM304_G2_ENUM(CMP_GEQUAL);
ITEM304_G2_ENUM(CMP_ALWAYS);
ITEM304_STATIC_ASSERT((int)NVMTL_G2_SHAPE_STENCIL_KEEP == (int)NVMTL_G2_STENCIL_OP_KEEP, "stencil keep parity");
ITEM304_STATIC_ASSERT((int)NVMTL_G2_SHAPE_STENCIL_ZERO == (int)NVMTL_G2_STENCIL_OP_ZERO, "stencil zero parity");
ITEM304_STATIC_ASSERT((int)NVMTL_G2_SHAPE_STENCIL_REPLACE == (int)NVMTL_G2_STENCIL_OP_REPLACE, "stencil replace parity");
ITEM304_STATIC_ASSERT((int)NVMTL_G2_SHAPE_STENCIL_INCR_CLAMP == (int)NVMTL_G2_STENCIL_OP_INCR_CLAMP, "stencil incr parity");
ITEM304_STATIC_ASSERT((int)NVMTL_G2_SHAPE_STENCIL_DECR_CLAMP == (int)NVMTL_G2_STENCIL_OP_DECR_CLAMP, "stencil decr parity");
ITEM304_STATIC_ASSERT((int)NVMTL_G2_SHAPE_STENCIL_INVERT == (int)NVMTL_G2_STENCIL_OP_INVERT, "stencil invert parity");
ITEM304_STATIC_ASSERT((int)NVMTL_G2_SHAPE_STENCIL_INCR_WRAP == (int)NVMTL_G2_STENCIL_OP_INCR_WRAP, "stencil incr wrap parity");
ITEM304_STATIC_ASSERT((int)NVMTL_G2_SHAPE_STENCIL_DECR_WRAP == (int)NVMTL_G2_STENCIL_OP_DECR_WRAP, "stencil decr wrap parity");
ITEM304_G2_ENUM(CULL_NONE);
ITEM304_G2_ENUM(CULL_FRONT);
ITEM304_G2_ENUM(CULL_BACK);
ITEM304_G2_ENUM(FRONT_FACE_CCW);
ITEM304_G2_ENUM(FRONT_FACE_CW);
ITEM304_G2_ENUM(BLEND_OPAQUE);
ITEM304_G2_ENUM(BLEND_PREMUL_SRCOVER);
ITEM304_G2_ENUM(BLEND_SRC_ALPHA_OVER);
ITEM304_G2_ENUM(BLEND_ADDITIVE);

#define ITEM304_VBO_PARITY(name) \
    ITEM304_STATIC_ASSERT((int)NVMTL_G2_SHAPE_VBO_FMT_##name == (int)NVMTL_G2_VBO_FMT_##name, "VBO parity: " #name)
ITEM304_VBO_PARITY(RAW_R32F);
ITEM304_VBO_PARITY(R32G32_FLOAT);
ITEM304_VBO_PARITY(R32G32B32_FLOAT);
ITEM304_VBO_PARITY(R32G32B32A32_FLOAT);
ITEM304_VBO_PARITY(R8G8B8A8_UNORM);
ITEM304_VBO_PARITY(R16G16_UINT);
ITEM304_VBO_PARITY(R32_UINT);
ITEM304_VBO_PARITY(R32_SINT);
ITEM304_VBO_PARITY(R8G8B8A8_UINT);
ITEM304_VBO_PARITY(R32_FLOAT);
ITEM304_VBO_PARITY(R16G16_FLOAT);
ITEM304_VBO_PARITY(R16G16B16_FLOAT);
ITEM304_VBO_PARITY(R16G16B16A16_FLOAT);
ITEM304_VBO_PARITY(R16G16_SINT);
ITEM304_VBO_PARITY(R16G16B16_SINT);
ITEM304_VBO_PARITY(R16G16B16A16_SINT);
ITEM304_VBO_PARITY(R16G16_SNORM);
ITEM304_VBO_PARITY(R16G16B16_SNORM);
ITEM304_VBO_PARITY(R16G16B16A16_SNORM);
ITEM304_VBO_PARITY(R8G8_UINT);
ITEM304_VBO_PARITY(R8G8B8_UINT);
ITEM304_VBO_PARITY(R8G8_UNORM);
ITEM304_VBO_PARITY(R8G8B8_UNORM);
ITEM304_VBO_PARITY(R16G16_UNORM);
ITEM304_VBO_PARITY(R16G16B16_UNORM);
ITEM304_VBO_PARITY(R16G16B16A16_UNORM);
ITEM304_VBO_PARITY(R16G16B16A16_UINT);
ITEM304_VBO_PARITY(R32G32_SINT);
ITEM304_VBO_PARITY(R32G32B32_SINT);
ITEM304_VBO_PARITY(R32G32B32A32_SINT);
ITEM304_VBO_PARITY(R32G32_UINT);
ITEM304_VBO_PARITY(R32G32B32_UINT);
ITEM304_VBO_PARITY(R32G32B32A32_UINT);
ITEM304_VBO_PARITY(R16G16B16_UINT);

#define ITEM304_REJECT_PARITY(name) \
    ITEM304_STATIC_ASSERT((uint32_t)NVMTL_G2_SHAPE_REJECT_##name == (uint32_t)NVMTL_G2_REJECT_##name, \
                          "reject parity: " #name)
ITEM304_REJECT_PARITY(NONE);
ITEM304_REJECT_PARITY(NULL_PASS);
ITEM304_REJECT_PARITY(MSAA_UNSUPPORTED);
ITEM304_REJECT_PARITY(MRT_COUNT);
ITEM304_REJECT_PARITY(COLOR_FORMAT);
ITEM304_REJECT_PARITY(COLOR_GEOMETRY);
ITEM304_REJECT_PARITY(DEPTH_FORMAT);
ITEM304_REJECT_PARITY(DEPTH_GEOMETRY);
ITEM304_REJECT_PARITY(DEPTH_STATE);
ITEM304_REJECT_PARITY(VIEWPORT_SCISSOR);
ITEM304_REJECT_PARITY(UNSUPPORTED_STAGE);
ITEM304_REJECT_PARITY(ATTR_RING);
ITEM304_REJECT_PARITY(SCRATCH);
ITEM304_REJECT_PARITY(DRAW_LIST);
ITEM304_REJECT_PARITY(SHADER_META);
ITEM304_REJECT_PARITY(VBO_DESC);
ITEM304_REJECT_PARITY(IBO_DESC);
ITEM304_REJECT_PARITY(BLEND_OR_RASTER);
ITEM304_REJECT_PARITY(FENCE_VA);
ITEM304_REJECT_PARITY(TEXTURE_DESC);
ITEM304_REJECT_PARITY(RESOLVE);
ITEM304_REJECT_PARITY(CLEAR);

ITEM304_STATIC_ASSERT(NVMTL_G2_SHAPE_SPI_PS_INPUT_LOW_MASK == NVMTL_G2_SPI_PS_BARYC_OR_STIPPLE_MASK,
                      "SPI input low mask parity");
ITEM304_STATIC_ASSERT(NVMTL_G2_SHAPE_SPI_PS_PERSP_ANY_MASK == NVMTL_G2_SPI_PS_PERSP_ANY_MASK,
                      "SPI input PERSP mask parity");
ITEM304_STATIC_ASSERT(NVMTL_G2_SHAPE_SPI_PS_POS_W_FLOAT_ENA == NVMTL_G2_SPI_PS_POS_W_FLOAT_ENA,
                      "SPI input POS_W parity");
ITEM304_STATIC_ASSERT(NVMTL_G2_SHAPE_SPI_BARYC_SAMPLE == NVMTL_GFX11_SPI_BARYC_SAMPLE, "baryc sample parity");
ITEM304_STATIC_ASSERT(NVMTL_G2_SHAPE_SPI_BARYC_CENTER == NVMTL_GFX11_SPI_BARYC_CENTER, "baryc center parity");
ITEM304_STATIC_ASSERT(NVMTL_G2_SHAPE_SPI_BARYC_POS_FLOAT_MASK == NVMTL_GFX11_SPI_BARYC_POS_FLOAT_MASK,
                      "baryc pos float mask parity");
ITEM304_STATIC_ASSERT(NVMTL_G2_SHAPE_SPI_BARYC_VALID_MASK == NVMTL_GFX11_SPI_BARYC_VALID_MASK,
                      "baryc valid mask parity");
ITEM304_STATIC_ASSERT(NVMTL_G2_SHAPE_DB_SHADER_Z_ORDER_MASK == NVMTL_G1_DB_SHADER_Z_ORDER_MASK,
                      "DB shader z-order mask parity");
ITEM304_STATIC_ASSERT(NVMTL_G2_SHAPE_DB_SHADER_Z_ORDER_EARLY_LATE == NVMTL_G1_DB_SHADER_Z_ORDER_EARLY_LATE,
                      "DB shader z-order parity");
ITEM304_STATIC_ASSERT(NVMTL_G2_SHAPE_DB_SHADER_KILL_ENABLE == NVMTL_G1_DB_SHADER_KILL_ENABLE,
                      "DB shader kill parity");
ITEM304_STATIC_ASSERT(NVMTL_G2_SHAPE_SPI_POS_DEFAULT == NVMTL_G2_SPI_SHADER_POS_FORMAT_DEFAULT,
                      "SPI pos default parity");
ITEM304_STATIC_ASSERT(NVMTL_G2_SHAPE_PA_CL_VS_OUT_USE_VTX_POINT_SIZE == NVMTL_G2_S_02881C_USE_VTX_POINT_SIZE(1u),
                      "PA_CL_VS_OUT point size parity");
ITEM304_STATIC_ASSERT(NVMTL_G2_SHAPE_GFX_SGPR_NONE == NULLARC_AIR_NIR_GFX_SGPR_NONE,
                      "SGPR_NONE parity");
ITEM304_STATIC_ASSERT(NVMTL_G2_SHAPE_MAX_PS_INPUT_CNTL == NVMTL_G2_MAX_PS_INPUT_CNTL,
                      "PS input control cap parity");
ITEM304_STATIC_ASSERT(NVMTL_G2_SHAPE_MAX_VERTEX_ATTRS == NVMTL_G2_MAX_VERTEX_ATTRS,
                      "vertex attr cap parity");
ITEM304_STATIC_ASSERT(NVMTL_G2_SHAPE_MAX_VERTEX_LAYOUTS == NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS,
                      "vertex layout cap parity");
ITEM304_STATIC_ASSERT(NVMTL_G2_SHAPE_MAX_BUFFERS == NVMTL_G2_MAX_BUFFER_SLOTS,
                      "buffer slot cap parity");
ITEM304_STATIC_ASSERT(NVMTL_G2_SHAPE_MAX_FRAG_TEXTURES == NVMTL_G2_MAX_FRAG_TEXTURES,
                      "frag texture cap parity");
ITEM304_STATIC_ASSERT(NVMTL_G2_SHAPE_MAX_FRAG_SAMPLERS == NVMTL_G2_MAX_FRAG_SAMPLERS,
                      "frag sampler cap parity");
ITEM304_STATIC_ASSERT(NVMTL_G2_SHAPE_MAX_COLOR_TARGETS == NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS,
                      "color target cap parity");

/* ---- Harness ---------------------------------------------------------------------------------------------------- */

static int g_checks;
static int g_failures;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
        fprintf(stderr, __VA_ARGS__); \
        fprintf(stderr, "\n"); \
    } \
} while (0)

typedef struct {
    int calls;
    int rc;
    const void *last_ptr;
    nvmtl_g2_pipeline_shape last;
} mock_backend;

static int mock_commit(void *ctx, const nvmtl_g2_pipeline_shape *shape)
{
    mock_backend *m = (mock_backend *)ctx;
    m->calls++;
    m->last_ptr = (const void *)shape;
    if (shape) m->last = *shape;
    return m->rc;
}

static void mock_ops_init(nvmtl_g2_backend_ops *ops, mock_backend *m, const char *name)
{
    memset(ops, 0, sizeof *ops);
    ops->abi_version = NVMTL_G2_BACKEND_OPS_ABI_VERSION;
    ops->struct_size = (uint32_t)sizeof *ops;
    ops->name = name;
    ops->ctx = m;
    ops->commit_pipeline_shape = mock_commit;
}

/* Real Stage 3 gfx_vs_3d_vbo_color AIR metadata (tests/fixtures/stage3_air). */
static void air_vs_stage3(nvmtl_g2_air_stage_meta *vs)
{
    memset(vs, 0, sizeof *vs);
    vs->stage = NVMTL_G2_SHAPE_STAGE_VERTEX;
    vs->wave_size = 32u;
    vs->rsrc1 = 0x082C0003u;
    vs->rsrc2 = 0x0000000Du; /* SCRATCH_EN=1, 3072 B/wave */
    vs->rsrc3 = 0x003FFFFFu;
    vs->rsrc4 = 0x03800001u;
    vs->scratch_bytes_per_wave = 3072u;
    vs->user_sgprs = 6u;
    vs->desc_table_sgpr_offset = NVMTL_G2_SHAPE_GFX_SGPR_NONE;
    vs->attr_ring_sgpr_offset = 2u;
    vs->num_inputs = 0u;
    vs->num_outputs = 1u;
    vs->spi_vs_out_config = 0u;
    vs->spi_shader_pos_format = 0x4u;
    vs->pa_cl_vs_out_cntl = 0u;
    vs->vs_param_exports = 1u;
    vs->vs_has_attr_ring = 1u;
    vs->arg_abi = NVMTL_G2_SHAPE_ARG_ABI_DIRECT;
    vs->n_buffers = 1u;
    vs->has_buffer_bindings = 1u;
    vs->buffer_binding[0] = 0u;
}

/* Real Stage 3 gfx_ps_3d_vertex_color AIR metadata. */
static void air_ps_stage3_vertex(nvmtl_g2_air_stage_meta *ps)
{
    memset(ps, 0, sizeof *ps);
    ps->stage = NVMTL_G2_SHAPE_STAGE_FRAGMENT;
    ps->wave_size = 32u;
    ps->rsrc1 = 0x002CC001u;
    ps->rsrc2 = 0x00000000u;
    ps->rsrc3 = 0x007F003Fu;
    ps->rsrc4 = 0x00030000u;
    ps->scratch_bytes_per_wave = 0u;
    ps->user_sgprs = 0u;
    ps->desc_table_sgpr_offset = NVMTL_G2_SHAPE_GFX_SGPR_NONE;
    ps->attr_ring_sgpr_offset = NVMTL_G2_SHAPE_GFX_SGPR_NONE;
    ps->num_inputs = 1u;
    ps->num_outputs = 1u;
    ps->spi_ps_input_ena = 0x00000002u;
    ps->spi_ps_input_addr = 0x00000002u;
    ps->spi_ps_in_control = 0x00008001u;
    ps->spi_shader_col_format = 0x00000004u;
    ps->cb_shader_mask = 0x0000000Fu;
    ps->spi_baryc_cntl = 0x00020000u;
    ps->db_shader_control = 0x00000010u;
    ps->spi_ps_input_cntl_count = 1u;
    ps->spi_ps_input_cntl[0] = 0u;
    ps->arg_abi = NVMTL_G2_SHAPE_ARG_ABI_DIRECT;
    ps->n_buffers = 0u;
    ps->has_buffer_bindings = 0u;
}

/* Real Stage 3 gfx_ps_3d_mrt2_color AIR metadata. */
static void air_ps_stage3_mrt2(nvmtl_g2_air_stage_meta *ps)
{
    air_ps_stage3_vertex(ps);
    ps->rsrc1 = 0x002C0003u;
    ps->rsrc2 = 0x00000001u; /* SCRATCH_EN=1, 3072 B/wave */
    ps->rsrc3 = 0x007F003Fu;
    ps->rsrc4 = 0x00070000u;
    ps->scratch_bytes_per_wave = 3072u;
    ps->spi_shader_col_format = 0x00000044u;
    ps->cb_shader_mask = 0x000000FFu;
}

static void air_ps_mrt4(nvmtl_g2_air_stage_meta *ps)
{
    air_ps_stage3_vertex(ps);
    ps->spi_shader_col_format = 0x00004444u;
    ps->cb_shader_mask = 0x0000FFFFu;
}

static void air_default(nvmtl_g2_air_metadata *air)
{
    memset(air, 0, sizeof *air);
    air_vs_stage3(&air->vs);
    air_ps_stage3_vertex(&air->ps);
}

static void metal_default(nvmtl_g2_metal_pipeline_desc *m)
{
    memset(m, 0, sizeof *m);
    m->color_attachment_count = 1u;
    m->color_pixel_format[0] = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    m->color_write_mask[0] = 0xFu;
    m->sample_count = 1u;
    m->depth_stencil.depth_compare_function = NVMTL_G2_SHAPE_MTL_CMP_ALWAYS;
    m->depth_stencil.front_compare = NVMTL_G2_SHAPE_MTL_CMP_ALWAYS;
    m->depth_stencil.back_compare = NVMTL_G2_SHAPE_MTL_CMP_ALWAYS;
    m->depth_stencil.front_read_mask = 0xFFu;
    m->depth_stencil.front_write_mask = 0xFFu;
    m->depth_stencil.back_read_mask = 0xFFu;
    m->depth_stencil.back_write_mask = 0xFFu;
    m->depth_clip_mode = NVMTL_G2_SHAPE_MTL_CLIP_CLIP;
    m->cull_mode = NVMTL_G2_SHAPE_MTL_CULL_BACK;
    m->front_face_winding = NVMTL_G2_SHAPE_MTL_WINDING_CW;
    m->line_fill = 0u;
}

static void expect_reject(const nvmtl_g2_metal_pipeline_desc *m, const nvmtl_g2_air_metadata *a,
                          uint32_t bit, uint32_t reason, const char *label)
{
    nvmtl_g2_backend_ops ops;
    mock_backend mock;
    memset(&mock, 0, sizeof mock);
    mock_ops_init(&ops, &mock, "reject-mock");

    nvmtl_g2_pipeline_shape shape;
    char err[160];
    err[0] = '\0';
    const int rc = nvmtl_g2_backend_build_and_commit(&ops, m, a, &shape, err, sizeof err);
    CHECK(rc == NVMTL_G2_BACKEND_ERR_REJECTED,
          "%s: expected ERR_REJECTED got %d (%s)", label, rc, err);
    CHECK(mock.calls == 0, "%s: backend callback invoked %d times on rejection", label, mock.calls);
    CHECK(shape.eligible == 0u, "%s: shape unexpectedly eligible", label);
    CHECK((shape.reject_mask & bit) != 0u,
          "%s: reject_mask=0x%08x missing expected 0x%08x",
          label, shape.reject_mask, bit);
    CHECK(shape.reason == reason,
          "%s: reason=%u (%s) expected %u (%s)", label, shape.reason,
          nvmtl_g2_shape_reason_name(shape.reason), reason,
          nvmtl_g2_shape_reason_name(reason));
    CHECK(err[0] != '\0', "%s: diagnostic empty", label);
    CHECK(strcmp(err, shape.error) == 0, "%s: err buffer and shape error differ", label);
}

static void expect_ok(const nvmtl_g2_metal_pipeline_desc *m, const nvmtl_g2_air_metadata *a,
                      const char *label, nvmtl_g2_pipeline_shape *out)
{
    nvmtl_g2_backend_ops ops;
    mock_backend mock;
    memset(&mock, 0, sizeof mock);
    mock_ops_init(&ops, &mock, "accept-mock");

    nvmtl_g2_pipeline_shape shape;
    char err[160];
    err[0] = 'x';
    const int rc = nvmtl_g2_backend_build_and_commit(&ops, m, a, &shape, err, sizeof err);
    if (rc != NVMTL_G2_BACKEND_OK)
        fprintf(stderr, "FAIL accept [%s]: rc=%d err='%s' reject=0x%08x reason=%s\n",
                label, rc, err, shape.reject_mask, nvmtl_g2_shape_reason_name(shape.reason));
    CHECK(rc == NVMTL_G2_BACKEND_OK, "%s: expected OK got %d (%s)", label, rc, err);
    CHECK(mock.calls == 1, "%s: backend callback called %d times (want 1)", label, mock.calls);
    CHECK(shape.eligible == 1u && shape.reject_mask == 0u &&
          shape.reason == NVMTL_G2_SHAPE_REASON_OK, "%s: shape not eligible", label);
    CHECK(shape.abi_version == NVMTL_G2_PIPELINE_SHAPE_ABI_VERSION &&
          shape.struct_size == (uint32_t)sizeof shape, "%s: shape ABI/size mismatch", label);
    CHECK(err[0] == '\0', "%s: error buffer not cleared on success", label);
    CHECK(memcmp(&mock.last, &shape, sizeof shape) == 0,
          "%s: backend did not receive the exact built shape", label);
    CHECK(mock.last_ptr != (const void *)&shape,
          "%s: backend received the caller-owned output address instead of fresh local shape", label);
    CHECK(strcmp(nvmtl_g2_shape_reason_name(NVMTL_G2_SHAPE_REASON_OK), "ok") == 0,
          "%s: reason name mismatch", label);
    if (out) *out = shape;
}

/* ---- Parity tests grounded in current real G2 shapes ------------------------------------------------------------- */

static void test_real_stage3_shapes(void)
{
    nvmtl_g2_metal_pipeline_desc m;
    nvmtl_g2_air_metadata a;
    nvmtl_g2_pipeline_shape s;

    /* Scene 3d-indexed-triangle-color: 1x BGRA8, VS vbo_color + PS vertex_color, no depth. */
    metal_default(&m);
    air_default(&a);
    expect_ok(&m, &a, "stage3 indexed triangle vertex-color scene", &s);
    CHECK(s.color_target_count == 1u && s.sample_count == 1u && s.active_mrt_mask == 1u,
          "stage3 single RT shape");
    CHECK(s.color[0].format == (uint32_t)NVMTL_G2_COLOR_FMT_BGRA8_UNORM &&
          s.color[0].bpp == 4u && s.color[0].write_mask == 0xFu &&
          s.color[0].blend_enabled == 0u &&
          s.color[0].blend_mode == (uint32_t)NVMTL_G2_BLEND_OPAQUE,
          "stage3 BGRA8 opaque target parity");
    CHECK(s.depth.depth_format == (uint32_t)NVMTL_G2_DEPTH_FMT_NONE &&
          s.depth.has_stencil == 0u && s.depth.depth_test_enable == 0u,
          "stage3 color-only depth refusal/default");
    CHECK(s.cull_mode == (uint32_t)NVMTL_G2_CULL_BACK &&
          s.front_face == (uint32_t)NVMTL_G2_FRONT_FACE_CW && s.line_fill == 0u,
          "stage3 raster parity (cull back, CW front)");
    CHECK(s.needs_attr_ring == 1u && s.vs.vs_param_exports == 1u &&
          s.vs.attr_ring_sgpr_offset == 2u && s.vs.vs_has_attr_ring == 1u,
          "stage3 VS attr-ring shape");
    CHECK(s.needs_scratch == 1u && s.scratch_bytes_per_wave == 3072u &&
          s.vs.scratch_bytes_per_wave == 3072u && s.ps.scratch_bytes_per_wave == 0u,
          "stage3 VS scratch shape");
    CHECK(s.vs.rsrc1 == 0x082C0003u && s.vs.rsrc2 == 0x0000000Du &&
          s.vs.rsrc3 == 0x003FFFFFu && s.vs.rsrc4 == 0x03800001u &&
          s.vs.user_sgprs == 6u && s.vs.spi_shader_pos_format == 0x4u,
          "stage3 VS RSRC/pos metadata parity");
    CHECK(s.ps.rsrc1 == 0x002CC001u && s.ps.rsrc2 == 0x00000000u &&
          s.ps.rsrc3 == 0x007F003Fu && s.ps.rsrc4 == 0x00030000u &&
          s.ps.spi_ps_input_ena == 2u && s.ps.spi_ps_input_addr == 2u &&
          s.ps.num_interp == 1u && s.ps.spi_baryc_cntl == 0x00020000u &&
          s.ps.db_shader_control == 0x10u && s.ps.spi_shader_col_format == 0x4u &&
          s.ps.cb_shader_mask == 0xFu,
          "stage3 PS metadata parity");
    CHECK(s.has_vertex_descriptor == 0u && s.vertex_attr_count == 0u &&
          s.vertex_layout_count == 0u, "stage3 draws without MTLVertexDescriptor");

    /* Scene 3d-depth-occlusion: D32F LESS depth test+write, VBO still raw BDA (no vertex desc). */
    metal_default(&m);
    air_default(&a);
    m.depth_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    m.depth_stencil.depth_write_enable = 1u;
    m.depth_stencil.depth_compare_function = NVMTL_G2_SHAPE_MTL_CMP_LESS;
    m.depth_clip_mode = NVMTL_G2_SHAPE_MTL_CLIP_CLIP;
    expect_ok(&m, &a, "stage3 depth occlusion scene", &s);
    CHECK(s.depth.depth_format == (uint32_t)NVMTL_G2_DEPTH_FMT_D32F &&
          s.depth.has_stencil == 0u && s.depth.depth_test_enable == 1u &&
          s.depth.depth_write_enable == 1u &&
          s.depth.depth_compare_op == (uint32_t)NVMTL_G2_CMP_LESS &&
          s.depth.depth_clamp_enable == 0u,
          "stage3 D32F LESS depth parity");

    /* Scene 3d-mrt2-dual-target: 2 BGRA8 RTs + PS MRT2 (0x44 / 0xFF) + PS scratch 3072. */
    metal_default(&m);
    air_default(&a);
    air_ps_stage3_mrt2(&a.ps);
    m.color_attachment_count = 2u;
    m.color_pixel_format[1] = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    m.color_write_mask[1] = 0xFu;
    expect_ok(&m, &a, "stage3 MRT2 dual-target scene", &s);
    CHECK(s.color_target_count == 2u && s.active_mrt_mask == 3u &&
          s.color[0].format == (uint32_t)NVMTL_G2_COLOR_FMT_BGRA8_UNORM &&
          s.color[1].format == (uint32_t)NVMTL_G2_COLOR_FMT_BGRA8_UNORM,
          "stage3 MRT2 color shape");
    CHECK(s.ps.rsrc1 == 0x002C0003u && s.ps.rsrc2 == 1u &&
          s.ps.rsrc4 == 0x00070000u && s.ps.scratch_bytes_per_wave == 3072u &&
          s.ps.spi_shader_col_format == 0x44u && s.ps.cb_shader_mask == 0xFFu &&
          s.needs_scratch == 1u && s.scratch_bytes_per_wave == 3072u,
          "stage3 MRT2 PS scratch/MRT metadata parity");

    /* MRT4 shape (phase18 fixture metadata style): col_format=0x4444, cb_mask=0xFFFF. */
    metal_default(&m);
    air_default(&a);
    air_ps_mrt4(&a.ps);
    m.color_attachment_count = 4u;
    for (uint32_t i = 1u; i < 4u; i++) {
        m.color_pixel_format[i] = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_RGBA8_UNORM;
        m.color_write_mask[i] = 0xFu;
    }
    expect_ok(&m, &a, "MRT4 shape", &s);
    CHECK(s.color_target_count == 4u && s.active_mrt_mask == 0xFu &&
          s.ps.spi_shader_col_format == 0x4444u && s.ps.cb_shader_mask == 0xFFFFu,
          "MRT4 col_format/cb_mask parity");

    /* Existing runtime convention: sample_count 0 resolves to 1x. */
    metal_default(&m);
    air_default(&a);
    m.sample_count = 0u;
    expect_ok(&m, &a, "sample_count=0 defaults to 1x", &s);
    CHECK(s.sample_count == 1u, "sample_count default parity");
}

static void test_color_blend_parity(void)
{
    static const struct {
        uint32_t raw;
        nvmtl_g2_color_format_t g2;
        uint32_t bpp;
    } k_color[] = {
        { NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_R8_UNORM,          NVMTL_G2_COLOR_FMT_R8_UNORM, 1u },
        { NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_RG8_UNORM,         NVMTL_G2_COLOR_FMT_RG8_UNORM, 2u },
        { NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_RGBA8_UNORM,       NVMTL_G2_COLOR_FMT_RGBA8_UNORM, 4u },
        { NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_RGBA8_UNORM_SRGB,  NVMTL_G2_COLOR_FMT_RGBA8_SRGB, 4u },
        { NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_BGRA8_UNORM,       NVMTL_G2_COLOR_FMT_BGRA8_UNORM, 4u },
        { NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB,  NVMTL_G2_COLOR_FMT_BGRA8_SRGB, 4u },
        { NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_RGBA16_FLOAT,      NVMTL_G2_COLOR_FMT_RGBA16_FLOAT, 8u },
        { NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_RGBA32_FLOAT,      NVMTL_G2_COLOR_FMT_RGBA32_FLOAT, 16u },
    };
    nvmtl_g2_metal_pipeline_desc m;
    nvmtl_g2_air_metadata a;
    nvmtl_g2_pipeline_shape s;

    air_default(&a);
    for (size_t i = 0u; i < sizeof k_color / sizeof k_color[0]; i++) {
        metal_default(&m);
        m.color_pixel_format[0] = k_color[i].raw;
        expect_ok(&m, &a, "color format parity", &s);
        CHECK(s.color[0].format == (uint32_t)k_color[i].g2 && s.color[0].bpp == k_color[i].bpp,
              "color format %zu raw=%u -> g2=%u bpp=%u", i, k_color[i].raw,
              s.color[0].format, s.color[0].bpp);
    }

    static const uint32_t k_unsupported[] = { 10u + 3u /* R8Uint */, 53u, 94u, 0u, 9999u };
    for (size_t i = 0u; i < sizeof k_unsupported / sizeof k_unsupported[0]; i++) {
        metal_default(&m);
        m.color_pixel_format[0] = k_unsupported[i];
        expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_COLOR_FORMAT,
                      NVMTL_G2_SHAPE_REASON_COLOR_FORMAT, "unsupported color format");
    }

    static const struct {
        uint32_t raw;
        uint32_t g2;
    } k_masks[] = {
        { 0xFu, 0xFu }, { 0x8u, 0x1u }, { 0x4u, 0x2u }, { 0x2u, 0x4u },
        { 0x1u, 0x8u }, { 0x9u, 0x9u }, { 0xEu, 0x7u }, { 0x6u, 0x6u },
    };
    for (size_t i = 0u; i < sizeof k_masks / sizeof k_masks[0]; i++) {
        metal_default(&m);
        m.color_write_mask[0] = k_masks[i].raw;
        expect_ok(&m, &a, "write mask parity", &s);
        CHECK(s.color[0].write_mask == k_masks[i].g2, "write mask raw=0x%x g2=0x%x",
              k_masks[i].raw, s.color[0].write_mask);
    }
    metal_default(&m); m.color_write_mask[0] = 0u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER,
                  NVMTL_G2_SHAPE_REASON_WRITE_MASK, "zero write mask");
    metal_default(&m); m.color_write_mask[0] = 0x10u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER,
                  NVMTL_G2_SHAPE_REASON_WRITE_MASK, "out-of-range write mask");

    /* Blend mode derivation parity with g2_rt_map_blend(). */
    metal_default(&m);
    m.color_blending_enabled[0] = 1u;
    m.color_rgb_op[0] = NVMTL_G2_SHAPE_MTL_BLEND_OP_ADD;
    m.color_alpha_op[0] = NVMTL_G2_SHAPE_MTL_BLEND_OP_ADD;
    m.color_src_rgb[0] = NVMTL_G2_SHAPE_MTL_BLEND_ONE;
    m.color_dst_rgb[0] = NVMTL_G2_SHAPE_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA;
    m.color_src_alpha[0] = NVMTL_G2_SHAPE_MTL_BLEND_ONE;
    m.color_dst_alpha[0] = NVMTL_G2_SHAPE_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA;
    expect_ok(&m, &a, "premul srcover blend", &s);
    CHECK(s.color[0].blend_enabled == 1u &&
          s.color[0].blend_mode == (uint32_t)NVMTL_G2_BLEND_PREMUL_SRCOVER &&
          s.color[0].src_rgb == NVMTL_G2_SHAPE_MTL_BLEND_ONE,
          "premul srcover legacy enum parity");

    metal_default(&m);
    m.color_blending_enabled[0] = 1u;
    m.color_rgb_op[0] = NVMTL_G2_SHAPE_MTL_BLEND_OP_ADD;
    m.color_alpha_op[0] = NVMTL_G2_SHAPE_MTL_BLEND_OP_ADD;
    m.color_src_rgb[0] = NVMTL_G2_SHAPE_MTL_BLEND_SOURCE_ALPHA;
    m.color_dst_rgb[0] = NVMTL_G2_SHAPE_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA;
    m.color_src_alpha[0] = NVMTL_G2_SHAPE_MTL_BLEND_ONE;
    m.color_dst_alpha[0] = NVMTL_G2_SHAPE_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA;
    expect_ok(&m, &a, "src alpha over blend", &s);
    CHECK(s.color[0].blend_mode == (uint32_t)NVMTL_G2_BLEND_SRC_ALPHA_OVER,
          "src alpha over legacy enum parity");

    metal_default(&m);
    m.color_blending_enabled[0] = 1u;
    m.color_rgb_op[0] = NVMTL_G2_SHAPE_MTL_BLEND_OP_ADD;
    m.color_alpha_op[0] = NVMTL_G2_SHAPE_MTL_BLEND_OP_ADD;
    m.color_src_rgb[0] = NVMTL_G2_SHAPE_MTL_BLEND_ONE;
    m.color_dst_rgb[0] = NVMTL_G2_SHAPE_MTL_BLEND_ONE;
    m.color_src_alpha[0] = NVMTL_G2_SHAPE_MTL_BLEND_ONE;
    m.color_dst_alpha[0] = NVMTL_G2_SHAPE_MTL_BLEND_ONE;
    expect_ok(&m, &a, "additive blend", &s);
    CHECK(s.color[0].blend_mode == (uint32_t)NVMTL_G2_BLEND_ADDITIVE,
          "additive legacy enum parity");

    /* Full state carries the exact equation; unknown valid combination keeps advisory OPAQUE. */
    metal_default(&m);
    m.color_blending_enabled[0] = 1u;
    m.color_rgb_op[0] = NVMTL_G2_SHAPE_MTL_BLEND_OP_SUBTRACT;
    m.color_alpha_op[0] = NVMTL_G2_SHAPE_MTL_BLEND_OP_MAX;
    m.color_src_rgb[0] = NVMTL_G2_SHAPE_MTL_BLEND_ZERO;
    m.color_dst_rgb[0] = NVMTL_G2_SHAPE_MTL_BLEND_ONE;
    m.color_src_alpha[0] = NVMTL_G2_SHAPE_MTL_BLEND_ZERO;
    m.color_dst_alpha[0] = NVMTL_G2_SHAPE_MTL_BLEND_ONE;
    expect_ok(&m, &a, "custom blend equation", &s);
    CHECK(s.color[0].blend_enabled == 1u &&
          s.color[0].blend_mode == (uint32_t)NVMTL_G2_BLEND_OPAQUE &&
          s.color[0].rgb_op == NVMTL_G2_SHAPE_MTL_BLEND_OP_SUBTRACT &&
          s.color[0].alpha_op == NVMTL_G2_SHAPE_MTL_BLEND_OP_MAX,
          "custom equation preserves full state");

    /* Dual-source factors 15..18 and invalid ops/factors fail closed. */
    for (uint32_t f = NVMTL_G2_SHAPE_MTL_BLEND_SOURCE1_COLOR;
         f <= NVMTL_G2_SHAPE_MTL_BLEND_ONE_MINUS_SOURCE1_ALPHA; f++) {
        metal_default(&m);
        m.color_blending_enabled[0] = 1u;
        m.color_rgb_op[0] = NVMTL_G2_SHAPE_MTL_BLEND_OP_ADD;
        m.color_alpha_op[0] = NVMTL_G2_SHAPE_MTL_BLEND_OP_ADD;
        m.color_src_rgb[0] = NVMTL_G2_SHAPE_MTL_BLEND_ONE;
        m.color_dst_rgb[0] = NVMTL_G2_SHAPE_MTL_BLEND_ZERO;
        m.color_src_alpha[0] = f;
        m.color_dst_alpha[0] = NVMTL_G2_SHAPE_MTL_BLEND_ZERO;
        expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER,
                      NVMTL_G2_SHAPE_REASON_BLEND, "dual-source blend factor");
    }
    metal_default(&m);
    m.color_blending_enabled[0] = 1u;
    m.color_rgb_op[0] = 5u;
    m.color_alpha_op[0] = NVMTL_G2_SHAPE_MTL_BLEND_OP_ADD;
    m.color_src_rgb[0] = NVMTL_G2_SHAPE_MTL_BLEND_ONE;
    m.color_dst_rgb[0] = NVMTL_G2_SHAPE_MTL_BLEND_ZERO;
    m.color_src_alpha[0] = NVMTL_G2_SHAPE_MTL_BLEND_ONE;
    m.color_dst_alpha[0] = NVMTL_G2_SHAPE_MTL_BLEND_ZERO;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER,
                  NVMTL_G2_SHAPE_REASON_BLEND, "invalid blend op");
    metal_default(&m);
    m.color_blending_enabled[0] = 2u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                  NVMTL_G2_SHAPE_REASON_MALFORMED, "non-boolean blend enabled");
}

static void test_depth_stencil_parity(void)
{
    nvmtl_g2_metal_pipeline_desc m;
    nvmtl_g2_air_metadata a;
    nvmtl_g2_pipeline_shape s;
    air_default(&a);

    /* No depth attachment: disabled defaults. compare ALWAYS + write 0 + no stencil required. */
    metal_default(&m);
    expect_ok(&m, &a, "no depth default state", &s);
    CHECK(s.depth.depth_format == (uint32_t)NVMTL_G2_DEPTH_FMT_NONE &&
          s.depth.depth_compare_op == (uint32_t)NVMTL_G2_CMP_ALWAYS &&
          s.depth.front.compare_op == (uint32_t)NVMTL_G2_CMP_ALWAYS &&
          s.depth.front.read_mask == 0xFFu && s.depth.front.write_mask == 0xFFu,
          "depth-disabled defaults parity");

    metal_default(&m);
    m.depth_stencil.depth_compare_function = NVMTL_G2_SHAPE_MTL_CMP_LESS;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_DEPTH_STATE,
                  NVMTL_G2_SHAPE_REASON_DEPTH_STATE, "depth compare without attachment");
    metal_default(&m);
    m.depth_stencil.depth_write_enable = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_DEPTH_STATE,
                  NVMTL_G2_SHAPE_REASON_DEPTH_STATE, "depth write without attachment");
    metal_default(&m);
    m.depth_stencil.stencil_active = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_DEPTH_STATE,
                  NVMTL_G2_SHAPE_REASON_DEPTH_STATE, "stencil active without attachment");

    /* D32F with compare LESS + write off => depth test on, write off. */
    metal_default(&m);
    m.depth_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    m.depth_stencil.depth_compare_function = NVMTL_G2_SHAPE_MTL_CMP_LESS;
    expect_ok(&m, &a, "D32F LESS test-only", &s);
    CHECK(s.depth.depth_format == (uint32_t)NVMTL_G2_DEPTH_FMT_D32F &&
          s.depth.depth_test_enable == 1u && s.depth.depth_write_enable == 0u &&
          s.depth.depth_compare_op == (uint32_t)NVMTL_G2_CMP_LESS,
          "D32F test-only parity");

    /* D32F write on with compare ALWAYS => depth test on + write on (runtime formula). */
    metal_default(&m);
    m.depth_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    m.depth_stencil.depth_write_enable = 1u;
    m.depth_clip_mode = NVMTL_G2_SHAPE_MTL_CLIP_CLAMP;
    expect_ok(&m, &a, "D32F ALWAYS write", &s);
    CHECK(s.depth.depth_test_enable == 1u && s.depth.depth_write_enable == 1u &&
          s.depth.depth_compare_op == (uint32_t)NVMTL_G2_CMP_ALWAYS &&
          s.depth.depth_clamp_enable == 1u,
          "D32F write/clamp parity");

    /* D32F_S8 split with full front/back stencil op mapping. */
    metal_default(&m);
    m.depth_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    m.stencil_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_STENCIL8;
    m.stencil_separate = 1u;
    m.depth_stencil.depth_write_enable = 1u;
    m.depth_stencil.depth_compare_function = NVMTL_G2_SHAPE_MTL_CMP_LEQUAL;
    m.depth_stencil.stencil_active = 1u;
    m.depth_stencil.backface_stencil_enable = 1u;
    m.depth_stencil.front_compare = NVMTL_G2_SHAPE_MTL_CMP_GREATER;
    m.depth_stencil.front_fail = NVMTL_G2_SHAPE_MTL_STENCIL_REPLACE;
    m.depth_stencil.front_depth_fail = NVMTL_G2_SHAPE_MTL_STENCIL_INCR_CLAMP;
    m.depth_stencil.front_pass = NVMTL_G2_SHAPE_MTL_STENCIL_DECR_CLAMP;
    m.depth_stencil.front_read_mask = 0x0Fu;
    m.depth_stencil.front_write_mask = 0xF0u;
    m.depth_stencil.front_reference = 0x5Au;
    m.depth_stencil.back_compare = NVMTL_G2_SHAPE_MTL_CMP_NOTEQUAL;
    m.depth_stencil.back_fail = NVMTL_G2_SHAPE_MTL_STENCIL_INVERT;
    m.depth_stencil.back_depth_fail = NVMTL_G2_SHAPE_MTL_STENCIL_INCR_WRAP;
    m.depth_stencil.back_pass = NVMTL_G2_SHAPE_MTL_STENCIL_DECR_WRAP;
    m.depth_stencil.back_read_mask = 0x33u;
    m.depth_stencil.back_write_mask = 0xCCu;
    m.depth_stencil.back_reference = 0xA5u;
    expect_ok(&m, &a, "D32F_S8 split stencil mapping", &s);
    CHECK(s.depth.depth_format == (uint32_t)NVMTL_G2_DEPTH_FMT_D32F_S8 &&
          s.depth.has_stencil == 1u && s.depth.stencil_test_enable == 1u &&
          s.depth.backface_stencil_enable == 1u,
          "D32F_S8 stencil shape");
    CHECK(s.depth.front.compare_op == (uint32_t)NVMTL_G2_CMP_GREATER &&
          s.depth.front.fail_op == (uint32_t)NVMTL_G2_STENCIL_OP_REPLACE &&
          s.depth.front.depth_fail_op == (uint32_t)NVMTL_G2_STENCIL_OP_INCR_CLAMP &&
          s.depth.front.pass_op == (uint32_t)NVMTL_G2_STENCIL_OP_DECR_CLAMP &&
          s.depth.front.reference == 0x5Au && s.depth.front.read_mask == 0x0Fu &&
          s.depth.front.write_mask == 0xF0u,
          "front stencil op mapping parity");
    CHECK(s.depth.back.compare_op == (uint32_t)NVMTL_G2_CMP_NOTEQUAL &&
          s.depth.back.fail_op == (uint32_t)NVMTL_G2_STENCIL_OP_INVERT &&
          s.depth.back.depth_fail_op == (uint32_t)NVMTL_G2_STENCIL_OP_INCR_WRAP &&
          s.depth.back.pass_op == (uint32_t)NVMTL_G2_STENCIL_OP_DECR_WRAP &&
          s.depth.back.reference == 0xA5u && s.depth.back.read_mask == 0x33u &&
          s.depth.back.write_mask == 0xCCu,
          "back stencil op mapping parity");

    /* Backface auto-enabled when back differs despite backface flag 0 (runtime parity). */
    metal_default(&m);
    m.depth_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    m.stencil_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_STENCIL8;
    m.stencil_separate = 1u;
    m.depth_stencil.stencil_active = 1u;
    m.depth_stencil.backface_stencil_enable = 0u;
    m.depth_stencil.front_compare = NVMTL_G2_SHAPE_MTL_CMP_ALWAYS;
    m.depth_stencil.back_compare = NVMTL_G2_SHAPE_MTL_CMP_LESS;
    m.depth_stencil.front_fail = NVMTL_G2_SHAPE_MTL_STENCIL_KEEP;
    m.depth_stencil.back_fail = NVMTL_G2_SHAPE_MTL_STENCIL_ZERO;
    m.depth_stencil.front_depth_fail = NVMTL_G2_SHAPE_MTL_STENCIL_KEEP;
    m.depth_stencil.back_depth_fail = NVMTL_G2_SHAPE_MTL_STENCIL_KEEP;
    m.depth_stencil.front_pass = NVMTL_G2_SHAPE_MTL_STENCIL_KEEP;
    m.depth_stencil.back_pass = NVMTL_G2_SHAPE_MTL_STENCIL_KEEP;
    expect_ok(&m, &a, "stencil backface auto", &s);
    CHECK(s.depth.backface_stencil_enable == 1u &&
          s.depth.back.compare_op == (uint32_t)NVMTL_G2_CMP_LESS &&
          s.depth.back.fail_op == (uint32_t)NVMTL_G2_STENCIL_OP_ZERO,
          "backface auto-enabled parity");

    /* Depth16Unorm 1x depth-only. */
    metal_default(&m);
    m.depth_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH16_UNORM;
    expect_ok(&m, &a, "Depth16Unorm depth-only", &s);
    CHECK(s.depth.depth_format == (uint32_t)NVMTL_G2_DEPTH_FMT_D16 && s.depth.has_stencil == 0u,
          "Depth16Unorm parity");

    /* Depth32Float_Stencil8 split accepted. */
    metal_default(&m);
    m.depth_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8;
    m.stencil_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_STENCIL8;
    m.stencil_separate = 1u;
    expect_ok(&m, &a, "Depth32Float_Stencil8 split", &s);
    CHECK(s.depth.depth_format == (uint32_t)NVMTL_G2_DEPTH_FMT_D32F_S8 && s.depth.has_stencil == 1u,
          "D32F_S8 split parity");

    /* Unsupported/combined depth forms fail closed. */
    metal_default(&m);
    m.depth_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8;
    m.stencil_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_STENCIL8;
    m.stencil_separate = 0u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_DEPTH_GEOMETRY,
                  NVMTL_G2_SHAPE_REASON_DEPTH_GEOMETRY, "unsplit Depth32Float_Stencil8");
    metal_default(&m);
    m.depth_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH24_UNORM_STENCIL8;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_DEPTH_GEOMETRY,
                  NVMTL_G2_SHAPE_REASON_DEPTH_GEOMETRY, "combined Depth24Unorm_Stencil8");
    metal_default(&m);
    m.depth_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    m.stencil_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_STENCIL8;
    m.stencil_separate = 0u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_DEPTH_GEOMETRY,
                  NVMTL_G2_SHAPE_REASON_DEPTH_FORMAT, "D32F stencil without split");
    metal_default(&m);
    m.depth_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH16_UNORM;
    m.stencil_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_STENCIL8;
    m.stencil_separate = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_DEPTH_FORMAT,
                  NVMTL_G2_SHAPE_REASON_DEPTH_FORMAT, "Depth16Unorm with stencil");
    metal_default(&m);
    m.depth_pixel_format = 251u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_DEPTH_FORMAT,
                  NVMTL_G2_SHAPE_REASON_DEPTH_FORMAT, "unknown depth format");
    metal_default(&m);
    m.stencil_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_STENCIL8;
    m.stencil_separate = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_DEPTH_FORMAT,
                  NVMTL_G2_SHAPE_REASON_DEPTH_FORMAT, "stencil without depth");

    /* Stencil state format / validation failures. */
    metal_default(&m);
    m.depth_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    m.depth_stencil.stencil_active = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_DEPTH_STATE,
                  NVMTL_G2_SHAPE_REASON_DEPTH_STATE, "stencil without D32F_S8");
    metal_default(&m);
    m.depth_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    m.stencil_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_STENCIL8;
    m.stencil_separate = 1u;
    m.depth_stencil.stencil_active = 1u;
    m.depth_stencil.front_reference = 0x100u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_DEPTH_STATE,
                  NVMTL_G2_SHAPE_REASON_DEPTH_STATE, "stencil reference >255");
    metal_default(&m);
    m.depth_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    m.stencil_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_STENCIL8;
    m.stencil_separate = 1u;
    m.depth_stencil.stencil_active = 1u;
    m.depth_stencil.front_fail = 9u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_DEPTH_STATE,
                  NVMTL_G2_SHAPE_REASON_DEPTH_STATE, "invalid stencil op");
    metal_default(&m);
    m.depth_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    m.depth_stencil.depth_compare_function = 8u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_DEPTH_STATE,
                  NVMTL_G2_SHAPE_REASON_DEPTH_STATE, "invalid depth compare");
    metal_default(&m);
    m.depth_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    m.depth_stencil.front_read_mask = 0x100u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_DEPTH_STATE,
                  NVMTL_G2_SHAPE_REASON_DEPTH_STATE, "invalid stencil mask");
    metal_default(&m);
    m.depth_pixel_format = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    m.depth_stencil.depth_compare_function = NVMTL_G2_SHAPE_MTL_CMP_LESS;
    m.depth_clip_mode = 2u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_DEPTH_STATE,
                  NVMTL_G2_SHAPE_REASON_DEPTH_STATE, "invalid depth clip mode");
}

static void test_vertex_desc_parity(void)
{
    static const struct {
        uint32_t raw;
        nvmtl_g2_vbo_format_t g2;
        uint32_t elem;
    } k_vfmt[] = {
        { NVMTL_G2_SHAPE_MTL_VFMT_UCHAR2,              NVMTL_G2_VBO_FMT_R8G8_UINT, 2u },
        { NVMTL_G2_SHAPE_MTL_VFMT_UCHAR3,              NVMTL_G2_VBO_FMT_R8G8B8_UINT, 3u },
        { NVMTL_G2_SHAPE_MTL_VFMT_UCHAR4,              NVMTL_G2_VBO_FMT_R8G8B8A8_UINT, 4u },
        { NVMTL_G2_SHAPE_MTL_VFMT_UCHAR2_NORMALIZED,   NVMTL_G2_VBO_FMT_R8G8_UNORM, 2u },
        { NVMTL_G2_SHAPE_MTL_VFMT_UCHAR3_NORMALIZED,   NVMTL_G2_VBO_FMT_R8G8B8_UNORM, 3u },
        { NVMTL_G2_SHAPE_MTL_VFMT_UCHAR4_NORMALIZED,   NVMTL_G2_VBO_FMT_R8G8B8A8_UNORM, 4u },
        { NVMTL_G2_SHAPE_MTL_VFMT_USHORT2,             NVMTL_G2_VBO_FMT_R16G16_UINT, 4u },
        { NVMTL_G2_SHAPE_MTL_VFMT_USHORT3,             NVMTL_G2_VBO_FMT_R16G16B16_UINT, 6u },
        { NVMTL_G2_SHAPE_MTL_VFMT_USHORT4,             NVMTL_G2_VBO_FMT_R16G16B16A16_UINT, 8u },
        { NVMTL_G2_SHAPE_MTL_VFMT_SHORT2,              NVMTL_G2_VBO_FMT_R16G16_SINT, 4u },
        { NVMTL_G2_SHAPE_MTL_VFMT_SHORT3,              NVMTL_G2_VBO_FMT_R16G16B16_SINT, 6u },
        { NVMTL_G2_SHAPE_MTL_VFMT_SHORT4,              NVMTL_G2_VBO_FMT_R16G16B16A16_SINT, 8u },
        { NVMTL_G2_SHAPE_MTL_VFMT_USHORT2_NORMALIZED,  NVMTL_G2_VBO_FMT_R16G16_UNORM, 4u },
        { NVMTL_G2_SHAPE_MTL_VFMT_USHORT3_NORMALIZED,  NVMTL_G2_VBO_FMT_R16G16B16_UNORM, 6u },
        { NVMTL_G2_SHAPE_MTL_VFMT_USHORT4_NORMALIZED,  NVMTL_G2_VBO_FMT_R16G16B16A16_UNORM, 8u },
        { NVMTL_G2_SHAPE_MTL_VFMT_SHORT2_NORMALIZED,   NVMTL_G2_VBO_FMT_R16G16_SNORM, 4u },
        { NVMTL_G2_SHAPE_MTL_VFMT_SHORT3_NORMALIZED,   NVMTL_G2_VBO_FMT_R16G16B16_SNORM, 6u },
        { NVMTL_G2_SHAPE_MTL_VFMT_SHORT4_NORMALIZED,   NVMTL_G2_VBO_FMT_R16G16B16A16_SNORM, 8u },
        { NVMTL_G2_SHAPE_MTL_VFMT_HALF2,               NVMTL_G2_VBO_FMT_R16G16_FLOAT, 4u },
        { NVMTL_G2_SHAPE_MTL_VFMT_HALF3,               NVMTL_G2_VBO_FMT_R16G16B16_FLOAT, 6u },
        { NVMTL_G2_SHAPE_MTL_VFMT_HALF4,               NVMTL_G2_VBO_FMT_R16G16B16A16_FLOAT, 8u },
        { NVMTL_G2_SHAPE_MTL_VFMT_FLOAT,               NVMTL_G2_VBO_FMT_R32_FLOAT, 4u },
        { NVMTL_G2_SHAPE_MTL_VFMT_FLOAT2,              NVMTL_G2_VBO_FMT_R32G32_FLOAT, 8u },
        { NVMTL_G2_SHAPE_MTL_VFMT_FLOAT3,              NVMTL_G2_VBO_FMT_R32G32B32_FLOAT, 12u },
        { NVMTL_G2_SHAPE_MTL_VFMT_FLOAT4,              NVMTL_G2_VBO_FMT_R32G32B32A32_FLOAT, 16u },
        { NVMTL_G2_SHAPE_MTL_VFMT_INT,                 NVMTL_G2_VBO_FMT_R32_SINT, 4u },
        { NVMTL_G2_SHAPE_MTL_VFMT_INT2,                NVMTL_G2_VBO_FMT_R32G32_SINT, 8u },
        { NVMTL_G2_SHAPE_MTL_VFMT_INT3,                NVMTL_G2_VBO_FMT_R32G32B32_SINT, 12u },
        { NVMTL_G2_SHAPE_MTL_VFMT_INT4,                NVMTL_G2_VBO_FMT_R32G32B32A32_SINT, 16u },
        { NVMTL_G2_SHAPE_MTL_VFMT_UINT,                NVMTL_G2_VBO_FMT_R32_UINT, 4u },
        { NVMTL_G2_SHAPE_MTL_VFMT_UINT2,               NVMTL_G2_VBO_FMT_R32G32_UINT, 8u },
        { NVMTL_G2_SHAPE_MTL_VFMT_UINT3,               NVMTL_G2_VBO_FMT_R32G32B32_UINT, 12u },
        { NVMTL_G2_SHAPE_MTL_VFMT_UINT4,               NVMTL_G2_VBO_FMT_R32G32B32A32_UINT, 16u },
    };
    nvmtl_g2_metal_pipeline_desc m;
    nvmtl_g2_air_metadata a;
    nvmtl_g2_pipeline_shape s;

    air_default(&a);
    for (size_t i = 0u; i < sizeof k_vfmt / sizeof k_vfmt[0]; i++) {
        metal_default(&m);
        m.has_vertex_descriptor = 1u;
        m.vertex_layout_count = 1u;
        m.vertex_layouts[5].present = 1u;
        m.vertex_layouts[5].stride_bytes = 64u;
        m.vertex_layouts[5].step_function = NVMTL_G2_SHAPE_MTL_VSTEP_PER_VERTEX;
        m.vertex_layouts[5].step_rate = 1u;
        m.vertex_attr_count = 1u;
        m.vertex_attrs[0].attribute_index = 3u;
        m.vertex_attrs[0].buffer_index = 5u;
        m.vertex_attrs[0].format = k_vfmt[i].raw;
        m.vertex_attrs[0].offset_bytes = 0u;
        expect_ok(&m, &a, "vertex format parity", &s);
        CHECK(s.has_vertex_descriptor == 1u && s.vertex_attr_count == 1u &&
              s.vertex_layout_count == 1u,
              "vfmt %zu shape present", i);
        CHECK(s.vertex_attrs[0].vbo_format == (uint32_t)k_vfmt[i].g2 &&
              s.vertex_attrs[0].elem_bytes == k_vfmt[i].elem,
              "vfmt %zu raw=%u -> vbo=%u elem=%u", i, k_vfmt[i].raw,
              s.vertex_attrs[0].vbo_format, s.vertex_attrs[0].elem_bytes);
        CHECK(s.vertex_attrs[0].location == 3u &&
              s.vertex_attrs[0].metal_buffer_index == 5u &&
              s.vertex_attrs[0].slot == 0u,
              "vfmt attr mapping parity");
        CHECK(s.vertex_layouts[0].metal_buffer_index == 5u &&
              s.vertex_layouts[0].slot == 0u &&
              s.vertex_layouts[0].stride_bytes == 64u,
              "vfmt layout compact mapping parity");
        CHECK(s.metal_slot[5] == 0u && s.metal_slot[0] == 1u &&
              s.metal_slot[1] == NVMTL_G2_SHAPE_INVALID_SLOT,
              "compact slots include attr slot then VS buffer binding");
    }

    /* Sparse union: attrs metal 5 and 2 map to compact slots 0/1, then VS bindings metal 5 (already)
     * and metal 9 -> slot 2; layout metal 7 is present but unreferenced and skipped; output layouts
     * are emitted in ascending Metal buffer index order (metal 2 slot 1, metal 5 slot 0). */
    metal_default(&m);
    air_default(&a);
    a.vs.n_buffers = 2u;
    a.vs.has_buffer_bindings = 1u;
    a.vs.buffer_binding[0] = 5u;
    a.vs.buffer_binding[1] = 9u;
    a.vs.buffer_unused_mask = 0u;
    a.vs.user_sgprs = 8u; /* 2*2 + 4 attr-ring */
    a.vs.attr_ring_sgpr_offset = 4u;
    a.vs.rsrc2 = 0xCu;
    a.vs.scratch_bytes_per_wave = 0u;
    m.has_vertex_descriptor = 1u;
    m.vertex_layout_count = 3u;
    for (uint32_t idx = 0u; idx < 3u; idx++) {
        const uint32_t l = (idx == 0u) ? 5u : (idx == 1u ? 2u : 7u);
        m.vertex_layouts[l].present = 1u;
        m.vertex_layouts[l].stride_bytes = 32u;
        m.vertex_layouts[l].step_function = NVMTL_G2_SHAPE_MTL_VSTEP_PER_VERTEX;
        m.vertex_layouts[l].step_rate = 1u;
    }
    m.vertex_attr_count = 2u;
    m.vertex_attrs[0].attribute_index = 0u;
    m.vertex_attrs[0].buffer_index = 5u;
    m.vertex_attrs[0].format = NVMTL_G2_SHAPE_MTL_VFMT_FLOAT4;
    m.vertex_attrs[1].attribute_index = 1u;
    m.vertex_attrs[1].buffer_index = 2u;
    m.vertex_attrs[1].format = NVMTL_G2_SHAPE_MTL_VFMT_FLOAT4;
    expect_ok(&m, &a, "sparse compact slot union", &s);
    CHECK(s.vertex_attr_count == 2u && s.vertex_attrs[0].slot == 0u &&
          s.vertex_attrs[1].slot == 1u, "sparse attr compact slots");
    CHECK(s.vertex_layout_count == 2u &&
          s.vertex_layouts[0].metal_buffer_index == 2u && s.vertex_layouts[0].slot == 1u &&
          s.vertex_layouts[1].metal_buffer_index == 5u && s.vertex_layouts[1].slot == 0u,
          "sparse active layouts emit ascending Metal index");
    CHECK(s.metal_slot[2] == 1u && s.metal_slot[5] == 0u &&
          s.metal_slot[9] == 2u && s.metal_slot[7] == NVMTL_G2_SHAPE_INVALID_SLOT,
          "sparse metal slot map union with VS bindings");

    /* Unused VS buffer slot does not reserve a compact slot. */
    metal_default(&m);
    air_default(&a);
    a.vs.n_buffers = 2u;
    a.vs.has_buffer_bindings = 1u;
    a.vs.buffer_binding[0] = 5u;
    a.vs.buffer_binding[1] = 9u;
    a.vs.buffer_unused_mask = 1u; /* dense slot 0 -> metal 5 is unused */
    a.vs.user_sgprs = 8u; /* direct layout budget still counts declared buffers */
    a.vs.attr_ring_sgpr_offset = 4u;
    a.vs.rsrc2 = 0xCu;
    a.vs.scratch_bytes_per_wave = 0u;
    m.has_vertex_descriptor = 1u;
    m.vertex_layout_count = 2u;
    m.vertex_layouts[2].present = 1u;
    m.vertex_layouts[2].stride_bytes = 16u;
    m.vertex_layouts[2].step_function = NVMTL_G2_SHAPE_MTL_VSTEP_PER_VERTEX;
    m.vertex_layouts[2].step_rate = 1u;
    m.vertex_layouts[5].present = 1u;
    m.vertex_layouts[5].stride_bytes = 16u;
    m.vertex_layouts[5].step_function = NVMTL_G2_SHAPE_MTL_VSTEP_PER_VERTEX;
    m.vertex_layouts[5].step_rate = 1u;
    m.vertex_attr_count = 1u;
    m.vertex_attrs[0].attribute_index = 0u;
    m.vertex_attrs[0].buffer_index = 2u;
    m.vertex_attrs[0].format = NVMTL_G2_SHAPE_MTL_VFMT_FLOAT4;
    expect_ok(&m, &a, "unused VS binding skipped in compact union", &s);
    CHECK(s.metal_slot[2] == 0u && s.metal_slot[9] == 1u &&
          s.metal_slot[5] == NVMTL_G2_SHAPE_INVALID_SLOT,
          "unused VS binding does not consume compact slot");
    CHECK(s.vertex_layout_count == 1u &&
          s.vertex_layouts[0].metal_buffer_index == 2u && s.vertex_layouts[0].slot == 0u,
          "unreferenced present layout is not emitted as active");

    /* Dynamic stride is accepted; output stride is deferred to encode and offset stays bounded. */
    metal_default(&m);
    air_default(&a);
    m.has_vertex_descriptor = 1u;
    m.vertex_layout_count = 1u;
    m.vertex_layouts[4].present = 1u;
    m.vertex_layouts[4].stride_dynamic = 1u;
    m.vertex_layouts[4].stride_bytes = 0u;
    m.vertex_layouts[4].step_function = NVMTL_G2_SHAPE_MTL_VSTEP_PER_VERTEX;
    m.vertex_layouts[4].step_rate = 1u;
    m.vertex_attr_count = 1u;
    m.vertex_attrs[0].attribute_index = 2u;
    m.vertex_attrs[0].buffer_index = 4u;
    m.vertex_attrs[0].format = NVMTL_G2_SHAPE_MTL_VFMT_FLOAT4;
    m.vertex_attrs[0].offset_bytes = 0u;
    expect_ok(&m, &a, "dynamic stride layout", &s);
    CHECK(s.vertex_layouts[0].stride_dynamic == 1u && s.vertex_layouts[0].stride_bytes == 0u,
          "dynamic stride output parity");

    /* Rejection matrix for vertex descriptors. */
    metal_default(&m); air_default(&a);
    m.has_vertex_descriptor = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                  NVMTL_G2_SHAPE_REASON_VERTEX_DESC, "vdesc without attributes");
    metal_default(&m); air_default(&a);
    m.vertex_layouts[0].present = 1u;
    m.vertex_layouts[0].stride_bytes = 32u;
    m.vertex_layouts[0].step_function = NVMTL_G2_SHAPE_MTL_VSTEP_PER_VERTEX;
    m.vertex_layouts[0].step_rate = 1u;
    m.vertex_layout_count = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                  NVMTL_G2_SHAPE_REASON_VERTEX_DESC, "layouts without descriptor");

    metal_default(&m); air_default(&a);
    m.has_vertex_descriptor = 1u;
    m.vertex_layouts[0].present = 1u;
    m.vertex_layouts[0].stride_bytes = 32u;
    m.vertex_layouts[0].step_function = NVMTL_G2_SHAPE_MTL_VSTEP_PER_VERTEX;
    m.vertex_layouts[0].step_rate = 1u;
    m.vertex_layout_count = 1u;
    m.vertex_attr_count = 1u;
    m.vertex_attrs[0].attribute_index = 0u;
    m.vertex_attrs[0].buffer_index = 0u;
    m.vertex_attrs[0].format = NVMTL_G2_SHAPE_MTL_VFMT_FLOAT4;
    m.vertex_attrs[0].offset_bytes = 16u; /* elem 16 => 16+16 > 32? equals 32 ok; use 20 to fail */
    m.vertex_attrs[0].offset_bytes = 20u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                  NVMTL_G2_SHAPE_REASON_VERTEX_DESC, "attr offset exceeds stride");
    m.vertex_attrs[0].offset_bytes = 0u;
    m.vertex_attrs[0].format = 4u; /* unsupported MTLVertexFormat */
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                  NVMTL_G2_SHAPE_REASON_VERTEX_DESC, "unsupported vertex format");
    m.vertex_attrs[0].format = NVMTL_G2_SHAPE_MTL_VFMT_FLOAT4;
    m.vertex_attrs[0].buffer_index = 3u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                  NVMTL_G2_SHAPE_REASON_VERTEX_DESC, "attr layout undeclared");
    m.vertex_attrs[0].buffer_index = 0u;
    m.vertex_attrs[0].attribute_index = 32u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                  NVMTL_G2_SHAPE_REASON_VERTEX_DESC, "attr location out of range");
    m.vertex_attrs[0].attribute_index = 0u;
    m.vertex_attr_count = 2u;
    m.vertex_attrs[1] = m.vertex_attrs[0];
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                  NVMTL_G2_SHAPE_REASON_VERTEX_DESC, "duplicate attr location");
    m.vertex_attr_count = 1u;
    m.vertex_layouts[0].stride_bytes = 0u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                  NVMTL_G2_SHAPE_REASON_VERTEX_DESC, "zero static stride");
    m.vertex_layouts[0].stride_bytes = 0x4000u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                  NVMTL_G2_SHAPE_REASON_VERTEX_DESC, "oversized static stride");
    m.vertex_layouts[0].stride_bytes = 32u;
    m.vertex_layouts[0].step_function = 3u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                  NVMTL_G2_SHAPE_REASON_VERTEX_DESC, "invalid step function");
    m.vertex_layouts[0].step_function = NVMTL_G2_SHAPE_MTL_VSTEP_PER_VERTEX;
    m.vertex_layouts[0].step_rate = 2u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                  NVMTL_G2_SHAPE_REASON_VERTEX_DESC, "invalid step rate");
    m.vertex_layouts[0].step_rate = 1u;
    m.vertex_layout_count = 2u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                  NVMTL_G2_SHAPE_REASON_VERTEX_DESC, "layout count mismatch");
    m.vertex_layout_count = 1u;
    m.vertex_layouts[0].present = 2u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                  NVMTL_G2_SHAPE_REASON_MALFORMED, "non-boolean layout present");
    m.vertex_layouts[0].present = 1u;
    m.vertex_attr_count = 9u;
    for (uint32_t a_i = 0u; a_i < 9u; a_i++) {
        m.vertex_attrs[a_i].attribute_index = a_i;
        m.vertex_attrs[a_i].buffer_index = 0u;
        m.vertex_attrs[a_i].format = NVMTL_G2_SHAPE_MTL_VFMT_FLOAT4;
        m.vertex_attrs[a_i].offset_bytes = 0u;
    }
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                  NVMTL_G2_SHAPE_REASON_VERTEX_DESC, "attr count exceeds 8");

    /* Eight attrs + one extra VS binding = 9 distinct compact slots -> refuse. */
    metal_default(&m); air_default(&a);
    m.has_vertex_descriptor = 1u;
    m.vertex_layout_count = 8u;
    for (uint32_t k = 0u; k < 8u; k++) {
        m.vertex_layouts[k].present = 1u;
        m.vertex_layouts[k].stride_bytes = 16u;
        m.vertex_layouts[k].step_function = NVMTL_G2_SHAPE_MTL_VSTEP_PER_VERTEX;
        m.vertex_layouts[k].step_rate = 1u;
    }
    m.vertex_attr_count = 8u;
    for (uint32_t k = 0u; k < 8u; k++) {
        m.vertex_attrs[k].attribute_index = k;
        m.vertex_attrs[k].buffer_index = k;
        m.vertex_attrs[k].format = NVMTL_G2_SHAPE_MTL_VFMT_FLOAT4;
        m.vertex_attrs[k].offset_bytes = 0u;
    }
    a.vs.buffer_binding[0] = 8u; /* ninth distinct Metal index */
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                  NVMTL_G2_SHAPE_REASON_VERTEX_DESC, "more than 8 compact slots");
}

static void test_shader_metadata_rejections(void)
{
    nvmtl_g2_metal_pipeline_desc m;
    nvmtl_g2_air_metadata a;

    metal_default(&m);
    air_default(&a);
    expect_reject(&m, NULL, NVMTL_G2_SHAPE_REJECT_NULL_PASS,
                  NVMTL_G2_SHAPE_REASON_NULL_ARG, "null AIR metadata");
    expect_reject(NULL, &a, NVMTL_G2_SHAPE_REJECT_NULL_PASS,
                  NVMTL_G2_SHAPE_REASON_NULL_ARG, "null Metal descriptor");

    /* Stage / Wave32 / ABI / SGPR budget. */
    metal_default(&m); air_default(&a); a.vs.stage = NVMTL_G2_SHAPE_STAGE_FRAGMENT;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "VS stage mismatch");
    metal_default(&m); air_default(&a); a.ps.stage = NVMTL_G2_SHAPE_STAGE_VERTEX;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "PS stage mismatch");
    metal_default(&m); air_default(&a); a.vs.wave_size = 16u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "VS Wave16");
    metal_default(&m); air_default(&a); a.ps.wave_size = 64u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "PS Wave64");
    metal_default(&m); air_default(&a); a.vs.user_sgprs = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "VS user_sgprs=1");
    metal_default(&m); air_default(&a); a.vs.user_sgprs = 8u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "VS user_sgprs mismatch");
    metal_default(&m); air_default(&a); a.vs.user_sgprs = 17u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "VS user_sgprs >16");
    metal_default(&m); air_default(&a); a.vs.n_scalars = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "VS scalars non-zero");
    metal_default(&m); air_default(&a); a.vs.arg_abi = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "VS arg table ABI");
    metal_default(&m); air_default(&a); a.vs.n_buffers = 9u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "VS buffers >8");
    metal_default(&m); air_default(&a); a.ps.user_sgprs = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "PS user_sgprs=1");

    /* Sparse buffer binding map validation. */
    metal_default(&m); air_default(&a); a.vs.has_buffer_bindings = 2u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                  NVMTL_G2_SHAPE_REASON_MALFORMED, "has_buffer_bindings non-boolean");
    metal_default(&m); air_default(&a); a.vs.buffer_unused_mask = 2u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_BUFFER_BINDING,
                  NVMTL_G2_SHAPE_REASON_BUFFER_BINDING, "unused mask beyond buffers");
    metal_default(&m); air_default(&a);
    a.vs.n_buffers = 2u; a.vs.buffer_binding[0] = 0u; a.vs.buffer_binding[1] = 0u;
    a.vs.user_sgprs = 8u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_BUFFER_BINDING,
                  NVMTL_G2_SHAPE_REASON_BUFFER_BINDING, "duplicate Metal binding index");
    metal_default(&m); air_default(&a); a.vs.buffer_binding[0] = 31u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_BUFFER_BINDING,
                  NVMTL_G2_SHAPE_REASON_BUFFER_BINDING, "out-of-range Metal binding index");
    metal_default(&m); air_default(&a); a.vs.has_buffer_bindings = 0u; a.vs.buffer_unused_mask = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_BUFFER_BINDING,
                  NVMTL_G2_SHAPE_REASON_BUFFER_BINDING, "unused mask without binding map");

    /* VS attributes / attr-ring / pos-format / textures. */
    metal_default(&m); air_default(&a); a.vs.has_textures = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_TEXTURE_DESC,
                  NVMTL_G2_SHAPE_REASON_TEXTURE_DESC, "VS textures unsupported");
    metal_default(&m); air_default(&a); a.vs.n_textures = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_TEXTURE_DESC,
                  NVMTL_G2_SHAPE_REASON_TEXTURE_DESC, "VS texture count unsupported");
    metal_default(&m); air_default(&a); a.vs.vs_param_exports = 33u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "VS param exports >32");
    metal_default(&m); air_default(&a); a.vs.vs_has_attr_ring = 0u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "VS exports without attr ring");
    metal_default(&m); air_default(&a); a.vs.vs_has_attr_ring = 2u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                  NVMTL_G2_SHAPE_REASON_MALFORMED, "VS attr ring non-boolean");
    metal_default(&m); air_default(&a); a.vs.attr_ring_sgpr_offset = 4u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "VS attr ring offset mismatch");
    metal_default(&m); air_default(&a);
    a.vs.vs_param_exports = 0u; a.vs.vs_has_attr_ring = 1u; a.vs.attr_ring_sgpr_offset = 2u;
    a.vs.user_sgprs = 2u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "VS attr ring without exports");
    metal_default(&m); air_default(&a); a.vs.spi_shader_pos_format = 0xF0u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "VS POS0 export zero");
    metal_default(&m); air_default(&a);
    a.vs.spi_shader_pos_format = 0x4u;
    a.vs.pa_cl_vs_out_cntl = NVMTL_G2_SHAPE_PA_CL_VS_OUT_USE_VTX_POINT_SIZE;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "USE_VTX_POINT_SIZE without POS1");
    metal_default(&m); air_default(&a);
    a.vs.spi_shader_pos_format = 0x44u;
    a.vs.pa_cl_vs_out_cntl = NVMTL_G2_SHAPE_PA_CL_VS_OUT_USE_VTX_POINT_SIZE;
    {
        nvmtl_g2_pipeline_shape s;
        expect_ok(&m, &a, "USE_VTX_POINT_SIZE with POS1", &s);
        CHECK(s.vs.spi_shader_pos_format == 0x44u, "POS1 export preserved");
    }

    /* Scratch metadata consistency. */
    metal_default(&m); air_default(&a); a.vs.scratch_bytes_per_wave = 0u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "VS scratch enabled with zero bytes");
    metal_default(&m); air_default(&a); a.vs.rsrc2 = 0x0Cu;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "VS scratch disabled with non-zero bytes");
    metal_default(&m); air_default(&a); a.vs.scratch_bytes_per_wave = 300u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "VS scratch not 256B aligned");
    metal_default(&m); air_default(&a);
    a.vs.scratch_bytes_per_wave = 2304u; /* 9 * 256, runtime test shape */
    {
        nvmtl_g2_pipeline_shape s;
        expect_ok(&m, &a, "VS scratch 2304", &s);
        CHECK(s.vs.scratch_bytes_per_wave == 2304u && s.scratch_bytes_per_wave == 2304u,
              "2304 scratch parity");
    }

    /* PS SPI invariants / baryc / PS_W32_EN / DB_SHADER_CONTROL. */
    static const uint32_t k_bad_ps_inputs[] = { 0x00000F00u, 0x00001000u, 0x00000880u };
    for (size_t i = 0u; i < sizeof k_bad_ps_inputs / sizeof k_bad_ps_inputs[0]; i++) {
        metal_default(&m); air_default(&a);
        a.ps.spi_ps_input_ena = k_bad_ps_inputs[i];
        a.ps.spi_ps_input_addr = k_bad_ps_inputs[i];
        expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                      NVMTL_G2_SHAPE_REASON_SHADER_META, "PS SPI input invalid");
    }
    metal_default(&m); air_default(&a); a.ps.spi_ps_input_addr = 0x00000F00u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "PS SPI addr invalid");
    static const uint32_t k_bad_baryc[] = { 0x00010000u, 0x00030000u, 0x00120000u, 0x00000000u };
    for (size_t i = 0u; i < sizeof k_bad_baryc / sizeof k_bad_baryc[0]; i++) {
        metal_default(&m); air_default(&a);
        a.ps.spi_baryc_cntl = k_bad_baryc[i];
        expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                      NVMTL_G2_SHAPE_REASON_SHADER_META, "PS BARYC invalid");
    }
    metal_default(&m); air_default(&a);
    a.ps.spi_ps_input_ena = 0x00000F02u;
    a.ps.spi_ps_input_addr = 0x00000F02u;
    a.ps.spi_baryc_cntl = 0x00000000u; /* CENTER allowed with POS_FLOAT_ENA (rounded_rect_ps parity) */
    {
        nvmtl_g2_pipeline_shape s;
        expect_ok(&m, &a, "PS baryc CENTER with POS_FLOAT_ENA", &s);
        CHECK(s.ps.spi_baryc_cntl == 0u, "CENTER baryc preserved");
    }
    metal_default(&m); air_default(&a); a.ps.spi_ps_in_control = 0x00000001u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "PS missing PS_W32_EN");
    metal_default(&m); air_default(&a); a.ps.spi_shader_col_format = 0u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "PS col format low nibble zero");
    metal_default(&m); air_default(&a); a.ps.cb_shader_mask = 0u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "PS cb mask low nibble zero");
    metal_default(&m); air_default(&a); a.ps.spi_ps_input_cntl_count = 17u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "PS input cntl count >16");
    metal_default(&m); air_default(&a); a.ps.has_discard = 2u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "PS has_discard non-boolean");
    metal_default(&m); air_default(&a); a.ps.db_shader_control = 0u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "PS DB_SHADER_CONTROL zero");
    metal_default(&m); air_default(&a); a.ps.db_shader_control = 0x20u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "PS DB_SHADER_CONTROL wrong Z_ORDER");
    metal_default(&m); air_default(&a); a.ps.db_shader_control = 0x50u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "PS KILL_ENABLE without discard");
    metal_default(&m); air_default(&a); a.ps.has_discard = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "PS discard without KILL_ENABLE");
    metal_default(&m); air_default(&a);
    a.ps.has_discard = 1u; a.ps.db_shader_control = 0x50u;
    {
        nvmtl_g2_pipeline_shape s;
        expect_ok(&m, &a, "PS discard with KILL_ENABLE", &s);
        CHECK(s.ps.has_discard == 1u && s.ps.db_shader_control == 0x50u, "discard parity");
    }

    /* PS texture contract (including valid 8+8 slot maximum). */
    metal_default(&m); air_default(&a); a.ps.has_textures = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_TEXTURE_DESC,
                  NVMTL_G2_SHAPE_REASON_TEXTURE_DESC, "PS textures without counts");
    metal_default(&m); air_default(&a); a.ps.has_textures = 2u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                  NVMTL_G2_SHAPE_REASON_MALFORMED, "PS has_textures non-boolean");
    metal_default(&m); air_default(&a);
    a.ps.has_textures = 1u; a.ps.n_textures = 1u; a.ps.n_samplers = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "PS textured user SGPRs missing");
    a.ps.user_sgprs = 2u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "PS textured desc table offset missing");
    a.ps.desc_table_sgpr_offset = 0u;
    {
        nvmtl_g2_pipeline_shape s;
        expect_ok(&m, &a, "PS textured valid", &s);
        CHECK(s.ps.has_textures == 1u && s.ps.n_textures == 1u && s.ps.desc_table_sgpr_offset == 0u,
              "textured PS shape parity");
    }
    metal_default(&m); air_default(&a);
    a.ps.has_textures = 1u; a.ps.n_textures = 9u; a.ps.n_samplers = 0u;
    a.ps.user_sgprs = 2u; a.ps.desc_table_sgpr_offset = 0u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_TEXTURE_DESC,
                  NVMTL_G2_SHAPE_REASON_TEXTURE_DESC, "PS textures >8");
    metal_default(&m); air_default(&a);
    a.ps.has_textures = 1u; a.ps.n_textures = 8u; a.ps.n_samplers = 8u;
    a.ps.user_sgprs = 2u; a.ps.desc_table_sgpr_offset = 0u;
    {
        nvmtl_g2_pipeline_shape s;
        expect_ok(&m, &a, "PS textured 8T+8S", &s);
        CHECK(s.ps.n_textures == 8u && s.ps.n_samplers == 8u, "8+8 texture slots parity");
    }
    metal_default(&m); air_default(&a);
    a.ps.n_textures = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_TEXTURE_DESC,
                  NVMTL_G2_SHAPE_REASON_TEXTURE_DESC, "PS counts without has_textures");

    /* MRT shader output parity. */
    metal_default(&m); air_default(&a);
    a.ps.spi_shader_col_format = 0x44u; a.ps.cb_shader_mask = 0xFFu;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "single RT with MRT2 PS metadata");
    metal_default(&m); air_default(&a);
    m.color_attachment_count = 2u;
    m.color_pixel_format[1] = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    m.color_write_mask[1] = 0xFu;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "MRT2 with single-RT PS metadata");
    air_ps_stage3_mrt2(&a.ps); a.ps.cb_shader_mask = 0xFu;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "MRT2 with partial cb mask");
    m.color_attachment_count = 3u;
    m.color_pixel_format[2] = NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    m.color_write_mask[2] = 0xFu;
    air_ps_mrt4(&a.ps);
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "MRT3 with MRT4 PS metadata");

    /* Pipeline-level unsupported features / MSAA / MRT count / raster. */
    metal_default(&m); air_default(&a); m.has_tessellation = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_UNSUPPORTED_STAGE,
                  NVMTL_G2_SHAPE_REASON_UNSUPPORTED_STAGE, "tessellation stage");
    metal_default(&m); air_default(&a); m.has_fbfetch = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_PIPELINE_FEATURE,
                  NVMTL_G2_SHAPE_REASON_PIPELINE_FEATURE, "framebuffer fetch");
    metal_default(&m); air_default(&a); m.has_storage_write = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_PIPELINE_FEATURE,
                  NVMTL_G2_SHAPE_REASON_PIPELINE_FEATURE, "storage write");
    metal_default(&m); air_default(&a); m.has_depth_bias = 1u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_PIPELINE_FEATURE,
                  NVMTL_G2_SHAPE_REASON_PIPELINE_FEATURE, "depth bias");
    static const uint32_t k_msaa[] = { 2u, 4u, 8u };
    for (size_t i = 0u; i < sizeof k_msaa / sizeof k_msaa[0]; i++) {
        metal_default(&m); air_default(&a); m.sample_count = k_msaa[i];
        expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED,
                      NVMTL_G2_SHAPE_REASON_MSAA_UNSUPPORTED, "MSAA sample count refused");
    }
    metal_default(&m); air_default(&a); m.color_attachment_count = 0u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_MRT_COUNT,
                  NVMTL_G2_SHAPE_REASON_MRT_COUNT, "zero color targets");
    metal_default(&m); air_default(&a); m.color_attachment_count = 5u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_MRT_COUNT,
                  NVMTL_G2_SHAPE_REASON_MRT_COUNT, "five color targets");
    metal_default(&m); air_default(&a); m.cull_mode = 3u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER,
                  NVMTL_G2_SHAPE_REASON_RASTER, "invalid cull mode");
    metal_default(&m); air_default(&a); m.front_face_winding = 2u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER,
                  NVMTL_G2_SHAPE_REASON_RASTER, "invalid winding");
    metal_default(&m); air_default(&a); m.line_fill = 2u;
    expect_reject(&m, &a, NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER,
                  NVMTL_G2_SHAPE_REASON_RASTER, "invalid line_fill");
}

static void test_backend_boundary(void)
{
    nvmtl_g2_metal_pipeline_desc m;
    nvmtl_g2_air_metadata a;
    nvmtl_g2_pipeline_shape shape;
    char err[160];
    metal_default(&m);
    air_default(&a);

    nvmtl_g2_backend_ops ops;
    mock_backend mock;
    memset(&mock, 0, sizeof mock);
    mock_ops_init(&ops, &mock, "boundary-mock");
    CHECK(nvmtl_g2_backend_ops_check(&ops, err, sizeof err) == NVMTL_G2_BACKEND_OK,
          "valid ops table accepted: %s", err);

    nvmtl_g2_backend_ops bad = ops;
    bad.abi_version = 0u;
    CHECK(nvmtl_g2_backend_ops_check(&bad, err, sizeof err) == NVMTL_G2_BACKEND_ERR_OPS,
          "bad ABI rejected");
    bad = ops; bad.struct_size = (uint32_t)sizeof ops - 4u;
    CHECK(nvmtl_g2_backend_ops_check(&bad, err, sizeof err) == NVMTL_G2_BACKEND_ERR_OPS,
          "bad struct_size rejected");
    bad = ops; bad.commit_pipeline_shape = NULL;
    CHECK(nvmtl_g2_backend_ops_check(&bad, err, sizeof err) == NVMTL_G2_BACKEND_ERR_OPS,
          "null callback rejected");
    bad = ops; bad.reserved[2] = 1u;
    CHECK(nvmtl_g2_backend_ops_check(&bad, err, sizeof err) == NVMTL_G2_BACKEND_ERR_OPS,
          "non-zero reserved word rejected");
    CHECK(nvmtl_g2_backend_ops_check(NULL, err, sizeof err) == NVMTL_G2_BACKEND_ERR_ARG,
          "null ops rejected");
    CHECK(mock.calls == 0, "ops checks never invoke callback");

    /* Invalid ops: no callback, and stale output is invalidated with a BACKEND_OPS diagnostic. */
    memset(&shape, 0xA5, sizeof shape);
    bad = ops; bad.abi_version = 99u;
    CHECK(nvmtl_g2_backend_build_and_commit(&bad, &m, &a, &shape, err, sizeof err) ==
          NVMTL_G2_BACKEND_ERR_OPS, "build_and_commit rejects bad ops");
    CHECK(mock.calls == 0, "bad ops callback count remains zero");
    CHECK(shape.eligible == 0u &&
          shape.reject_mask == NVMTL_G2_SHAPE_REJECT_BACKEND_OPS &&
          shape.reason == NVMTL_G2_SHAPE_REASON_BACKEND_OPS &&
          shape.abi_version == NVMTL_G2_PIPELINE_SHAPE_ABI_VERSION &&
          shape.struct_size == (uint32_t)sizeof shape &&
          shape.error[0] != '\0' && strcmp(err, shape.error) == 0,
          "invalid ops invalidates stale output with BACKEND_OPS diagnostics");
    CHECK(shape.metal_slot[0] == NVMTL_G2_SHAPE_INVALID_SLOT &&
          shape.sample_count == 0u && shape.color_target_count == 0u,
          "invalidated output is cleared (not a stale eligible snapshot)");

    /* Invalid ops with null output still reports the ops status with a diagnostic. */
    CHECK(nvmtl_g2_backend_build_and_commit(&bad, &m, &a, NULL, err, sizeof err) ==
          NVMTL_G2_BACKEND_ERR_OPS && err[0] != '\0',
          "invalid ops with null output reports ERR_OPS");

    /* Direct builder null output fails with diagnostic and no callback. */
    CHECK(nvmtl_g2_pipeline_shape_build(&m, &a, NULL, err, sizeof err) == -1 &&
          err[0] != '\0', "builder rejects null output with diagnostic");

    m.sample_count = 4u;
    CHECK(nvmtl_g2_pipeline_shape_build(&m, &a, &shape, err, sizeof err) == -1 &&
          shape.eligible == 0u &&
          (shape.reject_mask & NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED) != 0u,
          "direct builder rejects 4x MSAA");
    metal_default(&m);

    /* Valid commit: callback receives a fresh stack-local shape, never caller output memory. */
    CHECK(nvmtl_g2_backend_build_and_commit(&ops, &m, &a, &shape, err, sizeof err) ==
          NVMTL_G2_BACKEND_OK && mock.calls == 1,
          "valid commit invoked callback once");
    CHECK(mock.last_ptr != (const void *)&shape &&
          mock.last.eligible == 1u && mock.last.sample_count == 1u &&
          shape.eligible == 1u && shape.sample_count == 1u && err[0] == '\0',
          "valid commit fresh local shape parity and diagnostic snapshot");

    /* Mutating the caller-owned output cannot be handed to the backend: a fresh commit rebuilds. */
    shape.sample_count = 4u;
    shape.eligible = 2u;
    shape.vs.wave_size = 16u;
    mock_backend fresh_mock;
    memset(&fresh_mock, 0, sizeof fresh_mock);
    nvmtl_g2_backend_ops fresh_ops;
    mock_ops_init(&fresh_ops, &fresh_mock, "fresh-mock");
    CHECK(nvmtl_g2_backend_build_and_commit(&fresh_ops, &m, &a, &shape, err, sizeof err) ==
          NVMTL_G2_BACKEND_OK && fresh_mock.calls == 1,
          "fresh checked local shape rebuilt despite mutated caller output");
    CHECK(fresh_mock.last_ptr != (const void *)&shape &&
          fresh_mock.last.eligible == 1u && fresh_mock.last.sample_count == 1u &&
          fresh_mock.last.vs.wave_size == 32u &&
          shape.eligible == 1u && shape.sample_count == 1u && shape.vs.wave_size == 32u,
          "callback and output both contain fresh shape, not mutated stale fields");

    /* Reused successful output + invalid 4x MSAA input: zero callbacks and rejected output. */
    CHECK(shape.eligible == 1u, "precondition reused output previously eligible");
    m.sample_count = 4u;
    mock_backend msaa_mock;
    memset(&msaa_mock, 0, sizeof msaa_mock);
    nvmtl_g2_backend_ops msaa_ops;
    mock_ops_init(&msaa_ops, &msaa_mock, "msaa-reuse-mock");
    CHECK(nvmtl_g2_backend_build_and_commit(&msaa_ops, &m, &a, &shape, err, sizeof err) ==
          NVMTL_G2_BACKEND_ERR_REJECTED, "reused output + 4x MSAA input rejected");
    CHECK(msaa_mock.calls == 0, "4x MSAA input never invokes callback");
    CHECK(shape.eligible == 0u &&
          (shape.reject_mask & NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED) != 0u &&
          shape.reason == NVMTL_G2_SHAPE_REASON_MSAA_UNSUPPORTED &&
          err[0] != '\0' && strcmp(err, shape.error) == 0,
          "reused output replaced with 4x rejection diagnostics");
    metal_default(&m);

    /* Reused successful output + invalid ops: zero callbacks and stale success invalidated. */
    expect_ok(&m, &a, "pre-invalidation valid build", &shape);
    CHECK(shape.eligible == 1u && shape.sample_count == 1u,
          "pre-invalidation output eligible");
    mock_backend badops_mock;
    memset(&badops_mock, 0, sizeof badops_mock);
    nvmtl_g2_backend_ops badops_ops;
    mock_ops_init(&badops_ops, &badops_mock, "badops-reuse-mock");
    badops_ops.abi_version = 98u;
    CHECK(nvmtl_g2_backend_build_and_commit(&badops_ops, &m, &a, &shape, err, sizeof err) ==
          NVMTL_G2_BACKEND_ERR_OPS, "reused output + invalid ops rejected");
    CHECK(badops_mock.calls == 0, "invalid ops never invoke callback on reused output");
    CHECK(shape.eligible == 0u &&
          shape.reject_mask == NVMTL_G2_SHAPE_REJECT_BACKEND_OPS &&
          shape.reason == NVMTL_G2_SHAPE_REASON_BACKEND_OPS &&
          shape.sample_count == 0u && shape.color_target_count == 0u &&
          err[0] != '\0' && strcmp(err, shape.error) == 0,
          "stale successful output invalidated on invalid ops");

    /* Output remains usable for diagnostics on a subsequent valid commit. */
    mock_backend after_mock;
    memset(&after_mock, 0, sizeof after_mock);
    nvmtl_g2_backend_ops after_ops;
    mock_ops_init(&after_ops, &after_mock, "after-invalidation-mock");
    CHECK(nvmtl_g2_backend_build_and_commit(&after_ops, &m, &a, &shape, err, sizeof err) ==
          NVMTL_G2_BACKEND_OK && after_mock.calls == 1 &&
          shape.eligible == 1u && shape.sample_count == 1u && err[0] == '\0',
          "output usable after invalidation and callback fresh");

    /* Callback refusal propagated; fresh output remains a useful diagnostic snapshot. */
    mock_backend denial;
    memset(&denial, 0, sizeof denial);
    denial.rc = 7;
    nvmtl_g2_backend_ops deny_ops;
    mock_ops_init(&deny_ops, &denial, "deny-mock");
    CHECK(nvmtl_g2_backend_build_and_commit(&deny_ops, &m, &a, &shape, err, sizeof err) ==
          NVMTL_G2_BACKEND_ERR_BACKEND, "backend refusal propagated");
    CHECK(denial.calls == 1 && denial.last_ptr != (const void *)&shape &&
          shape.eligible == 1u && shape.sample_count == 1u && err[0] != '\0',
          "backend refusal called once on fresh shape with diagnostic snapshot");

    /* Null out_shape rejected before builder/callback for valid ops. */
    mock_backend null_mock;
    memset(&null_mock, 0, sizeof null_mock);
    nvmtl_g2_backend_ops null_ops;
    mock_ops_init(&null_ops, &null_mock, "null-out-mock");
    CHECK(nvmtl_g2_backend_build_and_commit(&null_ops, &m, &a, NULL, err, sizeof err) ==
          NVMTL_G2_BACKEND_ERR_ARG && null_mock.calls == 0 && err[0] != '\0',
          "null shape output rejected before callback");
    CHECK(strcmp(nvmtl_g2_backend_status_name(NVMTL_G2_BACKEND_ERR_REJECTED),
                 "pipeline shape rejected") == 0, "backend status name parity");
}

int main(void)
{
    test_real_stage3_shapes();
    test_color_blend_parity();
    test_depth_stencil_parity();
    test_vertex_desc_parity();
    test_shader_metadata_rejections();
    test_backend_boundary();
    printf("Item304 stage 3A: %d checks, %d failures\n", g_checks, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
