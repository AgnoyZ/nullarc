/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: MIT
 *
 * test_item309_g2_runtime_adapter.c - Item 309 stage 3B CPU-only tests for the
 * production G2 runtime adapter:
 *   - real producer structs (nvmtl_g2_runtime_pipeline,
 *     nvmtl_g2_runtime_depth_stencil, nvmtl_g2_runtime_depth_attachment,
 *     nvmtl_g1_runtime_compiled_shader) -> normalized shape inputs ->
 *     nvmtl_g2_backend_build_and_commit() with the in-tree store adapter;
 *   - direct normalized-input differential parity for every fixture;
 *   - invalid / unsupported / missing-metadata rejections (including 4x MSAA)
 *     prove zero backend callbacks and stale committed-state invalidation.
 *
 * Strictly offline CPU only: no GPU, Metal framework, Vulkan, SPIR-V, LLVM,
 * RADV, translator, IOKit, dlopen or live-state calls.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nvmtl_g2_runtime_adapter.h"

/* ---- Compile-time parity with the actual producer contracts ------------------------------------------------------ */

#define ASSERT_EQ(a, b, msg) _Static_assert((a) == (b), msg)
ASSERT_EQ(NVMTL_G2_SHAPE_STAGE_VERTEX, NULLARC_AIR_NIR_STAGE_VERTEX, "stage vertex parity");
ASSERT_EQ(NVMTL_G2_SHAPE_STAGE_FRAGMENT, NULLARC_AIR_NIR_STAGE_FRAGMENT, "stage fragment parity");
ASSERT_EQ(NVMTL_G2_SHAPE_ARG_ABI_DIRECT, NULLARC_AIR_NIR_LAYOUT_DIRECT, "arg ABI direct parity");
ASSERT_EQ(NVMTL_G2_SHAPE_GFX_SGPR_NONE, NULLARC_AIR_NIR_GFX_SGPR_NONE, "SGPR_NONE parity");
ASSERT_EQ(NVMTL_G2_SHAPE_MAX_BUFFERS, NVMTL_G2_MAX_BUFFER_SLOTS, "buffer cap parity");
ASSERT_EQ(NVMTL_G2_SHAPE_MAX_VERTEX_ATTRS, NVMTL_G2_RUNTIME_MAX_VERTEX_ATTRS, "vertex attr cap parity");
ASSERT_EQ(NVMTL_G2_SHAPE_MAX_VERTEX_LAYOUTS, NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS, "layout cap parity");
ASSERT_EQ(NVMTL_G2_SHAPE_MAX_PS_INPUT_CNTL, NVMTL_G1_MAX_PS_INPUT_CNTL, "PS input cntl cap parity");
ASSERT_EQ(NVMTL_G2_SHAPE_MAX_COLOR_TARGETS, NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS, "color target cap parity");
ASSERT_EQ(NVMTL_G2_SHAPE_MAX_FRAG_TEXTURES, NVMTL_G2_MAX_FRAG_TEXTURES, "frag texture cap parity");
ASSERT_EQ(NVMTL_G2_SHAPE_MAX_FRAG_SAMPLERS, NVMTL_G2_MAX_FRAG_SAMPLERS, "frag sampler cap parity");

#define MTL_PARITY(name) ASSERT_EQ(NVMTL_G2_SHAPE_MTL_##name, NVMTL_G2_MTL_##name, "MTL parity " #name)
MTL_PARITY(PIXEL_FORMAT_R8_UNORM);
MTL_PARITY(PIXEL_FORMAT_RG8_UNORM);
MTL_PARITY(PIXEL_FORMAT_RGBA8_UNORM);
MTL_PARITY(PIXEL_FORMAT_RGBA8_UNORM_SRGB);
MTL_PARITY(PIXEL_FORMAT_BGRA8_UNORM);
MTL_PARITY(PIXEL_FORMAT_BGRA8_UNORM_SRGB);
MTL_PARITY(PIXEL_FORMAT_RGBA16_FLOAT);
MTL_PARITY(PIXEL_FORMAT_RGBA32_FLOAT);
MTL_PARITY(PIXEL_FORMAT_DEPTH16_UNORM);
MTL_PARITY(PIXEL_FORMAT_DEPTH32_FLOAT);
MTL_PARITY(PIXEL_FORMAT_STENCIL8);
MTL_PARITY(PIXEL_FORMAT_DEPTH24_UNORM_STENCIL8);
MTL_PARITY(PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8);
MTL_PARITY(CMP_NEVER);
MTL_PARITY(CMP_LESS);
MTL_PARITY(CMP_EQUAL);
MTL_PARITY(CMP_LEQUAL);
MTL_PARITY(CMP_GREATER);
MTL_PARITY(CMP_NOTEQUAL);
MTL_PARITY(CMP_GEQUAL);
MTL_PARITY(CMP_ALWAYS);
MTL_PARITY(STENCIL_KEEP);
MTL_PARITY(STENCIL_ZERO);
MTL_PARITY(STENCIL_REPLACE);
MTL_PARITY(STENCIL_INCR_CLAMP);
MTL_PARITY(STENCIL_DECR_CLAMP);
MTL_PARITY(STENCIL_INVERT);
MTL_PARITY(STENCIL_INCR_WRAP);
MTL_PARITY(STENCIL_DECR_WRAP);
MTL_PARITY(CULL_NONE);
MTL_PARITY(CULL_FRONT);
MTL_PARITY(CULL_BACK);
MTL_PARITY(WINDING_CW);
MTL_PARITY(WINDING_CCW);
MTL_PARITY(CLIP_CLIP);
MTL_PARITY(CLIP_CLAMP);
MTL_PARITY(BLEND_OP_ADD);
MTL_PARITY(BLEND_OP_SUBTRACT);
MTL_PARITY(BLEND_OP_REVERSE_SUBTRACT);
MTL_PARITY(BLEND_OP_MIN);
MTL_PARITY(BLEND_OP_MAX);
MTL_PARITY(BLEND_ONE);
MTL_PARITY(BLEND_ONE_MINUS_SOURCE_ALPHA);
MTL_PARITY(BLEND_SOURCE_ALPHA);
MTL_PARITY(BLEND_SOURCE1_COLOR);

/* ---- Harness ------------------------------------------------------------------------------------------------------ */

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

/* ---- Real producer fixtures (tests/fixtures/stage3_air + capture layer) ------------------------------------------- */

typedef struct {
    nvmtl_g2_runtime_pipeline pd;
    nvmtl_g2_runtime_depth_stencil ds;
    nvmtl_g2_runtime_depth_attachment da;
    nvmtl_g1_runtime_compiled_shader vs;
    nvmtl_g1_runtime_compiled_shader ps;
    nvmtl_g2_runtime_adapter_input in;
} fixture;

static void ds_defaults(nvmtl_g2_runtime_depth_stencil *ds)
{
    memset(ds, 0, sizeof *ds);
    ds->depth_compare_function = NVMTL_G2_MTL_CMP_ALWAYS;
    ds->front_compare = NVMTL_G2_MTL_CMP_ALWAYS;
    ds->back_compare = NVMTL_G2_MTL_CMP_ALWAYS;
    ds->front_read_mask = 0xFFu;
    ds->front_write_mask = 0xFFu;
    ds->back_read_mask = 0xFFu;
    ds->back_write_mask = 0xFFu;
}

static void shader_clear(nvmtl_g1_runtime_compiled_shader *s)
{
    memset(s, 0, sizeof *s);
    s->has_binding_map = 1u;
    s->desc_table_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    s->attr_ring_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
}

/* gfx_vs_3d_vbo_color Stage 3 metadata (see docs/item304-native-g2-backend-ops-stage3a.md). */
static void shader_vs_stage3(nvmtl_g1_runtime_compiled_shader *s)
{
    shader_clear(s);
    s->stage = NVMTL_G2_SHAPE_STAGE_VERTEX;
    s->wave_size = 32u;
    s->rsrc1 = 0x082C0003u;
    s->rsrc2 = 0x0000000Du;
    s->rsrc3 = 0x003FFFFFu;
    s->rsrc4 = 0x03800001u;
    s->scratch_bytes_per_wave = 3072u;
    s->user_sgprs = 6u;
    s->desc_table_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    s->attr_ring_sgpr_offset = 2u;
    s->num_inputs = 0u;
    s->num_outputs = 1u;
    s->spi_vs_out_config = 0u;
    s->spi_shader_pos_format = 0x4u;
    s->pa_cl_vs_out_cntl = 0u;
    s->vs_param_exports = 1u;
    s->vs_has_attr_ring = 1u;
    s->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    s->n_buffers = 1u;
    s->buffer_binding[0] = 0u;
}

/* gfx_ps_3d_vertex_color Stage 3 metadata. */
static void shader_ps_stage3_vertex(nvmtl_g1_runtime_compiled_shader *s)
{
    shader_clear(s);
    s->stage = NVMTL_G2_SHAPE_STAGE_FRAGMENT;
    s->wave_size = 32u;
    s->rsrc1 = 0x002CC001u;
    s->rsrc2 = 0x00000000u;
    s->rsrc3 = 0x007F003Fu;
    s->rsrc4 = 0x00030000u;
    s->scratch_bytes_per_wave = 0u;
    s->user_sgprs = 0u;
    s->desc_table_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    s->attr_ring_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    s->num_inputs = 1u;
    s->num_outputs = 1u;
    s->spi_ps_input_ena = 0x00000002u;
    s->spi_ps_input_addr = 0x00000002u;
    s->spi_ps_in_control = 0x00008001u;
    s->spi_shader_col_format = 0x00000004u;
    s->cb_shader_mask = 0x0000000Fu;
    s->spi_baryc_cntl = 0x00020000u;
    s->db_shader_control = 0x00000010u;
    s->spi_ps_input_cntl_count = 1u;
    s->spi_ps_input_cntl[0] = 0u;
    s->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    s->n_buffers = 0u;
}

static void shader_ps_stage3_mrt2(nvmtl_g1_runtime_compiled_shader *s)
{
    shader_ps_stage3_vertex(s);
    s->rsrc1 = 0x002C0003u;
    s->rsrc2 = 0x00000001u;
    s->rsrc4 = 0x00070000u;
    s->scratch_bytes_per_wave = 3072u;
    s->spi_shader_col_format = 0x00000044u;
    s->cb_shader_mask = 0x000000FFu;
}

static void shader_ps_stage3_mrt4(nvmtl_g1_runtime_compiled_shader *s)
{
    shader_ps_stage3_vertex(s);
    s->spi_shader_col_format = 0x00004444u;
    s->cb_shader_mask = 0x0000FFFFu;
}

