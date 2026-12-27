/*
 * NullArc - Item 326 CPU-only strict native NVSC vertex-buffer VS / constant PS
 * render pipeline, reference geometry/coverage validation, G1 native render
 * package preparation and offline pre-submission capture tests.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * All AIR fixtures are original hand-authored version-2 LLVM bitcode emitted
 * by the shared test-local writer (no LLVM tools, no real Apple AIR). The VS
 * reads a float4 clip-space vertex from a direct-ABI vertex buffer by
 * air.vertex_id (no hard-coded output). Hermetic synthetic NVSC tests always
 * run; real Mesa NIR/ACO two-stage compile tests run when the runner passes a
 * built libnullarc_air_nir.dylib. The CPU geometry/coverage reference verifies
 * homogeneous divide, winding and pixel-center coverage over decoded VS
 * semantics only; it can NEVER prove GPU pixel output. Strictly offline: no
 * GPU, no device, no Vulkan/RADV, no submission.
 */
#include "item326_air_fixture.h"
#include "item326_vertex_ref.h"
#include "nvmtl_air_render_capture.h"
#include "nvmtl_air_nvsc.h"
#include "nvmtl_air_gateway.h"
#include "nvmtl_air_strict_compile.h"
#include "nvmtl_air_nir_loader.h"
#include "nvmtl_air_decode.h"
#include "nvmtl_pm4_gfx11_render.h"

#include <dirent.h>
#include <dlfcn.h>
#include <limits.h>
#include <math.h>
#include <sys/stat.h>
#include <unistd.h>

#define REF_W 64u
#define REF_H 32u
#define REF_PITCH 256u

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void put64(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8u; i++) p[i] = (uint8_t)(v >> (8u * i));
}

typedef struct {
    uint8_t data[4096];
    size_t len;
} nvsc_fixture_t;

/* Synthetic valid NVSC v2 graphics container mirroring the guarded metadata. */
static void make_synth_nvsc(nvsc_fixture_t *fx, uint32_t stage,
                            int vs_buffer, uint32_t vs_binding,
                            const char *entry)
{
    memset(fx, 0, sizeof *fx);
    uint8_t *b = fx->data;
    const size_t entry_len = strlen(entry);
    const char *text = "x";
    const size_t text_len = strlen(text);
    const uint32_t isa[2] = { 0xBF800000u, 0xBFB00000u }; /* s_nop 0; s_endpgm */
    const size_t isa_len = sizeof isa;
    const size_t total = NVMTL_AIR_NVSC_HEADER_BYTES + entry_len + text_len + isa_len;
    const int with_buffer = stage == NVMTL_AIR_NVSC_STAGE_VERTEX ? vs_buffer : 0;
    memcpy(b + NVMTL_AIR_NVSC_OFF_MAGIC, NVMTL_AIR_NVSC_MAGIC, 4u);
    put32(b + NVMTL_AIR_NVSC_OFF_VERSION, NVMTL_AIR_NVSC_VERSION);
    put32(b + NVMTL_AIR_NVSC_OFF_STAGE, stage);
    put32(b + NVMTL_AIR_NVSC_OFF_NATIVE_KIND, NVMTL_AIR_NVSC_NATIVE_GRAPHICS);
    put32(b + NVMTL_AIR_NVSC_OFF_NATIVE_STATUS, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_ENTRY_LEN, (uint32_t)entry_len);
    put64(b + NVMTL_AIR_NVSC_OFF_ISA_LEN, (uint64_t)isa_len);
    put64(b + NVMTL_AIR_NVSC_OFF_TEXT_LEN, (uint64_t)text_len);
    if (stage == NVMTL_AIR_NVSC_STAGE_VERTEX) {
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC1, 0x082C0001u);
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC2, with_buffer ? 0x00000004u : 0u);
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC3, 0x003FFFFFu);
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC4, 0x01800001u);
    } else {
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC1, 0x002C0001u);
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC2, 0x00000000u);
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC3, 0x007F003Fu);
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC4, 0x00020000u);
    }
    put32(b + NVMTL_AIR_NVSC_OFF_INSTRUCTIONS, 2u);
    put32(b + NVMTL_AIR_NVSC_OFF_ARG_ABI, NULLARC_AIR_NIR_LAYOUT_DIRECT);
    put32(b + NVMTL_AIR_NVSC_OFF_WAVE_SIZE, 32u);
    put32(b + NVMTL_AIR_NVSC_OFF_EXEC_SIZE, 32u);
    put32(b + NVMTL_AIR_NVSC_OFF_VGPRS, 16u);
    put32(b + NVMTL_AIR_NVSC_OFF_SGPRS, 108u);
    put32(b + NVMTL_AIR_NVSC_OFF_LDS_BYTES, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_SCRATCH_PER_WAVE, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_USER_SGPR_COUNT, with_buffer ? 2u : 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_ARG_BUFFER_BYTES, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_N_BUFFERS, with_buffer ? 1u : 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_N_SCALARS, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_N_ARG_SLOTS, with_buffer ? 1u : 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_LAYOUT_VALID, 1u);
    put32(b + NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS, 0u);
    put32(b + NVMTL_AIR_NVSC_OFF_SUMMARY_PRESENT, 1u);
    put32(b + NVMTL_AIR_NVSC_OFF_GFX_DESC_TABLE_SGPR, 0xFFFFFFFFu);
    put32(b + NVMTL_AIR_NVSC_OFF_GFX_ATTR_RING_SGPR, 0xFFFFFFFFu);
    put32(b + NVMTL_AIR_NVSC_OFF_GFX_NUM_OUTPUTS, 1u);
    if (stage == NVMTL_AIR_NVSC_STAGE_VERTEX) {
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_SHADER_POS_FORMAT, 4u);
        if (with_buffer) {
            put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_BINDING, vs_binding);
            put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_ACCESS, NVMTL_AIR_NVSC_ACCESS_READ);
            put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_SIZE, 16u);
            put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_ALIGN, 16u);
            put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_FLAGS,
                  NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED);
            const size_t off = NVMTL_AIR_NVSC_OFF_ARG_SLOTS;
            put32(b + off + 0u, NULLARC_AIR_NIR_SLOT_BUFFER);
            put32(b + off + 4u, 0u);
            put32(b + off + 8u, 0u);
            put32(b + off + 12u, 2u);
        }
    } else {
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ENA, 0x00000002u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ADDR, 0x00000002u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_IN_CONTROL, 0x00008000u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_SHADER_COL_FORMAT, 4u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_CB_SHADER_MASK, 0xFu);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_BARYC_CNTL, 0x00020000u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_DB_SHADER_CONTROL, 0x00000010u);
    }
    size_t off = NVMTL_AIR_NVSC_HEADER_BYTES;
    memcpy(b + off, entry, entry_len); off += entry_len;
    memcpy(b + off, text, text_len); off += text_len;
    memcpy(b + off, isa, isa_len); off += isa_len;
    fx->len = total;
}

static void make_synth_pair(nvsc_fixture_t *vs, nvsc_fixture_t *ps,
                            int vs_buf, uint32_t vs_binding)
{
    make_synth_nvsc(vs, NVMTL_AIR_NVSC_STAGE_VERTEX, vs_buf, vs_binding, "vs_vbo");
    make_synth_nvsc(ps, NVMTL_AIR_NVSC_STAGE_FRAGMENT, 0, 0, "ps_const");
}

static nvmtl_air_render_pipeline_t *create_synth_pipeline(int vs_buf,
                                                          uint32_t vs_binding,
                                                          char *err, size_t err_len)
{
    nvsc_fixture_t vs, ps;
    make_synth_pair(&vs, &ps, vs_buf, vs_binding);
    nvmtl_air_render_pipeline_t *p = NULL;
    CHECK_EQ(nvmtl_air_render_pipeline_create(vs.data, vs.len, ps.data, ps.len,
                                              &p, err, err_len), NVMTL_AIR_RENDER_OK);
    if (!p) fprintf(stderr, "DEBUG synth pipeline create failed: %s\n", err ? err : "(null)");
    return p;
}

/* ---- independent decoded-semantics interpreter ---- */

static int dec_type_is_int(const nvmtl_air_sem_module_t *m, uint32_t tid, uint32_t bits)
{
    if (!m || tid >= m->type_count) return 0;
    return m->types[tid].kind == NVMTL_AIR_SEM_TYPE_INTEGER &&
           m->types[tid].int_bits == bits;
}

