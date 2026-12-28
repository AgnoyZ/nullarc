/*
 * NullArc - Item 401 bounded STORE-subset assessment over the Item 398
 * decoder baseline. No new STORE acceptance is implemented: all GLOBALVAR
 * (addrspace(2) read-only) writes and alias writes stay rejected regardless
 * of the is_constant mutable flag, and non-global pointer writes cannot be
 * proven writable with bounds/lifetime under the existing semantic model.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hand-authored LLVM bitstream fixtures (no LLVM code or tools). Positive
 * cases cover existing legal accesses (addrspace(2) global LOAD, BUFFER_OPS
 * addrspace(1) buffer STORE including volatile and a 3-block dominating CFG).
 * Negative cases cover record-44 STORE encodings: constant address space and
 * mutable-flag globals, alias declarations, wrong type, missing pointer type,
 * unaligned/malformed alignment, unaligned still refused, out-of-range and
 * zero relative operands, unknown/non-pointer/function pointer sources,
 * cross-function references, non-dominating operands, volatile/atomic record
 * shapes, truncation, NOMEM, 512 KiB thread stack and resource sizes.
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
#define TY_TYPE_COUNT  25u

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
} body401_t;

#define MAX_GLOBAL_SPECS 8
#define MAX_FUNC_SPECS   3
typedef struct {
    int nglob;
    gspec_t g[MAX_GLOBAL_SPECS];
    int nfunc;
    body401_t body[MAX_FUNC_SPECS];
    const frec_t *mconsts;
    int nmconsts;
} spec401_t;

static int count_const_values(const frec_t *r, int n)
{
    int c = 0;
    for (int i = 0; i < n; i++) if (r[i].code != 1u) c++;
    return c;
}

/* Module constants always begin with MC_BASE; ordinal counts only the
 * value-producing (non-SETTYPE) records, so the first constant has value id
 * nglob + nfunc. */
static uint32_t cvid_of(const spec401_t *s, int rec_index)
{
    int ord = 0;
    for (int i = 0; i < rec_index; i++)
        if (s->mconsts[i].code != 1u) ord++;
    return (uint32_t)(s->nglob + s->nfunc + ord);
}

static void emit_type_block_401(bw_t *w)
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
    bw_end_block(w, b);
}

