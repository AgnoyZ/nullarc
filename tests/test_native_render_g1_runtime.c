/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * tests/test_native_render_g1_runtime.c - Offline ASan+UBSan unit suite for
 * nvmtl_native_render_g1_runtime.c (Item 166): strict default-OFF runtime gate,
 * Graphics ABI v2 compiler hook + telemetry counters, all 5 proven GFX11 hardware
 * invariants, per-encoder capture state, and fail-closed encode/submit bridge.
 *
 * Strictly 100% offline: zero IOKit calls, zero Metal device opens, zero GPU
 * submissions, zero live system mutations. The Graphics ABI v2 compiler hook is
 * injected by this test (the live libnullarc_air_nir.dylib is never loaded).
 */
#include "nvmtl_native_render_g1_runtime.h"
#include "nvmtl_air_nir_loader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg) do {                                                        \
    if (cond) {                                                                      \
        g_pass++;                                                                    \
    } else {                                                                         \
        g_fail++;                                                                    \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));            \
    }                                                                                \
} while (0)

/* ---- Test Fixture Constants -------------------------------------------------------------------------------------- */

#define T_VS_ISA_VA      0x000100010000ull
#define T_SOLID_PS_VA    0x000100011000ull
#define T_TEX_PS_VA      0x000100012000ull
#define T_ATTR_RING_VA   0xFFFF800000100000ull
#define T_ATTR_RING_BYTES NVMTL_G1_ATTR_RING_DEFAULT_BYTES
#define T_SET0_VA        0xFFFF800000600000ull
#define T_RT_VA          0xFFFF800000200000ull
#define T_RT_VA_A        0x000100200000ull
#define T_VS_UBO_VA      0xFFFF800000300000ull
#define T_VS_UBO_VA_A    0x000100300000ull
#define T_PS_UBO_VA      0xFFFF800000310000ull
#define T_PS_UBO_VA_A    0x000100310000ull
#define T_TEX_VA         0xFFFF800000400000ull
#define T_TEX_VA_A       0x000100400000ull
#define T_SCRATCH_VA     0x000100800000ull

/* ---- Shader Metadata Fixtures ----------------------------------------------------------------------------------- */

static void fill_vs_meta(nvmtl_g1_runtime_compiled_shader *s)
{
    memset(s, 0, sizeof *s);
    s->wave_size = 32u;
    s->rsrc1 = 0x082C0003u;
    s->rsrc2 = 0x0000000Du; /* SCRATCH_EN=1 */
    s->rsrc3 = 0x003FFFFFu;
    s->rsrc4 = 0x03800001u; /* late_alloc = (rsrc4 >> 16) & 0x7F == 0 */
    s->scratch_bytes_per_wave = 2304u;
    s->user_sgprs = 6u;     /* 2-dw UBO BDA + 4-dw attr_ring V# */
    s->spi_vs_out_config = 0u;
    s->spi_shader_pos_format = 4u;
    s->pa_cl_vs_out_cntl = 0u;
    s->vs_param_exports = 1u;
    s->vs_has_attr_ring = 1u;
    s->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
}

static void fill_ps_meta(nvmtl_g1_runtime_compiled_shader *s, int textured, int discard)
{
    memset(s, 0, sizeof *s);
    s->wave_size = 32u;
    s->rsrc1 = textured ? 0x022CC001u : 0x002C0001u;
    s->rsrc2 = textured ? 0x00000009u : 0x00000004u;
    s->rsrc3 = 0x007F003Fu;
    s->rsrc4 = textured ? 0x00040000u : 0x00020000u;
    s->scratch_bytes_per_wave = textured ? 1024u : 0u;
    s->user_sgprs = textured ? 4u : 2u;
    s->spi_ps_input_ena = 0x00000002u;  /* PERSP_CENTER_ENA */
    s->spi_ps_input_addr = 0x00000002u;
    s->spi_ps_in_control = textured ? 0x00008001u : 0x00008000u;
    s->spi_shader_col_format = 4u;      /* V_028714_SPI_SHADER_FP16_ABGR */
    s->cb_shader_mask = 0x0000000Fu;
    s->spi_baryc_cntl = 0x00020000u;
    s->db_shader_control = 0x00000010u | (discard ? NVMTL_G1_DB_SHADER_KILL_ENABLE : 0u);
    s->spi_ps_input_cntl_count = textured ? 1u : 0u;
    s->spi_ps_input_cntl[0] = 0u;
    s->has_discard = discard ? 1u : 0u;
    s->has_textures = textured ? 1u : 0u;
    s->n_textures = textured ? 1u : 0u;
    s->n_samplers = textured ? 1u : 0u;
    s->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
}

static int make_isa(uint8_t **out_isa, uint32_t *out_bytes, uint32_t stage, int bad)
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

/* ---- Mock Graphics ABI v2 Compiler Hook -------------------------------------------------------------------------- */

typedef struct {
    int fail;
    int bad_vs;
    int bad_ps;
    int calls;
    int vs_calls;
    int solid_calls;
    int tex_calls;
    int last_allow_textures;
} mock_compile_ctx;

static int mock_compile_graphics(const char *air, uint32_t stage, int allow_textures,
                                 nvmtl_g1_runtime_compiled_shader *out, void *vctx)
{
    mock_compile_ctx *c = (mock_compile_ctx *)vctx;
    (void)air;
    if (!c || !out) return -1;
    c->calls++;
    if (c->fail) return -1;
    if (stage == NULLARC_AIR_NIR_STAGE_VERTEX) {
        c->vs_calls++;
        fill_vs_meta(out);
        if (make_isa(&out->isa, &out->isa_bytes, stage, c->bad_vs) != 0) return -1;
        return 0;
    }
    if (stage == NULLARC_AIR_NIR_STAGE_FRAGMENT) {
        c->last_allow_textures = allow_textures ? 1 : 0;
        if (allow_textures) {
            c->tex_calls++;
            fill_ps_meta(out, 1, 0);
        } else {
            c->solid_calls++;
            fill_ps_meta(out, 0, 0);
        }
        if (make_isa(&out->isa, &out->isa_bytes, stage, c->bad_ps) != 0) return -1;
        return 0;
    }
    return -1;
}

/* ---- Mock Submit IO ---------------------------------------------------------------------------------------------- */

typedef struct {
    int fail_register;
    int fail_scratch;
    int fail_submit;
    int register_calls;
    int scratch_calls;
    int submit_calls;
    uint32_t last_ib_dwords;
    uint32_t last_tail0;
    uint32_t last_tail1;
    uint32_t n_poison;
    uint64_t last_poison_va[8];
    uint32_t last_scratch_bpw;
    uint32_t last_scratch_waves;
    uint64_t next_seqno;
} mock_io_ctx;

static int mock_register_isa(void *ctx, const uint32_t *isa, uint32_t dwords, uint64_t *out_va)
{
    mock_io_ctx *m = (mock_io_ctx *)ctx;
    if (!m || !isa || dwords == 0u || !out_va || m->fail_register) return -1;
    *out_va = 0x000100010000ull + (uint64_t)m->register_calls * 0x1000ull;
    m->register_calls++;
    return 0;
}

static int mock_alloc_scratch(void *ctx, uint32_t bytes_per_wave, uint32_t waves,
                              uint64_t *out_va, uint32_t *out_bytes)
{
    mock_io_ctx *m = (mock_io_ctx *)ctx;
    if (!m || bytes_per_wave == 0u || waves == 0u || !out_va || !out_bytes || m->fail_scratch) return -1;
    m->scratch_calls++;
    m->last_scratch_bpw = bytes_per_wave;
    m->last_scratch_waves = waves;
    *out_va = T_SCRATCH_VA;
    *out_bytes = bytes_per_wave * waves;
    return 0;
}

static int mock_submit_ib(void *ctx, const uint32_t *ib, uint32_t dwords,
                          const uint64_t *poison_va, const uint64_t *poison_size, uint32_t n_poison,
                          uint64_t *out_seqno)
{
    mock_io_ctx *m = (mock_io_ctx *)ctx;
    if (!m || !ib || dwords < 2u || m->fail_submit) return -1;
    if (n_poison > 0u && (!poison_va || !poison_size)) return -1;
    m->submit_calls++;
    m->last_ib_dwords = dwords;
    m->last_tail0 = ib[dwords - 2u];
    m->last_tail1 = ib[dwords - 1u];
    m->n_poison = n_poison;
    for (uint32_t i = 0u; i < n_poison && i < 8u; i++) m->last_poison_va[i] = poison_va[i];
    m->next_seqno++;
    if (out_seqno) *out_seqno = m->next_seqno;
    return 0;
}

static nvmtl_g1_runtime_submit_io make_io(mock_io_ctx *m, uint8_t *set0_buf, size_t set0_cap)
{
    nvmtl_g1_runtime_submit_io io;
    memset(&io, 0, sizeof io);
    io.register_isa = mock_register_isa;
    io.alloc_scratch = mock_alloc_scratch;
    io.alloc_zero_bo = NULL;
    io.submit_ib = mock_submit_ib;
    io.ctx = m;
    io.attr_ring_va = T_ATTR_RING_VA;
    io.attr_ring_bytes = T_ATTR_RING_BYTES;
    io.set0_va = T_SET0_VA;
    io.set0_cpu_buf = set0_buf;
    io.set0_cap = set0_cap;
    io.fence_va = 0ull;
    io.fence_seq = 0ull;
    return io;
}

/* ---- Capture Fixture Builders ------------------------------------------------------------------------------------ */

static nvmtl_g1_surface_desc make_surface(uint32_t sid, uint32_t w, uint32_t h,
                                          nvmtl_g1_pixel_format fmt, uint64_t vmid_b_va,
                                          uint64_t vmid_a_va, int is_iosurface)
{
    nvmtl_g1_surface_desc s;
    memset(&s, 0, sizeof s);
    const uint32_t bpp = nvmtl_g1_format_bpp(fmt);
    const uint32_t use_bpp = bpp ? bpp : 4u;
    s.surface_id = sid;
    s.plane = 0u;
    s.generation = is_iosurface ? 9u : 0u;
    s.vmid_b_va = vmid_b_va;
    s.vmid_a_va = vmid_a_va;
    s.width = w;
    s.height = h;
    s.row_pitch_bytes = ((w * use_bpp) + 255u) & ~255u;
    s.alloc_bytes = (uint64_t)s.row_pitch_bytes * (uint64_t)h;
    s.mip_level = 0u;
    s.slice = 0u;
    s.mip_count = 1u;
    s.array_length = 1u;
    s.sample_count = 1u;
    s.format = fmt;
    s.tiling = is_iosurface ? NVMTL_G1_TILING_LINEAR_IOSURFACE : NVMTL_G1_TILING_LINEAR_BUFFER;
    s.tex_type = NVMTL_G1_TEX_2D;
    s.last_owner = NVMTL_G1_OWNER_NATIVE;
    s.is_iosurface = is_iosurface ? 1 : 0;
    s.is_display_target = 0;
    s.surfshare_bound = 0;
    s.has_storage_write = 0;
    return s;
}

static nvmtl_g1_runtime_capture *make_capture_opts(int textured, uint32_t rt_fmt, int load_clear,
                                                   int with_vs_ubo, int with_ps_ubo)
{
    nvmtl_g1_runtime_capture *cap = nvmtl_g1_runtime_capture_create();
    if (!cap) return NULL;

    nvmtl_g1_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);

    nvmtl_g1_color_attachment_desc ca;
    memset(&ca, 0, sizeof ca);
    ca.surface = make_surface(7u, 64u, 64u, (nvmtl_g1_pixel_format)rt_fmt, T_RT_VA, T_RT_VA_A, 0);
    ca.load_action = load_clear ? NVMTL_G1_LOAD_CLEAR : NVMTL_G1_LOAD_DONT_CARE;
    ca.store_action = NVMTL_G1_STORE_STORE;
    ca.has_resolve_texture = 0;
    ca.clear_color[0] = 0.1f;
    ca.clear_color[1] = 0.2f;
    ca.clear_color[2] = 0.3f;
    ca.clear_color[3] = 1.0f;
    nvmtl_g1_runtime_capture_set_color0(cap, &ca);

    nvmtl_g1_pipeline_desc pipe;
    memset(&pipe, 0, sizeof pipe);
    pipe.archetype = textured ? NVMTL_G1_SHADER_TEXTURED_QUAD : NVMTL_G1_SHADER_SOLID_FILL;
    pipe.wave_size = 32u;
    pipe.blend = NVMTL_G1_BLEND_OPAQUE;
    pipe.color_write_mask = 0xFu;
    nvmtl_g1_runtime_capture_set_pipeline(cap, &pipe, "air:vs", textured ? "air:ps-tex" : "air:ps-solid");

    if (with_vs_ubo)
        nvmtl_g1_runtime_capture_set_vertex_buffer(cap, 0u, T_VS_UBO_VA, T_VS_UBO_VA_A, NULL, 4096u, 0u);
    if (with_ps_ubo)
        nvmtl_g1_runtime_capture_set_fragment_buffer(cap, 0u, T_PS_UBO_VA, T_PS_UBO_VA_A, NULL, 4096u, 0u);

    nvmtl_g1_viewport vp;
    memset(&vp, 0, sizeof vp);
    vp.width = 64.0f;
    vp.height = 64.0f;
    vp.znear = 0.0f;
    vp.zfar = 1.0f;
    nvmtl_g1_runtime_capture_set_viewport(cap, &vp);

    nvmtl_g1_scissor sc;
    memset(&sc, 0, sizeof sc);
    sc.width = 64u;
    sc.height = 64u;
    nvmtl_g1_runtime_capture_set_scissor(cap, &sc);

    nvmtl_g1_runtime_capture_set_raster_flags(cap, 0, 0);
    const float blend_color[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    nvmtl_g1_runtime_capture_set_blend_color(cap, blend_color);

    if (textured) {
        nvmtl_g1_surface_desc tex = make_surface(8u, 64u, 64u, NVMTL_G1_FMT_BGRA8_UNORM, T_TEX_VA, T_TEX_VA_A, 0);
        nvmtl_g1_runtime_capture_set_frag_texture(cap, 0u, &tex);
        nvmtl_g1_sampler_desc samp;
        memset(&samp, 0, sizeof samp);
        samp.min_filter = NVMTL_G1_FILTER_NEAREST;
        samp.mag_filter = NVMTL_G1_FILTER_NEAREST;
        samp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
        samp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
        samp.max_anisotropy = 1u;
        nvmtl_g1_runtime_capture_set_frag_sampler(cap, 0u, &samp);
    }

    nvmtl_g1_runtime_capture_record_draw(cap, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 3u, 1u,
                                         0ull, 0ull, 0ull, 0ull);
    nvmtl_g1_runtime_capture_end(cap);
    return cap;
}

