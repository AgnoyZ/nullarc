/*
 * NullArc - Item 367 indexed AIR METADATA_NODE (block 15 record 3) bounded
 * operand-budget tests.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hand-authored LLVM bitstream fixtures (no LLVM code or tools): real indexed
 * module metadata node shapes (17..67 from the 117 fixed samples, plus the
 * 68-operand budget bound),
 * null/shared/forward references, legacy non-indexed 16-operand preservation,
 * wrong payload type, out-of-range/dangling references, truncation, budget
 * boundary, record 38/39 pairing/offset closure preservation, unknown-record
 * rejection and no-partial-publish checks.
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

/* Item 372: metadata node operands past the 16 inline slots live in the
 * module's shared bounded tail pool; this accessor mirrors the production
 * bounds-checked operand reader without adding test checks. */
static int32_t md_operand(const nvmtl_air_sem_module_t *mod,
                          const nvmtl_air_sem_md_t *m, uint32_t i)
{
    if (i < NVMTL_AIR_SEM_MAX_MD_OPERANDS) return m->operands[i];
    if (m->node_operand_offset == NVMTL_AIR_SEM_NO_INDEX) return INT32_MIN;
    const uint32_t rel = i - NVMTL_AIR_SEM_MAX_MD_OPERANDS;
    if (m->node_operand_offset > mod->md_node_operand_pool_count ||
        rel >= mod->md_node_operand_pool_count - m->node_operand_offset)
        return INT32_MIN;
    return mod->md_node_operand_pool[m->node_operand_offset + rel];
}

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
/* Local abbreviation for a malformed record 3 carrying a BLOB payload. */
static void bw_def_rec3_blob(bw_t *w, unsigned width)
{
    bw_put(w, 2u, width);
    bw_vbr(w, 2u, 5u);
    bw_put(w, 1u, 1u); bw_vbr(w, 3u, 8u);
    bw_put(w, 0u, 1u); bw_put(w, 5u, 3u);
}
/* Item 377: local abbreviation for a malformed record 5 carrying a BLOB. */
static void bw_def_rec5_blob(bw_t *w, unsigned width)
{
    bw_put(w, 2u, width);
    bw_vbr(w, 2u, 5u);
    bw_put(w, 1u, 1u); bw_vbr(w, 5u, 8u);
    bw_put(w, 0u, 1u); bw_put(w, 5u, 3u);
}
static void bw_emit_rec3_blob(bw_t *w, unsigned width,
                              const uint8_t *blob, size_t len)
{
    bw_put(w, 6u, width);
    bw_vbr(w, (uint64_t)len, 6u);
    bw_align32(w);
    for (size_t i = 0; i < len; i++) bw_put(w, blob[i], 8u);
    bw_align32(w);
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
    CHECK_EQ(mod->md_node_count, 0u);
    CHECK_EQ(mod->md_attachment_count, 0u);
    CHECK_EQ(mod->md_index_pair_count, 0u);
    CHECK_EQ(mod->md_index_entry_count, 0u);
    CHECK_EQ(mod->air_stage, NVMTL_AIR_SEM_STAGE_NONE);
    free(mod);
    return rc;
}

/* Open a minimal metadata block with local record-35 and record-39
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

/* Full valid module with canonical entries plus `nextra` extra entries.
 * indexed selects record 38/39; corrupt_span adds 1 to span; corrupt_delta
 * adds 1 to the second relative delta. */
