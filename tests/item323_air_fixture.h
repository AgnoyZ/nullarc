/*
 * NullArc - Item 323 shared original hand-authored AIR bitcode fixtures.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Shared by the pure-C Item 323 harness, the fixture generator and the macOS
 * CPU-only Objective-C integration test. All fixtures are original fixed-shape
 * version-2 bitcode emitted by the test-local writer below (no LLVM tools).
 */
#ifndef ITEM323_AIR_FIXTURE_H
#define ITEM323_AIR_FIXTURE_H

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
        fprintf(stderr, "FAIL %s:%d: missing \'%s\' in \'%s\'\n", __FILE__, __LINE__, \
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
#define MAX_TYPES 8
#define MAX_CONST 16
#define MAX_INST 20
#define MAX_MD 48
#define MAX_MD_OPS 16
#define MAX_PARAMS 4
#define MAX_INST_OPS 8

enum { TK_VOID, TK_INT, TK_PTR, TK_FUNC };
enum { CK_INT = 1, CK_NULL = 2 };
enum { MDK_STR = 1, MDK_VAL = 2, MDK_NODE = 3, MDK_NAME = 4, MDK_NAMED = 10 };

typedef struct {
    uint8_t kind;
    uint32_t bits;
    uint32_t as;
    uint32_t ret;
    uint32_t nparams;
    uint32_t params[MAX_PARAMS];
} ty_t;

typedef struct {
    uint32_t ty;
    int64_t sval;
    uint8_t kind;
} cn_t;

typedef struct {
    uint32_t code;
    uint64_t ops[MAX_INST_OPS];
    uint32_t nops;
} in_t;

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
    uint32_t declare_blocks;
    md_t md[MAX_MD];
    int nmd;
    int emit_metadata;
    int emit_function;
    int strtab_mode;
} spec_t;

typedef struct { uint8_t data[65536]; size_t size; } fixture_t;

/* Metadata handles exposed to negative tests. */
typedef struct {
    int node;
    int idx_val, loc_val, count_val, access_str;
    int as_val, size_val, align_val;
    int type_key, type_val, name_key, name_val;
} buf_md_t;

typedef struct {
    int node;
    int idx_val, key_str, type_key, type_val, name_key, name_val;
} tp_md_t;

typedef struct {
    buf_md_t buf[2];
    int nbuf;
    tp_md_t tp;
    int has_tp;
    int inputs_node, outputs_node, entry_node, fn_val;
    int md_name_idx;
} meta_handles_t;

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
static int ty_ptr(spec_t *s, uint32_t as)
{
    ty_t t; memset(&t, 0, sizeof t); t.kind = TK_PTR; t.as = as; return ty_add(s, t);
}
static int ty_func(spec_t *s, uint32_t ret, const uint32_t *params, uint32_t np)
{
    ty_t t; memset(&t, 0, sizeof t); t.kind = TK_FUNC; t.ret = ret; t.nparams = np;
    for (uint32_t i = 0; i < np; i++) t.params[i] = params[i];
    return ty_add(s, t);
}

