/*
 * NullArc - AIR PARAMATTR (blocks 9/10) attribute parsing regression tests.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Original hand-authored LLVM bitstream fixtures (no LLVM code or tools).
 * Covers legal function/parameter/return attributes, budgeted group/list/
 * index limits, duplicate ids, illegal indices, missing string terminators,
 * operand/index overflow, truncation across every prefix, unknown record
 * codes/attribute tags, deferred group/function reference validation and
 * unchanged canonical IR text. Built normally here and under sanitizers by
 * tests/test_air_decode_paramattr.py.
 */
#include "nvmtl_air_decode.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

#define CHECK_EQ(a, b) do { \
    const long long _a = (long long)(a); \
    const long long _b = (long long)(b); \
    g_checks++; \
    if (_a != _b) { \
        fprintf(stderr, "FAIL %s:%d: %s=%lld != %s=%lld\n", \
                __FILE__, __LINE__, #a, _a, #b, _b); \
        g_failures++; \
    } \
} while (0)

#define BUF_BYTES (524288u)
typedef struct { uint8_t buf[BUF_BYTES]; size_t bit; } bw_t;
typedef struct { size_t len_pos; size_t body_start; unsigned width; } blk_t;

static void bw_init(bw_t *w) { memset(w, 0, sizeof *w); }
static void bw_put(bw_t *w, uint64_t v, unsigned n)
{
    if (w->bit + n > sizeof(w->buf) * 8u) { g_failures++; return; }
    for (unsigned i = 0; i < n; i++) {
        const size_t b = w->bit++;
        if ((v >> i) & 1u) w->buf[b >> 3] |= (uint8_t)(1u << (b & 7u));
    }
}
static void bw_vbr(bw_t *w, uint64_t v, unsigned width)
{
    const unsigned data_bits = width - 1u;
    const uint64_t mask = ((uint64_t)1u << data_bits) - 1u;
    for (;;) {
        uint64_t chunk = v & mask;
        v >>= data_bits;
        if (v) chunk |= (uint64_t)1u << data_bits;
        bw_put(w, chunk, width);
        if (!v) break;
    }
}
static void bw_align32(bw_t *w) { while (w->bit & 31u) bw_put(w, 0, 1u); }
static void bw_poke32(bw_t *w, size_t bit_pos, uint32_t v)
{
    if ((bit_pos & 31u) || bit_pos / 8u + 4u > sizeof(w->buf)) {
        g_failures++; return;
    }
    const size_t off = bit_pos / 8u;
    for (unsigned i = 0; i < 4u; i++) w->buf[off + i] = (uint8_t)(v >> (8u * i));
}
static void bw_raw_magic(bw_t *w) { bw_put(w, NVMTL_AIR_DECODE_RAW_MAGIC, 32u); }
static blk_t bw_begin_block(bw_t *w, unsigned parent_width, uint32_t block_id,
                            unsigned new_width)
{
    blk_t b;
    b.width = new_width;
    bw_put(w, 1u, parent_width);
    bw_vbr(w, block_id, 8u);
    bw_vbr(w, new_width, 4u);
    bw_align32(w);
    b.len_pos = w->bit;
    b.body_start = w->bit + 32u;
    bw_put(w, 0u, 32u);
    return b;
}
static void bw_end_block(bw_t *w, blk_t b)
{
    bw_put(w, 0u, b.width);
    bw_align32(w);
    bw_poke32(w, b.len_pos, (uint32_t)((w->bit - b.body_start) / 32u));
}
static void bw_rec(bw_t *w, unsigned width, uint32_t code,
                   const uint64_t *ops, uint32_t nops)
{
    bw_put(w, 3u, width);
    bw_vbr(w, code, 6u);
    bw_vbr(w, nops, 6u);
    for (uint32_t i = 0; i < nops; i++) bw_vbr(w, ops[i], 6u);
}
static void bw_rec_chars(bw_t *w, unsigned width, uint32_t code, const char *s)
{
    const uint32_t n = (uint32_t)strlen(s);
    bw_put(w, 3u, width);
    bw_vbr(w, code, 6u);
    bw_vbr(w, n, 6u);
    for (uint32_t i = 0; i < n; i++) bw_vbr(w, (unsigned char)s[i], 6u);
}
static void bw_def_begin(bw_t *w, unsigned width, uint32_t nops)
{
    bw_put(w, 2u, width);
    bw_vbr(w, nops, 5u);
}
static void bw_def_literal(bw_t *w, uint32_t lit)
{
    bw_put(w, 1u, 1u); bw_vbr(w, lit, 8u);
}
static void bw_def_blob(bw_t *w)
{
    bw_put(w, 0u, 1u); bw_put(w, 5u, 3u);
}

