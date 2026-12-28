/*
 * NullArc - Item 375 AIR function-local CONSTANTS_BLOCK (block 11 inside
 * FUNCTION block 12) non-executable UNDEF / POISON and reference-closure tests.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hand-authored LLVM bitstream fixtures (no LLVM code or tools). Every fixture
 * reproduces the real record shapes measured on the fixed 187-entry corpus for
 * function-local block 11: zero-operand record 3 (UNDEF) under an i32 SETTYPE,
 * zero-operand record 26 (POISON) under a vector SETTYPE, and vector AGGREGATE
 * records (record 7) referencing prior absolute value ids. Covers strict
 * non-executable representation, function-local value numbering lifecycle,
 * exact element type matching, reference closure across module/declaration/
 * function/argument scopes, block boundaries, budget rejection, unknown
 * semantics/record 55 preservation, truncation/overflow and no partial publish.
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
    for (uint32_t i = 0; i < n; i++) bw_vbr(w, (unsigned char)s[i], 6u);
}
static void bw_def_begin(bw_t *w, unsigned width, uint32_t nops)
{
    bw_put(w, 2u, width);
    bw_vbr(w, nops, 5u);
}
static void bw_def_literal(bw_t *w, uint64_t v) { bw_put(w, 1u, 1u); bw_vbr(w, v, 8u); }
static void bw_def_blob(bw_t *w) { bw_put(w, 0u, 1u); bw_put(w, 5u, 3u); }

typedef struct {
    uint32_t code;
    uint32_t nops;
    uint64_t ops[8];
} fc_rec_t;

typedef struct {
    int with_fv;          /* add float/vector types (needs FLOAT_VECTOR flag) */
    int with_decl;        /* emit one isproto=1 function declaration first */
    int nmconst;          /* module i32 constants, >= 1; first is 0 for md arg */
    int mconst_undef_at;  /* 1-based module constant replaced by UNDEF, 0 none */
    const fc_rec_t *frecs;/* function-local block 11 records */
    int nfrecs;
    int include_fc;       /* emit the nested function-local block 11 */
    uint32_t extra_code;  /* function block record emitted after constants */
    uint32_t extra_nops;
    uint64_t extra_ops[4];
    int emit_ret;
    uint64_t ret_rel;
    int overflow_ops_code;/* if nonzero, emit this code with 65 operands */
} spec_t;

static void emit_type_block(bw_t *w, int with_fv)
{
    blk_t b = bw_begin_block(w, 2u, 17u, 2u);
    uint64_t ne[1] = { (uint64_t)(with_fv ? 8u : 5u) };
    bw_rec(w, 2u, 1u, ne, 1u);
    bw_rec(w, 2u, 2u, NULL, 0u);            /* type 0: void */
    { uint64_t z[1] = { 0u }; bw_rec(w, 2u, 25u, z, 1u); } /* type 1: ptr */
    { uint64_t iw[1] = { 32u }; bw_rec(w, 2u, 7u, iw, 1u); } /* type 2: i32 */
    { uint64_t ft[3] = { 0u, 2u, 2u }; bw_rec(w, 2u, 21u, ft, 3u); } /* 3 */
    { uint64_t ft[3] = { 0u, 0u, 2u }; bw_rec(w, 2u, 21u, ft, 3u); } /* 4 */
    if (with_fv) {
        bw_rec(w, 2u, 3u, NULL, 0u);         /* type 5: float */
        { uint64_t v[2] = { 4u, 2u }; bw_rec(w, 2u, 12u, v, 2u); } /* 6 vec4 i32 */
        { uint64_t v[2] = { 4u, 5u }; bw_rec(w, 2u, 12u, v, 2u); } /* 7 vec4 f32 */
    }
    bw_end_block(w, b);
}

static void emit_metadata_block(bw_t *w, uint64_t mconst_vid, uint64_t fn_vid)
{
    blk_t b = bw_begin_block(w, 2u, 15u, 2u);
    bw_rec_chars(w, 2u, 1u, "air.arg_type_name");
    bw_rec_chars(w, 2u, 1u, "uint");
    bw_rec_chars(w, 2u, 1u, "air.arg_name");
    bw_rec_chars(w, 2u, 1u, "x");
    { uint64_t o[2] = { 2u, mconst_vid }; bw_rec(w, 2u, 2u, o, 2u); }
    { uint64_t o[2] = { 1u, fn_vid }; bw_rec(w, 2u, 2u, o, 2u); }
    { uint64_t o[5] = { 5u, 1u, 2u, 3u, 4u }; bw_rec(w, 2u, 3u, o, 5u); }
    { uint64_t o[1] = { 7u }; bw_rec(w, 2u, 3u, o, 1u); }
    bw_rec(w, 2u, 3u, NULL, 0u);
    { uint64_t o[3] = { 6u, 9u, 8u }; bw_rec(w, 2u, 3u, o, 3u); }
    bw_rec_chars(w, 2u, 4u, "air.kernel");
    { uint64_t o[1] = { 9u }; bw_rec(w, 2u, 10u, o, 1u); }
    bw_end_block(w, b);
}

