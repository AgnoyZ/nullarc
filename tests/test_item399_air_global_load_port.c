/*
 * NullArc - Item 399 port verification test: Item 395 restricted addrspace(2)
 * global-LOAD increment merged onto the Item 396 decoder baseline (Item 392
 * guarded interpolation + Item 390 read-only descriptor API + Item 393
 * offline validator).
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hand-authored bitcode fixtures only; no sample data, SHA, path or entry
 * name is special-cased. Covers the cross-feature boundaries of the merge:
 *   - preserved instruction-numbering/ABI constants: BR=6, CBR=7,
 *     INSERTVALUE=8 (branch/interpolation conflict resolution), guarded
 *     two-field struct fields=2 and the existing semantic budgets;
 *   - single-block guarded interpolation still decodes and retains its
 *     non-executable struct UNDEF, while the same struct GEP/INSERTVALUE in
 *     a multi-block CFG with a BR pseudo-instruction is rejected fail-closed
 *     with zero publication (branches are never treated as straight-line
 *     interpolation);
 *   - descriptor parse/validate read-before/after state consistency over a
 *     legal proven 4-operand RT0 fragment: module bytes, rendered text and a
 *     repeated parse/validate result are identical before and after reads;
 *   - unknown/non-zero secondary i32 index remains structurally parseable but
 *     execution is always denied (secondary_operand_proven == 0);
 *   - tampered descriptor references are rejected fail-closed with a zeroed
 *     result and a non-executable validator report;
 *   - 512 KiB secondary thread stack executes decode + descriptor validation.
 * CPU-only offline; no GPU/hardware claim.
 */
#include "item327_air_fixture.h"
#include "nvmtl_air_decode.h"
#include "item393_validator.h"

#include <pthread.h>
#include <stdint.h>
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
    const uint32_t s_gen = (uint32_t)md_str(s, "generated(item399_color_f)");
    int32_t ops[9] = {
        (int32_t)arg_idx_md, (int32_t)h->ps_s_fi, (int32_t)s_gen,
        (int32_t)h->ps_s_center, (int32_t)h->ps_s_persp,
        (int32_t)h->s_tk, (int32_t)h->s_f4, (int32_t)h->s_an,
        (int32_t)h->ps_s_col
    };
    *m_frag = (uint32_t)md_node(s, ops, 9u);
}

/* Sample-shaped 2-input fragment with a 5-operand RT0 output whose secondary
 * i32 role is not proven (structural-only; execution must be denied). */
