/*
 * NullArc - Item 363 AIR METADATA_STRINGS (block 15 record 35) strict decode
 * and bounded shared-metadata reference tests.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Original hand-authored LLVM bitstream fixtures (no LLVM code or tools):
 * measured METADATA_STRINGS blob encoding (VBR6 length header padded to a
 * 4-byte aligned data offset + printable concatenated strings), shared
 * metadata table ID assignment/order, cross-kind/forward/shared/self-loop/
 * cycle/empty-node references, metadata attachments (block 16 record 11)
 * bound to the block 22 kind table, byte/entry budgets, truncation, malformed
 * blobs and fail-closed no-partial-commit behavior.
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
    size_t bits;       /* header bit length */
    size_t off;        /* aligned data offset */
    size_t len;        /* total blob length */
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
    bw_put(w, 2u, width);                 /* DEFINE_ABBREV */
    bw_vbr(w, 4u, 5u);                    /* 3 scalar fields + blob marker */
    bw_put(w, 1u, 1u); bw_vbr(w, 35u, 8u); /* literal 35 */
    bw_put(w, 0u, 1u); bw_put(w, 2u, 3u); bw_vbr(w, 6u, 5u);
    bw_put(w, 0u, 1u); bw_put(w, 2u, 3u); bw_vbr(w, 6u, 5u);
    bw_put(w, 0u, 1u); bw_put(w, 5u, 3u); /* blob payload */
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

/* Standard valid module fixture (Item 303/316/360 base shape). */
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
static void emit_kind_record(bw_t *w, unsigned width, uint64_t kind, const char *s)
{
    const uint32_t n = (uint32_t)strlen(s);
    bw_put(w, 3u, width);
    bw_vbr(w, 6u, 6u);
    bw_vbr(w, 1u + n, 6u);
    bw_vbr(w, kind, 6u);
    for (uint32_t i = 0; i < n; i++) bw_vbr(w, (unsigned char)s[i], 6u);
}
static void emit_kind_block(bw_t *w, const char *const *names, uint32_t nkinds)
{
    blk_t b = bw_begin_block(w, 2u, 22u, 3u);
    for (uint32_t i = 0; i < nkinds; i++) emit_kind_record(w, 3u, i, names[i]);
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

/* Forward declaration for attachment block emitters. */
typedef void (*attach_emit_fn)(bw_t *w);
static void emit_function_block_attach(bw_t *w, attach_emit_fn attach)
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
    if (attach) attach(w);
    bw_end_block(w, b);
}

/* Metadata block helpers: record 35 strings followed by the canonical AIR
 * kernel graph; wire IDs are computed from the number of strings. */
static void md_emit_air_tail(bw_t *w, uint32_t nstr)
{
    uint64_t v0[2] = { 2u, 1u };
    bw_rec(w, MDW, 2u, v0, 2u);
    uint64_t v1[2] = { 1u, 0u };
    bw_rec(w, MDW, 2u, v1, 2u);
    uint64_t arg[5] = { (uint64_t)nstr + 1u, 1u, 2u, 3u, 4u };
    bw_rec(w, MDW, 3u, arg, 5u);
    uint64_t in[1] = { (uint64_t)nstr + 3u };
    bw_rec(w, MDW, 3u, in, 1u);
    bw_rec(w, MDW, 3u, NULL, 0u);
    uint64_t entry[3] = { (uint64_t)nstr + 2u, (uint64_t)nstr + 5u,
                          (uint64_t)nstr + 4u };
    bw_rec(w, MDW, 3u, entry, 3u);
    bw_rec_chars(w, MDW, 4u, "air.kernel");
    uint64_t nr[1] = { (uint64_t)nstr + 5u };
    bw_rec(w, MDW, 10u, nr, 1u);
}
static void emit_metadata_base(bw_t *w, const char *const *strs,
                               uint32_t nstr, uint32_t split_at)
{
    blk_t b = bw_begin_block(w, 2u, 15u, MDW);
    bw_def_rec35(w, MDW);
    if (split_at == 0u || split_at >= nstr) {
        mdblob_t bl;
        blob_make(&bl, strs, nstr);
        bw_emit_rec35(w, MDW, nstr, bl.off, bl.data, bl.len);
    } else {
        mdblob_t b1, b2;
        blob_make(&b1, strs, split_at);
        bw_emit_rec35(w, MDW, split_at, b1.off, b1.data, b1.len);
        blob_make(&b2, strs + split_at, nstr - split_at);
        bw_emit_rec35(w, MDW, nstr - split_at, b2.off, b2.data, b2.len);
    }
    md_emit_air_tail(w, nstr);
    bw_end_block(w, b);
}

/* Build a complete valid module with record-35 strings and optional kind block
 * and optional attachment block callback. */
static void build_valid_module(bw_t *w, const char *const *strs, uint32_t nstr,
                               uint32_t split_at,
                               const char *const *kinds, uint32_t nkinds,
                               attach_emit_fn attach,
                               int omit_metadata, blk_t *mod_out)
{
    bw_init(w);
    bw_raw_magic(w);
    blk_t mod = bw_begin_block(w, 2u, 8u, 2u);
    uint64_t v[1] = { 2u };
    bw_rec(w, 2u, 1u, v, 1u);
    bw_rec_chars(w, 2u, 2u, "air64-apple-macosx15.0.0");
    emit_type_block(w);
    emit_function_record(w);
    emit_constants_block(w);
    if (kinds && nkinds) emit_kind_block(w, kinds, nkinds);
    if (!omit_metadata) emit_metadata_base(w, strs, nstr, split_at);
    emit_function_block_attach(w, attach);
    bw_end_block(w, mod);
    emit_strtab_block(w, "kernel");
    if (mod_out) *mod_out = mod;
}

/* Minimal module shell for metadata-only parse-negative fixtures. */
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
static const char *const kExpectedText =
    "target triple = \"air64-apple-macosx15.0.0\"\n"
    "\n"
    "define i32 @kernel(i32 %0) {\n"
    "entry:\n"
    "  ret i32 42\n"
    "}\n"
    "\n"
    "!air.kernel = !{!3}\n"
    "!0 = !{i32 0, !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"x\"}\n"
    "!1 = !{!0}\n"
    "!2 = !{}\n"
    "!3 = !{ptr @kernel, !2, !1}\n";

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
    /* Fail-closed: failed decode must not publish partial module state. */
    CHECK_EQ(mod->md_count, 0u);
    CHECK_EQ(mod->md_string_count, 0u);
    CHECK_EQ(mod->md_attachment_count, 0u);
    free(mod);
    return rc;
}

/* Dead-simple attachment record emitter. */
typedef struct {
    const uint64_t *ops;
    uint32_t nops;
    uint32_t repeat;       /* when non-zero, emit this many identical records */
} att_spec_t;
static att_spec_t g_att_spec;
static void emit_att_simple(bw_t *w)
{
    blk_t ab = bw_begin_block(w, 2u, 16u, 3u);
    const uint32_t n = g_att_spec.repeat ? g_att_spec.repeat : 1u;
    for (uint32_t i = 0; i < n; i++)
        bw_rec(w, 3u, 11u, g_att_spec.ops, g_att_spec.nops);
    bw_end_block(w, ab);
}

