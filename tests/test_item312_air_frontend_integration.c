/*
 * NullArc - Item 312 independent offline AIR text frontend / metadata integration test.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Exercises the actual nvmtl_air_decode_semantic / nvmtl_air_decode_to_text output
 * (src/nmplugin/nvmtl_air_decode.c) against:
 *   - the actual loader + libnullarc_air_nir.dylib AIR -> NIR -> ACO frontend
 *     (src/nmplugin/nvmtl_air_nir_loader.c -> air_nir_compile_text), when a dylib
 *     path is supplied by the test runner;
 *   - the actual pure-C AIR text metadata consumers:
 *       nvmtl_air_nir_cache_entry_name (ISA cache entry name),
 *       nvmtl_air_nir_parse_graphics_bindings / buffer_usage / texture_usage /
 *       nvmtl_air_nir_graphics_arg_list_present,
 *       nvmtl_g2_vin_parse_air_inputs (G2 vertex-input metadata);
 *   - source-exercised entry, argument and return semantics for each fixture.
 *
 * Every bitcode fixture is original and hand-authored with the independent bit
 * writer below (no LLVM code, tools or imports). Metadata consumers run without
 * Mesa; the frontend compile section runs only when the runner passes a dylib
 * built from the real frontend + Mesa static libraries.
 */
#include "nvmtl_air_decode.h"
#include "nvmtl_air_nir_loader.h"
#include "nvmtl_air_nir_isa_cache.h"
#include "nvmtl_native_render_g2_runtime.h"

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
    if ((bitpos & 31u)) { g_failures++; return; }
    const size_t off = bitpos >> 3;
    if (off + 4u > sizeof(w->buf)) { g_failures++; return; }
    for (unsigned i = 0; i < 4u; i++) w->buf[off + i] = (uint8_t)(v >> (8u * i));
}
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
static void bw_rec(bw_t *w, unsigned width, uint32_t code, const uint64_t *ops, uint32_t nops)
{
    bw_put(w, 3u, width);
    bw_vbr(w, code, 6u);
    bw_vbr(w, nops, 6u);
    for (uint32_t i = 0; i < nops; i++) bw_vbr(w, ops[i], 6u);
}
static void bw_rec32(bw_t *w, unsigned width, uint32_t code, const uint32_t *ops, uint32_t nops)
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

/* ---- fixture specification ---- */
#define MAX_TYPES 10
#define MAX_MREC 32
#define MAX_MD 48
#define MAX_MD_OPS 24
#define MAX_PARAMS 8

enum { T_VOID = 0, T_INT, T_PTR, T_FUNC };
enum { MR_SETTYPE = 0, MR_INT, MR_NULL };
enum { MD_STR = 1, MD_VAL = 2, MD_NODE = 3, MD_NAME = 4, MD_NAMED = 10 };

typedef struct {
    uint8_t kind; uint32_t bits; uint32_t as;
    uint32_t ret; uint32_t nparams; uint32_t params[MAX_PARAMS];
} ty_t;

typedef struct {
    uint8_t kind;
    uint32_t ty;
    uint32_t bits;
    int64_t val;
} mrec_t;

typedef struct {
    uint8_t kind;
    char str[96];
    uint32_t a, b;                 /* MD_VAL: a=type id, b=value id */
    uint32_t ops[MAX_MD_OPS];      /* MD_NODE: zero-based md refs + 1; MD_NAMED: direct ref */
    uint32_t nops;
} mditem_t;

typedef struct {
    const char *name;
    const char *triple;
    const char *datalayout;
    const char *air_name;
    uint32_t linkage;
    ty_t types[MAX_TYPES];
    int ntypes;
    mrec_t mrec[MAX_MREC];
    int nmrec;
    int nconst_values;
    mditem_t md[MAX_MD];
    int nmd;
    int fn_ty;
    int version;                 /* 2 normal; 0 omit; 1/3 unsupported */
    int declare_blocks;          /* 1 normal */
    int unsupported_type_code;   /* nonzero: append type record code */
    int unsupported_func_code;   /* nonzero: append function record code */
    int extra_md_code;           /* nonzero: append metadata record code */
    int omit_ret;
    int ret_kind;                /* 0 void, 1 const, 2 arg */
    uint32_t ret_ty;
    uint32_t ret_bits;
    int64_t ret_val;
    uint32_t ret_arg;
} spec_t;

typedef struct { uint8_t data[16384]; size_t size; } fixture_t;

static int ty_add(spec_t *s, ty_t t)
{
    if (s->ntypes >= MAX_TYPES) { g_failures++; return 0; }
    s->types[s->ntypes] = t;
    return s->ntypes++;
}
static int ty_add_void(spec_t *s) { ty_t t = {T_VOID,0,0,0,0,{0}}; return ty_add(s, t); }
static int ty_add_ptr(spec_t *s, uint32_t as) { ty_t t = {T_PTR,0,as,0,0,{0}}; return ty_add(s, t); }
static int ty_add_int(spec_t *s, uint32_t bits) { ty_t t = {T_INT,bits,0,0,0,{0}}; return ty_add(s, t); }
static int ty_add_func(spec_t *s, uint32_t ret, int np, const uint32_t *p)
{
    ty_t t; memset(&t, 0, sizeof t);
    t.kind = T_FUNC; t.ret = ret; t.nparams = (uint32_t)np;
    for (int i = 0; i < np; i++) t.params[i] = p[i];
    return ty_add(s, t);
}
static int add_const_int(spec_t *s, uint32_t ty, uint32_t bits, int64_t val)
{
    if (s->nmrec + 2 > MAX_MREC) { g_failures++; return 0; }
    s->mrec[s->nmrec++] = (mrec_t){MR_SETTYPE, ty, 0, 0};
    s->mrec[s->nmrec++] = (mrec_t){MR_INT, ty, bits, val};
    s->nconst_values++;
    return s->nconst_values; /* value id: fn=0, first const=1 */
}
static int md_str(spec_t *s, const char *text)
{
    if (s->nmd >= MAX_MD) { g_failures++; return 0; }
    mditem_t *m = &s->md[s->nmd];
    memset(m, 0, sizeof *m);
    m->kind = MD_STR;
    snprintf(m->str, sizeof m->str, "%s", text);
    return s->nmd++;
}
static int md_val(spec_t *s, uint32_t ty, uint32_t vid)
{
    if (s->nmd >= MAX_MD) { g_failures++; return 0; }
    mditem_t *m = &s->md[s->nmd];
    memset(m, 0, sizeof *m);
    m->kind = MD_VAL; m->a = ty; m->b = vid;
    return s->nmd++;
}
static int md_node(spec_t *s, const int *refs, int n)
{
    if (s->nmd >= MAX_MD || n > MAX_MD_OPS) { g_failures++; return 0; }
    mditem_t *m = &s->md[s->nmd];
    memset(m, 0, sizeof *m);
    m->kind = MD_NODE; m->nops = (uint32_t)n;
    for (int i = 0; i < n; i++) m->ops[i] = (uint32_t)(refs[i] + 1);
    return s->nmd++;
}
static int md_name(spec_t *s, const char *name)
{
    if (s->nmd >= MAX_MD) { g_failures++; return 0; }
    mditem_t *m = &s->md[s->nmd];
    memset(m, 0, sizeof *m);
    m->kind = MD_NAME;
    snprintf(m->str, sizeof m->str, "%s", name);
    return s->nmd++;
}
static int md_named(spec_t *s, int ref)
{
    if (s->nmd >= MAX_MD) { g_failures++; return 0; }
    mditem_t *m = &s->md[s->nmd];
    memset(m, 0, sizeof *m);
    m->kind = MD_NAMED; m->nops = 1; m->ops[0] = (uint32_t)ref;
    return s->nmd++;
}

static void write_strtab(bw_t *w, const char *name)
{
    blk_t b = bw_begin(w, 2u, 23u, 3u);
    bw_put(w, 2u, 3u);           /* DEFINE_ABBREV */
    bw_vbr(w, 2u, 5u);           /* 2 fields */
    bw_put(w, 1u, 1u); bw_vbr(w, 1u, 8u); /* literal 1 */
    bw_put(w, 0u, 1u); bw_put(w, 5u, 3u); /* blob */
    bw_put(w, 4u, 3u);           /* abbrev id 4 */
    bw_vbr(w, (uint64_t)strlen(name), 6u);
    bw_align32(w);
    for (const char *p = name; *p; p++) bw_put(w, (unsigned char)*p, 8u);
    bw_align32(w);
    bw_end(w, b);
}

static uint64_t encode_rotated(int64_t val, uint32_t bits)
{
    if (bits == 0u) return 0u;
    if (bits > 64u) return (uint64_t)val; /* type is refused before this constant is decoded */
    if (bits == 64u) {
        uint64_t u = (uint64_t)val;
        return (u << 1) | (u >> 63);
    }
    uint64_t mask = ((uint64_t)1u << bits) - 1u;
    uint64_t u = (uint64_t)val & mask;
    return ((u << 1) | (u >> (bits - 1u))) & mask;
}

