/*
 * NullArc - Item 403 bounded EXTRACTELT (FUNCTION_BLOCK record 6) subset over the Item 395
 * read-only GLOBALVAR addrspace(2) LOAD baseline: vector argument/prior-vector
 * instruction aggregate, executable static 32/64-bit integer index in range,
 * per-function value numbering, CFG dominance and canonical text.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hand-authored LLVM bitstream fixtures (no LLVM code or tools). Covers the
 * bounded EXTRACTELT subset added by Item 403: vector aggregate from a current-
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
/* Item 403 EXTRACTELT fixtures. */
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
#define TY_VOID_I8 35u
#define TY_VOID_I32_I32 36u
#define TY_VOID_I8_I8 37u
#define TY_VOID_I64_I64 38u
#define TY_VOID_I64 39u
#define TY_VOID_F32 40u
#define TY_VOID_F32_F32 41u
#define TY_VOID_I32_I8 42u
#define TY_VOID_I8_I32 43u
#define TY_VOID_I1_I1 44u
#define TY_VOID_I1 45u
#define TY_VOID_PTR_A1_I32 46u
#define TY_VOID_VEC4I32_VEC4I32 47u
#define TY_TYPE_COUNT  48u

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
} body403_t;

#define MAX_GLOBAL_SPECS 8
#define MAX_FUNC_SPECS   3
typedef struct {
    int nglob;
    gspec_t g[MAX_GLOBAL_SPECS];
    int nfunc;
    body403_t body[MAX_FUNC_SPECS];
    const frec_t *mconsts;
    int nmconsts;
} spec403_t;

static int count_const_values(const frec_t *r, int n)
{
    int c = 0;
    for (int i = 0; i < n; i++) if (r[i].code != 1u) c++;
    return c;
}

/* Module constants always begin with MC_BASE; ordinal counts only the
 * value-producing (non-SETTYPE) records, so the first constant has value id
 * nglob + nfunc. */
static uint32_t cvid_of(const spec403_t *s, int rec_index)
{
    int ord = 0;
    for (int i = 0; i < rec_index; i++)
        if (s->mconsts[i].code != 1u) ord++;
    return (uint32_t)(s->nglob + s->nfunc + ord);
}

static void emit_type_block_403(bw_t *w)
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
    { uint64_t o[3] = { 0u, 0u, TY_I8 }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[4] = { 0u, 0u, TY_I32, TY_I32 }; bw_rec(w, 2u, 21u, o, 4u); }
    { uint64_t o[4] = { 0u, 0u, TY_I8, TY_I8 }; bw_rec(w, 2u, 21u, o, 4u); }
    { uint64_t o[4] = { 0u, 0u, TY_I64, TY_I64 }; bw_rec(w, 2u, 21u, o, 4u); }
    { uint64_t o[3] = { 0u, 0u, TY_I64 }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[3] = { 0u, 0u, TY_F32 }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[4] = { 0u, 0u, TY_F32, TY_F32 }; bw_rec(w, 2u, 21u, o, 4u); }
    { uint64_t o[4] = { 0u, 0u, TY_I32, TY_I8 }; bw_rec(w, 2u, 21u, o, 4u); }
    { uint64_t o[4] = { 0u, 0u, TY_I8, TY_I32 }; bw_rec(w, 2u, 21u, o, 4u); }
    { uint64_t o[4] = { 0u, 0u, TY_I1, TY_I1 }; bw_rec(w, 2u, 21u, o, 4u); }
    { uint64_t o[3] = { 0u, 0u, TY_I1 }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[4] = { 0u, 0u, TY_PTR_I8_A1, TY_I32 }; bw_rec(w, 2u, 21u, o, 4u); }
    { uint64_t o[4] = { 0u, 0u, TY_VEC4I32, TY_VEC4I32 }; bw_rec(w, 2u, 21u, o, 4u); }
    bw_end_block(w, b);
}

