/*
 * NullArc - Item 326 shared original hand-authored vertex-buffer VS / constant
 * PS AIR bitcode fixtures. SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * All fixtures are original fixed-shape version-2 LLVM bitcode emitted by the
 * test-local writer below (no LLVM tools, no real Apple AIR). The vertex
 * fixture computes no hard-coded position: it indexes a float4 vertex buffer
 * with air.vertex_id (zext i32->i64, GEP with <4 x float> stride, load) and
 * returns the loaded clip-space vector. The fragment fixture keeps the guarded
 * constant color shape. Shapes mirror the strict gateway subset only.
 */
#ifndef ITEM326_AIR_FIXTURE_H
#define ITEM326_AIR_FIXTURE_H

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
typedef struct { uint8_t buf[65536]; size_t bit; } bw_t;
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
#define MAX_TYPES 10
#define MAX_CONST 16
#define MAX_MD 48
#define MAX_MD_OPS 16
#define MAX_PARAMS 4
#define MAX_INST 8
#define MAX_INST_OPS 8

enum { TK_VOID, TK_INT, TK_PTR, TK_FLOAT, TK_VEC, TK_FUNC };
enum { CK_INT, CK_NULL, CK_FLOAT, CK_VEC, CK_DATA };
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
    int emit_function;
    int strtab_mode;
} spec_t;

typedef struct { uint8_t data[65536]; size_t size; } fixture_t;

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
static void fconst_float(spec_t *s, uint32_t ty, uint64_t bits)
{
    cn_t *c = const_add(s->fconst, &s->nfconst, CK_FLOAT, ty);
    c->bits = bits;
}
static void fconst_vec(spec_t *s, uint32_t ty, const uint64_t *abs_id, uint32_t n)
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

static const char *const kItem326Triple = "air64_v28-apple-macosx26.7.0";

typedef struct {
    int t_i32, t_i64, t_f32, t_vec, t_ptr;
    uint32_t s_buf, s_loc, s_read, s_as, s_sz, s_al, s_tk, s_f4, s_an, s_bn;
    uint32_t s_pos, s_vid, s_uint, s_vn;
    uint32_t m_v0, m_v1, m_v16;
    uint32_t m_arg, m_vidarg, m_inputs, m_outputs, m_leaf, m_entry, m_fn;
    int md_name, md_named;
} item326_vs_handles_t;

/*
 * Vertex buffer VS: reads float4 clip-space vertex `verts[vertex_id]` from a
 * direct-ABI ptr addrspace(1) buffer at Metal binding index 1 and returns it
 * as <4 x float> air.position. No hard-coded output:
 *   %2 = zext i32 %1 to i64
 *   %3 = getelementptr inbounds <4 x float>, ptr addrspace(1) %0, i64 %2
 *   %4 = load <4 x float>, ptr addrspace(1) %3, align 16
 *   ret <4 x float> %4
 */
