/*
 * NullArc - Item 455 CPU-only fragment return-argument guard tests.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Positive real-record test: the recovered and hash-verified Apple AIR
 * item329_ps_interp (sample 5, color_interp/fragment) is parsed by the
 * isolated candidate gateway. Candidate455 must pass the GUARD_RETURN check
 * (two <4 x float> params, RET argument #1) and stop at the next existing
 * blocker (GUARD_TYPE on the ARRAY [2 x i32] type). The Item 447 baseline must
 * still reject it at GUARD_RETURN, proving the fixture detects the increment.
 *
 * Synthetic negative fixtures are test-local hand-authored bitcode (no LLVM
 * tools) and are never counted as real AIR success. They cover wrong param/
 * return type, wrong stage (named and expected), missing params, wrong return
 * reference (argument #0), out-of-range/unknown return semantics, void return
 * on a non-void function, and truncation.
 *
 * Compile with -DEXPECT_CANDIDATE_447_BASELINE=1 to assert the baseline
 * GUARD_RETURN result for the real and synthetic base records.
 */
#include "nvmtl_air_gateway.h"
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
    const long long _a = (long long)(a), _b = (long long)(b); \
    g_checks++; \
    if (_a != _b) { \
        fprintf(stderr, "FAIL %s:%d: %s=%lld != %s=%lld\n", \
                __FILE__, __LINE__, #a, _a, #b, _b); \
        g_failures++; \
    } \
} while (0)

/* ---- independent bitcode writer (test-local, no LLVM) ---- */
typedef struct { uint8_t buf[16384]; size_t bit; } bw_t;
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

/* ---- synthetic fixture spec (test-local only) ---- */
enum { TK_VOID, TK_INT, TK_FLOAT, TK_VEC, TK_FUNC };
enum { RK_ARG, RK_VOID, RK_OOB, RK_FUNCVAL };
enum { ST_FRAGMENT, ST_VERTEX };

typedef struct {
    const char *name;
    const char *stage_name;  /* "air.fragment" / "air.vertex" */
    uint8_t ret_kind;
    uint32_t ret_type;
    uint32_t ret_arg;        /* argument index when RK_ARG */
    uint32_t nparams;
    uint32_t params[4];
    uint32_t rel_override;   /* used by RK_OOB */
} spec_t;

typedef struct { uint8_t data[16384]; size_t size; } fixture_t;