static void test_positive_base(void)
{
    bw_t w;
    build_valid_module(&w, kRequired4, 4u, 0u, NULL, 0u, NULL, 0, NULL);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    int rc = decode_buf(&w, 0u, &info, mod, &err);
    CHECK_EQ(rc, NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_count, 10u);
    CHECK_EQ(mod->md_string_count, 4u);
    CHECK_EQ(mod->md_string_bytes,
             (uint32_t)(strlen(kRequired4[0]) + strlen(kRequired4[1]) +
                        strlen(kRequired4[2]) + strlen(kRequired4[3])));
    CHECK_EQ(mod->md_node_count, 4u);
    CHECK_EQ(mod->md_name_binding_count, 1u);
    CHECK_EQ(mod->md_attachment_count, 0u);
    CHECK_EQ(mod->metadata[0].kind, NVMTL_AIR_SEM_MD_STRING);
    CHECK(strcmp(mod->metadata[0].string, "air.arg_type_name") == 0);
    CHECK(strcmp(mod->metadata[1].string, "uint") == 0);
    CHECK(strcmp(mod->metadata[2].string, "air.arg_name") == 0);
    CHECK(strcmp(mod->metadata[3].string, "x") == 0);
    CHECK_EQ(mod->metadata[4].kind, NVMTL_AIR_SEM_MD_VALUE);
    CHECK_EQ(mod->metadata[4].value_type_id, 2u);
    CHECK_EQ(mod->metadata[4].value_id, 1u);
    CHECK_EQ(mod->metadata[5].kind, NVMTL_AIR_SEM_MD_VALUE);
    CHECK_EQ(mod->metadata[5].value_type_id, 1u);
    CHECK_EQ(mod->metadata[5].value_id, 0u);
    CHECK_EQ(mod->metadata[6].kind, NVMTL_AIR_SEM_MD_NODE);
    CHECK_EQ(mod->metadata[6].operand_count, 5u);
    CHECK_EQ(mod->metadata[6].operands[0], 4);
    CHECK_EQ(mod->metadata[6].operands[1], 0);
    CHECK_EQ(mod->metadata[6].operands[2], 1);
    CHECK_EQ(mod->metadata[6].operands[3], 2);
    CHECK_EQ(mod->metadata[6].operands[4], 3);
    CHECK_EQ(mod->metadata[7].operand_count, 1u);
    CHECK_EQ(mod->metadata[7].operands[0], 6);
    CHECK_EQ(mod->metadata[8].operand_count, 0u);
    CHECK_EQ(mod->metadata[9].operand_count, 3u);
    CHECK_EQ(mod->metadata[9].operands[0], 5);
    CHECK_EQ(mod->metadata[9].operands[1], 8);
    CHECK_EQ(mod->metadata[9].operands[2], 7);
    CHECK_EQ(mod->air_stage, NVMTL_AIR_SEM_STAGE_KERNEL);
    CHECK_EQ(mod->air_entry_node, 9u);
    CHECK_EQ(mod->air_entry_function, 0u);
    CHECK_EQ(mod->type_count, 5u);
    CHECK_EQ(mod->value_count, 2u);
    CHECK_EQ(mod->const_count, 2u);
    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t tlen = 0;
    CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK(strcmp(text, kExpectedText) == 0);
    CHECK_EQ(tlen, strlen(kExpectedText));
    free(mod);
}

static void test_string_chars_and_sharing(void)
{
    const char *strs[8] = {
        "air.arg_type_name", "uint", "air.arg_name", "x",
        "hello world", "", "hello world", "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
    };
    bw_t w;
    build_valid_module(&w, strs, 8u, 0u, NULL, 0u, NULL, 0, NULL);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_string_count, 8u);
    CHECK(strcmp(mod->metadata[4].string, "hello world") == 0);
    CHECK(strcmp(mod->metadata[5].string, "") == 0);
    CHECK(strcmp(mod->metadata[6].string, "hello world") == 0);
    CHECK(strcmp(mod->metadata[7].string, "ABCDEFGHIJKLMNOPQRSTUVWXYZ") == 0);
    /* Duplicate strings keep sequential IDs (shared by value, not deduped). */
    CHECK_EQ(mod->metadata[4].kind, NVMTL_AIR_SEM_MD_STRING);
    CHECK_EQ(mod->metadata[6].kind, NVMTL_AIR_SEM_MD_STRING);
    CHECK_EQ(mod->md_node_count, 4u);
    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t tlen = 0;
    CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK(strcmp(text, kExpectedText) == 0);
    free(mod);

    /* Two contiguous record-35 records are accepted and append in order. */
    build_valid_module(&w, strs, 8u, 6u, NULL, 0u, NULL, 0, NULL);
    mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_string_count, 8u);
    CHECK(strcmp(mod->metadata[0].string, "air.arg_type_name") == 0);
    CHECK(strcmp(mod->metadata[5].string, "") == 0);
    CHECK(strcmp(mod->metadata[6].string, "hello world") == 0);
    CHECK(strcmp(mod->metadata[7].string, "ABCDEFGHIJKLMNOPQRSTUVWXYZ") == 0);
    CHECK_EQ(mod->md_count, 14u);
    free(mod);
}