#define MAX_OPS 600u
#define MAX_RECS 160u
typedef struct {
    uint32_t code;
    uint32_t nops;
    uint64_t ops[MAX_OPS];
} rec_t;

static void rec_clear(rec_t *r, uint32_t code)
{
    memset(r, 0, sizeof *r);
    r->code = code;
}
static void rec_push(rec_t *r, uint64_t v)
{
    if (r->nops >= MAX_OPS) { g_failures++; return; }
    r->ops[r->nops++] = v;
}
static void rec_ops(rec_t *r, uint32_t code, const uint64_t *ops, uint32_t nops)
{
    rec_clear(r, code);
    for (uint32_t i = 0; i < nops; i++) rec_push(r, ops[i]);
}
static void rec_ops1(rec_t *r, uint32_t code, uint64_t a)
{
    rec_clear(r, code); rec_push(r, a);
}
static void attr_group_begin(rec_t *r, uint64_t gid, uint64_t idx)
{
    rec_clear(r, 3u); rec_push(r, gid); rec_push(r, idx);
}
static void attr_enum(rec_t *r, uint64_t kind)
{
    rec_push(r, 0u); rec_push(r, kind);
}
static void attr_int(rec_t *r, uint64_t kind, uint64_t value)
{
    rec_push(r, 1u); rec_push(r, kind); rec_push(r, value);
}
static void attr_str(rec_t *r, uint64_t tag, const char *key, const char *value)
{
    rec_push(r, tag);
    for (const unsigned char *p = (const unsigned char *)key; *p; p++)
        rec_push(r, *p);
    rec_push(r, 0u);
    if (tag == 4u) {
        if (value) {
            for (const unsigned char *p = (const unsigned char *)value; *p; p++)
                rec_push(r, *p);
        }
        rec_push(r, 0u);
    }
}

typedef struct {
    rec_t groups[MAX_RECS];
    uint32_t ngroups;
    int group_blocks;           /* 0 none, 1 normal, 2 duplicate block */
    rec_t lists[MAX_RECS];
    uint32_t nlists;
    int list_blocks;
    int list_before_group;
    int function_before_attrs;
    uint32_t func_attr_id;
} fixture_t;

static fixture_t *base_fixture(void)
{
    static fixture_t f;
    memset(&f, 0, sizeof f);
    return &f;
}

static void add_group(fixture_t *f, uint64_t gid, uint64_t idx)
{
    CHECK(f->ngroups < MAX_RECS);
    attr_group_begin(&f->groups[f->ngroups++], gid, idx);
}
static rec_t *cur_group(fixture_t *f)
{
    return &f->groups[f->ngroups ? f->ngroups - 1u : 0u];
}
static void add_list(fixture_t *f, const uint64_t *ops, uint32_t nops)
{
    CHECK(f->nlists < MAX_RECS);
    rec_ops(&f->lists[f->nlists++], 2u, ops, nops);
}

