/*
 * NullArc - Item 317 standalone AIR cold/warm byte-to-text gateway test.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Original hand-authored LLVM bitcode fixtures (test-local bit writer, no LLVM
 * code/tools/imports) exercise the gateway ABI directly and through a counting
 * decoder wrapper (proving warm hits do not invoke the decoder and failures
 * have no fallback). Optional frontend checks compile cold and warm gateway
 * text through the real libnullarc_air_nir.dylib when the runner passes one.
 */
#include "nvmtl_air_gateway.h"
#include "nvmtl_air_decode.h"
#include "nvmtl_cache_rec.h"
#include "nvmtl_air_nir_loader.h"
#include "nvmtl_air_nir_isa_cache.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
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

/* ---- counting decoder wrapper (gateway is compiled with renamed calls) ---- */
static int g_decode_calls;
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

static int gw_test_decode_error(nvmtl_air_decode_info_t *info,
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
    if (g_decode_fail) return gw_test_decode_error(info, mod, err);
    return nvmtl_air_decode_semantic(air, air_size, info, mod, err);
}

int gw_test_decode_semantic_ex(const uint8_t *air, size_t air_size, uint32_t flags,
                               nvmtl_air_decode_info_t *info,
                               nvmtl_air_sem_module_t *mod,
                               nvmtl_air_decode_error_t *err)
{
    g_decode_calls++;
    if (g_decode_fail) return gw_test_decode_error(info, mod, err);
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
    g_text_calls = 0;
    g_decode_fail = 0;
}

/* ---- original hand-authored bitcode writer ---- */
typedef struct { uint8_t buf[8192]; size_t bit; } bw_t;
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

/* ---- fixture specification ---- */
#define MAX_TYPES 10
#define MAX_MREC 32
#define MAX_MD 80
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
    uint32_t a, b;
    uint32_t ops[MAX_MD_OPS];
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
    int version;
    int declare_blocks;
    int unsupported_type_code;
    int unsupported_func_code;
    int extra_md_code;
    int omit_ret;
    int ret_kind; /* 0 void, 1 const, 2 arg */
    uint32_t ret_ty;
    uint32_t ret_bits;
    int64_t ret_val;
    uint32_t ret_arg;
} spec_t;

typedef struct { uint8_t data[8192]; size_t size; } fixture_t;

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
    return s->nconst_values;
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
    bw_put(w, 2u, 3u);
    bw_vbr(w, 2u, 5u);
    bw_put(w, 1u, 1u); bw_vbr(w, 1u, 8u);
    bw_put(w, 0u, 1u); bw_put(w, 5u, 3u);
    bw_put(w, 4u, 3u);
    bw_vbr(w, (uint64_t)strlen(name), 6u);
    bw_align32(w);
    for (const char *p = name; *p; p++) bw_put(w, (unsigned char)*p, 8u);
    bw_align32(w);
    bw_end(w, b);
}

static uint64_t encode_rotated(int64_t val, uint32_t bits)
{
    if (bits == 0u) return 0u;
    if (bits > 64u) return (uint64_t)val;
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
        else if (m->kind == MD_NODE) {
            uint64_t o[MAX_MD_OPS];
            for (uint32_t k = 0; k < m->nops; k++) o[k] = m->ops[k];
            bw_rec(&w, 2u, 3u, o, m->nops);
        } else if (m->kind == MD_NAME) bw_rec_chars(&w, 2u, 4u, m->str);
        else if (m->kind == MD_NAMED) {
            uint64_t o[1] = {m->ops[0]};
            bw_rec(&w, 2u, 10u, o, 1u);
        }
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
static int add_scalar_arg_meta(spec_t *s, int t_int, uint32_t index_vid, const char *arg_name)
{
    int m_idx = md_val(s, (uint32_t)t_int, index_vid);
    int m_tk = md_str(s, "air.arg_type_name");
    int m_tv = md_str(s, "uint");
    int m_ak = md_str(s, "air.arg_name");
    int m_an = md_str(s, arg_name);
    int refs[5] = {m_idx, m_tk, m_tv, m_ak, m_an};
    return md_node(s, refs, 5);
}

static int add_buffer_arg_meta_full(spec_t *s, int t_int, uint32_t idx_vid,
                                    uint32_t loc_vid, uint32_t count_vid, uint32_t as_vid,
                                    uint32_t size_vid, uint32_t align_vid, const char *arg_name)
{
    int m_idx  = md_val(s, (uint32_t)t_int, idx_vid);
    int m_buf  = md_str(s, "air.buffer");
    int m_lk   = md_str(s, "air.location_index");
    int v_loc  = md_val(s, (uint32_t)t_int, loc_vid);
    int v_cnt  = md_val(s, (uint32_t)t_int, count_vid);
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
    int refs[16] = {m_idx, m_buf, m_lk, v_loc, v_cnt, m_rd, m_ask, v_as,
                    m_szk, md_sz, m_alk, md_al, m_tk, m_u, m_ak, m_an};
    return md_node(s, refs, 16);
}

static int add_buffer_arg_meta(spec_t *s, int t_int, uint32_t size_vid, uint32_t align_vid,
                               uint32_t loc_vid, uint32_t as_vid, const char *arg_name)
{
    return add_buffer_arg_meta_full(s, t_int, 1u, loc_vid, 2u, as_vid,
                                    size_vid, align_vid, arg_name);
}

static void finish_kernel_meta(spec_t *s, const int *arg_nodes, int nargs)
{
    int fn_md = md_val(s, 1u, 0u);
    int inputs = (nargs > 0) ? md_node(s, arg_nodes, nargs) : md_node(s, NULL, 0);
    int outputs = md_node(s, NULL, 0);
    int entry_refs[3] = {fn_md, outputs, inputs};
    int entry = md_node(s, entry_refs, 3);
    md_name(s, s->air_name);
    md_named(s, entry);
}

static void make_compute_scalar_ex(fixture_t *fx, const char *name, uint32_t linkage,
                                  const char *triple)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.air_name = "air.kernel"; s.triple = triple;
    s.linkage = linkage; s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s); (void)t_void;
    int t_ptr = ty_add_ptr(&s, 0); (void)t_ptr;
    int t_int = ty_add_int(&s, 32);
    uint32_t pty[1] = {(uint32_t)t_int};
    s.fn_ty = ty_add_func(&s, (uint32_t)t_void, 1, pty);
    int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
    int argnode = add_scalar_arg_meta(&s, t_int, (uint32_t)vid0, "count");
    finish_kernel_meta(&s, &argnode, 1);
    s.ret_kind = 0;
    emit_spec(&s, fx);
}

static void make_compute_scalar(fixture_t *fx, const char *name)
{
    make_compute_scalar_ex(fx, name, NVMTL_AIR_SEM_LINK_EXTERNAL,
                           "air64_v28-apple-macosx26.7.0");
}

static void make_compute_scalar_ret(fixture_t *fx, const char *name, int ret_kind, int64_t val)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.air_name = "air.kernel"; s.triple = "air64_v28-apple-macosx26.7.0";
    s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL; s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s);
    (void)t_void;
    int t_ptr = ty_add_ptr(&s, 0); (void)t_ptr;
    int t_int = ty_add_int(&s, 32);
    uint32_t pty[1] = {(uint32_t)t_int};
    s.fn_ty = ty_add_func(&s, (uint32_t)t_int, 1, pty);
    int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
    int argnode = add_scalar_arg_meta(&s, t_int, (uint32_t)vid0, "count");
    finish_kernel_meta(&s, &argnode, 1);
    s.ret_kind = ret_kind;
    s.ret_ty = (uint32_t)t_int;
    s.ret_bits = 32;
    s.ret_val = val;
    s.ret_arg = 0;
    emit_spec(&s, fx);
}

static void make_compute_scalar2(fixture_t *fx, const char *name)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.air_name = "air.kernel"; s.triple = "air64_v28-apple-macosx26.7.0";
    s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL; s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s);
    int t_ptr = ty_add_ptr(&s, 0); (void)t_ptr;
    int t_int = ty_add_int(&s, 32);
    uint32_t pty[2] = {(uint32_t)t_int, (uint32_t)t_int};
    s.fn_ty = ty_add_func(&s, (uint32_t)t_void, 2, pty);
    int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
    int vid1 = add_const_int(&s, (uint32_t)t_int, 32, 1);
    int n0 = add_scalar_arg_meta(&s, t_int, (uint32_t)vid0, "a");
    int n1 = add_scalar_arg_meta(&s, t_int, (uint32_t)vid1, "b");
    int args[2] = {n0, n1};
    finish_kernel_meta(&s, args, 2);
    s.ret_kind = 0;
    emit_spec(&s, fx);
}

static void make_compute_buf(fixture_t *fx, const char *name, int with_scalar)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.air_name = "air.kernel"; s.triple = "air64_v28-apple-macosx26.7.0";
    s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL; s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s);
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
        int snode = add_scalar_arg_meta(&s, t_int, (uint32_t)vid1, "count");
        args[1] = snode;
        nargs = 2;
    }
    finish_kernel_meta(&s, args, nargs);
    s.ret_kind = 0;
    emit_spec(&s, fx);
}

/* Scalar parameter first, buffer parameter second: metadata order matches
 * function parameter order and exercises binding positions for a mixed
 * scalar/buffer signature (scalar slot 0 then buffer slot 0). */
static void make_compute_scalar_then_buf(fixture_t *fx, const char *name)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.air_name = "air.kernel"; s.triple = "air64_v28-apple-macosx26.7.0";
    s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL; s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s);
    int t_ptr = ty_add_ptr(&s, 1);
    int t_int = ty_add_int(&s, 32);
    uint32_t pty[2] = {(uint32_t)t_int, (uint32_t)t_ptr};
    s.fn_ty = ty_add_func(&s, (uint32_t)t_void, 2, pty);
    int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
    int vid1 = add_const_int(&s, (uint32_t)t_int, 32, 1);
    int vid4 = add_const_int(&s, (uint32_t)t_int, 32, 4);
    int snode = add_scalar_arg_meta(&s, t_int, (uint32_t)vid0, "count");
    int bnode = add_buffer_arg_meta_full(&s, t_int, (uint32_t)vid1,
                                         (uint32_t)vid0, (uint32_t)vid1, (uint32_t)vid1,
                                         (uint32_t)vid4, (uint32_t)vid4, "a");
    int args[2] = {snode, bnode};
    finish_kernel_meta(&s, args, 2);
    s.ret_kind = 0;
    emit_spec(&s, fx);
}

/* Buffer descriptor with explicit size/alignment constants for negative
 * guard tests (e.g. uint 8/8, 4/2, 4/8). */
static void make_compute_buf_sized(fixture_t *fx, const char *name,
                                   int64_t size, int64_t align)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.air_name = "air.kernel"; s.triple = "air64_v28-apple-macosx26.7.0";
    s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL; s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s);
    int t_ptr = ty_add_ptr(&s, 1);
    int t_int = ty_add_int(&s, 32);
    uint32_t pty[1] = {(uint32_t)t_ptr};
    s.fn_ty = ty_add_func(&s, (uint32_t)t_void, 1, pty);
    int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
    int vid1 = add_const_int(&s, (uint32_t)t_int, 32, 1);
    int vid_sz = add_const_int(&s, (uint32_t)t_int, 32, size);
    int vid_al = add_const_int(&s, (uint32_t)t_int, 32, align);
    int bnode = add_buffer_arg_meta(&s, t_int, (uint32_t)vid_sz, (uint32_t)vid_al,
                                    (uint32_t)vid0, (uint32_t)vid1, "a");
    finish_kernel_meta(&s, &bnode, 1);
    s.ret_kind = 0;
    emit_spec(&s, fx);
}

static void make_fragment_rt(fixture_t *fx, const char *name, int64_t rt)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.air_name = "air.fragment"; s.triple = "air64_v28-apple-macosx26.7.0";
    s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL; s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s);
    int t_ptr = ty_add_ptr(&s, 0); (void)t_ptr;
    int t_int = ty_add_int(&s, 32);
    s.fn_ty = ty_add_func(&s, (uint32_t)t_void, 0, NULL);
    int vid_rt = add_const_int(&s, (uint32_t)t_int, 32, rt);
    int inputs = md_node(&s, NULL, 0);
    int m_rt = md_str(&s, "air.render_target");
    int m_v0 = md_val(&s, (uint32_t)t_int, (uint32_t)vid_rt);
    int m_tk = md_str(&s, "air.arg_type_name");
    int m_ft = md_str(&s, "float4");
    int leaf_refs[4] = {m_rt, m_v0, m_tk, m_ft};
    int leaf = md_node(&s, leaf_refs, 4);
    int outputs = md_node(&s, &leaf, 1);
    int fn_md = md_val(&s, 1u, 0u);
    int entry_refs[3] = {fn_md, outputs, inputs};
    int entry = md_node(&s, entry_refs, 3);
    md_name(&s, s.air_name);
    md_named(&s, entry);
    s.ret_kind = 0;
    emit_spec(&s, fx);
}

