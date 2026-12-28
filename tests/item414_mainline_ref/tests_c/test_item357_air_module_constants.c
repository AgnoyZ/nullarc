/*
 * NullArc - Item 357 AIR module-level CONSTANTS_BLOCK (block 11) tests.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Original hand-authored LLVM bitstream fixtures (no LLVM code or tools).
 * Exercises the shared decoder's module-level block-11 path delegated to the
 * Item 347 nvmtl_air_constants module: valid integer/float/zero/aggregate/
 * DATA/UNDEF/POISON/CE_CAST records, shared module value numbering, exact
 * widths and element/array preservation, and fail-closed wrong-type,
 * out-of-range, truncation, repeated/self/forward/cycle, overflow, budget,
 * blob, unsupported-semantic and non-executable negative cases.
 */
#include "nvmtl_air_decode.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

#define BUF_BYTES (131072u)
typedef struct { uint8_t buf[BUF_BYTES]; size_t bit; } bw_t;
typedef struct { size_t len_pos; size_t body_start; size_t hdr_bit; unsigned width; } blk_t;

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
    b.hdr_bit = w->bit;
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
    for (uint32_t i = 0; i < n; i++) bw_vbr(w, (uint8_t)s[i], 6u);
}
static void bw_def_begin(bw_t *w, unsigned width, uint32_t nops)
{
    bw_put(w, 2u, width); bw_vbr(w, nops, 5u);
}
static void bw_def_literal(bw_t *w, uint32_t lit)
{
    bw_put(w, 1u, 1u); bw_vbr(w, lit, 8u);
}
static void bw_def_enc(bw_t *w, unsigned enc) { bw_put(w, 0u, 1u); bw_put(w, enc, 3u); }
static void bw_def_blob(bw_t *w) { bw_def_enc(w, 5u); }

static int decode_buf(const bw_t *w, uint32_t flags,
                      nvmtl_air_decode_info_t *info,
                      nvmtl_air_sem_module_t *mod,
                      nvmtl_air_decode_error_t *err)
{
    return nvmtl_air_decode_semantic_ex(w->buf, w->bit / 8u, flags,
                                        info, mod, err);
}

/* LLVM signed-integer sign-rotation encoding used by CST_CODE_INTEGER. */
static uint64_t enc_signed(int64_t v)
{
    if (v >= 0) return (uint64_t)v << 1;
    if (v != INT64_MIN) return ((uint64_t)(-v) << 1) | 1u;
    return 1u;
}

/* Type ids in the fixed fixture type table. */
enum {
    T_VOID = 0,
    T_PTR0 = 1,       /* opaque ptr addrspace(0) */
    T_I32 = 2,
    T_FN = 3,         /* i32 (i32) */
    T_I8 = 4,
    T_I64 = 5,
    T_F32 = 6,
    T_F16 = 7,
    T_VEC4I = 8,      /* <4 x i32> */
    T_ARR3I = 9,      /* [3 x i32] */
    T_STRUCT2 = 10,   /* { i32, i32 } */
    T_PTR1 = 11,      /* opaque ptr addrspace(1) */
    T_PTR_I32_0 = 12, /* ptr addrspace(0) to i32 */
    T_PTR_I32_1 = 13, /* ptr addrspace(1) to i32 */
    T_PTR_I8_0 = 14,  /* ptr addrspace(0) to i8 */
    T_I1 = 15,
    T_ARR1VEC = 16,   /* [1 x <4 x i32>] */
    T_ARR49I = 17,    /* [49 x i32] (over Item 347 element budget) */
    T_ARR48I = 18,    /* [48 x i32] (at Item 347 element budget) */
    T_LABEL = 19,
    T_COUNT = 20
};

#define MAX_CST 260
typedef struct {
    uint32_t code;
    uint32_t nops;
    uint64_t ops[64];
} cst_rec_t;

typedef struct {
    cst_rec_t recs[MAX_CST];
    int nrecs;
    int blob_const;       /* first extra is an abbreviated blob record code 4 */
    int wrap;             /* wrap final stream in a 20-byte wrapper */
    int fn_ret_override;
    uint64_t fn_ret_rel;
} fixture_t;

static cst_rec_t *cst_add(fixture_t *fx, uint32_t code)
{
    if (fx->nrecs >= MAX_CST) { g_failures++; return &fx->recs[MAX_CST - 1]; }
    cst_rec_t *r = &fx->recs[fx->nrecs++];
    memset(r, 0, sizeof *r);
    r->code = code;
    return r;
}