static void build_node_module(bw_t *w, const md_ent_t *extras, uint32_t nextra,
                              int indexed, size_t *r38_bit, size_t *r39_bit,
                              int corrupt_span, int corrupt_delta)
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

    const uint32_t n = 6u + nextra;
    md_ent_t *ents = (md_ent_t *)calloc(n ? n : 1u, sizeof *ents);
    size_t *offs = (size_t *)calloc(n ? n : 1u, sizeof *offs);
    uint64_t *deltas = (uint64_t *)calloc(n ? n : 1u, sizeof *deltas);
    if (!ents || !offs || !deltas) {
        g_failures++; free(ents); free(offs); free(deltas); return;
    }
    for (uint32_t i = 0; i < 6u; i++) ents[i] = kCanonical[i];
    for (uint32_t i = 0; i < nextra; i++) ents[6u + i] = extras[i];
    bw_t e;
    uint64_t span = 0u;
    make_entries(&e, ents, n, offs, &span, deltas);
    size_t r38 = 0u, r39 = 0u;
    if (indexed) {
        r38 = w->bit;
        emit_38(w, span + (corrupt_span ? 1u : 0u), 0u);
        copy_bits(w, &e);
        r39 = w->bit;
        if (corrupt_delta && n > 1u) deltas[1] += 1u;
        bw_emit_rec39(w, MDW, deltas, n);
    } else {
        copy_bits(w, &e);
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

static void test_positive_shapes_and_budget(void)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (!mod) { g_failures++; return; }
    bw_t w;
    /* Real indexed metadata node operand counts (117-sample failure peak 67;
     * 68 is the bounded measured-peak+1 maximum; 17..67 cover the rejected
     * corpus shapes). */
    const uint32_t sizes[] = { 17u, 18u, 20u, 30u, 45u, 60u, 67u, 68u,
                               69u, 72u, 75u, 78u, 90u, 92u, 255u };
    for (size_t si = 0; si < sizeof sizes / sizeof sizes[0]; si++) {
        const uint32_t n = sizes[si];
        uint64_t *ops = (uint64_t *)calloc(n, sizeof *ops);
        if (!ops) { g_failures++; continue; }
        for (uint32_t i = 0; i < n; i++) {
            /* 0 -> null; repeated 1/2/5/7 exercise shared string, value and
             * node metadata IDs inside the closed metadata index space. */
            if (i % 11u == 0u) ops[i] = 0u;
            else if (i % 11u <= 4u) ops[i] = 1u;
            else if (i % 11u <= 6u) ops[i] = 5u;
            else ops[i] = 7u + (uint64_t)(i % 2u);
        }
        md_ent_t extra = { 3u, ops, n };
        build_node_module(&w, &extra, 1u, 1, NULL, NULL, 0, 0);
        const int rc = decode_buf(&w, 0u, &info, mod, &err);
        CHECK_EQ(rc, NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod->md_count, 11u);           /* 4 strings + 7 entries */
        CHECK_EQ(mod->md_string_count, 4u);
        CHECK_EQ(mod->md_node_count, 5u);
        CHECK_EQ(mod->md_index_pair_count, 1u);
        CHECK_EQ(mod->md_index_entry_count, 7u);
        CHECK_EQ(mod->type_count, 5u);
        CHECK_EQ(mod->value_count, 2u);
        CHECK_EQ(mod->metadata[10].kind, NVMTL_AIR_SEM_MD_NODE);
        CHECK_EQ(mod->metadata[10].operand_count, n);
        CHECK_EQ(md_operand(mod, &mod->metadata[10], 0), -1);   /* null reference */
        CHECK_EQ(md_operand(mod, &mod->metadata[10], 1), 0);    /* shared string ID 1 */
        CHECK_EQ(md_operand(mod, &mod->metadata[10], 4), 0);    /* repeated string ID 1 */
        CHECK_EQ(md_operand(mod, &mod->metadata[10], 5), 4);    /* value ID 5 -> idx 4 */
        CHECK_EQ(md_operand(mod, &mod->metadata[10], 7), 7);    /* node ID 8 -> idx 7 */
        CHECK_EQ(md_operand(mod, &mod->metadata[10], n - 1u), ops[n - 1u] == 0u ? -1 : (int32_t)(ops[n - 1u] - 1u));
        char text[8192];
        size_t tlen = 0u;
        CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &err),
                 NVMTL_AIR_DECODE_OK);
        CHECK(tlen > 0u);
        free(ops);
    }
    free(mod);
}

