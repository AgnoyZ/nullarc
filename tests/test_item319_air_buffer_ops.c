/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * tests/test_item319_air_buffer_ops.c - Item 319 CPU-only tests for the
 * opt-in single-block compute uint buffer read / integer add / buffer write
 * subset of the original C AIR decoder.
 *
 * Every fixture is original hand-authored LLVM bitcode emitted by the
 * independent test-local bit writer (no LLVM code, tools or imports). Record
 * codes and relative value IDs are fixed explicit test inputs; expected
 * decoded values, expected canonical text and observable buffer results are
 * written independently in the assertions.
 *
 * The hermetic decode/text/evaluator section always runs. When the runner
 * links the real Mesa-built libnullarc_air_nir.dylib and defines
 * ITEM319_HAVE_FRONTEND, the decoded text and independent golden text are
 * compiled through the actual AIR front end + NIR validation + ACO Wave32
 * path and their ISA/ABI are compared. No GPU, device or live path is used.
 */
#include "nvmtl_air_decode.h"

#ifdef ITEM319_HAVE_FRONTEND
#include "nvmtl_air_nir_abi.h"
#endif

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

enum { TK_VOID, TK_INT, TK_PTR, TK_FUNC, TK_TYPED_PTR };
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
        case TK_TYPED_PTR: code = 8u; ops[n++] = t->ret; ops[n++] = t->as; break;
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
static void make_i64_param(spec_t *s, meta_handles_t *h)
{
    memset(s, 0, sizeof *s);
    memset(h, 0, sizeof *h);
    s->name = "item319_i64_param";
    s->triple = kTriple;
    s->linkage = NVMTL_AIR_SEM_LINK_EXTERNAL;
    s->declare_blocks = 1u;
    s->emit_metadata = 1;
    s->emit_function = 1;
    (void)ty_void(s);    /* t0 */
    (void)ty_ptr(s, 1u); /* t1 */
    (void)ty_i32(s);     /* t2 */
    (void)ty_i64(s);     /* t3 */
    uint32_t pt[1] = { 3u };
    s->fn_ty = ty_func(s, 0u, pt, 1u); /* t4 void(i64) */
    cn_add(s->mconst, &s->nmconst, CK_INT, 2u, 0);
    cn_add(s->mconst, &s->nmconst, CK_INT, 2u, 1);
    add_inst(s, 10u, NULL, 0u); /* ret void */
    add_tp_meta(s, 2u, VID_C0, "tid", &h->tp);
    h->has_tp = 1;
    int args[1] = { h->tp.node };
    finish_kernel_meta(s, 1u, args, 1, 1, h);
}

/* ---- semantic assertions ---- */
static void expect_bad(const fixture_t *fx, uint32_t flags, int want,
                       const char *label)
{
    nvmtl_air_decode_info_t info;
    static nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    const int rc = decode_fx(fx, flags, &info, &mod, &err);
    g_checks++;
    if (rc != want) {
        fprintf(stderr, "FAIL %s: rc=%d (%s) expected %d (%s); block=%u record=%u bit=%zu\n",
                label, rc, nvmtl_air_decode_status_str(rc), want,
                nvmtl_air_decode_status_str(want), err.block_id, err.record_code,
                err.bit_offset);
        g_failures++;
    }
}

static void expect_bad_spec(const spec_t *s, uint32_t flags, int want,
                            const char *label)
{
    fixture_t fx;
    build_fixture(s, &fx);
    expect_bad(&fx, flags, want, label);
}

static void check_arg_info(const nvmtl_air_sem_function_t *fn, uint32_t i,
                           uint32_t kind, uint32_t access, uint32_t loc,
                           const char *name)
{
    const nvmtl_air_sem_arg_t *a = &fn->arg_info[i];
    CHECK_EQ(a->kind, kind);
    CHECK_EQ(a->param_index, i);
    CHECK_EQ(a->access, access);
    CHECK_EQ(a->location_index, loc);
    CHECK_EQ(a->location_count, kind == NVMTL_AIR_SEM_ARG_KIND_BUFFER ? 1u : 0u);
    CHECK_EQ(a->address_space, kind == NVMTL_AIR_SEM_ARG_KIND_BUFFER ? 1u : 0u);
    CHECK_EQ(a->type_size, kind == NVMTL_AIR_SEM_ARG_KIND_BUFFER ? 4u : 0u);
    CHECK_EQ(a->type_align, kind == NVMTL_AIR_SEM_ARG_KIND_BUFFER ? 4u : 0u);
    CHECK_STR(a->type_name, "uint");
    CHECK_STR(a->arg_name, name);
}

