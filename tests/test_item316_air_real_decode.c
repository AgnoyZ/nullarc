/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * tests/test_item316_air_real_decode.c - Item 316 CPU-only tests for the
 * opt-in real f32/vector semantic subset of the original C AIR decoder.
 *
 * Every fixture is original, hand-authored LLVM bitcode built with the
 * independent test-local bit writer below (no LLVM code, tools or imports).
 * Expected semantic values, text and graphics ABI/ISA facts are written
 * independently in the assertions.
 *
 * The decode/text sections always run. The real frontend/loader compile
 * section runs only when the runner passes a built libnullarc_air_nir.dylib
 * (built from the external Mesa tree); no GPU, device or live path is used.
 */
#include "nvmtl_air_decode.h"
#include "nvmtl_air_nir_loader.h"
#include "nvmtl_air_nir_isa_cache.h"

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

/* ---- fixture specification (original bitcode shapes) ---- */
#define MAX_TYPES 8
#define MAX_CONST 8
#define MAX_MD 40
#define MAX_MD_OPS 20
#define MAX_PARAMS 4

enum { TK_VOID, TK_INT, TK_PTR, TK_FLOAT, TK_VEC, TK_FUNC, TK_RAW };
enum { CK_INT, CK_NULL, CK_FLOAT, CK_VEC, CK_DATA, CK_RAW };
enum { MDK_STR = 1, MDK_VAL = 2, MDK_NODE = 3, MDK_NAME = 4, MDK_NAMED = 10 };

typedef struct {
    uint8_t kind;
    uint32_t bits;       /* INT width or FLOAT width */
    uint32_t as;         /* PTR address space */
    uint32_t ret;        /* FUNC return type */
    uint32_t nparams;
    uint32_t params[MAX_PARAMS];
    uint32_t elem;       /* VEC element type */
    uint32_t count;      /* VEC lane count */
    uint32_t raw_code;   /* TK_RAW record code */
    uint64_t raw_ops[4];
    uint32_t raw_nops;
} ty_t;

typedef struct {
    uint8_t kind;
    uint32_t ty;
    int64_t sval;        /* CK_INT value */
    uint64_t bits;       /* CK_FLOAT raw operand (32-bit pattern) */
    uint32_t lanes[4];   /* CK_VEC element constant indices within the block */
    uint32_t lane_count; /* CK_VEC emitted operand count; 0 = type elem_count */
    int use_abs;         /* CK_VEC explicit absolute value IDs instead of lanes */
    uint64_t abs_id[4];  /* CK_VEC absolute value-list IDs (LLVM aggregate operand) */
    uint64_t data[4];    /* CK_DATA raw per-element operands (CST_CODE_DATA) */
    uint32_t data_count; /* CK_DATA emitted operand count */
    uint32_t raw_code;   /* CK_RAW record code */
    uint64_t raw_ops[4];
    uint32_t raw_nops;
} cn_t;