static int dec_type_is_vec4f32(const nvmtl_air_sem_module_t *m, uint32_t tid)
{
    if (!m || tid >= m->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &m->types[tid];
    if (t->kind != NVMTL_AIR_SEM_TYPE_VECTOR || t->elem_count != 4u ||
        t->elem_type >= m->type_count)
        return 0;
    const nvmtl_air_sem_type_t *e = &m->types[t->elem_type];
    return e->kind == NVMTL_AIR_SEM_TYPE_FLOAT && e->float_bits == 32u;
}

/* Interpret the actual decoded VS instructions: CAST(zext vertex_id) ->
 * GEP(float4 stride, buffer base) -> LOAD(float4, align16) -> RET loaded.
 * The index stride and bounds come from the decoded type and the decoded
 * operand graph, never from hard-coded test expectations. */
static int eval_decoded_vs(const nvmtl_air_sem_module_t *mod,
                           const uint8_t buf[ITEM326_REF_BUFFER_BYTES],
                           uint32_t vertex_id, float out[4])
{
    if (!mod || !buf || !out || mod->func_count != 1u ||
        mod->air_stage != NVMTL_AIR_SEM_STAGE_VERTEX)
        return 0;
    const nvmtl_air_sem_function_t *fn = &mod->functions[0];
    if (fn->param_count != 2u || fn->inst_count != 3u) return 0;
    const nvmtl_air_sem_inst_t *cast = &fn->insts[0];
    const nvmtl_air_sem_inst_t *gep = &fn->insts[1];
    const nvmtl_air_sem_inst_t *load = &fn->insts[2];
    if (cast->kind != NVMTL_AIR_SEM_INST_CAST || cast->opcode != NVMTL_AIR_SEM_CAST_ZEXT ||
        cast->operand_count != 1u ||
        cast->operands[0].kind != NVMTL_AIR_SEM_VALUE_ARGUMENT ||
        cast->operands[0].index != 1u || !dec_type_is_int(mod, cast->type_id, 64u))
        return 0;
    if (!dec_type_is_vec4f32(mod, gep->elem_type_id) ||
        gep->kind != NVMTL_AIR_SEM_INST_GEP || gep->operand_count != 2u ||
        gep->operands[0].kind != NVMTL_AIR_SEM_VALUE_ARGUMENT ||
        gep->operands[0].index != 0u ||
        gep->operands[1].kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION ||
        gep->operands[1].index != 0u)
        return 0;
    if (load->kind != NVMTL_AIR_SEM_INST_LOAD || load->operand_count != 1u ||
        load->operands[0].kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION ||
        load->operands[0].index != 1u ||
        !dec_type_is_vec4f32(mod, load->type_id) ||
        load->flags != 0u || load->align != 16u)
        return 0;
    if (fn->return_void || fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX ||
        fn->return_value_id != load->value_id)
        return 0;
    const nvmtl_air_sem_type_t *et = &mod->types[gep->elem_type_id];
    const nvmtl_air_sem_type_t *elem = &mod->types[et->elem_type];
    const uint64_t stride = (uint64_t)(elem->float_bits / 8u) * (uint64_t)et->elem_count;
    const uint64_t index = (uint64_t)vertex_id;
    const uint64_t offset = index * stride;
    if (offset > (uint64_t)ITEM326_REF_BUFFER_BYTES ||
        stride > (uint64_t)ITEM326_REF_BUFFER_BYTES ||
        offset + stride > (uint64_t)ITEM326_REF_BUFFER_BYTES)
        return 0;
    for (uint32_t c = 0; c < 4u; c++) out[c] = item326_ref_load_f32_le(buf + offset + c * 4u);
    return 1;
}

static int decode_vs_fixture(const fixture_t *fx, uint32_t flags,
                             nvmtl_air_sem_module_t *mod, int *status_out)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    memset(&info, 0, sizeof info);
    memset(mod, 0, sizeof *mod);
    memset(&err, 0, sizeof err);
    int rc = nvmtl_air_decode_semantic_ex(fx->data, fx->size, flags, &info, mod, &err);
    if (status_out) *status_out = rc;
    return rc == NVMTL_AIR_DECODE_OK;
}

/* ---- independent geometry reference over a raw float4 vertex buffer ---- */

typedef struct {
    item326_clip_t clip[3];
    double ndc[3][3];
    item326_screen_t scr[3];
    double area_ndc;
    double area_screen;
    item326_coverage_t cov;
} geom_t;

static int geom_from_reference(const uint8_t buf[ITEM326_REF_BUFFER_BYTES],
                               uint32_t w, uint32_t h, geom_t *g)
{
    memset(g, 0, sizeof *g);
    for (uint32_t i = 0; i < 3u; i++) {
        if (!item326_ref_clip_from_buffer(buf, i, &g->clip[i])) return 0;
        if (!item326_ref_ndc(&g->clip[i], g->ndc[i])) return 0;
        if (!item326_ref_viewport(g->ndc[i], w, h, &g->scr[i])) return 0;
    }
    g->area_ndc = item326_ref_area2_ndc(g->ndc);
    g->area_screen = item326_ref_area2_screen(g->scr);
    return item326_ref_rasterize(g->scr, w, h, &g->cov);
}

static int geom_from_decoded(const nvmtl_air_sem_module_t *mod,
                             const uint8_t buf[ITEM326_REF_BUFFER_BYTES],
                             uint32_t w, uint32_t h, geom_t *g)
{
    memset(g, 0, sizeof *g);
    for (uint32_t i = 0; i < 3u; i++) {
        float v[4];
        if (!eval_decoded_vs(mod, buf, i, v)) return 0;
        g->clip[i].x = (double)v[0];
        g->clip[i].y = (double)v[1];
        g->clip[i].z = (double)v[2];
        g->clip[i].w = (double)v[3];
        if (!item326_ref_ndc(&g->clip[i], g->ndc[i])) return 0;
        if (!item326_ref_viewport(g->ndc[i], w, h, &g->scr[i])) return 0;
    }
    g->area_ndc = item326_ref_area2_ndc(g->ndc);
    g->area_screen = item326_ref_area2_screen(g->scr);
    return item326_ref_rasterize(g->scr, w, h, &g->cov);
}

static int geom_clip_equal(const geom_t *a, const geom_t *b)
{
    for (uint32_t i = 0; i < 3u; i++) {
        if (memcmp(&a->clip[i], &b->clip[i], sizeof(item326_clip_t)) != 0) return 0;
        for (uint32_t c = 0; c < 3u; c++)
            if (a->ndc[i][c] != b->ndc[i][c]) return 0;
        if (a->scr[i].x != b->scr[i].x || a->scr[i].y != b->scr[i].y ||
            a->scr[i].z != b->scr[i].z)
            return 0;
    }
    return a->area_ndc == b->area_ndc && a->area_screen == b->area_screen &&
           item326_ref_coverage_equal(&a->cov, &b->cov);
}

static int geom_clip_changed(const geom_t *a, const geom_t *b)
{
    int diff_vert = 0;
    for (uint32_t i = 0; i < 3u; i++) {
        if (memcmp(&a->clip[i], &b->clip[i], sizeof(item326_clip_t)) != 0) diff_vert++;
    }
    return diff_vert == 3 &&
           a->area_ndc != b->area_ndc && a->area_screen != b->area_screen &&
           !item326_ref_coverage_equal(&a->cov, &b->cov);
}

static void build_triangle_buffers(uint8_t buf_a[ITEM326_REF_BUFFER_BYTES],
                                   uint8_t buf_b[ITEM326_REF_BUFFER_BYTES])
{
    /* A: w=1, NDC CCW positive (screen y-down negative), fully inside 64x32. */
    item326_ref_put_vertex(buf_a, 0u, -0.75f, -0.5f, 0.25f, 1.0f);
    item326_ref_put_vertex(buf_a, 1u,  0.75f, -0.5f, 0.25f, 1.0f);
    item326_ref_put_vertex(buf_a, 2u,  0.0f,   0.75f, 0.25f, 1.0f);
    /* B: non-unit w=2 (homogeneous divide), reversed winding, different shape. */
    item326_ref_put_vertex(buf_b, 0u,  0.5f, -1.0f, -0.5f, 2.0f);
    item326_ref_put_vertex(buf_b, 1u, -0.5f, -1.0f, -0.5f, 2.0f);
    item326_ref_put_vertex(buf_b, 2u,  0.0f,  1.0f,  0.5f, 2.0f);
}