static void fixture_refresh(fixture *f)
{
    f->in.pipeline = &f->pd;
    f->in.depth_stencil = &f->ds;
    f->in.vs = &f->vs;
    f->in.ps = &f->ps;
    f->in.depth_attachment = f->da.present ? &f->da : NULL;
}

static void fixture_default(fixture *f)
{
    memset(f, 0, sizeof *f);
    f->pd.color_attachment_count = 1u;
    f->pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    f->pd.color_write_mask[0] = 0xFu;
    f->pd.sample_count = 1u;
    ds_defaults(&f->ds);
    shader_vs_stage3(&f->vs);
    shader_ps_stage3_vertex(&f->ps);
    f->in.depth_clip_mode = NVMTL_G2_MTL_CLIP_CLIP;
    f->in.cull_mode = NVMTL_G2_MTL_CULL_BACK;
    f->in.front_face_winding = NVMTL_G2_MTL_WINDING_CW;
    f->in.line_fill = 0;
    f->in.depth_bias = 0;
    f->in.declares_depth_attachment = 0u;
    f->in.declares_stencil_attachment = 0u;
    fixture_refresh(f);
}

/* ---- Backend mocks / helpers -------------------------------------------------------------------------------------- */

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

static void expect_ok(fixture *f, const char *label, nvmtl_g2_pipeline_shape *out)
{
    nvmtl_g2_committed_shape committed;
    nvmtl_g2_pipeline_shape shape;
    char err[160];
    err[0] = 'x';
    const int rc = nvmtl_g2_runtime_adapter_build_and_commit(&f->in, &committed, &shape,
                                                              err, sizeof err);
    if (rc != NVMTL_G2_BACKEND_OK)
        fprintf(stderr, "FAIL accept [%s]: rc=%d err='%s' reject=0x%08x reason=%s\n",
                label, rc, err, shape.reject_mask, nvmtl_g2_shape_reason_name(shape.reason));
    CHECK(rc == NVMTL_G2_BACKEND_OK, "%s: expected OK got %d (%s)", label, rc, err);
    CHECK(err[0] == '\0', "%s: error buffer not cleared on success", label);
    CHECK(shape.eligible == 1u && shape.reject_mask == NVMTL_G2_SHAPE_REJECT_NONE &&
          shape.reason == NVMTL_G2_SHAPE_REASON_OK, "%s: shape not eligible", label);
    CHECK(shape.abi_version == NVMTL_G2_PIPELINE_SHAPE_ABI_VERSION &&
          shape.struct_size == (uint32_t)sizeof shape, "%s: shape ABI/size mismatch", label);
    CHECK(committed.abi_version == NVMTL_G2_ADAPTER_ABI_VERSION &&
          committed.valid == 1u && committed.callback_calls == 1u &&
          committed.commit_count == 1u, "%s: committed record not fresh", label);
    CHECK(memcmp(&committed.shape, &shape, sizeof shape) == 0,
          "%s: committed value copy differs from diagnostic snapshot", label);
    CHECK((const void *)&committed.shape != (const void *)&shape,
          "%s: committed record aliases caller diagnostic output", label);

    /* Differential parity: normalized producer path -> direct checked builder. */
    nvmtl_g2_normalized_pipeline norm;
    char nerr[160];
    nerr[0] = 'x';
    CHECK(nvmtl_g2_runtime_adapter_normalize(&f->in, &norm, nerr, sizeof nerr) == 0,
          "%s: normalize failed (%s)", label, nerr);
    nvmtl_g2_pipeline_shape direct;
    char derr[160];
    derr[0] = 'x';
    CHECK(nvmtl_g2_pipeline_shape_build(&norm.metal, &norm.air, &direct, derr, sizeof derr) == 0,
          "%s: direct shape build failed (%s)", label, derr);
    CHECK(memcmp(&direct, &shape, sizeof shape) == 0,
          "%s: adapter build/commit diverged from direct normalized shape", label);

    /* The committed record must not depend on the transient stack-local shape pointer. */
    nvmtl_g2_committed_shape saved = committed;
    memset(&shape, 0xA5, sizeof shape);
    CHECK(memcmp(&committed, &saved, sizeof saved) == 0,
          "%s: committed copy changed when caller stack output was poisoned", label);
    if (out) *out = saved.shape;
}

static void expect_reject(fixture *f, uint32_t bit, uint32_t reason, const char *label)
{
    nvmtl_g2_committed_shape committed;
    nvmtl_g2_pipeline_shape shape;
    char err[160];
    err[0] = 'x';
    const int rc = nvmtl_g2_runtime_adapter_build_and_commit(&f->in, &committed, &shape,
                                                              err, sizeof err);
    CHECK(rc == NVMTL_G2_BACKEND_ERR_REJECTED,
          "%s: expected ERR_REJECTED got %d (%s)", label, rc, err);
    CHECK(committed.valid == 0u, "%s: committed record unexpectedly valid", label);
    CHECK(committed.callback_calls == 0u,
          "%s: backend callback invoked %u times on rejection", label, committed.callback_calls);
    CHECK(committed.commit_count == 0u, "%s: rejected shape was committed", label);
    CHECK(shape.eligible == 0u, "%s: shape unexpectedly eligible", label);
    CHECK((shape.reject_mask & bit) != 0u,
          "%s: reject_mask=0x%08x missing expected 0x%08x", label, shape.reject_mask, bit);
    CHECK(shape.reason == reason, "%s: reason=%u (%s) expected %u (%s)", label, shape.reason,
          nvmtl_g2_shape_reason_name(shape.reason), reason,
          nvmtl_g2_shape_reason_name(reason));
    CHECK(err[0] != '\0', "%s: diagnostic empty", label);
    CHECK(strcmp(err, shape.error) == 0, "%s: err buffer and shape error differ", label);
    CHECK(memcmp(&committed.shape, &shape, sizeof shape) == 0,
          "%s: committed rejection diagnostic diverged", label);
}

/* ---- Real producer scenes ----------------------------------------------------------------------------------------- */

