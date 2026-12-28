/*
 * NullArc - Item 369 integrated AIR metadata index (record 38/39) tests.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hand-authored LLVM bitstream fixtures (no LLVM code or tools) combining the
 * Item 366 base (Item 364 multi-definition / shared value numbering / 624
 * budget + Item 363 METADATA_STRINGS, shared metadata table, forward
 * references, block 22 kind table and block 16 attachment) with the Item 365
 * METADATA_INDEX_OFFSET (record 38) / METADATA_INDEX (record 39) differential
 * bit-offset index validation. Covers the positive indexed multi-definition
 * module (text and counts identical to the non-indexed legacy form) and
 * fail-closed wrong-target, out-of-bounds span, missing record 38/39 pair,
 * truncated input, 64-bit prefix overflow and no-partial-publish cases.
 * Strictly CPU-only offline.
 */
#include "nvmtl_air_decode.h"

_Static_assert(NVMTL_AIR_SEM_MAX_VALUES == 624u, "624 shared value budget");
_Static_assert(sizeof(nvmtl_air_sem_module_t) == 1241496u,
               "Item 372 merged module layout");
_Static_assert(NVMTL_AIR_SEM_MAX_MODULE_BYTES == 1280u * 1024u,
               "merged 1280 KiB ceiling");
_Static_assert(NVMTL_AIR_SEM_MAX_MD_INDEX_ENTRIES == 512u,
               "Item 365 index entry budget");
_Static_assert(NVMTL_AIR_SEM_MAX_MD_INDEX_SPAN_BITS == 65536u,
               "Item 365 index span budget");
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
typedef struct { uint8_t buf[131072]; size_t bit; } bw_t;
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

/* Blob builder for the measured METADATA_STRINGS format. */
typedef struct {
    uint8_t data[16384];
    size_t bits;
    size_t off;
    size_t len;
} mdblob_t;

static void blob_put6(mdblob_t *b, uint64_t v)
{
    for (unsigned i = 0; i < 6u; i++) {
        const size_t p = b->bits + i;
        if ((v >> i) & 1u) b->data[p >> 3] |= (uint8_t)(1u << (p & 7u));
    }
    b->bits += 6u;
}
static void blob_make(mdblob_t *b, const char *const *strs, uint32_t n)
{
    memset(b, 0, sizeof *b);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t v = (uint64_t)strlen(strs[i]);
        for (;;) {
            uint64_t chunk = v & 31u;
            v >>= 5;
            if (v) chunk |= 32u;
            blob_put6(b, chunk);
            if (!v) break;
        }
    }
    const size_t hdr_bytes = (b->bits + 7u) / 8u;
    b->off = (hdr_bytes + 3u) & ~(size_t)3u;
    size_t pos = b->off;
    for (uint32_t i = 0; i < n; i++) {
        const size_t l = strlen(strs[i]);
        memcpy(b->data + pos, strs[i], l);
        pos += l;
    }
    b->len = pos;
}

/* Local abbreviation id 4: [literal 35][vbr6 count][vbr6 offset][blob]. */
static void bw_def_rec35(bw_t *w, unsigned width)
{
    bw_put(w, 2u, width);
    bw_vbr(w, 4u, 5u);
    bw_put(w, 1u, 1u); bw_vbr(w, 35u, 8u);
    bw_put(w, 0u, 1u); bw_put(w, 2u, 3u); bw_vbr(w, 6u, 5u);
    bw_put(w, 0u, 1u); bw_put(w, 2u, 3u); bw_vbr(w, 6u, 5u);
    bw_put(w, 0u, 1u); bw_put(w, 5u, 3u);
}
static void bw_emit_rec35(bw_t *w, unsigned width, uint64_t count,
                          uint64_t off, const uint8_t *blob, size_t len)
{
    bw_put(w, 4u, width);
    bw_vbr(w, count, 6u);
    bw_vbr(w, off, 6u);
    bw_vbr(w, (uint64_t)len, 6u);
    bw_align32(w);
    for (size_t i = 0; i < len; i++) bw_put(w, blob[i], 8u);
    bw_align32(w);
}

