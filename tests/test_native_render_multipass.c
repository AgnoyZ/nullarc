/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: MIT
 *
 * test_native_render_multipass.c - Offline ASan+UBSan unit test suite for Item 179 (P6-2):
 * Unified Multi-Pass & RenderTarget-to-Texture Offscreen Rendering Coordinator
 * (nvmtl_native_render_multipass.h/.c).
 *
 * Covers:
 *   1. Strict default-OFF fail-closed gates (unset / radv / kill switch / G2-gate missing).
 *   2. G2 3D (VBO/IBO + D32F SW_MODE=24 + 2-MRT) -> inter-pass barrier (CB+DB PWS flush +
 *      TCP/GL1/GL2 invalidate + VRS/DB/blend/scissor/baryc cold-state reset) -> G1 2D
 *      compositor (sampling Pass 1 RT0 as 2D texture + premul SrcOver blend + scissor) ->
 *      final split PWS flush + 64-bit EOP fence + 2 tail NOPs, with full packet-level checks.
 *   3. G1 textured -> G2 3D -> G1 textured 3-pass sequence (Set-0 slicing across G1 passes,
 *      2 inter-pass barriers, rt_to_texture_transitions == 1).
 *   4. RT/texture feedback-loop fail-closed rejection (same VA, partial byte overlap, G2 MRT
 *      aliasing, G2 depth-vs-color overlap) with ZERO GPU submissions.
 *   5. Tampered IB / GFX11 invariant rejection via nvmtl_mp_validate_ib (merged PWS+fence,
 *      missing TCP/GL1/GL2 invalidate, SW_MODE != 24, bad SPI_BARYC_CNTL, bad SPI_PS_INPUT,
 *      legacy VS 0xB120, compute opcode 0x15, unaligned DB VA).
 *   6. Mixed supported/unsupported pass clean fallback to RADV without state leakage.
 *   7. Shadow pixel diff multi-pass report generation: default-OFF zero-op, exact match,
 *      tol=1 pass, padded row pitch (44800B), mismatch bbox, sanitized JSON/text export.
 *
 * Strictly offline: ZERO IOKit calls, ZERO Metal/Vulkan calls, ZERO live GPU submissions.
 */
#include <inttypes.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "nvmtl_air_nir_abi.h"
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

#define MP_PROG             "nvmtl_mp_test"
#define MP_VS_ISA_VA        0x000100010000ull
#define MP_PS_ISA_VA        0x000100012000ull
#define MP_ATTR_RING_VA     0xFFFF800000100000ull
#define MP_ATTR_RING_BYTES  NVMTL_G2_ATTR_RING_DEFAULT_BYTES
#define MP_SET0_VA          0xFFFF800000200000ull
#define MP_SET0_CAP         16384u
#define MP_SCRATCH_VA       0x000100800000ull
#define MP_FENCE_VA         0x000100A00000ull
#define MP_FENCE_SEQ        0x1122334455667788ull

/* G2 3D pass surfaces */
#define MP_G2_RT0_VA        0xFFFF800000400000ull
#define MP_G2_RT0_VA_A      0x000100400000ull
#define MP_G2_RT1_VA        0xFFFF800000420000ull
#define MP_G2_RT1_VA_A      0x000100420000ull
#define MP_G2_RT2_VA        0xFFFF800000440000ull
#define MP_G2_RT2_VA_A      0x000100440000ull
#define MP_G2_RT3_VA        0xFFFF800000460000ull
#define MP_G2_RT3_VA_A      0x000100460000ull
#define MP_G2_D32F_VA       0xFFFF800000800000ull
#define MP_G2_D32F_VA_A     0x000100800000ull
#define MP_G2_D32F_UNALIGN  0xFFFF800000800100ull /* 256B aligned, NOT 64 KiB */
#define MP_G2_VBO_VA        0xFFFF800000300000ull
#define MP_G2_VBO_VA_A      0x000100300000ull
#define MP_G2_FBO_VA        0xFFFF800000310000ull
#define MP_G2_FBO_VA_A      0x000100310000ull
#define MP_G2_IBO_VA        0xFFFF800000320000ull
#define MP_G2_IBO_VA_A      0x000100320000ull

/* G1 2D compositor pass surfaces */
#define MP_G1_RT_VA         0xFFFF800000600000ull
#define MP_G1_RT_VA_A       0x000100600000ull
#define MP_G1_TEX_VA        0xFFFF800000640000ull
#define MP_G1_TEX_VA_A      0x000100640000ull
#define MP_G1_VS_UBO_VA     0xFFFF800000700000ull
#define MP_G1_VS_UBO_VA_A   0x000100700000ull
#define MP_G1_PS_UBO_VA     0xFFFF800000710000ull
#define MP_G1_PS_UBO_VA_A   0x000100710000ull

#define MP_NATIVE_VB        ((void *)(uintptr_t)0x11111111u)
#define MP_NATIVE_FB        ((void *)(uintptr_t)0x22222222u)
#define MP_NATIVE_IB        ((void *)(uintptr_t)0x33333333u)
#define MP_NATIVE_RT0       ((void *)(uintptr_t)0x44444444u)
#define MP_NATIVE_RT1       ((void *)(uintptr_t)0x46464646u)
#define MP_NATIVE_RT2       ((void *)(uintptr_t)0x47474747u)
#define MP_NATIVE_RT3       ((void *)(uintptr_t)0x48484848u)
#define MP_NATIVE_D32F      ((void *)(uintptr_t)0x55555555u)

/* ---- Mock Graphics ABI v2 Compiler Hook -------------------------------------------------------------------------- */

typedef struct {
    int calls;
    int vs_calls;
    int solid_calls;
    int tex_calls;
} mp_compile_ctx;

static int mp_make_isa(uint8_t **out_isa, uint32_t *out_bytes, uint32_t stage)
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

static int mp_mock_compile(const char *air, uint32_t stage, int allow_textures,
                           nvmtl_g1_runtime_compiled_shader *out, void *vctx)
{
    mp_compile_ctx *c = (mp_compile_ctx *)vctx;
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
        out->num_inputs = 0u; /* VBO shader loads by vertex_id, not [[stage_in]] */
        out->num_outputs = 1u;
        out->spi_vs_out_config = NVMTL_S_0286C4_VS_EXPORT_COUNT(0u);
        out->spi_shader_pos_format = 4u;
        out->vs_param_exports = 1u;
        out->vs_has_attr_ring = 1u;
        out->attr_ring_sgpr_offset = 2u;
        out->n_buffers = 1u;
    } else if (allow_textures && air != NULL && strcmp(air, "air:ps-tex") == 0) {
        c->tex_calls++;
        out->rsrc1 = 0x022CC001u;
        out->rsrc2 = 0x00000009u;
        out->rsrc3 = 0x007F003Fu;
        out->rsrc4 = 0x00040000u;
        out->scratch_bytes_per_wave = 1024u;
        out->user_sgprs = 4u;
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
    } else {
        /* Shared solid PS metadata: G2 2/3/4-RT pipeline PS ("ps_air"/"ps_air3"/"ps_air4")
         * requires 2/3/4 col_format nibbles + matching cb_mask; G1 solid-fill PS needs 1-RT 4/0xF. */
        uint32_t mrt_n = 1u;
        if (air != NULL && strcmp(air, "ps_air") == 0) mrt_n = 2u;
        else if (air != NULL && strcmp(air, "ps_air3") == 0) mrt_n = 3u;
        else if (air != NULL && strcmp(air, "ps_air4") == 0) mrt_n = 4u;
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
        uint32_t col_fmt = 0u, cb_mask = 0u;
        for (uint32_t m = 0u; m < mrt_n; m++) {
            col_fmt |= (4u << (m * 4u));
            cb_mask |= (0xFu << (m * 4u));
        }
        out->spi_shader_col_format = col_fmt;
        out->cb_shader_mask = cb_mask;
        out->spi_baryc_cntl = NVMTL_G1_SPI_BARYC_CNTL_SAMPLE_LOC;
        out->db_shader_control = NVMTL_G1_DB_SHADER_Z_ORDER_EARLY_LATE;
        out->desc_table_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
        out->n_buffers = 1u;
    }
    return mp_make_isa(&out->isa, &out->isa_bytes, stage);
}

/* ---- Mock Submit IO ---------------------------------------------------------------------------------------------- */

typedef struct {
    int fail_submit;
    int submit_calls;
    uint64_t next_isa_va;
    uint64_t next_seqno;
    uint32_t *last_ib;
    uint32_t last_ib_dwords;
    uint32_t last_tail0;
    uint32_t last_tail1;
    uint32_t n_poison;
    uint64_t last_poison_va[NVMTL_MP_MAX_POISON];
    uint64_t last_poison_size[NVMTL_MP_MAX_POISON];
} mp_submit_ctx;

static int mp_mock_register_isa(void *ctx, const uint32_t *isa, uint32_t dwords, uint64_t *out_va)
{
    mp_submit_ctx *m = (mp_submit_ctx *)ctx;
    if (!m || !isa || dwords == 0u || !out_va) return -1;
    *out_va = m->next_isa_va;
    m->next_isa_va += 0x10000ull;
    return 0;
}

static int mp_mock_alloc_scratch(void *ctx, uint32_t bpw, uint32_t waves,
                                 uint64_t *out_va, uint32_t *out_bytes)
{
    (void)ctx;
    if (!out_va || !out_bytes || bpw == 0u || waves == 0u) return -1;
    const uint64_t need = (uint64_t)bpw * (uint64_t)waves;
    if (need > 0x7FFFFFFFull) return -1;
    *out_va = MP_SCRATCH_VA;
    *out_bytes = (uint32_t)need;
    return 0;
}

static int mp_mock_submit_ib(void *ctx, const uint32_t *ib, uint32_t dwords,
                             const uint64_t *poison_va, const uint64_t *poison_size, uint32_t n_poison,
                             uint64_t *out_seqno)
{
    mp_submit_ctx *m = (mp_submit_ctx *)ctx;
    m->submit_calls++;
    if (m->fail_submit) return -1;
    if (!ib || dwords < 2u || !out_seqno) return -1;
    free(m->last_ib);
    m->last_ib = (uint32_t *)malloc((size_t)dwords * sizeof(uint32_t));
    if (!m->last_ib) return -1;
    memcpy(m->last_ib, ib, (size_t)dwords * sizeof(uint32_t));
    m->last_ib_dwords = dwords;
    m->last_tail0 = ib[dwords - 2u];
    m->last_tail1 = ib[dwords - 1u];
    m->n_poison = n_poison;
    for (uint32_t i = 0u; i < n_poison && i < NVMTL_MP_MAX_POISON; i++) {
        m->last_poison_va[i] = poison_va ? poison_va[i] : 0ull;
        m->last_poison_size[i] = poison_size ? poison_size[i] : 0ull;
    }
    *out_seqno = m->next_seqno++;
    return 0;
}

/* ---- Capture Builders (Synthetic G1 2D & G2 3D Passes) ----------------------------------------------------------- */

static nvmtl_g1_surface_desc mp_make_g1_surf(uint32_t sid, uint32_t w, uint32_t h,
                                             nvmtl_g1_pixel_format fmt,
                                             uint64_t va_b, uint64_t va_a)
{
    nvmtl_g1_surface_desc s;
    memset(&s, 0, sizeof s);
    s.surface_id = sid;
    s.plane = 0u;
    s.generation = 0u;
    s.vmid_b_va = va_b;
    s.vmid_a_va = va_a;
    s.width = w;
    s.height = h;
    s.row_pitch_bytes = ((w * 4u) + 255u) & ~255u;
    s.alloc_bytes = (uint64_t)s.row_pitch_bytes * (uint64_t)h;
    s.mip_level = 0u;
    s.slice = 0u;
    s.mip_count = 1u;
    s.array_length = 1u;
    s.sample_count = 1u;
    s.format = fmt;
    s.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
    s.tex_type = NVMTL_G1_TEX_2D;
    s.last_owner = NVMTL_G1_OWNER_NATIVE;
    return s;
}

/* Build a finalized G1 pass:
 *   - tex_va / tex_bytes_or_0: if non-zero, emits a textured quad sampling that surface
 *     (with Premul SrcOver blend + inner scissor when premul_and_scissor != 0);
 *   - otherwise emits a solid-fill quad. */
static nvmtl_g1_runtime_capture *mp_make_g1_pass(uint64_t rt_va, uint64_t rt_va_a,
                                                 uint64_t tex_va, uint64_t tex_va_a,
                                                 uint64_t tex_alloc_override,
                                                 int premul_and_scissor)
{
    nvmtl_g1_runtime_capture *cap = nvmtl_g1_runtime_capture_create();
    if (!cap) return NULL;

    nvmtl_g1_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);

    nvmtl_g1_color_attachment_desc ca;
    memset(&ca, 0, sizeof ca);
    ca.surface = mp_make_g1_surf(7u, 64u, 64u, NVMTL_G1_FMT_BGRA8_UNORM, rt_va, rt_va_a);
    ca.load_action = NVMTL_G1_LOAD_DONT_CARE;
    ca.store_action = NVMTL_G1_STORE_STORE;
    ca.clear_color[0] = 0.0f;
    ca.clear_color[1] = 0.0f;
    ca.clear_color[2] = 0.0f;
    ca.clear_color[3] = 1.0f;
    nvmtl_g1_runtime_capture_set_color0(cap, &ca);

    nvmtl_g1_viewport vp = { 0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f };
    nvmtl_g1_runtime_capture_set_viewport(cap, &vp);
    nvmtl_g1_scissor sc = { 0u, 0u, 64u, 64u };
    nvmtl_g1_runtime_capture_set_scissor(cap, &sc);
    nvmtl_g1_runtime_capture_set_raster_flags(cap, 0, 0);
    const float bc[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    nvmtl_g1_runtime_capture_set_blend_color(cap, bc);
    nvmtl_g1_runtime_capture_set_vertex_buffer(cap, 0u, MP_G1_VS_UBO_VA, MP_G1_VS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_set_fragment_buffer(cap, 0u, MP_G1_PS_UBO_VA, MP_G1_PS_UBO_VA_A, NULL, 4096u, 0u);

    nvmtl_g1_pipeline_desc p;
    memset(&p, 0, sizeof p);
    p.wave_size = 32u;
    p.color_write_mask = 0xFu;

    if (tex_va != 0ull) {
        p.archetype = NVMTL_G1_SHADER_TEXTURED_QUAD;
        p.blend = premul_and_scissor ? NVMTL_G1_BLEND_PREMUL_SRCOVER : NVMTL_G1_BLEND_OPAQUE;
        if (premul_and_scissor) {
            nvmtl_g1_mtl_blend_desc bd = {
                1, NVMTL_G1_MTL_BLEND_OP_ADD, NVMTL_G1_MTL_BLEND_OP_ADD,
                NVMTL_G1_MTL_BLEND_ONE, NVMTL_G1_MTL_BLEND_ONE_MINUS_SRC_ALPHA,
                NVMTL_G1_MTL_BLEND_ONE, NVMTL_G1_MTL_BLEND_ONE_MINUS_SRC_ALPHA,
                NVMTL_G1_MTL_WRITE_MASK_ALL, 0
            };
            nvmtl_g1_runtime_capture_set_pipeline_blend(cap, &p, &bd, "air:vs", "air:ps-tex");
        } else {
            nvmtl_g1_runtime_capture_set_pipeline(cap, &p, "air:vs", "air:ps-tex");
        }
        nvmtl_g1_surface_desc tex = mp_make_g1_surf(8u, 64u, 64u, NVMTL_G1_FMT_BGRA8_UNORM, tex_va, tex_va_a);
        if (tex_alloc_override != 0ull) tex.alloc_bytes = tex_alloc_override;
        nvmtl_g1_runtime_capture_set_frag_texture(cap, 0u, &tex);
        nvmtl_g1_sampler_desc samp;
        memset(&samp, 0, sizeof samp);
        samp.min_filter = NVMTL_G1_FILTER_NEAREST;
        samp.mag_filter = NVMTL_G1_FILTER_NEAREST;
        samp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
        samp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
        samp.max_anisotropy = 1u;
        nvmtl_g1_runtime_capture_set_frag_sampler(cap, 0u, &samp);
        if (premul_and_scissor) {
            nvmtl_g1_scissor sc1 = { 8u, 8u, 48u, 48u };
            nvmtl_g1_runtime_capture_set_scissor(cap, &sc1);
        }
    } else {
        p.archetype = NVMTL_G1_SHADER_SOLID_FILL;
        p.blend = NVMTL_G1_BLEND_OPAQUE;
        nvmtl_g1_runtime_capture_set_pipeline(cap, &p, "air:vs", "air:ps-solid");
    }

    nvmtl_g1_runtime_capture_record_draw(cap, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 6u, 1u, 0ull, 0ull, 0ull, 0ull);
    nvmtl_g1_runtime_capture_end(cap);
    return cap;
}

typedef struct {
    int use_rt1;
    int use_depth;         /* 0 none, 1 D32F aligned, 2 D32F unaligned */
    int depth_with_blend;  /* unused placeholder */
    uint64_t rt0_va;
    uint64_t rt0_va_a;
    uint64_t rt1_va;
    uint64_t depth_va;
    int indexed;
    /* Wave 14 W14-NM1: Pass B samples an earlier pass's color RT as a 2D SRV. */
    int textured;
    uint64_t sample_va;
    uint64_t sample_va_a;
    /* Wave 15 W15-NM1: per-pass RT0 format/pitch, sampled SRV format/pitch, and 4x MSAA fail-closed. */
    uint32_t rt0_fmt;       /* 0 => BGRA8_UNORM */
    uint32_t rt0_pitch;     /* 0 => 256 */
    uint32_t sample_fmt;    /* 0 => NVMTL_G1_FMT_BGRA8_UNORM */
    uint32_t sample_pitch;  /* 0 => 256 */
    int msaa4;              /* 1 => 4x MSAA color0/pipeline (must fail closed to RADV) */
    /* Wave 18B W18B-NM1: MRT breadth, MTLLoadActionClear prefixes, and tiled-depth seam. */
    uint32_t n_color;       /* 0 => use_rt1 ? 2 : 1; explicit 1..4 */
    uint32_t clear_mask;    /* bit i => color[i].load_action = MTLLoadActionClear */
    uint64_t rt2_va;
    uint64_t rt2_va_a;
    uint64_t rt3_va;
    uint64_t rt3_va_a;
    uint32_t sample_tiling; /* 0 => NVMTL_G1_TILING_LINEAR_BUFFER */
    uint32_t sample_gfx_fmt; /* explicit gfx_tex_format override (tiled-depth T# seam) */
    uint64_t sample_alloc;  /* explicit sampled texture alloc_bytes */
    uint64_t depth_alloc;   /* explicit depth native_buf_size */
    int depth_store;        /* 1 => depth store_action = STORE */
} mp_g2_opts;

static void mp_g2_opts_defaults(mp_g2_opts *o)
{
    memset(o, 0, sizeof *o);
    o->use_rt1 = 1;
    o->use_depth = 1;
    o->rt0_va = MP_G2_RT0_VA;
    o->rt0_va_a = MP_G2_RT0_VA_A;
    o->rt1_va = MP_G2_RT1_VA;
    o->depth_va = MP_G2_D32F_VA;
    o->indexed = 1;
}

static nvmtl_g2_runtime_capture *mp_make_g2_pass(const mp_g2_opts *o)
{
    nvmtl_g2_runtime_capture *cap = nvmtl_g2_runtime_capture_create();
    if (!cap) return NULL;

    const uint32_t n_color = o->n_color ? o->n_color : (o->use_rt1 ? 2u : 1u);
    nvmtl_g2_runtime_capture_set_pass_info(cap, n_color, o->use_depth != 0, 0, 0,
                                           64u, 64u, 1u, 0, 0);

    for (uint32_t i = 0u; i < n_color; i++) {
        nvmtl_g2_runtime_color_attachment ca;
        memset(&ca, 0, sizeof ca);
        const uint32_t fmt0 = o->rt0_fmt ? o->rt0_fmt : NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
        const uint32_t pitch0 = o->rt0_pitch ? o->rt0_pitch : 256u;
        const uint32_t fmt = (i == 0u) ? fmt0 : NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
        const uint32_t pitch = (i == 0u) ? pitch0 : 256u;
        ca.gpu_va = (i == 0u) ? o->rt0_va
                  : (i == 1u) ? o->rt1_va
                  : (i == 2u) ? (o->rt2_va ? o->rt2_va : MP_G2_RT2_VA) : (o->rt3_va ? o->rt3_va : MP_G2_RT3_VA);
        ca.vmid_a_va = (i == 0u) ? o->rt0_va_a
                     : (i == 1u) ? MP_G2_RT1_VA_A
                     : (i == 2u) ? (o->rt2_va_a ? o->rt2_va_a : MP_G2_RT2_VA_A) : (o->rt3_va_a ? o->rt3_va_a : MP_G2_RT3_VA_A);
        ca.vmid_a_bytes = 64ull * pitch;
        ca.native_buf = (i == 0u) ? MP_NATIVE_RT0
                      : (i == 1u) ? MP_NATIVE_RT1
                      : (i == 2u) ? MP_NATIVE_RT2 : MP_NATIVE_RT3;
        ca.native_buf_va = ca.gpu_va;
        ca.native_buf_size = 64ull * pitch;
        ca.width = 64u;
        ca.height = 64u;
        ca.pitch_bytes = pitch;
        ca.format = fmt;
        ca.sample_count = (i == 0u && o->msaa4) ? 4u : 1u;
        ca.load_action = ((o->clear_mask & (1u << i)) != 0u)
                             ? NVMTL_G2_MTL_LOAD_CLEAR : NVMTL_G2_MTL_LOAD_DONT_CARE;
        ca.store_action = NVMTL_G2_MTL_STORE_STORE;
        ca.clear_color[3] = 1.0f;
        nvmtl_g2_runtime_capture_set_color_attachment(cap, i, &ca);
    }

    if (o->use_depth != 0) {
        nvmtl_g2_runtime_depth_attachment da;
        memset(&da, 0, sizeof da);
        da.present = 1;
        da.z_gpu_va = (o->use_depth == 2) ? MP_G2_D32F_UNALIGN : o->depth_va;
        da.z_vmid_a_va = MP_G2_D32F_VA_A;
        const uint64_t dalloc = o->depth_alloc ? o->depth_alloc : (64ull * 64ull * 4ull);
        da.z_vmid_a_bytes = dalloc;
        da.z_native_buf = MP_NATIVE_D32F;
        da.z_native_buf_va = da.z_gpu_va;
        da.z_native_buf_size = dalloc;
        da.format = NVMTL_G2_MTL_PIXEL_FORMAT_DEPTH32_FLOAT;
        da.width = 64u;
        da.height = 64u;
        da.sample_count = 1u;
        da.load_action = NVMTL_G2_MTL_LOAD_DONT_CARE;
        da.store_action = o->depth_store ? NVMTL_G2_MTL_STORE_STORE : NVMTL_G2_MTL_STORE_DONT_CARE;
        da.stencil_load_action = NVMTL_G2_MTL_LOAD_DONT_CARE;
        da.stencil_store_action = NVMTL_G2_MTL_STORE_DONT_CARE;
        da.clear_depth = 1.0f;
        nvmtl_g2_runtime_capture_set_depth_attachment(cap, &da);
    }

    nvmtl_g2_runtime_pipeline pd;
    memset(&pd, 0, sizeof pd);
    pd.color_attachment_count = n_color;
    pd.sample_count = o->msaa4 ? 4u : 1u;
    for (uint32_t i = 0u; i < n_color && i < 4u; i++) {
        pd.color_pixel_format[i] = (i == 0u)
            ? (o->rt0_fmt ? o->rt0_fmt : NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM)
            : NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM;
        pd.color_write_mask[i] = 0xFu;
    }
    const char *ps_name;
    if (o->textured) ps_name = "air:ps-tex";
    else if (n_color >= 4u) ps_name = "ps_air4";
    else if (n_color == 3u) ps_name = "ps_air3";
    else if (n_color == 2u) ps_name = "ps_air";
    else ps_name = "air:ps-solid";
    nvmtl_g2_runtime_capture_set_pipeline(cap, &pd, "vs_air", ps_name);
    if (o->textured) {
        nvmtl_g1_surface_desc ts;
        memset(&ts, 0, sizeof ts);
        ts.surface_id = 21u;
        ts.plane = 0u;
        ts.vmid_b_va = o->sample_va;
        ts.vmid_a_va = o->sample_va_a;
        ts.width = 64u;
        ts.height = 64u;
        ts.row_pitch_bytes = o->sample_pitch ? o->sample_pitch : 256u;
        ts.alloc_bytes = o->sample_alloc ? o->sample_alloc : (64ull * (uint64_t)ts.row_pitch_bytes);
        ts.mip_count = 1u;
        ts.mip_level = 0u;
        ts.slice = 0u;
        ts.array_length = 1u;
        ts.sample_count = 1u;
        ts.format = o->sample_fmt ? o->sample_fmt : NVMTL_G1_FMT_BGRA8_UNORM;
        ts.tiling = o->sample_tiling ? o->sample_tiling : NVMTL_G1_TILING_LINEAR_BUFFER;
        ts.tex_type = NVMTL_G1_TEX_2D;
        ts.last_owner = NVMTL_G1_OWNER_NATIVE;
        nvmtl_g2_runtime_capture_set_frag_texture_ex(cap, 0u, &ts, o->sample_gfx_fmt);
        nvmtl_g1_sampler_desc ss;
        memset(&ss, 0, sizeof ss);
        ss.min_filter = NVMTL_G1_FILTER_NEAREST;
        ss.mag_filter = NVMTL_G1_FILTER_NEAREST;
        ss.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
        ss.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
        ss.max_anisotropy = 1u;
        nvmtl_g2_runtime_capture_set_frag_sampler(cap, 0u, &ss);
    }

    /* Depth state: LEQUAL test + write enabled when depth attachment present. */
    if (o->use_depth != 0) {
        nvmtl_g2_runtime_depth_stencil ds;
        memset(&ds, 0, sizeof ds);
        ds.depth_write_enable = 1u;
        ds.depth_compare_function = NVMTL_G2_MTL_CMP_LEQUAL;
        nvmtl_g2_runtime_capture_set_depth_stencil(cap, &ds);
    }

    nvmtl_g2_runtime_capture_set_vertex_buffer(cap, 0u, MP_G2_VBO_VA, MP_G2_VBO_VA_A,
                                               MP_NATIVE_VB, 4096ull, 0ull, 16u);
    nvmtl_g2_runtime_capture_set_fragment_buffer(cap, 0u, MP_G2_FBO_VA, MP_G2_FBO_VA_A,
                                                 MP_NATIVE_FB, 256ull, 0ull);

    nvmtl_g2_runtime_draw_desc dd;
    memset(&dd, 0, sizeof dd);
    dd.mtl_prim_type = NVMTL_G2_MTL_PRIM_TRIANGLE;
    dd.mtl_index_type = NVMTL_G2_MTL_INDEX_UINT16;
    dd.instance_count = 1u;
    dd.vertex_count = 3u;
    if (o->indexed) {
        dd.indexed = 1;
        dd.index_count = 6u;
        dd.ibo_va_b = MP_G2_IBO_VA;
        dd.ibo_va_a = MP_G2_IBO_VA_A;
        dd.ibo_buf_size = 1024ull;
        dd.ibo_offset = 0ull;
        dd.ibo_native_buf = MP_NATIVE_IB;
    }
    nvmtl_g2_runtime_capture_record_draw(cap, &dd);
    nvmtl_g2_runtime_capture_end(cap);
    return cap;
}

/* ---- Test Rig Helpers -------------------------------------------------------------------------------------------- */

typedef struct {
    mp_compile_ctx mc;
    mp_submit_ctx m;
    uint8_t set0[MP_SET0_CAP];
    nvmtl_mp_submit_io io;
    nvmtl_mp_submit_result res;
} mp_rig;

static void mp_rig_init(mp_rig *r)
{
    memset(&r->mc, 0, sizeof r->mc);
    memset(&r->m, 0, sizeof r->m);
    r->m.next_isa_va = MP_VS_ISA_VA;
    r->m.next_seqno = 77ull;
    memset(r->set0, 0, sizeof r->set0);
    memset(&r->io, 0, sizeof r->io);
    memset(&r->res, 0, sizeof r->res);
    r->io.register_isa = mp_mock_register_isa;
    r->io.alloc_scratch = mp_mock_alloc_scratch;
    r->io.submit_ib = mp_mock_submit_ib;
    r->io.ctx = &r->m;
    r->io.attr_ring_va = MP_ATTR_RING_VA;
    r->io.attr_ring_bytes = MP_ATTR_RING_BYTES;
    r->io.set0_va = MP_SET0_VA;
    r->io.set0_cpu_buf = r->set0;
    r->io.set0_cap = sizeof r->set0;
    r->io.fence_va = 0ull;
    r->io.fence_seq = 0ull;
    nvmtl_g1_runtime_set_graphics_compiler_hook(mp_mock_compile, &r->mc);
}

static void mp_rig_destroy(mp_rig *r)
{
    if (r->m.last_ib) free(r->m.last_ib);
    r->m.last_ib = NULL;
}

static void mp_configure_g1_g2(void)
{
    nvmtl_g1_runtime_configure(MP_PROG, "native", MP_PROG, NULL, NULL, 1);
    nvmtl_g2_runtime_configure(MP_PROG, "native", MP_PROG, NULL, "1", NULL, 1);
    nvmtl_mp_stats_reset();
}

/* ---- Packet-Level IB Walk Helpers -------------------------------------------------------------------------------- */

typedef struct {
    uint32_t op;
    size_t   pos;       /* offset of header dword */
    uint32_t payload;   /* payload dwords */
} mp_pkt_view;

/* Walk packets; returns 0 on clean framing. */
static int mp_walk_packets(const uint32_t *ib, size_t ndw,
                           int (*cb)(const uint32_t *ib, size_t pos, uint32_t op, uint32_t payload, void *ctx),
                           void *ctx)
{
    size_t pos = 0u;
    if (!ib || ndw == 0u) return -1;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        /* Stop before the 2 trailing verified clear NOPs (0xFFFF1000 uses a sentinel
         * count field 0x3FFF that is not a real payload length). */
        if (hdr == NVMTL_PM4_VERIFIED_CLEAR_NOP) break;
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        uint32_t pay;
        if (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) pay = 0u;
        else pay = cnt + 1u;
        if (1u + (size_t)pay > ndw - pos) return -1;
        if (cb && cb(ib, pos, op, pay, ctx) != 0) return -1;
        pos += 1u + (size_t)pay;
    }
    return 0;
}

