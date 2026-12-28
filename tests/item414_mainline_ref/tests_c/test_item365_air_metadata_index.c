/*
 * NullArc - Item 365 AIR METADATA_INDEX_OFFSET (block 15 record 38) and
 * METADATA_INDEX (record 39) bounded record-index tests.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hand-authored LLVM bitstream fixtures (no LLVM code or tools): legal indexed
 * and legacy non-indexed metadata blocks, relative bit-offset accumulation
 * closure on consecutive entry record boundaries, ordering/duplicate/missing
 * pair/cross-block/middle-of-record/wrong-count/overflow/budget/truncation
 * fail-closed cases, and no-partial-publish checks.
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
typedef struct { uint8_t buf[131072]; size_t bit; } bw_t;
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
static void copy_bits(bw_t *dst, const bw_t *src)
{
    for (size_t i = 0; i < src->bit; i++)
        bw_put(dst, (src->buf[i >> 3] >> (i & 7u)) & 1u, 1u);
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
/* Local abbreviation id 5: [literal 39][ARRAY of VBR6]. */
static void bw_def_rec39(bw_t *w, unsigned width)
{
    bw_put(w, 2u, width);
    bw_vbr(w, 3u, 5u);
    bw_put(w, 1u, 1u); bw_vbr(w, 39u, 8u);
    bw_put(w, 0u, 1u); bw_put(w, 3u, 3u);
    bw_put(w, 0u, 1u); bw_put(w, 2u, 3u); bw_vbr(w, 6u, 5u);
}
static void bw_emit_rec39(bw_t *w, unsigned width, const uint64_t *ops,
                          uint32_t n)
{
    bw_put(w, 5u, width);
    bw_vbr(w, n, 6u);
    for (uint32_t i = 0; i < n; i++) bw_vbr(w, ops[i], 6u);
}

/* Standard valid module fixture helpers. */
static void emit_type_block(bw_t *w)
{
    blk_t b = bw_begin_block(w, 2u, 17u, 2u);
    uint64_t one = 5u;
    bw_rec(w, 2u, 1u, &one, 1u);
    bw_rec(w, 2u, 2u, NULL, 0u);
    uint64_t as1 = 0u;
    bw_rec(w, 2u, 25u, &as1, 1u);
    uint64_t iw = 32u;
    bw_rec(w, 2u, 7u, &iw, 1u);
    uint64_t fn[3] = { 0u, 2u, 2u };
    bw_rec(w, 2u, 21u, fn, 3u);
    uint64_t vfn[3] = { 0u, 0u, 2u };
    bw_rec(w, 2u, 21u, vfn, 3u);
    bw_end_block(w, b);
}
static void emit_constants_block(bw_t *w)
{
    blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
    uint64_t ty = 2u;
    bw_rec(w, 2u, 1u, &ty, 1u);
    uint64_t zero = 0u;
    bw_rec(w, 2u, 4u, &zero, 1u);
    bw_end_block(w, cb);
}
static void emit_function_record(bw_t *w)
{
    uint64_t fn[19];
    memset(fn, 0, sizeof fn);
    fn[1] = 6u;
    fn[2] = 3u;
    bw_rec(w, 2u, 8u, fn, 19u);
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
static void emit_function_block(bw_t *w)
{
    blk_t b = bw_begin_block(w, 2u, 12u, 2u);
    uint64_t nb = 1u;
    bw_rec(w, 2u, 1u, &nb, 1u);
    blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
    uint64_t ty = 2u;
    bw_rec(w, 2u, 1u, &ty, 1u);
    uint64_t val = 84u;
    bw_rec(w, 2u, 4u, &val, 1u);
    bw_end_block(w, cb);
    uint64_t ret[1] = { 1u };
    bw_rec(w, 2u, 10u, ret, 1u);
    bw_end_block(w, b);
}
static void begin_min_module(bw_t *w, blk_t *mod)
{
    bw_init(w);
    bw_raw_magic(w);
    *mod = bw_begin_block(w, 2u, 8u, 2u);
    uint64_t v[1] = { 2u };
    bw_rec(w, 2u, 1u, v, 1u);
    bw_rec_chars(w, 2u, 2u, "air64-apple-macosx15.0.0");
    emit_type_block(w);
    emit_function_record(w);
    emit_constants_block(w);
}
static void end_min_module(bw_t *w, blk_t mod)
{
    emit_function_block(w);
    bw_end_block(w, mod);
    emit_strtab_block(w, "kernel");
}

static const char *const kRequired4[4] = {
    "air.arg_type_name", "uint", "air.arg_name", "x"
};
static const md_ent_t kCanonical[6] = {
    { 2u, (const uint64_t[]){ 2u, 1u }, 2u },
    { 2u, (const uint64_t[]){ 1u, 0u }, 2u },
    { 3u, (const uint64_t[]){ 5u, 1u, 2u, 3u, 4u }, 5u },
    { 3u, (const uint64_t[]){ 7u }, 1u },
    { 3u, NULL, 0u },
    { 3u, (const uint64_t[]){ 6u, 9u, 8u }, 3u },
};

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
static int expect_fail(const bw_t *w, uint32_t flags, int status,
                       uint32_t block, uint32_t record, const char *label)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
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
    /* Fail-closed: failed decode must not publish partial module or index state. */
    CHECK_EQ(mod->md_count, 0u);
    CHECK_EQ(mod->md_string_count, 0u);
    CHECK_EQ(mod->md_attachment_count, 0u);
    CHECK_EQ(mod->md_index_pair_count, 0u);
    CHECK_EQ(mod->md_index_entry_count, 0u);
    free(mod);
    return rc;
}