static void test_real_producer_scenes(void)
{
    fixture f;
    nvmtl_g2_pipeline_shape s;

    /* Scene 1: 1x BGRA8, VS vbo_color + PS vertex_color, no depth. */
    fixture_default(&f);
    expect_ok(&f, "stage3 indexed triangle vertex-color", &s);
    CHECK(s.color_target_count == 1u && s.sample_count == 1u && s.active_mrt_mask == 1u &&
          s.color[0].format == (uint32_t)NVMTL_G2_SHAPE_COLOR_FMT_BGRA8_UNORM &&
          s.color[0].bpp == 4u && s.color[0].write_mask == 0xFu &&
          s.color[0].blend_enabled == 0u &&
          s.color[0].blend_mode == (uint32_t)NVMTL_G2_SHAPE_BLEND_OPAQUE,
          "scene1 color target mapping");
    CHECK(s.depth.depth_format == (uint32_t)NVMTL_G2_SHAPE_DEPTH_FMT_NONE &&
          s.depth.has_stencil == 0u && s.depth.depth_test_enable == 0u,
          "scene1 no depth");
    CHECK(s.cull_mode == (uint32_t)NVMTL_G2_SHAPE_CULL_BACK &&
          s.front_face == (uint32_t)NVMTL_G2_SHAPE_FRONT_FACE_CW && s.line_fill == 0u,
          "scene1 raster mapping");
    CHECK(s.needs_attr_ring == 1u && s.needs_scratch == 1u &&
          s.scratch_bytes_per_wave == 3072u &&
          s.vs.attr_ring_sgpr_offset == 2u && s.vs.vs_has_attr_ring == 1u &&
          s.vs.spi_shader_pos_format == 0x4u && s.vs.rsrc1 == 0x082C0003u &&
          s.vs.rsrc2 == 0x0000000Du && s.vs.rsrc3 == 0x003FFFFFu &&
          s.vs.rsrc4 == 0x03800001u && s.vs.user_sgprs == 6u,
          "scene1 VS AIR metadata mapping");
    CHECK(s.ps.stage == NVMTL_G2_SHAPE_STAGE_FRAGMENT &&
          s.ps.rsrc1 == 0x002CC001u && s.ps.rsrc2 == 0u && s.ps.rsrc3 == 0x007F003Fu &&
          s.ps.rsrc4 == 0x00030000u && s.ps.spi_ps_input_ena == 2u &&
          s.ps.spi_ps_input_addr == 2u && s.ps.num_interp == 1u &&
          s.ps.spi_shader_col_format == 4u && s.ps.cb_shader_mask == 0xFu &&
          s.ps.spi_baryc_cntl == 0x00020000u && s.ps.db_shader_control == 0x10u &&
          s.ps.spi_ps_input_cntl_count == 1u && s.ps.spi_ps_input_cntl[0] == 0u,
          "scene1 PS AIR metadata mapping");
    CHECK(s.vs.buffer_binding[0] == 0u && s.vs.n_buffers == 1u &&
          s.ps.n_buffers == 0u && s.has_vertex_descriptor == 0u,
          "scene1 binding map mapping");

    /* Scene 2: D32F LESS depth write, clip mode pass-through. */
    fixture_default(&f);
    f.da.present = 1;
    f.da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    f.in.declares_depth_attachment = 1u;
    fixture_refresh(&f);
    f.ds.depth_write_enable = 1u;
    f.ds.depth_compare_function = NVMTL_G2_MTL_CMP_LESS;
    expect_ok(&f, "stage3 D32F LESS depth", &s);
    CHECK(s.depth.depth_format == (uint32_t)NVMTL_G2_SHAPE_DEPTH_FMT_D32F &&
          s.depth.has_stencil == 0u && s.depth.depth_test_enable == 1u &&
          s.depth.depth_write_enable == 1u &&
          s.depth.depth_compare_op == (uint32_t)NVMTL_G2_SHAPE_CMP_LESS &&
          s.depth.depth_clamp_enable == 0u && s.depth.stencil_test_enable == 0u,
          "scene2 D32F depth mapping");

    fixture_default(&f);
    f.da.present = 1;
    f.da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    f.in.declares_depth_attachment = 1u;
    f.in.depth_clip_mode = NVMTL_G2_MTL_CLIP_CLAMP;
    fixture_refresh(&f);
    f.ds.depth_write_enable = 1u;
    f.ds.depth_compare_function = NVMTL_G2_MTL_CMP_LESS;
    expect_ok(&f, "stage3 D32F depth clip clamp", &s);
    CHECK(s.depth.depth_clamp_enable == 1u, "depth clip clamp mapping");

    /* Scene 3: split D32F_S8 with full front/back stencil state. */
    fixture_default(&f);
    f.da.present = 1;
    f.da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8;
    f.da.stencil_format = NVMTL_G2_MTL_PIXEL_FORMAT_STENCIL8;
    f.da.stencil_separate = 1;
    f.in.declares_depth_attachment = 1u;
    f.in.declares_stencil_attachment = 1u;
    fixture_refresh(&f);
    f.ds.depth_write_enable = 1u;
    f.ds.depth_compare_function = NVMTL_G2_MTL_CMP_LESS;
    f.ds.stencil_active = 1u;
    f.ds.backface_stencil_enable = 0u; /* back differs -> builder auto-enables */
    f.ds.front_compare = NVMTL_G2_MTL_CMP_EQUAL;
    f.ds.front_fail = NVMTL_G2_MTL_STENCIL_ZERO;
    f.ds.front_depth_fail = NVMTL_G2_MTL_STENCIL_KEEP;
    f.ds.front_pass = NVMTL_G2_MTL_STENCIL_REPLACE;
    f.ds.front_read_mask = 0xFFu;
    f.ds.front_write_mask = 0xFFu;
    f.ds.front_reference = 5u;
    f.ds.back_compare = NVMTL_G2_MTL_CMP_GREATER;
    f.ds.back_fail = NVMTL_G2_MTL_STENCIL_INVERT;
    f.ds.back_depth_fail = NVMTL_G2_MTL_STENCIL_INCR_WRAP;
    f.ds.back_pass = NVMTL_G2_MTL_STENCIL_DECR_WRAP;
    f.ds.back_read_mask = 0x0Fu;
    f.ds.back_write_mask = 0xF0u;
    f.ds.back_reference = 9u;
    expect_ok(&f, "stage3 split D32F_S8 stencil", &s);
    CHECK(s.depth.depth_format == (uint32_t)NVMTL_G2_SHAPE_DEPTH_FMT_D32F_S8 &&
          s.depth.has_stencil == 1u && s.depth.stencil_test_enable == 1u &&
          s.depth.backface_stencil_enable == 1u, "split D32F_S8 depth shape");
    CHECK(s.depth.front.compare_op == (uint32_t)NVMTL_G2_SHAPE_CMP_EQUAL &&
          s.depth.front.fail_op == (uint32_t)NVMTL_G2_SHAPE_STENCIL_ZERO &&
          s.depth.front.depth_fail_op == (uint32_t)NVMTL_G2_SHAPE_STENCIL_KEEP &&
          s.depth.front.pass_op == (uint32_t)NVMTL_G2_SHAPE_STENCIL_REPLACE &&
          s.depth.front.reference == 5u && s.depth.front.read_mask == 0xFFu &&
          s.depth.front.write_mask == 0xFFu, "split D32F_S8 front stencil mapping");
    CHECK(s.depth.back.compare_op == (uint32_t)NVMTL_G2_SHAPE_CMP_GREATER &&
          s.depth.back.fail_op == (uint32_t)NVMTL_G2_SHAPE_STENCIL_INVERT &&
          s.depth.back.depth_fail_op == (uint32_t)NVMTL_G2_SHAPE_STENCIL_INCR_WRAP &&
          s.depth.back.pass_op == (uint32_t)NVMTL_G2_SHAPE_STENCIL_DECR_WRAP &&
          s.depth.back.reference == 9u && s.depth.back.read_mask == 0x0Fu &&
          s.depth.back.write_mask == 0xF0u, "split D32F_S8 back stencil mapping");

    /* Split internal Depth32Float_Stencil8 plane with stencil format 0 and separate=1. */
    fixture_default(&f);
    f.da.present = 1;
    f.da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8;
    f.da.stencil_format = 0u;
    f.da.stencil_separate = 1;
    f.in.declares_depth_attachment = 1u;
    fixture_refresh(&f);
    f.ds.depth_compare_function = NVMTL_G2_MTL_CMP_ALWAYS;
    expect_ok(&f, "stage3 internal split D32F_S8 plane", &s);
    CHECK(s.depth.depth_format == (uint32_t)NVMTL_G2_SHAPE_DEPTH_FMT_D32F_S8 &&
          s.depth.has_stencil == 1u, "internal split combined format mapping");

    /* Depth16Unorm 1x depth only. */
    fixture_default(&f);
    f.da.present = 1;
    f.da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH16_UNORM;
    f.in.declares_depth_attachment = 1u;
    fixture_refresh(&f);
    f.ds.depth_write_enable = 1u;
    f.ds.depth_compare_function = NVMTL_G2_MTL_CMP_GEQUAL;
    expect_ok(&f, "stage3 Depth16Unorm", &s);
    CHECK(s.depth.depth_format == (uint32_t)NVMTL_G2_SHAPE_DEPTH_FMT_D16 &&
          s.depth.depth_compare_op == (uint32_t)NVMTL_G2_SHAPE_CMP_GEQUAL,
          "Depth16Unorm mapping");

    /* MRT2 scene. */
    fixture_default(&f);
    f.pd.color_attachment_count = 2u;
    f.pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    f.pd.color_pixel_format[1] = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
    f.pd.color_write_mask[0] = 0xFu;
    f.pd.color_write_mask[1] = 0x7u;
    f.pd.color_blending_enabled[0] = 1u;
    f.pd.color_rgb_op[0] = NVMTL_G2_MTL_BLEND_OP_ADD;
    f.pd.color_alpha_op[0] = NVMTL_G2_MTL_BLEND_OP_ADD;
    f.pd.color_src_rgb[0] = NVMTL_G2_MTL_BLEND_ONE;
    f.pd.color_dst_rgb[0] = NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA;
    f.pd.color_src_alpha[0] = NVMTL_G2_MTL_BLEND_ONE;
    f.pd.color_dst_alpha[0] = NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA;
    f.pd.color_blending_enabled[1] = 1u;
    f.pd.color_rgb_op[1] = NVMTL_G2_MTL_BLEND_OP_ADD;
    f.pd.color_alpha_op[1] = NVMTL_G2_MTL_BLEND_OP_ADD;
    f.pd.color_src_rgb[1] = NVMTL_G2_MTL_BLEND_SOURCE_ALPHA;
    f.pd.color_dst_rgb[1] = NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA;
    f.pd.color_src_alpha[1] = NVMTL_G2_MTL_BLEND_ONE;
    f.pd.color_dst_alpha[1] = NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA;
    shader_ps_stage3_mrt2(&f.ps);
    expect_ok(&f, "stage3 MRT2", &s);
    CHECK(s.color_target_count == 2u && s.active_mrt_mask == 0x3u &&
          s.color[0].format == (uint32_t)NVMTL_G2_SHAPE_COLOR_FMT_BGRA8_UNORM &&
          s.color[0].write_mask == 0xFu &&
          s.color[0].blend_mode == (uint32_t)NVMTL_G2_SHAPE_BLEND_PREMUL_SRCOVER &&
          s.color[1].format == (uint32_t)NVMTL_G2_SHAPE_COLOR_FMT_RGBA8_UNORM &&
          s.color[1].write_mask == 0xEu &&
          s.color[1].blend_mode == (uint32_t)NVMTL_G2_SHAPE_BLEND_SRC_ALPHA_OVER,
          "MRT2 shape mapping");
    CHECK(s.ps.spi_shader_col_format == 0x44u && s.ps.cb_shader_mask == 0xFFu &&
          s.ps.scratch_bytes_per_wave == 3072u && s.scratch_bytes_per_wave == 3072u,
          "MRT2 PS metadata mapping");

    /* MRT4 scene. */
    fixture_default(&f);
    f.pd.color_attachment_count = 4u;
    f.pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
    f.pd.color_pixel_format[1] = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    f.pd.color_pixel_format[2] = NVMTL_G2_MTL_PIXEL_FORMAT_R8_UNORM;
    f.pd.color_pixel_format[3] = NVMTL_G2_MTL_PIXEL_FORMAT_RG8_UNORM;
    for (uint32_t i = 0u; i < 4u; i++) f.pd.color_write_mask[i] = 0xFu;
    shader_ps_stage3_mrt4(&f.ps);
    expect_ok(&f, "stage3 MRT4", &s);
    CHECK(s.color_target_count == 4u && s.active_mrt_mask == 0xFu &&
          s.color[2].format == (uint32_t)NVMTL_G2_SHAPE_COLOR_FMT_R8_UNORM &&
          s.color[2].bpp == 1u &&
          s.color[3].format == (uint32_t)NVMTL_G2_SHAPE_COLOR_FMT_RG8_UNORM &&
          s.color[3].bpp == 2u &&
          s.ps.spi_shader_col_format == 0x4444u && s.ps.cb_shader_mask == 0xFFFFu,
          "MRT4 shape mapping");
}

/* ---- Format / blend / raster / vertex-descriptor matrices --------------------------------------------------------- */

