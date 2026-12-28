/*
 * NullArc - Item 370 AIR named metadata (block 15 records 4/10) tests.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hand-authored LLVM bitstream fixtures (no LLVM code or tools): measured
 * 187-sample named metadata sequence (llvm.module.flags and successors),
 * name bytes/order/pairing, metadata numbering and node-kind checks, shared
 * nodes, bounded storage boundaries (31-byte name, 60/64 refs, 128 total),
 * duplicate/illegal/unknown/orphan/mismatch/wrong-domain rejection,
 * record 38/39 index closure preservation, 27-item metadata value gate
 * preservation, truncation and no-partial-publish checks.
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
    /* Fail-closed: failed decode must not publish partial module, named
     * metadata or index state. */
    CHECK_EQ(mod->md_count, 0u);
    CHECK_EQ(mod->md_string_count, 0u);
    CHECK_EQ(mod->md_node_count, 0u);
    CHECK_EQ(mod->md_attachment_count, 0u);
    CHECK_EQ(mod->md_named_count, 0u);
    CHECK_EQ(mod->md_named_ref_count, 0u);
    CHECK_EQ(mod->md_name_binding_count, 0u);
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

/* ---- Item 370 named metadata fixtures and tests -------------------------- */

static void bw_rec_bytes(bw_t *w, unsigned width, uint32_t code,
                         const uint8_t *bytes, uint32_t n)
{
    bw_put(w, 3u, width);
    bw_vbr(w, code, 6u);
    bw_vbr(w, n, 6u);
    for (uint32_t i = 0; i < n; i++) bw_vbr(w, bytes[i], 6u);
}

/* Local abbreviation (next id 6 after open_min_meta's rec35/rec39) for a
 * malformed record carrying a BLOB payload. */
static void bw_def_rec_blob_code(bw_t *w, unsigned width, uint64_t code)
{
    bw_put(w, 2u, width);
    bw_vbr(w, 2u, 5u);
    bw_put(w, 1u, 1u); bw_vbr(w, code, 8u);
    bw_put(w, 0u, 1u); bw_put(w, 5u, 3u);
}
static void bw_emit_rec_blob_id(bw_t *w, unsigned width, unsigned id,
                                const uint8_t *blob, size_t len)
{
    bw_put(w, id, width);
    bw_vbr(w, (uint64_t)len, 6u);
    bw_align32(w);
    for (size_t i = 0; i < len; i++) bw_put(w, blob[i], 8u);
    bw_align32(w);
}

typedef struct {
    const char *name;
    const uint64_t *refs;
    uint32_t nrefs;
} nv_name_bind_t;

typedef struct {
    const nv_name_bind_t *binds;
    uint32_t nbinds;
    int outputs_nonempty;
    int indexed;
    int corrupt_span;
    int corrupt_delta;
    int name_inside_index;
    int bad_value; /* 1 = type mismatch [1,1], 2 = value id range [2,99] */
    size_t *name_start_bit;
    size_t *r38_bit;
    size_t *r39_bit;
} nv_named_opt_t;

