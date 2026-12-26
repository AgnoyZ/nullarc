/*
 * NullArc - Item 323 strict native NVSC compute pipeline + offline capture tests.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Original hand-authored version-2 LLVM bitcode fixtures (test-local writer, no
 * LLVM tools/code/imports) exercise the production gateway v3 BUFFER_OPS subset,
 * strict compile NVSC v2 serialization, the pure-C NVSC pipeline/capture module
 * (real native dispatch preparation + PM4 packet-walk gate, no submission) and
 * an independent reference evaluator. Optional real Mesa NIR/ACO release/debug
 * parity runs when the runner passes a built libnullarc_air_nir.dylib.
 */
#include "nvmtl_air_gateway.h"
#include "nvmtl_air_loader_strict.h"
#include "nvmtl_air_decode.h"
#include "nvmtl_air_compute_capture.h"
#include "nvmtl_cache_rec.h"
#ifndef ITEM323_NO_FRONTEND
#include "nvmtl_air_nir_loader.h"
#include "nvmtl_air_nir_isa_cache.h"
#include "nvmtl_air_strict_compile.h"
#include <dlfcn.h>
#endif
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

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

static int decode_fx(const fixture_t *fx, uint32_t flags,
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

/* ---- negative fixture: unsupported i64 kernel parameter ---- */

/* ---- Item 323 test counters, forbidden probes and tiny helpers ---- */
static int g_decode_calls;
static int g_decode_ex_calls;
static int g_text_calls;
static int g_decode_fail;
int g_forbidden_calls;
void *nvmtl_test_forbidden_dlopen(const char *p, int m);
void *nvmtl_test_forbidden_dlsym(void *h, const char *s);
int nvmtl_test_forbidden_posix_spawn(void *pid, const char *path, const void *fa,
                                     const void *attr, char *const argv[], char *const envp[]);
int nvmtl_test_forbidden_LLVMParseBitcodeInContext2(void *c, void *b, void **m);
void *nvmtl_test_forbidden_LLVMRunPasses(void *m, const char *p, void *t, void *o);
int nvmtl_test_forbidden_nvmtl_run_air_opt(const char *i, const char *o);
void *nvmtl_test_forbidden_nvmtl_xlate_ready(void);
void *nvmtl_test_forbidden_dlopen(const char *p, int m)
{ (void)p; (void)m; g_forbidden_calls++; return NULL; }
void *nvmtl_test_forbidden_dlsym(void *h, const char *s)
{ (void)h; (void)s; g_forbidden_calls++; return NULL; }
int nvmtl_test_forbidden_posix_spawn(void *pid, const char *path, const void *fa,
                                     const void *attr, char *const argv[], char *const envp[])
{ (void)pid; (void)path; (void)fa; (void)attr; (void)argv; (void)envp; g_forbidden_calls++; return ENOSYS; }
int nvmtl_test_forbidden_LLVMParseBitcodeInContext2(void *c, void *b, void **m)
{ (void)c; (void)b; (void)m; g_forbidden_calls++; return 1; }
void *nvmtl_test_forbidden_LLVMRunPasses(void *m, const char *p, void *t, void *o)
{ (void)m; (void)p; (void)t; (void)o; g_forbidden_calls++; return NULL; }
int nvmtl_test_forbidden_nvmtl_run_air_opt(const char *i, const char *o)
{ (void)i; (void)o; g_forbidden_calls++; return 0; }
void *nvmtl_test_forbidden_nvmtl_xlate_ready(void)
{ g_forbidden_calls++; return NULL; }

int gw_test_decode_semantic(const uint8_t *air, size_t air_size,
                            nvmtl_air_decode_info_t *info,
                            nvmtl_air_sem_module_t *mod,
                            nvmtl_air_decode_error_t *err);
int gw_test_decode_semantic_ex(const uint8_t *air, size_t air_size, uint32_t flags,
                               nvmtl_air_decode_info_t *info,
                               nvmtl_air_sem_module_t *mod,
                               nvmtl_air_decode_error_t *err);
int gw_test_decode_to_text(const nvmtl_air_sem_module_t *mod,
                           char *out, size_t out_cap, size_t *out_len,
                           nvmtl_air_decode_error_t *err);
static int inject_decode_error(nvmtl_air_decode_info_t *info,
                               nvmtl_air_sem_module_t *mod,
                               nvmtl_air_decode_error_t *err)
{
    if (info) memset(info, 0, sizeof *info);
    if (mod) memset(mod, 0, sizeof *mod);
    if (err) {
        memset(err, 0, sizeof *err);
        err->status = NVMTL_AIR_DECODE_ERR_MALFORMED;
        err->block_id = NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID;
        err->record_code = UINT32_MAX;
        err->abbrev_id = UINT32_MAX;
    }
    return NVMTL_AIR_DECODE_ERR_MALFORMED;
}
int gw_test_decode_semantic(const uint8_t *air, size_t air_size,
                            nvmtl_air_decode_info_t *info,
                            nvmtl_air_sem_module_t *mod,
                            nvmtl_air_decode_error_t *err)
{
    g_decode_calls++;
    if (g_decode_fail) return inject_decode_error(info, mod, err);
    return nvmtl_air_decode_semantic(air, air_size, info, mod, err);
}
int gw_test_decode_semantic_ex(const uint8_t *air, size_t air_size, uint32_t flags,
                               nvmtl_air_decode_info_t *info,
                               nvmtl_air_sem_module_t *mod,
                               nvmtl_air_decode_error_t *err)
{
    g_decode_ex_calls++;
    if (g_decode_fail) return inject_decode_error(info, mod, err);
    return nvmtl_air_decode_semantic_ex(air, air_size, flags, info, mod, err);
}
int gw_test_decode_to_text(const nvmtl_air_sem_module_t *mod,
                           char *out, size_t out_cap, size_t *out_len,
                           nvmtl_air_decode_error_t *err)
{
    g_text_calls++;
    if (g_decode_fail) {
        if (err) {
            memset(err, 0, sizeof *err);
            err->status = NVMTL_AIR_DECODE_ERR_MALFORMED;
            err->block_id = NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID;
            err->record_code = UINT32_MAX;
            err->abbrev_id = UINT32_MAX;
        }
        if (out && out_cap) out[0] = 0;
        return NVMTL_AIR_DECODE_ERR_MALFORMED;
    }
    return nvmtl_air_decode_to_text(mod, out, out_cap, out_len, err);
}
static void reset_counts(void)
{
    g_decode_calls = g_decode_ex_calls = g_text_calls = 0;
    g_decode_fail = 0;
}

static int mkdir_one(const char *p)
{
    if (mkdir(p, 0700) == 0) return 1;
    return errno == EEXIST;
}
static int write_file_mem(const char *path, const void *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    const int ok = len == 0u || fwrite(data, 1u, len, f) == len;
    fclose(f);
    return ok;
}
static uint8_t *read_file_mem(const char *path, size_t *out_len)
{
    *out_len = 0u;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    const long n = ftell(f);
    if (n < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    uint8_t *b = (uint8_t *)malloc((size_t)n ? (size_t)n : 1u);
    if (!b) { fclose(f); return NULL; }
    if (n > 0 && fread(b, 1u, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return NULL; }
    fclose(f);
    *out_len = (size_t)n;
    return b;
}
static int gateway_path_for(const char *cdir, const fixture_t *fx,
                            uint32_t stage, const char *entry, uint32_t opts,
                            char *path, size_t cap)
{
    char key[65];
    int rc = entry
        ? nullarc_air_gateway_cache_key(fx->data, fx->size, stage, entry, opts, key)
        : nullarc_air_gateway_cache_key_auto(fx->data, fx->size, opts, key);
    if (rc != NVMTL_AIR_GATEWAY_OK) return 0;
    const int w = snprintf(path, cap, "%s/%s/%s%s", cdir, NVMTL_AIR_GATEWAY_CACHE_NAMESPACE,
                           key, NVMTL_AIR_GATEWAY_CACHE_EXT);
    return w > 0 && (size_t)w < cap;
}

/* ---- independent evaluator over the decoded semantic model ---- */
#define EVAL_MAX_VALS 32u
static int eval_resolve(const nvmtl_air_sem_module_t *mod, const uint64_t *args,
                        const uint64_t *inst_vals,
                        const nvmtl_air_sem_value_t *v, uint64_t *out)
{
    if (v->kind == NVMTL_AIR_SEM_VALUE_ARGUMENT) {
        if (v->index >= mod->functions[0].param_count) return 0;
        *out = args[v->index];
        return 1;
    }
    if (v->kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION) {
        if (v->index >= mod->functions[0].inst_count) return 0;
        *out = inst_vals[v->index];
        return 1;
    }
    if (v->kind == NVMTL_AIR_SEM_VALUE_CONSTANT) {
        if (v->index >= mod->const_count) return 0;
        *out = mod->constants[v->index].bits;
        return 1;
    }
    return 0;
}
static int eval_kernel(const nvmtl_air_sem_module_t *mod,
                       uint32_t bufs[2][4], uint32_t gid)
{
    const nvmtl_air_sem_function_t *fn = &mod->functions[0];
    if (fn->inst_count > NVMTL_AIR_SEM_MAX_INSTRS) return 0;
    uint64_t args[MAX_PARAMS];
    uint64_t vals[NVMTL_AIR_SEM_MAX_INSTRS];
    memset(args, 0, sizeof args);
    memset(vals, 0, sizeof vals);
    for (uint32_t i = 0; i < fn->param_count; i++) {
        const nvmtl_air_sem_arg_t *a = &fn->arg_info[i];
        if (a->kind == NVMTL_AIR_SEM_ARG_KIND_BUFFER)
            args[i] = ((uint64_t)a->location_index << 32);
        else if (a->kind == NVMTL_AIR_SEM_ARG_KIND_THREAD_POS_GRID)
            args[i] = gid;
        else
            return 0;
    }
    for (uint32_t i = 0; i < fn->inst_count; i++) {
        const nvmtl_air_sem_inst_t *in = &fn->insts[i];
        uint64_t a = 0, b = 0;
        switch (in->kind) {
        case NVMTL_AIR_SEM_INST_CAST:
            if (!eval_resolve(mod, args, vals, &in->operands[0], &a)) return 0;
            if (in->opcode == NVMTL_AIR_SEM_CAST_ZEXT) vals[i] = (uint32_t)a;
            else if (in->opcode == NVMTL_AIR_SEM_CAST_SEXT) vals[i] = (uint64_t)(int64_t)(int32_t)a;
            else return 0;
            break;
        case NVMTL_AIR_SEM_INST_GEP: {
            if (!eval_resolve(mod, args, vals, &in->operands[0], &a) ||
                !eval_resolve(mod, args, vals, &in->operands[1], &b)) return 0;
            const uint32_t bid = (uint32_t)(a >> 32);
            const uint32_t off = (uint32_t)(a & 0xffffffffu);
            const uint32_t noff = off + (uint32_t)(b * 4u);
            vals[i] = ((uint64_t)bid << 32) | noff;
            break;
        }
        case NVMTL_AIR_SEM_INST_LOAD: {
            if (!eval_resolve(mod, args, vals, &in->operands[0], &a)) return 0;
            const uint32_t bid = (uint32_t)(a >> 32);
            const uint32_t off = (uint32_t)(a & 0xffffffffu);
            if (bid >= 2u || (off % 4u) != 0u || off / 4u >= 4u) return 0;
            vals[i] = bufs[bid][off / 4u];
            break;
        }
        case NVMTL_AIR_SEM_INST_ADD:
            if (!eval_resolve(mod, args, vals, &in->operands[0], &a) ||
                !eval_resolve(mod, args, vals, &in->operands[1], &b)) return 0;
            vals[i] = (uint32_t)(a + b);
            break;
        case NVMTL_AIR_SEM_INST_STORE: {
            if (!eval_resolve(mod, args, vals, &in->operands[0], &a) ||
                !eval_resolve(mod, args, vals, &in->operands[1], &b)) return 0;
            const uint32_t bid = (uint32_t)(b >> 32);
            const uint32_t off = (uint32_t)(b & 0xffffffffu);
            if (bid >= 2u || (off % 4u) != 0u || off / 4u >= 4u) return 0;
            bufs[bid][off / 4u] = (uint32_t)a;
            break;
        }
        default:
            return 0;
        }
    }
    (void)EVAL_MAX_VALS;
    return 1;
}

static void expect_gateway_text(const nvmtl_air_gateway_result_t *r, const char *want)
{
    CHECK(r->text != NULL);
    if (!r->text) return;
    CHECK_EQ(r->text_len, strlen(want));
    CHECK_STR(r->text, want);
}

/* ---- gateway v3 BUFFER_OPS + isolated cache tests (hermetic) ---- */
static void test_gateway_buffer_ops(const char *root)
{
    char cdir[PATH_MAX], v2dir[PATH_MAX], v2file[PATH_MAX], recpath[PATH_MAX];
    snprintf(cdir, sizeof cdir, "%s/gw323", root);
    CHECK(mkdir_one(cdir));
    snprintf(v2dir, sizeof v2dir, "%s/air-cache-gateway-v2", cdir);
    CHECK(mkdir_one(v2dir));
    snprintf(v2file, sizeof v2file, "%s/legacy-v2.airgw", v2dir);
    static const char v2sent[] = "legacy v2 gateway namespace sentinel\n";
    CHECK(write_file_mem(v2file, v2sent, sizeof v2sent - 1u));

    struct { void (*mk)(spec_t *, meta_handles_t *); const char *entry; const char *golden;
             uint32_t nbuf; uint32_t access[2]; uint32_t flags[2]; uint32_t has_tp; } cases[] = {
        { make_add_one, "item319_add_one", kGoldenAddOne, 1u, {3u, 0u}, {3u, 0u}, 1u },
        { make_add_seven, "item319_add_seven", kGoldenAddSeven, 1u, {3u, 0u}, {3u, 0u}, 1u },
        { make_two_buffers, "item319_add_two_buffers", kGoldenTwoBuffers, 2u, {2u, 1u}, {3u, 3u}, 1u },
        { make_flagged, "item319_add_flagged", kGoldenFlagged, 2u, {2u, 1u}, {3u, 3u}, 1u },
        { make_at0, "item319_add_at0", kGoldenAt0, 1u, {3u, 0u}, {1u, 0u}, 0u },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        spec_t s; meta_handles_t h; fixture_t fx;
        memset(&s, 0, sizeof s);
        cases[i].mk(&s, &h);
        build_fixture(&s, &fx);
        char entry[64];
        snprintf(entry, sizeof entry, "%s", cases[i].entry);
        /* The fixture struct name is the entry name; golden text matches it. */
        nvmtl_air_gateway_result_t cold, warm, warm2;
        nvmtl_air_gateway_diag_t dc, dw;
        reset_counts();
        g_forbidden_calls = 0;
        const int grc = nullarc_air_gateway_bytes_to_text_auto(fx.data, fx.size, 0u, NULL,
                                                        cdir, 0u, &cold, &dc);
        if (grc != NVMTL_AIR_GATEWAY_OK)
            fprintf(stderr, "DEBUG gateway %s rc=%d dec=%d block=%u rec=%u guard=%d\n",
                    entry, grc, dc.decode_status, dc.decode_block_id, dc.decode_record_code,
                    dc.guard_reason);
        CHECK_EQ(grc, NVMTL_AIR_GATEWAY_OK);
        expect_gateway_text(&cold, cases[i].golden);
        CHECK_EQ(cold.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
        CHECK_EQ(cold.stage, NVMTL_AIR_GATEWAY_STAGE_COMPUTE);
        CHECK_STR(cold.entry_name, entry);
        CHECK_EQ(dc.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS);
        CHECK_EQ(dc.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_STORED);
        CHECK_EQ(dc.decoder_id, NVMTL_AIR_GATEWAY_DECODER_ID_V3);
        CHECK_EQ(g_forbidden_calls, 0);
        CHECK(cold.compute.present == 1u);
        CHECK_EQ(cold.compute.mode, NVMTL_AIR_GATEWAY_COMPUTE_MODE_BUFFER_OPS);
        CHECK_EQ(cold.compute.n_buffers, cases[i].nbuf);
        CHECK_EQ(cold.compute.n_scalars, 0u);
        CHECK_EQ(cold.compute.has_thread_position, cases[i].has_tp);
        CHECK_EQ(cold.compute.buffer_type_size[0], 4u);
        CHECK_EQ(cold.compute.buffer_type_align[0], 4u);
        for (uint32_t b = 0; b < cases[i].nbuf; b++) {
            CHECK_EQ(cold.compute.buffer_binding[b], b);
            CHECK_EQ(cold.compute.buffer_access[b], cases[i].access[b]);
            CHECK_EQ(cold.compute.buffer_flags[b], cases[i].flags[b]);
        }
        CHECK_EQ(g_decode_calls + g_decode_ex_calls >= 1, 1);
        CHECK_EQ(g_text_calls, 1);
        if (i == 0u) CHECK_EQ(g_decode_ex_calls, 2); /* FLOAT_VECTOR refused + BUFFER_OPS decode */
        nullarc_air_gateway_free(&cold);

        reset_counts();
        CHECK_EQ(nullarc_air_gateway_bytes_to_text_auto(fx.data, fx.size, 0u, NULL,
                                                        cdir, 0u, &warm, &dw),
                 NVMTL_AIR_GATEWAY_OK);
        expect_gateway_text(&warm, cases[i].golden);
        CHECK_EQ(warm.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
        CHECK_EQ(dw.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
        CHECK_EQ(dw.decoder_id, NVMTL_AIR_GATEWAY_DECODER_ID_V3);
        CHECK_EQ(g_decode_calls + g_decode_ex_calls, 0);
        CHECK_EQ(g_text_calls, 0);
        CHECK_EQ(g_forbidden_calls, 0);
        CHECK_EQ(warm.compute.mode, NVMTL_AIR_GATEWAY_COMPUTE_MODE_BUFFER_OPS);
        CHECK_EQ(warm.compute.n_buffers, cases[i].nbuf);
        for (uint32_t b = 0; b < cases[i].nbuf; b++) {
            CHECK_EQ(warm.compute.buffer_access[b], cases[i].access[b]);
            CHECK_EQ(warm.compute.buffer_flags[b], cases[i].flags[b]);
        }
        nullarc_air_gateway_free(&warm);

        reset_counts();
        CHECK_EQ(nullarc_air_gateway_bytes_to_text(fx.data, fx.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_COMPUTE, entry,
                                                   cdir, 0u, &warm2, &dw),
                 NVMTL_AIR_GATEWAY_OK);
        expect_gateway_text(&warm2, cases[i].golden);
        CHECK_EQ(warm2.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
        CHECK_EQ(g_text_calls, 1);
        nullarc_air_gateway_free(&warm2);
        reset_counts();
        CHECK_EQ(nullarc_air_gateway_bytes_to_text(fx.data, fx.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_COMPUTE, entry,
                                                   cdir, 0u, &warm2, &dw),
                 NVMTL_AIR_GATEWAY_OK);
        expect_gateway_text(&warm2, cases[i].golden);
        CHECK_EQ(warm2.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
        CHECK_EQ(g_decode_calls + g_decode_ex_calls, 0);
        CHECK_EQ(g_text_calls, 0);
        nullarc_air_gateway_free(&warm2);
    }

    /* Legacy v2 namespace is never touched. */
    size_t v2n = 0u;
    uint8_t *v2b = read_file_mem(v2file, &v2n);
    CHECK(v2b != NULL);
    if (v2b) {
        CHECK_EQ(v2n, sizeof v2sent - 1u);
        CHECK(memcmp(v2b, v2sent, v2n) == 0);
        free(v2b);
    }
    /* v2 directory still only contains the sentinel. */
    {
        DIR *d = opendir(v2dir);
        int count = 0;
        if (d) {
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..")) count++;
            }
            closedir(d);
        }
        CHECK_EQ(count, 1);
    }

    /* Corrupt v3 record is rejected and regenerated; summary-only payload
     * mutation is refused without changing the returned text. */
    {
        spec_t s; meta_handles_t h; fixture_t fx;
        make_add_one(&s, &h);
        build_fixture(&s, &fx);
        CHECK(gateway_path_for(cdir, &fx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                               "item319_add_one", 0u, recpath, sizeof recpath));
        CHECK(write_file_mem(recpath, "junk", 4u));
        nvmtl_air_gateway_result_t r; nvmtl_air_gateway_diag_t d;
        reset_counts();
        CHECK_EQ(nullarc_air_gateway_bytes_to_text(fx.data, fx.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                                   "item319_add_one", cdir, 0u, &r, &d),
                 NVMTL_AIR_GATEWAY_OK);
        expect_gateway_text(&r, kGoldenAddOne);
        CHECK_EQ(r.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
        CHECK_EQ(d.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_REJECTED);
        CHECK_EQ(d.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_STORED);
        CHECK_EQ(g_decode_ex_calls, 1);
        nullarc_air_gateway_free(&r);

        size_t flen = 0u;
        uint8_t *fb = read_file_mem(recpath, &flen);
        CHECK(fb != NULL);
        if (fb) {
            const uint8_t *pl = NULL; size_t plen = 0u;
            CHECK_EQ(nvmtl_cache_decode(fb, flen, NVMTL_AIR_GATEWAY_MAX_PAYLOAD_BYTES,
                                        NVMTL_AIR_GATEWAY_RECORD_KIND, &pl, &plen),
                     NVMTL_CACHE_OK);
            if (pl && plen > NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES) {
                uint8_t *mut = (uint8_t *)malloc(plen);
                CHECK(mut != NULL);
                if (mut) {
                    memcpy(mut, pl, plen);
                    nvmtl_cache_put32(mut + NVMTL_AIR_GATEWAY_COMPUTE_SUMMARY_OFFSET + 4u, 9u); /* mode */
                    const size_t rl = nvmtl_cache_encoded_size(plen);
                    uint8_t *rec = (uint8_t *)malloc(rl);
                    CHECK(rec != NULL);
                    if (rec) {
                        CHECK_EQ(nvmtl_cache_encode(rec, rl, mut, plen,
                                                    NVMTL_AIR_GATEWAY_RECORD_KIND), 0);
                        CHECK(write_file_mem(recpath, rec, rl));
                        free(rec);
                    }
                    free(mut);
                }
                reset_counts();
                CHECK_EQ(nullarc_air_gateway_bytes_to_text(fx.data, fx.size,
                                                           NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                                           "item319_add_one", cdir, 0u, &r, &d),
                         NVMTL_AIR_GATEWAY_OK);
                expect_gateway_text(&r, kGoldenAddOne);
                CHECK_EQ(r.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
                CHECK_EQ(d.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_REJECTED);
                CHECK_EQ(d.cache_reason, NVMTL_AIR_GATEWAY_CACHE_REASON_PAYLOAD_FORMAT);
                nullarc_air_gateway_free(&r);
            }
            free(fb);
        }
    }

    /* Unsupported semantics fail closed (read-only buffer with a store). */
    {
        spec_t s; meta_handles_t h; fixture_t fx;
        memset(&s, 0, sizeof s); memset(&h, 0, sizeof h);
        s.name = "item323_ro_store";
        s.triple = "air64_v28-apple-macosx26.7.0";
        s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
        s.declare_blocks = 1u; s.emit_metadata = 1; s.emit_function = 1;
        (void)ty_void(&s); (void)ty_ptr(&s, 1u); (void)ty_i32(&s); (void)ty_i64(&s);
        uint32_t pt[2] = { 1u, 2u };
        s.fn_ty = ty_func(&s, 0u, pt, 2u);
        add_i32_consts(&s);
        const uint64_t i_cast[] = { 1, 3, 1 };
        const uint64_t i_gep[] = { 3, 2, 3, 1 };
        const uint64_t i_load[] = { 1, 2, 3, 0 };
        const uint64_t i_add[] = { 1, 8, 0 };
        const uint64_t i_store[] = { 3, 1, 3, 0 };
        add_inst(&s, 3u, i_cast, 3u);
        add_inst(&s, 43u, i_gep, 4u);
        add_inst(&s, 20u, i_load, 4u);
        add_inst(&s, 2u, i_add, 3u);
        add_inst(&s, 44u, i_store, 4u);
        add_inst(&s, 10u, NULL, 0u);
        add_buf_meta(&s, 2u, VID_C0, VID_C0, VID_C1, VID_C1, VID_C4, VID_C4,
                     "air.read", "buf", &h.buf[0]);
        h.nbuf = 1;
        add_tp_meta(&s, 2u, VID_C1, "tid", &h.tp);
        h.has_tp = 1;
        int args[2] = { h.buf[0].node, h.tp.node };
        finish_kernel_meta(&s, 1u, args, 2, 1, &h);
        build_fixture(&s, &fx);
        nvmtl_air_gateway_result_t r; nvmtl_air_gateway_diag_t d;
        CHECK_EQ(nullarc_air_gateway_bytes_to_text_auto(fx.data, fx.size, 0u, NULL,
                                                        cdir, 0u, &r, &d),
                 NVMTL_AIR_GATEWAY_ERR_DECODE);
        CHECK(r.text == NULL);
        CHECK_EQ(g_forbidden_calls, 0);
    }
}

/* ---- strict NVSC pipeline/capture tests ---- */
static void check_pipeline_capture_add_one(const nvmtl_air_compute_pipeline_t *pipe,
                                           uint64_t expected_isa_fnv)
{
    nvmtl_air_compute_pipeline_info_t info;
    CHECK_EQ(nvmtl_air_compute_pipeline_info(pipe, &info), NVMTL_AIR_COMPUTE_OK);
    CHECK_STR(info.entry_name, "item319_add_one");
    CHECK_EQ(info.stage, NVMTL_AIR_NVSC_STAGE_COMPUTE);
    CHECK_EQ(info.native_kind, NVMTL_AIR_NVSC_NATIVE_COMPUTE);
    CHECK_EQ(info.mode, NVMTL_AIR_NVSC_COMPUTE_MODE_BUFFER_OPS);
    CHECK_EQ(info.n_buffers, 1u);
    CHECK_EQ(info.n_scalars, 0u);
    CHECK_EQ(info.wave_size, 32u);
    CHECK_EQ(info.isa_bytes >= 4u, 1);
    CHECK_EQ(info.buffer_binding[0], 0u);
    CHECK_EQ(info.buffer_access[0], 3u);
    CHECK_EQ(info.buffer_flags[0], NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED |
                                   NVMTL_AIR_NVSC_BUFFER_FLAG_THREAD_EXTENT);
    CHECK_EQ(info.has_thread_position, 1u);
    CHECK_EQ(info.tg[0], 64u);
    CHECK_EQ(info.tg[1], 1u);
    CHECK_EQ(info.tg[2], 1u);
    if (expected_isa_fnv) CHECK(info.isa_fnv1a64 == expected_isa_fnv);

    nvmtl_air_compute_capture_t *cap = NULL;
    char err[256]; err[0] = 0;
    CHECK_EQ(nvmtl_air_compute_capture_create(&cap, err, sizeof err), NVMTL_AIR_COMPUTE_OK);
    CHECK(cap != NULL);
    if (!cap) return;
    /* Missing pipeline, missing binding, invalid index/alignment/bounds/lifetime. */
    uint32_t grid[3] = { 1u, 1u, 1u }, tg[3] = { 64u, 1u, 1u };
    CHECK_EQ(nvmtl_air_compute_capture_dispatch(cap, grid, tg, err, sizeof err),
             NVMTL_AIR_COMPUTE_ERR_NO_PIPELINE);
    CHECK_EQ(nvmtl_air_compute_capture_set_pipeline(cap, (nvmtl_air_compute_pipeline_t *)pipe),
             NVMTL_AIR_COMPUTE_OK);
    CHECK_EQ(nvmtl_air_compute_capture_dispatch(cap, grid, tg, err, sizeof err),
             NVMTL_AIR_COMPUTE_ERR_BIND_UNBOUND);
    CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 0u, 0x1000u, 0u, 256u),
             NVMTL_AIR_COMPUTE_ERR_BIND_LIFETIME);
    CHECK_EQ(nvmtl_air_compute_capture_resource_add(cap, 0x1000u, 0x700000000000ull, 256u),
             NVMTL_AIR_COMPUTE_OK);
    CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 32u, 0x1000u, 0u, 256u),
             NVMTL_AIR_COMPUTE_ERR_BIND_INDEX);
    CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 0u, 0x1000u, 1u, 256u),
             NVMTL_AIR_COMPUTE_ERR_BIND_ALIGN);
    CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 0u, 0x1000u, 0u, 128u),
             NVMTL_AIR_COMPUTE_ERR_BIND_BOUNDS);
    uint32_t badtg[3] = { 32u, 1u, 1u };
    CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 0u, 0x1000u, 0u, 256u),
             NVMTL_AIR_COMPUTE_OK);
    CHECK_EQ(nvmtl_air_compute_capture_dispatch(cap, grid, badtg, err, sizeof err),
             NVMTL_AIR_COMPUTE_ERR_DISPATCH_TG);
    uint32_t badgrid[3] = { 1u, 1u, 2u };
    CHECK_EQ(nvmtl_air_compute_capture_dispatch(cap, badgrid, tg, err, sizeof err),
             NVMTL_AIR_COMPUTE_ERR_DISPATCH_GRID);
    /* 2 grid blocks / 128 threads need 512 bytes; 256 is too short. */
    uint32_t grid2[3] = { 2u, 1u, 1u };
    CHECK_EQ(nvmtl_air_compute_capture_dispatch(cap, grid2, tg, err, sizeof err),
             NVMTL_AIR_COMPUTE_ERR_DISPATCH_BOUNDS);
    /* Resource release before first bind fails; capture-held lifetime succeeds. */
    CHECK_EQ(nvmtl_air_compute_capture_resource_add(cap, 0x2000u, 0x710000000000ull, 64u),
             NVMTL_AIR_COMPUTE_OK);
    CHECK_EQ(nvmtl_air_compute_capture_resource_release(cap, 0x2000u), NVMTL_AIR_COMPUTE_OK);
    CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 1u, 0x2000u, 0u, 64u),
             NVMTL_AIR_COMPUTE_ERR_BIND_LIFETIME);
    CHECK_EQ(nvmtl_air_compute_capture_resource_release(cap, 0x1000u), NVMTL_AIR_COMPUTE_OK);
    uint32_t refs = 0u;
    CHECK_EQ(nvmtl_air_compute_capture_resource_refs(cap, 0x1000u, &refs), NVMTL_AIR_COMPUTE_OK);
    CHECK(refs >= 1u);
    CHECK_EQ(nvmtl_air_compute_capture_dispatch(cap, grid, tg, err, sizeof err),
             NVMTL_AIR_COMPUTE_OK);
    CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(cap), 1u);
    CHECK_EQ(nvmtl_air_compute_capture_resource_refs(cap, 0x1000u, &refs), NVMTL_AIR_COMPUTE_OK);
    CHECK(refs >= 2u);
    CHECK_EQ(nvmtl_air_compute_capture_validate(cap, err, sizeof err), NVMTL_AIR_COMPUTE_OK);
    nvmtl_air_compute_dispatch_record_t rec;
    CHECK_EQ(nvmtl_air_compute_capture_dispatch_record(cap, 0u, &rec), NVMTL_AIR_COMPUTE_OK);
    CHECK_EQ(rec.buffer_count, 1u);
    CHECK_EQ(rec.buffer_binding[0], 0u);
    CHECK_EQ(rec.buffer_offset[0], 0u);
    CHECK_EQ(rec.buffer_length[0], 256u);
    CHECK_EQ(rec.buffer_required[0], 256u);
    CHECK_EQ(rec.buffer_access[0], 3u);
    CHECK_EQ(rec.x_threads, 64u);
    CHECK_EQ(rec.pm4_status, (long long)NVMTL_PM4_OK);
    CHECK(rec.pm4_dwords > 0u && rec.pm4_dwords <= NVMTL_AIR_COMPUTE_MAX_PM4_DWORDS);
    CHECK_EQ(rec.n_user_data, info.user_sgpr_count);
    CHECK_EQ(rec.n_user_data, 2u);
    const uint64_t va = 0x700000000000ull;
    CHECK_EQ(rec.user_data[0], (uint32_t)(va & 0xFFFFFFFFu));
    CHECK_EQ(rec.user_data[1], (uint32_t)(va >> 32));
    CHECK(rec.pipeline.isa_fnv1a64 == info.isa_fnv1a64);
    printf("EVIDENCE item323_add_one isa_bytes=%u instructions=%u vgprs=%u sgprs=%u "
           "rsrc1=0x%08x rsrc2=0x%08x rsrc3=0x%08x user_sgprs=%u buffers=%u binding=%u "
           "access=%u flags=%u tg=%ux%ux%u fnv1a=%016llx pm4_dwords=%u pm4_first=0x%08x pm4_last=0x%08x\n",
           info.isa_bytes, info.instructions, info.vgprs, info.sgprs,
           info.rsrc1, info.rsrc2, info.rsrc3, info.user_sgpr_count, info.n_buffers,
           info.buffer_binding[0], info.buffer_access[0], info.buffer_flags[0],
           info.tg[0], info.tg[1], info.tg[2], (unsigned long long)info.isa_fnv1a64,
           rec.pm4_dwords, rec.pm4_ib[0], rec.pm4_ib[rec.pm4_dwords - 1u]);
    /* dispatchThreads equivalent */
    nvmtl_air_compute_capture_unbind_buffer(cap, 0u);
    CHECK_EQ(nvmtl_air_compute_capture_resource_add(cap, 0x3000u, 0x720000000000ull, 512u),
             NVMTL_AIR_COMPUTE_OK);
    CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 0u, 0x3000u, 0u, 512u),
             NVMTL_AIR_COMPUTE_OK);
    uint32_t threads[3] = { 128u, 1u, 1u };
    CHECK_EQ(nvmtl_air_compute_capture_dispatch_threads(cap, threads, tg, err, sizeof err),
             NVMTL_AIR_COMPUTE_OK);
    CHECK_EQ(nvmtl_air_compute_capture_dispatch_count(cap), 2u);
    CHECK_EQ(nvmtl_air_compute_capture_validate(cap, err, sizeof err), NVMTL_AIR_COMPUTE_OK);
    nvmtl_air_compute_capture_destroy(cap);
}

