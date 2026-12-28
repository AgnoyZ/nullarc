/*
 * NullArc - Item 372 indexed AIR METADATA_NODE shared bounded operand-pool tests.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hand-authored LLVM bitstream fixtures (no LLVM code or tools): measured
 * indexed module metadata node shapes, the 68-operand bound and before/after
 * boundaries, shared tail-pool exact fill/exhaustion/offset ordering,
 * cross-domain and dangling references, record 38/39 closure and overflow,
 * null/shared/forward references, legacy non-indexed 16-operand preservation,
 * truncation, allocation failure (separate hook build) and 512 KiB secondary
 * pthread stack execution, all with no-partial-publish checks.
 */
#include "nvmtl_air_decode.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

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


static int decode_buf(const bw_t *w, nvmtl_air_decode_info_t *info,
                      nvmtl_air_sem_module_t *mod,
                      nvmtl_air_decode_error_t *err)
{
    memset(info, 0, sizeof *info);
    memset(mod, 0, sizeof *mod);
    memset(err, 0, sizeof *err);
    return nvmtl_air_decode_semantic_ex(w->buf, w->bit / 8u, 0u,
                                        info, mod, err);
}

static int expect_fail_pool(const bw_t *w, int status, uint32_t block,
                            uint32_t record, const char *label)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    nvmtl_air_decode_error_t err;
    if (!mod) { g_failures++; return -1; }
    memset(mod, 0x5a, sizeof *mod);
    const int rc = decode_buf(w, &info, mod, &err);
    g_checks++;
    if (rc != status || err.status != status ||
        err.block_id != block || err.record_code != record) {
        fprintf(stderr, "FAIL %s: rc=%d status=%d block=%u record=%u "
                "(want %d block=%u record=%u)\n", label, rc, err.status,
                err.block_id, err.record_code, status, block, record);
        g_failures++;
    }
    CHECK_EQ(mod->md_count, 0u);
    CHECK_EQ(mod->md_string_count, 0u);
    CHECK_EQ(mod->md_node_count, 0u);
    CHECK_EQ(mod->md_attachment_count, 0u);
    CHECK_EQ(mod->md_index_pair_count, 0u);
    CHECK_EQ(mod->md_index_entry_count, 0u);
    CHECK_EQ(mod->md_node_operand_pool_count, 0u);
    CHECK_EQ(mod->func_count, 0u);
    CHECK_EQ(mod->value_count, 0u);
    CHECK_EQ(mod->air_stage, NVMTL_AIR_SEM_STAGE_NONE);
    free(mod);
    return rc;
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

/* fault: 0 normal, 1 span+1, 2 delta[1]+1, 3 last delta=UINT64_MAX. */
static void build_node_module_ex(bw_t *w, const md_ent_t *extras,
                                 uint32_t nextra, int indexed, int fault,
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

    const uint32_t n = 6u + nextra;
    md_ent_t *ents = (md_ent_t *)calloc(n ? n : 1u, sizeof *ents);
    size_t *offs = (size_t *)calloc(n ? n : 1u, sizeof *offs);
    uint64_t *deltas = (uint64_t *)calloc(n ? n : 1u, sizeof *deltas);
    if (!ents || !offs || !deltas) {
        g_failures++; free(ents); free(offs); free(deltas); return;
    }
    for (uint32_t i = 0; i < 6u; i++) ents[i] = kCanonical[i];
    for (uint32_t i = 0; i < nextra; i++) ents[6u + i] = extras[i];
    bw_t *e = (bw_t *)calloc(1, sizeof *e);
    if (!e) { g_failures++; free(ents); free(offs); free(deltas); return; }
    uint64_t span = 0u;
    make_entries(e, ents, n, offs, &span, deltas);
    size_t r38 = 0u, r39 = 0u;
    if (indexed) {
        r38 = w->bit;
        emit_38(w, span + (fault == 1 ? 1u : 0u), 0u);
        copy_bits(w, e);
        r39 = w->bit;
        if (fault == 2 && n > 1u) deltas[1] += 1u;
        if (fault == 3 && n > 1u) deltas[n - 1u] = UINT64_MAX;
        bw_emit_rec39(w, MDW, deltas, n);
    } else {
        copy_bits(w, e);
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
    free(e);
    free(ents); free(offs); free(deltas);
}

static uint64_t node_operand_value(uint32_t i)
{
    if (i % 11u == 0u) return 0u;
    if (i % 11u <= 4u) return 1u;
    if (i % 11u <= 6u) return 5u;
    return 7u + (uint64_t)(i % 2u);
}

static void fill_ops(uint64_t *ops, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) ops[i] = node_operand_value(i);
}

