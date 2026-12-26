/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * test_wave17_nm2_g2_coverage.c - Wave 17 W17-NM2 (Item 269) offline pure-C coverage:
 *   1. Core NVMTL_G2_MAX_FRAG_TEXTURES raised 4 -> 8 + NVMTL_G2_MAX_FRAG_SAMPLERS 8: classify,
 *      emit, runtime encode, 16-slot (512B) Set-0 table layout (dense + interleaved binding map),
 *      PS USER_DATA Set-0 BDA, invariant validator pass and tamper rejection, 9th-slot OOB refusal.
 *   2. Additive capture diagnostic sub-reasons (NVMTL_G2_CAP_DIAG_*): every SceneKit-relevant
 *      ineligible_mask latch records its structured reason; log output is gated by
 *      NVMTL_RENDER_G2_LOG=1 (zero output when unset); depth dims mismatch logs exact WxH.
 *   3. FC / GFX_TEX_EXT loader admission vs refusal regression using the Phase 18 AIR fixtures
 *      (opt-in env tokens admit past the gate; default fails closed before dlopen).
 *
 * Strictly offline: zero GPU submissions, zero IOKit/Vulkan/Metal calls.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_air_nir_abi.h"
#include "nvmtl_air_nir_loader.h"
#include "nvmtl_native_render_g2_runtime.h"
#include "nvmtl_pm4_gfx11_render_ext.h"

static int g_pass;
static int g_fail;

#define CHECK(cond, msg)                                                             \
    do {                                                                             \
        if (cond) {                                                                  \
            g_pass++;                                                                \
        } else {                                                                     \
            g_fail++;                                                                \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));        \
        }                                                                            \
    } while (0)

#define T_PROG             "nvmtl_g2_w17_coverage"
#define T_ATTR_RING_VA     0xFFFF800000100000ull
#define T_ATTR_RING_BYTES  NVMTL_G2_ATTR_RING_DEFAULT_BYTES
#define T_VS_ISA_VA        0x0000000100010000ull
#define T_PS_ISA_VA        0x0000000100020000ull
#define T_SCRATCH_VA       0x000100800000ull
#define T_VS_VA            0xFFFF800000300000ull
#define T_VS_VA_A          0x000100300000ull
#define T_PS_VA            0xFFFF800000320000ull
#define T_PS_VA_A          0x000100320000ull
#define T_RT0_VA           0xFFFF800000200000ull
#define T_RT0_VA_A         0x000100200000ull
#define T_SET0_VA          0xFFFF800000500000ull
#define T_D32F_VA          0xFFFF800000800000ull
#define T_NATIVE_RT        ((void *)(uintptr_t)0x44444444u)
#define T_NATIVE_DEPTH     ((void *)(uintptr_t)0x55555555u)
#define T_NATIVE_VB        ((void *)(uintptr_t)0x11111111u)
#define T_NATIVE_FB        ((void *)(uintptr_t)0x22222222u)

/* ---- Mock Compiler Hook & Submit IO ------------------------------------------------------------------------------ */

typedef struct {
    int fail;
    int n_tex;
    int n_samp;
    int n_buffers;
    int binding_map; /* 0 = none, 1 = interleaved tex/samp slots, 2 = textures-then-samplers */
    int calls;
} mock_cc;

typedef struct {
    int register_calls;
    int scratch_calls;
    int submit_calls;
    uint64_t next_isa_va;
    uint32_t *last_ib;
    uint32_t last_ib_dwords;
} mock_io;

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

static void mock_fill_vs(nvmtl_g1_runtime_compiled_shader *s, const mock_cc *c)
{
    const int nb = (c->n_buffers > 0) ? c->n_buffers : 1;
    memset(s, 0, sizeof *s);
    s->wave_size = 32u;
    s->rsrc1 = 0x082C0003u;
    s->rsrc2 = 0x0000000Cu;
    s->rsrc3 = 0x003FFFFFu;
    s->rsrc4 = 0x03800001u;
    s->user_sgprs = (uint32_t)(2 * nb + 4);
    s->num_inputs = 0u;
    s->num_outputs = 1u;
    s->spi_vs_out_config = NVMTL_S_0286C4_VS_EXPORT_COUNT(0u);
    s->spi_shader_pos_format = 4u;
    s->vs_param_exports = 1u;
    s->vs_has_attr_ring = 1u;
    s->attr_ring_sgpr_offset = (uint32_t)(nb * 2);
    s->desc_table_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    s->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    s->n_buffers = (uint32_t)nb;
    s->has_binding_map = 1u;
    for (int b = 0; b < nb && b < (int)NULLARC_AIR_NIR_MAX_BUFFERS; b++)
        s->buffer_binding[b] = (uint32_t)b;
    s->has_textures = 0u;
}

static void mock_fill_ps(nvmtl_g1_runtime_compiled_shader *s, const mock_cc *c)
{
    const int nb = (c->n_buffers > 0) ? c->n_buffers : 1;
    const int has_tex = (c->n_tex > 0) ? 1 : 0;
    memset(s, 0, sizeof *s);
    s->wave_size = 32u;
    s->rsrc1 = 0x002C0001u;
    s->rsrc2 = 0x00000004u;
    s->rsrc3 = 0x007F003Fu;
    s->rsrc4 = 0x00020000u;
    s->user_sgprs = (uint32_t)(2 * nb + (has_tex ? 2 : 0));
    s->spi_ps_input_ena = 0x00000002u;
    s->spi_ps_input_addr = 0x00000002u;
    s->spi_ps_in_control = 0x00008000u;
    s->spi_shader_col_format = 4u;
    s->cb_shader_mask = 0xFu;
    s->spi_baryc_cntl = 0x00020000u;
    s->db_shader_control = 0x00000010u;
    s->has_textures = (uint32_t)has_tex;
    s->n_textures = (uint32_t)c->n_tex;
    s->n_samplers = (uint32_t)c->n_samp;
    s->desc_table_sgpr_offset = has_tex ? (uint32_t)(nb * 2) : NULLARC_AIR_NIR_GFX_SGPR_NONE;
    s->attr_ring_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    s->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    s->n_buffers = (uint32_t)nb;
    s->has_binding_map = 1u;
    for (int b = 0; b < nb && b < (int)NULLARC_AIR_NIR_MAX_BUFFERS; b++)
        s->buffer_binding[b] = (uint32_t)b;
    if (has_tex) {
        s->tex_slot_count = (uint32_t)(c->n_tex + c->n_samp);
        uint32_t k = 0u;
        if (c->binding_map == 1) {
            for (int i = 0; i < c->n_tex || i < c->n_samp; i++) {
                if (i < c->n_tex && k < NVMTL_G1_MAX_TEX_SLOTS) {
                    s->tex_slots[k].kind = NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D;
                    s->tex_slots[k].metal_index = (uint32_t)i;
                    k++;
                }
                if (i < c->n_samp && k < NVMTL_G1_MAX_TEX_SLOTS) {
                    s->tex_slots[k].kind = NVMTL_G1_TEX_SLOT_KIND_SAMPLER;
                    s->tex_slots[k].metal_index = (uint32_t)i;
                    k++;
                }
            }
        } else {
            for (int i = 0; i < c->n_tex && k < NVMTL_G1_MAX_TEX_SLOTS; i++) {
                s->tex_slots[k].kind = NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D;
                s->tex_slots[k].metal_index = (uint32_t)i;
                k++;
            }
            for (int i = 0; i < c->n_samp && k < NVMTL_G1_MAX_TEX_SLOTS; i++) {
                s->tex_slots[k].kind = NVMTL_G1_TEX_SLOT_KIND_SAMPLER;
                s->tex_slots[k].metal_index = (uint32_t)i;
                k++;
            }
        }
    }
}

static int mock_compile(const char *air, uint32_t stage, int allow_textures,
                        nvmtl_g1_runtime_compiled_shader *out, void *vctx)
{
    mock_cc *c = (mock_cc *)vctx;
    (void)air; (void)allow_textures;
    if (!c || !out) return -1;
    c->calls++;
    if (c->fail) return -1;
    if (stage == NULLARC_AIR_NIR_STAGE_VERTEX) {
        mock_fill_vs(out, c);
        return mock_make_isa(&out->isa, &out->isa_bytes, stage);
    }
    if (stage == NULLARC_AIR_NIR_STAGE_FRAGMENT) {
        mock_fill_ps(out, c);
        return mock_make_isa(&out->isa, &out->isa_bytes, stage);
    }
    return -1;
}

static int mock_register_isa(void *ctx, const uint32_t *isa, uint32_t dwords, uint64_t *out_va)
{
    mock_io *m = (mock_io *)ctx;
    m->register_calls++;
    if (!isa || dwords == 0u || !out_va) return -1;
    *out_va = m->next_isa_va;
    m->next_isa_va += 0x10000ull;
    return 0;
}