static void emit_type_block(bw_t *w, unsigned parent_width)
{
    blk_t tb = bw_begin_block(w, parent_width, 17u, 2u);
    uint64_t ne[1] = { T_COUNT };
    bw_rec(w, 2u, 1u, ne, 1u);
    bw_rec(w, 2u, 2u, NULL, 0u);                 /* 0 void */
    uint64_t zp0[1] = { 0u };
    bw_rec(w, 2u, 25u, zp0, 1u);                 /* 1 opaque ptr as0 */
    uint64_t iw32[1] = { 32u };
    bw_rec(w, 2u, 7u, iw32, 1u);                 /* 2 i32 */
    uint64_t fty[3] = { 0u, 2u, 2u };
    bw_rec(w, 2u, 21u, fty, 3u);                 /* 3 i32(i32) */
    uint64_t iw8[1] = { 8u };
    bw_rec(w, 2u, 7u, iw8, 1u);                  /* 4 i8 */
    uint64_t iw64[1] = { 64u };
    bw_rec(w, 2u, 7u, iw64, 1u);                 /* 5 i64 */
    bw_rec(w, 2u, 3u, NULL, 0u);                 /* 6 float */
    bw_rec(w, 2u, 10u, NULL, 0u);                /* 7 half */
    uint64_t vec[2] = { 4u, T_I32 };
    bw_rec(w, 2u, 12u, vec, 2u);                 /* 8 <4 x i32> */
    uint64_t arr3[2] = { 3u, T_I32 };
    bw_rec(w, 2u, 11u, arr3, 2u);                /* 9 [3 x i32] */
    uint64_t st2[3] = { 0u, T_I32, T_I32 };
    bw_rec(w, 2u, 18u, st2, 3u);                 /* 10 { i32, i32 } */
    uint64_t zp1[1] = { 1u };
    bw_rec(w, 2u, 25u, zp1, 1u);                 /* 11 opaque ptr as1 */
    uint64_t p32a0[2] = { T_I32, 0u };
    bw_rec(w, 2u, 8u, p32a0, 2u);                /* 12 ptr as0 to i32 */
    uint64_t p32a1[2] = { T_I32, 1u };
    bw_rec(w, 2u, 8u, p32a1, 2u);                /* 13 ptr as1 to i32 */
    uint64_t p8a0[2] = { T_I8, 0u };
    bw_rec(w, 2u, 8u, p8a0, 2u);                 /* 14 ptr as0 to i8 */
    uint64_t iw1[1] = { 1u };
    bw_rec(w, 2u, 7u, iw1, 1u);                  /* 15 i1 */
    uint64_t a1v[2] = { 1u, T_VEC4I };
    bw_rec(w, 2u, 11u, a1v, 2u);                 /* 16 [1 x <4 x i32>] */
    uint64_t a49[2] = { 49u, T_I32 };
    bw_rec(w, 2u, 11u, a49, 2u);                 /* 17 [49 x i32] */
    uint64_t a48[2] = { 48u, T_I32 };
    bw_rec(w, 2u, 11u, a48, 2u);                 /* 18 [48 x i32] */
    bw_rec(w, 2u, 5u, NULL, 0u);                 /* 19 label */
    bw_end_block(w, tb);
}

static void emit_fn_record(bw_t *w, unsigned mw)
{
    uint64_t f[21];
    memset(f, 0, sizeof f);
    f[0] = 0u; f[1] = 6u; f[2] = T_FN; f[4] = 0u; f[5] = 0u;
    bw_rec(w, mw, 8u, f, 21u);
}

static void emit_const_block(bw_t *w, const fixture_t *fx, unsigned mw)
{
    const unsigned cw = 3u; /* local abbreviation id 4 is only reachable in width 3 */
    blk_t cb = bw_begin_block(w, mw, 11u, cw);
    int start = 0;
    if (fx->blob_const) {
        bw_def_begin(w, cw, 2u);
        bw_def_literal(w, 4u);
        bw_def_blob(w);
    }
    /* Default metadata-referenced module constant: value id 1 = i32 0. */
    uint64_t ty[1] = { T_I32 };
    bw_rec(w, cw, 1u, ty, 1u);      /* SETTYPE i32 */
    uint64_t z[1] = { 0u };
    bw_rec(w, cw, 4u, z, 1u);       /* INTEGER 0 */
    for (int i = start; i < fx->nrecs; i++) {
        const cst_rec_t *r = &fx->recs[i];
        if (i == 0 && fx->blob_const) {
            /* Abbreviated record id 4: code 4 literal + blob payload. */
            bw_put(w, 4u, cw);
            bw_vbr(w, 2u, 6u);
            bw_align32(w);
            bw_put(w, 0x5au, 8u);
            bw_put(w, 0xa5u, 8u);
            bw_align32(w);
            continue;
        }
        bw_rec(w, cw, r->code, r->ops, r->nops);
    }
    bw_end_block(w, cb);
}

