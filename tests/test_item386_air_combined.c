/*
 * NullArc - Item 386 combined function-local constants (Item 381) + basic-block CFG (Item 382)
 * (FUNCTION_BLOCK DECLAREBLOCKS + BR/RET) on top of Item 381+382; hand-authored integration fixtures.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hand-authored LLVM bitstream fixtures (no LLVM code or tools). Covers the
 * measured minimal subset selected from the fixed-187 corpus: declared block
 * counts 1 and 3..8, one unconditional/conditional BR per non-final block and
 * one RET in the final block, in-range targets, reachable acyclic CFG,
 * dominance-validated value references, explicit rejection of PHI/SWITCH/
 * loops/unreachable/early or duplicate terminators/out-of-range targets/
 * cross-function references, failure without partial publication, allocation
 * failure, a 512 KiB secondary pthread stack and canonical multi-block text.
 * CPU-only offline; no GPU/hardware claim.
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
} frec_t;

#define MAX_BODIES 3
#define MAX_RECS 16
#define MAX_FC 12
typedef struct {
    uint32_t type_id;          /* function type id; default 3 */
    uint32_t declare_blocks;   /* 0 => 1 */
    int omit_decl;
    int dup_decl;
    int include_fc;
    const frec_t *frecs;
    int nfrecs;
    const frec_t *recs;
    int nrecs;
} body_spec_t;

typedef struct {
    int n_defs;
    int with_decl;
    int nmconst;
    body_spec_t body[MAX_BODIES];
} spec_t;

static void emit_type_block(bw_t *w)
{
    blk_t b = bw_begin_block(w, 2u, 17u, 2u);
    { uint64_t ne[1] = { 8u }; bw_rec(w, 2u, 1u, ne, 1u); }
    bw_rec(w, 2u, 2u, NULL, 0u);                               /* 0 void */
    { uint64_t z[1] = { 0u }; bw_rec(w, 2u, 25u, z, 1u); }     /* 1 opaque ptr */
    { uint64_t iw[1] = { 32u }; bw_rec(w, 2u, 7u, iw, 1u); }   /* 2 i32 */
    { uint64_t ft[3] = { 0u, 2u, 2u }; bw_rec(w, 2u, 21u, ft, 3u); } /* 3 i32(i32) */
    { uint64_t ft[3] = { 0u, 0u, 2u }; bw_rec(w, 2u, 21u, ft, 3u); } /* 4 void(i32) */
    { uint64_t iw[1] = { 1u }; bw_rec(w, 2u, 7u, iw, 1u); }    /* 5 i1 */
    { uint64_t iw[1] = { 64u }; bw_rec(w, 2u, 7u, iw, 1u); }   /* 6 i64 */
    { uint64_t ft[3] = { 0u, 6u, 2u }; bw_rec(w, 2u, 21u, ft, 3u); } /* 7 i64(i32) */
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

static void emit_function_record(bw_t *w, uint64_t name_off, uint64_t name_len,
                                 uint32_t type_id, int isproto)
{
    uint64_t ops[19];
    memset(ops, 0, sizeof ops);
    ops[0] = name_off;
    ops[1] = name_len;
    ops[2] = type_id;
    ops[4] = (uint64_t)isproto;
    ops[5] = 0u;
    bw_rec(w, 2u, 8u, ops, 19u);
}

static void emit_strtab_block(bw_t *w, const char *blob)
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
        const uint64_t iv[1] = { enc_signed(i) };
        bw_rec(w, 2u, 4u, iv, 1u);          /* INTEGER i */
    }
    bw_end_block(w, cb);
}

static void emit_body_block(bw_t *w, const body_spec_t *bs)
{
    blk_t fb = bw_begin_block(w, 2u, 12u, 2u);
    if (!bs->omit_decl) {
        uint64_t nb[1] = { bs->declare_blocks };
        bw_rec(w, 2u, 1u, nb, 1u);
    }
    if (bs->dup_decl) {
        uint64_t nb[1] = { 1u };
        bw_rec(w, 2u, 1u, nb, 1u);
    }
    if (bs->include_fc) {
        blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
        for (int i = 0; i < bs->nfrecs; i++)
            bw_rec(w, 2u, bs->frecs[i].code, bs->frecs[i].ops,
                   bs->frecs[i].nops);
        bw_end_block(w, cb);
    }
    for (int i = 0; i < bs->nrecs; i++)
        bw_rec(w, 2u, bs->recs[i].code, bs->recs[i].ops,
               bs->recs[i].nops);
    bw_end_block(w, fb);
}