static void build_named_module(bw_t *w, const nv_named_opt_t *o)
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
    if (o->indexed) bw_def_rec39(w, MDW);
    mdblob_t bl;
    blob_make(&bl, kRequired4, 4u);
    bw_emit_rec35(w, MDW, 4u, bl.off, bl.data, bl.len);

    static const uint64_t val0[2] = { 2u, 1u };
    static const uint64_t val1[2] = { 1u, 0u };
    static const uint64_t bad1[2] = { 1u, 1u };
    static const uint64_t bad2[2] = { 2u, 99u };
    static const uint64_t arg[5] = { 5u, 1u, 2u, 3u, 4u };
    static const uint64_t in[1] = { 7u };
    static const uint64_t out[1] = { 6u };
    static const uint64_t entry[3] = { 6u, 9u, 8u };
    md_ent_t ents[6] = {
        { 2u, o->bad_value == 1 ? bad1 : (o->bad_value == 2 ? bad2 : val0), 2u },
        { 2u, val1, 2u },
        { 3u, arg, 5u },
        { 3u, in, 1u },
        { 3u, o->outputs_nonempty ? out : NULL, o->outputs_nonempty ? 1u : 0u },
        { 3u, entry, 3u },
    };
    size_t offs[6];
    uint64_t deltas[6];
    uint64_t span = 0u;
    bw_t e;
    make_entries(&e, ents, 6u, offs, &span, deltas);
    size_t r38 = 0u, r39 = 0u;
    if (o->indexed) {
        r38 = w->bit;
        emit_38(w, span + (o->corrupt_span ? 1u : 0u), 0u);
        if (o->name_inside_index) bw_rec_chars(w, MDW, 4u, "air.kernel");
        copy_bits(w, &e);
        r39 = w->bit;
        if (o->corrupt_delta) deltas[1] += 1u;
        bw_emit_rec39(w, MDW, deltas, 6u);
    } else {
        copy_bits(w, &e);
    }
    if (o->r38_bit) *o->r38_bit = r38;
    if (o->r39_bit) *o->r39_bit = r39;
    if (o->name_start_bit) *o->name_start_bit = w->bit;
    for (uint32_t i = 0; i < o->nbinds; i++) {
        bw_rec_chars(w, MDW, 4u, o->binds[i].name);
        if (o->binds[i].nrefs)
            bw_rec(w, MDW, 10u, o->binds[i].refs, o->binds[i].nrefs);
        else
            bw_rec(w, MDW, 10u, NULL, 0u);
    }
    bw_end_block(w, mb);
    emit_function_block(w);
    bw_end_block(w, modb);
    emit_strtab_block(w, "kernel");
}

static const uint64_t kNine[9] = { 9u, 9u, 9u, 9u, 9u, 9u, 9u, 9u, 9u };
static const uint64_t kThree[3] = { 6u, 7u, 8u };
static const uint64_t kOne9[1] = { 9u };
static const uint64_t kOne7[1] = { 7u };
static const uint64_t kOne6[1] = { 6u };

static const nv_name_bind_t kRealSix[6] = {
    { "llvm.module.flags", kNine, 9u },
    { "llvm.ident", kOne7, 1u },
    { "air.version", kOne6, 1u },
    { "air.language_version", kOne7, 1u },
    { "air.compile_options", kThree, 3u },
    { "air.kernel", kOne9, 1u },
};

static void test_real_sequence_bindings(void)
{
    bw_t w;
    nv_named_opt_t o;
    memset(&o, 0, sizeof o);
    o.binds = kRealSix;
    o.nbinds = 6u;
    build_named_module(&w, &o);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (!mod) { g_failures++; return; }
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_count, 10u);
    CHECK_EQ(mod->md_string_count, 4u);
    CHECK_EQ(mod->md_node_count, 4u);
    CHECK_EQ(mod->value_count, 2u);
    CHECK_EQ(mod->type_count, 5u);
    CHECK_EQ(mod->md_name_binding_count, 6u);
    CHECK_EQ(mod->md_named_count, 6u);
    CHECK_EQ(mod->md_named_ref_count, 16u);
    CHECK_EQ(mod->md_index_pair_count, 0u);
    static const char *const names[6] = {
        "llvm.module.flags", "llvm.ident", "air.version",
        "air.language_version", "air.compile_options", "air.kernel"
    };
    static const uint32_t offs[6] = { 0u, 9u, 10u, 11u, 12u, 15u };
    static const uint32_t counts[6] = { 9u, 1u, 1u, 1u, 3u, 1u };
    for (uint32_t i = 0; i < 6u; i++) {
        CHECK(strcmp(mod->md_named[i].name, names[i]) == 0);
        CHECK_EQ(strlen(mod->md_named[i].name), strlen(names[i]));
        CHECK(memcmp(mod->md_named[i].name, names[i],
                     strlen(names[i]) + 1u) == 0);
        CHECK_EQ(mod->md_named[i].ref_offset, offs[i]);
        CHECK_EQ(mod->md_named[i].ref_count, counts[i]);
    }
    static const uint32_t refs[16] = {
        9u, 9u, 9u, 9u, 9u, 9u, 9u, 9u, 9u,
        7u, 6u, 7u, 6u, 7u, 8u, 9u
    };
    for (uint32_t i = 0; i < 16u; i++)
        CHECK_EQ(mod->md_named_refs[i], refs[i]);
    /* Shared node index 9 appears in llvm.module.flags and air.kernel;
     * node 7 is shared by llvm.ident and air.language_version. */
    CHECK_EQ(mod->md_named_refs[0], mod->md_named_refs[15]);
    CHECK_EQ(mod->md_named_refs[9], mod->md_named_refs[11]);
    CHECK_EQ(mod->air_stage, NVMTL_AIR_SEM_STAGE_KERNEL);
    CHECK(strcmp(mod->air_entry_name, "air.kernel") == 0);
    CHECK_EQ(mod->air_entry_node, 9u);
    CHECK_EQ(mod->air_outputs_node, 8u);
    CHECK_EQ(mod->air_inputs_node, 7u);
    CHECK_EQ(mod->air_entry_function, 0u);
    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t tlen = 0u;
    CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK(tlen > 0u);
    CHECK(strstr(text, "!llvm.module.flags = !{!3, !3, !3, !3, !3, !3, !3, !3, !3}\n") != NULL);
    CHECK(strstr(text, "!llvm.ident = !{!1}\n") != NULL);
    CHECK(strstr(text, "!air.version = !{!0}\n") != NULL);
    CHECK(strstr(text, "!air.language_version = !{!1}\n") != NULL);
    CHECK(strstr(text, "!air.compile_options = !{!0, !1, !2}\n") != NULL);
    CHECK(strstr(text, "!air.kernel = !{!3}\n") != NULL);
    free(mod);
}

