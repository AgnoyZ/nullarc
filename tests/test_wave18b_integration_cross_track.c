/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: MIT
 *
 * tests/test_wave18b_integration_cross_track.c - Wave 18B integration (Item 272) offline cross-track
 * harness: exercises the combined NVMTL_G2_DRAW_HAS_PS_DESC_TABLE (Track A) +
 * NVMTL_MP_HAS_LAST_FAIL_MASK (Track A) + per-draw texture snapshot / pipeline-switch runtime
 * (Track B) + FC gate parity (Track C) path end-to-end.
 *
 * Covers:
 *   1. Shared contract markers: NVMTL_G2_DRAW_HAS_PS_DESC_TABLE == 1, NVMTL_MP_HAS_LAST_FAIL_MASK == 1,
 *      frozen 13 G2 fallback buckets.
 *   2. Direct G2 emitter: 7-draw pass with per-draw PS Set-0 table VAs and a pipeline switch at draw 5
 *      (both ps_nb=0 table-at-PS_0 and ps_nb=1 table-at-PS_0+8 layouts). Verifies each draw's active PS
 *      program and Set-0 table pair, ordering (PS program before table on the switch draw), and that
 *      a non-textured PS with a 4B-aligned high-window buffer BDA still validates.
 *   3. Multipass unified IB (compare_sampler_shadow + gfx_tex_ext_formats mirror):
 *        Pass 1: D32F depth LoadActionClear (host fill bridge) + color, non-textured solid PS bound at a
 *                4B-aligned fragment-buffer offset (exercises the raw-validator false-positive fix).
 *        Pass 2: color LoadActionClear (G0 clear prefix) + 7 draws / 7 distinct textures (slot 0) across
 *                two textured PS pipelines (pipeline switch at draw 5) -> 7 distinct 64B-aligned Set-0
 *                table VAs + per-draw PS program switches.
 *        Pass 3: color LoadActionClear (G0 clear prefix) + 1 draw sampling Pass 2's RGBA16F color.
 *      Verifies 3 G2 passes, 2 clear prefixes, depth-RT dependency edges (samples_prior_rt), unified
 *      IB multipass + G2 validators, and the emitted per-draw Set-0 table VA / PS pipeline sequence.
 *   4. Multipass refusal diagnostics: exact nvmtl_mp_last_fail_mask() + NVMTL_RENDER_G2_LOG=1
 *      "nvmtl-g2: mp-refuse mp_mask=... pass=N reason=..." line with commit-site pass attribution;
 *      nvmtl_g2_runtime_log_line() emission.
 *   5. G1/G2 function-constant gate parity across the frozen (PHASE15, FC) matrix.
 *
 * Strictly offline: ZERO IOKit calls, ZERO Metal/Vulkan calls, ZERO GPU submissions.
 */
#include <inttypes.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "nvmtl_air_nir_abi.h"
#include "nvmtl_air_nir_loader.h"
#include "nvmtl_native_render_multipass.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                             \
    do {                                                                             \
        if (cond) {                                                                  \
            g_pass++;                                                                \
        } else {                                                                     \
            g_fail++;                                                                \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));        \
        }                                                                            \
    } while (0)

/* ---- Fixture Constants ------------------------------------------------------------------------------------------- */

#define CT_PROG             "nvmtl_w18b_x"
#define CT_VS_ISA_VA        0x000100010000ull
#define CT_ATTR_RING_VA     0xFFFF800000100000ull
#define CT_ATTR_RING_BYTES  NVMTL_G2_ATTR_RING_DEFAULT_BYTES
#define CT_SET0_VA          0xFFFF800000200000ull
#define CT_SET0_CAP         16384u
#define CT_SCRATCH_VA       0x000100800000ull
#define CT_FENCE_VA         0x000100A00000ull
#define CT_FENCE_SEQ        0x1122334455667788ull

#define CT_RT_P1_VA         0xFFFF800000400000ull
#define CT_RT_P1_VA_A       0x000100400000ull
#define CT_RT_P2_VA         0xFFFF800000420000ull
#define CT_RT_P2_VA_A       0x000100420000ull
#define CT_RT_P3_VA         0xFFFF800000440000ull
#define CT_RT_P3_VA_A       0x000100440000ull
#define CT_TEX_BASE_VA      0xFFFF800000500000ull
#define CT_TEX_BASE_VA_A    0x000100500000ull
#define CT_D32F_VA          0xFFFF800000800000ull
#define CT_D32F_VA_A        0x000100800000ull
#define CT_VBO_VA           0xFFFF800000300000ull
#define CT_VBO_VA_A         0x000100300000ull
#define CT_FBO_VA           0xFFFF800000310000ull
#define CT_FBO_VA_A         0x000100310000ull
#define CT_IBO_VA           0xFFFF800000320000ull
#define CT_IBO_VA_A         0x000100320000ull

#define CT_NATIVE_VB        ((void *)(uintptr_t)0x11111111u)
#define CT_NATIVE_FB        ((void *)(uintptr_t)0x22222222u)
#define CT_NATIVE_IB        ((void *)(uintptr_t)0x33333333u)
#define CT_NATIVE_RT0       ((void *)(uintptr_t)0x44444444u)
#define CT_NATIVE_RT1       ((void *)(uintptr_t)0x46464646u)
#define CT_NATIVE_RT2       ((void *)(uintptr_t)0x47474747u)
#define CT_NATIVE_D32F      ((void *)(uintptr_t)0x55555555u)

/* Direct-emitter G2 pass constants (mirror tests/test_native_render_g2.c). */
#define CT_G2_VS_ISA_VA     0x000100010000ull
#define CT_G2_PS_ISA_A      0x000100020000ull
#define CT_G2_PS_ISA_B      0x000100028000ull
#define CT_G2_VS_UBO_VA     0x000100030000ull
#define CT_G2_PS_UBO_VA     0x000100031000ull
#define CT_G2_VBO_VA        0x000100040000ull
#define CT_G2_IBO_VA        0x000100050000ull
#define CT_G2_RT0_VA        0x000100100000ull
#define CT_G2_ATTR_RING_VA  0xFFFF800000200000ull

/* ---- Mock Graphics ABI v2 Compiler Hook -------------------------------------------------------------------------- */

typedef struct {
    int calls;
    int vs_calls;
    int tex_calls;
    int depth_calls;
    int solid_calls;
} ct_compile_ctx;

static int ct_make_isa(uint8_t **out_isa, uint32_t *out_bytes, uint32_t stage)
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

static int ct_mock_compile(const char *air, uint32_t stage, int allow_textures,
                           nvmtl_g1_runtime_compiled_shader *out, void *vctx)
{
    ct_compile_ctx *c = (ct_compile_ctx *)vctx;
    if (!c || !out) return -1;
    c->calls++;
    memset(out, 0, sizeof *out);
    out->stage = stage;
    out->wave_size = 32u;
    out->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    out->has_binding_map = 1u;
    out->buffer_binding[0] = 0u;

    if (stage == NULLARC_AIR_NIR_STAGE_VERTEX) {
        c->vs_calls++;
        out->rsrc1 = 0x082C0003u;
        out->rsrc2 = 0x0000000Du; /* SCRATCH_EN=1 */
        out->rsrc3 = 0x003FFFFFu;
        out->rsrc4 = 0x03800001u;
        out->scratch_bytes_per_wave = 2304u;
        out->user_sgprs = 6u; /* 2-dw UBO BDA + 4-dw attr_ring V# */
        out->num_inputs = 0u;
        out->num_outputs = 1u;
        out->spi_vs_out_config = NVMTL_S_0286C4_VS_EXPORT_COUNT(0u);
        out->spi_shader_pos_format = 4u;
        out->vs_param_exports = 1u;
        out->vs_has_attr_ring = 1u;
        out->attr_ring_sgpr_offset = 2u;
        out->n_buffers = 1u;
        return ct_make_isa(&out->isa, &out->isa_bytes, stage);
    }
    const int is_tex = air != NULL && strcmp(air, "air:ps-tex") == 0;
    const int is_depth = air != NULL && strcmp(air, "air:ps-depth") == 0;
    if (allow_textures && (is_tex || is_depth)) {
        if (is_tex) c->tex_calls++; else c->depth_calls++;
        out->rsrc1 = is_depth ? 0x022CC003u : 0x022CC001u;
        out->rsrc2 = 0x00000009u;
        out->rsrc3 = 0x007F003Fu;
        out->rsrc4 = 0x00040000u;
        out->scratch_bytes_per_wave = 1024u;
        out->user_sgprs = 4u; /* 1 PS buffer BDA + Set-0 table pair at offset 2 */
        out->spi_ps_input_ena = 0x00000002u;
        out->spi_ps_input_addr = 0x00000002u;
        out->spi_ps_in_control = 0x00008001u;
        out->spi_shader_col_format = 4u;
        out->cb_shader_mask = 0xFu;
        out->spi_baryc_cntl = NVMTL_G1_SPI_BARYC_CNTL_SAMPLE_LOC;
        out->db_shader_control = NVMTL_G1_DB_SHADER_Z_ORDER_EARLY_LATE;
        out->spi_ps_input_cntl_count = 1u;
        out->spi_ps_input_cntl[0] = 0u;
        out->has_textures = 1u;
        out->n_textures = 1u;
        out->n_samplers = 1u;
        out->tex_slot_count = 2u;
        out->tex_slots[0].kind = NVMTL_G1_TEX_SLOT_KIND_TEXTURE_2D;
        out->tex_slots[0].metal_index = 0u;
        out->tex_slots[1].kind = NVMTL_G1_TEX_SLOT_KIND_SAMPLER;
        out->tex_slots[1].metal_index = 0u;
        out->desc_table_sgpr_offset = 2u;
        out->n_buffers = 1u;
        return ct_make_isa(&out->isa, &out->isa_bytes, stage);
    }
    /* Shared solid PS metadata (non-textured, 1 PS buffer BDA). */
    c->solid_calls++;
    out->rsrc1 = 0x002C0001u;
    out->rsrc2 = 0x00000004u;
    out->rsrc3 = 0x007F003Fu;
    out->rsrc4 = 0x00020000u;
    out->scratch_bytes_per_wave = 0u;
    out->user_sgprs = 2u;
    out->spi_ps_input_ena = 0x00000002u;
    out->spi_ps_input_addr = 0x00000002u;
    out->spi_ps_in_control = 0x00008000u;
    out->spi_shader_col_format = 4u;
    out->cb_shader_mask = 0xFu;
    out->spi_baryc_cntl = NVMTL_G1_SPI_BARYC_CNTL_SAMPLE_LOC;
    out->db_shader_control = NVMTL_G1_DB_SHADER_Z_ORDER_EARLY_LATE;
    out->desc_table_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    out->n_buffers = 1u;
    return ct_make_isa(&out->isa, &out->isa_bytes, stage);
}