/* Local abbreviation id 5: [literal 39][ARRAY of VBR6 differential deltas]. */
static void bw_def_rec39_it(bw_t *w, unsigned width)
{
    bw_put(w, 2u, width);
    bw_vbr(w, 3u, 5u);
    bw_put(w, 1u, 1u); bw_vbr(w, 39u, 8u);
    bw_put(w, 0u, 1u); bw_put(w, 3u, 3u);
    bw_put(w, 0u, 1u); bw_put(w, 2u, 3u); bw_vbr(w, 6u, 5u);
}
static void bw_emit_rec39_it(bw_t *w, unsigned width, const uint64_t *ops,
                             uint32_t n)
{
    bw_put(w, 5u, width);
    bw_vbr(w, n, 6u);
    for (uint32_t i = 0; i < n; i++) bw_vbr(w, ops[i], 6u);
}
static void bw_copy_bits_it(bw_t *dst, const bw_t *src)
{
    for (size_t i = 0; i < src->bit; i++)
        bw_put(dst, (src->buf[i >> 3] >> (i & 7u)) & 1u, 1u);
}
static void md_add_ent_it(bw_t *e, size_t *bits, uint32_t *cnt,
                          uint32_t code, const uint64_t *ops, uint32_t n)
{
    if (*cnt >= 16u) { g_failures++; return; }
    bits[(*cnt)++] = e->bit;
    bw_rec(e, MDW, code, ops, n);
}

static void emit_type_block(bw_t *w)
{
    blk_t tb = bw_begin_block(w, 2u, 17u, 3u);
    uint64_t ne[1] = { 5u };
    bw_rec(w, 3u, 1u, ne, 1u);
    bw_rec(w, 3u, 2u, NULL, 0u);               /* 0: void */
    uint64_t zp[1] = { 0u };
    bw_rec(w, 3u, 25u, zp, 1u);                /* 1: ptr(0) */
    uint64_t iw[1] = { 32u };
    bw_rec(w, 3u, 7u, iw, 1u);                 /* 2: i32 */
    uint64_t f3[3] = { 0u, 2u, 2u };
    bw_rec(w, 3u, 21u, f3, 3u);                /* 3: i32(i32) */
    uint64_t f4[4] = { 0u, 2u, 2u, 2u };
    bw_rec(w, 3u, 21u, f4, 4u);                /* 4: i32(i32, i32) */
    bw_end_block(w, tb);
}
static void emit_constants_block(bw_t *w)
{
    blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
    uint64_t ty = 2u;
    bw_rec(w, 2u, 1u, &ty, 1u);
    uint64_t z = 0u, one = 2u;
    bw_rec(w, 2u, 4u, &z, 1u);
    bw_rec(w, 2u, 4u, &one, 1u);
    bw_end_block(w, cb);
}
static void emit_kind_block(bw_t *w)
{
    blk_t kb = bw_begin_block(w, 2u, 22u, 3u);
    const char *names[2] = { "air.kind0", "air.kind1" };
    for (uint32_t i = 0; i < 2u; i++) {
        const uint32_t n = (uint32_t)strlen(names[i]);
        bw_put(w, 3u, 3u);
        bw_vbr(w, 6u, 6u);
        bw_vbr(w, 1u + n, 6u);
        bw_vbr(w, (uint64_t)i, 6u);
        for (uint32_t k = 0; k < n; k++)
            bw_vbr(w, (unsigned char)names[i][k], 6u);
    }
    bw_end_block(w, kb);
}
static void emit_strtab_block(bw_t *w, const char *name)
{
    blk_t b = bw_begin_block(w, 2u, 23u, 3u);
    bw_put(w, 2u, 3u); bw_vbr(w, 2u, 5u);
    bw_put(w, 1u, 1u); bw_vbr(w, 1u, 8u);
    bw_put(w, 0u, 1u); bw_put(w, 5u, 3u);
    const size_t n = strlen(name);
    bw_put(w, 4u, 3u);
    bw_vbr(w, (uint64_t)n, 6u);
    bw_align32(w);
    for (size_t i = 0; i < n; i++) bw_put(w, (unsigned char)name[i], 8u);
    bw_align32(w);
    bw_end_block(w, b);
}