static void test_reference_and_decode(void)
{
    spec_t s;
    item326_vs_handles_t h;
    fixture_t fx;
    memset(&s, 0, sizeof s);
    make_item326_vs_vbo_h(&s, "item326_vs_vbo", &h);
    build_fixture(&s, &fx);

    nvmtl_air_sem_module_t mod;
    int dec_status = 0;
    CHECK(decode_vs_fixture(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                            NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO, &mod, &dec_status));
    /* Decoded result is the VBO shape: entry takes buffer + vertex_id, 3 insts. */
    CHECK_EQ(mod.air_stage, NVMTL_AIR_SEM_STAGE_VERTEX);
    CHECK_EQ(mod.functions[0].param_count, 2u);
    CHECK_EQ(mod.functions[0].inst_count, 3u);
    CHECK_EQ(mod.functions[0].insts[0].kind, NVMTL_AIR_SEM_INST_CAST);
    CHECK_EQ(mod.functions[0].insts[1].kind, NVMTL_AIR_SEM_INST_GEP);
    CHECK_EQ(mod.functions[0].insts[2].kind, NVMTL_AIR_SEM_INST_LOAD);
    CHECK_EQ(mod.functions[0].insts[1].flags, NVMTL_AIR_SEM_INST_FLAG_INBOUNDS);
    CHECK_EQ(mod.functions[0].insts[2].align, 16u);
    /* VBO instructions stay refused without the VERTEX_VBO opt-in flag. */
    {
        nvmtl_air_sem_module_t m2;
        int st2 = 0;
        CHECK(!decode_vs_fixture(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &m2, &st2));
        CHECK_EQ(st2, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
        CHECK(!decode_vs_fixture(&fx, NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO, &m2, &st2));
    }

    uint8_t buf_a[ITEM326_REF_BUFFER_BYTES], buf_b[ITEM326_REF_BUFFER_BYTES];
    build_triangle_buffers(buf_a, buf_b);
    geom_t ga_ref, ga_dec, gb_ref, gb_dec;
    CHECK(geom_from_reference(buf_a, REF_W, REF_H, &ga_ref));
    CHECK(geom_from_reference(buf_b, REF_W, REF_H, &gb_ref));
    CHECK(geom_from_decoded(&mod, buf_a, REF_W, REF_H, &ga_dec));
    CHECK(geom_from_decoded(&mod, buf_b, REF_W, REF_H, &gb_dec));
    /* Actual decoded VS semantics equal the independent raw-buffer reference. */
    CHECK(geom_clip_equal(&ga_ref, &ga_dec));
    CHECK(geom_clip_equal(&gb_ref, &gb_dec));
    /* Homogeneous coordinates, winding, viewport and coverage. */
    CHECK_EQ(ga_ref.clip[0].w, 1.0);
    CHECK_EQ(ga_ref.clip[1].w, 1.0);
    CHECK_EQ(ga_ref.clip[2].w, 1.0);
    CHECK_EQ(gb_ref.clip[0].w, 2.0);
    CHECK_EQ(gb_ref.clip[1].w, 2.0);
    CHECK_EQ(gb_ref.clip[2].w, 2.0);
    CHECK(ga_ref.area_ndc > 0.0);
    CHECK(ga_ref.area_screen < 0.0);
    CHECK(gb_ref.area_ndc < 0.0);
    CHECK(gb_ref.area_screen > 0.0);
    CHECK(item326_ref_triangle_inside_viewport(ga_ref.scr, REF_W, REF_H));
    CHECK(item326_ref_triangle_inside_viewport(gb_ref.scr, REF_W, REF_H));
    CHECK(ga_ref.cov.count > 0u && ga_ref.cov.count < REF_W * REF_H);
    CHECK(gb_ref.cov.count > 0u && gb_ref.cov.count < REF_W * REF_H);
    CHECK(ga_ref.cov.count != gb_ref.cov.count);
    CHECK(ga_ref.cov.checksum != gb_ref.cov.checksum);
    CHECK_EQ(ga_ref.cov.width, REF_W);
    CHECK_EQ(ga_ref.cov.height, REF_H);
    CHECK(ga_ref.cov.min_x <= ga_ref.cov.max_x && ga_ref.cov.min_y <= ga_ref.cov.max_y);
    CHECK_EQ(ga_ref.cov.max_x < REF_W, 1);
    CHECK_EQ(ga_ref.cov.max_y < REF_H, 1);
    /* Changing the vertex-buffer input changes every decoded output and coverage. */
    CHECK(geom_clip_changed(&ga_dec, &gb_dec));
    /* Non-unit w actually divided: B x=0.5/w=0.25, not 0.5. */
    CHECK(gb_ref.ndc[0][0] == 0.25 && gb_ref.clip[0].x == 0.5);
    /* w=0 is rejected by the homogeneous reference; out-of-range id rejected. */
    {
        uint8_t bad[ITEM326_REF_BUFFER_BYTES];
        memcpy(bad, buf_a, sizeof bad);
        item326_ref_put_vertex(bad, 1u, 0.5f, 0.5f, 0.0f, 0.0f);
        geom_t gbad;
        CHECK(!geom_from_reference(bad, REF_W, REF_H, &gbad));
        item326_clip_t c;
        CHECK(!item326_ref_clip_from_buffer(buf_a, 3u, &c));
        float v[4];
        CHECK(!eval_decoded_vs(&mod, buf_a, 3u, v));
    }

    /* Gateway canonical text: decoded output is a load/ret, never a hard-coded vector. */
    nvmtl_air_gateway_result_t gr;
    nvmtl_air_gateway_diag_t gd;
    memset(&gr, 0, sizeof gr); memset(&gd, 0, sizeof gd);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text(fx.data, fx.size,
                                               NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                               "item326_vs_vbo", NULL, 0u, &gr, &gd),
             NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(gd.guard_reason, NVMTL_AIR_GATEWAY_GUARD_OK);
    CHECK_HAS(gr.text, "define <4 x float> @item326_vs_vbo(ptr addrspace(1) %0, i32 %1)");
    CHECK_HAS(gr.text, "%2 = zext i32 %1 to i64");
    CHECK_HAS(gr.text, "getelementptr inbounds <4 x float>, ptr addrspace(1) %0, i64 %2");
    CHECK_HAS(gr.text, "load <4 x float>, ptr addrspace(1) %3, align 16");
    CHECK_HAS(gr.text, "ret <4 x float> %4");
    CHECK(strstr(gr.text, "ret <4 x float> <") == NULL);
    CHECK_HAS(gr.text, "!\"air.vertex_id\"");
    CHECK_HAS(gr.text, "!\"air.buffer\"");
    CHECK(gr.text_len > 0u && gr.text_len <= NVMTL_AIR_GATEWAY_MAX_TEXT_BYTES);
    CHECK_EQ(gr.stage, NVMTL_AIR_GATEWAY_STAGE_VERTEX);
    CHECK_STR(gr.entry_name, "item326_vs_vbo");
    CHECK_EQ(gr.decoder_id, NVMTL_AIR_GATEWAY_DECODER_ID_V3);
    nullarc_air_gateway_free(&gr);

    /* Auto mode validates the same expected identity without cache. */
    memset(&gr, 0, sizeof gr); memset(&gd, 0, sizeof gd);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text_auto(fx.data, fx.size,
                                                    NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                                    "item326_vs_vbo", NULL, 0u,
                                                    &gr, &gd), NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(gr.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
    nullarc_air_gateway_free(&gr);

    printf("EVIDENCE item326_ref wA=1 wB=2 ndcA_area2=%.4f ndcB_area2=%.4f "
           "screenA_area2=%.4f screenB_area2=%.4f covA=%u covB=%u covA_box=%u,%u..%u,%u "
           "changed=1 cpu_reference_only=1 gpu_pixels_not_proven=1\n",
           ga_ref.area_ndc, gb_ref.area_ndc, ga_ref.area_screen, gb_ref.area_screen,
           ga_ref.cov.count, gb_ref.cov.count,
           ga_ref.cov.min_x, ga_ref.cov.min_y, ga_ref.cov.max_x, ga_ref.cov.max_y);
}

/* ---- unsupported semantics negatives (gateway/decoder) ---- */

static void expect_gateway_reject(spec_t *s, const char *entry, const char *label)
{
    fixture_t fx;
    build_fixture(s, &fx);
    nvmtl_air_gateway_result_t r;
    nvmtl_air_gateway_diag_t d;
    memset(&r, 0, sizeof r); memset(&d, 0, sizeof d);
    int rc = nullarc_air_gateway_bytes_to_text(fx.data, fx.size,
                                               NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                               entry, NULL, 0u, &r, &d);
    if (rc == NVMTL_AIR_GATEWAY_OK) {
        fprintf(stderr, "FAIL negative fixture unexpectedly accepted: %s\n", label);
        g_failures++;
    }
    g_checks++;
    CHECK(r.text == NULL && r.text_len == 0u);
    nullarc_air_gateway_free(&r);
}

static void test_unsupported_semantics(void)
{
    spec_t s;
    item326_vs_handles_t h;

#define FRESH() make_item326_vs_vbo_h(&s, "item326_vs_vbo", &h)
    /* Buffer descriptor / metadata semantics. */
    FRESH(); s.md[h.s_read].str = "air.write";
    expect_gateway_reject(&s, "item326_vs_vbo", "buffer air.write");
    FRESH(); s.md[h.s_f4].str = "float3";
    expect_gateway_reject(&s, "item326_vs_vbo", "buffer float3 type");
    FRESH(); s.md[h.s_pos].str = "air.vertex_output";
    expect_gateway_reject(&s, "item326_vs_vbo", "wrong vertex output descriptor");
    FRESH(); s.md[h.s_vid].str = "air.instance_id";
    expect_gateway_reject(&s, "item326_vs_vbo", "wrong vertex id descriptor");
    FRESH(); s.md[h.s_uint].str = "int";
    expect_gateway_reject(&s, "item326_vs_vbo", "vertex id type name");
    FRESH(); s.mconst[2].sval = 8;
    expect_gateway_reject(&s, "item326_vs_vbo", "buffer size/align 8");
    FRESH(); s.mconst[1].sval = 16;
    expect_gateway_reject(&s, "item326_vs_vbo", "buffer count/address-space mismatch");
    FRESH(); s.md[h.m_arg].ops[4] = (int32_t)h.m_v0;
    expect_gateway_reject(&s, "item326_vs_vbo", "buffer location count 0");
    FRESH(); s.md[h.m_arg].ops[7] = (int32_t)h.m_v0;
    expect_gateway_reject(&s, "item326_vs_vbo", "buffer address space 0");
    /* Instruction semantics / ABI. */
    FRESH(); s.insts[0].ops[2] = NVMTL_AIR_SEM_CAST_SEXT;
    expect_gateway_reject(&s, "item326_vs_vbo", "sext cast");
    FRESH(); s.insts[1].ops[1] = (uint64_t)h.t_i32;
    expect_gateway_reject(&s, "item326_vs_vbo", "GEP i32 stride");
    FRESH(); s.insts[2].ops[1] = (uint64_t)h.t_i32;
    expect_gateway_reject(&s, "item326_vs_vbo", "LOAD i32 width");
    FRESH(); s.insts[1].ops[0] = 0u;
    expect_gateway_reject(&s, "item326_vs_vbo", "GEP without inbounds");
    FRESH(); s.insts[2].ops[2] = 3u;
    expect_gateway_reject(&s, "item326_vs_vbo", "LOAD align 4");
    FRESH(); s.insts[2].ops[3] = 1u;
    expect_gateway_reject(&s, "item326_vs_vbo", "volatile LOAD");
    FRESH(); s.insts[2].ops[0] = 4u; /* load from buffer arg directly, no GEP */
    expect_gateway_reject(&s, "item326_vs_vbo", "LOAD buffer base without GEP");
    FRESH(); s.insts[2].code = 44u; /* STORE */
    expect_gateway_reject(&s, "item326_vs_vbo", "STORE instruction");
    FRESH(); s.ninst = 2;
    expect_gateway_reject(&s, "item326_vs_vbo", "missing LOAD instruction");
    FRESH(); s.insts[0].ops[0] = 2u; /* cast pointer arg0 */
    expect_gateway_reject(&s, "item326_vs_vbo", "CAST wrong source");
    FRESH(); s.insts[1].ops[2] = 2u; /* GEP from i32 arg1 */
    expect_gateway_reject(&s, "item326_vs_vbo", "GEP wrong base");
    FRESH(); s.insts[1].ops[3] = 2u; /* GEP index arg1 i32 */
    expect_gateway_reject(&s, "item326_vs_vbo", "GEP uncast index");
    /* Unreachable metadata record. */
    FRESH(); (void)md_str(&s, "stray.annotation");
    expect_gateway_reject(&s, "item326_vs_vbo", "unreachable metadata");
    /* Fragment stage with VBO instruction shape is not accepted. */
    {
        FRESH();
        fixture_t fx;
        build_fixture(&s, &fx);
        nvmtl_air_gateway_result_t r;
        nvmtl_air_gateway_diag_t d;
        memset(&r, 0, sizeof r); memset(&d, 0, sizeof d);
        int rc = nullarc_air_gateway_bytes_to_text(fx.data, fx.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                                   "item326_vs_vbo", NULL, 0u, &r, &d);
        CHECK(rc != NVMTL_AIR_GATEWAY_OK);
        nullarc_air_gateway_free(&r);
    }
#undef FRESH
}

/* ---- gateway cache isolation for the new VS shape ---- */

static int write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    size_t n = strlen(text);
    int ok = (fwrite(text, 1, n, f) == n);
    fclose(f);
    return ok;
}

static int read_file(const char *path, char *buf, size_t cap, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(buf, 1, cap - 1u, f);
    fclose(f);
    buf[n] = 0;
    if (len) *len = n;
    return 1;
}

static int file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static void test_gateway_cache(const char *root)
{
    char cdir[PATH_MAX], legacy[PATH_MAX], oldns[PATH_MAX], oldfile[PATH_MAX];
    char ns[PATH_MAX], ckey[65], recpath[PATH_MAX];
    snprintf(cdir, sizeof cdir, "%s/item326_cache", root);
    mkdir(cdir, 0700);
    snprintf(legacy, sizeof legacy, "%s/legacy.cll", cdir);
    snprintf(oldns, sizeof oldns, "%s/%s", cdir, "air-cache-gateway-v2");
    snprintf(oldfile, sizeof oldfile, "%s/sentinel.airgw", oldns);
    mkdir(oldns, 0700);
    CHECK(write_file(legacy, "LEGACY-SENTINEL"));
    CHECK(write_file(oldfile, "OLD-NAMESPACE-SENTINEL"));

    spec_t s;
    item326_vs_handles_t h;
    fixture_t vs;
    make_item326_vs_vbo_h(&s, "item326_vs_vbo", &h);
    build_fixture(&s, &vs);

    /* Rejected input with a fresh cache root creates nothing. */
    {
        char rejdir[PATH_MAX], rejns[PATH_MAX];
        snprintf(rejdir, sizeof rejdir, "%s/item326_reject_cache", root);
        mkdir(rejdir, 0700);
        spec_t bad;
        item326_vs_handles_t hb;
        make_item326_vs_vbo_h(&bad, "item326_vs_vbo", &hb);
        bad.md[hb.s_read].str = "air.write";
        fixture_t bfx;
        build_fixture(&bad, &bfx);
        nvmtl_air_gateway_result_t r;
        nvmtl_air_gateway_diag_t d;
        memset(&r, 0, sizeof r); memset(&d, 0, sizeof d);
        CHECK(nullarc_air_gateway_bytes_to_text(bfx.data, bfx.size,
                                                NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                                "item326_vs_vbo", rejdir, 0u, &r, &d) !=
              NVMTL_AIR_GATEWAY_OK);
        nullarc_air_gateway_free(&r);
        snprintf(rejns, sizeof rejns, "%s/%s", rejdir,
                 NVMTL_AIR_GATEWAY_CACHE_NAMESPACE);
        struct stat st;
        CHECK(stat(rejns, &st) != 0);
    }

    /* Cold decode stores one isolated v3-namespace record. */
    nvmtl_air_gateway_result_t cold;
    nvmtl_air_gateway_diag_t cd;
    memset(&cold, 0, sizeof cold); memset(&cd, 0, sizeof cd);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text(vs.data, vs.size,
                                               NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                               "item326_vs_vbo", cdir, 0u, &cold, &cd),
             NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(cold.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
    CHECK_EQ(cd.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS);
    CHECK_EQ(cd.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_STORED);
    CHECK_EQ(nullarc_air_gateway_cache_key(vs.data, vs.size,
                                           NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                           "item326_vs_vbo", 0u, ckey),
             NVMTL_AIR_GATEWAY_OK);
    snprintf(ns, sizeof ns, "%s/%s", cdir, NVMTL_AIR_GATEWAY_CACHE_NAMESPACE);
    snprintf(recpath, sizeof recpath, "%s/%s%s", ns, ckey, NVMTL_AIR_GATEWAY_CACHE_EXT);
    CHECK(file_exists(recpath));
    uint8_t cold_sha[32];
    memcpy(cold_sha, cold.text_sha256, sizeof cold_sha);
    size_t cold_len = cold.text_len;
    char *golden = (char *)malloc(cold_len + 1u);
    CHECK(golden != NULL);
    if (golden) memcpy(golden, cold.text, cold_len + 1u);
    nullarc_air_gateway_free(&cold);
    /* Legacy files and the old Item 317 namespace are untouched. */
    {
        char b[128]; size_t n = 0;
        CHECK(read_file(legacy, b, sizeof b, &n));
        CHECK_STR(b, "LEGACY-SENTINEL");
        CHECK(read_file(oldfile, b, sizeof b, &n));
        CHECK_STR(b, "OLD-NAMESPACE-SENTINEL");
    }

    /* Warm decode hits isolated cache with identical text and hash. */
    nvmtl_air_gateway_result_t warm;
    nvmtl_air_gateway_diag_t wd;
    memset(&warm, 0, sizeof warm); memset(&wd, 0, sizeof wd);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text(vs.data, vs.size,
                                               NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                               "item326_vs_vbo", cdir, 0u,
                                               &warm, &wd),
             NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(warm.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
    CHECK_EQ(wd.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
    CHECK_EQ(warm.text_len, cold_len);
    CHECK_EQ(memcmp(warm.text_sha256, cold_sha, 32u), 0);
    CHECK(warm.text && golden && strcmp(warm.text, golden) == 0);
    nullarc_air_gateway_free(&warm);

    /* Corrupt cache record: rejected, removed/regenerated cold, never served. */
    {
        size_t rlen = 0;
        uint8_t *rbuf = (uint8_t *)malloc(NVMTL_AIR_GATEWAY_MAX_RECORD_BYTES);
        CHECK(rbuf != NULL);
        if (rbuf) {
            FILE *f = fopen(recpath, "rb");
            CHECK(f != NULL);
            if (f) {
                rlen = fread(rbuf, 1, NVMTL_AIR_GATEWAY_MAX_RECORD_BYTES, f);
                fclose(f);
            }
            CHECK(rlen > 0u);
            if (rlen > 0u) {
                rbuf[rlen - 1u] ^= 0x5Au;
                f = fopen(recpath, "wb");
                CHECK(f != NULL);
                if (f) { CHECK(fwrite(rbuf, 1, rlen, f) == rlen); fclose(f); }
                memset(&warm, 0, sizeof warm); memset(&wd, 0, sizeof wd);
                CHECK_EQ(nullarc_air_gateway_bytes_to_text(vs.data, vs.size,
                                                           NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                                           "item326_vs_vbo", cdir, 0u,
                                                           &warm, &wd),
                         NVMTL_AIR_GATEWAY_OK);
                CHECK_EQ(warm.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
                CHECK(wd.cache_lookup == NVMTL_AIR_GATEWAY_CACHE_LOOKUP_REJECTED);
                CHECK_EQ(memcmp(warm.text_sha256, cold_sha, 32u), 0);
                nullarc_air_gateway_free(&warm);
                CHECK(file_exists(recpath));
            }
            free(rbuf);
        }
    }
    free(golden);
    /* Legacy sentinels remain untouched after corrupt-record regeneration. */
    {
        char b[128]; size_t n = 0;
        CHECK(read_file(legacy, b, sizeof b, &n));
        CHECK_STR(b, "LEGACY-SENTINEL");
        CHECK(read_file(oldfile, b, sizeof b, &n));
        CHECK_STR(b, "OLD-NAMESPACE-SENTINEL");
    }
    /* Constant PS fixture uses a distinct key and never disturbs the VS record. */
    {
        spec_t ps_s;
        fixture_t ps_fx;
        memset(&ps_s, 0, sizeof ps_s);
        make_item326_ps_const(&ps_s, "item326_ps_const");
        build_fixture(&ps_s, &ps_fx);
        char pskey[65], psrec[PATH_MAX];
        CHECK_EQ(nullarc_air_gateway_cache_key(ps_fx.data, ps_fx.size,
                                               NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                               "item326_ps_const", 0u, pskey),
                 NVMTL_AIR_GATEWAY_OK);
        snprintf(psrec, sizeof psrec, "%s/%s%s", ns, pskey, NVMTL_AIR_GATEWAY_CACHE_EXT);
        nvmtl_air_gateway_result_t pr;
        nvmtl_air_gateway_diag_t pd;
        memset(&pr, 0, sizeof pr); memset(&pd, 0, sizeof pd);
        CHECK_EQ(nullarc_air_gateway_bytes_to_text(ps_fx.data, ps_fx.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                                   "item326_ps_const", cdir, 0u, &pr, &pd),
                 NVMTL_AIR_GATEWAY_OK);
        CHECK(file_exists(psrec));
        CHECK(strcmp(pskey, ckey) != 0);
        nullarc_air_gateway_free(&pr);
        CHECK(file_exists(recpath));
    }
}

/* ---- synthetic NVSC pipeline/capture tests (hermetic) ---- */

static int pm4_has_gs_user_data(const nvmtl_air_render_draw_record_t *rec,
                                uint64_t va)
{
    const uint32_t lo = (uint32_t)(va & 0xFFFFFFFFu);
    const uint32_t hi = (uint32_t)(va >> 32);
    const uint32_t hdr = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_SH_REG, 3u);
    const uint32_t idx = NVMTL_GFX11_SH_IDX(NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0);
    for (uint32_t i = 0; i + 3u < rec->pm4_dwords; i++) {
        if (rec->pm4_ib[i] == hdr && rec->pm4_ib[i + 1u] == idx &&
            rec->pm4_ib[i + 2u] == lo && rec->pm4_ib[i + 3u] == hi)
            return 1;
    }
    return 0;
}

static void *aligned_alloc_block(size_t alignment, size_t bytes)
{
    void *p = NULL;
    if (posix_memalign(&p, alignment, bytes) != 0) return NULL;
    memset(p, 0, bytes);
    return p;
}

static void test_synth_vbo_capture(void)
{
    char e[256]; e[0] = 0;
    nvmtl_air_render_pipeline_t *p = create_synth_pipeline(1, 1u, e, sizeof e);
    CHECK(p != NULL);
    nvmtl_air_render_pipeline_info_t info;
    memset(&info, 0, sizeof info);
    CHECK_EQ(nvmtl_air_render_pipeline_info(p, &info), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(info.has_vertex_buffer, 1u);
    CHECK_EQ(info.vertex_buffer_binding, 1u);
    CHECK_EQ(info.vertex_buffer_type_size, 16u);
    CHECK_EQ(info.vertex_buffer_type_align, 16u);
    CHECK_EQ(info.vs.n_buffers, 1u);
    CHECK_EQ(info.vs.user_sgprs, 2u);
    CHECK_EQ(info.vs.buffer_binding[0], 1u);
    CHECK_EQ(info.vs.arg_slot_kind[0], NULLARC_AIR_NIR_SLOT_BUFFER);
    CHECK_EQ(info.vs.arg_slot_offset[0], 0u);
    CHECK_EQ(info.vs.arg_slot_size[0], 2u);
    CHECK_EQ(info.has_fragment_buffer, 0u);

    void *target = aligned_alloc_block(4096, 0x4000);
    void *vbuf = aligned_alloc_block(256, ITEM326_REF_BUFFER_BYTES);
    CHECK(target && vbuf);
    if (target && vbuf) {
        memset(target, 0x5A, 0x4000);
        memset(vbuf, 0xC3, ITEM326_REF_BUFFER_BYTES);
        uint8_t vcopy[ITEM326_REF_BUFFER_BYTES];
        memcpy(vcopy, vbuf, sizeof vcopy);

        nvmtl_air_render_capture_t *c = NULL;
        CHECK_EQ(nvmtl_air_render_capture_create(&c, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x10u,
                                                       (uint64_t)(uintptr_t)target, 0x4000u),
                 NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x20u,
                                                       (uint64_t)(uintptr_t)vbuf,
                                                       ITEM326_REF_BUFFER_BYTES),
                 NVMTL_AIR_RENDER_OK);
        float clear[4] = { 0.1f, 0.2f, 0.3f, 1.0f };
        CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 0x10u, REF_W, REF_H, REF_PITCH,
                                                     NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                     NVMTL_AIR_RENDER_LOAD_CLEAR,
                                                     NVMTL_AIR_RENDER_STORE_STORE,
                                                     clear, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_set_pipeline(c, p, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX,
                                                      1u, 0x20u, 0u,
                                                      ITEM326_REF_BUFFER_BYTES,
                                                      e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                               e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_end(c, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_validate(c, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_draw_count(c), 1u);
        nvmtl_air_render_draw_record_t rec;
        memset(&rec, 0, sizeof rec);
        CHECK_EQ(nvmtl_air_render_capture_draw_record(c, 0u, &rec), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(rec.vertex_buffer_count, 1u);
        CHECK_EQ(rec.vertex_binding, 1u);
        CHECK_EQ(rec.vertex_resource_id, 0x20u);
        CHECK_EQ(rec.vertex_base, (uint64_t)(uintptr_t)vbuf);
        CHECK_EQ(rec.vertex_offset, 0u);
        CHECK_EQ(rec.vertex_length, ITEM326_REF_BUFFER_BYTES);
        CHECK_EQ(rec.vertex_required, ITEM326_REF_BUFFER_BYTES);
        CHECK_EQ(rec.pipeline.has_vertex_buffer, 1u);
        CHECK_EQ(rec.pipeline.vertex_buffer_binding, 1u);
        CHECK_EQ(rec.g1_draws_emitted, 2u); /* clear quad + triangle draw */
        CHECK_EQ(rec.g1_emitted_attr_ring, 1u);
        CHECK_EQ(rec.g1_emitted_clear_quad, 1u);
        CHECK(rec.pm4_dwords > 0u && rec.pm4_dwords <= NVMTL_AIR_RENDER_MAX_PM4_DWORDS);
        CHECK(pm4_has_gs_user_data(&rec, (uint64_t)(uintptr_t)vbuf));
        /* CPU capture only: host target and vertex buffer bytes are untouched. */
        {
            const uint8_t *t = (const uint8_t *)target;
            int unchanged = 1;
            for (size_t i = 0; i < 0x4000u; i++) if (t[i] != 0x5A) { unchanged = 0; break; }
            CHECK(unchanged);
            CHECK(memcmp(vbuf, vcopy, sizeof vcopy) == 0);
        }
        uint32_t refs = 0u;
        CHECK_EQ(nvmtl_air_render_capture_resource_refs(c, 0x20u, &refs), NVMTL_AIR_RENDER_OK);
        CHECK(refs >= 2u);
        CHECK_EQ(nvmtl_air_render_capture_resource_release(c, 0x20u), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_validate(c, e, sizeof e), NVMTL_AIR_RENDER_OK);
        nvmtl_air_render_capture_destroy(c);
    }
    free(vbuf);
    free(target);
    nvmtl_air_render_pipeline_destroy(p);
}

static void test_synth_pipeline_negatives(void)
{
    char e[256]; e[0] = 0;
    nvsc_fixture_t vs, ps;
    nvmtl_air_render_pipeline_t *p = NULL;
    make_synth_pair(&vs, &ps, 1, 1u);
    CHECK_EQ(nvmtl_air_render_pipeline_create(vs.data, vs.len, ps.data, ps.len,
                                              &p, e, sizeof e), NVMTL_AIR_RENDER_OK);
    nvmtl_air_render_pipeline_destroy(p);
    p = NULL;

    struct { const char *label; size_t off; uint32_t val; } muts[] = {
        { "vs buffer binding 31", NVMTL_AIR_NVSC_OFF_BUFFER_BINDING, 31u },
        { "vs buffer access write", NVMTL_AIR_NVSC_OFF_BUFFER_ACCESS, NVMTL_AIR_NVSC_ACCESS_WRITE },
        { "vs buffer size 8", NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_SIZE, 8u },
        { "vs buffer align 8", NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_ALIGN, 8u },
        { "vs buffer flags 0", NVMTL_AIR_NVSC_OFF_BUFFER_FLAGS, 0u },
        { "vs user sgprs 0", NVMTL_AIR_NVSC_OFF_USER_SGPR_COUNT, 0u },
        { "vs n buffers 2", NVMTL_AIR_NVSC_OFF_N_BUFFERS, 2u },
        { "vs n buffers 0", NVMTL_AIR_NVSC_OFF_N_BUFFERS, 0u },
        { "vs arg slot kind scalar", NVMTL_AIR_NVSC_OFF_ARG_SLOTS, NULLARC_AIR_NIR_SLOT_SCALAR },
        { "vs arg slot index 1", NVMTL_AIR_NVSC_OFF_ARG_SLOTS + 4u, 1u },
        { "vs arg slot offset 8", NVMTL_AIR_NVSC_OFF_ARG_SLOTS + 8u, 8u },
        { "vs arg slot size 1", NVMTL_AIR_NVSC_OFF_ARG_SLOTS + 12u, 1u },
        { "vs pos format 0", NVMTL_AIR_NVSC_OFF_GFX_SPI_SHADER_POS_FORMAT, 0u },
        { "vs attr ring feature", NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS,
          NVMTL_AIR_NVSC_GFX_FEATURE_VS_HAS_ATTR_RING },
    };
    for (size_t i = 0; i < sizeof muts / sizeof muts[0]; i++) {
        nvsc_fixture_t m = vs;
        put32(m.data + muts[i].off, muts[i].val);
        int rc = nvmtl_air_render_pipeline_create(m.data, m.len, ps.data, ps.len,
                                                  &p, e, sizeof e);
        if (rc == NVMTL_AIR_RENDER_OK) {
            fprintf(stderr, "FAIL synthetic VS negative accepted: %s\n", muts[i].label);
            g_failures++;
        }
        g_checks++;
        CHECK(p == NULL);
    }
    /* Missing slot table for 1 buffer. */
    {
        nvsc_fixture_t m = vs;
        put32(m.data + NVMTL_AIR_NVSC_OFF_N_ARG_SLOTS, 0u);
        put32(m.data + NVMTL_AIR_NVSC_OFF_ARG_SLOTS, 0u);
        put32(m.data + NVMTL_AIR_NVSC_OFF_ARG_SLOTS + 4u, 0u);
        put32(m.data + NVMTL_AIR_NVSC_OFF_ARG_SLOTS + 8u, 0u);
        put32(m.data + NVMTL_AIR_NVSC_OFF_ARG_SLOTS + 12u, 0u);
        CHECK(nvmtl_air_render_pipeline_create(m.data, m.len, ps.data, ps.len,
                                               &p, e, sizeof e) != NVMTL_AIR_RENDER_OK);
        CHECK(p == NULL);
    }
}

static void test_synth_capture_negatives(void)
{
    char e[256]; e[0] = 0;
    float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    void *target = aligned_alloc_block(4096, 0x4000);
    void *vbuf_small = aligned_alloc_block(256, 64);
    void *vbuf_47 = aligned_alloc_block(256, 64);
    void *vbuf_63 = aligned_alloc_block(256, 80);
    CHECK(target && vbuf_small && vbuf_47 && vbuf_63);
    nvmtl_air_render_pipeline_t *p = create_synth_pipeline(1, 1u, e, sizeof e);
    CHECK(p != NULL);

    for (int which = 0; which < 10; which++) {
        nvmtl_air_render_capture_t *c = NULL;
        CHECK_EQ(nvmtl_air_render_capture_create(&c, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x10u,
                                                       (uint64_t)(uintptr_t)target, 0x4000u),
                 NVMTL_AIR_RENDER_OK);
        uint64_t vlen = ITEM326_REF_BUFFER_BYTES;
        uint64_t vbase = (uint64_t)(uintptr_t)vbuf_small;
        if (which == 5) { vlen = 47u; vbase = (uint64_t)(uintptr_t)vbuf_47; }
        else if (which == 6) { vlen = 63u; vbase = (uint64_t)(uintptr_t)vbuf_63; }
        CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x20u, vbase, vlen),
                 NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 0x10u, REF_W, REF_H, REF_PITCH,
                                                     NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                     NVMTL_AIR_RENDER_LOAD_DONT_CARE,
                                                     NVMTL_AIR_RENDER_STORE_STORE,
                                                     clear, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_set_pipeline(c, p, e, sizeof e), NVMTL_AIR_RENDER_OK);
        int want = NVMTL_AIR_RENDER_OK;
        switch (which) {
        case 0: /* missing binding */
            want = NVMTL_AIR_RENDER_ERR_BIND_UNBOUND;
            break;
        case 1: /* wrong binding index: pipeline wants 1 */
            CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX,
                                                          0u, 0x20u, 0u, vlen, e, sizeof e),
                     NVMTL_AIR_RENDER_OK);
            want = NVMTL_AIR_RENDER_ERR_BIND_UNBOUND;
            break;
        case 2: /* wrong stage: fragment binding does not satisfy VS */
            CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_FRAGMENT,
                                                          1u, 0x20u, 0u, vlen, e, sizeof e),
                     NVMTL_AIR_RENDER_OK);
            want = NVMTL_AIR_RENDER_ERR_BIND_UNBOUND;
            break;
        case 3: /* 16-byte alignment required */
            CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX,
                                                          1u, 0x20u, 8u, vlen, e, sizeof e),
                     NVMTL_AIR_RENDER_OK);
            want = NVMTL_AIR_RENDER_ERR_BIND_ALIGN;
            break;
        case 4: /* offset+48 past length 48 */
            CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX,
                                                          1u, 0x20u, 16u, vlen, e, sizeof e),
                     NVMTL_AIR_RENDER_OK);
            want = NVMTL_AIR_RENDER_ERR_BIND_BOUNDS;
            break;
        case 5: /* length 47 is one byte short */
            CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX,
                                                          1u, 0x20u, 0u, vlen, e, sizeof e),
                     NVMTL_AIR_RENDER_OK);
            want = NVMTL_AIR_RENDER_ERR_BIND_BOUNDS;
            break;
        case 6: /* offset 16 leaves 47 bytes */
            CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX,
                                                          1u, 0x20u, 16u, vlen, e, sizeof e),
                     NVMTL_AIR_RENDER_OK);
            want = NVMTL_AIR_RENDER_ERR_BIND_BOUNDS;
            break;
        case 7: /* bind at offset==length is rejected at bind */
            CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX,
                                                          1u, 0x20u, vlen, vlen, e, sizeof e),
                     NVMTL_AIR_RENDER_ERR_BIND_BOUNDS);
            want = NVMTL_AIR_RENDER_ERR_BIND_UNBOUND;
            break;
        case 8: /* released resource cannot be bound */
            CHECK_EQ(nvmtl_air_render_capture_resource_release(c, 0x20u), NVMTL_AIR_RENDER_OK);
            CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX,
                                                          1u, 0x20u, 0u, vlen, e, sizeof e),
                     NVMTL_AIR_RENDER_ERR_BIND_LIFETIME);
            want = NVMTL_AIR_RENDER_ERR_BIND_UNBOUND;
            break;
        default: /* bound then unbound */
            CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX,
                                                          1u, 0x20u, 0u, vlen, e, sizeof e),
                     NVMTL_AIR_RENDER_OK);
            CHECK_EQ(nvmtl_air_render_capture_unbind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX,
                                                            1u, e, sizeof e),
                     NVMTL_AIR_RENDER_OK);
            want = NVMTL_AIR_RENDER_ERR_BIND_UNBOUND;
            break;
        }
        CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                               e, sizeof e), want);
        CHECK_EQ(nvmtl_air_render_capture_draw_count(c), 0u);
        CHECK_EQ(nvmtl_air_render_capture_end(c, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_validate(c, e, sizeof e),
                 NVMTL_AIR_RENDER_ERR_CAPTURE_EMPTY);
        nvmtl_air_render_capture_destroy(c);
    }

    /* Ordering/lifetime negatives with a valid VBO draw. */
    {
        nvmtl_air_render_capture_t *c = NULL;
        CHECK_EQ(nvmtl_air_render_capture_create(&c, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x10u,
                                                       (uint64_t)(uintptr_t)target, 0x4000u),
                 NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x20u,
                                                       (uint64_t)(uintptr_t)vbuf_small,
                                                       ITEM326_REF_BUFFER_BYTES),
                 NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                               e, sizeof e), NVMTL_AIR_RENDER_ERR_NO_PIPELINE);
        CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 0x10u, REF_W, REF_H, REF_PITCH,
                                                     NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                     NVMTL_AIR_RENDER_LOAD_DONT_CARE,
                                                     NVMTL_AIR_RENDER_STORE_STORE,
                                                     clear, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_set_pipeline(c, p, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX,
                                                      1u, 0x20u, 0u,
                                                      ITEM326_REF_BUFFER_BYTES,
                                                      e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                               e, sizeof e), NVMTL_AIR_RENDER_OK);
        nvmtl_air_render_pipeline_t *p2 = create_synth_pipeline(1, 1u, e, sizeof e);
        CHECK(p2 != NULL);
        CHECK_EQ(nvmtl_air_render_capture_set_pipeline(c, p2, e, sizeof e),
                 NVMTL_AIR_RENDER_ERR_ORDER);
        nvmtl_air_render_pipeline_destroy(p2);
        CHECK_EQ(nvmtl_air_render_capture_validate(c, e, sizeof e), NVMTL_AIR_RENDER_ERR_ORDER);
        CHECK_EQ(nvmtl_air_render_capture_end(c, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_end(c, e, sizeof e), NVMTL_AIR_RENDER_ERR_ENDED);
        CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                               e, sizeof e), NVMTL_AIR_RENDER_ERR_ENDED);
        CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX,
                                                      1u, 0x20u, 0u, 48u, e, sizeof e),
                 NVMTL_AIR_RENDER_ERR_ENDED);
        CHECK_EQ(nvmtl_air_render_capture_validate(c, e, sizeof e), NVMTL_AIR_RENDER_OK);
        /* Capture retains the vertex buffer after the app releases it. */
        CHECK_EQ(nvmtl_air_render_capture_resource_release(c, 0x20u), NVMTL_AIR_RENDER_OK);
        uint32_t refs = 0u;
        CHECK_EQ(nvmtl_air_render_capture_resource_refs(c, 0x20u, &refs), NVMTL_AIR_RENDER_OK);
        CHECK(refs >= 2u);
        CHECK_EQ(nvmtl_air_render_capture_validate(c, e, sizeof e), NVMTL_AIR_RENDER_OK);
        nvmtl_air_render_capture_destroy(c);
    }
    nvmtl_air_render_pipeline_destroy(p);
    free(vbuf_63);
    free(vbuf_47);
    free(vbuf_small);
    free(target);
}