static void emit_spec(const spec_t *s, fixture_t *out)
{
    bw_t w; bw_init(&w);
    bw_put(&w, NVMTL_AIR_DECODE_RAW_MAGIC, 32u);
    blk_t mod = bw_begin(&w, 2u, 8u, 2u);
    if (s->version > 0) { uint64_t v[1] = {(uint64_t)s->version}; bw_rec(&w, 2u, 1u, v, 1u); }
    if (s->triple) bw_rec_chars(&w, 2u, 2u, s->triple);
    if (s->datalayout) bw_rec_chars(&w, 2u, 3u, s->datalayout);

    blk_t tb = bw_begin(&w, 2u, 17u, 2u);
    uint64_t ne[1] = {(uint64_t)s->ntypes};
    bw_rec(&w, 2u, 1u, ne, 1u);
    if (s->unsupported_type_code) {
        uint64_t bad[3] = {0u, 32u, 0u};
        bw_rec(&w, 2u, (uint32_t)s->unsupported_type_code, bad, 3u);
    }
    for (int i = 0; i < s->ntypes; i++) {
        const ty_t *t = &s->types[i];
        if (t->kind == T_VOID) bw_rec(&w, 2u, 2u, NULL, 0u);
        else if (t->kind == T_INT) { uint64_t o[1] = {t->bits}; bw_rec(&w, 2u, 7u, o, 1u); }
        else if (t->kind == T_PTR) { uint64_t o[1] = {t->as}; bw_rec(&w, 2u, 25u, o, 1u); }
        else if (t->kind == T_FUNC) {
            uint64_t o[2 + MAX_PARAMS];
            o[0] = 0u; o[1] = t->ret;
            for (uint32_t k = 0; k < t->nparams; k++) o[2 + k] = t->params[k];
            bw_rec(&w, 2u, 21u, o, 2u + t->nparams);
        }
    }
    bw_end(&w, tb);

    uint64_t fr[10] = {0u, (uint64_t)strlen(s->name), (uint64_t)s->fn_ty, 0u, 0u,
                       s->linkage, 0u, 0u, 0u, 0u};
    bw_rec(&w, 2u, 8u, fr, 10u);

    if (s->nmrec > 0) {
        blk_t cb = bw_begin(&w, 2u, 11u, 2u);
        for (int i = 0; i < s->nmrec; i++) {
            const mrec_t *r = &s->mrec[i];
            if (r->kind == MR_SETTYPE) { uint64_t o[1] = {r->ty}; bw_rec(&w, 2u, 1u, o, 1u); }
            else if (r->kind == MR_INT) {
                uint64_t o[1] = {encode_rotated(r->val, r->bits)};
                bw_rec(&w, 2u, 4u, o, 1u);
            } else {
                bw_rec(&w, 2u, 2u, NULL, 0u);
            }
        }
        bw_end(&w, cb);
    }

    blk_t mb = bw_begin(&w, 2u, 15u, 2u);
    if (s->extra_md_code) {
        uint64_t z[1] = {0u};
        bw_rec(&w, 2u, (uint32_t)s->extra_md_code, z, 1u);
    }
    for (int i = 0; i < s->nmd; i++) {
        const mditem_t *m = &s->md[i];
        if (m->kind == MD_STR) bw_rec_chars(&w, 2u, 1u, m->str);
        else if (m->kind == MD_VAL) { uint64_t o[2] = {m->a, m->b}; bw_rec(&w, 2u, 2u, o, 2u); }
        else if (m->kind == MD_NODE) bw_rec32(&w, 2u, 3u, m->ops, m->nops);
        else if (m->kind == MD_NAME) bw_rec_chars(&w, 2u, 4u, m->str);
        else if (m->kind == MD_NAMED) bw_rec32(&w, 2u, 10u, m->ops, 1u);
    }
    bw_end(&w, mb);

    blk_t fb = bw_begin(&w, 2u, 12u, 2u);
    uint64_t db[1] = {(uint64_t)(s->declare_blocks > 0 ? s->declare_blocks : 1)};
    bw_rec(&w, 2u, 1u, db, 1u);
    if (s->unsupported_func_code) {
        uint64_t o[2] = {0u, 0u};
        bw_rec(&w, 2u, (uint32_t)s->unsupported_func_code, o, 2u);
    } else if (!s->omit_ret) {
        if (s->ret_kind == 1) {
            blk_t cb = bw_begin(&w, 2u, 11u, 2u);
            uint64_t o[1] = {s->ret_ty}; bw_rec(&w, 2u, 1u, o, 1u);
            uint64_t iv[1] = {encode_rotated(s->ret_val, s->ret_bits)};
            bw_rec(&w, 2u, 4u, iv, 1u);
            bw_end(&w, cb);
            uint64_t rel[1] = {1u};
            bw_rec(&w, 2u, 10u, rel, 1u);
        } else if (s->ret_kind == 2) {
            /* function type parameter count is the last PARAM-count function type */
            uint32_t np = 0;
            for (int i = 0; i < s->ntypes; i++)
                if (s->types[i].kind == T_FUNC && i == s->fn_ty) np = s->types[i].nparams;
            uint64_t rel[1] = {(uint64_t)(np - s->ret_arg)};
            bw_rec(&w, 2u, 10u, rel, 1u);
        } else {
            bw_rec(&w, 2u, 10u, NULL, 0u);
        }
    }
    bw_end(&w, fb);
    bw_end(&w, mod);
    write_strtab(&w, s->name);
    if (w.bit & 7u) g_failures++;
    out->size = w.bit / 8u;
    memcpy(out->data, w.buf, out->size);
}

/* ---- fixture constructors ---- */
static void add_scalar_arg_meta(spec_t *s, int t_int, int t_ptr, int *out_node,
                                uint32_t index_value_id, const char *arg_name)
{
    int m_idx = md_val(s, (uint32_t)t_int, index_value_id);
    int m_tk = md_str(s, "air.arg_type_name");
    int m_tv = md_str(s, "uint");
    int m_ak = md_str(s, "air.arg_name");
    int m_an = md_str(s, arg_name);
    int refs[5] = {m_idx, m_tk, m_tv, m_ak, m_an};
    *out_node = md_node(s, refs, 5);
    (void)t_ptr;
}

static void finish_kernel_meta(spec_t *s, int t_ptr, const int *arg_nodes, int nargs,
                               int outputs_override)
{
    (void)t_ptr;
    int fn_md = md_val(s, 1u, 0u); /* ptr type id is 1 in every fixture below */
    int inputs = (nargs > 0) ? md_node(s, arg_nodes, nargs) : md_node(s, NULL, 0);
    int outputs = outputs_override >= 0 ? outputs_override : md_node(s, NULL, 0);
    int entry_refs[3] = {fn_md, outputs, inputs};
    int entry = md_node(s, entry_refs, 3);
    md_name(s, s->air_name);
    md_named(s, entry);
}

static void make_base_variant(fixture_t *fx, const char *name, uint32_t linkage,
                              int ret_kind, int64_t ret_val, uint32_t int_bits,
                              int ret_arg)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.air_name = "air.kernel"; s.triple = "air64_v28-apple-macosx26.7.0";
    s.linkage = linkage; s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s); (void)t_void;
    int t_ptr = ty_add_ptr(&s, 0);
    int t_int = ty_add_int(&s, int_bits);
    uint32_t pty[1] = {(uint32_t)t_int};
    s.fn_ty = ty_add_func(&s, ret_kind == 0 ? (uint32_t)t_void : (uint32_t)t_int, 1, pty);
    int vid0 = add_const_int(&s, (uint32_t)t_int, int_bits, 0);
    int argnode = 0;
    add_scalar_arg_meta(&s, t_int, t_ptr, &argnode, (uint32_t)vid0, "count");
    finish_kernel_meta(&s, t_ptr, &argnode, 1, -1);
    s.ret_kind = ret_kind; s.ret_ty = (uint32_t)t_int; s.ret_bits = int_bits;
    s.ret_val = ret_val; s.ret_arg = (uint32_t)ret_arg;
    emit_spec(&s, fx);
}

static void make_internal(fixture_t *fx)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = "item312_internal_kernel"; s.air_name = "air.kernel";
    s.triple = "air64_v28-apple-macosx26.7.0";
    s.datalayout = "e-p:64:64:64-i32:32:32";
    s.linkage = 3; s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s); (void)t_void;
    int t_ptr = ty_add_ptr(&s, 0);
    int t_int = ty_add_int(&s, 32);
    uint32_t pty[1] = {(uint32_t)t_int};
    s.fn_ty = ty_add_func(&s, (uint32_t)t_int, 1, pty);
    int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
    int argnode = 0;
    add_scalar_arg_meta(&s, t_int, t_ptr, &argnode, (uint32_t)vid0, "count");
    finish_kernel_meta(&s, t_ptr, &argnode, 1, -1);
    s.ret_kind = 1; s.ret_ty = (uint32_t)t_int; s.ret_bits = 32; s.ret_val = 1337;
    emit_spec(&s, fx);
}

static void make_scalar2(fixture_t *fx)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = "item312_scalar2"; s.air_name = "air.kernel";
    s.triple = "air64_v28-apple-macosx26.7.0"; s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s); (void)t_void;
    int t_ptr = ty_add_ptr(&s, 0);
    int t_int = ty_add_int(&s, 32);
    uint32_t pty[2] = {(uint32_t)t_int, (uint32_t)t_int};
    s.fn_ty = ty_add_func(&s, (uint32_t)t_void, 2, pty);
    int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
    int vid1 = add_const_int(&s, (uint32_t)t_int, 32, 1);
    int n0 = 0, n1 = 0;
    add_scalar_arg_meta(&s, t_int, t_ptr, &n0, (uint32_t)vid0, "a");
    add_scalar_arg_meta(&s, t_int, t_ptr, &n1, (uint32_t)vid1, "b");
    int args[2] = {n0, n1};
    finish_kernel_meta(&s, t_ptr, args, 2, -1);
    s.ret_kind = 0;
    emit_spec(&s, fx);
}

/* Buffer metadata node matching the repository AIR metadata shape (air.buffer,
 * air.location_index, air.read, air.address_space, air.arg_type_size,
 * air.arg_type_align_size, air.arg_type_name, air.arg_name). */
