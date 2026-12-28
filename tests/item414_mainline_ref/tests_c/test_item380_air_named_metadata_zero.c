/*
 * NullArc - Item 380 AIR named metadata entry argument-index closure tests.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hand-authored LLVM bitstream fixtures (no LLVM code or tools). Verifies the
 * finalize closure of the named metadata entry descriptor chain when an
 * integer argument index is encoded as CST_CODE_NULL (block 11 record 2) of an
 * integer type (the legal zero value), alongside the existing CST_CODE_INTEGER
 * encoding. Covers legal closure (fragment/kernel/vertex, 0 and multi-param
 * graphs), bad references, wrong constant/type/value domains, illegal cycles
 * in the descriptor chain, missing bindings/lists/operands, the exact 128-ref
 * named budget boundary and fail-closed zero publication on every failure.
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

#define MDW 4u
typedef struct { uint8_t buf[262144]; size_t bit; } bw_t;
typedef struct { size_t len_pos; size_t body_start; unsigned width; } blk_t;
typedef struct {
    uint32_t code;
    const uint64_t *ops;
    uint32_t nops;
} md_ent_t;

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

/* Module TYPE_BLOCK: 0 void, 1 opaque ptr addrspace(0), 2 i32, 3 function
 * i32(i32 x nparams). */
static void emit_types(bw_t *w, uint32_t nparams)
{
    blk_t b = bw_begin_block(w, 2u, 17u, 2u);
    uint64_t ne[1] = { 4u };
    bw_rec(w, 2u, 1u, ne, 1u);
    bw_rec(w, 2u, 2u, NULL, 0u);                 /* 0: void */
    uint64_t as0[1] = { 0u };
    bw_rec(w, 2u, 25u, as0, 1u);                 /* 1: opaque ptr addrspace(0) */
    uint64_t iw[1] = { 32u };
    bw_rec(w, 2u, 7u, iw, 1u);                   /* 2: i32 */
    uint64_t fn[8];
    fn[0] = 0u;                                  /* vararg = 0 */
    fn[1] = 2u;                                  /* return i32 */
    for (uint32_t i = 0; i < nparams && i < 6u; i++) fn[2u + i] = 2u;
    bw_rec(w, 2u, 21u, fn, 2u + nparams);        /* 3: i32(i32 x nparams) */
    bw_end_block(w, b);
}

static void emit_function_record(bw_t *w)
{
    uint64_t fn[19];
    memset(fn, 0, sizeof fn);
    fn[0] = 0u;         /* "kernel" at STRTAB offset 0 */
    fn[1] = 6u;
    fn[2] = 3u;         /* type 3 = i32(i32 x nparams) */
    bw_rec(w, 2u, 8u, fn, 19u);
}

enum {
    ENC_INT = 0,        /* CST_CODE_INTEGER with the exact parameter index */
    ENC_NULL_INT = 1,   /* CST_CODE_NULL of i32 (legal integer zero) */
    ENC_NULL_PTR = 2,   /* CST_CODE_NULL of ptr (wrong type) */
    ENC_UNDEF = 3,      /* CST_CODE_UNDEF i32 (non-executable) */
    ENC_POISON = 4,     /* CST_CODE_POISON i32 (non-executable) */
    ENC_INT_ONE = 5,    /* CST_CODE_INTEGER 1 (wrong for index 0) */
    ENC_INT_ZERO = 6,   /* CST_CODE_INTEGER 0 (wrong for index > 0) */
    ENC_INT_NEG1 = 7    /* CST_CODE_INTEGER -1 (wrong for any index) */
};

static uint64_t enc_signed(int64_t v)
{
    if (v >= 0) return (uint64_t)v << 1;
    return ((uint64_t)(-v) << 1) | 1u;
}

/* Emit module CONSTANTS_BLOCK constants for each parameter index encoding;
 * returns the absolute module value id and type id of each constant. */
