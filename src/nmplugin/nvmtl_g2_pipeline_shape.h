/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_g2_pipeline_shape.h - Item 304 stage 3A: isolated pure-C pipeline-shape
 * contract and checked builder for Native Render G2 (GFX11 gfx1103).
 *
 * This header is the backend-neutral representation of a normalized Metal
 * render pipeline plus its Graphics ABI v2 AIR metadata. It is intentionally
 * self-contained: C11 standard headers only, no Vulkan, SPIR-V, LLVM, RADV,
 * translator, IOKit or Metal includes and no runtime/global state.
 *
 * Stage 3A scope:
 *   - Normalized Metal values in this header mirror the raw MTL* values the
 *     Objective-C capture layer records in nvmtl_native_render_g2_runtime.h
 *     (pixel formats, vertex formats, compare/stencil/blend enums, step
 *     functions, sample counts). Numeric parity is pinned by the stage 3A
 *     CPU test against the existing G2 headers.
 *   - The builder nvmtl_g2_pipeline_shape_build() validates the descriptor and
 *     AIR metadata fail-closed and produces a complete G2 shape snapshot:
 *       * color targets (1..4, 1x only; 4x/2x/8x MSAA refused),
 *       * G2 color/depth formats and write-mask bit order,
 *       * normalized depth/stencil and raster state,
 *       * vertex-attribute/layout validation and compact G2 slot mapping,
 *       * VS/PS AIR metadata invariants (Wave32, direct layout, user-SGPR
 *         budget, attr ring/scratch/Set-0 table, SPI_PS_INPUT/BARYC/col-format
 *         and DB_SHADER_CONTROL parity).
 *     Unsupported or malformed input is rejected before any backend call with
 *     an explicit reject bit and reason code.
 *   - There is no runtime caller yet. No existing runtime/AIR/build/CI/gate
 *     file includes or references this contract.
 *
 * Fail-closed policy is unchanged from the existing G2 runtime/core contracts:
 *   - 4x MSAA and any non-1 sample count are refused (NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED).
 *   - Combined depth/stencil formats are refused unless split into separate planes.
 *   - Dual-source blend factors (raw 15..18) and unsupported blend ops fail closed.
 *   - Native render G2 remains default-OFF; this contract never enables a gate.
 */
#ifndef NVMTL_G2_PIPELINE_SHAPE_H
#define NVMTL_G2_PIPELINE_SHAPE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_G2_PIPELINE_SHAPE_ABI_VERSION 1u

/* Bounds mirror the existing G2 runtime/core contracts. */
#define NVMTL_G2_SHAPE_MAX_COLOR_TARGETS     4u
#define NVMTL_G2_SHAPE_MAX_VERTEX_ATTRS      16u
#define NVMTL_G2_SHAPE_MAX_ACTIVE_ATTRS      8u  /* nvmtl_g2_classify_pass: attr_count <= NVMTL_G2_MAX_VBOS */
#define NVMTL_G2_SHAPE_MAX_VERTEX_LAYOUTS    31u /* Metal bufferIndex 0..30 */
#define NVMTL_G2_SHAPE_MAX_VBO_SLOTS         8u
#define NVMTL_G2_SHAPE_MAX_PS_INPUT_CNTL     16u
#define NVMTL_G2_SHAPE_MAX_BUFFERS           8u
#define NVMTL_G2_SHAPE_MAX_FRAG_TEXTURES     8u
#define NVMTL_G2_SHAPE_MAX_FRAG_SAMPLERS     8u
#define NVMTL_G2_SHAPE_MAX_FRAG_SLOTS \
    (NVMTL_G2_SHAPE_MAX_FRAG_TEXTURES + NVMTL_G2_SHAPE_MAX_FRAG_SAMPLERS)
#define NVMTL_G2_SHAPE_MAX_USER_SGPRS        16u
#define NVMTL_G2_SHAPE_MAX_PARAM_EXPORTS     32u
#define NVMTL_G2_SHAPE_INVALID_SLOT          0xFFFFFFFFu

/* ---- Normalized Metal numeric values (parity with nvmtl_native_render_g2_runtime.h) ----------------------------- */

#define NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_R8_UNORM               10u
#define NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_RG8_UNORM              30u
#define NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_RGBA8_UNORM            70u
#define NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_RGBA8_UNORM_SRGB       71u
#define NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_BGRA8_UNORM            80u
#define NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB       81u
#define NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_RGBA16_FLOAT          115u
#define NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_RGBA32_FLOAT          125u
#define NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH16_UNORM         250u
#define NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH32_FLOAT         252u
#define NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_STENCIL8              253u
#define NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH24_UNORM_STENCIL8 255u
#define NVMTL_G2_SHAPE_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8 260u