typedef struct {
    uint32_t vgt_flush_count;
    uint32_t pws_release_count;
    uint32_t pws_cb_db_release_count;
    uint32_t pws_cb_only_release_count;
    uint32_t pws_release_nonzero_w2_7;
    uint32_t pws_acquire_count;
    uint32_t pws_acquire_full_inv_count;
    uint32_t eop_fence_count;
    uint64_t eop_fence_va;
    uint64_t eop_fence_seq;
    int      eop_fence_pws_enable_set;
    int      saw_acquire_before_fence;
    uint32_t draw_auto_count;
    uint32_t draw_index2_count;
    uint32_t vrs_ctx_zero_count;
    uint32_t vrs_ge_zero_count;
    uint32_t db_depth_control_zero_count;
    uint32_t db_z_info_zero_count;
    uint32_t db_stencil_info_zero_count;
    uint32_t cb_blend0_zero_count;
    uint32_t cb_blend1_zero_count;
    uint32_t cb_color_control_normal_copy_count;
    uint32_t cb_target_mask_count;
    uint32_t scissor_tl_br_pairs;
    uint32_t scissor_last_tl;
    uint32_t scissor_last_br;
    uint32_t baryc_sample_count;
    uint32_t baryc_zero_count;
    uint32_t baryc_bad_count;
    uint32_t baryc_last;
    uint32_t db_sw_mode24_count;
    uint32_t db_base_unaligned_count;
    uint32_t cb_color0_base_count;
    uint32_t cb_color1_base_count;
    /* Inter-pass sequence tracker: index of packet where full-inv PWS ACQUIRE appears. */
    int      saw_full_inv_before_next_draw;
    int      saw_cold_reset_after_full_inv;
    uint32_t full_inv_then_cold_reset_transitions;
    int      first_full_inv_at_draws;
    int      pending_acquire_seen;
    int      acquire_then_release_without_acquire;
} mp_ib_trace;

static int mp_trace_cb(const uint32_t *ib, size_t pos, uint32_t op, uint32_t pay, void *vctx)
{
    mp_ib_trace *t = (mp_ib_trace *)vctx;
    const uint32_t hdr = ib[pos];
    const uint32_t extra = (hdr >> 28) & 0x3u;

    if (op == NVMTL_GFX11_PKT3_EVENT_WRITE && pay >= 1u) {
        const uint32_t ev = ib[pos + 1u] & 0x3Fu;
        if (ev == NVMTL_G1_V_028A90_VGT_FLUSH) t->vgt_flush_count++;
    } else if (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO && pay >= 2u) {
        t->draw_auto_count++;
        if (t->baryc_last != NVMTL_G1_SPI_BARYC_CNTL_SAMPLE_LOC) t->baryc_bad_count++;
        if (t->pending_acquire_seen && t->saw_cold_reset_after_full_inv) {
            t->full_inv_then_cold_reset_transitions++;
            t->pending_acquire_seen = 0;
            t->saw_cold_reset_after_full_inv = 0;
        }
    } else if (op == NVMTL_G2_PKT3_DRAW_INDEX_2 && pay >= 5u) {
        t->draw_index2_count++;
        if (t->baryc_last != NVMTL_G1_SPI_BARYC_CNTL_SAMPLE_LOC) t->baryc_bad_count++;
        if (t->pending_acquire_seen && t->saw_cold_reset_after_full_inv) {
            t->full_inv_then_cold_reset_transitions++;
            t->pending_acquire_seen = 0;
            t->saw_cold_reset_after_full_inv = 0;
        }
    } else if (op == NVMTL_GFX11_PKT3_RELEASE_MEM && pay >= 7u) {
        const uint32_t w1 = ib[pos + 1u];
        const uint32_t w2 = ib[pos + 2u];
        const int pws = ((w1 & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) != 0u);
        if (pws) {
            const uint32_t ev = w1 & 0x3Fu;
            t->pws_release_count++;
            if (ev == NVMTL_GFX11_V_028A90_CACHE_FLUSH_AND_INV_TS) t->pws_cb_db_release_count++;
            if (ev == NVMTL_GFX11_V_028A90_FLUSH_AND_INV_CB_DATA_TS) t->pws_cb_only_release_count++;
            if (w2 != 0u || ib[pos + 3u] != 0u || ib[pos + 4u] != 0u ||
                ib[pos + 5u] != 0u || ib[pos + 6u] != 0u || ib[pos + 7u] != 0u)
                t->pws_release_nonzero_w2_7++;
        } else {
            const uint32_t data_sel = (w2 >> 29) & 0x7u;
            if (data_sel == NVMTL_G1_V_492_DATA_64BIT) {
                t->eop_fence_count++;
                t->eop_fence_va = (uint64_t)ib[pos + 3u] | ((uint64_t)ib[pos + 4u] << 32);
                t->eop_fence_seq = (uint64_t)ib[pos + 5u] | ((uint64_t)ib[pos + 6u] << 32);
                if ((w1 & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) != 0u) t->eop_fence_pws_enable_set = 1;
                t->saw_acquire_before_fence = t->pws_acquire_count > 0u ? 1 : 0;
            }
        }
    } else if (op == NVMTL_GFX11_PKT3_ACQUIRE_MEM && pay >= 7u) {
        const uint32_t w1 = ib[pos + 1u];
        const uint32_t w6 = ib[pos + 6u];
        const uint32_t gcr = ib[pos + 7u];
        const int is_pws = ((w1 & NVMTL_GFX11_S_581B_PWS_ENA2(1u)) != 0u) &&
                           ((w6 & NVMTL_GFX11_S_586B_PWS_ENA(1u)) != 0u);
        if (is_pws) {
            t->pws_acquire_count++;
            if ((gcr & NVMTL_MP_INTERPASS_GCR_INV_MASK) == NVMTL_MP_INTERPASS_GCR_INV_MASK) {
                t->pws_acquire_full_inv_count++;
                t->pending_acquire_seen = 1;
                t->saw_cold_reset_after_full_inv = 0;
            }
        }
    } else if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG && pay >= 2u) {
        const uint32_t base = NVMTL_GFX11_CONTEXT_REG_BASE + ((ib[pos + 1u] & 0xFFFFu) << 2);
        const uint32_t nv = pay - 1u;
        for (uint32_t i = 0u; i < nv; i++) {
            const uint32_t r = base + i * 4u;
            const uint32_t v = ib[pos + 2u + i];
            if (r == NVMTL_R_0283D0_PA_SC_VRS_OVERRIDE_CNTL && v == 0u) t->vrs_ctx_zero_count++;
            if (r == NVMTL_R_028800_DB_DEPTH_CONTROL && v == 0u) {
                t->db_depth_control_zero_count++;
                if (t->pending_acquire_seen) t->saw_cold_reset_after_full_inv = 1;
            }
            if (r == NVMTL_R_028040_DB_Z_INFO && v == 0u) t->db_z_info_zero_count++;
            if (r == NVMTL_R_028044_DB_STENCIL_INFO && v == 0u) t->db_stencil_info_zero_count++;
            if (r == NVMTL_R_028780_CB_BLEND0_CONTROL && v == 0u) {
                t->cb_blend0_zero_count++;
                if (t->pending_acquire_seen) t->saw_cold_reset_after_full_inv = 1;
            }
            if (r == NVMTL_G2_CB_BLEND_CONTROL(1u) && v == 0u) t->cb_blend1_zero_count++;
            if (r == NVMTL_R_028808_CB_COLOR_CONTROL &&
                v == (NVMTL_S_028808_MODE(NVMTL_V_028808_CB_NORMAL) |
                      NVMTL_S_028808_ROP3(NVMTL_V_028808_ROP3_COPY)))
                t->cb_color_control_normal_copy_count++;
            if (r == NVMTL_R_028238_CB_TARGET_MASK && v == 0xFu) t->cb_target_mask_count++;
            if (r == NVMTL_R_028240_PA_SC_GENERIC_SCISSOR_TL && i + 1u < nv) {
                t->scissor_tl_br_pairs++;
                t->scissor_last_tl = v;
                t->scissor_last_br = ib[pos + 2u + i + 1u];
                if (t->pending_acquire_seen) t->saw_cold_reset_after_full_inv = 1;
            }
            if (r == NVMTL_R_0286E0_SPI_BARYC_CNTL) {
                t->baryc_last = v;
                if (v == NVMTL_G1_SPI_BARYC_CNTL_SAMPLE_LOC) {
                    t->baryc_sample_count++;
                    if (t->pending_acquire_seen) t->saw_cold_reset_after_full_inv = 1;
                } else if (v == 0u) {
                    /* G1/G2 cold-state preamble resets SPI_BARYC_CNTL to 0 before PS pipeline. */
                    t->baryc_zero_count++;
                } else {
                    t->baryc_bad_count++;
                }
            }
            if (r == NVMTL_R_028C60_CB_COLOR0_BASE && v != 0u) t->cb_color0_base_count++;
            if (r == NVMTL_G2_CB_COLOR_BASE(1u) && v != 0u) t->cb_color1_base_count++;
        }
        /* Detect DB_Z_INFO active with SW_MODE==24 and DB base 64KiB alignment inside the same packet. */
        for (uint32_t i = 0u; i < nv; i++) {
            const uint32_t r = base + i * 4u;
            const uint32_t v = ib[pos + 2u + i];
            if (r == NVMTL_R_028040_DB_Z_INFO && (v & 0x3u) != 0u && ((v >> 4) & 0x1Fu) == 24u)
                t->db_sw_mode24_count++;
            if ((r == NVMTL_G2_R_028048_DB_Z_READ_BASE || r == NVMTL_G2_R_028050_DB_Z_WRITE_BASE ||
                 r == NVMTL_G2_R_02804C_DB_STENCIL_READ_BASE || r == NVMTL_G2_R_028054_DB_STENCIL_WRITE_BASE) &&
                v != 0u && (v & 0xFFu) != 0u)
                t->db_base_unaligned_count++;
        }
    } else if (op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG && pay >= 2u) {
        const uint32_t base = NVMTL_GFX11_UCONFIG_REG_BASE + ((ib[pos + 1u] & 0xFFFFu) << 2);
        const uint32_t v = ib[pos + 2u];
        if (base == NVMTL_R_03098C_GE_VRS_RATE && v == 0u) t->vrs_ge_zero_count++;
    }
    (void)extra;
    return 0;
}

/* ---- Test 1: Strict Default-OFF Gate Contract -------------------------------------------------------------------- */

static void test_gate_default_off(void)
{
    mp_rig r;
    mp_rig_init(&r);

    mp_g2_opts g2o;
    mp_g2_opts_defaults(&g2o);
    nvmtl_g2_runtime_capture *g2 = mp_make_g2_pass(&g2o);
    nvmtl_g1_runtime_capture *g1 = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A, MP_G2_RT0_VA, MP_G2_RT0_VA_A, 0ull, 1);
    CHECK(g2 != NULL && g1 != NULL, "gate test captures allocated");

    /* Default unset env => gate OFF. */
    nvmtl_g1_runtime_configure(MP_PROG, NULL, NULL, NULL, NULL, 1);
    nvmtl_g2_runtime_configure(MP_PROG, NULL, NULL, NULL, NULL, NULL, 1);
    nvmtl_mp_stats_reset();

    nvmtl_mp_cb_capture *cb = nvmtl_mp_cb_capture_create();
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, g2, 0) == 0, "add G2 pass");
    CHECK(nvmtl_mp_cb_capture_add_g1_pass(cb, g1, 0) == 0, "add G1 pass");
    CHECK(nvmtl_mp_cb_capture_pass_count(cb) == 2u, "pass_count == 2");
    CHECK(nvmtl_mp_cb_capture_has_g2_pass(cb) == 1 && nvmtl_mp_cb_capture_has_g1_pass(cb) == 1,
          "has_g1 and has_g2 flags");
    CHECK(nvmtl_mp_cb_capture_pass_kind_at(cb, 0u) == NVMTL_MP_PASS_G2 &&
          nvmtl_mp_cb_capture_pass_kind_at(cb, 1u) == NVMTL_MP_PASS_G1, "pass kind order");
    CHECK(nvmtl_mp_cb_capture_pass_kind_at(cb, 99u) == NVMTL_MP_PASS_NONE, "out-of-range pass kind NONE");

    CHECK(nvmtl_mp_encode_and_submit(cb, &r.io, &r.res) == -1, "default OFF refuses multi-pass");
    CHECK(r.m.submit_calls == 0, "default OFF performs 0 GPU submissions");
    CHECK((r.res.fallback_mask & NVMTL_MP_FB_GATE_OFF) != 0ull, "fallback mask GATE_OFF");
    CHECK(nvmtl_mp_last_error()[0] != '\0', "last_error populated on gate refusal");

    /* Native backend + allow proc, but G2 unset => G2 pass must still fail closed. */
    nvmtl_g1_runtime_configure(MP_PROG, "native", MP_PROG, NULL, NULL, 1);
    nvmtl_g2_runtime_configure(MP_PROG, "native", MP_PROG, NULL, NULL, NULL, 1);
    CHECK(nvmtl_mp_encode_and_submit(cb, &r.io, &r.res) == -1, "G2 pass without NVMTL_RENDER_G2=1 fails closed");
    CHECK(r.m.submit_calls == 0, "G2 gate refusal performs 0 submissions");
    CHECK((r.res.fallback_mask & NVMTL_MP_FB_GATE_OFF) != 0ull, "G2 gate refusal mask GATE_OFF");

    /* Kill switch overrides everything. */
    nvmtl_g1_runtime_configure(MP_PROG, "native", MP_PROG, "1", NULL, 1);
    nvmtl_g2_runtime_configure(MP_PROG, "native", MP_PROG, "1", "1", NULL, 1);
    CHECK(nvmtl_mp_encode_and_submit(cb, &r.io, &r.res) == -1, "kill switch overrides G1+G2");
    CHECK(r.m.submit_calls == 0 && (r.res.fallback_mask & NVMTL_MP_FB_GATE_OFF) != 0ull,
          "kill switch refusal GATE_OFF, 0 submits");

    /* Wildcard allow-proc rejected. */
    nvmtl_g1_runtime_configure(MP_PROG, "native", "*", NULL, NULL, 1);
    nvmtl_g2_runtime_configure(MP_PROG, "native", "*", NULL, "1", NULL, 1);
    CHECK(nvmtl_mp_encode_and_submit(cb, &r.io, &r.res) == -1 && r.m.submit_calls == 0,
          "wildcard allow proc rejected");
    nvmtl_mp_cb_capture_destroy(cb);

    /* NULL / empty capture checks. */
    nvmtl_mp_cb_capture *empty = nvmtl_mp_cb_capture_create();
    mp_configure_g1_g2();
    CHECK(nvmtl_mp_encode_and_submit(empty, &r.io, &r.res) == -1 &&
          (r.res.fallback_mask & NVMTL_MP_FB_EMPTY_OR_OVERFLOW) != 0ull && r.m.submit_calls == 0,
          "empty CB fails closed EMPTY_OR_OVERFLOW");
    CHECK(nvmtl_mp_encode_and_submit(NULL, &r.io, &r.res) == -1 &&
          (r.res.fallback_mask & NVMTL_MP_FB_NULL_OR_MALFORMED) != 0ull, "null CB fails closed");
    CHECK(nvmtl_mp_encode_and_submit(empty, NULL, &r.res) == -1, "null io fails closed");
    CHECK(nvmtl_mp_encode_and_submit(empty, &r.io, NULL) == -1, "null result fails closed");

    /* Capability queries on NULL. */
    CHECK(nvmtl_mp_cb_capture_pass_count(NULL) == 0u &&
          nvmtl_mp_cb_capture_has_g1_pass(NULL) == 0 &&
          nvmtl_mp_cb_capture_has_g2_pass(NULL) == 0 &&
          nvmtl_mp_cb_capture_native_buf_count(NULL) == 0u &&
          nvmtl_mp_cb_capture_ineligible_mask(NULL) == NVMTL_MP_FB_NULL_OR_MALFORMED,
          "null capture queries safe");
    nvmtl_mp_cb_capture_destroy(empty);

    nvmtl_g1_runtime_capture_destroy(g1);
    nvmtl_g2_runtime_capture_destroy(g2);
    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    mp_rig_destroy(&r);
}

/* ---- Test 2: G2 3D -> Inter-Pass Barrier -> G1 2D RT-to-Texture Chain ------------------------------------------- */

