/*
 * NullArc - Item 327 CPU-only strict native NVSC interpolated vertex-color
 * VS/PS render pipeline, decoded-vs-reference barycentric interpolation
 * validation, G1 native render package preparation and offline pre-submission
 * capture tests.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * All AIR fixtures are original hand-authored version-2 LLVM bitcode emitted
 * by the shared test-local writer (no LLVM tools, no real Apple AIR binary).
 * The VS reads an interleaved 32-byte vertex (float4 clip-space position +
 * float4 color) by air.vertex_id, builds the two-field struct output via
 * insertvalue and exports [[position]] + one float4 user varying; the PS
 * returns the perspective-center float4 fragment input to RT0. The CPU
 * reference verifies homogeneous divide, winding, coverage, screen-space
 * barycentric coordinates and perspective-correct color interpolation over
 * decoded VS/PS semantics only; it can NEVER prove GPU pixel output. Strictly
 * offline: no GPU, no device, no Vulkan/RADV, no submission.
 */
#include "item327_air_fixture.h"
#include "item327_interpolation_ref.h"
#include "nvmtl_air_render_capture.h"
#include "nvmtl_air_nvsc.h"
#include "nvmtl_air_gateway.h"
#include "nvmtl_air_strict_compile.h"
#include "nvmtl_air_nir_loader.h"
#include "nvmtl_air_decode.h"
#include "nvmtl_native_render_g1_exec.h"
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
static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

typedef struct {
    uint8_t data[4096];
    size_t len;
} nvsc_fixture_t;

/* Synthetic valid NVSC v2 graphics containers mirroring the guarded Item 327
 * interpolated-color pair (interp=1) or the Item 326 legacy constant/VBO pair
 * (interp=0). Mutations of these bytes drive the NVSC/interface negatives. */
static void make_synth_nvsc(nvsc_fixture_t *fx, uint32_t stage, int interp,
                            uint32_t binding, const char *entry)
{
    memset(fx, 0, sizeof *fx);
    uint8_t *b = fx->data;
    const size_t entry_len = strlen(entry);
    const char *text = "x";
    const size_t text_len = strlen(text);
    const uint32_t isa_plain[2] = { 0xBF800000u, 0xBFB00000u };
    const uint32_t isa_ngg[3] = { 0xBE8E010Cu, 0xBF800000u, 0xBFB00000u };
    const int ngg = (stage == NVMTL_AIR_NVSC_STAGE_VERTEX && interp);
    const uint32_t *isa = ngg ? isa_ngg : isa_plain;
    const size_t isa_len = ngg ? sizeof isa_ngg : sizeof isa_plain;
    const size_t total = NVMTL_AIR_NVSC_HEADER_BYTES + entry_len + text_len + isa_len;
    memcpy(b + NVMTL_AIR_NVSC_OFF_MAGIC, NVMTL_AIR_NVSC_MAGIC, 4u);
    put32(b + NVMTL_AIR_NVSC_OFF_VERSION, NVMTL_AIR_NVSC_VERSION);
    put32(b + NVMTL_AIR_NVSC_OFF_STAGE, stage);
    put32(b + NVMTL_AIR_NVSC_OFF_NATIVE_KIND, NVMTL_AIR_NVSC_NATIVE_GRAPHICS);
    put32(b + NVMTL_AIR_NVSC_OFF_ENTRY_LEN, (uint32_t)entry_len);
    put64(b + NVMTL_AIR_NVSC_OFF_ISA_LEN, (uint64_t)isa_len);
    put64(b + NVMTL_AIR_NVSC_OFF_TEXT_LEN, (uint64_t)text_len);
    put32(b + NVMTL_AIR_NVSC_OFF_INSTRUCTIONS, ngg ? 3u : 2u);
    put32(b + NVMTL_AIR_NVSC_OFF_ARG_ABI, NULLARC_AIR_NIR_LAYOUT_DIRECT);
    put32(b + NVMTL_AIR_NVSC_OFF_WAVE_SIZE, 32u);
    put32(b + NVMTL_AIR_NVSC_OFF_EXEC_SIZE, 32u);
    put32(b + NVMTL_AIR_NVSC_OFF_LAYOUT_VALID, 1u);
    put32(b + NVMTL_AIR_NVSC_OFF_SUMMARY_PRESENT, 1u);
    put32(b + NVMTL_AIR_NVSC_OFF_GFX_DESC_TABLE_SGPR, 0xFFFFFFFFu);
    put32(b + NVMTL_AIR_NVSC_OFF_GFX_ATTR_RING_SGPR, 0xFFFFFFFFu);
    if (stage == NVMTL_AIR_NVSC_STAGE_VERTEX) {
        put32(b + NVMTL_AIR_NVSC_OFF_VGPRS, interp ? 32u : 16u);
        put32(b + NVMTL_AIR_NVSC_OFF_SGPRS, 108u);
        if (interp) {
            put32(b + NVMTL_AIR_NVSC_OFF_RSRC1, 0x082C0003u);
            put32(b + NVMTL_AIR_NVSC_OFF_RSRC2, 0x0000000Du);
            put32(b + NVMTL_AIR_NVSC_OFF_RSRC3, 0x003FFFFFu);
            put32(b + NVMTL_AIR_NVSC_OFF_RSRC4, 0x03800001u);
            put32(b + NVMTL_AIR_NVSC_OFF_SCRATCH_PER_WAVE, 3072u);
            put32(b + NVMTL_AIR_NVSC_OFF_USER_SGPR_COUNT, 6u);
            put32(b + NVMTL_AIR_NVSC_OFF_N_BUFFERS, 1u);
            put32(b + NVMTL_AIR_NVSC_OFF_N_ARG_SLOTS, 1u);
            put32(b + NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS,
                  NVMTL_AIR_NVSC_GFX_FEATURE_VS_HAS_ATTR_RING);
            put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_VS_OUT_CONFIG, 0u);
            put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_SHADER_POS_FORMAT, 4u);
            put32(b + NVMTL_AIR_NVSC_OFF_GFX_PA_CL_VS_OUT_CNTL, 0u);
            put32(b + NVMTL_AIR_NVSC_OFF_GFX_VS_PARAM_EXPORTS, 1u);
            put32(b + NVMTL_AIR_NVSC_OFF_GFX_ATTR_RING_SGPR, 2u);
            put32(b + NVMTL_AIR_NVSC_OFF_GFX_NUM_OUTPUTS, 2u);
            put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_BINDING, binding);
            put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_ACCESS, NVMTL_AIR_NVSC_ACCESS_READ);
            put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_SIZE, 32u);
            put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_ALIGN, 16u);
            put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_FLAGS, NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED);
        } else {
            put32(b + NVMTL_AIR_NVSC_OFF_RSRC1, 0x082C0001u);
            put32(b + NVMTL_AIR_NVSC_OFF_RSRC2, 0x00000004u);
            put32(b + NVMTL_AIR_NVSC_OFF_RSRC3, 0x003FFFFFu);
            put32(b + NVMTL_AIR_NVSC_OFF_RSRC4, 0x01800001u);
            put32(b + NVMTL_AIR_NVSC_OFF_USER_SGPR_COUNT, 2u);
            put32(b + NVMTL_AIR_NVSC_OFF_N_BUFFERS, 1u);
            put32(b + NVMTL_AIR_NVSC_OFF_N_ARG_SLOTS, 1u);
            put32(b + NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS, 0u);
            put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_SHADER_POS_FORMAT, 4u);
            put32(b + NVMTL_AIR_NVSC_OFF_GFX_NUM_OUTPUTS, 1u);
            put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_BINDING, binding);
            put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_ACCESS, NVMTL_AIR_NVSC_ACCESS_READ);
            put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_SIZE, 16u);
            put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_ALIGN, 16u);
            put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_FLAGS, NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED);
        }
        const size_t off = NVMTL_AIR_NVSC_OFF_ARG_SLOTS;
        put32(b + off + 0u, NULLARC_AIR_NIR_SLOT_BUFFER);
        put32(b + off + 4u, 0u);
        put32(b + off + 8u, 0u);
        put32(b + off + 12u, 2u);
    } else {
        put32(b + NVMTL_AIR_NVSC_OFF_VGPRS, 16u);
        put32(b + NVMTL_AIR_NVSC_OFF_SGPRS, 108u);
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC1, interp ? 0x002CC001u : 0x002C0001u);
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC2, 0u);
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC3, 0x007F003Fu);
        put32(b + NVMTL_AIR_NVSC_OFF_RSRC4, interp ? 0x00030000u : 0x00020000u);
        put32(b + NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS, interp ? (1u << 8) : 0u);
        put32(b + NVMTL_AIR_NVSC_OFF_USER_SGPR_COUNT, 0u);
        put32(b + NVMTL_AIR_NVSC_OFF_N_BUFFERS, 0u);
        put32(b + NVMTL_AIR_NVSC_OFF_N_ARG_SLOTS, 0u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ENA, 0x00000002u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ADDR, 0x00000002u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_IN_CONTROL, interp ? 0x00008001u : 0x00008000u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_SHADER_COL_FORMAT, 4u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_CB_SHADER_MASK, 0xFu);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_SPI_BARYC_CNTL, 0x00020000u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_DB_SHADER_CONTROL, 0x00000010u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_PS_INPUT_CNTL_COUNT, interp ? 1u : 0u);
        put32(b + NVMTL_AIR_NVSC_OFF_GFX_NUM_OUTPUTS, 1u);
    }
    size_t off = NVMTL_AIR_NVSC_HEADER_BYTES;
    memcpy(b + off, entry, entry_len); off += entry_len;
    memcpy(b + off, text, text_len); off += text_len;
    memcpy(b + off, isa, isa_len); off += isa_len;
    fx->len = total;
}

static nvmtl_air_render_pipeline_t *create_synth_pipeline(int vs_interp, int ps_interp,
                                                          uint32_t binding,
                                                          char *err, size_t err_len)
{
    nvsc_fixture_t vs, ps;
    make_synth_nvsc(&vs, NVMTL_AIR_NVSC_STAGE_VERTEX, vs_interp, binding, "vs");
    make_synth_nvsc(&ps, NVMTL_AIR_NVSC_STAGE_FRAGMENT, ps_interp, 0u, "ps");
    nvmtl_air_render_pipeline_t *p = NULL;
    CHECK_EQ(nvmtl_air_render_pipeline_create(vs.data, vs.len, ps.data, ps.len,
                                              &p, err, err_len), NVMTL_AIR_RENDER_OK);
    if (!p) fprintf(stderr, "DEBUG synth pipeline create failed: %s\n", err ? err : "(null)");
    return p;
}

/* ---- independent decoded-semantics interpreters ---- */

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
static int dec_type_is_struct2(const nvmtl_air_sem_module_t *m, uint32_t tid)
{
    if (!m || tid >= m->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &m->types[tid];
    return t->kind == NVMTL_AIR_SEM_TYPE_STRUCT && t->field_count == 2u &&
           dec_type_is_vec4f32(m, t->field_types[0]) &&
           dec_type_is_vec4f32(m, t->field_types[1]);
}
static uint64_t dec_type_bytes(const nvmtl_air_sem_module_t *m, uint32_t tid)
{
    const nvmtl_air_sem_type_t *t = &m->types[tid];
    if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR && t->elem_count <= 4u)
        return (uint64_t)(t->elem_count * 4u);
    if (t->kind == NVMTL_AIR_SEM_TYPE_FLOAT) return 4u;
    if (t->kind == NVMTL_AIR_SEM_TYPE_INTEGER) return (uint64_t)(t->int_bits / 8u);
    return 0u;
}

/* Interpret the decoded VS instruction stream (CAST zext vertex_id, two struct
 * GEPs field0/field1, two float4 LOADs, two INSERTVALUEs, RET). Stride and
 * field offsets come from the decoded struct type layout (LLVM field
 * alignment), never from test expectations. */
static int eval_decoded_vs_interp(const nvmtl_air_sem_module_t *mod,
                                  const uint8_t buf[ITEM327_REF_BUFFER_BYTES],
                                  uint32_t vertex_id,
                                  item327_clip_t *clip, item327_color_t *color)
{
    if (!mod || !buf || !clip || !color || mod->func_count != 1u ||
        mod->air_stage != NVMTL_AIR_SEM_STAGE_VERTEX)
        return 0;
    const nvmtl_air_sem_function_t *fn = &mod->functions[0];
    if (fn->param_count != 2u || fn->inst_count != 7u ||
        !dec_type_is_struct2(mod, fn->ret_type))
        return 0;
    const uint32_t st = fn->ret_type;
    const nvmtl_air_sem_inst_t *cast = &fn->insts[0];
    if (cast->kind != NVMTL_AIR_SEM_INST_CAST || cast->opcode != NVMTL_AIR_SEM_CAST_ZEXT ||
        cast->operand_count != 1u || cast->operands[0].kind != NVMTL_AIR_SEM_VALUE_ARGUMENT ||
        cast->operands[0].index != 1u || !dec_type_is_int(mod, cast->type_id, 64u))
        return 0;
    /* Layout of the two-field struct: 16-byte aligned float4 fields. */
    uint64_t field_off[2] = { 0u, 0u };
    uint64_t cur = 0u;
    for (uint32_t f = 0; f < 2u; f++) {
        const uint64_t sz = dec_type_bytes(mod, mod->types[st].field_types[f]);
        if (sz == 0u) return 0;
        cur = (cur + 15u) & ~(uint64_t)15u;
        field_off[f] = cur;
        cur += sz;
    }
    const uint64_t stride = (cur + 15u) & ~(uint64_t)15u;
    if (stride == 0u || vertex_id >= ITEM327_REF_VERTICES) return 0;
    const uint64_t base_off = (uint64_t)vertex_id * stride;
    if (base_off + stride > (uint64_t)ITEM327_REF_BUFFER_BYTES) return 0;
    float loaded[2][4];
    for (uint32_t f = 0; f < 2u; f++) {
        const nvmtl_air_sem_inst_t *gep = &fn->insts[1u + f * 2u];
        const nvmtl_air_sem_inst_t *load = &fn->insts[2u + f * 2u];
        if (gep->kind != NVMTL_AIR_SEM_INST_GEP || gep->operand_count != 3u ||
            gep->elem_type_id != st || gep->opcode != f ||
            gep->operands[0].kind != NVMTL_AIR_SEM_VALUE_ARGUMENT ||
            gep->operands[0].index != 0u ||
            gep->operands[1].kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION ||
            gep->operands[1].index != 0u ||
            gep->operands[2].kind != NVMTL_AIR_SEM_VALUE_CONSTANT)
            return 0;
        if (load->kind != NVMTL_AIR_SEM_INST_LOAD || load->operand_count != 1u ||
            load->operands[0].kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION ||
            load->operands[0].index != 1u + f * 2u ||
            !dec_type_is_vec4f32(mod, load->type_id) || load->flags != 0u ||
            load->align != 16u)
            return 0;
        const uint64_t off = base_off + field_off[f];
        if (off + 16u > (uint64_t)ITEM327_REF_BUFFER_BYTES) return 0;
        for (uint32_t c = 0; c < 4u; c++)
            loaded[f][c] = item327_ref_load_f32_le(buf + off + c * 4u);
    }
    for (uint32_t f = 0; f < 2u; f++) {
        const nvmtl_air_sem_inst_t *ins = &fn->insts[5u + f];
        if (ins->kind != NVMTL_AIR_SEM_INST_INSERTVALUE ||
            ins->operand_count != 2u || ins->type_id != st || ins->opcode != f ||
            ins->operands[1].kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION ||
            ins->operands[1].index != 2u + f * 2u)
            return 0;
        if (f == 0u) {
            if (ins->operands[0].kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
                ins->operands[0].index >= mod->const_count ||
                mod->constants[ins->operands[0].index].kind != NVMTL_AIR_SEM_CONST_UNDEF)
                return 0;
        } else if (ins->operands[0].kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION ||
                   ins->operands[0].index != 5u) {
            return 0;
        }
    }
    if (fn->return_void || fn->return_type_id != st ||
        fn->return_value_id != fn->insts[6].value_id)
        return 0;
    clip->x = loaded[0][0]; clip->y = loaded[0][1];
    clip->z = loaded[0][2]; clip->w = loaded[0][3];
    color->r = loaded[1][0]; color->g = loaded[1][1];
    color->b = loaded[1][2]; color->a = loaded[1][3];
    return 1;
}