typedef struct {
    uint8_t kind;
    const char *str;     /* MDK_STR / MDK_NAME */
    uint32_t ty, vid;    /* MDK_VAL */
    int32_t ops[MAX_MD_OPS]; /* MDK_NODE zero-based md refs (-1 null); MDK_NAMED [0] */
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
    int ret_kind;        /* 0 void, 1 function constant, 2 argument */
    uint32_t ret_const;
    uint64_t ret_rel_override; /* nonzero: use as relative RET operand */
    md_t md[MAX_MD];
    int nmd;
    int emit_metadata;   /* 1 normal */
    int emit_function;   /* 1 normal; 0 omit function body block */
    uint32_t extra_func_code; /* nonzero: emit after RET */
    int strtab_mode;     /* 0 normal, 1 omit */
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
static int ty_raw(spec_t *s, uint32_t code, const uint64_t *ops, uint32_t n)
{
    ty_t t; memset(&t, 0, sizeof t); t.kind = TK_RAW; t.raw_code = code;
    t.raw_nops = n;
    for (uint32_t i = 0; i < n; i++) t.raw_ops[i] = ops[i];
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
static cn_t *mconst_int(spec_t *s, uint32_t ty, int64_t v)
{
    cn_t *c = const_add(s->mconst, &s->nmconst, CK_INT, ty); c->sval = v; return c;
}
static cn_t *fconst_float(spec_t *s, uint32_t ty, uint64_t bits)
{
    cn_t *c = const_add(s->fconst, &s->nfconst, CK_FLOAT, ty); c->bits = bits; return c;
}
static cn_t *fconst_vec(spec_t *s, uint32_t ty, const uint32_t *lanes, uint32_t n)
{
    cn_t *c = const_add(s->fconst, &s->nfconst, CK_VEC, ty);
    c->lane_count = n;
    for (uint32_t i = 0; i < n && i < 4u; i++) c->lanes[i] = lanes[i];
    return c;
}
static cn_t *fconst_data(spec_t *s, uint32_t ty, const uint64_t *vals, uint32_t n)
{
    cn_t *c = const_add(s->fconst, &s->nfconst, CK_DATA, ty);
    c->data_count = n;
    for (uint32_t i = 0; i < n && i < 4u; i++) c->data[i] = vals[i];
    return c;
}

static uint32_t md_next(spec_t *s)
{
    if (s->nmd >= MAX_MD) { g_failures++; return 0; }
    return (uint32_t)s->nmd++;
}
static uint32_t md_str(spec_t *s, const char *str)
{
    uint32_t i = md_next(s);
    s->md[i].kind = MDK_STR;
    s->md[i].str = str;
    return i;
}
static uint32_t md_val(spec_t *s, uint32_t ty, uint32_t vid)
{
    uint32_t i = md_next(s);
    s->md[i].kind = MDK_VAL;
    s->md[i].ty = ty;
    s->md[i].vid = vid;
    return i;
}
static uint32_t md_node(spec_t *s, const int32_t *ops, uint32_t n)
{
    uint32_t i = md_next(s);
    s->md[i].kind = MDK_NODE;
    s->md[i].nops = n;
    for (uint32_t j = 0; j < n && j < MAX_MD_OPS; j++) s->md[i].ops[j] = ops[j];
    return i;
}
static void md_name(spec_t *s, const char *str)
{
    uint32_t i = md_next(s);
    s->md[i].kind = MDK_NAME;
    s->md[i].str = str;
}
static void md_named(spec_t *s, uint32_t ref)
{
    uint32_t i = md_next(s);
    s->md[i].kind = MDK_NAMED;
    s->md[i].nops = 1;
    s->md[i].ops[0] = (int32_t)ref;
}

/* ---- LLVM bitcode emitters ---- */
static void emit_type_block(bw_t *w, const spec_t *s)
{
    blk_t b = bw_begin(w, 2u, 17u, 2u);
    uint64_t one[1] = { (uint64_t)s->ntypes };
    bw_rec(w, 2u, 1u, one, 1u);
    for (int i = 0; i < s->ntypes; i++) {
        const ty_t *t = &s->types[i];
        uint64_t ops[6];
        uint32_t n = 0;
        uint32_t code = 0;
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
        case TK_RAW:
            code = t->raw_code;
            n = t->raw_nops;
            for (uint32_t p = 0; p < n; p++) ops[p] = t->raw_ops[p];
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

static void emit_const_block(bw_t *w, const spec_t *s, const cn_t *arr, int n,
                             uint32_t base_value_id)
{
    blk_t b = bw_begin(w, 2u, 11u, 2u);
    int cur_ty = -1;
    for (int i = 0; i < n; i++) {
        const cn_t *c = &arr[i];
        uint32_t ty_for_set = c->ty;
        if (ty_for_set != (uint32_t)cur_ty) {
            uint64_t ops[1] = { ty_for_set };
            bw_rec(w, 2u, 1u, ops, 1u);
            cur_ty = (int)ty_for_set;
        }
        uint64_t ops[4];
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
            if (nops == 0u) {
                if (c->ty >= (uint32_t)s->ntypes) { g_failures++; nops = 0u; }
                else nops = s->types[c->ty].count;
            }
            for (uint32_t j = 0; j < nops && j < 4u; j++) {
                if (c->use_abs) ops[j] = c->abs_id[j];
                else ops[j] = (uint64_t)base_value_id + c->lanes[j];
            }
            bw_rec(w, 2u, 7u, ops, nops);
            break;
        }
        case CK_DATA: {
            uint32_t nops = c->data_count;
            if (nops == 0u) {
                if (c->ty >= (uint32_t)s->ntypes) { g_failures++; nops = 0u; }
                else nops = s->types[c->ty].count;
            }
            for (uint32_t j = 0; j < nops && j < 4u; j++) ops[j] = c->data[j];
            bw_rec(w, 2u, 22u, ops, nops);
            break;
        }
        case CK_RAW:
            bw_rec(w, 2u, c->raw_code, c->raw_ops, c->raw_nops);
            break;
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
    const ty_t *ft = &s->types[s->fn_ty];
    /* Absolute value IDs preceding function constants: function (0) + module
     * constants + function parameters. LLVM aggregate DATA/AGGREGATE operands
     * use these absolute IDs; RET operands remain relative. */
    if (s->nfconst > 0)
        emit_const_block(w, s, s->fconst, s->nfconst,
                         (uint32_t)(1 + s->nmconst + ft->nparams));
    uint64_t rel = 0;
    uint32_t nret = 0;
    if (s->ret_kind == 0) {
        nret = 0;
    } else if (s->ret_kind == 1) {
        if (s->ret_rel_override) {
            rel = s->ret_rel_override;
        } else {
            rel = (uint64_t)s->nfconst - s->ret_const;
        }
        nret = 1;
    } else {
        if (s->ret_rel_override) {
            rel = s->ret_rel_override;
        } else {
            rel = (uint64_t)ft->nparams + (uint64_t)s->nfconst - s->ret_const;
        }
        nret = 1;
    }
    (void)ft;
    bw_rec(w, 2u, 10u, nret ? &rel : NULL, nret);
    if (s->extra_func_code) {
        uint64_t ops[2] = { 0u, 0u };
        bw_rec(w, 2u, s->extra_func_code, ops, 2u);
    }
    bw_end(w, b);
}

static void emit_strtab_block(bw_t *w, const char *name)
{
    blk_t b = bw_begin(w, 2u, 23u, 3u);
    /* Abbrev: literal 1, blob */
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
    if (s->nmconst > 0)
        emit_const_block(&w, s, s->mconst, s->nmconst, 1u);
    if (s->emit_metadata) emit_metadata_block(&w, s);
    if (s->emit_function) emit_function_block(&w, s);
    bw_end(&w, mod);
    if (s->strtab_mode != 1) emit_strtab_block(&w, s->name);
    const size_t bytes = w.bit / 8u;
    memcpy(fx->data, w.buf, bytes);
    fx->size = bytes;
}

static size_t wrap_fixture(const fixture_t *raw, fixture_t *out)
{
    const size_t n = raw->size;
    if (4u + n > sizeof out->data) { g_failures++; return 0; }
    const uint32_t hdr[5] = {
        NVMTL_AIR_DECODE_WRAPPER_MAGIC, 0u, 20u, (uint32_t)n, 0x01000007u /* x86_64 */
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

static int decode_text_fx(const fixture_t *fx, uint32_t flags,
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

/* ---- fixture constructors ---- */
static const char *const kGfxTriple = "air64_v28-apple-macosx26.7.0";

static const char kGoldenPsConst[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define <4 x float> @item316_ps_const() {\n"
    "entry:\n"
    "  ret <4 x float> <float 0x3DCCCCCD, float 0x3F000000, float 0x3E800000, float 0x3F800000>\n"
    "}\n"
    "\n"
    "!air.fragment = !{!3}\n"
    "!0 = !{!\"air.render_target\", i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
    "!1 = !{!0}\n"
    "!2 = !{}\n"
    "!3 = !{ptr @item316_ps_const, !1, !2}\n";


static const char kGoldenPsConstAlt[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define <4 x float> @item316_ps_const() {\n"
    "entry:\n"
    "  ret <4 x float> <float 0x41200000, float 0x3F000000, float 0x3E800000, float 0x3F800000>\n"
    "}\n"
    "\n"
    "!air.fragment = !{!3}\n"
    "!0 = !{!\"air.render_target\", i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
    "!1 = !{!0}\n"
    "!2 = !{}\n"
    "!3 = !{ptr @item316_ps_const, !1, !2}\n";

static const char kGoldenPsZero[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define <4 x float> @item316_ps_zero() {\n"
    "entry:\n"
    "  ret <4 x float> zeroinitializer\n"
    "}\n"
    "\n"
    "!air.fragment = !{!3}\n"
    "!0 = !{!\"air.render_target\", i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
    "!1 = !{!0}\n"
    "!2 = !{}\n"
    "!3 = !{ptr @item316_ps_zero, !1, !2}\n";

static const char kGoldenVsPos[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define <4 x float> @item316_vs_pos() {\n"
    "entry:\n"
    "  ret <4 x float> <float 0x3F000000, float 0xBF000000, float 0x3E800000, float 0x3F800000>\n"
    "}\n"
    "\n"
    "!air.vertex = !{!3}\n"
    "!0 = !{!\"air.arg_type_name\", !\"float4\", !\"air.position\"}\n"
    "!1 = !{!0}\n"
    "!2 = !{}\n"
    "!3 = !{ptr @item316_vs_pos, !1, !2}\n";

static const char kGoldenPsBuf[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define <4 x float> @item316_ps_buf(ptr addrspace(1) %0) {\n"
    "entry:\n"
    "  ret <4 x float> <float 0x3F000000, float 0x3E800000, float 0x3E800000, float 0x3F800000>\n"
    "}\n"
    "\n"
    "!air.fragment = !{!4}\n"
    "!0 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 2, i32 1, !\"air.read\", "
         "!\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 16, "
         "!\"air.arg_type_align_size\", i32 16, !\"air.arg_type_name\", !\"float4\", "
         "!\"air.arg_name\", !\"buf\"}\n"
    "!1 = !{!0}\n"
    "!2 = !{!\"air.render_target\", i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
    "!3 = !{!2}\n"
    "!4 = !{ptr @item316_ps_buf, !3, !1}\n";

static const char kGoldenPsData[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define <4 x float> @item316_ps_data() {\n"
    "entry:\n"
    "  ret <4 x float> <float 0x3DCCCCCD, float 0x3F000000, float 0x3E800000, float 0x3F800000>\n"
    "}\n"
    "\n"
    "!air.fragment = !{!3}\n"
    "!0 = !{!\"air.render_target\", i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
    "!1 = !{!0}\n"
    "!2 = !{}\n"
    "!3 = !{ptr @item316_ps_data, !1, !2}\n";

static const char kGoldenIntData[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define <4 x i32> @item316_int_data() {\n"
    "entry:\n"
    "  ret <4 x i32> <i32 -1, i32 -2147483648, i32 2147483647, i32 0>\n"
    "}\n"
    "\n"
    "!air.fragment = !{!3}\n"
    "!0 = !{!\"air.render_target\", i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
    "!1 = !{!0}\n"
    "!2 = !{}\n"
    "!3 = !{ptr @item316_int_data, !1, !2}\n";

static const char kGoldenVsAbsA[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define <4 x float> @item316_vs_abs_a() {\n"
    "entry:\n"
    "  ret <4 x float> <float 0x3F800000, float 0x3F000000, float 0x3E800000, float 0x3DCCCCCD>\n"
    "}\n"
    "\n"
    "!air.vertex = !{!3}\n"
    "!0 = !{!\"air.arg_type_name\", !\"float4\", !\"air.position\"}\n"
    "!1 = !{!0}\n"
    "!2 = !{}\n"
    "!3 = !{ptr @item316_vs_abs_a, !1, !2}\n";

static const char kGoldenVsAbsB[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define <4 x float> @item316_vs_abs_b() {\n"
    "entry:\n"
    "  ret <4 x float> <float 0x3E4CCCCD, float 0x3F800000, float 0x3E4CCCCD, float 0x3DCCCCCD>\n"
    "}\n"
    "\n"
    "!air.vertex = !{!3}\n"
    "!0 = !{!\"air.arg_type_name\", !\"float4\", !\"air.position\"}\n"
    "!1 = !{!0}\n"
    "!2 = !{}\n"
    "!3 = !{ptr @item316_vs_abs_b, !1, !2}\n";

static void make_frag_const(spec_t *s, int zero_init)
{
    memset(s, 0, sizeof *s);
    s->name = zero_init ? "item316_ps_zero" : "item316_ps_const";
    s->triple = kGfxTriple;
    s->emit_metadata = 1;
    s->emit_function = 1;
    s->linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    int t_void = ty_void(s); (void)t_void;
    int t_i32 = ty_i32(s);
    int t_f32 = ty_f32(s);
    int t_vec = ty_vec(s, (uint32_t)t_f32, 4u);
    s->fn_ty = ty_func(s, (uint32_t)t_vec, NULL, 0u);
    /* Module constant i32 0 -> value id 1 (metadata index for render_target). */
    mconst_int(s, (uint32_t)t_i32, 0);

    if (zero_init) {
        cn_t *z = const_add(s->fconst, &s->nfconst, CK_NULL, (uint32_t)t_vec);
        (void)z;
    } else {
        fconst_float(s, (uint32_t)t_f32, 0x3DCCCCCDull); /* 0.1f */
        fconst_float(s, (uint32_t)t_f32, 0x3F000000ull); /* 0.5f */
        fconst_float(s, (uint32_t)t_f32, 0x3E800000ull); /* 0.25f */
        fconst_float(s, (uint32_t)t_f32, 0x3F800000ull); /* 1.0f */
        uint32_t lanes[4] = { 0u, 1u, 2u, 3u };
        fconst_vec(s, (uint32_t)t_vec, lanes, 4u);
    }
    s->ret_kind = 1;
    s->ret_const = (uint32_t)(s->nfconst - 1);

    uint32_t m_rt = md_str(s, "air.render_target");
    uint32_t m_tk = md_str(s, "air.arg_type_name");
    uint32_t m_f4 = md_str(s, "float4");
    uint32_t m_zero = md_val(s, (uint32_t)t_i32, 1u); /* value id 1: i32 const 0 */
    int32_t leaf_ops[4] = { (int32_t)m_rt, (int32_t)m_zero, (int32_t)m_tk, (int32_t)m_f4 };
    uint32_t m_leaf = md_node(s, leaf_ops, 4u);
    uint32_t m_outputs = md_node(s, (int32_t[]){ (int32_t)m_leaf }, 1u);
    uint32_t m_inputs = md_node(s, NULL, 0u);
    uint32_t m_fn = md_val(s, (uint32_t)s->fn_ty, 0u);
    int32_t entry_ops[3] = { (int32_t)m_fn, (int32_t)m_outputs, (int32_t)m_inputs };
    uint32_t m_entry = md_node(s, entry_ops, 3u);
    md_name(s, "air.fragment");
    md_named(s, m_entry);
}

static void make_vertex_pos(spec_t *s)
{
    memset(s, 0, sizeof *s);
    s->name = "item316_vs_pos";
    s->triple = kGfxTriple;
    s->emit_metadata = 1;
    s->emit_function = 1;
    s->linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    int t_void = ty_void(s); (void)t_void;
    int t_f32 = ty_f32(s);
    int t_vec = ty_vec(s, (uint32_t)t_f32, 4u);
    s->fn_ty = ty_func(s, (uint32_t)t_vec, NULL, 0u);
    fconst_float(s, (uint32_t)t_f32, 0x3F000000ull); /* 0.5f */
    fconst_float(s, (uint32_t)t_f32, 0xBF000000ull); /* -0.5f */
    fconst_float(s, (uint32_t)t_f32, 0x3E800000ull); /* 0.25f */
    fconst_float(s, (uint32_t)t_f32, 0x3F800000ull); /* 1.0f */
    uint32_t lanes[4] = { 0u, 1u, 2u, 3u };
    fconst_vec(s, (uint32_t)t_vec, lanes, 4u);
    s->ret_kind = 1;
    s->ret_const = (uint32_t)(s->nfconst - 1);

    uint32_t m_tk = md_str(s, "air.arg_type_name");
    uint32_t m_f4 = md_str(s, "float4");
    uint32_t m_pos = md_str(s, "air.position");
    int32_t leaf_ops[3] = { (int32_t)m_tk, (int32_t)m_f4, (int32_t)m_pos };
    uint32_t m_leaf = md_node(s, leaf_ops, 3u);
    uint32_t m_outputs = md_node(s, (int32_t[]){ (int32_t)m_leaf }, 1u);
    uint32_t m_inputs = md_node(s, NULL, 0u);
    uint32_t m_fn = md_val(s, (uint32_t)s->fn_ty, 0u);
    int32_t entry_ops[3] = { (int32_t)m_fn, (int32_t)m_outputs, (int32_t)m_inputs };
    uint32_t m_entry = md_node(s, entry_ops, 3u);
    md_name(s, "air.vertex");
    md_named(s, m_entry);
}

static void make_frag_buf(spec_t *s)
{
    memset(s, 0, sizeof *s);
    s->name = "item316_ps_buf";
    s->triple = kGfxTriple;
    s->emit_metadata = 1;
    s->emit_function = 1;
    s->linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    int t_void = ty_void(s); (void)t_void;
    int t_i32 = ty_i32(s);
    int t_f32 = ty_f32(s);
    int t_vec = ty_vec(s, (uint32_t)t_f32, 4u);
    int t_ptr = ty_ptr(s, 1u);
    uint32_t params[1] = { (uint32_t)t_ptr };
    s->fn_ty = ty_func(s, (uint32_t)t_vec, params, 1u);
    /* Module constants: i32 0, 1, 2 (buffer location), 16 -> value ids 1..4. */
    mconst_int(s, (uint32_t)t_i32, 0);
    mconst_int(s, (uint32_t)t_i32, 1);
    mconst_int(s, (uint32_t)t_i32, 2);
    mconst_int(s, (uint32_t)t_i32, 16);
    fconst_float(s, (uint32_t)t_f32, 0x3F000000ull); /* 0.5f */
    fconst_float(s, (uint32_t)t_f32, 0x3E800000ull); /* 0.25f */
    fconst_float(s, (uint32_t)t_f32, 0x3F800000ull); /* 1.0f */
    uint32_t lanes[4] = { 0u, 1u, 1u, 2u };
    cn_t *agg = fconst_vec(s, (uint32_t)t_vec, lanes, 4u);
    /* Fixed explicit absolute value IDs: function 0, module i32 constants 1..4,
     * pointer arg 5, floats 6,7,8 -> aggregate lanes [6,7,7,8] (repeated 7). */
    agg->use_abs = 1;
    static const uint64_t kBufAbs[4] = { 6u, 7u, 7u, 8u };
    for (uint32_t i = 0; i < 4u; i++) agg->abs_id[i] = kBufAbs[i];
    s->ret_kind = 1;
    s->ret_const = (uint32_t)(s->nfconst - 1);

    uint32_t s_buf = md_str(s, "air.buffer");
    uint32_t s_loc = md_str(s, "air.location_index");
    uint32_t s_read = md_str(s, "air.read");
    uint32_t s_as = md_str(s, "air.address_space");
    uint32_t s_sz = md_str(s, "air.arg_type_size");
    uint32_t s_al = md_str(s, "air.arg_type_align_size");
    uint32_t s_tk = md_str(s, "air.arg_type_name");
    uint32_t s_f4 = md_str(s, "float4");
    uint32_t s_an = md_str(s, "air.arg_name");
    uint32_t s_bn = md_str(s, "buf");
    uint32_t s_rt = md_str(s, "air.render_target");
    uint32_t m_v0 = md_val(s, (uint32_t)t_i32, 1u);
    uint32_t m_v1 = md_val(s, (uint32_t)t_i32, 2u);
    uint32_t m_v2 = md_val(s, (uint32_t)t_i32, 3u);
    uint32_t m_v16 = md_val(s, (uint32_t)t_i32, 4u);
    int32_t arg_ops[16] = {
        (int32_t)m_v0, (int32_t)s_buf, (int32_t)s_loc, (int32_t)m_v2, (int32_t)m_v1,
        (int32_t)s_read, (int32_t)s_as, (int32_t)m_v1, (int32_t)s_sz, (int32_t)m_v16,
        (int32_t)s_al, (int32_t)m_v16, (int32_t)s_tk, (int32_t)s_f4,
        (int32_t)s_an, (int32_t)s_bn
    };
    uint32_t m_arg = md_node(s, arg_ops, 16u);
    uint32_t m_inputs = md_node(s, (int32_t[]){ (int32_t)m_arg }, 1u);
    int32_t out_ops[4] = { (int32_t)s_rt, (int32_t)m_v0, (int32_t)s_tk, (int32_t)s_f4 };
    uint32_t m_leaf = md_node(s, out_ops, 4u);
    uint32_t m_outputs = md_node(s, (int32_t[]){ (int32_t)m_leaf }, 1u);
    uint32_t m_fn = md_val(s, (uint32_t)s->fn_ty, 0u);
    int32_t entry_ops[3] = { (int32_t)m_fn, (int32_t)m_outputs, (int32_t)m_inputs };
    uint32_t m_entry = md_node(s, entry_ops, 3u);
    md_name(s, "air.fragment");
    md_named(s, m_entry);
}


static void make_frag_data(spec_t *s, int int_data)
{
    memset(s, 0, sizeof *s);
    s->name = int_data ? "item316_int_data" : "item316_ps_data";
    s->triple = kGfxTriple;
    s->emit_metadata = 1;
    s->emit_function = 1;
    s->linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    int t_void = ty_void(s); (void)t_void;
    int t_i32 = ty_i32(s);
    int t_vec;
    if (int_data) {
        t_vec = ty_vec(s, (uint32_t)t_i32, 4u);
        s->fn_ty = ty_func(s, (uint32_t)t_vec, NULL, 0u);
        mconst_int(s, (uint32_t)t_i32, 0);
        static const uint64_t kIntData[4] = {
            0xFFFFFFFFull, 0x80000000ull, 0x7FFFFFFFull, 0x00000000ull
        };
        fconst_data(s, (uint32_t)t_vec, kIntData, 4u);
    } else {
        int t_f32 = ty_f32(s);
        t_vec = ty_vec(s, (uint32_t)t_f32, 4u);
        s->fn_ty = ty_func(s, (uint32_t)t_vec, NULL, 0u);
        mconst_int(s, (uint32_t)t_i32, 0);
        static const uint64_t kF32Data[4] = {
            0x3DCCCCCDull, 0x3F000000ull, 0x3E800000ull, 0x3F800000ull
        };
        fconst_data(s, (uint32_t)t_vec, kF32Data, 4u);
    }
    s->ret_kind = 1;
    s->ret_const = 0u;

    uint32_t m_rt = md_str(s, "air.render_target");
    uint32_t m_tk = md_str(s, "air.arg_type_name");
    uint32_t m_f4 = md_str(s, "float4");
    uint32_t m_zero = md_val(s, (uint32_t)t_i32, 1u);
    int32_t leaf_ops[4] = { (int32_t)m_rt, (int32_t)m_zero, (int32_t)m_tk, (int32_t)m_f4 };
    uint32_t m_leaf = md_node(s, leaf_ops, 4u);
    uint32_t m_outputs = md_node(s, (int32_t[]){ (int32_t)m_leaf }, 1u);
    uint32_t m_inputs = md_node(s, NULL, 0u);
    uint32_t m_fn = md_val(s, (uint32_t)s->fn_ty, 0u);
    int32_t entry_ops[3] = { (int32_t)m_fn, (int32_t)m_outputs, (int32_t)m_inputs };
    uint32_t m_entry = md_node(s, entry_ops, 3u);
    md_name(s, "air.fragment");
    md_named(s, m_entry);
}

/* Explicit absolute value-ID aggregate operands. Preceding module float
 * constants occupy IDs 1..3 and the function float constants IDs 4..7. Wrong
 * relative resolution (value_count 8 - absolute id) lands on valid, distinct
 * float constants for every lane, so a relative decoder silently returns the
 * wrong color instead of failing. */
static void make_vertex_abs(spec_t *s, int variant)
{
    memset(s, 0, sizeof *s);
    s->name = variant ? "item316_vs_abs_b" : "item316_vs_abs_a";
    s->triple = kGfxTriple;
    s->emit_metadata = 1;
    s->emit_function = 1;
    s->linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    int t_void = ty_void(s); (void)t_void;
    int t_f32 = ty_f32(s);
    int t_vec = ty_vec(s, (uint32_t)t_f32, 4u);
    s->fn_ty = ty_func(s, (uint32_t)t_vec, NULL, 0u);
    /* Unrelated preceding module constants -> absolute value IDs 1, 2, 3. */
    cn_t *m0 = const_add(s->mconst, &s->nmconst, CK_FLOAT, (uint32_t)t_f32);
    m0->bits = 0x3E4CCCCDull; /* 0.2f */
    cn_t *m1 = const_add(s->mconst, &s->nmconst, CK_FLOAT, (uint32_t)t_f32);
    m1->bits = 0x3D4CCCCDull; /* 0.05f */
    cn_t *m2 = const_add(s->mconst, &s->nmconst, CK_FLOAT, (uint32_t)t_f32);
    m2->bits = 0x3F400000ull; /* 0.75f */
    /* Function constants -> absolute value IDs 4, 5, 6, 7. */
    fconst_float(s, (uint32_t)t_f32, 0x3DCCCCCDull); /* id 4: 0.1f */
    fconst_float(s, (uint32_t)t_f32, 0x3F000000ull); /* id 5: 0.5f */
    fconst_float(s, (uint32_t)t_f32, 0x3E800000ull); /* id 6: 0.25f */
    fconst_float(s, (uint32_t)t_f32, 0x3F800000ull); /* id 7: 1.0f */
    uint32_t lanes[4] = { 0u, 0u, 0u, 0u };
    cn_t *agg = fconst_vec(s, (uint32_t)t_vec, lanes, 4u);
    agg->use_abs = 1;
    if (variant) {
        static const uint64_t kAbsB[4] = { 1u, 7u, 1u, 4u }; /* m0,f3,m0,f0 */
        for (uint32_t i = 0; i < 4u; i++) agg->abs_id[i] = kAbsB[i];
    } else {
        static const uint64_t kAbsA[4] = { 7u, 5u, 6u, 4u }; /* f3,f1,f2,f0 */
        for (uint32_t i = 0; i < 4u; i++) agg->abs_id[i] = kAbsA[i];
    }
    s->ret_kind = 1;
    s->ret_const = (uint32_t)(s->nfconst - 1);

    uint32_t m_tk = md_str(s, "air.arg_type_name");
    uint32_t m_f4 = md_str(s, "float4");
    uint32_t m_pos = md_str(s, "air.position");
    int32_t leaf_ops[3] = { (int32_t)m_tk, (int32_t)m_f4, (int32_t)m_pos };
    uint32_t m_leaf = md_node(s, leaf_ops, 3u);
    uint32_t m_outputs = md_node(s, (int32_t[]){ (int32_t)m_leaf }, 1u);
    uint32_t m_inputs = md_node(s, NULL, 0u);
    uint32_t m_fn = md_val(s, (uint32_t)s->fn_ty, 0u);
    int32_t entry_ops[3] = { (int32_t)m_fn, (int32_t)m_outputs, (int32_t)m_inputs };
    uint32_t m_entry = md_node(s, entry_ops, 3u);
    md_name(s, "air.vertex");
    md_named(s, m_entry);
}

/* ---- decode-only assertions ---- */
static void test_decode_section(void)
{
    spec_t s;
    fixture_t fx;
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t mod;
    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t len = 0;

    /* 1. Fragment constant color: exact bits, metadata graph, canonical text. */
    make_frag_const(&s, 0);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &mod,
                            text, sizeof text, &len, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.type_count, 5u);
    CHECK_EQ(mod.types[2].kind, NVMTL_AIR_SEM_TYPE_FLOAT);
    CHECK_EQ(mod.types[2].float_bits, 32u);
    CHECK_EQ(mod.types[3].kind, NVMTL_AIR_SEM_TYPE_VECTOR);
    CHECK_EQ(mod.types[3].elem_type, 2u);
    CHECK_EQ(mod.types[3].elem_count, 4u);
    CHECK_EQ(mod.functions[0].ret_type, 3u);
    CHECK_EQ(mod.functions[0].return_type_id, 3u);
    CHECK_EQ(mod.functions[0].return_const_index, 5u);
    CHECK_EQ(mod.const_count, 6u);
    CHECK_EQ(mod.constants[0].kind, NVMTL_AIR_SEM_CONST_INTEGER);
    CHECK_EQ(mod.constants[1].kind, NVMTL_AIR_SEM_CONST_FLOAT);
    CHECK_EQ(mod.constants[1].bits, 0x3DCCCCCDull);
    CHECK_EQ(mod.constants[2].bits, 0x3F000000ull);
    CHECK_EQ(mod.constants[3].bits, 0x3E800000ull);
    CHECK_EQ(mod.constants[4].bits, 0x3F800000ull);
    CHECK_EQ(mod.constants[5].kind, NVMTL_AIR_SEM_CONST_VECTOR);
    CHECK_EQ(mod.constants[5].type_id, 3u);
    CHECK_EQ(mod.constants[5].elem_type, 2u);
    CHECK_EQ(mod.constants[5].elem_count, 4u);
    CHECK_EQ(mod.constants[5].elem_bits[0], 0x3DCCCCCDull);
    CHECK_EQ(mod.constants[5].elem_bits[1], 0x3F000000ull);
    CHECK_EQ(mod.constants[5].elem_bits[2], 0x3E800000ull);
    CHECK_EQ(mod.constants[5].elem_bits[3], 0x3F800000ull);
    CHECK_EQ(mod.air_stage, NVMTL_AIR_SEM_STAGE_FRAGMENT);
    CHECK_STR(mod.air_entry_name, "air.fragment");
    CHECK_STR(text, kGoldenPsConst);

    /* Wrapper container path must decode the same module. */
    fixture_t wrapped;
    size_t wn = wrap_fixture(&fx, &wrapped);
    CHECK(wn > fx.size);
    CHECK_EQ(decode_fx(&wrapped, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &info, &mod, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(info.container_kind, NVMTL_AIR_DECODE_CONTAINER_WRAPPER);
    CHECK_EQ(info.wrapper_offset, 20u);
    CHECK_EQ(info.wrapper_cpu_type, 0x01000007u);
    CHECK_STR(mod.functions[0].name, "item316_ps_const");
    CHECK_EQ(nvmtl_air_decode_to_text(&mod, text, sizeof text, &len, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_HAS(text, "ret <4 x float> <float 0x3DCCCCCD, float 0x3F000000, float 0x3E800000, float 0x3F800000>");

    /* Old 2C API (flags == 0) still refuses float types and vector constants. */
    CHECK_EQ(decode_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_NONE, &info, &mod, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    CHECK_EQ(err.status, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    CHECK_EQ(err.block_id, 17u);
    CHECK_EQ(err.record_code, 3u);

    /* 2. Vertex position constant: stage, name and exact lane bits. */
    make_vertex_pos(&s);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &mod,
                            text, sizeof text, &len, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.air_stage, NVMTL_AIR_SEM_STAGE_VERTEX);
    CHECK_STR(mod.air_entry_name, "air.vertex");
    CHECK_STR(mod.functions[0].name, "item316_vs_pos");
    CHECK_EQ(mod.functions[0].return_const_index, 4u);
    CHECK_EQ(mod.constants[4].elem_bits[0], 0x3F000000ull);
    CHECK_EQ(mod.constants[4].elem_bits[1], 0xBF000000ull);
    CHECK_EQ(mod.constants[4].elem_bits[2], 0x3E800000ull);
    CHECK_EQ(mod.constants[4].elem_bits[3], 0x3F800000ull);
    CHECK_STR(text, kGoldenVsPos);

    /* 3. Fragment with one buffer binding and constant color. */
    make_frag_buf(&s);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &mod,
                            text, sizeof text, &len, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.functions[0].param_count, 1u);
    CHECK_EQ(mod.types[mod.functions[0].param_types[0]].kind, NVMTL_AIR_SEM_TYPE_POINTER);
    CHECK_EQ(mod.types[mod.functions[0].param_types[0]].addrspace, 1u);
    CHECK_EQ(mod.functions[0].return_const_index, 7u);
    CHECK_EQ(mod.constants[7].elem_bits[0], 0x3F000000ull);
    CHECK_EQ(mod.constants[7].elem_bits[1], 0x3E800000ull);
    CHECK_EQ(mod.constants[7].elem_bits[2], 0x3E800000ull);
    CHECK_EQ(mod.constants[7].elem_bits[3], 0x3F800000ull);
    CHECK_HAS(text, "define <4 x float> @item316_ps_buf(ptr addrspace(1) %0) {");
    CHECK_HAS(text, "!\"air.buffer\", !\"air.location_index\", i32 2, i32 1");
    CHECK_HAS(text, "!\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 16");
    CHECK_HAS(text, "!\"air.render_target\", i32 0, !\"air.arg_type_name\", !\"float4\"");
    CHECK_STR(text, kGoldenPsBuf);

    /* 4. Vector zeroinitializer via CST_CODE_NULL. */
    make_frag_const(&s, 1);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &mod,
                            text, sizeof text, &len, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.functions[0].return_const_index, 1u);
    CHECK_EQ(mod.constants[1].kind, NVMTL_AIR_SEM_CONST_NULL);
    CHECK_EQ(mod.constants[1].type_id, 3u);
    CHECK_EQ(mod.constants[1].bit_width, 128u);
    CHECK_EQ(mod.constants[1].bits, 0u);
    CHECK_STR(text, kGoldenPsZero);


    /* 5. CST_CODE_DATA (record 22), the common modern-LLVM representation for
     * a constant f32 vector: four raw IEEE-754 operands in element order. */
    make_frag_data(&s, 0);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &mod,
                            text, sizeof text, &len, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.functions[0].return_const_index, 1u);
    CHECK_EQ(mod.constants[1].kind, NVMTL_AIR_SEM_CONST_VECTOR);
    CHECK_EQ(mod.constants[1].type_id, 3u);
    CHECK_EQ(mod.constants[1].elem_type, 2u);
    CHECK_EQ(mod.constants[1].elem_count, 4u);
    CHECK_EQ(mod.constants[1].bit_width, 128u);
    CHECK_EQ(mod.constants[1].elem_bits[0], 0x3DCCCCCDull);
    CHECK_EQ(mod.constants[1].elem_bits[1], 0x3F000000ull);
    CHECK_EQ(mod.constants[1].elem_bits[2], 0x3E800000ull);
    CHECK_EQ(mod.constants[1].elem_bits[3], 0x3F800000ull);
    CHECK_STR(text, kGoldenPsData);
    CHECK_EQ(decode_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_NONE, &info, &mod, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);

    /* 6. CST_CODE_DATA integer vector, exact raw bit preservation and signed
     * canonical text (distinct nonpalindromic lanes including high bits). */
    make_frag_data(&s, 1);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &mod,
                            text, sizeof text, &len, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.types[2].kind, NVMTL_AIR_SEM_TYPE_VECTOR);
    CHECK_EQ(mod.types[2].elem_type, 1u);
    CHECK_EQ(mod.types[2].elem_count, 4u);
    CHECK_EQ(mod.functions[0].return_const_index, 1u);
    CHECK_EQ(mod.constants[1].elem_bits[0], 0xFFFFFFFFull);
    CHECK_EQ(mod.constants[1].elem_bits[1], 0x80000000ull);
    CHECK_EQ(mod.constants[1].elem_bits[2], 0x7FFFFFFFull);
    CHECK_EQ(mod.constants[1].elem_bits[3], 0x00000000ull);
    CHECK_STR(text, kGoldenIntData);
    CHECK_EQ(decode_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_NONE, &info, &mod, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);

    /* 7. Fixed explicit absolute value IDs: distinct nonpalindromic lanes
     * [7,5,6,4] (f3,f1,f2,f0) after unrelated preceding module constants. */
    make_vertex_abs(&s, 0);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &mod,
                            text, sizeof text, &len, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.const_count, 8u);
    CHECK_EQ(mod.constants[0].bits, 0x3E4CCCCDull); /* module id 1 */
    CHECK_EQ(mod.constants[1].bits, 0x3D4CCCCDull); /* module id 2 */
    CHECK_EQ(mod.constants[2].bits, 0x3F400000ull); /* module id 3 */
    CHECK_EQ(mod.constants[3].bits, 0x3DCCCCCDull); /* f0 id 4 */
    CHECK_EQ(mod.constants[4].bits, 0x3F000000ull); /* f1 id 5 */
    CHECK_EQ(mod.constants[5].bits, 0x3E800000ull); /* f2 id 6 */
    CHECK_EQ(mod.constants[6].bits, 0x3F800000ull); /* f3 id 7 */
    CHECK_EQ(mod.functions[0].return_const_index, 7u);
    CHECK_EQ(mod.constants[7].kind, NVMTL_AIR_SEM_CONST_VECTOR);
    CHECK_EQ(mod.constants[7].elem_bits[0], 0x3F800000ull); /* id 7 (f3), not rel 1 */
    CHECK_EQ(mod.constants[7].elem_bits[1], 0x3F000000ull); /* id 5 (f1), not rel 3 */
    CHECK_EQ(mod.constants[7].elem_bits[2], 0x3E800000ull); /* id 6 (f2), not rel 2 */
    CHECK_EQ(mod.constants[7].elem_bits[3], 0x3DCCCCCDull); /* id 4 (f0) */
    /* The wrong relative resolution would have been valid but different floats. */
    CHECK(mod.constants[7].elem_bits[0] != 0x3E4CCCCDull);
    CHECK(mod.constants[7].elem_bits[1] != 0x3F400000ull);
    CHECK(mod.constants[7].elem_bits[2] != 0x3D4CCCCDull);
    /* Reversal/asymmetry check: lanes are not a palindrome or uniform splat. */
    CHECK(mod.constants[7].elem_bits[0] != mod.constants[7].elem_bits[3]);
    CHECK(mod.constants[7].elem_bits[1] != mod.constants[7].elem_bits[2]);
    CHECK_STR(text, kGoldenVsAbsA);

    /* 8. Repeated references and a lane that directly names an unrelated
     * preceding module constant: fixed absolute IDs [1,7,1,4] -> m0,f3,m0,f0. */
    make_vertex_abs(&s, 1);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &mod,
                            text, sizeof text, &len, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.functions[0].return_const_index, 7u);
    CHECK_EQ(mod.constants[7].elem_bits[0], 0x3E4CCCCDull); /* module id 1 (m0), not rel 7 */
    CHECK_EQ(mod.constants[7].elem_bits[1], 0x3F800000ull); /* id 7 (f3), not rel 1 */
    CHECK_EQ(mod.constants[7].elem_bits[2], 0x3E4CCCCDull); /* repeated module id 1 */
    CHECK_EQ(mod.constants[7].elem_bits[3], 0x3DCCCCCDull); /* id 4 (f0) */
    CHECK(mod.constants[7].elem_bits[0] != 0x3F800000ull);
    CHECK(mod.constants[7].elem_bits[1] != 0x3E4CCCCDull);
    CHECK_STR(text, kGoldenVsAbsB);

    /* Text capacity failure is fail-closed and clears the output. */
    char tiny[16];
    CHECK_EQ(nvmtl_air_decode_to_text(&mod, tiny, sizeof tiny, NULL, &err),
             NVMTL_AIR_DECODE_ERR_OVERSIZE);
    CHECK_EQ(tiny[0], 0);
}

static void expect_bad(const spec_t *s, uint32_t flags, int want, const char *label)
{
    fixture_t fx;
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t mod;
    build_fixture(s, &fx);
    const int rc = decode_fx(&fx, flags, &info, &mod, &err);
    g_checks++;
    if (rc != want) {
        fprintf(stderr, "FAIL %s: rc=%d (%s) expected %d (%s)\n", label, rc,
                nvmtl_air_decode_status_str(rc), want, nvmtl_air_decode_status_str(want));
        g_failures++;
    }
}

static void test_negative_decode(void)
{
    spec_t s;
    fixture_t fx;
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t mod;

    /* Unknown flags are rejected before parsing. */
    make_frag_const(&s, 0);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_fx(&fx, 2u, &info, &mod, &err), NVMTL_AIR_DECODE_ERR_ARG);

    /* Item 2W: half (type code 10) is a strict 16-bit f16 declaration;
     * double (code 4) remains unsupported. */
    make_frag_const(&s, 0);
    ty_raw(&s, 10u, NULL, 0u);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &info, &mod, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.type_count, (uint32_t)s.ntypes);
    CHECK_EQ(mod.types[s.ntypes - 1].kind, NVMTL_AIR_SEM_TYPE_HALF);
    CHECK_EQ(mod.types[s.ntypes - 1].float_bits, 16u);
    make_frag_const(&s, 0);
    ty_raw(&s, 4u, NULL, 0u);
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "double type");

    /* Vector lane count limits and element kinds. */
    make_frag_const(&s, 0);
    s.types[3].count = 0u;
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_MALFORMED, "vector count 0");
    make_frag_const(&s, 0);
    s.types[3].count = 5u;
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "vector count 5");
    make_frag_const(&s, 0);
    s.types[3].elem = 0u; /* void type as vector element */
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "vector void element");
    make_frag_const(&s, 0);
    s.types[3].elem = 99u;
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "vector bad element ref");

    /* No silent integer width drop in the extended API (i24 outside frontend set). */
    make_frag_const(&s, 0);
    s.types[1].bits = 24u;
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "extended i24 type");

    /* Float constant operand must fit the exact 32-bit pattern. */
    make_frag_const(&s, 0);
    s.fconst[0].bits = 0x100000000ull;
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_MALFORMED, "float operand wider than 32 bits");
    /* CST_FLOAT applied to a non-float type. */
    make_frag_const(&s, 0);
    s.fconst[0].ty = 1u; /* i32 type id */
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "float record wrong type");
    /* Item 387 contract migration: scalar f32 CST_CODE_NULL is the exact
     * +0.0 constant (kind NULL, bit_width 32, bits 0) and is accepted alone
     * and as an exact-type lane of a float vector aggregate. */
    make_frag_const(&s, 0);
    s.fconst[0].kind = CK_NULL;
    build_fixture(&s, &fx);
    {
        char nf_text[2048];
        size_t nf_len = 0u;
        CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &mod,
                                nf_text, sizeof nf_text, &nf_len, &err),
                 NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod.constants[1].kind, NVMTL_AIR_SEM_CONST_NULL);
        CHECK_EQ(mod.constants[1].bit_width, 32u);
        CHECK_EQ(mod.constants[1].bits, 0u);
        CHECK_EQ(mod.constants[1].executable, 1u);
        CHECK_EQ(mod.constants[5].kind, NVMTL_AIR_SEM_CONST_VECTOR);
        CHECK_EQ(mod.constants[5].elem_bits[0], 0u);
        CHECK(strstr(nf_text, "ret <4 x float> <float 0x00000000, "
                              "float 0x3F000000, float 0x3E800000, "
                              "float 0x3F800000>") != NULL);
    }

    /* Aggregate vector constant shape/reference validation using absolute IDs. */
    make_frag_const(&s, 0);
    s.fconst[4].lane_count = 3u;
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_MALFORMED, "vector aggregate 3 of 4 lanes");
    make_frag_const(&s, 0);
    s.fconst[4].use_abs = 1;
    s.fconst[4].abs_id[0] = 0u; /* function value: not a constant */
    s.fconst[4].abs_id[1] = 5u; s.fconst[4].abs_id[2] = 4u; s.fconst[4].abs_id[3] = 2u;
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "aggregate abs id 0 function");
    make_frag_const(&s, 0);
    s.fconst[4].use_abs = 1;
    s.fconst[4].abs_id[0] = 99u; /* out of absolute value range */
    s.fconst[4].abs_id[1] = 5u; s.fconst[4].abs_id[2] = 4u; s.fconst[4].abs_id[3] = 2u;
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "aggregate abs id oob");
    make_frag_const(&s, 0);
    /* Module i32 0 constant is absolute value id 1 (wrong element type). */
    s.fconst[4].use_abs = 1;
    s.fconst[4].abs_id[0] = 1u;
    s.fconst[4].abs_id[1] = 5u; s.fconst[4].abs_id[2] = 4u; s.fconst[4].abs_id[3] = 2u;
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "aggregate abs wrong element type");
    /* Aggregate record on a scalar float type. */
    make_frag_const(&s, 0);
    s.fconst[4].ty = 2u;
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "aggregate on scalar type");
    /* Absolute ID naming a function argument (value id 5 in make_frag_buf):
     * arguments are not constants. */
    make_frag_buf(&s);
    s.fconst[3].abs_id[0] = 5u;
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "aggregate abs arg lane");

    /* CST_CODE_DATA shape/type validation. */
    make_frag_data(&s, 0);
    s.fconst[0].data_count = 3u;
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_MALFORMED, "data f32 wrong lane count");
    make_frag_data(&s, 0);
    s.fconst[0].data[0] = 0x100000000ull;
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_MALFORMED, "data f32 operand wider than 32 bits");
    make_frag_data(&s, 0);
    s.fconst[0].ty = 2u; /* scalar float */
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "data on scalar type");
    make_frag_data(&s, 1);
    s.fconst[0].data[0] = 0x100000000ull;
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_MALFORMED, "data i32 operand wider than 32 bits");
    make_frag_data(&s, 1);
    s.fconst[0].data_count = 3u;
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_MALFORMED, "data i32 wrong lane count");

    /* Return type mismatch: declare float return but return the vector constant. */
    make_frag_const(&s, 0);
    s.types[s.fn_ty].ret = 2u;
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "vector const for float return");

    /* Unsupported instructions stay refused in the extended API. */
    make_frag_const(&s, 0);
    s.extra_func_code = 34u; /* call */
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "call instruction in extended API");

    /* Unquoted punctuation in the function name is refused in the extended API. */
    make_frag_const(&s, 0);
    s.name = "item316,bad";
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "punctuated function name");

    /* Missing stage metadata / missing strtab remain refused. */
    make_frag_const(&s, 0);
    s.nmd -= 2;
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "missing stage named metadata");
    make_frag_const(&s, 0);
    s.strtab_mode = 1;
    expect_bad(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "missing strtab");

    /* Truncated bytes fail closed. */
    make_frag_const(&s, 0);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_fx(&(fixture_t){ .data = {0}, .size = 3u }, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                       &info, &mod, &err), NVMTL_AIR_DECODE_ERR_TRUNCATED);
    fixture_t cut = fx;
    cut.size = fx.size - 5u;
    CHECK(nvmtl_air_decode_semantic_ex(cut.data, cut.size, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                                        &info, &mod, &err) < 0);
}