static nvmtl_g1_runtime_capture *make_capture(int textured, uint32_t rt_fmt, int load_clear)
{
    return make_capture_opts(textured, rt_fmt, load_clear, 1, 1);
}

/* ---- IB Builder for Invariant Tests ------------------------------------------------------------------------------ */

typedef struct {
    uint32_t dw[512];
    size_t n;
} test_ib;

static void ib_push(test_ib *b, uint32_t v)
{
    if (b->n < sizeof b->dw / sizeof b->dw[0]) b->dw[b->n++] = v;
}

static void ib_hdr(test_ib *b, uint32_t op, uint32_t payload_dw)
{
    ib_push(b, NVMTL_GFX11_PKT3_HDR(op, payload_dw));
}

static void ib_reg_sh(test_ib *b, uint32_t reg, const uint32_t *vals, uint32_t n)
{
    ib_hdr(b, NVMTL_GFX11_PKT3_SET_SH_REG, 1u + n);
    ib_push(b, NVMTL_GFX11_SH_IDX(reg));
    for (uint32_t i = 0u; i < n; i++) ib_push(b, vals[i]);
}

static void ib_reg_ctx(test_ib *b, uint32_t reg, const uint32_t *vals, uint32_t n)
{
    ib_hdr(b, NVMTL_GFX11_PKT3_SET_CONTEXT_REG, 1u + n);
    ib_push(b, NVMTL_GFX11_CTX_IDX(reg));
    for (uint32_t i = 0u; i < n; i++) ib_push(b, vals[i]);
}

static void ib_reg_ucfg(test_ib *b, uint32_t reg, const uint32_t *vals, uint32_t n)
{
    ib_hdr(b, NVMTL_GFX11_PKT3_SET_UCONFIG_REG, 1u + n);
    ib_push(b, NVMTL_GFX11_UCFG_IDX(reg));
    for (uint32_t i = 0u; i < n; i++) ib_push(b, vals[i]);
}

static void ib_shader_va(test_ib *b, uint32_t lo_reg, uint64_t va)
{
    const uint32_t v[2] = { (uint32_t)(va >> 8), (uint32_t)((va >> 40) & 0xFFu) };
    ib_reg_sh(b, lo_reg, v, 2u);
}

static void ib_release_pws(test_ib *b, uint32_t w2)
{
    ib_hdr(b, NVMTL_GFX11_PKT3_RELEASE_MEM, 7u);
    ib_push(b, NVMTL_GFX11_S_491_PWS_ENABLE(1u));
    ib_push(b, w2);
    for (int i = 0; i < 5; i++) ib_push(b, 0u);
}

static void ib_release_fence64(test_ib *b)
{
    ib_hdr(b, NVMTL_GFX11_PKT3_RELEASE_MEM, 7u);
    ib_push(b, 0u); /* w1: PWS_ENABLE=0 */
    ib_push(b, NVMTL_G1_S_492_DATA_SEL(NVMTL_G1_V_492_DATA_64BIT)); /* w2 */
    for (int i = 0; i < 5; i++) ib_push(b, 0u);
}

static void ib_acquire_pws(test_ib *b)
{
    ib_hdr(b, NVMTL_GFX11_PKT3_ACQUIRE_MEM, 7u);
    ib_push(b, NVMTL_GFX11_S_581B_PWS_ENA2(1u)); /* w1 */
    for (int i = 0; i < 4; i++) ib_push(b, 0u);  /* w2..w5 */
    ib_push(b, NVMTL_GFX11_S_586B_PWS_ENA(1u));  /* w6 */
    ib_push(b, 0u);                               /* w7 */
}

enum {
    IB_F_PWS   = 1u << 0,
    IB_F_ACQ   = 1u << 1,
    IB_F_FENCE = 1u << 2,
    IB_F_GEPC  = 1u << 3,
    IB_F_ENA   = 1u << 4,
    IB_F_ADDR  = 1u << 5,
    IB_F_VS    = 1u << 6,
    IB_F_PS    = 1u << 7
};

static void build_ib(test_ib *b, uint64_t vs_va, uint64_t ps_va, uint32_t ena, uint32_t addr,
                     uint32_t ge_pc, uint32_t flags)
{
    memset(b, 0, sizeof *b);
    if (flags & IB_F_PWS) ib_release_pws(b, 0u);
    if (flags & IB_F_ACQ) ib_acquire_pws(b);
    if (flags & IB_F_FENCE) ib_release_fence64(b);
    if (flags & IB_F_GEPC) {
        const uint32_t v = ge_pc;
        ib_reg_ucfg(b, NVMTL_R_030980_GE_PC_ALLOC, &v, 1u);
    }
    if (flags & IB_F_ENA) {
        const uint32_t v = ena;
        ib_reg_ctx(b, NVMTL_R_0286CC_SPI_PS_INPUT_ENA, &v, 1u);
    }
    if (flags & IB_F_ADDR) {
        const uint32_t v = addr;
        ib_reg_ctx(b, NVMTL_R_0286D0_SPI_PS_INPUT_ADDR, &v, 1u);
    }
    if (flags & IB_F_VS) ib_shader_va(b, NVMTL_R_00B320_SPI_SHADER_PGM_LO_ES, vs_va);
    if (flags & IB_F_PS) ib_shader_va(b, NVMTL_R_00B020_SPI_SHADER_PGM_LO_PS, ps_va);
}

static const uint32_t IB_F_ALL = IB_F_PWS | IB_F_ACQ | IB_F_FENCE | IB_F_GEPC | IB_F_ENA |
                                 IB_F_ADDR | IB_F_VS | IB_F_PS;

static nvmtl_g1_exec_vs_shader exec_vs(uint64_t va, uint32_t rsrc4)
{
    nvmtl_g1_exec_vs_shader v;
    nvmtl_g1_exec_init_phase9_quad_vs(&v, va);
    v.rsrc4 = rsrc4;
    return v;
}

static nvmtl_g1_exec_ps_shader exec_ps(uint64_t va, uint32_t ena, uint32_t addr)
{
    nvmtl_g1_exec_ps_shader p;
    nvmtl_g1_exec_init_phase9_solid_ps(&p, va);
    p.spi_ps_input_ena = ena;
    p.spi_ps_input_addr = addr;
    return p;
}

/* ---- Test 1: Strict Default-OFF Runtime Gate -------------------------------------------------------------------- */

static void test_gate_strict_contract(void)
{
    nvmtl_g1_runtime_gate rg;

    /* Default OFF: unset env. */
    CHECK(nvmtl_g1_runtime_parse_gate("/usr/bin/probe", NULL, NULL, NULL, NULL, &rg) == 0,
          "gate default unset is inactive");
    CHECK(rg.active == 0 && rg.gate.effective_mode == NVMTL_G1_BACKEND_RADV &&
          (rg.gate.gate_refusal_mask & NVMTL_G1_FB_GATE_DISABLED) != 0,
          "gate default unset forces RADV + GATE_DISABLED");
    CHECK(strcmp(rg.process, "probe") == 0, "gate basename extracted");

    /* Wrong backend spellings. */
    CHECK(nvmtl_g1_runtime_parse_gate("probe", "radv", "probe", NULL, NULL, &rg) == 0 && !rg.active,
          "backend radv inactive");
    CHECK(nvmtl_g1_runtime_parse_gate("probe", "shadow", "probe", NULL, NULL, &rg) == 0 && !rg.active,
          "backend shadow inactive");
    CHECK(nvmtl_g1_runtime_parse_gate("probe", "NATIVE", "probe", NULL, NULL, &rg) == 0 && !rg.active,
          "backend NATIVE (wrong case) inactive");
    CHECK(nvmtl_g1_runtime_parse_gate("probe", "native ", "probe", NULL, NULL, &rg) == 0 && !rg.active,
          "backend trailing space inactive");

    /* Strict runtime requires an explicit non-empty allowlist match. */
    CHECK(nvmtl_g1_runtime_parse_gate("probe", "native", NULL, NULL, NULL, &rg) == 0 && !rg.active,
          "native without allowlist inactive");
    CHECK(nvmtl_g1_runtime_parse_gate("probe", "native", "", NULL, NULL, &rg) == 0 && !rg.active,
          "native with empty allowlist inactive");
    CHECK(nvmtl_g1_runtime_parse_gate("probe", "native", "other", NULL, NULL, &rg) == 0 && !rg.active,
          "native with wrong proc inactive");
    CHECK(nvmtl_g1_runtime_parse_gate("probe", "native", "probe2", NULL, NULL, &rg) == 0 && !rg.active,
          "allowlist substring does not match");
    CHECK(nvmtl_g1_runtime_parse_gate("/usr/bin/probe", "native", "other/probe", NULL, NULL, &rg) == 0 &&
          !rg.active, "allowlist requires exact basename token");

    /* Wildcards are rejected fail-closed. */
    CHECK(nvmtl_g1_runtime_parse_gate("probe", "native", "1", NULL, NULL, &rg) == 0 &&
          rg.gate.allowlist_invalid == 1 && !rg.active, "wildcard 1 rejected");
    CHECK(nvmtl_g1_runtime_parse_gate("probe", "native", "all", NULL, NULL, &rg) == 0 &&
          rg.gate.allowlist_invalid == 1 && !rg.active, "wildcard all rejected");
    CHECK(nvmtl_g1_runtime_parse_gate("probe", "native", "*", NULL, NULL, &rg) == 0 &&
          rg.gate.allowlist_invalid == 1 && !rg.active, "wildcard * rejected");
    CHECK(nvmtl_g1_runtime_parse_gate("probe", "native", "probe,*", NULL, NULL, &rg) == 0 &&
          rg.gate.allowlist_invalid == 1 && !rg.active, "mixed wildcard list rejected");

    /* Valid exact opt-in. */
    CHECK(nvmtl_g1_runtime_parse_gate("/usr/bin/probe", "native", "probe", NULL, NULL, &rg) == 1,
          "valid exact opt-in active");
    CHECK(rg.active == 1 && rg.gate.requested_mode == NVMTL_G1_BACKEND_NATIVE &&
          rg.gate.effective_mode == NVMTL_G1_BACKEND_NATIVE &&
          rg.gate.gate_refusal_mask == NVMTL_G1_FB_NONE &&
          rg.gate.n_allowed_procs == 1u && rg.gate.process_allowed == 1,
          "valid opt-in fields exact");

    /* Comma/space separated allowlist, exact match. */
    CHECK(nvmtl_g1_runtime_parse_gate("probe", "native", "foo, probe ,bar", NULL, NULL, &rg) == 1 &&
          rg.active && rg.gate.n_allowed_procs == 3u,
          "allowlist trims spaces around exact token");
    CHECK(nvmtl_g1_runtime_parse_gate("probe", "native", "probe", NULL, NULL, &rg) == 1 &&
          rg.gate.allow_g1b == 0, "allow_g1b default off");
    CHECK(nvmtl_g1_runtime_parse_gate("probe", "native", "probe", NULL, "1", &rg) == 1 &&
          rg.gate.allow_g1b == 1, "allow_g1b exact 1");
    CHECK(nvmtl_g1_runtime_parse_gate("probe", "native", "probe", NULL, "true", &rg) == 1 &&
          rg.gate.allow_g1b == 0, "allow_g1b true rejected");
    CHECK(nvmtl_g1_runtime_parse_gate("probe", "native", "probe", NULL, "0", &rg) == 1 &&
          rg.gate.allow_g1b == 0, "allow_g1b 0 rejected");

    /* Kill switch overrides a valid opt-in (exact "1" only). */
    CHECK(nvmtl_g1_runtime_parse_gate("probe", "native", "probe", "1", NULL, &rg) == 0 &&
          rg.gate.kill_switch_active == 1 && rg.gate.effective_mode == NVMTL_G1_BACKEND_RADV &&
          (rg.gate.gate_refusal_mask & NVMTL_G1_FB_GATE_DISABLED) != 0,
          "kill switch 1 overrides valid opt-in");
    CHECK(nvmtl_g1_runtime_parse_gate("probe", "native", "probe", "0", NULL, &rg) == 1,
          "kill switch 0 does not disable");
    CHECK(nvmtl_g1_runtime_parse_gate("probe", "native", "probe", "true", NULL, &rg) == 1,
          "kill switch true does not disable");

    /* Critical process needs exact allowlist entry. */
    CHECK(nvmtl_g1_runtime_parse_gate("WindowServer", "native", "WindowServer", NULL, NULL, &rg) == 1,
          "WindowServer explicit opt-in active");
    CHECK(nvmtl_g1_runtime_parse_gate("WindowServer", "native", "other", NULL, NULL, &rg) == 0,
          "WindowServer with wrong allowlist inactive");
    CHECK(nvmtl_g1_runtime_parse_gate("WindowServer", "native", NULL, NULL, NULL, &rg) == 0,
          "WindowServer without allowlist inactive");

    /* configure() caches state for enabled() fast path. */
    nvmtl_g1_runtime_configure("probe", "native", "probe", NULL, NULL, 1);
    CHECK(nvmtl_g1_runtime_enabled() == 1, "enabled() fast path active after configure");
    nvmtl_g1_runtime_gate_get(&rg);
    CHECK(rg.active == 1 && strcmp(rg.process, "probe") == 0, "gate_get snapshot active");
    nvmtl_g1_runtime_configure("probe", "native", "probe", "1", NULL, 1);
    CHECK(nvmtl_g1_runtime_enabled() == 0, "enabled() fast path disabled after kill-switch configure");
    nvmtl_g1_runtime_configure(NULL, NULL, NULL, NULL, NULL, 1);
    CHECK(nvmtl_g1_runtime_enabled() == 0, "default-off configure");
}

/* ---- Test 2: init_from_env Caching ------------------------------------------------------------------------------ */