static void test_color_formats_and_blend(void)
{
    static const struct {
        uint32_t mtl;
        uint32_t shape;
        uint32_t bpp;
    } k_formats[] = {
        { NVMTL_G2_MTL_PIXEL_FORMAT_R8_UNORM,        NVMTL_G2_SHAPE_COLOR_FMT_R8_UNORM,        1u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_RG8_UNORM,       NVMTL_G2_SHAPE_COLOR_FMT_RG8_UNORM,       2u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM,     NVMTL_G2_SHAPE_COLOR_FMT_RGBA8_UNORM,     4u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM_SRGB, NVMTL_G2_SHAPE_COLOR_FMT_RGBA8_SRGB,     4u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM,     NVMTL_G2_SHAPE_COLOR_FMT_BGRA8_UNORM,     4u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB, NVMTL_G2_SHAPE_COLOR_FMT_BGRA8_SRGB,     4u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_RGBA16_FLOAT,    NVMTL_G2_SHAPE_COLOR_FMT_RGBA16_FLOAT,    8u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_RGBA32_FLOAT,    NVMTL_G2_SHAPE_COLOR_FMT_RGBA32_FLOAT,   16u },
    };

    for (size_t i = 0u; i < sizeof k_formats / sizeof k_formats[0]; i++) {
        fixture f;
        nvmtl_g2_pipeline_shape s;
        fixture_default(&f);
        f.pd.color_pixel_format[0] = k_formats[i].mtl;
        char label[96];
        (void)snprintf(label, sizeof label, "color format %u", k_formats[i].mtl);
        expect_ok(&f, label, &s);
        CHECK(s.color[0].format == k_formats[i].shape && s.color[0].bpp == k_formats[i].bpp,
              "%s: shape format/bpp mapping", label);
    }

    /* Unsupported color format. */
    {
        fixture f;
        fixture_default(&f);
        f.pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_BGR10A2_UNORM;
        expect_reject(&f, NVMTL_G2_SHAPE_REJECT_COLOR_FORMAT,
                      NVMTL_G2_SHAPE_REASON_COLOR_FORMAT, "unsupported color format");
    }

    /* Write-mask bit permutation A1/B2/G4/R8 -> R1/G2/B4/A8. */
    static const struct { uint32_t raw; uint32_t g2; } k_masks[] = {
        { 0x1u, 0x8u }, { 0x2u, 0x4u }, { 0x4u, 0x2u }, { 0x8u, 0x1u },
        { 0x3u, 0xCu }, { 0x5u, 0xAu }, { 0xFu, 0xFu }, { 0x7u, 0xEu },
    };
    for (size_t i = 0u; i < sizeof k_masks / sizeof k_masks[0]; i++) {
        fixture f;
        nvmtl_g2_pipeline_shape s;
        fixture_default(&f);
        f.pd.color_write_mask[0] = k_masks[i].raw;
        char label[96];
        (void)snprintf(label, sizeof label, "write mask 0x%x", k_masks[i].raw);
        expect_ok(&f, label, &s);
        CHECK(s.color[0].write_mask == k_masks[i].g2,
              "%s: mask permutation got 0x%x", label, s.color[0].write_mask);
    }
    {
        fixture f;
        fixture_default(&f);
        f.pd.color_write_mask[0] = 0u;
        expect_reject(&f, NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER,
                      NVMTL_G2_SHAPE_REASON_WRITE_MASK, "zero write mask");
    }
    {
        fixture f;
        fixture_default(&f);
        f.pd.color_write_mask[0] = 0x10u;
        expect_reject(&f, NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER,
                      NVMTL_G2_SHAPE_REASON_WRITE_MASK, "out-of-range write mask");
    }

    /* Supported blend modes. */
    static const struct {
        uint32_t src_rgb, dst_rgb, src_a, dst_a;
        uint32_t mode;
    } k_blends[] = {
        { NVMTL_G2_MTL_BLEND_ONE, NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA,
          NVMTL_G2_MTL_BLEND_ONE, NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA,
          NVMTL_G2_SHAPE_BLEND_PREMUL_SRCOVER },
        { NVMTL_G2_MTL_BLEND_SOURCE_ALPHA, NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA,
          NVMTL_G2_MTL_BLEND_ONE, NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA,
          NVMTL_G2_SHAPE_BLEND_SRC_ALPHA_OVER },
        { NVMTL_G2_MTL_BLEND_ONE, NVMTL_G2_MTL_BLEND_ONE,
          NVMTL_G2_MTL_BLEND_ONE, NVMTL_G2_MTL_BLEND_ONE,
          NVMTL_G2_SHAPE_BLEND_ADDITIVE },
        { NVMTL_G2_MTL_BLEND_SOURCE_COLOR, NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_COLOR,
          NVMTL_G2_MTL_BLEND_SOURCE_ALPHA, NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA,
          NVMTL_G2_SHAPE_BLEND_OPAQUE },
    };
    for (size_t i = 0u; i < sizeof k_blends / sizeof k_blends[0]; i++) {
        fixture f;
        nvmtl_g2_pipeline_shape s;
        fixture_default(&f);
        f.pd.color_blending_enabled[0] = 1u;
        f.pd.color_rgb_op[0] = NVMTL_G2_MTL_BLEND_OP_ADD;
        f.pd.color_alpha_op[0] = NVMTL_G2_MTL_BLEND_OP_ADD;
        f.pd.color_src_rgb[0] = k_blends[i].src_rgb;
        f.pd.color_dst_rgb[0] = k_blends[i].dst_rgb;
        f.pd.color_src_alpha[0] = k_blends[i].src_a;
        f.pd.color_dst_alpha[0] = k_blends[i].dst_a;
        char label[96];
        (void)snprintf(label, sizeof label, "blend case %zu", i);
        expect_ok(&f, label, &s);
        CHECK(s.color[0].blend_enabled == 1u &&
              s.color[0].blend_mode == k_blends[i].mode &&
              s.color[0].src_rgb == k_blends[i].src_rgb &&
              s.color[0].dst_rgb == k_blends[i].dst_rgb &&
              s.color[0].rgb_op == NVMTL_G2_MTL_BLEND_OP_ADD &&
              s.color[0].src_alpha == k_blends[i].src_a &&
              s.color[0].dst_alpha == k_blends[i].dst_a &&
              s.color[0].alpha_op == NVMTL_G2_MTL_BLEND_OP_ADD,
              "%s: blend field mapping", label);
    }

    /* Dual-source blend factors and invalid op fail closed. */
    for (uint32_t factor = NVMTL_G2_MTL_BLEND_SOURCE1_COLOR;
         factor <= NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE1_ALPHA; factor++) {
        fixture f;
        fixture_default(&f);
        f.pd.color_blending_enabled[0] = 1u;
        f.pd.color_rgb_op[0] = NVMTL_G2_MTL_BLEND_OP_ADD;
        f.pd.color_alpha_op[0] = NVMTL_G2_MTL_BLEND_OP_ADD;
        f.pd.color_src_rgb[0] = factor;
        f.pd.color_dst_rgb[0] = NVMTL_G2_MTL_BLEND_ONE;
        f.pd.color_src_alpha[0] = NVMTL_G2_MTL_BLEND_ONE;
        f.pd.color_dst_alpha[0] = NVMTL_G2_MTL_BLEND_ONE;
        char label[96];
        (void)snprintf(label, sizeof label, "dual-source factor %u", factor);
        expect_reject(&f, NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER,
                      NVMTL_G2_SHAPE_REASON_BLEND, label);
    }
    {
        fixture f;
        fixture_default(&f);
        f.pd.color_blending_enabled[0] = 1u;
        f.pd.color_rgb_op[0] = NVMTL_G2_MTL_BLEND_OP_ADD;
        f.pd.color_alpha_op[0] = NVMTL_G2_MTL_BLEND_OP_MAX + 1u;
        f.pd.color_src_rgb[0] = NVMTL_G2_MTL_BLEND_ONE;
        f.pd.color_dst_rgb[0] = NVMTL_G2_MTL_BLEND_ONE;
        f.pd.color_src_alpha[0] = NVMTL_G2_MTL_BLEND_ONE;
        f.pd.color_dst_alpha[0] = NVMTL_G2_MTL_BLEND_ONE;
        expect_reject(&f, NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER,
                      NVMTL_G2_SHAPE_REASON_BLEND, "invalid blend op");
    }
    {
        fixture f;
        fixture_default(&f);
        f.pd.color_blending_enabled[0] = 2u;
        expect_reject(&f, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                      NVMTL_G2_SHAPE_REASON_MALFORMED, "malformed blending flag");
    }
}

static void test_raster_and_features(void)
{
    fixture f;
    nvmtl_g2_pipeline_shape s;

    static const struct { uint32_t cull; uint32_t winding; uint32_t g2_cull; uint32_t g2_face; } k_rast[] = {
        { NVMTL_G2_MTL_CULL_NONE,  NVMTL_G2_MTL_WINDING_CW,  NVMTL_G2_SHAPE_CULL_NONE,  NVMTL_G2_SHAPE_FRONT_FACE_CW },
        { NVMTL_G2_MTL_CULL_FRONT, NVMTL_G2_MTL_WINDING_CCW, NVMTL_G2_SHAPE_CULL_FRONT, NVMTL_G2_SHAPE_FRONT_FACE_CCW },
        { NVMTL_G2_MTL_CULL_BACK,  NVMTL_G2_MTL_WINDING_CW,  NVMTL_G2_SHAPE_CULL_BACK,  NVMTL_G2_SHAPE_FRONT_FACE_CW },
    };
    for (size_t i = 0u; i < sizeof k_rast / sizeof k_rast[0]; i++) {
        fixture_default(&f);
        f.in.cull_mode = k_rast[i].cull;
        f.in.front_face_winding = k_rast[i].winding;
        char label[96];
        (void)snprintf(label, sizeof label, "raster case %zu", i);
        expect_ok(&f, label, &s);
        CHECK(s.cull_mode == k_rast[i].g2_cull && s.front_face == k_rast[i].g2_face,
              "%s: cull/winding mapping", label);
    }

    fixture_default(&f);
    f.in.line_fill = 1;
    expect_ok(&f, "line fill", &s);
    CHECK(s.line_fill == 1u, "line fill mapping");

    fixture_default(&f);
    f.in.cull_mode = NVMTL_G2_MTL_CULL_BACK + 1u;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER,
                  NVMTL_G2_SHAPE_REASON_RASTER, "invalid cull mode");

    fixture_default(&f);
    f.in.front_face_winding = 2u;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_BLEND_OR_RASTER,
                  NVMTL_G2_SHAPE_REASON_RASTER, "invalid winding");

    fixture_default(&f);
    f.in.depth_bias = 1;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_PIPELINE_FEATURE,
                  NVMTL_G2_SHAPE_REASON_PIPELINE_FEATURE, "depth bias capture flag");

    fixture_default(&f);
    f.pd.has_tessellation = 1;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_UNSUPPORTED_STAGE,
                  NVMTL_G2_SHAPE_REASON_UNSUPPORTED_STAGE, "tessellation feature");

    fixture_default(&f);
    f.pd.has_fbfetch = 1;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_PIPELINE_FEATURE,
                  NVMTL_G2_SHAPE_REASON_PIPELINE_FEATURE, "fbfetch feature");

    fixture_default(&f);
    f.pd.has_storage_write = 1;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_PIPELINE_FEATURE,
                  NVMTL_G2_SHAPE_REASON_PIPELINE_FEATURE, "storage write feature");

    /* Depth/stencil state without depth attachment fails closed. */
    fixture_default(&f);
    f.ds.depth_write_enable = 1u;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_DEPTH_STATE,
                  NVMTL_G2_SHAPE_REASON_DEPTH_STATE, "depth state without attachment");

    /* Stencil test without D32F_S8 fails closed. */
    fixture_default(&f);
    f.da.present = 1;
    f.da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    f.in.declares_depth_attachment = 1u;
    fixture_refresh(&f);
    f.ds.stencil_active = 1u;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_DEPTH_STATE,
                  NVMTL_G2_SHAPE_REASON_DEPTH_STATE, "stencil state without D32F_S8");

    /* Combined depth/stencil formats refused unless split. */
    fixture_default(&f);
    f.da.present = 1;
    f.da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8;
    f.da.stencil_format = 0u;
    f.da.stencil_separate = 0;
    f.in.declares_depth_attachment = 1u;
    fixture_refresh(&f);
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_DEPTH_GEOMETRY,
                  NVMTL_G2_SHAPE_REASON_DEPTH_GEOMETRY, "unsplit D32F_S8");

    fixture_default(&f);
    f.da.present = 1;
    f.da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH24_UNORM_STENCIL8;
    f.in.declares_depth_attachment = 1u;
    fixture_refresh(&f);
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_DEPTH_GEOMETRY,
                  NVMTL_G2_SHAPE_REASON_DEPTH_GEOMETRY, "combined D24S8");

    fixture_default(&f);
    f.da.present = 1;
    f.da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    f.da.stencil_format = NVMTL_G2_MTL_PIXEL_FORMAT_STENCIL8;
    f.da.stencil_separate = 0;
    f.in.declares_depth_attachment = 1u;
    f.in.declares_stencil_attachment = 1u;
    fixture_refresh(&f);
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_DEPTH_GEOMETRY,
                  NVMTL_G2_SHAPE_REASON_DEPTH_FORMAT, "D32F_S8 without separate plane");

    /* Stencil operation mapping matrix. */
    static const struct { uint32_t raw; uint32_t g2; } k_sops[] = {
        { NVMTL_G2_MTL_STENCIL_KEEP,       NVMTL_G2_SHAPE_STENCIL_KEEP },
        { NVMTL_G2_MTL_STENCIL_ZERO,       NVMTL_G2_SHAPE_STENCIL_ZERO },
        { NVMTL_G2_MTL_STENCIL_REPLACE,    NVMTL_G2_SHAPE_STENCIL_REPLACE },
        { NVMTL_G2_MTL_STENCIL_INCR_CLAMP, NVMTL_G2_SHAPE_STENCIL_INCR_CLAMP },
        { NVMTL_G2_MTL_STENCIL_DECR_CLAMP, NVMTL_G2_SHAPE_STENCIL_DECR_CLAMP },
        { NVMTL_G2_MTL_STENCIL_INVERT,     NVMTL_G2_SHAPE_STENCIL_INVERT },
        { NVMTL_G2_MTL_STENCIL_INCR_WRAP,  NVMTL_G2_SHAPE_STENCIL_INCR_WRAP },
        { NVMTL_G2_MTL_STENCIL_DECR_WRAP,  NVMTL_G2_SHAPE_STENCIL_DECR_WRAP },
    };
    for (size_t i = 0u; i < sizeof k_sops / sizeof k_sops[0]; i++) {
        fixture_default(&f);
        f.da.present = 1;
        f.da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
        f.da.stencil_format = NVMTL_G2_MTL_PIXEL_FORMAT_STENCIL8;
        f.da.stencil_separate = 1;
        f.in.declares_depth_attachment = 1u;
        f.in.declares_stencil_attachment = 1u;
        fixture_refresh(&f);
        f.ds.stencil_active = 1u;
        f.ds.front_fail = k_sops[i].raw;
        f.ds.back_fail = k_sops[i].raw;
        f.ds.front_depth_fail = k_sops[i].raw;
        f.ds.back_depth_fail = k_sops[i].raw;
        f.ds.front_pass = k_sops[i].raw;
        f.ds.back_pass = k_sops[i].raw;
        char label[96];
        (void)snprintf(label, sizeof label, "stencil op %u", k_sops[i].raw);
        expect_ok(&f, label, &s);
        CHECK(s.depth.front.fail_op == k_sops[i].g2 &&
              s.depth.front.depth_fail_op == k_sops[i].g2 &&
              s.depth.front.pass_op == k_sops[i].g2 &&
              s.depth.back.fail_op == k_sops[i].g2,
              "%s: stencil op mapping", label);
    }
    fixture_default(&f);
    f.da.present = 1;
    f.da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    f.da.stencil_format = NVMTL_G2_MTL_PIXEL_FORMAT_STENCIL8;
    f.da.stencil_separate = 1;
    f.in.declares_depth_attachment = 1u;
    f.in.declares_stencil_attachment = 1u;
    fixture_refresh(&f);
    f.ds.stencil_active = 1u;
    f.ds.front_fail = 8u;
    f.ds.back_fail = 8u;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_DEPTH_STATE,
                  NVMTL_G2_SHAPE_REASON_DEPTH_STATE, "invalid stencil op");
}

