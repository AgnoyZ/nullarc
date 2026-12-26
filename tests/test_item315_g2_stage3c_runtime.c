/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: MIT
 *
 * test_item315_g2_stage3c_runtime.c - Item 315 stage 3C CPU-only production call-chain tests.
 *
 * Exercises the real capture -> mock Graphics ABI v2 compiler hook -> nvmtl_g2_runtime_encode_and_submit() /
 * nvmtl_g2_runtime_encode_pass_ib() path with the production pipeline-shape adapter and contextual
 * shape->legacy FB mapper wired in. Zero GPU, Metal, IOKit, Vulkan or live-state calls.
 *
 * For accepted scenes the freshly committed shape is built independently from the same producer structs
 * with nvmtl_g2_runtime_adapter_build_and_commit(), a reference G2 pass/draw descriptor is constructed from
 * that committed shape, and nvmtl_g2_emit_pass() packet output is compared byte-for-byte with the runtime IB.
 * Rejection scenes assert exact legacy fallback masks, zero submissions/callbacks and cleaned resources.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_air_nir_abi.h"
#include "nvmtl_g2_runtime_adapter.h"
#include "nvmtl_g2_shape_fb_map.h"
#include "nvmtl_native_render_g2_runtime.h"
#include "nvmtl_pm4_compute.h"
#include "nvmtl_pm4_gfx11_render_ext.h"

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

#define T_PROG            "nvmtl_g2_test"
#define T_VS_ISA_VA       0x000100010000ull
#define T_ATTR_RING_VA    0xFFFF800000100000ull
#define T_ATTR_RING_BYTES NVMTL_G2_ATTR_RING_DEFAULT_BYTES
#define T_RT0_VA          0xFFFF800000200000ull
#define T_RT1_VA          0xFFFF800000240000ull
#define T_VBO_VA          0xFFFF800000300000ull
#define T_VBO_VA_A        0x000100300000ull
#define T_FBO_VA          0xFFFF800000310000ull
#define T_FBO_VA_A        0x000100310000ull
#define T_IBO_VA          0xFFFF800000320000ull
#define T_IBO_VA_A        0x000100320000ull
#define T_D32F_VA         0xFFFF800000800000ull
#define T_S8_VA           0xFFFF800000900000ull
#define T_SCRATCH_VA      0x000100800000ull
#define T_SET0_VA         0xFFFF800000500000ull

#define T_NATIVE_VB       ((void *)(uintptr_t)0x11111111u)
#define T_NATIVE_FB       ((void *)(uintptr_t)0x22222222u)
#define T_NATIVE_IB       ((void *)(uintptr_t)0x33333333u)
#define T_NATIVE_RT       ((void *)(uintptr_t)0x44444444u)
#define T_NATIVE_DEPTH    ((void *)(uintptr_t)0x55555555u)

#define RT_W 256u
#define RT_H 256u
#define RT_PITCH 1024u
#define MAX_DRAWS 4u

/* ---- Mock compiled-shader metadata (Graphics ABI v2 producer shape) ------------------------------------------- */

static void make_vs_meta(nvmtl_g1_runtime_compiled_shader *s, int bad_binding_map)
{
    memset(s, 0, sizeof *s);
    s->stage = NULLARC_AIR_NIR_STAGE_VERTEX;
    s->wave_size = 32u;
    s->rsrc1 = 0x082C0003u;
    s->rsrc2 = 0x0000000Du;
    s->rsrc3 = 0x003FFFFFu;
    s->rsrc4 = 0x03800001u;
    s->scratch_bytes_per_wave = 3072u;
    s->user_sgprs = 6u; /* 2-dw BDA + 4-dw attr ring */
    s->attr_ring_sgpr_offset = 2u;
    s->num_outputs = 1u;
    s->spi_shader_pos_format = 4u;
    s->vs_param_exports = 1u;
    s->vs_has_attr_ring = 1u;
    s->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    s->n_buffers = 1u;
    s->buffer_binding[0] = 0u;
    s->has_binding_map = bad_binding_map ? 0u : 1u;
}

static void make_ps_meta(nvmtl_g1_runtime_compiled_shader *s, int textures, int bad_binding_map)
{
    memset(s, 0, sizeof *s);
    s->stage = NULLARC_AIR_NIR_STAGE_FRAGMENT;
    s->wave_size = 32u;
    s->rsrc1 = textures ? 0x022CC001u : 0x002CC001u;
    s->rsrc2 = textures ? 0x00000009u : 0x00000004u;
    s->rsrc3 = 0x007F003Fu;
    s->rsrc4 = textures ? 0x00040000u : 0x00030000u;
    s->scratch_bytes_per_wave = textures ? 1024u : 0u;
    s->user_sgprs = textures ? 4u : 2u;
    s->spi_ps_input_ena = 0x00000002u;
    s->spi_ps_input_addr = 0x00000002u;
    s->spi_ps_in_control = textures ? 0x00008001u : 0x00008000u;
    s->num_inputs = textures ? 1u : 0u;
    s->num_outputs = 1u;
    s->spi_shader_col_format = 0x00000004u;
    s->cb_shader_mask = 0x0000000Fu;
    s->spi_baryc_cntl = 0x00020000u;
    s->db_shader_control = 0x00000010u;
    s->spi_ps_input_cntl_count = textures ? 1u : 0u;
    s->spi_ps_input_cntl[0] = 0u;
    s->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    s->n_buffers = 1u;
    s->buffer_binding[0] = 0u;
    s->has_binding_map = bad_binding_map ? 0u : 1u;
    if (textures) {
        s->has_textures = 1u;
        s->n_textures = 1u;
        s->n_samplers = 1u;
        s->tex_slot_count = 2u;
        s->tex_slots[0].kind = NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D;
        s->tex_slots[0].metal_index = 0u;
        s->tex_slots[1].kind = NVMTL_G1_TEX_SLOT_KIND_SAMPLER;
        s->tex_slots[1].metal_index = 0u;
        s->desc_table_sgpr_offset = 2u;
    } else {
        s->desc_table_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    }
}

/* ---- Scene specification --------------------------------------------------------------------------------------- */

typedef struct {
    nvmtl_g2_runtime_pipeline pd;
    int ps_textures;
    int bad_vs_map;
    int bad_ps_map;
} pipe_spec;

typedef struct {
    nvmtl_g2_runtime_depth_stencil ds;
    uint32_t cull_mode;
    uint32_t winding;
    uint32_t line_fill;
    uint32_t depth_clip_mode;
    uint32_t pipe_idx;
    nvmtl_g2_runtime_draw_desc dd;
} draw_spec;

typedef struct {
    uint32_t color_count;
    uint32_t color_format;
    uint32_t sample_count;
    uint32_t color_resolve_mask;
    uint32_t color_store_action;
    int has_depth;
    int has_stencil;
    int stencil_separate;
    uint32_t depth_mtl_format;
    uint32_t stencil_mtl_format;
    int has_vdesc;
    uint32_t vbo_stride;
    int has_frag_tex;
    nvmtl_g1_surface_desc frag_tex;
    nvmtl_g1_sampler_desc frag_samp;
    uint32_t pipe_count;
    pipe_spec pipes[2];
    uint32_t draw_count;
    draw_spec draws[MAX_DRAWS];
} scene_spec;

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

static void pipe_default(pipe_spec *p, uint32_t color_format, uint32_t sample_count, int has_vdesc)
{
    memset(p, 0, sizeof *p);
    nvmtl_g2_runtime_pipeline *pd = &p->pd;
    pd->color_attachment_count = 1u;
    pd->color_pixel_format[0] = color_format;
    pd->color_write_mask[0] = 0xFu;
    pd->sample_count = sample_count;
    if (has_vdesc) {
        pd->has_vertex_descriptor = 1;
        pd->vertex_attr_count = 2u;
        pd->vertex_attrs[0].attribute_index = 0u;
        pd->vertex_attrs[0].buffer_index = 0u;
        pd->vertex_attrs[0].format = NVMTL_G2_MTL_VFMT_FLOAT3;
        pd->vertex_attrs[0].offset = 0u;
        pd->vertex_attrs[1].attribute_index = 1u;
        pd->vertex_attrs[1].buffer_index = 0u;
        pd->vertex_attrs[1].format = NVMTL_G2_MTL_VFMT_FLOAT2;
        pd->vertex_attrs[1].offset = 12u;
        pd->vertex_layouts[0].present = 1u;
        pd->vertex_layouts[0].stride_bytes = 32u;
        pd->vertex_layouts[0].stride_dynamic = 0u;
        pd->vertex_layouts[0].step_function = NVMTL_G2_MTL_VSTEP_PER_VERTEX;
        pd->vertex_layouts[0].step_rate = 1u;
        pd->vertex_layout_count = 1u;
    }
}