static void test_env_init_from_env(void)
{
    const char *names[4] = {
        NVMTL_G1_ENV_RENDER_BACKEND, NVMTL_G1_ENV_ALLOW_PROC,
        NVMTL_G1_ENV_KILL_SWITCH, NVMTL_G1_ENV_ALLOW_G1B
    };
    char saved[4][256];
    int had[4];
    for (int i = 0; i < 4; i++) {
        const char *v = getenv(names[i]);
        had[i] = v ? 1 : 0;
        if (v) {
            snprintf(saved[i], sizeof saved[i], "%s", v);
            unsetenv(names[i]);
        }
    }

    const char *prog = getprogname();
    CHECK(prog && prog[0], "getprogname non-empty");

    nvmtl_g1_runtime_reset_cache();
    CHECK(nvmtl_g1_runtime_init_from_env() == 0, "init_from_env default off");

    setenv(NVMTL_G1_ENV_RENDER_BACKEND, "native", 1);
    setenv(NVMTL_G1_ENV_ALLOW_PROC, prog, 1);
    nvmtl_g1_runtime_reset_cache();
    CHECK(nvmtl_g1_runtime_init_from_env() == 1, "init_from_env valid opt-in active");
    CHECK(nvmtl_g1_runtime_enabled() == 1, "cached enabled() active");
    nvmtl_g1_runtime_gate rg;
    nvmtl_g1_runtime_gate_get(&rg);
    CHECK(rg.active == 1 && rg.gate.effective_mode == NVMTL_G1_BACKEND_NATIVE, "env gate snapshot native");

    setenv(NVMTL_G1_ENV_KILL_SWITCH, "1", 1);
    nvmtl_g1_runtime_reset_cache();
    CHECK(nvmtl_g1_runtime_init_from_env() == 0, "init_from_env kill switch overrides");
    unsetenv(NVMTL_G1_ENV_KILL_SWITCH);

    setenv(NVMTL_G1_ENV_RENDER_BACKEND, "radv", 1);
    nvmtl_g1_runtime_reset_cache();
    CHECK(nvmtl_g1_runtime_init_from_env() == 0, "init_from_env radv backend inactive");

    setenv(NVMTL_G1_ENV_RENDER_BACKEND, "native", 1);
    setenv(NVMTL_G1_ENV_ALLOW_PROC, "some_other_process", 1);
    nvmtl_g1_runtime_reset_cache();
    CHECK(nvmtl_g1_runtime_init_from_env() == 0, "init_from_env wrong proc inactive");

    for (int i = 0; i < 4; i++) {
        if (had[i]) setenv(names[i], saved[i], 1);
        else unsetenv(names[i]);
    }
    nvmtl_g1_runtime_reset_cache();
    nvmtl_g1_runtime_configure(NULL, NULL, NULL, NULL, NULL, 1);
    CHECK(nvmtl_g1_runtime_enabled() == 0, "env test restored default off");
}

/* ---- Test 3: Telemetry Counters & Formatting ------------------------------------------------------------------- */

static void test_telemetry_and_format(void)
{
    nvmtl_g1_runtime_stats st;
    nvmtl_g1_runtime_stats_reset();
    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.native_render_attempts == 0 && st.native_render_hits == 0 &&
          st.native_render_fallbacks == 0 && st.graphics_air_nir_attempts == 0 &&
          st.graphics_air_nir_hits == 0 && st.graphics_air_nir_fallbacks == 0,
          "stats reset zeroes all six counters");
    for (int i = 0; i < NVMTL_G1_FB_REASON_COUNT; i++) {
        CHECK(st.fallback_reason_hist[i] == 0ull, "stats reset zeroes histogram entry");
    }

    nvmtl_g1_runtime_note_attempt_refusal(NVMTL_G1_FB_GATE_DISABLED);
    nvmtl_g1_runtime_note_attempt_refusal(NVMTL_G1_FB_UNSUPPORTED_SHADER | NVMTL_G1_FB_NO_VMIDB_VA);
    nvmtl_g1_runtime_note_attempt_hit();
    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.native_render_attempts == 2 && st.native_render_fallbacks == 2 && st.native_render_hits == 1,
          "attempt/refusal/hit counters exact");
    CHECK(st.fallback_reason_hist[NVMTL_G1_FB_BIT_GATE_DISABLED] == 1 &&
          st.fallback_reason_hist[NVMTL_G1_FB_BIT_UNSUPPORTED_SHADER] == 1 &&
          st.fallback_reason_hist[NVMTL_G1_FB_BIT_NO_VMIDB_VA] == 1,
          "fallback histogram bits incremented");

    char buf[512];
    const size_t n = nvmtl_g1_runtime_format_stats(&st, buf, sizeof buf);
    CHECK(n > 0 && strlen(buf) == n, "format_stats returns length");
    CHECK(strstr(buf, "native_render_attempts=2") != NULL, "format attempts");
    CHECK(strstr(buf, "native_render_hits=1") != NULL, "format hits");
    CHECK(strstr(buf, "native_render_fallbacks=2") != NULL, "format fallbacks");
    CHECK(strstr(buf, "graphics_air_nir_attempts=0") != NULL, "format air attempts");
    CHECK(strstr(buf, "graphics_air_nir_hits=0") != NULL, "format air hits");
    CHECK(strstr(buf, "graphics_air_nir_fallbacks=0") != NULL, "format air fallbacks");
    CHECK(strstr(buf, "fallback_reason_hist_0=1") != NULL, "format hist bit 0");
    CHECK(strstr(buf, "fallback_reason_hist_9=1") != NULL, "format hist bit 9");
    CHECK(strstr(buf, "fallback_reason_hist_11=1") != NULL, "format hist bit 11");

    char small[24];
    (void)nvmtl_g1_runtime_format_stats(&st, small, sizeof small);
    CHECK(small[sizeof small - 1u] == '\0' || strlen(small) < sizeof small, "format truncates NUL-safe");
    CHECK(nvmtl_g1_runtime_format_stats(&st, NULL, 16u) == 0u, "format null buffer");
    CHECK(nvmtl_g1_runtime_format_stats(NULL, buf, sizeof buf) == 0u && buf[0] == '\0', "format null stats");
}

/* ---- Test 4: GFX11 Invariant 1 - NGG-VS s[0:1] Prefix + VS Metadata -------------------------------------------- */

static void test_vs_invariants(void)
{
    uint8_t isa[12];
    memset(isa, 0, sizeof isa);
    uint32_t *dw = (uint32_t *)(void *)isa;
    dw[0] = NVMTL_G1_NGG_VS_SGPR_PREFIX_DW0;
    dw[1] = 0xD3D10000u;
    dw[2] = NVMTL_GFX11_S_ENDPGM;

    nvmtl_g1_runtime_compiled_shader vs;
    fill_vs_meta(&vs);
    vs.isa = isa;
    vs.isa_bytes = (uint32_t)sizeof isa;
    vs.stage = NULLARC_AIR_NIR_STAGE_VERTEX;

    const char *err = NULL;
    CHECK(nvmtl_g1_runtime_validate_vs(&vs, &err) == 0 && err == NULL, "valid VS accepted");

    vs.wave_size = 64u;
    CHECK(nvmtl_g1_runtime_validate_vs(&vs, &err) != 0 && err != NULL, "Wave64 VS rejected");
    fill_vs_meta(&vs); vs.isa = isa; vs.isa_bytes = sizeof isa;

    dw[0] = 0x12345678u;
    CHECK(nvmtl_g1_runtime_validate_vs(&vs, &err) != 0 &&
          strstr(err ? err : "", "NGG-VS") != NULL, "missing NGG-VS s[0:1] prefix rejected");
    dw[0] = NVMTL_G1_NGG_VS_SGPR_PREFIX_DW0;

    dw[2] = 0xD3D10000u;
    CHECK(nvmtl_g1_runtime_validate_vs(&vs, &err) != 0, "VS missing s_endpgm rejected");
    dw[2] = NVMTL_GFX11_S_ENDPGM;

    vs.isa_bytes = 4u;
    CHECK(nvmtl_g1_runtime_validate_vs(&vs, &err) != 0, "VS ISA < 8 bytes rejected");
    vs.isa_bytes = 10u;
    CHECK(nvmtl_g1_runtime_validate_vs(&vs, &err) != 0, "VS misaligned ISA bytes rejected");
    vs.isa_bytes = sizeof isa;
    vs.isa = NULL;
    CHECK(nvmtl_g1_runtime_validate_vs(&vs, &err) != 0, "VS null ISA rejected");
    vs.isa = isa;

    vs.user_sgprs = 17u;
    CHECK(nvmtl_g1_runtime_validate_vs(&vs, &err) != 0, "VS user_sgprs > 16 rejected");
    vs.user_sgprs = 6u;

    vs.spi_shader_pos_format = 0u;
    CHECK(nvmtl_g1_runtime_validate_vs(&vs, &err) != 0, "VS pos_format zero rejected");
    vs.spi_shader_pos_format = 4u;

    vs.vs_param_exports = 33u;
    CHECK(nvmtl_g1_runtime_validate_vs(&vs, &err) != 0, "VS param exports > 32 rejected");
    vs.vs_param_exports = 1u;

    vs.rsrc2 = 0u; vs.scratch_bytes_per_wave = 256u;
    CHECK(nvmtl_g1_runtime_validate_vs(&vs, &err) != 0, "VS scratch without SCRATCH_EN rejected");
    vs.rsrc2 = NVMTL_G1_RSRC2_SCRATCH_EN; vs.scratch_bytes_per_wave = 0u;
    CHECK(nvmtl_g1_runtime_validate_vs(&vs, &err) != 0, "VS SCRATCH_EN with zero scratch rejected");
    vs.scratch_bytes_per_wave = 128u;
    CHECK(nvmtl_g1_runtime_validate_vs(&vs, &err) != 0, "VS scratch not 256B granular rejected");
    vs.scratch_bytes_per_wave = 256u;
    CHECK(nvmtl_g1_runtime_validate_vs(&vs, &err) == 0, "VS consistent scratch accepted");

    vs.arg_abi = 2u;
    CHECK(nvmtl_g1_runtime_validate_vs(&vs, &err) != 0, "VS invalid arg_abi rejected");
    vs.arg_abi = NULLARC_AIR_NIR_LAYOUT_ARG_TABLE;
    CHECK(nvmtl_g1_runtime_validate_vs(&vs, &err) == 0, "VS ARG_TABLE arg_abi accepted");
    vs.arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;

    vs.vs_has_attr_ring = 1u; vs.user_sgprs = 3u;
    CHECK(nvmtl_g1_runtime_validate_vs(&vs, &err) != 0, "VS attr-ring with <4 SGPRs rejected");
    vs.user_sgprs = 4u;
    CHECK(nvmtl_g1_runtime_validate_vs(&vs, &err) == 0, "VS attr-ring with 4 SGPRs accepted");

    CHECK(nvmtl_g1_runtime_validate_vs(NULL, &err) != 0, "null VS rejected");
}

/* ---- Test 5: GFX11 Invariant 2 - PS alpha_func=ALWAYS (Z_ORDER / KILL_ENABLE / discard) ------------------------- */

static void test_ps_invariants(void)
{
    uint8_t isa[12];
    uint32_t *dw = (uint32_t *)(void *)isa;
    dw[0] = 0xD3D10000u;
    dw[1] = 0xD3D10000u;
    dw[2] = NVMTL_GFX11_S_ENDPGM;

    nvmtl_g1_runtime_compiled_shader ps;
    fill_ps_meta(&ps, 0, 0);
    ps.isa = isa;
    ps.isa_bytes = (uint32_t)sizeof isa;
    ps.stage = NULLARC_AIR_NIR_STAGE_FRAGMENT;

    const char *err = NULL;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) == 0 && err == NULL, "valid solid PS accepted");

    nvmtl_g1_runtime_compiled_shader tex;
    fill_ps_meta(&tex, 1, 0);
    tex.isa = isa;
    tex.isa_bytes = sizeof isa;
    CHECK(nvmtl_g1_runtime_validate_ps(&tex, &err) == 0, "valid textured PS accepted");

    nvmtl_g1_runtime_compiled_shader disc;
    fill_ps_meta(&disc, 0, 1);
    disc.isa = isa;
    disc.isa_bytes = sizeof isa;
    CHECK(disc.db_shader_control == (NVMTL_G1_DB_SHADER_Z_ORDER_EARLY_LATE | NVMTL_G1_DB_SHADER_KILL_ENABLE) &&
          nvmtl_g1_runtime_validate_ps(&disc, &err) == 0,
          "PS with discard + KILL_ENABLE accepted");

    ps.wave_size = 64u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0, "Wave64 PS rejected");
    fill_ps_meta(&ps, 0, 0); ps.isa = isa; ps.isa_bytes = sizeof isa;

    /* Unconditional discard dword anywhere in ISA forbidden. */
    dw[1] = NVMTL_G1_UNCONDITIONAL_DISCARD_DW;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0 &&
          strstr(err ? err : "", "discard") != NULL, "PS unconditional discard dword rejected");
    dw[1] = 0xD3D10000u;

    dw[2] = 0xD3D10000u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0, "PS missing s_endpgm rejected");
    dw[2] = NVMTL_GFX11_S_ENDPGM;

    ps.user_sgprs = 17u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0, "PS user_sgprs > 16 rejected");
    ps.user_sgprs = 2u;

    /* SPI_PS_INPUT_ENA/ADDR Mesa invariant. */
    CHECK(nvmtl_g1_runtime_spi_ps_input_valid(0x00000000u) == 0, "SPI input zero invalid");
    CHECK(nvmtl_g1_runtime_spi_ps_input_valid(0x00000800u) == 0, "POS_W without PERSP invalid");
    CHECK(nvmtl_g1_runtime_spi_ps_input_valid(0x00000810u) == 0, "POS_W + LINEAR only invalid");
    CHECK(nvmtl_g1_runtime_spi_ps_input_valid(0x00000010u) == 1, "LINEAR_X valid");
    CHECK(nvmtl_g1_runtime_spi_ps_input_valid(0x00000080u) == 1, "LINE_STIPPLE valid");
    CHECK(nvmtl_g1_runtime_spi_ps_input_valid(0x00000002u) == 1, "PERSP_CENTER valid");
    CHECK(nvmtl_g1_runtime_spi_ps_input_valid(0x00000F02u) == 1, "PERSP_CENTER + POS_XYZ_W valid");
    CHECK(nvmtl_g1_runtime_spi_ps_input_valid(0x00000802u) == 1, "POS_W + PERSP_CENTER valid");
    CHECK(nvmtl_g1_runtime_spi_ps_input_valid(0x00000100u) == 0, "only POS_X bit invalid");

    ps.spi_ps_input_ena = 0u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0, "PS zero SPI_PS_INPUT_ENA rejected");
    ps.spi_ps_input_ena = 0x800u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0, "PS POS_W-without-PERSP ENA rejected");
    ps.spi_ps_input_ena = 2u;
    ps.spi_ps_input_addr = 0x800u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0, "PS POS_W-without-PERSP ADDR rejected");
    ps.spi_ps_input_addr = 2u;

    ps.spi_ps_in_control = 0x00000001u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0, "PS missing PS_W32_EN rejected");
    ps.spi_ps_in_control = 0x00008000u;

    ps.spi_shader_col_format = 0u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0, "PS col_format zero rejected");
    ps.spi_shader_col_format = 4u;

    ps.cb_shader_mask = 0u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0, "PS cb_shader_mask zero rejected");
    ps.cb_shader_mask = 0xFu;

    ps.spi_ps_input_cntl_count = NVMTL_G1_MAX_PS_INPUT_CNTL + 1u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0, "PS input cntl count > 16 rejected");
    ps.spi_ps_input_cntl_count = 0u;

    ps.rsrc2 = 0u; ps.scratch_bytes_per_wave = 256u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0, "PS scratch without SCRATCH_EN rejected");
    ps.rsrc2 = NVMTL_G1_RSRC2_SCRATCH_EN; ps.scratch_bytes_per_wave = 0u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0, "PS SCRATCH_EN with zero scratch rejected");
    ps.rsrc2 = 0u; ps.scratch_bytes_per_wave = 0u;

    ps.arg_abi = 2u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0, "PS invalid arg_abi rejected");
    ps.arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;

    ps.has_discard = 2u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0, "PS has_discard > 1 rejected");
    ps.has_discard = 0u;

    /* alpha_func=ALWAYS => Z_ORDER must be EARLY_Z_THEN_LATE_Z (0x10). */
    ps.db_shader_control = 0x00u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0 &&
          strstr(err ? err : "", "Z_ORDER") != NULL, "PS Z_ORDER=0 rejected");
    ps.db_shader_control = 0x20u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0, "PS Z_ORDER=EARLY_Z rejected");
    ps.db_shader_control = 0x30u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0, "PS Z_ORDER=LATE_Z rejected");
    ps.db_shader_control = 0x10u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) == 0, "PS Z_ORDER=EARLY_Z_THEN_LATE_Z accepted");

    /* KILL_ENABLE must match has_discard exactly. */
    ps.db_shader_control = 0x50u; ps.has_discard = 0u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0, "PS KILL_ENABLE without discard rejected");
    ps.db_shader_control = 0x10u; ps.has_discard = 1u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0, "PS discard without KILL_ENABLE rejected");
    ps.db_shader_control = 0x10u; ps.has_discard = 0u;

    /* Texture metadata consistency. */
    ps.has_textures = 0u; ps.n_textures = 1u; ps.n_samplers = 0u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0, "PS n_textures without has_textures rejected");
    ps.n_textures = 0u; ps.n_samplers = 1u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0, "PS n_samplers without has_textures rejected");
    ps.n_samplers = 0u; ps.has_textures = 1u; ps.n_textures = 0u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) != 0, "PS has_textures with zero textures rejected");
    ps.n_textures = 1u;
    CHECK(nvmtl_g1_runtime_validate_ps(&ps, &err) == 0, "PS has_textures with 1 texture accepted");

    CHECK(nvmtl_g1_runtime_validate_ps(NULL, &err) != 0, "null PS rejected");
}