static void test_string_budgets(void)
{
    /* Single string length 127 accepted, 128 rejected (SEMANTIC_LIMIT). */
    char longstr[129];
    memset(longstr, 'a', 127u);
    longstr[127] = 0;
    const char *strs5[5] = {
        "air.arg_type_name", "uint", "air.arg_name", "x", longstr
    };
    bw_t w;
    build_valid_module(&w, strs5, 5u, 0u, NULL, 0u, NULL, 0, NULL);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(strlen(mod->metadata[4].string), 127u);
    CHECK_EQ(mod->metadata[4].string[127], 0);
    free(mod);

    char longstr128[129];
    memset(longstr128, 'a', 128u);
    longstr128[128] = 0;
    const char *bad128[5] = {
        "air.arg_type_name", "uint", "air.arg_name", "x", longstr128
    };
    build_valid_module(&w, bad128, 5u, 0u, NULL, 0u, NULL, 0, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                15u, 35u, "string length 128");

    /* Illegal characters: NUL/control/high/DEL rejected (MALFORMED). */
    {
        mdblob_t nb;
        memset(&nb, 0, sizeof nb);
        blob_put6(&nb, 3u); /* one 3-byte string: 'a', NUL, 'b' */
        nb.off = 4u;
        nb.data[4] = 'a'; nb.data[5] = 0u; nb.data[6] = 'b';
        nb.len = 7u;
        blk_t modb;
        begin_min_module(&w, &modb);
        blk_t mb = bw_begin_block(&w, 2u, 15u, MDW);
        bw_def_rec35(&w, MDW);
        bw_emit_rec35(&w, MDW, 1u, nb.off, nb.data, nb.len);
        bw_end_block(&w, mb);
        end_min_module(&w, modb);
        expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 35u,
                    "nul char");
    }

    char ctl[8]; memcpy(ctl, "abcd", 5);
    ctl[1] = 0x1f; ctl[2] = 0;
    const char *bads[5] = {
        "air.arg_type_name", "uint", "air.arg_name", "x", ctl
    };
    build_valid_module(&w, bads, 5u, 0u, NULL, 0u, NULL, 0, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 35u, "control char");

    char hi[8]; memcpy(hi, "abcd", 5);
    hi[1] = 0x80; hi[2] = 0;
    const char *badh[5] = {
        "air.arg_type_name", "uint", "air.arg_name", "x", hi
    };
    build_valid_module(&w, badh, 5u, 0u, NULL, 0u, NULL, 0, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 35u, "high char");

    char delc[8]; memcpy(delc, "abcd", 5);
    delc[1] = 0x7f; delc[2] = 0x00;
    const char *badd[5] = {
        "air.arg_type_name", "uint", "air.arg_name", "x", delc
    };
    build_valid_module(&w, badd, 5u, 0u, NULL, 0u, NULL, 0, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 35u, "del char");

    /* Matrix marker remains refused in record 35 strings. */
    const char *mat[5] = {
        "air.arg_type_name", "uint", "air.arg_name", "x",
        "air.simdgroup_matrix_8x8"
    };
    build_valid_module(&w, mat, 5u, 0u, NULL, 0u, NULL, 0, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                15u, 35u, "matrix marker");

    /* 512 shared strings accepted; 513 rejected (per-record count). */
    char *bigbuf = (char *)calloc(1u, 513u * 2u);
    const char **big = (const char **)calloc(513u, sizeof *big);
    if (!bigbuf || !big) { g_failures++; free(bigbuf); free(big); return; }
    for (int i = 0; i < 513; i++) {
        bigbuf[i * 2] = (char)('a' + (i % 26));
        bigbuf[i * 2 + 1] = 0;
        big[i] = &bigbuf[i * 2];
    }
    big[0] = kRequired4[0]; big[1] = kRequired4[1];
    big[2] = kRequired4[2]; big[3] = kRequired4[3];
    build_valid_module(&w, big, 512u, 0u, NULL, 0u, NULL, 0, NULL);
    mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_string_count, 512u);
    CHECK_EQ(mod->md_count, 518u);
    free(mod);
    build_valid_module(&w, big, 513u, 0u, NULL, 0u, NULL, 0, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                15u, 35u, "513 strings");
    /* Total string count across two record-35 records. */
    build_valid_module(&w, big, 513u, 256u, NULL, 0u, NULL, 0, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                15u, 35u, "513 strings split");
    free(bigbuf); free(big);

    /* Exact cumulative string bytes 8192 accepted; 8193 rejected. */
    uint32_t n = 0u;
    char *sbuf = (char *)calloc(512u, 48u);
    const char **sarr = (const char **)calloc(512u, sizeof *sarr);
    if (!sbuf || !sarr) { g_failures++; free(sbuf); free(sarr); return; }
    sarr[n++] = kRequired4[0];
    sarr[n++] = kRequired4[1];
    sarr[n++] = kRequired4[2];
    sarr[n++] = kRequired4[3];
    for (uint32_t i = 0; i < 507u; i++) {
        char *p = &sbuf[i * 48u];
        memset(p, 'q', 16u); p[16] = 0;
        sarr[n++] = p;
    }
    char *p46 = &sbuf[507u * 48u];
    memset(p46, 'r', 46u); p46[46] = 0;
    sarr[n++] = p46;
    CHECK_EQ(n, 512u);
    build_valid_module(&w, sarr, 512u, 256u, NULL, 0u, NULL, 0, NULL);
    mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_string_bytes, 8192u);
    CHECK_EQ(mod->md_string_count, 512u);
    free(mod);
    memset(p46, 'r', 47u); p46[47] = 0; /* 8193 bytes */
    build_valid_module(&w, sarr, 512u, 256u, NULL, 0u, NULL, 0, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                15u, 35u, "8193 string bytes");
    free(sbuf); free(sarr);
}