static void test_measured_boundaries_and_pool_offsets(void)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (!mod) { g_failures++; return; }
    bw_t *w = (bw_t *)calloc(1, sizeof *w);
    uint64_t ops[260];
    if (!w) { free(mod); g_failures++; return; }
    /* Indexed measured shapes 17..67 plus the 68 bound; 16 stays inline. */
    const uint32_t sizes[] = { 16u, 17u, 18u, 20u, 30u, 45u, 60u,
                               64u, 65u, 67u, 68u, 69u, 72u, 75u, 78u, 90u,
                               92u, 255u };
    for (size_t si = 0; si < sizeof sizes / sizeof sizes[0]; si++) {
        const uint32_t n = sizes[si];
        fill_ops(ops, n);
        md_ent_t extra = { 3u, ops, n };
        const int indexed = n > 16u;
        build_node_module_ex(w, &extra, 1u, indexed, 0, NULL, NULL);
        const int rc = decode_buf(w, &info, mod, &err);
        CHECK_EQ(rc, NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod->md_count, 11u);
        CHECK_EQ(mod->md_node_count, 5u);
        CHECK_EQ(mod->md_index_pair_count, indexed ? 1u : 0u);
        if (indexed) {
            CHECK_EQ(mod->md_index_entry_count, 7u);
            CHECK_EQ(mod->metadata[10].node_operand_offset, 0u);
            CHECK_EQ(mod->md_node_operand_pool_count, n - 16u);
        } else {
            CHECK_EQ(mod->md_index_entry_count, 0u);
            CHECK_EQ(mod->metadata[10].node_operand_offset,
                     NVMTL_AIR_SEM_NO_INDEX);
            CHECK_EQ(mod->md_node_operand_pool_count, 0u);
        }
        CHECK_EQ(mod->metadata[10].operand_count, n);
        CHECK_EQ(md_operand(mod, &mod->metadata[10], 0u), -1);
        CHECK_EQ(md_operand(mod, &mod->metadata[10], 1u), 0);
        CHECK_EQ(md_operand(mod, &mod->metadata[10], 5u), 4);
        CHECK_EQ(md_operand(mod, &mod->metadata[10], n - 1u),
                 ops[n - 1u] == 0u ? -1 : (int32_t)(ops[n - 1u] - 1u));
        if (n > 16u) {
            CHECK_EQ(md_operand(mod, &mod->metadata[10], 16u),
                     ops[16] == 0u ? -1 : (int32_t)(ops[16] - 1u));
            CHECK_EQ(mod->md_node_operand_pool[0],
                     ops[16] == 0u ? -1 : (int32_t)(ops[16] - 1u));
            CHECK_EQ(mod->md_node_operand_pool[n - 17u],
                     ops[n - 1u] == 0u ? -1 : (int32_t)(ops[n - 1u] - 1u));
        }
        static char text[65536];
        size_t tlen = 0u;
        CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &err),
                 NVMTL_AIR_DECODE_OK);
        CHECK(tlen > 0u);
    }
    /* Legacy non-indexed 16 accepted; legacy 17 stays at the pinned 16 cap. */
    fill_ops(ops, 17u);
    md_ent_t legacy17 = { 3u, ops, 17u };
    build_node_module_ex(w, &legacy17, 1u, 0, 0, NULL, NULL);
    expect_fail_pool(w, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 15u, 3u,
                     "legacy 17 node");

    /* Item 374: indexed 69..255 (measured large shapes) are accepted by the
     * scoped large-node bound; 256/257 stay at the reader RECORD_LIMIT. */
    for (uint32_t n = 256u; n <= 257u; n++) {
        fill_ops(ops, n);
        md_ent_t over = { 3u, ops, n };
        build_node_module_ex(w, &over, 1u, 1, 0, NULL, NULL);
        expect_fail_pool(w, NVMTL_AIR_DECODE_ERR_RECORD_LIMIT, 15u, 3u,
                         n == 256u ? "indexed 256 node" : "indexed 257 node");
    }
    /* Generic 64-operand reader cap is not widened for other records. */
    uint64_t rec2ops[65];
    for (uint32_t i = 0; i < 65u; i++) rec2ops[i] = 1u;
    md_ent_t over_rec2 = { 2u, rec2ops, 65u };
    build_node_module_ex(w, &over_rec2, 1u, 1, 0, NULL, NULL);
    expect_fail_pool(w, NVMTL_AIR_DECODE_ERR_RECORD_LIMIT, 15u, 2u,
                     "record 2 generic 64 cap");
    free(w);
    free(mod);
}