static void emit_function_record(bw_t *w, int isproto)
{
    uint64_t ops[19];
    memset(ops, 0, sizeof ops);
    ops[0] = 0u;
    ops[1] = 6u;              /* "kernel" */
    ops[2] = 3u;              /* function type i32(i32) */
    ops[4] = (uint64_t)isproto;
    ops[5] = 0u;              /* external */
    bw_rec(w, 2u, 8u, ops, 19u);
}

static void emit_strtab_block(bw_t *w, const char *name)
{
    blk_t b = bw_begin_block(w, 2u, 23u, 3u);
    bw_def_begin(w, 3u, 2u);
    bw_def_literal(w, 1u);
    bw_def_blob(w);
    const size_t n = strlen(name);
    bw_put(w, 4u, 3u);
    bw_vbr(w, (uint64_t)n, 6u);
    bw_align32(w);
    for (size_t i = 0; i < n; i++) bw_put(w, (unsigned char)name[i], 8u);
    bw_align32(w);
    bw_end_block(w, b);
}

static uint64_t enc_signed(int64_t v)
{
    return (v >= 0) ? ((uint64_t)v << 1) : (((uint64_t)(-v) << 1) | 1u);
}

static void emit_module_const_block(bw_t *w, const spec_t *s)
{
    blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
    uint64_t ty[1] = { 2u };
    bw_rec(w, 2u, 1u, ty, 1u);              /* SETTYPE i32 */
    for (int i = 0; i < s->nmconst; i++) {
        if (s->mconst_undef_at == i + 1) {
            bw_rec(w, 2u, 3u, NULL, 0u);    /* UNDEF */
        } else {
            const uint64_t iv[1] = { enc_signed(i == 0 ? 0 : i) };
            bw_rec(w, 2u, 4u, iv, 1u);      /* INTEGER 0,1,2... */
        }
    }
    bw_end_block(w, cb);
}

static void build_fixture(bw_t *w, const spec_t *s)
{
    bw_init(w);
    bw_raw_magic(w);
    blk_t mod = bw_begin_block(w, 2u, 8u, 2u);
    { uint64_t v[1] = { 2u }; bw_rec(w, 2u, 1u, v, 1u); }
    bw_rec_chars(w, 2u, 2u, "air64-apple-macosx15.0.0");
    emit_type_block(w, s->with_fv);
    if (s->with_decl) emit_function_record(w, 1);
    emit_function_record(w, 0);
    const uint32_t fn_values = s->with_decl ? 2u : 1u;
    emit_module_const_block(w, s);
    emit_metadata_block(w, fn_values, s->with_decl ? 1u : 0u);

    blk_t fb = bw_begin_block(w, 2u, 12u, 2u);
    { uint64_t nb[1] = { 1u }; bw_rec(w, 2u, 1u, nb, 1u); }
    if (s->include_fc) {
        blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
        for (int i = 0; i < s->nfrecs; i++)
            bw_rec(w, 2u, s->frecs[i].code, s->frecs[i].ops,
                   s->frecs[i].nops);
        if (s->overflow_ops_code) {
            uint64_t big[65];
            memset(big, 0, sizeof big);
            bw_rec(w, 2u, s->overflow_ops_code, big, 65u);
        }
        bw_end_block(w, cb);
    }
    if (s->extra_code)
        bw_rec(w, 2u, s->extra_code, s->extra_ops, s->extra_nops);
    if (s->emit_ret) {
        const uint64_t rel = s->ret_rel;
        bw_rec(w, 2u, 10u, &rel, 1u);
    }
    bw_end_block(w, fb);
    bw_end_block(w, mod);
    emit_strtab_block(w, "kernel");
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

static void expect_fail(const spec_t *s, uint32_t flags, int want_status,
                        uint32_t want_block, uint32_t want_record,
                        const char *label)
{
    bw_t w;
    build_fixture(&w, s);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
    if (!mod) { g_failures++; return; }
    memset(mod, 0xA5, sizeof *mod);
    const int rc = nvmtl_air_decode_semantic_ex(w.buf, w.bit / 8u, flags,
                                                &info, mod, &err);
    g_checks++;
    if (rc != want_status) {
        fprintf(stderr, "FAIL %s: rc=%d (%s) expected %d (%s)\n", label, rc,
                nvmtl_air_decode_status_str(rc), want_status,
                nvmtl_air_decode_status_str(want_status));
        g_failures++;
    }
    g_checks++;
    if (err.status != want_status || err.block_id != want_block ||
        err.record_code != want_record) {
        fprintf(stderr, "FAIL %s: err status=%d block=%u record=%u; "
                "expected %d/%u/%u\n", label, err.status, err.block_id,
                err.record_code, want_status, want_block, want_record);
        g_failures++;
    }
    check_module_zero(mod, label);
    free(mod);
}

static void expect_ok(const bw_t *w, uint32_t flags, nvmtl_air_sem_module_t *mod,
                      const char *label)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    const int rc = decode_fx(w, flags, &info, mod, &err);
    g_checks++;
    if (rc != NVMTL_AIR_DECODE_OK) {
        fprintf(stderr, "FAIL %s: rc=%d (%s) block=%u record=%u bit=%zu\n",
                label, rc, nvmtl_air_decode_status_str(rc), err.block_id,
                err.record_code, err.bit_offset);
        g_failures++;
    }
}