/* Interpret the decoded PS: single float4 parameter returned unchanged (the
 * interpolated input is modelled by the caller supplying the interpolated
 * float4). Rejects any other PS graph. */
static int eval_decoded_ps_interp(const nvmtl_air_sem_module_t *mod,
                                  const item327_color_t *input,
                                  item327_color_t *out)
{
    if (!mod || !input || !out || mod->func_count != 1u ||
        mod->air_stage != NVMTL_AIR_SEM_STAGE_FRAGMENT)
        return 0;
    const nvmtl_air_sem_function_t *fn = &mod->functions[0];
    if (fn->param_count != 1u || fn->inst_count != 0u ||
        !dec_type_is_vec4f32(mod, fn->ret_type) ||
        !dec_type_is_vec4f32(mod, fn->param_types[0]) ||
        fn->return_void || fn->return_type_id != fn->ret_type ||
        fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX ||
        fn->return_value_id != mod->value_count)
        return 0;
    *out = *input;
    return 1;
}

static int decode_fixture(const fixture_t *fx, uint32_t flags,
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

/* ---- independent interpolation reference / decoded comparison ---- */

typedef struct {
    item327_clip_t clip[3];
    item327_color_t color[3];
    double ndc[3][3];
    item327_screen_t scr[3];
    double area_ndc, area_screen;
    item327_coverage_t cov;
} geom_t;

typedef struct {
    uint32_t n_samples;
    double px[32], py[32];
} samples_t;

static int geom_from_reference(const uint8_t buf[ITEM327_REF_BUFFER_BYTES],
                               uint32_t w, uint32_t h, geom_t *g)
{
    memset(g, 0, sizeof *g);
    for (uint32_t i = 0; i < 3u; i++) {
        if (!item327_ref_vertex_from_buffer(buf, i, &g->clip[i], &g->color[i])) return 0;
        if (!item327_ref_ndc(&g->clip[i], g->ndc[i])) return 0;
        if (!item327_ref_viewport(g->ndc[i], w, h, &g->scr[i])) return 0;
    }
    g->area_ndc = item327_ref_area2_ndc(g->ndc);
    g->area_screen = item327_ref_area2_screen(g->scr);
    return item327_ref_rasterize(g->scr, w, h, &g->cov);
}

static int geom_from_decoded(const nvmtl_air_sem_module_t *vmod,
                             const uint8_t buf[ITEM327_REF_BUFFER_BYTES],
                             uint32_t w, uint32_t h, geom_t *g)
{
    memset(g, 0, sizeof *g);
    for (uint32_t i = 0; i < 3u; i++) {
        if (!eval_decoded_vs_interp(vmod, buf, i, &g->clip[i], &g->color[i])) return 0;
        if (!item327_ref_ndc(&g->clip[i], g->ndc[i])) return 0;
        if (!item327_ref_viewport(g->ndc[i], w, h, &g->scr[i])) return 0;
    }
    g->area_ndc = item327_ref_area2_ndc(g->ndc);
    g->area_screen = item327_ref_area2_screen(g->scr);
    return item327_ref_rasterize(g->scr, w, h, &g->cov);
}

static int geom_equal(const geom_t *a, const geom_t *b)
{
    for (uint32_t i = 0; i < 3u; i++) {
        if (memcmp(&a->clip[i], &b->clip[i], sizeof(item327_clip_t)) != 0) return 0;
        if (memcmp(&a->color[i], &b->color[i], sizeof(item327_color_t)) != 0) return 0;
        for (uint32_t c = 0; c < 3u; c++)
            if (a->ndc[i][c] != b->ndc[i][c]) return 0;
        if (a->scr[i].x != b->scr[i].x || a->scr[i].y != b->scr[i].y ||
            a->scr[i].z != b->scr[i].z)
            return 0;
    }
    return a->area_ndc == b->area_ndc && a->area_screen == b->area_screen &&
           item327_ref_coverage_equal(&a->cov, &b->cov);
}

/* Deterministic evenly spaced strictly-interior pixel-center sample points. */
static int select_samples(const geom_t *g, uint32_t w, uint32_t h, samples_t *s)
{
    memset(s, 0, sizeof *s);
    uint32_t total_inside = 0;
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            item327_bary_t b;
            if (item327_ref_barycentric(g->scr, (double)x + 0.5, (double)y + 0.5, &b))
                total_inside++;
        }
    }
    if (total_inside < 32u) return 0;
    const uint32_t want = 24u;
    uint32_t seen = 0, taken = 0;
    for (uint32_t y = 0; y < h && taken < want; y++) {
        for (uint32_t x = 0; x < w && taken < want; x++) {
            item327_bary_t b;
            if (!item327_ref_barycentric(g->scr, (double)x + 0.5, (double)y + 0.5, &b))
                continue;
            const uint32_t idx = seen++;
            if ((idx * want) / total_inside == taken) {
                s->px[taken] = (double)x + 0.5;
                s->py[taken] = (double)y + 0.5;
                taken++;
            }
        }
    }
    s->n_samples = taken;
    return taken == want;
}

static int color_bits_equal(const item327_color_t *a, const item327_color_t *b)
{
    return memcmp(a, b, sizeof *a) == 0;
}

static void test_reference_and_decode(void)
{
    spec_t s;
    item327_handles_t h;
    fixture_t vs_fx, ps_fx;
    make_item327_vs_interp_h(&s, "item327_vs_interp", &h);
    build_fixture(&s, &vs_fx);
    nvmtl_air_sem_module_t vmod, pmod;
    int st = 0;
    CHECK(decode_fixture(&vs_fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                         NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO, &vmod, &st));
    CHECK_EQ(st, NVMTL_AIR_DECODE_OK);
    CHECK_EQ(vmod.air_stage, NVMTL_AIR_SEM_STAGE_VERTEX);
    CHECK_EQ(vmod.functions[0].param_count, 2u);
    CHECK_EQ(vmod.functions[0].inst_count, 7u);
    CHECK(dec_type_is_struct2(&vmod, vmod.functions[0].ret_type));
    CHECK_EQ(vmod.functions[0].insts[1].opcode, 0u);
    CHECK_EQ(vmod.functions[0].insts[3].opcode, 1u);
    CHECK_EQ(vmod.functions[0].insts[5].kind, NVMTL_AIR_SEM_INST_INSERTVALUE);
    CHECK_EQ(vmod.functions[0].insts[6].kind, NVMTL_AIR_SEM_INST_INSERTVALUE);
    /* The new instructions/types/constants stay refused without the VBO flag. */
    {
        nvmtl_air_sem_module_t m2;
        int st2 = 0;
        /* Item 384: the Item 339 generic type table accepts the STRUCT_ANON
         * declaration under FLOAT_VECTOR, while the guarded function-local
         * SETTYPE still rejects it fail-closed (invalid reference, block 11
         * record 1) without VERTEX_VBO|FLOAT_VECTOR. */
        CHECK(!decode_fixture(&vs_fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &m2, &st2));
        CHECK_EQ(st2, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
        CHECK(!decode_fixture(&vs_fx, 0u, &m2, &st2));
        CHECK(!decode_fixture(&vs_fx, NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO, &m2, &st2));
    }

    make_item327_ps_interp_h(&s, "item327_ps_interp", &h);
    build_fixture(&s, &ps_fx);
    CHECK(decode_fixture(&ps_fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &pmod, &st));
    CHECK_EQ(pmod.air_stage, NVMTL_AIR_SEM_STAGE_FRAGMENT);
    CHECK_EQ(pmod.functions[0].param_count, 1u);
    CHECK_EQ(pmod.functions[0].inst_count, 0u);
    CHECK_EQ(pmod.functions[0].return_value_id, pmod.value_count);
    item327_color_t id_in = { 0.25, 0.5, 0.75, 1.0 }, id_out = { 0, 0, 0, 0 };
    CHECK(eval_decoded_ps_interp(&pmod, &id_in, &id_out));
    CHECK(color_bits_equal(&id_in, &id_out));

    /* Three vertex-buffer inputs: A uniform w=1, B varying w + reversed
     * winding, C same geometry as A with changed per-vertex colors. */
    uint8_t buf_a[ITEM327_REF_BUFFER_BYTES], buf_b[ITEM327_REF_BUFFER_BYTES];
    uint8_t buf_c[ITEM327_REF_BUFFER_BYTES];
    item327_ref_put_vertex(buf_a, 0u, -0.75f, -0.5f, 0.25f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f);
    item327_ref_put_vertex(buf_a, 1u,  0.75f, -0.5f, 0.25f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f);
    item327_ref_put_vertex(buf_a, 2u,  0.0f,   0.75f, 0.25f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
    /* B: per-vertex w = 1, 2, 4; reversed winding; all vertices inside. */
    item327_ref_put_vertex(buf_b, 0u,  0.5f, -1.0f, -0.5f, 1.0f, 0.9f, 0.1f, 0.2f, 1.0f);
    item327_ref_put_vertex(buf_b, 1u, -0.5f, -1.0f, -0.5f, 2.0f, 0.1f, 0.8f, 0.3f, 1.0f);
    item327_ref_put_vertex(buf_b, 2u,  0.0f,  1.0f,  0.5f, 4.0f, 0.2f, 0.3f, 0.9f, 1.0f);
    memcpy(buf_c, buf_a, sizeof buf_c);
    item327_ref_put_vertex(buf_c, 0u, -0.75f, -0.5f, 0.25f, 1.0f, 0.2f, 0.3f, 0.4f, 0.5f);
    item327_ref_put_vertex(buf_c, 1u,  0.75f, -0.5f, 0.25f, 1.0f, 0.6f, 0.7f, 0.8f, 0.9f);
    item327_ref_put_vertex(buf_c, 2u,  0.0f,   0.75f, 0.25f, 1.0f, 1.0f, 0.9f, 0.1f, 0.3f);

    const uint8_t *bufs[3] = { buf_a, buf_b, buf_c };
    geom_t ga_ref, ga_dec, gb_ref, gb_dec, gc_ref, gc_dec;
    CHECK(geom_from_reference(buf_a, REF_W, REF_H, &ga_ref));
    CHECK(geom_from_reference(buf_b, REF_W, REF_H, &gb_ref));
    CHECK(geom_from_reference(buf_c, REF_W, REF_H, &gc_ref));
    CHECK(geom_from_decoded(&vmod, buf_a, REF_W, REF_H, &ga_dec));
    CHECK(geom_from_decoded(&vmod, buf_b, REF_W, REF_H, &gb_dec));
    CHECK(geom_from_decoded(&vmod, buf_c, REF_W, REF_H, &gc_dec));
    CHECK(geom_equal(&ga_ref, &ga_dec));
    CHECK(geom_equal(&gb_ref, &gb_dec));
    CHECK(geom_equal(&gc_ref, &gc_dec));
    CHECK(ga_ref.clip[0].w == 1.0 && ga_ref.clip[1].w == 1.0 && ga_ref.clip[2].w == 1.0);
    CHECK(gb_ref.clip[0].w == 1.0 && gb_ref.clip[1].w == 2.0 && gb_ref.clip[2].w == 4.0);
    CHECK(ga_ref.area_ndc > 0.0 && ga_ref.area_screen < 0.0);
    CHECK(gb_ref.area_ndc < 0.0 && gb_ref.area_screen > 0.0);
    CHECK(ga_ref.cov.count > 0u && ga_ref.cov.count < REF_W * REF_H);
    CHECK(gb_ref.cov.count > 0u && gb_ref.cov.count < REF_W * REF_H);
    CHECK(item327_ref_triangle_inside_viewport(ga_ref.scr, REF_W, REF_H));
    CHECK(item327_ref_triangle_inside_viewport(gb_ref.scr, REF_W, REF_H));
    CHECK(ga_ref.cov.count != gb_ref.cov.count);

    geom_t *geoms_ref[3] = { &ga_ref, &gb_ref, &gc_ref };
    geom_t *geoms_dec[3] = { &ga_dec, &gb_dec, &gc_dec };
    samples_t samples[3];
    uint32_t total_samples = 0;
    double max_bit_diff = 0.0, max_round_diff = 0.0;
    double persp_vs_affine_b = 0.0;
    int color_changed_ac = 1;
    item327_color_t first_ref[3], first_dec[3];
    memset(first_ref, 0, sizeof first_ref);
    memset(first_dec, 0, sizeof first_dec);
    for (uint32_t k = 0; k < 3u; k++) {
        CHECK(select_samples(geoms_ref[k], REF_W, REF_H, &samples[k]));
        CHECK(samples[k].n_samples >= 16u);
        total_samples += samples[k].n_samples;
        (void)bufs[k];
        for (uint32_t i = 0; i < samples[k].n_samples; i++) {
            item327_bary_t brow, bdec;
            if (!item327_ref_barycentric(geoms_ref[k]->scr, samples[k].px[i],
                                         samples[k].py[i], &brow)) {
                CHECK(0);
                continue;
            }
            /* Independently derive the reference barycentrics from screen
             * coordinates; decoded path uses the decoded VS outputs. */
            if (!item327_ref_barycentric(geoms_dec[k]->scr, samples[k].px[i],
                                         samples[k].py[i], &bdec)) {
                CHECK(0);
                continue;
            }
            CHECK(memcmp(&brow, &bdec, sizeof brow) == 0);
            item327_color_t cref, caff, cdec, cps;
            CHECK(item327_ref_interpolate(geoms_ref[k]->clip, geoms_ref[k]->color,
                                          &brow, &cref, &caff));
            CHECK(item327_ref_interpolate(geoms_dec[k]->clip, geoms_dec[k]->color,
                                          &bdec, &cdec, NULL));
            CHECK(eval_decoded_ps_interp(&pmod, &cdec, &cps));
            CHECK(color_bits_equal(&cps, &cdec));
            if (i == 0u) { first_ref[k] = cref; first_dec[k] = cps; }
            const double d = item327_ref_color_max_diff(&cref, &cdec);
            if (d > max_bit_diff) max_bit_diff = d;
            const double dr = item327_ref_color_max_diff(&cref, &cps);
            if (dr > max_round_diff) max_round_diff = dr;
            /* Interpolated colors stay in the convex hull of vertex colors. */
            for (int ch = 0; ch < 4; ch++) {
                const double cv = ((const double *)&cref)[ch];
                CHECK(cv >= -1e-9 && cv <= 1.0 + 1e-9);
            }
            if (k == 1u) {
                const double pd = item327_ref_color_max_diff(&cref, &caff);
                if (pd > persp_vs_affine_b) persp_vs_affine_b = pd;
            }
            if (k == 0u) {
                /* Same pixel in C with different colors must change the result. */
                item327_bary_t bc;
                CHECK(item327_ref_barycentric(geoms_ref[2]->scr, samples[k].px[i],
                                              samples[k].py[i], &bc));
                item327_color_t ccolor;
                CHECK(item327_ref_interpolate(geoms_ref[2]->clip, geoms_ref[2]->color,
                                              &bc, &ccolor, NULL));
                if (!(item327_ref_color_max_diff(&cref, &ccolor) > 0.05))
                    color_changed_ac = 0;
            }
        }
    }
    CHECK(max_bit_diff == 0.0);
    CHECK(max_round_diff == 0.0);
    CHECK(persp_vs_affine_b > 0.05); /* varying w makes perspective-correct differ from affine */
    CHECK(color_changed_ac == 1);
    /* Uniform w=1: perspective-correct and affine agree exactly (within double). */
    {
        item327_bary_t b;
        CHECK(item327_ref_barycentric(ga_ref.scr, 31.5, 15.5, &b));
        item327_color_t c, a;
        CHECK(item327_ref_interpolate(ga_ref.clip, ga_ref.color, &b, &c, &a));
        CHECK(item327_ref_color_max_diff(&c, &a) < 1e-12);
    }
    /* Negative reference cases: w == 0 rejected, out-of-range vid rejected,
     * non-finite rejected, outside point rejected. */
    {
        uint8_t bad[ITEM327_REF_BUFFER_BYTES];
        memcpy(bad, buf_a, sizeof bad);
        item327_ref_put_vertex(bad, 1u, 0.5f, 0.5f, 0.0f, 0.0f, 1, 1, 1, 1);
        item327_clip_t clip; item327_color_t col, out, aff; item327_bary_t bary;
        CHECK(item327_ref_vertex_from_buffer(bad, 1u, &clip, &col));
        double bad_ndc[3];
        CHECK(!item327_ref_ndc(&clip, bad_ndc));
        CHECK(!item327_ref_vertex_from_buffer(buf_a, 3u, &clip, &col));
        CHECK(!eval_decoded_vs_interp(&vmod, buf_a, 3u, &clip, &col));
        CHECK(!item327_ref_barycentric(ga_ref.scr, 0.5, 0.5, &bary)); /* outside */
        item327_clip_t cbad[3] = { {0,0,0,0}, {0,0,0,1}, {0,0,0,2} };
        item327_color_t kbad[3] = { {1,0,0,1}, {0,1,0,1}, {0,0,1,1} };
        item327_bary_t bmid = { 0.3, 0.3, 0.4 };
        CHECK(!item327_ref_interpolate(cbad, kbad, &bmid, &out, &aff));
        uint8_t nbad[ITEM327_REF_BUFFER_BYTES];
        memcpy(nbad, buf_a, sizeof nbad);
        item327_ref_put_vertex(nbad, 0u, NAN, 0.0f, 0.0f, 1.0f, 1, 0, 0, 1);
        CHECK(!item327_ref_vertex_from_buffer(nbad, 0u, &clip, &col));
    }

    /* Gateway accepts both shapes cold and emits the canonical text. */
    nvmtl_air_gateway_result_t gr;
    nvmtl_air_gateway_diag_t gd;
    memset(&gr, 0, sizeof gr); memset(&gd, 0, sizeof gd);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text(vs_fx.data, vs_fx.size,
                                               NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                               "item327_vs_interp", NULL, 0u, &gr, &gd),
             NVMTL_AIR_GATEWAY_OK);
    CHECK_HAS(gr.text, "define <{ <4 x float>, <4 x float> }> @item327_vs_interp(ptr addrspace(1) %0, i32 %1)");
    CHECK_HAS(gr.text, "getelementptr inbounds <{ <4 x float>, <4 x float> }>, ptr addrspace(1) %0, i64 %2, i32 0");
    CHECK_HAS(gr.text, "getelementptr inbounds <{ <4 x float>, <4 x float> }>, ptr addrspace(1) %0, i64 %2, i32 1");
    CHECK_HAS(gr.text, "insertvalue <{ <4 x float>, <4 x float> }> undef, <4 x float> %4, i32 0");
    CHECK_HAS(gr.text, "insertvalue <{ <4 x float>, <4 x float> }> %7, <4 x float> %6, i32 1");
    CHECK_HAS(gr.text, "ret <{ <4 x float>, <4 x float> }> %8");
    CHECK_HAS(gr.text, "!\"air.vertex_output\"");
    CHECK(strstr(gr.text, "load <4 x float>, ptr addrspace(1) %3, align 16") != NULL);
    nullarc_air_gateway_free(&gr);
    memset(&gr, 0, sizeof gr); memset(&gd, 0, sizeof gd);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text(ps_fx.data, ps_fx.size,
                                               NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                               "item327_ps_interp", NULL, 0u, &gr, &gd),
             NVMTL_AIR_GATEWAY_OK);
    CHECK_HAS(gr.text, "define <4 x float> @item327_ps_interp(<4 x float> %0)");
    CHECK_HAS(gr.text, "!\"air.fragment_input\"");
    CHECK_HAS(gr.text, "!\"air.center\"");
    CHECK_HAS(gr.text, "!\"air.perspective\"");
    nullarc_air_gateway_free(&gr);
    /* Auto mode discovers both stages/entries through the retry path. */
    memset(&gr, 0, sizeof gr); memset(&gd, 0, sizeof gd);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text_auto(vs_fx.data, vs_fx.size, 0u, NULL,
                                                    NULL, 0u, &gr, &gd),
             NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(gr.stage, NVMTL_AIR_GATEWAY_STAGE_VERTEX);
    CHECK_STR(gr.entry_name, "item327_vs_interp");
    nullarc_air_gateway_free(&gr);
    memset(&gr, 0, sizeof gr); memset(&gd, 0, sizeof gd);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text_auto(ps_fx.data, ps_fx.size, 0u, NULL,
                                                    NULL, 0u, &gr, &gd),
             NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(gr.stage, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT);
    CHECK_STR(gr.entry_name, "item327_ps_interp");
    nullarc_air_gateway_free(&gr);

    printf("EVIDENCE item327_ref wA=1 wB=1,2,4 ndcA_area2=%.4f ndcB_area2=%.4f "
           "screenA_area2=%.4f screenB_area2=%.4f covA=%u covB=%u samples=%u "
           "persp_affine_B_max=%.4f color_changed=1 color_diff_bits=0 "
           "sA_ref=%.6f,%.6f,%.6f,%.6f sA_dec=%.6f,%.6f,%.6f,%.6f "
           "sB_ref=%.6f,%.6f,%.6f,%.6f sB_dec=%.6f,%.6f,%.6f,%.6f tol=0.0 "
           "cpu_reference_only=1 gpu_pixels_not_proven=1\n",
           ga_ref.area_ndc, gb_ref.area_ndc, ga_ref.area_screen, gb_ref.area_screen,
           ga_ref.cov.count, gb_ref.cov.count, total_samples,
           persp_vs_affine_b,
           first_ref[0].r, first_ref[0].g, first_ref[0].b, first_ref[0].a,
           first_dec[0].r, first_dec[0].g, first_dec[0].b, first_dec[0].a,
           first_ref[1].r, first_ref[1].g, first_ref[1].b, first_ref[1].a,
           first_dec[1].r, first_dec[1].g, first_dec[1].b, first_dec[1].a);
}