static void test_blob_malformed(void)
{
    /* Minimal module with a single record-35 in metadata block. */
    const char *const strs[2] = { "abc", "defg" };
    mdblob_t bl;
    blob_make(&bl, strs, 2u);
    bw_t w;
    blk_t mod;
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *m = (nvmtl_air_sem_module_t *)calloc(1, sizeof *m);

    /* Baseline minimal parse reaches finalize (invalid named metadata), which
     * proves the record itself was accepted. */
    begin_min_module(&w, &mod);
    blk_t mb = bw_begin_block(&w, 2u, 15u, MDW);
    bw_def_rec35(&w, MDW);
    bw_emit_rec35(&w, MDW, 2u, bl.off, bl.data, bl.len);
    bw_end_block(&w, mb);
    end_min_module(&w, mod);
    CHECK_EQ(decode_buf(&w, 0u, &info, m, &err),
             NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    free(m);

    /* Unaligned data offset. */
    begin_min_module(&w, &mod);
    mb = bw_begin_block(&w, 2u, 15u, MDW);
    bw_def_rec35(&w, MDW);
    bw_emit_rec35(&w, MDW, 2u, bl.off + 1u, bl.data, bl.len);
    bw_end_block(&w, mb);
    end_min_module(&w, mod);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 35u,
                "unaligned offset");

    /* Offset beyond blob. */
    begin_min_module(&w, &mod);
    mb = bw_begin_block(&w, 2u, 15u, MDW);
    bw_def_rec35(&w, MDW);
    bw_emit_rec35(&w, MDW, 2u, bl.off + 40u, bl.data, bl.len);
    bw_end_block(&w, mb);
    end_min_module(&w, mod);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 35u,
                "offset beyond blob");

    /* Offset zero. */
    begin_min_module(&w, &mod);
    mb = bw_begin_block(&w, 2u, 15u, MDW);
    bw_def_rec35(&w, MDW);
    bw_emit_rec35(&w, MDW, 2u, 0u, bl.data, bl.len);
    bw_end_block(&w, mb);
    end_min_module(&w, mod);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 35u,
                "offset zero");

    /* Sum shorter than payload (extra trailing byte). */
    uint8_t extra[128];
    memcpy(extra, bl.data, bl.len);
    extra[bl.len] = 'Z';
    begin_min_module(&w, &mod);
    mb = bw_begin_block(&w, 2u, 15u, MDW);
    bw_def_rec35(&w, MDW);
    bw_emit_rec35(&w, MDW, 2u, bl.off, extra, bl.len + 1u);
    bw_end_block(&w, mb);
    end_min_module(&w, mod);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 35u,
                "trailing blob byte");

    /* Sum larger than payload (truncate one string byte). */
    begin_min_module(&w, &mod);
    mb = bw_begin_block(&w, 2u, 15u, MDW);
    bw_def_rec35(&w, MDW);
    bw_emit_rec35(&w, MDW, 2u, bl.off, bl.data, bl.len - 1u);
    bw_end_block(&w, mb);
    end_min_module(&w, mod);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 35u,
                "short blob strings");

    /* Non-zero padding bit between VBR6 header and aligned offset. */
    memcpy(extra, bl.data, bl.len);
    extra[bl.off - 1u] = 0x01u; /* required4-like 2-string header: pad byte */
    begin_min_module(&w, &mod);
    mb = bw_begin_block(&w, 2u, 15u, MDW);
    bw_def_rec35(&w, MDW);
    bw_emit_rec35(&w, MDW, 2u, bl.off, extra, bl.len);
    bw_end_block(&w, mb);
    end_min_module(&w, mod);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 35u,
                "nonzero padding");

    /* Count zero. */
    begin_min_module(&w, &mod);
    mb = bw_begin_block(&w, 2u, 15u, MDW);
    bw_def_rec35(&w, MDW);
    bw_emit_rec35(&w, MDW, 0u, bl.off, bl.data, bl.len);
    bw_end_block(&w, mb);
    end_min_module(&w, mod);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 35u,
                "count zero");

    /* Zero-length blob. */
    begin_min_module(&w, &mod);
    mb = bw_begin_block(&w, 2u, 15u, MDW);
    bw_def_rec35(&w, MDW);
    bw_emit_rec35(&w, MDW, 1u, 4u, extra, 0u);
    bw_end_block(&w, mb);
    end_min_module(&w, mod);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 35u,
                "empty blob");

    /* Header VBR6 runs past declared data offset. */
    const char *const longs[4] = { "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
        "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
        "cccccccccccccccccccccccccccccccc",
        "dddddddddddddddddddddddddddddddd" };
    mdblob_t lb;
    blob_make(&lb, longs, 4u);
    begin_min_module(&w, &mod);
    mb = bw_begin_block(&w, 2u, 15u, MDW);
    bw_def_rec35(&w, MDW);
    bw_emit_rec35(&w, MDW, 4u, 4u, lb.data, lb.len); /* header needs 6 bytes */
    bw_end_block(&w, mb);
    end_min_module(&w, mod);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 35u,
                "header truncated by offset");

    /* Non-minimal aligned offset (extra whole padding quad). */
    begin_min_module(&w, &mod);
    mb = bw_begin_block(&w, 2u, 15u, MDW);
    bw_def_rec35(&w, MDW);
    bw_emit_rec35(&w, MDW, 2u, bl.off + 4u, bl.data, bl.len);
    bw_end_block(&w, mb);
    end_min_module(&w, mod);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 35u,
                "header extra padding quad");

    /* VBR6 length overflow: 13 continuation chunks. */
    uint8_t ovf[64];
    memset(ovf, 0, sizeof ovf);
    for (unsigned i = 0; i < 13u; i++) {
        const size_t p = i * 6u;
        ovf[p >> 3] |= (uint8_t)(1u << (p & 7u)); /* continuation bit */
        /* payload bits 0 */
        ovf[(p + 5u) >> 3] |= (uint8_t)(1u << ((p + 5u) & 7u));
    }
    begin_min_module(&w, &mod);
    mb = bw_begin_block(&w, 2u, 15u, MDW);
    bw_def_rec35(&w, MDW);
    bw_emit_rec35(&w, MDW, 1u, 16u, ovf, 16u);
    bw_end_block(&w, mb);
    end_min_module(&w, mod);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 35u,
                "vbr6 overflow");

    /* Inline/no-payload record 35 remains UNSUPPORTED_SEMANTIC (pinned old). */
    begin_min_module(&w, &mod);
    mb = bw_begin_block(&w, 2u, 15u, MDW);
    uint64_t z35[2] = { 1u, 2u };
    bw_rec(&w, MDW, 35u, z35, 2u);
    bw_end_block(&w, mb);
    end_min_module(&w, mod);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                15u, 35u, "inline record 35");

    /* Per-record blob > 8192 bytes (64 x 127-byte strings = 8224). */
    char *many = (char *)calloc(1u, 130u * 64u);
    const char **ms = (const char **)calloc(64u, sizeof *ms);
    if (!many || !ms) { g_failures++; free(many); free(ms); return; }
    for (uint32_t i = 0; i < 64u; i++) {
        char *p = &many[i * 130u];
        memset(p, 'z', 127u); p[127] = 0;
        ms[i] = p;
    }
    mdblob_t mb64;
    blob_make(&mb64, ms, 64u);
    CHECK(mb64.len > 8192u);
    begin_min_module(&w, &mod);
    mb = bw_begin_block(&w, 2u, 15u, MDW);
    bw_def_rec35(&w, MDW);
    bw_emit_rec35(&w, MDW, 64u, mb64.off, mb64.data, mb64.len);
    bw_end_block(&w, mb);
    end_min_module(&w, mod);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 15u, 35u,
                "blob over budget");
    free(many); free(ms);
}

static void test_truncation(void)
{
    bw_t w;
    build_valid_module(&w, kRequired4, 4u, 0u, NULL, 0u, NULL, 0, NULL);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    const size_t full = w.bit / 8u;
    /* Cut inside the metadata block / record-35 blob region. */
    size_t cuts[5] = { full / 2u, full - 40u, full - 16u, full - 4u, full - 1u };
    for (int i = 0; i < 5; i++) {
        memset(mod, 0, sizeof *mod);
        const int rc = nvmtl_air_decode_semantic_ex(w.buf, cuts[i], 0u,
                                                    &info, mod, &err);
        CHECK(rc != NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod->md_count, 0u);
        CHECK_EQ(mod->md_string_count, 0u);
    }
    free(mod);
}