static void test_g2_to_g1_rt_to_texture_chain(void)
{
    mp_rig r;
    mp_rig_init(&r);
    mp_configure_g1_g2();

    mp_g2_opts g2o;
    mp_g2_opts_defaults(&g2o);
    g2o.indexed = 1;
    g2o.use_rt1 = 1;
    g2o.use_depth = 1;
    nvmtl_g2_runtime_capture *g2 = mp_make_g2_pass(&g2o);
    /* Pass 2 (G1 2D compositor): samples Pass 1 RT0 (MP_G2_RT0_VA) as a 2D texture,
     * premultiplied SrcOver blend + inner scissor, writes to MP_G1_RT_VA. */
    nvmtl_g1_runtime_capture *g1 = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A,
                                                   MP_G2_RT0_VA, MP_G2_RT0_VA_A, 0ull, 1);

    nvmtl_mp_cb_capture *cb = nvmtl_mp_cb_capture_create();
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, g2, 1) == 0, "add G2 3D pass");
    CHECK(nvmtl_mp_cb_capture_add_g1_pass(cb, g1, 1) == 0, "add G1 2D compositor pass");

    /* Native buffer dedup check: G2 contributed RT0, RT1, D32F, VB, FB, IB (6); G1 added none. */
    CHECK(nvmtl_mp_cb_capture_native_buf_count(cb) >= 5u, "native buffers collected");

    r.io.fence_va = MP_FENCE_VA;
    r.io.fence_seq = MP_FENCE_SEQ;

    const int rc = nvmtl_mp_encode_and_submit(cb, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "G2->G1 encode failed: %s\n", nvmtl_mp_last_error());
    CHECK(rc == 0, "G2 3D -> G1 2D RT-to-texture chain encodes & submits");
    CHECK(r.m.submit_calls == 1, "single unified GPU submission for multi-pass CB");
    CHECK(r.m.last_ib != NULL && r.m.last_ib_dwords > 64u, "unified IB captured");

    /* Result summary fields. */
    CHECK(r.res.pass_count == 2u && r.res.g2_pass_count == 1u && r.res.g1_pass_count == 1u,
          "result pass counts G2=1 G1=1");
    CHECK(r.res.transitions_emitted == 1u, "1 inter-pass transition emitted");
    CHECK(r.res.rt_to_texture_transitions == 1u, "1 RT-to-texture transition detected");
    CHECK(r.res.total_draws == 2u, "total draws == 2 across passes");
    CHECK(r.res.fallback_mask == NVMTL_MP_FB_NONE, "zero fallback mask on success");
    CHECK(r.res.seqno == 77ull, "fence/seqno propagated from submit_ib");
    CHECK(r.m.last_tail0 == NVMTL_PM4_VERIFIED_CLEAR_NOP &&
          r.m.last_tail1 == NVMTL_PM4_VERIFIED_CLEAR_NOP, "two tail clear NOPs appended");

    /* Inter-pass transition descriptor checks. */
    const nvmtl_mp_transition_desc *tr = &r.res.transitions[0];
    CHECK(tr->from_pass_index == 0u && tr->to_pass_index == 1u &&
          tr->from_kind == NVMTL_MP_PASS_G2 && tr->to_kind == NVMTL_MP_PASS_G1,
          "transition describes G2 pass 0 -> G1 pass 1");
    CHECK(tr->flush_cb == 1 && tr->flush_db == 1, "transition flushes CB + DB (Pass 0 used D32F depth)");
    CHECK(tr->inv_tcp_gl1_gl2 == 1, "transition invalidates TCP/GL1/GL2");
    CHECK(tr->rt_to_texture_edge == 1, "transition flags RT-to-texture edge");
    CHECK(tr->cold_state_reset == 1, "transition emits cold-state reset");
    CHECK(tr->rt_width_next == 64u && tr->rt_height_next == 64u, "transition carries next RT dims");

    /* Packet-level walk over unified IB (excluding 2 tail NOPs). */
    mp_ib_trace t;
    memset(&t, 0, sizeof t);
    CHECK(mp_walk_packets(r.m.last_ib, (size_t)r.m.last_ib_dwords - 2u, mp_trace_cb, &t) == 0,
          "unified IB packet framing intact");
    CHECK(t.draw_index2_count == 1u && t.draw_auto_count == 1u,
          "IB contains 1 DRAW_INDEX_2 (G2 indexed) + 1 DRAW_INDEX_AUTO (G1 quad)");
    CHECK(t.pws_release_nonzero_w2_7 == 0u, "every PWS RELEASE_MEM has w2..w7 == 0");
    CHECK(t.pws_cb_db_release_count >= 2u, "CB+DB CACHE_FLUSH_AND_INV_TS PWS flushes emitted (Pass 0 + barrier)");
    CHECK(t.pws_cb_only_release_count >= 1u, "CB-only FLUSH_AND_INV_CB_DATA_TS PWS flush emitted (G1 pass)");
    CHECK(t.pws_acquire_count >= 2u, "PWS ACQUIRE_MEM emitted after every PWS flush");
    CHECK(t.pws_acquire_full_inv_count >= 1u, "inter-pass PWS ACQUIRE_MEM has GLV+GL1+GL2 invalidation");
    CHECK(t.full_inv_then_cold_reset_transitions == 1u,
          "inter-pass barrier: full-inv ACQUIRE -> cold-state reset -> next pass draw");
    CHECK(t.eop_fence_count == 1u, "exactly one separate 64-bit EOP fence RELEASE_MEM");
    CHECK(t.eop_fence_pws_enable_set == 0, "EOP fence RELEASE_MEM has PWS_ENABLE=0 (never merged)");
    CHECK(t.saw_acquire_before_fence == 1, "EOP fence appears after final PWS ACQUIRE_MEM");
    CHECK(t.eop_fence_va == MP_FENCE_VA && t.eop_fence_seq == MP_FENCE_SEQ,
          "EOP fence writes exact fence_va and fence_seq");
    CHECK(t.vrs_ctx_zero_count >= 1u && t.vrs_ge_zero_count >= 1u, "VRS 1x1 reset emitted in barrier");
    CHECK(t.db_depth_control_zero_count >= 1u, "DB_DEPTH_CONTROL=0 emitted in barrier");
    CHECK(t.db_z_info_zero_count >= 1u && t.db_stencil_info_zero_count >= 1u,
          "DB_Z_INFO=0 and DB_STENCIL_INFO=0 emitted in barrier");
    CHECK(t.cb_blend0_zero_count >= 1u && t.cb_blend1_zero_count >= 1u,
          "CB_BLEND0/1_CONTROL=0 emitted in barrier");
    CHECK(t.cb_color_control_normal_copy_count >= 1u, "CB_COLOR_CONTROL=CB_NORMAL|ROP3_COPY reset emitted");
    CHECK(t.cb_target_mask_count >= 1u, "CB_TARGET_MASK=0xF reset emitted");
    CHECK(t.scissor_tl_br_pairs >= 1u, "PA_SC_GENERIC_SCISSOR_TL/BR reset pair emitted");
    CHECK(t.baryc_bad_count == 0u && t.baryc_sample_count >= 2u,
          "SPI_BARYC_CNTL=0x00020000 effective at every draw (G2/G0 preamble + PS pipeline set 0x20000)");
    CHECK(t.db_sw_mode24_count >= 1u && t.db_base_unaligned_count == 0u,
          "DB_Z_INFO active with SW_MODE=24 and 64 KiB aligned DB VA");
    CHECK(t.cb_color0_base_count >= 2u && t.cb_color1_base_count >= 1u,
          "both passes emit CB_COLOR0_BASE and G2 pass emits MRT1 CB_COLOR1_BASE");

    /* Exact direct validation of the emitted IB with expected_transitions=1, expect_fence=1. */
    nvmtl_mp_ib_validate_info vi;
    CHECK(nvmtl_mp_validate_ib(r.m.last_ib, (size_t)r.m.last_ib_dwords, 1u, 1, &vi) == 0,
          "nvmtl_mp_validate_ib accepts emitted 2-pass IB (all 7 GFX11 invariants)");
    CHECK(vi.draw_index2_count == 1u && vi.draw_auto_count == 1u &&
          vi.pws_cb_db_flush_count >= 2u && vi.pws_cb_only_flush_count >= 1u &&
          vi.interpass_tex_inv_count == 1u && vi.eop_fence_count == 1u &&
          vi.vrs_reset_count >= 1u && vi.db_reset_count >= 1u && vi.blend_reset_count >= 1u &&
          vi.scissor_reset_count >= 2u && vi.baryc_invariant_count >= 2u &&
          vi.db_sw_mode24_count >= 1u && vi.tail_nop_count == 2u,
          "validate_info counters match emitted packet structure");
    CHECK(r.res.validate_info.draw_index2_count == 1u &&
          r.res.validate_info.eop_fence_count == 1u &&
          r.res.validate_info.tail_nop_count == 2u,
          "res.validate_info populated");

    /* Check that the final two packets before tail NOPs are PWS ACQUIRE_MEM then EOP fence. */
    {
        const size_t ndw = (size_t)r.m.last_ib_dwords - 2u;
        /* Last packet at ndw-8 is the 8-dword EOP fence RELEASE_MEM. */
        CHECK(ndw >= 8u && ((r.m.last_ib[ndw - 8u] >> 8) & 0xFFu) == NVMTL_GFX11_PKT3_RELEASE_MEM,
              "final non-NOP packet is EOP fence RELEASE_MEM");
        CHECK(ndw >= 16u && ((r.m.last_ib[ndw - 16u] >> 8) & 0xFFu) == NVMTL_GFX11_PKT3_ACQUIRE_MEM,
              "preceding packet is final PWS ACQUIRE_MEM");
    }

    /* Poison range dedup check: >= 1 poison range collected and no duplicates. */
    CHECK(r.m.n_poison >= 3u, "poison ranges collected from G2 and G1 passes");
    {
        int dup = 0;
        for (uint32_t i = 0u; i < r.m.n_poison; i++) {
            for (uint32_t j = i + 1u; j < r.m.n_poison; j++) {
                if (r.m.last_poison_va[i] == r.m.last_poison_va[j]) dup = 1;
            }
        }
        CHECK(dup == 0, "poison ranges deduplicated across passes");
    }

    nvmtl_mp_cb_capture_destroy(cb);
    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    mp_rig_destroy(&r);
}

/* ---- Wave 14 W14-NM1: G2 -> G2 Render-to-Texture within one command buffer -------------------------------------- */

static void test_g2_to_g2_rt_to_texture_chain(void)
{
    mp_rig r;
    mp_rig_init(&r);
    mp_configure_g1_g2();

    /* Pass A: G2 3D renders into MP_G2_RT0_VA with D32F depth (no MRT1). */
    mp_g2_opts a;
    mp_g2_opts_defaults(&a);
    a.use_rt1 = 0;
    a.use_depth = 1;
    a.indexed = 1;
    nvmtl_g2_runtime_capture *g2a = mp_make_g2_pass(&a);

    /* Pass B: G2 3D samples Pass A's RT0 as a 2D SRV and writes MP_G1_RT_VA. */
    mp_g2_opts b;
    mp_g2_opts_defaults(&b);
    b.use_rt1 = 0;
    b.use_depth = 0;
    b.indexed = 0;
    b.rt0_va = MP_G1_RT_VA;
    b.rt0_va_a = MP_G1_RT_VA_A;
    b.textured = 1;
    b.sample_va = MP_G2_RT0_VA;
    b.sample_va_a = MP_G2_RT0_VA_A;
    nvmtl_g2_runtime_capture *g2b = mp_make_g2_pass(&b);

    nvmtl_mp_cb_capture *cb = nvmtl_mp_cb_capture_create();
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, g2a, 1) == 0, "W14 RTT add G2 Pass A");
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, g2b, 1) == 0, "W14 RTT add G2 Pass B");

    r.io.fence_va = MP_FENCE_VA;
    r.io.fence_seq = MP_FENCE_SEQ;
    const int rc = nvmtl_mp_encode_and_submit(cb, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "W14 G2->G2 RTT encode failed: %s\n", nvmtl_mp_last_error());
    CHECK(rc == 0 && r.m.submit_calls == 1, "W14 G2->G2 RTT encodes & submits in one unified IB");
    CHECK(r.res.g2_pass_count == 2u && r.res.g1_pass_count == 0u &&
          r.res.transitions_emitted == 1u && r.res.rt_to_texture_transitions == 1u,
          "W14 G2->G2 RTT reports 2 G2 passes + 1 RT-to-texture transition");
    const nvmtl_mp_transition_desc *tr = &r.res.transitions[0];
    CHECK(tr->from_kind == NVMTL_MP_PASS_G2 && tr->to_kind == NVMTL_MP_PASS_G2 &&
          tr->flush_cb == 1 && tr->flush_db == 1 && tr->inv_tcp_gl1_gl2 == 1 &&
          tr->rt_to_texture_edge == 1 && tr->cold_state_reset == 1,
          "W14 G2->G2 transition flushes CB+DB, invalidates TCP/GL1/GL2, resets cold state");
    CHECK(tr->rt_width_next == 64u && tr->rt_height_next == 64u, "W14 RTT transition carries next RT dims");

    /* The Set-0 table (Pass A untextured, Pass B textured) holds a 2D SW_LINEAR T# for Pass A's RT. */
    uint32_t t0 = 0u, w1 = 0u, w2 = 0u, w3 = 0u, w4 = 0u;
    memcpy(&t0, r.set0 + 0u, 4u);
    memcpy(&w1, r.set0 + 4u, 4u);
    memcpy(&w2, r.set0 + 8u, 4u);
    memcpy(&w3, r.set0 + 12u, 4u);
    memcpy(&w4, r.set0 + 16u, 4u);
    CHECK(t0 == (uint32_t)((MP_G2_RT0_VA >> 8) & 0xFFFFFFFFull) &&
          ((w1 >> 20) & 0x1FFu) == NVMTL_GFX11_IMG_FMT_8_8_8_8_UNORM &&
          (((w1 >> 30) & 0x3u) | ((w2 & 0x3FFFu) << 2)) == 63u &&
          ((w2 >> 14) & 0xFFFFu) == 63u &&
          ((w3 >> 20) & 0x1Fu) == NVMTL_GFX11_SW_LINEAR &&
          ((w3 >> 28) & 0xFu) == NVMTL_GFX11_SQ_RSRC_IMG_2D &&
          (w4 & 0x1FFFu) == 63u,
          "W14 RTT Pass B Set-0 T# matches Pass A linear BGRA8 64x64 RT layout");

    nvmtl_mp_ib_validate_info vi;
    CHECK(nvmtl_mp_validate_ib(r.m.last_ib, (size_t)r.m.last_ib_dwords, 1u, 1, &vi) == 0,
          "W14 G2->G2 RTT unified IB passes all GFX11 multipass invariants");
    CHECK(vi.draw_index2_count == 1u && vi.draw_auto_count == 1u &&
          vi.interpass_tex_inv_count >= 1u &&
          vi.eop_fence_count == 1u && vi.tail_nop_count == 2u,
          "W14 RTT IB: indexed Pass A + auto Pass B, inter-pass texture invalidation, split 64-bit fence");

    nvmtl_mp_cb_capture_destroy(cb);
    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    mp_rig_destroy(&r);
}

/* ---- Test 3: G1 Textured -> G2 3D -> G1 Textured 3-Pass Sequence ------------------------------------------------ */

static void test_g1_g2_g1_three_pass_sequence(void)
{
    mp_rig r;
    mp_rig_init(&r);
    mp_configure_g1_g2();

    /* Pass 0: G1 textured sampling MP_G1_TEX_VA -> RT MP_G1_RT_VA (no DB). */
    nvmtl_g1_runtime_capture *g1a = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A,
                                                    MP_G1_TEX_VA, MP_G1_TEX_VA_A, 0ull, 0);
    /* Pass 1: G2 3D with D32F depth + 2-MRT -> RT0=MP_G2_RT0_VA, RT1=MP_G2_RT1_VA. */
    mp_g2_opts g2o;
    mp_g2_opts_defaults(&g2o);
    nvmtl_g2_runtime_capture *g2 = mp_make_g2_pass(&g2o);
    /* Pass 2: G1 textured sampling Pass 1 RT0 (MP_G2_RT0_VA) -> RT MP_G1_RT_VA. */
    nvmtl_g1_runtime_capture *g1b = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A,
                                                    MP_G2_RT0_VA, MP_G2_RT0_VA_A, 0ull, 1);

    nvmtl_mp_cb_capture *cb = nvmtl_mp_cb_capture_create();
    CHECK(nvmtl_mp_cb_capture_add_g1_pass(cb, g1a, 1) == 0, "add G1 pass 0");
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, g2, 1) == 0, "add G2 pass 1");
    CHECK(nvmtl_mp_cb_capture_add_g1_pass(cb, g1b, 1) == 0, "add G1 pass 2");

    const int rc = nvmtl_mp_encode_and_submit(cb, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "G1->G2->G1 encode failed: %s\n", nvmtl_mp_last_error());
    CHECK(rc == 0, "G1 -> G2 -> G1 3-pass sequence encodes & submits");
    CHECK(r.m.submit_calls == 1, "3-pass single unified submission");
    CHECK(r.res.pass_count == 3u && r.res.g1_pass_count == 2u && r.res.g2_pass_count == 1u,
          "3-pass counts G1=2 G2=1");
    CHECK(r.res.transitions_emitted == 2u, "2 inter-pass barriers emitted");
    CHECK(r.res.rt_to_texture_transitions == 1u, "pass 2 samples pass 1 RT0 (1 RT-to-texture edge)");
    CHECK(r.res.total_draws == 3u, "3 total draws across passes");
    CHECK(r.res.fallback_mask == NVMTL_MP_FB_NONE, "zero fallback mask");
    CHECK(r.res.set0_bytes_written >= 2u * NVMTL_G1_RUNTIME_SET0_SLOT_BYTES,
          "Set-0 sliced across both G1 textured passes (>= 128B)");

    /* Transition 0: G1 (no DB) -> G2 => flush_db == 0, rt_to_texture_edge == 0. */
    CHECK(r.res.transitions[0].from_kind == NVMTL_MP_PASS_G1 &&
          r.res.transitions[0].to_kind == NVMTL_MP_PASS_G2 &&
          r.res.transitions[0].flush_db == 0 &&
          r.res.transitions[0].rt_to_texture_edge == 0 &&
          r.res.transitions[0].cold_state_reset == 1,
          "transition 0: G1->G2, CB-only flush, no RT-to-texture edge");
    /* Transition 1: G2 (has DB) -> G1 => flush_db == 1, rt_to_texture_edge == 1. */
    CHECK(r.res.transitions[1].from_kind == NVMTL_MP_PASS_G2 &&
          r.res.transitions[1].to_kind == NVMTL_MP_PASS_G1 &&
          r.res.transitions[1].flush_db == 1 &&
          r.res.transitions[1].rt_to_texture_edge == 1 &&
          r.res.transitions[1].cold_state_reset == 1,
          "transition 1: G2->G1, CB+DB flush, RT-to-texture edge");

    /* Set-0 descriptors written into disjoint slices (pass 0 at offset 0, pass 2 at offset 64). */
    {
        int nz0 = 0, nz1 = 0;
        for (uint32_t i = 0u; i < NVMTL_G1_RUNTIME_SET0_SLOT_BYTES; i++) {
            if (r.set0[i] != 0u) nz0 = 1;
            if (r.set0[NVMTL_G1_RUNTIME_SET0_SLOT_BYTES + i] != 0u) nz1 = 1;
        }
        CHECK(nz0 == 1 && nz1 == 1, "both G1 textured passes wrote distinct Set-0 slices");
    }

    mp_ib_trace t;
    memset(&t, 0, sizeof t);
    CHECK(mp_walk_packets(r.m.last_ib, (size_t)r.m.last_ib_dwords, mp_trace_cb, &t) == 0,
          "3-pass IB packet framing intact");
    CHECK(t.draw_auto_count == 2u && t.draw_index2_count == 1u,
          "3-pass IB has 2 G1 DRAW_INDEX_AUTO + 1 G2 DRAW_INDEX_2");
    CHECK(t.pws_cb_db_release_count >= 2u && t.pws_cb_only_release_count >= 2u,
          "2 CB+DB flushes (G2 pass + barrier 1) and 2+ CB-only flushes (G1 passes + barrier 0)");
    CHECK(t.full_inv_then_cold_reset_transitions == 2u,
          "2 complete inter-pass barrier+cold-reset transitions observed");
    CHECK(t.eop_fence_count == 0u, "no EOP fence when fence_va == 0");

    nvmtl_mp_ib_validate_info vi;
    CHECK(nvmtl_mp_validate_ib(r.m.last_ib, (size_t)r.m.last_ib_dwords, 2u, 0, &vi) == 0,
          "nvmtl_mp_validate_ib accepts 3-pass IB (expected_transitions=2, expect_fence=0)");
    CHECK(vi.interpass_tex_inv_count == 2u, "2 inter-pass TCP/GL1/GL2 invalidations");
    CHECK(vi.pws_cb_only_flush_count >= 2u && vi.pws_cb_db_flush_count >= 2u,
          "validate_info flush breakdown");

    nvmtl_mp_cb_capture_destroy(cb);
    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    mp_rig_destroy(&r);
}

/* ---- Test 4: RT/Texture Feedback-Loop & Attachment Aliasing Fail-Closed Rejection -------------------------------- */

static void test_feedback_loop_rejected(void)
{
    mp_rig r;
    mp_rig_init(&r);
    mp_configure_g1_g2();

    /* (a) G1 RT == sampled fragment texture VA (exact same VA & bytes). */
    nvmtl_g1_runtime_capture *fb_self = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A,
                                                         MP_G1_RT_VA, MP_G1_RT_VA_A, 0ull, 0);
    nvmtl_mp_cb_capture *cb = nvmtl_mp_cb_capture_create();
    CHECK(nvmtl_mp_cb_capture_add_g1_pass(cb, fb_self, 1) == 0, "add G1 self-feedback pass");
    CHECK(nvmtl_mp_encode_and_submit(cb, &r.io, &r.res) == -1, "G1 RT==texture feedback loop rejected");
    CHECK(r.m.submit_calls == 0, "G1 self-feedback loop: 0 GPU submissions");
    CHECK((r.res.fallback_mask & NVMTL_MP_FB_FEEDBACK_LOOP) != 0ull, "fallback mask FEEDBACK_LOOP (exact VA)");
    CHECK(strstr(nvmtl_mp_last_error(), "feedback loop") != NULL, "last_error mentions feedback loop");
    nvmtl_mp_cb_capture_destroy(cb);

    /* (b) G1 partial byte-range overlap: RT [0x600000, 0x604000) vs texture [0x601000, ...) -> rejected. */
    nvmtl_g1_runtime_capture *fb_part = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A,
                                                         MP_G1_RT_VA + 0x1000ull, MP_G1_RT_VA_A + 0x1000ull,
                                                         0x8000ull, 0);
    cb = nvmtl_mp_cb_capture_create();
    CHECK(nvmtl_mp_cb_capture_add_g1_pass(cb, fb_part, 1) == 0, "add G1 partial-overlap feedback pass");
    CHECK(nvmtl_mp_encode_and_submit(cb, &r.io, &r.res) == -1, "G1 partial VMID B overlap rejected");
    CHECK(r.m.submit_calls == 0, "G1 partial-overlap: 0 DGPU submissions");
    CHECK((r.res.fallback_mask & NVMTL_MP_FB_FEEDBACK_LOOP) != 0ull, "fallback mask FEEDBACK_LOOP (partial overlap)");
    nvmtl_mp_cb_capture_destroy(cb);

    /* (c) G2 MRT0 and MRT1 aliasing same VA range -> rejected. */
    mp_g2_opts g2_alias;
    mp_g2_opts_defaults(&g2_alias);
    g2_alias.rt1_va = g2_alias.rt0_va;
    nvmtl_g2_runtime_capture *g2_mrt_alias = mp_make_g2_pass(&g2_alias);
    cb = nvmtl_mp_cb_capture_create();
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, g2_mrt_alias, 1) == 0, "add G2 MRT aliased pass");
    CHECK(nvmtl_mp_encode_and_submit(cb, &r.io, &r.res) == -1, "G2 MRT0==MRT1 aliasing rejected");
    CHECK(r.m.submit_calls == 0 && (r.res.fallback_mask & NVMTL_MP_FB_FEEDBACK_LOOP) != 0ull,
          "G2 MRT alias => FEEDBACK_LOOP, 0 submits");
    nvmtl_mp_cb_capture_destroy(cb);

    /* (d) G2 depth target overlapping color RT0 -> rejected. */
    mp_g2_opts g2_d_alias;
    mp_g2_opts_defaults(&g2_d_alias);
    g2_d_alias.depth_va = g2_d_alias.rt0_va; /* adjacent VA range overlaps [rt0, rt0+0x4000) */
    nvmtl_g2_runtime_capture *g2_da = mp_make_g2_pass(&g2_d_alias);
    cb = nvmtl_mp_cb_capture_create();
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, g2_da, 1) == 0, "add G2 depth/color overlapping pass");
    CHECK(nvmtl_mp_encode_and_submit(cb, &r.io, &r.res) == -1, "G2 depth overlapped with color RT rejected");
    CHECK(r.m.submit_calls == 0 && (r.res.fallback_mask & NVMTL_MP_FB_FEEDBACK_LOOP) != 0ull,
          "G2 depth/color overlap => FEEDBACK_LOOP, 0 submits");
    nvmtl_mp_cb_capture_destroy(cb);

    /* (e) Cross-pass readback in a later pass IS allowed (not a feedback loop): G2 RT0 -> G1 samples RT0. */
    mp_g2_opts g2_ok;
    mp_g2_opts_defaults(&g2_ok);
    nvmtl_g2_runtime_capture *g2 = mp_make_g2_pass(&g2_ok);
    nvmtl_g1_runtime_capture *g1 = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A,
                                                   MP_G2_RT0_VA, MP_G2_RT0_VA_A, 0ull, 1);
    cb = nvmtl_mp_cb_capture_create();
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, g2, 1) == 0 &&
          nvmtl_mp_cb_capture_add_g1_pass(cb, g1, 1) == 0, "add valid G2->G1 sequence");
    CHECK(nvmtl_mp_encode_and_submit(cb, &r.io, &r.res) == 0 && r.m.submit_calls == 1 &&
          r.res.rt_to_texture_transitions == 1u,
          "cross-pass RT->texture dependency succeeds cleanly after hazard rejections");
    nvmtl_mp_cb_capture_destroy(cb);

    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    mp_rig_destroy(&r);
}