static void test_all_real_names_and_stages(void)
{
    static const char *const nonstage[8] = {
        "llvm.module.flags", "llvm.ident", "air.version",
        "air.language_version", "air.compile_options", "air.sampler_states",
        "air.function_constants", "air.visible_function_references"
    };
    static const uint32_t stage_kind[3] = {
        NVMTL_AIR_SEM_STAGE_KERNEL, NVMTL_AIR_SEM_STAGE_VERTEX,
        NVMTL_AIR_SEM_STAGE_FRAGMENT
    };
    static const char *const stage_name[3] = {
        "air.kernel", "air.vertex", "air.fragment"
    };
    for (uint32_t si = 0; si < 3u; si++) {
        nv_name_bind_t binds[9];
        for (uint32_t i = 0; i < 8u; i++) {
            binds[i].name = nonstage[i];
            if (i == 0u) { binds[i].refs = kNine; binds[i].nrefs = 9u; }
            else if (i == 4u) { binds[i].refs = kThree; binds[i].nrefs = 3u; }
            else { binds[i].refs = kOne7; binds[i].nrefs = 1u; }
        }
        binds[8].name = stage_name[si];
        binds[8].refs = kOne9;
        binds[8].nrefs = 1u;
        bw_t w;
        nv_named_opt_t o;
        memset(&o, 0, sizeof o);
        o.binds = binds;
        o.nbinds = 9u;
        o.outputs_nonempty = (si != 0u);
        build_named_module(&w, &o);
        nvmtl_air_decode_info_t info;
        nvmtl_air_decode_error_t err;
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
        if (!mod) { g_failures++; continue; }
        CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod->md_name_binding_count, 9u);
        CHECK_EQ(mod->md_named_count, 9u);
        CHECK_EQ(mod->md_named_ref_count, 19u);
        for (uint32_t i = 0; i < 8u; i++) {
            CHECK(strcmp(mod->md_named[i].name, nonstage[i]) == 0);
            CHECK(memcmp(mod->md_named[i].name, nonstage[i],
                         strlen(nonstage[i]) + 1u) == 0);
        }
        CHECK(strcmp(mod->md_named[8].name, stage_name[si]) == 0);
        CHECK_EQ(strlen(mod->md_named[7].name), 31u);
        CHECK_EQ(mod->air_stage, stage_kind[si]);
        CHECK(strcmp(mod->air_entry_name, stage_name[si]) == 0);
        char text[NVMTL_AIR_SEM_MAX_TEXT];
        size_t tlen = 0u;
        CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &err),
                 NVMTL_AIR_DECODE_OK);
        for (uint32_t i = 0; i < 8u; i++)
            CHECK(strstr(text, nonstage[i]) != NULL);
        CHECK(strstr(text, stage_name[si]) != NULL);
        free(mod);
    }
}