static void make_fragment0(fixture_t *fx, const char *name)
{
    make_fragment_rt(fx, name, 0);
}

static void make_vertex(fixture_t *fx, const char *name)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.air_name = "air.vertex"; s.triple = "air64_v28-apple-macosx26.7.0";
    s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL; s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s);
    int t_ptr = ty_add_ptr(&s, 0); (void)t_ptr;
    int t_int = ty_add_int(&s, 32);
    uint32_t pty[1] = {(uint32_t)t_int};
    s.fn_ty = ty_add_func(&s, (uint32_t)t_void, 1, pty);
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
    int argnode = md_node(&s, refs, 9);
    int inputs = md_node(&s, &argnode, 1);
    int m_tk2 = md_str(&s, "air.arg_type_name");
    int m_ft = md_str(&s, "float4");
    int m_pos = md_str(&s, "air.position");
    int leaf_refs[3] = {m_tk2, m_ft, m_pos};
    int leaf = md_node(&s, leaf_refs, 3);
    int outputs = md_node(&s, &leaf, 1);
    int fn_md = md_val(&s, 1u, 0u);
    int entry_refs[3] = {fn_md, outputs, inputs};
    int entry = md_node(&s, entry_refs, 3);
    md_name(&s, s.air_name);
    md_named(&s, entry);
    s.ret_kind = 0;
    emit_spec(&s, fx);
}

static void make_fragment_scalar(fixture_t *fx, const char *name)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.air_name = "air.fragment"; s.triple = "air64_v28-apple-macosx26.7.0";
    s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL; s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s);
    int t_ptr = ty_add_ptr(&s, 0); (void)t_ptr;
    int t_int = ty_add_int(&s, 32);
    uint32_t pty[1] = {(uint32_t)t_int};
    s.fn_ty = ty_add_func(&s, (uint32_t)t_void, 1, pty);
    int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
    int argnode = add_scalar_arg_meta(&s, t_int, (uint32_t)vid0, "cidx");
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
    md_name(&s, s.air_name);
    md_named(&s, entry);
    s.ret_kind = 0;
    emit_spec(&s, fx);
}

static void make_i24(fixture_t *fx, const char *name)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.air_name = "air.kernel"; s.triple = "air64_v28-apple-macosx26.7.0";
    s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL; s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s);
    int t_ptr = ty_add_ptr(&s, 0); (void)t_ptr;
    int t_i24 = ty_add_int(&s, 24);
    uint32_t pty[1] = {(uint32_t)t_i24};
    s.fn_ty = ty_add_func(&s, (uint32_t)t_void, 1, pty);
    int vid0 = add_const_int(&s, (uint32_t)t_i24, 24, 0);
    int argnode = add_scalar_arg_meta(&s, t_i24, (uint32_t)vid0, "count");
    finish_kernel_meta(&s, &argnode, 1);
    s.ret_kind = 0;
    emit_spec(&s, fx);
}

static void make_extra_metadata(fixture_t *fx, const char *name)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.air_name = "air.kernel"; s.triple = "air64_v28-apple-macosx26.7.0";
    s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL; s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s);
    int t_ptr = ty_add_ptr(&s, 0); (void)t_ptr;
    int t_int = ty_add_int(&s, 32);
    uint32_t pty[1] = {(uint32_t)t_int};
    s.fn_ty = ty_add_func(&s, (uint32_t)t_void, 1, pty);
    int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
    int m_idx = md_val(&s, (uint32_t)t_int, (uint32_t)vid0);
    int m_tk = md_str(&s, "air.arg_type_name");
    int m_tv = md_str(&s, "uint");
    int m_ak = md_str(&s, "air.arg_name");
    int m_an = md_str(&s, "count");
    int m_tx = md_str(&s, "air.texture");
    int m_x = md_str(&s, "texture2d");
    int refs[7] = {m_idx, m_tk, m_tv, m_ak, m_an, m_tx, m_x};
    int argnode = md_node(&s, refs, 7);
    finish_kernel_meta(&s, &argnode, 1);
    s.ret_kind = 0;
    emit_spec(&s, fx);
}

static void make_fragment_bad_output(fixture_t *fx, const char *name)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.air_name = "air.fragment"; s.triple = "air64_v28-apple-macosx26.7.0";
    s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL; s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s);
    int t_ptr = ty_add_ptr(&s, 0); (void)t_ptr;
    int t_int = ty_add_int(&s, 32);
    s.fn_ty = ty_add_func(&s, (uint32_t)t_void, 0, NULL);
    int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
    int inputs = md_node(&s, NULL, 0);
    int m_dp = md_str(&s, "air.depth");
    int m_v0 = md_val(&s, (uint32_t)t_int, (uint32_t)vid0);
    int m_tk = md_str(&s, "air.arg_type_name");
    int m_ft = md_str(&s, "float4");
    int leaf_refs[4] = {m_dp, m_v0, m_tk, m_ft};
    int leaf = md_node(&s, leaf_refs, 4);
    int outputs = md_node(&s, &leaf, 1);
    int fn_md = md_val(&s, 1u, 0u);
    int entry_refs[3] = {fn_md, outputs, inputs};
    int entry = md_node(&s, entry_refs, 3);
    md_name(&s, s.air_name);
    md_named(&s, entry);
    s.ret_kind = 0;
    emit_spec(&s, fx);
}

static void make_fragment_bad_type_output(fixture_t *fx, const char *name)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.air_name = "air.fragment"; s.triple = "air64_v28-apple-macosx26.7.0";
    s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL; s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s);
    int t_ptr = ty_add_ptr(&s, 0); (void)t_ptr;
    int t_int = ty_add_int(&s, 32);
    s.fn_ty = ty_add_func(&s, (uint32_t)t_void, 0, NULL);
    int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
    int inputs = md_node(&s, NULL, 0);
    int m_rt = md_str(&s, "air.render_target");
    int m_v0 = md_val(&s, (uint32_t)t_int, (uint32_t)vid0);
    int m_tk = md_str(&s, "air.arg_type_name");
    int m_ty = md_str(&s, "uint");
    int leaf_refs[4] = {m_rt, m_v0, m_tk, m_ty};
    int leaf = md_node(&s, leaf_refs, 4);
    int outputs = md_node(&s, &leaf, 1);
    int fn_md = md_val(&s, 1u, 0u);
    int entry_refs[3] = {fn_md, outputs, inputs};
    int entry = md_node(&s, entry_refs, 3);
    md_name(&s, s.air_name);
    md_named(&s, entry);
    s.ret_kind = 0;
    emit_spec(&s, fx);
}

static void make_fragment_multi_output(fixture_t *fx, const char *name)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.air_name = "air.fragment"; s.triple = "air64_v28-apple-macosx26.7.0";
    s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL; s.version = 2; s.declare_blocks = 1;
    int t_void = ty_add_void(&s);
    int t_ptr = ty_add_ptr(&s, 0); (void)t_ptr;
    int t_int = ty_add_int(&s, 32);
    s.fn_ty = ty_add_func(&s, (uint32_t)t_void, 0, NULL);
    int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
    int vid1 = add_const_int(&s, (uint32_t)t_int, 32, 1);
    int inputs = md_node(&s, NULL, 0);
    int m_rt = md_str(&s, "air.render_target");
    int m_v0 = md_val(&s, (uint32_t)t_int, (uint32_t)vid0);
    int m_v1 = md_val(&s, (uint32_t)t_int, (uint32_t)vid1);
    int m_tk = md_str(&s, "air.arg_type_name");
    int m_ft = md_str(&s, "float4");
    int leaf0_refs[4] = {m_rt, m_v0, m_tk, m_ft};
    int leaf1_refs[4] = {m_rt, m_v1, m_tk, m_ft};
    int leaf0 = md_node(&s, leaf0_refs, 4);
    int leaf1 = md_node(&s, leaf1_refs, 4);
    int out_refs[2] = {leaf0, leaf1};
    int outputs = md_node(&s, out_refs, 2);
    int fn_md = md_val(&s, 1u, 0u);
    int entry_refs[3] = {fn_md, outputs, inputs};
    int entry = md_node(&s, entry_refs, 3);
    md_name(&s, s.air_name);
    md_named(&s, entry);
    s.ret_kind = 0;
    emit_spec(&s, fx);
}

static void make_call_instruction(fixture_t *fx, const char *name)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.air_name = "air.kernel"; s.triple = "air64_v28-apple-macosx26.7.0";
    s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL; s.version = 2; s.declare_blocks = 1;
    s.unsupported_func_code = 34;
    int t_void = ty_add_void(&s);
    int t_ptr = ty_add_ptr(&s, 0); (void)t_ptr;
    int t_int = ty_add_int(&s, 32);
    uint32_t pty[1] = {(uint32_t)t_int};
    s.fn_ty = ty_add_func(&s, (uint32_t)t_void, 1, pty);
    int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
    int argnode = add_scalar_arg_meta(&s, t_int, (uint32_t)vid0, "count");
    finish_kernel_meta(&s, &argnode, 1);
    s.ret_kind = 0;
    emit_spec(&s, fx);
}

static void make_version1(fixture_t *fx, const char *name)
{
    spec_t s; memset(&s, 0, sizeof s);
    s.name = name; s.air_name = "air.kernel"; s.triple = "air64_v28-apple-macosx26.7.0";
    s.linkage = NVMTL_AIR_SEM_LINK_EXTERNAL; s.version = 1; s.declare_blocks = 1;
    int t_void = ty_add_void(&s);
    int t_ptr = ty_add_ptr(&s, 0); (void)t_ptr;
    int t_int = ty_add_int(&s, 32);
    uint32_t pty[1] = {(uint32_t)t_int};
    s.fn_ty = ty_add_func(&s, (uint32_t)t_void, 1, pty);
    int vid0 = add_const_int(&s, (uint32_t)t_int, 32, 0);
    int argnode = add_scalar_arg_meta(&s, t_int, (uint32_t)vid0, "count");
    finish_kernel_meta(&s, &argnode, 1);
    s.ret_kind = 0;
    emit_spec(&s, fx);
}

static void make_wrapped(const fixture_t *raw, fixture_t *out)
{
    if (raw->size + 20u > sizeof out->data) { g_failures++; return; }
    memset(out, 0, sizeof *out);
    nvmtl_cache_put32(out->data + 0u, NVMTL_AIR_DECODE_WRAPPER_MAGIC);
    nvmtl_cache_put32(out->data + 4u, 0u);
    nvmtl_cache_put32(out->data + 8u, 20u);
    nvmtl_cache_put32(out->data + 12u, (uint32_t)raw->size);
    nvmtl_cache_put32(out->data + 16u, 0u);
    memcpy(out->data + 20u, raw->data, raw->size);
    out->size = raw->size + 20u;
}

/* ---- expected text and helpers ---- */
static const char *expected_scalar_text =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "\n"
    "define void @gw_scalar(i32 %0) {\n"
    "entry:\n"
    "  ret void\n"
    "}\n"
    "\n"
    "!air.kernel = !{!3}\n"
    "!0 = !{i32 0, !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"count\"}\n"
    "!1 = !{!0}\n"
    "!2 = !{}\n"
    "!3 = !{ptr @gw_scalar, !2, !1}\n";

static int ensure_dir(const char *path)
{
    if (mkdir(path, 0700) == 0) return 1;
    return errno == EEXIST;
}

static void case_dir(const char *root, const char *name, char *out, size_t cap)
{
    snprintf(out, cap, "%s/%s", root, name);
    CHECK(ensure_dir(out));
}

static void ns_dir(const char *cache_dir, char *out, size_t cap)
{
    snprintf(out, cap, "%s/%s", cache_dir, NVMTL_AIR_GATEWAY_CACHE_NAMESPACE);
}

static int path_for(const char *cache_dir, const fixture_t *fx, uint32_t stage,
                    const char *entry, uint32_t options, char *path, size_t cap)
{
    char key[65];
    if (nullarc_air_gateway_cache_key(fx->data, fx->size, stage, entry, options, key)
        != NVMTL_AIR_GATEWAY_OK)
        return 0;
    const int n = snprintf(path, cap, "%s/%s/%s%s", cache_dir,
                           NVMTL_AIR_GATEWAY_CACHE_NAMESPACE, key,
                           NVMTL_AIR_GATEWAY_CACHE_EXT);
    return n > 0 && (size_t)n < cap;
}

/* Independent computation of the revision-1 key path (decoder id 0x00010001)
 * to prove stale gateway entries from the previous guarded acceptance are no
 * longer reachable after the decoder revision bump. */
