/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_g2_runtime_adapter.c - Item 309 stage 3B: production adapter from
 * captured G2 runtime descriptor / AIR metadata producer structs onto the
 * backend-neutral pipeline-shape and backend-ops contracts.
 *
 * Pure C11. No Vulkan, SPIR-V, LLVM, translator, RADV, IOKit, Metal framework,
 * dlopen/dlsym, subprocess or environment calls; only libc memory/string helpers.
 */
#include "nvmtl_g2_runtime_adapter.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint32_t bit;
    uint32_t reason;
    char msg[160];
} adapter_norm_err;

static int adapter_norm_fail(adapter_norm_err *e, uint32_t bit, uint32_t reason,
                             const char *fmt, ...)
{
    if (e) {
        e->bit = bit;
        e->reason = reason;
        va_list ap;
        va_start(ap, fmt);
        (void)vsnprintf(e->msg, sizeof e->msg, fmt, ap);
        va_end(ap);
        e->msg[sizeof e->msg - 1u] = '\0';
    }
    return -1;
}

static void adapter_set_err(char *err, size_t err_len, const char *msg)
{
    if (!err || err_len == 0u) return;
    if (!msg) msg = "";
    size_t n = strlen(msg);
    if (n >= err_len) n = err_len - 1u;
    memcpy(err, msg, n);
    err[n] = '\0';
}