static void test_budgets_and_boundaries(void)
{
    bw_t w;
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (!mod) { g_failures++; return; }
    uint64_t ref60[60];
    for (uint32_t i = 0; i < 60u; i++) ref60[i] = 9u;
    uint64_t ref7[7];
    for (uint32_t i = 0; i < 7u; i++) ref7[i] = 9u;
    uint64_t ref8[8];
    for (uint32_t i = 0; i < 8u; i++) ref8[i] = 9u;
    /* Exact 128 total-ref budget (60 + 60 + 7 + 1). */
    nv_name_bind_t b128[4] = {
        { "llvm.module.flags", ref60, 60u },
        { "llvm.ident", ref60, 60u },
        { "air.version", ref7, 7u },
        { "air.kernel", kOne9, 1u },
    };
    nv_named_opt_t o;
    memset(&o, 0, sizeof o);
    o.binds = b128; o.nbinds = 4u;
    build_named_module(&w, &o);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_named_count, 4u);
    CHECK_EQ(mod->md_named_ref_count, 128u);
    CHECK_EQ(mod->md_named[0].ref_count, 60u);
    CHECK_EQ(mod->md_named[1].ref_count, 60u);
    CHECK_EQ(mod->md_named[2].ref_count, 7u);
    CHECK_EQ(mod->md_named[3].ref_offset, 127u);
    CHECK_EQ(mod->md_named_refs[127], 9u);
    /* 129 total refs -> bounded storage rejection. */
    nv_name_bind_t b129[4] = {
        { "llvm.module.flags", ref60, 60u },
        { "llvm.ident", ref60, 60u },
        { "air.version", ref8, 8u },
        { "air.kernel", kOne9, 1u },
    };
    memset(&o, 0, sizeof o);
    o.binds = b129; o.nbinds = 4u;
    build_named_module(&w, &o);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 15u, 10u,
                "129 named refs over budget");
    /* 64 operands is the unchanged generic reader cap; 65 rejects it. */
    uint64_t ref64[64];
    for (uint32_t i = 0; i < 64u; i++) ref64[i] = 9u;
    uint64_t ref65[65];
    for (uint32_t i = 0; i < 65u; i++) ref65[i] = 9u;
    nv_name_bind_t b64[2] = {
        { "llvm.module.flags", ref64, 64u },
        { "air.kernel", kOne9, 1u },
    };
    memset(&o, 0, sizeof o);
    o.binds = b64; o.nbinds = 2u;
    build_named_module(&w, &o);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_named[0].ref_count, 64u);
    CHECK_EQ(mod->md_named_ref_count, 65u);
    nv_name_bind_t b65[1] = { { "llvm.module.flags", ref65, 65u } };
    memset(&o, 0, sizeof o);
    o.binds = b65; o.nbinds = 1u;
    build_named_module(&w, &o);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_RECORD_LIMIT, 15u, 10u,
                "65 named operands reader cap");
    /* 31-byte real name accepted above; 32-byte name rejected untruncated. */
    uint8_t long32[32];
    for (uint32_t i = 0; i < 32u; i++) long32[i] = (uint8_t)'a';
    blk_t modb, mb;
    open_min_meta(&w, &modb, &mb, 1);
    bw_rec_bytes(&w, MDW, 4u, long32, 32u);
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 15u, 4u,
                "32-byte name over budget");
    free(mod);
}

