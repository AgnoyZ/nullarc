/*
 * Offline ASan/UBSan regression tests for src/nmplugin/nvmtl_srgb_storage_compat.h.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors.
 *
 * Synthetic CPU-only coverage for Item 174 (P5-5):
 *   1. sRGB + ShaderWrite mutable storage-view planning (RGBA8Unorm_sRGB /
 *      BGRA8Unorm_sRGB / R8_SRGB / R8G8_SRGB) and fail-closed guards (MSAA,
 *      compressed, A8, linear tiling, missing twin/extended-usage support).
 *   2. View selection & newTextureViewWithPixelFormat: subview storage planning.
 *   3. Dimension-matched dummy storage image pool mapping (1D, 1DArray, 2D,
 *      2DArray, 3D, Cube, CubeArray), SPIR-V OpTypeImage dimension extraction
 *      for scalar/array/runtime-array bindings (480..607), and descriptor-cache
 *      invalidation on unbound storage dimension mismatches.
 *   4. Multi-pipeline switching inside one render encoder (G12) dynamic-state
 *      and descriptor-cache isolation.
 *   5. 4x MSAA + DEPTH32F pre-pass LOAD layout transition decisions.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_srgb_storage_compat.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define CHECK_EQ_U32(got, want) do { \
    g_checks++; \
    uint32_t g_ = (uint32_t)(got), w_ = (uint32_t)(want); \
    if (g_ != w_) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s = %u, want %u\n", __FILE__, __LINE__, #got, g_, w_); \
    } \
} while (0)

/* --- Minimal synthetic SPIR-V builder ------------------------------------ */

typedef struct {
    uint32_t *w;
    size_t n;
    size_t cap;
} spv_buf;

static void spv_push(spv_buf *b, uint32_t v)
{
    if (b->n == b->cap) {
        size_t ncap = b->cap ? b->cap * 2u : 64u;
        uint32_t *nw = (uint32_t *)realloc(b->w, ncap * sizeof(uint32_t));
        if (!nw) abort();
        b->w = nw;
        b->cap = ncap;
    }
    b->w[b->n++] = v;
}

static void spv_init(spv_buf *b, uint32_t bound)
{
    memset(b, 0, sizeof *b);
    spv_push(b, 0x07230203u); /* magic */
    spv_push(b, 0x00010500u); /* SPIR-V 1.5 */
    spv_push(b, 0u);          /* generator */
    spv_push(b, bound);       /* id bound */
    spv_push(b, 0u);          /* schema */
}

static void spv_free(spv_buf *b)
{
    free(b->w);
    memset(b, 0, sizeof *b);
}

static void spv_op(spv_buf *b, uint16_t op, uint16_t wc)
{
    spv_push(b, ((uint32_t)wc << 16) | (uint32_t)op);
}

static void spv_decorate(spv_buf *b, uint32_t id, uint32_t dec, uint32_t val)
{
    spv_op(b, 71u, 4u); /* OpDecorate */
    spv_push(b, id);
    spv_push(b, dec);
    spv_push(b, val);
}

static void spv_type_int(spv_buf *b, uint32_t id, uint32_t width, uint32_t signedness)
{
    spv_op(b, 21u, 4u); /* OpTypeInt */
    spv_push(b, id);
    spv_push(b, width);
    spv_push(b, signedness);
}

static void spv_type_float(spv_buf *b, uint32_t id, uint32_t width)
{
    spv_op(b, 22u, 3u); /* OpTypeFloat */
    spv_push(b, id);
    spv_push(b, width);
}

static void spv_const_u32(spv_buf *b, uint32_t ty, uint32_t id, uint32_t val)
{
    spv_op(b, 43u, 4u); /* OpConstant */
    spv_push(b, ty);
    spv_push(b, id);
    spv_push(b, val);
}

static void spv_type_image(spv_buf *b, uint32_t id, uint32_t sampled_ty,
                           uint32_t dim, uint32_t depth, uint32_t arrayed,
                           uint32_t ms, uint32_t sampled, uint32_t format)
{
    spv_op(b, 25u, 9u); /* OpTypeImage */
    spv_push(b, id);
    spv_push(b, sampled_ty);
    spv_push(b, dim);
    spv_push(b, depth);
    spv_push(b, arrayed);
    spv_push(b, ms);
    spv_push(b, sampled);
    spv_push(b, format);
}