static void build_synthetic(const spec_t *s, fixture_t *fx)
{
    bw_t w;
    bw_init(&w);
    /* raw bitcode magic */
    bw_put(&w, NVMTL_AIR_DECODE_RAW_MAGIC, 32u);
    blk_t mod = bw_begin(&w, 2u, 8u, 2u);
    uint64_t ver[1] = { 2u };
    bw_rec(&w, 2u, 1u, ver, 1u);
    bw_rec_chars(&w, 2u, 2u, "air64_v28-apple-macosx26.7.0");

    /* types:
     *  T0 void, T1 i32, T2 f32, T3 <4 x f32>, T4 function signature */
    blk_t tb = bw_begin(&w, 2u, 17u, 2u);
    uint64_t ntypes[1] = { 5u };
    bw_rec(&w, 2u, 1u, ntypes, 1u);
    bw_rec(&w, 2u, 2u, NULL, 0u);          /* T0 VOID */
    uint64_t ti32[1] = { 32u };
    bw_rec(&w, 2u, 7u, ti32, 1u);          /* T1 INTEGER 32 */
    bw_rec(&w, 2u, 3u, NULL, 0u);          /* T2 FLOAT */
    uint64_t tvec[2] = { 4u, 2u };
    bw_rec(&w, 2u, 12u, tvec, 2u);         /* T3 VECTOR 4 x T2 */
    uint64_t tf[6];
    tf[0] = 0u;                            /* vararg */
    tf[1] = s->ret_type;                   /* return type */
    for (uint32_t i = 0; i < s->nparams; i++) tf[2 + i] = s->params[i];
    bw_rec(&w, 2u, 21u, tf, 2u + s->nparams); /* T4 FUNCTION */
    bw_end(&w, tb);

    /* module function record: 19 fields, name at strtab offset 0 */
    uint64_t fr[19];
    memset(fr, 0, sizeof fr);
    fr[0] = 0u;
    fr[1] = (uint64_t)strlen(s->name);
    fr[2] = 4u;                            /* function type T4 */
    fr[5] = NVMTL_AIR_SEM_LINK_EXTERNAL;
    bw_rec(&w, 2u, 8u, fr, 19u);

    /* module constants: two i32 constants (0 and 1) used by metadata indices */
    blk_t cb = bw_begin(&w, 2u, 11u, 2u);
    uint64_t setty[1] = { 1u };            /* T1 i32 */
    bw_rec(&w, 2u, 1u, setty, 1u);
    uint64_t ci0[1] = { 0u };              /* encode_signed(0) */
    bw_rec(&w, 2u, 4u, ci0, 1u);           /* value id 1: i32 0 */
    uint64_t ci1[1] = { 2u };              /* encode_signed(1) = 2 */
    bw_rec(&w, 2u, 4u, ci1, 1u);           /* value id 2: i32 1 */
    bw_end(&w, cb);

    /* metadata block: strings, values, descriptors, entry graph */
    blk_t mb = bw_begin(&w, 2u, 15u, 2u);
    /* strings indices: 0 stage, 1 air.render_target, 2 air.arg_type_name, 3 float4 */
    bw_rec_chars(&w, 2u, 1u, s->stage_name);
    bw_rec_chars(&w, 2u, 1u, "air.render_target");
    bw_rec_chars(&w, 2u, 1u, "air.arg_type_name");
    bw_rec_chars(&w, 2u, 1u, "float4");
    /* values indices:
     * 4 entry function VALUE (type T4, value id 0 = function V0)
     * 5 param0 index VALUE (type T1, value id 1 = const 0)
     * 6 param1 index VALUE (type T1, value id 2 = const 1)
     * 7 output leaf zero VALUE (type T1, value id 1 = const 0) */
    uint64_t v_entry[2] = { 4u, 0u };
    bw_rec(&w, 2u, 2u, v_entry, 2u);
    uint64_t v_p0[2] = { 1u, 1u };
    bw_rec(&w, 2u, 2u, v_p0, 2u);
    uint64_t v_p1[2] = { 1u, 2u };
    bw_rec(&w, 2u, 2u, v_p1, 2u);
    uint64_t v_zero[2] = { 1u, 1u };
    bw_rec(&w, 2u, 2u, v_zero, 2u);
    /* output leaf index 8: [air.render_target, 0, air.arg_type_name, float4] */
    uint64_t out_leaf[4] = { 2u, 8u, 3u, 4u }; /* 1-based metadata refs */
    bw_rec(&w, 2u, 3u, out_leaf, 4u);
    /* outputs node index 9: [out_leaf] */
    uint64_t outs[1] = { 9u };
    bw_rec(&w, 2u, 3u, outs, 1u);
    /* input descriptors index 10 (+i): one op referencing VALUE const i.
     * (Decoder finalize requires inputs count == param_count and each first
     * operand to be a metadata VALUE of an i32 constant equal to its index.) */
    for (uint32_t i = 0; i < s->nparams && i < 2u; i++) {
        uint64_t d[1] = { (uint64_t)(6u + i) }; /* 1-based ref to v_p0/v_p1 */
        bw_rec(&w, 2u, 3u, d, 1u);
    }
    /* inputs node */
    uint64_t ins[2];
    for (uint32_t i = 0; i < s->nparams && i < 2u; i++) ins[i] = (uint64_t)(11u + i);
    bw_rec(&w, 2u, 3u, ins, s->nparams > 2u ? 2u : s->nparams);
    /* entry node */
    uint64_t entry_ops[3] = { 5u, 10u, (uint64_t)(11u + s->nparams) };
    bw_rec(&w, 2u, 3u, entry_ops, 3u);
    /* named metadata: name + 0-based ref to entry node */
    bw_rec_chars(&w, 2u, 4u, s->stage_name);
    uint64_t named_ref[1] = { (uint64_t)(11u + s->nparams) };
    bw_rec(&w, 2u, 10u, named_ref, 1u);
    bw_end(&w, mb);

    /* function body block */
    blk_t fb = bw_begin(&w, 2u, 12u, 2u);
    uint64_t decl[1] = { 1u };
    bw_rec(&w, 2u, 1u, decl, 1u);
    if (s->ret_kind == RK_VOID) {
        bw_rec(&w, 2u, 10u, NULL, 0u);
    } else {
        /* module value count is 3 (function + two constants); args follow. */
        const uint64_t base = 3u + s->nparams;
        uint64_t rel = 0;
        if (s->ret_kind == RK_ARG) rel = base - (3u + s->ret_arg);
        else if (s->ret_kind == RK_OOB) rel = s->rel_override;
        else if (s->ret_kind == RK_FUNCVAL) rel = base; /* value id 0 = function */
        bw_rec(&w, 2u, 10u, &rel, 1u);
    }
    bw_end(&w, fb);

    bw_end(&w, mod);

    /* STRTAB block */
    blk_t sb = bw_begin(&w, 2u, 23u, 3u);
    bw_put(&w, 2u, 3u);
    bw_vbr(&w, 2u, 5u);
    bw_put(&w, 1u, 1u); bw_vbr(&w, 1u, 8u);
    bw_put(&w, 0u, 1u); bw_put(&w, 5u, 3u);
    const size_t n = strlen(s->name);
    bw_put(&w, 4u, 3u);
    bw_vbr(&w, (uint64_t)n, 6u);
    bw_align32(&w);
    for (size_t i = 0; i < n; i++) bw_put(&w, (unsigned char)s->name[i], 8u);
    bw_align32(&w);
    bw_end(&w, sb);

    const size_t bytes = w.bit / 8u;
    memcpy(fx->data, w.buf, bytes);
    fx->size = bytes;
}