/* Supported MTLVertexFormat values (same set as g2_rt_map_vfmt in the runtime). */
#define NVMTL_G2_SHAPE_MTL_VFMT_UCHAR2                1u
#define NVMTL_G2_SHAPE_MTL_VFMT_UCHAR3                2u
#define NVMTL_G2_SHAPE_MTL_VFMT_UCHAR4                3u
#define NVMTL_G2_SHAPE_MTL_VFMT_UCHAR2_NORMALIZED     7u
#define NVMTL_G2_SHAPE_MTL_VFMT_UCHAR3_NORMALIZED     8u
#define NVMTL_G2_SHAPE_MTL_VFMT_UCHAR4_NORMALIZED     9u
#define NVMTL_G2_SHAPE_MTL_VFMT_USHORT2              13u
#define NVMTL_G2_SHAPE_MTL_VFMT_USHORT3              14u
#define NVMTL_G2_SHAPE_MTL_VFMT_USHORT4              15u
#define NVMTL_G2_SHAPE_MTL_VFMT_SHORT2               16u
#define NVMTL_G2_SHAPE_MTL_VFMT_SHORT3               17u
#define NVMTL_G2_SHAPE_MTL_VFMT_SHORT4               18u
#define NVMTL_G2_SHAPE_MTL_VFMT_USHORT2_NORMALIZED   19u
#define NVMTL_G2_SHAPE_MTL_VFMT_USHORT3_NORMALIZED   20u
#define NVMTL_G2_SHAPE_MTL_VFMT_USHORT4_NORMALIZED   21u
#define NVMTL_G2_SHAPE_MTL_VFMT_SHORT2_NORMALIZED    22u
#define NVMTL_G2_SHAPE_MTL_VFMT_SHORT3_NORMALIZED    23u
#define NVMTL_G2_SHAPE_MTL_VFMT_SHORT4_NORMALIZED    24u
#define NVMTL_G2_SHAPE_MTL_VFMT_HALF2                25u
#define NVMTL_G2_SHAPE_MTL_VFMT_HALF3                26u
#define NVMTL_G2_SHAPE_MTL_VFMT_HALF4                27u
#define NVMTL_G2_SHAPE_MTL_VFMT_FLOAT                28u
#define NVMTL_G2_SHAPE_MTL_VFMT_FLOAT2               29u
#define NVMTL_G2_SHAPE_MTL_VFMT_FLOAT3               30u
#define NVMTL_G2_SHAPE_MTL_VFMT_FLOAT4               31u
#define NVMTL_G2_SHAPE_MTL_VFMT_INT                  32u
#define NVMTL_G2_SHAPE_MTL_VFMT_INT2                 33u
#define NVMTL_G2_SHAPE_MTL_VFMT_INT3                 34u
#define NVMTL_G2_SHAPE_MTL_VFMT_INT4                 35u
#define NVMTL_G2_SHAPE_MTL_VFMT_UINT                 36u
#define NVMTL_G2_SHAPE_MTL_VFMT_UINT2                37u
#define NVMTL_G2_SHAPE_MTL_VFMT_UINT3                38u
#define NVMTL_G2_SHAPE_MTL_VFMT_UINT4                39u

#define NVMTL_G2_SHAPE_MTL_VSTEP_PER_VERTEX          1u
#define NVMTL_G2_SHAPE_MTL_VSTEP_PER_INSTANCE        2u

#define NVMTL_G2_SHAPE_MTL_CMP_NEVER                 0u
#define NVMTL_G2_SHAPE_MTL_CMP_LESS                  1u
#define NVMTL_G2_SHAPE_MTL_CMP_EQUAL                 2u
#define NVMTL_G2_SHAPE_MTL_CMP_LEQUAL                3u
#define NVMTL_G2_SHAPE_MTL_CMP_GREATER               4u
#define NVMTL_G2_SHAPE_MTL_CMP_NOTEQUAL              5u
#define NVMTL_G2_SHAPE_MTL_CMP_GEQUAL                6u
#define NVMTL_G2_SHAPE_MTL_CMP_ALWAYS                7u

#define NVMTL_G2_SHAPE_MTL_STENCIL_KEEP              0u
#define NVMTL_G2_SHAPE_MTL_STENCIL_ZERO              1u
#define NVMTL_G2_SHAPE_MTL_STENCIL_REPLACE           2u
#define NVMTL_G2_SHAPE_MTL_STENCIL_INCR_CLAMP        3u
#define NVMTL_G2_SHAPE_MTL_STENCIL_DECR_CLAMP        4u
#define NVMTL_G2_SHAPE_MTL_STENCIL_INVERT            5u
#define NVMTL_G2_SHAPE_MTL_STENCIL_INCR_WRAP         6u
#define NVMTL_G2_SHAPE_MTL_STENCIL_DECR_WRAP         7u

#define NVMTL_G2_SHAPE_MTL_WINDING_CW                0u
#define NVMTL_G2_SHAPE_MTL_WINDING_CCW               1u

#define NVMTL_G2_SHAPE_MTL_CULL_NONE                 0u
#define NVMTL_G2_SHAPE_MTL_CULL_FRONT                1u
#define NVMTL_G2_SHAPE_MTL_CULL_BACK                 2u

#define NVMTL_G2_SHAPE_MTL_CLIP_CLIP                 0u
#define NVMTL_G2_SHAPE_MTL_CLIP_CLAMP                1u