/* ---- Test 5: Ineligibility, Unaligned DB VA, and GFX11 Invariant Validator Rejection ----------------------------- */

static void test_hazard_and_validator_rejection(void)
{
    mp_rig r;
    mp_rig_init(&r);
    mp_configure_g1_g2();

    /* (a) Unaligned D32F depth VA (256B aligned, not 64 KiB aligned) rejected fail-closed. */
    mp_g2_opts g2_unalign;
    mp_g2_opts_defaults(&g2_unalign);
    g2_unalign.use_depth = 2; /* MP_G2_D32F_UNALIGN */
    nvmtl_g2_runtime_capture *g2_bad_db = mp_make_g2_pass(&g2_unalign);
    nvmtl_g1_runtime_capture *g1 = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A,
                                                   MP_G2_RT0_VA, MP_G2_RT0_VA_A, 0ull, 1);
    nvmtl_mp_cb_capture *cb = nvmtl_mp_cb_capture_create();
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, g2_bad_db, 1) == 0 &&
          nvmtl_mp_cb_capture_add_g1_pass(cb, g1, 1) == 0, "add unaligned DB G2 + G1");
    CHECK(nvmtl_mp_encode_and_submit(cb, &r.io, &r.res) == -1, "unaligned DB VA fails closed");
    CHECK(r.m.submit_calls == 0 && (r.res.fallback_mask & NVMTL_MP_FB_PASS_INELIGIBLE) != 0ull,
          "unaligned DB VA => PASS_INELIGIBLE, 0 submissions");
    nvmtl_mp_cb_capture_destroy(cb);

    /* (b) Unsupported G1 color format (RGBA16Float) fails closed. */
    nvmtl_g1_runtime_capture *g1_bad_fmt = nvmtl_g1_runtime_capture_create();
    nvmtl_g1_runtime_capture_set_pass_info(g1_bad_fmt, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    nvmtl_g1_color_attachment_desc ca;
    memset(&ca, 0, sizeof ca);
    ca.surface = mp_make_g1_surf(9u, 64u, 64u, NVMTL_G1_FMT_RGBA16_FLOAT, MP_G1_RT_VA, MP_G1_RT_VA_A);
    ca.load_action = NVMTL_G1_LOAD_DONT_CARE;
    ca.store_action = NVMTL_G1_STORE_STORE;
    nvmtl_g1_runtime_capture_set_color0(g1_bad_fmt, &ca);
    nvmtl_g1_pipeline_desc p;
    memset(&p, 0, sizeof p);
    p.archetype = NVMTL_G1_SHADER_SOLID_FILL;
    p.wave_size = 32u;
    p.blend = NVMTL_G1_BLEND_OPAQUE;
    p.color_write_mask = 0xFu;
    nvmtl_g1_runtime_capture_set_pipeline(g1_bad_fmt, &p, "air:vs", "air:ps-solid");
    nvmtl_g1_viewport vp = { 0, 0, 64.0f, 64.0f, 0.0f, 1.0f };
    nvmtl_g1_runtime_capture_set_viewport(g1_bad_fmt, &vp);
    nvmtl_g1_runtime_capture_set_vertex_buffer(g1_bad_fmt, 0u, MP_G1_VS_UBO_VA, MP_G1_VS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_set_fragment_buffer(g1_bad_fmt, 0u, MP_G1_PS_UBO_VA, MP_G1_PS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_record_draw(g1_bad_fmt, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 6u, 1u, 0, 0, 0, 0);
    nvmtl_g1_runtime_capture_end(g1_bad_fmt);
    cb = nvmtl_mp_cb_capture_create();
    CHECK(nvmtl_mp_cb_capture_add_g1_pass(cb, g1_bad_fmt, 1) == 0, "add unsupported-format G1 pass");
    CHECK(nvmtl_mp_encode_and_submit(cb, &r.io, &r.res) == -1, "unsupported G1 format fails closed");
    CHECK(r.m.submit_calls == 0 && (r.res.fallback_mask & NVMTL_MP_FB_PASS_INELIGIBLE) != 0ull,
          "unsupported G1 format => PASS_INELIGIBLE, 0 submits");
    nvmtl_mp_cb_capture_destroy(cb);

    /* (c) Misaligned fence VA rejected before any encoding/submission. */
    mp_g2_opts g2_ok_o;
    mp_g2_opts_defaults(&g2_ok_o);
    nvmtl_g2_runtime_capture *g2 = mp_make_g2_pass(&g2_ok_o);
    nvmtl_g1_runtime_capture *g1_ok = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A,
                                                      MP_G2_RT0_VA, MP_G2_RT0_VA_A, 0ull, 1);
    cb = nvmtl_mp_cb_capture_create();
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, g2, 1) == 0 &&
          nvmtl_mp_cb_capture_add_g1_pass(cb, g1_ok, 1) == 0, "add valid G2->G1 for fence align check");
    r.io.fence_va = MP_FENCE_VA + 4ull; /* not 8B aligned */
    CHECK(nvmtl_mp_encode_and_submit(cb, &r.io, &r.res) == -1, "misaligned fence VA rejected");
    CHECK(r.m.submit_calls == 0, "misaligned fence VA => 0 submissions");
    r.io.fence_va = MP_FENCE_VA;
    r.io.fence_seq = 0xABCDEF0123456789ull;

    /* Emit a known-good 2-pass IB with fence for tampering tests. */
    const int rc = nvmtl_mp_encode_and_submit(cb, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "baseline multipass encode failed: %s\n", nvmtl_mp_last_error());
    CHECK(rc == 0 && r.m.last_ib != NULL, "baseline 2-pass+fence IB emitted");

    const size_t ndw = (size_t)r.m.last_ib_dwords;
    uint32_t *tamper = (uint32_t *)malloc(ndw * sizeof(uint32_t));
    CHECK(tamper != NULL, "tamper buffer allocated");
    nvmtl_mp_ib_validate_info vi;

    /* (c1) Unmodified copy validates cleanly. */
    memcpy(tamper, r.m.last_ib, ndw * sizeof(uint32_t));
    CHECK(nvmtl_mp_validate_ib(tamper, ndw, 1u, 1, &vi) == 0, "unmodified copy validates");

    /* (c2) Tamper: zero out a PWS RELEASE_MEM w2 (combined PWS + data/fence) -> must reject. */
    memcpy(tamper, r.m.last_ib, ndw * sizeof(uint32_t));
    for (size_t i = 0u; i + 7u < ndw; i++) {
        const uint32_t op = (tamper[i] >> 8) & 0xFFu;
        if (op == NVMTL_GFX11_PKT3_RELEASE_MEM &&
            (tamper[i + 1u] & NVMTL_GFX11_S_491_PWS_ENABLE(1u)) != 0u) {
            tamper[i + 2u] = 1u; /* non-zero w2 on PWS release */
            break;
        }
    }
    CHECK(nvmtl_mp_validate_ib(tamper, ndw, 1u, 1, &vi) == -1 &&
          vi.error_reason != NULL, "tampered combined PWS+data RELEASE_MEM rejected");

    /* (c3) Tamper: strip GCR_INV bits from inter-pass ACQUIRE_MEM -> must reject missing barrier. */
    memcpy(tamper, r.m.last_ib, ndw * sizeof(uint32_t));
    for (size_t i = 0u; i + 7u < ndw; i++) {
        const uint32_t op = (tamper[i] >> 8) & 0xFFu;
        if (op == NVMTL_GFX11_PKT3_ACQUIRE_MEM &&
            (tamper[i + 1u] & NVMTL_GFX11_S_581B_PWS_ENA2(1u)) != 0u &&
            (tamper[i + 6u] & NVMTL_GFX11_S_586B_PWS_ENA(1u)) != 0u &&
            (tamper[i + 7u] & NVMTL_MP_INTERPASS_GCR_INV_MASK) == NVMTL_MP_INTERPASS_GCR_INV_MASK) {
            tamper[i + 7u] = 0u;
            break;
        }
    }
    CHECK(nvmtl_mp_validate_ib(tamper, ndw, 1u, 1, &vi) == -1,
          "stripped inter-pass TCP/GL1/GL2 invalidation rejected");

    /* (c4) Tamper: SPI_BARYC_CNTL outside the GFX11 1x whitelist {0x00000000, 0x00020000} -> rejected.
     * Mutate the LAST PS pipeline write (Wave 18B also emits 0x00020000 in the G2/G0 preamble, so the
     * pre-draw pipeline write must be targeted). Wave 18C: 0x00000000 (CENTER) is now valid, so the
     * tamper uses 0x00010000 (CENTROID). */
    memcpy(tamper, r.m.last_ib, ndw * sizeof(uint32_t));
    size_t baryc_tamper_pos = (size_t)-1;
    for (size_t i = 0u; i + 2u < ndw; i++) {
        const uint32_t op = (tamper[i] >> 8) & 0xFFu;
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) {
            const uint32_t base = NVMTL_GFX11_CONTEXT_REG_BASE + ((tamper[i + 1u] & 0xFFFFu) << 2);
            const uint32_t nv = ((tamper[i] >> 16) & 0x3FFFu);
            for (uint32_t k = 0u; k < nv && i + 2u + k < ndw; k++) {
                if (base + k * 4u == NVMTL_R_0286E0_SPI_BARYC_CNTL &&
                    tamper[i + 2u + k] == NVMTL_G1_SPI_BARYC_CNTL_SAMPLE_LOC)
                    baryc_tamper_pos = i + 2u + k;
            }
        }
    }
    CHECK(baryc_tamper_pos != (size_t)-1, "found PS SPI_BARYC_CNTL write for tamper");
    if (baryc_tamper_pos != (size_t)-1) tamper[baryc_tamper_pos] = 0x00010000u;
    CHECK(nvmtl_mp_validate_ib(tamper, ndw, 1u, 1, &vi) == -1 &&
          vi.error_reason != NULL && strstr(vi.error_reason, "SPI_BARYC_CNTL") != NULL,
          "tampered SPI_BARYC_CNTL rejected");

    /* (c5) Tamper: SPI_PS_INPUT_ENA = 0 -> rejected. */
    memcpy(tamper, r.m.last_ib, ndw * sizeof(uint32_t));
    for (size_t i = 0u; i + 2u < ndw; i++) {
        const uint32_t op = (tamper[i] >> 8) & 0xFFu;
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) {
            const uint32_t base = NVMTL_GFX11_CONTEXT_REG_BASE + ((tamper[i + 1u] & 0xFFFFu) << 2);
            const uint32_t nv = ((tamper[i] >> 16) & 0x3FFFu);
            for (uint32_t k = 0u; k <= nv && i + 2u + k < ndw; k++) {
                if (base + k * 4u == NVMTL_R_0286CC_SPI_PS_INPUT_ENA) {
                    tamper[i + 2u + k] = 0u;
                    goto done_ena;
                }
            }
        }
    }
done_ena:
    CHECK(nvmtl_mp_validate_ib(tamper, ndw, 1u, 1, &vi) == -1,
          "tampered SPI_PS_INPUT_ENA rejected");

    /* (c6) Tamper: DB_Z_INFO active with SW_MODE=0 (linear) -> rejected. */
    memcpy(tamper, r.m.last_ib, ndw * sizeof(uint32_t));
    for (size_t i = 0u; i + 2u < ndw; i++) {
        const uint32_t op = (tamper[i] >> 8) & 0xFFu;
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) {
            const uint32_t base = NVMTL_GFX11_CONTEXT_REG_BASE + ((tamper[i + 1u] & 0xFFFFu) << 2);
            const uint32_t nv = ((tamper[i] >> 16) & 0x3FFFu);
            for (uint32_t k = 0u; k <= nv && i + 2u + k < ndw; k++) {
                if (base + k * 4u == NVMTL_R_028040_DB_Z_INFO && (tamper[i + 2u + k] & 0x3u) != 0u) {
                    tamper[i + 2u + k] &= ~NVMTL_G2_S_028040_SW_MODE(0x1Fu); /* linear SW_MODE=0 */
                    goto done_sw;
                }
            }
        }
    }
done_sw:
    CHECK(nvmtl_mp_validate_ib(tamper, ndw, 1u, 1, &vi) == -1 &&
          vi.error_reason != NULL && strstr(vi.error_reason, "DB_Z_INFO") != NULL,
          "tampered DB_Z_INFO SW_MODE=0 rejected");

    /* (c7) Tamper: DB_Z_WRITE_BASE not 64 KiB aligned (low 8 bits != 0) -> rejected. */
    memcpy(tamper, r.m.last_ib, ndw * sizeof(uint32_t));
    for (size_t i = 0u; i + 2u < ndw; i++) {
        const uint32_t op = (tamper[i] >> 8) & 0xFFu;
        if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) {
            const uint32_t base = NVMTL_GFX11_CONTEXT_REG_BASE + ((tamper[i + 1u] & 0xFFFFu) << 2);
            const uint32_t nv = ((tamper[i] >> 16) & 0x3FFFu);
            for (uint32_t k = 0u; k <= nv && i + 2u + k < ndw; k++) {
                if (base + k * 4u == NVMTL_G2_R_028050_DB_Z_WRITE_BASE && tamper[i + 2u + k] != 0u) {
                    tamper[i + 2u + k] |= 0x1u; /* unaligned VA>>8 (low byte != 0) */
                    goto done_dbalign;
                }
            }
        }
    }
done_dbalign:
    CHECK(nvmtl_mp_validate_ib(tamper, ndw, 1u, 1, &vi) == -1 &&
          vi.error_reason != NULL && strstr(vi.error_reason, "64 KiB") != NULL,
          "tampered unaligned DB_Z_WRITE_BASE rejected");

    /* (c8) Tamper: inject legacy VS register 0xB120 -> rejected. */
    memcpy(tamper, r.m.last_ib, ndw * sizeof(uint32_t));
    for (size_t i = 0u; i + 2u < ndw; i++) {
        const uint32_t op = (tamper[i] >> 8) & 0xFFu;
        if (op == NVMTL_GFX11_PKT3_SET_SH_REG) {
            tamper[i + 1u] = NVMTL_GFX11_SH_IDX(NVMTL_R_00B120_SPI_SHADER_PGM_LO_VS_FORBIDDEN);
            tamper[i + 2u] = 0x00010001u;
            break;
        }
    }
    CHECK(nvmtl_mp_validate_ib(tamper, ndw, 1u, 1, &vi) == -1 &&
          vi.error_reason != NULL && strstr(vi.error_reason, "0xB120") != NULL,
          "injected legacy VS 0xB120 register rejected");

    /* (c9) Tamper: inject compute opcode PKT3_DISPATCH_DIRECT (0x15) -> rejected. */
    memcpy(tamper, r.m.last_ib, ndw * sizeof(uint32_t));
    tamper[0] = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_DISPATCH_DIRECT, 1u);
    tamper[1] = 0u;
    CHECK(nvmtl_mp_validate_ib(tamper, ndw, 1u, 1, &vi) == -1,
          "injected compute opcode rejected");

    /* (c10) Tamper: corrupt final EOP fence packet to PWS_ENABLE=1 -> rejected via split check. */
    memcpy(tamper, r.m.last_ib, ndw * sizeof(uint32_t));
    {
        /* Final non-NOP packet starts at ndw - 10 (8 dwords + 2 tail NOPs). */
        const size_t fpos = ndw - 10u;
        tamper[fpos + 1u] |= NVMTL_GFX11_S_491_PWS_ENABLE(1u);
    }
    CHECK(nvmtl_mp_validate_ib(tamper, ndw, 1u, 1, &vi) == -1,
          "tampered EOP fence with PWS_ENABLE=1 rejected");

    /* (c11) expect_fence mismatch rejected. */
    memcpy(tamper, r.m.last_ib, ndw * sizeof(uint32_t));
    CHECK(nvmtl_mp_validate_ib(tamper, ndw, 1u, 0, &vi) == -1,
          "expect_fence=0 rejected when IB contains separate 64-bit EOP fence");

    /* (c12) Direct API rollback checks: barrier overflow & misaligned fence. */
    {
        uint32_t small[8];
        nvmtl_gfx11_ib ib;
        nvmtl_gfx11_ib_init(&ib, small, 8u);
        nvmtl_mp_transition_desc tr;
        memset(&tr, 0, sizeof tr);
        tr.from_pass_index = 0u;
        tr.to_pass_index = 1u;
        tr.from_kind = NVMTL_MP_PASS_G2;
        tr.to_kind = NVMTL_MP_PASS_G1;
        tr.flush_cb = 1;
        tr.flush_db = 1;
        tr.inv_tcp_gl1_gl2 = 1;
        tr.cold_state_reset = 1;
        tr.rt_width_next = 64u;
        tr.rt_height_next = 64u;
        const int rrc = nvmtl_mp_emit_interpass_barrier(&ib, &tr);
        CHECK(rrc == -1 && ib.ndw == 0u, "barrier emitter rolls back atomically on IB overflow");
        CHECK(nvmtl_mp_emit_interpass_barrier(NULL, &tr) == -1 &&
              nvmtl_mp_emit_interpass_barrier(&ib, NULL) == -1, "barrier emitter null args rejected");
        CHECK(nvmtl_mp_emit_final_flush_and_fence(&ib, 0, MP_FENCE_VA + 4ull, 1ull) == -1 && ib.ndw == 0u,
              "final flush emitter rejects misaligned fence_va atomically");
    }

    free(tamper);
    nvmtl_mp_cb_capture_destroy(cb);
    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    mp_rig_destroy(&r);
}

/* ---- Test 6: Mixed Supported/Unsupported Pass Clean Fallback Without State Leakage ------------------------------- */

static void test_mixed_supported_unsupported_fallback(void)
{
    mp_rig r;
    mp_rig_init(&r);
    mp_configure_g1_g2();

    /* Record baseline G1/G2 single-pass telemetry to ensure multipass rejections stay isolated. */
    nvmtl_g1_runtime_stats_reset();
    nvmtl_g2_runtime_stats_reset();

    mp_g2_opts g2o;
    mp_g2_opts_defaults(&g2o);
    nvmtl_g2_runtime_capture *g2 = mp_make_g2_pass(&g2o);
    nvmtl_g1_runtime_capture *g1 = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A,
                                                   MP_G2_RT0_VA, MP_G2_RT0_VA_A, 0ull, 1);

    /* Mixed CB: valid G2 pass + valid G1 pass, plus latched note_ineligible from an interleaved
     * unsupported/non-native encoder (e.g. blit/compute). */
    nvmtl_mp_cb_capture *cb = nvmtl_mp_cb_capture_create();
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, g2, 0) == 0, "mixed: add valid G2 pass");
    CHECK(nvmtl_mp_cb_capture_add_g1_pass(cb, g1, 0) == 0, "mixed: add valid G1 pass");
    nvmtl_mp_cb_capture_note_ineligible(cb, NVMTL_MP_FB_MIXED_UNSUPPORTED);
    CHECK(nvmtl_mp_cb_capture_ineligible_mask(cb) == NVMTL_MP_FB_MIXED_UNSUPPORTED,
          "ineligible mask latched");

    CHECK(nvmtl_mp_encode_and_submit(cb, &r.io, &r.res) == -1,
          "mixed CB fails closed without partial submission");
    CHECK(r.m.submit_calls == 0, "mixed CB performs 0 GPU submissions");
    CHECK((r.res.fallback_mask & NVMTL_MP_FB_MIXED_UNSUPPORTED) != 0ull,
          "mixed CB fallback mask has MIXED_UNSUPPORTED");
    nvmtl_mp_cb_capture_destroy(cb);

    /* G1/G2 single-pass telemetry must remain completely untouched by multipass refusals. */
    {
        nvmtl_g1_runtime_stats g1st;
        nvmtl_g2_runtime_stats g2st;
        nvmtl_g1_runtime_stats_get(&g1st);
        nvmtl_g2_runtime_stats_get(&g2st);
        CHECK(g1st.native_render_attempts == 0ull && g1st.native_render_fallbacks == 0ull,
              "G1 runtime telemetry untouched by multipass mixed fallback");
        CHECK(g2st.g2_attempts == 0ull && g2st.g2_fallbacks == 0ull,
              "G2 runtime telemetry untouched by multipass mixed fallback");
    }

    /* Subsequent clean CB with fresh captures succeeds with zero leaked stale state. */
    nvmtl_g2_runtime_capture *g2_fresh = mp_make_g2_pass(&g2o);
    nvmtl_g1_runtime_capture *g1_fresh = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A,
                                                         MP_G2_RT0_VA, MP_G2_RT0_VA_A, 0ull, 1);
    nvmtl_mp_cb_capture *cb2 = nvmtl_mp_cb_capture_create();
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb2, g2_fresh, 1) == 0 &&
          nvmtl_mp_cb_capture_add_g1_pass(cb2, g1_fresh, 1) == 0, "add fresh clean CB");
    const int rc = nvmtl_mp_encode_and_submit(cb2, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "post-fallback clean CB failed: %s\n", nvmtl_mp_last_error());
    CHECK(rc == 0 && r.m.submit_calls == 1 && r.res.fallback_mask == NVMTL_MP_FB_NONE &&
          r.res.pass_count == 2u && r.res.transitions_emitted == 1u,
          "subsequent clean CB succeeds cleanly with zero state leakage");
    nvmtl_mp_cb_capture_destroy(cb2);

    /* Overflow of passes (> NVMTL_MP_MAX_PASSES) rejected cleanly. */
    nvmtl_mp_cb_capture *cb_over = nvmtl_mp_cb_capture_create();
    for (uint32_t i = 0u; i < NVMTL_MP_MAX_PASSES; i++) {
        CHECK(nvmtl_mp_cb_capture_add_g1_pass(cb_over, g1, 0) == 0, "fill up to max passes");
    }
    CHECK(nvmtl_mp_cb_capture_add_g1_pass(cb_over, g1, 0) == -1, "17th pass rejected on overflow");
    CHECK((nvmtl_mp_cb_capture_ineligible_mask(cb_over) & NVMTL_MP_FB_EMPTY_OR_OVERFLOW) != 0ull,
          "overflow latched EMPTY_OR_OVERFLOW");
    CHECK(nvmtl_mp_encode_and_submit(cb_over, &r.io, &r.res) == -1, "overflowed CB fails closed");
    nvmtl_mp_cb_capture_destroy(cb_over);

    nvmtl_g1_runtime_capture_destroy(g1);
    nvmtl_g2_runtime_capture_destroy(g2);
    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    mp_rig_destroy(&r);
}

/* ---- Test 7: Shadow Pixel Diff Multi-Pass Report (Default OFF, Exact, tol=1, Padded Pitch, bbox, JSON/Text) ----- */