typedef struct {
    const char *const *strs;
    uint32_t nstr;
    uint64_t count_override;  /* 0 => nstr */
    int truncate_blob;        /* shrink emitted blob by 1 byte */
    int bad_node_ref;         /* entry node operand 999 */
    int with_kind_attach;     /* block 22 + block 16 record 11 */
    uint32_t entry_def;       /* 0 alpha, 1 beta */
    int indexed;              /* emit record 38/39 metadata index pair */
    int index_fault;          /* 0 none, 1 wrong target, 2 bad span,
                               * 3 missing 39, 4 overflow, 5 bad origin,
                               * 6 missing 38 */
} mspec_t;

static void emit_metadata_block(bw_t *w, const mspec_t *sp)
{
    const uint32_t nstr = sp->nstr;
    const uint32_t pc = sp->entry_def == 1u ? 2u : 1u;
    const uint64_t fn_val = sp->entry_def == 1u ? 1u : 0u;
    blk_t b = bw_begin_block(w, 2u, 15u, MDW);
    bw_def_rec35(w, MDW);
    if (sp->indexed) bw_def_rec39_it(w, MDW);
    mdblob_t bl;
    blob_make(&bl, sp->strs, nstr);
    size_t blen = bl.len;
    if (sp->truncate_blob && blen > 2u) blen--;
    bw_emit_rec35(w, MDW, sp->count_override ? sp->count_override : nstr,
                  bl.off, bl.data, blen);
    bw_t ent;
    bw_init(&ent);
    uint32_t nec = 0u;
    size_t ebits[16];
    /* Metadata values: one i32 constant per parameter, then the function
     * value of the bound definition (definition order value ids 0/1). */
    for (uint32_t i = 0; i < pc; i++) {
        uint64_t vm[2] = { 2u, 2u + i };
        md_add_ent_it(&ent, ebits, &nec, 2u, vm, 2u);
    }
    {
        uint64_t vf[2] = { 1u, fn_val };
        md_add_ent_it(&ent, ebits, &nec, 2u, vf, 2u);
    }
    const uint32_t fn_md = nstr + pc;
    const uint32_t arg_base = fn_md + 1u;
    for (uint32_t i = 0; i < pc; i++) {
        uint64_t arg[5] = { (uint64_t)nstr + i + 1u, 1u, 2u, 3u, 4u };
        md_add_ent_it(&ent, ebits, &nec, 3u, arg, 5u);
    }
    {
        uint64_t in_ops[4];
        for (uint32_t i = 0; i < pc; i++)
            in_ops[i] = (uint64_t)arg_base + i + 1u;
        md_add_ent_it(&ent, ebits, &nec, 3u, in_ops, pc);
    }
    const uint32_t in_md = arg_base + pc;
    md_add_ent_it(&ent, ebits, &nec, 3u, NULL, 0u);
    const uint32_t out_md = in_md + 1u;
    {
        uint64_t entry[3] = { (uint64_t)fn_md + 1u, (uint64_t)out_md + 1u,
                              (uint64_t)in_md + 1u };
        if (sp->bad_node_ref) entry[0] = 999u;
        md_add_ent_it(&ent, ebits, &nec, 3u, entry, 3u);
    }
    const uint32_t entry_md = out_md + 1u;
    if (sp->indexed) {
        if (sp->index_fault != 6) {
            uint64_t span = (uint64_t)ent.bit;
            if (sp->index_fault == 2) span += 1u; /* span mismatch */
            uint64_t o38[2] = { span, 0u };
            bw_rec(w, MDW, 38u, o38, 2u);
        }
        bw_copy_bits_it(w, &ent);
        if (sp->index_fault != 3) {
            uint64_t d[16];
            for (uint32_t i = 0; i < nec; i++)
                d[i] = (i == 0u) ? 0u : (uint64_t)(ebits[i] - ebits[i - 1u]);
            if (sp->index_fault == 1 && nec >= 2u) d[1] += 1u;
            if (sp->index_fault == 4 && nec >= 2u) d[1] = UINT64_MAX;
            if (sp->index_fault == 5 && nec >= 1u) d[0] = 1u;
            bw_emit_rec39_it(w, MDW, d, nec);
        }
    } else {
        bw_copy_bits_it(w, &ent);
    }
    if (sp->index_fault != 3) {
        bw_rec_chars(w, MDW, 4u, "air.kernel");
        {
            uint64_t nr[1] = { (uint64_t)entry_md };
            bw_rec(w, MDW, 10u, nr, 1u);
        }
    }
    bw_end_block(w, b);
}