static int add_buffer_arg_meta(spec_t *s, int t_int, uint32_t size_vid, uint32_t align_vid,
                               uint32_t loc_vid, uint32_t as_vid, const char *arg_name)
{
    int m_idx  = md_val(s, (uint32_t)t_int, 1u);
    int m_buf  = md_str(s, "air.buffer");
    int m_lk   = md_str(s, "air.location_index");
    int v_loc  = md_val(s, (uint32_t)t_int, loc_vid);
    int v_one  = md_val(s, (uint32_t)t_int, 2u);
    int m_rd   = md_str(s, "air.read");
    int m_ask  = md_str(s, "air.address_space");
    int v_as   = md_val(s, (uint32_t)t_int, as_vid);
    int m_szk  = md_str(s, "air.arg_type_size");
    int md_sz  = md_val(s, (uint32_t)t_int, size_vid);
    int m_alk  = md_str(s, "air.arg_type_align_size");
    int md_al  = md_val(s, (uint32_t)t_int, align_vid);
    int m_tk   = md_str(s, "air.arg_type_name");
    int m_u    = md_str(s, "uint");
    int m_ak   = md_str(s, "air.arg_name");
    int m_an   = md_str(s, arg_name);
    int refs[16] = {m_idx, m_buf, m_lk, v_loc, v_one, m_rd, m_ask, v_as,
                    m_szk, md_sz, m_alk, md_al, m_tk, m_u, m_ak, m_an};
    return md_node(s, refs, 16);
}

static void make_buf1(fixture_t *fx, int with_scalar)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = with_scalar ? "item312_buf1_scalar" : "item312_buf1";
    s.air_name = "air.kernel"; s.triple = "air64_v28-apple-macosx26.7.0";
    s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s); (void)t_void;
    int t_ptr = ty_add_ptr(&s, 1);
    int t_int = ty_add_int(&s, 32);
    uint32_t pty[2] = {(uint32_t)t_ptr, (uint32_t)t_int};
    s.fn_ty = ty_add_func(&s, (uint32_t)t_void, with_scalar ? 2 : 1, pty);
    int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
    int vid1 = add_const_int(&s, (uint32_t)t_int, 32, 1);
    int vid4 = add_const_int(&s, (uint32_t)t_int, 32, 4);
    int bnode = add_buffer_arg_meta(&s, t_int, (uint32_t)vid4, (uint32_t)vid4,
                                   (uint32_t)vid0, (uint32_t)vid1, "a");
    int args[2] = {bnode, 0};
    int nargs = 1;
    if (with_scalar) {
        int snode = 0;
        add_scalar_arg_meta(&s, t_int, t_ptr, &snode, (uint32_t)vid1, "count");
        args[1] = snode;
        nargs = 2;
    }
    finish_kernel_meta(&s, t_ptr, args, nargs, -1);
    s.ret_kind = 0;
    emit_spec(&s, fx);
}

static void make_vertex(fixture_t *fx, int with_buffer)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = with_buffer ? "item312_vertex_buf" : "item312_vertex";
    s.air_name = "air.vertex"; s.triple = "air64_v28-apple-macosx26.7.0";
    s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s); (void)t_void;
    int t_ptr = ty_add_ptr(&s, with_buffer ? 1 : 0);
    int t_int = ty_add_int(&s, 32);
    uint32_t pty[1] = {(uint32_t)(with_buffer ? t_ptr : t_int)};
    s.fn_ty = ty_add_func(&s, (uint32_t)t_void, 1, pty);
    int argnode = 0;
    if (with_buffer) {
        int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
        int vid1 = add_const_int(&s, (uint32_t)t_int, 32, 1);
        int vid2 = add_const_int(&s, (uint32_t)t_int, 32, 2);
        int vid8 = add_const_int(&s, (uint32_t)t_int, 32, 8);
        int m_idx = md_val(&s, (uint32_t)t_int, (uint32_t)vid0);
        int m_buf = md_str(&s, "air.buffer");
        int m_lk = md_str(&s, "air.location_index");
        int m_loc = md_val(&s, (uint32_t)t_int, (uint32_t)vid2);
        int m_one = md_val(&s, (uint32_t)t_int, (uint32_t)vid1);
        int m_rd = md_str(&s, "air.read");
        int m_ask = md_str(&s, "air.address_space");
        int m_as = md_val(&s, (uint32_t)t_int, (uint32_t)vid1);
        int m_szk = md_str(&s, "air.arg_type_size");
        int m_sz = md_val(&s, (uint32_t)t_int, (uint32_t)vid8);
        int m_alk = md_str(&s, "air.arg_type_align_size");
        int m_al = md_val(&s, (uint32_t)t_int, (uint32_t)vid8);
        int m_tk = md_str(&s, "air.arg_type_name");
        int m_u = md_str(&s, "uint");
        int m_ak = md_str(&s, "air.arg_name");
        int m_an = md_str(&s, "a");
        int refs[16] = {m_idx, m_buf, m_lk, m_loc, m_one, m_rd, m_ask, m_as,
                        m_szk, m_sz, m_alk, m_al, m_tk, m_u, m_ak, m_an};
        argnode = md_node(&s, refs, 16);
    } else {
        int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
        int vid1 = add_const_int(&s, (uint32_t)t_int, 32, 1);
        int m_idx = md_val(&s, (uint32_t)t_int, (uint32_t)vid0);
        int m_vi = md_str(&s, "air.vertex_input");
        int m_lk = md_str(&s, "air.location_index");
        int m_v0 = md_val(&s, (uint32_t)t_int, (uint32_t)vid0);
        int m_v1 = md_val(&s, (uint32_t)t_int, (uint32_t)vid1);
        int m_tk = md_str(&s, "air.arg_type_name");
        int m_tv = md_str(&s, "float4");
        int m_ak = md_str(&s, "air.arg_name");
        int m_an = md_str(&s, "pos");
        int refs[9] = {m_idx, m_vi, m_lk, m_v0, m_v1, m_tk, m_tv, m_ak, m_an};
        argnode = md_node(&s, refs, 9);
    }
    int inputs = md_node(&s, &argnode, 1);
    /* output descriptor leaf first (for vertex_buf order: arg, out leaf, outputs, inputs) */
    if (with_buffer) {
        int m_tk = md_str(&s, "air.arg_type_name");
        int m_ft = md_str(&s, "float4");
        int m_pos = md_str(&s, "air.position");
        int leaf_refs[3] = {m_tk, m_ft, m_pos};
        int leaf = md_node(&s, leaf_refs, 3);
        int outputs = md_node(&s, &leaf, 1);
        int fn_md = md_val(&s, 1u, 0u);
        int entry_refs[3] = {fn_md, outputs, inputs};
        int entry = md_node(&s, entry_refs, 3);
        md_name(&s, s.air_name); md_named(&s, entry);
    } else {
        /* order matching emitted ids: arg=!0, inputs=!1, out leaf=!2, outputs=!3, entry=!4 */
        int m_tk = md_str(&s, "air.arg_type_name");
        int m_ft = md_str(&s, "float4");
        int m_pos = md_str(&s, "air.position");
        int leaf_refs[3] = {m_tk, m_ft, m_pos};
        int leaf = md_node(&s, leaf_refs, 3);
        int outputs = md_node(&s, &leaf, 1);
        int fn_md = md_val(&s, 1u, 0u);
        int entry_refs[3] = {fn_md, outputs, inputs};
        int entry = md_node(&s, entry_refs, 3);
        md_name(&s, s.air_name); md_named(&s, entry);
    }
    s.ret_kind = 0;
    emit_spec(&s, fx);
}

static void make_fragment(fixture_t *fx, int with_scalar)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = with_scalar ? "item312_fragment" : "item312_fragment0";
    s.air_name = "air.fragment"; s.triple = "air64_v28-apple-macosx26.7.0";
    s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s); (void)t_void;
    int t_ptr = ty_add_ptr(&s, 0);
    int t_int = ty_add_int(&s, 32);
    uint32_t pty[1] = {(uint32_t)t_int};
    s.fn_ty = ty_add_func(&s, (uint32_t)t_void, with_scalar ? 1 : 0, pty);
    int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
    int argnode = 0;
    if (with_scalar) {
        add_scalar_arg_meta(&s, t_int, t_ptr, &argnode, (uint32_t)vid0, "cidx");
        int inputs = md_node(&s, &argnode, 1);
        int m_rt = md_str(&s, "air.render_target");
        int m_v0 = md_val(&s, (uint32_t)t_int, (uint32_t)vid0);
        int m_tk = md_str(&s, "air.arg_type_name");
        int m_ft = md_str(&s, "float4");
        int leaf_refs[4] = {m_rt, m_v0, m_tk, m_ft};
        int leaf = md_node(&s, leaf_refs, 4);
        int outputs = md_node(&s, &leaf, 1);
        int fn_md = md_val(&s, 1u, 0u);
        int entry_refs[3] = {fn_md, outputs, inputs};
        int entry = md_node(&s, entry_refs, 3);
        md_name(&s, s.air_name); md_named(&s, entry);
    } else {
        int inputs = md_node(&s, NULL, 0);
        int m_rt = md_str(&s, "air.render_target");
        int m_v0 = md_val(&s, (uint32_t)t_int, (uint32_t)vid0);
        int m_tk = md_str(&s, "air.arg_type_name");
        int m_ft = md_str(&s, "float4");
        int leaf_refs[4] = {m_rt, m_v0, m_tk, m_ft};
        int leaf = md_node(&s, leaf_refs, 4);
        int outputs = md_node(&s, &leaf, 1);
        int fn_md = md_val(&s, 1u, 0u);
        int entry_refs[3] = {fn_md, outputs, inputs};
        int entry = md_node(&s, entry_refs, 3);
        md_name(&s, s.air_name); md_named(&s, entry);
    }
    s.ret_kind = 0;
    emit_spec(&s, fx);
}