static void build_fixture(bw_t *w, const spec_t *s)
{
    bw_init(w);
    bw_raw_magic(w);
    blk_t mod = bw_begin_block(w, 2u, 8u, 2u);
    { uint64_t v[1] = { 2u }; bw_rec(w, 2u, 1u, v, 1u); }
    bw_rec_chars(w, 2u, 2u, "air64-apple-macosx15.0.0");
    emit_type_block(w);

    char blob[32];
    blob[0] = 0;
    uint64_t offs[MAX_BODIES + 1];
    uint64_t lens[MAX_BODIES + 1];
    unsigned nfnrec = 0;
    if (s->with_decl) {
        offs[nfnrec] = (uint64_t)strlen(blob);
        strcat(blob, "d0");
        lens[nfnrec] = 2u;
        emit_function_record(w, offs[nfnrec], lens[nfnrec], 3u, 1);
        nfnrec++;
    }
    const int ndefs = s->n_defs > 0 ? s->n_defs : 1;
    for (int i = 0; i < ndefs; i++) {
        char nm[8];
        snprintf(nm, sizeof nm, "f%d", i);
        offs[nfnrec] = (uint64_t)strlen(blob);
        strcat(blob, nm);
        lens[nfnrec] = (uint64_t)strlen(nm);
        emit_function_record(w, offs[nfnrec], lens[nfnrec],
                             s->body[i].type_id ? s->body[i].type_id : 3u, 0);
        nfnrec++;
    }
    emit_module_const_block(w, s);
    emit_metadata_block(w, (uint64_t)nfnrec, s->with_decl ? 1u : 0u);
    for (int i = 0; i < ndefs; i++) emit_body_block(w, &s->body[i]);
    bw_end_block(w, mod);
    emit_strtab_block(w, blob);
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

/* Shared record makers. */
static const frec_t k_fc_i1_true[] = {
    { 1u, 1u, { 5u } },     /* SETTYPE i1 */
    { 4u, 1u, { 3u } },     /* INTEGER -1 -> i1 bits 1 (true) */
};

static const frec_t k_fc_i32_one[] = {
    { 1u, 1u, { 2u } },     /* SETTYPE i32 */
    { 4u, 1u, { 2u } },     /* INTEGER 1 */
};


static void expect_fail_b(const spec_t *s, uint32_t flags, int want_status,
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
        fprintf(stderr, "FAIL %s: rc=%d (%s) expected %d (%s) block=%u record=%u bit=%zu\n",
                label, rc, nvmtl_air_decode_status_str(rc), want_status,
                nvmtl_air_decode_status_str(want_status), err.block_id,
                err.record_code, err.bit_offset);
        g_failures++;
    }
    g_checks++;
    if (err.status != want_status || err.block_id != want_block ||
        (want_record != UINT32_MAX && err.record_code != want_record)) {
        fprintf(stderr, "FAIL %s: err status=%d block=%u record=%u; "
                "expected %d/%u/%u\n", label, err.status, err.block_id,
                err.record_code, want_status, want_block, want_record);
        g_failures++;
    }
    check_module_zero(mod, label);
    free(mod);
}

static void mk_fc_i32_n(frec_t *fr, int n, int start)
{
    memset(fr, 0, sizeof (*fr) * (size_t)(n + 1));
    fr[0].code = 1u; fr[0].nops = 1u; fr[0].ops[0] = 2u; /* SETTYPE i32 */
    for (int i = 0; i < n; i++) {
        fr[i + 1].code = 4u; fr[i + 1].nops = 1u;
        fr[i + 1].ops[0] = enc_signed(start + i);
    }
}

static void mk_fc_i1_plus_i32(frec_t *fr, int n_i32)
{
    /* 1 local i1 true + n_i32 local i32 constants; returns n_i32+3 records */
    memset(fr, 0, sizeof (*fr) * (size_t)(n_i32 + 3));
    fr[0].code = 1u; fr[0].nops = 1u; fr[0].ops[0] = 5u; /* SETTYPE i1 */
    fr[1].code = 4u; fr[1].nops = 1u; fr[1].ops[0] = enc_signed(-1); /* i1 true */
    fr[2].code = 1u; fr[2].nops = 1u; fr[2].ops[0] = 2u; /* SETTYPE i32 */
    for (int i = 0; i < n_i32; i++) {
        fr[i + 3].code = 4u; fr[i + 3].nops = 1u;
        fr[i + 3].ops[0] = enc_signed(1 + i);
    }
}