static const fc_rec_t k_fc_undef_poison_int42[] = {
    { 1u, 1u, { 2u } },   /* SETTYPE i32 */
    { 3u, 0u, { 0u } },   /* UNDEF */
    { 26u, 0u, { 0u } },  /* POISON */
    { 1u, 1u, { 2u } },   /* SETTYPE i32 */
    { 4u, 1u, { 84u } },  /* INTEGER 42 */
};

static void test_positive_undef_poison(void)
{
    spec_t s;
    bw_t w;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
    if (!mod) { g_failures++; return; }
    memset(&s, 0, sizeof s);
    s.nmconst = 1;
    s.include_fc = 1;
    s.frecs = k_fc_undef_poison_int42;
    s.nfrecs = 5;
    s.emit_ret = 1;
    s.ret_rel = 1u;
    build_fixture(&w, &s);
    expect_ok(&w, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, mod,
              "function UNDEF/POISON i32 real shape");
    CHECK_EQ(mod->const_count, 4u);
    CHECK_EQ(mod->constants[0].kind, NVMTL_AIR_SEM_CONST_INTEGER);
    CHECK_EQ(mod->constants[0].value_id, 1u);
    CHECK_EQ(mod->constants[1].kind, NVMTL_AIR_SEM_CONST_UNDEF);
    CHECK_EQ(mod->constants[1].type_id, 2u);
    CHECK_EQ(mod->constants[1].bit_width, 32u);
    CHECK_EQ(mod->constants[1].bits, 0u);
    CHECK_EQ(mod->constants[1].signed_value, 0);
    CHECK_EQ(mod->constants[1].executable, 0u);
    CHECK_EQ(mod->constants[1].record_code, 3u);
    CHECK_EQ(mod->constants[1].value_id, 3u);
    CHECK_EQ(mod->constants[2].kind, NVMTL_AIR_SEM_CONST_POISON);
    CHECK_EQ(mod->constants[2].type_id, 2u);
    CHECK_EQ(mod->constants[2].bit_width, 32u);
    CHECK_EQ(mod->constants[2].bits, 0u);
    CHECK_EQ(mod->constants[2].executable, 0u);
    CHECK_EQ(mod->constants[2].record_code, 26u);
    CHECK_EQ(mod->constants[2].value_id, 4u);
    CHECK_EQ(mod->constants[3].kind, NVMTL_AIR_SEM_CONST_INTEGER);
    CHECK_EQ(mod->constants[3].value_id, 5u);
    CHECK_EQ(mod->constants[3].bits, 42u);
    CHECK_EQ(mod->functions[0].return_const_index, 3u);
    CHECK_EQ(mod->functions[0].return_bits, 42u);
    /* Function-local numbering lifecycle closes at FUNCTION exit: the two
     * module values (function id0 + module constant id1) remain. */
    CHECK_EQ(mod->value_count, 2u);

    /* flags == 0 accepts integer UNDEF/POISON (no FLOAT_VECTOR needed). */
    memset(mod, 0, sizeof *mod);
    expect_ok(&w, NVMTL_AIR_SEMANTIC_FLAG_NONE, mod,
              "function UNDEF/POISON i32 without FLOAT_VECTOR");
    CHECK_EQ(mod->const_count, 4u);
    CHECK_EQ(mod->constants[1].kind, NVMTL_AIR_SEM_CONST_UNDEF);
    CHECK_EQ(mod->constants[2].kind, NVMTL_AIR_SEM_CONST_POISON);

    /* Pointer UNDEF/POISON: zero-width non-executable constants. */
    {
        static const fc_rec_t fr[] = {
            { 1u, 1u, { 1u } },   /* SETTYPE ptr */
            { 3u, 0u, { 0u } },
            { 26u, 0u, { 0u } },
            { 1u, 1u, { 2u } },
            { 4u, 1u, { 84u } },
        };
        spec_t p;
        memset(&p, 0, sizeof p);
        p.nmconst = 1; p.include_fc = 1; p.frecs = fr; p.nfrecs = 5;
        p.emit_ret = 1; p.ret_rel = 1u;
        build_fixture(&w, &p);
        memset(mod, 0, sizeof *mod);
        expect_ok(&w, NVMTL_AIR_SEMANTIC_FLAG_NONE, mod, "pointer UNDEF/POISON");
        CHECK_EQ(mod->constants[1].kind, NVMTL_AIR_SEM_CONST_UNDEF);
        CHECK_EQ(mod->constants[1].type_id, 1u);
        CHECK_EQ(mod->constants[1].bit_width, 0u);
        CHECK_EQ(mod->constants[1].executable, 0u);
        CHECK_EQ(mod->constants[2].kind, NVMTL_AIR_SEM_CONST_POISON);
        CHECK_EQ(mod->constants[2].executable, 0u);
        CHECK_EQ(mod->functions[0].return_const_index, 3u);
    }
    free(mod);
}