static void draw_default(draw_spec *d, uint32_t pipe_idx, uint32_t prim)
{
    memset(d, 0, sizeof *d);
    ds_defaults(&d->ds);
    d->cull_mode = NVMTL_G2_MTL_CULL_NONE;
    d->winding = NVMTL_G2_MTL_WINDING_CW;
    d->depth_clip_mode = NVMTL_G2_MTL_CLIP_CLIP;
    d->pipe_idx = pipe_idx;
    d->dd.mtl_prim_type = prim;
    d->dd.instance_count = 1u;
    d->dd.vertex_count = 3u;
}

/* Reference compiled-shader metadata matching the mock compiler for one pipeline. */
static void pipe_shaders(const pipe_spec *p, nvmtl_g1_runtime_compiled_shader *vs,
                         nvmtl_g1_runtime_compiled_shader *ps)
{
    make_vs_meta(vs, p->bad_vs_map);
    make_ps_meta(ps, p->ps_textures, p->bad_ps_map);
}

/* Independent fresh shape commit from the same real producer structs (reference). */
static void expected_shapes(const scene_spec *sp, nvmtl_g2_committed_shape committed[MAX_DRAWS],
                            nvmtl_g2_pipeline_shape shapes[MAX_DRAWS])
{
    nvmtl_g2_runtime_depth_attachment da;
    memset(&da, 0, sizeof da);
    if (sp->has_depth) {
        da.present = 1;
        da.format = sp->depth_mtl_format;
        da.stencil_format = sp->stencil_mtl_format;
        da.stencil_separate = sp->stencil_separate ? 1 : 0;
        da.width = RT_W;
        da.height = RT_H;
        da.sample_count = sp->sample_count;
        da.z_gpu_va = T_D32F_VA;
        da.stencil_gpu_va = sp->stencil_separate ? T_S8_VA : 0ull;
    }
    for (uint32_t i = 0u; i < sp->draw_count; i++) {
        const pipe_spec *p = &sp->pipes[sp->draws[i].pipe_idx];
        nvmtl_g1_runtime_compiled_shader vs, ps;
        pipe_shaders(p, &vs, &ps);
        nvmtl_g2_runtime_adapter_input in;
        memset(&in, 0, sizeof in);
        in.pipeline = &p->pd;
        in.depth_stencil = &sp->draws[i].ds;
        in.depth_clip_mode = sp->draws[i].depth_clip_mode;
        in.cull_mode = sp->draws[i].cull_mode;
        in.front_face_winding = sp->draws[i].winding;
        in.line_fill = sp->draws[i].line_fill ? 1 : 0;
        in.depth_bias = 0;
        in.declares_depth_attachment = sp->has_depth ? 1u : 0u;
        in.declares_stencil_attachment = sp->has_stencil ? 1u : 0u;
        in.depth_attachment = sp->has_depth ? &da : NULL;
        in.vs = &vs;
        in.ps = &ps;
        char aerr[256];
        const int rc = nvmtl_g2_runtime_adapter_build_and_commit(&in, &committed[i], &shapes[i],
                                                                 aerr, sizeof aerr);
        CHECK(rc == NVMTL_G2_BACKEND_OK && committed[i].valid && shapes[i].eligible,
              "reference adapter build_and_commit accepted draw %u (%s)", i, aerr);
    }
}

/* ---- Mock compiler hook + mock submit IO ----------------------------------------------------------------------- */

typedef struct {
    const scene_spec *sp;
    int vs_calls;
    int ps_calls;
} mock_compile_ctx;

static int mock_make_isa(uint8_t **out_isa, uint32_t *out_bytes, uint32_t stage)
{
    const uint32_t n_dw = (stage == NULLARC_AIR_NIR_STAGE_VERTEX) ? 3u : 2u;
    uint8_t *isa = (uint8_t *)calloc(n_dw, 4u);
    if (!isa) return -1;
    uint32_t *dw = (uint32_t *)(void *)isa;
    if (stage == NULLARC_AIR_NIR_STAGE_VERTEX) {
        dw[0] = NVMTL_G1_NGG_VS_SGPR_PREFIX_DW0;
        dw[1] = 0xD3D10000u;
        dw[2] = NVMTL_GFX11_S_ENDPGM;
    } else {
        dw[0] = 0xD3D10000u;
        dw[1] = NVMTL_GFX11_S_ENDPGM;
    }
    *out_isa = isa;
    *out_bytes = n_dw * 4u;
    return 0;
}

static int mock_compile(const char *air, uint32_t stage, int allow_textures,
                        nvmtl_g1_runtime_compiled_shader *out, void *vctx)
{
    (void)allow_textures;
    mock_compile_ctx *c = (mock_compile_ctx *)vctx;
    if (!c || !out) return -1;
    int ps_textures = 0;
    int bad_vs = 0, bad_ps = 0;
    if (air) {
        ps_textures = (strstr(air, "tex") != NULL);
        bad_vs = (strstr(air, "bad_vs") != NULL);
        bad_ps = (strstr(air, "bad_ps") != NULL);
    }
    if (stage == NULLARC_AIR_NIR_STAGE_VERTEX) {
        c->vs_calls++;
        make_vs_meta(out, bad_vs);
        return mock_make_isa(&out->isa, &out->isa_bytes, stage);
    }
    if (stage == NULLARC_AIR_NIR_STAGE_FRAGMENT) {
        c->ps_calls++;
        make_ps_meta(out, ps_textures, bad_ps);
        return mock_make_isa(&out->isa, &out->isa_bytes, stage);
    }
    return -1;
}

typedef struct {
    int register_calls;
    int scratch_calls;
    int submit_calls;
    int fill_calls;
    uint64_t next_isa_va;
    uint64_t scratch_va;
    uint64_t next_seqno;
    uint64_t last_scratch_bpw;
    uint32_t *last_ib;
    uint32_t last_ib_dwords;
} mock_io;

static int mock_register_isa(void *ctx, const uint32_t *isa, uint32_t dwords, uint64_t *out_va)
{
    mock_io *m = (mock_io *)ctx;
    if (!m || !isa || dwords == 0u || !out_va) return -1;
    m->register_calls++;
    *out_va = m->next_isa_va;
    m->next_isa_va += 0x10000ull;
    return 0;
}

static int mock_alloc_scratch(void *ctx, uint32_t bpw, uint32_t waves,
                              uint64_t *out_va, uint32_t *out_bytes)
{
    mock_io *m = (mock_io *)ctx;
    if (m) {
        m->scratch_calls++;
        m->last_scratch_bpw = bpw;
    }
    if (!out_va || !out_bytes || bpw == 0u || waves == 0u) return -1;
    const uint64_t need = (uint64_t)bpw * (uint64_t)waves;
    if (need > 0x7FFFFFFFull) return -1;
    *out_va = T_SCRATCH_VA;
    *out_bytes = (uint32_t)need;
    return 0;
}

static int mock_submit_ib(void *ctx, const uint32_t *ib, uint32_t dwords,
                          const uint64_t *poison_va, const uint64_t *poison_size, uint32_t n_poison,
                          uint64_t *out_seqno)
{
    mock_io *m = (mock_io *)ctx;
    (void)poison_va; (void)poison_size; (void)n_poison;
    if (!m || !ib || dwords < 2u || !out_seqno) return -1;
    m->submit_calls++;
    free(m->last_ib);
    m->last_ib = (uint32_t *)malloc((size_t)dwords * sizeof(uint32_t));
    if (!m->last_ib) return -1;
    memcpy(m->last_ib, ib, (size_t)dwords * sizeof(uint32_t));
    m->last_ib_dwords = dwords;
    *out_seqno = m->next_seqno++;
    return 0;
}

static void mock_io_init(mock_io *m)
{
    memset(m, 0, sizeof *m);
    m->next_isa_va = T_VS_ISA_VA;
    m->scratch_va = T_SCRATCH_VA;
    m->next_seqno = 10ull;
}

static void mock_io_free(mock_io *m)
{
    free(m->last_ib);
    m->last_ib = NULL;
    m->last_ib_dwords = 0u;
}