static void test_combined_branch_local_constants_ok(void)
{
    const uint32_t fv = NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR;
    /* 20 module constants + 16 function-local (1 i1 + 15 i32) with 3-block
     * CBR/BR/RET: local i1 condition visible at entry branch and local i32
     * constant returned from final block. */
    {
        frec_t fr[18];
        mk_fc_i1_plus_i32(fr, 15);
        static const frec_t recs[] = {
            { 11u, 3u, { 1u, 2u, 16u } }, /* CBR block0: true->1 false->2, cond rel16 */
            { 11u, 1u, { 2u } },          /* block1 -> block2 */
            { 10u, 1u, { 1u } },          /* block2 ret last local i32 (rel1) */
        };
        spec_t s;
        memset(&s, 0, sizeof s);
        s.n_defs = 1; s.nmconst = 20;
        s.body[0].declare_blocks = 3u;
        s.body[0].include_fc = 1; s.body[0].frecs = fr; s.body[0].nfrecs = 18;
        s.body[0].recs = recs; s.body[0].nrecs = 3;
        bw_t w;
        build_fixture(&w, &s);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok(&w, fv, mod, "20 module + 16 local across 3 blocks");
        CHECK_EQ(mod->const_count, 36u);
        CHECK_EQ(mod->functions[0].block_count, 3u);
        CHECK_EQ(mod->functions[0].inst_count, 2u);
        CHECK_EQ(mod->functions[0].insts[0].kind, NVMTL_AIR_SEM_INST_CBR);
        CHECK_EQ(mod->functions[0].insts[0].operands[0].kind, NVMTL_AIR_SEM_VALUE_CONSTANT);
        CHECK_EQ(mod->functions[0].insts[0].operands[0].type_id, 5u);
        CHECK_EQ(mod->functions[0].insts[1].kind, NVMTL_AIR_SEM_INST_BR);
        CHECK_EQ(mod->functions[0].return_bits, 15u);
        char text[4096];
        size_t tlen = 0;
        nvmtl_air_decode_error_t err;
        CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &err),
                 NVMTL_AIR_DECODE_OK);
        CHECK_HAS(text, "entry:\n  br i1 true, label %bb1, label %bb2\n"
                        "bb1:\n  br label %bb2\nbb2:\n  ret i32 15\n");
        free(mod);
    }
    /* Module constant visible across branches while local i1 constant controls
     * the conditional branch. */
    {
        static const frec_t recs[] = {
            { 11u, 3u, { 1u, 2u, 1u } }, /* cond rel1 = local i1 */
            { 11u, 1u, { 2u } },
            { 10u, 1u, { 3u } },         /* ret module const */
        };
        spec_t s;
        memset(&s, 0, sizeof s);
        s.n_defs = 1; s.nmconst = 20;
        s.body[0].declare_blocks = 3u;
        s.body[0].include_fc = 1;
        s.body[0].frecs = k_fc_i1_true; s.body[0].nfrecs = 2;
        s.body[0].recs = recs; s.body[0].nrecs = 3;
        bw_t w;
        build_fixture(&w, &s);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok(&w, fv, mod, "module constant across branches");
        CHECK_EQ(mod->functions[0].block_count, 3u);
        CHECK_EQ(mod->functions[0].return_bits, 19u);
        CHECK_EQ(mod->functions[0].return_const_index, 19u);
        free(mod);
    }
}

static void test_combined_budget_boundaries(void)
{
    const uint32_t fv = NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR;
    /* 255 module + 1 local = 256 total constants accepted with 2 blocks. */
    {
        frec_t fr[2];
        mk_fc_i32_n(fr, 1, 1);
        static const frec_t recs[] = {
            { 11u, 1u, { 1u } },
            { 10u, 1u, { 1u } },
        };
        spec_t s;
        memset(&s, 0, sizeof s);
        s.n_defs = 1; s.nmconst = 255;
        s.body[0].declare_blocks = 2u;
        s.body[0].include_fc = 1; s.body[0].frecs = fr; s.body[0].nfrecs = 2;
        s.body[0].recs = recs; s.body[0].nrecs = 2;
        bw_t w;
        build_fixture(&w, &s);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok(&w, fv, mod, "255 module + 1 local multi-block");
        CHECK_EQ(mod->const_count, 256u);
        CHECK_EQ(mod->functions[0].block_count, 2u);
        CHECK_EQ(mod->functions[0].return_bits, 1u);
        free(mod);
    }
    /* 255 module + 2 locals: second local exceeds 256 total. */
    {
        frec_t fr[3];
        mk_fc_i32_n(fr, 2, 1);
        static const frec_t recs[] = { { 11u, 1u, { 1u } }, { 10u, 1u, { 1u } } };
        spec_t s;
        memset(&s, 0, sizeof s);
        s.n_defs = 1; s.nmconst = 255;
        s.body[0].declare_blocks = 2u;
        s.body[0].include_fc = 1; s.body[0].frecs = fr; s.body[0].nfrecs = 3;
        s.body[0].recs = recs; s.body[0].nrecs = 2;
        expect_fail_b(&s, fv, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 11u, 4u,
                      "255 module + 2 locals over 256");
    }
    /* 256 module + 1 local: local rejected at first local constant. */
    {
        frec_t fr[2];
        mk_fc_i32_n(fr, 1, 1);
        static const frec_t recs[] = { { 11u, 1u, { 1u } }, { 10u, 1u, { 1u } } };
        spec_t s;
        memset(&s, 0, sizeof s);
        s.n_defs = 1; s.nmconst = 256;
        s.body[0].declare_blocks = 2u;
        s.body[0].include_fc = 1; s.body[0].frecs = fr; s.body[0].nfrecs = 2;
        s.body[0].recs = recs; s.body[0].nrecs = 2;
        expect_fail_b(&s, fv, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 11u, 4u,
                      "256 module + 1 local over 256");
    }
    /* 8-block max with 16 local constants accepted; 9 blocks rejected. */
    {
        frec_t fr[17];
        mk_fc_i32_n(fr, 16, 1);
        frec_t recs[8];
        memset(recs, 0, sizeof recs);
        for (uint32_t i = 0u; i < 7u; i++) {
            recs[i].code = 11u; recs[i].nops = 1u; recs[i].ops[0] = i + 1u;
        }
        recs[7].code = 10u; recs[7].nops = 1u; recs[7].ops[0] = 1u;
        spec_t s;
        memset(&s, 0, sizeof s);
        s.n_defs = 1; s.nmconst = 1;
        s.body[0].declare_blocks = 8u;
        s.body[0].include_fc = 1; s.body[0].frecs = fr; s.body[0].nfrecs = 17;
        s.body[0].recs = recs; s.body[0].nrecs = 8;
        bw_t w;
        build_fixture(&w, &s);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok(&w, fv, mod, "8 blocks + 16 locals");
        CHECK_EQ(mod->const_count, 17u);
        CHECK_EQ(mod->functions[0].block_count, 8u);
        CHECK_EQ(mod->functions[0].inst_count, 7u);
        CHECK_EQ(mod->functions[0].return_bits, 16u);
        free(mod);

        s.body[0].declare_blocks = 9u;
        expect_fail_b(&s, fv, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 12u, 1u,
                      "9 blocks over budget with 16 locals");
    }
}