static void test_pairing_and_name_errors(void)
{
    bw_t w;
    blk_t modb, mb;
    /* NAMED_NODE without a preceding NAME. */
    open_min_meta(&w, &modb, &mb, 1);
    bw_rec(&w, MDW, 10u, kOne9, 1u);
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 10u,
                "named node without name");
    /* NAME followed by a non-NAMED_NODE record (mismatch). */
    open_min_meta(&w, &modb, &mb, 1);
    bw_rec_chars(&w, MDW, 4u, "llvm.module.flags");
    {
        uint64_t op[1] = { 1u };
        bw_rec(&w, MDW, 3u, op, 1u);
    }
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 3u,
                "name followed by node record");
    /* NAME followed by another NAME. */
    open_min_meta(&w, &modb, &mb, 1);
    bw_rec_chars(&w, MDW, 4u, "llvm.module.flags");
    bw_rec_chars(&w, MDW, 4u, "llvm.ident");
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 4u,
                "name followed by name");
    /* Orphan NAME at block end. */
    open_min_meta(&w, &modb, &mb, 1);
    bw_rec_chars(&w, MDW, 4u, "air.kernel");
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, UINT32_MAX,
                "orphan name at block end");
    /* Empty name, illegal bytes (NUL/control/DEL/high/space). */
    open_min_meta(&w, &modb, &mb, 1);
    bw_rec(&w, MDW, 4u, NULL, 0u);
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 4u,
                "empty name");
    static const uint8_t bad_bytes[5][2] = {
        { 0x00u, 0u }, { 0x1fu, 0u }, { 0x7fu, 0u }, { 0x80u, 0u }, { 0x20u, 0u }
    };
    for (uint32_t i = 0; i < 5u; i++) {
        open_min_meta(&w, &modb, &mb, 1);
        bw_rec_bytes(&w, MDW, 4u, bad_bytes[i], 1u);
        close_min_meta(&w, modb, mb);
        expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 4u,
                    "illegal name byte");
    }
    /* NAME with BLOB payload. */
    open_min_meta(&w, &modb, &mb, 1);
    bw_def_rec_blob_code(&w, MDW, 4u);
    {
        const uint8_t junk[3] = { 0x61u, 0x62u, 0x63u };
        bw_emit_rec_blob_id(&w, MDW, 6u, junk, sizeof junk);
    }
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 4u,
                "name blob payload");
    /* NAMED_NODE with BLOB payload. */
    open_min_meta(&w, &modb, &mb, 1);
    bw_rec_chars(&w, MDW, 4u, "air.kernel");
    bw_def_rec_blob_code(&w, MDW, 10u);
    {
        const uint8_t junk[3] = { 0x01u, 0x02u, 0x03u };
        bw_emit_rec_blob_id(&w, MDW, 6u, junk, sizeof junk);
    }
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 10u,
                "named node blob payload");
    /* Empty NAMED_NODE operand list. */
    open_min_meta(&w, &modb, &mb, 1);
    bw_rec_chars(&w, MDW, 4u, "air.kernel");
    bw_rec(&w, MDW, 10u, NULL, 0u);
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 10u,
                "named node empty operands");
    /* Stage binding with two refs keeps the pinned invalid-reference shape. */
    open_min_meta(&w, &modb, &mb, 1);
    bw_rec_chars(&w, MDW, 4u, "air.kernel");
    {
        uint64_t two[2] = { 9u, 7u };
        bw_rec(&w, MDW, 10u, two, 2u);
    }
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "stage named node two refs");
    /* Legacy pinned refusal: lone non-stage leading name (llvm.ident). */
    open_min_meta(&w, &modb, &mb, 1);
    bw_rec_chars(&w, MDW, 4u, "llvm.ident");
    bw_rec(&w, MDW, 10u, kOne9, 1u);
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 15u, 4u,
                "leading llvm.ident unsupported");
    /* Unknown name (after a valid llvm.module.flags pair). */
    open_min_meta(&w, &modb, &mb, 1);
    bw_rec_chars(&w, MDW, 4u, "llvm.module.flags");
    bw_rec(&w, MDW, 10u, kOne9, 1u);
    bw_rec_chars(&w, MDW, 4u, "llvm.unknown");
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 15u, 4u,
                "unknown named metadata name");
    /* Leading unknown name. */
    open_min_meta(&w, &modb, &mb, 1);
    bw_rec_chars(&w, MDW, 4u, "unknown.first");
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 15u, 4u,
                "leading unknown name");
    /* Duplicate name conflict (same name twice, same or different refs). */
    open_min_meta(&w, &modb, &mb, 1);
    bw_rec_chars(&w, MDW, 4u, "llvm.module.flags");
    bw_rec(&w, MDW, 10u, kOne9, 1u);
    bw_rec_chars(&w, MDW, 4u, "llvm.module.flags");
    bw_rec(&w, MDW, 10u, kOne7, 1u);
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 4u,
                "duplicate name conflict");
    /* Duplicate stage role: air.kernel then air.vertex. */
    open_min_meta(&w, &modb, &mb, 1);
    bw_rec_chars(&w, MDW, 4u, "air.kernel");
    bw_rec(&w, MDW, 10u, kOne9, 1u);
    bw_rec_chars(&w, MDW, 4u, "air.vertex");
    close_min_meta(&w, modb, mb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 4u,
                "duplicate stage named metadata");
}

