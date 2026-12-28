/*
 * NullArc - Item 393 offline read-only bounded descriptor audit tests
 * (hand-authored bitcode fixtures only; no real sample data/SHA/path).
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Exercises the Item 393 validator layered on the Item 390 descriptor parser:
 *   - legal proven 4-operand RT0 fragment shape (structural + execution OK);
 *   - legal 5-operand sample-shaped descriptor (structural OK, execution
 *     denied: secondary i32 role unproven, not inferred from zero/position);
 *   - non-zero secondary i32 (structural OK, execution denied, value tracked);
 *   - swapped i32 roles / output binding mismatch;
 *   - wrong type, duplicate binding, illegal reference, truncated descriptor
 *     and truncated AIR;
 *   - read-only module guarantee and zeroed failure results.
 */
#include "item327_air_fixture.h"
#include "nvmtl_air_decode.h"
#include "nvmtl_air_gateway.h"
#include "item393_validator.h"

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

/* Sample-shaped synthetic graph: 2 inputs, 5-operand RT0 with secondary i32,
 * return parameter 1.  Returns the metadata index of the i32 "1" constant. */
static uint32_t make_five_op_shape(spec_t *s, item327_handles_t *h)
{
    make_item327_ps_interp_h(s, "item393_five_op", h);
    uint32_t m_pos = 0u, m_frag = 0u;
    const int32_t m_one = add_i32_const(s, h, 1);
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
    return (uint32_t)m_one;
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

static int rt_desc_operand_set(nvmtl_air_sem_module_t *m, uint32_t op_index,
                               int32_t value)
{
    if (m->air_outputs_node >= m->md_count) return 0;
    nvmtl_air_sem_md_t *outp = &m->metadata[m->air_outputs_node];
    if (outp->kind != NVMTL_AIR_SEM_MD_NODE || outp->operand_count < 1u) return 0;
    const int32_t dmd = outp->operands[0];
    if (dmd < 0 || (uint32_t)dmd >= m->md_count) return 0;
    nvmtl_air_sem_md_t *d = &m->metadata[(uint32_t)dmd];
    if (d->kind != NVMTL_AIR_SEM_MD_NODE || d->operand_count > 16u) return 0;
    if (op_index >= d->operand_count) return 0;
    d->operands[op_index] = value;
    return 1;
}

static int find_string_md(const nvmtl_air_sem_module_t *m)
{
    for (uint32_t i = 0; i < m->md_count; i++) {
        if (m->metadata[i].kind != NVMTL_AIR_SEM_MD_STRING) continue;
        const char *s = m->metadata[i].string;
        /* Pick a plain type-name string (not an air.* semantic key and not
         * generated(...), which would trigger a duplicate/unsupported token
         * before the wrong-type check). */
        if (strcmp(s, "float4") == 0 || strcmp(s, "color") == 0) return (int)i;
    }
    return -1;
}

static int find_md_value_const(const nvmtl_air_sem_module_t *m, int64_t want,
                               int32_t *md_out)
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
            return 1;
        }
    }
    return 0;
}

static int find_value_md(const nvmtl_air_sem_module_t *m, uint32_t kind)
{
    for (uint32_t i = 0; i < m->md_count; i++) {
        const nvmtl_air_sem_md_t *n = &m->metadata[i];
        if (n->kind != NVMTL_AIR_SEM_MD_VALUE || n->value_id >= m->value_count)
            continue;
        if (m->values[n->value_id].kind == kind) return (int)i;
    }
    return -1;
}