static void emit_attr_blocks(bw_t *w, const fixture_t *f)
{
    if (f->group_blocks > 0 && !f->list_before_group) {
        blk_t gb = bw_begin_block(w, 2u, 10u, 2u);
        for (uint32_t i = 0; i < f->ngroups; i++)
            bw_rec(w, 2u, f->groups[i].code, f->groups[i].ops, f->groups[i].nops);
        bw_end_block(w, gb);
        if (f->group_blocks > 1) {
            blk_t gb2 = bw_begin_block(w, 2u, 10u, 2u);
            for (uint32_t i = 0; i < f->ngroups; i++)
                bw_rec(w, 2u, f->groups[i].code, f->groups[i].ops, f->groups[i].nops);
            bw_end_block(w, gb2);
        }
    }
    if (f->list_blocks > 0) {
        blk_t lb = bw_begin_block(w, 2u, 9u, 2u);
        for (uint32_t i = 0; i < f->nlists; i++)
            bw_rec(w, 2u, f->lists[i].code, f->lists[i].ops, f->lists[i].nops);
        bw_end_block(w, lb);
        if (f->list_blocks > 1) {
            blk_t lb2 = bw_begin_block(w, 2u, 9u, 2u);
            for (uint32_t i = 0; i < f->nlists; i++)
                bw_rec(w, 2u, f->lists[i].code, f->lists[i].ops, f->lists[i].nops);
            bw_end_block(w, lb2);
        }
    }
    if (f->group_blocks > 0 && f->list_before_group) {
        blk_t gb = bw_begin_block(w, 2u, 10u, 2u);
        for (uint32_t i = 0; i < f->ngroups; i++)
            bw_rec(w, 2u, f->groups[i].code, f->groups[i].ops, f->groups[i].nops);
        bw_end_block(w, gb);
        if (f->group_blocks > 1) {
            blk_t gb2 = bw_begin_block(w, 2u, 10u, 2u);
            for (uint32_t i = 0; i < f->ngroups; i++)
                bw_rec(w, 2u, f->groups[i].code, f->groups[i].ops, f->groups[i].nops);
            bw_end_block(w, gb2);
        }
    }
}

static void emit_module_function(bw_t *w, uint32_t attr_id)
{
    uint64_t mfn[19];
    memset(mfn, 0, sizeof mfn);
    mfn[0] = 0u;
    mfn[1] = 6u;
    mfn[2] = 3u; /* FUNCTION i32(i32) type id */
    mfn[5] = NVMTL_AIR_SEM_LINK_EXTERNAL;
    mfn[6] = attr_id;
    bw_rec(w, 2u, 8u, mfn, 19u);
}

static void build_fixture(bw_t *w, const fixture_t *f)
{
    bw_init(w);
    bw_raw_magic(w);
    blk_t mod = bw_begin_block(w, 2u, 8u, 2u);
    uint64_t v[1] = { 2u };
    bw_rec(w, 2u, 1u, v, 1u);
    bw_rec_chars(w, 2u, 2u, "air64-apple-macosx15.0.0");

    /* TYPE_BLOCK: 0 void, 1 opaque ptr(0), 2 i32, 3 fn i32(i32) */
    blk_t tb = bw_begin_block(w, 2u, 17u, 2u);
    uint64_t ne[1] = { 4u };
    bw_rec(w, 2u, 1u, ne, 1u);
    bw_rec(w, 2u, 2u, NULL, 0u);
    uint64_t zp[1] = { 0u };
    bw_rec(w, 2u, 25u, zp, 1u);
    uint64_t iw[1] = { 32u };
    bw_rec(w, 2u, 7u, iw, 1u);
    uint64_t fty[3] = { 0u, 2u, 2u };
    bw_rec(w, 2u, 21u, fty, 3u);
    bw_end_block(w, tb);

    if (f->function_before_attrs) {
        emit_module_function(w, f->func_attr_id);
        emit_attr_blocks(w, f);
    } else {
        emit_attr_blocks(w, f);
        emit_module_function(w, f->func_attr_id);
    }

    {
        blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
        uint64_t ty[1] = { 2u };
        bw_rec(w, 2u, 1u, ty, 1u);
        uint64_t z[1] = { 0u };
        bw_rec(w, 2u, 4u, z, 1u);
        bw_end_block(w, cb);
    }
    {
        blk_t mb = bw_begin_block(w, 2u, 15u, 2u);
        bw_rec_chars(w, 2u, 1u, "air.arg_type_name");
        bw_rec_chars(w, 2u, 1u, "uint");
        bw_rec_chars(w, 2u, 1u, "air.arg_name");
        bw_rec_chars(w, 2u, 1u, "x");
        uint64_t vm[2] = { 2u, 1u };
        bw_rec(w, 2u, 2u, vm, 2u);
        uint64_t vmf[2] = { 1u, 0u };
        bw_rec(w, 2u, 2u, vmf, 2u);
        uint64_t arg[5] = { 5u, 1u, 2u, 3u, 4u };
        bw_rec(w, 2u, 3u, arg, 5u);
        uint64_t in[1] = { 7u };
        bw_rec(w, 2u, 3u, in, 1u);
        bw_rec(w, 2u, 3u, NULL, 0u);
        uint64_t entry[3] = { 6u, 9u, 8u };
        bw_rec(w, 2u, 3u, entry, 3u);
        bw_rec_chars(w, 2u, 4u, "air.kernel");
        uint64_t nr[1] = { 9u };
        bw_rec(w, 2u, 10u, nr, 1u);
        bw_end_block(w, mb);
    }
    {
        blk_t fb = bw_begin_block(w, 2u, 12u, 2u);
        uint64_t nb[1] = { 1u };
        bw_rec(w, 2u, 1u, nb, 1u);
        blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
        uint64_t ty[1] = { 2u };
        bw_rec(w, 2u, 1u, ty, 1u);
        uint64_t iv[1] = { 84u };
        bw_rec(w, 2u, 4u, iv, 1u);
        bw_end_block(w, cb);
        uint64_t rel[1] = { 1u };
        bw_rec(w, 2u, 10u, rel, 1u);
        bw_end_block(w, fb);
    }
    bw_end_block(w, mod);
    {
        blk_t sb = bw_begin_block(w, 2u, 23u, 3u);
        bw_def_begin(w, 3u, 2u);
        bw_def_literal(w, 1u);
        bw_def_blob(w);
        bw_put(w, 4u, 3u);
        bw_vbr(w, 6u, 6u);
        bw_align32(w);
        const char *nm = "kernel";
        for (size_t i = 0; i < 6u; i++) bw_put(w, (unsigned char)nm[i], 8u);
        bw_align32(w);
        bw_end_block(w, sb);
    }
}