static void emit_function_record(bw_t *w, uint64_t name_off, uint64_t name_len,
                                 uint64_t type_id)
{
    uint64_t fn[21];
    memset(fn, 0, sizeof fn);
    fn[0] = name_off;
    fn[1] = name_len;
    fn[2] = type_id;
    fn[4] = 0u; /* definition */
    fn[5] = NVMTL_AIR_SEM_LINK_EXTERNAL;
    bw_rec(w, 2u, 8u, fn, 21u);
}

static void emit_function_block(bw_t *w, int with_attach)
{
    blk_t b = bw_begin_block(w, 2u, 12u, 2u);
    uint64_t nb = 1u;
    bw_rec(w, 2u, 1u, &nb, 1u);
    uint64_t ret[1] = { 1u };
    bw_rec(w, 2u, 10u, ret, 1u);
    if (with_attach) {
        blk_t ab = bw_begin_block(w, 2u, 16u, 3u);
        uint64_t at[3] = { 0u, 0u, 1u };
        bw_rec(w, 3u, 11u, at, 3u);
        bw_end_block(w, ab);
    }
    bw_end_block(w, b);
}

static void build_multi_module(bw_t *w, const mspec_t *sp)
{
    bw_init(w);
    bw_raw_magic(w);
    blk_t mod = bw_begin_block(w, 2u, 8u, 2u);
    uint64_t v[1] = { 2u };
    bw_rec(w, 2u, 1u, v, 1u);
    bw_rec_chars(w, 2u, 2u, "air64-apple-macosx15.0.0");
    emit_type_block(w);
    /* "alphabeta": alpha at offset 0 len 5; beta at offset 5 len 4. */
    emit_function_record(w, 0u, 5u, 3u);
    emit_function_record(w, 5u, 4u, 4u);
    emit_constants_block(w);
    if (sp->with_kind_attach) emit_kind_block(w);
    emit_metadata_block(w, sp);
    emit_function_block(w, 0);
    emit_function_block(w, sp->with_kind_attach);
    bw_end_block(w, mod);
    emit_strtab_block(w, "alphabeta");
}

static const char *const kStrings5[5] = {
    "air.arg_type_name", "uint", "air.arg_name", "x", "x"
};
static const char *const kStrings4[4] = {
    "air.arg_type_name", "uint", "air.arg_name", "x"
};

static int decode_buf(const bw_t *w, nvmtl_air_decode_info_t *info,
                      nvmtl_air_sem_module_t *mod, nvmtl_air_decode_error_t *err)
{
    memset(info, 0, sizeof *info);
    memset(mod, 0, sizeof *mod);
    memset(err, 0, sizeof *err);
    return nvmtl_air_decode_semantic_ex(w->buf, w->bit / 8u, 0u, info, mod, err);
}