static void emit_metadata_block_403(bw_t *w, uint64_t mconst_vid,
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

static void emit_function_record_403(bw_t *w, uint64_t name_off,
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

static void emit_strtab_block_403(bw_t *w, const char *blob)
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

static uint64_t __attribute__((unused)) enc_signed_403(int64_t v)
{
    return (v >= 0) ? ((uint64_t)v << 1) : (((uint64_t)(-v) << 1) | 1u);
}

static uint64_t rel403(uint32_t cur_vc, uint64_t abs_id)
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

static void emit_body_record_403(bw_t *w, uint32_t *cur_vc, const frec_t *r)
{
    uint64_t ops[8];
    const uint32_t n = r->nops;
    memcpy(ops, r->ops, sizeof ops);
    if (!r->raw) {
        switch (r->code) {
        case 20u: /* LOAD [ptr, type, align, volatile] */
            ops[0] = rel403(*cur_vc, r->ops[0]);
            bw_rec(w, 2u, r->code, ops, n);
            (*cur_vc)++;
            return;
        case 44u: /* STORE [ptr, val, align, volatile] */
            ops[0] = rel403(*cur_vc, r->ops[0]);
            ops[1] = rel403(*cur_vc, r->ops[1]);
            break;
        case 10u: /* RET [val?] */
            if (n == 1u) ops[0] = rel403(*cur_vc, r->ops[0]);
            break;
        case 11u: /* BR [target] or CBR [t, f, cond] */
            if (n == 3u) ops[2] = rel403(*cur_vc, r->ops[2]);
            break;
        case 6u: /* EXTRACTELT [aggregate, index] */
            ops[0] = rel403(*cur_vc, r->ops[0]);
            ops[1] = rel403(*cur_vc, r->ops[1]);
            bw_rec(w, 2u, r->code, ops, n);
            (*cur_vc)++;
            return;
        case 3u: /* CAST [src, dst_type, opcode] (dst/opcode literal) */
            if (n >= 1u) ops[0] = rel403(*cur_vc, r->ops[0]);
            bw_rec(w, 2u, r->code, ops, n);
            (*cur_vc)++;
            return;
        case 2u: /* BINOP [lhs, rhs, opcode, flags?] */
            if (n >= 1u) ops[0] = rel403(*cur_vc, r->ops[0]);
            if (n >= 2u) ops[1] = rel403(*cur_vc, r->ops[1]);
            bw_rec(w, 2u, r->code, ops, n);
            (*cur_vc)++;
            return;
        default:
            break;
        }
    }
    bw_rec(w, 2u, r->code, ops, n);
}

static void emit_body_block_403(bw_t *w, const spec403_t *s,
                                const body403_t *bs)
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
        emit_body_record_403(w, &cur_vc, &bs->recs[i]);
    bw_end_block(w, fb);
}

static const frec_t g_default_mc[] = { MC_BASE };

static void build_fixture_403(bw_t *w, const spec403_t *s)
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
    emit_type_block_403(w);
    for (int i = 0; i < s->nglob; i++)
        emit_global_record(w, &s->g[i], goffs[i], glens[i]);
    for (int i = 0; i < s->nfunc; i++)
        emit_function_record_403(w, foffs[i], flens[i],
                                 s->body[i].type_id ? s->body[i].type_id
                                                    : TY_VOID_I32);
    {
        blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
        for (int i = 0; i < nmc; i++)
            bw_rec(w, 2u, mc[i].code, mc[i].ops, mc[i].nops);
        bw_end_block(w, cb);
    }
    emit_metadata_block_403(w, (uint64_t)(s->nglob + s->nfunc),
                            (uint64_t)s->nglob);
    for (int i = 0; i < s->nfunc; i++)
        emit_body_block_403(w, s, &s->body[i]);
    bw_end_block(w, mod);
    emit_strtab_block_403(w, blob);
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

static void expect_ok_s(const spec403_t *s, uint32_t flags,
                        nvmtl_air_sem_module_t *mod, const char *label)
{
    bw_t w;
    build_fixture_403(&w, s);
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

static void expect_fail_s(const spec403_t *s, uint32_t flags, int want_status,
                          uint32_t want_block, uint32_t want_record,
                          const char *label)
{
    bw_t w;
    build_fixture_403(&w, s);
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

static void __attribute__((unused)) expect_reject_any(const spec403_t *s, uint32_t flags,
                              const char *label)
{
    bw_t w;
    build_fixture_403(&w, s);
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


static void set_body(body403_t *b, uint32_t type_id, uint32_t blocks,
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

static const frec_t g_mc_base[] = { MC_BASE };

static void make_vf(spec403_t *s, uint32_t ftype, uint32_t params,
                    const frec_t *fc, int nfc, const frec_t *recs, int nrecs)
{
    memset(s, 0, sizeof *s);
    s->nfunc = 1;
    s->mconsts = g_mc_base;
    s->nmconsts = 2;
    set_body(&s->body[0], ftype, 1u, fc, nfc, recs, nrecs, params);
}

/* ---- 1. Positive: TRUNC/LSHR/AND exact widths, operands, text ---- */

static void test_positive_cast_binop(void)
{
    /* Sample-like chain: <4 x i32> LOAD -> EXTRACTELT i32 -> TRUNC i8 ->
     * LSHR i8 by const 4 -> AND i8 with const 1. */
    {
        static const frec_t mc[] = {
            MC_BASE,
            { 1u, 1u, { TY_I64 }, 0u }, { 2u, 0u, { 0u }, 0u },
            { 1u, 1u, { TY_VEC4I32 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        frec_t fc[] = {
            { 1u, 1u, { TY_I8 }, 0u }, { 4u, 1u, { 8u }, 0u }, /* i8 4 */
            { 1u, 1u, { TY_I8 }, 0u }, { 4u, 1u, { 2u }, 0u }, /* i8 1 */
        };
        spec403_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1; s.nfunc = 1;
        s.g[0] = (gspec_t){ TY_VEC4I32, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = 6;
        s.g[0].init_vid = cvid_of(&s, 5); /* vec4i32 NULL id4 */
        frec_t recs[6];
        recs[0] = (frec_t){ 20u, 4u, { 0u, TY_VEC4I32, 0u, 0u }, 0u };
        recs[1] = (frec_t){ 6u, 2u, { 8u, 3u }, 0u }; /* LOAD id8, i64 0 id3 */
        recs[2] = (frec_t){ 3u, 3u, { 9u, TY_I8, 0u }, 0u }; /* trunc id9 */
        recs[3] = (frec_t){ 2u, 3u, { 10u, 6u, 8u }, 0u }; /* lshr id10, const4 */
        recs[4] = (frec_t){ 2u, 3u, { 11u, 7u, 10u }, 0u }; /* and id11, const1 */
        recs[5] = (frec_t){ 10u, 0u, { 0u }, 0u };
        set_body(&s.body[0], TY_VOID_VEC4I32, 1u, fc, 4, recs, 6, 1u);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "sample-like TRUNC+LSHR+AND chain");
        CHECK_EQ(mod->functions[0].inst_count, 5u);
        const nvmtl_air_sem_inst_t *ins = mod->functions[0].insts;
        CHECK_EQ(ins[0].kind, NVMTL_AIR_SEM_INST_LOAD);
        CHECK_EQ(ins[1].kind, NVMTL_AIR_SEM_INST_EXTRACTELT);
        CHECK_EQ(ins[2].kind, NVMTL_AIR_SEM_INST_CAST);
        CHECK_EQ(ins[2].opcode, NVMTL_AIR_SEM_CAST_TRUNC);
        CHECK_EQ(ins[2].type_id, TY_I8);
        CHECK_EQ(ins[2].value_id, 10u);
        CHECK_EQ(ins[2].operand_count, 1u);
        CHECK_EQ(ins[2].operands[0].kind, NVMTL_AIR_SEM_VALUE_INSTRUCTION);
        CHECK_EQ(ins[2].operands[0].index, 1u);
        CHECK_EQ(ins[3].kind, NVMTL_AIR_SEM_INST_LSHR);
        CHECK_EQ(ins[3].type_id, TY_I8);
        CHECK_EQ(ins[3].value_id, 11u);
        CHECK_EQ(ins[3].flags, 0u);
        CHECK_EQ(ins[3].operand_count, 2u);
        CHECK_EQ(ins[3].operands[0].kind, NVMTL_AIR_SEM_VALUE_INSTRUCTION);
        CHECK_EQ(ins[3].operands[0].index, 2u);
        CHECK_EQ(ins[3].operands[1].kind, NVMTL_AIR_SEM_VALUE_CONSTANT);
        CHECK_EQ(ins[3].operands[1].index, 3u);
        CHECK_EQ(ins[4].kind, NVMTL_AIR_SEM_INST_AND);
        CHECK_EQ(ins[4].type_id, TY_I8);
        CHECK_EQ(ins[4].value_id, 12u);
        CHECK_EQ(ins[4].flags, 0u);
        CHECK_EQ(ins[4].operands[0].kind, NVMTL_AIR_SEM_VALUE_INSTRUCTION);
        CHECK_EQ(ins[4].operands[0].index, 3u);
        CHECK_EQ(ins[4].operands[1].kind, NVMTL_AIR_SEM_VALUE_CONSTANT);
        CHECK_EQ(ins[4].operands[1].index, 4u);
        char text[4096];
        emit_text_checked(mod, text, sizeof text,
                          "%2 = extractelement <4 x i32> %1, i64 0\n",
                          "sample-like extract text");
        CHECK_HAS(text, "%3 = trunc i32 %2 to i8\n");
        CHECK_HAS(text, "%4 = lshr i8 %3, 4\n");
        CHECK_HAS(text, "%5 = and i8 %4, 1\n");
        free(mod);
    }
    /* TRUNC exact-width boundaries: i32->i8, i64->i32, i64->i1, i8->i1. */
    {
        static const struct { uint32_t ftype; uint32_t src; uint32_t dst;
                              const char *line; } cs[] = {
            { TY_VOID_I32, TY_I32, TY_I8, "%1 = trunc i32 %0 to i8\n" },
            { TY_VOID_I64, TY_I64, TY_I32, "%1 = trunc i64 %0 to i32\n" },
            { TY_VOID_I64, TY_I64, TY_I1, "%1 = trunc i64 %0 to i1\n" },
            { TY_VOID_I8, TY_I8, TY_I1, "%1 = trunc i8 %0 to i1\n" },
        };
        for (size_t i = 0; i < sizeof cs / sizeof cs[0]; i++) {
            frec_t recs[2];
            recs[0] = (frec_t){ 3u, 3u, { 2u, cs[i].dst, 0u }, 0u };
            recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
            spec403_t s;
            make_vf(&s, cs[i].ftype, 1u, NULL, 0, recs, 2);
            nvmtl_air_sem_module_t *mod =
                (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
            if (!mod) { g_failures++; continue; }
            expect_ok_s(&s, FV, mod, "TRUNC width boundary");
            CHECK_EQ(mod->functions[0].insts[0].kind,
                     NVMTL_AIR_SEM_INST_CAST);
            CHECK_EQ(mod->functions[0].insts[0].opcode,
                     NVMTL_AIR_SEM_CAST_TRUNC);
            CHECK_EQ(mod->functions[0].insts[0].type_id, cs[i].dst);
            CHECK_EQ(mod->functions[0].insts[0].operands[0].kind,
                     NVMTL_AIR_SEM_VALUE_ARGUMENT);
            CHECK_EQ(mod->functions[0].insts[0].operands[0].index, 0u);
            char text[4096];
            emit_text_checked(mod, text, sizeof text, cs[i].line,
                              "TRUNC text");
            free(mod);
        }
    }
    /* LSHR legal shift bounds: 0 and width-1 for i32/i64/i8. */
    {
        static const struct { uint32_t ftype; uint32_t ty; uint32_t shift;
                              const char *line; } ls[] = {
            { TY_VOID_I32, TY_I32, 0u, "%1 = lshr i32 %0, 0\n" },
            { TY_VOID_I32, TY_I32, 31u, "%1 = lshr i32 %0, 31\n" },
            { TY_VOID_I64, TY_I64, 63u, "%1 = lshr i64 %0, 63\n" },
            { TY_VOID_I8, TY_I8, 7u, "%1 = lshr i8 %0, 7\n" },
        };
        for (size_t i = 0; i < sizeof ls / sizeof ls[0]; i++) {
            frec_t fc[2];
            if (ls[i].shift == 0u) {
                fc[0] = (frec_t){ 1u, 1u, { ls[i].ty }, 0u };
                fc[1] = (frec_t){ 2u, 0u, { 0u }, 0u };
            } else {
                fc[0] = (frec_t){ 1u, 1u, { ls[i].ty }, 0u };
                fc[1] = (frec_t){ 4u, 1u, { (uint64_t)ls[i].shift * 2u }, 0u };
            }
            /* param id2; local const id3; result id4. */
            frec_t recs[2];
            recs[0] = (frec_t){ 2u, 3u, { 2u, 3u, 8u }, 0u };
            recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
            spec403_t s;
            make_vf(&s, ls[i].ftype, 1u, fc, 2, recs, 2);
            nvmtl_air_sem_module_t *mod =
                (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
            if (!mod) { g_failures++; continue; }
            expect_ok_s(&s, FV, mod, "LSHR shift boundary");
            CHECK_EQ(mod->functions[0].insts[0].kind,
                     NVMTL_AIR_SEM_INST_LSHR);
            CHECK_EQ(mod->functions[0].insts[0].type_id, ls[i].ty);
            CHECK_EQ(mod->functions[0].insts[0].operands[0].kind,
                     NVMTL_AIR_SEM_VALUE_ARGUMENT);
            CHECK_EQ(mod->functions[0].insts[0].operands[1].kind,
                     NVMTL_AIR_SEM_VALUE_CONSTANT);
            char text[4096];
            emit_text_checked(mod, text, sizeof text, ls[i].line,
                              "LSHR text");
            free(mod);
        }
    }
    /* AND widths i1/i32 and exact operand order preservation. */
    {
        frec_t recs[2];
        recs[0] = (frec_t){ 2u, 3u, { 2u, 3u, 10u }, 0u };
        recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        frec_t fc_i1[2] = {
            { 1u, 1u, { TY_I1 }, 0u }, { 2u, 0u, { 0u }, 0u }, /* i1 0 */
        };
        spec403_t s;
        make_vf(&s, TY_VOID_I1, 1u, fc_i1, 2, recs, 2);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "AND i1 param + const");
        CHECK_EQ(mod->functions[0].insts[0].kind, NVMTL_AIR_SEM_INST_AND);
        CHECK_EQ(mod->functions[0].insts[0].type_id, TY_I1);
        CHECK_EQ(mod->functions[0].insts[0].operands[0].kind,
                 NVMTL_AIR_SEM_VALUE_ARGUMENT);
        CHECK_EQ(mod->functions[0].insts[0].operands[0].index, 0u);
        CHECK_EQ(mod->functions[0].insts[0].operands[1].kind,
                 NVMTL_AIR_SEM_VALUE_CONSTANT);
        char text[4096];
        emit_text_checked(mod, text, sizeof text,
                          "%1 = and i1 %0, 0\n", "AND i1 text");
        free(mod);
        /* Swapped operands must not be normalized: [const, param]. */
        frec_t fc_i32[2] = {
            { 1u, 1u, { TY_I32 }, 0u }, { 4u, 1u, { 14u }, 0u }, /* i32 7 */
        };
        recs[0] = (frec_t){ 2u, 3u, { 3u, 2u, 10u }, 0u }; /* const id3, param id2 */
        make_vf(&s, TY_VOID_I32, 1u, fc_i32, 2, recs, 2);
        mod = (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "AND i32 swapped operand order");
        CHECK_EQ(mod->functions[0].insts[0].type_id, TY_I32);
        CHECK_EQ(mod->functions[0].insts[0].operands[0].kind,
                 NVMTL_AIR_SEM_VALUE_CONSTANT);
        CHECK_EQ(mod->functions[0].insts[0].operands[1].kind,
                 NVMTL_AIR_SEM_VALUE_ARGUMENT);
        CHECK_EQ(mod->functions[0].insts[0].operands[1].index, 0u);
        emit_text_checked(mod, text, sizeof text,
                          "%1 = and i32 7, %0\n", "AND swapped text");
        free(mod);
        /* LSHR operand order: lhs param, rhs constant 12. */
        recs[0] = (frec_t){ 2u, 3u, { 2u, 3u, 8u }, 0u };
        make_vf(&s, TY_VOID_I32, 1u, fc_i32, 2, recs, 2); /* const is 7; use 12 below */
        frec_t fc_12[2] = {
            { 1u, 1u, { TY_I32 }, 0u },
            { 4u, 1u, { 24u }, 0u }, /* i32 12 */
        };
        make_vf(&s, TY_VOID_I32, 1u, fc_12, 2, recs, 2);
        mod = (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "LSHR operand order i32");
        CHECK_EQ(mod->functions[0].insts[0].kind, NVMTL_AIR_SEM_INST_LSHR);
        CHECK_EQ(mod->functions[0].insts[0].operands[0].kind,
                 NVMTL_AIR_SEM_VALUE_ARGUMENT);
        CHECK_EQ(mod->functions[0].insts[0].operands[0].index, 0u);
        CHECK_EQ(mod->functions[0].insts[0].operands[1].kind,
                 NVMTL_AIR_SEM_VALUE_CONSTANT);
        emit_text_checked(mod, text, sizeof text,
                          "%1 = lshr i32 %0, 12\n", "LSHR order text");
        free(mod);
    }
    /* Existing Item 319 zext/sext i32->i64 stays accepted on VERTEX_VBO. */
    {
        const uint32_t VV = NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                            NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO;
        for (uint32_t op = 1u; op <= 2u; op++) {
            frec_t recs[2];
            recs[0] = (frec_t){ 3u, 3u, { 2u, TY_I64, op }, 0u };
            recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
            spec403_t s;
            make_vf(&s, TY_VOID_I32, 1u, NULL, 0, recs, 2);
            nvmtl_air_sem_module_t *mod =
                (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
            if (!mod) { g_failures++; continue; }
            expect_ok_s(&s, VV, mod, "preserved zext/sext i32->i64");
            CHECK_EQ(mod->functions[0].insts[0].kind,
                     NVMTL_AIR_SEM_INST_CAST);
            CHECK_EQ(mod->functions[0].insts[0].opcode, op);
            CHECK_EQ(mod->functions[0].insts[0].type_id, TY_I64);
            char text[4096];
            emit_text_checked(mod, text, sizeof text,
                              op == 1u ? "%1 = zext i32 %0 to i64\n"
                                       : "%1 = sext i32 %0 to i64\n",
                              "zext/sext text");
            free(mod);
        }
    }
}

/* ---- 2. Wrong types/widths, unknown opcodes, flags, truncation ---- */

static void test_reject_types_widths_opcodes_flags(void)
{
    const uint32_t VV = NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                        NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO;
    /* TRUNC: wrong source types (f32/vector/pointer), wrong dest types
     * (f32/vector/pointer), equal width, widening. */
    {
        frec_t recs[2];
        recs[0] = (frec_t){ 3u, 3u, { 2u, TY_I32, 0u }, 0u };
        recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        spec403_t s;
        make_vf(&s, TY_VOID_F32, 1u, NULL, 0, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 3u, "TRUNC f32 source rejected");
        make_vf(&s, TY_VOID_VEC4I32, 1u, NULL, 0, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 3u, "TRUNC vector source rejected");
        make_vf(&s, TY_VOID_PTR_A1, 1u, NULL, 0, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 3u, "TRUNC pointer source rejected");
        /* i32 source, wrong dests. */
        uint32_t dsts[] = { TY_F32, TY_VEC4I32, TY_PTR_I32_A2, TY_I32,
                            TY_I64, 255u };
        for (size_t i = 0; i < sizeof dsts / sizeof dsts[0]; i++) {
            recs[0] = (frec_t){ 3u, 3u, { 2u, dsts[i], 0u }, 0u };
            make_vf(&s, TY_VOID_I32, 1u, NULL, 0, recs, 2);
            expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                          12u, 3u, "TRUNC bad destination/width rejected");
        }
        /* ops[1] beyond UINT32_MAX is invalid reference. */
        recs[0] = (frec_t){ 3u, 3u, { 1u, (uint64_t)UINT32_MAX + 1u, 0u }, 1u };
        make_vf(&s, TY_VOID_I32, 1u, NULL, 0, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 3u, "TRUNC dest type overflow rejected");
    }
    /* TRUNC gated: BUFFER_OPS-only and flags 0 reject; zext/sext remain
     * rejected under FLOAT_VECTOR-only (Item 395 contract preserved). */
    {
        frec_t recs[2];
        recs[0] = (frec_t){ 3u, 3u, { 2u, TY_I8, 0u }, 0u };
        recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        spec403_t s;
        recs[0] = (frec_t){ 3u, 3u, { 2u, TY_I64, 1u }, 0u };
        make_vf(&s, TY_VOID_I32, 1u, NULL, 0, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                      12u, 3u, "FV-only zext gate preserved");
        recs[0] = (frec_t){ 3u, 3u, { 2u, TY_I64, 2u }, 0u };
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                      12u, 3u, "FV-only sext gate preserved");
        /* zext/sext wrong widths remain invalid under VERTEX_VBO. */
        recs[0] = (frec_t){ 3u, 3u, { 2u, TY_I32, 1u }, 0u };
        expect_fail_s(&s, VV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 3u, "zext dest i32 rejected");
        recs[0] = (frec_t){ 3u, 3u, { 2u, TY_I16, 2u }, 0u };
        expect_fail_s(&s, VV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 3u, "sext dest i16 rejected");
    }
    /* Unknown CAST opcodes under FLOAT_VECTOR are rejected. */
    {
        uint64_t ops_code[] = { 3u, 5u, 7u, 11u, 12u, 255u };
        for (size_t i = 0; i < sizeof ops_code / sizeof ops_code[0]; i++) {
            frec_t recs[2];
            recs[0] = (frec_t){ 3u, 3u, { 2u, TY_I8, ops_code[i] }, 0u };
            recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
            spec403_t s;
            make_vf(&s, TY_VOID_I32, 1u, NULL, 0, recs, 2);
            expect_fail_s(&s, FV,
                          NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                          12u, 3u, "unknown CAST opcode rejected");
        }
    }
    /* BINOP wrong types/widths. */
    {
        frec_t recs[2];
        recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        spec403_t s;
        /* mismatched widths i32/i8 and i8/i32. */
        recs[0] = (frec_t){ 2u, 3u, { 2u, 3u, 8u }, 0u };
        make_vf(&s, TY_VOID_I32_I8, 2u, NULL, 0, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 2u, "LSHR mismatched widths rejected");
        recs[0] = (frec_t){ 2u, 3u, { 2u, 3u, 10u }, 0u };
        make_vf(&s, TY_VOID_I8_I32, 2u, NULL, 0, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 2u, "AND mismatched widths rejected");
        /* f32 operands. */
        recs[0] = (frec_t){ 2u, 3u, { 2u, 3u, 10u }, 0u };
        make_vf(&s, TY_VOID_F32_F32, 2u, NULL, 0, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 2u, "AND f32 operands rejected");
        /* vector operands. */
        recs[0] = (frec_t){ 2u, 3u, { 2u, 3u, 10u }, 0u };
        make_vf(&s, TY_VOID_VEC4I32_VEC4I32, 2u, NULL, 0, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 2u, "AND vector operands rejected");
        /* pointer + i32 operands. */
        recs[0] = (frec_t){ 2u, 3u, { 2u, 3u, 10u }, 0u };
        make_vf(&s, TY_VOID_PTR_A1_I32, 2u, NULL, 0, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 2u, "BINOP pointer operand rejected");
    }
    /* LSHR shift constant rules: wrong type, out-of-range, negative,
     * undefined/poison, dynamic argument/instruction. */
    {
        frec_t recs[2];
        recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        spec403_t s;
        /* i8 constant used with i32 lhs (const id3). */
        frec_t fc_i8[] = {
            { 1u, 1u, { TY_I8 }, 0u }, { 4u, 1u, { 8u }, 0u }, /* i8 4 */
        };
        recs[0] = (frec_t){ 2u, 3u, { 2u, 3u, 8u }, 0u };
        make_vf(&s, TY_VOID_I32, 1u, fc_i8, 2, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 2u, "LSHR shift constant type mismatch");
        /* out-of-range/negative constants: i32 32, i32 -1, i8 8, i8 -1. */
        frec_t fc_bad32[] = {
            { 1u, 1u, { TY_I32 }, 0u }, { 4u, 1u, { 64u }, 0u }, /* 32 */
        };
        make_vf(&s, TY_VOID_I32, 1u, fc_bad32, 2, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 2u, "LSHR shift 32 out of range");
        frec_t fc_neg32[] = {
            { 1u, 1u, { TY_I32 }, 0u }, { 4u, 1u, { 3u }, 0u }, /* -1 */
        };
        make_vf(&s, TY_VOID_I32, 1u, fc_neg32, 2, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 2u, "LSHR negative shift");
        frec_t fc_bad8[] = {
            { 1u, 1u, { TY_I8 }, 0u }, { 4u, 1u, { 16u }, 0u }, /* 8 */
        };
        make_vf(&s, TY_VOID_I8, 1u, fc_bad8, 2, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 2u, "LSHR i8 shift 8 out of range");
        /* UNDEF/POISON shift constants (record 3 / 26). */
        frec_t fc_undef[] = {
            { 1u, 1u, { TY_I32 }, 0u }, { 3u, 0u, { 0u }, 0u },
        };
        make_vf(&s, TY_VOID_I32, 1u, fc_undef, 2, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 2u, "LSHR UNDEF shift rejected");
        frec_t fc_poison[] = {
            { 1u, 1u, { TY_I32 }, 0u }, { 26u, 0u, { 0u }, 0u },
        };
        make_vf(&s, TY_VOID_I32, 1u, fc_poison, 2, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 2u, "LSHR POISON shift rejected");
        /* Dynamic rhs argument (void(i32,i32)). */
        recs[0] = (frec_t){ 2u, 3u, { 2u, 3u, 8u }, 0u };
        make_vf(&s, TY_VOID_I32_I32, 2u, NULL, 0, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                      12u, 2u, "LSHR dynamic argument shift rejected");
        /* Dynamic rhs instruction: AND result used as shift amount. */
        frec_t recs_inst[3];
        recs_inst[0] = (frec_t){ 2u, 3u, { 2u, 3u, 10u }, 0u }; /* AND id4 */
        recs_inst[1] = (frec_t){ 2u, 3u, { 2u, 4u, 8u }, 0u }; /* rhs id4 */
        recs_inst[2] = (frec_t){ 10u, 0u, { 0u }, 0u };
        /* param0 id2, param1 id3, AND result id4; LSHR param0 by id4. */
        make_vf(&s, TY_VOID_I32_I32, 2u, NULL, 0, recs_inst, 3);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                      12u, 2u, "LSHR dynamic instruction shift rejected");
    }
    /* Unknown/unsupported BINOP opcodes, flags and ADD gate preservation. */
    {
        uint64_t bad_ops[] = { 1u, 2u, 3u, 4u, 5u, 6u, 7u, 9u, 11u, 12u, 13u,
                               255u };
        frec_t recs[2];
        recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        spec403_t s;
        make_vf(&s, TY_VOID_I32_I32, 2u, NULL, 0, recs, 2);
        for (size_t i = 0; i < sizeof bad_ops / sizeof bad_ops[0]; i++) {
            recs[0] = (frec_t){ 2u, 3u, { 2u, 3u, bad_ops[i] }, 0u };
            expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                          12u, 2u, "unsupported BINOP opcode rejected");
        }
        /* ADD opcode 0 stays gate-rejected under FLOAT_VECTOR-only. */
        recs[0] = (frec_t){ 2u, 3u, { 2u, 3u, 0u }, 0u };
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                      12u, 2u, "FV-only ADD gate preserved");
        /* Nonzero/unknown flags on LSHR/AND rejected (count 4). */
        frec_t fc[2] = {
            { 1u, 1u, { TY_I32 }, 0u },
            { 4u, 1u, { 24u }, 0u }, /* 12 */
        };
        /* param0 id2, param1 id3, local const id4; LSHR rhs const id4. */
        uint64_t flags_list[] = { 0u, 1u, 2u, 4u, 255u };
        for (size_t i = 0; i < sizeof flags_list / sizeof flags_list[0]; i++) {
            recs[0] = (frec_t){ 2u, 4u,
                { 2u, 4u, 8u, flags_list[i] }, 0u };
            make_vf(&s, TY_VOID_I32_I32, 2u, fc, 2, recs, 2);
            expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                          12u, 2u, "LSHR flags rejected");
            recs[0] = (frec_t){ 2u, 4u,
                { 2u, 3u, 10u, flags_list[i] }, 0u };
            make_vf(&s, TY_VOID_I32_I32, 2u, NULL, 0, recs, 2);
            expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                          12u, 2u, "AND flags rejected");
        }
        /* Malformed CAST count under FLOAT_VECTOR -> MALFORMED. */
        recs[0] = (frec_t){ 3u, 2u, { 2u, TY_I8 }, 0u };
        make_vf(&s, TY_VOID_I32, 1u, NULL, 0, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_MALFORMED,
                      12u, 3u, "CAST count 2 malformed");
        recs[0] = (frec_t){ 3u, 4u, { 2u, TY_I8, 0u, 0u }, 0u };
        make_vf(&s, TY_VOID_I32, 1u, NULL, 0, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_MALFORMED,
                      12u, 3u, "CAST count 4 malformed");
        /* BINOP malformed count under FLOAT_VECTOR rejects at gate. */
        recs[0] = (frec_t){ 2u, 2u, { 2u, 3u }, 0u };
        make_vf(&s, TY_VOID_I32_I32, 2u, NULL, 0, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                      12u, 2u, "BINOP count 2 rejected");
    }
}

/* ---- 3. Undefined/poison operands, malformed refs, cross-function/CFG ---- */

static void test_undefined_refs_cfg(void)
{
    /* UNDEF/POISON operands rejected for CAST TRUNC and AND. */
    {
        frec_t fc_undef[] = {
            { 1u, 1u, { TY_I32 }, 0u }, { 3u, 0u, { 0u }, 0u },
        };
        frec_t fc_poison[] = {
            { 1u, 1u, { TY_I32 }, 0u }, { 26u, 0u, { 0u }, 0u },
        };
        frec_t recs[2];
        recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        /* param id2; UNDEF/POISON const id3. */
        recs[0] = (frec_t){ 3u, 3u, { 3u, TY_I8, 0u }, 0u };
        spec403_t s;
        make_vf(&s, TY_VOID_I32, 1u, fc_undef, 2, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 3u, "TRUNC UNDEF source rejected");
        make_vf(&s, TY_VOID_I32, 1u, fc_poison, 2, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 3u, "TRUNC POISON source rejected");
        /* AND with UNDEF/POISON constant as either operand. */
        recs[0] = (frec_t){ 2u, 3u, { 2u, 3u, 10u }, 0u };
        make_vf(&s, TY_VOID_I32, 1u, fc_undef, 2, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 2u, "AND UNDEF operand rejected");
        make_vf(&s, TY_VOID_I32, 1u, fc_poison, 2, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 2u, "AND POISON operand rejected");
    }
    /* Relative reference 0 / out-of-range / forward for CAST/BINOP. */
    {
        frec_t recs[2];
        recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        spec403_t s;
        /* raw rel 0 CAST. */
        recs[0] = (frec_t){ 3u, 3u, { 0u, TY_I8, 0u }, 1u };
        make_vf(&s, TY_VOID_I32, 1u, NULL, 0, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 3u, "CAST rel 0 rejected");
        /* forward ref CAST to its own result id 3 (rel 1 from base4? at base
         * before result value_count=3 -> abs 2? use raw rel 1 gives abs2 param
         * valid; use rel 2 gives abs1 function-kind -> invalid). */
        recs[0] = (frec_t){ 3u, 3u, { 99u, TY_I8, 0u }, 1u };
        make_vf(&s, TY_VOID_I32, 1u, NULL, 0, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 3u, "CAST rel out of range rejected");
        frec_t fc[2] = {
            { 1u, 1u, { TY_I32 }, 0u },
            { 4u, 1u, { 24u }, 0u },
        };
        recs[0] = (frec_t){ 2u, 3u, { 0u, 4u, 8u }, 1u };
        make_vf(&s, TY_VOID_I32_I32, 2u, fc, 2, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 2u, "LSHR lhs rel 0 rejected");
        recs[0] = (frec_t){ 2u, 3u, { 2u, 99u, 8u }, 1u };
        make_vf(&s, TY_VOID_I32_I32, 2u, fc, 2, recs, 2);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, 2u, "LSHR rhs rel out of range rejected");
    }
    /* Non-dominating use: CAST in bb1, LSHR in bb2; bb0 branches to bb2
     * directly so bb1 does not dominate bb2. */
    {
        frec_t fc[] = {
            { 1u, 1u, { TY_I1 }, 0u }, { 4u, 1u, { 3u }, 0u }, /* i1 true */
            { 1u, 1u, { TY_I8 }, 0u }, { 4u, 1u, { 8u }, 0u }, /* i8 4 */
        };
        /* module_value_count=2 (f0=0,c0=1); param id2; fconst ids3,4;
         * CAST result id5; LSHR result id6. */
        frec_t recs[] = {
            { 11u, 3u, { 1u, 2u, 3u }, 0u }, /* CBR bb0->bb1/bb2 cond id3 */
            { 3u, 3u, { 2u, TY_I8, 0u }, 0u }, /* bb1 CAST param id2 -> id5 */
            { 11u, 1u, { 2u }, 0u },          /* bb1 BR bb2 */
            { 2u, 3u, { 5u, 4u, 8u }, 0u },   /* bb2 LSHR CAST id5, const4 */
            { 10u, 0u, { 0u }, 0u },
        };
        spec403_t s;
        make_vf(&s, TY_VOID_I32, 1u, fc, 4, recs, 5);
        s.body[0].blocks = 3u;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, UINT32_MAX, "non-dominating CAST->LSHR rejected");
    }
    /* Cross-function numbering isolation and cross-function reference. */
    {
        frec_t recs[] = {
            { 3u, 3u, { 3u, TY_I8, 0u }, 0u }, /* param id3 -> id4 */
            { 10u, 0u, { 0u }, 0u },
        };
        spec403_t s;
        memset(&s, 0, sizeof s);
        s.nfunc = 2;
        s.mconsts = g_mc_base; s.nmconsts = 2;
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs, 2, 1u);
        set_body(&s.body[1], TY_VOID_I32, 1u, NULL, 0, recs, 2, 1u);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "two functions CAST isolated");
        CHECK_EQ(mod->functions[0].insts[0].kind, NVMTL_AIR_SEM_INST_CAST);
        CHECK_EQ(mod->functions[1].insts[0].kind, NVMTL_AIR_SEM_INST_CAST);
        CHECK_EQ(mod->functions[0].insts[0].value_id,
                 mod->functions[1].insts[0].value_id);
        free(mod);
        /* Second function raw reference to function-kind module value f0
         * (values: f0=0, f1=1, const=2, param=3; base=4 -> rel4 -> abs0). */
        frec_t bad[] = {
            { 3u, 3u, { 4u, TY_I8, 0u }, 1u },
            { 10u, 0u, { 0u }, 0u },
        };
        set_body(&s.body[0], TY_VOID_I32, 1u, NULL, 0, recs, 2, 1u);
        set_body(&s.body[1], TY_VOID_I32, 1u, NULL, 0, bad, 2, 1u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 3u,
                      "cross-function function-kind ref rejected");
    }
}