static void spv_type_array(spv_buf *b, uint32_t id, uint32_t elem_ty, uint32_t len_id)
{
    spv_op(b, 28u, 4u); /* OpTypeArray */
    spv_push(b, id);
    spv_push(b, elem_ty);
    spv_push(b, len_id);
}

static void spv_type_runtime_array(spv_buf *b, uint32_t id, uint32_t elem_ty)
{
    spv_op(b, 29u, 3u); /* OpTypeRuntimeArray */
    spv_push(b, id);
    spv_push(b, elem_ty);
}

static void spv_type_pointer(spv_buf *b, uint32_t id, uint32_t sc, uint32_t pointee)
{
    spv_op(b, 32u, 4u); /* OpTypePointer */
    spv_push(b, id);
    spv_push(b, sc);
    spv_push(b, pointee);
}

static void spv_variable(spv_buf *b, uint32_t ptr_ty, uint32_t id, uint32_t sc)
{
    spv_op(b, 59u, 4u); /* OpVariable */
    spv_push(b, ptr_ty);
    spv_push(b, id);
    spv_push(b, sc);
}

/* --- 1. sRGB + ShaderWrite tests ----------------------------------------- */

static void test_srgb_linear_twin_mapping(void)
{
    CHECK_EQ_U32(nvmtl_srgb_linear_twin(NVMTL_VK_FMT_R8G8B8A8_SRGB), NVMTL_VK_FMT_R8G8B8A8_UNORM);
    CHECK_EQ_U32(nvmtl_srgb_linear_twin(NVMTL_VK_FMT_B8G8R8A8_SRGB), NVMTL_VK_FMT_B8G8R8A8_UNORM);
    CHECK_EQ_U32(nvmtl_srgb_linear_twin(NVMTL_VK_FMT_R8_SRGB), NVMTL_VK_FMT_R8_UNORM);
    CHECK_EQ_U32(nvmtl_srgb_linear_twin(NVMTL_VK_FMT_R8G8_SRGB), NVMTL_VK_FMT_R8G8_UNORM);
    CHECK_EQ_U32(nvmtl_srgb_linear_twin(NVMTL_VK_FMT_A8B8G8R8_SRGB_PACK32), NVMTL_VK_FMT_A8B8G8R8_UNORM_PACK32);
    CHECK_EQ_U32(nvmtl_srgb_linear_twin(NVMTL_VK_FMT_R8G8B8A8_UNORM), 0u);
    CHECK_EQ_U32(nvmtl_srgb_linear_twin(0u), 0u);
}

static void test_srgb_storage_plan_rgba8_bgra8(void)
{
    nvmtl_srgb_storage_plan plan;

    /* MTLPixelFormatRGBA8Unorm_sRGB (71) -> VK_FORMAT_R8G8B8A8_SRGB (43) + ShaderWrite */
    nvmtl_srgb_storage_decide(NVMTL_VK_FMT_R8G8B8A8_SRGB,
                              /*want_storage=*/1, /*a8=*/0, /*compressed=*/0,
                              /*samples=*/1u, /*linear_tiling=*/0,
                              /*direct_storage=*/0, /*twin_storage=*/1,
                              /*extended_usage=*/1, &plan);
    CHECK(plan.enable_storage == 1);
    CHECK(plan.needs_extended_usage == 1);
    CHECK(plan.needs_format_list == 1);
    CHECK(plan.primary_view_strip_storage == 1);
    CHECK(plan.needs_separate_storage_view == 1);
    CHECK_EQ_U32(plan.storage_view_fmt, NVMTL_VK_FMT_R8G8B8A8_UNORM);
    CHECK_EQ_U32(plan.format_list[0], NVMTL_VK_FMT_R8G8B8A8_SRGB);
    CHECK_EQ_U32(plan.format_list[1], NVMTL_VK_FMT_R8G8B8A8_UNORM);

    /* MTLPixelFormatBGRA8Unorm_sRGB (81) -> VK_FORMAT_B8G8R8A8_SRGB (50) + ShaderWrite */
    nvmtl_srgb_storage_decide(NVMTL_VK_FMT_B8G8R8A8_SRGB,
                              1, 0, 0, 1u, 0, 0, 1, 1, &plan);
    CHECK(plan.enable_storage == 1);
    CHECK(plan.needs_extended_usage == 1);
    CHECK(plan.needs_format_list == 1);
    CHECK(plan.primary_view_strip_storage == 1);
    CHECK(plan.needs_separate_storage_view == 1);
    CHECK_EQ_U32(plan.storage_view_fmt, NVMTL_VK_FMT_B8G8R8A8_UNORM);
    CHECK_EQ_U32(plan.format_list[0], NVMTL_VK_FMT_B8G8R8A8_SRGB);
    CHECK_EQ_U32(plan.format_list[1], NVMTL_VK_FMT_B8G8R8A8_UNORM);

    /* Direct storage format (RGBA8_UNORM) stays on the direct fast path. */
    nvmtl_srgb_storage_decide(NVMTL_VK_FMT_R8G8B8A8_UNORM,
                              1, 0, 0, 1u, 0, 1, 0, 0, &plan);
    CHECK(plan.enable_storage == 1);
    CHECK(plan.needs_extended_usage == 0);
    CHECK(plan.needs_format_list == 0);
    CHECK(plan.primary_view_strip_storage == 0);
    CHECK(plan.needs_separate_storage_view == 0);
    CHECK_EQ_U32(plan.storage_view_fmt, NVMTL_VK_FMT_R8G8B8A8_UNORM);
}