/* ---- Vertex descriptor / sparse binding matrix -------------------------------------------------------------------- */

static void test_vertex_descriptor(void)
{
    static const struct { uint32_t mtl; uint32_t vbo; uint32_t elem; } k_vfmt[] = {
        { NVMTL_G2_MTL_VFMT_UCHAR2,              NVMTL_G2_SHAPE_VBO_FMT_R8G8_UINT,              2u },
        { NVMTL_G2_MTL_VFMT_UCHAR3,              NVMTL_G2_SHAPE_VBO_FMT_R8G8B8_UINT,            3u },
        { NVMTL_G2_MTL_VFMT_UCHAR4,              NVMTL_G2_SHAPE_VBO_FMT_R8G8B8A8_UINT,          4u },
        { NVMTL_G2_MTL_VFMT_UCHAR2_NORMALIZED,   NVMTL_G2_SHAPE_VBO_FMT_R8G8_UNORM,             2u },
        { NVMTL_G2_MTL_VFMT_UCHAR3_NORMALIZED,   NVMTL_G2_SHAPE_VBO_FMT_R8G8B8_UNORM,           3u },
        { NVMTL_G2_MTL_VFMT_UCHAR4_NORMALIZED,   NVMTL_G2_SHAPE_VBO_FMT_R8G8B8A8_UNORM,         4u },
        { NVMTL_G2_MTL_VFMT_USHORT2,             NVMTL_G2_SHAPE_VBO_FMT_R16G16_UINT,            4u },
        { NVMTL_G2_MTL_VFMT_USHORT3,             NVMTL_G2_SHAPE_VBO_FMT_R16G16B16_UINT,         6u },
        { NVMTL_G2_MTL_VFMT_USHORT4,             NVMTL_G2_SHAPE_VBO_FMT_R16G16B16A16_UINT,      8u },
        { NVMTL_G2_MTL_VFMT_SHORT2,              NVMTL_G2_SHAPE_VBO_FMT_R16G16_SINT,            4u },
        { NVMTL_G2_MTL_VFMT_SHORT3,              NVMTL_G2_SHAPE_VBO_FMT_R16G16B16_SINT,         6u },
        { NVMTL_G2_MTL_VFMT_SHORT4,              NVMTL_G2_SHAPE_VBO_FMT_R16G16B16A16_SINT,      8u },
        { NVMTL_G2_MTL_VFMT_USHORT2_NORMALIZED,  NVMTL_G2_SHAPE_VBO_FMT_R16G16_UNORM,           4u },
        { NVMTL_G2_MTL_VFMT_USHORT3_NORMALIZED,  NVMTL_G2_SHAPE_VBO_FMT_R16G16B16_UNORM,        6u },
        { NVMTL_G2_MTL_VFMT_USHORT4_NORMALIZED,  NVMTL_G2_SHAPE_VBO_FMT_R16G16B16A16_UNORM,     8u },
        { NVMTL_G2_MTL_VFMT_SHORT2_NORMALIZED,   NVMTL_G2_SHAPE_VBO_FMT_R16G16_SNORM,           4u },
        { NVMTL_G2_MTL_VFMT_SHORT3_NORMALIZED,   NVMTL_G2_SHAPE_VBO_FMT_R16G16B16_SNORM,        6u },
        { NVMTL_G2_MTL_VFMT_SHORT4_NORMALIZED,   NVMTL_G2_SHAPE_VBO_FMT_R16G16B16A16_SNORM,     8u },
        { NVMTL_G2_MTL_VFMT_HALF2,               NVMTL_G2_SHAPE_VBO_FMT_R16G16_FLOAT,           4u },
        { NVMTL_G2_MTL_VFMT_HALF3,               NVMTL_G2_SHAPE_VBO_FMT_R16G16B16_FLOAT,        6u },
        { NVMTL_G2_MTL_VFMT_HALF4,               NVMTL_G2_SHAPE_VBO_FMT_R16G16B16A16_FLOAT,     8u },
        { NVMTL_G2_MTL_VFMT_FLOAT,               NVMTL_G2_SHAPE_VBO_FMT_R32_FLOAT,              4u },
        { NVMTL_G2_MTL_VFMT_FLOAT2,              NVMTL_G2_SHAPE_VBO_FMT_R32G32_FLOAT,           8u },
        { NVMTL_G2_MTL_VFMT_FLOAT3,              NVMTL_G2_SHAPE_VBO_FMT_R32G32B32_FLOAT,       12u },
        { NVMTL_G2_MTL_VFMT_FLOAT4,              NVMTL_G2_SHAPE_VBO_FMT_R32G32B32A32_FLOAT,    16u },
        { NVMTL_G2_MTL_VFMT_INT,                 NVMTL_G2_SHAPE_VBO_FMT_R32_SINT,               4u },
        { NVMTL_G2_MTL_VFMT_INT2,                NVMTL_G2_SHAPE_VBO_FMT_R32G32_SINT,            8u },
        { NVMTL_G2_MTL_VFMT_INT3,                NVMTL_G2_SHAPE_VBO_FMT_R32G32B32_SINT,        12u },
        { NVMTL_G2_MTL_VFMT_INT4,                NVMTL_G2_SHAPE_VBO_FMT_R32G32B32A32_SINT,     16u },
        { NVMTL_G2_MTL_VFMT_UINT,                NVMTL_G2_SHAPE_VBO_FMT_R32_UINT,               4u },
        { NVMTL_G2_MTL_VFMT_UINT2,               NVMTL_G2_SHAPE_VBO_FMT_R32G32_UINT,            8u },
        { NVMTL_G2_MTL_VFMT_UINT3,               NVMTL_G2_SHAPE_VBO_FMT_R32G32B32_UINT,        12u },
        { NVMTL_G2_MTL_VFMT_UINT4,               NVMTL_G2_SHAPE_VBO_FMT_R32G32B32A32_UINT,     16u },
    };

    for (size_t i = 0u; i < sizeof k_vfmt / sizeof k_vfmt[0]; i++) {
        fixture f;
        nvmtl_g2_pipeline_shape s;
        fixture_default(&f);
        f.pd.has_vertex_descriptor = 1;
        f.pd.vertex_attr_count = 1u;
        f.pd.vertex_attrs[0].attribute_index = 3u;
        f.pd.vertex_attrs[0].buffer_index = 0u;
        f.pd.vertex_attrs[0].format = k_vfmt[i].mtl;
        f.pd.vertex_attrs[0].offset = 0u;
        f.pd.vertex_layout_count = 1u;
        f.pd.vertex_layouts[0].present = 1u;
        f.pd.vertex_layouts[0].stride_bytes = 16u;
        f.pd.vertex_layouts[0].stride_dynamic = 0u;
        f.pd.vertex_layouts[0].step_function = NVMTL_G2_MTL_VSTEP_PER_VERTEX;
        f.pd.vertex_layouts[0].step_rate = 1u;
        char label[96];
        (void)snprintf(label, sizeof label, "vertex format %u", k_vfmt[i].mtl);
        expect_ok(&f, label, &s);
        CHECK(s.has_vertex_descriptor == 1u && s.vertex_attr_count == 1u &&
              s.vertex_layout_count == 1u && s.vertex_attrs[0].location == 3u &&
              s.vertex_attrs[0].metal_buffer_index == 0u && s.vertex_attrs[0].slot == 0u &&
              s.vertex_attrs[0].vbo_format == k_vfmt[i].vbo &&
              s.vertex_attrs[0].elem_bytes == k_vfmt[i].elem &&
              s.vertex_attrs[0].step_function == NVMTL_G2_MTL_VSTEP_PER_VERTEX &&
              s.vertex_attrs[0].step_rate == 1u && s.metal_slot[0] == 0u &&
              s.metal_slot[1] == NVMTL_G2_SHAPE_INVALID_SLOT,
              "%s: vfmt mapping", label);
    }

    /* Sparse layout / VS binding union + dynamic stride + unused binding. */
    {
        fixture f;
        nvmtl_g2_pipeline_shape s;
        fixture_default(&f);
        f.pd.has_vertex_descriptor = 1;
        f.pd.vertex_attr_count = 2u;
        f.pd.vertex_attrs[0].attribute_index = 0u;
        f.pd.vertex_attrs[0].buffer_index = 5u;
        f.pd.vertex_attrs[0].format = NVMTL_G2_MTL_VFMT_FLOAT4;
        f.pd.vertex_attrs[0].offset = 0u;
        f.pd.vertex_attrs[1].attribute_index = 2u;
        f.pd.vertex_attrs[1].buffer_index = 2u;
        f.pd.vertex_attrs[1].format = NVMTL_G2_MTL_VFMT_UCHAR4_NORMALIZED;
        f.pd.vertex_attrs[1].offset = 4u;
        f.pd.vertex_layout_count = 2u;
        f.pd.vertex_layouts[2].present = 1u;
        f.pd.vertex_layouts[2].stride_bytes = 8u;
        f.pd.vertex_layouts[2].stride_dynamic = 0u;
        f.pd.vertex_layouts[2].step_function = NVMTL_G2_MTL_VSTEP_PER_INSTANCE;
        f.pd.vertex_layouts[2].step_rate = 1u;
        f.pd.vertex_layouts[5].present = 1u;
        f.pd.vertex_layouts[5].stride_bytes = 0u;
        f.pd.vertex_layouts[5].stride_dynamic = 1u;
        f.pd.vertex_layouts[5].step_function = NVMTL_G2_MTL_VSTEP_PER_VERTEX;
        f.pd.vertex_layouts[5].step_rate = 1u;
        /* VS sparse bindings: Metal 3 live, 7 explicit unused. */
        f.vs.n_buffers = 2u;
        f.vs.user_sgprs = 8u;
        f.vs.attr_ring_sgpr_offset = 4u;
        f.vs.buffer_binding[0] = 3u;
        f.vs.buffer_binding[1] = 7u;
        f.vs.buffer_unused_mask = 0x2u;
        f.ps.n_buffers = 1u;
        f.ps.user_sgprs = 2u;
        f.ps.buffer_binding[0] = 9u;
        expect_ok(&f, "sparse vertex descriptor + VS binding union", &s);
        CHECK(s.vertex_attr_count == 2u && s.vertex_attrs[0].slot == 0u &&
              s.vertex_attrs[1].slot == 1u &&
              s.vertex_layout_count == 2u &&
              s.vertex_layouts[0].metal_buffer_index == 2u &&
              s.vertex_layouts[0].slot == 1u &&
              s.vertex_layouts[0].stride_bytes == 8u &&
              s.vertex_layouts[0].step_function == NVMTL_G2_MTL_VSTEP_PER_INSTANCE &&
              s.vertex_layouts[1].metal_buffer_index == 5u &&
              s.vertex_layouts[1].slot == 0u &&
              s.vertex_layouts[1].stride_dynamic == 1u &&
              s.vertex_layouts[1].stride_bytes == 0u &&
              s.metal_slot[2] == 1u && s.metal_slot[5] == 0u &&
              s.metal_slot[3] == 2u && s.metal_slot[7] == NVMTL_G2_SHAPE_INVALID_SLOT,
              "sparse slots: attrs first, then live VS bindings, ascending layouts");
        CHECK(s.vs.buffer_binding[0] == 3u && s.vs.buffer_binding[1] == 7u &&
              s.vs.buffer_unused_mask == 0x2u &&
              s.ps.buffer_binding[0] == 9u && s.ps.n_buffers == 1u,
              "sparse dense binding map preserved in shape");
    }

    /* Invalid vertex descriptor cases. */
    {
        fixture f;
        fixture_default(&f);
        f.pd.has_vertex_descriptor = 1;
        f.pd.vertex_attr_count = 0u;
        expect_reject(&f, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                      NVMTL_G2_SHAPE_REASON_VERTEX_DESC, "descriptor without attributes");
    }
    {
        fixture f;
        fixture_default(&f);
        f.pd.has_vertex_descriptor = 1;
        f.pd.vertex_attr_count = 1u;
        f.pd.vertex_attrs[0].attribute_index = 0u;
        f.pd.vertex_attrs[0].buffer_index = 1u;
        f.pd.vertex_attrs[0].format = NVMTL_G2_MTL_VFMT_FLOAT4;
        f.pd.vertex_layout_count = 1u;
        f.pd.vertex_layouts[1].present = 1u;
        f.pd.vertex_layouts[1].stride_bytes = 16u;
        f.pd.vertex_layouts[1].step_function = NVMTL_G2_MTL_VSTEP_PER_VERTEX;
        f.pd.vertex_layouts[1].step_rate = 2u;
        expect_reject(&f, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                      NVMTL_G2_SHAPE_REASON_VERTEX_DESC, "invalid vertex step rate");
    }
    {
        fixture f;
        fixture_default(&f);
        f.pd.has_vertex_descriptor = 1;
        f.pd.vertex_attr_count = 1u;
        f.pd.vertex_attrs[0].attribute_index = 0u;
        f.pd.vertex_attrs[0].buffer_index = 1u;
        f.pd.vertex_attrs[0].format = NVMTL_G2_MTL_VFMT_FLOAT4;
        f.pd.vertex_attr_count = 9u; /* > 8 active attr cap */
        f.pd.vertex_layout_count = 1u;
        f.pd.vertex_layouts[1].present = 1u;
        f.pd.vertex_layouts[1].stride_bytes = 16u;
        f.pd.vertex_layouts[1].step_function = NVMTL_G2_MTL_VSTEP_PER_VERTEX;
        f.pd.vertex_layouts[1].step_rate = 1u;
        expect_reject(&f, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                      NVMTL_G2_SHAPE_REASON_VERTEX_DESC, "vertex attribute cap exceeded");
    }
    {
        fixture f;
        fixture_default(&f);
        f.pd.has_vertex_descriptor = 1;
        f.pd.vertex_attr_count = 1u;
        f.pd.vertex_attrs[0].attribute_index = 0u;
        f.pd.vertex_attrs[0].buffer_index = 4u;
        f.pd.vertex_attrs[0].format = NVMTL_G2_MTL_VFMT_FLOAT4;
        f.pd.vertex_layout_count = 0u;
        expect_reject(&f, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                      NVMTL_G2_SHAPE_REASON_VERTEX_DESC, "attribute names undeclared layout");
    }
    {
        fixture f;
        fixture_default(&f);
        f.pd.has_vertex_descriptor = 1;
        f.pd.vertex_attr_count = 1u;
        f.pd.vertex_attrs[0].attribute_index = 0u;
        f.pd.vertex_attrs[0].buffer_index = 0u;
        f.pd.vertex_attrs[0].format = NVMTL_G2_MTL_VFMT_FLOAT4;
        f.pd.vertex_attrs[0].offset = 8u;
        f.pd.vertex_layout_count = 1u;
        f.pd.vertex_layouts[0].present = 1u;
        f.pd.vertex_layouts[0].stride_bytes = 12u;
        f.pd.vertex_layouts[0].step_function = NVMTL_G2_MTL_VSTEP_PER_VERTEX;
        f.pd.vertex_layouts[0].step_rate = 1u;
        expect_reject(&f, NVMTL_G2_SHAPE_REJECT_VBO_DESC,
                      NVMTL_G2_SHAPE_REASON_VERTEX_DESC, "attribute offset beyond stride");
    }
}

