/*
 * NullArc - Item 339 AIR TYPE_BLOCK table regression tests.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Original hand-authored LLVM bitstream fixtures (no LLVM code or tools).
 * Covers the measured real type-table budgets, STRUCT/ARRAY/legacy POINTER
 * shapes and address spaces, legal forward pointers versus illegal value
 * recursion, NUM_ENTRY/count/arity/integer-overflow validation, deferred
 * semantic rejection of known-but-unsupported real forms, truncation and
 * strict unknown-record refusal. Built without sanitizers here and again by
 * tests/test_item339_air_type_table.py under ASan/UBSan.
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

#define BUF_BYTES (262144u)
typedef struct { uint8_t buf[BUF_BYTES]; size_t bit; } bw_t;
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
static void bw_def_literal(bw_t *w, uint32_t lit)
{
    bw_put(w, 1u, 1u); bw_vbr(w, lit, 8u);
}
static void bw_def_blob(bw_t *w)
{
    bw_put(w, 0u, 1u); bw_put(w, 5u, 3u);
}

typedef struct {
    uint32_t code;
    uint32_t nops;
    uint64_t ops[64];
} trec_t;

static trec_t g_custom[NVMTL_AIR_SEM_MAX_TYPES + 16u];
static bw_t g_bw;

static void rec_clear(trec_t *r, uint32_t code)
{
    memset(r, 0, sizeof *r);
    r->code = code;
}
static void rec_ops1(trec_t *r, uint32_t code, uint64_t a)
{
    rec_clear(r, code);
    r->nops = 1; r->ops[0] = a;
}
static void rec_ops2(trec_t *r, uint32_t code, uint64_t a, uint64_t b)
{
    rec_clear(r, code);
    r->nops = 2; r->ops[0] = a; r->ops[1] = b;
}
static void rec_ops3(trec_t *r, uint32_t code, uint64_t a, uint64_t b, uint64_t c)
{
    rec_clear(r, code);
    r->nops = 3; r->ops[0] = a; r->ops[1] = b; r->ops[2] = c;
}

/* Builds the standard small supported module around a custom type list.
 * Prefix types: 0=void, 1=opaque ptr(0), 2=i32; then custom types; the final
 * type is always FUNCTION i32(i32). numentry_override >= 0 replaces the
 * emitted NUM_ENTRY operand; numentry_mode: 0 normal, 1 duplicate record,
 * 2 omit record. */
static void build_bin(bw_t *w, const trec_t *custom, uint32_t ncustom,
                      int64_t numentry_override, int numentry_mode)
{
    bw_init(w);
    bw_raw_magic(w);
    uint32_t ncustom_types = 0u;
    for (uint32_t i = 0; i < ncustom; i++)
        if (custom[i].code != 19u) ncustom_types++;
    const uint32_t fn_id = 3u + ncustom_types;
    blk_t mod = bw_begin_block(w, 2u, 8u, 2u);
    uint64_t v[1] = { 2u };
    bw_rec(w, 2u, 1u, v, 1u);
    bw_rec_chars(w, 2u, 2u, "air64-apple-macosx15.0.0");

    blk_t tb = bw_begin_block(w, 2u, 17u, 2u);
    if (numentry_mode != 2) {
        uint64_t ne[1] = {
            (uint64_t)(numentry_override >= 0 ? numentry_override
                                              : (int64_t)(fn_id + 1u))
        };
        bw_rec(w, 2u, 1u, ne, 1u);
        if (numentry_mode == 1) bw_rec(w, 2u, 1u, ne, 1u);
    }
    /* prefix */
    bw_rec(w, 2u, 2u, NULL, 0u); /* 0: void */
    uint64_t zp[1] = { 1u };
    bw_rec(w, 2u, 25u, zp, 1u);  /* 1: opaque ptr addrspace 1 */
    uint64_t iw[1] = { 32u };
    bw_rec(w, 2u, 7u, iw, 1u);   /* 2: i32 */
    for (uint32_t i = 0; i < ncustom; i++)
        bw_rec(w, 2u, custom[i].code, custom[i].ops, custom[i].nops);
    uint64_t fty[3] = { 0u, 2u, 2u };
    bw_rec(w, 2u, 21u, fty, 3u); /* fn: i32(i32) */
    bw_end_block(w, tb);

    /* module function record */
    uint64_t mfn[19];
    memset(mfn, 0, sizeof mfn);
    mfn[0] = 0u;
    mfn[1] = 6u;
    mfn[2] = fn_id;
    mfn[5] = NVMTL_AIR_SEM_LINK_EXTERNAL;
    bw_rec(w, 2u, 8u, mfn, 19u);

    /* module constants: i32 zero */
    {
        blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
        uint64_t ty[1] = { 2u };
        bw_rec(w, 2u, 1u, ty, 1u);
        uint64_t z[1] = { 0u };
        bw_rec(w, 2u, 4u, z, 1u);
        bw_end_block(w, cb);
    }
    /* metadata: same minimal AIR kernel graph as Item 303 fixtures */
    {
        blk_t mb = bw_begin_block(w, 2u, 15u, 2u);
        bw_rec_chars(w, 2u, 1u, "air.arg_type_name");
        bw_rec_chars(w, 2u, 1u, "uint");
        bw_rec_chars(w, 2u, 1u, "air.arg_name");
        bw_rec_chars(w, 2u, 1u, "x");
        uint64_t vm[2] = { 2u, 1u };
        bw_rec(w, 2u, 2u, vm, 2u); /* md4 value i32 const */
        uint64_t vmf[2] = { 1u, 0u };
        bw_rec(w, 2u, 2u, vmf, 2u); /* md5 value ptr @kernel */
        uint64_t arg[5] = { 5u, 1u, 2u, 3u, 4u };
        bw_rec(w, 2u, 3u, arg, 5u); /* md6 arg desc */
        uint64_t in[1] = { 7u };
        bw_rec(w, 2u, 3u, in, 1u); /* md7 inputs */
        bw_rec(w, 2u, 3u, NULL, 0u); /* md8 outputs */
        uint64_t entry[3] = { 6u, 9u, 8u };
        bw_rec(w, 2u, 3u, entry, 3u); /* md9 entry */
        bw_rec_chars(w, 2u, 4u, "air.kernel");
        uint64_t nr[1] = { 9u };
        bw_rec(w, 2u, 10u, nr, 1u);
        bw_end_block(w, mb);
    }
    /* function body: one block, return i32 42 */
    {
        blk_t fb = bw_begin_block(w, 2u, 12u, 2u);
        uint64_t nb[1] = { 1u };
        bw_rec(w, 2u, 1u, nb, 1u);
        blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
        uint64_t ty[1] = { 2u };
        bw_rec(w, 2u, 1u, ty, 1u);
        uint64_t iv[1] = { 84u };
        bw_rec(w, 2u, 4u, iv, 1u);
        bw_end_block(w, cb);
        uint64_t rel[1] = { 1u };
        bw_rec(w, 2u, 10u, rel, 1u);
        bw_end_block(w, fb);
    }
    bw_end_block(w, mod);
    /* top-level STRTAB */
    {
        blk_t sb = bw_begin_block(w, 2u, 23u, 3u);
        bw_def_begin(w, 3u, 2u);
        bw_def_literal(w, 1u);
        bw_def_blob(w);
        bw_put(w, 4u, 3u);
        bw_vbr(w, 6u, 6u);
        bw_align32(w);
        const char *nm = "kernel";
        for (size_t i = 0; i < 6u; i++) bw_put(w, (unsigned char)nm[i], 8u);
        bw_align32(w);
        bw_end_block(w, sb);
    }
}