static void emit_fixture(bw_t *w, const fixture_t *fx)
{
    bw_init(w);
    bw_raw_magic(w);
    const unsigned mw = 2u;
    blk_t mod = bw_begin_block(w, 2u, 8u, mw);
    uint64_t vv[1] = { 2u };
    bw_rec(w, mw, 1u, vv, 1u);
    emit_type_block(w, mw);
    emit_fn_record(w, mw);
    emit_const_block(w, fx, mw);
    {
        blk_t mb = bw_begin_block(w, mw, 15u, 2u);
        bw_rec_chars(w, 2u, 1u, "air.arg_type_name");
        bw_rec_chars(w, 2u, 1u, "uint");
        bw_rec_chars(w, 2u, 1u, "air.arg_name");
        bw_rec_chars(w, 2u, 1u, "x");
        uint64_t vm[2] = { T_I32, 1u };
        bw_rec(w, 2u, 2u, vm, 2u);
        uint64_t vmf[2] = { 1u, 0u };
        bw_rec(w, 2u, 2u, vmf, 2u);
        uint64_t arg[5] = { 5u, 1u, 2u, 3u, 4u };
        bw_rec(w, 2u, 3u, arg, 5u);
        uint64_t in[1] = { 7u };
        bw_rec(w, 2u, 3u, in, 1u);
        bw_rec(w, 2u, 3u, NULL, 0u);
        uint64_t entry[3] = { 6u, 9u, 8u };
        bw_rec(w, 2u, 3u, entry, 3u);
        bw_rec_chars(w, 2u, 4u, "air.kernel");
        uint64_t nr[1] = { 9u };
        bw_rec(w, 2u, 10u, nr, 1u);
        bw_end_block(w, mb);
    }
    {
        blk_t fb = bw_begin_block(w, mw, 12u, 2u);
        uint64_t nb[1] = { 1u };
        bw_rec(w, 2u, 1u, nb, 1u);
        uint64_t rel[1] = { fx->fn_ret_override ? fx->fn_ret_rel : 1u };
        bw_rec(w, 2u, 10u, rel, 1u);
        bw_end_block(w, fb);
    }
    bw_end_block(w, mod);
    {
        blk_t sb = bw_begin_block(w, 2u, 23u, 3u);
        bw_def_begin(w, 3u, 2u);
        bw_def_literal(w, 1u);
        bw_def_blob(w);
        bw_put(w, 4u, 3u);
        bw_vbr(w, 6u, 6u);
        bw_align32(w);
        const char *nm = "kernel";
        for (const char *q = nm; *q; q++) bw_put(w, (uint8_t)*q, 8u);
        bw_align32(w);
        bw_end_block(w, sb);
    }
    if (fx->wrap) {
        static uint8_t tmp[BUF_BYTES];
        const size_t n = w->bit / 8u;
        uint32_t hdr[5] = { 0x0B17C0DEu, 0u, 20u, (uint32_t)n, 0u };
        for (unsigned i = 0; i < 5u; i++) {
            tmp[i * 4u + 0u] = (uint8_t)(hdr[i]);
            tmp[i * 4u + 1u] = (uint8_t)(hdr[i] >> 8);
            tmp[i * 4u + 2u] = (uint8_t)(hdr[i] >> 16);
            tmp[i * 4u + 3u] = (uint8_t)(hdr[i] >> 24);
        }
        memcpy(tmp + 20u, w->buf, n);
        memcpy(w->buf, tmp, n + 20u);
        w->bit = (n + 20u) * 8u;
    }
}

static fixture_t g_fx;
static bw_t g_w;

static void set_i32(fixture_t *fx, int64_t v)
{
    cst_rec_t *r = cst_add(fx, 1u);
    r->ops[0] = T_I32; r->nops = 1u;
    r = cst_add(fx, 4u);
    r->ops[0] = enc_signed(v); r->nops = 1u;
}
static void set_type(fixture_t *fx, uint32_t tid)
{
    cst_rec_t *r = cst_add(fx, 1u);
    r->ops[0] = tid; r->nops = 1u;
}
static void add_int(fixture_t *fx, int64_t v)
{
    cst_rec_t *r = cst_add(fx, 4u);
    r->ops[0] = enc_signed(v); r->nops = 1u;
}
static void add_float(fixture_t *fx, uint64_t bits)
{
    cst_rec_t *r = cst_add(fx, 6u);
    r->ops[0] = bits; r->nops = 1u;
}
static void add_null(fixture_t *fx)
{
    (void)cst_add(fx, 2u);
}
static void add_record0(fixture_t *fx, uint32_t code)
{
    (void)cst_add(fx, code);
}
static cst_rec_t *add_ops(fixture_t *fx, uint32_t code, uint32_t nops)
{
    cst_rec_t *r = cst_add(fx, code);
    r->nops = nops;
    return r;
}

static void expect_ok(fixture_t *fx, nvmtl_air_sem_module_t *mod,
                      nvmtl_air_decode_error_t *err, const char *label)
{
    nvmtl_air_decode_info_t info;
    emit_fixture(&g_w, fx);
    const int rc = decode_buf(&g_w, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                              &info, mod, err);
    g_checks++;
    if (rc != NVMTL_AIR_DECODE_OK) {
        fprintf(stderr, "FAIL %s: rc=%d block=%u rec=%u\n", label, rc,
                err->block_id, err->record_code);
        g_failures++;
    }
}