static int legacy_gateway_path_for(const char *cache_dir, const fixture_t *fx,
                                   uint32_t stage, const char *entry, uint32_t options,
                                   uint32_t decoder_id, char *path, size_t cap)
{
    uint8_t src_sha[32], key[32];
    CC_SHA256(fx->data, (CC_LONG)fx->size, src_sha);
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    nvmtl_cache_hash_str(&ctx, "nullarc-air-cache-gateway-key-v1");
    nvmtl_cache_hash_u32(&ctx, 1u); /* historical ABI version 1 */
    nvmtl_cache_hash_u32(&ctx, decoder_id);
    nvmtl_cache_hash_u32(&ctx, options);
    nvmtl_cache_hash_u32(&ctx, stage);
    nvmtl_cache_hash_str(&ctx, entry);
    nvmtl_cache_hash_u64(&ctx, (uint64_t)fx->size);
    CC_SHA256_Update(&ctx, src_sha, 32u);
    CC_SHA256_Final(key, &ctx);
    static const char hx[] = "0123456789abcdef";
    char hex[65];
    for (size_t i = 0; i < 32u; i++) {
        hex[2u * i] = hx[key[i] >> 4];
        hex[2u * i + 1u] = hx[key[i] & 0x0fu];
    }
    hex[64] = 0;
    const int n = snprintf(path, cap, "%s/%s/%s%s", cache_dir,
                           "air-cache-gateway-v1", hex,
                           NVMTL_AIR_GATEWAY_CACHE_EXT);
    return n > 0 && (size_t)n < cap;
}

static int auto_path_for(const char *cache_dir, const fixture_t *fx,
                         uint32_t options, char *path, size_t cap)
{
    char key[65];
    if (nullarc_air_gateway_cache_key_auto(fx->data, fx->size, options, key) !=
        NVMTL_AIR_GATEWAY_OK)
        return 0;
    const int n = snprintf(path, cap, "%s/%s/%s%s", cache_dir,
                           NVMTL_AIR_GATEWAY_CACHE_NAMESPACE, key,
                           NVMTL_AIR_GATEWAY_CACHE_EXT);
    return n > 0 && (size_t)n < cap;
}

static int gw_call_auto(const fixture_t *fx, uint32_t expected_stage, const char *expected_entry,
                        const char *dir, uint32_t options,
                        nvmtl_air_gateway_result_t *res, nvmtl_air_gateway_diag_t *diag)
{
    memset(res, 0, sizeof *res);
    memset(diag, 0, sizeof *diag);
    return nullarc_air_gateway_bytes_to_text_auto(fx->data, fx->size, expected_stage,
                                                  expected_entry, dir, options, res, diag);
}

static int file_exists(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static int ns_stats(const char *cache_dir, int *files, int *tmp_left, int *bad_names)
{
    *files = 0; *tmp_left = 0; *bad_names = 0;
    char dir[PATH_MAX];
    ns_dir(cache_dir, dir, sizeof dir);
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        if (strstr(de->d_name, ".tmp-") != NULL) {
            *tmp_left = 1;
            continue;
        }
        (*files)++;
        const size_t n = strlen(de->d_name);
        if (n != 64u + strlen(NVMTL_AIR_GATEWAY_CACHE_EXT) ||
            strcmp(de->d_name + 64u, NVMTL_AIR_GATEWAY_CACHE_EXT) != 0)
            *bad_names = 1;
    }
    closedir(d);
    return 1;
}

static void check_cache_clean(const char *cache_dir, int want_files)
{
    int files = 0, tmp = 0, bad = 0;
    CHECK(ns_stats(cache_dir, &files, &tmp, &bad));
    CHECK_EQ(files, want_files);
    CHECK_EQ(tmp, 0);
    CHECK_EQ(bad, 0);
}

static uint8_t *read_file_mem(const char *path, size_t *out_len)
{
    *out_len = 0;
    size_t n = 0;
    uint8_t *b = nvmtl_cache_read_file(path, 4u * 1024u * 1024u, &n);
    if (!b) return NULL;
    *out_len = n;
    return b;
}

static int write_file_mem(const char *path, const void *data, size_t len)
{
    const char *step = NULL;
    return nvmtl_cache_write_atomic(path, data, len, &step) == 0;
}

static int gw_call(const fixture_t *fx, uint32_t stage, const char *entry,
                   const char *dir, uint32_t options,
                   nvmtl_air_gateway_result_t *res, nvmtl_air_gateway_diag_t *diag)
{
    memset(res, 0, sizeof *res);
    memset(diag, 0, sizeof *diag);
    return nullarc_air_gateway_bytes_to_text(fx->data, fx->size, stage, entry,
                                             dir, options, res, diag);
}

static void expect_text(const nvmtl_air_gateway_result_t *res, const char *expected)
{
    CHECK(res->text != NULL);
    CHECK_EQ(res->text_len, strlen(expected));
    CHECK_STR(res->text, expected);
}

static void test_api_edges(void)
{
    CHECK_EQ(nullarc_air_gateway_abi_version(), NVMTL_AIR_GATEWAY_ABI_VERSION);
    CHECK_STR(nullarc_air_gateway_status_str(NVMTL_AIR_GATEWAY_OK), "ok");
    CHECK(nullarc_air_gateway_status_str(NVMTL_AIR_GATEWAY_ERR_INTERNAL) != NULL);
    CHECK(nullarc_air_gateway_status_str(12345) != NULL);
    CHECK(nullarc_air_gateway_guard_reason_str(NVMTL_AIR_GATEWAY_GUARD_NAME) != NULL);
    CHECK(nullarc_air_gateway_cache_lookup_str(NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT) != NULL);
    CHECK(nullarc_air_gateway_cache_store_str(NVMTL_AIR_GATEWAY_CACHE_STORE_STORED) != NULL);
    CHECK(nullarc_air_gateway_cache_reason_str(NVMTL_AIR_GATEWAY_CACHE_REASON_IDENTITY) != NULL);
    nullarc_air_gateway_free(NULL);

    fixture_t fx; make_compute_scalar(&fx, "gw_scalar");
    char k0[65], k1[65], k2[65], k3[65];
    CHECK_EQ(nullarc_air_gateway_cache_key(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                           "gw_scalar", 0u, k0), NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(strlen(k0), 64u);
    for (size_t i = 0; i < 64u; i++)
        CHECK((k0[i] >= '0' && k0[i] <= '9') || (k0[i] >= 'a' && k0[i] <= 'f'));
    CHECK_EQ(nullarc_air_gateway_cache_key(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                           "gw_scalar", 0u, k1), NVMTL_AIR_GATEWAY_OK);
    CHECK_STR(k0, k1);
    CHECK_EQ(nullarc_air_gateway_cache_key(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                           "gw_scalar", 1u, k2), NVMTL_AIR_GATEWAY_OK);
    CHECK(strcmp(k0, k2) != 0);
    CHECK_EQ(nullarc_air_gateway_cache_key(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                                           "gw_scalar", 0u, k3), NVMTL_AIR_GATEWAY_OK);
    CHECK(strcmp(k0, k3) != 0);
    CHECK_EQ(nullarc_air_gateway_cache_key(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                           "gw_other", 0u, k3), NVMTL_AIR_GATEWAY_OK);
    CHECK(strcmp(k0, k3) != 0);
    fixture_t fx2; make_compute_scalar(&fx2, "gw_scalar_alt");
    CHECK_EQ(nullarc_air_gateway_cache_key(fx2.data, fx2.size, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                           "gw_scalar_alt", 0u, k3), NVMTL_AIR_GATEWAY_OK);
    CHECK(strcmp(k0, k3) != 0);
    CHECK_EQ(nullarc_air_gateway_cache_key(NULL, 4u, 1u, "gw_scalar", 0u, k3),
             NVMTL_AIR_GATEWAY_ERR_ARG);
    CHECK_EQ(nullarc_air_gateway_cache_key(fx.data, fx.size, 1u, "bad,name", 0u, k3),
             NVMTL_AIR_GATEWAY_ERR_ARG);
    CHECK_EQ(nullarc_air_gateway_cache_key(fx.data, fx.size, 1u, "gw_scalar", 0u, NULL),
             NVMTL_AIR_GATEWAY_ERR_ARG);

    nvmtl_air_gateway_result_t res; nvmtl_air_gateway_diag_t diag;
    CHECK_EQ(nullarc_air_gateway_bytes_to_text(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                               "gw_scalar", NULL, 0u, NULL, &diag),
             NVMTL_AIR_GATEWAY_ERR_ARG);
    CHECK_EQ(diag.status, NVMTL_AIR_GATEWAY_ERR_ARG);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text(NULL, 4u, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                               "gw_scalar", NULL, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_ERR_ARG);
    CHECK(res.text == NULL);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                               NULL, NULL, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_ERR_ARG);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                               "bad,name", NULL, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_ERR_ARG);
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_NAME);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                               "gw_scalar", NULL, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_STAGE);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text(fx.data, fx.size, 99u,
                                               "gw_scalar", NULL, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_STAGE);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                               "gw_scalar", NULL, 1u, &res, &diag),
             NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_OPTIONS);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text(fx.data, 0u, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                               "gw_scalar", NULL, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_ERR_CONTAINER);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text(fx.data,
                                               (size_t)NVMTL_AIR_GATEWAY_MAX_INPUT_BYTES + 1u,
                                               NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                               "gw_scalar", NULL, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_ERR_OVERSIZE);
    CHECK(res.text == NULL);
}