static int mock_alloc_scratch(void *ctx, uint32_t bpw, uint32_t waves,
                              uint64_t *out_va, uint32_t *out_bytes)
{
    mock_io *m = (mock_io *)ctx;
    m->scratch_calls++;
    if (!out_va || !out_bytes || waves == 0u) return -1;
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
    m->submit_calls++;
    if (!ib || dwords < 2u || !out_seqno) return -1;
    free(m->last_ib);
    m->last_ib = (uint32_t *)malloc((size_t)dwords * sizeof(uint32_t));
    if (!m->last_ib) return -1;
    memcpy(m->last_ib, ib, (size_t)dwords * sizeof(uint32_t));
    m->last_ib_dwords = dwords;
    *out_seqno = 77ull;
    return 0;
}

static void configure_active(void)
{
    nvmtl_g2_runtime_configure(T_PROG, "native", T_PROG, NULL, "1", NULL, 1);
}

/* ---- Shared Helpers ---------------------------------------------------------------------------------------------- */

static void fill_color_att(nvmtl_g2_runtime_color_attachment *ca, uint32_t fmt)
{
    memset(ca, 0, sizeof *ca);
    ca->gpu_va = T_RT0_VA;
    ca->vmid_a_va = T_RT0_VA_A;
    ca->vmid_a_bytes = 64ull * 256ull;
    ca->native_buf = T_NATIVE_RT;
    ca->native_buf_va = T_RT0_VA;
    ca->native_buf_size = 64ull * 256ull;
    ca->width = 64u;
    ca->height = 64u;
    ca->pitch_bytes = 256u;
    ca->format = fmt;
    ca->sample_count = 1u;
    ca->load_action = NVMTL_G2_MTL_LOAD_DONT_CARE;
    ca->store_action = NVMTL_G2_MTL_STORE_STORE;
    ca->clear_color[3] = 1.0f;
}

static void fill_depth_att(nvmtl_g2_runtime_depth_attachment *da, uint32_t w, uint32_t h)
{
    memset(da, 0, sizeof *da);
    da->present = 1;
    da->z_gpu_va = T_D32F_VA;
    da->z_native_buf = T_NATIVE_DEPTH;
    da->z_native_buf_va = T_D32F_VA;
    da->z_native_buf_size = (uint64_t)w * (uint64_t)h * 4ull;
    da->format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    da->width = w;
    da->height = h;
    da->sample_count = 1u;
    da->load_action = NVMTL_G2_MTL_LOAD_DONT_CARE;
    da->store_action = NVMTL_G2_MTL_STORE_DONT_CARE;
    da->stencil_load_action = NVMTL_G2_MTL_LOAD_DONT_CARE;
    da->stencil_store_action = NVMTL_G2_MTL_STORE_DONT_CARE;
    da->clear_depth = 1.0f;
}

static void fill_tex_desc(nvmtl_g1_surface_desc *t, uint32_t slot)
{
    memset(t, 0, sizeof *t);
    t->surface_id = 100u + slot;
    t->plane = 0u;
    t->vmid_b_va = 0xFFFF800000400000ull + (uint64_t)slot * 0x4000ull;
    t->vmid_a_va = 0x000100400000ull + (uint64_t)slot * 0x4000ull;
    t->width = 64u;
    t->height = 64u;
    t->row_pitch_bytes = 256u;
    t->alloc_bytes = 16384ull;
    t->mip_count = 1u;
    t->mip_level = 0u;
    t->slice = 0u;
    t->array_length = 1u;
    t->sample_count = 1u;
    t->format = (slot & 1u) ? NVMTL_G1_FMT_RGBA8_UNORM : NVMTL_G1_FMT_BGRA8_UNORM;
    t->tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
    t->tex_type = NVMTL_G1_TEX_2D;
    t->last_owner = NVMTL_G1_OWNER_NATIVE;
}

static void fill_sampler_desc(nvmtl_g1_sampler_desc *s, uint32_t slot)
{
    memset(s, 0, sizeof *s);
    s->min_filter = (slot & 1u) ? NVMTL_G1_FILTER_LINEAR : NVMTL_G1_FILTER_NEAREST;
    s->mag_filter = (slot & 1u) ? NVMTL_G1_FILTER_LINEAR : NVMTL_G1_FILTER_NEAREST;
    s->address_u = (slot & 2u) ? NVMTL_G1_WRAP_REPEAT : NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    s->address_v = (slot & 4u) ? NVMTL_G1_WRAP_MIRROR_REPEAT : NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    s->max_anisotropy = 1u;
}

static int ib_find_sh_reg(const uint32_t *ib, size_t ndw, uint32_t reg, uint32_t *out)
{
    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (payload > ndw - pos - 1u) return -1;
        if (op == NVMTL_GFX11_PKT3_SET_SH_REG) {
            const uint32_t base = NVMTL_GFX11_SH_REG_BASE + ((ib[pos + 1u] & 0xFFFFu) << 2);
            for (uint32_t i = 0u; i + 1u < payload; i++) {
                if (base + i * 4u == reg) { *out = ib[pos + 2u + i]; return 0; }
            }
        }
        pos += 1u + payload;
    }
    return -1;
}

/* ---- Test 1: Core classify / emit / validator with 8 fragment textures + 8 samplers ------------------------------ */

static void fill_textured_pass(nvmtl_g2_pass_desc_t *p, nvmtl_g2_draw_t *d,
                               const nvmtl_g1_runtime_compiled_shader *vs,
                               const nvmtl_g1_runtime_compiled_shader *ps,
                               uint32_t n_tex, uint32_t n_samp, uint64_t set0_va)
{
    memset(p, 0, sizeof *p);
    memset(d, 0, sizeof *d);
    p->color_target_count = 1u;
    p->color_targets[0].gpu_va = T_RT0_VA;
    p->color_targets[0].width = 64u;
    p->color_targets[0].height = 64u;
    p->color_targets[0].pitch_bytes = 256u;
    p->color_targets[0].format = NVMTL_G2_COLOR_FMT_RGBA8_UNORM;
    p->color_targets[0].blend = NVMTL_G2_BLEND_OPAQUE;
    p->color_targets[0].write_mask = 0xFu;
    p->color_targets[0].sample_count = 1u;
    p->sample_count = 1u;
    p->viewport.x = 0.0f; p->viewport.y = 0.0f;
    p->viewport.width = 64.0f; p->viewport.height = 64.0f;
    p->viewport.min_depth = 0.0f; p->viewport.max_depth = 1.0f;
    p->attr_ring_va = T_ATTR_RING_VA;
    p->attr_ring_bytes = T_ATTR_RING_BYTES;
    p->n_frag_textures = n_tex;
    p->n_frag_samplers = n_samp;
    p->set0_table_va = set0_va;

    d->vs.isa_va = T_VS_ISA_VA;
    d->vs.wave_size = 32u;
    d->vs.rsrc1 = vs->rsrc1; d->vs.rsrc2 = vs->rsrc2;
    d->vs.rsrc3 = vs->rsrc3; d->vs.rsrc4 = vs->rsrc4;
    d->vs.vs_param_exports = vs->vs_param_exports;
    d->vs.user_sgpr_count = vs->user_sgprs;
    d->vs.n_buffers = 1u;
    d->vs.buffer_vas[0] = T_VS_VA;
    d->vs.ubo_va = T_VS_VA;
    d->ps.isa_va = T_PS_ISA_VA;
    d->ps.wave_size = 32u;
    d->ps.rsrc1 = ps->rsrc1; d->ps.rsrc2 = ps->rsrc2;
    d->ps.rsrc3 = ps->rsrc3; d->ps.rsrc4 = ps->rsrc4;
    d->ps.spi_ps_input_ena = ps->spi_ps_input_ena;
    d->ps.spi_ps_input_addr = ps->spi_ps_input_addr;
    d->ps.num_interp = ps->spi_ps_in_control & 0x3Fu;
    d->ps.spi_shader_col_format = ps->spi_shader_col_format;
    d->ps.cb_shader_mask = ps->cb_shader_mask;
    d->ps.db_shader_control = ps->db_shader_control;
    d->ps.spi_baryc_cntl = ps->spi_baryc_cntl;
    d->ps.n_ps_input_cntl = ps->spi_ps_input_cntl_count;
    d->ps.user_sgpr_count = ps->user_sgprs;
    d->ps.n_buffers = 1u;
    d->ps.buffer_vas[0] = T_PS_VA;
    d->ps.ubo_va = T_PS_VA;
    d->ps.has_discard = ps->has_discard ? 1 : 0;
    d->ps_uses_textures = (ps->has_textures != 0u) ? 1 : 0;
    d->prim_type = NVMTL_G2_PRIM_TRILIST;
    d->index_type = NVMTL_G2_INDEX_NONE;
    d->vertex_or_index_count = 3u;
    d->instance_count = 1u;
    p->draw_count = 1u;
    p->draws = d;
}