static void test_combined_multifunction_reset_and_refs(void)
{
    const uint32_t fv = NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR;
    frec_t fr[17];
    mk_fc_i32_n(fr, 16, 1);
    static const frec_t f0_recs[] = {
        { 11u, 1u, { 1u } }, { 11u, 1u, { 2u } }, { 10u, 1u, { 1u } },
    };
    static const frec_t f1_recs[] = {
        { 11u, 1u, { 1u } }, { 10u, 1u, { 1u } },
    };
    /* Two multi-block functions each with 16 local constants: per-function
     * budget reset, value ids reused (local id 4..19 in each function). */
    {
        spec_t s;
        memset(&s, 0, sizeof s);
        s.n_defs = 2; s.nmconst = 1;
        s.body[0].declare_blocks = 3u;
        s.body[0].include_fc = 1; s.body[0].frecs = fr; s.body[0].nfrecs = 17;
        s.body[0].recs = f0_recs; s.body[0].nrecs = 3;
        s.body[1].declare_blocks = 2u;
        s.body[1].include_fc = 1; s.body[1].frecs = fr; s.body[1].nfrecs = 17;
        s.body[1].recs = f1_recs; s.body[1].nrecs = 2;
        bw_t w;
        build_fixture(&w, &s);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok(&w, fv, mod, "two multi-block functions each 16 locals");
        CHECK_EQ(mod->func_count, 2u);
        CHECK_EQ(mod->const_count, 33u);
        CHECK_EQ(mod->constants[1].value_id, 4u);
        CHECK_EQ(mod->constants[17].value_id, 4u);
        CHECK_EQ(mod->constants[16].bits, 16u);
        CHECK_EQ(mod->constants[32].bits, 16u);
        CHECK_EQ(mod->functions[0].block_count, 3u);
        CHECK_EQ(mod->functions[0].inst_count, 2u);
        CHECK_EQ(mod->functions[1].block_count, 2u);
        CHECK_EQ(mod->functions[1].inst_count, 1u);
        CHECK_EQ(mod->functions[0].return_bits, 16u);
        CHECK_EQ(mod->functions[1].return_bits, 16u);
        CHECK_EQ(mod->functions[0].return_const_index, 16u);
        CHECK_EQ(mod->functions[1].return_const_index, 32u);
        free(mod);
    }
    /* Second function 17th local over per-function budget in a multi-block body. */
    {
        frec_t fr18[18];
        mk_fc_i32_n(fr18, 17, 1);
        spec_t s;
        memset(&s, 0, sizeof s);
        s.n_defs = 2; s.nmconst = 1;
        s.body[0].declare_blocks = 3u;
        s.body[0].include_fc = 1; s.body[0].frecs = fr; s.body[0].nfrecs = 17;
        s.body[0].recs = f0_recs; s.body[0].nrecs = 3;
        s.body[1].declare_blocks = 2u;
        s.body[1].include_fc = 1; s.body[1].frecs = fr18; s.body[1].nfrecs = 18;
        s.body[1].recs = f1_recs; s.body[1].nrecs = 2;
        expect_fail_b(&s, fv, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 11u, 4u,
                      "second multi-block function 17th local");
    }
    /* Cross-function target out of own block range. */
    {
        static const frec_t f1_oob[] = {
            { 11u, 1u, { 2u } }, { 10u, 1u, { 1u } },
        };
        spec_t s;
        memset(&s, 0, sizeof s);
        s.n_defs = 2; s.nmconst = 1;
        s.body[0].declare_blocks = 3u;
        s.body[0].include_fc = 1; s.body[0].frecs = fr; s.body[0].nfrecs = 17;
        s.body[0].recs = f0_recs; s.body[0].nrecs = 3;
        s.body[1].declare_blocks = 2u;
        s.body[1].recs = f1_oob; s.body[1].nrecs = 2;
        expect_fail_b(&s, fv, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 11u,
                      "second multi-block function target out of range");
    }
    /* Cross-function RET reference to prior function value id rejected. */
    {
        static const frec_t f1_bad_ret[] = {
            { 11u, 1u, { 1u } }, { 10u, 1u, { 4u } },
        };
        spec_t s;
        memset(&s, 0, sizeof s);
        s.n_defs = 2; s.nmconst = 1;
        s.body[0].declare_blocks = 3u;
        s.body[0].include_fc = 1; s.body[0].frecs = fr; s.body[0].nfrecs = 17;
        s.body[0].recs = f0_recs; s.body[0].nrecs = 3;
        s.body[1].declare_blocks = 2u;
        s.body[1].recs = f1_bad_ret; s.body[1].nrecs = 2;
        expect_fail_b(&s, fv, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 10u,
                      "cross-function RET stale reference in multi-block");
    }
    /* Cross-function RET operand 0 (future/undefined) rejected. */
    {
        static const frec_t f1_zero_ret[] = {
            { 11u, 1u, { 1u } }, { 10u, 1u, { 0u } },
        };
        spec_t s;
        memset(&s, 0, sizeof s);
        s.n_defs = 2; s.nmconst = 1;
        s.body[0].declare_blocks = 3u;
        s.body[0].include_fc = 1; s.body[0].frecs = fr; s.body[0].nfrecs = 17;
        s.body[0].recs = f0_recs; s.body[0].nrecs = 3;
        s.body[1].declare_blocks = 2u;
        s.body[1].recs = f1_zero_ret; s.body[1].nrecs = 2;
        expect_fail_b(&s, fv, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 10u,
                      "RET relative operand zero rejected");
    }
}