/* ---- 4. Budgets, truncation, NOMEM, 512 KiB stack, ABI ---- */

static void make_cast_binop_one(spec403_t *s, frec_t *recs)
{
    static const frec_t fc[] = {
        { 1u, 1u, { TY_I8 }, 0u }, { 4u, 1u, { 8u }, 0u }, /* i8 4 */
    };
    memset(s, 0, sizeof *s);
    s->nfunc = 1;
    s->mconsts = g_mc_base; s->nmconsts = 2;
    /* param id2; const id3; CAST result id4; LSHR result id5. */
    recs[0] = (frec_t){ 3u, 3u, { 2u, TY_I8, 0u }, 0u };
    recs[1] = (frec_t){ 2u, 3u, { 4u, 3u, 8u }, 0u };
    recs[2] = (frec_t){ 10u, 0u, { 0u }, 0u };
    set_body(&s->body[0], TY_VOID_I32, 1u, fc, 2, recs, 3, 1u);
}

static void test_budgets_truncation(void)
{
    /* 16 instructions (CAST + 14 LSHR + AND) accepted; 17th rejected. */
    {
        frec_t fc[] = {
            { 1u, 1u, { TY_I8 }, 0u }, { 4u, 1u, { 8u }, 0u }, /* i8 4 */
        };
        frec_t recs[18];
        recs[0] = (frec_t){ 3u, 3u, { 2u, TY_I8, 0u }, 0u }; /* id4 */
        /* LSHR chain: result id5.. ; each new result used as lhs next. */
        recs[1] = (frec_t){ 2u, 3u, { 4u, 3u, 8u }, 0u };
        for (int i = 2; i < 15; i++)
            recs[i] = (frec_t){ 2u, 3u, { (uint64_t)(i + 3), 3u, 8u }, 0u };
        recs[15] = (frec_t){ 2u, 3u, { 18u, 3u, 10u }, 0u }; /* AND -> id19 */
        recs[16] = (frec_t){ 10u, 0u, { 0u }, 0u };
        spec403_t s;
        make_vf(&s, TY_VOID_I32, 1u, fc, 2, recs, 17);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "16-instruction CAST/LSHR/AND budget");
        CHECK_EQ(mod->functions[0].inst_count, 16u);
        free(mod);
        recs[16] = (frec_t){ 2u, 3u, { 19u, 3u, 10u }, 0u }; /* AND 17th */
        recs[17] = (frec_t){ 10u, 0u, { 0u }, 0u };
        make_vf(&s, TY_VOID_I32, 1u, fc, 2, recs, 18);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 12u, 2u,
                      "17th instruction rejected");
    }
    /* Truncation: every sampled prefix fails closed with zero publish. */
    {
        spec403_t s;
        frec_t recs[3];
        make_cast_binop_one(&s, recs);
        bw_t mw;
        build_fixture_403(&mw, &s);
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
            check_module_zero(tm, "item403 truncated prefix");
            free(tm);
        }
    }
    /* Layout/contract assertions (ABI unchanged; new numbering avoids 6..9). */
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
    CHECK_EQ(NVMTL_AIR_SEM_CAST_TRUNC, 0u);
    CHECK_EQ(NVMTL_AIR_SEM_CAST_ZEXT, 1u);
    CHECK_EQ(NVMTL_AIR_SEM_CAST_SEXT, 2u);
    CHECK_EQ(NVMTL_AIR_SEM_INST_LSHR, 10u);
    CHECK_EQ(NVMTL_AIR_SEM_INST_AND, 11u);
    CHECK(NVMTL_AIR_SEM_INST_LSHR != 8u && NVMTL_AIR_SEM_INST_AND != 8u);
    CHECK(NVMTL_AIR_SEM_INST_LSHR != 9u && NVMTL_AIR_SEM_INST_AND != 9u);
}