static uint32_t make_five_op_shape(spec_t *s, item327_handles_t *h)
{
    make_item327_ps_interp_h(s, "item399_five_op", h);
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

static int decode_fixture(const fixture_t *fx, uint32_t flags,
                          nvmtl_air_sem_module_t *mod,
                          nvmtl_air_decode_error_t *err)
{
    nvmtl_air_decode_info_t info;
    memset(&info, 0, sizeof info);
    memset(err, 0, sizeof *err);
    return nvmtl_air_decode_semantic_ex(fx->data, fx->size, flags,
                                        &info, mod, err);
}

static int result_all_zero(const nvmtl_air_descriptor_module_t *r)
{
    const unsigned char *p = (const unsigned char *)r;
    for (size_t i = 0; i < sizeof *r; i++)
        if (p[i] != 0u) return 0;
    return 1;
}

static void check_module_zero(const nvmtl_air_sem_module_t *mod, const char *label)
{
    const unsigned char *p = (const unsigned char *)mod;
    for (size_t i = 0; i < sizeof *mod; i++) {
        if (p[i] != 0u) {
            fprintf(stderr, "FAIL partial publish: %s\n", label);
            g_failures++;
            return;
        }
    }
    g_checks++;
}

/* Build the same guarded VS fixture with DECLAREBLOCKS=blocks and one BR [1]
 * record inserted before instruction br_before (0-based). No value id is
 * consumed by the branch pseudo-instruction, matching Item 382 encoding. */
static void build_multiblock_fixture(const spec_t *s, fixture_t *fx,
                                     uint32_t blocks, int br_before)
{
    bw_t w;
    bw_init(&w);
    bw_raw_magic(&w);
    blk_t mod = bw_begin(&w, 2u, 8u, 2u);
    uint64_t ver[1] = { 2u };
    bw_rec(&w, 2u, 1u, ver, 1u);
    if (s->triple) bw_rec_chars(&w, 2u, 2u, s->triple);
    if (s->datalayout) bw_rec_chars(&w, 2u, 3u, s->datalayout);
    emit_type_block(&w, s);
    emit_function_record(&w, s);
    if (s->nmconst > 0) emit_const_block(&w, s, s->mconst, s->nmconst);
    if (s->emit_metadata) emit_metadata_block(&w, s);
    if (s->emit_function) {
        blk_t b = bw_begin(&w, 2u, 12u, 2u);
        uint64_t nb[1] = { (uint64_t)blocks };
        bw_rec(&w, 2u, 1u, nb, 1u);
        if (s->nfconst > 0) emit_const_block(&w, s, s->fconst, s->nfconst);
        for (int i = 0; i < s->ninst; i++) {
            if (i == br_before) {
                uint64_t target[1] = { 1u };
                bw_rec(&w, 2u, 11u, target, 1u);
            }
            const in_t *in = &s->insts[i];
            bw_rec(&w, 2u, in->code, in->ops, in->nops);
        }
        if (br_before < 0) {
            uint64_t target[1] = { 1u };
            bw_rec(&w, 2u, 11u, target, 1u);
        }
        if (s->ret_kind == 1) {
            uint64_t rel = (uint64_t)s->nfconst - s->ret_const;
            bw_rec(&w, 2u, 10u, &rel, 1u);
        } else if (s->ret_kind == 2) {
            uint64_t rel = (uint64_t)s->ret_rel;
            bw_rec(&w, 2u, 10u, &rel, 1u);
        }
        bw_end(&w, b);
    }
    bw_end(&w, mod);
    if (s->strtab_mode != 1) emit_strtab_block(&w, s->name);
    const size_t bytes = w.bit / 8u;
    memcpy(fx->data, w.buf, bytes);
    fx->size = bytes;
}

static int find_string_md(const nvmtl_air_sem_module_t *m)
{
    for (uint32_t i = 0; i < m->md_count; i++) {
        if (m->metadata[i].kind != NVMTL_AIR_SEM_MD_STRING) continue;
        const char *str = m->metadata[i].string;
        if (strcmp(str, "float4") == 0 || strcmp(str, "color") == 0)
            return (int)i;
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

/* Set the RT0 leaf descriptor operand op_index to a metadata index while
 * preserving the rest of the module (same shape as the Item 393 validator
 * fixture mutators). Used only for non-zero-secondary and tamper negatives. */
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

static void test_numbering_and_budgets(void)
{
    CHECK_EQ(NVMTL_AIR_SEM_INST_BR, 6u);
    CHECK_EQ(NVMTL_AIR_SEM_INST_CBR, 7u);
    CHECK_EQ(NVMTL_AIR_SEM_INST_INSERTVALUE, 8u);
    CHECK_EQ(NVMTL_AIR_SEM_INST_LOAD, 3u);
    CHECK_EQ(NVMTL_AIR_SEM_INST_STORE, 5u);
    CHECK_EQ(NVMTL_AIR_SEM_STRUCT_INTERP_FIELDS, 2u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_BLOCKS, 8u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_FUNC_CONSTANTS, 16u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_CONSTANTS, 256u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_VALUES, 624u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_MODULE_BYTES, 1280u * 1024u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_METADATA, 1024u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_GLOBALS, 192u);
    CHECK_EQ(sizeof(nvmtl_air_sem_module_t), 1241496u);
    CHECK_EQ(sizeof(nvmtl_air_sem_function_t), 7472u);
    CHECK_EQ(sizeof(nvmtl_air_sem_inst_t), 84u);
}

static void test_single_block_interp_vs_multiblock_cfg(void)
{
    spec_t s;
    item327_handles_t h;
    fixture_t fx;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    CHECK(mod != NULL);
    if (!mod) return;

    /* Legal single-block guarded interpolation remains intact after the port. */
    make_item327_vs_interp_h(&s, "item399_vs_interp", &h);
    build_fixture(&s, &fx);
    memset(mod, 0, sizeof *mod);
    nvmtl_air_decode_error_t err;
    int rc = decode_fixture(&fx,
                            NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                            NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO, mod, &err);
    CHECK_EQ(rc, 0);
    CHECK_EQ(mod->functions[0].block_count, 1u);
    CHECK_EQ(mod->functions[0].inst_count, 7u);
    CHECK_EQ(mod->functions[0].insts[5].kind, NVMTL_AIR_SEM_INST_INSERTVALUE);
    CHECK_EQ(mod->functions[0].insts[6].kind, NVMTL_AIR_SEM_INST_INSERTVALUE);
    char text[8192];
    size_t text_len = 0;
    nvmtl_air_decode_error_t terr;
    memset(&terr, 0, sizeof terr);
    rc = nvmtl_air_decode_to_text(mod, text, sizeof text, &text_len, &terr);
    CHECK_EQ(rc, 0);
    CHECK(strstr(text, "insertvalue <{ <4 x float>, <4 x float> }> undef") != NULL);
    CHECK(strstr(text, "br label") == NULL);

    /* Multi-block CFG carrying the same struct GEP/INSERTVALUE: the branch
     * record (11) must not be absorbed as a straight-line interpolation
     * instruction and the guarded struct subset stays single-block only. */
    build_multiblock_fixture(&s, &fx, 2u, 3);
    memset(mod, 0, sizeof *mod);
    memset(&err, 0, sizeof err);
    rc = decode_fixture(&fx,
                        NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                        NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO, mod, &err);
    CHECK_EQ(rc, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    CHECK_EQ(err.status, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    CHECK_EQ(err.block_id, 11u);
    CHECK_EQ(err.record_code, 3u);
    check_module_zero(mod, "multi-block interp rejected zero publish");
    free(mod);
}

static void test_descriptor_state_consistency(void)
{
    spec_t s;
    item327_handles_t h;
    fixture_t fx;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    nvmtl_air_sem_module_t *snap = (nvmtl_air_sem_module_t *)malloc(sizeof *snap);
    CHECK(mod != NULL && snap != NULL);
    if (!mod || !snap) { free(mod); free(snap); return; }

    make_item327_ps_interp_h(&s, "item399_proven_four_op", &h);
    normalize_md_order(&s);
    build_fixture(&s, &fx);
    nvmtl_air_decode_error_t err;
    memset(mod, 0, sizeof *mod);
    int rc = decode_fixture(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, mod, &err);
    CHECK_EQ(rc, 0);
    if (rc != 0) { free(mod); free(snap); return; }
    memcpy(snap, mod, sizeof *mod);

    char text_before[4096], text_after[4096];
    size_t len_before = 0, len_after = 0;
    nvmtl_air_decode_error_t terr;
    memset(&terr, 0, sizeof terr);
    CHECK_EQ(nvmtl_air_decode_to_text(mod, text_before, sizeof text_before,
                                      &len_before, &terr), 0);

    nvmtl_air_descriptor_module_t r1, r2;
    memset(&r1, 0xA5, sizeof r1);
    memset(&r2, 0xA5, sizeof r2);
    CHECK_EQ(nvmtl_air_decode_descriptor_parse(mod, &r1), 0);
    CHECK(memcmp(snap, mod, sizeof *mod) == 0); /* parser is read-only */
    CHECK_EQ(nvmtl_air_decode_to_text(mod, text_after, sizeof text_after,
                                      &len_after, &terr), 0);
    CHECK_EQ(len_before, len_after);
    CHECK(strcmp(text_before, text_after) == 0);
    CHECK_EQ(nvmtl_air_decode_descriptor_parse(mod, &r2), 0);
    CHECK(memcmp(&r1, &r2, sizeof r1) == 0);
    CHECK(memcmp(snap, mod, sizeof *mod) == 0);

    nvmtl_item393_report_t v1, v2;
    memset(&v1, 0xA5, sizeof v1);
    memset(&v2, 0xA5, sizeof v2);
    CHECK_EQ(nvmtl_item393_validate(mod, &v1), 0);
    CHECK_EQ(nvmtl_item393_validate(mod, &v2), 0);
    CHECK(memcmp(&v1, &v2, sizeof v1) == 0);
    CHECK(memcmp(snap, mod, sizeof *mod) == 0);
    CHECK_EQ(v1.descriptor_rc, 0);
    CHECK_EQ(v1.structural_valid, 1);
    CHECK_EQ(v1.consistency_ok, 1);
    CHECK_EQ(v1.execution_permitted, 1);
    CHECK_EQ(v1.secondary_operand_proven, 0);
    CHECK_EQ(v1.rt[0].operand_count, 4u);
    CHECK_EQ(v1.rt[0].has_secondary, 0);

    /* Deterministic re-decode of the same bytes agrees with the snapshot. */
    nvmtl_air_sem_module_t *re = (nvmtl_air_sem_module_t *)calloc(1, sizeof *re);
    CHECK(re != NULL);
    if (re) {
        nvmtl_air_decode_error_t err2;
        memset(re, 0, sizeof *re);
        CHECK_EQ(decode_fixture(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                                re, &err2), 0);
        CHECK(memcmp(snap, re, sizeof *re) == 0);
    }
    free(re);
    free(mod);
    free(snap);
}

static void test_unknown_secondary_and_tamper(void)
{
    spec_t s;
    item327_handles_t h;
    fixture_t fx;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    CHECK(mod != NULL);
    if (!mod) return;
    const int32_t m_one_pre = (int32_t)make_five_op_shape(&s, &h);
    (void)m_one_pre;
    normalize_md_order(&s);
    build_fixture(&s, &fx);
    nvmtl_air_decode_error_t err;
    memset(mod, 0, sizeof *mod);
    int rc = decode_fixture(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, mod, &err);
    CHECK_EQ(rc, 0);
    if (rc != 0) { free(mod); return; }

    nvmtl_item393_report_t v;
    memset(&v, 0xA5, sizeof v);
    CHECK_EQ(nvmtl_item393_validate(mod, &v), 0);
    CHECK_EQ(v.descriptor_rc, 0);
    CHECK_EQ(v.structural_valid, 1);
    CHECK_EQ(v.execution_permitted, 0);
    CHECK_EQ(v.rt_descriptor_permitted, 0);
    CHECK_EQ(v.secondary_operand_proven, 0);
    CHECK_EQ(v.rt[0].operand_count, 5u);
    CHECK_EQ(v.rt[0].has_secondary, 1);
    CHECK_EQ(v.rt[0].secondary_resolves_i32, 1);
    CHECK_EQ(v.rt[0].secondary_value, 0u);
    CHECK(v.deny_reasons & NVMTL_ITEM393_DENY_SECONDARY);
    CHECK(!(v.deny_reasons & NVMTL_ITEM393_DENY_STRUCTURAL));

    /* Non-zero unknown secondary value: still structural only, execution denied. */
    int32_t md_one = -1;
    CHECK(find_md_value_const(mod, 1, &md_one));
    nvmtl_air_sem_module_t *m2 = (nvmtl_air_sem_module_t *)malloc(sizeof *m2);
    CHECK(m2 != NULL);
    if (m2) {
        memcpy(m2, mod, sizeof *m2);
        nvmtl_item393_report_t nv;
        memset(&nv, 0xA5, sizeof nv);
        if (md_one >= 0 && rt_desc_operand_set(m2, 2u, md_one) == 1) {
            CHECK_EQ(nvmtl_item393_validate(m2, &nv), 0);
            CHECK_EQ(nv.descriptor_rc, 0);
            CHECK_EQ(nv.structural_valid, 1);
            CHECK_EQ(nv.execution_permitted, 0);
            CHECK_EQ(nv.rt_descriptor_permitted, 0);
            CHECK_EQ(nv.rt[0].has_secondary, 1);
            CHECK_EQ(nv.rt[0].secondary_value, 1u);
            CHECK(nv.deny_reasons & NVMTL_ITEM393_DENY_SECONDARY);
        } else {
            g_failures++;
            fprintf(stderr, "FAIL could not set non-zero secondary operand\n");
        }
        free(m2);
    }

    /* Tamper negative: wrong-typed descriptor reference must fail closed with
     * a fully zeroed parse result and non-executable validator report. */
    nvmtl_air_sem_module_t *m3 = (nvmtl_air_sem_module_t *)malloc(sizeof *m3);
    CHECK(m3 != NULL);
    if (m3) {
        memcpy(m3, mod, sizeof *m3);
        const int str_md = find_string_md(m3);
        CHECK(str_md >= 0);
        if (str_md >= 0 && rt_desc_operand_set(m3, 1u, (int32_t)str_md) == 1) {
            nvmtl_air_descriptor_module_t bad;
            memset(&bad, 0xA5, sizeof bad);
            rc = nvmtl_air_decode_descriptor_parse(m3, &bad);
            CHECK(rc < 0);
            CHECK(result_all_zero(&bad));
            nvmtl_item393_report_t tv;
            memset(&tv, 0xA5, sizeof tv);
            CHECK_EQ(nvmtl_item393_validate(m3, &tv), 0);
            CHECK_EQ(tv.structural_valid, 0);
            CHECK_EQ(tv.execution_permitted, 0);
            CHECK(tv.deny_reasons & NVMTL_ITEM393_DENY_STRUCTURAL);
        } else {
            g_failures++;
            fprintf(stderr, "FAIL could not apply descriptor tamper\n");
        }
        free(m3);
    }
    free(mod);
}

#ifndef ITEM399_SANITIZER
static int stack_rc = -999;
static void *stack_worker(void *arg)
{
    (void)arg;
    spec_t s;
    item327_handles_t h;
    fixture_t fx;
    make_item327_ps_interp_h(&s, "item399_stack", &h);
    normalize_md_order(&s);
    build_fixture(&s, &fx);
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (!mod) { stack_rc = -1; return NULL; }
    nvmtl_air_decode_error_t err;
    stack_rc = decode_fixture(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                              mod, &err);
    if (stack_rc == 0) {
        nvmtl_air_descriptor_module_t r;
        memset(&r, 0, sizeof r);
        if (nvmtl_air_decode_descriptor_parse(mod, &r) != 0)
            stack_rc = -2;
    }
    free(mod);
    return NULL;
}

static void test_stack_512k(void)
{
    pthread_t th;
    pthread_attr_t attr;
    CHECK_EQ(pthread_attr_init(&attr), 0);
    CHECK_EQ(pthread_attr_setstacksize(&attr, 512u * 1024u), 0);
    const int cr = pthread_create(&th, &attr, stack_worker, NULL);
    CHECK_EQ(cr, 0);
    if (cr == 0) {
        void *ret = NULL;
        CHECK_EQ(pthread_join(th, &ret), 0);
    }
    CHECK_EQ(stack_rc, 0);
    pthread_attr_destroy(&attr);
}
#endif

int main(void)
{
    test_numbering_and_budgets();
    test_single_block_interp_vs_multiblock_cfg();
    test_descriptor_state_consistency();
    test_unknown_secondary_and_tamper();
#ifndef ITEM399_SANITIZER
    test_stack_512k();
#endif
    if (g_failures) {
        fprintf(stderr, "test_item399_air_global_load_port: %d failure(s)\n",
                g_failures);
        return 1;
    }
    printf("test_item399_air_global_load_port: OK (%d checks normal)\n", g_checks);
    return 0;
}
