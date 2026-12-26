/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: MIT
 *
 * test_item309_g2_runtime_differential.c - Item 309 stage 3B CPU-only
 * differential parity between the production runtime adapter and the existing
 * capture -> Graphics ABI v2 compile hook -> nvmtl_g2_runtime_encode_pass_ib()
 * CPU path (mock compiler hook + mock submit IO; zero GPU submissions).
 *
 * Every scene is built from the same captured nvmtl_g2_runtime_pipeline,
 * depth/stencil state, depth attachment and compiled VS/PS metadata:
 *   - accepted scenes must be accepted by both paths and emit matching G2
 *     register values (write mask, blend, shader resources/metadata, raster,
 *     depth/stencil);
 *   - invalid/unsupported scenes (4x MSAA, dual-source blend, combined
 *     depth/stencil, malformed capture) must fail closed in both paths, with
 *     zero adapter backend callbacks on the adapter side.
 *
 * Strictly offline CPU-only: no GPU, Metal framework, Vulkan, SPIR-V, LLVM,
 * RADV, translator, IOKit or live-state calls.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_g2_runtime_adapter.h"
#include "nvmtl_g2_shape_fb_map.h"
#include "nvmtl_native_render_g2_runtime.h"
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

/* ---- Runtime mock compiler hook + mock submit IO ----------------------------------------------------------------- */

typedef struct {
    const fixture *f;
    int vs_calls;
    int ps_calls;
} hook_ctx;

static int runtime_mock_compile(const char *air, uint32_t stage, int allow_textures,
                                nvmtl_g1_runtime_compiled_shader *out, void *vctx)
{
    (void)air;
    (void)allow_textures;
    hook_ctx *ctx = (hook_ctx *)vctx;
    if (!ctx || !ctx->f || !out) return -1;
    const nvmtl_g1_runtime_compiled_shader *src = &ctx->f->ps;
    if (stage == NULLARC_AIR_NIR_STAGE_VERTEX) {
        src = &ctx->f->vs;
        ctx->vs_calls++;
    } else if (stage == NULLARC_AIR_NIR_STAGE_FRAGMENT) {
        ctx->ps_calls++;
    } else {
        return -1;
    }
    *out = *src;
    out->isa = NULL;
    const uint32_t n_dw = (stage == NULLARC_AIR_NIR_STAGE_VERTEX) ? 3u : 2u;
    out->isa = (uint8_t *)calloc(n_dw, 4u);
    if (!out->isa) return -1;
    uint32_t *dw = (uint32_t *)(void *)out->isa;
    if (stage == NULLARC_AIR_NIR_STAGE_VERTEX) {
        dw[0] = NVMTL_G1_NGG_VS_SGPR_PREFIX_DW0;
        dw[1] = 0xD3D10000u;
        dw[2] = NVMTL_GFX11_S_ENDPGM;
    } else {
        dw[0] = 0xD3D10000u;
        dw[1] = NVMTL_GFX11_S_ENDPGM;
    }
    out->isa_bytes = n_dw * 4u;
    return 0;
}

typedef struct {
    int reg_calls;
    int scratch_calls;
    uint64_t next_isa_va;
} mock_io;

static int mock_register_isa(void *ctx, const uint32_t *isa, uint32_t dwords, uint64_t *out_va)
{
    mock_io *m = (mock_io *)ctx;
    if (!m || !isa || dwords == 0u || !out_va) return -1;
    m->reg_calls++;
    *out_va = m->next_isa_va;
    m->next_isa_va += 0x10000ull;
    return 0;
}

static int mock_alloc_scratch(void *ctx, uint32_t bpw, uint32_t waves,
                              uint64_t *out_va, uint32_t *out_bytes)
{
    mock_io *m = (mock_io *)ctx;
    if (!m || !out_va || !out_bytes || waves == 0u) return -1;
    m->scratch_calls++;
    const uint64_t need = (uint64_t)bpw * (uint64_t)waves;
    if (need > 0x7FFFFFFFull) return -1;
    *out_va = 0x000100800000ull;
    *out_bytes = (uint32_t)need;
    return 0;
}

static uint32_t bpp_for_mtl(uint32_t fmt)
{
    switch (fmt) {
    case NVMTL_G2_MTL_PIXEL_FORMAT_R8_UNORM: return 1u;
    case NVMTL_G2_MTL_PIXEL_FORMAT_RG8_UNORM: return 2u;
    case NVMTL_G2_MTL_PIXEL_FORMAT_RGBA16_FLOAT: return 8u;
    case NVMTL_G2_MTL_PIXEL_FORMAT_RGBA32_FLOAT: return 16u;
    default: return 4u;
    }
}

typedef struct {
    /* Bits i (0..3): active color target i requests resolve via has_resolve
     * texture or MULTISAMPLE_RESOLVE store action (color_store_only selects the
     * store-action form without a resolve texture). */
    uint32_t color_resolve_mask;
    int      color_store_only;
    uint32_t color_sample_count; /* 0 => 1 */
    int      depth_resolve;      /* depth target has_resolve = 1 */
} runtime_opts;

/* Build a real capture from the same producer structs and run the existing
 * runtime capture -> compile-hook -> encode_pass_ib CPU path. */