static int cn_add(cn_t *arr, int *n, uint8_t kind, uint32_t ty, int64_t v)
{
    if (*n >= MAX_CONST) { g_failures++; return 0; }
    cn_t *c = &arr[(*n)++];
    memset(c, 0, sizeof *c);
    c->kind = kind; c->ty = ty; c->sval = v;
    return *n - 1;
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
static void md_name(spec_t *s, const char *str, int *out_idx)
{
    int i = md_next(s);
    s->md[i].kind = MDK_NAME;
    s->md[i].str = str;
    if (out_idx) *out_idx = i;
}
static void md_named(spec_t *s, int ref)
{
    int i = md_next(s);
    s->md[i].kind = MDK_NAMED;
    s->md[i].nops = 1;
    s->md[i].ops[0] = ref;
}

static int add_inst(spec_t *s, uint32_t code, const uint64_t *ops, uint32_t nops)
{
    if (s->ninst >= MAX_INST) { g_failures++; return 0; }
    in_t *in = &s->insts[s->ninst++];
    memset(in, 0, sizeof *in);
    in->code = code;
    in->nops = nops;
    for (uint32_t i = 0; i < nops && i < MAX_INST_OPS; i++) in->ops[i] = ops[i];
    return s->ninst - 1;
}

/* ---- metadata descriptor constructors (canonical 16/6 operand shapes) ---- */
static void add_buf_meta(spec_t *s, uint32_t t_i32, uint32_t vid_idx,
                         uint32_t vid_loc, uint32_t vid_count, uint32_t vid_as,
                         uint32_t vid_size, uint32_t vid_align,
                         const char *access, const char *name, buf_md_t *out)
{
    memset(out, 0, sizeof *out);
    uint32_t t = t_i32;
    int m_idx = md_val(s, t, vid_idx);
    int m_buf = md_str(s, "air.buffer");
    int m_lk = md_str(s, "air.location_index");
    int m_loc = md_val(s, t, vid_loc);
    int m_cnt = md_val(s, t, vid_count);
    int m_acc = md_str(s, access);
    int m_ask = md_str(s, "air.address_space");
    int m_as = md_val(s, t, vid_as);
    int m_szk = md_str(s, "air.arg_type_size");
    int m_sz = md_val(s, t, vid_size);
    int m_alk = md_str(s, "air.arg_type_align_size");
    int m_al = md_val(s, t, vid_align);
    int m_tk = md_str(s, "air.arg_type_name");
    int m_tv = md_str(s, "uint");
    int m_ak = md_str(s, "air.arg_name");
    int m_an = md_str(s, name);
    int32_t refs[16] = {m_idx, m_buf, m_lk, m_loc, m_cnt, m_acc, m_ask, m_as,
                        m_szk, m_sz, m_alk, m_al, m_tk, m_tv, m_ak, m_an};
    int node = md_node(s, refs, 16u);
    out->node = node;
    out->idx_val = m_idx; out->loc_val = m_loc; out->count_val = m_cnt;
    out->access_str = m_acc; out->as_val = m_as; out->size_val = m_sz;
    out->align_val = m_al; out->type_key = m_tk; out->type_val = m_tv;
    out->name_key = m_ak; out->name_val = m_an;
}

static void add_tp_meta(spec_t *s, uint32_t t_i32, uint32_t vid_idx,
                        const char *name, tp_md_t *out)
{
    memset(out, 0, sizeof *out);
    int m_idx = md_val(s, t_i32, vid_idx);
    int m_key = md_str(s, "air.thread_position_in_grid");
    int m_tk = md_str(s, "air.arg_type_name");
    int m_tv = md_str(s, "uint");
    int m_ak = md_str(s, "air.arg_name");
    int m_an = md_str(s, name);
    int32_t refs[6] = {m_idx, m_key, m_tk, m_tv, m_ak, m_an};
    int node = md_node(s, refs, 6u);
    out->node = node; out->idx_val = m_idx; out->key_str = m_key;
    out->type_key = m_tk; out->type_val = m_tv;
    out->name_key = m_ak; out->name_val = m_an;
}

static void finish_kernel_meta(spec_t *s, uint32_t t_ptr, const int *arg_nodes,
                               int nargs, int has_tp, meta_handles_t *h)
{
    (void)has_tp;
    int32_t refs_in[MAX_PARAMS];
    for (int i = 0; i < nargs; i++) refs_in[i] = arg_nodes[i];
    int inputs = md_node(s, refs_in, (uint32_t)nargs);
    int outputs = md_node(s, NULL, 0u);
    int fnv = md_val(s, t_ptr, 0u);
    int32_t refs_entry[3] = {fnv, outputs, inputs};
    int entry = md_node(s, refs_entry, 3u);
    int name_idx = -1;
    md_name(s, "air.kernel", &name_idx);
    md_named(s, entry);
    h->inputs_node = inputs;
    h->outputs_node = outputs;
    h->entry_node = entry;
    h->fn_val = fnv;
    h->md_name_idx = name_idx;
}

/* ---- LLVM bitcode emitters ---- */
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
        case TK_INT: code = 7u; ops[n++] = t->bits; break;
        case TK_PTR: code = 25u; ops[n++] = t->as; break;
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
        if (c->kind == CK_INT) {
            uint64_t ops[1] = { encode_signed(c->sval) };
            bw_rec(w, 2u, 4u, ops, 1u);
        } else {
            bw_rec(w, 2u, 2u, NULL, 0u);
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
    uint64_t nb[1] = { s->declare_blocks ? s->declare_blocks : 1u };
    bw_rec(w, 2u, 1u, nb, 1u);
    if (s->nfconst > 0) emit_const_block(w, s, s->fconst, s->nfconst);
    for (int i = 0; i < s->ninst; i++) {
        const in_t *in = &s->insts[i];
        bw_rec(w, 2u, in->code, in->ops, in->nops);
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

static int __attribute__((unused)) decode_fx(const fixture_t *fx, uint32_t flags,
                     nvmtl_air_decode_info_t *info, nvmtl_air_sem_module_t *mod,
                     nvmtl_air_decode_error_t *err)
{
    memset(info, 0, sizeof *info);
    memset(mod, 0, sizeof *mod);
    memset(err, 0, sizeof *err);
    return nvmtl_air_decode_semantic_ex(fx->data, fx->size, flags, info, mod, err);
}

static int __attribute__((unused)) decode_text_fx(const fixture_t *fx, uint32_t flags,
                          nvmtl_air_sem_module_t *mod, char *text, size_t text_cap,
                          size_t *len, nvmtl_air_decode_error_t *err)
{
    nvmtl_air_decode_info_t info;
    memset(mod, 0, sizeof *mod);
    memset(err, 0, sizeof *err);
    int rc = nvmtl_air_decode_semantic_ex(fx->data, fx->size, flags, &info, mod, err);
    if (rc != NVMTL_AIR_DECODE_OK) return rc;
    return nvmtl_air_decode_to_text(mod, text, text_cap, len, err);
}

/* ---- shared fixture constants and type layouts ----
 * Module constants are emitted in order 0, 1, 2, 4: value IDs 1..4.
 * Function ID is 0; arguments start at value ID 5; function-local
 * constants follow the arguments. Relative operands are fixed test inputs. */
enum {
    VID_C0 = 1, VID_C1 = 2, VID_C2 = 3, VID_C4 = 4,
    ARG0 = 5, ARG1 = 6, ARG2 = 7
};

static const char *const kTriple = "air64_v28-apple-macosx26.7.0";

static int add_i32_consts(spec_t *s)
{
    int t_i32 = 2; /* types are always void(0), ptr(1), i32(2), i64(3), fn(4) */
    cn_add(s->mconst, &s->nmconst, CK_INT, (uint32_t)t_i32, 0);
    cn_add(s->mconst, &s->nmconst, CK_INT, (uint32_t)t_i32, 1);
    cn_add(s->mconst, &s->nmconst, CK_INT, (uint32_t)t_i32, 2);
    cn_add(s->mconst, &s->nmconst, CK_INT, (uint32_t)t_i32, 4);
    return 0;
}

/* ---- positive fixture A: in-place read_write + thread_position, add 1 ---- */
static void make_add_one(spec_t *s, meta_handles_t *h)
{
    memset(s, 0, sizeof *s);
    memset(h, 0, sizeof *h);
    s->name = "item319_add_one";
    s->triple = kTriple;
    s->linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    s->declare_blocks = 1u;
    s->emit_metadata = 1;
    s->emit_function = 1;
    s->ntypes = 0;
    (void)ty_void(s);            /* t0 */
    (void)ty_ptr(s, 1u);         /* t1 ptr addrspace(1) */
    (void)ty_i32(s);             /* t2 i32 */
    (void)ty_i64(s);             /* t3 i64 */
    uint32_t pt[2] = { 1u, 2u };
    s->fn_ty = ty_func(s, 0u, pt, 2u); /* t4 void(ptr as1, i32) */
    add_i32_consts(s);
    const uint64_t i_cast[] = { 1, 3, 1 };        /* zext arg1(i32)->i64 */
    const uint64_t i_gep[] = { 3, 2, 3, 1 };      /* inbounds i32 %0, %cast */
    const uint64_t i_load[] = { 1, 2, 3, 0 };     /* load i32, align 4 */
    const uint64_t i_add[] = { 1, 8, 0 };         /* add i32 %load, 1 */
    const uint64_t i_store[] = { 3, 1, 3, 0 };    /* store i32 %add, %gep align 4 */
    add_inst(s, 3u, i_cast, 3u);
    add_inst(s, 43u, i_gep, 4u);
    add_inst(s, 20u, i_load, 4u);
    add_inst(s, 2u, i_add, 3u);
    add_inst(s, 44u, i_store, 4u);
    add_inst(s, 10u, NULL, 0u);
    add_buf_meta(s, 2u, VID_C0, VID_C0, VID_C1, VID_C1, VID_C4, VID_C4,
                 "air.read_write", "buf", &h->buf[0]);
    h->nbuf = 1;
    add_tp_meta(s, 2u, VID_C1, "tid", &h->tp);
    h->has_tp = 1;
    int args[2] = { h->buf[0].node, h->tp.node };
    finish_kernel_meta(s, 1u, args, 2, 1, h);
}

static const char kGoldenAddOne[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define void @item319_add_one(ptr addrspace(1) %0, i32 %1) {\n"
    "entry:\n"
    "  %2 = zext i32 %1 to i64\n"
    "  %3 = getelementptr inbounds i32, ptr addrspace(1) %0, i64 %2\n"
    "  %4 = load i32, ptr addrspace(1) %3, align 4\n"
    "  %5 = add i32 %4, 1\n"
    "  store i32 %5, ptr addrspace(1) %3, align 4\n"
    "  ret void\n"
    "}\n"
    "\n"
    "!air.kernel = !{!4}\n"
    "!0 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, "
    "!\"air.read_write\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", "
    "i32 4, !\"air.arg_type_align_size\", i32 4, !\"air.arg_type_name\", !\"uint\", "
    "!\"air.arg_name\", !\"buf\"}\n"
    "!1 = !{i32 1, !\"air.thread_position_in_grid\", !\"air.arg_type_name\", "
    "!\"uint\", !\"air.arg_name\", !\"tid\"}\n"
    "!2 = !{!0, !1}\n"
    "!3 = !{}\n"
    "!4 = !{ptr @item319_add_one, !3, !2}\n";

/* ---- positive fixture B: in-place, function constant 7, nuw nsw flags ---- */
static void make_add_seven(spec_t *s, meta_handles_t *h)
{
    memset(s, 0, sizeof *s);
    memset(h, 0, sizeof *h);
    s->name = "item319_add_seven";
    s->triple = kTriple;
    s->linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    s->declare_blocks = 1u;
    s->emit_metadata = 1;
    s->emit_function = 1;
    (void)ty_void(s);
    (void)ty_ptr(s, 1u);
    (void)ty_i32(s);
    (void)ty_i64(s);
    uint32_t pt[2] = { 1u, 2u };
    s->fn_ty = ty_func(s, 0u, pt, 2u);
    add_i32_consts(s);
    cn_add(s->fconst, &s->nfconst, CK_INT, 2u, 7); /* function const id 7 */
    const uint64_t i_cast[] = { 2, 3, 1 };
    const uint64_t i_gep[] = { 3, 2, 4, 1 };
    const uint64_t i_load[] = { 1, 2, 3, 0 };
    const uint64_t i_add[] = { 1, 4, 0, 3 };      /* nuw nsw */
    const uint64_t i_store[] = { 3, 1, 3, 0 };
    add_inst(s, 3u, i_cast, 3u);
    add_inst(s, 43u, i_gep, 4u);
    add_inst(s, 20u, i_load, 4u);
    add_inst(s, 2u, i_add, 4u);
    add_inst(s, 44u, i_store, 4u);
    add_inst(s, 10u, NULL, 0u);
    add_buf_meta(s, 2u, VID_C0, VID_C0, VID_C1, VID_C1, VID_C4, VID_C4,
                 "air.read_write", "buf", &h->buf[0]);
    h->nbuf = 1;
    add_tp_meta(s, 2u, VID_C1, "tid", &h->tp);
    h->has_tp = 1;
    int args[2] = { h->buf[0].node, h->tp.node };
    finish_kernel_meta(s, 1u, args, 2, 1, h);
}

static const char kGoldenAddSeven[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define void @item319_add_seven(ptr addrspace(1) %0, i32 %1) {\n"
    "entry:\n"
    "  %2 = zext i32 %1 to i64\n"
    "  %3 = getelementptr inbounds i32, ptr addrspace(1) %0, i64 %2\n"
    "  %4 = load i32, ptr addrspace(1) %3, align 4\n"
    "  %5 = add nuw nsw i32 %4, 7\n"
    "  store i32 %5, ptr addrspace(1) %3, align 4\n"
    "  ret void\n"
    "}\n"
    "\n"
    "!air.kernel = !{!4}\n"
    "!0 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, "
    "!\"air.read_write\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", "
    "i32 4, !\"air.arg_type_align_size\", i32 4, !\"air.arg_type_name\", !\"uint\", "
    "!\"air.arg_name\", !\"buf\"}\n"
    "!1 = !{i32 1, !\"air.thread_position_in_grid\", !\"air.arg_type_name\", "
    "!\"uint\", !\"air.arg_name\", !\"tid\"}\n"
    "!2 = !{!0, !1}\n"
    "!3 = !{}\n"
    "!4 = !{ptr @item319_add_seven, !3, !2}\n";

/* ---- positive fixture C: out write / in read + thread_position, add 7 ---- */
static void make_two_buffers(spec_t *s, meta_handles_t *h)
{
    memset(s, 0, sizeof *s);
    memset(h, 0, sizeof *h);
    s->name = "item319_add_two_buffers";
    s->triple = kTriple;
    s->linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    s->declare_blocks = 1u;
    s->emit_metadata = 1;
    s->emit_function = 1;
    (void)ty_void(s);
    (void)ty_ptr(s, 1u);
    (void)ty_i32(s);
    (void)ty_i64(s);
    uint32_t pt[3] = { 1u, 1u, 2u };
    s->fn_ty = ty_func(s, 0u, pt, 3u);
    add_i32_consts(s);
    cn_add(s->fconst, &s->nfconst, CK_INT, 2u, 7); /* id 8 */
    const uint64_t i_cast[] = { 2, 3, 2 };        /* sext arg2 */
    const uint64_t i_gep_in[] = { 3, 2, 4, 1 };   /* arg1 (in) */
    const uint64_t i_load[] = { 1, 2, 3, 0 };
    const uint64_t i_add[] = { 1, 4, 0 };
    const uint64_t i_gep_out[] = { 3, 2, 8, 4 };  /* arg0 (out) */
    const uint64_t i_store[] = { 1, 2, 3, 0 };
    add_inst(s, 3u, i_cast, 3u);
    add_inst(s, 43u, i_gep_in, 4u);
    add_inst(s, 20u, i_load, 4u);
    add_inst(s, 2u, i_add, 3u);
    add_inst(s, 43u, i_gep_out, 4u);
    add_inst(s, 44u, i_store, 4u);
    add_inst(s, 10u, NULL, 0u);
    add_buf_meta(s, 2u, VID_C0, VID_C0, VID_C1, VID_C1, VID_C4, VID_C4,
                 "air.write", "out", &h->buf[0]);
    add_buf_meta(s, 2u, VID_C1, VID_C1, VID_C1, VID_C1, VID_C4, VID_C4,
                 "air.read", "in", &h->buf[1]);
    h->nbuf = 2;
    add_tp_meta(s, 2u, VID_C2, "tid", &h->tp);
    h->has_tp = 1;
    int args[3] = { h->buf[0].node, h->buf[1].node, h->tp.node };
    finish_kernel_meta(s, 1u, args, 3, 1, h);
}

static const char kGoldenTwoBuffers[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define void @item319_add_two_buffers(ptr addrspace(1) %0, ptr addrspace(1) %1, i32 %2) {\n"
    "entry:\n"
    "  %3 = sext i32 %2 to i64\n"
    "  %4 = getelementptr inbounds i32, ptr addrspace(1) %1, i64 %3\n"
    "  %5 = load i32, ptr addrspace(1) %4, align 4\n"
    "  %6 = add i32 %5, 7\n"
    "  %7 = getelementptr inbounds i32, ptr addrspace(1) %0, i64 %3\n"
    "  store i32 %6, ptr addrspace(1) %7, align 4\n"
    "  ret void\n"
    "}\n"
    "\n"
    "!air.kernel = !{!5}\n"
    "!0 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, "
    "!\"air.write\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", "
    "i32 4, !\"air.arg_type_align_size\", i32 4, !\"air.arg_type_name\", !\"uint\", "
    "!\"air.arg_name\", !\"out\"}\n"
    "!1 = !{i32 1, !\"air.buffer\", !\"air.location_index\", i32 1, i32 1, "
    "!\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", "
    "i32 4, !\"air.arg_type_align_size\", i32 4, !\"air.arg_type_name\", !\"uint\", "
    "!\"air.arg_name\", !\"in\"}\n"
    "!2 = !{i32 2, !\"air.thread_position_in_grid\", !\"air.arg_type_name\", "
    "!\"uint\", !\"air.arg_name\", !\"tid\"}\n"
    "!3 = !{!0, !1, !2}\n"
    "!4 = !{}\n"
    "!5 = !{ptr @item319_add_two_buffers, !4, !3}\n";

/* ---- positive fixture D: flags/align/volatile, two buffers, add 42 ---- */
static void make_flagged(spec_t *s, meta_handles_t *h)
{
    memset(s, 0, sizeof *s);
    memset(h, 0, sizeof *h);
    s->name = "item319_add_flagged";
    s->triple = kTriple;
    s->linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    s->declare_blocks = 1u;
    s->emit_metadata = 1;
    s->emit_function = 1;
    (void)ty_void(s);
    (void)ty_ptr(s, 1u);
    (void)ty_i32(s);
    (void)ty_i64(s);
    uint32_t pt[3] = { 1u, 1u, 2u };
    s->fn_ty = ty_func(s, 0u, pt, 3u);
    add_i32_consts(s);
    cn_add(s->fconst, &s->nfconst, CK_INT, 2u, 42); /* id 8 */
    const uint64_t i_cast[] = { 2, 3, 2 };
    const uint64_t i_gep_in[] = { 7, 2, 4, 1 };    /* inbounds nuw */
    const uint64_t i_load[] = { 1, 2, 4, 1 };      /* align 8, volatile */
    const uint64_t i_add[] = { 1, 4, 0, 3 };       /* nuw nsw */
    const uint64_t i_gep_out[] = { 4, 2, 8, 4 };   /* nuw */
    const uint64_t i_store[] = { 1, 2, 4, 1 };     /* align 8, volatile */
    add_inst(s, 3u, i_cast, 3u);
    add_inst(s, 43u, i_gep_in, 4u);
    add_inst(s, 20u, i_load, 4u);
    add_inst(s, 2u, i_add, 4u);
    add_inst(s, 43u, i_gep_out, 4u);
    add_inst(s, 44u, i_store, 4u);
    add_inst(s, 10u, NULL, 0u);
    add_buf_meta(s, 2u, VID_C0, VID_C0, VID_C1, VID_C1, VID_C4, VID_C4,
                 "air.write", "out", &h->buf[0]);
    add_buf_meta(s, 2u, VID_C1, VID_C1, VID_C1, VID_C1, VID_C4, VID_C4,
                 "air.read", "in", &h->buf[1]);
    h->nbuf = 2;
    add_tp_meta(s, 2u, VID_C2, "tid", &h->tp);
    h->has_tp = 1;
    int args[3] = { h->buf[0].node, h->buf[1].node, h->tp.node };
    finish_kernel_meta(s, 1u, args, 3, 1, h);
}

static const char kGoldenFlagged[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define void @item319_add_flagged(ptr addrspace(1) %0, ptr addrspace(1) %1, i32 %2) {\n"
    "entry:\n"
    "  %3 = sext i32 %2 to i64\n"
    "  %4 = getelementptr inbounds nuw i32, ptr addrspace(1) %1, i64 %3\n"
    "  %5 = load volatile i32, ptr addrspace(1) %4, align 8\n"
    "  %6 = add nuw nsw i32 %5, 42\n"
    "  %7 = getelementptr nuw i32, ptr addrspace(1) %0, i64 %3\n"
    "  store volatile i32 %6, ptr addrspace(1) %7, align 8\n"
    "  ret void\n"
    "}\n"
    "\n"
    "!air.kernel = !{!5}\n"
    "!0 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, "
    "!\"air.write\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", "
    "i32 4, !\"air.arg_type_align_size\", i32 4, !\"air.arg_type_name\", !\"uint\", "
    "!\"air.arg_name\", !\"out\"}\n"
    "!1 = !{i32 1, !\"air.buffer\", !\"air.location_index\", i32 1, i32 1, "
    "!\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", "
    "i32 4, !\"air.arg_type_align_size\", i32 4, !\"air.arg_type_name\", !\"uint\", "
    "!\"air.arg_name\", !\"in\"}\n"
    "!2 = !{i32 2, !\"air.thread_position_in_grid\", !\"air.arg_type_name\", "
    "!\"uint\", !\"air.arg_name\", !\"tid\"}\n"
    "!3 = !{!0, !1, !2}\n"
    "!4 = !{}\n"
    "!5 = !{ptr @item319_add_flagged, !4, !3}\n";

/* ---- positive fixture E: direct pointer read/write, no thread_position ---- */
static void make_at0(spec_t *s, meta_handles_t *h)
{
    memset(s, 0, sizeof *s);
    memset(h, 0, sizeof *h);
    s->name = "item319_add_at0";
    s->triple = kTriple;
    s->linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    s->declare_blocks = 1u;
    s->emit_metadata = 1;
    s->emit_function = 1;
    (void)ty_void(s);
    (void)ty_ptr(s, 1u);
    (void)ty_i32(s);
    uint32_t pt[1] = { 1u };
    s->fn_ty = ty_func(s, 0u, pt, 1u); /* t3 void(ptr as1) */
    add_i32_consts(s);
    cn_add(s->fconst, &s->nfconst, CK_INT, 2u, 9); /* id 6 */
    const uint64_t i_load[] = { 2, 2, 3, 0 };      /* rel ptr arg0, i32, align 4 */
    const uint64_t i_add[] = { 1, 2, 0 };          /* add i32 %load, 9 */
    const uint64_t i_store[] = { 4, 1, 3, 0 };     /* store %add to arg0 */
    add_inst(s, 20u, i_load, 4u);
    add_inst(s, 2u, i_add, 3u);
    add_inst(s, 44u, i_store, 4u);
    add_inst(s, 10u, NULL, 0u);
    add_buf_meta(s, 2u, VID_C0, VID_C0, VID_C1, VID_C1, VID_C4, VID_C4,
                 "air.read_write", "buf", &h->buf[0]);
    h->nbuf = 1;
    int args[1] = { h->buf[0].node };
    finish_kernel_meta(s, 1u, args, 1, 0, h);
}

static const char kGoldenAt0[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define void @item319_add_at0(ptr addrspace(1) %0) {\n"
    "entry:\n"
    "  %1 = load i32, ptr addrspace(1) %0, align 4\n"
    "  %2 = add i32 %1, 9\n"
    "  store i32 %2, ptr addrspace(1) %0, align 4\n"
    "  ret void\n"
    "}\n"
    "\n"
    "!air.kernel = !{!3}\n"
    "!0 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, "
    "!\"air.read_write\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", "
    "i32 4, !\"air.arg_type_align_size\", i32 4, !\"air.arg_type_name\", !\"uint\", "
    "!\"air.arg_name\", !\"buf\"}\n"
    "!1 = !{!0}\n"
    "!2 = !{}\n"
    "!3 = !{ptr @item319_add_at0, !2, !1}\n";


#endif /* ITEM323_AIR_FIXTURE_H */