static void test_srgb_storage_fail_closed(void)
{
    nvmtl_srgb_storage_plan plan;

    /* Not requesting ShaderWrite -> storage off. */
    nvmtl_srgb_storage_decide(NVMTL_VK_FMT_R8G8B8A8_SRGB, 0, 0, 0, 1u, 0, 0, 1, 1, &plan);
    CHECK(plan.enable_storage == 0);

    /* 4x MSAA -> storage off even for sRGB. */
    nvmtl_srgb_storage_decide(NVMTL_VK_FMT_R8G8B8A8_SRGB, 1, 0, 0, 4u, 0, 0, 1, 1, &plan);
    CHECK(plan.enable_storage == 0);

    /* Compressed -> storage off. */
    nvmtl_srgb_storage_decide(NVMTL_VK_FMT_R8G8B8A8_SRGB, 1, 0, 1, 1u, 0, 0, 1, 1, &plan);
    CHECK(plan.enable_storage == 0);

    /* A8 swizzled -> storage off. */
    nvmtl_srgb_storage_decide(NVMTL_VK_FMT_R8_SRGB, 1, 1, 0, 1u, 0, 0, 1, 1, &plan);
    CHECK(plan.enable_storage == 0);

    /* Linear tiling (e.g. IOSurface / linear host-accessible) -> never force mutable extended storage. */
    nvmtl_srgb_storage_decide(NVMTL_VK_FMT_R8G8B8A8_SRGB, 1, 0, 0, 1u, 1, 0, 1, 1, &plan);
    CHECK(plan.enable_storage == 0);

    /* Device lacks linear twin STORAGE_IMAGE support -> fail closed. */
    nvmtl_srgb_storage_decide(NVMTL_VK_FMT_R8G8B8A8_SRGB, 1, 0, 0, 1u, 0, 0, 0, 1, &plan);
    CHECK(plan.enable_storage == 0);

    /* Device lacks EXTENDED_USAGE + MUTABLE_FORMAT image format support -> fail closed. */
    nvmtl_srgb_storage_decide(NVMTL_VK_FMT_R8G8B8A8_SRGB, 1, 0, 0, 1u, 0, 0, 1, 0, &plan);
    CHECK(plan.enable_storage == 0);
}