static void emit_constants(bw_t *w, uint32_t nparams, const int *enc,
                           uint64_t *val_ids, uint32_t *type_ids)
{
    blk_t b = bw_begin_block(w, 2u, 11u, 2u);
    uint32_t cur_type = UINT32_MAX;
    uint64_t next_vid = 1u; /* value 0 is the defined function record */
    for (uint32_t i = 0; i < nparams; i++) {
        uint32_t want_t = (enc[i] == ENC_NULL_PTR) ? 1u : 2u;
        if (cur_type != want_t) {
            uint64_t t[1] = { want_t };
            bw_rec(w, 2u, 1u, t, 1u);           /* SETTYPE */
            cur_type = want_t;
        }
        switch (enc[i]) {
        case ENC_NULL_INT:
        case ENC_NULL_PTR:
            bw_rec(w, 2u, 2u, NULL, 0u);        /* CST_CODE_NULL */
            break;
        case ENC_UNDEF:
            bw_rec(w, 2u, 3u, NULL, 0u);        /* CST_CODE_UNDEF */
            break;
        case ENC_POISON:
            bw_rec(w, 2u, 26u, NULL, 0u);       /* CST_CODE_POISON */
            break;
        case ENC_INT_ONE: {
            uint64_t iv = enc_signed(1);
            bw_rec(w, 2u, 4u, &iv, 1u);
            break;
        }
        case ENC_INT_ZERO: {
            uint64_t iv = enc_signed(0);
            bw_rec(w, 2u, 4u, &iv, 1u);
            break;
        }
        case ENC_INT_NEG1: {
            uint64_t iv = enc_signed(-1);
            bw_rec(w, 2u, 4u, &iv, 1u);
            break;
        }
        case ENC_INT:
        default: {
            uint64_t iv = enc_signed((int64_t)i);
            bw_rec(w, 2u, 4u, &iv, 1u);         /* CST_CODE_INTEGER i */
            break;
        }
        }
        val_ids[i] = next_vid++;
        type_ids[i] = want_t;
    }
    bw_end_block(w, b);
}

static void emit_function_body(bw_t *w)
{
    blk_t b = bw_begin_block(w, 2u, 12u, 2u);
    uint64_t nb = 1u;
    bw_rec(w, 2u, 1u, &nb, 1u);                 /* DECLAREBLOCKS 1 */
    blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
    uint64_t ty = 2u;
    bw_rec(w, 2u, 1u, &ty, 1u);                 /* SETTYPE i32 */
    uint64_t val = enc_signed(84);
    bw_rec(w, 2u, 4u, &val, 1u);                /* INTEGER 84 */
    bw_end_block(w, cb);
    uint64_t ret[1] = { 1u };                   /* relative id -> local const */
    bw_rec(w, 2u, 10u, ret, 1u);                /* RET */
    bw_end_block(w, b);
}

static void emit_strtab(bw_t *w)
{
    static const char nm[] = "kernelgx";
    blk_t b = bw_begin_block(w, 2u, 23u, 3u);
    bw_put(w, 2u, 3u); bw_vbr(w, 2u, 5u);
    bw_put(w, 1u, 1u); bw_vbr(w, 1u, 8u);
    bw_put(w, 0u, 1u); bw_put(w, 5u, 3u);
    const size_t n = sizeof nm - 1u;
    bw_put(w, 4u, 3u);
    bw_vbr(w, (uint64_t)n, 6u);
    bw_align32(w);
    for (size_t i = 0; i < n; i++) bw_put(w, (unsigned char)nm[i], 8u);
    bw_align32(w);
    bw_end_block(w, b);
}

enum {
    M_NONE = 0,
    M_NO_BINDING,
    M_NAME_ONLY,
    M_LIST_ONLY,
    M_EMPTY_LIST,
    M_NO_STAGE,
    M_SIX_BINDINGS,
    M_REF_OOB,
    M_REF_VALUE,
    M_ENTRY_OP2,
    M_ENTRY_FN_NODE,
    M_ENTRY_FN_CONST,
    M_ENTRY_INPUTS_VALUE,
    M_INPUTS_COUNT_MISMATCH,
    M_ARG_KIND_VALUE,
    M_ARG_EMPTY,
    M_ARG_NULL_OPERAND,
    M_ARG_OPERAND_NODE,
    M_ARG_SELF_CYCLE,
    M_INPUTS_SELF_CYCLE,
    M_ENTRY_SELF_CYCLE,
    M_NODE_OOB,
    M_VALUE_TYPE_MISMATCH,
    M_BUDGET_128,
    M_BUDGET_129
};