static void test_shadow_diff_multipass_report(void)
{
    /* (a) Default OFF: zero-op comparison, report unchanged. */
    nvmtl_g1_shadow_diff_configure(NULL, NULL, 1);
    nvmtl_g1_shadow_diff_stats_reset();

    const uint32_t W = 64u, H = 64u;
    uint8_t *native_buf = (uint8_t *)malloc((size_t)W * H * 4u);
    uint8_t *ref_buf = (uint8_t *)malloc((size_t)W * H * 4u);
    CHECK(native_buf && ref_buf, "shadow diff pixel buffers allocated");
    for (size_t i = 0u; i < (size_t)W * H * 4u; i++) {
        native_buf[i] = (uint8_t)((i * 37u + 13u) & 0xFFu);
        ref_buf[i] = native_buf[i];
    }

    nvmtl_g1_shadow_diff_image nimg = { native_buf, W, H, W * 4u, (size_t)W * H * 4u, NVMTL_G1_DIFF_FMT_RGBA8 };
    nvmtl_g1_shadow_diff_image rimg = { ref_buf, W, H, W * 4u, (size_t)W * H * 4u, NVMTL_G1_DIFF_FMT_RGBA8 };

    nvmtl_mp_shadow_diff_report rep;
    nvmtl_mp_shadow_diff_report_init(&rep);
    CHECK(rep.pass_count == 0u && rep.compared_count == 0u && rep.tolerance == NVMTL_G1_SHADOW_DIFF_DEFAULT_TOL,
          "report init zeroed with default tol=1");

    CHECK(nvmtl_mp_shadow_diff_record_pass(&rep, 0u, NVMTL_MP_PASS_G2, &nimg, &rimg, NULL) == 0,
          "shadow diff default OFF returns 0 (skipped)");
    CHECK(rep.pass_count == 0u && rep.compared_count == 0u, "default OFF leaves report untouched");
    {
        nvmtl_g1_shadow_diff_stats s;
        nvmtl_g1_shadow_diff_stats_get(&s);
        CHECK(s.passes_compared == 0ull && s.passes_exact == 0ull,
              "default OFF performs zero shadow diff comparisons");
    }

    /* (b) Opt-in NVMTL_RENDER_SHADOW_DIFF=1, default tol=1. */
    nvmtl_g1_shadow_diff_configure("1", NULL, 1);

    /* Pass 0 (G2): exact match RGBA8 64x64. */
    CHECK(nvmtl_mp_shadow_diff_record_pass(&rep, 0u, NVMTL_MP_PASS_G2, &nimg, &rimg, NULL) == 1,
          "pass 0 exact comparison recorded");
    CHECK(rep.pass_count == 1u && rep.compared_count == 1u && rep.exact_passes == 1u &&
          rep.within_tol_passes == 1u && rep.mismatched_passes == 0u && rep.worst_max_delta == 0u,
          "pass 0 exact match aggregates");

    /* Pass 1 (G1): padded row pitch 44800B (e.g. 4-row slice), single pixel delta=1 => within tol=1. */
    const uint32_t PW = 64u, PH = 4u, PITCH = 44800u;
    const size_t pbytes = (size_t)(PH - 1u) * PITCH + (size_t)PW * 4u;
    uint8_t *pad_n = (uint8_t *)calloc(1u, pbytes);
    uint8_t *pad_r = (uint8_t *)calloc(1u, pbytes);
    CHECK(pad_n && pad_r, "padded pitch buffers allocated");
    for (uint32_t y = 0u; y < PH; y++) {
        uint8_t *nr = pad_n + (size_t)y * PITCH;
        uint8_t *rr = pad_r + (size_t)y * PITCH;
        for (uint32_t x = 0u; x < PW; x++) {
            nr[x * 4u + 0u] = (uint8_t)(x + y);
            nr[x * 4u + 1u] = (uint8_t)(200u - x);
            nr[x * 4u + 2u] = (uint8_t)(y * 20u);
            nr[x * 4u + 3u] = 255u;
            memcpy(rr + x * 4u, nr + x * 4u, 4u);
        }
    }
    /* Perturb one channel by +1 at pixel (x=17, y=2): max_delta=1, within tol=1 (not exact). */
    pad_r[(size_t)2u * PITCH + 17u * 4u + 1u] += 1u;

    nvmtl_g1_shadow_diff_image pnimg = { pad_n, PW, PH, PITCH, pbytes, NVMTL_G1_DIFF_FMT_RGBA8 };
    nvmtl_g1_shadow_diff_image priming = { pad_r, PW, PH, PITCH, pbytes, NVMTL_G1_DIFF_FMT_RGBA8 };
    CHECK(nvmtl_mp_shadow_diff_record_pass(&rep, 1u, NVMTL_MP_PASS_G1, &pnimg, &priming, NULL) == 1,
          "pass 1 padded-pitch tol=1 comparison recorded");
    CHECK(rep.pass_count == 2u && rep.exact_passes == 1u && rep.within_tol_passes == 2u &&
          rep.worst_max_delta == 1u && rep.entries[1].diff.has_mismatch_bbox == 0 &&
          rep.entries[1].diff.exact_pixels == (uint64_t)PW * PH - 1ull &&
          rep.entries[1].diff.within_tol_pixels == (uint64_t)PW * PH,
          "padded pitch (44800B) tol=1 classified within_tolerance, max_delta=1, no bbox");

    /* Pass 2 (G2): mismatch region x in [3..5], y in [2..4] with delta=7 => exceeds default tol=1, bbox exact. */
    uint8_t *mis_n = (uint8_t *)calloc(1u, (size_t)W * H * 4u);
    uint8_t *mis_r = (uint8_t *)calloc(1u, (size_t)W * H * 4u);
    CHECK(mis_n && mis_r, "mismatch buffers allocated");
    for (size_t i = 0u; i < (size_t)W * H * 4u; i++) {
        mis_n[i] = 40u;
        mis_r[i] = 40u;
    }
    for (uint32_t y = 2u; y <= 4u; y++) {
        for (uint32_t x = 3u; x <= 5u; x++) {
            mis_r[(y * W + x) * 4u + 2u] = 47u; /* delta 7 on blue channel */
        }
    }
    nvmtl_g1_shadow_diff_image mnimg = { mis_n, W, H, W * 4u, (size_t)W * H * 4u, NVMTL_G1_DIFF_FMT_RGBA8 };
    nvmtl_g1_shadow_diff_image mrimg = { mis_r, W, H, W * 4u, (size_t)W * H * 4u, NVMTL_G1_DIFF_FMT_RGBA8 };
    CHECK(nvmtl_mp_shadow_diff_record_pass(&rep, 2u, NVMTL_MP_PASS_G2, &mnimg, &mrimg, NULL) == 1,
          "pass 2 mismatch comparison recorded");
    CHECK(rep.pass_count == 3u && rep.compared_count == 3u && rep.exact_passes == 1u &&
          rep.within_tol_passes == 2u && rep.mismatched_passes == 1u && rep.worst_max_delta == 7u,
          "3-pass aggregate counters exact");
    const nvmtl_g1_shadow_diff_result *d2 = &rep.entries[2].diff;
    CHECK(d2->valid == 1 && d2->exact_match == 0 && d2->within_tolerance == 0 && d2->max_delta == 7u &&
          d2->has_mismatch_bbox == 1 &&
          d2->bbox_min_x == 3u && d2->bbox_min_y == 2u &&
          d2->bbox_max_x == 5u && d2->bbox_max_y == 4u &&
          d2->exact_pixels == (uint64_t)W * H - 9ull &&
          d2->within_tol_pixels == (uint64_t)W * H - 9ull,
          "pass 2 mismatch bbox [3,2..5,4] and pixel counts exact");
    CHECK(rep.entries[0].mode == NVMTL_MP_PASS_G2 && rep.entries[0].pass_index == 0u &&
          rep.entries[1].mode == NVMTL_MP_PASS_G1 && rep.entries[1].pass_index == 1u &&
          rep.entries[2].mode == NVMTL_MP_PASS_G2 && rep.entries[2].pass_index == 2u,
          "per-pass mode and pass_index recorded");

    /* (c) Sanitized JSON export. */
    char jbuf[4096];
    const size_t jn = nvmtl_mp_shadow_diff_format_json(&rep, jbuf, sizeof jbuf);
    CHECK(jn > 0u && jn < sizeof jbuf && jbuf[jn] == '\0', "JSON export NUL-terminated");
    CHECK(strstr(jbuf, "\"pass_count\":3") != NULL &&
          strstr(jbuf, "\"compared_count\":3") != NULL &&
          strstr(jbuf, "\"exact_passes\":1") != NULL &&
          strstr(jbuf, "\"within_tol_passes\":2") != NULL &&
          strstr(jbuf, "\"mismatched_passes\":1") != NULL &&
          strstr(jbuf, "\"worst_max_delta\":7") != NULL,
          "JSON top-level counters present");
    CHECK(strstr(jbuf, "\"pass_index\":0,\"mode\":\"G2\"") != NULL &&
          strstr(jbuf, "\"pass_index\":1,\"mode\":\"G1\"") != NULL &&
          strstr(jbuf, "\"pass_index\":2,\"mode\":\"G2\"") != NULL,
          "JSON per-pass index & mode present");
    CHECK(strstr(jbuf, "\"exact_pixels\":4096") != NULL &&
          strstr(jbuf, "\"within_tol\":true") != NULL &&
          strstr(jbuf, "\"within_tol\":false") != NULL &&
          strstr(jbuf, "\"max_delta\":7") != NULL,
          "JSON pixel stats & within_tol flags present");
    CHECK(strstr(jbuf, "\"mismatch_bbox\":null") != NULL &&
          strstr(jbuf, "\"mismatch_bbox\":{\"min_x\":3,\"min_y\":2,\"max_x\":5,\"max_y\":4}") != NULL,
          "JSON mismatch_bbox exact for null and present cases");
    CHECK(strstr(jbuf, "nvmtl_mp_test") == NULL && strstr(jbuf, "0x") == NULL,
          "JSON export contains no PII/paths/pointers");

    /* (d) Sanitized plain-text summary export. */
    char tbuf[4096];
    const size_t tn = nvmtl_mp_shadow_diff_format_text(&rep, tbuf, sizeof tbuf);
    CHECK(tn > 0u && tn < sizeof tbuf && tbuf[tn] == '\0', "text export NUL-terminated");
    CHECK(strstr(tbuf, "multipass_shadow_diff passes=3 compared=3 exact=1 within_tol=2 mismatched=1 worst_max_delta=7") != NULL,
          "text summary header exact");
    CHECK(strstr(tbuf, "pass_index=0 mode=G2 exact_pixels=4096/4096 within_tol=1 max_delta=0 mismatch_bbox=none") != NULL,
          "text pass 0 exact badge");
    CHECK(strstr(tbuf, "pass_index=1 mode=G1 exact_pixels=255/256 within_tol=1 max_delta=1 mismatch_bbox=none") != NULL,
          "text pass 1 padded tol=1 badge");
    CHECK(strstr(tbuf, "pass_index=2 mode=G2 exact_pixels=4087/4096 within_tol=0 max_delta=7 mismatch_bbox=[3,2..5,4]") != NULL,
          "text pass 2 mismatch bbox badge");
    CHECK(strstr(tbuf, "0x") == NULL, "text export contains no pointers");

    /* (e) Truncation / tiny buffer safety & NULL checks. */
    char tiny[10];
    const size_t nt = nvmtl_mp_shadow_diff_format_json(&rep, tiny, sizeof tiny);
    CHECK(nt == sizeof tiny - 1u && tiny[nt] == '\0', "tiny JSON buffer truncates cleanly & NUL-terminates");
    const size_t ntt = nvmtl_mp_shadow_diff_format_text(&rep, tiny, sizeof tiny);
    CHECK(ntt == sizeof tiny - 1u && tiny[ntt] == '\0', "tiny text buffer truncates cleanly & NUL-terminates");
    CHECK(nvmtl_mp_shadow_diff_format_json(&rep, NULL, 64u) == 0u &&
          nvmtl_mp_shadow_diff_format_json(NULL, jbuf, sizeof jbuf) == 0u &&
          nvmtl_mp_shadow_diff_format_text(NULL, tbuf, sizeof tbuf) == 0u,
          "formatter null arguments handled safely");
    CHECK(nvmtl_mp_shadow_diff_record_pass(NULL, 0u, NVMTL_MP_PASS_G2, &nimg, &rimg, NULL) == -1 &&
          nvmtl_mp_shadow_diff_record_pass(&rep, 3u, NVMTL_MP_PASS_G2, NULL, &rimg, NULL) == -1 &&
          nvmtl_mp_shadow_diff_record_pass(&rep, 3u, NVMTL_MP_PASS_NONE, &nimg, &rimg, NULL) == -1,
          "record_pass invalid args rejected when enabled");

    /* (f) Global shadow diff telemetry reflects 3 passes compared. */
    {
        nvmtl_g1_shadow_diff_stats s;
        nvmtl_g1_shadow_diff_stats_get(&s);
        CHECK(s.passes_compared == 3ull && s.passes_exact == 1ull &&
              s.passes_within_tol == 2ull && s.passes_mismatched == 1ull &&
              s.worst_max_delta == 7u,
              "global shadow diff telemetry matches multi-pass report");
    }

    /* Restore default-OFF config. */
    nvmtl_g1_shadow_diff_configure(NULL, NULL, 1);
    free(pad_n);
    free(pad_r);
    free(mis_n);
    free(mis_r);
    free(native_buf);
    free(ref_buf);
}

/* ---- Test 8: Multipass Telemetry & Sanitized Stats Formatter ----------------------------------------------------- */

static void test_multipass_telemetry(void)
{
    mp_rig r;
    mp_rig_init(&r);
    mp_configure_g1_g2();

    mp_g2_opts g2o;
    mp_g2_opts_defaults(&g2o);
    nvmtl_g2_runtime_capture *g2 = mp_make_g2_pass(&g2o);
    nvmtl_g1_runtime_capture *g1 = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A,
                                                   MP_G2_RT0_VA, MP_G2_RT0_VA_A, 0ull, 1);
    nvmtl_mp_cb_capture *cb = nvmtl_mp_cb_capture_create();
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, g2, 0) == 0 &&
          nvmtl_mp_cb_capture_add_g1_pass(cb, g1, 0) == 0, "telemetry rig passes added");

    /* 1 successful submit + 1 feedback-loop refusal. */
    CHECK(nvmtl_mp_encode_and_submit(cb, &r.io, &r.res) == 0, "telemetry successful multi-pass submit");

    nvmtl_g1_runtime_capture *fb = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A,
                                                    MP_G1_RT_VA, MP_G1_RT_VA_A, 0ull, 0);
    nvmtl_mp_cb_capture *cb_fb = nvmtl_mp_cb_capture_create();
    CHECK(nvmtl_mp_cb_capture_add_g1_pass(cb_fb, fb, 1) == 0, "telemetry fb pass added");
    CHECK(nvmtl_mp_encode_and_submit(cb_fb, &r.io, &r.res) == -1, "telemetry feedback refusal");
    nvmtl_mp_cb_capture_destroy(cb_fb);

    nvmtl_mp_stats st;
    nvmtl_mp_stats_get(&st);
    CHECK(st.multipass_attempts == 2ull && st.multipass_submits == 1ull &&
          st.multipass_fallbacks == 1ull, "multipass attempt/submit/fallback counters");
    CHECK(st.multipass_passes_emitted == 2ull && st.multipass_transitions_emitted == 1ull &&
          st.multipass_rt_to_tex_edges == 1ull, "multipass emitted pass/transition/rt2tex counters");
    CHECK(st.fallback_reason_hist[NVMTL_MP_FB_BIT_FEEDBACK_LOOP] == 1ull &&
          st.fallback_reason_hist[NVMTL_MP_FB_BIT_GATE_OFF] == 0ull, "multipass fallback reason hist");

    char buf[1024];
    const size_t n = nvmtl_mp_format_stats(&st, buf, sizeof buf);
    CHECK(n > 0u && n < sizeof buf && buf[n] == '\0', "mp_format_stats NUL-terminated");
    CHECK(strstr(buf, "multipass_attempts=2") != NULL &&
          strstr(buf, "multipass_submits=1") != NULL &&
          strstr(buf, "multipass_fallbacks=1") != NULL &&
          strstr(buf, "multipass_passes_emitted=2") != NULL &&
          strstr(buf, "multipass_transitions_emitted=1") != NULL &&
          strstr(buf, "multipass_rt_to_tex_edges=1") != NULL &&
          strstr(buf, "fb_feedback_loop=1") != NULL,
          "mp_format_stats keys exact");
    CHECK(nvmtl_mp_format_stats(NULL, buf, sizeof buf) == 0u && buf[0] == '\0',
          "mp_format_stats null struct safe");
    CHECK(nvmtl_mp_format_stats(&st, NULL, 64u) == 0u, "mp_format_stats null buf safe");

    nvmtl_mp_cb_capture_destroy(cb);
    nvmtl_g1_runtime_capture_destroy(g1);
    nvmtl_g2_runtime_capture_destroy(g2);
    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    mp_rig_destroy(&r);
}

typedef struct {
    int imports;
    int frees;
    uint32_t next_bo;
} mp_fake_iosurf_ctx;

static int mp_fake_import(void *ctx, uint32_t surface_id, uint64_t size, uint64_t align,
                          uint32_t flags, uint32_t *out_handle, uint64_t *out_va)
{
    (void)surface_id; (void)size; (void)align; (void)flags;
    mp_fake_iosurf_ctx *c = (mp_fake_iosurf_ctx *)ctx;
    if (!c || !out_handle || !out_va) return -1;
    c->imports++;
    c->next_bo++;
    *out_handle = 0x500u + c->next_bo;
    *out_va = 0xFFFF800001000000ull + (uint64_t)c->next_bo * 0x100000ull;
    return 0;
}

static int mp_fake_free(void *ctx, uint32_t handle)
{
    (void)handle;
    mp_fake_iosurf_ctx *c = (mp_fake_iosurf_ctx *)ctx;
    if (c) c->frees++;
    return 0;
}

typedef struct {
    nvmtl_iosurface_vmidb_cache *cache;
    int retain_calls;
    int release_calls;
    int fail_retain;
    uint32_t retained_entry;
    nvmtl_iosurface_vmidb_lease retained_lease;
} mp_bridge_mock;

static int mp_bridge_mock_retain(void *ctx, const nvmtl_mp_cb_capture *cb)
{
    mp_bridge_mock *b = (mp_bridge_mock *)ctx;
    b->retain_calls++;
    if (b->fail_retain) return -1;
    const uint32_t n = nvmtl_mp_cb_capture_iosurface_lease_count(cb);
    for (uint32_t i = 0u; i < n; i++) {
        nvmtl_iosurface_vmidb_cache *ic = NULL;
        nvmtl_iosurface_vmidb_lease il;
        memset(&il, 0, sizeof il);
        if (nvmtl_mp_cb_capture_iosurface_lease_at(cb, i, &ic, &il) == 0 && ic && il.entry_id != 0ull) {
            if (nvmtl_iosurface_vmidb_retain(ic, &il) != NVMTL_IOSURF_VMIDB_OK) return -1;
            b->cache = ic;
            b->retained_entry = (uint32_t)il.entry_id;
            b->retained_lease = il;
        }
    }
    return 0;
}

static void mp_bridge_mock_release(void *ctx, int gpu_ok)
{
    (void)gpu_ok;
    mp_bridge_mock *b = (mp_bridge_mock *)ctx;
    b->release_calls++;
    if (b->cache && b->retained_entry != 0u) {
        nvmtl_iosurface_vmidb_release(b->cache, &b->retained_lease);
        b->retained_entry = 0u;
    }
}

