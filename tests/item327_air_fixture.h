/*
 * NullArc - Item 327 shared original hand-authored interpolated vertex-color
 * VS / PS AIR bitcode fixtures. SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * All fixtures are original fixed-shape version-2 LLVM bitcode emitted by the
 * test-local writer below (no LLVM tools, no real Apple AIR binary). The
 * vertex fixture reads an interleaved 32-byte vertex (float4 clip-space
 * position + float4 vertex color) indexed by air.vertex_id, builds the
 * <{ <4 x float>, <4 x float> }> output aggregate with insertvalue and exports
 * position + one user varying; the fragment fixture consumes one
 * perspective-center float4 fragment input and returns it to RT0. Shapes
 * mirror the strict gateway subset only.
 */
#ifndef ITEM327_AIR_FIXTURE_H
#define ITEM327_AIR_FIXTURE_H

#include "nvmtl_air_decode.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks;
static int g_failures;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

#define CHECK_EQ(a, b) do { \
    long long _a = (long long)(a), _b = (long long)(b); \
    g_checks++; \
    if (_a != _b) { \
        fprintf(stderr, "FAIL %s:%d: %s=%lld != %s=%lld\n", \
                __FILE__, __LINE__, #a, _a, #b, _b); \
        g_failures++; \
    } \
} while (0)

#define CHECK_STR(a, b) do { \
    const char *_a = (a), *_b = (b); \
    g_checks++; \
    if (!_a || !_b || strcmp(_a, _b) != 0) { \
        fprintf(stderr, "FAIL %s:%d: %s='%s' != %s='%s'\n", __FILE__, __LINE__, #a, \
                _a ? _a : "(null)", #b, _b ? _b : "(null)"); \
        g_failures++; \
    } \
} while (0)

#define CHECK_HAS(hay, needle) do { \
    const char *_h = (hay); \
    g_checks++; \
    if (!_h || !strstr(_h, needle)) { \
        fprintf(stderr, "FAIL %s:%d: missing '%s' in '%s'\n", __FILE__, __LINE__, \
                needle, _h ? _h : "(null)"); \
        g_failures++; \
    } \
} while (0)

/* ---- independent LLVM bitcode writer (original, no LLVM code) ---- */
typedef struct { uint8_t buf[131072]; size_t bit; } bw_t;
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

/* ---- fixture specification (original fixed bitcode shapes) ---- */
#define MAX_TYPES 15
#define MAX_CONST 16
#define MAX_MD 96
#define MAX_MD_OPS 18
#define MAX_PARAMS 9
#define MAX_INST 64
#define MAX_INST_OPS 13

enum { TK_VOID, TK_INT, TK_PTR, TK_FLOAT, TK_VEC, TK_STRUCT, TK_FUNC, TK_ARRAY, TK_TYPED_PTR };
enum { CK_INT, CK_NULL, CK_FLOAT, CK_VEC, CK_DATA, CK_UNDEF };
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
    uint32_t fields[4];
} ty_t;

typedef struct {
    uint32_t code;
    uint64_t ops[MAX_INST_OPS];
    uint32_t nops;
} in_t;

typedef struct {
    uint8_t kind;
    uint32_t ty;
    int64_t sval;
    uint64_t bits;
    uint32_t lanes[4];
    uint32_t lane_count;
    int use_abs;
    uint64_t abs_id[4];
    uint64_t data[4];
    uint32_t data_count;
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
    const char *datalayout;
    uint32_t linkage;
    ty_t types[MAX_TYPES];
    int ntypes;
    int fn_ty;
    cn_t mconst[MAX_CONST];
    int nmconst;
    cn_t fconst[MAX_CONST];
    int nfconst;
    in_t insts[MAX_INST];
    int ninst;
    int ret_kind;        /* 1 function constant, 2 relative value operand */
    uint32_t ret_const;
    uint32_t ret_rel;
    md_t md[MAX_MD];
    int nmd;
    int emit_metadata;
    int indexed_metadata;
    int emit_function;
    int strtab_mode;
} spec_t;

typedef struct { uint8_t data[131072]; size_t size; } fixture_t;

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
static int ty_i64(spec_t *s)
{
    ty_t t; memset(&t, 0, sizeof t); t.kind = TK_INT; t.bits = 64; return ty_add(s, t);
}
static int ty_f32(spec_t *s)
{
    ty_t t; memset(&t, 0, sizeof t); t.kind = TK_FLOAT; t.bits = 32; return ty_add(s, t);
}
static int ty_ptr(spec_t *s, uint32_t as)
{
    ty_t t; memset(&t, 0, sizeof t); t.kind = TK_PTR; t.as = as; return ty_add(s, t);
}
static int ty_vec(spec_t *s, uint32_t elem, uint32_t count)
{
    ty_t t; memset(&t, 0, sizeof t); t.kind = TK_VEC; t.elem = elem; t.count = count;
    return ty_add(s, t);
}
static int ty_struct(spec_t *s, uint32_t f0, uint32_t f1)
{
    ty_t t; memset(&t, 0, sizeof t); t.kind = TK_STRUCT; t.count = 2u;
    t.fields[0] = f0; t.fields[1] = f1;
    return ty_add(s, t);
}
static int ty_func(spec_t *s, uint32_t ret, const uint32_t *params, uint32_t np)
{
    ty_t t; memset(&t, 0, sizeof t); t.kind = TK_FUNC; t.ret = ret; t.nparams = np;
    for (uint32_t i = 0; i < np; i++) t.params[i] = params[i];
    return ty_add(s, t);
}