/* ---- real frontend/loader compile section (CPU only, optional dylib) ---- */
static void set_frontend_env(const char *dylib_path)
{
    unsetenv("NVMTL_AIR_COMPILER_TEX");
    unsetenv("NVMTL_AIR_COMPILER_PHASE15");
    unsetenv("NVMTL_AIR_COMPILER_ARGBUF");
    unsetenv("NVMTL_AIR_COMPILER_TEX3D");
    unsetenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT");
    unsetenv("NVMTL_RENDER_G2_AIR_NIR");
    unsetenv("NULLARC_AIR_FC_SPEC");
    setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
    setenv("NVMTL_AIR_NIR_CACHE", "0", 1);
    setenv("NVMTL_COMPUTE_BACKEND", "native", 1);
    setenv("NVMTL_AIR_COMPILER", "nir", 1);
    setenv("NVMTL_AIR_GRAPHICS_COMPILER", "nir", 1);
    setenv("NVMTL_AIR_NIR_DYLIB", dylib_path, 1);
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
}

static int compile_graphics(const char *text, uint32_t stage,
                            nullarc_air_nir_graphics_result_t *out,
                            char *err, size_t err_len)
{
    nvmtl_air_nir_graphics_opts opts;
    memset(&opts, 0, sizeof opts);
    opts.stage = stage;
    opts.wave_size = 32u;
    memset(out, 0, sizeof *out);
    if (err && err_len) err[0] = 0;
    return nvmtl_air_nir_compile_graphics(text, &opts, out, err, err_len);
}