static void test_pool_exhaustion_exact_and_overflow(void)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    bw_t *w = (bw_t *)calloc(1, sizeof *w);
    if (!mod || !w) { free(mod); free(w); g_failures++; return; }
    static uint64_t ops[21][68];
    md_ent_t extras[21];
    /* 19 x 68 operands (tail 52 = 988) + one 52-operand node (tail 36) = 1024
     * exactly fills NVMTL_AIR_SEM_MAX_MD_NODE_POOL. */
    for (uint32_t i = 0; i < 19u; i++) {
        fill_ops(ops[i], 68u);
        extras[i] = (md_ent_t){ 3u, ops[i], 68u };
    }
    fill_ops(ops[19], 52u);
    extras[19] = (md_ent_t){ 3u, ops[19], 52u };
    build_node_module_ex(w, extras, 20u, 1, 0, NULL, NULL);
    CHECK_EQ(decode_buf(w, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_count, 30u);
    CHECK_EQ(mod->md_node_count, 24u);
    CHECK_EQ(mod->md_index_pair_count, 1u);
    CHECK_EQ(mod->md_index_entry_count, 26u);
    CHECK_EQ(mod->md_node_operand_pool_count,
             NVMTL_AIR_SEM_MAX_MD_NODE_POOL);
    for (uint32_t i = 0; i < 20u; i++) {
        const uint32_t expected_off = i < 19u ? i * 52u : 19u * 52u;
        CHECK_EQ(mod->metadata[10u + i].node_operand_offset, expected_off);
        CHECK_EQ(mod->metadata[10u + i].operand_count,
                 i < 19u ? 68u : 52u);
        const uint32_t count = mod->metadata[10u + i].operand_count;
        CHECK_EQ(md_operand(mod, &mod->metadata[10u + i], count - 1u),
                 ops[i][count - 1u] == 0u ? -1
                                          : (int32_t)(ops[i][count - 1u] - 1u));
    }
    CHECK_EQ(mod->metadata[29].node_operand_offset, 19u * 52u);
    CHECK_EQ(md_operand(mod, &mod->metadata[29], 51u),
             ops[19][51] == 0u ? -1 : (int32_t)(ops[19][51] - 1u));
    static char text[65536];
    size_t tlen = 0u;
    CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK(tlen > 0u);

    /* One more 17-operand node needs tail 1 beyond the exhausted pool. */
    fill_ops(ops[20], 17u);
    extras[20] = (md_ent_t){ 3u, ops[20], 17u };
    build_node_module_ex(w, extras, 21u, 1, 0, NULL, NULL);
    expect_fail_pool(w, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 15u, 3u,
                     "pool exhausted by 17-operand node");

    /* A 68-operand node after the 20-node exact fill also fails closed. */
    fill_ops(ops[20], 68u);
    extras[20] = (md_ent_t){ 3u, ops[20], 68u };
    build_node_module_ex(w, extras, 21u, 1, 0, NULL, NULL);
    expect_fail_pool(w, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 15u, 3u,
                     "pool exhausted by 68-operand node");

    /* 19 x 52 + tail 37 (53 operands) is 1025 > 1024 -> fail closed. */
    md_ent_t extras2[20];
    for (uint32_t i = 0; i < 19u; i++) extras2[i] = extras[i];
    fill_ops(ops[19], 53u);
    extras2[19] = (md_ent_t){ 3u, ops[19], 53u };
    build_node_module_ex(w, extras2, 20u, 1, 0, NULL, NULL);
    expect_fail_pool(w, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 15u, 3u,
                     "pool overflow by tail 37");
    free(w);
    free(mod);
}