static void test_positive_multidef_record35(void)
{
    mspec_t sp;
    memset(&sp, 0, sizeof sp);
    sp.strs = kStrings5;
    sp.nstr = 5u;
    sp.entry_def = 1u;
    sp.with_kind_attach = 1;
    bw_t w;
    build_multi_module(&w, &sp);

    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (!mod) { g_failures++; return; }
    int rc = decode_buf(&w, &info, mod, &err);
    CHECK_EQ(rc, NVMTL_AIR_DECODE_OK);
    CHECK_EQ(err.status, NVMTL_AIR_DECODE_OK);
    /* Multi-definition ordering and shared module value numbering preserved. */
    CHECK_EQ(mod->func_count, 2u);
    CHECK_EQ(mod->declaration_count, 0u);
    CHECK_EQ(mod->value_count, 4u); /* 2 definitions + 2 constants */
    CHECK(strcmp(mod->functions[0].name, "alpha") == 0);
    CHECK(strcmp(mod->functions[1].name, "beta") == 0);
    CHECK_EQ(mod->functions[0].value_id, 0u);
    CHECK_EQ(mod->functions[1].value_id, 1u);
    CHECK_EQ(mod->functions[0].param_count, 1u);
    CHECK_EQ(mod->functions[1].param_count, 2u);
    CHECK_EQ(mod->air_entry_function, 1u);
    CHECK_EQ(mod->air_stage, NVMTL_AIR_SEM_STAGE_KERNEL);
    /* Record 35 shared string table: 5 entries, duplicate "x" kept as
     * sequential shared IDs 3 and 4; both arg nodes reference string ID 3. */
    CHECK_EQ(mod->md_string_count, 5u);
    CHECK_EQ(mod->md_string_bytes,
             (uint32_t)(strlen(kStrings5[0]) + strlen(kStrings5[1]) +
                        strlen(kStrings5[2]) + strlen(kStrings5[3]) +
                        strlen(kStrings5[4])));
    CHECK_EQ(mod->metadata[0].kind, NVMTL_AIR_SEM_MD_STRING);
    CHECK(strcmp(mod->metadata[3].string, "x") == 0);
    CHECK(strcmp(mod->metadata[4].string, "x") == 0);
    CHECK_EQ(mod->md_node_count, 5u);
    CHECK_EQ(mod->md_name_binding_count, 1u);
    /* Nodes: [8] arg0, [9] arg1, [10] inputs, [11] outputs, [12] entry. */
    CHECK_EQ(mod->metadata[8].kind, NVMTL_AIR_SEM_MD_NODE);
    CHECK_EQ(mod->metadata[9].kind, NVMTL_AIR_SEM_MD_NODE);
    CHECK_EQ(mod->metadata[8].operands[0], 5); /* i32 const0 value id */
    CHECK_EQ(mod->metadata[8].operands[1], 0); /* string "air.arg_type_name" */
    CHECK_EQ(mod->metadata[8].operands[4], 3); /* string "x" (shared ID) */
    CHECK_EQ(mod->metadata[9].operands[0], 6); /* i32 const1 value id */
    CHECK_EQ(mod->metadata[9].operands[4], 3); /* same shared string ID 3 */
    CHECK_EQ(mod->metadata[10].operands[0], 8); /* arg0 node (1-based) */
    CHECK_EQ(mod->metadata[10].operands[1], 9); /* arg1 node */
    CHECK_EQ(mod->metadata[12].operands[0], 7); /* beta function value node */
    CHECK_EQ(mod->metadata[12].operands[1], 11); /* outputs node */
    CHECK_EQ(mod->metadata[12].operands[2], 10); /* inputs node */
    /* Block 22 kind table and block 16 attachment in the second body. */
    CHECK_EQ(mod->metadata_kind_count, 2u);
    CHECK_EQ(mod->md_attachment_count, 1u);
    CHECK_EQ(mod->md_attachments[0].kind_id, 0u);
    CHECK_EQ(mod->md_attachments[0].metadata_id, 1u);
    CHECK_EQ(mod->md_attachments[0].metadata_index, 0u);
    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t tlen = 0;
    CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK(strstr(text, "define i32 @alpha(i32 %0) {") != NULL);
    CHECK(strstr(text, "define i32 @beta(i32 %0, i32 %1) {") != NULL);
    CHECK(strstr(text, "ptr @beta") != NULL);
    free(mod);

    /* Entry binds the first definition with one parameter; shared string
     * table still spans both bodies. */
    memset(&sp, 0, sizeof sp);
    sp.strs = kStrings4;
    sp.nstr = 4u;
    sp.entry_def = 0u;
    build_multi_module(&w, &sp);
    mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (!mod) { g_failures++; return; }
    CHECK_EQ(decode_buf(&w, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->func_count, 2u);
    CHECK_EQ(mod->md_string_count, 4u);
    CHECK_EQ(mod->md_node_count, 4u);
    CHECK_EQ(mod->air_entry_function, 0u);
    CHECK_EQ(mod->metadata[7].operands[0], 6); /* inputs node forward-ref */
    free(mod);
}

static int expect_fail(const bw_t *w, int status, uint32_t block,
                       uint32_t record, const char *label)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    nvmtl_air_decode_error_t err;
    if (!mod) { g_failures++; return -1; }
    const int rc = decode_buf(w, &info, mod, &err);
    g_checks++;
    if (rc != status || err.status != status ||
        err.block_id != block || err.record_code != record) {
        fprintf(stderr, "FAIL %s: rc=%d status=%d block=%u record=%u "
                "(want %d block=%u record=%u)\n", label, rc, err.status,
                err.block_id, err.record_code, status, block, record);
        g_failures++;
    }
    /* Fail-closed: no partial module publication on any failure path. */
    CHECK_EQ(mod->func_count, 0u);
    CHECK_EQ(mod->value_count, 0u);
    CHECK_EQ(mod->md_count, 0u);
    CHECK_EQ(mod->md_string_count, 0u);
    CHECK_EQ(mod->md_attachment_count, 0u);
    CHECK_EQ(mod->metadata_kind_count, 0u);
    CHECK_EQ(mod->md_index_pair_count, 0u);
    CHECK_EQ(mod->md_index_entry_count, 0u);
    free(mod);
    return rc;
}