static void check_gfx_isa(const nullarc_air_nir_graphics_result_t *r)
{
    CHECK(r->isa != NULL);
    CHECK(r->isa_bytes >= 16u);
    CHECK_EQ(r->isa_bytes % 4u, 0u);
    CHECK(r->instructions >= 3u);
    if (r->isa && r->isa_bytes >= 16u) {
        const uint32_t *w = (const uint32_t *)(const void *)r->isa;
        const size_t n = r->isa_bytes / 4u;
        CHECK_EQ(w[n - 1u], 0xBFB00000u);
        int has_export = 0;
        for (size_t i = 0; i + 1u < n; i++)
            if ((w[i] & 0xFFFF0000u) == 0xF8000000u) has_export = 1;
        CHECK(has_export);
    }
}


static unsigned long long isa_fnv1a(const uint8_t *p, size_t n)
{
    unsigned long long h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) {
        h ^= (unsigned long long)p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static void compare_gfx_results(const char *tag,
                                const nullarc_air_nir_graphics_result_t *a,
                                const nullarc_air_nir_graphics_result_t *b)
{
    CHECK(a->isa != NULL && b->isa != NULL);
    CHECK_EQ(a->stage, b->stage);
    CHECK_EQ(a->abi_version, b->abi_version);
    CHECK_EQ(a->wave_size, b->wave_size);
    CHECK_EQ(a->isa_bytes, b->isa_bytes);
    if (a->isa && b->isa && a->isa_bytes == b->isa_bytes && a->isa_bytes > 0u)
        CHECK(memcmp(a->isa, b->isa, a->isa_bytes) == 0);
    CHECK_EQ(a->instructions, b->instructions);
    CHECK_EQ(a->vgprs, b->vgprs);
    CHECK_EQ(a->sgprs, b->sgprs);
    CHECK_EQ(a->lds_bytes, b->lds_bytes);
    CHECK_EQ(a->rsrc1, b->rsrc1);
    CHECK_EQ(a->rsrc2, b->rsrc2);
    CHECK_EQ(a->rsrc3, b->rsrc3);
    CHECK_EQ(a->rsrc4, b->rsrc4);
    CHECK_EQ(a->num_inputs, b->num_inputs);
    CHECK_EQ(a->num_outputs, b->num_outputs);
    CHECK_EQ(a->has_discard, b->has_discard);
    CHECK_EQ(a->n_buffers, b->n_buffers);
    CHECK_EQ(a->n_scalars, b->n_scalars);
    CHECK_EQ(a->user_sgprs, b->user_sgprs);
    CHECK_EQ(a->arg_abi, b->arg_abi);
    CHECK_EQ(a->n_arg_slots, b->n_arg_slots);
    CHECK_EQ(a->spi_shader_col_format, b->spi_shader_col_format);
    CHECK_EQ(a->cb_shader_mask, b->cb_shader_mask);
    CHECK_EQ(a->spi_shader_pos_format, b->spi_shader_pos_format);
    CHECK_EQ(a->vs_param_exports, b->vs_param_exports);
    CHECK_EQ(a->vs_has_attr_ring, b->vs_has_attr_ring);
    CHECK_EQ(a->spi_ps_in_control, b->spi_ps_in_control);
    CHECK_EQ(a->db_shader_control, b->db_shader_control);
    for (uint32_t i = 0; i < a->n_arg_slots && i < NULLARC_AIR_NIR_MAX_SLOTS; i++) {
        CHECK_EQ(a->arg_slots[i].kind, b->arg_slots[i].kind);
        CHECK_EQ(a->arg_slots[i].index, b->arg_slots[i].index);
        CHECK_EQ(a->arg_slots[i].offset, b->arg_slots[i].offset);
        CHECK_EQ(a->arg_slots[i].size, b->arg_slots[i].size);
    }
    (void)tag;
}

static void check_golden_result(const char *tag, const char *decoded_text,
                                const char *golden_text, uint32_t stage,
                                const nullarc_air_nir_graphics_result_t *decoded_res)
{
    CHECK_STR(decoded_text, golden_text);
    nullarc_air_nir_graphics_result_t g;
    char gerr[512];
    gerr[0] = 0;
    memset(&g, 0, sizeof g);
    CHECK_EQ(compile_graphics(golden_text, stage, &g, gerr, sizeof gerr), NVMTL_AIR_NIR_OK);
    CHECK_STR(gerr, "");
    CHECK_EQ(g.reason, NULLARC_AIR_NIR_GFX_REASON_OK);
    check_gfx_isa(&g);
    compare_gfx_results(tag, decoded_res, &g);
    if (getenv("ITEM316_EVIDENCE")) {
        printf("EVIDENCE %s stage=%u isa_bytes=%zu isa_fnv=%016llx golden_fnv=%016llx "
               "inst=%u rsrc1=0x%08X rsrc2=0x%08X rsrc3=0x%08X rsrc4=0x%08X "
               "user_sgprs=%u outputs=%u col_fmt=0x%X cb_mask=0x%X pos_fmt=0x%X\n",
               tag, decoded_res->stage, decoded_res->isa_bytes,
               isa_fnv1a(decoded_res->isa, decoded_res->isa_bytes),
               isa_fnv1a((const uint8_t *)golden_text, strlen(golden_text)),
               decoded_res->instructions, decoded_res->rsrc1, decoded_res->rsrc2,
               decoded_res->rsrc3, decoded_res->rsrc4, decoded_res->user_sgprs,
               decoded_res->num_outputs, decoded_res->spi_shader_col_format,
               decoded_res->cb_shader_mask, decoded_res->spi_shader_pos_format);
    }
    nvmtl_air_nir_graphics_result_free(&g);
}

static void test_frontend_compile(const char *dylib_path)
{
    if (!dylib_path || !dylib_path[0]) {
        printf("test_item316_air_real_decode: SKIP frontend compile checks "
               "(no built libnullarc_air_nir.dylib passed; decode/text checks still ran)\n");
        return;
    }
    set_frontend_env(dylib_path);

    spec_t s;
    fixture_t fx;
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t derr;
    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t len = 0;
    nullarc_air_nir_graphics_result_t gres;
    char cerr[512];
    char entry[64];
    uint8_t isa_ps_const[256];
    size_t isa_ps_const_bytes = 0;
    uint8_t isa_vs_pos[256];
    size_t isa_vs_pos_bytes = 0;

    /* Fragment: constant float4 color compiles to a non-trivial PS. */
    make_frag_const(&s, 0);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &mod,
                            text, sizeof text, &len, &derr), NVMTL_AIR_DECODE_OK);
    entry[0] = 0;
    CHECK_EQ(nvmtl_air_nir_cache_entry_name(text, len, NVMTL_ISA_STAGE_PS, entry), 1);
    CHECK_STR(entry, "item316_ps_const");
    memset(&gres, 0, sizeof gres);
    CHECK_EQ(compile_graphics(text, NULLARC_AIR_NIR_STAGE_FRAGMENT, &gres, cerr, sizeof cerr),
             NVMTL_AIR_NIR_OK);
    CHECK_STR(cerr, "");
    CHECK_EQ(gres.reason, NULLARC_AIR_NIR_GFX_REASON_OK);
    check_gfx_isa(&gres);
    CHECK_EQ(gres.stage, NULLARC_AIR_NIR_STAGE_FRAGMENT);
    CHECK_EQ(gres.wave_size, 32u);
    CHECK_EQ(gres.num_outputs, 1u);
    CHECK_EQ(gres.n_buffers, 0u);
    CHECK_EQ(gres.n_scalars, 0u);
    CHECK_EQ(gres.user_sgprs, 0u);
    CHECK_EQ(gres.arg_abi, NULLARC_AIR_NIR_LAYOUT_DIRECT);
    CHECK_EQ(gres.num_inputs, 0u);
    CHECK_EQ(gres.has_discard, 0u);
    CHECK_EQ(gres.spi_shader_col_format, 4u); /* FP16_ABGR MRT0 */
    CHECK_EQ(gres.cb_shader_mask, 0xFu);
    check_golden_result("ps_const", text, kGoldenPsConst, NULLARC_AIR_NIR_STAGE_FRAGMENT, &gres);
    isa_ps_const_bytes = gres.isa_bytes < sizeof isa_ps_const ? gres.isa_bytes : sizeof isa_ps_const;
    memcpy(isa_ps_const, gres.isa, isa_ps_const_bytes);
    nvmtl_air_nir_graphics_result_free(&gres);
    /* A different constant color must change the compiled ISA (not a no-op). */
    make_frag_const(&s, 0);
    s.fconst[0].bits = 0x41200000ull; /* 10.0f instead of 0.1f */
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &mod,
                            text, sizeof text, &len, &derr), NVMTL_AIR_DECODE_OK);
    memset(&gres, 0, sizeof gres);
    CHECK_EQ(compile_graphics(text, NULLARC_AIR_NIR_STAGE_FRAGMENT, &gres, cerr, sizeof cerr),
             NVMTL_AIR_NIR_OK);
    CHECK_STR(cerr, "");
    CHECK_EQ(gres.reason, NULLARC_AIR_NIR_GFX_REASON_OK);
    check_gfx_isa(&gres);
    check_golden_result("ps_const_alt", text, kGoldenPsConstAlt,
                        NULLARC_AIR_NIR_STAGE_FRAGMENT, &gres);
    {
        int differs = (gres.isa_bytes != isa_ps_const_bytes);
        if (!differs && gres.isa) {
            const size_t n = gres.isa_bytes < sizeof isa_ps_const
                                 ? gres.isa_bytes : sizeof isa_ps_const;
            differs = memcmp(gres.isa, isa_ps_const, n) != 0;
        }
        CHECK(differs);
    }
    nvmtl_air_nir_graphics_result_free(&gres);

    /* Vertex: constant position float4 compiles to a non-trivial VS. */
    make_vertex_pos(&s);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &mod,
                            text, sizeof text, &len, &derr), NVMTL_AIR_DECODE_OK);
    entry[0] = 0;
    CHECK_EQ(nvmtl_air_nir_cache_entry_name(text, len, NVMTL_ISA_STAGE_VS, entry), 1);
    CHECK_STR(entry, "item316_vs_pos");
    memset(&gres, 0, sizeof gres);
    CHECK_EQ(compile_graphics(text, NULLARC_AIR_NIR_STAGE_VERTEX, &gres, cerr, sizeof cerr),
             NVMTL_AIR_NIR_OK);
    CHECK_STR(cerr, "");
    CHECK_EQ(gres.reason, NULLARC_AIR_NIR_GFX_REASON_OK);
    check_gfx_isa(&gres);
    CHECK_EQ(gres.stage, NULLARC_AIR_NIR_STAGE_VERTEX);
    CHECK_EQ(gres.wave_size, 32u);
    CHECK_EQ(gres.num_outputs, 1u);
    CHECK_EQ(gres.n_buffers, 0u);
    CHECK_EQ(gres.n_scalars, 0u);
    CHECK_EQ(gres.user_sgprs, 0u);
    CHECK_EQ(gres.arg_abi, NULLARC_AIR_NIR_LAYOUT_DIRECT);
    CHECK_EQ(gres.num_inputs, 0u);
    CHECK_EQ(gres.vs_param_exports, 0u);
    CHECK_EQ(gres.vs_has_attr_ring, 0u);
    CHECK(gres.spi_shader_pos_format != 0u);
    check_golden_result("vs_pos", text, kGoldenVsPos, NULLARC_AIR_NIR_STAGE_VERTEX, &gres);
    isa_vs_pos_bytes = gres.isa_bytes < sizeof isa_vs_pos ? gres.isa_bytes : sizeof isa_vs_pos;
    memcpy(isa_vs_pos, gres.isa, isa_vs_pos_bytes);
    nvmtl_air_nir_graphics_result_free(&gres);

    /* Fragment with one buffer binding + constant color: bindings match metadata. */
    make_frag_buf(&s);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &mod,
                            text, sizeof text, &len, &derr), NVMTL_AIR_DECODE_OK);
    entry[0] = 0;
    CHECK_EQ(nvmtl_air_nir_cache_entry_name(text, len, NVMTL_ISA_STAGE_PS, entry), 1);
    CHECK_STR(entry, "item316_ps_buf");
    memset(&gres, 0, sizeof gres);
    CHECK_EQ(compile_graphics(text, NULLARC_AIR_NIR_STAGE_FRAGMENT, &gres, cerr, sizeof cerr),
             NVMTL_AIR_NIR_OK);
    CHECK_STR(cerr, "");
    CHECK_EQ(gres.reason, NULLARC_AIR_NIR_GFX_REASON_OK);
    check_gfx_isa(&gres);
    CHECK_EQ(gres.wave_size, 32u);
    CHECK_EQ(gres.num_outputs, 1u);
    CHECK_EQ(gres.n_buffers, 1u);
    CHECK_EQ(gres.n_scalars, 0u);
    CHECK_EQ(gres.user_sgprs, 2u);
    CHECK_EQ(gres.n_arg_slots, 1u);
    CHECK_EQ(gres.arg_slots[0].kind, NULLARC_AIR_NIR_SLOT_BUFFER);
    CHECK_EQ(gres.arg_slots[0].index, 0u);
    CHECK_EQ(gres.arg_slots[0].offset, 0u);
    CHECK_EQ(gres.arg_slots[0].size, 2u);
    CHECK_EQ(gres.arg_abi, NULLARC_AIR_NIR_LAYOUT_DIRECT);
    CHECK_EQ(gres.spi_shader_col_format, 4u);
    CHECK_EQ(gres.cb_shader_mask, 0xFu);
    check_golden_result("ps_buf", text, kGoldenPsBuf, NULLARC_AIR_NIR_STAGE_FRAGMENT, &gres);
    nvmtl_air_nir_graphics_result_free(&gres);

    {
        nvmtl_air_nir_gfx_binding_map bm;
        char berr[160]; berr[0] = 0;
        memset(&bm, 0, sizeof bm);
        CHECK_EQ(nvmtl_air_nir_parse_graphics_bindings(text, NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                                       1u, 0u, 0u, &bm, berr, sizeof berr), 1);
        CHECK_STR(berr, "");
        CHECK_EQ(bm.n_buffers, 1u);
        CHECK_EQ(bm.buffer_binding[0], 2u);
        CHECK_EQ(bm.has_tex_slots, 1u);
        CHECK_EQ(bm.n_tex_slots, 0u);
    }

    /* Vector zeroinitializer fragment compiles too. */
    make_frag_const(&s, 1);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &mod,
                            text, sizeof text, &len, &derr), NVMTL_AIR_DECODE_OK);
    memset(&gres, 0, sizeof gres);
    CHECK_EQ(compile_graphics(text, NULLARC_AIR_NIR_STAGE_FRAGMENT, &gres, cerr, sizeof cerr),
             NVMTL_AIR_NIR_OK);
    CHECK_STR(cerr, "");
    check_gfx_isa(&gres);
    CHECK_EQ(gres.num_outputs, 1u);
    CHECK_EQ(gres.user_sgprs, 0u);
    CHECK_EQ(gres.spi_shader_col_format, 4u);
    CHECK_EQ(gres.cb_shader_mask, 0xFu);
    check_golden_result("ps_zero", text, kGoldenPsZero, NULLARC_AIR_NIR_STAGE_FRAGMENT, &gres);
    {
        int differs = (gres.isa_bytes != isa_ps_const_bytes);
        if (!differs && gres.isa) {
            const size_t n = gres.isa_bytes < sizeof isa_ps_const
                                 ? gres.isa_bytes : sizeof isa_ps_const;
            differs = memcmp(gres.isa, isa_ps_const, n) != 0;
        }
        CHECK(differs);
    }
    nvmtl_air_nir_graphics_result_free(&gres);

    /* CST_CODE_DATA vector constant: same independent golden text and ABI/ISA as
     * the aggregate representation of the same color. */
    make_frag_data(&s, 0);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &mod,
                            text, sizeof text, &len, &derr), NVMTL_AIR_DECODE_OK);
    entry[0] = 0;
    CHECK_EQ(nvmtl_air_nir_cache_entry_name(text, len, NVMTL_ISA_STAGE_PS, entry), 1);
    CHECK_STR(entry, "item316_ps_data");
    memset(&gres, 0, sizeof gres);
    CHECK_EQ(compile_graphics(text, NULLARC_AIR_NIR_STAGE_FRAGMENT, &gres, cerr, sizeof cerr),
             NVMTL_AIR_NIR_OK);
    CHECK_STR(cerr, "");
    CHECK_EQ(gres.reason, NULLARC_AIR_NIR_GFX_REASON_OK);
    check_gfx_isa(&gres);
    CHECK_EQ(gres.user_sgprs, 0u);
    CHECK_EQ(gres.num_outputs, 1u);
    CHECK_EQ(gres.spi_shader_col_format, 4u);
    CHECK_EQ(gres.cb_shader_mask, 0xFu);
    check_golden_result("ps_data", text, kGoldenPsData, NULLARC_AIR_NIR_STAGE_FRAGMENT, &gres);
    CHECK_EQ(gres.isa_bytes, isa_ps_const_bytes);
    if (gres.isa && gres.isa_bytes == isa_ps_const_bytes && isa_ps_const_bytes > 0u)
        CHECK(memcmp(gres.isa, isa_ps_const, isa_ps_const_bytes) == 0);
    nvmtl_air_nir_graphics_result_free(&gres);

    /* Distinct VS results from fixed absolute aggregate IDs: golden text and
     * actual emitted ISA/ABI must agree, and differ from the plain position VS. */
    uint8_t isa_abs_a[256];
    size_t isa_abs_a_bytes = 0;
    for (int variant = 0; variant < 2; variant++) {
        make_vertex_abs(&s, variant);
        build_fixture(&s, &fx);
        CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &mod,
                                text, sizeof text, &len, &derr), NVMTL_AIR_DECODE_OK);
        entry[0] = 0;
        CHECK_EQ(nvmtl_air_nir_cache_entry_name(text, len, NVMTL_ISA_STAGE_VS, entry), 1);
        CHECK_STR(entry, variant ? "item316_vs_abs_b" : "item316_vs_abs_a");
        memset(&gres, 0, sizeof gres);
        CHECK_EQ(compile_graphics(text, NULLARC_AIR_NIR_STAGE_VERTEX, &gres, cerr, sizeof cerr),
                 NVMTL_AIR_NIR_OK);
        CHECK_STR(cerr, "");
        CHECK_EQ(gres.reason, NULLARC_AIR_NIR_GFX_REASON_OK);
        check_gfx_isa(&gres);
        CHECK_EQ(gres.stage, NULLARC_AIR_NIR_STAGE_VERTEX);
        CHECK_EQ(gres.wave_size, 32u);
        CHECK_EQ(gres.num_outputs, 1u);
        CHECK_EQ(gres.n_buffers, 0u);
        CHECK_EQ(gres.n_scalars, 0u);
        CHECK_EQ(gres.user_sgprs, 0u);
        CHECK_EQ(gres.vs_param_exports, 0u);
        CHECK(gres.spi_shader_pos_format != 0u);
        check_golden_result(variant ? "vs_abs_b" : "vs_abs_a", text,
                            variant ? kGoldenVsAbsB : kGoldenVsAbsA,
                            NULLARC_AIR_NIR_STAGE_VERTEX, &gres);
        {
            int differs = (gres.isa_bytes != isa_vs_pos_bytes);
            if (!differs && gres.isa) {
                const size_t n = gres.isa_bytes < sizeof isa_vs_pos
                                     ? gres.isa_bytes : sizeof isa_vs_pos;
                differs = memcmp(gres.isa, isa_vs_pos, n) != 0;
            }
            CHECK(differs);
        }
        if (variant == 0) {
            isa_abs_a_bytes = gres.isa_bytes < sizeof isa_abs_a ? gres.isa_bytes : sizeof isa_abs_a;
            memcpy(isa_abs_a, gres.isa, isa_abs_a_bytes);
        } else {
            int differs = (gres.isa_bytes != isa_abs_a_bytes);
            if (!differs && gres.isa) {
                const size_t n = gres.isa_bytes < sizeof isa_abs_a
                                     ? gres.isa_bytes : sizeof isa_abs_a;
                differs = memcmp(gres.isa, isa_abs_a, n) != 0;
            }
            CHECK(differs);
        }
        nvmtl_air_nir_graphics_result_free(&gres);
    }

    /* Wrong stage is refused by the frontend (fragment text as vertex). */
    make_frag_const(&s, 0);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &mod,
                            text, sizeof text, &len, &derr), NVMTL_AIR_DECODE_OK);
    memset(&gres, 0, sizeof gres);
    CHECK_EQ(compile_graphics(text, NULLARC_AIR_NIR_STAGE_VERTEX, &gres, cerr, sizeof cerr),
             NVMTL_AIR_NIR_ERR_COMPILE);
    CHECK_HAS(cerr, "!air.vertex");
    CHECK(gres.isa == NULL);
    nvmtl_air_nir_graphics_result_free(&gres);

    nvmtl_air_nir_loader_reset();
}


