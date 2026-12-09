/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#pragma once
#include <stddef.h>
#include <stdint.h>

/*
 * Packed 8-bit YCbCr 4:2:2 texture descriptors (Item #37).
 *
 * The facts below come from two sources, not from the plugin:
 *
 *   macOS SDK <Metal/MTLPixelFormat.h>
 *     MTLPixelFormatGBGR422 = 240: two pixels in 32 bits, component order
 *       Y0, Cb, Y1, Cr (YUY2 / YUYV / yuvs / GL_UNSIGNED_SHORT_8_8_REV_APPLE).
 *     MTLPixelFormatBGRG422 = 241: two pixels in 32 bits, component order
 *       Cb, Y0, Cr, Y1 (UYVY / 2vuy / GL_UNSIGNED_SHORT_8_8_APPLE).
 *     Both are 16 bits per pixel, require width % 2 == 0, are 2D non-mipmap
 *     textures, and clamp-to-edge only. A shader samples both as
 *     (Cr, Y, Cb, 1).
 *
 *   Vulkan 1.3 vulkan_core.h
 *     VK_FORMAT_G8B8G8R8_422_UNORM = 1000156000: bytes G B G R.
 *     VK_FORMAT_B8G8R8G8_422_UNORM = 1000156001: bytes B G R G.
 *     Read as RGBA, G is Y, B is Cb and R is Cr, so both give the same
 *     (Cr, Y, Cb, 1) sample as the Metal formats. The two pairs map one to
 *     one: GBGR422 -> G8B8G8R8_422_UNORM, BGRG422 -> B8G8R8G8_422_UNORM.
 *
 * IOSurface geometry for a packed 4:2:2 surface (measured with a CPU-only
 * CVPixelBufferCreate of 'yuvs'/'2vuy' on macOS 26):
 *     one plane, width and height in pixels,
 *     bytesPerRow >= width * 2 (two bytes per pixel),
 *     kIOSurfaceBytesPerElement == 4 (the two-pixel element), NOT 2.
 * The driver's row arithmetic uses bytes per *pixel* (2); the public surface
 * dictionary must report bytes per *element* (4) to match the system.
 *
 * This header is pure: no Vulkan, Metal or IOSurface dependency, so the
 * contract can be exercised on the CPU. See tests/test_nmplugin_packed_yuv422.c.
 */

#define NVMTL_PACKED422_MTL_GBGR422 240u
#define NVMTL_PACKED422_MTL_BGRG422 241u

#define NVMTL_PACKED422_VK_GBGR422 1000156000u
#define NVMTL_PACKED422_VK_BGRG422 1000156001u

/* Byte lanes of a packed pair, in increasing address order. */
enum nvmtl_packed422_lane {
    NVMTL_PACKED422_Y0 = 0,
    NVMTL_PACKED422_Y1 = 1,
    NVMTL_PACKED422_CB = 2,
    NVMTL_PACKED422_CR = 3,
};

typedef struct nvmtl_packed422_format {
    uint32_t mtl_format;   /* MTLPixelFormat value */
    uint32_t vk_format;    /* VkFormat value */
    uint8_t  bytes_per_pixel;     /* 2: row addressing uses this */
    uint8_t  pixels_per_element;  /* 2 */
    uint8_t  bytes_per_element;   /* 4: kIOSurfaceBytesPerElement */
    uint8_t  lane[4];             /* component at byte 0..3 */
    uint8_t  luma_byte[2];        /* byte of Y0 and Y1 inside the pair */
} nvmtl_packed422_format;

static const nvmtl_packed422_format nvmtl_packed422_gbgr422 = {
    NVMTL_PACKED422_MTL_GBGR422, NVMTL_PACKED422_VK_GBGR422,
    2, 2, 4,
    { NVMTL_PACKED422_Y0, NVMTL_PACKED422_CB, NVMTL_PACKED422_Y1, NVMTL_PACKED422_CR },
    { 0, 2 },
};