static void make_item326_vs_vbo_h(spec_t *s, const char *name,
                                  item326_vs_handles_t *h)
{
    memset(s, 0, sizeof *s);
    if (h) memset(h, 0, sizeof *h);
    s->name = name;
    s->triple = kItem326Triple;
    s->emit_metadata = 1;
    s->emit_function = 1;
    s->linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    (void)ty_void(s);                               /* t0 */
    int t_i32 = ty_i32(s);                          /* t1 */
    int t_i64 = ty_i64(s);                          /* t2 */
    int t_f32 = ty_f32(s);                          /* t3 */
    int t_vec = ty_vec(s, (uint32_t)t_f32, 4u);     /* t4 <4 x float> */
    int t_ptr = ty_ptr(s, 1u);                      /* t5 ptr addrspace(1) */
    uint32_t params[2] = { (uint32_t)t_ptr, (uint32_t)t_i32 };
    s->fn_ty = ty_func(s, (uint32_t)t_vec, params, 2u); /* t6 */
    /* Module constants: IDs 1=0, 2=1, 3=16 (i32). Function ID 0. */
    mconst_int(s, (uint32_t)t_i32, 0);
    mconst_int(s, (uint32_t)t_i32, 1);
    mconst_int(s, (uint32_t)t_i32, 16);
    /* Function params are value IDs 4 (ptr) and 5 (i32). */
    const uint64_t i_cast[] = { 1u, (uint64_t)t_i64, NVMTL_AIR_SEM_CAST_ZEXT };
    const uint64_t i_gep[] = { 3u, (uint64_t)t_vec, 3u, 1u }; /* inbounds; base arg0; idx %2 */
    const uint64_t i_load[] = { 1u, (uint64_t)t_vec, 5u, 0u }; /* %3; align 16; nonvolatile */
    s->insts[0].code = 3u;  s->insts[0].nops = 3u;
    memcpy(s->insts[0].ops, i_cast, sizeof i_cast);
    s->insts[1].code = 43u; s->insts[1].nops = 4u;
    memcpy(s->insts[1].ops, i_gep, sizeof i_gep);
    s->insts[2].code = 20u; s->insts[2].nops = 4u;
    memcpy(s->insts[2].ops, i_load, sizeof i_load);
    s->ninst = 3;
    s->ret_kind = 2;
    s->ret_rel = 1u; /* return the load value %4 */

    uint32_t s_buf = (uint32_t)md_str(s, "air.buffer");
    uint32_t s_loc = (uint32_t)md_str(s, "air.location_index");
    uint32_t s_read = (uint32_t)md_str(s, "air.read");
    uint32_t s_as = (uint32_t)md_str(s, "air.address_space");
    uint32_t s_sz = (uint32_t)md_str(s, "air.arg_type_size");
    uint32_t s_al = (uint32_t)md_str(s, "air.arg_type_align_size");
    uint32_t s_tk = (uint32_t)md_str(s, "air.arg_type_name");
    uint32_t s_f4 = (uint32_t)md_str(s, "float4");
    uint32_t s_an = (uint32_t)md_str(s, "air.arg_name");
    uint32_t s_bn = (uint32_t)md_str(s, "verts");
    uint32_t s_pos = (uint32_t)md_str(s, "air.position");
    uint32_t s_vid = (uint32_t)md_str(s, "air.vertex_id");
    uint32_t s_uint = (uint32_t)md_str(s, "uint");
    uint32_t s_vn = (uint32_t)md_str(s, "vid");
    uint32_t m_v0 = (uint32_t)md_val(s, (uint32_t)t_i32, 1u);
    uint32_t m_v1 = (uint32_t)md_val(s, (uint32_t)t_i32, 2u);
    uint32_t m_v16 = (uint32_t)md_val(s, (uint32_t)t_i32, 3u);
    int32_t arg_ops[16] = {
        (int32_t)m_v0, (int32_t)s_buf, (int32_t)s_loc, (int32_t)m_v1, (int32_t)m_v1,
        (int32_t)s_read, (int32_t)s_as, (int32_t)m_v1, (int32_t)s_sz, (int32_t)m_v16,
        (int32_t)s_al, (int32_t)m_v16, (int32_t)s_tk, (int32_t)s_f4,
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
    int32_t out_ops[3] = { (int32_t)s_tk, (int32_t)s_f4, (int32_t)s_pos };
    uint32_t m_leaf = (uint32_t)md_node(s, out_ops, 3u);
    uint32_t m_outputs = (uint32_t)md_node(s, (int32_t[]){ (int32_t)m_leaf }, 1u);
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
        h->t_i32 = t_i32; h->t_i64 = t_i64; h->t_f32 = t_f32;
        h->t_vec = t_vec; h->t_ptr = t_ptr;
        h->s_buf = s_buf; h->s_loc = s_loc; h->s_read = s_read;
        h->s_as = s_as; h->s_sz = s_sz; h->s_al = s_al; h->s_tk = s_tk;
        h->s_f4 = s_f4; h->s_an = s_an; h->s_bn = s_bn; h->s_pos = s_pos;
        h->s_vid = s_vid; h->s_uint = s_uint; h->s_vn = s_vn;
        h->m_v0 = m_v0; h->m_v1 = m_v1; h->m_v16 = m_v16;
        h->m_arg = m_arg; h->m_vidarg = m_vidarg; h->m_inputs = m_inputs;
        h->m_outputs = m_outputs; h->m_leaf = m_leaf; h->m_entry = m_entry;
        h->m_fn = m_fn; h->md_name = md_name; h->md_named = md_named;
    }
}

static void __attribute__((unused)) make_item326_vs_vbo(spec_t *s, const char *name)
{
    make_item326_vs_vbo_h(s, name, NULL);
}

/* Fragment: constant color (0.1,0.5,0.25,1.0) -> RT0 float4. */
static void make_item326_ps_const(spec_t *s, const char *name)
{
    memset(s, 0, sizeof *s);
    s->name = name;
    s->triple = kItem326Triple;
    s->emit_metadata = 1;
    s->emit_function = 1;
    s->linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    (void)ty_void(s);
    int t_i32 = ty_i32(s);
    int t_f32 = ty_f32(s);
    int t_vec = ty_vec(s, (uint32_t)t_f32, 4u);
    s->fn_ty = ty_func(s, (uint32_t)t_vec, NULL, 0u);
    mconst_int(s, (uint32_t)t_i32, 0);
    fconst_float(s, (uint32_t)t_f32, 0x3DCCCCCDull); /* 0.1f */
    fconst_float(s, (uint32_t)t_f32, 0x3F000000ull); /* 0.5f */
    fconst_float(s, (uint32_t)t_f32, 0x3E800000ull); /* 0.25f */
    fconst_float(s, (uint32_t)t_f32, 0x3F800000ull); /* 1.0f */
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
    (void)md_next(s);
    s->md[s->nmd - 1].kind = MDK_NAME;
    s->md[s->nmd - 1].str = "air.fragment";
    (void)md_next(s);
    s->md[s->nmd - 1].kind = MDK_NAMED;
    s->md[s->nmd - 1].nops = 1;
    s->md[s->nmd - 1].ops[0] = (int32_t)m_entry;
}

#endif /* ITEM326_AIR_FIXTURE_H */