/* ---- AIR metadata / binding map rejection matrix ------------------------------------------------------------------ */

static void test_air_metadata_errors(void)
{
    fixture f;

    fixture_default(&f);
    f.vs.has_binding_map = 0u;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_BUFFER_BINDING,
                  NVMTL_G2_SHAPE_REASON_BUFFER_BINDING, "VS missing AIR buffer binding map");

    fixture_default(&f);
    f.ps.has_binding_map = 0u;
    f.ps.n_buffers = 1u;
    f.ps.user_sgprs = 2u;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_BUFFER_BINDING,
                  NVMTL_G2_SHAPE_REASON_BUFFER_BINDING, "PS missing AIR buffer binding map");

    fixture_default(&f);
    f.vs.has_binding_map = 0u;
    f.vs.n_buffers = 0u;
    f.vs.vs_param_exports = 0u;
    f.vs.vs_has_attr_ring = 0u;
    f.vs.attr_ring_sgpr_offset = NVMTL_G2_SHAPE_GFX_SGPR_NONE;
    f.vs.user_sgprs = 0u;
    f.vs.num_outputs = 0u;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "VS missing binding map with no bindings");

    fixture_default(&f);
    f.ps.has_textures = 1u;
    f.ps.n_textures = 1u;
    f.ps.n_samplers = 1u;
    f.ps.tex_slot_count = 0u; /* inconsistent with n_textures + n_samplers */
    f.ps.desc_table_sgpr_offset = 0u;
    f.ps.user_sgprs = 2u;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_TEXTURE_DESC,
                  NVMTL_G2_SHAPE_REASON_TEXTURE_DESC, "PS texture slot map count mismatch");

    fixture_default(&f);
    f.ps.has_binding_map = 0u;
    f.ps.has_textures = 1u;
    f.ps.n_textures = 1u;
    f.ps.n_samplers = 1u;
    f.ps.tex_slot_count = 2u;
    f.ps.desc_table_sgpr_offset = 0u;
    f.ps.user_sgprs = 2u;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_TEXTURE_DESC,
                  NVMTL_G2_SHAPE_REASON_TEXTURE_DESC, "PS missing texture binding map");

    fixture_default(&f);
    f.vs.stage = 0u;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "VS unset stage metadata");

    fixture_default(&f);
    f.ps.stage = NVMTL_G2_SHAPE_STAGE_VERTEX;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "PS wrong stage metadata");

    fixture_default(&f);
    f.vs.n_buffers = 1u;
    f.vs.buffer_binding[0] = 31u;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_BUFFER_BINDING,
                  NVMTL_G2_SHAPE_REASON_BUFFER_BINDING, "buffer binding Metal index out of range");

    fixture_default(&f);
    f.vs.n_buffers = 2u;
    f.vs.user_sgprs = 10u;
    f.vs.attr_ring_sgpr_offset = 4u;
    f.vs.buffer_binding[0] = 2u;
    f.vs.buffer_binding[1] = 2u;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_BUFFER_BINDING,
                  NVMTL_G2_SHAPE_REASON_BUFFER_BINDING, "duplicate Metal buffer binding index");

    fixture_default(&f);
    f.vs.buffer_unused_mask = 0x2u; /* n_buffers=1 */
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_BUFFER_BINDING,
                  NVMTL_G2_SHAPE_REASON_BUFFER_BINDING, "unused mask exceeds declared buffer slots");

    fixture_default(&f);
    f.vs.n_buffers = 9u;
    f.vs.user_sgprs = 22u;
    f.vs.attr_ring_sgpr_offset = 18u;
    for (uint32_t b = 0u; b < NVMTL_G2_SHAPE_MAX_BUFFERS; b++) f.vs.buffer_binding[b] = b;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "declared buffer count exceeds 8");

    fixture_default(&f);
    f.vs.has_textures = 1u;
    f.vs.n_textures = 1u;
    f.vs.n_samplers = 1u;
    f.vs.tex_slot_count = 2u;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_TEXTURE_DESC,
                  NVMTL_G2_SHAPE_REASON_TEXTURE_DESC, "VS textures forbidden");

    fixture_default(&f);
    f.ps.spi_ps_input_ena = 0u;
    f.ps.spi_ps_input_addr = 0u;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "PS invalid SPI input ena");

    fixture_default(&f);
    f.ps.db_shader_control = 0x40u; /* KILL_ENABLE without has_discard */
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "PS discard/kill mismatch");

    fixture_default(&f);
    f.vs.wave_size = 64u;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "VS must be Wave32");

    fixture_default(&f);
    f.vs.rsrc2 = 0u; /* SCRATCH_EN=0 with 3072 bytes/wave */
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "scratch bytes without SCRATCH_EN");

    fixture_default(&f);
    f.vs.arg_abi = 1u; /* arg-table layout */
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "non-direct argument layout");

    fixture_default(&f);
    f.vs.n_scalars = 1u;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "scalar arguments refused");

    /* Multiple buffers with valid exact user SGPR budget accepted. */
    {
        fixture fv;
        nvmtl_g2_pipeline_shape s;
        fixture_default(&fv);
        fv.vs.n_buffers = 2u;
        fv.vs.user_sgprs = 8u;
        fv.vs.attr_ring_sgpr_offset = 4u;
        fv.vs.buffer_binding[0] = 3u;
        fv.vs.buffer_binding[1] = 7u;
        fv.ps.n_buffers = 2u;
        fv.ps.user_sgprs = 4u;
        fv.ps.buffer_binding[0] = 2u;
        fv.ps.buffer_binding[1] = 5u;
        expect_ok(&fv, "multi-buffer sparse AIR metadata", &s);
        CHECK(s.vs.n_buffers == 2u && s.vs.buffer_binding[0] == 3u &&
              s.vs.buffer_binding[1] == 7u &&
              s.ps.n_buffers == 2u && s.ps.buffer_binding[0] == 2u &&
              s.ps.buffer_binding[1] == 5u,
              "multi-buffer sparse binding mapping");
    }

    /* Base-instance slot requires the extra 2 user SGPRs. */
    {
        fixture fv;
        nvmtl_g2_pipeline_shape s;
        fixture_default(&fv);
        fv.vs.has_base_instance_slot = 1u;
        fv.vs.user_sgprs = 8u;
        expect_ok(&fv, "VS base-instance slot", &s);
        CHECK(s.vs.has_base_instance_slot == 1u && s.vs.user_sgprs == 8u,
              "VS base-instance mapping");
    }
    fixture_default(&f);
    f.vs.has_base_instance_slot = 1u; /* user_sgprs stays 6 */
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "base-instance slot SGPR budget mismatch");

    /* Textured PS with real binding metadata accepted. */
    {
        fixture fv;
        nvmtl_g2_pipeline_shape s;
        fixture_default(&fv);
        fv.ps.rsrc1 = 0x002C0001u;
        fv.ps.rsrc2 = 0x00000004u;
        fv.ps.rsrc3 = 0x007F003Fu;
        fv.ps.rsrc4 = 0x00020000u;
        fv.ps.user_sgprs = 4u;
        fv.ps.n_buffers = 1u;
        fv.ps.buffer_binding[0] = 0u;
        fv.ps.has_textures = 1u;
        fv.ps.n_textures = 1u;
        fv.ps.n_samplers = 1u;
        fv.ps.desc_table_sgpr_offset = 2u;
        fv.ps.tex_slot_count = 2u;
        fv.ps.tex_slots[0].kind = NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D;
        fv.ps.tex_slots[0].metal_index = 0u;
        fv.ps.tex_slots[1].kind = NVMTL_G1_TEX_SLOT_KIND_SAMPLER;
        fv.ps.tex_slots[1].metal_index = 0u;
        expect_ok(&fv, "textured PS metadata", &s);
        CHECK(s.ps.has_textures == 1u && s.ps.n_textures == 1u &&
              s.ps.n_samplers == 1u && s.ps.n_buffers == 1u &&
              s.ps.user_sgprs == 4u, "textured PS mapping");
    }
}