static void test_typed_store(void)
{
    spec_t s;
    meta_handles_t h;
    make_at0(&s, &h);
    s.types[1].kind = TK_TYPED_PTR;
    s.types[1].ret = 2u; /* i32 */
    fixture_t fx;
    build_fixture(&s, &fx);
    static nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t len = 0u;
    const uint32_t flags = NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS;
    CHECK_EQ(decode_text_fx(&fx, flags, &mod, text, sizeof text, &len, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_STR(text, kGoldenAt0);

    s.types[1].ret = (uint32_t)ty_i64(&s);
    /* Keep the STORE's i32 and replace the LOAD and ADD with direct use of
     * the existing local constant, so STORE is the first mismatched use. */
    const uint64_t store[] = { 2u, 1u, 3u, 0u };
    s.ninst = 0;
    add_inst(&s, 44u, store, 4u);
    add_inst(&s, 10u, NULL, 0u);
    build_fixture(&s, &fx);
    nvmtl_air_decode_info_t info;
    CHECK_EQ(decode_fx(&fx, flags, &info, &mod, &err), NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    CHECK_EQ(err.block_id, 12u);
    CHECK_EQ(err.record_code, 44u);
}

static void test_positive_decode(void)
{
    spec_t s;
    meta_handles_t h;
    fixture_t fx;
    nvmtl_air_decode_info_t info;
    static nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t len = 0;

    /* Fixture A: add one in place. */
    make_add_one(&s, &h);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS, &mod, text,
                            sizeof text, &len, &err), NVMTL_AIR_DECODE_OK);
    CHECK_STR(err.status == NVMTL_AIR_DECODE_OK ? "ok" : "bad", "ok");
    CHECK_STR(text, kGoldenAddOne);
    CHECK_EQ(mod.version, 2u);
    CHECK_EQ(mod.air_stage, NVMTL_AIR_SEM_STAGE_KERNEL);
    CHECK_STR(mod.air_entry_name, "air.kernel");
    CHECK_EQ(mod.func_count, 1u);
    const nvmtl_air_sem_function_t *fn = &mod.functions[0];
    CHECK_STR(fn->name, "item319_add_one");
    CHECK_EQ(fn->param_count, 2u);
    CHECK_EQ(fn->block_count, 1u);
    CHECK_EQ(fn->has_return, 1);
    CHECK_EQ(fn->return_void, 1);
    CHECK_EQ(fn->inst_count, 5u);
    CHECK_EQ(fn->arg_info_count, 2u);
    CHECK_EQ(mod.types[1].kind, NVMTL_AIR_SEM_TYPE_POINTER);
    CHECK_EQ(mod.types[1].addrspace, 1u);
    check_arg_info(fn, 0, NVMTL_AIR_SEM_ARG_KIND_BUFFER,
                   NVMTL_AIR_SEM_ACCESS_READ_WRITE, 0u, "buf");
    check_arg_info(fn, 1, NVMTL_AIR_SEM_ARG_KIND_THREAD_POS_GRID,
                   NVMTL_AIR_SEM_ACCESS_NONE, 0u, "tid");
    CHECK_EQ(fn->insts[0].kind, NVMTL_AIR_SEM_INST_CAST);
    CHECK_EQ(fn->insts[0].opcode, NVMTL_AIR_SEM_CAST_ZEXT);
    CHECK_EQ(fn->insts[0].value_id, 7u);
    CHECK_EQ(fn->insts[0].operands[0].kind, NVMTL_AIR_SEM_VALUE_ARGUMENT);
    CHECK_EQ(fn->insts[0].operands[0].index, 1u);
    CHECK_EQ(fn->insts[1].kind, NVMTL_AIR_SEM_INST_GEP);
    CHECK_EQ(fn->insts[1].value_id, 8u);
    CHECK_EQ(fn->insts[1].flags, NVMTL_AIR_SEM_INST_FLAG_INBOUNDS);
    CHECK_EQ(fn->insts[1].elem_type_id, 2u);
    CHECK_EQ(fn->insts[1].addrspace, 1u);
    CHECK_EQ(fn->insts[1].operands[0].kind, NVMTL_AIR_SEM_VALUE_ARGUMENT);
    CHECK_EQ(fn->insts[1].operands[0].index, 0u);
    CHECK_EQ(fn->insts[1].operands[1].kind, NVMTL_AIR_SEM_VALUE_INSTRUCTION);
    CHECK_EQ(fn->insts[1].operands[1].index, 0u);
    CHECK_EQ(fn->insts[2].kind, NVMTL_AIR_SEM_INST_LOAD);
    CHECK_EQ(fn->insts[2].value_id, 9u);
    CHECK_EQ(fn->insts[2].align, 4u);
    CHECK_EQ(fn->insts[2].addrspace, 1u);
    CHECK_EQ(fn->insts[2].flags, 0u);
    CHECK_EQ(fn->insts[2].operands[0].kind, NVMTL_AIR_SEM_VALUE_INSTRUCTION);
    CHECK_EQ(fn->insts[2].operands[0].index, 1u);
    CHECK_EQ(fn->insts[3].kind, NVMTL_AIR_SEM_INST_ADD);
    CHECK_EQ(fn->insts[3].value_id, 10u);
    CHECK_EQ(fn->insts[3].flags, 0u);
    CHECK_EQ(fn->insts[3].operands[0].kind, NVMTL_AIR_SEM_VALUE_INSTRUCTION);
    CHECK_EQ(fn->insts[3].operands[0].index, 2u);
    CHECK_EQ(fn->insts[3].operands[1].kind, NVMTL_AIR_SEM_VALUE_CONSTANT);
    CHECK_EQ(fn->insts[3].operands[1].index, 1u);
    CHECK_EQ(mod.constants[1].signed_value, 1);
    CHECK_EQ(fn->insts[4].kind, NVMTL_AIR_SEM_INST_STORE);
    CHECK_EQ(fn->insts[4].value_id, NVMTL_AIR_SEM_NO_INDEX);
    CHECK_EQ(fn->insts[4].align, 4u);
    CHECK_EQ(fn->insts[4].addrspace, 1u);
    CHECK_EQ(fn->insts[4].operands[0].kind, NVMTL_AIR_SEM_VALUE_INSTRUCTION);
    CHECK_EQ(fn->insts[4].operands[0].index, 3u);
    CHECK_EQ(fn->insts[4].operands[1].kind, NVMTL_AIR_SEM_VALUE_INSTRUCTION);
    CHECK_EQ(fn->insts[4].operands[1].index, 1u);
    /* Wrapped container decodes to the same text. */
    fixture_t wrapped;
    wrap_fixture(&fx, &wrapped);
    static nvmtl_air_sem_module_t wmod;
    char wtext[NVMTL_AIR_SEM_MAX_TEXT];
    size_t wlen = 0;
    CHECK_EQ(decode_text_fx(&wrapped, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS, &wmod,
                            wtext, sizeof wtext, &wlen, &err), NVMTL_AIR_DECODE_OK);
    CHECK_STR(wtext, kGoldenAddOne);
    CHECK_EQ(wlen, len);
    /* Combined flags are additive. */
    CHECK_EQ(decode_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                            NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                       &info, &mod, &err), NVMTL_AIR_DECODE_OK);

    /* Fixture B: function-local constant 7 and add flags. */
    make_add_seven(&s, &h);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS, &mod, text,
                            sizeof text, &len, &err), NVMTL_AIR_DECODE_OK);
    CHECK_STR(text, kGoldenAddSeven);
    fn = &mod.functions[0];
    CHECK_EQ(fn->inst_count, 5u);
    CHECK_EQ(mod.const_count, 5u);
    CHECK_EQ(mod.constants[4].signed_value, 7);
    CHECK_EQ(fn->insts[3].flags, NVMTL_AIR_SEM_INST_FLAG_NUW |
                                 NVMTL_AIR_SEM_INST_FLAG_NSW);
    CHECK_EQ(fn->insts[3].operands[1].kind, NVMTL_AIR_SEM_VALUE_CONSTANT);
    CHECK_EQ(fn->insts[3].operands[1].index, 4u);

    /* Fixture C: two buffers, sext, write/read access cross-check. */
    make_two_buffers(&s, &h);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS, &mod, text,
                            sizeof text, &len, &err), NVMTL_AIR_DECODE_OK);
    CHECK_STR(text, kGoldenTwoBuffers);
    fn = &mod.functions[0];
    CHECK_EQ(fn->inst_count, 6u);
    CHECK_EQ(fn->arg_info_count, 3u);
    check_arg_info(fn, 0, NVMTL_AIR_SEM_ARG_KIND_BUFFER,
                   NVMTL_AIR_SEM_ACCESS_WRITE, 0u, "out");
    check_arg_info(fn, 1, NVMTL_AIR_SEM_ARG_KIND_BUFFER,
                   NVMTL_AIR_SEM_ACCESS_READ, 1u, "in");
    check_arg_info(fn, 2, NVMTL_AIR_SEM_ARG_KIND_THREAD_POS_GRID,
                   NVMTL_AIR_SEM_ACCESS_NONE, 0u, "tid");
    CHECK_EQ(fn->insts[0].opcode, NVMTL_AIR_SEM_CAST_SEXT);
    CHECK_EQ(fn->insts[1].operands[0].kind, NVMTL_AIR_SEM_VALUE_ARGUMENT);
    CHECK_EQ(fn->insts[1].operands[0].index, 1u);
    CHECK_EQ(fn->insts[4].operands[0].kind, NVMTL_AIR_SEM_VALUE_ARGUMENT);
    CHECK_EQ(fn->insts[4].operands[0].index, 0u);

    /* Fixture D: flags, align 8, volatile preserve and decode. */
    make_flagged(&s, &h);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS, &mod, text,
                            sizeof text, &len, &err), NVMTL_AIR_DECODE_OK);
    CHECK_STR(text, kGoldenFlagged);
    fn = &mod.functions[0];
    CHECK_EQ(fn->insts[1].flags, NVMTL_AIR_SEM_INST_FLAG_INBOUNDS |
                                 NVMTL_AIR_SEM_INST_FLAG_NUW);
    CHECK_EQ(fn->insts[2].flags, NVMTL_AIR_SEM_INST_FLAG_VOLATILE);
    CHECK_EQ(fn->insts[2].align, 8u);
    CHECK_EQ(fn->insts[3].flags, NVMTL_AIR_SEM_INST_FLAG_NUW |
                                 NVMTL_AIR_SEM_INST_FLAG_NSW);
    CHECK_EQ(fn->insts[4].flags, NVMTL_AIR_SEM_INST_FLAG_NUW);
    CHECK_EQ(fn->insts[5].flags, NVMTL_AIR_SEM_INST_FLAG_VOLATILE);
    CHECK_EQ(fn->insts[5].align, 8u);
    CHECK_EQ(fn->insts[3].operands[1].kind, NVMTL_AIR_SEM_VALUE_CONSTANT);
    CHECK_EQ(mod.constants[4].signed_value, 42);

    /* Fixture E: direct pointer load/store without a grid position. */
    make_at0(&s, &h);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS, &mod, text,
                            sizeof text, &len, &err), NVMTL_AIR_DECODE_OK);
    CHECK_STR(text, kGoldenAt0);
    fn = &mod.functions[0];
    CHECK_EQ(fn->inst_count, 3u);
    CHECK_EQ(fn->arg_info_count, 1u);
    check_arg_info(fn, 0, NVMTL_AIR_SEM_ARG_KIND_BUFFER,
                   NVMTL_AIR_SEM_ACCESS_READ_WRITE, 0u, "buf");
    CHECK_EQ(fn->insts[0].operands[0].kind, NVMTL_AIR_SEM_VALUE_ARGUMENT);
    CHECK_EQ(fn->insts[0].operands[0].index, 0u);
    CHECK_EQ(fn->insts[2].operands[1].kind, NVMTL_AIR_SEM_VALUE_ARGUMENT);
    CHECK_EQ(fn->insts[2].operands[1].index, 0u);
}