static nvmtl_g1_runtime_capture *mp_make_iosurf_g1_pass(nvmtl_iosurface_vmidb_cache *cache)
{
    nvmtl_g1_runtime_capture *cap = nvmtl_g1_runtime_capture_create();
    if (!cap) return NULL;
    nvmtl_g1_runtime_capture_set_iosurface_vmidb_cache(cap, cache);
    nvmtl_g1_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    nvmtl_g1_color_attachment_desc ca;
    memset(&ca, 0, sizeof ca);
    ca.surface.surface_id = 42u;
    ca.surface.plane = 0u;
    ca.surface.generation = 1u;
    ca.surface.width = 64u;
    ca.surface.height = 64u;
    ca.surface.row_pitch_bytes = 256u;
    ca.surface.alloc_bytes = 16384ull;
    ca.surface.mip_level = 0u;
    ca.surface.slice = 0u;
    ca.surface.mip_count = 1u;
    ca.surface.array_length = 1u;
    ca.surface.sample_count = 1u;
    ca.surface.format = NVMTL_G1_FMT_BGRA8_UNORM;
    ca.surface.tiling = NVMTL_G1_TILING_LINEAR_IOSURFACE;
    ca.surface.tex_type = NVMTL_G1_TEX_2D;
    ca.surface.is_iosurface = 1;
    ca.surface.vmid_a_va = 0x000100600000ull;
    ca.load_action = NVMTL_G1_LOAD_DONT_CARE;
    ca.store_action = NVMTL_G1_STORE_STORE;
    ca.clear_color[3] = 1.0f;
    nvmtl_g1_runtime_capture_set_color0(cap, &ca);
    nvmtl_g1_viewport vp = { 0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f };
    nvmtl_g1_runtime_capture_set_viewport(cap, &vp);
    nvmtl_g1_scissor sc = { 0u, 0u, 64u, 64u };
    nvmtl_g1_runtime_capture_set_scissor(cap, &sc);
    nvmtl_g1_runtime_capture_set_raster_flags(cap, 0, 0);
    const float bc[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    nvmtl_g1_runtime_capture_set_blend_color(cap, bc);
    nvmtl_g1_runtime_capture_set_vertex_buffer(cap, 0u, MP_G1_VS_UBO_VA, MP_G1_VS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_set_fragment_buffer(cap, 0u, MP_G1_PS_UBO_VA, MP_G1_PS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_pipeline_desc p;
    memset(&p, 0, sizeof p);
    p.wave_size = 32u;
    p.color_write_mask = 0xFu;
    p.archetype = NVMTL_G1_SHADER_SOLID_FILL;
    p.blend = NVMTL_G1_BLEND_OPAQUE;
    nvmtl_g1_runtime_capture_set_pipeline(cap, &p, "air:vs", "air:ps-solid");
    nvmtl_g1_runtime_capture_record_draw(cap, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 6u, 1u, 0ull, 0ull, 0ull, 0ull);
    nvmtl_g1_runtime_capture_end(cap);
    return cap;
}

static void test_p10_3b_multipass_bridge(void)
{
    mp_rig r;
    mp_rig_init(&r);
    mp_configure_g1_g2();
    nvmtl_mp_bridge_configure(NULL, 1);

    /* Build a 2-pass G2 -> G1 multi-pass capture. */
    mp_g2_opts g2o;
    mp_g2_opts_defaults(&g2o);
    nvmtl_g2_runtime_capture *g2 = mp_make_g2_pass(&g2o);
    nvmtl_g1_runtime_capture *g1 = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A,
                                                   MP_G2_RT0_VA, MP_G2_RT0_VA_A, 0ull, 1);
    nvmtl_mp_cb_capture *cb = nvmtl_mp_cb_capture_create();
    CHECK(cb && g2 && g1, "bridge test captures allocated");
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, g2, 1) == 0 &&
          nvmtl_mp_cb_capture_add_g1_pass(cb, g1, 1) == 0, "bridge test passes added");

    mp_bridge_mock bm;
    memset(&bm, 0, sizeof bm);
    nvmtl_mp_bridge_io bio;
    memset(&bio, 0, sizeof bio);
    bio.retain_resources = mp_bridge_mock_retain;
    bio.release_resources = mp_bridge_mock_release;
    bio.ctx = &bm;
    bio.io = r.io;

    /* Wave 15 W15-NM1 gate contract: kill switch "0" always disables; unset defaults-ON under G2=1;
     * unset stays default-OFF when the G2 gate is inactive; legacy "1" still enables. */
    CHECK(nvmtl_mp_bridge_parse_env_ex("0", 1) == 0 &&
          nvmtl_mp_bridge_parse_env_ex("0", 0) == 0 &&
          nvmtl_mp_bridge_parse_env_ex(NULL, 1) == 1 &&
          nvmtl_mp_bridge_parse_env_ex(NULL, 0) == 0 &&
          nvmtl_mp_bridge_parse_env_ex("1", 0) == 1 &&
          nvmtl_mp_bridge_parse_env_ex("bogus", 1) == 0,
          "W15 gate parse: default-on under G2=1, kill switch 0, default-off without G2, strict unknown");

    /* 1. Kill switch NVMTL_RENDER_MULTIPASS=0: fails closed with COMMIT_BRIDGE_OFF and zero GPU submissions. */
    nvmtl_mp_stats_reset();
    nvmtl_mp_bridge_configure("0", 1);
    CHECK(nvmtl_mp_bridge_commit(cb, &bio, &r.res) == -1, "bridge kill switch 0 fails closed");
    nvmtl_mp_stats st;
    nvmtl_mp_stats_get(&st);
    CHECK(r.m.submit_calls == 0 && bm.retain_calls == 0 &&
          st.multipass_fallbacks == 1ull &&
          st.fallback_reason_hist[NVMTL_MP_FB_BIT_COMMIT_BRIDGE_OFF] == 1ull,
          "bridge OFF => COMMIT_BRIDGE_OFF telemetry + 0 submissions");

    /* 1b. Default-ON under NVMTL_RENDER_G2=1 (mp_configure_g1_g2 sets G2=1): unset env => bridge armed. */
    nvmtl_mp_bridge_configure(NULL, 1);
    CHECK(nvmtl_mp_bridge_enabled() == 1, "W15 bridge default-ON under NVMTL_RENDER_G2=1");

    /* 2. Default-ON: 2-pass render -> inter-pass barrier -> submit once (no explicit NVMTL_RENDER_MULTIPASS=1). */
    nvmtl_mp_stats_reset();
    const int rc = nvmtl_mp_bridge_commit(cb, &bio, &r.res);
    if (rc != 0) fprintf(stderr, "bridge commit failed: %s\n", nvmtl_mp_last_error());
    CHECK(rc == 0 && r.m.submit_calls == 1 && bm.retain_calls == 1 && bm.release_calls == 0,
          "bridge default-ON submits 2-pass unified IB and retains resources");
    CHECK(r.res.pass_count == 2u && r.res.g2_pass_count == 1u && r.res.g1_pass_count == 1u &&
          r.res.transitions_emitted == 1u && r.res.fallback_mask == NVMTL_MP_FB_NONE,
          "bridge result: 2 passes, 1 inter-pass barrier, zero fallback");
    CHECK(r.m.last_ib && r.m.last_ib_dwords > 100u &&
          r.m.last_tail0 == NVMTL_PM4_VERIFIED_CLEAR_NOP &&
          r.m.last_tail1 == NVMTL_PM4_VERIFIED_CLEAR_NOP, "bridge emits unified IB with tail NOPs");
    mp_ib_trace t;
    memset(&t, 0, sizeof t);
    CHECK(mp_walk_packets(r.m.last_ib, (size_t)r.m.last_ib_dwords - 2u, mp_trace_cb, &t) == 0 &&
          t.draw_index2_count == 1u && t.draw_auto_count == 1u &&
          t.pws_acquire_full_inv_count >= 1u && t.db_depth_control_zero_count >= 1u,
          "bridge IB contains both draws + inter-pass CB/DB flush + cold reset");
    nvmtl_mp_stats_get(&st);
    CHECK(st.multipass_submits == 1ull && st.multipass_fallbacks == 0ull &&
          st.fallback_reason_hist[NVMTL_MP_FB_BIT_COMMIT_BRIDGE_OFF] == 0ull,
          "bridge success telemetry");
    mp_bridge_mock_release(&bm, 1); /* simulate fence retirement */
    nvmtl_mp_cb_capture_destroy(cb);

    /* 3. Invalid pass fail-closed: a G2 capture with unaligned DB VA poisons the whole chain. */
    mp_rig r2;
    mp_rig_init(&r2);
    mp_configure_g1_g2();
    mp_g2_opts bad_o;
    mp_g2_opts_defaults(&bad_o);
    bad_o.use_depth = 2; /* unaligned D32F VA */
    nvmtl_g2_runtime_capture *bad_g2 = mp_make_g2_pass(&bad_o);
    nvmtl_g1_runtime_capture *ok_g1 = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A, 0ull, 0ull, 0ull, 0);
    nvmtl_mp_cb_capture *bad_cb = nvmtl_mp_cb_capture_create();
    CHECK(bad_cb && bad_g2 && ok_g1, "invalid-pass bridge captures allocated");
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(bad_cb, bad_g2, 1) == 0 &&
          nvmtl_mp_cb_capture_add_g1_pass(bad_cb, ok_g1, 1) == 0, "invalid-pass passes added");
    mp_bridge_mock bm2;
    memset(&bm2, 0, sizeof bm2);
    nvmtl_mp_bridge_io bio2;
    memset(&bio2, 0, sizeof bio2);
    bio2.retain_resources = mp_bridge_mock_retain;
    bio2.release_resources = mp_bridge_mock_release;
    bio2.ctx = &bm2;
    bio2.io = r2.io;
    nvmtl_mp_stats_reset();
    nvmtl_mp_bridge_configure("1", 1);
    const int rc_bad = nvmtl_mp_bridge_commit(bad_cb, &bio2, &r2.res);
    CHECK(rc_bad == -1 && r2.m.submit_calls == 0 && bm2.retain_calls == 1 && bm2.release_calls == 1,
          "invalid pass fails closed and releases retained resources");
    nvmtl_mp_stats_get(&st);
    CHECK(st.multipass_fallbacks == 1ull &&
          st.fallback_reason_hist[NVMTL_MP_FB_BIT_PASS_INELIGIBLE] == 1ull,
          "invalid pass => PASS_INELIGIBLE telemetry");
    nvmtl_mp_cb_capture_destroy(bad_cb);
    mp_rig_destroy(&r2);

    /* 4. Retain failure fails closed at the bridge (IO_OR_SUBMIT). */
    mp_rig r3;
    mp_rig_init(&r3);
    mp_configure_g1_g2();
    nvmtl_g2_runtime_capture *g2b = mp_make_g2_pass(&g2o);
    nvmtl_g1_runtime_capture *g1b = mp_make_g1_pass(MP_G1_RT_VA, MP_G1_RT_VA_A, 0ull, 0ull, 0ull, 0);
    nvmtl_mp_cb_capture *cb3 = nvmtl_mp_cb_capture_create();
    CHECK(cb3 && g2b && g1b, "retain-fail captures allocated");
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb3, g2b, 1) == 0 &&
          nvmtl_mp_cb_capture_add_g1_pass(cb3, g1b, 1) == 0, "retain-fail passes added");
    mp_bridge_mock bm3;
    memset(&bm3, 0, sizeof bm3);
    bm3.fail_retain = 1;
    nvmtl_mp_bridge_io bio3;
    memset(&bio3, 0, sizeof bio3);
    bio3.retain_resources = mp_bridge_mock_retain;
    bio3.release_resources = mp_bridge_mock_release;
    bio3.ctx = &bm3;
    bio3.io = r3.io;
    nvmtl_mp_stats_reset();
    const int rc_ret = nvmtl_mp_bridge_commit(cb3, &bio3, &r3.res);
    CHECK(rc_ret == -1 && r3.m.submit_calls == 0 && bm3.retain_calls == 1,
          "retain failure fails closed with zero submissions");
    nvmtl_mp_stats_get(&st);
    CHECK(st.fallback_reason_hist[NVMTL_MP_FB_BIT_IO_OR_SUBMIT] == 1ull,
          "retain failure => IO_OR_SUBMIT telemetry");
    nvmtl_mp_cb_capture_destroy(cb3);
    mp_rig_destroy(&r3);

    /* 5. VMID-B IOSurface lease retention across bridge + release on fence retirement (zero BO leaks). */
    mp_fake_iosurf_ctx fio;
    memset(&fio, 0, sizeof fio);
    nvmtl_iosurface_vmidb_ops iops;
    memset(&iops, 0, sizeof iops);
    iops.bo_import_iosurface = mp_fake_import;
    iops.bo_free = mp_fake_free;
    iops.ctx = &fio;
    nvmtl_iosurface_vmidb_cache *cache = nvmtl_iosurface_vmidb_cache_create(&iops, 8u);
    CHECK(cache != NULL, "fake selector-23 cache created");
    mp_rig r4;
    mp_rig_init(&r4);
    mp_configure_g1_g2();
    nvmtl_g1_runtime_capture *iso_g1 = mp_make_iosurf_g1_pass(cache);
    nvmtl_g2_runtime_capture *iso_g2 = mp_make_g2_pass(&g2o);
    nvmtl_mp_cb_capture *cb4 = nvmtl_mp_cb_capture_create();
    CHECK(cb4 && iso_g1 && iso_g2, "iosurface lease captures allocated");
    CHECK(nvmtl_mp_cb_capture_add_g1_pass(cb4, iso_g1, 1) == 0 &&
          nvmtl_mp_cb_capture_add_g2_pass(cb4, iso_g2, 1) == 0, "iosurface lease passes added");
    CHECK(fio.imports == 1 && nvmtl_mp_cb_capture_iosurface_lease_count(cb4) == 1u,
          "G1 IOSurface capture pins 1 VMID-B lease visible to multi-pass coordinator");
    nvmtl_iosurface_vmidb_cache *lc = NULL;
    nvmtl_iosurface_vmidb_lease ll;
    memset(&ll, 0, sizeof ll);
    CHECK(nvmtl_mp_cb_capture_iosurface_lease_at(cb4, 0u, &lc, &ll) == 0 &&
          lc == cache && ll.entry_id != 0ull && ll.gpu_va != 0ull,
          "lease_at returns live selector-23 lease");
    mp_bridge_mock bm4;
    memset(&bm4, 0, sizeof bm4);
    nvmtl_mp_bridge_io bio4;
    memset(&bio4, 0, sizeof bio4);
    bio4.retain_resources = mp_bridge_mock_retain;
    bio4.release_resources = mp_bridge_mock_release;
    bio4.ctx = &bm4;
    bio4.io = r4.io;
    nvmtl_mp_stats_reset();
    const int rc_iso = nvmtl_mp_bridge_commit(cb4, &bio4, &r4.res);
    if (rc_iso != 0) fprintf(stderr, "iso bridge failed: %s\n", nvmtl_mp_last_error());
    CHECK(rc_iso == 0 && r4.m.submit_calls == 1 && bm4.cache == cache &&
          bm4.retained_entry == (uint32_t)ll.entry_id,
          "bridge retains VMID-B IOSurface lease across async submit");
    /* Capture destroy drops its pin; bridge's retained lease keeps the BO pinned until fence retirement. */
    nvmtl_mp_cb_capture_destroy(cb4);
    CHECK(fio.frees == 0, "lease still pinned by in-flight bridge retention");
    mp_bridge_mock_release(&bm4, 1);
    nvmtl_iosurface_vmidb_stats ist;
    nvmtl_iosurface_vmidb_stats_get(cache, &ist);
    CHECK(ist.pinned_entries == 0u && fio.frees == 0,
          "fence retirement releases final VMID-B lease pin (BO retired on cache destroy)");
    nvmtl_iosurface_vmidb_cache_destroy(cache);
    CHECK(fio.frees == 1 && fio.imports == 1, "cache destroy frees imported VMID-B BO (zero BO leaks)");
    mp_rig_destroy(&r4);
    mp_rig_destroy(&r);
}

/* ---- Wave 15 W15-NM1 (Item 262): Same-CB Multi-Pass RTT Closure Tests ------------------------------------------ */

typedef struct {
    uint32_t color0_base_lo[NVMTL_MP_MAX_PASSES];
    uint32_t color0_base_count;
    uint32_t color1_base_count;
    uint32_t full_inv_acquire_gcr_pos[NVMTL_MP_MAX_PASSES];
    uint32_t full_inv_acquire_count;
    uint32_t cb_color0_attrib_pos[NVMTL_MP_MAX_PASSES];
    uint32_t cb_color0_attrib_count;
} w15_trace;

static int w15_trace_cb(const uint32_t *ib, size_t pos, uint32_t op, uint32_t pay, void *vctx)
{
    w15_trace *t = (w15_trace *)vctx;
    if (op == NVMTL_GFX11_PKT3_ACQUIRE_MEM && pay >= 7u) {
        const uint32_t w1 = ib[pos + 1u];
        const uint32_t w6 = ib[pos + 6u];
        const uint32_t gcr = ib[pos + 7u];
        const int is_pws = ((w1 & NVMTL_GFX11_S_581B_PWS_ENA2(1u)) != 0u) &&
                           ((w6 & NVMTL_GFX11_S_586B_PWS_ENA(1u)) != 0u);
        if (is_pws && (gcr & NVMTL_MP_INTERPASS_GCR_INV_MASK) == NVMTL_MP_INTERPASS_GCR_INV_MASK &&
            t->full_inv_acquire_count < NVMTL_MP_MAX_PASSES) {
            t->full_inv_acquire_gcr_pos[t->full_inv_acquire_count++] = (uint32_t)(pos + 7u);
        }
    } else if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG && pay >= 2u) {
        const uint32_t base = NVMTL_GFX11_CONTEXT_REG_BASE + ((ib[pos + 1u] & 0xFFFFu) << 2);
        const uint32_t nv = pay - 1u;
        for (uint32_t i = 0u; i < nv; i++) {
            const uint32_t r = base + i * 4u;
            const uint32_t v = ib[pos + 2u + i];
            if (r == NVMTL_G2_CB_COLOR_BASE(0u) && v != 0u) {
                if (t->color0_base_count < NVMTL_MP_MAX_PASSES)
                    t->color0_base_lo[t->color0_base_count++] = v;
            } else if (r == NVMTL_G2_CB_COLOR_BASE(1u) && v != 0u) {
                t->color1_base_count++;
            } else if (r == NVMTL_G2_CB_COLOR_ATTRIB(0u)) {
                if (t->cb_color0_attrib_count < NVMTL_MP_MAX_PASSES)
                    t->cb_color0_attrib_pos[t->cb_color0_attrib_count++] = (uint32_t)(pos + 2u + i);
            }
        }
    }
    return 0;
}

static uint32_t w15_va_lo256(uint64_t va)
{
    return (uint32_t)((va >> 8) & 0xFFFFFFFFull);
}

static uint32_t w15_rd32(const uint8_t *p, uint32_t off)
{
    uint32_t v = 0u;
    memcpy(&v, p + off, 4u);
    return v;
}

static void test_wave15_g2_three_pass_rtt_chain(void)
{
    mp_rig r;
    mp_rig_init(&r);
    mp_configure_g1_g2();
    nvmtl_g2_runtime_stats_reset();

    /* Pass 1 (depth + color): G2 3D indexed render into BGRA8 MP_G2_RT0_VA with D32F depth. */
    mp_g2_opts a;
    mp_g2_opts_defaults(&a);
    a.use_rt1 = 0;
    a.use_depth = 1;
    a.indexed = 1;
    nvmtl_g2_runtime_capture *p1 = mp_make_g2_pass(&a);

    /* Pass 2 (postprocess): samples Pass 1's color0 (exact same VMID-B VA) into an RGBA16Float RT. */
    mp_g2_opts b;
    mp_g2_opts_defaults(&b);
    b.use_rt1 = 0;
    b.use_depth = 0;
    b.indexed = 0;
    b.textured = 1;
    b.sample_va = a.rt0_va;
    b.sample_va_a = a.rt0_va_a;
    b.sample_fmt = NVMTL_G1_FMT_BGRA8_UNORM;
    b.sample_pitch = 256u;
    b.rt0_va = MP_G1_RT_VA;
    b.rt0_va_a = MP_G1_RT_VA_A;
    b.rt0_fmt = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA16_FLOAT;
    b.rt0_pitch = 512u;
    nvmtl_g2_runtime_capture *p2 = mp_make_g2_pass(&b);

    /* Pass 3 (final composite): samples Pass 2's RGBA16Float RT into BGRA8 MP_G2_RT1_VA. */
    mp_g2_opts c;
    mp_g2_opts_defaults(&c);
    c.use_rt1 = 0;
    c.use_depth = 0;
    c.indexed = 0;
    c.textured = 1;
    c.sample_va = b.rt0_va;
    c.sample_va_a = b.rt0_va_a;
    c.sample_fmt = NVMTL_G1_FMT_RGBA16_FLOAT;
    c.sample_pitch = 512u;
    c.rt0_va = MP_G2_RT1_VA;
    c.rt0_va_a = MP_G2_RT1_VA_A;
    nvmtl_g2_runtime_capture *p3 = mp_make_g2_pass(&c);

    nvmtl_mp_cb_capture *cb = nvmtl_mp_cb_capture_create();
    CHECK(cb && p1 && p2 && p3, "W15 3-pass captures allocated");
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, p1, 1) == 0 &&
          nvmtl_mp_cb_capture_add_g2_pass(cb, p2, 1) == 0 &&
          nvmtl_mp_cb_capture_add_g2_pass(cb, p3, 1) == 0, "W15 3-pass G2 chain added");

    r.io.fence_va = MP_FENCE_VA;
    r.io.fence_seq = MP_FENCE_SEQ;
    const int rc = nvmtl_mp_encode_and_submit(cb, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "W15 3-pass RTT encode failed: %s\n", nvmtl_mp_last_error());
    CHECK(rc == 0 && r.m.submit_calls == 1, "W15 3-pass RTT encodes & submits in one unified IB");
    CHECK(r.res.pass_count == 3u && r.res.g2_pass_count == 3u && r.res.g1_pass_count == 0u &&
          r.res.transitions_emitted == 2u && r.res.rt_to_texture_transitions == 2u &&
          r.res.total_draws == 3u && r.res.fallback_mask == NVMTL_MP_FB_NONE,
          "W15 3-pass result: 3 G2 passes, 2 RT-to-texture barriers, zero fallback");

    /* G2 telemetry accounting for multi-pass draws. */
    CHECK(r.res.g2_draws == 3u && r.res.g2_indexed_draws == 1u &&
          r.res.g2_depth_stencil_draws == 1u && r.res.g2_mrt_draws == 0u &&
          r.res.g2_textured_draws == 2u,
          "W15 3-pass G2 telemetry: 3 draws (1 indexed, 1 depth, 0 mrt, 2 textured)");
    {
        nvmtl_g2_runtime_stats st;
        nvmtl_g2_runtime_stats_get(&st);
        CHECK(st.g2_draws == 3ull && st.g2_indexed_draws == 1ull &&
              st.g2_depth_stencil_draws == 1ull && st.g2_textured_draws == 2ull,
              "W15 g2_native_draws accounts multi-pass draws accurately");
    }

    /* Inter-pass descriptors: transition 0 flushes DB (pass 1 used D32F); transition 1 does not. */
    const nvmtl_mp_transition_desc *t0 = &r.res.transitions[0];
    const nvmtl_mp_transition_desc *t1 = &r.res.transitions[1];
    CHECK(t0->from_kind == NVMTL_MP_PASS_G2 && t0->to_kind == NVMTL_MP_PASS_G2 &&
          t0->flush_db == 1 && t0->rt_to_texture_edge == 1 && t0->cold_state_reset == 1 &&
          t0->rt_width_next == 64u && t0->rt_height_next == 64u,
          "W15 transition 0: CB+DB flush + TCP/GL1/GL2 inv + cold reset + RT-to-texture");
    CHECK(t1->flush_db == 0 && t1->rt_to_texture_edge == 1 && t1->cold_state_reset == 1,
          "W15 transition 1: CB-only flush (pass 2 has no depth) + RT-to-texture");

    /* Producer -> consumer VMID-B VA parity: each pass's CB_COLOR0_BASE is the next pass's T# base. */
    w15_trace wt;
    memset(&wt, 0, sizeof wt);
    CHECK(mp_walk_packets(r.m.last_ib, (size_t)r.m.last_ib_dwords - 2u, w15_trace_cb, &wt) == 0,
          "W15 3-pass IB packet framing intact");
    CHECK(wt.color0_base_count == 3u, "W15 3-pass IB emits CB_COLOR0_BASE for all 3 passes");
    CHECK(wt.color0_base_lo[0] == w15_va_lo256(MP_G2_RT0_VA) &&
          wt.color0_base_lo[1] == w15_va_lo256(MP_G1_RT_VA) &&
          wt.color0_base_lo[2] == w15_va_lo256(MP_G2_RT1_VA),
          "W15 3-pass CB_COLOR0_BASE order matches pass1 BGRA8 -> pass2 RGBA16F -> pass3 BGRA8");
    CHECK(wt.full_inv_acquire_count == 2u, "W15 3-pass IB has 2 full-inv inter-pass PWS ACQUIRE packets");

    /* Set-0 T# descriptors: 2 textured passes at 64B slots 0 and 64. */
    {
        const uint32_t t0_base = w15_rd32(r.set0, 0u);
        const uint32_t t0_w1 = w15_rd32(r.set0, 4u);
        const uint32_t t0_w2 = w15_rd32(r.set0, 8u);
        const uint32_t t0_w4 = w15_rd32(r.set0, 16u);
        const uint32_t t1_base = w15_rd32(r.set0, 64u);
        const uint32_t t1_w1 = w15_rd32(r.set0, 68u);
        const uint32_t t1_w2 = w15_rd32(r.set0, 72u);
        const uint32_t t1_w4 = w15_rd32(r.set0, 80u);
        CHECK(t0_base == w15_va_lo256(MP_G2_RT0_VA) &&
              ((t0_w1 >> 20) & 0x1FFu) == NVMTL_GFX11_IMG_FMT_8_8_8_8_UNORM &&
              (((t0_w1 >> 30) & 0x3u) | ((t0_w2 & 0x3FFFu) << 2)) == 63u &&
              (t0_w4 & 0x1FFFu) == 63u,
              "W15 Pass 2 T# binds Pass 1 BGRA8 RT exact VMID-B VA + pitch 64px");
        CHECK(t1_base == w15_va_lo256(MP_G1_RT_VA) &&
              ((t1_w1 >> 20) & 0x1FFu) == NVMTL_GFX11_IMG_FMT_16_16_16_16_FLOAT &&
              (((t1_w1 >> 30) & 0x3u) | ((t1_w2 & 0x3FFFu) << 2)) == 63u &&
              (t1_w4 & 0x1FFFu) == 63u,
              "W15 Pass 3 T# binds Pass 2 RGBA16F RT exact VMID-B VA + format 57 + pitch 64px");
    }

    /* Packet-level validators (multipass invariants + strict G2 multi-pass validator). */
    nvmtl_mp_ib_validate_info vi;
    CHECK(nvmtl_mp_validate_ib(r.m.last_ib, (size_t)r.m.last_ib_dwords, 2u, 1, &vi) == 0,
          "W15 3-pass IB passes all 7 GFX11 multipass invariants");
    CHECK(vi.draw_index2_count == 1u && vi.draw_auto_count == 2u &&
          vi.interpass_tex_inv_count == 2u && vi.eop_fence_count == 1u &&
          vi.tail_nop_count == 2u && vi.db_sw_mode24_count >= 1u,
          "W15 validate_info: 1 indexed + 2 auto draws, 2 interpass invs, 1 EOP fence, 2 tail NOPs");

    nvmtl_g2_multipass_validate_info g2vi;
    CHECK(nvmtl_g2_validate_multipass_ib(r.m.last_ib, (size_t)r.m.last_ib_dwords, 3u, 1, &g2vi) ==
              NVMTL_G2_OK,
          "W15 G2 multi-pass validator accepts 3-pass IB");
    CHECK(g2vi.pass_count == 3u && g2vi.draw_count == 3u &&
          g2vi.interpass_barrier_count == 2u && g2vi.eop_fence_count == 1u &&
          g2vi.tail_nop_count == 2u,
          "W15 G2 multi-pass validate info: 3 passes, 3 draws, 2 barriers, 1 fence");

    /* Negative validator parity: wrong pass count, missing barrier invalidation, 4x MSAA tamper. */
    {
        const size_t ndw = (size_t)r.m.last_ib_dwords;
        uint32_t *copy = (uint32_t *)malloc(ndw * sizeof(uint32_t));
        CHECK(copy != NULL, "W15 tamper buffer allocated");
        if (copy) {
            memcpy(copy, r.m.last_ib, ndw * sizeof(uint32_t));
            nvmtl_g2_multipass_validate_info bad;
            CHECK(nvmtl_g2_validate_multipass_ib(copy, ndw, 2u, 1, &bad) != NVMTL_G2_OK &&
                  bad.error_reason != NULL,
                  "W15 G2 multi-pass validator rejects wrong expected_passes");
            CHECK(nvmtl_g2_validate_multipass_ib(copy, ndw, 3u, 0, &bad) != NVMTL_G2_OK,
                  "W15 G2 multi-pass validator rejects unexpected EOP fence");
            if (wt.full_inv_acquire_count >= 1u) {
                const uint32_t gpos = wt.full_inv_acquire_gcr_pos[0];
                const uint32_t saved = copy[gpos];
                copy[gpos] = NVMTL_GFX11_S_587_SEQ(NVMTL_GFX11_V_587_SEQ_FORWARD);
                CHECK(nvmtl_g2_validate_multipass_ib(copy, ndw, 3u, 1, &bad) != NVMTL_G2_OK &&
                      strstr(bad.error_reason ? bad.error_reason : "", "inter-pass") != NULL,
                      "W15 G2 multi-pass validator rejects missing TCP/GL1/GL2 inter-pass invalidation");
                copy[gpos] = saved;
            }
            if (wt.cb_color0_attrib_count >= 1u) {
                const uint32_t apos = wt.cb_color0_attrib_pos[0];
                const uint32_t saved = copy[apos];
                copy[apos] = saved | NVMTL_S_028C74_NUM_FRAGMENTS_GFX11(1u);
                CHECK(nvmtl_g2_validate_multipass_ib(copy, ndw, 3u, 1, &bad) != NVMTL_G2_OK &&
                      strstr(bad.error_reason ? bad.error_reason : "", "1x-only") != NULL,
                      "W15 G2 multi-pass validator rejects 4x MSAA NUM_FRAGMENTS on any pass");
                copy[apos] = saved;
            }
            CHECK(nvmtl_g2_validate_multipass_ib(copy, ndw, 3u, 1, &bad) == NVMTL_G2_OK,
                  "W15 restored IB validates cleanly again");
            free(copy);
        }
    }

    nvmtl_mp_cb_capture_destroy(cb);
    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    mp_rig_destroy(&r);
}