typedef struct {
    const char *stage;
    uint32_t nparams;
    int enc[4];
    int mutation;
} spec_t;

static void spec_init(spec_t *s, const char *stage, uint32_t nparams)
{
    memset(s, 0, sizeof *s);
    s->stage = stage;
    s->nparams = nparams;
    for (uint32_t i = 0; i < nparams; i++) s->enc[i] = ENC_INT;
    s->mutation = M_NONE;
}

static void emit_named_list(bw_t *w, const char *name,
                            const uint64_t *refs, uint32_t nrefs)
{
    bw_rec_chars(w, MDW, 4u, name);
    bw_rec(w, MDW, 10u, refs, nrefs);
}

/* Build a complete raw-magic AIR module with the requested named metadata
 * descriptor shape/mutation. Metadata index layout (0-based):
 *   [0..p-1] VALUE constant metadata, [p..2p-1] NODE arg descriptors,
 *   [2p] outputs NODE, [2p+1] inputs NODE, [2p+2] function VALUE metadata,
 *   [2p+3] entry NODE. */
static void build_module(bw_t *w, const spec_t *s)
{
    const uint32_t p = s->nparams;
    const uint32_t out_md = 2u * p;
    const uint32_t in_md = 2u * p + 1u;
    const uint32_t fn_md = 2u * p + 2u;
    const uint32_t entry_md = 2u * p + 3u;
    const uint32_t md_count = 2u * p + 4u;
    uint64_t val_ids[4] = { 0, 0, 0, 0 };
    uint32_t type_ids[4] = { 0, 0, 0, 0 };
    bw_init(w);
    bw_raw_magic(w);
    blk_t mod = bw_begin_block(w, 2u, 8u, 2u);
    uint64_t ver[1] = { 2u };
    bw_rec(w, 2u, 1u, ver, 1u);
    bw_rec_chars(w, 2u, 2u, "air64-apple-macosx15.0.0");
    emit_types(w, p);
    emit_function_record(w);
    emit_constants(w, p, s->enc, val_ids, type_ids);

    blk_t mb = bw_begin_block(w, 2u, 15u, MDW);
    /* [0..p-1] VALUE metadata for the parameter-index constants. */
    for (uint32_t i = 0; i < p; i++) {
        uint64_t v[2] = { type_ids[i], val_ids[i] };
        if (s->mutation == M_VALUE_TYPE_MISMATCH && i == 0u)
            v[0] = 1u; /* pointer type does not match the i32 constant */
        bw_rec(w, MDW, 2u, v, 2u);
    }
    /* [p..2p-1] NODE argument descriptors; operand[0] is the index VALUE. */
    for (uint32_t i = 0; i < p; i++) {
        uint64_t op[1] = { (uint64_t)i + 1u }; /* wire 1-based metadata id */
        uint32_t nops = 1u;
        if (s->mutation == M_ARG_EMPTY) {
            nops = 0u;
        } else if (s->mutation == M_ARG_NULL_OPERAND) {
            op[0] = 0u;
        } else if (s->mutation == M_ARG_OPERAND_NODE) {
            op[0] = (uint64_t)out_md + 1u;
        } else if (s->mutation == M_ARG_SELF_CYCLE) {
            op[0] = (uint64_t)(p + i) + 1u;
        } else if (s->mutation == M_NODE_OOB) {
            op[0] = (uint64_t)md_count + 1u;
        }
        bw_rec(w, MDW, 3u, op, nops);
    }
    /* outputs NODE: one null operand (non-empty for fragment/vertex). */
    {
        uint64_t op[1] = { 0u };
        bw_rec(w, MDW, 3u, op, 1u);
    }
    /* inputs NODE: one operand per parameter (0-based metadata index + 1). */
    {
        uint64_t op[4] = { 0, 0, 0, 0 };
        uint32_t nops = p;
        for (uint32_t i = 0; i < p; i++) op[i] = (uint64_t)(p + i) + 1u;
        if (s->mutation == M_INPUTS_COUNT_MISMATCH && nops > 0u) nops -= 1u;
        if (s->mutation == M_ARG_KIND_VALUE && nops > 0u) op[0] = 1u;
        if (s->mutation == M_INPUTS_SELF_CYCLE && nops > 0u)
            op[0] = (uint64_t)in_md + 1u;
        bw_rec(w, MDW, 3u, op, nops);
    }
    /* function VALUE metadata (pointer type to function value id 0, or a
     * wrong constant value for M_ENTRY_FN_CONST). */
    {
        uint64_t fnmeta[2] = { 1u, 0u };
        if (s->mutation == M_ENTRY_FN_CONST) {
            fnmeta[0] = 2u;
            fnmeta[1] = val_ids[0];
        }
        bw_rec(w, MDW, 2u, fnmeta, 2u);
    }
    /* entry NODE: !{function VALUE, outputs NODE, inputs NODE}. */
    {
        uint64_t op[3];
        op[0] = (uint64_t)fn_md + 1u;
        op[1] = (uint64_t)out_md + 1u;
        op[2] = (uint64_t)in_md + 1u;
        uint32_t nops = 3u;
        if (s->mutation == M_ENTRY_OP2) nops = 2u;
        if (s->mutation == M_ENTRY_FN_NODE) op[0] = (uint64_t)out_md + 1u;
        if (s->mutation == M_ENTRY_INPUTS_VALUE) op[2] = 1u;
        if (s->mutation == M_ENTRY_SELF_CYCLE) op[0] = (uint64_t)entry_md + 1u;
        bw_rec(w, MDW, 3u, op, nops);
    }
    if (s->mutation == M_BUDGET_128 || s->mutation == M_BUDGET_129) {
        uint64_t refs[64];
        for (uint32_t i = 0; i < 64u; i++) refs[i] = out_md;
        emit_named_list(w, "llvm.module.flags", refs, 64u);
        const uint32_t n2 = (s->mutation == M_BUDGET_128) ? 63u : 64u;
        emit_named_list(w, "llvm.ident", refs, n2);
        uint64_t sref[1] = { entry_md };
        emit_named_list(w, s->stage, sref, 1u);
    } else if (s->mutation == M_SIX_BINDINGS) {
        uint64_t r0 = out_md;
        emit_named_list(w, "llvm.module.flags", &r0, 1u);
        emit_named_list(w, "llvm.ident", &r0, 1u);
        emit_named_list(w, "air.version", &r0, 1u);
        emit_named_list(w, "air.language_version", &r0, 1u);
        emit_named_list(w, "air.compile_options", &r0, 1u);
        uint64_t r1 = entry_md;
        emit_named_list(w, s->stage, &r1, 1u);
    } else if (s->mutation == M_NO_BINDING) {
        /* no record 4/10 pair at all */
    } else if (s->mutation == M_NAME_ONLY) {
        bw_rec_chars(w, MDW, 4u, s->stage);
    } else if (s->mutation == M_LIST_ONLY) {
        uint64_t ref[1] = { entry_md };
        bw_rec(w, MDW, 10u, ref, 1u);
    } else if (s->mutation == M_EMPTY_LIST) {
        bw_rec_chars(w, MDW, 4u, s->stage);
        bw_rec(w, MDW, 10u, NULL, 0u);
    } else if (s->mutation == M_NO_STAGE) {
        uint64_t r[1] = { out_md };
        emit_named_list(w, "llvm.module.flags", r, 1u);
    } else {
        if (s->mutation == M_REF_OOB) {
            uint64_t r[1] = { entry_md + 10u };
            emit_named_list(w, "llvm.module.flags", r, 1u);
        } else if (s->mutation == M_REF_VALUE) {
            uint64_t r[1] = { 0u };
            emit_named_list(w, "llvm.module.flags", r, 1u);
        } else {
            uint64_t r[1] = { out_md };
            emit_named_list(w, "llvm.module.flags", r, 1u);
        }
        uint64_t sref[1] = { entry_md };
        if (s->mutation == M_REF_OOB) sref[0] = entry_md + 10u;
        emit_named_list(w, s->stage, sref, 1u);
    }
    bw_end_block(w, mb);
    emit_function_body(w);
    bw_end_block(w, mod);
    emit_strtab(w);
}