static void test_srgb_view_selection_and_subviews(void)
{
    int a = 1, b = 2;
    void *primary = &a;
    void *storage = &b;

    CHECK(nvmtl_srgb_select_view(0, primary, storage) == primary);
    CHECK(nvmtl_srgb_select_view(1, primary, storage) == storage);
    CHECK(nvmtl_srgb_select_view(1, primary, NULL) == primary);

    CHECK(nvmtl_view_must_strip_storage(0u, 0, 0) == 0);
    CHECK(nvmtl_view_must_strip_storage(1u, 0, 1) == 0);
    CHECK(nvmtl_view_must_strip_storage(1u, 0, 0) == 1);
    CHECK(nvmtl_view_must_strip_storage(1u, 1, 1) == 1);

    /* Subview: linear UNORM view over an sRGB storage backing -> direct storage, no extra view needed. */
    int can_store = 0, need_sep = 0;
    uint32_t st_fmt = 0u;
    nvmtl_srgb_subview_storage_plan(NVMTL_VK_FMT_R8G8B8A8_UNORM, 0,
                                    /*backing_has_storage=*/1, /*backing_is_mutable=*/1,
                                    /*backing_vpair=*/NVMTL_VK_FMT_R8G8B8A8_UNORM,
                                    /*backing_fmt=*/NVMTL_VK_FMT_R8G8B8A8_SRGB,
                                    /*view_direct=*/1, /*twin_direct=*/0,
                                    &can_store, &need_sep, &st_fmt);
    CHECK(can_store == 1 && need_sep == 0 && st_fmt == NVMTL_VK_FMT_R8G8B8A8_UNORM);

    /* Subview: sRGB view over an sRGB storage backing -> separate UNORM storage view needed. */
    nvmtl_srgb_subview_storage_plan(NVMTL_VK_FMT_R8G8B8A8_SRGB, 0,
                                    1, 1, NVMTL_VK_FMT_R8G8B8A8_UNORM, NVMTL_VK_FMT_R8G8B8A8_SRGB,
                                    0, 1, &can_store, &need_sep, &st_fmt);
    CHECK(can_store == 1 && need_sep == 1 && st_fmt == NVMTL_VK_FMT_R8G8B8A8_UNORM);

    /* Subview: sRGB view over a linear UNORM mutable storage backing -> separate UNORM storage view allowed. */
    nvmtl_srgb_subview_storage_plan(NVMTL_VK_FMT_R8G8B8A8_SRGB, 0,
                                    1, 1, NVMTL_VK_FMT_R8G8B8A8_SRGB, NVMTL_VK_FMT_R8G8B8A8_UNORM,
                                    0, 1, &can_store, &need_sep, &st_fmt);
    CHECK(can_store == 1 && need_sep == 1 && st_fmt == NVMTL_VK_FMT_R8G8B8A8_UNORM);

    /* Subview: sRGB view over non-mutable backing -> cannot store. */
    nvmtl_srgb_subview_storage_plan(NVMTL_VK_FMT_R8G8B8A8_SRGB, 0,
                                    1, 0, 0u, NVMTL_VK_FMT_R8G8B8A8_UNORM,
                                    0, 1, &can_store, &need_sep, &st_fmt);
    CHECK(can_store == 0 && need_sep == 0 && st_fmt == 0u);

    /* Subview: BGRA_sRGB over an RGBA_sRGB backing whose format list only allows RGBA_UNORM -> refused. */
    nvmtl_srgb_subview_storage_plan(NVMTL_VK_FMT_B8G8R8A8_SRGB, 0,
                                    1, 1, NVMTL_VK_FMT_R8G8B8A8_UNORM, NVMTL_VK_FMT_R8G8B8A8_SRGB,
                                    0, 1, &can_store, &need_sep, &st_fmt);
    CHECK(can_store == 0 && need_sep == 0 && st_fmt == 0u);
}

/* --- 2. Dummy storage texture pool & SPIR-V OpTypeImage tests ------------ */