static int decode_bin(const bw_t *w, uint32_t flags,
                      nvmtl_air_decode_info_t *info,
                      nvmtl_air_sem_module_t *mod,
                      nvmtl_air_decode_error_t *err)
{
    memset(info, 0, sizeof *info);
    memset(mod, 0, sizeof *mod);
    memset(err, 0, sizeof *err);
    return nvmtl_air_decode_semantic_ex(w->buf, w->bit / 8u, flags,
                                        info, mod, err);
}

static int run_custom(const trec_t *custom, uint32_t ncustom, uint32_t flags,
                      int64_t numentry_override, int numentry_mode,
                      nvmtl_air_sem_module_t *mod, nvmtl_air_decode_error_t *err)
{
    build_bin(&g_bw, custom, ncustom, numentry_override, numentry_mode);
    nvmtl_air_decode_info_t info;
    return decode_bin(&g_bw, flags, &info, mod, err);
}

static void expect_fail_br(const trec_t *custom, uint32_t ncustom, uint32_t flags,
                           int64_t numentry_override, int numentry_mode,
                           int want, uint32_t want_block, uint32_t want_rec,
                           const char *label)
{
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    const int rc = run_custom(custom, ncustom, flags, numentry_override,
                              numentry_mode, &mod, &err);
    g_checks++;
    if (rc != want) {
        fprintf(stderr, "FAIL %s: rc=%d (%s) expected %d (%s)\n", label, rc,
                nvmtl_air_decode_status_str(rc), want,
                nvmtl_air_decode_status_str(want));
        g_failures++;
        return;
    }
    if (want_block != UINT32_MAX) {
        g_checks++;
        if (err.block_id != want_block || err.record_code != want_rec) {
            fprintf(stderr, "FAIL %s: err block=%u rec=%u expected %u/%u\n",
                    label, err.block_id, err.record_code, want_block, want_rec);
            g_failures++;
        }
    }
}