/* Open a minimal metadata block with both local record-35 and record-39
 * abbreviations and one shared string "x". */
static void open_min_meta(bw_t *w, blk_t *modb, blk_t *mb, int with35)
{
    begin_min_module(w, modb);
    *mb = bw_begin_block(w, 2u, 15u, MDW);
    bw_def_rec35(w, MDW);
    bw_def_rec39(w, MDW);
    if (with35) {
        static const char *const one[1] = { "x" };
        mdblob_t bl;
        blob_make(&bl, one, 1u);
        bw_emit_rec35(w, MDW, 1u, bl.off, bl.data, bl.len);
    }
}
static void close_min_meta(bw_t *w, blk_t modb, blk_t mb)
{
    bw_end_block(w, mb);
    end_min_module(w, modb);
}
static void emit_38(bw_t *w, uint64_t span, uint64_t second)
{
    uint64_t ops[2] = { span, second };
    bw_rec(w, MDW, 38u, ops, 2u);
}
static void make_entries(bw_t *e, const md_ent_t *ents, uint32_t n,
                         size_t *offs, uint64_t *span, uint64_t *deltas)
{
    bw_init(e);
    for (uint32_t i = 0; i < n; i++) {
        offs[i] = e->bit;
        bw_rec(e, MDW, ents[i].code, ents[i].ops, ents[i].nops);
    }
    *span = (n > 0u) ? (uint64_t)(e->bit - offs[0]) : 0u;
    for (uint32_t i = 0; i < n; i++)
        deltas[i] = (i == 0u) ? 0u : (uint64_t)(offs[i] - offs[i - 1u]);
}
static const md_ent_t kNode1 = { 3u, (const uint64_t[]){ 1u }, 1u };
static const md_ent_t kVal0 = { 2u, (const uint64_t[]){ 2u, 1u }, 2u };

/* Full valid module with an indexed metadata block (or an equivalent legacy
 * non-indexed block when indexed == 0). extra_nodes adds unreferenced node
 * entries between the canonical entries and record 39. */
