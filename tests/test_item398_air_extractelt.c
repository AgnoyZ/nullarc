/*
 * NullArc - Item 398 bounded EXTRACTELT (FUNCTION_BLOCK record 6) subset over the Item 395
 * read-only GLOBALVAR addrspace(2) LOAD baseline: vector argument/prior-vector
 * instruction aggregate, executable static 32/64-bit integer index in range,
 * per-function value numbering, CFG dominance and canonical text.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hand-authored LLVM bitstream fixtures (no LLVM code or tools). Covers the
 * bounded EXTRACTELT subset added by Item 398: vector aggregate from a current-
 * function vector argument or prior vector instruction (typically the Item 395
 * addrspace(2) global LOAD), static executable 32/64-bit integer index in
 * [0, 3] with first/last lane coverage, wrong aggregate/index types, index
 * widths, negative/out-of-range indices, dynamic indices, executable and
 * UNDEF/POISON constant aggregates, index UNDEF/POISON, malformed records,
 * forward/cross-function references, 3-block CFG dominance and non-dominating
 * paths, per-function isolation, 16/17 instruction budget, truncation without
 * partial publish, NOMEM allocation hooks, a 512 KiB secondary pthread stack,
 * finalize split for non-executable global initializers and canonical text.
 * CPU-only offline; no GPU claim. */
#include "nvmtl_air_decode.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stddef.h>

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
    const long long _a = (long long)(a); \
    const long long _b = (long long)(b); \
    g_checks++; \
    if (_a != _b) { \
        fprintf(stderr, "FAIL %s:%d: %s=%lld != %s=%lld\n", \
                __FILE__, __LINE__, #a, _a, #b, _b); \
        g_failures++; \
    } \
} while (0)

#define CHECK_HAS(text, needle) do { \
    g_checks++; \
    if (!strstr((text), (needle))) { \
        fprintf(stderr, "FAIL %s:%d: missing %s in text:\n%s\n", \
                __FILE__, __LINE__, (needle), (text)); \
        g_failures++; \
    } \
} while (0)

typedef struct { uint8_t buf[262144]; size_t bit; } bw_t;
typedef struct { size_t len_pos; size_t body_start; unsigned width; } blk_t;

static void bw_init(bw_t *w) { memset(w, 0, sizeof *w); }
static void bw_put(bw_t *w, uint64_t v, unsigned n)
{
    if (w->bit + n > sizeof(w->buf) * 8u) { g_failures++; return; }
    for (unsigned i = 0; i < n; i++) {
        const size_t b = w->bit++;
        if ((v >> i) & 1u) w->buf[b >> 3] |= (uint8_t)(1u << (b & 7u));
    }
}
static void bw_vbr(bw_t *w, uint64_t v, unsigned width)
{
    const unsigned data_bits = width - 1u;
    const uint64_t mask = ((uint64_t)1u << data_bits) - 1u;
    for (;;) {
        uint64_t chunk = v & mask;
        v >>= data_bits;
        if (v) chunk |= (uint64_t)1u << data_bits;
        bw_put(w, chunk, width);
        if (!v) break;
    }
}
static void bw_align32(bw_t *w) { while (w->bit & 31u) bw_put(w, 0, 1u); }
static void bw_poke32(bw_t *w, size_t bit_pos, uint32_t v)
{
    if ((bit_pos & 31u) || bit_pos / 8u + 4u > sizeof(w->buf)) {
        g_failures++; return;
    }
    const size_t off = bit_pos / 8u;
    for (unsigned i = 0; i < 4u; i++) w->buf[off + i] = (uint8_t)(v >> (8u * i));
}
static void bw_raw_magic(bw_t *w) { bw_put(w, NVMTL_AIR_DECODE_RAW_MAGIC, 32u); }
static blk_t bw_begin_block(bw_t *w, unsigned parent_width, uint32_t block_id,
                            unsigned new_width)
{
    blk_t b;
    b.width = new_width;
    bw_put(w, 1u, parent_width);
    bw_vbr(w, block_id, 8u);
    bw_vbr(w, new_width, 4u);
    bw_align32(w);
    b.len_pos = w->bit;
    b.body_start = w->bit + 32u;
    bw_put(w, 0u, 32u);
    return b;
}
static void bw_end_block(bw_t *w, blk_t b)
{
    bw_put(w, 0u, b.width);
    bw_align32(w);
    bw_poke32(w, b.len_pos, (uint32_t)((w->bit - b.body_start) / 32u));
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
    for (uint32_t i = 0; i < n; i++)
        bw_vbr(w, (unsigned char)s[i], 6u);
}
static void bw_def_begin(bw_t *w, unsigned width, uint32_t nops)
{
    bw_put(w, 2u, width);
    bw_vbr(w, nops, 5u);
}
static void bw_def_literal(bw_t *w, uint64_t v) { bw_put(w, 1u, 1u); bw_vbr(w, v, 8u); }
static void bw_def_blob(bw_t *w) { bw_put(w, 0u, 1u); bw_put(w, 5u, 3u); }

/* Fixed type table ids (0-based, NUM_ENTRY = 25). */
#define TY_VOID        0u
#define TY_OPAQ_PTR    1u
#define TY_I32         2u
#define TY_I32_I32     3u
#define TY_VOID_I32    4u
#define TY_I1          5u
#define TY_I64         6u
#define TY_VOID_FN0    7u
#define TY_I8          8u
#define TY_PTR_I8_A2   9u
#define TY_I16         10u
#define TY_PTR_I16_A2  11u
#define TY_PTR_I32_A2  12u
#define TY_PTR_I64_A2  13u
#define TY_VEC4I32     14u
#define TY_PTR_VEC_A2  15u
#define TY_F32         16u
#define TY_PTR_F32_A2  17u
#define TY_HALF        18u
#define TY_PTR_HALF_A2 19u
#define TY_I16B        20u /* i16 with NO pointer type (negative case) */
#define TY_PTR_I8_A0   21u
#define TY_PTR_I8_A1   22u
#define TY_VOID_PTR_A1 23u /* function type void(ptr addrspace(1) i8) */
#define TY_F32_I32     24u /* function type float(i32) */
/* Item 398 EXTRACTELT fixtures. */
#define TY_VEC4F32     25u
#define TY_PTR_VEC4F32_A2 26u
#define TY_VEC2I32     27u
#define TY_PTR_VEC2I32_A2 28u
#define TY_VEC4HALF    29u
#define TY_PTR_VEC4HALF_A2 30u
#define TY_VOID_VEC4I32 31u /* void(<4 x i32>) */
#define TY_VOID_VEC4I32_I64 32u /* void(<4 x i32>, i64) */
#define TY_VOID_VEC4HALF 33u /* void(<4 x half>) */
#define TY_VOID_VEC2I32 34u /* void(<2 x i32>) */
#define TY_TYPE_COUNT  35u

typedef struct {
    uint32_t code;
    uint32_t nops;
    uint64_t ops[8];
    uint32_t raw; /* body records only: 1 = leave operands literal */
} frec_t;

#define MC_BASE { 1u, 1u, { TY_I32 }, 0u }, { 4u, 1u, { 0u }, 0u }

typedef struct {
    uint32_t type_id;
    uint32_t addrspace;
    uint32_t is_constant;
    int has_init;
    uint32_t init_vid;      /* absolute module value id when has_init */
    const char *name;       /* NULL -> default g<i> */
    int share_name_with;    /* >= 0: reuse that global's name span */
} gspec_t;

typedef struct {
    uint32_t type_id;
    uint32_t blocks;
    int include_fc;
    const frec_t *fconsts;
    int nfconsts;
    const frec_t *recs;
    int nrecs;
    uint32_t params;
} body398_t;

#define MAX_GLOBAL_SPECS 8
#define MAX_FUNC_SPECS   3
typedef struct {
    int nglob;
    gspec_t g[MAX_GLOBAL_SPECS];
    int nfunc;
    body398_t body[MAX_FUNC_SPECS];
    const frec_t *mconsts;
    int nmconsts;
} spec398_t;