static void expect_fail(fixture_t *fx, int want, uint32_t want_block,
                        uint32_t want_rec, const char *label)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    emit_fixture(&g_w, fx);
    const int rc = decode_buf(&g_w, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                              &info, &mod, &err);
    g_checks++;
    if (rc != want || err.block_id != want_block ||
        err.record_code != want_rec) {
        fprintf(stderr,
                "FAIL %s: rc=%d (want %d) block=%u rec=%u (want %u/%u)\n",
                label, rc, want, err.block_id, err.record_code,
                want_block, want_rec);
        g_failures++;
    }
    /* Failed decode never commits partial module state. */
    CHECK_EQ(mod.value_count, 0u);
    CHECK_EQ(mod.const_count, 0u);
}

static void test_legal_scalars(void)
{
    fixture_t *fx = &g_fx;
    memset(fx, 0, sizeof *fx);
    set_type(fx, T_I32); add_int(fx, -5);   /* idx1 id2 */
    add_int(fx, 42);                        /* idx2 id3 */
    set_type(fx, T_I1); add_int(fx, -1);    /* idx3 id4: i1 all-ones bit pattern */
    add_int(fx, 0);                         /* idx4 id5 */
    set_type(fx, T_I64); add_int(fx, INT64_MIN); /* idx5 id6 */
    add_int(fx, INT64_MAX);                 /* idx6 id7 */
    add_int(fx, -1);                        /* idx7 id8 */
    set_type(fx, T_I8); add_int(fx, -128);  /* idx8 id9 */
    add_int(fx, 127);                       /* idx9 id10 */
    set_type(fx, T_F32); add_float(fx, 0x3F800000ull); /* idx10 id11 */
    add_float(fx, 0x80000000ull);           /* -0.0 idx11 id12 */
    add_float(fx, 0x7FC00000ull);           /* NaN pattern idx12 id13 */
    add_float(fx, 0x7F800000ull);           /* +inf idx13 id14 */
    add_float(fx, 0x00000001ull);           /* subnormal idx14 id15 */
    set_type(fx, T_F16); add_float(fx, 0x3C00ull); /* idx15 id16 */
    add_float(fx, 0x8000ull);               /* -0.0 f16 idx16 id17 */
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    expect_ok(fx, &mod, &err, "legal scalar constants");
    CHECK_EQ(mod.const_count, 17u);
    CHECK_EQ(mod.value_count, 18u); /* function id0 + 17 constants */
    CHECK_EQ(mod.constants[0].kind, NVMTL_AIR_SEM_CONST_INTEGER);
    CHECK_EQ(mod.constants[0].type_id, T_I32);
    CHECK_EQ(mod.constants[0].bits, 0u);
    CHECK_EQ(mod.constants[0].signed_value, 0);
    CHECK_EQ(mod.constants[0].executable, 1u);
    CHECK_EQ(mod.constants[0].record_code, 4u);
    CHECK_EQ(mod.constants[1].value_id, 2u);
    CHECK_EQ(mod.constants[1].bits, (uint64_t)(-5) & 0xFFFFFFFFull);
    CHECK_EQ(mod.constants[1].signed_value, -5);
    CHECK_EQ(mod.constants[2].signed_value, 42);
    CHECK_EQ(mod.constants[3].bit_width, 1u);
    CHECK_EQ(mod.constants[3].bits, 1u);
    CHECK_EQ(mod.constants[5].bit_width, 64u);
    CHECK_EQ(mod.constants[5].bits, (uint64_t)INT64_MIN);
    CHECK_EQ(mod.constants[5].signed_value, INT64_MIN);
    CHECK_EQ(mod.constants[6].bits, (uint64_t)INT64_MAX);
    CHECK_EQ(mod.constants[6].signed_value, INT64_MAX);
    CHECK_EQ(mod.constants[8].bit_width, 8u);
    CHECK_EQ(mod.constants[8].bits, 0x80ull);
    CHECK_EQ(mod.constants[8].signed_value, -128);
    CHECK_EQ(mod.constants[10].kind, NVMTL_AIR_SEM_CONST_FLOAT);
    CHECK_EQ(mod.constants[10].bits, 0x3F800000ull);
    CHECK_EQ(mod.constants[11].bits, 0x80000000ull);
    CHECK_EQ(mod.constants[12].bits, 0x7FC00000ull);
    CHECK_EQ(mod.constants[15].bit_width, 16u);
    CHECK_EQ(mod.constants[15].bits, 0x3C00ull);
    for (uint32_t i = 0; i < mod.const_count; i++) {
        CHECK_EQ(mod.constants[i].executable, 1u);
        CHECK_EQ(mod.constants[i].value_id, i + 1u);
        CHECK_EQ(mod.values[i + 1u].kind, NVMTL_AIR_SEM_VALUE_CONSTANT);
        CHECK_EQ(mod.values[i + 1u].index, i);
    }
    /* Shared value numbering: return module constant id 1 (i32 0). */
    fx->fn_ret_override = 1;
    fx->fn_ret_rel = (2u + mod.const_count) - 1u;
    expect_ok(fx, &mod, &err, "return module constant");
    CHECK_EQ(mod.functions[0].return_const_index, 0u);
    CHECK_EQ(mod.functions[0].return_value_id, 1u);
    CHECK_EQ(mod.functions[0].return_bits, 0u);
}