/* ---- Mock Submit / Fill IO --------------------------------------------------------------------------------------- */

typedef struct {
    int submit_calls;
    int fill_calls;
    uint64_t fill_bytes;
    uint64_t next_isa_va;
    uint64_t next_seqno;
    uint32_t *last_ib;
    uint32_t last_ib_dwords;
} ct_submit_ctx;

static int ct_mock_register_isa(void *ctx, const uint32_t *isa, uint32_t dwords, uint64_t *out_va)
{
    ct_submit_ctx *m = (ct_submit_ctx *)ctx;
    if (!m || !isa || dwords == 0u || !out_va) return -1;
    *out_va = m->next_isa_va;
    m->next_isa_va += 0x10000ull;
    return 0;
}

static int ct_mock_alloc_scratch(void *ctx, uint32_t bpw, uint32_t waves,
                                 uint64_t *out_va, uint32_t *out_bytes)
{
    (void)ctx;
    if (!out_va || !out_bytes || bpw == 0u || waves == 0u) return -1;
    const uint64_t need = (uint64_t)bpw * (uint64_t)waves;
    if (need > 0x7FFFFFFFull) return -1;
    *out_va = CT_SCRATCH_VA;
    *out_bytes = (uint32_t)need;
    return 0;
}

static int ct_mock_submit_ib(void *ctx, const uint32_t *ib, uint32_t dwords,
                             const uint64_t *poison_va, const uint64_t *poison_size, uint32_t n_poison,
                             uint64_t *out_seqno)
{
    ct_submit_ctx *m = (ct_submit_ctx *)ctx;
    (void)poison_va; (void)poison_size; (void)n_poison;
    m->submit_calls++;
    if (!ib || dwords < 2u || !out_seqno) return -1;
    free(m->last_ib);
    m->last_ib = (uint32_t *)malloc((size_t)dwords * sizeof(uint32_t));
    if (!m->last_ib) return -1;
    memcpy(m->last_ib, ib, (size_t)dwords * sizeof(uint32_t));
    m->last_ib_dwords = dwords;
    *out_seqno = m->next_seqno++;
    return 0;
}

static int ct_mock_fill_native(void *ctx, void *native_buf, uint64_t byte_offset, uint64_t bytes,
                               uint32_t elem_bytes, uint32_t pattern)
{
    ct_submit_ctx *m = (ct_submit_ctx *)ctx;
    if (!m || !native_buf || elem_bytes == 0u) return -1;
    (void)byte_offset; (void)pattern;
    m->fill_calls++;
    m->fill_bytes += bytes;
    return 0;
}

/* ---- Capture Builders -------------------------------------------------------------------------------------------- */

static nvmtl_g1_surface_desc ct_make_tex(uint64_t va_b, uint64_t va_a, nvmtl_g1_pixel_format fmt,
                                         uint32_t pitch, uint64_t alloc, nvmtl_g1_surface_tiling tiling)
{
    nvmtl_g1_surface_desc s;
    memset(&s, 0, sizeof s);
    s.surface_id = 21u;
    s.vmid_b_va = va_b;
    s.vmid_a_va = va_a;
    s.width = 64u;
    s.height = 64u;
    s.row_pitch_bytes = pitch;
    s.alloc_bytes = alloc;
    s.mip_count = 1u;
    s.array_length = 1u;
    s.sample_count = 1u;
    s.format = fmt;
    s.tiling = tiling;
    s.tex_type = NVMTL_G1_TEX_2D;
    s.last_owner = NVMTL_G1_OWNER_NATIVE;
    return s;
}

static void ct_add_rt(nvmtl_g2_runtime_capture *cap, uint32_t idx, uint64_t va, uint64_t va_a,
                      uint32_t mtl_fmt, uint32_t pitch, void *native_buf, int load_clear)
{
    nvmtl_g2_runtime_color_attachment ca;
    memset(&ca, 0, sizeof ca);
    ca.gpu_va = va;
    ca.vmid_a_va = va_a;
    ca.vmid_a_bytes = 64ull * pitch;
    ca.native_buf = native_buf;
    ca.native_buf_va = va;
    ca.native_buf_size = 64ull * pitch;
    ca.width = 64u;
    ca.height = 64u;
    ca.pitch_bytes = pitch;
    ca.format = mtl_fmt;
    ca.sample_count = 1u;
    ca.load_action = load_clear ? NVMTL_G2_MTL_LOAD_CLEAR : NVMTL_G2_MTL_LOAD_DONT_CARE;
    ca.store_action = NVMTL_G2_MTL_STORE_STORE;
    ca.clear_color[0] = 0.0f;
    ca.clear_color[1] = 0.0f;
    ca.clear_color[2] = 0.0f;
    ca.clear_color[3] = 1.0f;
    nvmtl_g2_runtime_capture_set_color_attachment(cap, idx, &ca);
}

static void ct_bind_common_buffers(nvmtl_g2_runtime_capture *cap, uint64_t fbo_va, uint64_t fbo_va_a,
                                   uint64_t fbo_off)
{
    nvmtl_g2_runtime_capture_set_vertex_buffer(cap, 0u, CT_VBO_VA, CT_VBO_VA_A,
                                               CT_NATIVE_VB, 4096ull, 0ull, 16u);
    nvmtl_g2_runtime_capture_set_fragment_buffer(cap, 0u, fbo_va, fbo_va_a,
                                                 CT_NATIVE_FB, 256ull, fbo_off);
}

static void ct_record_draw(nvmtl_g2_runtime_capture *cap, int indexed)
{
    nvmtl_g2_runtime_draw_desc dd;
    memset(&dd, 0, sizeof dd);
    dd.mtl_prim_type = NVMTL_G2_MTL_PRIM_TRIANGLE;
    dd.instance_count = 1u;
    dd.vertex_count = 3u;
    if (indexed) {
        dd.indexed = 1;
        dd.mtl_index_type = NVMTL_G2_MTL_INDEX_UINT16;
        dd.index_count = 6u;
        dd.ibo_va_b = CT_IBO_VA;
        dd.ibo_va_a = CT_IBO_VA_A;
        dd.ibo_buf_size = 1024ull;
        dd.ibo_offset = 0ull;
        dd.ibo_native_buf = CT_NATIVE_IB;
    }
    nvmtl_g2_runtime_capture_record_draw(cap, &dd);
}

static nvmtl_g2_runtime_pipeline ct_pipe_1rt(uint32_t color_mtl_fmt)
{
    nvmtl_g2_runtime_pipeline pd;
    memset(&pd, 0, sizeof pd);
    pd.color_attachment_count = 1u;
    pd.sample_count = 1u;
    pd.color_pixel_format[0] = color_mtl_fmt;
    pd.color_write_mask[0] = 0xFu;
    return pd;
}