#ifndef ITEM326_NO_FRONTEND
static int g_dlopen_calls, g_dlopen_forbidden, g_forbidden_calls;
static char g_last_dlopen[PATH_MAX];
void *test_dlopen(const char *path, int flags);
void *test_dlsym(void *handle, const char *sym);
void *test_dlopen(const char *path, int flags)
{
    g_dlopen_calls++;
    if (path) {
        size_t n = strlen(path);
        if (n >= sizeof g_last_dlopen) n = sizeof g_last_dlopen - 1u;
        memcpy(g_last_dlopen, path, n); g_last_dlopen[n] = 0;
        static const char *const bad[] = { "libLLVM", "air-runtime", "air-opt",
            "libnvmtl_translate", "translate", "libvulkan", "vulkan", "libnvk",
            "radeon", "Radeon", "turnip", "Turnip" };
        for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
            if (strstr(path, bad[i])) { g_dlopen_forbidden++; g_forbidden_calls++; }
    }
    return dlopen(path, flags);
}
void *test_dlsym(void *handle, const char *sym) { return dlsym(handle, sym); }

static void set_frontend_env(const char *dylib)
{
    unsetenv("NVMTL_AIR_COMPILER_TEX"); unsetenv("NVMTL_AIR_COMPILER_PHASE15");
    unsetenv("NVMTL_AIR_COMPILER_ARGBUF"); unsetenv("NVMTL_AIR_COMPILER_TEX3D");
    unsetenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT"); unsetenv("NVMTL_RENDER_G2_AIR_NIR");
    setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
    setenv("NVMTL_AIR_NIR_CACHE", "0", 1);
    unsetenv("NVMTL_COMPUTE_BACKEND"); unsetenv("NVMTL_AIR_COMPILER");
    unsetenv("NVMTL_AIR_GRAPHICS_COMPILER");
    if (dylib) setenv("NVMTL_AIR_NIR_DYLIB", dylib, 1); else unsetenv("NVMTL_AIR_NIR_DYLIB");
    nvmtl_air_nir_loader_reset(); nvmtl_air_nir_telemetry_reset();
    g_dlopen_calls = 0; g_dlopen_forbidden = 0; g_last_dlopen[0] = 0;
}