/* Extra node emitters appended after the canonical AIR named metadata. */
static int g_extra_nodes;
static uint64_t g_extra_ops[17];
static uint32_t g_extra_nops;
static int g_extra_selfloop;
static int g_extra_cycle;
static int g_extra_badref;
static void emit_extra_nodes(bw_t *w, uint32_t nstr, int mode)
{
    if (mode == 1) {
        /* one node with configurable operands */
        bw_rec(w, MDW, 3u, g_extra_ops, g_extra_nops);
    } else if (mode == 2) {
        /* self-loop: node at index nstr+6 (edges after base entry) */
        uint64_t self = (uint64_t)(nstr + 6u) + 1u;
        bw_rec(w, MDW, 3u, &self, 1u);
    } else if (mode == 3) {
        /* two-node cycle: A -> B -> A */
        uint64_t a_idx = (uint64_t)nstr + 6u;
        uint64_t b_idx = a_idx + 1u;
        uint64_t a[1] = { b_idx + 1u };
        uint64_t b[1] = { a_idx + 1u };
        bw_rec(w, MDW, 3u, a, 1u);
        bw_rec(w, MDW, 3u, b, 1u);
    } else if (mode == 4) {
        /* invalid reference beyond final metadata count */
        uint64_t bad = 999u;
        bw_rec(w, MDW, 3u, &bad, 1u);
    } else if (mode == 5) {
        /* unreachable shared node referenced twice with cross kinds */
        uint64_t string1 = 1u;
        uint64_t value0 = (uint64_t)nstr + 1u;
        uint64_t node_hi = (uint64_t)nstr + 8u; /* 1-based ID of idx nstr+7 */
        uint64_t ops[4] = { string1, string1, value0, node_hi };
        bw_rec(w, MDW, 3u, ops, 4u);
        uint64_t ref[2] = { (uint64_t)nstr + 7u, 1u };
        bw_rec(w, MDW, 3u, ref, 2u);
    }
}
static void test_references_and_graph(void)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    bw_t w;
    /* 17-operand node exceeds the preserved NVMTL_AIR_SEM_MAX_MD_OPERANDS=16. */
    uint64_t ops17[17];
    for (int i = 0; i < 17; i++) ops17[i] = 1u; /* string ID 1 */
    {
        bw_init(&w);
        bw_raw_magic(&w);
        blk_t modb = bw_begin_block(&w, 2u, 8u, 2u);
        uint64_t ver[1] = { 2u };
        bw_rec(&w, 2u, 1u, ver, 1u);
        bw_rec_chars(&w, 2u, 2u, "air64-apple-macosx15.0.0");
        emit_type_block(&w);
        emit_function_record(&w);
        emit_constants_block(&w);
        blk_t mb = bw_begin_block(&w, 2u, 15u, MDW);
        bw_def_rec35(&w, MDW);
        mdblob_t bl;
        blob_make(&bl, kRequired4, 4u);
        bw_emit_rec35(&w, MDW, 4u, bl.off, bl.data, bl.len);
        md_emit_air_tail(&w, 4u);
        bw_rec(&w, MDW, 3u, ops17, 17u);
        bw_end_block(&w, mb);
        emit_function_block(&w);
        bw_end_block(&w, modb);
        emit_strtab_block(&w, "kernel");
        expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 15u, 3u,
                    "17-operand node");
    }
    {
        /* Node operand above the signed metadata-index range -> INVALID_REFERENCE. */
        g_extra_nops = 1u;
        g_extra_ops[0] = (uint64_t)INT32_MAX + 2u;
        bw_init(&w);
        bw_raw_magic(&w);
        blk_t modb3 = bw_begin_block(&w, 2u, 8u, 2u);
        uint64_t ver3[1] = { 2u };
        bw_rec(&w, 2u, 1u, ver3, 1u);
        bw_rec_chars(&w, 2u, 2u, "air64-apple-macosx15.0.0");
        emit_type_block(&w);
        emit_function_record(&w);
        emit_constants_block(&w);
        blk_t mb3 = bw_begin_block(&w, 2u, 15u, MDW);
        bw_def_rec35(&w, MDW);
        mdblob_t bl3;
        blob_make(&bl3, kRequired4, 4u);
        bw_emit_rec35(&w, MDW, 4u, bl3.off, bl3.data, bl3.len);
        md_emit_air_tail(&w, 4u);
        emit_extra_nodes(&w, 4u, 1);
        bw_end_block(&w, mb3);
        emit_function_block(&w);
        bw_end_block(&w, modb3);
        emit_strtab_block(&w, "kernel");
        expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 3u,
                    "huge node operand");
    }
    (void)g_extra_nops; (void)g_extra_ops; (void)g_extra_nodes;
    (void)g_extra_selfloop; (void)g_extra_cycle; (void)g_extra_badref;

    /* Helper to build with appended metadata records. */
    #define BUILD_EXTRA(mode) do { \
        bw_init(&w); \
        bw_raw_magic(&w); \
        blk_t modb2 = bw_begin_block(&w, 2u, 8u, 2u); \
        uint64_t ver2[1] = { 2u }; \
        bw_rec(&w, 2u, 1u, ver2, 1u); \
        bw_rec_chars(&w, 2u, 2u, "air64-apple-macosx15.0.0"); \
        emit_type_block(&w); \
        emit_function_record(&w); \
        emit_constants_block(&w); \
        blk_t mb2 = bw_begin_block(&w, 2u, 15u, MDW); \
        bw_def_rec35(&w, MDW); \
        mdblob_t bl2; \
        blob_make(&bl2, kRequired4, 4u); \
        bw_emit_rec35(&w, MDW, 4u, bl2.off, bl2.data, bl2.len); \
        md_emit_air_tail(&w, 4u); \
        emit_extra_nodes(&w, 4u, (mode)); \
        bw_end_block(&w, mb2); \
        emit_function_block(&w); \
        bw_end_block(&w, modb2); \
        emit_strtab_block(&w, "kernel"); \
    } while (0)

    /* Cross-kind shared references, forward node reference, self-loop/cycle. */
    BUILD_EXTRA(5);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_count, 12u);
    CHECK_EQ(mod->md_node_count, 6u);
    CHECK_EQ(mod->metadata[10].kind, NVMTL_AIR_SEM_MD_NODE);
    CHECK_EQ(mod->metadata[10].operand_count, 4u);
    CHECK_EQ(mod->metadata[10].operands[0], 0);  /* string ID 1 */
    CHECK_EQ(mod->metadata[10].operands[1], 0);  /* reused shared string */
    CHECK_EQ(mod->metadata[10].operands[2], 4);  /* value ID 5 -> idx 4 */
    CHECK_EQ(mod->metadata[10].operands[3], 11); /* forward node index 11 */
    CHECK_EQ(mod->metadata[11].kind, NVMTL_AIR_SEM_MD_NODE);
    CHECK_EQ(mod->metadata[11].operands[0], 10); /* node 10 */
    CHECK_EQ(mod->metadata[11].operands[1], 0);
    free(mod);

    mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    BUILD_EXTRA(2); /* self-loop */
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_count, 11u);
    CHECK_EQ(mod->metadata[10].operands[0], 10);
    free(mod);

    mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    BUILD_EXTRA(3); /* two-node cycle with forward reference */
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_count, 12u);
    CHECK_EQ(mod->metadata[10].operands[0], 11);
    CHECK_EQ(mod->metadata[11].operands[0], 10);
    free(mod);

    mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    BUILD_EXTRA(4); /* invalid forward reference closed at finalize */
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 3u,
                "bad forward node ref");
    free(mod);

    /* Cross-kind node operand limit 16 accepted (all reference string ID 1). */
    mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    {
        uint64_t ok16[16];
        for (int i = 0; i < 16; i++) ok16[i] = 1u;
        g_extra_nops = 16u;
        memcpy(g_extra_ops, ok16, sizeof ok16);
        BUILD_EXTRA(1);
        CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(mod->metadata[10].operand_count, 16u);
        CHECK_EQ(mod->metadata[10].operands[0], 0);
        CHECK_EQ(mod->metadata[10].operands[15], 0);
    }
    free(mod);
    #undef BUILD_EXTRA
}