static int runtime_encode_fixture_ex(const fixture *f, const runtime_opts *opts,
                                     uint32_t *ib, size_t ib_cap_dw,
                                     size_t *out_ndw, uint64_t *out_fail)
{
    if (out_ndw) *out_ndw = 0u;
    if (out_fail) *out_fail = 0u;
    nvmtl_g2_runtime_configure("nvmtl_g2_test", "native", "nvmtl_g2_test",
                               NULL, "1", NULL, 1);
    hook_ctx hc = { f, 0, 0 };
    nvmtl_g2_runtime_set_graphics_compiler_hook(runtime_mock_compile, &hc);
    nvmtl_g2_runtime_capture *cap = nvmtl_g2_runtime_capture_create();
    if (!cap) return -1;

    const uint32_t n_color = f->pd.color_attachment_count;
    nvmtl_g2_runtime_capture_set_pass_info(cap, n_color,
                                           f->in.declares_depth_attachment ? 1 : 0,
                                           f->in.declares_stencil_attachment ? 1 : 0,
                                           0, 64u, 64u, 1u, 0, 0);
    for (uint32_t i = 0u; i < n_color && i < NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS; i++) {
        nvmtl_g2_runtime_color_attachment ca;
        memset(&ca, 0, sizeof ca);
        const uint32_t fmt = f->pd.color_pixel_format[i];
        const uint32_t bpp = bpp_for_mtl(fmt);
        ca.gpu_va = 0xFFFF800000200000ull + (uint64_t)i * 0x40000ull;
        ca.vmid_a_va = 0x000100200000ull + (uint64_t)i * 0x40000ull;
        ca.native_buf = (void *)(uintptr_t)(0x44444444u + i);
        ca.native_buf_va = ca.gpu_va;
        ca.native_buf_size = 0x40000ull;
        ca.width = 64u;
        ca.height = 64u;
        ca.pitch_bytes = (64u * bpp + 255u) & ~255u;
        ca.format = fmt;
        ca.sample_count = (opts && opts->color_sample_count) ? opts->color_sample_count : 1u;
        ca.load_action = NVMTL_G2_MTL_LOAD_DONT_CARE;
        ca.store_action = NVMTL_G2_MTL_STORE_STORE;
        if (opts && (opts->color_resolve_mask & (1u << i)) != 0u) {
            if (opts->color_store_only) {
                ca.store_action = NVMTL_G2_MTL_STORE_MULTISAMPLE_RESOLVE;
                ca.has_resolve = 0;
            } else {
                ca.has_resolve = 1;
            }
        }
        nvmtl_g2_runtime_capture_set_color_attachment(cap, i, &ca);
    }
    if (f->da.present) {
        nvmtl_g2_runtime_depth_attachment da;
        memset(&da, 0, sizeof da);
        da.present = 1;
        da.z_gpu_va = 0xFFFF800000800000ull;
        da.z_vmid_a_va = 0x000100800000ull;
        da.z_native_buf = (void *)(uintptr_t)0x55555555u;
        da.z_native_buf_va = da.z_gpu_va;
        da.z_native_buf_size = 0x40000ull;
        const int stencil_needed = f->da.stencil_separate ||
                                   f->da.stencil_format != 0u ||
                                   f->da.format == NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8;
        if (stencil_needed) {
            da.stencil_gpu_va = 0xFFFF800000900000ull;
            da.stencil_vmid_a_va = 0x000100900000ull;
            da.stencil_native_buf = (void *)(uintptr_t)0x55555556u;
            da.stencil_native_buf_va = da.stencil_gpu_va;
            da.stencil_native_buf_size = 0x10000ull;
        }
        da.stencil_separate = f->da.stencil_separate;
        da.format = f->da.format;
        da.stencil_format = f->da.stencil_format;
        da.width = 64u;
        da.height = 64u;
        da.sample_count = 1u;
        da.load_action = NVMTL_G2_MTL_LOAD_DONT_CARE;
        da.store_action = NVMTL_G2_MTL_STORE_DONT_CARE;
        da.stencil_load_action = NVMTL_G2_MTL_LOAD_DONT_CARE;
        da.stencil_store_action = NVMTL_G2_MTL_STORE_DONT_CARE;
        da.clear_depth = 1.0f;
        if (opts && opts->depth_resolve) da.has_resolve = 1;
        nvmtl_g2_runtime_capture_set_depth_attachment(cap, &da);
    }
    nvmtl_g2_runtime_pipeline pd = f->pd;
    nvmtl_g2_runtime_capture_set_pipeline(cap, &pd, "vs_air", "ps_air");
    nvmtl_g2_runtime_capture_set_depth_stencil(cap, &f->ds);
    nvmtl_g2_runtime_capture_set_cull_mode(cap, f->in.cull_mode);
    nvmtl_g2_runtime_capture_set_front_facing_winding(cap, f->in.front_face_winding);
    nvmtl_g2_runtime_capture_set_line_fill(cap, f->in.line_fill);
    nvmtl_g2_runtime_capture_set_depth_bias(cap, f->in.depth_bias);
    nvmtl_g2_runtime_capture_set_depth_clip_mode(cap, f->in.depth_clip_mode);

    /* Bind VS slots required by the sparse AIR binding map and vertex descriptor. */
    const uint32_t vs_unused = f->vs.has_binding_map ? f->vs.buffer_unused_mask : 0u;
    for (uint32_t b = 0u; b < f->vs.n_buffers && b < NVMTL_G2_MAX_BUFFER_SLOTS; b++) {
        if ((vs_unused & (1u << b)) != 0u) continue;
        const uint32_t mi = f->vs.has_binding_map ? f->vs.buffer_binding[b] : b;
        nvmtl_g2_runtime_capture_set_vertex_buffer(
            cap, mi, 0xFFFF800000300000ull + (uint64_t)mi * 0x10000ull,
            0x000100300000ull + (uint64_t)mi * 0x10000ull,
            (void *)(uintptr_t)(0x11111111u + mi), 0x10000ull, 0ull, 16u);
    }
    if (f->pd.has_vertex_descriptor || f->pd.vertex_attr_count > 0u) {
        for (uint32_t m = 0u; m < NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS; m++) {
            if (!f->pd.vertex_layouts[m].present) continue;
            const uint32_t stride = f->pd.vertex_layouts[m].stride_dynamic
                                        ? 16u : f->pd.vertex_layouts[m].stride_bytes;
            nvmtl_g2_runtime_capture_set_vertex_buffer(
                cap, m, 0xFFFF800000300000ull + (uint64_t)m * 0x10000ull,
                0x000100300000ull + (uint64_t)m * 0x10000ull,
                (void *)(uintptr_t)(0x11111111u + m), 0x10000ull, 0ull, stride);
        }
    }
    const uint32_t ps_unused = f->ps.has_binding_map ? f->ps.buffer_unused_mask : 0u;
    for (uint32_t b = 0u; b < f->ps.n_buffers && b < NVMTL_G2_MAX_BUFFER_SLOTS; b++) {
        if ((ps_unused & (1u << b)) != 0u) continue;
        const uint32_t mi = f->ps.has_binding_map ? f->ps.buffer_binding[b] : b;
        nvmtl_g2_runtime_capture_set_fragment_buffer(
            cap, mi, 0xFFFF800000500000ull + (uint64_t)mi * 0x10000ull,
            0x000100500000ull + (uint64_t)mi * 0x10000ull,
            (void *)(uintptr_t)(0x22222222u + mi), 0x10000ull, 0ull);
    }

    uint8_t set0[512];
    memset(set0, 0, sizeof set0);
    if (f->ps.has_textures) {
        nvmtl_g1_surface_desc tex;
        memset(&tex, 0, sizeof tex);
        tex.surface_id = 9u;
        tex.vmid_b_va = 0xFFFF800000400000ull;
        tex.vmid_a_va = 0x000100400000ull;
        tex.width = 64u;
        tex.height = 64u;
        tex.row_pitch_bytes = 256u;
        tex.alloc_bytes = 16384ull;
        tex.mip_count = 1u;
        tex.array_length = 1u;
        tex.sample_count = 1u;
        tex.format = NVMTL_G1_FMT_BGRA8_UNORM;
        tex.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
        tex.tex_type = NVMTL_G1_TEX_2D;
        tex.last_owner = NVMTL_G1_OWNER_NATIVE;
        nvmtl_g2_runtime_capture_set_frag_texture(cap, 0u, &tex);
        nvmtl_g1_sampler_desc samp;
        memset(&samp, 0, sizeof samp);
        samp.min_filter = NVMTL_G1_FILTER_LINEAR;
        samp.mag_filter = NVMTL_G1_FILTER_LINEAR;
        samp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
        samp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
        samp.max_anisotropy = 1u;
        nvmtl_g2_runtime_capture_set_frag_sampler(cap, 0u, &samp);
    }

    nvmtl_g2_runtime_draw_desc dd;
    memset(&dd, 0, sizeof dd);
    dd.mtl_prim_type = NVMTL_G2_MTL_PRIM_TRIANGLE;
    dd.instance_count = 1u;
    dd.vertex_count = 3u;
    nvmtl_g2_runtime_capture_record_draw(cap, &dd);
    nvmtl_g2_runtime_capture_end(cap);

    mock_io mio;
    memset(&mio, 0, sizeof mio);
    mio.next_isa_va = 0x000100010000ull;
    nvmtl_g2_runtime_submit_io io;
    memset(&io, 0, sizeof io);
    io.register_isa = mock_register_isa;
    io.alloc_scratch = mock_alloc_scratch;
    io.ctx = &mio;
    io.attr_ring_va = 0xFFFF800000100000ull;
    io.attr_ring_bytes = NVMTL_G2_ATTR_RING_DEFAULT_BYTES;
    if (f->ps.has_textures) {
        io.set0_va = 0xFFFF800000600000ull;
        io.set0_cpu_buf = set0;
        io.set0_cap = sizeof set0;
    }

    nvmtl_g2_runtime_submit_result res;
    memset(&res, 0, sizeof res);
    uint64_t fail = 0ull;
    size_t ndw = 0u;
    const int rc = nvmtl_g2_runtime_encode_pass_ib(cap, &io, ib, ib_cap_dw, &ndw, &res, &fail);
    if (out_ndw) *out_ndw = ndw;
    if (out_fail) *out_fail = fail;
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    nvmtl_g2_runtime_capture_destroy(cap);
    return rc;
}