static void case_dir(const char *root, const char *tag, char *out, size_t out_len)
{
    snprintf(out, out_len, "%s/%s", root, tag);
    (void)mkdir(out, 0700);
}

static unsigned long long fnv1a(const uint8_t *p, size_t n)
{
    unsigned long long h = 14695981039346656037ull;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

static int compile_real(const char *root, const char *dylib, const char *tag,
                        fixture_t *fx, uint32_t stage, const char *entry,
                        nvmtl_air_strict_compile_result_t *cr,
                        nvsc_fixture_t *blob)
{
    char d[PATH_MAX];
    case_dir(root, tag, d, sizeof d);
    set_frontend_env(dylib);
    memset(cr, 0, sizeof *cr);
    int rc = nvmtl_air_strict_compile_expected(fx->data, fx->size, stage, entry,
                                               d, 0u, cr);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(cr->status, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(cr->native_kind, NVMTL_AIR_STRICT_NATIVE_GRAPHICS);
    CHECK_EQ(cr->native_status, NULLARC_AIR_NIR_OK);
    CHECK_STR(cr->native_error, "");
    CHECK_EQ(g_forbidden_calls, 0);
    CHECK_EQ(g_dlopen_forbidden, 0);
    CHECK(g_dlopen_calls >= 1);
    CHECK_HAS(g_last_dlopen, "libnullarc_air_nir.dylib");
    uint8_t *raw = NULL; size_t raw_len = 0u;
    CHECK_EQ(nvmtl_air_strict_compile_serialize(cr, &raw, &raw_len), 0);
    CHECK(raw != NULL && raw_len > NVMTL_AIR_NVSC_HEADER_BYTES &&
          raw_len <= sizeof blob->data);
    if (raw && raw_len <= sizeof blob->data) {
        memcpy(blob->data, raw, raw_len);
        blob->len = raw_len;
    }
    free(raw);
    return rc;
}

static void test_real_mesa(const char *root, const char *dylib)
{
    set_frontend_env(dylib);
    spec_t s;
    item326_vs_handles_t h;
    fixture_t vs, ps;
    make_item326_vs_vbo_h(&s, "item326_vs_vbo", &h);
    build_fixture(&s, &vs);
    memset(&s, 0, sizeof s);
    make_item326_ps_const(&s, "item326_ps_const");
    build_fixture(&s, &ps);

    nvmtl_air_strict_compile_result_t cvs, cps;
    nvsc_fixture_t bvs, bps;
    memset(&bvs, 0, sizeof bvs); memset(&bps, 0, sizeof bps);
    compile_real(root, dylib, "real_vs_vbo", &vs, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                 "item326_vs_vbo", &cvs, &bvs);
    compile_real(root, dylib, "real_ps_const", &ps, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                 "item326_ps_const", &cps, &bps);

    /* Canonical gateway text from strict compile carries the decoded VBO ops. */
    CHECK_HAS(cvs.text.gw.text, "load <4 x float>, ptr addrspace(1) %3, align 16");
    CHECK_HAS(cvs.text.gw.text, "ret <4 x float> %4");
    CHECK(strstr(cvs.text.gw.text, "ret <4 x float> <") == NULL);
    CHECK_EQ(cvs.graphics.stage, NULLARC_AIR_NIR_STAGE_VERTEX);
    CHECK_EQ(cvs.graphics.wave_size, 32u);
    CHECK_EQ(cvs.graphics.num_outputs, 1u);
    CHECK_EQ(cvs.graphics.num_inputs, 0u);
    CHECK_EQ(cvs.graphics.n_buffers, 1u);
    CHECK_EQ(cvs.graphics.user_sgprs, 2u);
    CHECK_EQ(cvs.graphics.n_arg_slots, 1u);
    CHECK_EQ(cvs.graphics.arg_slots[0].kind, NULLARC_AIR_NIR_SLOT_BUFFER);
    CHECK_EQ(cvs.graphics.arg_slots[0].index, 0u);
    CHECK_EQ(cvs.graphics.arg_slots[0].offset, 0u);
    CHECK_EQ(cvs.graphics.arg_slots[0].size, 2u);
    CHECK_EQ(cvs.graphics.vs_param_exports, 0u);
    CHECK_EQ(cvs.graphics.vs_has_attr_ring, 0u);
    CHECK(cvs.graphics.spi_shader_pos_format != 0u);
    CHECK_EQ(cvs.graphics.has_textures, 0u);
    CHECK_EQ(cvs.graphics.has_discard, 0u);
    CHECK_EQ(bvs.data[NVMTL_AIR_NVSC_OFF_LAYOUT_VALID], 1u);
    CHECK_EQ(bvs.data[NVMTL_AIR_NVSC_OFF_GFX_NUM_OUTPUTS], 1u);
    uint32_t bind0 = 0u, bsize = 0u, balign = 0u, baccess = 0u, bflags = 0u;
    memcpy(&bind0, bvs.data + NVMTL_AIR_NVSC_OFF_BUFFER_BINDING, 4u);
    memcpy(&baccess, bvs.data + NVMTL_AIR_NVSC_OFF_BUFFER_ACCESS, 4u);
    memcpy(&bsize, bvs.data + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_SIZE, 4u);
    memcpy(&balign, bvs.data + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_ALIGN, 4u);
    memcpy(&bflags, bvs.data + NVMTL_AIR_NVSC_OFF_BUFFER_FLAGS, 4u);
    CHECK_EQ(bind0, 1u);
    CHECK_EQ(baccess, NVMTL_AIR_NVSC_ACCESS_READ);
    CHECK_EQ(bsize, 16u);
    CHECK_EQ(balign, 16u);
    CHECK_EQ(bflags, NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED);
    CHECK_EQ(cps.graphics.stage, NULLARC_AIR_NIR_STAGE_FRAGMENT);
    CHECK_EQ(cps.graphics.num_outputs, 1u);
    CHECK_EQ(cps.graphics.spi_shader_col_format, 4u);
    CHECK_EQ(cps.graphics.cb_shader_mask, 0xFu);

    nvmtl_air_render_pipeline_t *rp = NULL;
    char e[256]; e[0] = 0;
    CHECK_EQ(nvmtl_air_render_pipeline_create(bvs.data, bvs.len, bps.data, bps.len,
                                              &rp, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK(rp != NULL);
    nvmtl_air_render_pipeline_info_t rinfo;
    memset(&rinfo, 0, sizeof rinfo);
    CHECK_EQ(nvmtl_air_render_pipeline_info(rp, &rinfo), NVMTL_AIR_RENDER_OK);
    CHECK_STR(rinfo.vs.entry_name, "item326_vs_vbo");
    CHECK_STR(rinfo.ps.entry_name, "item326_ps_const");
    CHECK_EQ(rinfo.has_vertex_buffer, 1u);
    CHECK_EQ(rinfo.vertex_buffer_binding, 1u);
    CHECK_EQ(rinfo.vertex_buffer_type_size, 16u);
    CHECK_EQ(rinfo.vertex_buffer_type_align, 16u);
    CHECK_EQ(rinfo.vs.isa_bytes, cvs.graphics.isa_bytes);
    CHECK_EQ(rinfo.ps.isa_bytes, cps.graphics.isa_bytes);
    CHECK_EQ(rinfo.vs.isa_fnv1a64, fnv1a(cvs.graphics.isa, cvs.graphics.isa_bytes));
    CHECK_EQ(rinfo.ps.isa_fnv1a64, fnv1a(cps.graphics.isa, cps.graphics.isa_bytes));
    CHECK_EQ(rinfo.vs.rsrc1, cvs.graphics.rsrc1);
    CHECK_EQ(rinfo.vs.rsrc2, cvs.graphics.rsrc2);
    CHECK_EQ(rinfo.vs.rsrc3, cvs.graphics.rsrc3);
    CHECK_EQ(rinfo.vs.rsrc4, cvs.graphics.rsrc4);
    CHECK_EQ(rinfo.ps.rsrc1, cps.graphics.rsrc1);
    CHECK_EQ(rinfo.ps.rsrc2, cps.graphics.rsrc2);
    CHECK_EQ(rinfo.ps.rsrc3, cps.graphics.rsrc3);
    CHECK_EQ(rinfo.ps.rsrc4, cps.graphics.rsrc4);
    CHECK_EQ(rinfo.has_fragment_buffer, 0u);

    /* Capture with real Mesa VS ISA + a real 48-byte vertex buffer binding. */
    void *target = aligned_alloc_block(4096, 0x4000);
    void *vbuf = aligned_alloc_block(256, ITEM326_REF_BUFFER_BYTES);
    CHECK(target && vbuf);
    if (target && vbuf) {
        memset(target, 0x5A, 0x4000);
        uint8_t buf_a[ITEM326_REF_BUFFER_BYTES], buf_b[ITEM326_REF_BUFFER_BYTES];
        build_triangle_buffers(buf_a, buf_b);
        memcpy(vbuf, buf_a, sizeof buf_a);

        /* Decode the same fixture and cross-check reference against decoded ops. */
        nvmtl_air_sem_module_t mod;
        int dec_status = 0;
        CHECK(decode_vs_fixture(&vs, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                                NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO, &mod, &dec_status));
        geom_t ga_ref, ga_dec, gb_ref, gb_dec;
        CHECK(geom_from_reference(buf_a, REF_W, REF_H, &ga_ref));
        CHECK(geom_from_reference(buf_b, REF_W, REF_H, &gb_ref));
        CHECK(geom_from_decoded(&mod, buf_a, REF_W, REF_H, &ga_dec));
        CHECK(geom_from_decoded(&mod, buf_b, REF_W, REF_H, &gb_dec));
        CHECK(geom_clip_equal(&ga_ref, &ga_dec));
        CHECK(geom_clip_equal(&gb_ref, &gb_dec));
        CHECK(geom_clip_changed(&ga_dec, &gb_dec));
        CHECK(ga_ref.area_ndc > 0.0 && gb_ref.area_ndc < 0.0);
        CHECK(ga_ref.cov.count > 0u && gb_ref.cov.count > 0u);
        CHECK(item326_ref_triangle_inside_viewport(ga_ref.scr, REF_W, REF_H));
        CHECK(item326_ref_triangle_inside_viewport(gb_ref.scr, REF_W, REF_H));

        nvmtl_air_render_capture_t *c = NULL;
        CHECK_EQ(nvmtl_air_render_capture_create(&c, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x10u,
                                                       (uint64_t)(uintptr_t)target, 0x4000u),
                 NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x20u,
                                                       (uint64_t)(uintptr_t)vbuf,
                                                       ITEM326_REF_BUFFER_BYTES),
                 NVMTL_AIR_RENDER_OK);
        float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 0x10u, REF_W, REF_H, REF_PITCH,
                                                     NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                     NVMTL_AIR_RENDER_LOAD_DONT_CARE,
                                                     NVMTL_AIR_RENDER_STORE_STORE,
                                                     clear, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_set_pipeline(c, rp, e, sizeof e), NVMTL_AIR_RENDER_OK);
        float vp[6] = { 0.0f, 0.0f, (float)REF_W, (float)REF_H, 0.0f, 1.0f };
        CHECK_EQ(nvmtl_air_render_capture_set_viewport(c, vp, e, sizeof e), NVMTL_AIR_RENDER_OK);
        uint32_t sc[4] = { 0u, 0u, REF_W, REF_H };
        CHECK_EQ(nvmtl_air_render_capture_set_scissor(c, sc, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX,
                                                      1u, 0x20u, 0u,
                                                      ITEM326_REF_BUFFER_BYTES,
                                                      e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                               e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_end(c, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_validate(c, e, sizeof e), NVMTL_AIR_RENDER_OK);
        nvmtl_air_render_draw_record_t rec;
        memset(&rec, 0, sizeof rec);
        CHECK_EQ(nvmtl_air_render_capture_draw_record(c, 0u, &rec), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(rec.vertex_buffer_count, 1u);
        CHECK_EQ(rec.vertex_binding, 1u);
        CHECK_EQ(rec.vertex_required, ITEM326_REF_BUFFER_BYTES);
        CHECK_EQ(rec.vertex_offset, 0u);
        CHECK_EQ(rec.vertex_length, ITEM326_REF_BUFFER_BYTES);
        CHECK_EQ(rec.g1_draws_emitted, 1u);
        CHECK_EQ(rec.g1_emitted_attr_ring, 1u);
        CHECK_EQ(rec.g1_emitted_clear_quad, 0u);
        CHECK(rec.pm4_dwords > 0u);
        CHECK(pm4_has_gs_user_data(&rec, (uint64_t)(uintptr_t)vbuf));
        CHECK(rec.has_viewport == 1u && rec.has_scissor == 1u);
        /* Capture is CPU-only: target host memory untouched. */
        {
            const uint8_t *t = (const uint8_t *)target;
            int unchanged = 1;
            for (size_t i = 0; i < 0x4000u; i++) if (t[i] != 0x5A) { unchanged = 0; break; }
            CHECK(unchanged);
        }
        printf("EVIDENCE item326_vbo vs_isa=%u vs_fnv=%016llx ps_isa=%u ps_fnv=%016llx "
               "vs_rsrc1=%08x vs_rsrc2=%08x pos_fmt=%u col_fmt=%u cb_mask=%u "
               "user_sgprs=%u binding=%u size=%u align=%u pm4_dwords=%u attr_ring=%u "
               "clear_quad=%u vb_required=%llu\n",
               rinfo.vs.isa_bytes, (unsigned long long)rinfo.vs.isa_fnv1a64,
               rinfo.ps.isa_bytes, (unsigned long long)rinfo.ps.isa_fnv1a64,
               rinfo.vs.rsrc1, rinfo.vs.rsrc2, rinfo.vs.spi_shader_pos_format,
               rinfo.ps.spi_shader_col_format, rinfo.ps.cb_shader_mask,
               rinfo.vs.user_sgprs, rinfo.vertex_buffer_binding,
               rinfo.vertex_buffer_type_size, rinfo.vertex_buffer_type_align,
               rec.pm4_dwords, rec.g1_emitted_attr_ring, rec.g1_emitted_clear_quad,
               (unsigned long long)rec.vertex_required);
        nvmtl_air_render_capture_destroy(c);
    }

    /* Real Mesa negative identities: wrong stage/entry and guarded negative fixture. */
    {
        nvmtl_air_strict_compile_result_t badcr;
        char d[PATH_MAX];
        case_dir(root, "real_wrong_stage", d, sizeof d);
        set_frontend_env(dylib);
        int rc = nvmtl_air_strict_compile_expected(ps.data, ps.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                                   "item326_ps_const", d, 0u, &badcr);
        CHECK(rc != NVMTL_AIR_GATEWAY_OK);
        nvmtl_air_strict_compile_result_free(&badcr);
        rc = nvmtl_air_strict_compile_expected(vs.data, vs.size,
                                               NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                               "wrong_entry", d, 0u, &badcr);
        CHECK(rc != NVMTL_AIR_GATEWAY_OK);
        nvmtl_air_strict_compile_result_free(&badcr);
        /* Unsupported VS semantics must fail before any frontend/native fallback. */
        spec_t bad;
        item326_vs_handles_t bh;
        make_item326_vs_vbo_h(&bad, "item326_vs_vbo", &bh);
        bad.insts[1].ops[1] = (uint64_t)bh.t_i32;
        fixture_t bfx;
        build_fixture(&bad, &bfx);
        set_frontend_env(dylib);
        rc = nvmtl_air_strict_compile_expected(bfx.data, bfx.size,
                                               NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                               "item326_vs_vbo", d, 0u, &badcr);
        CHECK(rc != NVMTL_AIR_GATEWAY_OK);
        CHECK_EQ(g_forbidden_calls, 0);
        CHECK_EQ(g_dlopen_calls, 0);
        nvmtl_air_strict_compile_result_free(&badcr);
    }
    free(vbuf);
    free(target);
    nvmtl_air_render_pipeline_destroy(rp);
    nvmtl_air_strict_compile_result_free(&cvs);
    nvmtl_air_strict_compile_result_free(&cps);
    nvmtl_air_nir_loader_reset();
    (void)root;
}
#endif /* !ITEM326_NO_FRONTEND */

int main(int argc, char **argv)
{
    const char *root = argc > 1 ? argv[1] : "/tmp/item326-root";
    const char *dylib = argc > 2 ? argv[2] : NULL;
    (void)root;
    test_reference_and_decode();
    test_unsupported_semantics();
    test_gateway_cache(root);
    test_synth_vbo_capture();
    test_synth_pipeline_negatives();
    test_synth_capture_negatives();
#ifndef ITEM326_NO_FRONTEND
    if (!dylib || !dylib[0]) {
        printf("test_item326_air_render_capture: SKIP real Mesa frontend compile "
               "(no built libnullarc_air_nir.dylib passed; hermetic tests still ran; "
               "CPU reference only, no GPU pixels)\n");
    } else {
        test_real_mesa(root, dylib);
    }
#else
    (void)dylib;
#endif
    if (g_failures) {
        fprintf(stderr, "test_item326_air_render_capture: %d failure(s) in %d checks\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_item326_air_render_capture: OK (%d checks; strictly CPU-only, "
           "hand-authored bitcode fixtures; CPU reference cannot prove GPU pixels)\n",
           g_checks);
    return 0;
}