static void test_null_shared_and_forward_refs(void)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (!mod) { g_failures++; return; }
    bw_t w;
    /* Extra node A (metadata ID 11, idx 10) forwards to node B (ID 12, idx 11);
     * repeats shared refs and uses nulls; B forwards back to A (cycle). */
    uint64_t ops_a[17];
    for (uint32_t i = 0; i < 17u; i++) ops_a[i] = 1u;
    ops_a[0] = 0u; ops_a[1] = 0u; ops_a[2] = 1u; ops_a[3] = 1u;
    ops_a[4] = 5u; ops_a[5] = 5u; ops_a[6] = 12u; ops_a[7] = 12u;
    ops_a[8] = 7u; ops_a[9] = 7u; ops_a[10] = 2u; ops_a[11] = 2u;
    uint64_t ops_b[1] = { 11u };
    md_ent_t extras[2] = {
        { 3u, ops_a, 17u },
        { 3u, ops_b, 1u },
    };
    build_node_module(&w, extras, 2u, 1, NULL, NULL, 0, 0);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_count, 12u);
    CHECK_EQ(mod->md_node_count, 6u);
    CHECK_EQ(mod->md_index_pair_count, 1u);
    CHECK_EQ(mod->md_index_entry_count, 8u);
    CHECK_EQ(mod->metadata[10].kind, NVMTL_AIR_SEM_MD_NODE);
    CHECK_EQ(mod->metadata[10].operand_count, 17u);
    CHECK_EQ(md_operand(mod, &mod->metadata[10], 0), -1);
    CHECK_EQ(md_operand(mod, &mod->metadata[10], 1), -1);
    CHECK_EQ(md_operand(mod, &mod->metadata[10], 2), 0);   /* shared string ID 1 */
    CHECK_EQ(md_operand(mod, &mod->metadata[10], 5), 4);   /* shared value ID 5 */
    CHECK_EQ(md_operand(mod, &mod->metadata[10], 6), 11);  /* forward node ID 12 */
    CHECK_EQ(md_operand(mod, &mod->metadata[10], 8), 6);   /* earlier node ID 7 */
    CHECK_EQ(mod->metadata[11].kind, NVMTL_AIR_SEM_MD_NODE);
    CHECK_EQ(md_operand(mod, &mod->metadata[11], 0), 10);  /* back-forward node ID 11 */
    free(mod);
}

static void test_legacy_boundary_preserved(void)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (!mod) { g_failures++; return; }
    bw_t w;
    /* Legacy non-indexed 16-operand node remains accepted (pinned shape). */
    uint64_t ok16[16];
    for (uint32_t i = 0; i < 16u; i++) ok16[i] = 1u;
    md_ent_t extra16 = { 3u, ok16, 16u };
    build_node_module(&w, &extra16, 1u, 0, NULL, NULL, 0, 0);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_count, 11u);
    CHECK_EQ(mod->md_node_count, 5u);
    CHECK_EQ(mod->md_index_pair_count, 0u);
    CHECK_EQ(mod->md_index_entry_count, 0u);
    CHECK_EQ(mod->metadata[10].operand_count, 16u);
    CHECK_EQ(md_operand(mod, &mod->metadata[10], 15), 0);

    /* Legacy non-indexed 17-operand node stays at the pinned 16 cap. */
    uint64_t ops17[17];
    for (uint32_t i = 0; i < 17u; i++) ops17[i] = 1u;
    md_ent_t extra17 = { 3u, ops17, 17u };
    build_node_module(&w, &extra17, 1u, 0, NULL, NULL, 0, 0);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 15u, 3u,
                "legacy 17-operand node");

    /* Item 374: indexed nodes up to the measured 255-operand large-node
     * bound are accepted; 256 stays at the scoped reader RECORD_LIMIT. */
    uint64_t *ops69 = (uint64_t *)calloc(69u, sizeof *ops69);
    if (!ops69) { g_failures++; }
    else {
        for (uint32_t i = 0; i < 69u; i++) ops69[i] = 1u;
        md_ent_t extra69 = { 3u, ops69, 69u };
        build_node_module(&w, &extra69, 1u, 1, NULL, NULL, 0, 0);
        CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod->md_count, 11u);
        CHECK_EQ(mod->metadata[10].operand_count, 69u);
        free(ops69);
    }
    uint64_t *ops256 = (uint64_t *)calloc(256u, sizeof *ops256);
    if (!ops256) { g_failures++; }
    else {
        for (uint32_t i = 0; i < 256u; i++) ops256[i] = 1u;
        md_ent_t extra256 = { 3u, ops256, 256u };
        build_node_module(&w, &extra256, 1u, 1, NULL, NULL, 0, 0);
        expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_RECORD_LIMIT, 15u, 3u,
                    "indexed 256-operand node");
        free(ops256);
    }
    free(mod);
}