static void test_combined_dominance_and_visibility(void)
{
    const uint32_t vflags = NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO |
                            NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR;
    /* Dominance-valid cross-block CAST with a function-local i32 constant
     * present in block 11 (base 4: local id3, param id2). */
    {
        static const frec_t recs[] = {
            { 11u, 1u, { 1u } },
            { 3u, 3u, { 2u, 6u, 1u } }, /* zext param i32(id2) to i64 */
            { 11u, 1u, { 2u } },
            { 10u, 1u, { 1u } },       /* ret cast result (base5-id4=1) */
        };
        spec_t s;
        memset(&s, 0, sizeof s);
        s.n_defs = 1; s.nmconst = 1;
        s.body[0].type_id = 7u;
        s.body[0].declare_blocks = 3u;
        s.body[0].include_fc = 1;
        s.body[0].frecs = k_fc_i32_one; s.body[0].nfrecs = 2;
        s.body[0].recs = recs; s.body[0].nrecs = 4;
        bw_t w;
        build_fixture(&w, &s);
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        expect_ok(&w, vflags, mod, "dominating CAST with local constant across blocks");
        CHECK_EQ(mod->const_count, 2u);
        CHECK_EQ(mod->functions[0].block_count, 3u);
        CHECK_EQ(mod->functions[0].inst_count, 3u);
        char text[4096];
        size_t tlen = 0;
        nvmtl_air_decode_error_t err;
        CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &err),
                 NVMTL_AIR_DECODE_OK);
        CHECK_HAS(text, "br label %bb1\nbb1:\n  %1 = zext i32 %0 to i64\n"
                        "  br label %bb2\nbb2:\n  ret i64 %1\n");
        free(mod);
    }
    /* Non-dominating CAST bypassed by CBR must fail closed. */
    {
        static const frec_t cast_bypass[] = {
            { 11u, 3u, { 1u, 2u, 1u } },
            { 3u, 3u, { 2u, 6u, 1u } },
            { 11u, 1u, { 2u } },
            { 10u, 1u, { 1u } },
        };
        spec_t s;
        memset(&s, 0, sizeof s);
        s.n_defs = 1; s.nmconst = 1;
        s.body[0].type_id = 7u;
        s.body[0].declare_blocks = 3u;
        s.body[0].include_fc = 1;
        s.body[0].frecs = k_fc_i1_true; s.body[0].nfrecs = 2;
        s.body[0].recs = cast_bypass; s.body[0].nrecs = 4;
        expect_fail_b(&s, vflags, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                      12u, UINT32_MAX, "non-dominating cast return rejected");
    }
    /* Forward instruction reference in same block (RET before defining cast? use
     * CBR condition referencing instruction defined later) rejected. */
    {
        static const frec_t fwd_ref[] = {
            { 11u, 3u, { 1u, 2u, 9u } }, /* cond rel9 refers future instruction */
            { 11u, 1u, { 2u } },
            { 10u, 1u, { 1u } },
        };
        spec_t s;
        memset(&s, 0, sizeof s);
        s.n_defs = 1; s.nmconst = 1;
        s.body[0].declare_blocks = 3u;
        s.body[0].recs = fwd_ref; s.body[0].nrecs = 3;
        expect_fail_b(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                      NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 12u, 11u,
                      "CBR future condition reference rejected");
    }
}