static void test_zero_aggregate_data(void)
{
    fixture_t *fx = &g_fx;
    memset(fx, 0, sizeof *fx);
    /* id1 default i32 0 */
    cst_rec_t *r = cst_add(fx, 1u); r->ops[0] = T_I32; r->nops = 1u;
    add_null(fx); /* idx1 id2: i32 zero */
    add_int(fx, 7); /* idx2 id3 */
    set_type(fx, T_VEC4I);
    r = add_ops(fx, 7u, 4u);
    r->ops[0] = 1u; r->ops[1] = 2u; r->ops[2] = 3u; r->ops[3] = 2u;
    /* idx3 id4: vector aggregate from absolute ids [id1,id2,id3,id2] */
    r = add_ops(fx, 22u, 4u);
    r->ops[0] = 1u; r->ops[1] = 2u; r->ops[2] = 3u; r->ops[3] = 4u;
    /* idx4 id5: vector DATA raw bits */
    set_type(fx, T_ARR3I);
    r = add_ops(fx, 7u, 3u);
    r->ops[0] = 1u; r->ops[1] = 2u; r->ops[2] = 3u;
    /* idx5 id6: array aggregate keeps absolute ids */
    r = add_ops(fx, 22u, 3u);
    r->ops[0] = 10u; r->ops[1] = 20u; r->ops[2] = 30u;
    /* idx6 id7: array DATA raw bits */
    set_type(fx, T_STRUCT2);
    r = add_ops(fx, 7u, 2u);
    r->ops[0] = 1u; r->ops[1] = 3u;
    /* idx7 id8: struct aggregate */
    add_null(fx); /* idx8 id9: struct zero */
    set_type(fx, T_VEC4I); add_null(fx); /* idx9 id10: vector zero */
    set_type(fx, T_PTR0); add_null(fx); /* idx10 id11: pointer zero */
    set_type(fx, T_ARR1VEC);
    r = add_ops(fx, 7u, 1u); r->ops[0] = 4u; /* idx11 id12: nested agg -> id4 */
    set_type(fx, T_ARR48I);
    r = add_ops(fx, 7u, 48u);
    for (int i = 0; i < 48; i++) r->ops[i] = 1u; /* idx12 id13: 48-element budget */
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    expect_ok(fx, &mod, &err, "zero/aggregate/data constants");
    CHECK_EQ(mod.const_count, 13u);
    /* Vector aggregate resolves element bits. */
    CHECK_EQ(mod.constants[3].kind, NVMTL_AIR_SEM_CONST_VECTOR);
    CHECK_EQ(mod.constants[3].elem_type, T_I32);
    CHECK_EQ(mod.constants[3].elem_count, 4u);
    CHECK_EQ(mod.constants[3].bit_width, 128u);
    CHECK_EQ(mod.constants[3].elem_bits[0], 0u);
    CHECK_EQ(mod.constants[3].elem_bits[1], 0u);
    CHECK_EQ(mod.constants[3].elem_bits[2], 7u);
    CHECK_EQ(mod.constants[3].elem_bits[3], 0u);
    CHECK_EQ(mod.constants[3].executable, 1u);
    /* Vector DATA raw bits. */
    CHECK_EQ(mod.constants[4].kind, NVMTL_AIR_SEM_CONST_VECTOR);
    CHECK_EQ(mod.constants[4].elem_bits[0], 1u);
    CHECK_EQ(mod.constants[4].elem_bits[3], 4u);
    /* Array aggregate keeps absolute ids; DATA keeps bits. */
    CHECK_EQ(mod.constants[5].kind, NVMTL_AIR_SEM_CONST_AGGREGATE);
    CHECK_EQ(mod.constants[5].elem_type, T_I32);
    CHECK_EQ(mod.constants[5].elem_count, 3u);
    CHECK_EQ(mod.constants[5].elem_bits[0], 1u);
    CHECK_EQ(mod.constants[5].elem_bits[1], 2u);
    CHECK_EQ(mod.constants[5].elem_bits[2], 3u);
    CHECK_EQ(mod.constants[5].executable, 1u);
    CHECK_EQ(mod.constants[6].kind, NVMTL_AIR_SEM_CONST_DATA);
    CHECK_EQ(mod.constants[6].elem_bits[0], 10u);
    CHECK_EQ(mod.constants[6].elem_bits[2], 30u);
    CHECK_EQ(mod.constants[6].bit_width, 96u);
    /* Struct aggregate/zero and vector/pointer zero. */
    CHECK_EQ(mod.constants[7].kind, NVMTL_AIR_SEM_CONST_AGGREGATE);
    CHECK_EQ(mod.constants[7].elem_count, 2u);
    CHECK_EQ(mod.constants[7].elem_bits[1], 3u);
    CHECK_EQ(mod.constants[8].kind, NVMTL_AIR_SEM_CONST_NULL);
    CHECK_EQ(mod.constants[8].bit_width, 64u);
    CHECK_EQ(mod.constants[9].kind, NVMTL_AIR_SEM_CONST_NULL);
    CHECK_EQ(mod.constants[9].bit_width, 128u);
    CHECK_EQ(mod.constants[10].kind, NVMTL_AIR_SEM_CONST_NULL);
    CHECK_EQ(mod.constants[10].bits, 0u);
    /* Nested aggregate referencing prior aggregate id 4. */
    CHECK_EQ(mod.constants[11].kind, NVMTL_AIR_SEM_CONST_AGGREGATE);
    CHECK_EQ(mod.constants[11].elem_type, T_VEC4I);
    CHECK_EQ(mod.constants[11].elem_bits[0], 4u);
    CHECK_EQ(mod.constants[11].executable, 1u);
    CHECK_EQ(mod.constants[12].elem_count, 48u);
    CHECK_EQ(mod.constants[12].bit_width, 48u * 32u);
    CHECK_EQ(mod.constants[12].executable, 1u);
}

