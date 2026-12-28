/*
 * NullArc - Item 390 independent read-only bounded AIR descriptor parser
 * tests (hand-authored bitcode fixtures only; no real sample data/SHA/path).
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Exercises the typed descriptor parser:
 *   - legal synthetic two-input generated/position 9-operand descriptors,
 *     5-operand RT0 output and parameter-1 return;
 *   - legal Item 327 VS buffer/vertex_id/vertex outputs;
 *   - read-only behaviour, exact presence masks and typed roles;
 *   - input swap, wrong index type, duplicate/missing fields, interpolation
 *     variants, mask changes, out-of-range references, truncation, return
 *     substitution and failure-not-published (result fully zeroed).
 */
#include "item327_air_fixture.h"
#include "nvmtl_air_decode.h"
#include "nvmtl_air_gateway.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int32_t add_i32_const(spec_t *s, item327_handles_t *h, int64_t v)
{
    mconst_int(s, (uint32_t)h->t_i32, v);
    const uint32_t vid = (uint32_t)s->nmconst;
    return md_val(s, (uint32_t)h->t_i32, vid);
}

static void normalize_md_order(spec_t *s)
{
    md_t tmp[MAX_MD];
    int map[MAX_MD];
    int nnew = 0;
    for (int pass = 0; pass < 3; pass++) {
        for (int i = 0; i < s->nmd; i++) {
            const uint8_t k = s->md[i].kind;
            const int want = (pass == 0) ? (k == MDK_STR)
                           : (pass == 1) ? (k != MDK_STR && k != MDK_NAME && k != MDK_NAMED)
                           : (k == MDK_NAME || k == MDK_NAMED);
            if (!want) continue;
            map[i] = nnew;
            tmp[nnew++] = s->md[i];
        }
    }
    for (int j = 0; j < nnew; j++) {
        if (tmp[j].kind == MDK_NODE) {
            for (uint32_t k = 0; k < tmp[j].nops; k++)
                if (tmp[j].ops[k] >= 0) tmp[j].ops[k] = map[tmp[j].ops[k]];
        } else if (tmp[j].kind == MDK_NAMED) {
            tmp[j].ops[0] = map[tmp[j].ops[0]];
        }
    }
    memcpy(s->md, tmp, sizeof tmp);
    s->nmd = nnew;
}

static void add_position_desc(spec_t *s, item327_handles_t *h,
                              uint32_t arg_idx_md, uint32_t *m_pos)
{
    const uint32_t s_pos = (uint32_t)md_str(s, "air.position");
    const uint32_t s_center = (uint32_t)md_str(s, "air.center");
    const uint32_t s_nopersp = (uint32_t)md_str(s, "air.no_perspective");
    const uint32_t s_argname = (uint32_t)md_str(s, "air.arg_name");
    const uint32_t s_posn = (uint32_t)md_str(s, "pos");
    const uint32_t s_unused = (uint32_t)md_str(s, "air.arg_unused");
    const int32_t ops[9] = {
        (int32_t)arg_idx_md, (int32_t)s_pos, (int32_t)s_center,
        (int32_t)s_nopersp, (int32_t)h->s_tk, (int32_t)h->s_f4,
        (int32_t)s_argname, (int32_t)s_posn, (int32_t)s_unused
    };
    *m_pos = (uint32_t)md_node(s, ops, 9u);
}

static void add_generated_frag_desc(spec_t *s, item327_handles_t *h,
                                    uint32_t arg_idx_md, uint32_t *m_frag)
{
    const uint32_t s_gen = (uint32_t)md_str(s, "generated(5colorDv4_f)");
    int32_t ops[9] = {
        (int32_t)arg_idx_md, (int32_t)h->ps_s_fi, (int32_t)s_gen,
        (int32_t)h->ps_s_center, (int32_t)h->ps_s_persp,
        (int32_t)h->s_tk, (int32_t)h->s_f4, (int32_t)h->s_an,
        (int32_t)h->ps_s_col
    };
    *m_frag = (uint32_t)md_node(s, ops, 9u);
}

/* Build the synthetic two-input fragment shape: 9-operand position builtin
 * + 9-operand generated fragment input + 5-operand RT0 + return parameter 1. */