static void expect_parse_fail(const nvmtl_air_sem_module_t *mod,
                              const char *label, int want_rc)
{
    nvmtl_air_descriptor_module_t r;
    memset(&r, 0xA5, sizeof r);
    const int rc = nvmtl_air_decode_descriptor_parse(mod, &r);
    CHECK(rc < 0);
    CHECK_EQ(rc, want_rc);
    int all_zero = 1;
    const unsigned char *p = (const unsigned char *)&r;
    for (size_t i = 0; i < sizeof r; i++)
        if (p[i] != 0u) { all_zero = 0; break; }
    CHECK(all_zero);
    nvmtl_item393_report_t v;
    memset(&v, 0xA5, sizeof v);
    CHECK_EQ(nvmtl_item393_validate(mod, &v), 0);
    CHECK_EQ(v.structural_valid, 0);
    CHECK_EQ(v.execution_permitted, 0);
    CHECK_EQ(v.descriptor_rc, want_rc);
    CHECK(v.deny_reasons & NVMTL_ITEM393_DENY_STRUCTURAL);
    if (rc != want_rc || !all_zero || v.structural_valid || v.execution_permitted)
        fprintf(stderr, "  fail case %s rc=%d want=%d\n", label, rc, want_rc);
}

static void test_proven_four_op(void)
{
    spec_t s;
    item327_handles_t h;
    fixture_t fx;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    CHECK(mod != NULL);
    if (!mod) return;
    make_item327_ps_interp_h(&s, "item393_four_op", &h);
    const int rc = decode_fixture(&s, &fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, mod);
    CHECK_EQ(rc, 0);
    if (rc != 0) { free(mod); return; }

    nvmtl_air_sem_module_t *copy = (nvmtl_air_sem_module_t *)malloc(sizeof *copy);
    CHECK(copy != NULL);
    if (copy) memcpy(copy, mod, sizeof *mod);

    nvmtl_item393_report_t v;
    memset(&v, 0xA5, sizeof v);
    CHECK_EQ(nvmtl_item393_validate(mod, &v), 0);
    CHECK_EQ(v.descriptor_rc, 0);
    CHECK_EQ(v.structural_valid, 1);
    CHECK_EQ(v.consistency_ok, 1);
    CHECK_EQ(v.execution_permitted, 1);
    CHECK_EQ(v.rt_descriptor_permitted, 1);
    CHECK_EQ(v.deny_reasons, 0u);
    CHECK_EQ(v.secondary_operand_proven, 0);
    CHECK_EQ(v.input_count, 1u);
    CHECK_EQ(v.output_count, 1u);
    CHECK_EQ(v.return_kind, NVMTL_AIR_DESCRIPTOR_RETURN_ARGUMENT);
    CHECK_EQ(v.return_param_index, 0u);
    CHECK_EQ(v.data_count, 0u);
    CHECK_EQ(v.sdk_data_const, -1);
    CHECK_EQ(v.any_sdk_data_operand, 0);
    CHECK_EQ(v.rt_count, 1u);
    CHECK_EQ(v.rt[0].ordinal, 0u);
    CHECK_EQ(v.rt[0].operand_count, 4u);
    CHECK_EQ(v.rt[0].has_secondary, 0);
    CHECK_EQ(v.rt[0].rt_index_resolves_i32, 1);
    CHECK_EQ(v.rt[0].rt_index_value, 0u);
    CHECK_EQ(v.rt[0].binding_ok, 1);
    CHECK_EQ(v.rt[0].type_name_is_float4, 1);
    CHECK_EQ(v.rt[0].ops[1].kind, NVMTL_AIR_SEM_MD_VALUE);
    CHECK_EQ(v.rt[0].ops[1].resolves_i32, 1);
    CHECK_EQ(v.rt[0].ops[1].i32_value, 0);

    /* Validator is strictly read-only. */
    if (copy) {
        CHECK(memcmp(copy, mod, sizeof *mod) == 0);
        free(copy);
    }
    free(mod);
}