static void io_from_mock(nvmtl_g2_runtime_submit_io *io, mock_io *m)
{
    memset(io, 0, sizeof *io);
    io->register_isa = mock_register_isa;
    io->alloc_scratch = mock_alloc_scratch;
    io->submit_ib = mock_submit_ib;
    io->ctx = m;
    io->attr_ring_va = T_ATTR_RING_VA;
    io->attr_ring_bytes = T_ATTR_RING_BYTES;
}

/* ---- Capture builder from the scene spec ----------------------------------------------------------------------- */

static nvmtl_g2_runtime_capture *capture_build(const scene_spec *sp)
{
    nvmtl_g2_runtime_capture *cap = nvmtl_g2_runtime_capture_create();
    if (!cap) return NULL;
    nvmtl_g2_runtime_capture_set_pass_info(cap, sp->color_count, sp->has_depth ? 1 : 0,
                                           sp->has_stencil ? 1 : 0, 0, RT_W, RT_H, 1u, 0, 0);
    for (uint32_t i = 0u; i < sp->color_count; i++) {
        nvmtl_g2_runtime_color_attachment ca;
        memset(&ca, 0, sizeof ca);
        ca.gpu_va = (i == 0u) ? T_RT0_VA : T_RT1_VA;
        ca.width = RT_W;
        ca.height = RT_H;
        ca.pitch_bytes = RT_PITCH;
        ca.format = sp->color_format;
        ca.sample_count = sp->sample_count;
        ca.load_action = NVMTL_G2_MTL_LOAD_DONT_CARE;
        ca.store_action = sp->color_store_action ? sp->color_store_action : NVMTL_G2_MTL_STORE_STORE;
        ca.has_resolve = (sp->color_resolve_mask & (1u << i)) ? 1 : 0;
        ca.native_buf = T_NATIVE_RT;
        ca.native_buf_va = ca.gpu_va;
        ca.native_buf_size = (uint64_t)RT_PITCH * RT_H;
        nvmtl_g2_runtime_capture_set_color_attachment(cap, i, &ca);
    }
    if (sp->has_depth) {
        nvmtl_g2_runtime_depth_attachment da;
        memset(&da, 0, sizeof da);
        da.present = 1;
        da.format = sp->depth_mtl_format;
        da.stencil_format = sp->stencil_mtl_format;
        da.stencil_separate = sp->stencil_separate ? 1 : 0;
        da.width = RT_W;
        da.height = RT_H;
        da.sample_count = sp->sample_count;
        da.load_action = NVMTL_G2_MTL_LOAD_DONT_CARE;
        da.store_action = NVMTL_G2_MTL_STORE_STORE;
        da.stencil_load_action = NVMTL_G2_MTL_LOAD_DONT_CARE;
        da.stencil_store_action = NVMTL_G2_MTL_STORE_STORE;
        da.clear_depth = 1.0f;
        da.clear_stencil = 0u;
        da.z_gpu_va = T_D32F_VA;
        da.stencil_gpu_va = sp->stencil_separate ? T_S8_VA : 0ull;
        da.z_native_buf = T_NATIVE_DEPTH;
        da.z_native_buf_va = da.z_gpu_va;
        da.z_native_buf_size = 0x10000ull;
        nvmtl_g2_runtime_capture_set_depth_attachment(cap, &da);
    }
    nvmtl_g2_viewport_t vp = { 0.0f, 0.0f, (float)RT_W, (float)RT_H, 0.0f, 1.0f };
    nvmtl_g2_scissor_t sc = { 0u, 0u, RT_W, RT_H };
    nvmtl_g2_runtime_capture_set_viewport(cap, &vp);
    nvmtl_g2_runtime_capture_set_scissor(cap, &sc);
    nvmtl_g2_runtime_capture_set_vertex_buffer(cap, 0u, T_VBO_VA, T_VBO_VA_A, T_NATIVE_VB,
                                               4096ull, 0ull, sp->vbo_stride);
    nvmtl_g2_runtime_capture_set_fragment_buffer(cap, 0u, T_FBO_VA, T_FBO_VA_A, T_NATIVE_FB,
                                                 256ull, 0ull);
    if (sp->has_frag_tex) {
        nvmtl_g2_runtime_capture_set_frag_texture_ex(cap, 0u, &sp->frag_tex, 0u);
        nvmtl_g2_runtime_capture_set_frag_sampler(cap, 0u, &sp->frag_samp);
        nvmtl_g2_runtime_capture_set_frag_sampler_compare(cap, 0u, 0u);
    }
    for (uint32_t i = 0u; i < sp->draw_count; i++) {
        const draw_spec *d = &sp->draws[i];
        const pipe_spec *p = &sp->pipes[d->pipe_idx];
        const char *vs_air = p->bad_vs_map ? "bad_vs_air" : "vs_air";
        const char *ps_air = p->bad_ps_map ? "bad_ps_air" : (p->ps_textures ? "ps_tex_air" : "ps_air");
        nvmtl_g2_runtime_capture_set_pipeline(cap, &p->pd, vs_air, ps_air);
        nvmtl_g2_runtime_capture_set_depth_stencil(cap, &d->ds);
        nvmtl_g2_runtime_capture_set_cull_mode(cap, d->cull_mode);
        nvmtl_g2_runtime_capture_set_front_facing_winding(cap, d->winding);
        nvmtl_g2_runtime_capture_set_line_fill(cap, d->line_fill ? 1 : 0);
        nvmtl_g2_runtime_capture_set_depth_clip_mode(cap, d->depth_clip_mode);
        nvmtl_g2_runtime_capture_set_depth_bias(cap, 0);
        nvmtl_g2_runtime_draw_desc dd = d->dd;
        if (dd.indexed) {
            dd.ibo_native_buf = T_NATIVE_IB;
            dd.ibo_va_b = T_IBO_VA;
            dd.ibo_va_a = T_IBO_VA_A;
            dd.ibo_buf_size = 64ull;
            dd.ibo_offset = 0ull;
        }
        nvmtl_g2_runtime_capture_record_draw(cap, &dd);
    }
    nvmtl_g2_runtime_capture_end(cap);
    return cap;
}

/* ---- Reference packet builder from committed shapes ----------------------------------------------------------- */

static nvmtl_g2_prim_type_t ref_prim(uint32_t mtl_prim)
{
    switch (mtl_prim) {
    case NVMTL_G2_MTL_PRIM_POINT: return NVMTL_G2_PRIM_POINTLIST;
    case NVMTL_G2_MTL_PRIM_LINE: return NVMTL_G2_PRIM_LINELIST;
    case NVMTL_G2_MTL_PRIM_LINE_STRIP: return NVMTL_G2_PRIM_LINESTRIP;
    case NVMTL_G2_MTL_PRIM_TRIANGLE: return NVMTL_G2_PRIM_TRILIST;
    case NVMTL_G2_MTL_PRIM_TRIANGLE_STRIP: return NVMTL_G2_PRIM_TRISTRIP;
    default: return NVMTL_G2_PRIM_TRILIST;
    }
}

static void ref_blend_state(const nvmtl_g2_pipeline_shape_color *c, nvmtl_g2_blend_state_t *out)
{
    memset(out, 0, sizeof *out);
    out->enabled = c->blend_enabled ? 1 : 0;
    if (!out->enabled) return;
    out->src_rgb = c->src_rgb;
    out->dst_rgb = c->dst_rgb;
    out->rgb_op = c->rgb_op;
    out->src_alpha = c->src_alpha;
    out->dst_alpha = c->dst_alpha;
    out->alpha_op = c->alpha_op;
}

static void ref_face(const nvmtl_g2_pipeline_shape_stencil_face *in, nvmtl_g2_stencil_face_t *out)
{
    out->compare_op = (nvmtl_g2_compare_op_t)in->compare_op;
    out->fail_op = (nvmtl_g2_stencil_op_t)in->fail_op;
    out->depth_fail_op = (nvmtl_g2_stencil_op_t)in->depth_fail_op;
    out->pass_op = (nvmtl_g2_stencil_op_t)in->pass_op;
    out->reference = (uint8_t)in->reference;
    out->read_mask = (uint8_t)in->read_mask;
    out->write_mask = (uint8_t)in->write_mask;
}