static void test_large_node_pool_exact_and_overflow(void)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    bw_t *w = (bw_t *)calloc(1, sizeof *w);
    if (!mod || !w) { free(mod); free(w); g_failures++; return; }
    static uint64_t ops[6][255];
    md_ent_t extras[6];
    /* Item 374 measured large-node bound: four 255-operand nodes (tail 239 x 4
     * = 956) plus one 84-operand node (tail 68) exactly fill the 1024-entry
     * shared pool with offsets 0/239/478/717/956. */
    for (uint32_t i = 0; i < 4u; i++) {
        fill_ops(ops[i], 255u);
        extras[i] = (md_ent_t){ 3u, ops[i], 255u };
    }
    fill_ops(ops[4], 84u);
    extras[4] = (md_ent_t){ 3u, ops[4], 84u };
    build_node_module_ex(w, extras, 5u, 1, 0, NULL, NULL);
    CHECK_EQ(decode_buf(w, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_node_count, 9u);
    CHECK_EQ(mod->md_index_entry_count, 11u);
    CHECK_EQ(mod->md_node_operand_pool_count,
             NVMTL_AIR_SEM_MAX_MD_NODE_POOL);
    for (uint32_t i = 0; i < 5u; i++) {
        const uint32_t expected_off = i * 239u;
        const uint32_t expected_count = i < 4u ? 255u : 84u;
        CHECK_EQ(mod->metadata[10u + i].node_operand_offset, expected_off);
        CHECK_EQ(mod->metadata[10u + i].operand_count, expected_count);
        CHECK_EQ(md_operand(mod, &mod->metadata[10u + i], expected_count - 1u),
                 ops[i][expected_count - 1u] == 0u ? -1
                     : (int32_t)(ops[i][expected_count - 1u] - 1u));
    }
    static char text[65536];
    size_t tlen = 0u;
    CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK(tlen > 0u);

    /* One more 17-operand node needs tail 1 beyond the exact fill -> fail
     * closed with no partial publication of the module or pool. */
    fill_ops(ops[5], 17u);
    extras[5] = (md_ent_t){ 3u, ops[5], 17u };
    build_node_module_ex(w, extras, 6u, 1, 0, NULL, NULL);
    expect_fail_pool(w, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 15u, 3u,
                     "large-node pool exhausted by tail 1");
    free(w);
    free(mod);
}