static void build_full_module(bw_t *w, int indexed, uint32_t extra_nodes,
                              size_t *r38_bit, size_t *r39_bit)
{
    bw_init(w);
    bw_raw_magic(w);
    blk_t modb = bw_begin_block(w, 2u, 8u, 2u);
    uint64_t ver[1] = { 2u };
    bw_rec(w, 2u, 1u, ver, 1u);
    bw_rec_chars(w, 2u, 2u, "air64-apple-macosx15.0.0");
    emit_type_block(w);
    emit_function_record(w);
    emit_constants_block(w);
    blk_t mb = bw_begin_block(w, 2u, 15u, MDW);
    bw_def_rec35(w, MDW);
    if (indexed) bw_def_rec39(w, MDW);
    mdblob_t bl;
    blob_make(&bl, kRequired4, 4u);
    bw_emit_rec35(w, MDW, 4u, bl.off, bl.data, bl.len);

    const uint32_t n = 6u + extra_nodes;
    md_ent_t *ents = (md_ent_t *)calloc(n ? n : 1u, sizeof *ents);
    size_t *offs = (size_t *)calloc(n ? n : 1u, sizeof *offs);
    uint64_t *deltas = (uint64_t *)calloc(n ? n : 1u, sizeof *deltas);
    if (!ents || !offs || !deltas) { g_failures++; free(ents); free(offs); free(deltas); return; }
    for (uint32_t i = 0; i < 6u; i++) ents[i] = kCanonical[i];
    for (uint32_t i = 6u; i < n; i++) ents[i] = kNode1;
    bw_t e;
    uint64_t span = 0u;
    make_entries(&e, ents, n, offs, &span, deltas);
    size_t r38 = 0u, r39 = 0u;
    if (indexed) {
        r38 = w->bit;
        emit_38(w, span, 0u);
    }
    copy_bits(w, &e);
    if (indexed) {
        r39 = w->bit;
        bw_emit_rec39(w, MDW, deltas, n);
    }
    if (r38_bit) *r38_bit = r38;
    if (r39_bit) *r39_bit = r39;
    bw_rec_chars(w, MDW, 4u, "air.kernel");
    uint64_t nr[1] = { 9u };
    bw_rec(w, MDW, 10u, nr, 1u);
    bw_end_block(w, mb);
    emit_function_block(w);
    bw_end_block(w, modb);
    emit_strtab_block(w, "kernel");
    free(ents); free(offs); free(deltas);
}