static void ref_ds(const nvmtl_g2_pipeline_shape_depth *sd, nvmtl_g2_depth_stencil_state_t *out)
{
    memset(out, 0, sizeof *out);
    out->depth_test_enable = (int)sd->depth_test_enable;
    out->depth_write_enable = (int)sd->depth_write_enable;
    out->depth_compare_op = (nvmtl_g2_compare_op_t)sd->depth_compare_op;
    out->stencil_test_enable = (int)sd->stencil_test_enable;
    out->backface_stencil_enable = (int)sd->backface_stencil_enable;
    out->depth_clamp_enable = (int)sd->depth_clamp_enable;
    ref_face(&sd->front, &out->front_stencil);
    ref_face(&sd->back, &out->back_stencil);
}

static void ref_state(const nvmtl_g2_pipeline_shape *s, nvmtl_g2_draw_state_t *st)
{
    memset(st, 0, sizeof *st);
    st->viewport = (nvmtl_g2_viewport_t){ 0.0f, 0.0f, (float)RT_W, (float)RT_H, 0.0f, 1.0f };
    st->has_scissor = 1;
    st->scissor = (nvmtl_g2_scissor_t){ 0u, 0u, RT_W, RT_H };
    st->raster.cull_mode = (nvmtl_g2_cull_mode_t)s->cull_mode;
    st->raster.front_face = (nvmtl_g2_front_face_t)s->front_face;
    st->raster.line_fill = (int)s->line_fill;
    ref_ds(&s->depth, &st->depth_stencil);
    for (uint32_t m = 0u; m < NVMTL_G2_MAX_COLOR_TARGETS; m++) {
        const nvmtl_g2_pipeline_shape_color *c = &s->color[m];
        st->blend[m] = (nvmtl_g2_blend_mode_t)c->blend_mode;
        st->write_mask[m] = (uint8_t)c->write_mask;
        ref_blend_state(c, &st->blend_state[m]);
        st->has_blend_state[m] = 1;
    }
}

static void ref_ps_desc(const nvmtl_g2_pipeline_shape *s, nvmtl_g2_ps_desc_t *out)
{
    memset(out, 0, sizeof *out);
    out->wave_size = s->ps.wave_size;
    out->rsrc1 = s->ps.rsrc1;
    out->rsrc2 = s->ps.rsrc2;
    out->rsrc3 = s->ps.rsrc3;
    out->rsrc4 = s->ps.rsrc4;
    out->spi_ps_input_ena = s->ps.spi_ps_input_ena;
    out->spi_ps_input_addr = s->ps.spi_ps_input_addr;
    out->num_interp = s->ps.num_interp;
    out->spi_shader_col_format = s->ps.spi_shader_col_format;
    out->cb_shader_mask = s->ps.cb_shader_mask;
    out->db_shader_control = s->ps.db_shader_control;
    out->spi_baryc_cntl = s->ps.spi_baryc_cntl;
    out->n_ps_input_cntl = s->ps.spi_ps_input_cntl_count;
    for (uint32_t k = 0u; k < s->ps.spi_ps_input_cntl_count && k < NVMTL_G2_MAX_PS_INPUT_CNTL; k++)
        out->ps_input_cntl[k] = s->ps.spi_ps_input_cntl[k];
    out->user_sgpr_count = s->ps.user_sgprs;
    out->has_discard = s->ps.has_discard ? 1 : 0;
    out->n_buffers = s->ps.n_buffers;
    for (uint32_t b = 0u; b < s->ps.n_buffers; b++) {
        const uint32_t slot = s->ps.buffer_binding[b];
        out->buffer_vas[b] = (slot == 0u) ? T_FBO_VA : T_FBO_VA + (uint64_t)slot * 0x1000ull;
    }
    out->ubo_va = (s->ps.n_buffers > 0u) ? out->buffer_vas[0] : 0ull;
}

static void ref_vs_desc(const nvmtl_g2_pipeline_shape *s, nvmtl_g2_vs_desc_t *out)
{
    memset(out, 0, sizeof *out);
    out->wave_size = s->vs.wave_size;
    out->rsrc1 = s->vs.rsrc1;
    out->rsrc2 = s->vs.rsrc2;
    out->rsrc3 = s->vs.rsrc3;
    out->rsrc4 = s->vs.rsrc4;
    out->vs_param_exports = s->vs.vs_param_exports;
    out->pa_cl_vs_out_cntl = s->vs.pa_cl_vs_out_cntl;
    out->spi_shader_pos_format = s->vs.spi_shader_pos_format
        ? s->vs.spi_shader_pos_format : NVMTL_G2_SPI_SHADER_POS_FORMAT_DEFAULT;
    out->user_sgpr_count = s->vs.user_sgprs;
    out->n_buffers = s->vs.n_buffers;
    for (uint32_t b = 0u; b < s->vs.n_buffers; b++) {
        const uint32_t slot = s->vs.buffer_binding[b];
        out->buffer_vas[b] = (slot == 0u) ? T_VBO_VA : T_VBO_VA + (uint64_t)slot * 0x1000ull;
    }
    out->ubo_va = (s->vs.n_buffers > 0u) ? out->buffer_vas[0] : 0ull;
}

static void ref_vertex_desc(const nvmtl_g2_pipeline_shape *s, nvmtl_g2_draw_t *d)
{
    d->has_vertex_descriptor = s->has_vertex_descriptor ? 1 : 0;
    d->vertex_attr_count = 0u;
    d->vbo_count = 0u;
    d->vertex_layout_count = 0u;
    d->vbo_table_va = 0ull;
    if (!d->has_vertex_descriptor) return;
    uint32_t layout_of[NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS];
    for (uint32_t m = 0u; m < NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS; m++) layout_of[m] = UINT32_MAX;
    for (uint32_t l = 0u; l < s->vertex_layout_count; l++)
        layout_of[s->vertex_layouts[l].metal_buffer_index] = l;
    for (uint32_t a = 0u; a < s->vertex_attr_count; a++) {
        const nvmtl_g2_pipeline_shape_vertex_attr *sa = &s->vertex_attrs[a];
        const uint32_t m = sa->metal_buffer_index;
        const nvmtl_g2_pipeline_shape_vertex_layout *sl = &s->vertex_layouts[layout_of[m]];
        const uint32_t stride = sl->stride_bytes;
        const uint64_t avail = 4096ull;
        const uint64_t num_rec = avail / (uint64_t)stride;
        const uint64_t gpu = T_VBO_VA + (uint64_t)sa->offset_bytes;
        nvmtl_g2_vbo_binding_t bind;
        memset(&bind, 0, sizeof bind);
        bind.gpu_va = gpu;
        bind.size_bytes = (uint32_t)num_rec;
        bind.stride_bytes = stride;
        bind.format = (nvmtl_g2_vbo_format_t)sa->vbo_format;
        bind.num_records = (uint32_t)num_rec;
        d->vbos[d->vbo_count++] = bind;
        d->vertex_attrs[d->vertex_attr_count].location = sa->location;
        d->vertex_attrs[d->vertex_attr_count].buffer_index = sa->slot;
        d->vertex_attrs[d->vertex_attr_count].offset_bytes = sa->offset_bytes;
        d->vertex_attrs[d->vertex_attr_count].format = (nvmtl_g2_vbo_format_t)sa->vbo_format;
        d->vertex_attrs[d->vertex_attr_count].step_function = (nvmtl_g2_vertex_step_t)sa->step_function;
        d->vertex_attrs[d->vertex_attr_count].step_rate = sa->step_rate;
        d->vertex_attr_count++;
    }
    for (uint32_t l = 0u; l < s->vertex_layout_count; l++) {
        const nvmtl_g2_pipeline_shape_vertex_layout *sl = &s->vertex_layouts[l];
        d->vertex_layouts[d->vertex_layout_count++] = (nvmtl_g2_vertex_layout_t){
            .buffer_index = sl->slot,
            .stride_bytes = sl->stride_bytes,
            .step_function = (nvmtl_g2_vertex_step_t)sl->step_function,
            .step_rate = sl->step_rate };
    }
}