static void test_declaration_and_numbering(void)
{
    spec_t s;
    bw_t w;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
    if (!mod) { g_failures++; return; }
    memset(&s, 0, sizeof s);
    s.with_decl = 1;
    s.nmconst = 2;
    s.include_fc = 1;
    s.frecs = k_fc_undef_poison_int42;
    s.nfrecs = 5;
    s.emit_ret = 1;
    s.ret_rel = 1u;
    build_fixture(&w, &s);
    expect_ok(&w, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, mod,
              "declaration + definition local numbering");
    CHECK_EQ(mod->declaration_count, 1u);
    CHECK_EQ(mod->func_count, 1u);
    CHECK_EQ(mod->const_count, 5u);
    CHECK_EQ(mod->constants[0].value_id, 2u); /* decl0, def1, mod0=2 */
    CHECK_EQ(mod->constants[1].value_id, 3u); /* module const 1 */
    CHECK_EQ(mod->constants[2].kind, NVMTL_AIR_SEM_CONST_UNDEF);
    CHECK_EQ(mod->constants[2].value_id, 5u); /* param id4, first local 5 */
    CHECK_EQ(mod->constants[3].kind, NVMTL_AIR_SEM_CONST_POISON);
    CHECK_EQ(mod->constants[3].value_id, 6u);
    CHECK_EQ(mod->constants[4].bits, 42u);
    CHECK_EQ(mod->constants[4].value_id, 7u);
    CHECK_EQ(mod->functions[0].return_const_index, 4u);
    CHECK_EQ(mod->value_count, 4u); /* decl0+def1+mod0=2+mod1=3 */
    free(mod);
}

static void test_aggregate_positive(void)
{
    spec_t s;
    bw_t w;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
    if (!mod) { g_failures++; return; }
    /* No declaration: function id0, module consts id1(0), id2(1),
     * param id3, local UNDEF id4, POISON id5, INTEGER9 id6,
     * vector aggregate id7, INTEGER42 id8. */
    static const fc_rec_t fr[] = {
        { 1u, 1u, { 2u } },                 /* SETTYPE i32 */
        { 3u, 0u, { 0u } },                 /* UNDEF id4 */
        { 26u, 0u, { 0u } },                /* POISON id5 */
        { 1u, 1u, { 2u } },
        { 4u, 1u, { 18u } },                /* INTEGER 9 id6 */
        { 1u, 1u, { 6u } },                 /* SETTYPE <4 x i32> */
        { 7u, 4u, { 2u, 4u, 6u, 5u } },     /* AGGREGATE [7,undef,9,poison] */
        { 1u, 1u, { 2u } },
        { 4u, 1u, { 84u } },                /* INTEGER 42 id8 */
    };
    memset(&s, 0, sizeof s);
    s.with_fv = 1;
    s.nmconst = 2;
    s.include_fc = 1;
    s.frecs = fr;
    s.nfrecs = 9;
    s.emit_ret = 1;
    s.ret_rel = 1u;
    build_fixture(&w, &s);
    expect_ok(&w, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, mod,
              "aggregate with UNDEF/POISON lanes");
    CHECK_EQ(mod->const_count, 7u);
    CHECK_EQ(mod->constants[2].kind, NVMTL_AIR_SEM_CONST_UNDEF);
    CHECK_EQ(mod->constants[2].value_id, 4u);
    CHECK_EQ(mod->constants[3].kind, NVMTL_AIR_SEM_CONST_POISON);
    CHECK_EQ(mod->constants[3].value_id, 5u);
    CHECK_EQ(mod->constants[5].kind, NVMTL_AIR_SEM_CONST_VECTOR);
    CHECK_EQ(mod->constants[5].type_id, 6u);
    CHECK_EQ(mod->constants[5].elem_type, 2u);
    CHECK_EQ(mod->constants[5].elem_count, 4u);
    CHECK_EQ(mod->constants[5].bit_width, 128u);
    CHECK_EQ(mod->constants[5].value_id, 7u);
    CHECK_EQ(mod->constants[5].executable, 0u);
    CHECK_EQ(mod->constants[5].elem_bits[0], 1u); /* module const id2 = 1 */
    CHECK_EQ(mod->constants[5].elem_bits[1], 0u); /* UNDEF sentinel */
    CHECK_EQ(mod->constants[5].elem_bits[2], 9u); /* INTEGER 9 */
    CHECK_EQ(mod->constants[5].elem_bits[3], 0u); /* POISON sentinel */
    CHECK_EQ(mod->functions[0].return_const_index, 6u);
    CHECK_EQ(mod->value_count, 3u);
    free(mod);
}