static int count_const_values(const frec_t *r, int n)
{
    int c = 0;
    for (int i = 0; i < n; i++) if (r[i].code != 1u) c++;
    return c;
}

/* Module constants always begin with MC_BASE; ordinal counts only the
 * value-producing (non-SETTYPE) records, so the first constant has value id
 * nglob + nfunc. */
static uint32_t cvid_of(const spec398_t *s, int rec_index)
{
    int ord = 0;
    for (int i = 0; i < rec_index; i++)
        if (s->mconsts[i].code != 1u) ord++;
    return (uint32_t)(s->nglob + s->nfunc + ord);
}

static void emit_type_block_398(bw_t *w)
{
    blk_t b = bw_begin_block(w, 2u, 17u, 2u);
    uint64_t ne[1] = { TY_TYPE_COUNT };
    bw_rec(w, 2u, 1u, ne, 1u);
    bw_rec(w, 2u, 2u, NULL, 0u);
    { uint64_t o[1] = { 0u }; bw_rec(w, 2u, 25u, o, 1u); }
    { uint64_t o[1] = { 32u }; bw_rec(w, 2u, 7u, o, 1u); }
    { uint64_t o[3] = { 0u, 2u, 2u }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[3] = { 0u, 0u, 2u }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[1] = { 1u }; bw_rec(w, 2u, 7u, o, 1u); }
    { uint64_t o[1] = { 64u }; bw_rec(w, 2u, 7u, o, 1u); }
    { uint64_t o[2] = { 0u, 0u }; bw_rec(w, 2u, 21u, o, 2u); }
    { uint64_t o[1] = { 8u }; bw_rec(w, 2u, 7u, o, 1u); }
    { uint64_t o[2] = { TY_I8, 2u }; bw_rec(w, 2u, 8u, o, 2u); }
    { uint64_t o[1] = { 16u }; bw_rec(w, 2u, 7u, o, 1u); }
    { uint64_t o[2] = { TY_I16, 2u }; bw_rec(w, 2u, 8u, o, 2u); }
    { uint64_t o[2] = { TY_I32, 2u }; bw_rec(w, 2u, 8u, o, 2u); }
    { uint64_t o[2] = { TY_I64, 2u }; bw_rec(w, 2u, 8u, o, 2u); }
    { uint64_t o[2] = { 4u, TY_I32 }; bw_rec(w, 2u, 12u, o, 2u); }
    { uint64_t o[2] = { TY_VEC4I32, 2u }; bw_rec(w, 2u, 8u, o, 2u); }
    bw_rec(w, 2u, 3u, NULL, 0u);
    { uint64_t o[2] = { TY_F32, 2u }; bw_rec(w, 2u, 8u, o, 2u); }
    bw_rec(w, 2u, 10u, NULL, 0u);
    { uint64_t o[2] = { TY_HALF, 2u }; bw_rec(w, 2u, 8u, o, 2u); }
    { uint64_t o[1] = { 16u }; bw_rec(w, 2u, 7u, o, 1u); }
    { uint64_t o[2] = { TY_I8, 0u }; bw_rec(w, 2u, 8u, o, 2u); }
    { uint64_t o[2] = { TY_I8, 1u }; bw_rec(w, 2u, 8u, o, 2u); }
    { uint64_t o[3] = { 0u, 0u, TY_PTR_I8_A1 }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[3] = { 0u, TY_F32, TY_I32 }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[2] = { 4u, TY_F32 }; bw_rec(w, 2u, 12u, o, 2u); }
    { uint64_t o[2] = { TY_VEC4F32, 2u }; bw_rec(w, 2u, 8u, o, 2u); }
    { uint64_t o[2] = { 2u, TY_I32 }; bw_rec(w, 2u, 12u, o, 2u); }
    { uint64_t o[2] = { TY_VEC2I32, 2u }; bw_rec(w, 2u, 8u, o, 2u); }
    { uint64_t o[2] = { 4u, TY_HALF }; bw_rec(w, 2u, 12u, o, 2u); }
    { uint64_t o[2] = { TY_VEC4HALF, 2u }; bw_rec(w, 2u, 8u, o, 2u); }
    { uint64_t o[3] = { 0u, 0u, TY_VEC4I32 }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[4] = { 0u, 0u, TY_VEC4I32, TY_I64 }; bw_rec(w, 2u, 21u, o, 4u); }
    { uint64_t o[3] = { 0u, 0u, TY_VEC4HALF }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[3] = { 0u, 0u, TY_VEC2I32 }; bw_rec(w, 2u, 21u, o, 3u); }
    bw_end_block(w, b);
}

static void emit_metadata_block_398(bw_t *w, uint64_t mconst_vid,
                                    uint64_t fn_vid)
{
    blk_t b = bw_begin_block(w, 2u, 15u, 2u);
    bw_rec_chars(w, 2u, 1u, "air.arg_type_name");
    bw_rec_chars(w, 2u, 1u, "uint");
    bw_rec_chars(w, 2u, 1u, "air.arg_name");
    bw_rec_chars(w, 2u, 1u, "x");
    { uint64_t o[2] = { TY_I32, mconst_vid }; bw_rec(w, 2u, 2u, o, 2u); }
    { uint64_t o[2] = { TY_OPAQ_PTR, fn_vid }; bw_rec(w, 2u, 2u, o, 2u); }
    { uint64_t o[5] = { 5u, 1u, 2u, 3u, 4u }; bw_rec(w, 2u, 3u, o, 5u); }
    { uint64_t o[1] = { 7u }; bw_rec(w, 2u, 3u, o, 1u); }
    bw_rec(w, 2u, 3u, NULL, 0u);
    { uint64_t o[3] = { 6u, 9u, 8u }; bw_rec(w, 2u, 3u, o, 3u); }
    bw_rec_chars(w, 2u, 4u, "air.kernel");
    { uint64_t o[1] = { 9u }; bw_rec(w, 2u, 10u, o, 1u); }
    bw_end_block(w, b);
}

static void emit_global_record(bw_t *w, const gspec_t *g, uint64_t name_off,
                               uint64_t name_len)
{
    uint64_t ops[8];
    memset(ops, 0, sizeof ops);
    ops[0] = name_off;
    ops[1] = name_len;
    ops[2] = g->type_id;
    ops[3] = ((uint64_t)(g->addrspace & 0x3u) << 2) | 2u |
             (g->is_constant ? 1u : 0u);
    ops[4] = g->has_init ? ((uint64_t)g->init_vid + 1u) : 0u;
    ops[5] = 3u; /* internal */
    ops[6] = 0u;
    ops[7] = 0u;
    bw_rec(w, 2u, 7u, ops, 8u);
}

static void emit_function_record_398(bw_t *w, uint64_t name_off,
                                     uint64_t name_len, uint32_t type_id)
{
    uint64_t ops[19];
    memset(ops, 0, sizeof ops);
    ops[0] = name_off;
    ops[1] = name_len;
    ops[2] = type_id;
    ops[4] = 0u;
    bw_rec(w, 2u, 8u, ops, 19u);
}

static void emit_strtab_block_398(bw_t *w, const char *blob)
{
    blk_t b = bw_begin_block(w, 2u, 23u, 3u);
    bw_def_begin(w, 3u, 2u);
    bw_def_literal(w, 1u);
    bw_def_blob(w);
    const size_t n = strlen(blob);
    bw_put(w, 4u, 3u);
    bw_vbr(w, (uint64_t)n, 6u);
    bw_align32(w);
    for (size_t i = 0; i < n; i++) bw_put(w, (unsigned char)blob[i], 8u);
    bw_align32(w);
    bw_end_block(w, b);
}

static uint64_t enc_signed_398(int64_t v)
{
    return (v >= 0) ? ((uint64_t)v << 1) : (((uint64_t)(-v) << 1) | 1u);
}