static size_t reference_emit(const scene_spec *sp, const nvmtl_g2_pipeline_shape shapes[MAX_DRAWS],
                             const uint64_t vs_isa[2], const uint64_t ps_isa[2],
                             uint32_t *out_ib, size_t out_cap)
{
    nvmtl_g2_pass_desc_t pass;
    memset(&pass, 0, sizeof pass);
    const nvmtl_g2_pipeline_shape *s0 = &shapes[0];
    pass.sample_count = s0->sample_count;
    pass.color_target_count = s0->color_target_count;
    pass.color_targets[0].gpu_va = T_RT0_VA;
    pass.color_targets[0].width = RT_W;
    pass.color_targets[0].height = RT_H;
    pass.color_targets[0].pitch_bytes = RT_PITCH;
    pass.color_targets[0].format = (nvmtl_g2_color_format_t)s0->color[0].format;
    pass.color_targets[0].blend = (nvmtl_g2_blend_mode_t)s0->color[0].blend_mode;
    pass.color_targets[0].has_blend_state = 1;
    ref_blend_state(&s0->color[0], &pass.color_targets[0].blend_state);
    pass.color_targets[0].write_mask = (uint8_t)s0->color[0].write_mask;
    pass.color_targets[0].sample_count = s0->sample_count;
    if (sp->has_depth) {
        const uint32_t df = s0->depth.depth_format;
        pass.depth_target.format = (nvmtl_g2_depth_format_t)df;
        pass.depth_target.z_gpu_va = T_D32F_VA;
        pass.depth_target.stencil_gpu_va = (df == NVMTL_G2_SHAPE_DEPTH_FMT_D32F_S8) ? T_S8_VA : 0ull;
        pass.depth_target.width = RT_W;
        pass.depth_target.height = RT_H;
        pass.depth_target.z_sw_mode = NVMTL_G2_ADDR_SW_64KB_Z_X;
        pass.depth_target.s_sw_mode = (df == NVMTL_G2_SHAPE_DEPTH_FMT_D32F_S8) ? NVMTL_G2_ADDR_SW_64KB_Z_X : 0u;
        pass.depth_target.clear_depth = 1.0f;
        pass.depth_target.clear_stencil = 0u;
        pass.depth_target.z_read_only = 0;
        pass.depth_target.stencil_read_only = 0;
        pass.depth_target.sample_count = s0->sample_count;
    }
    pass.viewport = (nvmtl_g2_viewport_t){ 0.0f, 0.0f, (float)RT_W, (float)RT_H, 0.0f, 1.0f };
    pass.has_scissor = 1;
    pass.scissor = (nvmtl_g2_scissor_t){ 0u, 0u, RT_W, RT_H };
    pass.raster.cull_mode = (nvmtl_g2_cull_mode_t)s0->cull_mode;
    pass.raster.front_face = (nvmtl_g2_front_face_t)s0->front_face;
    pass.raster.line_fill = (int)s0->line_fill;
    ref_ds(&s0->depth, &pass.depth_stencil);
    pass.attr_ring_va = T_ATTR_RING_VA;
    pass.attr_ring_bytes = T_ATTR_RING_BYTES;
    uint32_t max_scratch = 0u;
    for (uint32_t i = 0u; i < sp->draw_count; i++)
        if (shapes[i].scratch_bytes_per_wave > max_scratch) max_scratch = shapes[i].scratch_bytes_per_wave;
    if (max_scratch > 0u) {
        pass.scratch_va = T_SCRATCH_VA;
        pass.scratch_waves = NVMTL_G2_RUNTIME_DEFAULT_SCRATCH_WAVES;
        pass.scratch_bytes_per_wave = max_scratch;
    }

    nvmtl_g2_draw_t draws[MAX_DRAWS];
    memset(draws, 0, sizeof draws);
    for (uint32_t i = 0u; i < sp->draw_count; i++) {
        const nvmtl_g2_pipeline_shape *s = &shapes[i];
        const draw_spec *ds = &sp->draws[i];
        const uint32_t pidx = ds->pipe_idx;
        nvmtl_g2_draw_t *d = &draws[i];
        d->has_draw_state = 1;
        ref_state(s, &d->state);
        d->prim_type = ref_prim(ds->dd.mtl_prim_type);
        d->instance_count = ds->dd.instance_count;
        d->first_instance = (uint32_t)ds->dd.base_instance;
        ref_vs_desc(s, &d->vs);
        ref_ps_desc(s, &d->ps);
        d->vs.isa_va = vs_isa[pidx];
        d->ps.isa_va = ps_isa[pidx];
        d->ps_uses_textures = s->ps.has_textures ? 1 : 0;
        ref_vertex_desc(s, d);
        if (ds->dd.indexed) {
            const uint32_t elem = (ds->dd.mtl_index_type == NVMTL_G2_MTL_INDEX_UINT32) ? 4u : 2u;
            d->index_type = (elem == 4u) ? NVMTL_G2_INDEX_UINT32 : NVMTL_G2_INDEX_UINT16;
            d->ibo_va = T_IBO_VA;
            d->ibo_max_indices = (uint32_t)(64ull / elem);
            d->vertex_or_index_count = ds->dd.index_count;
            d->base_vertex = (int32_t)ds->dd.base_vertex;
        } else {
            d->index_type = NVMTL_G2_INDEX_NONE;
            d->ibo_va = 0ull;
            d->ibo_max_indices = 0u;
            d->vertex_or_index_count = ds->dd.vertex_count;
            d->base_vertex = (int32_t)ds->dd.vertex_start;
        }
    }
    pass.draw_count = sp->draw_count;
    pass.draws = draws;

    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, out_ib, out_cap);
    nvmtl_g2_eligibility_t elig;
    memset(&elig, 0, sizeof elig);
    const nvmtl_g2_status_t est = nvmtl_g2_emit_pass(&ib, &pass, &elig);
    CHECK(est == NVMTL_G2_OK && elig.eligible && ib.ndw > 0u,
          "reference emitter accepted scene (status=%d eligible=%d)", (int)est, elig.eligible);
    return ib.ndw;
}

/* ---- Positive runtime/reference scenes ------------------------------------------------------------------------- */