static void test_synthetic_pipeline_capture(void)
{
    uint8_t blob[NVMTL_AIR_NVSC_HEADER_BYTES + 64u];
    memset(blob, 0, sizeof blob);
    const char *entry = "item323_syn";
    const size_t entry_len = strlen(entry);
    const char *text = "target triple = \"air64\"\n\n";
    const size_t text_len = strlen(text);
    const uint32_t isa = 0xBFB00000u;
    const size_t total = NVMTL_AIR_NVSC_HEADER_BYTES + entry_len + text_len + sizeof isa;
    uint8_t *b = (uint8_t *)calloc(1u, total);
    CHECK(b != NULL);
    if (!b) return;
    memcpy(b + NVMTL_AIR_NVSC_OFF_MAGIC, "NVSC", 4u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_VERSION, NVMTL_AIR_NVSC_VERSION);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_STAGE, NVMTL_AIR_NVSC_STAGE_COMPUTE);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_NATIVE_KIND, NVMTL_AIR_NVSC_NATIVE_COMPUTE);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_ENTRY_LEN, (uint32_t)entry_len);
    nvmtl_cache_put64(b + NVMTL_AIR_NVSC_OFF_ISA_LEN, sizeof isa);
    nvmtl_cache_put64(b + NVMTL_AIR_NVSC_OFF_TEXT_LEN, text_len);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_RSRC1, 0u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_RSRC2, 4u); /* 2 user SGPRs at shift 1 */
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_INSTRUCTIONS, 1u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_ARG_ABI, NULLARC_AIR_NIR_LAYOUT_DIRECT);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_WAVE_SIZE, 32u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_USER_SGPR_COUNT, 2u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_N_BUFFERS, 1u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_N_SCALARS, 0u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_N_ARG_SLOTS, 1u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_LAYOUT_VALID, 1u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_TG0, 64u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_TG1, 1u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_TG2, 1u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_PARAM_COUNT, 2u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_HAS_THREAD_POS, 1u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_THREAD_POS_PARAM, 1u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_COMPUTE_MODE, NVMTL_AIR_NVSC_COMPUTE_MODE_BUFFER_OPS);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_SUMMARY_PRESENT, 1u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_PARAM, 0u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_BINDING, 0u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_ACCESS, 3u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_SIZE, 4u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_ALIGN, 4u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_BUFFER_FLAGS,
                      NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED | NVMTL_AIR_NVSC_BUFFER_FLAG_THREAD_EXTENT);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_ARG_SLOTS + 0u, NULLARC_AIR_NIR_SLOT_BUFFER);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_ARG_SLOTS + 4u, 0u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_ARG_SLOTS + 8u, 0u);
    nvmtl_cache_put32(b + NVMTL_AIR_NVSC_OFF_ARG_SLOTS + 12u, 2u);
    memcpy(b + NVMTL_AIR_NVSC_HEADER_BYTES, entry, entry_len);
    memcpy(b + NVMTL_AIR_NVSC_HEADER_BYTES + entry_len, text, text_len);
    memcpy(b + NVMTL_AIR_NVSC_HEADER_BYTES + entry_len + text_len, &isa, sizeof isa);

    nvmtl_air_compute_pipeline_t *p = NULL;
    char err[256]; err[0] = 0;
    CHECK_EQ(nvmtl_air_compute_pipeline_create(b, total, &p, err, sizeof err), NVMTL_AIR_COMPUTE_OK);
    CHECK(p != NULL);
    if (p) {
        nvmtl_air_compute_pipeline_info_t info;
        CHECK_EQ(nvmtl_air_compute_pipeline_info(p, &info), NVMTL_AIR_COMPUTE_OK);
        CHECK_STR(info.entry_name, entry);
        CHECK_EQ(info.n_buffers, 1u);
        CHECK_EQ(info.has_thread_position, 1u);
        CHECK_EQ(info.isa_bytes, 4u);

        /* Negative NVSC parse mutations. */
        struct { size_t off; uint32_t val; int want; const char *label; } muts[] = {
            { NVMTL_AIR_NVSC_OFF_VERSION, 99u, NVMTL_AIR_COMPUTE_ERR_NVSC_VERSION, "version" },
            { NVMTL_AIR_NVSC_OFF_STAGE, NVMTL_AIR_NVSC_STAGE_VERTEX, NVMTL_AIR_COMPUTE_ERR_NVSC_STAGE, "stage" },
            { NVMTL_AIR_NVSC_OFF_NATIVE_KIND, NVMTL_AIR_NVSC_NATIVE_GRAPHICS, NVMTL_AIR_COMPUTE_ERR_NVSC_KIND, "kind" },
            { NVMTL_AIR_NVSC_OFF_WAVE_SIZE, 16u, NVMTL_AIR_COMPUTE_ERR_NVSC_ISA, "wave" },
            { NVMTL_AIR_NVSC_OFF_SUMMARY_PRESENT, 0u, NVMTL_AIR_COMPUTE_ERR_NVSC_SUMMARY, "summary" },
            { NVMTL_AIR_NVSC_OFF_LAYOUT_VALID, 0u, NVMTL_AIR_COMPUTE_ERR_NVSC_LAYOUT, "layout" },
            { NVMTL_AIR_NVSC_OFF_BUFFER_ACCESS, 9u, NVMTL_AIR_COMPUTE_ERR_NVSC_SUMMARY, "access" },
            { NVMTL_AIR_NVSC_OFF_RESERVED_END, 1u, NVMTL_AIR_COMPUTE_ERR_NVSC_FIELD, "reserved" },
        };
        for (size_t i = 0; i < sizeof muts / sizeof muts[0]; i++) {
            uint8_t *m = (uint8_t *)malloc(total);
            CHECK(m != NULL);
            if (!m) continue;
            memcpy(m, b, total);
            nvmtl_cache_put32(m + muts[i].off, muts[i].val);
            nvmtl_air_compute_pipeline_t *bad = NULL;
            char e2[256]; e2[0] = 0;
            const int rc = nvmtl_air_compute_pipeline_create(m, total, &bad, e2, sizeof e2);
            CHECK_EQ(rc, muts[i].want);
            CHECK(bad == NULL);
            CHECK(e2[0] != 0);
            free(m);
        }
        {
            uint8_t *m = (uint8_t *)malloc(total);
            CHECK(m != NULL);
            if (m) {
                memcpy(m, b, total);
                m[0] = 'X';
                nvmtl_air_compute_pipeline_t *bad = NULL; char e2[64]; e2[0] = 0;
                CHECK_EQ(nvmtl_air_compute_pipeline_create(m, total, &bad, e2, sizeof e2),
                         NVMTL_AIR_COMPUTE_ERR_NVSC_MAGIC);
                free(m);
            }
        }
        {
            uint8_t *m = (uint8_t *)malloc(total - 1u);
            CHECK(m != NULL);
            if (m) {
                memcpy(m, b, total - 1u);
                nvmtl_air_compute_pipeline_t *bad = NULL; char e2[64]; e2[0] = 0;
                CHECK_EQ(nvmtl_air_compute_pipeline_create(m, total - 1u, &bad, e2, sizeof e2),
                         NVMTL_AIR_COMPUTE_ERR_NVSC_SIZE);
                free(m);
            }
        }
        {
            uint8_t *m = (uint8_t *)malloc(total);
            CHECK(m != NULL);
            if (m) {
                memcpy(m, b, total);
                nvmtl_cache_put32(m + total - 4u, 0u); /* corrupt ISA endpgm */
                nvmtl_air_compute_pipeline_t *bad = NULL; char e2[64]; e2[0] = 0;
                CHECK_EQ(nvmtl_air_compute_pipeline_create(m, total, &bad, e2, sizeof e2),
                         NVMTL_AIR_COMPUTE_ERR_NVSC_ISA);
                free(m);
            }
        }

        /* Capture and real native dispatch/PM4 gate on the synthetic pipeline. */
        nvmtl_air_compute_capture_t *cap = NULL;
        CHECK_EQ(nvmtl_air_compute_capture_create(&cap, err, sizeof err), NVMTL_AIR_COMPUTE_OK);
        if (cap) {
            CHECK_EQ(nvmtl_air_compute_capture_set_pipeline(cap, p), NVMTL_AIR_COMPUTE_OK);
            CHECK_EQ(nvmtl_air_compute_capture_resource_add(cap, 0x55u, 0x600000000000ull, 256u),
                     NVMTL_AIR_COMPUTE_OK);
            CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 0u, 0x55u, 0u, 256u),
                     NVMTL_AIR_COMPUTE_OK);
            uint32_t g[3] = { 1u, 1u, 1u }, t[3] = { 64u, 1u, 1u };
            CHECK_EQ(nvmtl_air_compute_capture_dispatch(cap, g, t, err, sizeof err),
                     NVMTL_AIR_COMPUTE_OK);
            CHECK_EQ(nvmtl_air_compute_capture_validate(cap, err, sizeof err), NVMTL_AIR_COMPUTE_OK);
            nvmtl_air_compute_dispatch_record_t rec;
            CHECK_EQ(nvmtl_air_compute_capture_dispatch_record(cap, 0u, &rec), NVMTL_AIR_COMPUTE_OK);
            CHECK(rec.pm4_dwords > 0u && rec.pm4_dwords <= NVMTL_AIR_COMPUTE_MAX_PM4_DWORDS);
            CHECK_EQ(rec.user_data[0], 0u);
            CHECK_EQ(rec.user_data[1], 0x6000u);
            nvmtl_air_compute_capture_destroy(cap);
        }
        /* Pipeline release while a capture holds it keeps it valid. */
        nvmtl_air_compute_capture_t *cap2 = NULL;
        CHECK_EQ(nvmtl_air_compute_capture_create(&cap2, err, sizeof err), NVMTL_AIR_COMPUTE_OK);
        if (cap2) {
            CHECK_EQ(nvmtl_air_compute_capture_set_pipeline(cap2, p), NVMTL_AIR_COMPUTE_OK);
            nvmtl_air_compute_pipeline_destroy(p);
            p = NULL;
            CHECK_EQ(nvmtl_air_compute_capture_resource_add(cap2, 0x66u, 0x610000000000ull, 256u),
                     NVMTL_AIR_COMPUTE_OK);
            CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap2, 0u, 0x66u, 0u, 256u),
                     NVMTL_AIR_COMPUTE_OK);
            uint32_t g[3] = { 1u, 1u, 1u }, t[3] = { 64u, 1u, 1u };
            CHECK_EQ(nvmtl_air_compute_capture_dispatch(cap2, g, t, err, sizeof err),
                     NVMTL_AIR_COMPUTE_OK);
            CHECK_EQ(nvmtl_air_compute_capture_validate(cap2, err, sizeof err), NVMTL_AIR_COMPUTE_OK);
            nvmtl_air_compute_capture_destroy(cap2);
        }
    }
    if (p) nvmtl_air_compute_pipeline_destroy(p);
    free(b);
}