#define NVMTL_G2_SHAPE_MTL_BLEND_OP_ADD              0u
#define NVMTL_G2_SHAPE_MTL_BLEND_OP_SUBTRACT         1u
#define NVMTL_G2_SHAPE_MTL_BLEND_OP_REVERSE_SUBTRACT 2u
#define NVMTL_G2_SHAPE_MTL_BLEND_OP_MIN              3u
#define NVMTL_G2_SHAPE_MTL_BLEND_OP_MAX              4u

#define NVMTL_G2_SHAPE_MTL_BLEND_ZERO                         0u
#define NVMTL_G2_SHAPE_MTL_BLEND_ONE                          1u
#define NVMTL_G2_SHAPE_MTL_BLEND_SOURCE_COLOR                 2u
#define NVMTL_G2_SHAPE_MTL_BLEND_ONE_MINUS_SOURCE_COLOR       3u
#define NVMTL_G2_SHAPE_MTL_BLEND_SOURCE_ALPHA                 4u
#define NVMTL_G2_SHAPE_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA       5u
#define NVMTL_G2_SHAPE_MTL_BLEND_DESTINATION_COLOR            6u
#define NVMTL_G2_SHAPE_MTL_BLEND_ONE_MINUS_DESTINATION_COLOR  7u
#define NVMTL_G2_SHAPE_MTL_BLEND_DESTINATION_ALPHA            8u
#define NVMTL_G2_SHAPE_MTL_BLEND_ONE_MINUS_DESTINATION_ALPHA  9u
#define NVMTL_G2_SHAPE_MTL_BLEND_SOURCE_ALPHA_SATURATE       10u
#define NVMTL_G2_SHAPE_MTL_BLEND_BLEND_COLOR                 11u
#define NVMTL_G2_SHAPE_MTL_BLEND_ONE_MINUS_BLEND_COLOR       12u
#define NVMTL_G2_SHAPE_MTL_BLEND_BLEND_ALPHA                 13u
#define NVMTL_G2_SHAPE_MTL_BLEND_ONE_MINUS_BLEND_ALPHA       14u
#define NVMTL_G2_SHAPE_MTL_BLEND_SOURCE1_COLOR               15u /* dual-source: fail closed */
#define NVMTL_G2_SHAPE_MTL_BLEND_ONE_MINUS_SOURCE1_COLOR     16u
#define NVMTL_G2_SHAPE_MTL_BLEND_SOURCE1_ALPHA               17u
#define NVMTL_G2_SHAPE_MTL_BLEND_ONE_MINUS_SOURCE1_ALPHA     18u

#define NVMTL_G2_SHAPE_STAGE_VERTEX                  2u
#define NVMTL_G2_SHAPE_STAGE_FRAGMENT                3u
#define NVMTL_G2_SHAPE_ARG_ABI_DIRECT                0u

/* GFX11 metadata constants mirrored from the existing G2/AIR/baryc contracts. */
#define NVMTL_G2_SHAPE_RSRC2_SCRATCH_EN              0x00000001u
#define NVMTL_G2_SHAPE_SCRATCH_GRANULARITY           256u
#define NVMTL_G2_SHAPE_SPI_PS_INPUT_LOW_MASK         0x000000FFu
#define NVMTL_G2_SHAPE_SPI_PS_PERSP_ANY_MASK         0x0000000Fu
#define NVMTL_G2_SHAPE_SPI_PS_POS_W_FLOAT_ENA        (1u << 11)
#define NVMTL_G2_SHAPE_SPI_PS_W32_EN                 (1u << 15)
#define NVMTL_G2_SHAPE_SPI_PS_NUM_INTERP_MASK        0x0000003Fu
#define NVMTL_G2_SHAPE_SPI_BARYC_SAMPLE              0x00020000u
#define NVMTL_G2_SHAPE_SPI_BARYC_CENTER              0x00000000u
#define NVMTL_G2_SHAPE_SPI_BARYC_POS_FLOAT_MASK      0x00000F00u
#define NVMTL_G2_SHAPE_SPI_BARYC_VALID_MASK          0x00030000u
#define NVMTL_G2_SHAPE_SPI_POS0_MASK                 0x0000000Fu
#define NVMTL_G2_SHAPE_SPI_POS1_MASK                 0x000000F0u
#define NVMTL_G2_SHAPE_SPI_POS_DEFAULT               0x00000004u /* POS0 = 4COMP */
#define NVMTL_G2_SHAPE_PA_CL_VS_OUT_USE_VTX_POINT_SIZE (1u << 16)
#define NVMTL_G2_SHAPE_DB_SHADER_Z_ORDER_MASK        0x00000030u
#define NVMTL_G2_SHAPE_DB_SHADER_Z_ORDER_EARLY_LATE  0x00000010u
#define NVMTL_G2_SHAPE_DB_SHADER_KILL_ENABLE         0x00000040u
#define NVMTL_G2_SHAPE_GFX_SGPR_NONE                 0xFFFFFFFFu

/* ---- Output G2 enums (numeric parity with nvmtl_native_render_g2.h) ---------------------------------------------- */