static void test_negative_multidef_record35(void)
{
    mspec_t sp;
    bw_t w;

    /* Truncated record-35 blob: declared blob is one byte short of the
     * string lengths sum (MALFORMED at block 15 record 35). */
    memset(&sp, 0, sizeof sp);
    sp.strs = kStrings5;
    sp.nstr = 5u;
    sp.truncate_blob = 1;
    build_multi_module(&w, &sp);
    expect_fail(&w, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 35u,
                "truncated record35 blob");

    /* Wrong reference: entry node operand 999 does not resolve in the shared
     * metadata table (INVALID_REFERENCE at finalize, block 15 record 3). */
    memset(&sp, 0, sizeof sp);
    sp.strs = kStrings5;
    sp.nstr = 5u;
    sp.bad_node_ref = 1;
    sp.entry_def = 1u;
    sp.with_kind_attach = 1;
    build_multi_module(&w, &sp);
    expect_fail(&w, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 3u,
                "wrong metadata reference");

    /* Illegal string length 128 (limit is 127 bytes + NUL). */
    {
        char longstr[129];
        memset(longstr, 'a', 128u);
        longstr[128] = 0;
        const char *bad[5] = {
            "air.arg_type_name", "uint", "air.arg_name", "x", longstr
        };
        memset(&sp, 0, sizeof sp);
        sp.strs = bad;
        sp.nstr = 5u;
        build_multi_module(&w, &sp);
        expect_fail(&w, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 15u, 35u,
                    "illegal string length 128");
    }

    /* Over-budget record-35 count 513 > NVMTL_AIR_SEM_MAX_MD_STRINGS 512. */
    memset(&sp, 0, sizeof sp);
    sp.strs = kStrings4;
    sp.nstr = 4u;
    sp.count_override = 513u;
    build_multi_module(&w, &sp);
    expect_fail(&w, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 15u, 35u,
                "over-budget string count 513");
}

