/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Pure-C11 compatibility helpers for SceneKit / VFX / system-app graphics:
 *   1. sRGB + ShaderWrite mutable storage-view planning (VK_FORMAT_R8G8B8A8_SRGB /
 *      VK_FORMAT_B8G8R8A8_SRGB via VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT |
 *      VK_IMAGE_CREATE_EXTENDED_USAGE_BIT + VkImageFormatListCreateInfo +
 *      dedicated linear UNORM storage_view).
 *   2. Dimension-matched dummy storage image classification and SPIR-V
 *      OpTypeImage extraction for unbound storage bindings (480..607).
 *   3. Multi-pipeline render-encoder switching (G12) state isolation and
 *      4x MSAA + DEPTH32F pre-pass LOAD layout transition planning.
 *
 * No Vulkan or Objective-C headers are included here so nvmtl_vk.c,
 * NVMTLObjects.m, and offline ASan/UBSan tests compile the exact same logic.
 */
#ifndef NVMTL_SRGB_STORAGE_COMPAT_H
#define NVMTL_SRGB_STORAGE_COMPAT_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_spirv_desc.h"

/* Vulkan VkFormat values mirrored as plain constants (verified by _Static_assert in nvmtl_vk.c). */
#define NVMTL_VK_FMT_R8_UNORM                9u
#define NVMTL_VK_FMT_R8_SRGB                 15u
#define NVMTL_VK_FMT_R8G8_UNORM              16u
#define NVMTL_VK_FMT_R8G8_SRGB               22u
#define NVMTL_VK_FMT_R8G8B8A8_UNORM          37u
#define NVMTL_VK_FMT_R8G8B8A8_SRGB           43u
#define NVMTL_VK_FMT_B8G8R8A8_UNORM          44u
#define NVMTL_VK_FMT_B8G8R8A8_SRGB           50u
#define NVMTL_VK_FMT_A8B8G8R8_UNORM_PACK32   51u
#define NVMTL_VK_FMT_A8B8G8R8_SRGB_PACK32    57u

/* Vulkan VkImageLayout values mirrored as plain constants. */
#define NVMTL_VK_LAYOUT_UNDEFINED                        0u
#define NVMTL_VK_LAYOUT_GENERAL                          1u
#define NVMTL_VK_LAYOUT_COLOR_ATTACHMENT_OPTIMAL         2u
#define NVMTL_VK_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL 3u
#define NVMTL_VK_LAYOUT_SHADER_READ_ONLY_OPTIMAL         5u
#define NVMTL_VK_LAYOUT_TRANSFER_SRC_OPTIMAL             6u
#define NVMTL_VK_LAYOUT_TRANSFER_DST_OPTIMAL             7u
#define NVMTL_VK_LAYOUT_PREINITIALIZED                   8u

/* Vulkan VkImageViewType values mirrored as plain constants. */
#define NVMTL_VK_VIEW_TYPE_1D          0u
#define NVMTL_VK_VIEW_TYPE_2D          1u
#define NVMTL_VK_VIEW_TYPE_3D          2u
#define NVMTL_VK_VIEW_TYPE_CUBE        3u
#define NVMTL_VK_VIEW_TYPE_1D_ARRAY    4u
#define NVMTL_VK_VIEW_TYPE_2D_ARRAY    5u
#define NVMTL_VK_VIEW_TYPE_CUBE_ARRAY  6u

/* Vulkan VkImageCreateFlagBits mirrored for Objective-C call sites. */
#define NVMTL_VK_IMG_CREATE_MUTABLE_BIT 0x00000008u

/* ============================================================================
 * 1. sRGB + ShaderWrite Mutable Storage View Planning
 * ============================================================================ */

/* Returns the linear UNORM twin for an sRGB VkFormat, or 0 if vkfmt is not a
 * supported sRGB color format. */