static void test_closure_and_reference_errors(void)
{
    bw_t *w = (bw_t *)calloc(1, sizeof *w);
    if (!w) { g_failures++; return; }
    uint64_t ops[68];
    /* Dangling metadata ID in the inline tail boundary slot (index 16). */
    fill_ops(ops, 17u);
    ops[16] = 999u;
    md_ent_t dangling17 = { 3u, ops, 17u };
    build_node_module_ex(w, &dangling17, 1u, 1, 0, NULL, NULL);
    expect_fail_pool(w, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 3u,
                     "pool dangling metadata ID");

    /* Dangling metadata ID deep in a 68-operand pool tail. */
    fill_ops(ops, 68u);
    ops[60] = 200u;
    md_ent_t dangling68 = { 3u, ops, 68u };
    build_node_module_ex(w, &dangling68, 1u, 1, 0, NULL, NULL);
    expect_fail_pool(w, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 3u,
                     "deep pool dangling metadata ID");

    /* Signed metadata-index range overflow in a pool tail operand. */
    fill_ops(ops, 68u);
    ops[20] = (uint64_t)INT32_MAX + 2u;
    md_ent_t huge_tail = { 3u, ops, 68u };
    build_node_module_ex(w, &huge_tail, 1u, 1, 0, NULL, NULL);
    expect_fail_pool(w, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 3u,
                     "pool tail signed index overflow");

    /* INT32_MAX + 1 fits the stored signed range but stays dangling at finalize. */
    fill_ops(ops, 17u);
    ops[0] = (uint64_t)INT32_MAX + 1u;
    md_ent_t maxref = { 3u, ops, 17u };
    build_node_module_ex(w, &maxref, 1u, 1, 0, NULL, NULL);
    expect_fail_pool(w, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 3u,
                     "INT32_MAX+1 dangling finalize");

    /* Null references in the pool tail stay -1 and are accepted. */
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (mod) {
        fill_ops(ops, 68u);
        ops[16] = 0u;
        ops[67] = 0u;
        md_ent_t nulltail = { 3u, ops, 68u };
        build_node_module_ex(w, &nulltail, 1u, 1, 0, NULL, NULL);
        CHECK_EQ(decode_buf(w, &info, mod, &err), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod->md_node_operand_pool_count, 52u);
        CHECK_EQ(md_operand(mod, &mod->metadata[10], 16u), -1);
        CHECK_EQ(md_operand(mod, &mod->metadata[10], 67u), -1);
        CHECK_EQ(mod->md_node_operand_pool[0], -1);
        CHECK_EQ(mod->md_node_operand_pool[51], -1);
        free(mod);
    }
    free(w);
}

static void test_index_closure_and_overflow(void)
{
    bw_t *w = (bw_t *)calloc(1, sizeof *w);
    if (!w) { g_failures++; return; }
    uint64_t ops[68];
    fill_ops(ops, 68u);
    md_ent_t node68 = { 3u, ops, 68u };
    build_node_module_ex(w, &node68, 1u, 1, 1, NULL, NULL);
    expect_fail_pool(w, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                     "large node bad span 38");
    build_node_module_ex(w, &node68, 1u, 1, 2, NULL, NULL);
    expect_fail_pool(w, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                     "large node bad delta 39");
    build_node_module_ex(w, &node68, 1u, 1, 3, NULL, NULL);
    expect_fail_pool(w, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                     "large node UINT64_MAX delta overflow");
    free(w);
}

static void test_truncation_large_pool(void)
{
    bw_t *w = (bw_t *)calloc(1, sizeof *w);
    if (!w) { g_failures++; return; }
    uint64_t ops[68];
    fill_ops(ops, 68u);
    md_ent_t node68 = { 3u, ops, 68u };
    size_t r38_bit = 0u, r39_bit = 0u;
    build_node_module_ex(w, &node68, 1u, 1, 0, &r38_bit, &r39_bit);
    const size_t full = w->bit / 8u;
    size_t cuts[7];
    cuts[0] = full / 2u;
    cuts[1] = r38_bit / 8u;
    cuts[2] = r38_bit / 8u + 2u;
    cuts[3] = r39_bit / 8u + 1u;
    cuts[4] = r39_bit / 8u + 4u;
    cuts[5] = full - 16u;
    cuts[6] = full - 1u;
    for (size_t i = 0; i < 7u; i++) {
        if (cuts[i] >= full) cuts[i] = full - 1u;
        nvmtl_air_decode_info_t info;
        nvmtl_air_decode_error_t err;
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
        if (!mod) { g_failures++; continue; }
        memset(mod, 0x5a, sizeof *mod);
        const int rc = nvmtl_air_decode_semantic_ex(w->buf, cuts[i], 0u,
                                                    &info, mod, &err);
        CHECK(rc != NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod->md_count, 0u);
        CHECK_EQ(mod->md_string_count, 0u);
        CHECK_EQ(mod->md_node_count, 0u);
        CHECK_EQ(mod->md_index_pair_count, 0u);
        CHECK_EQ(mod->md_index_entry_count, 0u);
        CHECK_EQ(mod->md_node_operand_pool_count, 0u);
        CHECK_EQ(mod->func_count, 0u);
        CHECK_EQ(mod->value_count, 0u);
        free(mod);
    }
    free(w);
}

