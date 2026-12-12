/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#pragma once
#include <stdint.h>

/*
 * Conservative Metal capability reporting.
 *
 * Every selector backed by this header answers only from two things:
 *
 *   1. what RADV reported through the existing Vulkan query paths
 *      (VkPhysicalDeviceLimits, VkPhysicalDeviceFeatures and
 *      vkGetPhysicalDeviceFormatProperties / vkGetPhysicalDeviceImageFormatProperties), and
 *   2. what the plugin can actually carry through its own create paths.
 *
 * A capability is reported YES only when both halves are true. The pure
 * functions below take a snapshot so the contract can be exercised on the CPU
 * without Vulkan or a GPU; see tests/test_nmplugin_capability_contract.c.
 */

/* Metal sample counts double as Vulkan VkSampleCountFlagBits bit positions. */
#define NVMTL_CAP_SAMPLE_1 (1u << 0)
#define NVMTL_CAP_SAMPLE_2 (1u << 1)
#define NVMTL_CAP_SAMPLE_4 (1u << 2)
#define NVMTL_CAP_SAMPLE_8 (1u << 3)

/* nvmtl_vk_image_create_ms_full() and nvmtl_vk_depth_create_full() carry 2, 4
 * and 8 samples. They refuse every other count (16 included), so a RADV mask
 * that advertises 16 must still be reported NO: the plugin cannot make it. */
#define NVMTL_CAP_SAMPLE_CARRIED \
    (NVMTL_CAP_SAMPLE_1 | NVMTL_CAP_SAMPLE_2 | NVMTL_CAP_SAMPLE_4 | NVMTL_CAP_SAMPLE_8)

/* One bit per pixel format named by the Metal capability descriptions. */
enum nvmtl_cap_format_bit {
    NVMTL_CAP_FMT_R32F    = 1u << 0,
    NVMTL_CAP_FMT_RG32F   = 1u << 1,
    NVMTL_CAP_FMT_RGBA32F = 1u << 2,
    NVMTL_CAP_FMT_R32U    = 1u << 3,
    NVMTL_CAP_FMT_R32S    = 1u << 4,
    NVMTL_CAP_FMT_RG32U   = 1u << 5,
    NVMTL_CAP_FMT_RG32S   = 1u << 6,
    NVMTL_CAP_FMT_RGBA32U = 1u << 7,
    NVMTL_CAP_FMT_RGBA32S = 1u << 8,
};

/* supports32BitFloatFiltering names exactly R32Float, RG32Float and RGBA32Float. */
#define NVMTL_CAP_FMT_FLOAT32_LINEAR \
    (NVMTL_CAP_FMT_R32F | NVMTL_CAP_FMT_RG32F | NVMTL_CAP_FMT_RGBA32F)

/* supports32BitMSAA names six 32-bit integer formats and three 32-bit float ones. */
#define NVMTL_CAP_FMT_32BIT_MSAA_ALL \
    (NVMTL_CAP_FMT_R32F | NVMTL_CAP_FMT_RG32F | NVMTL_CAP_FMT_RGBA32F | \
     NVMTL_CAP_FMT_R32U | NVMTL_CAP_FMT_R32S | NVMTL_CAP_FMT_RG32U | \
     NVMTL_CAP_FMT_RG32S | NVMTL_CAP_FMT_RGBA32U | NVMTL_CAP_FMT_RGBA32S)

typedef struct nvmtl_capability_snapshot {
    /* VkPhysicalDeviceLimits: framebufferColorSampleCounts & sampledImageColorSampleCounts. */
    uint32_t framebuffer_color_samples;
    /* VkPhysicalDeviceLimits: framebufferDepthSampleCounts & sampledImageDepthSampleCounts. */
    uint32_t framebuffer_depth_samples;
    /* Bit per nvmtl_cap_format_bit: optimal-tiled SAMPLED_IMAGE plus
     * SAMPLED_IMAGE_FILTER_LINEAR are both reported for the format. */
    uint32_t float32_linear_filter_formats;
    /* Bit per nvmtl_cap_format_bit: the format can be made a 2D colour
     * attachment at 2, 4 and 8 samples with the usage flags the plugin's
     * multisample create path always requests. */
    uint32_t msaa32_formats;
    /* VkPhysicalDeviceFeatures.textureCompressionBC. */
    uint32_t bc_texture_compression;
    /* VkPhysicalDeviceVulkan11Features.multiview. */
    uint32_t multiview;
    /* 1 only once the render encoder implements
     * setVertexAmplificationCount:viewMappings: and its view mappings. */
    uint32_t vertex_amplification_carried;
} nvmtl_capability_snapshot;

/* The counts supportsTextureSampleCount: may answer YES for. Count 1 is
 * unconditional on a live device: every Vulkan implementation supports
 * single-sample colour and depth images, and the plugin always creates them. */
static inline uint32_t nvmtl_cap_texture_sample_counts(const nvmtl_capability_snapshot *s)
{
    if (!s) return 0;
    uint32_t m = s->framebuffer_color_samples & s->framebuffer_depth_samples & NVMTL_CAP_SAMPLE_CARRIED;
    if (s->framebuffer_color_samples && s->framebuffer_depth_samples) m |= NVMTL_CAP_SAMPLE_1;
    return m;
}

static inline int nvmtl_cap_supports_texture_sample_count(const nvmtl_capability_snapshot *s, uint32_t count)
{
    if (count == 0 || count > NVMTL_CAP_SAMPLE_8 || (count & (count - 1))) return 0;
    return (nvmtl_cap_texture_sample_counts(s) & count) != 0;
}

/* supports32BitFloatFiltering: all three formats must filter linearly. */
static inline int nvmtl_cap_supports_32bit_float_filtering(const nvmtl_capability_snapshot *s)
{
    return s && (s->float32_linear_filter_formats & NVMTL_CAP_FMT_FLOAT32_LINEAR) ==
                    NVMTL_CAP_FMT_FLOAT32_LINEAR;
}

/* supports32BitMSAA: every named 32-bit integer and float format must support
 * the carried multisample sizes as a colour attachment. */
static inline int nvmtl_cap_supports_32bit_msaa(const nvmtl_capability_snapshot *s)
{
    return s && (s->msaa32_formats & NVMTL_CAP_FMT_32BIT_MSAA_ALL) == NVMTL_CAP_FMT_32BIT_MSAA_ALL;
}

static inline int nvmtl_cap_supports_bc_texture_compression(const nvmtl_capability_snapshot *s)
{
    return s && s->bc_texture_compression != 0;
}

/* supportsVertexAmplificationCount: Metal documents a maximum of two views.
 * A count of one is the identity path and needs no amplification state, so it
 * is always available. Two views need both RADV multiview and the encoder's
 * view-mapping implementation; the driver does not carry the latter yet. */
static inline int nvmtl_cap_supports_vertex_amplification_count(const nvmtl_capability_snapshot *s,
                                                               uint32_t count)
{
    if (count == 1) return 1;
    if (!s || count != 2) return 0;
    return s->vertex_amplification_carried && s->multiview;
}