static void test_positive_forms(void)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    bw_t w;

    /* Legacy non-indexed metadata block remains accepted. */
    build_full_module(&w, 0, 0u, NULL, NULL);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_count, 10u);
    CHECK_EQ(mod->md_string_count, 4u);
    CHECK_EQ(mod->md_node_count, 4u);
    CHECK_EQ(mod->md_index_pair_count, 0u);
    CHECK_EQ(mod->md_index_entry_count, 0u);
    char legacy_text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t legacy_len = 0u;
    CHECK_EQ(nvmtl_air_decode_to_text(mod, legacy_text, sizeof legacy_text,
                                      &legacy_len, &err), NVMTL_AIR_DECODE_OK);
    CHECK(legacy_len > 0u);

    /* Legal indexed form: exact closure over the 6 entry records. */
    build_full_module(&w, 1, 0u, NULL, NULL);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_count, 10u);
    CHECK_EQ(mod->md_string_count, 4u);
    CHECK_EQ(mod->md_node_count, 4u);
    CHECK_EQ(mod->md_name_binding_count, 1u);
    CHECK_EQ(mod->md_index_pair_count, 1u);
    CHECK_EQ(mod->md_index_entry_count, 6u);
    CHECK_EQ(mod->metadata[0].kind, NVMTL_AIR_SEM_MD_STRING);
    CHECK_EQ(mod->metadata[4].kind, NVMTL_AIR_SEM_MD_VALUE);
    CHECK_EQ(mod->metadata[5].kind, NVMTL_AIR_SEM_MD_VALUE);
    CHECK_EQ(mod->metadata[6].kind, NVMTL_AIR_SEM_MD_NODE);
    CHECK_EQ(mod->metadata[9].kind, NVMTL_AIR_SEM_MD_NODE);
    /* The index adds no canonical text, value, type, or metadata entries. */
    char idx_text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t idx_len = 0u;
    CHECK_EQ(nvmtl_air_decode_to_text(mod, idx_text, sizeof idx_text,
                                      &idx_len, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(idx_len, legacy_len);
    CHECK(strcmp(idx_text, legacy_text) == 0);
    CHECK_EQ(mod->type_count, 5u);
    CHECK_EQ(mod->value_count, 2u);
    CHECK_EQ(mod->md_count, 10u);
    free(mod);

    /* Budget headroom: 512 entries (maximum) with 510 nodes accepted. */
    mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    build_full_module(&w, 1, 506u, NULL, NULL);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_count, 516u);
    CHECK_EQ(mod->md_node_count, 510u);
    CHECK_EQ(mod->md_index_pair_count, 1u);
    CHECK_EQ(mod->md_index_entry_count, 512u);
    free(mod);

    /* Two consecutive record-35 string batches before the index pair. */
    mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    {
        bw_t w2;
        bw_init(&w2);
        bw_raw_magic(&w2);
        blk_t modb = bw_begin_block(&w2, 2u, 8u, 2u);
        uint64_t v2[1] = { 2u };
        bw_rec(&w2, 2u, 1u, v2, 1u);
        bw_rec_chars(&w2, 2u, 2u, "air64-apple-macosx15.0.0");
        emit_type_block(&w2);
        emit_function_record(&w2);
        emit_constants_block(&w2);
        blk_t mb = bw_begin_block(&w2, 2u, 15u, MDW);
        bw_def_rec35(&w2, MDW);
        bw_def_rec39(&w2, MDW);
        static const char *const two[2] = { "air.kernel", "air.vertex" };
        mdblob_t b1, b2;
        blob_make(&b1, two, 1u);
        bw_emit_rec35(&w2, MDW, 1u, b1.off, b1.data, b1.len);
        blob_make(&b2, two + 1, 1u);
        bw_emit_rec35(&w2, MDW, 1u, b2.off, b2.data, b2.len);
        md_ent_t ents[2] = {
            { 2u, (const uint64_t[]){ 2u, 1u }, 2u },
            { 3u, (const uint64_t[]){ 3u, 1u }, 2u },
        };
        bw_t e;
        size_t offs[2];
        uint64_t deltas[2];
        uint64_t span = 0u;
        make_entries(&e, ents, 2u, offs, &span, deltas);
        emit_38(&w2, span, 0u);
        copy_bits(&w2, &e);
        bw_emit_rec39(&w2, MDW, deltas, 2u);
        bw_end_block(&w2, mb);
        emit_function_block(&w2);
        bw_end_block(&w2, modb);
        emit_strtab_block(&w2, "kernel");
        /* No air.kernel name binding -> valid pre-finalize scan must reach
         * finalize (proving the index pair itself was accepted) and fail on
         * the missing named-metadata closure. */
        const int rc = decode_buf(&w2, 0u, &info, mod, &err);
        CHECK_EQ(rc, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
        CHECK_EQ(err.block_id, 15u);
        CHECK_EQ(err.record_code, 10u);
    }
    free(mod);
}

static void test_order_and_pairing(void)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    bw_t w, e;
    blk_t modb, mb;
    size_t offs[2];
    uint64_t deltas[2], span = 0u;
    md_ent_t ents[2] = { kVal0, kNode1 };
    make_entries(&e, ents, 2u, offs, &span, deltas);

    /* Record 38 before record 35 (no shared string table yet) -> MALFORMED. */
    open_min_meta(&w, &modb, &mb, 0);
    emit_38(&w, span, 0u);
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 38u,
                "38 before 35");

    /* Non-measured zero span keeps the pinned Item 363 UNSUPPORTED status. */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, 0u, 0u);
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 15u, 38u,
                "38 zero span");

    /* Record 38 reserved second operand must be 0. */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span, 1u);
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 38u,
                "38 nonzero reserved");

    /* Record 38 wrong operand count. */
    open_min_meta(&w, &modb, &mb, 1);
    {
        uint64_t o3[3] = { span, 0u, 0u };
        bw_rec(&w, MDW, 38u, o3, 3u);
    }
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 38u,
                "38 wrong count");

    /* Record 38 span over budget -> SEMANTIC_LIMIT. */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, (uint64_t)NVMTL_AIR_SEM_MAX_MD_INDEX_SPAN_BITS + 1u, 0u);
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 15u, 38u,
                "38 span budget");

    /* Duplicate record 38 -> MALFORMED. */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span, 0u);
    emit_38(&w, span, 0u);
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 38u,
                "duplicate 38");

    /* Record 38 after an entry record -> MALFORMED. */
    open_min_meta(&w, &modb, &mb, 1);
    bw_rec(&w, MDW, kVal0.code, kVal0.ops, kVal0.nops);
    emit_38(&w, span, 0u);
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 38u,
                "38 after entry");

    /* Record 39 in legacy inline (non-ARRAY) shape stays UNSUPPORTED. */
    open_min_meta(&w, &modb, &mb, 1);
    {
        uint64_t o2[2] = { 0u, 0u };
        bw_rec(&w, MDW, 39u, o2, 2u);
    }
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 15u, 39u,
                "39 inline");

    /* Record 39 ARRAY without a preceding record 38 -> MALFORMED. */
    open_min_meta(&w, &modb, &mb, 1);
    bw_rec(&w, MDW, kVal0.code, kVal0.ops, kVal0.nops);
    bw_emit_rec39(&w, MDW, deltas, 2u);
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 39u,
                "39 without 38");

    /* Record 38 + entries without record 39 -> MALFORMED at block boundary. */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span, 0u);
    copy_bits(&w, &e);
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, UINT32_MAX,
                "missing 39");

    /* Record 39 appears before the metadata entry records -> MALFORMED. */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span, 0u);
    bw_emit_rec39(&w, MDW, deltas, 2u);
    copy_bits(&w, &e);
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 39u,
                "39 before entries");

    /* Duplicate record 39 -> MALFORMED. */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span, 0u);
    copy_bits(&w, &e);
    bw_emit_rec39(&w, MDW, deltas, 2u);
    bw_emit_rec39(&w, MDW, deltas, 2u);
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 39u,
                "duplicate 39");

    /* Metadata entry after record 39 is not covered by the index. */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span, 0u);
    copy_bits(&w, &e);
    bw_emit_rec39(&w, MDW, deltas, 2u);
    bw_rec(&w, MDW, kNode1.code, kNode1.ops, kNode1.nops);
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 3u,
                "entry after 39");

    /* Name binding between record 38 and its entries -> MALFORMED. */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span, 0u);
    bw_rec_chars(&w, MDW, 4u, "air.kernel");
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 4u,
                "name between 38 and entries");

    /* Legacy METADATA_STRING_OLD between 38 and its entries -> MALFORMED. */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span, 0u);
    bw_rec_chars(&w, MDW, 1u, "x");
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 1u,
                "old string between 38 and entries");

    /* Item 377: block 15 record 5 inside an active index run is admitted only
     * as the narrow inline metadata entry subset; without its closing record
     * 39 the open index still fails closed at the block boundary (MALFORMED). */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span, 0u);
    {
        const md_ent_t distinct = { 5u, (const uint64_t[]){ 1u }, 1u };
        bw_rec(&w, MDW, distinct.code, distinct.ops, distinct.nops);
    }
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, UINT32_MAX,
                "record 5 in unclosed index run");

    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span, 0u);
    bw_rec(&w, MDW, 99u, NULL, 0u);
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, 15u, 99u,
                "unknown metadata record in index run");

    /* Record 35 after record 38 -> MALFORMED. */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span, 0u);
    {
        mdblob_t bl;
        static const char *const two[2] = { "air.kernel", "air.vertex" };
        blob_make(&bl, two, 1u);
        bw_emit_rec35(&w, MDW, 1u, bl.off, bl.data, bl.len);
    }
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 35u,
                "35 after 38");

    /* `mod` was never used for failures; confirm caller-visible module is
     * untouched by a failed decode after a successful one. */
    build_full_module(&w, 1, 0u, NULL, NULL);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_index_pair_count, 1u);
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span, 0u);
    copy_bits(&w, &e);
    close_min_meta(&w, modb, mb);
    CHECK_EQ(nvmtl_air_decode_semantic_ex(w.buf, w.bit / 8u, 0u, &info, mod,
                                          &err), NVMTL_AIR_DECODE_ERR_MALFORMED);
    CHECK_EQ(mod->md_count, 0u);
    CHECK_EQ(mod->md_index_pair_count, 0u);
    CHECK_EQ(mod->md_index_entry_count, 0u);
    free(mod);
}