/* i24 return/parameter with i32 metadata index: emitted text is accepted by the
 * current frontend, which silently drops the unsupported LLVM types. */
static void make_i24_indexed(fixture_t *fx)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = "item312_i24idx"; s.air_name = "air.kernel";
    s.triple = "air64_v28-apple-macosx26.7.0"; s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s); (void)t_void;
    int t_ptr = ty_add_ptr(&s, 0);
    int t_i32 = ty_add_int(&s, 32);
    int t_i24 = ty_add_int(&s, 24);
    uint32_t pty[1] = {(uint32_t)t_i24};
    s.fn_ty = ty_add_func(&s, (uint32_t)t_i24, 1, pty);
    int vid0 = add_const_int(&s, (uint32_t)t_i32, 32, 0);
    int argnode = 0;
    add_scalar_arg_meta(&s, t_i32, t_ptr, &argnode, (uint32_t)vid0, "a");
    finish_kernel_meta(&s, t_ptr, &argnode, 1, -1);
    s.ret_kind = 1; s.ret_ty = (uint32_t)t_i24; s.ret_bits = 24; s.ret_val = 5;
    emit_spec(&s, fx);
}

/* i24 return/parameter AND i24 metadata index: rejected before argument parse. */
static void make_i24_plain(fixture_t *fx)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = "item312_i24_kernel"; s.air_name = "air.kernel";
    s.triple = "air64_v28-apple-macosx26.7.0"; s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s); (void)t_void;
    int t_ptr = ty_add_ptr(&s, 0);
    int t_i24 = ty_add_int(&s, 24);
    uint32_t pty[1] = {(uint32_t)t_i24};
    s.fn_ty = ty_add_func(&s, (uint32_t)t_i24, 1, pty);
    int vid0 = add_const_int(&s, (uint32_t)t_i24, 24, 0);
    int argnode = 0;
    add_scalar_arg_meta(&s, t_i24, t_ptr, &argnode, (uint32_t)vid0, "count");
    finish_kernel_meta(&s, t_ptr, &argnode, 1, -1);
    s.ret_kind = 1; s.ret_ty = (uint32_t)t_i24; s.ret_bits = 24; s.ret_val = 5;
    emit_spec(&s, fx);
}

static void make_badname(fixture_t *fx, const char *name)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.air_name = "air.kernel";
    s.triple = "air64_v28-apple-macosx26.7.0"; s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s); (void)t_void;
    int t_ptr = ty_add_ptr(&s, 0);
    int t_int = ty_add_int(&s, 32);
    uint32_t pty[1] = {(uint32_t)t_int};
    s.fn_ty = ty_add_func(&s, (uint32_t)t_int, 1, pty);
    int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
    int argnode = 0;
    add_scalar_arg_meta(&s, t_int, t_ptr, &argnode, (uint32_t)vid0, "a");
    finish_kernel_meta(&s, t_ptr, &argnode, 1, -1);
    s.ret_kind = 1; s.ret_ty = (uint32_t)t_int; s.ret_bits = 32; s.ret_val = 1337;
    emit_spec(&s, fx);
}

/* ---- decode / consumer helpers ---- */
static int decode_ok(const fixture_t *fx, nvmtl_air_sem_module_t *mod, char *text, size_t text_cap,
                     size_t *text_len, nvmtl_air_decode_error_t *err)
{
    nvmtl_air_decode_info_t info;
    memset(&info, 0, sizeof info);
    memset(mod, 0, sizeof *mod);
    int rc = nvmtl_air_decode_semantic(fx->data, fx->size, &info, mod, err);
    if (rc != NVMTL_AIR_DECODE_OK) {
        fprintf(stderr, "FAIL decode %d (%s) block=%u rec=%u\n", rc,
                nvmtl_air_decode_status_str(rc), err ? err->block_id : 0,
                err ? err->record_code : 0);
        g_failures++;
        return 0;
    }
    if (text) {
        size_t len = 0;
        rc = nvmtl_air_decode_to_text(mod, text, text_cap, &len, err);
        if (rc != NVMTL_AIR_DECODE_OK) {
            fprintf(stderr, "FAIL to_text %d (%s)\n", rc, nvmtl_air_decode_status_str(rc));
            g_failures++;
            return 0;
        }
        if (text_len) *text_len = len;
    }
    return 1;
}