static int decode_buf(const bw_t *w, uint32_t flags,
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

static void check_no_publish(const nvmtl_air_sem_module_t *mod)
{
    CHECK_EQ(mod->md_count, 0u);
    CHECK_EQ(mod->md_string_count, 0u);
    CHECK_EQ(mod->md_node_count, 0u);
    CHECK_EQ(mod->md_named_count, 0u);
    CHECK_EQ(mod->md_named_ref_count, 0u);
    CHECK_EQ(mod->md_name_binding_count, 0u);
    CHECK_EQ(mod->md_attachment_count, 0u);
    CHECK_EQ(mod->md_index_pair_count, 0u);
    CHECK_EQ(mod->md_index_entry_count, 0u);
    CHECK_EQ(mod->const_count, 0u);
    CHECK_EQ(mod->value_count, 0u);
    CHECK_EQ(mod->type_count, 0u);
    CHECK_EQ(mod->func_count, 0u);
    CHECK_EQ(mod->air_stage, NVMTL_AIR_SEM_STAGE_NONE);
    CHECK_EQ(mod->air_entry_node, 0u);
    CHECK_EQ(mod->air_entry_function, 0u);
    CHECK_EQ(mod->air_outputs_node, 0u);
    CHECK_EQ(mod->air_inputs_node, 0u);
    CHECK_EQ(mod->air_entry_name[0], 0);
}

static int expect_fail(const bw_t *w, uint32_t flags, int status,
                       uint32_t block, uint32_t record, const char *label)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    nvmtl_air_decode_error_t err;
    if (!mod) { g_failures++; return -1; }
    const int rc = decode_buf(w, flags, &info, mod, &err);
    g_checks++;
    if (rc != status || err.status != status ||
        err.block_id != block || err.record_code != record) {
        fprintf(stderr, "FAIL %s: rc=%d status=%d block=%u record=%u "
                "(want %d block=%u record=%u)\n", label, rc, err.status,
                err.block_id, err.record_code, status, block, record);
        g_failures++;
    }
    check_no_publish(mod);
    free(mod);
    return rc;
}