static void test_core_caps_and_validator(void)
{
    /* Core classify boundary: 8+8 admitted, 9th texture/sampler rejected. */
    nvmtl_g2_pass_desc_t p;
    nvmtl_g2_draw_t d;
    nvmtl_g1_runtime_compiled_shader vs, ps;
    mock_cc cc;
    memset(&cc, 0, sizeof cc);
    cc.n_tex = 8; cc.n_samp = 8; cc.n_buffers = 1; cc.binding_map = 2;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile, &cc);
    memset(&vs, 0, sizeof vs);
    memset(&ps, 0, sizeof ps);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("vs_air", NULLARC_AIR_NIR_STAGE_VERTEX, &vs) == 0,
          "mock VS compiles");
    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps_air", NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps) == 0,
          "mock PS with 8 textures + 8 samplers compiles");
    fill_textured_pass(&p, &d, &vs, &ps, 8u, 8u, T_SET0_VA);

    nvmtl_g2_eligibility_t elig = nvmtl_g2_classify_pass(&p);
    CHECK(elig.eligible && elig.reject_mask == NVMTL_G2_REJECT_NONE,
          "classify admits 8 fragment textures + 8 fragment samplers");
    p.n_frag_textures = 9u;
    elig = nvmtl_g2_classify_pass(&p);
    CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_TEXTURE_DESC) != 0u,
          "classify rejects 9 fragment textures");
    p.n_frag_textures = 8u; p.n_frag_samplers = 9u;
    elig = nvmtl_g2_classify_pass(&p);
    CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_TEXTURE_DESC) != 0u,
          "classify rejects 9 fragment samplers");
    p.n_frag_samplers = 8u; p.set0_table_va = 0ull;
    elig = nvmtl_g2_classify_pass(&p);
    CHECK(!elig.eligible && (elig.reject_mask & NVMTL_G2_REJECT_TEXTURE_DESC) != 0u,
          "classify rejects missing Set-0 table VA");
    p.set0_table_va = T_SET0_VA;

    /* Emit + invariant validator pass with 8 T# + 8 S#. */
    uint32_t *ibb = (uint32_t *)calloc(4096u, sizeof(uint32_t));
    CHECK(ibb != NULL, "IB buffer allocated");
    if (ibb) {
        nvmtl_gfx11_ib ib;
        nvmtl_gfx11_ib_init(&ib, ibb, 4096u);
        nvmtl_g2_eligibility_t e2;
        CHECK(nvmtl_g2_emit_pass(&ib, &p, &e2) == NVMTL_G2_OK,
              "G2 emit emits 8 T# + 8 S# pass");
        const nvmtl_g1_runtime_compiled_shader *vs_ptrs[1] = { &vs };
        const nvmtl_g1_runtime_compiled_shader *ps_ptrs[1] = { &ps };
        const char *err = NULL;
        CHECK(nvmtl_g2_runtime_validate_ib_invariants(ib.buf, ib.ndw, &p, vs_ptrs, ps_ptrs, 1u, &err) == 0,
              "validator accepts 8 T# + 8 S# IB");
        if (err) fprintf(stderr, "validator err: %s\n", err);

        /* Tamper rejection. */
        nvmtl_g2_pass_desc_t tp = p;
        tp.n_frag_textures = 9u;
        CHECK(nvmtl_g2_runtime_validate_ib_invariants(ib.buf, ib.ndw, &tp, vs_ptrs, ps_ptrs, 1u, &err) != 0,
              "validator rejects pass tamper n_frag_textures=9");
        tp = p; tp.n_frag_samplers = 9u;
        CHECK(nvmtl_g2_runtime_validate_ib_invariants(ib.buf, ib.ndw, &tp, vs_ptrs, ps_ptrs, 1u, &err) != 0,
              "validator rejects pass tamper n_frag_samplers=9");
        tp = p; tp.set0_table_va = 0ull;
        CHECK(nvmtl_g2_runtime_validate_ib_invariants(ib.buf, ib.ndw, &tp, vs_ptrs, ps_ptrs, 1u, &err) != 0,
              "validator rejects pass tamper set0_table_va=0");
        tp = p; tp.set0_table_va = T_SET0_VA + 0x40ull;
        CHECK(nvmtl_g2_runtime_validate_ib_invariants(ib.buf, ib.ndw, &tp, vs_ptrs, ps_ptrs, 1u, &err) != 0,
              "validator rejects IB/pass Set-0 table VA mismatch");
        nvmtl_g1_runtime_compiled_shader ps_bad = ps;
        ps_bad.n_textures = 9u;
        const nvmtl_g1_runtime_compiled_shader *ps_bad_ptrs[1] = { &ps_bad };
        CHECK(nvmtl_g2_runtime_validate_ib_invariants(ib.buf, ib.ndw, &p, vs_ptrs, ps_bad_ptrs, 1u, &err) != 0,
              "validator rejects compiled PS metadata n_textures=9");
        free(ibb);
    }

    /* Compile-time 9th-slot / binding-map rejection. */
    nvmtl_g1_runtime_compiled_shader out;
    memset(&cc, 0, sizeof cc);
    cc.n_tex = 9; cc.n_samp = 0; cc.n_buffers = 1;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile, &cc);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == -1,
          "PS compile metadata rejects 9 textures");
    memset(&cc, 0, sizeof cc);
    cc.n_tex = 8; cc.n_samp = 9; cc.n_buffers = 1;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile, &cc);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == -1,
          "PS compile metadata rejects 9 samplers");
    memset(&cc, 0, sizeof cc);
    cc.n_tex = 8; cc.n_samp = 8; cc.n_buffers = 1; cc.binding_map = 2;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile, &cc);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == 0,
          "PS compile metadata accepts 8 textures + 8 samplers");
    if (out.isa) nvmtl_g1_runtime_compiled_shader_free(&out);
    memset(&cc, 0, sizeof cc);
    cc.n_tex = 9; cc.n_samp = 0; cc.n_buffers = 1; cc.binding_map = 2;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile, &cc);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == -1,
          "PS binding map with 9th texture Metal index rejected");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    nvmtl_g1_runtime_compiled_shader_free(&vs);
    nvmtl_g1_runtime_compiled_shader_free(&ps);
}

/* ---- Test 2: Runtime 8 T# + 8 S# encode / Set-0 layout / 9th-slot OOB -------------------------------------------- */

typedef struct {
    mock_cc cc;
    mock_io io;
    nvmtl_g2_runtime_submit_io sub;
    nvmtl_g2_runtime_capture *cap;
    nvmtl_g2_runtime_submit_result res;
    uint8_t set0[1024];
} enc_ctx;

static void enc_destroy(enc_ctx *e)
{
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    if (e->cap) nvmtl_g2_runtime_capture_destroy(e->cap);
    e->cap = NULL;
    free(e->io.last_ib);
    e->io.last_ib = NULL;
}

static void enc_begin_ex(enc_ctx *e, int n_tex, int n_samp, int binding_map, int with_depth, int finalize)
{
    memset(e, 0, sizeof *e);
    configure_active();
    e->io.next_isa_va = T_VS_ISA_VA;
    e->cc.n_tex = n_tex;
    e->cc.n_samp = n_samp;
    e->cc.n_buffers = 1;
    e->cc.binding_map = binding_map;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile, &e->cc);
    e->cap = nvmtl_g2_runtime_capture_create();
    nvmtl_g2_runtime_capture_set_pass_info(e->cap, 1u, with_depth, 0, 0, 64u, 64u, 1u, 0, 0);
    nvmtl_g2_runtime_color_attachment ca;
    fill_color_att(&ca, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM);
    nvmtl_g2_runtime_capture_set_color_attachment(e->cap, 0u, &ca);
    if (with_depth) {
        nvmtl_g2_runtime_depth_attachment da;
        fill_depth_att(&da, 64u, 64u);
        nvmtl_g2_runtime_capture_set_depth_attachment(e->cap, &da);
    }
    nvmtl_g2_runtime_pipeline pd;
    memset(&pd, 0, sizeof pd);
    pd.color_attachment_count = 1u;
    pd.sample_count = 1u;
    pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    pd.color_write_mask[0] = 0xFu;
    nvmtl_g2_runtime_capture_set_pipeline(e->cap, &pd, "vs_air", "ps_air");
    nvmtl_g2_runtime_capture_set_vertex_buffer(e->cap, 0u, T_VS_VA, T_VS_VA_A, T_NATIVE_VB, 4096ull, 0ull, 16u);
    nvmtl_g2_runtime_capture_set_fragment_buffer(e->cap, 0u, T_PS_VA, T_PS_VA_A, T_NATIVE_FB, 256ull, 0ull);
    for (int i = 0; i < n_tex; i++) {
        nvmtl_g1_surface_desc t;
        fill_tex_desc(&t, (uint32_t)i);
        nvmtl_g2_runtime_capture_set_frag_texture(e->cap, (uint32_t)i, &t);
    }
    for (int i = 0; i < n_samp; i++) {
        nvmtl_g1_sampler_desc s;
        fill_sampler_desc(&s, (uint32_t)i);
        nvmtl_g2_runtime_capture_set_frag_sampler(e->cap, (uint32_t)i, &s);
    }
    nvmtl_g2_runtime_draw_desc dd;
    memset(&dd, 0, sizeof dd);
    dd.mtl_prim_type = NVMTL_G2_MTL_PRIM_TRIANGLE;
    dd.mtl_index_type = NVMTL_G2_MTL_INDEX_UINT16;
    dd.vertex_count = 3u;
    dd.instance_count = 1u;
    nvmtl_g2_runtime_capture_record_draw(e->cap, &dd);
    if (finalize) nvmtl_g2_runtime_capture_end(e->cap);
    e->sub.register_isa = mock_register_isa;
    e->sub.alloc_scratch = mock_alloc_scratch;
    e->sub.submit_ib = mock_submit_ib;
    e->sub.ctx = &e->io;
    e->sub.attr_ring_va = T_ATTR_RING_VA;
    e->sub.attr_ring_bytes = T_ATTR_RING_BYTES;
    e->sub.set0_va = T_SET0_VA;
    e->sub.set0_cpu_buf = e->set0;
    e->sub.set0_cap = sizeof e->set0;
}