static void test_dummy_stex_dim_tables(void)
{
    CHECK_EQ_U32(nvmtl_stex_dim_from_spv(0u, 0u), NVMTL_STEX_DIM_1D);
    CHECK_EQ_U32(nvmtl_stex_dim_from_spv(0u, 1u), NVMTL_STEX_DIM_1D_ARRAY);
    CHECK_EQ_U32(nvmtl_stex_dim_from_spv(1u, 0u), NVMTL_STEX_DIM_2D);
    CHECK_EQ_U32(nvmtl_stex_dim_from_spv(1u, 1u), NVMTL_STEX_DIM_2D_ARRAY);
    CHECK_EQ_U32(nvmtl_stex_dim_from_spv(2u, 0u), NVMTL_STEX_DIM_3D);
    CHECK_EQ_U32(nvmtl_stex_dim_from_spv(3u, 0u), NVMTL_STEX_DIM_CUBE);
    CHECK_EQ_U32(nvmtl_stex_dim_from_spv(3u, 1u), NVMTL_STEX_DIM_CUBE_ARRAY);
    CHECK_EQ_U32(nvmtl_stex_dim_from_spv(99u, 0u), NVMTL_STEX_DIM_2D);

    CHECK_EQ_U32(nvmtl_stex_dim_to_vk_view_type(NVMTL_STEX_DIM_1D), NVMTL_VK_VIEW_TYPE_1D);
    CHECK_EQ_U32(nvmtl_stex_dim_to_vk_view_type(NVMTL_STEX_DIM_1D_ARRAY), NVMTL_VK_VIEW_TYPE_1D_ARRAY);
    CHECK_EQ_U32(nvmtl_stex_dim_to_vk_view_type(NVMTL_STEX_DIM_2D), NVMTL_VK_VIEW_TYPE_2D);
    CHECK_EQ_U32(nvmtl_stex_dim_to_vk_view_type(NVMTL_STEX_DIM_2D_ARRAY), NVMTL_VK_VIEW_TYPE_2D_ARRAY);
    CHECK_EQ_U32(nvmtl_stex_dim_to_vk_view_type(NVMTL_STEX_DIM_3D), NVMTL_VK_VIEW_TYPE_3D);
    CHECK_EQ_U32(nvmtl_stex_dim_to_vk_view_type(NVMTL_STEX_DIM_CUBE), NVMTL_VK_VIEW_TYPE_CUBE);
    CHECK_EQ_U32(nvmtl_stex_dim_to_vk_view_type(NVMTL_STEX_DIM_CUBE_ARRAY), NVMTL_VK_VIEW_TYPE_CUBE_ARRAY);

    CHECK(nvmtl_stex_dim_backing(NVMTL_STEX_DIM_1D) == NVMTL_DUMMY_BACKING_1D);
    CHECK(nvmtl_stex_dim_backing(NVMTL_STEX_DIM_1D_ARRAY) == NVMTL_DUMMY_BACKING_1D);
    CHECK(nvmtl_stex_dim_backing(NVMTL_STEX_DIM_2D) == NVMTL_DUMMY_BACKING_2D_CUBE);
    CHECK(nvmtl_stex_dim_backing(NVMTL_STEX_DIM_2D_ARRAY) == NVMTL_DUMMY_BACKING_2D_CUBE);
    CHECK(nvmtl_stex_dim_backing(NVMTL_STEX_DIM_CUBE) == NVMTL_DUMMY_BACKING_2D_CUBE);
    CHECK(nvmtl_stex_dim_backing(NVMTL_STEX_DIM_CUBE_ARRAY) == NVMTL_DUMMY_BACKING_2D_CUBE);
    CHECK(nvmtl_stex_dim_backing(NVMTL_STEX_DIM_3D) == NVMTL_DUMMY_BACKING_3D);

    CHECK_EQ_U32(nvmtl_stex_dim_view_layers(NVMTL_STEX_DIM_CUBE), 6u);
    CHECK_EQ_U32(nvmtl_stex_dim_view_layers(NVMTL_STEX_DIM_CUBE_ARRAY), 6u);
    CHECK_EQ_U32(nvmtl_stex_dim_view_layers(NVMTL_STEX_DIM_2D_ARRAY), 1u);

    int tags[NVMTL_STEX_DIM_COUNT];
    void *views[NVMTL_STEX_DIM_COUNT] = { NULL };
    for (int i = 0; i < NVMTL_STEX_DIM_COUNT; i++) {
        tags[i] = i + 100;
        views[i] = &tags[i];
    }
    int fb = 999;
    CHECK(nvmtl_dummy_stex_view_for_dim(NVMTL_STEX_DIM_3D, views, &fb) == &tags[NVMTL_STEX_DIM_3D]);
    CHECK(nvmtl_dummy_stex_view_for_dim(NVMTL_STEX_DIM_CUBE_ARRAY, views, &fb) == &tags[NVMTL_STEX_DIM_CUBE_ARRAY]);
    views[NVMTL_STEX_DIM_3D] = NULL;
    CHECK(nvmtl_dummy_stex_view_for_dim(NVMTL_STEX_DIM_3D, views, &fb) == &fb);
    CHECK(nvmtl_dummy_stex_view_for_dim(250u, views, &fb) == &fb);
}

