/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: MIT
 *
 * test_item309_g2_differential.c - Item 309 stage 3B CPU-only differential
 * parity between the production runtime adapter output and the existing
 * pure-C G2 emitter/classifier contracts:
 *   - adapter shape -> nvmtl_g2_classify_pass() eligibility parity;
 *   - adapter shape -> nvmtl_g2_emit_pass() emitted register parity for color
 *     format/blend/write-mask, VS/PS metadata, raster and depth/stencil state;
 *   - color format bpp, vertex V# format element bytes and full blend equation
 *     oracle parity through nvmtl_g2_color_format_bpp(),
 *     nvmtl_g2_vbo_format_info() and nvmtl_g2_encode_blend_state().
 *
 * Strictly offline CPU-only: no GPU, Metal framework, Vulkan, SPIR-V, LLVM,
 * RADV, translator, IOKit or live-state calls.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_g2_runtime_adapter.h"
#include "nvmtl_native_render_g2.h"

#define ASSERT_EQ(a, b, msg) _Static_assert((a) == (b), msg)
ASSERT_EQ((int)NVMTL_G2_SHAPE_COLOR_FMT_RGBA8_UNORM, (int)NVMTL_G2_COLOR_FMT_RGBA8_UNORM, "color enum parity");
ASSERT_EQ((int)NVMTL_G2_SHAPE_DEPTH_FMT_D32F, (int)NVMTL_G2_DEPTH_FMT_D32F, "depth enum parity");
ASSERT_EQ((int)NVMTL_G2_SHAPE_CMP_LESS, (int)NVMTL_G2_CMP_LESS, "compare enum parity");
ASSERT_EQ((int)NVMTL_G2_SHAPE_STENCIL_REPLACE, (int)NVMTL_G2_STENCIL_OP_REPLACE, "stencil enum parity");
ASSERT_EQ((int)NVMTL_G2_SHAPE_CULL_BACK, (int)NVMTL_G2_CULL_BACK, "cull enum parity");
ASSERT_EQ((int)NVMTL_G2_SHAPE_FRONT_FACE_CW, (int)NVMTL_G2_FRONT_FACE_CW, "front-face enum parity");
ASSERT_EQ((int)NVMTL_G2_SHAPE_BLEND_OPAQUE, (int)NVMTL_G2_BLEND_OPAQUE, "blend enum parity");
ASSERT_EQ((int)NVMTL_G2_SHAPE_VBO_FMT_R32G32B32A32_FLOAT, (int)NVMTL_G2_VBO_FMT_R32G32B32A32_FLOAT,
          "vbo enum parity");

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

/* ---- Producer fixtures (same real values as the adapter unit suite) ----------------------------------------------- */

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
    s->attr_ring_sgpr_offset = 2u;
    s->num_outputs = 1u;
    s->spi_shader_pos_format = 0x4u;
    s->vs_param_exports = 1u;
    s->vs_has_attr_ring = 1u;
    s->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    s->n_buffers = 1u;
    s->buffer_binding[0] = 0u;
}

static void shader_ps_stage3_vertex(nvmtl_g1_runtime_compiled_shader *s)
{
    shader_clear(s);
    s->stage = NVMTL_G2_SHAPE_STAGE_FRAGMENT;
    s->wave_size = 32u;
    s->rsrc1 = 0x002CC001u;
    s->rsrc3 = 0x007F003Fu;
    s->rsrc4 = 0x00030000u;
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
    s->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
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
    fixture_refresh(f);
}

/* ---- Build an existing G2 pass descriptor from the adapter shape -------------------------------------------------- */