static void test_valid_large_and_nested(void)
{
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;

    /* Budget boundary: exactly NVMTL_AIR_SEM_MAX_TYPES types is valid. */
    for (uint32_t i = 0; i < NVMTL_AIR_SEM_MAX_TYPES - 4u; i++) {
        rec_ops1(&g_custom[i], 25u, 0u); /* opaque pointer */
    }
    CHECK_EQ(run_custom(g_custom, NVMTL_AIR_SEM_MAX_TYPES - 4u,
                        NVMTL_AIR_SEMANTIC_FLAG_NONE, -1, 0, &mod, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.type_count, NVMTL_AIR_SEM_MAX_TYPES);

    /* Real measured maximum table size (286) with mixed supported shapes. */
    {
        const uint32_t n = 282u; /* 3 prefix + 282 + 1 fn = 286 */
        for (uint32_t i = 7u; i < n; i++) rec_ops1(&g_custom[i], 25u, 0u);
        /* Build valid array/pointer/struct mix without forward value refs. */
        rec_ops1(&g_custom[0], 7u, 8u);              /* t3: i8 */
        rec_ops1(&g_custom[1], 7u, 64u);             /* t4: i64 */
        rec_ops2(&g_custom[2], 8u, 3u, 2u);          /* t5: ptr addrspace2 to i8 */
        rec_ops2(&g_custom[3], 11u, 32768u, 3u);     /* t6: [32768 x i8] */
        rec_ops3(&g_custom[4], 18u, 0u, 5u, 3u);     /* t7: {ptr, i8} */
        rec_ops2(&g_custom[5], 8u, 7u, 0u);          /* t8: ptr to struct */
        rec_ops1(&g_custom[6], 25u, 0u);             /* opaque ptr */
        CHECK_EQ(run_custom(g_custom, n, NVMTL_AIR_SEMANTIC_FLAG_NONE,
                            -1, 0, &mod, &err), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod.type_count, 286u);
        CHECK_EQ(mod.types[5].kind, NVMTL_AIR_SEM_TYPE_POINTER);
        CHECK_EQ(mod.types[5].addrspace, 2u);
        CHECK_EQ(mod.types[5].pointee_type, 3u);
        CHECK_EQ(mod.types[6].kind, NVMTL_AIR_SEM_TYPE_ARRAY);
        CHECK_EQ(mod.types[6].array_len, 32768u);
        CHECK_EQ(mod.types[6].elem_type, 3u);
        CHECK_EQ(mod.types[7].kind, NVMTL_AIR_SEM_TYPE_STRUCT);
        CHECK_EQ(mod.types[7].field_count, 2u);
        CHECK_EQ(mod.types[7].field_types[0], 5u);
        CHECK_EQ(mod.types[7].field_types[1], 3u);
        CHECK_EQ(mod.types[8].pointee_type, 7u);
    }

    /* Nested real-shape table: float4 vector, array, packed/named structs,
     * legacy pointer with addrspace 4, function type with 41 parameters. */
    {
        rec_clear(&g_custom[0], 3u);                  /* 3: float */
        rec_ops2(&g_custom[1], 12u, 4u, 3u);          /* 4: <4 x float> */
        rec_ops2(&g_custom[2], 11u, 32768u, 4u);      /* 5: [32768 x <4 x float>] */
        rec_ops3(&g_custom[3], 18u, 1u, 4u, 5u);      /* 6: packed {vec, arr} */
        rec_clear(&g_custom[4], 19u);                 /* 7: STRUCT_NAME */
        const char *nm = "struct.Nested";
        g_custom[4].nops = (uint32_t)strlen(nm);
        for (uint32_t i = 0; i < g_custom[4].nops; i++)
            g_custom[4].ops[i] = (unsigned char)nm[i];
        /* type ids: c0=3, c1=4, c2=5, c3=6, c4 name (not a type),
         * c5=7, c6=8, c7=9, c8=10, c9=11 */
        rec_ops2(&g_custom[5], 20u, 0u, 6u);          /* 7: named struct {6} */
        rec_ops2(&g_custom[6], 8u, 7u, 4u);           /* 8: ptr addrspace4 to 7 */
        rec_clear(&g_custom[7], 21u);                 /* 9: 41-param fn type */
        g_custom[7].nops = 2u + 41u;
        g_custom[7].ops[0] = 0u;
        g_custom[7].ops[1] = 6u;
        for (uint32_t i = 0; i < 41u; i++) g_custom[7].ops[2u + i] = (i & 1u) ? 8u : 3u;
        rec_clear(&g_custom[8], 10u);                 /* 10: half */
        rec_clear(&g_custom[9], 16u);                 /* 11: metadata */
        /* Item 2W: half and metadata declarations are strict, not deferred. */
        CHECK_EQ(run_custom(g_custom, 10u,
                            NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                            &mod, &err), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod.types[10].kind, NVMTL_AIR_SEM_TYPE_HALF);
        CHECK_EQ(mod.types[10].float_bits, 16u);
        CHECK_EQ(mod.types[11].kind, NVMTL_AIR_SEM_TYPE_METADATA);

        /* The 8-record subset (without half/metadata) decodes identically. */
        CHECK_EQ(run_custom(g_custom, 8u,
                            NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                            &mod, &err), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod.types[6].kind, NVMTL_AIR_SEM_TYPE_STRUCT);
        CHECK_EQ(mod.types[6].is_packed, 1u);
        CHECK_EQ(mod.types[6].field_count, 2u);
        CHECK_EQ(mod.types[7].kind, NVMTL_AIR_SEM_TYPE_STRUCT);
        CHECK_EQ(mod.types[7].is_named, 1u);
        CHECK_EQ(mod.types[7].field_count, 1u);
        CHECK_EQ(mod.types[7].field_types[0], 6u);
        CHECK_EQ(mod.types[8].kind, NVMTL_AIR_SEM_TYPE_POINTER);
        CHECK_EQ(mod.types[8].addrspace, 4u);
        CHECK_EQ(mod.types[8].pointee_type, 7u);
        CHECK_EQ(mod.types[5].kind, NVMTL_AIR_SEM_TYPE_ARRAY);
        CHECK_EQ(mod.types[5].array_len, 32768u);
        CHECK_EQ(mod.types[9].param_count, 41u);
        CHECK_EQ(mod.types[9].param_types[40], 3u);
    }

    /* Legal forward pointer: ptr type 3 -> struct type 5, struct fields
     * point back to ptr and i32 (recursive struct through a pointer). */
    {
        rec_ops2(&g_custom[0], 8u, 5u, 2u);           /* 3: ptr fwd to 5 */
        rec_ops1(&g_custom[1], 7u, 64u);              /* 4: i64 */
        rec_ops3(&g_custom[2], 18u, 0u, 3u, 2u);      /* 5: {ptr3, i32} */
        CHECK_EQ(run_custom(g_custom, 3u, NVMTL_AIR_SEMANTIC_FLAG_NONE,
                            -1, 0, &mod, &err), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod.types[3].kind, NVMTL_AIR_SEM_TYPE_POINTER);
        CHECK_EQ(mod.types[3].addrspace, 2u);
        CHECK_EQ(mod.types[3].pointee_type, 5u);
        CHECK_EQ(mod.types[5].field_count, 2u);
    }

    /* All observed legacy address spaces 0..4 and 56-field/48-param budgets. */
    {
        for (uint32_t as = 0; as <= 4u; as++) {
            rec_ops2(&g_custom[0], 8u, 2u, as);
            CHECK_EQ(run_custom(g_custom, 1u, NVMTL_AIR_SEMANTIC_FLAG_NONE,
                                -1, 0, &mod, &err), NVMTL_AIR_DECODE_OK);
            CHECK_EQ(mod.types[3].addrspace, as);
        }
        rec_clear(&g_custom[0], 18u);
        g_custom[0].nops = 1u + NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS;
        g_custom[0].ops[0] = 0u;
        for (uint32_t i = 0; i < NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS; i++)
            g_custom[0].ops[1u + i] = 2u;
        CHECK_EQ(run_custom(g_custom, 1u, NVMTL_AIR_SEMANTIC_FLAG_NONE,
                            -1, 0, &mod, &err), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod.types[3].field_count, NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS);

        rec_clear(&g_custom[0], 21u);
        g_custom[0].nops = 2u + NVMTL_AIR_SEM_MAX_TYPE_PARAMS;
        g_custom[0].ops[0] = 0u;
        g_custom[0].ops[1] = 2u;
        for (uint32_t i = 0; i < NVMTL_AIR_SEM_MAX_TYPE_PARAMS; i++)
            g_custom[0].ops[2u + i] = 2u;
        CHECK_EQ(run_custom(g_custom, 1u, NVMTL_AIR_SEMANTIC_FLAG_NONE,
                            -1, 0, &mod, &err), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod.types[3].param_count, NVMTL_AIR_SEM_MAX_TYPE_PARAMS);

        rec_ops2(&g_custom[0], 11u, NVMTL_AIR_SEM_MAX_ARRAY_ELEMENTS, 2u);
        CHECK_EQ(run_custom(g_custom, 1u, NVMTL_AIR_SEMANTIC_FLAG_NONE,
                            -1, 0, &mod, &err), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod.types[3].array_len, NVMTL_AIR_SEM_MAX_ARRAY_ELEMENTS);

        rec_clear(&g_custom[0], 19u);
        g_custom[0].nops = NVMTL_AIR_SEM_MAX_STRUCT_NAME;
        for (uint32_t i = 0; i < g_custom[0].nops; i++)
            g_custom[0].ops[i] = (uint64_t)('a' + (i % 26u));
        rec_ops2(&g_custom[1], 20u, 0u, 2u);
        CHECK_EQ(run_custom(g_custom, 2u, NVMTL_AIR_SEMANTIC_FLAG_NONE,
                            -1, 0, &mod, &err), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod.types[3].is_named, 1u);
    }
}

static void test_count_arity_and_overflow(void)
{
    trec_t *r = g_custom;

    /* NUM_ENTRY presence, multiplicity and mismatch. */
    expect_fail_br(NULL, 0u, 0u, 3, 0, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                   17u, UINT32_MAX, "numentry too low");
    expect_fail_br(NULL, 0u, 0u, 5, 0, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                   17u, UINT32_MAX, "numentry too high");
    expect_fail_br(NULL, 0u, 0u, -1, 1, NVMTL_AIR_DECODE_ERR_MALFORMED,
                   17u, 1u, "duplicate numentry");
    expect_fail_br(NULL, 0u, 0u, -1, 2, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                   17u, UINT32_MAX, "missing numentry");
    expect_fail_br(NULL, 0u, 0u, NVMTL_AIR_SEM_MAX_TYPES + 1,
                   0, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 17u, 1u,
                   "numentry over budget");

    /* Actual type records beyond the budget, with NUM_ENTRY inside budget. */
    {
        const uint32_t n = NVMTL_AIR_SEM_MAX_TYPES - 3u; /* total +fn = 513 */
        for (uint32_t i = 0; i < n; i++) rec_ops1(&g_custom[i], 25u, 0u);
        expect_fail_br(g_custom, n, 0u, NVMTL_AIR_SEM_MAX_TYPES, 0,
                       NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 17u, 21u,
                       "actual type count over budget");
    }

    /* Over-budget struct fields/params/array/name. */
    rec_clear(&r[0], 18u);
    r[0].nops = 1u + NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS + 1u;
    r[0].ops[0] = 0u;
    for (uint32_t i = 0; i < NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS + 1u; i++)
        r[0].ops[1u + i] = 2u;
    if (r[0].nops < 64u)
        expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                       17u, 18u, "struct field budget");

    rec_clear(&r[0], 21u);
    r[0].nops = 2u + NVMTL_AIR_SEM_MAX_TYPE_PARAMS + 1u;
    r[0].ops[0] = 0u;
    r[0].ops[1] = 2u;
    for (uint32_t i = 0; i < NVMTL_AIR_SEM_MAX_TYPE_PARAMS + 1u; i++)
        r[0].ops[2u + i] = 2u;
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                   17u, 21u, "function param budget");

    rec_ops2(&r[0], 11u, (uint64_t)NVMTL_AIR_SEM_MAX_ARRAY_ELEMENTS + 1u, 2u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                   17u, 11u, "array length budget");
    rec_ops2(&r[0], 11u, UINT64_MAX, 2u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                   17u, 11u, "array length huge overflow");

    rec_clear(&r[0], 19u);
    r[0].nops = NVMTL_AIR_SEM_MAX_STRUCT_NAME + 1u;
    for (uint32_t i = 0; i < r[0].nops; i++) r[0].ops[i] = 'a';
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                   17u, 19u, "struct name length budget");

    /* Wrong record arity and integer-overflow operands. */
    rec_ops1(&r[0], 2u, 0u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_MALFORMED,
                   17u, 2u, "void arity");
    rec_clear(&r[0], 7u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_MALFORMED,
                   17u, 7u, "integer missing width");
    rec_ops1(&r[0], 7u, 0u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_MALFORMED,
                   17u, 7u, "integer zero width");
    rec_ops1(&r[0], 7u, 65u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                   17u, 7u, "integer width over 64");
    rec_ops1(&r[0], 8u, 2u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_MALFORMED,
                   17u, 8u, "legacy pointer arity");
    rec_ops2(&r[0], 8u, 2u, UINT64_MAX);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_MALFORMED,
                   17u, 8u, "legacy pointer addrspace overflow");
    rec_ops2(&r[0], 8u, UINT64_MAX, 0u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                   17u, 8u, "legacy pointer pointee overflow");
    rec_ops1(&r[0], 11u, 1u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_MALFORMED,
                   17u, 11u, "array arity");
    rec_ops2(&r[0], 12u, 4u, 0u);
    expect_fail_br(r, 1u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 17u, 12u,
                   "vector void element");
    rec_clear(&r[0], 18u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_MALFORMED,
                   17u, 18u, "struct arity");
    rec_ops1(&r[0], 18u, 2u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_MALFORMED,
                   17u, 18u, "struct packed flag");
    rec_ops1(&r[0], 6u, 1u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_MALFORMED,
                   17u, 6u, "opaque operand shape");
    rec_ops1(&r[0], 25u, UINT64_MAX);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_MALFORMED,
                   17u, 25u, "opaque pointer addrspace overflow");
    rec_ops3(&r[0], 21u, 1u, 2u, 2u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                   17u, 21u, "vararg function type");
    rec_ops3(&r[0], 21u, 0u, 99u, 2u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                   17u, 21u, "function ret out of range");
    rec_ops3(&r[0], 21u, 0u, 2u, 99u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                   17u, 21u, "function param out of range");
    rec_ops1(&r[0], 19u, 0u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_MALFORMED,
                   17u, 19u, "struct name NUL char");
    rec_ops1(&r[0], 19u, 0x7fu);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_MALFORMED,
                   17u, 19u, "struct name high char");
}