static void test_block_boundaries_scope(void)
{
    spec_t s;
    bw_t w;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
    if (!mod) { g_failures++; return; }
    /* Module constants block (Item 347 path) also contains UNDEF while the
     * function-local block uses the legacy path: both scopes must stay
     * distinct, with continuous absolute value numbering. */
    static const fc_rec_t fr[] = {
        { 1u, 1u, { 2u } },
        { 3u, 0u, { 0u } },
        { 4u, 1u, { 84u } },
    };
    memset(&s, 0, sizeof s);
    s.nmconst = 2;
    s.mconst_undef_at = 2; /* second module constant is Item 347 UNDEF */
    s.include_fc = 1;
    s.frecs = fr;
    s.nfrecs = 3;
    s.emit_ret = 1;
    s.ret_rel = 1u;
    build_fixture(&w, &s);
    expect_ok(&w, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, mod,
              "module and function block 11 boundaries");
    CHECK_EQ(mod->const_count, 4u);
    CHECK_EQ(mod->constants[0].kind, NVMTL_AIR_SEM_CONST_INTEGER);
    CHECK_EQ(mod->constants[0].value_id, 1u);
    CHECK_EQ(mod->constants[1].kind, NVMTL_AIR_SEM_CONST_UNDEF);
    CHECK_EQ(mod->constants[1].value_id, 2u);
    CHECK_EQ(mod->constants[1].executable, 0u);
    CHECK_EQ(mod->constants[2].kind, NVMTL_AIR_SEM_CONST_UNDEF);
    CHECK_EQ(mod->constants[2].value_id, 4u); /* function0, mod0 id1, mod1 id2,
                                              * param id3, local id4 */
    CHECK_EQ(mod->constants[2].executable, 0u);
    CHECK_EQ(mod->constants[3].bits, 42u);
    CHECK_EQ(mod->constants[3].value_id, 5u);
    CHECK_EQ(mod->value_count, 3u); /* module_value_count: fn0+mod0+mod1 */
    free(mod);
}