/* ---- unsupported semantics negatives (gateway/decoder) ---- */

static void expect_gateway_reject(spec_t *s, uint32_t stage, const char *entry,
                                  const char *label)
{
    fixture_t fx;
    build_fixture(s, &fx);
    nvmtl_air_gateway_result_t r;
    nvmtl_air_gateway_diag_t d;
    memset(&r, 0, sizeof r); memset(&d, 0, sizeof d);
    int rc = nullarc_air_gateway_bytes_to_text(fx.data, fx.size, stage, entry,
                                               NULL, 0u, &r, &d);
    if (rc == NVMTL_AIR_GATEWAY_OK) {
        fprintf(stderr, "FAIL negative fixture unexpectedly accepted: %s\n", label);
        g_failures++;
    }
    g_checks++;
    if (r.text != NULL || r.text_len != 0u) { g_failures++; }
    nullarc_air_gateway_free(&r);
}

static void test_unsupported_semantics(void)
{
    spec_t s;
    item327_handles_t h;
#define FRESH_VS() make_item327_vs_interp_h(&s, "item327_vs_interp", &h)
#define FRESH_PS() make_item327_ps_interp_h(&s, "item327_ps_interp", &h)
    /* Vertex buffer descriptor metadata. */
    FRESH_VS(); s.md[h.s_read].str = "air.write";
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS buffer write");
    FRESH_VS(); s.md[h.s_f4x2].str = "float4";
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS buffer float4 type");
    FRESH_VS(); s.mconst[3].sval = 16;
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS buffer size 16");
    FRESH_VS(); s.mconst[2].sval = 8;
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS buffer align 8");
    FRESH_VS(); s.md[h.m_arg].ops[4] = (int32_t)h.m_v0; /* count 0 */
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS buffer count 0");
    FRESH_VS(); s.md[h.m_arg].ops[3] = (int32_t)h.m_v32; /* loc 32 */
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS binding out of range");
    FRESH_VS(); s.md[h.m_arg].ops[7] = (int32_t)h.m_v0; /* as 0 */
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS buffer as0");
    FRESH_VS(); s.md[h.s_vid].str = "air.instance_id";
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS wrong vertex id");
    FRESH_VS(); s.md[h.s_uint].str = "int";
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS vertex id type");
    /* Vertex output descriptors. */
    FRESH_VS(); s.md[h.s_vo].str = "air.position";
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS color as position");
    FRESH_VS(); s.md[h.s_pos].str = "air.vertex_output";
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS position as vertex_output");
    FRESH_VS(); s.md[h.s_col].str = "not-a-bare-name";
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS unsafe varying name");
    FRESH_VS(); s.md[h.m_outputs].nops = 1u;
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS missing color output");
    FRESH_VS(); s.md[h.s_f4].str = "float3";
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS output wrong component count");
    FRESH_VS(); s.md[h.m_outputs].ops[0] = (int32_t)h.m_colleaf;
    s.md[h.m_outputs].ops[1] = (int32_t)h.m_posleaf;
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS output slot order swapped");
    /* Instruction/type/constant semantics. */
    FRESH_VS(); s.insts[0].ops[2] = NVMTL_AIR_SEM_CAST_SEXT;
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS sext cast");
    FRESH_VS(); s.insts[1].ops[0] = 0u; /* GEP no inbounds */
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS GEP no inbounds");
    FRESH_VS(); s.insts[1].nops = 4u; /* struct GEP without field selector */
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS struct GEP missing field");
    FRESH_VS(); s.insts[1].ops[4] = 9u; /* GEP field 1 first */
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS GEP field order");
    FRESH_VS(); s.insts[3].ops[4] = 8u; /* second GEP field 0 */
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS GEP duplicate field");
    FRESH_VS(); s.insts[1].ops[3] = 4u; /* uncast / wrong index rel */
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS GEP wrong index");
    FRESH_VS(); s.insts[1].ops[1] = (uint64_t)h.t_i32;
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS GEP i32 pointee");
    FRESH_VS(); s.insts[2].ops[2] = 3u; /* align 4 */
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS load align 4");
    FRESH_VS(); s.insts[2].ops[3] = 1u; /* volatile */
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS volatile load");
    FRESH_VS(); s.insts[4].code = 44u; /* STORE */
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS store instruction");
    FRESH_VS(); s.insts[5].ops[2] = 1u; /* insert field 1 first */
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS insert order");
    FRESH_VS(); s.insts[6].ops[2] = 2u; /* field index literal 2 */
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS insert field 2");
    FRESH_VS(); s.insts[5].ops[0] = 1u; /* aggregate operand not undef (load color) */
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS insert non-undef aggregate");
    FRESH_VS(); s.insts[5].ops[1] = 2u; /* inserted value wrong load */
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS insert wrong value");
    FRESH_VS(); s.insts[6].ops[1] = 1u;
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS second insert wrong value");
    FRESH_VS(); s.insts[6].code = 31u; /* extractvalue record */
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS extractvalue");
    FRESH_VS(); s.ninst = 6;
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS missing final insert");
    FRESH_VS(); s.ret_rel = 2u; /* return load color vec4 against struct ret */
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS returns loaded vec4");
    FRESH_VS(); s.types[h.t_struct].fields[1] = (uint32_t)h.t_i32;
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS struct wrong field type");
    FRESH_VS(); s.types[h.t_struct].fields[0] = (uint32_t)h.t_vec;
    s.types[h.t_struct].fields[1] = (uint32_t)h.t_vec;
    s.types[h.t_struct].fields[2] = (uint32_t)h.t_vec;
    s.types[h.t_struct].count = 3u; /* canonical 3-field struct; guard rejects */
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS struct 3 fields");
    FRESH_VS(); (void)md_str(&s, "stray.annotation");
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_vs_interp", "VS unreachable metadata");
    /* Vertex fixture submitted as fragment / PS fixture as vertex. */
    {
        FRESH_VS();
        fixture_t fx; build_fixture(&s, &fx);
        nvmtl_air_gateway_result_t r; nvmtl_air_gateway_diag_t d;
        memset(&r,0,sizeof r); memset(&d,0,sizeof d);
        CHECK(nullarc_air_gateway_bytes_to_text(fx.data, fx.size,
              NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item327_vs_interp", NULL, 0u, &r, &d)
              != NVMTL_AIR_GATEWAY_OK);
        nullarc_air_gateway_free(&r);
    }
    /* Fragment interpolation modes and shapes: only air.center+air.perspective
     * float4 is admitted; flat/linear/centroid/sample/unsupported all reject. */
    FRESH_PS(); s.md[h.ps_s_center].str = "air.flat";
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item327_ps_interp", "PS flat interpolation");
    FRESH_PS(); s.md[h.ps_s_persp].str = "air.no_perspective";
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item327_ps_interp", "PS linear no_perspective");
    FRESH_PS(); s.md[h.ps_s_center].str = "air.centroid";
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item327_ps_interp", "PS centroid interpolation");
    FRESH_PS(); s.md[h.ps_s_center].str = "air.sample";
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item327_ps_interp", "PS sample interpolation");
    FRESH_PS(); s.md[h.ps_s_persp].str = "air.arg_unused";
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item327_ps_interp", "PS missing perspective token");
    FRESH_PS(); s.md[h.ps_s_fi].str = "air.position";
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item327_ps_interp", "PS input not fragment_input");
    FRESH_PS(); s.md[h.s_f4].str = "float3";
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item327_ps_interp", "PS input float3");
    FRESH_PS(); s.md[h.ps_s_col].str = "bad name";
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item327_ps_interp", "PS unsafe arg name");
    FRESH_PS(); s.md[h.ps_s_rt].str = "air.depth";
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item327_ps_interp", "PS wrong output descriptor");
    FRESH_PS(); s.md[h.ps_m_arg].nops = 7u;
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item327_ps_interp", "PS truncated input descriptor");
    FRESH_PS(); s.mconst[0].sval = 1; /* input arg index 1 != param 0 */
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item327_ps_interp", "PS wrong input index");
    FRESH_PS(); s.types[h.t_vec].count = 3u; /* param float3 type */
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item327_ps_interp", "PS param float3 type");
    FRESH_PS(); s.ret_rel = 2u; /* return i32 const against vec4 */
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item327_ps_interp", "PS returns wrong value");
    FRESH_PS(); s.ninst = 1; s.insts[0].code = 2u; s.insts[0].nops = 3u;
    s.insts[0].ops[0] = 0u; s.insts[0].ops[1] = 1u; s.insts[0].ops[2] = (uint64_t)h.t_i32;
    expect_gateway_reject(&s, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item327_ps_interp", "PS arithmetic instruction");
    {
        FRESH_PS();
        fixture_t fx; build_fixture(&s, &fx);
        nvmtl_air_gateway_result_t r; nvmtl_air_gateway_diag_t d;
        memset(&r,0,sizeof r); memset(&d,0,sizeof d);
        CHECK(nullarc_air_gateway_bytes_to_text(fx.data, fx.size,
              NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item327_ps_interp", NULL, 0u, &r, &d)
              != NVMTL_AIR_GATEWAY_OK);
        nullarc_air_gateway_free(&r);
    }
#undef FRESH_VS
#undef FRESH_PS
}

/* ---- gateway cache isolation ---- */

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
    char ns[PATH_MAX], ckey[65], pskey[65], recpath[PATH_MAX], psrec[PATH_MAX];
    snprintf(cdir, sizeof cdir, "%s/item327_cache", root);
    mkdir(cdir, 0700);
    snprintf(legacy, sizeof legacy, "%s/legacy.cll", cdir);
    snprintf(oldns, sizeof oldns, "%s/%s", cdir, "air-cache-gateway-v2");
    snprintf(oldfile, sizeof oldfile, "%s/sentinel.airgw", oldns);
    mkdir(oldns, 0700);
    CHECK(write_file(legacy, "LEGACY-SENTINEL"));
    CHECK(write_file(oldfile, "OLD-NAMESPACE-SENTINEL"));

    spec_t s;
    item327_handles_t h;
    fixture_t vs, ps;
    make_item327_vs_interp_h(&s, "item327_vs_interp", &h);
    build_fixture(&s, &vs);
    make_item327_ps_interp_h(&s, "item327_ps_interp", &h);
    build_fixture(&s, &ps);

    /* Rejected input with a fresh cache root creates no namespace record. */
    {
        char rejdir[PATH_MAX], rejns[PATH_MAX];
        snprintf(rejdir, sizeof rejdir, "%s/item327_reject_cache", root);
        mkdir(rejdir, 0700);
        spec_t bad; item327_handles_t hb;
        make_item327_ps_interp_h(&bad, "item327_ps_interp", &hb);
        bad.md[hb.ps_s_center].str = "air.flat";
        fixture_t bfx; build_fixture(&bad, &bfx);
        nvmtl_air_gateway_result_t r; nvmtl_air_gateway_diag_t d;
        memset(&r, 0, sizeof r); memset(&d, 0, sizeof d);
        CHECK(nullarc_air_gateway_bytes_to_text(bfx.data, bfx.size,
                                                NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                                "item327_ps_interp", rejdir, 0u, &r, &d) !=
              NVMTL_AIR_GATEWAY_OK);
        nullarc_air_gateway_free(&r);
        snprintf(rejns, sizeof rejns, "%s/%s", rejdir, NVMTL_AIR_GATEWAY_CACHE_NAMESPACE);
        struct stat st;
        CHECK(stat(rejns, &st) != 0);
    }

    /* Cold VS decode stores one isolated namespace record. */
    nvmtl_air_gateway_result_t cold; nvmtl_air_gateway_diag_t cd;
    memset(&cold, 0, sizeof cold); memset(&cd, 0, sizeof cd);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text(vs.data, vs.size,
                                               NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                               "item327_vs_interp", cdir, 0u, &cold, &cd),
             NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(cold.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
    CHECK_EQ(cd.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS);
    CHECK_EQ(cd.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_STORED);
    CHECK_EQ(nullarc_air_gateway_cache_key(vs.data, vs.size,
                                           NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                           "item327_vs_interp", 0u, ckey),
             NVMTL_AIR_GATEWAY_OK);
    snprintf(ns, sizeof ns, "%s/%s", cdir, NVMTL_AIR_GATEWAY_CACHE_NAMESPACE);
    snprintf(recpath, sizeof recpath, "%s/%s%s", ns, ckey, NVMTL_AIR_GATEWAY_CACHE_EXT);
    CHECK(file_exists(recpath));
    uint8_t cold_sha[32]; memcpy(cold_sha, cold.text_sha256, sizeof cold_sha);
    size_t cold_len = cold.text_len;
    char *golden = (char *)malloc(cold_len + 1u);
    CHECK(golden != NULL);
    if (golden) memcpy(golden, cold.text, cold_len + 1u);
    nullarc_air_gateway_free(&cold);
    {
        char b[128]; size_t n = 0;
        CHECK(read_file(legacy, b, sizeof b, &n)); CHECK_STR(b, "LEGACY-SENTINEL");
        CHECK(read_file(oldfile, b, sizeof b, &n)); CHECK_STR(b, "OLD-NAMESPACE-SENTINEL");
    }

    /* Warm hit returns identical text/hash. */
    {
        nvmtl_air_gateway_result_t warm; nvmtl_air_gateway_diag_t wd;
        memset(&warm, 0, sizeof warm); memset(&wd, 0, sizeof wd);
        CHECK_EQ(nullarc_air_gateway_bytes_to_text(vs.data, vs.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                                   "item327_vs_interp", cdir, 0u, &warm, &wd),
                 NVMTL_AIR_GATEWAY_OK);
        CHECK_EQ(warm.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
        CHECK_EQ(wd.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
        CHECK_EQ(warm.text_len, cold_len);
        CHECK_EQ(memcmp(warm.text_sha256, cold_sha, 32u), 0);
        CHECK(warm.text && golden && strcmp(warm.text, golden) == 0);
        nullarc_air_gateway_free(&warm);
    }
    /* Corrupt record rejected and regenerated cold. */
    {
        size_t rlen = 0;
        uint8_t *rbuf = (uint8_t *)malloc(NVMTL_AIR_GATEWAY_MAX_RECORD_BYTES);
        CHECK(rbuf != NULL);
        if (rbuf) {
            FILE *f = fopen(recpath, "rb"); CHECK(f != NULL);
            if (f) { rlen = fread(rbuf, 1, NVMTL_AIR_GATEWAY_MAX_RECORD_BYTES, f); fclose(f); }
            CHECK(rlen > 0u);
            if (rlen > 0u) {
                rbuf[rlen - 1u] ^= 0x5Au;
                f = fopen(recpath, "wb"); CHECK(f != NULL);
                if (f) { CHECK(fwrite(rbuf, 1, rlen, f) == rlen); fclose(f); }
                nvmtl_air_gateway_result_t warm; nvmtl_air_gateway_diag_t wd;
                memset(&warm, 0, sizeof warm); memset(&wd, 0, sizeof wd);
                CHECK_EQ(nullarc_air_gateway_bytes_to_text(vs.data, vs.size,
                                                           NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                                           "item327_vs_interp", cdir, 0u,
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
    /* PS uses a distinct key and leaves the VS record untouched. */
    {
        nvmtl_air_gateway_result_t pr; nvmtl_air_gateway_diag_t pd;
        memset(&pr, 0, sizeof pr); memset(&pd, 0, sizeof pd);
        CHECK_EQ(nullarc_air_gateway_cache_key(ps.data, ps.size,
                                               NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                               "item327_ps_interp", 0u, pskey),
                 NVMTL_AIR_GATEWAY_OK);
        snprintf(psrec, sizeof psrec, "%s/%s%s", ns, pskey, NVMTL_AIR_GATEWAY_CACHE_EXT);
        CHECK_EQ(nullarc_air_gateway_bytes_to_text(ps.data, ps.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                                   "item327_ps_interp", cdir, 0u, &pr, &pd),
                 NVMTL_AIR_GATEWAY_OK);
        CHECK(file_exists(psrec));
        CHECK(strcmp(pskey, ckey) != 0);
        nullarc_air_gateway_free(&pr);
        CHECK(file_exists(recpath));
    }
    /* Different VS AIR bytes (different entry/arg name) use a distinct key. */
    {
        spec_t s2; item327_handles_t h2; fixture_t vs2;
        make_item327_vs_interp_h(&s2, "item327_vs_interp_b", &h2);
        s2.md[h2.s_bn].str = "vb2";
        build_fixture(&s2, &vs2);
        char key2[65];
        CHECK_EQ(nullarc_air_gateway_cache_key(vs2.data, vs2.size,
                                               NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                               "item327_vs_interp_b", 0u, key2),
                 NVMTL_AIR_GATEWAY_OK);
        CHECK(strcmp(key2, ckey) != 0);
        nvmtl_air_gateway_result_t r2; nvmtl_air_gateway_diag_t d2;
        memset(&r2, 0, sizeof r2); memset(&d2, 0, sizeof d2);
        CHECK_EQ(nullarc_air_gateway_bytes_to_text(vs2.data, vs2.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                                   "item327_vs_interp_b", cdir, 0u, &r2, &d2),
                 NVMTL_AIR_GATEWAY_OK);
        char rec2[PATH_MAX];
        snprintf(rec2, sizeof rec2, "%s/%s%s", ns, key2, NVMTL_AIR_GATEWAY_CACHE_EXT);
        CHECK(file_exists(rec2));
        nullarc_air_gateway_free(&r2);
        CHECK(file_exists(recpath) && file_exists(psrec));
    }
    {
        char b[128]; size_t n = 0;
        CHECK(read_file(legacy, b, sizeof b, &n)); CHECK_STR(b, "LEGACY-SENTINEL");
        CHECK(read_file(oldfile, b, sizeof b, &n)); CHECK_STR(b, "OLD-NAMESPACE-SENTINEL");
    }
    free(golden);
}

/* ---- PM4 scanner helpers and synthetic capture tests ---- */

static int pm4_find_reg_value(const nvmtl_air_render_draw_record_t *rec,
                              int is_sh, uint32_t reg, uint32_t *out_val)
{
    const uint32_t base = is_sh ? NVMTL_GFX11_SH_REG_BASE : NVMTL_GFX11_CONTEXT_REG_BASE;
    const uint32_t op_want = is_sh ? NVMTL_GFX11_PKT3_SET_SH_REG : NVMTL_GFX11_PKT3_SET_CONTEXT_REG;
    size_t pos = 0;
    int found = 0;
    while (pos < rec->pm4_dwords) {
        const uint32_t hdr = rec->pm4_ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t payload = ((hdr >> 16) & 0x3FFFu) + 1u;
        if (pos + 1u + payload > rec->pm4_dwords) break;
        if (op == op_want && payload >= 1u && (hdr >> 30) == 3u) {
            const uint32_t idx = rec->pm4_ib[pos + 1u];
            for (uint32_t k = 0; k + 1u < payload; k++) {
                const uint32_t r = base + (idx + k) * 4u;
                if (r == reg) {
                    if (out_val) *out_val = rec->pm4_ib[pos + 2u + k];
                    found = 1;
                }
            }
        }
        pos += 1u + payload;
    }
    return found;
}

static int pm4_has_gs_user_data_bda(const nvmtl_air_render_draw_record_t *rec,
                                    uint64_t va, uint32_t user_sgprs)
{
    const uint32_t lo = (uint32_t)(va & 0xFFFFFFFFu);
    const uint32_t hi = (uint32_t)(va >> 32);
    const uint32_t hdr = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_SH_REG, user_sgprs + 1u);
    const uint32_t idx = NVMTL_GFX11_SH_IDX(NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0);
    for (uint32_t i = 0; i + user_sgprs + 1u < rec->pm4_dwords; i++) {
        if (rec->pm4_ib[i] == hdr && rec->pm4_ib[i + 1u] == idx &&
            rec->pm4_ib[i + 2u] == lo && rec->pm4_ib[i + 3u] == hi)
            return 1;
    }
    return 0;
}

static int pm4_gs_user_data_word(const nvmtl_air_render_draw_record_t *rec,
                                 uint32_t user_sgprs, uint32_t word,
                                 uint32_t *out)
{
    const uint32_t hdr = NVMTL_GFX11_PKT3_HDR(NVMTL_GFX11_PKT3_SET_SH_REG, user_sgprs + 1u);
    const uint32_t idx = NVMTL_GFX11_SH_IDX(NVMTL_R_00B230_SPI_SHADER_USER_DATA_GS_0);
    for (uint32_t i = 0; i + user_sgprs + 1u < rec->pm4_dwords; i++) {
        if (rec->pm4_ib[i] == hdr && rec->pm4_ib[i + 1u] == idx && word < user_sgprs) {
            if (out) *out = rec->pm4_ib[i + 2u + word];
            return 1;
        }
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

static void test_synth_capture(void)
{
    char e[256]; e[0] = 0;
    nvmtl_air_render_pipeline_t *p = create_synth_pipeline(1, 1, 1u, e, sizeof e);
    CHECK(p != NULL);
    nvmtl_air_render_pipeline_info_t info;
    memset(&info, 0, sizeof info);
    CHECK_EQ(nvmtl_air_render_pipeline_info(p, &info), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(info.vs.num_outputs, 2u);
    CHECK_EQ(info.vs.vs_param_exports, 1u);
    CHECK_EQ(info.vs.vs_has_attr_ring, 1u);
    CHECK_EQ(info.vs.attr_ring_sgpr_offset, 2u);
    CHECK_EQ(info.vs.user_sgprs, 6u);
    CHECK_EQ(info.vs.scratch_bytes_per_wave, 3072u);
    CHECK_EQ(info.vs.buffer_type_size[0], 32u);
    CHECK_EQ(info.vs.buffer_type_align[0], 16u);
    CHECK_EQ(info.ps.num_inputs, 1u);
    CHECK_EQ(info.ps.spi_ps_input_cntl_count, 1u);
    CHECK_EQ(info.ps.spi_ps_input_ena, 0x2u);
    CHECK_EQ(info.ps.spi_ps_input_addr, 0x2u);
    CHECK_EQ(info.ps.spi_ps_in_control, 0x8001u);
    CHECK_EQ(info.ps.spi_baryc_cntl, 0x20000u);
    CHECK_EQ(info.has_vertex_buffer, 1u);
    CHECK_EQ(info.vertex_buffer_binding, 1u);
    CHECK_EQ(info.vertex_buffer_type_size, 32u);
    CHECK_EQ(info.vertex_buffer_type_align, 16u);
    CHECK_EQ(info.has_fragment_buffer, 0u);

    void *target = aligned_alloc_block(4096, 0x4000);
    void *vbuf = aligned_alloc_block(256, ITEM327_REF_BUFFER_BYTES);
    CHECK(target && vbuf);
    if (target && vbuf) {
        memset(target, 0x5A, 0x4000);
        memset(vbuf, 0x33, ITEM327_REF_BUFFER_BYTES);
        nvmtl_air_render_capture_t *c = NULL;
        CHECK_EQ(nvmtl_air_render_capture_create(&c, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x10u,
                                                       (uint64_t)(uintptr_t)target, 0x4000u),
                 NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x20u,
                                                       (uint64_t)(uintptr_t)vbuf,
                                                       ITEM327_REF_BUFFER_BYTES),
                 NVMTL_AIR_RENDER_OK);
        float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 0x10u, REF_W, REF_H, REF_PITCH,
                                                     NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                     NVMTL_AIR_RENDER_LOAD_DONT_CARE,
                                                     NVMTL_AIR_RENDER_STORE_STORE,
                                                     clear, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_set_pipeline(c, p, e, sizeof e), NVMTL_AIR_RENDER_OK);
        float vp[6] = { 0.0f, 0.0f, (float)REF_W, (float)REF_H, 0.0f, 1.0f };
        CHECK_EQ(nvmtl_air_render_capture_set_viewport(c, vp, e, sizeof e), NVMTL_AIR_RENDER_OK);
        uint32_t sc[4] = { 0u, 0u, REF_W, REF_H };
        CHECK_EQ(nvmtl_air_render_capture_set_scissor(c, sc, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX,
                                                      1u, 0x20u, 0u, ITEM327_REF_BUFFER_BYTES,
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
        CHECK_EQ(rec.vertex_required, ITEM327_REF_BUFFER_BYTES);
        CHECK_EQ(rec.g1_draws_emitted, 1u);
        CHECK_EQ(rec.g1_emitted_attr_ring, 1u);
        CHECK_EQ(rec.g1_emitted_clear_quad, 0u);
        CHECK(rec.pm4_dwords > 0u);
        CHECK(pm4_has_gs_user_data_bda(&rec, (uint64_t)(uintptr_t)vbuf, 6u));
        uint32_t attr_v0 = 0, attr_v1 = 0, attr_v2 = 0, attr_v3 = 0;
        CHECK(pm4_gs_user_data_word(&rec, 6u, 2u, &attr_v0));
        CHECK(pm4_gs_user_data_word(&rec, 6u, 3u, &attr_v1));
        CHECK(pm4_gs_user_data_word(&rec, 6u, 4u, &attr_v2));
        CHECK(pm4_gs_user_data_word(&rec, 6u, 5u, &attr_v3));
        CHECK(attr_v1 != 0u && attr_v2 == NVMTL_AIR_RENDER_CAPTURE_ATTR_RING_BYTES);
        uint32_t val = 0;
        CHECK(pm4_find_reg_value(&rec, 0, NVMTL_R_0286C4_SPI_VS_OUT_CONFIG, &val));
        CHECK_EQ(val, 0u);
        CHECK(pm4_find_reg_value(&rec, 0, NVMTL_R_0286CC_SPI_PS_INPUT_ENA, &val));
        CHECK_EQ(val, 0x2u);
        CHECK(pm4_find_reg_value(&rec, 0, NVMTL_R_0286D0_SPI_PS_INPUT_ADDR, &val));
        CHECK_EQ(val, 0x2u);
        CHECK(pm4_find_reg_value(&rec, 0, NVMTL_R_0286D8_SPI_PS_IN_CONTROL, &val));
        CHECK_EQ(val, 0x8001u);
        CHECK(pm4_find_reg_value(&rec, 0, NVMTL_R_0286E0_SPI_BARYC_CNTL, &val));
        CHECK_EQ(val, 0x20000u);
        CHECK(pm4_find_reg_value(&rec, 0, 0x00028644u, &val));
        CHECK_EQ(val, 0u);
        /* Capture is CPU-only: target host memory stays untouched. */
        const uint8_t *t = (const uint8_t *)target;
        int unchanged = 1;
        for (size_t i = 0; i < 0x4000u; i++) if (t[i] != 0x5A) { unchanged = 0; break; }
        CHECK(unchanged);
        nvmtl_air_render_capture_destroy(c);
    }
    nvmtl_air_render_pipeline_destroy(p);
    /* Legacy constant/VBO pair still accepted. */
    {
        nvmtl_air_render_pipeline_t *lp = create_synth_pipeline(0, 0, 1u, e, sizeof e);
        CHECK(lp != NULL);
        nvmtl_air_render_pipeline_destroy(lp);
    }
    free(target);
    free(vbuf);
}

static void test_synth_pipeline_mismatch_negatives(void)
{
    char e[256];
    nvsc_fixture_t vs, ps;
    nvmtl_air_render_pipeline_t *p = NULL;
#define TRY_PAIR(vsi, psi, binding) do { \
        make_synth_nvsc(&vs, NVMTL_AIR_NVSC_STAGE_VERTEX, vsi, binding, "vs"); \
        make_synth_nvsc(&ps, NVMTL_AIR_NVSC_STAGE_FRAGMENT, psi, 0u, "ps"); \
        p = (nvmtl_air_render_pipeline_t *)0x1; \
        CHECK(nvmtl_air_render_pipeline_create(vs.data, vs.len, ps.data, ps.len, \
                                               &p, e, sizeof e) != NVMTL_AIR_RENDER_OK); \
        CHECK(p == NULL); \
    } while (0)
    /* Interface mismatches: interp VS + legacy PS, legacy VS + interp PS,
     * binding out of range. */
    TRY_PAIR(1, 0, 1u);
    TRY_PAIR(0, 1, 1u);
    TRY_PAIR(1, 1, 31u);
#undef TRY_PAIR
    /* NVSC field corruptions for the interp VS/PS. */
    make_synth_nvsc(&vs, NVMTL_AIR_NVSC_STAGE_VERTEX, 1, 1u, "vs");
    make_synth_nvsc(&ps, NVMTL_AIR_NVSC_STAGE_FRAGMENT, 1, 0u, "ps");
    nvsc_fixture_t vs0 = vs, ps0 = ps;
#define EXPECT_NVSC_REJECT(which, off, val, label) do { \
        vs = vs0; ps = ps0; \
        put32((which).data + (off), (val)); \
        p = NULL; \
        int rc_ = nvmtl_air_render_pipeline_create(vs.data, vs.len, ps.data, ps.len, \
                                                   &p, e, sizeof e); \
        if (rc_ == NVMTL_AIR_RENDER_OK) { \
            fprintf(stderr, "FAIL NVSC negative unexpectedly accepted: %s\n", label); \
            g_failures++; \
            nvmtl_air_render_pipeline_destroy(p); \
        } \
        g_checks++; \
    } while (0)
    EXPECT_NVSC_REJECT(vs, NVMTL_AIR_NVSC_OFF_GFX_VS_PARAM_EXPORTS, 0u, "VS exports 0 with attr ring");
    EXPECT_NVSC_REJECT(vs, NVMTL_AIR_NVSC_OFF_GFX_NUM_OUTPUTS, 1u, "VS single output");
    EXPECT_NVSC_REJECT(vs, NVMTL_AIR_NVSC_OFF_GFX_ATTR_RING_SGPR, 0u, "VS attr ring offset 0");
    EXPECT_NVSC_REJECT(vs, NVMTL_AIR_NVSC_OFF_GFX_ATTR_RING_SGPR, 0xFFFFFFFFu, "VS attr ring missing");
    EXPECT_NVSC_REJECT(vs, NVMTL_AIR_NVSC_OFF_GFX_SPI_VS_OUT_CONFIG, 1u, "VS export count mismatch");
    EXPECT_NVSC_REJECT(vs, NVMTL_AIR_NVSC_OFF_USER_SGPR_COUNT, 2u, "VS user sgprs 2");
    EXPECT_NVSC_REJECT(vs, NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_SIZE, 16u, "VS buffer size 16");
    EXPECT_NVSC_REJECT(vs, NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_ALIGN, 8u, "VS buffer align 8");
    EXPECT_NVSC_REJECT(vs, NVMTL_AIR_NVSC_OFF_SCRATCH_PER_WAVE, 0u, "VS scratch off with RSRC2.SCRATCH_EN");
    EXPECT_NVSC_REJECT(vs, NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS, 0u, "VS attr ring feature missing");
    EXPECT_NVSC_REJECT(ps, NVMTL_AIR_NVSC_OFF_GFX_PS_INPUT_CNTL_COUNT, 0u, "PS cntl count 0 with input");
    EXPECT_NVSC_REJECT(ps, NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS, 0u, "PS num_inputs 0 with cntl");
    EXPECT_NVSC_REJECT(ps, NVMTL_AIR_NVSC_OFF_GFX_PS_INPUT_CNTL_COUNT, 2u, "PS cntl count 2");
    EXPECT_NVSC_REJECT(ps, NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ENA, 0x4u, "PS input ena linear");
    EXPECT_NVSC_REJECT(ps, NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ADDR, 0u, "PS input addr 0");
    EXPECT_NVSC_REJECT(ps, NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_IN_CONTROL, 0x8000u, "PS in_control no NUM_INTERP");
    EXPECT_NVSC_REJECT(ps, NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_IN_CONTROL, 0x8002u, "PS in_control NUM_INTERP 2");
    EXPECT_NVSC_REJECT(ps, NVMTL_AIR_NVSC_OFF_GFX_SPI_BARYC_CNTL, 0u, "PS baryc CENTER without POS ena");
    EXPECT_NVSC_REJECT(ps, NVMTL_AIR_NVSC_OFF_GFX_SPI_BARYC_CNTL, 0x00010000u, "PS baryc CENTROID");
    EXPECT_NVSC_REJECT(ps, NVMTL_AIR_NVSC_OFF_GFX_NUM_OUTPUTS, 2u, "PS outputs 2");
    /* Item 384: explicit RT mask / color-format negative coverage. */
    EXPECT_NVSC_REJECT(ps, NVMTL_AIR_NVSC_OFF_GFX_CB_SHADER_MASK, 0x7u, "PS cb shader mask 0x7");
    EXPECT_NVSC_REJECT(ps, NVMTL_AIR_NVSC_OFF_GFX_SPI_SHADER_COL_FORMAT, 2u, "PS col format not FP16_ABGR");
    EXPECT_NVSC_REJECT(ps, NVMTL_AIR_NVSC_OFF_GFX_RESERVED1, 1u, "reserved1 nonzero");
    EXPECT_NVSC_REJECT(ps, NVMTL_AIR_NVSC_OFF_RESERVED0, 1u, "reserved0 nonzero");
#undef EXPECT_NVSC_REJECT
}

static void test_synth_capture_negatives(void)
{
    char e[256]; e[0] = 0;
    nvmtl_air_render_pipeline_t *p = create_synth_pipeline(1, 1, 1u, e, sizeof e);
    CHECK(p != NULL);
    void *target = aligned_alloc_block(4096, 0x4000);
    void *vbuf = aligned_alloc_block(256, ITEM327_REF_BUFFER_BYTES);
    void *vbuf_111 = aligned_alloc_block(256, 111);
    void *vbuf_95 = aligned_alloc_block(256, 95);
    CHECK(target && vbuf && vbuf_111 && vbuf_95);
    if (target && vbuf && vbuf_111 && vbuf_95) {
        nvmtl_air_render_capture_t *c = NULL;
        CHECK_EQ(nvmtl_air_render_capture_create(&c, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x10u,
                                                       (uint64_t)(uintptr_t)target, 0x4000u),
                 NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x20u,
                                                       (uint64_t)(uintptr_t)vbuf,
                                                       ITEM327_REF_BUFFER_BYTES),
                 NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x21u,
                                                       (uint64_t)(uintptr_t)vbuf_111, 111u),
                 NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x22u,
                                                       (uint64_t)(uintptr_t)vbuf_95, 95u),
                 NVMTL_AIR_RENDER_OK);
        float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 0x10u, REF_W, REF_H, REF_PITCH,
                                                     NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                     NVMTL_AIR_RENDER_LOAD_DONT_CARE,
                                                     NVMTL_AIR_RENDER_STORE_STORE,
                                                     clear, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_set_pipeline(c, p, e, sizeof e), NVMTL_AIR_RENDER_OK);
        /* Unbound required binding 1. */
        CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                               e, sizeof e), NVMTL_AIR_RENDER_ERR_BIND_UNBOUND);
        /* Binding wrong index only. */
        CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX,
                                                      2u, 0x20u, 0u, ITEM327_REF_BUFFER_BYTES,
                                                      e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                               e, sizeof e), NVMTL_AIR_RENDER_ERR_BIND_UNBOUND);
        /* Misaligned offset. */
        CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX,
                                                      1u, 0x21u, 8u, 111u,
                                                      e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                               e, sizeof e), NVMTL_AIR_RENDER_ERR_BIND_ALIGN);
        /* Aligned offset 16 with 111-byte resource: 16+96=112 > 111. */
        CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX,
                                                      1u, 0x21u, 16u, 111u,
                                                      e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                               e, sizeof e), NVMTL_AIR_RENDER_ERR_BIND_BOUNDS);
        /* Exact 95-byte resource with 96-byte requirement. */
        CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX,
                                                      1u, 0x22u, 0u, 95u,
                                                      e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                               e, sizeof e), NVMTL_AIR_RENDER_ERR_BIND_BOUNDS);
        /* Released resource. */
        CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX,
                                                      1u, 0x20u, 0u, ITEM327_REF_BUFFER_BYTES,
                                                      e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_resource_release(c, 0x20u), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                               e, sizeof e), NVMTL_AIR_RENDER_OK);
        /* In positive draw, pipeline re-bind/order etc. */
        CHECK_EQ(nvmtl_air_render_capture_unbind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX, 1u,
                                                        e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_end(c, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_validate(c, e, sizeof e), NVMTL_AIR_RENDER_OK);
        uint32_t refs = 0;
        CHECK_EQ(nvmtl_air_render_capture_resource_refs(c, 0x20u, &refs), NVMTL_AIR_RENDER_OK);
        CHECK(refs >= 1u); /* retained by capture after app release */
        CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0u, 3u, 1u, 0u,
                                               e, sizeof e), NVMTL_AIR_RENDER_ERR_ENDED);
        CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 0x10u, REF_W, REF_H, REF_PITCH,
                                                     NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,
                                                     NVMTL_AIR_RENDER_LOAD_DONT_CARE,
                                                     NVMTL_AIR_RENDER_STORE_STORE,
                                                     clear, e, sizeof e),
                 NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_pass_count(c), 2u);
        CHECK_EQ(nvmtl_air_render_capture_end(c, e, sizeof e), NVMTL_AIR_RENDER_OK);
        nvmtl_air_render_capture_destroy(c);
    }
    free(target); free(vbuf); free(vbuf_111); free(vbuf_95);
    nvmtl_air_render_pipeline_destroy(p);
}