static void run_positive_scene(const scene_spec *sp, const char *label, int via_pass_ib,
                               uint32_t want_pipeline_switches, uint32_t want_min_state_switches)
{
    nvmtl_g2_committed_shape committed[MAX_DRAWS];
    nvmtl_g2_pipeline_shape shapes[MAX_DRAWS];
    memset(committed, 0, sizeof committed);
    memset(shapes, 0, sizeof shapes);
    expected_shapes(sp, committed, shapes);

    uint64_t vs_isa[2] = { 0ull, 0ull };
    uint64_t ps_isa[2] = { 0ull, 0ull };
    for (uint32_t p = 0u; p < sp->pipe_count; p++) {
        vs_isa[p] = T_VS_ISA_VA + (uint64_t)(2u * p) * 0x10000ull;
        ps_isa[p] = T_VS_ISA_VA + (uint64_t)(2u * p + 1u) * 0x10000ull;
    }
    uint32_t ref_ib[NVMTL_G2_RUNTIME_MAX_IB_DWORDS];
    memset(ref_ib, 0, sizeof ref_ib);
    const size_t ref_ndw = reference_emit(sp, shapes, vs_isa, ps_isa, ref_ib,
                                          (size_t)(NVMTL_G2_RUNTIME_MAX_IB_DWORDS - 2u));

    nvmtl_g2_runtime_capture *cap = capture_build(sp);
    CHECK(cap != NULL, "%s: capture built", label);
    mock_compile_ctx mc;
    memset(&mc, 0, sizeof mc);
    mc.sp = sp;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile, &mc);
    mock_io mio;
    mock_io_init(&mio);
    nvmtl_g2_runtime_submit_io io;
    io_from_mock(&io, &mio);
    nvmtl_g2_runtime_stats_reset();

    if (via_pass_ib) {
        uint32_t ib_out[NVMTL_G2_RUNTIME_MAX_IB_DWORDS];
        memset(ib_out, 0, sizeof ib_out);
        size_t ndw = 0u;
        nvmtl_g2_runtime_submit_result res;
        uint64_t fail = 0ull;
        const int rc = nvmtl_g2_runtime_encode_pass_ib(cap, &io, ib_out,
                                                       (size_t)(NVMTL_G2_RUNTIME_MAX_IB_DWORDS - 2u),
                                                       &ndw, &res, &fail);
        if (rc != 0) fprintf(stderr, "%s pass_ib failed: %s (mask=0x%llx)\n", label,
                             nvmtl_g2_runtime_last_error(), (unsigned long long)fail);
        CHECK(rc == 0 && fail == 0ull && ndw == ref_ndw,
              "%s: encode_pass_ib succeeded with reference IB length (ndw=%zu ref=%zu)",
              label, ndw, ref_ndw);
        CHECK(ndw == ref_ndw && memcmp(ib_out, ref_ib, ref_ndw * sizeof(uint32_t)) == 0,
              "%s: encode_pass_ib packet bytes equal committed-shape reference", label);
        CHECK(res.draws_emitted == sp->draw_count && res.pipeline_switches == want_pipeline_switches &&
              res.state_switches >= want_min_state_switches,
              "%s: pass_ib result counters (draws=%u pipesw=%u statesw=%u)", label,
              res.draws_emitted, res.pipeline_switches, res.state_switches);
        CHECK(ndw == 0u || (ib_out[ndw - 1u] != NVMTL_PM4_VERIFIED_CLEAR_NOP),
              "%s: encode_pass_ib leaves tail NOPs to the multipass coordinator", label);
    } else {
        nvmtl_g2_runtime_submit_result res;
        const int rc = nvmtl_g2_runtime_encode_and_submit(cap, &io, &res);
        if (rc != 0) fprintf(stderr, "%s encode_and_submit failed: %s\n", label,
                             nvmtl_g2_runtime_last_error());
        CHECK(rc == 0 && mio.submit_calls == 1, "%s: encode_and_submit submitted once", label);
        const uint32_t ndw = mio.last_ib_dwords;
        CHECK(ndw == ref_ndw + 2u, "%s: runtime IB length equals reference + two tail NOPs (%u vs %zu)",
              label, ndw, ref_ndw);
        CHECK(ndw == ref_ndw + 2u &&
              memcmp(mio.last_ib, ref_ib, ref_ndw * sizeof(uint32_t)) == 0,
              "%s: runtime packet bytes equal committed-shape reference", label);
        CHECK(ndw >= 2u && mio.last_ib[ndw - 2u] == NVMTL_PM4_VERIFIED_CLEAR_NOP &&
              mio.last_ib[ndw - 1u] == NVMTL_PM4_VERIFIED_CLEAR_NOP,
              "%s: runtime appends two verified tail NOPs", label);
        CHECK(res.draws_emitted == sp->draw_count && res.pipeline_switches == want_pipeline_switches &&
              res.state_switches >= want_min_state_switches,
              "%s: result counters (draws=%u pipesw=%u statesw=%u)", label,
              res.draws_emitted, res.pipeline_switches, res.state_switches);
        nvmtl_g2_runtime_stats st;
        nvmtl_g2_runtime_stats_get(&st);
        CHECK(st.g2_attempts == 1ull && st.g2_submits == 1ull && st.g2_fallbacks == 0ull &&
              st.g2_draws == sp->draw_count, "%s: telemetry attempt/submit/draw counts", label);
        CHECK(mio.register_calls == (int)(2u * sp->pipe_count) && mio.scratch_calls <= 1 &&
              mio.last_scratch_bpw == 3072ull,
              "%s: ISA registration/scratch allocation counts (reg=%d scratch=%d bpw=%llu)", label,
              mio.register_calls, mio.scratch_calls, (unsigned long long)mio.last_scratch_bpw);
    }
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    mock_io_free(&mio);
    nvmtl_g2_runtime_capture_destroy(cap);
}

static void test_scene_direct_triangle_depth(void)
{
    scene_spec sp;
    memset(&sp, 0, sizeof sp);
    sp.color_count = 1u;
    sp.color_format = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    sp.sample_count = 1u;
    sp.has_depth = 1;
    sp.depth_mtl_format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    sp.vbo_stride = 16u;
    sp.pipe_count = 1u;
    sp.pipes[0].ps_textures = 0;
    pipe_default(&sp.pipes[0], sp.color_format, 1u, 0);
    sp.draw_count = 1u;
    draw_default(&sp.draws[0], 0u, NVMTL_G2_MTL_PRIM_TRIANGLE);
    sp.draws[0].cull_mode = NVMTL_G2_MTL_CULL_BACK;
    sp.draws[0].winding = NVMTL_G2_MTL_WINDING_CW;
    sp.draws[0].ds.depth_write_enable = 1u;
    sp.draws[0].ds.depth_compare_function = NVMTL_G2_MTL_CMP_LESS;
    sp.draws[0].dd.vertex_count = 3u;
    run_positive_scene(&sp, "direct triangle + D32F depth", 0, 0u, 0u);
    run_positive_scene(&sp, "direct triangle + D32F depth (pass_ib/multipass path)", 1, 0u, 0u);
}

static void test_scene_indexed_vdesc(void)
{
    scene_spec sp;
    memset(&sp, 0, sizeof sp);
    sp.color_count = 1u;
    sp.color_format = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
    sp.sample_count = 1u;
    sp.has_vdesc = 1;
    sp.vbo_stride = 32u;
    sp.pipe_count = 1u;
    pipe_default(&sp.pipes[0], sp.color_format, 1u, 1);
    sp.draw_count = 1u;
    draw_default(&sp.draws[0], 0u, NVMTL_G2_MTL_PRIM_TRIANGLE);
    sp.draws[0].dd.indexed = 1;
    sp.draws[0].dd.mtl_index_type = NVMTL_G2_MTL_INDEX_UINT16;
    sp.draws[0].dd.index_count = 6u;
    sp.draws[0].dd.vertex_count = 0u;
    run_positive_scene(&sp, "indexed UInt16 + vertex descriptor (4 compact attrs/VBO slots)", 0, 0u, 0u);
}

static void test_scene_pipeline_and_state_switch(void)
{
    scene_spec sp;
    memset(&sp, 0, sizeof sp);
    sp.color_count = 1u;
    sp.color_format = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    sp.sample_count = 1u;
    sp.has_depth = 1;
    sp.depth_mtl_format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    sp.vbo_stride = 16u;
    sp.pipe_count = 2u;
    pipe_default(&sp.pipes[0], sp.color_format, 1u, 0);
    pipe_default(&sp.pipes[1], sp.color_format, 1u, 0);
    sp.pipes[0].pd.color_blending_enabled[0] = 0u;
    sp.pipes[1].pd.color_blending_enabled[0] = 1u;
    sp.pipes[1].pd.color_rgb_op[0] = NVMTL_G2_MTL_BLEND_OP_ADD;
    sp.pipes[1].pd.color_alpha_op[0] = NVMTL_G2_MTL_BLEND_OP_ADD;
    sp.pipes[1].pd.color_src_rgb[0] = NVMTL_G2_MTL_BLEND_ONE;
    sp.pipes[1].pd.color_dst_rgb[0] = NVMTL_G2_MTL_BLEND_ONE;
    sp.pipes[1].pd.color_src_alpha[0] = NVMTL_G2_MTL_BLEND_ONE;
    sp.pipes[1].pd.color_dst_alpha[0] = NVMTL_G2_MTL_BLEND_ONE;
    sp.draw_count = 2u;
    draw_default(&sp.draws[0], 0u, NVMTL_G2_MTL_PRIM_TRIANGLE);
    draw_default(&sp.draws[1], 1u, NVMTL_G2_MTL_PRIM_TRIANGLE);
    sp.draws[0].cull_mode = NVMTL_G2_MTL_CULL_BACK;
    sp.draws[0].winding = NVMTL_G2_MTL_WINDING_CW;
    sp.draws[0].ds.depth_write_enable = 1u;
    sp.draws[0].ds.depth_compare_function = NVMTL_G2_MTL_CMP_LESS;
    sp.draws[1].cull_mode = NVMTL_G2_MTL_CULL_FRONT;
    sp.draws[1].winding = NVMTL_G2_MTL_WINDING_CCW;
    sp.draws[1].ds.depth_write_enable = 1u;
    sp.draws[1].ds.depth_compare_function = NVMTL_G2_MTL_CMP_LEQUAL;
    sp.draws[1].dd.vertex_count = 6u;
    run_positive_scene(&sp, "two draws: pipeline switch + per-draw blend/raster/depth switch", 0, 1u, 1u);
    run_positive_scene(&sp, "two draws: pipeline/state switch via encode_pass_ib", 1, 1u, 1u);
}