static void pass_from_shape(const nvmtl_g2_pipeline_shape *s,
                            nvmtl_g2_pass_desc_t *pass, nvmtl_g2_draw_t *draw)
{
    memset(pass, 0, sizeof *pass);
    memset(draw, 0, sizeof *draw);

    pass->color_target_count = s->color_target_count;
    for (uint32_t i = 0u; i < s->color_target_count; i++) {
        nvmtl_g2_color_target_t *rt = &pass->color_targets[i];
        const uint32_t bpp = s->color[i].bpp ? s->color[i].bpp : 4u;
        rt->gpu_va = 0xFFFF800000200000ull + (uint64_t)i * 0x40000ull;
        rt->width = 64u;
        rt->height = 64u;
        rt->pitch_bytes = (64u * bpp + 255u) & ~255u;
        rt->format = (nvmtl_g2_color_format_t)s->color[i].format;
        rt->blend = (nvmtl_g2_blend_mode_t)s->color[i].blend_mode;
        rt->write_mask = (uint8_t)s->color[i].write_mask;
        rt->has_blend_state = 1;
        rt->blend_state.enabled = (int)s->color[i].blend_enabled;
        rt->blend_state.src_rgb = s->color[i].src_rgb;
        rt->blend_state.dst_rgb = s->color[i].dst_rgb;
        rt->blend_state.rgb_op = s->color[i].rgb_op;
        rt->blend_state.src_alpha = s->color[i].src_alpha;
        rt->blend_state.dst_alpha = s->color[i].dst_alpha;
        rt->blend_state.alpha_op = s->color[i].alpha_op;
        rt->sample_count = 1u;
    }

    if (s->depth.depth_format != NVMTL_G2_SHAPE_DEPTH_FMT_NONE) {
        pass->depth_target.format = (nvmtl_g2_depth_format_t)s->depth.depth_format;
        pass->depth_target.z_gpu_va = 0xFFFF800000800000ull;
        pass->depth_target.stencil_gpu_va = s->depth.has_stencil
            ? 0xFFFF800000900000ull : 0ull;
        pass->depth_target.width = 64u;
        pass->depth_target.height = 64u;
        pass->depth_target.z_sw_mode = 24u;
        pass->depth_target.s_sw_mode = s->depth.has_stencil ? 24u : 0u;
        pass->depth_target.clear_depth = 1.0f;
        pass->depth_target.clear_stencil = 0u;
        pass->depth_target.sample_count = 1u;
    }

    pass->sample_count = s->sample_count;
    pass->viewport.x = 0.0f;
    pass->viewport.y = 0.0f;
    pass->viewport.width = 64.0f;
    pass->viewport.height = 64.0f;
    pass->viewport.min_depth = 0.0f;
    pass->viewport.max_depth = 1.0f;
    pass->has_scissor = 0;
    pass->raster.cull_mode = (nvmtl_g2_cull_mode_t)s->cull_mode;
    pass->raster.front_face = (nvmtl_g2_front_face_t)s->front_face;
    pass->raster.provoking_vtx_last = 0;
    pass->raster.line_fill = (int)s->line_fill;
    pass->depth_stencil.depth_test_enable = (int)s->depth.depth_test_enable;
    pass->depth_stencil.depth_write_enable = (int)s->depth.depth_write_enable;
    pass->depth_stencil.depth_compare_op = (nvmtl_g2_compare_op_t)s->depth.depth_compare_op;
    pass->depth_stencil.depth_clamp_enable = (int)s->depth.depth_clamp_enable;
    pass->depth_stencil.stencil_test_enable = (int)s->depth.stencil_test_enable;
    pass->depth_stencil.backface_stencil_enable = (int)s->depth.backface_stencil_enable;
    pass->depth_stencil.front_stencil.compare_op = (nvmtl_g2_compare_op_t)s->depth.front.compare_op;
    pass->depth_stencil.front_stencil.fail_op = (nvmtl_g2_stencil_op_t)s->depth.front.fail_op;
    pass->depth_stencil.front_stencil.depth_fail_op = (nvmtl_g2_stencil_op_t)s->depth.front.depth_fail_op;
    pass->depth_stencil.front_stencil.pass_op = (nvmtl_g2_stencil_op_t)s->depth.front.pass_op;
    pass->depth_stencil.front_stencil.reference = (uint8_t)s->depth.front.reference;
    pass->depth_stencil.front_stencil.read_mask = (uint8_t)s->depth.front.read_mask;
    pass->depth_stencil.front_stencil.write_mask = (uint8_t)s->depth.front.write_mask;
    pass->depth_stencil.back_stencil.compare_op = (nvmtl_g2_compare_op_t)s->depth.back.compare_op;
    pass->depth_stencil.back_stencil.fail_op = (nvmtl_g2_stencil_op_t)s->depth.back.fail_op;
    pass->depth_stencil.back_stencil.depth_fail_op = (nvmtl_g2_stencil_op_t)s->depth.back.depth_fail_op;
    pass->depth_stencil.back_stencil.pass_op = (nvmtl_g2_stencil_op_t)s->depth.back.pass_op;
    pass->depth_stencil.back_stencil.reference = (uint8_t)s->depth.back.reference;
    pass->depth_stencil.back_stencil.read_mask = (uint8_t)s->depth.back.read_mask;
    pass->depth_stencil.back_stencil.write_mask = (uint8_t)s->depth.back.write_mask;

    pass->attr_ring_va = 0xFFFF800000100000ull;
    pass->attr_ring_bytes = NVMTL_G2_ATTR_RING_DEFAULT_BYTES;
    if (s->needs_scratch) {
        pass->scratch_va = 0x000100800000ull;
        pass->scratch_waves = 384u;
        pass->scratch_bytes_per_wave = s->scratch_bytes_per_wave;
    }
    pass->draw_count = 1u;
    pass->draws = draw;

    draw->prim_type = NVMTL_G2_PRIM_TRILIST;
    draw->index_type = NVMTL_G2_INDEX_NONE;
    draw->vertex_or_index_count = 3u;
    draw->instance_count = 1u;
    draw->base_vertex = 0;
    draw->first_instance = 0u;

    draw->vs.isa_va = 0x000100010000ull;
    draw->vs.wave_size = s->vs.wave_size;
    draw->vs.rsrc1 = s->vs.rsrc1;
    draw->vs.rsrc2 = s->vs.rsrc2;
    draw->vs.rsrc3 = s->vs.rsrc3;
    draw->vs.rsrc4 = s->vs.rsrc4;
    draw->vs.vs_param_exports = s->vs.vs_param_exports;
    draw->vs.pa_cl_vs_out_cntl = s->vs.pa_cl_vs_out_cntl;
    draw->vs.spi_shader_pos_format = s->vs.spi_shader_pos_format;
    draw->vs.user_sgpr_count = s->vs.user_sgprs;
    draw->vs.n_buffers = s->vs.n_buffers;
    for (uint32_t b = 0u; b < s->vs.n_buffers && b < NVMTL_G2_MAX_BUFFER_SLOTS; b++)
        draw->vs.buffer_vas[b] = 0xFFFF800000300000ull + (uint64_t)b * 0x10000ull;
    if (s->vs.n_buffers > 0u) draw->vs.ubo_va = draw->vs.buffer_vas[0];

    draw->ps.isa_va = 0x000100012000ull;
    draw->ps.wave_size = s->ps.wave_size;
    draw->ps.rsrc1 = s->ps.rsrc1;
    draw->ps.rsrc2 = s->ps.rsrc2;
    draw->ps.rsrc3 = s->ps.rsrc3;
    draw->ps.rsrc4 = s->ps.rsrc4;
    draw->ps.spi_ps_input_ena = s->ps.spi_ps_input_ena;
    draw->ps.spi_ps_input_addr = s->ps.spi_ps_input_addr;
    draw->ps.num_interp = s->ps.num_interp;
    draw->ps.spi_shader_col_format = s->ps.spi_shader_col_format;
    draw->ps.cb_shader_mask = s->ps.cb_shader_mask;
    draw->ps.db_shader_control = s->ps.db_shader_control;
    draw->ps.spi_baryc_cntl = s->ps.spi_baryc_cntl;
    draw->ps.n_ps_input_cntl = s->ps.spi_ps_input_cntl_count;
    for (uint32_t k = 0u; k < s->ps.spi_ps_input_cntl_count && k < NVMTL_G2_MAX_PS_INPUT_CNTL; k++)
        draw->ps.ps_input_cntl[k] = s->ps.spi_ps_input_cntl[k];
    draw->ps.user_sgpr_count = s->ps.user_sgprs;
    draw->ps.has_discard = (int)s->ps.has_discard;
    draw->ps.n_buffers = s->ps.n_buffers;
    for (uint32_t b = 0u; b < s->ps.n_buffers && b < NVMTL_G2_MAX_BUFFER_SLOTS; b++)
        draw->ps.buffer_vas[b] = 0xFFFF800000500000ull + (uint64_t)b * 0x10000ull;
    if (s->ps.n_buffers > 0u) draw->ps.ubo_va = draw->ps.buffer_vas[0];
    draw->ps_uses_textures = (int)s->ps.has_textures;
    if (s->ps.has_textures) {
        pass->n_frag_textures = s->ps.n_textures;
        pass->n_frag_samplers = s->ps.n_samplers;
        pass->set0_table_va = 0xFFFF800000600000ull;
    }

    if (s->has_vertex_descriptor) {
        draw->has_vertex_descriptor = 1;
        draw->vertex_attr_count = s->vertex_attr_count;
        draw->vbo_count = s->vertex_attr_count;
        draw->vertex_layout_count = s->vertex_layout_count;
        for (uint32_t a = 0u; a < s->vertex_attr_count; a++) {
            const nvmtl_g2_pipeline_shape_vertex_attr *at = &s->vertex_attrs[a];
            draw->vertex_attrs[a].location = at->location;
            draw->vertex_attrs[a].buffer_index = at->slot;
            draw->vertex_attrs[a].offset_bytes = at->offset_bytes;
            draw->vertex_attrs[a].format = (nvmtl_g2_vbo_format_t)at->vbo_format;
            draw->vertex_attrs[a].step_function = (nvmtl_g2_vertex_step_t)at->step_function;
            draw->vertex_attrs[a].step_rate = at->step_rate;
            uint32_t stride = 16u;
            for (uint32_t l = 0u; l < s->vertex_layout_count; l++)
                if (s->vertex_layouts[l].slot == at->slot)
                    stride = s->vertex_layouts[l].stride_bytes
                                 ? s->vertex_layouts[l].stride_bytes : 16u;
            if (stride < at->offset_bytes + at->elem_bytes)
                stride = at->offset_bytes + at->elem_bytes;
            draw->vbos[a].gpu_va = 0xFFFF800000300000ull + (uint64_t)a * 0x1000ull;
            draw->vbos[a].size_bytes = 4u;
            draw->vbos[a].stride_bytes = stride;
            draw->vbos[a].format = (nvmtl_g2_vbo_format_t)at->vbo_format;
            draw->vbos[a].num_records = 4u;
        }
        for (uint32_t l = 0u; l < s->vertex_layout_count; l++) {
            draw->vertex_layouts[l].buffer_index = s->vertex_layouts[l].slot;
            draw->vertex_layouts[l].stride_bytes = s->vertex_layouts[l].stride_bytes
                                                       ? s->vertex_layouts[l].stride_bytes : 16u;
            draw->vertex_layouts[l].step_function =
                (nvmtl_g2_vertex_step_t)s->vertex_layouts[l].step_function;
            draw->vertex_layouts[l].step_rate = s->vertex_layouts[l].step_rate;
        }
    }
}