#ifndef ITEM327_NO_FRONTEND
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
    g_dlopen_calls = 0; g_dlopen_forbidden = 0; g_forbidden_calls = 0; g_last_dlopen[0] = 0;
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
                        nvmtl_air_strict_compile_result_t *cr, nvsc_fixture_t *blob)
{
    char d[PATH_MAX];
    case_dir(root, tag, d, sizeof d);
    set_frontend_env(dylib);
    memset(cr, 0, sizeof *cr);
    int rc = nvmtl_air_strict_compile_expected(fx->data, fx->size, stage, entry, d, 0u, cr);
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
        memcpy(blob->data, raw, raw_len); blob->len = raw_len;
    }
    free(raw);
    return rc;
}

/* Original synthetic AIR for a live varying preceded by an unused position. */
static void make_fragment_with_unused_position(spec_t *s, const char *entry,
                                               item327_handles_t *h)
{
    make_item327_ps_interp_h(s, entry, h);
    ty_t *fn = &s->types[s->fn_ty];
    fn->nparams = 2u;
    fn->params[1] = fn->params[0];
    s->nmd = h->ps_m_arg;
    mconst_int(s, (uint32_t)h->t_i32, 1);
    int32_t one = md_val(s, (uint32_t)h->t_i32, 2u);
    int32_t pos = md_str(s, "air.position");
    int32_t linear = md_str(s, "air.no_perspective");
    int32_t name = md_str(s, "unused_pos");
    int32_t unused = md_str(s, "air.arg_unused");
    int32_t key = md_str(s, "generated(5colorDv4_f)");
    int32_t position = md_node(s, (int32_t[]){
        h->ps_m_v0, pos, h->ps_s_center, linear, h->s_tk, h->s_f4, h->s_an, name, unused
    }, 9u);
    h->ps_m_arg = md_node(s, (int32_t[]){
        one, h->ps_s_fi, key, h->ps_s_center, h->ps_s_persp, h->s_tk, h->s_f4, h->s_an, h->ps_s_col
    }, 9u);
    h->ps_m_inputs = md_node(s, (int32_t[]){ position, h->ps_m_arg }, 2u);
    int32_t function = md_val(s, (uint32_t)s->fn_ty, 0u);
    int32_t stage = md_node(s, (int32_t[]){ function, h->ps_m_outputs, h->ps_m_inputs }, 3u);
    s->md[md_next(s)] = (md_t){ .kind = MDK_NAME, .str = "air.fragment" };
    s->md[md_next(s)] = (md_t){ .kind = MDK_NAMED, .nops = 1u, .ops = { stage } };
}