static void test_illegal_recursion_and_unknown(void)
{
    trec_t *r = g_custom;

    /* Value recursion/forward value references are illegal even though a
     * forward pointer is legal. */
    rec_ops2(&r[0], 18u, 0u, 3u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                   17u, 18u, "struct self field");
    rec_ops2(&r[0], 18u, 0u, 4u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                   17u, 18u, "struct forward field");
    rec_ops2(&r[0], 11u, 2u, 3u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                   17u, 11u, "array self element");
    rec_ops2(&r[0], 12u, 4u, 3u);
    expect_fail_br(r, 1u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 17u, 12u,
                   "vector self element");
    rec_ops3(&r[0], 21u, 0u, 3u, 2u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                   17u, 21u, "function self return");
    rec_ops2(&r[0], 8u, 3u, 0u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                   17u, 8u, "pointer self reference");
    rec_ops2(&r[0], 8u, 99u, 0u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                   17u, 8u, "forward pointer beyond numentry");

    /* Dangling/duplicate struct names. */
    rec_clear(&r[0], 19u);
    r[0].nops = 3u; r[0].ops[0] = 'a'; r[0].ops[1] = 'b'; r[0].ops[2] = 'c';
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_MALFORMED,
                   17u, 21u, "dangling struct name before next record");
    rec_clear(&r[1], 19u);
    r[1].nops = 3u; r[1].ops[0] = 'd'; r[1].ops[1] = 'e'; r[1].ops[2] = 'f';
    expect_fail_br(r, 2u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_MALFORMED,
                   17u, 19u, "duplicate struct name");

    /* Unknown / unimplemented type records stay fail-closed. */
    rec_clear(&r[0], 4u); /* DOUBLE */
    expect_fail_br(r, 1u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 17u, 4u,
                   "double record still refused");
    rec_clear(&r[0], 9u); /* FUNCTION_OLD */
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                   17u, 9u, "legacy function type refused");
    rec_clear(&r[0], 13u); /* X86_FP80 */
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                   17u, 13u, "x86_fp80 refused");
    rec_clear(&r[0], 99u);
    expect_fail_br(r, 1u, 0u, -1, 0, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                   17u, 99u, "unknown type record");

    /* Remaining deferred form still preserves originating coordinates. */
    rec_clear(&r[0], 3u); /* float under flags=0 */
    expect_fail_br(r, 1u, 0u, -1, 0,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 17u, 3u,
                   "float type flags=0");
    /* Item 2X: LABEL declarations are strict, not deferred. */

    /* BUFFER_OPS address-space narrowing still applies to legacy pointers. */
    rec_ops2(&r[0], 8u, 2u, 2u);
    expect_fail_br(r, 1u, NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS, -1, 0,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 17u, 8u,
                   "buffer ops rejects addrspace2 legacy pointer");
    expect_fail_br(NULL, 0u, 2u, -1, 0, NVMTL_AIR_DECODE_ERR_ARG,
                   UINT32_MAX, UINT32_MAX, "unknown flags");
}