static void emit_metadata_block_401(bw_t *w, uint64_t mconst_vid,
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

static void emit_function_record_401(bw_t *w, uint64_t name_off,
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

static void emit_strtab_block_401(bw_t *w, const char *blob)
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

static uint64_t __attribute__((unused)) enc_signed_401(int64_t v)
{
    return (v >= 0) ? ((uint64_t)v << 1) : (((uint64_t)(-v) << 1) | 1u);
}

static uint64_t rel401(uint32_t cur_vc, uint64_t abs_id)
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

static void emit_body_record_401(bw_t *w, uint32_t *cur_vc, const frec_t *r)
{
    uint64_t ops[8];
    const uint32_t n = r->nops;
    memcpy(ops, r->ops, sizeof ops);
    if (!r->raw) {
        switch (r->code) {
        case 20u: /* LOAD [ptr, type, align, volatile] */
            ops[0] = rel401(*cur_vc, r->ops[0]);
            bw_rec(w, 2u, r->code, ops, n);
            (*cur_vc)++;
            return;
        case 44u: /* STORE [ptr, val, align, volatile] */
            ops[0] = rel401(*cur_vc, r->ops[0]);
            ops[1] = rel401(*cur_vc, r->ops[1]);
            break;
        case 10u: /* RET [val?] */
            if (n == 1u) ops[0] = rel401(*cur_vc, r->ops[0]);
            break;
        case 11u: /* BR [target] or CBR [t, f, cond] */
            if (n == 3u) ops[2] = rel401(*cur_vc, r->ops[2]);
            break;
        default:
            break;
        }
    }
    bw_rec(w, 2u, r->code, ops, n);
}

static void emit_body_block_401(bw_t *w, const spec401_t *s,
                                const body401_t *bs)
{
    blk_t fb = bw_begin_block(w, 2u, 12u, 2u);
    { uint64_t nb[1] = { bs->blocks }; bw_rec(w, 2u, 1u, nb, 1u); }
    const int mcount = count_const_values(s->mconsts, s->nmconsts);
    uint32_t cur_vc = (uint32_t)(s->nglob + s->nfunc + mcount + 1);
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
        emit_body_record_401(w, &cur_vc, &bs->recs[i]);
    bw_end_block(w, fb);
}

static const frec_t g_default_mc[] = { MC_BASE };

static void build_fixture_401(bw_t *w, const spec401_t *s)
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
    emit_type_block_401(w);
    for (int i = 0; i < s->nglob; i++)
        emit_global_record(w, &s->g[i], goffs[i], glens[i]);
    for (int i = 0; i < s->nfunc; i++)
        emit_function_record_401(w, foffs[i], flens[i],
                                 s->body[i].type_id ? s->body[i].type_id
                                                    : TY_VOID_I32);
    {
        blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
        for (int i = 0; i < nmc; i++)
            bw_rec(w, 2u, mc[i].code, mc[i].ops, mc[i].nops);
        bw_end_block(w, cb);
    }
    emit_metadata_block_401(w, (uint64_t)(s->nglob + s->nfunc),
                            (uint64_t)s->nglob);
    for (int i = 0; i < s->nfunc; i++)
        emit_body_block_401(w, s, &s->body[i]);
    bw_end_block(w, mod);
    emit_strtab_block_401(w, blob);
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

static void expect_ok_s(const spec401_t *s, uint32_t flags,
                        nvmtl_air_sem_module_t *mod, const char *label)
{
    bw_t w;
    build_fixture_401(&w, s);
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

static void expect_fail_s(const spec401_t *s, uint32_t flags, int want_status,
                          uint32_t want_block, uint32_t want_record,
                          const char *label)
{
    bw_t w;
    build_fixture_401(&w, s);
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

static void __attribute__((unused)) expect_reject_any(const spec401_t *s, uint32_t flags,
                              const char *label)
{
    bw_t w;
    build_fixture_401(&w, s);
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

static void __attribute__((unused)) emit_text_checked(const nvmtl_air_sem_module_t *mod, char *text,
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

/* ---- 1. Positive: const/mutable initialized reads, types, text, precision ---- */

static void make_one_load(spec401_t *s, uint32_t gtype, uint32_t gaddr,
                          uint32_t gconst, uint32_t ltype, uint32_t align_code,
                          uint32_t volatile_flag)
{
    static const frec_t mc_i8_null[] = { MC_BASE, { 1u, 1u, { TY_I8 }, 0u }, { 2u, 0u, { 0u }, 0u } };
    static const frec_t mc_i16_null[] = { MC_BASE, { 1u, 1u, { TY_I16 }, 0u }, { 2u, 0u, { 0u }, 0u } };
    static const frec_t mc_i32_null[] = { MC_BASE, { 1u, 1u, { TY_I32 }, 0u }, { 2u, 0u, { 0u }, 0u } };
    static const frec_t mc_i64_null[] = { MC_BASE, { 1u, 1u, { TY_I64 }, 0u }, { 2u, 0u, { 0u }, 0u } };
    static const frec_t mc_f32_null[] = { MC_BASE, { 1u, 1u, { TY_F32 }, 0u }, { 2u, 0u, { 0u }, 0u } };
    static const frec_t mc_vec_null[] = { MC_BASE, { 1u, 1u, { TY_VEC4I32 }, 0u }, { 2u, 0u, { 0u }, 0u } };
    static const frec_t mc_i16b_null[] = { MC_BASE, { 1u, 1u, { TY_I16B }, 0u }, { 2u, 0u, { 0u }, 0u } };
    static const frec_t mc_half_null[] = { MC_BASE, { 1u, 1u, { TY_HALF }, 0u }, { 2u, 0u, { 0u }, 0u } };
    static const frec_t mc_i32_only[] = { MC_BASE };
    memset(s, 0, sizeof *s);
    s->nglob = 1;
    s->nfunc = 1;
    s->g[0].type_id = gtype;
    s->g[0].addrspace = gaddr;
    s->g[0].is_constant = gconst;
    s->g[0].has_init = 1;
    s->g[0].share_name_with = -1;
    switch (gtype) {
    case TY_I8: s->mconsts = mc_i8_null; s->nmconsts = 4; break;
    case TY_I16: s->mconsts = mc_i16_null; s->nmconsts = 4; break;
    case TY_I32: s->mconsts = mc_i32_null; s->nmconsts = 4; break;
    case TY_I64: s->mconsts = mc_i64_null; s->nmconsts = 4; break;
    case TY_F32: s->mconsts = mc_f32_null; s->nmconsts = 4; break;
    case TY_VEC4I32: s->mconsts = mc_vec_null; s->nmconsts = 4; break;
    case TY_I16B: s->mconsts = mc_i16b_null; s->nmconsts = 4; break;
    case TY_HALF: s->mconsts = mc_half_null; s->nmconsts = 4; break;
    default: s->mconsts = mc_i32_only; s->nmconsts = 2; break;
    }
    /* Exact-type initializer constant (ordinal 1, record index 3). */
    if (gtype <= TY_PTR_I8_A1 && s->nmconsts == 4)
        s->g[0].init_vid = cvid_of(s, 3);
    else
        s->g[0].init_vid = cvid_of(s, 1); /* i32 NULL; for mismatch tests */
    body401_t *b = &s->body[0];
    b->type_id = TY_VOID_I32;
    b->blocks = 1u;
    static const frec_t recs[] = {
        { 20u, 4u, { 0u, 0u, 0u, 0u }, 0u },
        { 10u, 0u, { 0u }, 0u },
    };
    static frec_t dyn[2];
    dyn[0] = (frec_t){ 20u, 4u, { 0u, ltype, align_code, volatile_flag }, 0u };
    dyn[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
    b->recs = dyn;
    b->nrecs = 2;
    (void)recs;
}


/* ---- Item 401 custom BUFFER_OPS fixture (single-block legal STORE) ---- */
static int bmd_idx;

static int bmd_str(bw_t *w, const char *s)
{
    int i = bmd_idx++;
    bw_rec_chars(w, 2u, 1u, s);
    return i;
}

static int bmd_val(bw_t *w, uint32_t ty, uint32_t vid)
{
    int i = bmd_idx++;
    uint64_t o[2] = { ty, vid };
    bw_rec(w, 2u, 2u, o, 2u);
    return i;
}

static int bmd_node(bw_t *w, const int *ops, int n)
{
    int i = bmd_idx++;
    uint64_t o[16];
    for (int j = 0; j < n; j++)
        o[j] = ops[j] < 0 ? 0u : (uint64_t)ops[j] + 1u;
    bw_rec(w, 2u, 3u, o, (uint32_t)n);
    return i;
}

/* Modes:
 * 0 legal BUFFER_OPS STORE i32 const1 -> ptr as1 arg0, align 4
 * 1 legal volatile BUFFER_OPS STORE, align 4, volatile=1
 * 2 BUFFER_OPS STORE with metadata access air.read (read-only buffer)
 */
static void build_buffer_fixture_401(bw_t *w, int mode)
{
    bw_init(w);
    bw_raw_magic(w);
    blk_t mod = bw_begin_block(w, 2u, 8u, 2u);
    { uint64_t v[1] = { 2u }; bw_rec(w, 2u, 1u, v, 1u); }
    bw_rec_chars(w, 2u, 2u, "air64-apple-macosx15.0.0");
    /* Types: 0 void, 1 opaque ptr as1, 2 i32, 3 void(ptr as1, i32). */
    {
        blk_t tb = bw_begin_block(w, 2u, 17u, 2u);
        { uint64_t o[1] = { 4u }; bw_rec(w, 2u, 1u, o, 1u); }
        bw_rec(w, 2u, 2u, NULL, 0u);
        { uint64_t o[1] = { 1u }; bw_rec(w, 2u, 25u, o, 1u); }
        { uint64_t o[1] = { 32u }; bw_rec(w, 2u, 7u, o, 1u); }
        { uint64_t o[4] = { 0u, 0u, 1u, 2u }; bw_rec(w, 2u, 21u, o, 4u); }
        bw_end_block(w, tb);
    }
    /* Function record: type 3, name "f0" at strtab offset 0 len 2. */
    {
        uint64_t o[19];
        memset(o, 0, sizeof o);
        o[0] = 0u; o[1] = 2u; o[2] = 3u;
        bw_rec(w, 2u, 8u, o, 19u);
    }
    /* Module constants: i32 0 (id1), i32 1 (id2), i32 4 (id3). */
    {
        blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
        { uint64_t o[1] = { 2u }; bw_rec(w, 2u, 1u, o, 1u); }
        { uint64_t o[1] = { 0u }; bw_rec(w, 2u, 4u, o, 1u); }
        { uint64_t o[1] = { 2u }; bw_rec(w, 2u, 4u, o, 1u); }
        { uint64_t o[1] = { 8u }; bw_rec(w, 2u, 4u, o, 1u); }
        bw_end_block(w, cb);
    }
    /* Metadata: valid air.kernel with buffer arg0 + thread_position arg1. */
    {
        bmd_idx = 0;
        blk_t mb = bw_begin_block(w, 2u, 15u, 2u);
        int m_idx = bmd_val(w, 2u, 1u);
        int m_buf = bmd_str(w, "air.buffer");
        int m_lk = bmd_str(w, "air.location_index");
        int m_loc = bmd_val(w, 2u, 1u);
        int m_cnt = bmd_val(w, 2u, 2u);
        int m_acc = bmd_str(w, mode == 2 ? "air.read" : "air.read_write");
        int m_ask = bmd_str(w, "air.address_space");
        int m_as = bmd_val(w, 2u, 2u);
        int m_szk = bmd_str(w, "air.arg_type_size");
        int m_sz = bmd_val(w, 2u, 3u);
        int m_alk = bmd_str(w, "air.arg_type_align_size");
        int m_al = bmd_val(w, 2u, 3u);
        int m_tk = bmd_str(w, "air.arg_type_name");
        int m_tv = bmd_str(w, "uint");
        int m_ak = bmd_str(w, "air.arg_name");
        int m_an = bmd_str(w, "buf");
        int bref[16] = { m_idx, m_buf, m_lk, m_loc, m_cnt, m_acc, m_ask,
                         m_as, m_szk, m_sz, m_alk, m_al, m_tk, m_tv, m_ak,
                         m_an };
        int bnode = bmd_node(w, bref, 16);
        int t_idx = bmd_val(w, 2u, 2u);
        int t_key = bmd_str(w, "air.thread_position_in_grid");
        int t_tk = bmd_str(w, "air.arg_type_name");
        int t_tv = bmd_str(w, "uint");
        int t_ak = bmd_str(w, "air.arg_name");
        int t_an = bmd_str(w, "tid");
        int tref[6] = { t_idx, t_key, t_tk, t_tv, t_ak, t_an };
        int tnode = bmd_node(w, tref, 6);
        int iref[2] = { bnode, tnode };
        int inputs = bmd_node(w, iref, 2);
        int outputs = bmd_node(w, NULL, 0);
        int fnv = bmd_val(w, 1u, 0u);
        int eref[3] = { fnv, outputs, inputs };
        int entry = bmd_node(w, eref, 3);
        bw_rec_chars(w, 2u, 4u, "air.kernel");
        { uint64_t o[1] = { (uint64_t)entry }; bw_rec(w, 2u, 10u, o, 1u); }
        bw_end_block(w, mb);
    }
    /* Function body. Module vc = 1 fn + 3 consts = 4; params id4, id5;
     * cur_vc = 6. */
    {
        blk_t fb = bw_begin_block(w, 2u, 12u, 2u);
        { uint64_t o[1] = { 1u }; bw_rec(w, 2u, 1u, o, 1u); }
        { uint64_t al = mode == 4 ? 32u : 3u;
          uint64_t vo = mode == 1 ? 1u : (mode == 5 ? 2u : 0u);
          uint64_t o[4] = { 2u, 4u, al, vo };
          bw_rec(w, 2u, 44u, o, 4u); }
        bw_rec(w, 2u, 10u, NULL, 0u);
        bw_end_block(w, fb);
    }
    bw_end_block(w, mod);
    emit_strtab_block_401(w, "f0");
}

static void expect_buffer_fail(const bw_t *w, uint32_t flags, int want_status,
                               const char *label)
{
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    if (!mod) { g_failures++; return; }
    memset(mod, 0xA5, sizeof *mod);
    const int rc = nvmtl_air_decode_semantic_ex(w->buf, w->bit / 8u, flags,
                                                &info, mod, &err);
    g_checks++;
    if (rc != want_status) {
        fprintf(stderr, "FAIL %s: rc=%d (%s) expected %d (%s); block=%u record=%u bit=%zu\n",
                label, rc, nvmtl_air_decode_status_str(rc), want_status,
                nvmtl_air_decode_status_str(want_status), err.block_id,
                err.record_code, err.bit_offset);
        g_failures++;
    }
    check_module_zero(mod, label);
    free(mod);
}

static const uint32_t BUF = NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS;

static void test_existing_legal_and_buffer_store(void)
{
    /* Existing legal FLOAT_VECTOR global LOAD. */
    {
        spec401_t s;
        make_one_load(&s, TY_I8, 2u, 1u, TY_I8, 0u, 0u);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "existing legal global LOAD");
        CHECK_EQ(mod->functions[0].insts[0].kind, NVMTL_AIR_SEM_INST_LOAD);
        CHECK_EQ(mod->functions[0].insts[0].addrspace, 2u);
        free(mod);
    }
    /* Existing legal BUFFER_OPS addrspace(1) STORE to buffer pointer arg. */
    bw_t w;
    build_buffer_fixture_401(&w, 0);
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
    if (!mod) { g_failures++; return; }
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    int rc = nvmtl_air_decode_semantic_ex(w.buf, w.bit / 8u, BUF, &info, mod, &err);
    CHECK_EQ(rc, NVMTL_AIR_DECODE_OK);
    if (rc == NVMTL_AIR_DECODE_OK) {
        const nvmtl_air_sem_function_t *fn = &mod->functions[0];
        CHECK_EQ(fn->inst_count, 1u);
        CHECK_EQ(fn->insts[0].kind, NVMTL_AIR_SEM_INST_STORE);
        CHECK_EQ(fn->insts[0].addrspace, 1u);
        CHECK_EQ(fn->insts[0].align, 4u);
        CHECK_EQ(fn->insts[0].flags, 0u);
        CHECK_EQ(fn->insts[0].operands[0].kind, NVMTL_AIR_SEM_VALUE_CONSTANT);
        CHECK_EQ(fn->insts[0].operands[1].kind, NVMTL_AIR_SEM_VALUE_ARGUMENT);
        CHECK_EQ(fn->insts[0].operands[1].index, 0u);
        CHECK_EQ(fn->arg_info_count, 2u);
        CHECK_EQ(fn->arg_info[0].kind, NVMTL_AIR_SEM_ARG_KIND_BUFFER);
        CHECK_EQ(fn->arg_info[0].access, NVMTL_AIR_SEM_ACCESS_READ_WRITE);
        CHECK_EQ(fn->arg_info[1].kind, NVMTL_AIR_SEM_ARG_KIND_THREAD_POS_GRID);
        char text[NVMTL_AIR_SEM_MAX_TEXT];
        size_t len = 0;
        nvmtl_air_decode_error_t terr;
        CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &len, &terr),
                 NVMTL_AIR_DECODE_OK);
        CHECK_HAS(text, "store i32 1, ptr addrspace(1) %0, align 4\n");
    }
    free(mod);
    /* Existing legal volatile BUFFER_OPS STORE. */
    build_buffer_fixture_401(&w, 1);
    mod = (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
    if (!mod) { g_failures++; return; }
    rc = nvmtl_air_decode_semantic_ex(w.buf, w.bit / 8u, BUF, &info, mod, &err);
    CHECK_EQ(rc, NVMTL_AIR_DECODE_OK);
    if (rc == NVMTL_AIR_DECODE_OK) {
        const nvmtl_air_sem_function_t *fn = &mod->functions[0];
        CHECK_EQ(fn->insts[0].flags, NVMTL_AIR_SEM_INST_FLAG_VOLATILE);
        char text[NVMTL_AIR_SEM_MAX_TEXT];
        size_t len = 0;
        nvmtl_air_decode_error_t terr;
        CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &len, &terr),
                 NVMTL_AIR_DECODE_OK);
        CHECK_HAS(text, "store volatile i32 1, ptr addrspace(1) %0, align 4\n");
    }
    free(mod);
    /* FLOAT_VECTOR alone never enables buffer-pointer STORE (existing gate). */
    build_buffer_fixture_401(&w, 0);
    expect_buffer_fail(&w, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                       "FV-only buffer STORE rejected");
    expect_buffer_fail(&w, NVMTL_AIR_SEMANTIC_FLAG_NONE,
                       NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                       "NONE buffer STORE rejected");
    /* Metadata access air.read rejects STORE during buffer meta validation. */
    build_buffer_fixture_401(&w, 2);
    expect_buffer_fail(&w, BUF, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                       "read-only buffer metadata STORE rejected");
    build_buffer_fixture_401(&w, 4);
    expect_buffer_fail(&w, BUF, NVMTL_AIR_DECODE_ERR_MALFORMED,
                       "BUFFER_OPS STORE align code 32 malformed");
    build_buffer_fixture_401(&w, 5);
    expect_buffer_fail(&w, BUF, NVMTL_AIR_DECODE_ERR_MALFORMED,
                       "BUFFER_OPS STORE volatile 2 malformed");
}

static void make_one_store_global(spec401_t *s, uint32_t gtype,
                                  uint32_t gconst, uint32_t gaddr,
                                  int has_init, int init_undef,
                                  const char *gname, int share_name,
                                  uint32_t align_code, uint32_t volatile_flag)
{
    static const frec_t mc_i8_null[] = { MC_BASE, { 1u, 1u, { TY_I8 }, 0u }, { 2u, 0u, { 0u }, 0u } };
    static const frec_t mc_i8_undef[] = { MC_BASE, { 1u, 1u, { TY_I8 }, 0u }, { 3u, 0u, { 0u }, 0u } };
    static const frec_t mc_i16_null[] = { MC_BASE, { 1u, 1u, { TY_I16 }, 0u }, { 2u, 0u, { 0u }, 0u } };
    static const frec_t mc_i32_null[] = { MC_BASE, { 1u, 1u, { TY_I32 }, 0u }, { 2u, 0u, { 0u }, 0u } };
    static const frec_t mc_i32_undef[] = { MC_BASE, { 1u, 1u, { TY_I32 }, 0u }, { 3u, 0u, { 0u }, 0u } };
    static const frec_t mc_i64_null[] = { MC_BASE, { 1u, 1u, { TY_I64 }, 0u }, { 2u, 0u, { 0u }, 0u } };
    static const frec_t mc_f32_null[] = { MC_BASE, { 1u, 1u, { TY_F32 }, 0u }, { 2u, 0u, { 0u }, 0u } };
    static const frec_t mc_vec_null[] = { MC_BASE, { 1u, 1u, { TY_VEC4I32 }, 0u }, { 2u, 0u, { 0u }, 0u } };
    static const frec_t mc_i16b_null[] = { MC_BASE, { 1u, 1u, { TY_I16B }, 0u }, { 2u, 0u, { 0u }, 0u } };
    static const frec_t mc_half_null[] = { MC_BASE, { 1u, 1u, { TY_HALF }, 0u }, { 2u, 0u, { 0u }, 0u } };
    memset(s, 0, sizeof *s);
    s->nglob = 1;
    s->nfunc = 1;
    s->g[0].type_id = gtype;
    s->g[0].addrspace = gaddr;
    s->g[0].is_constant = gconst;
    s->g[0].has_init = has_init;
    s->g[0].name = gname;
    s->g[0].share_name_with = share_name;
    switch (gtype) {
    case TY_I8: s->mconsts = init_undef ? mc_i8_undef : mc_i8_null; s->nmconsts = 4; break;
    case TY_I16: s->mconsts = mc_i16_null; s->nmconsts = 4; break;
    case TY_I32: s->mconsts = init_undef ? mc_i32_undef : mc_i32_null; s->nmconsts = 4; break;
    case TY_I64: s->mconsts = mc_i64_null; s->nmconsts = 4; break;
    case TY_F32: s->mconsts = mc_f32_null; s->nmconsts = 4; break;
    case TY_VEC4I32: s->mconsts = mc_vec_null; s->nmconsts = 4; break;
    case TY_I16B: s->mconsts = mc_i16b_null; s->nmconsts = 4; break;
    case TY_HALF: s->mconsts = mc_half_null; s->nmconsts = 4; break;
    default: s->mconsts = mc_i32_null; s->nmconsts = 4; break;
    }
    if (has_init) s->g[0].init_vid = cvid_of(s, 3);
    body401_t *b = &s->body[0];
    b->type_id = TY_VOID_I32;
    b->blocks = 1u;
    static frec_t recs[3];
    /* module vc = g0=0, f0=1, int0=2, type-null/undef=3 => 4; param id4;
     * cur_vc=5; STORE ptr g0 abs0 -> rel 5; val constant/load abs3 -> rel2. */
    recs[0] = (frec_t){ 44u, 4u, { 0u, 3u, align_code, volatile_flag }, 0u };
    recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
    b->recs = recs;
    b->nrecs = 2;
}

static void test_global_and_alias_store_rejections(void)
{
    spec401_t s;
    /* mutable (is_constant=0) globals in addrspace(2) of supported types. */
    make_one_store_global(&s, TY_I8, 0u, 2u, 1, 0, "m8", -1, 3u, 0u);
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                  "mutable i8 addrspace2 global STORE rejected");
    make_one_store_global(&s, TY_I32, 0u, 2u, 1, 0, "m32", -1, 3u, 0u);
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                  "mutable i32 addrspace2 global STORE rejected");
    make_one_store_global(&s, TY_I32, 0u, 2u, 1, 1, "m32u", -1, 3u, 0u);
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                  "mutable UNDEF-initialized global STORE rejected");
    make_one_store_global(&s, TY_I8, 0u, 2u, 0, 0, "m8u", -1, 3u, 0u);
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                  "mutable uninitialized global STORE rejected");
    /* constant (is_constant=1) globals in addrspace(2). */
    make_one_store_global(&s, TY_I32, 1u, 2u, 1, 0, "c32", -1, 3u, 0u);
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                  "constant addrspace2 global STORE rejected");
    /* unaligned (align code 1/2) and volatile global STORE still rejected. */
    make_one_store_global(&s, TY_I8, 0u, 2u, 1, 0, "u1", -1, 1u, 0u);
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                  "align 1 global STORE rejected");
    make_one_store_global(&s, TY_I16, 0u, 2u, 1, 0, "u2", -1, 2u, 0u);
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                  "align 2 global STORE rejected");
    make_one_store_global(&s, TY_I32, 0u, 2u, 1, 0, "v", -1, 3u, 1u);
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                  "volatile global STORE rejected");
    /* Alias declaration (shared name span) STORE rejected via both aliases. */
    {
        static const frec_t mc[] = {
            MC_BASE, { 1u, 1u, { TY_I8 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        memset(&s, 0, sizeof s);
        s.nglob = 2;
        s.g[0] = (gspec_t){ TY_I8, 2u, 0u, 1, 0u, "dup", -1 };
        s.g[1] = (gspec_t){ TY_I8, 2u, 0u, 1, 0u, NULL, 0 };
        s.mconsts = mc; s.nmconsts = 4;
        s.nfunc = 1;
        s.g[0].init_vid = cvid_of(&s, 3);
        s.g[1].init_vid = cvid_of(&s, 3);
        static frec_t recs[2];
        /* module vc = 2 globals + f0 + 2 consts =5; param id5; cur=6;
         * STORE ptr g1 abs1 rel5, val const abs4 rel2. */
        recs[0] = (frec_t){ 44u, 4u, { 1u, 4u, 0u, 0u }, 0u };
        recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        s.body[0] = (body401_t){ TY_VOID_I32, 1u, 0, NULL, 0, recs, 2 };
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                      "alias span STORE to g1 rejected");
        recs[0].ops[0] = 0u;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                      "alias span STORE to g0 rejected");
    }
    /* Wrong storage/value types and missing pointer type. */
    {
        /* value constant type i32 -> global i8: use i8 global with i32 val. */
        static const frec_t mc[] = {
            MC_BASE,
            { 1u, 1u, { TY_I32 }, 0u },
            { 4u, 1u, { 12u }, 0u }, /* i32 6 */
            { 1u, 1u, { TY_I8 }, 0u },
            { 2u, 0u, { 0u }, 0u },
        };
        memset(&s, 0, sizeof s);
        s.nglob = 1;
        s.g[0] = (gspec_t){ TY_I8, 2u, 0u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = 6;
        s.nfunc = 1;
        s.g[0].init_vid = cvid_of(&s, 5);
        static frec_t recs[2];
        /* module vc = g0 + f0 + int0 + i32(6) + i8null =5; param id5; cur6;
         * STORE ptr g0 rel6, val i32 6 abs3 rel3. */
        recs[0] = (frec_t){ 44u, 4u, { 0u, 3u, 0u, 0u }, 0u };
        recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        s.body[0] = (body401_t){ TY_VOID_I32, 1u, 0, NULL, 0, recs, 2 };
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                      "STORE i32 value to i8 global rejected");
    }
    make_one_store_global(&s, TY_HALF, 0u, 2u, 1, 0, "h", -1, 0u, 0u);
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 12u, 44u,
                  "HALF global STORE unsupported");
    make_one_store_global(&s, TY_I16B, 0u, 2u, 1, 0, "np", -1, 0u, 0u);
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                  "global without pointer type STORE rejected");
    /* Global STORE rejection precedes align/volatile validation; malformed
     * align/volatile encoding is exercised on the BUFFER_OPS STORE path. */
    make_one_store_global(&s, TY_I32, 0u, 2u, 1, 0, "a32", -1, 32u, 0u);
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                  "global STORE remains refused before align decode");
    make_one_store_global(&s, TY_I32, 0u, 2u, 1, 0, "n3", -1, 3u, 0u);
    ((frec_t *)s.body[0].recs)[0].nops = 3u;
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_MALFORMED, 12u, 44u,
                  "STORE operand count 3 malformed");
    make_one_store_global(&s, TY_I32, 0u, 2u, 1, 0, "n5", -1, 3u, 0u);
    ((frec_t *)s.body[0].recs)[0].nops = 5u;
    ((frec_t *)s.body[0].recs)[0].ops[4] = 6u;
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_MALFORMED, 12u, 44u,
                  "STORE operand count 5 malformed");
}

