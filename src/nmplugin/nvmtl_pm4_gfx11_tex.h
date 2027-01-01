/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_pm4_gfx11_tex.h - Shared GFX11 (RDNA 3) texture (T#), sampler (S#), and Set-0 mixed descriptor-table
 * layout builders.
 *
 * Pure C11, zero Vulkan/ObjC/IOKit headers. Reusable by both Native Compute P2 (2D LINEAR textures + samplers in
 * Set-0 compute dispatches) and upcoming Native Render G0.
 *
 * Every bitfield, register shift, format code, swizzle code, and Set-0 layout rule here is cross-checked against
 * the project's Mesa tree:
 *   - src/amd/common/ac_descriptors.c (ac_build_gfx10_texture_descriptor, ac_set_mutable_tex_desc_fields,
 *     ac_build_sampler_descriptor)
 *   - build/src/amd/common/amdgfxregs.h (SQ_IMG_RSRC_WORD0..7, SQ_IMG_SAMP_WORD0..3, V_008F0C_GFX11_FORMAT_*)
 *   - src/amd/vulkan/radv_sampler.c (radv_make_sampler_descriptor)
 *   - src/amd/vulkan/radv_descriptor_set.c (radv_CreateDescriptorSetLayout 2-pass 16B/32B alignment packing)
 *   - src/amd/vulkan/radv_descriptors.c (radv_descriptor_alignment)
 *
 * FAIL-CLOSED: every builder validates every alignment, dimension, pitch, format, and overflow precondition before
 * writing any output dword. On refusal the output is left untouched (or zeroed on layout failure).
 */
#ifndef NVMTL_PM4_GFX11_TEX_H
#define NVMTL_PM4_GFX11_TEX_H

#include <stdint.h>
#include <stddef.h>

#include "nvmtl_pm4_compute.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- GFX11 SQ_IMG_RSRC_WORD0..7 (8-dword T#) constants ---------------------------------------------------------- */

#define NVMTL_GFX11_TEX_DESC_DWORDS     8u
#define NVMTL_GFX11_TEX_DESC_BYTES      32u
#define NVMTL_GFX11_TEX_VA_ALIGN        256u
#define NVMTL_GFX11_TEX_PITCH_ALIGN     256u
#define NVMTL_GFX11_TEX_MAX_DIM         16384u

/* SQ_SEL_* swizzle encodings (amdgfxregs.h V_008F1C_SQ_SEL_*). */
#define NVMTL_GFX11_SQ_SEL_0            0u
#define NVMTL_GFX11_SQ_SEL_1            1u
#define NVMTL_GFX11_SQ_SEL_X            4u
#define NVMTL_GFX11_SQ_SEL_Y            5u
#define NVMTL_GFX11_SQ_SEL_Z            6u
#define NVMTL_GFX11_SQ_SEL_W            7u

/* SQ_RSRC_IMG_* type encodings (amdgfxregs.h V_008F1C_SQ_RSRC_IMG_*). */
#define NVMTL_GFX11_SQ_RSRC_IMG_2D      9u
#define NVMTL_GFX11_SQ_RSRC_IMG_2D_ARRAY 13u

/* GFX11 2D-array layer limit: SQ_IMG_RSRC_WORD4.DEPTH is 13 bits and holds last_layer = array_len - 1
 * (RADV maxImageArrayLayers == 8192 on GFX10+; radv_physical_device.c:1768). */
#define NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS 8192u

/* Swizzle mode for linear 2D textures (ADDR_SW_LINEAR). */
#define NVMTL_GFX11_SW_LINEAR           0u

/* Border color swizzle encodings (amdgfxregs.h V_008F20_BC_SWIZZLE_*). */
#define NVMTL_GFX11_BC_SWIZZLE_XYZW     0u
#define NVMTL_GFX11_BC_SWIZZLE_ZYXW     4u

/* GFX11 image format encodings (amdgfxregs.h V_008F0C_GFX11_FORMAT_*). */
#define NVMTL_GFX11_IMG_FMT_8_UNORM             1u
#define NVMTL_GFX11_IMG_FMT_8_UINT              5u
#define NVMTL_GFX11_IMG_FMT_16_UNORM            7u
#define NVMTL_GFX11_IMG_FMT_16_FLOAT            13u
#define NVMTL_GFX11_IMG_FMT_8_8_UNORM           14u
#define NVMTL_GFX11_IMG_FMT_32_UINT             20u
#define NVMTL_GFX11_IMG_FMT_32_SINT             21u
#define NVMTL_GFX11_IMG_FMT_32_FLOAT            22u
#define NVMTL_GFX11_IMG_FMT_16_16_FLOAT         29u
#define NVMTL_GFX11_IMG_FMT_2_10_10_10_UNORM    36u
#define NVMTL_GFX11_IMG_FMT_8_8_8_8_UNORM       42u
#define NVMTL_GFX11_IMG_FMT_16_16_16_16_FLOAT   57u
#define NVMTL_GFX11_IMG_FMT_32_32_32_32_FLOAT   63u
#define NVMTL_GFX11_IMG_FMT_8_8_8_8_SRGB        66u

/* SQ_IMG_RSRC_WORD1 (0x00A004) shifts/masks for GFX11. */
#define NVMTL_GFX11_T1_BASE_HI(x)       (((uint32_t)(x) & 0xFFu) << 0)
#define NVMTL_GFX11_T1_MAX_MIP(x)       (((uint32_t)(x) & 0xFu) << 16)
#define NVMTL_GFX11_T1_FORMAT(x)        (((uint32_t)(x) & 0x1FFu) << 20)
#define NVMTL_GFX11_T1_WIDTH_LO(x)      (((uint32_t)(x) & 0x3u) << 30)

/* SQ_IMG_RSRC_WORD2 (0x00A008) shifts/masks for GFX11 (RESOURCE_LEVEL bit 31 is 0 on GFX11). */
#define NVMTL_GFX11_T2_WIDTH_HI(x)      (((uint32_t)(x) & 0x3FFFu) << 0)
#define NVMTL_GFX11_T2_HEIGHT(x)        (((uint32_t)(x) & 0xFFFFu) << 14)

/* SQ_IMG_RSRC_WORD3 (0x00A00C) shifts/masks for GFX11. */
#define NVMTL_GFX11_T3_DST_SEL_X(x)     (((uint32_t)(x) & 0x7u) << 0)
#define NVMTL_GFX11_T3_DST_SEL_Y(x)     (((uint32_t)(x) & 0x7u) << 3)
#define NVMTL_GFX11_T3_DST_SEL_Z(x)     (((uint32_t)(x) & 0x7u) << 6)
#define NVMTL_GFX11_T3_DST_SEL_W(x)     (((uint32_t)(x) & 0x7u) << 9)
#define NVMTL_GFX11_T3_BASE_LEVEL(x)    (((uint32_t)(x) & 0xFu) << 12)
#define NVMTL_GFX11_T3_LAST_LEVEL(x)    (((uint32_t)(x) & 0xFu) << 16)
#define NVMTL_GFX11_T3_SW_MODE(x)       (((uint32_t)(x) & 0x1Fu) << 20)
#define NVMTL_GFX11_T3_BC_SWIZZLE(x)    (((uint32_t)(x) & 0x7u) << 25)
#define NVMTL_GFX11_T3_TYPE(x)          (((uint32_t)(x) & 0xFu) << 28)

/* SQ_IMG_RSRC_WORD4 (0x00A010) shifts/masks for GFX11 (custom linear pitch in DEPTH_GFX10 + PITCH_MSB_GFX103). */
#define NVMTL_GFX11_T4_DEPTH(x)         (((uint32_t)(x) & 0x1FFFu) << 0)
#define NVMTL_GFX11_T4_PITCH_MSB(x)     (((uint32_t)(x) & 0x1u) << 13)
#define NVMTL_GFX11_T4_BASE_ARRAY(x)    (((uint32_t)(x) & 0x3FFFu) << 16)

/* SQ_IMG_RSRC_WORD5 (0x00A014) shifts/masks for GFX11. */
#define NVMTL_GFX11_T5_PERF_MOD(x)      (((uint32_t)(x) & 0x7u) << 20)
#define NVMTL_GFX11_T5_PERF_MOD_DEFAULT 4u

/* ---- Supported 2D LINEAR pixel formats -------------------------------------------------------------------------- */

typedef enum {
    NVMTL_GFX11_TEX_FMT_INVALID = 0,
    NVMTL_GFX11_TEX_FMT_R8_UNORM,
    NVMTL_GFX11_TEX_FMT_R8_UINT,
    NVMTL_GFX11_TEX_FMT_RG8_UNORM,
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
    /* Wave 16 W16-NM2: additional sampled / depth-compare image formats. */
    NVMTL_GFX11_TEX_FMT_RG16_FLOAT,
    NVMTL_GFX11_TEX_FMT_BGR10A2_UNORM,
    NVMTL_GFX11_TEX_FMT_D32_FLOAT,
    NVMTL_GFX11_TEX_FMT_D16_UNORM,
    NVMTL_GFX11_TEX_FMT_COUNT
} nvmtl_gfx11_tex_format;

typedef struct {
    nvmtl_gfx11_tex_format format;
    uint32_t img_format;    /* V_008F0C_GFX11_FORMAT_* */
    uint32_t bpp;           /* bytes per pixel: 1, 2, 4, 8, or 16 */
    uint8_t  swizzle[4];    /* NVMTL_GFX11_SQ_SEL_* for X, Y, Z, W */
    uint8_t  bc_swizzle;    /* NVMTL_GFX11_BC_SWIZZLE_* */
} nvmtl_gfx11_tex_format_info;

/* Look up hardware encoding metadata for a supported format. Returns 1 if supported, 0 otherwise. */
int nvmtl_gfx11_tex_format_get_info(nvmtl_gfx11_tex_format fmt, nvmtl_gfx11_tex_format_info *out);

/* Map a Vulkan VkFormat integer value to nvmtl_gfx11_tex_format (or NVMTL_GFX11_TEX_FMT_INVALID). */
nvmtl_gfx11_tex_format nvmtl_gfx11_tex_format_from_vk(uint32_t vk_format);

/* Compute the minimum 256-byte-aligned linear row pitch in bytes for (width, fmt). Returns 0 on invalid/overflow. */
uint32_t nvmtl_gfx11_tex_linear_pitch(uint32_t width, nvmtl_gfx11_tex_format fmt);

typedef struct {
    uint64_t               gpu_va;           /* 256-byte aligned VMID B GPU VA */
    uint64_t               size_bytes;       /* backing buffer length >= row_pitch_bytes * height */
    nvmtl_gfx11_tex_format format;
    uint32_t               width;            /* 1..16384 */
    uint32_t               height;           /* 1..16384 */
    uint32_t               row_pitch_bytes;  /* 256-byte aligned, >= width * bpp, multiple of bpp */
} nvmtl_gfx11_tex2d_linear_desc;

/* Build an 8-dword GFX11 T# (`SQ_IMG_RSRC_WORD0..7`) for a 2D SW_LINEAR non-array, 1-mip, 1-sample texture.
 * Validates all preconditions fail-closed before writing `out[0..7]`. */
nvmtl_pm4_status nvmtl_pm4_write_gfx11_tex2d_linear(const nvmtl_gfx11_tex2d_linear_desc *t, uint32_t out[8]);

/* GFX11 texturing as 2D array (`MTLTextureType2DArray`): a 2D SW_LINEAR layered image, 1-mip, 1-sample,
 * uncompressed. Word3 TYPE = V_008F1C_SQ_RSRC_IMG_2D_ARRAY (13); Word4 DEPTH = array_len - 1 (last_layer),
 * BASE_ARRAY = 0 (SRV; ignored by hardware), ARRAY_PITCH = 0, PITCH_MSB = 0; Word5 PERF_MOD = 4.
 *
 * GFX10.3+ custom pitch is only defined for 1D and 2D non-array images (ac_descriptors.c:694-712), so a 2D array
 * T# cannot encode a custom row pitch: the hardware derives the linear pitch from width and format. RADV/AddrLib
 * lays `ADDR_SW_LINEAR` out with pitch = align(width * bpp, 256) bytes and slice stride = pitch * height
 * (gfx9addrlib ComputeSurfaceLinearPadding / HwlComputeSurfaceInfoLinear). This builder therefore requires
 * `row_pitch_bytes == nvmtl_gfx11_tex_linear_pitch(width, format)` and
 * `size_bytes >= row_pitch_bytes * height * array_len`; anything else fails closed without touching `out`. */
typedef struct {
    uint64_t               gpu_va;           /* 256-byte aligned VMID B GPU VA */
    uint64_t               size_bytes;       /* backing buffer length >= row_pitch_bytes * height * array_len */
    nvmtl_gfx11_tex_format format;
    uint32_t               width;            /* 1..16384 */
    uint32_t               height;           /* 1..16384 */
    uint32_t               array_len;        /* 1..8192 layers */
    uint32_t               row_pitch_bytes;  /* must equal nvmtl_gfx11_tex_linear_pitch(width, format) */
} nvmtl_gfx11_tex2d_array_linear_desc;

/* Build an 8-dword GFX11 T# for a 2D-array SW_LINEAR 1-mip 1-sample texture. Validates every precondition
 * fail-closed before writing `out[0..7]`; on refusal `out` is untouched. */
nvmtl_pm4_status nvmtl_pm4_write_gfx11_tex2d_array_linear(const nvmtl_gfx11_tex2d_array_linear_desc *t,
                                                          uint32_t out[8]);

/* ---- Wave 18A-3 (Item 270): GFX11 sampled tiled-depth (SW_64KB_Z_X, SW_MODE=24) T# ------------------------------
 *
 * GFX11 DB depth/stencil planes are tiled: the hardware rejects ADDR_SW_LINEAR (0) for Z/S surfaces
 * (Mesa gfx11addrlib.h Gfx11ZSwModeMask = (1 << ADDR_SW_64KB_Z_X) | (1 << ADDR_SW_256KB_Z_X);
 * ac_surface.c:2447-2452). A sampled depth T# describing such a plane must carry the same tiled swizzle mode
 * instead of SW_LINEAR, and must NOT carry the linear custom pitch fields.
 *
 * Verified against Mesa (src/amd/common/ac_descriptors.c ac_build_gfx10_texture_descriptor:506-566 +
 * ac_set_mutable_tex_desc_fields:625-715; src/amd/addrlib/src/gfx11/gfx11addrlib.cpp; addrtypes.h:251;
 * src/amd/addrlib/src/core/addrlib2.cpp ComputeThinBlockDimension):
 *   - ADDR_SW_64KB_Z_X == 24 -> WORD3.SW_MODE = 24.
 *   - Tile geometry is implicit (not encoded in the T#). A 64 KiB "thin" 2D Z_X block holds 64 KiB / bpp
 *     elements split by ComputeThinBlockDimension() with width precedent (1xAA, even block-size log2 = 16):
 *       D32_FLOAT (4 B/elem): 128 x 128 elements  -> pitch = align128(width),  height = align128(height)
 *       D16_UNORM (2 B/elem): 256 x 128 elements  -> pitch = align256(width),  height = align128(height)
 *     slice_bytes = pitch_elements * height_elements * bpp; addrlib baseAlign = 64 KiB.
 *   - GFX11 has NO PITCH/EPITCH/DIM_X/DIM_Y fields in the T# for tiled surfaces. WORD4.DEPTH_GFX10 /
 *     PITCH_MSB_GFX103 carry the custom linear pitch only when surf->is_linear (ac_descriptors.c:700-712).
 *     For a tiled 2D SRV: WORD4 = DEPTH(last_layer = 0) | BASE_ARRAY(0) = 0, and WORD5 ARRAY_PITCH(uav3d) = 0.
 *     (EPITCH only exists in the CB_MRTn / CB_COLOR control registers on GFX9, never in a T#.)
 *   - The 9-bit WORD1.FORMAT field encodes both element width and numeric type: D32_FLOAT = 22 (32_FLOAT),
 *     D16_UNORM = 7 (16_UNORM). There are no separate DATA_FORMAT / NUM_FORMAT fields on GFX11.
 *   - WORD0[7:0] carries the per-image tile_swizzle (ac_set_mutable_tex_desc_fields desc[0] |= swizzle).
 *     Gfx11Lib::HwlComputePipeBankXor() always returns 0 and DB Z/S base VAs are 64 KiB aligned, so
 *     tile_swizzle = 0 and WORD0 = va >> 8 with va bits [15:8] == 0.
 *   - WORD6 / WORD7 = 0: the native DB Z plane runs with HTILE off (no meta_va / DCC), i.e. uncompressed
 *     tiled reads; COMPRESSION_EN is never set.
 *   - ITERATE_256 is a DB_Z_INFO producer field (G2 programs ITERATE_256=1); it is not encoded in the T#.
 *
 * Fail-closed: only D32_FLOAT / D16_UNORM, SW_64KB_Z_X (24), pipe_bank_xor == 0, 1 mip / 1 layer / 1 sample,
 * 64 KiB-aligned VA, and size_bytes >= the SW_64KB_Z_X tiled surface bytes are admitted. On refusal `out` is
 * untouched. `nvmtl_pm4_write_gfx11_tex2d_linear` is unchanged and remains strictly SW_LINEAR. */
#define NVMTL_GFX11_SW_64KB_Z_X          24u      /* ADDR_SW_64KB_Z_X (addrtypes.h:251) */
#define NVMTL_GFX11_TEX_TILED_VA_ALIGN   65536u   /* 64 KiB addrlib baseAlign for 64 KiB swizzle blocks */

typedef struct {
    uint32_t block_width;      /* elements per 64 KiB Z_X tile: 128 (D32F) or 256 (D16) */
    uint32_t block_height;     /* elements per 64 KiB Z_X tile: 128 for both */
    uint32_t pitch_elements;   /* align_up(width, block_width) */
    uint32_t height_elements;  /* align_up(height, block_height) */
    uint64_t slice_bytes;      /* (uint64_t)pitch_elements * height_elements * bpp */
} nvmtl_gfx11_tex_tiled64k_z_x_geometry;

/* Compute the GFX11 SW_64KB_Z_X geometry for D32_FLOAT / D16_UNORM. Returns 1 on success, 0 on unsupported
 * format, out-of-range dimensions, or overflow. Zeroes `out` on refusal. */
int nvmtl_gfx11_tex_tiled64k_z_x_geometry_get(nvmtl_gfx11_tex_format fmt,
                                              uint32_t width,
                                              uint32_t height,
                                              nvmtl_gfx11_tex_tiled64k_z_x_geometry *out);

/* Minimum backing bytes required by a 1-mip 1-sample 2D SW_64KB_Z_X depth surface (D32_FLOAT / D16_UNORM),
 * or 0 on invalid input. */
uint64_t nvmtl_gfx11_tex_tiled64k_z_x_required_bytes(nvmtl_gfx11_tex_format fmt, uint32_t width, uint32_t height);

typedef struct {
    uint64_t               gpu_va;         /* 64 KiB-aligned VMID B GPU VA */
    uint64_t               size_bytes;     /* backing buffer length >= required tiled bytes */
    nvmtl_gfx11_tex_format format;         /* D32_FLOAT or D16_UNORM only */
    uint32_t               width;          /* 1..16384 */
    uint32_t               height;         /* 1..16384 */
    uint32_t               sw_mode;        /* must equal NVMTL_GFX11_SW_64KB_Z_X (24) */
    uint32_t               pipe_bank_xor;  /* must be 0 (GFX11 HwlComputePipeBankXor == 0; tile_swizzle = 0) */
} nvmtl_gfx11_tex2d_tiled_depth_desc;

/* Build an 8-dword GFX11 SW_64KB_Z_X sampled-depth T# (`SQ_IMG_RSRC_WORD0..7`) for a 2D, 1-mip, 1-sample,
 * non-array depth plane. Validates every precondition fail-closed before writing `out[0..7]`. */
nvmtl_pm4_status nvmtl_pm4_write_gfx11_tex2d_tiled_depth(const nvmtl_gfx11_tex2d_tiled_depth_desc *t,
                                                         uint32_t out[8]);

/* ---- Native Compute P3: GFX11 2D / 2D-Array Storage Texture (UAV Image Store) SRD builders ---------------------
 *
 * Writable storage textures (MTLTextureUsageShaderWrite / VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) require a strict
 * subset of GFX11 linear image formats and explicit geometry/access validation.
 *
 * Admitted storage UAV formats (6):
 *   - NVMTL_GFX11_TEX_FMT_RGBA8_UNORM
 *   - NVMTL_GFX11_TEX_FMT_BGRA8_UNORM
 *   - NVMTL_GFX11_TEX_FMT_RGBA16_FLOAT
 *   - NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT
 *   - NVMTL_GFX11_TEX_FMT_R32_FLOAT
 *   - NVMTL_GFX11_TEX_FMT_R32_UINT
 *
 * Fail-closed refusals:
 *   - Direct sRGB formats (RGBA8_SRGB / BGRA8_SRGB) without a linear UNORM twin
 *   - Compressed formats (BC/ASTC/EAC), MSAA (sample_count != 1), mip_levels != 1
 *   - Unsupported texture types (1D, 3D, Cube, Buffer, MSAA2D)
 *   - Read-only textures (writable == 0)
 *   - Misaligned GPU VA (not 256B aligned), misaligned row pitch (not 256B aligned or not multiple of bpp),
 *     or for 2D-array textures: non-canonical pitch or misaligned/undersized slice stride
 *   - Backing buffer size_bytes < required bytes (row_pitch * height * array_len) */

typedef enum {
    NVMTL_GFX11_TEX_TYPE_INVALID  = 0,
    NVMTL_GFX11_TEX_TYPE_1D       = 1,
    NVMTL_GFX11_TEX_TYPE_2D       = 2,
    NVMTL_GFX11_TEX_TYPE_2D_ARRAY = 3,
    NVMTL_GFX11_TEX_TYPE_3D       = 4,
    NVMTL_GFX11_TEX_TYPE_CUBE     = 5,
    NVMTL_GFX11_TEX_TYPE_2D_MS    = 6
} nvmtl_gfx11_tex_type;

typedef enum {
    NVMTL_GFX11_UAV_OK = 0,
    NVMTL_GFX11_UAV_ERR_ARG,
    NVMTL_GFX11_UAV_ERR_READ_ONLY,
    NVMTL_GFX11_UAV_ERR_TYPE,
    NVMTL_GFX11_UAV_ERR_FORMAT_SRGB,
    NVMTL_GFX11_UAV_ERR_FORMAT_UNSUPPORTED,
    NVMTL_GFX11_UAV_ERR_MSAA,
    NVMTL_GFX11_UAV_ERR_MIP,
    NVMTL_GFX11_UAV_ERR_VA_ALIGN,
    NVMTL_GFX11_UAV_ERR_DIMS,
    NVMTL_GFX11_UAV_ERR_PITCH,
    NVMTL_GFX11_UAV_ERR_SLICE_STRIDE,
    NVMTL_GFX11_UAV_ERR_BOUNDS
} nvmtl_gfx11_uav_status;

typedef struct {
    nvmtl_gfx11_tex_type   tex_type;          /* must be 2D or 2D_ARRAY */
    nvmtl_gfx11_tex_format format;            /* one of the 6 P3 writable UAV formats */
    uint64_t               gpu_va;            /* 256-byte aligned VMID B GPU VA */
    uint64_t               size_bytes;        /* backing buffer length >= slice_stride * layers */
    uint32_t               width;             /* 1..16384 */
    uint32_t               height;            /* 1..16384 */
    uint32_t               array_len;         /* 1 for 2D; 1..8192 for 2D_ARRAY */
    uint32_t               row_pitch_bytes;   /* 256B aligned; canonical pitch required for 2D_ARRAY */
    uint64_t               slice_stride_bytes;/* 0 = row_pitch_bytes * height; for 2D_ARRAY must equal row_pitch * height and be 256B aligned */
    uint32_t               sample_count;      /* 0 or 1 (MSAA > 1 refused fail-closed) */
    uint32_t               mip_levels;        /* 0 or 1 (mip_levels > 1 refused fail-closed) */
    int                    writable;          /* must be 1 (read-only textures refused fail-closed) */
} nvmtl_gfx11_uav_tex_desc;

/* Human-readable UAV validation status name; never NULL. */
const char *nvmtl_gfx11_uav_status_name(nvmtl_gfx11_uav_status st);

/* Returns 1 iff `fmt` is in the strict P3 writable UAV format allow-list (RGBA8Unorm, BGRA8Unorm,
 * RGBA16Float, RGBA32Float, R32Float, R32Uint). sRGB and all other formats return 0. */
int nvmtl_gfx11_tex_format_uav_writable(nvmtl_gfx11_tex_format fmt);

/* Validate a writable GFX11 2D or 2D-Array storage texture (UAV) descriptor without writing output. */
nvmtl_gfx11_uav_status nvmtl_gfx11_uav_validate(const nvmtl_gfx11_uav_tex_desc *u);

/* Validate and build an 8-dword GFX11 writable storage texture SRD (`SQ_IMG_RSRC_WORD0..7`) for
 * `MTLTextureType2D` or `MTLTextureType2DArray`. On refusal, `out` is untouched and `*out_reason`
 * (if non-NULL) receives the exact fail-closed reason. */
nvmtl_pm4_status nvmtl_pm4_write_gfx11_uav_tex_srd(const nvmtl_gfx11_uav_tex_desc *u,
                                                   uint32_t out[8],
                                                   nvmtl_gfx11_uav_status *out_reason);

/* ---- GFX11 SQ_IMG_SAMP_WORD0..3 (4-dword S#) constants & builder ------------------------------------------------ */

#define NVMTL_GFX11_SAMP_DESC_DWORDS    4u
#define NVMTL_GFX11_SAMP_DESC_BYTES     16u

/* SQ_IMG_SAMP_WORD0 (0x008F30) shifts/masks. */
#define NVMTL_GFX11_S0_CLAMP_X(x)               (((uint32_t)(x) & 0x7u) << 0)
#define NVMTL_GFX11_S0_CLAMP_Y(x)               (((uint32_t)(x) & 0x7u) << 3)
#define NVMTL_GFX11_S0_CLAMP_Z(x)               (((uint32_t)(x) & 0x7u) << 6)
#define NVMTL_GFX11_S0_MAX_ANISO_RATIO(x)       (((uint32_t)(x) & 0x7u) << 9)
#define NVMTL_GFX11_S0_DEPTH_COMPARE_FUNC(x)    (((uint32_t)(x) & 0x7u) << 12)
#define NVMTL_GFX11_S0_FORCE_UNNORMALIZED(x)    (((uint32_t)(x) & 0x1u) << 15)
#define NVMTL_GFX11_S0_ANISO_THRESHOLD(x)       (((uint32_t)(x) & 0x7u) << 16)
#define NVMTL_GFX11_S0_ANISO_BIAS(x)            (((uint32_t)(x) & 0x3Fu) << 21)
#define NVMTL_GFX11_S0_TRUNC_COORD(x)           (((uint32_t)(x) & 0x1u) << 27)
#define NVMTL_GFX11_S0_DISABLE_CUBE_WRAP(x)     (((uint32_t)(x) & 0x1u) << 28)
#define NVMTL_GFX11_S0_FILTER_MODE(x)           (((uint32_t)(x) & 0x3u) << 29)

/* SQ_IMG_SAMP_WORD1 (0x008F34) shifts/masks for GFX11 (<= GFX11 uses GFX6 layout). */
#define NVMTL_GFX11_S1_MIN_LOD(x)               (((uint32_t)(x) & 0xFFFu) << 0)
#define NVMTL_GFX11_S1_MAX_LOD(x)               (((uint32_t)(x) & 0xFFFu) << 12)
#define NVMTL_GFX11_S1_PERF_MIP(x)              (((uint32_t)(x) & 0xFu) << 24)

/* SQ_IMG_SAMP_WORD2 (0x008F38) shifts/masks for GFX11. */
#define NVMTL_GFX11_S2_LOD_BIAS(x)              (((uint32_t)(x) & 0x3FFFu) << 0)
#define NVMTL_GFX11_S2_XY_MAG_FILTER(x)         (((uint32_t)(x) & 0x3u) << 20)
#define NVMTL_GFX11_S2_XY_MIN_FILTER(x)         (((uint32_t)(x) & 0x3u) << 22)
#define NVMTL_GFX11_S2_MIP_FILTER(x)            (((uint32_t)(x) & 0x3u) << 26)
#define NVMTL_GFX11_S2_ANISO_OVERRIDE_GFX10(x)  (((uint32_t)(x) & 0x1u) << 29)

/* SQ_IMG_SAMP_WORD3 (0x008F3C) shifts/masks for GFX11. */
#define NVMTL_GFX11_S3_BORDER_COLOR_PTR(x)      (((uint32_t)(x) & 0xFFFu) << 18)
#define NVMTL_GFX11_S3_BORDER_COLOR_TYPE(x)     (((uint32_t)(x) & 0x3u) << 30)

/* Address modes (matches V_008F30_SQ_TEX_*). */
typedef enum {
    NVMTL_GFX11_WRAP_REPEAT               = 0u, /* V_008F30_SQ_TEX_WRAP */
    NVMTL_GFX11_WRAP_MIRRORED_REPEAT      = 1u, /* V_008F30_SQ_TEX_MIRROR */
    NVMTL_GFX11_WRAP_CLAMP_TO_EDGE        = 2u, /* V_008F30_SQ_TEX_CLAMP_LAST_TEXEL */
    NVMTL_GFX11_WRAP_MIRROR_CLAMP_TO_EDGE = 3u, /* V_008F30_SQ_TEX_MIRROR_ONCE_LAST_TEXEL */
    NVMTL_GFX11_WRAP_CLAMP_TO_BORDER      = 6u  /* V_008F30_SQ_TEX_CLAMP_BORDER */
} nvmtl_gfx11_sampler_wrap;

/* XY filter modes (matches V_008F38_SQ_TEX_XY_FILTER_*). */
typedef enum {
    NVMTL_GFX11_FILTER_NEAREST = 0u, /* V_008F38_SQ_TEX_XY_FILTER_POINT */
    NVMTL_GFX11_FILTER_LINEAR  = 1u  /* V_008F38_SQ_TEX_XY_FILTER_BILINEAR */
} nvmtl_gfx11_sampler_filter;

/* Mip filter modes (matches V_008F38_SQ_TEX_MIP_FILTER_*). */
typedef enum {
    NVMTL_GFX11_MIP_NONE    = 0u, /* V_008F38_SQ_TEX_MIP_FILTER_NONE */
    NVMTL_GFX11_MIP_NEAREST = 1u, /* V_008F38_SQ_TEX_MIP_FILTER_POINT */
    NVMTL_GFX11_MIP_LINEAR  = 2u  /* V_008F38_SQ_TEX_MIP_FILTER_LINEAR */
} nvmtl_gfx11_sampler_mip_filter;

/* Border color presets (matches V_008F3C_SQ_TEX_BORDER_COLOR_*; register/custom = 3 is refused). */
typedef enum {
    NVMTL_GFX11_BORDER_TRANS_BLACK  = 0u,
    NVMTL_GFX11_BORDER_OPAQUE_BLACK = 1u,
    NVMTL_GFX11_BORDER_OPAQUE_WHITE = 2u
} nvmtl_gfx11_border_color;

typedef struct {
    uint32_t address_u;          /* nvmtl_gfx11_sampler_wrap */
    uint32_t address_v;          /* nvmtl_gfx11_sampler_wrap */
    uint32_t address_w;          /* nvmtl_gfx11_sampler_wrap */
    uint32_t mag_filter;         /* nvmtl_gfx11_sampler_filter */
    uint32_t min_filter;         /* nvmtl_gfx11_sampler_filter */
    uint32_t mip_filter;         /* nvmtl_gfx11_sampler_mip_filter */
    uint32_t border_color;       /* nvmtl_gfx11_border_color (0..2); custom (3) refused */
    int      unnormalized_coords;/* 0 or 1 */
    int      compare_enable;     /* Wave 16: 1 enables depth comparison (depth_compare_func 1..7) */
    uint32_t max_anisotropy;     /* 0 or 1 for the baseline encoder, up to 16 for native Metal */
    float    min_lod;            /* finite; clamped to [0, 15] -> 4.8 unsigned fixed */
    float    max_lod;            /* finite, >= min_lod; clamped to [0, 15] -> 4.8 unsigned fixed */
    /* Wave 16 W16-NM2: GFX11 V_008F30_SQ_TEX_DEPTH_COMPARE_* (0=NEVER disabled, 1..7 = Less..Always).
     * Must be 0 when compare_enable == 0; must be 1..7 when compare_enable != 0. */
    uint32_t depth_compare_func;
} nvmtl_gfx11_sampler_desc;

/* Build a 4-dword GFX11 S# (`SQ_IMG_SAMP_WORD0..3`) matching `ac_build_sampler_descriptor(GFX11, ...)`.
 * Refuses unsupported modes (custom border color, invalid compare state, max_anisotropy > 1, non-finite/inverted
 * LODs, invalid wrap/filter enums) without modifying `out`. */
nvmtl_pm4_status nvmtl_pm4_write_gfx11_sampler(const nvmtl_gfx11_sampler_desc *s, uint32_t out[4]);
nvmtl_pm4_status nvmtl_pm4_write_gfx11_metal_sampler(const nvmtl_gfx11_sampler_desc *s, uint32_t out[4]);

/* ---- RADV Set-0 mixed descriptor-table 2-pass layout (radv_descriptor_set.c:100-233) ----------------------------
 *
 * On GFX11 (has_fmask == false, force_64_byte_sampled_image == false):
 *   STORAGE_BUFFER -> size 16 B, align 16
 *   SAMPLER        -> size 16 B, align 16
 *   SAMPLED_IMAGE  -> size 32 B, align 32
 *   STORAGE_IMAGE  -> size 32 B, align 32
 *
 * RADV sorts bindings by binding number ascending, inspects the LAST sorted binding's alignment
 * (`first_alignment = (last_alignment == 32) ? 16 : 32`), and runs two passes:
 *   Pass 0: place every binding whose alignment == first_alignment (ascending binding order), aligning size first.
 *   Pass 1: place every remaining binding (ascending binding order), aligning size first.
 *
 * Computing offsets with this exact helper guarantees our Set-0 table BO matches the byte offsets RADV's
 * `radv_CreateDescriptorSetLayout` compiled into the shader's ISA. */

#define NVMTL_SET0_MIXED_MAX_ENTRIES    48u
#define NVMTL_SET0_MIXED_MAX_BYTES      1024u

typedef enum {
    NVMTL_SET0_DESC_NONE                 = 0,
    NVMTL_SET0_DESC_STORAGE_BUFFER       = 1, /* 16 B, align 16 (V#) */
    NVMTL_SET0_DESC_SAMPLED_IMAGE        = 2, /* 32 B, align 32 (T#, 2D) */
    NVMTL_SET0_DESC_STORAGE_IMAGE        = 3, /* 32 B, align 32 (T#, 2D UAV) */
    NVMTL_SET0_DESC_SAMPLER              = 4, /* 16 B, align 16 (S#) */
    NVMTL_SET0_DESC_SAMPLED_IMAGE_ARRAY  = 5, /* 32 B, align 32 (T#, 2D-Array SRV) */
    NVMTL_SET0_DESC_STORAGE_IMAGE_ARRAY  = 6  /* 32 B, align 32 (T#, 2D-Array UAV) */
} nvmtl_set0_desc_kind;

typedef struct {
    uint32_t             binding; /* SPIR-V Set-0 binding number (e.g. 0..31, 32..159, 160..191, 480..607) */
    nvmtl_set0_desc_kind kind;
} nvmtl_set0_layout_binding;

typedef struct {
    uint32_t             binding;
    nvmtl_set0_desc_kind kind;
    uint32_t             offset;  /* exact byte offset inside the Set-0 descriptor table */
    uint32_t             size;    /* 16 or 32 */
} nvmtl_set0_layout_entry;

typedef struct {
    nvmtl_set0_layout_entry entries[NVMTL_SET0_MIXED_MAX_ENTRIES]; /* sorted by binding ascending */
    uint32_t                n_entries;
    uint32_t                raw_size;     /* RADV set_layout->size before 64B table alignment */
    uint32_t                table_bytes;  /* aligned up to NVMTL_PM4_SET0_TABLE_ALIGN (64 B) */
} nvmtl_set0_mixed_layout;

/* Size (16 or 32) and alignment (16 or 32) of a Set-0 descriptor kind on GFX11, or 0 for invalid. */
uint32_t nvmtl_gfx11_set0_desc_size(nvmtl_set0_desc_kind kind);
uint32_t nvmtl_gfx11_set0_desc_align(nvmtl_set0_desc_kind kind);

/* Compute the exact RADV 2-pass GFX11 Set-0 descriptor layout for `bindings[0..n_bindings-1]`.
 * Sorts by binding number, rejects duplicates, zero count, invalid kinds, or layouts exceeding
 * NVMTL_SET0_MIXED_MAX_BYTES. On failure zeroes `out` and returns NVMTL_PM4_ERR_ARG / NVMTL_PM4_ERR_OVERFLOW. */
nvmtl_pm4_status nvmtl_gfx11_set0_compute_layout(const nvmtl_set0_layout_binding *bindings,
                                                 uint32_t n_bindings,
                                                 nvmtl_set0_mixed_layout *out);

/* Look up a binding's entry in a computed layout. Returns pointer or NULL if absent. */
const nvmtl_set0_layout_entry *nvmtl_gfx11_set0_layout_find(const nvmtl_set0_mixed_layout *layout,
                                                            uint32_t binding);

/* One concrete descriptor entry to materialize into a mixed Set-0 table BO. */
typedef struct {
    uint32_t             binding;
    nvmtl_set0_desc_kind kind;
    int                  bound;   /* 0 = leave slot zero-filled; 1 = validate and write descriptor */
    union {
        nvmtl_pm4_buf_desc                  buf;
        nvmtl_gfx11_tex2d_linear_desc       tex;
        nvmtl_gfx11_tex2d_array_linear_desc tex_array;
        nvmtl_gfx11_uav_tex_desc            uav;
        nvmtl_gfx11_sampler_desc            samp;
    } u;
} nvmtl_pm4_set0_mixed_entry;

typedef struct {
    uint64_t                   table_va;
    uint32_t                   ptr_sgprs; /* 1 (high window) or 2 (64-bit) */
    uint32_t                   n_entries;
    nvmtl_pm4_set0_mixed_entry entries[NVMTL_SET0_MIXED_MAX_ENTRIES];
    uint32_t                   n_scalars;
    uint32_t                   scalars[NVMTL_PM4_MAX_USER_DATA];
} nvmtl_pm4_set0_mixed_table;

/* Validate and materialize a mixed Set-0 descriptor table into `storage` (size `capacity_bytes`) using the exact
 * RADV 2-pass GFX11 offsets. Validates every descriptor before writing any byte to `storage`. If `out_layout` is
 * non-NULL, stores the computed layout. */
nvmtl_pm4_status nvmtl_pm4_write_set0_mixed_table(const nvmtl_pm4_set0_mixed_table *t,
                                                  void *storage,
                                                  size_t capacity_bytes,
                                                  nvmtl_set0_mixed_layout *out_layout);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_PM4_GFX11_TEX_H */