typedef enum {
    NVMTL_G2_SHAPE_COLOR_FMT_NONE          = 0,
    NVMTL_G2_SHAPE_COLOR_FMT_RGBA8_UNORM   = 1,
    NVMTL_G2_SHAPE_COLOR_FMT_BGRA8_UNORM   = 2,
    NVMTL_G2_SHAPE_COLOR_FMT_RGBA8_SRGB    = 3,
    NVMTL_G2_SHAPE_COLOR_FMT_RGBA16_FLOAT  = 4,
    NVMTL_G2_SHAPE_COLOR_FMT_RGBA32_FLOAT  = 5,
    NVMTL_G2_SHAPE_COLOR_FMT_BGRA8_SRGB    = 6,
    NVMTL_G2_SHAPE_COLOR_FMT_R8_UNORM      = 7,
    NVMTL_G2_SHAPE_COLOR_FMT_RG8_UNORM     = 8,
} nvmtl_g2_shape_color_format;

typedef enum {
    NVMTL_G2_SHAPE_DEPTH_FMT_NONE    = 0,
    NVMTL_G2_SHAPE_DEPTH_FMT_D32F    = 1,
    NVMTL_G2_SHAPE_DEPTH_FMT_D24S8   = 2,
    NVMTL_G2_SHAPE_DEPTH_FMT_D32F_S8 = 3,
    NVMTL_G2_SHAPE_DEPTH_FMT_D16     = 4,
} nvmtl_g2_shape_depth_format;

typedef enum {
    NVMTL_G2_SHAPE_CMP_NEVER    = 0,
    NVMTL_G2_SHAPE_CMP_LESS     = 1,
    NVMTL_G2_SHAPE_CMP_EQUAL    = 2,
    NVMTL_G2_SHAPE_CMP_LEQUAL   = 3,
    NVMTL_G2_SHAPE_CMP_GREATER  = 4,
    NVMTL_G2_SHAPE_CMP_NOTEQUAL = 5,
    NVMTL_G2_SHAPE_CMP_GEQUAL   = 6,
    NVMTL_G2_SHAPE_CMP_ALWAYS   = 7,
} nvmtl_g2_shape_compare_op;

typedef enum {
    NVMTL_G2_SHAPE_STENCIL_KEEP       = 0,
    NVMTL_G2_SHAPE_STENCIL_ZERO       = 1,
    NVMTL_G2_SHAPE_STENCIL_REPLACE    = 3,
    NVMTL_G2_SHAPE_STENCIL_INCR_CLAMP = 5,
    NVMTL_G2_SHAPE_STENCIL_DECR_CLAMP = 6,
    NVMTL_G2_SHAPE_STENCIL_INVERT     = 7,
    NVMTL_G2_SHAPE_STENCIL_INCR_WRAP  = 8,
    NVMTL_G2_SHAPE_STENCIL_DECR_WRAP  = 9,
} nvmtl_g2_shape_stencil_op;

typedef enum {
    NVMTL_G2_SHAPE_CULL_NONE  = 0,
    NVMTL_G2_SHAPE_CULL_FRONT = 1,
    NVMTL_G2_SHAPE_CULL_BACK  = 2,
} nvmtl_g2_shape_cull_mode;

typedef enum {
    NVMTL_G2_SHAPE_FRONT_FACE_CCW = 0,
    NVMTL_G2_SHAPE_FRONT_FACE_CW  = 1,
} nvmtl_g2_shape_front_face;

typedef enum {
    NVMTL_G2_SHAPE_BLEND_OPAQUE         = 0,
    NVMTL_G2_SHAPE_BLEND_PREMUL_SRCOVER = 1,
    NVMTL_G2_SHAPE_BLEND_SRC_ALPHA_OVER = 2,
    NVMTL_G2_SHAPE_BLEND_ADDITIVE       = 3,
} nvmtl_g2_shape_blend_mode;