static int find_reg(const uint32_t *ib, size_t ndw, uint8_t kind, uint32_t reg, uint32_t *out)
{
    uint32_t val = 0u;
    int found = 0;
    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (payload > ndw - pos - 1u) return -1;
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG || op == NVMTL_GFX11_PKT3_SET_SH_REG ||
            op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG || op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX) {
            if (payload < 2u) return -1;
            const uint32_t raw = ib[pos + 1u];
            const uint32_t idx = raw & 0xFFFFu;
            uint32_t base = 0u;
            uint8_t k = 0u;
            if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) {
                base = NVMTL_GFX11_CONTEXT_REG_BASE + idx * 4u;
                k = 0u;
            } else if (op == NVMTL_GFX11_PKT3_SET_SH_REG) {
                base = NVMTL_GFX11_SH_REG_BASE + idx * 4u;
                k = 1u;
            } else if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG) {
                base = NVMTL_GFX11_UCONFIG_REG_BASE + idx * 4u;
                k = 2u;
            } else {
                base = NVMTL_GFX11_UCONFIG_REG_BASE + idx * 4u;
                const uint32_t sel = raw >> 28;
                k = (sel == 1u) ? 3u : ((sel == 2u) ? 4u : 5u);
            }
            for (uint32_t i = 0u; i < payload - 1u; i++) {
                if (k == kind && base + i * 4u == reg) {
                    val = ib[pos + 2u + i];
                    found = 1;
                }
            }
        }
        pos += 1u + (size_t)payload;
    }
    if (found && out) *out = val;
    return found ? 0 : -1;
}

static uint32_t expected_sc_mode(const nvmtl_g2_pipeline_shape *s)
{
    const uint32_t cull_front = (s->cull_mode == NVMTL_G2_CULL_FRONT) ? 1u : 0u;
    const uint32_t cull_back = (s->cull_mode == NVMTL_G2_CULL_BACK) ? 1u : 0u;
    const uint32_t ptype = s->line_fill ? NVMTL_G2_V_028814_X_DRAW_LINES
                                        : NVMTL_G2_V_028814_X_DRAW_TRIANGLES;
    return NVMTL_G2_S_028814_CULL_FRONT(cull_front) |
           NVMTL_G2_S_028814_CULL_BACK(cull_back) |
           NVMTL_G2_S_028814_FACE(s->front_face) |
           NVMTL_G2_S_028814_POLY_MODE(s->line_fill ? NVMTL_G2_V_028814_X_DUAL_MODE
                                                    : NVMTL_G2_V_028814_X_DISABLE_POLY_MODE) |
           NVMTL_G2_S_028814_POLYMODE_FRONT_PTYPE(ptype) |
           NVMTL_G2_S_028814_POLYMODE_BACK_PTYPE(ptype) |
           NVMTL_G2_S_028814_PROVOKING_VTX_LAST(0u) |
           NVMTL_G2_S_028814_KEEP_TOGETHER_ENABLE(s->line_fill ? 1u : 0u);
}