static void enc_begin(enc_ctx *e, int n_tex, int n_samp, int binding_map, int with_depth)
{
    enc_begin_ex(e, n_tex, n_samp, binding_map, with_depth, 1);
}

static void check_set0_layout(const enc_ctx *e, int binding_map)
{
    /* Verify every T# slot carries its texture VA and every S# slot its distinct sampler encoding. */
    for (int i = 0; i < 8; i++) {
        const uint32_t tslot = (binding_map == 1) ? (uint32_t)(2 * i) : (uint32_t)i;
        const uint32_t sslot = (binding_map == 1) ? (uint32_t)(2 * i + 1) : (uint32_t)(8 + i);
        uint32_t tw = 0u, sw = 0u;
        memcpy(&tw, e->set0 + (size_t)tslot * 32u, 4u);
        memcpy(&sw, e->set0 + (size_t)sslot * 32u, 4u);
        const uint64_t tex_va = 0xFFFF800000400000ull + (uint64_t)i * 0x4000ull;
        const uint32_t want_t = (uint32_t)((tex_va >> 8) & 0xFFFFFFFFull);
        CHECK(tw == want_t, "Set-0 T# slot carries the exact texture VA");
        CHECK(sw != 0u, "Set-0 S# slot carries an encoded sampler descriptor");
    }
    uint32_t t0 = 0u, t1 = 0u;
    memcpy(&t0, e->set0 + 0u, 4u);
    memcpy(&t1, e->set0 + 32u, 4u);
    CHECK(t0 != t1, "adjacent Set-0 table slots differ (distinct descriptors)");
}

static void test_runtime_8plus8_encode(void)
{
    /* Dense textures-then-samplers binding map: 16 slots = 512B. */
    for (int bm = 2; bm >= 1; bm--) {
        enc_ctx e;
        enc_begin(&e, 8, 8, bm, 0);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(e.cap, &e.sub, &e.res);
        if (rc != 0) fprintf(stderr, "8+8 encode (bm=%d) failed: %s\n", bm, nvmtl_g2_runtime_last_error());
        CHECK(rc == 0 && e.io.submit_calls == 1 && e.res.textured == 1u &&
              e.res.set0_bytes_written == 512u,
              "runtime encodes/submits 8 T# + 8 S# with a 512B Set-0 table");
        check_set0_layout(&e, bm);
        uint32_t ud = 0u;
        CHECK(ib_find_sh_reg(e.io.last_ib, e.io.last_ib_dwords,
                             NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 8u, &ud) == 0 &&
              ud == (uint32_t)(T_SET0_VA & 0xFFFFFFFFull),
              "PS USER_DATA_PS[2] carries 512B Set-0 table BDA lo");
        CHECK(ib_find_sh_reg(e.io.last_ib, e.io.last_ib_dwords,
                             NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 12u, &ud) == 0 &&
              ud == (uint32_t)(T_SET0_VA >> 32),
              "PS USER_DATA_PS[3] carries Set-0 table BDA hi");
        nvmtl_g2_runtime_stats st;
        nvmtl_g2_runtime_stats_get(&st);
        CHECK(st.g2_submits == 1ull && st.g2_textured_draws == 1ull,
              "8+8 textured submit telemetry counted");
        enc_destroy(&e);
    }

    /* 9th texture slot OOB -> capture ineligible + structured FRAG_TEX_SLOT_OOB, exact I-CAP mask. */
    {
        enc_ctx e;
        enc_begin_ex(&e, 0, 0, 0, 0, 0);
        nvmtl_g1_surface_desc t;
        fill_tex_desc(&t, 8u);
        nvmtl_g2_runtime_capture_set_frag_texture(e.cap, 8u, &t);
        CHECK(nvmtl_g2_runtime_capture_ineligible_mask(e.cap) == NVMTL_G2_FB_UNSUPPORTED_TEXTURE,
              "9th fragment texture slot latches exact UNSUPPORTED_TEXTURE mask");
        CHECK((nvmtl_g2_runtime_capture_diag_reasons(e.cap) & NVMTL_G2_CAP_DIAG_FRAG_TEX_SLOT_OOB) != 0ull,
              "9th fragment texture slot records frag_tex_slot_oob diagnostic");
        nvmtl_g2_runtime_capture_end(e.cap);
        const int rc = nvmtl_g2_runtime_encode_and_submit(e.cap, &e.sub, &e.res);
        CHECK(rc == -1 && nvmtl_g2_runtime_last_fail_mask(e.cap) == (uint32_t)NVMTL_G2_FB_UNSUPPORTED_TEXTURE &&
              e.io.submit_calls == 0,
              "9th texture slot fails closed with exact last_fail_mask");
        enc_destroy(&e);
    }
    /* 9th sampler slot / compare slot OOB. */
    {
        enc_ctx e;
        enc_begin_ex(&e, 0, 0, 0, 0, 0);
        nvmtl_g1_sampler_desc s;
        fill_sampler_desc(&s, 8u);
        nvmtl_g2_runtime_capture_set_frag_sampler(e.cap, 8u, &s);
        CHECK(nvmtl_g2_runtime_capture_ineligible_mask(e.cap) == NVMTL_G2_FB_UNSUPPORTED_TEXTURE &&
              (nvmtl_g2_runtime_capture_diag_reasons(e.cap) & NVMTL_G2_CAP_DIAG_FRAG_SAMP_SLOT_OOB) != 0ull,
              "9th fragment sampler slot latches UNSUPPORTED_TEXTURE + frag_samp_slot_oob");
        enc_destroy(&e);
    }
    {
        enc_ctx e;
        enc_begin_ex(&e, 0, 0, 0, 0, 0);
        nvmtl_g2_runtime_capture_set_frag_sampler_compare(e.cap, 8u, 3u);
        CHECK(nvmtl_g2_runtime_capture_ineligible_mask(e.cap) == NVMTL_G2_FB_UNSUPPORTED_TEXTURE &&
              (nvmtl_g2_runtime_capture_diag_reasons(e.cap) & NVMTL_G2_CAP_DIAG_FRAG_SAMP_SLOT_OOB) != 0ull,
              "9th compare sampler slot latches frag_samp_slot_oob");
        enc_destroy(&e);
        enc_begin_ex(&e, 0, 0, 0, 0, 0);
        nvmtl_g2_runtime_capture_set_frag_sampler_compare(e.cap, 0u, 8u);
        CHECK(nvmtl_g2_runtime_capture_ineligible_mask(e.cap) == NVMTL_G2_FB_UNSUPPORTED_TEXTURE &&
              (nvmtl_g2_runtime_capture_diag_reasons(e.cap) & NVMTL_G2_CAP_DIAG_SAMPLER_COMPARE_RANGE) != 0ull,
              "compare function > 7 latches sampler_compare_range");
        enc_destroy(&e);
    }
}

/* ---- Test 3: Capture Diagnostics, Log Gating & Depth Dims Mismatch ----------------------------------------------- */

typedef struct {
    int count;
    char buf[8192];
} log_cap;