typedef struct {
    int rc;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t mod;
    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t text_len;
} result_t;

static int run_fixture(const fixture_t *f, result_t *res)
{
    static bw_t w;
    build_fixture(&w, f);
    nvmtl_air_decode_info_t info;
    memset(&info, 0, sizeof info);
    memset(&res->mod, 0, sizeof res->mod);
    memset(&res->err, 0, sizeof res->err);
    res->text[0] = 0;
    res->text_len = 0u;
    res->rc = nvmtl_air_decode_semantic(w.buf, w.bit / 8u, &info,
                                        &res->mod, &res->err);
    if (res->rc == NVMTL_AIR_DECODE_OK) {
        const int trc = nvmtl_air_decode_to_text(&res->mod, res->text,
                                                 sizeof res->text,
                                                 &res->text_len, &res->err);
        CHECK_EQ(trc, NVMTL_AIR_DECODE_OK);
    }
    return res->rc;
}

static void expect_fail(const fixture_t *f, int status, uint32_t block,
                        uint32_t rec, const char *label)
{
    result_t res;
    const int rc = run_fixture(f, &res);
    g_checks++;
    if (rc != status) {
        fprintf(stderr, "FAIL %s: rc=%d (%s) expected %d (%s)\n", label,
                rc, nvmtl_air_decode_status_str(rc), status,
                nvmtl_air_decode_status_str(status));
        g_failures++;
    }
    if (block != UINT32_MAX) {
        g_checks++;
        if (res.err.block_id != block) {
            fprintf(stderr, "FAIL %s: block=%u expected %u\n", label,
                    res.err.block_id, block);
            g_failures++;
        }
    }
    if (rec != UINT32_MAX) {
        g_checks++;
        if (res.err.record_code != rec) {
            fprintf(stderr, "FAIL %s: record=%u expected %u\n", label,
                    res.err.record_code, rec);
            g_failures++;
        }
    }
}

static void legal_function_attrs(fixture_t *f)
{
    *f = *base_fixture();
    add_group(f, 1u, UINT32_MAX);
    attr_enum(cur_group(f), 18u);
    attr_enum(cur_group(f), 61u);
    attr_int(cur_group(f), 1u, 16u);
    attr_str(cur_group(f), 3u, "no-builtins", NULL);
    attr_str(cur_group(f), 4u, "frame-pointer", "all");
    uint64_t l1[1] = { 1u };
    add_list(f, l1, 1u);
    f->group_blocks = 1;
    f->list_blocks = 1;
    f->func_attr_id = 1u;
}

