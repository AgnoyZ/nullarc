/*
 * NullArc - Item 395 three-way port (base Item 388) of the module GLOBALVAR
 * addrspace(2) read-only memory subset onto Item 391 (CFG + scalar f32 NULL),
 * with strict type/address-space/initialization/permission evidence.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hand-authored LLVM bitstream fixtures (no LLVM code or tools). Covers the
 * bounded read-only subset added by Item 395: LOAD of integer (1..64-bit), f32
 * and 1..4-lane integer/f32 vector values through a direct module GLOBALVAR
 * addrspace(2) operand whose declared storage type matches, whose
 * pointer-to-storage type exists, whose declaration has a structural exact-
 * type module-constant initializer, and whose name is not an ambiguous alias.
 * Address space 2 is read-only: STORE is refused for constants and for
 * non-constant declarations alike (no proven writable permission); aliases
 * cannot bypass the refusal. Also covers const/mutable loads, wrong space and
 * type, read/write direction, uninitialized globals, illegal references,
 * dominance and cross-function references, exact +0.0/-0.0, UNDEF/POISON
 * structural-vs-executable handling, combined local f32 NULL, budgets,
 * truncation without partial publish, allocation failure, a 512 KiB secondary
 * pthread stack and canonical text. CPU-only offline; no GPU claim.
 */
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
} body395_t;

#define MAX_GLOBAL_SPECS 8
#define MAX_FUNC_SPECS   3
typedef struct {
    int nglob;
    gspec_t g[MAX_GLOBAL_SPECS];
    int nfunc;
    body395_t body[MAX_FUNC_SPECS];
    const frec_t *mconsts;
    int nmconsts;
} spec395_t;

static int count_const_values(const frec_t *r, int n)
{
    int c = 0;
    for (int i = 0; i < n; i++) if (r[i].code != 1u) c++;
    return c;
}

/* Module constants always begin with MC_BASE; ordinal counts only the
 * value-producing (non-SETTYPE) records, so the first constant has value id
 * nglob + nfunc. */
static uint32_t cvid_of(const spec395_t *s, int rec_index)
{
    int ord = 0;
    for (int i = 0; i < rec_index; i++)
        if (s->mconsts[i].code != 1u) ord++;
    return (uint32_t)(s->nglob + s->nfunc + ord);
}

static void emit_type_block_395(bw_t *w)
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