/* Numeric parity with nvmtl_g2_vbo_format_t. */
typedef enum {
    NVMTL_G2_SHAPE_VBO_FMT_RAW_R32F                  = 0,
    NVMTL_G2_SHAPE_VBO_FMT_R32G32_FLOAT              = 1,
    NVMTL_G2_SHAPE_VBO_FMT_R32G32B32_FLOAT           = 2,
    NVMTL_G2_SHAPE_VBO_FMT_R32G32B32A32_FLOAT        = 3,
    NVMTL_G2_SHAPE_VBO_FMT_R8G8B8A8_UNORM            = 4,
    NVMTL_G2_SHAPE_VBO_FMT_R16G16_UINT               = 5,
    NVMTL_G2_SHAPE_VBO_FMT_R32_UINT                  = 6,
    NVMTL_G2_SHAPE_VBO_FMT_R32_SINT                  = 7,
    NVMTL_G2_SHAPE_VBO_FMT_R8G8B8A8_UINT             = 8,
    NVMTL_G2_SHAPE_VBO_FMT_R32_FLOAT                 = 9,
    NVMTL_G2_SHAPE_VBO_FMT_R16G16_FLOAT              = 10,
    NVMTL_G2_SHAPE_VBO_FMT_R16G16B16_FLOAT           = 11,
    NVMTL_G2_SHAPE_VBO_FMT_R16G16B16A16_FLOAT        = 12,
    NVMTL_G2_SHAPE_VBO_FMT_R16G16_SINT               = 13,
    NVMTL_G2_SHAPE_VBO_FMT_R16G16B16_SINT            = 14,
    NVMTL_G2_SHAPE_VBO_FMT_R16G16B16A16_SINT         = 15,
    NVMTL_G2_SHAPE_VBO_FMT_R16G16_SNORM              = 16,
    NVMTL_G2_SHAPE_VBO_FMT_R16G16B16_SNORM           = 17,
    NVMTL_G2_SHAPE_VBO_FMT_R16G16B16A16_SNORM        = 18,
    NVMTL_G2_SHAPE_VBO_FMT_R8G8_UINT                 = 19,
    NVMTL_G2_SHAPE_VBO_FMT_R8G8B8_UINT               = 20,
    NVMTL_G2_SHAPE_VBO_FMT_R8G8_UNORM                = 21,
    NVMTL_G2_SHAPE_VBO_FMT_R8G8B8_UNORM              = 22,
    NVMTL_G2_SHAPE_VBO_FMT_R16G16_UNORM              = 23,
    NVMTL_G2_SHAPE_VBO_FMT_R16G16B16_UNORM           = 24,
    NVMTL_G2_SHAPE_VBO_FMT_R16G16B16A16_UNORM        = 25,
    NVMTL_G2_SHAPE_VBO_FMT_R16G16B16A16_UINT         = 26,
    NVMTL_G2_SHAPE_VBO_FMT_R32G32_SINT               = 27,
    NVMTL_G2_SHAPE_VBO_FMT_R32G32B32_SINT            = 28,
    NVMTL_G2_SHAPE_VBO_FMT_R32G32B32A32_SINT         = 29,
    NVMTL_G2_SHAPE_VBO_FMT_R32G32_UINT               = 30,
    NVMTL_G2_SHAPE_VBO_FMT_R32G32B32_UINT            = 31,
    NVMTL_G2_SHAPE_VBO_FMT_R32G32B32A32_UINT         = 32,
    NVMTL_G2_SHAPE_VBO_FMT_R16G16B16_UINT            = 33,
} nvmtl_g2_shape_vbo_format;

/* Reject bits 0..20 preserve the exact numeric values of nvmtl_g2_reject_bit_t.
 * Bits 21..24 are stage 3A pipeline-shape extensions (documented in the stage 3A doc). */
typedef enum {
    NVMTL_G2_SHAPE_REJECT_NONE                 = 0u,
    NVMTL_G2_SHAPE_REJECT_NULL_PASS            = (1u << 0),
    NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED     = (1u << 1),
    NVMTL_G2_SHAPE_REJECT_MRT_COUNT            = (1u << 2),
    NVMTL_G2_SHAPE_REJECT_COLOR_FORMAT         = (1u << 3),
    NVMTL_G2_SHAPE_REJECT_COLOR_GEOMETRY       = (1u << 4),
    NVMTL_G2_SHAPE_REJECT_DEPTH_FORMAT         = (1u << 5),
    NVMTL_G2_SHAPE_REJECT_DEPTH_GEOMETRY       = (1u << 6),
    NVMTL_G2_SHAPE_REJECT_DEPTH_STATE          = (1u << 7),
    NVMTL_G2_SHAPE_REJECT_VIEWPORT_SCISSOR     = (1u << 8),
    NVMTL_G2_SHAPE_REJECT_UNSUPPORTED_STAGE    = (1u << 9),
    NVMTL_G2_SHAPE_REJECT_ATTR_RING            = (1u << 10),
    NVMTL_G2_SHAPE_REJECT_SCRATCH              = (1u << 11),
    NVMTL_G2_SHAPE_REJECT_DRAW_LIST            = (1u << 12),
    NVMTL_G2_SHAPE_REJECT_SHADER_META          = (1u << 13),
    NVMTL_G2_SHAPE_REJECT_VBO_DESC             = (1u << 14),
    NVMTL_G2_SHAPE_REJECT_IBO_DESC             = (1u << 15),
    NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER      = (1u << 16),
    NVMTL_G2_SHAPE_REJECT_FENCE_VA             = (1u << 17),
    NVMTL_G2_SHAPE_REJECT_TEXTURE_DESC         = (1u << 18),
    NVMTL_G2_SHAPE_REJECT_RESOLVE              = (1u << 19),
    NVMTL_G2_SHAPE_REJECT_CLEAR                = (1u << 20),
    NVMTL_G2_SHAPE_REJECT_PIPELINE_FEATURE     = (1u << 21), /* tess/fbfetch/storage/depth-bias */
    NVMTL_G2_SHAPE_REJECT_MALFORMED            = (1u << 22), /* invalid normalized descriptor values */
    NVMTL_G2_SHAPE_REJECT_BUFFER_BINDING       = (1u << 23), /* invalid sparse AIR buffer binding map */
    NVMTL_G2_SHAPE_REJECT_BACKEND_OPS          = (1u << 24), /* invalid ops table invalidated stale output */
} nvmtl_g2_shape_reject_bit;