static void test_negative_types_and_branches(void)
{
    spec_t s;
    static const fc_rec_t no_set_undef[] = { { 3u, 0u, { 0u } } };
    static const fc_rec_t no_set_poison[] = { { 26u, 0u, { 0u } } };
    static const fc_rec_t set_fn[] = { { 1u, 1u, { 3u } } };
    static const fc_rec_t set_oob[] = { { 1u, 1u, { 99u } } };
    static const fc_rec_t set_wide[] = { { 1u, 1u, { 0x100000000ull } } };
    static const fc_rec_t undef_ops[] = {
        { 1u, 1u, { 2u } }, { 3u, 1u, { 0u } }
    };
    static const fc_rec_t poison_ops[] = {
        { 1u, 1u, { 2u } }, { 26u, 2u, { 1u, 2u } }
    };
    static const fc_rec_t bad_kat[] = {
        { 1u, 1u, { 2u } }, { 5u, 1u, { 0u } }
    };
    static const fc_rec_t bad_cast[] = {
        { 1u, 1u, { 1u } }, { 11u, 3u, { 11u, 1u, 0u } }
    };
    static const fc_rec_t bad_unknown[] = {
        { 1u, 1u, { 2u } }, { 99u, 0u, { 0u } }
    };
    const uint32_t fv = NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR;

    memset(&s, 0, sizeof s);
    s.nmconst = 1; s.include_fc = 1; s.emit_ret = 1; s.ret_rel = 1u;

    s.frecs = no_set_undef; s.nfrecs = 1;
    expect_fail(&s, fv, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 3u,
                "UNDEF without SETTYPE");
    s.frecs = no_set_poison; s.nfrecs = 1;
    expect_fail(&s, fv, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 26u,
                "POISON without SETTYPE");
    s.frecs = set_fn; s.nfrecs = 1;
    expect_fail(&s, fv, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 1u,
                "SETTYPE function type rejected");
    s.frecs = set_oob; s.nfrecs = 1;
    expect_fail(&s, fv, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 1u,
                "SETTYPE out of range");
    s.frecs = set_wide; s.nfrecs = 1;
    expect_fail(&s, fv, NVMTL_AIR_DECODE_ERR_MALFORMED, 11u, 1u,
                "SETTYPE operand overflow");
    s.frecs = undef_ops; s.nfrecs = 2;
    expect_fail(&s, fv, NVMTL_AIR_DECODE_ERR_MALFORMED, 11u, 3u,
                "UNDEF with operand");
    s.frecs = poison_ops; s.nfrecs = 2;
    expect_fail(&s, fv, NVMTL_AIR_DECODE_ERR_MALFORMED, 11u, 26u,
                "POISON with operands");
    s.frecs = bad_kat; s.nfrecs = 2;
    expect_fail(&s, fv, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 11u, 5u,
                "unknown constant code preserved");
    s.frecs = bad_cast; s.nfrecs = 2;
    expect_fail(&s, fv, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 11u, 11u,
                "function CE_CAST stays unsupported");
    s.frecs = bad_unknown; s.nfrecs = 2;
    expect_fail(&s, fv, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, 11u, 99u,
                "unknown out-of-range constant record");

    /* Non-executable return remains refused at RET (block 12 record 10). */
    {
        static const fc_rec_t ret_undef[] = {
            { 1u, 1u, { 2u } }, { 3u, 0u, { 0u } }
        };
        s.frecs = ret_undef; s.nfrecs = 2; s.emit_ret = 1; s.ret_rel = 1u;
        expect_fail(&s, fv, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 10u,
                    "return UNDEF constant");
    }
    /* Record 55 operand-bundle use stays refused when UNDEF is present. */
    {
        static const fc_rec_t pref[] = {
            { 1u, 1u, { 2u } }, { 3u, 0u, { 0u } }
        };
        spec_t e;
        memset(&e, 0, sizeof e);
        e.nmconst = 1; e.include_fc = 1; e.frecs = pref; e.nfrecs = 2;
        e.extra_code = 55u; e.extra_nops = 2u; e.extra_ops[0] = 0u; e.extra_ops[1] = 0u;
        expect_fail(&e, fv, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 12u, 55u,
                    "operand bundle use after UNDEF");
    }
    /* Reader operand overflow on a UNDEF record. */
    {
        static const fc_rec_t pre_set[] = { { 1u, 1u, { 2u } } };
        spec_t o;
        memset(&o, 0, sizeof o);
        o.nmconst = 1; o.include_fc = 1; o.frecs = pre_set; o.nfrecs = 1;
        o.overflow_ops_code = 3u; o.emit_ret = 1; o.ret_rel = 1u;
        expect_fail(&o, fv, NVMTL_AIR_DECODE_ERR_RECORD_LIMIT, 11u, 3u,
                    "UNDEF 65-operand reader overflow");
    }
}