static void emit_metadata_block_395(bw_t *w, uint64_t mconst_vid,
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

static void emit_function_record_395(bw_t *w, uint64_t name_off,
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

static void emit_strtab_block_395(bw_t *w, const char *blob)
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

static uint64_t enc_signed_395(int64_t v)
{
    return (v >= 0) ? ((uint64_t)v << 1) : (((uint64_t)(-v) << 1) | 1u);
}

static uint64_t rel395(uint32_t cur_vc, uint64_t abs_id)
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

static void emit_body_record_395(bw_t *w, uint32_t *cur_vc, const frec_t *r)
{
    uint64_t ops[8];
    const uint32_t n = r->nops;
    memcpy(ops, r->ops, sizeof ops);
    if (!r->raw) {
        switch (r->code) {
        case 20u: /* LOAD [ptr, type, align, volatile] */
            ops[0] = rel395(*cur_vc, r->ops[0]);
            bw_rec(w, 2u, r->code, ops, n);
            (*cur_vc)++;
            return;
        case 44u: /* STORE [ptr, val, align, volatile] */
            ops[0] = rel395(*cur_vc, r->ops[0]);
            ops[1] = rel395(*cur_vc, r->ops[1]);
            break;
        case 10u: /* RET [val?] */
            if (n == 1u) ops[0] = rel395(*cur_vc, r->ops[0]);
            break;
        case 11u: /* BR [target] or CBR [t, f, cond] */
            if (n == 3u) ops[2] = rel395(*cur_vc, r->ops[2]);
            break;
        default:
            break;
        }
    }
    bw_rec(w, 2u, r->code, ops, n);
}

static void emit_body_block_395(bw_t *w, const spec395_t *s,
                                const body395_t *bs)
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
        emit_body_record_395(w, &cur_vc, &bs->recs[i]);
    bw_end_block(w, fb);
}

static const frec_t g_default_mc[] = { MC_BASE };

static void build_fixture_395(bw_t *w, const spec395_t *s)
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
    emit_type_block_395(w);
    for (int i = 0; i < s->nglob; i++)
        emit_global_record(w, &s->g[i], goffs[i], glens[i]);
    for (int i = 0; i < s->nfunc; i++)
        emit_function_record_395(w, foffs[i], flens[i],
                                 s->body[i].type_id ? s->body[i].type_id
                                                    : TY_VOID_I32);
    {
        blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
        for (int i = 0; i < nmc; i++)
            bw_rec(w, 2u, mc[i].code, mc[i].ops, mc[i].nops);
        bw_end_block(w, cb);
    }
    emit_metadata_block_395(w, (uint64_t)(s->nglob + s->nfunc),
                            (uint64_t)s->nglob);
    for (int i = 0; i < s->nfunc; i++)
        emit_body_block_395(w, s, &s->body[i]);
    bw_end_block(w, mod);
    emit_strtab_block_395(w, blob);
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

static void expect_ok_s(const spec395_t *s, uint32_t flags,
                        nvmtl_air_sem_module_t *mod, const char *label)
{
    bw_t w;
    build_fixture_395(&w, s);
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

static void expect_fail_s(const spec395_t *s, uint32_t flags, int want_status,
                          uint32_t want_block, uint32_t want_record,
                          const char *label)
{
    bw_t w;
    build_fixture_395(&w, s);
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

static void expect_reject_any(const spec395_t *s, uint32_t flags,
                              const char *label)
{
    bw_t w;
    build_fixture_395(&w, s);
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

/* ---- 1. Positive: const/mutable initialized reads, types, text, precision ---- */

static void make_one_load(spec395_t *s, uint32_t gtype, uint32_t gaddr,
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
    body395_t *b = &s->body[0];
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

static void test_positive_loads_and_text(void)
{
    static const struct {
        uint32_t gtype, ltype;
        const char *needle;
    } cases[] = {
        { TY_I8, TY_I8, "load i8, ptr addrspace(2) @g0" },
        { TY_I16, TY_I16, "load i16, ptr addrspace(2) @g0" },
        { TY_I32, TY_I32, "load i32, ptr addrspace(2) @g0" },
        { TY_I64, TY_I64, "load i64, ptr addrspace(2) @g0" },
        { TY_F32, TY_F32, "load float, ptr addrspace(2) @g0" },
        { TY_VEC4I32, TY_VEC4I32, "load <4 x i32>, ptr addrspace(2) @g0" },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        for (uint32_t gc = 0; gc <= 1; gc++) {
            spec395_t s;
            make_one_load(&s, cases[i].gtype, 2u, gc, cases[i].ltype, 0u, 0u);
            nvmtl_air_sem_module_t *mod =
                (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
            if (!mod) { g_failures++; continue; }
            expect_ok_s(&s, FV, mod, cases[i].needle);
            CHECK_EQ(mod->functions[0].inst_count, 1u);
            CHECK_EQ(mod->functions[0].insts[0].kind, NVMTL_AIR_SEM_INST_LOAD);
            CHECK_EQ(mod->functions[0].insts[0].type_id, cases[i].ltype);
            CHECK_EQ(mod->functions[0].insts[0].addrspace, 2u);
            CHECK_EQ(mod->functions[0].insts[0].operand_count, 1u);
            CHECK_EQ(mod->functions[0].insts[0].operands[0].kind,
                     NVMTL_AIR_SEM_VALUE_GLOBALVAR);
            CHECK_EQ(mod->functions[0].insts[0].operands[0].index, 0u);
            CHECK_EQ(mod->globals[0].is_constant, gc);
            CHECK_EQ(mod->globals[0].initializer_const_index, 1u);
            char text[4096];
            emit_text_checked(mod, text, sizeof text, cases[i].needle,
                              cases[i].needle);
            free(mod);
        }
    }
    /* Align code and volatile flag are preserved. */
    {
        spec395_t s;
        make_one_load(&s, TY_I8, 2u, 1u, TY_I8, 3u, 1u); /* align 4, volatile */
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "volatile aligned global load");
        CHECK_EQ(mod->functions[0].insts[0].align, 4u);
        CHECK_EQ(mod->functions[0].insts[0].flags,
                 NVMTL_AIR_SEM_INST_FLAG_VOLATILE);
        char text[4096];
        emit_text_checked(mod, text, sizeof text,
                          "load volatile i8, ptr addrspace(2) @g0, align 4",
                          "volatile align text");
        free(mod);
    }
    /* f32 initialized with explicit executable -0.0 stays distinct from NULL. */
    {
        static const frec_t mc_f32_neg0[] = {
            MC_BASE,
            { 1u, 1u, { TY_F32 }, 0u },
            { 6u, 1u, { 0x80000000ull }, 0u },
        };
        spec395_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1;
        s.g[0] = (gspec_t){ TY_F32, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc_f32_neg0; s.nmconsts = 4;
        s.nfunc = 1;
        s.g[0].init_vid = cvid_of(&s, 3);
        static const frec_t recs[] = {
            { 20u, 4u, { 0u, TY_F32, 0u, 0u }, 0u },
            { 10u, 0u, { 0u }, 0u },
        };
        s.body[0] = (body395_t){ TY_VOID_I32, 1u, 0, NULL, 0, recs, 2 };
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "f32 -0.0 initialized global load");
        CHECK_EQ(mod->globals[0].initializer_const_index, 1u);
        CHECK_EQ(mod->constants[1].kind, NVMTL_AIR_SEM_CONST_FLOAT);
        CHECK_EQ(mod->constants[1].bits, 0x80000000ull);
        CHECK_EQ(mod->constants[1].executable, 1u);
        char text[4096];
        emit_text_checked(mod, text, sizeof text,
                          "load float, ptr addrspace(2) @g0", "f32 neg0 text");
        free(mod);
    }
}

/* ---- 2. Negative: wrong space/type, HALF, missing pointer, flags ---- */

static void test_reject_space_type_flags(void)
{
    /* Wrong address space 0 and 1 (pointer types exist for i8). */
    {
        spec395_t s;
        make_one_load(&s, TY_I8, 0u, 1u, TY_I8, 0u, 0u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 20u,
                      "addrspace 0 rejected");
        make_one_load(&s, TY_I8, 1u, 1u, TY_I8, 0u, 0u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 20u,
                      "addrspace 1 rejected");
    }
    /* Type mismatch between declared storage and load type. */
    {
        spec395_t s;
        make_one_load(&s, TY_I16, 2u, 1u, TY_I8, 0u, 0u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 20u,
                      "storage/load type mismatch");
        make_one_load(&s, TY_I8, 2u, 1u, TY_I16, 0u, 0u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 20u,
                      "load/storage type mismatch");
    }
    /* Missing pointer-to-storage addrspace-2 type (TY_I16B). */
    {
        spec395_t s;
        make_one_load(&s, TY_I16B, 2u, 1u, TY_I16B, 0u, 0u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 20u,
                      "missing pointer type rejected");
    }
    /* HALF/f16 stays unsupported for LOAD. */
    {
        spec395_t s;
        make_one_load(&s, TY_HALF, 2u, 1u, TY_HALF, 0u, 0u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 12u, 20u,
                      "half global load unsupported");
        make_one_load(&s, TY_I8, 2u, 1u, TY_HALF, 0u, 0u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 12u, 20u,
                      "half load type unsupported");
    }
    /* Without FLOAT_VECTOR (NONE / BUFFER_OPS) the same bytes never pass. */
    {
        spec395_t s;
        make_one_load(&s, TY_I8, 2u, 1u, TY_I8, 0u, 0u);
        expect_reject_any(&s, NVMTL_AIR_SEMANTIC_FLAG_NONE,
                          "no-FV global load rejected");
        expect_reject_any(&s, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS,
                          "BUFFER_OPS-only global load rejected");
    }
    /* Malformed load shape: count, align, volatile, rel 0, out-of-range. */
    {
        spec395_t s;
        make_one_load(&s, TY_I8, 2u, 1u, TY_I8, 0u, 0u);
        static frec_t badrecs[2];
        badrecs[0] = s.body[0].recs[0];
        badrecs[1] = s.body[0].recs[1];
        badrecs[0].nops = 3u;
        s.body[0].recs = badrecs;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_MALFORMED, 12u, 20u,
                      "load operand count 3");
        make_one_load(&s, TY_I8, 2u, 1u, TY_I8, 32u, 0u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_MALFORMED, 12u, 20u,
                      "load align code 32");
        make_one_load(&s, TY_I8, 2u, 1u, TY_I8, 0u, 2u);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_MALFORMED, 12u, 20u,
                      "load volatile 2");
    }
    {
        spec395_t s;
        make_one_load(&s, TY_I8, 2u, 1u, TY_I8, 0u, 0u);
        s.body[0].recs = NULL;
        s.body[0].nrecs = 0;
        static frec_t rawrecs[2];
        rawrecs[0] = (frec_t){ 20u, 4u, { 0u, TY_I8, 0u, 0u }, 1u };
        rawrecs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        s.body[0].recs = rawrecs; s.body[0].nrecs = 2;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 20u,
                      "load rel 0 rejected");
        rawrecs[0].ops[0] = 999u;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 20u,
                      "load operand out of range");
    }
    /* FLOAT_VECTOR alone never enables buffer pointer LOAD/STORE or CAST/GEP. */
    {
        spec395_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 0; s.nfunc = 1;
        s.mconsts = g_default_mc; s.nmconsts = 2;
        /* void(ptr addrspace(1) i8): one parameter of type TY_PTR_I8_A1. */
        static const frec_t recs_load[] = {
            { 20u, 4u, { 0u, TY_I32, 0u, 0u }, 0u }, /* ptr rel to param */
            { 10u, 0u, { 0u }, 0u },
        };
        s.body[0] = (body395_t){ TY_VOID_PTR_A1, 1u, 0, NULL, 0,
                                 recs_load, 2 };
        /* param id = module value count = 0+1+1 = 2; cur_vc = 3; rel = 3-2 = 1 */
        s.body[0].recs = recs_load;
        static frec_t fixed_load[2];
        fixed_load[0] = (frec_t){ 20u, 4u, { 0u, TY_I32, 0u, 0u }, 1u };
        fixed_load[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        /* module values: f0=0, int0=1; param id=2; cur_vc=3 -> raw rel 1 -> id2 */
        fixed_load[0].ops[0] = 3u - 2u;
        s.body[0].recs = fixed_load;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 12u, 20u,
                      "FV-only buffer-pointer load rejected");
        static frec_t fixed_store[2];
        fixed_store[0] = (frec_t){ 44u, 4u, { 1u, 2u, 0u, 0u }, 1u };
        fixed_store[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        /* ptr rel 1 -> param id2; val rel 2 -> int0 id1 */
        s.body[0].recs = fixed_store;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 12u, 44u,
                      "FV-only buffer-pointer store rejected");
        static frec_t fixed_cast[2];
        fixed_cast[0] = (frec_t){ 3u, 3u, { 96u, TY_I64, 1u }, 1u }; /* CAST */
        fixed_cast[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        s.body[0].recs = fixed_cast;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 12u, UINT32_MAX,
                      "FV-only CAST rejected at gate");
        static frec_t fixed_gep[2];
        fixed_gep[0] = (frec_t){ 4u, 4u, { 0u, TY_I32, 1u, 2u }, 1u };
        fixed_gep[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        s.body[0].recs = fixed_gep;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 12u, UINT32_MAX,
                      "FV-only GEP rejected at gate");
    }
    /* Unsupported instructions remain strict. */
    {
        spec395_t s;
        make_one_load(&s, TY_I8, 2u, 1u, TY_I8, 0u, 0u);
        static frec_t recs[3];
        recs[0] = (frec_t){ 20u, 4u, { 0u, TY_I8, 0u, 0u }, 0u };
        recs[1] = (frec_t){ 2u, 0u, { 0u }, 1u }; /* BINOP */
        recs[2] = (frec_t){ 10u, 0u, { 0u }, 0u };
        s.body[0].recs = recs; s.body[0].nrecs = 3;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 12u, 2u,
                      "BINOP remains unsupported");
        recs[1] = (frec_t){ 16u, 5u, { 1u, 1u, 0u, 1u, 0u }, 1u }; /* PHI */
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 12u, 16u,
                      "PHI remains unsupported");
        recs[1] = (frec_t){ 12u, 5u, { 1u, 1u, 1u, 1u, 1u }, 1u }; /* SWITCH */
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 12u, 12u,
                      "SWITCH remains unsupported");
        recs[1] = (frec_t){ 34u, 2u, { 1u, 1u }, 1u }; /* CALL */
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 12u, 34u,
                      "CALL remains unsupported");
    }
}