static inline uint32_t nvmtl_srgb_linear_twin(uint32_t vkfmt)
{
    switch (vkfmt) {
    case NVMTL_VK_FMT_R8_SRGB:               return NVMTL_VK_FMT_R8_UNORM;
    case NVMTL_VK_FMT_R8G8_SRGB:             return NVMTL_VK_FMT_R8G8_UNORM;
    case NVMTL_VK_FMT_R8G8B8A8_SRGB:         return NVMTL_VK_FMT_R8G8B8A8_UNORM;
    case NVMTL_VK_FMT_B8G8R8A8_SRGB:         return NVMTL_VK_FMT_B8G8R8A8_UNORM;
    case NVMTL_VK_FMT_A8B8G8R8_SRGB_PACK32:  return NVMTL_VK_FMT_A8B8G8R8_UNORM_PACK32;
    default:                                 return 0u;
    }
}

typedef struct {
    int enable_storage;             /* 1 if VK_IMAGE_USAGE_STORAGE_BIT should be set on the VkImage */
    int needs_extended_usage;       /* 1 if VK_IMAGE_CREATE_EXTENDED_USAGE_BIT is required */
    int needs_format_list;          /* 1 if VkImageFormatListCreateInfo({vkfmt, linear_twin}) should be chained */
    int primary_view_strip_storage; /* 1 if primary sRGB VkImageView needs VkImageViewUsageCreateInfo without STORAGE */
    int needs_separate_storage_view;/* 1 if a dedicated linear UNORM storage_view must be created */
    uint32_t storage_view_fmt;      /* VkFormat to use for STORAGE_IMAGE descriptors (0 if storage disabled) */
    uint32_t format_list[2];        /* {sRGB, linear UNORM} when needs_format_list == 1 */
} nvmtl_srgb_storage_plan;

/* Computes the Vulkan image/view creation plan for ShaderWrite textures.
 *
 * Fail-closed invariants:
 *   - MSAA (samples > 1), compressed, A8-swizzled, or non-storage requests
 *     never enable storage.
 *   - Direct storage formats (e.g. RGBA8_UNORM) keep the legacy fast path with
 *     no extended-usage flag or format list restriction.
 *   - sRGB formats (e.g. RGBA8_SRGB / BGRA8_SRGB) enable storage ONLY on
 *     optimal-tiled non-MSAA images when the device supports STORAGE_IMAGE on
 *     the linear UNORM twin AND supports MUTABLE_FORMAT | EXTENDED_USAGE with
 *     the {sRGB, linear UNORM} format list.
 */
static inline void nvmtl_srgb_storage_decide(uint32_t vkfmt,
                                             int want_storage,
                                             int a8,
                                             int compressed,
                                             uint32_t samples,
                                             int linear_tiling,
                                             int direct_storage_supported,
                                             int linear_twin_storage_supported,
                                             int extended_usage_supported,
                                             nvmtl_srgb_storage_plan *out)
{
    memset(out, 0, sizeof *out);
    if (!want_storage || a8 || compressed || samples > 1u) return;

    if (direct_storage_supported) {
        out->enable_storage = 1;
        out->storage_view_fmt = vkfmt;
        return;
    }

    if (linear_tiling) return;

    const uint32_t twin = nvmtl_srgb_linear_twin(vkfmt);
    if (!twin || !linear_twin_storage_supported || !extended_usage_supported) return;

    out->enable_storage = 1;
    out->needs_extended_usage = 1;
    out->needs_format_list = 1;
    out->primary_view_strip_storage = 1;
    out->needs_separate_storage_view = 1;
    out->storage_view_fmt = twin;
    out->format_list[0] = vkfmt;
    out->format_list[1] = twin;
}

/* Selects the VkImageView handle to bind for a given descriptor kind.
 * Storage descriptors prefer the dedicated linear UNORM storage_view when
 * present; sampled and render-attachment uses always use primary_view. */
static inline void *nvmtl_srgb_select_view(int for_storage, void *primary_view, void *storage_view)
{
    if (for_storage) return storage_view ? storage_view : primary_view;
    return primary_view;
}