static uint64_t rel398(uint32_t cur_vc, uint64_t abs_id)
{
    if (abs_id >= (uint64_t)cur_vc) {
        if (abs_id == (uint64_t)cur_vc) return 0u;
        g_failures++;
        fprintf(stderr, "FAIL fixture abs id %llu >= cur_vc %u\n",
                (unsigned long long)abs_id, cur_vc);
        return 1u;
    }
    return (uint64_t)cur_vc - abs_id;
}

static void emit_body_record_398(bw_t *w, uint32_t *cur_vc, const frec_t *r)
{
    uint64_t ops[8];
    const uint32_t n = r->nops;
    memcpy(ops, r->ops, sizeof ops);
    if (!r->raw) {
        switch (r->code) {
        case 20u: /* LOAD [ptr, type, align, volatile] */
            ops[0] = rel398(*cur_vc, r->ops[0]);
            bw_rec(w, 2u, r->code, ops, n);
            (*cur_vc)++;
            return;
        case 44u: /* STORE [ptr, val, align, volatile] */
            ops[0] = rel398(*cur_vc, r->ops[0]);
            ops[1] = rel398(*cur_vc, r->ops[1]);
            break;
        case 10u: /* RET [val?] */
            if (n == 1u) ops[0] = rel398(*cur_vc, r->ops[0]);
            break;
        case 11u: /* BR [target] or CBR [t, f, cond] */
            if (n == 3u) ops[2] = rel398(*cur_vc, r->ops[2]);
            break;
        case 6u: /* EXTRACTELT [aggregate, index] */
            ops[0] = rel398(*cur_vc, r->ops[0]);
            ops[1] = rel398(*cur_vc, r->ops[1]);
            bw_rec(w, 2u, r->code, ops, n);
            (*cur_vc)++;
            return;
        default:
            break;
        }
    }
    bw_rec(w, 2u, r->code, ops, n);
}

static void emit_body_block_398(bw_t *w, const spec398_t *s,
                                const body398_t *bs)
{
    blk_t fb = bw_begin_block(w, 2u, 12u, 2u);
    { uint64_t nb[1] = { bs->blocks }; bw_rec(w, 2u, 1u, nb, 1u); }
    const int mcount = count_const_values(s->mconsts, s->nmconsts);
    uint32_t cur_vc = (uint32_t)(s->nglob + s->nfunc + mcount + bs->params);
    if (bs->include_fc) {
        blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
        for (int i = 0; i < bs->nfconsts; i++) {
            const frec_t *r = &bs->fconsts[i];
            bw_rec(w, 2u, r->code, r->ops, r->nops);
            if (r->code != 1u) cur_vc++;
        }
        bw_end_block(w, cb);
    }
    for (int i = 0; i < bs->nrecs; i++)
        emit_body_record_398(w, &cur_vc, &bs->recs[i]);
    bw_end_block(w, fb);
}

static const frec_t g_default_mc[] = { MC_BASE };

static void build_fixture_398(bw_t *w, const spec398_t *s)
{
    bw_init(w);
    bw_raw_magic(w);
    char blob[512];
    blob[0] = 0;
    uint64_t goffs[MAX_GLOBAL_SPECS], glens[MAX_GLOBAL_SPECS];
    uint64_t foffs[MAX_FUNC_SPECS], flens[MAX_FUNC_SPECS];
    for (int i = 0; i < s->nglob; i++) {
        if (s->g[i].share_name_with >= 0 && s->g[i].share_name_with < i) {
            goffs[i] = goffs[s->g[i].share_name_with];
            glens[i] = glens[s->g[i].share_name_with];
            continue;
        }
        char nm[32];
        if (s->g[i].name) snprintf(nm, sizeof nm, "%s", s->g[i].name);
        else snprintf(nm, sizeof nm, "g%d", i);
        goffs[i] = (uint64_t)strlen(blob);
        strcat(blob, nm);
        glens[i] = (uint64_t)strlen(nm);
    }
    for (int i = 0; i < s->nfunc; i++) {
        char nm[8];
        snprintf(nm, sizeof nm, "f%d", i);
        foffs[i] = (uint64_t)strlen(blob);
        strcat(blob, nm);
        flens[i] = (uint64_t)strlen(nm);
    }
    const frec_t *mc = s->mconsts ? s->mconsts : g_default_mc;
    const int nmc = s->mconsts ? s->nmconsts : (int)(sizeof g_default_mc / sizeof g_default_mc[0]);
    blk_t mod = bw_begin_block(w, 2u, 8u, 2u);
    { uint64_t v[1] = { 2u }; bw_rec(w, 2u, 1u, v, 1u); }
    bw_rec_chars(w, 2u, 2u, "air64-apple-macosx15.0.0");
    emit_type_block_398(w);
    for (int i = 0; i < s->nglob; i++)
        emit_global_record(w, &s->g[i], goffs[i], glens[i]);
    for (int i = 0; i < s->nfunc; i++)
        emit_function_record_398(w, foffs[i], flens[i],
                                 s->body[i].type_id ? s->body[i].type_id
                                                    : TY_VOID_I32);
    {
        blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
        for (int i = 0; i < nmc; i++)
            bw_rec(w, 2u, mc[i].code, mc[i].ops, mc[i].nops);
        bw_end_block(w, cb);
    }
    emit_metadata_block_398(w, (uint64_t)(s->nglob + s->nfunc),
                            (uint64_t)s->nglob);
    for (int i = 0; i < s->nfunc; i++)
        emit_body_block_398(w, s, &s->body[i]);
    bw_end_block(w, mod);
    emit_strtab_block_398(w, blob);
}

static int decode_fx(const bw_t *w, uint32_t flags, nvmtl_air_decode_info_t *info,
                     nvmtl_air_sem_module_t *mod, nvmtl_air_decode_error_t *err)
{
    memset(info, 0, sizeof *info);
    memset(err, 0, sizeof *err);
    return nvmtl_air_decode_semantic_ex(w->buf, w->bit / 8u, flags, info, mod, err);
}

static void check_module_zero(const nvmtl_air_sem_module_t *mod, const char *label)
{
    const unsigned char *p = (const unsigned char *)mod;
    int nonzero = 0;
    for (size_t i = 0; i < sizeof *mod; i++)
        if (p[i] != 0u) { nonzero = 1; break; }
    g_checks++;
    if (nonzero) {
        fprintf(stderr, "FAIL partial publish: %s\n", label);
        g_failures++;
    }
}

static void expect_ok_s(const spec398_t *s, uint32_t flags,
                        nvmtl_air_sem_module_t *mod, const char *label)
{
    bw_t w;
    build_fixture_398(&w, s);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *tmp = NULL;
    if (!mod) {
        tmp = (nvmtl_air_sem_module_t *)calloc(1u, sizeof *tmp);
        if (!tmp) { g_failures++; return; }
        mod = tmp;
    }
    const int rc = decode_fx(&w, flags, &info, mod, &err);
    g_checks++;
    if (rc != NVMTL_AIR_DECODE_OK) {
        fprintf(stderr, "FAIL %s: rc=%d (%s) block=%u record=%u bit=%zu\n",
                label, rc, nvmtl_air_decode_status_str(rc), err.block_id,
                err.record_code, err.bit_offset);
        g_failures++;
    }
    free(tmp);
}

static void expect_fail_s(const spec398_t *s, uint32_t flags, int want_status,
                          uint32_t want_block, uint32_t want_record,
                          const char *label)
{
    bw_t w;
    build_fixture_398(&w, s);
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    if (!mod) { g_failures++; return; }
    memset(mod, 0xA5, sizeof *mod);
    const int rc = decode_fx(&w, flags, &info, mod, &err);
    g_checks++;
    if (rc != want_status) {
        fprintf(stderr, "FAIL %s: rc=%d (%s) expected %d (%s) block=%u record=%u bit=%zu\n",
                label, rc, nvmtl_air_decode_status_str(rc), want_status,
                nvmtl_air_decode_status_str(want_status), err.block_id,
                err.record_code, err.bit_offset);
        g_failures++;
    }
    g_checks++;
    if (err.status != want_status ||
        (want_block != UINT32_MAX && err.block_id != want_block) ||
        (want_record != UINT32_MAX && err.record_code != want_record)) {
        fprintf(stderr, "FAIL %s: err status=%d block=%u record=%u; "
                "expected %d/%u/%u\n", label, err.status, err.block_id,
                err.record_code, want_status, want_block, want_record);
        g_failures++;
    }
    check_module_zero(mod, label);
    free(mod);
}