static void test_wrong_domain_and_value_gate(void)
{
    bw_t w;
    nv_named_opt_t o;
    static const uint64_t ref0[1] = { 0u };   /* metadata string index */
    static const uint64_t ref4[1] = { 4u };   /* metadata VALUE index */
    static const uint64_t ref10[1] = { 10u }; /* out of range */
    static const uint64_t refhuge[1] = { (uint64_t)UINT32_MAX + 1u };
    nv_name_bind_t bad_string[2] = {
        { "llvm.module.flags", ref0, 1u },
        { "air.kernel", kOne9, 1u },
    };
    memset(&o, 0, sizeof o);
    o.binds = bad_string; o.nbinds = 2u;
    build_named_module(&w, &o);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "named ref to metadata string");
    nv_name_bind_t bad_value[2] = {
        { "llvm.module.flags", ref4, 1u },
        { "air.kernel", kOne9, 1u },
    };
    memset(&o, 0, sizeof o);
    o.binds = bad_value; o.nbinds = 2u;
    build_named_module(&w, &o);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "named ref to metadata value");
    nv_name_bind_t bad_range[2] = {
        { "llvm.module.flags", ref10, 1u },
        { "air.kernel", kOne9, 1u },
    };
    memset(&o, 0, sizeof o);
    o.binds = bad_range; o.nbinds = 2u;
    build_named_module(&w, &o);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "named ref out of range");
    nv_name_bind_t bad_second[3] = {
        { "llvm.module.flags", kOne9, 1u },
        { "llvm.ident", ref4, 1u },
        { "air.kernel", kOne9, 1u },
    };
    memset(&o, 0, sizeof o);
    o.binds = bad_second; o.nbinds = 3u;
    build_named_module(&w, &o);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "second named binding wrong domain");
    nv_name_bind_t bad_huge[2] = {
        { "llvm.module.flags", refhuge, 1u },
        { "air.kernel", kOne9, 1u },
    };
    memset(&o, 0, sizeof o);
    o.binds = bad_huge; o.nbinds = 2u;
    build_named_module(&w, &o);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "named ref exceeds uint32");
    /* Missing stage binding (only non-stage known names) reaches finalize. */
    nv_name_bind_t no_stage[2] = {
        { "llvm.module.flags", kOne9, 1u },
        { "llvm.ident", kOne7, 1u },
    };
    memset(&o, 0, sizeof o);
    o.binds = no_stage; o.nbinds = 2u;
    build_named_module(&w, &o);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "missing stage binding");
    /* 27-item value gate unchanged: value type mismatch and range reject at
     * record 2 before any named metadata pair is reached. */
    nv_name_bind_t valid[1] = { { "air.kernel", kOne9, 1u } };
    memset(&o, 0, sizeof o);
    o.binds = valid; o.nbinds = 1u; o.bad_value = 1;
    build_named_module(&w, &o);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 2u,
                "metadata value type mismatch unchanged");
    o.bad_value = 2;
    build_named_module(&w, &o);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 2u,
                "metadata value range unchanged");
}