static void test_decode_negative(void)
{
    fixture_t fx;
    nvmtl_air_sem_module_t mod; nvmtl_air_decode_info_t info; nvmtl_air_decode_error_t err;
    char text[NVMTL_AIR_SEM_MAX_TEXT];

    /* bad raw magic */
    uint8_t badmagic[4] = {0, 0, 0, 0};
    memset(&info, 0, sizeof info); memset(&mod, 0, sizeof mod); memset(&err, 0, sizeof err);
    CHECK_EQ(nvmtl_air_decode_semantic(badmagic, sizeof badmagic, &info, &mod, &err),
             NVMTL_AIR_DECODE_ERR_BAD_MAGIC);
    CHECK_EQ(nvmtl_air_decode_status_str(err.status) != NULL, 1);

    /* version 1 */
    {
        spec_t s; memset(&s, 0, sizeof s);
        s.name = "neg_version"; s.air_name = "air.kernel"; s.triple = "air64_v28-apple-macosx26.7.0";
        s.version = 1; s.declare_blocks = 1;
        int t_void = ty_add_void(&s); (void)t_void; int t_ptr = ty_add_ptr(&s, 0); int t_int = ty_add_int(&s, 32);
        uint32_t pty[1] = {(uint32_t)t_int}; s.fn_ty = ty_add_func(&s, (uint32_t)t_int, 1, pty);
        int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
        int an = 0; add_scalar_arg_meta(&s, t_int, t_ptr, &an, (uint32_t)vid0, "count");
        finish_kernel_meta(&s, t_ptr, &an, 1, -1);
        s.ret_kind = 1; s.ret_ty = (uint32_t)t_int; s.ret_bits = 32; s.ret_val = 7;
        emit_spec(&s, &fx);
    }
    memset(&err, 0, sizeof err);
    CHECK_EQ(nvmtl_air_decode_semantic(fx.data, fx.size, &info, &mod, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_VERSION);

    /* omitted version */
    {
        spec_t s; memset(&s, 0, sizeof s);
        s.name = "neg_noversion"; s.air_name = "air.kernel"; s.triple = "air64_v28-apple-macosx26.7.0";
        s.version = 0; s.declare_blocks = 1;
        int t_void = ty_add_void(&s); (void)t_void; int t_ptr = ty_add_ptr(&s, 0); int t_int = ty_add_int(&s, 32);
        uint32_t pty[1] = {(uint32_t)t_int}; s.fn_ty = ty_add_func(&s, (uint32_t)t_int, 1, pty);
        int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
        int an = 0; add_scalar_arg_meta(&s, t_int, t_ptr, &an, (uint32_t)vid0, "count");
        finish_kernel_meta(&s, t_ptr, &an, 1, -1);
        s.ret_kind = 1; s.ret_ty = (uint32_t)t_int; s.ret_bits = 32; s.ret_val = 7;
        emit_spec(&s, &fx);
    }
    memset(&err, 0, sizeof err);
    CHECK_EQ(nvmtl_air_decode_semantic(fx.data, fx.size, &info, &mod, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_VERSION);

    /* unsupported call instruction (code 34) */
    {
        spec_t s; memset(&s, 0, sizeof s);
        s.name = "neg_call"; s.air_name = "air.kernel"; s.triple = "air64_v28-apple-macosx26.7.0";
        s.version = 2; s.declare_blocks = 1; s.unsupported_func_code = 34;
        int t_void = ty_add_void(&s); (void)t_void; int t_ptr = ty_add_ptr(&s, 0); int t_int = ty_add_int(&s, 32);
        uint32_t pty[1] = {(uint32_t)t_int}; s.fn_ty = ty_add_func(&s, (uint32_t)t_int, 1, pty);
        int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
        int an = 0; add_scalar_arg_meta(&s, t_int, t_ptr, &an, (uint32_t)vid0, "count");
        finish_kernel_meta(&s, t_ptr, &an, 1, -1);
        s.ret_kind = 1; s.ret_ty = (uint32_t)t_int; s.ret_bits = 32; s.ret_val = 7;
        emit_spec(&s, &fx);
    }
    memset(&err, 0, sizeof err);
    CHECK_EQ(nvmtl_air_decode_semantic(fx.data, fx.size, &info, &mod, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);

    /* multiple basic blocks (DECLAREBLOCKS 2) */
    {
        spec_t s; memset(&s, 0, sizeof s);
        s.name = "neg_blocks"; s.air_name = "air.kernel"; s.triple = "air64_v28-apple-macosx26.7.0";
        s.version = 2; s.declare_blocks = 2;
        int t_void = ty_add_void(&s); (void)t_void; int t_ptr = ty_add_ptr(&s, 0); int t_int = ty_add_int(&s, 32);
        uint32_t pty[1] = {(uint32_t)t_int}; s.fn_ty = ty_add_func(&s, (uint32_t)t_int, 1, pty);
        int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
        int an = 0; add_scalar_arg_meta(&s, t_int, t_ptr, &an, (uint32_t)vid0, "count");
        finish_kernel_meta(&s, t_ptr, &an, 1, -1);
        s.ret_kind = 1; s.ret_ty = (uint32_t)t_int; s.ret_bits = 32; s.ret_val = 7;
        emit_spec(&s, &fx);
    }
    memset(&err, 0, sizeof err);
    CHECK_EQ(nvmtl_air_decode_semantic(fx.data, fx.size, &info, &mod, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);

    /* matrix unroll metadata marker */
    {
        spec_t s; memset(&s, 0, sizeof s);
        s.name = "neg_matrix"; s.air_name = "air.kernel"; s.triple = "air64_v28-apple-macosx26.7.0";
        s.version = 2; s.declare_blocks = 1;
        int t_void = ty_add_void(&s); (void)t_void; int t_ptr = ty_add_ptr(&s, 0); int t_int = ty_add_int(&s, 32);
        uint32_t pty[1] = {(uint32_t)t_int}; s.fn_ty = ty_add_func(&s, (uint32_t)t_void, 1, pty);
        int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
        int an = 0; add_scalar_arg_meta(&s, t_int, t_ptr, &an, (uint32_t)vid0, "count");
        md_str(&s, "air.simdgroup_matrix_8x8");
        finish_kernel_meta(&s, t_ptr, &an, 1, -1);
        s.ret_kind = 0;
        emit_spec(&s, &fx);
    }
    memset(&err, 0, sizeof err);
    CHECK_EQ(nvmtl_air_decode_semantic(fx.data, fx.size, &info, &mod, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);

    /* unknown metadata record code 99 */
    {
        spec_t s; memset(&s, 0, sizeof s);
        s.name = "neg_mdrec"; s.air_name = "air.kernel"; s.triple = "air64_v28-apple-macosx26.7.0";
        s.version = 2; s.declare_blocks = 1; s.extra_md_code = 99;
        int t_void = ty_add_void(&s); (void)t_void; int t_ptr = ty_add_ptr(&s, 0); int t_int = ty_add_int(&s, 32);
        uint32_t pty[1] = {(uint32_t)t_int}; s.fn_ty = ty_add_func(&s, (uint32_t)t_void, 1, pty);
        int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
        int an = 0; add_scalar_arg_meta(&s, t_int, t_ptr, &an, (uint32_t)vid0, "count");
        finish_kernel_meta(&s, t_ptr, &an, 1, -1);
        s.ret_kind = 0;
        emit_spec(&s, &fx);
    }
    memset(&err, 0, sizeof err);
    CHECK_EQ(nvmtl_air_decode_semantic(fx.data, fx.size, &info, &mod, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD);

    /* legacy typed pointer type record code 8 */
    {
        spec_t s; memset(&s, 0, sizeof s);
        s.name = "neg_legacy_ptr"; s.air_name = "air.kernel"; s.triple = "air64_v28-apple-macosx26.7.0";
        s.version = 2; s.declare_blocks = 1; s.unsupported_type_code = 8;
        int t_void = ty_add_void(&s); (void)t_void; int t_ptr = ty_add_ptr(&s, 0); int t_int = ty_add_int(&s, 32);
        uint32_t pty[1] = {(uint32_t)t_int}; s.fn_ty = ty_add_func(&s, (uint32_t)t_void, 1, pty);
        int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
        int an = 0; add_scalar_arg_meta(&s, t_int, t_ptr, &an, (uint32_t)vid0, "count");
        finish_kernel_meta(&s, t_ptr, &an, 1, -1);
        s.ret_kind = 0;
        emit_spec(&s, &fx);
    }
    memset(&err, 0, sizeof err);
    CHECK_EQ(nvmtl_air_decode_semantic(fx.data, fx.size, &info, &mod, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);

    /* i128 integer type */
    {
        fixture_t fi128;
        make_base_variant(&fi128, "neg_i128", 0, 1, 7, 128, 0);
        memset(&err, 0, sizeof err);
        CHECK_EQ(nvmtl_air_decode_semantic(fi128.data, fi128.size, &info, &mod, &err),
                 NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    }

    /* metadata value out of range -> invalid reference */
    {
        spec_t s; memset(&s, 0, sizeof s);
        s.name = "neg_mdref"; s.air_name = "air.kernel"; s.triple = "air64_v28-apple-macosx26.7.0";
        s.version = 2; s.declare_blocks = 1;
        int t_void = ty_add_void(&s); (void)t_void; int t_ptr = ty_add_ptr(&s, 0); int t_int = ty_add_int(&s, 32);
        uint32_t pty[1] = {(uint32_t)t_int}; s.fn_ty = ty_add_func(&s, (uint32_t)t_int, 1, pty);
        add_const_int(&s, (uint32_t)t_int, 32, 0);
        int badval = md_val(&s, (uint32_t)t_ptr, 99u);
        int m_fn = md_val(&s, 1u, 0u);
        int m_tk = md_str(&s, "air.arg_type_name");
        int m_tv = md_str(&s, "uint");
        int refs_arg[3] = {badval, m_tk, m_tv};
        int an = md_node(&s, refs_arg, 3);
        int inputs = md_node(&s, &an, 1);
        int outputs = md_node(&s, NULL, 0);
        int erefs[3] = {m_fn, outputs, inputs};
        int entry = md_node(&s, erefs, 3);
        md_name(&s, s.air_name); md_named(&s, entry);
        s.ret_kind = 1; s.ret_ty = (uint32_t)t_int; s.ret_bits = 32; s.ret_val = 7;
        emit_spec(&s, &fx);
    }
    memset(&err, 0, sizeof err);
    CHECK_EQ(nvmtl_air_decode_semantic(fx.data, fx.size, &info, &mod, &err),
             NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);

    /* omitted RET -> malformed */
    {
        spec_t s; memset(&s, 0, sizeof s);
        s.name = "neg_noret"; s.air_name = "air.kernel"; s.triple = "air64_v28-apple-macosx26.7.0";
        s.version = 2; s.declare_blocks = 1; s.omit_ret = 1;
        int t_void = ty_add_void(&s); (void)t_void; int t_ptr = ty_add_ptr(&s, 0); int t_int = ty_add_int(&s, 32);
        uint32_t pty[1] = {(uint32_t)t_int}; s.fn_ty = ty_add_func(&s, (uint32_t)t_void, 1, pty);
        int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
        int an = 0; add_scalar_arg_meta(&s, t_int, t_ptr, &an, (uint32_t)vid0, "count");
        finish_kernel_meta(&s, t_ptr, &an, 1, -1);
        emit_spec(&s, &fx);
    }
    memset(&err, 0, sizeof err);
    CHECK_EQ(nvmtl_air_decode_semantic(fx.data, fx.size, &info, &mod, &err),
             NVMTL_AIR_DECODE_ERR_MALFORMED);

    /* truncated base */
    {
        fixture_t base;
        make_base_variant(&base, "item312_trunc", 0, 1, 7, 32, 0);
        memset(&err, 0, sizeof err);
        CHECK_EQ(nvmtl_air_decode_semantic(base.data, 3u, &info, &mod, &err),
                 NVMTL_AIR_DECODE_ERR_TRUNCATED);
    }

    /* to_text refusal on tiny output buffer and NULL args */
    {
        fixture_t base; nvmtl_air_sem_module_t m; nvmtl_air_decode_error_t e;
        make_base_variant(&base, "item312_textcap", 0, 1, 7, 32, 0);
        CHECK(decode_ok(&base, &m, NULL, 0, NULL, &e));
        char tiny[8]; memset(tiny, 0x5a, sizeof tiny);
        CHECK_EQ(nvmtl_air_decode_to_text(&m, tiny, sizeof tiny, NULL, &e),
                 NVMTL_AIR_DECODE_ERR_OVERSIZE);
        CHECK_EQ(tiny[0], 0);
        CHECK_EQ(nvmtl_air_decode_to_text(NULL, text, sizeof text, NULL, &e),
                 NVMTL_AIR_DECODE_ERR_ARG);
        CHECK_EQ(nvmtl_air_decode_to_text(&m, NULL, 0, NULL, &e),
                 NVMTL_AIR_DECODE_ERR_ARG);
    }
}

/* ---- metadata-consumer tests (no Mesa) ---- */
static void test_metadata_consumers(void)
{
    fixture_t fx;
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t len = 0;
    char name[NVMTL_ISA_ENTRY_NAME_MAX];

    /* base compute: entry name resolves for CS only; graphics consumers reject compute text */
    make_base_variant(&fx, "item312_base_kernel", 0, 1, 1337, 32, 0);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_EQ(mod.air_stage, NVMTL_AIR_SEM_STAGE_KERNEL);
    CHECK_STR(mod.air_entry_name, "air.kernel");
    CHECK_STR(mod.functions[0].name, "item312_base_kernel");
    CHECK_EQ(mod.functions[0].param_count, 1u);
    CHECK_EQ(mod.functions[0].return_void, 0);
    CHECK_EQ(mod.functions[0].return_signed, 1337);
    CHECK_EQ(mod.functions[0].return_const_index, 1u);
    CHECK_EQ(len, strlen(text));
    CHECK_STR(text,
        "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
        "\n"
        "define i32 @item312_base_kernel(i32 %0) {\n"
        "entry:\n"
        "  ret i32 1337\n"
        "}\n"
        "\n"
        "!air.kernel = !{!3}\n"
        "!0 = !{i32 0, !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"count\"}\n"
        "!1 = !{!0}\n"
        "!2 = !{}\n"
        "!3 = !{ptr @item312_base_kernel, !2, !1}\n");
    name[0] = 0;
    CHECK_EQ(nvmtl_air_nir_cache_entry_name(text, len, NVMTL_ISA_STAGE_CS, name), 1);
    CHECK_STR(name, "item312_base_kernel");
    name[0] = 0;
    CHECK_EQ(nvmtl_air_nir_cache_entry_name(text, len, NVMTL_ISA_STAGE_VS, name), 0);
    CHECK_STR(name, "air.nir.entry");
    CHECK_EQ(nvmtl_air_nir_graphics_arg_list_present(text, NULLARC_AIR_NIR_STAGE_VERTEX), 0);
    nvmtl_air_nir_gfx_binding_map bm; char berr[160]; berr[0] = 0;
    CHECK_EQ(nvmtl_air_nir_parse_graphics_bindings(text, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                   0u, 0u, 0u, &bm, berr, sizeof berr), 0);
    CHECK_HAS(berr, "graphics AIR metadata for the shader stage is missing");
    uint32_t tm = 1, sm = 1; char terr[160]; terr[0] = 0;
    CHECK_EQ(nvmtl_air_nir_parse_graphics_texture_usage(text, NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                                        &tm, &sm, terr, sizeof terr), 0);
    nvmtl_g2_vin_type vins[32];
    CHECK_EQ(nvmtl_g2_vin_parse_air_inputs(text, vins), 0u);

    /* vertex with air.vertex_input metadata: VIN + graphics metadata consumers accept */
    make_vertex(&fx, 0);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_EQ(mod.air_stage, NVMTL_AIR_SEM_STAGE_VERTEX);
    CHECK_STR(mod.functions[0].name, "item312_vertex");
    CHECK_STR(text,
        "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
        "\n"
        "define void @item312_vertex(i32 %0) {\n"
        "entry:\n"
        "  ret void\n"
        "}\n"
        "\n"
        "!air.vertex = !{!4}\n"
        "!0 = !{i32 0, !\"air.vertex_input\", !\"air.location_index\", i32 0, i32 1, "
             "!\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"pos\"}\n"
        "!1 = !{!0}\n"
        "!2 = !{!\"air.arg_type_name\", !\"float4\", !\"air.position\"}\n"
        "!3 = !{!2}\n"
        "!4 = !{ptr @item312_vertex, !3, !1}\n");
    name[0] = 0;
    CHECK_EQ(nvmtl_air_nir_cache_entry_name(text, len, NVMTL_ISA_STAGE_VS, name), 1);
    CHECK_STR(name, "item312_vertex");
    name[0] = 0;
    CHECK_EQ(nvmtl_air_nir_cache_entry_name(text, len, NVMTL_ISA_STAGE_CS, name), 0);
    CHECK_EQ(nvmtl_air_nir_graphics_arg_list_present(text, NULLARC_AIR_NIR_STAGE_VERTEX), 1);
    CHECK_EQ(nvmtl_air_nir_graphics_arg_list_present(text, NULLARC_AIR_NIR_STAGE_FRAGMENT), 0);
    memset(&bm, 0, sizeof bm); berr[0] = 0;
    CHECK_EQ(nvmtl_air_nir_parse_graphics_bindings(text, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                   0u, 0u, 0u, &bm, berr, sizeof berr), 1);
    CHECK_STR(berr, "");
    CHECK_EQ(bm.has_buffer_bindings, 1u);
    CHECK_EQ(bm.n_buffers, 0u);
    CHECK_EQ(bm.has_tex_slots, 1u);
    CHECK_EQ(bm.n_tex_slots, 0u);
    nvmtl_air_nir_gfx_buffer_usage bu; char uerr[160]; uerr[0] = 0;
    CHECK_EQ(nvmtl_air_nir_parse_graphics_buffer_usage(text, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                       &bu, uerr, sizeof uerr), 1);
    CHECK_EQ(bu.has_buffer_bindings, 1u);
    CHECK_EQ(bu.n_buffers, 0u);
    CHECK_EQ(bu.buffer_unused_mask, 0u);
    tm = 1; sm = 1; terr[0] = 0;
    CHECK_EQ(nvmtl_air_nir_parse_graphics_texture_usage(text, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                        &tm, &sm, terr, sizeof terr), 1);
    CHECK_EQ(tm, 0u);
    CHECK_EQ(sm, 0u);
    memset(vins, 0, sizeof vins);
    CHECK_EQ(nvmtl_g2_vin_parse_air_inputs(text, vins), 1u);
    CHECK_EQ(vins[0].present, 1u);
    CHECK_EQ(vins[0].valid, 1u);
    CHECK_EQ(vins[0].comps, 4u);
    CHECK_EQ(vins[0].bits, 32u);
    CHECK_EQ(vins[0].kind, NVMTL_G2_VIN_KIND_FLOAT);

    /* vertex with air.buffer metadata: graphics binding map resolves location 2 */
    make_vertex(&fx, 1);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_STR(mod.functions[0].name, "item312_vertex_buf");
    CHECK_HAS(text, "define void @item312_vertex_buf(ptr addrspace(1) %0)");
    CHECK_HAS(text, "!\"air.location_index\", i32 2, i32 1");
    name[0] = 0;
    CHECK_EQ(nvmtl_air_nir_cache_entry_name(text, len, NVMTL_ISA_STAGE_VS, name), 1);
    CHECK_STR(name, "item312_vertex_buf");
    CHECK_EQ(nvmtl_air_nir_graphics_arg_list_present(text, NULLARC_AIR_NIR_STAGE_VERTEX), 1);
    memset(&bm, 0, sizeof bm); berr[0] = 0;
    CHECK_EQ(nvmtl_air_nir_parse_graphics_bindings(text, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                   1u, 0u, 0u, &bm, berr, sizeof berr), 1);
    CHECK_EQ(bm.n_buffers, 1u);
    CHECK_EQ(bm.buffer_binding[0], 2u);
    CHECK_EQ(bm.buffer_unused_mask, 0u);
    CHECK_EQ(bm.has_tex_slots, 1u);
    CHECK_EQ(bm.n_tex_slots, 0u);
    /* declared count disagreement fails closed */
    berr[0] = 0;
    CHECK_EQ(nvmtl_air_nir_parse_graphics_bindings(text, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                   0u, 0u, 0u, &bm, berr, sizeof berr), 0);
    CHECK_HAS(berr, "disagrees with the compiled layout counts");
    uerr[0] = 0;
    CHECK_EQ(nvmtl_air_nir_parse_graphics_buffer_usage(text, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                       &bu, uerr, sizeof uerr), 1);
    CHECK_EQ(bu.n_buffers, 1u);
    CHECK_EQ(bu.buffer_binding[0], 2u);
    CHECK_EQ(nvmtl_g2_vin_parse_air_inputs(text, vins), 0u);

    /* fragment stage metadata: PS entry resolves, argument list presence distinguishes empty list */
    make_fragment(&fx, 1);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_STR(mod.functions[0].name, "item312_fragment");
    CHECK_HAS(text, "!air.fragment = !{!4}");
    CHECK_HAS(text, "!2 = !{!\"air.render_target\", i32 0, !\"air.arg_type_name\", !\"float4\"}");
    name[0] = 0;
    CHECK_EQ(nvmtl_air_nir_cache_entry_name(text, len, NVMTL_ISA_STAGE_PS, name), 1);
    CHECK_STR(name, "item312_fragment");
    CHECK_EQ(nvmtl_air_nir_graphics_arg_list_present(text, NULLARC_AIR_NIR_STAGE_FRAGMENT), 1);
    memset(&bm, 0, sizeof bm); berr[0] = 0;
    CHECK_EQ(nvmtl_air_nir_parse_graphics_bindings(text, NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                                   0u, 0u, 0u, &bm, berr, sizeof berr), 1);
    CHECK_EQ(bm.n_buffers, 0u);
    make_fragment(&fx, 0);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_STR(mod.functions[0].name, "item312_fragment0");
    CHECK_STR(text,
        "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
        "\n"
        "define void @item312_fragment0() {\n"
        "entry:\n"
        "  ret void\n"
        "}\n"
        "\n"
        "!air.fragment = !{!3}\n"
        "!0 = !{}\n"
        "!1 = !{!\"air.render_target\", i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
        "!2 = !{!1}\n"
        "!3 = !{ptr @item312_fragment0, !2, !0}\n");
    /* The real presence check is strict; the bindings parser tolerates an empty arg list. */
    CHECK_EQ(nvmtl_air_nir_graphics_arg_list_present(text, NULLARC_AIR_NIR_STAGE_FRAGMENT), 0);
    memset(&bm, 0, sizeof bm); berr[0] = 0;
    CHECK_EQ(nvmtl_air_nir_parse_graphics_bindings(text, NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                                   0u, 0u, 0u, &bm, berr, sizeof berr), 1);
    CHECK_EQ(bm.n_buffers, 0u);

    /* decoded return / argument fields for void, param-return, internal and 2-scalar fixtures */
    make_base_variant(&fx, "item312_void_kernel", 0, 0, 0, 32, 0);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_EQ(mod.functions[0].return_void, 1);
    CHECK_EQ(mod.functions[0].return_value_id, NVMTL_AIR_SEM_NO_INDEX);
    CHECK_HAS(text, "define void @item312_void_kernel(i32 %0) {\nentry:\n  ret void\n}\n");
    make_base_variant(&fx, "item312_retparam_kernel", 0, 2, 0, 32, 0);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_EQ(mod.functions[0].return_void, 0);
    CHECK_EQ(mod.functions[0].return_value_id, 2u);
    CHECK_EQ(mod.functions[0].return_const_index, NVMTL_AIR_SEM_NO_INDEX);
    CHECK_HAS(text, "define i32 @item312_retparam_kernel(i32 %0) {\nentry:\n  ret i32 %0\n}\n");
    make_internal(&fx);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_EQ(mod.functions[0].linkage, NVMTL_AIR_SEM_LINK_INTERNAL);
    CHECK_HAS(text, "target datalayout = \"e-p:64:64:64-i32:32:32\"\n");
    CHECK_HAS(text, "define internal i32 @item312_internal_kernel(i32 %0) {\nentry:\n  ret i32 1337\n}\n");

    make_scalar2(&fx);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_EQ(mod.functions[0].param_count, 2u);
    CHECK_STR(text,
        "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
        "\n"
        "define void @item312_scalar2(i32 %0, i32 %1) {\n"
        "entry:\n"
        "  ret void\n"
        "}\n"
        "\n"
        "!air.kernel = !{!4}\n"
        "!0 = !{i32 0, !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"a\"}\n"
        "!1 = !{i32 1, !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"b\"}\n"
        "!2 = !{!0, !1}\n"
        "!3 = !{}\n"
        "!4 = !{ptr @item312_scalar2, !3, !2}\n");
    name[0] = 0;
    CHECK_EQ(nvmtl_air_nir_cache_entry_name(text, len, NVMTL_ISA_STAGE_CS, name), 1);
    CHECK_STR(name, "item312_scalar2");

    /* buffer metadata canonical text */
    make_buf1(&fx, 0);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_STR(mod.functions[0].name, "item312_buf1");
    CHECK_STR(text,
        "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
        "\n"
        "define void @item312_buf1(ptr addrspace(1) %0) {\n"
        "entry:\n"
        "  ret void\n"
        "}\n"
        "\n"
        "!air.kernel = !{!3}\n"
        "!0 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, "
             "!\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 4, "
             "!\"air.arg_type_align_size\", i32 4, !\"air.arg_type_name\", !\"uint\", "
             "!\"air.arg_name\", !\"a\"}\n"
        "!1 = !{!0}\n"
        "!2 = !{}\n"
        "!3 = !{ptr @item312_buf1, !2, !1}\n");

    /* i24 metadata-index behavior differs by which side carries i24 */
    make_i24_plain(&fx);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_HAS(text, "define i24 @item312_i24_kernel(i24 %0)");
    CHECK_HAS(text, "!0 = !{i24 0, !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"count\"}");
    make_i24_indexed(&fx);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_HAS(text, "define i24 @item312_i24idx(i24 %0)");
    CHECK_HAS(text, "!0 = !{i32 0, !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"a\"}");
    name[0] = 0;
    CHECK_EQ(nvmtl_air_nir_cache_entry_name(text, len, NVMTL_ISA_STAGE_CS, name), 1);
    CHECK_STR(name, "item312_i24idx");

    /* unquoted punctuation in names: actual cache consumer truncates at ',' */
    make_badname(&fx, "item312,bad");
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_STR(mod.functions[0].name, "item312,bad");
    CHECK_HAS(text, "define i32 @item312,bad(i32 %0)");
    name[0] = 0;
    CHECK_EQ(nvmtl_air_nir_cache_entry_name(text, len, NVMTL_ISA_STAGE_CS, name), 1);
    CHECK_STR(name, "item312");
    CHECK(strcmp(name, mod.functions[0].name) != 0);
    make_badname(&fx, "item312(bad");
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_STR(mod.functions[0].name, "item312(bad");
    CHECK_HAS(text, "define i32 @item312(bad(i32 %0)");
    name[0] = 0;
    CHECK_EQ(nvmtl_air_nir_cache_entry_name(text, len, NVMTL_ISA_STAGE_CS, name), 1);
    CHECK_STR(name, "item312");
}

/* ---- actual loader + frontend compile tests (require built dylib) ---- */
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

static int compile_compute(const char *text, nvmtl_air_nir_compiled *out,
                           char *err, size_t err_len)
{
    nvmtl_air_nir_opts opts;
    memset(&opts, 0, sizeof opts);
    opts.stage = 1u; opts.wave_size = 32u;
    opts.tg[0] = 64u; opts.tg[1] = 1u; opts.tg[2] = 1u;
    opts.flags = 0u;
    memset(out, 0, sizeof *out);
    if (err && err_len) err[0] = 0;
    return nvmtl_air_nir_compile(text, &opts, out, err, err_len);
}

static int compile_graphics(const char *text, uint32_t stage,
                            nullarc_air_nir_graphics_result_t *out,
                            char *err, size_t err_len)
{
    nvmtl_air_nir_graphics_opts opts;
    memset(&opts, 0, sizeof opts);
    opts.stage = stage; opts.wave_size = 32u;
    memset(out, 0, sizeof *out);
    if (err && err_len) err[0] = 0;
    return nvmtl_air_nir_compile_graphics(text, &opts, out, err, err_len);
}

static void check_isa_trivial(const uint8_t *isa, size_t bytes)
{
    CHECK(isa != NULL);
    CHECK(bytes >= 4u);
    CHECK_EQ(bytes % 4u, 0u);
    if (isa && bytes >= 4u) {
        uint32_t last = 0;
        memcpy(&last, isa + bytes - 4u, 4u);
        CHECK_EQ(last, 0xBFB00000u);
    }
}

static void test_frontend_compile(const char *dylib_path)
{
    fixture_t fx;
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t len = 0;
    nvmtl_air_nir_compiled comp;
    char cerr[512];
    nvmtl_air_nir_telemetry tel;

    if (!dylib_path || !dylib_path[0]) {
        printf("test_item312_air_frontend_integration: SKIP frontend compile checks "
               "(no built libnullarc_air_nir.dylib passed; metadata checks still ran)\n");
        return;
    }
    set_frontend_env(dylib_path);

    /* base scalar i32-const return */
    nvmtl_air_nir_telemetry_reset();
    make_base_variant(&fx, "item312_base_kernel", 0, 1, 1337, 32, 0);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_EQ(compile_compute(text, &comp, cerr, sizeof cerr), NVMTL_AIR_NIR_OK);
    CHECK_STR(cerr, "");
    check_isa_trivial(comp.isa, comp.isa_bytes);
    CHECK_EQ(comp.wave_size, 32u);
    CHECK_EQ(comp.arg_abi, NULLARC_AIR_NIR_LAYOUT_DIRECT);
    CHECK_EQ(comp.user_sgpr_count, 1u);
    CHECK_EQ(comp.n_buffers, 0u);
    CHECK_EQ(comp.n_scalars, 1u);
    CHECK_EQ(comp.n_arg_slots, 1u);
    CHECK_EQ(comp.layout_valid, 1u);
    CHECK_EQ(comp.scalar_binding[0], 0u);
    CHECK_EQ(comp.scalar_bytes[0], 4u);
    CHECK_EQ(comp.arg_slots[0].kind, NULLARC_AIR_NIR_SLOT_SCALAR);
    CHECK_EQ(comp.arg_slots[0].index, 0u);
    CHECK_EQ(comp.arg_slots[0].offset, 0u);
    CHECK_EQ(comp.arg_slots[0].size, 1u);
    {
        nvmtl_air_nir_layout lay; char lerr[160]; lerr[0] = 0;
        CHECK_EQ(nvmtl_air_nir_get_layout(&comp, &lay, lerr, sizeof lerr), NVMTL_AIR_NIR_OK);
        CHECK_STR(lerr, "");
        CHECK_EQ(lay.n_buffers, 0u);
        CHECK_EQ(lay.n_scalars, 1u);
        CHECK_EQ(lay.user_sgpr_count, 1u);
        CHECK_EQ(lay.scalar_binding[0], 0u);
    }
    nvmtl_air_nir_telemetry_get(&tel);
    CHECK_EQ(tel.attempts, 1u);
    CHECK_EQ(tel.hits, 1u);
    CHECK_EQ(tel.fallbacks, 0u);
    CHECK_EQ(tel.compile_failures, 0u);
    CHECK_EQ(tel.dlopen_ok, 1u);
    nvmtl_air_nir_compiled_free(&comp);

    /* void, param-return and internal-linkage variants all compile with the same scalar layout */
    static const struct { int kind; int64_t val; } variants[3] = {
        {0, 0}, {2, 0}, {1, 1337}
    };
    static const char *vnames[3] = {
        "item312_void_kernel", "item312_retparam_kernel", "item312_base_kernel"
    };
    for (int i = 0; i < 3; i++) {
        memset(&fx, 0, sizeof fx);
        if (i == 2) {
            make_internal(&fx);
            CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
        } else {
            make_base_variant(&fx, vnames[i], 0, variants[i].kind, variants[i].val, 32, 0);
            CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
        }
        CHECK_EQ(compile_compute(text, &comp, cerr, sizeof cerr), NVMTL_AIR_NIR_OK);
        CHECK_STR(cerr, "");
        check_isa_trivial(comp.isa, comp.isa_bytes);
        CHECK_EQ(comp.n_scalars, 1u);
        CHECK_EQ(comp.n_buffers, 0u);
        CHECK_EQ(comp.user_sgpr_count, 1u);
        CHECK_EQ(comp.layout_valid, 1u);
        CHECK_EQ(comp.scalar_binding[0], 0u);
        CHECK_EQ(comp.scalar_bytes[0], 4u);
        nvmtl_air_nir_compiled_free(&comp);
    }

    /* two scalars: metadata order 0,1 -> bindings 0,1 */
    make_scalar2(&fx);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_EQ(compile_compute(text, &comp, cerr, sizeof cerr), NVMTL_AIR_NIR_OK);
    check_isa_trivial(comp.isa, comp.isa_bytes);
    CHECK_EQ(comp.n_scalars, 2u);
    CHECK_EQ(comp.user_sgpr_count, 2u);
    CHECK_EQ(comp.n_arg_slots, 2u);
    CHECK_EQ(comp.layout_valid, 1u);
    CHECK_EQ(comp.scalar_binding[0], 0u);
    CHECK_EQ(comp.scalar_binding[1], 1u);
    CHECK_EQ(comp.scalar_bytes[0], 4u);
    CHECK_EQ(comp.scalar_bytes[1], 4u);
    CHECK_EQ(comp.arg_slots[0].kind, NULLARC_AIR_NIR_SLOT_SCALAR);
    CHECK_EQ(comp.arg_slots[1].kind, NULLARC_AIR_NIR_SLOT_SCALAR);
    CHECK_EQ(comp.arg_slots[1].index, 1u);
    CHECK_EQ(comp.arg_slots[1].offset, 1u);
    nvmtl_air_nir_compiled_free(&comp);

    /* one buffer metadata node -> buffer binding 0, size 4, align 4 */
    make_buf1(&fx, 0);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_EQ(compile_compute(text, &comp, cerr, sizeof cerr), NVMTL_AIR_NIR_OK);
    check_isa_trivial(comp.isa, comp.isa_bytes);
    CHECK_EQ(comp.n_buffers, 1u);
    CHECK_EQ(comp.n_scalars, 0u);
    CHECK_EQ(comp.user_sgpr_count, 2u);
    CHECK_EQ(comp.n_arg_slots, 1u);
    CHECK_EQ(comp.layout_valid, 1u);
    CHECK_EQ(comp.buffer_binding[0], 0u);
    CHECK_EQ(comp.buffer_type_size[0], 4u);
    CHECK_EQ(comp.buffer_type_align[0], 4u);
    CHECK_EQ(comp.arg_slots[0].kind, NULLARC_AIR_NIR_SLOT_BUFFER);
    CHECK_EQ(comp.arg_slots[0].index, 0u);
    CHECK_EQ(comp.arg_slots[0].offset, 0u);
    CHECK_EQ(comp.arg_slots[0].size, 2u);
    {
        nvmtl_air_nir_layout lay; char lerr[160]; lerr[0] = 0;
        CHECK_EQ(nvmtl_air_nir_get_layout(&comp, &lay, lerr, sizeof lerr), NVMTL_AIR_NIR_OK);
        CHECK_EQ(lay.n_buffers, 1u);
        CHECK_EQ(lay.buffer_binding[0], 0u);
        CHECK_EQ(lay.buffer_type_size[0], 4u);
        CHECK_EQ(lay.buffer_type_align[0], 4u);
    }
    nvmtl_air_nir_compiled_free(&comp);

    /* buffer + scalar: metadata order reserves buffer slot 0 (2 words) and scalar binding 1 */
    make_buf1(&fx, 1);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_EQ(compile_compute(text, &comp, cerr, sizeof cerr), NVMTL_AIR_NIR_OK);
    check_isa_trivial(comp.isa, comp.isa_bytes);
    CHECK_EQ(comp.n_buffers, 1u);
    CHECK_EQ(comp.n_scalars, 1u);
    CHECK_EQ(comp.user_sgpr_count, 3u);
    CHECK_EQ(comp.n_arg_slots, 2u);
    CHECK_EQ(comp.layout_valid, 1u);
    CHECK_EQ(comp.buffer_binding[0], 0u);
    CHECK_EQ(comp.buffer_type_size[0], 4u);
    CHECK_EQ(comp.buffer_type_align[0], 4u);
    CHECK_EQ(comp.scalar_binding[0], 1u);
    CHECK_EQ(comp.scalar_bytes[0], 4u);
    CHECK_EQ(comp.arg_slots[0].kind, NULLARC_AIR_NIR_SLOT_BUFFER);
    CHECK_EQ(comp.arg_slots[1].kind, NULLARC_AIR_NIR_SLOT_SCALAR);
    CHECK_EQ(comp.arg_slots[1].offset, 2u);
    nvmtl_air_nir_compiled_free(&comp);

    /* i24 with i24 metadata index: frontend skips the non-i32 argument descriptor */
    make_i24_plain(&fx);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    nvmtl_air_nir_telemetry_reset();
    CHECK_EQ(compile_compute(text, &comp, cerr, sizeof cerr), NVMTL_AIR_NIR_ERR_COMPILE);
    CHECK_HAS(cerr, "!air.kernel declares no arguments");
    CHECK(comp.isa == NULL);
    nvmtl_air_nir_telemetry_get(&tel);
    CHECK(tel.compile_failures >= 1u);
    nvmtl_air_nir_compiled_free(&comp);

    /* i24 with i32 metadata index: frontend silently drops unsupported i24 return/parameter
     * types and compiles the metadata-declared scalar layout. Pin the current behavior as an
     * incompatibility: acceptance here is not a type-faithful compile. */
    make_i24_indexed(&fx);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_EQ(compile_compute(text, &comp, cerr, sizeof cerr), NVMTL_AIR_NIR_OK);
    check_isa_trivial(comp.isa, comp.isa_bytes);
    CHECK_EQ(comp.n_scalars, 1u);
    CHECK_EQ(comp.n_buffers, 0u);
    CHECK_EQ(comp.user_sgpr_count, 1u);
    CHECK_EQ(comp.layout_valid, 1u);
    CHECK_EQ(comp.scalar_binding[0], 0u);
    CHECK_EQ(comp.scalar_bytes[0], 4u);
    nvmtl_air_nir_compiled_free(&comp);

    /* punctuation in unquoted function name: comma compiles with a truncated entry name,
     * parenthesis is rejected by the parameter-list parser. */
    make_badname(&fx, "item312,bad");
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_EQ(compile_compute(text, &comp, cerr, sizeof cerr), NVMTL_AIR_NIR_OK);
    check_isa_trivial(comp.isa, comp.isa_bytes);
    CHECK_EQ(comp.n_scalars, 1u);
    CHECK_EQ(comp.layout_valid, 1u);
    nvmtl_air_nir_compiled_free(&comp);
    make_badname(&fx, "item312(bad");
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_EQ(compile_compute(text, &comp, cerr, sizeof cerr), NVMTL_AIR_NIR_ERR_COMPILE);
    CHECK_HAS(cerr, "parameter list");
    CHECK_HAS(cerr, "not terminated");
    CHECK(comp.isa == NULL);
    nvmtl_air_nir_compiled_free(&comp);

    /* stage mismatch: compute text is refused by the graphics frontend */
    make_buf1(&fx, 0);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    nullarc_air_nir_graphics_result_t gres;
    CHECK_EQ(compile_graphics(text, NULLARC_AIR_NIR_STAGE_VERTEX, &gres, cerr, sizeof cerr),
             NVMTL_AIR_NIR_ERR_COMPILE);
    CHECK_HAS(cerr, "!air.vertex");
    CHECK(gres.isa == NULL);
    nvmtl_air_nir_graphics_result_free(&gres);

    /* vertex metadata: consumers accept (above), but the graphics frontend refuses
     * `ret void` when outputs are declared because 2C cannot emit an aggregate return. */
    make_vertex(&fx, 0);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_EQ(compile_graphics(text, NULLARC_AIR_NIR_STAGE_VERTEX, &gres, cerr, sizeof cerr),
             NVMTL_AIR_NIR_ERR_COMPILE);
    CHECK_HAS(cerr, "vertex shader returns void despite declared outputs");
    CHECK_EQ(gres.reason, NULLARC_AIR_NIR_GFX_REASON_PARSE_ERROR);
    CHECK(gres.isa == NULL);
    nvmtl_air_nir_graphics_result_free(&gres);

    /* fragment with one scalar argument parses but fails the graphics layout sanity gate:
     * user_sgprs == 1 is not a valid graphics USER_DATA layout. */
    make_fragment(&fx, 1);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_EQ(compile_graphics(text, NULLARC_AIR_NIR_STAGE_FRAGMENT, &gres, cerr, sizeof cerr),
             NVMTL_AIR_NIR_ERR_COMPILE);
    CHECK_HAS(cerr, "user_sgprs == 1 is not a valid graphics USER_DATA layout");
    CHECK_EQ(gres.reason, NULLARC_AIR_NIR_GFX_REASON_SANITY_GATE);
    CHECK(gres.isa == NULL);
    nvmtl_air_nir_graphics_result_free(&gres);

    /* fragment with no arguments metadata compiles successfully. */
    make_fragment(&fx, 0);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_EQ(compile_graphics(text, NULLARC_AIR_NIR_STAGE_FRAGMENT, &gres, cerr, sizeof cerr),
             NVMTL_AIR_NIR_OK);
    CHECK_STR(cerr, "");
    CHECK_EQ(gres.reason, NULLARC_AIR_NIR_GFX_REASON_OK);
    check_isa_trivial(gres.isa, gres.isa_bytes);
    CHECK_EQ(gres.wave_size, 32u);
    CHECK_EQ(gres.n_buffers, 0u);
    CHECK_EQ(gres.n_scalars, 0u);
    CHECK_EQ(gres.user_sgprs, 0u);
    CHECK_EQ(gres.num_outputs, 1u);
    CHECK_EQ(gres.arg_abi, NULLARC_AIR_NIR_LAYOUT_DIRECT);
    nvmtl_air_nir_graphics_result_free(&gres);

    /* compute loader refuses vertex text too */
    make_vertex(&fx, 1);
    CHECK(decode_ok(&fx, &mod, text, sizeof text, &len, &err));
    CHECK_EQ(compile_compute(text, &comp, cerr, sizeof cerr), NVMTL_AIR_NIR_ERR_COMPILE);
    CHECK_HAS(cerr, "no !air.kernel metadata");
    CHECK(comp.isa == NULL);
    nvmtl_air_nir_compiled_free(&comp);

    nvmtl_air_nir_loader_reset();
}

int main(int argc, char **argv)
{
    test_decode_negative();
    test_metadata_consumers();
    test_frontend_compile(argc > 1 ? argv[1] : NULL);
    if (g_failures) {
        fprintf(stderr, "test_item312_air_frontend_integration: %d failure(s) in %d checks\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_item312_air_frontend_integration: OK (%d checks; strictly CPU-only, "
           "hand-authored bitcode fixtures)\n", g_checks);
    return 0;
}