static void expect_reject_any(const spec398_t *s, uint32_t flags,
                              const char *label)
{
    bw_t w;
    build_fixture_398(&w, s);
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    if (!mod) { g_failures++; return; }
    memset(mod, 0xA5, sizeof *mod);
    const int rc = decode_fx(&w, flags, &info, mod, &err);
    g_checks++;
    if (rc == NVMTL_AIR_DECODE_OK) {
        fprintf(stderr, "FAIL %s: unexpectedly accepted\n", label);
        g_failures++;
    }
    check_module_zero(mod, label);
    free(mod);
}

static const uint32_t FV = NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR;

static void emit_text_checked(const nvmtl_air_sem_module_t *mod, char *text,
                              size_t cap, const char *needle, const char *label)
{
    nvmtl_air_decode_error_t terr;
    size_t tlen = 0;
    const int rc = nvmtl_air_decode_to_text(mod, text, cap, &tlen, &terr);
    g_checks++;
    if (rc != NVMTL_AIR_DECODE_OK) {
        fprintf(stderr, "FAIL %s text rc=%d (%s)\n", label, rc,
                nvmtl_air_decode_status_str(rc));
        g_failures++;
        return;
    }
    if (needle) CHECK_HAS(text, needle);
}


static void set_body(body398_t *b, uint32_t type_id, uint32_t blocks,
                     const frec_t *fc, int nfc, const frec_t *recs, int nrecs,
                     uint32_t params)
{
    memset(b, 0, sizeof *b);
    b->type_id = type_id;
    b->blocks = blocks;
    b->include_fc = fc != NULL;
    b->fconsts = fc;
    b->nfconsts = nfc;
    b->recs = recs;
    b->nrecs = nrecs;
    b->params = params;
}

/* ---- 1. Positive: first/last lanes, widths, argument source, text ---- */