static void log_cb(const char *line, void *ctx)
{
    log_cap *lc = (log_cap *)ctx;
    if (!lc || !line) return;
    lc->count++;
    const size_t used = strlen(lc->buf);
    const size_t room = sizeof lc->buf - used - 1u;
    if (room > 0u) {
        snprintf(lc->buf + used, room + 1u, "%s\n", line);
    }
}

static nvmtl_g2_runtime_capture *diag_cap(void)
{
    nvmtl_g2_runtime_capture *cap = nvmtl_g2_runtime_capture_create();
    if (cap) nvmtl_g2_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    return cap;
}

static void test_capture_diagnostics(void)
{
    nvmtl_g2_runtime_capture *cap;
    nvmtl_g2_runtime_pipeline pd;
    memset(&pd, 0, sizeof pd);
    pd.color_attachment_count = 1u;
    pd.sample_count = 1u;
    pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    pd.color_write_mask[0] = 0xFu;

    /* set_pass_info guards. */
    cap = nvmtl_g2_runtime_capture_create();
    nvmtl_g2_runtime_capture_set_pass_info(cap, 1u, 0, 0, 1, 64u, 64u, 1u, 0, 0);
    CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_UNSUPPORTED_STATE &&
          nvmtl_g2_runtime_capture_diag_reasons(cap) == NVMTL_G2_CAP_DIAG_CUSTOM_SAMPLE_POS,
          "custom_sample_pos latches STATE + diag");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = nvmtl_g2_runtime_capture_create();
    nvmtl_g2_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 64u, 64u, 2u, 0, 0);
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_RT_ARRAY) != 0ull,
          "rt_array_length>1 records rt_array");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = nvmtl_g2_runtime_capture_create();
    nvmtl_g2_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 64u, 64u, 1u, 1, 0);
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_VISIBILITY_BUF) != 0ull,
          "visibility buffer records visibility_buf");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = nvmtl_g2_runtime_capture_create();
    nvmtl_g2_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 1);
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_PRIOR_RADV_ENCODER) != 0ull,
          "prior RADV encoder records prior_radv_encoder");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = nvmtl_g2_runtime_capture_create();
    nvmtl_g2_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 20000u, 64u, 1u, 0, 0);
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_RT_DIM_OVERFLOW) != 0ull,
          "oversized RT dims record rt_dim_overflow");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = nvmtl_g2_runtime_capture_create();
    nvmtl_g2_runtime_capture_set_pass_info(cap, 5u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_UNSUPPORTED_MRT &&
          (nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_MRT_OVERFLOW) != 0ull,
          "color_attachment_count>4 records mrt_overflow");
    nvmtl_g2_runtime_capture_destroy(cap);

    /* Color attachment index OOB + IOSurface tiling/vmidb. */
    cap = diag_cap();
    nvmtl_g2_runtime_color_attachment ca;
    fill_color_att(&ca, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM);
    nvmtl_g2_runtime_capture_set_color_attachment(cap, 4u, &ca);
    CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_UNSUPPORTED_MRT &&
          (nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_MRT_OVERFLOW) != 0ull,
          "color attachment index 4 records mrt_overflow");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    nvmtl_g2_runtime_color_attachment iso;
    memset(&iso, 0, sizeof iso);
    iso.width = 64u; iso.height = 64u; iso.format = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    iso.is_iosurface = 1;
    iso.iosurf.is_iosurface = 1;
    iso.iosurf.tiling = NVMTL_G1_TILING_OPTIMAL_TILED;
    nvmtl_g2_runtime_capture_set_color_attachment(cap, 0u, &iso);
    CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_UNSUPPORTED_STATE &&
          (nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_IOSURFACE_TILING) != 0ull,
          "IOSurface non-linear tiling records iosurface_tiling");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    nvmtl_g2_runtime_capture_set_iosurface_vmidb_cache(cap, NULL);
    memset(&iso, 0, sizeof iso);
    iso.width = 64u; iso.height = 64u; iso.format = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    iso.is_iosurface = 1;
    iso.iosurf.is_iosurface = 1;
    iso.iosurf.tiling = NVMTL_G1_TILING_LINEAR_IOSURFACE;
    nvmtl_g2_runtime_capture_set_color_attachment(cap, 0u, &iso);
    CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_UNSUPPORTED_STATE &&
          (nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_IOSURFACE_VMIDB) != 0ull,
          "unresolved IOSurface VMID-B records iosurface_vmidb");
    nvmtl_g2_runtime_capture_destroy(cap);

    /* Pipeline guards. */
    cap = diag_cap();
    nvmtl_g2_runtime_capture_set_pipeline(cap, NULL, NULL, NULL);
    CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_SHADER_COMPILE_REJECT &&
          (nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_PIPELINE_NULL) != 0ull,
          "NULL pipeline records pipeline_null");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    nvmtl_g2_runtime_pipeline tp = pd;
    tp.has_tessellation = 1;
    nvmtl_g2_runtime_capture_set_pipeline(cap, &tp, "vs", "ps");
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_TESS_FBFETCH_STORAGE) != 0ull,
          "tessellation records tess_fbfetch_storage");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    tp = pd; tp.has_fbfetch = 1;
    nvmtl_g2_runtime_capture_set_pipeline(cap, &tp, "vs", "ps");
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_TESS_FBFETCH_STORAGE) != 0ull,
          "fbfetch records tess_fbfetch_storage");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    tp = pd; tp.has_storage_write = 1;
    nvmtl_g2_runtime_capture_set_pipeline(cap, &tp, "vs", "ps");
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_TESS_FBFETCH_STORAGE) != 0ull,
          "storage write records tess_fbfetch_storage");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    tp = pd; tp.sample_count = 3u;
    nvmtl_g2_runtime_capture_set_pipeline(cap, &tp, "vs", "ps");
    CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_UNSUPPORTED_MSAA &&
          (nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_SAMPLE_COUNT) != 0ull,
          "sample_count 3 records sample_count");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    tp = pd; tp.color_attachment_count = 5u;
    nvmtl_g2_runtime_capture_set_pipeline(cap, &tp, "vs", "ps");
    CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_UNSUPPORTED_MRT &&
          (nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_MRT_OVERFLOW) != 0ull,
          "pipeline color_attachment_count>4 records mrt_overflow");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    tp = pd;
    tp.fc_specs = &cap; /* non-NULL with len 0 => malformed */
    tp.fc_specs_len = 0u;
    nvmtl_g2_runtime_capture_set_pipeline(cap, &tp, "vs", "ps");
    CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_SHADER_COMPILE_REJECT &&
          (nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_PIPELINE_FC_MALFORMED) != 0ull,
          "malformed FC spec pointer/len records pipeline_fc_malformed");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    nvmtl_g2_runtime_set_pipeline_fc_stage(cap, 99u, NULL, 0u);
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_PIPELINE_FC_MALFORMED) != 0ull,
          "invalid FC stage records pipeline_fc_malformed");
    nvmtl_g2_runtime_capture_destroy(cap);

    /* Pipeline overflow (129th distinct pipeline). */
    cap = diag_cap();
    for (int i = 0; i < 129; i++) {
        char ps_air[32];
        snprintf(ps_air, sizeof ps_air, "ps_%d", i);
        nvmtl_g2_runtime_capture_set_pipeline(cap, &pd, "vs", ps_air);
    }
    CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_SHADER_COMPILE_REJECT &&
          (nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_PIPELINE_OVERFLOW) != 0ull,
          "129th pipeline records pipeline_overflow");
    nvmtl_g2_runtime_capture_destroy(cap);

    /* Misc state guards. */
    cap = diag_cap();
    nvmtl_g2_runtime_capture_set_depth_bias(cap, 1);
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_DEPTH_BIAS) != 0ull,
          "depth bias records depth_bias");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    const float bad_blend[4] = { NAN, 0.0f, 0.0f, 1.0f };
    nvmtl_g2_runtime_capture_set_blend_color(cap, bad_blend);
    CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_UNSUPPORTED_STATE &&
          (nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_BLEND_COLOR_NONFINITE) != 0ull,
          "non-finite blend color records blend_color_nonfinite");
    nvmtl_g2_runtime_capture_destroy(cap);

    /* Wave 18B (Item 272): capture accepts Metal buffer indices 0..31; only slot >= 32 latches OOB. */
    cap = diag_cap();
    nvmtl_g2_runtime_capture_set_vertex_buffer(cap, 30u, T_VS_VA, T_VS_VA_A, T_NATIVE_VB, 64ull, 0ull, 16u);
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_VBUF_SLOT_OOB) == 0ull,
          "vertex buffer slot 30 is captured without vbuf_slot_oob");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    nvmtl_g2_runtime_capture_set_vertex_buffer(cap, 32u, T_VS_VA, T_VS_VA_A, T_NATIVE_VB, 64ull, 0ull, 16u);
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_VBUF_SLOT_OOB) != 0ull,
          "vertex buffer slot 32 records vbuf_slot_oob");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    nvmtl_g2_runtime_capture_set_vertex_stride(cap, 32u, 16u);
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_VBUF_SLOT_OOB) != 0ull,
          "vertex stride slot 32 records vbuf_slot_oob");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    nvmtl_g2_runtime_capture_set_fragment_buffer(cap, 32u, T_PS_VA, T_PS_VA_A, T_NATIVE_FB, 64ull, 0ull);
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_FBUF_SLOT_OOB) != 0ull,
          "fragment buffer slot 32 records fbuf_slot_oob");
    nvmtl_g2_runtime_capture_destroy(cap);

    /* Store actions + visibility/counter + note_ineligible mapping. */
    cap = diag_cap();
    nvmtl_g2_runtime_capture_set_color_attachment(cap, 0u, &ca);
    nvmtl_g2_runtime_capture_note_color_store_action(cap, 0u, 99u);
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_COLOR_STORE_ACTION) != 0ull,
          "invalid color store action records color_store_action");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    nvmtl_g2_runtime_depth_attachment da;
    fill_depth_att(&da, 64u, 64u);
    nvmtl_g2_runtime_capture_set_depth_attachment(cap, &da);
    nvmtl_g2_runtime_capture_note_depth_store_action(cap, 2u);
    CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_UNSUPPORTED_STATE &&
          (nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_DEPTH_STORE_RESOLVE) != 0ull,
          "depth store resolve records depth_store_resolve");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    nvmtl_g2_runtime_capture_set_depth_attachment(cap, &da);
    nvmtl_g2_runtime_capture_note_stencil_store_action(cap, 2u);
    CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_UNSUPPORTED_STATE &&
          (nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_STENCIL_STORE_RESOLVE) != 0ull,
          "stencil store resolve records stencil_store_resolve");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    nvmtl_g2_runtime_capture_note_visibility_or_counter(cap, 1, 0);
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_VISIBILITY_BUF) != 0ull,
          "note_visibility_or_counter(vis) records visibility_buf");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    nvmtl_g2_runtime_capture_note_visibility_or_counter(cap, 0, 1);
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_COUNTER_BUF) != 0ull,
          "note_visibility_or_counter(counter) records counter_buf");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    nvmtl_g2_runtime_capture_note_ineligible(cap, NVMTL_G2_FB_UNSUPPORTED_TEXTURE);
    CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_UNSUPPORTED_TEXTURE &&
          (nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_NON2D_OR_MIP_TEX) != 0ull,
          "ObjC sampled-texture guard note_ineligible maps to non2d_or_mip_tex");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    nvmtl_g2_runtime_capture_note_ineligible(cap, NVMTL_G2_FB_UNSUPPORTED_STATE);
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_SUBRESOURCE_STATE) != 0ull,
          "ObjC subresource/state guard note_ineligible maps to subresource_state");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    nvmtl_g2_runtime_capture_note_ineligible(cap, NVMTL_G2_FB_UNSUPPORTED_CLEAR);
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_OTHER) != 0ull,
          "unmapped note_ineligible mask maps to other");
    nvmtl_g2_runtime_capture_destroy(cap);

    /* record_draw guards. */
    cap = diag_cap();
    nvmtl_g2_runtime_capture_record_draw(cap, NULL);
    CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_NULL_OR_MALFORMED &&
          (nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_DRAW_NULL) != 0ull,
          "NULL draw records draw_null");
    nvmtl_g2_runtime_capture_destroy(cap);

    nvmtl_g2_runtime_draw_desc dd;
    memset(&dd, 0, sizeof dd);
    dd.mtl_prim_type = NVMTL_G2_MTL_PRIM_TRIANGLE;
    dd.vertex_count = 3u;
    dd.instance_count = 1u;

    cap = diag_cap();
    nvmtl_g2_runtime_capture_record_draw(cap, &dd);
    CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_SHADER_COMPILE_REJECT &&
          (nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_DRAW_PIPELINE_MISSING) != 0ull,
          "draw without pipeline records draw_pipeline_missing");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    nvmtl_g2_runtime_capture_set_pipeline(cap, &pd, "vs", "ps");
    nvmtl_g2_runtime_draw_desc d2 = dd;
    d2.indirect = 1;
    nvmtl_g2_runtime_capture_record_draw(cap, &d2);
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_DRAW_INDIRECT_TESS) != 0ull,
          "indirect draw records draw_indirect_tess");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    nvmtl_g2_runtime_capture_set_pipeline(cap, &pd, "vs", "ps");
    d2 = dd; d2.mtl_prim_type = 99u;
    nvmtl_g2_runtime_capture_record_draw(cap, &d2);
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_DRAW_PRIM_TYPE) != 0ull,
          "unsupported primitive records draw_prim_type");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    nvmtl_g2_runtime_capture_set_pipeline(cap, &pd, "vs", "ps");
    d2 = dd; d2.indexed = 1; d2.mtl_index_type = 99u; d2.index_count = 3u;
    nvmtl_g2_runtime_capture_record_draw(cap, &d2);
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_DRAW_INDEX_TYPE) != 0ull,
          "unsupported index type records draw_index_type");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    nvmtl_g2_runtime_capture_set_pipeline(cap, &pd, "vs", "ps");
    for (int i = 0; i < 257; i++) nvmtl_g2_runtime_capture_record_draw(cap, &dd);
    CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_NULL_OR_MALFORMED &&
          (nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_DRAW_OVERFLOW) != 0ull,
          "257th draw records draw_overflow");
    nvmtl_g2_runtime_capture_destroy(cap);

    /* Poison + native-buf overflow latches. */
    cap = diag_cap();
    for (int i = 0; i < 97; i++) {
        nvmtl_g2_runtime_capture_set_vertex_buffer(cap, 0u, T_VS_VA, T_VS_VA_A + (uint64_t)i * 0x100ull,
                                                   NULL, 64ull, 0ull, 16u);
    }
    CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_NULL_OR_MALFORMED &&
          (nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_POISON_OVERFLOW) != 0ull,
          "97th poison range records poison_overflow");
    nvmtl_g2_runtime_capture_destroy(cap);

    cap = diag_cap();
    for (int i = 0; i < 33; i++) {
        void *nb = (void *)(uintptr_t)(0x70000000u + (uint32_t)i * 0x10u);
        nvmtl_g2_runtime_capture_set_vertex_buffer(cap, 0u, T_VS_VA, T_VS_VA_A, nb, 64ull, 0ull, 16u);
    }
    CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_UNSUPPORTED_STATE &&
          (nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_NATIVE_BUF_OVERFLOW) != 0ull,
          "33rd distinct native buffer records native_buf_overflow");
    nvmtl_g2_runtime_capture_destroy(cap);

    /* format_diag + name helpers. */
    cap = diag_cap();
    nvmtl_g2_runtime_capture_note_ineligible(cap, NVMTL_G2_FB_UNSUPPORTED_STATE);
    nvmtl_g2_runtime_capture_note_ineligible(cap, NVMTL_G2_FB_UNSUPPORTED_TEXTURE);
    char dbuf[256];
    const size_t dn = nvmtl_g2_runtime_capture_format_diag(cap, dbuf, sizeof dbuf);
    CHECK(dn > 0u && strstr(dbuf, "sub=0x") != NULL &&
          strstr(dbuf, "subresource_state") != NULL && strstr(dbuf, "non2d_or_mip_tex") != NULL,
          "format_diag prints sub mask and exact sub-reason names");
    CHECK(strcmp(nvmtl_g2_runtime_capture_diag_name(NVMTL_G2_CAP_DIAG_BIT_CUSTOM_SAMPLE_POS),
                 "custom_sample_pos") == 0 &&
          strcmp(nvmtl_g2_runtime_capture_diag_name(NVMTL_G2_CAP_DIAG_BIT_DEPTH_STORE_RESOLVE),
                 "depth_store_resolve") == 0 &&
          strcmp(nvmtl_g2_runtime_capture_diag_name(9999u), "unknown") == 0,
          "diag name lookup exact + unknown fallback");
    nvmtl_g2_runtime_capture_destroy(cap);

    /* Log gating: NVMTL_RENDER_G2_LOG unset => latch emits nothing; =1 => structured latch lines. */
    log_cap lc;
    memset(&lc, 0, sizeof lc);
    nvmtl_g2_runtime_set_log_hook(log_cb, &lc);
    unsetenv(NVMTL_G2_ENV_LOG);
    cap = nvmtl_g2_runtime_capture_create();
    nvmtl_g2_runtime_capture_set_pass_info(cap, 1u, 0, 0, 1, 64u, 64u, 1u, 0, 0);
    CHECK(lc.count == 0, "zero latch log spam when NVMTL_RENDER_G2_LOG is unset");
    nvmtl_g2_runtime_capture_destroy(cap);

    setenv(NVMTL_G2_ENV_LOG, "1", 1);
    cap = nvmtl_g2_runtime_capture_create();
    nvmtl_g2_runtime_capture_set_pass_info(cap, 1u, 0, 0, 1, 64u, 64u, 1u, 0, 0);
    nvmtl_g2_runtime_capture_note_ineligible(cap, NVMTL_G2_FB_UNSUPPORTED_TEXTURE);
    CHECK(lc.count >= 2 && strstr(lc.buf, "capture latch") != NULL &&
          strstr(lc.buf, "custom_sample_pos") != NULL && strstr(lc.buf, "non2d_or_mip_tex") != NULL,
          "NVMTL_RENDER_G2_LOG=1 logs structured capture latch sub-reasons");
    nvmtl_g2_runtime_capture_destroy(cap);
    unsetenv(NVMTL_G2_ENV_LOG);

    /* Encode refusal at the capture mask check appends sub-reasons; depth dims mismatch logs exact WxH. */
    setenv(NVMTL_G2_ENV_LOG, "1", 1);
    memset(&lc, 0, sizeof lc);
    {
        enc_ctx e;
        memset(&e, 0, sizeof e);
        configure_active();
        e.cap = nvmtl_g2_runtime_capture_create();
        nvmtl_g2_runtime_capture_set_pass_info(e.cap, 1u, 0, 0, 1, 64u, 64u, 1u, 0, 0);
        nvmtl_g2_runtime_capture_note_ineligible(e.cap, NVMTL_G2_FB_UNSUPPORTED_TEXTURE);
        nvmtl_g2_runtime_reset_last_fail_mask();
        const int rc = nvmtl_g2_runtime_encode_and_submit(e.cap, &e.sub, &e.res);
        CHECK(rc == -1 && nvmtl_g2_runtime_last_fail_mask(e.cap) ==
              (uint32_t)(NVMTL_G2_FB_UNSUPPORTED_STATE | NVMTL_G2_FB_UNSUPPORTED_TEXTURE),
              "capture 0x210 refusal preserves exact I-CAP mask");
        CHECK(strstr(nvmtl_g2_runtime_last_error(), "capture marked ineligible") != NULL &&
              strstr(nvmtl_g2_runtime_last_error(), "custom_sample_pos") != NULL &&
              strstr(nvmtl_g2_runtime_last_error(), "non2d_or_mip_tex") != NULL,
              "capture refusal last_error carries sub-reason names");
        CHECK(strstr(lc.buf, "refuse mask=0x210") != NULL && strstr(lc.buf, "sub=0x") != NULL,
              "capture refusal log carries mask + sub-reason bitmask");
        enc_destroy(&e);
    }
    {
        enc_ctx e;
        memset(&e, 0, sizeof e);
        configure_active();
        e.io.next_isa_va = T_VS_ISA_VA;
        e.cc.n_buffers = 1;
        nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile, &e.cc);
        e.cap = nvmtl_g2_runtime_capture_create();
        nvmtl_g2_runtime_capture_set_pass_info(e.cap, 1u, 1, 0, 0, 64u, 64u, 1u, 0, 0);
        nvmtl_g2_runtime_color_attachment ca2;
        fill_color_att(&ca2, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM);
        nvmtl_g2_runtime_capture_set_color_attachment(e.cap, 0u, &ca2);
        nvmtl_g2_runtime_depth_attachment da2;
        fill_depth_att(&da2, 32u, 32u);
        nvmtl_g2_runtime_capture_set_depth_attachment(e.cap, &da2);
        nvmtl_g2_runtime_pipeline pd2;
        memset(&pd2, 0, sizeof pd2);
        pd2.color_attachment_count = 1u;
        pd2.sample_count = 1u;
        pd2.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
        pd2.color_write_mask[0] = 0xFu;
        nvmtl_g2_runtime_capture_set_pipeline(e.cap, &pd2, "vs_air", "ps_air");
        nvmtl_g2_runtime_capture_set_vertex_buffer(e.cap, 0u, T_VS_VA, T_VS_VA_A, T_NATIVE_VB, 4096ull, 0ull, 16u);
        nvmtl_g2_runtime_capture_set_fragment_buffer(e.cap, 0u, T_PS_VA, T_PS_VA_A, T_NATIVE_FB, 256ull, 0ull);
        nvmtl_g2_runtime_draw_desc dd2;
        memset(&dd2, 0, sizeof dd2);
        dd2.mtl_prim_type = NVMTL_G2_MTL_PRIM_TRIANGLE;
        dd2.vertex_count = 3u;
        dd2.instance_count = 1u;
        nvmtl_g2_runtime_capture_record_draw(e.cap, &dd2);
        nvmtl_g2_runtime_capture_end(e.cap);
        e.sub.register_isa = mock_register_isa;
        e.sub.alloc_scratch = mock_alloc_scratch;
        e.sub.submit_ib = mock_submit_ib;
        e.sub.ctx = &e.io;
        e.sub.attr_ring_va = T_ATTR_RING_VA;
        e.sub.attr_ring_bytes = T_ATTR_RING_BYTES;
        const int rc = nvmtl_g2_runtime_encode_and_submit(e.cap, &e.sub, &e.res);
        CHECK(rc == -1 && nvmtl_g2_runtime_last_fail_mask(e.cap) ==
              (uint32_t)NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR,
              "depth dims mismatch fails closed with exact mask 0x2");
        CHECK(strstr(nvmtl_g2_runtime_last_error(), "depth=32x32") != NULL &&
              strstr(nvmtl_g2_runtime_last_error(), "color=64x64") != NULL,
              "depth dims mismatch logs exact depth WxH vs color WxH");
        CHECK(strstr(lc.buf, "depth=32x32") != NULL && strstr(lc.buf, "color=64x64") != NULL,
              "depth dims mismatch reaches the structured refusal log");
        enc_destroy(&e);
    }
    unsetenv(NVMTL_G2_ENV_LOG);
    nvmtl_g2_runtime_set_log_hook(NULL, NULL);
}