static void test_fragment_with_unused_position(const char *root, const char *dylib,
                                                const nvsc_fixture_t *vs)
{
    const char *entry = "fixture_position_varying";
    const uint32_t stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    spec_t s;
    item327_handles_t h;
    fixture_t fx;
    make_fragment_with_unused_position(&s, entry, &h);
    build_fixture(&s, &fx);
    nvsc_fixture_t cold = {0}, warm = {0};
    nvmtl_air_strict_compile_result_t cr;
    compile_real(root, dylib, "fragment_position", &fx, stage, entry, &cr, &cold);
    CHECK_EQ(cr.text.gw.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
    CHECK_EQ(cr.graphics.wave_size, 32u);
    CHECK(cr.graphics.isa_bytes > 0u);
    CHECK_EQ(cr.graphics.num_inputs, 1u);
    CHECK_EQ(cr.graphics.num_outputs, 1u);
    CHECK_EQ(cr.graphics.n_arg_slots, 0u);
    CHECK_EQ(cr.graphics.n_buffers, 0u);
    CHECK_EQ(cr.graphics.user_sgprs, 0u);
    CHECK_EQ(cr.graphics.spi_ps_input_ena, 2u);
    CHECK_EQ(cr.graphics.spi_ps_input_addr, 2u);
    CHECK_EQ(cr.graphics.spi_baryc_cntl, 0x20000u);
    CHECK_EQ(cr.graphics.cb_shader_mask, 0xfu);
    nvmtl_air_strict_compile_result_free(&cr);

    compile_real(root, dylib, "fragment_position", &fx, stage, entry, &cr, &warm);
    CHECK_EQ(cr.text.gw.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
    CHECK_EQ(warm.len, cold.len);
    CHECK(memcmp(warm.data, cold.data, cold.len) == 0);
    nvmtl_air_strict_compile_result_free(&cr);

    char error[256];
    nvmtl_air_render_pipeline_t *pipeline = NULL;
    CHECK_EQ(nvmtl_air_render_pipeline_create(vs->data, vs->len, warm.data, warm.len,
                                              &pipeline, error, sizeof error), NVMTL_AIR_RENDER_OK);
    nvmtl_air_render_pipeline_destroy(pipeline);

    for (unsigned i = 0; i < 7u; ++i) {
        make_fragment_with_unused_position(&s, entry, &h);
        md_t *varying = &s.md[h.ps_m_arg];
        md_t *position = &s.md[s.md[h.ps_m_inputs].ops[0]];
        switch (i) {
        case 0: s.md[varying->ops[1]].str = "air.buffer"; break;
        case 1: s.md[varying->ops[4]].str = "air.no_perspective"; break;
        case 2: s.md[varying->ops[2]].str = "generated(4otherDv4_f)"; break;
        case 3: position->nops--; break;
        case 4: s.ret_rel = 2u; break; /* Return position instead of the varying. */
        default: break;
        }
        build_fixture(&s, &fx);
        const uint32_t requested = i == 5u ? NVMTL_AIR_GATEWAY_STAGE_VERTEX : stage;
        if (i == 6u) fx.data[0] = 0;
        set_frontend_env(dylib);
        CHECK(nvmtl_air_strict_compile_expected(fx.data, fx.size, requested, entry,
                                                NULL, 0u, &cr) != NVMTL_AIR_GATEWAY_OK);
        CHECK(cr.text.gw.text == NULL && cr.graphics.isa == NULL);
        CHECK_EQ(g_dlopen_calls, 0);
        CHECK_EQ(g_forbidden_calls, 0);
        nvmtl_air_strict_compile_result_free(&cr);
    }
}

static void capture_direct_pair(uint8_t *vs, size_t vs_bytes,
                                const uint8_t *ps, size_t ps_bytes)
{
    char error[256] = {0};
    nvmtl_air_render_pipeline_t *p = NULL;
    set_frontend_env(NULL);
    const int status = nvmtl_air_render_pipeline_create(vs, vs_bytes, ps, ps_bytes,
                                                        &p, error, sizeof error);
    CHECK_EQ(status, NVMTL_AIR_RENDER_OK);
    if (status != NVMTL_AIR_RENDER_OK) {
        fprintf(stderr, "direct pipeline: %s%c", error, 10);
        return;
    }
    nvmtl_air_render_capture_t *c = NULL;
    CHECK_EQ(nvmtl_air_render_capture_create(&c, error, sizeof error), NVMTL_AIR_RENDER_OK);
    void *target = aligned_alloc_block(4096u, 0x4000u);
    CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 1u, (uintptr_t)target, 0x4000u),
             NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 1u, REF_W, REF_H, REF_PITCH,
             NVMTL_AIR_RENDER_FMT_BGRA8_UNORM, NVMTL_AIR_RENDER_LOAD_DONT_CARE,
             NVMTL_AIR_RENDER_STORE_STORE, NULL, error, sizeof error), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_set_pipeline(c, p, error, sizeof error), NVMTL_AIR_RENDER_OK);
    void *buffers[4];
    for (unsigned i = 0; i < 4u; i++) {
        buffers[i] = aligned_alloc_block(256u, 256u);
        CHECK_EQ(nvmtl_air_render_capture_resource_add(c, i + 2u, (uintptr_t)buffers[i], 256u),
                 NVMTL_AIR_RENDER_OK);
    }
    CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 6u, 0u, 256u), NVMTL_AIR_RENDER_ERR_ARG);
    CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 6u, UINT64_C(1) << 48, 256u),
             NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_FRAGMENT,
             0u, 5u, 0u, 256u, error, sizeof error), NVMTL_AIR_RENDER_OK);
    for (unsigned i = 0; i < 2u; i++) {
        CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX,
                 i, i + 2u, 0u, 256u, error, sizeof error), NVMTL_AIR_RENDER_OK);
    }
    const struct { uint64_t id, offset; int expected; } attempts[] = {
        {0u, 0u, NVMTL_AIR_RENDER_ERR_BIND_UNBOUND},
        {4u, 208u, NVMTL_AIR_RENDER_ERR_BIND_BOUNDS},
        {4u, 4u, NVMTL_AIR_RENDER_ERR_BIND_ALIGN},
        {6u, 0u, NVMTL_AIR_RENDER_ERR_DRAW_PREP},
        {4u, 16u, NVMTL_AIR_RENDER_OK},
    };
    for (unsigned i = 0; i < sizeof attempts / sizeof attempts[0]; i++) {
        if (attempts[i].id != 0u) {
            CHECK_EQ(nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX, 2u,
                     attempts[i].id, attempts[i].offset, 256u, error, sizeof error), NVMTL_AIR_RENDER_OK);
        }
        CHECK_EQ(nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE,
                 0u, 3u, 1u, 0u, error, sizeof error), attempts[i].expected);
        CHECK_EQ(nvmtl_air_render_capture_draw_count(c), attempts[i].expected == NVMTL_AIR_RENDER_OK);
    }
    CHECK_EQ(nvmtl_air_render_capture_end(c, error, sizeof error), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(nvmtl_air_render_capture_validate(c, error, sizeof error), NVMTL_AIR_RENDER_OK);
    nvmtl_air_render_draw_record_t rec = {0};
    CHECK_EQ(nvmtl_air_render_capture_draw_record(c, 0u, &rec), NVMTL_AIR_RENDER_OK);
    CHECK_EQ(rec.vertex_buffer_count, 3u);
    CHECK_EQ(rec.g1_emitted_attr_ring, 1u);
    CHECK_EQ(rec.g1_draws_emitted, 1u);
    for (unsigned i = 0; i < 3u; i++) {
        uint32_t lo = 0u, hi = 0u, refs = 0u;
        CHECK(pm4_gs_user_data_word(&rec, 10u, 2u * i, &lo));
        CHECK(pm4_gs_user_data_word(&rec, 10u, 2u * i + 1u, &hi));
        CHECK_EQ(((uint64_t)hi << 32) | lo, (uintptr_t)buffers[i] + (i == 2u ? 16u : 0u));
        CHECK_EQ(rec.vertex_buffers[i].required, i == 2u ? 64u : 24u);
        CHECK_EQ(nvmtl_air_render_capture_resource_refs(c, i + 2u, &refs), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(refs, 2u);
    }
    nvmtl_air_render_capture_destroy(c);
    nvmtl_air_render_pipeline_destroy(p);
    free(target);
    for (unsigned i = 0; i < 4u; i++) free(buffers[i]);

    const struct { size_t off; uint32_t value; } bad_layouts[] = {
        {NVMTL_AIR_NVSC_OFF_N_ARG_SLOTS, 4u},
        {NVMTL_AIR_NVSC_OFF_N_BUFFERS, 4u},
        {NVMTL_AIR_NVSC_OFF_USER_SGPR_COUNT, 12u},
        {NVMTL_AIR_NVSC_OFF_SCRATCH_PER_WAVE, NVMTL_AIR_RENDER_DIRECT_VS_MAX_SCRATCH + 256u},
    };
    for (unsigned i = 0; i < sizeof bad_layouts / sizeof bad_layouts[0]; i++) {
        uint8_t *field = vs + bad_layouts[i].off;
        const uint32_t saved = get32(field);
        put32(field, bad_layouts[i].value);
        p = NULL;
        CHECK_EQ(nvmtl_air_render_pipeline_create(vs, vs_bytes, ps, ps_bytes, &p, error, sizeof error),
                 NVMTL_AIR_RENDER_ERR_NVSC_LAYOUT);
        CHECK(p == NULL);
        nvmtl_air_render_pipeline_destroy(p);
        put32(field, saved);
    }
    const size_t old_text_len = get32(vs + NVMTL_AIR_NVSC_OFF_TEXT_LEN);
    const size_t text_limit = NVMTL_AIR_GATEWAY_MAX_TEXT_BYTES;
    const size_t isa_offset = NVMTL_AIR_NVSC_HEADER_BYTES +
                              get32(vs + NVMTL_AIR_NVSC_OFF_ENTRY_LEN) + old_text_len;
    CHECK(old_text_len <= text_limit && isa_offset <= vs_bytes);
    if (old_text_len <= text_limit && isa_offset <= vs_bytes) {
        uint8_t *padded = malloc(vs_bytes + text_limit + 1u - old_text_len);
        CHECK(padded != NULL);
        if (padded) {
            memcpy(padded, vs, isa_offset);
            for (unsigned extra = 0; extra < 2u; extra++) {
                const size_t pad = text_limit + extra - old_text_len;
                memset(padded + isa_offset, ' ', pad);
                memcpy(padded + isa_offset + pad, vs + isa_offset, vs_bytes - isa_offset);
                put64(padded + NVMTL_AIR_NVSC_OFF_TEXT_LEN, text_limit + extra);
                p = NULL;
                CHECK_EQ(nvmtl_air_render_pipeline_create(padded, vs_bytes + pad, ps, ps_bytes,
                         &p, error, sizeof error), extra ? NVMTL_AIR_RENDER_ERR_NVSC_SIZE
                                                         : NVMTL_AIR_RENDER_OK);
                CHECK(extra ? p == NULL : p != NULL);
                nvmtl_air_render_pipeline_destroy(p);
            }
            free(padded);
        }
    }
    CHECK_EQ(g_dlopen_calls, 0);
    CHECK_EQ(g_forbidden_calls, 0);
}

static void test_direct_vertex(const char *root, const char *dylib)
{
    static const char entry[] = "direct_test_vertex";
    static const char frag[] = "direct_test_fragment";
    spec_t s;
    fixture_t fx, ps;
    make_direct_vertex(&s, entry);
    build_fixture(&s, &fx);
    CHECK(s.ninst > 16);
    make_direct_fragment(&s, frag, 0, 1);
    build_fixture(&s, &ps);
    char cache[PATH_MAX];
    case_dir(root, "direct_vertex", cache, sizeof cache);
    uint8_t *nvsc[2] = {NULL, NULL};
    size_t bytes[2] = {0, 0};
    nvsc_fixture_t ps_nvsc[2] = {0};
    nvmtl_air_strict_compile_result_t cr;
    for (unsigned run = 0; run < 2; run++) {
        set_frontend_env(dylib);
        const int rc = nvmtl_air_strict_compile_expected(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                                         entry, cache, 0u, &cr);
        CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
        if (rc) {
            fprintf(stderr, "direct vertex: rc=%d decoder=%d block=%u record=%u guard=%u native=%s%c",
                    rc, cr.text.diag.decode_status, cr.text.diag.decode_block_id,
                    cr.text.diag.decode_record_code, cr.text.diag.guard_reason, cr.native_error, 10);
        } else {
            CHECK(cr.text.gw.text_len > 4095u);
            CHECK_EQ(cr.text.gw.source, run ? NVMTL_AIR_GATEWAY_SOURCE_WARM
                                          : NVMTL_AIR_GATEWAY_SOURCE_COLD);
            CHECK_EQ(cr.graphics.n_arg_slots, 3u);
            CHECK_EQ(cr.graphics.user_sgprs, 10u);
            CHECK_EQ(cr.graphics.attr_ring_sgpr_offset, 6u);
            CHECK(cr.graphics.scratch_bytes_per_wave > 0u);
            CHECK_EQ(nvmtl_air_strict_compile_serialize(&cr, &nvsc[run], &bytes[run]), 0);
            if (run == 0u)
                printf("EVIDENCE item327_direct_vs text=%zu isa=%zu nvsc=%zu scratch=%u%c",
                       (size_t)cr.text.gw.text_len, (size_t)cr.graphics.isa_bytes, bytes[run],
                       cr.graphics.scratch_bytes_per_wave, 10);
        }
        CHECK_EQ(g_dlopen_calls, rc == 0 ? 1 : 0);
        CHECK_EQ(g_forbidden_calls, 0);
        CHECK_EQ(g_dlopen_forbidden, 0);
        nvmtl_air_strict_compile_result_free(&cr);
        compile_real(root, dylib, "direct_fragment", &ps, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                     frag, &cr, &ps_nvsc[run]);
        CHECK_EQ(cr.text.gw.source, run ? NVMTL_AIR_GATEWAY_SOURCE_WARM
                                      : NVMTL_AIR_GATEWAY_SOURCE_COLD);
        CHECK_EQ(cr.graphics.n_buffers, 1u);
        CHECK_EQ(cr.graphics.num_inputs, 1u);
        nvmtl_air_strict_compile_result_free(&cr);
        if (nvsc[run] && ps_nvsc[run].len != 0u)
            capture_direct_pair(nvsc[run], bytes[run], ps_nvsc[run].data, ps_nvsc[run].len);
    }
    if (nvsc[0] && nvsc[1]) {
        CHECK_EQ(bytes[0], bytes[1]);
        CHECK(bytes[0] == bytes[1] && memcmp(nvsc[0], nvsc[1], bytes[0]) == 0);
    }
    CHECK_EQ(ps_nvsc[0].len, ps_nvsc[1].len);
    CHECK(ps_nvsc[0].len == ps_nvsc[1].len &&
          memcmp(ps_nvsc[0].data, ps_nvsc[1].data, ps_nvsc[0].len) == 0);
    for (unsigned i = 0; i < 3u; i++) {
        if (i == 1u) {
            make_direct_vertex(&s, entry);
            s.types[s.fn_ty].params[3] = s.types[s.fn_ty].params[2];
            build_fixture(&s, &fx);
        } else if (i == 2u) {
            make_direct_vertex(&s, entry);
            build_fixture(&s, &fx);
            fx.data[0] ^= 1u;
        }
        const uint32_t stage = i == 0u ? NVMTL_AIR_GATEWAY_STAGE_FRAGMENT : NVMTL_AIR_GATEWAY_STAGE_VERTEX;
        set_frontend_env(dylib);
        CHECK(nvmtl_air_strict_compile_expected(fx.data, fx.size, stage, entry,
                                                NULL, 0u, &cr) != NVMTL_AIR_GATEWAY_OK);
        CHECK(cr.text.gw.text == NULL && cr.graphics.isa == NULL);
        CHECK_EQ(g_dlopen_calls, 0);
        CHECK_EQ(g_forbidden_calls, 0);
        nvmtl_air_strict_compile_result_free(&cr);
    }
    free(nvsc[0]);
    free(nvsc[1]);
}

static void test_direct_fragment_preflight(const char *root, const char *dylib)
{
    static const char entry[] = "fragment_buffer_bounds";
    nvmtl_air_strict_compile_result_t cr;
    spec_t s;
    fixture_t fx;
    nvsc_fixture_t nvsc[2] = {0};
    make_direct_fragment(&s, entry, 30, 1);
    build_fixture(&s, &fx);
    for (unsigned run = 0; run < 2u; run++) {
        compile_real(root, dylib, entry, &fx, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                     entry, &cr, &nvsc[run]);
        CHECK_EQ(cr.text.gw.source, run ? NVMTL_AIR_GATEWAY_SOURCE_WARM
                                      : NVMTL_AIR_GATEWAY_SOURCE_COLD);
        CHECK_EQ(cr.graphics.n_buffers, 1u);
        CHECK(nvsc[run].len >= NVMTL_AIR_NVSC_HEADER_BYTES);
        CHECK_EQ(get32(nvsc[run].data + NVMTL_AIR_NVSC_OFF_BUFFER_BINDING), 30u);
        CHECK_EQ(g_dlopen_calls, 1);
        nvmtl_air_strict_compile_result_free(&cr);
    }
    CHECK(nvsc[0].len != 0u && nvsc[0].len == nvsc[1].len &&
          memcmp(nvsc[0].data, nvsc[1].data, nvsc[0].len) == 0);

    static const struct { int32_t binding, count; } invalid[] = {
        {-1, 1}, {31, 1}, {0, 0}, {0, 2},
    };
    char cache[PATH_MAX];
    case_dir(root, entry, cache, sizeof cache);
    for (unsigned i = 0; i < sizeof invalid / sizeof invalid[0]; i++) {
        make_direct_fragment(&s, entry, invalid[i].binding, invalid[i].count);
        build_fixture(&s, &fx);
        set_frontend_env(dylib);
        CHECK_EQ(nvmtl_air_strict_compile_expected(fx.data, fx.size,
                    NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, entry, cache, 0u, &cr),
                 NVMTL_AIR_GATEWAY_ERR_GUARD);
        CHECK_EQ(cr.text.diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_METADATA);
        CHECK_EQ(cr.text.diag.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_SKIPPED);
        CHECK(cr.text.gw.text == NULL && cr.graphics.isa == NULL);
        CHECK_EQ(g_dlopen_calls, 0);
        CHECK_EQ(g_forbidden_calls, 0);
        nvmtl_air_strict_compile_result_free(&cr);
    }
}

static void capture_attribute_pair(const uint8_t *vs, size_t vs_len,
                                   const uint8_t *ps, size_t ps_len)
{
    char err[256];
    nvmtl_air_render_pipeline_t *pipeline = NULL;
    int rc = nvmtl_air_render_pipeline_create(vs, vs_len, ps, ps_len, &pipeline, err, sizeof err);
    CHECK_EQ(rc, 0);
    if (rc) { fprintf(stderr, "attribute pipeline: %s%c", err, 10); return; }
    nvmtl_air_render_capture_t *c = NULL;
    CHECK_EQ(nvmtl_air_render_capture_create(&c, err, sizeof err), 0);
    const uint64_t base[] = {0x20000000, 0x30000010, 0x40000000, 0x50000000, 0x60000000};
    const uint64_t size[] = {0x4000, 80, 80, 44, 80};
    for (unsigned i = 0; i < 5; i++)
        CHECK_EQ(nvmtl_air_render_capture_resource_add(c, i + 1, base[i], size[i]), 0);
    const float clear[4] = {0, 0, 0, 1}, vp[6] = {0, 0, REF_W, REF_H, 0, 1};
    const uint32_t sc[4] = {0, 0, REF_W, REF_H};
    CHECK_EQ(nvmtl_air_render_capture_begin_pass(c, 1, REF_W, REF_H, REF_PITCH,
        NVMTL_AIR_RENDER_FMT_BGRA8_UNORM, NVMTL_AIR_RENDER_LOAD_DONT_CARE,
        NVMTL_AIR_RENDER_STORE_STORE, clear, err, sizeof err), 0);
    CHECK_EQ(nvmtl_air_render_capture_set_pipeline(c, pipeline, err, sizeof err), 0);
    CHECK_EQ(nvmtl_air_render_capture_set_viewport(c, vp, err, sizeof err), 0);
    CHECK_EQ(nvmtl_air_render_capture_set_scissor(c, sc, err, sizeof err), 0);
#define DRAW() nvmtl_air_render_capture_draw(c, NVMTL_AIR_RENDER_PRIM_TRIANGLE, 0, 3, 1, 0, err, sizeof err)
#define STREAM(slot, id, off, stride) nvmtl_air_render_capture_bind_vertex_attribute(c, slot, id, off, stride, err, sizeof err)
#define MATRIX(off) nvmtl_air_render_capture_bind_buffer(c, NVMTL_AIR_RENDER_STAGE_VERTEX, 1, 2, off, 0, err, sizeof err)
    CHECK_EQ(STREAM(2, 3, 0, 16), NVMTL_AIR_RENDER_ERR_BIND_INDEX);
    CHECK_EQ(STREAM(0, 3, 0, 12), NVMTL_AIR_RENDER_ERR_BIND_ALIGN);
    CHECK_EQ(STREAM(1, 4, 0, 2052), NVMTL_AIR_RENDER_ERR_BIND_ALIGN);
    CHECK_EQ(MATRIX(32), 0);
    CHECK_EQ(DRAW(), NVMTL_AIR_RENDER_ERR_BIND_BOUNDS);
    CHECK_EQ(MATRIX(16), 0);
    CHECK_EQ(DRAW(), NVMTL_AIR_RENDER_ERR_BIND_UNBOUND);
    CHECK_EQ(STREAM(0, 3, 2, 24), NVMTL_AIR_RENDER_ERR_BIND_ALIGN);
    CHECK_EQ(STREAM(0, 3, 8, 24), 0);
    CHECK_EQ(STREAM(1, 4, 8, 16), 0);
    CHECK_EQ(DRAW(), NVMTL_AIR_RENDER_ERR_BIND_BOUNDS);
    CHECK_EQ(STREAM(1, 4, 4, 16), 0);
    CHECK_EQ(DRAW(), 0);
    CHECK_EQ(STREAM(0, 5, 0, 16), 0);
    for (unsigned id = 2; id <= 4; id++)
        CHECK_EQ(nvmtl_air_render_capture_resource_release(c, id), 0);
    CHECK_EQ(DRAW(), 0);
#undef MATRIX
#undef STREAM
#undef DRAW
    CHECK_EQ(nvmtl_air_render_capture_end(c, err, sizeof err), 0);
    CHECK_EQ(nvmtl_air_render_capture_validate(c, err, sizeof err), 0);
    for (unsigned id = 2; id <= 4; id++) {
        uint32_t refs = 0;
        CHECK_EQ(nvmtl_air_render_capture_resource_refs(c, id, &refs), 0);
        CHECK(refs >= 1u);
    }
    uint32_t ring[4] = {0};
    CHECK_EQ(nvmtl_g1_exec_build_attr_ring_vdesc(NVMTL_AIR_RENDER_CAPTURE_ATTR_RING_VA,
        NVMTL_AIR_RENDER_CAPTURE_ATTR_RING_BYTES, 1, ring), NVMTL_G1_EXEC_OK);
    for (unsigned i = 0; i < 2; i++) {
        nvmtl_air_render_draw_record_t rec = {0};
        CHECK_EQ(nvmtl_air_render_capture_draw_record(c, i, &rec), 0);
        CHECK_EQ(rec.vertex_input_table_va, NVMTL_AIR_RENDER_CAPTURE_VERTEX_INPUT_TABLE_VA +
                                           i * sizeof rec.vertex_input_table);
        const nullarc_air_nir_vertex_input_desc expected[NULLARC_AIR_NIR_VERTEX_INPUT_TABLE_ENTRIES] = {
            {base[i ? 4 : 2], i ? 16 : 24, i ? 0 : 8}, {base[3], 16, 4}
        };
        CHECK(memcmp(rec.vertex_input_table, expected, sizeof expected) == 0);
        CHECK_EQ(rec.vertex_attributes[0].required, i ? 48 : 64);
        CHECK_EQ(rec.vertex_attributes[1].required, 40);
        CHECK_EQ(rec.vertex_required, 64);
        CHECK_EQ(rec.g1_draws_emitted, 1);
        const uint32_t words[8] = {(uint32_t)(base[1] + 16), 0, ring[0], ring[1], ring[2], ring[3],
                                   (uint32_t)rec.vertex_input_table_va, 0};
        for (unsigned j = 0; j < 8; j++) {
            uint32_t word = 0;
            CHECK(pm4_gs_user_data_word(&rec, 8, j, &word));
            CHECK_EQ(word, words[j]);
        }
        if (i == 0) printf("EVIDENCE item327_attribute_capture pm4_dwords=%u matrix_bytes=%llu%c",
                           rec.pm4_dwords, (unsigned long long)rec.vertex_required, 10);
        nvmtl_air_render_placement_t placement = {
            .target_va = UINT64_C(0x100000000),
            .vs_isa_va = UINT64_C(0x100010000),
            .ps_isa_va = UINT64_C(0x100020000),
            .vertex_va = {UINT64_C(0x100030010)},
            .attr_ring_va = NVMTL_AIR_RENDER_CAPTURE_ATTR_RING_VA,
            .attr_ring_bytes = NVMTL_AIR_RENDER_CAPTURE_ATTR_RING_BYTES,
            .scratch_va = NVMTL_AIR_RENDER_CAPTURE_SCRATCH_VA,
            .scratch_bytes = NVMTL_AIR_RENDER_CAPTURE_SCRATCH_BYTES,
            .table_va = UINT64_C(0x100040000) + i * sizeof rec.vertex_input_table,
        };
        CHECK_EQ(nvmtl_air_render_encode_draw(&rec, &placement, err, sizeof err), 0);
        uint32_t low = 0, high = 0;
        CHECK(pm4_gs_user_data_word(&rec, 8, 6, &low));
        CHECK(pm4_gs_user_data_word(&rec, 8, 7, &high));
        CHECK_EQ((uint64_t)low | ((uint64_t)high << 32), placement.table_va);
        placement.table_va += 4u;
        CHECK(nvmtl_air_render_encode_draw(&rec, &placement, err, sizeof err) != 0);
    }
    nvmtl_air_render_capture_destroy(c);
    nvmtl_air_render_pipeline_destroy(pipeline);
}

static void test_attribute_vertex(const char *root, const char *dylib, const nvsc_fixture_t *ps)
{
    const char *entry = "fixture_attribute_vertex";
    spec_t s;
    fixture_t fx;
    int32_t matrix, position;
    make_attribute_vertex(&s, entry, &matrix, &position);
    build_fixture(&s, &fx);
    char cache[PATH_MAX];
    case_dir(root, "attribute_vertex", cache, sizeof cache);
    uint8_t *nvsc[2] = {NULL, NULL};
    size_t size[2] = {0, 0};
    nvmtl_air_strict_compile_result_t cr;
    for (unsigned i = 0; i < 2; i++) {
        set_frontend_env(dylib);
        int rc = nvmtl_air_strict_compile_expected(fx.data, fx.size,
            NVMTL_AIR_GATEWAY_STAGE_VERTEX, entry, cache, 0, &cr);
        CHECK_EQ(rc, 0);
        if (rc) fprintf(stderr, "attribute vertex: rc=%d decoder=%d block=%u record=%u guard=%u native=%s%c",
                        rc, cr.text.diag.decode_status, cr.text.diag.decode_block_id,
                        cr.text.diag.decode_record_code, cr.text.diag.guard_reason, cr.native_error, 10);
        CHECK_EQ(g_dlopen_calls, 1);
        CHECK_EQ(g_forbidden_calls, 0);
        CHECK_EQ(cr.text.gw.source, i ? NVMTL_AIR_GATEWAY_SOURCE_WARM : NVMTL_AIR_GATEWAY_SOURCE_COLD);
        CHECK_EQ(cr.graphics.wave_size, 32);
        CHECK_EQ(cr.graphics.num_inputs, 2);
        CHECK_EQ(cr.graphics.n_arg_slots, 2);
        CHECK_EQ(cr.graphics.attr_ring_sgpr_offset, 2);
        CHECK_EQ(cr.graphics.user_sgprs, 8);
        CHECK_EQ(nvmtl_air_strict_compile_serialize(&cr, &nvsc[i], &size[i]), 0);
        nvmtl_air_strict_compile_result_free(&cr);
    }
    if (nvsc[0] && nvsc[1]) {
        CHECK(size[0] == size[1] && memcmp(nvsc[0], nvsc[1], size[0]) == 0);
        capture_attribute_pair(nvsc[1], size[1], ps->data, ps->len);
        const unsigned offsets[] = {NVMTL_AIR_NVSC_OFF_SCRATCH_PER_WAVE,
            NVMTL_AIR_NVSC_OFF_BUFFER_BINDING, NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_ALIGN, 0};
        const uint32_t invalid[] = {4352, 2, 8, 0};
        for (unsigned i = 0; i < sizeof offsets / sizeof offsets[0]; i++) {
            set_frontend_env(dylib);
            char err[256];
            nvmtl_air_render_pipeline_t *pipeline = NULL;
            const uint32_t saved = get32(nvsc[1] + offsets[i]);
            put32(nvsc[1] + offsets[i], invalid[i]);
            CHECK(nvmtl_air_render_pipeline_create(nvsc[1], size[1], ps->data, ps->len,
                                                   &pipeline, err, sizeof err) != 0);
            CHECK(pipeline == NULL);
            CHECK_EQ(g_dlopen_calls, 0);
            CHECK_EQ(g_forbidden_calls, 0);
            put32(nvsc[1] + offsets[i], saved);
        }
    }
    free(nvsc[0]);
    free(nvsc[1]);
    for (unsigned i = 0; i < 7; i++) {
        make_attribute_vertex(&s, entry, &matrix, &position);
        switch (i) {
        case 0: s.md[matrix].ops[5] = s.md[matrix].ops[0]; break; /* binding */
        case 1: s.md[position].ops[4] = s.md[matrix].ops[0]; break; /* count */
        case 2: s.md[matrix].ops[13] = s.md[matrix].ops[5]; break; /* alignment */
        case 3: s.types[s.fn_ty].params[1] = s.types[s.fn_ty].params[0]; break;
        case 4: s.insts[1].ops[2] = 4; break; /* under-aligned load */
        }
        build_fixture(&s, &fx);
        if (i == 5) fx.data[0] ^= 1u;
        set_frontend_env(dylib);
        CHECK(nvmtl_air_strict_compile_expected(fx.data, fx.size, i == 6 ?
            NVMTL_AIR_GATEWAY_STAGE_FRAGMENT : NVMTL_AIR_GATEWAY_STAGE_VERTEX, entry, NULL, 0, &cr) != 0);
        CHECK_EQ(g_dlopen_calls, 0);
        CHECK_EQ(g_forbidden_calls, 0);
        nvmtl_air_strict_compile_result_free(&cr);
    }
}

static void test_real_mesa(const char *root, const char *dylib)
{
    test_direct_vertex(root, dylib);
    test_direct_fragment_preflight(root, dylib);
    set_frontend_env(dylib);
    spec_t s;
    item327_handles_t h;
    fixture_t vs, ps;
    make_item327_vs_interp_h(&s, "item327_vs_interp", &h);
    build_fixture(&s, &vs);
    make_item327_ps_interp_h(&s, "item327_ps_interp", &h);
    build_fixture(&s, &ps);

    nvmtl_air_strict_compile_result_t cvs, cps;
    nvsc_fixture_t bvs, bps;
    memset(&bvs, 0, sizeof bvs); memset(&bps, 0, sizeof bps);
    compile_real(root, dylib, "real_vs_interp", &vs, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                 "item327_vs_interp", &cvs, &bvs);
    compile_real(root, dylib, "real_ps_interp", &ps, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                 "item327_ps_interp", &cps, &bps);
    test_fragment_with_unused_position(root, dylib, &bvs);
    test_attribute_vertex(root, dylib, &bps);

    CHECK_HAS(cvs.text.gw.text, "insertvalue <{ <4 x float>, <4 x float> }> undef");
    CHECK_HAS(cvs.text.gw.text, "ret <{ <4 x float>, <4 x float> }> %8");
    CHECK_HAS(cps.text.gw.text, "ret <4 x float> %0");
    /* Vertex export / attribute-ring / SPI metadata and bindings. */
    CHECK_EQ(cvs.graphics.stage, NULLARC_AIR_NIR_STAGE_VERTEX);
    CHECK_EQ(cvs.graphics.wave_size, 32u);
    CHECK_EQ(cvs.graphics.num_outputs, 2u);
    CHECK_EQ(cvs.graphics.num_inputs, 0u);
    CHECK_EQ(cvs.graphics.vs_param_exports, 1u);
    CHECK_EQ(cvs.graphics.vs_has_attr_ring, 1u);
    CHECK_EQ(cvs.graphics.attr_ring_sgpr_offset, 2u);
    CHECK_EQ(cvs.graphics.user_sgprs, 6u);
    CHECK_EQ(cvs.graphics.n_buffers, 1u);
    CHECK_EQ(cvs.graphics.n_arg_slots, 1u);
    CHECK_EQ(cvs.graphics.arg_slots[0].kind, NULLARC_AIR_NIR_SLOT_BUFFER);
    CHECK_EQ(cvs.graphics.arg_slots[0].offset, 0u);
    CHECK_EQ(cvs.graphics.arg_slots[0].size, 2u);
    CHECK_EQ(cvs.graphics.spi_vs_out_config, 0u);
    CHECK_EQ(cvs.graphics.pa_cl_vs_out_cntl, 0u);
    CHECK(cvs.graphics.spi_shader_pos_format != 0u);
    CHECK_EQ(cvs.graphics.scratch_bytes_per_wave, 3072u);
    CHECK_EQ(cvs.graphics.spi_ps_input_cntl_count, 0u);
    CHECK_EQ(cvs.graphics.has_textures, 0u);
    CHECK_EQ(cvs.graphics.has_discard, 0u);
    /* Fragment interpolated input SPI / barycentric / RT0 metadata. */
    CHECK_EQ(cps.graphics.stage, NULLARC_AIR_NIR_STAGE_FRAGMENT);
    CHECK_EQ(cps.graphics.wave_size, 32u);
    CHECK_EQ(cps.graphics.num_outputs, 1u);
    CHECK_EQ(cps.graphics.num_inputs, 1u);
    CHECK_EQ(cps.graphics.spi_ps_input_cntl_count, 1u);
    CHECK_EQ(cps.graphics.spi_ps_input_cntl[0], 0u);
    CHECK_EQ(cps.graphics.spi_ps_input_ena, 0x00000002u);
    CHECK_EQ(cps.graphics.spi_ps_input_addr, 0x00000002u);
    CHECK_EQ(cps.graphics.spi_ps_in_control, 0x00008001u);
    CHECK_EQ(cps.graphics.spi_baryc_cntl, 0x00020000u);
    CHECK_EQ(cps.graphics.spi_shader_col_format, 4u);
    CHECK_EQ(cps.graphics.cb_shader_mask, 0xFu);
    CHECK_EQ(cps.graphics.db_shader_control & 0x30u, 0x10u);
    CHECK_EQ(cps.graphics.n_buffers, 0u);
    CHECK_EQ(cps.graphics.user_sgprs, 0u);
    /* Serialized NVSC header fields agree with the compiled metadata. */
    CHECK_EQ(get32(bvs.data + NVMTL_AIR_NVSC_OFF_GFX_NUM_OUTPUTS), 2u);
    CHECK_EQ(get32(bvs.data + NVMTL_AIR_NVSC_OFF_GFX_VS_PARAM_EXPORTS), 1u);
    CHECK_EQ(get32(bvs.data + NVMTL_AIR_NVSC_OFF_GFX_ATTR_RING_SGPR), 2u);
    CHECK_EQ(get32(bvs.data + NVMTL_AIR_NVSC_OFF_GFX_SPI_VS_OUT_CONFIG), 0u);
    CHECK_EQ(get32(bvs.data + NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS),
             NVMTL_AIR_NVSC_GFX_FEATURE_VS_HAS_ATTR_RING);
    CHECK_EQ(get32(bvs.data + NVMTL_AIR_NVSC_OFF_BUFFER_BINDING), 1u);
    CHECK_EQ(get32(bvs.data + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_SIZE), 32u);
    CHECK_EQ(get32(bvs.data + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_ALIGN), 16u);
    CHECK_EQ(get32(bvs.data + NVMTL_AIR_NVSC_OFF_SCRATCH_PER_WAVE), 3072u);
    CHECK_EQ(get32(bvs.data + NVMTL_AIR_NVSC_OFF_USER_SGPR_COUNT), 6u);
    CHECK_EQ(get32(bps.data + NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS), (1u << NVMTL_AIR_NVSC_GFX_NUM_INPUTS_SHIFT));
    CHECK_EQ(get32(bps.data + NVMTL_AIR_NVSC_OFF_GFX_PS_INPUT_CNTL_COUNT), 1u);
    CHECK_EQ(get32(bps.data + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ENA), 2u);
    CHECK_EQ(get32(bps.data + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ADDR), 2u);
    CHECK_EQ(get32(bps.data + NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_IN_CONTROL), 0x8001u);
    CHECK_EQ(get32(bps.data + NVMTL_AIR_NVSC_OFF_GFX_SPI_BARYC_CNTL), 0x20000u);
    CHECK_EQ(get32(bps.data + NVMTL_AIR_NVSC_OFF_GFX_SPI_SHADER_COL_FORMAT), 4u);
    CHECK_EQ(get32(bps.data + NVMTL_AIR_NVSC_OFF_GFX_CB_SHADER_MASK), 0xFu);

    nvmtl_air_render_pipeline_t *rp = NULL;
    char e[256]; e[0] = 0;
    CHECK_EQ(nvmtl_air_render_pipeline_create(bvs.data, bvs.len, bps.data, bps.len,
                                              &rp, e, sizeof e), NVMTL_AIR_RENDER_OK);
    CHECK(rp != NULL);
    nvmtl_air_render_pipeline_info_t rinfo;
    memset(&rinfo, 0, sizeof rinfo);
    CHECK_EQ(nvmtl_air_render_pipeline_info(rp, &rinfo), NVMTL_AIR_RENDER_OK);
    CHECK_STR(rinfo.vs.entry_name, "item327_vs_interp");
    CHECK_STR(rinfo.ps.entry_name, "item327_ps_interp");
    CHECK_EQ(rinfo.vs.num_outputs, 2u);
    CHECK_EQ(rinfo.vs.vs_param_exports, 1u);
    CHECK_EQ(rinfo.vs.vs_has_attr_ring, 1u);
    CHECK_EQ(rinfo.vs.attr_ring_sgpr_offset, 2u);
    CHECK_EQ(rinfo.ps.num_inputs, 1u);
    CHECK_EQ(rinfo.ps.spi_ps_input_cntl_count, 1u);
    CHECK_EQ(rinfo.has_vertex_buffer, 1u);
    CHECK_EQ(rinfo.vertex_buffer_binding, 1u);
    CHECK_EQ(rinfo.vertex_buffer_type_size, 32u);
    CHECK_EQ(rinfo.vertex_buffer_type_align, 16u);
    CHECK_EQ(rinfo.vs.isa_fnv1a64, fnv1a(cvs.graphics.isa, cvs.graphics.isa_bytes));
    CHECK_EQ(rinfo.ps.isa_fnv1a64, fnv1a(cps.graphics.isa, cps.graphics.isa_bytes));

    void *target = aligned_alloc_block(4096, 0x4000);
    void *vbuf = aligned_alloc_block(256, ITEM327_REF_BUFFER_BYTES);
    CHECK(target && vbuf);
    if (target && vbuf) {
        memset(target, 0x5A, 0x4000);
        uint8_t buf_a[ITEM327_REF_BUFFER_BYTES];
        item327_ref_put_vertex(buf_a, 0u, -0.75f, -0.5f, 0.25f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f);
        item327_ref_put_vertex(buf_a, 1u,  0.75f, -0.5f, 0.25f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f);
        item327_ref_put_vertex(buf_a, 2u,  0.0f,   0.75f, 0.25f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
        memcpy(vbuf, buf_a, sizeof buf_a);
        nvmtl_air_render_capture_t *c = NULL;
        CHECK_EQ(nvmtl_air_render_capture_create(&c, e, sizeof e), NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x10u,
                                                       (uint64_t)(uintptr_t)target, 0x4000u),
                 NVMTL_AIR_RENDER_OK);
        CHECK_EQ(nvmtl_air_render_capture_resource_add(c, 0x20u,
                                                       (uint64_t)(uintptr_t)vbuf,
                                                       ITEM327_REF_BUFFER_BYTES),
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
                                                      1u, 0x20u, 0u, ITEM327_REF_BUFFER_BYTES,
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
        CHECK_EQ(rec.vertex_required, ITEM327_REF_BUFFER_BYTES);
        CHECK_EQ(rec.vertex_offset, 0u);
        CHECK_EQ(rec.g1_draws_emitted, 1u);
        CHECK_EQ(rec.g1_emitted_attr_ring, 1u);
        CHECK_EQ(rec.g1_emitted_clear_quad, 0u);
        CHECK(rec.pm4_dwords > 0u);
        CHECK(pm4_has_gs_user_data_bda(&rec, (uint64_t)(uintptr_t)vbuf, 6u));
        uint32_t v0 = 0, v1 = 0, v2 = 0, v3 = 0;
        CHECK(pm4_gs_user_data_word(&rec, 6u, 2u, &v0));
        CHECK(pm4_gs_user_data_word(&rec, 6u, 3u, &v1));
        CHECK(pm4_gs_user_data_word(&rec, 6u, 4u, &v2));
        CHECK(pm4_gs_user_data_word(&rec, 6u, 5u, &v3));
        CHECK(v1 != 0u && v2 == NVMTL_AIR_RENDER_CAPTURE_ATTR_RING_BYTES);
        uint32_t val = 0;
        CHECK(pm4_find_reg_value(&rec, 0, NVMTL_R_0286C4_SPI_VS_OUT_CONFIG, &val));
        CHECK_EQ(val, 0u);
        CHECK(pm4_find_reg_value(&rec, 0, NVMTL_R_0286CC_SPI_PS_INPUT_ENA, &val));
        CHECK_EQ(val, 0x2u);
        CHECK(pm4_find_reg_value(&rec, 0, NVMTL_R_0286D0_SPI_PS_INPUT_ADDR, &val));
        CHECK_EQ(val, 0x2u);
        CHECK(pm4_find_reg_value(&rec, 0, NVMTL_R_0286D8_SPI_PS_IN_CONTROL, &val));
        CHECK_EQ(val, 0x8001u);
        CHECK(pm4_find_reg_value(&rec, 0, NVMTL_R_0286E0_SPI_BARYC_CNTL, &val));
        CHECK_EQ(val, 0x20000u);
        CHECK(pm4_find_reg_value(&rec, 0, 0x00028644u, &val));
        CHECK_EQ(val, 0u);
        const uint8_t *tgt = (const uint8_t *)target;
        int unchanged = 1;
        for (size_t i = 0; i < 0x4000u; i++) if (tgt[i] != 0x5A) { unchanged = 0; break; }
        CHECK(unchanged);
        int vb_unchanged = (memcmp(vbuf, buf_a, sizeof buf_a) == 0);
        CHECK(vb_unchanged);
        printf("EVIDENCE item327_interp vs_isa=%u vs_fnv=%016llx ps_isa=%u ps_fnv=%016llx "
               "vs_rsrc1=%08x vs_rsrc2=%08x vs_rsrc4=%08x ps_rsrc1=%08x ps_rsrc2=%08x "
               "vs_exports=%u attr_ring=%u attr_off=%u user_sgprs=%u binding=%u "
               "size=%u align=%u ps_inputs=%u ps_cntl_count=%u ps_cntl0=%u "
               "spi_vs_out_config=%u spi_ps_input_ena=%u spi_ps_input_addr=%u "
               "spi_ps_in_control=%u spi_baryc_cntl=%u col_fmt=%u cb_mask=%u "
               "scratch=%u pm4_dwords=%u vb_required=%llu clear_quad=%u "
               "target_unchanged=1 vb_unchanged=1 "
               "cpu_reference_only=1 gpu_pixels_not_proven=1\n",
               rinfo.vs.isa_bytes, (unsigned long long)rinfo.vs.isa_fnv1a64,
               rinfo.ps.isa_bytes, (unsigned long long)rinfo.ps.isa_fnv1a64,
               rinfo.vs.rsrc1, rinfo.vs.rsrc2, rinfo.vs.rsrc4,
               rinfo.ps.rsrc1, rinfo.ps.rsrc2,
               rinfo.vs.vs_param_exports, rinfo.vs.vs_has_attr_ring,
               rinfo.vs.attr_ring_sgpr_offset, rinfo.vs.user_sgprs,
               rinfo.vertex_buffer_binding, rinfo.vertex_buffer_type_size,
               rinfo.vertex_buffer_type_align, rinfo.ps.num_inputs,
               rinfo.ps.spi_ps_input_cntl_count, 0u,
               rinfo.vs.spi_vs_out_config, rinfo.ps.spi_ps_input_ena,
               rinfo.ps.spi_ps_input_addr, rinfo.ps.spi_ps_in_control,
               rinfo.ps.spi_baryc_cntl, rinfo.ps.spi_shader_col_format,
               rinfo.ps.cb_shader_mask, rinfo.vs.scratch_bytes_per_wave,
               rec.pm4_dwords, (unsigned long long)rec.vertex_required,
               rec.g1_emitted_clear_quad);
        nvmtl_air_render_capture_destroy(c);
    }
    /* Real Mesa negative identities/interface/unsupported semantics. */
    {
        nvmtl_air_strict_compile_result_t badcr;
        char d[PATH_MAX];
        case_dir(root, "real_wrong_stage", d, sizeof d);
        set_frontend_env(dylib);
        CHECK(nvmtl_air_strict_compile_expected(ps.data, ps.size,
                                                NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                                "item327_ps_interp", d, 0u, &badcr) !=
              NVMTL_AIR_GATEWAY_OK);
        nvmtl_air_strict_compile_result_free(&badcr);
        CHECK(nvmtl_air_strict_compile_expected(vs.data, vs.size,
                                                NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                                "wrong_entry", d, 0u, &badcr) !=
              NVMTL_AIR_GATEWAY_OK);
        nvmtl_air_strict_compile_result_free(&badcr);
        spec_t bad; item327_handles_t bh;
        make_item327_ps_interp_h(&bad, "item327_ps_interp", &bh);
        bad.md[bh.ps_s_center].str = "air.flat";
        fixture_t bfx; build_fixture(&bad, &bfx);
        set_frontend_env(dylib);
        CHECK(nvmtl_air_strict_compile_expected(bfx.data, bfx.size,
                                                NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                                "item327_ps_interp", d, 0u, &badcr) !=
              NVMTL_AIR_GATEWAY_OK);
        CHECK_EQ(g_forbidden_calls, 0);
        CHECK_EQ(g_dlopen_calls, 0);
        nvmtl_air_strict_compile_result_free(&badcr);
        /* Interface mismatch with the real interp VS + synthetic legacy PS. */
        nvsc_fixture_t legacy_ps;
        make_synth_nvsc(&legacy_ps, NVMTL_AIR_NVSC_STAGE_FRAGMENT, 0, 0u, "ps");
        nvmtl_air_render_pipeline_t *mp = NULL;
        char me[200];
        CHECK(nvmtl_air_render_pipeline_create(bvs.data, bvs.len, legacy_ps.data,
                                               legacy_ps.len, &mp, me, sizeof me) ==
              NVMTL_AIR_RENDER_ERR_PIPELINE_INTERFACE);
        CHECK(mp == NULL);
    }
    free(vbuf); free(target);
    nvmtl_air_render_pipeline_destroy(rp);
    nvmtl_air_strict_compile_result_free(&cvs);
    nvmtl_air_strict_compile_result_free(&cps);
    nvmtl_air_nir_loader_reset();
    (void)root;
}
#endif /* !ITEM327_NO_FRONTEND */

int main(int argc, char **argv)
{
    const char *root = argc > 1 ? argv[1] : "/tmp/item327-root";
    const char *dylib = argc > 2 ? argv[2] : NULL;
    (void)root;
    test_reference_and_decode();
    test_unsupported_semantics();
    test_gateway_cache(root);
    test_synth_capture();
    test_synth_pipeline_mismatch_negatives();
    test_synth_capture_negatives();
#ifndef ITEM327_NO_FRONTEND
    if (!dylib || !dylib[0]) {
        printf("test_item327_air_render_capture: SKIP real Mesa frontend compile "
               "(no built libnullarc_air_nir.dylib passed; hermetic tests still ran; "
               "CPU barycentric reference only, no GPU pixels)\n");
    } else {
        test_real_mesa(root, dylib);
    }
#else
    (void)dylib;
#endif
    if (g_failures) {
        fprintf(stderr, "test_item327_air_render_capture: %d failure(s) in %d checks\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_item327_air_render_capture: OK (%d checks; strictly CPU-only, "
           "hand-authored bitcode fixtures; CPU barycentric reference cannot prove GPU pixels)\n",
           g_checks);
    return 0;
}