static void make_two_input_shape(spec_t *s, item327_handles_t *h,
                                 int add_extra_consts)
{
    make_item327_ps_interp_h(s, "item390_two_input", h);
    uint32_t m_pos = 0u, m_frag = 0u;
    const int32_t m_one = add_i32_const(s, h, 1);
    if (add_extra_consts) {
        (void)add_i32_const(s, h, 2);
        (void)add_i32_const(s, h, 16);
    }
    add_position_desc(s, h, h->ps_m_v0, &m_pos);
    add_generated_frag_desc(s, h, (uint32_t)m_one, &m_frag);
    s->md[h->ps_m_inputs].nops = 2u;
    s->md[h->ps_m_inputs].ops[0] = (int32_t)m_pos;
    s->md[h->ps_m_inputs].ops[1] = (int32_t)m_frag;
    s->md[h->ps_m_leaf].nops = 5u;
    s->md[h->ps_m_leaf].ops[4] = s->md[h->ps_m_leaf].ops[3];
    s->md[h->ps_m_leaf].ops[3] = s->md[h->ps_m_leaf].ops[2];
    s->md[h->ps_m_leaf].ops[2] = (int32_t)h->ps_m_v0;
    s->types[h->t_func].nparams = 2u;
    s->types[h->t_func].params[0] = (uint32_t)h->t_vec;
    s->types[h->t_func].params[1] = (uint32_t)h->t_vec;
    s->ret_rel = 1u; /* return parameter 1 */
}

static int decode_fixture(spec_t *s, fixture_t *fx, uint32_t flags,
                          nvmtl_air_sem_module_t *mod)
{
    normalize_md_order(s);
    build_fixture(s, fx);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    memset(mod, 0, sizeof *mod);
    return nvmtl_air_decode_semantic_ex(fx->data, fx->size, flags, &info, mod, &err);
}

static int result_all_zero(const nvmtl_air_descriptor_module_t *r)
{
    const unsigned char *p = (const unsigned char *)r;
    for (size_t i = 0; i < sizeof *r; i++)
        if (p[i] != 0u) return 0;
    return 1;
}

static void expect_parse_fail(const nvmtl_air_sem_module_t *mod,
                              const char *label, int want_rc)
{
    nvmtl_air_descriptor_module_t r;
    memset(&r, 0xA5, sizeof r);
    const int rc = nvmtl_air_decode_descriptor_parse(mod, &r);
    CHECK(rc < 0);
    CHECK_EQ(rc, want_rc);
    CHECK(result_all_zero(&r));
    if (rc >= 0 || result_all_zero(&r) == 0)
        fprintf(stderr, "  fail case %s rc=%d\n", label, rc);
}

static int find_md_value_const(const nvmtl_air_sem_module_t *m, int64_t want,
                               int32_t *md_out, uint32_t *cidx_out)
{
    for (uint32_t i = 0; i < m->md_count; i++) {
        const nvmtl_air_sem_md_t *n = &m->metadata[i];
        if (n->kind != NVMTL_AIR_SEM_MD_VALUE ||
            n->value_id >= m->value_count) continue;
        const nvmtl_air_sem_value_t *v = &m->values[n->value_id];
        if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
            v->index >= m->const_count) continue;
        const nvmtl_air_sem_const_t *c = &m->constants[v->index];
        if (c->kind == NVMTL_AIR_SEM_CONST_INTEGER &&
            c->signed_value == want) {
            if (md_out) *md_out = (int32_t)i;
            if (cidx_out) *cidx_out = v->index;
            return 1;
        }
    }
    return 0;
}