/* ---- 3. Negative: initialization evidence and alias ambiguity ---- */

static void test_initialization_and_alias(void)
{
    /* Uninitialized global (has_initializer == 0) rejected. */
    {
        spec395_t s;
        make_one_load(&s, TY_I8, 2u, 1u, TY_I8, 0u, 0u);
        s.g[0].has_init = 0;
        s.g[0].init_vid = 0u;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 20u,
                      "uninitialized global load rejected");
        s.g[0].is_constant = 0u;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 20u,
                      "uninitialized mutable global load rejected");
    }
    /* Initializer type mismatch (i32 initializer for i8 global). */
    {
        spec395_t s;
        make_one_load(&s, TY_I8, 2u, 1u, TY_I8, 0u, 0u);
        s.g[0].init_vid = cvid_of(&s, 1); /* first constant: i32 0 */
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 20u,
                      "initializer type mismatch rejected");
    }
    /* Initializer reference is not a constant (function value id). */
    {
        spec395_t s;
        make_one_load(&s, TY_I8, 2u, 1u, TY_I8, 0u, 0u);
        s.g[0].init_vid = 0u + 1u; /* function f0 value id = nglob */
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 20u,
                      "non-constant initializer rejected");
        s.g[0].init_vid = 9999u;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 20u,
                      "out-of-range initializer rejected");
    }
    /* Structural exact-type UNDEF/POISON initializer: LOAD structurally
     * accepted (fails next unsupported PHI), but complete module finalize
     * rejects the non-executable initializer (separate executable check). */
    {
        static const frec_t mc_undef[] = {
            MC_BASE, { 1u, 1u, { TY_I8 }, 0u }, { 3u, 0u, { 0u }, 0u },
        };
        static const frec_t mc_poison[] = {
            MC_BASE, { 1u, 1u, { TY_I8 }, 0u }, { 26u, 0u, { 0u }, 0u },
        };
        spec395_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1;
        s.g[0] = (gspec_t){ TY_I8, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc_undef; s.nmconsts = 4;
        s.nfunc = 1;
        s.g[0].init_vid = cvid_of(&s, 3);
        static frec_t recs[3];
        recs[0] = (frec_t){ 20u, 4u, { 0u, TY_I8, 0u, 0u }, 0u };
        recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        recs[2] = (frec_t){ 10u, 0u, { 0u }, 0u };
        s.body[0] = (body395_t){ TY_VOID_I32, 1u, 0, NULL, 0, recs, 2 };
        /* Complete module: LOAD accepted structurally, finalize rejects UNDEF. */
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 8u, 7u,
                      "UNDEF-initialized complete module finalize rejects");
        /* Append an unsupported PHI after the LOAD: proves LOAD itself passed
         * structural evidence and failed later (record 16), not at 12:20. */
        recs[1] = (frec_t){ 16u, 5u, { 1u, 1u, 0u, 1u, 0u }, 1u };
        s.body[0].nrecs = 3;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 12u, 16u,
                      "UNDEF-initialized LOAD structurally accepted");
        /* POISON initializer is likewise structurally parseable at LOAD and
         * rejected as non-executable when the complete module reaches finalize. */
        recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        recs[2] = (frec_t){ 10u, 0u, { 0u }, 0u };
        s.body[0].nrecs = 2;
        s.mconsts = mc_poison;
        s.g[0].init_vid = cvid_of(&s, 3);
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 8u, 7u,
                      "POISON-initialized finalize rejects");
    }
    /* Alias declarations: same name span (shared) and same bytes at distinct
     * offsets are ambiguous and rejected for LOAD. STORE is refused anyway. */
    {
        static const frec_t mc[] = {
            MC_BASE, { 1u, 1u, { TY_I8 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        /* Shared span alias: g0 const, g1 mutable, same name "dup". */
        spec395_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 2;
        s.g[0] = (gspec_t){ TY_I8, 2u, 1u, 1, 0u, "dup", -1 };
        s.g[1] = (gspec_t){ TY_I8, 2u, 0u, 1, 0u, NULL, 0 };
        s.mconsts = mc; s.nmconsts = 4;
        s.nfunc = 1;
        s.g[0].init_vid = cvid_of(&s, 3);
        s.g[1].init_vid = cvid_of(&s, 3);
        static frec_t recs[3];
        recs[0] = (frec_t){ 20u, 4u, { 0u, TY_I8, 0u, 0u }, 0u };
        recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        recs[2] = (frec_t){ 10u, 0u, { 0u }, 0u };
        s.body[0] = (body395_t){ TY_VOID_I32, 1u, 0, NULL, 0, recs, 2 };
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 20u,
                      "same-span alias LOAD rejected");
        /* Distinct-offset identical name bytes: g0 name "dup", g1 name "dup". */
        s.g[1].share_name_with = -1;
        s.g[1].name = "dup";
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 8u, 7u,
                      "same-bytes distinct-offset alias rejected at finalize");
        /* Control: distinct unambiguous names both load fine (one at a time). */
        s.g[0].name = "alpha"; s.g[1].name = "beta";
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "distinct names control LOAD ok");
        free(mod);
        /* STORE to alias target (or any mutable global) is rejected. */
        static frec_t store_recs[3];
        store_recs[0] = (frec_t){ 20u, 4u, { 0u, TY_I8, 0u, 0u }, 0u };
        /* LOAD result id: module vc (0,1 globals + f0=2 + int0=3 + i8null=4) =5;
         * param id 5; cur_vc=6; LOAD consumes id6; STORE ptr g1 abs1 -> rel
         * computed by emitter; value abs6. */
        store_recs[1] = (frec_t){ 44u, 4u, { 1u, 6u, 0u, 0u }, 0u };
        store_recs[2] = (frec_t){ 10u, 0u, { 0u }, 0u };
        s.body[0] = (body395_t){ TY_VOID_I32, 1u, 0, NULL, 0, store_recs, 3 };
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                      "STORE to mutable alias rejected");
        expect_reject_any(&s, NVMTL_AIR_SEMANTIC_FLAG_NONE,
                          "STORE without FLOAT_VECTOR rejected at gate");
    }
}