static void test_supported_and_guard(const char *root)
{
    char cdir[PATH_MAX];
    nvmtl_air_gateway_result_t res; nvmtl_air_gateway_diag_t diag;

    /* Cold supported scalar via a disabled cache. */
    fixture_t scalar; make_compute_scalar(&scalar, "gw_scalar");
    reset_decoder_counts();
    CHECK_EQ(gw_call(&scalar, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", NULL, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    expect_text(&res, expected_scalar_text);
    CHECK_EQ(res.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
    CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_DISABLED);
    CHECK_EQ(diag.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_SKIPPED);
    CHECK_EQ(g_decode_calls, 1);
    CHECK_EQ(g_text_calls, 1);
    CHECK_EQ(diag.decoder_id, NVMTL_AIR_GATEWAY_DECODER_ID_V3);
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_OK);
    nullarc_air_gateway_free(&res);
    CHECK(res.text == NULL);

    /* Wrapped container accepted. */
    fixture_t wrapped; make_wrapped(&scalar, &wrapped);
    CHECK_EQ(gw_call(&wrapped, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", NULL, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    expect_text(&res, expected_scalar_text);
    nullarc_air_gateway_free(&res);

    /* Other demonstrated supported shapes. */
    fixture_t f;
    make_compute_scalar2(&f, "gw_scalar2");
    CHECK_EQ(gw_call(&f, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar2", NULL, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    CHECK_HAS(res.text, "define void @gw_scalar2(i32 %0, i32 %1)");
    CHECK_HAS(res.text, "!\"air.arg_name\", !\"b\"");
    nullarc_air_gateway_free(&res);

    make_compute_buf(&f, "gw_buf1", 0);
    CHECK_EQ(gw_call(&f, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_buf1", NULL, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    CHECK_HAS(res.text, "define void @gw_buf1(ptr addrspace(1) %0)");
    CHECK_HAS(res.text, "!\"air.location_index\", i32 0, i32 1");
    nullarc_air_gateway_free(&res);

    make_compute_buf(&f, "gw_buf_scalar", 1);
    CHECK_EQ(gw_call(&f, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_buf_scalar", NULL, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    CHECK_HAS(res.text, "define void @gw_buf_scalar(ptr addrspace(1) %0, i32 %1)");
    nullarc_air_gateway_free(&res);

    make_compute_scalar_then_buf(&f, "gw_scalar_buf");
    CHECK_EQ(gw_call(&f, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar_buf", NULL, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    CHECK_HAS(res.text, "define void @gw_scalar_buf(i32 %0, ptr addrspace(1) %1)");
    CHECK_HAS(res.text, "!{i32 0, !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"count\"}");
    CHECK_HAS(res.text, "!{i32 1, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1");
    nullarc_air_gateway_free(&res);

    make_compute_scalar_ex(&f, "gw_internal", NVMTL_AIR_SEM_LINK_INTERNAL,
                           "air64_v28-apple-macosx26.7.0");
    CHECK_EQ(gw_call(&f, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_internal", NULL, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    CHECK_HAS(res.text, "define internal void @gw_internal(i32 %0)");
    nullarc_air_gateway_free(&res);

    make_compute_scalar(&f, "gw_scalar");
    CHECK_EQ(gw_call(&f, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", NULL, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    char name[NVMTL_ISA_ENTRY_NAME_MAX];
    name[0] = 0;
    CHECK_EQ(nvmtl_air_nir_cache_entry_name(res.text, res.text_len, NVMTL_ISA_STAGE_CS, name), 1);
    CHECK_STR(name, "gw_scalar");
    name[0] = 0;
    CHECK_EQ(nvmtl_air_nir_cache_entry_name(res.text, res.text_len, NVMTL_ISA_STAGE_VS, name), 0);
    CHECK_STR(name, "air.nir.entry");
    nullarc_air_gateway_free(&res);

    /* Guard refusals: each leaves no cache record and no output text. */
    case_dir(root, "guards", cdir, sizeof cdir);
    struct { fixture_t fx; uint32_t stage; const char *entry; int status; uint32_t reason; const char *label; } bad[20];
    memset(bad, 0, sizeof bad);
    int nbad = 0;
    make_vertex(&bad[nbad].fx, "gw_vertex");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_COMPUTE;
    bad[nbad].entry = "gw_vertex"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_STAGE; bad[nbad].label = "vertex as compute"; nbad++;
    make_fragment_scalar(&bad[nbad].fx, "gw_frag_scalar");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "gw_frag_scalar"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_RETURN; bad[nbad].label = "fragment scalar"; nbad++;
    make_i24(&bad[nbad].fx, "gw_i24");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_COMPUTE;
    bad[nbad].entry = "gw_i24"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_TYPE; bad[nbad].label = "i24"; nbad++;
    make_compute_scalar_ret(&bad[nbad].fx, "gw_ret_const", 1, 1337);
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_COMPUTE;
    bad[nbad].entry = "gw_ret_const"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_RETURN; bad[nbad].label = "dropped const return"; nbad++;
    make_compute_scalar_ret(&bad[nbad].fx, "gw_ret_param", 2, 0);
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_COMPUTE;
    bad[nbad].entry = "gw_ret_param"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_RETURN; bad[nbad].label = "dropped param return"; nbad++;
    make_extra_metadata(&bad[nbad].fx, "gw_extra_md");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_COMPUTE;
    bad[nbad].entry = "gw_extra_md"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_METADATA; bad[nbad].label = "unsupported metadata"; nbad++;
    make_compute_buf_sized(&bad[nbad].fx, "gw_buf_size8", 8, 8);
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_COMPUTE;
    bad[nbad].entry = "gw_buf_size8"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_METADATA; bad[nbad].label = "buffer size8 align8"; nbad++;
    make_compute_buf_sized(&bad[nbad].fx, "gw_buf_align2", 4, 2);
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_COMPUTE;
    bad[nbad].entry = "gw_buf_align2"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_METADATA; bad[nbad].label = "buffer size4 align2"; nbad++;
    make_compute_buf_sized(&bad[nbad].fx, "gw_buf_align8", 4, 8);
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_COMPUTE;
    bad[nbad].entry = "gw_buf_align8"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_METADATA; bad[nbad].label = "buffer size4 align8"; nbad++;
    make_fragment_bad_output(&bad[nbad].fx, "gw_frag_depth");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "gw_frag_depth"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_RETURN; bad[nbad].label = "fragment depth output"; nbad++;
    make_fragment_bad_type_output(&bad[nbad].fx, "gw_frag_uint");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "gw_frag_uint"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_RETURN; bad[nbad].label = "fragment uint output type"; nbad++;
    make_fragment_multi_output(&bad[nbad].fx, "gw_frag_multi");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "gw_frag_multi"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_RETURN; bad[nbad].label = "fragment multiple outputs"; nbad++;
    make_fragment_rt(&bad[nbad].fx, "gw_frag_rt1", 1);
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "gw_frag_rt1"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_RETURN; bad[nbad].label = "fragment nonzero RT1"; nbad++;
    make_fragment_rt(&bad[nbad].fx, "gw_frag_rt7", 7);
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "gw_frag_rt7"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_RETURN; bad[nbad].label = "fragment nonzero RT7"; nbad++;
    make_fragment0(&bad[nbad].fx, "gw_fragment0");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "gw_fragment0"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_RETURN; bad[nbad].label = "fragment void return"; nbad++;
    make_compute_scalar_ex(&bad[nbad].fx, "gw,bad", NVMTL_AIR_SEM_LINK_EXTERNAL,
                           "air64_v28-apple-macosx26.7.0");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_COMPUTE;
    bad[nbad].entry = "gw_scalar"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_NAME; bad[nbad].label = "unsafe decoded name"; nbad++;
    make_compute_scalar(&bad[nbad].fx, "gw_scalar");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_COMPUTE;
    bad[nbad].entry = "gw_other"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_ENTRY_MISMATCH; bad[nbad].label = "entry mismatch"; nbad++;
    make_compute_scalar(&bad[nbad].fx, "gw_scalar");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    bad[nbad].entry = "gw_scalar"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_STAGE; bad[nbad].label = "stage mismatch"; nbad++;
    make_compute_scalar_ex(&bad[nbad].fx, "gw_scalar", NVMTL_AIR_SEM_LINK_EXTERNAL,
                           "air64 bad\n");
    bad[nbad].stage = NVMTL_AIR_GATEWAY_STAGE_COMPUTE;
    bad[nbad].entry = "gw_scalar"; bad[nbad].status = NVMTL_AIR_GATEWAY_ERR_GUARD;
    bad[nbad].reason = NVMTL_AIR_GATEWAY_GUARD_STRING; bad[nbad].label = "unsafe triple"; nbad++;

    for (int i = 0; i < nbad; i++) {
        reset_decoder_counts();
        int rc = gw_call(&bad[i].fx, bad[i].stage, bad[i].entry, cdir, 0u, &res, &diag);
        g_checks++;
        if (rc != bad[i].status) {
            fprintf(stderr, "FAIL guard %s: rc=%d expected=%d (%s)\n", bad[i].label, rc,
                    bad[i].status, nullarc_air_gateway_status_str(rc));
            g_failures++;
        }
        g_checks++;
        if (diag.guard_reason != bad[i].reason) {
            fprintf(stderr, "FAIL guard %s: reason=%u expected=%u (%s)\n", bad[i].label,
                    diag.guard_reason, bad[i].reason,
                    nullarc_air_gateway_guard_reason_str((int)diag.guard_reason));
            g_failures++;
        }
        CHECK(res.text == NULL);
        CHECK_EQ(res.text_len, 0u);
        CHECK_EQ(g_decode_calls, 1);
        CHECK_EQ(g_text_calls, 0);
    }
    int files = 0, tmp = 0, badn = 0;
    CHECK_EQ(ns_stats(cdir, &files, &tmp, &badn), 0);
    (void)files; (void)tmp; (void)badn;

    /* Decoder/container/unsupported input refusals. */
    case_dir(root, "badinputs", cdir, sizeof cdir);
    reset_decoder_counts();
    fixture_t callfx; make_call_instruction(&callfx, "gw_call");
    CHECK_EQ(gw_call(&callfx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_call", cdir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK_EQ(diag.decode_status, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    CHECK(res.text == NULL);
    fixture_t v1; make_version1(&v1, "gw_v1");
    CHECK_EQ(gw_call(&v1, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_v1", cdir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK_EQ(diag.decode_status, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_VERSION);
    fixture_t trunc = scalar; trunc.size -= 1u;
    CHECK_EQ(gw_call(&trunc, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK(diag.decode_status != NVMTL_AIR_DECODE_OK);
    for (size_t n = 0; n <= 3u; n++) {
        uint8_t junk[4] = {0u, 0u, 0u, 0u};
        nvmtl_air_gateway_result_t r2; nvmtl_air_gateway_diag_t d2;
        CHECK_EQ(nullarc_air_gateway_bytes_to_text(junk, n, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                                   "gw_scalar", cdir, 0u, &r2, &d2),
                 NVMTL_AIR_GATEWAY_ERR_CONTAINER);
        CHECK(r2.text == NULL);
    }
    uint32_t badmagic[1] = {0u};
    nvmtl_air_gateway_result_t r2; nvmtl_air_gateway_diag_t d2;
    CHECK_EQ(nullarc_air_gateway_bytes_to_text((const uint8_t *)badmagic, 4u,
                                               NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                               "gw_scalar", cdir, 0u, &r2, &d2),
             NVMTL_AIR_GATEWAY_ERR_CONTAINER);
    fixture_t wrapbad; make_wrapped(&scalar, &wrapbad);
    nvmtl_cache_put32(wrapbad.data + 4u, 1u); /* wrapper version 1 */
    CHECK_EQ(gw_call(&wrapbad, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_ERR_CONTAINER);
    fixture_t wraptrail; make_wrapped(&scalar, &wraptrail);
    wraptrail.size -= 1u;
    CHECK_EQ(gw_call(&wraptrail, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_ERR_CONTAINER);
    CHECK_EQ(ns_stats(cdir, &files, &tmp, &badn), 0);
}

static void test_cache_cold_warm(const char *root)
{
    char cdir[PATH_MAX], path[PATH_MAX], nsp[PATH_MAX];
    case_dir(root, "coldwarm", cdir, sizeof cdir);
    fixture_t fx; make_compute_scalar(&fx, "gw_scalar");
    nvmtl_air_gateway_result_t cold, warm; nvmtl_air_gateway_diag_t dc, dw;

    reset_decoder_counts();
    CHECK_EQ(gw_call(&fx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &cold, &dc),
             NVMTL_AIR_GATEWAY_OK);
    expect_text(&cold, expected_scalar_text);
    CHECK_EQ(cold.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
    CHECK_EQ(dc.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS);
    CHECK_EQ(dc.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_STORED);
    CHECK_EQ(g_decode_calls, 1);
    CHECK_EQ(g_text_calls, 1);
    CHECK(path_for(cdir, &fx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", 0u,
                   path, sizeof path));
    CHECK(file_exists(path));
    ns_dir(cdir, nsp, sizeof nsp);
    CHECK(ensure_dir(nsp));
    check_cache_clean(cdir, 1);

    reset_decoder_counts();
    CHECK_EQ(gw_call(&fx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &warm, &dw),
             NVMTL_AIR_GATEWAY_OK);
    expect_text(&warm, expected_scalar_text);
    CHECK_EQ(warm.text_len, cold.text_len);
    CHECK(memcmp(warm.text, cold.text, cold.text_len) == 0);
    CHECK(memcmp(warm.source_sha256, cold.source_sha256, 32u) == 0);
    CHECK(memcmp(warm.text_sha256, cold.text_sha256, 32u) == 0);
    CHECK(memcmp(dw.source_sha256, dc.source_sha256, 32u) == 0);
    CHECK_EQ(warm.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
    CHECK_EQ(dw.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
    CHECK_EQ(dw.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_SKIPPED);
    CHECK_EQ(dw.guard_reason, NVMTL_AIR_GATEWAY_GUARD_OK);
    CHECK_EQ(g_decode_calls, 0);
    CHECK_EQ(g_text_calls, 0);
    check_cache_clean(cdir, 1);

    /* Cache file carries the gateway record kind, not legacy AIR text kind 3. */
    size_t flen = 0;
    uint8_t *fbuf = read_file_mem(path, &flen);
    CHECK(fbuf != NULL);
    if (fbuf) {
        const uint8_t *pl = NULL; size_t plen = 0;
        CHECK_EQ(nvmtl_cache_decode(fbuf, flen, NVMTL_AIR_GATEWAY_MAX_PAYLOAD_BYTES,
                                    NVMTL_AIR_GATEWAY_RECORD_KIND, &pl, &plen), NVMTL_CACHE_OK);
        CHECK(pl != NULL && plen > NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES);
        if (pl && plen >= NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES) {
            CHECK_EQ(nvmtl_cache_get32(pl + 12u), NVMTL_AIR_GATEWAY_DECODER_ID_V3);
            CHECK_EQ(nvmtl_cache_get32(pl + 12u), 0x00010004u);
        }
        CHECK_EQ(nvmtl_cache_decode(fbuf, flen, NVMTL_AIR_GATEWAY_MAX_PAYLOAD_BYTES,
                                    NVMTL_CACHE_KIND_AIR_TEXT, &pl, &plen), NVMTL_CACHE_ERR_KIND);
        CHECK_EQ(nvmtl_cache_get16(fbuf + 6u), NVMTL_AIR_GATEWAY_RECORD_KIND);
        free(fbuf);
    }
    nullarc_air_gateway_free(&cold);
    nullarc_air_gateway_free(&warm);

    /* Mixed scalar-then-buffer cold/warm parity. */
    fixture_t ff;
    make_compute_scalar_then_buf(&ff, "gw_scalar_buf");
    CHECK_EQ(gw_call(&ff, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar_buf", cdir, 0u, &cold, &dc),
             NVMTL_AIR_GATEWAY_OK);
    CHECK_HAS(cold.text, "define void @gw_scalar_buf(i32 %0, ptr addrspace(1) %1)");
    CHECK_EQ(gw_call(&ff, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar_buf", cdir, 0u, &warm, &dw),
             NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(warm.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
    CHECK_EQ(dw.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
    CHECK_EQ(warm.text_len, cold.text_len);
    if (cold.text && warm.text) CHECK(memcmp(cold.text, warm.text, cold.text_len) == 0);
    nullarc_air_gateway_free(&cold);
    nullarc_air_gateway_free(&warm);
    check_cache_clean(cdir, 2);
}

/* ---- record/payload corruption and identity-mutation helpers ---- */
enum {
    MUT_NONE = 0,
    MUT_MAGIC, MUT_VERSION, MUT_ABI, MUT_DECODER, MUT_DECODER_OLD, MUT_STAGE, MUT_OPTIONS,
    MUT_SRC_SIZE, MUT_TEXT_LEN, MUT_RESERVED, MUT_SRC_SHA, MUT_TEXT_SHA,
    MUT_ENTRY, MUT_TEXT_BYTE, MUT_TEXT_NONCANON
};

static void mutate_payload(uint8_t *pl, size_t plen, int mut)
{
    switch (mut) {
    case MUT_MAGIC: pl[0] ^= 1u; break;
    case MUT_VERSION: nvmtl_cache_put32(pl + 4u, 2u); break;
    case MUT_ABI: nvmtl_cache_put32(pl + 8u, 1u); break;
    case MUT_DECODER: pl[12] ^= 1u; break;
    case MUT_DECODER_OLD: nvmtl_cache_put32(pl + 12u, 0x00010002u); break;
    case MUT_STAGE: pl[16] = (uint8_t)(pl[16] == 1u ? 3u : 1u); break;
    case MUT_OPTIONS: pl[20] = 1u; break;
    case MUT_SRC_SIZE: pl[24] ^= 1u; break;
    case MUT_TEXT_LEN: {
        uint32_t t = nvmtl_cache_get32(pl + 32u);
        nvmtl_cache_put32(pl + 32u, t + 1u);
        break;
    }
    case MUT_RESERVED: pl[36] = 1u; break;
    case MUT_SRC_SHA: pl[40] ^= 1u; break;
    case MUT_TEXT_SHA: pl[72] ^= 1u; break;
    case MUT_ENTRY: pl[104] = 'z'; break;
    case MUT_TEXT_BYTE:
        if (plen > NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES)
            pl[NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES] ^= 1u;
        break;
    case MUT_TEXT_NONCANON: {
        const size_t tlen = plen - NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES;
        uint8_t sha[32];
        if (tlen > 0u) {
            pl[NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES] = 0x01u;
            CC_SHA256(pl + NVMTL_AIR_GATEWAY_PAYLOAD_HEADER_BYTES, (CC_LONG)tlen, sha);
            memcpy(pl + 72u, sha, 32u);
        }
        break;
    }
    default: break;
    }
}

static int load_payload(const char *path, uint8_t **out_pl, size_t *out_len)
{
    size_t flen = 0;
    uint8_t *fb = read_file_mem(path, &flen);
    if (!fb) return 0;
    const uint8_t *pl = NULL; size_t plen = 0;
    if (nvmtl_cache_decode(fb, flen, NVMTL_AIR_GATEWAY_MAX_PAYLOAD_BYTES,
                           NVMTL_AIR_GATEWAY_RECORD_KIND, &pl, &plen) != NVMTL_CACHE_OK) {
        free(fb);
        return 0;
    }
    uint8_t *copy = (uint8_t *)malloc(plen);
    if (!copy) { free(fb); return 0; }
    memcpy(copy, pl, plen);
    free(fb);
    *out_pl = copy;
    *out_len = plen;
    return 1;
}

static int store_payload(const char *path, const uint8_t *pl, size_t plen, uint16_t kind)
{
    const size_t rlen = nvmtl_cache_encoded_size(plen);
    if (!rlen) return 0;
    uint8_t *rec = (uint8_t *)malloc(rlen);
    if (!rec) return 0;
    int ok = nvmtl_cache_encode(rec, rlen, pl, plen, kind) == 0 &&
             write_file_mem(path, rec, rlen);
    free(rec);
    return ok;
}

static void test_decoder_revision_isolation(const char *root)
{
    char cdir[PATH_MAX], newpath[PATH_MAX], oldpath[PATH_MAX], oldns[PATH_MAX];
    case_dir(root, "rev1", cdir, sizeof cdir);
    fixture_t fx; make_compute_scalar(&fx, "gw_scalar");
    nvmtl_air_gateway_result_t res; nvmtl_air_gateway_diag_t diag;
    CHECK_EQ(NVMTL_AIR_GATEWAY_DECODER_REVISION, 4u);
    CHECK_EQ(NVMTL_AIR_GATEWAY_DECODER_ID_V3, 0x00010004u);
    CHECK_EQ(NVMTL_AIR_GATEWAY_DECODER_ID_V2, 0x00010003u);
    CHECK_EQ(NVMTL_AIR_GATEWAY_DECODER_ID_V1, 0x00010002u);

    /* Seed a stale Item 317 v1 namespace entry with the old ABI/decoder id;
     * the v2 gateway must never read/return it and must leave it untouched. */
    CHECK_EQ(gw_call(&fx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(diag.decoder_id, 0x00010004u);
    nullarc_air_gateway_free(&res);
    CHECK(path_for(cdir, &fx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", 0u,
                   newpath, sizeof newpath));
    uint8_t *pl = NULL; size_t plen = 0;
    CHECK(load_payload(newpath, &pl, &plen));
    if (pl) {
        CHECK_EQ(nvmtl_cache_get32(pl + 12u), 0x00010004u);
        nvmtl_cache_put32(pl + 12u, 0x00010002u);
        CHECK(legacy_gateway_path_for(cdir, &fx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                      "gw_scalar", 0u, 0x00010002u,
                                      oldpath, sizeof oldpath));
        snprintf(oldns, sizeof oldns, "%s/air-cache-gateway-v1", cdir);
        CHECK(ensure_dir(oldns));
        CHECK(strcmp(oldpath, newpath) != 0);
        CHECK(store_payload(oldpath, pl, plen, NVMTL_AIR_GATEWAY_RECORD_KIND));
        free(pl);
        CHECK_EQ(unlink(newpath), 0);
        size_t old_len = 0;
        uint8_t *old_before = read_file_mem(oldpath, &old_len);
        CHECK(old_before != NULL);
        reset_decoder_counts();
        CHECK_EQ(gw_call(&fx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &res, &diag),
                 NVMTL_AIR_GATEWAY_OK);
        expect_text(&res, expected_scalar_text);
        CHECK_EQ(res.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
        CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS);
        CHECK_EQ(diag.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_STORED);
        CHECK_EQ(diag.decoder_id, 0x00010004u);
        CHECK_EQ(g_decode_calls, 1);
        nullarc_air_gateway_free(&res);
        CHECK(file_exists(newpath));
        CHECK(file_exists(oldpath));
        size_t old_len_after = 0;
        uint8_t *old_after = read_file_mem(oldpath, &old_len_after);
        CHECK(old_after != NULL);
        if (old_before && old_after)
            CHECK(old_len == old_len_after && memcmp(old_before, old_after, old_len) == 0);
        free(old_before);
        free(old_after);
        reset_decoder_counts();
        CHECK_EQ(gw_call(&fx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &res, &diag),
                 NVMTL_AIR_GATEWAY_OK);
        expect_text(&res, expected_scalar_text);
        CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
        CHECK_EQ(diag.decoder_id, 0x00010004u);
        CHECK_EQ(g_decode_calls, 0);
        nullarc_air_gateway_free(&res);
        check_cache_clean(cdir, 1);
    }
}

static void test_cache_record_validation(const char *root)
{
    char cdir[PATH_MAX], path[PATH_MAX];
    case_dir(root, "record_validation", cdir, sizeof cdir);
    fixture_t fx; make_compute_scalar(&fx, "gw_scalar");
    nvmtl_air_gateway_result_t res; nvmtl_air_gateway_diag_t diag;
    CHECK_EQ(gw_call(&fx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    nullarc_air_gateway_free(&res);
    CHECK(path_for(cdir, &fx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", 0u, path, sizeof path));
    CHECK(file_exists(path));

    const struct { int mut; uint32_t reason; const char *label; } cases[] = {
        {MUT_MAGIC, NVMTL_AIR_GATEWAY_CACHE_REASON_PAYLOAD_FORMAT, "payload magic"},
        {MUT_VERSION, NVMTL_AIR_GATEWAY_CACHE_REASON_PAYLOAD_FORMAT, "payload version"},
        {MUT_ABI, NVMTL_AIR_GATEWAY_CACHE_REASON_PAYLOAD_FORMAT, "payload abi"},
        {MUT_RESERVED, NVMTL_AIR_GATEWAY_CACHE_REASON_PAYLOAD_FORMAT, "payload reserved"},
        {MUT_TEXT_LEN, NVMTL_AIR_GATEWAY_CACHE_REASON_PAYLOAD_FORMAT, "payload text len"},
        {MUT_DECODER, NVMTL_AIR_GATEWAY_CACHE_REASON_IDENTITY, "decoder identity"},
        {MUT_DECODER_OLD, NVMTL_AIR_GATEWAY_CACHE_REASON_IDENTITY, "old decoder identity"},
        {MUT_STAGE, NVMTL_AIR_GATEWAY_CACHE_REASON_IDENTITY, "stage identity"},
        {MUT_OPTIONS, NVMTL_AIR_GATEWAY_CACHE_REASON_IDENTITY, "options identity"},
        {MUT_SRC_SIZE, NVMTL_AIR_GATEWAY_CACHE_REASON_IDENTITY, "source size identity"},
        {MUT_SRC_SHA, NVMTL_AIR_GATEWAY_CACHE_REASON_IDENTITY, "source sha identity"},
        {MUT_ENTRY, NVMTL_AIR_GATEWAY_CACHE_REASON_IDENTITY, "entry identity"},
        {MUT_TEXT_SHA, NVMTL_AIR_GATEWAY_CACHE_REASON_TEXT_HASH, "text sha"},
        {MUT_TEXT_BYTE, NVMTL_AIR_GATEWAY_CACHE_REASON_TEXT_HASH, "text byte"},
        {MUT_TEXT_NONCANON, NVMTL_AIR_GATEWAY_CACHE_REASON_TEXT_FORMAT, "text format"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint8_t *pl = NULL; size_t plen = 0;
        CHECK(load_payload(path, &pl, &plen));
        if (!pl) continue;
        mutate_payload(pl, plen, cases[i].mut);
        CHECK(store_payload(path, pl, plen, NVMTL_AIR_GATEWAY_RECORD_KIND));
        free(pl);
        reset_decoder_counts();
        int rc = gw_call(&fx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &res, &diag);
        g_checks++;
        if (rc != NVMTL_AIR_GATEWAY_OK) {
            fprintf(stderr, "FAIL record mutation %s: rc=%d\n", cases[i].label, rc);
            g_failures++;
        }
        expect_text(&res, expected_scalar_text);
        CHECK_EQ(res.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
        CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_REJECTED);
        CHECK_EQ(diag.cache_reason, cases[i].reason);
        CHECK_EQ(diag.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_STORED);
        CHECK_EQ(g_decode_calls, 1);
        nullarc_air_gateway_free(&res);
        check_cache_clean(cdir, 1);
    }

    /* Record-level corruption and bounds. */
    for (int round = 0; round < 6; round++) {
        size_t flen = 0;
        uint8_t *fb = read_file_mem(path, &flen);
        CHECK(fb != NULL);
        if (!fb) break;
        int ok = 1;
        if (round == 0) {
            ok = write_file_mem(path, fb, 20u); /* truncated record header */
        } else if (round == 1) {
            size_t big = NVMTL_AIR_GATEWAY_MAX_RECORD_BYTES + 1u;
            uint8_t *z = (uint8_t *)calloc(1u, big);
            CHECK(z != NULL);
            if (z) { ok = write_file_mem(path, z, big); free(z); }
        } else if (round == 2) {
            uint8_t *ext = (uint8_t *)malloc(flen + 1u);
            CHECK(ext != NULL);
            if (ext) { memcpy(ext, fb, flen); ext[flen] = 0x5au; ok = write_file_mem(path, ext, flen + 1u); free(ext); }
        } else if (round == 3) {
            fb[flen - 1u] ^= 1u; /* payload checksum mismatch */
            ok = write_file_mem(path, fb, flen);
        } else if (round == 4) {
            fb[0] ^= 1u; /* record magic */
            ok = write_file_mem(path, fb, flen);
        } else {
            const uint8_t *pl = NULL; size_t plen = 0;
            if (nvmtl_cache_decode(fb, flen, NVMTL_AIR_GATEWAY_MAX_PAYLOAD_BYTES,
                                   NVMTL_AIR_GATEWAY_RECORD_KIND, &pl, &plen) == NVMTL_CACHE_OK) {
                uint8_t *copy = (uint8_t *)malloc(plen);
                CHECK(copy != NULL);
                if (copy) {
                    memcpy(copy, pl, plen);
                    ok = store_payload(path, copy, plen, NVMTL_CACHE_KIND_AIR_TEXT);
                    free(copy);
                } else ok = 0;
            } else {
                ok = 0;
            }
        }
        free(fb);
        CHECK(ok);
        reset_decoder_counts();
        CHECK_EQ(gw_call(&fx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &res, &diag),
                 NVMTL_AIR_GATEWAY_OK);
        expect_text(&res, expected_scalar_text);
        CHECK_EQ(res.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
        CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_REJECTED);
        CHECK_EQ(diag.cache_reason, NVMTL_AIR_GATEWAY_CACHE_REASON_RECORD_FORMAT);
        CHECK_EQ(diag.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_STORED);
        nullarc_air_gateway_free(&res);
        check_cache_clean(cdir, 1);
    }
    /* Final warm hit after all regenerations. */
    reset_decoder_counts();
    CHECK_EQ(gw_call(&fx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    expect_text(&res, expected_scalar_text);
    CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
    CHECK_EQ(g_decode_calls, 0);
    nullarc_air_gateway_free(&res);
}

static void test_cache_swaps_and_legacy(const char *root)
{
    char cdir[PATH_MAX], pa[PATH_MAX], pb[PATH_MAX];
    case_dir(root, "swaps", cdir, sizeof cdir);
    fixture_t a, b;
    make_compute_scalar(&a, "gw_scalar");
    make_compute_scalar2(&b, "gw_scalar2");
    nvmtl_air_gateway_result_t res; nvmtl_air_gateway_diag_t diag;

    CHECK_EQ(gw_call(&a, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK); nullarc_air_gateway_free(&res);
    CHECK_EQ(gw_call(&b, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar2", cdir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK); nullarc_air_gateway_free(&res);
    check_cache_clean(cdir, 2);
    CHECK(path_for(cdir, &a, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", 0u, pa, sizeof pa));
    CHECK(path_for(cdir, &b, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar2", 0u, pb, sizeof pb));

    /* Foreign valid compute record (different entry/source) swapped into A's path. */
    size_t blen = 0; uint8_t *bbuf = read_file_mem(pb, &blen);
    CHECK(bbuf != NULL);
    if (bbuf) {
        CHECK(write_file_mem(pa, bbuf, blen));
        free(bbuf);
        reset_decoder_counts();
        CHECK_EQ(gw_call(&a, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &res, &diag),
                 NVMTL_AIR_GATEWAY_OK);
        expect_text(&res, expected_scalar_text);
        CHECK_EQ(res.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
        CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_REJECTED);
        CHECK_EQ(diag.cache_reason, NVMTL_AIR_GATEWAY_CACHE_REASON_IDENTITY);
        nullarc_air_gateway_free(&res);
        reset_decoder_counts();
        CHECK_EQ(gw_call(&a, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &res, &diag),
                 NVMTL_AIR_GATEWAY_OK);
        expect_text(&res, expected_scalar_text);
        CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
        CHECK_EQ(g_decode_calls, 0);
        nullarc_air_gateway_free(&res);
    }
    check_cache_clean(cdir, 2);

    /* Legacy cache isolation: a legacy a1 AIR text leaf (naming the same source
     * sha256) and a legacy kind-3 NVC1 record are never read, changed or removed. */
    char ldir[PATH_MAX];
    case_dir(root, "legacy", ldir, sizeof ldir);
    uint8_t src_sha[32];
    CC_SHA256(a.data, (CC_LONG)a.size, src_sha);
    char hex[65];
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < 32u; i++) {
        hex[2u * i] = hx[src_sha[i] >> 4];
        hex[2u * i + 1u] = hx[src_sha[i] & 0x0fu];
    }
    hex[64] = 0;
    char legacy1[PATH_MAX], legacy2[PATH_MAX];
    snprintf(legacy1, sizeof legacy1, "%s/%s.u2.a1.cll", ldir, hex);
    snprintf(legacy2, sizeof legacy2, "%s/%s.u0.a1.cll", ldir, hex);
    const char *legacy_text = "legacy air text sentinel\n";
    CHECK(write_file_mem(legacy1, legacy_text, strlen(legacy_text)));
    const char *kind3_text = "legacy kind3 sentinel\n";
    const size_t k3len = strlen(kind3_text);
    const size_t k3rlen = nvmtl_cache_encoded_size(k3len);
    uint8_t *k3rec = (uint8_t *)malloc(k3rlen);
    CHECK(k3rec != NULL);
    if (k3rec) {
        CHECK_EQ(nvmtl_cache_encode(k3rec, k3rlen, kind3_text, k3len,
                                    NVMTL_CACHE_KIND_AIR_TEXT), 0);
        CHECK(write_file_mem(legacy2, k3rec, k3rlen));
        free(k3rec);
    }
    size_t l1len = 0, l2len = 0;
    uint8_t *l1 = read_file_mem(legacy1, &l1len);
    uint8_t *l2 = read_file_mem(legacy2, &l2len);
    CHECK(l1 != NULL && l2 != NULL);
    reset_decoder_counts();
    CHECK_EQ(gw_call(&a, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", ldir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    expect_text(&res, expected_scalar_text);
    CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS);
    CHECK_EQ(diag.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_STORED);
    CHECK_EQ(g_decode_calls, 1);
    CHECK_HAS(res.text, "define void @gw_scalar");
    nullarc_air_gateway_free(&res);
    CHECK_EQ(gw_call(&a, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", ldir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
    expect_text(&res, expected_scalar_text);
    nullarc_air_gateway_free(&res);
    /* Legacy files unchanged. */
    {
        size_t n1 = 0, n2 = 0;
        uint8_t *c1 = read_file_mem(legacy1, &n1);
        uint8_t *c2 = read_file_mem(legacy2, &n2);
        CHECK(c1 && c2);
        if (c1 && l1) CHECK(n1 == l1len && memcmp(c1, l1, n1) == 0);
        if (c2 && l2) CHECK(n2 == l2len && memcmp(c2, l2, n2) == 0);
        free(c1); free(c2);
    }
    free(l1); free(l2);
    check_cache_clean(ldir, 1);
    CHECK(file_exists(legacy1));
    CHECK(file_exists(legacy2));
}

static void test_concurrent_writers(const char *root)
{
    char cdir[PATH_MAX];
    case_dir(root, "concurrent", cdir, sizeof cdir);
    fixture_t fx; make_compute_scalar(&fx, "gw_scalar");
    const int nchildren = 6;
    pid_t pids[6];
    fflush(NULL);
    for (int i = 0; i < nchildren; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            nvmtl_air_gateway_result_t r;
            nvmtl_air_gateway_diag_t d;
            for (int k = 0; k < 3; k++) {
                memset(&r, 0, sizeof r); memset(&d, 0, sizeof d);
                int rc = nullarc_air_gateway_bytes_to_text(fx.data, fx.size,
                                                           NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                                           "gw_scalar", cdir, 0u, &r, &d);
                if (rc != NVMTL_AIR_GATEWAY_OK || !r.text ||
                    r.text_len != strlen(expected_scalar_text) ||
                    strcmp(r.text, expected_scalar_text) != 0) {
                    nullarc_air_gateway_free(&r);
                    _exit(1);
                }
                nullarc_air_gateway_free(&r);
            }
            _exit(0);
        }
        pids[i] = pid;
        CHECK(pid > 0);
    }
    for (int i = 0; i < nchildren; i++) {
        if (pids[i] <= 0) continue;
        int st = 0;
        CHECK_EQ(waitpid(pids[i], &st, 0), pids[i]);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }
    check_cache_clean(cdir, 1);
    nvmtl_air_gateway_result_t res; nvmtl_air_gateway_diag_t diag;
    reset_decoder_counts();
    CHECK_EQ(gw_call(&fx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    expect_text(&res, expected_scalar_text);
    CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
    CHECK_EQ(g_decode_calls, 0);
    nullarc_air_gateway_free(&res);
}

static void test_unwritable_cache(const char *root)
{
    char cdir[PATH_MAX], nsp[PATH_MAX], path[PATH_MAX];
    fixture_t a; make_compute_scalar(&a, "gw_scalar");
    fixture_t b; make_compute_scalar2(&b, "gw_scalar2");
    nvmtl_air_gateway_result_t res; nvmtl_air_gateway_diag_t diag;

    /* Root exists but is read-only: namespace cannot be created, cold output still correct. */
    case_dir(root, "unwritable_root", cdir, sizeof cdir);
    CHECK_EQ(chmod(cdir, 0500), 0);
    reset_decoder_counts();
    CHECK_EQ(gw_call(&a, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    expect_text(&res, expected_scalar_text);
    CHECK_EQ(res.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
    CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS);
    CHECK_EQ(diag.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_FAILED);
    CHECK_EQ(g_decode_calls, 1);
    nullarc_air_gateway_free(&res);
    ns_dir(cdir, nsp, sizeof nsp);
    struct stat st;
    CHECK(lstat(nsp, &st) != 0);
    CHECK_EQ(chmod(cdir, 0700), 0);

    /* Namespace exists but is read-only: existing warm entries still read
     * (dir x/r), a new key's store fails without temp leftovers. */
    case_dir(root, "unwritable_ns", cdir, sizeof cdir);
    CHECK_EQ(gw_call(&a, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    nullarc_air_gateway_free(&res);
    ns_dir(cdir, nsp, sizeof nsp);
    CHECK_EQ(chmod(nsp, 0500), 0);
    reset_decoder_counts();
    CHECK_EQ(gw_call(&b, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar2", cdir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    CHECK_HAS(res.text, "define void @gw_scalar2(i32 %0, i32 %1)");
    CHECK_EQ(res.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
    CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS);
    CHECK_EQ(diag.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_FAILED);
    CHECK_EQ(g_decode_calls, 1);
    nullarc_air_gateway_free(&res);
    CHECK_EQ(chmod(nsp, 0700), 0);
    check_cache_clean(cdir, 1);
    CHECK(!(path_for(cdir, &b, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar2", 0u,
                     path, sizeof path) && file_exists(path)));

    /* Cache dir is a regular file or missing: unavailable, cold output still correct. */
    case_dir(root, "bad_cache_root", cdir, sizeof cdir);
    char notdir[PATH_MAX];
    snprintf(notdir, sizeof notdir, "%s/not_a_dir", cdir);
    CHECK(write_file_mem(notdir, "x", 1u));
    CHECK_EQ(gw_call(&a, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", notdir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    expect_text(&res, expected_scalar_text);
    CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_UNAVAILABLE);
    CHECK_EQ(diag.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_UNAVAILABLE);
    nullarc_air_gateway_free(&res);
    char missing[PATH_MAX];
    snprintf(missing, sizeof missing, "%s/missing_cache_root", cdir);
    CHECK_EQ(gw_call(&a, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", missing, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    expect_text(&res, expected_scalar_text);
    CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_UNAVAILABLE);
    CHECK_EQ(diag.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_UNAVAILABLE);
    nullarc_air_gateway_free(&res);
}

static void test_bypass_and_fail_closed(const char *root)
{
    char cdir[PATH_MAX], path[PATH_MAX];
    case_dir(root, "bypass", cdir, sizeof cdir);
    fixture_t fx; make_compute_scalar(&fx, "gw_scalar");
    fixture_t fx2; make_compute_scalar2(&fx2, "gw_scalar2");
    nvmtl_air_gateway_result_t res; nvmtl_air_gateway_diag_t diag;

    reset_decoder_counts();
    CHECK_EQ(gw_call(&fx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    expect_text(&res, expected_scalar_text);
    CHECK_EQ(g_decode_calls, 1);
    CHECK_EQ(g_text_calls, 1);
    nullarc_air_gateway_free(&res);

    /* Warm hit returns the cached text with zero decoder/text-emitter calls. */
    reset_decoder_counts();
    CHECK_EQ(gw_call(&fx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    expect_text(&res, expected_scalar_text);
    CHECK_EQ(res.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
    CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
    CHECK_EQ(g_decode_calls, 0);
    CHECK_EQ(g_text_calls, 0);
    nullarc_air_gateway_free(&res);

    /* With the decoder forced to fail, a warm hit still succeeds; a new cold
     * input fails closed with no output and no cache record (no fallback). */
    g_decode_fail = 1;
    g_decode_calls = 0;
    g_text_calls = 0;
    CHECK_EQ(gw_call(&fx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    expect_text(&res, expected_scalar_text);
    CHECK_EQ(g_decode_calls, 0);
    CHECK_EQ(g_text_calls, 0);
    nullarc_air_gateway_free(&res);
    CHECK_EQ(gw_call(&fx2, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar2", cdir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK(res.text == NULL);
    CHECK_EQ(diag.decode_status, NVMTL_AIR_DECODE_ERR_MALFORMED);
    CHECK(!(path_for(cdir, &fx2, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar2", 0u,
                     path, sizeof path) && file_exists(path)));
    CHECK_EQ(g_decode_calls, 1);
    CHECK_EQ(g_text_calls, 0);
    CHECK_EQ(gw_call(&fx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", NULL, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK(res.text == NULL);
    CHECK_EQ(g_decode_calls, 2);
    CHECK_EQ(g_text_calls, 0);
    g_decode_fail = 0;

    /* Warm hit still works after the injected failure. */
    reset_decoder_counts();
    CHECK_EQ(gw_call(&fx, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar", cdir, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    expect_text(&res, expected_scalar_text);
    CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
    CHECK_EQ(g_decode_calls, 0);
    nullarc_air_gateway_free(&res);
    check_cache_clean(cdir, 1);
}

static void test_auto_mode(const char *root)
{
    char cdir[PATH_MAX], path[PATH_MAX], k0[65], k1[65];
    case_dir(root, "auto", cdir, sizeof cdir);
    fixture_t a, b, bad;
    make_compute_scalar(&a, "gw_scalar");
    make_compute_scalar2(&b, "gw_scalar2");
    make_compute_scalar_ret(&bad, "gw_auto_ret", 1, 7);
    nvmtl_air_gateway_result_t res, warm;
    nvmtl_air_gateway_diag_t diag, dw;

    /* Pure auto cache-key helper: deterministic, source/options bound, arg-checked. */
    CHECK_EQ(nullarc_air_gateway_cache_key_auto(a.data, a.size, 0u, k0), NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(strlen(k0), 64u);
    CHECK_EQ(nullarc_air_gateway_cache_key_auto(a.data, a.size, 0u, k1), NVMTL_AIR_GATEWAY_OK);
    CHECK_STR(k0, k1);
    CHECK_EQ(nullarc_air_gateway_cache_key_auto(a.data, a.size, 1u, k1), NVMTL_AIR_GATEWAY_OK);
    CHECK(strcmp(k0, k1) != 0);
    CHECK_EQ(nullarc_air_gateway_cache_key_auto(b.data, b.size, 0u, k1), NVMTL_AIR_GATEWAY_OK);
    CHECK(strcmp(k0, k1) != 0);
    CHECK_EQ(nullarc_air_gateway_cache_key_auto(NULL, 4u, 0u, k1), NVMTL_AIR_GATEWAY_ERR_ARG);
    CHECK_EQ(nullarc_air_gateway_cache_key_auto(a.data, a.size, 0u, NULL), NVMTL_AIR_GATEWAY_ERR_ARG);

    /* Auto cold discovery: stage/entry derived from decoded module, isolated cache. */
    reset_decoder_counts();
    CHECK_EQ(gw_call_auto(&a, 0u, NULL, cdir, 0u, &res, &diag), NVMTL_AIR_GATEWAY_OK);
    expect_text(&res, expected_scalar_text);
    CHECK_EQ(res.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
    CHECK_EQ(res.stage, NVMTL_AIR_GATEWAY_STAGE_COMPUTE);
    CHECK_STR(res.entry_name, "gw_scalar");
    CHECK_EQ(diag.status, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(diag.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
    CHECK_EQ(diag.stage, NVMTL_AIR_GATEWAY_STAGE_COMPUTE);
    CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS);
    CHECK_EQ(diag.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_STORED);
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_OK);
    CHECK_EQ(diag.decoder_id, NVMTL_AIR_GATEWAY_DECODER_ID_V3);
    CHECK_EQ(g_decode_calls, 1);
    CHECK_EQ(g_text_calls, 1);
    CHECK(auto_path_for(cdir, &a, 0u, path, sizeof path));
    CHECK(file_exists(path));
    check_cache_clean(cdir, 1);

    /* Auto warm: zero decoder/text calls, same text/entry/stage. */
    reset_decoder_counts();
    CHECK_EQ(gw_call_auto(&a, 0u, NULL, cdir, 0u, &warm, &dw), NVMTL_AIR_GATEWAY_OK);
    expect_text(&warm, expected_scalar_text);
    CHECK_EQ(warm.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
    CHECK_EQ(warm.stage, NVMTL_AIR_GATEWAY_STAGE_COMPUTE);
    CHECK_STR(warm.entry_name, "gw_scalar");
    CHECK_EQ(dw.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
    CHECK_EQ(dw.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_SKIPPED);
    CHECK_EQ(dw.guard_reason, NVMTL_AIR_GATEWAY_GUARD_OK);
    CHECK_EQ(g_decode_calls, 0);
    CHECK_EQ(g_text_calls, 0);
    CHECK_EQ(warm.text_len, res.text_len);
    CHECK(memcmp(warm.source_sha256, res.source_sha256, 32u) == 0);
    CHECK(memcmp(warm.text_sha256, res.text_sha256, 32u) == 0);
    nullarc_air_gateway_free(&warm);
    nullarc_air_gateway_free(&res);

    /* Auto expected stage/name: cold success, then warm; mismatch refuses without record. */
    char cdir2[PATH_MAX];
    case_dir(root, "auto_expected", cdir2, sizeof cdir2);
    reset_decoder_counts();
    CHECK_EQ(gw_call_auto(&b, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar2", cdir2, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    CHECK_HAS(res.text, "define void @gw_scalar2(i32 %0, i32 %1)");
    CHECK_HAS(res.text, "@gw_scalar2");
    CHECK_EQ(res.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
    CHECK_STR(res.entry_name, "gw_scalar2");
    CHECK_EQ(diag.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_STORED);
    nullarc_air_gateway_free(&res);
    reset_decoder_counts();
    CHECK_EQ(gw_call_auto(&b, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "gw_scalar2", cdir2, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_OK);
    CHECK_HAS(res.text, "define void @gw_scalar2(i32 %0, i32 %1)");
    CHECK_HAS(res.text, "@gw_scalar2");
    CHECK_EQ(res.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
    CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
    CHECK_EQ(g_decode_calls, 0);
    nullarc_air_gateway_free(&res);
    check_cache_clean(cdir2, 1);
    reset_decoder_counts();
    CHECK_EQ(gw_call_auto(&b, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "gw_scalar2", cdir2, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_STAGE);
    CHECK(res.text == NULL);
    CHECK_EQ(g_decode_calls, 0);
    CHECK_EQ(g_text_calls, 0);
    nullarc_air_gateway_free(&res);
    reset_decoder_counts();
    CHECK_EQ(gw_call_auto(&b, NVMTL_AIR_GATEWAY_STAGE_COMPUTE, "wrong_name", cdir2, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_ENTRY_MISMATCH);
    CHECK(res.text == NULL);
    CHECK_EQ(g_decode_calls, 0);
    nullarc_air_gateway_free(&res);

    /* Fresh cache: expected mismatch refuses before writing a record. */
    char cdir3[PATH_MAX];
    case_dir(root, "auto_mismatch_fresh", cdir3, sizeof cdir3);
    reset_decoder_counts();
    CHECK_EQ(gw_call_auto(&a, NVMTL_AIR_GATEWAY_STAGE_VERTEX, "gw_scalar", cdir3, 0u, &res, &diag),
             NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_STAGE);
    CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS);
    CHECK(res.text == NULL);
    CHECK_EQ(g_decode_calls, 1);
    CHECK_EQ(g_text_calls, 0);
    nullarc_air_gateway_free(&res);
    {
        char ns[PATH_MAX];
        snprintf(ns, sizeof ns, "%s/%s", cdir3, NVMTL_AIR_GATEWAY_CACHE_NAMESPACE);
        struct stat st;
        CHECK(lstat(ns, &st) != 0);
    }

    /* Auto corrupt record: rejected/discarded/regenerated from source bytes. */
    CHECK(auto_path_for(cdir, &a, 0u, path, sizeof path));
    CHECK(write_file_mem(path, "corrupt", 7u));
    reset_decoder_counts();
    CHECK_EQ(gw_call_auto(&a, 0u, NULL, cdir, 0u, &res, &diag), NVMTL_AIR_GATEWAY_OK);
    expect_text(&res, expected_scalar_text);
    CHECK_EQ(res.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
    CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_REJECTED);
    CHECK_EQ(diag.cache_reason, NVMTL_AIR_GATEWAY_CACHE_REASON_RECORD_FORMAT);
    CHECK_EQ(diag.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_STORED);
    CHECK_EQ(g_decode_calls, 1);
    nullarc_air_gateway_free(&res);
    check_cache_clean(cdir, 1);

    /* Auto argument/container/guard failures: no record, no fallback. */
    nvmtl_air_gateway_result_t r2; nvmtl_air_gateway_diag_t d2;
    CHECK_EQ(nullarc_air_gateway_bytes_to_text_auto(a.data, a.size, 0u, NULL, cdir, 1u, &r2, &d2),
             NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_OPTIONS);
    CHECK(r2.text == NULL);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text_auto(a.data, a.size, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                                                    NULL, cdir, 0u, &r2, &d2),
             NVMTL_AIR_GATEWAY_ERR_ARG);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text_auto(a.data, a.size, 0u, "bad,name",
                                                    cdir, 0u, &r2, &d2),
             NVMTL_AIR_GATEWAY_ERR_ARG);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text_auto(NULL, 4u, 0u, NULL, cdir, 0u, &r2, &d2),
             NVMTL_AIR_GATEWAY_ERR_ARG);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text_auto(a.data, 0u, 0u, NULL, cdir, 0u, &r2, &d2),
             NVMTL_AIR_GATEWAY_ERR_CONTAINER);
    CHECK_EQ(nullarc_air_gateway_bytes_to_text_auto(a.data,
                                                    (size_t)NVMTL_AIR_GATEWAY_MAX_INPUT_BYTES + 1u,
                                                    0u, NULL, cdir, 0u, &r2, &d2),
             NVMTL_AIR_GATEWAY_ERR_OVERSIZE);
    CHECK(r2.text == NULL);
    reset_decoder_counts();
    CHECK_EQ(gw_call_auto(&bad, 0u, NULL, cdir, 0u, &r2, &d2), NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(d2.guard_reason, NVMTL_AIR_GATEWAY_GUARD_RETURN);
    CHECK_EQ(g_decode_calls, 1);
    CHECK_EQ(g_text_calls, 0);
    CHECK(r2.text == NULL);
    nullarc_air_gateway_free(&r2);
    check_cache_clean(cdir, 1);

    /* Auto cache stays isolated from legacy .cll/kind-3 leaves and the v1 gateway namespace. */
    char ldir[PATH_MAX];
    case_dir(root, "auto_legacy", ldir, sizeof ldir);
    uint8_t src_sha[32];
    CC_SHA256(a.data, (CC_LONG)a.size, src_sha);
    char hex[65];
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < 32u; i++) {
        hex[2u * i] = hx[src_sha[i] >> 4];
        hex[2u * i + 1u] = hx[src_sha[i] & 0x0fu];
    }
    hex[64] = 0;
    char legacy_cll[PATH_MAX];
    snprintf(legacy_cll, sizeof legacy_cll, "%s/%s.u2.a1.cll", ldir, hex);
    const char *legacy_text = "auto legacy sentinel\n";
    CHECK(write_file_mem(legacy_cll, legacy_text, strlen(legacy_text)));
    size_t before_len = 0;
    uint8_t *before = read_file_mem(legacy_cll, &before_len);
    CHECK(before != NULL);
    reset_decoder_counts();
    CHECK_EQ(gw_call_auto(&a, 0u, NULL, ldir, 0u, &res, &diag), NVMTL_AIR_GATEWAY_OK);
    expect_text(&res, expected_scalar_text);
    CHECK_EQ(diag.cache_lookup, NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS);
    CHECK_EQ(diag.cache_store, NVMTL_AIR_GATEWAY_CACHE_STORE_STORED);
    nullarc_air_gateway_free(&res);
    size_t after_len = 0;
    uint8_t *after = read_file_mem(legacy_cll, &after_len);
    CHECK(after != NULL);
    if (before && after) CHECK(before_len == after_len && memcmp(before, after, before_len) == 0);
    free(before); free(after);
    CHECK(file_exists(legacy_cll));
    check_cache_clean(ldir, 1);
}

/* ---- optional real CPU frontend compilation and cold/warm parity ---- */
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

static int compile_compute_text(const char *text, nvmtl_air_nir_compiled *out,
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

static int isa_trivial(const uint8_t *isa, size_t bytes)
{
    if (!isa || bytes < 4u || (bytes % 4u) != 0u) return 0;
    uint32_t last = 0;
    memcpy(&last, isa + bytes - 4u, 4u);
    return last == 0xBFB00000u;
}

static void check_compute_parity(const nvmtl_air_nir_compiled *a,
                                 const nvmtl_air_nir_compiled *b)
{
    CHECK(isa_trivial(a->isa, a->isa_bytes));
    CHECK(isa_trivial(b->isa, b->isa_bytes));
    CHECK_EQ(a->isa_bytes, b->isa_bytes);
    if (a->isa && b->isa && a->isa_bytes == b->isa_bytes)
        CHECK(memcmp(a->isa, b->isa, a->isa_bytes) == 0);
    CHECK_EQ(a->wave_size, 32u);
    CHECK_EQ(b->wave_size, 32u);
    CHECK_EQ(a->arg_abi, b->arg_abi);
    CHECK_EQ(a->user_sgpr_count, b->user_sgpr_count);
    CHECK_EQ(a->n_buffers, b->n_buffers);
    CHECK_EQ(a->n_scalars, b->n_scalars);
    CHECK_EQ(a->n_arg_slots, b->n_arg_slots);
    CHECK_EQ(a->layout_valid, 1u);
    CHECK_EQ(b->layout_valid, 1u);
}

static void check_graphics_parity(const nullarc_air_nir_graphics_result_t *a,
                                  const nullarc_air_nir_graphics_result_t *b)
{
    CHECK(isa_trivial(a->isa, a->isa_bytes));
    CHECK(isa_trivial(b->isa, b->isa_bytes));
    CHECK_EQ(a->isa_bytes, b->isa_bytes);
    if (a->isa && b->isa && a->isa_bytes == b->isa_bytes)
        CHECK(memcmp(a->isa, b->isa, a->isa_bytes) == 0);
    CHECK_EQ(a->reason, NULLARC_AIR_NIR_GFX_REASON_OK);
    CHECK_EQ(b->reason, NULLARC_AIR_NIR_GFX_REASON_OK);
    CHECK_EQ(a->wave_size, 32u);
    CHECK_EQ(b->wave_size, 32u);
    CHECK_EQ(a->n_buffers, b->n_buffers);
    CHECK_EQ(a->n_scalars, b->n_scalars);
    CHECK_EQ(a->user_sgprs, b->user_sgprs);
    CHECK_EQ(a->num_outputs, b->num_outputs);
    CHECK_EQ(a->arg_abi, b->arg_abi);
    CHECK_EQ(a->spi_shader_col_format, b->spi_shader_col_format);
    CHECK_EQ(a->cb_shader_mask, b->cb_shader_mask);
    CHECK_EQ(a->spi_ps_input_ena, b->spi_ps_input_ena);
    CHECK_EQ(a->db_shader_control, b->db_shader_control);
}

static void run_frontend_case(const char *root, const char *label,
                              const fixture_t *fx, uint32_t stage, const char *entry,
                              int expected_kind, int expected_rt, const char *expected_text)
{
    char cdir[PATH_MAX];
    case_dir(root, label, cdir, sizeof cdir);
    nvmtl_air_gateway_result_t cold, warm;
    nvmtl_air_gateway_diag_t dc, dw;
    CHECK_EQ(gw_call(fx, stage, entry, cdir, 0u, &cold, &dc), NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(gw_call(fx, stage, entry, cdir, 0u, &warm, &dw), NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(cold.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
    CHECK_EQ(warm.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
    CHECK_EQ(cold.text_len, warm.text_len);
    if (cold.text && warm.text) CHECK(memcmp(cold.text, warm.text, cold.text_len) == 0);
    if (expected_text) expect_text(&cold, expected_text);
    char cerr[512];
    if (stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT) {
        nullarc_air_nir_graphics_result_t g1, g2;
        CHECK_EQ(compile_graphics_text(cold.text, NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                       &g1, cerr, sizeof cerr), NVMTL_AIR_NIR_OK);
        CHECK_STR(cerr, "");
        CHECK_EQ(compile_graphics_text(warm.text, NULLARC_AIR_NIR_STAGE_FRAGMENT,
                                       &g2, cerr, sizeof cerr), NVMTL_AIR_NIR_OK);
        CHECK_STR(cerr, "");
        check_graphics_parity(&g1, &g2);
        CHECK_EQ(g1.n_buffers, 0u);
        CHECK_EQ(g1.n_scalars, 0u);
        CHECK_EQ(g1.user_sgprs, 0u);
        CHECK_EQ(g1.num_outputs, 1u);
        CHECK_EQ(g1.arg_abi, NULLARC_AIR_NIR_LAYOUT_DIRECT);
        if (expected_rt >= 0) {
            /* Independent real-frontend assertion: the declared render-target
             * index reaches the compiled GFX11 color export/mask registers. */
            const uint32_t want_col = 4u << ((uint32_t)expected_rt * 4u);
            const uint32_t want_mask = 0xFu << ((uint32_t)expected_rt * 4u);
            CHECK_EQ(g1.spi_shader_col_format, want_col);
            CHECK_EQ(g2.spi_shader_col_format, want_col);
            CHECK_EQ(g1.cb_shader_mask, want_mask);
            CHECK_EQ(g2.cb_shader_mask, want_mask);
            CHECK(g1.spi_shader_col_format != 0u);
        }
        nvmtl_air_nir_graphics_result_free(&g1);
        nvmtl_air_nir_graphics_result_free(&g2);
    } else {
        nvmtl_air_nir_compiled c1, c2;
        CHECK_EQ(compile_compute_text(cold.text, &c1, cerr, sizeof cerr), NVMTL_AIR_NIR_OK);
        CHECK_STR(cerr, "");
        CHECK_EQ(compile_compute_text(warm.text, &c2, cerr, sizeof cerr), NVMTL_AIR_NIR_OK);
        CHECK_STR(cerr, "");
        check_compute_parity(&c1, &c2);
        CHECK_EQ(c1.arg_abi, NULLARC_AIR_NIR_LAYOUT_DIRECT);
        if (expected_kind == 1) { /* scalar/internal */
            CHECK_EQ(c1.n_buffers, 0u); CHECK_EQ(c1.n_scalars, 1u);
            CHECK_EQ(c1.user_sgpr_count, 1u);
            CHECK_EQ(c1.scalar_binding[0], 0u); CHECK_EQ(c1.scalar_bytes[0], 4u);
            CHECK_EQ(c1.arg_slots[0].kind, NULLARC_AIR_NIR_SLOT_SCALAR);
            CHECK_EQ(c1.arg_slots[0].index, 0u);
            CHECK_EQ(c1.arg_slots[0].offset, 0u);
            CHECK_EQ(c1.arg_slots[0].size, 1u);
        } else if (expected_kind == 2) { /* scalar2 */
            CHECK_EQ(c1.n_buffers, 0u); CHECK_EQ(c1.n_scalars, 2u);
            CHECK_EQ(c1.user_sgpr_count, 2u);
            CHECK_EQ(c1.scalar_binding[0], 0u); CHECK_EQ(c1.scalar_binding[1], 1u);
            CHECK_EQ(c1.scalar_bytes[0], 4u); CHECK_EQ(c1.scalar_bytes[1], 4u);
        } else if (expected_kind == 3) { /* buf1 */
            CHECK_EQ(c1.n_buffers, 1u); CHECK_EQ(c1.n_scalars, 0u);
            CHECK_EQ(c1.user_sgpr_count, 2u);
            CHECK_EQ(c1.buffer_binding[0], 0u);
            CHECK_EQ(c1.buffer_type_size[0], 4u); CHECK_EQ(c1.buffer_type_align[0], 4u);
            CHECK_EQ(c1.arg_slots[0].kind, NULLARC_AIR_NIR_SLOT_BUFFER);
            CHECK_EQ(c1.arg_slots[0].index, 0u);
            CHECK_EQ(c1.arg_slots[0].offset, 0u);
            CHECK_EQ(c1.arg_slots[0].size, 2u);
        } else if (expected_kind == 4) { /* buffer then scalar */
            CHECK_EQ(c1.n_buffers, 1u); CHECK_EQ(c1.n_scalars, 1u);
            CHECK_EQ(c1.user_sgpr_count, 3u);
            CHECK_EQ(c1.buffer_binding[0], 0u);
            CHECK_EQ(c1.buffer_type_size[0], 4u); CHECK_EQ(c1.buffer_type_align[0], 4u);
            CHECK_EQ(c1.scalar_binding[0], 1u); CHECK_EQ(c1.scalar_bytes[0], 4u);
            CHECK_EQ(c1.arg_slots[0].kind, NULLARC_AIR_NIR_SLOT_BUFFER);
            CHECK_EQ(c1.arg_slots[0].index, 0u);
            CHECK_EQ(c1.arg_slots[0].offset, 0u);
            CHECK_EQ(c1.arg_slots[0].size, 2u);
            CHECK_EQ(c1.arg_slots[1].kind, NULLARC_AIR_NIR_SLOT_SCALAR);
            CHECK_EQ(c1.arg_slots[1].index, 0u);
            CHECK_EQ(c1.arg_slots[1].offset, 2u);
            CHECK_EQ(c1.arg_slots[1].size, 1u);
        } else if (expected_kind == 5) { /* scalar then buffer */
            CHECK_EQ(c1.n_buffers, 1u); CHECK_EQ(c1.n_scalars, 1u);
            CHECK_EQ(c1.user_sgpr_count, 3u);
            CHECK_EQ(c1.buffer_binding[0], 0u);
            CHECK_EQ(c1.buffer_type_size[0], 4u); CHECK_EQ(c1.buffer_type_align[0], 4u);
            CHECK_EQ(c1.scalar_binding[0], 0u); CHECK_EQ(c1.scalar_bytes[0], 4u);
            /* Metadata order drives arg_slots sequence, while the direct
             * USER_DATA layout still places buffers first (offset 0..1) and
             * scalars after (offset 2). */
            CHECK_EQ(c1.arg_slots[0].kind, NULLARC_AIR_NIR_SLOT_SCALAR);
            CHECK_EQ(c1.arg_slots[0].index, 0u);
            CHECK_EQ(c1.arg_slots[0].offset, 2u);
            CHECK_EQ(c1.arg_slots[0].size, 1u);
            CHECK_EQ(c1.arg_slots[1].kind, NULLARC_AIR_NIR_SLOT_BUFFER);
            CHECK_EQ(c1.arg_slots[1].index, 0u);
            CHECK_EQ(c1.arg_slots[1].offset, 0u);
            CHECK_EQ(c1.arg_slots[1].size, 2u);
        }
        nvmtl_air_nir_compiled_free(&c1);
        nvmtl_air_nir_compiled_free(&c2);
    }
    nullarc_air_gateway_free(&cold);
    nullarc_air_gateway_free(&warm);
}

static void test_frontend_compile(const char *root, const char *dylib_path)
{
    if (!dylib_path || !dylib_path[0]) {
        printf("test_item317_air_cache_gateway: SKIP frontend compile checks "
               "(no built libnullarc_air_nir.dylib passed; gateway/cache checks still ran)\n");
        return;
    }
    set_frontend_env(dylib_path);
    char froot[PATH_MAX];
    snprintf(froot, sizeof froot, "%s/frontend", root);
    CHECK(ensure_dir(froot));
    fixture_t f;
    make_compute_scalar(&f, "gw_scalar");
    run_frontend_case(froot, "fe_scalar", &f, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                      "gw_scalar", 1, -1, expected_scalar_text);
    make_compute_scalar2(&f, "gw_scalar2");
    run_frontend_case(froot, "fe_scalar2", &f, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                      "gw_scalar2", 2, -1, NULL);
    make_compute_buf(&f, "gw_buf1", 0);
    run_frontend_case(froot, "fe_buf1", &f, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                      "gw_buf1", 3, -1, NULL);
    make_compute_buf(&f, "gw_buf_scalar", 1);
    run_frontend_case(froot, "fe_buf_scalar", &f, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                      "gw_buf_scalar", 4, -1, NULL);
    make_compute_scalar_then_buf(&f, "gw_scalar_buf");
    run_frontend_case(froot, "fe_scalar_buf", &f, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                      "gw_scalar_buf", 5, -1, NULL);
    make_compute_scalar_ex(&f, "gw_internal", NVMTL_AIR_SEM_LINK_INTERNAL,
                           "air64_v28-apple-macosx26.7.0");
    run_frontend_case(froot, "fe_internal", &f, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                      "gw_internal", 1, -1, NULL);
    nvmtl_air_nir_loader_reset();
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <temp-root> [libnullarc_air_nir.dylib]\n", argv[0]);
        return 2;
    }
    const char *root = argv[1];
    const char *dylib = argc > 2 ? argv[2] : NULL;
    test_api_edges();
    test_supported_and_guard(root);
    test_cache_cold_warm(root);
    test_auto_mode(root);
    test_decoder_revision_isolation(root);
    test_cache_record_validation(root);
    test_cache_swaps_and_legacy(root);
    test_concurrent_writers(root);
    test_unwritable_cache(root);
    test_bypass_and_fail_closed(root);
    test_frontend_compile(root, dylib);
    if (g_failures) {
        fprintf(stderr, "test_item317_air_cache_gateway: %d failure(s) in %d checks\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_item317_air_cache_gateway: OK (%d checks; strictly CPU-only, hand-authored fixtures)\n",
           g_checks);
    return 0;
}