/* ---- Test 6: GFX11 Invariant 3 & 5 - GE_PC_ALLOC + SPI_PS_INPUT_ENA/ADDR in emitted IB -------------------------- */

static void test_ge_pc_alloc_and_ib_invariants(void)
{
    uint32_t v = 0u;
    CHECK(nvmtl_g1_runtime_expected_ge_pc_alloc(0u, &v) == 0 && v == 0u, "GE_PC_ALLOC late_alloc=0 => 0");
    CHECK(nvmtl_g1_runtime_expected_ge_pc_alloc(0x03800001u, &v) == 0 && v == 0u,
          "GE_PC_ALLOC phase9 rsrc4 late_alloc=0 => 0");
    const uint32_t exp_nonzero = NVMTL_S_030980_OVERSUB_EN(1u) | NVMTL_S_030980_NUM_PC_LINES(255u);
    CHECK(exp_nonzero == 0x1FFu, "GE_PC_ALLOC expected encoding 0x1FF");
    CHECK(nvmtl_g1_runtime_expected_ge_pc_alloc(0x00010000u, &v) == 0 && v == exp_nonzero,
          "GE_PC_ALLOC late_alloc=1 => 0x1FF");
    CHECK(nvmtl_g1_runtime_expected_ge_pc_alloc(0x007F0000u, &v) == 0 && v == exp_nonzero,
          "GE_PC_ALLOC late_alloc=0x7F => 0x1FF");
    CHECK(nvmtl_g1_runtime_expected_ge_pc_alloc(0u, NULL) != 0, "GE_PC_ALLOC null out rejected");

    const uint64_t vs_va = T_VS_ISA_VA;
    const uint64_t ps_va = T_SOLID_PS_VA;
    const uint32_t ena = 0x2u, addr = 0x2u;
    nvmtl_g1_exec_vs_shader vsx = exec_vs(vs_va, 0x03800001u);
    nvmtl_g1_exec_ps_shader psx = exec_ps(ps_va, ena, addr);
    const char *err = NULL;
    test_ib ib;

    build_ib(&ib, vs_va, ps_va, ena, addr, 0u, IB_F_ALL);
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(ib.dw, ib.n, &vsx, &psx, &err) == 0 && err == NULL,
          "valid IB passes all invariants (late_alloc=0)");

    /* Nonzero late_alloc expects GE_PC_ALLOC=0x1FF. */
    nvmtl_g1_exec_vs_shader vsx_late = exec_vs(vs_va, 0x00010000u);
    build_ib(&ib, vs_va, ps_va, ena, addr, exp_nonzero, IB_F_ALL);
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(ib.dw, ib.n, &vsx_late, &psx, &err) == 0,
          "valid IB with late_alloc=1 and GE_PC_ALLOC=0x1FF accepted");

    /* GE_PC_ALLOC mismatches derived vs->rsrc4. */
    build_ib(&ib, vs_va, ps_va, ena, addr, exp_nonzero, IB_F_ALL);
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(ib.dw, ib.n, &vsx, &psx, &err) != 0 &&
          strstr(err ? err : "", "GE_PC_ALLOC") != NULL,
          "GE_PC_ALLOC mismatch for late_alloc=0 rejected");
    build_ib(&ib, vs_va, ps_va, ena, addr, 0u, IB_F_ALL);
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(ib.dw, ib.n, &vsx_late, &psx, &err) != 0,
          "GE_PC_ALLOC mismatch for late_alloc=1 rejected");
    build_ib(&ib, vs_va, ps_va, ena, addr, 0u, IB_F_ALL & ~IB_F_GEPC);
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(ib.dw, ib.n, &vsx, &psx, &err) != 0 &&
          strstr(err ? err : "", "GE_PC_ALLOC") != NULL,
          "missing GE_PC_ALLOC rejected");

    /* SPI_PS_INPUT_ENA / ADDR valid + matching metadata. */
    build_ib(&ib, vs_va, ps_va, 0u, addr, 0u, IB_F_ALL);
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(ib.dw, ib.n, &vsx, &psx, &err) != 0,
          "IB SPI_PS_INPUT_ENA=0 rejected");
    build_ib(&ib, vs_va, ps_va, 0x800u, addr, 0u, IB_F_ALL);
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(ib.dw, ib.n, &vsx, &psx, &err) != 0,
          "IB SPI_PS_INPUT_ENA POS_W-without-PERSP rejected");
    build_ib(&ib, vs_va, ps_va, 0x4u, addr, 0u, IB_F_ALL);
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(ib.dw, ib.n, &vsx, &psx, &err) != 0 &&
          strstr(err ? err : "", "does not match") != NULL,
          "IB SPI_PS_INPUT_ENA mismatch metadata rejected");
    build_ib(&ib, vs_va, ps_va, ena, 0u, 0u, IB_F_ALL);
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(ib.dw, ib.n, &vsx, &psx, &err) != 0,
          "IB SPI_PS_INPUT_ADDR=0 rejected");
    build_ib(&ib, vs_va, ps_va, ena, addr, 0u, IB_F_ALL & ~IB_F_ENA);
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(ib.dw, ib.n, &vsx, &psx, &err) != 0,
          "missing SPI_PS_INPUT_ENA rejected");
    build_ib(&ib, vs_va, ps_va, ena, addr, 0u, IB_F_ALL & ~IB_F_ADDR);
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(ib.dw, ib.n, &vsx, &psx, &err) != 0,
          "missing SPI_PS_INPUT_ADDR rejected");

    /* VS/PS shader VAs: 256B alignment + metadata match. */
    build_ib(&ib, vs_va + 0x100u, ps_va, ena, addr, 0u, IB_F_ALL);
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(ib.dw, ib.n, &vsx, &psx, &err) != 0 &&
          strstr(err ? err : "", "VS shader VA") != NULL, "VS VA mismatch rejected");
    build_ib(&ib, vs_va, ps_va + 0x100u, ena, addr, 0u, IB_F_ALL);
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(ib.dw, ib.n, &vsx, &psx, &err) != 0,
          "PS VA mismatch rejected");
    build_ib(&ib, vs_va, ps_va, ena, addr, 0u, IB_F_ALL & ~IB_F_VS);
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(ib.dw, ib.n, &vsx, &psx, &err) != 0,
          "missing VS VA rejected");
    build_ib(&ib, vs_va, ps_va, ena, addr, 0u, IB_F_ALL & ~IB_F_PS);
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(ib.dw, ib.n, &vsx, &psx, &err) != 0,
          "missing PS VA rejected");

    /* Unaligned VAs in IB rejected (even if metadata matches). */
    const uint64_t vs_unaligned = 0x000100010040ull;
    nvmtl_g1_exec_vs_shader vsx_unaligned = exec_vs(vs_unaligned, 0x03800001u);
    build_ib(&ib, vs_unaligned, ps_va, ena, addr, 0u, IB_F_ALL);
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(ib.dw, ib.n, &vsx_unaligned, &psx, &err) != 0,
          "unaligned VS VA in IB rejected");
    const uint64_t ps_unaligned = 0x000100011040ull;
    nvmtl_g1_exec_ps_shader psx_unaligned = exec_ps(ps_unaligned, ena, addr);
    build_ib(&ib, vs_va, ps_unaligned, ena, addr, 0u, IB_F_ALL);
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(ib.dw, ib.n, &vsx, &psx_unaligned, &err) != 0,
          "unaligned PS VA in IB rejected");

    /* Split RELEASE_MEM invariant is part of validate_ib_invariants. */
    build_ib(&ib, vs_va, ps_va, ena, addr, 0u, IB_F_ALL & ~IB_F_PWS);
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(ib.dw, ib.n, &vsx, &psx, &err) != 0,
          "validate_ib_invariants enforces split RELEASE_MEM");

    /* Null / malformed. */
    build_ib(&ib, vs_va, ps_va, ena, addr, 0u, IB_F_ALL);
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(NULL, ib.n, &vsx, &psx, &err) != 0, "null IB rejected");
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(ib.dw, 0u, &vsx, &psx, &err) != 0, "empty IB rejected");
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(ib.dw, ib.n, NULL, &psx, &err) != 0, "null VS meta rejected");
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(ib.dw, ib.n, &vsx, NULL, &err) != 0, "null PS meta rejected");
    test_ib trunc;
    trunc.dw[0] = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_SH_REG, 10u);
    trunc.n = 2u;
    CHECK(nvmtl_g1_runtime_validate_ib_invariants(trunc.dw, trunc.n, &vsx, &psx, &err) != 0,
          "truncated packet rejected");
}

/* ---- Test 7: GFX11 Invariant 4 - Split PWS vs 64-bit Fence RELEASE_MEM ------------------------------------------ */

static void test_release_mem_split(void)
{
    const char *err = NULL;
    test_ib ib;

    /* Valid: PWS release -> PWS acquire -> 64-bit fence release. */
    memset(&ib, 0, sizeof ib);
    ib_release_pws(&ib, 0u);
    ib_acquire_pws(&ib);
    ib_release_fence64(&ib);
    CHECK(nvmtl_g1_runtime_check_release_mem_split(ib.dw, ib.n, &err) == 0 && err == NULL,
          "split PWS release + PWS acquire + 64-bit fence accepted");

    /* Valid: PWS release alone. */
    memset(&ib, 0, sizeof ib);
    ib_release_pws(&ib, 0u);
    CHECK(nvmtl_g1_runtime_check_release_mem_split(ib.dw, ib.n, &err) == 0,
          "PWS release alone accepted");

    /* PWS release must have w2..w7 == 0 (no combined PWS + data/fence). */
    memset(&ib, 0, sizeof ib);
    ib_release_pws(&ib, 1u);
    CHECK(nvmtl_g1_runtime_check_release_mem_split(ib.dw, ib.n, &err) != 0 &&
          strstr(err ? err : "", "PWS RELEASE_MEM") != NULL,
          "PWS release with nonzero w2 rejected");
    for (int w = 3; w <= 7; w++) {
        memset(&ib, 0, sizeof ib);
        ib_hdr(&ib, NVMTL_GFX11_PKT3_RELEASE_MEM, 7u);
        ib_push(&ib, NVMTL_GFX11_S_491_PWS_ENABLE(1u));
        for (int j = 2; j <= 7; j++) ib_push(&ib, j == w ? 0x100u : 0u);
        CHECK(nvmtl_g1_runtime_check_release_mem_split(ib.dw, ib.n, &err) != 0,
              "PWS release with nonzero w3..w7 rejected");
    }

    /* 64-bit fence without prior PWS release rejected. */
    memset(&ib, 0, sizeof ib);
    ib_release_fence64(&ib);
    CHECK(nvmtl_g1_runtime_check_release_mem_split(ib.dw, ib.n, &err) != 0 &&
          strstr(err ? err : "", "64-bit fence") != NULL,
          "64-bit fence without PWS release rejected");

    /* 64-bit fence after PWS release but without PWS acquire rejected. */
    memset(&ib, 0, sizeof ib);
    ib_release_pws(&ib, 0u);
    ib_release_fence64(&ib);
    CHECK(nvmtl_g1_runtime_check_release_mem_split(ib.dw, ib.n, &err) != 0 &&
          strstr(err ? err : "", "ACQUIRE_MEM") != NULL,
          "64-bit fence without intervening PWS acquire rejected");

    /* PWS acquire before release does not satisfy ordering for fence after release. */
    memset(&ib, 0, sizeof ib);
    ib_acquire_pws(&ib);
    ib_release_pws(&ib, 0u);
    ib_release_fence64(&ib);
    CHECK(nvmtl_g1_runtime_check_release_mem_split(ib.dw, ib.n, &err) != 0,
          "PWS acquire before release rejected for later fence");

    /* Missing PWS release entirely. */
    memset(&ib, 0, sizeof ib);
    ib_hdr(&ib, NVMTL_GFX11_PKT3_NOP, 1u);
    ib_push(&ib, 0u);
    CHECK(nvmtl_g1_runtime_check_release_mem_split(ib.dw, ib.n, &err) != 0 &&
          strstr(err ? err : "", "missing PWS RELEASE_MEM") != NULL,
          "missing PWS release rejected");

    /* Short RELEASE_MEM / ACQUIRE_MEM and truncated packets. */
    memset(&ib, 0, sizeof ib);
    ib_hdr(&ib, NVMTL_GFX11_PKT3_RELEASE_MEM, 3u);
    ib_push(&ib, NVMTL_GFX11_S_491_PWS_ENABLE(1u));
    ib_push(&ib, 0u); ib_push(&ib, 0u);
    CHECK(nvmtl_g1_runtime_check_release_mem_split(ib.dw, ib.n, &err) != 0, "short RELEASE_MEM rejected");

    memset(&ib, 0, sizeof ib);
    ib_release_pws(&ib, 0u);
    ib_hdr(&ib, NVMTL_GFX11_PKT3_ACQUIRE_MEM, 3u);
    ib_push(&ib, NVMTL_GFX11_S_581B_PWS_ENA2(1u));
    ib_push(&ib, 0u); ib_push(&ib, 0u);
    CHECK(nvmtl_g1_runtime_check_release_mem_split(ib.dw, ib.n, &err) != 0, "short ACQUIRE_MEM rejected");

    memset(&ib, 0, sizeof ib);
    ib.dw[0] = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_RELEASE_MEM, 7u);
    ib.n = 2u;
    CHECK(nvmtl_g1_runtime_check_release_mem_split(ib.dw, ib.n, &err) != 0, "truncated RELEASE_MEM rejected");

    CHECK(nvmtl_g1_runtime_check_release_mem_split(NULL, 10u, &err) != 0, "null IB split check rejected");
    CHECK(nvmtl_g1_runtime_check_release_mem_split(ib.dw, 0u, &err) != 0, "empty IB split check rejected");
}