static void test_two_input_parse(void)
{
    spec_t s;
    item327_handles_t h;
    fixture_t fx;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    CHECK(mod != NULL);
    if (!mod) return;
    make_two_input_shape(&s, &h, 0);
    const int rc = decode_fixture(&s, &fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, mod);
    CHECK_EQ(rc, 0);
    if (rc != 0) { free(mod); return; }

    nvmtl_air_sem_module_t *copy = (nvmtl_air_sem_module_t *)malloc(sizeof *copy);
    CHECK(copy != NULL);
    if (copy) memcpy(copy, mod, sizeof *mod);

    nvmtl_air_descriptor_module_t r;
    memset(&r, 0xA5, sizeof r);
    const int prc = nvmtl_air_decode_descriptor_parse(mod, &r);
    CHECK_EQ(prc, 0);
    CHECK_STR(nvmtl_air_decode_descriptor_status_str(prc), "ok");
    if (prc == 0) {
        CHECK_EQ(r.stage, NVMTL_AIR_SEM_STAGE_FRAGMENT);
        CHECK_STR(r.entry_name, "air.fragment");
        CHECK_EQ(r.input_count, 2u);
        CHECK_EQ(r.output_count, 1u);
        CHECK_EQ(r.data_count, 0u);

        const nvmtl_air_descriptor_input_t *p = &r.inputs[0];
        CHECK_EQ(p->role, NVMTL_AIR_DESCRIPTOR_INPUT_BUILTIN_POSITION);
        CHECK_EQ(p->param_index, 0u);
        CHECK_EQ(p->slot, 0u);
        CHECK_EQ(p->is_builtin, 1u);
        CHECK_STR(p->semantic, "air.position");
        CHECK_STR(p->builtin, "air.position");
        CHECK_EQ(p->has_generated_name, 0u);
        CHECK_EQ(p->interpolation, NVMTL_AIR_DESCRIPTOR_INTERP_CENTER);
        CHECK_EQ(p->perspective, NVMTL_AIR_DESCRIPTOR_PERSP_NO_PERSPECTIVE);
        CHECK_STR(p->type_name, "float4");
        CHECK_STR(p->arg_name, "pos");
        CHECK_EQ(p->unused, 1u);
        CHECK_EQ(p->field_mask,
                 NVMTL_AIR_DESCRIPTOR_FIELD_INDEX |
                 NVMTL_AIR_DESCRIPTOR_FIELD_SLOT |
                 NVMTL_AIR_DESCRIPTOR_FIELD_SEMANTIC |
                 NVMTL_AIR_DESCRIPTOR_FIELD_BUILTIN |
                 NVMTL_AIR_DESCRIPTOR_FIELD_INTERPOLATION |
                 NVMTL_AIR_DESCRIPTOR_FIELD_PERSPECTIVE |
                 NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_NAME |
                 NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_ID |
                 NVMTL_AIR_DESCRIPTOR_FIELD_ARG_NAME |
                 NVMTL_AIR_DESCRIPTOR_FIELD_UNUSED);

        const nvmtl_air_descriptor_input_t *f = &r.inputs[1];
        CHECK_EQ(f->role, NVMTL_AIR_DESCRIPTOR_INPUT_FRAGMENT);
        CHECK_EQ(f->param_index, 1u);
        CHECK_EQ(f->is_builtin, 0u);
        CHECK_STR(f->semantic, "air.fragment_input");
        CHECK_EQ(f->has_generated_name, 1u);
        CHECK_STR(f->generated_name, "generated(5colorDv4_f)");
        CHECK_EQ(f->interpolation, NVMTL_AIR_DESCRIPTOR_INTERP_CENTER);
        CHECK_EQ(f->perspective, NVMTL_AIR_DESCRIPTOR_PERSP_PERSPECTIVE);
        CHECK_STR(f->type_name, "float4");
        CHECK_STR(f->arg_name, "color");
        CHECK_EQ(f->unused, 0u);
        CHECK_EQ(f->field_mask,
                 NVMTL_AIR_DESCRIPTOR_FIELD_INDEX |
                 NVMTL_AIR_DESCRIPTOR_FIELD_SLOT |
                 NVMTL_AIR_DESCRIPTOR_FIELD_SEMANTIC |
                 NVMTL_AIR_DESCRIPTOR_FIELD_GENERATED |
                 NVMTL_AIR_DESCRIPTOR_FIELD_INTERPOLATION |
                 NVMTL_AIR_DESCRIPTOR_FIELD_PERSPECTIVE |
                 NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_NAME |
                 NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_ID |
                 NVMTL_AIR_DESCRIPTOR_FIELD_ARG_NAME);
        CHECK_EQ(p->type_id, f->type_id);
        CHECK(f->type_id < mod->type_count);
        CHECK_EQ(mod->types[f->type_id].kind, NVMTL_AIR_SEM_TYPE_VECTOR);
        CHECK_EQ(mod->types[f->type_id].elem_count, 4u);

        const nvmtl_air_descriptor_output_t *o = &r.outputs[0];
        CHECK_EQ(o->role, NVMTL_AIR_DESCRIPTOR_OUTPUT_RENDER_TARGET);
        CHECK_EQ(o->slot, 0u);
        CHECK_EQ(o->render_target_index, 0u);
        CHECK_EQ(o->has_aux_index, 1u);
        CHECK_EQ(o->aux_index, 0u);
        CHECK_STR(o->semantic, "air.render_target");
        CHECK_STR(o->type_name, "float4");
        CHECK_EQ(o->has_arg_name, 0u);
        CHECK_EQ(o->field_mask,
                 NVMTL_AIR_DESCRIPTOR_FIELD_INDEX |
                 NVMTL_AIR_DESCRIPTOR_FIELD_SLOT |
                 NVMTL_AIR_DESCRIPTOR_FIELD_SEMANTIC |
                 NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_NAME |
                 NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_ID |
                 NVMTL_AIR_DESCRIPTOR_FIELD_AUX_INDEX);

        const nvmtl_air_sem_function_t *fn = &mod->functions[0];
        CHECK_EQ(r.return_kind, NVMTL_AIR_DESCRIPTOR_RETURN_ARGUMENT);
        CHECK_EQ(r.return_param_index, 1u);
        CHECK_EQ(r.return_value_id, fn->value_base + 1u);
        CHECK_EQ(r.return_type_id, fn->ret_type);
        CHECK_EQ(r.return_param_type_id, fn->param_types[1]);
        CHECK(r.field_mask & NVMTL_AIR_DESCRIPTOR_FIELD_RETURN);
    }

    if (copy) {
        CHECK(memcmp(copy, mod, sizeof *mod) == 0); /* read-only */
        free(copy);
    }

    /* Failure cases are rejected with a zeroed result. */
    nvmtl_air_descriptor_module_t bad;
    memset(&bad, 0xA5, sizeof bad);
    CHECK_EQ(nvmtl_air_decode_descriptor_parse(NULL, &bad),
             NVMTL_AIR_DESCRIPTOR_ERR_ARGUMENT);
    CHECK(result_all_zero(&bad));
    CHECK_EQ(nvmtl_air_decode_descriptor_parse(mod, NULL),
             NVMTL_AIR_DESCRIPTOR_ERR_ARGUMENT);

    /* Input swap: inputs[] order vs operand-0 slot evidence mismatch. */
    {
        nvmtl_air_sem_module_t *m = (nvmtl_air_sem_module_t *)malloc(sizeof *m);
        CHECK(m != NULL);
        if (m) {
            memcpy(m, mod, sizeof *m);
            nvmtl_air_sem_md_t *inp = &m->metadata[m->air_inputs_node];
            int32_t t = inp->operands[0];
            inp->operands[0] = inp->operands[1];
            inp->operands[1] = t;
            expect_parse_fail(m, "input_swap", NVMTL_AIR_DESCRIPTOR_ERR_SLOT);
            free(m);
        }
    }
    /* Wrong index type: operand 0 points at a string metadata node. */
    {
        nvmtl_air_sem_module_t *m = (nvmtl_air_sem_module_t *)malloc(sizeof *m);
        if (m) {
            memcpy(m, mod, sizeof *m);
            nvmtl_air_sem_md_t *inp = &m->metadata[m->air_inputs_node];
            const int32_t desc = inp->operands[0];
            nvmtl_air_sem_md_t *d = &m->metadata[(uint32_t)desc];
            d->operands[0] = d->operands[5]; /* "float4" string, not i32 value */
            expect_parse_fail(m, "wrong_index_type",
                              NVMTL_AIR_DESCRIPTOR_ERR_TYPE);
            free(m);
        }
    }
    /* Duplicate field key (second air.arg_type_name). */
    {
        nvmtl_air_sem_module_t *m = (nvmtl_air_sem_module_t *)malloc(sizeof *m);
        if (m) {
            memcpy(m, mod, sizeof *m);
            nvmtl_air_sem_md_t *inp = &m->metadata[m->air_inputs_node];
            const int32_t desc = inp->operands[0];
            nvmtl_air_sem_md_t *d = &m->metadata[(uint32_t)desc];
            d->operands[7] = d->operands[4];
            expect_parse_fail(m, "duplicate_field",
                              NVMTL_AIR_DESCRIPTOR_ERR_DUPLICATE);
            free(m);
        }
    }
    /* Duplicate air.arg_unused marker. */
    {
        nvmtl_air_sem_module_t *m = (nvmtl_air_sem_module_t *)malloc(sizeof *m);
        if (m) {
            memcpy(m, mod, sizeof *m);
            nvmtl_air_sem_md_t *inp = &m->metadata[m->air_inputs_node];
            const int32_t desc = inp->operands[0];
            nvmtl_air_sem_md_t *d = &m->metadata[(uint32_t)desc];
            d->operands[7] = d->operands[8];
            expect_parse_fail(m, "duplicate_unused",
                              NVMTL_AIR_DESCRIPTOR_ERR_DUPLICATE);
            free(m);
        }
    }
    /* Missing field key (type key slot replaced by the type value string). */
    {
        nvmtl_air_sem_module_t *m = (nvmtl_air_sem_module_t *)malloc(sizeof *m);
        if (m) {
            memcpy(m, mod, sizeof *m);
            nvmtl_air_sem_md_t *inp = &m->metadata[m->air_inputs_node];
            const int32_t desc = inp->operands[0];
            nvmtl_air_sem_md_t *d = &m->metadata[(uint32_t)desc];
            d->operands[4] = d->operands[5];
            expect_parse_fail(m, "missing_field",
                              NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT);
            free(m);
        }
    }
    /* Out-of-range metadata reference. */
    {
        nvmtl_air_sem_module_t *m = (nvmtl_air_sem_module_t *)malloc(sizeof *m);
        if (m) {
            memcpy(m, mod, sizeof *m);
            nvmtl_air_sem_md_t *inp = &m->metadata[m->air_inputs_node];
            const int32_t desc = inp->operands[0];
            nvmtl_air_sem_md_t *d = &m->metadata[(uint32_t)desc];
            d->operands[0] = (int32_t)m->md_count + 7;
            expect_parse_fail(m, "out_of_range_ref",
                              NVMTL_AIR_DESCRIPTOR_ERR_RANGE);
            free(m);
        }
    }
    /* Parameter index out of range (value 1 mutated to 5). */
    {
        nvmtl_air_sem_module_t *m = (nvmtl_air_sem_module_t *)malloc(sizeof *m);
        if (m) {
            memcpy(m, mod, sizeof *m);
            int32_t mdv = -1; uint32_t cidx = 0;
            if (find_md_value_const(m, 1, &mdv, &cidx)) {
                nvmtl_air_sem_const_t *c = &m->constants[cidx];
                c->signed_value = 5;
                c->bits = 5;
                expect_parse_fail(m, "param_index_range",
                                  NVMTL_AIR_DESCRIPTOR_ERR_RANGE);
            } else {
                CHECK(0);
            }
            free(m);
        }
    }
    /* Truncated generated descriptor (9 -> 8 operands). */
    {
        nvmtl_air_sem_module_t *m = (nvmtl_air_sem_module_t *)malloc(sizeof *m);
        if (m) {
            memcpy(m, mod, sizeof *m);
            nvmtl_air_sem_md_t *inp = &m->metadata[m->air_inputs_node];
            const int32_t desc = inp->operands[1];
            nvmtl_air_sem_md_t *d = &m->metadata[(uint32_t)desc];
            d->operand_count = 8u;
            expect_parse_fail(m, "truncated_desc",
                              NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT);
            free(m);
        }
    }
    /* Truncated position descriptor (below minimum operands). */
    {
        nvmtl_air_sem_module_t *m = (nvmtl_air_sem_module_t *)malloc(sizeof *m);
        if (m) {
            memcpy(m, mod, sizeof *m);
            nvmtl_air_sem_md_t *inp = &m->metadata[m->air_inputs_node];
            const int32_t desc = inp->operands[0];
            nvmtl_air_sem_md_t *d = &m->metadata[(uint32_t)desc];
            d->operand_count = 2u;
            expect_parse_fail(m, "truncated_pos",
                              NVMTL_AIR_DESCRIPTOR_ERR_TRUNCATED);
            free(m);
        }
    }
    /* 8-operand position variant is legal and loses the unused mask bit. */
    {
        nvmtl_air_sem_module_t *m = (nvmtl_air_sem_module_t *)malloc(sizeof *m);
        if (m) {
            memcpy(m, mod, sizeof *m);
            nvmtl_air_sem_md_t *inp = &m->metadata[m->air_inputs_node];
            const int32_t desc = inp->operands[0];
            nvmtl_air_sem_md_t *d = &m->metadata[(uint32_t)desc];
            d->operand_count = 8u;
            nvmtl_air_descriptor_module_t r8;
            CHECK_EQ(nvmtl_air_decode_descriptor_parse(m, &r8), 0);
            CHECK_EQ(r8.inputs[0].unused, 0u);
            CHECK(!(r8.inputs[0].field_mask & NVMTL_AIR_DESCRIPTOR_FIELD_UNUSED));
            CHECK(r8.inputs[0].field_mask & NVMTL_AIR_DESCRIPTOR_FIELD_INTERPOLATION);
            free(m);
        }
    }

    free(mod);
}

