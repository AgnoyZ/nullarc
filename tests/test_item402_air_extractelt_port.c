/*
 * NullArc - Item 402 port verification: bounded EXTRACTELT (FUNCTION_BLOCK
 * record 6) subset on the merged Item 399 baseline (Item 396 decoder state +
 * Item 395 read-only global LOAD + Item 392/390/393 contracts).
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Verifies the combined contract explicitly:
 *   - bitstream FUNCTION_BLOCK record code 6 (EXTRACTELT) vs internal
 *     instruction kinds BR=6 / CBR=7 / INSERTVALUE=8 / EXTRACTELT=9 never
 *     alias; wrong record-6 arity is malformed and non-FLOAT_VECTOR is gated;
 *   - four-lane i32 read-only addrspace(2) GLOBALVAR LOAD with static i64
 *     indices 0,1,2,3 (CST_CODE_INTEGER and CST_CODE_NULL zero) and i32
 *     indices 0..3, canonical text and per-function value numbering;
 *   - wrong types/widths, dynamic and out-of-range indices, UNDEF/POISON
 *     indices and aggregates, constant vector aggregate, malformed/forward/
 *     cross-function/non-dominating references fail closed with zero publish;
 *   - preserved Item 395 read-only global STORE and alias write refusals;
 *   - to_text tamper negatives (kind/type/operand tampering rejected).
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


/* ---- Item 402 port tests ---- */

static void test_numbering_and_wire_code(void)
{
    /* Internal instruction kinds: BR=6, CBR=7, INSERTVALUE=8, EXTRACTELT=9. */
    CHECK_EQ(NVMTL_AIR_SEM_INST_UNKNOWN, 0u);
    CHECK_EQ(NVMTL_AIR_SEM_INST_GEP, 1u);
    CHECK_EQ(NVMTL_AIR_SEM_INST_CAST, 2u);
    CHECK_EQ(NVMTL_AIR_SEM_INST_LOAD, 3u);
    CHECK_EQ(NVMTL_AIR_SEM_INST_ADD, 4u);
    CHECK_EQ(NVMTL_AIR_SEM_INST_STORE, 5u);
    CHECK_EQ(NVMTL_AIR_SEM_INST_BR, 6u);
    CHECK_EQ(NVMTL_AIR_SEM_INST_CBR, 7u);
    CHECK_EQ(NVMTL_AIR_SEM_INST_INSERTVALUE, 8u);
    CHECK_EQ(NVMTL_AIR_SEM_INST_EXTRACTELT, 9u);
    CHECK_EQ(NVMTL_AIR_SEM_STRUCT_INTERP_FIELDS, 2u);

    /* Bitstream record 6 is EXTRACTELT: a 1-operand record 6 is malformed
     * (not a BR/CBR/INSERTVALUE form), and FLOAT_VECTOR-less record 6 is
     * refused at the gate without publishing. */
    spec398_t s;
    memset(&s, 0, sizeof s);
    s.nglob = 0; s.nfunc = 1;
    s.mconsts = g_default_mc; s.nmconsts = 2;
    static frec_t recs[2];
    recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
    recs[0] = (frec_t){ 6u, 1u, { 2u }, 1u };
    set_body(&s.body[0], TY_VOID_VEC4I32, 1u, NULL, 0, recs, 2, 1u);
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_MALFORMED, 12u, 6u,
                  "record 6 one-operand malformed");
    recs[0] = (frec_t){ 6u, 2u, { 2u, 1u }, 0u };
    expect_reject_any(&s, NVMTL_AIR_SEMANTIC_FLAG_NONE,
                      "record 6 without FLOAT_VECTOR rejected");
    expect_reject_any(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                      "record 6 BUFFER_OPS-only rejected");
}