static void test_offsets_counts_and_overflow(void)
{
    bw_t w, e;
    blk_t modb, mb;
    size_t offs[2];
    uint64_t deltas[2], span = 0u;
    md_ent_t ents[2] = { kVal0, kNode1 };
    make_entries(&e, ents, 2u, offs, &span, deltas);

    /* Wrong count: record 39 array shorter than the recorded entries. */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span, 0u);
    copy_bits(&w, &e);
    bw_emit_rec39(&w, MDW, deltas, 1u);
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 39u,
                "39 count short");

    /* Wrong count: record 39 array longer than the recorded entries. */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span, 0u);
    copy_bits(&w, &e);
    {
        uint64_t d3[3] = { deltas[0], deltas[1], 1u };
        bw_emit_rec39(&w, MDW, d3, 3u);
    }
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 39u,
                "39 count long");

    /* Empty index array/realm: record 39 ARRAY length 0. */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span, 0u);
    bw_emit_rec39(&w, MDW, NULL, 0u);
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 39u,
                "39 empty array");

    /* First differential element must be the zero origin. */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span, 0u);
    copy_bits(&w, &e);
    {
        uint64_t d2[2] = { 1u, deltas[1] };
        bw_emit_rec39(&w, MDW, d2, 2u);
    }
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 39u,
                "39 nonzero origin");

    /* Span mismatch between record 38 and first-entry-to-39 distance. */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span + 1u, 0u);
    copy_bits(&w, &e);
    bw_emit_rec39(&w, MDW, deltas, 2u);
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                "span mismatch");

    /* Prefix lands one bit inside the second record (middle of record). */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span, 0u);
    copy_bits(&w, &e);
    {
        uint64_t d2[2] = { 0u, deltas[1] + 1u };
        bw_emit_rec39(&w, MDW, d2, 2u);
    }
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                "points into record middle");

    /* Prefix lands before the second record boundary (undershoot). */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span, 0u);
    copy_bits(&w, &e);
    {
        uint64_t d2[2] = { 0u, deltas[1] - 1u };
        bw_emit_rec39(&w, MDW, d2, 2u);
    }
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                "prefix undershoot");

    /* Zero delta cannot advance to the next record boundary. */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span, 0u);
    copy_bits(&w, &e);
    {
        uint64_t d2[2] = { 0u, 0u };
        bw_emit_rec39(&w, MDW, d2, 2u);
    }
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                "zero delta");

    /* 64-bit accumulation overflow (UINT64_MAX delta + nonzero origin). */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span, 0u);
    copy_bits(&w, &e);
    {
        uint64_t d2[2] = { 0u, UINT64_MAX };
        bw_emit_rec39(&w, MDW, d2, 2u);
    }
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                "accumulation overflow");

    /* Reader budget boundary: 513 ARRAY elements exceed the bounded 512-op
     * record allowance for record 39 only (RECORD_LIMIT, record 39). */
    open_min_meta(&w, &modb, &mb, 1);
    emit_38(&w, span, 0u);
    copy_bits(&w, &e);
    {
        uint64_t *big = (uint64_t *)calloc(513u, sizeof *big);
        if (!big) { g_failures++; }
        else {
            bw_emit_rec39(&w, MDW, big, 513u);
            free(big);
        }
    }
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_RECORD_LIMIT, 15u, 39u,
                "39 array 513");
}