static int expect_ok(const bw_t *w, uint32_t flags,
                     nvmtl_air_sem_module_t *mod, const char *label)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    const int rc = decode_buf(w, flags, &info, mod, &err);
    g_checks++;
    if (rc != NVMTL_AIR_DECODE_OK || err.status != NVMTL_AIR_DECODE_OK) {
        fprintf(stderr, "FAIL %s: rc=%d status=%d block=%u record=%u\n",
                label, rc, err.status, err.block_id, err.record_code);
        g_failures++;
    }
    return rc;
}

static void test_legal_closure(void)
{
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (!mod) { g_failures++; return; }
    bw_t w;
    spec_t sp;

    /* Sample-122-shaped descriptor graph: fragment, 2 parameters, parameter
     * index 0 encoded as CST_CODE_NULL i32 (legal zero) and index 1 as
     * CST_CODE_INTEGER 1. */
    spec_init(&sp, "air.fragment", 2u);
    sp.enc[0] = ENC_NULL_INT;
    sp.enc[1] = ENC_INT;
    build_module(&w, &sp);
    CHECK_EQ(expect_ok(&w, 1u, mod, "fragment null-int arg0"), 0);
    const uint32_t p = 2u;
    CHECK_EQ(mod->air_stage, NVMTL_AIR_SEM_STAGE_FRAGMENT);
    CHECK(strcmp(mod->air_entry_name, "air.fragment") == 0);
    CHECK_EQ(mod->air_entry_function, 0u);
    CHECK_EQ(mod->air_entry_node, 2u * p + 3u);
    CHECK_EQ(mod->air_outputs_node, 2u * p);
    CHECK_EQ(mod->air_inputs_node, 2u * p + 1u);
    CHECK_EQ(mod->md_count, 2u * p + 4u);
    CHECK_EQ(mod->md_named_count, 2u);
    CHECK_EQ(mod->md_named_ref_count, 2u);
    CHECK(strcmp(mod->md_named[0].name, "llvm.module.flags") == 0);
    CHECK(strcmp(mod->md_named[1].name, "air.fragment") == 0);
    CHECK_EQ(mod->const_count, 3u); /* two module + one function-local const */
    CHECK_EQ(mod->constants[0].kind, NVMTL_AIR_SEM_CONST_NULL);
    CHECK_EQ(mod->constants[0].type_id, 2u);
    CHECK_EQ(mod->constants[0].signed_value, 0);
    CHECK_EQ(mod->constants[0].executable, 1u);
    CHECK_EQ(mod->constants[1].kind, NVMTL_AIR_SEM_CONST_INTEGER);
    CHECK_EQ(mod->constants[1].signed_value, 1);
    CHECK_EQ(mod->constants[1].executable, 1u);
    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t tlen = 0u;
    nvmtl_air_decode_error_t err;
    CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK(tlen > 0u);
    CHECK(strstr(text, "!air.fragment = !{!") != NULL);

    /* Existing CST_CODE_INTEGER zero encoding remains accepted. */
    spec_init(&sp, "air.kernel", 1u);
    sp.enc[0] = ENC_INT;
    build_module(&w, &sp);
    CHECK_EQ(expect_ok(&w, 1u, mod, "kernel integer-0 arg0"), 0);
    CHECK_EQ(mod->air_stage, NVMTL_AIR_SEM_STAGE_KERNEL);
    CHECK(strcmp(mod->air_entry_name, "air.kernel") == 0);
    CHECK_EQ(mod->constants[0].kind, NVMTL_AIR_SEM_CONST_INTEGER);
    CHECK_EQ(mod->constants[0].signed_value, 0);

    /* Vertex stage with CST_CODE_INTEGER zero. */
    spec_init(&sp, "air.vertex", 1u);
    build_module(&w, &sp);
    CHECK_EQ(expect_ok(&w, 1u, mod, "vertex integer-0 arg0"), 0);
    CHECK_EQ(mod->air_stage, NVMTL_AIR_SEM_STAGE_VERTEX);

    /* Three parameters: NULL is only integer zero, so arg0 NULL + arg1/arg2
     * exact INTEGER indices close legally. */
    spec_init(&sp, "air.fragment", 3u);
    sp.enc[0] = ENC_NULL_INT;
    sp.enc[1] = ENC_INT;
    sp.enc[2] = ENC_INT;
    build_module(&w, &sp);
    CHECK_EQ(expect_ok(&w, 1u, mod, "fragment 3-param arg0-null"), 0);
    CHECK_EQ(mod->constants[0].kind, NVMTL_AIR_SEM_CONST_NULL);
    CHECK_EQ(mod->constants[1].signed_value, 1);
    CHECK_EQ(mod->constants[2].signed_value, 2);

    /* Six measured named metadata names in real order, with the stage last. */
    spec_init(&sp, "air.fragment", 1u);
    sp.enc[0] = ENC_NULL_INT;
    sp.mutation = M_SIX_BINDINGS;
    build_module(&w, &sp);
    CHECK_EQ(expect_ok(&w, 1u, mod, "six measured named bindings"), 0);
    CHECK_EQ(mod->md_named_count, 6u);
    CHECK_EQ(mod->md_named_ref_count, 6u);
    CHECK(strcmp(mod->md_named[5].name, "air.fragment") == 0);

    /* Exact 128-ref named binding budget closes legally. */
    spec_init(&sp, "air.fragment", 1u);
    sp.mutation = M_BUDGET_128;
    build_module(&w, &sp);
    CHECK_EQ(expect_ok(&w, 1u, mod, "named ref budget 128"), 0);
    CHECK_EQ(mod->md_named_count, 3u);
    CHECK_EQ(mod->md_named_ref_count, 128u);
    CHECK_EQ(mod->air_stage, NVMTL_AIR_SEM_STAGE_FRAGMENT);
    free(mod);
}