/* ---- tiny independent evaluator over the decoded semantic model ---- */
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
        const nvmtl_air_sem_const_t *c = &mod->constants[v->index];
        *out = c->bits;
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
            if (in->opcode == NVMTL_AIR_SEM_CAST_ZEXT)
                vals[i] = (uint64_t)(uint32_t)a;
            else if (in->opcode == NVMTL_AIR_SEM_CAST_SEXT)
                vals[i] = (uint64_t)(int64_t)(int32_t)a;
            else
                return 0;
            break;
        case NVMTL_AIR_SEM_INST_GEP: {
            if (!eval_resolve(mod, args, vals, &in->operands[0], &a) ||
                !eval_resolve(mod, args, vals, &in->operands[1], &b))
                return 0;
            const uint32_t bid = (uint32_t)(a >> 32);
            const uint32_t off = (uint32_t)(a & 0xffffffffu);
            const uint32_t noff = off + (uint32_t)(b * 4u);
            vals[i] = ((uint64_t)bid << 32) | noff;
            break;
        }
        case NVMTL_AIR_SEM_INST_LOAD: {
            if (!eval_resolve(mod, args, vals, &in->operands[0], &a))
                return 0;
            const uint32_t bid = (uint32_t)(a >> 32);
            const uint32_t off = (uint32_t)(a & 0xffffffffu);
            if (bid >= 2u || (off % 4u) != 0u || off / 4u >= 4u) return 0;
            vals[i] = bufs[bid][off / 4u];
            break;
        }
        case NVMTL_AIR_SEM_INST_ADD:
            if (!eval_resolve(mod, args, vals, &in->operands[0], &a) ||
                !eval_resolve(mod, args, vals, &in->operands[1], &b))
                return 0;
            vals[i] = (uint32_t)(a + b);
            break;
        case NVMTL_AIR_SEM_INST_STORE: {
            if (!eval_resolve(mod, args, vals, &in->operands[0], &a) ||
                !eval_resolve(mod, args, vals, &in->operands[1], &b))
                return 0;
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
    return 1;
}