static void test_five_op_and_variants(void)
{
    spec_t s;
    item327_handles_t h;
    fixture_t fx;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    CHECK(mod != NULL);
    if (!mod) return;
    (void)make_five_op_shape(&s, &h);
    const int rc = decode_fixture(&s, &fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, mod);
    CHECK_EQ(rc, 0);
    if (rc != 0) { free(mod); return; }

    nvmtl_item393_report_t v;
    CHECK_EQ(nvmtl_item393_validate(mod, &v), 0);
    CHECK_EQ(v.descriptor_rc, 0);
    CHECK_EQ(v.structural_valid, 1);
    CHECK_EQ(v.consistency_ok, 1);
    CHECK_EQ(v.execution_permitted, 0);
    CHECK_EQ(v.rt_descriptor_permitted, 0);
    CHECK_EQ(v.secondary_operand_proven, 0);
    CHECK_EQ(v.rt_count, 1u);
    CHECK_EQ(v.rt[0].ordinal, 0u);
    CHECK_EQ(v.rt[0].operand_count, 5u);
    CHECK_EQ(v.rt[0].has_secondary, 1);
    CHECK_EQ(v.rt[0].secondary_resolves_i32, 1);
    CHECK_EQ(v.rt[0].secondary_value, 0u);
    CHECK_EQ(v.rt[0].rt_index_value, 0u);
    CHECK_EQ(v.rt[0].binding_ok, 1);
    CHECK_EQ(v.rt[0].ops[1].md_index, v.rt[0].ops[2].md_index);
    CHECK_EQ(v.rt[0].ops[1].const_index, v.rt[0].ops[2].const_index);
    CHECK_EQ(v.rt[0].ops[1].const_kind, NVMTL_AIR_SEM_CONST_INTEGER);
    CHECK(v.deny_reasons & NVMTL_ITEM393_DENY_SECONDARY);
    CHECK(v.deny_reasons & NVMTL_ITEM393_DENY_RT_SHAPE);
    CHECK(v.deny_reasons & NVMTL_ITEM393_DENY_INPUTS);
    CHECK(v.deny_reasons & NVMTL_ITEM393_DENY_RETURN);
    CHECK(!(v.deny_reasons & NVMTL_ITEM393_DENY_STRUCTURAL));
    CHECK_EQ(v.return_param_index, 1u);

    int32_t md_one = -1;
    CHECK(find_md_value_const(mod, 1, &md_one));
    /* Non-zero secondary i32: structurally valid, execution still denied. */
    {
        nvmtl_air_sem_module_t *m = (nvmtl_air_sem_module_t *)malloc(sizeof *m);
        CHECK(m != NULL);
        if (m) {
            memcpy(m, mod, sizeof *m);
            CHECK(md_one >= 0);
            CHECK(rt_desc_operand_set(m, 2u, md_one));
            nvmtl_item393_report_t nv;
            CHECK_EQ(nvmtl_item393_validate(m, &nv), 0);
            CHECK_EQ(nv.descriptor_rc, 0);
            CHECK_EQ(nv.structural_valid, 1);
            CHECK_EQ(nv.execution_permitted, 0);
            CHECK_EQ(nv.rt_descriptor_permitted, 0);
            CHECK_EQ(nv.rt[0].has_secondary, 1);
            CHECK_EQ(nv.rt[0].secondary_value, 1u);
            CHECK_EQ(nv.rt[0].ops[2].const_kind, NVMTL_AIR_SEM_CONST_INTEGER);
            CHECK_EQ(nv.rt[0].ops[2].i32_value, 1);
            CHECK(nv.deny_reasons & NVMTL_ITEM393_DENY_SECONDARY);
            CHECK(!(nv.deny_reasons & NVMTL_ITEM393_DENY_STRUCTURAL));
            free(m);
        }
    }
    /* Swapped i32 roles: op1 = 1, op2 = 0 -> binding mismatch. */
    {
        nvmtl_air_sem_module_t *m = (nvmtl_air_sem_module_t *)malloc(sizeof *m);
        CHECK(m != NULL);
        if (m) {
            memcpy(m, mod, sizeof *m);
            CHECK(md_one >= 0);
            CHECK(rt_desc_operand_set(m, 1u, md_one));
            nvmtl_item393_report_t nv;
            CHECK_EQ(nvmtl_item393_validate(m, &nv), 0);
            CHECK_EQ(nv.descriptor_rc, 0);
            CHECK_EQ(nv.structural_valid, 1);
            CHECK_EQ(nv.execution_permitted, 0);
            CHECK_EQ(nv.rt[0].rt_index_value, 1u);
            CHECK_EQ(nv.rt[0].secondary_value, 0u);
            CHECK_EQ(nv.rt[0].binding_ok, 0);
            CHECK(nv.deny_reasons & NVMTL_ITEM393_DENY_BINDING);
            CHECK(nv.deny_reasons & NVMTL_ITEM393_DENY_SECONDARY);
            CHECK(!(nv.deny_reasons & NVMTL_ITEM393_DENY_STRUCTURAL));
            free(m);
        }
    }
    /* Wrong type: op1 points at a string metadata node. */
    {
        nvmtl_air_sem_module_t *m = (nvmtl_air_sem_module_t *)malloc(sizeof *m);
        CHECK(m != NULL);
        if (m) {
            memcpy(m, mod, sizeof *m);
            const int str_md = find_string_md(m);
            CHECK(str_md >= 0);
            if (str_md >= 0) {
                CHECK(rt_desc_operand_set(m, 1u, str_md));
                expect_parse_fail(m, "rt_wrong_type", NVMTL_AIR_DESCRIPTOR_ERR_TYPE);
            }
            free(m);
        }
    }
    /* Illegal reference: op1 metadata index out of range. */
    {
        nvmtl_air_sem_module_t *m = (nvmtl_air_sem_module_t *)malloc(sizeof *m);
        CHECK(m != NULL);
        if (m) {
            memcpy(m, mod, sizeof *m);
            CHECK(rt_desc_operand_set(m, 1u, (int32_t)m->md_count + 7));
            expect_parse_fail(m, "rt_illegal_ref", NVMTL_AIR_DESCRIPTOR_ERR_RANGE);
            free(m);
        }
    }
    /* Illegal reference: op1 points at a non-constant (function) value. */
    {
        nvmtl_air_sem_module_t *m = (nvmtl_air_sem_module_t *)malloc(sizeof *m);
        CHECK(m != NULL);
        if (m) {
            memcpy(m, mod, sizeof *m);
            const int fn_md = find_value_md(m, NVMTL_AIR_SEM_VALUE_FUNCTION);
            CHECK(fn_md >= 0);
            if (fn_md >= 0) {
                CHECK(rt_desc_operand_set(m, 1u, fn_md));
                expect_parse_fail(m, "rt_nonconst_ref", NVMTL_AIR_DESCRIPTOR_ERR_TYPE);
            }
            free(m);
        }
    }
    /* Duplicate binding: two output operands naming the same RT0 descriptor. */
    {
        nvmtl_air_sem_module_t *m = (nvmtl_air_sem_module_t *)malloc(sizeof *m);
        CHECK(m != NULL);
        if (m) {
            memcpy(m, mod, sizeof *m);
            nvmtl_air_sem_md_t *outp = &m->metadata[m->air_outputs_node];
            CHECK_EQ(outp->operand_count, 1u);
            outp->operand_count = 2u;
            outp->operands[1] = outp->operands[0];
            expect_parse_fail(m, "rt_duplicate_binding",
                              NVMTL_AIR_DESCRIPTOR_ERR_DUPLICATE);
            free(m);
        }
    }
    /* Truncated descriptor: 5-op -> 4-op loses the secondary i32; the
     * remaining run is malformed (missing type-name value/key). */
    {
        nvmtl_air_sem_module_t *m = (nvmtl_air_sem_module_t *)malloc(sizeof *m);
        CHECK(m != NULL);
        if (m) {
            memcpy(m, mod, sizeof *m);
            nvmtl_air_sem_md_t *outp = &m->metadata[m->air_outputs_node];
            nvmtl_air_sem_md_t *d = &m->metadata[(uint32_t)outp->operands[0]];
            d->operand_count = 4u;
            expect_parse_fail(m, "rt_truncated_5to4",
                              NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT);
            free(m);
        }
    }
    free(mod);
}