static void test_spirv_stex_dims_extraction(void)
{
    spv_buf b;
    spv_init(&b, 64u);

    /* Decorations:
     *   var 20 -> binding 480 (slot 0): 1D
     *   var 21 -> binding 481 (slot 1): 2DArray
     *   var 22 -> binding 482 (slot 2): 3D
     *   var 23 -> binding 483 (slot 3): Cube
     *   var 24 -> binding 484 (slot 4..7): array[4] of CubeArray
     *   var 25 -> binding 488 (slot 8): Dim=Buffer (ignored -> stays 2D)
     *   var 26 -> set 2, binding 489 (slot 9): set 2 ignored -> stays 2D
     *   var 27 -> binding 606 (slot 126..127): runtime array of 1DArray (clamped to end of band)
     */
    spv_decorate(&b, 20u, 33u, 480u);
    spv_decorate(&b, 21u, 33u, 481u);
    spv_decorate(&b, 22u, 33u, 482u);
    spv_decorate(&b, 23u, 33u, 483u);
    spv_decorate(&b, 24u, 33u, 484u);
    spv_decorate(&b, 25u, 33u, 488u);
    spv_decorate(&b, 26u, 34u, 2u);   /* DescriptorSet = 2 */
    spv_decorate(&b, 26u, 33u, 489u);
    spv_decorate(&b, 27u, 33u, 606u);

    /* Types */
    spv_type_float(&b, 1u, 32u);
    spv_type_int(&b, 2u, 32u, 0u);
    spv_const_u32(&b, 2u, 3u, 4u); /* array length = 4 */

    spv_type_image(&b, 10u, 1u, 0u, 0u, 0u, 0u, 2u, 4u); /* 1D */
    spv_type_image(&b, 11u, 1u, 1u, 0u, 1u, 0u, 2u, 4u); /* 2DArray */
    spv_type_image(&b, 12u, 1u, 2u, 0u, 0u, 0u, 2u, 4u); /* 3D */
    spv_type_image(&b, 13u, 1u, 3u, 0u, 0u, 0u, 2u, 4u); /* Cube */
    spv_type_image(&b, 14u, 1u, 3u, 0u, 1u, 0u, 2u, 4u); /* CubeArray */
    spv_type_image(&b, 15u, 1u, 5u, 0u, 0u, 0u, 2u, 4u); /* Buffer (ignored) */
    spv_type_image(&b, 16u, 1u, 0u, 0u, 1u, 0u, 2u, 4u); /* 1DArray */

    spv_type_array(&b, 17u, 14u, 3u);         /* CubeArray[4] */
    spv_type_runtime_array(&b, 18u, 16u);     /* 1DArray[] */

    spv_type_pointer(&b, 30u, 0u, 10u);
    spv_type_pointer(&b, 31u, 0u, 11u);
    spv_type_pointer(&b, 32u, 0u, 12u);
    spv_type_pointer(&b, 33u, 0u, 13u);
    spv_type_pointer(&b, 34u, 0u, 17u);
    spv_type_pointer(&b, 35u, 0u, 15u);
    spv_type_pointer(&b, 36u, 0u, 12u);
    spv_type_pointer(&b, 37u, 0u, 18u);

    spv_variable(&b, 30u, 20u, 0u);
    spv_variable(&b, 31u, 21u, 0u);
    spv_variable(&b, 32u, 22u, 0u);
    spv_variable(&b, 33u, 23u, 0u);
    spv_variable(&b, 34u, 24u, 0u);
    spv_variable(&b, 35u, 25u, 0u);
    spv_variable(&b, 36u, 26u, 0u);
    spv_variable(&b, 37u, 27u, 0u);

    uint8_t dims[NVMTL_SD_NSTEX];
    nvmtl_spirv_stex_dims_impl(b.w, b.n * sizeof(uint32_t), dims);

    CHECK_EQ_U32(dims[0], NVMTL_STEX_DIM_1D);
    CHECK_EQ_U32(dims[1], NVMTL_STEX_DIM_2D_ARRAY);
    CHECK_EQ_U32(dims[2], NVMTL_STEX_DIM_3D);
    CHECK_EQ_U32(dims[3], NVMTL_STEX_DIM_CUBE);
    CHECK_EQ_U32(dims[4], NVMTL_STEX_DIM_CUBE_ARRAY);
    CHECK_EQ_U32(dims[5], NVMTL_STEX_DIM_CUBE_ARRAY);
    CHECK_EQ_U32(dims[6], NVMTL_STEX_DIM_CUBE_ARRAY);
    CHECK_EQ_U32(dims[7], NVMTL_STEX_DIM_CUBE_ARRAY);
    CHECK_EQ_U32(dims[8], NVMTL_STEX_DIM_2D);  /* Buffer ignored */
    CHECK_EQ_U32(dims[9], NVMTL_STEX_DIM_2D);  /* Set 2 ignored */
    CHECK_EQ_U32(dims[10], NVMTL_STEX_DIM_2D); /* Unmentioned default */
    CHECK_EQ_U32(dims[126], NVMTL_STEX_DIM_1D_ARRAY);
    CHECK_EQ_U32(dims[127], NVMTL_STEX_DIM_1D_ARRAY);

    /* Truncated / bad magic safety */
    uint32_t bad[5] = { 0xdeadbeefu, 0u, 0u, 0u, 0u };
    nvmtl_spirv_stex_dims_impl(bad, sizeof bad, dims);
    CHECK_EQ_U32(dims[0], NVMTL_STEX_DIM_2D);
    nvmtl_spirv_stex_dims_impl(NULL, 0u, dims);
    CHECK_EQ_U32(dims[0], NVMTL_STEX_DIM_2D);

    spv_free(&b);
}