/* ---- 4. Negative: read-only addrspace(2) STORE refusals ---- */

static void test_store_readonly_refusals(void)
{
    /* LOAD accepted then STORE to a non-constant initialized global rejected. */
    {
        static const frec_t mc[] = {
            MC_BASE, { 1u, 1u, { TY_I8 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec395_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 2;
        s.g[0] = (gspec_t){ TY_I8, 2u, 1u, 1, 0u, NULL, -1 }; /* const source */
        s.g[1] = (gspec_t){ TY_I8, 2u, 0u, 1, 0u, NULL, -1 }; /* mutable dest */
        s.mconsts = mc; s.nmconsts = 4;
        s.nfunc = 1;
        s.g[0].init_vid = cvid_of(&s, 3);
        s.g[1].init_vid = cvid_of(&s, 3);
        static frec_t recs[3];
        /* module vc = 2 globals +1 fn +2 const =5; param id5; cur_vc=6;
         * LOAD result id6; STORE ptr g1 abs1, val abs6. */
        recs[0] = (frec_t){ 20u, 4u, { 0u, TY_I8, 0u, 0u }, 0u };
        recs[1] = (frec_t){ 44u, 4u, { 1u, 6u, 1u, 0u }, 0u };
        recs[2] = (frec_t){ 10u, 0u, { 0u }, 0u };
        s.body[0] = (body395_t){ TY_VOID_I32, 1u, 0, NULL, 0, recs, 3 };
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                      "STORE to mutable initialized global rejected (read-only)");
        /* Store directly to the constant source global as well. */
        recs[1].ops[0] = 0u;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                      "STORE to constant global rejected");
        /* Uninitialized mutable global STORE also rejected. */
        recs[1].ops[0] = 1u;
        s.g[1].has_init = 0;
        s.g[1].init_vid = 0u;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 44u,
                      "STORE to uninitialized mutable global rejected");
    }
    /* HALF value type STORE to a HALF global stays UNSUPPORTED_SEMANTIC. */
    {
        static const frec_t mc[] = {
            MC_BASE,
            { 1u, 1u, { TY_HALF }, 0u },
            { 2u, 0u, { 0u }, 0u },
        };
        spec395_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1;
        s.g[0] = (gspec_t){ TY_HALF, 2u, 0u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = 4;
        s.nfunc = 1;
        s.g[0].init_vid = cvid_of(&s, 3); /* HALF NULL constant */
        static frec_t recs[2];
        /* module vc = 0..: g0=0, f0=1, int0=2, halfnull=3 => vc=4;
         * param=4; cur_vc=5; STORE ptr g0 abs0, val half const abs3 */
        recs[0] = (frec_t){ 44u, 4u, { 0u, 3u, 0u, 0u }, 0u };
        recs[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        s.body[0] = (body395_t){ TY_VOID_I32, 1u, 0, NULL, 0, recs, 2 };
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 12u, 44u,
                      "HALF store unsupported");
    }
}

/* ---- 5. CFG dominance, cross-function, combined local NULL ---- */

static void test_cfg_dominance_cross_function(void)
{
    /* 3-block CFG: LOAD i32 in entry dominates RET value in bb1; bb2 returns
     * the parameter. Function type TY_I32_I32 = i32(i32). */
    {
        static const frec_t mc[] = {
            MC_BASE, { 1u, 1u, { TY_I32 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec395_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1;
        s.g[0] = (gspec_t){ TY_I32, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = 4;
        s.nfunc = 1;
        s.g[0].init_vid = cvid_of(&s, 3);
        static const frec_t fc[] = {
            { 1u, 1u, { TY_I1 }, 0u },
            { 4u, 1u, { 3u }, 0u }, /* i1 true */
        };
        static frec_t recs[5];
        /* module vc = g0=0, f0=1, int0=2, i32null=3 => 4; param id4;
         * cur_vc=5; local i1 id5 -> cur_vc6; LOAD consumes id6 -> cur_vc7 */
        recs[0] = (frec_t){ 20u, 4u, { 0u, TY_I32, 0u, 0u }, 0u };
        recs[1] = (frec_t){ 11u, 3u, { 1u, 2u, 5u }, 0u }; /* bb0 CBR cond id5 */
        recs[2] = (frec_t){ 11u, 1u, { 2u }, 0u };         /* bb1 BR -> bb2 */
        recs[3] = (frec_t){ 10u, 1u, { 6u }, 0u };         /* bb2 RET load */
        s.body[0] = (body395_t){ TY_I32_I32, 3u, 1, fc, 2, recs, 4 };
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV | NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO, mod,
                    "3-block CFG global LOAD dominance");
        CHECK_EQ(mod->functions[0].block_count, 3u);
        CHECK_EQ(mod->functions[0].inst_count, 3u); /* LOAD, CBR, BR */
        CHECK_EQ(mod->functions[0].insts[0].kind, NVMTL_AIR_SEM_INST_LOAD);
        CHECK_EQ(mod->functions[0].insts[0].addrspace, 2u);
        char text[4096];
        emit_text_checked(mod, text, sizeof text,
                          "entry:\n  %1 = load i32, ptr addrspace(2) @g0\n"
                          "  br i1 true, label %bb1, label %bb2\nbb1:\n"
                          "  br label %bb2\nbb2:\n  ret i32 %1\n",
                          "multi-block canonical text");
        /* Truncation: every prefix cut fails closed with zero publish. */
        static bw_t mw;
        build_fixture_395(&mw, &s);
        for (size_t cut = 0; cut < mw.bit / 8u; cut += (cut < 32 ? 1u : 17u)) {
            nvmtl_air_sem_module_t *tm =
                (nvmtl_air_sem_module_t *)calloc(1u, sizeof *tm);
            nvmtl_air_decode_info_t info;
            nvmtl_air_decode_error_t err;
            if (!tm) { g_failures++; break; }
            memset(tm, 0xA5, sizeof *tm);
            const int rc = nvmtl_air_decode_semantic_ex(
                mw.buf, cut, FV | NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO,
                &info, tm, &err);
            g_checks++;
            if (rc == NVMTL_AIR_DECODE_OK) {
                fprintf(stderr, "FAIL truncated prefix %zu accepted\n", cut);
                g_failures++;
            }
            check_module_zero(tm, "truncated prefix");
            free(tm);
        }
        free(mod);
    }
    /* Non-dominating use: LOAD in bb1 used by RET in bb2 (bb0 -> bb1/bb2 and
     * bb1 -> bb2, so bb1 does not dominate bb2). Rejected at CFG validation. */
    {
        static const frec_t mc[] = {
            MC_BASE, { 1u, 1u, { TY_I32 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec395_t s;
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
        static frec_t recs[5];
        /* module vc=4; param id4; cur_vc5; local i1 id5 -> cur_vc6;
         * bb0 CBR cond5; bb1 LOAD consumes id6 -> cur_vc7; BR bb2;
         * bb2 RET load id6 */
        recs[0] = (frec_t){ 11u, 3u, { 1u, 2u, 5u }, 0u };
        recs[1] = (frec_t){ 20u, 4u, { 0u, TY_I32, 0u, 0u }, 0u };
        recs[2] = (frec_t){ 11u, 1u, { 2u }, 0u };
        recs[3] = (frec_t){ 10u, 1u, { 6u }, 0u };
        s.body[0] = (body395_t){ TY_I32_I32, 3u, 1, fc, 2, recs, 4 };
        expect_fail_s(&s, FV | NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO,
                      NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u,
                      UINT32_MAX, "non-dominating global LOAD use rejected");
    }
    /* Two functions both load the same global (reset value numbering). */
    {
        static const frec_t mc[] = {
            MC_BASE, { 1u, 1u, { TY_I8 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec395_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1;
        s.g[0] = (gspec_t){ TY_I8, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = 4;
        s.nfunc = 2;
        s.g[0].init_vid = cvid_of(&s, 3);
        static const frec_t recs[] = {
            { 20u, 4u, { 0u, TY_I8, 0u, 0u }, 0u },
            { 10u, 0u, { 0u }, 0u },
        };
        for (int f = 0; f < 2; f++)
            s.body[f] = (body395_t){ TY_VOID_I32, 1u, 0, NULL, 0, recs, 2 };
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "two functions load same global");
        CHECK_EQ(mod->functions[0].insts[0].operands[0].kind,
                 NVMTL_AIR_SEM_VALUE_GLOBALVAR);
        CHECK_EQ(mod->functions[1].insts[0].operands[0].kind,
                 NVMTL_AIR_SEM_VALUE_GLOBALVAR);
        CHECK_EQ(mod->functions[0].insts[0].operands[0].index, 0u);
        CHECK_EQ(mod->functions[1].insts[0].operands[0].index, 0u);
        free(mod);
        /* Cross-function illegal/stale references in second function. */
        static frec_t bad0[2], bad1[2];
        bad0[0] = (frec_t){ 20u, 4u, { 0u, TY_I8, 0u, 0u }, 0u };
        bad0[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        bad1[0] = (frec_t){ 20u, 4u, { 0u, TY_I8, 0u, 0u }, 1u };
        bad1[1] = (frec_t){ 10u, 0u, { 0u }, 0u };
        /* fn1 raw rel0: illegal reference. */
        s.body[0] = (body395_t){ TY_VOID_I32, 1u, 0, NULL, 0, bad0, 2 };
        s.body[1] = (body395_t){ TY_VOID_I32, 1u, 0, NULL, 0, bad1, 2 };
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 20u,
                      "cross-function stale rel0 rejected");
        /* fn1 raw rel pointing at function f0 value id (kind FUNCTION). */
        bad1[0].ops[0] = 5u; /* cur_vc=5? module vc=4, f1 param=4, cur_vc=5;
                              * rel 5 -> abs 0 (global), need f0 id=1: rel=4 */
        bad1[0].ops[0] = 4u; /* abs = 5 - 4 = 1 = function f0 */
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 20u,
                      "function-kind pointer operand rejected");
    }
    /* Combined item387/391 local f32 NULL + item395 global LOAD in one module. */
    {
        static const frec_t mc[] = {
            MC_BASE,
            { 1u, 1u, { TY_F32 }, 0u },
            { 2u, 0u, { 0u }, 0u }, /* f32 NULL (+0.0) */
        };
        spec395_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1;
        s.g[0] = (gspec_t){ TY_F32, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = 4;
        s.nfunc = 1;
        s.g[0].init_vid = cvid_of(&s, 3);
        static const frec_t fc[] = {
            { 1u, 1u, { TY_F32 }, 0u },
            { 2u, 0u, { 0u }, 0u }, /* local scalar f32 NULL -> +0.0 */
            { 6u, 1u, { 0x80000000ull }, 0u }, /* local f32 -0.0 distinct */
            { 3u, 0u, { 0u }, 0u }, /* local UNDEF non-executable */
            { 26u, 0u, { 0u }, 0u }, /* local POISON non-executable */
        };
        static frec_t recs[3];
        /* module vc = g0=0, f0=1, int0=2, f32null=3 => 4; param id4;
         * cur_vc=5; local consts: f32 NULL id5, -0.0 id6, UNDEF id7, POISON id8;
         * cur_vc=9; LOAD consumes id9 -> cur_vc10; RET local NULL id5. */
        recs[0] = (frec_t){ 20u, 4u, { 0u, TY_F32, 0u, 0u }, 0u };
        recs[1] = (frec_t){ 10u, 1u, { 5u }, 0u };
        s.body[0] = (body395_t){ TY_F32_I32, 1u, 1, fc, 5, recs, 2 };
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "combined local NULL + global LOAD");
        CHECK_EQ(mod->const_count, 6u); /* module int0 + 4 local + global f32null? */
        /* Local constants start after module constants: indices. Locate by kind. */
        int saw_null = 0, saw_neg0 = 0, saw_undef = 0, saw_poison = 0;
        for (uint32_t i = 0; i < mod->const_count; i++) {
            const nvmtl_air_sem_const_t *c = &mod->constants[i];
            if (c->kind == NVMTL_AIR_SEM_CONST_NULL &&
                c->type_id == TY_F32 && c->bit_width == 32u && c->bits == 0u &&
                c->executable == 1u) saw_null++;
            if (c->kind == NVMTL_AIR_SEM_CONST_FLOAT &&
                c->type_id == TY_F32 && c->bits == 0x80000000ull &&
                c->executable == 1u) saw_neg0++;
            if (c->kind == NVMTL_AIR_SEM_CONST_UNDEF && c->executable == 0u) saw_undef++;
            if (c->kind == NVMTL_AIR_SEM_CONST_POISON && c->executable == 0u) saw_poison++;
        }
        CHECK(saw_null >= 2);
        CHECK_EQ(saw_neg0, 1);
        CHECK_EQ(saw_undef, 1);
        CHECK_EQ(saw_poison, 1);
        CHECK_EQ(mod->functions[0].insts[0].kind, NVMTL_AIR_SEM_INST_LOAD);
        CHECK_EQ(mod->functions[0].insts[0].addrspace, 2u);
        CHECK_EQ(mod->functions[0].return_bits, 0u);
        char text[4096];
        emit_text_checked(mod, text, sizeof text,
                          "load float, ptr addrspace(2) @g0",
                          "combined text global load");
        CHECK_HAS(text, "ret float 0x00000000\n");
        CHECK(strstr(text, "ret float 0x80000000\n") == NULL);
        free(mod);
    }
}

/* ---- 6. Budgets, resource layout, alloc hooks, 512 KiB stack ---- */

static void test_budgets_and_boundaries(void)
{
    /* 16 LOAD instructions accepted; 17th rejected SEMANTIC_LIMIT. */
    {
        static const frec_t mc[] = {
            MC_BASE, { 1u, 1u, { TY_I8 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec395_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1;
        s.g[0] = (gspec_t){ TY_I8, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = 4;
        s.nfunc = 1;
        s.g[0].init_vid = cvid_of(&s, 3);
        static frec_t recs[18];
        for (int i = 0; i < 16; i++)
            recs[i] = (frec_t){ 20u, 4u, { 0u, TY_I8, 0u, 0u }, 0u };
        recs[16] = (frec_t){ 10u, 0u, { 0u }, 0u };
        s.body[0] = (body395_t){ TY_VOID_I32, 1u, 0, NULL, 0, recs, 17 };
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok_s(&s, FV, mod, "16 global loads accepted");
        CHECK_EQ(mod->functions[0].inst_count, 16u);
        free(mod);
        recs[16] = (frec_t){ 20u, 4u, { 0u, TY_I8, 0u, 0u }, 0u };
        recs[17] = (frec_t){ 10u, 0u, { 0u }, 0u };
        s.body[0].nrecs = 18;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 12u, 20u,
                      "17th global load over 16-instruction budget");
    }
    /* 8-block CFG accepted; 9-block rejected at DECLAREBLOCKS. */
    {
        static const frec_t mc[] = {
            MC_BASE, { 1u, 1u, { TY_I8 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec395_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1;
        s.g[0] = (gspec_t){ TY_I8, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = 4;
        s.nfunc = 1;
        s.g[0].init_vid = cvid_of(&s, 3);
        static frec_t recs[8];
        for (int i = 0; i < 7; i++)
            recs[i] = (frec_t){ 11u, 1u, { (uint64_t)(i + 1) }, 0u };
        recs[7] = (frec_t){ 10u, 0u, { 0u }, 0u };
        s.body[0] = (body395_t){ TY_VOID_I32, 8u, 0, NULL, 0, recs, 8 };
        expect_ok_s(&s, FV, NULL, "8-block CFG accepted");
        s.body[0].blocks = 9u;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 12u, 1u,
                      "9-block CFG rejected");
    }
    /* 16 local constants accepted, 17th rejected (per-function budget). */
    {
        static const frec_t mc[] = {
            MC_BASE, { 1u, 1u, { TY_I8 }, 0u }, { 2u, 0u, { 0u }, 0u },
        };
        spec395_t s;
        memset(&s, 0, sizeof s);
        s.nglob = 1;
        s.g[0] = (gspec_t){ TY_I8, 2u, 1u, 1, 0u, NULL, -1 };
        s.mconsts = mc; s.nmconsts = 4;
        s.nfunc = 1;
        s.g[0].init_vid = cvid_of(&s, 3);
        static frec_t fc[18];
        fc[0] = (frec_t){ 1u, 1u, { TY_I32 }, 0u };
        for (int i = 1; i <= 16; i++)
            fc[i] = (frec_t){ 4u, 1u, { enc_signed_395(i) }, 0u };
        static const frec_t recs[] = { { 10u, 0u, { 0u }, 0u } };
        s.body[0] = (body395_t){ TY_VOID_I32, 1u, 1, fc, 17, recs, 1 };
        expect_ok_s(&s, FV, NULL, "16 local constants accepted");
        fc[17] = (frec_t){ 4u, 1u, { enc_signed_395(17) }, 0u };
        s.body[0].nfconsts = 18;
        expect_fail_s(&s, FV, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 11u, 4u,
                      "17th local constant rejected");
    }
    /* Resource boundaries unchanged. */
    CHECK_EQ(sizeof(nvmtl_air_sem_module_t), 1241496u);
    CHECK(sizeof(nvmtl_air_sem_module_t) <= NVMTL_AIR_SEM_MAX_MODULE_BYTES);
    CHECK_EQ(sizeof(nvmtl_air_sem_function_t), 7472u);
    CHECK_EQ(sizeof(nvmtl_air_sem_inst_t), 84u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_MODULE_BYTES, 1280u * 1024u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_BLOCKS, 8u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_INSTRS, 16u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_CONSTANTS, 256u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_FUNC_CONSTANTS, 16u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_VALUES, 624u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_GLOBALS, 192u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_GLOBAL_ADDRSPACE, 3u);
}

#ifndef ITEM395_SANITIZER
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
    spec395_t s;
    make_one_load(&s, TY_I8, 2u, 1u, TY_I8, 0u, 0u);
    bw_t w;
    build_fixture_395(&w, &s);
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
    if (!mod) { stack_rc = -1; return NULL; }
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    stack_rc = nvmtl_air_decode_semantic_ex(
        w.buf, w.bit / 8u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
        &info, mod, &err);
    if (stack_rc == NVMTL_AIR_DECODE_OK &&
        mod->functions[0].inst_count != 1u)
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

#ifdef ITEM395_ALLOC_HOOK
extern void *item395_test_calloc(size_t count, size_t size);
extern void item395_test_free(void *p);
static int g_alloc_calls;
static int g_free_calls;
static int g_live;
static int g_bad_args;
static int g_fail_on_call;
void *item395_test_calloc(size_t count, size_t size)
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
void item395_test_free(void *p)
{
    if (p) { g_free_calls++; g_live--; }
    free(p);
}
static void test_allocation_failures_395(void)
{
    spec395_t s;
    make_one_load(&s, TY_I8, 2u, 1u, TY_I8, 0u, 0u);
    bw_t w;
    build_fixture_395(&w, &s);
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
    CHECK_EQ(mod.functions[0].inst_count, 1u);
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
        check_module_zero(&mod, "item395 NOMEM no partial publish");
    }
    g_fail_on_call = 0; g_alloc_calls = 0; g_free_calls = 0;
    g_live = 0; g_bad_args = 0;
    memset(&mod, 0, sizeof mod);
    CHECK_EQ(nvmtl_air_decode_semantic_ex(
                 w.buf, w.bit / 8u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                 &info, &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(g_live, 0);
    CHECK_EQ(g_bad_args, 0);
    CHECK_EQ(mod.functions[0].inst_count, 1u);
}
#endif

int main(void)
{
    test_positive_loads_and_text();
    test_reject_space_type_flags();
    test_initialization_and_alias();
    test_store_readonly_refusals();
    test_cfg_dominance_cross_function();
    test_budgets_and_boundaries();
#ifndef ITEM395_SANITIZER
    test_stack_512k();
#endif
#ifdef ITEM395_ALLOC_HOOK
    test_allocation_failures_395();
#endif
    if (g_failures) {
        fprintf(stderr, "test_item395_air_global_mem: %d failures\n", g_failures);
        return 1;
    }
#ifdef ITEM395_ALLOC_HOOK
    printf("item395 alloc hook: OK (%d checks)\n", g_checks);
#else
    printf("test_item395_air_global_mem: OK (%d checks normal)\n", g_checks);
#endif
    return 0;
}