static void test_interpolation_variants(void)
{
    const char *values[] = { "air.centroid", "air.flat", "air.sample" };
    const uint32_t want[] = { NVMTL_AIR_DESCRIPTOR_INTERP_CENTROID,
                              NVMTL_AIR_DESCRIPTOR_INTERP_FLAT,
                              NVMTL_AIR_DESCRIPTOR_INTERP_SAMPLE };
    for (unsigned vi = 0; vi < 3u; vi++) {
        spec_t s;
        item327_handles_t h;
        fixture_t fx;
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
        if (!mod) { CHECK(0); continue; }
        make_two_input_shape(&s, &h, 0);
        /* h.ps_s_center string index: mutate spec string value before build. */
        s.md[h.ps_s_center].str = values[vi];
        const int rc = decode_fixture(&s, &fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, mod);
        CHECK_EQ(rc, 0);
        if (rc == 0) {
            nvmtl_air_descriptor_module_t r;
            CHECK_EQ(nvmtl_air_decode_descriptor_parse(mod, &r), 0);
            CHECK_EQ(r.inputs[1].interpolation, want[vi]);
            CHECK_EQ(r.inputs[1].perspective, NVMTL_AIR_DESCRIPTOR_PERSP_PERSPECTIVE);
            CHECK_EQ(r.inputs[0].perspective, NVMTL_AIR_DESCRIPTOR_PERSP_NO_PERSPECTIVE);
        }
        free(mod);
    }
    /* Unknown interpolation token is rejected. */
    {
        spec_t s;
        item327_handles_t h;
        fixture_t fx;
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
        if (mod) {
            make_two_input_shape(&s, &h, 0);
            s.md[h.ps_s_center].str = "air.not_a_mode";
            const int rc = decode_fixture(&s, &fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, mod);
            CHECK_EQ(rc, 0);
            if (rc == 0)
                expect_parse_fail(mod, "interp_unknown",
                                  NVMTL_AIR_DESCRIPTOR_ERR_UNSUPPORTED);
            free(mod);
        }
    }
    /* Duplicate interpolation token. */
    {
        spec_t s;
        item327_handles_t h;
        fixture_t fx;
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
        if (mod) {
            make_two_input_shape(&s, &h, 0);
            const int rc = decode_fixture(&s, &fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, mod);
            CHECK_EQ(rc, 0);
            if (rc == 0) {
                nvmtl_air_sem_module_t *m =
                    (nvmtl_air_sem_module_t *)malloc(sizeof *m);
                if (m) {
                    memcpy(m, mod, sizeof *m);
                    nvmtl_air_sem_md_t *inp = &m->metadata[m->air_inputs_node];
                    nvmtl_air_sem_md_t *d = &m->metadata[(uint32_t)inp->operands[1]];
                    d->operands[4] = d->operands[3]; /* two "air.center" tokens */
                    expect_parse_fail(m, "interp_duplicate",
                                      NVMTL_AIR_DESCRIPTOR_ERR_DUPLICATE);
                    free(m);
                }
            }
            free(mod);
        }
    }
}