#ifndef ITEM403_SANITIZER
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
    spec403_t s;
    frec_t recs[3];
    make_cast_binop_one(&s, recs);
    bw_t w;
    build_fixture_403(&w, &s);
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
         mod->functions[0].insts[0].kind != NVMTL_AIR_SEM_INST_CAST ||
         mod->functions[0].insts[1].kind != NVMTL_AIR_SEM_INST_LSHR))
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

#ifdef ITEM403_ALLOC_HOOK
extern void *item403_test_calloc(size_t count, size_t size);
extern void item403_test_free(void *p);
static int g_alloc_calls;
static int g_free_calls;
static int g_live;
static int g_bad_args;
static int g_fail_on_call;
void *item403_test_calloc(size_t count, size_t size)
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
void item403_test_free(void *p)
{
    if (p) { g_free_calls++; g_live--; }
    free(p);
}
static void test_allocation_failures_403(void)
{
    spec403_t s;
    frec_t recs[3];
    make_cast_binop_one(&s, recs);
    bw_t w;
    build_fixture_403(&w, &s);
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
        check_module_zero(&mod, "item403 NOMEM no partial publish");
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
    test_positive_cast_binop();
    test_reject_types_widths_opcodes_flags();
    test_undefined_refs_cfg();
    test_budgets_truncation();
#ifndef ITEM403_SANITIZER
    test_stack_512k();
#endif
#ifdef ITEM403_ALLOC_HOOK
    test_allocation_failures_403();
#endif
    if (g_failures) {
        fprintf(stderr, "test_item403_air_cast_binop_subset: %d failures\n",
                g_failures);
        return 1;
    }
#ifdef ITEM403_ALLOC_HOOK
    printf("item403 alloc hook: OK (%d checks)\n", g_checks);
#else
    printf("test_item403_air_cast_binop_subset: OK (%d checks normal)\n",
           g_checks);
#endif
    return 0;
}