typedef enum {
    NVMTL_G2_SHAPE_REASON_OK = 0,
    NVMTL_G2_SHAPE_REASON_NULL_ARG,
    NVMTL_G2_SHAPE_REASON_MALFORMED,
    NVMTL_G2_SHAPE_REASON_MSAA_UNSUPPORTED,
    NVMTL_G2_SHAPE_REASON_MRT_COUNT,
    NVMTL_G2_SHAPE_REASON_COLOR_FORMAT,
    NVMTL_G2_SHAPE_REASON_WRITE_MASK,
    NVMTL_G2_SHAPE_REASON_BLEND,
    NVMTL_G2_SHAPE_REASON_RASTER,
    NVMTL_G2_SHAPE_REASON_DEPTH_FORMAT,
    NVMTL_G2_SHAPE_REASON_DEPTH_GEOMETRY,
    NVMTL_G2_SHAPE_REASON_DEPTH_STATE,
    NVMTL_G2_SHAPE_REASON_UNSUPPORTED_STAGE,
    NVMTL_G2_SHAPE_REASON_PIPELINE_FEATURE,
    NVMTL_G2_SHAPE_REASON_VERTEX_DESC,
    NVMTL_G2_SHAPE_REASON_SHADER_META,
    NVMTL_G2_SHAPE_REASON_BUFFER_BINDING,
    NVMTL_G2_SHAPE_REASON_TEXTURE_DESC,
    NVMTL_G2_SHAPE_REASON_BACKEND_OPS,
} nvmtl_g2_shape_reason;

/* ---- Normalized Metal descriptor input ------------------------------------------------------------------------ */

/* Bounded MTLVertexDescriptor attribute (normalized numeric fields). */
typedef struct {
    uint32_t attribute_index; /* Metal attribute location 0..31 */
    uint32_t buffer_index;    /* Metal vertex buffer slot 0..30 */
    uint32_t format;          /* normalized MTLVertexFormat value */
    uint32_t offset_bytes;    /* byte offset within the layout stride */
} nvmtl_g2_shape_vdesc_attr;

/* Sparse MTLVertexDescriptor layout, indexed by Metal bufferIndex 0..30. */
typedef struct {
    uint32_t present;         /* 0/1 */
    uint32_t stride_bytes;    /* static stride when stride_dynamic == 0 */
    uint32_t stride_dynamic;  /* 0/1: stride supplied by the bound buffer at encode time */
    uint32_t step_function;   /* normalized MTLVertexStepFunction (1/2) */
    uint32_t step_rate;       /* must be 1 */
} nvmtl_g2_shape_vdesc_layout;

/* Normalized MTLDepthStencilDescriptor + depth/stencil attachment formats. */
typedef struct {
    uint32_t depth_write_enable;
    uint32_t depth_compare_function;
    uint32_t stencil_active;
    uint32_t backface_stencil_enable;
    uint32_t front_compare, front_fail, front_depth_fail, front_pass;
    uint32_t front_read_mask, front_write_mask, front_reference;
    uint32_t back_compare, back_fail, back_depth_fail, back_pass;
    uint32_t back_read_mask, back_write_mask, back_reference;
} nvmtl_g2_shape_depth_stencil_in;

typedef struct {
    /* Color attachments (Metal MTLRenderPipelineColorAttachmentDescriptor, 1..4 contiguous). */
    uint32_t color_attachment_count;
    uint32_t color_pixel_format[NVMTL_G2_SHAPE_MAX_COLOR_TARGETS];
    uint32_t color_write_mask[NVMTL_G2_SHAPE_MAX_COLOR_TARGETS]; /* MTLColorWriteMask: A=1 B=2 G=4 R=8 */
    uint32_t color_blending_enabled[NVMTL_G2_SHAPE_MAX_COLOR_TARGETS];
    uint32_t color_rgb_op[NVMTL_G2_SHAPE_MAX_COLOR_TARGETS];
    uint32_t color_alpha_op[NVMTL_G2_SHAPE_MAX_COLOR_TARGETS];
    uint32_t color_src_rgb[NVMTL_G2_SHAPE_MAX_COLOR_TARGETS];
    uint32_t color_dst_rgb[NVMTL_G2_SHAPE_MAX_COLOR_TARGETS];
    uint32_t color_src_alpha[NVMTL_G2_SHAPE_MAX_COLOR_TARGETS];
    uint32_t color_dst_alpha[NVMTL_G2_SHAPE_MAX_COLOR_TARGETS];
    uint32_t sample_count; /* 0 is treated as 1 (existing runtime convention); must resolve to 1 */

    /* Unsupported pipeline features (non-zero => fail closed). */
    uint32_t has_tessellation;
    uint32_t has_fbfetch;
    uint32_t has_storage_write;
    uint32_t has_depth_bias;

    /* MTLVertexDescriptor (optional). Layouts are sparse by Metal bufferIndex 0..30. */
    uint32_t has_vertex_descriptor;
    uint32_t vertex_attr_count;
    nvmtl_g2_shape_vdesc_attr vertex_attrs[NVMTL_G2_SHAPE_MAX_VERTEX_ATTRS];
    uint32_t vertex_layout_count;
    nvmtl_g2_shape_vdesc_layout vertex_layouts[NVMTL_G2_SHAPE_MAX_VERTEX_LAYOUTS];

    /* Attachment formats from MTLRenderPipelineDescriptor. */
    uint32_t depth_pixel_format;   /* 0 = no depth attachment */
    uint32_t stencil_pixel_format; /* 0 = no stencil attachment */
    uint32_t stencil_separate;     /* 1 = D32F_S8 split into distinct Z and S8 planes */
    uint32_t depth_clip_mode;      /* 0 = CLIP, 1 = CLAMP */

    /* Raster state (normalized MTL values). */
    uint32_t cull_mode;
    uint32_t front_face_winding;
    uint32_t line_fill;

    /* MTLDepthStencilDescriptor. */
    nvmtl_g2_shape_depth_stencil_in depth_stencil;
} nvmtl_g2_metal_pipeline_desc;