static uint32_t expected_db_z_info(const nvmtl_g2_pipeline_shape *s)
{
    if (s->depth.depth_format == NVMTL_G2_SHAPE_DEPTH_FMT_NONE) return 0u;
    uint32_t fmt = NVMTL_G2_V_028040_Z_INVALID;
    if (s->depth.depth_format == NVMTL_G2_SHAPE_DEPTH_FMT_D32F ||
        s->depth.depth_format == NVMTL_G2_SHAPE_DEPTH_FMT_D32F_S8)
        fmt = NVMTL_G2_V_028040_Z_32_FLOAT;
    else if (s->depth.depth_format == NVMTL_G2_SHAPE_DEPTH_FMT_D16)
        fmt = NVMTL_G2_V_028040_Z_16;
    return NVMTL_G2_S_028040_FORMAT(fmt) | NVMTL_G2_S_028040_SW_MODE(24u) |
           NVMTL_G2_S_028040_ITERATE_256(1u);
}

static void differential_case(fixture *f, const char *label)
{
    nvmtl_g2_committed_shape committed;
    nvmtl_g2_pipeline_shape shape;
    char err[160];
    const int rc = nvmtl_g2_runtime_adapter_build_and_commit(&f->in, &committed, &shape,
                                                              err, sizeof err);
    CHECK(rc == NVMTL_G2_BACKEND_OK, "%s: adapter rejected (%s)", label, err);

    nvmtl_g2_pass_desc_t pass;
    nvmtl_g2_draw_t draw;
    pass_from_shape(&shape, &pass, &draw);
    nvmtl_g2_eligibility_t elig = nvmtl_g2_classify_pass(&pass);
    CHECK(elig.eligible && elig.reject_mask == 0u,
          "%s: existing classifier rejected adapter shape (0x%x)", label, elig.reject_mask);

    uint32_t *ib_buf = (uint32_t *)calloc(NVMTL_G2_RUNTIME_MAX_IB_DWORDS, sizeof(uint32_t));
    CHECK(ib_buf != NULL, "%s: IB allocation", label);
    if (!ib_buf) return;
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, ib_buf, NVMTL_G2_RUNTIME_MAX_IB_DWORDS);
    nvmtl_g2_eligibility_t e2;
    memset(&e2, 0, sizeof e2);
    const nvmtl_g2_status_t est = nvmtl_g2_emit_pass(&ib, &pass, &e2);
    if (est != NVMTL_G2_OK)
        fprintf(stderr, "FAIL emit [%s]: status=%d (%s)\n", label, (int)est,
                nvmtl_g2_status_name(est));
    CHECK(est == NVMTL_G2_OK && e2.eligible && e2.reject_mask == 0u,
          "%s: existing emitter refused adapter shape", label);
    const uint32_t *ibd = ib.buf;
    const size_t ndw = ib.ndw;
    uint32_t v = 0u;

    /* Color target mask and blend equations parity. */
    uint32_t exp_mask = 0u;
    for (uint32_t i = 0u; i < shape.color_target_count; i++)
        exp_mask |= (shape.color[i].write_mask & 0xFu) << (i * 4u);
    CHECK(find_reg(ibd, ndw, 0u, NVMTL_R_028238_CB_TARGET_MASK, &v) == 0 && v == exp_mask,
          "%s: CB_TARGET_MASK=0x%x expected 0x%x", label, v, exp_mask);
    for (uint32_t i = 0u; i < shape.color_target_count; i++) {
        nvmtl_g2_blend_state_t bs;
        memset(&bs, 0, sizeof bs);
        bs.enabled = (int)shape.color[i].blend_enabled;
        bs.src_rgb = shape.color[i].src_rgb;
        bs.dst_rgb = shape.color[i].dst_rgb;
        bs.rgb_op = shape.color[i].rgb_op;
        bs.src_alpha = shape.color[i].src_alpha;
        bs.dst_alpha = shape.color[i].dst_alpha;
        bs.alpha_op = shape.color[i].alpha_op;
        uint32_t cb = 0u, sx = 0u;
        CHECK(nvmtl_g2_encode_blend_state(&bs, &cb, &sx) == NVMTL_G2_OK,
              "%s: blend oracle accepted shape RT%u", label, i);
        CHECK(find_reg(ibd, ndw, 0u, NVMTL_G2_CB_BLEND_CONTROL(i), &v) == 0 && v == cb,
              "%s: CB_BLEND%u_CONTROL=0x%x expected 0x%x", label, i, v, cb);
    }

    /* VS/PS metadata register parity. */
    const uint32_t exp_vs_out = (shape.vs.vs_param_exports > 0u)
        ? NVMTL_S_0286C4_VS_EXPORT_COUNT(shape.vs.vs_param_exports - 1u)
        : (NVMTL_S_0286C4_VS_EXPORT_COUNT(0u) | NVMTL_S_0286C4_NO_PC_EXPORT(1u));
    CHECK(find_reg(ibd, ndw, 0u, NVMTL_R_02870C_SPI_SHADER_POS_FORMAT, &v) == 0 &&
          v == shape.vs.spi_shader_pos_format,
          "%s: SPI_SHADER_POS_FORMAT=0x%x expected 0x%x", label, v, shape.vs.spi_shader_pos_format);
    CHECK(find_reg(ibd, ndw, 0u, NVMTL_R_0286C4_SPI_VS_OUT_CONFIG, &v) == 0 && v == exp_vs_out,
          "%s: SPI_VS_OUT_CONFIG=0x%x expected 0x%x", label, v, exp_vs_out);
    CHECK(find_reg(ibd, ndw, 0u, NVMTL_R_02881C_PA_CL_VS_OUT_CNTL, &v) == 0 &&
          v == shape.vs.pa_cl_vs_out_cntl,
          "%s: PA_CL_VS_OUT_CNTL=0x%x expected 0x%x", label, v, shape.vs.pa_cl_vs_out_cntl);
    CHECK(find_reg(ibd, ndw, 1u, NVMTL_R_00B228_SPI_SHADER_PGM_RSRC1_GS, &v) == 0 &&
          v == shape.vs.rsrc1, "%s: VS RSRC1 parity", label);
    CHECK(find_reg(ibd, ndw, 1u, NVMTL_R_00B22C_SPI_SHADER_PGM_RSRC2_GS, &v) == 0 &&
          v == shape.vs.rsrc2, "%s: VS RSRC2 parity", label);
    CHECK(find_reg(ibd, ndw, 1u, NVMTL_R_00B21C_SPI_SHADER_PGM_RSRC3_GS, &v) == 0 &&
          v == shape.vs.rsrc3, "%s: VS RSRC3 parity", label);
    CHECK(find_reg(ibd, ndw, 1u, NVMTL_R_00B204_SPI_SHADER_PGM_RSRC4_GS, &v) == 0 &&
          v == shape.vs.rsrc4, "%s: VS RSRC4 parity", label);
    CHECK(find_reg(ibd, ndw, 1u, NVMTL_R_00B028_SPI_SHADER_PGM_RSRC1_PS, &v) == 0 &&
          v == shape.ps.rsrc1, "%s: PS RSRC1 parity", label);
    CHECK(find_reg(ibd, ndw, 1u, NVMTL_R_00B02C_SPI_SHADER_PGM_RSRC2_PS, &v) == 0 &&
          v == shape.ps.rsrc2, "%s: PS RSRC2 parity", label);
    CHECK(find_reg(ibd, ndw, 1u, NVMTL_R_00B01C_SPI_SHADER_PGM_RSRC3_PS, &v) == 0 &&
          v == shape.ps.rsrc3, "%s: PS RSRC3 parity", label);
    CHECK(find_reg(ibd, ndw, 1u, NVMTL_R_00B004_SPI_SHADER_PGM_RSRC4_PS, &v) == 0 &&
          v == shape.ps.rsrc4, "%s: PS RSRC4 parity", label);
    CHECK(find_reg(ibd, ndw, 0u, NVMTL_R_0286CC_SPI_PS_INPUT_ENA, &v) == 0 &&
          v == shape.ps.spi_ps_input_ena, "%s: PS INPUT_ENA parity", label);
    CHECK(find_reg(ibd, ndw, 0u, NVMTL_R_0286D0_SPI_PS_INPUT_ADDR, &v) == 0 &&
          v == shape.ps.spi_ps_input_addr, "%s: PS INPUT_ADDR parity", label);
    const uint32_t exp_ps_in = NVMTL_S_0286D8_NUM_INTERP(shape.ps.num_interp) |
                               NVMTL_S_0286D8_PS_W32_EN(1u);
    CHECK(find_reg(ibd, ndw, 0u, NVMTL_R_0286D8_SPI_PS_IN_CONTROL, &v) == 0 && v == exp_ps_in,
          "%s: SPI_PS_IN_CONTROL=0x%x expected 0x%x", label, v, exp_ps_in);
    CHECK(find_reg(ibd, ndw, 0u, NVMTL_R_0286E0_SPI_BARYC_CNTL, &v) == 0 &&
          v == shape.ps.spi_baryc_cntl, "%s: SPI_BARYC_CNTL parity", label);
    CHECK(find_reg(ibd, ndw, 0u, NVMTL_R_028714_SPI_SHADER_COL_FORMAT, &v) == 0 &&
          v == shape.ps.spi_shader_col_format, "%s: SPI_SHADER_COL_FORMAT parity", label);
    CHECK(find_reg(ibd, ndw, 0u, NVMTL_R_02823C_CB_SHADER_MASK, &v) == 0 &&
          v == shape.ps.cb_shader_mask, "%s: CB_SHADER_MASK parity", label);
    CHECK(find_reg(ibd, ndw, 0u, NVMTL_R_02880C_DB_SHADER_CONTROL, &v) == 0 &&
          v == shape.ps.db_shader_control, "%s: DB_SHADER_CONTROL parity", label);
    if (shape.ps.spi_ps_input_cntl_count > 0u) {
        CHECK(find_reg(ibd, ndw, 0u, NVMTL_G2_R_028644_SPI_PS_INPUT_CNTL_0, &v) == 0 &&
              v == shape.ps.spi_ps_input_cntl[0], "%s: SPI_PS_INPUT_CNTL_0 parity", label);
    }

    /* Raster and depth/stencil register parity. */
    CHECK(find_reg(ibd, ndw, 0u, NVMTL_R_028814_PA_SU_SC_MODE_CNTL, &v) == 0 &&
          v == expected_sc_mode(&shape),
          "%s: PA_SU_SC_MODE_CNTL=0x%x expected 0x%x", label, v, expected_sc_mode(&shape));
    const uint32_t exp_clip = NVMTL_G2_S_028810_DX_CLIP_SPACE_DEF(1u) |
                              NVMTL_G2_S_028810_DX_LINEAR_ATTR_CLIP_ENA(1u) |
                              NVMTL_G2_S_028810_ZCLIP_NEAR_DISABLE(shape.depth.depth_clamp_enable ? 1u : 0u) |
                              NVMTL_G2_S_028810_ZCLIP_FAR_DISABLE(shape.depth.depth_clamp_enable ? 1u : 0u);
    CHECK(find_reg(ibd, ndw, 0u, NVMTL_R_028810_PA_CL_CLIP_CNTL, &v) == 0 && v == exp_clip,
          "%s: PA_CL_CLIP_CNTL=0x%x expected 0x%x", label, v, exp_clip);
    CHECK(find_reg(ibd, ndw, 0u, NVMTL_R_028040_DB_Z_INFO, &v) == 0 &&
          v == expected_db_z_info(&shape),
          "%s: DB_Z_INFO=0x%x expected 0x%x", label, v, expected_db_z_info(&shape));
    if (shape.depth.depth_format == NVMTL_G2_SHAPE_DEPTH_FMT_NONE) {
        CHECK(find_reg(ibd, ndw, 0u, NVMTL_R_028800_DB_DEPTH_CONTROL, &v) == 0 && v == 0u,
              "%s: color-only DB_DEPTH_CONTROL=0", label);
    } else {
        const uint32_t sf_cmp = shape.depth.stencil_test_enable ? shape.depth.front.compare_op : 0u;
        const uint32_t sb_cmp = shape.depth.stencil_test_enable ? shape.depth.back.compare_op : 0u;
        const uint32_t exp_dc = NVMTL_G2_S_028800_STENCIL_ENABLE(shape.depth.stencil_test_enable) |
                                NVMTL_G2_S_028800_Z_ENABLE(shape.depth.depth_test_enable) |
                                NVMTL_G2_S_028800_Z_WRITE_ENABLE(shape.depth.depth_write_enable) |
                                NVMTL_G2_S_028800_ZFUNC(shape.depth.depth_compare_op) |
                                NVMTL_G2_S_028800_BACKFACE_ENABLE(shape.depth.backface_stencil_enable) |
                                NVMTL_G2_S_028800_STENCILFUNC(sf_cmp) |
                                NVMTL_G2_S_028800_STENCILFUNC_BF(sb_cmp);
        CHECK(find_reg(ibd, ndw, 0u, NVMTL_R_028800_DB_DEPTH_CONTROL, &v) == 0 && v == exp_dc,
              "%s: DB_DEPTH_CONTROL=0x%x expected 0x%x", label, v, exp_dc);
        if (shape.depth.stencil_test_enable) {
            const uint32_t exp_sc =
                NVMTL_G2_S_02842C_STENCILFAIL(shape.depth.front.fail_op) |
                NVMTL_G2_S_02842C_STENCILZPASS(shape.depth.front.pass_op) |
                NVMTL_G2_S_02842C_STENCILZFAIL(shape.depth.front.depth_fail_op) |
                NVMTL_G2_S_02842C_STENCILFAIL_BF(shape.depth.back.fail_op) |
                NVMTL_G2_S_02842C_STENCILZPASS_BF(shape.depth.back.pass_op) |
                NVMTL_G2_S_02842C_STENCILZFAIL_BF(shape.depth.back.depth_fail_op);
            CHECK(find_reg(ibd, ndw, 0u, NVMTL_R_02842C_DB_STENCIL_CONTROL, &v) == 0 &&
                  v == exp_sc, "%s: DB_STENCIL_CONTROL=0x%x expected 0x%x", label, v, exp_sc);
            const uint32_t exp_rf = NVMTL_G2_S_028430_STENCILTESTVAL(shape.depth.front.reference) |
                                    NVMTL_G2_S_028430_STENCILMASK(shape.depth.front.read_mask) |
                                    NVMTL_G2_S_028430_STENCILWRITEMASK(shape.depth.front.write_mask) |
                                    NVMTL_G2_S_028430_STENCILOPVAL(1u);
            CHECK(find_reg(ibd, ndw, 0u, NVMTL_G2_R_028430_DB_STENCILREFMASK, &v) == 0 &&
                  v == exp_rf, "%s: DB_STENCILREFMASK parity", label);
        }
    }

    free(ib_buf);
}