/* ---- Test 8: Graphics ABI v2 Compiler Hook + Telemetry ---------------------------------------------------------- */

static void test_compiler_hook_and_stats(void)
{
    mock_compile_ctx mc;
    memset(&mc, 0, sizeof mc);
    nvmtl_g1_runtime_set_graphics_compiler_hook(mock_compile_graphics, &mc);
    nvmtl_g1_runtime_configure("probe", "native", "probe", NULL, NULL, 1);

    nvmtl_g1_runtime_stats st;
    nvmtl_g1_runtime_compiled_shader out;

    CHECK(nvmtl_g1_runtime_compile_graphics_air("air:vs", NULLARC_AIR_NIR_STAGE_VERTEX, 0, &out) == 0,
          "compiler hook VS success");
    CHECK(mc.calls == 1 && mc.vs_calls == 1 && out.stage == NULLARC_AIR_NIR_STAGE_VERTEX &&
          out.isa != NULL && out.isa_bytes == 12u && out.user_sgprs == 6u,
          "compiler hook VS metadata copied");
    nvmtl_g1_runtime_compiled_shader_free(&out);
    CHECK(out.isa == NULL && out.isa_bytes == 0u, "compiled_shader_free zeroes struct");

    CHECK(nvmtl_g1_runtime_compile_graphics_air("air:ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, 0, &out) == 0,
          "compiler hook solid PS success");
    CHECK(mc.solid_calls == 1 && mc.last_allow_textures == 0 && out.has_textures == 0u,
          "solid PS compiled with allow_textures=0");
    nvmtl_g1_runtime_compiled_shader_free(&out);

    CHECK(nvmtl_g1_runtime_compile_graphics_air("air:ps-tex", NULLARC_AIR_NIR_STAGE_FRAGMENT, 1, &out) == 0,
          "compiler hook textured PS success");
    CHECK(mc.tex_calls == 1 && mc.last_allow_textures == 1 && out.has_textures == 1u &&
          out.n_textures == 1u && out.n_samplers == 1u,
          "textured PS compiled with allow_textures=1");
    nvmtl_g1_runtime_compiled_shader_free(&out);

    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.graphics_air_nir_attempts == 3 && st.graphics_air_nir_hits == 3 &&
          st.graphics_air_nir_fallbacks == 0,
          "graphics_air_nir telemetry counts 3 hits");

    /* Invalid inputs fail closed and count air fallbacks. */
    CHECK(nvmtl_g1_runtime_compile_graphics_air(NULL, NULLARC_AIR_NIR_STAGE_VERTEX, 0, &out) != 0,
          "null AIR rejected");
    CHECK(nvmtl_g1_runtime_compile_graphics_air("", NULLARC_AIR_NIR_STAGE_VERTEX, 0, &out) != 0,
          "empty AIR rejected");
    CHECK(nvmtl_g1_runtime_compile_graphics_air("air", 99u, 0, &out) != 0, "invalid stage rejected");
    CHECK(nvmtl_g1_runtime_compile_graphics_air("air", NULLARC_AIR_NIR_STAGE_VERTEX, 0, NULL) != 0,
          "null out rejected");

    /* Hook failure. */
    mc.fail = 1;
    CHECK(nvmtl_g1_runtime_compile_graphics_air("air:vs", NULLARC_AIR_NIR_STAGE_VERTEX, 0, &out) != 0,
          "hook failure rejected");
    mc.fail = 0;

    /* Hook returns invalid VS/PS metadata -> validator rejects. */
    mc.bad_vs = 1;
    CHECK(nvmtl_g1_runtime_compile_graphics_air("air:vs", NULLARC_AIR_NIR_STAGE_VERTEX, 0, &out) != 0,
          "invalid VS from hook rejected by invariant validator");
    mc.bad_vs = 0;
    mc.bad_ps = 1;
    CHECK(nvmtl_g1_runtime_compile_graphics_air("air:ps", NULLARC_AIR_NIR_STAGE_FRAGMENT, 0, &out) != 0,
          "invalid PS from hook rejected by invariant validator");
    mc.bad_ps = 0;

    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.graphics_air_nir_attempts == 10 && st.graphics_air_nir_hits == 3 &&
          st.graphics_air_nir_fallbacks == 7,
          "graphics_air_nir attempts/hits/fallbacks exact");

    /* Default hook (no injected fn): default OFF with NVMTL_AIR_GRAPHICS_COMPILER unset => fail closed. */
    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    const char *saved = getenv("NVMTL_AIR_GRAPHICS_COMPILER");
    char saved_copy[128];
    int had = 0;
    if (saved) {
        had = 1;
        snprintf(saved_copy, sizeof saved_copy, "%s", saved);
    }
    unsetenv("NVMTL_AIR_GRAPHICS_COMPILER");
    CHECK(nvmtl_g1_runtime_compile_graphics_air("air:vs", NULLARC_AIR_NIR_STAGE_VERTEX, 0, &out) != 0,
          "default hook fails closed when compiler env unset");
    if (had) setenv("NVMTL_AIR_GRAPHICS_COMPILER", saved_copy, 1);
    else unsetenv("NVMTL_AIR_GRAPHICS_COMPILER");

    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    nvmtl_g1_runtime_configure(NULL, NULL, NULL, NULL, NULL, 1);
}

/* ---- Test 9: Capture State Helpers ------------------------------------------------------------------------------ */

static void test_capture_state_helpers(void)
{
    nvmtl_g1_runtime_capture *cap = nvmtl_g1_runtime_capture_create();
    CHECK(cap != NULL, "capture_create");
    CHECK(nvmtl_g1_runtime_capture_has_draws(cap) == 0, "new capture has no draws");
    CHECK(nvmtl_g1_runtime_capture_ineligible_mask(cap) == 0ull, "new capture eligible mask zero");
    CHECK(nvmtl_g1_runtime_capture_native_buf_count(cap) == 0u, "new capture zero native bufs");
    CHECK(nvmtl_g1_runtime_capture_native_buf_at(cap, 0u, NULL, NULL, NULL) != 0, "native_buf_at oob");

    /* Pass info. */
    nvmtl_g1_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 128u, 64u, 1u, 0, 0);
    nvmtl_g1_runtime_capture_set_raster_flags(cap, 0, 0);
    nvmtl_g1_runtime_capture_set_depth_stencil(cap, 0, 0, 0);
    nvmtl_g1_viewport vp;
    memset(&vp, 0, sizeof vp); vp.width = 128.0f; vp.height = 64.0f; vp.zfar = 1.0f;
    nvmtl_g1_runtime_capture_set_viewport(cap, &vp);
    nvmtl_g1_scissor sc;
    memset(&sc, 0, sizeof sc); sc.width = 128u; sc.height = 64u;
    nvmtl_g1_runtime_capture_set_scissor(cap, &sc);

    /* Frag texture stats: 2 textures including A8 mask => has_mask=1. */
    nvmtl_g1_surface_desc t0 = make_surface(11u, 64u, 64u, NVMTL_G1_FMT_BGRA8_UNORM, T_TEX_VA, T_TEX_VA_A, 0);
    nvmtl_g1_surface_desc t1 = make_surface(12u, 64u, 64u, NVMTL_G1_FMT_A8_UNORM, T_TEX_VA + 0x10000ull, T_TEX_VA_A + 0x10000ull, 0);
    nvmtl_g1_runtime_capture_set_frag_texture(cap, 0u, &t0);
    nvmtl_g1_runtime_capture_set_frag_texture(cap, 1u, &t1);
    uint32_t ntex = 0u; int has_mask = 0;
    nvmtl_g1_runtime_capture_frag_tex_stats(cap, &ntex, &has_mask);
    CHECK(ntex == 2u && has_mask == 1, "frag_tex_stats counts 2 + A8 mask");
    nvmtl_g1_runtime_capture_set_frag_texture(cap, 1u, NULL);
    nvmtl_g1_runtime_capture_frag_tex_stats(cap, &ntex, &has_mask);
    CHECK(ntex == 1u && has_mask == 0, "frag_tex_stats null clears slot");

    /* OOB texture/sampler slots latch ineligible bits. */
    nvmtl_g1_runtime_capture_set_frag_texture(cap, NVMTL_G1_MAX_FRAG_TEXTURES, &t0);
    CHECK((nvmtl_g1_runtime_capture_ineligible_mask(cap) & NVMTL_G1_FB_UNSUPPORTED_LAYOUT) != 0,
          "frag texture OOB slot latches UNSUPPORTED_LAYOUT");
    nvmtl_g1_sampler_desc samp;
    memset(&samp, 0, sizeof samp);
    samp.min_filter = NVMTL_G1_FILTER_NEAREST;
    samp.mag_filter = NVMTL_G1_FILTER_NEAREST;
    samp.address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    samp.address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    samp.max_anisotropy = 1u;
    nvmtl_g1_runtime_capture_set_frag_sampler(cap, NVMTL_G1_MAX_FRAG_SAMPLERS, &samp);
    CHECK((nvmtl_g1_runtime_capture_ineligible_mask(cap) & NVMTL_G1_FB_UNSUPPORTED_SAMPLER) != 0,
          "frag sampler OOB slot latches UNSUPPORTED_SAMPLER");

    /* Vertex/fragment buffer OOB slot latches ineligible. */
    nvmtl_g1_runtime_capture_set_vertex_buffer(cap, NVMTL_G1_MAX_VERTEX_BUFFERS, T_VS_UBO_VA, T_VS_UBO_VA_A, NULL, 4096u, 0u);
    CHECK((nvmtl_g1_runtime_capture_ineligible_mask(cap) & NVMTL_G1_FB_UNSUPPORTED_LAYOUT) != 0,
          "vertex buffer OOB slot latches UNSUPPORTED_LAYOUT");

    /* Native buffer dedupe by pointer + count/at. */
    nvmtl_g1_runtime_capture *cap2 = nvmtl_g1_runtime_capture_create();
    int dummy1 = 0, dummy2 = 0;
    nvmtl_g1_runtime_capture_set_vertex_buffer(cap2, 0u, T_VS_UBO_VA, T_VS_UBO_VA_A, &dummy1, 4096u, 0u);
    nvmtl_g1_runtime_capture_set_vertex_buffer(cap2, 1u, T_PS_UBO_VA, T_PS_UBO_VA_A, &dummy1, 4096u, 0u);
    nvmtl_g1_runtime_capture_set_fragment_buffer(cap2, 0u, T_PS_UBO_VA, T_PS_UBO_VA_A, &dummy2, 4096u, 0u);
    CHECK(nvmtl_g1_runtime_capture_native_buf_count(cap2) == 2u, "native buf dedupe by pointer");
    void *nb = NULL; uint64_t nva = 0ull, nsz = 0ull;
    CHECK(nvmtl_g1_runtime_capture_native_buf_at(cap2, 0u, &nb, &nva, &nsz) == 0 &&
          nb == &dummy1 && nva == T_VS_UBO_VA && nsz == 4096u,
          "native_buf_at returns first pointer/va/size");
    CHECK(nvmtl_g1_runtime_capture_native_buf_at(cap2, 1u, &nb, &nva, &nsz) == 0 && nb == &dummy2,
          "native_buf_at returns second pointer");
    CHECK(nvmtl_g1_runtime_capture_native_buf_at(cap2, 2u, &nb, &nva, &nsz) != 0, "native_buf_at oob index");

    /* Poison collection: color0 + texture + buffer ranges, dedupe, overflow. */
    nvmtl_g1_runtime_capture *cap3 = nvmtl_g1_runtime_capture_create();
    nvmtl_g1_color_attachment_desc ca;
    memset(&ca, 0, sizeof ca);
    ca.surface = make_surface(21u, 64u, 64u, NVMTL_G1_FMT_BGRA8_UNORM, T_RT_VA, T_RT_VA_A, 0);
    ca.load_action = NVMTL_G1_LOAD_DONT_CARE;
    ca.store_action = NVMTL_G1_STORE_STORE;
    nvmtl_g1_runtime_capture_set_color0(cap3, &ca);
    nvmtl_g1_runtime_capture_set_frag_texture(cap3, 0u, &t0);
    nvmtl_g1_runtime_capture_set_vertex_buffer(cap3, 0u, T_VS_UBO_VA, T_VS_UBO_VA_A, NULL, 4096u, 0u);
    uint64_t pva[NVMTL_G1_RUNTIME_MAX_POISON];
    uint64_t psz[NVMTL_G1_RUNTIME_MAX_POISON];
    const int np = nvmtl_g1_runtime_capture_poison(cap3, pva, psz, NVMTL_G1_RUNTIME_MAX_POISON);
    CHECK(np == 3, "poison collects color0 + texture + buffer");
    CHECK(nvmtl_g1_runtime_capture_poison(cap3, pva, psz, 2u) == -1, "poison max too small rejected");
    CHECK(nvmtl_g1_runtime_capture_poison(cap3, NULL, NULL, NVMTL_G1_RUNTIME_MAX_POISON) == -1,
          "poison null arrays with entries rejected");
    /* Dedupe same range via repeated texture set. */
    nvmtl_g1_runtime_capture_set_frag_texture(cap3, 0u, &t0);
    CHECK(nvmtl_g1_runtime_capture_poison(cap3, pva, psz, NVMTL_G1_RUNTIME_MAX_POISON) == 3,
          "poison dedupes identical ranges");

    /* Ineligible latch + visibility/counter + store action + finalized guard. */
    nvmtl_g1_runtime_capture_note_ineligible(cap2, NVMTL_G1_FB_VISIBILITY_OR_QUERY);
    CHECK((nvmtl_g1_runtime_capture_ineligible_mask(cap2) & NVMTL_G1_FB_VISIBILITY_OR_QUERY) != 0,
          "note_ineligible latches mask");
    nvmtl_g1_runtime_capture_note_visibility_or_counter(cap2, 1, 0);
    CHECK((nvmtl_g1_runtime_capture_ineligible_mask(cap2) & NVMTL_G1_FB_VISIBILITY_OR_QUERY) != 0,
          "visibility note latches VISIBILITY_OR_QUERY");
    nvmtl_g1_runtime_capture_note_visibility_or_counter(cap2, 0, 1);
    CHECK((nvmtl_g1_runtime_capture_ineligible_mask(cap2) & NVMTL_G1_FB_VISIBILITY_OR_QUERY) != 0,
          "counter sample note latches VISIBILITY_OR_QUERY");
    nvmtl_g1_runtime_capture_note_store_action0(cap2, NVMTL_G1_STORE_STORE_AND_RESOLVE);
    nvmtl_g1_runtime_capture_record_draw(cap2, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 3u, 1u, 0ull, 0ull, 0ull, 0ull);
    CHECK(nvmtl_g1_runtime_capture_has_draws(cap2) == 1, "has_draws true after record_draw");
    nvmtl_g1_runtime_capture_end(cap2);
    nvmtl_g1_runtime_capture_record_draw(cap2, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 3u, 1u, 0ull, 0ull, 0ull, 0ull);
    nvmtl_g1_runtime_capture_set_viewport(cap2, NULL);
    nvmtl_g1_runtime_capture_set_pass_info(cap2, 0u, 0, 0, 0, 0u, 0u, 0u, 0, 0);
    CHECK(nvmtl_g1_runtime_capture_has_draws(cap2) == 1, "finalized capture ignores further draws");
    CHECK(nvmtl_g1_runtime_capture_poison(NULL, pva, psz, 8u) == -1, "poison null capture rejected");
    CHECK(nvmtl_g1_runtime_capture_has_draws(NULL) == 0, "has_draws null capture");
    CHECK(nvmtl_g1_runtime_capture_ineligible_mask(NULL) == NVMTL_G1_FB_NULL_OR_MALFORMED,
          "ineligible_mask null capture");
    CHECK(nvmtl_g1_runtime_capture_native_buf_count(NULL) == 0u, "native_buf_count null capture");

    nvmtl_g1_runtime_capture_destroy(cap);
    nvmtl_g1_runtime_capture_destroy(cap2);
    nvmtl_g1_runtime_capture_destroy(cap3);
    nvmtl_g1_runtime_capture_destroy(NULL);
}