static void test_observable_results(void)
{
    spec_t s;
    meta_handles_t h;
    fixture_t fx;
    nvmtl_air_decode_info_t info;
    static nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;

    /* A: in-place add 1 wraps 0xffffffff -> 0. */
    make_add_one(&s, &h);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS, &info, &mod, &err),
             NVMTL_AIR_DECODE_OK);
    uint32_t bufs[2][4] = { { 0xffffffffu, 10u, 0u, 0x80000000u }, { 0 } };
    for (uint32_t gid = 0; gid < 4u; gid++) CHECK(eval_kernel(&mod, bufs, gid));
    CHECK_EQ(bufs[0][0], 0u);
    CHECK_EQ(bufs[0][1], 11u);
    CHECK_EQ(bufs[0][2], 1u);
    CHECK_EQ(bufs[0][3], 0x80000001u);

    /* B: in-place add 7 gives a distinct observable output set. */
    make_add_seven(&s, &h);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS, &info, &mod, &err),
             NVMTL_AIR_DECODE_OK);
    uint32_t b1[2][4] = { { 0xffffffffu, 10u, 0u, 0x80000000u }, { 0 } };
    for (uint32_t gid = 0; gid < 4u; gid++) CHECK(eval_kernel(&mod, b1, gid));
    CHECK_EQ(b1[0][0], 6u);
    CHECK_EQ(b1[0][1], 17u);
    CHECK_EQ(b1[0][2], 7u);
    CHECK_EQ(b1[0][3], 0x80000007u);
    CHECK(b1[0][0] != bufs[0][0]);

    /* C: out[i] = in[i] + 7 into a distinct output buffer. */
    make_two_buffers(&s, &h);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS, &info, &mod, &err),
             NVMTL_AIR_DECODE_OK);
    uint32_t b2[2][4] = { { 100u, 200u, 300u, 400u }, { 1u, 2u, 3u, 4u } };
    for (uint32_t gid = 0; gid < 4u; gid++) CHECK(eval_kernel(&mod, b2, gid));
    CHECK_EQ(b2[0][0], 8u); CHECK_EQ(b2[0][1], 9u);
    CHECK_EQ(b2[0][2], 10u); CHECK_EQ(b2[0][3], 11u);
    CHECK_EQ(b2[1][0], 1u); CHECK_EQ(b2[1][3], 4u);

    /* D: flagged/volatile add 42 output, distinct from B and C. */
    make_flagged(&s, &h);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS, &info, &mod, &err),
             NVMTL_AIR_DECODE_OK);
    uint32_t b3[2][4] = { { 0u, 0u, 0u, 0u }, { 1u, 2u, 3u, 4u } };
    for (uint32_t gid = 0; gid < 4u; gid++) CHECK(eval_kernel(&mod, b3, gid));
    CHECK_EQ(b3[0][0], 43u); CHECK_EQ(b3[0][1], 44u);
    CHECK_EQ(b3[0][2], 45u); CHECK_EQ(b3[0][3], 46u);

    /* E: direct pointer load/store changes only offset 0. */
    make_at0(&s, &h);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS, &info, &mod, &err),
             NVMTL_AIR_DECODE_OK);
    uint32_t b4[2][4] = { { 100u, 7u, 8u, 9u }, { 0 } };
    CHECK(eval_kernel(&mod, b4, 123u));
    CHECK_EQ(b4[0][0], 109u);
    CHECK_EQ(b4[0][1], 7u); CHECK_EQ(b4[0][2], 8u); CHECK_EQ(b4[0][3], 9u);
}