static cn_t *const_add(cn_t *arr, int *n, uint8_t kind, uint32_t ty)
{
    if (*n >= MAX_CONST) { g_failures++; return &arr[0]; }
    cn_t *c = &arr[(*n)++];
    memset(c, 0, sizeof *c);
    c->kind = kind;
    c->ty = ty;
    return c;
}
static void mconst_int(spec_t *s, uint32_t ty, int64_t v)
{
    cn_t *c = const_add(s->mconst, &s->nmconst, CK_INT, ty);
    c->sval = v;
}
static void fconst_undef(spec_t *s, uint32_t ty)
{
    (void)const_add(s->fconst, &s->nfconst, CK_UNDEF, ty);
}
static void __attribute__((unused)) fconst_float(spec_t *s, uint32_t ty, uint64_t bits)
{
    cn_t *c = const_add(s->fconst, &s->nfconst, CK_FLOAT, ty);
    c->bits = bits;
}
static void __attribute__((unused)) fconst_vec(spec_t *s, uint32_t ty, const uint64_t *abs_id, uint32_t n)
{
    cn_t *c = const_add(s->fconst, &s->nfconst, CK_VEC, ty);
    c->lane_count = n;
    c->use_abs = 1;
    for (uint32_t i = 0; i < n && i < 4u; i++) c->abs_id[i] = abs_id[i];
}

static int md_next(spec_t *s)
{
    if (s->nmd >= MAX_MD) { g_failures++; return 0; }
    return s->nmd++;
}
static int md_str(spec_t *s, const char *str)
{
    int i = md_next(s);
    s->md[i].kind = MDK_STR;
    s->md[i].str = str;
    return i;
}
static int md_val(spec_t *s, uint32_t ty, uint32_t vid)
{
    int i = md_next(s);
    s->md[i].kind = MDK_VAL;
    s->md[i].ty = ty;
    s->md[i].vid = vid;
    return i;
}
static int md_node(spec_t *s, const int32_t *ops, uint32_t n)
{
    if (n > MAX_MD_OPS) { g_failures++; n = MAX_MD_OPS; }
    int i = md_next(s);
    s->md[i].kind = MDK_NODE;
    s->md[i].nops = n;
    for (uint32_t j = 0; j < n; j++) s->md[i].ops[j] = ops[j];
    return i;
}