/* Pass 1 mirror (compare_sampler_shadow): D32F depth LoadActionClear (host fill bridge) + BGRA8 color,
 * non-textured solid PS with the fragment buffer bound at a 4B-aligned (not 64B-aligned) offset. */
static nvmtl_g2_runtime_capture *ct_make_pass1(void)
{
    nvmtl_g2_runtime_capture *cap = nvmtl_g2_runtime_capture_create();
    if (!cap) return NULL;
    nvmtl_g2_runtime_capture_set_pass_info(cap, 1u, 1, 0, 0, 64u, 64u, 1u, 0, 0);
    ct_add_rt(cap, 0u, CT_RT_P1_VA, CT_RT_P1_VA_A, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM,
              256u, CT_NATIVE_RT0, 0);

    nvmtl_g2_runtime_depth_attachment da;
    memset(&da, 0, sizeof da);
    da.present = 1;
    da.z_gpu_va = CT_D32F_VA;
    da.z_vmid_a_va = CT_D32F_VA_A;
    da.z_vmid_a_bytes = 65536ull;
    da.z_native_buf = CT_NATIVE_D32F;
    da.z_native_buf_va = CT_D32F_VA;
    da.z_native_buf_size = 65536ull;
    da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
    da.width = 64u;
    da.height = 64u;
    da.sample_count = 1u;
    da.load_action = NVMTL_G2_MTL_LOAD_CLEAR;
    da.store_action = NVMTL_G2_MTL_STORE_STORE;
    da.stencil_load_action = NVMTL_G2_MTL_LOAD_DONT_CARE;
    da.stencil_store_action = NVMTL_G2_MTL_STORE_DONT_CARE;
    da.clear_depth = 1.0f;
    nvmtl_g2_runtime_capture_set_depth_attachment(cap, &da);

    nvmtl_g2_runtime_pipeline pd = ct_pipe_1rt(NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM);
    nvmtl_g2_runtime_capture_set_pipeline(cap, &pd, "vs_air", "air:ps-solid");

    nvmtl_g2_runtime_depth_stencil ds;
    memset(&ds, 0, sizeof ds);
    ds.depth_write_enable = 1u;
    ds.depth_compare_function = NVMTL_G2_MTL_CMP_LEQUAL;
    nvmtl_g2_runtime_capture_set_depth_stencil(cap, &ds);

    /* Fragment buffer at +4: 4B-aligned high-window VMID-B BDA (valid PS buffer offset). */
    ct_bind_common_buffers(cap, CT_FBO_VA + 4ull, CT_FBO_VA_A + 4ull, 4ull);
    ct_record_draw(cap, 1);
    nvmtl_g2_runtime_capture_end(cap);
    return cap;
}

/* Pass 2 mirror (gfx_tex_ext_formats Pass C + compare_sampler_shadow sample): color LoadActionClear
 * (G0 clear prefix), 7 draws / 7 distinct slot-0 textures across two textured PS pipelines with the
 * pipeline switch at draw 5. Draw 0 samples Pass 1's tiled D32F depth plane. */
static nvmtl_g2_runtime_capture *ct_make_pass2(void)
{
    nvmtl_g2_runtime_capture *cap = nvmtl_g2_runtime_capture_create();
    if (!cap) return NULL;
    nvmtl_g2_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    ct_add_rt(cap, 0u, CT_RT_P2_VA, CT_RT_P2_VA_A, NVMTL_G2_MTL_PIXEL_FORMAT_RGBA16_FLOAT,
              512u, CT_NATIVE_RT1, 1);

    nvmtl_g2_runtime_pipeline pd = ct_pipe_1rt(NVMTL_G2_MTL_PIXEL_FORMAT_RGBA16_FLOAT);
    nvmtl_g2_runtime_capture_set_pipeline(cap, &pd, "vs_air", "air:ps-tex");

    nvmtl_g1_sampler_desc samp;
    memset(&samp, 0, sizeof samp);
    samp.min_filter = NVMTL_G1_FILTER_NEAREST;
    samp.mag_filter = NVMTL_G1_FILTER_NEAREST;
    samp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    samp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    samp.max_anisotropy = 1u;
    nvmtl_g2_runtime_capture_set_frag_sampler(cap, 0u, &samp);

    ct_bind_common_buffers(cap, CT_FBO_VA, CT_FBO_VA_A, 0ull);

    for (uint32_t i = 0u; i < 7u; i++) {
        if (i == 5u) nvmtl_g2_runtime_capture_set_pipeline(cap, &pd, "vs_air", "air:ps-depth");
        if (i == 0u) {
            /* Pass 1's SW_64KB_Z_X D32F depth plane sampled through the tiled-depth T# seam. */
            nvmtl_g1_surface_desc td = ct_make_tex(CT_D32F_VA, CT_D32F_VA_A, NVMTL_G1_FMT_OTHER,
                                                   0u, 65536ull, NVMTL_G1_TILING_TILED_64KB_Z_X);
            nvmtl_g2_runtime_capture_set_frag_texture_ex(cap, 0u, &td,
                                                         (uint32_t)NVMTL_GFX11_TEX_FMT_D32_FLOAT);
        } else {
            nvmtl_g1_surface_desc ts = ct_make_tex(CT_TEX_BASE_VA + (uint64_t)(i - 1u) * 0x10000ull,
                                                   CT_TEX_BASE_VA_A + (uint64_t)(i - 1u) * 0x10000ull,
                                                   NVMTL_G1_FMT_BGRA8_UNORM, 256u, 64ull * 256ull,
                                                   NVMTL_G1_TILING_LINEAR_BUFFER);
            nvmtl_g2_runtime_capture_set_frag_texture(cap, 0u, &ts);
        }
        ct_record_draw(cap, 0);
    }
    nvmtl_g2_runtime_capture_end(cap);
    return cap;
}

/* Pass 3 mirror: color LoadActionClear (G0 clear prefix), 1 draw sampling Pass 2's RGBA16F color. */
static nvmtl_g2_runtime_capture *ct_make_pass3(int ineligible)
{
    nvmtl_g2_runtime_capture *cap = nvmtl_g2_runtime_capture_create();
    if (!cap) return NULL;
    nvmtl_g2_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    ct_add_rt(cap, 0u, CT_RT_P3_VA, CT_RT_P3_VA_A, NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM,
              256u, CT_NATIVE_RT2, 1);

    nvmtl_g2_runtime_pipeline pd = ct_pipe_1rt(NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM);
    nvmtl_g2_runtime_capture_set_pipeline(cap, &pd, "vs_air", "air:ps-tex");

    nvmtl_g1_sampler_desc samp;
    memset(&samp, 0, sizeof samp);
    samp.min_filter = NVMTL_G1_FILTER_NEAREST;
    samp.mag_filter = NVMTL_G1_FILTER_NEAREST;
    samp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    samp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    samp.max_anisotropy = 1u;
    nvmtl_g2_runtime_capture_set_frag_sampler(cap, 0u, &samp);

    ct_bind_common_buffers(cap, CT_FBO_VA, CT_FBO_VA_A, 0ull);

    nvmtl_g1_surface_desc ts = ct_make_tex(CT_RT_P2_VA, CT_RT_P2_VA_A, NVMTL_G1_FMT_RGBA16_FLOAT,
                                           512u, 64ull * 512ull, NVMTL_G1_TILING_LINEAR_BUFFER);
    nvmtl_g2_runtime_capture_set_frag_texture(cap, 0u, &ts);
    ct_record_draw(cap, 0);
    if (ineligible) nvmtl_g2_runtime_capture_note_ineligible(cap, NVMTL_G2_FB_UNSUPPORTED_STATE);
    nvmtl_g2_runtime_capture_end(cap);
    return cap;
}

/* ---- IB Walk Helpers --------------------------------------------------------------------------------------------- */

typedef struct {
    uint64_t pgm_lo_ps;
    uint64_t ps_ud[NVMTL_GFX11_MAX_USER_SGPRS];
    uint32_t ps_ud_seen;
    uint32_t draw_count;
    uint64_t draw_pgm_lo[NVMTL_G2_MAX_DRAWS * 2u];
    uint64_t draw_tbl_va[NVMTL_G2_MAX_DRAWS * 2u];
    uint32_t draw_tbl_off[NVMTL_G2_MAX_DRAWS * 2u];
    uint32_t max_draws;
} ct_ib_trace;