static void test_emitter_differential(void)
{
    fixture f;
    nvmtl_g2_pipeline_shape s;

    /* Stage 3 indexed triangle, BGRA8, no depth. */
    fixture_default(&f);
    differential_case(&f, "stage3 BGRA8 color-only");

    /* D32F LESS depth with clip clamp and stencil-capable front/back state. */
    fixture_default(&f);
    f.da.present = 1;
    f.da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    f.in.declares_depth_attachment = 1u;
    f.in.depth_clip_mode = NVMTL_G2_MTL_CLIP_CLAMP;
    fixture_refresh(&f);
    f.ds.depth_write_enable = 1u;
    f.ds.depth_compare_function = NVMTL_G2_MTL_CMP_LESS;
    differential_case(&f, "stage3 D32F LESS clamp");

    /* Split D32F_S8 with full front/back stencil. */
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
    f.ds.front_compare = NVMTL_G2_MTL_CMP_EQUAL;
    f.ds.front_fail = NVMTL_G2_MTL_STENCIL_ZERO;
    f.ds.front_depth_fail = NVMTL_G2_MTL_STENCIL_KEEP;
    f.ds.front_pass = NVMTL_G2_MTL_STENCIL_REPLACE;
    f.ds.front_reference = 5u;
    f.ds.back_compare = NVMTL_G2_MTL_CMP_GREATER;
    f.ds.back_fail = NVMTL_G2_MTL_STENCIL_INVERT;
    f.ds.back_depth_fail = NVMTL_G2_MTL_STENCIL_INCR_WRAP;
    f.ds.back_pass = NVMTL_G2_MTL_STENCIL_DECR_WRAP;
    f.ds.back_read_mask = 0x0Fu;
    f.ds.back_write_mask = 0xF0u;
    f.ds.back_reference = 9u;
    differential_case(&f, "stage3 D32F_S8 stencil");

    /* MRT2 blends. */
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
    differential_case(&f, "stage3 MRT2 blends");

    /* MRT4 with line fill and alternate cull/winding. */
    fixture_default(&f);
    f.pd.color_attachment_count = 4u;
    f.pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
    f.pd.color_pixel_format[1] = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    f.pd.color_pixel_format[2] = NVMTL_G2_MTL_PIXEL_FORMAT_R8_UNORM;
    f.pd.color_pixel_format[3] = NVMTL_G2_MTL_PIXEL_FORMAT_RG8_UNORM;
    for (uint32_t i = 0u; i < 4u; i++) f.pd.color_write_mask[i] = 0xFu;
    shader_ps_stage3_mrt4(&f.ps);
    f.in.cull_mode = NVMTL_G2_MTL_CULL_FRONT;
    f.in.front_face_winding = NVMTL_G2_MTL_WINDING_CCW;
    f.in.line_fill = 1;
    differential_case(&f, "stage3 MRT4 line fill");

    /* Sparse vertex descriptor + dense G2 VS binding map. */
    fixture_default(&f);
    f.pd.has_vertex_descriptor = 1;
    f.pd.vertex_attr_count = 2u;
    f.pd.vertex_attrs[0].attribute_index = 0u;
    f.pd.vertex_attrs[0].buffer_index = 2u;
    f.pd.vertex_attrs[0].format = NVMTL_G2_MTL_VFMT_FLOAT4;
    f.pd.vertex_attrs[0].offset = 0u;
    f.pd.vertex_attrs[1].attribute_index = 1u;
    f.pd.vertex_attrs[1].buffer_index = 5u;
    f.pd.vertex_attrs[1].format = NVMTL_G2_MTL_VFMT_UCHAR4_NORMALIZED;
    f.pd.vertex_attrs[1].offset = 4u;
    f.pd.vertex_layout_count = 2u;
    f.pd.vertex_layouts[2].present = 1u;
    f.pd.vertex_layouts[2].stride_bytes = 16u;
    f.pd.vertex_layouts[2].step_function = NVMTL_G2_MTL_VSTEP_PER_VERTEX;
    f.pd.vertex_layouts[2].step_rate = 1u;
    f.pd.vertex_layouts[5].present = 1u;
    f.pd.vertex_layouts[5].stride_bytes = 8u;
    f.pd.vertex_layouts[5].step_function = NVMTL_G2_MTL_VSTEP_PER_VERTEX;
    f.pd.vertex_layouts[5].step_rate = 1u;
    differential_case(&f, "stage3 sparse vertex descriptor");

    /* Textured PS Set-0 metadata. */
    fixture_default(&f);
    f.ps.rsrc1 = 0x002C0001u;
    f.ps.rsrc2 = 0x00000004u;
    f.ps.rsrc3 = 0x007F003Fu;
    f.ps.rsrc4 = 0x00020000u;
    f.ps.user_sgprs = 4u;
    f.ps.n_buffers = 1u;
    f.ps.buffer_binding[0] = 0u;
    f.ps.has_textures = 1u;
    f.ps.n_textures = 1u;
    f.ps.n_samplers = 1u;
    f.ps.desc_table_sgpr_offset = 2u;
    f.ps.tex_slot_count = 2u;
    f.ps.tex_slots[0].kind = NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D;
    f.ps.tex_slots[0].metal_index = 0u;
    f.ps.tex_slots[1].kind = NVMTL_G1_TEX_SLOT_KIND_SAMPLER;
    f.ps.tex_slots[1].metal_index = 0u;
    differential_case(&f, "stage3 textured PS");
    (void)s;
}