/* ---- Normalized AIR metadata input (Graphics ABI v2 result / binding map) -------------------------------------- */

typedef struct {
    uint32_t stage; /* NVMTL_G2_SHAPE_STAGE_VERTEX / _FRAGMENT */
    uint32_t wave_size;
    uint32_t rsrc1, rsrc2, rsrc3, rsrc4;
    uint32_t scratch_bytes_per_wave;
    uint32_t user_sgprs;
    uint32_t desc_table_sgpr_offset; /* NVMTL_G2_SHAPE_GFX_SGPR_NONE when unused */
    uint32_t attr_ring_sgpr_offset;  /* NVMTL_G2_SHAPE_GFX_SGPR_NONE when unused */
    uint32_t num_inputs;
    uint32_t num_outputs;
    uint32_t has_discard;
    uint32_t has_textures;
    uint32_t n_textures;
    uint32_t n_samplers;
    uint32_t spi_vs_out_config;
    uint32_t spi_shader_pos_format;
    uint32_t pa_cl_vs_out_cntl;
    uint32_t vs_param_exports;
    uint32_t vs_has_attr_ring;
    uint32_t spi_ps_input_ena;
    uint32_t spi_ps_input_addr;
    uint32_t spi_ps_in_control;
    uint32_t spi_shader_col_format;
    uint32_t cb_shader_mask;
    uint32_t spi_baryc_cntl;
    uint32_t db_shader_control;
    uint32_t spi_ps_input_cntl_count;
    uint32_t spi_ps_input_cntl[NVMTL_G2_SHAPE_MAX_PS_INPUT_CNTL];
    uint32_t has_base_instance_slot;
    uint32_t arg_abi; /* must be NVMTL_G2_SHAPE_ARG_ABI_DIRECT */
    uint32_t n_buffers;
    uint32_t n_scalars;
    /* Binding map: when has_buffer_bindings == 1, buffer_binding[dense] is the sparse Metal buffer index.
     * When 0, dense slot b maps to Metal index b (legacy test-hook identity mapping). */
    uint32_t has_buffer_bindings;
    uint32_t buffer_binding[NVMTL_G2_SHAPE_MAX_BUFFERS];
    uint32_t buffer_unused_mask;
} nvmtl_g2_air_stage_meta;

typedef struct {
    nvmtl_g2_air_stage_meta vs;
    nvmtl_g2_air_stage_meta ps;
} nvmtl_g2_air_metadata;

/* ---- Backend-neutral pipeline shape output --------------------------------------------------------------------- */

typedef struct {
    uint32_t format;          /* nvmtl_g2_shape_color_format */
    uint32_t bpp;
    uint32_t write_mask;      /* G2 bit order: R=1 G=2 B=4 A=8 */
    uint32_t blend_enabled;
    uint32_t blend_mode;      /* nvmtl_g2_shape_blend_mode */
    uint32_t src_rgb, dst_rgb, rgb_op;
    uint32_t src_alpha, dst_alpha, alpha_op;
} nvmtl_g2_pipeline_shape_color;

typedef struct {
    uint32_t compare_op;
    uint32_t fail_op;
    uint32_t depth_fail_op;
    uint32_t pass_op;
    uint32_t reference;
    uint32_t read_mask;
    uint32_t write_mask;
} nvmtl_g2_pipeline_shape_stencil_face;

typedef struct {
    uint32_t depth_format; /* nvmtl_g2_shape_depth_format */
    uint32_t has_stencil;
    uint32_t depth_test_enable;
    uint32_t depth_write_enable;
    uint32_t depth_compare_op;
    uint32_t depth_clamp_enable;
    uint32_t stencil_test_enable;
    uint32_t backface_stencil_enable;
    nvmtl_g2_pipeline_shape_stencil_face front;
    nvmtl_g2_pipeline_shape_stencil_face back;
} nvmtl_g2_pipeline_shape_depth;