/* ---- negative coverage ---- */
static void test_negative_decode(void)
{
    spec_t s;
    meta_handles_t h;
    fixture_t fx;

    /* Flags: old APIs still refuse the instruction subset; bit 1/bit 4 stay
     * unknown; the public VERTEX_VBO bit (bit 3) is accepted as a known flag
     * and therefore refused semantically (not as an argument error) for this
     * compute kernel fixture. */
    make_add_one(&s, &h);
    build_fixture(&s, &fx);
    expect_bad(&fx, NVMTL_AIR_SEMANTIC_FLAG_NONE,
               NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "flags 0 refuses instructions");
    expect_bad(&fx, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
               NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "float flag refuses instructions");
    expect_bad(&fx, 2u, NVMTL_AIR_DECODE_ERR_ARG, "bit 1 flag remains unknown");
    expect_bad(&fx, NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO,
               NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
               "known vertex vbo flag refuses compute instructions");
    expect_bad(&fx, 16u, NVMTL_AIR_DECODE_ERR_ARG, "unknown flag bit 4");

    /* Type restrictions under BUFFER_OPS. */
    make_add_one(&s, &h);
    s.types[2].bits = 24u; /* i32 type becomes i24 */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "i24 type under buffer ops");
    make_add_one(&s, &h);
    s.types[1].as = 2u; /* pointer addrspace 2 */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "ptr addrspace 2 under buffer ops");

    /* Instruction record shape and flag/opcode negatives. */
    make_add_one(&s, &h);
    s.insts[0].ops[2] = 0u; /* trunc */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "cast trunc unsupported");
    make_add_one(&s, &h);
    s.insts[0].nops = 2u;
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_MALFORMED, "cast wrong operand count");
    make_add_one(&s, &h);
    s.insts[0].ops[1] = 2u; /* dest i32 */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "cast dest i32");
    make_add_one(&s, &h);
    s.insts[0].ops[0] = 0u; /* relative 0 */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "cast rel 0");
    make_add_one(&s, &h);
    s.insts[0].ops[0] = 8u; /* relative past base */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "cast rel out of range");
    make_add_one(&s, &h);
    s.insts[0].ops[0] = 7u; /* base 7 - 7 = function value 0 */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "cast operand function value");
    make_add_one(&s, &h);
    s.insts[1].nops = 5u; /* extra GEP index unsupported */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "gep multiple indices");
    make_add_one(&s, &h);
    s.insts[1].nops = 3u;
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_MALFORMED, "gep too few operands");
    make_add_one(&s, &h);
    s.insts[1].ops[0] = 2u; /* wire nusw flag 2 unsupported */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "gep nusw flag");
    make_add_one(&s, &h);
    s.insts[1].ops[0] = 5u;
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "gep unknown flag 5");
    make_add_one(&s, &h);
    s.insts[1].ops[1] = 3u; /* elem type i64 */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "gep elem i64");
    make_add_one(&s, &h);
    s.insts[1].ops[3] = 2u; /* index resolves to arg1 i32 (base result id8 - 2 = 6) */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "gep i32 index");
    make_add_one(&s, &h);
    s.insts[1].ops[2] = 6u; /* base resolves to module constant 1 (i32) */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "gep non-pointer base");

    make_add_one(&s, &h);
    s.insts[2].ops[1] = 3u; /* load i64 */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "load i64");
    make_add_one(&s, &h);
    s.insts[2].ops[0] = 7u; /* ptr resolves to constant 1 (i32) */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "load from non-pointer");
    make_add_one(&s, &h);
    s.insts[2].nops = 3u;
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_MALFORMED, "load wrong operand count");
    make_add_one(&s, &h);
    s.insts[2].ops[2] = 32u; /* alignment code overflow */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_MALFORMED, "load align code 32");
    make_add_one(&s, &h);
    s.insts[2].ops[3] = 2u;
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_MALFORMED, "load volatile not boolean");

    make_add_one(&s, &h);
    s.insts[3].ops[2] = 1u; /* sub */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "binop sub unsupported");
    make_add_one(&s, &h);
    s.insts[3].nops = 4u;
    s.insts[3].ops[3] = 4u; /* unknown binop flag bit */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "binop flag 4");
    make_add_one(&s, &h);
    s.insts[3].ops[0] = 5u; /* lhs resolves to ptr arg0 at base10-5=5 */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "add pointer operand");
    make_add_one(&s, &h);
    s.insts[3].nops = 2u;
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_MALFORMED, "add wrong operand count");

    make_add_one(&s, &h);
    s.insts[4].nops = 3u;
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_MALFORMED, "store wrong operand count");
    make_add_one(&s, &h);
    s.insts[4].ops[0] = 10u; /* ptr resolves to constant 1 at base11-10=1 */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "store to non-pointer");
    make_add_one(&s, &h);
    s.insts[4].ops[1] = 6u; /* value resolves to ptr arg0 at base11-6=5 */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "store pointer value");
    make_add_one(&s, &h);
    s.insts[4].ops[3] = 2u;
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_MALFORMED, "store volatile not boolean");

    /* Control flow / return shape. */
    make_add_one(&s, &h);
    const uint64_t extra_add[] = { 1, 8, 0 };
    add_inst(&s, 2u, extra_add, 3u); /* appended after RET */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_MALFORMED, "instruction after ret");
    make_add_one(&s, &h);
    add_inst(&s, 10u, NULL, 0u);
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_MALFORMED, "second ret");
    make_add_one(&s, &h);
    s.declare_blocks = 2u;
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "multiple blocks");
    make_add_one(&s, &h);
    s.types[s.fn_ty].ret = 2u; /* non-void return with instructions */
    s.insts[5].nops = 1u;
    s.insts[5].ops[0] = 9u; /* ret constant 1 from base 11 */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "instruction non-void return");

    /* Instruction count limit: 16 result instructions fit (value budget), 17th refused. */
    make_add_one(&s, &h);
    s.ninst = 0;
    s.nfconst = 0;
    cn_add(s.fconst, &s.nfconst, CK_INT, 2u, 5);
    {
        /* args ids 5,6; function const 5 id 7; first add result id 8 */
        uint64_t base_id = 8;
        /* Build cast+gep+load once then 16 adds? Simpler: repeat ADD of const5 with rel IDs. */
        /* 17 add instructions: result ids 8..24; lhs previous result rel=1; rhs const id7. */
        uint64_t prev = 0; /* 0 means use arg1? We need first lhs arg1 id6 rel = base(8)-6=2 */
        for (uint32_t i = 0; i < 17u; i++) {
            uint64_t ops[3];
            uint64_t base = base_id + i;
            ops[0] = i == 0u ? (base - 6u) : 1u;
            ops[1] = base - 7u;
            ops[2] = 0u;
            add_inst(&s, 2u, ops, 3u);
            prev = base;
        }
        (void)prev;
        add_inst(&s, 10u, NULL, 0u);
    }
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, "instruction count limit");

    /* Metadata descriptor negatives (mutate fresh fixture A each time). */
    make_add_one(&s, &h);
    s.md[h.buf[0].access_str].str = "air.read";
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "store to read-only buffer");
    make_add_one(&s, &h);
    s.md[h.buf[0].access_str].str = "air.write";
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "load from write-only buffer");
    make_add_one(&s, &h);
    s.md[h.buf[0].access_str].str = "air.bogus";
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "unknown buffer access key");
    make_add_one(&s, &h);
    s.md[h.buf[0].as_val].vid = (uint32_t)VID_C2; /* address_space 2 */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "buffer address_space 2");
    make_add_one(&s, &h);
    s.md[h.buf[0].size_val].vid = (uint32_t)VID_C2; /* size 2 */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "buffer size not 4");
    make_add_one(&s, &h);
    s.md[h.buf[0].align_val].vid = (uint32_t)VID_C2; /* align 2 */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "buffer align not 4");
    make_add_one(&s, &h);
    s.md[h.buf[0].type_val].str = "float";
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "buffer type_name float");
    make_add_one(&s, &h);
    s.md[h.buf[0].count_val].vid = (uint32_t)VID_C2; /* count 2 */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "buffer location count 2");
    make_add_one(&s, &h);
    s.md[h.buf[0].loc_val].vid = (uint32_t)VID_C1; /* loc 1 not ordinal 0 */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "buffer location not ordinal");
    make_add_one(&s, &h);
    s.md[h.buf[0].idx_val].vid = (uint32_t)VID_C1; /* index 1 for param 0 */
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "descriptor index mismatch");
    make_add_one(&s, &h);
    s.md[h.buf[0].node].nops = 15u;
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "buffer descriptor truncated");
    make_add_one(&s, &h);
    s.md[h.tp.type_val].str = "ushort";
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "threadpos type ushort");
    make_add_one(&s, &h);
    s.md[h.tp.key_str].str = "air.thread_position_in_grid_x";
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "threadpos key unknown");
    make_add_one(&s, &h);
    s.md[h.tp.name_val].str = "9bad";
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "threadpos unsafe arg name");
    make_i64_param(&s, &h);
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, "i64 param unsupported");
    make_add_one(&s, &h);
    s.md[h.outputs_node].nops = 1u;
    s.md[h.outputs_node].ops[0] = h.buf[0].node;
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "compute outputs non-empty");
    make_add_one(&s, &h);
    (void)md_str(&s, "unused.extra");
    expect_bad_spec(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, "unreachable metadata record");
    make_add_one(&s, &h);
    s.md[h.md_name_idx].str = "air.fragment";
    /* Non-empty outputs are required for fragment metadata by the pre-existing
     * graph check, so satisfy it before reaching the buffer-stage refusal. */
    s.md[h.outputs_node].nops = 1u;
    s.md[h.outputs_node].ops[0] = h.buf[0].node;
    {
        fixture_t fx2;
        build_fixture(&s, &fx2);
        /* The fragment path is rejected for buffer ops: either the stage check
         * (UNSUPPORTED_SEMANTIC) or the pre-existing fragment output check. */
        nvmtl_air_decode_info_t info;
        static nvmtl_air_sem_module_t mod;
        nvmtl_air_decode_error_t err;
        int rc = decode_fx(&fx2, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS, &info, &mod, &err);
        CHECK(rc == NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC ||
              rc == NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
        CHECK(rc != NVMTL_AIR_DECODE_OK);
    }

    /* Truncated prefixes of a valid fixture fail closed under ASan/UBSan. */
    make_add_one(&s, &h);
    build_fixture(&s, &fx);
    for (size_t cut = 0; cut < fx.size; cut += 13u) {
        fixture_t t = fx;
        t.size = cut;
        nvmtl_air_decode_info_t info;
        static nvmtl_air_sem_module_t mod;
        nvmtl_air_decode_error_t err;
        const int rc = decode_fx(&t, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                                 &info, &mod, &err);
        CHECK(rc != NVMTL_AIR_DECODE_OK);
    }
}