static void test_positive(void)
{
    fixture_t f;
    result_t base, res;

    CHECK_EQ(run_fixture(base_fixture(), &base), NVMTL_AIR_DECODE_OK);
    CHECK(strstr(base.text, "define i32 @kernel(i32 %0)") != NULL);

    /* Function, parameter and return attribute groups, all token encodings. */
    legal_function_attrs(&f);
    CHECK_EQ(run_fixture(&f, &res), NVMTL_AIR_DECODE_OK);
    CHECK(strcmp(res.text, base.text) == 0);
    CHECK_EQ(res.mod.func_count, 1u);
    CHECK_EQ(res.mod.types[3].param_count, 1u);

    /* Parameter attribute (index 1) and return attribute (index 0). */
    f = *base_fixture();
    add_group(&f, 1u, 1u);
    attr_enum(cur_group(&f), 21u);
    attr_str(cur_group(&f), 4u, "no-nans-fp-math", "true");
    uint64_t l1[1] = { 1u };
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    CHECK_EQ(run_fixture(&f, &res), NVMTL_AIR_DECODE_OK);
    CHECK(strcmp(res.text, base.text) == 0);

    f = *base_fixture();
    add_group(&f, 1u, 0u);
    attr_enum(cur_group(&f), 20u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    CHECK_EQ(run_fixture(&f, &res), NVMTL_AIR_DECODE_OK);
    CHECK(strcmp(res.text, base.text) == 0);

    /* Multiple groups in one attribute list, including an int attribute. */
    f = *base_fixture();
    add_group(&f, 1u, UINT32_MAX);
    attr_enum(cur_group(&f), 62u);
    add_group(&f, 2u, 1u);
    attr_int(cur_group(&f), 1u, 8u);
    add_group(&f, 3u, 0u);
    attr_str(cur_group(&f), 3u, "air-buffer-no-alias", NULL);
    uint64_t l3[3] = { 1u, 2u, 3u };
    add_list(&f, l3, 3u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    CHECK_EQ(run_fixture(&f, &res), NVMTL_AIR_DECODE_OK);
    CHECK(strcmp(res.text, base.text) == 0);

    /* Paramattr id 0 means no attribute list attached. */
    f = *base_fixture();
    add_group(&f, 1u, UINT32_MAX);
    attr_enum(cur_group(&f), 18u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 0u;
    CHECK_EQ(run_fixture(&f, &res), NVMTL_AIR_DECODE_OK);
    CHECK(strcmp(res.text, base.text) == 0);

    /* Attribute list block before group block: deferred reference succeeds. */
    f = *base_fixture();
    add_group(&f, 1u, UINT32_MAX);
    attr_enum(cur_group(&f), 18u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    f.list_before_group = 1;
    CHECK_EQ(run_fixture(&f, &res), NVMTL_AIR_DECODE_OK);
    CHECK(strcmp(res.text, base.text) == 0);

    /* Function record before attribute blocks: deferred wiring succeeds. */
    f = *base_fixture();
    add_group(&f, 1u, UINT32_MAX);
    attr_enum(cur_group(&f), 18u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    f.function_before_attrs = 1;
    CHECK_EQ(run_fixture(&f, &res), NVMTL_AIR_DECODE_OK);
    CHECK(strcmp(res.text, base.text) == 0);
}

static void test_negative_records(void)
{
    fixture_t f;
    uint64_t l1[1] = { 1u };

    /* Duplicate group id. */
    f = *base_fixture();
    add_group(&f, 1u, UINT32_MAX); attr_enum(cur_group(&f), 18u);
    add_group(&f, 1u, 1u); attr_enum(cur_group(&f), 21u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, 10u, 3u, "duplicate group id");

    /* Duplicate blocks and empty blocks. */
    f = *base_fixture();
    add_group(&f, 1u, UINT32_MAX); attr_enum(cur_group(&f), 18u);
    add_list(&f, l1, 1u);
    f.group_blocks = 2; f.list_blocks = 1; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, 10u, UINT32_MAX, "duplicate group block");

    f = *base_fixture();
    add_group(&f, 1u, UINT32_MAX); attr_enum(cur_group(&f), 18u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 2; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, 9u, UINT32_MAX, "duplicate list block");

    f = *base_fixture();
    f.group_blocks = 1; f.list_blocks = 0;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, 10u, UINT32_MAX, "empty group block");

    f = *base_fixture();
    f.group_blocks = 0; f.list_blocks = 1;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, 9u, UINT32_MAX, "empty list block");

    /* Group with zero attributes. */
    f = *base_fixture();
    attr_group_begin(&f.groups[f.ngroups++], 1u, 1u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, 10u, 3u, "zero attributes");

    /* Illegal attribute indices and overflow. */
    f = *base_fixture();
    add_group(&f, 1u, NVMTL_AIR_SEM_MAX_ATTR_INDEX + 1u);
    attr_enum(cur_group(&f), 18u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 10u, 3u, "illegal attr index");

    f = *base_fixture();
    add_group(&f, 1u, (uint64_t)UINT32_MAX + 1u);
    attr_enum(cur_group(&f), 18u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 10u, 3u, "attr index overflow");

    /* Group id zero/overflow/over-budget. */
    f = *base_fixture();
    add_group(&f, 0u, 1u); attr_enum(cur_group(&f), 18u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, 10u, 3u, "group id zero");

    f = *base_fixture();
    add_group(&f, (uint64_t)UINT32_MAX + 1u, 1u); attr_enum(cur_group(&f), 18u);
    f.group_blocks = 1; f.list_blocks = 1;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, 10u, 3u, "group id overflow");

    f = *base_fixture();
    add_group(&f, NVMTL_AIR_SEM_MAX_ATTR_GROUPS + 1u, 1u);
    attr_enum(cur_group(&f), 18u);
    f.group_blocks = 1; f.list_blocks = 1;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 10u, 3u, "group over budget");

    /* Duplicate and illegal list references. */
    f = *base_fixture();
    add_group(&f, 1u, 1u); attr_enum(cur_group(&f), 21u);
    uint64_t dup[2] = { 1u, 1u };
    add_list(&f, dup, 2u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, 9u, 2u, "duplicate list group id");

    f = *base_fixture();
    add_group(&f, 1u, 1u); attr_enum(cur_group(&f), 21u);
    uint64_t badref[1] = { 2u };
    add_list(&f, badref, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 0u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 9u, 2u, "missing group ref");

    f = *base_fixture();
    add_group(&f, 1u, 1u); attr_enum(cur_group(&f), 21u);
    uint64_t zero_ref[1] = { 0u };
    add_list(&f, zero_ref, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 0u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 9u, 2u, "zero group ref");

    f = *base_fixture();
    add_group(&f, 1u, 1u); attr_enum(cur_group(&f), 21u);
    uint64_t bigref[1] = { (uint64_t)UINT32_MAX + 1u };
    add_list(&f, bigref, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 0u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 9u, 2u, "list ref overflow");

    /* Deferred references: list before group block and no group block. */
    f = *base_fixture();
    add_group(&f, 1u, 1u); attr_enum(cur_group(&f), 21u);
    add_list(&f, badref, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 0u;
    f.list_before_group = 1;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 9u, 2u,
                "deferred missing group ref");

    f = *base_fixture();
    add_list(&f, l1, 1u);
    f.group_blocks = 0; f.list_blocks = 1; f.func_attr_id = 0u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 9u, 2u,
                "missing group block ref");

    /* Function paramattr reference wiring and deferred validation. */
    f = *base_fixture();
    add_group(&f, 1u, UINT32_MAX); attr_enum(cur_group(&f), 18u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 2u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 8u, 8u,
                "function attr list oob");

    f = *base_fixture();
    add_group(&f, 1u, UINT32_MAX); attr_enum(cur_group(&f), 18u);
    f.group_blocks = 1; f.list_blocks = 0; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 8u, 8u,
                "function attr list missing block");

    f = *base_fixture();
    f.group_blocks = 0; f.list_blocks = 0; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 8u, 8u,
                "function attr without blocks");

    /* Unknown record codes and legacy old entries. */
    f = *base_fixture();
    rec_ops1(&f.groups[f.ngroups++], 1u, 1u);
    f.group_blocks = 1; f.list_blocks = 1;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 10u, 1u,
                "group old entry");

    f = *base_fixture();
    rec_ops1(&f.groups[f.ngroups++], 99u, 1u);
    f.group_blocks = 1; f.list_blocks = 1;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, 10u, 99u,
                "group unknown record");

    f = *base_fixture();
    add_group(&f, 1u, 1u); attr_enum(cur_group(&f), 21u);
    rec_ops1(&f.lists[f.nlists++], 1u, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 0u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 9u, 1u,
                "list old entry");

    f = *base_fixture();
    add_group(&f, 1u, 1u); attr_enum(cur_group(&f), 21u);
    rec_ops1(&f.lists[f.nlists++], 99u, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 0u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, 9u, 99u,
                "list unknown record");
}