/* ---- Test 10: Encode & Submit - Default OFF, Solid/Textured Hits, Fail-Closed Fallbacks ------------------------- */

static void test_encode_and_submit(void)
{
    mock_compile_ctx mc;
    mock_io_ctx mio;
    memset(&mc, 0, sizeof mc);
    memset(&mio, 0, sizeof mio);
    nvmtl_g1_runtime_set_graphics_compiler_hook(mock_compile_graphics, &mc);

    uint8_t set0[16384];
    memset(set0, 0xAA, sizeof set0);

    nvmtl_g1_runtime_submit_io io = make_io(&mio, set0, sizeof set0);
    nvmtl_g1_runtime_submit_result res;
    nvmtl_g1_runtime_stats st;

    /* (a) Default OFF: no submission, GATE_DISABLED counted. */
    nvmtl_g1_runtime_configure("probe", NULL, NULL, NULL, NULL, 1);
    nvmtl_g1_runtime_capture *cap = make_capture(0, NVMTL_G1_FMT_BGRA8_UNORM, 0);
    CHECK(cap != NULL, "make solid capture");
    memset(&mio, 0, sizeof mio);
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io, &res) != 0, "default OFF refuses encode/submit");
    CHECK(mio.submit_calls == 0 && mio.register_calls == 0 && mio.scratch_calls == 0,
          "default OFF performs zero callbacks");
    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.native_render_attempts == 1 && st.native_render_fallbacks == 1 &&
          st.native_render_hits == 0 &&
          st.fallback_reason_hist[NVMTL_G1_FB_BIT_GATE_DISABLED] == 1,
          "default OFF telemetry GATE_DISABLED");
    CHECK(st.graphics_air_nir_attempts == 0, "default OFF never invokes graphics compiler");
    nvmtl_g1_runtime_capture_destroy(cap);

    /* (b) Valid opt-in solid quad hits IP_GFX encode path. */
    nvmtl_g1_runtime_configure("probe", "native", "probe", NULL, NULL, 1);
    cap = make_capture(0, NVMTL_G1_FMT_BGRA8_UNORM, 0);
    memset(&mio, 0, sizeof mio);
    memset(set0, 0xAA, sizeof set0);
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io, &res) == 0, "solid quad native encode/submit succeeds");
    CHECK(mio.submit_calls == 1 && mio.register_calls == 2 && mio.scratch_calls == 1,
          "solid hit registers VS+PS, allocates scratch, submits once");
    CHECK(mio.last_tail0 == NVMTL_PM4_VERIFIED_CLEAR_NOP && mio.last_tail1 == NVMTL_PM4_VERIFIED_CLEAR_NOP,
          "solid IB ends with two verified tail NOPs");
    CHECK(res.seqno == 1ull && res.draws_emitted == 1u && res.ib_dwords == mio.last_ib_dwords &&
          res.ib_dwords > 2u, "solid submit result populated");
    CHECK(mio.n_poison >= 3u, "solid submit carries VMID A poison ranges");
    CHECK(res.set0_bytes_written == 0u, "solid draw writes no Set-0 descriptors");
    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.native_render_attempts == 1 && st.native_render_hits == 1 &&
          st.native_render_fallbacks == 0, "solid hit telemetry attempts/hits/fallbacks");
    CHECK(st.graphics_air_nir_attempts == 2 && st.graphics_air_nir_hits == 2 &&
          st.graphics_air_nir_fallbacks == 0, "solid hit compiles VS+PS via Graphics ABI v2");
    CHECK(mc.vs_calls == 1 && mc.solid_calls == 1 && mc.tex_calls == 0, "solid hit compiler calls exact");
    nvmtl_g1_runtime_capture_destroy(cap);

    /* (c) Valid opt-in textured quad hits with Set-0 T#/S# payload. */
    cap = make_capture(1, NVMTL_G1_FMT_BGRA8_UNORM, 0);
    memset(&mio, 0, sizeof mio);
    memset(set0, 0xAA, sizeof set0);
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io, &res) == 0, "textured quad native encode/submit succeeds");
    CHECK(mio.submit_calls == 1 && mio.register_calls == 2, "textured hit registers VS+PS");
    CHECK(res.set0_bytes_written == 64u, "textured hit writes 64-byte Set-0 T#+S# slot");
    int any_t = 0, any_s = 0;
    for (int i = 0; i < 32; i++) if (set0[i] != 0) any_t = 1;
    for (int i = 32; i < 48; i++) if (set0[i] != 0) any_s = 1;
    CHECK(any_t && any_s, "Set-0 slot contains nonzero T# and S# descriptors");
    CHECK(mc.tex_calls == 1 && mc.last_allow_textures == 1, "textured PS compiled with allow_textures=1");
    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.native_render_hits == 2 && st.graphics_air_nir_hits == 4 &&
          st.graphics_air_nir_attempts == 4, "textured hit telemetry");
    nvmtl_g1_runtime_capture_destroy(cap);

    /* (d) Fail-closed fallback matrix (each must perform zero submissions). */
    nvmtl_g1_runtime_configure("probe", "native", "probe", NULL, NULL, 1);

    /* Unsupported format (G1b RGBA16F with allow_g1b=0). */
    nvmtl_g1_runtime_stats_reset();
    memset(&mio, 0, sizeof mio);
    cap = make_capture(0, NVMTL_G1_FMT_RGBA16_FLOAT, 0);
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io, &res) != 0 && mio.submit_calls == 0,
          "unsupported RT format falls back");
    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.native_render_attempts == 1 && st.native_render_fallbacks == 1 &&
          st.fallback_reason_hist[NVMTL_G1_FB_BIT_UNSUPPORTED_FMT] == 1,
          "unsupported format fallback reason UNSUPPORTED_FMT");
    nvmtl_g1_runtime_capture_destroy(cap);

    /* G1b format with NVMTL_RENDER_ALLOW_G1B=1 still stays fail-closed on the G1a runtime. */
    nvmtl_g1_runtime_configure("probe", "native", "probe", NULL, "1", 1);
    memset(&mio, 0, sizeof mio);
    cap = make_capture(0, NVMTL_G1_FMT_RGBA16_FLOAT, 0);
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io, &res) != 0 && mio.submit_calls == 0,
          "G1b format with allow_g1b=1 still falls back on G1a runtime");
    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.fallback_reason_hist[NVMTL_G1_FB_BIT_UNSUPPORTED_FMT] == 1,
          "G1b format fallback reason UNSUPPORTED_FMT");
    nvmtl_g1_runtime_capture_destroy(cap);
    nvmtl_g1_runtime_configure("probe", "native", "probe", NULL, NULL, 1);

    /* Load-clear requires clear draw => unsupported in this runtime slice. */
    memset(&mio, 0, sizeof mio);
    cap = make_capture(0, NVMTL_G1_FMT_BGRA8_UNORM, 1);
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io, &res) != 0 && mio.submit_calls == 0,
          "LOAD_CLEAR pass falls back (requires_clear_draw)");
    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.fallback_reason_hist[NVMTL_G1_FB_BIT_UNSUPPORTED_LOAD_STORE] == 1,
          "LOAD_CLEAR fallback reason UNSUPPORTED_LOAD_STORE");
    nvmtl_g1_runtime_capture_destroy(cap);

    /* Missing VS UBO VMID B VA. */
    nvmtl_g1_runtime_stats_reset();
    memset(&mio, 0, sizeof mio);
    cap = make_capture_opts(0, NVMTL_G1_FMT_BGRA8_UNORM, 0, 0, 1);
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io, &res) != 0 && mio.submit_calls == 0,
          "missing VS UBO VA falls back");
    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.fallback_reason_hist[NVMTL_G1_FB_BIT_NO_VMIDB_VA] == 1,
          "missing VS UBO fallback reason NO_VMIDB_VA");
    nvmtl_g1_runtime_capture_destroy(cap);

    /* Missing PS UBO VMID B VA. */
    nvmtl_g1_runtime_stats_reset();
    memset(&mio, 0, sizeof mio);
    cap = make_capture_opts(0, NVMTL_G1_FMT_BGRA8_UNORM, 0, 1, 0);
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io, &res) != 0 && mio.submit_calls == 0,
          "missing PS UBO VA falls back");
    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.fallback_reason_hist[NVMTL_G1_FB_BIT_NO_VMIDB_VA] == 1,
          "missing PS UBO fallback reason NO_VMIDB_VA");
    nvmtl_g1_runtime_capture_destroy(cap);

    /* Textured without Set-0 table buffer. */
    memset(&mio, 0, sizeof mio);
    cap = make_capture(1, NVMTL_G1_FMT_BGRA8_UNORM, 0);
    nvmtl_g1_runtime_submit_io io_noset0 = io;
    io_noset0.set0_cpu_buf = NULL;
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io_noset0, &res) != 0 && mio.submit_calls == 0,
          "textured without Set-0 CPU buffer falls back");
    io_noset0.set0_cpu_buf = set0; io_noset0.set0_cap = 32u;
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io_noset0, &res) != 0 && mio.submit_calls == 0,
          "textured with undersized Set-0 cap falls back");
    io_noset0.set0_va = 0ull; io_noset0.set0_cap = sizeof set0;
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io_noset0, &res) != 0 && mio.submit_calls == 0,
          "textured without Set-0 VA falls back");
    nvmtl_g1_runtime_capture_destroy(cap);

    /* MSAA + depth attachment + multi-color attachment. */
    memset(&mio, 0, sizeof mio);
    cap = nvmtl_g1_runtime_capture_create();
    nvmtl_g1_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    nvmtl_g1_color_attachment_desc ca;
    memset(&ca, 0, sizeof ca);
    ca.surface = make_surface(7u, 64u, 64u, NVMTL_G1_FMT_BGRA8_UNORM, T_RT_VA, T_RT_VA_A, 0);
    ca.surface.sample_count = 2u;
    ca.load_action = NVMTL_G1_LOAD_DONT_CARE;
    ca.store_action = NVMTL_G1_STORE_STORE;
    nvmtl_g1_runtime_capture_set_color0(cap, &ca);
    nvmtl_g1_pipeline_desc pipe;
    memset(&pipe, 0, sizeof pipe);
    pipe.archetype = NVMTL_G1_SHADER_SOLID_FILL;
    pipe.wave_size = 32u;
    pipe.blend = NVMTL_G1_BLEND_OPAQUE;
    pipe.color_write_mask = 0xFu;
    nvmtl_g1_runtime_capture_set_pipeline(cap, &pipe, "air:vs", "air:ps-solid");
    nvmtl_g1_runtime_capture_set_vertex_buffer(cap, 0u, T_VS_UBO_VA, T_VS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_set_fragment_buffer(cap, 0u, T_PS_UBO_VA, T_PS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_record_draw(cap, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 3u, 1u, 0ull, 0ull, 0ull, 0ull);
    nvmtl_g1_runtime_capture_end(cap);
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io, &res) != 0 && mio.submit_calls == 0,
          "MSAA render target falls back");
    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.fallback_reason_hist[NVMTL_G1_FB_BIT_MSAA] == 1, "MSAA fallback reason");
    nvmtl_g1_runtime_capture_destroy(cap);

    /* Depth attachment. */
    memset(&mio, 0, sizeof mio);
    cap = make_capture(0, NVMTL_G1_FMT_BGRA8_UNORM, 0);
    /* Note: pass info was finalized at end; build fresh for depth test. */
    nvmtl_g1_runtime_capture_destroy(cap);
    cap = nvmtl_g1_runtime_capture_create();
    nvmtl_g1_runtime_capture_set_pass_info(cap, 1u, 1, 0, 0, 64u, 64u, 1u, 0, 0);
    ca.surface = make_surface(7u, 64u, 64u, NVMTL_G1_FMT_BGRA8_UNORM, T_RT_VA, T_RT_VA_A, 0);
    nvmtl_g1_runtime_capture_set_color0(cap, &ca);
    nvmtl_g1_runtime_capture_set_pipeline(cap, &pipe, "air:vs", "air:ps-solid");
    nvmtl_g1_runtime_capture_set_vertex_buffer(cap, 0u, T_VS_UBO_VA, T_VS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_set_fragment_buffer(cap, 0u, T_PS_UBO_VA, T_PS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_record_draw(cap, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 3u, 1u, 0ull, 0ull, 0ull, 0ull);
    nvmtl_g1_runtime_capture_end(cap);
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io, &res) != 0 && mio.submit_calls == 0,
          "depth attachment falls back");
    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.fallback_reason_hist[NVMTL_G1_FB_BIT_DEPTH_STENCIL] == 1, "depth fallback reason");
    nvmtl_g1_runtime_capture_destroy(cap);

    /* Multi color attachments. */
    memset(&mio, 0, sizeof mio);
    cap = nvmtl_g1_runtime_capture_create();
    nvmtl_g1_runtime_capture_set_pass_info(cap, 2u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    nvmtl_g1_runtime_capture_set_color0(cap, &ca);
    nvmtl_g1_runtime_capture_set_pipeline(cap, &pipe, "air:vs", "air:ps-solid");
    nvmtl_g1_runtime_capture_set_vertex_buffer(cap, 0u, T_VS_UBO_VA, T_VS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_set_fragment_buffer(cap, 0u, T_PS_UBO_VA, T_PS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_record_draw(cap, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 3u, 1u, 0ull, 0ull, 0ull, 0ull);
    nvmtl_g1_runtime_capture_end(cap);
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io, &res) != 0 && mio.submit_calls == 0,
          "multiple color attachments fall back");
    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.fallback_reason_hist[NVMTL_G1_FB_BIT_MULTI_COLOR_ATTACH] == 1, "MRT fallback reason");
    nvmtl_g1_runtime_capture_destroy(cap);

    /* Unsupported blend (dual source). */
    memset(&mio, 0, sizeof mio);
    cap = make_capture(0, NVMTL_G1_FMT_BGRA8_UNORM, 0);
    /* Build fresh capture with dual-src pipeline because capture is finalized. */
    nvmtl_g1_runtime_capture_destroy(cap);
    cap = nvmtl_g1_runtime_capture_create();
    nvmtl_g1_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    nvmtl_g1_runtime_capture_set_color0(cap, &ca);
    pipe.blend = NVMTL_G1_BLEND_DUAL_SRC;
    nvmtl_g1_runtime_capture_set_pipeline(cap, &pipe, "air:vs", "air:ps-solid");
    nvmtl_g1_runtime_capture_set_vertex_buffer(cap, 0u, T_VS_UBO_VA, T_VS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_set_fragment_buffer(cap, 0u, T_PS_UBO_VA, T_PS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_record_draw(cap, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 3u, 1u, 0ull, 0ull, 0ull, 0ull);
    nvmtl_g1_runtime_capture_end(cap);
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io, &res) != 0 && mio.submit_calls == 0,
          "unsupported blend falls back");
    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.fallback_reason_hist[NVMTL_G1_FB_BIT_UNSUPPORTED_BLEND] == 1, "blend fallback reason");
    nvmtl_g1_runtime_capture_destroy(cap);
    pipe.blend = NVMTL_G1_BLEND_OPAQUE;

    /* Unsupported shader archetype (rounded-rect is G1b; even with allow_g1b=1 stays fail-closed). */
    nvmtl_g1_runtime_configure("probe", "native", "probe", NULL, "1", 1);
    memset(&mio, 0, sizeof mio);
    cap = nvmtl_g1_runtime_capture_create();
    nvmtl_g1_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    nvmtl_g1_runtime_capture_set_color0(cap, &ca);
    pipe.archetype = NVMTL_G1_SHADER_ROUNDED_RECT_CLIP;
    nvmtl_g1_runtime_capture_set_pipeline(cap, &pipe, "air:vs", "air:ps-rrect");
    nvmtl_g1_runtime_capture_set_vertex_buffer(cap, 0u, T_VS_UBO_VA, T_VS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_set_fragment_buffer(cap, 0u, T_PS_UBO_VA, T_PS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_record_draw(cap, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 3u, 1u, 0ull, 0ull, 0ull, 0ull);
    nvmtl_g1_runtime_capture_end(cap);
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io, &res) != 0 && mio.submit_calls == 0,
          "rounded-rect G1b archetype falls back even with allow_g1b=1");
    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.fallback_reason_hist[NVMTL_G1_FB_BIT_UNSUPPORTED_SHADER] == 1,
          "G1b archetype fallback reason UNSUPPORTED_SHADER");
    nvmtl_g1_runtime_capture_destroy(cap);
    nvmtl_g1_runtime_configure("probe", "native", "probe", NULL, NULL, 1);
    pipe.archetype = NVMTL_G1_SHADER_SOLID_FILL;

    /* Unsupported primitive variants: indexed, indirect, line, nonzero vertex_start/base_instance/instances. */
    struct {
        nvmtl_g1_prim_type prim;
        int indexed;
        int indirect;
        uint32_t count;
        uint32_t instances;
        uint64_t vs;
        uint64_t bi;
        const char *msg;
    } bad_draws[] = {
        { NVMTL_G1_PRIM_TRIANGLE, 1, 0, 3u, 1u, 0ull, 0ull, "indexed draw falls back" },
        { NVMTL_G1_PRIM_TRIANGLE, 0, 1, 3u, 1u, 0ull, 0ull, "indirect draw falls back" },
        { NVMTL_G1_PRIM_LINE,     0, 0, 3u, 1u, 0ull, 0ull, "line primitive falls back" },
        { NVMTL_G1_PRIM_POINT,    0, 0, 3u, 1u, 0ull, 0ull, "point primitive falls back" },
        { NVMTL_G1_PRIM_TRIANGLE, 0, 0, 3u, 1u, 1ull, 0ull, "vertex_start != 0 falls back" },
        { NVMTL_G1_PRIM_TRIANGLE, 0, 0, 3u, 1u, 0ull, 1ull, "base_instance != 0 falls back" },
        { NVMTL_G1_PRIM_TRIANGLE, 0, 0, 3u, 2u, 0ull, 0ull, "instance_count > 1 falls back" },
    };
    for (size_t i = 0; i < sizeof bad_draws / sizeof bad_draws[0]; i++) {
        memset(&mio, 0, sizeof mio);
        cap = nvmtl_g1_runtime_capture_create();
        nvmtl_g1_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
        nvmtl_g1_runtime_capture_set_color0(cap, &ca);
        nvmtl_g1_runtime_capture_set_pipeline(cap, &pipe, "air:vs", "air:ps-solid");
        nvmtl_g1_runtime_capture_set_vertex_buffer(cap, 0u, T_VS_UBO_VA, T_VS_UBO_VA_A, NULL, 4096u, 0u);
        nvmtl_g1_runtime_capture_set_fragment_buffer(cap, 0u, T_PS_UBO_VA, T_PS_UBO_VA_A, NULL, 4096u, 0u);
        nvmtl_g1_runtime_capture_record_draw(cap, bad_draws[i].prim, bad_draws[i].indexed, bad_draws[i].indirect,
                                             bad_draws[i].count, bad_draws[i].instances,
                                             bad_draws[i].indexed ? T_RT_VA : 0ull, 0ull,
                                             bad_draws[i].vs, bad_draws[i].bi);
        nvmtl_g1_runtime_capture_end(cap);
        CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io, &res) != 0 && mio.submit_calls == 0,
              bad_draws[i].msg);
        nvmtl_g1_runtime_capture_destroy(cap);
    }
    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.fallback_reason_hist[NVMTL_G1_FB_BIT_UNSUPPORTED_PRIMITIVE] >= 7u,
          "unsupported primitive fallback histogram");

    /* Invalid attribute ring / fence / scratch / register / submit / compiler failures. */
    cap = make_capture(0, NVMTL_G1_FMT_BGRA8_UNORM, 0);
    memset(&mio, 0, sizeof mio);
    nvmtl_g1_runtime_submit_io iobad = io;
    iobad.attr_ring_va = 0x000100000000ull; /* low window */
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &iobad, &res) != 0 && mio.submit_calls == 0,
          "low-window attr ring falls back");
    iobad.attr_ring_va = T_ATTR_RING_VA + 0x100ull;
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &iobad, &res) != 0 && mio.submit_calls == 0,
          "misaligned attr ring falls back");
    iobad.attr_ring_va = T_ATTR_RING_VA;
    iobad.attr_ring_bytes = 0x8000u;
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &iobad, &res) != 0 && mio.submit_calls == 0,
          "undersized attr ring falls back");
    iobad = io;
    iobad.fence_va = T_SCRATCH_VA + 4ull; /* misaligned 8B fence */
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &iobad, &res) != 0 && mio.submit_calls == 0,
          "misaligned fence VA falls back");
    iobad = io;

    mio.fail_scratch = 1;
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &iobad, &res) != 0 && mio.submit_calls == 0,
          "scratch allocation failure falls back");
    mio.fail_scratch = 0;

    mio.fail_register = 1;
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &iobad, &res) != 0 && mio.submit_calls == 0,
          "ISA registration failure falls back");
    mio.fail_register = 0;

    mio.fail_submit = 1;
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &iobad, &res) != 0,
          "submit refusal falls back");
    mio.fail_submit = 0;
    mio.submit_calls = 0;

    mc.fail = 1;
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &iobad, &res) != 0 && mio.submit_calls == 0,
          "compiler hook failure falls back");
    mc.fail = 0;
    mc.bad_ps = 1;
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &iobad, &res) != 0 && mio.submit_calls == 0,
          "compiler invariant failure falls back");
    mc.bad_ps = 0;

    /* Missing pipeline AIR. */
    nvmtl_g1_runtime_capture_destroy(cap);
    cap = nvmtl_g1_runtime_capture_create();
    nvmtl_g1_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    nvmtl_g1_runtime_capture_set_color0(cap, &ca);
    nvmtl_g1_runtime_capture_set_pipeline(cap, &pipe, NULL, "air:ps-solid");
    nvmtl_g1_runtime_capture_set_vertex_buffer(cap, 0u, T_VS_UBO_VA, T_VS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_set_fragment_buffer(cap, 0u, T_PS_UBO_VA, T_PS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_record_draw(cap, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 3u, 1u, 0ull, 0ull, 0ull, 0ull);
    nvmtl_g1_runtime_capture_end(cap);
    memset(&mio, 0, sizeof mio);
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io, &res) != 0 && mio.submit_calls == 0,
          "missing VS AIR falls back");
    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.fallback_reason_hist[NVMTL_G1_FB_BIT_UNSUPPORTED_SHADER] >= 1u,
          "missing AIR fallback reason UNSUPPORTED_SHADER");
    nvmtl_g1_runtime_capture_destroy(cap);

    /* Ineligible bit latched before encode (visibility query). */
    cap = make_capture(0, NVMTL_G1_FMT_BGRA8_UNORM, 0);
    nvmtl_g1_runtime_capture *capv = nvmtl_g1_runtime_capture_create();
    nvmtl_g1_runtime_capture_set_pass_info(capv, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    nvmtl_g1_runtime_capture_set_color0(capv, &ca);
    nvmtl_g1_runtime_capture_set_pipeline(capv, &pipe, "air:vs", "air:ps-solid");
    nvmtl_g1_runtime_capture_set_vertex_buffer(capv, 0u, T_VS_UBO_VA, T_VS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_set_fragment_buffer(capv, 0u, T_PS_UBO_VA, T_PS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_note_visibility_or_counter(capv, 1, 0);
    nvmtl_g1_runtime_capture_record_draw(capv, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 3u, 1u, 0ull, 0ull, 0ull, 0ull);
    nvmtl_g1_runtime_capture_end(capv);
    memset(&mio, 0, sizeof mio);
    CHECK(nvmtl_g1_runtime_encode_and_submit(capv, &io, &res) != 0 && mio.submit_calls == 0,
          "latched visibility query ineligible falls back");
    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.fallback_reason_hist[NVMTL_G1_FB_BIT_VISIBILITY_OR_QUERY] == 1,
          "visibility query fallback reason");
    nvmtl_g1_runtime_capture_destroy(capv);

    /* Draw overflow (>256 draws) and no-draw pass. */
    nvmtl_g1_runtime_capture *capo = nvmtl_g1_runtime_capture_create();
    nvmtl_g1_runtime_capture_set_pass_info(capo, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    nvmtl_g1_runtime_capture_set_color0(capo, &ca);
    nvmtl_g1_runtime_capture_set_pipeline(capo, &pipe, "air:vs", "air:ps-solid");
    nvmtl_g1_runtime_capture_set_vertex_buffer(capo, 0u, T_VS_UBO_VA, T_VS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_set_fragment_buffer(capo, 0u, T_PS_UBO_VA, T_PS_UBO_VA_A, NULL, 4096u, 0u);
    for (uint32_t i = 0u; i < NVMTL_G1_MAX_DRAWS_PER_PASS + 1u; i++)
        nvmtl_g1_runtime_capture_record_draw(capo, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 3u, 1u, 0ull, 0ull, 0ull, 0ull);
    nvmtl_g1_runtime_capture_end(capo);
    memset(&mio, 0, sizeof mio);
    CHECK(nvmtl_g1_runtime_encode_and_submit(capo, &io, &res) != 0 && mio.submit_calls == 0,
          "draw overflow falls back");
    nvmtl_g1_runtime_capture_destroy(capo);

    nvmtl_g1_runtime_capture *capn = nvmtl_g1_runtime_capture_create();
    nvmtl_g1_runtime_capture_set_pass_info(capn, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    nvmtl_g1_runtime_capture_set_color0(capn, &ca);
    nvmtl_g1_runtime_capture_end(capn);
    memset(&mio, 0, sizeof mio);
    CHECK(nvmtl_g1_runtime_encode_and_submit(capn, &io, &res) != 0 && mio.submit_calls == 0,
          "zero-draw pass falls back");
    nvmtl_g1_runtime_capture_destroy(capn);

    /* IOSurface LINEAR synthetic VMID B VA sanitized to 0 => fail closed NO_VMIDB_VA. */
    nvmtl_g1_runtime_capture *capi = nvmtl_g1_runtime_capture_create();
    nvmtl_g1_runtime_capture_set_pass_info(capi, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    nvmtl_g1_color_attachment_desc cai;
    memset(&cai, 0, sizeof cai);
    cai.surface = make_surface(7u, 64u, 64u, NVMTL_G1_FMT_BGRA8_UNORM, T_RT_VA, T_RT_VA_A, 1);
    cai.surface.is_display_target = 1;
    cai.surface.surfshare_bound = 1;
    cai.load_action = NVMTL_G1_LOAD_DONT_CARE;
    cai.store_action = NVMTL_G1_STORE_STORE;
    nvmtl_g1_runtime_capture_set_color0(capi, &cai);
    nvmtl_g1_runtime_capture_set_pipeline(capi, &pipe, "air:vs", "air:ps-solid");
    nvmtl_g1_runtime_capture_set_vertex_buffer(capi, 0u, T_VS_UBO_VA, T_VS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_set_fragment_buffer(capi, 0u, T_PS_UBO_VA, T_PS_UBO_VA_A, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_record_draw(capi, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 3u, 1u, 0ull, 0ull, 0ull, 0ull);
    nvmtl_g1_runtime_capture_end(capi);
    memset(&mio, 0, sizeof mio);
    CHECK(nvmtl_g1_runtime_encode_and_submit(capi, &io, &res) != 0 && mio.submit_calls == 0,
          "linear IOSurface synthetic VMID B VA sanitized => falls back");
    nvmtl_g1_runtime_stats_get(&st);
    CHECK(st.fallback_reason_hist[NVMTL_G1_FB_BIT_NO_VMIDB_VA] >= 1u,
          "IOSurface sanitized fallback NO_VMIDB_VA");
    nvmtl_g1_runtime_capture_destroy(capi);

    /* Null argument handling. */
    cap = make_capture(0, NVMTL_G1_FMT_BGRA8_UNORM, 0);
    CHECK(nvmtl_g1_runtime_encode_and_submit(NULL, &io, &res) != 0, "null capture rejected");
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, NULL, &res) != 0, "null io rejected");
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io, NULL) != 0, "null result rejected");
    nvmtl_g1_runtime_submit_io ioz = io;
    ioz.register_isa = NULL;
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &ioz, &res) != 0, "null register_isa rejected");
    ioz = io; ioz.alloc_scratch = NULL;
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &ioz, &res) != 0, "null alloc_scratch rejected");
    ioz = io; ioz.submit_ib = NULL;
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &ioz, &res) != 0, "null submit_ib rejected");
    nvmtl_g1_runtime_capture_destroy(cap);

    /* Cleanup. */
    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    nvmtl_g1_runtime_configure(NULL, NULL, NULL, NULL, NULL, 1);
}