static void test_unknown_pointer_refs_and_bounds(void)
{
    spec401_t s;
    /* rel 0 for pointer operand (raw literal relative encoding, cur_vc=5:
     * valid ptr rel=5, valid val rel=2). */
    make_one_store_global(&s, TY_I32, 0u, 2u, 1, 0, "r0", -1, 3u, 0u);
    ((frec_t *)s.body[0].recs)[0].raw = 1u;
    ((frec_t *)s.body[0].recs)[0].ops[0] = 0u;
    ((frec_t *)s.body[0].recs)[0].ops[1] = 2u;
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                  "STORE ptr rel 0 rejected");
    /* pointer relative reference out of range. */
    make_one_store_global(&s, TY_I32, 0u, 2u, 1, 0, "rb", -1, 3u, 0u);
    ((frec_t *)s.body[0].recs)[0].raw = 1u;
    ((frec_t *)s.body[0].recs)[0].ops[0] = 999u;
    ((frec_t *)s.body[0].recs)[0].ops[1] = 2u;
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                  "STORE ptr rel out of range rejected");
    /* value relative reference 0 / out of range. */
    make_one_store_global(&s, TY_I32, 0u, 2u, 1, 0, "v0", -1, 3u, 0u);
    ((frec_t *)s.body[0].recs)[0].raw = 1u;
    ((frec_t *)s.body[0].recs)[0].ops[0] = 5u;
    ((frec_t *)s.body[0].recs)[0].ops[1] = 0u;
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                  "STORE val rel 0 rejected");
    make_one_store_global(&s, TY_I32, 0u, 2u, 1, 0, "vb", -1, 3u, 0u);
    ((frec_t *)s.body[0].recs)[0].raw = 1u;
    ((frec_t *)s.body[0].recs)[0].ops[0] = 5u;
    ((frec_t *)s.body[0].recs)[0].ops[1] = 999u;
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                  "STORE val rel out of range rejected");
    /* unknown pointer: pointer operand resolves to a constant under FV-only. */
    {
        static const frec_t mc[] = {
            MC_BASE, { 1u, 1u, { TY_I32 }, 0u }, { 4u, 1u, { 2u }, 0u },
        };
        memset(&s, 0, sizeof s);
        s.nglob = 1;
        s.g[0] = (gspec_t){ TY_I32, 2u, 0u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = 4;
        s.nfunc = 1;
        s.g[0].init_vid = cvid_of(&s, 1);
        static frec_t recs[2];
        /* module vc = g0 + f0 + int0 + i32(1) =4; param id4; cur5;
         * ptr constant abs3 (rel2), val constant abs3 (rel2). */
        recs[0] = (frec_t){ 44u, 4u, { 2u, 2u, 3u, 0u }, 1u };
        recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        s.body[0] = (body401_t){ TY_VOID_I32, 1u, 0, NULL, 0, recs, 2 };
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                      12u, 44u, "STORE to constant pointer rejected FV-only");
    }
    /* function-kind pointer operand rejected (module fn value id 1). */
    {
        static const frec_t mc[] = { MC_BASE };
        memset(&s, 0, sizeof s);
        s.nglob = 1;
        s.g[0] = (gspec_t){ TY_I32, 2u, 0u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = 2;
        s.nfunc = 1;
        s.g[0].init_vid = cvid_of(&s, 1);
        static frec_t recs[2];
        /* module vc = g0 + f0 + int0 =3; param id3; cur4;
         * raw rel: ptr fn value abs1 rel3, val int0 abs2 rel2. */
        recs[0] = (frec_t){ 44u, 4u, { 3u, 2u, 3u, 0u }, 1u };
        recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        s.body[0] = (body401_t){ TY_VOID_I32, 1u, 0, NULL, 0, recs, 2 };
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                      "STORE to function-kind pointer rejected");
    }
    /* atomic STORE record (record 45 computed by clang 21) rejected. */
    make_one_store_global(&s, TY_I32, 0u, 2u, 1, 0, "at", -1, 3u, 0u);
    ((frec_t *)s.body[0].recs)[0].code = 45u;
    ((frec_t *)s.body[0].recs)[0].nops = 6u;
    ((frec_t *)s.body[0].recs)[0].ops[4] = 6u;
    ((frec_t *)s.body[0].recs)[0].ops[5] = 1u;
    expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 12u, 45u,
                  "atomic STORE record 45 rejected");
}