/* ---- Test 4: FC / GFX_TEX_EXT Loader Admission vs Refusal Regression --------------------------------------------- */

static char *read_text_file(const char *name)
{
    static const char *const prefixes[] = {
        "tests/fixtures/stage3_air/", "../tests/fixtures/stage3_air/", "../../tests/fixtures/stage3_air/",
    };
    for (size_t i = 0; i < sizeof prefixes / sizeof prefixes[0]; i++) {
        char path[512];
        snprintf(path, sizeof path, "%s%s", prefixes[i], name);
        FILE *f = fopen(path, "rb");
        if (!f) continue;
        if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
        const long sz = ftell(f);
        if (sz <= 0) { fclose(f); return NULL; }
        rewind(f);
        char *buf = (char *)malloc((size_t)sz + 1u);
        if (!buf) { fclose(f); return NULL; }
        const size_t rd = fread(buf, 1u, (size_t)sz, f);
        fclose(f);
        buf[rd] = '\0';
        return buf;
    }
    return NULL;
}

static void clear_loader_env(void)
{
    unsetenv("NVMTL_AIR_COMPILER_FC");
    unsetenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT");
    unsetenv("NVMTL_AIR_COMPILER_TEX");
    unsetenv("NVMTL_AIR_COMPILER_PHASE15");
    unsetenv("NVMTL_AIR_COMPILER_ARGBUF");
    unsetenv("NVMTL_AIR_COMPILER_TEX3D");
    unsetenv("NVMTL_RENDER_G2_AIR_NIR");
    unsetenv("NULLARC_AIR_FC_SPEC");
    setenv("NVMTL_AIR_GRAPHICS_COMPILER", "nir", 1);
    setenv("NVMTL_AIR_NIR_DYLIB", "/nonexistent/nullarc_air_nir_w17_test.dylib", 1);
}