static int runtime_encode_fixture(const fixture *f, uint32_t *ib, size_t ib_cap_dw,
                                  size_t *out_ndw, uint64_t *out_fail)
{
    return runtime_encode_fixture_ex(f, NULL, ib, ib_cap_dw, out_ndw, out_fail);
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

static void accepted_case(fixture *f, const char *label)
{
    nvmtl_g2_committed_shape committed;
    nvmtl_g2_pipeline_shape shape;
    char err[160];
    const int arc = nvmtl_g2_runtime_adapter_build_and_commit(&f->in, &committed, &shape,
                                                               err, sizeof err);
    CHECK(arc == NVMTL_G2_BACKEND_OK, "%s: adapter rejected (%s)", label, err);
    {
        nvmtl_g2_shape_fb_context c;
        memset(&c, 0, sizeof c);
        c.known = NVMTL_G2_SHAPE_FB_CTX_REQUIRED;
        c.sample_count = f->pd.sample_count;
        uint64_t mapped = 0xDEADBEEFull;
        char merr[160];
        const int mst = nvmtl_g2_shape_reject_to_fb(shape.reject_mask, &c, &mapped,
                                                    merr, sizeof merr);
        CHECK(mst == NVMTL_G2_SHAPE_FB_MAP_OK && mapped == NVMTL_G2_FB_NONE,
              "%s: accepted shape maps to FB none (st=%d fb=0x%llx %s)", label, mst,
              (unsigned long long)mapped, merr);
    }

    uint32_t *ib = (uint32_t *)calloc(NVMTL_G2_RUNTIME_MAX_IB_DWORDS, sizeof(uint32_t));
    CHECK(ib != NULL, "%s: ib alloc", label);
    if (!ib) return;
    size_t ndw = 0u;
    uint64_t fail = 0ull;
    const int rrc = runtime_encode_fixture(f, ib, NVMTL_G2_RUNTIME_MAX_IB_DWORDS, &ndw, &fail);
    if (rrc != 0)
        fprintf(stderr, "FAIL runtime [%s]: %s\n", label, nvmtl_g2_runtime_last_error());
    CHECK(rrc == 0 && ndw > 0u, "%s: runtime encode accepted (rc=%d fail=0x%llx %s)",
          label, rrc, (unsigned long long)fail, nvmtl_g2_runtime_last_error());
    if (rrc == 0 && ndw > 0u) {
        uint32_t exp_mask = 0u;
        for (uint32_t i = 0u; i < shape.color_target_count; i++)
            exp_mask |= (shape.color[i].write_mask & 0xFu) << (i * 4u);
        uint32_t v = 0u;
        CHECK(find_reg(ib, ndw, 0u, NVMTL_R_028238_CB_TARGET_MASK, &v) == 0 && v == exp_mask,
              "%s: runtime CB_TARGET_MASK=0x%x expected 0x%x", label, v, exp_mask);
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
            CHECK(nvmtl_g2_encode_blend_state(&bs, &cb, &sx) == NVMTL_G2_OK &&
                  find_reg(ib, ndw, 0u, NVMTL_G2_CB_BLEND_CONTROL(i), &v) == 0 && v == cb,
                  "%s: runtime CB_BLEND%u_CONTROL parity", label, i);
        }
        CHECK(find_reg(ib, ndw, 1u, NVMTL_R_00B228_SPI_SHADER_PGM_RSRC1_GS, &v) == 0 &&
              v == shape.vs.rsrc1, "%s: runtime VS RSRC1 parity", label);
        CHECK(find_reg(ib, ndw, 1u, NVMTL_R_00B22C_SPI_SHADER_PGM_RSRC2_GS, &v) == 0 &&
              v == shape.vs.rsrc2, "%s: runtime VS RSRC2 parity", label);
        CHECK(find_reg(ib, ndw, 1u, NVMTL_R_00B21C_SPI_SHADER_PGM_RSRC3_GS, &v) == 0 &&
              v == shape.vs.rsrc3, "%s: runtime VS RSRC3 parity", label);
        CHECK(find_reg(ib, ndw, 1u, NVMTL_R_00B204_SPI_SHADER_PGM_RSRC4_GS, &v) == 0 &&
              v == shape.vs.rsrc4, "%s: runtime VS RSRC4 parity", label);
        CHECK(find_reg(ib, ndw, 1u, NVMTL_R_00B028_SPI_SHADER_PGM_RSRC1_PS, &v) == 0 &&
              v == shape.ps.rsrc1, "%s: runtime PS RSRC1 parity", label);
        CHECK(find_reg(ib, ndw, 1u, NVMTL_R_00B02C_SPI_SHADER_PGM_RSRC2_PS, &v) == 0 &&
              v == shape.ps.rsrc2, "%s: runtime PS RSRC2 parity", label);
        CHECK(find_reg(ib, ndw, 0u, NVMTL_R_02870C_SPI_SHADER_POS_FORMAT, &v) == 0 &&
              v == shape.vs.spi_shader_pos_format, "%s: runtime POS_FORMAT parity", label);
        CHECK(find_reg(ib, ndw, 0u, NVMTL_R_0286CC_SPI_PS_INPUT_ENA, &v) == 0 &&
              v == shape.ps.spi_ps_input_ena, "%s: runtime PS INPUT_ENA parity", label);
        CHECK(find_reg(ib, ndw, 0u, NVMTL_R_0286E0_SPI_BARYC_CNTL, &v) == 0 &&
              v == shape.ps.spi_baryc_cntl, "%s: runtime BARYC parity", label);
        CHECK(find_reg(ib, ndw, 0u, NVMTL_R_028714_SPI_SHADER_COL_FORMAT, &v) == 0 &&
              v == shape.ps.spi_shader_col_format, "%s: runtime COL_FORMAT parity", label);
        CHECK(find_reg(ib, ndw, 0u, NVMTL_R_02823C_CB_SHADER_MASK, &v) == 0 &&
              v == shape.ps.cb_shader_mask, "%s: runtime CB_SHADER_MASK parity", label);
        CHECK(find_reg(ib, ndw, 0u, NVMTL_R_02880C_DB_SHADER_CONTROL, &v) == 0 &&
              v == shape.ps.db_shader_control, "%s: runtime DB_SHADER_CONTROL parity", label);
        const uint32_t exp_sc = NVMTL_G2_S_028814_CULL_FRONT(shape.cull_mode == NVMTL_G2_SHAPE_CULL_FRONT) |
                                NVMTL_G2_S_028814_CULL_BACK(shape.cull_mode == NVMTL_G2_SHAPE_CULL_BACK) |
                                NVMTL_G2_S_028814_FACE(shape.front_face) |
                                NVMTL_G2_S_028814_POLY_MODE(shape.line_fill ? NVMTL_G2_V_028814_X_DUAL_MODE
                                                                             : NVMTL_G2_V_028814_X_DISABLE_POLY_MODE) |
                                NVMTL_G2_S_028814_POLYMODE_FRONT_PTYPE(shape.line_fill ? NVMTL_G2_V_028814_X_DRAW_LINES
                                                                                        : NVMTL_G2_V_028814_X_DRAW_TRIANGLES) |
                                NVMTL_G2_S_028814_POLYMODE_BACK_PTYPE(shape.line_fill ? NVMTL_G2_V_028814_X_DRAW_LINES
                                                                                       : NVMTL_G2_V_028814_X_DRAW_TRIANGLES) |
                                NVMTL_G2_S_028814_KEEP_TOGETHER_ENABLE(shape.line_fill ? 1u : 0u);
        CHECK(find_reg(ib, ndw, 0u, NVMTL_R_028814_PA_SU_SC_MODE_CNTL, &v) == 0 && v == exp_sc,
              "%s: runtime PA_SU_SC_MODE_CNTL parity", label);
        if (shape.depth.depth_format == NVMTL_G2_SHAPE_DEPTH_FMT_NONE) {
            CHECK(find_reg(ib, ndw, 0u, NVMTL_R_028040_DB_Z_INFO, &v) == 0 && v == 0u,
                  "%s: runtime color-only DB_Z_INFO=0", label);
        } else {
            const uint32_t zfmt = (shape.depth.depth_format == NVMTL_G2_SHAPE_DEPTH_FMT_D16)
                                      ? NVMTL_G2_V_028040_Z_16 : NVMTL_G2_V_028040_Z_32_FLOAT;
            const uint32_t exp_z = NVMTL_G2_S_028040_FORMAT(zfmt) |
                                   NVMTL_G2_S_028040_SW_MODE(24u) |
                                   NVMTL_G2_S_028040_ITERATE_256(1u);
            CHECK(find_reg(ib, ndw, 0u, NVMTL_R_028040_DB_Z_INFO, &v) == 0 && v == exp_z,
                  "%s: runtime DB_Z_INFO=0x%x expected 0x%x", label, v, exp_z);
            const uint32_t sf_cmp = shape.depth.stencil_test_enable ? shape.depth.front.compare_op : 0u;
            const uint32_t sb_cmp = shape.depth.stencil_test_enable ? shape.depth.back.compare_op : 0u;
            const uint32_t exp_dc = NVMTL_G2_S_028800_STENCIL_ENABLE(shape.depth.stencil_test_enable) |
                                    NVMTL_G2_S_028800_Z_ENABLE(shape.depth.depth_test_enable) |
                                    NVMTL_G2_S_028800_Z_WRITE_ENABLE(shape.depth.depth_write_enable) |
                                    NVMTL_G2_S_028800_ZFUNC(shape.depth.depth_compare_op) |
                                    NVMTL_G2_S_028800_BACKFACE_ENABLE(shape.depth.backface_stencil_enable) |
                                    NVMTL_G2_S_028800_STENCILFUNC(sf_cmp) |
                                    NVMTL_G2_S_028800_STENCILFUNC_BF(sb_cmp);
            CHECK(find_reg(ib, ndw, 0u, NVMTL_R_028800_DB_DEPTH_CONTROL, &v) == 0 && v == exp_dc,
                  "%s: runtime DB_DEPTH_CONTROL=0x%x expected 0x%x", label, v, exp_dc);
            if (shape.depth.stencil_test_enable) {
                const uint32_t exp_st =
                    NVMTL_G2_S_02842C_STENCILFAIL(shape.depth.front.fail_op) |
                    NVMTL_G2_S_02842C_STENCILZPASS(shape.depth.front.pass_op) |
                    NVMTL_G2_S_02842C_STENCILZFAIL(shape.depth.front.depth_fail_op) |
                    NVMTL_G2_S_02842C_STENCILFAIL_BF(shape.depth.back.fail_op) |
                    NVMTL_G2_S_02842C_STENCILZPASS_BF(shape.depth.back.pass_op) |
                    NVMTL_G2_S_02842C_STENCILZFAIL_BF(shape.depth.back.depth_fail_op);
                CHECK(find_reg(ib, ndw, 0u, NVMTL_R_02842C_DB_STENCIL_CONTROL, &v) == 0 && v == exp_st,
                      "%s: runtime DB_STENCIL_CONTROL parity", label);
            }
        }
    }
    free(ib);
}