static void test_cross_function_and_non_dominating(void)
{
    /* Cross-function: function 0 is a valid single RET; function 1's STORE
     * references function 0's module value (kind FUNCTION) as pointer. */
    {
        static const frec_t mc[] = { MC_BASE };
        spec401_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1;
        s.g[0] = (gspec_t){ TY_I32, 2u, 0u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = 2;
        s.nfunc = 2;
        s.g[0].init_vid = cvid_of(&s, 1);
        static const frec_t f0ret[] = { { 10u, 0u, { 0u }, 0u } };
        static frec_t f1ret[1];
        f1ret[0] = (frec_t){ 10u, 0u, { 0u }, 0u };
        s.body[0] = (body401_t){ TY_VOID_I32, 1u, 0, NULL, 0, f0ret, 1 };
        s.body[1] = (body401_t){ TY_VOID_I32, 1u, 0, NULL, 0, f1ret, 1 };
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "two-function RET-only control");
        CHECK_EQ(mod->func_count, 2u);
        free(mod);
        /* fn1 raw rel points at module function value id 1 (kind FUNCTION):
         * module vc = g0(0)+f0(1)+f1(2)+int0(3)=4; param id4; cur5;
         * rel=cur-1=4; val int0 abs3 rel=2. */
        static frec_t f1recs[2];
        f1recs[0] = (frec_t){ 44u, 4u, { 4u, 2u, 3u, 0u }, 1u };
        f1recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        s.body[1] = (body401_t){ TY_VOID_I32, 1u, 0, NULL, 0, f1recs, 2 };
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                      "cross-function function-kind STORE rejected in fn1");
    }
    /* Non-dominating STORE: LOAD in bb1 used by STORE in bb2 (bb0->bb1/bb2,
     * bb1->bb2) rejected with zero publish (STORE itself refused first). */
    {
        static const frec_t mc[] = {
            MC_BASE, { 1u, 1u, { TY_I32 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec401_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1;
        s.g[0] = (gspec_t){ TY_I32, 2u, 0u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = 4;
        s.nfunc = 1;
        s.g[0].init_vid = cvid_of(&s, 3);
        static const frec_t fc[] = {
            { 1u, 1u, { TY_I1 }, 0u },
            { 4u, 1u, { 3u }, 0u },
        };
        static frec_t recs[6];
        /* module vc=4; param id4; cur5; local i1 id5 -> cur6;
         * bb0 CBR cond5; bb1 LOAD consumes id6 -> cur7; BR bb2;
         * bb2 STORE ptr g0 abs0 rel7, val load abs6 rel1; RET. */
        recs[0] = (frec_t){ 11u, 3u, { 1u, 2u, 5u }, 0u };
        recs[1] = (frec_t){ 20u, 4u, { 0u, TY_I32, 0u, 0u }, 0u };
        recs[2] = (frec_t){ 11u, 1u, { 2u }, 0u };
        recs[3] = (frec_t){ 44u, 4u, { 0u, 6u, 0u, 0u }, 0u };
        recs[4] = (frec_t){ 10u, 0u, { 0u }, 0u };
        s.body[0] = (body401_t){ TY_I32_I32, 3u, 1, fc, 2, recs, 5 };
        expect_fail_s(&s, FV | NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO,
                      NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                      "non-dominating STORE rejected");
    }
    /* Non-dominating accepted-op control: LOAD in bb1 used by RET in bb2 is
     * rejected by CFG dominance validation. */
    {
        static const frec_t mc[] = {
            MC_BASE, { 1u, 1u, { TY_I32 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec401_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1;
        s.g[0] = (gspec_t){ TY_I32, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = 4;
        s.nfunc = 1;
        s.g[0].init_vid = cvid_of(&s, 3);
        static const frec_t fc[] = {
            { 1u, 1u, { TY_I1 }, 0u },
            { 4u, 1u, { 3u }, 0u },
        };
        static frec_t recs[4];
        recs[0] = (frec_t){ 11u, 3u, { 1u, 2u, 5u }, 0u };
        recs[1] = (frec_t){ 20u, 4u, { 0u, TY_I32, 0u, 0u }, 0u };
        recs[2] = (frec_t){ 11u, 1u, { 2u }, 0u };
        recs[3] = (frec_t){ 10u, 1u, { 6u }, 0u };
        s.body[0] = (body401_t){ TY_I32_I32, 3u, 1, fc, 2, recs, 4 };
        expect_fail_s(&s, FV | NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO,
                      NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, UINT32_MAX,
                      "non-dominating global LOAD use rejected");
    }
    /* Existing legal 3-block dominated GLOBALVAR LOAD control (no STORE). */
    {
        static const frec_t mc[] = {
            MC_BASE, { 1u, 1u, { TY_I32 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec401_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1;
        s.g[0] = (gspec_t){ TY_I32, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = 4;
        s.nfunc = 1;
        s.g[0].init_vid = cvid_of(&s, 3);
        static const frec_t fc[] = {
            { 1u, 1u, { TY_I1 }, 0u },
            { 4u, 1u, { 3u }, 0u },
        };
        static frec_t recs[4];
        recs[0] = (frec_t){ 20u, 4u, { 0u, TY_I32, 0u, 0u }, 0u };
        recs[1] = (frec_t){ 11u, 3u, { 1u, 2u, 5u }, 0u };
        recs[2] = (frec_t){ 11u, 1u, { 2u }, 0u };
        recs[3] = (frec_t){ 10u, 1u, { 6u }, 0u };
        s.body[0] = (body401_t){ TY_I32_I32, 3u, 1, fc, 2, recs, 4 };
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV | NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO, mod,
                    "existing dominated global LOAD control");
        free(mod);
    }
}

static void test_boundaries_and_sizes(void)
{
    CHECK_EQ(sizeof(nvmtl_air_sem_module_t), 1241496u);
    CHECK_EQ(sizeof(nvmtl_air_sem_function_t), 7472u);
    CHECK_EQ(sizeof(nvmtl_air_sem_inst_t), 84u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_BLOCKS, 8u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_INSTRS, 16u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_CONSTANTS, 256u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_FUNC_CONSTANTS, 16u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_VALUES, 624u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_GLOBALS, 192u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_MODULE_BYTES, 1280u * 1024u);
    /* Truncation of the buffer fixture never publishes. */
    bw_t w;
    build_buffer_fixture_401(&w, 0);
    for (size_t cut = 0; cut < w.bit / 8u; cut += (cut < 32 ? 1u : 23u)) {
        nvmtl_air_sem_module_t *tm =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *tm);
        nvmtl_air_decode_info_t info;
        nvmtl_air_decode_error_t err;
        if (!tm) { g_failures++; break; }
        memset(tm, 0xA5, sizeof *tm);
        const int rc = nvmtl_air_decode_semantic_ex(
            w.buf, cut, BUF, &info, tm, &err);
        g_checks++;
        if (rc == NVMTL_AIR_DECODE_OK) {
            fprintf(stderr, "FAIL truncated buffer prefix %zu accepted\n", cut);
            g_failures++;
        }
        check_module_zero(tm, "truncated buffer prefix");
        free(tm);
    }
}

#ifndef ITEM401_SANITIZER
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
    bw_t w;
    build_buffer_fixture_401(&w, 0);
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
    if (!mod) { stack_rc = -1; return NULL; }
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    stack_rc = nvmtl_air_decode_semantic_ex(
        w.buf, w.bit / 8u, BUF, &info, mod, &err);
    if (stack_rc == NVMTL_AIR_DECODE_OK &&
        mod->functions[0].insts[0].kind != NVMTL_AIR_SEM_INST_STORE)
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

#ifdef ITEM401_ALLOC_HOOK
extern void *item401_test_calloc(size_t count, size_t size);
extern void item401_test_free(void *p);
static int g_alloc_calls;
static int g_free_calls;
static int g_live;
static int g_bad_args;
static int g_fail_on_call;
void *item401_test_calloc(size_t count, size_t size)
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
void item401_test_free(void *p)
{
    if (p) { g_free_calls++; g_live--; }
    free(p);
}
static void test_allocation_failures_401(void)
{
    bw_t w;
    build_buffer_fixture_401(&w, 0);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    static nvmtl_air_sem_module_t mod;
    g_fail_on_call = 0; g_alloc_calls = 0; g_free_calls = 0;
    g_live = 0; g_bad_args = 0;
    memset(&mod, 0, sizeof mod);
    CHECK_EQ(nvmtl_air_decode_semantic_ex(
                 w.buf, w.bit / 8u, BUF, &info, &mod, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(g_alloc_calls, 2);
    CHECK_EQ(g_free_calls, 2);
    CHECK_EQ(g_live, 0);
    CHECK_EQ(g_bad_args, 0);
    for (int fail = 1; fail <= 2; fail++) {
        g_fail_on_call = fail; g_alloc_calls = 0; g_free_calls = 0;
        g_live = 0; g_bad_args = 0;
        memset(&mod, 0x5a, sizeof mod);
        CHECK_EQ(nvmtl_air_decode_semantic_ex(
                     w.buf, w.bit / 8u, BUF, &info, &mod, &err),
                 NVMTL_AIR_DECODE_ERR_NOMEM);
        CHECK_EQ(g_alloc_calls, 2);
        CHECK_EQ(g_free_calls, 1);
        CHECK_EQ(g_live, 0);
        CHECK_EQ(g_bad_args, 0);
        check_module_zero(&mod, "item401 NOMEM no partial publish");
    }
}
#endif

int main(void)
{
    test_existing_legal_and_buffer_store();
    test_global_and_alias_store_rejections();
    test_unknown_pointer_refs_and_bounds();
    test_cross_function_and_non_dominating();
    test_boundaries_and_sizes();
#ifndef ITEM401_SANITIZER
    test_stack_512k();
#endif
#ifdef ITEM401_ALLOC_HOOK
    test_allocation_failures_401();
#endif
    if (g_failures) {
        fprintf(stderr, "test_item401_air_store_subset: %d failures\n", g_failures);
        return 1;
    }
#ifdef ITEM401_ALLOC_HOOK
    printf("item401 alloc hook: OK (%d checks)\n", g_checks);
#else
    printf("test_item401_air_store_subset: OK (%d checks normal)\n", g_checks);
#endif
    return 0;
}