static void test_stex_dims_cache_mismatch(void)
{
    uint8_t prev[NVMTL_SD_NSTEX];
    uint8_t next[NVMTL_SD_NSTEX];
    uint64_t chg[NVMTL_SD_BIND_WORDS];

    memset(prev, NVMTL_STEX_DIM_2D, sizeof prev);
    memset(next, NVMTL_STEX_DIM_2D, sizeof next);
    memset(chg, 0, sizeof chg);

    CHECK(nvmtl_stex_dims_match(prev, next, 16u, chg) == 1);
    for (int i = 0; i < NVMTL_SD_BIND_WORDS; i++) CHECK(chg[i] == 0ull);

    /* Pipeline B changes unbound slot 0 to 2DArray and slot 5 to 3D */
    next[0] = NVMTL_STEX_DIM_2D_ARRAY;
    next[5] = NVMTL_STEX_DIM_3D;
    CHECK(nvmtl_stex_dims_match(prev, next, 16u, chg) == 0);
    const uint32_t s0 = NVMTL_SD_STEX_BASE + 0u;
    const uint32_t s5 = NVMTL_SD_STEX_BASE + 5u;
    const uint32_t s1 = NVMTL_SD_STEX_BASE + 1u;
    CHECK(((chg[s0 >> 6] >> (s0 & 63u)) & 1ull) == 1ull);
    CHECK(((chg[s5 >> 6] >> (s5 & 63u)) & 1ull) == 1ull);
    CHECK(((chg[s1 >> 6] >> (s1 & 63u)) & 1ull) == 0ull);
}

/* --- 3. Multi-pipeline G12 & 4x MSAA + DEPTH32F tests -------------------- */

static void test_g12_multi_pipeline_switch_isolation(void)
{
    int p1 = 1, p2 = 2, l1 = 10, l2 = 20;
    nvmtl_g12_pipe_state a = { &p1, &l1, /*tess=*/1, /*depth=*/1, /*stencil=*/0, /*vin_dyn=*/1, /*fetch_mask=*/0x3u, /*fetch_zero=*/0u, /*stencil_emu=*/1u, /*samples=*/4u };
    nvmtl_g12_pipe_state b = { &p2, &l2, /*tess=*/0, /*depth=*/1, /*stencil=*/1, /*vin_dyn=*/0, /*fetch_mask=*/0u, /*fetch_zero=*/0u, /*stencil_emu=*/0u, /*samples=*/4u };
    nvmtl_g12_switch_plan plan;

    /* Same pipeline: no-op */
    nvmtl_g12_plan_switch(&a, &a, &plan);
    CHECK(plan.rebind_pipeline == 0);
    CHECK(plan.invalidate_graphics_sets == 0);
    CHECK(plan.reset_tess_topology == 0);

    /* Tess + fetch + stencil_emu + 4x MSAA -> non-tess + depth/stencil + different layout + 4x MSAA */
    nvmtl_g12_plan_switch(&a, &b, &plan);
    CHECK(plan.rebind_pipeline == 1);
    CHECK(plan.invalidate_graphics_sets == 1);
    CHECK(plan.reapply_depth_stencil == 1);
    CHECK(plan.reapply_cull_and_viewport == 1);
    CHECK(plan.reapply_sample_locations == 1);
    CHECK(plan.reset_tess_topology == 1);
    CHECK(plan.clear_stale_semu == 1);
    CHECK(plan.clear_stale_fetch_draw == 1);

    /* Non-tess -> non-tess, same layout, no depth/stencil, 1x sample: sets stay valid, no MSAA sample locs */
    nvmtl_g12_pipe_state c1 = { &p1, &l1, 0, 0, 0, 0, 0u, 0u, 0u, 1u };
    nvmtl_g12_pipe_state c2 = { &p2, &l1, 0, 0, 0, 0, 0u, 0u, 0u, 1u };
    nvmtl_g12_plan_switch(&c1, &c2, &plan);
    CHECK(plan.rebind_pipeline == 1);
    CHECK(plan.invalidate_graphics_sets == 0);
    CHECK(plan.reapply_depth_stencil == 0);
    CHECK(plan.reapply_cull_and_viewport == 0);
    CHECK(plan.reapply_sample_locations == 0);
    CHECK(plan.reset_tess_topology == 0);
}