static void test_four_lane_i32_load_indices_0_to_3(void)
{
    /* <4 x i32> read-only addrspace(2) global LOAD + static i64 indices
     * 0,1,2,3 (CST_CODE_INTEGER). */
    {
        static const frec_t mc[] = {
            MC_BASE,
            { 1u, 1u, { TY_I64 }, 0u }, { 4u, 1u, { 0u }, 0u },
            { 1u, 1u, { TY_I64 }, 0u }, { 4u, 1u, { 2u }, 0u },
            { 1u, 1u, { TY_I64 }, 0u }, { 4u, 1u, { 4u }, 0u },
            { 1u, 1u, { TY_I64 }, 0u }, { 4u, 1u, { 6u }, 0u },
            { 1u, 1u, { TY_VEC4I32 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1; s.nfunc = 1;
        s.g[0] = (gspec_t){ TY_VEC4I32, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = (int)(sizeof mc / sizeof mc[0]);
        s.g[0].init_vid = cvid_of(&s, 11);
        static const frec_t recs[] = {
            { 20u, 4u, { 0u, TY_VEC4I32, 0u, 0u }, 0u },
            { 6u, 2u, { 9u, 3u }, 0u },
            { 6u, 2u, { 9u, 4u }, 0u },
            { 6u, 2u, { 9u, 5u }, 0u },
            { 6u, 2u, { 9u, 6u }, 0u },
            { 10u, 0u, { 0u }, 0u },
        };
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs, 6, 1u);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "four-lane i64 0..3");
        CHECK_EQ(mod->global_count, 1u);
        CHECK_EQ(mod->globals[0].addrspace, 2u);
        CHECK_EQ(mod->globals[0].is_constant, 1u);
        CHECK_EQ(mod->globals[0].has_initializer, 1u);
        CHECK_EQ(mod->functions[0].inst_count, 5u);
        const nvmtl_air_sem_inst_t *ld = &mod->functions[0].insts[0];
        CHECK_EQ(ld->kind, NVMTL_AIR_SEM_INST_LOAD);
        CHECK_EQ(ld->addrspace, 2u);
        CHECK_EQ(ld->type_id, TY_VEC4I32);
        for (unsigned i = 0; i < 4u; i++) {
            const nvmtl_air_sem_inst_t *e =
                &mod->functions[0].insts[1u + i];
            CHECK_EQ(e->kind, NVMTL_AIR_SEM_INST_EXTRACTELT);
            CHECK_EQ(e->kind, 9u);
            CHECK_EQ(e->type_id, TY_I32);
            CHECK_EQ(e->value_id, 10u + i);
            CHECK_EQ(e->operand_count, 2u);
            CHECK_EQ(e->operands[0].kind, NVMTL_AIR_SEM_VALUE_INSTRUCTION);
            CHECK_EQ(e->operands[0].index, 0u);
            CHECK_EQ(e->operands[1].kind, NVMTL_AIR_SEM_VALUE_CONSTANT);
            CHECK_EQ(e->operands[1].index, 1u + i);
            CHECK_EQ(mod->constants[1u + i].kind, NVMTL_AIR_SEM_CONST_INTEGER);
            CHECK_EQ(mod->constants[1u + i].signed_value, (int64_t)i);
        }
        char text[4096];
        emit_text_checked(mod, text, sizeof text,
                          "%2 = extractelement <4 x i32> %1, i64 0\n",
                          "i64 lane 0");
        CHECK_HAS(text, "%3 = extractelement <4 x i32> %1, i64 1\n");
        CHECK_HAS(text, "%4 = extractelement <4 x i32> %1, i64 2\n");
        CHECK_HAS(text, "%5 = extractelement <4 x i32> %1, i64 3\n");
        free(mod);
    }
    /* Same 4 lanes with CST_CODE_NULL zero for index 0 and i64 integers 1..3. */
    {
        static const frec_t mc[] = {
            MC_BASE,
            { 1u, 1u, { TY_I64 }, 0u }, { 2u, 0u, { 0u }, 0u },
            { 1u, 1u, { TY_I64 }, 0u }, { 4u, 1u, { 2u }, 0u },
            { 1u, 1u, { TY_I64 }, 0u }, { 4u, 1u, { 4u }, 0u },
            { 1u, 1u, { TY_I64 }, 0u }, { 4u, 1u, { 6u }, 0u },
            { 1u, 1u, { TY_VEC4I32 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1; s.nfunc = 1;
        s.g[0] = (gspec_t){ TY_VEC4I32, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = (int)(sizeof mc / sizeof mc[0]);
        s.g[0].init_vid = cvid_of(&s, 11);
        static const frec_t recs[] = {
            { 20u, 4u, { 0u, TY_VEC4I32, 0u, 0u }, 0u },
            { 6u, 2u, { 9u, 3u }, 0u },
            { 6u, 2u, { 9u, 4u }, 0u },
            { 6u, 2u, { 9u, 5u }, 0u },
            { 6u, 2u, { 9u, 6u }, 0u },
            { 10u, 0u, { 0u }, 0u },
        };
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs, 6, 1u);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "four-lane i64 NULL+integer");
        CHECK_EQ(mod->functions[0].inst_count, 5u);
        CHECK_EQ(mod->constants[1].kind, NVMTL_AIR_SEM_CONST_NULL);
        CHECK_EQ(mod->constants[2].kind, NVMTL_AIR_SEM_CONST_INTEGER);
        char text[4096];
        emit_text_checked(mod, text, sizeof text,
                          "%2 = extractelement <4 x i32> %1, i64 0\n",
                          "NULL index 0 text");
        CHECK_HAS(text, "%5 = extractelement <4 x i32> %1, i64 3\n");
        free(mod);
    }
    /* i32 static indices 0..3 also accepted (32-bit index width). */
    {
        static const frec_t mc[] = {
            MC_BASE,
            { 1u, 1u, { TY_I32 }, 0u }, { 4u, 1u, { 0u }, 0u },
            { 1u, 1u, { TY_I32 }, 0u }, { 4u, 1u, { 2u }, 0u },
            { 1u, 1u, { TY_I32 }, 0u }, { 4u, 1u, { 4u }, 0u },
            { 1u, 1u, { TY_I32 }, 0u }, { 4u, 1u, { 6u }, 0u },
            { 1u, 1u, { TY_VEC4I32 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1; s.nfunc = 1;
        s.g[0] = (gspec_t){ TY_VEC4I32, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = (int)(sizeof mc / sizeof mc[0]);
        s.g[0].init_vid = cvid_of(&s, 11);
        static const frec_t recs[] = {
            { 20u, 4u, { 0u, TY_VEC4I32, 0u, 0u }, 0u },
            { 6u, 2u, { 9u, 3u }, 0u },
            { 6u, 2u, { 9u, 4u }, 0u },
            { 6u, 2u, { 9u, 5u }, 0u },
            { 6u, 2u, { 9u, 6u }, 0u },
            { 10u, 0u, { 0u }, 0u },
        };
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs, 6, 1u);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "four-lane i32 0..3");
        CHECK_EQ(mod->functions[0].inst_count, 5u);
        char text[4096];
        emit_text_checked(mod, text, sizeof text,
                          "%2 = extractelement <4 x i32> %1, i32 0\n",
                          "i32 index 0 text");
        CHECK_HAS(text, "%5 = extractelement <4 x i32> %1, i32 3\n");
        free(mod);
    }
}

static void test_negative_contract(void)
{
    /* Scalar aggregate rejected (INVALID_REFERENCE, record 6). */
    {
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 0; s.nfunc = 1;
        s.mconsts = g_default_mc; s.nmconsts = 2;
        static const frec_t recs[] = {
            { 6u, 2u, { 2u, 1u }, 0u },
            { 10u, 0u, { 0u }, 0u },
        };
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "scalar aggregate rejected");
    }
    /* HALF element vector rejected UNSUPPORTED_SEMANTIC. */
    {
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 0; s.nfunc = 1;
        s.mconsts = g_default_mc; s.nmconsts = 2;
        static const frec_t recs[] = {
            { 6u, 2u, { 2u, 1u }, 0u },
            { 10u, 0u, { 0u }, 0u },
        };
        set_body(&s.body[0], TY_VOID_VEC4HALF, 1u, NULL, 0, recs, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                      12u, 6u, "HALF vector element unsupported");
    }
    /* Wrong index types/widths: f32 INVALID_REFERENCE, i8/i16 UNSUPPORTED. */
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
            { 6u, 2u, { 3u, 2u }, 0u },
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
    /* Negative -1 and out-of-range 4/999 static i64 indices rejected. */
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
        recs[0] = (frec_t){ 6u, 2u, { 5u, 2u }, 0u };
        recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        set_body(&s.body[0], TY_VOID_VEC4I32, 1u, NULL, 0, recs, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "negative index -1 rejected");
        recs[0].ops[1] = 3u;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "out-of-range index 4 rejected");
        recs[0].ops[1] = 4u;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "out-of-range index 999 rejected");
    }
    /* Dynamic index from function argument rejected UNSUPPORTED_SEMANTIC. */
    {
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 0; s.nfunc = 1;
        s.mconsts = g_default_mc; s.nmconsts = 2;
        static const frec_t recs[] = {
            { 6u, 2u, { 2u, 3u }, 0u },
            { 10u, 0u, { 0u }, 0u },
        };
        set_body(&s.body[0], TY_VOID_VEC4I32_I64, 1u, NULL, 0, recs, 2, 2u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                      12u, 6u, "dynamic index argument rejected");
    }
    /* UNDEF/POISON index constants rejected INVALID_REFERENCE. */
    {
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 0; s.nfunc = 1;
        s.mconsts = g_default_mc; s.nmconsts = 2;
        static const frec_t fc_undef[] = {
            { 1u, 1u, { TY_I64 }, 0u }, { 3u, 0u, { 0u }, 0u },
        };
        static const frec_t fc_poison[] = {
            { 1u, 1u, { TY_I64 }, 0u }, { 26u, 0u, { 0u }, 0u },
        };
        static const frec_t recs[] = {
            { 6u, 2u, { 2u, 3u }, 0u },
            { 10u, 0u, { 0u }, 0u },
        };
        set_body(&s.body[0], TY_VOID_VEC4I32, 1u, fc_undef, 2, recs, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "UNDEF index constant rejected");
        set_body(&s.body[0], TY_VOID_VEC4I32, 1u, fc_poison, 2, recs, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "POISON index constant rejected");
    }
    /* Constant vector aggregate (executable and UNDEF/POISON) rejected. */
    {
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 0; s.nfunc = 1;
        s.mconsts = g_default_mc; s.nmconsts = 2;
        static const frec_t fc_exec[] = {
            { 1u, 1u, { TY_VEC4I32 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        static const frec_t fc_undef[] = {
            { 1u, 1u, { TY_VEC4I32 }, 0u }, { 3u, 0u, { 0u }, 0u },
        };
        static const frec_t recs[] = {
            { 6u, 2u, { 3u, 1u }, 0u },
            { 10u, 0u, { 0u }, 0u },
        };
        set_body(&s.body[0], TY_VOID_I32, 1u, fc_exec, 2, recs, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                      12u, 6u, "executable constant vector aggregate rejected");
        set_body(&s.body[0], TY_VOID_I32, 1u, fc_undef, 2, recs, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 6u, "UNDEF constant vector aggregate rejected");
    }
    /* Malformed arity, zero/forward/function-kind references and gates. */
    {
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 0; s.nfunc = 1;
        s.mconsts = g_default_mc; s.nmconsts = 2;
        static frec_t recs[2];
        recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        recs[0] = (frec_t){ 6u, 1u, { 2u }, 1u };
        set_body(&s.body[0], TY_VOID_VEC4I32, 1u, NULL, 0, recs, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_MALFORMED, 12u, 6u,
                      "EXTRACTELT 1 operand malformed");
        recs[0] = (frec_t){ 6u, 3u, { 2u, 1u, 1u }, 1u };
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_MALFORMED, 12u, 6u,
                      "EXTRACTELT 3 operands malformed");
        recs[0] = (frec_t){ 6u, 2u, { 0u, 1u }, 1u };
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "EXTRACTELT aggregate rel 0 rejected");
        recs[0] = (frec_t){ 6u, 2u, { 4u, 1u }, 1u };
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "EXTRACTELT aggregate forward rejected");
        recs[0] = (frec_t){ 6u, 2u, { 1u, 0u }, 1u };
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "EXTRACTELT index rel 0 rejected");
        recs[0] = (frec_t){ 6u, 2u, { 3u, 1u }, 1u };
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "EXTRACTELT function-kind aggregate rejected");
        recs[0] = (frec_t){ 6u, 2u, { 2u, 1u }, 0u };
        expect_reject_any(&s, NVMTL_AIR_SEMANTIC_FLAG_NONE,
                          "no-FV EXTRACTELT rejected");
        expect_reject_any(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                          "BUFFER_OPS-only EXTRACTELT rejected");
    }
    /* Non-dominating cross-block EXTRACTELT rejected at CFG validation. */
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
    /* Cross-function/function-kind reference rejected with zero publish. */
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
        static frec_t bad[2];
        bad[0] = (frec_t){ 6u, 2u, { 6u, 4u }, 1u };
        bad[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs0, 3, 1u);
        set_body(&s.body[1], TY_VOID_I32, 1u, NULL, 0, bad, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 6u,
                      "cross-function reference rejected");
    }
}