static void test_cross_block_and_truncation(void)
{
    bw_t w, e;
    blk_t modb, mb, mb2;
    size_t offs[2];
    uint64_t deltas[2], span = 0u;
    md_ent_t ents[2] = { kVal0, kNode1 };
    make_entries(&e, ents, 2u, offs, &span, deltas);

    /* Record 38 in a first metadata block and record 39 in a second block:
     * state resets per block, so the first block fails closed at its exit. */
    begin_min_module(&w, &modb);
    mb = bw_begin_block(&w, 2u, 15u, MDW);
    bw_def_rec35(&w, MDW);
    bw_def_rec39(&w, MDW);
    {
        static const char *const one[1] = { "x" };
        mdblob_t bl;
        blob_make(&bl, one, 1u);
        bw_emit_rec35(&w, MDW, 1u, bl.off, bl.data, bl.len);
    }
    emit_38(&w, span, 0u);
    copy_bits(&w, &e);
    bw_end_block(&w, mb);
    mb2 = bw_begin_block(&w, 2u, 15u, MDW);
    bw_def_rec35(&w, MDW);
    bw_def_rec39(&w, MDW);
    {
        static const char *const one[1] = { "y" };
        mdblob_t bl;
        blob_make(&bl, one, 1u);
        bw_emit_rec35(&w, MDW, 1u, bl.off, bl.data, bl.len);
    }
    bw_emit_rec39(&w, MDW, deltas, 2u);
    bw_end_block(&w, mb2);
    end_min_module(&w, modb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, UINT32_MAX,
                "cross-block incomplete 38");

    /* First block valid without index; second block has entries + record 39
     * without its own record 38 -> MALFORMED (state did not leak across). */
    begin_min_module(&w, &modb);
    mb = bw_begin_block(&w, 2u, 15u, MDW);
    bw_def_rec35(&w, MDW);
    {
        static const char *const one[1] = { "x" };
        mdblob_t bl;
        blob_make(&bl, one, 1u);
        bw_emit_rec35(&w, MDW, 1u, bl.off, bl.data, bl.len);
    }
    bw_end_block(&w, mb);
    mb2 = bw_begin_block(&w, 2u, 15u, MDW);
    bw_def_rec35(&w, MDW);
    bw_def_rec39(&w, MDW);
    {
        static const char *const one[1] = { "y" };
        mdblob_t bl;
        blob_make(&bl, one, 1u);
        bw_emit_rec35(&w, MDW, 1u, bl.off, bl.data, bl.len);
    }
    copy_bits(&w, &e);
    bw_emit_rec39(&w, MDW, deltas, 2u);
    bw_end_block(&w, mb2);
    end_min_module(&w, modb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 39u,
                "cross-block 39 without local 38");

    /* Truncated inputs around the record 39 index region must fail closed and
     * publish nothing. */
    size_t r38_bit = 0u, r39_bit = 0u;
    build_full_module(&w, 1, 0u, &r38_bit, &r39_bit);
    const size_t full = w.bit / 8u;
    size_t cuts[7];
    const size_t ncuts = 7u;
    cuts[0] = full / 2u;
    cuts[1] = r38_bit / 8u;
    cuts[2] = r38_bit / 8u + 2u;
    cuts[3] = (r39_bit / 8u) + 1u;
    cuts[4] = (r39_bit / 8u) + 4u;
    cuts[5] = full - 16u;
    cuts[6] = full - 1u;
    for (size_t i = 0; i < ncuts; i++) {
        if (cuts[i] >= full) cuts[i] = full - 1u;
        nvmtl_air_decode_info_t info;
        nvmtl_air_decode_error_t err;
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
        if (!mod) { g_failures++; continue; }
        memset(mod, 0, sizeof *mod);
        const int rc = nvmtl_air_decode_semantic_ex(w.buf, cuts[i], 0u,
                                                    &info, mod, &err);
        CHECK(rc != NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod->md_count, 0u);
        CHECK_EQ(mod->md_index_pair_count, 0u);
        CHECK_EQ(mod->md_index_entry_count, 0u);
        free(mod);
    }
}