static void test_record_order_and_unknown(void)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    bw_t w;
    blk_t modb;
    blk_t mb;

    /* Record 35 after a non-string metadata record -> MALFORMED. */
    begin_min_module(&w, &modb);
    mb = bw_begin_block(&w, 2u, 15u, MDW);
    bw_rec_chars(&w, MDW, 1u, "x");
    bw_def_rec35(&w, MDW);
    mdblob_t bl;
    blob_make(&bl, kRequired4, 4u);
    bw_emit_rec35(&w, MDW, 4u, bl.off, bl.data, bl.len);
    bw_end_block(&w, mb);
    end_min_module(&w, modb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 35u,
                "record35 after string");

    /* Unknown measured metadata-index records 38/39 after record 35. */
    const uint32_t unknown_codes[3] = { 38u, 39u, 11u };
    for (int i = 0; i < 3; i++) {
        begin_min_module(&w, &modb);
        mb = bw_begin_block(&w, 2u, 15u, MDW);
        bw_def_rec35(&w, MDW);
        bw_emit_rec35(&w, MDW, 4u, bl.off, bl.data, bl.len);
        uint64_t z[2] = { 0u, 0u };
        bw_rec(&w, MDW, unknown_codes[i], z, 2u);
        bw_end_block(&w, mb);
        end_min_module(&w, modb);
        expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                    15u, unknown_codes[i], "unknown metadata code");
    }
    /* Unknown record code > 49 -> UNSUPPORTED_RECORD. */
    begin_min_module(&w, &modb);
    mb = bw_begin_block(&w, 2u, 15u, MDW);
    bw_def_rec35(&w, MDW);
    bw_emit_rec35(&w, MDW, 4u, bl.off, bl.data, bl.len);
    uint64_t z1[1] = { 0u };
    bw_rec(&w, MDW, 99u, z1, 1u);
    bw_end_block(&w, mb);
    end_min_module(&w, modb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, 15u, 99u,
                "unknown record 99");

    /* Nested sub-block inside metadata block stays UNSUPPORTED_BLOCK. */
    begin_min_module(&w, &modb);
    mb = bw_begin_block(&w, 2u, 15u, MDW);
    bw_def_rec35(&w, MDW);
    bw_emit_rec35(&w, MDW, 4u, bl.off, bl.data, bl.len);
    blk_t nested = bw_begin_block(&w, MDW, 17u, 2u);
    bw_end_block(&w, nested);
    bw_end_block(&w, mb);
    end_min_module(&w, modb);
    nvmtl_air_sem_module_t dummy;
    int rc = decode_buf(&w, 0u, &info, &dummy, &err);
    CHECK_EQ(rc, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK);
    CHECK_EQ(err.block_id, 17u);

    /* Metadata block nested inside FUNCTION stays UNSUPPORTED_BLOCK. */
    {
        bw_init(&w);
        bw_raw_magic(&w);
        modb = bw_begin_block(&w, 2u, 8u, 2u);
        uint64_t ver[1] = { 2u };
        bw_rec(&w, 2u, 1u, ver, 1u);
        bw_rec_chars(&w, 2u, 2u, "air64-apple-macosx15.0.0");
        emit_type_block(&w);
        emit_function_record(&w);
        emit_constants_block(&w);
        blk_t fb = bw_begin_block(&w, 2u, 12u, 2u);
        uint64_t nb = 1u;
        bw_rec(&w, 2u, 1u, &nb, 1u);
        mb = bw_begin_block(&w, 2u, 15u, MDW);
        bw_end_block(&w, mb);
        bw_end_block(&w, fb);
        bw_end_block(&w, modb);
        emit_strtab_block(&w, "kernel");
        rc = decode_buf(&w, 0u, &info, mod, &err);
        /* Converged Item 479/498 allows function-local METADATA_BLOCK (id 15)
         * only when it starts with METADATA_STRINGS; an empty block 15 inside
         * FUNCTION still fails closed with MALFORMED. */
        CHECK_EQ(rc, NVMTL_AIR_DECODE_ERR_MALFORMED);
        CHECK_EQ(err.block_id, 15u);
    }
    free(mod);
}

static void test_node_and_total_budgets(void)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    bw_t w;

    /* 512 nodes accepted; 513 rejected by the node budget. */
    for (int over = 0; over <= 1; over++) {
        const uint32_t extra = over ? 509u : 508u;
        bw_init(&w);
        bw_raw_magic(&w);
        blk_t modb = bw_begin_block(&w, 2u, 8u, 2u);
        uint64_t ver[1] = { 2u };
        bw_rec(&w, 2u, 1u, ver, 1u);
        bw_rec_chars(&w, 2u, 2u, "air64-apple-macosx15.0.0");
        emit_type_block(&w);
        emit_function_record(&w);
        emit_constants_block(&w);
        blk_t mb = bw_begin_block(&w, 2u, 15u, MDW);
        bw_def_rec35(&w, MDW);
        mdblob_t bl;
        blob_make(&bl, kRequired4, 4u);
        bw_emit_rec35(&w, MDW, 4u, bl.off, bl.data, bl.len);
        md_emit_air_tail(&w, 4u);
        for (uint32_t i = 0; i < extra; i++) bw_rec(&w, MDW, 3u, NULL, 0u);
        bw_end_block(&w, mb);
        emit_function_block(&w);
        bw_end_block(&w, modb);
        emit_strtab_block(&w, "kernel");
        if (!over) {
            CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
            CHECK_EQ(mod->md_node_count, 512u);
            CHECK_EQ(mod->md_count, 518u);
        } else {
            expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 15u, 3u,
                        "513 nodes");
        }
    }

    /* 1024 total metadata entries accepted; 1025 rejected (512 strings + 2
     * values + 510 nodes = 1024). */
    for (int over = 0; over <= 1; over++) {
        const uint32_t extras = over ? 507u : 506u;
        uint32_t nstr = 512u;
        char *sbuf = (char *)calloc(512u, 2u);
        const char **sarr = (const char **)calloc(512u, sizeof *sarr);
        if (!sbuf || !sarr) { g_failures++; free(sbuf); free(sarr); break; }
        sarr[0] = kRequired4[0]; sarr[1] = kRequired4[1];
        sarr[2] = kRequired4[2]; sarr[3] = kRequired4[3];
        for (uint32_t i = 4u; i < 512u; i++) {
            sbuf[i * 2u] = (char)('a' + (i % 26u));
            sbuf[i * 2u + 1u] = 0;
            sarr[i] = &sbuf[i * 2u];
        }
        bw_init(&w);
        bw_raw_magic(&w);
        blk_t modb = bw_begin_block(&w, 2u, 8u, 2u);
        uint64_t ver[1] = { 2u };
        bw_rec(&w, 2u, 1u, ver, 1u);
        bw_rec_chars(&w, 2u, 2u, "air64-apple-macosx15.0.0");
        emit_type_block(&w);
        emit_function_record(&w);
        emit_constants_block(&w);
        blk_t mb = bw_begin_block(&w, 2u, 15u, MDW);
        bw_def_rec35(&w, MDW);
        mdblob_t bl;
        blob_make(&bl, sarr, nstr);
        bw_emit_rec35(&w, MDW, nstr, bl.off, bl.data, bl.len);
        md_emit_air_tail(&w, nstr);
        for (uint32_t i = 0; i < extras; i++) bw_rec(&w, MDW, 3u, NULL, 0u);
        bw_end_block(&w, mb);
        emit_function_block(&w);
        bw_end_block(&w, modb);
        emit_strtab_block(&w, "kernel");
        if (!over) {
            CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
            CHECK_EQ(mod->md_count, 1024u);
            CHECK_EQ(mod->md_node_count, 510u);
            CHECK_EQ(mod->md_string_count, 512u);
        } else {
            expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 15u, 3u,
                        "1025 metadata entries");
        }
        free(sbuf); free(sarr);
    }
    free(mod);
}