static const nvmtl_packed422_format nvmtl_packed422_bgrg422 = {
    NVMTL_PACKED422_MTL_BGRG422, NVMTL_PACKED422_VK_BGRG422,
    2, 2, 4,
    { NVMTL_PACKED422_CB, NVMTL_PACKED422_Y0, NVMTL_PACKED422_CR, NVMTL_PACKED422_Y1 },
    { 1, 3 },
};

static inline const nvmtl_packed422_format *nvmtl_packed422_for_mtl(uint32_t mtl_format)
{
    if (mtl_format == NVMTL_PACKED422_MTL_GBGR422) return &nvmtl_packed422_gbgr422;
    if (mtl_format == NVMTL_PACKED422_MTL_BGRG422) return &nvmtl_packed422_bgrg422;
    return NULL;
}

static inline const nvmtl_packed422_format *nvmtl_packed422_for_vk(uint32_t vk_format)
{
    if (vk_format == NVMTL_PACKED422_VK_GBGR422) return &nvmtl_packed422_gbgr422;
    if (vk_format == NVMTL_PACKED422_VK_BGRG422) return &nvmtl_packed422_bgrg422;
    return NULL;
}

/* One chroma pair -> the four bytes of the packed texture. */
static inline void nvmtl_packed422_encode_pair(const nvmtl_packed422_format *f,
                                               uint8_t y0, uint8_t cb, uint8_t y1, uint8_t cr,
                                               uint8_t out[4])
{
    const uint8_t component[4] = { y0, y1, cb, cr };
    for (unsigned i = 0; i < 4; i++) out[i] = component[f->lane[i]];
}

static inline void nvmtl_packed422_decode_pair(const nvmtl_packed422_format *f,
                                               const uint8_t in[4],
                                               uint8_t *y0, uint8_t *cb, uint8_t *y1, uint8_t *cr)
{
    uint8_t component[4] = { 0, 0, 0, 0 };
    for (unsigned i = 0; i < 4; i++) component[f->lane[i]] = in[i];
    *y0 = component[NVMTL_PACKED422_Y0];
    *y1 = component[NVMTL_PACKED422_Y1];
    *cb = component[NVMTL_PACKED422_CB];
    *cr = component[NVMTL_PACKED422_CR];
}

/* The tuple Metal documents for both formats: (Cr, Y, Cb, 1). The chroma is
 * shared by the pair; `second` selects Y1 instead of Y0. */
static inline void nvmtl_packed422_sample(const nvmtl_packed422_format *f, const uint8_t in[4],
                                          int second, uint8_t out[4])
{
    uint8_t component[4] = { 0, 0, 0, 0 };
    for (unsigned i = 0; i < 4; i++) component[f->lane[i]] = in[i];
    out[0] = component[NVMTL_PACKED422_CR];
    out[1] = component[second ? NVMTL_PACKED422_Y1 : NVMTL_PACKED422_Y0];
    out[2] = component[NVMTL_PACKED422_CB];
    out[3] = 255;
}

/* Row and plane geometry. Bytes per pixel, not bytes per IOSurface element. */
static inline size_t nvmtl_packed422_row_bytes(uint32_t width)
{
    return (size_t)width * 2u;
}

static inline size_t nvmtl_packed422_plane_bytes(uint32_t height, size_t bytes_per_row)
{
    return (size_t)height * bytes_per_row;
}

/* Byte of the chroma pair that carries pixel (x, y). */
static inline size_t nvmtl_packed422_pair_offset(size_t plane_base, size_t bytes_per_row,
                                                 uint32_t x, uint32_t y)
{
    return plane_base + (size_t)y * bytes_per_row + (size_t)(x >> 1) * 4u;
}

/* Byte of the luma sample of pixel (x, y). */
static inline size_t nvmtl_packed422_pixel_offset(const nvmtl_packed422_format *f,
                                                  size_t plane_base, size_t bytes_per_row,
                                                  uint32_t x, uint32_t y)
{
    return nvmtl_packed422_pair_offset(plane_base, bytes_per_row, x, y) + f->luma_byte[x & 1u];
}