static nvmtl_g2_shape_fb_context context_for(const fixture *f, const runtime_opts *opts)
{
    nvmtl_g2_shape_fb_context c;
    memset(&c, 0, sizeof c);
    c.known = NVMTL_G2_SHAPE_FB_CTX_REQUIRED;
    c.sample_count = f->pd.sample_count;
    c.color_resolve_mask = opts ? opts->color_resolve_mask : 0u;
    c.depth_resolve_requested = (opts && opts->depth_resolve) ? 1u : 0u;
    return c;
}

/* Differential legacy-decision check: adapter shape reject mask (or eligible
 * mask 0 for context-only resolve rejections) mapped through the pure-C mapper
 * must equal the real legacy runtime preflight failure bucket. */
static void legacy_case(fixture *f, const runtime_opts *opts, int expect_shape_reject,
                        uint64_t expect_fail, const char *label)
{
    nvmtl_g2_committed_shape committed;
    nvmtl_g2_pipeline_shape shape;
    char err[160];
    const int arc = nvmtl_g2_runtime_adapter_build_and_commit(&f->in, &committed, &shape,
                                                               err, sizeof err);
    if (expect_shape_reject) {
        CHECK(arc == NVMTL_G2_BACKEND_ERR_REJECTED, "%s: adapter should reject (rc=%d %s)",
              label, arc, err);
        CHECK(committed.valid == 0u && committed.callback_calls == 0u &&
              committed.commit_count == 0u, "%s: adapter zero callbacks", label);
        CHECK(shape.eligible == 0u && shape.reject_mask != 0u, "%s: adapter diagnostics", label);
    } else {
        CHECK(arc == NVMTL_G2_BACKEND_OK && shape.reject_mask == 0u,
              "%s: adapter should accept eligible shape (rc=%d %s)", label, arc, err);
    }

    const nvmtl_g2_shape_fb_context ctx = context_for(f, opts);
    uint64_t mapped = 0xDEADBEEFull;
    char merr[160];
    merr[0] = 'x';
    const uint32_t reject_mask = expect_shape_reject ? shape.reject_mask : 0u;
    const int mst = nvmtl_g2_shape_reject_to_fb(reject_mask, &ctx, &mapped,
                                                merr, sizeof merr);
    CHECK(mst == NVMTL_G2_SHAPE_FB_MAP_OK, "%s: mapper status=%d (%s)",
          label, mst, merr);
    CHECK(mapped == expect_fail, "%s: mapped fb=0x%llx expected legacy=0x%llx",
          label, (unsigned long long)mapped, (unsigned long long)expect_fail);

    uint32_t *ib = (uint32_t *)calloc(NVMTL_G2_RUNTIME_MAX_IB_DWORDS, sizeof(uint32_t));
    if (!ib) return;
    size_t ndw = 0u;
    uint64_t fail = 0ull;
    const int rrc = runtime_encode_fixture_ex(f, opts, ib, NVMTL_G2_RUNTIME_MAX_IB_DWORDS,
                                              &ndw, &fail);
    if (expect_fail == 0ull) {
        CHECK(rrc == 0 && ndw > 0u && fail == 0ull,
              "%s: parity case runtime accepted (rc=%d fail=0x%llx %s)", label, rrc,
              (unsigned long long)fail, nvmtl_g2_runtime_last_error());
    } else {
        CHECK(rrc != 0 && fail == expect_fail,
              "%s: runtime legacy fail=0x%llx expected=0x%llx (rc=%d %s)", label,
              (unsigned long long)fail, (unsigned long long)expect_fail, rrc,
              nvmtl_g2_runtime_last_error());
    }
    free(ib);
}