static void test_attr_token_validation(void)
{
    fixture_t f;
    uint64_t l1[1] = { 1u };

    /* Missing string terminators. */
    f = *base_fixture();
    add_group(&f, 1u, 1u);
    rec_push(cur_group(&f), 3u);
    rec_push(cur_group(&f), 'n'); rec_push(cur_group(&f), 'o');
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, 10u, 3u, "unterminated key");

    f = *base_fixture();
    add_group(&f, 1u, 1u);
    rec_push(cur_group(&f), 4u);
    rec_push(cur_group(&f), 'k'); rec_push(cur_group(&f), 0u);
    rec_push(cur_group(&f), 'v');
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, 10u, 3u, "unterminated value");

    f = *base_fixture();
    add_group(&f, 1u, 1u);
    rec_push(cur_group(&f), 3u); rec_push(cur_group(&f), 0u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, 10u, 3u, "empty key");

    /* Truncated enum/int token payloads. */
    f = *base_fixture();
    add_group(&f, 1u, 1u); rec_push(cur_group(&f), 0u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, 10u, 3u, "enum missing kind");

    f = *base_fixture();
    add_group(&f, 1u, 1u);
    rec_push(cur_group(&f), 1u); rec_push(cur_group(&f), 1u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, 10u, 3u, "int missing value");

    /* Invalid chars, overflowed token operands, unknown tags. */
    f = *base_fixture();
    add_group(&f, 1u, 1u);
    rec_push(cur_group(&f), 3u); rec_push(cur_group(&f), 0x1fu);
    rec_push(cur_group(&f), 0u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, 10u, 3u, "bad key char");

    f = *base_fixture();
    add_group(&f, 1u, 1u);
    attr_enum(cur_group(&f), (uint64_t)UINT32_MAX + 1u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, 10u, 3u, "enum kind overflow");

    f = *base_fixture();
    add_group(&f, 1u, 1u);
    attr_int(cur_group(&f), 1u, (uint64_t)UINT32_MAX + 1u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, 10u, 3u, "int value overflow");

    f = *base_fixture();
    add_group(&f, 1u, 1u);
    rec_push(cur_group(&f), 2u); rec_push(cur_group(&f), 1u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 10u, 3u,
                "unknown attr tag 2");

    f = *base_fixture();
    add_group(&f, 1u, 1u);
    rec_push(cur_group(&f), 5u); rec_push(cur_group(&f), 1u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 10u, 3u,
                "unknown attr tag 5");
}