/* ---- Public G2 helper oracle parity (all formats / vertex formats / blends) --------------------------------------- */

static void test_helper_oracles(void)
{
    static const uint32_t k_mtl_formats[] = {
        NVMTL_G2_MTL_PIXEL_FORMAT_R8_UNORM,
        NVMTL_G2_MTL_PIXEL_FORMAT_RG8_UNORM,
        NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM,
        NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM_SRGB,
        NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM,
        NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB,
        NVMTL_G2_MTL_PIXEL_FORMAT_RGBA16_FLOAT,
        NVMTL_G2_MTL_PIXEL_FORMAT_RGBA32_FLOAT,
    };
    for (size_t i = 0u; i < sizeof k_mtl_formats / sizeof k_mtl_formats[0]; i++) {
        fixture f;
        nvmtl_g2_committed_shape c;
        nvmtl_g2_pipeline_shape s;
        char err[160];
        fixture_default(&f);
        f.pd.color_pixel_format[0] = k_mtl_formats[i];
        CHECK(nvmtl_g2_runtime_adapter_build_and_commit(&f.in, &c, &s, err, sizeof err) ==
              NVMTL_G2_BACKEND_OK, "oracle color format %zu rejected", i);
        CHECK(nvmtl_g2_color_format_bpp((nvmtl_g2_color_format_t)s.color[0].format) ==
              s.color[0].bpp, "oracle color format %zu bpp parity", i);
    }

    static const uint32_t k_mtl_vfmts[] = {
        NVMTL_G2_MTL_VFMT_UCHAR2, NVMTL_G2_MTL_VFMT_UCHAR3, NVMTL_G2_MTL_VFMT_UCHAR4,
        NVMTL_G2_MTL_VFMT_UCHAR2_NORMALIZED, NVMTL_G2_MTL_VFMT_UCHAR3_NORMALIZED,
        NVMTL_G2_MTL_VFMT_UCHAR4_NORMALIZED, NVMTL_G2_MTL_VFMT_USHORT2,
        NVMTL_G2_MTL_VFMT_USHORT3, NVMTL_G2_MTL_VFMT_USHORT4, NVMTL_G2_MTL_VFMT_SHORT2,
        NVMTL_G2_MTL_VFMT_SHORT3, NVMTL_G2_MTL_VFMT_SHORT4,
        NVMTL_G2_MTL_VFMT_USHORT2_NORMALIZED, NVMTL_G2_MTL_VFMT_USHORT3_NORMALIZED,
        NVMTL_G2_MTL_VFMT_USHORT4_NORMALIZED, NVMTL_G2_MTL_VFMT_SHORT2_NORMALIZED,
        NVMTL_G2_MTL_VFMT_SHORT3_NORMALIZED, NVMTL_G2_MTL_VFMT_SHORT4_NORMALIZED,
        NVMTL_G2_MTL_VFMT_HALF2, NVMTL_G2_MTL_VFMT_HALF3, NVMTL_G2_MTL_VFMT_HALF4,
        NVMTL_G2_MTL_VFMT_FLOAT, NVMTL_G2_MTL_VFMT_FLOAT2, NVMTL_G2_MTL_VFMT_FLOAT3,
        NVMTL_G2_MTL_VFMT_FLOAT4, NVMTL_G2_MTL_VFMT_INT, NVMTL_G2_MTL_VFMT_INT2,
        NVMTL_G2_MTL_VFMT_INT3, NVMTL_G2_MTL_VFMT_INT4, NVMTL_G2_MTL_VFMT_UINT,
        NVMTL_G2_MTL_VFMT_UINT2, NVMTL_G2_MTL_VFMT_UINT3, NVMTL_G2_MTL_VFMT_UINT4,
    };
    for (size_t i = 0u; i < sizeof k_mtl_vfmts / sizeof k_mtl_vfmts[0]; i++) {
        fixture f;
        nvmtl_g2_committed_shape c;
        nvmtl_g2_pipeline_shape s;
        char err[160];
        fixture_default(&f);
        f.pd.has_vertex_descriptor = 1;
        f.pd.vertex_attr_count = 1u;
        f.pd.vertex_attrs[0].attribute_index = 0u;
        f.pd.vertex_attrs[0].buffer_index = 0u;
        f.pd.vertex_attrs[0].format = k_mtl_vfmts[i];
        f.pd.vertex_layout_count = 1u;
        f.pd.vertex_layouts[0].present = 1u;
        f.pd.vertex_layouts[0].stride_bytes = 16u;
        f.pd.vertex_layouts[0].step_function = NVMTL_G2_MTL_VSTEP_PER_VERTEX;
        f.pd.vertex_layouts[0].step_rate = 1u;
        CHECK(nvmtl_g2_runtime_adapter_build_and_commit(&f.in, &c, &s, err, sizeof err) ==
              NVMTL_G2_BACKEND_OK, "oracle vertex format %zu rejected", i);
        nvmtl_g2_vbo_format_desc_t d;
        memset(&d, 0, sizeof d);
        CHECK(nvmtl_g2_vbo_format_info((nvmtl_g2_vbo_format_t)s.vertex_attrs[0].vbo_format, &d) &&
              d.elem_bytes == s.vertex_attrs[0].elem_bytes,
              "oracle vertex format %zu elem_bytes parity", i);
    }

    static const struct { uint32_t op, src, dst; } k_ops[] = {
        { NVMTL_G2_MTL_BLEND_OP_ADD, NVMTL_G2_MTL_BLEND_ONE, NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA },
        { NVMTL_G2_MTL_BLEND_OP_SUBTRACT, NVMTL_G2_MTL_BLEND_SOURCE_ALPHA, NVMTL_G2_MTL_BLEND_ONE },
        { NVMTL_G2_MTL_BLEND_OP_REVERSE_SUBTRACT, NVMTL_G2_MTL_BLEND_DESTINATION_COLOR, NVMTL_G2_MTL_BLEND_ONE },
        { NVMTL_G2_MTL_BLEND_OP_MIN, NVMTL_G2_MTL_BLEND_SOURCE_COLOR, NVMTL_G2_MTL_BLEND_DESTINATION_COLOR },
        { NVMTL_G2_MTL_BLEND_OP_MAX, NVMTL_G2_MTL_BLEND_SOURCE_ALPHA_SATURATE, NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_COLOR },
    };
    for (size_t i = 0u; i < sizeof k_ops / sizeof k_ops[0]; i++) {
        fixture f;
        nvmtl_g2_committed_shape c;
        nvmtl_g2_pipeline_shape s;
        char err[160];
        fixture_default(&f);
        f.pd.color_blending_enabled[0] = 1u;
        f.pd.color_rgb_op[0] = k_ops[i].op;
        f.pd.color_alpha_op[0] = k_ops[i].op;
        f.pd.color_src_rgb[0] = k_ops[i].src;
        f.pd.color_dst_rgb[0] = k_ops[i].dst;
        f.pd.color_src_alpha[0] = k_ops[i].src;
        f.pd.color_dst_alpha[0] = k_ops[i].dst;
        CHECK(nvmtl_g2_runtime_adapter_build_and_commit(&f.in, &c, &s, err, sizeof err) ==
              NVMTL_G2_BACKEND_OK, "oracle blend op %zu rejected", i);
        nvmtl_g2_blend_state_t bs = {
            .enabled = 1,
            .src_rgb = s.color[0].src_rgb, .dst_rgb = s.color[0].dst_rgb, .rgb_op = s.color[0].rgb_op,
            .src_alpha = s.color[0].src_alpha, .dst_alpha = s.color[0].dst_alpha,
            .alpha_op = s.color[0].alpha_op,
        };
        uint32_t cb = 0u, sx = 0u;
        CHECK(nvmtl_g2_encode_blend_state(&bs, &cb, &sx) == NVMTL_G2_OK && cb != 0u &&
              sx != 0u, "oracle blend op %zu encodes", i);
    }

    /* Existing classifier 4x MSAA refusal parity with the adapter shape refusal. */
    {
        fixture f;
        nvmtl_g2_pass_desc_t pass;
        nvmtl_g2_draw_t draw;
        nvmtl_g2_pipeline_shape s;
        memset(&s, 0, sizeof s);
        s.color_target_count = 1u;
        s.sample_count = 4u;
        s.color[0].format = NVMTL_G2_SHAPE_COLOR_FMT_BGRA8_UNORM;
        s.color[0].bpp = 4u;
        s.color[0].write_mask = 0xFu;
        s.color[0].blend_mode = NVMTL_G2_SHAPE_BLEND_OPAQUE;
        s.cull_mode = NVMTL_G2_SHAPE_CULL_NONE;
        s.front_face = NVMTL_G2_SHAPE_FRONT_FACE_CW;
        s.depth.depth_format = NVMTL_G2_SHAPE_DEPTH_FMT_NONE;
        s.depth.depth_compare_op = NVMTL_G2_SHAPE_CMP_ALWAYS;
        s.ps.cb_shader_mask = 0xFu;
        s.ps.spi_shader_pos_format = 0x4u;
        s.vs.spi_shader_pos_format = 0x4u;
        pass_from_shape(&s, &pass, &draw);
        nvmtl_g2_eligibility_t e = nvmtl_g2_classify_pass(&pass);
        CHECK(!e.eligible && (e.reject_mask & NVMTL_G2_REJECT_MSAA_UNSUPPORTED) != 0u,
              "classifier 4x MSAA refusal parity");
        fixture_default(&f);
        f.pd.sample_count = 4u;
        nvmtl_g2_committed_shape c;
        char err[160];
        CHECK(nvmtl_g2_runtime_adapter_build_and_commit(&f.in, &c, &s, err, sizeof err) ==
              NVMTL_G2_BACKEND_ERR_REJECTED && c.callback_calls == 0u &&
              (s.reject_mask & NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED) != 0u,
              "adapter 4x MSAA refusal parity");
    }
}

int main(void)
{
    test_emitter_differential();
    test_helper_oracles();

    if (g_failures != 0) {
        fprintf(stderr, "Item309 stage 3B differential: %d checks, %d failures\n",
                g_checks, g_failures);
        return 1;
    }
    printf("Item309 stage 3B differential: %d checks, 0 failures\n", g_checks);
    return 0;
}