typedef struct {
    uint32_t metal_buffer_index; /* original Metal buffer index 0..30 */
    uint32_t slot;               /* compact G2 layout slot 0..7 */
    uint32_t stride_bytes;       /* 0 when stride_dynamic == 1 (resolved at encode time) */
    uint32_t stride_dynamic;
    uint32_t step_function;
    uint32_t step_rate;
} nvmtl_g2_pipeline_shape_vertex_layout;

typedef struct {
    uint32_t location;
    uint32_t metal_buffer_index;
    uint32_t slot;
    uint32_t offset_bytes;
    uint32_t vbo_format;         /* nvmtl_g2_shape_vbo_format */
    uint32_t elem_bytes;
    uint32_t step_function;
    uint32_t step_rate;
} nvmtl_g2_pipeline_shape_vertex_attr;

typedef struct {
    uint32_t stage;
    uint32_t wave_size;
    uint32_t rsrc1, rsrc2, rsrc3, rsrc4;
    uint32_t scratch_bytes_per_wave;
    uint32_t user_sgprs;
    uint32_t num_inputs;
    uint32_t num_outputs;
    uint32_t has_discard;
    uint32_t has_textures;
    uint32_t n_textures;
    uint32_t n_samplers;
    uint32_t spi_vs_out_config;
    uint32_t spi_shader_pos_format; /* effective value (POS0=4COMP default applied) */
    uint32_t pa_cl_vs_out_cntl;
    uint32_t vs_param_exports;
    uint32_t vs_has_attr_ring;
    uint32_t attr_ring_sgpr_offset;
    uint32_t desc_table_sgpr_offset;
    uint32_t spi_ps_input_ena;
    uint32_t spi_ps_input_addr;
    uint32_t spi_ps_in_control;
    uint32_t num_interp;            /* spi_ps_in_control & 0x3F */
    uint32_t spi_shader_col_format;
    uint32_t cb_shader_mask;
    uint32_t spi_baryc_cntl;
    uint32_t db_shader_control;
    uint32_t spi_ps_input_cntl_count;
    uint32_t spi_ps_input_cntl[NVMTL_G2_SHAPE_MAX_PS_INPUT_CNTL];
    uint32_t has_base_instance_slot;
    uint32_t n_buffers;
    uint32_t buffer_binding[NVMTL_G2_SHAPE_MAX_BUFFERS]; /* resolved dense slot -> Metal index */
    uint32_t buffer_unused_mask;
} nvmtl_g2_pipeline_shape_shader;

typedef struct nvmtl_g2_pipeline_shape {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t eligible;      /* 1 iff built successfully with reject_mask == 0 */
    uint32_t reject_mask;   /* nvmtl_g2_shape_reject_bit bits */
    uint32_t reason;        /* nvmtl_g2_shape_reason */

    uint32_t color_target_count;
    uint32_t active_mrt_mask;
    uint32_t sample_count;
    nvmtl_g2_pipeline_shape_color color[NVMTL_G2_SHAPE_MAX_COLOR_TARGETS];

    nvmtl_g2_pipeline_shape_depth depth;

    uint32_t cull_mode;     /* nvmtl_g2_shape_cull_mode */
    uint32_t front_face;    /* nvmtl_g2_shape_front_face */
    uint32_t line_fill;

    uint32_t needs_attr_ring;
    uint32_t needs_scratch;
    uint32_t scratch_bytes_per_wave; /* max enabled stage scratch size */

    uint32_t has_vertex_descriptor;
    uint32_t vertex_layout_count;
    nvmtl_g2_pipeline_shape_vertex_layout vertex_layouts[NVMTL_G2_SHAPE_MAX_VBO_SLOTS];
    uint32_t vertex_attr_count;
    nvmtl_g2_pipeline_shape_vertex_attr vertex_attrs[NVMTL_G2_SHAPE_MAX_ACTIVE_ATTRS];
    uint32_t metal_slot[NVMTL_G2_SHAPE_MAX_VERTEX_LAYOUTS]; /* compact slot or NVMTL_G2_SHAPE_INVALID_SLOT */

    nvmtl_g2_pipeline_shape_shader vs;
    nvmtl_g2_pipeline_shape_shader ps;

    char error[160];        /* NUL-terminated diagnostic when rejected */
} nvmtl_g2_pipeline_shape;

/* Human-readable reason name; never NULL. */
const char *nvmtl_g2_shape_reason_name(uint32_t reason);

/* Checked builder: consumes normalized Metal pipeline descriptors and AIR metadata.
 *
 * Returns 0 with out->eligible == 1 and out->reject_mask == 0 on success.
 * Returns -1 fail-closed on NULL/malformed/unsupported input: out is always zeroed and
 * populated with abi_version, struct_size, reject_mask, reason and a diagnostic in
 * out->error (when out != NULL); err (when non-NULL) receives the same diagnostic.
 * No allocation, no I/O, no locks, no env reads, no backend calls, no global state. */
int nvmtl_g2_pipeline_shape_build(const nvmtl_g2_metal_pipeline_desc *metal,
                                  const nvmtl_g2_air_metadata *air,
                                  nvmtl_g2_pipeline_shape *out,
                                  char *err, size_t err_len);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_G2_PIPELINE_SHAPE_H */