static void ct_trace_ib(const uint32_t *ib, size_t ndw, uint32_t table_sgpr_off, ct_ib_trace *t)
{
    memset(t, 0, sizeof *t);
    t->max_draws = NVMTL_G2_MAX_DRAWS * 2u;
    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t pay = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (pay > ndw - pos - 1u) break;
        if (op == NVMTL_GFX11_PKT3_SET_SH_REG && pay >= 2u) {
            const uint32_t base = NVMTL_GFX11_SH_REG_BASE + ((ib[pos + 1u] & 0xFFFFu) << 2);
            const uint32_t nv = pay - 1u;
            for (uint32_t i = 0u; i < nv; i++) {
                const uint32_t r = base + i * 4u;
                const uint32_t v = ib[pos + 2u + i];
                if (r == NVMTL_R_00B020_SPI_SHADER_PGM_LO_PS) t->pgm_lo_ps = v;
                if (r >= NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 &&
                    r < NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + NVMTL_GFX11_MAX_USER_SGPRS * 4u) {
                    const uint32_t k = (r - NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0) / 4u;
                    t->ps_ud[k] = v;
                    t->ps_ud_seen |= (1u << k);
                }
            }
        } else if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO || op == NVMTL_G2_PKT3_DRAW_INDEX_2) {
            if (t->draw_count < t->max_draws) {
                const uint32_t idx = t->draw_count;
                t->draw_pgm_lo[idx] = t->pgm_lo_ps;
                t->draw_tbl_off[idx] = table_sgpr_off;
                const uint32_t lo = (table_sgpr_off + 1u <= NVMTL_GFX11_MAX_USER_SGPRS)
                                        ? (uint32_t)t->ps_ud[table_sgpr_off] : 0u;
                const uint32_t hi = (table_sgpr_off + 2u <= NVMTL_GFX11_MAX_USER_SGPRS)
                                        ? (uint32_t)t->ps_ud[table_sgpr_off + 1u] : 0u;
                t->draw_tbl_va[idx] = ((uint64_t)hi << 32) | (uint64_t)lo;
            }
            t->draw_count++;
        }
        pos += 1u + pay;
    }
}

/* ---- Direct G2 Emitter Fixture (mirrors tests/test_native_render_g2.c) ------------------------------------------- */

static nvmtl_g2_draw_t ct_base_draw(uint32_t mrt_count)
{
    nvmtl_g2_draw_t d;
    memset(&d, 0, sizeof d);
    d.vs.isa_va = CT_G2_VS_ISA_VA;
    d.vs.wave_size = 32u;
    d.vs.rsrc1 = 0x082C0003u;
    d.vs.rsrc2 = 0x00000014u;
    d.vs.rsrc3 = 0x003FFFFDu;
    d.vs.rsrc4 = 0x01BF0001u;
    d.vs.vs_param_exports = 2u;
    d.vs.ubo_va = CT_G2_VS_UBO_VA;
    d.vs.user_sgpr_count = 12u;

    d.ps.isa_va = CT_G2_PS_ISA_A;
    d.ps.wave_size = 32u;
    d.ps.rsrc1 = 0x002C0001u;
    d.ps.rsrc2 = 0x00000004u;
    d.ps.rsrc3 = 0x007F003Fu;
    d.ps.rsrc4 = 0x00020000u;
    d.ps.spi_ps_input_ena = NVMTL_S_0286CC_PERSP_CENTER_ENA(1u);
    d.ps.spi_ps_input_addr = NVMTL_S_0286CC_PERSP_CENTER_ENA(1u);
    d.ps.num_interp = 2u;
    d.ps.n_ps_input_cntl = 2u;
    d.ps.ps_input_cntl[0] = 0u;
    d.ps.ps_input_cntl[1] = 1u;
    d.ps.ubo_va = CT_G2_PS_UBO_VA;
    d.ps.user_sgpr_count = 2u;

    uint32_t col_fmt = 0u, sh_mask = 0u;
    for (uint32_t i = 0u; i < mrt_count; i++) {
        col_fmt |= (NVMTL_V_028714_SPI_SHADER_FP16_ABGR << (i * 4u));
        sh_mask |= (0xFu << (i * 4u));
    }
    d.ps.spi_shader_col_format = col_fmt;
    d.ps.cb_shader_mask = sh_mask;

    d.prim_type = NVMTL_G2_PRIM_TRILIST;
    d.vbo_count = 1u;
    d.vbos[0].gpu_va = CT_G2_VBO_VA;
    d.vbos[0].size_bytes = 4096u;
    d.vbos[0].stride_bytes = 32u;
    d.vbos[0].format = NVMTL_G2_VBO_FMT_R32G32B32A32_FLOAT;
    d.index_type = NVMTL_G2_INDEX_NONE;
    d.vertex_or_index_count = 3u;
    d.instance_count = 1u;
    return d;
}

static nvmtl_g2_pass_desc_t ct_base_pass(const nvmtl_g2_draw_t *draw)
{
    nvmtl_g2_pass_desc_t p;
    memset(&p, 0, sizeof p);
    p.color_target_count = 1u;
    memset(&p.color_targets[0], 0, sizeof p.color_targets[0]);
    p.color_targets[0].gpu_va = CT_G2_RT0_VA;
    p.color_targets[0].width = 64u;
    p.color_targets[0].height = 64u;
    p.color_targets[0].pitch_bytes = 256u;
    p.color_targets[0].format = NVMTL_G2_COLOR_FMT_RGBA8_UNORM;
    p.color_targets[0].blend = NVMTL_G2_BLEND_OPAQUE;
    p.color_targets[0].write_mask = 0xFu;
    p.depth_target.format = NVMTL_G2_DEPTH_FMT_NONE;
    p.sample_count = 1u;
    p.viewport.width = 64.0f;
    p.viewport.height = 64.0f;
    p.viewport.max_depth = 1.0f;
    p.raster.cull_mode = NVMTL_G2_CULL_BACK;
    p.raster.front_face = NVMTL_G2_FRONT_FACE_CCW;
    p.attr_ring_va = CT_G2_ATTR_RING_VA;
    p.attr_ring_bytes = NVMTL_G2_ATTR_RING_DEFAULT_BYTES;
    p.fence_va = CT_FENCE_VA;
    p.fence_seq = CT_FENCE_SEQ;
    p.draw_count = 1u;
    p.draws = draw;
    return p;
}

/* ---- Tests ------------------------------------------------------------------------------------------------------- */

static void test_shared_contract_markers(void)
{
    CHECK(NVMTL_G2_DRAW_HAS_PS_DESC_TABLE == 1,
          "shared contract NVMTL_G2_DRAW_HAS_PS_DESC_TABLE == 1");
    CHECK(NVMTL_MP_HAS_LAST_FAIL_MASK == 1,
          "shared contract NVMTL_MP_HAS_LAST_FAIL_MASK == 1");
    CHECK(NVMTL_MP_HAS_NOTE_SKIP_REASON == 1,
          "shared contract NVMTL_MP_HAS_NOTE_SKIP_REASON == 1 (Wave 18C)");
    CHECK(NVMTL_G2_FB_REASON_COUNT == 13 && NVMTL_MP_FB_REASON_COUNT == 9,
          "frozen fallback bucket counts (G2 13, MP 9) preserved");
}

