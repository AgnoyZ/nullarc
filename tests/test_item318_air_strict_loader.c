/*
 * NullArc - Item 318 production strict LLVM-free AIR loader + gateway v2 tests.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Original hand-authored LLVM bitcode fixtures (test-local bit writer, no LLVM
 * code/tools/imports) exercise the actual production strict loader entry
 * (nvmtl_air_loader_strict.c, called by NVMTLLibraryLoad.m) and the v2 gateway:
 * cold/warm cache, corruption, missing dependency/cache, unsupported inputs,
 * forbidden-call counters, ABI/version/lifetime and exact guard refusals.
 * Optional real Mesa frontend compile/ISA/ABI parity runs when the runner
 * passes a built libnullarc_air_nir.dylib.
 */
#include "nvmtl_air_loader_strict.h"
#include "nvmtl_air_gateway.h"
#include "nvmtl_air_decode.h"
#include "nvmtl_cache_rec.h"
#ifndef ITEM318_NO_FRONTEND
#include "nvmtl_air_nir_loader.h"
#include "nvmtl_air_nir_isa_cache.h"
#include "nvmtl_air_strict_compile.h"
#include <dlfcn.h>
#endif

#include <dirent.h>
#include <errno.h>
#include <limits.h>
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
        fprintf(stderr, "FAIL %s:%d: missing '%s' in '%s'\n", __FILE__, __LINE__, \
                needle, _h ? _h : "(null)"); \
        g_failures++; \
    } \
} while (0)

/* ---- forbidden-call counters (gateway/strict loader must never call these) ---- */
static int g_forbidden_calls;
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

/* ---- counting decoder wrapper (gateway compiled with renamed calls) ---- */
static int g_decode_calls;
static int g_decode_ex_calls;
static int g_text_calls;
static int g_decode_fail;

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

static void reset_decoder_counts(void)
{
    g_decode_calls = 0;
    g_decode_ex_calls = 0;
    g_text_calls = 0;
    g_decode_fail = 0;
}

/* ---- original hand-authored LLVM bitcode writer ---- */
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
#define MAX_TYPES 12
#define MAX_CONST 12
#define MAX_MD 48
#define MAX_MD_OPS 20
#define MAX_PARAMS 4