static void test_combined_terminators_truncation(void)
{
    const uint32_t fv = NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR;
    static const frec_t ret_only = { 10u, 1u, { 1u } };
    static const frec_t two_br[] = { { 11u, 1u, { 1u } }, { 11u, 1u, { 2u } } };
    static const frec_t dup_ret[] = {
        { 11u, 1u, { 1u } }, { 10u, 1u, { 1u } }, { 10u, 1u, { 1u } },
    };
    static const frec_t br_after_ret[] = {
        { 11u, 1u, { 1u } }, { 10u, 1u, { 1u } }, { 11u, 1u, { 1u } },
    };
    static const frec_t early_ret[] = { { 10u, 1u, { 1u } } };
    spec_t s;
    /* Zero blocks */
    memset(&s, 0, sizeof s); s.n_defs = 1; s.nmconst = 1;
    s.body[0].declare_blocks = 0u; s.body[0].recs = &ret_only; s.body[0].nrecs = 1;
    expect_fail_b(&s, fv, NVMTL_AIR_DECODE_ERR_MALFORMED, 12u, 1u, "zero blocks");
    /* Missing terminator / block count mismatch */
    memset(&s, 0, sizeof s); s.n_defs = 1; s.nmconst = 1;
    s.body[0].declare_blocks = 3u; s.body[0].recs = two_br; s.body[0].nrecs = 2;
    expect_fail_b(&s, fv, NVMTL_AIR_DECODE_ERR_MALFORMED, 12u, UINT32_MAX,
                  "missing terminator");
    /* Duplicate RET */
    memset(&s, 0, sizeof s); s.n_defs = 1; s.nmconst = 1;
    s.body[0].declare_blocks = 2u; s.body[0].recs = dup_ret; s.body[0].nrecs = 3;
    expect_fail_b(&s, fv, NVMTL_AIR_DECODE_ERR_MALFORMED, 12u, 10u, "duplicate RET");
    /* Branch after RET */
    memset(&s, 0, sizeof s); s.n_defs = 1; s.nmconst = 1;
    s.body[0].declare_blocks = 2u; s.body[0].recs = br_after_ret;
    s.body[0].nrecs = 3;
    expect_fail_b(&s, fv, NVMTL_AIR_DECODE_ERR_MALFORMED, 12u, 11u, "BR after RET");
    /* Early RET unsupported */
    memset(&s, 0, sizeof s); s.n_defs = 1; s.nmconst = 1;
    s.body[0].declare_blocks = 2u; s.body[0].recs = early_ret; s.body[0].nrecs = 1;
    expect_fail_b(&s, fv, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 12u, 10u,
                  "early RET unsupported");
    /* Truncation at multiple cut points: never OK, never partial publish. */
    {
        frec_t fr[18];
        mk_fc_i1_plus_i32(fr, 15);
        static const frec_t recs[] = {
            { 11u, 3u, { 1u, 2u, 16u } },
            { 11u, 1u, { 2u } },
            { 10u, 1u, { 1u } },
        };
        spec_t ts;
        memset(&ts, 0, sizeof ts);
        ts.n_defs = 1; ts.nmconst = 20;
        ts.body[0].declare_blocks = 3u;
        ts.body[0].include_fc = 1; ts.body[0].frecs = fr; ts.body[0].nfrecs = 18;
        ts.body[0].recs = recs; ts.body[0].nrecs = 3;
        bw_t w;
        build_fixture(&w, &ts);
        const size_t full = w.bit / 8u;
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; return; }
        nvmtl_air_decode_info_t info;
        nvmtl_air_decode_error_t err;
        int trunc_ok = 0;
        for (size_t cut = 4u; cut < full; cut += (full > 64u) ? full / 19u : 1u) {
            memset(mod, 0xA5, sizeof *mod);
            const int rc = nvmtl_air_decode_semantic_ex(w.buf, cut, fv, &info,
                                                        mod, &err);
            g_checks++;
            if (rc == NVMTL_AIR_DECODE_OK) { trunc_ok++; }
            check_module_zero(mod, "truncated combined fixture");
        }
        memset(mod, 0xA5, sizeof *mod);
        const int rc_last = nvmtl_air_decode_semantic_ex(w.buf, full - 1u, fv,
                                                         &info, mod, &err);
        g_checks++;
        if (rc_last == NVMTL_AIR_DECODE_OK) trunc_ok++;
        check_module_zero(mod, "truncated last byte");
        CHECK_EQ(trunc_ok, 0);
        free(mod);
    }
}