/* Determines whether creating a texture view with view_fmt over an image that
 * has VK_IMAGE_USAGE_STORAGE_BIT needs a VkImageViewUsageCreateInfo stripping
 * VK_IMAGE_USAGE_STORAGE_BIT. */
static inline int nvmtl_view_must_strip_storage(uint32_t image_usage_has_storage,
                                                int a8,
                                                int view_fmt_is_direct_storage)
{
    if (!image_usage_has_storage) return 0;
    return a8 || !view_fmt_is_direct_storage;
}

/* Plans storage-view capability for newTextureViewWithPixelFormat: over a
 * backing image with backing_has_storage.
 *   - If view_fmt directly supports STORAGE_IMAGE (and !a8): primary view can
 *     be used directly for storage (needs_separate_storage_view = 0).
 *   - If view_fmt is sRGB, its linear twin supports STORAGE_IMAGE, and the
 *     backing was created with MUTABLE_FORMAT | EXTENDED_USAGE (or vpair matches
 *     the twin): a separate linear UNORM storage view can be built. */
static inline void nvmtl_srgb_subview_storage_plan(uint32_t view_vkfmt,
                                                   int a8,
                                                   int backing_has_storage,
                                                   int backing_is_mutable,
                                                   uint32_t backing_vpair,
                                                   uint32_t backing_fmt,
                                                   int view_direct_storage,
                                                   int twin_direct_storage,
                                                   int *out_can_store,
                                                   int *out_needs_separate_view,
                                                   uint32_t *out_storage_fmt)
{
    *out_can_store = 0;
    *out_needs_separate_view = 0;
    *out_storage_fmt = 0u;
    if (!backing_has_storage || a8) return;

    if (view_direct_storage) {
        *out_can_store = 1;
        *out_storage_fmt = view_vkfmt;
        return;
    }

    const uint32_t twin = nvmtl_srgb_linear_twin(view_vkfmt);
    if (!twin || !twin_direct_storage || !backing_is_mutable) return;
    if (backing_vpair && twin != backing_vpair && twin != backing_fmt) return;

    *out_can_store = 1;
    *out_needs_separate_view = 1;
    *out_storage_fmt = twin;
}

/* ============================================================================
 * 2. Dimension-Matched Dummy Storage Texture Pool & SPIR-V OpTypeImage Extraction
 * ============================================================================ */

typedef enum {
    NVMTL_STEX_DIM_2D = 0,         /* default / fallback (matches legacy g_dummyStex) */
    NVMTL_STEX_DIM_1D = 1,
    NVMTL_STEX_DIM_1D_ARRAY = 2,
    NVMTL_STEX_DIM_2D_ARRAY = 3,
    NVMTL_STEX_DIM_3D = 4,
    NVMTL_STEX_DIM_CUBE = 5,
    NVMTL_STEX_DIM_CUBE_ARRAY = 6,
    NVMTL_STEX_DIM_COUNT = 7
} nvmtl_stex_dim;

typedef enum {
    NVMTL_DUMMY_BACKING_1D = 0,          /* 1x1 1D image, 1 layer -> 1D & 1D_ARRAY views */
    NVMTL_DUMMY_BACKING_2D_CUBE = 1,     /* 1x1 2D image, 6 layers + CUBE_COMPAT -> 2D, 2D_ARRAY, CUBE, CUBE_ARRAY */
    NVMTL_DUMMY_BACKING_3D = 2,          /* 1x1x1 3D image, 1 layer -> 3D view */
    NVMTL_DUMMY_BACKING_COUNT = 3
} nvmtl_dummy_backing;

/* Maps SPIR-V OpTypeImage (Dim, Arrayed) to nvmtl_stex_dim.
 * SPIR-V Dim: 0=1D, 1=2D, 2=3D, 3=Cube, 4=Rect, 5=Buffer, 6=SubpassData. */