static void test_truncation_and_edge_cases(void)
{
    spec_t s;
    item327_handles_t h;
    fixture_t fx;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    CHECK(mod != NULL);
    if (!mod) return;
    make_item327_ps_interp_h(&s, "item393_edge", &h);
    const int rc = decode_fixture(&s, &fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, mod);
    CHECK_EQ(rc, 0);
    if (rc != 0) { free(mod); return; }

    /* 4-op -> 3-op: missing type value leaves the type key only; parser
     * reports truncated operand run. */
    {
        nvmtl_air_sem_module_t *m = (nvmtl_air_sem_module_t *)malloc(sizeof *m);
        CHECK(m != NULL);
        if (m) {
            memcpy(m, mod, sizeof *m);
            nvmtl_air_sem_md_t *outp = &m->metadata[m->air_outputs_node];
            nvmtl_air_sem_md_t *d = &m->metadata[(uint32_t)outp->operands[0]];
            d->operand_count = 3u;
            expect_parse_fail(m, "rt_truncated_4to3",
                              NVMTL_AIR_DESCRIPTOR_ERR_TRUNCATED);
            free(m);
        }
    }
    /* Truncated AIR bitstream: decode fails closed before any descriptor. */
    {
        spec_t s2;
        item327_handles_t h2;
        fixture_t fx2;
        make_item327_ps_interp_h(&s2, "item393_trunc_air", &h2);
        normalize_md_order(&s2);
        build_fixture(&s2, &fx2);
        CHECK(fx2.size > 17u);
        nvmtl_air_sem_module_t *m2 =
            (nvmtl_air_sem_module_t *)calloc(1, sizeof *m2);
        CHECK(m2 != NULL);
        if (m2 && fx2.size > 17u) {
            nvmtl_air_decode_info_t info;
            nvmtl_air_decode_error_t err;
            const int trc = nvmtl_air_decode_semantic_ex(
                fx2.data, fx2.size - 17u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                &info, m2, &err);
            CHECK(trc != NVMTL_AIR_DECODE_OK);
            nvmtl_item393_report_t tv;
            CHECK_EQ(nvmtl_item393_validate(m2, &tv), 0);
            CHECK_EQ(tv.structural_valid, 0);
            CHECK_EQ(tv.execution_permitted, 0);
            CHECK(tv.deny_reasons & NVMTL_ITEM393_DENY_STRUCTURAL);
        }
        free(m2);
    }
    /* Null argument handling. */
    {
        nvmtl_item393_report_t nv;
        CHECK_EQ(nvmtl_item393_validate(NULL, &nv),
                 NVMTL_AIR_DESCRIPTOR_ERR_ARGUMENT);
        CHECK_EQ(nvmtl_item393_validate(mod, NULL),
                 NVMTL_AIR_DESCRIPTOR_ERR_ARGUMENT);
        char buf[64];
        CHECK_STR(nvmtl_item393_deny_reasons_str(0, buf, sizeof buf), "");
        CHECK(strstr(nvmtl_item393_deny_reasons_str(
                         NVMTL_ITEM393_DENY_SECONDARY | NVMTL_ITEM393_DENY_RETURN,
                         buf, sizeof buf), "secondary_i32_unproven") != NULL);
    }
    free(mod);
}

int main(void)
{
    g_checks = 0;
    g_failures = 0;
    test_proven_four_op();
    test_five_op_and_variants();
    test_truncation_and_edge_cases();
    if (g_failures) {
        fprintf(stderr, "test_item393_air_descriptor_audit: %d failure(s) across %d checks\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_item393_air_descriptor_audit: OK (%d checks; proven 4-op RT0 "
           "permitted, 5-op structural-only with secondary i32 unproven, "
           "non-zero secondary, swapped roles/binding, wrong type, duplicate "
           "binding, illegal reference, truncation, read-only, zeroed failures)\n",
           g_checks);
    return 0;
}