/* Two module-level metadata blocks: block A has a 20-operand indexed node,
 * block B has a 17-operand node referencing block A metadata (cross-block /
 * cross-domain references) and its own record 38/39 pair. fault=1 corrupts
 * block B's second differential delta. */
static void build_two_block_module(bw_t *w, int fault)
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

    static uint64_t ops_a[20];
    static uint64_t ops_b[17];
    static uint64_t ops_b2[1];
    fill_ops(ops_a, 20u);
    fill_ops(ops_b, 17u);
    /* Block-local references in block B: string ID1 (block A), value ID5,
     * node ID7 (block A), node ID11 (block A large node), string ID12 (block B
     * record35), node ID13 (block B first extra), null 0, shared repeats. */
    const uint64_t refs[17] = { 1u, 0u, 5u, 7u, 11u, 12u, 13u, 1u, 5u,
                                11u, 12u, 0u, 7u, 5u, 1u, 11u, 12u };
    for (uint32_t i = 0; i < 17u; i++) ops_b[i] = refs[i];
    ops_b2[0] = 13u;

    /* Block A: strings ids 1..4; canonical entries ids 5..10; extra node id11. */
    blk_t ba = bw_begin_block(w, 2u, 15u, MDW);
    bw_def_rec35(w, MDW);
    bw_def_rec39(w, MDW);
    mdblob_t bl;
    blob_make(&bl, kRequired4, 4u);
    bw_emit_rec35(w, MDW, 4u, bl.off, bl.data, bl.len);
    md_ent_t extras_a[1] = { { 3u, ops_a, 20u } };
    md_ent_t ents_a[7];
    for (uint32_t i = 0; i < 6u; i++) ents_a[i] = kCanonical[i];
    ents_a[6] = extras_a[0];
    size_t offs_a[7];
    uint64_t deltas_a[7];
    uint64_t span_a = 0u;
    bw_t *e = (bw_t *)calloc(1, sizeof *e);
    if (!e) { g_failures++; return; }
    make_entries(e, ents_a, 7u, offs_a, &span_a, deltas_a);
    emit_38(w, span_a, 0u);
    copy_bits(w, e);
    bw_emit_rec39(w, MDW, deltas_a, 7u);
    bw_end_block(w, ba);

    /* Block B: record35 "y" id12; extra node id13 (17 ops); small node id14. */
    static const char *const kY[1] = { "y" };
    blk_t bb = bw_begin_block(w, 2u, 15u, MDW);
    bw_def_rec35(w, MDW);
    bw_def_rec39(w, MDW);
    blob_make(&bl, kY, 1u);
    bw_emit_rec35(w, MDW, 1u, bl.off, bl.data, bl.len);
    md_ent_t ents_b[2] = { { 3u, ops_b, 17u }, { 3u, ops_b2, 1u } };
    size_t offs_b[2];
    uint64_t deltas_b[2];
    uint64_t span_b = 0u;
    bw_init(e);
    for (uint32_t i = 0; i < 2u; i++) {
        offs_b[i] = e->bit;
        bw_rec(e, MDW, ents_b[i].code, ents_b[i].ops, ents_b[i].nops);
    }
    span_b = (uint64_t)(e->bit - offs_b[0]);
    deltas_b[0] = 0u;
    deltas_b[1] = (uint64_t)(offs_b[1] - offs_b[0]);
    if (fault == 1) deltas_b[1] += 1u;
    emit_38(w, span_b, 0u);
    copy_bits(w, e);
    bw_emit_rec39(w, MDW, deltas_b, 2u);
    bw_rec_chars(w, MDW, 4u, "air.kernel");
    uint64_t nr[1] = { 9u };
    bw_rec(w, MDW, 10u, nr, 1u);
    bw_end_block(w, bb);

    emit_function_block(w);
    bw_end_block(w, modb);
    emit_strtab_block(w, "kernel");
    free(e);
}