static void test_return_and_rt_range(void)
{
    spec_t s;
    item327_handles_t h;
    fixture_t fx;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (!mod) { CHECK(0); return; }
    make_two_input_shape(&s, &h, 1);
    s.ret_rel = 2u; /* return parameter 0, not 1 */
    const int rc = decode_fixture(&s, &fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, mod);
    CHECK_EQ(rc, 0);
    if (rc == 0) {
        nvmtl_air_descriptor_module_t r;
        CHECK_EQ(nvmtl_air_decode_descriptor_parse(mod, &r), 0);
        CHECK_EQ(r.return_kind, NVMTL_AIR_DESCRIPTOR_RETURN_ARGUMENT);
        CHECK_EQ(r.return_param_index, 0u);
        CHECK_EQ(r.return_value_id, mod->functions[0].value_base);
    }
    free(mod);

    mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (!mod) { CHECK(0); return; }
    make_two_input_shape(&s, &h, 1);
    const int rc2 = decode_fixture(&s, &fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, mod);
    CHECK_EQ(rc2, 0);
    if (rc2 == 0) {
        nvmtl_air_sem_module_t *m = (nvmtl_air_sem_module_t *)malloc(sizeof *m);
        if (m) {
            memcpy(m, mod, sizeof *m);
            int32_t md16 = -1;
            CHECK(find_md_value_const(m, 16, &md16, NULL));
            nvmtl_air_sem_md_t *outp = &m->metadata[m->air_outputs_node];
            nvmtl_air_sem_md_t *d = &m->metadata[(uint32_t)outp->operands[0]];
            d->operands[1] = md16; /* RT index 16 > 7 */
            expect_parse_fail(m, "rt_range",
                              NVMTL_AIR_DESCRIPTOR_ERR_RANGE);
            free(m);
        }
        /* Auxiliary index out of range. */
        m = (nvmtl_air_sem_module_t *)malloc(sizeof *m);
        if (m) {
            memcpy(m, mod, sizeof *m);
            int32_t md16 = -1;
            CHECK(find_md_value_const(m, 16, &md16, NULL));
            nvmtl_air_sem_md_t *outp = &m->metadata[m->air_outputs_node];
            nvmtl_air_sem_md_t *d = &m->metadata[(uint32_t)outp->operands[0]];
            d->operands[2] = md16; /* aux index 16 > 7 */
            expect_parse_fail(m, "aux_range",
                              NVMTL_AIR_DESCRIPTOR_ERR_RANGE);
            free(m);
        }
    }
    free(mod);
}