static void test_attachments(void)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    const char *const kinds[3] = { "dbg", "tbaa", "air" };
    bw_t w;

    /* Positive: opaque value id, cross-kind targets (string + node), reuse. */
    g_att_spec.repeat = 0;
    uint64_t ops1[7] = { 3u, 0u, 1u, 1u, 10u, 2u, 7u };
    g_att_spec.ops = ops1; g_att_spec.nops = 7u;
    build_valid_module(&w, kRequired4, 4u, 0u, kinds, 3u,
                       emit_att_simple, 0, NULL);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_attachment_count, 3u);
    CHECK_EQ(mod->md_attachments[0].value_id, 3u);
    CHECK_EQ(mod->md_attachments[0].kind_id, 0u);
    CHECK_EQ(mod->md_attachments[0].metadata_id, 1u);
    CHECK_EQ(mod->md_attachments[0].metadata_index, 0u);
    CHECK_EQ(mod->md_attachments[1].kind_id, 1u);
    CHECK_EQ(mod->md_attachments[1].metadata_id, 10u);
    CHECK_EQ(mod->md_attachments[1].metadata_index, 9u);
    CHECK_EQ(mod->md_attachments[2].kind_id, 2u);
    CHECK_EQ(mod->md_attachments[2].metadata_id, 7u);
    CHECK_EQ(mod->md_attachments[2].metadata_index, 6u);
    CHECK_EQ(mod->type_count, 5u);
    CHECK_EQ(mod->value_count, 2u);
    CHECK_EQ(mod->const_count, 2u);
    CHECK_EQ(mod->md_string_count, 4u);
    /* Value id 0 and budget boundary 16384 accepted. */
    uint64_t ops_zero[3] = { 0u, 0u, 1u };
    g_att_spec.ops = ops_zero; g_att_spec.nops = 3u;
    build_valid_module(&w, kRequired4, 4u, 0u, kinds, 3u,
                       emit_att_simple, 0, NULL);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_attachment_count, 1u);
    uint64_t ops_max[3] = { NVMTL_AIR_SEM_MAX_MD_ATTACH_VALUE, 0u, 1u };
    g_att_spec.ops = ops_max; g_att_spec.nops = 3u;
    build_valid_module(&w, kRequired4, 4u, 0u, kinds, 3u,
                       emit_att_simple, 0, NULL);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_attachments[0].value_id,
             NVMTL_AIR_SEM_MAX_MD_ATTACH_VALUE);

    /* Negative: value id over budget, unknown kind, bad md ids, shapes. */
    uint64_t ops_vover[3] = { NVMTL_AIR_SEM_MAX_MD_ATTACH_VALUE + 1u, 0u, 1u };
    g_att_spec.ops = ops_vover; g_att_spec.nops = 3u;
    build_valid_module(&w, kRequired4, 4u, 0u, kinds, 3u,
                       emit_att_simple, 0, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 16u, 11u,
                "attachment value over budget");

    uint64_t ops_kbad[3] = { 1u, 3u, 1u }; /* kind id 3 not defined */
    g_att_spec.ops = ops_kbad; g_att_spec.nops = 3u;
    build_valid_module(&w, kRequired4, 4u, 0u, kinds, 3u,
                       emit_att_simple, 0, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 16u, 11u,
                "attachment unknown kind");

    uint64_t ops_nomd[3] = { 1u, 0u, 1u };
    g_att_spec.ops = ops_nomd; g_att_spec.nops = 3u;
    build_valid_module(&w, kRequired4, 4u, 0u, NULL, 0u,
                       emit_att_simple, 0, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 16u, 11u,
                "attachment without kind table");

    uint64_t ops_md0[3] = { 1u, 0u, 0u };
    g_att_spec.ops = ops_md0; g_att_spec.nops = 3u;
    build_valid_module(&w, kRequired4, 4u, 0u, kinds, 3u,
                       emit_att_simple, 0, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 16u, 11u,
                "attachment null metadata id");

    uint64_t ops_md_big[3] = { 1u, 0u, NVMTL_AIR_SEM_MAX_METADATA + 1u };
    g_att_spec.ops = ops_md_big; g_att_spec.nops = 3u;
    build_valid_module(&w, kRequired4, 4u, 0u, kinds, 3u,
                       emit_att_simple, 0, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 16u, 11u,
                "attachment metadata id over max");

    /* Forward-closure failure: metadata id 11 beyond final md_count 10. */
    uint64_t ops_md_fwd[3] = { 1u, 0u, 11u };
    g_att_spec.ops = ops_md_fwd; g_att_spec.nops = 3u;
    build_valid_module(&w, kRequired4, 4u, 0u, kinds, 3u,
                       emit_att_simple, 0, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 16u, 11u,
                "attachment metadata forward-closure");

    uint64_t ops_even[2] = { 1u, 0u };
    g_att_spec.ops = ops_even; g_att_spec.nops = 2u;
    build_valid_module(&w, kRequired4, 4u, 0u, kinds, 3u,
                       emit_att_simple, 0, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 16u, 11u,
                "attachment even operands");

    uint64_t ops_one[1] = { 1u };
    g_att_spec.ops = ops_one; g_att_spec.nops = 1u;
    build_valid_module(&w, kRequired4, 4u, 0u, kinds, 3u,
                       emit_att_simple, 0, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 16u, 11u,
                "attachment one operand");

    uint64_t ops_vhuge[3] = { (uint64_t)UINT32_MAX + 1u, 0u, 1u };
    g_att_spec.ops = ops_vhuge; g_att_spec.nops = 3u;
    build_valid_module(&w, kRequired4, 4u, 0u, kinds, 3u,
                       emit_att_simple, 0, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 16u, 11u,
                "attachment value over uint32");

    uint64_t ops_17[17];
    memset(ops_17, 0, sizeof ops_17);
    ops_17[0] = 1u; ops_17[1] = 0u; ops_17[2] = 1u;
    for (int i = 3; i < 17; i++) ops_17[i] = 1u;
    g_att_spec.ops = ops_17; g_att_spec.nops = 17u;
    build_valid_module(&w, kRequired4, 4u, 0u, kinds, 3u,
                       emit_att_simple, 0, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 16u, 11u,
                "attachment operand budget");

    /* Attachment budget: 2048 pairs accepted, 2049 rejected. */
    for (int over = 0; over <= 1; over++) {
        const uint32_t total_pairs = over ? 2049u : 2048u;
        bw_init(&w);
        bw_raw_magic(&w);
        blk_t modb = bw_begin_block(&w, 2u, 8u, 2u);
        uint64_t ver[1] = { 2u };
        bw_rec(&w, 2u, 1u, ver, 1u);
        bw_rec_chars(&w, 2u, 2u, "air64-apple-macosx15.0.0");
        emit_type_block(&w);
        emit_function_record(&w);
        emit_constants_block(&w);
        emit_kind_block(&w, kinds, 1u);
        emit_metadata_base(&w, kRequired4, 4u, 0u);
        blk_t fb = bw_begin_block(&w, 2u, 12u, 2u);
        uint64_t nb = 1u;
        bw_rec(&w, 2u, 1u, &nb, 1u);
        blk_t cb = bw_begin_block(&w, 2u, 11u, 2u);
        uint64_t ty = 2u;
        bw_rec(&w, 2u, 1u, &ty, 1u);
        uint64_t val = 84u;
        bw_rec(&w, 2u, 4u, &val, 1u);
        bw_end_block(&w, cb);
        uint64_t ret[1] = { 1u };
        bw_rec(&w, 2u, 10u, ret, 1u);
        blk_t ab = bw_begin_block(&w, 2u, 16u, 3u);
        uint32_t left = total_pairs;
        uint32_t value = 0u;
        while (left) {
            const uint32_t p = left > 7u ? 7u : left;
            uint64_t ops[15];
            ops[0] = value++;
            for (uint32_t i = 0; i < p; i++) {
                ops[1u + 2u * i] = 0u; /* kind 0 */
                ops[2u + 2u * i] = 1u; /* string ID 1 */
            }
            bw_rec(&w, 3u, 11u, ops, 1u + 2u * p);
            left -= p;
        }
        bw_end_block(&w, ab);
        bw_end_block(&w, fb);
        bw_end_block(&w, modb);
        emit_strtab_block(&w, "kernel");
        if (!over) {
            CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
            CHECK_EQ(mod->md_attachment_count, 2048u);
            CHECK_EQ(mod->md_attachments[2047].value_id, 292u);
        } else {
            expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 16u, 11u,
                        "2049 attachments");
        }
    }

    /* Empty / misplaced / duplicate attachment blocks. */
    {
        bw_init(&w);
        bw_raw_magic(&w);
        blk_t modb = bw_begin_block(&w, 2u, 8u, 2u);
        uint64_t ver[1] = { 2u };
        bw_rec(&w, 2u, 1u, ver, 1u);
        bw_rec_chars(&w, 2u, 2u, "air64-apple-macosx15.0.0");
        emit_type_block(&w);
        emit_function_record(&w);
        emit_constants_block(&w);
        emit_kind_block(&w, kinds, 1u);
        emit_metadata_base(&w, kRequired4, 4u, 0u);
        blk_t fb = bw_begin_block(&w, 2u, 12u, 2u);
        uint64_t nb = 1u;
        bw_rec(&w, 2u, 1u, &nb, 1u);
        blk_t cb = bw_begin_block(&w, 2u, 11u, 2u);
        uint64_t ty = 2u;
        bw_rec(&w, 2u, 1u, &ty, 1u);
        uint64_t val = 84u;
        bw_rec(&w, 2u, 4u, &val, 1u);
        bw_end_block(&w, cb);
        uint64_t ret[1] = { 1u };
        bw_rec(&w, 2u, 10u, ret, 1u);
        blk_t ab = bw_begin_block(&w, 2u, 16u, 3u); /* empty */
        bw_end_block(&w, ab);
        bw_end_block(&w, fb);
        bw_end_block(&w, modb);
        emit_strtab_block(&w, "kernel");
        expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 16u,
                    UINT32_MAX, "empty attachment block");
    }
    free(mod);
}