static void test_undef_poison_cast(void)
{
    fixture_t *fx = &g_fx;
    memset(fx, 0, sizeof *fx);
    /* id1 default i32 0 */
    cst_rec_t *r = cst_add(fx, 1u); r->ops[0] = T_I32; r->nops = 1u;
    add_record0(fx, 3u);  /* idx1 id2: UNDEF i32 */
    add_record0(fx, 26u); /* idx2 id3: POISON i32 */
    set_type(fx, T_VEC4I);
    r = add_ops(fx, 7u, 4u);
    r->ops[0] = 1u; r->ops[1] = 2u; r->ops[2] = 3u; r->ops[3] = 1u;
    /* idx3 id4: aggregate referencing UNDEF/POISON -> executable 0 */
    set_type(fx, T_PTR_I32_0);
    add_null(fx); /* idx4 id5: ptr null constant */
    set_type(fx, T_PTR_I8_0);
    r = add_ops(fx, 11u, 3u);
    r->ops[0] = 11u; r->ops[1] = T_PTR_I32_0; r->ops[2] = 5u;
    /* idx5 id6: bitcast cast (addrspace equal), accepted non-exec */
    set_type(fx, T_PTR_I32_1);
    r = add_ops(fx, 11u, 3u);
    r->ops[0] = 12u; r->ops[1] = T_PTR_I32_0; r->ops[2] = 5u;
    /* idx6 id7: addrspacecast, accepted non-exec */
    set_type(fx, T_PTR_I32_0);
    add_record0(fx, 3u); /* idx7 id8: ptr UNDEF */
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    expect_ok(fx, &mod, &err, "undef/poison/cast constants");
    CHECK_EQ(mod.const_count, 8u);
    CHECK_EQ(mod.constants[1].kind, NVMTL_AIR_SEM_CONST_UNDEF);
    CHECK_EQ(mod.constants[1].executable, 0u);
    CHECK_EQ(mod.constants[1].bits, 0u);
    CHECK_EQ(mod.constants[1].signed_value, 0);
    CHECK_EQ(mod.constants[1].record_code, 3u);
    CHECK_EQ(mod.constants[2].kind, NVMTL_AIR_SEM_CONST_POISON);
    CHECK_EQ(mod.constants[2].executable, 0u);
    CHECK_EQ(mod.constants[2].bits, 0u);
    CHECK_EQ(mod.constants[2].record_code, 26u);
    CHECK(mod.constants[1].kind != NVMTL_AIR_SEM_CONST_NULL);
    CHECK(mod.constants[2].kind != NVMTL_AIR_SEM_CONST_NULL);
    CHECK_EQ(mod.constants[3].kind, NVMTL_AIR_SEM_CONST_VECTOR);
    CHECK_EQ(mod.constants[3].executable, 0u);
    CHECK_EQ(mod.constants[5].kind, NVMTL_AIR_SEM_CONST_CAST);
    CHECK_EQ(mod.constants[5].executable, 0u);
    CHECK_EQ(mod.constants[5].bits, 0u);
    CHECK_EQ(mod.constants[5].cast_opcode, 11u);
    CHECK_EQ(mod.constants[5].source_type_id, T_PTR_I32_0);
    CHECK_EQ(mod.constants[5].source_value_id, 5u);
    CHECK_EQ(mod.constants[5].record_code, 11u);
    CHECK_EQ(mod.constants[6].kind, NVMTL_AIR_SEM_CONST_CAST);
    CHECK_EQ(mod.constants[6].cast_opcode, 12u);
    CHECK_EQ(mod.constants[6].executable, 0u);
    CHECK_EQ(mod.constants[7].kind, NVMTL_AIR_SEM_CONST_UNDEF);
    CHECK_EQ(mod.constants[7].executable, 0u);
    CHECK_EQ(mod.constants[7].type_id, T_PTR_I32_0);
    /* UNDEF/POISON cannot be returned as executable constants. */
    fx->fn_ret_override = 1;
    fx->fn_ret_rel = (2u + mod.const_count) - 2u; /* id2 UNDEF i32 */
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 10u,
                "return UNDEF constant");
    fx->fn_ret_rel = (2u + mod.const_count) - 3u; /* id3 POISON i32 */
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 10u,
                "return POISON constant");
    /* Non-executable vector constant cannot be returned. */
    fx->fn_ret_rel = (2u + mod.const_count) - 4u; /* id4 vector non-exec */
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 10u,
                "return non-exec aggregate constant");
}