static void test_legal_vs_shape(void)
{
    spec_t s;
    item327_handles_t h;
    fixture_t fx;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (!mod) { CHECK(0); return; }
    make_item327_vs_interp_h(&s, "item390_vs_shape", &h);
    const int rc = decode_fixture(&s, &fx,
                                  NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                                  NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO, mod);
    CHECK_EQ(rc, 0);
    if (rc == 0) {
        nvmtl_air_descriptor_module_t r;
        CHECK_EQ(nvmtl_air_decode_descriptor_parse(mod, &r), 0);
        CHECK_EQ(r.stage, NVMTL_AIR_SEM_STAGE_VERTEX);
        CHECK_EQ(r.input_count, 2u);
        CHECK_EQ(r.output_count, 2u);
        CHECK_EQ(r.inputs[0].role, NVMTL_AIR_DESCRIPTOR_INPUT_BUFFER);
        CHECK_EQ(r.inputs[0].param_index, 0u);
        CHECK_EQ(r.inputs[0].location_index, 1u); /* vector descriptor uses loc? */
        CHECK_EQ(r.inputs[0].location_count, 1u);
        CHECK_EQ(r.inputs[0].access, NVMTL_AIR_SEM_ACCESS_READ);
        CHECK_EQ(r.inputs[0].address_space, 1u);
        CHECK_EQ(r.inputs[0].type_size, 32u);
        CHECK_EQ(r.inputs[0].type_align, 16u);
        CHECK_STR(r.inputs[0].type_name, "float4x2");
        CHECK_STR(r.inputs[0].arg_name, "vb");
        CHECK_EQ(r.inputs[1].role, NVMTL_AIR_DESCRIPTOR_INPUT_VERTEX_ID);
        CHECK_STR(r.inputs[1].semantic, "air.vertex_id");
        CHECK_STR(r.inputs[1].type_name, "uint");
        CHECK_STR(r.inputs[1].arg_name, "vid");
        CHECK_EQ(r.outputs[0].role, NVMTL_AIR_DESCRIPTOR_OUTPUT_VERTEX_POSITION);
        CHECK_STR(r.outputs[0].semantic, "air.position");
        CHECK_STR(r.outputs[0].type_name, "float4");
        CHECK_EQ(r.outputs[1].role, NVMTL_AIR_DESCRIPTOR_OUTPUT_VERTEX_OUTPUT);
        CHECK_STR(r.outputs[1].semantic, "air.vertex_output");
        CHECK_STR(r.outputs[1].arg_name, "color");
        CHECK_EQ(r.return_kind, NVMTL_AIR_DESCRIPTOR_RETURN_INSTRUCTION);
        CHECK_EQ(r.inputs[0].field_mask & NVMTL_AIR_DESCRIPTOR_FIELD_ACCESS,
                 NVMTL_AIR_DESCRIPTOR_FIELD_ACCESS);
        CHECK_EQ(r.inputs[0].field_mask & NVMTL_AIR_DESCRIPTOR_FIELD_SIZE_ALIGN,
                 NVMTL_AIR_DESCRIPTOR_FIELD_SIZE_ALIGN);
    }
    free(mod);
}