static void emit_two_attach_blocks(bw_t *w)
{
    blk_t a = bw_begin_block(w, 2u, 16u, 3u);
    uint64_t one[3] = { 1u, 0u, 1u };
    bw_rec(w, 3u, 11u, one, 3u);
    bw_end_block(w, a);
    blk_t b = bw_begin_block(w, 2u, 16u, 3u);
    bw_rec(w, 3u, 11u, one, 3u);
    bw_end_block(w, b);
}

/* Re-run the duplicate/misplaced attachment cases cleanly. */
static void test_attachment_blocks_edges(void)
{
    const char *const kinds[2] = { "dbg", "tbaa" };
    bw_t w;
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    build_valid_module(&w, kRequired4, 4u, 0u, kinds, 2u,
                       emit_two_attach_blocks, 0, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 16u,
                UINT32_MAX, "duplicate attachment block");
    /* Block 16 at module level. */
    {
        bw_init(&w);
        bw_raw_magic(&w);
        blk_t modb = bw_begin_block(&w, 2u, 8u, 2u);
        uint64_t ver[1] = { 2u };
        bw_rec(&w, 2u, 1u, ver, 1u);
        bw_rec_chars(&w, 2u, 2u, "air64-apple-macosx15.0.0");
        emit_type_block(&w);
        emit_function_record(&w);
        emit_constants_block(&w);
        blk_t ab = bw_begin_block(&w, 2u, 16u, 3u);
        uint64_t one[3] = { 1u, 0u, 1u };
        bw_rec(&w, 3u, 11u, one, 3u);
        bw_end_block(&w, ab);
        bw_end_block(&w, modb);
        emit_strtab_block(&w, "kernel");
        int rc = decode_buf(&w, 0u, &info, mod, &err);
        CHECK_EQ(rc, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK);
        CHECK_EQ(err.block_id, 16u);
    }
    free(mod);
}

static void emit_bad_attach_code(bw_t *w)
{
    blk_t a = bw_begin_block(w, 2u, 16u, 3u);
    uint64_t one[1] = { 0u };
    bw_rec(w, 3u, 12u, one, 1u);
    bw_end_block(w, a);
}

static void test_attachment_unknown_code(void)
{
    const char *const kinds[1] = { "dbg" };
    bw_t w;
    build_valid_module(&w, kRequired4, 4u, 0u, kinds, 1u,
                       emit_bad_attach_code, 0, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, 16u, 12u,
                "attachment unknown record");
}

/* Metadata-value unsupported AIR value stays fail-closed (never IR). */
static void test_metadata_value_unsupported_air(void)
{
    bw_t w;
    blk_t modb;
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);

    /* METADATA_VALUE referencing an unknown value id 99 -> INVALID_REFERENCE. */
    begin_min_module(&w, &modb);
    blk_t mb = bw_begin_block(&w, 2u, 15u, MDW);
    bw_def_rec35(&w, MDW);
    mdblob_t bl;
    blob_make(&bl, kRequired4, 4u);
    bw_emit_rec35(&w, MDW, 4u, bl.off, bl.data, bl.len);
    uint64_t badv[2] = { 2u, 99u };
    bw_rec(&w, MDW, 2u, badv, 2u);
    bw_end_block(&w, mb);
    end_min_module(&w, modb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 2u,
                "metadata value bad value id");

    /* METADATA_VALUE referencing an unknown type id 99 -> INVALID_REFERENCE. */
    begin_min_module(&w, &modb);
    mb = bw_begin_block(&w, 2u, 15u, MDW);
    bw_def_rec35(&w, MDW);
    bw_emit_rec35(&w, MDW, 4u, bl.off, bl.data, bl.len);
    uint64_t badt[2] = { 99u, 1u };
    bw_rec(&w, MDW, 2u, badt, 2u);
    bw_end_block(&w, mb);
    end_min_module(&w, modb);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 2u,
                "metadata value bad type id");

    /* Record-35 strings do not become IR values/types/constants. */
    bw_t w2;
    build_valid_module(&w2, kRequired4, 4u, 0u, NULL, 0u, NULL, 0, NULL);
    CHECK_EQ(decode_buf(&w2, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->type_count, 5u);
    CHECK_EQ(mod->value_count, 2u);
    CHECK_EQ(mod->const_count, 2u);
    CHECK_EQ(mod->global_count, 0u);
    CHECK_EQ(mod->md_string_count, 4u);
    free(mod);
}

int main(void)
{
    test_positive_base();
    test_string_chars_and_sharing();
    test_string_budgets();
    test_blob_malformed();
    test_truncation();
    test_references_and_graph();
    test_record_order_and_unknown();
    test_node_and_total_budgets();
    test_attachments();
    test_attachment_blocks_edges();
    test_attachment_unknown_code();
    test_metadata_value_unsupported_air();
    if (g_failures) {
        fprintf(stderr, "test_item363_air_metadata_strings: %d failures / %d checks\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_item363_air_metadata_strings: OK (%d checks)\n", g_checks);
    return 0;
}