static void test_combined_downstream_unsupported_strict(void)
{
    const uint32_t fv = NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR;
    struct {
        const char *name;
        spec_t s;
        int want_status;
        uint32_t want_record;
    } cases[7];
    memset(cases, 0, sizeof cases);
    /* BINOP unsupported under FLOAT_VECTOR/legacy flags. */
    {
        static const frec_t recs[] = {
            { 2u, 0u, { 0u } }, { 11u, 1u, { 1u } }, { 10u, 1u, { 1u } },
        };
        cases[0].name = "BINOP unsupported record";
        cases[0].want_status = NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        cases[0].want_record = 2u;
        cases[0].s.n_defs = 1; cases[0].s.nmconst = 1;
        cases[0].s.body[0].declare_blocks = 2u;
        cases[0].s.body[0].recs = recs; cases[0].s.body[0].nrecs = 3;
    }
    /* ALLOCA code 19 unsupported. */
    {
        static const frec_t recs[] = {
            { 19u, 1u, { 2u } }, { 11u, 1u, { 1u } }, { 10u, 1u, { 1u } },
        };
        cases[1].name = "ALLOCA unsupported record";
        cases[1].want_status = NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        cases[1].want_record = 19u;
        cases[1].s.n_defs = 1; cases[1].s.nmconst = 1;
        cases[1].s.body[0].declare_blocks = 2u;
        cases[1].s.body[0].recs = recs; cases[1].s.body[0].nrecs = 3;
    }
    /* PHI record 16 unsupported. */
    {
        static const frec_t recs[] = {
            { 16u, 5u, { 1u, 1u, 0u, 1u, 0u } },
            { 11u, 1u, { 1u } }, { 10u, 1u, { 1u } },
        };
        cases[2].name = "PHI unsupported";
        cases[2].want_status = NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        cases[2].want_record = 16u;
        cases[2].s.n_defs = 1; cases[2].s.nmconst = 1;
        cases[2].s.body[0].declare_blocks = 2u;
        cases[2].s.body[0].recs = recs; cases[2].s.body[0].nrecs = 3;
    }
    /* SWITCH record 12 unsupported. */
    {
        static const frec_t recs[] = {
            { 12u, 5u, { 1u, 1u, 1u, 1u, 1u } },
            { 11u, 1u, { 1u } }, { 10u, 1u, { 1u } },
        };
        cases[3].name = "SWITCH unsupported";
        cases[3].want_status = NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        cases[3].want_record = 12u;
        cases[3].s.n_defs = 1; cases[3].s.nmconst = 1;
        cases[3].s.body[0].declare_blocks = 2u;
        cases[3].s.body[0].recs = recs; cases[3].s.body[0].nrecs = 3;
    }
    /* Loop CFG unsupported. */
    {
        static const frec_t recs[] = {
            { 11u, 1u, { 1u } }, { 11u, 3u, { 1u, 2u, 1u } },
            { 10u, 1u, { 2u } },
        };
        cases[4].name = "loop CFG unsupported";
        cases[4].want_status = NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        cases[4].want_record = UINT32_MAX;
        cases[4].s.n_defs = 1; cases[4].s.nmconst = 1;
        cases[4].s.body[0].declare_blocks = 3u;
        cases[4].s.body[0].include_fc = 1;
        cases[4].s.body[0].frecs = k_fc_i1_true; cases[4].s.body[0].nfrecs = 2;
        cases[4].s.body[0].recs = recs; cases[4].s.body[0].nrecs = 3;
    }
    /* Unreachable block unsupported. */
    {
        static const frec_t recs[] = {
            { 11u, 3u, { 1u, 3u, 1u } }, { 11u, 1u, { 3u } },
            { 11u, 1u, { 3u } }, { 10u, 1u, { 2u } },
        };
        cases[5].name = "unreachable block unsupported";
        cases[5].want_status = NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        cases[5].want_record = UINT32_MAX;
        cases[5].s.n_defs = 1; cases[5].s.nmconst = 1;
        cases[5].s.body[0].declare_blocks = 4u;
        cases[5].s.body[0].include_fc = 1;
        cases[5].s.body[0].frecs = k_fc_i1_true; cases[5].s.body[0].nfrecs = 2;
        cases[5].s.body[0].recs = recs; cases[5].s.body[0].nrecs = 4;
    }
    /* CALL-like unsupported record 34. */
    {
        static const frec_t recs[] = {
            { 34u, 2u, { 1u, 1u } }, { 11u, 1u, { 1u } }, { 10u, 1u, { 1u } },
        };
        cases[6].name = "CALL unsupported record";
        cases[6].want_status = NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        cases[6].want_record = 34u;
        cases[6].s.n_defs = 1; cases[6].s.nmconst = 1;
        cases[6].s.body[0].declare_blocks = 2u;
        cases[6].s.body[0].recs = recs; cases[6].s.body[0].nrecs = 3;
    }
    for (int i = 0; i < 7; i++) {
        expect_fail_b(&cases[i].s, fv, cases[i].want_status, 12u,
                      cases[i].want_record, cases[i].name);
        /* No alternate/fallback entry may accept the same handwritten input. */
        bw_t w;
        build_fixture(&w, &cases[i].s);
        nvmtl_air_decode_info_t info;
        nvmtl_air_decode_error_t err;
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; continue; }
        memset(mod, 0xA5, sizeof *mod);
        const int rc = nvmtl_air_decode_semantic(w.buf, w.bit / 8u, &info,
                                                 mod, &err);
        g_checks++;
        if (rc == NVMTL_AIR_DECODE_OK) {
            fprintf(stderr, "FAIL fallback accepted %s\n", cases[i].name);
            g_failures++;
        }
        check_module_zero(mod, cases[i].name);
        free(mod);
    }
}