static void test_direct_g2_pipeline_switch_and_per_draw_tables(void)
{
    uint32_t storage[16384];
    nvmtl_gfx11_ib ib;
    nvmtl_g2_eligibility_t elig;
    nvmtl_g2_validate_info_t vinfo;
    ct_ib_trace tr;
    const uint64_t tbl_base = 0xFFFF800000300000ull;

    /* Case A: 7 draws, no PS buffers (table at PS_0), pipeline switch at draw 5. */
    {
        nvmtl_g2_draw_t draws[7];
        for (uint32_t i = 0u; i < 7u; i++) {
            draws[i] = ct_base_draw(1u);
            draws[i].ps.n_buffers = 0u;
            draws[i].ps.ubo_va = 0ull;
            draws[i].ps.user_sgpr_count = 2u;
            draws[i].ps_uses_textures = 1;
            draws[i].ps_desc_table_va = tbl_base + (uint64_t)i * 64ull;
            draws[i].ps_desc_table_dirty = 0u;
            if (i >= 5u) {
                draws[i].ps.isa_va = CT_G2_PS_ISA_B;
                draws[i].ps.rsrc1 = 0x022CC003u;
            }
        }
        nvmtl_g2_pass_desc_t p = ct_base_pass(&draws[0]);
        p.draw_count = 7u;
        p.draws = draws;
        p.n_frag_textures = 1u;
        p.n_frag_samplers = 1u;
        p.set0_table_va = tbl_base;

        elig = nvmtl_g2_classify_pass(&p);
        CHECK(elig.eligible && elig.reject_mask == 0u,
              "W18B-INT direct 7-draw pipeline-switch pass is eligible");
        nvmtl_gfx11_ib_init(&ib, storage, sizeof storage / sizeof storage[0]);
        CHECK(nvmtl_g2_emit_pass(&ib, &p, &elig) == NVMTL_G2_OK,
              "W18B-INT direct 7-draw pipeline-switch pass emits and self-validates");
        CHECK(nvmtl_g2_validate_ib(ib.buf, ib.ndw, 1, &vinfo) == NVMTL_G2_OK,
              "W18B-INT G2 validator accepts per-draw table VAs across a pipeline switch");

        ct_trace_ib(ib.buf, ib.ndw, 0u, &tr);
        CHECK(tr.draw_count == 7u, "W18B-INT direct pass emitted 7 draws");
        uint32_t tbl_ok = 0u, pgm_ok = 0u;
        for (uint32_t i = 0u; i < 7u && i < tr.draw_count; i++) {
            if (tr.draw_tbl_va[i] == tbl_base + (uint64_t)i * 64ull) tbl_ok++;
            const uint32_t exp_lo = (uint32_t)(draws[i].ps.isa_va >> 8);
            if (tr.draw_pgm_lo[i] == exp_lo) pgm_ok++;
        }
        CHECK(tbl_ok == 7u, "W18B-INT each draw observes its exact per-draw Set-0 table VA at PS_0");
        CHECK(pgm_ok == 7u, "W18B-INT pipeline switch (draws 0..4 vs 5..6) programs the active PS ISA");
    }

    /* Case B: 7 draws with 1 PS buffer BDA (table at PS_0+8), pipeline switch at draw 5. */
    {
        nvmtl_g2_draw_t draws[7];
        const uint64_t ps_buf = 0xFFFF800000310004ull; /* 4B-aligned, NOT 64B-aligned */
        for (uint32_t i = 0u; i < 7u; i++) {
            draws[i] = ct_base_draw(1u);
            draws[i].ps.n_buffers = 1u;
            draws[i].ps.buffer_vas[0] = ps_buf;
            draws[i].ps.ubo_va = ps_buf;
            draws[i].ps.user_sgpr_count = 4u;
            draws[i].ps_uses_textures = 1;
            draws[i].ps_desc_table_va = tbl_base + 0x400ull + (uint64_t)i * 64ull;
            draws[i].ps_desc_table_dirty = 0u;
            if (i >= 5u) {
                draws[i].ps.isa_va = CT_G2_PS_ISA_B;
                draws[i].ps.rsrc1 = 0x022CC003u;
            }
        }
        nvmtl_g2_pass_desc_t p = ct_base_pass(&draws[0]);
        p.draw_count = 7u;
        p.draws = draws;
        p.n_frag_textures = 1u;
        p.n_frag_samplers = 1u;
        p.set0_table_va = tbl_base + 0x400ull;

        elig = nvmtl_g2_classify_pass(&p);
        CHECK(elig.eligible && elig.reject_mask == 0u,
              "W18B-INT buffer+table pipeline-switch pass is eligible");
        nvmtl_gfx11_ib_init(&ib, storage, sizeof storage / sizeof storage[0]);
        CHECK(nvmtl_g2_emit_pass(&ib, &p, &elig) == NVMTL_G2_OK,
              "W18B-INT buffer+table pipeline-switch pass emits and self-validates");
        ct_trace_ib(ib.buf, ib.ndw, 2u, &tr);
        CHECK(tr.draw_count == 7u, "W18B-INT buffer+table pass emitted 7 draws");
        uint32_t tbl_ok = 0u, buf_ok = 0u, pgm_ok = 0u;
        for (uint32_t i = 0u; i < 7u && i < tr.draw_count; i++) {
            if (tr.draw_tbl_va[i] == tbl_base + 0x400ull + (uint64_t)i * 64ull) tbl_ok++;
            const uint32_t exp_lo = (uint32_t)(draws[i].ps.isa_va >> 8);
            if (tr.draw_pgm_lo[i] == exp_lo) pgm_ok++;
        }
        for (uint32_t i = 0u; i < 7u && i < tr.draw_count; i++) {
            const uint32_t lo = (uint32_t)tr.ps_ud[0];
            if (lo == (uint32_t)(ps_buf & 0xFFFFFFFFull)) buf_ok++;
            break;
        }
        CHECK(tbl_ok == 7u, "W18B-INT per-draw table pair emitted at PS_0+8 after the buffer BDA");
        CHECK(pgm_ok == 7u, "W18B-INT pipeline switch + table override uses the active PS's SGPR layout");
        CHECK(buf_ok == 1u, "W18B-INT PS buffer BDA stays at PS_0");
    }
}