static void test_wave15_multipass_failclose_pass2_msaa(void)
{
    mp_rig r;
    mp_rig_init(&r);
    mp_configure_g1_g2();
    nvmtl_g2_runtime_stats_reset();

    /* Pass 1 eligible BGRA8; Pass 2 uses 4x MSAA color/pipeline (strictly fail-closed to RADV). */
    mp_g2_opts a;
    mp_g2_opts_defaults(&a);
    a.use_rt1 = 0;
    a.use_depth = 0;
    a.indexed = 0;
    nvmtl_g2_runtime_capture *p1 = mp_make_g2_pass(&a);

    mp_g2_opts b;
    mp_g2_opts_defaults(&b);
    b.use_rt1 = 0;
    b.use_depth = 0;
    b.indexed = 0;
    b.textured = 1;
    b.sample_va = a.rt0_va;
    b.sample_va_a = a.rt0_va_a;
    b.rt0_va = MP_G1_RT_VA;
    b.rt0_va_a = MP_G1_RT_VA_A;
    b.msaa4 = 1;
    nvmtl_g2_runtime_capture *p2 = mp_make_g2_pass(&b);

    nvmtl_mp_cb_capture *cb = nvmtl_mp_cb_capture_create();
    CHECK(cb && p1 && p2, "W15 failclose captures allocated");
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, p1, 1) == 0 &&
          nvmtl_mp_cb_capture_add_g2_pass(cb, p2, 1) == 0, "W15 failclose 2-pass chain added");

    nvmtl_mp_stats_reset();
    const int rc = nvmtl_mp_encode_and_submit(cb, &r.io, &r.res);
    if (rc == 0) fprintf(stderr, "W15 MSAA pass2 unexpectedly encoded\n");
    CHECK(rc == -1 && r.m.submit_calls == 0, "W15 pass2 4x MSAA fails whole CB closed with 0 submissions");
    CHECK(r.res.fallback_mask == NVMTL_MP_FB_PASS_INELIGIBLE,
          "W15 pass2 MSAA => whole-CB PASS_INELIGIBLE fallback mask");
    CHECK(nvmtl_mp_last_error()[0] != '\0', "W15 pass2 MSAA refusal diagnostic populated");
    nvmtl_mp_stats st;
    nvmtl_mp_stats_get(&st);
    CHECK(st.multipass_fallbacks == 1ull &&
          st.fallback_reason_hist[NVMTL_MP_FB_BIT_PASS_INELIGIBLE] == 1ull &&
          st.multipass_submits == 0ull,
          "W15 pass2 MSAA => exactly one multipass fallback, 0 submits");
    /* G2 multi-pass pass encoding must not touch single-pass G2 attempt/fallback telemetry. */
    {
        nvmtl_g2_runtime_stats g2st;
        nvmtl_g2_runtime_stats_get(&g2st);
        CHECK(g2st.g2_attempts == 0ull && g2st.g2_fallbacks == 0ull && g2st.g2_draws == 0ull,
              "W15 pass2 MSAA refusal keeps single-pass G2 telemetry isolated");
    }

    /* Bridge-level zero-leak contract: retain called once, release called once, zero submits. */
    {
        mp_bridge_mock bm;
        memset(&bm, 0, sizeof bm);
        nvmtl_mp_bridge_io bio;
        memset(&bio, 0, sizeof bio);
        bio.retain_resources = mp_bridge_mock_retain;
        bio.release_resources = mp_bridge_mock_release;
        bio.ctx = &bm;
        bio.io = r.io;
        nvmtl_mp_bridge_configure(NULL, 1);
        CHECK(nvmtl_mp_bridge_commit(cb, &bio, &r.res) == -1 &&
              r.m.submit_calls == 0 && bm.retain_calls == 1 && bm.release_calls == 1,
              "W15 bridge releases retained resources on whole-CB MSAA fallback (zero BO leak)");
    }
    nvmtl_mp_cb_capture_destroy(cb);
    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    mp_rig_destroy(&r);
}

static void test_wave15_shadow_diff_multipass_span_safety(void)
{
    mp_rig r;
    mp_rig_init(&r);
    mp_configure_g1_g2();

    /* 2-pass G2 chain: pass1 RT0 (BGRA8) -> pass2 samples RT0 -> RT MP_G1_RT_VA (BGRA8). */
    mp_g2_opts a;
    mp_g2_opts_defaults(&a);
    a.use_rt1 = 0;
    a.use_depth = 1;
    a.indexed = 0;
    nvmtl_g2_runtime_capture *p1 = mp_make_g2_pass(&a);

    mp_g2_opts b;
    mp_g2_opts_defaults(&b);
    b.use_rt1 = 0;
    b.use_depth = 0;
    b.indexed = 0;
    b.textured = 1;
    b.sample_va = a.rt0_va;
    b.sample_va_a = a.rt0_va_a;
    b.rt0_va = MP_G1_RT_VA;
    b.rt0_va_a = MP_G1_RT_VA_A;
    nvmtl_g2_runtime_capture *p2 = mp_make_g2_pass(&b);

    nvmtl_mp_cb_capture *cb = nvmtl_mp_cb_capture_create();
    CHECK(cb && p1 && p2, "W15 shadow-diff captures allocated");
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, p1, 1) == 0 &&
          nvmtl_mp_cb_capture_add_g2_pass(cb, p2, 1) == 0, "W15 shadow-diff chain added");

    /* Last-pass accessor reports the final pass color0 exactly (not the intermediate producer). */
    int is_g2 = 0;
    uint32_t w = 0u, h = 0u, pitch = 0u, fmt = 0u, load = 0u;
    uint64_t va = 0ull;
    CHECK(nvmtl_mp_cb_capture_last_color0_info(cb, &is_g2, &w, &h, &pitch, &fmt, &load, &va) == 0 &&
          is_g2 == 1 && w == 64u && h == 64u && pitch == 256u &&
          fmt == NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM && va == MP_G1_RT_VA,
          "W15 shadow-diff last color0 info = final pass (BGRA8 64x64 pitch 256 MP_G1_RT_VA)");

    /* Exact span check: undersized shadow BO is refused (intermediate + final VA untouched). */
    const uint64_t shadow_va = 0xFFFF800000900000ull;
    const uint64_t exact_span = (uint64_t)pitch * (uint64_t)h; /* 16384 */
    CHECK(nvmtl_mp_cb_capture_override_last_color0_va(cb, shadow_va, exact_span - 1ull) == -1,
          "W15 shadow-diff override refuses undersized shadow BO (< pitch*height)");
    CHECK(nvmtl_mp_cb_capture_override_last_color0_va(cb, shadow_va | 0xFFull, exact_span) == -1,
          "W15 shadow-diff override refuses unaligned shadow VA");
    r.io.fence_va = 0ull;
    CHECK(nvmtl_mp_encode_and_submit(cb, &r.io, &r.res) == 0, "W15 shadow-diff chain encodes");
    {
        w15_trace wt;
        memset(&wt, 0, sizeof wt);
        CHECK(mp_walk_packets(r.m.last_ib, (size_t)r.m.last_ib_dwords - 2u, w15_trace_cb, &wt) == 0 &&
              wt.color0_base_count == 2u &&
              wt.color0_base_lo[0] == w15_va_lo256(MP_G2_RT0_VA) &&
              wt.color0_base_lo[1] == w15_va_lo256(MP_G1_RT_VA),
              "W15 refused override leaves both pass color0 VAs untouched");
        CHECK(w15_rd32(r.set0, 0u) == w15_va_lo256(MP_G2_RT0_VA),
              "W15 refused override leaves producer T# VA untouched");
    }

    /* Exact-span override rewrites ONLY the final pass color0; producer RT + producer T# stay intact. */
    CHECK(nvmtl_mp_cb_capture_override_last_color0_va(cb, shadow_va, exact_span) == 0,
          "W15 shadow-diff override accepts exact-span shadow BO");
    CHECK(nvmtl_mp_encode_and_submit(cb, &r.io, &r.res) == 0, "W15 shadow-diff overridden chain encodes");
    {
        w15_trace wt;
        memset(&wt, 0, sizeof wt);
        CHECK(mp_walk_packets(r.m.last_ib, (size_t)r.m.last_ib_dwords - 2u, w15_trace_cb, &wt) == 0 &&
              wt.color0_base_count == 2u,
              "W15 overridden 2-pass IB framing intact");
        CHECK(wt.color0_base_lo[0] == w15_va_lo256(MP_G2_RT0_VA) &&
              wt.color0_base_lo[1] == w15_va_lo256(shadow_va),
              "W15 override redirects ONLY final pass color0; intermediate RTT VA preserved");
        CHECK(w15_rd32(r.set0, 0u) == w15_va_lo256(MP_G2_RT0_VA),
              "W15 override leaves Pass 2 sampled producer T# VMID-B VA unchanged (no feedback corruption)");
    }

    nvmtl_mp_cb_capture_destroy(cb);
    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    mp_rig_destroy(&r);
}

/* ---- Wave 18B W18B-NM1 (Item 272): Multipass G0 Clear-Prefix Closure, Per-Draw Set-0 & MP Refusal Log ------- */

/* Collect CONTEXT_CONTROL offsets with strict PM4 packet framing. Returns count (<= max). */
static uint32_t w18b_collect_cc_offsets(const uint32_t *ib, size_t ndw, size_t *offs, uint32_t max)
{
    uint32_t n = 0u;
    size_t pos = 0u;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t pay = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (pay > ndw - pos - 1u) break;
        if (op == NVMTL_GFX11_PKT3_CONTEXT_CONTROL && n < max) offs[n++] = pos;
        pos += 1u + pay;
    }
    return n;
}

/* Find the last SPI_BARYC_CNTL value-dword position inside a CONTEXT_CONTROL segment. */
static int w18b_find_baryc_in_segment(const uint32_t *ib, size_t ndw, uint32_t seg_index,
                                      size_t *pos_out, uint32_t *val_out)
{
    size_t pos = 0u;
    uint32_t seg = 0xFFFFFFFFu;
    int found = 0;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t pay = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (pay > ndw - pos - 1u) break;
        if (op == NVMTL_GFX11_PKT3_CONTEXT_CONTROL) {
            seg++;
        } else if (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG && pay >= 2u && seg == seg_index) {
            const uint32_t base = NVMTL_GFX11_CONTEXT_REG_BASE + ((ib[pos + 1u] & 0xFFFFu) << 2);
            const uint32_t nv = pay - 1u;
            for (uint32_t i = 0u; i < nv; i++) {
                if (base + i * 4u == NVMTL_R_0286E0_SPI_BARYC_CNTL) {
                    found = 1;
                    if (pos_out) *pos_out = pos + 2u + i;
                    if (val_out) *val_out = ib[pos + 2u + i];
                }
            }
        }
        pos += 1u + pay;
    }
    return found;
}

/* Find the first draw packet offset inside a CONTEXT_CONTROL segment. */
static int w18b_find_draw_in_segment(const uint32_t *ib, size_t ndw, uint32_t seg_index,
                                     size_t *pos_out, uint32_t *op_out)
{
    size_t pos = 0u;
    uint32_t seg = 0xFFFFFFFFu;
    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = (hdr >> 16) & 0x3FFFu;
        const uint32_t pay = (op == NVMTL_GFX11_PKT3_NOP && cnt == 0x3FFFu) ? 0u : (cnt + 1u);
        if (pay > ndw - pos - 1u) break;
        if (op == NVMTL_GFX11_PKT3_CONTEXT_CONTROL) {
            seg++;
        } else if (seg == seg_index &&
                   (op == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO || op == NVMTL_G2_PKT3_DRAW_INDEX_2)) {
            if (pos_out) *pos_out = pos;
            if (op_out) *op_out = op;
            return 1;
        }
        pos += 1u + pay;
    }
    return 0;
}

static FILE *w18b_stderr_begin(int *saved_fd_out)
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

static size_t w18b_stderr_end(int saved_fd, FILE *tmp, char *buf, size_t cap)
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

/* Build a 2-pass G2 chain where Pass 2 carries one G0 color-clear prefix (MTLLoadActionClear). */
static nvmtl_mp_cb_capture *w18b_make_two_pass_clear_cb(nvmtl_g2_runtime_capture **p1_out,
                                                         nvmtl_g2_runtime_capture **p2_out)
{
    mp_g2_opts a;
    mp_g2_opts_defaults(&a);
    a.use_rt1 = 0;
    a.use_depth = 0;
    a.indexed = 0;
    nvmtl_g2_runtime_capture *p1 = mp_make_g2_pass(&a);

    mp_g2_opts b;
    mp_g2_opts_defaults(&b);
    b.use_rt1 = 0;
    b.use_depth = 0;
    b.indexed = 0;
    b.clear_mask = 1u;
    b.rt0_va = MP_G1_RT_VA;
    b.rt0_va_a = MP_G1_RT_VA_A;
    nvmtl_g2_runtime_capture *p2 = mp_make_g2_pass(&b);

    nvmtl_mp_cb_capture *cb = nvmtl_mp_cb_capture_create();
    if (!cb || !p1 || !p2) return NULL;
    if (nvmtl_mp_cb_capture_add_g2_pass(cb, p1, 1) != 0) return NULL;
    if (nvmtl_mp_cb_capture_add_g2_pass(cb, p2, 1) != 0) return NULL;
    if (p1_out) *p1_out = p1;
    if (p2_out) *p2_out = p2;
    return cb;
}

static void test_wave18b_multipass_clear_prefix_chain(void)
{
    mp_rig r;
    mp_rig_init(&r);
    mp_configure_g1_g2();
    nvmtl_g2_runtime_stats_reset();

    /* 3-pass chain mirroring compare_sampler_shadow: Pass 1 depth+color, Pass 2 (clear) samples
     * Pass 1 color into RGBA16F, Pass 3 (clear) samples Pass 2 RGBA16F into BGRA8. */
    mp_g2_opts a;
    mp_g2_opts_defaults(&a);
    a.use_rt1 = 0;
    a.use_depth = 1;
    a.indexed = 1;
    nvmtl_g2_runtime_capture *p1 = mp_make_g2_pass(&a);

    mp_g2_opts b;
    mp_g2_opts_defaults(&b);
    b.use_rt1 = 0;
    b.use_depth = 0;
    b.indexed = 0;
    b.textured = 1;
    b.sample_va = a.rt0_va;
    b.sample_va_a = a.rt0_va_a;
    b.sample_fmt = NVMTL_G1_FMT_BGRA8_UNORM;
    b.sample_pitch = 256u;
    b.rt0_va = MP_G1_RT_VA;
    b.rt0_va_a = MP_G1_RT_VA_A;
    b.rt0_fmt = NVMTL_G2_MTL_PIXEL_FORMAT_RGBA16_FLOAT;
    b.rt0_pitch = 512u;
    b.clear_mask = 1u; /* MTLLoadActionClear => G0 color-clear prefix */
    nvmtl_g2_runtime_capture *p2 = mp_make_g2_pass(&b);

    mp_g2_opts c;
    mp_g2_opts_defaults(&c);
    c.use_rt1 = 0;
    c.use_depth = 0;
    c.indexed = 0;
    c.textured = 1;
    c.sample_va = b.rt0_va;
    c.sample_va_a = b.rt0_va_a;
    c.sample_fmt = NVMTL_G1_FMT_RGBA16_FLOAT;
    c.sample_pitch = 512u;
    c.rt0_va = MP_G2_RT1_VA;
    c.rt0_va_a = MP_G2_RT1_VA_A;
    c.clear_mask = 1u; /* MTLLoadActionClear => G0 color-clear prefix */
    nvmtl_g2_runtime_capture *p3 = mp_make_g2_pass(&c);

    nvmtl_mp_cb_capture *cb = nvmtl_mp_cb_capture_create();
    CHECK(cb && p1 && p2 && p3, "W18B clear-prefix captures allocated");
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, p1, 1) == 0 &&
          nvmtl_mp_cb_capture_add_g2_pass(cb, p2, 1) == 0 &&
          nvmtl_mp_cb_capture_add_g2_pass(cb, p3, 1) == 0, "W18B 3-pass clear-prefix chain added");

    r.io.fence_va = MP_FENCE_VA;
    r.io.fence_seq = MP_FENCE_SEQ;
    const int rc = nvmtl_mp_encode_and_submit(cb, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "W18B 3-pass clear chain encode failed: %s\n", nvmtl_mp_last_error());
    CHECK(rc == 0 && r.m.submit_calls == 1, "W18B 3-pass clear-prefix chain encodes & submits in one unified IB");
    CHECK(r.res.pass_count == 3u && r.res.g2_pass_count == 3u && r.res.g1_pass_count == 0u &&
          r.res.transitions_emitted == 2u && r.res.rt_to_texture_transitions == 2u &&
          r.res.total_draws == 3u && r.res.fallback_mask == NVMTL_MP_FB_NONE,
          "W18B 3-pass result: 3 G2 passes, 2 RT-to-texture barriers, zero fallback");
    CHECK(nvmtl_mp_last_fail_mask() == 0ull, "W18B success clears nvmtl_mp_last_fail_mask()");

    nvmtl_mp_ib_validate_info vi;
    CHECK(nvmtl_mp_validate_ib(r.m.last_ib, (size_t)r.m.last_ib_dwords, 2u, 1, &vi) == 0,
          "W18B clear-prefix chain passes all 7 GFX11 multipass invariants (invariant 5 across clear draws)");
    CHECK(vi.draw_index2_count == 1u && vi.draw_auto_count == 4u &&
          vi.interpass_tex_inv_count == 2u && vi.eop_fence_count == 1u &&
          vi.baryc_invariant_count >= 1u && vi.tail_nop_count == 2u,
          "W18B validate_info: 1 indexed G2 + 2 auto G2 + 2 G0 clear draws, 2 interpass invs, 1 EOP fence");

    nvmtl_g2_multipass_validate_info g2vi;
    CHECK(nvmtl_g2_validate_multipass_ib(r.m.last_ib, (size_t)r.m.last_ib_dwords, 3u, 1, &g2vi) ==
              NVMTL_G2_OK,
          "W18B G2 multi-pass validator accepts 3-pass chain with 2 G0 clear prefixes");
    CHECK(g2vi.pass_count == 3u && g2vi.clear_prefix_count == 2u && g2vi.draw_count == 5u &&
          g2vi.interpass_barrier_count == 2u && g2vi.eop_fence_count == 1u &&
          g2vi.tail_nop_count == 2u,
          "W18B G2 multi-pass validate info: 3 G2 passes, 2 clear prefixes, 5 draws, 2 barriers");

    nvmtl_mp_cb_capture_destroy(cb);
    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    mp_rig_destroy(&r);
}

static void test_wave18b_multipass_clear_prefix_negative(void)
{
    mp_rig r;
    mp_rig_init(&r);
    mp_configure_g1_g2();
    nvmtl_g2_runtime_stats_reset();

    nvmtl_mp_cb_capture *cb = w18b_make_two_pass_clear_cb(NULL, NULL);
    CHECK(cb != NULL, "W18B negative 2-pass clear capture created");
    const int rc = nvmtl_mp_encode_and_submit(cb, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "W18B negative baseline encode failed: %s\n", nvmtl_mp_last_error());
    CHECK(rc == 0 && r.m.last_ib != NULL, "W18B negative baseline 2-pass clear IB emitted");
    const size_t ndw = (size_t)r.m.last_ib_dwords;

    /* Segment map: seg0 = Pass 1 G2, seg1 = G0 clear prefix, seg2 = Pass 2 G2 (+ final flush/NOPs). */
    nvmtl_mp_ib_validate_info vi;
    nvmtl_g2_multipass_validate_info g2vi;
    CHECK(nvmtl_mp_validate_ib(r.m.last_ib, ndw, 1u, 0, &vi) == 0 &&
          nvmtl_g2_validate_multipass_ib(r.m.last_ib, ndw, 2u, 0, &g2vi) == NVMTL_G2_OK &&
          g2vi.pass_count == 2u && g2vi.clear_prefix_count == 1u,
          "W18B negative baseline validates with 1 clear prefix");

    /* (1) Bad BARYC in the G0 clear prefix -> both validators fail closed.
     * Wave 18C: 0x00000000 (CENTER) is in the multipass 1x whitelist, so tamper with 0x00010000 (CENTROID);
     * the G2 multipass validator (NM2-owned) still rejects any non-0x00020000 value. */
    {
        size_t bpos = 0u;
        uint32_t bval = 0u;
        CHECK(w18b_find_baryc_in_segment(r.m.last_ib, ndw, 1u, &bpos, &bval) &&
              bval == NVMTL_G1_SPI_BARYC_CNTL_SAMPLE_LOC,
              "W18B G0 clear prefix emits SPI_BARYC_CNTL=0x00020000");
        uint32_t *copy = (uint32_t *)malloc(ndw * sizeof(uint32_t));
        CHECK(copy != NULL, "W18B BARYC tamper buffer allocated");
        if (copy) {
            memcpy(copy, r.m.last_ib, ndw * sizeof(uint32_t));
            copy[bpos] = 0x00010000u;
            CHECK(nvmtl_mp_validate_ib(copy, ndw, 1u, 0, &vi) == -1 &&
                  vi.error_reason && strstr(vi.error_reason, "SPI_BARYC_CNTL") != NULL,
                  "W18B bad BARYC in G0 clear prefix rejected by nvmtl_mp_validate_ib");
            CHECK(nvmtl_g2_validate_multipass_ib(copy, ndw, 2u, 0, &g2vi) != NVMTL_G2_OK &&
                  g2vi.error_reason && strstr(g2vi.error_reason, "SPI_BARYC_CNTL") != NULL,
                  "W18B bad BARYC in G0 clear prefix rejected by nvmtl_g2_validate_multipass_ib");
            free(copy);
        }
    }

    /* (2) Malformed clear prefix (zero draw vertex count) -> G2 multipass validator fails closed. */
    {
        size_t dpos = 0u;
        uint32_t dop = 0u;
        CHECK(w18b_find_draw_in_segment(r.m.last_ib, ndw, 1u, &dpos, &dop) &&
              dop == NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO,
              "W18B found G0 clear-prefix draw packet in segment 1");
        uint32_t *copy = (uint32_t *)malloc(ndw * sizeof(uint32_t));
        CHECK(copy != NULL, "W18B malformed clear tamper buffer allocated");
        if (copy) {
            memcpy(copy, r.m.last_ib, ndw * sizeof(uint32_t));
            copy[dpos + 1u] = 0u; /* DRAW_INDEX_AUTO vertex_count = 0 */
            CHECK(nvmtl_g2_validate_multipass_ib(copy, ndw, 2u, 0, &g2vi) != NVMTL_G2_OK &&
                  g2vi.error_reason != NULL,
                  "W18B malformed G0 clear prefix rejected by G2 multipass validator");
            free(copy);
        }
    }

    /* (3) Stray uncounted CONTEXT_CONTROL preamble -> fails closed. */
    {
        const size_t ins = ndw - 2u; /* before the two verified tail NOPs */
        uint32_t *copy = (uint32_t *)calloc(ndw + 3u, sizeof(uint32_t));
        CHECK(copy != NULL, "W18B stray preamble buffer allocated");
        if (copy) {
            memcpy(copy, r.m.last_ib, ins * sizeof(uint32_t));
            copy[ins + 0u] = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_CONTEXT_CONTROL, 2u);
            copy[ins + 1u] = NVMTL_GFX11_S_281_UPDATE_LOAD_ENABLES(1u);
            copy[ins + 2u] = NVMTL_GFX11_S_282_UPDATE_SHADOW_ENABLES(1u);
            memcpy(copy + ins + 3u, r.m.last_ib + ins, 2u * sizeof(uint32_t));
            CHECK(nvmtl_g2_validate_multipass_ib(copy, ndw + 3u, 2u, 0, &g2vi) != NVMTL_G2_OK &&
                  g2vi.error_reason != NULL,
                  "W18B stray uncounted preamble rejected by G2 multipass validator");
            free(copy);
        }
    }

    /* (4) Wrong expected_passes count -> fails closed. */
    CHECK(nvmtl_g2_validate_multipass_ib(r.m.last_ib, ndw, 3u, 0, &g2vi) != NVMTL_G2_OK &&
          g2vi.error_reason != NULL,
          "W18B wrong expected_passes rejected");

    nvmtl_mp_cb_capture_destroy(cb);
    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    mp_rig_destroy(&r);
}

