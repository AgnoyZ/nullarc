/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#pragma once
#include <stdint.h>

/*
 * Metal vertex amplification -> Vulkan multiview planning.
 *
 * Metal's setVertexAmplificationCount:viewMappings: describes, per amplified
 * view, which render-target slice and which viewport that view writes. Vulkan
 * VK_KHR_multiview expresses the same draw as one render pass whose subpass
 * viewMask selects N layers of a layered attachment, with one viewport per
 * view (gl_ViewportIndex). This header turns the Metal mapping into that plan
 * and rejects mappings the plugin cannot carry.
 *
 * Status on the live 780M stack (2026-12-14): the Vulkan half is available
 * (VK_KHR_multiview, maxMultiviewViewCount=8 on RADV gfx1103), but the
 * deployed libnvmtl_translate.dylib does not lower Metal's
 * [[amplification_id]] to SPIR-V BuiltIn ViewIndex (its 2.4.1/native wrapper
 * ABI has no vertex-amplification option). A shader carrying the attribute
 * compiles, but the translated SPIR-V substitutes constants 0 for
 * amplification_id and 1 for amplification_count and declares no ViewIndex
 * builtin, so both amplified views would draw identical geometry. The plugin
 * therefore keeps supportsVertexAmplificationCount:2 NO until the translator
 * carries it. This planner is the tested core the render encoder will use
 * once it does.
 */

#define NVMTL_VA_MAX_VIEWS 2u /* Metal documents at most two amplified views. */

typedef struct {
    /* MTLVertexAmplificationViewMapping: added to the render-target array index. */
    uint32_t render_target_array_index_offset;
    /* Added to the viewport array index. */
    uint32_t viewport_array_index_offset;
} nvmtl_va_mapping;

typedef struct {
    uint32_t count;
    uint32_t view_mask; /* (1u << count) - 1 when valid. */
    nvmtl_va_mapping map[NVMTL_VA_MAX_VIEWS];
    uint32_t max_render_target_offset;
    uint32_t max_viewport_offset;
} nvmtl_va_plan;

/* Device limits that bound the Metal offsets the plugin can carry. */
typedef struct {
    uint32_t max_render_target_layers; /* >= count + largest render-target offset */
    uint32_t max_viewports;            /* > 1 only when the device reports a multi-viewport limit */
} nvmtl_va_limits;

/*
 * Returns 0 and fills `out` when the mapping is carryable, -1 otherwise.
 *   - count 0 or > 2 is refused;
 *   - count 1 is the identity path: the mask is 1 and the mapping is ignored,
 *     matching Metal, which requires no amplification state for one view;
 *   - count 2 needs `mappings`, every render-target offset must stay inside
 *     max_render_target_layers, every viewport offset inside max_viewports,
 *     and the two views must address different render-target slices.
 */
static inline int nvmtl_va_plan_make(uint32_t count, const nvmtl_va_mapping *mappings,
                                     const nvmtl_va_limits *limits, nvmtl_va_plan *out)
{
    if (!out || !limits || count == 0 || count > NVMTL_VA_MAX_VIEWS) return -1;
    out->count = count;
    out->view_mask = (count == 1) ? 1u : 3u;
    out->map[0] = (nvmtl_va_mapping){0, 0};
    out->map[1] = (nvmtl_va_mapping){0, 0};
    out->max_render_target_offset = 0;
    out->max_viewport_offset = 0;
    if (count == 1) return 0;
    if (!mappings) return -1;
    const uint32_t min_layers = count; /* layer 0 must exist for view 0 */
    if (limits->max_render_target_layers < min_layers || limits->max_viewports == 0) return -1;
    for (uint32_t i = 0; i < count; i++) {
        out->map[i] = mappings[i];
        if (mappings[i].render_target_array_index_offset >= limits->max_render_target_layers) return -1;
        if (mappings[i].viewport_array_index_offset >= limits->max_viewports) return -1;
        if (mappings[i].render_target_array_index_offset > out->max_render_target_offset)
            out->max_render_target_offset = mappings[i].render_target_array_index_offset;
        if (mappings[i].viewport_array_index_offset > out->max_viewport_offset)
            out->max_viewport_offset = mappings[i].viewport_array_index_offset;
    }
    if (out->map[0].render_target_array_index_offset == out->map[1].render_target_array_index_offset) return -1;
    return 0;
}

/* 1 when the plan needs more than the default single viewport. */
static inline int nvmtl_va_needs_viewport_array(const nvmtl_va_plan *p)
{
    return p && p->max_viewport_offset != 0;
}