/* ---- Depth attachment / missing metadata rejection matrix --------------------------------------------------------- */

static void test_missing_metadata_errors(void)
{
    fixture f;
    nvmtl_g2_normalized_pipeline norm;
    char err[160];

    fixture_default(&f);
    f.in.pipeline = NULL;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_NULL_PASS,
                  NVMTL_G2_SHAPE_REASON_NULL_ARG, "missing captured pipeline descriptor");
    CHECK(nvmtl_g2_runtime_adapter_normalize(&f.in, &norm, err, sizeof err) ==
          NVMTL_G2_ADAPTER_ERR_MISSING_METADATA, "missing pipeline normalize status");

    fixture_default(&f);
    f.in.depth_stencil = NULL;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                  NVMTL_G2_SHAPE_REASON_MALFORMED, "missing depth/stencil state");
    CHECK(nvmtl_g2_runtime_adapter_normalize(&f.in, &norm, err, sizeof err) ==
          NVMTL_G2_ADAPTER_ERR_MALFORMED, "missing depth/stencil normalize status");

    fixture_default(&f);
    f.in.vs = NULL;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "missing compiled VS metadata");

    fixture_default(&f);
    f.in.ps = NULL;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                  NVMTL_G2_SHAPE_REASON_SHADER_META, "missing compiled PS metadata");

    fixture_default(&f);
    f.in.declares_depth_attachment = 1u; /* no captured attachment */
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                  NVMTL_G2_SHAPE_REASON_MALFORMED, "declared depth attachment without metadata");

    fixture_default(&f);
    f.in.declares_stencil_attachment = 1u;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                  NVMTL_G2_SHAPE_REASON_MALFORMED, "declared stencil attachment without metadata");

    fixture_default(&f);
    f.da.present = 1;
    f.da.format = 0u; /* missing format */
    f.in.declares_depth_attachment = 1u;
    fixture_refresh(&f);
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_DEPTH_FORMAT,
                  NVMTL_G2_SHAPE_REASON_DEPTH_FORMAT, "depth attachment missing pixel format");

    fixture_default(&f);
    f.da.present = 1;
    f.da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    f.in.declares_depth_attachment = 1u;
    f.in.declares_stencil_attachment = 1u; /* no stencil format/plane */
    fixture_refresh(&f);
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_DEPTH_FORMAT,
                  NVMTL_G2_SHAPE_REASON_DEPTH_FORMAT, "declared stencil attachment missing plane");

    fixture_default(&f);
    f.da.present = 1;
    f.da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    f.da.stencil_separate = 2;
    f.in.declares_depth_attachment = 1u;
    fixture_refresh(&f);
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                  NVMTL_G2_SHAPE_REASON_MALFORMED, "malformed stencil_separate flag");

    fixture_default(&f);
    f.da.present = 0; /* non-zero fields with present=0 */
    f.da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    f.in.depth_attachment = &f.da;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                  NVMTL_G2_SHAPE_REASON_MALFORMED, "depth metadata non-zero while present=0");

    fixture_default(&f);
    f.in.declares_depth_attachment = 2u;
    expect_reject(&f, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                  NVMTL_G2_SHAPE_REASON_MALFORMED, "malformed depth declaration flag");

    /* Null adapter arguments return ERR_ARG and invalidate caller output. */
    {
        nvmtl_g2_committed_shape committed;
        nvmtl_g2_pipeline_shape shape;
        nvmtl_g2_committed_shape_init(&committed);
        committed.valid = 1u;
        committed.commit_count = 7u;
        char aerr[160];
        int rc = nvmtl_g2_runtime_adapter_build_and_commit(NULL, &committed, &shape, aerr, sizeof aerr);
        CHECK(rc == NVMTL_G2_BACKEND_ERR_ARG && committed.valid == 0u &&
              aerr[0] != '\0' && shape.eligible == 0u,
              "null adapter input invalidates stale committed state");
        rc = nvmtl_g2_runtime_adapter_build_and_commit(&f.in, NULL, &shape, aerr, sizeof aerr);
        CHECK(rc == NVMTL_G2_BACKEND_ERR_ARG && aerr[0] != '\0',
              "null committed output rejected");
        rc = nvmtl_g2_runtime_adapter_build_and_commit(&f.in, &committed, NULL, aerr, sizeof aerr);
        CHECK(rc == NVMTL_G2_BACKEND_ERR_ARG && aerr[0] != '\0' && committed.valid == 0u,
              "null diagnostic output rejected");
        rc = nvmtl_g2_runtime_adapter_normalize(NULL, &norm, aerr, sizeof aerr);
        CHECK(rc == NVMTL_G2_ADAPTER_ERR_ARG, "null normalize input status");
        rc = nvmtl_g2_runtime_adapter_normalize(&f.in, NULL, aerr, sizeof aerr);
        CHECK(rc == NVMTL_G2_ADAPTER_ERR_ARG, "null normalize output status");
    }
}