static void test_msaa_depth32f_pre_pass_load_barriers(void)
{
    /* Color attachment (e.g. RGBA8_sRGB or 4x MSAA color) written by storage (GENERAL) or sampled (SHADER_READ_ONLY):
     * LOAD pass expects TRANSFER_SRC_OPTIMAL -> pre-barrier REQUIRED. */
    CHECK(nvmtl_pass_load_needs_pre_barrier(1, NVMTL_VK_LAYOUT_GENERAL, NVMTL_VK_LAYOUT_TRANSFER_SRC_OPTIMAL) == 1);
    CHECK(nvmtl_pass_load_needs_pre_barrier(1, NVMTL_VK_LAYOUT_SHADER_READ_ONLY_OPTIMAL, NVMTL_VK_LAYOUT_TRANSFER_SRC_OPTIMAL) == 1);
    CHECK(nvmtl_pass_load_needs_pre_barrier(1, NVMTL_VK_LAYOUT_TRANSFER_SRC_OPTIMAL, NVMTL_VK_LAYOUT_TRANSFER_SRC_OPTIMAL) == 0);
    CHECK(nvmtl_pass_load_needs_pre_barrier(1, NVMTL_VK_LAYOUT_UNDEFINED, NVMTL_VK_LAYOUT_TRANSFER_SRC_OPTIMAL) == 0);
    CHECK(nvmtl_pass_load_needs_pre_barrier(0, NVMTL_VK_LAYOUT_GENERAL, NVMTL_VK_LAYOUT_TRANSFER_SRC_OPTIMAL) == 0);

    /* 4x MSAA DEPTH32F sampled by an earlier pass (SHADER_READ_ONLY_OPTIMAL) or GENERAL ->
     * LOAD pass expects DEPTH_STENCIL_ATTACHMENT_OPTIMAL -> pre-barrier REQUIRED. */
    CHECK(nvmtl_pass_load_needs_pre_barrier(1, NVMTL_VK_LAYOUT_SHADER_READ_ONLY_OPTIMAL, NVMTL_VK_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) == 1);
    CHECK(nvmtl_pass_load_needs_pre_barrier(1, NVMTL_VK_LAYOUT_GENERAL, NVMTL_VK_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) == 1);
    CHECK(nvmtl_pass_load_needs_pre_barrier(1, NVMTL_VK_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, NVMTL_VK_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) == 0);
    CHECK(nvmtl_pass_load_needs_pre_barrier(0, NVMTL_VK_LAYOUT_SHADER_READ_ONLY_OPTIMAL, NVMTL_VK_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) == 0);
}

int main(void)
{
    test_srgb_linear_twin_mapping();
    test_srgb_storage_plan_rgba8_bgra8();
    test_srgb_storage_fail_closed();
    test_srgb_view_selection_and_subviews();
    test_dummy_stex_dim_tables();
    test_spirv_stex_dims_extraction();
    test_stex_dims_cache_mismatch();
    test_g12_multi_pipeline_switch_isolation();
    test_msaa_depth32f_pre_pass_load_barriers();

    if (g_failures) {
        fprintf(stderr, "test_nmplugin_srgb_storage_compat: %d/%d FAILED\n", g_failures, g_checks);
        return 1;
    }
    printf("test_nmplugin_srgb_storage_compat: PASS (%d checks)\n", g_checks);
    return 0;
}