enum { TK_VOID, TK_INT, TK_PTR, TK_FLOAT, TK_VEC, TK_FUNC, TK_RAW };
enum { CK_INT, CK_NULL, CK_FLOAT, CK_VEC, CK_DATA, CK_RAW };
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
    uint32_t raw_code;
    uint64_t raw_ops[4];
    uint32_t raw_nops;
} ty_t;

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
    uint32_t raw_code;
    uint64_t raw_ops[4];
    uint32_t raw_nops;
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
    int ret_kind;        /* 0 void, 1 function constant, 2 argument */
    uint32_t ret_const;
    md_t md[MAX_MD];
    int nmd;
    int emit_metadata;
    int emit_function;
    uint32_t extra_func_code;
    int strtab_mode;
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
static cn_t *fconst_null(spec_t *s, uint32_t ty)
{
    return const_add(s->fconst, &s->nfconst, CK_NULL, ty);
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
    if (s->nfconst > 0)
        emit_const_block(w, s, s->fconst, s->nfconst,
                         (uint32_t)(1 + s->nmconst + ft->nparams));
    uint64_t rel = 0;
    uint32_t nret = 0;
    if (s->ret_kind == 0) {
        nret = 0;
    } else if (s->ret_kind == 1) {
        rel = (uint64_t)s->nfconst - s->ret_const;
        nret = 1;
    } else {
        rel = (uint64_t)ft->nparams + (uint64_t)s->nfconst - s->ret_const;
        nret = 1;
    }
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
    bw_put(&w, NVMTL_AIR_DECODE_RAW_MAGIC, 32u);
    blk_t mod = bw_begin(&w, 2u, 8u, 2u);
    uint64_t ver[1] = { 2u };
    bw_rec(&w, 2u, 1u, ver, 1u);
    if (s->triple) bw_rec_chars(&w, 2u, 2u, s->triple);
    if (s->datalayout) bw_rec_chars(&w, 2u, 3u, s->datalayout);
    emit_type_block(&w, s);
    emit_function_record(&w, s);
    if (s->nmconst > 0) emit_const_block(&w, s, s->mconst, s->nmconst, 1u);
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

/* ---- fixture constructors ---- */
static const char *const kTriple = "air64_v28-apple-macosx26.7.0";

static const char kGoldenCompute[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define void @item318_cs(i32 %0) {\n"
    "entry:\n"
    "  ret void\n"
    "}\n"
    "\n"
    "!air.kernel = !{!3}\n"
    "!0 = !{i32 0, !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"count\"}\n"
    "!1 = !{!0}\n"
    "!2 = !{}\n"
    "!3 = !{ptr @item318_cs, !2, !1}\n";

static const char kGoldenComputeBuf[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define void @item318_cb(ptr addrspace(1) %0) {\n"
    "entry:\n"
    "  ret void\n"
    "}\n"
    "\n"
    "!air.kernel = !{!3}\n"
    "!0 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, !\"air.read\", "
         "!\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 4, "
         "!\"air.arg_type_align_size\", i32 4, !\"air.arg_type_name\", !\"uint\", "
         "!\"air.arg_name\", !\"buf\"}\n"
    "!1 = !{!0}\n"
    "!2 = !{}\n"
    "!3 = !{ptr @item318_cb, !2, !1}\n";

static const char kGoldenVsPos[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define <4 x float> @item318_vs() {\n"
    "entry:\n"
    "  ret <4 x float> <float 0x3F000000, float 0xBF000000, float 0x3E800000, float 0x3F800000>\n"
    "}\n"
    "\n"
    "!air.vertex = !{!3}\n"
    "!0 = !{!\"air.arg_type_name\", !\"float4\", !\"air.position\"}\n"
    "!1 = !{!0}\n"
    "!2 = !{}\n"
    "!3 = !{ptr @item318_vs, !1, !2}\n";

static const char kGoldenPsConst[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define <4 x float> @item318_ps() {\n"
    "entry:\n"
    "  ret <4 x float> <float 0x3DCCCCCD, float 0x3F000000, float 0x3E800000, float 0x3F800000>\n"
    "}\n"
    "\n"
    "!air.fragment = !{!3}\n"
    "!0 = !{!\"air.render_target\", i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
    "!1 = !{!0}\n"
    "!2 = !{}\n"
    "!3 = !{ptr @item318_ps, !1, !2}\n";

static const char kGoldenPsZero[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define <4 x float> @item318_psz() {\n"
    "entry:\n"
    "  ret <4 x float> zeroinitializer\n"
    "}\n"
    "\n"
    "!air.fragment = !{!3}\n"
    "!0 = !{!\"air.render_target\", i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
    "!1 = !{!0}\n"
    "!2 = !{}\n"
    "!3 = !{ptr @item318_psz, !1, !2}\n";

static const char kGoldenPsData[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define <4 x float> @item318_psd() {\n"
    "entry:\n"
    "  ret <4 x float> <float 0x3DCCCCCD, float 0x3F000000, float 0x3E800000, float 0x3F800000>\n"
    "}\n"
    "\n"
    "!air.fragment = !{!3}\n"
    "!0 = !{!\"air.render_target\", i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
    "!1 = !{!0}\n"
    "!2 = !{}\n"
    "!3 = !{ptr @item318_psd, !1, !2}\n";

static const char kGoldenPsBuf[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define <4 x float> @item318_psb(ptr addrspace(1) %0) {\n"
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
    "!4 = !{ptr @item318_psb, !3, !1}\n";

static void make_compute_scalar(fixture_t *fx, const char *name)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.triple = kTriple; s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    s.emit_metadata = 1; s.emit_function = 1;
    int t_void = ty_void(&s); (void)t_void;
    int t_i32 = ty_i32(&s);
    uint32_t params[1] = { (uint32_t)t_i32 };
    s.fn_ty = ty_func(&s, (uint32_t)t_void, params, 1u);
    mconst_int(&s, (uint32_t)t_i32, 0);
    int m_idx = md_val(&s, (uint32_t)t_i32, 1u);
    int m_tk = md_str(&s, "air.arg_type_name");
    int m_tv = md_str(&s, "uint");
    int m_ak = md_str(&s, "air.arg_name");
    int m_an = md_str(&s, "count");
    int arg_ops[5] = { m_idx, m_tk, m_tv, m_ak, m_an };
    int m_arg = md_node(&s, arg_ops, 5u);
    int m_inputs = md_node(&s, &m_arg, 1u);
    int m_outputs = md_node(&s, NULL, 0u);
    int m_fn = md_val(&s, (uint32_t)s.fn_ty, 0u);
    int entry_ops[3] = { m_fn, m_outputs, m_inputs };
    int m_entry = md_node(&s, entry_ops, 3u);
    md_name(&s, "air.kernel");
    md_named(&s, (uint32_t)m_entry);
    s.ret_kind = 0;
    build_fixture(&s, fx);
}

static void make_compute_buf(fixture_t *fx, const char *name)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.triple = kTriple; s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    s.emit_metadata = 1; s.emit_function = 1;
    int t_void = ty_void(&s);
    int t_i32 = ty_i32(&s);
    int t_ptr = ty_ptr(&s, 1u);
    uint32_t params[1] = { (uint32_t)t_ptr };
    s.fn_ty = ty_func(&s, (uint32_t)t_void, params, 1u);
    mconst_int(&s, (uint32_t)t_i32, 0);
    mconst_int(&s, (uint32_t)t_i32, 1);
    mconst_int(&s, (uint32_t)t_i32, 4);
    int m_idx = md_val(&s, (uint32_t)t_i32, 1u);
    int m_buf = md_str(&s, "air.buffer");
    int m_lk = md_str(&s, "air.location_index");
    int m_v0 = md_val(&s, (uint32_t)t_i32, 1u);
    int m_v1 = md_val(&s, (uint32_t)t_i32, 2u);
    int m_read = md_str(&s, "air.read");
    int m_as = md_str(&s, "air.address_space");
    int m_sz = md_str(&s, "air.arg_type_size");
    int m_v4 = md_val(&s, (uint32_t)t_i32, 3u);
    int m_al = md_str(&s, "air.arg_type_align_size");
    int m_tk = md_str(&s, "air.arg_type_name");
    int m_u = md_str(&s, "uint");
    int m_an = md_str(&s, "air.arg_name");
    int m_bn = md_str(&s, "buf");
    int arg_ops[16] = {
        m_idx, m_buf, m_lk, m_v0, m_v1, m_read, m_as, m_v1,
        m_sz, m_v4, m_al, m_v4, m_tk, m_u, m_an, m_bn
    };
    int m_arg = md_node(&s, arg_ops, 16u);
    int m_inputs = md_node(&s, &m_arg, 1u);
    int m_outputs = md_node(&s, NULL, 0u);
    int m_fn = md_val(&s, (uint32_t)s.fn_ty, 0u);
    int entry_ops[3] = { m_fn, m_outputs, m_inputs };
    int m_entry = md_node(&s, entry_ops, 3u);
    md_name(&s, "air.kernel");
    md_named(&s, (uint32_t)m_entry);
    s.ret_kind = 0;
    build_fixture(&s, fx);
}

static void make_vertex_pos(fixture_t *fx, const char *name)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.triple = kTriple; s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    s.emit_metadata = 1; s.emit_function = 1;
    int t_void = ty_void(&s); (void)t_void;
    int t_f32 = ty_f32(&s);
    int t_vec = ty_vec(&s, (uint32_t)t_f32, 4u);
    s.fn_ty = ty_func(&s, (uint32_t)t_vec, NULL, 0u);
    fconst_float(&s, (uint32_t)t_f32, 0x3F000000ull);
    fconst_float(&s, (uint32_t)t_f32, 0xBF000000ull);
    fconst_float(&s, (uint32_t)t_f32, 0x3E800000ull);
    fconst_float(&s, (uint32_t)t_f32, 0x3F800000ull);
    uint32_t lanes[4] = { 0u, 1u, 2u, 3u };
    fconst_vec(&s, (uint32_t)t_vec, lanes, 4u);
    s.ret_kind = 1;
    s.ret_const = (uint32_t)(s.nfconst - 1);
    int m_tk = md_str(&s, "air.arg_type_name");
    int m_f4 = md_str(&s, "float4");
    int m_pos = md_str(&s, "air.position");
    int leaf_ops[3] = { m_tk, m_f4, m_pos };
    int m_leaf = md_node(&s, leaf_ops, 3u);
    int m_outputs = md_node(&s, &m_leaf, 1u);
    int m_inputs = md_node(&s, NULL, 0u);
    int m_fn = md_val(&s, (uint32_t)s.fn_ty, 0u);
    int entry_ops[3] = { m_fn, m_outputs, m_inputs };
    int m_entry = md_node(&s, entry_ops, 3u);
    md_name(&s, "air.vertex");
    md_named(&s, (uint32_t)m_entry);
    build_fixture(&s, fx);
}

static void make_frag_const_common(fixture_t *fx, const char *name, int mode)
{
    /* mode 0 aggregate color, 1 zeroinitializer, 2 CST_CODE_DATA */
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.triple = kTriple; s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    s.emit_metadata = 1; s.emit_function = 1;
    int t_void = ty_void(&s); (void)t_void;
    int t_i32 = ty_i32(&s);
    int t_f32 = ty_f32(&s);
    int t_vec = ty_vec(&s, (uint32_t)t_f32, 4u);
    s.fn_ty = ty_func(&s, (uint32_t)t_vec, NULL, 0u);
    mconst_int(&s, (uint32_t)t_i32, 0);
    if (mode == 0) {
        fconst_float(&s, (uint32_t)t_f32, 0x3DCCCCCDull);
        fconst_float(&s, (uint32_t)t_f32, 0x3F000000ull);
        fconst_float(&s, (uint32_t)t_f32, 0x3E800000ull);
        fconst_float(&s, (uint32_t)t_f32, 0x3F800000ull);
        uint32_t lanes[4] = { 0u, 1u, 2u, 3u };
        fconst_vec(&s, (uint32_t)t_vec, lanes, 4u);
    } else if (mode == 1) {
        fconst_null(&s, (uint32_t)t_vec);
    } else {
        static const uint64_t kData[4] = {
            0x3DCCCCCDull, 0x3F000000ull, 0x3E800000ull, 0x3F800000ull
        };
        fconst_data(&s, (uint32_t)t_vec, kData, 4u);
    }
    s.ret_kind = 1;
    s.ret_const = (uint32_t)(s.nfconst - 1);
    int m_rt = md_str(&s, "air.render_target");
    int m_tk = md_str(&s, "air.arg_type_name");
    int m_f4 = md_str(&s, "float4");
    int m_zero = md_val(&s, (uint32_t)t_i32, 1u);
    int leaf_ops[4] = { m_rt, m_zero, m_tk, m_f4 };
    int m_leaf = md_node(&s, leaf_ops, 4u);
    int m_outputs = md_node(&s, &m_leaf, 1u);
    int m_inputs = md_node(&s, NULL, 0u);
    int m_fn = md_val(&s, (uint32_t)s.fn_ty, 0u);
    int entry_ops[3] = { m_fn, m_outputs, m_inputs };
    int m_entry = md_node(&s, entry_ops, 3u);
    md_name(&s, "air.fragment");
    md_named(&s, (uint32_t)m_entry);
    build_fixture(&s, fx);
}

static void make_frag_const(fixture_t *fx, const char *name) { make_frag_const_common(fx, name, 0); }
static void make_frag_zero(fixture_t *fx, const char *name) { make_frag_const_common(fx, name, 1); }
static void make_frag_data(fixture_t *fx, const char *name) { make_frag_const_common(fx, name, 2); }

static void make_frag_buf_variant(fixture_t *fx, const char *name,
                                  int64_t loc, int64_t count, int64_t size, int64_t align,
                                  const char *type_name)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.triple = kTriple; s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    s.emit_metadata = 1; s.emit_function = 1;
    int t_void = ty_void(&s); (void)t_void;
    int t_i32 = ty_i32(&s);
    int t_f32 = ty_f32(&s);
    int t_vec = ty_vec(&s, (uint32_t)t_f32, 4u);
    int t_ptr = ty_ptr(&s, 1u);
    uint32_t params[1] = { (uint32_t)t_ptr };
    s.fn_ty = ty_func(&s, (uint32_t)t_vec, params, 1u);
    mconst_int(&s, (uint32_t)t_i32, 0);
    mconst_int(&s, (uint32_t)t_i32, 1);
    mconst_int(&s, (uint32_t)t_i32, loc);
    mconst_int(&s, (uint32_t)t_i32, size);
    (void)count; (void)align;
    /* We need 1, loc, count, size, align values in metadata; use 6 module
       constants: 0,1,loc,count,size,align (value ids 1..6). */
    s.nmconst = 0; memset(s.mconst, 0, sizeof s.mconst);
    mconst_int(&s, (uint32_t)t_i32, 0);
    mconst_int(&s, (uint32_t)t_i32, 1);
    mconst_int(&s, (uint32_t)t_i32, loc);
    mconst_int(&s, (uint32_t)t_i32, count);
    mconst_int(&s, (uint32_t)t_i32, size);
    mconst_int(&s, (uint32_t)t_i32, align);
    fconst_float(&s, (uint32_t)t_f32, 0x3F000000ull);
    fconst_float(&s, (uint32_t)t_f32, 0x3E800000ull);
    fconst_float(&s, (uint32_t)t_f32, 0x3F800000ull);
    uint32_t lanes[4] = { 0u, 1u, 1u, 2u };
    fconst_vec(&s, (uint32_t)t_vec, lanes, 4u);
    s.ret_kind = 1;
    s.ret_const = (uint32_t)(s.nfconst - 1);

    int s_buf = md_str(&s, "air.buffer");
    int s_loc = md_str(&s, "air.location_index");
    int s_read = md_str(&s, "air.read");
    int s_as = md_str(&s, "air.address_space");
    int s_sz = md_str(&s, "air.arg_type_size");
    int s_al = md_str(&s, "air.arg_type_align_size");
    int s_tk = md_str(&s, "air.arg_type_name");
    /* value ids: function=0, module consts 0,1,loc,count,size,align = 1..6 */
    int m_v0 = md_val(&s, (uint32_t)t_i32, 1u);
    int m_v1 = md_val(&s, (uint32_t)t_i32, 2u);
    int m_vloc = md_val(&s, (uint32_t)t_i32, 3u);
    int m_vcnt = md_val(&s, (uint32_t)t_i32, 4u);
    int m_vsize = md_val(&s, (uint32_t)t_i32, 5u);
    int m_valign = md_val(&s, (uint32_t)t_i32, 6u);
    int m_f4 = md_str(&s, type_name);
    int m_an = md_str(&s, "air.arg_name");
    int s_bn = md_str(&s, "buf");
    int s_rt = md_str(&s, "air.render_target");
    int arg_ops[16] = {
        m_v0, s_buf, s_loc, m_vloc, m_vcnt, s_read, s_as, m_v1,
        s_sz, m_vsize, s_al, m_valign, s_tk, m_f4, m_an, s_bn
    };
    int m_arg = md_node(&s, arg_ops, 16u);
    int m_inputs = md_node(&s, &m_arg, 1u);
    int out_ops[4] = { s_rt, m_v0, s_tk, m_f4 };
    int m_leaf = md_node(&s, out_ops, 4u);
    int m_outputs = md_node(&s, &m_leaf, 1u);
    int m_fn = md_val(&s, (uint32_t)s.fn_ty, 0u);
    int entry_ops[3] = { m_fn, m_outputs, m_inputs };
    int m_entry = md_node(&s, entry_ops, 3u);
    md_name(&s, "air.fragment");
    md_named(&s, (uint32_t)m_entry);
    build_fixture(&s, fx);
}

static void make_frag_buf(fixture_t *fx, const char *name)
{
    make_frag_buf_variant(fx, name, 2, 1, 16, 16, "float4");
}

static void make_vertex_void(fixture_t *fx, const char *name)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.triple = kTriple; s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    s.emit_metadata = 1; s.emit_function = 1;
    int t_void = ty_void(&s);
    int t_i32 = ty_i32(&s); (void)t_i32;
    s.fn_ty = ty_func(&s, (uint32_t)t_void, NULL, 0u);
    int m_tk = md_str(&s, "air.arg_type_name");
    int m_f4 = md_str(&s, "float4");
    int m_pos = md_str(&s, "air.position");
    int leaf_ops[3] = { m_tk, m_f4, m_pos };
    int m_leaf = md_node(&s, leaf_ops, 3u);
    int m_outputs = md_node(&s, &m_leaf, 1u);
    int m_inputs = md_node(&s, NULL, 0u);
    int m_fn = md_val(&s, (uint32_t)s.fn_ty, 0u);
    int entry_ops[3] = { m_fn, m_outputs, m_inputs };
    int m_entry = md_node(&s, entry_ops, 3u);
    md_name(&s, "air.vertex");
    md_named(&s, (uint32_t)m_entry);
    s.ret_kind = 0;
    build_fixture(&s, fx);
}

static void make_frag_void(fixture_t *fx, const char *name)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.triple = kTriple; s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    s.emit_metadata = 1; s.emit_function = 1;
    int t_void = ty_void(&s);
    int t_i32 = ty_i32(&s);
    s.fn_ty = ty_func(&s, (uint32_t)t_void, NULL, 0u);
    mconst_int(&s, (uint32_t)t_i32, 0);
    int m_rt = md_str(&s, "air.render_target");
    int m_tk = md_str(&s, "air.arg_type_name");
    int m_f4 = md_str(&s, "float4");
    int m_zero = md_val(&s, (uint32_t)t_i32, 1u);
    int leaf_ops[4] = { m_rt, m_zero, m_tk, m_f4 };
    int m_leaf = md_node(&s, leaf_ops, 4u);
    int m_outputs = md_node(&s, &m_leaf, 1u);
    int m_inputs = md_node(&s, NULL, 0u);
    int m_fn = md_val(&s, (uint32_t)s.fn_ty, 0u);
    int entry_ops[3] = { m_fn, m_outputs, m_inputs };
    int m_entry = md_node(&s, entry_ops, 3u);
    md_name(&s, "air.fragment");
    md_named(&s, (uint32_t)m_entry);
    s.ret_kind = 0;
    build_fixture(&s, fx);
}

static void make_frag_rt_variant(fixture_t *fx, const char *name, int64_t rt,
                                 const char *type_name, int multi, int depth_key)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.triple = kTriple; s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    s.emit_metadata = 1; s.emit_function = 1;
    int t_void = ty_void(&s); (void)t_void;
    int t_i32 = ty_i32(&s);
    int t_f32 = ty_f32(&s);
    int t_vec = ty_vec(&s, (uint32_t)t_f32, 4u);
    s.fn_ty = ty_func(&s, (uint32_t)t_vec, NULL, 0u);
    mconst_int(&s, (uint32_t)t_i32, rt);
    fconst_float(&s, (uint32_t)t_f32, 0x3DCCCCCDull);
    fconst_float(&s, (uint32_t)t_f32, 0x3F000000ull);
    fconst_float(&s, (uint32_t)t_f32, 0x3E800000ull);
    fconst_float(&s, (uint32_t)t_f32, 0x3F800000ull);
    uint32_t lanes[4] = { 0u, 1u, 2u, 3u };
    fconst_vec(&s, (uint32_t)t_vec, lanes, 4u);
    s.ret_kind = 1;
    s.ret_const = (uint32_t)(s.nfconst - 1);
    int m_key = md_str(&s, depth_key ? "air.depth" : "air.render_target");
    int m_tk = md_str(&s, "air.arg_type_name");
    int m_ty = md_str(&s, type_name);
    int m_rt = md_val(&s, (uint32_t)t_i32, 1u);
    int leaf_ops[4] = { m_key, m_rt, m_tk, m_ty };
    int m_leaf = md_node(&s, leaf_ops, 4u);
    int outs_ops[2] = { m_leaf, m_leaf };
    int m_outputs = md_node(&s, outs_ops, multi ? 2u : 1u);
    int m_inputs = md_node(&s, NULL, 0u);
    int m_fn = md_val(&s, (uint32_t)s.fn_ty, 0u);
    int entry_ops[3] = { m_fn, m_outputs, m_inputs };
    int m_entry = md_node(&s, entry_ops, 3u);
    md_name(&s, "air.fragment");
    md_named(&s, (uint32_t)m_entry);
    build_fixture(&s, fx);
}

static void make_frag_extra_md(fixture_t *fx, const char *name)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.triple = kTriple; s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    s.emit_metadata = 1; s.emit_function = 1;
    int t_void = ty_void(&s); (void)t_void;
    int t_i32 = ty_i32(&s);
    int t_f32 = ty_f32(&s);
    int t_vec = ty_vec(&s, (uint32_t)t_f32, 4u);
    s.fn_ty = ty_func(&s, (uint32_t)t_vec, NULL, 0u);
    mconst_int(&s, (uint32_t)t_i32, 0);
    fconst_float(&s, (uint32_t)t_f32, 0x3DCCCCCDull);
    fconst_float(&s, (uint32_t)t_f32, 0x3F000000ull);
    fconst_float(&s, (uint32_t)t_f32, 0x3E800000ull);
    fconst_float(&s, (uint32_t)t_f32, 0x3F800000ull);
    uint32_t lanes[4] = { 0u, 1u, 2u, 3u };
    fconst_vec(&s, (uint32_t)t_vec, lanes, 4u);
    s.ret_kind = 1;
    s.ret_const = (uint32_t)(s.nfconst - 1);
    int m_rt = md_str(&s, "air.render_target");
    int m_tk = md_str(&s, "air.arg_type_name");
    int m_f4 = md_str(&s, "float4");
    int m_zero = md_val(&s, (uint32_t)t_i32, 1u);
    int leaf_ops[4] = { m_rt, m_zero, m_tk, m_f4 };
    int m_leaf = md_node(&s, leaf_ops, 4u);
    int m_outputs = md_node(&s, &m_leaf, 1u);
    int m_inputs = md_node(&s, NULL, 0u);
    int m_fn = md_val(&s, (uint32_t)s.fn_ty, 0u);
    int entry_ops[3] = { m_fn, m_outputs, m_inputs };
    int m_entry = md_node(&s, entry_ops, 3u);
    (void)md_str(&s, "air.unused");
    md_name(&s, "air.fragment");
    md_named(&s, (uint32_t)m_entry);
    build_fixture(&s, fx);
}

static void make_frag_scalar_arg(fixture_t *fx, const char *name)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.triple = kTriple; s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    s.emit_metadata = 1; s.emit_function = 1;
    int t_void = ty_void(&s); (void)t_void;
    int t_i32 = ty_i32(&s);
    int t_f32 = ty_f32(&s);
    int t_vec = ty_vec(&s, (uint32_t)t_f32, 4u);
    uint32_t params[1] = { (uint32_t)t_i32 };
    s.fn_ty = ty_func(&s, (uint32_t)t_vec, params, 1u);
    mconst_int(&s, (uint32_t)t_i32, 0);
    fconst_float(&s, (uint32_t)t_f32, 0x3DCCCCCDull);
    fconst_float(&s, (uint32_t)t_f32, 0x3F000000ull);
    fconst_float(&s, (uint32_t)t_f32, 0x3E800000ull);
    fconst_float(&s, (uint32_t)t_f32, 0x3F800000ull);
    uint32_t lanes[4] = { 0u, 1u, 2u, 3u };
    fconst_vec(&s, (uint32_t)t_vec, lanes, 4u);
    s.ret_kind = 1;
    s.ret_const = (uint32_t)(s.nfconst - 1);
    int m_idx = md_val(&s, (uint32_t)t_i32, 1u);
    int m_tk = md_str(&s, "air.arg_type_name");
    int m_uint = md_str(&s, "uint");
    int m_ak = md_str(&s, "air.arg_name");
    int m_an = md_str(&s, "count");
    int arg_ops[5] = { m_idx, m_tk, m_uint, m_ak, m_an };
    int m_arg = md_node(&s, arg_ops, 5u);
    int m_inputs = md_node(&s, &m_arg, 1u);
    int m_rt = md_str(&s, "air.render_target");
    int m_f4 = md_str(&s, "float4");
    int m_zero = md_val(&s, (uint32_t)t_i32, 1u);
    int leaf_ops[4] = { m_rt, m_zero, m_tk, m_f4 };
    int m_leaf = md_node(&s, leaf_ops, 4u);
    int m_outputs = md_node(&s, &m_leaf, 1u);
    int m_fn = md_val(&s, (uint32_t)s.fn_ty, 0u);
    int entry_ops[3] = { m_fn, m_outputs, m_inputs };
    int m_entry = md_node(&s, entry_ops, 3u);
    md_name(&s, "air.fragment");
    md_named(&s, (uint32_t)m_entry);
    build_fixture(&s, fx);
}

static void make_frag_bad_type(fixture_t *fx, const char *name, int kind)
{
    /* kind 0: <4 x i32> return; 1: scalar f32 return; 2: <2 x float> return */
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.triple = kTriple; s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    s.emit_metadata = 1; s.emit_function = 1;
    int t_void = ty_void(&s); (void)t_void;
    int t_i32 = ty_i32(&s);
    int t_f32 = ty_f32(&s);
    int ret_ty;
    if (kind == 0) { ret_ty = ty_vec(&s, (uint32_t)t_i32, 4u); }
    else if (kind == 1) { ret_ty = t_f32; }
    else { ret_ty = ty_vec(&s, (uint32_t)t_f32, 2u); }
    s.fn_ty = ty_func(&s, (uint32_t)ret_ty, NULL, 0u);
    mconst_int(&s, (uint32_t)t_i32, 0);
    if (kind == 0) {
        static const uint64_t kInts[4] = { 0xFFFFFFFFull, 0x80000000ull, 0x7FFFFFFFull, 0u };
        fconst_data(&s, (uint32_t)ret_ty, kInts, 4u);
    } else if (kind == 1) {
        fconst_float(&s, (uint32_t)t_f32, 0x3F000000ull);
    } else {
        fconst_float(&s, (uint32_t)t_f32, 0x3F000000ull);
        fconst_float(&s, (uint32_t)t_f32, 0x3E800000ull);
        uint32_t lanes[2] = { 0u, 1u };
        fconst_vec(&s, (uint32_t)ret_ty, lanes, 2u);
    }
    s.ret_kind = 1;
    s.ret_const = (uint32_t)(s.nfconst - 1);
    int m_rt = md_str(&s, "air.render_target");
    int m_tk = md_str(&s, "air.arg_type_name");
    int m_f4 = md_str(&s, "float4");
    int m_zero = md_val(&s, (uint32_t)t_i32, 1u);
    int leaf_ops[4] = { m_rt, m_zero, m_tk, m_f4 };
    int m_leaf = md_node(&s, leaf_ops, 4u);
    int m_outputs = md_node(&s, &m_leaf, 1u);
    int m_inputs = md_node(&s, NULL, 0u);
    int m_fn = md_val(&s, (uint32_t)s.fn_ty, 0u);
    int entry_ops[3] = { m_fn, m_outputs, m_inputs };
    int m_entry = md_node(&s, entry_ops, 3u);
    md_name(&s, "air.fragment");
    md_named(&s, (uint32_t)m_entry);
    build_fixture(&s, fx);
}

static void make_call_instruction(fixture_t *fx, const char *name)
{
    /* Extra unsupported call record after RET. */
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.triple = kTriple; s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    s.emit_metadata = 1; s.emit_function = 1; s.extra_func_code = 34u;
    int t_void = ty_void(&s); (void)t_void;
    int t_i32 = ty_i32(&s);
    int t_f32 = ty_f32(&s);
    int t_vec = ty_vec(&s, (uint32_t)t_f32, 4u);
    s.fn_ty = ty_func(&s, (uint32_t)t_vec, NULL, 0u);
    mconst_int(&s, (uint32_t)t_i32, 0);
    fconst_float(&s, (uint32_t)t_f32, 0x3DCCCCCDull);
    fconst_float(&s, (uint32_t)t_f32, 0x3F000000ull);
    fconst_float(&s, (uint32_t)t_f32, 0x3E800000ull);
    fconst_float(&s, (uint32_t)t_f32, 0x3F800000ull);
    uint32_t lanes[4] = { 0u, 1u, 2u, 3u };
    fconst_vec(&s, (uint32_t)t_vec, lanes, 4u);
    s.ret_kind = 1;
    s.ret_const = (uint32_t)(s.nfconst - 1);
    int m_rt = md_str(&s, "air.render_target");
    int m_tk = md_str(&s, "air.arg_type_name");
    int m_f4 = md_str(&s, "float4");
    int m_zero = md_val(&s, (uint32_t)t_i32, 1u);
    int leaf_ops[4] = { m_rt, m_zero, m_tk, m_f4 };
    int m_leaf = md_node(&s, leaf_ops, 4u);
    int m_outputs = md_node(&s, &m_leaf, 1u);
    int m_inputs = md_node(&s, NULL, 0u);
    int m_fn = md_val(&s, (uint32_t)s.fn_ty, 0u);
    int entry_ops[3] = { m_fn, m_outputs, m_inputs };
    int m_entry = md_node(&s, entry_ops, 3u);
    md_name(&s, "air.fragment");
    md_named(&s, (uint32_t)m_entry);
    build_fixture(&s, fx);
}

/* ---- filesystem helpers ---- */
static int ensure_dir(const char *p)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", p);
    for (char *q = tmp + 1; *q; q++) {
        if (*q == '/') {
            *q = 0;
            if (mkdir(tmp, 0700) != 0 && errno != EEXIST) return -1;
            *q = '/';
        }
    }
    if (mkdir(tmp, 0700) != 0 && errno != EEXIST) return -1;
    struct stat st;
    return (stat(tmp, &st) == 0 && S_ISDIR(st.st_mode)) ? 0 : -1;
}

static void case_dir(const char *root, const char *name, char *out, size_t cap)
{
    snprintf(out, cap, "%s/%s", root, name);
    if (ensure_dir(out) != 0) { g_failures++; fprintf(stderr, "FAIL cannot create %s\n", out); }
}

static int write_file_mem(const char *path, const void *data, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return 0;
    const uint8_t *p = (const uint8_t *)data;
    size_t off = 0u;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n > 0) { off += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        close(fd);
        return 0;
    }
    return close(fd) == 0;
}

static uint8_t *read_file_mem(const char *path, size_t *out_len)
{
    if (out_len) *out_len = 0u;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0 || st.st_size > 4 * 1024 * 1024) {
        close(fd); return NULL;
    }
    const size_t n = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(n ? n : 1u);
    if (!buf) { close(fd); return NULL; }
    size_t off = 0u;
    while (off < n) {
        ssize_t r = read(fd, buf + off, n - off);
        if (r > 0) { off += (size_t)r; continue; }
        if (r < 0 && errno == EINTR) continue;
        free(buf); close(fd); return NULL;
    }
    close(fd);
    if (out_len) *out_len = n;
    return buf;
}

static int file_exists(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static void auto_path_for(const char *cdir, const fixture_t *fx, char *path, size_t cap)
{
    char key[65];
    CHECK_EQ(nullarc_air_gateway_cache_key_auto(fx->data, fx->size, 0u, key),
             NVMTL_AIR_GATEWAY_OK);
    snprintf(path, cap, "%s/%s/%s%s", cdir, NVMTL_AIR_GATEWAY_CACHE_NAMESPACE,
             key, NVMTL_AIR_GATEWAY_CACHE_EXT);
}

static int ns_stats(const char *cdir, int *files, int *tmp, int *other)
{
    char ns[PATH_MAX];
    snprintf(ns, sizeof ns, "%s/%s", cdir, NVMTL_AIR_GATEWAY_CACHE_NAMESPACE);
    *files = 0; *tmp = 0; *other = 0;
    DIR *d = opendir(ns);
    if (!d) return errno == ENOENT ? 0 : -1;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        size_t n = strlen(de->d_name);
        if (n > 7 && strcmp(de->d_name + n - 7, ".airgw") == 0) (*files)++;
        else if (strstr(de->d_name, ".tmp.") != NULL) (*tmp)++;
        else (*other)++;
    }
    closedir(d);
    return 0;
}

/* ---- expected/golden helpers ---- */
static void expect_text(const nvmtl_air_gateway_result_t *res, const char *expected)
{
    CHECK(res->text != NULL);
    CHECK_EQ(res->text_len, strlen(expected));
    CHECK_STR(res->text, expected);
}

static void expect_strict_text(const nvmtl_air_strict_result_t *res, const char *expected)
{
    CHECK_EQ(res->status, NVMTL_AIR_GATEWAY_OK);
    expect_text(&res->gw, expected);
    CHECK(res->entry_name[0] != 0);
}

/* ---- tests ---- */
static void test_gate_and_abi(void)
{
    CHECK_EQ(nullarc_air_gateway_abi_version(), NVMTL_AIR_GATEWAY_ABI_VERSION);
    CHECK_EQ(NVMTL_AIR_GATEWAY_ABI_VERSION, 3u);
    CHECK_EQ(NVMTL_AIR_GATEWAY_DECODER_REVISION, 4u);
    CHECK_EQ(NVMTL_AIR_GATEWAY_DECODER_ID_V3, 0x00010004u);
    CHECK_STR(NVMTL_AIR_GATEWAY_CACHE_NAMESPACE, "air-cache-gateway-v3");
    CHECK_EQ(nvmtl_air_strict_gate_selected("1"), 1);
    CHECK_EQ(nvmtl_air_strict_gate_selected(NULL), 0);
    CHECK_EQ(nvmtl_air_strict_gate_selected(""), 0);
    CHECK_EQ(nvmtl_air_strict_gate_selected("0"), 0);
    CHECK_EQ(nvmtl_air_strict_gate_selected("true"), 0);
    CHECK_EQ(nvmtl_air_strict_gate_selected("yes"), 0);
    CHECK_EQ(nvmtl_air_strict_gate_selected("all"), 0);
    CHECK_EQ(nvmtl_air_strict_gate_selected("*"), 0);
    CHECK_EQ(nvmtl_air_strict_gate_selected(" 1"), 0);
    CHECK_EQ(nvmtl_air_strict_gate_selected("1 "), 0);
    CHECK_STR(nvmtl_air_strict_stage_name(NVMTL_AIR_GATEWAY_STAGE_COMPUTE), "kernel");
    CHECK_STR(nvmtl_air_strict_stage_name(NVMTL_AIR_GATEWAY_STAGE_VERTEX), "vertex");
    CHECK_STR(nvmtl_air_strict_stage_name(NVMTL_AIR_GATEWAY_STAGE_FRAGMENT), "fragment");
    CHECK_EQ(nvmtl_air_strict_stage_from_name("kernel"), NVMTL_AIR_GATEWAY_STAGE_COMPUTE);
    CHECK_EQ(nvmtl_air_strict_stage_from_name("vertex"), NVMTL_AIR_GATEWAY_STAGE_VERTEX);
    CHECK_EQ(nvmtl_air_strict_stage_from_name("fragment"), NVMTL_AIR_GATEWAY_STAGE_FRAGMENT);
    CHECK_EQ(nvmtl_air_strict_stage_from_name("visible"), 0u);
    CHECK_EQ(nvmtl_air_strict_stage_from_name("mesh"), 0u);
    CHECK_EQ(nvmtl_air_strict_stage_from_name(NULL), 0u);

    nullarc_air_gateway_free(NULL);
    nvmtl_air_strict_result_free(NULL);
    CHECK_EQ(nullarc_air_gateway_status_str(NVMTL_AIR_GATEWAY_OK)[0], 'o');
    CHECK(nullarc_air_gateway_guard_reason_str(NVMTL_AIR_GATEWAY_GUARD_METADATA) != NULL);

    fixture_t fx; make_compute_scalar(&fx, "item318_cs");
    char k0[65], k1[65];
    CHECK_EQ(nullarc_air_gateway_cache_key(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                           "item318_cs", 0u, k0), NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(strlen(k0), 64u);
    CHECK_EQ(nullarc_air_gateway_cache_key(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                           "item318_cs", 0u, k1), NVMTL_AIR_GATEWAY_OK);
    CHECK(strcmp(k0, k1) != 0);
    CHECK_EQ(nullarc_air_gateway_cache_key_auto(fx.data, fx.size, 0u, k0),
             NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(strlen(k0), 64u);
    CHECK_EQ(nullarc_air_gateway_cache_key_auto(fx.data, fx.size, 1u, k1),
             NVMTL_AIR_GATEWAY_OK);
    CHECK(strcmp(k0, k1) != 0);
    CHECK_EQ(nullarc_air_gateway_cache_key_auto(NULL, 4u, 0u, k0),
             NVMTL_AIR_GATEWAY_ERR_ARG);

    nvmtl_air_gateway_result_t res;
    nvmtl_air_gateway_diag_t diag;
    CHECK_EQ(nullarc_air_gateway_bytes_to_text_auto(fx.data, fx.size, 0u, "x", NULL, 0u,
                                                    &res, &diag),
             NVMTL_AIR_GATEWAY_ERR_ARG);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text_auto(fx.data, fx.size, 1u, NULL, NULL, 0u,
                                                    &res, &diag),
             NVMTL_AIR_GATEWAY_ERR_ARG);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text_auto(fx.data, fx.size, 0u, NULL, NULL, 1u,
                                                    &res, &diag),
             NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_OPTIONS);
    CHECK(res.text == NULL);
    CHECK_EQ(diag.status, NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_OPTIONS);
}

static void test_cold_warm_and_cache(const char *root)
{
    char cdir[PATH_MAX], path[PATH_MAX];
    case_dir(root, "coldwarm", cdir, sizeof cdir);
    fixture_t compute, vs, ps, psz, psd, psb;
    make_compute_scalar(&compute, "item318_cs");
    make_vertex_pos(&vs, "item318_vs");
    make_frag_const(&ps, "item318_ps");
    make_frag_zero(&psz, "item318_psz");
    make_frag_data(&psd, "item318_psd");
    make_frag_buf(&psb, "item318_psb");

    fixture_t cbuf; make_compute_buf(&cbuf, "item318_cb");
    const struct { fixture_t *fx; uint32_t stage; const char *name; const char *golden; } cases[] = {
        { &compute, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "item318_cs", kGoldenCompute },
        { &cbuf, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "item318_cb", kGoldenComputeBuf },
        { &vs, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item318_vs", kGoldenVsPos },
        { &ps, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item318_ps", kGoldenPsConst },
        { &psz, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item318_psz", kGoldenPsZero },
        { &psd, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item318_psd", kGoldenPsData },
        { &psb, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item318_psb", kGoldenPsBuf },
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        nvmtl_air_strict_result_t cold, warm, warm2;
        reset_decoder_counts();
        CHECK_EQ(nvmtl_air_strict_air_to_text(cases[i].fx->data, cases[i].fx->size,
                                              cdir, 0u, &cold),
                 NVMTL_AIR_GATEWAY_OK);
        expect_strict_text(&cold, cases[i].golden);
        CHECK_EQ(cold.stage, cases[i].stage);
        CHECK_STR(cold.entry_name, cases[i].name);
        CHECK_EQ(cold.gw.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
        CHECK_EQ(cold.diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS);
        CHECK_EQ(cold.diag.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_STORED);
        CHECK_EQ(g_forbidden_calls, 0);
        CHECK(g_decode_calls + g_decode_ex_calls >= 1);
        CHECK_EQ(g_text_calls, 1);
        CHECK_EQ(nullarc_air_gateway_abi_version(), NVMTL_AIR_GATEWAY_ABI_VERSION);
        nvmtl_air_strict_result_free(&cold);
        CHECK(cold.gw.text == NULL && cold.entry_name[0] == 0 && cold.status == 0);
        { int nf=0, nt=0, no=0; CHECK_EQ(ns_stats(cdir, &nf, &nt, &no), 0); }

        /* Warm auto path: zero decoder/text calls, same text/identity. */
        reset_decoder_counts();
        CHECK_EQ(nvmtl_air_strict_air_to_text(cases[i].fx->data, cases[i].fx->size,
                                              cdir, 0u, &warm),
                 NVMTL_AIR_GATEWAY_OK);
        expect_strict_text(&warm, cases[i].golden);
        CHECK_EQ(warm.gw.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
        CHECK_EQ(warm.diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
        CHECK_EQ(g_decode_calls, 0);
        CHECK_EQ(g_decode_ex_calls, 0);
        CHECK_EQ(g_text_calls, 0);
        CHECK_EQ(g_forbidden_calls, 0);
        CHECK_EQ(warm.stage, cases[i].stage);
        CHECK_STR(warm.entry_name, cases[i].name);
        nvmtl_air_strict_result_free(&warm);

        /* Warm expected path also bypasses the decoder and checks identity. */
        reset_decoder_counts();
        CHECK_EQ(nvmtl_air_strict_air_to_text_expected(
                     cases[i].fx->data, cases[i].fx->size, cases[i].stage,
                     cases[i].name, cdir, 0u, &warm2),
                 NVMTL_AIR_GATEWAY_OK);
        expect_strict_text(&warm2, cases[i].golden);
        CHECK_EQ(warm2.gw.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
        CHECK_EQ(g_decode_calls, 0);
        CHECK_EQ(g_decode_ex_calls, 0);
        CHECK_EQ(g_text_calls, 0);
        nvmtl_air_strict_result_free(&warm2);
    }

    /* Wrapped container accepted on the production entry. */
    {
        fixture_t wrapped; wrap_fixture(&ps, &wrapped);
        nvmtl_air_strict_result_t res;
        CHECK_EQ(nvmtl_air_strict_air_to_text(wrapped.data, wrapped.size, NULL, 0u, &res),
                 NVMTL_AIR_GATEWAY_OK);
        expect_strict_text(&res, kGoldenPsConst);
        CHECK_EQ(g_forbidden_calls, 0);
        nvmtl_air_strict_result_free(&res);
    }

    /* Expected path cold on a fresh cache (no auto record). */
    {
        char c2[PATH_MAX];
        case_dir(root, "cold_expected", c2, sizeof c2);
        nvmtl_air_strict_result_t res;
        reset_decoder_counts();
        CHECK_EQ(nvmtl_air_strict_air_to_text_expected(
                     ps.data, ps.size, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                     "item318_ps", c2, 0u, &res),
                 NVMTL_AIR_GATEWAY_OK);
        expect_strict_text(&res, kGoldenPsConst);
        CHECK_EQ(res.gw.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
        CHECK_EQ(g_decode_ex_calls, 1);
        CHECK_EQ(g_text_calls, 1);
        CHECK_EQ(g_forbidden_calls, 0);
        nvmtl_air_strict_result_free(&res);
        reset_decoder_counts();
        CHECK_EQ(nvmtl_air_strict_air_to_text_expected(
                     ps.data, ps.size, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                     "item318_ps", c2, 0u, &res),
                 NVMTL_AIR_GATEWAY_OK);
        CHECK_EQ(res.gw.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
        CHECK_EQ(g_decode_calls, 0);
        CHECK_EQ(g_decode_ex_calls, 0);
        nvmtl_air_strict_result_free(&res);
        auto_path_for(c2, &ps, path, sizeof path);
        CHECK(file_exists(path));
    }

    /* Minimal strict gateway dylib-style dependency check: missing cache root
     * and disabled cache both still return correct cold text with zero
     * forbidden calls (no LLVM/air-opt/translator dependency). */
    {
        nvmtl_air_strict_result_t res;
        reset_decoder_counts();
        CHECK_EQ(nvmtl_air_strict_air_to_text(vs.data, vs.size,
                                              "/nonexistent/item318/cache", 0u, &res),
                 NVMTL_AIR_GATEWAY_OK);
        expect_strict_text(&res, kGoldenVsPos);
        CHECK_EQ(res.gw.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
        CHECK_EQ(res.diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_UNAVAILABLE);
        CHECK_EQ(res.diag.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_UNAVAILABLE);
        CHECK_EQ(g_forbidden_calls, 0);
        nvmtl_air_strict_result_free(&res);
        reset_decoder_counts();
        CHECK_EQ(nvmtl_air_strict_air_to_text(ps.data, ps.size, NULL, 0u, &res),
                 NVMTL_AIR_GATEWAY_OK);
        expect_strict_text(&res, kGoldenPsConst);
        CHECK_EQ(res.diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_DISABLED);
        CHECK_EQ(g_forbidden_calls, 0);
        nvmtl_air_strict_result_free(&res);
    }
}

static void test_corruption_and_legacy(const char *root)
{
    char cdir[PATH_MAX], nsp[PATH_MAX], path[PATH_MAX], v1[PATH_MAX];
    case_dir(root, "corrupt", cdir, sizeof cdir);
    fixture_t ps; make_frag_const(&ps, "item318_ps");
    nvmtl_air_strict_result_t res;
    CHECK_EQ(nvmtl_air_strict_air_to_text(ps.data, ps.size, cdir, 0u, &res),
             NVMTL_AIR_GATEWAY_OK);
    expect_strict_text(&res, kGoldenPsConst);
    nvmtl_air_strict_result_free(&res);
    auto_path_for(cdir, &ps, path, sizeof path);
    CHECK(file_exists(path));
    size_t orig_len = 0u;
    uint8_t *orig = read_file_mem(path, &orig_len);
    CHECK(orig != NULL && orig_len > 48u);

    /* Legacy sentinels: .cll leaf, a1 kind-3 NVC1 record, and old gateway v1. */
    unsigned char sha[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(ps.data, (CC_LONG)ps.size, sha);
    char hex[65];
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < 32u; i++) {
        hex[2u * i] = hx[sha[i] >> 4];
        hex[2u * i + 1u] = hx[sha[i] & 0x0fu];
    }
    hex[64] = 0;
    char cll1[PATH_MAX], cll2[PATH_MAX];
    snprintf(cll1, sizeof cll1, "%s/%s.u2.a1.cll", cdir, hex);
    snprintf(cll2, sizeof cll2, "%s/%s.u0.a1.cll", cdir, hex);
    const char *legacy_text = "legacy air text sentinel for item318\n";
    CHECK(write_file_mem(cll1, legacy_text, strlen(legacy_text)));
    const char *kind3 = "legacy kind3 sentinel\n";
    const size_t k3n = strlen(kind3);
    const size_t k3r = nvmtl_cache_encoded_size(k3n);
    uint8_t *k3rec = (uint8_t *)malloc(k3r);
    CHECK(k3rec != NULL);
    if (k3rec) {
        CHECK_EQ(nvmtl_cache_encode(k3rec, k3r, kind3, k3n, NVMTL_CACHE_KIND_AIR_TEXT), 0);
        CHECK(write_file_mem(cll2, k3rec, k3r));
        free(k3rec);
    }
    snprintf(nsp, sizeof nsp, "%s/%s", cdir, "air-cache-gateway-v1");
    CHECK_EQ(ensure_dir(nsp), 0);
    snprintf(v1, sizeof v1, "%s/legacy-v1.airgw", nsp);
    const char *v1sent = "legacy gateway v1 namespace sentinel\n";
    CHECK(write_file_mem(v1, v1sent, strlen(v1sent)));
    size_t l1n = 0, l2n = 0, v1n = 0;
    uint8_t *l1 = read_file_mem(cll1, &l1n);
    uint8_t *l2 = read_file_mem(cll2, &l2n);
    uint8_t *v1b = read_file_mem(v1, &v1n);
    CHECK(l1 && l2 && v1b);

    /* Corrupt auto cache record across payload/record mutations. */
    const struct { int mode; uint32_t want_reason; const char *label; } muts[] = {
        { 0, NVMTL_AIR_GATEWAY_CACHE_REASON_PAYLOAD_FORMAT, "payload magic" },
        { 1, NVMTL_AIR_GATEWAY_CACHE_REASON_PAYLOAD_FORMAT, "payload version" },
        { 2, NVMTL_AIR_GATEWAY_CACHE_REASON_PAYLOAD_FORMAT, "payload abi" },
        { 3, NVMTL_AIR_GATEWAY_CACHE_REASON_PAYLOAD_FORMAT, "payload reserved" },
        { 4, NVMTL_AIR_GATEWAY_CACHE_REASON_PAYLOAD_FORMAT, "payload text len" },
        { 5, NVMTL_AIR_GATEWAY_CACHE_REASON_IDENTITY, "decoder identity" },
        { 6, NVMTL_AIR_GATEWAY_CACHE_REASON_TEXT_FORMAT, "stage vs text format" },
        { 7, NVMTL_AIR_GATEWAY_CACHE_REASON_TEXT_FORMAT, "entry vs text format" },
        { 8, NVMTL_AIR_GATEWAY_CACHE_REASON_IDENTITY, "source sha" },
        { 9, NVMTL_AIR_GATEWAY_CACHE_REASON_TEXT_HASH, "text hash" },
        { 10, NVMTL_AIR_GATEWAY_CACHE_REASON_TEXT_HASH, "text byte" },
        { 11, NVMTL_AIR_GATEWAY_CACHE_REASON_TEXT_FORMAT, "text format" },
    };
    for (size_t i = 0; i < sizeof muts / sizeof muts[0]; i++) {
        CHECK(write_file_mem(path, orig, orig_len));
        size_t n = 0u;
        uint8_t *rec = read_file_mem(path, &n);
        CHECK(rec != NULL);
        if (!rec) continue;
        const uint8_t *pl = NULL; size_t plen = 0u;
        CHECK_EQ(nvmtl_cache_decode(rec, n, NVMTL_AIR_GATEWAY_MAX_PAYLOAD_BYTES,
                                    NVMTL_AIR_GATEWAY_RECORD_KIND, &pl, &plen), NVMTL_CACHE_OK);
        if (pl) {
            uint8_t *payload = (uint8_t *)malloc(plen);
            uint8_t *record = NULL;
            CHECK(payload != NULL);
            if (payload) {
                memcpy(payload, pl, plen);
                if (muts[i].mode == 0) payload[0] ^= 0xFFu;
                else if (muts[i].mode == 1) nvmtl_cache_put32(payload + 4, 1u);
                else if (muts[i].mode == 2) nvmtl_cache_put32(payload + 8, 1u);
                else if (muts[i].mode == 3) nvmtl_cache_put32(payload + 36, 1u);
                else if (muts[i].mode == 4) nvmtl_cache_put32(payload + 32, (uint32_t)plen);
                else if (muts[i].mode == 5) nvmtl_cache_put32(payload + 12, 0x00010002u);
                else if (muts[i].mode == 6) nvmtl_cache_put32(payload + 16, NVMTL_AIR_GATEWAY_STAGE_VERTEX);
                else if (muts[i].mode == 7) memcpy(payload + 104, "other", 5u);
                else if (muts[i].mode == 8) payload[40] ^= 0x5Au;
                else if (muts[i].mode == 9) payload[72] ^= 0x5Au;
                else if (muts[i].mode == 10) payload[NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES] ^= 0x01u;
                else if (muts[i].mode == 11) {
                    const size_t tlen = plen - NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES;
                    uint8_t *txt = payload + NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES;
                    for (size_t k = 0; k < tlen; k++) {
                        if (txt[k] == 'e') { txt[k] = 'E'; break; }
                    }
                    uint8_t tsha[32];
                    CC_SHA256(txt, (CC_LONG)tlen, tsha);
                    memcpy(payload + 72, tsha, 32u);
                }
                const size_t rl = nvmtl_cache_encoded_size(plen);
                record = (uint8_t *)malloc(rl);
                CHECK(record != NULL);
                if (record) {
                    CHECK_EQ(nvmtl_cache_encode(record, rl, payload, plen,
                                                NVMTL_AIR_GATEWAY_RECORD_KIND), 0);
                    CHECK(write_file_mem(path, record, rl));
                    free(record);
                }
                free(payload);
            }
        }
        free(rec);
        reset_decoder_counts();
        CHECK_EQ(nvmtl_air_strict_air_to_text(ps.data, ps.size, cdir, 0u, &res),
                 NVMTL_AIR_GATEWAY_OK);
        expect_strict_text(&res, kGoldenPsConst);
        CHECK_EQ(res.gw.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
        CHECK_EQ(res.diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_REJECTED);
        CHECK_EQ(res.diag.cache_reason, muts[i].want_reason);
        CHECK_EQ(res.diag.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_STORED);
        CHECK_EQ(g_decode_ex_calls, 1);
        CHECK_EQ(g_forbidden_calls, 0);
        nvmtl_air_strict_result_free(&res);
    }

    /* Truncated record and wrong kind are rejected/regenerated. */
    for (int mode = 0; mode < 3; mode++) {
        CHECK(write_file_mem(path, orig, orig_len));
        size_t n = 0u;
        uint8_t *rec = read_file_mem(path, &n);
        CHECK(rec != NULL && n > 48u);
        if (rec) {
            if (mode == 0) CHECK(write_file_mem(path, rec, 20u));
            else if (mode == 1) {
                const uint8_t *pl = NULL; size_t plen = 0u;
                if (nvmtl_cache_decode(rec, n, NVMTL_AIR_GATEWAY_MAX_PAYLOAD_BYTES,
                                       NVMTL_AIR_GATEWAY_RECORD_KIND, &pl, &plen) == NVMTL_CACHE_OK) {
                    const size_t rl = nvmtl_cache_encoded_size(plen);
                    uint8_t *bad = (uint8_t *)malloc(rl);
                    CHECK(bad != NULL);
                    if (bad) {
                        CHECK_EQ(nvmtl_cache_encode(bad, rl, pl, plen, NVMTL_CACHE_KIND_AIR_TEXT), 0);
                        CHECK(write_file_mem(path, bad, rl));
                        free(bad);
                    }
                }
            } else {
                uint8_t *big = (uint8_t *)calloc(1u, NVMTL_AIR_GATEWAY_MAX_RECORD_BYTES + 1u);
                CHECK(big != NULL);
                if (big) {
                    CHECK(write_file_mem(path, big, NVMTL_AIR_GATEWAY_MAX_RECORD_BYTES + 1u));
                    free(big);
                }
            }
            free(rec);
        }
        reset_decoder_counts();
        CHECK_EQ(nvmtl_air_strict_air_to_text(ps.data, ps.size, cdir, 0u, &res),
                 NVMTL_AIR_GATEWAY_OK);
        expect_strict_text(&res, kGoldenPsConst);
        CHECK_EQ(res.diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_REJECTED);
        CHECK_EQ(res.diag.cache_reason, NVMTL_AIR_GATEWAY_CACHE_REASON_RECORD_FORMAT);
        CHECK_EQ(g_decode_ex_calls, 1);
        nvmtl_air_strict_result_free(&res);
    }
    CHECK(write_file_mem(path, orig, orig_len));

    /* Warm hit still bypasses decoder after corruption recovery; legacy files untouched. */
    reset_decoder_counts();
    CHECK_EQ(nvmtl_air_strict_air_to_text(ps.data, ps.size, cdir, 0u, &res),
             NVMTL_AIR_GATEWAY_OK);
    expect_strict_text(&res, kGoldenPsConst);
    CHECK_EQ(res.gw.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
    CHECK_EQ(g_decode_ex_calls, 0);
    nvmtl_air_strict_result_free(&res);
    size_t n1 = 0, n2 = 0, n3 = 0;
    uint8_t *c1 = read_file_mem(cll1, &n1);
    uint8_t *c2 = read_file_mem(cll2, &n2);
    uint8_t *c3 = read_file_mem(v1, &n3);
    CHECK(c1 && c2 && c3);
    if (c1 && l1) CHECK(n1 == l1n && memcmp(c1, l1, n1) == 0);
    if (c2 && l2) CHECK(n2 == l2n && memcmp(c2, l2, n2) == 0);
    if (c3 && v1b) CHECK(n3 == v1n && memcmp(c3, v1b, n3) == 0);
    free(c1); free(c2); free(c3); free(l1); free(l2); free(v1b); free(orig);
}

static void test_unsupported(const char *root)
{
    char cdir[PATH_MAX];
    case_dir(root, "unsupported", cdir, sizeof cdir);
    nvmtl_air_strict_result_t res;
    fixture_t fx;

    /* Wrong expected stage/name on fresh cache: refuse and write nothing. */
    make_frag_const(&fx, "item318_ps");
    reset_decoder_counts();
    CHECK_EQ(nvmtl_air_strict_air_to_text_expected(
                 fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                 "item318_ps", cdir, 0u, &res),
             NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(res.diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_STAGE);
    CHECK(res.gw.text == NULL);
    nvmtl_air_strict_result_free(&res);
    CHECK_EQ(nvmtl_air_strict_air_to_text_expected(
                 fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                 "wrong_name", cdir, 0u, &res),
             NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(res.diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_ENTRY_MISMATCH);
    nvmtl_air_strict_result_free(&res);
    { int nf=0, nt=0, no=0; CHECK_EQ(ns_stats(cdir, &nf, &nt, &no), 0); }

    struct { fixture_t fx; uint32_t stage; const char *entry; int status; uint32_t reason; const char *label; } bad[24];
    memset(bad, 0, sizeof bad);
    int nbad = 0;

    make_vertex_void(&bad[nbad].fx, "item318_vvoid");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_VERTEX;
    bad[nbad].entry = "item318_vvoid"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_RETURN; bad[nbad].label = "vertex void return"; nbad++;

    make_frag_void(&bad[nbad].fx, "item318_fvoid");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "item318_fvoid"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_RETURN; bad[nbad].label = "fragment void return"; nbad++;

    make_frag_rt_variant(&bad[nbad].fx, "item318_rt1", 1, "float4", 0, 0);
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "item318_rt1"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_METADATA; bad[nbad].label = "fragment RT1"; nbad++;

    make_frag_rt_variant(&bad[nbad].fx, "item318_depth", 0, "float4", 0, 1);
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "item318_depth"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_METADATA; bad[nbad].label = "fragment depth output"; nbad++;

    make_frag_rt_variant(&bad[nbad].fx, "item318_uintout", 0, "uint", 0, 0);
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "item318_uintout"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_METADATA; bad[nbad].label = "fragment non-float4 output"; nbad++;

    make_frag_rt_variant(&bad[nbad].fx, "item318_multi", 0, "float4", 1, 0);
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "item318_multi"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_METADATA; bad[nbad].label = "fragment multi output"; nbad++;

    make_frag_buf_variant(&bad[nbad].fx, "item318_bsize", 2, 1, 8, 8, "float4");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "item318_bsize"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_METADATA; bad[nbad].label = "fragment buffer size8"; nbad++;

    make_frag_buf_variant(&bad[nbad].fx, "item318_balign", 2, 1, 16, 8, "float4");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "item318_balign"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_METADATA; bad[nbad].label = "fragment buffer align8"; nbad++;

    make_frag_buf_variant(&bad[nbad].fx, "item318_bcount", 2, 2, 16, 16, "float4");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "item318_bcount"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_METADATA; bad[nbad].label = "fragment buffer count2"; nbad++;

    make_frag_buf_variant(&bad[nbad].fx, "item318_btyp", 2, 1, 16, 16, "uint");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "item318_btyp"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_METADATA; bad[nbad].label = "fragment buffer uint"; nbad++;

    make_frag_scalar_arg(&bad[nbad].fx, "item318_fscalar");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "item318_fscalar"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_TYPE; bad[nbad].label = "fragment scalar arg"; nbad++;

    make_frag_extra_md(&bad[nbad].fx, "item318_extra");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "item318_extra"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_METADATA; bad[nbad].label = "fragment extra metadata"; nbad++;

    make_frag_bad_type(&bad[nbad].fx, "item318_intvec", 0);
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "item318_intvec"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_RETURN; bad[nbad].label = "fragment int4 return"; nbad++;

    make_frag_bad_type(&bad[nbad].fx, "item318_f32ret", 1);
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "item318_f32ret"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_RETURN; bad[nbad].label = "fragment f32 return"; nbad++;

    make_frag_bad_type(&bad[nbad].fx, "item318_vec2", 2);
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "item318_vec2"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_RETURN; bad[nbad].label = "fragment vec2 return"; nbad++;

    make_frag_const(&bad[nbad].fx, "item318_ps");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_VERTEX;
    bad[nbad].entry = "item318_ps"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_STAGE; bad[nbad].label = "PS as vertex"; nbad++;

    make_vertex_pos(&bad[nbad].fx, "item318_vs");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "item318_vs"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_STAGE; bad[nbad].label = "VS as fragment"; nbad++;

    make_vertex_pos(&bad[nbad].fx, "item318_vs");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_VERTEX;
    bad[nbad].entry = "item318_other"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_ENTRY_MISMATCH; bad[nbad].label = "VS entry mismatch"; nbad++;

    for (int i = 0; i < nbad; i++) {
        reset_decoder_counts();
        CHECK_EQ(nvmtl_air_strict_air_to_text_expected(
                     bad[i].fx.data, bad[i].fx.size, bad[i].stage, bad[i].entry,
                     cdir, 0u, &res), bad[i].status);
        g_checks++;
        if (res.diag.guard_reason != bad[i].reason) {
            fprintf(stderr, "FAIL guard %s: reason=%u expected=%u (%s)\n", bad[i].label,
                    res.diag.guard_reason, bad[i].reason,
                    nullarc_air_gateway_guard_reason_str((int)res.diag.guard_reason));
            g_failures++;
        }
        CHECK(res.gw.text == NULL);
        CHECK_EQ(res.gw.text_len, 0u);
        CHECK_EQ(g_forbidden_calls, 0);
        nvmtl_air_strict_result_free(&res);
    }
    /* No refused input created a cache record or namespace. */
    {
        char ns[PATH_MAX];
        snprintf(ns, sizeof ns, "%s/%s", cdir, NVMTL_AIR_GATEWAY_CACHE_NAMESPACE);
        struct stat st;
        CHECK(stat(ns, &st) != 0 && errno == ENOENT);
    }

    /* Decoder/container refusals. */
    reset_decoder_counts();
    make_call_instruction(&fx, "item318_call");
    CHECK_EQ(nvmtl_air_strict_air_to_text(fx.data, fx.size, cdir, 0u, &res),
             NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK_EQ(res.diag.decode_status, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    CHECK(res.gw.text == NULL);
    nvmtl_air_strict_result_free(&res);

    fixture_t good; make_frag_const(&good, "item318_ps");
    fixture_t trunc = good; trunc.size -= 3u;
    CHECK_EQ(nvmtl_air_strict_air_to_text(trunc.data, trunc.size, cdir, 0u, &res),
             NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK(res.gw.text == NULL);
    nvmtl_air_strict_result_free(&res);

    for (size_t n = 0; n <= 3u; n++) {
        const uint8_t junk[4] = { 0u, 0u, 0u, 0u };
        CHECK_EQ(nvmtl_air_strict_air_to_text(junk, n, cdir, 0u, &res),
                 NVMTL_AIR_GATEWAY_ERR_CONTAINER);
        CHECK(res.gw.text == NULL);
        nvmtl_air_strict_result_free(&res);
    }
    const uint32_t badmagic[1] = { 0u };
    CHECK_EQ(nvmtl_air_strict_air_to_text((const uint8_t *)badmagic, 4u, cdir, 0u, &res),
             NVMTL_AIR_GATEWAY_ERR_CONTAINER);
    nvmtl_air_strict_result_free(&res);
    CHECK_EQ(nvmtl_air_strict_air_to_text(good.data,
                                          (size_t)NVMTL_AIR_GATEWAY_MAX_INPUT_BYTES + 1u,
                                          cdir, 0u, &res),
             NVMTL_AIR_GATEWAY_ERR_OVERSIZE);
    CHECK(res.gw.text == NULL);
    nvmtl_air_strict_result_free(&res);
    CHECK_EQ(nvmtl_air_strict_air_to_text(good.data, good.size, cdir, 0u, &res),
             NVMTL_AIR_GATEWAY_OK);
    expect_strict_text(&res, kGoldenPsConst);
    nvmtl_air_strict_result_free(&res);
    CHECK_EQ(g_forbidden_calls, 0);
}

static void test_bypass_fail_closed(const char *root)
{
    char cdir[PATH_MAX];
    case_dir(root, "bypass", cdir, sizeof cdir);
    fixture_t ps, vs, compute;
    make_frag_const(&ps, "item318_ps");
    make_vertex_pos(&vs, "item318_vs");
    make_compute_scalar(&compute, "item318_cs");
    nvmtl_air_strict_result_t res;

    reset_decoder_counts();
    CHECK_EQ(nvmtl_air_strict_air_to_text(ps.data, ps.size, cdir, 0u, &res),
             NVMTL_AIR_GATEWAY_OK);
    expect_strict_text(&res, kGoldenPsConst);
    CHECK_EQ(g_decode_ex_calls, 1);
    nvmtl_air_strict_result_free(&res);

    /* Injected decoder failure: warm hits still succeed; a new cold input
       fails closed with no output and no fallback/cache record. */
    g_decode_fail = 1;
    g_decode_calls = 0; g_decode_ex_calls = 0; g_text_calls = 0;
    CHECK_EQ(nvmtl_air_strict_air_to_text(ps.data, ps.size, cdir, 0u, &res),
             NVMTL_AIR_GATEWAY_OK);
    expect_strict_text(&res, kGoldenPsConst);
    CHECK_EQ(res.gw.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
    CHECK_EQ(g_decode_ex_calls, 0);
    CHECK_EQ(g_text_calls, 0);
    nvmtl_air_strict_result_free(&res);
    CHECK_EQ(nvmtl_air_strict_air_to_text(vs.data, vs.size, cdir, 0u, &res),
             NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK(res.gw.text == NULL);
    CHECK_EQ(res.diag.decode_status, NVMTL_AIR_DECODE_ERR_MALFORMED);
    nvmtl_air_strict_result_free(&res);
    CHECK_EQ(nvmtl_air_strict_air_to_text_expected(compute.data, compute.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                                   "item318_cs", cdir, 0u, &res),
             NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK(res.gw.text == NULL);
    nvmtl_air_strict_result_free(&res);
    g_decode_fail = 0;
    CHECK_EQ(g_forbidden_calls, 0);

    /* Warm hit still works; unsupported stage refuses without calling decoder. */
    reset_decoder_counts();
    CHECK_EQ(nvmtl_air_strict_air_to_text(vs.data, vs.size, cdir, 0u, &res),
             NVMTL_AIR_GATEWAY_OK);
    expect_strict_text(&res, kGoldenVsPos);
    CHECK_EQ(res.gw.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
    nvmtl_air_strict_result_free(&res);
    reset_decoder_counts();
    CHECK_EQ(nvmtl_air_strict_air_to_text_expected(ps.data, ps.size, 99u,
                                                   "item318_ps", cdir, 0u, &res),
             NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_STAGE);
    CHECK_EQ(g_decode_calls, 0);
    CHECK_EQ(g_decode_ex_calls, 0);
    nvmtl_air_strict_result_free(&res);
}

#ifndef ITEM318_NO_FRONTEND
/* ---- optional real Mesa frontend compile / ISA / ABI parity ---- */

/* Counting wrappers around the real production native compiler boundary.
 * nvmtl_air_strict_compile.c is compiled with these two names renamed. */
static int g_dlopen_calls;
static int g_dlopen_forbidden;
static char g_last_dlopen[PATH_MAX];

void *test_dlopen(const char *path, int flags);
void *test_dlsym(void *handle, const char *sym);

void *test_dlopen(const char *path, int flags)
{
    g_dlopen_calls++;
    if (path) {
        size_t n = strlen(path);
        if (n >= sizeof g_last_dlopen) n = sizeof g_last_dlopen - 1u;
        memcpy(g_last_dlopen, path, n);
        g_last_dlopen[n] = 0;
        static const char *const bad[] = {
            "libLLVM", "air-runtime", "air-opt", "libnvmtl_translate", "translate",
            "libvulkan", "vulkan", "libvk_swiftshader", "libvkd3d", "libnvk"
        };
        for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
            if (strstr(path, bad[i]) != NULL) { g_dlopen_forbidden++; g_forbidden_calls++; }
    }
    return dlopen(path, flags);
}

void *test_dlsym(void *handle, const char *sym)
{
    return dlsym(handle, sym);
}

static int g_nc_compute_calls;
static int g_nc_graphics_calls;
int test_nir_compile_ex(const char *ll, const nvmtl_air_nir_opts *opts,
                        const nullarc_air_nir_fc_spec_t *fc_specs, uint32_t fc_spec_count,
                        const char *fc_spec_str, nvmtl_air_nir_compiled *out,
                        char *err, size_t err_len);
int test_nir_compile_graphics_ex(const char *ll, const nvmtl_air_nir_graphics_opts *opts,
                                 const nullarc_air_nir_fc_spec_t *fc_specs, uint32_t fc_spec_count,
                                 const char *fc_spec_str, nullarc_air_nir_graphics_result_t *out,
                                 char *err, size_t err_len);

int test_nir_compile_ex(const char *ll, const nvmtl_air_nir_opts *opts,
                        const nullarc_air_nir_fc_spec_t *fc_specs, uint32_t fc_spec_count,
                        const char *fc_spec_str, nvmtl_air_nir_compiled *out,
                        char *err, size_t err_len)
{
    g_nc_compute_calls++;
    return nvmtl_air_nir_compile_ex(ll, opts, fc_specs, fc_spec_count, fc_spec_str,
                                    out, err, err_len);
}

int test_nir_compile_graphics_ex(const char *ll, const nvmtl_air_nir_graphics_opts *opts,
                                 const nullarc_air_nir_fc_spec_t *fc_specs, uint32_t fc_spec_count,
                                 const char *fc_spec_str, nullarc_air_nir_graphics_result_t *out,
                                 char *err, size_t err_len)
{
    g_nc_graphics_calls++;
    return nvmtl_air_nir_compile_graphics_ex(ll, opts, fc_specs, fc_spec_count,
                                             fc_spec_str, out, err, err_len);
}

static void set_native_compile_env(const char *dylib_path)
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
    unsetenv("NVMTL_COMPUTE_BACKEND");
    unsetenv("NVMTL_AIR_COMPILER");
    unsetenv("NVMTL_AIR_GRAPHICS_COMPILER");
    if (dylib_path) setenv("NVMTL_AIR_NIR_DYLIB", dylib_path, 1);
    else unsetenv("NVMTL_AIR_NIR_DYLIB");
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    g_nc_compute_calls = 0;
    g_nc_graphics_calls = 0;
    g_dlopen_calls = 0;
    g_dlopen_forbidden = 0;
    g_last_dlopen[0] = 0;
}

static void test_strict_compile(const char *root, const char *dylib_path)
{
    char cdir[PATH_MAX], path[PATH_MAX], missing[PATH_MAX];
    case_dir(root, "strict_compile", cdir, sizeof cdir);
    snprintf(missing, sizeof missing, "%s/no-such-native-frontend.dylib", root);
    nvmtl_air_strict_compile_result_t cr;
    fixture_t compute, cbuf, vs, ps, psz, psd, psb, bad;
    make_compute_scalar(&compute, "item318_cs");
    make_compute_buf(&cbuf, "item318_cb");
    make_vertex_pos(&vs, "item318_vs");
    make_frag_const(&ps, "item318_ps");
    make_frag_zero(&psz, "item318_psz");
    make_frag_data(&psd, "item318_psd");
    make_frag_buf(&psb, "item318_psb");
    make_frag_void(&bad, "item318_fvoid");

    /* Missing native compiler (missing dylib): refuse without translator/LLVM fallback. */
    {
        char mdir[PATH_MAX];
        case_dir(root, "strict_compile_missing", mdir, sizeof mdir);
        set_native_compile_env(missing);
        reset_decoder_counts();
        g_forbidden_calls = 0;
        int rc = nvmtl_air_strict_compile_expected(compute.data, compute.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                                   "item318_cs", mdir, 0u, &cr);
        CHECK(rc != NVMTL_AIR_GATEWAY_OK);
        CHECK_EQ(cr.text.status, NVMTL_AIR_GATEWAY_OK);
        CHECK(cr.native_status != NVMTL_AIR_NIR_OK);
        CHECK(cr.native_error[0] != 0);
        CHECK(cr.compute.isa == NULL && cr.graphics.isa == NULL);
        CHECK_EQ(g_forbidden_calls, 0);
        CHECK_EQ(g_dlopen_forbidden, 0);
        CHECK(g_dlopen_calls >= 1);
        CHECK_EQ(g_nc_compute_calls, 1);
        nvmtl_air_strict_compile_result_free(&cr);
        CHECK_EQ(cr.status, 0);
        CHECK_EQ(cr.text.status, 0);
    }

    /* Default compatibility: without the strict scope the existing native
     * opt-in gates still return NOT_SELECTED and never dlopen. */
    {
        set_native_compile_env(dylib_path);
        nvmtl_air_nir_graphics_opts gopts;
        memset(&gopts, 0, sizeof gopts);
        gopts.stage = NULLARC_AIR_NIR_STAGE_FRAGMENT;
        gopts.wave_size = 32u;
        nullarc_air_nir_graphics_result_t gres;
        char gerr[NULLARC_AIR_NIR_DIAG_MAX];
        gerr[0] = 0;
        memset(&gres, 0, sizeof gres);
        reset_decoder_counts();
        g_forbidden_calls = 0;
        int nrc = nvmtl_air_nir_compile_graphics_ex("define void @x() { ret void }",
                                                    &gopts, NULL, 0u, NULL,
                                                    &gres, gerr, sizeof gerr);
        CHECK_EQ(nrc, NVMTL_AIR_NIR_ERR_NOT_SELECTED);
        CHECK(gres.isa == NULL);
        CHECK_EQ(g_forbidden_calls, 0);
        CHECK_EQ(g_dlopen_calls, 0);
    }

    if (!dylib_path || !dylib_path[0]) {
        printf("test_item318_air_strict_loader: SKIP strict native compile success checks "
               "(no built libnullarc_air_nir.dylib passed; missing/refused compiler checks ran)\n");
        return;
    }

    /* Real native compiler success paths: compute + constant VS/PS, cold then warm. */
    set_native_compile_env(dylib_path);
    struct { fixture_t *fx; uint32_t stage; const char *name; int kind; } cases[] = {
        { &compute, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "item318_cs", NVMTL_AIR_STRICT_NATIVE_COMPUTE },
        { &cbuf, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "item318_cb", NVMTL_AIR_STRICT_NATIVE_COMPUTE },
        { &vs, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "item318_vs", NVMTL_AIR_STRICT_NATIVE_GRAPHICS },
        { &ps, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item318_ps", NVMTL_AIR_STRICT_NATIVE_GRAPHICS },
        { &psz, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item318_psz", NVMTL_AIR_STRICT_NATIVE_GRAPHICS },
        { &psd, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item318_psd", NVMTL_AIR_STRICT_NATIVE_GRAPHICS },
        { &psb, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT, "item318_psb", NVMTL_AIR_STRICT_NATIVE_GRAPHICS },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char d[PATH_MAX];
        char tag[64];
        snprintf(tag, sizeof tag, "compile_%s", cases[i].name);
        case_dir(root, tag, d, sizeof d);
        set_native_compile_env(dylib_path);
        reset_decoder_counts();
        g_forbidden_calls = 0;
        int rc = nvmtl_air_strict_compile_expected(
            cases[i].fx->data, cases[i].fx->size, cases[i].stage, cases[i].name,
            d, 0u, &cr);
        CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
        CHECK_EQ(cr.status, NVMTL_AIR_GATEWAY_OK);
        CHECK_EQ(cr.text.status, NVMTL_AIR_GATEWAY_OK);
        CHECK_EQ(cr.text.gw.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
        CHECK_EQ(cr.native_kind, (uint32_t)cases[i].kind);
        CHECK_EQ(cr.native_status, NVMTL_AIR_NIR_OK);
        CHECK_STR(cr.native_error, "");
        CHECK_EQ(g_forbidden_calls, 0);
        CHECK_EQ(g_dlopen_forbidden, 0);
        CHECK_EQ(g_dlopen_calls, 1);
        CHECK_HAS(g_last_dlopen, "libnullarc_air_nir.dylib");
        if (cases[i].kind == NVMTL_AIR_STRICT_NATIVE_COMPUTE) {
            CHECK_EQ(g_nc_compute_calls, 1);
            CHECK_EQ(g_nc_graphics_calls, 0);
            CHECK(cr.compute.isa != NULL && cr.compute.isa_bytes >= 4u);
            CHECK_EQ(cr.compute.wave_size, 32u);
            CHECK_EQ(cr.compute.layout_valid, 1u);
            if (cases[i].fx == &compute) {
                CHECK_EQ(cr.compute.n_scalars, 1u);
                CHECK_EQ(cr.compute.n_buffers, 0u);
                CHECK_EQ(cr.compute.scalar_binding[0], 0u);
                CHECK_EQ(cr.compute.scalar_bytes[0], 4u);
            } else {
                CHECK_EQ(cr.compute.n_buffers, 1u);
                CHECK_EQ(cr.compute.n_scalars, 0u);
                CHECK_EQ(cr.compute.user_sgpr_count, 2u);
                CHECK_EQ(cr.compute.buffer_binding[0], 0u);
                CHECK_EQ(cr.compute.buffer_type_size[0], 4u);
                CHECK_EQ(cr.compute.buffer_type_align[0], 4u);
                CHECK_EQ(cr.compute.arg_slots[0].kind, NULLARC_AIR_NIR_SLOT_BUFFER);
                CHECK_EQ(cr.compute.arg_slots[0].offset, 0u);
                CHECK_EQ(cr.compute.arg_slots[0].size, 2u);
            }
        } else {
            CHECK_EQ(g_nc_graphics_calls, 1);
            CHECK_EQ(g_nc_compute_calls, 0);
            CHECK(cr.graphics.isa != NULL && cr.graphics.isa_bytes >= 4u);
            CHECK_EQ(cr.graphics.wave_size, 32u);
            CHECK_EQ(cr.graphics.reason, NULLARC_AIR_NIR_GFX_REASON_OK);
            CHECK_EQ(cr.graphics.num_outputs, 1u);
            CHECK_EQ(cr.graphics.arg_abi, NULLARC_AIR_NIR_LAYOUT_DIRECT);
            if (cases[i].stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX) {
                CHECK_EQ(cr.graphics.n_buffers, 0u);
                CHECK_EQ(cr.graphics.user_sgprs, 0u);
                CHECK(cr.graphics.spi_shader_pos_format != 0u);
            } else {
                CHECK_EQ(cr.graphics.spi_shader_col_format, 4u);
                CHECK_EQ(cr.graphics.cb_shader_mask, 0xFu);
            }
        }
        uint8_t *blob = NULL; size_t blob_len = 0u;
        CHECK_EQ(nvmtl_air_strict_compile_serialize(&cr, &blob, &blob_len), 0);
        CHECK(blob != NULL && blob_len > NVMTL_AIR_STRICT_COMPILE_HEADER_BYTES);
        if (blob && blob_len >= NVMTL_AIR_STRICT_COMPILE_HEADER_BYTES) {
            CHECK_EQ(memcmp(blob, "NVSC", 4), 0);
            CHECK_EQ(blob[4], NVMTL_AIR_STRICT_COMPILE_VERSION);
            CHECK_EQ(nvmtl_cache_get32(blob + 8u), cases[i].stage);
            CHECK_EQ(nvmtl_cache_get32(blob + 12u), (uint32_t)cases[i].kind);
            size_t isa_len = (cases[i].kind == NVMTL_AIR_STRICT_NATIVE_COMPUTE)
                                 ? cr.compute.isa_bytes : cr.graphics.isa_bytes;
            CHECK_EQ(nvmtl_cache_get64(blob + 24u), (uint64_t)isa_len);
            const uint8_t *isa = (cases[i].kind == NVMTL_AIR_STRICT_NATIVE_COMPUTE)
                                     ? cr.compute.isa : cr.graphics.isa;
            CHECK(isa != NULL && blob_len > NVMTL_AIR_STRICT_COMPILE_HEADER_BYTES + isa_len);
            if (isa && blob_len >= NVMTL_AIR_STRICT_COMPILE_HEADER_BYTES + isa_len)
                CHECK(memcmp(blob + blob_len - isa_len, isa, isa_len) == 0);
        }
        free(blob);

        reset_decoder_counts();
        g_nc_compute_calls = 0; g_nc_graphics_calls = 0;
        nvmtl_air_strict_compile_result_t warm;
        rc = nvmtl_air_strict_compile_expected(
            cases[i].fx->data, cases[i].fx->size, cases[i].stage, cases[i].name,
            d, 0u, &warm);
        CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
        CHECK_EQ(warm.text.gw.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
        CHECK_EQ(g_decode_calls, 0);
        CHECK_EQ(g_decode_ex_calls, 0);
        CHECK_EQ(g_text_calls, 0);
        CHECK_EQ(g_forbidden_calls, 0);
        CHECK_EQ(g_dlopen_forbidden, 0);
        if (cases[i].kind == NVMTL_AIR_STRICT_NATIVE_COMPUTE) {
            CHECK_EQ(g_nc_compute_calls, 1);
            CHECK_EQ(warm.compute.isa_bytes, cr.compute.isa_bytes);
            if (warm.compute.isa && cr.compute.isa && warm.compute.isa_bytes == cr.compute.isa_bytes)
                CHECK(memcmp(warm.compute.isa, cr.compute.isa, cr.compute.isa_bytes) == 0);
            CHECK_EQ(warm.compute.rsrc1, cr.compute.rsrc1);
        } else {
            CHECK_EQ(g_nc_graphics_calls, 1);
            CHECK_EQ(warm.graphics.isa_bytes, cr.graphics.isa_bytes);
            if (warm.graphics.isa && cr.graphics.isa && warm.graphics.isa_bytes == cr.graphics.isa_bytes)
                CHECK(memcmp(warm.graphics.isa, cr.graphics.isa, cr.graphics.isa_bytes) == 0);
            CHECK_EQ(warm.graphics.rsrc1, cr.graphics.rsrc1);
        }
        nvmtl_air_strict_compile_result_free(&warm);
        nvmtl_air_strict_compile_result_free(&cr);
    }

    /* Corrupt auto gateway record: rejected/regenerated and native compile still succeeds. */
    {
        char d[PATH_MAX];
        case_dir(root, "compile_corrupt", d, sizeof d);
        set_native_compile_env(dylib_path);
        reset_decoder_counts();
        CHECK_EQ(nvmtl_air_strict_compile_expected(ps.data, ps.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                                   "item318_ps", d, 0u, &cr),
                 NVMTL_AIR_GATEWAY_OK);
        nvmtl_air_strict_compile_result_free(&cr);
        auto_path_for(d, &ps, path, sizeof path);
        CHECK(write_file_mem(path, "junk", 4u));
        reset_decoder_counts();
        g_nc_graphics_calls = 0;
        g_forbidden_calls = 0;
        int rc = nvmtl_air_strict_compile_expected(ps.data, ps.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                                   "item318_ps", d, 0u, &cr);
        CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
        CHECK_EQ(cr.text.diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_REJECTED);
        CHECK_EQ(cr.text.gw.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
        CHECK_EQ(g_nc_graphics_calls, 1);
        CHECK_EQ(g_forbidden_calls, 0);
        CHECK_EQ(g_dlopen_forbidden, 0);
        CHECK(cr.graphics.isa != NULL && cr.graphics.isa_bytes >= 4u);
        nvmtl_air_strict_compile_result_free(&cr);
    }

    /* Unsupported guarded input refuses before native compile (no fallback). */
    {
        char d[PATH_MAX];
        case_dir(root, "compile_unsupported", d, sizeof d);
        set_native_compile_env(dylib_path);
        reset_decoder_counts();
        g_nc_compute_calls = 0; g_nc_graphics_calls = 0;
        g_forbidden_calls = 0;
        int rc = nvmtl_air_strict_compile_expected(bad.data, bad.size,
                                                   NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                                   "item318_fvoid", d, 0u, &cr);
        CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_GUARD);
        CHECK_EQ(cr.text.diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_RETURN);
        CHECK_EQ(g_nc_graphics_calls, 0);
        CHECK_EQ(g_nc_compute_calls, 0);
        CHECK_EQ(g_forbidden_calls, 0);
        nvmtl_air_strict_compile_result_free(&cr);
    }
    set_native_compile_env(dylib_path);
}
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

static unsigned long long fnv1a(const uint8_t *p, size_t n)
{
    unsigned long long h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) {
        h ^= (unsigned long long)p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static int isa_trivial(const uint8_t *isa, size_t bytes)
{
    if (!isa || bytes < 4u || (bytes % 4u) != 0u) return 0;
    uint32_t last = 0;
    memcpy(&last, isa + bytes - 4u, 4u);
    return last == 0xBFB00000u;
}

static int compile_compute_text(const char *text, nvmtl_air_nir_compiled *out,
                                char *err, size_t err_len)
{
    nvmtl_air_nir_opts opts;
    memset(&opts, 0, sizeof opts);
    opts.stage = 1u; opts.wave_size = 32u;
    opts.tg[0] = 1u; opts.tg[1] = 1u; opts.tg[2] = 1u;
    opts.flags = 0u;
    memset(out, 0, sizeof *out);
    if (err && err_len) err[0] = 0;
    return nvmtl_air_nir_compile(text, &opts, out, err, err_len);
}

static int compile_graphics_text(const char *text, uint32_t stage,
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

static void test_frontend_compile(const char *root, const char *dylib_path)
{
    if (!dylib_path || !dylib_path[0]) {
        printf("test_item318_air_strict_loader: SKIP frontend compile checks "
               "(no built libnullarc_air_nir.dylib passed; production/gateway checks still ran)\n");
        return;
    }
    set_frontend_env(dylib_path);
    char cdir[PATH_MAX];
    case_dir(root, "frontend", cdir, sizeof cdir);
    char ev = getenv("ITEM318_EVIDENCE") != NULL;

    /* Compute cold/warm parity against the independent golden text. */
    {
        fixture_t fx; make_compute_scalar(&fx, "item318_cs");
        nvmtl_air_strict_result_t cold, warm;
        CHECK_EQ(nvmtl_air_strict_air_to_text(fx.data, fx.size, cdir, 0u, &cold),
                 NVMTL_AIR_GATEWAY_OK);
        CHECK_EQ(nvmtl_air_strict_air_to_text(fx.data, fx.size, cdir, 0u, &warm),
                 NVMTL_AIR_GATEWAY_OK);
        expect_strict_text(&cold, kGoldenCompute);
        expect_strict_text(&warm, kGoldenCompute);
        nvmtl_air_nir_compiled c1, c2, g;
        char cerr[512];
        CHECK_EQ(compile_compute_text(cold.gw.text, &c1, cerr, sizeof cerr), NVMTL_AIR_NIR_OK);
        CHECK_STR(cerr, "");
        CHECK_EQ(compile_compute_text(warm.gw.text, &c2, cerr, sizeof cerr), NVMTL_AIR_NIR_OK);
        CHECK_EQ(compile_compute_text(kGoldenCompute, &g, cerr, sizeof cerr), NVMTL_AIR_NIR_OK);
        CHECK_STR(cerr, "");
        CHECK(isa_trivial(c1.isa, c1.isa_bytes));
        CHECK_EQ(c1.isa_bytes, g.isa_bytes);
        CHECK_EQ(c1.instructions, g.instructions);
        CHECK_EQ(c1.wave_size, 32u);
        CHECK_EQ(c1.arg_abi, NULLARC_AIR_NIR_LAYOUT_DIRECT);
        CHECK_EQ(c1.n_buffers, 0u);
        CHECK_EQ(c1.n_scalars, 1u);
        CHECK_EQ(c1.user_sgpr_count, 1u);
        CHECK_EQ(c1.scalar_binding[0], 0u);
        CHECK_EQ(c1.scalar_bytes[0], 4u);
        CHECK_EQ(c1.layout_valid, 1u);
        CHECK_EQ(c2.isa_bytes, c1.isa_bytes);
        if (c1.isa && c2.isa && c1.isa_bytes == c2.isa_bytes)
            CHECK(memcmp(c1.isa, c2.isa, c1.isa_bytes) == 0);
        CHECK_EQ(c1.isa_bytes, c2.isa_bytes);
        CHECK_EQ(c1.rsrc1, g.rsrc1);
        CHECK_EQ(c1.rsrc2, g.rsrc2);
        if (ev) {
            printf("EVIDENCE item318_cs stage=compute isa_bytes=%zu isa_fnv=%016llx "
                   "golden_fnv=%016llx inst=%u rsrc1=0x%08X rsrc2=0x%08X user_sgprs=%u "
                   "buffers=%u scalars=%u arg_abi=%u\n",
                   c1.isa_bytes, fnv1a(c1.isa, c1.isa_bytes),
                   fnv1a(g.isa, g.isa_bytes), c1.instructions, c1.rsrc1, c1.rsrc2,
                   c1.user_sgpr_count, c1.n_buffers, c1.n_scalars, c1.arg_abi);
        }
        nvmtl_air_nir_compiled_free(&c1);
        nvmtl_air_nir_compiled_free(&c2);
        nvmtl_air_nir_compiled_free(&g);
        nvmtl_air_strict_result_free(&cold);
        nvmtl_air_strict_result_free(&warm);
    }

    /* Compute buffer fixture: existing compute path with one uint 4/4 buffer. */
    {
        fixture_t fx; make_compute_buf(&fx, "item318_cb");
        nvmtl_air_strict_result_t cold, warm;
        CHECK_EQ(nvmtl_air_strict_air_to_text_expected(fx.data, fx.size,
                                                       NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                                       "item318_cb", cdir, 0u, &cold),
                 NVMTL_AIR_GATEWAY_OK);
        CHECK_EQ(nvmtl_air_strict_air_to_text(fx.data, fx.size, cdir, 0u, &warm),
                 NVMTL_AIR_GATEWAY_OK);
        expect_strict_text(&cold, kGoldenComputeBuf);
        expect_strict_text(&warm, kGoldenComputeBuf);
        nvmtl_air_nir_compiled c1, c2, g;
        char cerr[512];
        CHECK_EQ(compile_compute_text(cold.gw.text, &c1, cerr, sizeof cerr), NVMTL_AIR_NIR_OK);
        CHECK_STR(cerr, "");
        CHECK_EQ(compile_compute_text(warm.gw.text, &c2, cerr, sizeof cerr), NVMTL_AIR_NIR_OK);
        CHECK_STR(cerr, "");
        CHECK_EQ(compile_compute_text(kGoldenComputeBuf, &g, cerr, sizeof cerr), NVMTL_AIR_NIR_OK);
        CHECK_STR(cerr, "");
        CHECK(isa_trivial(c1.isa, c1.isa_bytes));
        CHECK_EQ(c1.isa_bytes, g.isa_bytes);
        CHECK_EQ(c1.instructions, g.instructions);
        CHECK_EQ(c1.wave_size, 32u);
        CHECK_EQ(c1.arg_abi, NULLARC_AIR_NIR_LAYOUT_DIRECT);
        CHECK_EQ(c1.n_buffers, 1u);
        CHECK_EQ(c1.n_scalars, 0u);
        CHECK_EQ(c1.user_sgpr_count, 2u);
        CHECK_EQ(c1.buffer_binding[0], 0u);
        CHECK_EQ(c1.buffer_type_size[0], 4u);
        CHECK_EQ(c1.buffer_type_align[0], 4u);
        CHECK_EQ(c1.arg_slots[0].kind, NULLARC_AIR_NIR_SLOT_BUFFER);
        CHECK_EQ(c1.arg_slots[0].offset, 0u);
        CHECK_EQ(c1.arg_slots[0].size, 2u);
        CHECK_EQ(c1.layout_valid, 1u);
        CHECK_EQ(c1.rsrc1, g.rsrc1);
        if (c1.isa && c2.isa && c1.isa_bytes == c2.isa_bytes)
            CHECK(memcmp(c1.isa, c2.isa, c1.isa_bytes) == 0);
        nvmtl_air_nir_compiled_free(&c1);
        nvmtl_air_nir_compiled_free(&c2);
        nvmtl_air_nir_compiled_free(&g);
        nvmtl_air_strict_result_free(&cold);
        nvmtl_air_strict_result_free(&warm);
    }

    /* VS/PS constant cases: cold and warm gateway text, independent golden
       text/ISA/ABI parity and explicit graphics register assertions. */
    const struct { int kind; uint32_t stage; const char *name; const char *golden; } gfx[] = {
        { 0, 0, "item318_vs", kGoldenVsPos },
        { 1, 1, "item318_ps", kGoldenPsConst },
        { 2, 1, "item318_psz", kGoldenPsZero },
        { 3, 1, "item318_psd", kGoldenPsData },
        { 4, 1, "item318_psb", kGoldenPsBuf },
    };
    for (size_t i = 0; i < sizeof gfx / sizeof gfx[0]; i++) {
        fixture_t fx;
        if (gfx[i].kind == 0) make_vertex_pos(&fx, gfx[i].name);
        else if (gfx[i].kind == 1) make_frag_const(&fx, gfx[i].name);
        else if (gfx[i].kind == 2) make_frag_zero(&fx, gfx[i].name);
        else if (gfx[i].kind == 3) make_frag_data(&fx, gfx[i].name);
        else make_frag_buf(&fx, gfx[i].name);
        const uint32_t gw_stage = gfx[i].kind == 0 ? NVMTL_AIR_GATEWAY_STAGE_VERTEX
                                                   : NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
        const uint32_t fe_stage = gfx[i].kind == 0 ? NULLARC_AIR_NIR_STAGE_VERTEX
                                                   : NULLARC_AIR_NIR_STAGE_FRAGMENT;
        nvmtl_air_strict_result_t cold, warm;
        CHECK_EQ(nvmtl_air_strict_air_to_text_expected(
                     fx.data, fx.size, gw_stage, gfx[i].name, cdir, 0u, &cold),
                 NVMTL_AIR_GATEWAY_OK);
        CHECK_EQ(nvmtl_air_strict_air_to_text(fx.data, fx.size, cdir, 0u, &warm),
                 NVMTL_AIR_GATEWAY_OK);
        expect_strict_text(&cold, gfx[i].golden);
        expect_strict_text(&warm, gfx[i].golden);
        CHECK_EQ(strcmp(cold.gw.text, warm.gw.text), 0);
        nullarc_air_nir_graphics_result_t c1, c2, g;
        char cerr[512];
        CHECK_EQ(compile_graphics_text(cold.gw.text, fe_stage, &c1, cerr, sizeof cerr),
                 NVMTL_AIR_NIR_OK);
        CHECK_STR(cerr, "");
        CHECK_EQ(c1.reason, NULLARC_AIR_NIR_GFX_REASON_OK);
        CHECK_EQ(compile_graphics_text(warm.gw.text, fe_stage, &c2, cerr, sizeof cerr),
                 NVMTL_AIR_NIR_OK);
        CHECK_STR(cerr, "");
        CHECK_EQ(compile_graphics_text(gfx[i].golden, fe_stage, &g, cerr, sizeof cerr),
                 NVMTL_AIR_NIR_OK);
        CHECK_STR(cerr, "");
        CHECK_EQ(g.reason, NULLARC_AIR_NIR_GFX_REASON_OK);
        CHECK(isa_trivial(c1.isa, c1.isa_bytes));
        CHECK(isa_trivial(c2.isa, c2.isa_bytes));
        CHECK(isa_trivial(g.isa, g.isa_bytes));
        CHECK_EQ(c1.isa_bytes, g.isa_bytes);
        if (c1.isa && g.isa && c1.isa_bytes == g.isa_bytes)
            CHECK(memcmp(c1.isa, g.isa, c1.isa_bytes) == 0);
        CHECK_EQ(c2.isa_bytes, c1.isa_bytes);
        if (c1.isa && c2.isa && c1.isa_bytes == c2.isa_bytes)
            CHECK(memcmp(c1.isa, c2.isa, c1.isa_bytes) == 0);
        CHECK_EQ(c1.stage, g.stage);
        CHECK_EQ(c1.wave_size, 32u);
        CHECK_EQ(c1.num_outputs, 1u);
        CHECK_EQ(c1.arg_abi, NULLARC_AIR_NIR_LAYOUT_DIRECT);
        CHECK_EQ(c1.rsrc1, g.rsrc1);
        CHECK_EQ(c1.rsrc2, g.rsrc2);
        CHECK_EQ(c1.rsrc3, g.rsrc3);
        CHECK_EQ(c1.rsrc4, g.rsrc4);
        if (gfx[i].kind == 0) {
            CHECK_EQ(c1.n_buffers, 0u);
            CHECK_EQ(c1.n_scalars, 0u);
            CHECK_EQ(c1.user_sgprs, 0u);
            CHECK(gfx[i].kind == 0 && c1.spi_shader_pos_format != 0u);
        } else if (gfx[i].kind == 4) {
            CHECK_EQ(c1.n_buffers, 1u);
            CHECK_EQ(c1.n_scalars, 0u);
            CHECK_EQ(c1.user_sgprs, 2u);
            CHECK_EQ(c1.n_arg_slots, 1u);
            CHECK_EQ(c1.arg_slots[0].kind, NULLARC_AIR_NIR_SLOT_BUFFER);
            CHECK_EQ(c1.arg_slots[0].index, 0u);
            CHECK_EQ(c1.arg_slots[0].offset, 0u);
            CHECK_EQ(c1.arg_slots[0].size, 2u);
            CHECK_EQ(c1.spi_shader_col_format, 4u);
            CHECK_EQ(c1.cb_shader_mask, 0xFu);
        } else {
            CHECK_EQ(c1.n_buffers, 0u);
            CHECK_EQ(c1.n_scalars, 0u);
            CHECK_EQ(c1.user_sgprs, 0u);
            CHECK_EQ(c1.spi_shader_col_format, 4u);
            CHECK_EQ(c1.cb_shader_mask, 0xFu);
        }
        if (ev) {
            printf("EVIDENCE %s stage=%u isa_bytes=%zu isa_fnv=%016llx golden_fnv=%016llx "
                   "inst=%u rsrc1=0x%08X rsrc2=0x%08X rsrc3=0x%08X rsrc4=0x%08X "
                   "user_sgprs=%u outputs=%u col_fmt=0x%X cb_mask=0x%X pos_fmt=0x%X\n",
                   gfx[i].name, c1.stage, c1.isa_bytes, fnv1a(c1.isa, c1.isa_bytes),
                   fnv1a(g.isa, g.isa_bytes), c1.instructions,
                   c1.rsrc1, c1.rsrc2, c1.rsrc3, c1.rsrc4, c1.user_sgprs,
                   c1.num_outputs, c1.spi_shader_col_format, c1.cb_shader_mask,
                   c1.spi_shader_pos_format);
        }
        nvmtl_air_nir_graphics_result_free(&c1);
        nvmtl_air_nir_graphics_result_free(&c2);
        nvmtl_air_nir_graphics_result_free(&g);
        nvmtl_air_strict_result_free(&cold);
        nvmtl_air_strict_result_free(&warm);
    }
    nvmtl_air_nir_loader_reset();
}

#endif /* !ITEM318_NO_FRONTEND */

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <temp-root> [libnullarc_air_nir.dylib]\n", argv[0]);
        return 2;
    }
    const char *root = argv[1];
    const char *dylib = argc > 2 ? argv[2] : NULL;
    if (ensure_dir(root) != 0) {
        fprintf(stderr, "test_item318_air_strict_loader: cannot create root %s\n", root);
        return 2;
    }
    test_gate_and_abi();
    test_cold_warm_and_cache(root);
    test_corruption_and_legacy(root);
    test_unsupported(root);
    test_bypass_fail_closed(root);
#ifndef ITEM318_NO_FRONTEND
    test_frontend_compile(root, dylib);
    test_strict_compile(root, dylib);
#else
    (void)dylib;
#endif
    if (g_failures) {
        fprintf(stderr, "test_item318_air_strict_loader: %d failure(s) in %d checks\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_item318_air_strict_loader: OK (%d checks; strictly CPU-only, hand-authored bitcode fixtures)\n",
           g_checks);
    return 0;
}