static void adapter_copy_diag(char *dst, size_t dst_len, const char *src)
{
    if (!dst || dst_len == 0u) return;
    if (!src) src = "";
    size_t n = strlen(src);
    if (n >= dst_len) n = dst_len - 1u;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void adapter_reject_shape(nvmtl_g2_pipeline_shape *shape, uint32_t bit,
                                 uint32_t reason, const char *msg)
{
    if (!shape) return;
    memset(shape, 0, sizeof *shape);
    shape->abi_version = NVMTL_G2_PIPELINE_SHAPE_ABI_VERSION;
    shape->struct_size = (uint32_t)sizeof *shape;
    shape->eligible = 0u;
    shape->reject_mask = bit ? bit : NVMTL_G2_SHAPE_REJECT_MALFORMED;
    shape->reason = reason;
    for (uint32_t m = 0u; m < NVMTL_G2_SHAPE_MAX_VERTEX_LAYOUTS; m++)
        shape->metal_slot[m] = NVMTL_G2_SHAPE_INVALID_SLOT;
    adapter_copy_diag(shape->error, sizeof shape->error, msg);
}

const char *nvmtl_g2_adapter_status_name(int status)
{
    switch (status) {
    case NVMTL_G2_ADAPTER_OK:                   return "ok";
    case NVMTL_G2_ADAPTER_ERR_ARG:              return "null argument";
    case NVMTL_G2_ADAPTER_ERR_MISSING_METADATA: return "missing producer metadata";
    case NVMTL_G2_ADAPTER_ERR_MALFORMED:        return "malformed producer metadata";
    default:                                    return "unknown";
    }
}

void nvmtl_g2_committed_shape_init(nvmtl_g2_committed_shape *committed)
{
    if (!committed) return;
    memset(committed, 0, sizeof *committed);
    committed->abi_version = NVMTL_G2_ADAPTER_ABI_VERSION;
}

/* Defense-in-depth validation of the fresh stack-local shape handed to the
 * in-tree store adapter. Mirrors the backend_ops local-shape sanity rules and
 * refuses anything not produced by the checked builder. */
static int adapter_shape_committable(const nvmtl_g2_pipeline_shape *shape)
{
    if (!shape) return 0;
    if (shape->abi_version != NVMTL_G2_PIPELINE_SHAPE_ABI_VERSION ||
        shape->struct_size != (uint32_t)sizeof *shape)
        return 0;
    if (!shape->eligible || shape->reject_mask != NVMTL_G2_SHAPE_REJECT_NONE ||
        shape->reason != NVMTL_G2_SHAPE_REASON_OK)
        return 0;
    if (shape->sample_count != 1u ||
        shape->color_target_count == 0u ||
        shape->color_target_count > NVMTL_G2_SHAPE_MAX_COLOR_TARGETS ||
        shape->active_mrt_mask != ((1u << shape->color_target_count) - 1u))
        return 0;
    return 1;
}

int nvmtl_g2_commit_shape_copy(void *ctx, const nvmtl_g2_pipeline_shape *shape)
{
    nvmtl_g2_committed_shape *dst = (nvmtl_g2_committed_shape *)ctx;
    if (!dst) return -1;
    dst->callback_calls++;
    dst->valid = 0u; /* invalidate stale snapshot before considering the fresh shape */
    if (dst->abi_version != NVMTL_G2_ADAPTER_ABI_VERSION) return -1;
    if (!adapter_shape_committable(shape)) return -1;
    /* Value copy only: the callback pointer does not outlive the call. */
    dst->shape = *shape;
    dst->commit_count++;
    dst->valid = 1u;
    return 0;
}

void nvmtl_g2_backend_ops_init_store(nvmtl_g2_backend_ops *ops,
                                     nvmtl_g2_committed_shape *dst,
                                     const char *name)
{
    if (dst) nvmtl_g2_committed_shape_init(dst);
    if (!ops) return;
    memset(ops, 0, sizeof *ops);
    ops->abi_version = NVMTL_G2_BACKEND_OPS_ABI_VERSION;
    ops->struct_size = (uint32_t)sizeof *ops;
    ops->name = name;
    ops->ctx = dst;
    ops->commit_pipeline_shape = nvmtl_g2_commit_shape_copy;
}

/* Convert one stage's compiled Graphics ABI v2 metadata. Every field is copied
 * from the real producer; missing stage or binding metadata fails closed. */
static int adapter_map_air_stage(const nvmtl_g1_runtime_compiled_shader *sh,
                                 uint32_t want_stage, const char *label,
                                 nvmtl_g2_air_stage_meta *dst, adapter_norm_err *e)
{
    if (!sh)
        return adapter_norm_fail(e, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                                 NVMTL_G2_SHAPE_REASON_SHADER_META,
                                 "missing compiled %s AIR metadata", label);
    if (sh->stage != want_stage)
        return adapter_norm_fail(e, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                                 NVMTL_G2_SHAPE_REASON_SHADER_META,
                                 "%s compiled AIR metadata stage=%u does not match expected %u",
                                 label, sh->stage, want_stage);
    /* The real producer sets has_binding_map only after a successful
     * !air.vertex/!air.fragment binding parse (nvmtl_native_render_g2_runtime.c
     * g2_rt_compile_graphics_fc_direct / nvmtl_native_render_g1_runtime.c direct
     * compile). Without it the dense identity fallback would invent bindings. */
    if (!sh->has_binding_map) {
        if (sh->n_buffers != 0u || sh->buffer_unused_mask != 0u)
            return adapter_norm_fail(e, NVMTL_G2_SHAPE_REJECT_BUFFER_BINDING,
                                     NVMTL_G2_SHAPE_REASON_BUFFER_BINDING,
                                     "%s compiled AIR metadata lacks the parsed buffer binding map (has_binding_map=0)",
                                     label);
        if (sh->has_textures || sh->n_textures != 0u || sh->n_samplers != 0u ||
            sh->tex_slot_count != 0u)
            return adapter_norm_fail(e, NVMTL_G2_SHAPE_REJECT_TEXTURE_DESC,
                                     NVMTL_G2_SHAPE_REASON_TEXTURE_DESC,
                                     "%s compiled AIR metadata lacks the parsed texture/sampler binding map (has_binding_map=0)",
                                     label);
        return adapter_norm_fail(e, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                                 NVMTL_G2_SHAPE_REASON_SHADER_META,
                                 "%s compiled AIR metadata lacks the parsed binding map (has_binding_map=0)",
                                 label);
    }
    if ((uint64_t)sh->n_textures + (uint64_t)sh->n_samplers !=
        (uint64_t)sh->tex_slot_count)
        return adapter_norm_fail(e, NVMTL_G2_SHAPE_REJECT_TEXTURE_DESC,
                                 NVMTL_G2_SHAPE_REASON_TEXTURE_DESC,
                                 "%s AIR texture/sampler slot map inconsistent (slots=%u tex=%u samp=%u)",
                                 label, sh->tex_slot_count, sh->n_textures, sh->n_samplers);

    memset(dst, 0, sizeof *dst);
    dst->stage = sh->stage;
    dst->wave_size = sh->wave_size;
    dst->rsrc1 = sh->rsrc1;
    dst->rsrc2 = sh->rsrc2;
    dst->rsrc3 = sh->rsrc3;
    dst->rsrc4 = sh->rsrc4;
    dst->scratch_bytes_per_wave = sh->scratch_bytes_per_wave;
    dst->user_sgprs = sh->user_sgprs;
    dst->desc_table_sgpr_offset = sh->desc_table_sgpr_offset;
    dst->attr_ring_sgpr_offset = sh->attr_ring_sgpr_offset;
    dst->num_inputs = sh->num_inputs;
    dst->num_outputs = sh->num_outputs;
    dst->has_discard = sh->has_discard;
    dst->has_textures = sh->has_textures;
    dst->n_textures = sh->n_textures;
    dst->n_samplers = sh->n_samplers;
    dst->spi_vs_out_config = sh->spi_vs_out_config;
    dst->spi_shader_pos_format = sh->spi_shader_pos_format;
    dst->pa_cl_vs_out_cntl = sh->pa_cl_vs_out_cntl;
    dst->vs_param_exports = sh->vs_param_exports;
    dst->vs_has_attr_ring = sh->vs_has_attr_ring;
    dst->spi_ps_input_ena = sh->spi_ps_input_ena;
    dst->spi_ps_input_addr = sh->spi_ps_input_addr;
    dst->spi_ps_in_control = sh->spi_ps_in_control;
    dst->spi_shader_col_format = sh->spi_shader_col_format;
    dst->cb_shader_mask = sh->cb_shader_mask;
    dst->spi_baryc_cntl = sh->spi_baryc_cntl;
    dst->db_shader_control = sh->db_shader_control;
    dst->spi_ps_input_cntl_count = sh->spi_ps_input_cntl_count;
    for (uint32_t i = 0u; i < NVMTL_G2_SHAPE_MAX_PS_INPUT_CNTL; i++)
        dst->spi_ps_input_cntl[i] = sh->spi_ps_input_cntl[i];
    dst->has_base_instance_slot = sh->has_base_instance_slot;
    dst->arg_abi = sh->arg_abi;
    dst->n_buffers = sh->n_buffers;
    dst->n_scalars = sh->n_scalars;
    dst->has_buffer_bindings = 1u;
    dst->buffer_unused_mask = sh->buffer_unused_mask;
    for (uint32_t b = 0u; b < NVMTL_G2_SHAPE_MAX_BUFFERS; b++)
        dst->buffer_binding[b] = sh->buffer_binding[b];
    return 0;
}

static int adapter_normalize_impl(const nvmtl_g2_runtime_adapter_input *in,
                                  nvmtl_g2_normalized_pipeline *out,
                                  adapter_norm_err *e)
{
    if (e) {
        e->bit = NVMTL_G2_SHAPE_REJECT_MALFORMED;
        e->reason = NVMTL_G2_SHAPE_REASON_MALFORMED;
        e->msg[0] = '\0';
    }
    if (!in || !out)
        return adapter_norm_fail(e, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                                 NVMTL_G2_SHAPE_REASON_MALFORMED,
                                 "null adapter input/output");
    memset(out, 0, sizeof *out);

    const nvmtl_g2_runtime_pipeline *pd = in->pipeline;
    if (!pd)
        return adapter_norm_fail(e, NVMTL_G2_SHAPE_REJECT_NULL_PASS,
                                 NVMTL_G2_SHAPE_REASON_NULL_ARG,
                                 "missing captured Metal pipeline descriptor");
    if (!in->depth_stencil)
        return adapter_norm_fail(e, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                                 NVMTL_G2_SHAPE_REASON_MALFORMED,
                                 "missing captured depth/stencil state metadata");
    if (!in->vs || !in->ps)
        return adapter_norm_fail(e, NVMTL_G2_SHAPE_REJECT_SHADER_META,
                                 NVMTL_G2_SHAPE_REASON_SHADER_META,
                                 "missing compiled VS/PS AIR metadata");

    nvmtl_g2_metal_pipeline_desc *m = &out->metal;

    /* Captured MTLRenderPipelineDescriptor projection. */
    m->color_attachment_count = pd->color_attachment_count;
    for (uint32_t i = 0u; i < NVMTL_G2_SHAPE_MAX_COLOR_TARGETS; i++) {
        m->color_pixel_format[i] = pd->color_pixel_format[i];
        m->color_write_mask[i] = pd->color_write_mask[i];
        m->color_blending_enabled[i] = pd->color_blending_enabled[i];
        m->color_rgb_op[i] = pd->color_rgb_op[i];
        m->color_alpha_op[i] = pd->color_alpha_op[i];
        m->color_src_rgb[i] = pd->color_src_rgb[i];
        m->color_dst_rgb[i] = pd->color_dst_rgb[i];
        m->color_src_alpha[i] = pd->color_src_alpha[i];
        m->color_dst_alpha[i] = pd->color_dst_alpha[i];
    }
    m->sample_count = pd->sample_count;
    m->has_tessellation = (uint32_t)pd->has_tessellation;
    m->has_fbfetch = (uint32_t)pd->has_fbfetch;
    m->has_storage_write = (uint32_t)pd->has_storage_write;
    /* Depth bias is captured per draw on the capture record, not on the
     * pipeline struct (nvmtl_g2_runtime_capture_set_depth_bias). */
    m->has_depth_bias = (uint32_t)in->depth_bias;

    m->has_vertex_descriptor = (uint32_t)pd->has_vertex_descriptor;
    m->vertex_attr_count = pd->vertex_attr_count;
    m->vertex_layout_count = pd->vertex_layout_count;
    for (uint32_t a = 0u; a < NVMTL_G2_SHAPE_MAX_VERTEX_ATTRS; a++) {
        m->vertex_attrs[a].attribute_index = pd->vertex_attrs[a].attribute_index;
        m->vertex_attrs[a].buffer_index = pd->vertex_attrs[a].buffer_index;
        m->vertex_attrs[a].format = pd->vertex_attrs[a].format;
        m->vertex_attrs[a].offset_bytes = pd->vertex_attrs[a].offset;
    }
    for (uint32_t l = 0u; l < NVMTL_G2_SHAPE_MAX_VERTEX_LAYOUTS; l++) {
        m->vertex_layouts[l].present = pd->vertex_layouts[l].present;
        m->vertex_layouts[l].stride_bytes = pd->vertex_layouts[l].stride_bytes;
        m->vertex_layouts[l].stride_dynamic = pd->vertex_layouts[l].stride_dynamic;
        m->vertex_layouts[l].step_function = pd->vertex_layouts[l].step_function;
        m->vertex_layouts[l].step_rate = pd->vertex_layouts[l].step_rate;
    }

    /* Render-pass depth/stencil attachment producer. */
    if (in->declares_depth_attachment > 1u || in->declares_stencil_attachment > 1u)
        return adapter_norm_fail(e, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                                 NVMTL_G2_SHAPE_REASON_MALFORMED,
                                 "depth/stencil attachment declaration flags must be 0 or 1");
    const nvmtl_g2_runtime_depth_attachment *da = in->depth_attachment;
    const int depth_present = (da && da->present) ? 1 : 0;
    if (!depth_present) {
        if (in->declares_depth_attachment || in->declares_stencil_attachment)
            return adapter_norm_fail(e, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                                     NVMTL_G2_SHAPE_REASON_MALFORMED,
                                     "pass declares a depth/stencil attachment but no captured depth attachment metadata is present");
        if (da && (da->format != 0u || da->stencil_format != 0u ||
                   da->stencil_separate != 0))
            return adapter_norm_fail(e, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                                     NVMTL_G2_SHAPE_REASON_MALFORMED,
                                     "depth attachment metadata is non-zero while present=0");
        m->depth_pixel_format = 0u;
        m->stencil_pixel_format = 0u;
        m->stencil_separate = 0u;
    } else {
        if (da->format == 0u)
            return adapter_norm_fail(e, NVMTL_G2_SHAPE_REJECT_DEPTH_FORMAT,
                                     NVMTL_G2_SHAPE_REASON_DEPTH_FORMAT,
                                     "captured depth attachment is missing its pixel format");
        if (da->stencil_separate < 0 || da->stencil_separate > 1)
            return adapter_norm_fail(e, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                                     NVMTL_G2_SHAPE_REASON_MALFORMED,
                                     "captured stencil_separate must be 0 or 1");
        if (in->declares_stencil_attachment && da->stencil_format == 0u &&
            da->stencil_separate == 0)
            return adapter_norm_fail(e, NVMTL_G2_SHAPE_REJECT_DEPTH_FORMAT,
                                     NVMTL_G2_SHAPE_REASON_DEPTH_FORMAT,
                                     "pass declares a stencil attachment but captured stencil format/plane metadata is missing");
        m->depth_pixel_format = da->format;
        m->stencil_pixel_format = da->stencil_format;
        m->stencil_separate = da->stencil_separate ? 1u : 0u;
    }

    /* Captured per-draw fixed-function state. depth_clip_mode comes from the
     * capture fixed snapshot (the same source the runtime encoder uses), not
     * from the potentially stale depth_stencil.depth_clip_clamp mirror. */
    m->depth_clip_mode = in->depth_clip_mode;
    m->cull_mode = in->cull_mode;
    m->front_face_winding = in->front_face_winding;
    m->line_fill = (uint32_t)in->line_fill;

    const nvmtl_g2_runtime_depth_stencil *ds = in->depth_stencil;
    m->depth_stencil.depth_write_enable = ds->depth_write_enable;
    m->depth_stencil.depth_compare_function = ds->depth_compare_function;
    m->depth_stencil.stencil_active = ds->stencil_active;
    m->depth_stencil.backface_stencil_enable = ds->backface_stencil_enable;
    m->depth_stencil.front_compare = ds->front_compare;
    m->depth_stencil.front_fail = ds->front_fail;
    m->depth_stencil.front_depth_fail = ds->front_depth_fail;
    m->depth_stencil.front_pass = ds->front_pass;
    m->depth_stencil.front_read_mask = ds->front_read_mask;
    m->depth_stencil.front_write_mask = ds->front_write_mask;
    m->depth_stencil.front_reference = ds->front_reference;
    m->depth_stencil.back_compare = ds->back_compare;
    m->depth_stencil.back_fail = ds->back_fail;
    m->depth_stencil.back_depth_fail = ds->back_depth_fail;
    m->depth_stencil.back_pass = ds->back_pass;
    m->depth_stencil.back_read_mask = ds->back_read_mask;
    m->depth_stencil.back_write_mask = ds->back_write_mask;
    m->depth_stencil.back_reference = ds->back_reference;

    /* Compiled Graphics ABI v2 AIR metadata producers. */
    if (adapter_map_air_stage(in->vs, NVMTL_G2_SHAPE_STAGE_VERTEX, "VS",
                              &out->air.vs, e) != 0)
        return -1;
    if (adapter_map_air_stage(in->ps, NVMTL_G2_SHAPE_STAGE_FRAGMENT, "PS",
                              &out->air.ps, e) != 0)
        return -2;
    return 0;
}

int nvmtl_g2_runtime_adapter_normalize(const nvmtl_g2_runtime_adapter_input *in,
                                       nvmtl_g2_normalized_pipeline *out,
                                       char *err, size_t err_len)
{
    if (err && err_len > 0u) err[0] = '\0';
    adapter_norm_err ne;
    const int rc = adapter_normalize_impl(in, out, &ne);
    if (rc != 0) {
        if (out) memset(out, 0, sizeof *out);
        adapter_set_err(err, err_len, ne.msg[0] ? ne.msg : "adapter normalization rejected");
        if (!in || !out) return NVMTL_G2_ADAPTER_ERR_ARG;
        if (ne.reason == NVMTL_G2_SHAPE_REASON_MALFORMED)
            return NVMTL_G2_ADAPTER_ERR_MALFORMED;
        return NVMTL_G2_ADAPTER_ERR_MISSING_METADATA;
    }
    return NVMTL_G2_ADAPTER_OK;
}

int nvmtl_g2_runtime_adapter_build_and_commit(const nvmtl_g2_runtime_adapter_input *in,
                                              nvmtl_g2_committed_shape *committed,
                                              nvmtl_g2_pipeline_shape *out_shape,
                                              char *err, size_t err_len)
{
    if (err && err_len > 0u) err[0] = '\0';
    if (committed) nvmtl_g2_committed_shape_init(committed);
    if (!in || !committed || !out_shape) {
        const char *msg = "null adapter input, committed shape or diagnostic output";
        if (out_shape)
            adapter_reject_shape(out_shape, NVMTL_G2_SHAPE_REJECT_MALFORMED,
                                 NVMTL_G2_SHAPE_REASON_MALFORMED, msg);
        if (committed && out_shape) committed->shape = *out_shape;
        adapter_set_err(err, err_len, msg);
        return NVMTL_G2_BACKEND_ERR_ARG;
    }

    nvmtl_g2_normalized_pipeline norm;
    memset(&norm, 0, sizeof norm);
    adapter_norm_err ne;
    if (adapter_normalize_impl(in, &norm, &ne) != 0) {
        const char *msg = ne.msg[0] ? ne.msg : "adapter normalization rejected";
        adapter_reject_shape(out_shape, ne.bit, ne.reason, msg);
        committed->shape = *out_shape; /* rejected diagnostic, valid == 0 */
        adapter_set_err(err, err_len, msg);
        return NVMTL_G2_BACKEND_ERR_REJECTED;
    }

    nvmtl_g2_backend_ops ops;
    nvmtl_g2_backend_ops_init_store(&ops, committed, "in-tree-g2-shape-store");
    const int rc = nvmtl_g2_backend_build_and_commit(&ops, &norm.metal, &norm.air,
                                                     out_shape, err, err_len);
    if (rc != NVMTL_G2_BACKEND_OK) {
        committed->valid = 0u;
        committed->shape = *out_shape;
    }
    return rc;
}
