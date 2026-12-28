/*
 * NullArc - Item 447 CPU-only gateway METADATA-type guard tests.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hand-authored bitcode fixtures (test-local bit writer, no LLVM tools).
 * The positive fixture adds an unreferenced METADATA type declaration to the
 * existing Item 325 constant-fragment shape; candidate447 must accept exactly
 * that unreferenced declaration, while the old item440 baseline rejects it at
 * GUARD_TYPE. Every negative keeps the declaration referenced or malformed and
 * must fail closed.
 */
#include "nvmtl_air_gateway.h"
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
    const long long _a = (long long)(a), _b = (long long)(b); \
    g_checks++; \
    if (_a != _b) { \
        fprintf(stderr, "FAIL %s:%d: %s=%lld != %s=%lld\n", \
                __FILE__, __LINE__, #a, _a, #b, _b); \
        g_failures++; \
    } \
} while (0)

/* ---- independent bitcode writer ---- */
typedef struct { uint8_t buf[16384]; size_t bit; } bw_t;
typedef struct { size_t lenpos; size_t body; unsigned width; } blk_t;

static void bw_init(bw_t *w) { memset(w, 0, sizeof *w); }
static void bw_put(bw_t *w, uint64_t v, unsigned n)
{
    if (w->bit + n > (size_t)sizeof(w->buf) * 8u) { g_failures++; return; }
    for (unsigned i = 0; i < n; i++) {
        const size_t b = w->bit++;
        if ((v >> i) & 1u) w->buf[b >> 3] |= (uint8_t)(1u << (b & 7u));
    }
}
static void bw_vbr(bw_t *w, uint64_t v, unsigned width)
{
    const unsigned db = width - 1u;
    const uint64_t mask = ((uint64_t)1u << db) - 1u;
    for (;;) {
        uint64_t chunk = v & mask;
        v >>= db;
        if (v) chunk |= (uint64_t)1u << db;
        bw_put(w, chunk, width);
        if (!v) break;
    }
}
static void bw_align32(bw_t *w) { while (w->bit & 31u) bw_put(w, 0, 1u); }
static void bw_poke32(bw_t *w, size_t bitpos, uint32_t v)
{
    if (bitpos & 31u) { g_failures++; return; }
    const size_t off = bitpos >> 3;
    if (off + 4u > sizeof(w->buf)) { g_failures++; return; }
    for (unsigned i = 0; i < 4u; i++) w->buf[off + i] = (uint8_t)(v >> (8u * i));
}
static void bw_raw_magic(bw_t *w) { bw_put(w, NVMTL_AIR_DECODE_RAW_MAGIC, 32u); }
static blk_t bw_begin(bw_t *w, unsigned parent_width, uint32_t block_id, unsigned new_width)
{
    blk_t b;
    b.width = new_width;
    bw_put(w, 1u, parent_width);
    bw_vbr(w, block_id, 8u);
    bw_vbr(w, new_width, 4u);
    bw_align32(w);
    b.lenpos = w->bit;
    b.body = w->bit + 32u;
    bw_put(w, 0u, 32u);
    return b;
}
static void bw_end(bw_t *w, blk_t b)
{
    bw_put(w, 0u, b.width);
    bw_align32(w);
    bw_poke32(w, b.lenpos, (uint32_t)((w->bit - b.body) / 32u));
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

/* ---- fixture spec ---- */
#define MAX_TYPES 12
#define MAX_CONST 16
#define MAX_MD 48
#define MAX_MD_OPS 16
#define MAX_PARAMS 4

enum { TK_VOID, TK_INT, TK_FLOAT, TK_PTR, TK_VEC, TK_FUNC, TK_METADATA, TK_PTR_TYPED };
enum { CK_INT, CK_NULL, CK_FLOAT, CK_VEC };
enum { MDK_STR = 1, MDK_VAL = 2, MDK_NODE = 3, MDK_NAME = 4, MDK_NAMED = 10 };

typedef struct {
    uint8_t kind;
    uint32_t bits;
    uint32_t as;
    uint32_t ret;
    uint32_t nparams;
    uint32_t params[MAX_PARAMS];
    uint32_t elem;
    uint32_t count;
} ty_t;

typedef struct {
    uint8_t kind;
    uint32_t ty;
    int64_t sval;
    uint64_t bits;
    uint32_t lane_count;
    uint64_t abs_id[4];
} cn_t;

typedef struct {
    uint8_t kind;
    const char *str;
    uint32_t ty, vid;
    int32_t ops[MAX_MD_OPS];
    uint32_t nops;
} md_t;

typedef struct {
    const char *name;
    const char *triple;
    uint32_t linkage;
    ty_t types[MAX_TYPES];
    int ntypes;
    int fn_ty;
    cn_t mconst[MAX_CONST];
    int nmconst;
    cn_t fconst[MAX_CONST];
    int nfconst;
    int ret_kind;
    uint32_t ret_const;
    md_t md[MAX_MD];
    int nmd;
    int emit_metadata;
    int emit_function;
    int bad_type_code;
    int bad_type_ref;
} spec_t;

typedef struct { uint8_t data[16384]; size_t size; } fixture_t;

static int ty_add(spec_t *s, ty_t t)
{
    if (s->ntypes >= MAX_TYPES) { g_failures++; return 0; }
    s->types[s->ntypes] = t;
    return s->ntypes++;
}
static int ty_void(spec_t *s)
{
    ty_t t; memset(&t, 0, sizeof t); t.kind = TK_VOID; return ty_add(s, t);
}
static int ty_i32(spec_t *s)
{
    ty_t t; memset(&t, 0, sizeof t); t.kind = TK_INT; t.bits = 32; return ty_add(s, t);
}
static int ty_f32(spec_t *s)
{
    ty_t t; memset(&t, 0, sizeof t); t.kind = TK_FLOAT; return ty_add(s, t);
}
static int ty_vec(spec_t *s, uint32_t elem, uint32_t count)
{
    ty_t t; memset(&t, 0, sizeof t); t.kind = TK_VEC; t.elem = elem; t.count = count;
    return ty_add(s, t);
}
static int ty_func(spec_t *s, uint32_t ret, const uint32_t *params, uint32_t np)
{
    ty_t t; memset(&t, 0, sizeof t); t.kind = TK_FUNC; t.ret = ret; t.nparams = np;
    for (uint32_t i = 0; i < np; i++) t.params[i] = params[i];
    return ty_add(s, t);
}
static int ty_metadata(spec_t *s)
{
    ty_t t; memset(&t, 0, sizeof t); t.kind = TK_METADATA; return ty_add(s, t);
}

static cn_t *const_add(cn_t *arr, int *n, uint8_t kind, uint32_t ty)
{
    if (*n >= MAX_CONST) { g_failures++; return &arr[0]; }
    cn_t *c = &arr[(*n)++];
    memset(c, 0, sizeof *c);
    c->kind = kind; c->ty = ty;
    return c;
}
static void mconst_int(spec_t *s, uint32_t ty, int64_t v)
{
    cn_t *c = const_add(s->mconst, &s->nmconst, CK_INT, ty);
    c->sval = v;
}
static void fconst_float(spec_t *s, uint32_t ty, uint64_t bits)
{
    cn_t *c = const_add(s->fconst, &s->nfconst, CK_FLOAT, ty);
    c->bits = bits;
}
static void fconst_vec(spec_t *s, uint32_t ty, const uint64_t *abs_id, uint32_t n)
{
    cn_t *c = const_add(s->fconst, &s->nfconst, CK_VEC, ty);
    c->lane_count = n;
    for (uint32_t i = 0; i < n && i < 4u; i++) c->abs_id[i] = abs_id[i];
}
static int md_next(spec_t *s)
{
    if (s->nmd >= MAX_MD) { g_failures++; return 0; }
    return s->nmd++;
}
static int md_str(spec_t *s, const char *str)
{
    int i = md_next(s); s->md[i].kind = MDK_STR; s->md[i].str = str; return i;
}
static int md_val(spec_t *s, uint32_t ty, uint32_t vid)
{
    int i = md_next(s); s->md[i].kind = MDK_VAL; s->md[i].ty = ty; s->md[i].vid = vid; return i;
}
static int md_node(spec_t *s, const int32_t *ops, uint32_t n)
{
    if (n > MAX_MD_OPS) { g_failures++; n = MAX_MD_OPS; }
    int i = md_next(s);
    s->md[i].kind = MDK_NODE; s->md[i].nops = n;
    for (uint32_t j = 0; j < n; j++) s->md[i].ops[j] = ops[j];
    return i;
}
static int md_name(spec_t *s, const char *name)
{
    int i = md_next(s); s->md[i].kind = MDK_NAME; s->md[i].str = name; return i;
}
static int md_named(spec_t *s, int ref)
{
    int i = md_next(s);
    s->md[i].kind = MDK_NAMED; s->md[i].nops = 1; s->md[i].ops[0] = ref;
    return i;
}

static void emit_type_block(bw_t *w, const spec_t *s)
{
    blk_t b = bw_begin(w, 2u, 17u, 2u);
    uint64_t one[1] = { (uint64_t)s->ntypes };
    bw_rec(w, 2u, 1u, one, 1u);
    for (int i = 0; i < s->ntypes; i++) {
        const ty_t *t = &s->types[i];
        uint64_t ops[8];
        memset(ops, 0, sizeof ops);
        uint32_t n = 0, code = 0;
        switch (t->kind) {
        case TK_VOID: code = 2u; break;
        case TK_FLOAT: code = 3u; break;
        case TK_INT: code = 7u; ops[n++] = t->bits; break;
        case TK_PTR: code = 25u; ops[n++] = t->as; break;
        case TK_VEC: code = 12u; ops[n++] = t->count; ops[n++] = t->elem; break;
        case TK_FUNC:
            code = 21u;
            ops[n++] = 0u;
            ops[n++] = t->ret;
            for (uint32_t p = 0; p < t->nparams; p++) ops[n++] = t->params[p];
            break;
        case TK_METADATA: code = 16u; break;
        case TK_PTR_TYPED: code = 8u; ops[n++] = t->elem; ops[n++] = t->as; break;
        default: g_failures++; break;
        }
        if (s->bad_type_code == i) code = 99u;
        if (s->bad_type_ref == i) {
            code = 8u; /* legacy pointer [pointee, addrspace] */
            ops[0] = 99u; ops[1] = 0u; n = 2u;
        }
        bw_rec(w, 2u, code, ops, n);
    }
    bw_end(w, b);
}

static uint64_t encode_signed(int64_t v)
{
    if (v >= 0) return ((uint64_t)v) << 1;
    if (v == INT64_MIN) return 1u;
    return (((uint64_t)(-v)) << 1) | 1u;
}

static void emit_const_block(bw_t *w, const spec_t *s, const cn_t *arr, int n)
{
    blk_t b = bw_begin(w, 2u, 11u, 2u);
    int cur_ty = -1;
    for (int i = 0; i < n; i++) {
        const cn_t *c = &arr[i];
        if ((int)c->ty != cur_ty) {
            uint64_t ops[1] = { c->ty };
            bw_rec(w, 2u, 1u, ops, 1u);
            cur_ty = (int)c->ty;
        }
        uint64_t ops[4];
        memset(ops, 0, sizeof ops);
        switch (c->kind) {
        case CK_INT:
            ops[0] = encode_signed(c->sval);
            bw_rec(w, 2u, 4u, ops, 1u);
            break;
        case CK_NULL:
            bw_rec(w, 2u, 2u, NULL, 0u);
            break;
        case CK_FLOAT:
            ops[0] = c->bits;
            bw_rec(w, 2u, 6u, ops, 1u);
            break;
        case CK_VEC: {
            uint32_t nops = c->lane_count;
            if (nops == 0u) nops = s->types[c->ty].count;
            for (uint32_t j = 0; j < nops && j < 4u; j++) ops[j] = c->abs_id[j];
            bw_rec(w, 2u, 7u, ops, nops);
            break;
        }
        default: g_failures++; break;
        }
    }
    bw_end(w, b);
}

static void emit_function_record(bw_t *w, const spec_t *s)
{
    uint64_t ops[19];
    memset(ops, 0, sizeof ops);
    ops[0] = 0u;
    ops[1] = (uint64_t)strlen(s->name);
    ops[2] = (uint64_t)s->fn_ty;
    ops[5] = s->linkage;
    bw_rec(w, 2u, 8u, ops, 19u);
}

static void emit_metadata_block(bw_t *w, const spec_t *s)
{
    blk_t b = bw_begin(w, 2u, 15u, 2u);
    for (int i = 0; i < s->nmd; i++) {
        const md_t *m = &s->md[i];
        switch (m->kind) {
        case MDK_STR:
            bw_rec_chars(w, 2u, 1u, m->str ? m->str : "");
            break;
        case MDK_VAL: {
            uint64_t ops[2] = { m->ty, m->vid };
            bw_rec(w, 2u, 2u, ops, 2u);
            break;
        }
        case MDK_NODE: {
            uint64_t ops[MAX_MD_OPS];
            for (uint32_t j = 0; j < m->nops; j++)
                ops[j] = (m->ops[j] < 0) ? 0u : (uint64_t)m->ops[j] + 1u;
            bw_rec(w, 2u, 3u, ops, m->nops);
            break;
        }
        case MDK_NAME:
            bw_rec_chars(w, 2u, 4u, m->str ? m->str : "");
            break;
        case MDK_NAMED: {
            uint64_t ops[1] = { (uint64_t)m->ops[0] };
            bw_rec(w, 2u, 10u, ops, 1u);
            break;
        }
        default: g_failures++; break;
        }
    }
    bw_end(w, b);
}

static void emit_function_block(bw_t *w, const spec_t *s)
{
    blk_t b = bw_begin(w, 2u, 12u, 2u);
    uint64_t nb[1] = { 1u };
    bw_rec(w, 2u, 1u, nb, 1u);
    if (s->nfconst > 0) emit_const_block(w, s, s->fconst, s->nfconst);
    uint64_t rel = 0;
    uint32_t nret = 0;
    if (s->ret_kind == 1) {
        rel = (uint64_t)s->nfconst - s->ret_const;
        nret = 1;
    }
    bw_rec(w, 2u, 10u, nret ? &rel : NULL, nret);
    bw_end(w, b);
}

static void emit_strtab_block(bw_t *w, const char *name)
{
    blk_t b = bw_begin(w, 2u, 23u, 3u);
    bw_put(w, 2u, 3u);
    bw_vbr(w, 2u, 5u);
    bw_put(w, 1u, 1u); bw_vbr(w, 1u, 8u);
    bw_put(w, 0u, 1u); bw_put(w, 5u, 3u);
    const size_t n = strlen(name);
    bw_put(w, 4u, 3u);
    bw_vbr(w, (uint64_t)n, 6u);
    bw_align32(w);
    for (size_t i = 0; i < n; i++) bw_put(w, (unsigned char)name[i], 8u);
    bw_align32(w);
    bw_end(w, b);
}

static void build_fixture(const spec_t *s, fixture_t *fx)
{
    bw_t w;
    bw_init(&w);
    bw_raw_magic(&w);
    blk_t mod = bw_begin(&w, 2u, 8u, 2u);
    uint64_t ver[1] = { 2u };
    bw_rec(&w, 2u, 1u, ver, 1u);
    if (s->triple) bw_rec_chars(&w, 2u, 2u, s->triple);
    emit_type_block(&w, s);
    emit_function_record(&w, s);
    if (s->nmconst > 0) emit_const_block(&w, s, s->mconst, s->nmconst);
    if (s->emit_metadata) emit_metadata_block(&w, s);
    if (s->emit_function) emit_function_block(&w, s);
    bw_end(&w, mod);
    emit_strtab_block(&w, s->name);
    const size_t bytes = w.bit / 8u;
    memcpy(fx->data, w.buf, bytes);
    fx->size = bytes;
}

/* Metadata type insertion modes. */
enum {
    MT_NONE = 0,
    MT_UNREFERENCED = 1,      /* positive: dead METADATA declaration */
    MT_FUNC_PARAM = 2,        /* negative: intrinsic-style void(metadata) type */
    MT_FUNC_RETURN = 3,       /* negative: void(metadata) style return */
    MT_POINTER = 4,           /* negative: pointer to metadata */
    MT_UNKNOWN_TYPE = 5,      /* negative: unknown TYPE code 99 */
    MT_BAD_TYPE_REF = 6,      /* negative: out-of-range pointer pointee */
    MT_VECTOR = 7,            /* negative: vector element metadata */
    MT_MDVALUE = 8            /* negative: metadata VALUE record of metadata type */
};

static void make_fragment_case(spec_t *s, const char *name, int mode)
{
    memset(s, 0, sizeof *s);
    s->bad_type_code = -1;
    s->bad_type_ref = -1;
    s->name = name;
    s->triple = "air64_v28-apple-macosx26.7.0";
    s->emit_metadata = 1;
    s->emit_function = 1;
    s->linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    (void)ty_void(s);
    int t_i32 = ty_i32(s);
    int t_f32 = ty_f32(s);
    int t_vec = ty_vec(s, (uint32_t)t_f32, 4u);
    s->fn_ty = ty_func(s, (uint32_t)t_vec, NULL, 0u);
    mconst_int(s, (uint32_t)t_i32, 0);
    fconst_float(s, (uint32_t)t_f32, 0x3DCCCCCDull);
    fconst_float(s, (uint32_t)t_f32, 0x3F000000ull);
    fconst_float(s, (uint32_t)t_f32, 0x3E800000ull);
    fconst_float(s, (uint32_t)t_f32, 0x3F800000ull);
    static const uint64_t kAbs[4] = { 2u, 3u, 4u, 5u };
    fconst_vec(s, (uint32_t)t_vec, kAbs, 4u);
    s->ret_kind = 1;
    s->ret_const = (uint32_t)(s->nfconst - 1);

    uint32_t md_ty = 0u; /* metadata type index when emitted */
    if (mode != MT_NONE) {
        if (mode == MT_UNKNOWN_TYPE) {
            md_ty = (uint32_t)ty_metadata(s);
            int bad = ty_add(s, (ty_t){ .kind = TK_VOID });
            s->bad_type_code = bad;
        } else if (mode == MT_FUNC_PARAM) {
            md_ty = (uint32_t)ty_metadata(s);
            uint32_t px[1] = { md_ty };
            (void)ty_func(s, 0u, px, 1u);
        } else if (mode == MT_FUNC_RETURN) {
            md_ty = (uint32_t)ty_metadata(s);
            (void)ty_func(s, md_ty, NULL, 0u);
        } else if (mode == MT_POINTER) {
            md_ty = (uint32_t)ty_metadata(s);
            (void)ty_add(s, (ty_t){ .kind = TK_PTR_TYPED, .elem = md_ty, .as = 0u });
        } else if (mode == MT_BAD_TYPE_REF) {
            md_ty = (uint32_t)ty_metadata(s);
            int idx = ty_add(s, (ty_t){ .kind = TK_PTR_TYPED, .elem = 99u, .as = 0u });
            s->bad_type_ref = idx;
        } else if (mode == MT_VECTOR) {
            md_ty = (uint32_t)ty_metadata(s);
            (void)ty_vec(s, md_ty, 4u);
        } else if (mode == MT_MDVALUE) {
            md_ty = (uint32_t)ty_metadata(s);
            (void)md_val(s, md_ty, 0u);
        } else {
            md_ty = (uint32_t)ty_metadata(s);
        }
    }
    (void)md_ty;

    uint32_t m_rt = (uint32_t)md_str(s, "air.render_target");
    uint32_t m_tk = (uint32_t)md_str(s, "air.arg_type_name");
    uint32_t m_f4 = (uint32_t)md_str(s, "float4");
    uint32_t m_zero = (uint32_t)md_val(s, (uint32_t)t_i32, 1u);
    int32_t leaf_ops[4] = { (int32_t)m_rt, (int32_t)m_zero, (int32_t)m_tk, (int32_t)m_f4 };
    uint32_t m_leaf = (uint32_t)md_node(s, leaf_ops, 4u);
    uint32_t m_outputs = (uint32_t)md_node(s, (int32_t[]){ (int32_t)m_leaf }, 1u);
    uint32_t m_inputs = (uint32_t)md_node(s, NULL, 0u);
    uint32_t m_fn = (uint32_t)md_val(s, (uint32_t)s->fn_ty, 0u);
    int32_t entry_ops[3] = { (int32_t)m_fn, (int32_t)m_outputs, (int32_t)m_inputs };
    uint32_t m_entry = (uint32_t)md_node(s, entry_ops, 3u);
    (void)md_name(s, "air.fragment");
    (void)md_named(s, (int)m_entry);
}

static int run_gateway(const fixture_t *fx, uint32_t stage, const char *entry,
                       nvmtl_air_gateway_result_t *res, nvmtl_air_gateway_diag_t *diag)
{
    memset(res, 0, sizeof *res);
    memset(diag, 0, sizeof *diag);
    return nullarc_air_gateway_bytes_to_text(fx->data, fx->size, stage, entry,
                                             NULL, 0u, res, diag);
}

int main(void)
{
    spec_t s;
    fixture_t fx;
    nvmtl_air_gateway_result_t res;
    nvmtl_air_gateway_diag_t diag;

    /* Positive: unreferenced METADATA declaration passes candidate447 and
     * produces the canonical fragment text. */
    make_fragment_case(&s, "item447_ps_meta", MT_UNREFERENCED);
    build_fixture(&s, &fx);
    int rc = run_gateway(&fx, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                         "item447_ps_meta", &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(diag.status, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_OK);
    CHECK(res.text != NULL);
    CHECK(res.text_len > 0u);
    if (res.text) CHECK(strstr(res.text, "define <4 x float> @item447_ps_meta()") != NULL);
    nullarc_air_gateway_free(&res);

    /* Same fixture on the default/old path without metadata type still passes. */
    make_fragment_case(&s, "item447_ps_plain", MT_NONE);
    build_fixture(&s, &fx);
    rc = run_gateway(&fx, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                     "item447_ps_plain", &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_OK);
    nullarc_air_gateway_free(&res);

    /* Wrong stage/entry must fail closed (stage mismatch). */
    make_fragment_case(&s, "item447_ps_meta", MT_UNREFERENCED);
    build_fixture(&s, &fx);
    rc = run_gateway(&fx, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                     "item447_ps_meta", &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(diag.status, NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_STAGE);
    nullarc_air_gateway_free(&res);

    /* Referenced metadata type: decoder accepts void(metadata) function type,
     * gateway must reject the type-table reference with GUARD_TYPE. */
    make_fragment_case(&s, "item447_bad_ref", MT_FUNC_PARAM);
    build_fixture(&s, &fx);
    rc = run_gateway(&fx, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                     "item447_bad_ref", &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_TYPE);
    CHECK_EQ(diag.decode_status, 0);
    nullarc_air_gateway_free(&res);

    /* Metadata function return / pointer reference must fail closed at decode. */
    make_fragment_case(&s, "item447_bad_ret", MT_FUNC_RETURN);
    build_fixture(&s, &fx);
    rc = run_gateway(&fx, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                     "item447_bad_ret", &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK(diag.decode_status < 0);
    nullarc_air_gateway_free(&res);

    make_fragment_case(&s, "item447_bad_ptr", MT_POINTER);
    build_fixture(&s, &fx);
    rc = run_gateway(&fx, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                     "item447_bad_ptr", &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK(diag.decode_status < 0);
    nullarc_air_gateway_free(&res);

    /* Unknown type code and out-of-range type reference fail at decode. */
    make_fragment_case(&s, "item447_bad_code", MT_UNKNOWN_TYPE);
    build_fixture(&s, &fx);
    rc = run_gateway(&fx, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                     "item447_bad_code", &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK(diag.decode_status < 0);
    nullarc_air_gateway_free(&res);

    make_fragment_case(&s, "item447_bad_oob", MT_BAD_TYPE_REF);
    build_fixture(&s, &fx);
    rc = run_gateway(&fx, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                     "item447_bad_oob", &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK(diag.decode_status < 0);
    nullarc_air_gateway_free(&res);

    make_fragment_case(&s, "item447_bad_vec", MT_VECTOR);
    build_fixture(&s, &fx);
    rc = run_gateway(&fx, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                     "item447_bad_vec", &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK(diag.decode_status < 0);
    nullarc_air_gateway_free(&res);

    make_fragment_case(&s, "item447_bad_mdval", MT_MDVALUE);
    build_fixture(&s, &fx);
    rc = run_gateway(&fx, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                     "item447_bad_mdval", &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK(diag.decode_status < 0);
    nullarc_air_gateway_free(&res);

    printf("test_item447_gateway_metadata_type: %d checks, %d failures\n",
           g_checks, g_failures);
    if (g_failures == 0) printf("test_item447_gateway_metadata_type: OK\n");
    return g_failures == 0 ? 0 : 1;
}