/* Wave 18A-3 (Item 270): G1 runtime-facing contract for the GFX11 SW_64KB_Z_X sampled tiled-depth T#.
 * Exercises the exact producer-surface metadata a W18A-4 caller derives from the G2 depth plane
 * (z_sw_mode = 24, DB_Z_INFO.ITERATE_256 = 1, 64 KiB aligned VA, HTILE-off tiled plane bytes). */
static void test_wave18a_tiled_depth_tex_contract(void)
{
    /* Depth-plane backing sizes from nvmtl_g2_runtime_plan_surface_backing (D32F align128, D16 align256). */
    static const struct {
        nvmtl_gfx11_tex_format fmt;
        uint32_t width;
        uint32_t height;
        uint64_t planner_bytes; /* >= addrlib SW_64KB_Z_X tiled surface bytes */
        uint64_t required_bytes;
        uint32_t img_format;
    } cases[] = {
        { NVMTL_GFX11_TEX_FMT_D32_FLOAT, 64u, 64u, 65536ull, 65536ull, 22u },
        { NVMTL_GFX11_TEX_FMT_D16_UNORM, 64u, 64u, 131072ull, 65536ull, 7u },
        { NVMTL_GFX11_TEX_FMT_D32_FLOAT, 65u, 65u, 65536ull, 65536ull, 22u },
        { NVMTL_GFX11_TEX_FMT_D16_UNORM, 65u, 65u, 131072ull, 65536ull, 7u },
        { NVMTL_GFX11_TEX_FMT_D32_FLOAT, 128u, 128u, 65536ull, 65536ull, 22u },
        { NVMTL_GFX11_TEX_FMT_D32_FLOAT, 256u, 128u, 131072ull, 131072ull, 22u },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CHECK(nvmtl_gfx11_tex_tiled64k_z_x_required_bytes(cases[i].fmt, cases[i].width, cases[i].height) ==
                  cases[i].required_bytes,
              "W18A-3 addrlib SW_64KB_Z_X required bytes match geometry");
        nvmtl_g1_exec_tiled_depth_tex_desc_ex t;
        memset(&t, 0, sizeof t);
        t.vmid_b_va = T_TEX_VA; /* 0xFFFF800000400000: 64 KiB aligned */
        t.alloc_bytes = cases[i].planner_bytes;
        t.width = cases[i].width;
        t.height = cases[i].height;
        t.mip_count = 1u;
        t.array_length = 1u;
        t.sample_count = 1u;
        t.tex_type = (uint32_t)NVMTL_G1_TEX_2D;
        t.format = cases[i].fmt;
        t.depth_surface.sw_mode = NVMTL_G1_EXEC_DEPTH_SW_64KB_Z_X;
        t.depth_surface.pipe_bank_xor = 0u;
        t.depth_surface.db_iterate_256 = 1u;
        uint32_t w[8];
        memset(w, 0, sizeof w);
        CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&t, w) == NVMTL_G1_EXEC_OK &&
                  ((w[3] >> 20) & 0x1Fu) == 24u && ((w[3] >> 28) & 0xFu) == 9u &&
                  ((w[1] >> 20) & 0x1FFu) == cases[i].img_format &&
                  w[4] == 0u && w[5] == 0x00400000u && w[6] == 0u && w[7] == 0u,
              "W18A-3 G1 tiled-depth T# encodes for G2 depth-plane backing");
        /* The planner over-allocates D16 to 256x256; the tiled T# still only requires the 256x128 tile. */
        t.alloc_bytes = cases[i].required_bytes;
        CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&t, w) == NVMTL_G1_EXEC_OK,
              "W18A-3 G1 tiled-depth T# accepts exact addrlib required bytes");
    }

    /* Producer mismatch and bounds stay fail-closed through the G1 entry point. */
    nvmtl_g1_exec_tiled_depth_tex_desc_ex bad;
    memset(&bad, 0, sizeof bad);
    bad.vmid_b_va = T_TEX_VA;
    bad.alloc_bytes = 65536ull;
    bad.width = 64u; bad.height = 64u;
    bad.mip_count = 1u; bad.array_length = 1u; bad.sample_count = 1u;
    bad.tex_type = (uint32_t)NVMTL_G1_TEX_2D;
    bad.format = NVMTL_GFX11_TEX_FMT_D32_FLOAT;
    bad.depth_surface.sw_mode = NVMTL_G1_EXEC_DEPTH_SW_64KB_Z_X;
    bad.depth_surface.db_iterate_256 = 1u;
    uint32_t w[8] = { 0u };
    bad.depth_surface.sw_mode = 0u;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&bad, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "W18A-3 G1 rejects LINEAR sw_mode for depth");
    bad.depth_surface.sw_mode = NVMTL_G1_EXEC_DEPTH_SW_64KB_Z_X;
    bad.vmid_b_va = T_TEX_VA + 0x8000ull;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&bad, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "W18A-3 G1 rejects 32 KiB-aligned depth VA");
    bad.vmid_b_va = T_TEX_VA;
    bad.alloc_bytes = 65535ull;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&bad, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "W18A-3 G1 rejects undersized depth plane");
    bad.alloc_bytes = 65536ull;
    bad.sample_count = 4u;
    CHECK(nvmtl_g1_exec_encode_tiled_depth_tex_desc_ex(&bad, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "W18A-3 G1 rejects MSAA depth");

    /* The existing linear-only explicit path still refuses an OPTIMAL_TILED surface (W18A-4 seam guard). */
    nvmtl_g1_exec_tex_desc_ex ex;
    memset(&ex, 0, sizeof ex);
    ex.vmid_b_va = T_TEX_VA;
    ex.alloc_bytes = 65536ull;
    ex.width = 64u; ex.height = 64u;
    ex.mip_count = 1u; ex.array_length = 1u; ex.sample_count = 1u;
    ex.tex_type = (uint32_t)NVMTL_G1_TEX_2D;
    ex.format = NVMTL_GFX11_TEX_FMT_D32_FLOAT;
    ex.tiling = (uint32_t)NVMTL_G1_TILING_OPTIMAL_TILED;
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&ex, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "W18A-3 linear-only ex refuses OPTIMAL_TILED depth");
    ex.tiling = (uint32_t)NVMTL_G1_TILING_LINEAR_BUFFER;
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&ex, w) == NVMTL_G1_EXEC_OK &&
              ((w[3] >> 20) & 0x1Fu) == 0u,
          "W18A-3 linear-only ex still accepts LINEAR_BUFFER depth with SW_MODE=0");

    /* Wave 18A-4 (Item 270): the sw-mode-carrying tiled-depth tiling enum stays fail-closed in the
     * G1 planner/runtime (NVMTL_G1_FB_TILED_SURFACE) and in both linear-only T# entry points. */
    CHECK((uint32_t)NVMTL_G1_TILING_TILED_64KB_Z_X == 24u &&
              (uint32_t)NVMTL_G1_TILING_TILED_64KB_Z_X == NVMTL_G1_EXEC_DEPTH_SW_64KB_Z_X,
          "W18A-4 tiling enum carries GFX11 SW_64KB_Z_X (sw_mode 24)");
    ex.tiling = (uint32_t)NVMTL_G1_TILING_TILED_64KB_Z_X;
    memset(w, 0x5A, sizeof w);
    const uint32_t w_sentinel[8] = { 0x5A5A5A5Au, 0x5A5A5A5Au, 0x5A5A5A5Au, 0x5A5A5A5Au,
                                     0x5A5A5A5Au, 0x5A5A5A5Au, 0x5A5A5A5Au, 0x5A5A5A5Au };
    CHECK(nvmtl_g1_exec_encode_tex_desc_ex(&ex, w) == NVMTL_G1_EXEC_ERR_TEX_DESC &&
              memcmp(w, w_sentinel, sizeof w) == 0,
          "W18A-4 linear-only ex refuses TILED_64KB_Z_X depth, out untouched");
    nvmtl_g1_surface_desc tiled_s = make_surface(8u, 64u, 64u, NVMTL_G1_FMT_BGRA8_UNORM,
                                                 T_TEX_VA, T_TEX_VA_A, 0);
    tiled_s.tiling = NVMTL_G1_TILING_TILED_64KB_Z_X;
    tiled_s.row_pitch_bytes = 0u;
    tiled_s.alloc_bytes = 65536ull;
    CHECK(nvmtl_g1_exec_encode_tex_desc(&tiled_s, w) == NVMTL_G1_EXEC_ERR_TEX_DESC,
          "W18A-4 legacy T# encoder refuses TILED_64KB_Z_X");

    nvmtl_g1_gate_config gate;
    nvmtl_g1_parse_gate_env("native_render_g1_harness", "native", NULL, NULL, 0, &gate);
    nvmtl_g1_draw_desc dd;
    memset(&dd, 0, sizeof dd);
    dd.pipeline.archetype = NVMTL_G1_SHADER_TEXTURED_QUAD;
    dd.pipeline.wave_size = 32u;
    dd.pipeline.blend = NVMTL_G1_BLEND_OPAQUE;
    dd.pipeline.color_write_mask = 0xFu;
    dd.prim_type = NVMTL_G1_PRIM_TRIANGLE;
    dd.vertex_or_index_count = 3u;
    dd.instance_count = 1u;
    dd.n_frag_textures = 1u;
    dd.frag_textures[0] = tiled_s;
    dd.n_frag_samplers = 1u;
    dd.frag_samplers[0].min_filter = NVMTL_G1_FILTER_NEAREST;
    dd.frag_samplers[0].mag_filter = NVMTL_G1_FILTER_NEAREST;
    dd.frag_samplers[0].address_u = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    dd.frag_samplers[0].address_v = NVMTL_G1_WRAP_CLAMP_TO_EDGE;
    dd.frag_samplers[0].max_anisotropy = 1u;
    nvmtl_g1_draw_verdict dv;
    nvmtl_g1_classify_draw(&gate, &dd, &dv);
    CHECK(!dv.eligible && (dv.fallback_mask & NVMTL_G1_FB_TILED_SURFACE) != 0u,
          "W18A-4 G1 classifier keeps TILED_64KB_Z_X sampled texture fail-closed");

    nvmtl_g1_render_pass_desc rp;
    memset(&rp, 0, sizeof rp);
    rp.color_attachment_count = 1u;
    rp.render_target_width = 64u;
    rp.render_target_height = 64u;
    rp.render_target_array_length = 1u;
    rp.color[0].surface = make_surface(7u, 64u, 64u, NVMTL_G1_FMT_BGRA8_UNORM,
                                       T_RT_VA, T_RT_VA_A, 0);
    rp.color[0].surface.tiling = NVMTL_G1_TILING_TILED_64KB_Z_X;
    rp.color[0].surface.row_pitch_bytes = 0u;
    rp.color[0].surface.alloc_bytes = 65536ull;
    rp.color[0].load_action = NVMTL_G1_LOAD_CLEAR;
    rp.color[0].store_action = NVMTL_G1_STORE_STORE;
    nvmtl_g1_pass_verdict pv;
    nvmtl_g1_classify_pass(&gate, &rp, &pv);
    CHECK(!pv.eligible && (pv.fallback_mask & NVMTL_G1_FB_TILED_SURFACE) != 0u,
          "W18A-4 G1 classifier keeps TILED_64KB_Z_X render target fail-closed");
}

int main(void)
{
    test_gate_strict_contract();
    test_env_init_from_env();
    test_telemetry_and_format();
    test_vs_invariants();
    test_ps_invariants();
    test_ge_pc_alloc_and_ib_invariants();
    test_release_mem_split();
    test_compiler_hook_and_stats();
    test_capture_state_helpers();
    test_encode_and_submit();
    test_wave18a_tiled_depth_tex_contract();

    printf("test_native_render_g1_runtime: passed=%d failed=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