static void test_scene_stencil_split(void)
{
    scene_spec sp;
    memset(&sp, 0, sizeof sp);
    sp.color_count = 1u;
    sp.color_format = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    sp.sample_count = 1u;
    sp.has_depth = 1;
    sp.has_stencil = 1;
    sp.stencil_separate = 1;
    sp.depth_mtl_format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    sp.stencil_mtl_format = NVMTL_G2_MTL_PIXEL_FORMAT_STENCIL8;
    sp.vbo_stride = 16u;
    sp.pipe_count = 1u;
    pipe_default(&sp.pipes[0], sp.color_format, 1u, 0);
    sp.draw_count = 1u;
    draw_default(&sp.draws[0], 0u, NVMTL_G2_MTL_PRIM_TRIANGLE);
    sp.draws[0].ds.depth_write_enable = 1u;
    sp.draws[0].ds.depth_compare_function = NVMTL_G2_MTL_CMP_LESS;
    sp.draws[0].ds.stencil_active = 1u;
    sp.draws[0].ds.front_compare = NVMTL_G2_MTL_CMP_EQUAL;
    sp.draws[0].ds.back_compare = NVMTL_G2_MTL_CMP_EQUAL;
    sp.draws[0].ds.front_fail = NVMTL_G2_MTL_STENCIL_KEEP;
    sp.draws[0].ds.front_depth_fail = NVMTL_G2_MTL_STENCIL_KEEP;
    sp.draws[0].ds.front_pass = NVMTL_G2_MTL_STENCIL_REPLACE;
    sp.draws[0].ds.back_fail = NVMTL_G2_MTL_STENCIL_KEEP;
    sp.draws[0].ds.back_depth_fail = NVMTL_G2_MTL_STENCIL_KEEP;
    sp.draws[0].ds.back_pass = NVMTL_G2_MTL_STENCIL_REPLACE;
    sp.draws[0].ds.front_reference = 0x5Au;
    sp.draws[0].ds.back_reference = 0x5Au;
    run_positive_scene(&sp, "split D32F_S8 depth+stencil state", 0, 0u, 0u);
}

static void test_scene_textured_shape(void)
{
    scene_spec sp;
    memset(&sp, 0, sizeof sp);
    sp.color_count = 1u;
    sp.color_format = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    sp.sample_count = 1u;
    sp.vbo_stride = 16u;
    sp.pipe_count = 1u;
    pipe_default(&sp.pipes[0], sp.color_format, 1u, 0);
    sp.pipes[0].ps_textures = 1;
    sp.draw_count = 1u;
    draw_default(&sp.draws[0], 0u, NVMTL_G2_MTL_PRIM_TRIANGLE);
    sp.has_frag_tex = 1;
    sp.frag_tex.surface_id = 1u;
    sp.frag_tex.vmid_b_va = 0xFFFF800000600000ull;
    sp.frag_tex.vmid_a_va = 0x000100600000ull;
    sp.frag_tex.width = 16u;
    sp.frag_tex.height = 16u;
    sp.frag_tex.row_pitch_bytes = 256u;
    sp.frag_tex.alloc_bytes = 4096ull;
    sp.frag_tex.mip_count = 1u;
    sp.frag_tex.array_length = 1u;
    sp.frag_tex.sample_count = 1u;
    sp.frag_tex.format = NVMTL_G1_FMT_BGRA8_UNORM;
    sp.frag_tex.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
    sp.frag_tex.tex_type = NVMTL_G1_TEX_2D;
    sp.frag_tex.last_owner = NVMTL_G1_OWNER_NATIVE;
    sp.frag_samp.min_filter = NVMTL_G1_FILTER_LINEAR;
    sp.frag_samp.mag_filter = NVMTL_G1_FILTER_LINEAR;
    sp.frag_samp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    sp.frag_samp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    sp.frag_samp.max_anisotropy = 1u;
    sp.frag_samp.compare_enable = 0;
    nvmtl_g2_committed_shape committed[MAX_DRAWS];
    nvmtl_g2_pipeline_shape shapes[MAX_DRAWS];
    memset(committed, 0, sizeof committed);
    memset(shapes, 0, sizeof shapes);
    expected_shapes(&sp, committed, shapes);
    CHECK(shapes[0].eligible && shapes[0].ps.has_textures && shapes[0].ps.n_textures == 1u &&
          shapes[0].ps.n_samplers == 1u,
          "textured shape commit records real PS texture/sampler metadata");

    nvmtl_g2_runtime_capture *cap = capture_build(&sp);
    CHECK(cap != NULL, "textured capture built");

    mock_compile_ctx mc;
    memset(&mc, 0, sizeof mc);
    mc.sp = &sp;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile, &mc);
    mock_io mio;
    mock_io_init(&mio);
    nvmtl_g2_runtime_submit_io io;
    io_from_mock(&io, &mio);
    uint8_t set0[512];
    memset(set0, 0, sizeof set0);
    io.set0_va = T_SET0_VA;
    io.set0_cpu_buf = set0;
    io.set0_cap = sizeof set0;
    nvmtl_g2_runtime_stats_reset();
    nvmtl_g2_runtime_submit_result res;
    const int rc = nvmtl_g2_runtime_encode_and_submit(cap, &io, &res);
    if (rc != 0) fprintf(stderr, "textured encode failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc == 0 && mio.submit_calls == 1 && res.draws_emitted == 1u &&
          res.textured == 1u && res.set0_bytes_written > 0u &&
          res.elig.eligible && res.sample_count == 1u,
          "textured draw commits fresh shape and submits built Set-0 table");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    mock_io_free(&mio);
    nvmtl_g2_runtime_capture_destroy(cap);
}

/* ---- Rejection scenes: precedence, telemetry and zero submission ----------------------------------------------- */

static void expect_scene_failure(const scene_spec *sp, uint64_t want_fb, const char *label,
                                 int want_fill_calls, int want_register_calls)
{
    nvmtl_g2_runtime_capture *cap = capture_build(sp);
    CHECK(cap != NULL, "%s: capture built", label);
    mock_compile_ctx mc;
    memset(&mc, 0, sizeof mc);
    mc.sp = sp;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile, &mc);
    mock_io mio;
    mock_io_init(&mio);
    nvmtl_g2_runtime_submit_io io;
    io_from_mock(&io, &mio);
    nvmtl_g2_runtime_stats_reset();
    nvmtl_g2_runtime_submit_result res;
    const int rc = nvmtl_g2_runtime_encode_and_submit(cap, &io, &res);
    const uint32_t fm = (uint32_t)nvmtl_g2_runtime_last_fail_mask(cap);
    if (rc == 0) fprintf(stderr, "%s: unexpectedly succeeded\n", label);
    CHECK(rc == -1 && fm == (uint32_t)want_fb && mio.submit_calls == 0 &&
          mio.register_calls == want_register_calls && mio.fill_calls == want_fill_calls,
          "%s: fail closed mask=0x%x (want 0x%llx) calls reg=%d submit=%d", label, fm,
          (unsigned long long)want_fb, mio.register_calls, mio.submit_calls);
    CHECK(strlen(nvmtl_g2_runtime_last_error()) > 0u, "%s: bounded refusal diagnostic present", label);
    nvmtl_g2_runtime_stats st;
    nvmtl_g2_runtime_stats_get(&st);
    CHECK(st.g2_attempts == 1ull && st.g2_submits == 0ull && st.g2_fallbacks == 1ull,
          "%s: telemetry attempts/fallbacks with zero submits", label);
    unsigned bucket = 0u;
    for (unsigned b = 0u; b < NVMTL_G2_FB_REASON_COUNT; b++) {
        if (b < 64u && (want_fb & (1ull << b)) != 0ull) bucket |= 1u;
    }
    CHECK(bucket != 0u, "%s: expected bucket bit present", label);
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    mock_io_free(&mio);
    nvmtl_g2_runtime_capture_destroy(cap);
}

static void test_msaa_resolve_gates(void)
{
    scene_spec sp;
    memset(&sp, 0, sizeof sp);
    sp.color_count = 1u;
    sp.color_format = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    sp.sample_count = 4u;
    sp.vbo_stride = 16u;
    sp.pipe_count = 1u;
    pipe_default(&sp.pipes[0], sp.color_format, 4u, 0);
    sp.draw_count = 1u;
    draw_default(&sp.draws[0], 0u, NVMTL_G2_MTL_PRIM_TRIANGLE);
    expect_scene_failure(&sp, NVMTL_G2_FB_UNSUPPORTED_MSAA, "4x MSAA no resolve => 0x400", 0, 0);

    sp.color_resolve_mask = 1u;
    expect_scene_failure(&sp, NVMTL_G2_FB_UNSUPPORTED_RESOLVE, "4x MSAA RT0 resolve => 0x800", 0, 0);

    sp.sample_count = 1u;
    pipe_default(&sp.pipes[0], sp.color_format, 1u, 0);
    sp.color_resolve_mask = 1u;
    expect_scene_failure(&sp, NVMTL_G2_FB_UNSUPPORTED_MSAA, "1x RT0 resolve texture => 0x400 (legacy order)", 0, 0);

    sp.color_resolve_mask = 0u;
    sp.color_store_action = NVMTL_G2_MTL_STORE_MULTISAMPLE_RESOLVE;
    expect_scene_failure(&sp, NVMTL_G2_FB_UNSUPPORTED_MSAA, "1x resolve store action => 0x400 (legacy order)", 0, 0);
}