static void test_wrong_types_and_values(void)
{
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (!mod) { g_failures++; return; }
    bw_t w;
    spec_t sp;

    /* Pointer NULL as parameter index 0: NULL is not an integer type. */
    spec_init(&sp, "air.fragment", 1u);
    sp.enc[0] = ENC_NULL_PTR;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "arg0 pointer NULL wrong type");

    /* Non-executable UNDEF / POISON i32 as parameter index 0. */
    spec_init(&sp, "air.fragment", 1u);
    sp.enc[0] = ENC_UNDEF;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "arg0 UNDEF non-executable");
    spec_init(&sp, "air.fragment", 1u);
    sp.enc[0] = ENC_POISON;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "arg0 POISON non-executable");

    /* Wrong integer values for the parameter index. */
    spec_init(&sp, "air.fragment", 1u);
    sp.enc[0] = ENC_INT_ONE;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "arg0 INTEGER 1 wrong value");
    spec_init(&sp, "air.fragment", 1u);
    sp.enc[0] = ENC_INT_NEG1;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "arg0 INTEGER -1 wrong value");

    /* Second parameter zero (NULL or INTEGER 0) is a wrong index. */
    spec_init(&sp, "air.fragment", 2u);
    sp.enc[1] = ENC_NULL_INT;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "arg1 NULL i32 is zero not index 1");
    spec_init(&sp, "air.fragment", 2u);
    sp.enc[1] = ENC_INT_ZERO;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "arg1 INTEGER 0 wrong value");

    /* Metadata VALUE type mismatch for the constant is caught in record 2. */
    spec_init(&sp, "air.fragment", 1u);
    sp.enc[0] = ENC_NULL_INT;
    sp.mutation = M_VALUE_TYPE_MISMATCH;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 2u,
                "metadata value type mismatch");
    free(mod);
}