static void base_spec(spec_t *s)
{
    memset(s, 0, sizeof *s);
    s->name = "item455_ps_two_arg";
    s->stage_name = "air.fragment";
    s->ret_kind = RK_ARG;
    s->ret_type = 3u;       /* T3 <4 x f32> */
    s->ret_arg = 1u;        /* return argument #1 */
    s->nparams = 2u;
    s->params[0] = 3u;      /* T3 <4 x f32> */
    s->params[1] = 3u;
}

static int run_gw(const uint8_t *data, size_t size,
                  uint32_t stage, const char *entry,
                  nvmtl_air_gateway_result_t *res, nvmtl_air_gateway_diag_t *diag)
{
    memset(res, 0, sizeof *res);
    memset(diag, 0, sizeof *diag);
    return nullarc_air_gateway_bytes_to_text_auto(
        data, size, stage, entry, NULL, 0u, res, diag);
}

static uint64_t fnv1a64(const uint8_t *p, size_t n)
{
    uint64_t h = 0xCBF29CE484222325ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 0x100000001B3ULL;
    }
    return h;
}

static uint8_t *read_file(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    rewind(f);
    uint8_t *b = (uint8_t *)malloc((size_t)sz ? (size_t)sz : 1u);
    if (!b) { fclose(f); return NULL; }
    if (sz > 0 && fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); fclose(f); return NULL; }
    fclose(f);
    *out_len = (size_t)sz;
    return b;
}