static inline uint8_t nvmtl_stex_dim_from_spv(uint32_t spv_dim, uint32_t arrayed)
{
    switch (spv_dim) {
    case 0u: return (uint8_t)(arrayed ? NVMTL_STEX_DIM_1D_ARRAY : NVMTL_STEX_DIM_1D);
    case 1u: return (uint8_t)(arrayed ? NVMTL_STEX_DIM_2D_ARRAY : NVMTL_STEX_DIM_2D);
    case 2u: return (uint8_t)NVMTL_STEX_DIM_3D;
    case 3u: return (uint8_t)(arrayed ? NVMTL_STEX_DIM_CUBE_ARRAY : NVMTL_STEX_DIM_CUBE);
    default: return (uint8_t)NVMTL_STEX_DIM_2D;
    }
}

static inline uint32_t nvmtl_stex_dim_to_vk_view_type(uint8_t dim)
{
    switch ((nvmtl_stex_dim)dim) {
    case NVMTL_STEX_DIM_1D:         return NVMTL_VK_VIEW_TYPE_1D;
    case NVMTL_STEX_DIM_1D_ARRAY:   return NVMTL_VK_VIEW_TYPE_1D_ARRAY;
    case NVMTL_STEX_DIM_2D_ARRAY:   return NVMTL_VK_VIEW_TYPE_2D_ARRAY;
    case NVMTL_STEX_DIM_3D:         return NVMTL_VK_VIEW_TYPE_3D;
    case NVMTL_STEX_DIM_CUBE:       return NVMTL_VK_VIEW_TYPE_CUBE;
    case NVMTL_STEX_DIM_CUBE_ARRAY: return NVMTL_VK_VIEW_TYPE_CUBE_ARRAY;
    case NVMTL_STEX_DIM_2D:
    default:                        return NVMTL_VK_VIEW_TYPE_2D;
    }
}

static inline nvmtl_dummy_backing nvmtl_stex_dim_backing(uint8_t dim)
{
    switch ((nvmtl_stex_dim)dim) {
    case NVMTL_STEX_DIM_1D:
    case NVMTL_STEX_DIM_1D_ARRAY:
        return NVMTL_DUMMY_BACKING_1D;
    case NVMTL_STEX_DIM_3D:
        return NVMTL_DUMMY_BACKING_3D;
    case NVMTL_STEX_DIM_2D:
    case NVMTL_STEX_DIM_2D_ARRAY:
    case NVMTL_STEX_DIM_CUBE:
    case NVMTL_STEX_DIM_CUBE_ARRAY:
    default:
        return NVMTL_DUMMY_BACKING_2D_CUBE;
    }
}

static inline uint32_t nvmtl_stex_dim_view_layers(uint8_t dim)
{
    switch ((nvmtl_stex_dim)dim) {
    case NVMTL_STEX_DIM_CUBE:
    case NVMTL_STEX_DIM_CUBE_ARRAY:
        return 6u;
    default:
        return 1u;
    }
}

/* Extracts per-slot storage-image dimensions for bindings 480..607 from a
 * SPIR-V module. Unmentioned or malformed slots stay NVMTL_STEX_DIM_2D (0).
 * Handles both scalar variables and descriptor arrays (OpTypeArray /
 * OpTypeRuntimeArray) using the same band-clamping semantics as
 * nvmtl_spirv_desc.h. */