static void test_negative_shapes_and_closure(void)
{
    bw_t w;
    blk_t modb, mb;
    /* Wrong node payload type: BLOB-carrying record 3 -> MALFORMED. */
    open_min_meta(&w, &modb, &mb, 1);
    bw_def_rec3_blob(&w, MDW);
    {
        const uint8_t junk[3] = { 0x41u, 0x42u, 0x43u };
        bw_emit_rec3_blob(&w, MDW, junk, sizeof junk);
    }
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 3u,
                "node blob payload");

    /* Signed metadata-index range overflow -> immediate INVALID_REFERENCE. */
    uint64_t huge[17];
    for (uint32_t i = 0; i < 17u; i++) huge[i] = 1u;
    huge[16] = (uint64_t)INT32_MAX + 2u;
    md_ent_t extra_huge = { 3u, huge, 17u };
    build_node_module(&w, &extra_huge, 1u, 1, NULL, NULL, 0, 0);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 3u,
                "node operand index overflow");

    /* Dangling metadata ID beyond the closed metadata table -> finalize. */
    uint64_t dangling[18];
    for (uint32_t i = 0; i < 18u; i++) dangling[i] = 1u;
    dangling[17] = 999u;
    md_ent_t extra_dangling = { 3u, dangling, 18u };
    build_node_module(&w, &extra_dangling, 1u, 1, NULL, NULL, 0, 0);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 3u,
                "node dangling metadata ID");

    /* Record 39 offset closure still rejects a wrong delta with a large node. */
    uint64_t large67[67];
    for (uint32_t i = 0; i < 67u; i++) large67[i] = 1u;
    md_ent_t extra67 = { 3u, large67, 67u };
    build_node_module(&w, &extra67, 1u, 1, NULL, NULL, 0, 1);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                "large node bad delta 39");

    /* Record 38/39 span closure still rejects a wrong span with a large node. */
    build_node_module(&w, &extra67, 1u, 1, NULL, NULL, 1, 0);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                "large node bad span 38");

    /* Item 377: record 5 is now the narrow indexed inline metadata-entry
     * subset; one empty indexed record 5 is accepted alongside a large node
     * and stored positionally as a metadata node entry. */
    {
        md_ent_t with_distinct[2] = {
            { 3u, large67, 67u },
            { 5u, NULL, 0u },
        };
        build_node_module(&w, with_distinct, 2u, 1, NULL, NULL, 0, 0);
        nvmtl_air_decode_info_t info;
        nvmtl_air_decode_error_t err;
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
        if (!mod) { g_failures++; }
        else {
            memset(mod, 0, sizeof *mod);
            CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
            CHECK_EQ(mod->md_count, 12u);
            CHECK_EQ(mod->md_node_count, 6u);
            CHECK_EQ(mod->metadata[11].kind, NVMTL_AIR_SEM_MD_NODE);
            CHECK_EQ(mod->metadata[11].operand_count, 0u);
            CHECK_EQ(mod->md_index_pair_count, 1u);
            CHECK_EQ(mod->md_index_entry_count, 8u);
            free(mod);
        }
    }
}

static void test_failure_does_not_publish_and_truncation(void)
{
    bw_t w;
    size_t r38_bit = 0u, r39_bit = 0u;
    /* First large node succeeds, then a second node overflows the signed index
     * range: failure must publish nothing (including the accepted large node). */
    uint64_t large67[67];
    for (uint32_t i = 0; i < 67u; i++) large67[i] = 1u;
    uint64_t huge[1] = { (uint64_t)INT32_MAX + 2u };
    md_ent_t extras[2] = {
        { 3u, large67, 67u },
        { 3u, huge, 1u },
    };
    build_node_module(&w, extras, 2u, 1, NULL, NULL, 0, 0);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 3u,
                "success then failure no publish");

    /* Truncated inputs across the large-node/index region fail closed. */
    md_ent_t extra67 = { 3u, large67, 67u };
    build_node_module(&w, &extra67, 1u, 1, &r38_bit, &r39_bit, 0, 0);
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
        CHECK_EQ(mod->md_string_count, 0u);
        CHECK_EQ(mod->md_node_count, 0u);
        CHECK_EQ(mod->md_index_pair_count, 0u);
        CHECK_EQ(mod->md_index_entry_count, 0u);
        free(mod);
    }
}