static void test_index_closure_and_truncation(void)
{
    bw_t w;
    nv_named_opt_t o;
    memset(&o, 0, sizeof o);
    o.binds = kRealSix;
    o.nbinds = 6u;
    o.indexed = 1;
    build_named_module(&w, &o);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (!mod) { g_failures++; return; }
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_index_pair_count, 1u);
    CHECK_EQ(mod->md_index_entry_count, 6u);
    CHECK_EQ(mod->md_named_count, 6u);
    CHECK_EQ(mod->md_named_ref_count, 16u);
    CHECK_EQ(mod->air_stage, NVMTL_AIR_SEM_STAGE_KERNEL);
    CHECK_EQ(mod->md_named[5].ref_count, 1u);
    CHECK_EQ(mod->md_named_refs[15], 9u);
    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t tlen = 0u;
    CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &err),
             NVMTL_AIR_DECODE_OK);
    free(mod);
    /* Index closure still rejects a wrong span or delta with names after 39. */
    memset(&o, 0, sizeof o);
    o.binds = kRealSix; o.nbinds = 6u; o.indexed = 1; o.corrupt_span = 1;
    build_named_module(&w, &o);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                "named metadata bad index span");
    memset(&o, 0, sizeof o);
    o.binds = kRealSix; o.nbinds = 6u; o.indexed = 1; o.corrupt_delta = 1;
    build_named_module(&w, &o);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                "named metadata bad index delta");
    /* Name inside the active record 38..39 run remains malformed. */
    memset(&o, 0, sizeof o);
    o.binds = kRealSix; o.nbinds = 6u; o.indexed = 1; o.name_inside_index = 1;
    build_named_module(&w, &o);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 4u,
                "name inside index run");
    /* Truncation across the named metadata region fails closed. */
    size_t name_start = 0u;
    memset(&o, 0, sizeof o);
    o.binds = kRealSix; o.nbinds = 6u; o.name_start_bit = &name_start;
    build_named_module(&w, &o);
    const size_t full = w.bit / 8u;
    const size_t ns = name_start / 8u;
    size_t cuts[8];
    cuts[0] = full / 2u;
    cuts[1] = ns;
    cuts[2] = ns + 1u;
    cuts[3] = ns + 4u;
    cuts[4] = ns + 12u;
    cuts[5] = full > 16u ? full - 16u : 1u;
    cuts[6] = full > 4u ? full - 4u : 1u;
    cuts[7] = full - 1u;
    for (size_t ci = 0; ci < 8u; ci++) {
        size_t cut = cuts[ci];
        if (cut >= full) cut = full - 1u;
        if (cut == 0u) cut = 1u;
        nvmtl_air_sem_module_t *m2 =
            (nvmtl_air_sem_module_t *)calloc(1, sizeof *m2);
        if (!m2) { g_failures++; continue; }
        const int rc = nvmtl_air_decode_semantic_ex(w.buf, cut, 0u,
                                                    &info, m2, &err);
        CHECK(rc != NVMTL_AIR_DECODE_OK);
        CHECK_EQ(m2->md_count, 0u);
        CHECK_EQ(m2->md_named_count, 0u);
        CHECK_EQ(m2->md_named_ref_count, 0u);
        CHECK_EQ(m2->md_name_binding_count, 0u);
        CHECK_EQ(m2->md_index_pair_count, 0u);
        CHECK_EQ(m2->air_stage, NVMTL_AIR_SEM_STAGE_NONE);
        free(m2);
    }
}

static void test_preserved_indexed_node_budget(void)
{
    bw_t w;
    uint64_t ops68[68];
    for (uint32_t i = 0; i < 68u; i++) ops68[i] = 1u;
    md_ent_t extra = { 3u, ops68, 68u };
    build_node_module(&w, &extra, 1u, 1, NULL, NULL, 0, 0);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (!mod) { g_failures++; return; }
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_named_count, 1u);
    CHECK_EQ(mod->md_named_ref_count, 1u);
    CHECK(strcmp(mod->md_named[0].name, "air.kernel") == 0);
    CHECK_EQ(mod->md_named_refs[0], 9u);
    CHECK_EQ(mod->md_index_pair_count, 1u);
    CHECK_EQ(mod->md_index_entry_count, 7u);
    CHECK_EQ(mod->md_node_count, 5u);
    CHECK_EQ(mod->metadata[10].operand_count, 68u);
    CHECK_EQ(mod->air_stage, NVMTL_AIR_SEM_STAGE_KERNEL);
    free(mod);
    /* Item 376 carries the Item 374 measured large-node bound (255) in the
     * indexed run; 256 stays at the scoped reader RECORD_LIMIT. */
    uint64_t ops256[256];
    for (uint32_t i = 0; i < 256u; i++) ops256[i] = 1u;
    md_ent_t extra256 = { 3u, ops256, 256u };
    build_node_module(&w, &extra256, 1u, 1, NULL, NULL, 0, 0);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_RECORD_LIMIT, 15u, 3u,
                "256 indexed node operands still reader-limited");
}

int main(void)
{
    test_real_sequence_bindings();
    test_all_real_names_and_stages();
    test_budgets_and_boundaries();
    test_pairing_and_name_errors();
    test_wrong_domain_and_value_gate();
    test_index_closure_and_truncation();
    test_preserved_indexed_node_budget();
    if (g_failures) {
        fprintf(stderr, "test_item370_air_metadata_name: %d failures\n",
                g_failures);
        return 1;
    }
    printf("test_item370_air_metadata_name: OK (%d checks normal)\n", g_checks);
    return 0;
}