static int try_compile_g2_ps(const char *ll, const nullarc_air_nir_fc_spec_t *fc, uint32_t fc_n,
                             nullarc_air_nir_graphics_result_t *out, char *err, size_t err_len)
{
    nvmtl_air_nir_graphics_opts opts;
    memset(&opts, 0, sizeof opts);
    opts.stage = NULLARC_AIR_NIR_STAGE_FRAGMENT;
    opts.wave_size = 32u;
    opts.flags = NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES;
    memset(out, 0, sizeof *out);
    err[0] = '\0';
    return nvmtl_air_nir_compile_graphics_g2_ex(ll, &opts, fc, fc_n, NULL, out, err, err_len);
}

static void test_loader_fc_and_gfx_tex_ext(void)
{
    /* Wave 18C (Item 273): FC is default-ON; FC=0 is the strict kill-switch overriding PHASE15=1. */
    CHECK(nvmtl_air_nir_fc_selected(NULL, NULL) == 1 &&
          nvmtl_air_nir_fc_selected("0", "0") == 0 &&
          nvmtl_air_nir_fc_selected("yes", "no") == 0 &&
          nvmtl_air_nir_fc_selected(NULL, "1") == 1 &&
          nvmtl_air_nir_fc_selected("0", "1") == 1 &&
          nvmtl_air_nir_fc_selected("1", NULL) == 1 &&
          nvmtl_air_nir_fc_selected("1", "1") == 1 &&
          nvmtl_air_nir_fc_selected("1", "0") == 0,
          "FC selector graduated default-ON with exact FC=0 kill-switch (overrides PHASE15=1)");
    CHECK(nvmtl_air_nir_gfx_tex_ext_selected(NULL) == 0 &&
          nvmtl_air_nir_gfx_tex_ext_selected("0") == 0 &&
          nvmtl_air_nir_gfx_tex_ext_selected("yes") == 0 &&
          nvmtl_air_nir_gfx_tex_ext_selected(" 1") == 0 &&
          nvmtl_air_nir_gfx_tex_ext_selected("10") == 0 &&
          nvmtl_air_nir_gfx_tex_ext_selected("1") == 1,
          "GFX_TEX_EXT selector stays opt-in and exact");

    char *fc_ll = read_text_file("phase18_gfx_ps_fc.ll");
    char *arr_ll = read_text_file("phase18_gfx_ps_tex2d_array.ll");
    char *dep_ll = read_text_file("phase18_gfx_ps_depth2d_compare.ll");
    char *plain_ll = read_text_file("gfx_ps_solid_color.ll");
    CHECK(fc_ll && arr_ll && dep_ll && plain_ll, "Phase 18 AIR fixtures readable");
    if (!fc_ll || !arr_ll || !dep_ll || !plain_ll) {
        free(fc_ll); free(arr_ll); free(dep_ll); free(plain_ll);
        return;
    }

    nullarc_air_nir_graphics_result_t out;
    char err[512];

    /* FC module: Wave 18C FC default-ON admits it; FC=0 (overrides PHASE15=1) is the pre-dlopen kill-switch. */
    clear_loader_env();
    setenv("NVMTL_AIR_COMPILER_PHASE15", "1", 1);
    setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
    int rc = try_compile_g2_ps(fc_ll, NULL, 0u, &out, err, sizeof err);
    CHECK(rc == NVMTL_AIR_NIR_ERR_UNSUPPORTED && out.reason == NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE &&
          strstr(err, "function constants") != NULL,
          "FC AIR module fails closed with FC=0 kill-switch overriding PHASE15=1");
    nvmtl_air_nir_graphics_result_free(&out);

    clear_loader_env();
    rc = try_compile_g2_ps(fc_ll, NULL, 0u, &out, err, sizeof err);
    CHECK(rc != NVMTL_AIR_NIR_OK && out.reason == NULLARC_AIR_NIR_GFX_REASON_ABI_UNAVAILABLE &&
          strstr(err, "function constants") == NULL,
          "FC AIR module is admitted by default (Wave 18C graduated FC default-ON)");
    nvmtl_air_nir_graphics_result_free(&out);

    clear_loader_env();
    setenv("NVMTL_AIR_COMPILER_FC", "1", 1);
    rc = try_compile_g2_ps(fc_ll, NULL, 0u, &out, err, sizeof err);
    CHECK(rc != NVMTL_AIR_NIR_OK && out.reason == NULLARC_AIR_NIR_GFX_REASON_ABI_UNAVAILABLE &&
          strstr(err, "function constants") == NULL,
          "FC AIR module is admitted past the gate with NVMTL_AIR_COMPILER_FC=1");
    nvmtl_air_nir_graphics_result_free(&out);

    /* FC spec input alone (even on a non-FC module) is gated by the FC=0 kill-switch. */
    nullarc_air_nir_fc_spec_t spec;
    memset(&spec, 0, sizeof spec);
    spec.index = 0u;
    spec.data_type = 0u;
    spec.byte_size = 1u;
    spec.value[0] = 1u;
    clear_loader_env();
    setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
    rc = try_compile_g2_ps(plain_ll, &spec, 1u, &out, err, sizeof err);
    CHECK(rc == NVMTL_AIR_NIR_ERR_UNSUPPORTED && out.reason == NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE &&
          strstr(err, "function constants") != NULL,
          "fc_specs input with FC=0 kill-switch is gated before dlopen");
    nvmtl_air_nir_graphics_result_free(&out);

    clear_loader_env();
    rc = try_compile_g2_ps(plain_ll, &spec, 1u, &out, err, sizeof err);
    CHECK(rc != NVMTL_AIR_NIR_OK && out.reason == NULLARC_AIR_NIR_GFX_REASON_ABI_UNAVAILABLE &&
          strstr(err, "function constants") == NULL,
          "fc_specs input is admitted by default (Wave 18C FC default-ON)");
    nvmtl_air_nir_graphics_result_free(&out);

    /* texture2d_array: refused by default, admitted with GFX_TEX_EXT=1 or TEX=1. */
    clear_loader_env();
    rc = try_compile_g2_ps(arr_ll, NULL, 0u, &out, err, sizeof err);
    CHECK(rc == NVMTL_AIR_NIR_ERR_UNSUPPORTED && out.reason == NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE &&
          strstr(err, "texture2d_array") != NULL,
          "texture2d_array AIR fails closed without GFX_TEX_EXT=1");
    nvmtl_air_nir_graphics_result_free(&out);

    clear_loader_env();
    setenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT", "1", 1);
    rc = try_compile_g2_ps(arr_ll, NULL, 0u, &out, err, sizeof err);
    CHECK(rc != NVMTL_AIR_NIR_OK && out.reason == NULLARC_AIR_NIR_GFX_REASON_ABI_UNAVAILABLE &&
          strstr(err, "texture2d_array") == NULL,
          "texture2d_array AIR admitted past the gate with NVMTL_AIR_COMPILER_GFX_TEX_EXT=1");
    nvmtl_air_nir_graphics_result_free(&out);

    clear_loader_env();
    setenv("NVMTL_AIR_COMPILER_TEX", "1", 1);
    rc = try_compile_g2_ps(arr_ll, NULL, 0u, &out, err, sizeof err);
    CHECK(rc != NVMTL_AIR_NIR_OK && out.reason == NULLARC_AIR_NIR_GFX_REASON_ABI_UNAVAILABLE &&
          strstr(err, "texture2d_array") == NULL,
          "texture2d_array AIR admitted past the gate with NVMTL_AIR_COMPILER_TEX=1");
    nvmtl_air_nir_graphics_result_free(&out);

    /* depth2d on the G2 selection path: refused by default, admitted with GFX_TEX_EXT=1. */
    clear_loader_env();
    rc = try_compile_g2_ps(dep_ll, NULL, 0u, &out, err, sizeof err);
    CHECK(rc == NVMTL_AIR_NIR_ERR_UNSUPPORTED && out.reason == NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE &&
          strstr(err, "depth2d") != NULL,
          "depth2d AIR fails closed without GFX_TEX_EXT=1");
    nvmtl_air_nir_graphics_result_free(&out);

    clear_loader_env();
    setenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT", "1", 1);
    rc = try_compile_g2_ps(dep_ll, NULL, 0u, &out, err, sizeof err);
    CHECK(rc != NVMTL_AIR_NIR_OK && out.reason == NULLARC_AIR_NIR_GFX_REASON_ABI_UNAVAILABLE &&
          strstr(err, "depth2d") == NULL,
          "depth2d AIR admitted past the gate with NVMTL_AIR_COMPILER_GFX_TEX_EXT=1");
    nvmtl_air_nir_graphics_result_free(&out);

    /* FC=1 with an FC spec input on a non-FC module is admitted past the gate too. */
    clear_loader_env();
    setenv("NVMTL_AIR_COMPILER_FC", "1", 1);
    rc = try_compile_g2_ps(plain_ll, &spec, 1u, &out, err, sizeof err);
    CHECK(rc != NVMTL_AIR_NIR_OK && out.reason == NULLARC_AIR_NIR_GFX_REASON_ABI_UNAVAILABLE &&
          strstr(err, "function constants") == NULL,
          "fc_specs input admitted past the gate with NVMTL_AIR_COMPILER_FC=1");
    nvmtl_air_nir_graphics_result_free(&out);

    clear_loader_env();
    free(fc_ll); free(arr_ll); free(dep_ll); free(plain_ll);
}

int main(void)
{
    test_core_caps_and_validator();
    test_runtime_8plus8_encode();
    test_capture_diagnostics();
    test_loader_fc_and_gfx_tex_ext();
    printf("test_wave17_nm2_g2_coverage: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