static void test_positive_indexed_multidef(void)
{
    mspec_t sp, sp_legacy;
    bw_t w, wl;
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    nvmtl_air_sem_module_t *leg = (nvmtl_air_sem_module_t *)calloc(1, sizeof *leg);
    if (!mod || !leg) { g_failures++; free(mod); free(leg); return; }

    memset(&sp, 0, sizeof sp);
    sp.strs = kStrings5;
    sp.nstr = 5u;
    sp.entry_def = 1u;
    sp.with_kind_attach = 1;
    sp.indexed = 1;
    sp.index_fault = 0;
    build_multi_module(&w, &sp);
    memset(&sp_legacy, 0, sizeof sp_legacy);
    sp_legacy.strs = kStrings5;
    sp_legacy.nstr = 5u;
    sp_legacy.entry_def = 1u;
    sp_legacy.with_kind_attach = 1;
    build_multi_module(&wl, &sp_legacy);

    CHECK_EQ(decode_buf(&w, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(decode_buf(&wl, &info, leg, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->func_count, 2u);
    CHECK_EQ(mod->value_count, 4u);
    CHECK_EQ(mod->md_string_count, 5u);
    CHECK_EQ(mod->md_node_count, 5u);
    CHECK_EQ(mod->md_name_binding_count, 1u);
    CHECK_EQ(mod->metadata_kind_count, 2u);
    CHECK_EQ(mod->md_attachment_count, 1u);
    CHECK_EQ(mod->md_attachments[0].metadata_index, 0u);
    CHECK_EQ(mod->md_index_pair_count, 1u);
    CHECK_EQ(mod->md_index_entry_count, 8u);
    CHECK_EQ(leg->md_index_pair_count, 0u);
    CHECK_EQ(leg->md_index_entry_count, 0u);
    char ti[NVMTL_AIR_SEM_MAX_TEXT], tl[NVMTL_AIR_SEM_MAX_TEXT];
    size_t li = 0u, ll = 0u;
    CHECK_EQ(nvmtl_air_decode_to_text(mod, ti, sizeof ti, &li, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_decode_to_text(leg, tl, sizeof tl, &ll, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(li, ll);
    CHECK(strcmp(ti, tl) == 0);
    CHECK(strstr(ti, "define i32 @alpha(i32 %0) {") != NULL);
    CHECK(strstr(ti, "define i32 @beta(i32 %0, i32 %1) {") != NULL);
    free(mod); free(leg);

    /* Entry binds the first definition (one parameter): 6 indexed entries. */
    mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    leg = (nvmtl_air_sem_module_t *)calloc(1, sizeof *leg);
    memset(&sp, 0, sizeof sp);
    sp.strs = kStrings4;
    sp.nstr = 4u;
    sp.entry_def = 0u;
    sp.indexed = 1;
    build_multi_module(&w, &sp);
    memset(&sp_legacy, 0, sizeof sp_legacy);
    sp_legacy.strs = kStrings4;
    sp_legacy.nstr = 4u;
    sp_legacy.entry_def = 0u;
    build_multi_module(&wl, &sp_legacy);
    if (!mod || !leg) { g_failures++; free(mod); free(leg); return; }
    CHECK_EQ(decode_buf(&w, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(decode_buf(&wl, &info, leg, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->func_count, 2u);
    CHECK_EQ(mod->md_string_count, 4u);
    CHECK_EQ(mod->md_node_count, 4u);
    CHECK_EQ(mod->md_index_pair_count, 1u);
    CHECK_EQ(mod->md_index_entry_count, 6u);
    CHECK_EQ(mod->metadata[7].operands[0], 6); /* inputs node forward-ref */
    CHECK_EQ(nvmtl_air_decode_to_text(mod, ti, sizeof ti, &li, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_decode_to_text(leg, tl, sizeof tl, &ll, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(li, ll);
    CHECK(strcmp(ti, tl) == 0);
    free(mod); free(leg);
}

static void test_index_faults_and_truncation(void)
{
    mspec_t sp;
    bw_t w;
    memset(&sp, 0, sizeof sp);
    sp.strs = kStrings5;
    sp.nstr = 5u;
    sp.entry_def = 1u;
    sp.with_kind_attach = 1;
    sp.indexed = 1;

    sp.index_fault = 1; /* wrong target: delta lands inside next record */
    build_multi_module(&w, &sp);
    expect_fail(&w, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                "index wrong target");

    sp.index_fault = 2; /* out-of-bounds span vs entry/39 distance */
    build_multi_module(&w, &sp);
    expect_fail(&w, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                "index span out of bounds");

    sp.index_fault = 3; /* missing record 39 pair */
    build_multi_module(&w, &sp);
    expect_fail(&w, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, UINT32_MAX,
                "index missing 39");

    sp.index_fault = 4; /* 64-bit prefix accumulation overflow */
    build_multi_module(&w, &sp);
    expect_fail(&w, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                "index prefix overflow");

    sp.index_fault = 5; /* first differential element must be zero origin */
    build_multi_module(&w, &sp);
    expect_fail(&w, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 39u,
                "index bad origin");

    sp.index_fault = 6; /* record 39 without its paired record 38 */
    build_multi_module(&w, &sp);
    expect_fail(&w, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 39u,
                "index missing 38");

    /* Truncated inputs around the indexed metadata block fail closed and
     * publish nothing (including index counters). */
    sp.index_fault = 0;
    build_multi_module(&w, &sp);
    const size_t full = w.bit / 8u;
    size_t cuts[4];
    cuts[0] = full / 2u;
    cuts[1] = full - 24u;
    cuts[2] = full - 8u;
    cuts[3] = full - 1u;
    for (size_t i = 0; i < 4u; i++) {
        if (cuts[i] == 0u || cuts[i] >= full) cuts[i] = full - 1u;
        nvmtl_air_decode_info_t info;
        nvmtl_air_decode_error_t err;
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
        if (!mod) { g_failures++; continue; }
        memset(mod, 0, sizeof *mod);
        const int rc = nvmtl_air_decode_semantic_ex(w.buf, cuts[i], 0u,
                                                    &info, mod, &err);
        CHECK(rc != NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod->func_count, 0u);
        CHECK_EQ(mod->value_count, 0u);
        CHECK_EQ(mod->md_count, 0u);
        CHECK_EQ(mod->md_string_count, 0u);
        CHECK_EQ(mod->md_attachment_count, 0u);
        CHECK_EQ(mod->metadata_kind_count, 0u);
        CHECK_EQ(mod->md_index_pair_count, 0u);
        CHECK_EQ(mod->md_index_entry_count, 0u);
        free(mod);
    }

    /* Failure after a successful decode must clear, not publish, state. */
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (!mod) { g_failures++; return; }
    CHECK_EQ(decode_buf(&w, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_index_pair_count, 1u);
    CHECK_EQ(mod->md_index_entry_count, 8u);
    sp.index_fault = 1;
    build_multi_module(&w, &sp);
    const int rc2 = nvmtl_air_decode_semantic_ex(w.buf, w.bit / 8u, 0u,
                                                 &info, mod, &err);
    CHECK_EQ(rc2, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    CHECK_EQ(err.block_id, 15u);
    CHECK_EQ(err.record_code, 39u);
    CHECK_EQ(mod->func_count, 0u);
    CHECK_EQ(mod->value_count, 0u);
    CHECK_EQ(mod->md_count, 0u);
    CHECK_EQ(mod->md_string_count, 0u);
    CHECK_EQ(mod->md_attachment_count, 0u);
    CHECK_EQ(mod->metadata_kind_count, 0u);
    CHECK_EQ(mod->md_index_pair_count, 0u);
    CHECK_EQ(mod->md_index_entry_count, 0u);
    free(mod);
}

int main(void)
{
    test_positive_multidef_record35();
    test_negative_multidef_record35();
    test_positive_indexed_multidef();
    test_index_faults_and_truncation();
    if (g_failures) {
        fprintf(stderr, "test_item369_air_metadata_index_integration: FAIL "
                "(%d failures, %d checks)\n", g_failures, g_checks);
        return 1;
    }
    printf("test_item369_air_metadata_index_integration: OK (%d checks)\n", g_checks);
    return 0;
}