static void test_item377_distinct_node_subset(void)
{
    bw_t w;
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;

    /* Legal: record 5 occupies metadata entry 11 with 1-based operand IDs
     * [11, 12] = self-reference + forward node reference; the later node entry
     * 12 is also closed. Positional storage preserves node identity. */
    const uint64_t self_fwd_ops[2] = { 11u, 12u };
    const uint64_t node_one_ops[1] = { 1u };
    md_ent_t self_fwd[2] = {
        { 5u, self_fwd_ops, 2u },
        { 3u, node_one_ops, 1u },
    };
    build_node_module(&w, self_fwd, 2u, 1, NULL, NULL, 0, 0);
    {
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
        if (!mod) { g_failures++; return; }
        memset(mod, 0, sizeof *mod);
        CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod->md_count, 12u);
        CHECK_EQ(mod->md_string_count, 4u);
        CHECK_EQ(mod->md_node_count, 6u);
        CHECK_EQ(mod->md_index_pair_count, 1u);
        CHECK_EQ(mod->md_index_entry_count, 8u);
        CHECK_EQ(mod->metadata[10].kind, NVMTL_AIR_SEM_MD_NODE);
        CHECK_EQ(mod->metadata[10].operand_count, 2u);
        CHECK_EQ(md_operand(mod, &mod->metadata[10], 0u), 10);
        CHECK_EQ(md_operand(mod, &mod->metadata[10], 1u), 11);
        CHECK_EQ(mod->metadata[11].kind, NVMTL_AIR_SEM_MD_NODE);
        CHECK_EQ(md_operand(mod, &mod->metadata[11], 0u), 0);
        char text[NVMTL_AIR_SEM_MAX_TEXT];
        size_t tlen = 0u;
        CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &err),
                 NVMTL_AIR_DECODE_OK);
        CHECK(tlen > 0u);
        free(mod);
    }

    /* Legal: self-only cyclic record 5; closure is forward/self safe. */
    const uint64_t self_only_ops[1] = { 11u };
    md_ent_t self_only[1] = { { 5u, self_only_ops, 1u } };
    build_node_module(&w, self_only, 1u, 1, NULL, NULL, 0, 0);
    {
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
        if (!mod) { g_failures++; return; }
        memset(mod, 0, sizeof *mod);
        CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod->md_count, 11u);
        CHECK_EQ(mod->md_node_count, 5u);
        CHECK_EQ(mod->metadata[10].kind, NVMTL_AIR_SEM_MD_NODE);
        CHECK_EQ(md_operand(mod, &mod->metadata[10], 0u), 10);
        free(mod);
    }

    /* Legal indexed 64-operand record 5 uses the shared tail pool (48 tail). */
    uint64_t ops64[64];
    for (uint32_t i = 0; i < 64u; i++) ops64[i] = 1u;
    md_ent_t r5_full = { 5u, ops64, 64u };
    build_node_module(&w, &r5_full, 1u, 1, NULL, NULL, 0, 0);
    {
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
        if (!mod) { g_failures++; return; }
        memset(mod, 0, sizeof *mod);
        CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod->md_count, 11u);
        CHECK_EQ(mod->md_node_count, 5u);
        CHECK_EQ(mod->metadata[10].kind, NVMTL_AIR_SEM_MD_NODE);
        CHECK_EQ(mod->metadata[10].operand_count, 64u);
        CHECK_EQ(mod->metadata[10].node_operand_offset, 0u);
        CHECK_EQ(mod->md_node_operand_pool_count, 48u);
        CHECK_EQ(md_operand(mod, &mod->metadata[10], 0u), 0);
        CHECK_EQ(md_operand(mod, &mod->metadata[10], 15u), 0);
        CHECK_EQ(md_operand(mod, &mod->metadata[10], 16u), 0);
        CHECK_EQ(md_operand(mod, &mod->metadata[10], 63u), 0);
        free(mod);
    }

    /* Legacy non-indexed record 5 keeps the original fail-closed rejection. */
    md_ent_t r5_legacy = { 5u, node_one_ops, 1u };
    build_node_module(&w, &r5_legacy, 1u, 0, NULL, NULL, 0, 0);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 15u, 5u,
                "record 5 legacy non-indexed");

    /* Wrong payload type: BLOB-carrying record 5 -> MALFORMED. */
    {
        blk_t modb, mb;
        open_min_meta(&w, &modb, &mb, 1);
        emit_38(&w, 8u, 0u);
        bw_def_rec5_blob(&w, MDW);
        const uint8_t junk[3] = { 0x41u, 0x42u, 0x43u };
        bw_emit_rec3_blob(&w, MDW, junk, sizeof junk);
        close_min_meta(&w, modb, mb);
        expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 5u,
                    "record 5 blob payload");
    }

    /* Signed metadata-ID range overflow -> immediate INVALID_REFERENCE. */
    const uint64_t r5_overflow_ops[1] = { (uint64_t)INT32_MAX + 2u };
    md_ent_t r5_overflow = { 5u, r5_overflow_ops, 1u };
    build_node_module(&w, &r5_overflow, 1u, 1, NULL, NULL, 0, 0);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 5u,
                "record 5 operand index overflow");

    /* Dangling forward reference closes at finalize and is attributed to
     * record 5 with no partial publication. */
    const uint64_t r5_dangling_ops[2] = { 11u, 999u };
    md_ent_t r5_dangling = { 5u, r5_dangling_ops, 2u };
    build_node_module(&w, &r5_dangling, 1u, 1, NULL, NULL, 0, 0);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 5u,
                "record 5 dangling metadata ID");

    /* Generic 64 reader cap is preserved for record 5 (65 -> RECORD_LIMIT). */
    uint64_t ops65[65];
    for (uint32_t i = 0; i < 65u; i++) ops65[i] = 1u;
    md_ent_t r5_over64 = { 5u, ops65, 65u };
    build_node_module(&w, &r5_over64, 1u, 1, NULL, NULL, 0, 0);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_RECORD_LIMIT, 15u, 5u,
                "record 5 count 65 generic reader cap");

    /* Shared 1024 tail pool exhaustion: 21 x 48 tail = 1008, the 22nd record 5
     * needs 48 more -> SEMANTIC_LIMIT with no published state. */
    md_ent_t r5_many[22];
    for (uint32_t i = 0; i < 22u; i++) r5_many[i] = r5_full;
    build_node_module(&w, r5_many, 22u, 1, NULL, NULL, 0, 0);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 15u, 5u,
                "record 5 shared tail pool exhaustion");

    /* Record 38/39 index closure still rejects corrupt span/delta with record 5. */
    build_node_module(&w, self_fwd, 2u, 1, NULL, NULL, 1, 0);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                "record 5 bad span 38");
    build_node_module(&w, self_fwd, 2u, 1, NULL, NULL, 0, 1);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                "record 5 bad delta 39");

    /* Truncated inputs around the record-5/index region fail closed. */
    size_t r38_bit = 0u, r39_bit = 0u;
    build_node_module(&w, self_fwd, 2u, 1, &r38_bit, &r39_bit, 0, 0);
    const size_t full = w.bit / 8u;
    size_t cuts[6];
    cuts[0] = full / 2u;
    cuts[1] = r38_bit / 8u;
    cuts[2] = r38_bit / 8u + 2u;
    cuts[3] = (r39_bit / 8u) + 1u;
    cuts[4] = full - 16u;
    cuts[5] = full - 1u;
    for (size_t i = 0; i < 6u; i++) {
        if (cuts[i] >= full) cuts[i] = full - 1u;
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
        if (!mod) { g_failures++; continue; }
        memset(mod, 0, sizeof *mod);
        const int rc = nvmtl_air_decode_semantic_ex(w.buf, cuts[i], 0u,
                                                    &info, mod, &err);
        CHECK(rc != NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod->md_count, 0u);
        CHECK_EQ(mod->md_string_count, 0u);
        CHECK_EQ(mod->md_node_count, 0u);
        CHECK_EQ(mod->md_index_pair_count, 0u);
        CHECK_EQ(mod->md_index_entry_count, 0u);
        free(mod);
    }
}

int main(void)
{
    test_positive_shapes_and_budget();
    test_null_shared_and_forward_refs();
    test_legacy_boundary_preserved();
    test_negative_shapes_and_closure();
    test_failure_does_not_publish_and_truncation();
    test_item377_distinct_node_subset();
    if (g_failures) {
        fprintf(stderr, "test_item367_air_metadata_node: %d failures\n",
                g_failures);
        return 1;
    }
    printf("test_item367_air_metadata_node: OK (%d checks normal)\n", g_checks);
    return 0;
}