static void test_wave18b_multipass_multi_rt_clear_prefix(void)
{
    mp_rig r;
    mp_rig_init(&r);
    mp_configure_g1_g2();
    nvmtl_g2_runtime_stats_reset();

    /* Pass 1 single RT; Pass 2 4x MRT with MTLLoadActionClear on all four targets (4 clear prefixes). */
    mp_g2_opts a;
    mp_g2_opts_defaults(&a);
    a.use_rt1 = 0;
    a.use_depth = 0;
    a.indexed = 0;
    nvmtl_g2_runtime_capture *p1 = mp_make_g2_pass(&a);

    mp_g2_opts b;
    mp_g2_opts_defaults(&b);
    b.n_color = 4u;
    b.use_depth = 0;
    b.indexed = 0;
    b.clear_mask = 0xFu;
    b.rt0_va = MP_G1_RT_VA;
    b.rt0_va_a = MP_G1_RT_VA_A;
    b.rt1_va = MP_G2_RT1_VA;
    b.rt2_va = MP_G2_RT2_VA;
    b.rt2_va_a = MP_G2_RT2_VA_A;
    b.rt3_va = MP_G2_RT3_VA;
    b.rt3_va_a = MP_G2_RT3_VA_A;
    nvmtl_g2_runtime_capture *p2 = mp_make_g2_pass(&b);

    nvmtl_mp_cb_capture *cb = nvmtl_mp_cb_capture_create();
    CHECK(cb && p1 && p2, "W18B multi-RT clear captures allocated");
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, p1, 1) == 0 &&
          nvmtl_mp_cb_capture_add_g2_pass(cb, p2, 1) == 0, "W18B multi-RT clear chain added");

    const int rc = nvmtl_mp_encode_and_submit(cb, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "W18B multi-RT clear encode failed: %s\n", nvmtl_mp_last_error());
    CHECK(rc == 0 && r.m.submit_calls == 1, "W18B 4x MRT clear-prefix pass encodes & submits");
    CHECK(r.res.g2_draws == 2u && r.res.transitions_emitted == 1u &&
          r.res.transitions[0].rt_to_texture_edge == 0,
          "W18B multi-RT clear: 2 G2 draws, 1 non-RTT transition");

    const size_t ndw = (size_t)r.m.last_ib_dwords;
    nvmtl_mp_ib_validate_info vi;
    CHECK(nvmtl_mp_validate_ib(r.m.last_ib, ndw, 1u, 0, &vi) == 0,
          "W18B 4-clear-prefix IB passes multipass invariants");
    nvmtl_g2_multipass_validate_info g2vi;
    CHECK(nvmtl_g2_validate_multipass_ib(r.m.last_ib, ndw, 2u, 0, &g2vi) == NVMTL_G2_OK &&
          g2vi.pass_count == 2u && g2vi.clear_prefix_count == 4u && g2vi.draw_count == 6u,
          "W18B G2 multipass validator accepts 4 clear prefixes before Pass 2 (6 draws)");

    /* Excess prefix: duplicate one clear-prefix segment to make 5 before Pass 2 -> fail closed. */
    {
        size_t cc[16];
        const uint32_t ncc = w18b_collect_cc_offsets(r.m.last_ib, ndw, cc, 16u);
        CHECK(ncc == 6u, "W18B 4-clear IB has 6 CONTEXT_CONTROL segments (2 G2 + 4 clear)");
        if (ncc == 6u) {
            /* Duplicate seg1 (first clear prefix) at its end -> 5 clear prefixes before seg5 (Pass 2). */
            const size_t dup_start = cc[1];
            const size_t dup_len = cc[2] - cc[1];
            const size_t new_ndw = ndw + dup_len;
            uint32_t *copy = (uint32_t *)malloc(new_ndw * sizeof(uint32_t));
            CHECK(copy != NULL, "W18B excess-prefix buffer allocated");
            if (copy) {
                memcpy(copy, r.m.last_ib, cc[2] * sizeof(uint32_t));
                memcpy(copy + cc[2], r.m.last_ib + dup_start, dup_len * sizeof(uint32_t));
                memcpy(copy + cc[2] + dup_len, r.m.last_ib + cc[2], (ndw - cc[2]) * sizeof(uint32_t));
                CHECK(nvmtl_g2_validate_multipass_ib(copy, new_ndw, 2u, 0, &g2vi) != NVMTL_G2_OK &&
                      g2vi.error_reason &&
                      strstr(g2vi.error_reason, "too many color-clear prefix segments") != NULL,
                      "W18B 5th clear prefix before a G2 pass rejected (excess prefix)");
                free(copy);
            }
        }
    }

    nvmtl_mp_cb_capture_destroy(cb);
    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    mp_rig_destroy(&r);
}

static void test_wave18b_multipass_depth_rt_dependency(void)
{
    mp_rig r;
    mp_rig_init(&r);
    mp_configure_g1_g2();
    nvmtl_g2_runtime_stats_reset();

    /* Pass 1 writes D32F depth (SW_64KB_Z_X, 64 KiB) + color; Pass 2 (clear) samples ONLY the depth
     * plane through the tiled-depth T# seam. The prior-depth -> sampled-depth edge must be counted
     * in written_rts (rt_to_texture_edge == 1) even though Pass 2 never samples Pass 1's color RT. */
    mp_g2_opts a;
    mp_g2_opts_defaults(&a);
    a.use_rt1 = 0;
    a.use_depth = 1;
    a.indexed = 0;
    a.depth_alloc = 65536ull;
    a.depth_store = 1;
    nvmtl_g2_runtime_capture *p1 = mp_make_g2_pass(&a);

    mp_g2_opts b;
    mp_g2_opts_defaults(&b);
    b.use_rt1 = 0;
    b.use_depth = 0;
    b.indexed = 0;
    b.textured = 1;
    b.sample_va = a.depth_va;
    b.sample_va_a = MP_G2_D32F_VA_A;
    b.sample_fmt = NVMTL_G1_FMT_OTHER;
    b.sample_pitch = 0u;
    b.sample_alloc = 65536ull;
    b.sample_tiling = NVMTL_G1_TILING_TILED_64KB_Z_X;
    b.sample_gfx_fmt = (uint32_t)NVMTL_GFX11_TEX_FMT_D32_FLOAT;
    b.rt0_va = MP_G1_RT_VA;
    b.rt0_va_a = MP_G1_RT_VA_A;
    b.clear_mask = 1u;
    nvmtl_g2_runtime_capture *p2 = mp_make_g2_pass(&b);

    nvmtl_mp_cb_capture *cb = nvmtl_mp_cb_capture_create();
    CHECK(cb && p1 && p2, "W18B depth-RT captures allocated");
    CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, p1, 1) == 0 &&
          nvmtl_mp_cb_capture_add_g2_pass(cb, p2, 1) == 0, "W18B depth-RT chain added");

    const int rc = nvmtl_mp_encode_and_submit(cb, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "W18B depth-RT encode failed: %s\n", nvmtl_mp_last_error());
    CHECK(rc == 0 && r.m.submit_calls == 1, "W18B tiled-depth sampled + clear-prefix chain encodes & submits");
    CHECK(r.res.transitions_emitted == 1u && r.res.rt_to_texture_transitions == 1u &&
          r.res.transitions[0].rt_to_texture_edge == 1u,
          "W18B prior-depth -> sampled-depth edge counted in written_rts (rt_to_texture_edge=1)");

    /* T# word 3 carries SW_MODE=24 (SW_64KB_Z_X) + TYPE=2D (9) and WORD0 binds the depth VA. */
    const uint32_t t0_base = w15_rd32(r.set0, 0u);
    const uint32_t t0_w3 = w15_rd32(r.set0, 12u);
    CHECK(t0_base == w15_va_lo256(MP_G2_D32F_VA) &&
          ((t0_w3 >> 20) & 0x1Fu) == NVMTL_GFX11_SW_64KB_Z_X &&
          (t0_w3 >> 28) == NVMTL_GFX11_SQ_RSRC_IMG_2D,
          "W18B tiled-depth T# SW_MODE=24 (SW_64KB_Z_X) + TYPE=2D binds Pass 1 depth VA");

    const size_t ndw = (size_t)r.m.last_ib_dwords;
    nvmtl_mp_ib_validate_info vi;
    CHECK(nvmtl_mp_validate_ib(r.m.last_ib, ndw, 1u, 0, &vi) == 0,
          "W18B tiled-depth + clear-prefix IB passes multipass invariants");
    nvmtl_g2_multipass_validate_info g2vi;
    CHECK(nvmtl_g2_validate_multipass_ib(r.m.last_ib, ndw, 2u, 0, &g2vi) == NVMTL_G2_OK &&
          g2vi.pass_count == 2u && g2vi.clear_prefix_count == 1u,
          "W18B G2 multipass validator accepts tiled-depth T# inside a clear-prefixed pass");

    nvmtl_mp_cb_capture_destroy(cb);
    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    mp_rig_destroy(&r);
}

static void test_wave18b_multipass_refusal_log(void)
{
    mp_rig r;
    mp_rig_init(&r);
    mp_configure_g1_g2();
    nvmtl_mp_stats_reset();

    /* (1) Exact "1" enables the nvmtl-g2: mp-refuse line with exact mask + pass index. */
    setenv("NVMTL_RENDER_G2_LOG", "1", 1);
    {
        int saved = -1;
        FILE *tmp = w18b_stderr_begin(&saved);
        CHECK(tmp != NULL, "W18B stderr capture started (log=1)");
        const int rc = nvmtl_mp_encode_and_submit(NULL, NULL, &r.res);
        char buf[4096];
        if (tmp) w18b_stderr_end(saved, tmp, buf, sizeof buf);
        else buf[0] = '\0';
        CHECK(rc == -1 && nvmtl_mp_last_fail_mask() == NVMTL_MP_FB_NULL_OR_MALFORMED,
              "W18B null capture refusal records exact last_fail_mask=0x80");
        CHECK(strstr(buf, "nvmtl-g2: mp-refuse mp_mask=0x80 pass=0 reason=") != NULL &&
              strstr(buf, "null capture, io, result, or submit_ib") != NULL,
              "W18B NVMTL_RENDER_G2_LOG=1 emits nvmtl-g2: mp-refuse with mask/pass/reason");
    }

    /* (2) Pass-index attribution: Pass 1 (index 1) ineligible -> pass=1, mask=PASS_INELIGIBLE. */
    {
        mp_g2_opts a;
        mp_g2_opts_defaults(&a);
        a.use_rt1 = 0;
        a.use_depth = 0;
        a.indexed = 0;
        nvmtl_g2_runtime_capture *p0 = mp_make_g2_pass(&a);

        mp_g2_opts b;
        mp_g2_opts_defaults(&b);
        b.use_rt1 = 0;
        b.use_depth = 0;
        b.indexed = 0;
        b.msaa4 = 1;
        b.rt0_va = MP_G1_RT_VA;
        b.rt0_va_a = MP_G1_RT_VA_A;
        nvmtl_g2_runtime_capture *p1 = mp_make_g2_pass(&b);

        nvmtl_mp_cb_capture *cb = nvmtl_mp_cb_capture_create();
        CHECK(cb && p0 && p1, "W18B refusal-log captures allocated");
        CHECK(nvmtl_mp_cb_capture_add_g2_pass(cb, p0, 1) == 0 &&
              nvmtl_mp_cb_capture_add_g2_pass(cb, p1, 1) == 0, "W18B refusal-log chain added");
        int saved = -1;
        FILE *tmp = w18b_stderr_begin(&saved);
        const int rc = nvmtl_mp_encode_and_submit(cb, &r.io, &r.res);
        char buf[4096];
        if (tmp) w18b_stderr_end(saved, tmp, buf, sizeof buf);
        else buf[0] = '\0';
        CHECK(rc == -1 && r.m.submit_calls == 0 &&
              nvmtl_mp_last_fail_mask() == NVMTL_MP_FB_PASS_INELIGIBLE,
              "W18B Pass 1 MSAA refusal records exact last_fail_mask=PASS_INELIGIBLE (0x8)");
        CHECK(strstr(buf, "nvmtl-g2: mp-refuse mp_mask=0x8 pass=1 reason=") != NULL,
              "W18B mp-refuse reports pass=1 and exact mask=0x8");
        nvmtl_mp_cb_capture_destroy(cb);
    }

    /* (3) Env unset / "0" / "true" => silent (exact-"1" gate only). */
    {
        static const char *const silent_vals[] = { NULL, "0", "true" };
        for (uint32_t i = 0u; i < 3u; i++) {
            if (silent_vals[i]) setenv("NVMTL_RENDER_G2_LOG", silent_vals[i], 1);
            else unsetenv("NVMTL_RENDER_G2_LOG");
            int saved = -1;
            FILE *tmp = w18b_stderr_begin(&saved);
            const int rc = nvmtl_mp_encode_and_submit(NULL, NULL, &r.res);
            char buf[1024];
            if (tmp) w18b_stderr_end(saved, tmp, buf, sizeof buf);
            else buf[0] = '\0';
            CHECK(rc == -1 && strstr(buf, "mp-refuse") == NULL,
                  "W18B NVMTL_RENDER_G2_LOG unset/0/true stays silent");
        }
    }

    /* (4) Success clears the TLS mask back to 0. */
    unsetenv("NVMTL_RENDER_G2_LOG");
    {
        nvmtl_mp_cb_capture *cb = w18b_make_two_pass_clear_cb(NULL, NULL);
        CHECK(cb != NULL && nvmtl_mp_encode_and_submit(cb, &r.io, &r.res) == 0 &&
              nvmtl_mp_last_fail_mask() == 0ull,
              "W18B successful multipass clears nvmtl_mp_last_fail_mask()");
        if (cb) nvmtl_mp_cb_capture_destroy(cb);
    }

    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    mp_rig_destroy(&r);
}

/* ---- Wave 18C (Item 273): SPI_BARYC_CNTL 1x whitelist + non-encode skip reason -------------------------------- */

static size_t w18c_collect_baryc_positions(const uint32_t *ib, size_t ndw, size_t *pos, size_t max)
{
    size_t n = 0u;
    for (size_t i = 0u; i + 2u < ndw; i++) {
        const uint32_t op = (ib[i] >> 8) & 0xFFu;
        if (op != NVMTL_GFX11_PKT3_SET_CONTEXT_REG) continue;
        const uint32_t base = NVMTL_GFX11_CONTEXT_REG_BASE + ((ib[i + 1u] & 0xFFFFu) << 2);
        const uint32_t nv = ((ib[i] >> 16) & 0x3FFFu);
        for (uint32_t k = 0u; k < nv && i + 2u + k < ndw; k++) {
            if (base + k * 4u == NVMTL_R_0286E0_SPI_BARYC_CNTL && n < max)
                pos[n++] = i + 2u + k;
        }
    }
    return n;
}

static void test_wave18c_baryc_whitelist_and_skip_reason(void)
{
    mp_rig r;
    mp_rig_init(&r);
    mp_configure_g1_g2();
    nvmtl_mp_stats_reset();

    nvmtl_mp_cb_capture *cb = w18b_make_two_pass_clear_cb(NULL, NULL);
    CHECK(cb != NULL, "W18C whitelist 2-pass clear capture created");
    const int rc = nvmtl_mp_encode_and_submit(cb, &r.io, &r.res);
    if (rc != 0) fprintf(stderr, "W18C whitelist baseline encode failed: %s\n", nvmtl_mp_last_error());
    CHECK(rc == 0 && r.m.last_ib != NULL, "W18C whitelist baseline IB emitted");
    const size_t ndw = (size_t)r.m.last_ib_dwords;
    size_t bpos[32];
    const size_t nb = r.m.last_ib ? w18c_collect_baryc_positions(r.m.last_ib, ndw, bpos, 32u) : 0u;
    CHECK(nb >= 1u, "W18C baseline IB has at least one SPI_BARYC_CNTL write");

    uint32_t *copy = (uint32_t *)malloc(ndw * sizeof(uint32_t));
    CHECK(copy != NULL, "W18C whitelist tamper buffer allocated");
    if (copy && nb >= 1u) {
        nvmtl_mp_ib_validate_info vi;
        CHECK(nvmtl_mp_validate_ib(r.m.last_ib, ndw, 1u, 0, &vi) == 0 &&
              vi.baryc_invariant_count >= nb,
              "W18C baseline validates and counts every 0x00020000 write");

        /* CENTER (0x00000000) is accepted on the 1x whitelist at every write and counted. */
        memcpy(copy, r.m.last_ib, ndw * sizeof(uint32_t));
        for (size_t i = 0u; i < nb; i++) copy[bpos[i]] = 0x00000000u;
        CHECK(nvmtl_mp_validate_ib(copy, ndw, 1u, 0, &vi) == 0 && vi.baryc_invariant_count >= nb,
              "W18C SPI_BARYC_CNTL=0x00000000 (CENTER) accepted and counted by nvmtl_mp_validate_ib");

        /* Mixed SAMPLE/CENTER writes are both valid. */
        memcpy(copy, r.m.last_ib, ndw * sizeof(uint32_t));
        for (size_t i = 0u; i < nb; i++) copy[bpos[i]] = (i & 1u) ? 0x00000000u : 0x00020000u;
        CHECK(nvmtl_mp_validate_ib(copy, ndw, 1u, 0, &vi) == 0 && vi.baryc_invariant_count >= nb,
              "W18C mixed {0x00000000, 0x00020000} writes accepted");

        /* Every other value fails closed with the offending hex value in the error string. */
        static const uint32_t bad[] = {
            0x00010000u, /* CENTROID */
            0x00030000u, /* reserved POS_FLOAT_LOCATION=3 */
            0x00120000u, /* POS_FLOAT_ULC (bit 20) */
            0x01020000u, /* FRONT_FACE_ALL_BITS (bit 24) */
            0x00020001u, /* stray low bit */
            0xFFFFFFFFu,
        };
        for (size_t bi = 0u; bi < sizeof bad / sizeof bad[0]; bi++) {
            memcpy(copy, r.m.last_ib, ndw * sizeof(uint32_t));
            copy[bpos[nb - 1u]] = bad[bi]; /* last PS pipeline write before the final draw */
            char expect[96];
            (void)snprintf(expect, sizeof expect,
                           "SPI_BARYC_CNTL=0x%08x not in {0x00000000, 0x00020000} (GFX11 1x invariant)",
                           (unsigned)bad[bi]);
            const int vrc = nvmtl_mp_validate_ib(copy, ndw, 1u, 0, &vi);
            CHECK(vrc == -1 && vi.error_reason != NULL && strstr(vi.error_reason, expect) != NULL,
                  "W18C invalid SPI_BARYC_CNTL rejected with hex value and 1x whitelist message");
        }
    }
    free(copy);
    nvmtl_mp_cb_capture_destroy(cb);

    /* Non-encode skip reason: populates nvmtl_mp_last_error() without touching the fail mask or
     * multipass fallback histograms (mp_mask stays 0x0, g2_mask stays 0x0). */
    nvmtl_mp_stats_reset();
    nvmtl_mp_note_skip_reason(nvmtl_g1_shadow_diff_skip_reason_str((uint32_t)NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED));
    CHECK(nvmtl_mp_last_error()[0] != '\0' &&
          strstr(nvmtl_mp_last_error(), "NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED") != NULL,
          "W18C nvmtl_mp_note_skip_reason populates a non-empty structured reason");
    CHECK(nvmtl_mp_last_fail_mask() == 0ull,
          "W18C nvmtl_mp_note_skip_reason leaves mp_tls_fail_mask at 0 (truthful mp_mask=0x0)");
    nvmtl_mp_stats st;
    nvmtl_mp_stats_get(&st);
    CHECK(st.multipass_attempts == 0ull && st.multipass_submits == 0ull && st.multipass_fallbacks == 0ull,
          "W18C nvmtl_mp_note_skip_reason leaves multipass fallback counters untouched");
    nvmtl_mp_note_skip_reason("");
    CHECK(nvmtl_mp_last_error()[0] != '\0', "W18C empty skip reason falls back to non-empty string");
    nvmtl_mp_note_skip_reason(NULL);
    CHECK(nvmtl_mp_last_error()[0] != '\0', "W18C NULL skip reason falls back to non-empty string");

    /* Every skip enum maps to a non-empty static reason string naming its enum. */
    static const struct { uint32_t code; const char *tok; } skips[] = {
        { (uint32_t)NVMTL_G1_DIFF_SKIP_NONE, "NVMTL_G1_DIFF_SKIP_NONE" },
        { (uint32_t)NVMTL_G1_DIFF_SKIP_DISABLED, "NVMTL_G1_DIFF_SKIP_DISABLED" },
        { (uint32_t)NVMTL_G1_DIFF_SKIP_UNSUPPORTED_FMT, "NVMTL_G1_DIFF_SKIP_UNSUPPORTED_FMT" },
        { (uint32_t)NVMTL_G1_DIFF_SKIP_NO_TARGET_GEOM, "NVMTL_G1_DIFF_SKIP_NO_TARGET_GEOM" },
        { (uint32_t)NVMTL_G1_DIFF_SKIP_ALLOC_FAILED, "NVMTL_G1_DIFF_SKIP_ALLOC_FAILED" },
        { (uint32_t)NVMTL_G1_DIFF_SKIP_NATIVE_SUBMIT_FAIL, "NVMTL_G1_DIFF_SKIP_NATIVE_SUBMIT_FAIL" },
        { (uint32_t)NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED, "NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED" },
    };
    for (size_t i = 0u; i < sizeof skips / sizeof skips[0]; i++) {
        const char *s = nvmtl_g1_shadow_diff_skip_reason_str(skips[i].code);
        CHECK(s != NULL && s[0] != '\0' && strstr(s, skips[i].tok) != NULL,
              "W18C shadow-diff skip reason string names its skip enum");
    }

    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    mp_rig_destroy(&r);
}

/* ---- Main -------------------------------------------------------------------------------------------------------- */

int main(void)
{
    test_gate_default_off();
    test_g2_to_g2_rt_to_texture_chain();
    test_g2_to_g1_rt_to_texture_chain();
    test_g1_g2_g1_three_pass_sequence();
    test_feedback_loop_rejected();
    test_hazard_and_validator_rejection();
    test_mixed_supported_unsupported_fallback();
    test_shadow_diff_multipass_report();
    test_multipass_telemetry();
    test_p10_3b_multipass_bridge();
    test_wave15_g2_three_pass_rtt_chain();
    test_wave15_multipass_failclose_pass2_msaa();
    test_wave15_shadow_diff_multipass_span_safety();
    test_wave18b_multipass_clear_prefix_chain();
    test_wave18b_multipass_clear_prefix_negative();
    test_wave18b_multipass_multi_rt_clear_prefix();
    test_wave18b_multipass_depth_rt_dependency();
    test_wave18b_multipass_refusal_log();
    test_wave18c_baryc_whitelist_and_skip_reason();

    printf("test_native_render_multipass: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