static void test_positive_extractelt(void)
{
    /* <4 x i32> LOAD from a const addrspace(2) global; i64 index 0 and 3. */
    {
        static const frec_t mc[] = {
            MC_BASE,
            { 1u, 1u, { TY_I64 }, 0u }, { 2u, 0u, { 0u }, 0u },
            { 1u, 1u, { TY_I64 }, 0u }, { 4u, 1u, { 6u }, 0u },
            { 1u, 1u, { TY_VEC4I32 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1; s.nfunc = 1;
        s.g[0] = (gspec_t){ TY_VEC4I32, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = (int)(sizeof mc / sizeof mc[0]);
        s.g[0].init_vid = cvid_of(&s, 7); /* vec4i32 NULL */
        frec_t recs[4];
        recs[0] = (frec_t){ 20u, 4u, { 0u, TY_VEC4I32, 0u, 0u }, 0u };
        recs[1] = (frec_t){ 6u, 2u, { 7u, 3u }, 0u }; /* LOAD result id 7 */
        recs[2] = (frec_t){ 6u, 2u, { 7u, 4u }, 0u };
        recs[3] = (frec_t){ 10u, 0u, { 0u }, 0u };
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs, 4, 1u);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "vec4i32 LOAD + EXTRACTELT first/last i64");
        CHECK_EQ(mod->functions[0].inst_count, 3u);
        CHECK_EQ(mod->functions[0].insts[0].kind, NVMTL_AIR_SEM_INST_LOAD);
        CHECK_EQ(mod->functions[0].insts[0].value_id, 7u);
        const nvmtl_air_sem_inst_t *e0 = &mod->functions[0].insts[1];
        const nvmtl_air_sem_inst_t *e1 = &mod->functions[0].insts[2];
        CHECK_EQ(e0->kind, NVMTL_AIR_SEM_INST_EXTRACTELT);
        CHECK_EQ(e0->type_id, TY_I32);
        CHECK_EQ(e0->value_id, 8u);
        CHECK_EQ(e0->operand_count, 2u);
        CHECK_EQ(e0->operands[0].kind, NVMTL_AIR_SEM_VALUE_INSTRUCTION);
        CHECK_EQ(e0->operands[0].index, 0u);
        CHECK_EQ(e0->operands[1].kind, NVMTL_AIR_SEM_VALUE_CONSTANT);
        CHECK_EQ(e0->operands[1].index, 1u); /* i64 0 */
        CHECK_EQ(e1->kind, NVMTL_AIR_SEM_INST_EXTRACTELT);
        CHECK_EQ(e1->type_id, TY_I32);
        CHECK_EQ(e1->value_id, 9u);
        CHECK_EQ(e1->operands[0].kind, NVMTL_AIR_SEM_VALUE_INSTRUCTION);
        CHECK_EQ(e1->operands[0].index, 0u);
        CHECK_EQ(e1->operands[1].index, 2u); /* i64 3 */
        char text[4096];
        emit_text_checked(mod, text, sizeof text,
                          "%2 = extractelement <4 x i32> %1, i64 0\n",
                          "vec4i32 first text");
        CHECK_HAS(text, "%3 = extractelement <4 x i32> %1, i64 3\n");
        free(mod);
    }
    /* <4 x float> LOAD with legal i32 index 1 (32-bit index width). */
    {
        static const frec_t mc[] = {
            MC_BASE,
            { 1u, 1u, { TY_I32 }, 0u }, { 4u, 1u, { 2u }, 0u },
            { 1u, 1u, { TY_VEC4F32 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1; s.nfunc = 1;
        s.g[0] = (gspec_t){ TY_VEC4F32, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = (int)(sizeof mc / sizeof mc[0]);
        s.g[0].init_vid = cvid_of(&s, 5); /* vec4f32 NULL */
        frec_t recs[3];
        recs[0] = (frec_t){ 20u, 4u, { 0u, TY_VEC4F32, 0u, 0u }, 0u };
        recs[1] = (frec_t){ 6u, 2u, { 6u, 3u }, 0u }; /* LOAD result id 6 */
        recs[2] = (frec_t){ 10u, 0u, { 0u }, 0u };
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs, 3, 1u);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "vec4f32 LOAD + EXTRACTELT i32");
        CHECK_EQ(mod->functions[0].insts[1].kind,
                 NVMTL_AIR_SEM_INST_EXTRACTELT);
        CHECK_EQ(mod->functions[0].insts[1].type_id, TY_F32);
        char text[4096];
        emit_text_checked(mod, text, sizeof text,
                          "%2 = extractelement <4 x float> %1, i32 1\n",
                          "vec4f32 text");
        free(mod);
    }
    /* <2 x i32> first and last lane (i64 0/1), 2-lane boundary. */
    {
        static const frec_t mc[] = {
            MC_BASE,
            { 1u, 1u, { TY_I64 }, 0u }, { 2u, 0u, { 0u }, 0u },
            { 1u, 1u, { TY_I64 }, 0u }, { 4u, 1u, { 2u }, 0u },
            { 1u, 1u, { TY_VEC2I32 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1; s.nfunc = 1;
        s.g[0] = (gspec_t){ TY_VEC2I32, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = (int)(sizeof mc / sizeof mc[0]);
        s.g[0].init_vid = cvid_of(&s, 7);
        frec_t recs[4];
        recs[0] = (frec_t){ 20u, 4u, { 0u, TY_VEC2I32, 0u, 0u }, 0u };
        recs[1] = (frec_t){ 6u, 2u, { 7u, 3u }, 0u };
        recs[2] = (frec_t){ 6u, 2u, { 7u, 4u }, 0u };
        recs[3] = (frec_t){ 10u, 0u, { 0u }, 0u };
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs, 4, 1u);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "vec2i32 first/last lanes");
        CHECK_EQ(mod->functions[0].inst_count, 3u);
        free(mod);
    }
    /* Vector argument aggregate (no LOAD): <4 x i32> param, i64 index 2. */
    {
        static const frec_t mc[] = {
            MC_BASE,
            { 1u, 1u, { TY_I64 }, 0u }, { 4u, 1u, { 4u }, 0u },
        };
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 0; s.nfunc = 1;
        s.mconsts = mc; s.nmconsts = (int)(sizeof mc / sizeof mc[0]);
        frec_t recs[2];
        recs[0] = (frec_t){ 6u, 2u, { 3u, 2u }, 0u }; /* param id 3 */
        recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        set_body(&s.body[0], TY_VOID_VEC4I32, 1u, NULL, 0, recs, 2, 1u);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "vector argument EXTRACTELT");
        CHECK_EQ(mod->functions[0].inst_count, 1u);
        const nvmtl_air_sem_inst_t *e = &mod->functions[0].insts[0];
        CHECK_EQ(e->kind, NVMTL_AIR_SEM_INST_EXTRACTELT);
        CHECK_EQ(e->type_id, TY_I32);
        CHECK_EQ(e->value_id, 4u);
        CHECK_EQ(e->operands[0].kind, NVMTL_AIR_SEM_VALUE_ARGUMENT);
        CHECK_EQ(e->operands[0].index, 0u);
        char text[4096];
        emit_text_checked(mod, text, sizeof text,
                          "%1 = extractelement <4 x i32> %0, i64 2\n",
                          "vector argument text");
        free(mod);
    }
}

/* ---- 2. Negative: aggregate/index types, widths, range, dynamic ---- */

static void test_reject_types_ranges_dynamic(void)
{
    /* Scalar aggregate rejected. */
    {
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 0; s.nfunc = 1;
        s.mconsts = g_default_mc; s.nmconsts = 2;
        static const frec_t recs[] = {
            { 6u, 2u, { 2u, 1u }, 0u }, /* param i32 id2, i32 0 id1 */
            { 10u, 0u, { 0u }, 0u },
        };
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "scalar aggregate rejected");
    }
    /* HALF vector element rejected UNSUPPORTED_SEMANTIC. */
    {
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 0; s.nfunc = 1;
        s.mconsts = g_default_mc; s.nmconsts = 2;
        static const frec_t recs[] = {
            { 6u, 2u, { 2u, 1u }, 0u }, /* vec4half param id2, i32 0 id1 */
            { 10u, 0u, { 0u }, 0u },
        };
        set_body(&s.body[0], TY_VOID_VEC4HALF, 1u, NULL, 0, recs, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                      12u, 6u, "HALF vector element unsupported");
    }
    /* Wrong index types/widths: f32 (non-integer), i8 and i16 widths. */
    {
        static const frec_t mc_f32[] = {
            MC_BASE,
            { 1u, 1u, { TY_F32 }, 0u }, { 6u, 1u, { 0u }, 0u },
        };
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 0; s.nfunc = 1;
        s.mconsts = mc_f32; s.nmconsts = 4;
        static const frec_t recs[] = {
            { 6u, 2u, { 3u, 2u }, 0u }, /* vec arg id3, f32 0 id2 */
            { 10u, 0u, { 0u }, 0u },
        };
        set_body(&s.body[0], TY_VOID_VEC4I32, 1u, NULL, 0, recs, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "f32 index rejected");
        static const frec_t mc_i8[] = {
            MC_BASE,
            { 1u, 1u, { TY_I8 }, 0u }, { 4u, 1u, { 0u }, 0u },
        };
        s.mconsts = mc_i8; s.nmconsts = 4;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                      12u, 6u, "i8 index width rejected");
        static const frec_t mc_i16[] = {
            MC_BASE,
            { 1u, 1u, { TY_I16 }, 0u }, { 4u, 1u, { 0u }, 0u },
        };
        s.mconsts = mc_i16; s.nmconsts = 4;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                      12u, 6u, "i16 index width rejected");
    }
    /* Negative and out-of-range static indices (i64). */
    {
        static const frec_t mc[] = {
            MC_BASE,
            { 1u, 1u, { TY_I64 }, 0u }, { 4u, 1u, { 3u }, 0u },
            { 1u, 1u, { TY_I64 }, 0u }, { 4u, 1u, { 8u }, 0u },
            { 1u, 1u, { TY_I64 }, 0u }, { 4u, 1u, { 1998u }, 0u },
        };
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 0; s.nfunc = 1;
        s.mconsts = mc; s.nmconsts = (int)(sizeof mc / sizeof mc[0]);
        static frec_t recs[2];
        recs[0] = (frec_t){ 6u, 2u, { 5u, 2u }, 0u }; /* vec arg id5 */
        recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        set_body(&s.body[0], TY_VOID_VEC4I32, 1u, NULL, 0, recs, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "negative index -1 rejected");
        recs[0].ops[1] = 3u; /* i64 4 out of range for 4 lanes */
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "out-of-range index 4 rejected");
        recs[0].ops[1] = 4u; /* i64 999 */
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "out-of-range index 999 rejected");
    }
    /* 2-lane vector rejects index 2. */
    {
        static const frec_t mc[] = {
            MC_BASE,
            { 1u, 1u, { TY_I64 }, 0u }, { 4u, 1u, { 4u }, 0u },
        };
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 0; s.nfunc = 1;
        s.mconsts = mc; s.nmconsts = 4;
        static const frec_t recs[] = {
            { 6u, 2u, { 3u, 2u }, 0u }, /* vec2 param id3, i64 2 id2 */
            { 10u, 0u, { 0u }, 0u },
        };
        set_body(&s.body[0], TY_VOID_VEC2I32, 1u, NULL, 0, recs, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "2-lane out-of-range index 2 rejected");
    }
    /* Dynamic index from a prior LOAD i64 instruction. */
    {
        static const frec_t mc[] = {
            MC_BASE,
            { 1u, 1u, { TY_I64 }, 0u }, { 2u, 0u, { 0u }, 0u },
            { 1u, 1u, { TY_VEC4I32 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 2; s.nfunc = 1;
        s.g[0] = (gspec_t){ TY_VEC4I32, 2u, 1u, 1, 0u, NULL, -1 };
        s.g[1] = (gspec_t){ TY_I64, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = (int)(sizeof mc / sizeof mc[0]);
        s.g[0].init_vid = cvid_of(&s, 5);
        s.g[1].init_vid = cvid_of(&s, 3);
        frec_t recs[4];
        recs[0] = (frec_t){ 20u, 4u, { 0u, TY_VEC4I32, 0u, 0u }, 0u };
        recs[1] = (frec_t){ 20u, 4u, { 1u, TY_I64, 0u, 0u }, 0u };
        recs[2] = (frec_t){ 6u, 2u, { 7u, 8u }, 0u }; /* idx LOAD i64 */
        recs[3] = (frec_t){ 10u, 0u, { 0u }, 0u };
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs, 4, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                      12u, 6u, "dynamic index instruction rejected");
    }
    /* Dynamic index from a function argument. */
    {
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 0; s.nfunc = 1;
        s.mconsts = g_default_mc; s.nmconsts = 2;
        static const frec_t recs[] = {
            { 6u, 2u, { 2u, 3u }, 0u }, /* vec arg id2, i64 arg id3 */
            { 10u, 0u, { 0u }, 0u },
        };
        set_body(&s.body[0], TY_VOID_VEC4I32_I64, 1u, NULL, 0, recs, 2, 2u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                      12u, 6u, "dynamic index argument rejected");
    }
}

/* ---- 3. UNDEF/POISON and constant aggregate/global finalize split ---- */

static void test_undefined_and_const_aggregate(void)
{
    /* Executable vector constant aggregate is outside the minimal subset. */
    {
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 0; s.nfunc = 1;
        s.mconsts = g_default_mc; s.nmconsts = 2;
        static const frec_t fc[] = {
            { 1u, 1u, { TY_VEC4I32 }, 0u },
            { 2u, 0u, { 0u }, 0u }, /* local vec4 zeroinitializer */
        };
        static const frec_t recs[] = {
            { 6u, 2u, { 3u, 1u }, 0u }, /* agg local const id3, idx i32 0 id1 */
            { 10u, 0u, { 0u }, 0u },
        };
        set_body(&s.body[0], TY_VOID_I32, 1u, fc, 2, recs, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                      12u, 6u, "executable constant vector aggregate rejected");
    }
    /* UNDEF/POISON vector constant aggregate rejected. */
    {
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 0; s.nfunc = 1;
        s.mconsts = g_default_mc; s.nmconsts = 2;
        static const frec_t fc_undef[] = {
            { 1u, 1u, { TY_VEC4I32 }, 0u },
            { 3u, 0u, { 0u }, 0u },
        };
        static const frec_t fc_poison[] = {
            { 1u, 1u, { TY_VEC4I32 }, 0u },
            { 26u, 0u, { 0u }, 0u },
        };
        static const frec_t recs[] = {
            { 6u, 2u, { 3u, 1u }, 0u },
            { 10u, 0u, { 0u }, 0u },
        };
        set_body(&s.body[0], TY_VOID_I32, 1u, fc_undef, 2, recs, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "UNDEF vector aggregate rejected");
        set_body(&s.body[0], TY_VOID_I32, 1u, fc_poison, 2, recs, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "POISON vector aggregate rejected");
    }
    /* UNDEF/POISON index constants rejected. */
    {
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 0; s.nfunc = 1;
        s.mconsts = g_default_mc; s.nmconsts = 2;
        static const frec_t fc_undef[] = {
            { 1u, 1u, { TY_I64 }, 0u },
            { 3u, 0u, { 0u }, 0u },
        };
        static const frec_t fc_poison[] = {
            { 1u, 1u, { TY_I64 }, 0u },
            { 26u, 0u, { 0u }, 0u },
        };
        static const frec_t recs[] = {
            { 6u, 2u, { 2u, 3u }, 0u }, /* vec arg id2, local idx id3 */
            { 10u, 0u, { 0u }, 0u },
        };
        set_body(&s.body[0], TY_VOID_VEC4I32, 1u, fc_undef, 2, recs, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "UNDEF index constant rejected");
        set_body(&s.body[0], TY_VOID_VEC4I32, 1u, fc_poison, 2, recs, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "POISON index constant rejected");
    }
    /* Non-executable global vector initializer: LOAD+EXTRACTELT pass
     * structurally, complete module finalize rejects at block 8 record 7.
     * An appended unsupported PHI proves EXTRACTELT itself was accepted. */
    {
        static const frec_t mc_undef[] = {
            MC_BASE,
            { 1u, 1u, { TY_VEC4I32 }, 0u }, { 3u, 0u, { 0u }, 0u },
        };
        static const frec_t mc_poison[] = {
            MC_BASE,
            { 1u, 1u, { TY_VEC4I32 }, 0u }, { 26u, 0u, { 0u }, 0u },
        };
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1; s.nfunc = 1;
        s.g[0] = (gspec_t){ TY_VEC4I32, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc_undef; s.nmconsts = 4;
        s.g[0].init_vid = cvid_of(&s, 3);
        frec_t recs[4];
        recs[0] = (frec_t){ 20u, 4u, { 0u, TY_VEC4I32, 0u, 0u }, 0u };
        recs[1] = (frec_t){ 6u, 2u, { 5u, 2u }, 0u }; /* LOAD id5, i32 0 id2 */
        recs[2] = (frec_t){ 10u, 0u, { 0u }, 0u };
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs, 3, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 8u, 7u,
                      "UNDEF vector global initializer finalize rejects");
        recs[2] = (frec_t){ 16u, 5u, { 1u, 1u, 0u, 1u, 0u }, 1u }; /* PHI */
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs, 3, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                      12u, 16u, "UNDEF initializer EXTRACTELT reached PHI");
        s.mconsts = mc_poison;
        s.g[0].init_vid = cvid_of(&s, 3);
        recs[2] = (frec_t){ 10u, 0u, { 0u }, 0u };
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs, 3, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 8u, 7u,
                      "POISON vector global initializer finalize rejects");
    }
}

/* ---- 4. Malformed shape and illegal/forward references ---- */

static void test_malformed_and_refs(void)
{
    spec398_t s;
    memset(&s, 0, sizeof s);
    s.nglob = 0; s.nfunc = 1;
    s.mconsts = g_default_mc; s.nmconsts = 2;
    /* module values: f0 id0, i32 0 id1, vec arg id2; cur_vc = 3. */
    static frec_t recs[2];
    recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
    /* Wrong operand counts. */
    recs[0] = (frec_t){ 6u, 1u, { 2u }, 1u };
    set_body(&s.body[0], TY_VOID_VEC4I32, 1u, NULL, 0, recs, 2, 1u);
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_MALFORMED, 12u, 6u,
                  "EXTRACTELT 1 operand malformed");
    recs[0] = (frec_t){ 6u, 3u, { 2u, 1u, 1u }, 1u };
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_MALFORMED, 12u, 6u,
                  "EXTRACTELT 3 operands malformed");
    /* Relative ref 0, out-of-range/forward, function-kind, wrong slots. */
    recs[0] = (frec_t){ 6u, 2u, { 0u, 1u }, 1u };
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                  "EXTRACTELT aggregate rel 0 rejected");
    recs[0] = (frec_t){ 6u, 2u, { 4u, 1u }, 1u }; /* rel4 > cur_vc 3 */
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                  "EXTRACTELT aggregate forward/out-of-range rejected");
    recs[0] = (frec_t){ 6u, 2u, { 1u, 0u }, 1u };
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                  "EXTRACTELT index rel 0 rejected");
    recs[0] = (frec_t){ 6u, 2u, { 1u, 4u }, 1u };
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                  "EXTRACTELT index out-of-range rejected");
    recs[0] = (frec_t){ 6u, 2u, { 3u, 1u }, 1u }; /* abs 0 = f0 FUNCTION */
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                  "EXTRACTELT function-kind aggregate rejected");
    /* No-FV and BUFFER_OPS-only remain rejected at the gate. */
    recs[0] = (frec_t){ 6u, 2u, { 2u, 1u }, 1u }; /* raw rel1 -> abs3? cur_vc3,
                                                     abs2 param; idx rel1 -> abs2
                                                     vec not int. Use non-raw */
    recs[0] = (frec_t){ 6u, 2u, { 2u, 1u }, 0u };
    set_body(&s.body[0], TY_VOID_VEC4I32, 1u, NULL, 0, recs, 2, 1u);
    expect_reject_any(&s, NVMTL_AIR_SEMANTIC_FLAG_NONE,
                      "no-FV EXTRACTELT rejected");
    expect_reject_any(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                      "BUFFER_OPS-only EXTRACTELT rejected");
}