static void rejected_case(fixture *f, uint64_t expect_fail, const char *label)
{
    legacy_case(f, NULL, 1, expect_fail, label);
}

static void test_runtime_differential(void)
{
    fixture f;

    fixture_default(&f);
    accepted_case(&f, "runtime stage3 BGRA8 color-only");

    fixture_default(&f);
    f.da.present = 1;
    f.da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    f.in.declares_depth_attachment = 1u;
    f.in.depth_clip_mode = NVMTL_G2_MTL_CLIP_CLAMP;
    fixture_refresh(&f);
    f.ds.depth_write_enable = 1u;
    f.ds.depth_compare_function = NVMTL_G2_MTL_CMP_LESS;
    accepted_case(&f, "runtime D32F LESS clamp");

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
    f.ds.front_pass = NVMTL_G2_MTL_STENCIL_REPLACE;
    f.ds.front_reference = 5u;
    f.ds.back_compare = NVMTL_G2_MTL_CMP_GREATER;
    f.ds.back_fail = NVMTL_G2_MTL_STENCIL_INVERT;
    f.ds.back_pass = NVMTL_G2_MTL_STENCIL_DECR_WRAP;
    f.ds.back_reference = 9u;
    accepted_case(&f, "runtime D32F_S8 stencil");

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
    accepted_case(&f, "runtime MRT2 blends");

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
    accepted_case(&f, "runtime MRT4 line fill");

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
    accepted_case(&f, "runtime sparse vertex descriptor");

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
    accepted_case(&f, "runtime textured PS");

    /* Invalid/unsupported parity. */
    fixture_default(&f);
    f.pd.sample_count = 4u;
    rejected_case(&f, NVMTL_G2_FB_UNSUPPORTED_MSAA, "runtime 4x MSAA");

    fixture_default(&f);
    f.pd.color_blending_enabled[0] = 1u;
    f.pd.color_rgb_op[0] = NVMTL_G2_MTL_BLEND_OP_ADD;
    f.pd.color_alpha_op[0] = NVMTL_G2_MTL_BLEND_OP_ADD;
    f.pd.color_src_rgb[0] = NVMTL_G2_MTL_BLEND_SOURCE1_COLOR;
    f.pd.color_dst_rgb[0] = NVMTL_G2_MTL_BLEND_ONE;
    f.pd.color_src_alpha[0] = NVMTL_G2_MTL_BLEND_ONE;
    f.pd.color_dst_alpha[0] = NVMTL_G2_MTL_BLEND_ONE;
    rejected_case(&f, NVMTL_G2_FB_UNSUPPORTED_STATE, "runtime dual-source blend");

    fixture_default(&f);
    f.da.present = 1;
    f.da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8;
    f.da.stencil_format = 0u;
    f.da.stencil_separate = 0;
    f.in.declares_depth_attachment = 1u;
    fixture_refresh(&f);
    rejected_case(&f, NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR, "runtime unsplit combined depth/stencil");

    fixture_default(&f);
    f.in.depth_bias = 1;
    rejected_case(&f, NVMTL_G2_FB_UNSUPPORTED_STATE, "runtime depth bias");

    /* ---- Legacy resolve/MSAA and 4x decision differential matrix ---- */
    {
        runtime_opts opts;
        memset(&opts, 0, sizeof opts);
        fixture_default(&f);
        f.pd.sample_count = 4u;
        opts.color_sample_count = 4u;
        legacy_case(&f, &opts, 1, NVMTL_G2_FB_UNSUPPORTED_MSAA,
                    "legacy valid 4x MSAA no resolve");
    }
    {
        runtime_opts opts;
        memset(&opts, 0, sizeof opts);
        fixture_default(&f);
        f.pd.sample_count = 4u;
        opts.color_sample_count = 4u;
        opts.color_resolve_mask = 1u;
        legacy_case(&f, &opts, 1, NVMTL_G2_FB_UNSUPPORTED_RESOLVE,
                    "legacy valid 4x MSAA resolve texture");
    }
    {
        runtime_opts opts;
        memset(&opts, 0, sizeof opts);
        fixture_default(&f);
        f.pd.sample_count = 4u;
        opts.color_sample_count = 4u;
        opts.color_resolve_mask = 1u;
        opts.color_store_only = 1;
        legacy_case(&f, &opts, 1, NVMTL_G2_FB_UNSUPPORTED_RESOLVE,
                    "legacy valid 4x MSAA resolve store action");
    }
    {
        runtime_opts opts;
        memset(&opts, 0, sizeof opts);
        fixture_default(&f);
        f.pd.sample_count = 4u;
        opts.color_sample_count = 1u; /* mismatched attachment sample count */
        legacy_case(&f, &opts, 1, NVMTL_G2_FB_UNSUPPORTED_MSAA,
                    "legacy invalid 4x color sample mismatch");
    }
    {
        runtime_opts opts;
        memset(&opts, 0, sizeof opts);
        fixture_default(&f);
        f.pd.sample_count = 4u;
        f.da.present = 1;
        f.da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH16_UNORM;
        f.in.declares_depth_attachment = 1u;
        fixture_refresh(&f);
        opts.color_sample_count = 4u;
        legacy_case(&f, &opts, 1, NVMTL_G2_FB_UNSUPPORTED_MSAA,
                    "legacy invalid 4x unsupported depth format");
    }
    {
        runtime_opts opts;
        memset(&opts, 0, sizeof opts);
        fixture_default(&f);
        f.pd.sample_count = 4u;
        f.pd.has_fbfetch = 1;
        opts.color_sample_count = 4u;
        legacy_case(&f, &opts, 1, NVMTL_G2_FB_UNSUPPORTED_STATE,
                    "legacy invalid 4x fbfetch capture latch");
    }
    {
        runtime_opts opts;
        memset(&opts, 0, sizeof opts);
        fixture_default(&f);
        f.pd.sample_count = 4u;
        f.pd.has_fbfetch = 1;
        opts.color_sample_count = 4u;
        opts.color_resolve_mask = 1u;
        legacy_case(&f, &opts, 1, NVMTL_G2_FB_UNSUPPORTED_STATE,
                    "legacy invalid 4x fbfetch+resolve capture latch");
    }
    {
        runtime_opts opts;
        memset(&opts, 0, sizeof opts);
        fixture_default(&f);
        f.pd.sample_count = 8u;
        opts.color_sample_count = 8u;
        legacy_case(&f, &opts, 1, NVMTL_G2_FB_UNSUPPORTED_MSAA,
                    "legacy 8x MSAA no resolve");
    }
    {
        runtime_opts opts;
        memset(&opts, 0, sizeof opts);
        fixture_default(&f);
        f.pd.sample_count = 8u;
        opts.color_sample_count = 8u;
        opts.color_resolve_mask = 1u;
        legacy_case(&f, &opts, 1, NVMTL_G2_FB_UNSUPPORTED_MSAA,
                    "legacy 8x MSAA resolve capture latch 0x400");
    }
    {
        runtime_opts opts;
        memset(&opts, 0, sizeof opts);
        fixture_default(&f);
        f.pd.sample_count = 2u;
        opts.color_sample_count = 2u;
        opts.color_resolve_mask = 1u;
        legacy_case(&f, &opts, 1, NVMTL_G2_FB_UNSUPPORTED_MSAA,
                    "legacy 2x MSAA resolve capture latch 0x400");
    }
    {
        runtime_opts opts;
        memset(&opts, 0, sizeof opts);
        fixture_default(&f);
        opts.color_resolve_mask = 1u; /* 1x source with resolve texture */
        legacy_case(&f, &opts, 0, NVMTL_G2_FB_UNSUPPORTED_MSAA,
                    "legacy invalid 4x: 1x resolve texture -> 0x400");
    }
    {
        runtime_opts opts;
        memset(&opts, 0, sizeof opts);
        fixture_default(&f);
        opts.color_resolve_mask = 1u;
        opts.color_store_only = 1;
        legacy_case(&f, &opts, 0, NVMTL_G2_FB_UNSUPPORTED_MSAA,
                    "legacy invalid 4x: 1x resolve store action -> 0x400");
    }
    {
        runtime_opts opts;
        memset(&opts, 0, sizeof opts);
        fixture_default(&f);
        f.pd.color_attachment_count = 2u;
        f.pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
        f.pd.color_pixel_format[1] = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
        f.pd.color_write_mask[0] = 0xFu;
        f.pd.color_write_mask[1] = 0xFu;
        shader_ps_stage3_mrt2(&f.ps);
        opts.color_resolve_mask = 2u; /* resolve on RT1 only */
        legacy_case(&f, &opts, 0, NVMTL_G2_FB_UNSUPPORTED_RESOLVE,
                    "legacy 1x MRT1 resolve -> 0x800");
    }
    {
        runtime_opts opts;
        memset(&opts, 0, sizeof opts);
        fixture_default(&f);
        f.da.present = 1;
        f.da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
        f.in.declares_depth_attachment = 1u;
        fixture_refresh(&f);
        opts.depth_resolve = 1;
        legacy_case(&f, &opts, 0, NVMTL_G2_FB_UNSUPPORTED_RESOLVE,
                    "legacy 1x depth resolve -> 0x800");
    }
    {
        runtime_opts opts;
        memset(&opts, 0, sizeof opts);
        fixture_default(&f);
        f.pd.sample_count = 4u;
        f.da.present = 1;
        f.da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
        f.in.declares_depth_attachment = 1u;
        fixture_refresh(&f);
        opts.color_sample_count = 4u;
        opts.depth_resolve = 1;
        legacy_case(&f, &opts, 1, NVMTL_G2_FB_UNSUPPORTED_MSAA,
                    "legacy 4x depth-only resolve still 0x400");
    }
    {
        fixture_default(&f);
        f.pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_BGR10A2_UNORM;
        legacy_case(&f, NULL, 1, NVMTL_G2_FB_UNSUPPORTED_FORMAT,
                    "legacy unsupported color format -> 0x8");
    }
    {
        fixture_default(&f);
        f.pd.color_write_mask[0] = 0u;
        legacy_case(&f, NULL, 1, NVMTL_G2_FB_UNSUPPORTED_STATE,
                    "legacy zero write mask -> 0x10");
    }
    {
        fixture_default(&f);
        f.pd.has_tessellation = 1;
        legacy_case(&f, NULL, 1, NVMTL_G2_FB_UNSUPPORTED_STATE,
                    "legacy tessellation -> 0x10");
    }
    {
        fixture_default(&f);
        f.da.present = 1;
        f.da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH24_UNORM_STENCIL8;
        f.in.declares_depth_attachment = 1u;
        fixture_refresh(&f);
        legacy_case(&f, NULL, 1, NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR,
                    "legacy combined D24S8 -> depth bucket 0x2");
    }
}

int main(void)
{
    test_runtime_differential();
    if (g_failures != 0) {
        fprintf(stderr, "Item309 stage 3B runtime differential: %d checks, %d failures\n",
                g_checks, g_failures);
        return 1;
    }
    printf("Item309 stage 3B runtime differential: %d checks, 0 failures\n", g_checks);
    return 0;
}