static void test_deferred_types_strict(void)
{
    trec_t *r = g_custom;
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    const char *opq = "struct.Opaque";

    /* OPAQUE naming: STRUCT_NAME + OPAQUE is a named incomplete type. */
    rec_clear(&r[0], 19u);
    r[0].nops = (uint32_t)strlen(opq);
    for (uint32_t i = 0; i < r[0].nops; i++)
        r[0].ops[i] = (unsigned char)opq[i];
    rec_ops1(&r[1], 6u, 0u);
    rec_ops2(&r[2], 8u, 3u, 0u);
    rec_ops3(&r[3], 18u, 0u, 4u, 2u);
    CHECK_EQ(run_custom(r, 4u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                        &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.types[3].kind, NVMTL_AIR_SEM_TYPE_OPAQUE);
    CHECK_EQ(mod.types[3].is_named, 1u);
    CHECK_EQ(mod.types[4].kind, NVMTL_AIR_SEM_TYPE_POINTER);
    CHECK_EQ(mod.types[4].pointee_type, 3u);
    CHECK_EQ(mod.types[5].kind, NVMTL_AIR_SEM_TYPE_STRUCT);
    CHECK_EQ(mod.types[5].field_types[0], 4u);

    /* Unnamed opaque declaration is a valid opaque type value. */
    rec_ops1(&r[0], 6u, 0u);
    CHECK_EQ(run_custom(r, 1u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                        &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.types[3].kind, NVMTL_AIR_SEM_TYPE_OPAQUE);
    CHECK_EQ(mod.types[3].is_named, 0u);

    /* Forward legacy pointer to a later named opaque type is legal. */
    rec_ops2(&r[0], 8u, 4u, 0u);
    rec_clear(&r[1], 19u);
    r[1].nops = 1u; r[1].ops[0] = 'S';
    rec_ops1(&r[2], 6u, 0u);
    CHECK_EQ(run_custom(r, 3u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                        &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.types[3].kind, NVMTL_AIR_SEM_TYPE_POINTER);
    CHECK_EQ(mod.types[3].pointee_type, 4u);
    CHECK_EQ(mod.types[4].kind, NVMTL_AIR_SEM_TYPE_OPAQUE);
    CHECK_EQ(mod.types[4].is_named, 1u);

    /* Incomplete type restrictions: opaque is never usable by value. */
    rec_ops1(&r[0], 6u, 0u);
    rec_ops2(&r[1], 11u, 2u, 3u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 17u, 11u,
                   "opaque array element");
    rec_ops1(&r[0], 6u, 0u);
    rec_ops2(&r[1], 18u, 0u, 3u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 17u, 18u,
                   "opaque struct field");
    rec_ops1(&r[0], 6u, 0u);
    rec_ops2(&r[1], 12u, 4u, 3u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 17u, 12u,
                   "opaque vector element");
    rec_ops1(&r[0], 6u, 0u);
    rec_ops2(&r[1], 21u, 0u, 3u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 17u, 21u,
                   "opaque function return");
    rec_ops1(&r[0], 6u, 0u);
    rec_ops3(&r[1], 21u, 0u, 2u, 3u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 17u, 21u,
                   "opaque function param");

    /* STRUCT_NAME may only name STRUCT_NAMED or OPAQUE. */
    rec_clear(&r[0], 19u);
    r[0].nops = 1u; r[0].ops[0] = 'S';
    rec_clear(&r[1], 10u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_MALFORMED, 17u, 10u,
                   "struct name before half");
    rec_clear(&r[0], 19u);
    r[0].nops = 1u; r[0].ops[0] = 'S';
    rec_clear(&r[1], 16u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_MALFORMED, 17u, 16u,
                   "struct name before metadata");

    /* HALF: strict 16-bit f16 representation in declarations and layouts. */
    rec_clear(&r[0], 10u);
    CHECK_EQ(run_custom(r, 1u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                        &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.types[3].kind, NVMTL_AIR_SEM_TYPE_HALF);
    CHECK_EQ(mod.types[3].float_bits, 16u);

    rec_clear(&r[0], 10u);
    rec_ops2(&r[1], 11u, 2u, 3u);
    rec_ops3(&r[2], 18u, 0u, 3u, 3u);
    rec_ops2(&r[3], 12u, 4u, 3u);
    rec_ops3(&r[4], 21u, 0u, 3u, 3u);
    rec_ops2(&r[5], 8u, 3u, 0u);
    CHECK_EQ(run_custom(r, 6u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                        &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.types[3].kind, NVMTL_AIR_SEM_TYPE_HALF);
    CHECK_EQ(mod.types[3].float_bits, 16u);
    CHECK_EQ(mod.types[4].kind, NVMTL_AIR_SEM_TYPE_ARRAY);
    CHECK_EQ(mod.types[4].elem_type, 3u);
    CHECK_EQ(mod.types[5].kind, NVMTL_AIR_SEM_TYPE_STRUCT);
    CHECK_EQ(mod.types[5].field_count, 2u);
    CHECK_EQ(mod.types[5].field_types[0], 3u);
    CHECK_EQ(mod.types[6].kind, NVMTL_AIR_SEM_TYPE_VECTOR);
    CHECK_EQ(mod.types[6].elem_type, 3u);
    CHECK_EQ(mod.types[7].kind, NVMTL_AIR_SEM_TYPE_FUNCTION);
    CHECK_EQ(mod.types[7].ret_type, 3u);
    CHECK_EQ(mod.types[7].param_count, 1u);
    CHECK_EQ(mod.types[7].param_types[0], 3u);
    CHECK_EQ(mod.types[8].kind, NVMTL_AIR_SEM_TYPE_POINTER);
    CHECK_EQ(mod.types[8].pointee_type, 3u);

    /* Flag-gated vector declaration still defers without FLOAT_VECTOR. */
    rec_clear(&r[0], 10u);
    rec_ops2(&r[1], 12u, 4u, 3u);
    expect_fail_br(r, 2u, 0u, -1, 0,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 17u, 12u,
                   "vector of half flags=0 deferred");

    /* Wrong widths/shapes are rejected. */
    rec_ops1(&r[0], 10u, 16u);
    expect_fail_br(r, 1u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_MALFORMED, 17u, 10u,
                   "half carries width operand");
    rec_ops1(&r[0], 7u, 24u);
    expect_fail_br(r, 1u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 17u, 7u,
                   "integer width 24 rejected");
    rec_ops1(&r[0], 7u, 128u);
    expect_fail_br(r, 1u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 17u, 7u,
                   "integer width 128 rejected");

    /* METADATA legal references: declaration + intrinsic function-type param. */
    rec_clear(&r[0], 16u);
    CHECK_EQ(run_custom(r, 1u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                        &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.types[3].kind, NVMTL_AIR_SEM_TYPE_METADATA);
    rec_clear(&r[0], 16u);
    rec_ops3(&r[1], 21u, 0u, 0u, 3u);
    CHECK_EQ(run_custom(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                        &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.types[3].kind, NVMTL_AIR_SEM_TYPE_METADATA);
    CHECK_EQ(mod.types[4].kind, NVMTL_AIR_SEM_TYPE_FUNCTION);
    CHECK_EQ(mod.types[4].ret_type, 0u);
    CHECK_EQ(mod.types[4].param_count, 1u);
    CHECK_EQ(mod.types[4].param_types[0], 3u);

    /* Illegal metadata references stay rejected. */
    rec_clear(&r[0], 16u);
    rec_ops2(&r[1], 8u, 3u, 0u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 17u, 8u,
                   "pointer to metadata");
    rec_ops2(&r[0], 8u, 4u, 0u);
    rec_clear(&r[1], 16u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 17u, UINT32_MAX,
                   "forward pointer to metadata");
    rec_clear(&r[0], 16u);
    rec_ops2(&r[1], 21u, 0u, 3u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 17u, 21u,
                   "metadata function return");
    rec_clear(&r[0], 16u);
    rec_ops2(&r[1], 18u, 0u, 3u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 17u, 18u,
                   "metadata struct field");
    rec_clear(&r[0], 16u);
    rec_ops2(&r[1], 11u, 2u, 3u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 17u, 11u,
                   "metadata array element");
    rec_clear(&r[0], 16u);
    rec_ops2(&r[1], 12u, 4u, 3u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 17u, 12u,
                   "metadata vector element");

    /* Unresolved/forward metadata type reference and shape arity. */
    rec_ops3(&r[0], 21u, 0u, 0u, 4u);
    rec_clear(&r[1], 16u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 17u, 21u,
                   "forward metadata param unresolved");
    rec_ops1(&r[0], 16u, 0u);
    expect_fail_br(r, 1u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_MALFORMED, 17u, 16u,
                   "metadata arity");

    /* Out-of-bounds and value recursion checks still apply to new forms. */
    rec_ops2(&r[0], 11u, 2u, 99u);
    expect_fail_br(r, 1u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 17u, 11u,
                   "array unresolved element");
    rec_clear(&r[0], 10u);
    rec_ops2(&r[1], 12u, 4u, 4u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 17u, 12u,
                   "vector of half self recursion");
}

static void test_label_strict(void)
{
    trec_t *r = g_custom;
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;

    /* Item 2X: zero-operand LABEL declaration is strict under both flag
     * subsets and is retained as a non-value type. */
    rec_clear(&r[0], 5u);
    CHECK_EQ(run_custom(r, 1u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                        &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.type_count, 5u);
    CHECK_EQ(mod.types[3].kind, NVMTL_AIR_SEM_TYPE_LABEL);
    rec_clear(&r[0], 5u);
    CHECK_EQ(run_custom(r, 1u, 0u, -1, 0, &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.types[3].kind, NVMTL_AIR_SEM_TYPE_LABEL);

    /* Illegal arity and STRUCT_NAME attachment are malformed. */
    rec_ops1(&r[0], 5u, 0u);
    expect_fail_br(r, 1u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_MALFORMED, 17u, 5u,
                   "label arity operand");
    rec_clear(&r[0], 19u);
    r[0].nops = 1u; r[0].ops[0] = 'S';
    rec_clear(&r[1], 5u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_MALFORMED, 17u, 5u,
                   "struct name before label");

    /* LABEL is never a value: function parameter/return, aggregate field or
     * element, and pointer pointee references are rejected. */
    rec_clear(&r[0], 5u);
    rec_ops3(&r[1], 21u, 0u, 2u, 3u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 17u, 21u,
                   "label function param");
    rec_clear(&r[0], 5u);
    rec_ops2(&r[1], 21u, 0u, 3u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 17u, 21u,
                   "label function return");
    rec_clear(&r[0], 5u);
    rec_ops2(&r[1], 18u, 0u, 3u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 17u, 18u,
                   "label struct field");
    rec_clear(&r[0], 5u);
    rec_ops2(&r[1], 11u, 2u, 3u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 17u, 11u,
                   "label array element");
    rec_clear(&r[0], 5u);
    rec_ops2(&r[1], 12u, 4u, 3u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 17u, 12u,
                   "label vector element");
    rec_clear(&r[0], 5u);
    rec_ops2(&r[1], 8u, 3u, 0u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 17u, 8u,
                   "pointer to label");
    rec_ops2(&r[0], 8u, 4u, 0u);
    rec_clear(&r[1], 5u);
    expect_fail_br(r, 2u, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, -1, 0,
                   NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 17u, UINT32_MAX,
                   "forward pointer to label");
}

static void test_truncation(void)
{
    trec_t *r = g_custom;
    rec_ops2(&r[0], 8u, 5u, 2u);
    rec_ops1(&r[1], 7u, 64u);
    rec_ops3(&r[2], 18u, 0u, 3u, 2u);
    build_bin(&g_bw, r, 3u, -1, 0);
    const size_t total = g_bw.bit / 8u;
    CHECK(total > 64u);
    for (size_t cut = 0; cut < total; cut++) {
        nvmtl_air_decode_info_t info;
        nvmtl_air_sem_module_t mod;
        nvmtl_air_decode_error_t err;
        memset(&info, 0, sizeof info);
        memset(&mod, 0, sizeof mod);
        memset(&err, 0, sizeof err);
        const int rc = nvmtl_air_decode_semantic_ex(g_bw.buf, cut, 0u,
                                                    &info, &mod, &err);
        g_checks++;
        if (rc == NVMTL_AIR_DECODE_OK) {
            fprintf(stderr, "FAIL truncation accepted at %zu/%zu\n", cut, total);
            g_failures++;
            break;
        }
    }
    /* Also truncate a large boundary table at record boundaries. */
    for (uint32_t i = 0; i < NVMTL_AIR_SEM_MAX_TYPES - 4u; i++)
        rec_ops1(&g_custom[i], 25u, 0u);
    build_bin(&g_bw, g_custom, NVMTL_AIR_SEM_MAX_TYPES - 4u, -1, 0);
    const size_t big = g_bw.bit / 8u;
    for (size_t cut = big - 1u; cut > big - 64u && cut > 0u; cut--) {
        nvmtl_air_decode_info_t info;
        nvmtl_air_sem_module_t mod;
        nvmtl_air_decode_error_t err;
        memset(&mod, 0, sizeof mod);
        memset(&err, 0, sizeof err);
        const int rc = nvmtl_air_decode_semantic_ex(g_bw.buf, cut, 0u,
                                                    &info, &mod, &err);
        g_checks++;
        if (rc == NVMTL_AIR_DECODE_OK) {
            fprintf(stderr, "FAIL large truncation accepted at %zu/%zu\n", cut, big);
            g_failures++;
            break;
        }
    }
}

int main(void)
{
    test_valid_large_and_nested();
    test_count_arity_and_overflow();
    test_illegal_recursion_and_unknown();
    test_deferred_types_strict();
    test_label_strict();
    test_truncation();
    if (g_failures) {
        fprintf(stderr, "test_item339_air_type_table: %d failure(s) in %d checks\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_item339_air_type_table: OK (%d checks; strictly CPU-only, "
           "hand-authored binary fixtures)\n", g_checks);
    return 0;
}