static void test_negative_reference_closure(void)
{
    spec_t s;
    const uint32_t fv = NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR;
    static const fc_rec_t wrong_elem_type[] = {
        { 1u, 1u, { 5u } },   /* SETTYPE float */
        { 3u, 0u, { 0u } },   /* UNDEF f32 */
        { 1u, 1u, { 6u } },   /* SETTYPE <4 x i32> */
        { 7u, 4u, { 1u, 3u, 3u, 3u } }, /* i32 vector refs f32 UNDEF */
    };
    static const fc_rec_t ref_arg[] = {
        { 1u, 1u, { 6u } },
        { 7u, 4u, { 1u, 1u, 2u, 1u } }, /* id2 is the i32 parameter */
    };
    static const fc_rec_t ref_fn[] = {
        { 1u, 1u, { 6u } },
        { 7u, 4u, { 1u, 0u, 1u, 1u } }, /* id0 is the function value */
    };
    static const fc_rec_t ref_oob[] = {
        { 1u, 1u, { 6u } },
        { 7u, 4u, { 1u, 999u, 1u, 1u } },
    };
    static const fc_rec_t bad_count[] = {
        { 1u, 1u, { 6u } },
        { 7u, 3u, { 1u, 1u, 1u } },
    };
    static const fc_rec_t non_vector[] = {
        { 1u, 1u, { 2u } },
        { 7u, 4u, { 1u, 1u, 1u, 1u } }, /* aggregate on scalar i32 */
    };

    memset(&s, 0, sizeof s);
    s.with_fv = 1;
    s.nmconst = 1;
    s.include_fc = 1;
    s.nfrecs = 4;
    s.emit_ret = 1; s.ret_rel = 1u;
    s.frecs = wrong_elem_type;
    expect_fail(&s, fv, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 7u,
                "aggregate element exact type mismatch");
    s.frecs = ref_arg; s.nfrecs = 2;
    expect_fail(&s, fv, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 7u,
                "aggregate cross-scope parameter reference");
    s.frecs = ref_fn; s.nfrecs = 2;
    expect_fail(&s, fv, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 7u,
                "aggregate reference to function value");
    s.frecs = ref_oob; s.nfrecs = 2;
    expect_fail(&s, fv, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 7u,
                "aggregate out-of-range value id");
    s.frecs = bad_count; s.nfrecs = 2;
    expect_fail(&s, fv, NVMTL_AIR_DECODE_ERR_MALFORMED, 11u, 7u,
                "aggregate wrong lane count");
    s.frecs = non_vector; s.nfrecs = 2;
    expect_fail(&s, fv, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 7u,
                "aggregate on non-vector type");

    /* Declaration value id is a FUNCTION value, not a constant: rejected even
     * with a declaration present (function0=decl, function1=def, const2). */
    {
        static const fc_rec_t ref_decl[] = {
            { 1u, 1u, { 6u } },
            { 7u, 4u, { 2u, 0u, 2u, 2u } },
        };
        spec_t d;
        memset(&d, 0, sizeof d);
        d.with_fv = 1; d.with_decl = 1; d.nmconst = 1; d.include_fc = 1;
        d.frecs = ref_decl; d.nfrecs = 2; d.emit_ret = 1; d.ret_rel = 1u;
        expect_fail(&d, fv, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 11u, 7u,
                    "aggregate cross-function declaration reference");
        static const fc_rec_t ref_modconst[] = {
            { 1u, 1u, { 6u } },
            { 7u, 4u, { 2u, 2u, 2u, 2u } }, /* module const id2 i32 */
            { 1u, 1u, { 2u } },
            { 4u, 1u, { 84u } },
        };
        d.frecs = ref_modconst; d.nfrecs = 4;
        bw_t w;
        build_fixture(&w, &d);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok(&w, fv, mod, "aggregate module constant cross-scope reference");
        /* function id0 decl, id1 def, id2 module const, id3 param, id4 vec,
         * id5 int42 -> value_count reset to 3 (decl=0 is module base). */
        CHECK_EQ(mod->value_count, 3u);
        CHECK_EQ(mod->const_count, 3u);
        CHECK_EQ(mod->constants[1].kind, NVMTL_AIR_SEM_CONST_VECTOR);
        CHECK_EQ(mod->constants[1].executable, 1u);
        CHECK_EQ(mod->constants[1].elem_bits[0], 0u);
        CHECK_EQ(mod->functions[0].return_const_index, 2u);
        free(mod);
    }
}