/* A linear VkImage alias of OS pages must hold whole pairs (4-byte texel
 * blocks) and be a multiple of the import's row unit when one is required. */
static inline int nvmtl_packed422_pitch_ok(size_t bytes_per_row, uint32_t width, size_t alias_unit)
{
    const size_t row = nvmtl_packed422_row_bytes(width);
    if (!width || bytes_per_row < row || bytes_per_row > (size_t)UINT32_MAX) return 0;
    if ((bytes_per_row & 3u) != 0) return 0;          /* whole 4-byte pairs */
    if (alias_unit && (bytes_per_row % alias_unit) != 0) return 0;
    return 1;
}

/* A copy of a sub-rectangle cannot split a chroma pair: widen it to the pair
 * grid. Returns 0 when the rectangle is empty or runs past the plane width. */
static inline int nvmtl_packed422_expand_rect(uint32_t *x, uint32_t *width, uint32_t surface_width)
{
    if (!x || !width || !*width) return 0;
    const uint64_t first = (uint64_t)*x & ~(uint64_t)1u;
    uint64_t end = (uint64_t)*x + *width;
    if (end > surface_width) return 0;
    end = (end + 1u) & ~(uint64_t)1u;
    if (end > surface_width) return 0;
    *x = (uint32_t)first;
    *width = (uint32_t)(end - first);
    return 1;
}

/* The rectangle must be pair aligned and wholly inside the plane allocation. */
static inline int nvmtl_packed422_rect_fits(size_t plane_base, size_t bytes_per_row, size_t alloc,
                                            uint32_t x, uint32_t y, uint32_t width, uint32_t height)
{
    if (!width || !height || (x & 1u) || (width & 1u)) return 0;
    if (!bytes_per_row || plane_base > alloc) return 0;
    const size_t avail = alloc - plane_base;
    const uint64_t row = (uint64_t)y + height - 1u;
    if (row > (uint64_t)(SIZE_MAX / bytes_per_row)) return 0;
    const uint64_t last = row * (uint64_t)bytes_per_row + ((uint64_t)x + width) * 2u;
    return last <= (uint64_t)avail;
}

/* VkFormatFeatureFlags consulted before a packed-422 VkImage may be made. */
#define NVMTL_PACKED422_VKFEATURE_SAMPLED_IMAGE 0x00000001u
#define NVMTL_PACKED422_VKFEATURE_TRANSFER_SRC  0x00004000u
#define NVMTL_PACKED422_VKFEATURE_TRANSFER_DST  0x00008000u
#define NVMTL_PACKED422_VKFEATURE_ALIAS_REQUIRED \
    (NVMTL_PACKED422_VKFEATURE_SAMPLED_IMAGE | NVMTL_PACKED422_VKFEATURE_TRANSFER_SRC | \
     NVMTL_PACKED422_VKFEATURE_TRANSFER_DST)

/* The driver's IOSurface path asks for a linear-tiling sampled image with both
 * transfer usages; its private-texture path asks for the same usages on
 * optimal tiling. Support is claimed only when both can be made. */
static inline int nvmtl_packed422_linear_alias_supported(uint32_t linear_features)
{
    return (linear_features & NVMTL_PACKED422_VKFEATURE_ALIAS_REQUIRED) ==
           NVMTL_PACKED422_VKFEATURE_ALIAS_REQUIRED;
}

static inline int nvmtl_packed422_optimal_image_supported(uint32_t optimal_features)
{
    return (optimal_features & NVMTL_PACKED422_VKFEATURE_ALIAS_REQUIRED) ==
           NVMTL_PACKED422_VKFEATURE_ALIAS_REQUIRED;
}

static inline int nvmtl_packed422_direct_image_supported(uint32_t linear_features,
                                                         uint32_t optimal_features)
{
    return nvmtl_packed422_linear_alias_supported(linear_features) &&
           nvmtl_packed422_optimal_image_supported(optimal_features);
}