static void test_budgets(void)
{
    fixture_t f;
    uint64_t l1[1] = { 1u };

    /* Over-budget attributes in one group. */
    f = *base_fixture();
    add_group(&f, 1u, 1u);
    for (uint32_t i = 0; i <= NVMTL_AIR_SEM_MAX_ATTR_GROUP_ATTRS; i++)
        attr_enum(cur_group(&f), 18u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 10u, 3u,
                "attributes over budget");

    /* Over-budget string lengths. */
    f = *base_fixture();
    add_group(&f, 1u, 1u);
    rec_push(cur_group(&f), 3u);
    for (uint32_t i = 0; i <= NVMTL_AIR_SEM_MAX_ATTR_STRING; i++)
        rec_push(cur_group(&f), 'a');
    rec_push(cur_group(&f), 0u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 10u, 3u,
                "key over budget");

    f = *base_fixture();
    add_group(&f, 1u, 1u);
    rec_push(cur_group(&f), 4u);
    rec_push(cur_group(&f), 'k'); rec_push(cur_group(&f), 0u);
    for (uint32_t i = 0; i <= NVMTL_AIR_SEM_MAX_ATTR_STRING; i++)
        rec_push(cur_group(&f), 'b');
    rec_push(cur_group(&f), 0u);
    add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 10u, 3u,
                "value over budget");

    /* Over-budget list operands. */
    f = *base_fixture();
    add_group(&f, 1u, 1u); attr_enum(cur_group(&f), 21u);
    rec_clear(&f.lists[f.nlists++], 2u);
    for (uint32_t i = 0; i <= NVMTL_AIR_SEM_MAX_ATTR_LIST; i++)
        rec_push(&f.lists[f.nlists - 1u], 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 1u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 9u, 2u,
                "list operands over budget");

    /* Over-budget group count/id and list record count. */
    f = *base_fixture();
    for (uint32_t i = 1; i <= NVMTL_AIR_SEM_MAX_ATTR_GROUPS + 1u; i++) {
        add_group(&f, i, UINT32_MAX);
        attr_enum(cur_group(&f), 18u);
    }
    f.group_blocks = 1; f.list_blocks = 0;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 10u, 3u,
                "group table over budget");

    f = *base_fixture();
    add_group(&f, 1u, UINT32_MAX); attr_enum(cur_group(&f), 18u);
    for (uint32_t i = 0; i <= NVMTL_AIR_SEM_MAX_ATTR_LISTS; i++)
        add_list(&f, l1, 1u);
    f.group_blocks = 1; f.list_blocks = 1; f.func_attr_id = 0u;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 9u, 2u,
                "list table over budget");
}