static void emit_type_block(bw_t *w, const spec_t *s)
{
    blk_t b = bw_begin(w, 2u, 17u, 2u);
    uint64_t one[1] = { (uint64_t)s->ntypes };
    bw_rec(w, 2u, 1u, one, 1u);
    for (int i = 0; i < s->ntypes; i++) {
        const ty_t *t = &s->types[i];
        uint64_t ops[2u + MAX_PARAMS];
        memset(ops, 0, sizeof ops);
        uint32_t n = 0, code = 0;
        switch (t->kind) {
        case TK_VOID: code = 2u; break;
        case TK_FLOAT: code = 3u; break;
        case TK_INT: code = 7u; ops[n++] = t->bits; break;
        case TK_PTR: code = 25u; ops[n++] = t->as; break;
        case TK_TYPED_PTR: code = 8u; ops[n++] = t->elem; ops[n++] = t->as; break;
        case TK_VEC: code = 12u; ops[n++] = t->count; ops[n++] = t->elem; break;
        case TK_ARRAY: code = 11u; ops[n++] = t->count; ops[n++] = t->elem; break;
        case TK_STRUCT:
            /* Canonical LLVM STRUCT_ANON encoding: [packed, field types...],
             * without a non-canonical field-count prefix. */
            code = 18u;
            ops[n++] = t->bits; /* packed flag */
            for (uint32_t f = 0; f < t->count && f < 4u; f++) ops[n++] = t->fields[f];
            break;
        case TK_FUNC:
            code = 21u;
            ops[n++] = 0u;
            ops[n++] = t->ret;
            for (uint32_t p = 0; p < t->nparams; p++) ops[n++] = t->params[p];
            break;
        default: g_failures++; break;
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
    (void)s;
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
        case CK_UNDEF:
            bw_rec(w, 2u, 3u, NULL, 0u);
            break;
        case CK_FLOAT:
            ops[0] = c->bits;
            bw_rec(w, 2u, 6u, ops, 1u);
            break;
        case CK_VEC: {
            uint32_t nops = c->lane_count;
            if (nops == 0u) nops = s->types[c->ty].count;
            for (uint32_t j = 0; j < nops && j < 4u; j++)
                ops[j] = c->use_abs ? c->abs_id[j] : c->lanes[j];
            bw_rec(w, 2u, 7u, ops, nops);
            break;
        }
        case CK_DATA: {
            uint32_t nops = c->data_count;
            if (nops == 0u) nops = s->types[c->ty].count;
            for (uint32_t j = 0; j < nops && j < 4u; j++) ops[j] = c->data[j];
            bw_rec(w, 2u, 22u, ops, nops);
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

static void emit_metadata_record(bw_t *w, unsigned width, const md_t *m)
{
    switch (m->kind) {
    case MDK_STR:
        bw_rec_chars(w, width, 1u, m->str ? m->str : "");
        break;
    case MDK_VAL: {
        uint64_t ops[2] = { m->ty, m->vid };
        bw_rec(w, width, 2u, ops, 2u);
        break;
    }
    case MDK_NODE: {
        uint64_t ops[MAX_MD_OPS];
        for (uint32_t j = 0; j < m->nops; j++)
            ops[j] = (m->ops[j] < 0) ? 0u : (uint64_t)m->ops[j] + 1u;
        bw_rec(w, width, 3u, ops, m->nops);
        break;
    }
    case MDK_NAME:
        bw_rec_chars(w, width, 4u, m->str ? m->str : "");
        break;
    case MDK_NAMED: {
        uint64_t ops[1] = { (uint64_t)m->ops[0] };
        bw_rec(w, width, 10u, ops, 1u);
        break;
    }
    default: g_failures++; break;
    }
}

static void emit_indexed_metadata(bw_t *w, const spec_t *s, unsigned width)
{
    /* Abbreviation 4 stores string lengths and bytes in a blob. */
    bw_put(w, 2u, width);
    bw_vbr(w, 4u, 5u);
    bw_put(w, 1u, 1u); bw_vbr(w, 35u, 8u);
    for (unsigned i = 0; i < 2u; i++) {
        bw_put(w, 0u, 1u); bw_put(w, 2u, 3u); bw_vbr(w, 6u, 5u);
    }
    bw_put(w, 0u, 1u); bw_put(w, 5u, 3u);

    /* Abbreviation 5 stores the deltas between metadata entry offsets. */
    bw_put(w, 2u, width);
    bw_vbr(w, 3u, 5u);
    bw_put(w, 1u, 1u); bw_vbr(w, 39u, 8u);
    bw_put(w, 0u, 1u); bw_put(w, 3u, 3u);
    bw_put(w, 0u, 1u); bw_put(w, 2u, 3u); bw_vbr(w, 6u, 5u);

    bw_t records;
    bw_init(&records);
    int index = 0;
    size_t string_bytes = 0;
    for (; index < s->nmd && s->md[index].kind == MDK_STR; index++) {
        const size_t len = strlen(s->md[index].str);
        bw_vbr(&records, len, 6u);
        string_bytes += len;
    }
    bw_align32(&records);
    const size_t header_bytes = records.bit / 8u;
    bw_put(w, 4u, width);
    bw_vbr(w, (unsigned)index, 6u);
    bw_vbr(w, header_bytes, 6u);
    bw_vbr(w, header_bytes + string_bytes, 6u);
    bw_align32(w);
    for (size_t i = 0; i < header_bytes; i++) bw_put(w, records.buf[i], 8u);
    for (int i = 0; i < index; i++) {
        for (const char *p = s->md[i].str; *p; p++) bw_put(w, (unsigned char)*p, 8u);
    }
    bw_align32(w);

    bw_init(&records);
    size_t previous = 0;
    uint64_t deltas[MAX_MD];
    unsigned count = 0;
    for (; index < s->nmd && s->md[index].kind != MDK_NAME; index++) {
        deltas[count++] = records.bit - previous;
        previous = records.bit;
        emit_metadata_record(&records, width, &s->md[index]);
    }
    bw_rec(w, width, 38u, (uint64_t[]){records.bit, 0}, 2u);
    for (size_t i = 0; i < records.bit; i++)
        bw_put(w, (records.buf[i >> 3] >> (i & 7u)) & 1u, 1u);
    bw_put(w, 5u, width);
    bw_vbr(w, count, 6u);
    for (unsigned i = 0; i < count; i++) bw_vbr(w, deltas[i], 6u);
    for (; index < s->nmd; index++) emit_metadata_record(w, width, &s->md[index]);
}

static void emit_metadata_block(bw_t *w, const spec_t *s)
{
    const unsigned width = s->indexed_metadata ? 3u : 2u;
    blk_t b = bw_begin(w, 2u, 15u, width);
    if (s->indexed_metadata) {
        emit_indexed_metadata(w, s, width);
    } else {
        for (int i = 0; i < s->nmd; i++) emit_metadata_record(w, width, &s->md[i]);
    }
    bw_end(w, b);
}

static void emit_function_block(bw_t *w, const spec_t *s)
{
    blk_t b = bw_begin(w, 2u, 12u, 2u);
    uint64_t nb[1] = { 1u };
    bw_rec(w, 2u, 1u, nb, 1u);
    if (s->nfconst > 0) emit_const_block(w, s, s->fconst, s->nfconst);
    for (int i = 0; i < s->ninst; i++) {
        const in_t *in = &s->insts[i];
        bw_rec(w, 2u, in->code, in->ops, in->nops);
    }
    if (s->ret_kind == 1) {
        uint64_t rel = (uint64_t)s->nfconst - s->ret_const;
        bw_rec(w, 2u, 10u, &rel, 1u);
    } else if (s->ret_kind == 2) {
        uint64_t rel = (uint64_t)s->ret_rel;
        bw_rec(w, 2u, 10u, &rel, 1u);
    }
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
    if (s->datalayout) bw_rec_chars(&w, 2u, 3u, s->datalayout);
    emit_type_block(&w, s);
    emit_function_record(&w, s);
    if (s->nmconst > 0) emit_const_block(&w, s, s->mconst, s->nmconst);
    if (s->emit_metadata) emit_metadata_block(&w, s);
    if (s->emit_function) emit_function_block(&w, s);
    bw_end(&w, mod);
    if (s->strtab_mode != 1) emit_strtab_block(&w, s->name);
    const size_t bytes = w.bit / 8u;
    memcpy(fx->data, w.buf, bytes);
    fx->size = bytes;
}

static size_t __attribute__((unused)) wrap_fixture(const fixture_t *raw, fixture_t *out)
{
    const size_t n = raw->size;
    if (4u + n > sizeof out->data) { g_failures++; return 0; }
    const uint32_t hdr[5] = {
        NVMTL_AIR_DECODE_WRAPPER_MAGIC, 0u, 20u, (uint32_t)n, 0x01000007u
    };
    for (unsigned i = 0; i < 5u; i++) {
        out->data[i * 4u + 0u] = (uint8_t)(hdr[i] >> 0);
        out->data[i * 4u + 1u] = (uint8_t)(hdr[i] >> 8);
        out->data[i * 4u + 2u] = (uint8_t)(hdr[i] >> 16);
        out->data[i * 4u + 3u] = (uint8_t)(hdr[i] >> 24);
    }
    memcpy(out->data + 20u, raw->data, n);
    out->size = 20u + n;
    return out->size;
}

static const char *const kItem327Triple = "air64_v28-apple-macosx26.7.0";

typedef struct {
    int t_i32, t_i64, t_f32, t_vec, t_ptr, t_struct, t_func;
    uint32_t s_buf, s_loc, s_read, s_as, s_sz, s_al, s_tk, s_f4, s_f4x2;
    uint32_t s_an, s_bn, s_vid, s_uint, s_vn, s_pos, s_vo, s_col;
    uint32_t m_v0, m_v1, m_v16, m_v32;
    uint32_t m_arg, m_vidarg, m_inputs, m_posleaf, m_colleaf, m_outputs;
    uint32_t m_fn, m_entry;
    int md_name, md_named;
    /* PS handles */
    uint32_t ps_s_rt, ps_s_col, ps_s_fi, ps_s_center, ps_s_persp;
    uint32_t ps_m_v0, ps_m_leaf, ps_m_outputs, ps_m_arg, ps_m_inputs;
    uint32_t ps_m_fn, ps_m_entry;
    int ps_md_name, ps_md_named;
} item327_handles_t;

/* Interpolated vertex-color VS: interleaved <{<4 x float>,<4 x float>}>
 * vertex buffer (32-byte stride) indexed by air.vertex_id at binding 1;
 * exports [[position]] and one air.vertex_output "color" float4. */
static void make_item327_vs_interp_h(spec_t *s, const char *name,
                                     item327_handles_t *h)
{
    memset(s, 0, sizeof *s);
    if (h) memset(h, 0, sizeof *h);
    s->name = name;
    s->triple = kItem327Triple;
    s->emit_metadata = 1;
    s->emit_function = 1;
    s->linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    (void)ty_void(s);                              /* t0 */
    int t_i32 = ty_i32(s);                         /* t1 */
    int t_i64 = ty_i64(s);                         /* t2 */
    int t_f32 = ty_f32(s);                         /* t3 */
    int t_vec = ty_vec(s, (uint32_t)t_f32, 4u);    /* t4 */
    int t_ptr = ty_ptr(s, 1u);                     /* t5 */
    int t_struct = ty_struct(s, (uint32_t)t_vec, (uint32_t)t_vec); /* t6 */
    uint32_t params[2] = { (uint32_t)t_ptr, (uint32_t)t_i32 };
    s->fn_ty = ty_func(s, (uint32_t)t_struct, params, 2u); /* t7 */
    mconst_int(s, (uint32_t)t_i32, 0);   /* value id 1 */
    mconst_int(s, (uint32_t)t_i32, 1);   /* value id 2 */
    mconst_int(s, (uint32_t)t_i32, 16);  /* value id 3 */
    mconst_int(s, (uint32_t)t_i32, 32);  /* value id 4 */
    fconst_undef(s, (uint32_t)t_struct); /* function value id 7 */
    const uint64_t i_cast[] = { 2u, (uint64_t)t_i64, NVMTL_AIR_SEM_CAST_ZEXT };
    const uint64_t i_gep0[] = { 3u, (uint64_t)t_struct, 4u, 1u, 8u };
    const uint64_t i_load0[] = { 1u, (uint64_t)t_vec, 5u, 0u };
    const uint64_t i_gep1[] = { 3u, (uint64_t)t_struct, 6u, 3u, 9u };
    const uint64_t i_load1[] = { 1u, (uint64_t)t_vec, 5u, 0u };
    const uint64_t i_ins0[] = { 6u, 3u, 0u };
    const uint64_t i_ins1[] = { 1u, 2u, 1u };
    s->insts[0].code = 3u;  s->insts[0].nops = 3u; memcpy(s->insts[0].ops, i_cast, sizeof i_cast);
    s->insts[1].code = 43u; s->insts[1].nops = 5u; memcpy(s->insts[1].ops, i_gep0, sizeof i_gep0);
    s->insts[2].code = 20u; s->insts[2].nops = 4u; memcpy(s->insts[2].ops, i_load0, sizeof i_load0);
    s->insts[3].code = 43u; s->insts[3].nops = 5u; memcpy(s->insts[3].ops, i_gep1, sizeof i_gep1);
    s->insts[4].code = 20u; s->insts[4].nops = 4u; memcpy(s->insts[4].ops, i_load1, sizeof i_load1);
    s->insts[5].code = 27u; s->insts[5].nops = 3u; memcpy(s->insts[5].ops, i_ins0, sizeof i_ins0);
    s->insts[6].code = 27u; s->insts[6].nops = 3u; memcpy(s->insts[6].ops, i_ins1, sizeof i_ins1);
    s->ninst = 7;
    s->ret_kind = 2;
    s->ret_rel = 1u; /* return %8 (second insertvalue) */

    uint32_t s_buf = (uint32_t)md_str(s, "air.buffer");
    uint32_t s_loc = (uint32_t)md_str(s, "air.location_index");
    uint32_t s_read = (uint32_t)md_str(s, "air.read");
    uint32_t s_as = (uint32_t)md_str(s, "air.address_space");
    uint32_t s_sz = (uint32_t)md_str(s, "air.arg_type_size");
    uint32_t s_al = (uint32_t)md_str(s, "air.arg_type_align_size");
    uint32_t s_tk = (uint32_t)md_str(s, "air.arg_type_name");
    uint32_t s_f4 = (uint32_t)md_str(s, "float4");
    uint32_t s_f4x2 = (uint32_t)md_str(s, "float4x2");
    uint32_t s_an = (uint32_t)md_str(s, "air.arg_name");
    uint32_t s_bn = (uint32_t)md_str(s, "vb");
    uint32_t s_vid = (uint32_t)md_str(s, "air.vertex_id");
    uint32_t s_uint = (uint32_t)md_str(s, "uint");
    uint32_t s_vn = (uint32_t)md_str(s, "vid");
    uint32_t s_pos = (uint32_t)md_str(s, "air.position");
    uint32_t s_vo = (uint32_t)md_str(s, "air.vertex_output");
    uint32_t s_col = (uint32_t)md_str(s, "color");
    uint32_t m_v0 = (uint32_t)md_val(s, (uint32_t)t_i32, 1u);
    uint32_t m_v1 = (uint32_t)md_val(s, (uint32_t)t_i32, 2u);
    uint32_t m_v16 = (uint32_t)md_val(s, (uint32_t)t_i32, 3u);
    uint32_t m_v32 = (uint32_t)md_val(s, (uint32_t)t_i32, 4u);
    int32_t arg_ops[16] = {
        (int32_t)m_v0, (int32_t)s_buf, (int32_t)s_loc, (int32_t)m_v1, (int32_t)m_v1,
        (int32_t)s_read, (int32_t)s_as, (int32_t)m_v1, (int32_t)s_sz, (int32_t)m_v32,
        (int32_t)s_al, (int32_t)m_v16, (int32_t)s_tk, (int32_t)s_f4x2,
        (int32_t)s_an, (int32_t)s_bn
    };
    uint32_t m_arg = (uint32_t)md_node(s, arg_ops, 16u);
    int32_t vid_ops[6] = {
        (int32_t)m_v1, (int32_t)s_vid, (int32_t)s_tk, (int32_t)s_uint,
        (int32_t)s_an, (int32_t)s_vn
    };
    uint32_t m_vidarg = (uint32_t)md_node(s, vid_ops, 6u);
    uint32_t m_inputs = (uint32_t)md_node(s,
        (int32_t[]){ (int32_t)m_arg, (int32_t)m_vidarg }, 2u);
    int32_t pos_ops[3] = { (int32_t)s_tk, (int32_t)s_f4, (int32_t)s_pos };
    uint32_t m_posleaf = (uint32_t)md_node(s, pos_ops, 3u);
    int32_t col_ops[5] = {
        (int32_t)s_vo, (int32_t)s_tk, (int32_t)s_f4, (int32_t)s_an, (int32_t)s_col
    };
    uint32_t m_colleaf = (uint32_t)md_node(s, col_ops, 5u);
    uint32_t m_outputs = (uint32_t)md_node(s,
        (int32_t[]){ (int32_t)m_posleaf, (int32_t)m_colleaf }, 2u);
    uint32_t m_fn = (uint32_t)md_val(s, (uint32_t)s->fn_ty, 0u);
    int32_t entry_ops[3] = { (int32_t)m_fn, (int32_t)m_outputs, (int32_t)m_inputs };
    uint32_t m_entry = (uint32_t)md_node(s, entry_ops, 3u);
    int md_name = md_next(s);
    s->md[md_name].kind = MDK_NAME;
    s->md[md_name].str = "air.vertex";
    int md_named = md_next(s);
    s->md[md_named].kind = MDK_NAMED;
    s->md[md_named].nops = 1;
    s->md[md_named].ops[0] = (int32_t)m_entry;
    if (h) {
        h->t_i32 = t_i32; h->t_i64 = t_i64; h->t_f32 = t_f32; h->t_vec = t_vec;
        h->t_ptr = t_ptr; h->t_struct = t_struct; h->t_func = s->fn_ty;
        h->s_buf = s_buf; h->s_loc = s_loc; h->s_read = s_read; h->s_as = s_as;
        h->s_sz = s_sz; h->s_al = s_al; h->s_tk = s_tk; h->s_f4 = s_f4;
        h->s_f4x2 = s_f4x2; h->s_an = s_an; h->s_bn = s_bn; h->s_vid = s_vid;
        h->s_uint = s_uint; h->s_vn = s_vn; h->s_pos = s_pos; h->s_vo = s_vo;
        h->s_col = s_col;
        h->m_v0 = m_v0; h->m_v1 = m_v1; h->m_v16 = m_v16; h->m_v32 = m_v32;
        h->m_arg = m_arg; h->m_vidarg = m_vidarg; h->m_inputs = m_inputs;
        h->m_posleaf = m_posleaf; h->m_colleaf = m_colleaf; h->m_outputs = m_outputs;
        h->m_fn = m_fn; h->m_entry = m_entry;
        h->md_name = md_name; h->md_named = md_named;
    }
}

static void __attribute__((unused)) make_item327_vs_interp(spec_t *s, const char *name)
{
    make_item327_vs_interp_h(s, name, NULL);
}

static unsigned direct_inst(spec_t *s, unsigned code, const uint64_t *ops, unsigned count)
{
    const unsigned result = 1u + (unsigned)s->nmconst + 4u + (unsigned)s->nfconst +
                            (unsigned)s->ninst;
    in_t *in = &s->insts[s->ninst++];
    in->code = code;
    in->nops = count;
    memcpy(in->ops, ops, count * sizeof *ops);
    return result;
}

/* Add vertex offsets to a matrix row and export a second packed array. */
static void __attribute__((unused)) make_direct_vertex(spec_t *s, const char *name)
{
    memset(s, 0, sizeof *s);
    s->name = name;
    s->triple = kItem327Triple;
    s->emit_metadata = s->emit_function = 1;
    s->indexed_metadata = 1;
    const unsigned i32 = ty_i32(s), i64 = ty_i64(s), f32 = ty_f32(s);
    const unsigned v2 = ty_vec(s, f32, 2), v4 = ty_vec(s, f32, 4);
    const unsigned ptr = ty_ptr(s, 1);
    const unsigned pair = ty_add(s, (ty_t){.kind = TK_ARRAY, .elem = f32, .count = 2});
    const unsigned rows = ty_add(s, (ty_t){.kind = TK_ARRAY, .elem = v4, .count = 4});
    const unsigned matrix = ty_add(s, (ty_t){.kind = TK_STRUCT, .count = 1, .fields = {rows}});
    const unsigned result = ty_struct(s, v4, v2);
    s->types[result].bits = 1;
    s->fn_ty = ty_func(s, result, (uint32_t[]){ptr, ptr, ptr, i32}, 4);

    const int values[] = {0, 1, 2, 3, 4, 8, 16, 64};
    int32_t n[8];
    for (unsigned i = 0; i < 8; i++) {
        mconst_int(s, i32, values[i]);
    }
    mconst_int(s, i64, 0);
    mconst_int(s, i64, 1);
    mconst_int(s, i64, 2);
    mconst_int(s, i64, 3);
    fconst_undef(s, v2);
    fconst_undef(s, v4);
    fconst_undef(s, result);
    const unsigned arg = 1u + (unsigned)s->nmconst;
    const unsigned undef = arg + 4u;
    const unsigned first_inst = undef + 3u;
#define REL(id) (first_inst + (unsigned)s->ninst - (id))
#define INST(code, ...) direct_inst(s, code, (uint64_t[]){__VA_ARGS__}, sizeof((uint64_t[]){__VA_ARGS__}) / sizeof(uint64_t))
    const unsigned vertex = INST(3, REL(arg + 3u), i64, NVMTL_AIR_SEM_CAST_ZEXT);
    unsigned component[4];
    for (unsigned i = 0; i < 4; i++) {
        const unsigned address = INST(43, 1, pair, REL(arg + i / 2u), REL(vertex), REL(9u + i % 2u));
        component[i] = INST(20, REL(address), f32, 3, 0);
    }
    const unsigned row_ptr = INST(43, 1, matrix, REL(arg + 2u), REL(9u), REL(1u), REL(10u));
    const unsigned row = INST(20, REL(row_ptr), v4, 5, 0);
    unsigned position = undef + 1u;
    for (unsigned i = 0; i < 4; i++)
        position = INST(7, REL(position), REL(component[i % 2u]), REL(1u + i));
    unsigned varying = INST(7, REL(undef), REL(component[2]), REL(1u));
    varying = INST(7, REL(varying), REL(component[3]), REL(2u));
    position = INST(2, REL(position), REL(row), 0);
    for (unsigned i = 0; i < 14; i++) {
        const unsigned address = INST(43, 1, matrix, REL(arg + 2u), REL(9u),
                                      REL(1u), REL(9u + i % 4u));
        const unsigned next_row = INST(20, REL(address), v4, 5, 0);
        position = INST(2, REL(position), REL(next_row), 0);
    }
    const unsigned pos = INST(27, REL(undef + 2u), REL(position), 0);
    (void)INST(27, REL(pos), REL(varying), 1);
#undef INST
#undef REL
    s->ret_kind = 2;
    s->ret_rel = 1;

    const int32_t buffer = md_str(s, "air.buffer"), location = md_str(s, "air.location_index");
    const int32_t read = md_str(s, "air.read"), space = md_str(s, "air.address_space");
    const int32_t size = md_str(s, "air.arg_type_size"), align = md_str(s, "air.arg_type_align_size");
    const int32_t type = md_str(s, "air.arg_type_name"), label = md_str(s, "air.arg_name");
    const int32_t packed = md_str(s, "packed_float2"), bytes = md_str(s, "air.buffer_size");
    const int32_t array0 = md_str(s, "offsets"), array1 = md_str(s, "coordinates");
    const int32_t matrix_type = md_str(s, "float4x4"), matrix_name = md_str(s, "rows");
    const int32_t vertex_id = md_str(s, "air.vertex_id"), uint_type = md_str(s, "uint");
    const int32_t vid_name = md_str(s, "index"), position_tag = md_str(s, "air.position");
    const int32_t float4 = md_str(s, "float4"), float2 = md_str(s, "float2");
    const int32_t output = md_str(s, "air.vertex_output"), varying_tag = md_str(s, "user(coords)");
    for (unsigned i = 0; i < 8; i++) n[i] = md_val(s, i32, i + 1u);
    const int32_t a = md_node(s, (int32_t[]){n[0], buffer, location, n[0], n[1], read, space, n[1],
                            size, n[5], align, n[4], type, packed, label, array0}, 16);
    const int32_t b = md_node(s, (int32_t[]){n[1], buffer, location, n[1], n[1], read, space, n[1],
                            size, n[5], align, n[4], type, packed, label, array1}, 16);
    const int32_t c = md_node(s, (int32_t[]){n[2], buffer, bytes, n[7], location, n[2], n[1], read,
                            space, n[1], size, n[7], align, n[6], type, matrix_type, label, matrix_name}, 18);
    const int32_t d = md_node(s, (int32_t[]){n[3], vertex_id, type, uint_type, label, vid_name}, 6);
    const int32_t inputs = md_node(s, (int32_t[]){a, b, c, d}, 4);
    const int32_t clip = md_node(s, (int32_t[]){position_tag, type, float4, label, array0}, 5);
    const int32_t coords = md_node(s, (int32_t[]){output, varying_tag, type, float2, label, array1}, 6);
    const int32_t outputs = md_node(s, (int32_t[]){clip, coords}, 2);
    const int32_t fn = md_val(s, (uint32_t)s->fn_ty, 0);
    const int32_t entry = md_node(s, (int32_t[]){fn, outputs, inputs}, 3);
    s->md[md_next(s)] = (md_t){.kind = MDK_NAME, .str = "air.vertex"};
    s->md[md_next(s)] = (md_t){.kind = MDK_NAMED, .ops = {entry}};
}

/* Attribute VS: scale a matrix column by the first coordinate and pass through tint. */
static void __attribute__((unused)) make_attribute_vertex(spec_t *s, const char *name,
                                                          int32_t *matrix, int32_t *position)
{
    memset(s, 0, sizeof *s);
    s->name = name;
    s->triple = kItem327Triple;
    s->emit_metadata = s->emit_function = 1;
    s->indexed_metadata = 1;
    const unsigned i32 = ty_i32(s), i64 = ty_i64(s), f32 = ty_f32(s);
    const unsigned v2 = ty_vec(s, f32, 2), v4 = ty_vec(s, f32, 4);
    const unsigned mask = ty_vec(s, i32, 4), ptr = ty_ptr(s, 2);
    const unsigned cols = ty_add(s, (ty_t){.kind = TK_ARRAY, .elem = v4, .count = 4});
    const unsigned mat = ty_add(s, (ty_t){.kind = TK_STRUCT, .count = 1, .fields = {cols}});
    const unsigned result = ty_struct(s, v4, v4);
    s->types[result].bits = 1;
    s->fn_ty = ty_func(s, result, (uint32_t[]){v4, v2, ptr}, 3);
    const int values[] = {0, 1, 2, 16, 64};
    for (unsigned i = 0; i < 5; i++) mconst_int(s, i32, values[i]);
    mconst_int(s, i64, 0);
    mconst_int(s, i64, 2);
    fconst_undef(s, v2);
    (void)const_add(s->fconst, &s->nfconst, CK_NULL, mask);
    fconst_undef(s, result);

    /* Module constants 1..7, parameters 8..10, local constants 11..13. */
    const in_t instructions[] = {
        {43, {1, mat, 4, 8, 13, 7}, 6}, /* 14: address of column 2 */
        {20, {1, v4, 5, 0}, 4},        /* 15: aligned vector load */
        {8, {7, 5, 4}, 3},             /* 16: splat coordinate x */
        {2, {2, 1, 2}, 3},             /* 17: multiply column by x */
        {27, {5, 1, 0}, 3},            /* 18: insert clip position */
        {27, {1, 11, 1}, 3},           /* 19: insert tint */
    };
    memcpy(s->insts, instructions, sizeof instructions);
    s->ninst = sizeof instructions / sizeof instructions[0];
    s->ret_kind = 2;
    s->ret_rel = 1;

    const int32_t attr = md_str(s, "air.vertex_input"), location = md_str(s, "air.location_index");
    const int32_t type = md_str(s, "air.arg_type_name"), label = md_str(s, "air.arg_name");
    const int32_t float4 = md_str(s, "float4"), float2 = md_str(s, "float2");
    const int32_t tint = md_str(s, "tint"), coord = md_str(s, "coord");
    const int32_t buf = md_str(s, "air.buffer"), bytes = md_str(s, "air.buffer_size");
    const int32_t read = md_str(s, "air.read"), space = md_str(s, "air.address_space");
    const int32_t size = md_str(s, "air.arg_type_size"), align = md_str(s, "air.arg_type_align_size");
    const int32_t matrix_type = md_str(s, "float4x4"), matrix_name = md_str(s, "transform");
    const int32_t pos = md_str(s, "air.position"), output = md_str(s, "air.vertex_output");
    const int32_t key = md_str(s, "generated(4tintDv4_f)");
    int32_t n[5];
    for (unsigned i = 0; i < 5; i++) n[i] = md_val(s, i32, i + 1u);
    const int32_t color_arg = md_node(s, (int32_t[]){n[0], attr, location, n[0], n[1],
                                                     type, float4, label, tint}, 9);
    *position = md_node(s, (int32_t[]){n[1], attr, location, n[1], n[1],
                                       type, float2, label, coord}, 9);
    *matrix = md_node(s, (int32_t[]){n[2], buf, bytes, n[4], location, n[1], n[1], read,
                                     space, n[2], size, n[4], align, n[3],
                                     type, matrix_type, label, matrix_name}, 18);
    const int32_t inputs = md_node(s, (int32_t[]){color_arg, *position, *matrix}, 3);
    const int32_t clip = md_node(s, (int32_t[]){pos, type, float4, label, coord}, 5);
    const int32_t varying = md_node(s, (int32_t[]){output, key, type, float4, label, tint}, 6);
    const int32_t outputs = md_node(s, (int32_t[]){clip, varying}, 2);
    const int32_t fn = md_val(s, (uint32_t)s->fn_ty, 0);
    const int32_t entry = md_node(s, (int32_t[]){fn, outputs, inputs}, 3);
    s->md[md_next(s)] = (md_t){.kind = MDK_NAME, .str = "air.vertex"};
    s->md[md_next(s)] = (md_t){.kind = MDK_NAMED, .nops = 1, .ops = {entry}};
}

/* Fragment: one perspective-center float4 fragment input returned to RT0. */
static void make_item327_ps_interp_h(spec_t *s, const char *name,
                                     item327_handles_t *h)
{
    memset(s, 0, sizeof *s);
    if (h) memset(h, 0, sizeof *h);
    s->name = name;
    s->triple = kItem327Triple;
    s->emit_metadata = 1;
    s->emit_function = 1;
    s->linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    (void)ty_void(s);
    int t_i32 = ty_i32(s);
    int t_f32 = ty_f32(s);
    int t_vec = ty_vec(s, (uint32_t)t_f32, 4u);
    uint32_t params[1] = { (uint32_t)t_vec };
    s->fn_ty = ty_func(s, (uint32_t)t_vec, params, 1u);
    mconst_int(s, (uint32_t)t_i32, 0); /* value id 1 */
    s->ninst = 0;
    s->ret_kind = 2;
    s->ret_rel = 1u; /* return %0 */
    uint32_t s_rt = (uint32_t)md_str(s, "air.render_target");
    uint32_t s_tk = (uint32_t)md_str(s, "air.arg_type_name");
    uint32_t s_f4 = (uint32_t)md_str(s, "float4");
    uint32_t s_an = (uint32_t)md_str(s, "air.arg_name");
    uint32_t s_col = (uint32_t)md_str(s, "color");
    uint32_t s_fi = (uint32_t)md_str(s, "air.fragment_input");
    uint32_t s_center = (uint32_t)md_str(s, "air.center");
    uint32_t s_persp = (uint32_t)md_str(s, "air.perspective");
    uint32_t m_v0 = (uint32_t)md_val(s, (uint32_t)t_i32, 1u);
    int32_t leaf_ops[4] = { (int32_t)s_rt, (int32_t)m_v0, (int32_t)s_tk, (int32_t)s_f4 };
    uint32_t m_leaf = (uint32_t)md_node(s, leaf_ops, 4u);
    uint32_t m_outputs = (uint32_t)md_node(s, (int32_t[]){ (int32_t)m_leaf }, 1u);
    int32_t in_ops[8] = {
        (int32_t)m_v0, (int32_t)s_fi, (int32_t)s_center, (int32_t)s_persp,
        (int32_t)s_tk, (int32_t)s_f4, (int32_t)s_an, (int32_t)s_col
    };
    uint32_t m_arg = (uint32_t)md_node(s, in_ops, 8u);
    uint32_t m_inputs = (uint32_t)md_node(s, (int32_t[]){ (int32_t)m_arg }, 1u);
    uint32_t m_fn = (uint32_t)md_val(s, (uint32_t)s->fn_ty, 0u);
    int32_t entry_ops[3] = { (int32_t)m_fn, (int32_t)m_outputs, (int32_t)m_inputs };
    uint32_t m_entry = (uint32_t)md_node(s, entry_ops, 3u);
    int md_name = md_next(s);
    s->md[md_name].kind = MDK_NAME;
    s->md[md_name].str = "air.fragment";
    int md_named = md_next(s);
    s->md[md_named].kind = MDK_NAMED;
    s->md[md_named].nops = 1;
    s->md[md_named].ops[0] = (int32_t)m_entry;
    if (h) {
        h->t_i32 = t_i32; h->t_f32 = t_f32; h->t_vec = t_vec; h->t_func = s->fn_ty;
        h->ps_s_rt = s_rt; h->s_tk = s_tk; h->s_f4 = s_f4; h->s_an = s_an;
        h->ps_s_col = s_col; h->ps_s_fi = s_fi; h->ps_s_center = s_center;
        h->ps_s_persp = s_persp; h->ps_m_v0 = m_v0;
        h->ps_m_leaf = m_leaf; h->ps_m_outputs = m_outputs; h->ps_m_arg = m_arg;
        h->ps_m_inputs = m_inputs; h->ps_m_fn = m_fn; h->ps_m_entry = m_entry;
        h->ps_md_name = md_name; h->ps_md_named = md_named;
        h->md_name = md_name; h->md_named = md_named;
    }
}

static void __attribute__((unused)) make_item327_ps_interp(spec_t *s, const char *name)
{
    make_item327_ps_interp_h(s, name, NULL);
}


/* Fragment with unused stage inputs and a color in a read-only buffer. */
static void __attribute__((unused)) make_direct_fragment(spec_t *s, const char *name,
                                                        int32_t binding, int32_t count)
{
    item327_handles_t h;
    make_item327_ps_interp_h(s, name, &h);
    s->indexed_metadata = 1;
    const ty_t fn_type = s->types[s->fn_ty];
    s->ntypes = s->fn_ty;
    const unsigned ptr = ty_ptr(s, 1);
    const unsigned vec2 = ty_vec(s, (unsigned)h.t_f32, 2);
    s->fn_ty = ty_func(s, fn_type.ret, (uint32_t[]){fn_type.params[0], vec2, ptr}, 3);
    s->insts[s->ninst++] = (in_t){.code = 20, .ops = {1, (unsigned)h.t_vec, 5, 0}, .nops = 4};
    s->nmd = h.ps_m_v0;
    s->md[h.ps_s_fi].str = "air.position";
    s->md[h.ps_s_persp].str = "air.no_perspective";
    mconst_int(s, (unsigned)h.t_i32, 1);
    mconst_int(s, (unsigned)h.t_i32, 16);
    mconst_int(s, (unsigned)h.t_i32, 2);
    mconst_int(s, (unsigned)h.t_i32, binding);
    mconst_int(s, (unsigned)h.t_i32, count);
    const int32_t unused = md_str(s, "air.arg_unused"), clip = md_str(s, "clip");
    const int32_t buffer = md_str(s, "air.buffer"), location = md_str(s, "air.location_index");
    const int32_t read = md_str(s, "air.read"), space = md_str(s, "air.address_space");
    const int32_t size = md_str(s, "air.arg_type_size"), align = md_str(s, "air.arg_type_align_size");
    const int32_t varying = md_str(s, "air.fragment_input"), persp = md_str(s, "air.perspective");
    const int32_t key = md_str(s, "generated(6coordsDv2_f)"), coords = md_str(s, "coords");
    const int32_t float2 = md_str(s, "float2");
    const int32_t zero = md_val(s, (unsigned)h.t_i32, 1);
    const int32_t one = md_val(s, (unsigned)h.t_i32, 2);
    const int32_t sixteen = md_val(s, (unsigned)h.t_i32, 3);
    const int32_t two = md_val(s, (unsigned)h.t_i32, 4);
    const int32_t binding_md = md_val(s, (unsigned)h.t_i32, 5);
    const int32_t count_md = md_val(s, (unsigned)h.t_i32, 6);
    const int32_t input = md_node(s, (int32_t[]){
        zero, h.ps_s_fi, h.ps_s_center, h.ps_s_persp, h.s_tk, h.s_f4, h.s_an, clip, unused
    }, 9);
    const int32_t tex = md_node(s, (int32_t[]){
        one, varying, key, h.ps_s_center, persp, h.s_tk, float2, h.s_an, coords, unused
    }, 10);
    const int32_t color = md_node(s, (int32_t[]){
        two, buffer, location, binding_md, count_md, read, space, one, size, sixteen,
        align, sixteen, h.s_tk, h.s_f4, h.s_an, h.ps_s_col
    }, 16);
    const int32_t inputs = md_node(s, (int32_t[]){input, tex, color}, 3);
    const int32_t rt = md_node(s, (int32_t[]){h.ps_s_rt, zero, h.s_tk, h.s_f4}, 4);
    const int32_t outputs = md_node(s, (int32_t[]){rt}, 1);
    const int32_t fn = md_val(s, (unsigned)s->fn_ty, 0);
    const int32_t entry = md_node(s, (int32_t[]){fn, outputs, inputs}, 3);
    s->md[md_next(s)] = (md_t){.kind = MDK_NAME, .str = "air.fragment"};
    s->md[md_next(s)] = (md_t){.kind = MDK_NAMED, .ops = {entry}};
}

/* Legacy constant-color PS (for pipeline-interface mismatch negatives only). */
static void __attribute__((unused)) make_item327_ps_legacy_const(spec_t *s, const char *name)
{
    memset(s, 0, sizeof *s);
    s->name = name;
    s->triple = kItem327Triple;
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
    int md_name = md_next(s);
    s->md[md_name].kind = MDK_NAME;
    s->md[md_name].str = "air.fragment";
    int md_named = md_next(s);
    s->md[md_named].kind = MDK_NAMED;
    s->md[md_named].nops = 1;
    s->md[md_named].ops[0] = (int32_t)m_entry;
}

#endif /* ITEM327_AIR_FIXTURE_H */