static void test_preserved_store_alias_refusals(void)
{
    /* Read-only addrspace(2) global STORE refused (const and mutable). */
    {
        static const frec_t mc[] = {
            MC_BASE, { 1u, 1u, { TY_I8 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 2;
        s.g[0] = (gspec_t){ TY_I8, 2u, 1u, 1, 0u, NULL, -1 };
        s.g[1] = (gspec_t){ TY_I8, 2u, 0u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = 4;
        s.nfunc = 1;
        s.g[0].init_vid = cvid_of(&s, 3);
        s.g[1].init_vid = cvid_of(&s, 3);
        static frec_t recs[3];
        recs[0] = (frec_t){ 20u, 4u, { 0u, TY_I8, 0u, 0u }, 0u };
        recs[1] = (frec_t){ 44u, 4u, { 1u, 6u, 1u, 0u }, 0u };
        recs[2] = (frec_t){ 10u, 0u, { 0u }, 0u };
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs, 3, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                      "STORE to mutable global rejected");
        recs[1].ops[0] = 0u;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                      "STORE to constant global rejected");
        recs[1].ops[0] = 1u;
        s.g[1].has_init = 0;
        s.g[1].init_vid = 0u;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                      "STORE to uninitialized mutable global rejected");
    }
    /* Same-span alias LOAD rejected and alias STORE rejected. */
    {
        static const frec_t mc[] = {
            MC_BASE, { 1u, 1u, { TY_I8 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec398_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 2;
        s.g[0] = (gspec_t){ TY_I8, 2u, 1u, 1, 0u, "dup", -1 };
        s.g[1] = (gspec_t){ TY_I8, 2u, 0u, 1, 0u, NULL, 0 };
        s.mconsts = mc; s.nmconsts = 4;
        s.nfunc = 1;
        s.g[0].init_vid = cvid_of(&s, 3);
        s.g[1].init_vid = cvid_of(&s, 3);
        static frec_t recs[2];
        recs[0] = (frec_t){ 20u, 4u, { 0u, TY_I8, 0u, 0u }, 0u };
        recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 20u,
                      "same-span alias LOAD rejected");
        static frec_t store_recs[2];
        /* Direct STORE of i8 NULL (abs3) to shared-span alias target g1 (abs1). */
        store_recs[0] = (frec_t){ 44u, 4u, { 1u, 3u, 0u, 0u }, 0u };
        store_recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, store_recs, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                      "STORE to mutable alias rejected");
        expect_reject_any(&s, NVMTL_AIR_SEMANTIC_FLAG_NONE,
                          "STORE without FLOAT_VECTOR rejected");
    }
}

static void test_totext_tamper_negative(void)
{
    static const frec_t mc[] = {
        MC_BASE,
        { 1u, 1u, { TY_I64 }, 0u }, { 4u, 1u, { 0u }, 0u },
        { 1u, 1u, { TY_VEC4I32 }, 0u }, { 2u, 0u, { 0u }, 0u },
    };
    spec398_t s;
    memset(&s, 0, sizeof s);
    s.nglob = 1; s.nfunc = 1;
    s.g[0] = (gspec_t){ TY_VEC4I32, 2u, 1u, 1, 0u, NULL, -1 };
    s.mconsts = mc; s.nmconsts = (int)(sizeof mc / sizeof mc[0]);
    s.g[0].init_vid = cvid_of(&s, 5);
    static const frec_t recs[] = {
        { 20u, 4u, { 0u, TY_VEC4I32, 0u, 0u }, 0u },
        { 6u, 2u, { 6u, 3u }, 0u },
        { 10u, 0u, { 0u }, 0u },
    };
    set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs, 3, 1u);
    bw_t w;
    build_fixture_398(&w, &s);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
    if (!mod) { g_failures++; return; }
    CHECK_EQ(decode_fx(&w, FV, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    char text[4096];
    size_t tlen = 0;
    nvmtl_air_decode_error_t terr;
    CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &terr),
             NVMTL_AIR_DECODE_OK);
    /* Tamper the accepted EXTRACTELT result kind: to_text must refuse. */
    nvmtl_air_sem_inst_t *e = &mod->functions[0].insts[1];
    const uint32_t saved_type = e->type_id;
    const uint32_t saved_opc = e->operand_count;
    const nvmtl_air_sem_value_t saved_idx = e->operands[1];
    e->type_id = TY_I64; /* wrong result element type */
    CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &terr),
             NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    e->type_id = saved_type;
    e->operand_count = 1u;
    CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &terr),
             NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    e->operand_count = saved_opc;
    e->operands[1].kind = NVMTL_AIR_SEM_VALUE_INSTRUCTION;
    e->operands[1].index = 0u;
    CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &terr),
             NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    e->operands[1] = saved_idx;
    CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &terr),
             NVMTL_AIR_DECODE_OK);
    free(mod);
}

int main(void)
{
    test_numbering_and_wire_code();
    test_four_lane_i32_load_indices_0_to_3();
    test_negative_contract();
    test_preserved_store_alias_refusals();
    test_totext_tamper_negative();
    if (g_failures) {
        fprintf(stderr, "test_item402_air_extractelt_port: %d failures\n",
                g_failures);
        return 1;
    }
    printf("test_item402_air_extractelt_port: OK (%d checks normal)\n",
           g_checks);
    return 0;
}