#ifdef ITEM319_HAVE_FRONTEND
static int compile_text(const char *text, nullarc_air_nir_result *out,
                        char *diag, size_t diag_cap)
{
    nullarc_air_nir_opts opts;
    memset(&opts, 0, sizeof opts);
    opts.struct_size = (uint32_t)sizeof opts;
    opts.stage = NULLARC_AIR_NIR_STAGE_COMPUTE;
    opts.wave_size = 32u;
    opts.tg[0] = 64u; opts.tg[1] = 1u; opts.tg[2] = 1u;
    opts.flags = 0u;
    memset(out, 0, sizeof *out);
    if (diag && diag_cap) diag[0] = 0;
    return nullarc_air_nir_compile(text, &opts, out);
}

static uint32_t fnv1a32(const uint8_t *data, size_t len)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) {
        h ^= data[i];
        h *= 16777619u;
    }
    return h;
}

static uint32_t isa_last_dword(const nullarc_air_nir_result *r)
{
    if (!r->isa || r->isa_bytes < 4u) return 0u;
    const uint8_t *p = r->isa + r->isa_bytes - 4u;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void check_slot(const nullarc_air_nir_arg_slot *s, uint32_t idx)
{
    CHECK_EQ(s->kind, NULLARC_AIR_NIR_SLOT_BUFFER);
    CHECK_EQ(s->index, idx);
    CHECK_EQ(s->offset, idx * 2u);
    CHECK_EQ(s->size, 2u);
}

static uint32_t frontend_case(const char *label, const char *decoded,
                              const char *golden, uint32_t want_buffers,
                              uint32_t want_slots)
{
    char cd[NULLARC_AIR_NIR_DIAG_MAX], cg[NULLARC_AIR_NIR_DIAG_MAX];
    nullarc_air_nir_result rd, rg;
    int rc = compile_text(decoded, &rd, cd, sizeof cd);
    CHECK_EQ(rc, NULLARC_AIR_NIR_OK);
    CHECK_STR(cd, "");
    rc = compile_text(golden, &rg, cg, sizeof cg);
    CHECK_EQ(rc, NULLARC_AIR_NIR_OK);
    CHECK_STR(cg, "");

    CHECK(rd.isa != NULL && rd.isa_bytes != 0u && (rd.isa_bytes % 4u) == 0u);
    CHECK(rg.isa != NULL && rg.isa_bytes != 0u && (rg.isa_bytes % 4u) == 0u);
    CHECK_EQ(isa_last_dword(&rd), 0xBFB00000u);
    CHECK_EQ(isa_last_dword(&rg), 0xBFB00000u);
    CHECK(rd.instructions >= 8u);
    CHECK_EQ(rd.isa_bytes, rg.isa_bytes);
    if (rd.isa && rg.isa && rd.isa_bytes == rg.isa_bytes)
        CHECK(memcmp(rd.isa, rg.isa, rd.isa_bytes) == 0);
    CHECK_EQ(rd.wave_size, 32u);
    CHECK_EQ(rg.wave_size, 32u);
    CHECK_EQ(rd.instructions, rg.instructions);
    CHECK_EQ(rd.vgprs, rg.vgprs);
    CHECK_EQ(rd.sgprs, rg.sgprs);
    CHECK_EQ(rd.user_sgpr_count, rg.user_sgpr_count);
    CHECK_EQ(rd.arg_abi, NULLARC_AIR_NIR_LAYOUT_DIRECT);
    CHECK_EQ(rg.arg_abi, NULLARC_AIR_NIR_LAYOUT_DIRECT);
    CHECK_EQ(rd.n_buffers, want_buffers);
    CHECK_EQ(rg.n_buffers, want_buffers);
    CHECK_EQ(rd.n_scalars, 0u);
    CHECK_EQ(rg.n_scalars, 0u);
    CHECK_EQ(rd.n_arg_slots, want_slots);
    CHECK_EQ(rg.n_arg_slots, want_slots);
    CHECK_EQ(rd.user_sgpr_count, want_buffers * 2u);
    CHECK_EQ(rd.vgprs > 0u, 1);
    CHECK_EQ(rd.sgprs > 0u, 1);
    for (uint32_t i = 0; i < want_slots && i < NULLARC_AIR_NIR_MAX_SLOTS; i++) {
        check_slot(&rd.arg_slots[i], i);
        CHECK_EQ(rg.arg_slots[i].kind, rd.arg_slots[i].kind);
        CHECK_EQ(rg.arg_slots[i].index, rd.arg_slots[i].index);
        CHECK_EQ(rg.arg_slots[i].offset, rd.arg_slots[i].offset);
        CHECK_EQ(rg.arg_slots[i].size, rd.arg_slots[i].size);
    }
    const uint32_t digest = fnv1a32(rd.isa, rd.isa_bytes);
    printf("EVIDENCE %s isa_bytes=%zu instructions=%u vgprs=%u sgprs=%u "
           "user_sgprs=%u n_buffers=%u n_scalars=%u slots=%u fnv1a=%08x "
           "last_dword=%08x\n",
           label, rd.isa_bytes, rd.instructions, rd.vgprs, rd.sgprs,
           rd.user_sgpr_count, rd.n_buffers, rd.n_scalars, rd.n_arg_slots,
           digest, isa_last_dword(&rd));
    nullarc_air_nir_result_free(&rd);
    nullarc_air_nir_result_free(&rg);
    return digest;
}

static void test_frontend(void)
{
    CHECK_EQ(nullarc_air_nir_abi_version(), NULLARC_AIR_NIR_ABI_VERSION);

    spec_t s;
    meta_handles_t h;
    fixture_t fx;
    nvmtl_air_decode_info_t info;
    static nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t len = 0;
    uint32_t digest[5];

    make_add_one(&s, &h);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS, &mod, text,
                            sizeof text, &len, &err), NVMTL_AIR_DECODE_OK);
    CHECK_STR(text, kGoldenAddOne);
    digest[0] = frontend_case("item319_add_one", text, kGoldenAddOne, 1u, 1u);

    make_add_seven(&s, &h);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS, &mod, text,
                            sizeof text, &len, &err), NVMTL_AIR_DECODE_OK);
    CHECK_STR(text, kGoldenAddSeven);
    digest[1] = frontend_case("item319_add_seven", text, kGoldenAddSeven, 1u, 1u);

    make_two_buffers(&s, &h);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS, &mod, text,
                            sizeof text, &len, &err), NVMTL_AIR_DECODE_OK);
    CHECK_STR(text, kGoldenTwoBuffers);
    digest[2] = frontend_case("item319_add_two_buffers", text,
                              kGoldenTwoBuffers, 2u, 2u);

    make_flagged(&s, &h);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS, &mod, text,
                            sizeof text, &len, &err), NVMTL_AIR_DECODE_OK);
    CHECK_STR(text, kGoldenFlagged);
    digest[3] = frontend_case("item319_add_flagged", text, kGoldenFlagged, 2u, 2u);

    make_at0(&s, &h);
    build_fixture(&s, &fx);
    CHECK_EQ(decode_text_fx(&fx, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS, &mod, text,
                            sizeof text, &len, &err), NVMTL_AIR_DECODE_OK);
    CHECK_STR(text, kGoldenAt0);
    digest[4] = frontend_case("item319_add_at0", text, kGoldenAt0, 1u, 1u);

    /* Distinct observable ISA outputs for the five fixtures. */
    for (int i = 0; i < 5; i++) {
        for (int j = i + 1; j < 5; j++)
            CHECK(digest[i] != digest[j]);
    }
    (void)info;
}
#endif

int main(void)
{
    test_positive_decode();
    test_typed_store();
    test_observable_results();
    test_negative_decode();
#ifdef ITEM319_HAVE_FRONTEND
    test_frontend();
#endif
    printf("item319 checks=%d failures=%d\n", g_checks, g_failures);
    if (g_failures) {
        fprintf(stderr, "item319 failures=%d checks=%d\n", g_failures, g_checks);
        return 1;
    }
    return 0;
}