static inline void nvmtl_spirv_stex_dims_impl(const void *p, size_t n, uint8_t out[NVMTL_SD_NSTEX])
{
    memset(out, (int)NVMTL_STEX_DIM_2D, NVMTL_SD_NSTEX);
    const uint32_t *w = (const uint32_t *)p;
    const size_t nw = n / 4u;
    if (!p || nw < 5u || w[0] != 0x07230203u) return;

    nvmtl_sd_map m;
    if (!nvmtl_sd_parse(p, n, &m)) return;

    /* nvmtl_sd_parse stores OpTypeImage Dim in node->a, but does not retain the
     * Arrayed operand (w[i+5]). Re-scan OpTypeImage instructions once to fill
     * node->b with Arrayed (0 or 1) for NVMTL_SD_IMAGE nodes. */
    for (size_t i = 5u; i < nw;) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > nw) break;
        if (op == 25u && wc >= 6u) {
            nvmtl_sd_node *e = nvmtl_sd_insert(&m, w[i + 1u]);
            if (e && e->kind == NVMTL_SD_IMAGE) e->b = w[i + 5u] ? 1u : 0u;
        }
        i += wc;
    }

    for (uint32_t k = 0u; k < m.cap; k++) {
        const nvmtl_sd_node *e = &m.node[k];
        if (!e->used || !e->has_binding) continue;
        if (e->has_set && e->set == 2u) continue;
        const uint32_t b = e->binding;
        if (b < NVMTL_SD_STEX_BINDING_NUMBER ||
            b >= NVMTL_SD_STEX_BINDING_NUMBER + NVMTL_SD_NSTEX) continue;
        if (e->kind != NVMTL_SD_VARIABLE) continue;

        const nvmtl_sd_node *t = nvmtl_sd_lookup(&m, e->a);
        if (!t || t->kind != NVMTL_SD_POINTER) continue;
        t = nvmtl_sd_lookup(&m, t->a);
        uint64_t total = 1u;
        int known = 1;
        while (t && (t->kind == NVMTL_SD_ARRAY || t->kind == NVMTL_SD_RUNTIME_ARRAY)) {
            if (t->kind == NVMTL_SD_RUNTIME_ARRAY || !t->c || !t->b) known = 0;
            else total *= t->b;
            if (total > 0x100000u) known = 0;
            t = nvmtl_sd_lookup(&m, t->a);
        }
        if (!t || t->kind != NVMTL_SD_IMAGE || t->a == 5u) continue; /* skip Dim == Buffer */

        uint32_t start = 0u, end = 0u;
        if (!nvmtl_sd_band_span(b, known ? (uint32_t)total : 0u, &start, &end)) continue;
        const uint8_t dim = nvmtl_stex_dim_from_spv(t->a, t->b);
        for (uint32_t slot = start; slot < end; slot++) {
            out[slot - NVMTL_SD_STEX_BINDING_NUMBER] = dim;
        }
    }
    free(m.node);
}

/* Picks the matching dummy view from the per-dimension view table, falling back
 * to the 2D dummy view if the specialized view is absent. */
static inline void *nvmtl_dummy_stex_view_for_dim(uint8_t dim,
                                                  void *const views[NVMTL_STEX_DIM_COUNT],
                                                  void *fallback_2d)
{
    if (dim < NVMTL_STEX_DIM_COUNT && views && views[dim]) return views[dim];
    return fallback_2d;
}

/* Returns 1 if the cached descriptor set's storage-texture dimensions match the
 * incoming pipeline for every slot in [0, hi). A mismatch (e.g. pipeline A had
 * an unbound 2D storage slot 0 and pipeline B declares an unbound 2DArray
 * storage slot 0) must prevent stale descriptor-set reuse and force the
 * differing slots to be rewritten instead of copied. */
static inline int nvmtl_stex_dims_match(const uint8_t last_dim[NVMTL_SD_NSTEX],
                                        const uint8_t want_dim[NVMTL_SD_NSTEX],
                                        uint32_t hi,
                                        uint64_t chg_out[NVMTL_SD_BIND_WORDS])
{
    if (hi > NVMTL_SD_NSTEX) hi = NVMTL_SD_NSTEX;
    int same = 1;
    for (uint32_t j = 0u; j < hi; j++) {
        if (last_dim[j] != want_dim[j]) {
            same = 0;
            if (chg_out) nvmtl_sd_bind_chg_set(chg_out, NVMTL_SD_STEX_BASE + j);
        }
    }
    return same;
}

/* ============================================================================
 * 3. Multi-Pipeline Switching (G12) & 4x MSAA + DEPTH32F State Isolation
 * ============================================================================ */