/* ---- 5. CFG dominance and per-function isolation ---- */

static void test_cfg_and_isolation(void)
{
    /* 3-block dominated path: LOAD in bb0 dominates EXTRACTELT in bb2. */
    {
        static const frec_t mc[] = {
            MC_BASE,
            { 1u, 1u, { TY_I64 }, 0u }, { 2u, 0u, { 0u }, 0u },
            { 1u, 1u, { TY_VEC4I32 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        static const frec_t fc[] = {
            { 1u, 1u, { TY_I1 }, 0u }, { 4u, 1u, { 3u }, 0u },
        };
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1; s.nfunc = 1;
        s.g[0] = (gspec_t){ TY_VEC4I32, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = (int)(sizeof mc / sizeof mc[0]);
        s.g[0].init_vid = cvid_of(&s, 5);
        /* module_vc=5; param id5; local i1 id6; LOAD id7; extract id8. */
        static const frec_t recs[] = {
            { 20u, 4u, { 0u, TY_VEC4I32, 0u, 0u }, 0u },
            { 11u, 3u, { 1u, 2u, 6u }, 0u },
            { 11u, 1u, { 2u }, 0u },
            { 6u, 2u, { 7u, 3u }, 0u },
            { 10u, 0u, { 0u }, 0u },
        };
        set_body(&s.body[0], TY_VOID_I32, 3u, fc, 2, recs, 5, 1u);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "3-block dominated EXTRACTELT accepted");
        CHECK_EQ(mod->functions[0].block_count, 3u);
        CHECK_EQ(mod->functions[0].inst_count, 4u);
        CHECK_EQ(mod->functions[0].insts[3].kind,
                 NVMTL_AIR_SEM_INST_EXTRACTELT);
        CHECK_EQ(mod->functions[0].insts[3].type_id, TY_I32);
        char text[4096];
        emit_text_checked(mod, text, sizeof text,
                          "%2 = extractelement <4 x i32> %1, i64 0\n",
                          "3-block EXTRACTELT text");
        free(mod);
    }
    /* Non-dominating path: LOAD in bb1, EXTRACTELT in bb2 (bb1 does not
     * dominate bb2 because bb0 branches directly to bb2). Rejected at CFG
     * validation with zero publish. */
    {
        static const frec_t mc[] = {
            MC_BASE,
            { 1u, 1u, { TY_I64 }, 0u }, { 2u, 0u, { 0u }, 0u },
            { 1u, 1u, { TY_VEC4I32 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        static const frec_t fc[] = {
            { 1u, 1u, { TY_I1 }, 0u }, { 4u, 1u, { 3u }, 0u },
        };
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1; s.nfunc = 1;
        s.g[0] = (gspec_t){ TY_VEC4I32, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = (int)(sizeof mc / sizeof mc[0]);
        s.g[0].init_vid = cvid_of(&s, 5);
        static const frec_t recs[] = {
            { 11u, 3u, { 1u, 2u, 6u }, 0u },
            { 20u, 4u, { 0u, TY_VEC4I32, 0u, 0u }, 0u },
            { 11u, 1u, { 2u }, 0u },
            { 6u, 2u, { 7u, 3u }, 0u },
            { 10u, 0u, { 0u }, 0u },
        };
        set_body(&s.body[0], TY_VOID_I32, 3u, fc, 2, recs, 5, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, UINT32_MAX, "non-dominating EXTRACTELT rejected");
    }
    /* Two functions each LOAD+EXTRACTELT same global: independent numbering. */
    {
        static const frec_t mc[] = {
            MC_BASE,
            { 1u, 1u, { TY_I64 }, 0u }, { 2u, 0u, { 0u }, 0u },
            { 1u, 1u, { TY_VEC4I32 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1; s.nfunc = 2;
        s.g[0] = (gspec_t){ TY_VEC4I32, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = (int)(sizeof mc / sizeof mc[0]);
        s.g[0].init_vid = cvid_of(&s, 5);
        static const frec_t recs0[] = {
            { 20u, 4u, { 0u, TY_VEC4I32, 0u, 0u }, 0u },
            { 6u, 2u, { 7u, 4u }, 0u },
            { 10u, 0u, { 0u }, 0u },
        };
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs0, 3, 1u);
        set_body(&s.body[1], TY_VOID_I32, 1u, NULL, 0, recs0, 3, 1u);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "two functions isolated EXTRACTELT");
        CHECK_EQ(mod->functions[0].inst_count, 2u);
        CHECK_EQ(mod->functions[1].inst_count, 2u);
        CHECK_EQ(mod->functions[0].insts[1].kind,
                 NVMTL_AIR_SEM_INST_EXTRACTELT);
        CHECK_EQ(mod->functions[1].insts[1].kind,
                 NVMTL_AIR_SEM_INST_EXTRACTELT);
        CHECK_EQ(mod->functions[0].insts[1].value_id,
                 mod->functions[1].insts[1].value_id);
        free(mod);
        /* Second function raw reference to module function value id (f0=1)
         * and a stale/out-of-scope id must fail (no cross-function leak). */
        static frec_t bad[3];
        bad[0] = (frec_t){ 6u, 2u, { 6u, 4u }, 1u }; /* cur_vc7; abs1 f0 */
        bad[1] = (frec_t){ 6u, 2u, { 1u, 4u }, 1u }; /* abs6 param i32 */
        bad[2] = (frec_t){ 10u, 0u, { 0u }, 0u };
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs0, 3, 1u);
        set_body(&s.body[1], TY_VOID_I32, 1u, NULL, 0, bad, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "cross-function function-kind reference rejected");
    }
}

/* ---- 6. Budgets, truncation, NOMEM, 512 KiB stack ---- */

static void make_extract_one(spec398_t *s, frec_t *recs)
{
    static const frec_t mc[] = {
        MC_BASE,
        { 1u, 1u, { TY_I64 }, 0u }, { 2u, 0u, { 0u }, 0u },
        { 1u, 1u, { TY_VEC4I32 }, 0u }, { 2u, 0u, { 0u }, 0u },
    };
    memset(s, 0, sizeof *s);
    s->nglob = 1; s->nfunc = 1;
    s->g[0] = (gspec_t){ TY_VEC4I32, 2u, 1u, 1, 0u, NULL, -1 };
    s->mconsts = mc; s->nmconsts = 6;
    s->g[0].init_vid = cvid_of(s, 5);
    recs[0] = (frec_t){ 20u, 4u, { 0u, TY_VEC4I32, 0u, 0u }, 0u };
    recs[1] = (frec_t){ 6u, 2u, { 6u, 3u }, 0u };
    recs[2] = (frec_t){ 10u, 0u, { 0u }, 0u };
    set_body(&s->body[0], TY_VOID_I32, 1u, NULL, 0, recs, 3, 1u);
}

static void test_budgets_truncation(void)
{
    /* 16 instructions (LOAD + 15 EXTRACTELT) accepted; 17th rejected. */
    {
        static const frec_t mc[] = {
            MC_BASE,
            { 1u, 1u, { TY_VEC4I32 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1; s.nfunc = 1;
        s.g[0] = (gspec_t){ TY_VEC4I32, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = 4;
        s.g[0].init_vid = cvid_of(&s, 3);
        static frec_t recs[18];
        for (int i = 0; i < 15; i++)
            recs[i + 1] = (frec_t){ 6u, 2u, { 5u, 2u }, 0u };
        recs[0] = (frec_t){ 20u, 4u, { 0u, TY_VEC4I32, 0u, 0u }, 0u };
        recs[16] = (frec_t){ 10u, 0u, { 0u }, 0u };
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs, 17, 1u);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "16-instruction EXTRACTELT budget accepted");
        CHECK_EQ(mod->functions[0].inst_count, 16u);
        free(mod);
        recs[16] = (frec_t){ 6u, 2u, { 5u, 2u }, 0u };
        recs[17] = (frec_t){ 10u, 0u, { 0u }, 0u };
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs, 18, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 12u, 6u,
                      "17th instruction EXTRACTELT over budget");
    }
    /* 16 local constants accepted; 17th rejected (unchanged budget). */
    {
        static const frec_t mc[] = {
            MC_BASE,
            { 1u, 1u, { TY_I64 }, 0u }, { 2u, 0u, { 0u }, 0u },
            { 1u, 1u, { TY_VEC4I32 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1; s.nfunc = 1;
        s.g[0] = (gspec_t){ TY_VEC4I32, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = 6;
        s.g[0].init_vid = cvid_of(&s, 5);
        static frec_t fc[18];
        fc[0] = (frec_t){ 1u, 1u, { TY_I64 }, 0u };
        for (int i = 1; i <= 16; i++)
            fc[i] = (frec_t){ 4u, 1u, { enc_signed_398(i) }, 0u };
        static const frec_t recs[] = { { 10u, 0u, { 0u }, 0u } };
        set_body(&s.body[0], TY_VOID_I32, 1u, fc, 17, recs, 1, 1u);
        expect_ok_s(&s, FV, NULL, "16 local constants accepted");
        fc[17] = (frec_t){ 4u, 1u, { enc_signed_398(17) }, 0u };
        set_body(&s.body[0], TY_VOID_I32, 1u, fc, 18, recs, 1, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 11u, 4u,
                      "17th local constant rejected");
    }
    /* Truncation: every sampled prefix fails closed with zero publish. */
    {
        spec398_t s;
        static frec_t recs[3];
        make_extract_one(&s, recs);
        bw_t mw;
        build_fixture_398(&mw, &s);
        const size_t nbytes = mw.bit / 8u;
        for (size_t cut = 0; cut < nbytes; cut += (cut < 32 ? 1u : 17u)) {
            nvmtl_air_sem_module_t *tm =
                (nvmtl_air_sem_module_t *)calloc(1u, sizeof *tm);
            nvmtl_air_decode_info_t info;
            nvmtl_air_decode_error_t err;
            if (!tm) { g_failures++; break; }
            memset(tm, 0xA5, sizeof *tm);
            const int rc = nvmtl_air_decode_semantic_ex(
                mw.buf, cut, FV, &info, tm, &err);
            g_checks++;
            if (rc == NVMTL_AIR_DECODE_OK) {
                fprintf(stderr, "FAIL truncated prefix %zu accepted\n", cut);
                g_failures++;
            }
            check_module_zero(tm, "item398 truncated prefix");
            free(tm);
        }
    }
    /* Layout/contract assertions (ABI unchanged; enum avoids 6/7/8). */
    CHECK_EQ(sizeof(nvmtl_air_sem_module_t), 1241496u);
    CHECK_EQ(sizeof(nvmtl_air_sem_function_t), 7472u);
    CHECK_EQ(sizeof(nvmtl_air_sem_inst_t), 84u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_MODULE_BYTES, 1280u * 1024u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_BLOCKS, 8u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_INSTRS, 16u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_CONSTANTS, 256u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_FUNC_CONSTANTS, 16u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_VALUES, 624u);
    CHECK_EQ(NVMTL_AIR_SEM_INST_BR, 6u);
    CHECK_EQ(NVMTL_AIR_SEM_INST_CBR, 7u);
    CHECK_EQ(NVMTL_AIR_SEM_INST_EXTRACTELT, 9u);
    CHECK(NVMTL_AIR_SEM_INST_EXTRACTELT != 8u);
}

#ifndef ITEM398_SANITIZER
static size_t g_stack_size = 0;
static int stack_rc = -999;
static void *stack_worker(void *arg)
{
    (void)arg;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return NULL;
    if (pthread_attr_getstacksize(&attr, &g_stack_size) != 0) {
        pthread_attr_destroy(&attr);
        return NULL;
    }
    pthread_attr_destroy(&attr);
    spec398_t s;
    static frec_t recs[3];
    make_extract_one(&s, recs);
    bw_t w;
    build_fixture_398(&w, &s);
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
    if (!mod) { stack_rc = -1; return NULL; }
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    stack_rc = nvmtl_air_decode_semantic_ex(
        w.buf, w.bit / 8u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
        &info, mod, &err);
    if (stack_rc == NVMTL_AIR_DECODE_OK &&
        (mod->functions[0].inst_count != 2u ||
         mod->functions[0].insts[1].kind != NVMTL_AIR_SEM_INST_EXTRACTELT))
        stack_rc = -2;
    free(mod);
    return NULL;
}
static void test_stack_512k(void)
{
    pthread_t th;
    pthread_attr_t attr;
    CHECK_EQ(pthread_attr_init(&attr), 0);
    CHECK_EQ(pthread_attr_setstacksize(&attr, 512u * 1024u), 0);
    const int cr = pthread_create(&th, &attr, stack_worker, NULL);
    CHECK_EQ(cr, 0);
    if (cr == 0) {
        void *ret = NULL;
        CHECK_EQ(pthread_join(th, &ret), 0);
    }
    CHECK_EQ(stack_rc, NVMTL_AIR_DECODE_OK);
    CHECK_EQ(g_stack_size, (size_t)(512u * 1024u));
    pthread_attr_destroy(&attr);
}
#endif

#ifdef ITEM398_ALLOC_HOOK
extern void *item398_test_calloc(size_t count, size_t size);
extern void item398_test_free(void *p);
static int g_alloc_calls;
static int g_free_calls;
static int g_live;
static int g_bad_args;
static int g_fail_on_call;
void *item398_test_calloc(size_t count, size_t size)
{
    g_alloc_calls++;
    if (count == 0u || size == 0u || count > SIZE_MAX / size) {
        g_bad_args++;
        return NULL;
    }
    if (g_fail_on_call == g_alloc_calls) return NULL;
    void *p = calloc(count, size);
    if (p) g_live++;
    return p;
}
void item398_test_free(void *p)
{
    if (p) { g_free_calls++; g_live--; }
    free(p);
}
static void test_allocation_failures_398(void)
{
    spec398_t s;
    static frec_t recs[3];
    make_extract_one(&s, recs);
    bw_t w;
    build_fixture_398(&w, &s);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    static nvmtl_air_sem_module_t mod;
    g_fail_on_call = 0; g_alloc_calls = 0; g_free_calls = 0;
    g_live = 0; g_bad_args = 0;
    memset(&mod, 0, sizeof mod);
    CHECK_EQ(nvmtl_air_decode_semantic_ex(
                 w.buf, w.bit / 8u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                 &info, &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(g_alloc_calls, 2);
    CHECK_EQ(g_free_calls, 2);
    CHECK_EQ(g_live, 0);
    CHECK_EQ(g_bad_args, 0);
    CHECK_EQ(mod.functions[0].inst_count, 2u);
    for (int fail = 1; fail <= 2; fail++) {
        g_fail_on_call = fail; g_alloc_calls = 0; g_free_calls = 0;
        g_live = 0; g_bad_args = 0;
        memset(&mod, 0x5a, sizeof mod);
        CHECK_EQ(nvmtl_air_decode_semantic_ex(
                     w.buf, w.bit / 8u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                     &info, &mod, &err), NVMTL_AIR_DECODE_ERR_NOMEM);
        CHECK_EQ(err.status, NVMTL_AIR_DECODE_ERR_NOMEM);
        CHECK_EQ(g_alloc_calls, 2);
        CHECK_EQ(g_free_calls, 1);
        CHECK_EQ(g_live, 0);
        CHECK_EQ(g_bad_args, 0);
        check_module_zero(&mod, "item398 NOMEM no partial publish");
    }
    g_fail_on_call = 0; g_alloc_calls = 0; g_free_calls = 0;
    g_live = 0; g_bad_args = 0;
    memset(&mod, 0, sizeof mod);
    CHECK_EQ(nvmtl_air_decode_semantic_ex(
                 w.buf, w.bit / 8u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                 &info, &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(g_live, 0);
    CHECK_EQ(g_bad_args, 0);
    CHECK_EQ(mod.functions[0].inst_count, 2u);
}
#endif

int main(void)
{
    test_positive_extractelt();
    test_reject_types_ranges_dynamic();
    test_undefined_and_const_aggregate();
    test_malformed_and_refs();
    test_cfg_and_isolation();
    test_budgets_truncation();
#ifndef ITEM398_SANITIZER
    test_stack_512k();
#endif
#ifdef ITEM398_ALLOC_HOOK
    test_allocation_failures_398();
#endif
    if (g_failures) {
        fprintf(stderr, "test_item398_air_extractelt: %d failures\n", g_failures);
        return 1;
    }
#ifdef ITEM398_ALLOC_HOOK
    printf("item398 alloc hook: OK (%d checks)\n", g_checks);
#else
    printf("test_item398_air_extractelt: OK (%d checks normal)\n", g_checks);
#endif
    return 0;
}