static void test_gateway_rejection_no_publish(const char *cache_dir)
{
    if (!cache_dir || !cache_dir[0]) return;
    spec_t s;
    item327_handles_t h;
    fixture_t fx;
    make_two_input_shape(&s, &h, 0);
    normalize_md_order(&s);
    build_fixture(&s, &fx);
    nvmtl_air_gateway_result_t r;
    nvmtl_air_gateway_diag_t d;
    memset(&r, 0x5A, sizeof r);
    memset(&d, 0, sizeof d);
    const int rc = nullarc_air_gateway_bytes_to_text(
        fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item390_two_input",
        cache_dir, 0u, &r, &d);
    CHECK(rc != NVMTL_AIR_GATEWAY_OK);
    CHECK(rc == NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ((int)d.guard_reason, (int)NVMTL_AIR_GATEWAY_GUARD_RETURN);
    CHECK_EQ(d.decode_status, 0);
    CHECK(r.text == NULL);
    CHECK_EQ(r.text_len, 0u);
    nullarc_air_gateway_free(&r);
    DIR *dir = opendir(cache_dir);
    CHECK(dir != NULL);
    int entries = 0;
    if (dir) {
        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            if (strcmp(de->d_name, ".") != 0 && strcmp(de->d_name, "..") != 0)
                entries++;
        }
        closedir(dir);
    }
    CHECK_EQ(entries, 0); /* rejected sample-shaped graph publishes nothing */
}

int main(int argc, char **argv)
{
    g_checks = 0;
    g_failures = 0;
    test_two_input_parse();
    test_interpolation_variants();
    test_return_and_rt_range();
    test_legal_vs_shape();
    if (argc > 1) test_gateway_rejection_no_publish(argv[1]);
    if (g_failures) {
        fprintf(stderr, "test_item390_air_descriptor: %d failure(s) across %d checks\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_item390_air_descriptor: OK (%d checks; legal 9-op position/generated "
           "descriptors, 5-op RT0, param-1 return, typed roles/masks, input swap, "
           "wrong index type, duplicate/missing fields, interpolation, out-of-range, "
           "truncation and zeroed failure results)\n", g_checks);
    return 0;
}