static void test_bad_references_cycles_missing(void)
{
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (!mod) { g_failures++; return; }
    bw_t w;
    spec_t sp;

    spec_init(&sp, "air.fragment", 1u);
    sp.enc[0] = ENC_NULL_INT;

    /* Bad named references / wrong domain. */
    sp.mutation = M_REF_OOB;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "named ref out of range");
    sp.mutation = M_REF_VALUE;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "named ref to VALUE metadata");

    /* Entry descriptor shape/domain errors. */
    sp.mutation = M_ENTRY_OP2;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "entry operand count 2");
    sp.mutation = M_ENTRY_FN_NODE;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "entry function metadata is NODE");
    sp.mutation = M_ENTRY_FN_CONST;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "entry function VALUE is a constant not function");
    sp.mutation = M_ENTRY_INPUTS_VALUE;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "entry inputs operand is VALUE not NODE");

    /* Inputs descriptor count/domain/operand errors. */
    sp.mutation = M_INPUTS_COUNT_MISMATCH;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "inputs operand count != param count");
    sp.mutation = M_ARG_KIND_VALUE;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "inputs item is VALUE not NODE");
    sp.mutation = M_ARG_EMPTY;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "arg descriptor has no index operand");
    sp.mutation = M_ARG_NULL_OPERAND;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "arg descriptor index operand is null");
    sp.mutation = M_ARG_OPERAND_NODE;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "arg index points to NODE not VALUE");
    sp.mutation = M_NODE_OOB;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 3u,
                "node operand out of range");

    /* Illegal cycles in the descriptor chain. */
    sp.mutation = M_ARG_SELF_CYCLE;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "arg descriptor self cycle");
    sp.mutation = M_INPUTS_SELF_CYCLE;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "inputs descriptor self cycle");
    sp.mutation = M_ENTRY_SELF_CYCLE;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "entry descriptor self cycle");

    /* Missing bindings. */
    sp.mutation = M_NO_BINDING;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "no named metadata binding");
    sp.mutation = M_NO_STAGE;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "no stage named metadata binding");
    sp.mutation = M_NAME_ONLY;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, UINT32_MAX,
                "name without ref list");
    sp.mutation = M_LIST_ONLY;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 10u,
                "ref list without name");
    sp.mutation = M_EMPTY_LIST;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 10u,
                "empty named ref list");

    /* Budget boundary: one ref over 128 fails closed with no publication. */
    spec_init(&sp, "air.fragment", 1u);
    sp.mutation = M_BUDGET_129;
    build_module(&w, &sp);
    expect_fail(&w, 1u, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 15u, 10u,
                "named ref budget 129");
    free(mod);
}

int main(void)
{
    test_legal_closure();
    test_wrong_types_and_values();
    test_bad_references_cycles_missing();
    if (g_failures) {
        fprintf(stderr, "test_item380_air_named_metadata_zero: %d failure(s)\n",
                g_failures);
        return 1;
    }
    printf("test_item380_air_named_metadata_zero: OK (%d checks)\n", g_checks);
    return 0;
}