static void test_later_draw_shape_failure_and_nulls(void)
{
    /* Two pipelines/draws; the second pipeline carries compiled metadata without the parsed binding map.
     * Draw 0 would be valid; draw 1 must fail closed through the fresh shape commit before ISA registration
     * or any submission, with the contextual shape->FB mapping (BUFFER_BINDING -> SHADER_COMPILE_REJECT). */
    scene_spec sp;
    memset(&sp, 0, sizeof sp);
    sp.color_count = 1u;
    sp.color_format = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    sp.sample_count = 1u;
    sp.vbo_stride = 16u;
    sp.pipe_count = 2u;
    pipe_default(&sp.pipes[0], sp.color_format, 1u, 0);
    pipe_default(&sp.pipes[1], sp.color_format, 1u, 0);
    sp.pipes[1].pd.color_write_mask[0] = 0xEu; /* distinct pipeline entry */
    sp.pipes[1].bad_vs_map = 1;
    sp.draw_count = 2u;
    draw_default(&sp.draws[0], 0u, NVMTL_G2_MTL_PRIM_TRIANGLE);
    draw_default(&sp.draws[1], 1u, NVMTL_G2_MTL_PRIM_TRIANGLE);
    expect_scene_failure(&sp, NVMTL_G2_FB_SHADER_COMPILE_REJECT,
                         "later draw missing binding map => shape reject 0x20, zero reg/submit", 0, 0);

    /* Later draw invalid fixed state keeps legacy per-draw precedence (0x10) and still submits nothing. */
    scene_spec bad = sp;
    bad.pipes[1].bad_vs_map = 0;
    bad.draws[1].cull_mode = 3u; /* invalid cull mode */
    expect_scene_failure(&bad, NVMTL_G2_FB_UNSUPPORTED_STATE,
                         "later draw invalid cull state => legacy 0x10, zero reg/submit", 0, 0);

    /* Null/argument fail-closed paths. */
    nvmtl_g2_runtime_submit_result res;
    CHECK(nvmtl_g2_runtime_encode_and_submit(NULL, NULL, &res) == -1,
          "encode_and_submit null capture fails closed");
    nvmtl_g2_runtime_submit_io io;
    memset(&io, 0, sizeof io);
    CHECK(nvmtl_g2_runtime_encode_and_submit(NULL, &io, NULL) == -1,
          "encode_and_submit null io/result fails closed");
    uint32_t ib[64];
    size_t ndw = 0u;
    uint64_t fail = 0ull;
    CHECK(nvmtl_g2_runtime_encode_pass_ib(NULL, &io, ib, 64u, &ndw, &res, &fail) == -1 &&
          ndw == 0u && fail == NVMTL_G2_FB_NULL_OR_MALFORMED,
          "encode_pass_ib null capture fails closed with null_or_malformed mask");
    nvmtl_g2_runtime_capture *cap = nvmtl_g2_runtime_capture_create();
    CHECK(cap != NULL, "null-callback test capture created");
    if (cap) {
        nvmtl_g2_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, RT_W, RT_H, 1u, 0, 0);
        nvmtl_g2_runtime_color_attachment ca;
        memset(&ca, 0, sizeof ca);
        ca.gpu_va = T_RT0_VA; ca.width = RT_W; ca.height = RT_H; ca.pitch_bytes = RT_PITCH;
        ca.format = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM; ca.sample_count = 1u;
        ca.load_action = NVMTL_G2_MTL_LOAD_DONT_CARE; ca.store_action = NVMTL_G2_MTL_STORE_STORE;
        nvmtl_g2_runtime_capture_set_color_attachment(cap, 0u, &ca);
        nvmtl_g2_runtime_pipeline pd;
        memset(&pd, 0, sizeof pd);
        pd.color_attachment_count = 1u; pd.sample_count = 1u;
        pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM; pd.color_write_mask[0] = 0xFu;
        nvmtl_g2_runtime_capture_set_pipeline(cap, &pd, "vs_air", "ps_air");
        nvmtl_g2_runtime_capture_set_vertex_buffer(cap, 0u, T_VBO_VA, T_VBO_VA_A, T_NATIVE_VB, 4096ull, 0ull, 16u);
        nvmtl_g2_runtime_draw_desc dd;
        memset(&dd, 0, sizeof dd);
        dd.mtl_prim_type = NVMTL_G2_MTL_PRIM_TRIANGLE; dd.vertex_count = 3u; dd.instance_count = 1u;
        nvmtl_g2_runtime_capture_record_draw(cap, &dd);
        nvmtl_g2_runtime_capture_end(cap);
        nvmtl_g2_runtime_submit_io io2;
        memset(&io2, 0, sizeof io2);
        CHECK(nvmtl_g2_runtime_encode_and_submit(cap, &io2, &res) == -1 &&
              nvmtl_g2_runtime_last_fail_mask(cap) == NVMTL_G2_FB_NULL_OR_MALFORMED,
              "missing submit callbacks fail closed before compile/submit");
        nvmtl_g2_runtime_capture_destroy(cap);
    }
}

static void test_mapper_fail_closed_contexts(void)
{
    uint64_t fb = NVMTL_G2_FB_NONE;
    char err[160];
    nvmtl_g2_shape_fb_context ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.known = NVMTL_G2_SHAPE_FB_CTX_REQUIRED;
    ctx.sample_count = 1u;
    ctx.color_resolve_mask = 0u;
    ctx.depth_resolve_requested = 0u;

    int rc = nvmtl_g2_shape_reject_to_fb((1u << 25), &ctx, &fb, err, sizeof err);
    CHECK(rc == NVMTL_G2_SHAPE_FB_MAP_ERR_UNKNOWN_REJECT_BIT &&
          (fb & NVMTL_G2_FB_INVARIANT_REJECT) != 0ull && err[0] != '\0',
          "mapper unknown reject bit fails closed with invariant bucket");

    ctx.known = 0u;
    rc = nvmtl_g2_shape_reject_to_fb(NVMTL_G2_SHAPE_REJECT_COLOR_FORMAT, &ctx, &fb, err, sizeof err);
    CHECK(rc == NVMTL_G2_SHAPE_FB_MAP_ERR_MISSING_CONTEXT &&
          (fb & NVMTL_G2_FB_INVARIANT_REJECT) != 0ull && (fb & NVMTL_G2_FB_UNSUPPORTED_FORMAT) != 0ull,
          "mapper missing resolve/MSAA context fails closed with safe buckets");

    ctx.known = NVMTL_G2_SHAPE_FB_CTX_REQUIRED;
    ctx.color_resolve_mask = 0x10u;
    rc = nvmtl_g2_shape_reject_to_fb(NVMTL_G2_SHAPE_REJECT_MSAA_UNSUPPORTED, &ctx, &fb, err, sizeof err);
    CHECK(rc == NVMTL_G2_SHAPE_FB_MAP_ERR_MALFORMED_CONTEXT &&
          (fb & NVMTL_G2_FB_INVARIANT_REJECT) != 0ull,
          "mapper malformed context fails closed with invariant bucket");
}

/* ---- Test driver ----------------------------------------------------------------------------------------------- */

static void configure_active(void)
{
    nvmtl_g2_runtime_configure(T_PROG, "native", T_PROG, NULL, "1", NULL, 1);
    CHECK(nvmtl_g2_runtime_enabled() == 1, "G2 opt-in gate active for CPU fixtures");
}

int main(void)
{
    configure_active();
    test_scene_direct_triangle_depth();
    test_scene_indexed_vdesc();
    test_scene_pipeline_and_state_switch();
    test_scene_stencil_split();
    test_scene_textured_shape();
    test_msaa_resolve_gates();
    test_later_draw_shape_failure_and_nulls();
    test_mapper_fail_closed_contexts();
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    printf("Item315 stage 3C runtime: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