int main(int argc, char **argv)
{
    const char *real_path = argc > 1 ? argv[1] : "build/item455/fixtures/sample5_original.air";
    nvmtl_air_gateway_result_t res;
    nvmtl_air_gateway_diag_t diag;

    size_t rlen = 0;
    uint8_t *real = read_file(real_path, &rlen);
    CHECK(real != NULL);
    if (!real) { fprintf(stderr, "cannot read %s\n", real_path); return 2; }
    CHECK_EQ(rlen, 3168u);
    CHECK_EQ(fnv1a64(real, rlen), 0x2ecfdf471e5ffd61ULL);
    CHECK(real[0] == 0xDE && real[1] == 0xC0 && real[2] == 0x17 && real[3] == 0x0B);
    const uint32_t woff = (uint32_t)real[8] | ((uint32_t)real[9] << 8) |
                          ((uint32_t)real[10] << 16) | ((uint32_t)real[11] << 24);
    const uint32_t wsize = (uint32_t)real[12] | ((uint32_t)real[13] << 8) |
                           ((uint32_t)real[14] << 16) | ((uint32_t)real[15] << 24);
    CHECK_EQ(woff, 20u);
    CHECK_EQ(wsize, 3148u);
    CHECK_EQ(woff + wsize, (uint32_t)rlen);

    /* 1. Real sample 5: candidate455 passes return check -> next blocker
     * GUARD_TYPE(5) on ARRAY; baseline447 rejects at GUARD_RETURN(4). */
    int rc = run_gw(real, rlen, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                    "item329_ps_interp", &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(diag.status, NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(diag.decode_status, NVMTL_AIR_DECODE_OK);
    CHECK(res.text == NULL);
    CHECK_EQ(res.text_len, 0u);
#ifdef EXPECT_CANDIDATE_447_BASELINE
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_RETURN);
#else
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_TYPE);
    CHECK(diag.guard_reason != NVMTL_AIR_GATEWAY_GUARD_RETURN);
#endif
    nullarc_air_gateway_free(&res);

    /* 2. Real sample 5 wrong expected stage / entry must fail closed. */
    rc = run_gw(real, rlen, NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                "item329_ps_interp", &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_STAGE);
    CHECK_EQ(diag.decode_status, NVMTL_AIR_DECODE_OK);
    nullarc_air_gateway_free(&res);

    rc = run_gw(real, rlen, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                "wrong_entry", &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_ENTRY_MISMATCH);
    CHECK_EQ(diag.decode_status, NVMTL_AIR_DECODE_OK);
    nullarc_air_gateway_free(&res);

    /* 3. Real sample truncations fail closed before/at decode, no text. */
    static const size_t truncs[] = { 0u, 1u, 4u, 19u, 20u, 24u, 100u, 1000u, 3167u };
    for (size_t i = 0; i < sizeof truncs / sizeof truncs[0]; i++) {
        rc = run_gw(real, truncs[i], NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                    "item329_ps_interp", &res, &diag);
        CHECK(rc != NVMTL_AIR_GATEWAY_OK);
        CHECK(diag.status != NVMTL_AIR_GATEWAY_OK);
        CHECK(res.text == NULL);
        nullarc_air_gateway_free(&res);
    }

    /* 4. Synthetic base (NOT real success; mirrors the proven rule shape):
     * candidate455 passes return and hits later metadata guard(7); baseline447
     * rejects at return(4). */
    spec_t sp;
    fixture_t fx;
    base_spec(&sp);
    build_synthetic(&sp, &fx);
    rc = run_gw(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                sp.name, &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(diag.status, NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(diag.decode_status, NVMTL_AIR_DECODE_OK);
#ifdef EXPECT_CANDIDATE_447_BASELINE
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_RETURN);
#else
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_METADATA);
#endif
    nullarc_air_gateway_free(&res);

    /* 5. Negative: wrong param0 type (i32) -> rule rejects at GUARD_RETURN. */
    base_spec(&sp);
    sp.params[0] = 1u; /* i32, param1/return still vec4f32 */
    build_synthetic(&sp, &fx);
    rc = run_gw(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                sp.name, &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(diag.decode_status, NVMTL_AIR_DECODE_OK);
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_RETURN);
    nullarc_air_gateway_free(&res);

    /* 6. Negative: wrong return type (i32 i32-returning fragment). */
    base_spec(&sp);
    sp.ret_type = 1u; /* i32 */
    sp.params[1] = 1u;
    build_synthetic(&sp, &fx);
    rc = run_gw(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                sp.name, &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(diag.decode_status, NVMTL_AIR_DECODE_OK);
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_RETURN);
    nullarc_air_gateway_free(&res);

    /* 7. Negative: wrong return reference (argument #0 instead of #1). */
    base_spec(&sp);
    sp.ret_arg = 0u;
    build_synthetic(&sp, &fx);
    rc = run_gw(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                sp.name, &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(diag.decode_status, NVMTL_AIR_DECODE_OK);
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_RETURN);
    nullarc_air_gateway_free(&res);

    /* 8. Negative: missing parameter (1 param, RET can no longer name arg #1;
     * the relative reference lands on an i32 constant) -> decoder reject. */
    base_spec(&sp);
    sp.nparams = 1u;
    sp.params[0] = 3u;
    sp.ret_kind = RK_OOB;
    sp.rel_override = 2u;
    build_synthetic(&sp, &fx);
    rc = run_gw(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                sp.name, &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK_EQ(diag.status, NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK(diag.decode_status != NVMTL_AIR_DECODE_OK);
    CHECK(res.text == NULL);
    nullarc_air_gateway_free(&res);

    /* 9. Negative: out-of-range return reference -> decoder reject. */
    base_spec(&sp);
    sp.ret_kind = RK_OOB;
    sp.rel_override = 99u;
    build_synthetic(&sp, &fx);
    rc = run_gw(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                sp.name, &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK(diag.decode_status != NVMTL_AIR_DECODE_OK);
    nullarc_air_gateway_free(&res);

    /* 10. Negative: unknown return semantics (void RET on non-void function). */
    base_spec(&sp);
    sp.ret_kind = RK_VOID;
    build_synthetic(&sp, &fx);
    rc = run_gw(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                sp.name, &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK(diag.decode_status != NVMTL_AIR_DECODE_OK);
    nullarc_air_gateway_free(&res);

    /* 11. Negative: unknown/non-value return semantics (RET of function V0). */
    base_spec(&sp);
    sp.ret_kind = RK_FUNCVAL;
    build_synthetic(&sp, &fx);
    rc = run_gw(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                sp.name, &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK(diag.decode_status != NVMTL_AIR_DECODE_OK);
    nullarc_air_gateway_free(&res);

    /* 12. Negative: wrong named stage (air.vertex) while asking fragment. */
    base_spec(&sp);
    sp.stage_name = "air.vertex";
    build_synthetic(&sp, &fx);
    rc = run_gw(fx.data, fx.size, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                sp.name, &res, &diag);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK_EQ(diag.decode_status, NVMTL_AIR_DECODE_OK);
    CHECK_EQ(diag.guard_reason, NVMTL_AIR_GATEWAY_GUARD_STAGE);
    nullarc_air_gateway_free(&res);

    /* 13. Negative: truncated synthetic bitcode fails closed. */
    base_spec(&sp);
    build_synthetic(&sp, &fx);
    for (size_t cut = 1u; cut < fx.size; cut += 17u) {
        rc = run_gw(fx.data, cut, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                    sp.name, &res, &diag);
        CHECK(rc != NVMTL_AIR_GATEWAY_OK);
        CHECK(res.text == NULL);
        nullarc_air_gateway_free(&res);
    }

    free(real);
    printf("test_item455_fragment_return_arg1: checks=%d failures=%d\n",
           g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