static void test_resource_boundaries(void)
{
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
}

#ifndef ITEM386_SANITIZER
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
    frec_t fr[18];
    mk_fc_i1_plus_i32(fr, 15);
    static const frec_t recs[] = {
        { 11u, 3u, { 1u, 2u, 16u } },
        { 11u, 1u, { 2u } },
        { 10u, 1u, { 1u } },
    };
    spec_t s;
    memset(&s, 0, sizeof s);
    s.n_defs = 1; s.nmconst = 20;
    s.body[0].declare_blocks = 3u;
    s.body[0].include_fc = 1; s.body[0].frecs = fr; s.body[0].nfrecs = 18;
    s.body[0].recs = recs; s.body[0].nrecs = 3;
    bw_t w;
    build_fixture(&w, &s);
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
    if (!mod) { stack_rc = -1; return NULL; }
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    stack_rc = nvmtl_air_decode_semantic_ex(
        w.buf, w.bit / 8u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
        &info, mod, &err);
    if (stack_rc == NVMTL_AIR_DECODE_OK &&
        (mod->functions[0].block_count != 3u ||
         mod->functions[0].return_bits != 15u))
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

#ifdef ITEM386_ALLOC_HOOK
extern void *item386_test_calloc(size_t count, size_t size);
extern void item386_test_free(void *p);
static int g_alloc_calls;
static int g_free_calls;
static int g_live;
static int g_bad_args;
static int g_fail_on_call;
void *item386_test_calloc(size_t count, size_t size)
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
void item386_test_free(void *p)
{
    if (p) {
        g_free_calls++;
        g_live--;
    }
    free(p);
}
static void test_allocation_failures(void)
{
    frec_t fr[18];
    mk_fc_i1_plus_i32(fr, 15);
    static const frec_t recs[] = {
        { 11u, 3u, { 1u, 2u, 16u } },
        { 11u, 1u, { 2u } },
        { 10u, 1u, { 1u } },
    };
    spec_t s;
    memset(&s, 0, sizeof s);
    s.n_defs = 1; s.nmconst = 20;
    s.body[0].declare_blocks = 3u;
    s.body[0].include_fc = 1; s.body[0].frecs = fr; s.body[0].nfrecs = 18;
    s.body[0].recs = recs; s.body[0].nrecs = 3;
    bw_t w;
    build_fixture(&w, &s);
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
    CHECK_EQ(mod.functions[0].block_count, 3u);
    CHECK_EQ(mod.functions[0].return_bits, 15u);
    CHECK_EQ(mod.const_count, 36u);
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
        check_module_zero(&mod, "combined NOMEM no partial publish");
    }
    g_fail_on_call = 0; g_alloc_calls = 0; g_free_calls = 0;
    g_live = 0; g_bad_args = 0;
    memset(&mod, 0, sizeof mod);
    CHECK_EQ(nvmtl_air_decode_semantic_ex(
                 w.buf, w.bit / 8u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                 &info, &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(g_live, 0);
    CHECK_EQ(g_bad_args, 0);
    CHECK_EQ(mod.functions[0].block_count, 3u);
}
#endif

int main(void)
{
    test_combined_branch_local_constants_ok();
    test_combined_budget_boundaries();
    test_combined_multifunction_reset_and_refs();
    test_combined_dominance_and_visibility();
    test_combined_terminators_truncation();
    test_combined_downstream_unsupported_strict();
    test_resource_boundaries();
#ifndef ITEM386_SANITIZER
    test_stack_512k();
#endif
#ifdef ITEM386_ALLOC_HOOK
    test_allocation_failures();
#endif
    if (g_failures) {
        fprintf(stderr, "test_item386_air_combined: %d failures\n", g_failures);
        return 1;
    }
#ifdef ITEM386_ALLOC_HOOK
    printf("item386 alloc hook: OK (%d checks)\n", g_checks);
#else
    printf("test_item386_air_combined: OK (%d checks normal)\n", g_checks);
#endif
    return 0;
}