typedef struct {
    const void *pipe;
    const void *layout;
    uint32_t tess;
    uint32_t has_depth;
    uint32_t has_stencil;
    uint32_t vin_dyn;
    uint32_t fetch_mask;
    uint32_t fetch_zero;
    uint32_t stencil_emu;
    uint32_t samples;
} nvmtl_g12_pipe_state;

typedef struct {
    int rebind_pipeline;
    int invalidate_graphics_sets;
    int reapply_depth_stencil;
    int reapply_cull_and_viewport;
    int reapply_sample_locations;
    int reset_tess_topology;
    int clear_stale_semu;
    int clear_stale_fetch_draw;
} nvmtl_g12_switch_plan;

/* Computes which dynamic states and descriptor caches must be refreshed when
 * switching from `prev` to `next` inside the same MTLRenderCommandEncoder
 * (G12 multi-pipeline path). */
static inline void nvmtl_g12_plan_switch(const nvmtl_g12_pipe_state *prev,
                                         const nvmtl_g12_pipe_state *next,
                                         nvmtl_g12_switch_plan *out)
{
    memset(out, 0, sizeof *out);
    if (!next) return;
    if (!prev || !prev->pipe || prev->pipe != next->pipe) {
        out->rebind_pipeline = 1;
    } else {
        return;
    }

    const int layout_changed = !prev || prev->layout != next->layout;
    const int tess_changed = !prev || (prev->tess != next->tess);
    const int fetch_changed = !prev || (prev->fetch_mask != next->fetch_mask) ||
                              (prev->fetch_zero != next->fetch_zero);
    const int semu_changed = !prev || (prev->stencil_emu != next->stencil_emu);
    const int vin_dyn_changed = !prev || ((prev->vin_dyn != 0u) != (next->vin_dyn != 0u));

    if (layout_changed || tess_changed || fetch_changed || semu_changed) {
        out->invalidate_graphics_sets = 1;
    }
    if (next->has_depth || next->has_stencil) {
        out->reapply_depth_stencil = 1;
    }
    /* Reapply viewport/scissor/cull across pipeline switches when dynamic state
     * sets differ (e.g. vin_dyn, tessellation, or depth/stencil presence). */
    if (tess_changed || vin_dyn_changed || layout_changed) {
        out->reapply_cull_and_viewport = 1;
    }
    if (next->samples > 1u) {
        out->reapply_sample_locations = 1;
    }
    if (prev && prev->tess && !next->tess) {
        out->reset_tess_topology = 1;
    }
    if (!next->stencil_emu) {
        out->clear_stale_semu = 1;
    }
    if (!next->fetch_mask) {
        out->clear_stale_fetch_draw = 1;
    }
}

/* Determines whether an attachment resting in `current_layout` must be
 * explicitly transitioned before vkCmdBeginRenderPass when the render pass
 * declares LOAD (which expects `expected_initial_layout`, e.g.
 * TRANSFER_SRC_OPTIMAL for color or DEPTH_STENCIL_ATTACHMENT_OPTIMAL for
 * depth/stencil, including 4x MSAA color + DEPTH32F).
 *
 * Returns 1 when a pre-pass image memory barrier is required, 0 otherwise.
 * Note: UNDEFINED is excluded because a LOAD on a never-written image would
 * discard nothing extra vs the render pass's initial layout, whereas GENERAL
 * or SHADER_READ_ONLY_OPTIMAL holds real data that MUST be preserved across
 * the layout transition into the render pass's declared initialLayout. */
static inline int nvmtl_pass_load_needs_pre_barrier(int is_load,
                                                    uint32_t current_layout,
                                                    uint32_t expected_initial_layout)
{
    if (!is_load) return 0;
    if (current_layout == expected_initial_layout) return 0;
    if (current_layout == NVMTL_VK_LAYOUT_UNDEFINED) return 0;
    return 1;
}

#endif /* NVMTL_SRGB_STORAGE_COMPAT_H */