/* ---- 4x MSAA / stale output / production store adapter ----------------------------------------------------------- */

static void test_msaa_and_commit_contract(void)
{
    static const uint32_t k_samples[] = { 2u, 4u, 8u };
    fixture f;
    for (size_t i = 0u; i < sizeof k_samples / sizeof k_samples[0]; i++) {
        fixture_default(&f);
        f.pd.sample_count = k_samples[i];
        char label[96];
        (void)snprintf(label, sizeof label, "MSAA %ux", k_samples[i]);
        expect_reject(&f, NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED,
                      NVMTL_G2_SHAPE_REASON_MSAA_UNSUPPORTED, label);
    }

    /* Reused output: successful commit followed by invalid 4x input and invalid
     * ops must never keep a stale eligible snapshot or reach the callback. */
    fixture_default(&f);
    nvmtl_g2_committed_shape committed;
    nvmtl_g2_pipeline_shape shape;
    char err[160];
    CHECK(nvmtl_g2_runtime_adapter_build_and_commit(&f.in, &committed, &shape,
                                                    err, sizeof err) == NVMTL_G2_BACKEND_OK,
          "reuse: first valid commit");
    CHECK(committed.valid == 1u && committed.callback_calls == 1u &&
          committed.commit_count == 1u, "reuse: first commit state");
    f.pd.sample_count = 4u;
    memset(&shape, 0x5A, sizeof shape); /* caller-mutated stale output */
    const int rc4 = nvmtl_g2_runtime_adapter_build_and_commit(&f.in, &committed, &shape,
                                                              err, sizeof err);
    CHECK(rc4 == NVMTL_G2_BACKEND_ERR_REJECTED, "reuse: 4x rejected");
    CHECK(committed.valid == 0u && committed.callback_calls == 0u &&
          committed.commit_count == 0u,
          "reuse: 4x satisfies zero callbacks and invalidates stale commit");
    CHECK(shape.eligible == 0u &&
          (shape.reject_mask & NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED) != 0u,
          "reuse: 4x replaces stale output with fail-closed diagnostics");
    CHECK(memcmp(&committed.shape, &shape, sizeof shape) == 0,
          "reuse: committed rejection diagnostics match output");

    /* The production store ops table passes backend_ops_check and is always
     * driven with a fresh stack-local shape (never caller memory). */
    fixture_default(&f);
    nvmtl_g2_normalized_pipeline norm;
    char nerr[160];
    CHECK(nvmtl_g2_runtime_adapter_normalize(&f.in, &norm, nerr, sizeof nerr) == 0,
          "store ops: normalize ok");
    nvmtl_g2_backend_ops ops;
    nvmtl_g2_committed_shape store;
    nvmtl_g2_backend_ops_init_store(&ops, &store, "item309-store");
    CHECK(nvmtl_g2_backend_ops_check(&ops, nerr, sizeof nerr) == NVMTL_G2_BACKEND_OK &&
          ops.abi_version == NVMTL_G2_BACKEND_OPS_ABI_VERSION &&
          ops.struct_size == (uint32_t)sizeof ops &&
          ops.commit_pipeline_shape == nvmtl_g2_commit_shape_copy &&
          ops.ctx == &store && store.abi_version == NVMTL_G2_ADAPTER_ABI_VERSION &&
          store.valid == 0u, "store ops init contract");
    CHECK(nvmtl_g2_backend_build_and_commit(&ops, &norm.metal, &norm.air, &shape,
                                            err, sizeof err) == NVMTL_G2_BACKEND_OK,
          "store ops build_and_commit ok");
    CHECK(store.valid == 1u && store.callback_calls == 1u && store.commit_count == 1u &&
          store.shape.eligible == 1u && memcmp(&store.shape, &shape, sizeof shape) == 0,
          "store ops value copy");
    CHECK(memcmp(&store.shape, &shape, sizeof shape) == 0 &&
          (const void *)&store.shape != (const void *)&shape,
          "store ops received fresh local shape, not caller output");

    /* Store callback refuses malformed / ineligible / null shape directly. */
    nvmtl_g2_committed_shape direct;
    nvmtl_g2_committed_shape_init(&direct);
    CHECK(nvmtl_g2_commit_shape_copy(NULL, &shape) != 0, "store callback refuses null ctx");
    CHECK(nvmtl_g2_commit_shape_copy(&direct, NULL) != 0 &&
          direct.valid == 0u && direct.callback_calls == 1u,
          "store callback refuses null shape");
    {
        nvmtl_g2_pipeline_shape bad = shape;
        bad.eligible = 0u;
        bad.reject_mask = NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED;
        bad.reason = NVMTL_G2_SHAPE_REASON_MSAA_UNSUPPORTED;
        CHECK(nvmtl_g2_commit_shape_copy(&direct, &bad) != 0 &&
              direct.valid == 0u && direct.commit_count == 0u,
              "store callback refuses ineligible shape");
        bad = shape;
        bad.sample_count = 4u;
        CHECK(nvmtl_g2_commit_shape_copy(&direct, &bad) != 0 && direct.valid == 0u,
              "store callback refuses 4x sample_count");
        bad = shape;
        bad.color_target_count = 2u; /* active_mrt_mask still 1 */
        CHECK(nvmtl_g2_commit_shape_copy(&direct, &bad) != 0 && direct.valid == 0u,
              "store callback refuses MRT mask mismatch");
        bad = shape;
        bad.abi_version = 0xDEADBEEFu;
        CHECK(nvmtl_g2_commit_shape_copy(&direct, &bad) != 0 && direct.valid == 0u,
              "store callback refuses ABI mismatch");
    }
    /* Store callback copies by value; poisoning caller memory after commit does
     * not alter the committed record. */
    {
        nvmtl_g2_committed_shape one;
        nvmtl_g2_committed_shape_init(&one);
        nvmtl_g2_pipeline_shape temp = shape;
        CHECK(nvmtl_g2_commit_shape_copy(&one, &temp) == 0 && one.valid == 1u,
              "store callback accepts valid shape");
        nvmtl_g2_pipeline_shape before = one.shape;
        memset(&temp, 0xA5, sizeof temp);
        CHECK(memcmp(&one.shape, &before, sizeof before) == 0,
              "store callback retains no stack-local shape pointer");
        /* Uninitialized ABI is refused without accepting the shape. */
        nvmtl_g2_committed_shape raw;
        memset(&raw, 0, sizeof raw);
        CHECK(nvmtl_g2_commit_shape_copy(&raw, &shape) != 0 && raw.valid == 0u,
              "store callback requires initialized ABI");
    }
}

static void test_backend_callback_zero_on_invalid(void)
{
    fixture f;
    nvmtl_g2_normalized_pipeline norm;
    nvmtl_g2_backend_ops ops;
    mock_backend mock;
    nvmtl_g2_pipeline_shape shape;
    char err[160];

    /* Valid producer path reaches the external mock exactly once with a fresh
     * stack-local shape (not the caller diagnostic output). */
    fixture_default(&f);
    memset(&mock, 0, sizeof mock);
    mock_ops_init(&ops, &mock, "item309-external-mock");
    CHECK(nvmtl_g2_runtime_adapter_normalize(&f.in, &norm, err, sizeof err) == 0,
          "mock: normalize valid fixture");
    CHECK(nvmtl_g2_backend_build_and_commit(&ops, &norm.metal, &norm.air, &shape,
                                            err, sizeof err) == NVMTL_G2_BACKEND_OK,
          "mock: valid fixture accepted");
    CHECK(mock.calls == 1 && mock.last_ptr != (const void *)&shape &&
          memcmp(&mock.last, &shape, sizeof shape) == 0,
          "mock: fresh local shape delivered");

    /* 4x MSAA normalized producer input is rejected by the checked builder
     * before any backend callback invocation. */
    f.pd.sample_count = 4u;
    memset(&mock, 0, sizeof mock);
    mock_ops_init(&ops, &mock, "item309-external-mock");
    CHECK(nvmtl_g2_runtime_adapter_normalize(&f.in, &norm, err, sizeof err) == 0,
          "mock: 4x normalization preserves producer value for builder");
    memset(&shape, 0x5A, sizeof shape);
    const int rc = nvmtl_g2_backend_build_and_commit(&ops, &norm.metal, &norm.air,
                                                     &shape, err, sizeof err);
    CHECK(rc == NVMTL_G2_BACKEND_ERR_REJECTED, "mock: 4x rejected before backend");
    CHECK(mock.calls == 0, "mock: 4x invoked backend %d times", mock.calls);
    CHECK(shape.eligible == 0u &&
          (shape.reject_mask & NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED) != 0u,
          "mock: 4x fail-closed diagnostics");

    /* Unsupported feature and malformed AIR metadata likewise never reach it. */
    fixture_default(&f);
    f.in.depth_bias = 1;
    CHECK(nvmtl_g2_runtime_adapter_normalize(&f.in, &norm, err, sizeof err) == 0,
          "mock: depth-bias normalization");
    memset(&mock, 0, sizeof mock);
    mock_ops_init(&ops, &mock, "item309-external-mock");
    CHECK(nvmtl_g2_backend_build_and_commit(&ops, &norm.metal, &norm.air, &shape,
                                            err, sizeof err) == NVMTL_G2_BACKEND_ERR_REJECTED &&
          mock.calls == 0, "mock: depth-bias rejected with zero callbacks");

    fixture_default(&f);
    f.vs.has_binding_map = 0u;
    f.vs.n_buffers = 1u;
    memset(&mock, 0, sizeof mock);
    mock_ops_init(&ops, &mock, "item309-external-mock");
    CHECK(nvmtl_g2_runtime_adapter_normalize(&f.in, &norm, err, sizeof err) ==
          NVMTL_G2_ADAPTER_ERR_MISSING_METADATA,
          "mock: missing AIR binding map rejected during normalization");
    CHECK(mock.calls == 0, "mock: normalize rejection never calls backend");
}

int main(void)
{
    test_real_producer_scenes();
    test_color_formats_and_blend();
    test_raster_and_features();
    test_vertex_descriptor();
    test_air_metadata_errors();
    test_missing_metadata_errors();
    test_msaa_and_commit_contract();
    test_backend_callback_zero_on_invalid();

    if (g_failures != 0) {
        fprintf(stderr, "Item309 stage 3B adapter: %d checks, %d failures\n", g_checks, g_failures);
        return 1;
    }
    printf("Item309 stage 3B adapter: %d checks, 0 failures\n", g_checks);
    return 0;
}