static void test_runtime_and_multipass_end_to_end(void)
{
    ct_compile_ctx mc;
    ct_submit_ctx m;
    uint8_t set0[CT_SET0_CAP];
    memset(&mc, 0, sizeof mc);
    memset(&m, 0, sizeof m);
    memset(set0, 0, sizeof set0);
    m.next_isa_va = CT_VS_ISA_VA;
    m.next_seqno = 77ull;

    nvmtl_g1_runtime_set_graphics_compiler_hook(ct_mock_compile, &mc);
    nvmtl_g1_runtime_configure(CT_PROG, "native", CT_PROG, NULL, NULL, 1);
    nvmtl_g2_runtime_configure(CT_PROG, "native", CT_PROG, NULL, "1", NULL, 1);
    nvmtl_mp_stats_reset();
    nvmtl_g2_runtime_stats_reset();

    nvmtl_g2_runtime_capture *p1 = ct_make_pass1();
    nvmtl_g2_runtime_capture *p2 = ct_make_pass2();
    nvmtl_g2_runtime_capture *p3 = ct_make_pass3(0);
    CHECK(p1 && p2 && p3, "W18B-INT 3-pass captures allocated");
    if (!p1 || !p2 || !p3) {
        if (p1) nvmtl_g2_runtime_capture_destroy(p1);
        if (p2) nvmtl_g2_runtime_capture_destroy(p2);
        if (p3) nvmtl_g2_runtime_capture_destroy(p3);
        nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
        return;
    }
    CHECK(nvmtl_g2_runtime_capture_ineligible_mask(p1) == 0ull &&
          nvmtl_g2_runtime_capture_ineligible_mask(p2) == 0ull &&
          nvmtl_g2_runtime_capture_ineligible_mask(p3) == 0ull,
          "W18B-INT all 3 captures are eligible (zero ineligible mask)");

    /* Direct G2 runtime encode of Pass 2: 7 per-draw Set-0 tables + pipeline switch. */
    {
        nvmtl_g2_runtime_submit_io gio;
        memset(&gio, 0, sizeof gio);
        gio.register_isa = ct_mock_register_isa;
        gio.alloc_scratch = ct_mock_alloc_scratch;
        gio.submit_ib = ct_mock_submit_ib;
        gio.fill_native = ct_mock_fill_native;
        gio.ctx = &m;
        gio.attr_ring_va = CT_ATTR_RING_VA;
        gio.attr_ring_bytes = CT_ATTR_RING_BYTES;
        gio.set0_va = CT_SET0_VA;
        gio.set0_cpu_buf = set0;
        gio.set0_cap = sizeof set0;
        nvmtl_g2_runtime_submit_result gres;
        memset(&gres, 0, sizeof gres);
        const int grc = nvmtl_g2_runtime_encode_and_submit(p2, &gio, &gres);
        if (grc != 0) fprintf(stderr, "W18B-INT pass2 direct encode failed: %s\n",
                              nvmtl_g2_runtime_last_error());
        CHECK(grc == 0 && m.submit_calls == 1 && gres.draws_emitted == 7u && gres.textured == 7u,
              "W18B-INT Pass 2 direct G2 runtime encode emits 7 textured draws");
        CHECK(gres.draw_ps_desc_table_count == 7u && gres.set0_bytes_written == 448u,
              "W18B-INT Pass 2 plans 7 distinct 64B Set-0 tables (448B)");
        uint32_t distinct = 1u, aligned = 1u;
        for (uint32_t d = 0u; d < 7u; d++) {
            const uint64_t va = gres.draw_ps_desc_table_va[d];
            if (va == 0ull || (va & 63ull) != 0ull) aligned = 0u;
            if (d > 0u && va == gres.draw_ps_desc_table_va[d - 1u]) distinct = 0u;
        }
        CHECK(distinct && aligned,
              "W18B-INT Pass 2 per-draw Set-0 table VAs are distinct and 64B-aligned");
        CHECK(gres.pipeline_switches >= 1u,
              "W18B-INT Pass 2 runtime records the draw-5 pipeline switch");

        ct_ib_trace tr;
        ct_trace_ib(m.last_ib, m.last_ib_dwords, 2u, &tr);
        /* Draw 0 is the G0 color-clear prefix; draws 1..7 are the 7 G2 draws. */
        CHECK(tr.draw_count == 8u, "W18B-INT Pass 2 IB has 1 G0 clear prefix + 7 G2 draws");
        uint32_t tbl_ok = 0u, pgm_a = 0u, pgm_b = 0u, switch_ok = 0u;
        for (uint32_t d = 1u; d <= 7u && d < tr.draw_count; d++) {
            if (tr.draw_tbl_va[d] == gres.draw_ps_desc_table_va[d - 1u]) tbl_ok++;
            if (d <= 5u && tr.draw_pgm_lo[d] == tr.draw_pgm_lo[1]) pgm_a++;
            if (d >= 6u && tr.draw_pgm_lo[d] == tr.draw_pgm_lo[6] && tr.draw_pgm_lo[6] != tr.draw_pgm_lo[1]) pgm_b++;
        }
        if (tr.draw_count == 8u && tr.draw_pgm_lo[6] != tr.draw_pgm_lo[1]) switch_ok = 1u;
        CHECK(tbl_ok == 7u, "W18B-INT Pass 2 IB carries each draw's per-draw Set-0 table VA at PS_0+8");
        CHECK(pgm_a == 5u && pgm_b == 2u && switch_ok,
              "W18B-INT Pass 2 IB switches PS program at draw 5 and keeps per-draw table VAs");
    }

    /* Full multipass unified IB: 3 G2 passes, 2 G0 clear prefixes, depth-RT edge, 7 per-draw tables. */
    {
        nvmtl_mp_cb_capture *cb = nvmtl_mp_cb_capture_create();
        CHECK(cb != NULL, "W18B-INT multipass capture allocated");
        if (!cb) {
            nvmtl_g2_runtime_capture_destroy(p1);
            nvmtl_g2_runtime_capture_destroy(p2);
            nvmtl_g2_runtime_capture_destroy(p3);
            nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
            return;
        }
        CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, p1, 1) == 0 &&
              nvmtl_mp_cb_capture_add_g2_pass(cb, p2, 1) == 0 &&
              nvmtl_mp_cb_capture_add_g2_pass(cb, p3, 1) == 0,
              "W18B-INT 3-pass capture chain added (pass ownership transferred)");

        nvmtl_mp_submit_io io;
        memset(&io, 0, sizeof io);
        io.register_isa = ct_mock_register_isa;
        io.alloc_scratch = ct_mock_alloc_scratch;
        io.submit_ib = ct_mock_submit_ib;
        io.fill_native = ct_mock_fill_native;
        io.ctx = &m;
        io.attr_ring_va = CT_ATTR_RING_VA;
        io.attr_ring_bytes = CT_ATTR_RING_BYTES;
        io.set0_va = CT_SET0_VA;
        io.set0_cpu_buf = set0;
        io.set0_cap = sizeof set0;
        io.fence_va = CT_FENCE_VA;
        io.fence_seq = CT_FENCE_SEQ;

        nvmtl_mp_submit_result res;
        memset(&res, 0, sizeof res);
        m.submit_calls = 0;
        m.fill_calls = 0;
        const int rc = nvmtl_mp_encode_and_submit(cb, &io, &res);
        if (rc != 0) fprintf(stderr, "W18B-INT 3-pass multipass failed: %s\n", nvmtl_mp_last_error());
        CHECK(rc == 0 && m.submit_calls == 1,
              "W18B-INT 3-pass clear-prefix + 7-draw pipeline-switch chain encodes & submits once");
        CHECK(res.pass_count == 3u && res.g2_pass_count == 3u && res.g1_pass_count == 0u &&
              res.transitions_emitted == 2u && res.rt_to_texture_transitions == 2u &&
              res.total_draws == 9u && res.fallback_mask == NVMTL_MP_FB_NONE,
              "W18B-INT 3 G2 passes, 2 RT-to-texture barriers, 9 draws, zero fallback");
        CHECK(m.fill_calls >= 1 && m.fill_bytes >= 65536ull,
              "W18B-INT Pass 1 D32F depth LoadActionClear used the host fill bridge");
        CHECK(nvmtl_mp_last_fail_mask() == 0ull, "W18B-INT success clears nvmtl_mp_last_fail_mask()");

        nvmtl_mp_ib_validate_info vi;
        CHECK(nvmtl_mp_validate_ib(m.last_ib, (size_t)m.last_ib_dwords, 2u, 1, &vi) == 0,
              "W18B-INT unified IB passes all 7 GFX11 multipass invariants");
        CHECK(vi.eop_fence_count == 1u && vi.tail_nop_count == 2u && vi.interpass_tex_inv_count == 2u,
              "W18B-INT unified IB: 1 EOP fence, 2 tail NOPs, 2 inter-pass TCP/GL1/GL2 invalidations");

        nvmtl_g2_multipass_validate_info g2vi;
        CHECK(nvmtl_g2_validate_multipass_ib(m.last_ib, (size_t)m.last_ib_dwords, 3u, 1, &g2vi) ==
                  NVMTL_G2_OK,
              "W18B-INT G2 multi-pass validator accepts 3 passes + 2 G0 clear prefixes");
        CHECK(g2vi.pass_count == 3u && g2vi.clear_prefix_count == 2u && g2vi.draw_count == 11u &&
              g2vi.interpass_barrier_count == 2u && g2vi.eop_fence_count == 1u,
              "W18B-INT G2 multi-pass info: 3 G2 passes, 2 clear prefixes, 11 draw packets");

        /* Walk the unified IB: 11 draw packets (pass1, clear, 7 pass2 draws, clear, pass3). The
         * pass-2 draws are indices 2..8; verify 7 distinct table VAs + pipeline switch at draw 7. */
        ct_ib_trace tr;
        ct_trace_ib(m.last_ib, m.last_ib_dwords, 2u, &tr);
        CHECK(tr.draw_count == 11u, "W18B-INT unified IB has 11 draw packets (9 G2 + 2 clear)");
        if (tr.draw_count == 11u) {
            uint32_t distinct = 1u, aligned = 1u, pgm_a = 0u, pgm_b = 0u;
            for (uint32_t d = 2u; d <= 8u; d++) {
                const uint64_t va = tr.draw_tbl_va[d];
                if (va == 0ull || (va & 63ull) != 0ull) aligned = 0u;
                for (uint32_t e = 2u; e < d; e++)
                    if (tr.draw_tbl_va[e] == va) distinct = 0u;
            }
            for (uint32_t d = 2u; d <= 6u; d++)
                if (tr.draw_pgm_lo[d] == tr.draw_pgm_lo[2]) pgm_a++;
            for (uint32_t d = 7u; d <= 8u; d++)
                if (tr.draw_pgm_lo[d] == tr.draw_pgm_lo[7] && tr.draw_pgm_lo[7] != tr.draw_pgm_lo[2]) pgm_b++;
            CHECK(distinct && aligned,
                  "W18B-INT Pass 2 unified-IB draws carry 7 distinct 64B-aligned Set-0 table VAs");
            CHECK(pgm_a == 5u && pgm_b == 2u,
                  "W18B-INT Pass 2 unified-IB pipeline switch at draw 5 (indices 7/8) uses the new PS");
        }

        nvmtl_mp_cb_capture_destroy(cb);
    }

    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
}

/* ---- Refusal Log & Commit-Site Attribution ----------------------------------------------------------------------- */

static FILE *ct_stderr_begin(int *saved_fd_out)
{
    FILE *tmp = tmpfile();
    if (!tmp) return NULL;
    fflush(stderr);
    const int saved = dup(fileno(stderr));
    if (saved < 0) { fclose(tmp); return NULL; }
    if (dup2(fileno(tmp), fileno(stderr)) < 0) { close(saved); fclose(tmp); return NULL; }
    *saved_fd_out = saved;
    return tmp;
}

static size_t ct_stderr_end(int saved_fd, FILE *tmp, char *buf, size_t cap)
{
    fflush(stderr);
    (void)dup2(saved_fd, fileno(stderr));
    close(saved_fd);
    rewind(tmp);
    size_t n = fread(buf, 1u, cap - 1u, tmp);
    buf[n] = '\0';
    fclose(tmp);
    return n;
}