static void test_truncation_and_scan(void)
{
    fixture_t f;
    result_t res;
    static bw_t w;
    legal_function_attrs(&f);
    build_fixture(&w, &f);
    const size_t full = w.bit / 8u;
    CHECK(full > 20u);
    int prefix_ok = 0;
    for (size_t cut = 4u; cut < full; cut++) {
        nvmtl_air_decode_info_t info;
        nvmtl_air_sem_module_t mod;
        nvmtl_air_decode_error_t err;
        memset(&info, 0, sizeof info);
        memset(&mod, 0, sizeof mod);
        memset(&err, 0, sizeof err);
        const int rc = nvmtl_air_decode_semantic(w.buf, cut, &info, &mod, &err);
        g_checks++;
        if (rc == NVMTL_AIR_DECODE_OK) {
            prefix_ok++;
            if (prefix_ok <= 3)
                fprintf(stderr, "FAIL truncation prefix %zu/%zu decoded OK\n",
                        cut, full);
            g_failures++;
        }
        if (err.status == NVMTL_AIR_DECODE_OK) {
            fprintf(stderr, "FAIL truncation prefix %zu err status OK\n", cut);
            g_failures++;
        }
    }
    /* Structural scan keeps its documented fail-closed boundary (first
     * non-BLOCKINFO record is the module version, never skipped). */
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    memset(&info, 0, sizeof info);
    memset(&err, 0, sizeof err);
    const int src = nvmtl_air_decode_scan(w.buf, full, &info, &err);
    CHECK_EQ(src, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD);
    CHECK_EQ(err.block_id, 8u);
    CHECK_EQ(err.record_code, 1u);

    /* Exact fixture still decodes through the semantic API. */
    CHECK_EQ(run_fixture(&f, &res), NVMTL_AIR_DECODE_OK);
}

int main(void)
{
    test_positive();
    test_negative_records();
    test_attr_token_validation();
    test_budgets();
    test_truncation_and_scan();
    if (g_failures) {
        fprintf(stderr, "test_air_decode_paramattr: %d failure(s) in %d checks\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_air_decode_paramattr: OK (%d checks; strictly CPU-only, "
           "hand-authored binary fixtures)\n", g_checks);
    return 0;
}