/* Build a complete indexed module from explicit entry records; `bad_forward`
 * makes the extra final node reference an out-of-range metadata ID so the
 * existing finalize closure must reject it (not the index parser). */
static void build_forward_module(bw_t *w, int bad_forward)
{
    bw_init(w);
    bw_raw_magic(w);
    blk_t modb = bw_begin_block(w, 2u, 8u, 2u);
    uint64_t ver[1] = { 2u };
    bw_rec(w, 2u, 1u, ver, 1u);
    bw_rec_chars(w, 2u, 2u, "air64-apple-macosx15.0.0");
    emit_type_block(w);
    emit_function_record(w);
    emit_constants_block(w);
    blk_t mb = bw_begin_block(w, 2u, 15u, MDW);
    bw_def_rec35(w, MDW);
    bw_def_rec39(w, MDW);
    mdblob_t bl;
    blob_make(&bl, kRequired4, 4u);
    bw_emit_rec35(w, MDW, 4u, bl.off, bl.data, bl.len);
    md_ent_t ents[7];
    for (uint32_t i = 0; i < 6u; i++) ents[i] = kCanonical[i];
    /* Arg node ID 7 (0-based metadata index 6) forwards to the extra node
     * ID 11 (index 10); its operand is 1-based metadata ID 11. */
    ents[2].ops = (const uint64_t[]){ 5u, 1u, 2u, 3u, 4u, 11u };
    ents[2].nops = 6u;
    ents[6].code = 3u;
    ents[6].ops = bad_forward ? (const uint64_t[]){ 99u }
                              : (const uint64_t[]){ 1u };
    ents[6].nops = 1u;
    size_t offs[7];
    uint64_t deltas[7], span = 0u;
    bw_t e;
    make_entries(&e, ents, 7u, offs, &span, deltas);
    emit_38(w, span, 0u);
    copy_bits(w, &e);
    bw_emit_rec39(w, MDW, deltas, 7u);
    bw_rec_chars(w, MDW, 4u, "air.kernel");
    uint64_t nr[1] = { 9u };
    bw_rec(w, MDW, 10u, nr, 1u);
    bw_end_block(w, mb);
    emit_function_block(w);
    bw_end_block(w, modb);
    emit_strtab_block(w, "kernel");
}