static void test_negative_cases(void)
{
    fixture_t *fx = &g_fx;
    nvmtl_air_decode_info_t info;
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;

    /* Wrong type records. */
    memset(fx, 0, sizeof *fx);
    set_type(fx, T_F32); add_int(fx, 1);
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 4u,
                "integer record under float type");

    memset(fx, 0, sizeof *fx);
    set_type(fx, T_I32); add_float(fx, 0x3F800000ull);
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 6u,
                "float record under integer type");

    memset(fx, 0, sizeof *fx);
    set_type(fx, T_VOID);
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 1u,
                "SETTYPE void");

    memset(fx, 0, sizeof *fx);
    set_type(fx, 99u);
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 1u,
                "SETTYPE out-of-range type id");

    memset(fx, 0, sizeof *fx);
    set_type(fx, T_LABEL);
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 1u,
                "SETTYPE label type");

    /* Wrong aggregate shape / types / self / forward / cycle / out-of-range. */
    memset(fx, 0, sizeof *fx);
    set_type(fx, T_VEC4I);
    { cst_rec_t *r = add_ops(fx, 7u, 3u);
      r->ops[0] = 1u; r->ops[1] = 1u; r->ops[2] = 1u; }
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_MALFORMED, 11u, 7u,
                "aggregate wrong element count");

    memset(fx, 0, sizeof *fx);
    set_type(fx, T_F32); add_float(fx, 0x3F800000ull); /* id2 f32 */
    set_type(fx, T_VEC4I);
    { cst_rec_t *r = add_ops(fx, 7u, 4u);
      r->ops[0] = 1u; r->ops[1] = 2u; r->ops[2] = 1u; r->ops[3] = 1u; }
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 7u,
                "aggregate wrong element type");

    memset(fx, 0, sizeof *fx);
    set_type(fx, T_VEC4I);
    { cst_rec_t *r = add_ops(fx, 7u, 4u);
      r->ops[0] = 1u; r->ops[1] = 1u; r->ops[2] = 1u; r->ops[3] = 2u; }
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 7u,
                "aggregate self/cycle reference");

    memset(fx, 0, sizeof *fx);
    set_type(fx, T_VEC4I);
    { cst_rec_t *r = add_ops(fx, 7u, 4u);
      r->ops[0] = 1u; r->ops[1] = 1u; r->ops[2] = 1u; r->ops[3] = 999u; }
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 7u,
                "aggregate out-of-range reference");

    memset(fx, 0, sizeof *fx);
    set_type(fx, T_VEC4I);
    { cst_rec_t *r = add_ops(fx, 7u, 4u);
      r->ops[0] = 1u; r->ops[1] = 1u; r->ops[2] = 1u;
      r->ops[3] = 0x100000000ull; }
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 7u,
                "aggregate operand overflow");

    /* Overflow scalar operands and malformed arity. */
    memset(fx, 0, sizeof *fx);
    set_type(fx, T_I8); add_int(fx, 200);
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_MALFORMED, 11u, 4u,
                "i8 integer out of range");

    memset(fx, 0, sizeof *fx);
    set_type(fx, T_F32); add_float(fx, 0x100000000ull);
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_MALFORMED, 11u, 6u,
                "f32 operand overflow");

    memset(fx, 0, sizeof *fx);
    set_type(fx, T_I32);
    { cst_rec_t *r = add_ops(fx, 4u, 2u); r->ops[0] = 1u; r->ops[1] = 2u; }
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_MALFORMED, 11u, 4u,
                "integer wrong arity");

    memset(fx, 0, sizeof *fx);
    set_type(fx, T_VEC4I);
    { cst_rec_t *r = add_ops(fx, 22u, 4u);
      r->ops[0] = 1u; r->ops[1] = 1u; r->ops[2] = 1u;
      r->ops[3] = 0x100000000ull; }
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_MALFORMED, 11u, 22u,
                "data integer operand overflow");

    memset(fx, 0, sizeof *fx);
    set_type(fx, T_VEC4I);
    { cst_rec_t *r = add_ops(fx, 22u, 3u);
      r->ops[0] = 1u; r->ops[1] = 2u; r->ops[2] = 3u; }
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_MALFORMED, 11u, 22u,
                "data wrong lane count");

    memset(fx, 0, sizeof *fx);
    set_type(fx, T_I32);
    { cst_rec_t *r = add_ops(fx, 22u, 1u); r->ops[0] = 1u; }
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 22u,
                "data on scalar type");

    /* CE_CAST negatives: addrspace mismatch, undef/poison operand, overflow. */
    memset(fx, 0, sizeof *fx);
    set_type(fx, T_PTR_I32_0); add_null(fx); /* id2 ptr null */
    set_type(fx, T_PTR_I32_1);
    { cst_rec_t *r = add_ops(fx, 11u, 3u);
      r->ops[0] = 11u; r->ops[1] = T_PTR_I32_0; r->ops[2] = 2u; }
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 11u, 11u,
                "bitcast addrspace mismatch");

    memset(fx, 0, sizeof *fx);
    set_type(fx, T_PTR_I32_0); add_record0(fx, 3u); /* id2 ptr undef */
    set_type(fx, T_PTR_I8_0);
    { cst_rec_t *r = add_ops(fx, 11u, 3u);
      r->ops[0] = 11u; r->ops[1] = T_PTR_I32_0; r->ops[2] = 2u; }
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 11u,
                "cast UNDEF operand");

    memset(fx, 0, sizeof *fx);
    set_type(fx, T_PTR_I32_0); add_null(fx);
    set_type(fx, T_PTR_I8_0);
    { cst_rec_t *r = add_ops(fx, 11u, 3u);
      r->ops[0] = 11u; r->ops[1] = T_PTR_I32_0;
      r->ops[2] = 0x100000000ull; }
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 11u,
                "cast value overflow");

    /* UNDEF/POISON malformed operands. */
    memset(fx, 0, sizeof *fx);
    set_type(fx, T_I32);
    { cst_rec_t *r = add_ops(fx, 3u, 1u); r->ops[0] = 0u; }
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_MALFORMED, 11u, 3u,
                "UNDEF with operand");
    memset(fx, 0, sizeof *fx);
    set_type(fx, T_I32);
    { cst_rec_t *r = add_ops(fx, 26u, 1u); r->ops[0] = 0u; }
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_MALFORMED, 11u, 26u,
                "POISON with operand");

    /* Unsupported semantic / unknown records. */
    memset(fx, 0, sizeof *fx);
    set_type(fx, T_I32);
    cst_add(fx, 5u); /* WIDE_INTEGER */
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 11u, 5u,
                "wide integer constant code");
    memset(fx, 0, sizeof *fx);
    set_type(fx, T_I32);
    { cst_rec_t *r = add_ops(fx, 20u, 1u); r->ops[0] = 1u; }
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_MALFORMED, 11u, 20u,
                "malformed GEP constant expression shape");
    memset(fx, 0, sizeof *fx);
    set_type(fx, T_I32);
    cst_add(fx, 99u);
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, 11u, 99u,
                "unknown constant record code");

    /* Budgets: 49-element array, 33rd SETTYPE, 256-constant budget. */
    memset(fx, 0, sizeof *fx);
    set_type(fx, T_ARR49I);
    { cst_rec_t *r = add_ops(fx, 7u, 49u);
      for (int i = 0; i < 49; i++) r->ops[i] = 1u; }
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 11u, 7u,
                "aggregate over 48-element budget");

    memset(fx, 0, sizeof *fx);
    for (int i = 0; i < 32; i++) set_type(fx, T_I32);
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 11u, 1u,
                "SETTYPE over 32-record budget");

    memset(fx, 0, sizeof *fx);
    for (int i = 0; i < (int)NVMTL_AIR_SEM_MAX_CONSTANTS; i++)
        add_int(fx, (int64_t)(i & 0x7f));
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 11u, 4u,
                "module constant budget");

    /* Blob payload constant record. */
    memset(fx, 0, sizeof *fx);
    fx->blob_const = 1;
    (void)cst_add(fx, 0u); /* selects the abbreviated blob record emitter */
    expect_fail(fx, NVMTL_AIR_DECODE_ERR_MALFORMED, 11u, 4u,
                "blob constant payload");

    /* Truncated inputs never succeed or commit partial module state. */
    memset(fx, 0, sizeof *fx);
    set_i32(fx, 7);
    set_i32(fx, -9);
    emit_fixture(&g_w, fx);
    const size_t full = g_w.bit / 8u;
    int trunc_rejected = 0;
    for (size_t cut = full - 1u; cut + 32u >= full && cut > 0u; cut--) {
        const int rc = nvmtl_air_decode_semantic_ex(
            g_w.buf, cut, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
            &info, &mod, &err);
        g_checks++;
        if (rc == NVMTL_AIR_DECODE_OK) {
            fprintf(stderr, "FAIL truncated input accepted at %zu bytes\n", cut);
            g_failures++;
        } else {
            trunc_rejected++;
        }
        CHECK_EQ(mod.value_count, 0u);
        CHECK_EQ(mod.const_count, 0u);
    }
    CHECK(trunc_rejected > 0);
}

int main(void)
{
    test_legal_scalars();
    test_zero_aggregate_data();
    test_undef_poison_cast();
    test_negative_cases();
    if (g_failures) {
        fprintf(stderr, "test_item357_air_module_constants: %d failure(s) / %d checks\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_item357_air_module_constants: OK (%d checks; default module-level "
           "block 11 via Item 347 decoder; CPU-only)\n", g_checks);
    return 0;
}