static void test_multipass_refusal_log_and_fail_mask(void)
{
    ct_compile_ctx mc;
    ct_submit_ctx m;
    uint8_t set0[CT_SET0_CAP];
    memset(&mc, 0, sizeof mc);
    memset(&m, 0, sizeof m);
    memset(set0, 0, sizeof set0);
    m.next_isa_va = CT_VS_ISA_VA;
    m.next_seqno = 1ull;
    nvmtl_g1_runtime_set_graphics_compiler_hook(ct_mock_compile, &mc);
    nvmtl_g1_runtime_configure(CT_PROG, "native", CT_PROG, NULL, NULL, 1);
    nvmtl_g2_runtime_configure(CT_PROG, "native", CT_PROG, NULL, "1", NULL, 1);

    /* Pass 0 is eligible, Pass 1 is latched ineligible -> refusal attributed to pass=1 with exact mask. */
    nvmtl_g2_runtime_capture *ok = ct_make_pass3(0);
    nvmtl_g2_runtime_capture *bad = ct_make_pass3(1);
    CHECK(ok && bad, "W18B-INT refusal captures allocated");
    if (ok && bad) {
        nvmtl_mp_cb_capture *cb = nvmtl_mp_cb_capture_create();
        CHECK(cb != NULL, "W18B-INT refusal cb allocated");
        if (cb) {
            CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, ok, 1) == 0 &&
                  nvmtl_mp_cb_capture_add_g2_pass(cb, bad, 1) == 0,
                  "W18B-INT refusal passes added");

            nvmtl_mp_submit_io io;
            memset(&io, 0, sizeof io);
            io.register_isa = ct_mock_register_isa;
            io.alloc_scratch = ct_mock_alloc_scratch;
            io.submit_ib = ct_mock_submit_ib;
            io.fill_native = ct_mock_fill_native;
            io.ctx = &m;
            io.attr_ring_va = CT_ATTR_RING_VA;
            io.attr_ring_bytes = CT_ATTR_RING_BYTES;
            io.set0_va = CT_SET0_VA;
            io.set0_cpu_buf = set0;
            io.set0_cap = sizeof set0;

            const char *old_log = getenv("NVMTL_RENDER_G2_LOG");
            char old_copy[32];
            old_copy[0] = '\0';
            if (old_log) { strncpy(old_copy, old_log, sizeof old_copy - 1u); old_copy[sizeof old_copy - 1u] = '\0'; }
            setenv("NVMTL_RENDER_G2_LOG", "1", 1);

            nvmtl_mp_submit_result res;
            memset(&res, 0, sizeof res);
            int saved = -1;
            FILE *tmp = ct_stderr_begin(&saved);
            const int rc = nvmtl_mp_encode_and_submit(cb, &io, &res);
            char logbuf[4096];
            logbuf[0] = '\0';
            if (tmp) (void)ct_stderr_end(saved, tmp, logbuf, sizeof logbuf);

            CHECK(rc != 0 && m.submit_calls == 0,
                  "W18B-INT ineligible pass fails closed with zero GPU submissions");
            CHECK(res.fallback_mask == NVMTL_MP_FB_PASS_INELIGIBLE &&
                  nvmtl_mp_last_fail_mask() == NVMTL_MP_FB_PASS_INELIGIBLE,
                  "W18B-INT exact multipass fail mask recorded (PASS_INELIGIBLE)");
            CHECK(strstr(logbuf, "nvmtl-g2: mp-refuse mp_mask=0x8 pass=1 reason=G2 pass marked ineligible") != NULL,
                  "W18B-INT NVMTL_RENDER_G2_LOG=1 emits mp-refuse with commit-site pass=1 attribution");
            CHECK(strstr(logbuf, "mp_mask=0x0") == NULL,
                  "W18B-INT mp-refuse log never reports a zero mask on a refusal");

            /* Commit-site attribution bucket mapping stays within the frozen 13 G2 buckets:
             * every MP mask bit maps to a single defined G2 bucket constant. */
            const uint64_t mp_masks[] = {
                NVMTL_MP_FB_GATE_OFF, NVMTL_MP_FB_EMPTY_OR_OVERFLOW, NVMTL_MP_FB_FEEDBACK_LOOP,
                NVMTL_MP_FB_PASS_INELIGIBLE, NVMTL_MP_FB_INVARIANT_REJECT,
                NVMTL_MP_FB_MIXED_UNSUPPORTED, NVMTL_MP_FB_IO_OR_SUBMIT,
                NVMTL_MP_FB_NULL_OR_MALFORMED, NVMTL_MP_FB_COMMIT_BRIDGE_OFF
            };
            uint32_t map_ok = 1u;
            for (size_t i = 0; i < sizeof mp_masks / sizeof mp_masks[0]; i++) {
                uint64_t g2 = 0ull;
                const uint64_t mm = mp_masks[i];
                if (mm & NVMTL_MP_FB_GATE_OFF) g2 |= NVMTL_G2_FB_GATE_OFF;
                if (mm & NVMTL_MP_FB_EMPTY_OR_OVERFLOW) g2 |= NVMTL_G2_FB_NULL_OR_MALFORMED;
                if (mm & NVMTL_MP_FB_FEEDBACK_LOOP) g2 |= NVMTL_G2_FB_UNSUPPORTED_STATE;
                if (mm & NVMTL_MP_FB_PASS_INELIGIBLE) g2 |= NVMTL_G2_FB_UNSUPPORTED_STATE;
                if (mm & NVMTL_MP_FB_INVARIANT_REJECT) g2 |= NVMTL_G2_FB_INVARIANT_REJECT;
                if (mm & NVMTL_MP_FB_MIXED_UNSUPPORTED) g2 |= NVMTL_G2_FB_UNSUPPORTED_STATE;
                if (mm & NVMTL_MP_FB_IO_OR_SUBMIT) g2 |= NVMTL_G2_FB_IO_OR_SUBMIT;
                if (mm & NVMTL_MP_FB_NULL_OR_MALFORMED) g2 |= NVMTL_G2_FB_NULL_OR_MALFORMED;
                if (mm & NVMTL_MP_FB_COMMIT_BRIDGE_OFF) g2 |= NVMTL_G2_FB_UNSUPPORTED_STATE;
                if (g2 == 0ull || (g2 >> NVMTL_G2_FB_REASON_COUNT) != 0ull) map_ok = 0u;
            }
            CHECK(map_ok == 1u,
                  "W18B-INT every MP mask maps to a frozen G2 bucket (no 14th key)");

            if (old_log) setenv("NVMTL_RENDER_G2_LOG", old_copy, 1);
            else unsetenv("NVMTL_RENDER_G2_LOG");

            nvmtl_mp_cb_capture_destroy(cb);
        }
    } else {
        if (ok) nvmtl_g2_runtime_capture_destroy(ok);
        if (bad) nvmtl_g2_runtime_capture_destroy(bad);
    }

    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
}

/* ---- Wave 18C (Item 273): multipass CENTER whitelist + non-encode skip reason ------------------------------------ */

