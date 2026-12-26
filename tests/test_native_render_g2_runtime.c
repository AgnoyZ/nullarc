/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: MIT
 *
 * test_native_render_g2_runtime.c - Offline ASan+UBSan unit test suite for
 * Native Render G2 (Item 171) runtime opt-in offscreen 3D wiring.
 *
 * Strictly offline: ZERO IOKit calls, ZERO Metal/Vulkan calls, ZERO GPU submissions.
 * Mock Graphics ABI v2 compiler hook + mock submit IO exercise the full
 * validate -> compile -> emit -> invariant-validate -> tail-NOP -> submit path.
 */
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "nvmtl_air_nir_abi.h"
#include "nvmtl_air_nir_loader.h"
#include "nvmtl_g2_standalone_gate.h"
#include "nvmtl_native_async.h"
#include "nvmtl_native_driver.h"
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

/* ---- Test Fixture Constants -------------------------------------------------------------------------------------- */

#define T_PROG            "nvmtl_g2_test"
#define T_VS_ISA_VA       0x000100010000ull
#define T_PS_ISA_VA       0x000100012000ull
#define T_ATTR_RING_VA    0xFFFF800000100000ull
#define T_ATTR_RING_BYTES NVMTL_G2_ATTR_RING_DEFAULT_BYTES
#define T_RT0_VA          0xFFFF800000200000ull
#define T_RT1_VA          0xFFFF800000240000ull
#define T_RT0_VA_A        0x000100200000ull
#define T_VBO_VA          0xFFFF800000300000ull
#define T_VBO_VA_A        0x000100300000ull
#define T_FBO_VA          0xFFFF800000310000ull
#define T_FBO_VA_A        0x000100310000ull
#define T_IBO_VA          0xFFFF800000320000ull
#define T_IBO_VA_A        0x000100320000ull
#define T_D32F_VA         0xFFFF800000800000ull
#define T_D32F_VA_A       0x000100800000ull
#define T_S8_VA           0xFFFF800000900000ull
#define T_S8_VA_A         0x000100900000ull
#define T_D32F_VA_SLACK   0xFFFF800000810000ull /* 64 KiB aligned, different page */
#define T_D32F_VA_UNALIGN 0xFFFF800000800100ull /* 256B aligned, NOT 64 KiB aligned */
#define T_SCRATCH_VA      0x000100800000ull
#define T_FENCE_VA        0x000100A00000ull
#define T_AUX_VA          0xFFFF800000340000ull

#define T_NATIVE_VB       ((void *)(uintptr_t)0x11111111u)
#define T_NATIVE_FB       ((void *)(uintptr_t)0x22222222u)
#define T_NATIVE_IB       ((void *)(uintptr_t)0x33333333u)
#define T_NATIVE_RT       ((void *)(uintptr_t)0x44444444u)
#define T_NATIVE_DEPTH    ((void *)(uintptr_t)0x55555555u)

/* ---- Shader Metadata & Mock Compiler Hook ------------------------------------------------------------------------ */

typedef struct {
    int fail;
    int bad_vs_isa;
    int bad_ps_isa;
    int force_textures;
    int force_ps_textures;   /* PS-only textured shader (VS stays non-textured) */
    int force_n_tex;         /* Wave 15 W15-NM2: >0 overrides PS n_textures (and enables textures) */
    int force_n_samp;        /* Wave 15 W15-NM2: >0 overrides PS n_samplers */
    int force_n_buffers;
    int force_scalars;
    int force_arg_table;
    int force_user_sgprs;    /* -1 = default */
    int force_ps_baryc;      /* -1 = default */
    int force_ps_input_ena;  /* Wave 18C: -1 = default 0x00000002 */
    int force_mrt2;          /* default 0 */
    int force_mrt_n;         /* Wave 16: explicit MRT count 1..4 */
    int force_ps_col_format; /* -1 = default */
    int force_ps_cb_mask;    /* -1 = default */
    int force_late_alloc;    /* default 0 */
    int force_vs_scratch;    /* default 1 (2304 bytes/wave) */
    int force_ps_scratch;    /* default 0 */
    int force_ps_interp;     /* default 0 */
    int force_ps_discard;    /* default 0 */
    int force_vs_exports;    /* default 1 */
    int force_vs_nbuffers;   /* -1 = default */
    int force_ps_nbuffers;   /* -1 = default */
    int force_vs_inputs;     /* default 0: VS [[stage_in]] vertex-input table present */
    uint32_t force_vs_dw0;   /* 0 = default NVMTL_G1_NGG_VS_SGPR_PREFIX_DW0 */
    uint32_t force_pa_cl_vs_out; /* Wave 17B: compiled PA_CL_VS_OUT_CNTL (point_size export) */
    uint32_t force_vs_pos_format; /* Wave 18A: compiled SPI_SHADER_POS_FORMAT (0 => legacy 4) */
    int force_ps_cntl0;          /* Wave 17B: override spi_ps_input_cntl[0] (0 = default) */
    int force_tex_binding_map;   /* Wave 17B: emit has_binding_map with the texture kind below */
    int force_tex_kind;          /* >=0: kind of the first texture slot in the binding map */
    int force_tex_metal_index;   /* >=0: Metal index of the first texture slot */
    /* Wave 18B (Item 272): sparse Metal buffer binding maps for VS/PS. */
    int force_vs_binding_map;
    int force_ps_binding_map;
    uint32_t force_vs_bindings[NULLARC_AIR_NIR_MAX_BUFFERS];
    uint32_t force_ps_bindings[NULLARC_AIR_NIR_MAX_BUFFERS];
    uint32_t force_vs_unused_mask; /* Item 285: explicit !"air.arg_unused" dense buffer slots */
    uint32_t force_ps_unused_mask;
    int calls;
    int vs_calls;
    int ps_calls;
    int last_allow_textures;
} mock_compile_ctx;

static void mock_fill_vs_meta(nvmtl_g1_runtime_compiled_shader *s, const mock_compile_ctx *c)
{
    const int exports = c->force_vs_exports;
    const int nb = (c->force_vs_nbuffers >= 0) ? c->force_vs_nbuffers : 1;
    unsigned us = (unsigned)(nb > 0 ? 2 : 0) + (unsigned)(exports > 0 ? 4 : 0);
    unsigned extra = c->force_textures ? 2u : 0u;
    if (c->force_scalars > 0) extra += (unsigned)c->force_scalars;
    if (c->force_arg_table) us = 2u + (exports > 0 ? 4u : 0u);
    if (c->force_user_sgprs < 0) us += extra;
    if (nb > 1) us += (unsigned)(nb - 1) * 2u;

    memset(s, 0, sizeof *s);
    s->wave_size = 32u;
    s->rsrc1 = 0x082C0003u;
    s->rsrc2 = c->force_vs_scratch ? 0x0000000Du : 0x0000000Cu;
    s->rsrc3 = 0x003FFFFFu;
    s->rsrc4 = c->force_late_alloc ? 0x03810001u : 0x03800001u;
    s->scratch_bytes_per_wave = c->force_vs_scratch
        ? (c->force_vs_scratch > 1 ? (uint32_t)c->force_vs_scratch : 2304u) : 0u;
    s->num_inputs = c->force_vs_inputs ? (uint32_t)c->force_vs_inputs : 0u;
    if (s->num_inputs > 0u) us += 2u;
    if (c->force_user_sgprs >= 0) us = (unsigned)c->force_user_sgprs;
    s->user_sgprs = us;
    s->num_outputs = (uint32_t)(exports > 0 ? 1 : 0);
    s->spi_vs_out_config = exports > 0 ? NVMTL_S_0286C4_VS_EXPORT_COUNT((uint32_t)(exports - 1)) : 0x80u;
    s->spi_shader_pos_format = c->force_vs_pos_format ? c->force_vs_pos_format : 4u;
    s->pa_cl_vs_out_cntl = c->force_pa_cl_vs_out;
    s->vs_param_exports = (uint32_t)(exports > 0 ? exports : 0);
    s->vs_has_attr_ring = exports > 0 ? 1u : 0u;
    s->attr_ring_sgpr_offset = (exports > 0) ? (uint32_t)(nb * 2) : NULLARC_AIR_NIR_GFX_SGPR_NONE;
    s->desc_table_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    s->arg_abi = c->force_arg_table ? NULLARC_AIR_NIR_LAYOUT_ARG_TABLE : NULLARC_AIR_NIR_LAYOUT_DIRECT;
    s->n_buffers = (uint32_t)(nb > 0 ? nb : 0);
    s->n_scalars = (uint32_t)c->force_scalars;
    s->has_textures = (uint32_t)(c->force_textures ? 1 : 0);
    s->n_textures = (uint32_t)(c->force_textures ? 1 : 0);
    s->n_samplers = (uint32_t)(c->force_textures ? 1 : 0);
    /* Item 315 stage 3C: real Graphics ABI v2 output always carries the parsed binding map. Synthetic
     * fixtures default to the dense identity buffer map; sparse/unused overrides stay honoured. */
    s->has_binding_map = 1u;
    s->buffer_unused_mask = c->force_vs_unused_mask;
    for (int b = 0; b < nb && b < (int)NULLARC_AIR_NIR_MAX_BUFFERS; b++)
        s->buffer_binding[b] = (c->force_vs_binding_map && b < (int)(sizeof c->force_vs_bindings / sizeof c->force_vs_bindings[0]))
                                   ? c->force_vs_bindings[b] : (uint32_t)b;
}

static void mock_fill_ps_meta(nvmtl_g1_runtime_compiled_shader *s, const mock_compile_ctx *c)
{
    const int nb = (c->force_ps_nbuffers >= 0) ? c->force_ps_nbuffers : 1;
    unsigned us = (unsigned)(nb > 0 ? 2 : 0);
    const int ps_tex = (c->force_textures || c->force_ps_textures || c->force_n_tex > 0) ? 1 : 0;
    if (ps_tex) us += 2u;
    if (c->force_scalars > 0) us += (unsigned)c->force_scalars;
    if (c->force_arg_table) us = 2u;
    if (nb > 1) us += (unsigned)(nb - 1) * 2u;
    if (c->force_user_sgprs >= 0) us = (unsigned)c->force_user_sgprs;
    const uint32_t interp = (uint32_t)(c->force_ps_interp > 0 ? c->force_ps_interp : 0);

    memset(s, 0, sizeof *s);
    s->wave_size = 32u;
    s->rsrc1 = 0x002C0001u;
    s->rsrc2 = c->force_ps_scratch ? 0x00000009u : 0x00000004u;
    s->rsrc3 = 0x007F003Fu;
    s->rsrc4 = 0x00020000u;
    s->scratch_bytes_per_wave = c->force_ps_scratch
        ? (c->force_ps_scratch > 1 ? (uint32_t)c->force_ps_scratch : 1024u) : 0u;
    s->user_sgprs = us;
    s->spi_ps_input_ena = (c->force_ps_input_ena >= 0) ? (uint32_t)c->force_ps_input_ena : 0x00000002u;
    s->spi_ps_input_addr = s->spi_ps_input_ena;
    s->spi_ps_in_control = 0x00008000u | interp;
    uint32_t mrt_n = (c->force_mrt_n > 0) ? (uint32_t)c->force_mrt_n : (c->force_mrt2 ? 2u : 1u);
    uint32_t mrt_col = 0u, mrt_mask = 0u;
    for (uint32_t mi = 0u; mi < mrt_n && mi < 4u; mi++) {
        mrt_col |= (4u << (mi * 4u));
        mrt_mask |= (0xFu << (mi * 4u));
    }
    s->spi_shader_col_format = (c->force_ps_col_format >= 0)
        ? (uint32_t)c->force_ps_col_format : mrt_col;
    s->cb_shader_mask = (c->force_ps_cb_mask >= 0)
        ? (uint32_t)c->force_ps_cb_mask : mrt_mask;
    s->spi_baryc_cntl = (c->force_ps_baryc >= 0) ? (uint32_t)c->force_ps_baryc : 0x00020000u;
    s->db_shader_control = 0x00000010u | (c->force_ps_discard ? NVMTL_G1_DB_SHADER_KILL_ENABLE : 0u);
    s->spi_ps_input_cntl_count = (interp > 0 || c->force_ps_cntl0) ? (interp > 0 ? interp : 1u) : 0u;
    for (uint32_t i = 0u; i < interp && i < NVMTL_G1_MAX_PS_INPUT_CNTL; i++)
        s->spi_ps_input_cntl[i] = i;
    if (c->force_ps_cntl0) s->spi_ps_input_cntl[0] = (uint32_t)c->force_ps_cntl0;
    s->has_discard = c->force_ps_discard ? 1u : 0u;
    s->has_textures = (uint32_t)ps_tex;
    s->n_textures = (uint32_t)(c->force_n_tex > 0 ? c->force_n_tex : ps_tex);
    s->n_samplers = (uint32_t)(c->force_n_samp > 0 ? c->force_n_samp : ps_tex);
    s->desc_table_sgpr_offset = ps_tex ? (uint32_t)(nb * 2) : NULLARC_AIR_NIR_GFX_SGPR_NONE;
    s->attr_ring_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    s->arg_abi = c->force_arg_table ? NULLARC_AIR_NIR_LAYOUT_ARG_TABLE : NULLARC_AIR_NIR_LAYOUT_DIRECT;
    s->n_buffers = (uint32_t)(nb > 0 ? nb : 0);
    s->n_scalars = (uint32_t)c->force_scalars;
    s->has_binding_map = 1u;
    s->buffer_unused_mask = c->force_ps_unused_mask;
    for (int b = 0; b < nb && b < (int)NULLARC_AIR_NIR_MAX_BUFFERS; b++)
        s->buffer_binding[b] = (c->force_ps_binding_map && b < (int)(sizeof c->force_ps_bindings / sizeof c->force_ps_bindings[0]))
                                   ? c->force_ps_bindings[b] : (uint32_t)b;
    if (ps_tex) {
        const uint32_t nt = s->n_textures, ns = s->n_samplers;
        if (nt + ns <= NVMTL_G1_MAX_TEX_SLOTS) {
            s->tex_slot_count = nt + ns;
            uint32_t k = 0u;
            for (uint32_t t = 0u; t < nt; t++, k++) {
                s->tex_slots[k].kind = (c->force_tex_binding_map && c->force_tex_kind >= 0)
                                           ? (uint32_t)c->force_tex_kind
                                           : NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D;
                s->tex_slots[k].metal_index = (c->force_tex_binding_map && c->force_tex_metal_index >= 0)
                                                  ? (uint32_t)c->force_tex_metal_index : t;
            }
            for (uint32_t j = 0u; j < ns; j++, k++) {
                s->tex_slots[k].kind = NVMTL_G1_TEX_SLOT_KIND_SAMPLER;
                s->tex_slots[k].metal_index = j;
            }
        }
    }
}

static int mock_make_isa(uint8_t **out_isa, uint32_t *out_bytes, uint32_t stage, int bad)
{
    const uint32_t n_dw = (stage == NULLARC_AIR_NIR_STAGE_VERTEX) ? 3u : 2u;
    uint8_t *isa = (uint8_t *)calloc(n_dw, 4u);
    if (!isa) return -1;
    uint32_t *dw = (uint32_t *)(void *)isa;
    if (stage == NULLARC_AIR_NIR_STAGE_VERTEX) {
        dw[0] = bad ? 0x12345678u : NVMTL_G1_NGG_VS_SGPR_PREFIX_DW0;
        dw[1] = 0xD3D10000u;
        dw[2] = NVMTL_GFX11_S_ENDPGM;
    } else {
        dw[0] = bad ? NVMTL_G1_UNCONDITIONAL_DISCARD_DW : 0xD3D10000u;
        dw[1] = NVMTL_GFX11_S_ENDPGM;
    }
    *out_isa = isa;
    *out_bytes = n_dw * 4u;
    return 0;
}

static int mock_compile_graphics(const char *air, uint32_t stage, int allow_textures,
                                 nvmtl_g1_runtime_compiled_shader *out, void *vctx)
{
    mock_compile_ctx *c = (mock_compile_ctx *)vctx;
    (void)air;
    if (!c || !out) return -1;
    c->calls++;
    c->last_allow_textures = allow_textures ? 1 : 0;
    if (c->fail) return -1;
    if (stage == NULLARC_AIR_NIR_STAGE_VERTEX) {
        c->vs_calls++;
        mock_fill_vs_meta(out, c);
        if (mock_make_isa(&out->isa, &out->isa_bytes, stage, c->bad_vs_isa) != 0) return -1;
        if (c->force_vs_dw0 != 0u && !c->bad_vs_isa) {
            uint32_t *dw = (uint32_t *)(void *)out->isa;
            dw[0] = c->force_vs_dw0;
        }
        return 0;
    }
    if (stage == NULLARC_AIR_NIR_STAGE_FRAGMENT) {
        c->ps_calls++;
        mock_fill_ps_meta(out, c);
        if (mock_make_isa(&out->isa, &out->isa_bytes, stage, c->bad_ps_isa) != 0) return -1;
        return 0;
    }
    return -1;
}

static void mock_compile_reset(mock_compile_ctx *c)
{
    memset(c, 0, sizeof *c);
    c->force_user_sgprs = -1;
    c->force_ps_baryc = -1;
    c->force_ps_input_ena = -1;
    c->force_ps_col_format = -1;
    c->force_ps_cb_mask = -1;
    c->force_vs_scratch = 1;
    c->force_vs_exports = 1;
    c->force_vs_nbuffers = -1;
    c->force_ps_nbuffers = -1;
    c->force_vs_inputs = 0;
    c->force_tex_kind = -1;
    c->force_tex_metal_index = -1;
}

/* ---- Mock Submit IO ---------------------------------------------------------------------------------------------- */

typedef struct {
    int fail_register;
    int fail_scratch;
    int fail_submit;
    int misalign_isa_va;
    int short_scratch;
    int misalign_scratch;
    int register_calls;
    int scratch_calls;
    int submit_calls;
    uint64_t next_isa_va;
    uint32_t last_ib_dwords;
    uint32_t *last_ib;
    uint32_t last_ib_cap;
    uint32_t last_tail0;
    uint32_t last_tail1;
    uint32_t n_poison;
    uint64_t last_poison_va[NVMTL_G2_RUNTIME_MAX_POISON];
    uint64_t last_poison_size[NVMTL_G2_RUNTIME_MAX_POISON];
    uint32_t last_scratch_bpw;
    /* Wave 16 W16-NM2: registered ISA history (first 12 dwords of up to 16 ISAs). */
    uint32_t reg_hist[16][12];
    uint32_t reg_ndw[16];
    uint32_t last_scratch_waves;
    uint32_t last_scratch_bytes;
    uint64_t scratch_va;
    uint64_t next_seqno;
    /* Wave 12 W12-NM2: host plane-fill bridge (MTLLoadActionClear on depth/stencil). */
    int fill_calls;
    void *last_fill_buf;
    uint64_t last_fill_offset;
    uint64_t last_fill_bytes;
    uint32_t last_fill_elem;
    uint32_t last_fill_pattern;
    /* Wave 13 W13-NM1: ordered fill history (depth then stencil in a D32F_S8 pass). */
    void *fill_buf_hist[4];
    uint64_t fill_bytes_hist[4];
    uint32_t fill_elem_hist[4];
    uint32_t fill_pattern_hist[4];
    /* Wave 17B: host mapping returned by the mock native_buf_host callback (vertex conversion). */
    void *host_vbo;
    int host_vbo_lookups;
} mock_submit_ctx;

static void mock_submit_reset(mock_submit_ctx *m)
{
    if (m && m->last_ib) free(m->last_ib);
    if (m) memset(m, 0, sizeof *m);
    if (m) {
        m->next_isa_va = T_VS_ISA_VA;
        m->scratch_va = T_SCRATCH_VA;
        m->next_seqno = 42ull;
    }
}

static int mock_register_isa(void *ctx, const uint32_t *isa, uint32_t dwords, uint64_t *out_va)
{
    mock_submit_ctx *m = (mock_submit_ctx *)ctx;
    m->register_calls++;
    if (m->fail_register) return -1;
    if (!isa || dwords == 0u || !out_va) return -1;
    if (m->register_calls >= 1 && m->register_calls <= 16) {
        const uint32_t idx = (uint32_t)(m->register_calls - 1);
        m->reg_ndw[idx] = dwords;
        for (uint32_t i = 0u; i < dwords && i < 12u; i++) m->reg_hist[idx][i] = isa[i];
    }
    *out_va = m->next_isa_va + (m->misalign_isa_va ? 0x80ull : 0ull);
    m->next_isa_va += 0x10000ull;
    return 0;
}

/* Wave 12 W12-NM2: record the host plane-fill request. The real bridge resolves the nvmtl_native_buf mapping;
 * the offline suite only needs to prove the encoder asked for the right plane, span, element size and pattern. */
static int mock_fill_native(void *ctx, void *native_buf, uint64_t byte_offset, uint64_t bytes,
                            uint32_t elem_bytes, uint32_t pattern)
{
    mock_submit_ctx *m = (mock_submit_ctx *)ctx;
    if (!m || !native_buf || bytes == 0ull) return -1;
    if (elem_bytes != 1u && elem_bytes != 2u && elem_bytes != 4u) return -1;
    m->fill_calls++;
    if (m->fill_calls <= 4) {
        m->fill_buf_hist[m->fill_calls - 1] = native_buf;
        m->fill_bytes_hist[m->fill_calls - 1] = bytes;
        m->fill_elem_hist[m->fill_calls - 1] = elem_bytes;
        m->fill_pattern_hist[m->fill_calls - 1] = pattern;
    }
    m->last_fill_buf = native_buf;
    m->last_fill_offset = byte_offset;
    m->last_fill_bytes = bytes;
    m->last_fill_elem = elem_bytes;
    m->last_fill_pattern = pattern;
    return 0;
}

static void *mock_native_buf_host(void *ctx, void *native_buf)
{
    mock_submit_ctx *m = (mock_submit_ctx *)ctx;
    if (!m || !native_buf) return NULL;
    m->host_vbo_lookups++;
    return m->host_vbo;
}

static int mock_alloc_scratch(void *ctx, uint32_t bpw, uint32_t waves, uint64_t *out_va, uint32_t *out_bytes)
{    mock_submit_ctx *m = (mock_submit_ctx *)ctx;
    m->scratch_calls++;
    m->last_scratch_bpw = bpw;
    m->last_scratch_waves = waves;
    if (m->fail_scratch) return -1;
    if (!out_va || !out_bytes || waves == 0u) return -1;
    const uint64_t need = (uint64_t)bpw * (uint64_t)waves;
    if (need > 0x7FFFFFFFull) return -1;
    const uint32_t out_bytes_val = m->short_scratch
        ? (uint32_t)(need > 1024ull ? need - 1024ull : 0ull) : (uint32_t)need;
    *out_va = m->scratch_va + (m->misalign_scratch ? 0x80ull : 0ull);
    *out_bytes = out_bytes_val;
    m->last_scratch_bytes = out_bytes_val;
    return 0;
}

static int mock_submit_ib(void *ctx, const uint32_t *ib, uint32_t dwords,
                          const uint64_t *poison_va, const uint64_t *poison_size, uint32_t n_poison,
                          uint64_t *out_seqno)
{
    mock_submit_ctx *m = (mock_submit_ctx *)ctx;
    m->submit_calls++;
    if (m->fail_submit) return -1;
    if (!ib || dwords < 2u || !out_seqno) return -1;
    free(m->last_ib);
    m->last_ib = (uint32_t *)malloc((size_t)dwords * sizeof(uint32_t));
    if (!m->last_ib) return -1;
    memcpy(m->last_ib, ib, (size_t)dwords * sizeof(uint32_t));
    m->last_ib_dwords = dwords;
    m->last_ib_cap = dwords;
    m->last_tail0 = ib[dwords - 2u];
    m->last_tail1 = ib[dwords - 1u];
    m->n_poison = n_poison;
    for (uint32_t i = 0u; i < n_poison && i < NVMTL_G2_RUNTIME_MAX_POISON; i++) {
        m->last_poison_va[i] = poison_va ? poison_va[i] : 0ull;
        m->last_poison_size[i] = poison_size ? poison_size[i] : 0ull;
    }
    *out_seqno = m->next_seqno;
    m->next_seqno++;
    return 0;
}

/* ---- Gate & Telemetry Fixtures ----------------------------------------------------------------------------------- */

static void configure_active(void)
{
    nvmtl_g2_runtime_configure(T_PROG, "native", T_PROG, NULL, "1", NULL, 1);
}

static void test_gate_contract(void)
{
    nvmtl_g2_runtime_gate g;

    /* Default / unset / radv / shadow: inactive, effective RADV. */
    CHECK(nvmtl_g2_runtime_parse_gate(T_PROG, NULL, NULL, NULL, NULL, NULL, &g) == 0,
          "gate unset inactive");
    CHECK(g.active == 0 && g.g2_requested == 0 &&
          g.g1.gate.effective_mode == NVMTL_G1_BACKEND_RADV &&
          (g.g1.gate.gate_refusal_mask & NVMTL_G1_FB_GATE_DISABLED) != 0ull,
          "gate unset => RADV + disabled mask");
    CHECK(nvmtl_g2_runtime_parse_gate(T_PROG, "radv", T_PROG, NULL, "1", NULL, &g) == 0 && !g.active,
          "gate radv inactive even with G2=1 and allow match");
    CHECK(nvmtl_g2_runtime_parse_gate(T_PROG, "shadow", T_PROG, NULL, "1", NULL, &g) == 0 && !g.active,
          "gate shadow inactive");

    /* Native + allow exact match, but G2 not requested => G1-only / G2 inactive (default OFF). */
    CHECK(nvmtl_g2_runtime_parse_gate(T_PROG, "native", T_PROG, NULL, NULL, NULL, &g) == 0,
          "gate G2 unset inactive");
    CHECK(g.active == 0 && g.g2_requested == 0 &&
          g.g1.gate.effective_mode == NVMTL_G1_BACKEND_RADV,
          "G2 unset forces RADV even when G1 native/env eager");
    CHECK(nvmtl_g2_runtime_parse_gate(T_PROG, "native", T_PROG, NULL, "0", NULL, &g) == 0 && !g.active,
          "NVMTL_RENDER_G2=0 inactive");
    CHECK(nvmtl_g2_runtime_parse_gate(T_PROG, "native", T_PROG, NULL, "yes", NULL, &g) == 0 && !g.active,
          "NVMTL_RENDER_G2 non-exact '1' inactive");

    /* Wildcards and mismatched process names rejected. */
    CHECK(nvmtl_g2_runtime_parse_gate(T_PROG, "native", "*", NULL, "1", NULL, &g) == 0 && !g.active,
          "wildcard allow proc rejected");
    CHECK(nvmtl_g2_runtime_parse_gate(T_PROG, "native", "other_proc", NULL, "1", NULL, &g) == 0 && !g.active,
          "mismatched allow proc rejected");
    CHECK(nvmtl_g2_runtime_parse_gate(T_PROG, "native", "nvmtl_g2_test,other", NULL, "1", NULL, &g) == 1 &&
          g.active, "exact comma allowlist match active");
    CHECK(nvmtl_g2_runtime_parse_gate("nvmtl_g2_test_extra", "native", T_PROG, NULL, "1", NULL, &g) == 0 &&
          !g.active, "prefix/suffix allow proc must not match");

    /* Kill switch overrides everything. */
    CHECK(nvmtl_g2_runtime_parse_gate(T_PROG, "native", T_PROG, "1", "1", NULL, &g) == 0 && !g.active,
          "kill switch NVMTL_NO_NATIVE_RENDER=1 overrides");
    CHECK(g.g1.gate.effective_mode == NVMTL_G1_BACKEND_RADV, "kill switch forces RADV");

    /* Alias NVMTL_RENDER_G2_ENABLE=1 accepted. */
    CHECK(nvmtl_g2_runtime_parse_gate(T_PROG, "native", T_PROG, NULL, NULL, "1", &g) == 1 && g.active,
          "alias NVMTL_RENDER_G2_ENABLE=1 active");

    /* Full active: G1 contract holds + g2_requested. */
    CHECK(nvmtl_g2_runtime_parse_gate(T_PROG, "native", T_PROG, NULL, "1", NULL, &g) == 1 &&
          g.active && g.g2_requested == 1 &&
          g.g1.gate.effective_mode == NVMTL_G1_BACKEND_NATIVE &&
          g.g1.gate.gate_refusal_mask == NVMTL_G1_FB_NONE,
          "full G2 gate active with clean refusal mask");

    /* Cached fast path via configure. */
    configure_active();
    nvmtl_g2_runtime_gate_get(&g);
    CHECK(g.active == 1 && nvmtl_g2_runtime_enabled() == 1, "configure active caches fast path 1");
    nvmtl_g2_runtime_configure(T_PROG, "radv", T_PROG, NULL, "1", NULL, 1);
    CHECK(nvmtl_g2_runtime_enabled() == 0, "configure radv caches fast path 0");
    nvmtl_g2_runtime_configure(T_PROG, "native", T_PROG, NULL, NULL, NULL, 1);
    CHECK(nvmtl_g2_runtime_enabled() == 0, "configure G1-only (G2 unset) caches fast path 0");
    nvmtl_g2_runtime_reset_cache();
    CHECK(nvmtl_g2_runtime_state_cached == -1, "reset_cache invalidates fast path");
    /* Restore active for downstream tests. */
    configure_active();
}

static void test_telemetry_and_format_stats(void)
{
    nvmtl_g2_runtime_stats st;
    char buf[1024];

    nvmtl_g2_runtime_stats_reset();
    nvmtl_g2_runtime_stats_get(&st);
    CHECK(st.g2_attempts == 0 && st.g2_submits == 0 && st.g2_fallbacks == 0, "stats reset zero");

    nvmtl_g2_runtime_note_attempt_fallback(NVMTL_G2_FB_UNSUPPORTED_STATE | NVMTL_G2_FB_UNSUPPORTED_FORMAT);
    nvmtl_g2_runtime_note_attempt_refusal(NVMTL_G2_FB_GATE_OFF);
    nvmtl_g2_runtime_note_attempt_hit(3u, 2u, 1u, 3u);
    nvmtl_g2_runtime_stats_get(&st);
    CHECK(st.g2_attempts == 1 && st.g2_submits == 1 && st.g2_fallbacks == 2, "telemetry counters");
    CHECK(st.g2_draws == 3 && st.g2_indexed_draws == 2 && st.g2_depth_stencil_draws == 1 &&
          st.g2_mrt_draws == 3, "telemetry draw counters");
    CHECK(st.fallback_reason_hist[NVMTL_G2_FB_BIT_UNSUPPORTED_STATE] == 1 &&
          st.fallback_reason_hist[NVMTL_G2_FB_BIT_UNSUPPORTED_FORMAT] == 1 &&
          st.fallback_reason_hist[NVMTL_G2_FB_BIT_GATE_OFF] == 1 &&
          st.fallback_reason_hist[NVMTL_G2_FB_BIT_IO_OR_SUBMIT] == 0, "telemetry hist");

    const size_t n = nvmtl_g2_runtime_format_stats(&st, buf, sizeof buf);
    CHECK(n > 0 && n < sizeof buf, "format_stats length");
    CHECK(strstr(buf, "g2_attempts=1") != NULL && strstr(buf, "g2_submits=1") != NULL &&
          strstr(buf, "g2_fallbacks=2") != NULL && strstr(buf, "g2_draws=3") != NULL &&
          strstr(buf, "g2_indexed_draws=2") != NULL && strstr(buf, "g2_depth_stencil_draws=1") != NULL &&
          strstr(buf, "g2_mrt_draws=3") != NULL, "format_stats primary keys");
    CHECK(strstr(buf, "g2_fallback_gate_off=1") != NULL &&
          strstr(buf, "g2_fallback_depth_unaligned_or_linear=0") != NULL &&
          strstr(buf, "g2_fallback_unsupported_mrt=0") != NULL &&
          strstr(buf, "g2_fallback_unsupported_format=1") != NULL &&
          strstr(buf, "g2_fallback_unsupported_state=1") != NULL &&
          strstr(buf, "g2_fallback_shader_compile_reject=0") != NULL &&
          strstr(buf, "g2_fallback_invariant_reject=0") != NULL &&
          strstr(buf, "g2_fallback_null_or_malformed=0") != NULL &&
          strstr(buf, "g2_fallback_io_or_submit=0") != NULL, "format_stats fallback hist keys");
    CHECK(nvmtl_g2_runtime_format_stats(NULL, buf, sizeof buf) == 0 && buf[0] == '\0',
          "format_stats null struct");
    nvmtl_g2_runtime_stats_reset();
}

static void test_compiler_hook(void)
{
    nvmtl_g1_runtime_compiled_shader out;
    mock_compile_ctx mc;
    nvmtl_g2_runtime_stats st;

    /* Happy path: VS + PS compile, allow_textures=0 always, metadata propagated. */
    mock_compile_reset(&mc);
    mock_compile_ctx mc_src = mc;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile_graphics, &mc_src);
    nvmtl_g2_runtime_stats_reset();

    CHECK(nvmtl_g2_runtime_compile_graphics_air("vs_air", NULLARC_AIR_NIR_STAGE_VERTEX, &out) == 0,
          "G2 hook VS compile ok");
    CHECK(mc_src.vs_calls == 1 && mc_src.last_allow_textures == 0, "G2 hook forces allow_textures=0 for VS");
    CHECK(out.isa != NULL && out.isa_bytes == 12u && out.user_sgprs == 6u && out.n_buffers == 1u &&
          out.vs_param_exports == 1u && out.arg_abi == NULLARC_AIR_NIR_LAYOUT_DIRECT,
          "G2 hook VS metadata");
    nvmtl_g1_runtime_compiled_shader_free(&out);

    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps_air", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == 0,
          "G2 hook PS compile ok");
    CHECK(mc_src.ps_calls == 1 && mc_src.last_allow_textures == 1, "G2 hook allows PS textures (Wave 7C) while VS stays 0");
    CHECK(out.spi_baryc_cntl == 0x00020000u && out.user_sgprs == 2u && out.n_buffers == 1u &&
          out.spi_shader_col_format == 4u && out.cb_shader_mask == 0xFu, "G2 hook PS metadata");
    nvmtl_g1_runtime_compiled_shader_free(&out);

    nvmtl_g2_runtime_stats_get(&st);
    CHECK(st.g2_compile_attempts == 2 && st.g2_compile_rejects == 0, "compile telemetry attempts/rejects");

    /* Bad inputs rejected with compile_rejects counter. */
    CHECK(nvmtl_g2_runtime_compile_graphics_air(NULL, NULLARC_AIR_NIR_STAGE_VERTEX, &out) == -1,
          "G2 hook null air rejected");
    CHECK(nvmtl_g2_runtime_compile_graphics_air("air", 1u, &out) == -1, "G2 hook compute stage rejected");
    CHECK(nvmtl_g2_runtime_compile_graphics_air("air", NULLARC_AIR_NIR_STAGE_VERTEX, NULL) == -1,
          "G2 hook null out rejected");

    /* PS baryc must be exactly 0x00020000. */
    mock_compile_reset(&mc);
    mc.force_ps_baryc = 0x00000000;
    mock_compile_ctx mc_baryc = mc;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile_graphics, &mc_baryc);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == -1,
          "G2 hook rejects PS spi_baryc_cntl != 0x20000");
    mock_compile_reset(&mc);
    mc.force_ps_baryc = 0x000A0000;
    mock_compile_ctx mc_baryc2 = mc;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile_graphics, &mc_baryc2);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == -1,
          "G2 hook rejects PS spi_baryc_cntl 0xA0000");

    /* Wave 18C W18C-NM2 (Item 273): SPI_BARYC_CNTL whitelist {SAMPLE 0x00020000, CENTER 0x00000000
     * only with POS_FLOAT_ENA 0x00000F00}; every other bit fails closed with exact hex/ENA/count detail. */
    mock_compile_reset(&mc);
    mc.force_ps_baryc = 0x00000000;
    mc.force_ps_input_ena = 0x00000F02;
    mock_compile_ctx mc_baryc_center = mc;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile_graphics, &mc_baryc_center);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == 0 &&
          out.spi_baryc_cntl == 0x00000000u && out.spi_ps_input_ena == 0x00000F02u,
          "G2 hook accepts PS SPI_BARYC_CNTL=0 with POS_FLOAT_ENA");
    if (out.isa) nvmtl_g1_runtime_compiled_shader_free(&out);
    {
        static const uint32_t bad_baryc[] = { 0x00010000u, 0x00030000u, 0x00100000u, 0x01000000u };
        for (size_t bi = 0; bi < sizeof bad_baryc / sizeof bad_baryc[0]; bi++) {
            mock_compile_reset(&mc);
            mc.force_ps_baryc = (int)bad_baryc[bi];
            mc.force_ps_input_ena = 0x00000F02;
            mock_compile_ctx mc_bad = mc;
            nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile_graphics, &mc_bad);
            const int rc_bad = nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out);
            const char *berr = nvmtl_g2_runtime_last_compile_error();
            CHECK(rc_bad == -1 && berr && strstr(berr, "PS SPI_BARYC_CNTL=0x") != NULL &&
                  strstr(berr, "SPI_PS_INPUT_ENA=0x") != NULL && strstr(berr, "n_tex=") != NULL &&
                  strstr(berr, "n_samp=") != NULL && strstr(berr, "n_buf=") != NULL &&
                  strstr(berr, "n_inputs=") != NULL && strstr(berr, "user_sgprs=") != NULL,
                  "G2 hook rejects non-whitelist PS SPI_BARYC_CNTL bits with hex/ENA/count diagnostic");
        }
    }
    /* CENTER without POS_FLOAT_ENA is still rejected (default ENA 0x2 has no POS bits). */
    mock_compile_reset(&mc);
    mc.force_ps_baryc = 0x00000000;
    mock_compile_ctx mc_baryc_center_nopos = mc;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile_graphics, &mc_baryc_center_nopos);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == -1 &&
          nvmtl_g2_runtime_last_compile_error() &&
          strstr(nvmtl_g2_runtime_last_compile_error(), "PS SPI_BARYC_CNTL=0x00000000 SPI_PS_INPUT_ENA=0x00000002") != NULL,
          "G2 hook rejects PS SPI_BARYC_CNTL=0 without POS_FLOAT_ENA with exact hex values");

    /* Textures: VS stays fail-closed; a PS with exactly 1 texture + 1 sampler + 4 user SGPRs is accepted. */
    mock_compile_reset(&mc);
    mc.force_textures = 1;
    mock_compile_ctx mc_tex = mc;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile_graphics, &mc_tex);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("vs", NULLARC_AIR_NIR_STAGE_VERTEX, &out) == -1,
          "G2 hook rejects textured VS");
    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == 0,
          "G2 hook accepts textured PS (1 texture + 1 sampler + 4 user SGPRs)");
    if (out.isa) nvmtl_g1_runtime_compiled_shader_free(&out);

    /* n_buffers 0..8 accepted; > 8 rejected (Wave 10 W10-NM1 multi-buffer). */
    mock_compile_reset(&mc);
    mc.force_vs_nbuffers = 2;
    mc.force_ps_nbuffers = 2;
    mock_compile_ctx mc_nb = mc;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile_graphics, &mc_nb);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("vs", NULLARC_AIR_NIR_STAGE_VERTEX, &out) == 0,
          "G2 hook accepts VS n_buffers=2");
    if (out.isa) nvmtl_g1_runtime_compiled_shader_free(&out);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == 0,
          "G2 hook accepts PS n_buffers=2");
    if (out.isa) nvmtl_g1_runtime_compiled_shader_free(&out);
    mock_compile_reset(&mc);
    mc.force_vs_nbuffers = 9;
    mc.force_ps_nbuffers = 9;
    mock_compile_ctx mc_nb9 = mc;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile_graphics, &mc_nb9);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("vs", NULLARC_AIR_NIR_STAGE_VERTEX, &out) == -1,
          "G2 hook rejects VS n_buffers > 8");
    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == -1,
          "G2 hook rejects PS n_buffers > 8");

    /* VS attr-ring export requires buffer + 6 user SGPRs. */
    mock_compile_reset(&mc);
    mc.force_vs_nbuffers = 0;
    mock_compile_ctx mc_attr0 = mc;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile_graphics, &mc_attr0);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("vs", NULLARC_AIR_NIR_STAGE_VERTEX, &out) == -1,
          "G2 hook rejects attr-ring VS with no buffer BDA");

    /* Scalars / arg-table layouts rejected. */
    mock_compile_reset(&mc);
    mc.force_scalars = 2;
    mock_compile_ctx mc_sc = mc;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile_graphics, &mc_sc);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("vs", NULLARC_AIR_NIR_STAGE_VERTEX, &out) == -1,
          "G2 hook rejects VS scalar arguments");
    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == -1,
          "G2 hook rejects PS scalar arguments");

    mock_compile_reset(&mc);
    mc.force_arg_table = 1;
    mock_compile_ctx mc_at = mc;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile_graphics, &mc_at);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("vs", NULLARC_AIR_NIR_STAGE_VERTEX, &out) == -1,
          "G2 hook rejects VS arg-table layout");
    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == -1,
          "G2 hook rejects PS arg-table layout");

    /* user_sgprs == 1 rejected, mismatched layout rejected. */
    mock_compile_reset(&mc);
    mc.force_user_sgprs = 1;
    mock_compile_ctx mc_u1 = mc;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile_graphics, &mc_u1);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("vs", NULLARC_AIR_NIR_STAGE_VERTEX, &out) == -1,
          "G2 hook rejects user_sgprs == 1");
    mock_compile_reset(&mc);
    mc.force_user_sgprs = 8;
    mock_compile_ctx mc_u8 = mc;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile_graphics, &mc_u8);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("vs", NULLARC_AIR_NIR_STAGE_VERTEX, &out) == -1,
          "G2 hook rejects VS user_sgprs != direct layout size");

    /* Underlying compiler failure surfaces as reject. */
    mock_compile_reset(&mc);
    mc.fail = 1;
    mock_compile_ctx mc_fail = mc;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile_graphics, &mc_fail);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("vs", NULLARC_AIR_NIR_STAGE_VERTEX, &out) == -1,
          "G2 hook compiler failure rejected");

    nvmtl_g2_runtime_stats_get(&st);
    CHECK(st.g2_compile_rejects >= 12, "compile rejects telemetry incremented");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
}

/* ---- Test Rig & IB Inspection Helpers ---------------------------------------------------------------------------- */

typedef struct {
    uint32_t n_color;          /* 0, 1, 2, or >2 for MRT rejection */
    uint32_t color_fmt0;
    uint32_t color_fmt1;
    int depth_mode;            /* 0 none, 1 D32F, 2 separate D32F_S8, 3 combined D32F_S8, 4 unaligned D32F */
    int indexed_mode;          /* 0 non-indexed, 1 UInt16, 2 UInt32 */
    int with_vbo;
    int with_fbo;
    int load_clear;            /* color loadAction=Clear */
    int clear_nan;             /* Wave 16: non-finite color clear value */
    int clear_color_set;       /* Wave 16: use clear_color[4] */
    float clear_color[4];
    uint32_t rt_w;
    uint32_t rt_h;
    int draw_count;
    int pipe_color_att_count_override; /* 0 = use n_color */
    uint32_t pipe_sample_count;        /* 0 = 1 */
    int pipe_tess, pipe_fbfetch, pipe_storage, pipe_vdesc;
    int color_has_resolve;
    uint32_t color_sample_count;       /* 0 = 1 */
    int depth_has_resolve;
    uint32_t depth_sample_count;       /* 0 = 1 */
    int depth_load_clear;
    int depth_stencil_load_clear;
    int depth_unalign_s;
    uint64_t depth_z_va;
    uint64_t depth_s_va;
    int depth_no_native;
    uint32_t vbo_stride;
    uint64_t vbo_size;
    uint64_t vbo_offset;
    int vbo_no_native;
    uint64_t fbo_size;
    uint64_t fbo_offset;
    int fbo_no_native;
    uint64_t vertex_start;
    uint32_t vertex_count;
    int64_t base_vertex;
    uint64_t base_instance;
    uint32_t instance_count;   /* Wave 14: > 1 exercises PKT3_NUM_INSTANCES / instanced draws */
    uint32_t index_count;
    uint64_t ibo_offset;
    uint64_t ibo_buf_size;
    uint32_t ibo_storage;      /* Item 295: captured NVMTL_G2_BUF_STORAGE_* for offline IBO diagnostic tests */
    int ibo_flag_managed;      /* Item 298: model ObjC ibo_is_managed/ibo_managed_mirror capture */
    int ibo_flag_private;
    void *ibo_managed_mirror;
    void *ibo_private_mirror;
    int ibo_no_native;
    int ibo_unalign;
    int no_pipeline;
    int defer_end;
    uint32_t pipe_fmt0;        /* 0 = color_fmt0 */
    uint32_t pipe_fmt1;        /* 0 = color_fmt1 */
    int indirect_draw;
    int tess_draw;
    int prim_set;
    uint32_t prim_type;
    int zero_vertex_count;
    int zero_index_count;
    int zero_instance_count;
    int color_va_unalign;
    int color_pitch_unalign;
    int mrt1_dim_bad;
    /* Extended state hooks for register-mapping and fail-closed matrix tests. */
    int set_cull;
    uint32_t cull;
    int set_winding;
    uint32_t winding;
    int set_vp;
    nvmtl_g2_viewport_t vp;
    int set_sc;
    nvmtl_g2_scissor_t sc;
    int set_line_fill;
    int set_depth_bias;
    int set_blend_color;
    float blend_color[4];
    int vis_or_counter; /* 1 = visibility, 2 = counter */
    int set_depth_clip;
    uint32_t clip_mode;
    int set_ds;
    nvmtl_g2_runtime_depth_stencil ds;
    int set_refs;
    uint32_t front_ref;
    uint32_t back_ref;
    int set_pipe;
    nvmtl_g2_runtime_pipeline pipe;
    int clear_pipe;
    int empty_vs_air;
    int note_color_store2;
    int note_depth_store2;
    int note_stencil_store2;
    int pass_custom_samples;
    int pass_array_len2;
    int pass_visibility;
    int pass_prior_encoder;
    int depth_override;
    /* Wave 9A W9-NATIVE: real AIR text overrides for the AIR -> NIR Graphics ABI v2 bridge tests. */
    const char *vs_air_text;
    const char *ps_air_text;
} scene_opts;

static void scene_opts_defaults(scene_opts *o)
{
    memset(o, 0, sizeof *o);
    o->n_color = 1u;
    o->color_fmt0 = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    o->color_fmt1 = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
    o->with_vbo = 1;
    o->with_fbo = 1;
    o->rt_w = 64u;
    o->rt_h = 64u;
    o->draw_count = 1;
}

typedef struct {
    mock_compile_ctx mc;
    mock_submit_ctx m;
    nvmtl_g2_runtime_submit_io io;
    nvmtl_g2_runtime_capture *cap;
    nvmtl_g2_runtime_submit_result res;
} test_rig;

static void rig_init(test_rig *r)
{
    memset(r, 0, sizeof *r);
    mock_compile_reset(&r->mc);
    mock_submit_reset(&r->m);
}

static void rig_destroy(test_rig *r)
{
    if (r->cap) nvmtl_g2_runtime_capture_destroy(r->cap);
    r->cap = NULL;
    if (r->m.last_ib) free(r->m.last_ib);
    r->m.last_ib = NULL;
}

static void rig_install_hook(test_rig *r)
{
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile_graphics, &r->mc);
}

static void rig_fill_io(test_rig *r)
{
    r->io.register_isa = mock_register_isa;
    r->io.alloc_scratch = mock_alloc_scratch;
    r->io.submit_ib = mock_submit_ib;
    r->io.fill_native = mock_fill_native;
    r->io.native_buf_host = mock_native_buf_host;
    r->io.ctx = &r->m;
    r->io.attr_ring_va = T_ATTR_RING_VA;
    r->io.attr_ring_bytes = T_ATTR_RING_BYTES;
    r->io.fence_va = 0ull;
    r->io.fence_seq = 0ull;
}

static uint32_t g2_test_f32_bits(float f)
{
    uint32_t v = 0u;
    memcpy(&v, &f, sizeof v);
    return v;
}

static uint32_t color_bpp_for_fmt(uint32_t fmt)
{    switch (fmt) {
    case NVMTL_G2_MTL_PIXEL_FORMAT_R8_UNORM: return 1u;
    case NVMTL_G2_MTL_PIXEL_FORMAT_RG8_UNORM: return 2u;
    case NVMTL_G2_MTL_PIXEL_FORMAT_RGBA16_FLOAT: return 8u;
    case NVMTL_G2_MTL_PIXEL_FORMAT_RGBA32_FLOAT: return 16u;
    default: return 4u;
    }
}

static void fill_color_att(nvmtl_g2_runtime_color_attachment *ca, uint64_t va, uint64_t va_a,
                           uint32_t fmt, uint32_t w, uint32_t h, uint32_t pitch)
{
    memset(ca, 0, sizeof *ca);
    ca->gpu_va = va;
    ca->vmid_a_va = va_a;
    ca->vmid_a_bytes = (uint64_t)pitch * (uint64_t)h;
    ca->native_buf = T_NATIVE_RT;
    ca->native_buf_va = va;
    ca->native_buf_size = (uint64_t)pitch * (uint64_t)h;
    ca->width = w;
    ca->height = h;
    ca->pitch_bytes = pitch;
    ca->format = fmt;
    ca->sample_count = 1u;
    ca->load_action = NVMTL_G2_MTL_LOAD_DONT_CARE;
    ca->store_action = NVMTL_G2_MTL_STORE_STORE;
    ca->has_resolve = 0;
    ca->clear_color[0] = 0.0f;
    ca->clear_color[1] = 0.0f;
    ca->clear_color[2] = 0.0f;
    ca->clear_color[3] = 1.0f;
}

static void fill_depth_att(nvmtl_g2_runtime_depth_attachment *da, int depth_mode, uint32_t w, uint32_t h)
{
    memset(da, 0, sizeof *da);
    da->present = 1;
    if (depth_mode == 2) {
        da->z_gpu_va = T_D32F_VA;
        da->z_vmid_a_va = T_D32F_VA_A;
        da->z_vmid_a_bytes = (uint64_t)w * h * 4ull;
        da->z_native_buf = T_NATIVE_DEPTH;
        da->z_native_buf_va = T_D32F_VA;
        da->z_native_buf_size = (uint64_t)w * h * 4ull;
        da->stencil_gpu_va = T_S8_VA;
        da->stencil_vmid_a_va = T_S8_VA_A;
        da->stencil_vmid_a_bytes = (uint64_t)w * h;
        da->stencil_native_buf = (void *)(uintptr_t)0x55555556u;
        da->stencil_native_buf_va = T_S8_VA;
        da->stencil_native_buf_size = (uint64_t)w * h;
        da->stencil_separate = 1;
        da->format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
        da->stencil_format = NVMTL_G2_MTL_PIXEL_FORMAT_STENCIL8;
    } else if (depth_mode == 3) {
        da->z_gpu_va = T_D32F_VA;
        da->z_native_buf = T_NATIVE_DEPTH;
        da->z_native_buf_va = T_D32F_VA;
        da->z_native_buf_size = (uint64_t)w * h * 8ull;
        da->stencil_separate = 0;
        da->format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8;
        da->stencil_format = 0u;
    } else if (depth_mode == 4) {
        da->z_gpu_va = T_D32F_VA_UNALIGN;
        da->z_native_buf = T_NATIVE_DEPTH;
        da->z_native_buf_va = T_D32F_VA_UNALIGN;
        da->z_native_buf_size = (uint64_t)w * h * 4ull;
        da->format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    } else {
        da->z_gpu_va = T_D32F_VA;
        da->z_vmid_a_va = T_D32F_VA_A;
        da->z_vmid_a_bytes = (uint64_t)w * h * 4ull;
        da->z_native_buf = T_NATIVE_DEPTH;
        da->z_native_buf_va = T_D32F_VA;
        da->z_native_buf_size = (uint64_t)w * h * 4ull;
        da->format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    }
    da->width = w;
    da->height = h;
    da->sample_count = 1u;
    da->load_action = NVMTL_G2_MTL_LOAD_DONT_CARE;
    da->store_action = NVMTL_G2_MTL_STORE_DONT_CARE;
    da->stencil_load_action = NVMTL_G2_MTL_LOAD_DONT_CARE;
    da->stencil_store_action = NVMTL_G2_MTL_STORE_DONT_CARE;
    da->clear_depth = 1.0f;
    da->clear_stencil = 0u;
}

static void rig_begin(test_rig *r, const scene_opts *o)
{
    configure_active();
    mock_compile_reset(&r->mc);
    mock_submit_reset(&r->m);
    r->cap = nvmtl_g2_runtime_capture_create();
    if (!r->cap) return;
    if (o->n_color == 2u) r->mc.force_mrt2 = 1;

    nvmtl_g2_runtime_capture_set_pass_info(r->cap, o->n_color, o->depth_mode != 0,
                                           o->depth_mode == 2,
                                           o->pass_custom_samples ? 1 : 0,
                                           o->rt_w, o->rt_h,
                                           o->pass_array_len2 ? 2u : 1u,
                                           o->pass_visibility ? 1 : 0,
                                           o->pass_prior_encoder ? 1 : 0);
    for (uint32_t i = 0u; i < o->n_color && i < NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS; i++) {
        const uint32_t fmt = (i == 0u) ? o->color_fmt0 : o->color_fmt1;
        const uint32_t bpp = color_bpp_for_fmt(fmt);
        const uint64_t va = (i == 0u) ? T_RT0_VA : T_RT1_VA;
        const uint64_t va_a = (i == 0u) ? T_RT0_VA_A : (T_RT0_VA_A + 0x40000ull);
        nvmtl_g2_runtime_color_attachment ca;
        uint32_t pitch = (o->rt_w * bpp + 255u) & ~255u;
        if (o->color_pitch_unalign) pitch += 4u;
        fill_color_att(&ca, va, va_a, fmt, o->rt_w, o->rt_h, pitch);
        if (i == 0u && o->color_va_unalign) ca.gpu_va += 0x80ull;
        if (i == 1u && o->mrt1_dim_bad) ca.width = o->rt_w - 1u;
        if (o->load_clear) ca.load_action = NVMTL_G2_MTL_LOAD_CLEAR;
        if (o->clear_nan) ca.clear_color[0] = NAN;
        if (o->clear_color_set) memcpy(ca.clear_color, o->clear_color, sizeof ca.clear_color);
        if (o->color_has_resolve) ca.has_resolve = 1;
        if (o->color_sample_count != 0u) ca.sample_count = o->color_sample_count;
        nvmtl_g2_runtime_capture_set_color_attachment(r->cap, i, &ca);
    }
    if (o->depth_mode != 0) {
        nvmtl_g2_runtime_depth_attachment da;
        fill_depth_att(&da, o->depth_mode, o->rt_w, o->rt_h);
        if (o->depth_z_va != 0ull) {
            da.z_gpu_va = o->depth_z_va;
            da.z_native_buf_va = o->depth_z_va;
        }
        if (o->depth_s_va != 0ull) {
            da.stencil_gpu_va = o->depth_s_va;
            da.stencil_native_buf_va = o->depth_s_va;
        }
        if (o->depth_unalign_s && da.stencil_gpu_va != 0ull)
            da.stencil_gpu_va = da.stencil_gpu_va + 0x100ull;
        if (o->depth_no_native) {
            da.z_native_buf = NULL;
            da.stencil_native_buf = NULL;
        }
        if (o->depth_load_clear) da.load_action = NVMTL_G2_MTL_LOAD_CLEAR;
        if (o->depth_stencil_load_clear) da.stencil_load_action = NVMTL_G2_MTL_LOAD_CLEAR;
        if (o->depth_has_resolve) da.has_resolve = 1;
        if (o->depth_sample_count != 0u) da.sample_count = o->depth_sample_count;
        if (o->depth_override == 1) {
            da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH16_UNORM;
            da.stencil_format = 0u;
            da.stencil_separate = 0;
        } else if (o->depth_override == 2) {
            da.clear_depth = NAN;
        } else if (o->depth_override == 3) {
            da.width = o->rt_w - 1u;
        } else if (o->depth_override == 4) {
            da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8;
            da.stencil_format = 0u;
            da.stencil_separate = 0;
        } else if (o->depth_override == 5) {
            da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH24_UNORM_STENCIL8;
            da.stencil_format = 0u;
            da.stencil_separate = 0;
        } else if (o->depth_override == 6) {
            da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
            da.stencil_format = NVMTL_G2_MTL_PIXEL_FORMAT_STENCIL8;
            da.stencil_separate = 1;
            da.stencil_gpu_va = 0ull;
            da.stencil_native_buf = NULL;
            da.stencil_native_buf_va = 0ull;
            da.stencil_native_buf_size = 0ull;
        } else if (o->depth_override == 7) {
            da.clear_depth = 0.5f;
        }
        nvmtl_g2_runtime_capture_set_depth_attachment(r->cap, &da);
    }

    if (!o->no_pipeline) {
        nvmtl_g2_runtime_pipeline pd;
        if (o->set_pipe) {
            pd = o->pipe;
        } else {
            memset(&pd, 0, sizeof pd);
            pd.color_attachment_count = (o->pipe_color_att_count_override != 0)
                ? (uint32_t)o->pipe_color_att_count_override : o->n_color;
            pd.sample_count = (o->pipe_sample_count != 0u) ? o->pipe_sample_count : 1u;
            if (o->color_fmt0 != 0u) pd.color_pixel_format[0] = o->pipe_fmt0 ? o->pipe_fmt0 : o->color_fmt0;
            if (o->color_fmt1 != 0u) pd.color_pixel_format[1] = o->pipe_fmt1 ? o->pipe_fmt1 : o->color_fmt1;
            for (uint32_t i = 0u; i < NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS; i++) pd.color_write_mask[i] = 0xFu;
            pd.has_tessellation = o->pipe_tess;
            pd.has_fbfetch = o->pipe_fbfetch;
            pd.has_storage_write = o->pipe_storage;
            pd.has_vertex_descriptor = o->pipe_vdesc;
        }
        nvmtl_g2_runtime_capture_set_pipeline(r->cap, &pd,
                                              o->empty_vs_air ? ""
                                                  : (o->vs_air_text ? o->vs_air_text : "vs_air"),
                                              o->ps_air_text ? o->ps_air_text : "ps_air");
        if (o->clear_pipe) nvmtl_g2_runtime_capture_set_pipeline(r->cap, NULL, NULL, NULL);
    }

    if (o->with_vbo) {
        const uint32_t stride = (o->vbo_stride != 0u) ? o->vbo_stride : 16u;
        const uint64_t size = (o->vbo_size != 0ull) ? o->vbo_size : 4096ull;
        const uint64_t offset = o->vbo_offset;
        nvmtl_g2_runtime_capture_set_vertex_buffer(r->cap, 0u, T_VBO_VA, T_VBO_VA_A,
                                                   o->vbo_no_native ? NULL : T_NATIVE_VB,
                                                   size, offset, stride);
    }
    if (o->with_fbo) {
        const uint64_t size = (o->fbo_size != 0ull) ? o->fbo_size : 256ull;
        const uint64_t offset = o->fbo_offset;
        nvmtl_g2_runtime_capture_set_fragment_buffer(r->cap, 0u, T_FBO_VA, T_FBO_VA_A,
                                                     o->fbo_no_native ? NULL : T_NATIVE_FB,
                                                     size, offset);
    }

    if (o->set_ds) nvmtl_g2_runtime_capture_set_depth_stencil(r->cap, &o->ds);
    if (o->set_refs) nvmtl_g2_runtime_capture_set_stencil_reference(r->cap, o->front_ref, o->back_ref);
    if (o->set_cull) nvmtl_g2_runtime_capture_set_cull_mode(r->cap, o->cull);
    if (o->set_winding) nvmtl_g2_runtime_capture_set_front_facing_winding(r->cap, o->winding);
    if (o->set_vp) nvmtl_g2_runtime_capture_set_viewport(r->cap, &o->vp);
    if (o->set_sc) nvmtl_g2_runtime_capture_set_scissor(r->cap, &o->sc);
    if (o->set_line_fill) nvmtl_g2_runtime_capture_set_line_fill(r->cap, 1);
    if (o->set_depth_bias) nvmtl_g2_runtime_capture_set_depth_bias(r->cap, 1);
    if (o->set_blend_color) nvmtl_g2_runtime_capture_set_blend_color(r->cap, o->blend_color);
    if (o->vis_or_counter == 1) nvmtl_g2_runtime_capture_note_visibility_or_counter(r->cap, 1, 0);
    if (o->vis_or_counter == 2) nvmtl_g2_runtime_capture_note_visibility_or_counter(r->cap, 0, 1);
    if (o->set_depth_clip) nvmtl_g2_runtime_capture_set_depth_clip_mode(r->cap, o->clip_mode);
    if (o->note_color_store2) nvmtl_g2_runtime_capture_note_color_store_action(r->cap, 0u, 2u);
    if (o->note_depth_store2) nvmtl_g2_runtime_capture_note_depth_store_action(r->cap, 2u);
    if (o->note_stencil_store2) nvmtl_g2_runtime_capture_note_stencil_store_action(r->cap, 2u);
}

static void rig_add_draws(test_rig *r, const scene_opts *o)
{
    for (int d = 0; d < o->draw_count; d++) {
        nvmtl_g2_runtime_draw_desc dd;
        memset(&dd, 0, sizeof dd);
        dd.mtl_prim_type = o->prim_set ? o->prim_type : NVMTL_G2_MTL_PRIM_TRIANGLE;
        dd.mtl_index_type = NVMTL_G2_MTL_INDEX_UINT16;
        dd.instance_count = o->zero_instance_count ? 0u
                           : (o->instance_count ? o->instance_count : 1u);
        dd.vertex_count = o->zero_vertex_count ? 0u : ((o->vertex_count != 0u) ? o->vertex_count : 3u);
        dd.indirect = o->indirect_draw;
        dd.tessellation = o->tess_draw;
        dd.vertex_start = o->vertex_start;
        dd.base_vertex = o->base_vertex;
        dd.base_instance = o->base_instance;
        if (o->indexed_mode != 0) {
            dd.indexed = 1;
            dd.mtl_index_type = (o->indexed_mode == 2) ? NVMTL_G2_MTL_INDEX_UINT32 : NVMTL_G2_MTL_INDEX_UINT16;
            dd.index_count = o->zero_index_count ? 0u : ((o->index_count != 0u) ? o->index_count : 6u);
            const uint64_t offs = o->ibo_offset + (uint64_t)(d * 16);
            dd.ibo_va_b = T_IBO_VA + offs + (o->ibo_unalign ? 1ull : 0ull);
            dd.ibo_va_a = T_IBO_VA_A + offs;
            dd.ibo_buf_size = (o->ibo_buf_size != 0ull) ? o->ibo_buf_size : 1024ull;
            dd.ibo_offset = offs;
            dd.ibo_storage_class = (uint8_t)o->ibo_storage;
            dd.ibo_is_managed = o->ibo_flag_managed;
            dd.ibo_managed_mirror = o->ibo_managed_mirror;
            dd.ibo_is_private = o->ibo_flag_private;
            dd.ibo_private_mirror = o->ibo_private_mirror;
            dd.ibo_native_buf = o->ibo_no_native ? NULL : T_NATIVE_IB;
        }
        nvmtl_g2_runtime_capture_record_draw(r->cap, &dd);
    }
}

static void rig_end(test_rig *r)
{
    nvmtl_g2_runtime_capture_end(r->cap);
    rig_fill_io(r);
}

static void rig_build_scene(test_rig *r, const scene_opts *o)
{
    rig_begin(r, o);
    rig_add_draws(r, o);
    rig_end(r);
}


static int test_ib_find_reg(const uint32_t *ib, size_t ndw, uint8_t kind, uint32_t reg, uint32_t *out)
{
    int found = 0;
    uint32_t val = 0u;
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

static uint32_t test_ib_count_op(const uint32_t *ib, size_t ndw, uint32_t want_op)
{
    uint32_t n = 0u;
    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (payload > ndw - pos - 1u) return 0u;
        if (op == want_op) n++;
        pos += 1u + (size_t)payload;
    }
    return n;
}

/* ---- Success Path Tests ------------------------------------------------------------------------------------------ */

static void test_success_nonindexed_triangle(void)
{
    test_rig r;
    rig_init(&r);
    scene_opts o;
    scene_opts_defaults(&o);
    rig_build_scene(&r, &o);
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();

    const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "nonindexed encode failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc == 0, "non-indexed triangle encode+submit ok");
    CHECK(r.m.submit_calls == 1 && r.m.register_calls == 2 && r.m.scratch_calls == 1,
          "callbacks invoked exactly once each");
    CHECK(r.m.last_ib_dwords == r.res.ib_dwords && r.res.draws_emitted == 1u &&
          r.res.indexed_draws == 0u && r.res.depth_stencil_draws == 0u && r.res.mrt_draws == 0u,
          "submit result fields");
    CHECK(r.res.seqno == 42ull, "seqno propagated");
    CHECK(r.m.last_tail0 == NVMTL_PM4_VERIFIED_CLEAR_NOP && r.m.last_tail1 == NVMTL_PM4_VERIFIED_CLEAR_NOP,
          "two verified 0xFFFF1000 tail NOPs appended");
    CHECK(r.res.elig.eligible == 1 && r.res.elig.needs_attr_ring == 1 && r.res.elig.needs_scratch == 1 &&
          r.res.elig.needs_depth == 0 && r.res.elig.active_mrt_mask == 1u, "eligibility summary");
    CHECK(r.m.last_scratch_bpw == 2304u && r.m.last_scratch_waves == NVMTL_G2_RUNTIME_DEFAULT_SCRATCH_WAVES,
          "scratch allocation parameters");
    CHECK(r.m.n_poison >= 3u, "VMID A poison ranges collected");

    /* Shader program registers. */
    uint32_t v = 0u;
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u, NVMTL_R_00B320_SPI_SHADER_PGM_LO_ES, &v) == 0 &&
          v == (uint32_t)(T_VS_ISA_VA >> 8), "VS PGM_LO_ES = vs_isa_va >> 8");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u, NVMTL_R_00B018_SPI_SHADER_PGM_CHKSUM_PS, &v) == 0 &&
          v == 0u, "PS PGM_CHKSUM zeroed");
    /* Vertex BDA into USER_DATA_GS[0:1] and attr ring V# at [2:5]. */
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u, NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0, &v) == 0 &&
          v == (uint32_t)(T_VBO_VA & 0xFFFFFFFFull), "USER_DATA_GS_0 = VBO VA lo");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u, NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 4u, &v) == 0 &&
          v == (uint32_t)(T_VBO_VA >> 32), "USER_DATA_GS_1 = VBO VA hi");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u, NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 8u, &v) == 0 &&
          v == (uint32_t)(T_ATTR_RING_VA & 0xFFFFFFFFull), "USER_DATA_GS_2 = attr ring V# lo");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u, NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 12u, &v) == 0 &&
          v == (((uint32_t)(T_ATTR_RING_VA >> 32) & 0xFFFFu) |
                NVMTL_G2_S_008F04_STRIDE(16u * 1u) | NVMTL_G2_S_008F04_SWIZZLE_ENABLE_GFX11(3u)),
          "USER_DATA_GS_3 = attr ring V# word1");
    /* Fragment BDA into USER_DATA_PS[0:1]. */
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0, &v) == 0 &&
          v == (uint32_t)(T_FBO_VA & 0xFFFFFFFFull), "USER_DATA_PS_0 = FBO VA lo");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 4u, &v) == 0 &&
          v == (uint32_t)(T_FBO_VA >> 32), "USER_DATA_PS_1 = FBO VA hi");
    /* Non-indexed draw emits DRAW_INDEX_AUTO and no DRAW_INDEX_2. */
    CHECK(test_ib_count_op(r.m.last_ib, r.m.last_ib_dwords, NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) == 1u,
          "one DRAW_INDEX_AUTO packet");
    CHECK(test_ib_count_op(r.m.last_ib, r.m.last_ib_dwords, NVMTL_G2_PKT3_DRAW_INDEX_2) == 0u,
          "zero DRAW_INDEX_2 packets");
    /* Dynamic GE_PC_ALLOC = 0 when VS RSRC4 late_alloc == 0. */
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 2u, NVMTL_R_030980_GE_PC_ALLOC, &v) == 0 && v == 0u,
          "GE_PC_ALLOC=0 for late_alloc=0");
    /* Scratch regs programmed. */
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_0286E8_SPI_TMPRING_SIZE, &v) == 0 &&
          v == (NVMTL_G2_S_0286E8_WAVES(NVMTL_G2_RUNTIME_DEFAULT_SCRATCH_WAVES) |
                NVMTL_G2_S_0286E8_WAVESIZE(2304u >> 8)), "SPI_TMPRING_SIZE programmed");
    /* DB disabled registers zeroed. */
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028040_DB_Z_INFO, &v) == 0 && v == 0u,
          "DB_Z_INFO=0 for color-only pass");

    nvmtl_g2_runtime_stats st;
    nvmtl_g2_runtime_stats_get(&st);
    CHECK(st.g2_attempts == 1 && st.g2_submits == 1 && st.g2_fallbacks == 0 && st.g2_draws == 1 &&
          st.g2_compile_attempts == 2 && st.g2_compile_rejects == 0, "success telemetry counters");

    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);
}

/* ---- Extended Test Helpers --------------------------------------------------------------------------------------- */

static uint32_t test_f32(float f)
{
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof u);
    return u;
}

static void test_ds_defaults(nvmtl_g2_runtime_depth_stencil *ds)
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

static void test_pipe_default_1rt(nvmtl_g2_runtime_pipeline *pd, uint32_t fmt)
{
    memset(pd, 0, sizeof *pd);
    pd->color_attachment_count = 1u;
    pd->sample_count = 1u;
    pd->color_pixel_format[0] = fmt;
    pd->color_write_mask[0] = 0xFu;
}

static int run_scene(test_rig *r, const scene_opts *o)
{
    rig_build_scene(r, o);
    rig_install_hook(r);
    nvmtl_g2_runtime_stats_reset();
    return nvmtl_g2_runtime_encode_and_submit(r->cap, &r->io, &r->res);
}

static void expect_stats_fail(uint64_t bit, const char *why)
{
    nvmtl_g2_runtime_stats st;
    nvmtl_g2_runtime_stats_get(&st);
    const unsigned idx = (unsigned)__builtin_ctzll(bit);
    const uint64_t hv = (bit != 0ull && idx < (unsigned)NVMTL_G2_FB_REASON_COUNT)
        ? st.fallback_reason_hist[idx] : 0ull;
    const int ok = (bit != 0ull && st.g2_attempts == 1ull && st.g2_submits == 0ull &&
                    st.g2_fallbacks == 1ull && idx < (unsigned)NVMTL_G2_FB_REASON_COUNT &&
                    hv == 1ull && nvmtl_g2_runtime_last_error()[0] != '\0');
    if (!ok) {
        fprintf(stderr, "expect_stats_fail [%s]: attempts=%llu submits=%llu fallbacks=%llu hist[%u]=%llu err='%s'\n",
                why, (unsigned long long)st.g2_attempts, (unsigned long long)st.g2_submits,
                (unsigned long long)st.g2_fallbacks, idx, (unsigned long long)hv,
                nvmtl_g2_runtime_last_error());
    }
    CHECK(ok, why);
}

static void expect_scene_fail(scene_opts *o, uint64_t bit, const char *why)
{
    test_rig r;
    rig_init(&r);
    rig_build_scene(&r, o);
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (rc == 0) fprintf(stderr, "expect_scene_fail [%s]: unexpectedly succeeded\n", why);
    CHECK(rc == -1 && r.m.submit_calls == 0 && r.m.register_calls == 0 && r.m.scratch_calls == 0,
          "fail-closed scene rejected before compile/submit");
    expect_stats_fail(bit, why);
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);
}

static int test_ib_find_packet(const uint32_t *ib, size_t ndw, uint32_t want_op, size_t *out_pos)
{
    size_t pos = 0u, fp = 0u;
    int found = 0;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (payload > ndw - pos - 1u) break;
        if (op == want_op) { found = 1; fp = pos; }
        pos += 1u + (size_t)payload;
    }
    if (found && out_pos) *out_pos = fp;
    return found ? 0 : -1;
}

static int test_ib_patch_reg(uint32_t *ib, size_t ndw, uint8_t kind, uint32_t reg, uint32_t newval)
{
    int patched = 0;
    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (payload > ndw - pos - 1u) return patched;
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG || op == NVMTL_GFX11_PKT3_SET_SH_REG ||
            op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG || op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX) {
            if (payload >= 2u) {
                const uint32_t raw = ib[pos + 1u];
                const uint32_t idx = raw & 0xFFFFu;
                uint8_t k = 0u;
                uint32_t base = 0u;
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
                        ib[pos + 2u + i] = newval;
                        patched++;
                    }
                }
            }
        }
        pos += 1u + (size_t)payload;
    }
    return patched;
}

static int test_ib_find_pws_release_pos(const uint32_t *ib, size_t ndw, size_t *out_pos)
{
    size_t pos = 0u, fp = 0u;
    int found = 0;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (payload > ndw - pos - 1u) break;
        if (op == NVMTL_GFX11_PKT3_RELEASE_MEM && payload >= 7u &&
            (ib[pos + 1u] & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) != 0u) {
            found = 1;
            fp = pos;
        }
        pos += 1u + (size_t)payload;
    }
    if (found && out_pos) *out_pos = fp;
    return found ? 0 : -1;
}

static int test_ib_find_last_release_pos(const uint32_t *ib, size_t ndw, size_t *out_pos)
{
    return test_ib_find_packet(ib, ndw, NVMTL_GFX11_PKT3_RELEASE_MEM, out_pos);
}

/* ---- Extended Success & Validation Tests ------------------------------------------------------------------------- */

static void test_indexed_draws(void)
{
    test_rig r;
    scene_opts o;
    uint32_t v = 0u;
    size_t p = 0u;
    nvmtl_g2_runtime_stats st;

    rig_init(&r);
    scene_opts_defaults(&o);
    o.indexed_mode = 1;
    o.base_vertex = 4;
    o.base_instance = 2;
    const int rc16 = run_scene(&r, &o);
    if (rc16 != 0) fprintf(stderr, "indexed u16 failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc16 == 0 && r.res.draws_emitted == 1u && r.res.indexed_draws == 1u, "UInt16 indexed draw ok");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 4u, NVMTL_G2_R_03090C_VGT_INDEX_TYPE, &v) == 0 &&
          v == NVMTL_G2_V_03090C_VGT_INDEX_16, "UInt16 -> VGT_INDEX_16 via UCONFIG idx=2");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 2u, NVMTL_R_030928_GE_INDX_OFFSET, &v) == 0 &&
          v == 4u, "GE_INDX_OFFSET = base_vertex");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 2u, NVMTL_R_030968_VGT_INSTANCE_BASE_ID, &v) == 0 &&
          v == 2u, "VGT_INSTANCE_BASE_ID = base_instance");
    CHECK(test_ib_count_op(r.m.last_ib, r.m.last_ib_dwords, NVMTL_G2_PKT3_DRAW_INDEX_2) == 1u &&
          test_ib_count_op(r.m.last_ib, r.m.last_ib_dwords, NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) == 0u,
          "indexed emits DRAW_INDEX_2 only");
    CHECK(test_ib_find_packet(r.m.last_ib, r.m.last_ib_dwords, NVMTL_G2_PKT3_DRAW_INDEX_2, &p) == 0 &&
          r.m.last_ib[p + 1u] == 512u &&
          r.m.last_ib[p + 2u] == (uint32_t)(T_IBO_VA & 0xFFFFFFFFull) &&
          r.m.last_ib[p + 3u] == (uint32_t)(T_IBO_VA >> 32) &&
          r.m.last_ib[p + 4u] == 6u &&
          r.m.last_ib[p + 5u] == NVMTL_G2_V_0287F0_DI_SRC_SEL_DMA, "DRAW_INDEX_2 payload (u16)");
    nvmtl_g2_runtime_stats_get(&st);
    CHECK(st.g2_indexed_draws == 1ull && st.g2_draws == 1ull && st.g2_submits == 1ull, "indexed telemetry");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    rig_init(&r);
    scene_opts_defaults(&o);
    o.indexed_mode = 2;
    o.ibo_offset = 8ull;
    const int rc32 = run_scene(&r, &o);
    if (rc32 != 0) fprintf(stderr, "indexed u32 failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc32 == 0 && r.res.indexed_draws == 1u, "UInt32 indexed draw ok");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 4u, NVMTL_G2_R_03090C_VGT_INDEX_TYPE, &v) == 0 &&
          v == NVMTL_G2_V_03090C_VGT_INDEX_32, "UInt32 -> VGT_INDEX_32");
    CHECK(test_ib_find_packet(r.m.last_ib, r.m.last_ib_dwords, NVMTL_G2_PKT3_DRAW_INDEX_2, &p) == 0 &&
          r.m.last_ib[p + 1u] == 254u &&
          r.m.last_ib[p + 2u] == (uint32_t)((T_IBO_VA + 8ull) & 0xFFFFFFFFull) &&
          r.m.last_ib[p + 3u] == (uint32_t)((T_IBO_VA + 8ull) >> 32) &&
          r.m.last_ib[p + 4u] == 6u &&
          r.m.last_ib[p + 5u] == NVMTL_G2_V_0287F0_DI_SRC_SEL_DMA, "DRAW_INDEX_2 payload (u32, offset 8)");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);
}

static void test_multi_draw(void)
{
    test_rig r;
    scene_opts o;
    uint32_t v = 0u;
    size_t p = 0u;
    nvmtl_g2_runtime_stats st;

    rig_init(&r);
    scene_opts_defaults(&o);
    o.draw_count = 3;
    o.vertex_start = 2ull;
    o.vertex_count = 4u;
    o.base_instance = 5ull;
    const int rc1 = run_scene(&r, &o);
    if (rc1 != 0) fprintf(stderr, "multi non-indexed failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc1 == 0 && r.res.draws_emitted == 3u && r.res.indexed_draws == 0u, "3 non-indexed draws ok");
    CHECK(test_ib_count_op(r.m.last_ib, r.m.last_ib_dwords, NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) == 3u,
          "three DRAW_INDEX_AUTO packets");
    CHECK(test_ib_count_op(r.m.last_ib, r.m.last_ib_dwords, NVMTL_GFX11_PKT3_NUM_INSTANCES) == 3u,
          "three NUM_INSTANCES packets");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 2u, NVMTL_R_030928_GE_INDX_OFFSET, &v) == 0 &&
          v == 2u, "non-indexed GE_INDX_OFFSET = vertex_start");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 2u, NVMTL_R_030968_VGT_INSTANCE_BASE_ID, &v) == 0 &&
          v == 5u, "multi-draw VGT_INSTANCE_BASE_ID");
    nvmtl_g2_runtime_stats_get(&st);
    CHECK(st.g2_draws == 3ull && st.g2_submits == 1ull, "multi-draw telemetry counts draws");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Wave 14 W14-NM1: instanced non-indexed draw (instanceCount > 1 + baseInstance). */
    rig_init(&r);
    scene_opts_defaults(&o);
    o.instance_count = 4u;
    o.vertex_start = 2ull;
    o.vertex_count = 6u;
    o.base_instance = 9ull;
    const int rci2 = run_scene(&r, &o);
    if (rci2 != 0) fprintf(stderr, "instanced non-indexed failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rci2 == 0 && r.res.draws_emitted == 1u && r.res.indexed_draws == 0u,
          "instanced non-indexed draw encodes/submits");
    CHECK(test_ib_find_packet(r.m.last_ib, r.m.last_ib_dwords, NVMTL_GFX11_PKT3_NUM_INSTANCES, &p) == 0 &&
          r.m.last_ib[p + 1u] == 4u, "instanced non-indexed NUM_INSTANCES = 4");
    CHECK(test_ib_find_packet(r.m.last_ib, r.m.last_ib_dwords, NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO, &p) == 0 &&
          r.m.last_ib[p + 1u] == 6u && r.m.last_ib[p + 2u] == NVMTL_G2_V_0287F0_DI_SRC_SEL_AUTO_INDEX,
          "instanced non-indexed DRAW_INDEX_AUTO count 6");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 2u, NVMTL_R_030928_GE_INDX_OFFSET, &v) == 0 &&
          v == 2u && test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 2u,
                                      NVMTL_R_030968_VGT_INSTANCE_BASE_ID, &v) == 0 && v == 9u,
          "instanced non-indexed offsets = {vertex_start 2, base_instance 9}");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    rig_init(&r);
    scene_opts_defaults(&o);
    o.draw_count = 2;
    o.indexed_mode = 2;
    const int rc2 = run_scene(&r, &o);
    if (rc2 != 0) fprintf(stderr, "multi indexed failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc2 == 0 && r.res.draws_emitted == 2u && r.res.indexed_draws == 2u, "2 indexed UInt32 draws ok");
    CHECK(test_ib_count_op(r.m.last_ib, r.m.last_ib_dwords, NVMTL_G2_PKT3_DRAW_INDEX_2) == 2u,
          "two DRAW_INDEX_2 packets");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Mixed UInt16 + UInt32 indexed draws in one pass. */
    rig_init(&r);
    scene_opts_defaults(&o);
    rig_begin(&r, &o);
    for (int d = 0; d < 2; d++) {
        nvmtl_g2_runtime_draw_desc dd;
        memset(&dd, 0, sizeof dd);
        dd.mtl_prim_type = NVMTL_G2_MTL_PRIM_TRIANGLE;
        dd.mtl_index_type = (d == 0) ? NVMTL_G2_MTL_INDEX_UINT16 : NVMTL_G2_MTL_INDEX_UINT32;
        dd.indexed = 1;
        dd.instance_count = 1u;
        dd.index_count = 6u;
        const uint64_t offs = (d == 0) ? 0ull : 32ull;
        dd.ibo_va_b = T_IBO_VA + offs;
        dd.ibo_va_a = T_IBO_VA_A + offs;
        dd.ibo_buf_size = 1024ull;
        dd.ibo_offset = offs;
        dd.ibo_native_buf = T_NATIVE_IB;
        nvmtl_g2_runtime_capture_record_draw(r.cap, &dd);
    }
    rig_end(&r);
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    const int rc3 = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (rc3 != 0) fprintf(stderr, "mixed indexed failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc3 == 0 && r.res.indexed_draws == 2u && r.res.draws_emitted == 2u, "mixed u16/u32 indexed ok");
    CHECK(test_ib_count_op(r.m.last_ib, r.m.last_ib_dwords, NVMTL_G2_PKT3_DRAW_INDEX_2) == 2u,
          "mixed emits two DRAW_INDEX_2");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 4u, NVMTL_G2_R_03090C_VGT_INDEX_TYPE, &v) == 0 &&
          v == NVMTL_G2_V_03090C_VGT_INDEX_32, "last VGT_INDEX_TYPE reflects second draw (u32)");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Wave 14 W14-NM1: instanced indexed draws (instanceCount > 1, baseVertex, baseInstance). */
    rig_init(&r);
    scene_opts_defaults(&o);
    o.indexed_mode = 1;
    o.instance_count = 5u;
    o.base_vertex = 4;
    o.base_instance = 7u;
    const int rci = run_scene(&r, &o);
    if (rci != 0) fprintf(stderr, "instanced indexed failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rci == 0 && r.res.draws_emitted == 1u && r.res.indexed_draws == 1u,
          "instanced UInt16 indexed draw encodes/submits");
    CHECK(test_ib_find_packet(r.m.last_ib, r.m.last_ib_dwords, NVMTL_GFX11_PKT3_NUM_INSTANCES, &p) == 0 &&
          r.m.last_ib[p + 1u] == 5u, "instanced indexed NUM_INSTANCES = 5");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 2u, NVMTL_R_030928_GE_INDX_OFFSET, &v) == 0 &&
          v == 4u, "instanced indexed GE_INDX_OFFSET = base_vertex 4");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 2u, NVMTL_R_030968_VGT_INSTANCE_BASE_ID, &v) == 0 &&
          v == 7u, "instanced indexed VGT_INSTANCE_BASE_ID = base_instance 7");
    CHECK(test_ib_find_packet(r.m.last_ib, r.m.last_ib_dwords, NVMTL_G2_PKT3_DRAW_INDEX_2, &p) == 0 &&
          r.m.last_ib[p + 4u] == 6u && r.m.last_ib[p + 5u] == NVMTL_G2_V_0287F0_DI_SRC_SEL_DMA,
          "instanced indexed DRAW_INDEX_2 still carries index count 6 + DI_SRC_SEL_DMA");
    /* VS user SGPRs end with {base_vertex, first_instance} pair. */
    {
        int pair_ok = 0;
        for (uint32_t k = 0u; k + 1u < 16u; k++) {
            uint32_t a = 0u, b = 0u;
            if (test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                                 NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 4u * k, &a) == 0 &&
                test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                                 NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 4u * (k + 1u), &b) == 0 &&
                a == 4u && b == 7u) {
                pair_ok = 1;
                break;
            }
        }
        CHECK(pair_ok, "instanced indexed USER_DATA_GS tail = {base_vertex 4, first_instance 7}");
    }
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);
}

static void test_ge_pc_alloc_dynamic(void)
{
    test_rig r;
    scene_opts o;
    uint32_t exp_late = 0u, v = 0u;

    scene_opts_defaults(&o);
    rig_init(&r);
    rig_build_scene(&r, &o);
    r.mc.force_late_alloc = 1;
    rig_install_hook(&r);
    const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "late_alloc encode failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc == 0, "late_alloc=1 encode ok");
    CHECK(nvmtl_g1_runtime_expected_ge_pc_alloc(0x03810001u, &exp_late) == 0 && exp_late == 0x1FFu,
          "expected GE_PC_ALLOC for rsrc4.LATE_ALLOC_GS=1");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 2u, NVMTL_R_030980_GE_PC_ALLOC, &v) == 0 &&
          v == exp_late, "GE_PC_ALLOC dynamically follows VS rsrc4.LATE_ALLOC_GS");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    rig_init(&r);
    rig_build_scene(&r, &o);
    rig_install_hook(&r);
    CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == 0, "late_alloc=0 encode ok");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 2u, NVMTL_R_030980_GE_PC_ALLOC, &v) == 0 &&
          v == 0u, "GE_PC_ALLOC=0 for rsrc4.LATE_ALLOC_GS=0");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);
}

static void test_split_release_mem_fence(void)
{
    test_rig r;
    scene_opts o;
    const char *err = NULL;
    size_t p = 0u;

    scene_opts_defaults(&o);
    rig_init(&r);
    rig_build_scene(&r, &o);
    r.io.fence_va = T_FENCE_VA;
    r.io.fence_seq = 0x123456789ull;
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "fence encode failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc == 0, "encode with 64-bit EOP fence ok");
    CHECK(test_ib_count_op(r.m.last_ib, r.m.last_ib_dwords, NVMTL_GFX11_PKT3_RELEASE_MEM) == 3u,
          "attr-ring PWS + post-pass PWS + 64-bit EOP fence => three RELEASE_MEM packets");
    CHECK(nvmtl_g1_runtime_check_release_mem_split(r.m.last_ib, r.m.last_ib_dwords, &err) == 0,
          "split RELEASE_MEM validator passes");
    CHECK(test_ib_find_last_release_pos(r.m.last_ib, r.m.last_ib_dwords, &p) == 0 &&
          (r.m.last_ib[p + 1u] & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) == 0u &&
          ((r.m.last_ib[p + 2u] >> 29) & 0x7u) == 2u, "last RELEASE_MEM is non-PWS 64-bit fence");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    rig_init(&r);
    rig_build_scene(&r, &o);
    r.io.fence_va = T_FENCE_VA + 4ull;
    r.io.fence_seq = 1ull;
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == -1 && r.m.submit_calls == 0,
          "misaligned fence VA rejected");
    expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "misaligned fence => unsupported_state");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);
}

static void test_color_formats(void)
{
    /* Wave 14 W14-NM1: extended real-app color format parity (incl. BGRA8 sRGB, R8, RG8) plus
     * GFX11 ROUND_MODE for float targets and FORCE_DST_ALPHA_1 for single/dual-channel targets. */
    static const uint32_t fmts[8] = {
        NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM,
        NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM_SRGB,
        NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM,
        NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB,
        NVMTL_G2_MTL_PIXEL_FORMAT_R8_UNORM,
        NVMTL_G2_MTL_PIXEL_FORMAT_RG8_UNORM,
        NVMTL_G2_MTL_PIXEL_FORMAT_RGBA16_FLOAT,
        NVMTL_G2_MTL_PIXEL_FORMAT_RGBA32_FLOAT,
    };
    static const uint32_t cb_fmts[8] = {
        NVMTL_G2_V_028C70_COLOR_8_8_8_8,
        NVMTL_G2_V_028C70_COLOR_8_8_8_8,
        NVMTL_G2_V_028C70_COLOR_8_8_8_8,
        NVMTL_G2_V_028C70_COLOR_8_8_8_8,
        NVMTL_G2_V_028C70_COLOR_8,
        NVMTL_G2_V_028C70_COLOR_8_8,
        NVMTL_G2_V_028C70_COLOR_16_16_16_16,
        NVMTL_G2_V_028C70_COLOR_32_32_32_32,
    };
    static const uint32_t num_types[8] = {
        NVMTL_G2_V_028C70_NUMBER_UNORM,
        NVMTL_G2_V_028C70_NUMBER_SRGB,
        NVMTL_G2_V_028C70_NUMBER_UNORM,
        NVMTL_G2_V_028C70_NUMBER_SRGB,
        NVMTL_G2_V_028C70_NUMBER_UNORM,
        NVMTL_G2_V_028C70_NUMBER_UNORM,
        NVMTL_G2_V_028C70_NUMBER_FLOAT,
        NVMTL_G2_V_028C70_NUMBER_FLOAT,
    };
    static const uint32_t comp_swaps[8] = {
        NVMTL_V_028C70_SWAP_STD,
        NVMTL_V_028C70_SWAP_STD,
        NVMTL_V_028C70_SWAP_ALT,
        NVMTL_V_028C70_SWAP_ALT,
        NVMTL_V_028C70_SWAP_STD,
        NVMTL_V_028C70_SWAP_STD,
        NVMTL_V_028C70_SWAP_STD,
        NVMTL_V_028C70_SWAP_STD,
    };
    static const uint32_t blend_clamps[8] = { 1u, 1u, 1u, 1u, 1u, 1u, 0u, 0u };
    static const uint32_t round_modes[8] = { 0u, 0u, 0u, 0u, 0u, 0u, 1u, 1u };
    static const uint32_t force_alpha[8] = { 0u, 0u, 0u, 0u, 1u, 1u, 0u, 0u };
    static const uint32_t pxs[8] = { 64u, 64u, 64u, 64u, 256u, 128u, 64u, 64u };

    for (int i = 0; i < 8; i++) {
        test_rig r;
        scene_opts o;
        uint32_t v = 0u;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.color_fmt0 = fmts[i];
        const int rc = run_scene(&r, &o);
        if (rc != 0) fprintf(stderr, "color fmt %u failed: %s\n", fmts[i], nvmtl_g2_runtime_last_error());
        CHECK(rc == 0, "supported color format encodes");
        const uint32_t exp_info = NVMTL_S_028C70_FORMAT_GFX11(cb_fmts[i]) |
                                  NVMTL_S_028C70_NUMBER_TYPE(num_types[i]) |
                                  NVMTL_S_028C70_COMP_SWAP(comp_swaps[i]) |
                                  NVMTL_S_028C70_BLEND_CLAMP(blend_clamps[i]) |
                                  NVMTL_S_028C70_SIMPLE_FLOAT(1u) |
                                  NVMTL_G2_S_028C70_ROUND_MODE(round_modes[i]);
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_CB_COLOR_INFO(0u), &v) == 0 &&
              v == exp_info, "CB_COLOR0_INFO format/number/swap/clamp/round");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_CB_COLOR_BASE(0u), &v) == 0 &&
              v == (uint32_t)((T_RT0_VA >> 8) & 0xFFFFFFFFull), "CB_COLOR0_BASE = rt_va >> 8");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_CB_COLOR_BASE_EXT(0u), &v) == 0 &&
              v == NVMTL_S_028E40_BASE_256B((uint32_t)((T_RT0_VA >> 8) >> 32)), "CB_COLOR0_BASE_EXT");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_CB_COLOR_ATTRIB2(0u), &v) == 0 &&
              v == (NVMTL_S_028EC0_MIP0_HEIGHT(63u) | NVMTL_S_028EC0_MIP0_WIDTH(pxs[i] - 1u) |
                    NVMTL_S_028EC0_MAX_MIP(0u)), "CB_COLOR0_ATTRIB2 pitch/height");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_CB_COLOR_ATTRIB(0u), &v) == 0 &&
              v == NVMTL_S_028C74_FORCE_DST_ALPHA_1_GFX11(force_alpha[i]),
              "CB_COLOR0_ATTRIB FORCE_DST_ALPHA_1 (R8/RG8)");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_CB_COLOR_ATTRIB3(0u), &v) == 0 &&
              v == (NVMTL_S_028EE0_MIP0_DEPTH(1u) | NVMTL_S_028EE0_COLOR_SW_MODE(NVMTL_ADDR_SW_LINEAR) |
                    NVMTL_S_028EE0_RESOURCE_TYPE(NVMTL_ADDR_RSRC_TEX_2D)), "CB_COLOR0_ATTRIB3 linear 2D");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* Unsupported color format and pipeline/attachment format mismatch. */
    {
        scene_opts o;
        scene_opts_defaults(&o);
        o.color_fmt0 = 199u; /* not a supported G2 CB pixel format */
        expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_FORMAT, "unknown color format rejected");
        scene_opts_defaults(&o);
        o.color_fmt0 = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
        o.pipe_fmt0 = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
        expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_FORMAT, "pipeline format mismatch rejected");
    }
}

static void test_color_blend_and_write_masks(void)
{
    test_rig r;
    scene_opts o;
    nvmtl_g2_runtime_pipeline pd;
    uint32_t v = 0u;

    /* Single-RT opaque: CB_BLEND0_CONTROL = 0, CB_TARGET_MASK = 0xF, col_format=4, cb_mask=0xF. */
    rig_init(&r);
    scene_opts_defaults(&o);
    CHECK(run_scene(&r, &o) == 0, "opaque single-RT encodes");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_CB_BLEND_CONTROL(0u), &v) == 0 &&
          v == 0u, "opaque CB_BLEND0_CONTROL==0");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028238_CB_TARGET_MASK, &v) == 0 &&
          v == 0xFu, "default CB_TARGET_MASK=0xF");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028714_SPI_SHADER_COL_FORMAT, &v) == 0 &&
          v == 4u, "single-RT SPI_SHADER_COL_FORMAT=4");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_02823C_CB_SHADER_MASK, &v) == 0 &&
          v == 0xFu, "single-RT CB_SHADER_MASK=0xF");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Raw Metal write masks (Alpha=1, Blue=2, Green=4, Red=8) -> GFX11 nibble (R=1,G=2,B=4,A=8). */
    static const uint32_t raw_masks[4] = { 0x8u, 0x4u, 0x5u, 0xFu };
    static const uint32_t gfx_masks[4] = { 0x1u, 0x2u, 0xAu, 0xFu };
    for (int i = 0; i < 4; i++) {
        rig_init(&r);
        scene_opts_defaults(&o);
        test_pipe_default_1rt(&pd, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM);
        pd.color_write_mask[0] = raw_masks[i];
        o.set_pipe = 1;
        o.pipe = pd;
        CHECK(run_scene(&r, &o) == 0, "write mask mapping encodes");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028238_CB_TARGET_MASK, &v) == 0 &&
              v == gfx_masks[i], "Metal write mask -> GFX11 CB_TARGET_MASK nibble");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* Blend modes: PREMUL_SRCOVER, SRC_ALPHA_OVER, ADDITIVE. */
    for (int mode = 0; mode < 3; mode++) {
        rig_init(&r);
        scene_opts_defaults(&o);
        test_pipe_default_1rt(&pd, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM);
        pd.color_blending_enabled[0] = 1u;
        pd.color_rgb_op[0] = 0u;
        pd.color_alpha_op[0] = 0u;
        uint32_t exp_src = 1u, exp_dst = 5u, exp_adst = 5u;
        if (mode == 0) {
            pd.color_src_rgb[0] = 1u; pd.color_dst_rgb[0] = 5u;
            pd.color_src_alpha[0] = 1u; pd.color_dst_alpha[0] = 5u;
            exp_src = 1u; exp_dst = 5u; exp_adst = 5u;
        } else if (mode == 1) {
            pd.color_src_rgb[0] = 4u; pd.color_dst_rgb[0] = 5u;
            pd.color_src_alpha[0] = 1u; pd.color_dst_alpha[0] = 5u;
            exp_src = 4u; exp_dst = 5u; exp_adst = 5u;
        } else {
            pd.color_src_rgb[0] = 1u; pd.color_dst_rgb[0] = 1u;
            pd.color_src_alpha[0] = 1u; pd.color_dst_alpha[0] = 1u;
            exp_src = 1u; exp_dst = 1u; exp_adst = 1u;
        }
        o.set_pipe = 1;
        o.pipe = pd;
        const int rc = run_scene(&r, &o);
        if (rc != 0) fprintf(stderr, "blend mode %d failed: %s\n", mode, nvmtl_g2_runtime_last_error());
        CHECK(rc == 0, "supported blend mode encodes");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_CB_BLEND_CONTROL(0u), &v) == 0 &&
              (v & NVMTL_S_028780_ENABLE(1u)) != 0u &&
              (v & NVMTL_S_028780_COLOR_SRCBLEND(0x1Fu)) == NVMTL_S_028780_COLOR_SRCBLEND(exp_src) &&
              (v & NVMTL_S_028780_COLOR_DESTBLEND(0x1Fu)) == NVMTL_S_028780_COLOR_DESTBLEND(exp_dst) &&
              (v & NVMTL_S_028780_ALPHA_SRCBLEND(0x1Fu)) == NVMTL_S_028780_ALPHA_SRCBLEND(1u) &&
              (v & NVMTL_S_028780_ALPHA_DESTBLEND(0x1Fu)) == NVMTL_S_028780_ALPHA_DESTBLEND(exp_adst),
              "CB_BLEND0_CONTROL blend factors/op");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* Invalid masks / blends fail closed. */
    {
        rig_init(&r);
        scene_opts_defaults(&o);
        test_pipe_default_1rt(&pd, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM);
        pd.color_write_mask[0] = 0u;
        o.set_pipe = 1;
        o.pipe = pd;
        rig_build_scene(&r, &o);
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == -1, "zero write mask rejected");
        expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "zero write mask => unsupported_state");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);

        rig_init(&r);
        scene_opts_defaults(&o);
        test_pipe_default_1rt(&pd, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM);
        pd.color_write_mask[0] = 0x10u;
        o.set_pipe = 1;
        o.pipe = pd;
        rig_build_scene(&r, &o);
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == -1, "write mask >0xF rejected");
        expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "write mask >0xF => unsupported_state");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
    {
        scene_opts bad;
        scene_opts_defaults(&bad);
        test_pipe_default_1rt(&pd, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM);
        pd.color_blending_enabled[0] = 1u;
        pd.color_rgb_op[0] = 5u; /* out-of-range MTLBlendOperation */
        pd.color_src_rgb[0] = 1u; pd.color_dst_rgb[0] = 5u;
        pd.color_src_alpha[0] = 1u; pd.color_dst_alpha[0] = 5u;
        bad.set_pipe = 1;
        bad.pipe = pd;
        expect_scene_fail(&bad, NVMTL_G2_FB_UNSUPPORTED_STATE, "invalid blend op rejected");

        scene_opts_defaults(&bad);
        test_pipe_default_1rt(&pd, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM);
        pd.color_blending_enabled[0] = 1u;
        pd.color_rgb_op[0] = 0u; pd.color_alpha_op[0] = 0u;
        pd.color_src_rgb[0] = NVMTL_G2_MTL_BLEND_SOURCE1_COLOR; /* dual-source fail-closed */
        pd.color_dst_rgb[0] = 5u;
        pd.color_src_alpha[0] = 1u; pd.color_dst_alpha[0] = 5u;
        bad.set_pipe = 1;
        bad.pipe = pd;
        expect_scene_fail(&bad, NVMTL_G2_FB_UNSUPPORTED_STATE, "dual-source blend factor rejected");
    }
}

static void test_mrt_two_targets(void)
{
    test_rig r;
    scene_opts o;
    nvmtl_g2_runtime_pipeline pd;
    uint32_t v = 0u;
    nvmtl_g2_runtime_stats st;

    rig_init(&r);
    scene_opts_defaults(&o);
    o.n_color = 2u;
    o.color_fmt0 = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    o.color_fmt1 = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
    memset(&pd, 0, sizeof pd);
    pd.color_attachment_count = 2u;
    pd.sample_count = 1u;
    pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    pd.color_pixel_format[1] = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
    pd.color_write_mask[0] = 0x8u; /* Red -> GFX nibble 1 */
    pd.color_write_mask[1] = 0x4u; /* Green -> GFX nibble 2 */
    pd.color_blending_enabled[0] = 1u;
    pd.color_rgb_op[0] = 0u; pd.color_alpha_op[0] = 0u;
    pd.color_src_rgb[0] = 1u; pd.color_dst_rgb[0] = 5u;
    pd.color_src_alpha[0] = 1u; pd.color_dst_alpha[0] = 5u;
    pd.color_blending_enabled[1] = 1u;
    pd.color_rgb_op[1] = 0u; pd.color_alpha_op[1] = 0u;
    pd.color_src_rgb[1] = 1u; pd.color_dst_rgb[1] = 1u;
    pd.color_src_alpha[1] = 1u; pd.color_dst_alpha[1] = 1u;
    o.set_pipe = 1;
    o.pipe = pd;

    const int rc = run_scene(&r, &o);
    if (rc != 0) fprintf(stderr, "2-RT encode failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc == 0 && r.res.mrt_draws == 1u && r.res.draws_emitted == 1u, "2-RT MRT encode ok");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028714_SPI_SHADER_COL_FORMAT, &v) == 0 &&
          v == 0x44u, "2-RT SPI_SHADER_COL_FORMAT=0x44");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_02823C_CB_SHADER_MASK, &v) == 0 &&
          v == 0xFFu, "2-RT CB_SHADER_MASK=0xFF");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028238_CB_TARGET_MASK, &v) == 0 &&
          v == 0x21u, "2-RT CB_TARGET_MASK = mask0 | mask1<<4");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_CB_COLOR_BASE(1u), &v) == 0 &&
          v == (uint32_t)((T_RT1_VA >> 8) & 0xFFFFFFFFull), "CB_COLOR1_BASE = rt1_va >> 8");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_CB_COLOR_BASE_EXT(1u), &v) == 0 &&
          v == NVMTL_S_028E40_BASE_256B((uint32_t)((T_RT1_VA >> 8) >> 32)), "CB_COLOR1_BASE_EXT");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_CB_COLOR_INFO(1u), &v) == 0 &&
          v == (NVMTL_S_028C70_FORMAT_GFX11(NVMTL_G2_V_028C70_COLOR_8_8_8_8) |
                NVMTL_S_028C70_NUMBER_TYPE(NVMTL_G2_V_028C70_NUMBER_UNORM) |
                NVMTL_S_028C70_COMP_SWAP(NVMTL_V_028C70_SWAP_STD) |
                NVMTL_S_028C70_BLEND_CLAMP(1u) | NVMTL_S_028C70_SIMPLE_FLOAT(1u)),
          "CB_COLOR1_INFO format RGBA8");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_CB_COLOR_INFO(2u), &v) == 0 && v == 0u &&
          test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_CB_COLOR_INFO(3u), &v) == 0 && v == 0u,
          "inactive CB_COLOR2/3_INFO are zero");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_CB_BLEND_CONTROL(0u), &v) == 0 &&
          (v & NVMTL_S_028780_ENABLE(1u)) != 0u, "CB_BLEND0_CONTROL enabled");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_CB_BLEND_CONTROL(1u), &v) == 0 &&
          (v & NVMTL_S_028780_ENABLE(1u)) != 0u &&
          (v & NVMTL_S_028780_COLOR_DESTBLEND(0x1Fu)) == NVMTL_S_028780_COLOR_DESTBLEND(NVMTL_V_028780_BLEND_ONE),
          "CB_BLEND1_CONTROL additive");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_CB_BLEND_CONTROL(2u), &v) == 0 && v == 0u,
          "CB_BLEND2_CONTROL zero");
    nvmtl_g2_runtime_stats_get(&st);
    CHECK(st.g2_mrt_draws == 1ull && st.g2_submits == 1ull, "MRT telemetry counter");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);
}

static void test_mrt_validation(void)
{
    scene_opts o;
    scene_opts_defaults(&o);
    o.n_color = NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS + 1u;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_MRT, ">4 color attachments => unsupported_mrt");

    scene_opts_defaults(&o);
    o.n_color = 0u;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_MRT, "0 color attachments => unsupported_mrt");

    scene_opts_defaults(&o);
    o.n_color = 1u;
    o.pipe_color_att_count_override = 2;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "pipeline attachment count mismatch => unsupported_state");

    scene_opts_defaults(&o);
    o.n_color = 1u;
    o.pipe_color_att_count_override = NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS + 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_MRT, "pipeline declares >4 attachments => unsupported_mrt");

    scene_opts_defaults(&o);
    o.n_color = 1u;
    o.pipe_color_att_count_override = 3;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "pipeline declares 3 attachments for 1 RT => unsupported_state");

    scene_opts_defaults(&o);
    o.n_color = 2u;
    o.mrt1_dim_bad = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "MRT dimension mismatch => unsupported_state");

    /* Attachment 1 without attachment 0. */
    {
        test_rig r;
        rig_init(&r);
        scene_opts_defaults(&o);
        rig_begin(&r, &o);
        nvmtl_g2_runtime_capture_set_color_attachment(r.cap, 0u, NULL);
        nvmtl_g2_runtime_color_attachment ca;
        fill_color_att(&ca, T_RT1_VA, T_RT0_VA_A + 0x40000ull,
                       NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM, 64u, 64u, 256u);
        nvmtl_g2_runtime_capture_set_color_attachment(r.cap, 1u, &ca);
        rig_add_draws(&r, &o);
        rig_end(&r);
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == -1 && r.m.submit_calls == 0,
              "attachment 1 without 0 rejected");
        expect_stats_fail(NVMTL_G2_FB_NULL_OR_MALFORMED, "attachment 1 without 0 => null_or_malformed");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* Attachment count mismatch between pass info and captured attachments. */
    {
        test_rig r;
        rig_init(&r);
        scene_opts_defaults(&o);
        rig_begin(&r, &o);
        nvmtl_g2_runtime_color_attachment ca;
        fill_color_att(&ca, T_RT1_VA, T_RT0_VA_A, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM, 64u, 64u, 256u);
        nvmtl_g2_runtime_capture_set_color_attachment(r.cap, 1u, &ca);
        rig_add_draws(&r, &o);
        rig_end(&r);
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == -1 && r.m.submit_calls == 0,
              "color attachment count mismatch rejected");
        expect_stats_fail(NVMTL_G2_FB_NULL_OR_MALFORMED, "attachment count mismatch => null_or_malformed");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
}

static void test_color_geometry_validation(void)
{
    scene_opts o;
    scene_opts_defaults(&o);
    o.color_va_unalign = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "unaligned RT VA rejected");

    scene_opts_defaults(&o);
    o.color_pitch_unalign = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "non-256B-aligned RT pitch rejected");

    scene_opts_defaults(&o);
    o.n_color = 0u;
    /* Use 1 color attachment with pass_info rt_width mismatch. */
    {
        test_rig r;
        rig_init(&r);
        scene_opts_defaults(&o);
        rig_begin(&r, &o);
        nvmtl_g2_runtime_capture_set_pass_info(r.cap, 1u, 0, 0, 0, 32u, 64u, 1u, 0, 0);
        rig_add_draws(&r, &o);
        rig_end(&r);
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == -1 && r.m.submit_calls == 0,
              "RT width mismatch rejected");
        expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "RT width mismatch => unsupported_state");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
    {
        test_rig r;
        rig_init(&r);
        scene_opts_defaults(&o);
        rig_begin(&r, &o);
        nvmtl_g2_runtime_color_attachment ca;
        fill_color_att(&ca, T_RT0_VA, T_RT0_VA_A, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM, 0u, 64u, 256u);
        nvmtl_g2_runtime_capture_set_color_attachment(r.cap, 0u, &ca);
        rig_add_draws(&r, &o);
        rig_end(&r);
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == -1 && r.m.submit_calls == 0,
              "zero-width RT rejected");
        expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_STATE, "zero-width RT => unsupported_state");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
}

/* ---- Depth/Stencil & Raster Tests -------------------------------------------------------------------------------- */

static void test_vp_default(nvmtl_g2_viewport_t *vp)
{
    vp->x = 0.0f;
    vp->y = 0.0f;
    vp->width = 64.0f;
    vp->height = 64.0f;
    vp->min_depth = 0.0f;
    vp->max_depth = 1.0f;
}

static void test_depth_d32f(void)
{
    test_rig r;
    scene_opts o;
    nvmtl_g2_runtime_depth_stencil ds;
    uint32_t v = 0u;
    nvmtl_g2_runtime_stats st;

    rig_init(&r);
    scene_opts_defaults(&o);
    o.depth_mode = 1;
    o.depth_override = 7; /* clear_depth = 0.5 */
    test_ds_defaults(&ds);
    ds.depth_write_enable = 1u;
    ds.depth_compare_function = NVMTL_G2_MTL_CMP_LESS;
    o.set_ds = 1;
    o.ds = ds;
    const int rc = run_scene(&r, &o);
    if (rc != 0) fprintf(stderr, "D32F encode failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc == 0 && r.res.depth_stencil_draws == 1u && r.res.elig.needs_depth == 1,
          "D32F depth test encode ok");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028040_DB_Z_INFO, &v) == 0 &&
          v == (NVMTL_G2_S_028040_FORMAT(NVMTL_G2_V_028040_Z_32_FLOAT) |
                NVMTL_G2_S_028040_NUM_SAMPLES(0u) |
                NVMTL_G2_S_028040_SW_MODE(NVMTL_G2_ADDR_SW_64KB_Z_X) |
                NVMTL_G2_S_028040_MAXMIP(0u) |
                NVMTL_G2_S_028040_ITERATE_256(1u)), "DB_Z_INFO = Z_32_FLOAT + SW_MODE=24 + ITERATE_256");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028044_DB_STENCIL_INFO, &v) == 0 &&
          v == (NVMTL_G2_S_028044_FORMAT(NVMTL_G2_V_028044_STENCIL_INVALID) |
                NVMTL_G2_S_028044_SW_MODE(0u) | NVMTL_G2_S_028044_ITERATE_256(1u) |
                NVMTL_G2_S_028044_TILE_STENCIL_DISABLE(0u)), "DB_STENCIL_INFO invalid stencil + ITERATE_256 (HTILE off => TILE_STENCIL_DISABLE=0)");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_028048_DB_Z_READ_BASE, &v) == 0 &&
          v == (uint32_t)((T_D32F_VA >> 8) & 0xFFFFFFFFull), "DB_Z_READ_BASE = z_va >> 8");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_028050_DB_Z_WRITE_BASE, &v) == 0 &&
          v == (uint32_t)((T_D32F_VA >> 8) & 0xFFFFFFFFull), "DB_Z_WRITE_BASE = z_va >> 8");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_028068_DB_Z_READ_BASE_HI, &v) == 0 &&
          v == NVMTL_G2_S_028068_BASE_HI((uint32_t)((T_D32F_VA >> 8) >> 32)), "DB_Z_READ_BASE_HI");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_02801C_DB_DEPTH_SIZE_XY, &v) == 0 &&
          v == (NVMTL_G2_S_02801C_X_MAX(63u) | NVMTL_G2_S_02801C_Y_MAX(63u)), "DB_DEPTH_SIZE_XY 64x64");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_02802C_DB_DEPTH_CLEAR, &v) == 0 &&
          v == test_f32(0.5f), "DB_DEPTH_CLEAR = clear_depth");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028800_DB_DEPTH_CONTROL, &v) == 0 &&
          v == (NVMTL_G2_S_028800_STENCIL_ENABLE(0u) | NVMTL_G2_S_028800_Z_ENABLE(1u) |
                NVMTL_G2_S_028800_Z_WRITE_ENABLE(1u) | NVMTL_G2_S_028800_ZFUNC(1u) |
                NVMTL_G2_S_028800_BACKFACE_ENABLE(0u) | NVMTL_G2_S_028800_STENCILFUNC(0u) |
                NVMTL_G2_S_028800_STENCILFUNC_BF(0u)), "DB_DEPTH_CONTROL Less + write");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_028008_DB_DEPTH_VIEW, &v) == 0 &&
          v == 0u, "DB_DEPTH_VIEW default");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028810_PA_CL_CLIP_CNTL, &v) == 0 &&
          (v & (NVMTL_G2_S_028810_ZCLIP_NEAR_DISABLE(1u) | NVMTL_G2_S_028810_ZCLIP_FAR_DISABLE(1u))) == 0u &&
          (v & NVMTL_G2_S_028810_DX_CLIP_SPACE_DEF(1u)) != 0u, "PA_CL_CLIP_CNTL clip mode default");
    nvmtl_g2_runtime_stats_get(&st);
    CHECK(st.g2_depth_stencil_draws == 1ull && st.g2_submits == 1ull, "depth_stencil telemetry");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Default depth/stencil state (ALWAYS + no write) disables depth test. */
    rig_init(&r);
    scene_opts_defaults(&o);
    o.depth_mode = 1;
    CHECK(run_scene(&r, &o) == 0, "D32F default ds encodes");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028800_DB_DEPTH_CONTROL, &v) == 0 &&
          (v & (NVMTL_G2_S_028800_Z_ENABLE(1u) | NVMTL_G2_S_028800_Z_WRITE_ENABLE(1u))) == 0u,
          "ALWAYS/no-write => Z_ENABLE=0 Z_WRITE_ENABLE=0");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Depth clip clamp mode disables near/far Z clip. */
    rig_init(&r);
    scene_opts_defaults(&o);
    o.depth_mode = 1;
    o.set_depth_clip = 1;
    o.clip_mode = NVMTL_G2_MTL_CLIP_CLAMP;
    CHECK(run_scene(&r, &o) == 0, "depth clamp mode encodes");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028810_PA_CL_CLIP_CNTL, &v) == 0 &&
          (v & NVMTL_G2_S_028810_ZCLIP_NEAR_DISABLE(1u)) != 0u &&
          (v & NVMTL_G2_S_028810_ZCLIP_FAR_DISABLE(1u)) != 0u, "CLAMP => ZCLIP_NEAR/FAR_DISABLE");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Fail-closed depth variants. */
    scene_opts_defaults(&o);
    o.depth_mode = 4;
    expect_scene_fail(&o, NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR, "unaligned D32F VA rejected");

    scene_opts_defaults(&o);
    o.depth_mode = 3;
    expect_scene_fail(&o, NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR, "combined D32F_S8 rejected");

    scene_opts_defaults(&o);
    o.depth_mode = 2;
    o.depth_unalign_s = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR, "unaligned stencil S8 VA rejected");

    /* Wave 14 W14-NM1: Depth16Unorm (Z_16) 1x depth is supported: DB_Z_INFO FORMAT=Z_16, SW_64KB_Z_X,
     * ITERATE_256, depth-only DB_STENCIL_INFO, and host clear fill of 16-bit elements. */
    {
        test_rig r16;
        scene_opts o16;
        uint32_t v = 0u;
        rig_init(&r16);
        scene_opts_defaults(&o16);
        o16.depth_mode = 1;
        o16.depth_override = 1;
        o16.depth_load_clear = 1;
        const int rc16 = run_scene(&r16, &o16);
        if (rc16 != 0) fprintf(stderr, "Depth16Unorm pass failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(rc16 == 0 && r16.res.depth_stencil_draws == 1u, "Depth16Unorm depth pass encodes/submits");
        CHECK(test_ib_find_reg(r16.m.last_ib, r16.m.last_ib_dwords, 0u, NVMTL_R_028040_DB_Z_INFO, &v) == 0 &&
              v == (NVMTL_G2_S_028040_FORMAT(NVMTL_G2_V_028040_Z_16) |
                    NVMTL_G2_S_028040_NUM_SAMPLES(0u) |
                    NVMTL_G2_S_028040_SW_MODE(NVMTL_G2_ADDR_SW_64KB_Z_X) |
                    NVMTL_G2_S_028040_MAXMIP(0u) |
                    NVMTL_G2_S_028040_ITERATE_256(1u)),
              "Depth16Unorm DB_Z_INFO Z_16 + SW_64KB_Z_X + ITERATE_256");
        CHECK(test_ib_find_reg(r16.m.last_ib, r16.m.last_ib_dwords, 0u, NVMTL_R_028044_DB_STENCIL_INFO, &v) == 0 &&
              v == NVMTL_G2_S_028044_ITERATE_256(1u), "Depth16Unorm DB_STENCIL_INFO invalid + ITERATE_256");
        CHECK(r16.m.fill_calls == 1u && r16.m.last_fill_elem == 2u && r16.m.last_fill_pattern == 0xFFFFu,
              "Depth16Unorm clear fills 16-bit elements with quantized 1.0 (0xFFFF)");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r16);
    }

    /* Depth16Unorm with a stencil attachment stays fail-closed. */
    scene_opts_defaults(&o);
    o.depth_mode = 1;
    o.depth_override = 1;
    o.depth_mode = 2;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_FORMAT, "Depth16Unorm with stencil rejected");

    scene_opts_defaults(&o);
    o.depth_mode = 1;
    o.depth_override = 2;
    expect_scene_fail(&o, NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR, "NaN clear depth rejected");

    scene_opts_defaults(&o);
    o.depth_mode = 1;
    o.depth_override = 3;
    expect_scene_fail(&o, NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR, "depth/color dimension mismatch rejected");

    scene_opts_defaults(&o);
    o.depth_mode = 1;
    o.depth_override = 4;
    expect_scene_fail(&o, NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR, "combined D32F_S8 descriptor rejected");

    scene_opts_defaults(&o);
    o.depth_mode = 1;
    o.depth_override = 5;
    expect_scene_fail(&o, NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR, "combined D24S8 descriptor rejected");

    scene_opts_defaults(&o);
    o.depth_mode = 1;
    o.depth_override = 6;
    expect_scene_fail(&o, NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR, "D32F_S8 without stencil plane rejected");

    scene_opts_defaults(&o);
    o.depth_mode = 1;
    o.set_depth_clip = 1;
    o.clip_mode = 2u;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "invalid depth clip mode rejected");
}

static void test_depth_stencil_state(void)
{
    test_rig r;
    scene_opts o;
    nvmtl_g2_runtime_depth_stencil ds;
    uint32_t v = 0u;

    /* Stencil test requires separate D32F_S8. */
    scene_opts_defaults(&o);
    o.depth_mode = 1;
    test_ds_defaults(&ds);
    ds.stencil_active = 1u;
    o.set_ds = 1;
    o.ds = ds;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "stencil test on D32F-only rejected");

    /* Depth/stencil state without attachment. */
    scene_opts_defaults(&o);
    test_ds_defaults(&ds);
    ds.depth_compare_function = NVMTL_G2_MTL_CMP_LESS;
    o.set_ds = 1;
    o.ds = ds;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "depth compare without attachment rejected");

    scene_opts_defaults(&o);
    test_ds_defaults(&ds);
    ds.depth_write_enable = 1u;
    o.set_ds = 1;
    o.ds = ds;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "depth write without attachment rejected");

    /* Invalid compare / mask / stencil ref / op. */
    scene_opts_defaults(&o);
    o.depth_mode = 1;
    test_ds_defaults(&ds);
    ds.depth_compare_function = 8u;
    o.set_ds = 1;
    o.ds = ds;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "invalid depth compare >7 rejected");

    scene_opts_defaults(&o);
    o.depth_mode = 1;
    test_ds_defaults(&ds);
    ds.front_read_mask = 0x100u;
    o.set_ds = 1;
    o.ds = ds;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "invalid stencil read mask >0xFF rejected");

    scene_opts_defaults(&o);
    o.depth_mode = 2;
    test_ds_defaults(&ds);
    ds.stencil_active = 1u;
    o.set_ds = 1;
    o.ds = ds;
    o.set_refs = 1;
    o.front_ref = 0x100u;
    o.back_ref = 0u;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "stencil reference >0xFF rejected");

    scene_opts_defaults(&o);
    o.depth_mode = 2;
    test_ds_defaults(&ds);
    ds.stencil_active = 1u;
    ds.front_fail = 8u;
    ds.back_fail = 8u;
    o.set_ds = 1;
    o.ds = ds;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "invalid stencil op rejected");

    /* Separate D32F_S8, front-only stencil state. */
    rig_init(&r);
    scene_opts_defaults(&o);
    o.depth_mode = 2;
    test_ds_defaults(&ds);
    ds.depth_write_enable = 1u;
    ds.depth_compare_function = NVMTL_G2_MTL_CMP_LEQUAL;
    ds.stencil_active = 1u;
    ds.front_compare = 2u; /* MTLCompareFunctionEqual */
    ds.front_fail = NVMTL_G2_MTL_STENCIL_INCR_WRAP;       /* 6 -> 8 */
    ds.front_depth_fail = NVMTL_G2_MTL_STENCIL_DECR_WRAP; /* 7 -> 9 */
    ds.front_pass = NVMTL_G2_MTL_STENCIL_INVERT;          /* 5 -> 7 */
    ds.front_read_mask = 0x7Fu;
    ds.front_write_mask = 0x3Fu;
    ds.front_reference = 0u;
    ds.back_compare = 2u;
    ds.back_fail = NVMTL_G2_MTL_STENCIL_INCR_WRAP;
    ds.back_depth_fail = NVMTL_G2_MTL_STENCIL_DECR_WRAP;
    ds.back_pass = NVMTL_G2_MTL_STENCIL_INVERT;
    ds.back_read_mask = 0x7Fu;
    ds.back_write_mask = 0x3Fu;
    ds.back_reference = 0u;
    o.set_ds = 1;
    o.ds = ds;
    const int rc = run_scene(&r, &o);
    if (rc != 0) fprintf(stderr, "D32F_S8 front stencil failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc == 0, "D32F_S8 front-only stencil encodes");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028040_DB_Z_INFO, &v) == 0 &&
          v == (NVMTL_G2_S_028040_FORMAT(NVMTL_G2_V_028040_Z_32_FLOAT) |
                NVMTL_G2_S_028040_NUM_SAMPLES(0u) |
                NVMTL_G2_S_028040_SW_MODE(NVMTL_G2_ADDR_SW_64KB_Z_X) |
                NVMTL_G2_S_028040_ITERATE_256(1u)), "D32F_S8 DB_Z_INFO SW_MODE=24");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028044_DB_STENCIL_INFO, &v) == 0 &&
          v == (NVMTL_G2_S_028044_FORMAT(NVMTL_G2_V_028044_STENCIL_8) |
                NVMTL_G2_S_028044_SW_MODE(NVMTL_G2_ADDR_SW_64KB_Z_X) |
                NVMTL_G2_S_028044_ITERATE_256(1u) |
                /* W12-NM2: a live stencil plane must NOT set TILE_STENCIL_DISABLE (Mesa
                 * radv_image_tile_stencil_disabled() returns false for any format with stencil). */
                NVMTL_G2_S_028044_TILE_STENCIL_DISABLE(0u)), "D32F_S8 DB_STENCIL_INFO STENCIL_8 SW_MODE=24");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_02804C_DB_STENCIL_READ_BASE, &v) == 0 &&
          v == (uint32_t)((T_S8_VA >> 8) & 0xFFFFFFFFull), "DB_STENCIL_READ_BASE = s8_va >> 8");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_028054_DB_STENCIL_WRITE_BASE, &v) == 0 &&
          v == (uint32_t)((T_S8_VA >> 8) & 0xFFFFFFFFull), "DB_STENCIL_WRITE_BASE = s8_va >> 8");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_02806C_DB_STENCIL_READ_BASE_HI, &v) == 0 &&
          v == NVMTL_G2_S_028068_BASE_HI((uint32_t)((T_S8_VA >> 8) >> 32)), "DB_STENCIL_READ_BASE_HI");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028800_DB_DEPTH_CONTROL, &v) == 0 &&
          v == (NVMTL_G2_S_028800_STENCIL_ENABLE(1u) | NVMTL_G2_S_028800_Z_ENABLE(1u) |
                NVMTL_G2_S_028800_Z_WRITE_ENABLE(1u) | NVMTL_G2_S_028800_ZFUNC(3u) |
                NVMTL_G2_S_028800_BACKFACE_ENABLE(0u) | NVMTL_G2_S_028800_STENCILFUNC(2u) |
                NVMTL_G2_S_028800_STENCILFUNC_BF(2u)), "DB_DEPTH_CONTROL stencil + LEQUAL + STENCILFUNC");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_02842C_DB_STENCIL_CONTROL, &v) == 0 &&
          v == (NVMTL_G2_S_02842C_STENCILFAIL(8u) | NVMTL_G2_S_02842C_STENCILZPASS(7u) |
                NVMTL_G2_S_02842C_STENCILZFAIL(9u) | NVMTL_G2_S_02842C_STENCILFAIL_BF(8u) |
                NVMTL_G2_S_02842C_STENCILZPASS_BF(7u) | NVMTL_G2_S_02842C_STENCILZFAIL_BF(9u)),
          "DB_STENCIL_CONTROL mapped GFX11 stencil ops");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_028430_DB_STENCILREFMASK, &v) == 0 &&
          v == (NVMTL_G2_S_028430_STENCILTESTVAL(0u) | NVMTL_G2_S_028430_STENCILMASK(0x7Fu) |
                NVMTL_G2_S_028430_STENCILWRITEMASK(0x3Fu) | NVMTL_G2_S_028430_STENCILOPVAL(1u)),
          "DB_STENCILREFMASK front (ref=0, masks 0x7F/0x3F)");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Independent back-face stencil state + setStencilFront/BackReferenceValue. */
    rig_init(&r);
    scene_opts_defaults(&o);
    o.depth_mode = 2;
    test_ds_defaults(&ds);
    ds.depth_compare_function = NVMTL_G2_MTL_CMP_ALWAYS;
    ds.stencil_active = 1u;
    ds.backface_stencil_enable = 1u;
    ds.front_compare = 2u;
    ds.front_fail = NVMTL_G2_MTL_STENCIL_REPLACE;     /* 2 -> 3 */
    ds.front_depth_fail = NVMTL_G2_MTL_STENCIL_INCR_CLAMP; /* 3 -> 5 */
    ds.front_pass = NVMTL_G2_MTL_STENCIL_KEEP;        /* 0 -> 0 */
    ds.front_read_mask = 0x7Fu;
    ds.front_write_mask = 0x3Fu;
    ds.back_compare = 4u; /* Greater */
    ds.back_fail = NVMTL_G2_MTL_STENCIL_ZERO;         /* 1 -> 1 */
    ds.back_depth_fail = NVMTL_G2_MTL_STENCIL_DECR_CLAMP; /* 4 -> 6 */
    ds.back_pass = NVMTL_G2_MTL_STENCIL_KEEP;         /* 0 -> 0 */
    ds.back_read_mask = 0xFFu;
    ds.back_write_mask = 0xAAu;
    o.set_ds = 1;
    o.ds = ds;
    o.set_refs = 1;
    o.front_ref = 5u;
    o.back_ref = 9u;
    const int rc2 = run_scene(&r, &o);
    if (rc2 != 0) fprintf(stderr, "D32F_S8 back stencil failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc2 == 0, "D32F_S8 front+back stencil encodes");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028800_DB_DEPTH_CONTROL, &v) == 0 &&
          (v & NVMTL_G2_S_028800_BACKFACE_ENABLE(1u)) != 0u &&
          (v & NVMTL_G2_S_028800_STENCILFUNC(0x7u)) == NVMTL_G2_S_028800_STENCILFUNC(2u) &&
          (v & NVMTL_G2_S_028800_STENCILFUNC_BF(0x7u)) == NVMTL_G2_S_028800_STENCILFUNC_BF(4u),
          "BACKFACE_ENABLE + front/back STENCILFUNC");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_02842C_DB_STENCIL_CONTROL, &v) == 0 &&
          v == (NVMTL_G2_S_02842C_STENCILFAIL(3u) | NVMTL_G2_S_02842C_STENCILZPASS(0u) |
                NVMTL_G2_S_02842C_STENCILZFAIL(5u) | NVMTL_G2_S_02842C_STENCILFAIL_BF(1u) |
                NVMTL_G2_S_02842C_STENCILZPASS_BF(0u) | NVMTL_G2_S_02842C_STENCILZFAIL_BF(6u)),
          "DB_STENCIL_CONTROL front/back ops");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_028430_DB_STENCILREFMASK, &v) == 0 &&
          v == (NVMTL_G2_S_028430_STENCILTESTVAL(5u) | NVMTL_G2_S_028430_STENCILMASK(0x7Fu) |
                NVMTL_G2_S_028430_STENCILWRITEMASK(0x3Fu) | NVMTL_G2_S_028430_STENCILOPVAL(1u)),
          "DB_STENCILREFMASK front ref=5");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_028434_DB_STENCILREFMASK_BF, &v) == 0 &&
          v == (NVMTL_G2_S_028430_STENCILTESTVAL(9u) | NVMTL_G2_S_028430_STENCILMASK(0xFFu) |
                NVMTL_G2_S_028430_STENCILWRITEMASK(0xAAu) | NVMTL_G2_S_028430_STENCILOPVAL(1u)),
          "DB_STENCILREFMASK_BF back ref=9");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* All 8 Metal stencil ops map to GFX11 DB_STENCIL_CONTROL encodings. */
    static const uint32_t mtl_ops[8] = {
        NVMTL_G2_MTL_STENCIL_KEEP, NVMTL_G2_MTL_STENCIL_ZERO, NVMTL_G2_MTL_STENCIL_REPLACE,
        NVMTL_G2_MTL_STENCIL_INCR_CLAMP, NVMTL_G2_MTL_STENCIL_DECR_CLAMP, NVMTL_G2_MTL_STENCIL_INVERT,
        NVMTL_G2_MTL_STENCIL_INCR_WRAP, NVMTL_G2_MTL_STENCIL_DECR_WRAP,
    };
    static const uint32_t gfx_ops[8] = { 0u, 1u, 3u, 5u, 6u, 7u, 8u, 9u };
    for (int i = 0; i < 8; i++) {
        rig_init(&r);
        scene_opts_defaults(&o);
        o.depth_mode = 2;
        test_ds_defaults(&ds);
        ds.stencil_active = 1u;
        ds.front_compare = 7u;
        ds.front_fail = mtl_ops[i];
        ds.front_depth_fail = NVMTL_G2_MTL_STENCIL_KEEP;
        ds.front_pass = NVMTL_G2_MTL_STENCIL_KEEP;
        ds.back_compare = 7u;
        ds.back_fail = mtl_ops[i];
        ds.back_depth_fail = NVMTL_G2_MTL_STENCIL_KEEP;
        ds.back_pass = NVMTL_G2_MTL_STENCIL_KEEP;
        o.set_ds = 1;
        o.ds = ds;
        const int rce = run_scene(&r, &o);
        if (rce != 0) fprintf(stderr, "stencil op %u failed: %s\n", mtl_ops[i],
                              nvmtl_g2_runtime_last_error());
        CHECK(rce == 0, "stencil op mapping encodes");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_02842C_DB_STENCIL_CONTROL, &v) == 0 &&
              (v & NVMTL_G2_S_02842C_STENCILFAIL(0xFu)) == NVMTL_G2_S_02842C_STENCILFAIL(gfx_ops[i]) &&
              (v & NVMTL_G2_S_02842C_STENCILFAIL_BF(0xFu)) == NVMTL_G2_S_02842C_STENCILFAIL_BF(gfx_ops[i]),
              "Metal stencil op -> GFX11 STENCILFAIL encoding");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
}

static void test_raster_viewport_scissor(void)
{
    test_rig r;
    scene_opts o;
    uint32_t v = 0u;

    static const uint32_t culls[3] = {
        NVMTL_G2_MTL_CULL_NONE, NVMTL_G2_MTL_CULL_FRONT, NVMTL_G2_MTL_CULL_BACK,
    };
    for (int i = 0; i < 3; i++) {
        rig_init(&r);
        scene_opts_defaults(&o);
        o.set_cull = 1;
        o.cull = culls[i];
        o.set_winding = 1;
        o.winding = NVMTL_G2_MTL_WINDING_CCW;
        const int rc = run_scene(&r, &o);
        if (rc != 0) fprintf(stderr, "cull %u failed: %s\n", culls[i], nvmtl_g2_runtime_last_error());
        CHECK(rc == 0, "cull/winding encode ok");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028814_PA_SU_SC_MODE_CNTL, &v) == 0 &&
              v == (NVMTL_G2_S_028814_CULL_FRONT(culls[i] == NVMTL_G2_MTL_CULL_FRONT ? 1u : 0u) |
                    NVMTL_G2_S_028814_CULL_BACK(culls[i] == NVMTL_G2_MTL_CULL_BACK ? 1u : 0u) |
                    NVMTL_G2_S_028814_FACE(0u) |
                    NVMTL_G2_S_028814_POLYMODE_FRONT_PTYPE(NVMTL_G2_V_028814_X_DRAW_TRIANGLES) |
                    NVMTL_G2_S_028814_POLYMODE_BACK_PTYPE(NVMTL_G2_V_028814_X_DRAW_TRIANGLES)),
              "PA_SU_SC_MODE_CNTL cull + Metal CCW winding");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    rig_init(&r);
    scene_opts_defaults(&o);
    o.set_winding = 1;
    o.winding = NVMTL_G2_MTL_WINDING_CW;
    CHECK(run_scene(&r, &o) == 0, "CW winding encodes");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028814_PA_SU_SC_MODE_CNTL, &v) == 0 &&
          (v & NVMTL_G2_S_028814_FACE(1u)) != 0u, "Metal CW -> PA_SU_SC_MODE_CNTL.FACE=1");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    scene_opts_defaults(&o);
    o.set_cull = 1;
    o.cull = 3u;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "invalid cull mode rejected");

    scene_opts_defaults(&o);
    o.set_winding = 1;
    o.winding = 2u;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "invalid front-facing winding rejected");

    /* Explicit viewport register mapping. */
    rig_init(&r);
    scene_opts_defaults(&o);
    o.set_vp = 1;
    o.vp.x = 4.0f;
    o.vp.y = 8.0f;
    o.vp.width = 32.0f;
    o.vp.height = 16.0f;
    o.vp.min_depth = 0.25f;
    o.vp.max_depth = 0.75f;
    const int rcvp = run_scene(&r, &o);
    if (rcvp != 0) fprintf(stderr, "explicit viewport failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rcvp == 0, "explicit viewport encodes");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_0282D0_PA_SC_VPORT_ZMIN_0, &v) == 0 &&
          v == test_f32(0.25f) &&
          test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_0282D4_PA_SC_VPORT_ZMAX_0, &v) == 0 &&
          v == test_f32(0.75f), "VPORT_ZMIN_0/ZMAX_0");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_02843C_PA_CL_VPORT_XSCALE, &v) == 0 &&
          v == test_f32(16.0f) &&
          test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028440_PA_CL_VPORT_XOFFSET, &v) == 0 &&
          v == test_f32(20.0f) &&
          test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028444_PA_CL_VPORT_YSCALE, &v) == 0 &&
          v == test_f32(-8.0f) &&
          test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028448_PA_CL_VPORT_YOFFSET, &v) == 0 &&
          v == test_f32(16.0f) &&
          test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_02844C_PA_CL_VPORT_ZSCALE, &v) == 0 &&
          v == test_f32(0.5f) &&
          test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028450_PA_CL_VPORT_ZOFFSET, &v) == 0 &&
          v == test_f32(0.25f),
          "PA_CL_VPORT_X/Y/Z scale+offset (Metal clip +Y -> viewport top: YSCALE = -8, YOFFSET = 16)");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Default viewport + full-target scissor registers. */
    rig_init(&r);
    scene_opts_defaults(&o);
    CHECK(run_scene(&r, &o) == 0, "default viewport/scissor encodes");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_02843C_PA_CL_VPORT_XSCALE, &v) == 0 &&
          v == test_f32(32.0f) &&
          test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028440_PA_CL_VPORT_XOFFSET, &v) == 0 &&
          v == test_f32(32.0f) &&
          test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_02844C_PA_CL_VPORT_ZSCALE, &v) == 0 &&
          v == test_f32(1.0f), "default viewport derived from RT size");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028204_PA_SC_WINDOW_SCISSOR_TL, &v) == 0 &&
          v == NVMTL_G2_SCISSOR_TL(0u, 0u) &&
          test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028208_PA_SC_WINDOW_SCISSOR_BR, &v) == 0 &&
          v == NVMTL_G2_SCISSOR_BR(64u, 64u), "default full-target window scissor");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Explicit scissor register mapping. */
    rig_init(&r);
    scene_opts_defaults(&o);
    o.set_sc = 1;
    o.sc.x = 8u;
    o.sc.y = 4u;
    o.sc.width = 32u;
    o.sc.height = 24u;
    CHECK(run_scene(&r, &o) == 0, "explicit scissor encodes");
    const uint32_t stl = NVMTL_G2_SCISSOR_TL(8u, 4u);
    const uint32_t sbr = NVMTL_G2_SCISSOR_BR(40u, 28u);
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028204_PA_SC_WINDOW_SCISSOR_TL, &v) == 0 &&
          v == stl &&
          test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028208_PA_SC_WINDOW_SCISSOR_BR, &v) == 0 &&
          v == sbr, "PA_SC_WINDOW_SCISSOR matches viewport scissor");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028240_PA_SC_GENERIC_SCISSOR_TL, &v) == 0 &&
          v == stl &&
          test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028244_PA_SC_GENERIC_SCISSOR_BR, &v) == 0 &&
          v == sbr, "PA_SC_GENERIC_SCISSOR matches viewport scissor");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028250_PA_SC_VPORT_SCISSOR_0_TL, &v) == 0 &&
          v == stl &&
          test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028254_PA_SC_VPORT_SCISSOR_0_BR, &v) == 0 &&
          v == sbr, "PA_SC_VPORT_SCISSOR_0 matches viewport scissor");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Invalid viewport / scissor fail closed. */
    {
        nvmtl_g2_viewport_t vp;
        scene_opts_defaults(&o);
        test_vp_default(&vp);
        vp.x = NAN;
        o.set_vp = 1;
        o.vp = vp;
        expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "NaN viewport rejected");

        scene_opts_defaults(&o);
        test_vp_default(&vp);
        vp.width = 0.0f;
        o.set_vp = 1;
        o.vp = vp;
        expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "zero-width viewport rejected");

        scene_opts_defaults(&o);
        test_vp_default(&vp);
        vp.min_depth = 0.75f;
        vp.max_depth = 0.25f;
        o.set_vp = 1;
        o.vp = vp;
        expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "viewport min_depth > max_depth rejected");

        scene_opts_defaults(&o);
        test_vp_default(&vp);
        vp.max_depth = 1.5f;
        o.set_vp = 1;
        o.vp = vp;
        expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "viewport max_depth > 1 rejected");

        scene_opts_defaults(&o);
        test_vp_default(&vp);
        vp.min_depth = -0.1f;
        o.set_vp = 1;
        o.vp = vp;
        expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "viewport min_depth < 0 rejected");

        scene_opts_defaults(&o);
        o.set_sc = 1;
        o.sc.x = 40u;
        o.sc.y = 0u;
        o.sc.width = 32u;
        o.sc.height = 8u;
        expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "scissor out of bounds rejected");

        scene_opts_defaults(&o);
        o.set_sc = 1;
        o.sc.x = 0u;
        o.sc.y = 0u;
        o.sc.width = 0u;
        o.sc.height = 8u;
        expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "zero-width scissor rejected");

        scene_opts_defaults(&o);
        o.set_sc = 1;
        o.sc.x = 0u;
        o.sc.y = 60u;
        o.sc.width = 8u;
        o.sc.height = 8u;
        expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "scissor y+height out of bounds rejected");
    }
}

/* ---- Fail-Closed Matrix, IO, Gate-Off & Invariant Validator Tests ------------------------------------------------ */

static void expect_rig_fail(test_rig *r, uint64_t bit, const char *why)
{
    rig_install_hook(r);
    nvmtl_g2_runtime_stats_reset();
    const int rc = nvmtl_g2_runtime_encode_and_submit(r->cap, &r->io, &r->res);
    if (rc == 0) fprintf(stderr, "expect_rig_fail [%s]: unexpectedly succeeded\n", why);
    CHECK(rc == -1 && r->m.submit_calls == 0, "fail-closed mutated scene rejected without submit");
    expect_stats_fail(bit, why);
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(r);
}

static void test_fail_closed_state_matrix(void)
{
    scene_opts o;
    test_rig r;

    /* Load/store actions, resolve, sample count. */
    /* Wave 16 W16-NM2: sRGB/HDR/R8/RG8/MRT clears are supported; non-finite clear values fail closed. */
    scene_opts_defaults(&o);
    o.load_clear = 1;
    o.clear_nan = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_CLEAR, "non-finite color clear value rejected");

    scene_opts_defaults(&o);
    o.color_has_resolve = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_MSAA, "color resolve texture without 4x source rejected");

    scene_opts_defaults(&o);
    o.color_sample_count = 2u;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_MSAA, "color MSAA sample_count=2 rejected");

    scene_opts_defaults(&o);
    o.pipe_sample_count = 4u;
    o.color_sample_count = 4u;
    o.load_clear = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_MSAA, "4x MSAA color clear fails closed as unsupported MSAA");

    scene_opts_defaults(&o);
    o.depth_mode = 1;
    o.depth_stencil_load_clear = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_CLEAR, "stencil clear without D32F_S8 plane rejected");

    scene_opts_defaults(&o);
    o.depth_mode = 1;
    o.depth_has_resolve = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_RESOLVE, "depth resolve texture rejected");

    scene_opts_defaults(&o);
    o.depth_mode = 1;
    o.depth_sample_count = 2u;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_MSAA, "depth MSAA sample_count=2 rejected");

    scene_opts_defaults(&o);
    o.note_color_store2 = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_MSAA, "color resolve store action without 4x source rejected");

    scene_opts_defaults(&o);
    o.depth_mode = 1;
    o.note_depth_store2 = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "depth resolve store action rejected");

    scene_opts_defaults(&o);
    o.depth_mode = 1;
    o.note_stencil_store2 = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "stencil resolve store action rejected");

    /* Pipeline feature flags. */
    scene_opts_defaults(&o);
    o.pipe_tess = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "pipeline tessellation rejected");

    scene_opts_defaults(&o);
    o.pipe_fbfetch = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "pipeline framebuffer fetch rejected");

    scene_opts_defaults(&o);
    o.pipe_storage = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "pipeline storage texture write rejected");

    scene_opts_defaults(&o);
    o.pipe_vdesc = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "pipeline vertex descriptor rejected");

    scene_opts_defaults(&o);
    o.pipe_sample_count = 2u;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_MSAA, "pipeline sample_count=2 rejected");

    /* Pass-level ineligible flags. */
    scene_opts_defaults(&o);
    o.pass_custom_samples = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "custom sample positions rejected");

    scene_opts_defaults(&o);
    o.pass_array_len2 = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "render target array length >1 rejected");

    scene_opts_defaults(&o);
    o.pass_visibility = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "visibility result buffer rejected");

    scene_opts_defaults(&o);
    o.pass_prior_encoder = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "prior RADV encoder rejected");

    /* Raster / blend-color / query state. Wave 15 W15-NM2: line fill + blend color are now native. */
    scene_opts_defaults(&o);
    o.set_line_fill = 1;
    {
        test_rig lf;
        nvmtl_g2_runtime_pipeline lpd;
        uint32_t lv = 0u;
        rig_init(&lf);
        test_pipe_default_1rt(&lpd, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM);
        o.set_pipe = 1;
        o.pipe = lpd;
        const int rc = run_scene(&lf, &o);
        if (rc != 0) fprintf(stderr, "line fill mode failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(rc == 0, "line fill mode encodes natively");
        CHECK(test_ib_find_reg(lf.m.last_ib, lf.m.last_ib_dwords, 0u, NVMTL_R_028814_PA_SU_SC_MODE_CNTL, &lv) == 0 &&
              (lv & NVMTL_G2_S_028814_POLY_MODE(3u)) == NVMTL_G2_S_028814_POLY_MODE(NVMTL_G2_V_028814_X_DUAL_MODE) &&
              (lv & NVMTL_G2_S_028814_POLYMODE_FRONT_PTYPE(7u)) == NVMTL_G2_S_028814_POLYMODE_FRONT_PTYPE(NVMTL_G2_V_028814_X_DRAW_LINES) &&
              (lv & NVMTL_G2_S_028814_POLYMODE_BACK_PTYPE(7u)) == NVMTL_G2_S_028814_POLYMODE_BACK_PTYPE(NVMTL_G2_V_028814_X_DRAW_LINES) &&
              (lv & NVMTL_G2_S_028814_KEEP_TOGETHER_ENABLE(1u)) != 0u,
              "PA_SU_SC_MODE_CNTL line fill bits");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&lf);
    }

    scene_opts_defaults(&o);
    o.set_depth_bias = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "depth bias rejected");

    scene_opts_defaults(&o);
    o.set_blend_color = 1;
    o.blend_color[0] = 0.25f;
    o.blend_color[1] = 0.5f;
    o.blend_color[2] = 0.75f;
    o.blend_color[3] = 1.0f;
    {
        test_rig bc;
        nvmtl_g2_runtime_pipeline bpd;
        uint32_t bv = 0u;
        rig_init(&bc);
        test_pipe_default_1rt(&bpd, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM);
        o.set_pipe = 1;
        o.pipe = bpd;
        const int rc = run_scene(&bc, &o);
        if (rc != 0) fprintf(stderr, "blend color failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(rc == 0, "non-zero blend color encodes natively");
        CHECK(test_ib_find_reg(bc.m.last_ib, bc.m.last_ib_dwords, 0u, NVMTL_G2_R_028414_CB_BLEND_RED, &bv) == 0 &&
              bv == test_f32(0.25f) &&
              test_ib_find_reg(bc.m.last_ib, bc.m.last_ib_dwords, 0u, NVMTL_G2_R_028420_CB_BLEND_ALPHA, &bv) == 0 &&
              bv == test_f32(1.0f), "CB_BLEND_RED..ALPHA programmed");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&bc);
    }

    scene_opts_defaults(&o);
    o.vis_or_counter = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "visibility buffer note rejected");

    scene_opts_defaults(&o);
    o.vis_or_counter = 2;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "counter sampling note rejected");

    /* Pipeline / AIR / draw-list failures. */
    scene_opts_defaults(&o);
    o.no_pipeline = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_SHADER_COMPILE_REJECT, "draw without pipeline rejected");

    scene_opts_defaults(&o);
    o.clear_pipe = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_SHADER_COMPILE_REJECT, "set_pipeline(NULL) rejected");

    scene_opts_defaults(&o);
    o.empty_vs_air = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_SHADER_COMPILE_REJECT, "empty VS AIR rejected");

    scene_opts_defaults(&o);
    o.draw_count = 0;
    expect_scene_fail(&o, NVMTL_G2_FB_NULL_OR_MALFORMED, "zero draws rejected");

    scene_opts_defaults(&o);
    o.draw_count = (int)NVMTL_G2_MAX_DRAWS + 1;
    expect_scene_fail(&o, NVMTL_G2_FB_NULL_OR_MALFORMED, "draw overflow >256 rejected");

    scene_opts_defaults(&o);
    o.indirect_draw = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "indirect draw rejected");

    scene_opts_defaults(&o);
    o.tess_draw = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "tessellation draw rejected");

    scene_opts_defaults(&o);
    o.prim_set = 1;
    o.prim_type = 5u; /* MTLPrimitiveTypeTriangleFan */
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "TriangleFan topology rejected");

    scene_opts_defaults(&o);
    o.zero_vertex_count = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_NULL_OR_MALFORMED, "zero vertex count rejected");

    scene_opts_defaults(&o);
    o.zero_instance_count = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_NULL_OR_MALFORMED, "zero instance count rejected");

    scene_opts_defaults(&o);
    o.base_instance = 0x100000000ull;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "base_instance > 32 bits rejected");

    scene_opts_defaults(&o);
    o.vertex_start = 0x80000000ull;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "vertex_start > INT32_MAX rejected");

    scene_opts_defaults(&o);
    o.vertex_start = 250ull;
    o.vertex_count = 10u;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "non-indexed range exceeds VBO bounds rejected");

    /* Indexed draw validation. */
    scene_opts_defaults(&o);
    o.indexed_mode = 1;
    o.zero_index_count = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_NULL_OR_MALFORMED, "zero index count rejected");

    scene_opts_defaults(&o);
    o.indexed_mode = 1;
    o.ibo_no_native = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "IBO lacking native backing rejected");

    scene_opts_defaults(&o);
    o.indexed_mode = 1;
    o.ibo_unalign = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "unaligned UInt16 IBO VA rejected");

    scene_opts_defaults(&o);
    o.indexed_mode = 2;
    o.ibo_offset = 2ull;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "UInt32 IBO offset not 4B aligned rejected");

    scene_opts_defaults(&o);
    o.indexed_mode = 1;
    o.ibo_buf_size = 12ull;
    o.index_count = 8u;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "index count exceeds 16-bit IBO range rejected");

    scene_opts_defaults(&o);
    o.indexed_mode = 2;
    o.ibo_buf_size = 20ull;
    o.index_count = 6u;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "index count exceeds 32-bit IBO range rejected");

    scene_opts_defaults(&o);
    o.indexed_mode = 1;
    o.ibo_offset = 4ull;
    o.ibo_buf_size = 4ull;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "IBO offset >= buffer size rejected");

    scene_opts_defaults(&o);
    o.indexed_mode = 1;
    o.base_vertex = -1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "negative base_vertex rejected");

    scene_opts_defaults(&o);
    o.indexed_mode = 1;
    o.base_vertex = 0x80000000ll;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "base_vertex > INT32_MAX rejected");

    /* VBO / FBO binding failures. */
    scene_opts_defaults(&o);
    o.vbo_no_native = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "VS vertex buffer lacking native backing rejected");

    scene_opts_defaults(&o);
    o.vbo_offset = 4096ull;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "VBO offset >= size rejected");

    scene_opts_defaults(&o);
    o.vbo_size = 8ull;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "VBO smaller than one vertex stride rejected");

    scene_opts_defaults(&o);
    o.fbo_no_native = 1;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "PS fragment buffer lacking native backing rejected");

    scene_opts_defaults(&o);
    o.fbo_offset = 256ull;
    expect_scene_fail(&o, NVMTL_G2_FB_UNSUPPORTED_STATE, "PS fragment buffer offset >= size rejected");

    rig_init(&r);
    scene_opts_defaults(&o);
    rig_begin(&r, &o);
    nvmtl_g2_runtime_capture_set_vertex_stride(r.cap, 0u, 0u);
    rig_add_draws(&r, &o);
    rig_end(&r);
    expect_rig_fail(&r, NVMTL_G2_FB_UNSUPPORTED_STATE, "zero vertex stride rejected");

    rig_init(&r);
    scene_opts_defaults(&o);
    rig_begin(&r, &o);
    nvmtl_g2_runtime_capture_set_vertex_stride(r.cap, 0u, 16384u);
    rig_add_draws(&r, &o);
    rig_end(&r);
    expect_rig_fail(&r, NVMTL_G2_FB_UNSUPPORTED_STATE, "vertex stride > 16383 rejected");

    rig_init(&r);
    scene_opts_defaults(&o);
    rig_begin(&r, &o);
    nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 0u, T_VBO_VA + 1ull, T_VBO_VA_A,
                                               T_NATIVE_VB, 4096ull, 0ull, 16u);
    rig_add_draws(&r, &o);
    rig_end(&r);
    expect_rig_fail(&r, NVMTL_G2_FB_UNSUPPORTED_STATE, "unaligned VBO VA rejected");

    /* Wave 18B (Item 272): bound-but-undeclared buffer slots are pruned (ignored), matching Metal semantics. */
    rig_init(&r);
    scene_opts_defaults(&o);
    rig_begin(&r, &o);
    nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 1u, T_VBO_VA, T_VBO_VA_A,
                                               T_NATIVE_VB, 4096ull, 0ull, 16u);
    rig_add_draws(&r, &o);
    rig_end(&r);
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == 0 && r.m.submit_calls == 1,
          "bound-but-undeclared vertex buffer slot 1 is pruned");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    rig_init(&r);
    scene_opts_defaults(&o);
    rig_begin(&r, &o);
    nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, 1u, T_FBO_VA, T_FBO_VA_A,
                                                 T_NATIVE_FB, 256ull, 0ull);
    rig_add_draws(&r, &o);
    rig_end(&r);
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == 0 && r.m.submit_calls == 1,
          "bound-but-undeclared fragment buffer slot 1 is pruned");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Compiler / invariant rejections after a valid capture exists. */
    rig_init(&r);
    scene_opts_defaults(&o);
    rig_build_scene(&r, &o);
    r.mc.fail = 1;
    expect_rig_fail(&r, NVMTL_G2_FB_SHADER_COMPILE_REJECT, "Graphics ABI v2 compiler failure rejected");

    rig_init(&r);
    scene_opts_defaults(&o);
    rig_build_scene(&r, &o);
    r.mc.force_textures = 1;
    expect_rig_fail(&r, NVMTL_G2_FB_SHADER_COMPILE_REJECT, "textured shader rejected");

    rig_init(&r);
    scene_opts_defaults(&o);
    rig_build_scene(&r, &o);
    r.mc.force_ps_baryc = 0;
    expect_rig_fail(&r, NVMTL_G2_FB_SHADER_COMPILE_REJECT, "PS SPI_BARYC_CNTL != 0x20000 rejected");

    rig_init(&r);
    scene_opts_defaults(&o);
    rig_build_scene(&r, &o);
    r.mc.bad_vs_isa = 1;
    expect_rig_fail(&r, NVMTL_G2_FB_SHADER_COMPILE_REJECT, "bad NGG-VS s[0:1] prefix rejected");

    rig_init(&r);
    scene_opts_defaults(&o);
    rig_build_scene(&r, &o);
    r.mc.bad_ps_isa = 1;
    expect_rig_fail(&r, NVMTL_G2_FB_SHADER_COMPILE_REJECT, "PS unconditional discard rejected");
}

static void test_gate_off_variants(void)
{
    test_rig r;
    scene_opts o;
    const char *const names[6] = {
        "unset backend", "radv backend", "kill switch", "G1-only (G2 unset)",
        "mismatched allow proc", "NVMTL_RENDER_G2=0",
    };
    scene_opts_defaults(&o);
    rig_init(&r);
    rig_build_scene(&r, &o);
    rig_install_hook(&r);

    for (int i = 0; i < 6; i++) {
        switch (i) {
        case 0: nvmtl_g2_runtime_configure(T_PROG, NULL, T_PROG, NULL, "1", NULL, 1); break;
        case 1: nvmtl_g2_runtime_configure(T_PROG, "radv", T_PROG, NULL, "1", NULL, 1); break;
        case 2: nvmtl_g2_runtime_configure(T_PROG, "native", T_PROG, "1", "1", NULL, 1); break;
        case 3: nvmtl_g2_runtime_configure(T_PROG, "native", T_PROG, NULL, NULL, NULL, 1); break;
        case 4: nvmtl_g2_runtime_configure(T_PROG, "native", "other_proc", NULL, "1", NULL, 1); break;
        default: nvmtl_g2_runtime_configure(T_PROG, "native", T_PROG, NULL, "0", NULL, 1); break;
        }
        CHECK(nvmtl_g2_runtime_enabled() == 0, "gate-off variant caches disabled fast path");
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (rc == 0) fprintf(stderr, "gate-off [%s] unexpectedly succeeded\n", names[i]);
        CHECK(rc == -1 && r.m.submit_calls == 0 && r.m.register_calls == 0 && r.m.scratch_calls == 0,
              "gate-off variant performs zero GPU callbacks");
        expect_stats_fail(NVMTL_G2_FB_GATE_OFF, names[i]);
    }
    configure_active();
    CHECK(nvmtl_g2_runtime_enabled() == 1, "restore active gate after gate-off variants");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);
}

static void expect_io_fail_after(test_rig *r, uint64_t bit, const char *why,
                                 int want_reg, int want_scratch, int want_submit)
{
    rig_install_hook(r);
    nvmtl_g2_runtime_stats_reset();
    const int rc = nvmtl_g2_runtime_encode_and_submit(r->cap, &r->io, &r->res);
    if (rc == 0) fprintf(stderr, "expect_io_fail_after [%s]: unexpectedly succeeded\n", why);
    CHECK(rc == -1 && r->m.register_calls == want_reg && r->m.scratch_calls == want_scratch &&
          r->m.submit_calls == want_submit, "IO failure callback invocation counts");
    expect_stats_fail(bit, why);
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(r);
}

static void test_io_failures_and_attr_ring(void)
{
    test_rig r;
    scene_opts o;
    scene_opts_defaults(&o);

    /* Invalid attribute ring configurations fail before compile. */
    rig_init(&r);
    rig_build_scene(&r, &o);
    r.io.attr_ring_bytes = 0x8000u;
    expect_io_fail_after(&r, NVMTL_G2_FB_UNSUPPORTED_STATE, "attr ring <64KiB rejected", 0, 0, 0);

    rig_init(&r);
    rig_build_scene(&r, &o);
    r.io.attr_ring_va = 0x0000000010000000ull;
    expect_io_fail_after(&r, NVMTL_G2_FB_UNSUPPORTED_STATE, "low-window attr ring rejected", 0, 0, 0);

    rig_init(&r);
    rig_build_scene(&r, &o);
    r.io.attr_ring_va = T_ATTR_RING_VA + 0x100ull;
    expect_io_fail_after(&r, NVMTL_G2_FB_UNSUPPORTED_STATE, "misaligned attr ring rejected", 0, 0, 0);

    rig_init(&r);
    rig_build_scene(&r, &o);
    r.io.attr_ring_bytes = T_ATTR_RING_BYTES + 0x100u;
    expect_io_fail_after(&r, NVMTL_G2_FB_UNSUPPORTED_STATE, "attr ring non-64KiB multiple rejected", 0, 0, 0);

    rig_init(&r);
    rig_build_scene(&r, &o);
    r.io.submit_ib = NULL;
    expect_io_fail_after(&r, NVMTL_G2_FB_NULL_OR_MALFORMED, "missing submit callback rejected", 0, 0, 0);

    /* Null arguments. */
    rig_init(&r);
    rig_build_scene(&r, &o);
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    CHECK(nvmtl_g2_runtime_encode_and_submit(NULL, &r.io, &r.res) == -1 && r.m.submit_calls == 0,
          "null capture rejected");
    expect_stats_fail(NVMTL_G2_FB_NULL_OR_MALFORMED, "null capture => null_or_malformed");
    nvmtl_g2_runtime_stats_reset();
    CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, NULL, &r.res) == -1 && r.m.submit_calls == 0,
          "null io rejected");
    expect_stats_fail(NVMTL_G2_FB_NULL_OR_MALFORMED, "null io => null_or_malformed");
    nvmtl_g2_runtime_stats_reset();
    CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, NULL) == -1 && r.m.submit_calls == 0,
          "null result rejected");
    expect_stats_fail(NVMTL_G2_FB_NULL_OR_MALFORMED, "null result => null_or_malformed");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Unfinalized capture. */
    rig_init(&r);
    rig_begin(&r, &o);
    rig_add_draws(&r, &o);
    rig_fill_io(&r);
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == -1 && r.m.submit_calls == 0,
          "unfinalized capture rejected");
    expect_stats_fail(NVMTL_G2_FB_NULL_OR_MALFORMED, "unfinalized capture => null_or_malformed");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* IO callback failures. */
    rig_init(&r);
    rig_build_scene(&r, &o);
    r.m.fail_register = 1;
    expect_io_fail_after(&r, NVMTL_G2_FB_IO_OR_SUBMIT, "register_isa failure rejected", 1, 0, 0);

    rig_init(&r);
    rig_build_scene(&r, &o);
    r.m.misalign_isa_va = 1;
    expect_io_fail_after(&r, NVMTL_G2_FB_IO_OR_SUBMIT, "misaligned ISA VA rejected", 1, 0, 0);

    rig_init(&r);
    rig_build_scene(&r, &o);
    r.m.fail_scratch = 1;
    expect_io_fail_after(&r, NVMTL_G2_FB_IO_OR_SUBMIT, "alloc_scratch failure rejected", 2, 1, 0);

    rig_init(&r);
    rig_build_scene(&r, &o);
    r.m.short_scratch = 1;
    expect_io_fail_after(&r, NVMTL_G2_FB_IO_OR_SUBMIT, "undersized scratch rejected", 2, 1, 0);

    rig_init(&r);
    rig_build_scene(&r, &o);
    r.m.misalign_scratch = 1;
    expect_io_fail_after(&r, NVMTL_G2_FB_IO_OR_SUBMIT, "misaligned scratch rejected", 2, 1, 0);

    rig_init(&r);
    rig_build_scene(&r, &o);
    r.m.fail_submit = 1;
    expect_io_fail_after(&r, NVMTL_G2_FB_IO_OR_SUBMIT, "submit_ib failure rejected", 2, 1, 1);

    rig_init(&r);
    rig_build_scene(&r, &o);
    r.mc.force_vs_scratch = 2303;
    expect_io_fail_after(&r, NVMTL_G2_FB_SHADER_COMPILE_REJECT, "non-256B-aligned scratch bpw rejected", 0, 0, 0);
}

static void test_success_variants(void)
{
    test_rig r;
    scene_opts o;
    uint32_t v = 0u;

    /* PS-only scratch allocation (VS has no scratch). */
    rig_init(&r);
    scene_opts_defaults(&o);
    rig_build_scene(&r, &o);
    r.mc.force_vs_scratch = 0;
    r.mc.force_ps_scratch = 1;
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    const int rc_ps = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (rc_ps != 0) fprintf(stderr, "PS-only scratch failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc_ps == 0 && r.m.scratch_calls == 1 && r.m.last_scratch_bpw == 1024u &&
          r.m.last_scratch_waves == NVMTL_G2_RUNTIME_DEFAULT_SCRATCH_WAVES,
          "PS-only scratch allocated with 1024B/wave");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_0286E8_SPI_TMPRING_SIZE, &v) == 0 &&
          v == (NVMTL_G2_S_0286E8_WAVES(NVMTL_G2_RUNTIME_DEFAULT_SCRATCH_WAVES) |
                NVMTL_G2_S_0286E8_WAVESIZE(1024u >> 8)), "SPI_TMPRING_SIZE reflects PS scratch");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* No scratch needed: zero scratch calls and zero scratch regs. */
    rig_init(&r);
    scene_opts_defaults(&o);
    rig_build_scene(&r, &o);
    r.mc.force_vs_scratch = 0;
    r.mc.force_ps_scratch = 0;
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    const int rc_ns = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (rc_ns != 0) fprintf(stderr, "no-scratch failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc_ns == 0 && r.m.scratch_calls == 0 && r.res.elig.needs_scratch == 0,
          "no scratch allocated when disabled");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_0286E8_SPI_TMPRING_SIZE, &v) == 0 &&
          v == 0u &&
          test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_0286EC_SPI_GFX_SCRATCH_BASE_LO, &v) == 0 &&
          v == 0u &&
          test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_0286F0_SPI_GFX_SCRATCH_BASE_HI, &v) == 0 &&
          v == 0u, "scratch registers zeroed without scratch");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* VS without buffer/export (user_sgprs=0); PS without buffer BDA. */
    rig_init(&r);
    scene_opts_defaults(&o);
    o.with_vbo = 0;
    o.with_fbo = 0;
    rig_build_scene(&r, &o);
    r.mc.force_vs_nbuffers = 0;
    r.mc.force_vs_exports = 0;
    r.mc.force_ps_nbuffers = 0;
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    const int rc_nb = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (rc_nb != 0) fprintf(stderr, "no-buffer shaders failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc_nb == 0, "VS/PS without buffer BDA encodes");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Supported topology mapping: Point, Line, TriangleStrip. */
    static const uint32_t prims[3] = { 0u, 1u, 4u };
    static const uint32_t gfx_prims[3] = {
        (uint32_t)NVMTL_G2_PRIM_POINTLIST, (uint32_t)NVMTL_G2_PRIM_LINELIST,
        (uint32_t)NVMTL_G2_PRIM_TRISTRIP,
    };
    for (int i = 0; i < 3; i++) {
        rig_init(&r);
        scene_opts_defaults(&o);
        o.prim_set = 1;
        o.prim_type = prims[i];
        const int rce = run_scene(&r, &o);
        if (rce != 0) fprintf(stderr, "prim %u failed: %s\n", prims[i], nvmtl_g2_runtime_last_error());
        CHECK(rce == 0, "supported primitive topology encodes");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 3u, NVMTL_R_030908_VGT_PRIMITIVE_TYPE, &v) == 0 &&
              v == gfx_prims[i], "VGT_PRIMITIVE_TYPE follows Metal topology");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* MTLLoadActionLoad + MTLStoreActionDontCare are supported on color attachments. */
    rig_init(&r);
    scene_opts_defaults(&o);
    rig_begin(&r, &o);
    {
        nvmtl_g2_runtime_color_attachment ca;
        fill_color_att(&ca, T_RT0_VA, T_RT0_VA_A, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM, 64u, 64u, 256u);
        ca.load_action = NVMTL_G2_MTL_LOAD_LOAD;
        ca.store_action = NVMTL_G2_MTL_STORE_DONT_CARE;
        nvmtl_g2_runtime_capture_set_color_attachment(r.cap, 0u, &ca);
    }
    rig_add_draws(&r, &o);
    rig_end(&r);
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == 0,
          "color Load/DontCare store allowed");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);
}

/* ---- Direct Invariant Validator Mutation Tests ------------------------------------------------------------------- */

typedef struct {
    nvmtl_g2_pass_desc_t pass;
    nvmtl_g2_draw_t draw;
    nvmtl_g1_runtime_compiled_shader vs;
    nvmtl_g1_runtime_compiled_shader ps;
    const nvmtl_g1_runtime_compiled_shader *vs_ptrs[1];
    const nvmtl_g1_runtime_compiled_shader *ps_ptrs[1];
    uint32_t *ib_buf;
    nvmtl_gfx11_ib gfx_ib;
    uint32_t *ib;
    size_t ndw;
    mock_compile_ctx mc;
} ref_pass_rig;

static int ref_pass_build(ref_pass_rig *rr)
{
    memset(rr, 0, sizeof *rr);
    mock_compile_reset(&rr->mc);
    rr->mc.force_mrt2 = 1;
    rr->mc.force_late_alloc = 1;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile_graphics, &rr->mc);
    if (nvmtl_g2_runtime_compile_graphics_air("vs_air", NULLARC_AIR_NIR_STAGE_VERTEX, &rr->vs) != 0)
        return -1;
    if (nvmtl_g2_runtime_compile_graphics_air("ps_air", NULLARC_AIR_NIR_STAGE_FRAGMENT, &rr->ps) != 0)
        return -1;

    nvmtl_g2_pass_desc_t *p = &rr->pass;
    p->color_target_count = 2u;
    p->color_targets[0].gpu_va = T_RT0_VA;
    p->color_targets[0].width = 64u;
    p->color_targets[0].height = 64u;
    p->color_targets[0].pitch_bytes = 256u;
    p->color_targets[0].format = NVMTL_G2_COLOR_FMT_BGRA8_UNORM;
    p->color_targets[0].blend = NVMTL_G2_BLEND_PREMUL_SRCOVER;
    p->color_targets[0].write_mask = 0xFu;
    p->color_targets[1].gpu_va = T_RT1_VA;
    p->color_targets[1].width = 64u;
    p->color_targets[1].height = 64u;
    p->color_targets[1].pitch_bytes = 256u;
    p->color_targets[1].format = NVMTL_G2_COLOR_FMT_RGBA8_UNORM;
    p->color_targets[1].blend = NVMTL_G2_BLEND_ADDITIVE;
    p->color_targets[1].write_mask = 0xFu;
    p->depth_target.format = NVMTL_G2_DEPTH_FMT_D32F_S8;
    p->depth_target.z_gpu_va = T_D32F_VA;
    p->depth_target.stencil_gpu_va = T_S8_VA;
    p->depth_target.width = 64u;
    p->depth_target.height = 64u;
    p->depth_target.z_sw_mode = NVMTL_G2_ADDR_SW_64KB_Z_X;
    p->depth_target.s_sw_mode = NVMTL_G2_ADDR_SW_64KB_Z_X;
    p->depth_target.clear_depth = 0.5f;
    p->depth_target.clear_stencil = 0x3Cu;
    p->sample_count = 1u;
    p->viewport.x = 0.0f;
    p->viewport.y = 0.0f;
    p->viewport.width = 64.0f;
    p->viewport.height = 64.0f;
    p->viewport.min_depth = 0.0f;
    p->viewport.max_depth = 1.0f;
    p->has_scissor = 1;
    p->scissor.x = 4u;
    p->scissor.y = 8u;
    p->scissor.width = 32u;
    p->scissor.height = 24u;
    p->raster.cull_mode = NVMTL_G2_CULL_BACK;
    p->raster.front_face = NVMTL_G2_FRONT_FACE_CW;
    p->raster.provoking_vtx_last = 0;
    p->depth_stencil.depth_test_enable = 1;
    p->depth_stencil.depth_write_enable = 1;
    p->depth_stencil.depth_compare_op = NVMTL_G2_CMP_LESS;
    p->depth_stencil.stencil_test_enable = 1;
    p->depth_stencil.backface_stencil_enable = 1;
    p->depth_stencil.front_stencil.compare_op = NVMTL_G2_CMP_EQUAL;
    p->depth_stencil.front_stencil.fail_op = NVMTL_G2_STENCIL_OP_REPLACE;
    p->depth_stencil.front_stencil.depth_fail_op = NVMTL_G2_STENCIL_OP_KEEP;
    p->depth_stencil.front_stencil.pass_op = NVMTL_G2_STENCIL_OP_INCR_CLAMP;
    p->depth_stencil.front_stencil.reference = 5u;
    p->depth_stencil.front_stencil.read_mask = 0x7Fu;
    p->depth_stencil.front_stencil.write_mask = 0x3Fu;
    p->depth_stencil.back_stencil.compare_op = NVMTL_G2_CMP_GREATER;
    p->depth_stencil.back_stencil.fail_op = NVMTL_G2_STENCIL_OP_DECR_CLAMP;
    p->depth_stencil.back_stencil.depth_fail_op = NVMTL_G2_STENCIL_OP_ZERO;
    p->depth_stencil.back_stencil.pass_op = NVMTL_G2_STENCIL_OP_INVERT;
    p->depth_stencil.back_stencil.reference = 9u;
    p->depth_stencil.back_stencil.read_mask = 0xFFu;
    p->depth_stencil.back_stencil.write_mask = 0xAAu;
    p->depth_stencil.depth_clamp_enable = 1;
    p->attr_ring_va = T_ATTR_RING_VA;
    p->attr_ring_bytes = T_ATTR_RING_BYTES;
    p->scratch_va = T_SCRATCH_VA;
    p->scratch_waves = NVMTL_G2_RUNTIME_DEFAULT_SCRATCH_WAVES;
    p->scratch_bytes_per_wave = 2304u;
    p->fence_va = T_FENCE_VA;
    p->fence_seq = 0x123456789ull;

    nvmtl_g2_draw_t *d = &rr->draw;
    d->vs.isa_va = T_VS_ISA_VA;
    d->vs.wave_size = 32u;
    d->vs.rsrc1 = rr->vs.rsrc1;
    d->vs.rsrc2 = rr->vs.rsrc2;
    d->vs.rsrc3 = rr->vs.rsrc3;
    d->vs.rsrc4 = rr->vs.rsrc4;
    d->vs.vs_param_exports = rr->vs.vs_param_exports;
    d->vs.ubo_va = T_VBO_VA;
    d->vs.user_sgpr_count = rr->vs.user_sgprs;
    d->ps.isa_va = T_PS_ISA_VA;
    d->ps.wave_size = 32u;
    d->ps.rsrc1 = rr->ps.rsrc1;
    d->ps.rsrc2 = rr->ps.rsrc2;
    d->ps.rsrc3 = rr->ps.rsrc3;
    d->ps.rsrc4 = rr->ps.rsrc4;
    d->ps.spi_ps_input_ena = rr->ps.spi_ps_input_ena;
    d->ps.spi_ps_input_addr = rr->ps.spi_ps_input_addr;
    d->ps.num_interp = rr->ps.spi_ps_in_control & 0x3Fu;
    d->ps.spi_shader_col_format = rr->ps.spi_shader_col_format;
    d->ps.cb_shader_mask = rr->ps.cb_shader_mask;
    d->ps.db_shader_control = rr->ps.db_shader_control;
    d->ps.spi_baryc_cntl = rr->ps.spi_baryc_cntl;
    d->ps.n_ps_input_cntl = rr->ps.spi_ps_input_cntl_count;
    for (uint32_t k = 0u; k < rr->ps.spi_ps_input_cntl_count && k < NVMTL_G2_MAX_PS_INPUT_CNTL; k++)
        d->ps.ps_input_cntl[k] = rr->ps.spi_ps_input_cntl[k];
    d->ps.ubo_va = T_FBO_VA;
    d->ps.user_sgpr_count = rr->ps.user_sgprs;
    d->ps.has_discard = rr->ps.has_discard ? 1 : 0;
    d->ps.exports_depth = 0;
    d->prim_type = NVMTL_G2_PRIM_TRILIST;
    d->vbo_count = 0u;
    d->vbo_table_va = 0ull;
    d->index_type = NVMTL_G2_INDEX_UINT16;
    d->ibo_va = T_IBO_VA;
    d->ibo_max_indices = 512u;
    d->vertex_or_index_count = 6u;
    d->base_vertex = 4;
    d->instance_count = 1u;
    d->first_instance = 2u;
    p->draw_count = 1u;
    p->draws = d;

    rr->vs_ptrs[0] = &rr->vs;
    rr->ps_ptrs[0] = &rr->ps;
    rr->ib_buf = (uint32_t *)calloc(NVMTL_G2_RUNTIME_MAX_IB_DWORDS, sizeof(uint32_t));
    if (!rr->ib_buf) return -1;
    nvmtl_gfx11_ib_init(&rr->gfx_ib, rr->ib_buf, (size_t)(NVMTL_G2_RUNTIME_MAX_IB_DWORDS - 2u));
    nvmtl_g2_eligibility_t elig;
    memset(&elig, 0, sizeof elig);
    const nvmtl_g2_status_t st = nvmtl_g2_emit_pass(&rr->gfx_ib, &rr->pass, &elig);
    if (st != NVMTL_G2_OK) {
        fprintf(stderr, "ref_pass_build emit failed: %s (elig=%u reject=0x%x)\n",
                nvmtl_g2_status_name(st), (unsigned)elig.eligible, elig.reject_mask);
        return -1;
    }
    rr->ib = rr->gfx_ib.buf;
    rr->ndw = rr->gfx_ib.ndw;
    return 0;
}

static void ref_pass_destroy(ref_pass_rig *rr)
{
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    free(rr->ib_buf);
    rr->ib_buf = NULL;
    nvmtl_g1_runtime_compiled_shader_free(&rr->vs);
    nvmtl_g1_runtime_compiled_shader_free(&rr->ps);
}

static void check_mut_reject(const uint32_t *ib, size_t ndw, const nvmtl_g2_pass_desc_t *pass,
                             const nvmtl_g1_runtime_compiled_shader *const *vs,
                             const nvmtl_g1_runtime_compiled_shader *const *ps,
                             const char *why)
{
    const char *err = NULL;
    const int rc = nvmtl_g2_runtime_validate_ib_invariants(ib, ndw, pass, vs, ps, 1u, &err);
    if (rc != -1 || !err || err[0] == '\0')
        fprintf(stderr, "check_mut_reject [%s]: rc=%d err=%s\n", why, rc, err ? err : "(null)");
    CHECK(rc == -1 && err != NULL && err[0] != '\0', why);
}

static void test_validate_ib_invariants(void)
{
    ref_pass_rig rr;
    if (ref_pass_build(&rr) != 0) {
        CHECK(0, "reference G2 pass emit failed");
        ref_pass_destroy(&rr);
        return;
    }
    const char *err = NULL;
    CHECK(nvmtl_g2_runtime_validate_ib_invariants(rr.ib, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, 1u, &err) == 0,
          "baseline emitted MRT+depth+stencil IB passes G2 invariant validator");

    /* Null/truncated inputs rejected. */
    CHECK(nvmtl_g2_runtime_validate_ib_invariants(NULL, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, 1u, &err) == -1 &&
          err && err[0] != '\0', "null IB rejected");
    CHECK(nvmtl_g2_runtime_validate_ib_invariants(rr.ib, 0u, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, 1u, &err) == -1,
          "zero-dword IB rejected");
    CHECK(nvmtl_g2_runtime_validate_ib_invariants(rr.ib, rr.ndw, NULL, rr.vs_ptrs, rr.ps_ptrs, 1u, &err) == -1,
          "null pass descriptor rejected");
    CHECK(nvmtl_g2_runtime_validate_ib_invariants(rr.ib, rr.ndw, &rr.pass, NULL, rr.ps_ptrs, 1u, &err) == -1,
          "null VS metadata array rejected");
    CHECK(nvmtl_g2_runtime_validate_ib_invariants(rr.ib, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, 0u, &err) == -1,
          "zero draw_count rejected");
    check_mut_reject(rr.ib, rr.ndw - 1u, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "truncated IB rejected");

    uint32_t *mut = (uint32_t *)calloc(rr.ndw, sizeof(uint32_t));
    if (!mut) {
        CHECK(0, "mutation buffer alloc");
        ref_pass_destroy(&rr);
        return;
    }

    /* Register / packet mutations on a copy of the emitted IB. */
    memcpy(mut, rr.ib, rr.ndw * sizeof(uint32_t));
    CHECK(test_ib_patch_reg(mut, rr.ndw, 2u, NVMTL_R_030980_GE_PC_ALLOC, 0u) > 0, "patch GE_PC_ALLOC found");
    check_mut_reject(mut, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "patched GE_PC_ALLOC rejected");

    memcpy(mut, rr.ib, rr.ndw * sizeof(uint32_t));
    CHECK(test_ib_patch_reg(mut, rr.ndw, 0u, NVMTL_R_0286CC_SPI_PS_INPUT_ENA, 0u) > 0, "patch SPI_PS_INPUT_ENA found");
    check_mut_reject(mut, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "patched SPI_PS_INPUT_ENA rejected");

    memcpy(mut, rr.ib, rr.ndw * sizeof(uint32_t));
    CHECK(test_ib_patch_reg(mut, rr.ndw, 0u, NVMTL_R_0286E0_SPI_BARYC_CNTL, 0u) > 0, "patch SPI_BARYC_CNTL found");
    check_mut_reject(mut, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "patched SPI_BARYC_CNTL rejected");

    memcpy(mut, rr.ib, rr.ndw * sizeof(uint32_t));
    uint32_t zinfo = 0u;
    if (test_ib_find_reg(rr.ib, rr.ndw, 0u, NVMTL_R_028040_DB_Z_INFO, &zinfo) != 0) zinfo = 0x218u;
    CHECK(test_ib_patch_reg(mut, rr.ndw, 0u, NVMTL_R_028040_DB_Z_INFO, zinfo & ~(0x1Fu << 4)) > 0,
          "patch DB_Z_INFO SW_MODE found");
    check_mut_reject(mut, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "DB_Z_INFO linear SW_MODE=0 rejected");

    memcpy(mut, rr.ib, rr.ndw * sizeof(uint32_t));
    CHECK(test_ib_patch_reg(mut, rr.ndw, 0u, NVMTL_R_028800_DB_DEPTH_CONTROL, 0u) > 0,
          "patch DB_DEPTH_CONTROL found");
    check_mut_reject(mut, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "patched DB_DEPTH_CONTROL rejected");

    memcpy(mut, rr.ib, rr.ndw * sizeof(uint32_t));
    CHECK(test_ib_patch_reg(mut, rr.ndw, 0u, NVMTL_R_02823C_CB_SHADER_MASK, 0x0Fu) > 0,
          "patch CB_SHADER_MASK found");
    check_mut_reject(mut, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "2-RT CB_SHADER_MASK=0x0F rejected");

    memcpy(mut, rr.ib, rr.ndw * sizeof(uint32_t));
    CHECK(test_ib_patch_reg(mut, rr.ndw, 1u, NVMTL_R_00B320_SPI_SHADER_PGM_LO_ES, 0u) > 0,
          "patch VS PGM_LO_ES found");
    check_mut_reject(mut, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "patched VS PGM_LO_ES rejected");

    memcpy(mut, rr.ib, rr.ndw * sizeof(uint32_t));
    CHECK(test_ib_patch_reg(mut, rr.ndw, 1u, NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0, 0u) > 0,
          "patch USER_DATA_GS_0 found");
    check_mut_reject(mut, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "patched USER_DATA_GS_0 rejected");

    memcpy(mut, rr.ib, rr.ndw * sizeof(uint32_t));
    CHECK(test_ib_patch_reg(mut, rr.ndw, 4u, NVMTL_G2_R_03090C_VGT_INDEX_TYPE,
                            NVMTL_G2_V_03090C_VGT_INDEX_32) > 0, "patch VGT_INDEX_TYPE found");
    check_mut_reject(mut, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "patched VGT_INDEX_TYPE rejected");

    size_t p = 0u;
    if (test_ib_find_packet(rr.ib, rr.ndw, NVMTL_G2_PKT3_DRAW_INDEX_2, &p) == 0) {
        memcpy(mut, rr.ib, rr.ndw * sizeof(uint32_t));
        mut[p + 4u] = 5u;
        check_mut_reject(mut, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "DRAW_INDEX_2 count mismatch rejected");
        memcpy(mut, rr.ib, rr.ndw * sizeof(uint32_t));
        mut[p + 5u] = NVMTL_G2_V_0287F0_DI_SRC_SEL_AUTO_INDEX;
        check_mut_reject(mut, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "DRAW_INDEX_2 src_sel mismatch rejected");
        memcpy(mut, rr.ib, rr.ndw * sizeof(uint32_t));
        mut[p + 1u] = 7u;
        check_mut_reject(mut, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "DRAW_INDEX_2 max_indices mismatch rejected");
    } else {
        CHECK(0, "DRAW_INDEX_2 packet found in reference IB");
    }

    size_t pws = 0u;
    if (test_ib_find_pws_release_pos(rr.ib, rr.ndw, &pws) == 0) {
        memcpy(mut, rr.ib, rr.ndw * sizeof(uint32_t));
        mut[pws + 2u] = 0x20000000u; /* non-zero PWS RELEASE_MEM w2 (merged fence) */
        check_mut_reject(mut, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "merged PWS RELEASE_MEM w2 rejected");
    } else {
        CHECK(0, "PWS RELEASE_MEM packet found in reference IB");
    }

    /* Pass descriptor mutations. */
    rr.pass.depth_target.z_sw_mode = NVMTL_G2_ADDR_SW_LINEAR;
    check_mut_reject(rr.ib, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "pass z_sw_mode=0 linear rejected");
    rr.pass.depth_target.z_sw_mode = NVMTL_G2_ADDR_SW_64KB_Z_X;

    rr.pass.depth_target.z_gpu_va = T_D32F_VA_UNALIGN;
    check_mut_reject(rr.ib, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "pass unaligned Z VA rejected");
    rr.pass.depth_target.z_gpu_va = T_D32F_VA;

    rr.pass.color_target_count = 1u;
    check_mut_reject(rr.ib, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "1-RT pass with 2-RT PS rejected");
    rr.pass.color_target_count = 2u;

    rr.pass.sample_count = 2u;
    check_mut_reject(rr.ib, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "MSAA sample_count=2 pass rejected");
    rr.pass.sample_count = 1u;

    rr.pass.draw_count = 0u;
    check_mut_reject(rr.ib, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "pass draw_count=0 rejected");
    rr.pass.draw_count = 1u;

    /* Compiled shader metadata mutations. */
    rr.ps.spi_baryc_cntl = 0u;
    check_mut_reject(rr.ib, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "PS metadata baryc != 0x20000 rejected");
    rr.ps.spi_baryc_cntl = NVMTL_G2_RUNTIME_SPI_BARYC_CNTL;

    /* Wave 18C W18C-NM2 (Item 273): CENTER 0x00000000 with POS_FLOAT_ENA is accepted; CENTER without
     * POS_FLOAT_ENA and every non-whitelist bit are rejected with exact hex/ENA/count diagnostics. */
    rr.ps.spi_baryc_cntl = 0x00000000u;
    rr.ps.spi_ps_input_ena = 0x00000F02u;
    rr.ps.spi_ps_input_addr = 0x00000F02u;
    rr.draw.ps.spi_baryc_cntl = 0x00000000u;
    rr.draw.ps.spi_ps_input_ena = 0x00000F02u;
    rr.draw.ps.spi_ps_input_addr = 0x00000F02u;
    {
        nvmtl_gfx11_ib rib;
        nvmtl_g2_eligibility_t relig;
        memset(&relig, 0, sizeof relig);
        nvmtl_gfx11_ib_init(&rib, rr.ib_buf, (size_t)(NVMTL_G2_RUNTIME_MAX_IB_DWORDS - 2u));
        CHECK(nvmtl_g2_emit_pass(&rib, &rr.pass, &relig) == NVMTL_G2_OK,
              "W18C CENTER pass re-emits for meta validation");
        rr.ib = rib.buf;
        rr.ndw = rib.ndw;
        rr.gfx_ib = rib;
        err = NULL;
        const int rc_center = nvmtl_g2_runtime_validate_ib_invariants(rr.ib, rr.ndw, &rr.pass,
                                                                       rr.vs_ptrs, rr.ps_ptrs, 1u, &err);
        if (rc_center != 0) fprintf(stderr, "W18C CENTER+POS validate failed: %s\n", err ? err : "(null)");
        CHECK(rc_center == 0, "W18C runtime validator accepts PS SPI_BARYC_CNTL=0 with POS_FLOAT_ENA");
    }
    /* Same IB, but PS metadata lacks POS_FLOAT_ENA -> meta invariant rejects. */
    rr.ps.spi_ps_input_ena = 0x00000002u;
    rr.ps.spi_ps_input_addr = 0x00000002u;
    {
        const char *cerr = NULL;
        const int rc_nopos = nvmtl_g2_runtime_validate_ib_invariants(rr.ib, rr.ndw, &rr.pass,
                                                                     rr.vs_ptrs, rr.ps_ptrs, 1u, &cerr);
        CHECK(rc_nopos == -1 && cerr &&
              strstr(cerr, "PS SPI_BARYC_CNTL=0x00000000 SPI_PS_INPUT_ENA=0x00000002") != NULL &&
              strstr(cerr, "n_tex=") != NULL,
              "W18C runtime meta validator rejects CENTER without POS_FLOAT_ENA with exact hex/counts");
    }
    /* Non-whitelist bits in shader metadata rejected (IB still carries CENTER 0). */
    rr.ps.spi_ps_input_ena = 0x00000F02u;
    rr.ps.spi_ps_input_addr = 0x00000F02u;
    {
        static const uint32_t bad_meta[] = { 0x00010000u, 0x00030000u, 0x00100000u, 0x01000000u };
        for (size_t bi = 0; bi < sizeof bad_meta / sizeof bad_meta[0]; bi++) {
            rr.ps.spi_baryc_cntl = bad_meta[bi];
            const char *cerr = NULL;
            const int rc_bad = nvmtl_g2_runtime_validate_ib_invariants(rr.ib, rr.ndw, &rr.pass,
                                                                       rr.vs_ptrs, rr.ps_ptrs, 1u, &cerr);
            CHECK(rc_bad == -1 && cerr && strstr(cerr, "PS SPI_BARYC_CNTL=0x") != NULL &&
                  strstr(cerr, "SPI_PS_INPUT_ENA=0x00000f02") != NULL,
                  "W18C runtime meta validator rejects non-whitelist SPI_BARYC_CNTL bits");
        }
    }
    /* Restore the SAMPLE baseline for the remaining mutations. */
    rr.ps.spi_baryc_cntl = NVMTL_G2_RUNTIME_SPI_BARYC_CNTL;
    rr.ps.spi_ps_input_ena = 0x00000002u;
    rr.ps.spi_ps_input_addr = 0x00000002u;
    rr.draw.ps.spi_baryc_cntl = NVMTL_G2_RUNTIME_SPI_BARYC_CNTL;
    rr.draw.ps.spi_ps_input_ena = 0x00000002u;
    rr.draw.ps.spi_ps_input_addr = 0x00000002u;
    {
        nvmtl_gfx11_ib rib;
        nvmtl_g2_eligibility_t relig;
        memset(&relig, 0, sizeof relig);
        nvmtl_gfx11_ib_init(&rib, rr.ib_buf, (size_t)(NVMTL_G2_RUNTIME_MAX_IB_DWORDS - 2u));
        CHECK(nvmtl_g2_emit_pass(&rib, &rr.pass, &relig) == NVMTL_G2_OK,
              "W18C SAMPLE baseline re-emits after CENTER tests");
        rr.ib = rib.buf;
        rr.ndw = rib.ndw;
        rr.gfx_ib = rib;
    }

    uint32_t *visa = (uint32_t *)(void *)rr.vs.isa;
    uint32_t *pisa = (uint32_t *)(void *)rr.ps.isa;
    const uint32_t vs_save = visa[0];
    const uint32_t ps_save = pisa[0];
    visa[0] = 0x12345678u;
    check_mut_reject(rr.ib, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "VS missing NGG s[0:1] prefix rejected");
    visa[0] = vs_save;
    pisa[0] = NVMTL_G1_UNCONDITIONAL_DISCARD_DW;
    check_mut_reject(rr.ib, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, "PS unconditional discard rejected");
    pisa[0] = ps_save;

    err = NULL;
    CHECK(nvmtl_g2_runtime_validate_ib_invariants(rr.ib, rr.ndw, &rr.pass, rr.vs_ptrs, rr.ps_ptrs, 1u, &err) == 0,
          "unmutated reference IB still passes validator after restores");
    free(mut);
    ref_pass_destroy(&rr);
}


/* ---- Wave 7C / P10-3b (Item 206): G2 Textures / Clear / MSAA 4x + Resolve Closure Tests ------------------------ */

#define T_SET0_VA       0xFFFF800000500000ull
#define T_RESOLVE_VA    0xFFFF800000280000ull

static void test_p10_3b_texture_binding(void)
{
    test_rig r;
    scene_opts o;
    nvmtl_g2_runtime_stats st;
    uint8_t set0[64];
    memset(set0, 0, sizeof set0);

    /* Positive: 1 linear VMID-B fragment texture + sampler -> Set-0 T#/S# emitted in PS user data. */
    rig_init(&r);
    scene_opts_defaults(&o);
    rig_begin(&r, &o);
    r.mc.force_ps_textures = 1;
    nvmtl_g2_runtime_pipeline pd;
    memset(&pd, 0, sizeof pd);
    pd.color_attachment_count = 1u;
    pd.sample_count = 1u;
    pd.color_pixel_format[0] = o.color_fmt0;
    pd.color_write_mask[0] = 0xFu;
    nvmtl_g2_runtime_capture_set_pipeline(r.cap, &pd, "vs_air", "ps_air_tex");
    nvmtl_g1_surface_desc tex;
    memset(&tex, 0, sizeof tex);
    tex.surface_id = 9u;
    tex.plane = 0u;
    tex.vmid_b_va = 0xFFFF800000400000ull;
    tex.vmid_a_va = 0x000100400000ull;
    tex.width = 64u;
    tex.height = 64u;
    tex.row_pitch_bytes = 256u;
    tex.alloc_bytes = 16384ull;
    tex.mip_count = 1u;
    tex.mip_level = 0u;
    tex.slice = 0u;
    tex.array_length = 1u;
    tex.sample_count = 1u;
    tex.format = NVMTL_G1_FMT_BGRA8_UNORM;
    tex.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
    tex.tex_type = NVMTL_G1_TEX_2D;
    tex.last_owner = NVMTL_G1_OWNER_NATIVE;
    nvmtl_g2_runtime_capture_set_frag_texture(r.cap, 0u, &tex);
    nvmtl_g1_sampler_desc samp;
    memset(&samp, 0, sizeof samp);
    samp.min_filter = NVMTL_G1_FILTER_LINEAR;
    samp.mag_filter = NVMTL_G1_FILTER_LINEAR;
    samp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    samp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    samp.max_anisotropy = 1u;
    nvmtl_g2_runtime_capture_set_frag_sampler(r.cap, 0u, &samp);
    rig_add_draws(&r, &o);
    rig_end(&r);
    r.io.set0_va = T_SET0_VA;
    r.io.set0_cpu_buf = set0;
    r.io.set0_cap = sizeof set0;
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "textured G2 failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc == 0 && r.m.submit_calls == 1 && r.res.textured == 1u && r.res.set0_bytes_written == 64u,
          "G2 textured pass encodes/submits with 64B Set-0 table");
    uint32_t t0 = 0u, t1 = 0u;
    memcpy(&t0, set0 + 0, 4);
    memcpy(&t1, set0 + 4, 4);
    CHECK(t0 == (uint32_t)((tex.vmid_b_va >> 8) & 0xFFFFFFFFull) &&
          (set0[32] | set0[33] | set0[34] | set0[35]) != 0u,
          "Set-0 slot holds encoded GFX11 T# at +0 and S# at +32");
    uint32_t ud = 0u;
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                           NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 8u, &ud) == 0 &&
          ud == (uint32_t)(T_SET0_VA & 0xFFFFFFFFull),
          "PS USER_DATA_PS[2] carries Set-0 table BDA lo");
    nvmtl_g2_runtime_stats_get(&st);
    CHECK(st.g2_textured_draws == 1ull && st.g2_submits == 1ull, "textured draw telemetry counted");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Negative: textured PS without a bound texture fails closed (UNSUPPORTED_TEXTURE). */
    rig_init(&r);
    scene_opts_defaults(&o);
    rig_begin(&r, &o);
    r.mc.force_ps_textures = 1;
    nvmtl_g2_runtime_capture_set_pipeline(r.cap, &pd, "vs_air", "ps_air_tex");
    rig_add_draws(&r, &o);
    rig_end(&r);
    r.io.set0_va = T_SET0_VA;
    r.io.set0_cpu_buf = set0;
    r.io.set0_cap = sizeof set0;
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == -1 && r.m.submit_calls == 0,
          "textured PS with no bound texture fails closed");
    expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_TEXTURE, "missing fragment texture => UNSUPPORTED_TEXTURE");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Negative: missing VMID-B VA on bound texture fails closed. */
    rig_init(&r);
    scene_opts_defaults(&o);
    rig_begin(&r, &o);
    r.mc.force_ps_textures = 1;
    nvmtl_g2_runtime_capture_set_pipeline(r.cap, &pd, "vs_air", "ps_air_tex");
    nvmtl_g1_surface_desc bad = tex;
    bad.vmid_b_va = 0ull;
    nvmtl_g2_runtime_capture_set_frag_texture(r.cap, 0u, &bad);
    rig_add_draws(&r, &o);
    rig_end(&r);
    r.io.set0_va = T_SET0_VA;
    r.io.set0_cpu_buf = set0;
    r.io.set0_cap = sizeof set0;
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == -1 && r.m.submit_calls == 0,
          "fragment texture missing VMID-B VA fails closed");
    expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_TEXTURE, "texture missing VMID-B VA => UNSUPPORTED_TEXTURE");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Negative: tiled (non-linear) fragment texture fails closed. */
    rig_init(&r);
    scene_opts_defaults(&o);
    rig_begin(&r, &o);
    r.mc.force_ps_textures = 1;
    nvmtl_g2_runtime_capture_set_pipeline(r.cap, &pd, "vs_air", "ps_air_tex");
    nvmtl_g1_surface_desc tiled = tex;
    tiled.tiling = NVMTL_G1_TILING_OPTIMAL_TILED;
    nvmtl_g2_runtime_capture_set_frag_texture(r.cap, 0u, &tiled);
    rig_add_draws(&r, &o);
    rig_end(&r);
    r.io.set0_va = T_SET0_VA;
    r.io.set0_cpu_buf = set0;
    r.io.set0_cap = sizeof set0;
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == -1 && r.m.submit_calls == 0,
          "tiled fragment texture fails closed");
    expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_TEXTURE, "tiled fragment texture => UNSUPPORTED_TEXTURE");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);
}

/* ---- Wave 15 W15-NM2: multi-texture/multi-sampler, full blend, blend color, mixed bytes ---- */
static void test_wave15_nm2_realapp_states(void)
{
    test_rig r;
    scene_opts o;
    nvmtl_g2_runtime_pipeline pd;
    uint32_t v = 0u;

    /* 1. 2 textures + 2 distinct samplers -> 128B Set-0 table with T# at +0/+32 and S# at +64/+96. */
    {
        uint8_t set0[256];
        memset(set0, 0, sizeof set0);
        rig_init(&r);
        scene_opts_defaults(&o);
        rig_begin(&r, &o);
        r.mc.force_n_tex = 2;
        r.mc.force_n_samp = 2;
        memset(&pd, 0, sizeof pd);
        pd.color_attachment_count = 1u;
        pd.sample_count = 1u;
        pd.color_pixel_format[0] = o.color_fmt0;
        pd.color_write_mask[0] = 0xFu;
        nvmtl_g2_runtime_capture_set_pipeline(r.cap, &pd, "vs_air", "ps_air_multitex");
        nvmtl_g1_surface_desc tex;
        memset(&tex, 0, sizeof tex);
        tex.surface_id = 9u; tex.plane = 0u;
        tex.vmid_b_va = 0xFFFF800000400000ull; tex.vmid_a_va = 0x000100400000ull;
        tex.width = 64u; tex.height = 64u; tex.row_pitch_bytes = 256u; tex.alloc_bytes = 16384ull;
        tex.mip_count = 1u; tex.mip_level = 0u; tex.slice = 0u; tex.array_length = 1u; tex.sample_count = 1u;
        tex.format = NVMTL_G1_FMT_BGRA8_UNORM; tex.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
        tex.tex_type = NVMTL_G1_TEX_2D; tex.last_owner = NVMTL_G1_OWNER_NATIVE;
        nvmtl_g1_surface_desc tex1 = tex;
        tex1.surface_id = 10u;
        tex1.vmid_b_va = 0xFFFF800000440000ull; tex1.vmid_a_va = 0x000100440000ull;
        tex1.format = NVMTL_G1_FMT_RGBA8_UNORM;
        nvmtl_g2_runtime_capture_set_frag_texture(r.cap, 0u, &tex);
        nvmtl_g2_runtime_capture_set_frag_texture(r.cap, 1u, &tex1);
        nvmtl_g1_sampler_desc s0, s1;
        memset(&s0, 0, sizeof s0);
        s0.min_filter = NVMTL_G1_FILTER_NEAREST; s0.mag_filter = NVMTL_G1_FILTER_NEAREST;
        s0.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE; s0.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
        s0.max_anisotropy = 1u;
        memset(&s1, 0, sizeof s1);
        s1.min_filter = NVMTL_G1_FILTER_LINEAR; s1.mag_filter = NVMTL_G1_FILTER_LINEAR;
        s1.address_u = NVMTL_G1_WRAP_REPEAT; s1.address_v = NVMTL_G1_WRAP_MIRROR_REPEAT;
        s1.max_anisotropy = 1u;
        nvmtl_g2_runtime_capture_set_frag_sampler(r.cap, 0u, &s0);
        nvmtl_g2_runtime_capture_set_frag_sampler(r.cap, 1u, &s1);
        rig_add_draws(&r, &o);
        rig_end(&r);
        r.io.set0_va = T_SET0_VA;
        r.io.set0_cpu_buf = set0;
        r.io.set0_cap = sizeof set0;
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (rc != 0) fprintf(stderr, "W15 multitex failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(rc == 0 && r.res.textured == 1u && r.res.set0_bytes_written == 128u,
              "W15 2T#+2S# encodes a 128B Set-0 table");
        uint32_t t0 = 0u, t1 = 0u;
        memcpy(&t0, set0 + 0, 4);
        memcpy(&t1, set0 + 32, 4);
        CHECK(t0 == (uint32_t)((tex.vmid_b_va >> 8) & 0xFFFFFFFFull) &&
              t1 == (uint32_t)((tex1.vmid_b_va >> 8) & 0xFFFFFFFFull) && t0 != t1,
              "W15 T#0 at +0 and T#1 at +32");
        CHECK(memcmp(set0 + 64, set0 + 96, 16) != 0, "W15 distinct S#0/S#1 at +64/+96");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 2. Full blend equation: Subtract RGB + ReverseSubtract alpha + BlendColor factor + write mask RGB. */
    {
        rig_init(&r);
        scene_opts_defaults(&o);
        test_pipe_default_1rt(&pd, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM);
        pd.color_blending_enabled[0] = 1u;
        pd.color_rgb_op[0] = NVMTL_G2_MTL_BLEND_OP_SUBTRACT;
        pd.color_alpha_op[0] = NVMTL_G2_MTL_BLEND_OP_REVERSE_SUBTRACT;
        pd.color_src_rgb[0] = NVMTL_G2_MTL_BLEND_BLEND_COLOR;
        pd.color_dst_rgb[0] = NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA;
        pd.color_src_alpha[0] = NVMTL_G2_MTL_BLEND_ONE;
        pd.color_dst_alpha[0] = NVMTL_G2_MTL_BLEND_ONE_MINUS_DESTINATION_ALPHA;
        pd.color_write_mask[0] = NVMTL_G1_MTL_WRITE_MASK_RGB;
        o.set_pipe = 1;
        o.pipe = pd;
        o.set_blend_color = 1;
        o.blend_color[0] = 0.25f; o.blend_color[1] = 0.5f; o.blend_color[2] = 0.75f; o.blend_color[3] = 0.5f;
        const int rc = run_scene(&r, &o);
        if (rc != 0) fprintf(stderr, "W15 blend failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(rc == 0, "W15 full blend equation encodes");
        uint32_t cb = 0u;
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_CB_BLEND_CONTROL(0u), &cb) == 0 &&
              (cb & NVMTL_S_028780_ENABLE(1u)) != 0u &&
              (cb & NVMTL_S_028780_COLOR_SRCBLEND(0x1Fu)) ==
                  NVMTL_S_028780_COLOR_SRCBLEND(NVMTL_G2_V_028780_BLEND_CONSTANT_COLOR_GFX11) &&
              (cb & NVMTL_S_028780_COLOR_COMB_FCN(7u)) ==
                  NVMTL_S_028780_COLOR_COMB_FCN(NVMTL_G2_V_028780_COMB_SRC_MINUS_DST) &&
              (cb & NVMTL_S_028780_ALPHA_COMB_FCN(7u)) ==
                  NVMTL_S_028780_ALPHA_COMB_FCN(NVMTL_G2_V_028780_COMB_DST_MINUS_SRC) &&
              (cb & NVMTL_S_028780_SEPARATE_ALPHA_BLEND(1u)) != 0u &&
              (cb & NVMTL_S_028780_ALPHA_DESTBLEND(0x1Fu)) ==
                  NVMTL_S_028780_ALPHA_DESTBLEND(NVMTL_G2_V_028780_BLEND_ONE_MINUS_DST_ALPHA),
              "W15 CB_BLEND0_CONTROL subtract/revsub + constant-color GFX11 factors");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028238_CB_TARGET_MASK, &v) == 0 &&
              v == 0x7u, "W15 write mask RGB -> CB_TARGET_MASK nibble 0x7");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_028414_CB_BLEND_RED, &v) == 0 &&
              v == g2_test_f32_bits(0.25f), "W15 CB_BLEND_RED = blend color red");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 3. Mixed setVertexBytes/setFragmentBytes across two draws: independent per-draw BDAs. */
    {
        rig_init(&r);
        scene_opts_defaults(&o);
        rig_begin(&r, &o);
        r.mc.force_vs_nbuffers = 2;
        r.mc.force_ps_nbuffers = 2;
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 1u, T_VBO_VA + 0x800ull, T_VBO_VA_A + 0x800ull,
                                                   (void *)(uintptr_t)0x66666666u, 1024ull, 0ull, 16u);
        nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, 1u, T_FBO_VA + 0x100ull, T_FBO_VA_A + 0x100ull,
                                                     (void *)(uintptr_t)0x77777777u, 128ull, 0ull);
        o.draw_count = 1;
        rig_add_draws(&r, &o);
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 0u, T_VBO_VA + 0x100ull, T_VBO_VA_A + 0x100ull,
                                                   T_NATIVE_VB, 4096ull, 0x100ull, 16u);
        nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, 0u, T_FBO_VA + 0x40ull, T_FBO_VA_A + 0x40ull,
                                                     T_NATIVE_FB, 256ull, 0x40ull);
        rig_add_draws(&r, &o);
        rig_end(&r);
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (rc != 0) fprintf(stderr, "W15 mixed bytes failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(rc == 0 && r.res.draws_emitted == 2u, "W15 mixed vertex/fragment bytes two-draw encode");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                               NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0, &v) == 0 &&
              v == (uint32_t)((T_VBO_VA + 0x100ull) & 0xFFFFFFFFull),
              "W15 draw2 USER_DATA_GS_0 = rebinding BDA lo");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                               NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 8u, &v) == 0 &&
              v == (uint32_t)((T_VBO_VA + 0x800ull) & 0xFFFFFFFFull),
              "W15 draw2 USER_DATA_GS_2 = vertex bytes slot1 BDA lo");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                               NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0, &v) == 0 &&
              v == (uint32_t)((T_FBO_VA + 0x40ull) & 0xFFFFFFFFull),
              "W15 draw2 USER_DATA_PS_0 = rebinding fragment-bytes BDA lo");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
}

static void test_p10_3b_msaa4x_resolve(void)
{
    nvmtl_g2_runtime_stats st;

    /* Wave 14C fix #1 (Item 254): GFX11 MSAA requires a tiled addrlib surface (FMASK-free
     * SW_64KB_R_X/S_X/D_X + SQ_RSRC_IMG_2D_MSAA). G2 is strictly 1x SW_LINEAR, so every 4x MSAA
     * pass fails closed to RADV with 0 IB dwords and 0 native submissions. */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.color_sample_count = 4u;
        o.pipe_sample_count = 4u;
        rig_begin(&r, &o);
        nvmtl_g2_runtime_color_attachment ca;
        fill_color_att(&ca, T_RT0_VA, T_RT0_VA_A, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM, 64u, 64u, 256u);
        ca.sample_count = 4u;
        ca.store_action = NVMTL_G2_MTL_STORE_DONT_CARE;
        ca.has_resolve = 0;
        nvmtl_g2_runtime_capture_set_color_attachment(r.cap, 0u, &ca);
        rig_add_draws(&r, &o);
        rig_end(&r);
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == -1 && r.m.submit_calls == 0 &&
              r.res.resolve_emitted == 0u,
              "W14C 4x MSAA pass without resolve fails closed (0 native submissions)");
        expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_MSAA, "4x MSAA => UNSUPPORTED_MSAA (RADV fallback)");
        nvmtl_g2_runtime_stats_get(&st);
        CHECK(st.g2_msaa_draws == 0ull && st.g2_resolve_passes == 0ull,
              "W14C no native MSAA/resolve telemetry counted on fail-closed 4x pass");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* Exact msaa4x_resolve scene shape: 4x MSAA RT0 + resolve store action. Fails closed with the
     * Wave 12/13-live-proven UNSUPPORTED_RESOLVE mask (0x800) before any IB / Set-0 / ISA work. */
    {
        test_rig rr;
        scene_opts ro;
        uint8_t set0[256];
        memset(set0, 0, sizeof set0);
        rig_init(&rr);
        scene_opts_defaults(&ro);
        ro.color_sample_count = 4u;
        ro.pipe_sample_count = 4u;
        rig_begin(&rr, &ro);
        nvmtl_g2_runtime_color_attachment rca;
        fill_color_att(&rca, T_RT0_VA, T_RT0_VA_A, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM, 64u, 64u, 256u);
        rca.sample_count = 4u;
        rca.store_action = NVMTL_G2_MTL_STORE_MULTISAMPLE_RESOLVE;
        rca.has_resolve = 1;
        rca.native_buf_size = 64ull * 256ull * 4ull;
        rca.resolve_gpu_va = T_RESOLVE_VA;
        rca.resolve_native_buf = (void *)(uintptr_t)0x44444445u;
        rca.resolve_native_buf_va = T_RESOLVE_VA;
        rca.resolve_native_buf_size = 64ull * 256ull;
        rca.resolve_width = 64u;
        rca.resolve_height = 64u;
        rca.resolve_pitch_bytes = 256u;
        rca.resolve_format = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
        nvmtl_g2_runtime_capture_set_color_attachment(rr.cap, 0u, &rca);
        rig_add_draws(&rr, &ro);
        rig_end(&rr);
        rr.io.set0_va = T_SET0_VA;
        rr.io.set0_cpu_buf = set0;
        rr.io.set0_cap = sizeof set0;
        rig_install_hook(&rr);
        nvmtl_g2_runtime_stats_reset();
        CHECK(nvmtl_g2_runtime_encode_and_submit(rr.cap, &rr.io, &rr.res) == -1 &&
              rr.m.submit_calls == 0 && rr.res.resolve_emitted == 0u && rr.res.set0_bytes_written == 0u,
              "W14C 4x MSAA resolve fails closed before IB/Set-0/ISA (0x800 RADV fallback)");
        expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_RESOLVE,
                          "4x MSAA resolve => UNSUPPORTED_RESOLVE (mask 0x800, RADV fallback)");
        CHECK(nvmtl_g2_runtime_last_error() != NULL &&
              strstr(nvmtl_g2_runtime_last_error(), "tiled") != NULL &&
              strstr(nvmtl_g2_runtime_last_error(), "RADV") != NULL,
              "W14C 4x MSAA resolve fail-closed diagnostic names GFX11 tiled MSAA + RADV fallback");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&rr);
    }

    /* Negative: 8x MSAA rejected fail-closed. */
    {
        test_rig r8;
        rig_init(&r8);
        scene_opts o8;
        scene_opts_defaults(&o8);
        o8.pipe_sample_count = 8u;
        o8.color_sample_count = 8u;
        rig_build_scene(&r8, &o8);
        rig_install_hook(&r8);
        nvmtl_g2_runtime_stats_reset();
        CHECK(nvmtl_g2_runtime_encode_and_submit(r8.cap, &r8.io, &r8.res) == -1 && r8.m.submit_calls == 0,
              "8x MSAA rejected fail-closed");
        expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_MSAA, "8x MSAA => UNSUPPORTED_MSAA");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r8);
    }

    /* Negative: a 1x source with a resolve store action is still rejected UNSUPPORTED_MSAA. */
    {
        scene_opts o1;
        scene_opts_defaults(&o1);
        o1.note_color_store2 = 1;
        expect_scene_fail(&o1, NVMTL_G2_FB_UNSUPPORTED_MSAA,
                          "color resolve store action without 4x source rejected");
    }

    /* Wave 14C shadow-diff fix: shadow span / override size contract. A 1x 64x64 RGBA8 target
     * requires exactly pitch * height = 16384 bytes; an undersized shadow BO is refused, and a
     * 4x MSAA / resolve target is never shadowable (prevents unmapped sample-plane T# reads). */
    {
        nvmtl_g2_runtime_capture *cap = nvmtl_g2_runtime_capture_create();
        CHECK(cap != NULL, "W14C shadow span capture created");
        nvmtl_g2_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
        nvmtl_g2_runtime_color_attachment ca;
        fill_color_att(&ca, T_RT0_VA, T_RT0_VA_A, NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM, 64u, 64u, 256u);
        nvmtl_g2_runtime_capture_set_color_attachment(cap, 0u, &ca);
        uint64_t span = 0ull;
        CHECK(nvmtl_g2_runtime_capture_color0_shadow_span(cap, &span) == 0 && span == 16384ull,
              "W14C 1x color0 shadow span = pitch * height = 16384");
        /* Item 277: only a successful color0 redirect marks the capture as an isolated shadow-diff
         * submission for the G2 commit coherency-ownership bypass. */
        CHECK(nvmtl_g2_runtime_capture_shadow_diff_active(NULL) == 0,
              "Item 277 NULL capture is not shadow-diff active");
        CHECK(nvmtl_g2_runtime_capture_shadow_diff_active(cap) == 0,
              "Item 277 fresh capture is not shadow-diff active");
        CHECK(nvmtl_g2_runtime_capture_override_color0_va(cap, 0x0000001040000000ull, 16384ull) == 0,
              "W14C 1x shadow override accepts a full-span shadow BO");
        CHECK(nvmtl_g2_runtime_capture_shadow_diff_active(cap) == 1,
              "Item 277 successful shadow color0 override marks the capture shadow-diff active");
        CHECK(nvmtl_g2_runtime_capture_override_color0_va(cap, 0x0000001040000000ull, 16383ull) != 0,
              "W14C shadow override refuses an undersized shadow BO");
        CHECK(nvmtl_g2_runtime_capture_shadow_diff_active(cap) == 1,
              "Item 277 rejected re-override leaves an already-redirected capture marked");
        nvmtl_g2_runtime_color_attachment ca4 = ca;
        ca4.sample_count = 4u;
        ca4.has_resolve = 1;
        ca4.store_action = NVMTL_G2_MTL_STORE_MULTISAMPLE_RESOLVE;
        nvmtl_g2_runtime_capture_set_color_attachment(cap, 0u, &ca4);
        span = 1ull;
        CHECK(nvmtl_g2_runtime_capture_color0_shadow_span(cap, &span) != 0 && span == 1ull,
              "W14C 4x MSAA/resolve color0 has no shadow span (shadow-diff skipped)");
        CHECK(nvmtl_g2_runtime_capture_override_color0_va(cap, 0x0000001040000000ull, 65536ull) != 0,
              "W14C shadow override refuses 4x MSAA/resolve color0 even with 64 KiB");
        nvmtl_g2_runtime_capture_destroy(cap);

        /* Item 277: a refused override on a fresh capture must NOT mark it shadow-diff active. */
        nvmtl_g2_runtime_capture *cap2 = nvmtl_g2_runtime_capture_create();
        CHECK(cap2 != NULL, "Item 277 shadow capture created");
        nvmtl_g2_runtime_capture_set_pass_info(cap2, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
        nvmtl_g2_runtime_capture_set_color_attachment(cap2, 0u, &ca);
        CHECK(nvmtl_g2_runtime_capture_override_color0_va(cap2, 0x0000001040000000ull, 16383ull) != 0,
              "Item 277 undersized shadow override on fresh capture refused");
        CHECK(nvmtl_g2_runtime_capture_shadow_diff_active(cap2) == 0,
              "Item 277 refused shadow override leaves the capture non-shadow-diff");
        nvmtl_g2_runtime_capture_destroy(cap2);
    }
}

static void test_p10_3b_clear_actions(void)
{
    test_rig r;
    scene_opts o;
    nvmtl_g2_runtime_stats st;
    uint32_t v = 0u;

    /* Positive: 1x RGBA8 color LOAD_CLEAR emits verified G0 solid clear prefix before G2 draws. */
    rig_init(&r);
    scene_opts_defaults(&o);
    o.load_clear = 1;
    o.color_fmt0 = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    rig_build_scene(&r, &o);
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "color clear failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc == 0 && r.m.submit_calls == 1 && r.res.clear_emitted == 1u,
          "G2 color LOAD_CLEAR pass encodes/submits");
    /* The clear prefix draws a solid fullscreen triangle (3-vertex DRAW_INDEX_AUTO) in addition to
     * the pass's own draw; total DRAW_INDEX_AUTO packets == 2 (clear + G2 draw). */
    {
        size_t pos = 0u, auto_n = 0u;
        while (pos < r.m.last_ib_dwords) {
            const uint32_t hdr = r.m.last_ib[pos];
            const uint32_t op = (hdr >> 8) & 0xFFu;
            const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
            const uint32_t pay = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
            if ((size_t)pay > r.m.last_ib_dwords - pos - 1u) break;
            if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) auto_n++;
            pos += 1u + (size_t)pay;
        }
        CHECK(auto_n >= 2u, "color clear prefix emits an extra solid fullscreen draw before G2 draws");
    }
    nvmtl_g2_runtime_stats_get(&st);
    CHECK(st.g2_clear_passes == 1ull && st.g2_submits == 1ull, "clear telemetry counted");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Positive: depth LOAD_CLEAR fills the host plane and keeps DB_RENDER_CONTROL in normal-render mode.
     *
     * Wave 13 W13-NM1: the GFX11 DEPTH_CLEAR_ENABLE / STENCIL_CLEAR_ENABLE bits are a hardware clear-pass
     * mode that overrides the normal depth/stencil test and write path of every draw (the live Gate 5b
     * failure). They MUST stay 0; the plane itself is filled through the host bridge. */
    rig_init(&r);
    scene_opts_defaults(&o);
    o.depth_mode = 1;
    o.depth_load_clear = 1;
    o.depth_override = 7; /* clear_depth = 0.5 */
    rig_build_scene(&r, &o);
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    const int rc2 = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (rc2 != 0) fprintf(stderr, "depth clear failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc2 == 0 && r.m.submit_calls == 1 && r.res.clear_emitted == 1u,
          "G2 depth LOAD_CLEAR pass encodes/submits");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u,
                           NVMTL_R_028000_DB_RENDER_CONTROL, &v) == 0 &&
          v == NVMTL_G2_DB_RENDER_CONTROL_HTILE_OFF &&
          (v & (NVMTL_G2_S_028000_DEPTH_CLEAR_ENABLE(1u) |
                NVMTL_G2_S_028000_STENCIL_CLEAR_ENABLE(1u))) == 0u,
          "depth LOAD_CLEAR keeps DB_RENDER_CONTROL in normal-render mode (0x60, clear bits 0)");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u,
                           NVMTL_G2_R_02802C_DB_DEPTH_CLEAR, &v) == 0 &&
          v == test_f32(0.5f), "DB_DEPTH_CLEAR lowers clear depth value");
    /* W12-NM2 + W13-NM1: the plane itself must be filled. G2 runs the DB with HTILE off; without the fill
     * the plane keeps its zero-fill (depth 0.0) and every Less fragment is rejected. */
    CHECK(r.m.fill_calls == 1 && r.m.last_fill_buf == T_NATIVE_DEPTH &&
          r.m.last_fill_elem == 4u && r.m.last_fill_pattern == test_f32(0.5f) &&
          r.m.last_fill_bytes == 64ull * 64ull * 4ull && r.m.last_fill_offset == 0ull,
          "depth LOAD_CLEAR fills the Z plane with the clear value");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Stencil LOAD_CLEAR fills the S8 plane with the clear byte (elem 1), clear bits stay 0. */
    {
        test_rig rs;
        scene_opts so;
        rig_init(&rs);
        scene_opts_defaults(&so);
        so.depth_mode = 2;
        so.depth_stencil_load_clear = 1;
        rig_build_scene(&rs, &so);
        rig_install_hook(&rs);
        const int rcs = nvmtl_g2_runtime_encode_and_submit(rs.cap, &rs.io, &rs.res);
        if (rcs != 0) fprintf(stderr, "stencil clear failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(rcs == 0 && rs.m.submit_calls == 1, "G2 stencil LOAD_CLEAR pass encodes/submits");
        CHECK(test_ib_find_reg(rs.m.last_ib, rs.m.last_ib_dwords, 0u,
                               NVMTL_R_028000_DB_RENDER_CONTROL, &v) == 0 &&
              v == NVMTL_G2_DB_RENDER_CONTROL_HTILE_OFF,
              "stencil LOAD_CLEAR keeps DB_RENDER_CONTROL in normal-render mode (0x60)");
        /* The rig's D32F_S8 fill sets clear_stencil = 0, so pattern 0 with elem 1 and the S8 span. */
        CHECK(rs.m.fill_calls == 1 && rs.m.last_fill_buf == (void *)(uintptr_t)0x55555556u &&
              rs.m.last_fill_elem == 1u && rs.m.last_fill_pattern == 0u &&
              rs.m.last_fill_bytes == 64ull * 64ull,
              "stencil LOAD_CLEAR fills the S8 plane with the clear byte");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&rs);
    }

    /* A Clear load action with no host plane-fill bridge must fail closed, not emit a draw against an
     * uninitialised plane. */
    {
        test_rig rn;
        scene_opts no;
        rig_init(&rn);
        scene_opts_defaults(&no);
        no.depth_mode = 1;
        no.depth_load_clear = 1;
        rig_build_scene(&rn, &no);
        rig_install_hook(&rn);
        rn.io.fill_native = NULL;
        const int rcn = nvmtl_g2_runtime_encode_and_submit(rn.cap, &rn.io, &rn.res);
        CHECK(rcn != 0 && rn.m.submit_calls == 0,
              "depth LOAD_CLEAR without a fill bridge fails closed");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&rn);
    }

    /* Wave 13 W13-NM1: a Clear load action with no host-mapped Z plane must fail closed instead of
     * silently skipping the fill and drawing against the allocator's zero-fill. */
    {
        test_rig rz;
        scene_opts zo;
        rig_init(&rz);
        scene_opts_defaults(&zo);
        zo.depth_mode = 1;
        zo.depth_load_clear = 1;
        zo.depth_no_native = 1;
        rig_build_scene(&rz, &zo);
        rig_install_hook(&rz);
        nvmtl_g2_runtime_stats_reset();
        const int rcz = nvmtl_g2_runtime_encode_and_submit(rz.cap, &rz.io, &rz.res);
        CHECK(rcz != 0 && rz.m.submit_calls == 0 && rz.m.fill_calls == 0,
              "depth LOAD_CLEAR without a host-mapped Z plane fails closed");
        expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_CLEAR,
                          "depth LOAD_CLEAR without native plane => UNSUPPORTED_CLEAR");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&rz);
    }

    /* Same fail-closed rule for a stencil Clear without a host-mapped S8 plane. */
    {
        test_rig rs2;
        scene_opts so2;
        rig_init(&rs2);
        scene_opts_defaults(&so2);
        so2.depth_mode = 2;
        so2.depth_stencil_load_clear = 1;
        so2.depth_no_native = 1;
        rig_build_scene(&rs2, &so2);
        rig_install_hook(&rs2);
        nvmtl_g2_runtime_stats_reset();
        const int rcs2 = nvmtl_g2_runtime_encode_and_submit(rs2.cap, &rs2.io, &rs2.res);
        CHECK(rcs2 != 0 && rs2.m.submit_calls == 0 && rs2.m.fill_calls == 0,
              "stencil LOAD_CLEAR without a host-mapped S8 plane fails closed");
        expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_CLEAR,
                          "stencil LOAD_CLEAR without native plane => UNSUPPORTED_CLEAR");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&rs2);
    }
}

/* ---- Wave 9A W9-NATIVE: AIR -> NIR Graphics ABI v2 Bridge Tests ------------------------------------------------- */

typedef struct {
    const char *name;
    char       *saved;
} g2_test_env;

static char *g2_test_strdup(const char *s)
{
    if (!s) return NULL;
    const size_t n = strlen(s) + 1u;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static void g2_test_env_save(g2_test_env *e, const char *name)
{
    e->name = name;
    e->saved = g2_test_strdup(getenv(name));
}

static void g2_test_env_restore(g2_test_env *e)
{
    if (e->saved) setenv(e->name, e->saved, 1);
    else unsetenv(e->name);
    free(e->saved);
    e->saved = NULL;
}

static char *g2_test_read_text(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    const long n = ftell(f);
    if (n <= 0) { fclose(f); return NULL; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    char *buf = (char *)malloc((size_t)n + 1u);
    if (!buf) { fclose(f); return NULL; }
    const size_t got = fread(buf, 1u, (size_t)n, f);
    fclose(f);
    buf[got] = '\0';
    return buf;
}

static int g2_test_forbidden_hook(const char *air, uint32_t stage, int allow_textures,
                                  nvmtl_g1_runtime_compiled_shader *out, void *ctx)
{
    (void)air; (void)stage; (void)allow_textures;
    if (out) memset(out, 0, sizeof *out);
    if (ctx) (*(int *)ctx)++;
    return -1;
}

static int g2_test_clone_shader(nvmtl_g1_runtime_compiled_shader *dst,
                                const nvmtl_g1_runtime_compiled_shader *src)
{
    *dst = *src;
    dst->isa = NULL;
    if (src->isa && src->isa_bytes > 0u) {
        dst->isa = (uint8_t *)malloc(src->isa_bytes);
        if (!dst->isa) return -1;
        memcpy(dst->isa, src->isa, src->isa_bytes);
    }
    return 0;
}

static void expect_shader_invariant_reject(uint32_t stage,
                                           const nvmtl_g1_runtime_compiled_shader *src,
                                           int which, const char *why)
{
    nvmtl_g1_runtime_compiled_shader c;
    memset(&c, 0, sizeof c);
    if (g2_test_clone_shader(&c, src) != 0) { CHECK(0, "shader clone failed"); return; }
    if (stage == NULLARC_AIR_NIR_STAGE_VERTEX) {
        switch (which) {
        case 0: ((uint32_t *)(void *)c.isa)[0] = 0x12345678u; break;
        case 1: ((uint32_t *)(void *)c.isa)[c.isa_bytes / 4u - 1u] = 0u; break;
        case 2: c.wave_size = 64u; break;
        case 3: c.attr_ring_sgpr_offset = 0u; break;
        case 4: c.vs_has_attr_ring = 0u; break;
        case 5: c.rsrc2 &= ~NVMTL_G1_RSRC2_SCRATCH_EN; break;
        default: break;
        }
    } else {
        switch (which) {
        case 0: c.spi_ps_input_ena = 0x00001000u; break;
        case 1: c.spi_ps_input_addr = 0u; break;
        case 2: c.spi_baryc_cntl = 0u; break;
        case 3: c.spi_ps_in_control &= ~0x8000u; break;
        case 4: c.db_shader_control = 0u; break;
        case 5: c.has_discard = 1u; break;
        case 6: ((uint32_t *)(void *)c.isa)[0] = NVMTL_G1_UNCONDITIONAL_DISCARD_DW; break;
        case 7: c.desc_table_sgpr_offset = 0u; break;
        case 8: c.n_buffers = 0u; break;
        case 9: c.desc_table_sgpr_offset = 2u; break;
        case 10: c.has_textures = 0u; c.n_textures = 0u; c.n_samplers = 0u; break;
        default: break;
        }
    }
    const char *err = NULL;
    const int rc = nvmtl_g2_runtime_validate_shader_invariants(stage, &c, &err);
    if (rc == 0) fprintf(stderr, "expect_shader_invariant_reject [%s]: unexpectedly valid\n", why);
    CHECK(rc != 0 && err && err[0] != '\0', why);
    nvmtl_g1_runtime_compiled_shader_free(&c);
}

static void test_air_nir_bridge_gate_and_fail_closed(void)
{
    g2_test_env env_g2, env_gfx, env_dylib, env_cache;
    g2_test_env_save(&env_g2, NVMTL_G2_ENV_AIR_NIR);
    g2_test_env_save(&env_gfx, "NVMTL_AIR_GRAPHICS_COMPILER");
    g2_test_env_save(&env_dylib, "NVMTL_AIR_NIR_DYLIB");
    g2_test_env_save(&env_cache, "NVMTL_AIR_NIR_CACHE");

    CHECK(nvmtl_g2_runtime_air_nir_selected(NULL) == 0 &&
          nvmtl_g2_runtime_air_nir_selected("") == 0 &&
          nvmtl_g2_runtime_air_nir_selected("0") == 0 &&
          nvmtl_g2_runtime_air_nir_selected("yes") == 0 &&
          nvmtl_g2_runtime_air_nir_selected(" 1") == 0 &&
          nvmtl_g2_runtime_air_nir_selected("10") == 0 &&
          nvmtl_g2_runtime_air_nir_selected("1") == 1,
          "G2 AIR_NIR pure selector accepts exact '1' only");
    unsetenv(NVMTL_G2_ENV_AIR_NIR);
    CHECK(nvmtl_g2_runtime_air_nir_enabled() == 0, "G2 AIR_NIR default OFF");
    setenv(NVMTL_G2_ENV_AIR_NIR, "1", 1);
    CHECK(nvmtl_g2_runtime_air_nir_enabled() == 1, "G2 AIR_NIR exact '1' enables");

    /* Missing dylib -> fail closed, bypassing any injectable compiler hook. */
    unsetenv("NVMTL_AIR_GRAPHICS_COMPILER");
    setenv("NVMTL_AIR_NIR_DYLIB", "/nonexistent/nullarc-g2-bridge-missing.dylib", 1);
    setenv("NVMTL_AIR_NIR_CACHE", "0", 1);
    nvmtl_air_nir_loader_reset();
    int hook_calls = 0;
    nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);
    nvmtl_g2_runtime_stats_reset();

    nvmtl_g1_runtime_compiled_shader out;
    memset(&out, 0, sizeof out);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("define void @v() { ret void }",
                                                NULLARC_AIR_NIR_STAGE_VERTEX, &out) == -1,
          "G2 AIR_NIR bridge refuses missing dylib (VS)");
    CHECK(nvmtl_g2_runtime_compile_graphics_air("define void @f() { ret void }",
                                                NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == -1,
          "G2 AIR_NIR bridge refuses missing dylib (PS)");
    CHECK(hook_calls == 0, "G2 AIR_NIR bridge bypasses injectable hook on refusal");
    nvmtl_g2_runtime_stats st;
    nvmtl_g2_runtime_stats_get(&st);
    CHECK(st.g2_compile_attempts == 2ull && st.g2_compile_rejects == 2ull &&
          st.g2_air_nir_attempts == 2ull && st.g2_air_nir_hits == 0ull &&
          st.g2_air_nir_fallbacks == 2ull, "G2 AIR_NIR missing-dylib fail-closed telemetry");

    /* A dylib without Graphics ABI v2 symbols (system libz) fails closed with an ABI error. */
    if (access("/usr/lib/libz.1.dylib", R_OK) == 0) {
        setenv("NVMTL_AIR_NIR_DYLIB", "/usr/lib/libz.1.dylib", 1);
        nvmtl_air_nir_loader_reset();
        nvmtl_g2_runtime_stats_reset();
        hook_calls = 0;
        CHECK(nvmtl_g2_runtime_compile_graphics_air("define void @v() { ret void }",
                                                    NULLARC_AIR_NIR_STAGE_VERTEX, &out) == -1,
              "G2 AIR_NIR bridge refuses non-v2 dylib (libz)");
        nvmtl_g2_runtime_stats_get(&st);
        CHECK(st.g2_air_nir_attempts == 1ull && st.g2_air_nir_fallbacks == 1ull &&
              st.g2_air_nir_hits == 0ull && st.g2_compile_rejects == 1ull && hook_calls == 0,
              "G2 AIR_NIR non-v2 ABI fail-closed telemetry");
    }

    /* Encode path: bridge refusal surfaces as SHADER_COMPILE_REJECT with zero GPU submission. */
    test_rig r;
    scene_opts o;
    scene_opts_defaults(&o);
    setenv("NVMTL_AIR_NIR_DYLIB", "/nonexistent/nullarc-g2-bridge-missing.dylib", 1);
    nvmtl_air_nir_loader_reset();
    rig_init(&r);
    rig_build_scene(&r, &o);
    hook_calls = 0;
    nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);
    nvmtl_g2_runtime_stats_reset();
    const int erc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (erc == 0) fprintf(stderr, "G2 AIR_NIR missing dylib encode unexpectedly succeeded\n");
    CHECK(erc == -1 && r.m.submit_calls == 0 && r.m.register_calls == 0 && hook_calls == 0,
          "G2 AIR_NIR bridge refusal fails closed before submit");
    expect_stats_fail(NVMTL_G2_FB_SHADER_COMPILE_REJECT, "G2 AIR_NIR missing dylib => SHADER_COMPILE_REJECT");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Default OFF: with the flag unset the existing hook path is unchanged. */
    unsetenv(NVMTL_G2_ENV_AIR_NIR);
    mock_compile_ctx mc;
    mock_compile_reset(&mc);
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile_graphics, &mc);
    nvmtl_g2_runtime_stats_reset();
    CHECK(nvmtl_g2_runtime_compile_graphics_air("vs_air", NULLARC_AIR_NIR_STAGE_VERTEX, &out) == 0,
          "G2 AIR_NIR unset keeps hook path working");
    CHECK(mc.vs_calls == 1, "hook path called when AIR_NIR flag unset");
    nvmtl_g1_runtime_compiled_shader_free(&out);
    nvmtl_g2_runtime_stats_get(&st);
    CHECK(st.g2_air_nir_attempts == 0ull && st.g2_air_nir_hits == 0ull &&
          st.g2_air_nir_fallbacks == 0ull, "AIR_NIR counters stay zero when flag unset");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);

    nvmtl_air_nir_loader_reset();
    g2_test_env_restore(&env_cache);
    g2_test_env_restore(&env_dylib);
    g2_test_env_restore(&env_gfx);
    g2_test_env_restore(&env_g2);
}

static void test_air_nir_bridge_real_dylib(void)
{
    const char *dylib = getenv("NVMTL_G2_TEST_DYLIB");
    if (!dylib || !dylib[0] || access(dylib, R_OK) != 0) {
        printf("G2_BRIDGE_REAL_DYLIB: skipped (set NVMTL_G2_TEST_DYLIB to a Graphics ABI v2 dylib)\n");
        return;
    }
    const int pass_before = g_pass;
    const int fail_before = g_fail;

    g2_test_env env_g2, env_gfx, env_dylib, env_cache;
    g2_test_env_save(&env_g2, NVMTL_G2_ENV_AIR_NIR);
    g2_test_env_save(&env_gfx, "NVMTL_AIR_GRAPHICS_COMPILER");
    g2_test_env_save(&env_dylib, "NVMTL_AIR_NIR_DYLIB");
    g2_test_env_save(&env_cache, "NVMTL_AIR_NIR_CACHE");

    /* NVMTL_RENDER_G2_AIR_NIR=1 alone selects the bridge (NVMTL_AIR_GRAPHICS_COMPILER stays unset). */
    setenv(NVMTL_G2_ENV_AIR_NIR, "1", 1);
    unsetenv("NVMTL_AIR_GRAPHICS_COMPILER");
    setenv("NVMTL_AIR_NIR_DYLIB", dylib, 1);
    setenv("NVMTL_AIR_NIR_CACHE", "0", 1);
    nvmtl_air_nir_loader_reset();

    char *vs_ll = g2_test_read_text("tests/fixtures/stage3_air/gfx_vs_3d_vbo_color.ll");
    char *ps_ll = g2_test_read_text("tests/fixtures/stage3_air/gfx_ps_3d_vertex_color.ll");
    char *ps_mrt2_ll = g2_test_read_text("tests/fixtures/stage3_air/gfx_ps_3d_mrt2_color.ll");
    char *ps_tex_ll = g2_test_read_text("tests/fixtures/stage3_air/gfx_ps_textured_quad.ll");
    char *ps_multitex_ll = g2_test_read_text("tests/fixtures/stage3_air/wave15_ps_multitex.ll");
    char *vs_patch_ll = g2_test_read_text("tests/fixtures/stage3_air/phase17_gfx_vs_patch_direct.ll");
    if (!vs_ll || !ps_ll || !ps_mrt2_ll || !ps_tex_ll || !ps_multitex_ll) {
        printf("G2_BRIDGE_REAL_DYLIB: skipped (fixtures not found relative to cwd)\n");
        free(vs_ll); free(ps_ll); free(ps_mrt2_ll); free(ps_tex_ll); free(ps_multitex_ll); free(vs_patch_ll);
        nvmtl_air_nir_loader_reset();
        g2_test_env_restore(&env_cache);
        g2_test_env_restore(&env_dylib);
        g2_test_env_restore(&env_gfx);
        g2_test_env_restore(&env_g2);
        return;
    }

    int hook_calls = 0;
    nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);
    nvmtl_g2_runtime_stats_reset();

    nvmtl_g1_runtime_compiled_shader vs, ps, ps_mrt2, ps_tex;
    memset(&vs, 0, sizeof vs);
    memset(&ps, 0, sizeof ps);
    memset(&ps_mrt2, 0, sizeof ps_mrt2);
    memset(&ps_tex, 0, sizeof ps_tex);
    const int have_vs = nvmtl_g2_runtime_compile_graphics_air(vs_ll, NULLARC_AIR_NIR_STAGE_VERTEX, &vs) == 0;
    const int have_ps = nvmtl_g2_runtime_compile_graphics_air(ps_ll, NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps) == 0;
    const int have_mrt2 = nvmtl_g2_runtime_compile_graphics_air(ps_mrt2_ll, NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                                                &ps_mrt2) == 0;
    const int have_tex = nvmtl_g2_runtime_compile_graphics_air(ps_tex_ll, NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                                               &ps_tex) == 0;
    CHECK(have_vs, "bridge VS 3D VBO AIR->NIR compile ok");
    CHECK(have_ps, "bridge PS 3D vertex-color AIR->NIR compile ok");
    CHECK(have_mrt2, "bridge PS 3D MRT2 AIR->NIR compile ok");
    CHECK(have_tex, "bridge PS textured AIR->NIR compile ok");
    CHECK(hook_calls == 0, "bridge compile bypasses injectable hook");

    nvmtl_g2_runtime_stats st;
    nvmtl_g2_runtime_stats_get(&st);
    CHECK(st.g2_compile_attempts == 4ull && st.g2_compile_rejects == 0ull &&
          st.g2_air_nir_attempts == 4ull && st.g2_air_nir_hits == 4ull &&
          st.g2_air_nir_fallbacks == 0ull, "bridge compile telemetry");

    if (have_vs) {
        const uint32_t *w = (const uint32_t *)(const void *)vs.isa;
        CHECK(vs.wave_size == 32u && vs.rsrc1 == 0x082C0003u && vs.rsrc2 == 0x0000000Du &&
              vs.rsrc3 == 0x003FFFFFu && vs.rsrc4 == 0x03800001u &&
              vs.scratch_bytes_per_wave == 3072u && vs.user_sgprs == 6u &&
              vs.n_buffers == 1u && vs.n_scalars == 0u &&
              vs.arg_abi == NULLARC_AIR_NIR_LAYOUT_DIRECT &&
              vs.vs_param_exports == 1u && vs.vs_has_attr_ring == 1u &&
              vs.attr_ring_sgpr_offset == 2u && vs.spi_shader_pos_format == 4u,
              "bridge VS metadata exact (rsrc1..4, user_sgprs=6, attr_ring_sgpr=2)");
        CHECK(vs.isa_bytes > 0u && (vs.isa_bytes & 3u) == 0u &&
              w[0] == NVMTL_G1_NGG_VS_SGPR_PREFIX_DW0 &&
              w[vs.isa_bytes / 4u - 1u] == NVMTL_GFX11_S_ENDPGM,
              "bridge VS ISA has NGG-VS s[0:1] ring_offsets prefix + s_endpgm");
        const char *err = NULL;
        CHECK(nvmtl_g2_runtime_validate_shader_invariants(NULLARC_AIR_NIR_STAGE_VERTEX, &vs, &err) == 0,
              "bridge VS passes explicit GFX11 invariant gate");
        expect_shader_invariant_reject(NULLARC_AIR_NIR_STAGE_VERTEX, &vs, 0,
                                       "invariant rejects VS missing NGG s[0:1] prefix");
        expect_shader_invariant_reject(NULLARC_AIR_NIR_STAGE_VERTEX, &vs, 1,
                                       "invariant rejects VS missing s_endpgm");
        expect_shader_invariant_reject(NULLARC_AIR_NIR_STAGE_VERTEX, &vs, 2,
                                       "invariant rejects non-Wave32 VS");
        expect_shader_invariant_reject(NULLARC_AIR_NIR_STAGE_VERTEX, &vs, 3,
                                       "invariant rejects VS attr_ring_sgpr_offset != 2");
        expect_shader_invariant_reject(NULLARC_AIR_NIR_STAGE_VERTEX, &vs, 4,
                                       "invariant rejects VS varyings without attr ring");
        expect_shader_invariant_reject(NULLARC_AIR_NIR_STAGE_VERTEX, &vs, 5,
                                       "invariant rejects VS scratch/RSRC2 mismatch");
    }
    if (have_ps) {
        const uint32_t *w = (const uint32_t *)(const void *)ps.isa;
        CHECK(ps.wave_size == 32u && ps.rsrc1 == 0x002CC001u && ps.rsrc2 == 0u &&
              ps.rsrc3 == 0x007F003Fu && ps.rsrc4 == 0x00030000u &&
              ps.user_sgprs == 0u && ps.n_buffers == 0u && ps.scratch_bytes_per_wave == 0u &&
              ps.desc_table_sgpr_offset == NULLARC_AIR_NIR_GFX_SGPR_NONE &&
              ps.spi_ps_input_ena == 2u && ps.spi_ps_input_addr == 2u &&
              ps.spi_ps_in_control == 0x00008001u && ps.spi_shader_col_format == 4u &&
              ps.cb_shader_mask == 0x0Fu && ps.spi_baryc_cntl == 0x00020000u &&
              ps.db_shader_control == 0x00000010u && ps.spi_ps_input_cntl_count == 1u &&
              ps.has_discard == 0u && ps.has_textures == 0u,
              "bridge PS metadata exact (SPI_PS_INPUT_ENA/ADDR=2, BARYC=0x20000, col_format=4)");
        CHECK(ps.isa_bytes > 0u && (ps.isa_bytes & 3u) == 0u &&
              w[ps.isa_bytes / 4u - 1u] == NVMTL_GFX11_S_ENDPGM,
              "bridge PS ISA ends in s_endpgm");
        const char *err = NULL;
        CHECK(nvmtl_g2_runtime_validate_shader_invariants(NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps, &err) == 0,
              "bridge PS passes explicit GFX11 invariant gate");
        expect_shader_invariant_reject(NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps, 0,
                                       "invariant rejects invalid SPI_PS_INPUT_ENA");
        expect_shader_invariant_reject(NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps, 1,
                                       "invariant rejects zero SPI_PS_INPUT_ADDR");
        expect_shader_invariant_reject(NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps, 2,
                                       "invariant rejects PS SPI_BARYC_CNTL != 0x20000");
        expect_shader_invariant_reject(NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps, 3,
                                       "invariant rejects PS missing PS_W32_EN");
        expect_shader_invariant_reject(NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps, 4,
                                       "invariant rejects PS DB Z_ORDER mismatch");
        expect_shader_invariant_reject(NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps, 5,
                                       "invariant rejects PS KILL_ENABLE mismatch");
        expect_shader_invariant_reject(NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps, 6,
                                       "invariant rejects PS unconditional discard dword");
        expect_shader_invariant_reject(NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps, 9,
                                       "invariant rejects PS desc table without textures");
    }
    if (have_mrt2) {
        CHECK(ps_mrt2.spi_shader_col_format == 0x44u && ps_mrt2.cb_shader_mask == 0xFFu &&
              ps_mrt2.rsrc1 == 0x002C0003u && ps_mrt2.rsrc4 == 0x00070000u &&
              ps_mrt2.scratch_bytes_per_wave == 3072u && ps_mrt2.spi_baryc_cntl == 0x00020000u &&
              ps_mrt2.num_outputs == 2u,
              "bridge PS MRT2 metadata exact (COL_FORMAT=0x44, CB_MASK=0xFF)");
        const char *err = NULL;
        CHECK(nvmtl_g2_runtime_validate_shader_invariants(NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps_mrt2, &err) == 0,
              "bridge PS MRT2 passes invariant gate");
    }
    if (have_tex) {
        CHECK(ps_tex.has_textures == 1u && ps_tex.n_textures == 1u && ps_tex.n_samplers == 1u &&
              ps_tex.user_sgprs == 4u && ps_tex.n_buffers == 1u &&
              ps_tex.desc_table_sgpr_offset == 2u &&
              ps_tex.attr_ring_sgpr_offset == NULLARC_AIR_NIR_GFX_SGPR_NONE &&
              ps_tex.scratch_bytes_per_wave == 1024u && ps_tex.rsrc1 == 0x022CC001u &&
              ps_tex.spi_baryc_cntl == 0x00020000u,
              "bridge PS textured metadata exact (desc_table_sgpr_offset=2, user_sgprs=4)");
        const char *err = NULL;
        CHECK(nvmtl_g2_runtime_validate_shader_invariants(NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps_tex, &err) == 0,
              "bridge PS textured passes invariant gate");
        expect_shader_invariant_reject(NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps_tex, 7,
                                       "invariant rejects textured PS desc_table offset != 2");
        expect_shader_invariant_reject(NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps_tex, 8,
                                       "invariant rejects textured PS without buffer BDA");
        expect_shader_invariant_reject(NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps_tex, 10,
                                       "invariant rejects PS declaring Set-0 table without textures");
    }

    /* Wave 15 W15-NM2: multi-texture (2 T#) + multi-sampler (2 S#) + fragment-bytes AIR through the real dylib. */
    {
        nvmtl_g1_runtime_compiled_shader ps_mt;
        memset(&ps_mt, 0, sizeof ps_mt);
        const int have_mt = nvmtl_g2_runtime_compile_graphics_air(ps_multitex_ll, NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                                                  &ps_mt) == 0;
        const char *mterr = nvmtl_g2_runtime_last_compile_error();
        if (!have_mt) fprintf(stderr, "W15 multitex compile rejected: %s\n", mterr ? mterr : "");
        CHECK(have_mt, "W15-NM2 real dylib: 2-texture + 2-sampler + fragment-bytes AIR compiles");
        if (have_mt) {
            CHECK(ps_mt.has_textures == 1u && ps_mt.n_textures == 2u && ps_mt.n_samplers == 2u &&
                  ps_mt.n_buffers == 1u && ps_mt.user_sgprs == 4u && ps_mt.desc_table_sgpr_offset == 2u,
                  "W15-NM2 PS multitex metadata exact (n_tex=2, n_samp=2, user_sgprs=4, desc_table=2)");
            const char *iverr = NULL;
            CHECK(nvmtl_g2_runtime_validate_shader_invariants(NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps_mt, &iverr) == 0,
                  "W15-NM2 PS multitex passes explicit GFX11 invariant gate");
        }
        if (have_mt && have_vs) {
            test_rig r;
            scene_opts o;
            uint8_t set0[256];
            memset(set0, 0, sizeof set0);
            scene_opts_defaults(&o);
            o.vs_air_text = vs_ll;
            o.ps_air_text = ps_multitex_ll;
            rig_init(&r);
            rig_begin(&r, &o);
            nvmtl_g1_surface_desc t0, t1;
            memset(&t0, 0, sizeof t0);
            t0.surface_id = 21u; t0.plane = 0u;
            t0.vmid_b_va = 0xFFFF800000400000ull; t0.vmid_a_va = 0x000100400000ull;
            t0.width = 64u; t0.height = 64u; t0.row_pitch_bytes = 256u; t0.alloc_bytes = 16384ull;
            t0.mip_count = 1u; t0.array_length = 1u; t0.sample_count = 1u;
            t0.format = NVMTL_G1_FMT_BGRA8_UNORM; t0.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
            t0.tex_type = NVMTL_G1_TEX_2D; t0.last_owner = NVMTL_G1_OWNER_NATIVE;
            t1 = t0;
            t1.surface_id = 22u;
            t1.vmid_b_va = 0xFFFF800000440000ull; t1.vmid_a_va = 0x000100440000ull;
            t1.format = NVMTL_G1_FMT_RGBA8_UNORM;
            nvmtl_g2_runtime_capture_set_frag_texture(r.cap, 0u, &t0);
            nvmtl_g2_runtime_capture_set_frag_texture(r.cap, 1u, &t1);
            nvmtl_g1_sampler_desc s0, s1;
            memset(&s0, 0, sizeof s0);
            s0.min_filter = NVMTL_G1_FILTER_NEAREST; s0.mag_filter = NVMTL_G1_FILTER_NEAREST;
            s0.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE; s0.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
            s0.max_anisotropy = 1u;
            memset(&s1, 0, sizeof s1);
            s1.min_filter = NVMTL_G1_FILTER_LINEAR; s1.mag_filter = NVMTL_G1_FILTER_LINEAR;
            s1.address_u = NVMTL_G1_WRAP_REPEAT; s1.address_v = NVMTL_G1_WRAP_MIRROR_REPEAT;
            s1.max_anisotropy = 1u;
            nvmtl_g2_runtime_capture_set_frag_sampler(r.cap, 0u, &s0);
            nvmtl_g2_runtime_capture_set_frag_sampler(r.cap, 1u, &s1);
            rig_add_draws(&r, &o);
            rig_end(&r);
            r.io.set0_va = T_SET0_VA;
            r.io.set0_cpu_buf = set0;
            r.io.set0_cap = sizeof set0;
            hook_calls = 0;
            nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);
            nvmtl_g2_runtime_stats_reset();
            const int mrc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
            if (mrc != 0) fprintf(stderr, "W15 multitex G2 encode failed: %s\n", nvmtl_g2_runtime_last_error());
            CHECK(mrc == 0 && r.m.submit_calls == 1 && r.res.textured == 1u &&
                  r.res.set0_bytes_written == 128u && hook_calls == 0,
                  "W15-NM2 real dylib: multi-texture/multi-sampler pass encodes into validated G2 PM4 IB");
            CHECK(memcmp(set0 + 64, set0 + 96, 16) != 0,
                  "W15-NM2 Set-0 S# slots carry distinct sampler encodings (nearest/clamp vs linear/repeat)");
            CHECK(memcmp(set0 + 0, set0 + 32, 32) != 0,
                  "W15-NM2 Set-0 T# slots carry distinct texture descriptors");
            nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
            rig_destroy(&r);
        }
        nvmtl_g1_runtime_compiled_shader_free(&ps_mt);
    }

    if (have_vs && have_ps) {
        /* End-to-end: real AIR -> NIR VS/PS -> G2 PM4 encode + invariants + submit. */
        test_rig r;
        scene_opts o;
        scene_opts_defaults(&o);
        o.vs_air_text = vs_ll;
        o.ps_air_text = ps_ll;
        rig_init(&r);
        rig_build_scene(&r, &o);
        hook_calls = 0;
        nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (rc != 0) fprintf(stderr, "bridge G2 encode failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(rc == 0 && r.m.submit_calls == 1 && r.m.register_calls == 2 && r.m.scratch_calls == 1 &&
              r.res.draws_emitted == 1u, "bridge VS+PS -> G2 encode+submit ok");
        CHECK(hook_calls == 0, "bridge encode bypasses hook");
        uint32_t v = 0u;
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 2u, NVMTL_R_030980_GE_PC_ALLOC, &v) == 0 &&
              v == 0u, "bridge IB GE_PC_ALLOC=0 from VS rsrc4.LATE_ALLOC_GS=0");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_0286CC_SPI_PS_INPUT_ENA, &v) == 0 &&
              v == 2u, "bridge IB SPI_PS_INPUT_ENA=0x2");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_0286D0_SPI_PS_INPUT_ADDR, &v) == 0 &&
              v == 2u, "bridge IB SPI_PS_INPUT_ADDR=0x2");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_0286E0_SPI_BARYC_CNTL, &v) == 0 &&
              v == 0x00020000u, "bridge IB SPI_BARYC_CNTL=0x00020000");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_0286D8_SPI_PS_IN_CONTROL, &v) == 0 &&
              (v & 0x8000u) != 0u, "bridge IB SPI_PS_IN_CONTROL.PS_W32_EN=1");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028714_SPI_SHADER_COL_FORMAT, &v) == 0 &&
              v == 4u, "bridge IB SPI_SHADER_COL_FORMAT=4");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_02823C_CB_SHADER_MASK, &v) == 0 &&
              v == 0xFu, "bridge IB CB_SHADER_MASK=0xF");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                               NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0, &v) == 0 &&
              v == (uint32_t)(T_VBO_VA & 0xFFFFFFFFull), "bridge IB USER_DATA_GS_0 = VBO BDA lo");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                               NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 4u, &v) == 0 &&
              v == (uint32_t)(T_VBO_VA >> 32), "bridge IB USER_DATA_GS_1 = VBO BDA hi");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                               NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 8u, &v) == 0 &&
              v == (uint32_t)(T_ATTR_RING_VA & 0xFFFFFFFFull), "bridge IB USER_DATA_GS_2 = attr ring V# lo");
        const char *rerr = NULL;
        CHECK(nvmtl_g1_runtime_check_release_mem_split(r.m.last_ib, r.m.last_ib_dwords, &rerr) == 0,
              "bridge IB split PWS flush + 64-bit fence invariant holds");
        CHECK(r.m.last_tail0 == NVMTL_PM4_VERIFIED_CLEAR_NOP &&
              r.m.last_tail1 == NVMTL_PM4_VERIFIED_CLEAR_NOP, "bridge IB tail NOPs intact");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);

        /* Multi-draw with the same real VS/PS pair. */
        scene_opts_defaults(&o);
        o.vs_air_text = vs_ll;
        o.ps_air_text = ps_ll;
        o.draw_count = 2;
        rig_init(&r);
        rig_build_scene(&r, &o);
        nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);
        nvmtl_g2_runtime_stats_reset();
        const int mrc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (mrc != 0) fprintf(stderr, "bridge multi-draw encode failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(mrc == 0 && r.res.draws_emitted == 2u &&
              test_ib_count_op(r.m.last_ib, r.m.last_ib_dwords, NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) == 2u,
              "bridge multi-draw encodes two DRAW_INDEX_AUTO packets");
        CHECK(nvmtl_g1_runtime_check_release_mem_split(r.m.last_ib, r.m.last_ib_dwords, &rerr) == 0,
              "bridge multi-draw IB split PWS+fence invariant holds");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    if (have_vs && have_ps) {
        /* Wave 14C fix #1: a real-dylib 4x MSAA resolve pass fails closed before any shader
         * compile / ISA registration / native submission (mask 0x800 -> RADV fallback). */
        uint8_t set0[256];
        memset(set0, 0, sizeof set0);
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.color_sample_count = 4u;
        o.pipe_sample_count = 4u;
        o.color_fmt0 = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
        o.vs_air_text = vs_ll;
        o.ps_air_text = ps_ll;
        rig_begin(&r, &o);
        nvmtl_g2_runtime_color_attachment rca;
        fill_color_att(&rca, T_RT0_VA, T_RT0_VA_A, NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM, 64u, 64u, 256u);
        rca.sample_count = 4u;
        rca.store_action = NVMTL_G2_MTL_STORE_MULTISAMPLE_RESOLVE;
        rca.has_resolve = 1;
        rca.native_buf_size = 64ull * 256ull * 4ull;
        rca.resolve_gpu_va = T_RESOLVE_VA;
        rca.resolve_native_buf = (void *)(uintptr_t)0x44444449u;
        rca.resolve_native_buf_va = T_RESOLVE_VA;
        rca.resolve_native_buf_size = 64ull * 256ull;
        rca.resolve_width = 64u;
        rca.resolve_height = 64u;
        rca.resolve_pitch_bytes = 256u;
        rca.resolve_format = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
        nvmtl_g2_runtime_capture_set_color_attachment(r.cap, 0u, &rca);
        rig_add_draws(&r, &o);
        rig_end(&r);
        r.io.set0_va = T_SET0_VA;
        r.io.set0_cpu_buf = set0;
        r.io.set0_cap = sizeof set0;
        hook_calls = 0;
        nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);
        nvmtl_g2_runtime_stats_reset();
        const int rrc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (rrc == 0) fprintf(stderr, "W14C real-dylib 4x resolve unexpectedly encoded\n");
        CHECK(rrc == -1 && r.m.submit_calls == 0 && r.m.register_calls == 0 &&
              r.res.resolve_emitted == 0u && hook_calls == 0,
              "W14C real dylib: 4x MSAA resolve fails closed before compile/ISA/submit");
        nvmtl_g2_runtime_stats st4;
        nvmtl_g2_runtime_stats_get(&st4);
        CHECK(st4.g2_attempts == 1ull && st4.g2_submits == 0ull && st4.g2_fallbacks == 1ull &&
              st4.fallback_reason_hist[NVMTL_G2_FB_BIT_UNSUPPORTED_RESOLVE] == 1ull,
              "W14C real dylib: 4x MSAA resolve counts UNSUPPORTED_RESOLVE fallback (0x800)");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    if (have_vs && have_mrt2) {
        test_rig r;
        scene_opts o;
        scene_opts_defaults(&o);
        o.n_color = 2u;
        o.color_fmt1 = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
        o.vs_air_text = vs_ll;
        o.ps_air_text = ps_mrt2_ll;
        rig_init(&r);
        rig_build_scene(&r, &o);
        nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);
        nvmtl_g2_runtime_stats_reset();
        const int mrc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (mrc != 0) fprintf(stderr, "bridge MRT2 encode failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(mrc == 0 && r.res.mrt_draws == 1u, "bridge MRT2 encode+submit ok");
        uint32_t v = 0u;
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028714_SPI_SHADER_COL_FORMAT, &v) == 0 &&
              v == 0x44u, "bridge MRT2 IB SPI_SHADER_COL_FORMAT=0x44");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_02823C_CB_SHADER_MASK, &v) == 0 &&
              v == 0xFFu, "bridge MRT2 IB CB_SHADER_MASK=0xFF");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    if (have_vs && have_tex) {
        uint8_t set0[64];
        memset(set0, 0, sizeof set0);
        test_rig r;
        scene_opts o;
        scene_opts_defaults(&o);
        rig_init(&r);
        rig_begin(&r, &o);
        nvmtl_g2_runtime_pipeline pd;
        memset(&pd, 0, sizeof pd);
        pd.color_attachment_count = 1u;
        pd.sample_count = 1u;
        pd.color_pixel_format[0] = o.color_fmt0;
        pd.color_write_mask[0] = 0xFu;
        nvmtl_g2_runtime_capture_set_pipeline(r.cap, &pd, vs_ll, ps_tex_ll);
        nvmtl_g1_surface_desc tex;
        memset(&tex, 0, sizeof tex);
        tex.surface_id = 9u;
        tex.plane = 0u;
        tex.vmid_b_va = 0xFFFF800000400000ull;
        tex.vmid_a_va = 0x000100400000ull;
        tex.width = 64u;
        tex.height = 64u;
        tex.row_pitch_bytes = 256u;
        tex.alloc_bytes = 16384ull;
        tex.mip_count = 1u;
        tex.mip_level = 0u;
        tex.slice = 0u;
        tex.array_length = 1u;
        tex.sample_count = 1u;
        tex.format = NVMTL_G1_FMT_BGRA8_UNORM;
        tex.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
        tex.tex_type = NVMTL_G1_TEX_2D;
        tex.last_owner = NVMTL_G1_OWNER_NATIVE;
        nvmtl_g2_runtime_capture_set_frag_texture(r.cap, 0u, &tex);
        nvmtl_g1_sampler_desc samp;
        memset(&samp, 0, sizeof samp);
        samp.min_filter = NVMTL_G1_FILTER_LINEAR;
        samp.mag_filter = NVMTL_G1_FILTER_LINEAR;
        samp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
        samp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
        samp.max_anisotropy = 1u;
        nvmtl_g2_runtime_capture_set_frag_sampler(r.cap, 0u, &samp);
        rig_add_draws(&r, &o);
        rig_end(&r);
        r.io.set0_va = T_SET0_VA;
        r.io.set0_cpu_buf = set0;
        r.io.set0_cap = sizeof set0;
        nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);
        nvmtl_g2_runtime_stats_reset();
        const int trc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (trc != 0) fprintf(stderr, "bridge textured encode failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(trc == 0 && r.res.textured == 1u && r.res.set0_bytes_written == 64u,
              "bridge textured PS -> G2 encode+submit ok");
        uint32_t v = 0u;
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                               NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0, &v) == 0 &&
              v == (uint32_t)(T_FBO_VA & 0xFFFFFFFFull),
              "bridge textured IB USER_DATA_PS[0] = FBO BDA lo");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                               NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 4u, &v) == 0 &&
              v == (uint32_t)(T_FBO_VA >> 32),
              "bridge textured IB USER_DATA_PS[1] = FBO BDA hi");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                               NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 8u, &v) == 0 &&
              v == (uint32_t)(T_SET0_VA & 0xFFFFFFFFull),
              "bridge textured IB USER_DATA_PS[2] = Set-0 table BDA lo");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                               NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 12u, &v) == 0 &&
              v == (uint32_t)(T_SET0_VA >> 32),
              "bridge textured IB USER_DATA_PS[3] = Set-0 table BDA hi");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    if (vs_patch_ll) {
        nvmtl_g1_runtime_compiled_shader bad_out;
        memset(&bad_out, 0, sizeof bad_out);
        hook_calls = 0;
        nvmtl_g2_runtime_stats_reset();
        CHECK(nvmtl_g2_runtime_compile_graphics_air(vs_patch_ll, NULLARC_AIR_NIR_STAGE_VERTEX, &bad_out) == -1,
              "bridge refuses unsupported air.patch VS fail-closed");
        CHECK(nvmtl_g2_runtime_last_compile_error() != NULL &&
              nvmtl_g2_runtime_last_compile_error()[0] != '\0',
              "bridge compile reject preserves non-empty diagnostic string");
        nvmtl_g2_runtime_stats_get(&st);
        CHECK(st.g2_air_nir_attempts == 1ull && st.g2_air_nir_fallbacks == 1ull &&
              st.g2_air_nir_hits == 0ull && hook_calls == 0,
              "bridge unsupported-feature refusal telemetry");
    }

    /* Wave 11 W11-NM3: unused !"air.position" + !"air.arg_unused" PS and 0-buffer textured PS.
     * Opt-in via NVMTL_G2_TEST_W11_DYLIB=1 so pre-W11 dylib binaries tested by wave9a remain green
     * while W11 rebuilt dylibs run the full end-to-end PS regression suite. */
    const char *w11_dylib_env = getenv("NVMTL_G2_TEST_W11_DYLIB");
    char *ps_unused_pos_ll = g2_test_read_text("tests/fixtures/stage3_air_nir/gfx_ps_unused_position.ll");
    char *ps_unused_tex0_ll = g2_test_read_text("tests/fixtures/stage3_air_nir/gfx_ps_unused_position_tex0buf.ll");
    if (have_vs && w11_dylib_env && strcmp(w11_dylib_env, "1") == 0 &&
        ps_unused_pos_ll && ps_unused_tex0_ll) {
        nvmtl_g1_runtime_compiled_shader ps_upos, ps_utex0;
        memset(&ps_upos, 0, sizeof ps_upos);
        memset(&ps_utex0, 0, sizeof ps_utex0);
        const int ok_upos = nvmtl_g2_runtime_compile_graphics_air(
            ps_unused_pos_ll, NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps_upos) == 0;
        const int ok_utex0 = nvmtl_g2_runtime_compile_graphics_air(
            ps_unused_tex0_ll, NULLARC_AIR_NIR_STAGE_FRAGMENT, &ps_utex0) == 0;
        CHECK(ok_upos && ps_upos.spi_baryc_cntl == 0x00020000u && ps_upos.spi_ps_input_ena == 2u,
              "W11 real dylib: PS with unused air.position compiles with SPI_BARYC_CNTL=0x00020000");
        CHECK(ok_utex0 && ps_utex0.spi_baryc_cntl == 0x00020000u &&
              ps_utex0.n_buffers == 0u && ps_utex0.desc_table_sgpr_offset == 0u &&
              ps_utex0.user_sgprs == 2u && ps_utex0.has_textures == 1u,
              "W11 real dylib: 0-buffer textured PS with unused air.position compiles cleanly");
        if (ok_utex0) {
            uint8_t set0[64];
            memset(set0, 0, sizeof set0);
            test_rig r;
            scene_opts o;
            scene_opts_defaults(&o);
            o.with_fbo = 0;
            rig_init(&r);
            rig_begin(&r, &o);
            nvmtl_g2_runtime_pipeline pd;
            memset(&pd, 0, sizeof pd);
            pd.color_attachment_count = 1u;
            pd.sample_count = 1u;
            pd.color_pixel_format[0] = o.color_fmt0;
            pd.color_write_mask[0] = 0xFu;
            nvmtl_g2_runtime_capture_set_pipeline(r.cap, &pd, vs_ll, ps_unused_tex0_ll);
            nvmtl_g1_surface_desc tex;
            memset(&tex, 0, sizeof tex);
            tex.surface_id = 11u;
            tex.vmid_b_va = 0xFFFF800000400000ull;
            tex.vmid_a_va = 0x000100400000ull;
            tex.width = 64u; tex.height = 64u;
            tex.row_pitch_bytes = 256u; tex.alloc_bytes = 16384ull;
            tex.mip_count = 1u; tex.array_length = 1u; tex.sample_count = 1u;
            tex.format = NVMTL_G1_FMT_RGBA8_UNORM;
            tex.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
            tex.tex_type = NVMTL_G1_TEX_2D;
            tex.last_owner = NVMTL_G1_OWNER_NATIVE;
            nvmtl_g2_runtime_capture_set_frag_texture(r.cap, 0u, &tex);
            nvmtl_g1_sampler_desc samp;
            memset(&samp, 0, sizeof samp);
            samp.min_filter = NVMTL_G1_FILTER_LINEAR;
            samp.mag_filter = NVMTL_G1_FILTER_LINEAR;
            samp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
            samp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
            samp.max_anisotropy = 1u;
            nvmtl_g2_runtime_capture_set_frag_sampler(r.cap, 0u, &samp);
            rig_add_draws(&r, &o);
            rig_end(&r);
            r.io.set0_va = T_SET0_VA;
            r.io.set0_cpu_buf = set0;
            r.io.set0_cap = sizeof set0;
            nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);
            nvmtl_g2_runtime_stats_reset();
            const int trc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
            if (trc != 0) fprintf(stderr, "W11 0-buf textured bridge failed: %s\n", nvmtl_g2_runtime_last_error());
            CHECK(trc == 0 && r.res.textured == 1u && r.res.set0_bytes_written == 64u,
                  "W11 real dylib: 0-buffer textured PS encodes & submits end-to-end");
            uint32_t v = 0u;
            CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                                   NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0, &v) == 0 &&
                  v == (uint32_t)(T_SET0_VA & 0xFFFFFFFFull),
                  "W11 0-buf textured IB USER_DATA_PS[0] = Set-0 table BDA lo");
            CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                                   NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 4u, &v) == 0 &&
                  v == (uint32_t)(T_SET0_VA >> 32),
                  "W11 0-buf textured IB USER_DATA_PS[1] = Set-0 table BDA hi");
            nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
            rig_destroy(&r);
        }
        nvmtl_g1_runtime_compiled_shader_free(&ps_upos);
        nvmtl_g1_runtime_compiled_shader_free(&ps_utex0);
    }
    free(ps_unused_pos_ll);
    free(ps_unused_tex0_ll);

    nvmtl_g1_runtime_compiled_shader_free(&vs);
    nvmtl_g1_runtime_compiled_shader_free(&ps);
    nvmtl_g1_runtime_compiled_shader_free(&ps_mrt2);
    nvmtl_g1_runtime_compiled_shader_free(&ps_tex);
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    nvmtl_air_nir_loader_reset();
    free(vs_ll); free(ps_ll); free(ps_mrt2_ll); free(ps_tex_ll); free(ps_multitex_ll); free(vs_patch_ll);
    g2_test_env_restore(&env_cache);
    g2_test_env_restore(&env_dylib);
    g2_test_env_restore(&env_gfx);
    g2_test_env_restore(&env_g2);

    printf("G2_BRIDGE_REAL_DYLIB checks=%d failed=%d\n", g_pass - pass_before, g_fail - fail_before);
}

/* ---- Wave 15 W15-NM1 (Item 262): Real-dylib same-CB multi-pass G2 Bridge --------------------------------------- */

static void test_wave15_multipass_real_dylib_bridge(void)
{
    const char *dylib = getenv("NVMTL_G2_TEST_DYLIB");
    if (!dylib || !dylib[0] || access(dylib, R_OK) != 0) {
        printf("W15_MULTIPASS_REAL_DYLIB: skipped (set NVMTL_G2_TEST_DYLIB to a Graphics ABI v2 dylib)\n");
        return;
    }
    const int pass_before = g_pass;
    const int fail_before = g_fail;

    g2_test_env env_g2, env_gfx, env_dylib, env_cache;
    g2_test_env_save(&env_g2, NVMTL_G2_ENV_AIR_NIR);
    g2_test_env_save(&env_gfx, "NVMTL_AIR_GRAPHICS_COMPILER");
    g2_test_env_save(&env_dylib, "NVMTL_AIR_NIR_DYLIB");
    g2_test_env_save(&env_cache, "NVMTL_AIR_NIR_CACHE");
    setenv(NVMTL_G2_ENV_AIR_NIR, "1", 1);
    unsetenv("NVMTL_AIR_GRAPHICS_COMPILER");
    setenv("NVMTL_AIR_NIR_DYLIB", dylib, 1);
    setenv("NVMTL_AIR_NIR_CACHE", "0", 1);
    nvmtl_air_nir_loader_reset();

    char *vs_ll = g2_test_read_text("tests/fixtures/stage3_air/gfx_vs_3d_vbo_color.ll");
    char *ps_solid_ll = g2_test_read_text("tests/fixtures/stage3_air/gfx_ps_3d_vertex_color.ll");
    char *ps_tex_ll = g2_test_read_text("tests/fixtures/stage3_air/gfx_ps_textured_quad.ll");
    if (!vs_ll || !ps_solid_ll || !ps_tex_ll) {
        printf("W15_MULTIPASS_REAL_DYLIB: skipped (fixtures not found relative to cwd)\n");
        free(vs_ll); free(ps_solid_ll); free(ps_tex_ll);
        nvmtl_air_nir_loader_reset();
        g2_test_env_restore(&env_cache);
        g2_test_env_restore(&env_dylib);
        g2_test_env_restore(&env_gfx);
        g2_test_env_restore(&env_g2);
        return;
    }

    int hook_calls = 0;
    nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);

    /* Pass 1: real VS + solid PS renders into T_RT0_VA (BGRA8 64x64). */
    test_rig r1;
    scene_opts o1;
    scene_opts_defaults(&o1);
    rig_init(&r1);
    rig_begin(&r1, &o1);
    nvmtl_g2_runtime_pipeline pd;
    memset(&pd, 0, sizeof pd);
    pd.color_attachment_count = 1u;
    pd.sample_count = 1u;
    pd.color_pixel_format[0] = o1.color_fmt0;
    pd.color_write_mask[0] = 0xFu;
    nvmtl_g2_runtime_capture_set_pipeline(r1.cap, &pd, vs_ll, ps_solid_ll);
    rig_add_draws(&r1, &o1);
    rig_end(&r1);

    /* Pass 2: real VS + textured PS samples Pass 1's exact T_RT0_VA and writes T_RT1_VA (RGBA8). */
    test_rig r2;
    scene_opts o2;
    scene_opts_defaults(&o2);
    rig_init(&r2);
    rig_begin(&r2, &o2);
    nvmtl_g2_runtime_color_attachment ca2;
    fill_color_att(&ca2, T_RT1_VA, T_RT0_VA_A + 0x40000ull,
                   NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM, 64u, 64u, 256u);
    nvmtl_g2_runtime_capture_set_color_attachment(r2.cap, 0u, &ca2);
    memset(&pd, 0, sizeof pd);
    pd.color_attachment_count = 1u;
    pd.sample_count = 1u;
    pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
    pd.color_write_mask[0] = 0xFu;
    nvmtl_g2_runtime_capture_set_pipeline(r2.cap, &pd, vs_ll, ps_tex_ll);
    nvmtl_g1_surface_desc surf;
    memset(&surf, 0, sizeof surf);
    surf.surface_id = 31u;
    surf.vmid_b_va = T_RT0_VA;          /* producer Pass 1 color0 VMID-B VA */
    surf.vmid_a_va = T_RT0_VA_A;
    surf.width = 64u;
    surf.height = 64u;
    surf.row_pitch_bytes = 256u;
    surf.alloc_bytes = 64ull * 256ull;
    surf.mip_count = 1u;
    surf.array_length = 1u;
    surf.sample_count = 1u;
    surf.format = NVMTL_G1_FMT_BGRA8_UNORM;
    surf.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
    surf.tex_type = NVMTL_G1_TEX_2D;
    surf.last_owner = NVMTL_G1_OWNER_NATIVE;
    nvmtl_g2_runtime_capture_set_frag_texture(r2.cap, 0u, &surf);
    nvmtl_g1_sampler_desc samp;
    memset(&samp, 0, sizeof samp);
    samp.min_filter = NVMTL_G1_FILTER_NEAREST;
    samp.mag_filter = NVMTL_G1_FILTER_NEAREST;
    samp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    samp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    samp.max_anisotropy = 1u;
    nvmtl_g2_runtime_capture_set_frag_sampler(r2.cap, 0u, &samp);
    rig_add_draws(&r2, &o2);
    rig_end(&r2);
    uint8_t set0[128];
    memset(set0, 0, sizeof set0);
    r1.io.fence_va = 0ull;
    r2.io.fence_va = 0ull;
    r2.io.set0_va = T_SET0_VA;
    r2.io.set0_cpu_buf = set0;
    r2.io.set0_cap = sizeof set0;

    uint32_t *ib1 = (uint32_t *)calloc((size_t)NVMTL_G2_RUNTIME_MAX_IB_DWORDS, sizeof(uint32_t));
    uint32_t *ib2 = (uint32_t *)calloc((size_t)NVMTL_G2_RUNTIME_MAX_IB_DWORDS, sizeof(uint32_t));
    CHECK(ib1 != NULL && ib2 != NULL, "W15 real dylib multipass IB buffers allocated");
    if (!ib1 || !ib2) { free(ib1); free(ib2); goto cleanup; }

    size_t n1 = 0u, n2 = 0u;
    nvmtl_g2_runtime_submit_result sr1, sr2;
    uint64_t fm1 = 0ull, fm2 = 0ull;
    hook_calls = 0;
    const int rc1 = nvmtl_g2_runtime_encode_pass_ib(r1.cap, &r1.io, ib1,
                                                    (size_t)(NVMTL_G2_RUNTIME_MAX_IB_DWORDS - 2u),
                                                    &n1, &sr1, &fm1);
    const int rc2 = nvmtl_g2_runtime_encode_pass_ib(r2.cap, &r2.io, ib2,
                                                    (size_t)(NVMTL_G2_RUNTIME_MAX_IB_DWORDS - 2u),
                                                    &n2, &sr2, &fm2);
    if (rc1 != 0) fprintf(stderr, "W15 real dylib pass1 encode failed: %s\n", nvmtl_g2_runtime_last_error());
    if (rc2 != 0) fprintf(stderr, "W15 real dylib pass2 encode failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc1 == 0 && rc2 == 0 && n1 > 64u && n2 > 64u, "W15 real dylib compiles real VS/PS -> 2 G2 pass IBs");
    CHECK(hook_calls == 0, "W15 real dylib multi-pass bypasses injectable hook");
    CHECK(sr1.draws_emitted == 1u && sr2.draws_emitted == 1u && sr2.textured == 1u &&
          sr2.set0_bytes_written == 64u,
          "W15 real dylib pass results: 2 draws, pass2 textured + 64B Set-0 T#/S#");

    /* Producer -> consumer VMID-B VA parity in the real compiled Pass 2 Set-0 T#. */
    {
        uint32_t t0 = 0u, w1 = 0u, w2 = 0u, w4 = 0u;
        memcpy(&t0, set0 + 0u, 4u);
        memcpy(&w1, set0 + 4u, 4u);
        memcpy(&w2, set0 + 8u, 4u);
        memcpy(&w4, set0 + 16u, 4u);
        CHECK(t0 == (uint32_t)((T_RT0_VA >> 8) & 0xFFFFFFFFull) &&
              ((w1 >> 20) & 0x1FFu) == NVMTL_GFX11_IMG_FMT_8_8_8_8_UNORM &&
              (((w1 >> 30) & 0x3u) | ((w2 & 0x3FFFu) << 2)) == 63u &&
              (w4 & 0x1FFFu) == 63u,
              "W15 real dylib: Pass 2 T# binds Pass 1 RT0 exact VMID-B VA (BGRA8 64x64 pitch 64px)");
    }

    /* Assemble the same-CB multi-pass IB: Pass 1 + inter-pass barrier + Pass 2. */
    const size_t combined_cap = n1 + n2 + 512u;
    uint32_t *comb = (uint32_t *)calloc(combined_cap, sizeof(uint32_t));
    CHECK(comb != NULL, "W15 real dylib combined IB allocated");
    if (comb) {
        memcpy(comb, ib1, n1 * sizeof(uint32_t));
        nvmtl_gfx11_ib mib;
        nvmtl_gfx11_ib_init(&mib, comb + n1, combined_cap - n1);
        const nvmtl_g2_status_t bst = nvmtl_g2_emit_interpass_barrier(&mib, 0, 64u, 64u);
        const size_t barr = mib.ndw;
        if (bst == NVMTL_G2_OK && barr > 0u && n1 + barr + n2 <= combined_cap) {
            memcpy(comb + n1 + barr, ib2, n2 * sizeof(uint32_t));
            const size_t total = n1 + barr + n2;
            nvmtl_g2_validate_info_t v1, v2;
            CHECK(nvmtl_g2_validate_ib_ex(ib1, n1, 0, 1, &v1) == NVMTL_G2_OK &&
                  nvmtl_g2_validate_ib_ex(ib2, n2, 0, 1, &v2) == NVMTL_G2_OK,
                  "W15 real dylib: both pass segments pass core G2 validator");
            nvmtl_g2_multipass_validate_info mvi;
            const nvmtl_g2_status_t mrc = nvmtl_g2_validate_multipass_ib(comb, total, 2u, 0, &mvi);
            if (mrc != NVMTL_G2_OK)
                fprintf(stderr, "W15 real dylib multipass validate failed: %s\n",
                        mvi.error_reason ? mvi.error_reason : "(null)");
            CHECK(mrc == NVMTL_G2_OK, "W15 real dylib combined multi-pass G2 IB validates");
            CHECK(mvi.pass_count == 2u && mvi.draw_count == 2u &&
                  mvi.interpass_barrier_count == 1u && mvi.eop_fence_count == 0u &&
                  mvi.vrs_reset_count >= 1u && mvi.db_reset_count >= 1u,
                  "W15 real dylib multipass info: 2 passes, 2 draws, 1 barrier, VRS+DB cold reset");
            /* Validator parity: wrong pass count and missing barrier invalidation are rejected. */
            nvmtl_g2_multipass_validate_info bad;
            CHECK(nvmtl_g2_validate_multipass_ib(comb, total, 3u, 0, &bad) != NVMTL_G2_OK,
                  "W15 real dylib multipass validator rejects wrong pass count");
        } else {
            CHECK(0, "W15 real dylib inter-pass barrier emit failed");
        }
        free(comb);
    }
    free(ib1);
    free(ib2);

cleanup:
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r1);
    rig_destroy(&r2);
    nvmtl_air_nir_loader_reset();
    free(vs_ll); free(ps_solid_ll); free(ps_tex_ll);
    g2_test_env_restore(&env_cache);
    g2_test_env_restore(&env_dylib);
    g2_test_env_restore(&env_gfx);
    g2_test_env_restore(&env_g2);
    printf("W15_MULTIPASS_REAL_DYLIB checks=%d failed=%d\n", g_pass - pass_before, g_fail - fail_before);
}


/* ---- Wave 10 W10-NM1: multi-pipeline / dynamic state / multi-slot / vertex descriptor tests ---------------------- */

static void vdesc_pipe_init(nvmtl_g2_runtime_pipeline *pd, uint32_t fmt, uint32_t attr1_fmt, uint32_t stride,
                            uint32_t attr1_off)
{
    memset(pd, 0, sizeof *pd);
    pd->color_attachment_count = 1u;
    pd->sample_count = 1u;
    pd->color_pixel_format[0] = fmt;
    pd->color_write_mask[0] = 0xFu;
    pd->has_vertex_descriptor = 1;
    pd->vertex_attr_count = 2u;
    pd->vertex_attrs[0].attribute_index = 0u; pd->vertex_attrs[0].buffer_index = 0u;
    pd->vertex_attrs[0].format = NVMTL_G2_MTL_VFMT_FLOAT3; pd->vertex_attrs[0].offset = 0u;
    pd->vertex_attrs[1].attribute_index = 1u; pd->vertex_attrs[1].buffer_index = 0u;
    pd->vertex_attrs[1].format = attr1_fmt; pd->vertex_attrs[1].offset = attr1_off;
    pd->vertex_layout_count = 1u;
    pd->vertex_layouts[0].present = 1u;
    pd->vertex_layouts[0].stride_bytes = stride;
    pd->vertex_layouts[0].step_function = NVMTL_G2_MTL_VSTEP_PER_VERTEX;
    pd->vertex_layouts[0].step_rate = 1u;
}

static void scene_opts_vdesc(scene_opts *o, const nvmtl_g2_runtime_pipeline *pd)
{
    scene_opts_defaults(o);
    o->with_vbo = 1;
    o->vbo_stride = 16u;
    o->vbo_size = 4096ull;
    o->set_pipe = 1;
    o->pipe = *pd;
}

static void test_multi_pipeline_state_switch(void)
{
    test_rig r;
    scene_opts o;
    nvmtl_g2_runtime_stats st;
    uint32_t v = 0u;

    rig_init(&r);
    scene_opts_defaults(&o);
    rig_begin(&r, &o);

    nvmtl_g2_viewport_t vp1 = { 0.0f, 0.0f, 32.0f, 64.0f, 0.0f, 1.0f };
    nvmtl_g2_scissor_t sc1 = { 0u, 0u, 32u, 64u };
    nvmtl_g2_runtime_capture_set_viewport(r.cap, &vp1);
    nvmtl_g2_runtime_capture_set_scissor(r.cap, &sc1);
    nvmtl_g2_runtime_capture_set_cull_mode(r.cap, NVMTL_G2_MTL_CULL_NONE);
    nvmtl_g2_runtime_draw_desc d1;
    memset(&d1, 0, sizeof d1);
    d1.mtl_prim_type = NVMTL_G2_MTL_PRIM_TRIANGLE; d1.instance_count = 1u; d1.vertex_count = 3u;
    nvmtl_g2_runtime_capture_record_draw(r.cap, &d1);

    nvmtl_g2_runtime_pipeline pdb;
    memset(&pdb, 0, sizeof pdb);
    pdb.color_attachment_count = 1u; pdb.sample_count = 1u;
    pdb.color_pixel_format[0] = o.color_fmt0; pdb.color_write_mask[0] = 0xFu;
    pdb.color_blending_enabled[0] = 1u; pdb.color_src_rgb[0] = 1u; pdb.color_dst_rgb[0] = 5u;
    pdb.color_src_alpha[0] = 1u; pdb.color_dst_alpha[0] = 5u;
    nvmtl_g2_runtime_capture_set_pipeline(r.cap, &pdb, "vs_b", "ps_b");
    nvmtl_g2_viewport_t vp2 = { 0.0f, 0.0f, 64.0f, 32.0f, 0.0f, 1.0f };
    nvmtl_g2_scissor_t sc2 = { 0u, 0u, 64u, 32u };
    nvmtl_g2_runtime_capture_set_viewport(r.cap, &vp2);
    nvmtl_g2_runtime_capture_set_scissor(r.cap, &sc2);
    nvmtl_g2_runtime_capture_set_cull_mode(r.cap, NVMTL_G2_MTL_CULL_BACK);
    nvmtl_g2_runtime_capture_set_front_facing_winding(r.cap, NVMTL_G2_MTL_WINDING_CCW);
    nvmtl_g2_runtime_draw_desc d2;
    memset(&d2, 0, sizeof d2);
    d2.mtl_prim_type = NVMTL_G2_MTL_PRIM_TRIANGLE; d2.instance_count = 1u; d2.vertex_count = 3u;
    nvmtl_g2_runtime_capture_record_draw(r.cap, &d2);

    rig_end(&r);
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "multi-pipeline failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc == 0 && r.res.draws_emitted == 2u, "multi-pipeline pass encodes 2 draws");
    CHECK(r.res.pipeline_switches == 1u && r.res.state_switches >= 1u, "pipeline/state switch counters");
    nvmtl_g2_runtime_stats_get(&st);
    CHECK(st.g2_pipeline_switches == 1ull && st.g2_state_switches >= 1ull, "telemetry switch counters");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028814_PA_SU_SC_MODE_CNTL, &v) == 0 &&
          (v & NVMTL_G2_S_028814_CULL_BACK(1u)) != 0u, "last PA_SU_SC_MODE_CNTL reflects switched cull mode");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_02843C_PA_CL_VPORT_XSCALE, &v) == 0 &&
          v == g2_test_f32_bits(32.0f), "last viewport XSCALE reflects switched viewport");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);
}

static void test_multi_slot_buffers(void)
{
    test_rig r;
    scene_opts o;
    uint32_t v = 0u;
    const uint64_t vb1 = T_VBO_VA + 0x1000ull, fb1 = T_FBO_VA + 0x1000ull;

    rig_init(&r);
    scene_opts_defaults(&o);
    rig_begin(&r, &o);
    r.mc.force_vs_nbuffers = 2;
    r.mc.force_ps_nbuffers = 2;
    nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 1u, vb1, T_VBO_VA_A + 0x1000ull, T_NATIVE_VB, 4096ull, 0ull, 16u);
    nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, 1u, fb1, T_FBO_VA_A + 0x1000ull, T_NATIVE_FB, 256ull, 0ull);
    rig_add_draws(&r, &o);
    rig_end(&r);
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "multi-slot failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc == 0, "multi-slot buffers encode");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u, NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 0u, &v) == 0 &&
          v == (uint32_t)(T_VBO_VA & 0xFFFFFFFFull), "USER_DATA_GS[0] = buffer0 lo");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u, NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 8u, &v) == 0 &&
          v == (uint32_t)(vb1 & 0xFFFFFFFFull), "USER_DATA_GS[2] = buffer1 lo");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 8u, &v) == 0 &&
          v == (uint32_t)(fb1 & 0xFFFFFFFFull), "USER_DATA_PS[2] = fragment buffer1 lo");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Wave 18B (Item 272): a bound slot outside the shader's declared n_buffers is pruned (ignored), while a
     * missing declared slot still fails closed. */
    rig_init(&r);
    scene_opts_defaults(&o);
    rig_begin(&r, &o);
    r.mc.force_vs_nbuffers = 2;
    r.mc.force_ps_nbuffers = 2;
    nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 1u, vb1, T_VBO_VA_A + 0x1000ull, T_NATIVE_VB, 4096ull, 0ull, 16u);
    nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, 1u, fb1, T_FBO_VA_A + 0x1000ull, T_NATIVE_FB, 256ull, 0ull);
    nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 2u, vb1, T_VBO_VA_A, T_NATIVE_VB, 4096ull, 0ull, 16u);
    rig_add_draws(&r, &o);
    rig_end(&r);
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == 0 && r.m.submit_calls == 1,
          "bound-but-undeclared slot 2 is pruned when declared slots 0/1 are bound");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Missing declared slot fails closed. */
    rig_init(&r);
    scene_opts_defaults(&o);
    o.with_vbo = 0;
    rig_begin(&r, &o);
    r.mc.force_vs_nbuffers = 1;
    r.mc.force_ps_nbuffers = 1;
    rig_add_draws(&r, &o);
    rig_end(&r);
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == -1 &&
          r.m.submit_calls == 0 && r.m.register_calls == 0, "missing declared VS buffer slot fails closed");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);
}

static void test_vertex_descriptor_stage_in(void)
{
    test_rig r;
    scene_opts o;
    nvmtl_g2_runtime_pipeline pd;
    uint32_t v = 0u;
    uint8_t *aux = (uint8_t *)calloc(2048u, 1u);
    if (!aux) { CHECK(0, "aux alloc"); return; }
    vdesc_pipe_init(&pd, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM, NVMTL_G2_MTL_VFMT_UCHAR4_NORMALIZED, 16u, 12u);
    scene_opts_vdesc(&o, &pd);
    rig_init(&r);
    rig_begin(&r, &o);
    r.mc.force_vs_nbuffers = 0;
    r.mc.force_vs_inputs = 2;
    r.mc.force_vs_exports = 1;
    rig_add_draws(&r, &o);
    rig_end(&r);
    r.io.aux_va = T_AUX_VA; r.io.aux_cpu_buf = aux; r.io.aux_cap = 2048u;
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "vdesc failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc == 0 && r.res.draws_emitted == 1u, "vertex descriptor stage_in encodes");
    CHECK(r.res.aux_bytes_written >= NVMTL_G2_RUNTIME_VIN_TABLE_BYTES, "vertex input table staged");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u, NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 0u, &v) == 0 &&
          v == (uint32_t)(T_ATTR_RING_VA & 0xFFFFFFFFull), "USER_DATA_GS[0] = attribute-ring V# lo");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u, NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 16u, &v) == 0 &&
          v == (uint32_t)(T_AUX_VA & 0xFFFFFFFFull), "USER_DATA_GS[4] = vertex input table lo");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u, NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 24u, &v) == 0 &&
          v == (uint32_t)(T_VBO_VA & 0xFFFFFFFFull), "USER_DATA_GS[6] = first inline V# base lo");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u, NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 40u, &v) == 0 &&
          v == (uint32_t)((T_VBO_VA + 12ull) & 0xFFFFFFFFull), "second V# base includes attribute offset");
    uint64_t e0va = 0ull, e1va = 0ull; uint32_t e0stride = 0u, e1stride = 0u, e1off = 0u;
    memcpy(&e0va, aux + 0u, 8u); memcpy(&e0stride, aux + 8u, 4u);
    memcpy(&e1va, aux + 16u, 8u); memcpy(&e1stride, aux + 24u, 4u); memcpy(&e1off, aux + 28u, 4u);
    CHECK(e0va == T_VBO_VA && e0stride == 16u && e1va == T_VBO_VA && e1stride == 16u && e1off == 12u,
          "vertex input table entries carry buffer VA / stride / attribute offset");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Unsupported format / bad stride / OOB attribute offset fail closed. */
    nvmtl_g2_runtime_pipeline badp;
    scene_opts bo;
    vdesc_pipe_init(&badp, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM, 27u /* Half4 */, 16u, 12u);
    scene_opts_vdesc(&bo, &badp);
    expect_scene_fail(&bo, NVMTL_G2_FB_UNSUPPORTED_STATE, "vertex descriptor unsupported format rejected");

    vdesc_pipe_init(&badp, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM, NVMTL_G2_MTL_VFMT_UCHAR4_NORMALIZED, 8u, 12u);
    scene_opts_vdesc(&bo, &badp);
    expect_scene_fail(&bo, NVMTL_G2_FB_UNSUPPORTED_STATE, "vertex descriptor stride too small rejected");

    vdesc_pipe_init(&badp, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM, NVMTL_G2_MTL_VFMT_UCHAR4_NORMALIZED, 16u, 20u);
    scene_opts_vdesc(&bo, &badp);
    expect_scene_fail(&bo, NVMTL_G2_FB_UNSUPPORTED_STATE, "vertex descriptor attribute offset OOB rejected");
    free(aux);
}

/* ---- Wave 11 W11-NM3: VMID-B surface backing planner, split D32F_S8, 0-buf tex PS, UChar4 stage_in, diag log ---- */

static void test_w11_surface_backing_plan(void)
{
    nvmtl_g2_surface_backing_plan p;
    const uint32_t T2D = 2u;     /* MTLTextureType2D */
    const uint32_t T2D_MS = 4u;  /* MTLTextureType2DMultisample */
    const uint32_t ALIGN_64K = 65536u;

    /* D32F 1x: 64 KiB-aligned SW_MODE=24 Z plane only. */
    CHECK(nvmtl_g2_runtime_plan_surface_backing(
              T2D, NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT, 64u, 64u, 1u, 1u, 1u, 1u, &p) == 1 &&
          p.eligible == 1 && p.is_depth == 1 && p.has_stencil == 0 &&
          p.sw_mode == 24u && p.align_bytes == ALIGN_64K &&
          p.primary_bytes >= ALIGN_64K && (p.primary_bytes % ALIGN_64K) == 0u &&
          p.secondary_bytes == 0u,
          "W11 backing plan: Depth32Float 1x eligible with 64 KiB alignment and SW_MODE=24");

    /* Wave 14C fix #1: D32F 4x fails closed (GFX11 MSAA requires tiled addrlib geometry). */
    CHECK(nvmtl_g2_runtime_plan_surface_backing(
              T2D_MS, NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT, 64u, 64u, 4u, 1u, 1u, 1u, &p) == 0 &&
          p.eligible == 0,
          "W14C backing plan: Depth32Float 4x fails closed (GFX11 tiled MSAA required)");

    /* Depth32Float_Stencil8 1x: split Z + S planes, both 64 KiB-aligned SW_MODE=24. */
    CHECK(nvmtl_g2_runtime_plan_surface_backing(
              T2D, NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8, 64u, 64u, 1u, 1u, 1u, 1u, &p) == 1 &&
          p.eligible == 1 && p.is_depth == 1 && p.has_stencil == 1 &&
          p.sw_mode == 24u && p.align_bytes == ALIGN_64K &&
          p.primary_bytes >= ALIGN_64K && (p.primary_bytes % ALIGN_64K) == 0u &&
          p.secondary_bytes >= ALIGN_64K && (p.secondary_bytes % ALIGN_64K) == 0u,
          "W11 backing plan: Depth32Float_Stencil8 1x yields split 64 KiB Z + S planes");

    /* Depth32Float_Stencil8 4x: unsupported -> fail-closed. */
    CHECK(nvmtl_g2_runtime_plan_surface_backing(
              T2D_MS, NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8, 64u, 64u, 4u, 1u, 1u, 1u, &p) == 0 &&
          p.eligible == 0,
          "W11 backing plan: Depth32Float_Stencil8 4x fails closed");

    /* Wave 14: Depth16Unorm 1x is eligible (Z_16, SW_64KB_Z_X, 64 KiB aligned); 4x and others fail closed. */
    CHECK(nvmtl_g2_runtime_plan_surface_backing(
              T2D, NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH16_UNORM, 64u, 64u, 1u, 1u, 1u, 1u, &p) == 1 &&
          p.eligible == 1 && p.is_depth == 1 && p.has_stencil == 0 &&
          p.sw_mode == 24u && p.align_bytes == ALIGN_64K &&
          p.primary_bytes >= ALIGN_64K && (p.primary_bytes % ALIGN_64K) == 0u,
          "W14 backing plan: Depth16Unorm 1x eligible (Z_16 SW_64KB_Z_X 64 KiB)");
    CHECK(nvmtl_g2_runtime_plan_surface_backing(
              T2D_MS, NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH16_UNORM, 64u, 64u, 4u, 1u, 1u, 1u, &p) == 0 &&
          p.eligible == 0, "W14 backing plan: Depth16Unorm 4x fails closed");
    CHECK(nvmtl_g2_runtime_plan_surface_backing(
              T2D, 255u /* Depth24Unorm_Stencil8 */, 64u, 64u, 1u, 1u, 1u, 1u, &p) == 0 &&
          p.eligible == 0,
          "W11 backing plan: Depth24_Stencil8 fails closed");
    CHECK(nvmtl_g2_runtime_plan_surface_backing(
              T2D, NVMTL_G2_MTL_PIXEL_FORMAT_STENCIL8, 64u, 64u, 1u, 1u, 1u, 1u, &p) == 0 &&
          p.eligible == 0,
          "W11 backing plan: Stencil8 standalone fails closed");

    /* Wave 14C fix #1: 4x MSAA color formats fail closed (no linear sample-plane backing). */
    static const uint32_t msaa_fmts[5] = {
        NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM,
        NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM_SRGB,
        NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM,
        NVMTL_G2_MTL_PIXEL_FORMAT_RGBA16_FLOAT,
        NVMTL_G2_MTL_PIXEL_FORMAT_RGBA32_FLOAT,
    };
    for (size_t i = 0; i < 5u; i++) {
        CHECK(nvmtl_g2_runtime_plan_surface_backing(
                  T2D_MS, msaa_fmts[i], 64u, 64u, 4u, 1u, 1u, 1u, &p) == 0 &&
              p.eligible == 0,
              "W14C backing plan: 4x MSAA color fails closed (GFX11 tiled MSAA required)");
    }

    /* Wave 16 W16-NM2 (I-2): supported 1x color formats produce linear VMID-B plans. */
    static const uint32_t color_fmts[8] = {
        NVMTL_G2_MTL_PIXEL_FORMAT_R8_UNORM,
        NVMTL_G2_MTL_PIXEL_FORMAT_RG8_UNORM,
        NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM,
        NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM_SRGB,
        NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM,
        NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB,
        NVMTL_G2_MTL_PIXEL_FORMAT_RGBA16_FLOAT,
        NVMTL_G2_MTL_PIXEL_FORMAT_RGBA32_FLOAT,
    };
    for (size_t i = 0; i < 8u; i++) {
        const uint32_t bpp = color_bpp_for_fmt(color_fmts[i]);
        const uint32_t pitch = (100u * bpp + 255u) & ~255u;
        CHECK(nvmtl_g2_runtime_plan_surface_backing(
                  T2D, color_fmts[i], 100u, 64u, 1u, 1u, 1u, 1u, &p) == 1 &&
              p.eligible == 1 && p.is_depth == 0 && p.has_stencil == 0 &&
              p.align_bytes == 256u && p.sw_mode == 0u &&
              p.pitch_bytes == pitch && p.primary_bytes == (uint64_t)pitch * 64ull &&
              p.secondary_bytes == 0ull,
              "W16 I-2 backing plan: 1x color format eligible linear VMID-B plan");
    }
    CHECK(nvmtl_g2_runtime_plan_surface_backing(
              T2D, NVMTL_G2_MTL_PIXEL_FORMAT_RGBA32_FLOAT, 4096u, 4096u, 1u, 1u, 1u, 1u, &p) == 0 && p.eligible == 0,
          "W16 I-2 backing plan: 1x color >64 MiB fails closed");
    /* 2x/8x MSAA, mipmapped, array, depth>1 fail closed. */
    CHECK(nvmtl_g2_runtime_plan_surface_backing(
              T2D_MS, NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM, 64u, 64u, 2u, 1u, 1u, 1u, &p) == 0 && p.eligible == 0,
          "W11 backing plan: 2x MSAA fails closed");
    CHECK(nvmtl_g2_runtime_plan_surface_backing(
              T2D, NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT, 64u, 64u, 1u, 1u, 2u, 1u, &p) == 0 && p.eligible == 0,
          "W11 backing plan: mip_levels > 1 fails closed");
    CHECK(nvmtl_g2_runtime_plan_surface_backing(
              T2D, NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT, 64u, 64u, 1u, 2u, 1u, 1u, &p) == 0 && p.eligible == 0,
          "W11 backing plan: array_length > 1 fails closed");
    CHECK(nvmtl_g2_runtime_plan_surface_backing(
              T2D_MS, NVMTL_G2_MTL_PIXEL_FORMAT_RGBA32_FLOAT, 4096u, 4096u, 4u, 1u, 1u, 1u, &p) == 0 && p.eligible == 0,
          "W11 backing plan: oversized allocation (>64 MiB) fails closed");
}

static void test_w11_split_d32f_s8_encode(void)
{
    test_rig r;
    scene_opts o;
    uint32_t v = 0u;
    nvmtl_g2_runtime_depth_attachment da;

    /* Split DEPTH32_FLOAT_STENCIL8 (two distinct 64 KiB-aligned Z & S planes) + 2-MRT encodes cleanly. */
    scene_opts_defaults(&o);
    o.n_color = 2u;
    o.color_fmt0 = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
    o.color_fmt1 = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
    o.depth_mode = 2; /* sets pass_info has_depth=1, has_stencil=1 */
    o.depth_load_clear = 1;
    o.depth_stencil_load_clear = 1;
    rig_init(&r);
    rig_begin(&r, &o);

    /* Override depth attachment to combined Metal DEPTH32_FLOAT_STENCIL8 format with split Z + S planes. */
    fill_depth_att(&da, 2, 64u, 64u);
    da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8;
    da.stencil_format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8;
    da.stencil_separate = 1;
    da.load_action = NVMTL_G2_MTL_LOAD_CLEAR;
    da.stencil_load_action = NVMTL_G2_MTL_LOAD_CLEAR;
    nvmtl_g2_runtime_capture_set_depth_attachment(r.cap, &da);

    nvmtl_g2_runtime_depth_stencil ds;
    memset(&ds, 0, sizeof ds);
    ds.depth_compare_function = NVMTL_G2_CMP_ALWAYS;
    ds.depth_write_enable = 0u;
    ds.stencil_active = 1u;
    ds.backface_stencil_enable = 1u;
    ds.front_compare = NVMTL_G2_CMP_EQUAL;
    ds.front_fail = NVMTL_G2_STENCIL_OP_KEEP;
    ds.front_depth_fail = NVMTL_G2_STENCIL_OP_KEEP;
    ds.front_pass = NVMTL_G2_STENCIL_OP_REPLACE;
    ds.front_read_mask = 0xFFu;
    ds.front_write_mask = 0xFFu;
    ds.back_compare = NVMTL_G2_CMP_EQUAL;
    ds.back_fail = NVMTL_G2_STENCIL_OP_KEEP;
    ds.back_depth_fail = NVMTL_G2_STENCIL_OP_KEEP;
    ds.back_pass = NVMTL_G2_STENCIL_OP_REPLACE;
    ds.back_read_mask = 0xFFu;
    ds.back_write_mask = 0xFFu;
    nvmtl_g2_runtime_capture_set_depth_stencil(r.cap, &ds);
    nvmtl_g2_runtime_capture_set_stencil_reference(r.cap, 1u, 1u);
    rig_add_draws(&r, &o);
    rig_end(&r);
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "W11 split D32F_S8 encode failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc == 0 && r.res.draws_emitted == 1u && r.res.mrt_draws == 1u && r.res.depth_stencil_draws == 1u,
          "W11 split DEPTH32_FLOAT_STENCIL8 + MRT2 encodes & submits");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_028048_DB_Z_READ_BASE, &v) == 0 &&
          v == (uint32_t)(T_D32F_VA >> 8), "W11 split D32F_S8 programs DB_Z_READ_BASE");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_02804C_DB_STENCIL_READ_BASE, &v) == 0 &&
          v == (uint32_t)(T_S8_VA >> 8), "W11 split D32F_S8 programs distinct DB_STENCIL_READ_BASE");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Aliased Z == S VA on split DEPTH32_FLOAT_STENCIL8 MUST fail closed. */
    rig_init(&r);
    rig_begin(&r, &o);
    da.stencil_gpu_va = T_D32F_VA;
    da.stencil_native_buf_va = T_D32F_VA;
    nvmtl_g2_runtime_capture_set_depth_attachment(r.cap, &da);
    rig_add_draws(&r, &o);
    rig_end(&r);
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == -1 && r.m.submit_calls == 0,
          "W11 aliased Z==S VA on DEPTH32_FLOAT_STENCIL8 fails closed");
    expect_stats_fail(NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR,
                      "W11 aliased Z==S VA attributes depth_unaligned_or_linear");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);
}

static void test_w11_zero_buf_tex_ps_and_uchar4_stage_in(void)
{
    /* 1. 0-buffer textured PS (n_buffers=0, desc_table_sgpr_offset=0, user_sgprs=2) encodes cleanly. */
    {
        uint8_t set0[64];
        memset(set0, 0, sizeof set0);
        test_rig r;
        scene_opts o;
        scene_opts_defaults(&o);
        o.with_fbo = 0;
        rig_init(&r);
        rig_begin(&r, &o);
        r.mc.force_ps_nbuffers = 0;
        r.mc.force_ps_textures = 1;
        nvmtl_g1_surface_desc tex;
        memset(&tex, 0, sizeof tex);
        tex.surface_id = 17u;
        tex.vmid_b_va = 0xFFFF800000400000ull;
        tex.vmid_a_va = 0x000100400000ull;
        tex.width = 64u; tex.height = 64u;
        tex.row_pitch_bytes = 256u; tex.alloc_bytes = 16384ull;
        tex.mip_count = 1u; tex.array_length = 1u; tex.sample_count = 1u;
        tex.format = NVMTL_G1_FMT_RGBA8_UNORM;
        tex.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
        tex.tex_type = NVMTL_G1_TEX_2D;
        tex.last_owner = NVMTL_G1_OWNER_NATIVE;
        nvmtl_g2_runtime_capture_set_frag_texture(r.cap, 0u, &tex);
        nvmtl_g1_sampler_desc samp;
        memset(&samp, 0, sizeof samp);
        samp.min_filter = NVMTL_G1_FILTER_LINEAR;
        samp.mag_filter = NVMTL_G1_FILTER_LINEAR;
        samp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
        samp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
        samp.max_anisotropy = 1u;
        nvmtl_g2_runtime_capture_set_frag_sampler(r.cap, 0u, &samp);
        rig_add_draws(&r, &o);
        rig_end(&r);
        r.io.set0_va = T_SET0_VA;
        r.io.set0_cpu_buf = set0;
        r.io.set0_cap = sizeof set0;
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (rc != 0) fprintf(stderr, "W11 0-buf tex PS failed: %s\n", nvmtl_g2_runtime_last_error());
        uint32_t v0 = 0u, v1 = 0u;
        CHECK(rc == 0 && r.res.textured == 1u && r.res.set0_bytes_written == 64u,
              "W11 0-buffer textured PS encodes cleanly");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                               NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0, &v0) == 0 &&
              v0 == (uint32_t)(T_SET0_VA & 0xFFFFFFFFull) &&
              test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                               NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 4u, &v1) == 0 &&
              v1 == (uint32_t)(T_SET0_VA >> 32),
              "W11 0-buffer textured PS binds Set-0 table at USER_DATA_PS[0:1]");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 2. stage_in VS with MTLVertexFormatUChar4 (3 -> GFX11 FMT_8_8_8_8_UINT=46) and non-classic dw[0]. */
    {
        test_rig r;
        scene_opts o;
        nvmtl_g2_runtime_pipeline pd;
        uint32_t v = 0u;
        uint8_t *aux = (uint8_t *)calloc(2048u, 1u);
        if (!aux) { CHECK(0, "aux alloc"); return; }
        vdesc_pipe_init(&pd, NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM, NVMTL_G2_MTL_VFMT_UCHAR4, 16u, 12u);
        scene_opts_vdesc(&o, &pd);
        o.color_fmt0 = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
        rig_init(&r);
        rig_begin(&r, &o);
        r.mc.force_vs_nbuffers = 0;
        r.mc.force_vs_inputs = 2;
        r.mc.force_vs_exports = 3;
        r.mc.force_vs_dw0 = 0xBFB50003u; /* real g2_stage_in_vs s_sendmsg prefix */
        rig_add_draws(&r, &o);
        rig_end(&r);
        r.io.aux_va = T_AUX_VA; r.io.aux_cpu_buf = aux; r.io.aux_cap = 2048u;
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (rc != 0) fprintf(stderr, "W11 UChar4 stage_in failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(rc == 0 && r.res.draws_emitted == 1u, "W11 UChar4 stage_in VS encodes with dw0=0xBFB50003");
        /* Inline V# #1 word 3 is at USER_DATA_GS[13] (offset +52 bytes): bits [18:12] = FMT_8_8_8_8_UINT (46). */
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                               NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 52u, &v) == 0 &&
              ((v >> 12) & 0x7Fu) == NVMTL_G2_V_008F0C_FMT_8_8_8_8_UINT,
              "W11 UChar4 inline V# word3 encodes GFX11 FMT_8_8_8_8_UINT (46)");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
        free(aux);
    }
}

typedef struct {
    int count;
    char last[512];
} w11_log_capture;

static void w11_test_log_cb(const char *msg, void *ctx)
{
    w11_log_capture *lc = (w11_log_capture *)ctx;
    if (!lc || !msg) return;
    lc->count++;
    snprintf(lc->last, sizeof lc->last, "%s", msg);
}

static void test_w11_diagnostic_logging_and_errors(void)
{
    /* Exact "1" opt-in check (default OFF). */
    CHECK(nvmtl_g2_runtime_log_selected("1") == 1 &&
          nvmtl_g2_runtime_log_selected("0") == 0 &&
          nvmtl_g2_runtime_log_selected("yes") == 0 &&
          nvmtl_g2_runtime_log_selected(" 1") == 0 &&
          nvmtl_g2_runtime_log_selected(NULL) == 0,
          "W11 log gate accepts exact \"1\" only");

    g2_test_env env_log;
    g2_test_env_save(&env_log, NVMTL_G2_ENV_LOG);
    unsetenv(NVMTL_G2_ENV_LOG);
    CHECK(nvmtl_g2_runtime_log_enabled() == 0, "W11 log default OFF when env unset");
    setenv(NVMTL_G2_ENV_LOG, "1", 1);
    CHECK(nvmtl_g2_runtime_log_enabled() == 1, "W11 log enabled when NVMTL_RENDER_G2_LOG=1");
    unsetenv(NVMTL_G2_ENV_LOG);

    /* Hook captures structured refusal line on compile reject without needing stderr noise. */
    w11_log_capture lc;
    memset(&lc, 0, sizeof lc);
    nvmtl_g2_runtime_set_log_hook(w11_test_log_cb, &lc);

    test_rig r;
    scene_opts o;
    scene_opts_defaults(&o);
    rig_init(&r);
    rig_build_scene(&r, &o);
    r.mc.bad_ps_isa = 1;
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == -1 && r.m.submit_calls == 0,
          "W11 diag log: bad PS ISA fails closed");
    expect_stats_fail(NVMTL_G2_FB_SHADER_COMPILE_REJECT,
                      "W11 diag log: bad PS ISA attributes shader_compile_reject");
    CHECK(lc.count >= 1 &&
          strstr(lc.last, "nvmtl-g2: refuse mask=0x") != NULL &&
          strstr(lc.last, "PS Graphics ABI v2 compile rejected") != NULL,
          "W11 diag log hook receives exact refusal mask and PS compile error");
    CHECK(strstr(nvmtl_g2_runtime_last_error(), "PS Graphics ABI v2 compile rejected") != NULL,
          "W11 last_error carries PS compile reject reason");

    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    nvmtl_g2_runtime_set_log_hook(NULL, NULL);
    rig_destroy(&r);
    g2_test_env_restore(&env_log);
}

/* ---- Wave 13 W13-NM1: Full multi-draw G2 depth/stencil scene regressions ---------------------------------------- */

/* Collect every context-register write of `reg` in emission order (including multi-register packets). */
static uint32_t test_ib_collect_ctx_reg(const uint32_t *ib, size_t ndw, uint32_t reg, uint32_t *out, uint32_t max)
{
    uint32_t n = 0u;
    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (payload > ndw - pos - 1u) break;
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG && payload >= 2u) {
            const uint32_t base = NVMTL_GFX11_CONTEXT_REG_BASE + (ib[pos + 1u] & 0xFFFFu) * 4u;
            for (uint32_t i = 0u; i < payload - 1u; i++) {
                if (base + i * 4u == reg && n < max) out[n++] = ib[pos + 2u + i];
            }
        }
        pos += 1u + (size_t)payload;
    }
    return n;
}

static void test_w13_add_draw(nvmtl_g2_runtime_capture *cap)
{
    nvmtl_g2_runtime_draw_desc dd;
    memset(&dd, 0, sizeof dd);
    dd.mtl_prim_type = NVMTL_G2_MTL_PRIM_TRIANGLE;
    dd.mtl_index_type = NVMTL_G2_MTL_INDEX_UINT16;
    dd.instance_count = 1u;
    dd.vertex_count = 6u;
    nvmtl_g2_runtime_capture_record_draw(cap, &dd);
}

static void test_w13_ds_defaults(nvmtl_g2_runtime_depth_stencil *ds)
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

static void test_w13_common_pass_setup(nvmtl_g2_runtime_capture *cap, uint32_t n_color, int has_stencil)
{
    nvmtl_g2_runtime_capture_set_pass_info(cap, n_color, 1, has_stencil, 0, 64u, 64u, 1u, 0, 0);
    for (uint32_t i = 0u; i < n_color; i++) {
        nvmtl_g2_runtime_color_attachment ca;
        const uint64_t va = (i == 0u) ? T_RT0_VA : T_RT1_VA;
        const uint64_t va_a = (i == 0u) ? T_RT0_VA_A : (T_RT0_VA_A + 0x40000ull);
        fill_color_att(&ca, va, va_a, NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM, 64u, 64u, 256u);
        nvmtl_g2_runtime_capture_set_color_attachment(cap, i, &ca);
    }
    nvmtl_g2_viewport_t vp = { 0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f };
    nvmtl_g2_scissor_t sc = { 0u, 0u, 64u, 64u };
    nvmtl_g2_runtime_capture_set_viewport(cap, &vp);
    nvmtl_g2_runtime_capture_set_scissor(cap, &sc);
    nvmtl_g2_runtime_capture_set_cull_mode(cap, NVMTL_G2_MTL_CULL_NONE);
    nvmtl_g2_runtime_capture_set_front_facing_winding(cap, NVMTL_G2_MTL_WINDING_CCW);
    nvmtl_g2_runtime_capture_set_vertex_buffer(cap, 0u, T_VBO_VA, T_VBO_VA_A, T_NATIVE_VB, 4096ull, 0ull, 48u);
    nvmtl_g2_runtime_capture_set_fragment_buffer(cap, 0u, T_FBO_VA, T_FBO_VA_A, T_NATIVE_FB, 256ull, 0ull);
}

static void test_wave13_g2_depth_stencil_scenes(void)
{
    /* Pin every GFX11 register offset used by the depth/stencil path against Mesa amdgfxregs.h (gfx11). */
    CHECK(NVMTL_R_028000_DB_RENDER_CONTROL == 0x028000u &&
          NVMTL_G2_R_028008_DB_DEPTH_VIEW == 0x028008u &&
          NVMTL_R_02800C_DB_RENDER_OVERRIDE == 0x02800Cu &&
          NVMTL_R_028010_DB_RENDER_OVERRIDE2 == 0x028010u &&
          NVMTL_G2_R_028014_DB_HTILE_DATA_BASE == 0x028014u &&
          NVMTL_G2_R_02801C_DB_DEPTH_SIZE_XY == 0x02801Cu &&
          NVMTL_G2_R_028028_DB_STENCIL_CLEAR == 0x028028u &&
          NVMTL_G2_R_02802C_DB_DEPTH_CLEAR == 0x02802Cu &&
          NVMTL_R_028040_DB_Z_INFO == 0x028040u &&
          NVMTL_R_028044_DB_STENCIL_INFO == 0x028044u &&
          NVMTL_G2_R_028048_DB_Z_READ_BASE == 0x028048u &&
          NVMTL_G2_R_02804C_DB_STENCIL_READ_BASE == 0x02804Cu &&
          NVMTL_G2_R_028050_DB_Z_WRITE_BASE == 0x028050u &&
          NVMTL_G2_R_028054_DB_STENCIL_WRITE_BASE == 0x028054u &&
          NVMTL_G2_R_028068_DB_Z_READ_BASE_HI == 0x028068u &&
          NVMTL_G2_R_02806C_DB_STENCIL_READ_BASE_HI == 0x02806Cu &&
          NVMTL_G2_R_028070_DB_Z_WRITE_BASE_HI == 0x028070u &&
          NVMTL_G2_R_028074_DB_STENCIL_WRITE_BASE_HI == 0x028074u &&
          NVMTL_G2_R_028078_DB_HTILE_DATA_BASE_HI == 0x028078u &&
          NVMTL_G2_R_028ABC_DB_HTILE_SURFACE == 0x028ABCu &&
          NVMTL_R_028800_DB_DEPTH_CONTROL == 0x028800u &&
          NVMTL_R_02880C_DB_SHADER_CONTROL == 0x02880Cu &&
          NVMTL_R_02842C_DB_STENCIL_CONTROL == 0x02842Cu &&
          NVMTL_G2_R_028430_DB_STENCILREFMASK == 0x028430u &&
          NVMTL_G2_R_028434_DB_STENCILREFMASK_BF == 0x028434u &&
          NVMTL_R_028810_PA_CL_CLIP_CNTL == 0x028810u &&
          NVMTL_R_028814_PA_SU_SC_MODE_CNTL == 0x028814u &&
          NVMTL_R_028818_PA_CL_VTE_CNTL == 0x028818u &&
          NVMTL_R_0282D0_PA_SC_VPORT_ZMIN_0 == 0x0282D0u &&
          NVMTL_R_0282D4_PA_SC_VPORT_ZMAX_0 == 0x0282D4u &&
          NVMTL_R_02843C_PA_CL_VPORT_XSCALE == 0x02843Cu &&
          NVMTL_R_02844C_PA_CL_VPORT_ZSCALE == 0x02844Cu &&
          NVMTL_R_028450_PA_CL_VPORT_ZOFFSET == 0x028450u &&
          NVMTL_R_028A48_PA_SC_MODE_CNTL_0 == 0x028A48u &&
          NVMTL_R_028710_SPI_SHADER_Z_FORMAT == 0x028710u,
          "W13 GFX11 DB/PA register offsets match Mesa amdgfxregs.h (gfx11)");

    /* ---- Scene A: depth_d32f_overlap (3 draws, D32F clear=1.0, Less + write) -------------------------------- */
    {
        test_rig r;
        uint32_t v = 0u, seq[8];
        nvmtl_g2_runtime_depth_stencil ds;

        rig_init(&r);
        configure_active();
        r.cap = nvmtl_g2_runtime_capture_create();
        CHECK(r.cap != NULL, "W13 depth scene capture allocates");
        test_w13_common_pass_setup(r.cap, 1u, 0);

        nvmtl_g2_runtime_depth_attachment da;
        fill_depth_att(&da, 1, 64u, 64u);
        da.z_native_buf_size = 65536ull; /* 64x64 D32F SW_64KB_Z_X backing (128x128x4) */
        da.load_action = NVMTL_G2_MTL_LOAD_CLEAR;
        da.clear_depth = 1.0f;
        nvmtl_g2_runtime_capture_set_depth_attachment(r.cap, &da);

        nvmtl_g2_runtime_pipeline pd;
        memset(&pd, 0, sizeof pd);
        pd.color_attachment_count = 1u;
        pd.sample_count = 1u;
        pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
        pd.color_write_mask[0] = 0xFu;
        nvmtl_g2_runtime_capture_set_pipeline(r.cap, &pd, "vs_air", "ps_air");

        test_w13_ds_defaults(&ds);
        ds.depth_compare_function = NVMTL_G2_MTL_CMP_LESS;
        ds.depth_write_enable = 1u;
        nvmtl_g2_runtime_capture_set_depth_stencil(r.cap, &ds);
        test_w13_add_draw(r.cap);
        test_w13_add_draw(r.cap);
        test_w13_add_draw(r.cap);
        nvmtl_g2_runtime_capture_end(r.cap);
        rig_fill_io(&r);
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();

        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (rc != 0) fprintf(stderr, "W13 depth scene failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(rc == 0 && r.m.submit_calls == 1 && r.res.draws_emitted == 3u &&
              r.res.depth_stencil_draws == 3u && r.res.clear_emitted == 1u,
              "W13 depth_d32f_overlap: 3-draw D32F clear pass encodes and submits");

        /* The host Z fill must run and the DB must stay in normal-render mode (clear bits 0). */
        CHECK(r.m.fill_calls == 1 && r.m.last_fill_buf == T_NATIVE_DEPTH &&
              r.m.last_fill_bytes == 65536ull && r.m.last_fill_elem == 4u &&
              r.m.last_fill_pattern == test_f32(1.0f) && r.m.last_fill_offset == 0ull,
              "W13 depth_d32f_overlap: Z plane filled with clearDepth=1.0 over the full 64 KiB backing");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u,
                               NVMTL_R_028000_DB_RENDER_CONTROL, &v) == 0 &&
              v == NVMTL_G2_DB_RENDER_CONTROL_HTILE_OFF && v == 0x60u &&
              (v & (NVMTL_G2_S_028000_DEPTH_CLEAR_ENABLE(1u) |
                    NVMTL_G2_S_028000_STENCIL_CLEAR_ENABLE(1u))) == 0u,
              "W13 depth_d32f_overlap: DB_RENDER_CONTROL=0x60 (DEPTH_CLEAR_ENABLE=0, normal Z test)");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028040_DB_Z_INFO, &v) == 0 &&
              v == 0x00100183u,
              "W13 depth_d32f_overlap: DB_Z_INFO=0x00100183 (Z_32_FLOAT, SW_64KB_Z_X=24, ITERATE_256)");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028044_DB_STENCIL_INFO, &v) == 0 &&
              v == 0x00100000u,
              "W13 depth_d32f_overlap: DB_STENCIL_INFO=0x00100000 (INVALID, HTILE off => TILE_STENCIL_DISABLE=0)");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_028048_DB_Z_READ_BASE, &v) == 0 &&
              v == (uint32_t)(T_D32F_VA >> 8), "W13 depth_d32f_overlap: DB_Z_READ_BASE");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_028050_DB_Z_WRITE_BASE, &v) == 0 &&
              v == (uint32_t)(T_D32F_VA >> 8), "W13 depth_d32f_overlap: DB_Z_WRITE_BASE");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_028068_DB_Z_READ_BASE_HI, &v) == 0 &&
              v == NVMTL_G2_S_028068_BASE_HI(0x80u) &&
              test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_028070_DB_Z_WRITE_BASE_HI, &v) == 0 &&
              v == NVMTL_G2_S_028068_BASE_HI(0x80u),
              "W13 depth_d32f_overlap: DB_Z_*_BASE_HI = VA[47:40]");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_02801C_DB_DEPTH_SIZE_XY, &v) == 0 &&
              v == (NVMTL_G2_S_02801C_X_MAX(63u) | NVMTL_G2_S_02801C_Y_MAX(63u)),
              "W13 depth_d32f_overlap: DB_DEPTH_SIZE_XY = 63,63");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_02802C_DB_DEPTH_CLEAR, &v) == 0 &&
              v == test_f32(1.0f), "W13 depth_d32f_overlap: DB_DEPTH_CLEAR = 1.0f");
        /* [0] = cold-state preamble disable, [1] = pass depth state. */
        CHECK(test_ib_collect_ctx_reg(r.m.last_ib, r.m.last_ib_dwords,
                                      NVMTL_R_028800_DB_DEPTH_CONTROL, seq, 8u) == 2u &&
              seq[0] == 0x00000000u &&
              seq[1] == (NVMTL_G2_S_028800_Z_ENABLE(1u) | NVMTL_G2_S_028800_Z_WRITE_ENABLE(1u) |
                         NVMTL_G2_S_028800_ZFUNC(1u)) && seq[1] == 0x16u,
              "W13 depth_d32f_overlap: DB_DEPTH_CONTROL=0x16 (Z_ENABLE, Z_WRITE, ZFUNC=LESS)");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_02842C_DB_STENCIL_CONTROL, &v) == 0 &&
              v == 0u, "W13 depth_d32f_overlap: DB_STENCIL_CONTROL=0 (stencil disabled)");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028A48_PA_SC_MODE_CNTL_0, &v) == 0 &&
              v == NVMTL_EXT_PA_SC_MODE_CNTL_0_1X && v == 0x22u,
              "W13 depth_d32f_overlap: PA_SC_MODE_CNTL_0=0x22 (ALT_RBS | VPORT_SCISSOR)");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_02844C_PA_CL_VPORT_ZSCALE, &v) == 0 &&
              v == test_f32(1.0f) &&
              test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028450_PA_CL_VPORT_ZOFFSET, &v) == 0 &&
              v == test_f32(0.0f) &&
              test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_0282D0_PA_SC_VPORT_ZMIN_0, &v) == 0 &&
              v == test_f32(0.0f) &&
              test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_0282D4_PA_SC_VPORT_ZMAX_0, &v) == 0 &&
              v == test_f32(1.0f),
              "W13 depth_d32f_overlap: viewport Z transform [0,1] (ZSCALE=1, ZOFFSET=0, ZMIN=0, ZMAX=1)");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028810_PA_CL_CLIP_CNTL, &v) == 0 &&
              v == (NVMTL_G2_S_028810_DX_CLIP_SPACE_DEF(1u) |
                    NVMTL_G2_S_028810_DX_LINEAR_ATTR_CLIP_ENA(1u)) && v == 0x01080000u,
              "W13 depth_d32f_overlap: PA_CL_CLIP_CNTL DX [0,1] clip space, near/far clip enabled");
        CHECK(test_ib_count_op(r.m.last_ib, r.m.last_ib_dwords, NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) == 3u,
              "W13 depth_d32f_overlap: 3 DRAW_INDEX_AUTO packets");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* ---- Scene B: stencil_mrt (2 MRT, D32F_S8 clear, bg / mask Replace / Equal test) ----------------------- */
    {
        test_rig r;
        uint32_t v = 0u, seq[8];
        nvmtl_g2_runtime_depth_stencil ds;

        rig_init(&r);
        configure_active();
        r.mc.force_mrt2 = 1;
        r.cap = nvmtl_g2_runtime_capture_create();
        CHECK(r.cap != NULL, "W13 stencil scene capture allocates");
        test_w13_common_pass_setup(r.cap, 2u, 1);

        nvmtl_g2_runtime_depth_attachment da;
        memset(&da, 0, sizeof da);
        da.present = 1;
        da.z_gpu_va = T_D32F_VA;
        da.z_native_buf = T_NATIVE_DEPTH;
        da.z_native_buf_va = T_D32F_VA;
        da.z_native_buf_size = 65536ull;
        da.stencil_gpu_va = T_S8_VA;
        da.stencil_native_buf = (void *)(uintptr_t)0x55555556u;
        da.stencil_native_buf_va = T_S8_VA;
        da.stencil_native_buf_size = 65536ull;
        da.stencil_separate = 1;
        da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8;
        da.stencil_format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8;
        da.width = 64u;
        da.height = 64u;
        da.sample_count = 1u;
        da.load_action = NVMTL_G2_MTL_LOAD_CLEAR;
        da.store_action = NVMTL_G2_MTL_STORE_DONT_CARE;
        da.stencil_load_action = NVMTL_G2_MTL_LOAD_CLEAR;
        da.stencil_store_action = NVMTL_G2_MTL_STORE_DONT_CARE;
        da.clear_depth = 1.0f;
        da.clear_stencil = 0u;
        nvmtl_g2_runtime_capture_set_depth_attachment(r.cap, &da);

        nvmtl_g2_runtime_pipeline pd;
        memset(&pd, 0, sizeof pd);
        pd.color_attachment_count = 2u;
        pd.sample_count = 1u;
        pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
        pd.color_pixel_format[1] = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
        pd.color_write_mask[0] = 0xFu;
        pd.color_write_mask[1] = 0xFu;
        nvmtl_g2_runtime_capture_set_pipeline(r.cap, &pd, "vs_air", "ps_air");

        /* Draw 0: background (Always, no depth write, stencil off). */
        test_w13_ds_defaults(&ds);
        nvmtl_g2_runtime_capture_set_depth_stencil(r.cap, &ds);
        test_w13_add_draw(r.cap);

        /* Draw 1: stencil mask (Always, pass Replace, ref=1, read/write masks 0xFF). */
        test_w13_ds_defaults(&ds);
        ds.stencil_active = 1u;
        ds.front_compare = NVMTL_G2_MTL_CMP_ALWAYS;
        ds.back_compare = NVMTL_G2_MTL_CMP_ALWAYS;
        ds.front_fail = NVMTL_G2_MTL_STENCIL_KEEP;
        ds.front_depth_fail = NVMTL_G2_MTL_STENCIL_KEEP;
        ds.front_pass = NVMTL_G2_MTL_STENCIL_REPLACE;
        ds.back_fail = NVMTL_G2_MTL_STENCIL_KEEP;
        ds.back_depth_fail = NVMTL_G2_MTL_STENCIL_KEEP;
        ds.back_pass = NVMTL_G2_MTL_STENCIL_REPLACE;
        ds.front_read_mask = 0xFFu;
        ds.front_write_mask = 0xFFu;
        ds.back_read_mask = 0xFFu;
        ds.back_write_mask = 0xFFu;
        nvmtl_g2_runtime_capture_set_depth_stencil(r.cap, &ds);
        nvmtl_g2_runtime_capture_set_stencil_reference(r.cap, 1u, 1u);
        test_w13_add_draw(r.cap);

        /* Draw 2: masked test (Equal ref=1, Keep, write mask 0). */
        test_w13_ds_defaults(&ds);
        ds.stencil_active = 1u;
        ds.front_compare = NVMTL_G2_MTL_CMP_EQUAL;
        ds.back_compare = NVMTL_G2_MTL_CMP_EQUAL;
        ds.front_fail = NVMTL_G2_MTL_STENCIL_KEEP;
        ds.front_depth_fail = NVMTL_G2_MTL_STENCIL_KEEP;
        ds.front_pass = NVMTL_G2_MTL_STENCIL_KEEP;
        ds.back_fail = NVMTL_G2_MTL_STENCIL_KEEP;
        ds.back_depth_fail = NVMTL_G2_MTL_STENCIL_KEEP;
        ds.back_pass = NVMTL_G2_MTL_STENCIL_KEEP;
        ds.front_read_mask = 0xFFu;
        ds.front_write_mask = 0x00u;
        ds.back_read_mask = 0xFFu;
        ds.back_write_mask = 0x00u;
        nvmtl_g2_runtime_capture_set_depth_stencil(r.cap, &ds);
        nvmtl_g2_runtime_capture_set_stencil_reference(r.cap, 1u, 1u);
        test_w13_add_draw(r.cap);
        nvmtl_g2_runtime_capture_end(r.cap);
        rig_fill_io(&r);
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();

        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (rc != 0) fprintf(stderr, "W13 stencil scene failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(rc == 0 && r.m.submit_calls == 1 && r.res.draws_emitted == 3u &&
              r.res.depth_stencil_draws == 3u && r.res.mrt_draws == 3u,
              "W13 stencil_mrt: 3-draw MRT2 + split D32F_S8 clear pass encodes and submits");

        /* Both planes are filled on the host: Z with 1.0f (4-byte), S8 with 0 (1-byte). */
        CHECK(r.m.fill_calls == 2 &&
              r.m.fill_buf_hist[0] == T_NATIVE_DEPTH && r.m.fill_elem_hist[0] == 4u &&
              r.m.fill_pattern_hist[0] == test_f32(1.0f) && r.m.fill_bytes_hist[0] == 65536ull &&
              r.m.fill_buf_hist[1] == (void *)(uintptr_t)0x55555556u && r.m.fill_elem_hist[1] == 1u &&
              r.m.fill_pattern_hist[1] == 0u && r.m.fill_bytes_hist[1] == 65536ull,
              "W13 stencil_mrt: Z plane filled with 1.0f and S8 plane filled with 0 over 64 KiB each");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u,
                               NVMTL_R_028000_DB_RENDER_CONTROL, &v) == 0 &&
              v == NVMTL_G2_DB_RENDER_CONTROL_HTILE_OFF && v == 0x60u,
              "W13 stencil_mrt: DB_RENDER_CONTROL=0x60 (STENCIL_CLEAR_ENABLE=0, normal stencil test)");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028040_DB_Z_INFO, &v) == 0 &&
              v == 0x00100183u, "W13 stencil_mrt: DB_Z_INFO=0x00100183");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028044_DB_STENCIL_INFO, &v) == 0 &&
              v == 0x00100181u &&
              v == (NVMTL_G2_S_028044_FORMAT(NVMTL_G2_V_028044_STENCIL_8) |
                    NVMTL_G2_S_028044_SW_MODE(NVMTL_G2_ADDR_SW_64KB_Z_X) |
                    NVMTL_G2_S_028044_ITERATE_256(1u) | NVMTL_G2_S_028044_TILE_STENCIL_DISABLE(0u)),
              "W13 stencil_mrt: DB_STENCIL_INFO=0x00100181 (STENCIL_8, SW_64KB_Z_X=24, ITERATE_256, TILE_STENCIL_DISABLE=0)");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_028048_DB_Z_READ_BASE, &v) == 0 &&
              v == (uint32_t)(T_D32F_VA >> 8) &&
              test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_02804C_DB_STENCIL_READ_BASE, &v) == 0 &&
              v == (uint32_t)(T_S8_VA >> 8) &&
              test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_028050_DB_Z_WRITE_BASE, &v) == 0 &&
              v == (uint32_t)(T_D32F_VA >> 8) &&
              test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_028054_DB_STENCIL_WRITE_BASE, &v) == 0 &&
              v == (uint32_t)(T_S8_VA >> 8),
              "W13 stencil_mrt: distinct Z and S8 read/write bases");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_028068_DB_Z_READ_BASE_HI, &v) == 0 &&
              v == NVMTL_G2_S_028068_BASE_HI(0x80u) &&
              test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_02806C_DB_STENCIL_READ_BASE_HI, &v) == 0 &&
              v == NVMTL_G2_S_028068_BASE_HI(0x80u) &&
              test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_028070_DB_Z_WRITE_BASE_HI, &v) == 0 &&
              v == NVMTL_G2_S_028068_BASE_HI(0x80u) &&
              test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_028074_DB_STENCIL_WRITE_BASE_HI, &v) == 0 &&
              v == NVMTL_G2_S_028068_BASE_HI(0x80u),
              "W13 stencil_mrt: Z and S8 *_BASE_HI = VA[47:40]");

        /* Per-draw depth/stencil register sequence: pass-level (draw 0), draw 1 mask, draw 2 test. */
        /* [0] = cold-state preamble disable, [1] = pass-level bg draw 0, [2] = draw 1 mask, [3] = draw 2 test. */
        CHECK(test_ib_collect_ctx_reg(r.m.last_ib, r.m.last_ib_dwords,
                                      NVMTL_R_028800_DB_DEPTH_CONTROL, seq, 8u) == 4u &&
              seq[0] == 0x00000000u && seq[1] == 0x00000070u &&
              seq[2] == 0x00700771u && seq[3] == 0x00200271u,
              "W13 stencil_mrt: DB_DEPTH_CONTROL sequence bg(0x70) -> mask(0x700771, STENCILFUNC=ALWAYS) -> test(0x200271, STENCILFUNC=EQUAL)");
        CHECK(test_ib_collect_ctx_reg(r.m.last_ib, r.m.last_ib_dwords,
                                      NVMTL_R_02842C_DB_STENCIL_CONTROL, seq, 8u) == 4u &&
              seq[0] == 0x00000000u && seq[1] == 0x00000000u &&
              seq[2] == 0x00030030u && seq[3] == 0x00000000u,
              "W13 stencil_mrt: DB_STENCIL_CONTROL sequence off -> mask(ZPASS=REPLACE_TEST=3 both faces) -> test(KEEP)");
        CHECK(test_ib_collect_ctx_reg(r.m.last_ib, r.m.last_ib_dwords,
                                      NVMTL_G2_R_028430_DB_STENCILREFMASK, seq, 8u) == 3u &&
              seq[0] == 0x01ffff00u && seq[1] == 0x01ffff01u && seq[2] == 0x0100ff01u,
              "W13 stencil_mrt: DB_STENCILREFMASK sequence ref0/0xFF/0xFF -> ref1/0xFF/0xFF -> ref1/0xFF/write0");
        CHECK(test_ib_collect_ctx_reg(r.m.last_ib, r.m.last_ib_dwords,
                                      NVMTL_G2_R_028434_DB_STENCILREFMASK_BF, seq, 8u) == 3u &&
              seq[0] == 0x01ffff00u && seq[1] == 0x01ffff01u && seq[2] == 0x0100ff01u,
              "W13 stencil_mrt: DB_STENCILREFMASK_BF matches front sequence");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028A48_PA_SC_MODE_CNTL_0, &v) == 0 &&
              v == NVMTL_EXT_PA_SC_MODE_CNTL_0_1X,
              "W13 stencil_mrt: PA_SC_MODE_CNTL_0=0x22");
        CHECK(test_ib_count_op(r.m.last_ib, r.m.last_ib_dwords, NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) == 3u,
              "W13 stencil_mrt: 3 DRAW_INDEX_AUTO packets");

        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
}

/* ---- Wave 14 W14-NM1: SRV descriptor parity for real-app color formats ------------------------------------------ */

static void test_wave14_format_srv_desc_parity(void)
{
    struct {
        nvmtl_g1_pixel_format g1fmt;
        uint32_t mtl_fmt;
        uint32_t img_fmt;
        uint32_t pitch;
        uint32_t exp_sel[4];
        uint32_t bc_swz;
    } cases[5] = {
        { NVMTL_G1_FMT_BGRA8_SRGB, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB,
          NVMTL_GFX11_IMG_FMT_8_8_8_8_SRGB, 256u,
          { NVMTL_GFX11_SQ_SEL_Z, NVMTL_GFX11_SQ_SEL_Y, NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_W },
          NVMTL_GFX11_BC_SWIZZLE_ZYXW },
        { NVMTL_G1_FMT_RGBA8_SRGB, NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM_SRGB,
          NVMTL_GFX11_IMG_FMT_8_8_8_8_SRGB, 256u,
          { NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_Y, NVMTL_GFX11_SQ_SEL_Z, NVMTL_GFX11_SQ_SEL_W },
          NVMTL_GFX11_BC_SWIZZLE_XYZW },
        { NVMTL_G1_FMT_RGBA16_FLOAT, NVMTL_G2_MTL_PIXEL_FORMAT_RGBA16_FLOAT,
          NVMTL_GFX11_IMG_FMT_16_16_16_16_FLOAT, 512u,
          { NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_Y, NVMTL_GFX11_SQ_SEL_Z, NVMTL_GFX11_SQ_SEL_W },
          NVMTL_GFX11_BC_SWIZZLE_XYZW },
        { NVMTL_G1_FMT_R8_UNORM, NVMTL_G2_MTL_PIXEL_FORMAT_R8_UNORM,
          NVMTL_GFX11_IMG_FMT_8_UNORM, 256u,
          { NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_0, NVMTL_GFX11_SQ_SEL_0, NVMTL_GFX11_SQ_SEL_1 },
          NVMTL_GFX11_BC_SWIZZLE_XYZW },
        { NVMTL_G1_FMT_RG8_UNORM, NVMTL_G2_MTL_PIXEL_FORMAT_RG8_UNORM,
          NVMTL_GFX11_IMG_FMT_8_8_UNORM, 256u,
          { NVMTL_GFX11_SQ_SEL_X, NVMTL_GFX11_SQ_SEL_Y, NVMTL_GFX11_SQ_SEL_0, NVMTL_GFX11_SQ_SEL_1 },
          NVMTL_GFX11_BC_SWIZZLE_XYZW },
    };
    for (size_t ci = 0; ci < 5u; ci++) {
        /* Direct T# encoder parity. */
        nvmtl_g1_surface_desc surf;
        memset(&surf, 0, sizeof surf);
        surf.format = cases[ci].g1fmt;
        surf.tex_type = NVMTL_G1_TEX_2D;
        surf.width = 64u;
        surf.height = 64u;
        surf.row_pitch_bytes = cases[ci].pitch;
        surf.alloc_bytes = (uint64_t)cases[ci].pitch * 64ull;
        surf.vmid_b_va = 0xFFFF800000400000ull;
        surf.vmid_a_va = 0x000100400000ull;
        surf.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
        surf.mip_count = 1u;
        surf.array_length = 1u;
        surf.sample_count = 1u;
        uint32_t t[8];
        memset(t, 0, sizeof t);
        const nvmtl_g1_exec_status est = nvmtl_g1_exec_encode_tex_desc(&surf, t);
        const uint32_t bpp = nvmtl_g2_color_format_bpp((nvmtl_g2_color_format_t)(
            (cases[ci].mtl_fmt == NVMTL_G2_MTL_PIXEL_FORMAT_R8_UNORM) ? NVMTL_G2_COLOR_FMT_R8_UNORM :
            (cases[ci].mtl_fmt == NVMTL_G2_MTL_PIXEL_FORMAT_RG8_UNORM) ? NVMTL_G2_COLOR_FMT_RG8_UNORM :
            (cases[ci].mtl_fmt == NVMTL_G2_MTL_PIXEL_FORMAT_RGBA16_FLOAT) ? NVMTL_G2_COLOR_FMT_RGBA16_FLOAT :
            (cases[ci].mtl_fmt == NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB) ? NVMTL_G2_COLOR_FMT_BGRA8_SRGB :
            NVMTL_G2_COLOR_FMT_RGBA8_SRGB));
        const uint32_t pitch_px = cases[ci].pitch / bpp;
        CHECK(est == NVMTL_G1_EXEC_OK, "W14 SRV T# encode ok for real-app format");
        CHECK(((t[1] >> 20) & 0x1FFu) == cases[ci].img_fmt,
              "W14 SRV T# image format field matches pixel format");
        CHECK(((t[3] >> 0) & 7u) == cases[ci].exp_sel[0] &&
              ((t[3] >> 3) & 7u) == cases[ci].exp_sel[1] &&
              ((t[3] >> 6) & 7u) == cases[ci].exp_sel[2] &&
              ((t[3] >> 9) & 7u) == cases[ci].exp_sel[3] &&
              ((t[3] >> 25) & 7u) == cases[ci].bc_swz,
              "W14 SRV T# DST_SEL swizzle matches channel layout");
        CHECK((t[4] & 0x1FFFu) == (pitch_px - 1u),
              "W14 SRV T# custom linear pitch matches row pitch");

        /* G2 textured pass emits the same T# into the Set-0 slot. */
        uint8_t set0[64];
        memset(set0, 0, sizeof set0);
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        rig_begin(&r, &o);
        r.mc.force_ps_textures = 1;
        nvmtl_g2_runtime_pipeline pd;
        memset(&pd, 0, sizeof pd);
        pd.color_attachment_count = 1u;
        pd.sample_count = 1u;
        pd.color_pixel_format[0] = o.color_fmt0;
        pd.color_write_mask[0] = 0xFu;
        nvmtl_g2_runtime_capture_set_pipeline(r.cap, &pd, "vs_air", "ps_air_tex");
        nvmtl_g2_runtime_capture_set_frag_texture(r.cap, 0u, &surf);
        nvmtl_g1_sampler_desc samp;
        memset(&samp, 0, sizeof samp);
        samp.min_filter = NVMTL_G1_FILTER_LINEAR;
        samp.mag_filter = NVMTL_G1_FILTER_LINEAR;
        samp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
        samp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
        samp.max_anisotropy = 1u;
        nvmtl_g2_runtime_capture_set_frag_sampler(r.cap, 0u, &samp);
        rig_add_draws(&r, &o);
        rig_end(&r);
        r.io.set0_va = T_SET0_VA;
        r.io.set0_cpu_buf = set0;
        r.io.set0_cap = sizeof set0;
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (rc != 0) fprintf(stderr, "W14 SRV textured pass failed: %s\n", nvmtl_g2_runtime_last_error());
        uint32_t sw1 = 0u;
        memcpy(&sw1, set0 + 4u, 4u);
        CHECK(rc == 0 && r.res.textured == 1u && ((sw1 >> 20) & 0x1FFu) == cases[ci].img_fmt,
              "W14 G2 textured pass writes matching SRV T# format to Set-0");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
}

/* ---- Wave 15B (Item 264): sparse [[buffer(N)]] binding map + real-app G2 scene encodings -------------------------- */

#define W15B_NATIVE_XF   ((void *)(uintptr_t)0x66666666u)
#define W15B_XF_BASE_OFF 0x2000ull
#define W15B_XF_STRIDE   0x100ull

static char *w15b_replace_once(const char *src, const char *needle, const char *repl, int *ok)
{
    if (ok) *ok = 0;
    if (!src || !needle || !repl) return NULL;
    const char *at = strstr(src, needle);
    if (!at) return NULL;
    const size_t nlen = strlen(needle), rlen = strlen(repl);
    const size_t pre = (size_t)(at - src);
    const size_t total = strlen(src) - nlen + rlen;
    char *out = (char *)malloc(total + 1u);
    if (!out) return NULL;
    memcpy(out, src, pre);
    memcpy(out + pre, repl, rlen);
    memcpy(out + pre + rlen, at + nlen, strlen(at + nlen) + 1u);
    if (ok) *ok = 1;
    return out;
}

/* Real-app pipeline shape: Float4 attribute 0 @0 and Float4 attribute 1 @16 in one 32-byte layout buffer. */
static void w15b_realapp_pipe(nvmtl_g2_runtime_pipeline *pd, uint32_t fmt, uint32_t write_mask,
                              int blend_premul, int blend_rgbmask)
{
    memset(pd, 0, sizeof *pd);
    pd->color_attachment_count = 1u;
    pd->sample_count = 1u;
    pd->color_pixel_format[0] = fmt;
    pd->color_write_mask[0] = write_mask;
    pd->has_vertex_descriptor = 1;
    pd->vertex_attr_count = 2u;
    pd->vertex_attrs[0].attribute_index = 0u;
    pd->vertex_attrs[0].buffer_index = 0u;
    pd->vertex_attrs[0].format = NVMTL_G2_MTL_VFMT_FLOAT4;
    pd->vertex_attrs[0].offset = 0u;
    pd->vertex_attrs[1].attribute_index = 1u;
    pd->vertex_attrs[1].buffer_index = 0u;
    pd->vertex_attrs[1].format = NVMTL_G2_MTL_VFMT_FLOAT4;
    pd->vertex_attrs[1].offset = 16u;
    pd->vertex_layout_count = 1u;
    pd->vertex_layouts[0].present = 1u;
    pd->vertex_layouts[0].stride_bytes = 32u;
    pd->vertex_layouts[0].step_function = NVMTL_G2_MTL_VSTEP_PER_VERTEX;
    pd->vertex_layouts[0].step_rate = 1u;
    if (blend_premul) {
        pd->color_blending_enabled[0] = 1u;
        pd->color_rgb_op[0] = NVMTL_G2_MTL_BLEND_OP_ADD;
        pd->color_alpha_op[0] = NVMTL_G2_MTL_BLEND_OP_ADD;
        pd->color_src_rgb[0] = NVMTL_G2_MTL_BLEND_ONE;
        pd->color_dst_rgb[0] = NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA;
        pd->color_src_alpha[0] = NVMTL_G2_MTL_BLEND_ONE;
        pd->color_dst_alpha[0] = NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA;
    } else if (blend_rgbmask) {
        pd->color_blending_enabled[0] = 1u;
        pd->color_rgb_op[0] = NVMTL_G2_MTL_BLEND_OP_ADD;
        pd->color_alpha_op[0] = NVMTL_G2_MTL_BLEND_OP_ADD;
        pd->color_src_rgb[0] = NVMTL_G2_MTL_BLEND_BLEND_COLOR;
        pd->color_dst_rgb[0] = NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA;
        pd->color_src_alpha[0] = NVMTL_G2_MTL_BLEND_ONE;
        pd->color_dst_alpha[0] = NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA;
    }
}

static void w15b_rig_scene_begin(test_rig *r, uint32_t rt_w, uint32_t rt_h, int with_depth, float clear_a)
{
    rig_init(r);
    configure_active();
    r->cap = nvmtl_g2_runtime_capture_create();
    if (!r->cap) return;
    nvmtl_g2_runtime_capture_set_pass_info(r->cap, 1u, with_depth, 0, 0, rt_w, rt_h, 1u, 0, 0);
    nvmtl_g2_runtime_color_attachment ca;
    fill_color_att(&ca, T_RT0_VA, T_RT0_VA_A, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM, rt_w, rt_h,
                   (rt_w * 4u + 255u) & ~255u);
    ca.load_action = NVMTL_G2_MTL_LOAD_CLEAR;
    ca.clear_color[0] = 0.1f;
    ca.clear_color[1] = 0.1f;
    ca.clear_color[2] = 0.1f;
    ca.clear_color[3] = clear_a;
    nvmtl_g2_runtime_capture_set_color_attachment(r->cap, 0u, &ca);
    if (with_depth) {
        nvmtl_g2_runtime_depth_attachment da;
        fill_depth_att(&da, 0, rt_w, rt_h);
        da.load_action = NVMTL_G2_MTL_LOAD_CLEAR;
        da.clear_depth = 1.0f;
        nvmtl_g2_runtime_capture_set_depth_attachment(r->cap, &da);
    }
}

static void w15b_record_tri_draw(nvmtl_g2_runtime_capture *cap, uint32_t vertex_count)
{
    nvmtl_g2_runtime_draw_desc dd;
    memset(&dd, 0, sizeof dd);
    dd.mtl_prim_type = NVMTL_G2_MTL_PRIM_TRIANGLE;
    dd.mtl_index_type = NVMTL_G2_MTL_INDEX_UINT16;
    dd.instance_count = 1u;
    dd.vertex_count = vertex_count;
    dd.vertex_start = 0u;
    nvmtl_g2_runtime_capture_record_draw(cap, &dd);
}

/* Premultiplied-alpha UI stack (realapp_vs + ui_color_fs): 2 pipelines, per-draw viewport/scissor, blendColor +
 * RGB-only write mask, sparse VS buffer(1), stage_in vertex slot 0, fragment buffer at ps_buf_slot. */
static int w15b_build_premul_scene(test_rig *r, const char *vs_ll, const char *ps_ll,
                                   uint32_t ps_buf_slot, int bind_vs_xf, int bind_vs_extra_slot2,
                                   uint8_t *aux)
{
    w15b_rig_scene_begin(r, 128u, 128u, 0, 0.0f);
    if (!r->cap) return -1;
    nvmtl_g2_runtime_pipeline pd;
    w15b_realapp_pipe(&pd, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM, NVMTL_G1_MTL_WRITE_MASK_ALL, 1, 0);
    nvmtl_g2_runtime_capture_set_pipeline(r->cap, &pd, vs_ll, ps_ll);
    nvmtl_g2_runtime_capture_set_vertex_buffer(r->cap, 0u, T_VBO_VA, T_VBO_VA_A, T_NATIVE_VB, 4096ull, 0ull, 0u);
    if (bind_vs_extra_slot2)
        nvmtl_g2_runtime_capture_set_vertex_buffer(r->cap, 2u, T_VBO_VA + 0x4000ull, T_VBO_VA_A + 0x4000ull,
                                                   T_NATIVE_VB, 256ull, 0ull, 0u);
    nvmtl_g2_runtime_capture_set_fragment_buffer(r->cap, ps_buf_slot,
                                                 T_FBO_VA + (uint64_t)ps_buf_slot * 0x1000ull,
                                                 T_FBO_VA_A + (uint64_t)ps_buf_slot * 0x1000ull,
                                                 T_NATIVE_FB, 256ull, 0ull);
    nvmtl_g2_runtime_capture_set_cull_mode(r->cap, NVMTL_G2_MTL_CULL_NONE);
    nvmtl_g2_runtime_capture_set_front_facing_winding(r->cap, NVMTL_G2_MTL_WINDING_CCW);
    const nvmtl_g2_viewport_t full_vp = { 0.0f, 0.0f, 128.0f, 128.0f, 0.0f, 1.0f };
    const nvmtl_g2_scissor_t full_sc = { 0u, 0u, 128u, 128u };
    for (uint32_t q = 0u; q < 4u; q++) {
        const nvmtl_g2_viewport_t vp = (q == 2u) ? (nvmtl_g2_viewport_t){ 0.0f, 64.0f, 64.0f, 64.0f, 0.0f, 1.0f }
                                    : (q == 3u) ? (nvmtl_g2_viewport_t){ 64.0f, 64.0f, 64.0f, 64.0f, 0.0f, 1.0f }
                                                : full_vp;
        const nvmtl_g2_scissor_t sc = (q == 0u) ? (nvmtl_g2_scissor_t){ 0u, 0u, 64u, 64u }
                                   : (q == 1u) ? (nvmtl_g2_scissor_t){ 64u, 0u, 64u, 64u } : full_sc;
        nvmtl_g2_runtime_capture_set_viewport(r->cap, &vp);
        nvmtl_g2_runtime_capture_set_scissor(r->cap, &sc);
        if (bind_vs_xf) {
            const uint64_t off = W15B_XF_BASE_OFF + (uint64_t)q * W15B_XF_STRIDE;
            nvmtl_g2_runtime_capture_set_vertex_buffer(r->cap, 1u, T_VBO_VA + off, T_VBO_VA_A + off,
                                                       W15B_NATIVE_XF, 256ull, 0ull, 0u);
        }
        w15b_record_tri_draw(r->cap, 6u);
    }
    if (bind_vs_xf) {
        const uint64_t off = W15B_XF_BASE_OFF + 4ull * W15B_XF_STRIDE;
        nvmtl_g2_runtime_capture_set_vertex_buffer(r->cap, 1u, T_VBO_VA + off, T_VBO_VA_A + off,
                                                   W15B_NATIVE_XF, 256ull, 0ull, 0u);
    }
    w15b_realapp_pipe(&pd, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM, NVMTL_G1_MTL_WRITE_MASK_RGB, 0, 1);
    nvmtl_g2_runtime_capture_set_pipeline(r->cap, &pd, vs_ll, ps_ll);
    nvmtl_g2_runtime_capture_set_viewport(r->cap, &full_vp);
    nvmtl_g2_runtime_capture_set_scissor(r->cap, &full_sc);
    const float bc[4] = { 0.5f, 0.25f, 0.75f, 1.0f };
    nvmtl_g2_runtime_capture_set_blend_color(r->cap, bc);
    w15b_record_tri_draw(r->cap, 6u);
    nvmtl_g2_runtime_capture_end(r->cap);
    rig_fill_io(r);
    r->io.aux_va = T_AUX_VA;
    r->io.aux_cpu_buf = aux;
    r->io.aux_cap = 4096u;
    return 0;
}

static void w15b_fill_surface(nvmtl_g1_surface_desc *s, uint32_t sid, uint64_t va_b, uint64_t va_a,
                              nvmtl_g1_pixel_format fmt)
{
    memset(s, 0, sizeof *s);
    s->surface_id = sid;
    s->plane = 0u;
    s->vmid_b_va = va_b;
    s->vmid_a_va = va_a;
    s->width = 16u;
    s->height = 16u;
    s->row_pitch_bytes = 256u;
    s->alloc_bytes = 4096ull;
    s->mip_count = 1u;
    s->mip_level = 0u;
    s->slice = 0u;
    s->array_length = 1u;
    s->sample_count = 1u;
    s->format = fmt;
    s->tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
    s->tex_type = NVMTL_G1_TEX_2D;
    s->last_owner = NVMTL_G1_OWNER_NATIVE;
}

/* Straight-alpha or additive UI scene (realapp_vs + ui_color_fs): one pipeline, 2 draws, per-draw scissor and
 * sparse VS buffer(1) transforms. */
static int w15b_build_blend_scene(test_rig *r, const char *vs_ll, const char *ps_ll,
                                  uint32_t src_rgb, uint32_t dst_rgb, uint32_t src_alpha, uint32_t dst_alpha,
                                  int split_scissor, uint8_t *aux)
{
    w15b_rig_scene_begin(r, 128u, 128u, 0, 1.0f);
    if (!r->cap) return -1;
    nvmtl_g2_runtime_pipeline pd;
    w15b_realapp_pipe(&pd, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM, NVMTL_G1_MTL_WRITE_MASK_ALL, 0, 0);
    pd.color_blending_enabled[0] = 1u;
    pd.color_rgb_op[0] = NVMTL_G2_MTL_BLEND_OP_ADD;
    pd.color_alpha_op[0] = NVMTL_G2_MTL_BLEND_OP_ADD;
    pd.color_src_rgb[0] = src_rgb;
    pd.color_dst_rgb[0] = dst_rgb;
    pd.color_src_alpha[0] = src_alpha;
    pd.color_dst_alpha[0] = dst_alpha;
    nvmtl_g2_runtime_capture_set_pipeline(r->cap, &pd, vs_ll, ps_ll);
    nvmtl_g2_runtime_capture_set_vertex_buffer(r->cap, 0u, T_VBO_VA, T_VBO_VA_A, T_NATIVE_VB, 4096ull, 0ull, 0u);
    nvmtl_g2_runtime_capture_set_fragment_buffer(r->cap, 0u, T_FBO_VA, T_FBO_VA_A, T_NATIVE_FB, 256ull, 0ull);
    const nvmtl_g2_viewport_t vp = { 0.0f, 0.0f, 128.0f, 128.0f, 0.0f, 1.0f };
    nvmtl_g2_runtime_capture_set_viewport(r->cap, &vp);
    nvmtl_g2_runtime_capture_set_cull_mode(r->cap, NVMTL_G2_MTL_CULL_NONE);
    nvmtl_g2_runtime_capture_set_front_facing_winding(r->cap, NVMTL_G2_MTL_WINDING_CCW);
    for (uint32_t d = 0u; d < 2u; d++) {
        const nvmtl_g2_scissor_t sc = split_scissor
            ? ((d == 0u) ? (nvmtl_g2_scissor_t){ 0u, 0u, 64u, 128u } : (nvmtl_g2_scissor_t){ 64u, 0u, 64u, 128u })
            : (nvmtl_g2_scissor_t){ 0u, 0u, 128u, 128u };
        nvmtl_g2_runtime_capture_set_scissor(r->cap, &sc);
        const uint64_t off = W15B_XF_BASE_OFF + (uint64_t)d * W15B_XF_STRIDE;
        nvmtl_g2_runtime_capture_set_vertex_buffer(r->cap, 1u, T_VBO_VA + off, T_VBO_VA_A + off,
                                                   W15B_NATIVE_XF, 256ull, 0ull, 0u);
        w15b_record_tri_draw(r->cap, 6u);
    }
    nvmtl_g2_runtime_capture_end(r->cap);
    rig_fill_io(r);
    r->io.aux_va = T_AUX_VA;
    r->io.aux_cpu_buf = aux;
    r->io.aux_cap = 4096u;
    return 0;
}

static void test_wave15b_gfx_binding_parser(void)
{
    char *vs_ll = g2_test_read_text("tests/fixtures/stage3_air/wave15b_realapp_vs.ll");
    char *fs_ll = g2_test_read_text("tests/fixtures/stage3_air/wave15b_realapp_fs_tint.ll");
    char *mt_ll = g2_test_read_text("tests/fixtures/stage3_air/wave15_ps_multitex.ll");
    char *il_ll = g2_test_read_text("tests/fixtures/stage3_air_nir/gfx_ps_multibuf_scalar_dualtex_fc.ll");
    nvmtl_air_nir_gfx_binding_map bm;
    char err[160];

    if (vs_ll) {
        err[0] = 0;
        CHECK(nvmtl_air_nir_parse_graphics_bindings(vs_ll, NULLARC_AIR_NIR_STAGE_VERTEX, 1u, 0u, 0u,
                                                    &bm, err, sizeof err) == 1,
              "W15B parser: realapp_vs sparse [[buffer(1)]] metadata parses");
        CHECK(bm.has_buffer_bindings == 1u && bm.n_buffers == 1u && bm.buffer_binding[0] == 1u &&
              bm.has_tex_slots == 1u && bm.n_tex_slots == 0u,
              "W15B parser: realapp_vs dense compiler slot 0 -> Metal buffer(1)");
        err[0] = 0;
        CHECK(nvmtl_air_nir_parse_graphics_bindings(vs_ll, NULLARC_AIR_NIR_STAGE_VERTEX, 2u, 0u, 0u,
                                                    &bm, err, sizeof err) == 0 && err[0] != '\0',
              "W15B parser: realapp_vs compiled buffer count mismatch fails closed");
        err[0] = 0;
        CHECK(nvmtl_air_nir_parse_graphics_bindings(vs_ll, NULLARC_AIR_NIR_STAGE_FRAGMENT, 1u, 0u, 0u,
                                                    &bm, err, sizeof err) == 0,
              "W15B parser: wrong shader stage metadata fails closed");
    }
    if (fs_ll) {
        err[0] = 0;
        CHECK(nvmtl_air_nir_parse_graphics_bindings(fs_ll, NULLARC_AIR_NIR_STAGE_FRAGMENT, 1u, 0u, 0u,
                                                    &bm, err, sizeof err) == 1 &&
              bm.buffer_binding[0] == 0u && bm.n_tex_slots == 0u,
              "W15B parser: ui_color_fs buffer(0) + unused stage_in members parse");
    }
    if (mt_ll) {
        err[0] = 0;
        CHECK(nvmtl_air_nir_parse_graphics_bindings(mt_ll, NULLARC_AIR_NIR_STAGE_FRAGMENT, 1u, 2u, 2u,
                                                    &bm, err, sizeof err) == 1 &&
              bm.n_buffers == 1u && bm.buffer_binding[0] == 0u && bm.n_tex_slots == 4u,
              "W15B parser: multitex_fs 2T + 2S + buffer(0) metadata parses");
        CHECK(bm.tex_slots[0].kind == NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D && bm.tex_slots[0].metal_index == 0u &&
              bm.tex_slots[1].kind == NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D && bm.tex_slots[1].metal_index == 1u &&
              bm.tex_slots[2].kind == NVMTL_AIR_NIR_TEX_KIND_SAMPLER && bm.tex_slots[2].metal_index == 0u &&
              bm.tex_slots[3].kind == NVMTL_AIR_NIR_TEX_KIND_SAMPLER && bm.tex_slots[3].metal_index == 1u &&
              bm.tex_slots[0].table_byte_off == 0u && bm.tex_slots[1].table_byte_off == 32u &&
              bm.tex_slots[2].table_byte_off == 64u && bm.tex_slots[3].table_byte_off == 96u,
              "W15B parser: multitex_fs Set-0 table order t0,t1,s0,s1 at 0/32/64/96");
    }
    if (il_ll) {
        /* Interleaved texture/sampler declaration order: table slots follow AIR argument order, NOT textures-first. */
        err[0] = 0;
        CHECK(nvmtl_air_nir_parse_graphics_bindings(il_ll, NULLARC_AIR_NIR_STAGE_FRAGMENT, 2u, 2u, 2u,
                                                    &bm, err, sizeof err) == 1 &&
              bm.n_tex_slots == 4u && bm.n_buffers == 2u &&
              bm.buffer_binding[0] == 0u && bm.buffer_binding[1] == 1u,
              "W15B parser: interleaved dual-texture fixture buffers parse");
        CHECK(bm.tex_slots[0].kind == NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D && bm.tex_slots[0].metal_index == 0u &&
              bm.tex_slots[1].kind == NVMTL_AIR_NIR_TEX_KIND_SAMPLER && bm.tex_slots[1].metal_index == 0u &&
              bm.tex_slots[2].kind == NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D && bm.tex_slots[2].metal_index == 1u &&
              bm.tex_slots[3].kind == NVMTL_AIR_NIR_TEX_KIND_SAMPLER && bm.tex_slots[3].metal_index == 1u,
              "W15B parser: interleaved metadata yields Set-0 order t0,s0,t1,s1");
    }

    /* Synthetic fail-closed metadata cases. */
    static const char kOutOfRange[] =
        "!air.vertex = !{!0}\n"
        "!0 = !{ptr @f, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4}\n"
        "!3 = !{!\"air.position\"}\n"
        "!4 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 31, i32 1, !\"air.read\", !\"air.address_space\", i32 2}\n";
    err[0] = 0;
    CHECK(nvmtl_air_nir_parse_graphics_bindings(kOutOfRange, NULLARC_AIR_NIR_STAGE_VERTEX, 1u, 0u, 0u,
                                                &bm, err, sizeof err) == 0 && err[0] != '\0',
          "W15B parser: out-of-range buffer [[buffer(31)]] fails closed");

    static const char kDupBuf[] =
        "!air.vertex = !{!0}\n"
        "!0 = !{ptr @f, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4, !5}\n"
        "!3 = !{!\"air.position\"}\n"
        "!4 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 1, i32 1, !\"air.read\", !\"air.address_space\", i32 2}\n"
        "!5 = !{i32 1, !\"air.buffer\", !\"air.location_index\", i32 1, i32 1, !\"air.read\", !\"air.address_space\", i32 2}\n";
    err[0] = 0;
    CHECK(nvmtl_air_nir_parse_graphics_bindings(kDupBuf, NULLARC_AIR_NIR_STAGE_VERTEX, 2u, 0u, 0u,
                                                &bm, err, sizeof err) == 0 && err[0] != '\0',
          "W15B parser: duplicate [[buffer(1)]] binding fails closed");

    static const char kDupTex[] =
        "!air.fragment = !{!0}\n"
        "!0 = !{ptr @f, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4, !5}\n"
        "!3 = !{!\"air.render_target\"}\n"
        "!4 = !{i32 0, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\"}\n"
        "!5 = !{i32 1, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\"}\n";
    err[0] = 0;
    CHECK(nvmtl_air_nir_parse_graphics_bindings(kDupTex, NULLARC_AIR_NIR_STAGE_FRAGMENT, 0u, 2u, 0u,
                                                &bm, err, sizeof err) == 0 && err[0] != '\0',
          "W15B parser: duplicate [[texture(0)]] binding fails closed");

    static const char kUnusedSkip[] =
        "!air.fragment = !{!0}\n"
        "!0 = !{ptr @f, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4, !5, !6}\n"
        "!3 = !{!\"air.render_target\"}\n"
        "!4 = !{i32 0, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_unused\"}\n"
        "!5 = !{i32 1, !\"air.sampler\", !\"air.location_index\", i32 0, i32 1, !\"air.arg_unused\"}\n"
        "!6 = !{i32 2, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, !\"air.address_space\", i32 3}\n";
    err[0] = 0;
    CHECK(nvmtl_air_nir_parse_graphics_bindings(kUnusedSkip, NULLARC_AIR_NIR_STAGE_FRAGMENT, 0u, 0u, 0u,
                                                &bm, err, sizeof err) == 1 &&
              bm.n_buffers == 0u && bm.n_tex_slots == 0u,
          "W15B parser: unused texture/sampler and threadgroup buffer occupy no binding slot");

    static const char kNoMeta[] = "!air.fragment = !{!0}\n!0 = !{ptr @f, !1, !2}\n";
    err[0] = 0;
    CHECK(nvmtl_air_nir_parse_graphics_bindings(kNoMeta, NULLARC_AIR_NIR_STAGE_VERTEX, 0u, 0u, 0u,
                                                &bm, err, sizeof err) == 0,
          "W15B parser: missing !air.vertex metadata fails closed");

    static const char kMalformed[] =
        "!air.vertex = !{!0}\n"
        "!0 = !{ptr @f, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4}\n"
        "!3 = !{!\"air.position\"}\n"
        "!4 = !{!\"air.buffer\", !\"air.location_index\", i32 0, i32 1}\n";
    err[0] = 0;
    CHECK(nvmtl_air_nir_parse_graphics_bindings(kMalformed, NULLARC_AIR_NIR_STAGE_VERTEX, 0u, 0u, 0u,
                                                &bm, err, sizeof err) == 0,
          "W15B parser: malformed argument metadata node fails closed");

    free(vs_ll); free(fs_ll); free(mt_ll); free(il_ll);
}

static void test_wave15b_realapp_real_dylib_bridge(void)
{
    const char *dylib = getenv("NVMTL_G2_TEST_DYLIB");
    if (!dylib || !dylib[0] || access(dylib, R_OK) != 0) {
        printf("W15B_REALAPP_REAL_DYLIB: skipped (set NVMTL_G2_TEST_DYLIB to a Graphics ABI v2 dylib)\n");
        return;
    }
    const int pass_before = g_pass;
    const int fail_before = g_fail;

    g2_test_env env_g2, env_gfx, env_dylib, env_cache;
    g2_test_env_save(&env_g2, NVMTL_G2_ENV_AIR_NIR);
    g2_test_env_save(&env_gfx, "NVMTL_AIR_GRAPHICS_COMPILER");
    g2_test_env_save(&env_dylib, "NVMTL_AIR_NIR_DYLIB");
    g2_test_env_save(&env_cache, "NVMTL_AIR_NIR_CACHE");
    setenv(NVMTL_G2_ENV_AIR_NIR, "1", 1);
    unsetenv("NVMTL_AIR_GRAPHICS_COMPILER");
    setenv("NVMTL_AIR_NIR_DYLIB", dylib, 1);
    setenv("NVMTL_AIR_NIR_CACHE", "0", 1);
    nvmtl_air_nir_loader_reset();

    char *vs_ll = g2_test_read_text("tests/fixtures/stage3_air/wave15b_realapp_vs.ll");
    char *fs_ll = g2_test_read_text("tests/fixtures/stage3_air/wave15b_realapp_fs_tint.ll");
    char *mt_ll = g2_test_read_text("tests/fixtures/stage3_air/wave15_ps_multitex.ll");
    if (!vs_ll || !fs_ll || !mt_ll) {
        printf("W15B_REALAPP_REAL_DYLIB: skipped (fixtures not found relative to cwd)\n");
        free(vs_ll); free(fs_ll); free(mt_ll);
        nvmtl_air_nir_loader_reset();
        g2_test_env_restore(&env_cache);
        g2_test_env_restore(&env_dylib);
        g2_test_env_restore(&env_gfx);
        g2_test_env_restore(&env_g2);
        return;
    }

    int hook_calls = 0;
    nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);

    nvmtl_g1_runtime_compiled_shader vs, fs, mt;
    memset(&vs, 0, sizeof vs);
    memset(&fs, 0, sizeof fs);
    memset(&mt, 0, sizeof mt);
    const int have_vs = nvmtl_g2_runtime_compile_graphics_air(vs_ll, NULLARC_AIR_NIR_STAGE_VERTEX, &vs) == 0;
    if (!have_vs) fprintf(stderr, "W15B VS compile failed: %s\n", nvmtl_g2_runtime_last_compile_error());
    const int have_fs = nvmtl_g2_runtime_compile_graphics_air(fs_ll, NULLARC_AIR_NIR_STAGE_FRAGMENT, &fs) == 0;
    if (!have_fs) fprintf(stderr, "W15B FS compile failed: %s\n", nvmtl_g2_runtime_last_compile_error());
    const int have_mt = nvmtl_g2_runtime_compile_graphics_air(mt_ll, NULLARC_AIR_NIR_STAGE_FRAGMENT, &mt) == 0;
    if (!have_mt) fprintf(stderr, "W15B MT compile failed: %s\n", nvmtl_g2_runtime_last_compile_error());
    CHECK(have_vs, "W15B real dylib: realapp_vs (stage_in + sparse buffer(1)) compiles");
    CHECK(have_fs, "W15B real dylib: ui_color_fs (buffer(0)) compiles");
    CHECK(have_mt, "W15B real dylib: multitex_fs (2 tex + 2 samp + buffer(0)) compiles");
    CHECK(hook_calls == 0, "W15B real dylib: compile bypasses injectable hook");

    if (have_vs) {
        CHECK(vs.has_binding_map == 1u && vs.n_buffers == 1u && vs.buffer_binding[0] == 1u &&
              vs.num_inputs == 2u && vs.vs_param_exports == 2u && vs.user_sgprs == 8u &&
              vs.attr_ring_sgpr_offset == 2u && vs.tex_slot_count == 0u,
              "W15B VS metadata: sparse buffer(1), 2 stage_in inputs, 2 varyings, user_sgprs=8");
    }
    if (have_fs) {
        CHECK(fs.has_binding_map == 1u && fs.n_buffers == 1u && fs.buffer_binding[0] == 0u &&
              fs.has_textures == 0u && fs.n_textures == 0u && fs.n_samplers == 0u &&
              fs.user_sgprs == 2u && fs.tex_slot_count == 0u,
              "W15B FS tint metadata: buffer(0), no textures, user_sgprs=2");
        CHECK(fs.spi_ps_input_cntl_count == 2u && fs.spi_ps_input_ena == 0x2u,
              "W15B FS tint metadata: two interpolated varyings, PERSP_CENTER only");
    }
    if (have_mt) {
        CHECK(mt.has_binding_map == 1u && mt.n_buffers == 1u && mt.buffer_binding[0] == 0u &&
              mt.n_textures == 2u && mt.n_samplers == 2u && mt.tex_slot_count == 4u &&
              mt.desc_table_sgpr_offset == 2u && mt.user_sgprs == 4u,
              "W15B MT metadata: 2 tex + 2 samp + buffer(0), desc_table=2, user_sgprs=4");
        CHECK(mt.tex_slots[0].kind == NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D && mt.tex_slots[0].metal_index == 0u &&
              mt.tex_slots[1].kind == NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D && mt.tex_slots[1].metal_index == 1u &&
              mt.tex_slots[2].kind == NVMTL_G1_TEX_SLOT_KIND_SAMPLER && mt.tex_slots[2].metal_index == 0u &&
              mt.tex_slots[3].kind == NVMTL_G1_TEX_SLOT_KIND_SAMPLER && mt.tex_slots[3].metal_index == 1u,
              "W15B MT metadata: Set-0 table order t0,t1,s0,s1 (Metal 0,1,0,1)");
    }

    /* ---- Scene 1: UI premultiplied stack (5 draws, 2 pipelines, sparse VS buffer(1), stage_in, blendColor/mask) ---- */
    if (have_vs && have_fs) {
        uint8_t *aux = (uint8_t *)calloc(4096u, 1u);
        if (aux) {
            test_rig r;
            CHECK(w15b_build_premul_scene(&r, vs_ll, fs_ll, 0u, 1, 0, aux) == 0 && r.cap != NULL,
                  "W15B premul scene capture builds");
            hook_calls = 0;
            nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);
            nvmtl_g2_runtime_stats_reset();
            const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
            if (rc != 0) fprintf(stderr, "W15B premul encode failed: %s\n", nvmtl_g2_runtime_last_error());
            CHECK(rc == 0 && r.m.submit_calls == 1 && r.res.draws_emitted == 5u && hook_calls == 0,
                  "W15B premul: sparse VS buffer(1) + stage_in + 2 pipelines + 5 draws encodes with 0 refusals");
            const uint64_t last_xf_off = W15B_XF_BASE_OFF + 4ull * W15B_XF_STRIDE;
            const uint64_t last_xf_va = T_VBO_VA + last_xf_off;
            const uint64_t last_vin_va = T_AUX_VA + 4ull * (NVMTL_G2_RUNTIME_VIN_TABLE_BYTES +
                                                             NVMTL_G2_RUNTIME_VBO_TABLE_BYTES);
            uint32_t v = 0u;
            CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                                   NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 0u, &v) == 0 &&
                  v == (uint32_t)(last_xf_va & 0xFFFFFFFFull),
                  "W15B premul IB: USER_DATA_GS[0] = sparse buffer(1) BDA lo (not vertex slot 0)");
            CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                                   NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 4u, &v) == 0 &&
                  v == (uint32_t)(last_xf_va >> 32),
                  "W15B premul IB: USER_DATA_GS[1] = sparse buffer(1) BDA hi");
            CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                                   NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 24u, &v) == 0 &&
                  v == (uint32_t)(last_vin_va & 0xFFFFFFFFull),
                  "W15B premul IB: USER_DATA_GS[6] = last draw vertex-input table BDA lo");
            CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                                   NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 28u, &v) == 0 &&
                  v == (uint32_t)(last_vin_va >> 32),
                  "W15B premul IB: USER_DATA_GS[7] = last draw vertex-input table BDA hi");
            CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                                   NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 0u, &v) == 0 &&
                  v == (uint32_t)(T_FBO_VA & 0xFFFFFFFFull),
                  "W15B premul IB: USER_DATA_PS[0] = fragment buffer(0) BDA lo");
            CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                                   NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 4u, &v) == 0 &&
                  v == (uint32_t)(T_FBO_VA >> 32),
                  "W15B premul IB: USER_DATA_PS[1] = fragment buffer(0) BDA hi");
            CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u,
                                   NVMTL_R_028238_CB_TARGET_MASK, &v) == 0 && v == 0x7u,
                  "W15B premul IB: MTL RGB-only write mask 0xE -> CB_TARGET_MASK 0x7");
            CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u,
                                   NVMTL_G2_R_028414_CB_BLEND_RED, &v) == 0 &&
                  v == g2_test_f32_bits(0.5f),
                  "W15B premul IB: CB_BLEND_RED carries setBlendColor red 0.5");
            CHECK(r.res.aux_bytes_written == 5u * (NVMTL_G2_RUNTIME_VIN_TABLE_BYTES +
                                                   NVMTL_G2_RUNTIME_VBO_TABLE_BYTES),
                  "W15B premul: aux staged one vertex-input + VBO V# table per draw");
            uint64_t bva = 0ull;
            uint32_t stride = 0u, aoff = 0u;
            memcpy(&bva, aux + 0u, 8u); memcpy(&stride, aux + 8u, 4u); memcpy(&aoff, aux + 12u, 4u);
            CHECK(bva == T_VBO_VA && stride == 32u && aoff == 0u,
                  "W15B premul: VIN table entry 0 = vertex slot 0 base / stride 32 / offset 0");
            memcpy(&bva, aux + 16u, 8u); memcpy(&stride, aux + 24u, 4u); memcpy(&aoff, aux + 28u, 4u);
            CHECK(bva == T_VBO_VA && stride == 32u && aoff == 16u,
                  "W15B premul: VIN table entry 1 = vertex slot 0 base / stride 32 / offset 16");
            nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
            rig_destroy(&r);
        }
        free(aux);
    }

    /* ---- Straight-alpha and additive UI scenes (same realapp shaders, different full blend states) ---- */
    if (have_vs && have_fs) {
        uint8_t *aux = (uint8_t *)calloc(4096u, 1u);
        if (aux) {
            const uint32_t srcs[2] = { NVMTL_G2_MTL_BLEND_SOURCE_ALPHA, NVMTL_G2_MTL_BLEND_ONE };
            const uint32_t dsts[2] = { NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA, NVMTL_G2_MTL_BLEND_ONE };
            const char *names[2] = { "straight_alpha", "additive" };
            for (int k = 0; k < 2; k++) {
                test_rig r;
                CHECK(w15b_build_blend_scene(&r, vs_ll, fs_ll, srcs[k], dsts[k],
                                             NVMTL_G2_MTL_BLEND_ONE, dsts[k], k == 1, aux) == 0 && r.cap != NULL,
                      k == 0 ? "W15B straight-alpha scene capture builds" : "W15B additive scene capture builds");
                hook_calls = 0;
                nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);
                nvmtl_g2_runtime_stats_reset();
                const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
                if (rc != 0) fprintf(stderr, "W15B %s encode failed: %s\n", names[k], nvmtl_g2_runtime_last_error());
                CHECK(rc == 0 && r.m.submit_calls == 1 && r.res.draws_emitted == 2u && hook_calls == 0,
                      k == 0 ? "W15B straight-alpha: SrcAlpha/OneMinusSrcAlpha encodes with 0 refusals"
                             : "W15B additive: One/One + per-draw scissor encodes with 0 refusals");
                nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
                rig_destroy(&r);
            }
        }
        free(aux);
    }

    /* ---- Scene 2: multi-texture + multi-sampler + fragment bytes + sparse VS buffer(1) ---- */
    if (have_vs && have_mt) {
        uint8_t *aux = (uint8_t *)calloc(4096u, 1u);
        uint8_t set0[256];
        memset(set0, 0, sizeof set0);
        nvmtl_g1_surface_desc t0, t1;
        w15b_fill_surface(&t0, 21u, 0xFFFF800000400000ull, 0x000100400000ull, NVMTL_G1_FMT_BGRA8_UNORM);
        w15b_fill_surface(&t1, 22u, 0xFFFF800000440000ull, 0x000100440000ull, NVMTL_G1_FMT_RGBA8_UNORM);
        nvmtl_g1_sampler_desc s0, s1;
        memset(&s0, 0, sizeof s0);
        s0.min_filter = NVMTL_G1_FILTER_NEAREST; s0.mag_filter = NVMTL_G1_FILTER_NEAREST;
        s0.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE; s0.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
        s0.max_anisotropy = 1u;
        memset(&s1, 0, sizeof s1);
        s1.min_filter = NVMTL_G1_FILTER_LINEAR; s1.mag_filter = NVMTL_G1_FILTER_LINEAR;
        s1.address_u = NVMTL_G1_WRAP_REPEAT; s1.address_v = NVMTL_G1_WRAP_REPEAT;
        s1.max_anisotropy = 1u;
        if (aux) {
            test_rig r;
            w15b_rig_scene_begin(&r, 64u, 64u, 0, 1.0f);
            if (r.cap) {
                nvmtl_g2_runtime_pipeline pd;
                w15b_realapp_pipe(&pd, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM, NVMTL_G1_MTL_WRITE_MASK_ALL, 1, 0);
                nvmtl_g2_runtime_capture_set_pipeline(r.cap, &pd, vs_ll, mt_ll);
                nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 0u, T_VBO_VA, T_VBO_VA_A, T_NATIVE_VB, 4096ull, 0ull, 0u);
                nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, 0u, T_FBO_VA, T_FBO_VA_A, T_NATIVE_FB, 256ull, 0ull);
                const nvmtl_g2_viewport_t vp = { 0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f };
                const nvmtl_g2_scissor_t sc = { 0u, 0u, 64u, 64u };
                nvmtl_g2_runtime_capture_set_viewport(r.cap, &vp);
                nvmtl_g2_runtime_capture_set_scissor(r.cap, &sc);
                nvmtl_g2_runtime_capture_set_cull_mode(r.cap, NVMTL_G2_MTL_CULL_NONE);
                nvmtl_g2_runtime_capture_set_front_facing_winding(r.cap, NVMTL_G2_MTL_WINDING_CCW);
                nvmtl_g2_runtime_capture_set_frag_texture(r.cap, 0u, &t0);
                nvmtl_g2_runtime_capture_set_frag_texture(r.cap, 1u, &t1);
                nvmtl_g2_runtime_capture_set_frag_sampler(r.cap, 0u, &s0);
                nvmtl_g2_runtime_capture_set_frag_sampler(r.cap, 1u, &s1);
                for (uint32_t d = 0u; d < 2u; d++) {
                    const uint64_t off = W15B_XF_BASE_OFF + (uint64_t)d * W15B_XF_STRIDE;
                    nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 1u, T_VBO_VA + off, T_VBO_VA_A + off,
                                                               W15B_NATIVE_XF, 256ull, 0ull, 0u);
                    w15b_record_tri_draw(r.cap, 6u);
                }
                nvmtl_g2_runtime_capture_end(r.cap);
                rig_fill_io(&r);
                r.io.aux_va = T_AUX_VA; r.io.aux_cpu_buf = aux; r.io.aux_cap = 4096u;
                r.io.set0_va = T_SET0_VA; r.io.set0_cpu_buf = set0; r.io.set0_cap = sizeof set0;
                hook_calls = 0;
                nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);
                nvmtl_g2_runtime_stats_reset();
                const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
                if (rc != 0) fprintf(stderr, "W15B multitex encode failed: %s\n", nvmtl_g2_runtime_last_error());
                CHECK(rc == 0 && r.m.submit_calls == 1 && r.res.draws_emitted == 2u &&
                      r.res.textured == 2u && r.res.set0_bytes_written == 128u && hook_calls == 0,
                      "W15B multitex: 2 textures + 2 samplers + sparse VS buffer(1) encodes with 0 refusals");
                uint32_t et0[8] = { 0 }, et1[8] = { 0 }, es0[4] = { 0 }, es1[4] = { 0 };
                nvmtl_g1_exec_encode_tex_desc(&t0, et0);
                nvmtl_g1_exec_encode_tex_desc(&t1, et1);
                nvmtl_g1_exec_encode_sampler_desc(&s0, es0);
                nvmtl_g1_exec_encode_sampler_desc(&s1, es1);
                CHECK(memcmp(set0 + 0u, et0, 32u) == 0 && memcmp(set0 + 32u, et1, 32u) == 0 &&
                      memcmp(set0 + 64u, es0, 16u) == 0 && memcmp(set0 + 96u, es1, 16u) == 0,
                      "W15B multitex Set-0 table order: T0@0, T1@32, S0@64, S1@96");
                CHECK(memcmp(set0 + 64u, set0 + 96u, 16u) != 0 && memcmp(set0 + 0u, set0 + 32u, 32u) != 0,
                      "W15B multitex Set-0 descriptors differ (nearest/clamp vs linear/repeat, tex0 vs tex1)");
                const uint64_t last_xf_va = T_VBO_VA + W15B_XF_BASE_OFF + W15B_XF_STRIDE;
                uint32_t v = 0u;
                CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                                       NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 0u, &v) == 0 &&
                      v == (uint32_t)(T_FBO_VA & 0xFFFFFFFFull),
                      "W15B multitex IB: USER_DATA_PS[0] = fragment buffer(0) BDA lo");
                CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                                       NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 8u, &v) == 0 &&
                      v == (uint32_t)(T_SET0_VA & 0xFFFFFFFFull),
                      "W15B multitex IB: USER_DATA_PS[2] = Set-0 table BDA lo");
                CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                                       NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 12u, &v) == 0 &&
                      v == (uint32_t)(T_SET0_VA >> 32),
                      "W15B multitex IB: USER_DATA_PS[3] = Set-0 table BDA hi");
                CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                                       NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 0u, &v) == 0 &&
                      v == (uint32_t)(last_xf_va & 0xFFFFFFFFull),
                      "W15B multitex IB: USER_DATA_GS[0] = sparse buffer(1) BDA lo");
                nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
            }
            rig_destroy(&r);
        }
        free(aux);
    }

    /* ---- Scene 3: depth-tested 3D (D32F LessEqual/write, per-draw cull/winding, clip mode, sparse VS buffer(1)) ---- */
    if (have_vs && have_fs) {
        uint8_t *aux = (uint8_t *)calloc(4096u, 1u);
        if (aux) {
            test_rig r;
            w15b_rig_scene_begin(&r, 128u, 128u, 1, 1.0f);
            if (r.cap) {
                nvmtl_g2_runtime_pipeline pd;
                w15b_realapp_pipe(&pd, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM, NVMTL_G1_MTL_WRITE_MASK_ALL, 0, 0);
                nvmtl_g2_runtime_capture_set_pipeline(r.cap, &pd, vs_ll, fs_ll);
                nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 0u, T_VBO_VA, T_VBO_VA_A, T_NATIVE_VB, 4096ull, 0ull, 0u);
                nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, 0u, T_FBO_VA, T_FBO_VA_A, T_NATIVE_FB, 256ull, 0ull);
                nvmtl_g2_runtime_depth_stencil ds;
                memset(&ds, 0, sizeof ds);
                ds.depth_compare_function = NVMTL_G2_MTL_CMP_LEQUAL;
                ds.depth_write_enable = 1u;
                ds.front_compare = NVMTL_G2_MTL_CMP_ALWAYS;
                ds.back_compare = NVMTL_G2_MTL_CMP_ALWAYS;
                ds.front_read_mask = 0xFFu; ds.front_write_mask = 0xFFu;
                ds.back_read_mask = 0xFFu; ds.back_write_mask = 0xFFu;
                nvmtl_g2_runtime_capture_set_depth_stencil(r.cap, &ds);
                nvmtl_g2_runtime_capture_set_depth_clip_mode(r.cap, NVMTL_G2_MTL_CLIP_CLIP);
                const nvmtl_g2_viewport_t vp = { 0.0f, 0.0f, 128.0f, 128.0f, 0.0f, 1.0f };
                const nvmtl_g2_scissor_t sc = { 0u, 0u, 128u, 128u };
                nvmtl_g2_runtime_capture_set_viewport(r.cap, &vp);
                nvmtl_g2_runtime_capture_set_scissor(r.cap, &sc);
                const uint32_t cull[4] = { NVMTL_G2_MTL_CULL_BACK, NVMTL_G2_MTL_CULL_BACK,
                                           NVMTL_G2_MTL_CULL_FRONT, NVMTL_G2_MTL_CULL_BACK };
                const uint32_t wind[4] = { NVMTL_G2_MTL_WINDING_CCW, NVMTL_G2_MTL_WINDING_CCW,
                                           NVMTL_G2_MTL_WINDING_CW, NVMTL_G2_MTL_WINDING_CW };
                for (uint32_t k = 0u; k < 4u; k++) {
                    nvmtl_g2_runtime_capture_set_cull_mode(r.cap, cull[k]);
                    nvmtl_g2_runtime_capture_set_front_facing_winding(r.cap, wind[k]);
                    const uint64_t off = W15B_XF_BASE_OFF + (uint64_t)k * W15B_XF_STRIDE;
                    nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 1u, T_VBO_VA + off, T_VBO_VA_A + off,
                                                               W15B_NATIVE_XF, 256ull, 0ull, 0u);
                    w15b_record_tri_draw(r.cap, 6u);
                }
                nvmtl_g2_runtime_capture_end(r.cap);
                rig_fill_io(&r);
                r.io.aux_va = T_AUX_VA; r.io.aux_cpu_buf = aux; r.io.aux_cap = 4096u;
                hook_calls = 0;
                nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);
                nvmtl_g2_runtime_stats_reset();
                const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
                if (rc != 0) fprintf(stderr, "W15B mini3d encode failed: %s\n", nvmtl_g2_runtime_last_error());
                CHECK(rc == 0 && r.m.submit_calls == 1 && r.res.draws_emitted == 4u &&
                      r.res.depth_stencil_draws == 4u && hook_calls == 0,
                      "W15B mini3d: D32F LessEqual/write + cull/winding deltas + sparse VS buffer(1) encodes");
                CHECK(r.m.fill_calls >= 1 && r.m.last_fill_elem == 4u &&
                      r.m.last_fill_pattern == 0x3F800000u,
                      "W15B mini3d: D32F clearDepth=1.0 plane fill bridge called with float 1.0 pattern");
                uint32_t v = 0u;
                CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u,
                                       NVMTL_R_028814_PA_SU_SC_MODE_CNTL, &v) == 0 &&
                      (v & NVMTL_G2_S_028814_CULL_BACK(1u)) != 0u &&
                      (v & NVMTL_G2_S_028814_CULL_FRONT(1u)) == 0u,
                      "W15B mini3d IB: final PA_SU_SC_MODE_CNTL reflects per-draw cull-back switch");
                nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
            }
            rig_destroy(&r);
        }
        free(aux);
    }

    /* ---- PS sparse [[buffer(2)]]: metadata map + encode at the declared slot + wrong-slot fail-closed ---- */
    if (have_vs && have_fs) {
        int replaced = 0;
        char *fs_sparse = w15b_replace_once(fs_ll,
            "!\"air.buffer\", !\"air.location_index\", i32 0, i32 1",
            "!\"air.buffer\", !\"air.location_index\", i32 2, i32 1", &replaced);
        CHECK(replaced && fs_sparse != NULL, "W15B PS sparse fixture mutation buffer(0) -> buffer(2)");
        if (replaced && fs_sparse) {
            nvmtl_g1_runtime_compiled_shader fss;
            memset(&fss, 0, sizeof fss);
            const int ok = nvmtl_g2_runtime_compile_graphics_air(fs_sparse, NULLARC_AIR_NIR_STAGE_FRAGMENT, &fss) == 0;
            if (!ok) fprintf(stderr, "W15B PS sparse compile failed: %s\n", nvmtl_g2_runtime_last_compile_error());
            CHECK(ok && fss.has_binding_map == 1u && fss.n_buffers == 1u && fss.buffer_binding[0] == 2u,
                  "W15B PS sparse [[buffer(2)]] compiles with buffer_binding[0]=2");
            if (ok) {
                uint8_t *aux = (uint8_t *)calloc(4096u, 1u);
                if (aux) {
                    test_rig rs;
                    CHECK(w15b_build_premul_scene(&rs, vs_ll, fs_sparse, 2u, 1, 0, aux) == 0 && rs.cap != NULL,
                          "W15B PS sparse scene capture builds");
                    hook_calls = 0;
                    nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);
                    nvmtl_g2_runtime_stats_reset();
                    const int rc = nvmtl_g2_runtime_encode_and_submit(rs.cap, &rs.io, &rs.res);
                    if (rc != 0) fprintf(stderr, "W15B PS sparse encode failed: %s\n", nvmtl_g2_runtime_last_error());
                    CHECK(rc == 0 && rs.res.draws_emitted == 5u && rs.m.submit_calls == 1,
                          "W15B PS sparse buffer(2) encodes with 0 refusals");
                    const uint64_t f2_va = T_FBO_VA + 2ull * 0x1000ull;
                    uint32_t v = 0u;
                    CHECK(test_ib_find_reg(rs.m.last_ib, rs.m.last_ib_dwords, 1u,
                                           NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 0u, &v) == 0 &&
                          v == (uint32_t)(f2_va & 0xFFFFFFFFull),
                          "W15B PS sparse IB: USER_DATA_PS[0] = fragment buffer(2) BDA lo");
                    CHECK(test_ib_find_reg(rs.m.last_ib, rs.m.last_ib_dwords, 1u,
                                           NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 4u, &v) == 0 &&
                          v == (uint32_t)(f2_va >> 32),
                          "W15B PS sparse IB: USER_DATA_PS[1] = fragment buffer(2) BDA hi");
                    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
                    rig_destroy(&rs);

                    /* Wrong slot bound for a sparse PS shader fails closed before ISA registration/submit. */
                    test_rig rw;
                    if (w15b_build_premul_scene(&rw, vs_ll, fs_sparse, 0u, 1, 0, aux) == 0) {
                        nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);
                        nvmtl_g2_runtime_stats_reset();
                        const int wrc = nvmtl_g2_runtime_encode_and_submit(rw.cap, &rw.io, &rw.res);
                        CHECK(wrc == -1 && rw.m.submit_calls == 0 && rw.m.register_calls == 0 &&
                              strstr(nvmtl_g2_runtime_last_error(), "missing declared PS buffer BDA") != NULL,
                              "W15B PS sparse: binding slot 0 instead of declared buffer(2) fails closed");
                    }
                    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
                    rig_destroy(&rw);
                }
                free(aux);
            }
            nvmtl_g1_runtime_compiled_shader_free(&fss);
            free(fs_sparse);
        }
    }

    /* ---- Fail-closed VS sparse binding checks: missing buffer(1) and unexpected extra bound slot ---- */
    if (have_vs && have_fs) {
        uint8_t *aux = (uint8_t *)calloc(4096u, 1u);
        if (aux) {
            test_rig rm;
            if (w15b_build_premul_scene(&rm, vs_ll, fs_ll, 0u, 0, 0, aux) == 0) {
                nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);
                nvmtl_g2_runtime_stats_reset();
                const int rc = nvmtl_g2_runtime_encode_and_submit(rm.cap, &rm.io, &rm.res);
                CHECK(rc == -1 && rm.m.submit_calls == 0 && rm.m.register_calls == 0 &&
                      strstr(nvmtl_g2_runtime_last_error(), "missing declared VS buffer BDA") != NULL,
                      "W15B sparse VS: missing declared [[buffer(1)]] fails closed before ISA/submit");
            }
            nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
            rig_destroy(&rm);

            test_rig re;
            if (w15b_build_premul_scene(&re, vs_ll, fs_ll, 0u, 1, 1, aux) == 0) {
                nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);
                nvmtl_g2_runtime_stats_reset();
                const int rc = nvmtl_g2_runtime_encode_and_submit(re.cap, &re.io, &re.res);
                if (rc != 0) fprintf(stderr, "W15B sparse VS extra slot failed: %s\n", nvmtl_g2_runtime_last_error());
                CHECK(rc == 0 && re.m.submit_calls == 1 && re.res.draws_emitted == 5u,
                      "W15B sparse VS: unexpected extra bound slot 2 is pruned (Metal semantics)");
            }
            nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
            rig_destroy(&re);
        }
        free(aux);
    }

    /* ---- Metadata-level breadth + fail-closed: sparse [[buffer(9)]] is valid; [[buffer(31)]] is out of range ---- */
    if (have_vs) {
        int replaced9 = 0;
        char *vs_b9 = w15b_replace_once(vs_ll,
            "!\"air.buffer\", !\"air.location_index\", i32 1, i32 1",
            "!\"air.buffer\", !\"air.location_index\", i32 9, i32 1", &replaced9);
        CHECK(replaced9 && vs_b9 != NULL, "W15B VS sparse fixture mutation buffer(1) -> buffer(9)");
        if (replaced9 && vs_b9) {
            nvmtl_g1_runtime_compiled_shader b9;
            memset(&b9, 0, sizeof b9);
            const int ok9 = nvmtl_g2_runtime_compile_graphics_air(vs_b9, NULLARC_AIR_NIR_STAGE_VERTEX, &b9) == 0;
            if (!ok9) fprintf(stderr, "W15B VS buffer(9) compile failed: %s\n", nvmtl_g2_runtime_last_compile_error());
            CHECK(ok9 && b9.has_binding_map == 1u && b9.n_buffers == 1u && b9.buffer_binding[0] == 9u,
                  "W15B VS sparse [[buffer(9)]] compiles (Metal buffer indices 0..30 admitted)");
            nvmtl_g1_runtime_compiled_shader_free(&b9);
            free(vs_b9);
        }

        int replaced = 0;
        char *vs_bad = w15b_replace_once(vs_ll,
            "!\"air.buffer\", !\"air.location_index\", i32 1, i32 1",
            "!\"air.buffer\", !\"air.location_index\", i32 31, i32 1", &replaced);
        CHECK(replaced && vs_bad != NULL, "W15B VS out-of-range fixture mutation buffer(1) -> buffer(31)");
        if (replaced && vs_bad) {
            nvmtl_g1_runtime_compiled_shader bad;
            memset(&bad, 0, sizeof bad);
            CHECK(nvmtl_g2_runtime_compile_graphics_air(vs_bad, NULLARC_AIR_NIR_STAGE_VERTEX, &bad) == -1,
                  "W15B VS [[buffer(31)]] beyond the Metal buffer range fails closed at compile");
            CHECK(nvmtl_g2_runtime_last_compile_error()[0] != '\0',
                  "W15B VS out-of-range compile reject preserves a non-empty diagnostic");
            free(vs_bad);
        }
    }

    nvmtl_g1_runtime_compiled_shader_free(&vs);
    nvmtl_g1_runtime_compiled_shader_free(&fs);
    nvmtl_g1_runtime_compiled_shader_free(&mt);
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    nvmtl_air_nir_loader_reset();
    free(vs_ll); free(fs_ll); free(mt_ll);
    g2_test_env_restore(&env_cache);
    g2_test_env_restore(&env_dylib);
    g2_test_env_restore(&env_gfx);
    g2_test_env_restore(&env_g2);

    printf("W15B_REALAPP_REAL_DYLIB checks=%d failed=%d\n", g_pass - pass_before, g_fail - fail_before);
}

/* ---- Wave 15C (Item 264): REAL nvmtl_native_async_register_shader + REAL dylib + MTLLoadActionClear ------------ *
 *
 * Live Gate S2-1 fell back 45/45 CBs with "color clear reference ISA registration failed": g2_rt_emit_color_clear_prefix()
 * registers the checked-in G0 clear shaders (k_ref_fullscreen_ngg_vs_isa[34], k_ref_solid_ps_isa[12]) through the
 * real io->register_isa -> nvmtl_native_async_register_shader(), which used to require isa[dwords-1] == s_endpgm even
 * though those shaders end in s_endpgm + 5x s_code_end (0xBF9F0000) instruction-prefetch padding. This suite wires
 * the REAL nvmtl_native_async runtime (register_shader + submit_raw_ib_ip over a pure host-memory mock transport) into
 * the G2 runtime for all five real-app scenes (every one uses MTLLoadActionClear) with the REAL Graphics ABI v2 dylib;
 * the AIR fixtures are the checked-in equivalents of the probe's embedded MSL shaders. */

#define W15C_MOCK_MAX_BOS 160
#define W15C_ASYNC_LOW_BASE  0x0000000200000000ull
#define W15C_ASYNC_LOW_LAST  (W15C_ASYNC_LOW_BASE + 0x40000000ull)
#define W15C_ASYNC_HIGH_BASE 0xFFFF800000000000ull
#define W15C_ASYNC_HIGH_LAST (W15C_ASYNC_HIGH_BASE + 0x40000000ull)
#define W15C_REG_HIST 32

typedef struct {
    pthread_mutex_t lock;
    uint32_t next_handle;
    uint64_t next_seqno, retired_seqno, submit_count;
    uint32_t live_bos;
    uint64_t low_next, high_next;
    struct { uint32_t handle; uint64_t gpu_va, size; void *mem; int live; } bo[W15C_MOCK_MAX_BOS];
    uint32_t n_bo;
} w15c_bo_mock;

typedef struct {
    nvmtl_native_async *rt;
    mock_submit_ctx *m;
    uint32_t n_reg_calls;
    uint32_t reg_dwords[W15C_REG_HIST];
    uint64_t reg_va[W15C_REG_HIST];
    int submit_failures;
    int wait_failures;
} w15c_async_ctx;

static uint64_t w15c_align_up(uint64_t v, uint64_t a)
{
    if (!a) a = 4096u;
    return (v + a - 1u) & ~(a - 1u);
}

static void w15c_mock_init(w15c_bo_mock *m)
{
    memset(m, 0, sizeof *m);
    pthread_mutex_init(&m->lock, NULL);
    m->low_next = W15C_ASYNC_LOW_BASE;
    m->high_next = W15C_ASYNC_HIGH_BASE;
}

static void w15c_mock_destroy(w15c_bo_mock *m)
{
    if (!m) return;
    for (uint32_t i = 0u; i < m->n_bo; i++)
        if (m->bo[i].live) { free(m->bo[i].mem); m->bo[i].live = 0; }
    pthread_mutex_destroy(&m->lock);
}

static int w15c_alloc_window(void *ctx, uint64_t size, uint32_t align, uint32_t domain, int high,
                             uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size)
{
    w15c_bo_mock *m = (w15c_bo_mock *)ctx;
    (void)domain;
    if (!m || !size || !handle || !gpu_va || !out_size) return 0;
    pthread_mutex_lock(&m->lock);
    if (m->n_bo >= W15C_MOCK_MAX_BOS) { pthread_mutex_unlock(&m->lock); return 0; }
    const uint64_t rounded = w15c_align_up(size, 4096u);
    const uint64_t step = align < 0x10000u ? 0x10000u : (uint64_t)align;
    const uint64_t base = high ? m->high_next : m->low_next;
    const uint64_t last = high ? W15C_ASYNC_HIGH_LAST : W15C_ASYNC_LOW_LAST;
    const uint64_t va = w15c_align_up(base, step);
    if (va + rounded - 1u < va || va + rounded - 1u > last) { pthread_mutex_unlock(&m->lock); return 0; }
    void *mem = calloc(1u, (size_t)rounded);
    if (!mem) { pthread_mutex_unlock(&m->lock); return 0; }
    const uint32_t h = ++m->next_handle;
    m->bo[m->n_bo].handle = h;
    m->bo[m->n_bo].gpu_va = va;
    m->bo[m->n_bo].size = rounded;
    m->bo[m->n_bo].mem = mem;
    m->bo[m->n_bo].live = 1;
    m->n_bo++;
    if (high) m->high_next = w15c_align_up(va + rounded, 0x10000u);
    else m->low_next = w15c_align_up(va + rounded, 0x10000u);
    m->live_bos++;
    pthread_mutex_unlock(&m->lock);
    *handle = h; *gpu_va = va; *out_size = rounded;
    return 1;
}

static int w15c_bo_alloc_cb(void *ctx, uint64_t size, uint32_t align, uint32_t domain,
                            uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size)
{
    return w15c_alloc_window(ctx, size, align, domain, 0, handle, gpu_va, out_size);
}

static int w15c_bo_free_cb(void *ctx, uint32_t handle)
{
    w15c_bo_mock *m = (w15c_bo_mock *)ctx;
    if (!m || !handle) return 0;
    pthread_mutex_lock(&m->lock);
    for (uint32_t i = 0u; i < m->n_bo; i++) {
        if (m->bo[i].live && m->bo[i].handle == handle) {
            free(m->bo[i].mem); m->bo[i].mem = NULL; m->bo[i].live = 0;
            if (m->live_bos) m->live_bos--;
            pthread_mutex_unlock(&m->lock);
            return 1;
        }
    }
    pthread_mutex_unlock(&m->lock);
    return 0;
}

static void *w15c_cpu_map_cb(void *ctx, uint32_t handle)
{
    w15c_bo_mock *m = (w15c_bo_mock *)ctx;
    if (!m || !handle) return NULL;
    void *mem = NULL;
    pthread_mutex_lock(&m->lock);
    for (uint32_t i = 0u; i < m->n_bo; i++)
        if (m->bo[i].live && m->bo[i].handle == handle) { mem = m->bo[i].mem; break; }
    pthread_mutex_unlock(&m->lock);
    return mem;
}

static const uint8_t *w15c_mock_bytes_at(w15c_bo_mock *m, uint64_t gpu_va, uint64_t *size_out)
{
    const uint8_t *mem = NULL;
    if (size_out) *size_out = 0u;
    if (!m) return NULL;
    pthread_mutex_lock(&m->lock);
    for (uint32_t i = 0u; i < m->n_bo; i++) {
        if (m->bo[i].live && gpu_va >= m->bo[i].gpu_va && gpu_va < m->bo[i].gpu_va + m->bo[i].size) {
            mem = (const uint8_t *)m->bo[i].mem + (size_t)(gpu_va - m->bo[i].gpu_va);
            if (size_out) *size_out = m->bo[i].size - (gpu_va - m->bo[i].gpu_va);
            break;
        }
    }
    pthread_mutex_unlock(&m->lock);
    return mem;
}

static int w15c_ctx_create_cb(void *ctx, uint32_t *ctx_id)
{
    (void)ctx;
    if (!ctx_id) return 0;
    *ctx_id = 1u;
    return 1;
}

static int w15c_transport_submit_cb(void *ctx, uint32_t ctx_id, uint64_t ib_gpu_va, uint32_t ib_dwords,
                                    nvmtl_pm4_ip_type ip, uint64_t *seqno)
{
    w15c_bo_mock *m = (w15c_bo_mock *)ctx;
    if (!m || !seqno || ctx_id != 1u || !ib_dwords || (ib_gpu_va & 3u) || ip != NVMTL_PM4_IP_GFX) return 0;
    pthread_mutex_lock(&m->lock);
    m->submit_count++;
    const uint64_t seq = ++m->next_seqno;
    m->retired_seqno = seq; /* auto-retire so nvmtl_native_async_wait() returns immediately */
    pthread_mutex_unlock(&m->lock);
    *seqno = seq;
    return 1;
}

static int w15c_transport_wait_cb(void *ctx, uint64_t seqno, uint64_t timeout_ns, int *retired)
{
    w15c_bo_mock *m = (w15c_bo_mock *)ctx;
    (void)timeout_ns;
    if (!m || !retired) return 0;
    pthread_mutex_lock(&m->lock);
    *retired = (seqno && seqno <= m->retired_seqno) ? 1 : 0;
    pthread_mutex_unlock(&m->lock);
    return 1;
}

/* io->register_isa == the real VMID-B shader pool (nvmtl_native_async_register_shader), exactly what
 * nvmtl_render_io_register_isa() does live. */
static int w15c_register_isa(void *ctx, const uint32_t *isa, uint32_t dwords, uint64_t *out_va)
{
    w15c_async_ctx *c = (w15c_async_ctx *)ctx;
    if (!c || !c->rt || !isa || !dwords || !out_va) return -1;
    uint64_t va = 0ull;
    if (nvmtl_native_async_register_shader(c->rt, isa, dwords, &va) != 0) return -1;
    if (va == 0ull || (va & (NVMTL_PM4_ISA_ALIGN - 1u)) != 0ull) return -1;
    if (c->n_reg_calls < W15C_REG_HIST) {
        c->reg_dwords[c->n_reg_calls] = dwords;
        c->reg_va[c->n_reg_calls] = va;
    }
    c->n_reg_calls++;
    *out_va = va;
    return 0;
}

static int w15c_alloc_scratch(void *ctx, uint32_t bpw, uint32_t waves, uint64_t *out_va, uint32_t *out_bytes)
{
    w15c_async_ctx *c = (w15c_async_ctx *)ctx;
    return mock_alloc_scratch(c ? c->m : NULL, bpw, waves, out_va, out_bytes);
}

static int w15c_fill_native(void *ctx, void *native_buf, uint64_t byte_offset, uint64_t bytes,
                            uint32_t elem_bytes, uint32_t pattern)
{
    w15c_async_ctx *c = (w15c_async_ctx *)ctx;
    return mock_fill_native(c ? c->m : NULL, native_buf, byte_offset, bytes, elem_bytes, pattern);
}

/* io->submit_ib: record the IB in the mock submit ctx AND submit it through the real async raw-IB path
 * (tail-NOP sentinel, NVMTL_NATIVE_ASYNC_IB_DWORDS bound, VMID-A poison scan, transport submit + wait). */
static int w15c_submit_ib(void *ctx, const uint32_t *ib, uint32_t dwords,
                          const uint64_t *poison_va, const uint64_t *poison_size, uint32_t n_poison,
                          uint64_t *out_seqno)
{
    w15c_async_ctx *c = (w15c_async_ctx *)ctx;
    if (!c || !c->rt || !c->m) return -1;
    uint64_t mock_seq = 0ull;
    if (mock_submit_ib(c->m, ib, dwords, poison_va, poison_size, n_poison, &mock_seq) != 0) return -1;
    uint64_t seqno = 0ull;
    const nvmtl_pm4_status st = nvmtl_native_async_submit_raw_ib_ip(
        c->rt, ib, (size_t)dwords, poison_va, poison_size, n_poison,
        NULL, 0, NULL, 0, NULL, NULL, NVMTL_PM4_IP_GFX, &seqno);
    if (st != NVMTL_PM4_OK) { c->submit_failures++; return -1; }
    if (nvmtl_native_async_wait(c->rt, 2000000000ull) != 0) { c->wait_failures++; return -1; }
    if (out_seqno) *out_seqno = seqno;
    return 0;
}

static void w15c_install_real_io(test_rig *r, w15c_async_ctx *c)
{
    r->io.register_isa = w15c_register_isa;
    r->io.alloc_scratch = w15c_alloc_scratch;
    r->io.submit_ib = w15c_submit_ib;
    r->io.fill_native = w15c_fill_native;
    r->io.ctx = c;
}

/* Multitexture real-app scene (realapp_vs + multitex_fs): 2 textures + 2 samplers + setFragmentBytes,
 * MTLLoadActionClear on the 128x128 BGRA8 RT, 2 draws. */
static int w15c_build_multitex_scene(test_rig *r, const char *vs_ll, const char *mt_ll,
                                     uint8_t *aux, uint8_t set0[256])
{
    w15b_rig_scene_begin(r, 128u, 128u, 0, 1.0f);
    if (!r->cap) return -1;
    nvmtl_g1_surface_desc t0, t1;
    w15b_fill_surface(&t0, 21u, 0xFFFF800000400000ull, 0x000100400000ull, NVMTL_G1_FMT_RGBA8_UNORM);
    w15b_fill_surface(&t1, 22u, 0xFFFF800000440000ull, 0x000100440000ull, NVMTL_G1_FMT_RGBA8_UNORM);
    nvmtl_g1_sampler_desc s0, s1;
    memset(&s0, 0, sizeof s0);
    s0.min_filter = NVMTL_G1_FILTER_NEAREST; s0.mag_filter = NVMTL_G1_FILTER_NEAREST;
    s0.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE; s0.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    s0.max_anisotropy = 1u;
    memset(&s1, 0, sizeof s1);
    s1.min_filter = NVMTL_G1_FILTER_LINEAR; s1.mag_filter = NVMTL_G1_FILTER_LINEAR;
    s1.address_u = NVMTL_G1_WRAP_REPEAT; s1.address_v = NVMTL_G1_WRAP_REPEAT;
    s1.max_anisotropy = 1u;
    nvmtl_g2_runtime_pipeline pd;
    w15b_realapp_pipe(&pd, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM, NVMTL_G1_MTL_WRITE_MASK_ALL, 1, 0);
    nvmtl_g2_runtime_capture_set_pipeline(r->cap, &pd, vs_ll, mt_ll);
    nvmtl_g2_runtime_capture_set_vertex_buffer(r->cap, 0u, T_VBO_VA, T_VBO_VA_A, T_NATIVE_VB, 4096ull, 0ull, 0u);
    nvmtl_g2_runtime_capture_set_fragment_buffer(r->cap, 0u, T_FBO_VA, T_FBO_VA_A, T_NATIVE_FB, 256ull, 0ull);
    const nvmtl_g2_viewport_t vp = { 0.0f, 0.0f, 128.0f, 128.0f, 0.0f, 1.0f };
    const nvmtl_g2_scissor_t sc = { 0u, 0u, 128u, 128u };
    nvmtl_g2_runtime_capture_set_viewport(r->cap, &vp);
    nvmtl_g2_runtime_capture_set_scissor(r->cap, &sc);
    nvmtl_g2_runtime_capture_set_cull_mode(r->cap, NVMTL_G2_MTL_CULL_NONE);
    nvmtl_g2_runtime_capture_set_front_facing_winding(r->cap, NVMTL_G2_MTL_WINDING_CCW);
    nvmtl_g2_runtime_capture_set_frag_texture(r->cap, 0u, &t0);
    nvmtl_g2_runtime_capture_set_frag_texture(r->cap, 1u, &t1);
    nvmtl_g2_runtime_capture_set_frag_sampler(r->cap, 0u, &s0);
    nvmtl_g2_runtime_capture_set_frag_sampler(r->cap, 1u, &s1);
    for (uint32_t d = 0u; d < 2u; d++) {
        const uint64_t off = W15B_XF_BASE_OFF + (uint64_t)d * W15B_XF_STRIDE;
        nvmtl_g2_runtime_capture_set_vertex_buffer(r->cap, 1u, T_VBO_VA + off, T_VBO_VA_A + off,
                                                   W15B_NATIVE_XF, 256ull, 0ull, 0u);
        w15b_record_tri_draw(r->cap, 6u);
    }
    nvmtl_g2_runtime_capture_end(r->cap);
    rig_fill_io(r);
    r->io.aux_va = T_AUX_VA; r->io.aux_cpu_buf = aux; r->io.aux_cap = 4096u;
    r->io.set0_va = T_SET0_VA; r->io.set0_cpu_buf = set0; r->io.set0_cap = 256u;
    return 0;
}

/* mini3d real-app scene (realapp_vs + ui_color_fs): Depth32Float LOAD_CLEAR clearDepth=1.0, LessEqual +
 * depth write, per-draw cull Back/Front + CW/CCW winding, clip mode, 4 draws. */
static int w15c_build_mini3d_scene(test_rig *r, const char *vs_ll, const char *fs_ll, uint8_t *aux)
{
    w15b_rig_scene_begin(r, 128u, 128u, 1, 1.0f);
    if (!r->cap) return -1;
    nvmtl_g2_runtime_pipeline pd;
    w15b_realapp_pipe(&pd, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM, NVMTL_G1_MTL_WRITE_MASK_ALL, 0, 0);
    nvmtl_g2_runtime_capture_set_pipeline(r->cap, &pd, vs_ll, fs_ll);
    nvmtl_g2_runtime_capture_set_vertex_buffer(r->cap, 0u, T_VBO_VA, T_VBO_VA_A, T_NATIVE_VB, 4096ull, 0ull, 0u);
    nvmtl_g2_runtime_capture_set_fragment_buffer(r->cap, 0u, T_FBO_VA, T_FBO_VA_A, T_NATIVE_FB, 256ull, 0ull);
    nvmtl_g2_runtime_depth_stencil ds;
    memset(&ds, 0, sizeof ds);
    ds.depth_compare_function = NVMTL_G2_MTL_CMP_LEQUAL;
    ds.depth_write_enable = 1u;
    ds.front_compare = NVMTL_G2_MTL_CMP_ALWAYS;
    ds.back_compare = NVMTL_G2_MTL_CMP_ALWAYS;
    ds.front_read_mask = 0xFFu; ds.front_write_mask = 0xFFu;
    ds.back_read_mask = 0xFFu; ds.back_write_mask = 0xFFu;
    nvmtl_g2_runtime_capture_set_depth_stencil(r->cap, &ds);
    nvmtl_g2_runtime_capture_set_depth_clip_mode(r->cap, NVMTL_G2_MTL_CLIP_CLIP);
    const nvmtl_g2_viewport_t vp = { 0.0f, 0.0f, 128.0f, 128.0f, 0.0f, 1.0f };
    const nvmtl_g2_scissor_t sc = { 0u, 0u, 128u, 128u };
    nvmtl_g2_runtime_capture_set_viewport(r->cap, &vp);
    nvmtl_g2_runtime_capture_set_scissor(r->cap, &sc);
    const uint32_t cull[4] = { NVMTL_G2_MTL_CULL_BACK, NVMTL_G2_MTL_CULL_BACK,
                               NVMTL_G2_MTL_CULL_FRONT, NVMTL_G2_MTL_CULL_BACK };
    const uint32_t wind[4] = { NVMTL_G2_MTL_WINDING_CCW, NVMTL_G2_MTL_WINDING_CCW,
                               NVMTL_G2_MTL_WINDING_CW, NVMTL_G2_MTL_WINDING_CW };
    for (uint32_t k = 0u; k < 4u; k++) {
        nvmtl_g2_runtime_capture_set_cull_mode(r->cap, cull[k]);
        nvmtl_g2_runtime_capture_set_front_facing_winding(r->cap, wind[k]);
        const uint64_t off = W15B_XF_BASE_OFF + (uint64_t)k * W15B_XF_STRIDE;
        nvmtl_g2_runtime_capture_set_vertex_buffer(r->cap, 1u, T_VBO_VA + off, T_VBO_VA_A + off,
                                                   W15B_NATIVE_XF, 256ull, 0ull, 0u);
        w15b_record_tri_draw(r->cap, 6u);
    }
    nvmtl_g2_runtime_capture_end(r->cap);
    rig_fill_io(r);
    r->io.aux_va = T_AUX_VA; r->io.aux_cpu_buf = aux; r->io.aux_cap = 4096u;
    return 0;
}

/* First CONTEXT_CONTROL after offset 0: the pass preamble that follows the G0 color-clear prefix. */
static size_t w15c_find_second_context_control(const uint32_t *ib, size_t ndw)
{
    size_t pos = 0u;
    int seen = 0;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (payload > ndw - pos - 1u) return ndw;
        if (op == NVMTL_GFX11_PKT3_CONTEXT_CONTROL) {
            if (seen) return pos;
            seen = 1;
        }
        pos += 1u + (size_t)payload;
    }
    return ndw;
}

/* First PS user data write in the IB (the G0 color-clear draw's RGBA clear color in SPI_SHADER_USER_DATA_PS_0..3). */
static int w15c_find_clear_color_ps_ud(const uint32_t *ib, size_t ndw, uint32_t out[4])
{
    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (payload > ndw - pos - 1u) return -1;
        if (op == NVMTL_GFX11_PKT3_SET_SH_REG && payload >= 5u) {
            const uint32_t base = NVMTL_GFX11_SH_REG_BASE + ((ib[pos + 1u] & 0xFFFFu) << 2);
            if (base == NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 && payload - 1u == 4u) {
                for (uint32_t i = 0u; i < 4u; i++) out[i] = ib[pos + 2u + i];
                return 0;
            }
        }
        pos += 1u + (size_t)payload;
    }
    return -1;
}

static void test_wave15c_realapp_color_clear_real_register_shader(void)
{
    const char *dylib = getenv("NVMTL_G2_TEST_DYLIB");
    if (!dylib || !dylib[0] || access(dylib, R_OK) != 0) {
        printf("W15C_COLOR_CLEAR_REAL_REGISTER_SHADER: skipped (set NVMTL_G2_TEST_DYLIB to a Graphics ABI v2 dylib)\n");
        return;
    }
    const int pass_before = g_pass;
    const int fail_before = g_fail;

    g2_test_env env_g2, env_gfx, env_dylib, env_cache;
    g2_test_env_save(&env_g2, NVMTL_G2_ENV_AIR_NIR);
    g2_test_env_save(&env_gfx, "NVMTL_AIR_GRAPHICS_COMPILER");
    g2_test_env_save(&env_dylib, "NVMTL_AIR_NIR_DYLIB");
    g2_test_env_save(&env_cache, "NVMTL_AIR_NIR_CACHE");
    setenv(NVMTL_G2_ENV_AIR_NIR, "1", 1);
    unsetenv("NVMTL_AIR_GRAPHICS_COMPILER");
    setenv("NVMTL_AIR_NIR_DYLIB", dylib, 1);
    setenv("NVMTL_AIR_NIR_CACHE", "0", 1);
    nvmtl_air_nir_loader_reset();

    char *vs_ll = g2_test_read_text("tests/fixtures/stage3_air/wave15b_realapp_vs.ll");
    char *fs_ll = g2_test_read_text("tests/fixtures/stage3_air/wave15b_realapp_fs_tint.ll");
    char *mt_ll = g2_test_read_text("tests/fixtures/stage3_air/wave15_ps_multitex.ll");
    if (!vs_ll || !fs_ll || !mt_ll) {
        printf("W15C_COLOR_CLEAR_REAL_REGISTER_SHADER: skipped (fixtures not found relative to cwd)\n");
        free(vs_ll); free(fs_ll); free(mt_ll);
        nvmtl_air_nir_loader_reset();
        g2_test_env_restore(&env_cache);
        g2_test_env_restore(&env_dylib);
        g2_test_env_restore(&env_gfx);
        g2_test_env_restore(&env_g2);
        return;
    }

    /* The checked-in G2 clear reference shaders: s_endpgm + 5x s_code_end (0xBF9F0000) padding. */
    nvmtl_gfx11_ref_shader vs_ref, ps_ref;
    nvmtl_gfx11_get_ref_fullscreen_ngg_vs(&vs_ref);
    nvmtl_gfx11_get_ref_solid_ps(&ps_ref);
    CHECK(vs_ref.ndw == 34u && vs_ref.dwords[28] == NVMTL_GFX11_S_ENDPGM &&
          vs_ref.dwords[33] == NVMTL_GFX11_S_CODE_END,
          "W15C: ref clear NGG-VS is 34 dw with s_endpgm at 28 + 5x s_code_end pad");
    CHECK(ps_ref.ndw == 12u && ps_ref.dwords[6] == NVMTL_GFX11_S_ENDPGM &&
          ps_ref.dwords[11] == NVMTL_GFX11_S_CODE_END,
          "W15C: ref clear solid PS is 12 dw with s_endpgm at 6 + 5x s_code_end pad");

    w15c_bo_mock hm;
    w15c_mock_init(&hm);
    nvmtl_pm4_transport tr;
    memset(&tr, 0, sizeof tr);
    tr.bo_alloc = w15c_bo_alloc_cb; tr.bo_free = w15c_bo_free_cb; tr.ctx_create = w15c_ctx_create_cb;
    tr.submit_ib = w15c_transport_submit_cb; tr.wait_seq = w15c_transport_wait_cb; tr.ctx = &hm;
    const nvmtl_native_async_maps maps = { w15c_alloc_window, w15c_cpu_map_cb, &hm };
    nvmtl_native_async *rt = NULL;
    CHECK(nvmtl_native_async_open(&rt, tr, maps, W15C_ASYNC_LOW_BASE, W15C_ASYNC_LOW_LAST,
                                  W15C_ASYNC_HIGH_BASE, W15C_ASYNC_HIGH_LAST, 1000000000ull) == 0 && rt != NULL,
          "W15C: real nvmtl_native_async runtime opens over host-mock transport");

    uint8_t *aux = (uint8_t *)calloc(4096u, 1u);
    CHECK(aux != NULL, "W15C: aux staging buffer allocated");

    static const char *const scene_names[5] = {
        "ui_premul_stack", "ui_straight_alpha", "ui_additive_glow", "multitex_quad", "mini3d_transformed"
    };
    static const uint32_t scene_draws[5] = { 5u, 2u, 2u, 2u, 4u };
    static const float scene_clear_alpha[5] = { 0.0f, 1.0f, 1.0f, 1.0f, 1.0f };
    static const uint32_t scene_reg_calls[5] = { 6u, 4u, 4u, 4u, 4u };

    uint64_t clear_vs_va = 0ull, clear_ps_va = 0ull;
    uint32_t total_draws = 0u, total_reg_calls = 0u, cues = 0u;
    int hook_calls = 0;

    if (rt && aux) {
        nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);
        for (int scene = 0; scene < 5; scene++) {
            test_rig r;
            memset(&r, 0, sizeof r);
            uint8_t set0[256];
            memset(set0, 0, sizeof set0);
            int built = -1;
            if (scene == 0) built = w15b_build_premul_scene(&r, vs_ll, fs_ll, 0u, 1, 0, aux);
            else if (scene == 1) built = w15b_build_blend_scene(&r, vs_ll, fs_ll,
                NVMTL_G2_MTL_BLEND_SOURCE_ALPHA, NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA,
                NVMTL_G2_MTL_BLEND_ONE, NVMTL_G2_MTL_BLEND_ONE_MINUS_SOURCE_ALPHA, 0, aux);
            else if (scene == 2) built = w15b_build_blend_scene(&r, vs_ll, fs_ll,
                NVMTL_G2_MTL_BLEND_ONE, NVMTL_G2_MTL_BLEND_ONE,
                NVMTL_G2_MTL_BLEND_ONE, NVMTL_G2_MTL_BLEND_ONE, 1, aux);
            else if (scene == 3) built = w15c_build_multitex_scene(&r, vs_ll, mt_ll, aux, set0);
            else built = w15c_build_mini3d_scene(&r, vs_ll, fs_ll, aux);
            CHECK(built == 0 && r.cap != NULL, "W15C: real-app scene capture builds");
            if (built != 0 || !r.cap) { rig_destroy(&r); continue; }

            w15c_async_ctx c;
            memset(&c, 0, sizeof c);
            c.rt = rt;
            c.m = &r.m;
            w15c_install_real_io(&r, &c);
            nvmtl_g2_runtime_stats_reset();
            hook_calls = 0;
            const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
            if (rc != 0)
                fprintf(stderr, "W15C %s encode failed: %s\n", scene_names[scene], nvmtl_g2_runtime_last_error());
            CHECK(rc == 0 && r.m.submit_calls == 1 && hook_calls == 0,
                  "W15C: MTLLoadActionClear real-app scene encodes+submits with real register_shader + real dylib");
            CHECK(r.res.clear_emitted == 1u && r.res.draws_emitted == scene_draws[scene],
                  "W15C: clear_emitted=1 and exact real-app draw count");
            CHECK(r.res.ib_dwords == r.m.last_ib_dwords &&
                  r.res.ib_dwords <= NVMTL_NATIVE_ASYNC_IB_DWORDS &&
                  r.m.last_tail0 == NVMTL_PM4_VERIFIED_CLEAR_NOP &&
                  r.m.last_tail1 == NVMTL_PM4_VERIFIED_CLEAR_NOP,
                  "W15C: combined clear+G2 IB fits NVMTL_NATIVE_ASYNC_IB_DWORDS with verified tail NOPs");
            CHECK(c.submit_failures == 0 && c.wait_failures == 0 && hm.submit_count == (uint64_t)(scene + 1),
                  "W15C: nvmtl_native_async_submit_raw_ib_ip accepted the IP_GFX IB (no refusals)");
            nvmtl_g2_runtime_stats rst;
            nvmtl_g2_runtime_stats_get(&rst);
            CHECK(rst.g2_submits == 1ull && rst.g2_fallbacks == 0ull && rst.g2_clear_passes == 1ull &&
                  rst.g2_air_nir_hits >= 2ull && rst.g2_air_nir_fallbacks == 0ull,
                  "W15C: G2 telemetry counts one clear pass, zero fallbacks and real-dylib AIR hits");

            total_draws += r.res.draws_emitted;
            total_reg_calls += c.n_reg_calls;
            CHECK(c.n_reg_calls == scene_reg_calls[scene],
                  "W15C: expected number of register_isa calls (compiled shaders + 2 clear ref shaders)");

            /* The last two registrations of every pass are the G0 reference clear VS (34 dw) and PS (12 dw). */
            if (c.n_reg_calls >= 2u) {
                const uint32_t n = c.n_reg_calls;
                const uint64_t vs_va = c.reg_va[n - 2u], ps_va = c.reg_va[n - 1u];
                CHECK(c.reg_dwords[n - 2u] == 34u && c.reg_dwords[n - 1u] == 12u,
                      "W15C: clear prefix registers ref NGG-VS (34 dw) then ref solid PS (12 dw)");
                CHECK((vs_va & (NVMTL_GFX11_ISA_ALIGN - 1u)) == 0ull &&
                      (ps_va & (NVMTL_GFX11_ISA_ALIGN - 1u)) == 0ull &&
                      vs_va != 0ull && ps_va != 0ull && vs_va != ps_va,
                      "W15C: clear ref shader VAs are distinct, non-zero and 256B aligned");
                if (clear_vs_va == 0ull) { clear_vs_va = vs_va; clear_ps_va = ps_va; }
                CHECK(vs_va == clear_vs_va && ps_va == clear_ps_va,
                      "W15C: content-addressed shader pool reuses the same clear ref VAs across scenes");
                uint64_t sz = 0;
                const uint8_t *bvs = w15c_mock_bytes_at(&hm, vs_va, &sz);
                CHECK(bvs != NULL && sz >= 34ull * 4ull &&
                      memcmp(bvs, vs_ref.dwords, 34u * 4u) == 0,
                      "W15C: VMID-B BO holds the FULL 34-dw ref VS incl. 5x s_code_end padding (untruncated)");
                const uint8_t *bps = w15c_mock_bytes_at(&hm, ps_va, &sz);
                CHECK(bps != NULL && sz >= 12ull * 4ull &&
                      memcmp(bps, ps_ref.dwords, 12u * 4u) == 0,
                      "W15C: VMID-B BO holds the FULL 12-dw ref PS incl. 5x s_code_end padding (untruncated)");
            }

            /* Combined IB: clear prefix draw (3-vertex fullscreen tri) + exact scene draws. */
            CHECK(r.m.last_ib != NULL &&
                  test_ib_count_op(r.m.last_ib, r.m.last_ib_dwords, NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) ==
                      scene_draws[scene] + 1u,
                  "W15C: IB carries one G0 clear draw plus the exact G2 scene draws");
            const size_t pass_start = r.m.last_ib ? w15c_find_second_context_control(r.m.last_ib, r.m.last_ib_dwords - 2u)
                                                  : 0u;
            CHECK(r.m.last_ib != NULL && r.m.last_ib[0] == NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_CONTEXT_CONTROL, 2u) &&
                  pass_start > 0u && pass_start < r.m.last_ib_dwords - 2u,
                  "W15C: combined IB is clear prefix (CONTEXT_CONTROL at 0) followed by a self-contained G2 pass");
            if (pass_start > 0u && pass_start < r.m.last_ib_dwords - 2u && r.m.last_ib) {
                nvmtl_gfx11_validate_info pinfo;
                memset(&pinfo, 0, sizeof pinfo);
                CHECK(nvmtl_pm4_gfx11_render_validate_ib(r.m.last_ib, pass_start, &pinfo) == NVMTL_GFX11_RENDER_OK &&
                      pinfo.draw_count == 1u,
                      "W15C: clear prefix slice passes nvmtl_pm4_gfx11_render_validate_ib (1 draw)");
                nvmtl_g2_validate_info_t ginfo;
                memset(&ginfo, 0, sizeof ginfo);
                const size_t pass_ndw = (r.m.last_ib_dwords - 2u) - pass_start;
                CHECK(nvmtl_g2_validate_ib_ex(r.m.last_ib + pass_start, pass_ndw, 0, 1, &ginfo) == NVMTL_G2_OK &&
                      ginfo.draw_auto_count == scene_draws[scene],
                      "W15C: G2 pass slice passes the core G2 validator (exact scene draws)");
                /* Clear color reaches the G0 solid PS user SGPRs in RGBA order. */
                uint32_t ps_ud[4] = { 0u, 0u, 0u, 0u };
                CHECK(w15c_find_clear_color_ps_ud(r.m.last_ib, pass_start, ps_ud) == 0 &&
                      ps_ud[0] == g2_test_f32_bits(0.1f) && ps_ud[1] == g2_test_f32_bits(0.1f) &&
                      ps_ud[2] == g2_test_f32_bits(0.1f) && ps_ud[3] == g2_test_f32_bits(scene_clear_alpha[scene]),
                      "W15C: clear prefix PS user data carries the exact clear RGBA color");
            }
            /* Metal viewport Y convention in the emitted G2 pass: PA_CL_VPORT_YSCALE = -half_h (-64 for 128). */
            uint32_t yv = 0u;
            CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u,
                                   NVMTL_R_028444_PA_CL_VPORT_YSCALE, &yv) == 0 &&
                  yv == g2_test_f32_bits(-64.0f),
                  "W15C: G2 pass emits PA_CL_VPORT_YSCALE = -64 (Metal clip +Y maps to viewport top)");

            printf("W15C scene=%s clear=1 draws=%u ib_dwords=%u reg_calls=%u ref_vs_va=0x%llx ref_ps_va=0x%llx\n",
                   scene_names[scene], r.res.draws_emitted, r.res.ib_dwords, c.n_reg_calls,
                   (unsigned long long)clear_vs_va, (unsigned long long)clear_ps_va);
            rig_destroy(&r);
            cues++;
        }
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    }

    CHECK(cues == 5u, "W15C: all 5 real-app scenes produced a validated combined clear+G2 IB");
    CHECK(total_draws == 15u, "W15C: 5+2+2+2+4 = 15 G2 draws encoded across the 5 real-app scenes");
    if (rt) {
        /* 5 distinct ISAs: ref clear VS, ref clear PS, realapp_vs, ui_color_fs, multitex_fs. */
        nvmtl_native_async_stats st;
        nvmtl_native_async_stats_get(rt, &st);
        CHECK(st.shaders_registered == 5u,
              "W15C: shader pool holds exactly 5 distinct VMID-B ISAs (2 ref clear + 3 real-app shaders)");
        CHECK(st.shader_reuse_hits == (uint64_t)(total_reg_calls - 5u),
              "W15C: every repeated shader registration is served from the content-addressed pool");
        CHECK(total_reg_calls == 22u, "W15C: 22 register_isa calls total (refs + compiled shaders x scenes)");
        nvmtl_native_async_close(rt);
        rt = NULL;
    }
    CHECK(hm.live_bos == 0u, "W15C: closing the real async runtime frees every VMID-B shader/IB BO");
    w15c_mock_destroy(&hm);
    free(aux);
    free(vs_ll); free(fs_ll); free(mt_ll);
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    nvmtl_air_nir_loader_reset();
    g2_test_env_restore(&env_cache);
    g2_test_env_restore(&env_dylib);
    g2_test_env_restore(&env_gfx);
    g2_test_env_restore(&env_g2);

    printf("W15C_COLOR_CLEAR_REAL_REGISTER_SHADER checks=%d failed=%d\n", g_pass - pass_before, g_fail - fail_before);
}


/* ---- Wave 16 W16-NM2: color clears, MRT3/4, vertex formats, texture breadth, I-1/I-2/I-3, limits -------- */

static uint32_t w16_ctx_offsets(const uint32_t *ib, size_t ndw, size_t *offs, uint32_t max)
{
    uint32_t n = 0u;
    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (payload > ndw - pos - 1u) return n;
        if (op == NVMTL_GFX11_PKT3_CONTEXT_CONTROL && n < max) offs[n++] = pos;
        pos += 1u + payload;
    }
    return n;
}

static void test_wave16_nm2_color_clears(void)
{
    static const struct {
        uint32_t fmt;
        uint32_t cb_fmt;
        uint32_t num_type;
        uint32_t sx_dc;
        uint32_t sx_eps;
        uint32_t first_ps_word;
    } cases[] = {
        { NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM,     10u, 0u, 5u, 6u, 0xD52F0000u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM_SRGB,10u, 6u, 5u, 0u, 0xD52F0000u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB,10u, 6u, 5u, 0u, 0xD52F0000u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_R8_UNORM,         1u, 0u, 5u, 6u, 0xD52F0000u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_RG8_UNORM,        3u, 0u, 5u, 6u, 0xD52F0000u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_RGBA16_FLOAT,    12u, 7u, 0u, 0u, 0xD52F0000u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_RGBA32_FLOAT,    14u, 7u, 0u, 0u, 0x7E000300u },
    };
    for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ci++) {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.load_clear = 1;
        o.color_fmt0 = cases[ci].fmt;
        o.clear_color_set = 1;
        o.clear_color[0] = 0.25f; o.clear_color[1] = 0.5f;
        o.clear_color[2] = 0.75f; o.clear_color[3] = 1.0f;
        const int rc = run_scene(&r, &o);
        if (rc != 0) fprintf(stderr, "W16 clear fmt=%u failed: %s\n", cases[ci].fmt, nvmtl_g2_runtime_last_error());
        CHECK(rc == 0 && r.res.clear_emitted == 1u && r.res.draws_emitted == 1u && r.m.submit_calls == 1,
              "W16 color clear encodes and submits");
        const size_t ndw = r.m.last_ib_dwords - 2u;
        const size_t prefix = w15c_find_second_context_control(r.m.last_ib, ndw);
        nvmtl_gfx11_validate_info pinfo;
        memset(&pinfo, 0, sizeof pinfo);
        CHECK(prefix > 0u && prefix < ndw &&
              nvmtl_pm4_gfx11_render_validate_ib(r.m.last_ib, prefix, &pinfo) == NVMTL_GFX11_RENDER_OK &&
              pinfo.draw_count == 1u, "W16 clear prefix is a valid standalone G0 segment");
        uint32_t v = 0u;
        const uint32_t exp_info = NVMTL_S_028C70_FORMAT_GFX11(cases[ci].cb_fmt) |
                                  NVMTL_S_028C70_NUMBER_TYPE(cases[ci].num_type) |
                                  NVMTL_S_028C70_COMP_SWAP(cases[ci].fmt == NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB ? 1u : 0u) |
                                  (cases[ci].num_type == 7u ? 0u : NVMTL_S_028C70_BLEND_CLAMP(1u)) |
                                  NVMTL_S_028C70_SIMPLE_FLOAT(1u) |
                                  (cases[ci].num_type == 7u ? NVMTL_S_028C70_ROUND_MODE(1u) : 0u);
        CHECK(test_ib_find_reg(r.m.last_ib, prefix, 0u, NVMTL_R_028C70_CB_COLOR0_INFO, &v) == 0 && v == exp_info,
              "W16 clear CB_COLOR0_INFO carries exact format/NUMBER_SRGB/NUMBER_FLOAT");
        CHECK(test_ib_find_reg(r.m.last_ib, prefix, 0u, NVMTL_R_028754_SX_PS_DOWNCONVERT, &v) == 0 &&
              (v & 0xFu) == cases[ci].sx_dc, "W16 clear SX_PS_DOWNCONVERT parity");
        CHECK(test_ib_find_reg(r.m.last_ib, prefix, 0u, NVMTL_R_028758_SX_BLEND_OPT_EPSILON, &v) == 0 &&
              (v & 0xFu) == cases[ci].sx_eps, "W16 clear SX_BLEND_OPT_EPSILON parity");
        uint32_t ud[4] = { 0, 0, 0, 0 };
        CHECK(w15c_find_clear_color_ps_ud(r.m.last_ib, prefix, ud) == 0 &&
              ud[0] == g2_test_f32_bits(0.25f) && ud[1] == g2_test_f32_bits(0.5f) &&
              ud[2] == g2_test_f32_bits(0.75f) && ud[3] == g2_test_f32_bits(1.0f),
              "W16 clear PS user data carries exact linear clear color");
        int found_ps = 0;
        for (int k = 0; k < r.m.register_calls && k < 16; k++) {
            if (r.m.reg_ndw[k] == 12u && r.m.reg_hist[k][0] == cases[ci].first_ps_word) found_ps = 1;
        }
        CHECK(found_ps, "W16 clear registers the matching FP16_ABGR / 32_ABGR solid PS blob");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
}

static void test_wave16_nm2_mrt3_mrt4(void)
{
    static const uint32_t fmts[4] = {
        NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM,
        NVMTL_G2_MTL_PIXEL_FORMAT_R8_UNORM,
        NVMTL_G2_MTL_PIXEL_FORMAT_RGBA16_FLOAT,
        NVMTL_G2_MTL_PIXEL_FORMAT_RGBA32_FLOAT,
    };
    static const uint32_t bpps[4] = { 4u, 1u, 8u, 16u };
    static const uint32_t cb_fmt[4] = { 10u, 1u, 12u, 14u };
    static const uint32_t num_type[4] = { 0u, 0u, 7u, 7u };
    for (int nt = 3; nt <= 4; nt++) {
        test_rig r;
        scene_opts o;
        nvmtl_g2_runtime_pipeline pd;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.n_color = (uint32_t)nt;
        o.color_fmt0 = fmts[0];
        o.color_fmt1 = fmts[1];
        o.load_clear = 1;
        o.set_pipe = 1;
        memset(&pd, 0, sizeof pd);
        pd.color_attachment_count = (uint32_t)nt;
        pd.sample_count = 1u;
        for (int i = 0; i < nt; i++) {
            pd.color_pixel_format[i] = fmts[i];
            pd.color_write_mask[i] = 0xFu;
        }
        o.pipe = pd;
        rig_begin(&r, &o);
        r.mc.force_mrt_n = nt;
        for (int i = 0; i < nt; i++) {
            nvmtl_g2_runtime_color_attachment ca;
            const uint32_t pitch = (64u * bpps[i] + 255u) & ~255u;
            fill_color_att(&ca, T_RT0_VA + (uint64_t)i * 0x40000ull,
                           T_RT0_VA_A + (uint64_t)i * 0x40000ull, fmts[i], 64u, 64u, pitch);
            ca.load_action = NVMTL_G2_MTL_LOAD_CLEAR;
            ca.clear_color[0] = 0.1f * (float)(i + 1);
            ca.clear_color[1] = 0.2f * (float)(i + 1);
            ca.clear_color[2] = 0.3f * (float)(i + 1);
            ca.clear_color[3] = 1.0f;
            nvmtl_g2_runtime_capture_set_color_attachment(r.cap, (uint32_t)i, &ca);
        }
        rig_add_draws(&r, &o);
        rig_end(&r);
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (rc != 0) fprintf(stderr, "W16 MRT%d failed: %s\n", nt, nvmtl_g2_runtime_last_error());
        CHECK(rc == 0 && r.res.mrt_draws == 1u && r.res.draws_emitted == 1u && r.res.clear_emitted == 1u &&
              r.m.submit_calls == 1, "W16 MRT3/4 encodes with per-target clears");
        const size_t ndw = r.m.last_ib_dwords - 2u;
        size_t offs[8];
        const uint32_t nctx = w16_ctx_offsets(r.m.last_ib, ndw, offs, 8u);
        CHECK(nctx == (uint32_t)nt + 1u, "W16 MRT3/4 emits one G0 clear segment per RT plus the G2 pass");
        for (uint32_t k = 0u; k < nctx; k++) {
            const size_t start = offs[k];
            const size_t end = (k + 1u < nctx) ? offs[k + 1u] : ndw;
            const uint32_t seg = (uint32_t)(end - start);
            uint32_t v = 0u;
            if (k < (uint32_t)nt) {
                nvmtl_gfx11_validate_info pinfo;
                memset(&pinfo, 0, sizeof pinfo);
                CHECK(nvmtl_pm4_gfx11_render_validate_ib(r.m.last_ib + start, seg, &pinfo) == NVMTL_GFX11_RENDER_OK &&
                      pinfo.draw_count == 1u, "W16 MRT clear segment is a valid G0 draw");
                CHECK(test_ib_find_reg(r.m.last_ib + start, seg, 0u, NVMTL_R_028C60_CB_COLOR0_BASE, &v) == 0 &&
                      v == (uint32_t)(((T_RT0_VA + (uint64_t)k * 0x40000ull) >> 8) & 0xFFFFFFFFull),
                      "W16 MRT clear segment targets its own RT VA");
                const uint32_t exp_info = NVMTL_S_028C70_FORMAT_GFX11(cb_fmt[k]) |
                                          NVMTL_S_028C70_NUMBER_TYPE(num_type[k]) |
                                          (num_type[k] == 7u ? 0u : NVMTL_S_028C70_BLEND_CLAMP(1u)) |
                                          NVMTL_S_028C70_SIMPLE_FLOAT(1u) |
                                          (num_type[k] == 7u ? NVMTL_S_028C70_ROUND_MODE(1u) : 0u);
                CHECK(test_ib_find_reg(r.m.last_ib + start, seg, 0u, NVMTL_R_028C70_CB_COLOR0_INFO, &v) == 0 &&
                      v == exp_info, "W16 MRT clear segment uses its own RT format");
                uint32_t ud[4] = { 0, 0, 0, 0 };
                CHECK(w15c_find_clear_color_ps_ud(r.m.last_ib + start, seg, ud) == 0 &&
                      ud[0] == g2_test_f32_bits(0.1f * (float)(k + 1)) &&
                      ud[3] == g2_test_f32_bits(1.0f), "W16 MRT clear segment carries its own clear color");
            } else {
                nvmtl_g2_validate_info_t ginfo;
                memset(&ginfo, 0, sizeof ginfo);
                CHECK(nvmtl_g2_validate_ib_ex(r.m.last_ib + start, seg, 0, 1, &ginfo) == NVMTL_G2_OK &&
                      ginfo.draw_packet_count == 1u, "W16 MRT G2 pass segment validates");
                CHECK(test_ib_find_reg(r.m.last_ib + start, seg, 0u, NVMTL_G2_CB_COLOR_BASE((uint32_t)nt - 1u), &v) == 0 &&
                      v == (uint32_t)(((T_RT0_VA + (uint64_t)(nt - 1) * 0x40000ull) >> 8) & 0xFFFFFFFFull),
                      "W16 MRT pass programs the last CB_COLORi_BASE");
            }
        }
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
}

static void test_wave16_nm2_vertex_formats(void)
{
    static const uint32_t fmts[] = {
        NVMTL_G2_MTL_VFMT_UCHAR2, NVMTL_G2_MTL_VFMT_UCHAR3, NVMTL_G2_MTL_VFMT_UCHAR4,
        NVMTL_G2_MTL_VFMT_UCHAR2_NORMALIZED, NVMTL_G2_MTL_VFMT_UCHAR3_NORMALIZED, NVMTL_G2_MTL_VFMT_UCHAR4_NORMALIZED,
        NVMTL_G2_MTL_VFMT_USHORT2, NVMTL_G2_MTL_VFMT_USHORT3, NVMTL_G2_MTL_VFMT_USHORT4,
        NVMTL_G2_MTL_VFMT_SHORT2, NVMTL_G2_MTL_VFMT_SHORT3, NVMTL_G2_MTL_VFMT_SHORT4,
        NVMTL_G2_MTL_VFMT_USHORT2_NORMALIZED, NVMTL_G2_MTL_VFMT_USHORT3_NORMALIZED, NVMTL_G2_MTL_VFMT_USHORT4_NORMALIZED,
        NVMTL_G2_MTL_VFMT_SHORT2_NORMALIZED, NVMTL_G2_MTL_VFMT_SHORT3_NORMALIZED, NVMTL_G2_MTL_VFMT_SHORT4_NORMALIZED,
        NVMTL_G2_MTL_VFMT_HALF2, NVMTL_G2_MTL_VFMT_HALF3, NVMTL_G2_MTL_VFMT_HALF4,
        NVMTL_G2_MTL_VFMT_FLOAT, NVMTL_G2_MTL_VFMT_FLOAT2, NVMTL_G2_MTL_VFMT_FLOAT3, NVMTL_G2_MTL_VFMT_FLOAT4,
        NVMTL_G2_MTL_VFMT_INT, NVMTL_G2_MTL_VFMT_INT2, NVMTL_G2_MTL_VFMT_INT3, NVMTL_G2_MTL_VFMT_INT4,
        NVMTL_G2_MTL_VFMT_UINT, NVMTL_G2_MTL_VFMT_UINT2, NVMTL_G2_MTL_VFMT_UINT3, NVMTL_G2_MTL_VFMT_UINT4,
    };
    uint8_t *aux = (uint8_t *)calloc(1024u, 1u);
    if (!aux) { CHECK(0, "aux alloc"); return; }
    for (size_t fi = 0; fi < sizeof(fmts) / sizeof(fmts[0]); fi++) {
        nvmtl_g2_runtime_pipeline pd;
        memset(&pd, 0, sizeof pd);
        pd.color_attachment_count = 1u;
        pd.sample_count = 1u;
        pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
        pd.color_write_mask[0] = 0xFu;
        pd.has_vertex_descriptor = 1u;
        pd.vertex_attr_count = 1u;
        pd.vertex_attrs[0].attribute_index = 0u;
        pd.vertex_attrs[0].buffer_index = 0u;
        pd.vertex_attrs[0].format = fmts[fi];
        pd.vertex_attrs[0].offset = 0u;
        pd.vertex_layout_count = 1u;
        pd.vertex_layouts[0].present = 1u;
        pd.vertex_layouts[0].stride_bytes = 32u;
        pd.vertex_layouts[0].step_function = NVMTL_G2_MTL_VSTEP_PER_VERTEX;
        pd.vertex_layouts[0].step_rate = 1u;
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.with_vbo = 1;
        o.vbo_stride = 32u;
        o.vbo_size = 4096ull;
        o.set_pipe = 1;
        o.pipe = pd;
        rig_begin(&r, &o);
        r.mc.force_vs_nbuffers = 0;
        r.mc.force_vs_inputs = 1;
        r.mc.force_vs_exports = 1;
        rig_add_draws(&r, &o);
        rig_end(&r);
        r.io.aux_va = T_AUX_VA; r.io.aux_cpu_buf = aux; r.io.aux_cap = 1024u;
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (rc != 0) fprintf(stderr, "W16 vfmt=%u failed: %s\n", fmts[fi], nvmtl_g2_runtime_last_error());
        CHECK(rc == 0 && r.res.draws_emitted == 1u, "W16 expanded vertex format encodes through V# + stage_in");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
    free(aux);

    /* Unsupported raw Metal vertex format (Int1010102Normalized=40) still fails closed. */
    nvmtl_g2_runtime_pipeline bad;
    memset(&bad, 0, sizeof bad);
    bad.color_attachment_count = 1u;
    bad.sample_count = 1u;
    bad.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    bad.color_write_mask[0] = 0xFu;
    bad.has_vertex_descriptor = 1u;
    bad.vertex_attr_count = 1u;
    bad.vertex_attrs[0].attribute_index = 0u;
    bad.vertex_attrs[0].buffer_index = 0u;
    bad.vertex_attrs[0].format = 40u;
    bad.vertex_attrs[0].offset = 0u;
    bad.vertex_layout_count = 1u;
    bad.vertex_layouts[0].present = 1u;
    bad.vertex_layouts[0].stride_bytes = 32u;
    bad.vertex_layouts[0].step_function = NVMTL_G2_MTL_VSTEP_PER_VERTEX;
    bad.vertex_layouts[0].step_rate = 1u;
    scene_opts bo;
    scene_opts_defaults(&bo);
    bo.set_pipe = 1;
    bo.pipe = bad;
    expect_scene_fail(&bo, NVMTL_G2_FB_UNSUPPORTED_STATE, "unsupported MTL vertex format fails closed");
}

typedef struct {
    int rc;
    uint64_t fail_mask;
    uint32_t t[8];
    uint32_t s[4];
    char err[512];
} w16_tex_res;

static void w16_tex_encode_one(const nvmtl_g1_surface_desc *tex, uint32_t override_fmt,
                               const nvmtl_g1_sampler_desc *samp, int set_cmp, uint32_t cmp,
                               w16_tex_res *out)
{
    memset(out, 0, sizeof *out);
    test_rig r;
    scene_opts o;
    nvmtl_g2_runtime_pipeline pd;
    uint32_t set0[64];
    memset(set0, 0, sizeof set0);
    rig_init(&r);
    scene_opts_defaults(&o);
    rig_begin(&r, &o);
    r.mc.force_ps_textures = 1;
    memset(&pd, 0, sizeof pd);
    pd.color_attachment_count = 1u;
    pd.sample_count = 1u;
    pd.color_pixel_format[0] = o.color_fmt0;
    pd.color_write_mask[0] = 0xFu;
    nvmtl_g2_runtime_capture_set_pipeline(r.cap, &pd, "vs_air", "ps_air_tex");
    nvmtl_g2_runtime_capture_set_frag_texture_ex(r.cap, 0u, tex, override_fmt);
    if (samp) nvmtl_g2_runtime_capture_set_frag_sampler(r.cap, 0u, samp);
    if (set_cmp) nvmtl_g2_runtime_capture_set_frag_sampler_compare(r.cap, 0u, cmp);
    rig_add_draws(&r, &o);
    rig_end(&r);
    r.io.set0_va = T_SET0_VA;
    r.io.set0_cpu_buf = set0;
    r.io.set0_cap = sizeof set0;
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    out->rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    out->fail_mask = (out->rc != 0) ? (uint64_t)nvmtl_g2_runtime_last_fail_mask(r.cap) : 0ull;
    out->err[0] = '\0';
    if (out->rc != 0) (void)snprintf(out->err, sizeof out->err, "%s", nvmtl_g2_runtime_last_error());
    memcpy(out->t, set0, 32u);
    memcpy(out->s, set0 + 8u, 16u);
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);
}

static nvmtl_g1_sampler_desc w16_default_sampler(void)
{
    nvmtl_g1_sampler_desc s;
    memset(&s, 0, sizeof s);
    s.min_filter = NVMTL_G1_FILTER_LINEAR;
    s.mag_filter = NVMTL_G1_FILTER_LINEAR;
    s.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    s.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    s.max_anisotropy = 1u;
    return s;
}

static void test_wave16_nm2_texture_breadth(void)
{
    nvmtl_g1_surface_desc base;
    memset(&base, 0, sizeof base);
    base.vmid_b_va = 0xFFFF800000400000ull;
    base.vmid_a_va = 0x000100400000ull;
    base.width = 16u;
    base.height = 16u;
    base.row_pitch_bytes = 256u;
    base.alloc_bytes = 4096ull;
    base.mip_count = 1u;
    base.mip_level = 0u;
    base.slice = 0u;
    base.array_length = 1u;
    base.sample_count = 1u;
    base.format = NVMTL_G1_FMT_BGRA8_UNORM;
    base.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
    base.tex_type = NVMTL_G1_TEX_2D;
    const nvmtl_g1_sampler_desc samp = w16_default_sampler();

    /* 2D-array T#: TYPE=13, DEPTH=layers-1. */
    nvmtl_g1_surface_desc arr = base;
    arr.width = 64u; arr.height = 32u;
    arr.row_pitch_bytes = 256u;
    arr.alloc_bytes = 256ull * 32ull * 4ull;
    arr.tex_type = NVMTL_G1_TEX_2D_ARRAY;
    arr.array_length = 4u;
    w16_tex_res tr;
    w16_tex_encode_one(&arr, 0u, &samp, 0, 0u, &tr);
    CHECK(tr.rc == 0 && (tr.t[3] & 0xF0000000u) == NVMTL_GFX11_T3_TYPE(NVMTL_GFX11_SQ_RSRC_IMG_2D_ARRAY) &&
          (tr.t[4] & 0x1FFFu) == 3u, "W16 2D-array T# reaches Set-0 (TYPE=13, DEPTH=layers-1)");

    /* Extra sampled formats via explicit format override. */
    static const struct { uint32_t mtl; nvmtl_gfx11_tex_format fmt; uint32_t img; } fmts[] = {
        { NVMTL_G2_MTL_PIXEL_FORMAT_RGBA32_FLOAT, NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT, 63u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_R16_FLOAT,    NVMTL_GFX11_TEX_FMT_R16_FLOAT,    13u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_RG16_FLOAT,   NVMTL_GFX11_TEX_FMT_RG16_FLOAT,   29u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_R32_FLOAT,    NVMTL_GFX11_TEX_FMT_R32_FLOAT,    22u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_BGR10A2_UNORM, NVMTL_GFX11_TEX_FMT_BGR10A2_UNORM, 36u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB, NVMTL_GFX11_TEX_FMT_BGRA8_SRGB, 66u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM_SRGB, NVMTL_GFX11_TEX_FMT_RGBA8_SRGB, 66u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_R32_UINT,     NVMTL_GFX11_TEX_FMT_R32_UINT,     20u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_R32_SINT,     NVMTL_GFX11_TEX_FMT_R32_SINT,     21u },
        { NVMTL_G2_MTL_PIXEL_FORMAT_R8_UINT,      NVMTL_GFX11_TEX_FMT_R8_UINT,       5u },
    };
    for (size_t i = 0; i < sizeof(fmts) / sizeof(fmts[0]); i++) {
        CHECK(nvmtl_g2_runtime_tex_format_from_mtl(fmts[i].mtl) == fmts[i].fmt,
              "W16 MTLPixelFormat -> nvmtl_gfx11_tex_format mapping");
        nvmtl_g1_surface_desc t = base;
        t.format = NVMTL_G1_FMT_OTHER;
        w16_tex_encode_one(&t, (uint32_t)fmts[i].fmt, &samp, 0, 0u, &tr);
        CHECK(tr.rc == 0 && ((tr.t[1] >> 20) & 0x1FFu) == fmts[i].img,
              "W16 extra sampled format T# encodes exact GFX11 image format");
    }

    /* Depth2D sampleable T# + sampler compare function. */
    CHECK(nvmtl_g2_runtime_tex_format_from_mtl(NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT) ==
          NVMTL_GFX11_TEX_FMT_D32_FLOAT, "Depth32Float maps to D32_FLOAT T#");
    nvmtl_g1_surface_desc dt = base;
    dt.format = NVMTL_G1_FMT_OTHER;
    w16_tex_encode_one(&dt, (uint32_t)NVMTL_GFX11_TEX_FMT_D32_FLOAT, &samp, 0, 0u, &tr);
    CHECK(tr.rc == 0 && ((tr.t[1] >> 20) & 0x1FFu) == 22u && ((tr.s[0] >> 12) & 7u) == 0u,
          "Depth2D D32F T# (fmt 22) with non-compare sampler encodes");
    nvmtl_g1_sampler_desc cs = samp;
    cs.compare_enable = 1;
    w16_tex_encode_one(&dt, (uint32_t)NVMTL_GFX11_TEX_FMT_D32_FLOAT, &cs, 1, 1u, &tr);
    CHECK(tr.rc == 0 && ((tr.s[0] >> 12) & 7u) == 1u, "Depth2D + compare sampler sets DEPTH_COMPARE_FUNC=LESS");
    w16_tex_encode_one(&dt, (uint32_t)NVMTL_GFX11_TEX_FMT_D32_FLOAT, &cs, 0, 0u, &tr);
    CHECK(tr.rc != 0 && tr.fail_mask == NVMTL_G2_FB_UNSUPPORTED_TEXTURE,
          "compare sampler without compare function fails closed");
    w16_tex_encode_one(&dt, (uint32_t)NVMTL_GFX11_TEX_FMT_D32_FLOAT, &samp, 1, 3u, &tr);
    CHECK(tr.rc != 0 && tr.fail_mask == NVMTL_G2_FB_UNSUPPORTED_TEXTURE,
          "non-compare sampler with compare function fails closed");

    /* Strict metadata fail-closed at the runtime boundary. */
    nvmtl_g1_surface_desc bad = base;
    bad.mip_count = 2u;
    w16_tex_encode_one(&bad, 0u, &samp, 0, 0u, &tr);
    CHECK(tr.rc != 0 && tr.fail_mask == NVMTL_G2_FB_UNSUPPORTED_TEXTURE, "mip_count=2 texture fails closed");
    bad = base; bad.array_length = 2u;
    w16_tex_encode_one(&bad, 0u, &samp, 0, 0u, &tr);
    CHECK(tr.rc != 0 && tr.fail_mask == NVMTL_G2_FB_UNSUPPORTED_TEXTURE, "2D array_length=2 without 2D_ARRAY fails closed");
    bad = base; bad.sample_count = 4u;
    w16_tex_encode_one(&bad, 0u, &samp, 0, 0u, &tr);
    CHECK(tr.rc != 0 && tr.fail_mask == NVMTL_G2_FB_UNSUPPORTED_TEXTURE, "sample_count=4 texture fails closed");
    bad = base; bad.tex_type = NVMTL_G1_TEX_3D;
    w16_tex_encode_one(&bad, 0u, &samp, 0, 0u, &tr);
    CHECK(tr.rc != 0 && tr.fail_mask == NVMTL_G2_FB_UNSUPPORTED_TEXTURE, "3D texture type fails closed");

    /* Wave 18C W18C-NM2 (Item 273): expanded T# reject diagnostic carries the exact descriptor fields
     * (no raw VMID-B VA leak; vmid_b is a boolean). */
    bad = base; bad.mip_count = 2u;
    w16_tex_encode_one(&bad, 0u, &samp, 0, 0u, &tr);
    CHECK(tr.rc != 0 && tr.fail_mask == NVMTL_G2_FB_UNSUPPORTED_TEXTURE &&
          strstr(tr.err, "fragment texture T# encode rejected") != NULL &&
          strstr(tr.err, "slot=0") != NULL && strstr(tr.err, "ov_fmt=0") != NULL &&
          strstr(tr.err, "tiling=1") != NULL && strstr(tr.err, "16x16") != NULL &&
          strstr(tr.err, "pitch=256") != NULL && strstr(tr.err, "array=1") != NULL &&
          strstr(tr.err, "alloc=4096") != NULL && strstr(tr.err, "vmid_b=1") != NULL &&
          strstr(tr.err, "stride_ok=1") != NULL && strstr(tr.err, "tex_type=0") != NULL &&
          strstr(tr.err, "slice=0") != NULL && strstr(tr.err, "mip=0") != NULL &&
          strstr(tr.err, "0xFFFF8000") == NULL,
          "W18C T# reject diagnostic carries exact format/tiling/size/pitch/array/alloc/vmid_b/stride_ok/slice/mip fields");

    /* Wave 18C: nonzero texture-view slice/mip offsets fail closed at T# encode (defense-in-depth). */
    bad = base; bad.slice = 1u;
    w16_tex_encode_one(&bad, 0u, &samp, 0, 0u, &tr);
    CHECK(tr.rc != 0 && tr.fail_mask == NVMTL_G2_FB_UNSUPPORTED_TEXTURE &&
          strstr(tr.err, "slice=1") != NULL,
          "W18C nonzero view slice rejected fail-closed with slice=1 diagnostic");
    bad = base; bad.mip_level = 1u;
    w16_tex_encode_one(&bad, 0u, &samp, 0, 0u, &tr);
    CHECK(tr.rc != 0 && tr.fail_mask == NVMTL_G2_FB_UNSUPPORTED_TEXTURE &&
          strstr(tr.err, "mip=1") != NULL,
          "W18C nonzero view mip level rejected fail-closed with mip=1 diagnostic");

    /* Wave 18C: 2DArray RGBA32Float (MTL 125 -> GFX11 RGBA32_FLOAT, array=3, slice=0, mip=0) reaches
     * Set-0 with IMG_FMT=63, TYPE=13 (2D_ARRAY), DEPTH=2. */
    nvmtl_g1_surface_desc rgba32 = base;
    rgba32.width = 16u; rgba32.height = 16u;
    rgba32.row_pitch_bytes = 256u; /* align(16 * 16B, 256) */
    rgba32.alloc_bytes = 256ull * 16ull * 3ull;
    rgba32.array_length = 3u;
    rgba32.tex_type = NVMTL_G1_TEX_2D_ARRAY;
    rgba32.format = NVMTL_G1_FMT_OTHER;
    rgba32.slice_stride_bytes = 256ull * 16ull;
    w16_tex_encode_one(&rgba32, (uint32_t)NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT, &samp, 0, 0u, &tr);
    CHECK(tr.rc == 0 && ((tr.t[1] >> 20) & 0x1FFu) == 63u &&
          ((tr.t[3] >> 28) & 0xFu) == 13u && (tr.t[4] & 0x1FFFu) == 2u,
          "W18C 2DArray RGBA32Float T# encodes IMG_FMT=63 TYPE=13 DEPTH=2");

    /* Direct nvmtl_g1_exec_encode_tex_desc_ex: 2DArray RGBA32Float succeeds; nonzero slice/mip rejected. */
    nvmtl_g1_exec_tex_desc_ex ex;
    uint32_t xt[8];
    memset(&ex, 0, sizeof ex);
    ex.vmid_b_va = 0xFFFF800000400000ull;
    ex.alloc_bytes = 256ull * 16ull * 3ull;
    ex.width = 16u; ex.height = 16u; ex.row_pitch_bytes = 256u;
    ex.mip_count = 1u; ex.array_length = 3u; ex.sample_count = 1u;
    ex.tex_type = NVMTL_G1_TEX_2D_ARRAY;
    ex.format = NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT;
    ex.tiling = (uint32_t)NVMTL_G1_TILING_LINEAR_BUFFER;
    ex.mip_level = 0u; ex.slice = 0u;
    memset(xt, 0, sizeof xt);
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&ex, xt) == NVMTL_G1_EXEC_OK &&
          ((xt[1] >> 20) & 0x1FFu) == 63u && ((xt[3] >> 28) & 0xFu) == 13u &&
          (xt[4] & 0x1FFFu) == 2u,
          "W18C encode_tex_desc_ex 2DArray RGBA32Float: IMG_FMT=63 TYPE=13 DEPTH=2");
    ex.slice = 1u;
    const uint32_t xsent[8] = { 0x5A5A5A5Au, 0x5A5A5A5Au, 0x5A5A5A5Au, 0x5A5A5A5Au,
                                0x5A5A5A5Au, 0x5A5A5A5Au, 0x5A5A5A5Au, 0x5A5A5A5Au };
    memset(xt, 0x5A, sizeof xt);
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&ex, xt) == NVMTL_G1_EXEC_ERR_TEX_DESC &&
          memcmp(xt, xsent, sizeof xt) == 0,
          "W18C encode_tex_desc_ex rejects nonzero slice fail-closed (out untouched)");
    ex.slice = 0u; ex.mip_level = 1u;
    memset(xt, 0x5A, sizeof xt);
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&ex, xt) == NVMTL_G1_EXEC_ERR_TEX_DESC &&
          memcmp(xt, xsent, sizeof xt) == 0,
          "W18C encode_tex_desc_ex rejects nonzero mip_level fail-closed (out untouched)");
}

/* ---- Wave 18A-4 (Item 270): GFX11 SW_64KB_Z_X tiled-depth sampled T# seam ----------------------------- */
static void test_wave18a_tiled_depth_tex_seam(void)
{
    const nvmtl_g1_sampler_desc samp = w16_default_sampler();
    nvmtl_g1_surface_desc base;
    memset(&base, 0, sizeof base);
    base.vmid_b_va = 0xFFFF800000400000ull; /* 64 KiB aligned high-window VMID B VA */
    base.vmid_a_va = 0ull;
    base.width = 64u;
    base.height = 64u;
    base.row_pitch_bytes = 0u; /* tiled depth planes carry no linear pitch */
    base.alloc_bytes = 65536ull;
    base.mip_count = 1u;
    base.mip_level = 0u;
    base.slice = 0u;
    base.array_length = 1u;
    base.sample_count = 1u;
    base.format = NVMTL_G1_FMT_OTHER;
    base.tiling = NVMTL_G1_TILING_TILED_64KB_Z_X;
    base.tex_type = NVMTL_G1_TEX_2D;
    base.last_owner = NVMTL_G1_OWNER_NATIVE;

    CHECK((uint32_t)NVMTL_G1_TILING_TILED_64KB_Z_X == 24u &&
              (uint32_t)NVMTL_G1_TILING_TILED_64KB_Z_X == NVMTL_G1_EXEC_DEPTH_SW_64KB_Z_X,
          "W18A-4 tiled-depth tiling enum carries GFX11 SW_64KB_Z_X (sw_mode 24)");

    w16_tex_res tr;

    /* D32F tiled depth plane: SW_MODE=24, TYPE=2D, WORD4=0, WORD5 PERF_MOD=4, format 22. */
    nvmtl_g1_surface_desc dt = base;
    w16_tex_encode_one(&dt, (uint32_t)NVMTL_GFX11_TEX_FMT_D32_FLOAT, &samp, 0, 0u, &tr);
    CHECK(tr.rc == 0 &&
              tr.t[0] == (uint32_t)((dt.vmid_b_va >> 8) & 0xFFFFFFFFull) &&
              ((tr.t[1] >> 20) & 0x1FFu) == 22u &&
              ((tr.t[3] >> 20) & 0x1Fu) == 24u &&
              ((tr.t[3] >> 28) & 0xFu) == 9u &&
              tr.t[4] == 0u && tr.t[5] == 0x00400000u && tr.t[6] == 0u && tr.t[7] == 0u,
          "W18A-4 D32F tiled depth T# encodes SW_MODE=24 with no linear pitch");

    /* D16 tiled depth plane (256x128 elements -> 64 KiB). */
    dt = base;
    w16_tex_encode_one(&dt, (uint32_t)NVMTL_GFX11_TEX_FMT_D16_UNORM, &samp, 0, 0u, &tr);
    CHECK(tr.rc == 0 && ((tr.t[1] >> 20) & 0x1FFu) == 7u &&
              ((tr.t[3] >> 20) & 0x1Fu) == 24u && tr.t[4] == 0u,
          "W18A-4 D16 tiled depth T# encodes SW_MODE=24");

    /* Non-tile-multiple 65x65 D32F still pads to the same 64 KiB Z_X tile. */
    dt = base;
    dt.width = 65u; dt.height = 65u;
    w16_tex_encode_one(&dt, (uint32_t)NVMTL_GFX11_TEX_FMT_D32_FLOAT, &samp, 0, 0u, &tr);
    CHECK(tr.rc == 0 && ((tr.t[3] >> 20) & 0x1Fu) == 24u &&
              ((tr.t[1] >> 20) & 0x1FFu) == 22u,
          "W18A-4 65x65 D32F tiled depth T# encodes");

    /* Other tiled formats stay fail-closed (only D32F/D16 are admitted on tiled tiling). */
    dt = base;
    w16_tex_encode_one(&dt, (uint32_t)NVMTL_GFX11_TEX_FMT_RGBA8_UNORM, &samp, 0, 0u, &tr);
    CHECK(tr.rc != 0 && tr.fail_mask == NVMTL_G2_FB_UNSUPPORTED_TEXTURE,
          "W18A-4 tiled tiling with color format fails closed");
    w16_tex_encode_one(&dt, (uint32_t)NVMTL_GFX11_TEX_FMT_R32_FLOAT, &samp, 0, 0u, &tr);
    CHECK(tr.rc != 0 && tr.fail_mask == NVMTL_G2_FB_UNSUPPORTED_TEXTURE,
          "W18A-4 tiled tiling with R32F (same FORMAT code as D32F) fails closed");

    /* OPTIMAL_TILED depth still fails closed on the explicit-format path. */
    dt = base;
    dt.tiling = NVMTL_G1_TILING_OPTIMAL_TILED;
    w16_tex_encode_one(&dt, (uint32_t)NVMTL_GFX11_TEX_FMT_D32_FLOAT, &samp, 0, 0u, &tr);
    CHECK(tr.rc != 0 && tr.fail_mask == NVMTL_G2_FB_UNSUPPORTED_TEXTURE,
          "W18A-4 OPTIMAL_TILED D32F still fails closed");

    /* Linear ex path forwards ex.tiling = ts->tiling and stays SW_MODE=0. */
    dt = base;
    dt.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
    dt.row_pitch_bytes = 256u;
    w16_tex_encode_one(&dt, (uint32_t)NVMTL_GFX11_TEX_FMT_D32_FLOAT, &samp, 0, 0u, &tr);
    CHECK(tr.rc == 0 && ((tr.t[3] >> 20) & 0x1Fu) == 0u,
          "W18A-4 linear ex path accepts LINEAR_BUFFER depth with SW_MODE=0");
    dt.tiling = NVMTL_G1_TILING_LINEAR_IOSURFACE;
    w16_tex_encode_one(&dt, (uint32_t)NVMTL_GFX11_TEX_FMT_D32_FLOAT, &samp, 0, 0u, &tr);
    CHECK(tr.rc == 0 && ((tr.t[3] >> 20) & 0x1Fu) == 0u,
          "W18A-4 linear ex path accepts LINEAR_IOSURFACE depth with SW_MODE=0");

    /* Tiled-depth T# metadata fail-closed at the runtime boundary. */
    dt = base;
    dt.vmid_b_va = 0xFFFF800000408000ull; /* 32 KiB aligned, not 64 KiB */
    w16_tex_encode_one(&dt, (uint32_t)NVMTL_GFX11_TEX_FMT_D32_FLOAT, &samp, 0, 0u, &tr);
    CHECK(tr.rc != 0 && tr.fail_mask == NVMTL_G2_FB_UNSUPPORTED_TEXTURE,
          "W18A-4 tiled depth VA not 64 KiB aligned fails closed");
    dt = base; dt.alloc_bytes = 65535ull;
    w16_tex_encode_one(&dt, (uint32_t)NVMTL_GFX11_TEX_FMT_D32_FLOAT, &samp, 0, 0u, &tr);
    CHECK(tr.rc != 0 && tr.fail_mask == NVMTL_G2_FB_UNSUPPORTED_TEXTURE,
          "W18A-4 undersized tiled depth backing fails closed");
    dt = base; dt.mip_count = 2u;
    w16_tex_encode_one(&dt, (uint32_t)NVMTL_GFX11_TEX_FMT_D32_FLOAT, &samp, 0, 0u, &tr);
    CHECK(tr.rc != 0 && tr.fail_mask == NVMTL_G2_FB_UNSUPPORTED_TEXTURE,
          "W18A-4 tiled depth mip chain fails closed");
    dt = base; dt.array_length = 2u;
    w16_tex_encode_one(&dt, (uint32_t)NVMTL_GFX11_TEX_FMT_D32_FLOAT, &samp, 0, 0u, &tr);
    CHECK(tr.rc != 0 && tr.fail_mask == NVMTL_G2_FB_UNSUPPORTED_TEXTURE,
          "W18A-4 tiled depth array fails closed");
    dt = base; dt.sample_count = 4u;
    w16_tex_encode_one(&dt, (uint32_t)NVMTL_GFX11_TEX_FMT_D32_FLOAT, &samp, 0, 0u, &tr);
    CHECK(tr.rc != 0 && tr.fail_mask == NVMTL_G2_FB_UNSUPPORTED_TEXTURE,
          "W18A-4 tiled depth MSAA fails closed");

    /* ov == 0 legacy path stays fail-closed for tiled depth (format OTHER unsupported). */
    dt = base;
    w16_tex_encode_one(&dt, 0u, &samp, 0, 0u, &tr);
    CHECK(tr.rc != 0 && tr.fail_mask == NVMTL_G2_FB_UNSUPPORTED_TEXTURE,
          "W18A-4 tiled depth without explicit format override fails closed");
}

static void test_wave16_nm2_interfaces_and_limits(void)
{
    /* Compile-time / header invariants (limits + IB cap alignment). */
    CHECK(NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS == 4u && NVMTL_G2_RUNTIME_MAX_PIPELINES == 128u &&
          NVMTL_G2_MAX_DRAWS == 256u && NVMTL_G2_RUNTIME_MAX_IB_DWORDS <= NVMTL_NATIVE_ASYNC_IB_DWORDS,
          "W16 raised limits and unified IB capacity");

    /* I-3: exact last-fail mask accessor (not collapsed to 0x10). */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.color_pitch_unalign = 1;
        rig_build_scene(&r, &o);
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == -1 && r.m.submit_calls == 0,
              "W16 I-3 refusal scene fails closed");
        CHECK(nvmtl_g2_runtime_last_fail_mask(r.cap) == NVMTL_G2_FB_UNSUPPORTED_STATE &&
              nvmtl_g2_runtime_last_fail_mask(NULL) == NVMTL_G2_FB_UNSUPPORTED_STATE,
              "W16 I-3 last_fail_mask returns exact capture/TLS refusal bitmask");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        CHECK(run_scene(&r, &o) == 0 && nvmtl_g2_runtime_last_fail_mask(r.cap) == 0u,
              "W16 I-3 successful encode clears last_fail_mask");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* I-1: FC capture/forwarding. Without the AIR->NIR loader selected, FC specs fail closed and bypass the hook. */
    {
        nullarc_air_nir_fc_spec_t spec;
        memset(&spec, 0, sizeof spec);
        spec.index = 0u;
        spec.data_type = NULLARC_AIR_NIR_FC_TYPE_UINT32;
        spec.byte_size = 4u;
        spec.value[0] = 1u;
        nvmtl_g1_runtime_compiled_shader out;
        memset(&out, 0, sizeof out);
        nvmtl_g2_runtime_stats_reset();
        CHECK(nvmtl_g2_runtime_compile_graphics_air_fc("air", NULLARC_AIR_NIR_STAGE_VERTEX, &spec, 1u, &out) == -1,
              "W16 I-1 FC compile fails closed when loader not selected");
        CHECK(nvmtl_g2_runtime_last_compile_error()[0] != '\0', "W16 I-1 FC refusal preserves diagnostic");
        nvmtl_g2_runtime_stats st;
        nvmtl_g2_runtime_stats_get(&st);
        CHECK(st.g2_compile_rejects == 1ull && st.g2_air_nir_attempts == 1ull && st.g2_air_nir_fallbacks == 1ull,
              "W16 I-1 FC compile telemetry counted");

        /* Capture staging setter: attach FC before pipeline, then encode fails closed SHADER_COMPILE_REJECT and
         * never invokes the mock hook. Clearing FC restores the normal hook path. */
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        rig_begin(&r, &o);
        nvmtl_g2_runtime_set_pipeline_fc(r.cap, &spec, 1u);
        rig_add_draws(&r, &o);
        rig_end(&r);
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int frc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        CHECK(frc == -1 && r.mc.calls == 0 && nvmtl_g2_runtime_last_fail_mask(r.cap) == NVMTL_G2_FB_SHADER_COMPILE_REJECT,
              "W16 I-1 captured FC specs force the g2_ex path and fail closed without the loader");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
        /* Malformed FC count rejects a fresh capture. */
        nvmtl_g2_runtime_capture *badcap = nvmtl_g2_runtime_capture_create();
        if (badcap) {
            nvmtl_g2_runtime_set_pipeline_fc(badcap, &spec, NULLARC_AIR_NIR_MAX_FC_SPECS + 1u);
            CHECK(nvmtl_g2_runtime_capture_ineligible_mask(badcap) == NVMTL_G2_FB_SHADER_COMPILE_REJECT,
                  "W16 I-1 oversized FC spec list marks capture ineligible");
            nvmtl_g2_runtime_capture_destroy(badcap);
        } else {
            CHECK(0, "W16 I-1 capture alloc");
        }
        /* Wave 16 integration: per-stage FC tables validate independently and fail closed on malformed input. */
        nvmtl_g2_runtime_capture *pcap = nvmtl_g2_runtime_capture_create();
        if (pcap) {
            nvmtl_g2_runtime_set_pipeline_fc_stage(pcap, 99u, &spec, 1u);
            CHECK(nvmtl_g2_runtime_capture_ineligible_mask(pcap) == NVMTL_G2_FB_SHADER_COMPILE_REJECT,
                  "per-stage FC setter rejects an unknown stage fail-closed");
            nvmtl_g2_runtime_capture_destroy(pcap);
        } else {
            CHECK(0, "W16 integration per-stage FC capture alloc");
        }
        pcap = nvmtl_g2_runtime_capture_create();
        if (pcap) {
            nvmtl_g2_runtime_pipeline pd;
            memset(&pd, 0, sizeof pd);
            pd.color_attachment_count = 1u;
            pd.sample_count = 1u;
            pd.fc_specs_vs = &spec;
            pd.fc_specs_vs_len = 0u; /* pointer/len mismatch */
            nvmtl_g2_runtime_capture_set_pipeline(pcap, &pd, "vs", "ps");
            CHECK(nvmtl_g2_runtime_capture_ineligible_mask(pcap) == NVMTL_G2_FB_SHADER_COMPILE_REJECT,
                  "per-stage FC pointer/len mismatch marks the capture ineligible");
            nvmtl_g2_runtime_capture_destroy(pcap);
        } else {
            CHECK(0, "W16 integration per-stage FC pipeline alloc");
        }
        pcap = nvmtl_g2_runtime_capture_create();
        if (pcap) {
            nvmtl_g2_runtime_pipeline pd;
            memset(&pd, 0, sizeof pd);
            pd.color_attachment_count = 1u;
            pd.sample_count = 1u;
            pd.fc_specs_vs = &spec;
            pd.fc_specs_vs_len = 1u;
            pd.fc_specs_ps = &spec;
            pd.fc_specs_ps_len = 1u;
            nvmtl_g2_runtime_capture_set_pipeline(pcap, &pd, "vs", "ps");
            CHECK(nvmtl_g2_runtime_capture_ineligible_mask(pcap) == NVMTL_G2_FB_NONE,
                  "valid per-stage FC tables are captured without marking the capture ineligible");
            nvmtl_g2_runtime_capture_destroy(pcap);
        } else {
            CHECK(0, "W16 integration per-stage FC valid capture alloc");
        }
    }

    /* Raised draw cap: 256 draws encode cleanly in one pass within the unified 32768-dword IB cap. */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.draw_count = (int)NVMTL_G2_MAX_DRAWS;
        const int rc = run_scene(&r, &o);
        if (rc != 0) fprintf(stderr, "W16 256-draw pass failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(rc == 0 && r.res.draws_emitted == NVMTL_G2_MAX_DRAWS && r.m.submit_calls == 1 &&
              r.res.ib_dwords <= NVMTL_NATIVE_ASYNC_IB_DWORDS,
              "W16 256-draw pass encodes within the unified IB cap");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
}


/* =========================== Wave 17B (Item 269) surgical offline fixes =========================== */

static void w17b_type_of(const char *name, nvmtl_g2_vin_type *t)
{
    memset(t, 0, sizeof *t);
    if (!nvmtl_g2_vin_type_parse_name(name, t)) memset(t, 0, sizeof *t);
}

/* Fix 2a: exhaustive GFX11 V# FORMAT + DST_SEL_X/Y/Z/W audit for all 34 VBO formats. */
static void test_wave17b_vin_format_matrix(void)
{
    typedef struct { nvmtl_g2_vbo_format_t fmt; uint32_t hw; uint32_t elem; uint32_t comps; } vfmt34;
    static const vfmt34 tab[34] = {
        { NVMTL_G2_VBO_FMT_RAW_R32F,           22u, 4u,  4u },
        { NVMTL_G2_VBO_FMT_R32G32_FLOAT,       50u, 8u,  2u },
        { NVMTL_G2_VBO_FMT_R32G32B32_FLOAT,    60u, 12u, 3u },
        { NVMTL_G2_VBO_FMT_R32G32B32A32_FLOAT, 63u, 16u, 4u },
        { NVMTL_G2_VBO_FMT_R8G8B8A8_UNORM,     42u, 4u,  4u },
        { NVMTL_G2_VBO_FMT_R16G16_UINT,        27u, 4u,  2u },
        { NVMTL_G2_VBO_FMT_R32_UINT,           20u, 4u,  1u },
        { NVMTL_G2_VBO_FMT_R32_SINT,           21u, 4u,  1u },
        { NVMTL_G2_VBO_FMT_R8G8B8A8_UINT,      46u, 4u,  4u },
        { NVMTL_G2_VBO_FMT_R32_FLOAT,          22u, 4u,  1u },
        { NVMTL_G2_VBO_FMT_R16G16_FLOAT,       29u, 4u,  2u },
        { NVMTL_G2_VBO_FMT_R16G16B16_FLOAT,    57u, 6u,  3u },
        { NVMTL_G2_VBO_FMT_R16G16B16A16_FLOAT, 57u, 8u,  4u },
        { NVMTL_G2_VBO_FMT_R16G16_SINT,        28u, 4u,  2u },
        { NVMTL_G2_VBO_FMT_R16G16B16_SINT,     56u, 6u,  3u },
        { NVMTL_G2_VBO_FMT_R16G16B16A16_SINT,  56u, 8u,  4u },
        { NVMTL_G2_VBO_FMT_R16G16_SNORM,       24u, 4u,  2u },
        { NVMTL_G2_VBO_FMT_R16G16B16_SNORM,    52u, 6u,  3u },
        { NVMTL_G2_VBO_FMT_R16G16B16A16_SNORM, 52u, 8u,  4u },
        { NVMTL_G2_VBO_FMT_R8G8_UINT,          18u, 2u,  2u },
        { NVMTL_G2_VBO_FMT_R8G8B8_UINT,        46u, 3u,  3u },
        { NVMTL_G2_VBO_FMT_R8G8_UNORM,         14u, 2u,  2u },
        { NVMTL_G2_VBO_FMT_R8G8B8_UNORM,       42u, 3u,  3u },
        { NVMTL_G2_VBO_FMT_R16G16_UNORM,       23u, 4u,  2u },
        { NVMTL_G2_VBO_FMT_R16G16B16_UNORM,    51u, 6u,  3u },
        { NVMTL_G2_VBO_FMT_R16G16B16A16_UNORM, 51u, 8u,  4u },
        { NVMTL_G2_VBO_FMT_R16G16B16A16_UINT,  55u, 8u,  4u },
        { NVMTL_G2_VBO_FMT_R32G32_SINT,        49u, 8u,  2u },
        { NVMTL_G2_VBO_FMT_R32G32B32_SINT,     59u, 12u, 3u },
        { NVMTL_G2_VBO_FMT_R32G32B32A32_SINT,  62u, 16u, 4u },
        { NVMTL_G2_VBO_FMT_R32G32_UINT,        48u, 8u,  2u },
        { NVMTL_G2_VBO_FMT_R32G32B32_UINT,     58u, 12u, 3u },
        { NVMTL_G2_VBO_FMT_R32G32B32A32_UINT,  61u, 16u, 4u },
        { NVMTL_G2_VBO_FMT_R16G16B16_UINT,     55u, 6u,  3u },
    };
    CHECK(NVMTL_G2_VBO_FMT_COUNT == 34u, "W17B VBO format enum has 34 entries");
    for (uint32_t i = 0u; i < 34u; i++) {
        const vfmt34 *c = &tab[i];
        CHECK((uint32_t)c->fmt == i, "W17B V# table covers format enum index in order");
        nvmtl_g2_vbo_format_desc_t d;
        const int ok = nvmtl_g2_vbo_format_info(c->fmt, &d);
        CHECK(ok && d.hw_format == c->hw && d.elem_bytes == c->elem,
              "W17B V# format info decodes exact GFX11 FORMAT + element size");
        const uint32_t x = (d.dst_sel >> 0) & 0x7u;
        const uint32_t y = (d.dst_sel >> 3) & 0x7u;
        const uint32_t z = (d.dst_sel >> 6) & 0x7u;
        const uint32_t w = (d.dst_sel >> 9) & 0x7u;
        CHECK(ok && x == NVMTL_GFX11_SQ_SEL_X &&
              y == (c->comps >= 2u ? NVMTL_GFX11_SQ_SEL_Y : NVMTL_GFX11_SQ_SEL_0) &&
              z == (c->comps >= 3u ? NVMTL_GFX11_SQ_SEL_Z : NVMTL_GFX11_SQ_SEL_0) &&
              w == (c->comps >= 4u ? NVMTL_GFX11_SQ_SEL_W : NVMTL_GFX11_SQ_SEL_1),
              "W17B V# DST_SEL exact: missing Y/Z read 0, missing W reads 1");
        CHECK(((d.dst_sel >> 12) & 0x7Fu) == 0u && ((d.dst_sel >> 28) & 0x3u) == 0u,
              "W17B dst_sel is packed cleanly without FORMAT/OOB bits");
        if (c->fmt == NVMTL_G2_VBO_FMT_RAW_R32F) continue;
        nvmtl_g2_vbo_binding_t b;
        memset(&b, 0, sizeof b);
        b.gpu_va = 0xFFFF800001000000ull;
        b.stride_bytes = c->elem < 4u ? 4u : c->elem;
        b.size_bytes = 4096u;
        b.num_records = 16u;
        b.format = c->fmt;
        uint32_t vd[4] = { 0u, 0u, 0u, 0u };
        const int vok = nvmtl_g2_build_vbo_vdesc(&b, vd) != NVMTL_G2_OK ? 0 : 1;
        CHECK(vok && (vd[3] & 0xFFFu) == (d.dst_sel & 0xFFFu) &&
              ((vd[3] >> 12) & 0x7Fu) == c->hw && ((vd[3] >> 28) & 0x3u) == NVMTL_G2_V_008F0C_OOB_STRUCTURED &&
              vd[2] == 16u && ((vd[1] >> 16) & 0x3FFFu) == b.stride_bytes,
              "W17B V# SQ_BUF_RSRC_WORD3 carries exact DST_SEL + FORMAT + structured OOB");
    }
    nvmtl_g2_vbo_format_desc_t d;
    CHECK(nvmtl_g2_vbo_format_info((nvmtl_g2_vbo_format_t)999, &d) == 0, "W17B unknown V# format refused");
}

/* Fix 2b: AIR-typed vertex-input parsing, direct-layout decision and Metal vertex-format conversion. */
static void test_wave17b_vin_convert_unit(void)
{
    nvmtl_g2_vin_type t;
    CHECK(nvmtl_g2_vin_type_parse_name("half4", &t) && t.present && t.valid && t.comps == 4u && t.bits == 16u &&
          t.kind == NVMTL_G2_VIN_KIND_FLOAT, "W17B AIR type half4 -> 4x16 float");
    CHECK(nvmtl_g2_vin_type_parse_name("float2", &t) && t.comps == 2u && t.bits == 32u &&
          t.kind == NVMTL_G2_VIN_KIND_FLOAT, "W17B AIR type float2 -> 2x32 float");
    CHECK(nvmtl_g2_vin_type_parse_name("short4", &t) && t.comps == 4u && t.bits == 16u &&
          t.kind == NVMTL_G2_VIN_KIND_SINT, "W17B AIR type short4 -> 4x16 sint");
    CHECK(nvmtl_g2_vin_type_parse_name("ushort3", &t) && t.comps == 3u && t.bits == 16u &&
          t.kind == NVMTL_G2_VIN_KIND_UINT, "W17B AIR type ushort3 -> 3x16 uint");
    CHECK(nvmtl_g2_vin_type_parse_name("uchar2", &t) && t.comps == 2u && t.bits == 8u &&
          t.kind == NVMTL_G2_VIN_KIND_UINT, "W17B AIR type uchar2 -> 2x8 uint");
    CHECK(nvmtl_g2_vin_type_parse_name("int4", &t) && t.comps == 4u && t.bits == 32u &&
          t.kind == NVMTL_G2_VIN_KIND_SINT, "W17B AIR type int4 -> 4x32 sint");
    CHECK(nvmtl_g2_vin_type_parse_name("uint", &t) && t.comps == 1u && t.bits == 32u &&
          t.kind == NVMTL_G2_VIN_KIND_UINT, "W17B AIR type uint -> 1x32 uint");
    CHECK(!nvmtl_g2_vin_type_parse_name("long4", &t), "W17B unknown AIR type rejected");

    static const char *kAir =
        "!5 = !{i32 0, !\"air.vertex_input\", !\"air.location_index\", i32 0, i32 1, "
        "!\"air.arg_type_name\", !\"half4\", !\"air.arg_name\", !\"a\"}\n"
        "!6 = !{i32 1, !\"air.vertex_input\", !\"air.location_index\", i32 1, i32 1, "
        "!\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"pos\"}\n"
        "!7 = !{i32 2, !\"air.vertex_input\", !\"air.location_index\", i32 2, i32 1, "
        "!\"air.arg_type_name\", !\"weird4\", !\"air.arg_name\", !\"bad\"}\n";
    nvmtl_g2_vin_type by_loc[32];
    const uint32_t seen = nvmtl_g2_vin_parse_air_inputs(kAir, by_loc);
    CHECK(seen == 3u && by_loc[0].present && by_loc[0].valid && by_loc[0].comps == 4u && by_loc[0].bits == 16u &&
          by_loc[1].present && by_loc[1].valid && by_loc[1].comps == 4u && by_loc[1].bits == 32u &&
          by_loc[2].present && !by_loc[2].valid && !by_loc[3].present,
          "W17B AIR metadata parser maps locations 0/1/2 (unrecognised type present-but-invalid)");
    CHECK(nvmtl_g2_vin_parse_air_inputs("vs_air", by_loc) == 0u && !by_loc[0].present,
          "W17B synthetic AIR without vertex_input metadata reports 0 nodes");

    nvmtl_g2_vin_type h3, h4, f3, f4, s3, s4, us3, us4, uc3, uc4, i3, i4, u4, sn3, h2, f2;
    w17b_type_of("half3", &h3); w17b_type_of("half4", &h4); w17b_type_of("float3", &f3);
    w17b_type_of("float4", &f4); w17b_type_of("short3", &s3); w17b_type_of("short4", &s4);
    w17b_type_of("ushort3", &us3); w17b_type_of("ushort4", &us4); w17b_type_of("uchar3", &uc3);
    w17b_type_of("uchar4", &uc4); w17b_type_of("int3", &i3); w17b_type_of("int4", &i4);
    w17b_type_of("uint4", &u4); w17b_type_of("float4", &sn3); w17b_type_of("half2", &h2);
    w17b_type_of("float2", &f2);
    CHECK(nvmtl_g2_vin_format_direct(NVMTL_G2_MTL_VFMT_HALF3, &h3) == 1 &&
          nvmtl_g2_vin_format_direct(NVMTL_G2_MTL_VFMT_HALF3, &h4) == 0 &&
          nvmtl_g2_vin_format_direct(NVMTL_G2_MTL_VFMT_HALF4, &h4) == 1 &&
          nvmtl_g2_vin_format_direct(NVMTL_G2_MTL_VFMT_HALF2, &h4) == 0 &&
          nvmtl_g2_vin_format_direct(NVMTL_G2_MTL_VFMT_FLOAT4, &f4) == 1 &&
          nvmtl_g2_vin_format_direct(NVMTL_G2_MTL_VFMT_FLOAT3, &f4) == 0 &&
          nvmtl_g2_vin_format_direct(NVMTL_G2_MTL_VFMT_FLOAT3, &f3) == 1 &&
          nvmtl_g2_vin_format_direct(NVMTL_G2_MTL_VFMT_SHORT3, &s3) == 1 &&
          nvmtl_g2_vin_format_direct(NVMTL_G2_MTL_VFMT_SHORT3, &s4) == 0 &&
          nvmtl_g2_vin_format_direct(NVMTL_G2_MTL_VFMT_UCHAR4, &uc4) == 1 &&
          nvmtl_g2_vin_format_direct(NVMTL_G2_MTL_VFMT_UCHAR3, &uc4) == 0 &&
          nvmtl_g2_vin_format_direct(NVMTL_G2_MTL_VFMT_SHORT3_NORMALIZED, &sn3) == 0 &&
          nvmtl_g2_vin_format_direct(NVMTL_G2_MTL_VFMT_INT3, &i4) == 0 &&
          nvmtl_g2_vin_format_direct(NVMTL_G2_MTL_VFMT_INT4, &i4) == 1 &&
          nvmtl_g2_vin_format_direct(NVMTL_G2_MTL_VFMT_UCHAR2_NORMALIZED, &f2) == 0 &&
          nvmtl_g2_vin_format_direct(NVMTL_G2_MTL_VFMT_HALF2, &h2) == 1,
          "W17B direct-vs-convert decision matrix (3-comp wider / normalized require staging)");
    nvmtl_g2_vin_type absent; memset(&absent, 0, sizeof absent);
    CHECK(nvmtl_g2_vin_format_direct(NVMTL_G2_MTL_VFMT_HALF3, &absent) == 1,
          "W17B absent AIR vertex_input (unused attribute) keeps direct path");
    CHECK(nvmtl_g2_vin_record_bytes(&h4) == 8u && nvmtl_g2_vin_record_bytes(&f4) == 16u &&
          nvmtl_g2_vin_record_bytes(&h3) == 6u && nvmtl_g2_vin_record_bytes(&h2) == 4u &&
          nvmtl_g2_vin_record_bytes(&absent) == 0u, "W17B conversion record stride");

    uint8_t src[32], dst[32];
    /* Half3 (6-byte format) -> half4 AIR type: missing W becomes 1.0 (0x3C00), bytes 6..7 ignored. */
    { static const uint8_t in[8] = { 0x00,0x34, 0x00,0x38, 0x00,0x3A, 0xAA,0xBB };
      static const uint8_t want[8] = { 0x00,0x34, 0x00,0x38, 0x00,0x3A, 0x00,0x3C };
      memset(dst, 0xEE, sizeof dst);
      CHECK(nvmtl_g2_vin_format_convert(NVMTL_G2_MTL_VFMT_HALF3, &h4, in, dst) == 8 &&
            memcmp(dst, want, 8) == 0, "W17B Half3 -> half4 converts with W=1.0"); }
    /* Short3 -> short4 and UShort3 -> ushort4: missing W becomes integer 1. */
    { static const uint8_t in[8] = { 0x10,0x00, 0x20,0x00, 0x30,0x00, 0x99,0x99 };
      static const uint8_t want[8] = { 0x10,0x00, 0x20,0x00, 0x30,0x00, 0x01,0x00 };
      memset(src, 0, sizeof src); memcpy(src, in, 8);
      CHECK(nvmtl_g2_vin_format_convert(NVMTL_G2_MTL_VFMT_SHORT3, &s4, src, dst) == 8 &&
            memcmp(dst, want, 8) == 0, "W17B Short3 -> short4 converts with W=1");
      CHECK(nvmtl_g2_vin_format_convert(NVMTL_G2_MTL_VFMT_USHORT3, &us4, src, dst) == 8 &&
            memcmp(dst, want, 8) == 0, "W17B UShort3 -> ushort4 converts with W=1"); }
    /* UChar3 -> uchar4: missing W becomes integer 1. */
    { static const uint8_t in[4] = { 0x10, 0x20, 0x30, 0xEE };
      static const uint8_t want[4] = { 0x10, 0x20, 0x30, 0x01 };
      CHECK(nvmtl_g2_vin_format_convert(NVMTL_G2_MTL_VFMT_UCHAR3, &uc4, in, dst) == 4 &&
            memcmp(dst, want, 4) == 0, "W17B UChar3 -> uchar4 converts with W=1"); }
    /* Int3 -> int4 and UInt3 -> uint4: W=1; stored bytes ignored. */
    { static const uint8_t in[16] = { 0x40,0,0,0, 0x80,0,0,0, 0xBF,0,0,0, 0x77,0x77,0x77,0x77 };
      uint32_t v4[4];
      CHECK(nvmtl_g2_vin_format_convert(NVMTL_G2_MTL_VFMT_INT3, &i4, in, dst) == 16, "W17B Int3 -> int4 writes 16B");
      memcpy(v4, dst, 16);
      CHECK(v4[0] == 0x40u && v4[1] == 0x80u && v4[2] == 0xBFu && v4[3] == 1u,
            "W17B Int3 -> int4 converts with W=1");
      CHECK(nvmtl_g2_vin_format_convert(NVMTL_G2_MTL_VFMT_UINT3, &u4, in, dst) == 16, "W17B UInt3 -> uint4 writes 16B");
      memcpy(v4, dst, 16);
      CHECK(v4[0] == 0x40u && v4[1] == 0x80u && v4[2] == 0xBFu && v4[3] == 1u,
            "W17B UInt3 -> uint4 converts with W=1"); }
    /* Short2Normalized -> float2: snorm16 / 32767. */
    { const uint8_t in[4] = { 0x00,0x20, 0x00,0x40 };
      const float want[2] = { (float)0x2000 / 32767.0f, (float)0x4000 / 32767.0f };
      CHECK(nvmtl_g2_vin_format_convert(NVMTL_G2_MTL_VFMT_SHORT2_NORMALIZED, &f2, in, dst) == 8 &&
            memcmp(dst, want, 8) == 0, "W17B Short2Normalized -> float2 conversion exact"); }
    /* Short3Normalized -> float4: third lane + default W=1.0 ; 0x8000 clamps to -1.0. */
    { const uint8_t in[8] = { 0x00,0x20, 0x00,0x40, 0x00,0x80, 0x11,0x11 };
      const float want[4] = { (float)0x2000 / 32767.0f, (float)0x4000 / 32767.0f, -1.0f, 1.0f };
      CHECK(nvmtl_g2_vin_format_convert(NVMTL_G2_MTL_VFMT_SHORT3_NORMALIZED, &f4, in, dst) == 16 &&
            memcmp(dst, want, 16) == 0, "W17B Short3Normalized -> float4 converts with W=1.0 and snorm clamp"); }
    /* UShort3Normalized -> float4: unorm16 / 65535 with W=1.0. */
    { const uint8_t in[8] = { 0x00,0x40, 0x00,0x80, 0x00,0xC0, 0x22,0x22 };
      const float want[4] = { (float)0x4000 / 65535.0f, (float)0x8000 / 65535.0f,
                              (float)0xC000 / 65535.0f, 1.0f };
      CHECK(nvmtl_g2_vin_format_convert(NVMTL_G2_MTL_VFMT_USHORT3_NORMALIZED, &f4, in, dst) == 16 &&
            memcmp(dst, want, 16) == 0, "W17B UShort3Normalized -> float4 converts with W=1.0"); }
    /* UChar3Normalized -> float4: unorm8 / 255 with W=1.0. */
    { const uint8_t in[4] = { 0x40, 0x80, 0xBF, 0x33 };
      const float want[4] = { 64.0f / 255.0f, 128.0f / 255.0f, 191.0f / 255.0f, 1.0f };
      CHECK(nvmtl_g2_vin_format_convert(NVMTL_G2_MTL_VFMT_UCHAR3_NORMALIZED, &f4, in, dst) == 16 &&
            memcmp(dst, want, 16) == 0, "W17B UChar3Normalized -> float4 converts with W=1.0"); }
    /* UChar4Normalized -> half4: exact 0.0 / 1.0 endpoints as half (0x0000 / 0x3C00). */
    { const uint8_t in[4] = { 0x00, 0xFF, 0xFF, 0xFF };
      const uint16_t want[4] = { 0x0000u, 0x3C00u, 0x3C00u, 0x3C00u };
      CHECK(nvmtl_g2_vin_format_convert(NVMTL_G2_MTL_VFMT_UCHAR4_NORMALIZED, &h4, in, dst) == 8 &&
            memcmp(dst, want, 8) == 0, "W17B UChar4Normalized -> half4 converts exact 0.0/1.0 half"); }
    /* Half2 -> half4: missing Z=0, W=1.0. */
    { const uint8_t in[4] = { 0x00,0x34, 0x00,0x38 };
      const uint16_t want[4] = { 0x3400u, 0x3800u, 0x0000u, 0x3C00u };
      CHECK(nvmtl_g2_vin_format_convert(NVMTL_G2_MTL_VFMT_HALF2, &h4, in, dst) == 8 &&
            memcmp(dst, want, 8) == 0, "W17B Half2 -> half4 fills Z=0 and W=1.0"); }
    /* Float3 -> float4: missing W=1.0f. */
    { const float in[3] = { 0.25f, 0.5f, 0.75f };
      const float want[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
      CHECK(nvmtl_g2_vin_format_convert(NVMTL_G2_MTL_VFMT_FLOAT3, &f4, (const uint8_t *)in, dst) == 16 &&
            memcmp(dst, want, 16) == 0, "W17B Float3 -> float4 fills W=1.0"); }
    /* Half3 -> float4 (f16 -> f32). */
    { const uint16_t in[3] = { 0x3400u, 0x3800u, 0x3A00u };
      const float want[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
      CHECK(nvmtl_g2_vin_format_convert(NVMTL_G2_MTL_VFMT_HALF3, &f4, (const uint8_t *)in, dst) == 16 &&
            memcmp(dst, want, 16) == 0, "W17B Half3 -> float4 widens f16 to f32 with W=1.0"); }
    /* Short3Normalized -> half4: endpoint conversion (-1.0, 0.0, 1.0, 1.0). */
    { const int16_t in[3] = { -32768, 0, 32767 };
      const uint16_t want[4] = { 0xBC00u, 0x0000u, 0x3C00u, 0x3C00u };
      CHECK(nvmtl_g2_vin_format_convert(NVMTL_G2_MTL_VFMT_SHORT3_NORMALIZED, &h4, (const uint8_t *)in, dst) == 8 &&
            memcmp(dst, want, 8) == 0, "W17B Short3Normalized -> half4 converts -1/0/1 endpoints + W=1.0"); }
    /* Unsupported combinations fail closed. */
    { const uint8_t in[16] = { 0 };
      CHECK(nvmtl_g2_vin_format_convert(NVMTL_G2_MTL_VFMT_UCHAR4_NORMALIZED, &i4, in, dst) == -1,
            "W17B normalized format -> int AIR type fails closed");
      CHECK(nvmtl_g2_vin_format_convert(NVMTL_G2_MTL_VFMT_SHORT4, &u4, in, dst) == -1,
            "W17B sint format -> uint AIR type fails closed");
      CHECK(nvmtl_g2_vin_format_convert(NVMTL_G2_MTL_VFMT_FLOAT4, &i4, in, dst) == -1,
            "W17B float format -> int AIR type fails closed"); }
}

/* Fix 4: validate_compiled_air texture-kind gate (GFX_TEX_EXT default-off fail-closed, opt-in admitted). */
static void test_wave17b_tex_kind_gate_hook(void)
{
    g2_test_env e_ext, e_tex;
    g2_test_env_save(&e_ext, "NVMTL_AIR_COMPILER_GFX_TEX_EXT");
    g2_test_env_save(&e_tex, "NVMTL_AIR_COMPILER_TEX");
    unsetenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT");
    unsetenv("NVMTL_AIR_COMPILER_TEX");

    mock_compile_ctx mc;
    mock_compile_reset(&mc);
    mc.force_textures = 1;
    mc.force_ps_textures = 1;
    mc.force_n_tex = 1;
    mc.force_n_samp = 1;
    mc.force_tex_binding_map = 1;
    nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile_graphics, &mc);

    nvmtl_g1_runtime_compiled_shader out;
    mc.force_tex_kind = NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D_ARRAY;
    mc.force_tex_metal_index = 0;
    memset(&out, 0, sizeof out);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == -1 &&
          strstr(nvmtl_g2_runtime_last_compile_error(), "kind 2 is not admitted") != NULL,
          "W17B GFX_TEX_EXT default-off rejects TEXTURE_2D_ARRAY kind with a distinct kind diagnostic");
    nvmtl_g1_runtime_compiled_shader_free(&out);
    mc.force_tex_kind = NVMTL_G1_TEX_SLOT_KIND_DEPTH_2D;
    memset(&out, 0, sizeof out);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == -1 &&
          strstr(nvmtl_g2_runtime_last_compile_error(), "kind 5 is not admitted") != NULL,
          "W17B GFX_TEX_EXT default-off rejects DEPTH_2D kind fail-closed");
    nvmtl_g1_runtime_compiled_shader_free(&out);

    setenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT", "yes", 1);
    mc.force_tex_kind = NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D_ARRAY;
    memset(&out, 0, sizeof out);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == -1,
          "W17B GFX_TEX_EXT non-exact value stays fail-closed");
    nvmtl_g1_runtime_compiled_shader_free(&out);
    setenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT", "1", 1);

    mc.force_tex_kind = NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D_ARRAY;
    memset(&out, 0, sizeof out);
    const int rc_arr = nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out);
    if (rc_arr != 0) fprintf(stderr, "W17B kind=2 opt-in failed: %s\n", nvmtl_g2_runtime_last_compile_error());
    CHECK(rc_arr == 0 && out.has_textures && out.n_textures == 1u && out.tex_slots[0].kind == 2u,
          "W17B GFX_TEX_EXT=1 admits TEXTURE_2D_ARRAY (kind 2) within the 8-slot limit");
    nvmtl_g1_runtime_compiled_shader_free(&out);
    mc.force_tex_kind = NVMTL_G1_TEX_SLOT_KIND_DEPTH_2D;
    memset(&out, 0, sizeof out);
    const int rc_dep = nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out);
    if (rc_dep != 0) fprintf(stderr, "W17B kind=5 opt-in failed: %s\n", nvmtl_g2_runtime_last_compile_error());
    CHECK(rc_dep == 0 && out.tex_slots[0].kind == 5u,
          "W17B GFX_TEX_EXT=1 admits DEPTH_2D (kind 5) within the 8-slot limit");
    nvmtl_g1_runtime_compiled_shader_free(&out);
    mc.force_tex_kind = 3; /* TEXTURE_3D is never admitted by this gate */
    memset(&out, 0, sizeof out);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == -1 &&
          strstr(nvmtl_g2_runtime_last_compile_error(), "kind 3 is not admitted") != NULL,
          "W17B kind 3 (TEXTURE_3D) remains fail-closed under the GFX_TEX_EXT gate");
    nvmtl_g1_runtime_compiled_shader_free(&out);
    mc.force_tex_kind = NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D_ARRAY;
    mc.force_tex_metal_index = NVMTL_G2_RUNTIME_MAX_FRAG_TEXTURES; /* 8 -> OOB */
    memset(&out, 0, sizeof out);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == -1 &&
          strstr(nvmtl_g2_runtime_last_compile_error(), "exceeds G2 slot limit") != NULL &&
          strstr(nvmtl_g2_runtime_last_compile_error(), "not admitted") == NULL,
          "W17B slot OOB keeps the distinct slot-limit diagnostic (not the kind error)");
    nvmtl_g1_runtime_compiled_shader_free(&out);
    mc.force_tex_kind = NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D;
    memset(&out, 0, sizeof out);
    CHECK(nvmtl_g2_runtime_compile_graphics_air("ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, &out) == -1 &&
          strstr(nvmtl_g2_runtime_last_compile_error(), "exceeds G2 slot limit") != NULL,
          "W17B TEXTURE_2D slot index 8 exceeds the G2 slot limit 8");
    nvmtl_g1_runtime_compiled_shader_free(&out);

    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    g2_test_env_restore(&e_tex);
    g2_test_env_restore(&e_ext);
}

/* Fix 3: point-sprite ctx registers + compiled PA_CL_VS_OUT_CNTL (USE_VTX_POINT_SIZE) in the G2 IB. */
static void test_wave17b_point_sprite_emit(void)
{
    test_rig r;
    scene_opts o;
    rig_init(&r);
    scene_opts_defaults(&o);
    o.set_pipe = 1;
    memset(&o.pipe, 0, sizeof o.pipe);
    o.pipe.color_attachment_count = 1u;
    o.pipe.sample_count = 1u;
    o.pipe.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    o.pipe.color_write_mask[0] = 0xFu;
    o.prim_set = 1;
    o.prim_type = NVMTL_G2_MTL_PRIM_POINT;
    rig_build_scene(&r, &o);
    r.mc.force_pa_cl_vs_out = 0x01210000u; /* USE_VTX_POINT_SIZE | MISC_VEC/SIDE_BUS (compiled [[point_size]]) */
    r.mc.force_vs_pos_format = 0x44u;      /* Wave 18A: POS0=4COMP | POS1=4COMP (PSIZE export slot) */
    r.mc.force_ps_interp = 1;
    r.mc.force_ps_cntl0 = 0x00020020;       /* PT_SPRITE_TEX(1) | OFFSET(0x20) for [[point_coord]] */
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "W17B point-sprite encode failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc == 0 && r.res.draws_emitted == 1u && r.m.submit_calls == 1,
          "W17B point-sprite pass with compiled PA_CL_VS_OUT_CNTL encodes and validates");
    uint32_t v = 0u;
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_0286D4_SPI_INTERP_CONTROL_0, &v) == 0 &&
          v == NVMTL_G2_SPI_INTERP_CONTROL_0_POINT_SPRITE && v == 0x0000086Bu,
          "W17B SPI_INTERP_CONTROL_0 = PNT_SPRITE_ENA | OVRD(S,T,0,1) | TOP_1=0 (top-left 0 origin)");
    CHECK((v & NVMTL_G2_S_0286D4_PNT_SPRITE_ENA(1u)) != 0u &&
          ((v >> 2) & 0x7u) == NVMTL_G2_V_0286D4_SPI_PNT_SPRITE_SEL_S &&
          ((v >> 5) & 0x7u) == NVMTL_G2_V_0286D4_SPI_PNT_SPRITE_SEL_T &&
          ((v >> 8) & 0x7u) == NVMTL_G2_V_0286D4_SPI_PNT_SPRITE_SEL_0 &&
          ((v >> 11) & 0x7u) == NVMTL_G2_V_0286D4_SPI_PNT_SPRITE_SEL_1 &&
          ((v >> 14) & 0x1u) == 0u,
          "W17B SPI_INTERP_CONTROL_0 field-by-field sprite override encodings");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028A00_PA_SU_POINT_SIZE, &v) == 0 &&
          v == NVMTL_G2_PA_SU_POINT_SIZE_DEFAULT && v == (8u | (8u << 16)),
          "W17B PA_SU_POINT_SIZE fallback window 8x8 (matches RADV/G0/G1)");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_028A04_PA_SU_POINT_MINMAX, &v) == 0 &&
          v == NVMTL_G2_PA_SU_POINT_MINMAX_DEFAULT && v == 0xFFFF0000u,
          "W17B PA_SU_POINT_MINMAX default window");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_02881C_PA_CL_VS_OUT_CNTL, &v) == 0 &&
          v == 0x01210000u,
          "W17B PA_CL_VS_OUT_CNTL carries compiled USE_VTX_POINT_SIZE from the VS");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_R_02870C_SPI_SHADER_POS_FORMAT, &v) == 0 &&
          v == 0x00000044u,
          "W18A SPI_SHADER_POS_FORMAT carries compiled POS0=4COMP | POS1=4COMP for the point-size VS");
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 0u, NVMTL_G2_R_028644_SPI_PS_INPUT_CNTL_0, &v) == 0 &&
          v == 0x00020020u,
          "W17B SPI_PS_INPUT_CNTL_0 carries PT_SPRITE_TEX for the [[point_coord]] slot");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Wave 18A: USE_VTX_POINT_SIZE with POS1 disabled must fail closed (zero-size point rasterisation). */
    {
        test_rig rbad;
        scene_opts obad;
        rig_init(&rbad);
        scene_opts_defaults(&obad);
        obad.set_pipe = 1;
        memset(&obad.pipe, 0, sizeof obad.pipe);
        obad.pipe.color_attachment_count = 1u;
        obad.pipe.sample_count = 1u;
        obad.pipe.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
        obad.pipe.color_write_mask[0] = 0xFu;
        obad.prim_set = 1;
        obad.prim_type = NVMTL_G2_MTL_PRIM_POINT;
        rig_build_scene(&rbad, &obad);
        rbad.mc.force_pa_cl_vs_out = 0x01210000u;
        rbad.mc.force_vs_pos_format = 0x04u; /* POS0 only: POS1 export missing */
        rig_install_hook(&rbad);
        nvmtl_g2_runtime_stats_reset();
        const int rc_bad = nvmtl_g2_runtime_encode_and_submit(rbad.cap, &rbad.io, &rbad.res);
        CHECK(rc_bad == -1 && rbad.m.submit_calls == 0 &&
              strstr(nvmtl_g2_runtime_last_error(), "POS1 export") != NULL,
              "W18A USE_VTX_POINT_SIZE without SPI_SHADER_POS_FORMAT POS1 export fails closed");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&rbad);
    }

    /* Pure-C descriptor-table check: PA_CL_VS_OUT_CNTL default 0 still accepted (no point_size export). */
    {
        test_rig r2;
        scene_opts o2;
        rig_init(&r2);
        scene_opts_defaults(&o2);
        const int rc2 = run_scene(&r2, &o2);
        CHECK(rc2 == 0 && test_ib_find_reg(r2.m.last_ib, r2.m.last_ib_dwords, 0u,
                                           NVMTL_R_02881C_PA_CL_VS_OUT_CNTL, &v) == 0 && v == 0u,
              "W17B default pipeline still emits PA_CL_VS_OUT_CNTL=0 and sprite defaults");
        CHECK(test_ib_find_reg(r2.m.last_ib, r2.m.last_ib_dwords, 0u,
                               NVMTL_R_02870C_SPI_SHADER_POS_FORMAT, &v) == 0 && v == 0x00000004u,
              "W18A default pipeline emits SPI_SHADER_POS_FORMAT=POS0_4COMP (0x04)");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r2);
    }
}

/* Fix 2c: runtime encode stages converted vertex records into the aux slot and points the vin table at them. */
static void test_wave17b_vdesc_conversion_encode(void)
{
    static const char *kAir =
        "!5 = !{i32 0, !\"air.vertex_input\", !\"air.location_index\", i32 0, i32 1, "
        "!\"air.arg_type_name\", !\"half4\", !\"air.arg_name\", !\"a\"}\n"
        "!6 = !{i32 1, !\"air.vertex_input\", !\"air.location_index\", i32 1, i32 1, "
        "!\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"pos\"}\n";
    static const char *kAirNorm =
        "!5 = !{i32 0, !\"air.vertex_input\", !\"air.location_index\", i32 0, i32 1, "
        "!\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"a\"}\n";
    uint8_t host[256];
    uint8_t *aux = (uint8_t *)calloc(4096u, 1u);
    if (!aux) { CHECK(0, "aux alloc"); return; }
    /* Build host vertex records: stride 32, location 0 at +0, location 1 (float4 pos) at +16. */
    memset(host, 0xEE, sizeof host);
    for (int v = 0; v < 3; v++) {
        uint8_t *rec = host + (size_t)v * 32u;
        const uint16_t hs[3] = { (uint16_t)(0x3400u + (uint16_t)v * 0x0400u), 0x3800u, 0x3A00u };
        memcpy(rec + 0, hs, 6u);            /* bytes 6..7 stay 0xEE (must be ignored; W synthesized) */
        const float pos[4] = { 0.25f * (float)v, 0.5f, 0.0f, 1.0f };
        memcpy(rec + 16, pos, 16u);
    }

    nvmtl_g2_runtime_pipeline pd;
    memset(&pd, 0, sizeof pd);
    pd.color_attachment_count = 1u;
    pd.sample_count = 1u;
    pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    pd.color_write_mask[0] = 0xFu;
    pd.has_vertex_descriptor = 1;
    pd.vertex_attr_count = 2u;
    pd.vertex_attrs[0].attribute_index = 0u; pd.vertex_attrs[0].buffer_index = 0u;
    pd.vertex_attrs[0].format = NVMTL_G2_MTL_VFMT_HALF3; pd.vertex_attrs[0].offset = 0u;
    pd.vertex_attrs[1].attribute_index = 1u; pd.vertex_attrs[1].buffer_index = 0u;
    pd.vertex_attrs[1].format = NVMTL_G2_MTL_VFMT_FLOAT4; pd.vertex_attrs[1].offset = 16u;
    pd.vertex_layout_count = 1u;
    pd.vertex_layouts[0].present = 1u;
    pd.vertex_layouts[0].stride_bytes = 32u;
    pd.vertex_layouts[0].step_function = NVMTL_G2_MTL_VSTEP_PER_VERTEX;
    pd.vertex_layouts[0].step_rate = 1u;

    scene_opts o;
    scene_opts_defaults(&o);
    o.set_pipe = 1; o.pipe = pd;
    o.with_vbo = 1; o.vbo_stride = 32u; o.vbo_size = 256ull;
    o.draw_count = 1; o.vertex_count = 3u;
    o.vs_air_text = kAir;

    test_rig r;
    rig_init(&r);
    rig_build_scene(&r, &o);
    r.m.host_vbo = host;
    r.mc.force_vs_nbuffers = 0;
    r.mc.force_vs_inputs = 2;
    r.mc.force_vs_exports = 1;
    r.io.aux_va = T_AUX_VA; r.io.aux_cpu_buf = aux; r.io.aux_cap = 4096u;
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    const uint32_t need = (uint32_t)nvmtl_g2_runtime_capture_aux_bytes_needed(r.cap);
    const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "W17B vdesc conversion encode failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc == 0 && r.res.draws_emitted == 1u && r.m.submit_calls == 1 && r.m.host_vbo_lookups == 1,
          "W17B Half3 stage_in draw encodes with one host lookup");
    CHECK(need == NVMTL_G2_RUNTIME_VIN_TABLE_BYTES + 32u + NVMTL_G2_RUNTIME_VBO_TABLE_BYTES &&
          r.res.aux_bytes_written == NVMTL_G2_RUNTIME_VIN_TABLE_BYTES + 32u,
          "W17B/W18A aux budget reserves the 16B-aligned converted-record bytes (3 x 8B Half3 -> 32B)");
    uint64_t e0va = 0ull, e1va = 0ull; uint32_t e0s = 0u, e0o = 0u, e1s = 0u, e1o = 0u;
    memcpy(&e0va, aux + 0u, 8u); memcpy(&e0s, aux + 8u, 4u); memcpy(&e0o, aux + 12u, 4u);
    memcpy(&e1va, aux + 16u, 8u); memcpy(&e1s, aux + 24u, 4u); memcpy(&e1o, aux + 28u, 4u);
    CHECK(e0va == T_AUX_VA + NVMTL_G2_RUNTIME_VIN_TABLE_BYTES && e0s == 8u && e0o == 0u,
          "W17B converted Half3 vin entry points at the staged record block (stride 8, offset 0)");
    CHECK(e1va == T_VBO_VA && e1s == 32u && e1o == 16u,
          "W17B direct Float4 vin entry still points at the original VBO");
    for (int v = 0; v < 3; v++) {
        const uint8_t *rec = aux + NVMTL_G2_RUNTIME_VIN_TABLE_BYTES + (size_t)v * 8u;
        const uint16_t want[4] = { (uint16_t)(0x3400u + (uint16_t)v * 0x0400u), 0x3800u, 0x3A00u, 0x3C00u };
        CHECK(memcmp(rec, want, 8u) == 0, "W17B staged Half3 record has synthesized W=1.0 (0x3C00)");
    }
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Short3Normalized -> float4 AIR type: norm conversion staged with W=1.0. */
    memset(aux, 0, 4096u);
    memset(host, 0, sizeof host);
    for (int v = 0; v < 3; v++) {
        uint8_t *rec = host + (size_t)v * 32u;
        const int16_t hs[3] = { 0x2000, 0x4000, 0x7FFF };
        memcpy(rec, hs, 6u);
    }
    nvmtl_g2_runtime_pipeline pdn = pd;
    pdn.vertex_attrs[0].format = NVMTL_G2_MTL_VFMT_SHORT3_NORMALIZED;
    pdn.vertex_attr_count = 1u;
    pdn.vertex_attrs[1] = (nvmtl_g2_runtime_vertex_attr){0};
    scene_opts on = o;
    on.pipe = pdn;
    on.vs_air_text = kAirNorm;
    rig_init(&r);
    rig_build_scene(&r, &on);
    r.m.host_vbo = host;
    r.mc.force_vs_nbuffers = 0;
    r.mc.force_vs_inputs = 1;
    r.mc.force_vs_exports = 1;
    r.io.aux_va = T_AUX_VA; r.io.aux_cpu_buf = aux; r.io.aux_cap = 4096u;
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    const int rcn = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (rcn != 0) fprintf(stderr, "W17B norm conversion encode failed: %s\n", nvmtl_g2_runtime_last_error());
    uint64_t nva = 0ull; uint32_t ns = 0u, no = 0u;
    memcpy(&nva, aux + 0u, 8u); memcpy(&ns, aux + 8u, 4u); memcpy(&no, aux + 12u, 4u);
    const float wantf[4] = { (float)0x2000 / 32767.0f, (float)0x4000 / 32767.0f, 1.0f, 1.0f };
    CHECK(rcn == 0 && r.res.aux_bytes_written == NVMTL_G2_RUNTIME_VIN_TABLE_BYTES + 3u * 16u,
          "W17B Short3Normalized draw stages 3 x 16B float4 records");
    CHECK(nva == T_AUX_VA + NVMTL_G2_RUNTIME_VIN_TABLE_BYTES && ns == 16u && no == 0u &&
          memcmp(aux + NVMTL_G2_RUNTIME_VIN_TABLE_BYTES, wantf, 16u) == 0,
          "W17B staged Short3Normalized record is normalized float4 with W=1.0");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Direct-format compat (UChar4 + uchar4) keeps the raw vin table (no aux staging bytes). */
    memset(aux, 0, 4096u);
    nvmtl_g2_runtime_pipeline pdd = pdn;
    pdd.vertex_attrs[0].format = NVMTL_G2_MTL_VFMT_UCHAR4;
    static const char *kAirUc =
        "!5 = !{i32 0, !\"air.vertex_input\", !\"air.location_index\", i32 0, i32 1, "
        "!\"air.arg_type_name\", !\"uchar4\", !\"air.arg_name\", !\"a\"}\n";
    scene_opts od = on;
    od.pipe = pdd; od.vs_air_text = kAirUc;
    rig_init(&r);
    rig_build_scene(&r, &od);
    r.mc.force_vs_nbuffers = 0; r.mc.force_vs_inputs = 1; r.mc.force_vs_exports = 1;
    r.io.aux_va = T_AUX_VA; r.io.aux_cpu_buf = aux; r.io.aux_cap = 4096u;
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    const int rcd = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    memcpy(&nva, aux + 0u, 8u); memcpy(&ns, aux + 8u, 4u); memcpy(&no, aux + 12u, 4u);
    CHECK(rcd == 0 && r.res.aux_bytes_written == NVMTL_G2_RUNTIME_VIN_TABLE_BYTES &&
          nva == T_VBO_VA && ns == 32u && no == 0u && r.m.host_vbo_lookups == 0,
          "W17B direct uchar4 stage_in skips conversion staging and keeps the raw vin entry");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Fail-closed paths: indexed draw needing conversion, missing host map, unsupported AIR type. */
    scene_opts oi = o; oi.indexed_mode = 1; oi.vbo_stride = 32u; oi.pipe = pd;
    rig_init(&r);
    rig_build_scene(&r, &oi);
    r.m.host_vbo = host;
    r.mc.force_vs_nbuffers = 0; r.mc.force_vs_inputs = 2; r.mc.force_vs_exports = 1;
    r.io.aux_va = T_AUX_VA; r.io.aux_cpu_buf = aux; r.io.aux_cap = 4096u;
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == -1 && r.m.submit_calls == 0 &&
          strstr(nvmtl_g2_runtime_last_error(), "conversion stage unsupported") != NULL,
          "W17B indexed draw requiring vertex conversion fails closed to RADV");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    rig_init(&r);
    rig_build_scene(&r, &o);
    r.m.host_vbo = NULL; /* no host mapping available */
    r.mc.force_vs_nbuffers = 0; r.mc.force_vs_inputs = 2; r.mc.force_vs_exports = 1;
    r.io.aux_va = T_AUX_VA; r.io.aux_cpu_buf = aux; r.io.aux_cap = 4096u;
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == -1 && r.m.submit_calls == 0,
          "W17B conversion without a host buffer mapping fails closed");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    static const char *kAirBad =
        "!5 = !{i32 0, !\"air.vertex_input\", !\"air.location_index\", i32 0, i32 1, "
        "!\"air.arg_type_name\", !\"long4\", !\"air.arg_name\", !\"a\"}\n";
    scene_opts ob = o; ob.vs_air_text = kAirBad;
    rig_init(&r);
    rig_build_scene(&r, &ob);
    r.m.host_vbo = host;
    r.mc.force_vs_nbuffers = 0; r.mc.force_vs_inputs = 2; r.mc.force_vs_exports = 1;
    r.io.aux_va = T_AUX_VA; r.io.aux_cpu_buf = aux; r.io.aux_cap = 4096u;
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    CHECK(nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res) == -1 && r.m.submit_calls == 0 &&
          strstr(nvmtl_g2_runtime_last_error(), "vertex-input type is unsupported") != NULL,
          "W17B unrecognised AIR vertex-input type fails closed");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);
    free(aux);
}

/* Wave 18A (Item 270): two-draw Half3 conversion + stage_in keeps both VIN tables 16B aligned. */
static void test_wave18a_two_draw_vfmt_aux_align(void)
{
    static const char *kAir =
        "!5 = !{i32 0, !\"air.vertex_input\", !\"air.location_index\", i32 0, i32 1, "
        "!\"air.arg_type_name\", !\"half4\", !\"air.arg_name\", !\"a\"}\n"
        "!6 = !{i32 1, !\"air.vertex_input\", !\"air.location_index\", i32 1, i32 1, "
        "!\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"pos\"}\n";
    uint8_t host[256];
    uint8_t *aux = (uint8_t *)calloc(4096u, 1u);
    if (!aux) { CHECK(0, "aux alloc"); return; }
    memset(host, 0xEE, sizeof host);
    for (int v = 0; v < 3; v++) {
        uint8_t *rec = host + (size_t)v * 32u;
        const uint16_t hs[3] = { (uint16_t)(0x3400u + (uint16_t)v * 0x0400u), 0x3800u, 0x3A00u };
        memcpy(rec + 0, hs, 6u);
        const float pos[4] = { 0.25f * (float)v, 0.5f, 0.0f, 1.0f };
        memcpy(rec + 16, pos, 16u);
    }

    nvmtl_g2_runtime_pipeline pd;
    memset(&pd, 0, sizeof pd);
    pd.color_attachment_count = 1u;
    pd.sample_count = 1u;
    pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    pd.color_write_mask[0] = 0xFu;
    pd.has_vertex_descriptor = 1;
    pd.vertex_attr_count = 2u;
    pd.vertex_attrs[0] = (nvmtl_g2_runtime_vertex_attr){ .attribute_index = 0u, .buffer_index = 0u,
                            .offset = 0u, .format = NVMTL_G2_MTL_VFMT_HALF3 };
    pd.vertex_attrs[1] = (nvmtl_g2_runtime_vertex_attr){ .attribute_index = 1u, .buffer_index = 0u,
                            .offset = 16u, .format = NVMTL_G2_MTL_VFMT_FLOAT4 };
    pd.vertex_layout_count = 1u;
    pd.vertex_layouts[0].present = 1u;
    pd.vertex_layouts[0].stride_bytes = 32u;
    pd.vertex_layouts[0].step_function = NVMTL_G2_MTL_VSTEP_PER_VERTEX;
    pd.vertex_layouts[0].step_rate = 1u;

    scene_opts o;
    scene_opts_defaults(&o);
    o.set_pipe = 1; o.pipe = pd;
    o.with_vbo = 1; o.vbo_stride = 32u; o.vbo_size = 256ull;
    o.draw_count = 2; o.vertex_count = 3u;
    o.vs_air_text = kAir;

    test_rig r;
    rig_init(&r);
    rig_build_scene(&r, &o);
    r.m.host_vbo = host;
    r.mc.force_vs_nbuffers = 0;
    r.mc.force_vs_inputs = 2;
    r.mc.force_vs_exports = 1;
    r.io.aux_va = T_AUX_VA; r.io.aux_cpu_buf = aux; r.io.aux_cap = 4096u;
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    const uint32_t need = (uint32_t)nvmtl_g2_runtime_capture_aux_bytes_needed(r.cap);
    const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "W18A two-draw Half3 encode failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc == 0 && r.res.draws_emitted == 2u && r.m.submit_calls == 1,
          "W18A two-draw Half3 conversion + stage_in encodes both draws");
    /* Per draw: aligned VIN table (512) + aligned staged block (3 x 8B -> 32B) + VBO table reserve. */
    CHECK(need == 2u * (NVMTL_G2_RUNTIME_VIN_TABLE_BYTES + 32u + NVMTL_G2_RUNTIME_VBO_TABLE_BYTES) &&
          r.res.aux_bytes_written == 2u * (NVMTL_G2_RUNTIME_VIN_TABLE_BYTES + 32u),
          "W18A two-draw aux_bytes_needed mirrors the aligned encoder cursor exactly");

    /* Recover each draw's VIN table BDA from the VS user SGPRs (slots 4/5: GS_0 + 16/20). */
    uint64_t vin_va[2] = { 0ull, 0ull };
    int vin_seen[2] = { 0, 0 };
    uint32_t cur_draw = 0u, lo[2] = { 0u, 0u }, hi[2] = { 0u, 0u };
    int have_lo[2] = { 0, 0 }, have_hi[2] = { 0, 0 };
    size_t pos = 0u;
    while (pos < r.m.last_ib_dwords) {
        const uint32_t hdr = r.m.last_ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (payload > r.m.last_ib_dwords - pos - 1u) break;
        if (op == NVMTL_GFX11_PKT3_SET_SH_REG && payload >= 2u) {
            const uint32_t base = NVMTL_GFX11_SH_REG_BASE + ((r.m.last_ib[pos + 1u] & 0xFFFFu) << 2);
            for (uint32_t k = 0u; k < payload - 1u; k++) {
                const uint32_t reg = base + k * 4u;
                if (cur_draw < 2u && reg == NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 16u) {
                    lo[cur_draw] = r.m.last_ib[pos + 2u + k]; have_lo[cur_draw] = 1;
                } else if (cur_draw < 2u && reg == NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 20u) {
                    hi[cur_draw] = r.m.last_ib[pos + 2u + k]; have_hi[cur_draw] = 1;
                }
            }
        } else if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO) {
            if (cur_draw < 2u && have_lo[cur_draw] && have_hi[cur_draw]) {
                vin_va[cur_draw] = ((uint64_t)hi[cur_draw] << 32) | lo[cur_draw];
                vin_seen[cur_draw] = 1;
            }
            cur_draw++;
        }
        pos += 1u + (size_t)payload;
    }
    CHECK(vin_seen[0] && vin_seen[1] &&
          (vin_va[0] % 16ull) == 0ull && (vin_va[1] % 16ull) == 0ull &&
          vin_va[0] == T_AUX_VA && vin_va[1] == T_AUX_VA + 544ull,
          "W18A both draws' vin_table_va are 16B aligned (second table at aux+544 after 32B staging)");

    uint64_t bva0 = 0ull, bva1 = 0ull; uint32_t s0 = 0u, o0 = 0u, s1 = 0u, o1 = 0u;
    memcpy(&bva0, aux + 0u, 8u); memcpy(&s0, aux + 8u, 4u); memcpy(&o0, aux + 12u, 4u);
    memcpy(&bva1, aux + 544u, 8u); memcpy(&s1, aux + 552u, 4u); memcpy(&o1, aux + 556u, 4u);
    CHECK(bva0 == T_AUX_VA + 512ull && s0 == 8u && o0 == 0u &&
          bva1 == T_AUX_VA + 1056ull && s1 == 8u && o1 == 0u,
          "W18A draw 0/1 VIN entries point at 16B-aligned staged Half3 blocks (aux+512, aux+1056)");

    int rec_ok = 1;
    for (int d = 0; d < 2; d++) {
        const size_t base = (d == 0) ? 512u : 1056u;
        for (int v = 0; v < 3; v++) {
            const uint16_t want[4] = { (uint16_t)(0x3400u + (uint16_t)v * 0x0400u), 0x3800u, 0x3A00u, 0x3C00u };
            if (memcmp(aux + base + (size_t)v * 8u, want, 8u) != 0) rec_ok = 0;
        }
    }
    CHECK(rec_ok, "W18A both draws stage converted Half3 records with synthesized W=1.0");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);
    free(aux);
}

/* Fix 1: encoder-sequence / event-only blit record contract (pure-C mirror of NVMTLObjects.m). */
static void test_wave17b_case_c_event_only_blit_rec(void)
{
    nvmtl_drv_blit_rec evrec;
    memset(&evrec, 0, sizeof evrec);
    evrec.candidate = 1;
    evrec.n_ops = 0u;
    nvmtl_drv_blit_rec realrec = evrec;
    realrec.n_ops = 1u;

    /* 1. encodeWaitForEvent (0-op event-only blit record) -> render encoder -> single-pass G2 commit admitted. */
    const int drop1 = nvmtl_blit_rec_event_only_drop(&evrec, 0);
    const uint32_t fb1 = nvmtl_native_g2_cb_fallback_reasons(1, 1, 0, drop1 ? 0 : 1, 0, 0, 0);
    CHECK(drop1 == 1 && fb1 == 0u,
          "W17B Case C: event-only blit record dropped before render-first G2 snapshot (mixed_encoder falls back = 0)");

    /* 2. render -> blit encoder with a real blit copy: mixed Render G2 -> MEC Blit chain admitted. */
    uint8_t seq2[2] = { NVMTL_MIXED_ENC_KIND_RENDER, NVMTL_MIXED_ENC_KIND_BLIT };
    uint32_t nre = 0u;
    nvmtl_mixed_cb_inputs in2;
    memset(&in2, 0, sizeof in2);
    in2.g2_used = 1; in2.render_kind = 1; in2.n_enc = 2; in2.render_encoders = 1;
    in2.blit_used = 1; in2.blit_after_render = nvmtl_mixed_cb_seq_render_then_blit(seq2, 2u, &nre);
    in2.render_eligible = 1;
    in2.blit_eligible = (nvmtl_blit_rec_event_only_drop(&realrec, 1) == 0) &&
                        nvmtl_mixed_cb_blit_rec_eligible(&realrec);
    CHECK(nre == 1u && in2.blit_after_render == 1 && in2.blit_eligible == 1 &&
          nvmtl_mixed_cb_decide(&in2) == NVMTL_MIXED_CB_RENDER_BLIT_CHAIN &&
          nvmtl_blit_rec_event_only_drop(&realrec, 1) == 0,
          "W17B mixed split: render -> real blit copy still admitted as RENDER_BLIT_CHAIN");

    /* 3. blit encoder with a real op -> render encoder: fail closed, record never dropped. */
    uint8_t seq3[2] = { NVMTL_MIXED_ENC_KIND_BLIT, NVMTL_MIXED_ENC_KIND_RENDER };
    nvmtl_mixed_cb_inputs in3;
    memset(&in3, 0, sizeof in3);
    in3.g2_used = 1; in3.render_kind = 1; in3.n_enc = 2; in3.render_encoders = 1;
    in3.blit_used = 1; in3.blit_after_render = nvmtl_mixed_cb_seq_render_then_blit(seq3, 2u, &nre);
    in3.render_eligible = 1; in3.blit_eligible = 0; /* prior blit latched ineligible */
    const nvmtl_mixed_cb_decision d3 = nvmtl_mixed_cb_decide(&in3);
    const uint32_t fb3 = nvmtl_native_g2_cb_fallback_reasons(1, 2, 1, 1, 0, 0, 0);
    CHECK(nvmtl_blit_rec_event_only_drop(&realrec, 1) == 0 &&
          d3 == NVMTL_MIXED_CB_FALLBACK_UNSUPPORTED_SEQ && fb3 == NVMTL_NATIVE_CB_FB_MIXED_ENCODER,
          "W17B fail-closed: real blit op -> render encoder stays RADV with mixed-encoder fallback");
    (void)seq2; (void)seq3;
    (void)evrec; (void)realrec;
}

/* Fix 2/3/4/5 live-dylib tests (read-only /Library/GPUBundles/nvmtl/libnullarc_air_nir.dylib; CPU only). */
static void test_wave17b_live_dylib_fixes(void)
{
    const char *dylib = getenv("NVMTL_G2_TEST_DYLIB");
    if (!dylib || !dylib[0] || access(dylib, R_OK) != 0) {
        printf("W17B_REAL_DYLIB: skipped (set NVMTL_G2_TEST_DYLIB to a Graphics ABI v2 dylib)\n");
        return;
    }
    g2_test_env e_g2, e_gfx, e_dylib, e_cache, e_fc, e_ext;
    g2_test_env_save(&e_g2, NVMTL_G2_ENV_AIR_NIR);
    g2_test_env_save(&e_gfx, "NVMTL_AIR_GRAPHICS_COMPILER");
    g2_test_env_save(&e_dylib, "NVMTL_AIR_NIR_DYLIB");
    g2_test_env_save(&e_cache, "NVMTL_AIR_NIR_CACHE");
    g2_test_env_save(&e_fc, "NVMTL_AIR_COMPILER_FC");
    g2_test_env_save(&e_ext, "NVMTL_AIR_COMPILER_GFX_TEX_EXT");
    setenv(NVMTL_G2_ENV_AIR_NIR, "1", 1);
    setenv("NVMTL_AIR_GRAPHICS_COMPILER", "nir", 1);
    setenv("NVMTL_AIR_NIR_DYLIB", dylib, 1);
    setenv("NVMTL_AIR_NIR_CACHE", "0", 1);
    unsetenv("NVMTL_AIR_COMPILER_FC");
    unsetenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT");
    nvmtl_air_nir_loader_reset();

    int hook_calls = 0;
    nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);

    /* --- Fix 2: vfmt Half3 AIR fixture compiles through the real dylib and stages converted records. --- */
    char *vs_h3 = g2_test_read_text("tests/fixtures/stage3_air/wave17b_gfx_vs_vfmt_half3.ll");
    char *ps_col = g2_test_read_text("tests/fixtures/stage3_air/gfx_ps_3d_vertex_color.ll");
    if (vs_h3 && ps_col) {
        nvmtl_g1_runtime_compiled_shader vsm;
        memset(&vsm, 0, sizeof vsm);
        const int okc = nvmtl_g2_runtime_compile_graphics_air(vs_h3, NULLARC_AIR_NIR_STAGE_VERTEX, &vsm) == 0;
        if (!okc) fprintf(stderr, "W17B live VS vfmt compile: %s\n", nvmtl_g2_runtime_last_compile_error());
        CHECK(okc && vsm.num_inputs == 2u && vsm.n_buffers == 0u && vsm.user_sgprs == 6u,
              "W17B real dylib: stage_in half4 + float4 VS compiles (2 inputs, 6 user SGPRs)");
        nvmtl_g1_runtime_compiled_shader_free(&vsm);

        /* Encode the Half3 vertex descriptor through the live dylib + conversion staging. */
        uint8_t host[128], *aux = (uint8_t *)calloc(4096u, 1u);
        if (aux) {
            memset(host, 0xEE, sizeof host);
            for (int v = 0; v < 3; v++) {
                uint8_t *rec = host + (size_t)v * 32u;
                const uint16_t hs[3] = { 0x3400u, 0x3800u, 0x3A00u };
                memcpy(rec, hs, 6u);
                const float pos[4] = { 1.0f, 2.0f, 0.0f, 1.0f };
                memcpy(rec + 16, pos, 16u);
            }
            nvmtl_g2_runtime_pipeline pd;
            memset(&pd, 0, sizeof pd);
            pd.color_attachment_count = 1u;
            pd.sample_count = 1u;
            pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
            pd.color_write_mask[0] = 0xFu;
            pd.has_vertex_descriptor = 1;
            pd.vertex_attr_count = 2u;
            pd.vertex_attrs[0] = (nvmtl_g2_runtime_vertex_attr){ .attribute_index = 0u, .buffer_index = 0u,
                                    .offset = 0u, .format = NVMTL_G2_MTL_VFMT_HALF3 };
            pd.vertex_attrs[1] = (nvmtl_g2_runtime_vertex_attr){ .attribute_index = 1u, .buffer_index = 0u,
                                    .offset = 16u, .format = NVMTL_G2_MTL_VFMT_FLOAT4 };
            pd.vertex_layout_count = 1u;
            pd.vertex_layouts[0].present = 1u;
            pd.vertex_layouts[0].stride_bytes = 32u;
            pd.vertex_layouts[0].step_function = NVMTL_G2_MTL_VSTEP_PER_VERTEX;
            pd.vertex_layouts[0].step_rate = 1u;
            scene_opts o;
            scene_opts_defaults(&o);
            o.set_pipe = 1; o.pipe = pd;
            o.with_vbo = 1; o.vbo_stride = 32u; o.vbo_size = 128ull;
            o.draw_count = 1; o.vertex_count = 3u;
            o.vs_air_text = vs_h3; o.ps_air_text = ps_col;
            test_rig r;
            rig_init(&r);
            rig_build_scene(&r, &o);
            r.m.host_vbo = host;
            r.io.aux_va = T_AUX_VA; r.io.aux_cpu_buf = aux; r.io.aux_cap = 4096u;
            hook_calls = 0;
            nvmtl_g2_runtime_set_graphics_compiler_hook(g2_test_forbidden_hook, &hook_calls);
            nvmtl_g2_runtime_stats_reset();
            const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
            if (rc != 0) fprintf(stderr, "W17B live vdesc Half3 encode: %s\n", nvmtl_g2_runtime_last_error());
            uint64_t e0va = 0ull; uint32_t e0s = 0u, e0o = 0u;
            memcpy(&e0va, aux, 8u); memcpy(&e0s, aux + 8u, 4u); memcpy(&e0o, aux + 12u, 4u);
            static const uint8_t wantrec[8] = { 0x00,0x34, 0x00,0x38, 0x00,0x3A, 0x00,0x3C };
            CHECK(rc == 0 && r.m.submit_calls == 1 && hook_calls == 0 &&
                  r.res.aux_bytes_written == NVMTL_G2_RUNTIME_VIN_TABLE_BYTES + 32u &&
                  e0va == T_AUX_VA + NVMTL_G2_RUNTIME_VIN_TABLE_BYTES && e0s == 8u && e0o == 0u &&
                  memcmp(aux + NVMTL_G2_RUNTIME_VIN_TABLE_BYTES, wantrec, 8u) == 0,
                  "W17B real dylib + Half3 stage_in: native encode stages W=1.0 record with 0 hook calls");
            nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
            rig_destroy(&r);
            free(aux);
        }
        free(vs_h3); free(ps_col);
    }

    /* --- Fix 3: point-size VS emits USE_VTX_POINT_SIZE; point_coord PS carries PT_SPRITE_TEX. --- */
    char *vs_pt = g2_test_read_text("tests/fixtures/stage3_air/wave17b_gfx_vs_point_size.ll");
    char *ps_pt = g2_test_read_text("tests/fixtures/stage3_air/phase18_gfx_ps_point_coord.ll");
    char *ps_pt_only = g2_test_read_text("tests/fixtures/stage3_air/phase18_gfx_ps_point_coord_only.ll");
    if (vs_pt && ps_pt && ps_pt_only) {
        nvmtl_g1_runtime_compiled_shader vsm, psm, pso;
        memset(&vsm, 0, sizeof vsm); memset(&psm, 0, sizeof psm); memset(&pso, 0, sizeof pso);
        const int vok = nvmtl_g2_runtime_compile_graphics_air(vs_pt, NULLARC_AIR_NIR_STAGE_VERTEX, &vsm) == 0;
        const int pok = nvmtl_g2_runtime_compile_graphics_air(ps_pt, NULLARC_AIR_NIR_STAGE_FRAGMENT, &psm) == 0;
        const int pook = nvmtl_g2_runtime_compile_graphics_air(ps_pt_only, NULLARC_AIR_NIR_STAGE_FRAGMENT, &pso) == 0;
        if (!vok) fprintf(stderr, "W17B live VS point_size: %s\n", nvmtl_g2_runtime_last_compile_error());
        if (!pok) fprintf(stderr, "W17B live PS point_coord: %s\n", nvmtl_g2_runtime_last_compile_error());
        CHECK(vok && vsm.spi_shader_pos_format == 0x44u &&
              (vsm.pa_cl_vs_out_cntl & 0x00010000u) != 0u &&
              (vsm.pa_cl_vs_out_cntl & 0x00200000u) != 0u && (vsm.pa_cl_vs_out_cntl & 0x01000000u) != 0u,
              "W17B/W18A real dylib: [[point_size]] VS sets POS0|POS1=4COMP and PA_CL_VS_OUT_CNTL USE_VTX_POINT_SIZE|MISC export bits");
        int pos0_export = 0, psize_pos1 = 0;
        if (vok && vsm.isa && vsm.isa_bytes >= 8u) {
            const uint32_t *dw = (const uint32_t *)(const void *)vsm.isa;
            const uint32_t ndw = vsm.isa_bytes / 4u;
            for (uint32_t i = 0u; i < ndw; i++) {
                const uint32_t w = dw[i];
                if ((w & 0xFC000000u) != 0xF8000000u) continue; /* GFX11 EXP (aco_assembler.cpp) */
                const uint32_t dest = (w >> 4) & 0x3Fu;
                const uint32_t mask = w & 0xFu;
                if (dest == 12u) pos0_export = 1;               /* V_008DFC_SQ_EXP_POS */
                if (dest == 13u && mask == 0x1u) psize_pos1 = 1; /* POS1, PSIZE lane only */
            }
        }
        CHECK(vok && pos0_export && psize_pos1,
              "W18A real dylib: ac_nir_lower_ngg_nogs exports POS0 and PSIZE to POS1 (EXP dest=13 mask=0x1)");
        CHECK(pok && pook && pso.spi_ps_input_cntl_count == 1u && pso.spi_ps_input_cntl[0] == 0x00020020u &&
              psm.spi_ps_input_cntl_count == 2u && psm.spi_ps_input_cntl[1] == 0x00020020u,
              "W17B real dylib: [[point_coord]] allocates PT_SPRITE_TEX(1)|OFFSET(0x20) PS input slot");
        nvmtl_g1_runtime_compiled_shader_free(&vsm);
        nvmtl_g1_runtime_compiled_shader_free(&psm);
        nvmtl_g1_runtime_compiled_shader_free(&pso);
        free(vs_pt); free(ps_pt); free(ps_pt_only);
    }

    /* --- Fix 4: GFX_TEX_EXT opt-in admits 2D-array/depth2d PS; default-off fails closed in the loader. --- */
    char *ps_arr = g2_test_read_text("tests/fixtures/stage3_air/phase18_gfx_ps_tex2d_array.ll");
    char *ps_dep = g2_test_read_text("tests/fixtures/stage3_air/phase18_gfx_ps_depth2d_compare.ll");
    if (ps_arr && ps_dep) {
        nvmtl_air_nir_loader_reset();
        nvmtl_g1_runtime_compiled_shader s;
        memset(&s, 0, sizeof s);
        CHECK(nvmtl_g2_runtime_compile_graphics_air(ps_arr, NULLARC_AIR_NIR_STAGE_FRAGMENT, &s) == -1,
              "W17B real dylib: texture2d_array PS fails closed with GFX_TEX_EXT off");
        nvmtl_g1_runtime_compiled_shader_free(&s);
        memset(&s, 0, sizeof s);
        CHECK(nvmtl_g2_runtime_compile_graphics_air(ps_dep, NULLARC_AIR_NIR_STAGE_FRAGMENT, &s) == -1,
              "W17B real dylib: depth2d PS fails closed with GFX_TEX_EXT off");
        nvmtl_g1_runtime_compiled_shader_free(&s);
        setenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT", "1", 1);
        nvmtl_air_nir_loader_reset();
        memset(&s, 0, sizeof s);
        const int ok_arr = nvmtl_g2_runtime_compile_graphics_air(ps_arr, NULLARC_AIR_NIR_STAGE_FRAGMENT, &s) == 0;
        if (!ok_arr) fprintf(stderr, "W17B live array PS: %s\n", nvmtl_g2_runtime_last_compile_error());
        CHECK(ok_arr && s.has_textures && s.n_textures == 1u && s.n_samplers == 1u &&
              s.tex_slot_count == 2u && s.tex_slots[0].kind == NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D_ARRAY &&
              s.tex_slots[0].metal_index == 0u && s.tex_slots[1].kind == NVMTL_G1_TEX_SLOT_KIND_SAMPLER,
              "W17B real dylib: GFX_TEX_EXT=1 admits texture2d_array PS (kind 2 slot 0 + sampler slot 1)");
        nvmtl_g1_runtime_compiled_shader_free(&s);
        memset(&s, 0, sizeof s);
        const int ok_dep = nvmtl_g2_runtime_compile_graphics_air(ps_dep, NULLARC_AIR_NIR_STAGE_FRAGMENT, &s) == 0;
        if (!ok_dep) fprintf(stderr, "W17B live depth PS: %s\n", nvmtl_g2_runtime_last_compile_error());
        CHECK(ok_dep && s.has_textures && s.tex_slot_count == 2u &&
              s.tex_slots[0].kind == NVMTL_G1_TEX_SLOT_KIND_DEPTH_2D && s.tex_slots[0].metal_index == 0u,
              "W17B real dylib: GFX_TEX_EXT=1 admits depth2d PS (kind 5 slot 0 + sampler slot 1)");
        nvmtl_g1_runtime_compiled_shader_free(&s);
        unsetenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT");
        nvmtl_air_nir_loader_reset();
        free(ps_arr); free(ps_dep);
    }

    /* --- Fix 4 / Fix 5: FC-specialized PS compiles and binds through the capture FC table (fc_shader). --- */
    char *ps_fc = g2_test_read_text("tests/fixtures/stage3_air/phase18_gfx_ps_fc.ll");
    char *vs_fc = g2_test_read_text("tests/fixtures/stage3_air/phase18_gfx_vs_fc.ll");
    if (ps_fc && vs_fc) {
        setenv("NVMTL_AIR_COMPILER_FC", "1", 1);
        nvmtl_air_nir_loader_reset();
        union { uint32_t u; float f; } fv;
        fv.f = 2.0f;
        nullarc_air_nir_fc_spec_t spec;
        memset(&spec, 0, sizeof spec);
        spec.index = 0u;
        spec.data_type = NULLARC_AIR_NIR_FC_TYPE_FLOAT;
        spec.byte_size = 4u;
        spec.value[0] = fv.u;
        nvmtl_g1_runtime_compiled_shader a, b;
        memset(&a, 0, sizeof a); memset(&b, 0, sizeof b);
        const int oka = nvmtl_g2_runtime_compile_graphics_air_fc(ps_fc, NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                                                 &spec, 1u, &a) == 0;
        if (!oka) fprintf(stderr, "W17B live FC PS: %s\n", nvmtl_g2_runtime_last_compile_error());
        CHECK(oka && a.has_textures == 0u && a.n_buffers == 0u && a.spi_ps_input_cntl_count == 1u,
              "W17B real dylib: FC-specialized fc_shader PS compiles with the FC spec list");
        /* Capture FC table binding: set_pipeline_fc + encode with the mock VS and real FC-failing PS? Use
         * the capture-level binding contract: fc specs attached to the pipeline are copied/forwarded. */
        nvmtl_g2_runtime_capture *cap = nvmtl_g2_runtime_capture_create();
        if (cap) {
            nvmtl_g2_runtime_pipeline pd;
            memset(&pd, 0, sizeof pd);
            pd.color_attachment_count = 1u;
            pd.sample_count = 1u;
            pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
            pd.color_write_mask[0] = 0xFu;
            pd.fc_specs_ps = &spec;
            pd.fc_specs_ps_len = 1u;
            nvmtl_g2_runtime_capture_set_pipeline(cap, &pd, vs_fc, ps_fc);
            CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_NONE,
                  "W17B fc_shader capture binds the per-stage FC spec table cleanly");
            nvmtl_g2_runtime_capture_destroy(cap);
        }
        nvmtl_g1_runtime_compiled_shader_free(&a);
        nvmtl_g1_runtime_compiled_shader_free(&b);
        unsetenv("NVMTL_AIR_COMPILER_FC");
        nvmtl_air_nir_loader_reset();
        free(ps_fc); free(vs_fc);
    }

    /* --- Fix 4: base_instance VS (instanced_base_instance) passes G2 validation. --- */
    char *vs_bi = g2_test_read_text("tests/fixtures/stage3_air/phase18_gfx_vs_base_instance.ll");
    if (vs_bi) {
        nvmtl_g1_runtime_compiled_shader s;
        memset(&s, 0, sizeof s);
        const int okbi = nvmtl_g2_runtime_compile_graphics_air(vs_bi, NULLARC_AIR_NIR_STAGE_VERTEX, &s) == 0;
        if (!okbi) fprintf(stderr, "W17B live base_instance VS: %s\n", nvmtl_g2_runtime_last_compile_error());
        CHECK(okbi && s.user_sgprs == 8u && s.has_base_instance_slot == 1u,
              "W17B real dylib: base_instance VS compiles with 8 user SGPRs and skips the classic NGG prefix rule");
        nvmtl_g1_runtime_compiled_shader_free(&s);
        free(vs_bi);
    }

    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    nvmtl_air_nir_loader_reset();
    g2_test_env_restore(&e_ext);
    g2_test_env_restore(&e_fc);
    g2_test_env_restore(&e_cache);
    g2_test_env_restore(&e_dylib);
    g2_test_env_restore(&e_gfx);
    g2_test_env_restore(&e_g2);
}

/* ---- Wave 18B (Item 272): SceneKit 1x capture/remap breadth, per-draw Set-0 tables & diagnostics --------------- */

typedef struct {
    int count;
    char buf[4096];
    char last[512];
} w18b_log_capture;

static void w18b_log_cb(const char *msg, void *ctx)
{
    w18b_log_capture *lc = (w18b_log_capture *)ctx;
    if (!lc || !msg) return;
    lc->count++;
    snprintf(lc->last, sizeof lc->last, "%s", msg);
    const size_t used = strlen(lc->buf);
    const size_t room = sizeof lc->buf - used - 1u;
    if (room > 0u) snprintf(lc->buf + used, room + 1u, "%s\n", msg);
}

static void w18b_fill_tex(nvmtl_g1_surface_desc *t, uint32_t sid, uint64_t va_b, uint64_t va_a)
{
    memset(t, 0, sizeof *t);
    t->surface_id = sid;
    t->plane = 0u;
    t->vmid_b_va = va_b;
    t->vmid_a_va = va_a;
    t->width = 16u;
    t->height = 16u;
    t->row_pitch_bytes = 256u;
    t->alloc_bytes = 4096ull;
    t->mip_count = 1u;
    t->mip_level = 0u;
    t->slice = 0u;
    t->array_length = 1u;
    t->sample_count = 1u;
    t->format = NVMTL_G1_FMT_BGRA8_UNORM;
    t->tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
    t->tex_type = NVMTL_G1_TEX_2D;
    t->last_owner = NVMTL_G1_OWNER_NATIVE;
}

static void test_wave18b_sparse_buffers_and_prune(void)
{
    test_rig r;
    scene_opts o;
    uint32_t v = 0u;

    /* 1. Sparse Metal VS buffer slots (0, 12, 24, 30) -> compact G2 BDA slots 0..3; PS slot 20 -> slot 0.
     *    Bound-but-undeclared slots 15 are pruned (ignored), matching Metal semantics. */
    rig_init(&r);
    scene_opts_defaults(&o);
    rig_begin(&r, &o);
    r.mc.force_vs_nbuffers = 4;
    r.mc.force_vs_binding_map = 1;
    r.mc.force_vs_bindings[0] = 0u;
    r.mc.force_vs_bindings[1] = 12u;
    r.mc.force_vs_bindings[2] = 24u;
    r.mc.force_vs_bindings[3] = 30u;
    r.mc.force_ps_nbuffers = 1;
    r.mc.force_ps_binding_map = 1;
    r.mc.force_ps_bindings[0] = 20u;
    const uint64_t vas[4] = { T_VBO_VA, T_VBO_VA + 0x1000ull, T_VBO_VA + 0x2000ull, T_VBO_VA + 0x3000ull };
    for (uint32_t b = 0u; b < 4u; b++)
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, r.mc.force_vs_bindings[b], vas[b],
                                                   T_VBO_VA_A + (uint64_t)b * 0x1000ull,
                                                   T_NATIVE_VB, 4096ull, 0ull, 16u);
    nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, 20u, T_FBO_VA + 0x2000ull,
                                                 T_FBO_VA_A + 0x2000ull, T_NATIVE_FB, 256ull, 0ull);
    nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 15u, T_VBO_VA + 0x8000ull, T_VBO_VA_A + 0x8000ull,
                                               T_NATIVE_VB, 256ull, 0ull, 16u);
    nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, 15u, T_FBO_VA + 0x8000ull, T_FBO_VA_A + 0x8000ull,
                                                 T_NATIVE_FB, 256ull, 0ull);
    rig_add_draws(&r, &o);
    rig_end(&r);
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "W18B sparse buffers failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc == 0 && r.m.submit_calls == 1 && r.res.draws_emitted == 1u,
          "W18B sparse VS slots 0/12/24/30 + PS slot 20 encode with undeclared slot 15 pruned");
    for (uint32_t b = 0u; b < 4u; b++) {
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                               NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + b * 8u, &v) == 0 &&
              v == (uint32_t)(vas[b] & 0xFFFFFFFFull),
              "W18B compact VS BDA slot carries the sparse Metal buffer VA lo");
    }
    CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                           NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 0u, &v) == 0 &&
          v == (uint32_t)((T_FBO_VA + 0x2000ull) & 0xFFFFFFFFull),
          "W18B PS sparse buffer(20) maps to compact USER_DATA_PS[0]");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* 2. > 8 declared buffers fails closed at compile with an explicit compact-slot diagnostic. */
    {
        mock_compile_ctx mc;
        mock_compile_reset(&mc);
        mc.force_vs_nbuffers = 9;
        mc.force_vs_exports = 0;
        mc.force_user_sgprs = 16; /* keep the G1 invariant gate green so G2's compact-slot check fires */
        mc.force_vs_binding_map = 1;
        for (uint32_t b = 0u; b < 9u; b++) mc.force_vs_bindings[b] = b;
        nvmtl_g2_runtime_set_graphics_compiler_hook(mock_compile_graphics, &mc);
        nvmtl_g1_runtime_compiled_shader out;
        memset(&out, 0, sizeof out);
        const int rc9 = nvmtl_g2_runtime_compile_graphics_air("vs", NULLARC_AIR_NIR_STAGE_VERTEX, &out);
        if (rc9 != -1 || strstr(nvmtl_g2_runtime_last_compile_error(), "compact G2 BDA slot limit") == NULL)
            fprintf(stderr, "W18B >8 compile rc=%d err='%s'\n", rc9, nvmtl_g2_runtime_last_compile_error());
        CHECK(rc9 == -1 &&
              strstr(nvmtl_g2_runtime_last_compile_error(), "compact G2 BDA slot limit") != NULL,
              "W18B >8 declared buffers fails closed with explicit compact slot diagnostic");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    }

    /* 3. slot >= 32 latches vbuf_slot_oob with the exact offending slot in diagnostics/log. */
    {
        g2_test_env env_log;
        g2_test_env_save(&env_log, NVMTL_G2_ENV_LOG);
        setenv(NVMTL_G2_ENV_LOG, "1", 1);
        w18b_log_capture lc;
        memset(&lc, 0, sizeof lc);
        nvmtl_g2_runtime_set_log_hook(w18b_log_cb, &lc);
        nvmtl_g2_runtime_capture *cap = nvmtl_g2_runtime_capture_create();
        nvmtl_g2_runtime_capture_set_vertex_buffer(cap, 32u, T_VBO_VA, T_VBO_VA_A, T_NATIVE_VB, 64ull, 0ull, 16u);
        CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_UNSUPPORTED_STATE &&
              (nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_VBUF_SLOT_OOB) != 0ull,
              "W18B slot 32 latches vbuf_slot_oob");
        char dbuf[384];
        nvmtl_g2_runtime_capture_format_diag(cap, dbuf, sizeof dbuf);
        CHECK(strstr(dbuf, "buf_oob={stage=vertex slot=32}") != NULL,
              "W18B buffer OOB diagnostic records the exact offending slot index");
        CHECK(lc.count >= 1 && strstr(lc.last, "buf_oob={stage=vertex slot=32}") != NULL,
              "W18B NVMTL_RENDER_G2_LOG=1 logs the offending buffer slot index");
        nvmtl_g2_runtime_capture_destroy(cap);
        nvmtl_g2_runtime_set_log_hook(NULL, NULL);
        g2_test_env_restore(&env_log);
    }

    /* 4. MTLVertexDescriptor at sparse bufferIndex 16/24 remaps to compact G2 slots 0..1. */
    {
        nvmtl_g2_runtime_pipeline pd;
        memset(&pd, 0, sizeof pd);
        pd.color_attachment_count = 1u;
        pd.sample_count = 1u;
        pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
        pd.color_write_mask[0] = 0xFu;
        pd.has_vertex_descriptor = 1;
        pd.vertex_attr_count = 2u;
        pd.vertex_attrs[0].attribute_index = 0u; pd.vertex_attrs[0].buffer_index = 16u;
        pd.vertex_attrs[0].format = NVMTL_G2_MTL_VFMT_FLOAT3; pd.vertex_attrs[0].offset = 0u;
        pd.vertex_attrs[1].attribute_index = 1u; pd.vertex_attrs[1].buffer_index = 24u;
        pd.vertex_attrs[1].format = NVMTL_G2_MTL_VFMT_UCHAR4_NORMALIZED; pd.vertex_attrs[1].offset = 12u;
        pd.vertex_layout_count = 2u;
        pd.vertex_layouts[16].present = 1u;
        pd.vertex_layouts[16].stride_bytes = 16u;
        pd.vertex_layouts[16].step_function = NVMTL_G2_MTL_VSTEP_PER_VERTEX;
        pd.vertex_layouts[16].step_rate = 1u;
        pd.vertex_layouts[24].present = 1u;
        pd.vertex_layouts[24].stride_bytes = 16u;
        pd.vertex_layouts[24].step_function = NVMTL_G2_MTL_VSTEP_PER_VERTEX;
        pd.vertex_layouts[24].step_rate = 1u;
        uint8_t *aux = (uint8_t *)calloc(4096u, 1u);
        if (aux) {
            rig_init(&r);
            scene_opts_vdesc(&o, &pd);
            rig_begin(&r, &o);
            r.mc.force_vs_nbuffers = 2;
            r.mc.force_vs_binding_map = 1;
            r.mc.force_vs_bindings[0] = 16u;
            r.mc.force_vs_bindings[1] = 24u;
            r.mc.force_vs_inputs = 2;
            r.mc.force_vs_exports = 1;
            r.mc.force_ps_nbuffers = 0;
            nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 16u, T_VBO_VA + 0x1000ull, T_VBO_VA_A + 0x1000ull,
                                                       T_NATIVE_VB, 4096ull, 0ull, 16u);
            nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 24u, T_VBO_VA + 0x2000ull, T_VBO_VA_A + 0x2000ull,
                                                       T_NATIVE_VB, 4096ull, 0ull, 16u);
            nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 3u, T_VBO_VA + 0x3000ull, T_VBO_VA_A + 0x3000ull,
                                                       T_NATIVE_VB, 256ull, 0ull, 16u); /* undeclared -> pruned */
            rig_add_draws(&r, &o);
            rig_end(&r);
            r.io.aux_va = T_AUX_VA; r.io.aux_cpu_buf = aux; r.io.aux_cap = 4096u;
            rig_install_hook(&r);
            nvmtl_g2_runtime_stats_reset();
            const int vrc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
            if (vrc != 0) fprintf(stderr, "W18B vdesc sparse failed: %s\n", nvmtl_g2_runtime_last_error());
            CHECK(vrc == 0 && r.res.draws_emitted == 1u &&
                  r.res.aux_bytes_written >= NVMTL_G2_RUNTIME_VIN_TABLE_BYTES,
                  "W18B vertex descriptor at sparse bufferIndex 16/24 remaps to compact G2 slots");
            nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
            rig_destroy(&r);
            free(aux);
        } else {
            CHECK(0, "W18B vdesc aux alloc");
        }
    }
}

static void test_wave18b_per_draw_texture_tables(void)
{
    test_rig r;
    scene_opts o;
    uint8_t set0[1024];
    memset(set0, 0, sizeof set0);

    /* 7 draws binding 7 distinct textures to slot 0 in one encoder -> 7 distinct 64B-aligned Set-0 tables. */
    rig_init(&r);
    scene_opts_defaults(&o);
    rig_begin(&r, &o);
    r.mc.force_ps_textures = 1;
    nvmtl_g2_runtime_pipeline pd;
    memset(&pd, 0, sizeof pd);
    pd.color_attachment_count = 1u;
    pd.sample_count = 1u;
    pd.color_pixel_format[0] = o.color_fmt0;
    pd.color_write_mask[0] = 0xFu;
    nvmtl_g2_runtime_capture_set_pipeline(r.cap, &pd, "vs_air", "ps_air_tex");
    nvmtl_g1_sampler_desc samp;
    memset(&samp, 0, sizeof samp);
    samp.min_filter = NVMTL_G1_FILTER_LINEAR; samp.mag_filter = NVMTL_G1_FILTER_LINEAR;
    samp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE; samp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    samp.max_anisotropy = 1u;
    nvmtl_g2_runtime_capture_set_frag_sampler(r.cap, 0u, &samp);
    for (uint32_t d = 0u; d < 7u; d++) {
        nvmtl_g1_surface_desc t;
        w18b_fill_tex(&t, 100u + d, 0xFFFF800000400000ull + (uint64_t)d * 0x10000ull,
                      0x000100400000ull + (uint64_t)d * 0x10000ull);
        nvmtl_g2_runtime_capture_set_frag_texture(r.cap, 0u, &t);
        nvmtl_g2_runtime_draw_desc dd;
        memset(&dd, 0, sizeof dd);
        dd.mtl_prim_type = NVMTL_G2_MTL_PRIM_TRIANGLE;
        dd.instance_count = 1u;
        dd.vertex_count = 3u;
        nvmtl_g2_runtime_capture_record_draw(r.cap, &dd);
    }
    rig_end(&r);
    r.io.set0_va = T_SET0_VA;
    r.io.set0_cpu_buf = set0;
    r.io.set0_cap = sizeof set0;
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "W18B 7-draw textures failed: %s\n", nvmtl_g2_runtime_last_error());
    CHECK(rc == 0 && r.m.submit_calls == 1 && r.res.draws_emitted == 7u && r.res.textured == 7u,
          "W18B 7 draws binding 7 distinct textures encode");
    CHECK(r.res.draw_ps_desc_table_count == 7u && r.res.set0_bytes_written == 448u,
          "W18B 7 distinct per-draw Set-0 tables (448B) planned");
    int distinct = 1, aligned = 1, tds_ok = 1;
    for (uint32_t d = 0u; d < 7u; d++) {
        const uint64_t va = r.res.draw_ps_desc_table_va[d];
        if (va == 0ull || (va & 63ull) != 0ull) aligned = 0;
        if (d > 0u && va != r.res.draw_ps_desc_table_va[0] + (uint64_t)d * 64ull) aligned = 0;
        if (d > 0u && va == r.res.draw_ps_desc_table_va[d - 1u]) distinct = 0;
        uint32_t tw = 0u;
        memcpy(&tw, set0 + (size_t)d * 64u, 4u);
        const uint64_t tex_va = 0xFFFF800000400000ull + (uint64_t)d * 0x10000ull;
        if (tw != (uint32_t)((tex_va >> 8) & 0xFFFFFFFFull)) tds_ok = 0;
    }
    CHECK(distinct == 1 && aligned == 1 && tds_ok == 1,
          "W18B 7 per-draw Set-0 table VAs are distinct, 64B-aligned, each holding its draw's T#");
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    rig_destroy(&r);

    /* Same texture, alternating sampler state -> 2 distinct per-draw tables (sampler snapshot per draw). */
    {
        uint8_t set0b[256];
        memset(set0b, 0, sizeof set0b);
        rig_init(&r);
        scene_opts_defaults(&o);
        rig_begin(&r, &o);
        r.mc.force_ps_textures = 1;
        nvmtl_g2_runtime_capture_set_pipeline(r.cap, &pd, "vs_air", "ps_air_tex");
        nvmtl_g1_surface_desc t;
        w18b_fill_tex(&t, 200u, 0xFFFF800000400000ull, 0x000100400000ull);
        nvmtl_g2_runtime_capture_set_frag_texture(r.cap, 0u, &t);
        nvmtl_g1_sampler_desc s0, s1;
        memset(&s0, 0, sizeof s0);
        s0.min_filter = NVMTL_G1_FILTER_NEAREST; s0.mag_filter = NVMTL_G1_FILTER_NEAREST;
        s0.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE; s0.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
        s0.max_anisotropy = 1u;
        memset(&s1, 0, sizeof s1);
        s1.min_filter = NVMTL_G1_FILTER_LINEAR; s1.mag_filter = NVMTL_G1_FILTER_LINEAR;
        s1.address_u = NVMTL_G1_WRAP_REPEAT; s1.address_v = NVMTL_G1_WRAP_REPEAT;
        s1.max_anisotropy = 1u;
        for (uint32_t d = 0u; d < 2u; d++) {
            nvmtl_g2_runtime_capture_set_frag_sampler(r.cap, 0u, d == 0u ? &s0 : &s1);
            nvmtl_g2_runtime_draw_desc dd;
            memset(&dd, 0, sizeof dd);
            dd.mtl_prim_type = NVMTL_G2_MTL_PRIM_TRIANGLE;
            dd.instance_count = 1u;
            dd.vertex_count = 3u;
            nvmtl_g2_runtime_capture_record_draw(r.cap, &dd);
        }
        rig_end(&r);
        r.io.set0_va = T_SET0_VA;
        r.io.set0_cpu_buf = set0b;
        r.io.set0_cap = sizeof set0b;
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int rc2 = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (rc2 != 0) fprintf(stderr, "W18B 2-sampler textures failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(rc2 == 0 && r.res.draw_ps_desc_table_count == 2u && r.res.set0_bytes_written == 128u &&
              r.res.draw_ps_desc_table_va[1] == r.res.draw_ps_desc_table_va[0] + 64ull,
              "W18B per-draw sampler snapshot allocates 2 distinct Set-0 tables");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
}

static void test_wave18b_texture_shape_and_shadow_diag(void)
{
    g2_test_env env_log;
    g2_test_env_save(&env_log, NVMTL_G2_ENV_LOG);
    setenv(NVMTL_G2_ENV_LOG, "1", 1);
    w18b_log_capture lc;
    memset(&lc, 0, sizeof lc);
    nvmtl_g2_runtime_set_log_hook(w18b_log_cb, &lc);

    /* Exact rejected texture shape is recorded and printed on NVMTL_RENDER_G2_LOG=1. */
    nvmtl_g2_runtime_capture *cap = nvmtl_g2_runtime_capture_create();
    nvmtl_g2_runtime_capture_note_texture_shape(cap, 0u, 2u /* 2D */, 9u, 1u, 1u, 70u /* RGBA8Unorm */);
    nvmtl_g2_runtime_capture_note_ineligible(cap, NVMTL_G2_FB_UNSUPPORTED_TEXTURE);
    CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_NON2D_OR_MIP_TEX) != 0ull,
          "W18B texture shape guard keeps the frozen non2d_or_mip_tex diag bit");
    char dbuf[384];
    nvmtl_g2_runtime_capture_format_diag(cap, dbuf, sizeof dbuf);
    CHECK(strstr(dbuf, "tex={slot=0 type=2 mips=9 array=1 samples=1 format=70}") != NULL,
          "W18B texture shape diagnostic records exact type/mips/array/samples/format/slot");
    CHECK(lc.count >= 1 && strstr(lc.last, "tex={slot=0 type=2 mips=9 array=1 samples=1 format=70}") != NULL,
          "W18B NVMTL_RENDER_G2_LOG=1 prints the exact rejected texture shape");
    nvmtl_g2_runtime_capture_note_texture_shape(cap, 1u, 5u, 1u, 6u, 1u, 80u);
    nvmtl_g2_runtime_capture_format_diag(cap, dbuf, sizeof dbuf);
    CHECK(strstr(dbuf, "tex={slot=0 type=2 mips=9 array=1 samples=1 format=70}") != NULL,
          "W18B first rejected texture shape is retained (bounded detail)");
    nvmtl_g2_runtime_capture_destroy(cap);

    /* Shadow compile diagnostic: capture ineligible + log=1 compiles pipelines read-only, never submits. */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        rig_begin(&r, &o);
        nvmtl_g2_runtime_capture_set_depth_bias(r.cap, 1);
        rig_add_draws(&r, &o);
        rig_end(&r);
        rig_install_hook(&r);
        memset(&lc, 0, sizeof lc);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        CHECK(rc == -1 && r.m.submit_calls == 0 && r.m.register_calls == 0,
              "W18B capture-ineligible shadow compile never submits or registers ISA");
        CHECK(r.mc.calls >= 2, "W18B NVMTL_RENDER_G2_LOG=1 runs a bounded shadow compile of captured pipelines");
        CHECK(strstr(lc.buf, "nvmtl-g2: shadow-compile") != NULL &&
              strstr(lc.buf, "vs=ok") != NULL && strstr(lc.buf, "ps=ok") != NULL,
              "W18B shadow compile logs VS/PS eligibility behind capture rejection");
        CHECK(strstr(lc.buf, "nvmtl-g2: refuse mask=0x10") != NULL,
              "W18B capture-ineligible refusal is logged");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* With the log unset, no shadow compile runs (zero extra compile overhead). */
    {
        unsetenv(NVMTL_G2_ENV_LOG);
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        rig_begin(&r, &o);
        nvmtl_g2_runtime_capture_set_depth_bias(r.cap, 1);
        rig_add_draws(&r, &o);
        rig_end(&r);
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        CHECK(rc == -1 && r.mc.calls == 0 && r.m.submit_calls == 0,
              "W18B NVMTL_RENDER_G2_LOG unset skips shadow compile (zero overhead)");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    nvmtl_g2_runtime_set_log_hook(NULL, NULL);
    g2_test_env_restore(&env_log);
}

static void test_wave18b_suppressed_refusal_log(void)
{
    g2_test_env env_log;
    g2_test_env_save(&env_log, NVMTL_G2_ENV_LOG);
    setenv(NVMTL_G2_ENV_LOG, "1", 1);
    w18b_log_capture lc;
    memset(&lc, 0, sizeof lc);
    nvmtl_g2_runtime_set_log_hook(w18b_log_cb, &lc);

    /* encode_pass_ib runs under g2_rt_suppress_telemetry=1 (multipass sub-encode). A pass-level refusal
     * must still emit nvmtl-g2: refuse, without incrementing fallback telemetry. */
    test_rig r;
    scene_opts o;
    rig_init(&r);
    scene_opts_defaults(&o);
    rig_begin(&r, &o);
    nvmtl_g2_runtime_capture_set_depth_bias(r.cap, 1); /* latches ineligible UNSUPPORTED_STATE */
    rig_add_draws(&r, &o);
    rig_end(&r);
    rig_install_hook(&r);
    nvmtl_g2_runtime_stats_reset();
    uint32_t *ib = (uint32_t *)calloc(1024u, sizeof(uint32_t));
    size_t ndw = 0u;
    nvmtl_g2_runtime_submit_result sr;
    uint64_t fm = 0ull;
    const int rc = nvmtl_g2_runtime_encode_pass_ib(r.cap, &r.io, ib, 1024u, &ndw, &sr, &fm);
    CHECK(rc == -1 && ndw == 0u && fm == NVMTL_G2_FB_UNSUPPORTED_STATE,
          "W18B suppressed encode_pass_ib refuses ineligible capture");
    nvmtl_g2_runtime_stats st;
    nvmtl_g2_runtime_stats_get(&st);
    CHECK(st.g2_fallbacks == 0ull, "W18B suppressed encode_pass_ib does not double-count fallback telemetry");
    CHECK(lc.count >= 1 && strstr(lc.buf, "nvmtl-g2: refuse mask=0x10") != NULL &&
          strstr(lc.buf, "depth_bias") != NULL,
          "W18B pass-level nvmtl-g2: refuse is emitted even under g2_rt_suppress_telemetry=1");
    free(ib);
    nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
    nvmtl_g2_runtime_set_log_hook(NULL, NULL);
    rig_destroy(&r);
    g2_test_env_restore(&env_log);
}

static void w18b_init_ps_result(nullarc_air_nir_graphics_result_t *r)
{
    static uint32_t isa[2] = { 0xD3D10000u, NVMTL_AIR_NIR_GFX_S_ENDPGM };
    memset(r, 0, sizeof *r);
    r->stage = NULLARC_AIR_NIR_STAGE_FRAGMENT;
    r->isa = (uint8_t *)(void *)isa;
    r->isa_bytes = sizeof isa;
    r->wave_size = 32u;
    r->user_sgprs = 4u;
    r->spi_ps_input_ena = 0x00000002u;
    r->spi_ps_input_addr = 0x00000002u;
    r->spi_ps_in_control = 0x00008000u;
    r->spi_shader_col_format = 4u;
    r->cb_shader_mask = 0xFu;
    r->spi_baryc_cntl = 0u;
    r->db_shader_control = 0x00000010u;
    r->attr_ring_sgpr_offset = NVMTL_AIR_NIR_GFX_SGPR_NONE;
    r->desc_table_sgpr_offset = NVMTL_AIR_NIR_GFX_SGPR_NONE;
    r->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
}

static void test_wave18b_layout_sparse_buffers(void)
{
    uint32_t compact[8];
    char err[160];

    const uint32_t good[4] = { 0u, 12u, 24u, 30u };
    err[0] = 0;
    CHECK(nvmtl_air_nir_gfx_layout_validate_sparse_buffers(good, 4u, compact, err, sizeof err) == 0 &&
          compact[0] == 0u && compact[1] == 1u && compact[2] == 2u && compact[3] == 3u,
          "W18B layout sparse buffers: 0/12/24/30 with n_buffers=4 maps to compact 0..3");
    const uint32_t eight[8] = { 0u, 3u, 5u, 7u, 11u, 16u, 24u, 30u };
    CHECK(nvmtl_air_nir_gfx_layout_validate_sparse_buffers(eight, 8u, compact, err, sizeof err) == 0 &&
          compact[7] == 7u, "W18B layout sparse buffers: 8 declared sparse buffers PASS");
    const uint32_t nine[9] = { 0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u };
    err[0] = 0;
    CHECK(nvmtl_air_nir_gfx_layout_validate_sparse_buffers(nine, 9u, compact, err, sizeof err) == -1 &&
          err[0] != '\0', "W18B layout sparse buffers: n_buffers=9 FAILS closed");
    const uint32_t bad31[1] = { 31u };
    err[0] = 0;
    CHECK(nvmtl_air_nir_gfx_layout_validate_sparse_buffers(bad31, 1u, compact, err, sizeof err) == -1 &&
          err[0] != '\0', "W18B layout sparse buffers: binding 31 FAILS closed");
    const uint32_t dup[2] = { 5u, 5u };
    err[0] = 0;
    CHECK(nvmtl_air_nir_gfx_layout_validate_sparse_buffers(dup, 2u, compact, err, sizeof err) == -1,
          "W18B layout sparse buffers: duplicate binding FAILS closed");

    /* Direct layout validator accepts sparse arg_slots indices 0..30 (n_buffers <= 8) and fails closed on > 8. */
    nullarc_air_nir_graphics_result_t r;
    nvmtl_air_nir_gfx_layout_info info;
    w18b_init_ps_result(&r);
    r.n_buffers = 2u;
    r.n_arg_slots = 2u;
    r.arg_slots[0].kind = NULLARC_AIR_NIR_SLOT_BUFFER; r.arg_slots[0].index = 12u;
    r.arg_slots[0].offset = 0u; r.arg_slots[0].size = 2u;
    r.arg_slots[1].kind = NULLARC_AIR_NIR_SLOT_BUFFER; r.arg_slots[1].index = 24u;
    r.arg_slots[1].offset = 2u; r.arg_slots[1].size = 2u;
    err[0] = 0;
    CHECK(nvmtl_air_nir_gfx_layout_validate(&r, NULL, &info, err, sizeof err) == 0 &&
          info.n_buffer_slots == 2u && info.buffer_sgpr_offset[0] == 0u &&
          info.buffer_sgpr_offset[1] == 2u,
          "W18B layout validate: sparse arg_slots 12/24 PASS and map to compact SGPR offsets 0/2");

    w18b_init_ps_result(&r);
    r.n_buffers = 9u;
    r.n_arg_slots = 9u;
    for (uint32_t i = 0u; i < 9u; i++) {
        r.arg_slots[i].kind = NULLARC_AIR_NIR_SLOT_BUFFER;
        r.arg_slots[i].index = i * 3u;
        r.arg_slots[i].offset = i * 2u;
        r.arg_slots[i].size = 2u;
    }
    r.user_sgprs = 18u;
    err[0] = 0;
    CHECK(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err) == -1,
          "W18B layout validate: n_buffers=9 FAILS closed (max 8)");

    w18b_init_ps_result(&r);
    r.n_buffers = 1u;
    r.n_arg_slots = 1u;
    r.arg_slots[0].kind = NULLARC_AIR_NIR_SLOT_BUFFER;
    r.arg_slots[0].index = 31u;
    r.arg_slots[0].offset = 0u;
    r.arg_slots[0].size = 2u;
    err[0] = 0;
    CHECK(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err) == -1,
          "W18B layout validate: sparse arg_slot index 31 FAILS closed");
}

/* Wave 18C W18C-NM2 (Item 273): bounded per-slot rejected texture shape logging under NVMTL_RENDER_G2_LOG=1. */
static void test_wave18c_rejected_texture_log(void)
{
    g2_test_env env_log;
    g2_test_env_save(&env_log, NVMTL_G2_ENV_LOG);
    setenv(NVMTL_G2_ENV_LOG, "1", 1);
    w18b_log_capture lc;
    memset(&lc, 0, sizeof lc);
    nvmtl_g2_runtime_set_log_hook(w18b_log_cb, &lc);

    nvmtl_g2_runtime_capture *cap = nvmtl_g2_runtime_capture_create();
    for (uint32_t i = 0u; i < 12u; i++)
        nvmtl_g2_runtime_capture_note_texture_shape(cap, i, 3u, 1u, 3u, 1u, 125u);
    CHECK(lc.count == 8,
          "W18C rejected texture shape log is bounded to 8 lines per capture");
    CHECK(strstr(lc.buf, "nvmtl-g2: rejected texture slot=0 type=3 mips=1 array=3 samples=1 format=125") != NULL &&
          strstr(lc.buf, "nvmtl-g2: rejected texture slot=7 type=3 mips=1 array=3 samples=1 format=125") != NULL &&
          strstr(lc.buf, "rejected texture slot=8") == NULL,
          "W18C per-slot rejected texture log covers slots 0..7 and stays bounded");
    char dbuf[384];
    nvmtl_g2_runtime_capture_format_diag(cap, dbuf, sizeof dbuf);
    CHECK(strstr(dbuf, "tex={slot=0 type=3 mips=1 array=3 samples=1 format=125}") != NULL,
          "W18C first-shape structured latch remains intact alongside per-slot logging");

    unsetenv(NVMTL_G2_ENV_LOG);
    memset(&lc, 0, sizeof lc);
    nvmtl_g2_runtime_capture_note_texture_shape(cap, 0u, 2u, 1u, 1u, 1u, 70u);
    CHECK(lc.count == 0, "W18C rejected texture log emits nothing when NVMTL_RENDER_G2_LOG is unset");

    nvmtl_g2_runtime_capture_destroy(cap);
    nvmtl_g2_runtime_set_log_hook(NULL, NULL);
    g2_test_env_restore(&env_log);
}


/* Item 284: Private G2 mirror VS/PS bound-slice validation path (16-byte alignment,
 * canonical VAs, non-overflowing declared spans, declared-size/bounds refusal, sticky DESYNC). */
static int run_private_slot_scene(int is_ps, uint64_t va_b, uint64_t size, uint64_t offset,
                                  nvmtl_g2_pmirror *mirror, test_rig *r)
{
    scene_opts o;
    rig_init(r);
    scene_opts_defaults(&o);
    rig_begin(r, &o);
    if (is_ps) {
        nvmtl_g2_runtime_capture_set_fragment_buffer(r->cap, 0u, va_b, T_FBO_VA_A + offset,
                                                     T_NATIVE_FB, size, offset);
        nvmtl_g2_runtime_capture_mark_private_mirror(r->cap, 1, 0u, mirror);
    } else {
        nvmtl_g2_runtime_capture_set_vertex_buffer(r->cap, 0u, va_b, T_VBO_VA_A + offset,
                                                   T_NATIVE_VB, size, offset, 16u);
        nvmtl_g2_runtime_capture_mark_private_mirror(r->cap, 0, 0u, mirror);
    }
    rig_add_draws(r, &o);
    rig_end(r);
    rig_install_hook(r);
    nvmtl_g2_runtime_stats_reset();
    return nvmtl_g2_runtime_encode_and_submit(r->cap, &r->io, &r->res);
}

static void test_g2_private_va_alignment(void)
{
    uint8_t a_host[16], b_host[16];
    const uint64_t valid_offsets[2] = { 0ull, 16ull };
    const uint64_t bad_offsets[3] = { 4ull, 8ull, 12ull };

    /* Healthy aligned behavior: offsets 0 and 16 encode and submit for both VS and PS. */
    for (int is_ps = 0; is_ps <= 1; is_ps++) {
        const uint64_t base = is_ps ? T_FBO_VA : T_VBO_VA;
        const uint64_t len = is_ps ? 256ull : 4096ull;
        const char *stage = is_ps ? "PS" : "VS";
        for (size_t k = 0; k < sizeof valid_offsets / sizeof valid_offsets[0]; k++) {
            const uint64_t off = valid_offsets[k];
            nvmtl_g2_pmirror m;
            memset(&m, 0, sizeof m);
            CHECK(nvmtl_g2_pmirror_init(&m, 1, a_host, b_host, base, len, len) == NVMTL_G2_PMIRROR_OK,
                  "private mirror init accepts 16-byte aligned base");
            test_rig r;
            const int rc = run_private_slot_scene(is_ps, base + off, len, off, &m, &r);
            if (rc != 0)
                fprintf(stderr, "private %s offset %llu failed: %s\n", stage,
                        (unsigned long long)off, nvmtl_g2_runtime_last_error());
            CHECK(rc == 0 && r.m.submit_calls == 1 && r.res.draws_emitted == 1u,
                  "private aligned VS/PS offset 0/16 encodes and submits");
            CHECK(m.state == NVMTL_G2_PMIRROR_STATE_CLEAN && m.sticky_desync == 0u &&
                  m.native_read_refs == 0u && m.refresh_count == 0u && m.fence_count == 0u,
                  "accepted private binding leaves the mirror CLEAN with no side effects");
            nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
            rig_destroy(&r);
        }

        /* Offsets 4/8/12 refuse and latch stale mirror state before any submit. */
        for (size_t k = 0; k < sizeof bad_offsets / sizeof bad_offsets[0]; k++) {
            const uint64_t off = bad_offsets[k];
            nvmtl_g2_pmirror m;
            memset(&m, 0, sizeof m);
            CHECK(nvmtl_g2_pmirror_init(&m, 1, a_host, b_host, base, len, len) == NVMTL_G2_PMIRROR_OK,
                  "private mirror init before misaligned binding");
            test_rig r;
            const int rc = run_private_slot_scene(is_ps, base + off, len, off, &m, &r);
            CHECK(rc == -1 && r.m.submit_calls == 0,
                  "private misaligned VS/PS offset 4/8/12 refused without submit");
            CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u &&
                  m.last_error == (uint8_t)NVMTL_G2_PMIRROR_ERR_VA_ALIGN16 &&
                  m.native_read_refs == 0u && m.refresh_count == 0u && m.fence_count == 0u,
                  "misaligned private binding latches DESYNC with no copy/fence/native ref");
            CHECK(strstr(nvmtl_g2_runtime_last_error(), "private buffer mirror refused: va_align16") != NULL,
                  "misaligned private refusal carries va_align16 diagnostic");
            nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
            rig_destroy(&r);
        }
    }

    /* Misaligned base (init refusal and corrupted mirror base) latches DESYNC. */
    {
        nvmtl_g2_pmirror m;
        memset(&m, 0, sizeof m);
        CHECK(nvmtl_g2_pmirror_init(&m, 1, a_host, b_host, T_VBO_VA + 8u, 4096ull, 4096ull) ==
              NVMTL_G2_PMIRROR_ERR_VA_ALIGN16,
              "misaligned Private mirror base is refused at init");
        CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u,
              "misaligned base init latches DESYNC");
        memset(&m, 0, sizeof m);
        CHECK(nvmtl_g2_pmirror_init(&m, 1, a_host, b_host, T_VBO_VA, 4096ull, 4096ull) == NVMTL_G2_PMIRROR_OK,
              "clean mirror before corrupted misaligned base");
        m.b_va = T_VBO_VA + 8u;
        test_rig r;
        const int rc = run_private_slot_scene(0, T_VBO_VA + 8u, 4096ull, 0ull, &m, &r);
        CHECK(rc == -1 && r.m.submit_calls == 0 && m.state == NVMTL_G2_PMIRROR_STATE_DESYNC &&
              m.last_error == (uint8_t)NVMTL_G2_PMIRROR_ERR_VA_ALIGN16,
              "misaligned mirror base refuses VS binding without submit");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* Non-canonical base and bound VAs latch DESYNC (va_noncanonical), no submit. */
    {
        nvmtl_g2_pmirror m;
        memset(&m, 0, sizeof m);
        CHECK(nvmtl_g2_pmirror_init(&m, 1, a_host, b_host, 0x0000800000000000ull, 256ull, 256ull) ==
              NVMTL_G2_PMIRROR_ERR_VA_NONCANONICAL,
              "non-canonical Private mirror base is refused at init");
        memset(&m, 0, sizeof m);
        CHECK(nvmtl_g2_pmirror_init(&m, 1, a_host, b_host, T_VBO_VA, 4096ull, 4096ull) == NVMTL_G2_PMIRROR_OK,
              "clean mirror before non-canonical bound");
        test_rig r;
        const int rc = run_private_slot_scene(0, 0x0000800000000000ull, 4096ull, 0ull, &m, &r);
        CHECK(rc == -1 && r.m.submit_calls == 0 && m.state == NVMTL_G2_PMIRROR_STATE_DESYNC &&
              m.last_error == (uint8_t)NVMTL_G2_PMIRROR_ERR_VA_NONCANONICAL &&
              m.native_read_refs == 0u,
              "non-canonical VS bound refuses and latches DESYNC without submit");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* Overflowing declared range and declared-size mismatch refuse and latch DESYNC. */
    {
        nvmtl_g2_pmirror m;
        memset(&m, 0, sizeof m);
        CHECK(nvmtl_g2_pmirror_init(&m, 1, a_host, b_host, T_FBO_VA, 256ull, 256ull) == NVMTL_G2_PMIRROR_OK,
              "clean mirror before overflowing bound");
        m.b_va = 0xFFFFFFFFFFFFFF00ull;
        m.len = 256ull;
        m.b_capacity = 256ull;
        test_rig r;
        const int rc = run_private_slot_scene(1, 0xFFFFFFFFFFFFFF00ull, 256ull, 0ull, &m, &r);
        CHECK(rc == -1 && r.m.submit_calls == 0 && m.state == NVMTL_G2_PMIRROR_STATE_DESYNC &&
              m.last_error == (uint8_t)NVMTL_G2_PMIRROR_ERR_BOUNDS &&
              m.native_read_refs == 0u && m.refresh_count == 0u,
              "overflowing declared Private VA span refuses PS binding without submit");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);

        memset(&m, 0, sizeof m);
        CHECK(nvmtl_g2_pmirror_init(&m, 1, a_host, b_host, T_FBO_VA, 256ull, 256ull) == NVMTL_G2_PMIRROR_OK,
              "clean mirror before declared-size mismatch");
        const int rc2 = run_private_slot_scene(1, T_FBO_VA, 128ull, 0ull, &m, &r);
        CHECK(rc2 == -1 && r.m.submit_calls == 0 && m.state == NVMTL_G2_PMIRROR_STATE_DESYNC &&
              m.last_error == (uint8_t)NVMTL_G2_PMIRROR_ERR_SIZE_MISMATCH,
              "declared size mismatch refuses PS binding and latches DESYNC");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* Last valid 16-aligned slice (offset len-16) is accepted; offset len-4 is refused. */
    {
        nvmtl_g2_pmirror m;
        memset(&m, 0, sizeof m);
        CHECK(nvmtl_g2_pmirror_init(&m, 1, a_host, b_host, T_FBO_VA, 256ull, 256ull) == NVMTL_G2_PMIRROR_OK,
              "clean mirror before last valid 16-aligned PS slice");
        test_rig r;
        const int rc = run_private_slot_scene(1, T_FBO_VA + 240ull, 256ull, 240ull, &m, &r);
        CHECK(rc == 0 && r.m.submit_calls == 1 && m.state == NVMTL_G2_PMIRROR_STATE_CLEAN &&
              m.sticky_desync == 0u,
              "last valid 16-aligned PS slice (offset 240 of 256) encodes and submits");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);

        memset(&m, 0, sizeof m);
        CHECK(nvmtl_g2_pmirror_init(&m, 1, a_host, b_host, T_FBO_VA, 256ull, 256ull) == NVMTL_G2_PMIRROR_OK,
              "clean mirror before misaligned last slice");
        const int rc2 = run_private_slot_scene(1, T_FBO_VA + 252ull, 256ull, 252ull, &m, &r);
        CHECK(rc2 == -1 && r.m.submit_calls == 0 && m.state == NVMTL_G2_PMIRROR_STATE_DESYNC &&
              m.last_error == (uint8_t)NVMTL_G2_PMIRROR_ERR_VA_ALIGN16,
              "misaligned final PS slice (offset 252) refuses without submit");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
}

/* ---- Item 285: AIR/NIR arg_unused metadata for graphics buffer slots across the Private G2 path ------------ */

static int test_item285_native_buf_list_has(const nvmtl_g2_runtime_capture *cap, void *want)
{
    const uint32_t n = nvmtl_g2_runtime_capture_native_buf_count(cap);
    for (uint32_t i = 0u; i < n; i++) {
        void *nb = NULL;
        if (nvmtl_g2_runtime_capture_native_buf_at(cap, i, &nb, NULL, NULL) == 0 && nb == want)
            return 1;
    }
    return 0;
}

static void test_item285_unused_buffer_slots(void)
{
    static const char vs_air_two_bufs[] =
        "!air.vertex = !{!0}\n"
        "!0 = !{ptr @vs, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4, !5}\n"
        "!3 = !{!\"air.position\"}\n"
        "!4 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, !\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 4, !\"air.arg_name\", !\"a\"}\n"
        "!5 = !{i32 1, !\"air.buffer\", !\"air.location_index\", i32 1, i32 1, !\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 4, !\"air.arg_name\", !\"b\", !\"air.arg_unused\"}\n";
    static const char ps_air_one_buf[] =
        "!air.fragment = !{!0}\n"
        "!0 = !{ptr @ps, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4}\n"
        "!3 = !{!\"air.render_target\", i32 0, i32 0}\n"
        "!4 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, !\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 4, !\"air.arg_name\", !\"p\"}\n";
    static const char vs_air_ambiguous_unused[] =
        "!air.vertex = !{!0}\n"
        "!0 = !{ptr @vs, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4, !5}\n"
        "!3 = !{!\"air.position\"}\n"
        "!4 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, !\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_name\", !\"a\"}\n"
        "!5 = !{i32 1, !\"air.buffer\", !\"air.location_index\", i32 1, i32 1, !\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_name\", !\"b\", !\"air.arg_unused\", !\"air.arg_unused\"}\n";
    uint32_t v = 0u;
    uint8_t a_host[16], b_host[16];
    void *nb_unused = (void *)(uintptr_t)0x66666661u;
    void *nb_extra_vs = (void *)(uintptr_t)0x66666662u;
    void *nb_extra_ps = (void *)(uintptr_t)0x66666663u;

    /* 1. Explicit unused declared VS slot (unbound) is accepted with a safe fallback BDA from the live slot. */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        rig_begin(&r, &o);
        r.mc.force_vs_nbuffers = 2;
        r.mc.force_vs_binding_map = 1;
        r.mc.force_vs_bindings[0] = 0u;
        r.mc.force_vs_bindings[1] = 1u;
        r.mc.force_vs_unused_mask = 0x2u;
        rig_add_draws(&r, &o);
        rig_end(&r);
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (rc != 0) fprintf(stderr, "Item285 unused unbound VS slot failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(rc == 0 && r.m.submit_calls == 1 && r.res.draws_emitted == 1u,
              "Item285 explicit unused VS declared slot accepts missing Metal binding and commits");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                               NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 8u, &v) == 0 &&
              v == (uint32_t)(T_VBO_VA & 0xFFFFFFFFull),
              "Item285 unused VS BDA slot gets a safe live-slot placeholder BDA (lo)");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                               NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 12u, &v) == 0 &&
              v == (uint32_t)(T_VBO_VA >> 32),
              "Item285 unused VS BDA slot gets a safe live-slot placeholder BDA (hi)");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 1b. Explicit unused declared PS slot (unbound) gets the same-stage live PS fallback BDA. */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        rig_begin(&r, &o);
        r.mc.force_ps_nbuffers = 2;
        r.mc.force_ps_binding_map = 1;
        r.mc.force_ps_bindings[0] = 0u;
        r.mc.force_ps_bindings[1] = 1u;
        r.mc.force_ps_unused_mask = 0x2u;
        rig_add_draws(&r, &o);
        rig_end(&r);
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (rc != 0) fprintf(stderr, "Item285 unused unbound PS slot failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(rc == 0 && r.m.submit_calls == 1 && r.res.draws_emitted == 1u,
              "Item285 explicit unused PS declared slot accepts missing Metal binding and commits");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                               NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + 8u, &v) == 0 &&
              v == (uint32_t)(T_FBO_VA & 0xFFFFFFFFull),
              "Item285 unused PS BDA slot gets a same-stage live-slot placeholder BDA (lo)");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 2. Explicit unused declared slot bound to an invalid Private mirror: no validation refusal, no DESYNC
     *    latch, no refresh/fence/native-read ref, and the invalid bound VA is never emitted as a BDA. */
    {
        nvmtl_g2_pmirror m;
        memset(&m, 0, sizeof m);
        CHECK(nvmtl_g2_pmirror_init(&m, 1, a_host, b_host, T_VBO_VA, 4096ull, 4096ull) == NVMTL_G2_PMIRROR_OK,
              "Item285 clean mirror before unused invalid Private binding");
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        rig_begin(&r, &o);
        r.mc.force_vs_nbuffers = 2;
        r.mc.force_vs_binding_map = 1;
        r.mc.force_vs_bindings[0] = 0u;
        r.mc.force_vs_bindings[1] = 1u;
        r.mc.force_vs_unused_mask = 0x2u;
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 1u, T_VBO_VA + 4ull, T_VBO_VA_A + 4ull,
                                                   nb_unused, 4096ull, 0ull, 16u);
        nvmtl_g2_runtime_capture_mark_private_mirror(r.cap, 0, 1u, &m);
        rig_add_draws(&r, &o);
        rig_end(&r);
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (rc != 0) fprintf(stderr, "Item285 unused invalid-private VS slot failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(rc == 0 && r.m.submit_calls == 1 && r.res.draws_emitted == 1u,
              "Item285 unused VS slot with invalid Private mirror does not block commit");
        CHECK(m.state == NVMTL_G2_PMIRROR_STATE_CLEAN && m.sticky_desync == 0u &&
              m.native_read_refs == 0u && m.refresh_count == 0u && m.fence_count == 0u &&
              m.last_error == (uint8_t)NVMTL_G2_PMIRROR_OK,
              "Item285 unused invalid Private mirror gets no validation refusal/refresh/fence/ref side effect");
        CHECK(test_ib_find_reg(r.m.last_ib, r.m.last_ib_dwords, 1u,
                               NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 8u, &v) == 0 &&
              v == (uint32_t)(T_VBO_VA & 0xFFFFFFFFull),
              "Item285 unused Private slot emits the safe fallback BDA, never the invalid bound VA (lo)");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 3. Live declared slots missing their binding still fail closed with slot/mask diagnostics. */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        rig_begin(&r, &o);
        r.mc.force_vs_nbuffers = 2;
        r.mc.force_vs_binding_map = 1;
        r.mc.force_vs_bindings[0] = 0u;
        r.mc.force_vs_bindings[1] = 1u;
        r.mc.force_vs_unused_mask = 0u;
        rig_add_draws(&r, &o);
        rig_end(&r);
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        const char *e = nvmtl_g2_runtime_last_error();
        CHECK(rc == -1 && r.m.submit_calls == 0 && e &&
              strstr(e, "missing declared VS buffer BDA") != NULL && strstr(e, "slot=1") != NULL &&
              strstr(e, "unused_mask=0x00000000") != NULL,
              "Item285 live missing VS buffer BDA still fails closed with slot/mask diagnostic");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        rig_begin(&r, &o);
        r.mc.force_ps_nbuffers = 2;
        r.mc.force_ps_binding_map = 1;
        r.mc.force_ps_bindings[0] = 0u;
        r.mc.force_ps_bindings[1] = 1u;
        r.mc.force_ps_unused_mask = 0u;
        rig_add_draws(&r, &o);
        rig_end(&r);
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        const char *e = nvmtl_g2_runtime_last_error();
        CHECK(rc == -1 && r.m.submit_calls == 0 && e &&
              strstr(e, "missing declared PS buffer BDA") != NULL && strstr(e, "slot=1") != NULL &&
              strstr(e, "unused_mask=0x00000000") != NULL,
              "Item285 live missing PS buffer BDA still fails closed with slot/mask diagnostic");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 4. A live declared slot keeps the full Item 284 16-byte Private validation contract. */
    {
        nvmtl_g2_pmirror m;
        memset(&m, 0, sizeof m);
        CHECK(nvmtl_g2_pmirror_init(&m, 1, a_host, b_host, T_FBO_VA, 256ull, 256ull) == NVMTL_G2_PMIRROR_OK,
              "Item285 clean mirror before live invalid Private binding");
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        rig_begin(&r, &o);
        r.mc.force_ps_nbuffers = 2;
        r.mc.force_ps_binding_map = 1;
        r.mc.force_ps_bindings[0] = 0u;
        r.mc.force_ps_bindings[1] = 1u;
        r.mc.force_ps_unused_mask = 0u;
        nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, 1u, T_FBO_VA + 4ull, T_FBO_VA_A + 4ull,
                                                     nb_unused, 256ull, 0ull);
        nvmtl_g2_runtime_capture_mark_private_mirror(r.cap, 1, 1u, &m);
        rig_add_draws(&r, &o);
        rig_end(&r);
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        const char *e = nvmtl_g2_runtime_last_error();
        CHECK(rc == -1 && r.m.submit_calls == 0 && e &&
              strstr(e, "private buffer mirror refused: va_align16") != NULL,
              "Item285 live invalid Private PS slot is still refused under Item 284 alignment contract");
        CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u &&
              m.native_read_refs == 0u && m.refresh_count == 0u,
              "Item285 live invalid Private slot still latches DESYNC with no refresh/ref");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 5. Commit native-buffer liveness (used by nvmtl_vk.c G2 commit acquisition):
     *    - live declared slots + attachments are included;
     *    - explicit unused declared slots and undeclared extra bound slots are excluded;
     *    - absent metadata fails closed as live (all bound slots included). */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.vs_air_text = vs_air_two_bufs;
        o.ps_air_text = ps_air_one_buf;
        rig_begin(&r, &o);
        r.mc.force_vs_nbuffers = 2;
        r.mc.force_vs_binding_map = 1;
        r.mc.force_vs_bindings[0] = 0u;
        r.mc.force_vs_bindings[1] = 1u;
        r.mc.force_vs_unused_mask = 0x2u;
        r.mc.force_ps_nbuffers = 1;
        r.mc.force_ps_binding_map = 1;
        r.mc.force_ps_bindings[0] = 0u;
        r.mc.force_ps_unused_mask = 0u;
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 1u, T_VBO_VA + 0x1000ull,
                                                   T_VBO_VA_A + 0x1000ull, nb_unused, 4096ull, 0ull, 16u);
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 2u, T_VBO_VA + 0x2000ull,
                                                   T_VBO_VA_A + 0x2000ull, nb_extra_vs, 4096ull, 0ull, 16u);
        nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, 1u, T_FBO_VA + 0x1000ull,
                                                     T_FBO_VA_A + 0x1000ull, nb_extra_ps, 256ull, 0ull);
        rig_add_draws(&r, &o);
        rig_end(&r);
        CHECK(test_item285_native_buf_list_has(r.cap, T_NATIVE_RT),
              "Item285 commit buf list keeps the color attachment native buffer");
        CHECK(test_item285_native_buf_list_has(r.cap, T_NATIVE_VB) &&
              test_item285_native_buf_list_has(r.cap, T_NATIVE_FB),
              "Item285 commit buf list keeps live declared VS/PS bound buffers");
        CHECK(!test_item285_native_buf_list_has(r.cap, nb_unused),
              "Item285 commit buf list excludes an explicitly unused declared bound buffer");
        CHECK(!test_item285_native_buf_list_has(r.cap, nb_extra_vs) &&
              !test_item285_native_buf_list_has(r.cap, nb_extra_ps),
              "Item285 commit buf list excludes undeclared extra bound buffers");
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (rc != 0) fprintf(stderr, "Item285 filtered capture encode failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(rc == 0 && r.m.submit_calls == 1,
              "Item285 filtered capture still encodes/submits with unused and extra bound slots pruned");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 6. Absent usage metadata (#vs_air/#ps_air carry no graphics stage metadata) fails closed as live. */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        rig_begin(&r, &o);
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 1u, T_VBO_VA + 0x1000ull,
                                                   T_VBO_VA_A + 0x1000ull, nb_unused, 4096ull, 0ull, 16u);
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 2u, T_VBO_VA + 0x2000ull,
                                                   T_VBO_VA_A + 0x2000ull, nb_extra_vs, 4096ull, 0ull, 16u);
        rig_add_draws(&r, &o);
        rig_end(&r);
        CHECK(test_item285_native_buf_list_has(r.cap, nb_unused) &&
              test_item285_native_buf_list_has(r.cap, nb_extra_vs),
              "Item285 absent usage metadata fails closed as live (all bound buffers stay in commit list)");
        rig_destroy(&r);
    }

    /* 7. Ambiguous arg_unused metadata fails closed as live for that slot (it stays in the commit list while
     *    truly undeclared slot 2 is still excluded). */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.vs_air_text = vs_air_ambiguous_unused;
        o.ps_air_text = ps_air_one_buf;
        rig_begin(&r, &o);
        r.mc.force_vs_nbuffers = 2;
        r.mc.force_vs_binding_map = 1;
        r.mc.force_vs_bindings[0] = 0u;
        r.mc.force_vs_bindings[1] = 1u;
        r.mc.force_vs_unused_mask = 0u;
        r.mc.force_ps_nbuffers = 1;
        r.mc.force_ps_binding_map = 1;
        r.mc.force_ps_bindings[0] = 0u;
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 1u, T_VBO_VA + 0x1000ull,
                                                   T_VBO_VA_A + 0x1000ull, nb_unused, 4096ull, 0ull, 16u);
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 2u, T_VBO_VA + 0x2000ull,
                                                   T_VBO_VA_A + 0x2000ull, nb_extra_vs, 4096ull, 0ull, 16u);
        rig_add_draws(&r, &o);
        rig_end(&r);
        CHECK(test_item285_native_buf_list_has(r.cap, nb_unused),
              "Item285 ambiguous arg_unused metadata fails closed as live (slot stays in commit list)");
        CHECK(!test_item285_native_buf_list_has(r.cap, nb_extra_vs),
              "Item285 undeclared slot 2 is still excluded with ambiguous usage metadata");
        rig_destroy(&r);
    }
}

/* ---- Wave 19 / Item 292: SceneKit commonprofile sampled-texture blocker (deferred unused-slot resolution) ---- */

static const char kItem292PsUnusedTextures[] =
    "!air.fragment = !{!0}\n"
    "!0 = !{ptr @f, !1, !2}\n"
    "!1 = !{!3}\n"
    "!2 = !{!7, !4, !5, !6}\n"
    "!3 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"color\"}\n"
    "!7 = !{i32 0, !\"air.buffer\", !\"air.buffer_size\", i32 16, !\"air.location_index\", i32 0, i32 1, !\"air.read\", !\"air.address_space\", i32 2, !\"air.arg_type_size\", i32 16, !\"air.arg_type_align_size\", i32 16, !\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"buf\"}\n"
    "!4 = !{i32 1, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texture2d_array<float, access::sample>\", !\"air.arg_name\", !\"u_areaLightBakedDataTexture\", !\"air.arg_unused\"}\n"
    "!5 = !{i32 2, !\"air.texture\", !\"air.location_index\", i32 1, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texture2d_array<half, access::sample>\", !\"air.arg_name\", !\"u_reflectionProbeTexture\", !\"air.arg_unused\"}\n"
    "!6 = !{i32 3, !\"air.texture\", !\"air.location_index\", i32 2, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texture3d<ushort, sample>\", !\"air.arg_name\", !\"u_clusterTexture\", !\"air.arg_unused\"}\n";

static const char kItem292PsLive2dArray[] =
    "!air.fragment = !{!0}\n"
    "!0 = !{ptr @f, !1, !2}\n"
    "!1 = !{!3}\n"
    "!2 = !{!6, !4, !5}\n"
    "!3 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"color\"}\n"
    "!6 = !{i32 0, !\"air.buffer\", !\"air.buffer_size\", i32 16, !\"air.location_index\", i32 0, i32 1, !\"air.read\", !\"air.address_space\", i32 2, !\"air.arg_type_size\", i32 16, !\"air.arg_type_align_size\", i32 16, !\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"buf\"}\n"
    "!4 = !{i32 1, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texture2d_array<float, access::sample>\", !\"air.arg_name\", !\"layers\"}\n"
    "!5 = !{i32 2, !\"air.sampler\", !\"air.location_index\", i32 0, i32 1, !\"air.arg_type_name\", !\"sampler\", !\"air.arg_name\", !\"smp\"}\n";

static const char kItem292PsUnusedCubeLive2dArray[] =
    "!air.fragment = !{!0}\n"
    "!0 = !{ptr @f, !1, !2}\n"
    "!1 = !{!3}\n"
    "!2 = !{!7, !4, !5, !6}\n"
    "!3 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"color\"}\n"
    "!7 = !{i32 0, !\"air.buffer\", !\"air.buffer_size\", i32 16, !\"air.location_index\", i32 0, i32 1, !\"air.read\", !\"air.address_space\", i32 2, !\"air.arg_type_size\", i32 16, !\"air.arg_type_align_size\", i32 16, !\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"buf\"}\n"
    "!4 = !{i32 1, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texturecube<float, access::sample>\", !\"air.arg_name\", !\"env\", !\"air.arg_unused\"}\n"
    "!5 = !{i32 2, !\"air.texture\", !\"air.location_index\", i32 1, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texture2d_array<float, access::sample>\", !\"air.arg_name\", !\"layers\"}\n"
    "!6 = !{i32 3, !\"air.sampler\", !\"air.location_index\", i32 0, i32 1, !\"air.arg_type_name\", !\"sampler\", !\"air.arg_name\", !\"smp\"}\n";

static void item292_fill_2darray(nvmtl_g1_surface_desc *t)
{
    memset(t, 0, sizeof *t);
    t->vmid_b_va = 0xFFFF800000400000ull;
    t->vmid_a_va = 0ull;
    t->width = 16u;
    t->height = 16u;
    t->row_pitch_bytes = 256u;
    t->slice_stride_bytes = 256ull * 16ull;
    t->alloc_bytes = 256ull * 16ull * 3ull;
    t->mip_count = 1u;
    t->mip_level = 0u;
    t->slice = 0u;
    t->array_length = 3u;
    t->sample_count = 1u;
    t->format = NVMTL_G1_FMT_OTHER;
    t->tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
    t->tex_type = NVMTL_G1_TEX_2D_ARRAY;
    t->last_owner = NVMTL_G1_OWNER_NATIVE;
}

static void test_item292_deferred_texture_shape_guard(void)
{
    g2_test_env e_ext, e_tex;
    g2_test_env_save(&e_ext, "NVMTL_AIR_COMPILER_GFX_TEX_EXT");
    g2_test_env_save(&e_tex, "NVMTL_AIR_COMPILER_TEX");
    unsetenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT");
    unsetenv("NVMTL_AIR_COMPILER_TEX");

    /* Loader texture-usage helper: unused AIR texture/sampler args occupy no binding slot; live ones map to
     * Metal slot bitmasks; missing/malformed metadata fails closed. */
    {
        uint32_t tm = 99u, sm = 99u;
        char err[160];
        err[0] = 0;
        CHECK(nvmtl_air_nir_parse_graphics_texture_usage(kItem292PsUnusedTextures,
                                                         NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                                         &tm, &sm, err, sizeof err) == 1 &&
              tm == 0u && sm == 0u,
              "Item292 texture usage: SceneKit-style unused texture2d_array/texture3d args yield an empty live mask");
        err[0] = 0;
        CHECK(nvmtl_air_nir_parse_graphics_texture_usage(kItem292PsLive2dArray,
                                                         NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                                         &tm, &sm, err, sizeof err) == 1 &&
              tm == (1u << 0) && sm == (1u << 0),
              "Item292 texture usage: live texture(0) + sampler(0) map to bits 0/0");
        err[0] = 0;
        CHECK(nvmtl_air_nir_parse_graphics_texture_usage(kItem292PsUnusedCubeLive2dArray,
                                                         NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                                         &tm, &sm, err, sizeof err) == 1 &&
              tm == (1u << 1) && sm == (1u << 0),
              "Item292 texture usage: unused cube slot 0 skipped; live 2DArray slot 1 + sampler 0 map exactly");
        err[0] = 0;
        CHECK(nvmtl_air_nir_parse_graphics_texture_usage("!air.fragment = !{!0}\n!0 = !{ptr @f, !1, !2}\n",
                                                         NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                                         &tm, &sm, err, sizeof err) == 0 && err[0] != '\0',
              "Item292 texture usage: missing argument metadata fails closed");
        err[0] = 0;
        CHECK(nvmtl_air_nir_parse_graphics_texture_usage(NULL, NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                                         &tm, &sm, err, sizeof err) == 0 &&
              nvmtl_air_nir_parse_graphics_texture_usage(kItem292PsLive2dArray, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                         &tm, &sm, err, sizeof err) == 0,
              "Item292 texture usage: invalid args / wrong stage fail closed");
    }

    /* 1. SceneKit commonprofile_frag shape: bound 2DArray RGBA32Float 3-layer texture at slot 0 whose AIR
     *    argument is !"air.arg_unused" and PS declares no live textures. Deferred rejection is inert -> the
     *    capture is not marked ineligible and the pass encodes natively (mock). */
    {
        test_rig r;
        scene_opts o;
        uint32_t set0[64];
        memset(set0, 0, sizeof set0);
        rig_init(&r);
        scene_opts_defaults(&o);
        o.ps_air_text = kItem292PsUnusedTextures;
        rig_begin(&r, &o);
        r.mc.force_ps_textures = 0;
        r.mc.force_n_tex = 0;
        r.mc.force_n_samp = 0;
        nvmtl_g1_surface_desc t;
        item292_fill_2darray(&t);
        nvmtl_g2_runtime_capture_set_frag_texture_ex(r.cap, 0u, &t, (uint32_t)NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT);
        nvmtl_g2_runtime_capture_note_texture_shape(r.cap, 0u, 3u, 1u, 3u, 1u, 125u);
        nvmtl_g2_runtime_capture_note_texture_shape_deferred(r.cap, 0u, 3u, 1u, 3u, 1u, 125u);
        CHECK(nvmtl_g2_runtime_capture_deferred_texture_mask(r.cap) == 1u &&
              nvmtl_g2_runtime_capture_ineligible_mask(r.cap) == 0ull,
              "Item292: deferred texture shape rejection does not latch capture ineligible");
        rig_add_draws(&r, &o);
        rig_end(&r);
        r.io.set0_va = T_SET0_VA;
        r.io.set0_cpu_buf = set0;
        r.io.set0_cap = sizeof set0;
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (rc != 0) fprintf(stderr, "Item292 unused-bound texture failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(rc == 0 && r.m.submit_calls == 1 && r.res.draws_emitted == 1u &&
              r.res.textured == 0u && nvmtl_g2_runtime_capture_ineligible_mask(r.cap) == 0ull,
              "Item292: bound unused 2DArray texture is inert; live-texture-free PS encodes natively");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 2. Live declared 2DArray slot 0 with a deferred shape rejection still fails closed before compilation
     *    with the historical UNSUPPORTED_TEXTURE / non2d_or_mip_tex verdict and exact shape diagnostic. */
    {
        test_rig r;
        scene_opts o;
        uint32_t set0[64];
        memset(set0, 0, sizeof set0);
        rig_init(&r);
        scene_opts_defaults(&o);
        o.ps_air_text = kItem292PsLive2dArray;
        rig_begin(&r, &o);
        r.mc.force_ps_textures = 1;
        r.mc.force_n_tex = 1;
        r.mc.force_n_samp = 1;
        r.mc.force_tex_binding_map = 1;
        r.mc.force_tex_kind = NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D_ARRAY;
        r.mc.force_tex_metal_index = 0;
        nvmtl_g2_runtime_capture *cap = r.cap;
        nvmtl_g1_surface_desc t;
        item292_fill_2darray(&t);
        nvmtl_g2_runtime_capture_set_frag_texture_ex(cap, 0u, &t, (uint32_t)NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT);
        nvmtl_g2_runtime_capture_note_texture_shape(cap, 0u, 3u, 1u, 3u, 1u, 125u);
        nvmtl_g2_runtime_capture_note_texture_shape_deferred(cap, 0u, 3u, 1u, 3u, 1u, 125u);
        rig_add_draws(&r, &o);
        rig_end(&r);
        r.io.set0_va = T_SET0_VA;
        r.io.set0_cpu_buf = set0;
        r.io.set0_cap = sizeof set0;
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(cap, &r.io, &r.res);
        const uint64_t fm = (rc != 0) ? (uint64_t)nvmtl_g2_runtime_last_fail_mask(cap) : 0ull;
        char dbuf[384];
        nvmtl_g2_runtime_capture_format_diag(cap, dbuf, sizeof dbuf);
        CHECK(rc == -1 && fm == NVMTL_G2_FB_UNSUPPORTED_TEXTURE && r.mc.calls == 0 &&
              r.m.submit_calls == 0 && r.m.register_calls == 0,
              "Item292: live 2DArray slot 0 deferred rejection fails closed before compile/submit");
        CHECK((nvmtl_g2_runtime_capture_diag_reasons(cap) & NVMTL_G2_CAP_DIAG_NON2D_OR_MIP_TEX) != 0ull &&
              strstr(dbuf, "non2d_or_mip_tex") != NULL &&
              strstr(dbuf, "tex={slot=0 type=3 mips=1 array=3 samples=1 format=125}") != NULL,
              "Item292: live shape rejection keeps non2d_or_mip_tex and exact texture shape detail");
        CHECK(strstr(nvmtl_g2_runtime_last_error(), "sampled texture shape rejected on live PS slot") != NULL,
              "Item292: live shape rejection error names the live PS slot cause");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 3. Bound-but-undeclared unused cube at slot 0 is pruned for a live 2DArray at slot 1 (GFX_TEX_EXT=1):
     *    the Set-0 table is built from the declared slot only and the unused cube shape is ignored. */
    setenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT", "1", 1);
    {
        test_rig r;
        scene_opts o;
        uint32_t set0[64];
        memset(set0, 0, sizeof set0);
        rig_init(&r);
        scene_opts_defaults(&o);
        o.ps_air_text = kItem292PsUnusedCubeLive2dArray;
        rig_begin(&r, &o);
        r.mc.force_ps_textures = 1;
        r.mc.force_n_tex = 1;
        r.mc.force_n_samp = 1;
        r.mc.force_tex_binding_map = 1;
        r.mc.force_tex_kind = NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D_ARRAY;
        r.mc.force_tex_metal_index = 1;
        nvmtl_g2_runtime_capture *cap = r.cap;
        nvmtl_g1_surface_desc cube;
        item292_fill_2darray(&cube);
        cube.tex_type = NVMTL_G1_TEX_CUBE;
        cube.array_length = 1u;
        cube.slice_stride_bytes = 0ull;
        cube.alloc_bytes = 4096ull;
        cube.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
        nvmtl_g2_runtime_capture_set_frag_texture_ex(cap, 0u, &cube, 0u);
        nvmtl_g2_runtime_capture_note_texture_shape(cap, 0u, 5u, 1u, 1u, 1u, 70u);
        nvmtl_g2_runtime_capture_note_texture_shape_deferred(cap, 0u, 5u, 1u, 1u, 1u, 70u);
        nvmtl_g1_surface_desc arr;
        item292_fill_2darray(&arr);
        nvmtl_g2_runtime_capture_set_frag_texture_ex(cap, 1u, &arr, (uint32_t)NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT);
        const nvmtl_g1_sampler_desc samp = w16_default_sampler();
        nvmtl_g2_runtime_capture_set_frag_sampler(cap, 0u, &samp);
        rig_add_draws(&r, &o);
        rig_end(&r);
        r.io.set0_va = T_SET0_VA;
        r.io.set0_cpu_buf = set0;
        r.io.set0_cap = sizeof set0;
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(cap, &r.io, &r.res);
        if (rc != 0) fprintf(stderr, "Item292 unused-cube prune failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(rc == 0 && r.res.draws_emitted == 1u && r.res.textured == 1u &&
              r.res.draw_ps_desc_table_count == 1u && r.res.set0_bytes_written == 64u,
              "Item292: bound unused cube slot 0 pruned; live 2DArray slot 1 builds a 2-slot Set-0 table");
        /* Set-0 table slot 0 is the declared texture(1) 2DArray (TYPE=13, IMG_FMT=63, DEPTH=2). */
        CHECK(((set0[3] >> 28) & 0xFu) == 13u && ((set0[1] >> 20) & 0x1FFu) == 63u &&
              (set0[4] & 0x1FFFu) == 2u,
              "Item292: pruned Set-0 table slot 0 encodes the live 2DArray RGBA32Float T# exactly");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 4. Rebinding a deferred slot with a supported texture clears the pending rejection. */
    {
        nvmtl_g2_runtime_capture *cap = nvmtl_g2_runtime_capture_create();
        nvmtl_g1_surface_desc arr;
        item292_fill_2darray(&arr);
        nvmtl_g2_runtime_capture_set_frag_texture_ex(cap, 0u, &arr, (uint32_t)NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT);
        nvmtl_g2_runtime_capture_note_texture_shape_deferred(cap, 0u, 3u, 1u, 3u, 1u, 125u);
        CHECK(nvmtl_g2_runtime_capture_deferred_texture_mask(cap) == 1u,
              "Item292: deferred shape rejection recorded for the bound slot");
        nvmtl_g1_surface_desc ok = arr;
        ok.tex_type = NVMTL_G1_TEX_2D;
        ok.array_length = 1u;
        ok.slice_stride_bytes = 0ull;
        ok.alloc_bytes = 4096ull;
        nvmtl_g2_runtime_capture_set_frag_texture_ex(cap, 0u, &ok, (uint32_t)NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT);
        CHECK(nvmtl_g2_runtime_capture_deferred_texture_mask(cap) == 0u,
              "Item292: rebinding the texture slot clears its deferred shape rejection");
        nvmtl_g2_runtime_capture_destroy(cap);
    }

    g2_test_env_restore(&e_ext);
    g2_test_env_restore(&e_tex);
}

/* ---- Wave 19 / Item 293: unused bound sampled textures are excluded from commit acquisition & usage ---- */

static void test_item293_unused_texture_commit_liveness(void)
{
    /* 1. SceneKit commonprofile_frag-like unused bound texture: native buffer is NOT in the commit
     *    acquisition view and the sampled-surface usage list is empty. */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.ps_air_text = kItem292PsUnusedTextures;
        rig_begin(&r, &o);
        nvmtl_g1_surface_desc t;
        item292_fill_2darray(&t);
        nvmtl_g2_runtime_capture_set_frag_texture_ex(r.cap, 0u, &t,
                                                     (uint32_t)NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT);
        void *nb_tex = (void *)(uintptr_t)0x77777770u;
        nvmtl_g2_runtime_capture_add_native_buf(r.cap, nb_tex, t.vmid_b_va, t.alloc_bytes);
        rig_add_draws(&r, &o);
        rig_end(&r);
        CHECK(!test_item285_native_buf_list_has(r.cap, nb_tex),
              "Item293: unused bound 2DArray texture native buffer is excluded from commit acquisition");
        CHECK(test_item285_native_buf_list_has(r.cap, T_NATIVE_RT),
              "Item293: attachment native buffer remains in commit acquisition");
        nvmtl_g2_runtime_surface_usage su;
        CHECK(nvmtl_g2_runtime_capture_surface_usage(r.cap, &su) == 0 && su.sampled_count == 0u,
              "Item293: unused bound texture is excluded from sampled-surface usage");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 2. Live declared texture slot: native buffer stays in commit acquisition and surface usage. */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.ps_air_text = kItem292PsLive2dArray;
        rig_begin(&r, &o);
        nvmtl_g1_surface_desc t;
        item292_fill_2darray(&t);
        nvmtl_g2_runtime_capture_set_frag_texture_ex(r.cap, 0u, &t,
                                                     (uint32_t)NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT);
        void *nb_tex = (void *)(uintptr_t)0x77777771u;
        nvmtl_g2_runtime_capture_add_native_buf(r.cap, nb_tex, t.vmid_b_va, t.alloc_bytes);
        rig_add_draws(&r, &o);
        rig_end(&r);
        CHECK(test_item285_native_buf_list_has(r.cap, nb_tex),
              "Item293: live declared texture native buffer remains in commit acquisition");
        nvmtl_g2_runtime_surface_usage su;
        CHECK(nvmtl_g2_runtime_capture_surface_usage(r.cap, &su) == 0 && su.sampled_count >= 1u &&
              su.sampled_va[0] == t.vmid_b_va,
              "Item293: live declared texture remains in sampled-surface usage");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 3. Unknown / unparseable AIR texture metadata fails closed: texture stays acquired and sampled. */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.ps_air_text = "ps_air";
        rig_begin(&r, &o);
        nvmtl_g1_surface_desc t;
        item292_fill_2darray(&t);
        nvmtl_g2_runtime_capture_set_frag_texture_ex(r.cap, 0u, &t,
                                                     (uint32_t)NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT);
        void *nb_tex = (void *)(uintptr_t)0x77777772u;
        nvmtl_g2_runtime_capture_add_native_buf(r.cap, nb_tex, t.vmid_b_va, t.alloc_bytes);
        rig_add_draws(&r, &o);
        rig_end(&r);
        CHECK(test_item285_native_buf_list_has(r.cap, nb_tex),
              "Item293: unknown AIR texture metadata keeps the texture native buffer live (fail closed)");
        nvmtl_g2_runtime_surface_usage su;
        CHECK(nvmtl_g2_runtime_capture_surface_usage(r.cap, &su) == 0 && su.sampled_count >= 1u,
              "Item293: unknown AIR texture metadata keeps the texture in sampled-surface usage");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 4. No-draw capture fails closed (no liveness proof): texture stays acquired. */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.ps_air_text = kItem292PsUnusedTextures;
        rig_begin(&r, &o);
        nvmtl_g1_surface_desc t;
        item292_fill_2darray(&t);
        nvmtl_g2_runtime_capture_set_frag_texture_ex(r.cap, 0u, &t,
                                                     (uint32_t)NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT);
        void *nb_tex = (void *)(uintptr_t)0x77777773u;
        nvmtl_g2_runtime_capture_add_native_buf(r.cap, nb_tex, t.vmid_b_va, t.alloc_bytes);
        rig_end(&r);
        CHECK(test_item285_native_buf_list_has(r.cap, nb_tex),
              "Item293: no-draw capture keeps the texture native buffer live (fail closed)");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 5. Full encode with the unused texture + its native buffer added still encodes natively. */
    {
        test_rig r;
        scene_opts o;
        uint32_t set0[64];
        memset(set0, 0, sizeof set0);
        rig_init(&r);
        scene_opts_defaults(&o);
        o.ps_air_text = kItem292PsUnusedTextures;
        rig_begin(&r, &o);
        r.mc.force_ps_textures = 0;
        r.mc.force_n_tex = 0;
        r.mc.force_n_samp = 0;
        nvmtl_g1_surface_desc t;
        item292_fill_2darray(&t);
        nvmtl_g2_runtime_capture_set_frag_texture_ex(r.cap, 0u, &t,
                                                     (uint32_t)NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT);
        void *nb_tex = (void *)(uintptr_t)0x77777774u;
        nvmtl_g2_runtime_capture_add_native_buf(r.cap, nb_tex, t.vmid_b_va, t.alloc_bytes);
        nvmtl_g2_runtime_capture_note_texture_shape(r.cap, 0u, 3u, 1u, 3u, 1u, 125u);
        nvmtl_g2_runtime_capture_note_texture_shape_deferred(r.cap, 0u, 3u, 1u, 3u, 1u, 125u);
        rig_add_draws(&r, &o);
        rig_end(&r);
        r.io.set0_va = T_SET0_VA;
        r.io.set0_cpu_buf = set0;
        r.io.set0_cap = sizeof set0;
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int rc = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (rc != 0) fprintf(stderr, "Item293 encode failed: %s\n", nvmtl_g2_runtime_last_error());
        CHECK(rc == 0 && r.m.submit_calls == 1 && r.res.draws_emitted == 1u &&
              !test_item285_native_buf_list_has(r.cap, nb_tex),
              "Item293: unused texture native buffer excluded while the G2 pass encodes natively");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
}

/* ---- Wave 19 / Item 294: capture-only bounded NVMTL_RENDER_G2_LOG VS/PS buffer-binding diagnostic ------------ */

typedef struct {
    int count;
    char buf[16384];
    char last[512];
} item294_log_capture;

static void item294_log_cb(const char *msg, void *ctx)
{
    item294_log_capture *lc = (item294_log_capture *)ctx;
    if (!lc || !msg) return;
    lc->count++;
    snprintf(lc->last, sizeof lc->last, "%s", msg);
    const size_t used = strlen(lc->buf);
    const size_t room = sizeof lc->buf - used - 1u;
    if (room > 0u) snprintf(lc->buf + used, room + 1u, "%s\n", msg);
}

static const char kItem294VsAir[] =
    "!air.vertex = !{!0}\n"
    "!0 = !{ptr @vs, !1, !2}\n"
    "!1 = !{!3}\n"
    "!2 = !{!4, !5}\n"
    "!3 = !{!\"air.position\"}\n"
    "!4 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, !\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 16, !\"air.arg_name\", !\"a\"}\n"
    "!5 = !{i32 1, !\"air.buffer\", !\"air.location_index\", i32 1, i32 1, !\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 16, !\"air.arg_name\", !\"b\", !\"air.arg_unused\"}\n";

static const char kItem294PsAir[] =
    "!air.fragment = !{!0}\n"
    "!0 = !{ptr @ps, !1, !2}\n"
    "!1 = !{!3}\n"
    "!2 = !{!4, !5, !6}\n"
    "!3 = !{!\"air.render_target\", i32 0, i32 0}\n"
    "!4 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, !\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 16, !\"air.arg_name\", !\"p\"}\n"
    "!5 = !{i32 1, !\"air.buffer\", !\"air.location_index\", i32 3, i32 1, !\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 16, !\"air.arg_name\", !\"q\"}\n"
    "!6 = !{i32 2, !\"air.buffer\", !\"air.location_index\", i32 2, i32 1, !\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 16, !\"air.arg_name\", !\"r\", !\"air.arg_unused\"}\n";

static const char kItem294VsAirNoArgs[] =
    "!air.vertex = !{!0}\n"
    "!0 = !{ptr @vs, !1}\n"
    "!1 = !{!2}\n"
    "!2 = !{!\"air.position\"}\n";

static const char kItem294PsAirMalformed[] =
    "!air.fragment = !{!0}\n"
    "!0 = !{ptr @ps, !1, !2}\n"
    "!1 = !{!3}\n"
    "!2 = !{!4, !5}\n"
    "!3 = !{!\"air.render_target\", i32 0, i32 0}\n"
    "!4 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, !\"air.read\"}\n"
    "!5 = !{i32 1, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, !\"air.read\"}\n";

static const char kItem294VsAirAmbiguousUnused[] =
    "!air.vertex = !{!0}\n"
    "!0 = !{ptr @vs, !1, !2}\n"
    "!1 = !{!3}\n"
    "!2 = !{!4}\n"
    "!3 = !{!\"air.position\"}\n"
    "!4 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, !\"air.read\", !\"air.arg_unused\", !\"air.arg_unused\"}\n";

static void test_item294_binding_capture_diag(void)
{
    g2_test_env env_log;
    g2_test_env_save(&env_log, NVMTL_G2_ENV_LOG);
    item294_log_capture lc;
    int ret = 0;

    /* 1. Live, unused, undeclared and missing declared slots with exact bounded fields; default-OFF gate;
     *    no raw GPU VA/pointer/object identity; read-only (no latch/native acquisition/compile/submit change). */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.with_vbo = 0;
        o.with_fbo = 0;
        o.vs_air_text = kItem294VsAir;
        o.ps_air_text = kItem294PsAir;
        rig_begin(&r, &o);
        void *nb_priv = (void *)(uintptr_t)0x77777781u;
        void *nb_extra = (void *)(uintptr_t)0x77777782u;
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 0u, T_VBO_VA, T_VBO_VA_A,
                                                   T_NATIVE_VB, 4096ull, 16ull, 16u);
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 1u, T_VBO_VA + 0x1000ull, T_VBO_VA_A + 0x1000ull,
                                                   nb_priv, 262144ull, 256ull, 16u);
        nvmtl_g2_runtime_capture_mark_private_mirror(r.cap, 0, 1u, NULL);
        nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, 0u, T_FBO_VA, T_FBO_VA_A,
                                                     T_NATIVE_FB, 512ull, 32ull);
        nvmtl_g2_runtime_capture_mark_managed_mirror(r.cap, 1, 0u, NULL);
        nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, 7u, T_FBO_VA + 0x1000ull, T_FBO_VA_A + 0x1000ull,
                                                     nb_extra, 4096ull, 0ull);
        rig_add_draws(&r, &o);
        rig_end(&r);
        const uint64_t mask0 = nvmtl_g2_runtime_capture_ineligible_mask(r.cap);
        const uint32_t nb0 = nvmtl_g2_runtime_capture_native_buf_count(r.cap);
        const int has_draws0 = nvmtl_g2_runtime_capture_has_draws(r.cap);

        unsetenv(NVMTL_G2_ENV_LOG);
        memset(&lc, 0, sizeof lc);
        nvmtl_g2_runtime_set_log_hook(item294_log_cb, &lc);
        ret = nvmtl_g2_runtime_capture_log_buffer_bindings(r.cap);
        CHECK(ret == 0 && lc.count == 0,
              "Item294: binding diagnostic emits nothing when NVMTL_RENDER_G2_LOG is unset (default OFF)");
        setenv(NVMTL_G2_ENV_LOG, "true", 1);
        ret = nvmtl_g2_runtime_capture_log_buffer_bindings(r.cap);
        CHECK(ret == 0 && lc.count == 0,
              "Item294: binding diagnostic requires exact NVMTL_RENDER_G2_LOG=1 (non-1 value fails closed)");
        setenv(NVMTL_G2_ENV_LOG, "1", 1);
        ret = nvmtl_g2_runtime_capture_log_buffer_bindings(r.cap);
        CHECK(ret == 6 && lc.count == 6,
              "Item294: binding diagnostic emits bounded lines for captured VS/PS slots");
        CHECK(strstr(lc.buf, "nvmtl-g2: bind stage=vs slot=0 metal_index=0 offset=16 size=4096 storage=shared state=live") != NULL,
              "Item294: live VS binding reports stage/shader_slot/metal_index/offset/size/storage/shared live");
        CHECK(strstr(lc.buf, "nvmtl-g2: bind stage=vs slot=1 metal_index=1 offset=256 size=262144 storage=private state=unused") != NULL,
              "Item294: unused declared VS slot (air.arg_unused) reports private storage and state=unused");
        CHECK(strstr(lc.buf, "nvmtl-g2: bind stage=ps slot=0 metal_index=0 offset=32 size=512 storage=managed state=live") != NULL,
              "Item294: live PS binding reports managed storage class");
        CHECK(strstr(lc.buf, "nvmtl-g2: bind stage=ps slot=1 metal_index=3 offset=0 size=0 storage=unbound state=missing") != NULL,
              "Item294: declared live PS slot without a bound buffer reports state=missing");
        CHECK(strstr(lc.buf, "nvmtl-g2: bind stage=ps slot=2 metal_index=2 offset=0 size=0 storage=unbound state=unused") != NULL,
              "Item294: unbound unused declared PS slot reports state=unused");
        CHECK(strstr(lc.buf, "nvmtl-g2: bind stage=ps slot=none metal_index=7 offset=0 size=4096 storage=shared state=undeclared") != NULL,
              "Item294: bound-but-undeclared PS slot reports slot=none/state=undeclared");
        CHECK(strstr(lc.buf, "0x") == NULL && strstr(lc.buf, "va=") == NULL &&
              strstr(lc.buf, "native_buf") == NULL && strstr(lc.buf, "ptr=") == NULL &&
              strstr(lc.buf, "@") == NULL,
              "Item294: binding diagnostic never prints raw GPU VA, pointer or object identity");
        char raw_va_dec[32];
        (void)snprintf(raw_va_dec, sizeof raw_va_dec, "%llu", (unsigned long long)T_VBO_VA);
        CHECK(strstr(lc.buf, raw_va_dec) == NULL &&
              strstr(lc.buf, "0xFFFF8000") == NULL && strstr(lc.buf, "77777781") == NULL,
              "Item294: captured VA/native pointer values never appear in the diagnostic");
        CHECK(nvmtl_g2_runtime_capture_ineligible_mask(r.cap) == mask0 &&
              nvmtl_g2_runtime_capture_native_buf_count(r.cap) == nb0 &&
              nvmtl_g2_runtime_capture_has_draws(r.cap) == has_draws0 &&
              r.mc.calls == 0 && r.m.submit_calls == 0,
              "Item294: binding diagnostic is read-only (no latch, native acquisition, compile or submit)");
        nvmtl_g2_runtime_set_log_hook(NULL, NULL);
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
    CHECK(nvmtl_g2_runtime_capture_log_buffer_bindings(NULL) == 0,
          "Item294: binding diagnostic fails closed on a NULL capture");

    /* 2. Missing stage metadata fails closed: bound slots report captured facts with state=unknown. */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.with_vbo = 0;
        o.with_fbo = 0;
        rig_begin(&r, &o);
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 0u, T_VBO_VA, T_VBO_VA_A,
                                                   T_NATIVE_VB, 64ull, 8ull, 16u);
        nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, 7u, T_FBO_VA, T_FBO_VA_A,
                                                     T_NATIVE_FB, 128ull, 4ull);
        nvmtl_g2_runtime_capture_mark_managed_mirror(r.cap, 1, 7u, NULL);
        rig_add_draws(&r, &o);
        rig_end(&r);
        setenv(NVMTL_G2_ENV_LOG, "1", 1);
        memset(&lc, 0, sizeof lc);
        nvmtl_g2_runtime_set_log_hook(item294_log_cb, &lc);
        ret = nvmtl_g2_runtime_capture_log_buffer_bindings(r.cap);
        nvmtl_g2_runtime_set_log_hook(NULL, NULL);
        CHECK(ret == 2 && lc.count == 2 &&
              strstr(lc.buf, "nvmtl-g2: bind stage=vs slot=unknown metal_index=0 offset=8 size=64 storage=shared state=unknown") != NULL &&
              strstr(lc.buf, "nvmtl-g2: bind stage=ps slot=unknown metal_index=7 offset=4 size=128 storage=managed state=unknown") != NULL,
              "Item294: missing AIR buffer metadata fails closed as state=unknown with captured binding facts");
        CHECK(strstr(lc.buf, "state=live") == NULL && strstr(lc.buf, "state=unused") == NULL &&
              strstr(lc.buf, "state=undeclared") == NULL && strstr(lc.buf, "state=missing") == NULL,
              "Item294: missing metadata never fabricates live/unused/undeclared/missing claims");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 3. Missing argument metadata list (stage node present, no args child) fails closed strictly; an
     *    unbound stage with unavailable metadata still emits one bounded unknown summary line. */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.with_vbo = 0;
        o.with_fbo = 0;
        o.vs_air_text = kItem294VsAirNoArgs;
        o.ps_air_text = "ps_air";
        rig_begin(&r, &o);
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 0u, T_VBO_VA, T_VBO_VA_A,
                                                   T_NATIVE_VB, 256ull, 64ull, 16u);
        rig_add_draws(&r, &o);
        rig_end(&r);
        setenv(NVMTL_G2_ENV_LOG, "1", 1);
        memset(&lc, 0, sizeof lc);
        nvmtl_g2_runtime_set_log_hook(item294_log_cb, &lc);
        ret = nvmtl_g2_runtime_capture_log_buffer_bindings(r.cap);
        nvmtl_g2_runtime_set_log_hook(NULL, NULL);
        CHECK(ret == 2 && lc.count == 2 &&
              strstr(lc.buf, "nvmtl-g2: bind stage=vs slot=unknown metal_index=0 offset=64 size=256 storage=shared state=unknown") != NULL &&
              strstr(lc.buf, "nvmtl-g2: bind stage=ps slot=unknown metal_index=none offset=0 size=0 storage=none state=unknown") != NULL,
              "Item294: missing argument metadata list fails closed as unknown with bounded unbound summary");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 4. Malformed metadata (duplicate Metal binding) fails closed as state=unknown, never live/undeclared. */
    {
        nvmtl_air_nir_gfx_buffer_usage bu;
        char perr[128] = {0};
        CHECK(nvmtl_air_nir_parse_graphics_buffer_usage(kItem294PsAirMalformed, NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                                        &bu, perr, sizeof perr) == 0,
              "Item294: malformed PS buffer metadata is rejected by the loader parser");
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.with_vbo = 0;
        o.with_fbo = 0;
        o.vs_air_text = "vs_air";
        o.ps_air_text = kItem294PsAirMalformed;
        rig_begin(&r, &o);
        nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, 0u, T_FBO_VA, T_FBO_VA_A,
                                                     T_NATIVE_FB, 256ull, 8ull);
        rig_add_draws(&r, &o);
        rig_end(&r);
        setenv(NVMTL_G2_ENV_LOG, "1", 1);
        memset(&lc, 0, sizeof lc);
        nvmtl_g2_runtime_set_log_hook(item294_log_cb, &lc);
        ret = nvmtl_g2_runtime_capture_log_buffer_bindings(r.cap);
        nvmtl_g2_runtime_set_log_hook(NULL, NULL);
        CHECK(ret == 2 && lc.count == 2 &&
              strstr(lc.buf, "nvmtl-g2: bind stage=vs slot=unknown metal_index=none offset=0 size=0 storage=none state=unknown") != NULL &&
              strstr(lc.buf, "nvmtl-g2: bind stage=ps slot=unknown metal_index=0 offset=8 size=256 storage=shared state=unknown") != NULL,
              "Item294: malformed AIR buffer metadata fails closed as state=unknown");
        CHECK(strstr(lc.buf, "state=live") == NULL && strstr(lc.buf, "state=unused") == NULL &&
              strstr(lc.buf, "state=undeclared") == NULL,
              "Item294: malformed metadata never reports live/unused/undeclared slots");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 5. Ambiguous arg_unused metadata stays fail-closed live (never silently downgraded to unused). */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.with_vbo = 0;
        o.with_fbo = 0;
        o.vs_air_text = kItem294VsAirAmbiguousUnused;
        o.ps_air_text = "ps_air";
        rig_begin(&r, &o);
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 0u, T_VBO_VA, T_VBO_VA_A,
                                                   T_NATIVE_VB, 128ull, 0ull, 16u);
        rig_add_draws(&r, &o);
        rig_end(&r);
        setenv(NVMTL_G2_ENV_LOG, "1", 1);
        memset(&lc, 0, sizeof lc);
        nvmtl_g2_runtime_set_log_hook(item294_log_cb, &lc);
        ret = nvmtl_g2_runtime_capture_log_buffer_bindings(r.cap);
        nvmtl_g2_runtime_set_log_hook(NULL, NULL);
        CHECK(ret == 2 && lc.count == 2 &&
              strstr(lc.buf, "nvmtl-g2: bind stage=vs slot=0 metal_index=0 offset=0 size=128 storage=shared state=live") != NULL &&
              strstr(lc.buf, "state=unused") == NULL,
              "Item294: ambiguous arg_unused metadata fails closed as live, never unused");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 6. Bounded cardinality: all 32 slots per stage emit exactly 64 lines; varying bindings truncate at 64. */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.with_vbo = 0;
        o.with_fbo = 0;
        o.vs_air_text = kItem294VsAir;
        o.ps_air_text = kItem294PsAir;
        rig_begin(&r, &o);
        for (uint32_t s = 0u; s < 32u; s++) {
            nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, s, 0ull, 0ull, NULL,
                                                       100ull + (uint64_t)s, (uint64_t)s, 16u);
            nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, s, 0ull, 0ull, NULL,
                                                         200ull + (uint64_t)s, (uint64_t)s);
        }
        rig_add_draws(&r, &o);
        rig_end(&r);
        setenv(NVMTL_G2_ENV_LOG, "1", 1);
        memset(&lc, 0, sizeof lc);
        nvmtl_g2_runtime_set_log_hook(item294_log_cb, &lc);
        ret = nvmtl_g2_runtime_capture_log_buffer_bindings(r.cap);
        nvmtl_g2_runtime_set_log_hook(NULL, NULL);
        CHECK(ret == 64 && lc.count == 64 && strstr(lc.buf, "bind truncated") == NULL,
              "Item294: binding diagnostic is bounded to 64 lines for all 32 VS+PS slots");
        CHECK(strstr(lc.buf, "nvmtl-g2: bind stage=vs slot=none metal_index=31 offset=31 size=131 storage=shared state=undeclared") != NULL &&
              strstr(lc.buf, "nvmtl-g2: bind stage=ps slot=none metal_index=31 offset=31 size=231 storage=shared state=undeclared") != NULL,
              "Item294: bounded output includes all undeclared Metal slots with exact captured offset/size");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.with_vbo = 0;
        o.with_fbo = 0;
        o.vs_air_text = kItem294VsAir;
        o.ps_air_text = kItem294PsAir;
        rig_begin(&r, &o);
        for (uint32_t s = 0u; s < 32u; s++) {
            nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, s, 0ull, 0ull, NULL,
                                                       100ull + (uint64_t)s, (uint64_t)s, 16u);
            nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, s, 0ull, 0ull, NULL,
                                                         200ull + (uint64_t)s, (uint64_t)s);
        }
        rig_add_draws(&r, &o);
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 0u, 0ull, 0ull, NULL, 9999ull, 0ull, 16u);
        nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, 0u, 0ull, 0ull, NULL, 8888ull, 0ull);
        rig_add_draws(&r, &o);
        rig_end(&r);
        setenv(NVMTL_G2_ENV_LOG, "1", 1);
        memset(&lc, 0, sizeof lc);
        nvmtl_g2_runtime_set_log_hook(item294_log_cb, &lc);
        ret = nvmtl_g2_runtime_capture_log_buffer_bindings(r.cap);
        nvmtl_g2_runtime_set_log_hook(NULL, NULL);
        CHECK(ret == 65 && lc.count == 65 && strstr(lc.buf, "nvmtl-g2: bind truncated max=64") != NULL,
              "Item294: varying bindings beyond 64 unique lines emit one bounded truncation summary");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 6b. Explicit captured storage class (bind-time ObjC capture) reports the real Metal storage mode
     *     even when the Private/Managed mirror gate flags are unset; diagnostic metadata only. */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.with_vbo = 0;
        o.with_fbo = 0;
        o.vs_air_text = kItem294VsAir;
        o.ps_air_text = kItem294PsAir;
        rig_begin(&r, &o);
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 0u, T_VBO_VA, T_VBO_VA_A,
                                                   T_NATIVE_VB, 4096ull, 16ull, 16u);
        nvmtl_g2_runtime_capture_mark_buffer_storage(r.cap, 0, 0u, NVMTL_G2_BUF_STORAGE_MANAGED);
        nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, 0u, T_FBO_VA, T_FBO_VA_A,
                                                     T_NATIVE_FB, 512ull, 32ull);
        nvmtl_g2_runtime_capture_mark_buffer_storage(r.cap, 1, 0u, NVMTL_G2_BUF_STORAGE_PRIVATE);
        nvmtl_g2_runtime_capture_mark_buffer_storage(r.cap, 0, 5u, NVMTL_G2_BUF_STORAGE_PRIVATE);
        rig_add_draws(&r, &o);
        rig_end(&r);
        setenv(NVMTL_G2_ENV_LOG, "1", 1);
        memset(&lc, 0, sizeof lc);
        nvmtl_g2_runtime_set_log_hook(item294_log_cb, &lc);
        ret = nvmtl_g2_runtime_capture_log_buffer_bindings(r.cap);
        nvmtl_g2_runtime_set_log_hook(NULL, NULL);
        CHECK(ret == 5 && lc.count == 5 &&
              strstr(lc.buf, "nvmtl-g2: bind stage=vs slot=0 metal_index=0 offset=16 size=4096 storage=managed state=live") != NULL &&
              strstr(lc.buf, "nvmtl-g2: bind stage=ps slot=0 metal_index=0 offset=32 size=512 storage=private state=live") != NULL,
              "Item294: captured storage class reports managed/private without mirror gate flags");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 7. No-draw captures use the encoder-level captured bindings and still fail closed on metadata. */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.with_vbo = 0;
        o.with_fbo = 0;
        o.vs_air_text = kItem294VsAir;
        o.ps_air_text = "ps_air";
        rig_begin(&r, &o);
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 0u, T_VBO_VA, T_VBO_VA_A,
                                                   T_NATIVE_VB, 1024ull, 48ull, 16u);
        rig_end(&r);
        setenv(NVMTL_G2_ENV_LOG, "1", 1);
        memset(&lc, 0, sizeof lc);
        nvmtl_g2_runtime_set_log_hook(item294_log_cb, &lc);
        ret = nvmtl_g2_runtime_capture_log_buffer_bindings(r.cap);
        nvmtl_g2_runtime_set_log_hook(NULL, NULL);
        CHECK(ret == 3 && lc.count == 3 &&
              strstr(lc.buf, "nvmtl-g2: bind stage=vs slot=0 metal_index=0 offset=48 size=1024 storage=shared state=live") != NULL &&
              strstr(lc.buf, "nvmtl-g2: bind stage=vs slot=1 metal_index=1 offset=0 size=0 storage=unbound state=unused") != NULL &&
              strstr(lc.buf, "nvmtl-g2: bind stage=ps slot=unknown metal_index=none offset=0 size=0 storage=none state=unknown") != NULL,
              "Item294: no-draw capture reports encoder-level bindings and fails closed on missing PS metadata");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    g2_test_env_restore(&env_log);
}

/* ---- Wave 19 / Item 295: bounded indexed-draw IBO binding capture rows (offline) ----------------------------- */

static nvmtl_g2_runtime_capture *item295_make_capture(void)
{
    nvmtl_g2_runtime_capture *cap = nvmtl_g2_runtime_capture_create();
    if (!cap) return NULL;
    nvmtl_g2_runtime_pipeline pd;
    memset(&pd, 0, sizeof pd);
    pd.color_attachment_count = 1u;
    pd.sample_count = 1u;
    pd.color_pixel_format[0] = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    pd.color_write_mask[0] = 0xFu;
    nvmtl_g2_runtime_capture_set_pipeline(cap, &pd, kItem294VsAir, kItem294PsAir);
    return cap;
}

static void item295_add_indexed_draw(nvmtl_g2_runtime_capture *cap, uint64_t offset, uint64_t size,
                                     uint32_t storage_class, int indirect, int flag_managed, int flag_private)
{
    nvmtl_g2_runtime_draw_desc dd;
    memset(&dd, 0, sizeof dd);
    dd.mtl_prim_type = NVMTL_G2_MTL_PRIM_TRIANGLE;
    dd.mtl_index_type = NVMTL_G2_MTL_INDEX_UINT32;
    dd.indexed = 1;
    dd.indirect = indirect;
    dd.index_count = 6u;
    dd.instance_count = 1u;
    if (!indirect) {
        dd.ibo_offset = offset;
        dd.ibo_buf_size = size;
        dd.ibo_storage_class = (uint8_t)storage_class;
        dd.ibo_is_managed = flag_managed;
        dd.ibo_is_private = flag_private;
    }
    nvmtl_g2_runtime_capture_record_draw(cap, &dd);
}

static void test_item295_index_buffer_binding_diag(void)
{
    g2_test_env env_log;
    g2_test_env_save(&env_log, NVMTL_G2_ENV_LOG);
    unsetenv(NVMTL_G2_ENV_LOG);
    item294_log_capture lc;
    int ret = 0;

    /* 1. Indexed draw from the real capture path: the IBO row reports captured offset/size and the
     *    unconditional Metal storage class while the VS/PS rows stay unchanged; default-OFF gate and
     *    read-only behaviour are preserved. */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.with_vbo = 0;
        o.with_fbo = 0;
        o.vs_air_text = kItem294VsAir;
        o.ps_air_text = kItem294PsAir;
        o.indexed_mode = 2;
        o.index_count = 6u;
        o.ibo_offset = 4ull;
        o.ibo_buf_size = 1024ull;
        o.ibo_storage = NVMTL_G2_BUF_STORAGE_MANAGED;
        rig_begin(&r, &o);
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 0u, T_VBO_VA, T_VBO_VA_A,
                                                   T_NATIVE_VB, 4096ull, 16ull, 16u);
        nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, 0u, T_FBO_VA, T_FBO_VA_A,
                                                     T_NATIVE_FB, 512ull, 32ull);
        rig_add_draws(&r, &o);
        rig_end(&r);
        const uint64_t mask0 = nvmtl_g2_runtime_capture_ineligible_mask(r.cap);
        const uint32_t nb0 = nvmtl_g2_runtime_capture_native_buf_count(r.cap);
        const int holds0 = nvmtl_g2_runtime_capture_has_draws(r.cap);

        unsetenv(NVMTL_G2_ENV_LOG);
        memset(&lc, 0, sizeof lc);
        nvmtl_g2_runtime_set_log_hook(item294_log_cb, &lc);
        ret = nvmtl_g2_runtime_capture_log_buffer_bindings(r.cap);
        CHECK(ret == 0 && lc.count == 0,
              "Item295: indexed IBO binding diagnostic emits nothing when NVMTL_RENDER_G2_LOG is unset");
        setenv(NVMTL_G2_ENV_LOG, "true", 1);
        ret = nvmtl_g2_runtime_capture_log_buffer_bindings(r.cap);
        CHECK(ret == 0 && lc.count == 0,
              "Item295: indexed IBO binding diagnostic requires exact NVMTL_RENDER_G2_LOG=1");
        setenv(NVMTL_G2_ENV_LOG, "1", 1);
        ret = nvmtl_g2_runtime_capture_log_buffer_bindings(r.cap);
        if (ret != 6 || lc.count != 6)
            fprintf(stderr, "Item295 indexed diag lines (%d):\n%s\n", lc.count, lc.buf);
        CHECK(ret == 6 && lc.count == 6,
              "Item295: indexed draw emits the existing five VS/PS rows plus one bounded IBO row");
        CHECK(strstr(lc.buf, "nvmtl-g2: bind stage=ibo offset=4 size=1024 storage=managed state=indexed") != NULL,
              "Item295: IBO row reports captured offset/size and unconditional managed storage class");
        CHECK(strstr(lc.buf, "nvmtl-g2: bind stage=vs slot=0 metal_index=0 offset=16 size=4096 storage=shared state=live") != NULL &&
              strstr(lc.buf, "nvmtl-g2: bind stage=ps slot=0 metal_index=0 offset=32 size=512 storage=shared state=live") != NULL,
              "Item295: VS/PS binding rows are unchanged by the additive IBO row");
        char raw_va_dec[32];
        (void)snprintf(raw_va_dec, sizeof raw_va_dec, "%llu", (unsigned long long)T_IBO_VA);
        CHECK(strstr(lc.buf, "0x") == NULL && strstr(lc.buf, "va=") == NULL &&
              strstr(lc.buf, "ptr=") == NULL && strstr(lc.buf, "native_buf") == NULL &&
              strstr(lc.buf, raw_va_dec) == NULL && strstr(lc.buf, "33333333") == NULL,
              "Item295: IBO row never prints raw GPU VA, native pointer or object identity");
        CHECK(nvmtl_g2_runtime_capture_ineligible_mask(r.cap) == mask0 &&
              nvmtl_g2_runtime_capture_native_buf_count(r.cap) == nb0 &&
              nvmtl_g2_runtime_capture_has_draws(r.cap) == holds0 &&
              r.mc.calls == 0 && r.m.submit_calls == 0,
              "Item295: IBO binding diagnostic is read-only (no latch, native acquisition, compile or submit)");
        nvmtl_g2_runtime_set_log_hook(NULL, NULL);
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 2. Explicit storage classes (private/shared/unknown) and flag fallback; indirect/un-captured IBO
     *    fails closed as state=unknown with storage=none; no fabricated shared class. */
    {
        unsetenv(NVMTL_G2_ENV_LOG);
        nvmtl_g2_runtime_capture *cap = item295_make_capture();
        CHECK(cap != NULL, "Item295: capture allocation");
        if (cap) {
            item295_add_indexed_draw(cap, 16ull, 262144ull, NVMTL_G2_BUF_STORAGE_PRIVATE, 0, 0, 0);
            item295_add_indexed_draw(cap, 0ull, 256ull, NVMTL_G2_BUF_STORAGE_SHARED, 0, 0, 0);
            item295_add_indexed_draw(cap, 4ull, 1024ull, NVMTL_G2_BUF_STORAGE_UNKNOWN, 0, 0, 0);
            item295_add_indexed_draw(cap, 8ull, 2048ull, NVMTL_G2_BUF_STORAGE_UNKNOWN, 0, 1, 0);
            item295_add_indexed_draw(cap, 0ull, 0ull, NVMTL_G2_BUF_STORAGE_UNKNOWN, 1, 0, 0);
            nvmtl_g2_runtime_capture_end(cap);
            setenv(NVMTL_G2_ENV_LOG, "1", 1);
            memset(&lc, 0, sizeof lc);
            nvmtl_g2_runtime_set_log_hook(item294_log_cb, &lc);
            ret = nvmtl_g2_runtime_capture_log_buffer_bindings(cap);
            nvmtl_g2_runtime_set_log_hook(NULL, NULL);
            if (ret != 10 || lc.count != 10)
                fprintf(stderr, "Item295 storage diag lines (%d ret %d):\n%s\n", lc.count, ret, lc.buf);
            CHECK(ret == 10 && lc.count == 10,
                  "Item295: five indexed draws emit five deduped VS/PS rows plus five IBO rows");
            CHECK(strstr(lc.buf, "nvmtl-g2: bind stage=ibo offset=16 size=262144 storage=private state=indexed") != NULL &&
                  strstr(lc.buf, "nvmtl-g2: bind stage=ibo offset=0 size=256 storage=shared state=indexed") != NULL,
                  "Item295: explicit private and shared IBO storage classes are reported exactly");
            CHECK(strstr(lc.buf, "nvmtl-g2: bind stage=ibo offset=4 size=1024 storage=unknown state=indexed") != NULL,
                  "Item295: unset/unknown IBO storage class is reported as unknown, never fabricated shared");
            CHECK(strstr(lc.buf, "nvmtl-g2: bind stage=ibo offset=8 size=2048 storage=managed state=indexed") != NULL,
                  "Item295: legacy managed flag falls back to storage=managed when no explicit class was captured");
            CHECK(strstr(lc.buf, "nvmtl-g2: bind stage=ibo offset=0 size=0 storage=none state=unknown") != NULL,
                  "Item295: indexed draw without captured IBO facts fails closed as state=unknown storage=none");
            CHECK(strstr(lc.buf, "stage=ibo offset=0 size=0 storage=none state=unknown") != NULL &&
                  strstr(lc.buf, "storage=none state=indexed") == NULL,
                  "Item295: un-captured IBO never reports state=indexed");
            nvmtl_g2_runtime_capture_destroy(cap);
        }
    }

    /* 3. IBO rows share the global 64-line bound and emit one truncation summary. */
    {
        unsetenv(NVMTL_G2_ENV_LOG);
        nvmtl_g2_runtime_capture *cap = item295_make_capture();
        CHECK(cap != NULL, "Item295: bounded capture allocation");
        if (cap) {
            for (uint32_t d = 0u; d < 70u; d++)
                item295_add_indexed_draw(cap, (uint64_t)d * 16ull, 1024ull,
                                         NVMTL_G2_BUF_STORAGE_SHARED, 0, 0, 0);
            nvmtl_g2_runtime_capture_end(cap);
            setenv(NVMTL_G2_ENV_LOG, "1", 1);
            memset(&lc, 0, sizeof lc);
            nvmtl_g2_runtime_set_log_hook(item294_log_cb, &lc);
            ret = nvmtl_g2_runtime_capture_log_buffer_bindings(cap);
            nvmtl_g2_runtime_set_log_hook(NULL, NULL);
            CHECK(ret == 65 && lc.count == 65 &&
                  strstr(lc.buf, "nvmtl-g2: bind truncated max=64") != NULL,
                  "Item295: IBO rows share the global 64-line bound with one truncation summary");
            nvmtl_g2_runtime_capture_destroy(cap);
        }
    }

    g2_test_env_restore(&env_log);
}

/* ---- Wave 19 / Item 296: SceneKit commonprofile-shaped binding diagnostic model (offline) ------------------- */

/* Minimal synthetic AIR whose argument metadata mirrors the retained SceneKit commonprofile shape:
 * VS declares three dense buffer slots (metal 0/1/2, slot 2 explicit !"air.arg_unused") plus two
 * air.vertex_input arguments and one unused air.vertex_id; PS declares six dense buffer slots
 * (metal 0..5, dense slots 1/2/4/5 unused = 0x36, live 0 and 3) plus three unused texture arguments.
 * This pins the diagnostic rows and parser metadata against the actual SceneKit 1x shape without
 * copying retained AIR or enabling any native path. */
static const char kItem296ScnVsAir[] =
    "!air.vertex = !{!0}\n"
    "!0 = !{ptr @scn_vert, !1, !2}\n"
    "!1 = !{!3}\n"
    "!2 = !{!10, !11, !12, !13, !14, !15}\n"
    "!3 = !{!\"air.position\", !\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"fragmentPosition\"}\n"
    "!10 = !{i32 0, !\"air.vertex_input\", !\"air.location_index\", i32 0, i32 1, !\"air.arg_type_name\", !\"float3\", !\"air.arg_name\", !\"position\"}\n"
    "!11 = !{i32 1, !\"air.vertex_input\", !\"air.location_index\", i32 1, i32 1, !\"air.arg_type_name\", !\"float3\", !\"air.arg_name\", !\"normal\"}\n"
    "!12 = !{i32 2, !\"air.vertex_id\", !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"scn_vertexID\", !\"air.arg_unused\"}\n"
    "!13 = !{i32 3, !\"air.buffer\", !\"air.buffer_size\", i32 704, !\"air.location_index\", i32 0, i32 1, !\"air.read\", !\"air.address_space\", i32 2, !\"air.arg_type_size\", i32 704, !\"air.arg_name\", !\"scn_frame\"}\n"
    "!14 = !{i32 4, !\"air.buffer\", !\"air.buffer_size\", i32 64, !\"air.location_index\", i32 1, i32 1, !\"air.read\", !\"air.address_space\", i32 2, !\"air.arg_type_size\", i32 64, !\"air.arg_name\", !\"scn_node\"}\n"
    "!15 = !{i32 5, !\"air.buffer\", !\"air.buffer_size\", i32 256, !\"air.location_index\", i32 2, i32 1, !\"air.read\", !\"air.address_space\", i32 2, !\"air.arg_type_size\", i32 256, !\"air.arg_name\", !\"scn_commonprofile\", !\"air.arg_unused\"}\n";

static const char kItem296ScnPsAir[] =
    "!air.fragment = !{!0}\n"
    "!0 = !{ptr @scn_frag, !1, !2}\n"
    "!1 = !{!3}\n"
    "!2 = !{!10, !11, !12, !13, !14, !15, !16, !17, !18, !19, !20, !21}\n"
    "!3 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"color\"}\n"
    "!10 = !{i32 0, !\"air.position\", !\"air.center\", !\"air.no_perspective\", !\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"fragmentPosition\"}\n"
    "!11 = !{i32 1, !\"air.fragment_input\", !\"generated(8positionDv3_f)\", !\"air.center\", !\"air.perspective\", !\"air.arg_type_name\", !\"float3\", !\"air.arg_name\", !\"position\"}\n"
    "!12 = !{i32 2, !\"air.fragment_input\", !\"generated(6normalDv3_f)\", !\"air.center\", !\"air.perspective\", !\"air.arg_type_name\", !\"float3\", !\"air.arg_name\", !\"normal\"}\n"
    "!13 = !{i32 3, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, !\"air.read\", !\"air.address_space\", i32 2, !\"air.arg_type_size\", i32 256, !\"air.arg_name\", !\"scn_commonprofile\"}\n"
    "!14 = !{i32 4, !\"air.buffer\", !\"air.location_index\", i32 1, i32 1, !\"air.read\", !\"air.address_space\", i32 2, !\"air.arg_type_size\", i32 704, !\"air.arg_name\", !\"scn_frame\", !\"air.arg_unused\"}\n"
    "!15 = !{i32 5, !\"air.buffer\", !\"air.location_index\", i32 2, i32 1, !\"air.read\", !\"air.address_space\", i32 2, !\"air.arg_type_size\", i32 64, !\"air.arg_name\", !\"scn_node\", !\"air.arg_unused\"}\n"
    "!16 = !{i32 6, !\"air.buffer\", !\"air.location_index\", i32 3, i32 1, !\"air.read\", !\"air.address_space\", i32 2, !\"air.arg_type_size\", i32 256, !\"air.arg_name\", !\"scn_lights\"}\n"
    "!17 = !{i32 7, !\"air.buffer\", !\"air.location_index\", i32 4, i32 1, !\"air.read\", !\"air.address_space\", i32 2, !\"air.arg_type_size\", i32 16, !\"air.arg_name\", !\"u_shadowKernel\", !\"air.arg_unused\"}\n"
    "!18 = !{i32 8, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texture2d_array<float, sample>\", !\"air.arg_name\", !\"u_areaLightBakedDataTexture\", !\"air.arg_unused\"}\n"
    "!19 = !{i32 9, !\"air.texture\", !\"air.location_index\", i32 1, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texture2d_array<half, sample>\", !\"air.arg_name\", !\"u_reflectionProbeTexture\", !\"air.arg_unused\"}\n"
    "!20 = !{i32 10, !\"air.texture\", !\"air.location_index\", i32 2, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texture3d<ushort, sample>\", !\"air.arg_name\", !\"u_clusterTexture\", !\"air.arg_unused\"}\n"
    "!21 = !{i32 11, !\"air.buffer\", !\"air.location_index\", i32 5, i32 1, !\"air.read\", !\"air.address_space\", i32 2, !\"air.arg_type_size\", i32 1, !\"air.arg_name\", !\"u_lightIndicesBuffer\", !\"air.arg_unused\"}\n";

static void test_item296_scenekit_binding_diag_model(void)
{
    g2_test_env env_log;
    g2_test_env_save(&env_log, NVMTL_G2_ENV_LOG);
    unsetenv(NVMTL_G2_ENV_LOG);
    item294_log_capture lc;
    int ret = 0;

    /* SceneKit-shaped 1x pass: 3 indexed draws, VS live 0/1 + bound extra Metal slot 18, PS live 0/3
     * (slot 3 the 262144 Private binding) and four unbound unused declared PS slots, Managed IBO
     * (8712 bytes, 16-byte aligned offsets). Rows must be complete, exact and under the 64-line bound. */
    {
        test_rig r;
        scene_opts o;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.with_vbo = 0;
        o.with_fbo = 0;
        o.vs_air_text = kItem296ScnVsAir;
        o.ps_air_text = kItem296ScnPsAir;
        o.indexed_mode = 2;
        o.draw_count = 3;
        o.index_count = 6u;
        o.ibo_offset = 16ull;
        o.ibo_buf_size = 8712ull;
        o.ibo_storage = NVMTL_G2_BUF_STORAGE_MANAGED;
        rig_begin(&r, &o);
        void *nb_v1 = (void *)(uintptr_t)0x77777791u;
        void *nb_v18 = (void *)(uintptr_t)0x77777792u;
        void *nb_priv = (void *)(uintptr_t)0x77777793u;
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 0u, T_VBO_VA, T_VBO_VA_A,
                                                   T_NATIVE_VB, 39200ull, 0ull, 32u);
        nvmtl_g2_runtime_capture_mark_buffer_storage(r.cap, 0, 0u, NVMTL_G2_BUF_STORAGE_MANAGED);
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 1u, T_VBO_VA + 0x100000ull, T_VBO_VA_A + 0x100000ull,
                                                   nb_v1, 13824ull, 0ull, 32u);
        nvmtl_g2_runtime_capture_mark_buffer_storage(r.cap, 0, 1u, NVMTL_G2_BUF_STORAGE_MANAGED);
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 18u, T_VBO_VA + 0x200000ull, T_VBO_VA_A + 0x200000ull,
                                                   nb_v18, 37632ull, 256ull, 32u);
        nvmtl_g2_runtime_capture_mark_buffer_storage(r.cap, 0, 18u, NVMTL_G2_BUF_STORAGE_MANAGED);
        nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, 0u, T_FBO_VA, T_FBO_VA_A,
                                                     T_NATIVE_FB, 256ull, 0ull);
        nvmtl_g2_runtime_capture_mark_buffer_storage(r.cap, 1, 0u, NVMTL_G2_BUF_STORAGE_SHARED);
        nvmtl_g2_runtime_capture_set_fragment_buffer(r.cap, 3u, T_FBO_VA + 0x100000ull, T_FBO_VA_A + 0x100000ull,
                                                     nb_priv, 262144ull, 0ull);
        nvmtl_g2_runtime_capture_mark_buffer_storage(r.cap, 1, 3u, NVMTL_G2_BUF_STORAGE_PRIVATE);
        nvmtl_g2_runtime_capture_mark_private_mirror(r.cap, 1, 3u, NULL);
        rig_add_draws(&r, &o);
        rig_end(&r);
        const uint64_t mask0 = nvmtl_g2_runtime_capture_ineligible_mask(r.cap);
        const uint32_t nb0 = nvmtl_g2_runtime_capture_native_buf_count(r.cap);

        memset(&lc, 0, sizeof lc);
        nvmtl_g2_runtime_set_log_hook(item294_log_cb, &lc);
        ret = nvmtl_g2_runtime_capture_log_buffer_bindings(r.cap);
        CHECK(ret == 0 && lc.count == 0,
              "Item296: SceneKit-shaped pass emits no binding rows when NVMTL_RENDER_G2_LOG is unset");
        setenv(NVMTL_G2_ENV_LOG, "1", 1);
        ret = nvmtl_g2_runtime_capture_log_buffer_bindings(r.cap);
        if (ret != 13 || lc.count != 13)
            fprintf(stderr, "Item296 SceneKit diag lines (%d ret %d):\n%s\n", lc.count, ret, lc.buf);
        CHECK(ret == 13 && lc.count == 13,
              "Item296: SceneKit-shaped pass emits complete VS/PS/IBO rows within the 64-line bound");
        CHECK(strstr(lc.buf, "nvmtl-g2: bind stage=vs slot=0 metal_index=0 offset=0 size=39200 storage=managed state=live") != NULL &&
              strstr(lc.buf, "nvmtl-g2: bind stage=vs slot=1 metal_index=1 offset=0 size=13824 storage=managed state=live") != NULL,
              "Item296: SceneKit live VS slots 0/1 report exact captured offset/size/storage");
        CHECK(strstr(lc.buf, "nvmtl-g2: bind stage=vs slot=2 metal_index=2 offset=0 size=0 storage=unbound state=unused") != NULL,
              "Item296: SceneKit VS dense slot 2 (!air.arg_unused) is reported as unbound unused");
        CHECK(strstr(lc.buf, "nvmtl-g2: bind stage=vs slot=none metal_index=18 offset=256 size=37632 storage=managed state=undeclared") != NULL,
              "Item296: extra bound VS slot 18 is reported as undeclared with exact offset/size/storage");
        CHECK(strstr(lc.buf, "nvmtl-g2: bind stage=ps slot=0 metal_index=0 offset=0 size=256 storage=shared state=live") != NULL &&
              strstr(lc.buf, "nvmtl-g2: bind stage=ps slot=3 metal_index=3 offset=0 size=262144 storage=private state=live") != NULL,
              "Item296: SceneKit live PS slots 0/3 report exact facts and identify the private 262144 binding");
        CHECK(strstr(lc.buf, "nvmtl-g2: bind stage=ps slot=1 metal_index=1 offset=0 size=0 storage=unbound state=unused") != NULL &&
              strstr(lc.buf, "nvmtl-g2: bind stage=ps slot=5 metal_index=5 offset=0 size=0 storage=unbound state=unused") != NULL,
              "Item296: unbound SceneKit PS unused slots 1/2/4/5 stay distinct as unused");
        CHECK(strstr(lc.buf, "nvmtl-g2: bind stage=ibo offset=16 size=8712 storage=managed state=indexed") != NULL &&
              strstr(lc.buf, "nvmtl-g2: bind stage=ibo offset=32 size=8712 storage=managed state=indexed") != NULL &&
              strstr(lc.buf, "nvmtl-g2: bind stage=ibo offset=48 size=8712 storage=managed state=indexed") != NULL,
              "Item296: every indexed SceneKit draw reports its Managed IBO offset/size/storage");
        CHECK(strstr(lc.buf, "slot=unknown") == NULL &&
              strstr(lc.buf, "storage=unknown") == NULL &&
              strstr(lc.buf, "bind truncated") == NULL,
              "Item296: SceneKit-shaped rows are complete (no unknown slot/storage and no truncation)");
        CHECK(strstr(lc.buf, "0x") == NULL && strstr(lc.buf, "va=") == NULL &&
              strstr(lc.buf, "ptr=") == NULL && strstr(lc.buf, "native_buf") == NULL &&
              strstr(lc.buf, "33333333") == NULL,
              "Item296: SceneKit-shaped diagnostic rows never print raw GPU VA, native pointer or object identity");
        CHECK(nvmtl_g2_runtime_capture_ineligible_mask(r.cap) == mask0 &&
              nvmtl_g2_runtime_capture_native_buf_count(r.cap) == nb0 &&
              r.mc.calls == 0 && r.m.submit_calls == 0,
              "Item296: SceneKit-shaped binding diagnostic is read-only (no latch, compile or submit)");
        nvmtl_g2_runtime_set_log_hook(NULL, NULL);
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    g2_test_env_restore(&env_log);
}


/* ---- Wave 19 / Item 298: CPU-only synthetic SceneKit 1x cases 1B-1E (offline, synthetic values) ------------ */

/* Every numeric size/offset/storage value in this block is a synthetic SceneKit-shaped model value and is
 * not a live-scene measurement: the sizes follow the Item 287/296 commonprofile fixtures and the offsets
 * follow the Item 275 §6 probe plan. No Metal/GPU call, no live offset/size/storage or pixel claim here. */

#define ITEM298_SCN_VS0_SIZE   39200ull
#define ITEM298_SCN_VS1_SIZE   13824ull
#define ITEM298_SCN_VS18_SIZE  37632ull
#define ITEM298_SCN_PS0_SIZE   256ull
#define ITEM298_SCN_PS3_SIZE   262144ull
#define ITEM298_SCN_IBO_SIZE   8712ull

#define ITEM298_VS1_BASE       (T_VBO_VA + 0x100000ull)
#define ITEM298_VS1_BASE_A     (T_VBO_VA_A + 0x100000ull)
#define ITEM298_VS18_BASE      (T_VBO_VA + 0x200000ull)
#define ITEM298_VS18_BASE_A    (T_VBO_VA_A + 0x200000ull)
#define ITEM298_PS3_BASE       (T_FBO_VA + 0x100000ull)
#define ITEM298_PS3_BASE_A     (T_FBO_VA_A + 0x100000ull)

#define ITEM298_NB_VS0         ((void *)(uintptr_t)0x77770101u)
#define ITEM298_NB_VS1         ((void *)(uintptr_t)0x77770102u)
#define ITEM298_NB_VS18        ((void *)(uintptr_t)0x77770103u)
#define ITEM298_NB_PS0         ((void *)(uintptr_t)0x77770104u)
#define ITEM298_NB_PS3         ((void *)(uintptr_t)0x77770105u)

/* Mock compiled shader metadata matching kItem296ScnVsAir/kItem296ScnPsAir: VS 3 buffers metal 0/1/2 with
 * dense slot 2 unused (0x4); PS 6 buffers metal 0..5 with dense slots 1/2/4/5 unused (0x36). */
static void item298_mc_scenekit(test_rig *r)
{
    r->mc.force_vs_nbuffers = 3;
    r->mc.force_vs_binding_map = 1;
    r->mc.force_vs_bindings[0] = 0u;
    r->mc.force_vs_bindings[1] = 1u;
    r->mc.force_vs_bindings[2] = 2u;
    r->mc.force_vs_unused_mask = 0x4u;
    r->mc.force_ps_nbuffers = 6;
    r->mc.force_ps_binding_map = 1;
    for (uint32_t i = 0u; i < 6u; i++) r->mc.force_ps_bindings[i] = i;
    r->mc.force_ps_unused_mask = 0x36u;
    r->mc.force_ps_textures = 0;
}

static void item298_scenekit_begin_msaa(test_rig *r, scene_opts *o, uint32_t samples, int resolve)
{
    rig_init(r);
    scene_opts_defaults(o);
    o->with_vbo = 0;
    o->with_fbo = 0;
    o->vs_air_text = kItem296ScnVsAir;
    o->ps_air_text = kItem296ScnPsAir;
    o->indexed_mode = 2;
    o->draw_count = 1;
    o->index_count = 6u;
    o->ibo_offset = 16ull;
    o->ibo_buf_size = ITEM298_SCN_IBO_SIZE;
    o->ibo_storage = NVMTL_G2_BUF_STORAGE_SHARED;
    if (samples != 0u) {
        o->color_sample_count = samples;
        o->pipe_sample_count = samples;
    }
    o->color_has_resolve = resolve;
    rig_begin(r, o);
    item298_mc_scenekit(r);
}

static void item298_scenekit_begin(test_rig *r, scene_opts *o)
{
    item298_scenekit_begin_msaa(r, o, 0u, 0);
}

static int item298_run_scene(test_rig *r, const scene_opts *o)
{
    rig_add_draws(r, o);
    rig_end(r);
    rig_install_hook(r);
    nvmtl_g2_runtime_stats_reset();
    return nvmtl_g2_runtime_encode_and_submit(r->cap, &r->io, &r->res);
}

static int item298_log_rows(test_rig *r, item294_log_capture *lc)
{
    g2_test_env env_log;
    g2_test_env_save(&env_log, NVMTL_G2_ENV_LOG);
    setenv(NVMTL_G2_ENV_LOG, "1", 1);
    memset(lc, 0, sizeof *lc);
    nvmtl_g2_runtime_set_log_hook(item294_log_cb, lc);
    const int ret = nvmtl_g2_runtime_capture_log_buffer_bindings(r->cap);
    nvmtl_g2_runtime_set_log_hook(NULL, NULL);
    g2_test_env_restore(&env_log);
    return ret;
}

static void item298_bind_shared_vs_pattern(test_rig *r)
{
    nvmtl_g2_runtime_capture_set_vertex_buffer(r->cap, 0u, T_VBO_VA, T_VBO_VA_A,
                                               ITEM298_NB_VS0, ITEM298_SCN_VS0_SIZE, 0ull, 32u);
    nvmtl_g2_runtime_capture_mark_buffer_storage(r->cap, 0, 0u, NVMTL_G2_BUF_STORAGE_SHARED);
    nvmtl_g2_runtime_capture_set_vertex_buffer(r->cap, 1u, ITEM298_VS1_BASE, ITEM298_VS1_BASE_A,
                                               ITEM298_NB_VS1, ITEM298_SCN_VS1_SIZE, 0ull, 32u);
    nvmtl_g2_runtime_capture_mark_buffer_storage(r->cap, 0, 1u, NVMTL_G2_BUF_STORAGE_SHARED);
}

static void item298_bind_shared_ps0(test_rig *r)
{
    nvmtl_g2_runtime_capture_set_fragment_buffer(r->cap, 0u, T_FBO_VA, T_FBO_VA_A,
                                                 ITEM298_NB_PS0, ITEM298_SCN_PS0_SIZE, 0ull);
    nvmtl_g2_runtime_capture_mark_buffer_storage(r->cap, 1, 0u, NVMTL_G2_BUF_STORAGE_SHARED);
}

static void item298_bind_shared_ps3(test_rig *r)
{
    nvmtl_g2_runtime_capture_set_fragment_buffer(r->cap, 3u, ITEM298_PS3_BASE, ITEM298_PS3_BASE_A,
                                                 ITEM298_NB_PS3, ITEM298_SCN_PS3_SIZE, 0ull);
    nvmtl_g2_runtime_capture_mark_buffer_storage(r->cap, 1, 3u, NVMTL_G2_BUF_STORAGE_SHARED);
}

/* mode 1 = Private mirror gate ON; mode 2 = Private gate OFF model (no native backing, is_private marked);
 * mode 3 = non-G2 backing present (compute-P3-only shape: native pointer, no G2 private mirror). */
static void item298_bind_private_ps3(test_rig *r, uint64_t offset, nvmtl_g2_pmirror *m, int mode)
{
    const int have_native = (mode == 1 || mode == 3);
    nvmtl_g2_runtime_capture_set_fragment_buffer(r->cap, 3u,
        have_native ? (ITEM298_PS3_BASE + offset) : 0ull,
        ITEM298_PS3_BASE_A + offset,
        have_native ? ITEM298_NB_PS3 : NULL,
        ITEM298_SCN_PS3_SIZE, offset);
    nvmtl_g2_runtime_capture_mark_buffer_storage(r->cap, 1, 3u, NVMTL_G2_BUF_STORAGE_PRIVATE);
    nvmtl_g2_runtime_capture_mark_private_mirror(r->cap, 1, 3u, (mode == 1) ? (void *)m : NULL);
}

static void item298_bind_managed_vs(test_rig *r, uint32_t slot, uint64_t base_va, uint64_t base_va_a,
                                    void *nb, uint64_t size, uint64_t offset, uint32_t stride,
                                    nvmtl_g2_mmirror *m, int gate_on)
{
    nvmtl_g2_runtime_capture_set_vertex_buffer(r->cap, slot,
        gate_on ? (base_va + offset) : 0ull,
        base_va_a + offset,
        gate_on ? nb : NULL,
        size, offset, stride);
    nvmtl_g2_runtime_capture_mark_buffer_storage(r->cap, 0, slot, NVMTL_G2_BUF_STORAGE_MANAGED);
    if (gate_on) nvmtl_g2_runtime_capture_mark_managed_mirror(r->cap, 0, slot, (void *)m);
}

static int item298_init_pmirror(nvmtl_g2_pmirror *m, uint8_t *a, uint8_t *b)
{
    memset(m, 0, sizeof *m);
    return nvmtl_g2_pmirror_init(m, 1, a, b, ITEM298_PS3_BASE,
                                 ITEM298_SCN_PS3_SIZE, ITEM298_SCN_PS3_SIZE);
}

static int item298_init_mmirror(nvmtl_g2_mmirror *m, uint8_t *a, uint8_t *b,
                                uint64_t base_va, uint64_t len)
{
    memset(m, 0, sizeof *m);
    return nvmtl_g2_mmirror_init(m, 1, a, b, base_va, len, len);
}

static int item298_mirror_clean(const nvmtl_g2_mmirror *m)
{
    return m->state == (uint8_t)NVMTL_G2_MMIRROR_STATE_CLEAN && m->sticky_desync == 0u &&
           m->native_read_refs == 0u && m->snapshot_count == 0u && m->fence_count == 0u;
}

static void test_item298_scenekit_synthetic_cases_1b_1e(void)
{
    g2_test_env env_ext, env_tex;
    g2_test_env_save(&env_ext, "NVMTL_AIR_COMPILER_GFX_TEX_EXT");
    g2_test_env_save(&env_tex, "NVMTL_AIR_COMPILER_TEX");
    unsetenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT");
    unsetenv("NVMTL_AIR_COMPILER_TEX");

    uint8_t *host_a = (uint8_t *)calloc(1u, (size_t)ITEM298_SCN_PS3_SIZE);
    uint8_t *host_b = (uint8_t *)calloc(1u, (size_t)ITEM298_SCN_PS3_SIZE);
    if (!host_a || !host_b) {
        CHECK(0, "Item298: synthetic mirror host backing allocation");
        free(host_a);
        free(host_b);
        g2_test_env_restore(&env_ext);
        g2_test_env_restore(&env_tex);
        return;
    }

    /* Frozen default-OFF exact-"1" gate selectors (no environment mutation). */
    {
        static const char *const bad[] = { NULL, "", "0", "true", "1 ", "10", "01", "yes", " 1" };
        int sel_ok = 1;
        for (size_t i = 0u; i < sizeof bad / sizeof bad[0]; i++) {
            if (nvmtl_g2_pmirror_env_selected(bad[i]) != 0 ||
                nvmtl_g2_mmirror_env_selected(bad[i]) != 0) sel_ok = 0;
        }
        CHECK(sel_ok && nvmtl_g2_pmirror_env_selected("1") == 1 &&
              nvmtl_g2_mmirror_env_selected("1") == 1,
              "Item298: Private/Managed gates remain exact-'1' default-OFF selectors");
    }

    /* 1A synthetic control: Shared VS/PS/IBO SceneKit-shaped pass; no Private/Managed backing or mirrors. */
    {
        test_rig r;
        scene_opts o;
        item294_log_capture lc;
        int ret;
        item298_scenekit_begin(&r, &o);
        item298_bind_shared_vs_pattern(&r);
        item298_bind_shared_ps0(&r);
        item298_bind_shared_ps3(&r);
        ret = item298_run_scene(&r, &o);
        if (ret != 0) fprintf(stderr, "Item298 1A synthetic control failed: %s\n",
                              nvmtl_g2_runtime_last_error());
        CHECK(ret == 0 && r.m.submit_calls == 1 && r.res.draws_emitted == 1u && r.res.textured == 0u,
              "Item298 case 1A synthetic control: Shared VS/PS/IBO SceneKit-shaped pass encodes one draw");
        ret = item298_log_rows(&r, &lc);
        CHECK(ret == 10 && lc.count == 10 &&
              strstr(lc.buf, "stage=vs slot=0 metal_index=0 offset=0 size=39200 storage=shared state=live") != NULL &&
              strstr(lc.buf, "stage=vs slot=1 metal_index=1 offset=0 size=13824 storage=shared state=live") != NULL &&
              strstr(lc.buf, "stage=ps slot=0 metal_index=0 offset=0 size=256 storage=shared state=live") != NULL &&
              strstr(lc.buf, "stage=ps slot=3 metal_index=3 offset=0 size=262144 storage=shared state=live") != NULL &&
              strstr(lc.buf, "stage=ibo offset=16 size=8712 storage=shared state=indexed") != NULL &&
              strstr(lc.buf, "slot=unknown") == NULL && strstr(lc.buf, "storage=unknown") == NULL &&
              strstr(lc.buf, "bind truncated") == NULL,
              "Item298 case 1A synthetic control: complete VS/PS/IBO rows within the 64-line bound");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 1B synthetic: Private PS slot 3 262144-byte buffer at offset 0 (gate default-OFF, P3-only, gate ON). */
    {
        test_rig r;
        scene_opts o;
        int ret;
        item298_scenekit_begin(&r, &o);
        item298_bind_shared_vs_pattern(&r);
        item298_bind_shared_ps0(&r);
        item298_bind_private_ps3(&r, 0ull, NULL, 2);
        ret = item298_run_scene(&r, &o);
        CHECK(ret == -1 && r.m.submit_calls == 0 &&
              nvmtl_g2_runtime_last_fail_mask(r.cap) == (uint32_t)NVMTL_G2_FB_UNSUPPORTED_STATE &&
              strstr(nvmtl_g2_runtime_last_error(),
                     "PS buffer binding lacks valid aligned native VMID B backing") != NULL,
              "Item298 case 1B synthetic: default-OFF Private gate fails closed with zero submissions");
        expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_STATE,
                          "Item298 1B synthetic: default-OFF Private gate fail-closed telemetry");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
    {
        test_rig r;
        scene_opts o;
        int ret;
        item298_scenekit_begin(&r, &o);
        item298_bind_shared_vs_pattern(&r);
        item298_bind_shared_ps0(&r);
        item298_bind_private_ps3(&r, 0ull, NULL, 3);
        ret = item298_run_scene(&r, &o);
        CHECK(ret == -1 && r.m.submit_calls == 0 &&
              nvmtl_g2_runtime_last_fail_mask(r.cap) == (uint32_t)NVMTL_G2_FB_UNSUPPORTED_STATE &&
              strstr(nvmtl_g2_runtime_last_error(),
                     "PS buffer binding lacks valid aligned native VMID B backing "
                     "(private slot=3; G2 private mirror absent)") != NULL,
              "Item298 case 1B synthetic: a non-G2 (compute-P3-only shape) backing never admits Private");
        expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_STATE,
                          "Item298 1B synthetic: non-G2 Private backing fail-closed telemetry");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
    {
        nvmtl_g2_pmirror pm;
        CHECK(item298_init_pmirror(&pm, host_a, host_b) == NVMTL_G2_PMIRROR_OK,
              "Item298 case 1B synthetic: Private mirror init with the gate selected");
        test_rig r;
        scene_opts o;
        item294_log_capture lc;
        int ret;
        item298_scenekit_begin(&r, &o);
        item298_bind_shared_vs_pattern(&r);
        item298_bind_shared_ps0(&r);
        item298_bind_private_ps3(&r, 0ull, &pm, 1);
        ret = item298_run_scene(&r, &o);
        if (ret != 0) fprintf(stderr, "Item298 1B synthetic gate-on failed: %s\n",
                              nvmtl_g2_runtime_last_error());
        CHECK(ret == 0 && r.m.submit_calls == 1 && r.res.draws_emitted == 1u,
              "Item298 case 1B synthetic: Private PS slot 3 at offset 0 encodes one draw");
        CHECK(pm.state == NVMTL_G2_PMIRROR_STATE_CLEAN && pm.sticky_desync == 0u &&
              pm.native_read_refs == 0u && pm.refresh_count == 0u && pm.fence_count == 0u,
              "Item298 case 1B synthetic: validation leaves the Private mirror CLEAN with no copy/fence/ref");
        ret = item298_log_rows(&r, &lc);
        CHECK(ret == 10 && lc.count == 10 &&
              strstr(lc.buf, "stage=ps slot=3 metal_index=3 offset=0 size=262144 storage=private state=live") != NULL &&
              strstr(lc.buf, "stage=ps slot=0 metal_index=0 offset=0 size=256 storage=shared state=live") != NULL &&
              strstr(lc.buf, "stage=ibo offset=16 size=8712 storage=shared state=indexed") != NULL &&
              strstr(lc.buf, "slot=unknown") == NULL && strstr(lc.buf, "storage=unknown") == NULL,
              "Item298 case 1B synthetic: Private PS binding shape/offset/storage and indexed IBO row are exact");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }

    /* 1C synthetic: Private offsets 0/16/256/4096/last valid encode; 4/8/12 and trailing 4 refuse va_align16. */
    {
        static const uint64_t valid_offsets[] = {
            0ull, 16ull, 256ull, 4096ull, ITEM298_SCN_PS3_SIZE - 16ull
        };
        static const uint64_t bad_offsets[] = {
            4ull, 8ull, 12ull, ITEM298_SCN_PS3_SIZE - 4ull
        };
        for (size_t k = 0u; k < sizeof valid_offsets / sizeof valid_offsets[0]; k++) {
            const uint64_t off = valid_offsets[k];
            nvmtl_g2_pmirror pm;
            CHECK(item298_init_pmirror(&pm, host_a, host_b) == NVMTL_G2_PMIRROR_OK,
                  "Item298 case 1C synthetic: clean Private mirror before aligned offset");
            test_rig r;
            scene_opts o;
            item294_log_capture lc;
            int ret;
            item298_scenekit_begin(&r, &o);
            item298_bind_shared_vs_pattern(&r);
            item298_bind_shared_ps0(&r);
            item298_bind_private_ps3(&r, off, &pm, 1);
            ret = item298_run_scene(&r, &o);
            if (ret != 0) fprintf(stderr, "Item298 1C synthetic aligned offset %llu failed: %s\n",
                                  (unsigned long long)off, nvmtl_g2_runtime_last_error());
            CHECK(ret == 0 && r.m.submit_calls == 1 && r.res.draws_emitted == 1u &&
                  pm.state == NVMTL_G2_PMIRROR_STATE_CLEAN && pm.sticky_desync == 0u &&
                  pm.native_read_refs == 0u && pm.refresh_count == 0u && pm.fence_count == 0u,
                  "Item298 case 1C synthetic: 16-byte aligned Private offset encodes one draw and keeps mirror CLEAN");
            char want[160];
            (void)snprintf(want, sizeof want,
                           "stage=ps slot=3 metal_index=3 offset=%llu size=262144 storage=private state=live",
                           (unsigned long long)off);
            ret = item298_log_rows(&r, &lc);
            CHECK(ret == 10 && lc.count == 10 && strstr(lc.buf, want) != NULL &&
                  strstr(lc.buf, "stage=ibo offset=16 size=8712 storage=shared state=indexed") != NULL &&
                  strstr(lc.buf, "slot=unknown") == NULL && strstr(lc.buf, "storage=unknown") == NULL &&
                  strstr(lc.buf, "bind truncated") == NULL,
                  "Item298 case 1C synthetic: aligned Private row reports exact offset/size/storage and IBO row");
            nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
            rig_destroy(&r);
        }
        for (size_t k = 0u; k < sizeof bad_offsets / sizeof bad_offsets[0]; k++) {
            const uint64_t off = bad_offsets[k];
            nvmtl_g2_pmirror pm;
            CHECK(item298_init_pmirror(&pm, host_a, host_b) == NVMTL_G2_PMIRROR_OK,
                  "Item298 case 1C synthetic: clean Private mirror before misaligned offset");
            test_rig r;
            scene_opts o;
            int ret;
            item298_scenekit_begin(&r, &o);
            item298_bind_shared_vs_pattern(&r);
            item298_bind_shared_ps0(&r);
            item298_bind_private_ps3(&r, off, &pm, 1);
            ret = item298_run_scene(&r, &o);
            char want[160];
            (void)snprintf(want, sizeof want,
                           "PS private buffer mirror refused: va_align16 (slot=3 offset=%llu size=262144)",
                           (unsigned long long)off);
            CHECK(ret == -1 && r.m.submit_calls == 0 &&
                  nvmtl_g2_runtime_last_fail_mask(r.cap) == (uint32_t)NVMTL_G2_FB_UNSUPPORTED_STATE &&
                  strstr(nvmtl_g2_runtime_last_error(), want) != NULL,
                  "Item298 case 1C synthetic: non-16-byte Private offset refuses va_align16 with zero submissions");
            CHECK(pm.state == NVMTL_G2_PMIRROR_STATE_DESYNC && pm.sticky_desync == 1u &&
                  pm.last_error == (uint8_t)NVMTL_G2_PMIRROR_ERR_VA_ALIGN16 &&
                  pm.native_read_refs == 0u && pm.refresh_count == 0u && pm.fence_count == 0u,
                  "Item298 case 1C synthetic: misaligned Private offset latches sticky DESYNC without side effects");
            expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_STATE,
                              "Item298 1C synthetic: misaligned Private offset fail-closed telemetry");
            nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
            rig_destroy(&r);
        }
    }

    /* 1D synthetic: Managed-only VS/IBO (no Private buffer/mirror); aligned offsets encode, misaligned refuse. */
    {
        static const uint64_t ibo_valid[] = { 0ull, 16ull, 256ull, 4096ull };
        for (size_t k = 0u; k < sizeof ibo_valid / sizeof ibo_valid[0]; k++) {
            const uint64_t off = ibo_valid[k];
            nvmtl_g2_mmirror vm0, vm1, vmi;
            CHECK(item298_init_mmirror(&vm0, host_a, host_b, T_VBO_VA, ITEM298_SCN_VS0_SIZE) ==
                  NVMTL_G2_MMIRROR_OK &&
                  item298_init_mmirror(&vm1, host_a, host_b, ITEM298_VS1_BASE, ITEM298_SCN_VS1_SIZE) ==
                  NVMTL_G2_MMIRROR_OK &&
                  item298_init_mmirror(&vmi, host_a, host_b, T_IBO_VA, ITEM298_SCN_IBO_SIZE) ==
                  NVMTL_G2_MMIRROR_OK,
                  "Item298 case 1D synthetic: Managed mirror init for VBO/IBO with the gate selected");
            test_rig r;
            scene_opts o;
            item294_log_capture lc;
            item298_scenekit_begin(&r, &o);
            item298_bind_managed_vs(&r, 0u, T_VBO_VA, T_VBO_VA_A, ITEM298_NB_VS0,
                                    ITEM298_SCN_VS0_SIZE, 0ull, 32u, &vm0, 1);
            item298_bind_managed_vs(&r, 1u, ITEM298_VS1_BASE, ITEM298_VS1_BASE_A, ITEM298_NB_VS1,
                                    ITEM298_SCN_VS1_SIZE, 0ull, 32u, &vm1, 1);
            item298_bind_shared_ps0(&r);
            item298_bind_shared_ps3(&r);
            o.ibo_offset = off;
            o.ibo_buf_size = ITEM298_SCN_IBO_SIZE;
            o.ibo_storage = NVMTL_G2_BUF_STORAGE_MANAGED;
            o.ibo_flag_managed = 1;
            o.ibo_managed_mirror = &vmi;
            const int ret = item298_run_scene(&r, &o);
            if (ret != 0) fprintf(stderr, "Item298 1D synthetic offset %llu failed: %s\n",
                                  (unsigned long long)off, nvmtl_g2_runtime_last_error());
            CHECK(ret == 0 && r.m.submit_calls == 1 && r.res.draws_emitted == 1u &&
                  item298_mirror_clean(&vm0) && item298_mirror_clean(&vm1) && item298_mirror_clean(&vmi),
                  "Item298 case 1D synthetic: Managed VBO/IBO aligned offset encodes one draw with CLEAN mirrors");
            char want[160];
            (void)snprintf(want, sizeof want,
                           "stage=ibo offset=%llu size=8712 storage=managed state=indexed",
                           (unsigned long long)off);
            const int lret = item298_log_rows(&r, &lc);
            CHECK(lret == 10 && lc.count == 10 &&
                  strstr(lc.buf, "stage=vs slot=0 metal_index=0 offset=0 size=39200 storage=managed state=live") != NULL &&
                  strstr(lc.buf, "stage=vs slot=1 metal_index=1 offset=0 size=13824 storage=managed state=live") != NULL &&
                  strstr(lc.buf, "stage=ps slot=0 metal_index=0 offset=0 size=256 storage=shared state=live") != NULL &&
                  strstr(lc.buf, "stage=ps slot=3 metal_index=3 offset=0 size=262144 storage=shared state=live") != NULL &&
                  strstr(lc.buf, want) != NULL &&
                  strstr(lc.buf, "slot=unknown") == NULL && strstr(lc.buf, "storage=unknown") == NULL,
                  "Item298 case 1D synthetic: Managed VBO/IBO rows report exact shape/offset/storage with Shared PS");
            nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
            rig_destroy(&r);
        }
        /* Default-OFF Managed gate: no native VMID-B backing on VBO/IBO -> fail closed. */
        {
            test_rig r;
            scene_opts o;
            item298_scenekit_begin(&r, &o);
            item298_bind_managed_vs(&r, 0u, T_VBO_VA, T_VBO_VA_A, ITEM298_NB_VS0,
                                    ITEM298_SCN_VS0_SIZE, 0ull, 32u, NULL, 0);
            item298_bind_managed_vs(&r, 1u, ITEM298_VS1_BASE, ITEM298_VS1_BASE_A, ITEM298_NB_VS1,
                                    ITEM298_SCN_VS1_SIZE, 0ull, 32u, NULL, 0);
            item298_bind_shared_ps0(&r);
            item298_bind_shared_ps3(&r);
            o.ibo_offset = 16ull;
            o.ibo_buf_size = ITEM298_SCN_IBO_SIZE;
            o.ibo_storage = NVMTL_G2_BUF_STORAGE_MANAGED;
            o.ibo_flag_managed = 0;
            o.ibo_managed_mirror = NULL;
            o.ibo_no_native = 1;
            const int ret = item298_run_scene(&r, &o);
            CHECK(ret == -1 && r.m.submit_calls == 0 &&
                  nvmtl_g2_runtime_last_fail_mask(r.cap) == (uint32_t)NVMTL_G2_FB_UNSUPPORTED_STATE &&
                  strstr(nvmtl_g2_runtime_last_error(),
                         "VS buffer binding lacks valid aligned native VMID B backing") != NULL,
                  "Item298 case 1D synthetic: default-OFF Managed gate refuses Managed VBO/IBO fail-closed");
            expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_STATE,
                              "Item298 1D synthetic: default-OFF Managed gate fail-closed telemetry");
            nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
            rig_destroy(&r);
        }
        /* Targeted IBO gate-OFF and gate-ON-mirror-absent fail closed without submitting. */
        {
            test_rig r;
            scene_opts o;
            item298_scenekit_begin(&r, &o);
            item298_bind_shared_vs_pattern(&r);
            item298_bind_shared_ps0(&r);
            item298_bind_shared_ps3(&r);
            o.ibo_storage = NVMTL_G2_BUF_STORAGE_MANAGED;
            o.ibo_flag_managed = 0;
            o.ibo_no_native = 1;
            const int ret = item298_run_scene(&r, &o);
            CHECK(ret == -1 && r.m.submit_calls == 0 &&
                  nvmtl_g2_runtime_last_fail_mask(r.cap) == (uint32_t)NVMTL_G2_FB_UNSUPPORTED_STATE &&
                  strstr(nvmtl_g2_runtime_last_error(), "index buffer lacks native VMID B backing") != NULL,
                  "Item298 case 1D synthetic: Managed IBO without gate backing fails closed");
            expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_STATE,
                              "Item298 1D synthetic: gate-OFF Managed IBO fail-closed telemetry");
            nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
            rig_destroy(&r);
        }
        {
            test_rig r;
            scene_opts o;
            item298_scenekit_begin(&r, &o);
            item298_bind_shared_vs_pattern(&r);
            item298_bind_shared_ps0(&r);
            item298_bind_shared_ps3(&r);
            o.ibo_storage = NVMTL_G2_BUF_STORAGE_MANAGED;
            o.ibo_flag_managed = 1;
            o.ibo_managed_mirror = NULL;
            const int ret = item298_run_scene(&r, &o);
            CHECK(ret == -1 && r.m.submit_calls == 0 &&
                  nvmtl_g2_runtime_last_fail_mask(r.cap) == (uint32_t)NVMTL_G2_FB_UNSUPPORTED_STATE &&
                  strstr(nvmtl_g2_runtime_last_error(),
                         "index buffer managed binding lacks valid aligned native VMID B backing "
                         "(G2 managed snapshot mirror absent)") != NULL,
                  "Item298 case 1D synthetic: Managed IBO with gate active but mirror absent fails closed");
            expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_STATE,
                              "Item298 1D synthetic: mirror-absent Managed IBO fail-closed telemetry");
            nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
            rig_destroy(&r);
        }
        /* Misaligned Managed IBO offsets 4/8/12 refuse va_align16 and latch DESYNC. */
        {
            static const uint64_t bad_ibo[] = { 4ull, 8ull, 12ull };
            for (size_t k = 0u; k < sizeof bad_ibo / sizeof bad_ibo[0]; k++) {
                const uint64_t off = bad_ibo[k];
                nvmtl_g2_mmirror vm0, vm1, vmi;
                CHECK(item298_init_mmirror(&vm0, host_a, host_b, T_VBO_VA, ITEM298_SCN_VS0_SIZE) ==
                      NVMTL_G2_MMIRROR_OK &&
                      item298_init_mmirror(&vm1, host_a, host_b, ITEM298_VS1_BASE,
                                           ITEM298_SCN_VS1_SIZE) == NVMTL_G2_MMIRROR_OK &&
                      item298_init_mmirror(&vmi, host_a, host_b, T_IBO_VA, ITEM298_SCN_IBO_SIZE) ==
                      NVMTL_G2_MMIRROR_OK,
                      "Item298 case 1D synthetic: clean mirrors before misaligned Managed IBO");
                test_rig r;
                scene_opts o;
                item298_scenekit_begin(&r, &o);
                item298_bind_managed_vs(&r, 0u, T_VBO_VA, T_VBO_VA_A, ITEM298_NB_VS0,
                                        ITEM298_SCN_VS0_SIZE, 0ull, 32u, &vm0, 1);
                item298_bind_managed_vs(&r, 1u, ITEM298_VS1_BASE, ITEM298_VS1_BASE_A, ITEM298_NB_VS1,
                                        ITEM298_SCN_VS1_SIZE, 0ull, 32u, &vm1, 1);
                item298_bind_shared_ps0(&r);
                item298_bind_shared_ps3(&r);
                o.ibo_offset = off;
                o.ibo_buf_size = ITEM298_SCN_IBO_SIZE;
                o.ibo_storage = NVMTL_G2_BUF_STORAGE_MANAGED;
                o.ibo_flag_managed = 1;
                o.ibo_managed_mirror = &vmi;
                const int ret = item298_run_scene(&r, &o);
                char want[160];
                (void)snprintf(want, sizeof want,
                               "index managed buffer mirror refused: va_align16 (offset=%llu size=8712)",
                               (unsigned long long)off);
                CHECK(ret == -1 && r.m.submit_calls == 0 &&
                      nvmtl_g2_runtime_last_fail_mask(r.cap) == (uint32_t)NVMTL_G2_FB_UNSUPPORTED_STATE &&
                      strstr(nvmtl_g2_runtime_last_error(), want) != NULL,
                      "Item298 case 1D synthetic: non-16-byte Managed IBO offset refuses va_align16 fail-closed");
                CHECK(vmi.state == (uint8_t)NVMTL_G2_MMIRROR_STATE_DESYNC && vmi.sticky_desync == 1u &&
                      vmi.last_error == (uint8_t)NVMTL_G2_MMIRROR_ERR_VA_ALIGN16 &&
                      vmi.native_read_refs == 0u && vmi.fence_count == 0u &&
                      item298_mirror_clean(&vm0) && item298_mirror_clean(&vm1),
                      "Item298 case 1D synthetic: misaligned Managed IBO latches DESYNC only on the IBO mirror");
                expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_STATE,
                                  "Item298 1D synthetic: misaligned Managed IBO fail-closed telemetry");
                nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
                rig_destroy(&r);
            }
        }
        /* Misaligned Managed VS slot 1 offset 4 refuses va_align16 and latches only its mirror. */
        {
            nvmtl_g2_mmirror vm0, vm1;
            CHECK(item298_init_mmirror(&vm0, host_a, host_b, T_VBO_VA, ITEM298_SCN_VS0_SIZE) ==
                  NVMTL_G2_MMIRROR_OK &&
                  item298_init_mmirror(&vm1, host_a, host_b, ITEM298_VS1_BASE,
                                       ITEM298_SCN_VS1_SIZE) == NVMTL_G2_MMIRROR_OK,
                  "Item298 case 1D synthetic: clean mirrors before misaligned Managed VS offset");
            test_rig r;
            scene_opts o;
            item298_scenekit_begin(&r, &o);
            item298_bind_managed_vs(&r, 0u, T_VBO_VA, T_VBO_VA_A, ITEM298_NB_VS0,
                                    ITEM298_SCN_VS0_SIZE, 0ull, 32u, &vm0, 1);
            item298_bind_managed_vs(&r, 1u, ITEM298_VS1_BASE, ITEM298_VS1_BASE_A, ITEM298_NB_VS1,
                                    ITEM298_SCN_VS1_SIZE, 4ull, 32u, &vm1, 1);
            item298_bind_shared_ps0(&r);
            item298_bind_shared_ps3(&r);
            const int ret = item298_run_scene(&r, &o);
            CHECK(ret == -1 && r.m.submit_calls == 0 &&
                  nvmtl_g2_runtime_last_fail_mask(r.cap) == (uint32_t)NVMTL_G2_FB_UNSUPPORTED_STATE &&
                  strstr(nvmtl_g2_runtime_last_error(),
                         "VS managed buffer mirror refused: va_align16 (slot=1 offset=4 size=13824)") != NULL,
                  "Item298 case 1D synthetic: non-16-byte Managed VS offset refuses va_align16 fail-closed");
            CHECK(vm1.state == (uint8_t)NVMTL_G2_MMIRROR_STATE_DESYNC && vm1.sticky_desync == 1u &&
                  vm1.last_error == (uint8_t)NVMTL_G2_MMIRROR_ERR_VA_ALIGN16 &&
                  item298_mirror_clean(&vm0),
                  "Item298 case 1D synthetic: misaligned Managed VS offset latches DESYNC only on slot 1 mirror");
            expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_STATE,
                              "Item298 1D synthetic: misaligned Managed VS fail-closed telemetry");
            nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
            rig_destroy(&r);
        }
    }

    /* 1E synthetic: Managed VBO/IBO + Private PS buffer combined, both gates required; 4x MSAA fail-closed; and
     * SceneKit 2DArray/layer behavior (unused bound 2DArray inert; live 2DArray layer gate). */
    {
        /* Combined success with both gates/mirrors, extra undeclared VS slot 18 and an unused bound 2DArray. */
        nvmtl_g2_mmirror vm0, vm1, vm18, vmi;
        nvmtl_g2_pmirror pm;
        CHECK(item298_init_mmirror(&vm0, host_a, host_b, T_VBO_VA, ITEM298_SCN_VS0_SIZE) ==
              NVMTL_G2_MMIRROR_OK &&
              item298_init_mmirror(&vm1, host_a, host_b, ITEM298_VS1_BASE, ITEM298_SCN_VS1_SIZE) ==
              NVMTL_G2_MMIRROR_OK &&
              item298_init_mmirror(&vm18, host_a, host_b, ITEM298_VS18_BASE, ITEM298_SCN_VS18_SIZE) ==
              NVMTL_G2_MMIRROR_OK &&
              item298_init_mmirror(&vmi, host_a, host_b, T_IBO_VA, ITEM298_SCN_IBO_SIZE) ==
              NVMTL_G2_MMIRROR_OK &&
              item298_init_pmirror(&pm, host_a, host_b) == NVMTL_G2_PMIRROR_OK,
              "Item298 case 1E synthetic: combined Managed/Private mirrors init with both gates selected");
        test_rig r;
        scene_opts o;
        item294_log_capture lc;
        item298_scenekit_begin(&r, &o);
        item298_bind_managed_vs(&r, 0u, T_VBO_VA, T_VBO_VA_A, ITEM298_NB_VS0,
                                ITEM298_SCN_VS0_SIZE, 0ull, 32u, &vm0, 1);
        item298_bind_managed_vs(&r, 1u, ITEM298_VS1_BASE, ITEM298_VS1_BASE_A, ITEM298_NB_VS1,
                                ITEM298_SCN_VS1_SIZE, 0ull, 32u, &vm1, 1);
        nvmtl_g2_runtime_capture_set_vertex_buffer(r.cap, 18u, ITEM298_VS18_BASE + 256ull,
                                                   ITEM298_VS18_BASE_A + 256ull, ITEM298_NB_VS18,
                                                   ITEM298_SCN_VS18_SIZE, 256ull, 32u);
        nvmtl_g2_runtime_capture_mark_buffer_storage(r.cap, 0, 18u, NVMTL_G2_BUF_STORAGE_MANAGED);
        nvmtl_g2_runtime_capture_mark_managed_mirror(r.cap, 0, 18u, &vm18);
        item298_bind_shared_ps0(&r);
        item298_bind_private_ps3(&r, 0ull, &pm, 1);
        o.ibo_offset = 16ull;
        o.ibo_buf_size = ITEM298_SCN_IBO_SIZE;
        o.ibo_storage = NVMTL_G2_BUF_STORAGE_MANAGED;
        o.ibo_flag_managed = 1;
        o.ibo_managed_mirror = &vmi;
        nvmtl_g1_surface_desc unused_tex;
        item292_fill_2darray(&unused_tex);
        nvmtl_g2_runtime_capture_set_frag_texture_ex(r.cap, 0u, &unused_tex,
                                                     (uint32_t)NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT);
        nvmtl_g2_runtime_capture_note_texture_shape(r.cap, 0u, 3u, 1u, 3u, 1u, 125u);
        nvmtl_g2_runtime_capture_note_texture_shape_deferred(r.cap, 0u, 3u, 1u, 3u, 1u, 125u);
        CHECK(nvmtl_g2_runtime_capture_deferred_texture_mask(r.cap) == 1u,
              "Item298 case 1E synthetic: bound unused 3-layer 2DArray records a deferred shape rejection");
        const int ret = item298_run_scene(&r, &o);
        if (ret != 0) fprintf(stderr, "Item298 1E synthetic combined failed: %s\n",
                              nvmtl_g2_runtime_last_error());
        CHECK(ret == 0 && r.m.submit_calls == 1 && r.res.draws_emitted == 1u &&
              r.res.textured == 0u && r.res.set0_bytes_written == 0u,
              "Item298 case 1E synthetic: combined Managed VBO/IBO + Private PS encodes one draw; unused 2DArray inert");
        CHECK(item298_mirror_clean(&vm0) && item298_mirror_clean(&vm1) &&
              item298_mirror_clean(&vm18) && item298_mirror_clean(&vmi) &&
              pm.state == NVMTL_G2_PMIRROR_STATE_CLEAN && pm.sticky_desync == 0u &&
              pm.native_read_refs == 0u && pm.refresh_count == 0u && pm.fence_count == 0u,
              "Item298 case 1E synthetic: combined validation leaves every mirror CLEAN without copy/fence/ref");
        const int lret = item298_log_rows(&r, &lc);
        CHECK(lret == 11 && lc.count == 11 &&
              strstr(lc.buf, "stage=vs slot=0 metal_index=0 offset=0 size=39200 storage=managed state=live") != NULL &&
              strstr(lc.buf, "stage=vs slot=1 metal_index=1 offset=0 size=13824 storage=managed state=live") != NULL &&
              strstr(lc.buf, "stage=vs slot=none metal_index=18 offset=256 size=37632 storage=managed state=undeclared") != NULL &&
              strstr(lc.buf, "stage=ps slot=3 metal_index=3 offset=0 size=262144 storage=private state=live") != NULL &&
              strstr(lc.buf, "stage=ibo offset=16 size=8712 storage=managed state=indexed") != NULL &&
              strstr(lc.buf, "slot=unknown") == NULL && strstr(lc.buf, "storage=unknown") == NULL &&
              strstr(lc.buf, "bind truncated") == NULL,
              "Item298 case 1E synthetic: combined rows cover Managed VS/IBO, Private PS, undeclared VS 18 and indexed IBO");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
    /* 1E gate independence: only one gate on never admits the other storage class. */
    {
        nvmtl_g2_mmirror vm0, vm1, vmi;
        CHECK(item298_init_mmirror(&vm0, host_a, host_b, T_VBO_VA, ITEM298_SCN_VS0_SIZE) ==
              NVMTL_G2_MMIRROR_OK &&
              item298_init_mmirror(&vm1, host_a, host_b, ITEM298_VS1_BASE, ITEM298_SCN_VS1_SIZE) ==
              NVMTL_G2_MMIRROR_OK &&
              item298_init_mmirror(&vmi, host_a, host_b, T_IBO_VA, ITEM298_SCN_IBO_SIZE) ==
              NVMTL_G2_MMIRROR_OK,
              "Item298 case 1E synthetic: Managed mirrors before Managed-only gate model");
        test_rig r;
        scene_opts o;
        item298_scenekit_begin(&r, &o);
        item298_bind_managed_vs(&r, 0u, T_VBO_VA, T_VBO_VA_A, ITEM298_NB_VS0,
                                ITEM298_SCN_VS0_SIZE, 0ull, 32u, &vm0, 1);
        item298_bind_managed_vs(&r, 1u, ITEM298_VS1_BASE, ITEM298_VS1_BASE_A, ITEM298_NB_VS1,
                                ITEM298_SCN_VS1_SIZE, 0ull, 32u, &vm1, 1);
        item298_bind_shared_ps0(&r);
        item298_bind_private_ps3(&r, 0ull, NULL, 2);
        o.ibo_offset = 16ull;
        o.ibo_buf_size = ITEM298_SCN_IBO_SIZE;
        o.ibo_storage = NVMTL_G2_BUF_STORAGE_MANAGED;
        o.ibo_flag_managed = 1;
        o.ibo_managed_mirror = &vmi;
        const int ret = item298_run_scene(&r, &o);
        CHECK(ret == -1 && r.m.submit_calls == 0 &&
              nvmtl_g2_runtime_last_fail_mask(r.cap) == (uint32_t)NVMTL_G2_FB_UNSUPPORTED_STATE &&
              strstr(nvmtl_g2_runtime_last_error(),
                     "PS buffer binding lacks valid aligned native VMID B backing") != NULL,
              "Item298 case 1E synthetic: Managed gate alone never admits the Private PS binding");
        expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_STATE,
                          "Item298 1E synthetic: Managed-only gate fail-closed telemetry");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
    {
        nvmtl_g2_pmirror pm;
        CHECK(item298_init_pmirror(&pm, host_a, host_b) == NVMTL_G2_PMIRROR_OK,
              "Item298 case 1E synthetic: Private mirror before Private-only gate model");
        test_rig r;
        scene_opts o;
        item298_scenekit_begin(&r, &o);
        item298_bind_managed_vs(&r, 0u, T_VBO_VA, T_VBO_VA_A, ITEM298_NB_VS0,
                                ITEM298_SCN_VS0_SIZE, 0ull, 32u, NULL, 0);
        item298_bind_managed_vs(&r, 1u, ITEM298_VS1_BASE, ITEM298_VS1_BASE_A, ITEM298_NB_VS1,
                                ITEM298_SCN_VS1_SIZE, 0ull, 32u, NULL, 0);
        item298_bind_shared_ps0(&r);
        item298_bind_private_ps3(&r, 0ull, &pm, 1);
        o.ibo_offset = 16ull;
        o.ibo_buf_size = ITEM298_SCN_IBO_SIZE;
        o.ibo_storage = NVMTL_G2_BUF_STORAGE_MANAGED;
        o.ibo_flag_managed = 0;
        o.ibo_managed_mirror = NULL;
        o.ibo_no_native = 1;
        const int ret = item298_run_scene(&r, &o);
        CHECK(ret == -1 && r.m.submit_calls == 0 &&
              nvmtl_g2_runtime_last_fail_mask(r.cap) == (uint32_t)NVMTL_G2_FB_UNSUPPORTED_STATE &&
              strstr(nvmtl_g2_runtime_last_error(),
                     "VS buffer binding lacks valid aligned native VMID B backing") != NULL,
              "Item298 case 1E synthetic: Private gate alone never admits the Managed VBO/IBO");
        expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_STATE,
                          "Item298 1E synthetic: Private-only gate fail-closed telemetry");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
    /* 1E 4x MSAA guard: the combined mirror-ready pass still fails closed with 0x400 (no resolve) / 0x800
     * (resolve); mirrors stay CLEAN and zero submissions occur. */
    {
        nvmtl_g2_mmirror vm0, vm1, vmi;
        nvmtl_g2_pmirror pm;
        CHECK(item298_init_mmirror(&vm0, host_a, host_b, T_VBO_VA, ITEM298_SCN_VS0_SIZE) ==
              NVMTL_G2_MMIRROR_OK &&
              item298_init_mmirror(&vm1, host_a, host_b, ITEM298_VS1_BASE, ITEM298_SCN_VS1_SIZE) ==
              NVMTL_G2_MMIRROR_OK &&
              item298_init_mmirror(&vmi, host_a, host_b, T_IBO_VA, ITEM298_SCN_IBO_SIZE) ==
              NVMTL_G2_MMIRROR_OK &&
              item298_init_pmirror(&pm, host_a, host_b) == NVMTL_G2_PMIRROR_OK,
              "Item298 case 1E synthetic: combined mirrors for 4x MSAA fail-closed guard");
        test_rig r;
        scene_opts o;
        item298_scenekit_begin_msaa(&r, &o, 4u, 0);
        item298_bind_managed_vs(&r, 0u, T_VBO_VA, T_VBO_VA_A, ITEM298_NB_VS0,
                                ITEM298_SCN_VS0_SIZE, 0ull, 32u, &vm0, 1);
        item298_bind_managed_vs(&r, 1u, ITEM298_VS1_BASE, ITEM298_VS1_BASE_A, ITEM298_NB_VS1,
                                ITEM298_SCN_VS1_SIZE, 0ull, 32u, &vm1, 1);
        item298_bind_shared_ps0(&r);
        item298_bind_private_ps3(&r, 0ull, &pm, 1);
        o.ibo_offset = 16ull;
        o.ibo_buf_size = ITEM298_SCN_IBO_SIZE;
        o.ibo_storage = NVMTL_G2_BUF_STORAGE_MANAGED;
        o.ibo_flag_managed = 1;
        o.ibo_managed_mirror = &vmi;
        const int ret = item298_run_scene(&r, &o);
        CHECK(ret == -1 && r.m.submit_calls == 0 && r.res.resolve_emitted == 0u &&
              nvmtl_g2_runtime_last_fail_mask(r.cap) == (uint32_t)NVMTL_G2_FB_UNSUPPORTED_MSAA &&
              item298_mirror_clean(&vm0) && item298_mirror_clean(&vm1) && item298_mirror_clean(&vmi) &&
              pm.state == NVMTL_G2_PMIRROR_STATE_CLEAN && pm.sticky_desync == 0u,
              "Item298 case 1E synthetic: 4x MSAA without resolve stays fail-closed (0x400) with mirrors CLEAN");
        expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_MSAA,
                          "Item298 1E synthetic: 4x MSAA fail-closed telemetry");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
    {
        nvmtl_g2_mmirror vm0, vm1, vmi;
        nvmtl_g2_pmirror pm;
        CHECK(item298_init_mmirror(&vm0, host_a, host_b, T_VBO_VA, ITEM298_SCN_VS0_SIZE) ==
              NVMTL_G2_MMIRROR_OK &&
              item298_init_mmirror(&vm1, host_a, host_b, ITEM298_VS1_BASE, ITEM298_SCN_VS1_SIZE) ==
              NVMTL_G2_MMIRROR_OK &&
              item298_init_mmirror(&vmi, host_a, host_b, T_IBO_VA, ITEM298_SCN_IBO_SIZE) ==
              NVMTL_G2_MMIRROR_OK &&
              item298_init_pmirror(&pm, host_a, host_b) == NVMTL_G2_PMIRROR_OK,
              "Item298 case 1E synthetic: combined mirrors for 4x MSAA resolve fail-closed guard");
        test_rig r;
        scene_opts o;
        item298_scenekit_begin_msaa(&r, &o, 4u, 1);
        item298_bind_managed_vs(&r, 0u, T_VBO_VA, T_VBO_VA_A, ITEM298_NB_VS0,
                                ITEM298_SCN_VS0_SIZE, 0ull, 32u, &vm0, 1);
        item298_bind_managed_vs(&r, 1u, ITEM298_VS1_BASE, ITEM298_VS1_BASE_A, ITEM298_NB_VS1,
                                ITEM298_SCN_VS1_SIZE, 0ull, 32u, &vm1, 1);
        item298_bind_shared_ps0(&r);
        item298_bind_private_ps3(&r, 0ull, &pm, 1);
        o.ibo_offset = 16ull;
        o.ibo_buf_size = ITEM298_SCN_IBO_SIZE;
        o.ibo_storage = NVMTL_G2_BUF_STORAGE_MANAGED;
        o.ibo_flag_managed = 1;
        o.ibo_managed_mirror = &vmi;
        const int ret = item298_run_scene(&r, &o);
        CHECK(ret == -1 && r.m.submit_calls == 0 && r.res.resolve_emitted == 0u &&
              nvmtl_g2_runtime_last_fail_mask(r.cap) == (uint32_t)NVMTL_G2_FB_UNSUPPORTED_RESOLVE &&
              item298_mirror_clean(&vm0) && item298_mirror_clean(&vm1) && item298_mirror_clean(&vmi) &&
              pm.state == NVMTL_G2_PMIRROR_STATE_CLEAN && pm.sticky_desync == 0u,
              "Item298 case 1E synthetic: 4x MSAA resolve stays fail-closed (0x800) with mirrors CLEAN");
        expect_stats_fail(NVMTL_G2_FB_UNSUPPORTED_RESOLVE,
                          "Item298 1E synthetic: 4x MSAA resolve fail-closed telemetry");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
    /* SceneKit 2DArray/layer dimension: live 2DArray is default-OFF fail-closed, and with GFX_TEX_EXT=1 the
     * Set-0 T# encodes TYPE=13 (2D array), IMG_FMT=63 (RGBA32Float) and depth=2 for a 3-layer texture. */
    {
        test_rig r;
        scene_opts o;
        nvmtl_g1_surface_desc arr;
        rig_init(&r);
        scene_opts_defaults(&o);
        o.ps_air_text = kItem292PsLive2dArray;
        rig_begin(&r, &o);
        r.mc.force_ps_textures = 1;
        r.mc.force_n_tex = 1;
        r.mc.force_n_samp = 1;
        r.mc.force_tex_binding_map = 1;
        r.mc.force_tex_kind = NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D_ARRAY;
        r.mc.force_tex_metal_index = 0;
        item292_fill_2darray(&arr);
        nvmtl_g2_runtime_capture_set_frag_texture_ex(r.cap, 0u, &arr,
                                                     (uint32_t)NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT);
        nvmtl_g2_runtime_capture_note_texture_shape(r.cap, 0u, 3u, 1u, 3u, 1u, 125u);
        nvmtl_g2_runtime_capture_note_texture_shape_deferred(r.cap, 0u, 3u, 1u, 3u, 1u, 125u);
        rig_add_draws(&r, &o);
        rig_end(&r);
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int ret = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        char dbuf[384];
        nvmtl_g2_runtime_capture_format_diag(r.cap, dbuf, sizeof dbuf);
        CHECK(ret == -1 && r.mc.calls == 0 && r.m.submit_calls == 0 && r.m.register_calls == 0 &&
              nvmtl_g2_runtime_last_fail_mask(r.cap) == (uint32_t)NVMTL_G2_FB_UNSUPPORTED_TEXTURE &&
              (nvmtl_g2_runtime_capture_diag_reasons(r.cap) & NVMTL_G2_CAP_DIAG_NON2D_OR_MIP_TEX) != 0ull &&
              strstr(dbuf, "non2d_or_mip_tex") != NULL &&
              strstr(dbuf, "tex={slot=0 type=3 mips=1 array=3 samples=1 format=125}") != NULL,
              "Item298 2DArray synthetic: default-OFF GFX_TEX_EXT keeps a live 3-layer 2DArray fail-closed");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
    setenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT", "1", 1);
    {
        test_rig r;
        scene_opts o;
        uint32_t set0[64];
        nvmtl_g1_surface_desc arr;
        nvmtl_g1_sampler_desc samp = w16_default_sampler();
        memset(set0, 0, sizeof set0);
        rig_init(&r);
        scene_opts_defaults(&o);
        o.ps_air_text = kItem292PsLive2dArray;
        rig_begin(&r, &o);
        r.mc.force_ps_textures = 1;
        r.mc.force_n_tex = 1;
        r.mc.force_n_samp = 1;
        r.mc.force_tex_binding_map = 1;
        r.mc.force_tex_kind = NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D_ARRAY;
        r.mc.force_tex_metal_index = 0;
        item292_fill_2darray(&arr);
        nvmtl_g2_runtime_capture_set_frag_texture_ex(r.cap, 0u, &arr,
                                                     (uint32_t)NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT);
        nvmtl_g2_runtime_capture_set_frag_sampler(r.cap, 0u, &samp);
        rig_add_draws(&r, &o);
        rig_end(&r);
        r.io.set0_va = T_SET0_VA;
        r.io.set0_cpu_buf = set0;
        r.io.set0_cap = sizeof set0;
        rig_install_hook(&r);
        nvmtl_g2_runtime_stats_reset();
        const int ret = nvmtl_g2_runtime_encode_and_submit(r.cap, &r.io, &r.res);
        if (ret != 0) fprintf(stderr, "Item298 2DArray GFX_TEX_EXT=1 failed: %s\n",
                              nvmtl_g2_runtime_last_error());
        CHECK(ret == 0 && r.m.submit_calls == 1 && r.res.draws_emitted == 1u &&
              r.res.textured == 1u && r.res.set0_bytes_written == 64u &&
              ((set0[3] >> 28) & 0xFu) == 13u && ((set0[1] >> 20) & 0x1FFu) == 63u &&
              (set0[4] & 0x1FFFu) == 2u,
              "Item298 2DArray synthetic: GFX_TEX_EXT=1 encodes live 2DArray T# TYPE=13 IMG_FMT=63 depth=2");
        nvmtl_g2_runtime_set_graphics_compiler_hook(NULL, NULL);
        rig_destroy(&r);
    }
    unsetenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT");

    free(host_a);
    free(host_b);
    g2_test_env_restore(&env_ext);
    g2_test_env_restore(&env_tex);
}

/* ---- Item 302 stage 1: NVMTL_RENDER_G2_STANDALONE pure gate contract (no runtime wiring) ---- */

static void test_item302_standalone_gate_contract(void)
{
    nvmtl_g2_standalone_gate g;
    static const char *const kCriticalProcs[] = {
        "WindowServer", "loginwindow", "CoreDisplay", "Dock", "WindowManager", "SystemUIServer"
    };
    static const char *const kNonOneValues[] = {
        "", "0", "yes", "true", "on", "ALL", "all", "*", " 1", "1 ", "11", "0x1", "01", "1\n"
    };

    CHECK(strcmp(NVMTL_G2_ENV_STANDALONE, "NVMTL_RENDER_G2_STANDALONE") == 0,
          "Item302 standalone gate env name is NVMTL_RENDER_G2_STANDALONE");
    CHECK(nvmtl_g2_standalone_parse_gate(T_PROG, NULL, NULL, NULL, NULL, NULL, "1", NULL) == 0,
          "Item302 NULL out fails closed without dereference");

    /* Default OFF: standalone unset leaves existing G2 gate snapshot untouched. */
    CHECK(nvmtl_g2_standalone_parse_gate(T_PROG, NULL, NULL, NULL, NULL, NULL, NULL, &g) == 0 &&
          g.active == 0 && g.standalone_requested == 0 && g.critical_process == 0 &&
          g.g2.active == 0 && g.g2.g1.gate.effective_mode == NVMTL_G1_BACKEND_RADV &&
          (g.g2.g1.gate.gate_refusal_mask & NVMTL_G1_FB_GATE_DISABLED) != 0ull,
          "Item302 default-OFF: unset env inactive with existing RADV/disabled G2 snapshot");

    /* Existing G2 opt-in without standalone remains byte-for-byte unchanged (G2 active, standalone inactive). */
    CHECK(nvmtl_g2_standalone_parse_gate(T_PROG, "native", T_PROG, NULL, "1", NULL, NULL, &g) == 0 &&
          g.standalone_requested == 0 && g.active == 0 && g.g2.active == 1 &&
          g.g2.g1.gate.effective_mode == NVMTL_G1_BACKEND_NATIVE &&
          g.g2.g1.gate.gate_refusal_mask == NVMTL_G1_FB_NONE,
          "Item302 standalone unset preserves existing G2 opt-in snapshot unchanged");

    /* Exact "1" only: every other value fails closed even with a fully valid G2 opt-in. */
    int all_non_one_rejected = 1;
    for (size_t i = 0; i < sizeof kNonOneValues / sizeof kNonOneValues[0]; i++) {
        const int rc = nvmtl_g2_standalone_parse_gate(T_PROG, "native", T_PROG, NULL, "1", NULL,
                                                      kNonOneValues[i], &g);
        if (rc != 0 || g.active != 0 || g.standalone_requested != 0 || g.g2.active != 1) {
            fprintf(stderr, "Item302 non-exact standalone value accepted: %s\n", kNonOneValues[i]);
            all_non_one_rejected = 0;
            break;
        }
    }
    CHECK(all_non_one_rejected, "Item302 standalone requires exact '1'");

    /* Full contract: existing G2 opt-in and exact standalone "1". */
    CHECK(nvmtl_g2_standalone_parse_gate(T_PROG, "native", T_PROG, NULL, "1", NULL, "1", &g) == 1 &&
          g.active == 1 && g.standalone_requested == 1 && g.critical_process == 0 &&
          strcmp(g.process, T_PROG) == 0 && g.g2.active == 1 &&
          g.g2.g1.gate.effective_mode == NVMTL_G1_BACKEND_NATIVE &&
          g.g2.g1.gate.gate_refusal_mask == NVMTL_G1_FB_NONE,
          "Item302 full G2 opt-in + standalone=1 active");
    CHECK(nvmtl_g2_standalone_parse_gate(T_PROG, "native", "nvmtl_g2_test,other", NULL, NULL, "1",
                                         "1", &g) == 1 &&
          g.active == 1 && g.g2.active == 1,
          "Item302 comma allowlist + G2_ENABLE alias + standalone=1 active");

    /* Standalone cannot rescue an incomplete/invalid existing G2 opt-in contract. */
    CHECK(nvmtl_g2_standalone_parse_gate(T_PROG, "native", T_PROG, NULL, NULL, NULL, "1", &g) == 0 &&
          g.active == 0 && g.g2.active == 0,
          "Item302 standalone=1 without NVMTL_RENDER_G2 inactive");
    CHECK(nvmtl_g2_standalone_parse_gate(T_PROG, "native", T_PROG, NULL, "yes", NULL, "1", &g) == 0 &&
          g.active == 0,
          "Item302 standalone=1 with non-exact NVMTL_RENDER_G2 inactive");
    CHECK(nvmtl_g2_standalone_parse_gate(T_PROG, "radv", T_PROG, NULL, "1", NULL, "1", &g) == 0 &&
          g.active == 0 && g.g2.g1.gate.effective_mode == NVMTL_G1_BACKEND_RADV,
          "Item302 standalone=1 with backend=radv inactive");
    CHECK(nvmtl_g2_standalone_parse_gate(T_PROG, "shadow", T_PROG, NULL, "1", NULL, "1", &g) == 0 &&
          g.active == 0,
          "Item302 standalone=1 with backend=shadow inactive");
    CHECK(nvmtl_g2_standalone_parse_gate(T_PROG, "native", "*", NULL, "1", NULL, "1", &g) == 0 &&
          g.active == 0,
          "Item302 standalone=1 rejects wildcard allow proc");
    CHECK(nvmtl_g2_standalone_parse_gate(T_PROG, "native", "all", NULL, "1", NULL, "1", &g) == 0 &&
          g.active == 0,
          "Item302 standalone=1 rejects blanket 'all' allow proc");
    CHECK(nvmtl_g2_standalone_parse_gate(T_PROG, "native", "other_proc", NULL, "1", NULL, "1", &g) == 0 &&
          g.active == 0,
          "Item302 standalone=1 rejects mismatched allow proc");
    CHECK(nvmtl_g2_standalone_parse_gate("nvmtl_g2_test_extra", "native", T_PROG, NULL, "1", NULL,
                                         "1", &g) == 0 && g.active == 0,
          "Item302 standalone=1 rejects prefix/suffix process match");
    CHECK(nvmtl_g2_standalone_parse_gate(T_PROG, "native", T_PROG, "1", "1", NULL, "1", &g) == 0 &&
          g.active == 0 && g.g2.g1.gate.effective_mode == NVMTL_G1_BACKEND_RADV,
          "Item302 standalone=1 respects NVMTL_NO_NATIVE_RENDER=1 kill switch");

    /* Critical display/compositor processes are refused fail-closed, including path-prefixed identity. */
    int all_critical_refused = 1;
    for (size_t i = 0; i < sizeof kCriticalProcs / sizeof kCriticalProcs[0]; i++) {
        char pathbuf[128];
        snprintf(pathbuf, sizeof pathbuf, "/usr/libexec/%s", kCriticalProcs[i]);
        const int rc1 = nvmtl_g2_standalone_parse_gate(kCriticalProcs[i], "native", kCriticalProcs[i],
                                                       NULL, "1", NULL, "1", &g);
        if (rc1 != 0 || g.active != 0 || g.standalone_requested != 1 || g.critical_process != 1) {
            fprintf(stderr, "Item302 critical process accepted: %s\n", kCriticalProcs[i]);
            all_critical_refused = 0;
            break;
        }
        const int rc2 = nvmtl_g2_standalone_parse_gate(pathbuf, "native", kCriticalProcs[i], NULL,
                                                       "1", NULL, "1", &g);
        if (rc2 != 0 || g.active != 0 || g.critical_process != 1) {
            fprintf(stderr, "Item302 path-prefixed critical process accepted: %s\n", pathbuf);
            all_critical_refused = 0;
            break;
        }
    }
    CHECK(all_critical_refused, "Item302 critical processes must fail closed");

    /* No identity at all fails closed even if an "unknown" allow token is supplied. */
    CHECK(nvmtl_g2_standalone_parse_gate(NULL, "native", "unknown", NULL, "1", NULL, "1", &g) == 0 &&
          g.active == 0 && g.critical_process == 1,
          "Item302 NULL progname fails closed with critical_process=1");

    /* Existing G2 snapshot is not mutated for a critical process when standalone is off. */
    CHECK(nvmtl_g2_standalone_parse_gate("WindowServer", "native", "WindowServer", NULL, "1", NULL,
                                         NULL, &g) == 0 && g.active == 0 && g.critical_process == 1 &&
          g.g2.active == 1,
          "Item302 standalone off preserves existing G2 snapshot even for critical identity");
}

int main(void)
{
    test_gate_contract();
    test_telemetry_and_format_stats();
    test_compiler_hook();
    test_wave14_format_srv_desc_parity();
    test_air_nir_bridge_gate_and_fail_closed();
    test_air_nir_bridge_real_dylib();
    test_wave15_multipass_real_dylib_bridge();
    test_wave15b_gfx_binding_parser();
    test_wave15b_realapp_real_dylib_bridge();
    test_wave15c_realapp_color_clear_real_register_shader();
    test_wave16_nm2_color_clears();
    test_wave16_nm2_mrt3_mrt4();
    test_wave16_nm2_vertex_formats();
    test_wave16_nm2_texture_breadth();
    test_wave16_nm2_interfaces_and_limits();
    test_success_nonindexed_triangle();
    test_indexed_draws();
    test_multi_draw();
    test_ge_pc_alloc_dynamic();
    test_split_release_mem_fence();
    test_color_formats();
    test_color_blend_and_write_masks();
    test_mrt_two_targets();
    test_mrt_validation();
    test_color_geometry_validation();
    test_depth_d32f();
    test_depth_stencil_state();
    test_raster_viewport_scissor();
    test_fail_closed_state_matrix();
    test_gate_off_variants();
    test_io_failures_and_attr_ring();
    test_success_variants();
    test_validate_ib_invariants();
    test_p10_3b_texture_binding();
    test_wave15_nm2_realapp_states();
    test_p10_3b_msaa4x_resolve();
    test_p10_3b_clear_actions();
    test_wave13_g2_depth_stencil_scenes();
    test_multi_pipeline_state_switch();
    test_multi_slot_buffers();
    test_vertex_descriptor_stage_in();
    test_w11_surface_backing_plan();
    test_w11_split_d32f_s8_encode();
    test_w11_zero_buf_tex_ps_and_uchar4_stage_in();
    test_w11_diagnostic_logging_and_errors();
    /* Wave 17B (Item 269) surgical offline fixes. */
    test_wave17b_vin_format_matrix();
    test_wave17b_vin_convert_unit();
    test_wave17b_tex_kind_gate_hook();
    test_wave17b_point_sprite_emit();
    test_wave17b_vdesc_conversion_encode();
    test_wave18a_two_draw_vfmt_aux_align();
    test_wave18a_tiled_depth_tex_seam();
    test_wave17b_case_c_event_only_blit_rec();
    test_wave17b_live_dylib_fixes();
    /* Wave 18B (Item 272) SceneKit breadth, per-draw Set-0 tables & refusal diagnostics. */
    test_wave18b_sparse_buffers_and_prune();
    test_wave18b_per_draw_texture_tables();
    test_wave18b_texture_shape_and_shadow_diag();
    test_wave18b_suppressed_refusal_log();
    test_wave18b_layout_sparse_buffers();
    /* Wave 18C (Item 273) G2 SPI_BARYC_CNTL whitelist, texture-view hardening, diagnostics. */
    test_wave18c_rejected_texture_log();
    /* Item 284: Private G2 mirror 16-byte/canonical/non-overflowing PS/VS validation. */
    test_g2_private_va_alignment();
    /* Item 285: explicit AIR/NIR arg_unused graphics buffer slots across validation + commit acquisition. */
    test_item285_unused_buffer_slots();
    /* Wave 19 / Item 292: deferred sampled-texture shape guard for SceneKit unused bound textures. */
    test_item292_deferred_texture_shape_guard();
    /* Wave 19 / Item 293: unused bound sampled textures excluded from commit acquisition and usage. */
    test_item293_unused_texture_commit_liveness();
    /* Wave 19 / Item 294: capture-only bounded NVMTL_RENDER_G2_LOG VS/PS buffer-binding diagnostic. */
    test_item294_binding_capture_diag();
    /* Wave 19 / Item 295: bounded indexed-draw IBO binding capture rows (additive, same gate/bound). */
    test_item295_index_buffer_binding_diag();
    /* Wave 19 / Item 296: SceneKit commonprofile-shaped VS/PS/IBO binding diagnostic model. */
    test_item296_scenekit_binding_diag_model();
    /* Wave 19 / Item 298: CPU-only synthetic SceneKit 1x cases 1B-1E (model, synthetic values only). */
    test_item298_scenekit_synthetic_cases_1b_1e();
    /* Item 302 stage 1 / Item 301 PR1: default-OFF NVMTL_RENDER_G2_STANDALONE gate contract (unwired). */
    test_item302_standalone_gate_contract();

    printf("test_native_render_g2_runtime: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