static void test_cross_block_and_domain(void)
{
    bw_t *w = (bw_t *)calloc(1, sizeof *w);
    if (!w) { g_failures++; return; }
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (!mod) { free(w); g_failures++; return; }
    build_two_block_module(w, 0);
    CHECK_EQ(decode_buf(w, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_string_count, 5u);
    CHECK_EQ(mod->md_count, 14u);
    CHECK_EQ(mod->md_node_count, 7u);
    CHECK_EQ(mod->md_index_pair_count, 2u);
    CHECK_EQ(mod->md_index_entry_count, 9u);
    CHECK_EQ(mod->md_node_operand_pool_count, 5u);
    CHECK_EQ(mod->metadata[10].node_operand_offset, 0u);
    CHECK_EQ(mod->metadata[10].operand_count, 20u);
    CHECK_EQ(mod->metadata[12].node_operand_offset, 4u);
    CHECK_EQ(mod->metadata[12].operand_count, 17u);
    CHECK_EQ(md_operand(mod, &mod->metadata[12], 0u), 0);   /* id1 string A */
    CHECK_EQ(md_operand(mod, &mod->metadata[12], 2u), 4);   /* id5 value A */
    CHECK_EQ(md_operand(mod, &mod->metadata[12], 4u), 10);  /* id11 node A */
    CHECK_EQ(md_operand(mod, &mod->metadata[12], 5u), 11);  /* id12 string B */
    CHECK_EQ(md_operand(mod, &mod->metadata[12], 6u), 12);  /* id13 node B */
    CHECK_EQ(md_operand(mod, &mod->metadata[12], 16u), 11);
    CHECK_EQ(mod->md_node_operand_pool[4], 11);
    static char text[65536];
    size_t tlen = 0u;
    CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK(tlen > 0u);

    /* Corrupted block B differential offset fails closed with no publish. */
    build_two_block_module(w, 1);
    expect_fail_pool(w, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                     "cross-block bad delta 39");
    free(mod);
    free(w);
}

#ifndef ITEM372_SANITIZER
static bw_t g_stack_w;
static nvmtl_air_sem_module_t g_stack_mod;
static int g_stack_ok;
static size_t g_stack_size;
static void *stack_worker(void *arg)
{
    (void)arg;
    g_stack_size = pthread_get_stacksize_np(pthread_self());
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    const int rc = decode_buf(&g_stack_w, &info, &g_stack_mod, &err);
    static char text[65536];
    size_t tlen = 0u;
    g_stack_ok = (rc == NVMTL_AIR_DECODE_OK &&
                  g_stack_mod.md_node_count == 5u &&
                  g_stack_mod.md_node_operand_pool_count == 52u &&
                  g_stack_mod.metadata[10].operand_count == 68u &&
                  g_stack_mod.metadata[10].node_operand_offset == 0u &&
                  md_operand(&g_stack_mod, &g_stack_mod.metadata[10], 67u) ==
                      (int32_t)(node_operand_value(67u) - 1u) &&
                  nvmtl_air_decode_to_text(&g_stack_mod, text, sizeof text,
                                           &tlen, &err) == NVMTL_AIR_DECODE_OK &&
                  tlen > 0u);
    return NULL;
}

static void test_secondary_thread_stack_512k(void)
{
    uint64_t ops[68];
    fill_ops(ops, 68u);
    md_ent_t node68 = { 3u, ops, 68u };
    build_node_module_ex(&g_stack_w, &node68, 1u, 1, 0, NULL, NULL);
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
    CHECK_EQ(g_stack_size, (size_t)(512u * 1024u));
    CHECK_EQ(g_stack_ok, 1);
    pthread_attr_destroy(&attr);
}
#endif

#ifdef ITEM372_ALLOC_HOOK
static int g_fail_on_call;
static int g_alloc_calls;
static int g_free_calls;
static int g_live;
static int g_bad_args;
void *item372_test_calloc(size_t count, size_t size);
void item372_test_free(void *p);
void *item372_test_calloc(size_t count, size_t size)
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
void item372_test_free(void *p)
{
    if (p) {
        g_free_calls++;
        g_live--;
    }
    free(p);
}

static void test_allocation_failures(void)
{
    static bw_t w;
    uint64_t ops[68];
    fill_ops(ops, 68u);
    md_ent_t node68 = { 3u, ops, 68u };
    build_node_module_ex(&w, &node68, 1u, 1, 0, NULL, NULL);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    static nvmtl_air_sem_module_t mod;
    g_fail_on_call = 0; g_alloc_calls = 0; g_free_calls = 0;
    g_live = 0; g_bad_args = 0;
    memset(&mod, 0, sizeof mod);
    CHECK_EQ(nvmtl_air_decode_semantic_ex(w.buf, w.bit / 8u, 0u,
                                          &info, &mod, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(g_alloc_calls, 2);
    CHECK_EQ(g_free_calls, 2);
    CHECK_EQ(g_live, 0);
    CHECK_EQ(g_bad_args, 0);
    CHECK_EQ(mod.md_node_operand_pool_count, 52u);

    for (int fail = 1; fail <= 2; fail++) {
        g_fail_on_call = fail; g_alloc_calls = 0; g_free_calls = 0;
        g_live = 0; g_bad_args = 0;
        memset(&mod, 0x5a, sizeof mod);
        CHECK_EQ(nvmtl_air_decode_semantic_ex(w.buf, w.bit / 8u, 0u,
                                              &info, &mod, &err),
                 NVMTL_AIR_DECODE_ERR_NOMEM);
        CHECK_EQ(err.status, NVMTL_AIR_DECODE_ERR_NOMEM);
        CHECK_EQ(g_alloc_calls, 2);
        CHECK_EQ(g_free_calls, 1);
        CHECK_EQ(g_live, 0);
        CHECK_EQ(g_bad_args, 0);
        CHECK_EQ(mod.md_count, 0u);
        CHECK_EQ(mod.md_node_count, 0u);
        CHECK_EQ(mod.md_node_operand_pool_count, 0u);
        CHECK_EQ(mod.value_count, 0u);
        CHECK_EQ(mod.func_count, 0u);
    }
    g_fail_on_call = 0; g_alloc_calls = 0; g_free_calls = 0;
    g_live = 0; g_bad_args = 0;
    memset(&mod, 0, sizeof mod);
    CHECK_EQ(nvmtl_air_decode_semantic_ex(w.buf, w.bit / 8u, 0u,
                                          &info, &mod, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(g_live, 0);
    CHECK_EQ(g_bad_args, 0);
    CHECK_EQ(mod.md_node_operand_pool_count, 52u);
}
#endif

#ifndef ITEM372_ALLOC_HOOK
int main(void)
{
    test_measured_boundaries_and_pool_offsets();
    test_pool_exhaustion_exact_and_overflow();
    test_large_node_pool_exact_and_overflow();
    test_closure_and_reference_errors();
    test_index_closure_and_overflow();
    test_truncation_large_pool();
    test_cross_block_and_domain();
#ifndef ITEM372_SANITIZER
    test_secondary_thread_stack_512k();
#endif
    if (g_failures) {
        fprintf(stderr, "test_item372_air_metadata_node_pool: %d failures\n",
                g_failures);
        return 1;
    }
    printf("test_item372_air_metadata_node_pool: OK (%d checks normal)\n",
           g_checks);
    return 0;
}
#else
int main(void)
{
    test_measured_boundaries_and_pool_offsets();
    test_pool_exhaustion_exact_and_overflow();
    test_large_node_pool_exact_and_overflow();
    test_closure_and_reference_errors();
    test_index_closure_and_overflow();
    test_truncation_large_pool();
    test_cross_block_and_domain();
#ifndef ITEM372_SANITIZER
    test_secondary_thread_stack_512k();
#endif
    test_allocation_failures();
    if (g_failures) {
        fprintf(stderr, "test_item372_air_metadata_node_pool alloc hook: "
                "%d failures in %d checks\n", g_failures, g_checks);
        return 1;
    }
    printf("test_item372_air_metadata_node_pool alloc hook: OK (%d checks)\n",
           g_checks);
    return 0;
}
#endif