static void test_wave18c_multipass_center_and_skip_reason(void)
{
    ct_compile_ctx mc;
    ct_submit_ctx m;
    uint8_t set0[CT_SET0_CAP];
    memset(&mc, 0, sizeof mc);
    memset(&m, 0, sizeof m);
    memset(set0, 0, sizeof set0);
    m.next_isa_va = CT_VS_ISA_VA;
    m.next_seqno = 91ull;
    nvmtl_g1_runtime_set_graphics_compiler_hook(ct_mock_compile, &mc);
    nvmtl_g1_runtime_configure(CT_PROG, "native", CT_PROG, NULL, NULL, 1);
    nvmtl_g2_runtime_configure(CT_PROG, "native", CT_PROG, NULL, "1", NULL, 1);
    nvmtl_mp_stats_reset();

    /* Two G2 passes (pass 3 shape) -> unified IB with G2 pipeline SPI_BARYC_CNTL writes. */
    nvmtl_g2_runtime_capture *p0 = ct_make_pass3(0);
    nvmtl_g2_runtime_capture *p1 = ct_make_pass3(0);
    nvmtl_mp_cb_capture *cb = nvmtl_mp_cb_capture_create();
    CHECK(p0 && p1 && cb, "W18C-INT 2-pass captures allocated");
    if (p0 && p1 && cb) {
        CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, p0, 1) == 0 &&
              nvmtl_mp_cb_capture_add_g2_pass(cb, p1, 1) == 0,
              "W18C-INT 2-pass capture chain added");
        p0 = p1 = NULL;
        nvmtl_mp_submit_io io;
        memset(&io, 0, sizeof io);
        io.register_isa = ct_mock_register_isa;
        io.alloc_scratch = ct_mock_alloc_scratch;
        io.submit_ib = ct_mock_submit_ib;
        io.fill_native = ct_mock_fill_native;
        io.ctx = &m;
        io.attr_ring_va = CT_ATTR_RING_VA;
        io.attr_ring_bytes = CT_ATTR_RING_BYTES;
        io.set0_va = CT_SET0_VA;
        io.set0_cpu_buf = set0;
        io.set0_cap = sizeof set0;
        nvmtl_mp_submit_result res;
        memset(&res, 0, sizeof res);
        const int rc = nvmtl_mp_encode_and_submit(cb, &io, &res);
        if (rc != 0) fprintf(stderr, "W18C-INT 2-pass multipass failed: %s\n", nvmtl_mp_last_error());
        CHECK(rc == 0 && m.submit_calls == 1 && m.last_ib != NULL,
              "W18C-INT 2-pass unified IB encoded for SPI_BARYC_CNTL whitelist check");
        if (m.last_ib) {
            const size_t ndw = (size_t)m.last_ib_dwords;
            size_t bpos[32];
            size_t nb = 0u;
            for (size_t i = 0u; i + 2u < ndw; i++) {
                const uint32_t op = (m.last_ib[i] >> 8) & 0xFFu;
                if (op != NVMTL_GFX11_PKT3_SET_CONTEXT_REG) continue;
                const uint32_t base = NVMTL_GFX11_CONTEXT_REG_BASE + ((m.last_ib[i + 1u] & 0xFFFFu) << 2);
                const uint32_t nv = ((m.last_ib[i] >> 16) & 0x3FFFu);
                for (uint32_t k = 0u; k < nv && i + 2u + k < ndw; k++)
                    if (base + k * 4u == NVMTL_R_0286E0_SPI_BARYC_CNTL && nb < 32u)
                        bpos[nb++] = i + 2u + k;
            }
            CHECK(nb >= 1u, "W18C-INT unified IB carries SPI_BARYC_CNTL writes");
            uint32_t *copy = (uint32_t *)malloc(ndw * sizeof(uint32_t));
            CHECK(copy != NULL, "W18C-INT baryc tamper buffer allocated");
            if (copy && nb >= 1u) {
                nvmtl_mp_ib_validate_info vi;
                memcpy(copy, m.last_ib, ndw * sizeof(uint32_t));
                for (size_t i = 0u; i < nb; i++) copy[bpos[i]] = 0x00000000u;
                CHECK(nvmtl_mp_validate_ib(copy, ndw, 1u, 0, &vi) == 0 &&
                      vi.baryc_invariant_count >= nb,
                      "W18C-INT CENTER SPI_BARYC_CNTL=0x00000000 accepted by multipass validator");

                memcpy(copy, m.last_ib, ndw * sizeof(uint32_t));
                copy[bpos[nb - 1u]] = 0x00010000u;
                CHECK(nvmtl_mp_validate_ib(copy, ndw, 1u, 0, &vi) == -1 &&
                      vi.error_reason != NULL &&
                      strstr(vi.error_reason, "SPI_BARYC_CNTL=0x00010000 not in {0x00000000, 0x00020000}") != NULL,
                      "W18C-INT invalid SPI_BARYC_CNTL rejected with hex value and 1x whitelist message");
            }
            free(copy);
        }
        nvmtl_mp_cb_capture_destroy(cb);
    } else {
        if (p0) nvmtl_g2_runtime_capture_destroy(p0);
        if (p1) nvmtl_g2_runtime_capture_destroy(p1);
        if (cb) nvmtl_mp_cb_capture_destroy(cb);
    }

    /* Non-encode skip reason: non-empty reason, mp_mask stays 0, histograms untouched. */
    nvmtl_mp_stats_reset();
    nvmtl_mp_note_skip_reason(nvmtl_g1_shadow_diff_skip_reason_str((uint32_t)NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED));
    nvmtl_mp_stats st;
    nvmtl_mp_stats_get(&st);
    CHECK(nvmtl_mp_last_error()[0] != '\0' &&
          strstr(nvmtl_mp_last_error(), "NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED") != NULL,
          "W18C-INT nvmtl_mp_note_skip_reason gives mp-refuse a non-empty reason");
    CHECK(nvmtl_mp_last_fail_mask() == 0ull,
          "W18C-INT nvmtl_mp_note_skip_reason keeps nvmtl_mp_last_fail_mask() == 0");
    CHECK(st.multipass_attempts == 0ull && st.multipass_fallbacks == 0ull,
          "W18C-INT nvmtl_mp_note_skip_reason leaves multipass fallback histograms untouched");
    CHECK(strstr(nvmtl_g1_shadow_diff_skip_reason_str((uint32_t)NVMTL_G1_DIFF_SKIP_NO_TARGET_GEOM),
                 "NVMTL_G1_DIFF_SKIP_NO_TARGET_GEOM") != NULL &&
          strstr(nvmtl_g1_shadow_diff_skip_reason_str((uint32_t)NVMTL_G1_DIFF_SKIP_UNSUPPORTED_FMT),
                 "NVMTL_G1_DIFF_SKIP_UNSUPPORTED_FMT") != NULL &&
          strstr(nvmtl_g1_shadow_diff_skip_reason_str((uint32_t)NVMTL_G1_DIFF_SKIP_NATIVE_SUBMIT_FAIL),
                 "NVMTL_G1_DIFF_SKIP_NATIVE_SUBMIT_FAIL") != NULL,
          "W18C-INT shadow-diff skip reason strings name their exact enum");

    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
}

/* ---- G1/G2 Function-Constant Gate Parity (Track C) --------------------------------------------------------------- */

static void test_fc_gate_parity(void)
{
    static const char *const vals[] = { NULL, "0", "1", "true" };
    static const int expect[4][4] = {
        /* PHASE15 \ FC:  unset   "0"     "1"     "true" */
        /* unset */   {   1,      0,      1,      0 }, /* Wave 18C (Item 273): FC unset is default-ON */
        /* "0"   */   {   1,      0,      1,      0 }, /* FC=0 is the strict kill-switch for every PHASE15 */
        /* "1"   */   {   1,      0,      1,      1 }, /* FC="true" is not exact "0"/"1" -> falls back to PHASE15 */
        /* "true"*/   {   1,      0,      1,      0 },
    };
    uint32_t mismatch = 0u, wrong = 0u;
    for (int pi = 0; pi < 4; pi++) {
        for (int fi = 0; fi < 4; fi++) {
            const int g2 = nvmtl_air_nir_fc_selected(vals[pi], vals[fi]);
            const int g1 = nvmtl_g1_runtime_fc_optin_enabled(vals[fi], vals[pi]);
            if (g1 != g2) mismatch++;
            if (g2 != expect[pi][fi]) wrong++;
        }
    }
    CHECK(mismatch == 0u, "W18B-INT G1 FC gate mirrors G2/loader FC gate across all 16 combos");
    CHECK(wrong == 0u, "W18B-INT FC gate matrix matches frozen PHASE15=1 + FC=0 fail-closed table");

    /* Env-driven G2 gate: PHASE15=1 + FC=0 must fail closed; FC=1 must enable. */
    const char *old_p15 = getenv("NVMTL_AIR_COMPILER_PHASE15");
    const char *old_fc = getenv("NVMTL_AIR_COMPILER_FC");
    char p15_copy[32], fc_copy[32];
    p15_copy[0] = fc_copy[0] = '\0';
    if (old_p15) { strncpy(p15_copy, old_p15, sizeof p15_copy - 1u); p15_copy[sizeof p15_copy - 1u] = '\0'; }
    if (old_fc) { strncpy(fc_copy, old_fc, sizeof fc_copy - 1u); fc_copy[sizeof fc_copy - 1u] = '\0'; }

    setenv("NVMTL_AIR_COMPILER_PHASE15", "1", 1);
    setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
    CHECK(nvmtl_air_nir_fc_enabled() == 0, "W18B-INT env PHASE15=1 FC=0 fails closed");
    setenv("NVMTL_AIR_COMPILER_FC", "1", 1);
    CHECK(nvmtl_air_nir_fc_enabled() == 1, "W18B-INT env PHASE15=1 FC=1 enables FC");
    unsetenv("NVMTL_AIR_COMPILER_FC");
    unsetenv("NVMTL_AIR_COMPILER_PHASE15");
    CHECK(nvmtl_air_nir_fc_enabled() == 1, "W18C-INT env FC unset is default-ON");
    setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
    CHECK(nvmtl_air_nir_fc_enabled() == 0, "W18C-INT env FC=0 is the strict kill-switch");

    if (old_p15) setenv("NVMTL_AIR_COMPILER_PHASE15", p15_copy, 1); else unsetenv("NVMTL_AIR_COMPILER_PHASE15");
    if (old_fc) setenv("NVMTL_AIR_COMPILER_FC", fc_copy, 1); else unsetenv("NVMTL_AIR_COMPILER_FC");
}

int main(void)
{
    test_shared_contract_markers();
    test_direct_g2_pipeline_switch_and_per_draw_tables();
    test_runtime_and_multipass_end_to_end();
    test_multipass_refusal_log_and_fail_mask();
    test_wave18c_multipass_center_and_skip_reason();
    test_fc_gate_parity();

    printf("test_wave18b_integration_cross_track: %d passed, %d failed\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