static void test_forward_closure_with_index(void)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    bw_t w;
    /* Forward node reference closes at finalize with the index untouched. */
    build_forward_module(&w, 0);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_count, 11u);
    CHECK_EQ(mod->md_index_pair_count, 1u);
    CHECK_EQ(mod->md_index_entry_count, 7u);
    CHECK_EQ(mod->metadata[6].kind, NVMTL_AIR_SEM_MD_NODE);
    CHECK_EQ(mod->metadata[6].operand_count, 6u);
    CHECK_EQ(mod->metadata[6].operands[5], 10);
    CHECK_EQ(mod->metadata[10].kind, NVMTL_AIR_SEM_MD_NODE);
    CHECK_EQ(mod->metadata[10].operands[0], 0);

    /* Invalid forward reference still fails closed at finalize. */
    build_forward_module(&w, 1);
    const int rc = decode_buf(&w, 0u, &info, mod, &err);
    CHECK_EQ(rc, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    CHECK_EQ(err.block_id, 15u);
    CHECK_EQ(err.record_code, 3u);
    CHECK_EQ(mod->md_count, 0u);
    CHECK_EQ(mod->md_index_pair_count, 0u);
    CHECK_EQ(mod->md_index_entry_count, 0u);
    free(mod);
}

int main(void)
{
    test_positive_forms();
    test_order_and_pairing();
    test_offsets_counts_and_overflow();
    test_cross_block_and_truncation();
    test_forward_closure_with_index();
    if (g_failures) {
        fprintf(stderr, "test_item365_air_metadata_index: %d failures\n",
                g_failures);
        return 1;
    }
    printf("test_item365_air_metadata_index: OK (%d checks normal)\n", g_checks);
    return 0;
}