static void test_budget_boundaries(void)
{
    spec_t s;
    const uint32_t fv = NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR;
    /* Item 381: the block-11 16-constant budget is counted per function and
     * no longer includes module constants. 1 module + 15 locals remains OK;
     * 1 module + 16 locals (17 total constants) is also OK; the 17th local is
     * rejected at the per-function 16-constant bound. */
    {
        fc_rec_t fr[16];
        memset(fr, 0, sizeof fr);
        fr[0].code = 1u; fr[0].nops = 1u; fr[0].ops[0] = 2u;
        for (int i = 1; i < 16; i++) {
            fr[i].code = 4u; fr[i].nops = 1u;
            fr[i].ops[0] = enc_signed(i);
        }
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        memset(&s, 0, sizeof s);
        s.nmconst = 1; s.include_fc = 1; s.frecs = fr; s.nfrecs = 16;
        s.emit_ret = 1; s.ret_rel = 1u;
        bw_t w;
        build_fixture(&w, &s);
        expect_ok(&w, fv, mod, "15 locals with 1 module constant accepted");
        CHECK_EQ(mod->const_count, 16u);
        CHECK_EQ(mod->constants[15].bits, 15u);
        CHECK_EQ(mod->functions[0].return_const_index, 15u);
        CHECK_EQ(mod->value_count, 2u);
        free(mod);

        /* Rebuild full 17 local records (SETTYPE + 16 constants). */
        fc_rec_t fr17[17];
        memset(fr17, 0, sizeof fr17);
        fr17[0] = fr[0];
        for (int i = 1; i < 17; i++) {
            fr17[i].code = 4u; fr17[i].nops = 1u;
            fr17[i].ops[0] = enc_signed(i);
        }
        s.frecs = fr17; s.nfrecs = 17;
        nvmtl_air_sem_module_t *mod16 =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod16);
        if (!mod16) { g_failures++; return; }
        build_fixture(&w, &s);
        expect_ok(&w, fv, mod16, "16 local constants accepted with module");
        CHECK_EQ(mod16->const_count, 17u);
        CHECK_EQ(mod16->constants[16].bits, 16u);
        CHECK_EQ(mod16->functions[0].return_const_index, 16u);
        free(mod16);

        /* 1 module + 16 locals accepted; the 17th local is over the
         * per-function bound (SETTYPE + 17 INTEGER records). */
        fc_rec_t fr18[18];
        memset(fr18, 0, sizeof fr18);
        fr18[0] = fr[0];
        for (int i = 1; i < 18; i++) {
            fr18[i].code = 4u; fr18[i].nops = 1u;
            fr18[i].ops[0] = enc_signed(i);
        }
        s.frecs = fr18; s.nfrecs = 18;
        expect_fail(&s, fv, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 11u, 4u,
                    "17th local constant over per-function budget");
    }
    /* Item 381: 16 module constants no longer consume the function-local
     * budget; UNDEF/POISON are accepted as non-executable constants and a RET
     * of them stays refused (returns the i32 argument with ret_rel=2). */
    {
        static const fc_rec_t und[] = {
            { 1u, 1u, { 2u } }, { 3u, 0u, { 0u } }
        };
        static const fc_rec_t poi[] = {
            { 1u, 1u, { 2u } }, { 26u, 0u, { 0u } }
        };
        memset(&s, 0, sizeof s);
        s.nmconst = 16; s.include_fc = 1; s.nfrecs = 2;
        s.emit_ret = 1; s.ret_rel = 2u;
        s.frecs = und;
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        bw_t w;
        build_fixture(&w, &s);
        expect_ok(&w, fv, mod,
                  "UNDEF after 16 module constants uses per-function budget");
        CHECK_EQ(mod->const_count, 17u);
        CHECK_EQ(mod->constants[16].kind, NVMTL_AIR_SEM_CONST_UNDEF);
        CHECK_EQ(mod->constants[16].executable, 0u);
        CHECK_EQ(mod->constants[16].record_code, 3u);
        free(mod);
        s.frecs = poi;
        mod = (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        build_fixture(&w, &s);
        expect_ok(&w, fv, mod,
                  "POISON after 16 module constants uses per-function budget");
        CHECK_EQ(mod->const_count, 17u);
        CHECK_EQ(mod->constants[16].kind, NVMTL_AIR_SEM_CONST_POISON);
        CHECK_EQ(mod->constants[16].executable, 0u);
        CHECK_EQ(mod->constants[16].record_code, 26u);
        free(mod);
    }
}

static void test_truncation(void)
{
    static const fc_rec_t fr[] = {
        { 1u, 1u, { 2u } },
        { 3u, 0u, { 0u } },
        { 26u, 0u, { 0u } },
        { 1u, 1u, { 6u } },
        { 7u, 4u, { 1u, 2u, 3u, 1u } },
        { 1u, 1u, { 2u } },
        { 4u, 1u, { 84u } },
    };
    spec_t s;
    bw_t w;
    memset(&s, 0, sizeof s);
    s.with_fv = 1; s.nmconst = 2; s.include_fc = 1;
    s.frecs = fr; s.nfrecs = 7;
    s.emit_ret = 1; s.ret_rel = 1u;
    build_fixture(&w, &s);
    const size_t full = w.bit / 8u;
    const size_t cuts[] = { 4u, 12u, 40u, 80u, full / 2u,
                            full - 12u, full - 4u, full - 1u };
    for (size_t i = 0; i < sizeof cuts / sizeof cuts[0]; i++) {
        size_t cut = cuts[i];
        if (cut == 0u || cut >= full) cut = full - 1u;
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; continue; }
        memset(mod, 0x5A, sizeof *mod);
        nvmtl_air_decode_info_t info;
        nvmtl_air_decode_error_t err;
        const int rc = nvmtl_air_decode_semantic_ex(w.buf, cut, 0u,
                                                    &info, mod, &err);
        g_checks++;
        if (rc == NVMTL_AIR_DECODE_OK) {
            fprintf(stderr, "FAIL truncation cut=%zu decoded OK\n", cut);
            g_failures++;
        }
        check_module_zero(mod, "function constant truncation");
        free(mod);
    }
}

int main(void)
{
    test_positive_undef_poison();
    test_declaration_and_numbering();
    test_aggregate_positive();
    test_block_boundaries_scope();
    test_negative_types_and_branches();
    test_negative_reference_closure();
    test_budget_boundaries();
    test_truncation();
    if (g_failures) {
        fprintf(stderr, "test_item375_air_function_constants: %d failures\n",
                g_failures);
        return 1;
    }
    printf("test_item375_air_function_constants: OK (%d checks normal)\n",
           g_checks);
    return 0;
}