#ifndef ITEM323_NO_FRONTEND
static int g_dlopen_calls, g_dlopen_forbidden;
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
        static const char *const bad[] = { "libLLVM", "air-runtime", "air-opt", "libnvmtl_translate",
            "translate", "libvulkan", "vulkan", "libnvk" };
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

static void test_real_frontend(const char *root, const char *dylib_path)
{
    set_frontend_env(dylib_path);
    spec_t s; meta_handles_t h; fixture_t fx;
    make_add_one(&s, &h); build_fixture(&s, &fx);
    char cdir[PATH_MAX];
    snprintf(cdir, sizeof cdir, "%s/strict323", root);
    CHECK(mkdir_one(cdir));
    reset_counts(); g_forbidden_calls = 0;
    nvmtl_air_strict_compile_result_t cr;
    const int rc = nvmtl_air_strict_compile_expected(fx.data, fx.size,
                                                     NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                                     "item319_add_one", cdir, 0u, &cr);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(cr.status, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(cr.native_kind, NVMTL_AIR_STRICT_NATIVE_COMPUTE);
    CHECK_EQ(cr.native_status, NVMTL_AIR_NIR_OK);
    CHECK_STR(cr.native_error, "");
    CHECK_EQ(g_forbidden_calls, 0);
    CHECK_EQ(g_dlopen_forbidden, 0);
    CHECK(g_dlopen_calls >= 1);
    CHECK_HAS(g_last_dlopen, "libnullarc_air_nir.dylib");
    CHECK_EQ(cr.text.gw.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
    expect_gateway_text(&cr.text.gw, kGoldenAddOne);
    CHECK(cr.compute.isa != NULL && cr.compute.isa_bytes >= 4u);
    CHECK_EQ(cr.compute.wave_size, 32u);
    CHECK_EQ(cr.compute.layout_valid, 1u);
    CHECK_EQ(cr.compute.n_buffers, 1u);
    CHECK_EQ(cr.compute.n_scalars, 0u);
    CHECK_EQ(cr.compute.user_sgpr_count, 2u);
    CHECK_EQ(cr.compute.buffer_binding[0], 0u);
    CHECK_EQ(cr.compute.buffer_type_size[0], 4u);
    CHECK_EQ(cr.compute.buffer_type_align[0], 4u);
    CHECK_EQ(cr.compute.arg_slots[0].kind, NULLARC_AIR_NIR_SLOT_BUFFER);
    CHECK_EQ(cr.compute.arg_slots[0].offset, 0u);
    CHECK_EQ(cr.compute.arg_slots[0].size, 2u);
    CHECK_EQ(cr.text.gw.compute.mode, NVMTL_AIR_GATEWAY_COMPUTE_MODE_BUFFER_OPS);
    CHECK_EQ(cr.text.gw.compute.buffer_access[0], 3u);

    /* Independent semantic reference: out[i] = in[i] + 1 with wrap. */
    {
        nvmtl_air_decode_info_t di; nvmtl_air_sem_module_t dm; nvmtl_air_decode_error_t de;
        CHECK_EQ(decode_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS, &di, &dm, &de),
                 NVMTL_AIR_DECODE_OK);
        uint32_t bufs[2][4] = { { 10u, 0xffffffffu, 0u, 0x80000000u }, { 0, 0, 0, 0 } };
        for (uint32_t gid = 0; gid < 4u; gid++) CHECK(eval_kernel(&dm, bufs, gid));
        CHECK_EQ(bufs[0][0], 11u);
        CHECK_EQ(bufs[0][1], 0u);
        CHECK_EQ(bufs[0][2], 1u);
        CHECK_EQ(bufs[0][3], 0x80000001u);
    }

    uint8_t *blob = NULL; size_t blob_len = 0u;
    CHECK_EQ(nvmtl_air_strict_compile_serialize(&cr, &blob, &blob_len), 0);
    CHECK(blob != NULL && blob_len > NVMTL_AIR_NVSC_HEADER_BYTES);
    if (blob) {
        CHECK_EQ(memcmp(blob, "NVSC", 4), 0);
        CHECK_EQ(blob[4], NVMTL_AIR_NVSC_VERSION);
        CHECK_EQ(nvmtl_cache_get32(blob + NVMTL_AIR_NVSC_OFF_STAGE), NVMTL_AIR_GATEWAY_STAGE_COMPUTE);
        CHECK_EQ(nvmtl_cache_get32(blob + NVMTL_AIR_NVSC_OFF_NATIVE_KIND), NVMTL_AIR_NVSC_NATIVE_COMPUTE);
        CHECK_EQ(nvmtl_cache_get32(blob + NVMTL_AIR_NVSC_OFF_COMPUTE_MODE),
                 NVMTL_AIR_NVSC_COMPUTE_MODE_BUFFER_OPS);
        CHECK_EQ(nvmtl_cache_get64(blob + NVMTL_AIR_NVSC_OFF_ISA_LEN), (uint64_t)cr.compute.isa_bytes);
        CHECK(memcmp(blob + blob_len - cr.compute.isa_bytes, cr.compute.isa, cr.compute.isa_bytes) == 0);
        uint64_t fnv = 14695981039346656037ull;
        for (size_t i = 0; i < cr.compute.isa_bytes; i++) { fnv ^= cr.compute.isa[i]; fnv *= 1099511628211ull; }
        nvmtl_air_compute_pipeline_t *pipe = NULL;
        char perr[256]; perr[0] = 0;
        const int prc = nvmtl_air_compute_pipeline_create(blob, blob_len, &pipe, perr, sizeof perr);
        CHECK_EQ(prc, NVMTL_AIR_COMPUTE_OK);
        if (prc == NVMTL_AIR_COMPUTE_OK && pipe) {
            nvmtl_air_compute_pipeline_info_t info;
            CHECK_EQ(nvmtl_air_compute_pipeline_info(pipe, &info), NVMTL_AIR_COMPUTE_OK);
            CHECK_EQ(info.isa_bytes, cr.compute.isa_bytes);
            CHECK_EQ(info.rsrc1, cr.compute.rsrc1);
            CHECK_EQ(info.rsrc2, cr.compute.rsrc2);
            CHECK_EQ(info.rsrc3, cr.compute.rsrc3);
            CHECK_EQ(info.instructions, cr.compute.instructions);
            CHECK(info.isa_fnv1a64 == fnv);
            check_pipeline_capture_add_one(pipe, fnv);
            nvmtl_air_compute_pipeline_destroy(pipe);
        }
        free(blob);
    }
    /* Wrong entry/stage fail closed with guard before native compile. */
    {
        nvmtl_air_strict_compile_result_t badcr;
        int brc = nvmtl_air_strict_compile_expected(fx.data, fx.size,
                                                    NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                                    "wrong_entry", cdir, 0u, &badcr);
        CHECK(brc != NVMTL_AIR_GATEWAY_OK);
        CHECK_EQ(badcr.text.diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_ENTRY_MISMATCH);
        nvmtl_air_strict_compile_result_free(&badcr);
        brc = nvmtl_air_strict_compile_expected(fx.data, fx.size,
                                                NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                                "item319_add_one", cdir, 0u, &badcr);
        CHECK(brc != NVMTL_AIR_GATEWAY_OK);
        nvmtl_air_strict_compile_result_free(&badcr);
    }
    /* Warm gateway cache still runs real native compile and bypasses decoder. */
    {
        reset_counts(); g_dlopen_calls = 0; g_forbidden_calls = 0;
        nvmtl_air_strict_compile_result_t warm;
        CHECK_EQ(nvmtl_air_strict_compile_expected(fx.data, fx.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                                   "item319_add_one", cdir, 0u, &warm),
                 NVMTL_AIR_GATEWAY_OK);
        CHECK_EQ(warm.text.gw.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
        CHECK_EQ(warm.text.gw.compute.mode, NVMTL_AIR_GATEWAY_COMPUTE_MODE_BUFFER_OPS);
        CHECK_EQ(g_decode_calls, 0);
        CHECK_EQ(g_decode_ex_calls, 0);
        CHECK_EQ(g_text_calls, 0);
        CHECK_EQ(g_forbidden_calls, 0);
        CHECK(warm.compute.isa != NULL && warm.compute.isa_bytes >= 4u);
        nvmtl_air_strict_compile_result_free(&warm);
    }
    nvmtl_air_strict_compile_result_free(&cr);
    /* two buffers and at0 compile + capture contract */
    {
        spec_t s2; meta_handles_t h2; fixture_t f2;
        make_two_buffers(&s2, &h2); build_fixture(&s2, &f2);
        char d2[PATH_MAX]; snprintf(d2, sizeof d2, "%s/strict323_two", root); CHECK(mkdir_one(d2));
        nvmtl_air_strict_compile_result_t c2;
        CHECK_EQ(nvmtl_air_strict_compile_expected(f2.data, f2.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                                   "item319_add_two_buffers", d2, 0u, &c2),
                 NVMTL_AIR_GATEWAY_OK);
        expect_gateway_text(&c2.text.gw, kGoldenTwoBuffers);
        uint8_t *b2 = NULL; size_t l2 = 0u;
        CHECK_EQ(nvmtl_air_strict_compile_serialize(&c2, &b2, &l2), 0);
        if (b2) {
            nvmtl_air_compute_pipeline_t *p2 = NULL; char e2[128]; e2[0] = 0;
            CHECK_EQ(nvmtl_air_compute_pipeline_create(b2, l2, &p2, e2, sizeof e2), NVMTL_AIR_COMPUTE_OK);
            if (p2) {
                nvmtl_air_compute_capture_t *cap = NULL;
                CHECK_EQ(nvmtl_air_compute_capture_create(&cap, e2, sizeof e2), NVMTL_AIR_COMPUTE_OK);
                if (cap) {
                    CHECK_EQ(nvmtl_air_compute_capture_set_pipeline(cap, p2), NVMTL_AIR_COMPUTE_OK);
                    CHECK_EQ(nvmtl_air_compute_capture_resource_add(cap, 0x11u, 0x500000000000ull, 512u), NVMTL_AIR_COMPUTE_OK);
                    CHECK_EQ(nvmtl_air_compute_capture_resource_add(cap, 0x22u, 0x510000000000ull, 512u), NVMTL_AIR_COMPUTE_OK);
                    CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 0u, 0x11u, 0u, 512u), NVMTL_AIR_COMPUTE_OK);
                    CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 1u, 0x22u, 0u, 512u), NVMTL_AIR_COMPUTE_OK);
                    uint32_t g[3] = { 1u, 1u, 1u }, t[3] = { 64u, 1u, 1u };
                    CHECK_EQ(nvmtl_air_compute_capture_dispatch(cap, g, t, e2, sizeof e2), NVMTL_AIR_COMPUTE_OK);
                    CHECK_EQ(nvmtl_air_compute_capture_validate(cap, e2, sizeof e2), NVMTL_AIR_COMPUTE_OK);
                    nvmtl_air_compute_dispatch_record_t r2;
                    CHECK_EQ(nvmtl_air_compute_capture_dispatch_record(cap, 0u, &r2), NVMTL_AIR_COMPUTE_OK);
                    CHECK_EQ(r2.n_user_data, 4u);
                    CHECK_EQ(r2.buffer_access[0], 2u); /* out write */
                    CHECK_EQ(r2.buffer_access[1], 1u); /* in read */
                    CHECK_EQ(r2.buffer_required[0], 256u);
                    CHECK_EQ(r2.buffer_required[1], 256u);
                    CHECK_EQ(r2.user_data[0], 0x00000000u);
                    CHECK_EQ(r2.user_data[1], 0x5000u);
                    CHECK_EQ(r2.user_data[2], 0x00000000u);
                    CHECK_EQ(r2.user_data[3], 0x5100u);
                    printf("EVIDENCE item323_two_buffers isa_bytes=%zu instructions=%u user_sgprs=%u "
                           "buffers=%u bindings=%u,%u access=%u,%u flags=%u,%u pm4_dwords=%u fnv1a=%016llx\n",
                           c2.compute.isa_bytes, c2.compute.instructions, c2.compute.user_sgpr_count,
                           c2.compute.n_buffers, c2.compute.buffer_binding[0], c2.compute.buffer_binding[1],
                           c2.text.gw.compute.buffer_access[0], c2.text.gw.compute.buffer_access[1],
                           c2.text.gw.compute.buffer_flags[0], c2.text.gw.compute.buffer_flags[1],
                           r2.pm4_dwords, (unsigned long long)r2.pipeline.isa_fnv1a64);
                    nvmtl_air_compute_capture_destroy(cap);
                }
                nvmtl_air_compute_pipeline_destroy(p2);
            }
            free(b2);
        }
        nvmtl_air_strict_compile_result_free(&c2);
    }
    {
        spec_t s3; meta_handles_t h3; fixture_t f3;
        make_at0(&s3, &h3); build_fixture(&s3, &f3);
        char d3[PATH_MAX]; snprintf(d3, sizeof d3, "%s/strict323_at0", root); CHECK(mkdir_one(d3));
        nvmtl_air_strict_compile_result_t c3;
        CHECK_EQ(nvmtl_air_strict_compile_expected(f3.data, f3.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                                   "item319_add_at0", d3, 0u, &c3),
                 NVMTL_AIR_GATEWAY_OK);
        expect_gateway_text(&c3.text.gw, kGoldenAt0);
        CHECK_EQ(c3.text.gw.compute.has_thread_position, 0u);
        CHECK_EQ(c3.text.gw.compute.buffer_flags[0], NVMTL_AIR_GATEWAY_BUFFER_FLAG_ACCESSED);
        uint8_t *b3 = NULL; size_t l3 = 0u;
        CHECK_EQ(nvmtl_air_strict_compile_serialize(&c3, &b3, &l3), 0);
        if (b3) {
            nvmtl_air_compute_pipeline_t *p3 = NULL; char e3[128]; e3[0] = 0;
            CHECK_EQ(nvmtl_air_compute_pipeline_create(b3, l3, &p3, e3, sizeof e3), NVMTL_AIR_COMPUTE_OK);
            if (p3) {
                nvmtl_air_compute_capture_t *cap = NULL;
                CHECK_EQ(nvmtl_air_compute_capture_create(&cap, e3, sizeof e3), NVMTL_AIR_COMPUTE_OK);
                if (cap) {
                    CHECK_EQ(nvmtl_air_compute_capture_set_pipeline(cap, p3), NVMTL_AIR_COMPUTE_OK);
                    CHECK_EQ(nvmtl_air_compute_capture_resource_add(cap, 0x33u, 0x520000000000ull, 4u), NVMTL_AIR_COMPUTE_OK);
                    CHECK_EQ(nvmtl_air_compute_capture_bind_buffer(cap, 0u, 0x33u, 0u, 4u), NVMTL_AIR_COMPUTE_OK);
                    uint32_t g[3] = { 3u, 1u, 1u }, t[3] = { 64u, 1u, 1u };
                    CHECK_EQ(nvmtl_air_compute_capture_dispatch(cap, g, t, e3, sizeof e3), NVMTL_AIR_COMPUTE_OK);
                    nvmtl_air_compute_dispatch_record_t r3;
                    CHECK_EQ(nvmtl_air_compute_capture_dispatch_record(cap, 0u, &r3), NVMTL_AIR_COMPUTE_OK);
                    CHECK_EQ(r3.buffer_required[0], 4u);
                    CHECK_EQ(nvmtl_air_compute_capture_validate(cap, e3, sizeof e3), NVMTL_AIR_COMPUTE_OK);
                    printf("EVIDENCE item323_at0 isa_bytes=%zu instructions=%u user_sgprs=%u "
                           "buffers=%u required=%llu flags=%u pm4_dwords=%u fnv1a=%016llx\n",
                           c3.compute.isa_bytes, c3.compute.instructions, c3.compute.user_sgpr_count,
                           c3.compute.n_buffers, (unsigned long long)r3.buffer_required[0],
                           c3.text.gw.compute.buffer_flags[0], r3.pm4_dwords,
                           (unsigned long long)r3.pipeline.isa_fnv1a64);
                    nvmtl_air_compute_capture_destroy(cap);
                }
                nvmtl_air_compute_pipeline_destroy(p3);
            }
            free(b3);
        }
        nvmtl_air_strict_compile_result_free(&c3);
    }
    set_frontend_env(dylib_path);
}
#endif

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <temp-root> [libnullarc_air_nir.dylib]\n", argv[0]);
        return 2;
    }
    const char *root = argv[1];
    (void)mkdir_one(root);
    test_gateway_buffer_ops(root);
    test_synthetic_pipeline_capture();
#ifndef ITEM323_NO_FRONTEND
    if (argc >= 3 && argv[2][0]) {
        test_real_frontend(root, argv[2]);
    } else {
        printf("test_item323_air_compute_capture: SKIP real Mesa frontend compile "
               "(no built libnullarc_air_nir.dylib passed)\n");
    }
#else
    (void)argc; (void)argv;
    printf("test_item323_air_compute_capture: SKIP real Mesa frontend compile "
           "(built without frontend)\n");
#endif
    printf("item323 checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