/* ---- pure-C metadata consumers (always run, no Mesa/dylib needed) ---- */
static void test_metadata_consumers(void)
{
    spec_t s;
    fixture_t fx;
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t len = 0;
    char entry[64];
    nvmtl_air_nir_gfx_binding_map bm;
    char berr[160];

    /* Fragment constant color: PS entry name + zero bindings/textures. */
    make_frag_const(&s, 0);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &mod,
                            text, sizeof text, &len, &err), NVMTL_AIR_DECODE_OK);
    entry[0] = 0;
    CHECK_EQ(nvmtl_air_nir_cache_entry_name(text, len, NVMTL_ISA_STAGE_PS, entry), 1);
    CHECK_STR(entry, "item316_ps_const");
    entry[0] = 0;
    CHECK_EQ(nvmtl_air_nir_cache_entry_name(text, len, NVMTL_ISA_STAGE_VS, entry), 0);
    memset(&bm, 0, sizeof bm); berr[0] = 0;
    CHECK_EQ(nvmtl_air_nir_parse_graphics_bindings(text, NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                                   0u, 0u, 0u, &bm, berr, sizeof berr), 1);
    CHECK_STR(berr, "");
    CHECK_EQ(bm.n_buffers, 0u);
    CHECK_EQ(bm.n_tex_slots, 0u);
    CHECK_EQ(bm.has_tex_slots, 1u);
    memset(&bm, 0, sizeof bm); berr[0] = 0;
    CHECK_EQ(nvmtl_air_nir_parse_graphics_bindings(text, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                   0u, 0u, 0u, &bm, berr, sizeof berr), 0);
    CHECK_HAS(berr, "missing");

    /* Vertex position: VS entry name + metadata binding map. */
    make_vertex_pos(&s);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &mod,
                            text, sizeof text, &len, &err), NVMTL_AIR_DECODE_OK);
    entry[0] = 0;
    CHECK_EQ(nvmtl_air_nir_cache_entry_name(text, len, NVMTL_ISA_STAGE_VS, entry), 1);
    CHECK_STR(entry, "item316_vs_pos");
    memset(&bm, 0, sizeof bm); berr[0] = 0;
    CHECK_EQ(nvmtl_air_nir_parse_graphics_bindings(text, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                   0u, 0u, 0u, &bm, berr, sizeof berr), 1);
    CHECK_STR(berr, "");
    CHECK_EQ(bm.n_buffers, 0u);
    CHECK_EQ(bm.n_tex_slots, 0u);

    /* Fragment buffer binding: independent expected binding 2, size 16 in metadata. */
    make_frag_buf(&s);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &mod,
                            text, sizeof text, &len, &err), NVMTL_AIR_DECODE_OK);
    memset(&bm, 0, sizeof bm); berr[0] = 0;
    CHECK_EQ(nvmtl_air_nir_parse_graphics_bindings(text, NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                                   1u, 0u, 0u, &bm, berr, sizeof berr), 1);
    CHECK_STR(berr, "");
    CHECK_EQ(bm.n_buffers, 1u);
    CHECK_EQ(bm.buffer_binding[0], 2u);
    CHECK_EQ(bm.buffer_unused_mask, 0u);
    CHECK_EQ(bm.has_tex_slots, 1u);
    CHECK_EQ(bm.n_tex_slots, 0u);
    /* Declared count disagreement fails closed. */
    memset(&bm, 0, sizeof bm); berr[0] = 0;
    CHECK_EQ(nvmtl_air_nir_parse_graphics_bindings(text, NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                                   0u, 0u, 0u, &bm, berr, sizeof berr), 0);
    CHECK_HAS(berr, "disagrees with the compiled layout counts");
}

int main(int argc, char **argv)
{
    test_decode_section();
    test_negative_decode();
    test_metadata_consumers();
    test_frontend_compile(argc > 1 ? argv[1] : NULL);
    if (g_failures) {
        fprintf(stderr, "test_item316_air_real_decode: %d failure(s) in %d checks\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_item316_air_real_decode: OK (%d checks; strictly CPU-only, hand-authored bitcode fixtures)\n",
           g_checks);
    return 0;
}
