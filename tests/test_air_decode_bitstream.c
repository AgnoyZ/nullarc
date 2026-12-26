/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * tests/test_air_decode_bitstream.c - Item 303 CPU-only original-code boundary
 * tests for nvmtl_air_decode container/wrapper and record traversal.
 *
 * All bitstream fixtures are hand-authored in this file with an independent
 * bit writer. They cover raw/wrapper containers, BLOCKINFO structural records,
 * every abbreviation operand encoding, malformed/truncated/oversize input,
 * block-length errors, limits, and structured fail-closed rejection of
 * unsupported semantic records. They do not claim AIR semantic decoding.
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

typedef struct {
    uint8_t buf[65536];
    size_t  bit;
} bw_t;

typedef struct {
    size_t   len_pos;
    size_t   body_start;
    unsigned width;
} blk_t;

static void bw_init(bw_t *w)
{
    memset(w, 0, sizeof *w);
}

static void bw_put(bw_t *w, uint64_t v, unsigned n)
{
    if (w->bit + n > sizeof(w->buf) * 8u) {
        fprintf(stderr, "FAIL fixture writer overflow\n");
        g_failures++;
        return;
    }
    for (unsigned i = 0; i < n; i++) {
        const size_t b = w->bit++;
        if ((v >> i) & 1u)
            w->buf[b >> 3] |= (uint8_t)(1u << (b & 7u));
    }
}

static void bw_vbr(bw_t *w, uint64_t v, unsigned width)
{
    if (width < 2u) {
        fprintf(stderr, "FAIL test writer vbr width %u\n", width);
        g_failures++;
        return;
    }
    const unsigned data_bits = width - 1u;
    const uint64_t mask = ((uint64_t)1u << data_bits) - 1u;
    for (;;) {
        uint64_t chunk = v & mask;
        v >>= data_bits;
        if (v != 0u) chunk |= ((uint64_t)1u << data_bits);
        bw_put(w, chunk, width);
        if (v == 0u) break;
    }
}

static void bw_align32(bw_t *w)
{
    while ((w->bit & 31u) != 0u) bw_put(w, 0, 1u);
}

static void bw_poke32(bw_t *w, size_t bit_pos, uint32_t v)
{
    if ((bit_pos & 31u) != 0u || bit_pos / 8u + 4u > sizeof(w->buf)) {
        fprintf(stderr, "FAIL fixture poke32\n");
        g_failures++;
        return;
    }
    const size_t off = bit_pos / 8u;
    for (unsigned i = 0; i < 4u; i++)
        w->buf[off + i] = (uint8_t)(v >> (8u * i));
}

static void bw_raw_magic(bw_t *w)
{
    bw_put(w, NVMTL_AIR_DECODE_RAW_MAGIC, 32u);
}

static blk_t bw_begin_block(bw_t *w, unsigned parent_width, uint32_t block_id,
                            unsigned new_width)
{
    blk_t b;
    b.width = new_width;
    bw_put(w, 1u, parent_width);          /* ENTER_SUBBLOCK */
    bw_vbr(w, block_id, 8u);
    bw_vbr(w, new_width, 4u);
    bw_align32(w);
    b.len_pos = w->bit;
    b.body_start = w->bit + 32u;
    bw_put(w, 0u, 32u);                   /* blocklen placeholder */
    return b;
}

static void bw_end_block(bw_t *w, blk_t b)
{
    bw_put(w, 0u, b.width);               /* END_BLOCK */
    bw_align32(w);
    const size_t body_bits = w->bit - b.body_start;
    if ((body_bits & 31u) != 0u) {
        fprintf(stderr, "FAIL fixture block not aligned\n");
        g_failures++;
        return;
    }
    bw_poke32(w, b.len_pos, (uint32_t)(body_bits / 32u));
}

static void bw_end_block_without_end_marker(bw_t *w, blk_t b)
{
    bw_align32(w);
    const size_t body_bits = w->bit - b.body_start;
    bw_poke32(w, b.len_pos, (uint32_t)(body_bits / 32u));
}

static void bw_top_end(bw_t *w)
{
    bw_put(w, 0u, 2u);                    /* top-level END_BLOCK */
    bw_align32(w);
}

static void bw_unabbrev_record(bw_t *w, unsigned width, uint32_t code,
                               const uint64_t *ops, uint32_t nops)
{
    bw_put(w, 3u, width);                 /* UNABBREV_RECORD */
    bw_vbr(w, code, 6u);
    bw_vbr(w, nops, 6u);
    for (uint32_t i = 0; i < nops; i++) bw_vbr(w, ops[i], 6u);
}

static void bw_def_begin(bw_t *w, unsigned width, uint32_t nops)
{
    bw_put(w, 2u, width);                 /* DEFINE_ABBREV */
    bw_vbr(w, nops, 5u);
}

static void bw_def_literal(bw_t *w, uint64_t v)
{
    bw_put(w, 1u, 1u);
    bw_vbr(w, v, 8u);
}

static void bw_def_enc(bw_t *w, unsigned enc)
{
    bw_put(w, 0u, 1u);
    bw_put(w, enc, 3u);
}

static void bw_def_fixed(bw_t *w, unsigned width)
{
    bw_def_enc(w, 1u);
    bw_vbr(w, width, 5u);
}

static void bw_def_vbr(bw_t *w, unsigned width)
{
    bw_def_enc(w, 2u);
    bw_vbr(w, width, 5u);
}

static void bw_def_array(bw_t *w)   { bw_def_enc(w, 3u); }
static void bw_def_char6(bw_t *w)   { bw_def_enc(w, 4u); }
static void bw_def_blob(bw_t *w)    { bw_def_enc(w, 5u); }

static void bw_char6(bw_t *w, char c)
{
    uint64_t v;
    if (c >= 'a' && c <= 'z') v = (uint64_t)(c - 'a');
    else if (c >= 'A' && c <= 'Z') v = 26u + (uint64_t)(c - 'A');
    else if (c >= '0' && c <= '9') v = 52u + (uint64_t)(c - '0');
    else if (c == '.') v = 62u;
    else v = 63u;
    bw_put(w, v, 6u);
}

static void put32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static size_t make_wrapper(uint8_t *out, size_t cap, const uint8_t *stream,
                           size_t stream_n, uint32_t version, uint32_t offset,
                           uint32_t size_field, uint32_t cpu_type)
{
    if (offset < 20u || (size_t)offset + stream_n > cap) return 0;
    memset(out, 0, (size_t)offset);
    put32le(out, NVMTL_AIR_DECODE_WRAPPER_MAGIC);
    put32le(out + 4, version);
    put32le(out + 8, offset);
    put32le(out + 12, size_field);
    put32le(out + 16, cpu_type);
    memcpy(out + offset, stream, stream_n);
    return (size_t)offset + stream_n;
}

static int scan(const uint8_t *p, size_t n, nvmtl_air_decode_info_t *info,
                nvmtl_air_decode_error_t *err)
{
    memset(info, 0, sizeof *info);
    memset(err, 0, sizeof *err);
    return nvmtl_air_decode_scan(p, n, info, err);
}

static size_t bw_bytes(const bw_t *w)
{
    return w->bit / 8u;
}

static void test_containers(void)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    bw_t w;
    uint8_t wrapped[256];

    /* Empty raw stream: magic only, no top-level records. */
    bw_init(&w); bw_raw_magic(&w);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(info.container_kind, NVMTL_AIR_DECODE_CONTAINER_RAW);
    CHECK_EQ(info.stream_offset, 4u);
    CHECK_EQ(info.stream_size, 0u);
    CHECK_EQ(info.blocks_total, 0u);

    /* Raw stream closed by a top-level END_BLOCK. */
    bw_init(&w); bw_raw_magic(&w); bw_top_end(&w);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(info.stream_size, 4u);

    /* Trailing byte after top-level END_BLOCK and alignment. */
    bw_init(&w); bw_raw_magic(&w); bw_top_end(&w);
    bw_put(&w, 0x5a, 8u);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_TRAILING_DATA);
    CHECK_EQ(err.status, NVMTL_AIR_DECODE_ERR_TRAILING_DATA);

    /* Valid wrapper v0 around empty raw bitcode. */
    bw_init(&w); bw_raw_magic(&w);
    size_t raw_n = bw_bytes(&w);
    size_t wn = make_wrapper(wrapped, sizeof wrapped, w.buf, raw_n, 0u, 20u,
                             (uint32_t)raw_n, 0x01000007u);
    CHECK(wn == 20u + raw_n);
    CHECK_EQ(scan(wrapped, wn, &info, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(info.container_kind, NVMTL_AIR_DECODE_CONTAINER_WRAPPER);
    CHECK_EQ(info.wrapper_version, 0u);
    CHECK_EQ(info.wrapper_offset, 20u);
    CHECK_EQ(info.wrapper_size, raw_n);
    CHECK_EQ(info.wrapper_cpu_type, 0x01000007u);
    CHECK_EQ(info.stream_offset, 24u);
    CHECK_EQ(info.stream_size, 0u);

    /* Wrapper offset > 20 (header padding). */
    wn = make_wrapper(wrapped, sizeof wrapped, w.buf, raw_n, 0u, 24u,
                      (uint32_t)raw_n, 0x01000007u);
    CHECK_EQ(scan(wrapped, wn, &info, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(info.wrapper_offset, 24u);
    CHECK_EQ(info.stream_offset, 28u);

    /* Bad wrapper version. */
    wn = make_wrapper(wrapped, sizeof wrapped, w.buf, raw_n, 1u, 20u,
                      (uint32_t)raw_n, 0u);
    CHECK_EQ(scan(wrapped, wn, &info, &err), NVMTL_AIR_DECODE_ERR_BAD_WRAPPER_VERSION);

    /* Truncated wrapper header. */
    memset(wrapped, 0, sizeof wrapped);
    put32le(wrapped, NVMTL_AIR_DECODE_WRAPPER_MAGIC);
    CHECK_EQ(scan(wrapped, 19u, &info, &err), NVMTL_AIR_DECODE_ERR_TRUNCATED);

    /* Wrapper offset < 20 and out of bounds. */
    uint8_t bad_offset[20];
    memset(bad_offset, 0, sizeof bad_offset);
    put32le(bad_offset, NVMTL_AIR_DECODE_WRAPPER_MAGIC);
    put32le(bad_offset + 4, 0u);
    put32le(bad_offset + 8, 16u);
    put32le(bad_offset + 12, 4u);
    CHECK_EQ(scan(bad_offset, sizeof bad_offset, &info, &err), NVMTL_AIR_DECODE_ERR_BAD_WRAPPER_BOUNDS);
    wn = make_wrapper(wrapped, sizeof wrapped, w.buf, raw_n, 0u, 20u,
                      (uint32_t)(raw_n + 4u), 0u);
    CHECK_EQ(scan(wrapped, wn, &info, &err), NVMTL_AIR_DECODE_ERR_BAD_WRAPPER_BOUNDS);
    wn = make_wrapper(wrapped, sizeof wrapped, w.buf, raw_n, 0u, 20u, 2u, 0u);
    CHECK_EQ(scan(wrapped, wn, &info, &err), NVMTL_AIR_DECODE_ERR_BAD_WRAPPER_BOUNDS);

    /* Wrapper trailing byte after offset+size. */
    wn = make_wrapper(wrapped, sizeof wrapped, w.buf, raw_n, 0u, 20u,
                      (uint32_t)raw_n, 0u);
    wrapped[wn] = 0u;
    CHECK_EQ(scan(wrapped, wn + 1u, &info, &err), NVMTL_AIR_DECODE_ERR_TRAILING_DATA);

    /* Wrapper inner magic is not raw bitcode. */
    uint8_t bad_inner[24];
    memset(bad_inner, 0, sizeof bad_inner);
    put32le(bad_inner, NVMTL_AIR_DECODE_WRAPPER_MAGIC);
    put32le(bad_inner + 4, 0u);
    put32le(bad_inner + 8, 20u);
    put32le(bad_inner + 12, 4u);
    put32le(bad_inner + 16, 0u);
    put32le(bad_inner + 20, 0x12345678u);
    CHECK_EQ(scan(bad_inner, sizeof bad_inner, &info, &err), NVMTL_AIR_DECODE_ERR_BAD_MAGIC);

    /* Bad raw magic, short input, null and oversize arguments. */
    const uint8_t junk[8] = { 'N', 'O', 'P', 'E', 0, 0, 0, 0 };
    CHECK_EQ(scan(junk, sizeof junk, &info, &err), NVMTL_AIR_DECODE_ERR_BAD_MAGIC);
    CHECK_EQ(scan(junk, 3u, &info, &err), NVMTL_AIR_DECODE_ERR_TRUNCATED);
    CHECK_EQ(scan(junk, 0u, &info, &err), NVMTL_AIR_DECODE_ERR_TRUNCATED);
    CHECK_EQ(nvmtl_air_decode_scan(NULL, 4u, &info, &err), NVMTL_AIR_DECODE_ERR_ARG);
    CHECK_EQ(nvmtl_air_decode_scan(junk, 4u, NULL, &err), NVMTL_AIR_DECODE_ERR_ARG);
    CHECK_EQ(err.status, NVMTL_AIR_DECODE_ERR_ARG);
    CHECK_EQ(nvmtl_air_decode_scan(junk, (size_t)NVMTL_AIR_DECODE_MAX_INPUT_BYTES + 1u,
                                    &info, &err), NVMTL_AIR_DECODE_ERR_OVERSIZE);
    CHECK_EQ(err.status, NVMTL_AIR_DECODE_ERR_OVERSIZE);

    /* Status strings are stable and never NULL. */
    CHECK(strcmp(nvmtl_air_decode_status_str(NVMTL_AIR_DECODE_OK), "ok") == 0);
    CHECK(nvmtl_air_decode_status_str(12345) != NULL);
    CHECK(strcmp(nvmtl_air_decode_status_str(12345), "unknown") == 0);
}

static void test_blockinfo_unabbrev(void)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    bw_t w;

    for (int top_end = 0; top_end <= 1; top_end++) {
        bw_init(&w);
        bw_raw_magic(&w);
        blk_t bi = bw_begin_block(&w, 2u, 0u, 2u);
        const uint64_t setbid[] = { 8u };
        const uint64_t blockname[] = { 1u, 2u, 3u };
        const uint64_t recordname[] = { 4u, 5u };
        bw_unabbrev_record(&w, 2u, NVMTL_AIR_DECODE_BLOCKINFO_SETBID, setbid, 1u);
        bw_unabbrev_record(&w, 2u, NVMTL_AIR_DECODE_BLOCKINFO_BLOCKNAME, blockname, 3u);
        bw_unabbrev_record(&w, 2u, NVMTL_AIR_DECODE_BLOCKINFO_SETRECORDNAME, recordname, 2u);
        bw_end_block(&w, bi);
        if (top_end) bw_top_end(&w);

        CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(info.blocks_total, 1u);
        CHECK_EQ(info.blockinfo_blocks, 1u);
        CHECK_EQ(info.blockinfo_records, 3u);
        CHECK_EQ(info.blockinfo_setbid, 1u);
        CHECK_EQ(info.blockinfo_block_names, 1u);
        CHECK_EQ(info.blockinfo_record_names, 1u);
        CHECK_EQ(info.global_abbrevs, 0u);
        CHECK_EQ(info.local_abbrevs, 0u);
    }
}

static void test_blockinfo_abbrev_operands(void)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    bw_t w;
    bw_init(&w);
    bw_raw_magic(&w);

    blk_t bi = bw_begin_block(&w, 2u, 0u, 3u);

    /* SETBID 0, so the abbreviations below are registered for block 0. */
    const uint64_t setbid0[] = { 0u };
    bw_unabbrev_record(&w, 3u, NVMTL_AIR_DECODE_BLOCKINFO_SETBID, setbid0, 1u);

    /* Abbrev id 4: [literal 2][array char6] BLOCKNAME. */
    bw_def_begin(&w, 3u, 3u);
    bw_def_literal(&w, 2u);
    bw_def_array(&w);
    bw_def_char6(&w);

    /* Abbrev id 5: [literal 3][vbr 4][fixed 8][blob] SETRECORDNAME. */
    bw_def_begin(&w, 3u, 4u);
    bw_def_literal(&w, 3u);
    bw_def_vbr(&w, 4u);
    bw_def_fixed(&w, 8u);
    bw_def_blob(&w);

    /* Abbrev id 6: [literal 1][fixed 8] SETBID. */
    bw_def_begin(&w, 3u, 2u);
    bw_def_literal(&w, 1u);
    bw_def_fixed(&w, 8u);

    bw_put(&w, 4u, 3u);
    bw_vbr(&w, 3u, 6u);
    bw_char6(&w, 'a'); bw_char6(&w, 'i'); bw_char6(&w, 'r');

    bw_put(&w, 5u, 3u);
    bw_vbr(&w, 7u, 4u);
    bw_put(&w, 0xABu, 8u);
    bw_vbr(&w, 5u, 6u);
    bw_align32(&w);
    for (unsigned i = 0; i < 5u; i++) bw_put(&w, 0x40u + i, 8u);
    bw_align32(&w);

    bw_put(&w, 6u, 3u);
    bw_put(&w, 8u, 8u);

    bw_end_block(&w, bi);

    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(info.blocks_total, 1u);
    CHECK_EQ(info.blockinfo_blocks, 1u);
    CHECK_EQ(info.global_abbrevs, 3u);
    CHECK_EQ(info.blockinfo_records, 4u);
    CHECK_EQ(info.blockinfo_setbid, 2u);
    CHECK_EQ(info.blockinfo_block_names, 1u);
    CHECK_EQ(info.blockinfo_record_names, 1u);
    CHECK_EQ(info.records_seen, 4u);
}

static void test_unsupported_records(void)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    bw_t w;

    /* Top-level records are outside the supported subset. */
    bw_init(&w); bw_raw_magic(&w);
    const uint64_t one[] = { 1u };
    bw_unabbrev_record(&w, 2u, 5u, one, 1u);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD);
    CHECK_EQ(err.status, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD);
    CHECK_EQ(err.block_id, NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID);
    CHECK_EQ(err.record_code, 5u);
    CHECK_EQ(info.records_seen, 1u);

    /* Unknown BLOCKINFO record code. */
    bw_init(&w); bw_raw_magic(&w);
    blk_t bi = bw_begin_block(&w, 2u, 0u, 2u);
    bw_unabbrev_record(&w, 2u, 9u, one, 1u);
    bw_end_block(&w, bi);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD);
    CHECK_EQ(err.block_id, 0u);
    CHECK_EQ(err.record_code, 9u);

    /* First semantic record in MODULE_BLOCK, with a local abbreviation. */
    bw_init(&w); bw_raw_magic(&w);
    blk_t mod = bw_begin_block(&w, 2u, 8u, 3u);
    bw_def_begin(&w, 3u, 2u);
    bw_def_literal(&w, 5u);
    bw_def_fixed(&w, 8u);
    bw_put(&w, 4u, 3u);
    bw_put(&w, 0x42u, 8u);
    bw_end_block(&w, mod);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD);
    CHECK_EQ(err.block_id, 8u);
    CHECK_EQ(err.record_code, 5u);
    CHECK_EQ(err.abbrev_id, 4u);

    /* Global BLOCKINFO abbreviation used by MODULE_BLOCK record. */
    bw_init(&w); bw_raw_magic(&w);
    bi = bw_begin_block(&w, 2u, 0u, 2u);
    const uint64_t target8[] = { 8u };
    bw_unabbrev_record(&w, 2u, NVMTL_AIR_DECODE_BLOCKINFO_SETBID, target8, 1u);
    bw_def_begin(&w, 2u, 2u);
    bw_def_literal(&w, 1u);
    bw_def_fixed(&w, 8u);
    bw_end_block(&w, bi);
    mod = bw_begin_block(&w, 2u, 8u, 3u);
    bw_put(&w, 4u, 3u);
    bw_put(&w, 1u, 8u);
    bw_end_block(&w, mod);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD);
    CHECK_EQ(err.block_id, 8u);
    CHECK_EQ(err.record_code, 1u);
    CHECK_EQ(err.abbrev_id, 4u);
    CHECK_EQ(info.global_abbrevs, 1u);

    /* Unknown application abbreviation id. */
    bw_init(&w); bw_raw_magic(&w);
    mod = bw_begin_block(&w, 2u, 8u, 3u);
    bw_put(&w, 4u, 3u);
    bw_end_block(&w, mod);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_UNSUPPORTED_ABBREV);
    CHECK_EQ(err.block_id, 8u);
    CHECK_EQ(err.abbrev_id, 4u);
}

static void test_bad_and_limited_inputs(void)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    bw_t w;

    /* DEFINE_ABBREV with zero operands. */
    bw_init(&w); bw_raw_magic(&w);
    blk_t bi = bw_begin_block(&w, 2u, 0u, 2u);
    bw_def_begin(&w, 2u, 0u);
    bw_end_block(&w, bi);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_BAD_ABBREV);

    /* Unknown operand encoding. */
    bw_init(&w); bw_raw_magic(&w);
    bi = bw_begin_block(&w, 2u, 0u, 2u);
    bw_def_begin(&w, 2u, 1u);
    bw_put(&w, 0u, 1u);
    bw_put(&w, 6u, 3u);
    bw_end_block(&w, bi);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_BAD_ABBREV);

    /* Fixed width above 32. */
    bw_init(&w); bw_raw_magic(&w);
    bi = bw_begin_block(&w, 2u, 0u, 2u);
    bw_def_begin(&w, 2u, 1u);
    bw_def_fixed(&w, 33u);
    bw_end_block(&w, bi);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_BAD_ABBREV);

    /* Array without required trailing element-type descriptor. */
    bw_init(&w); bw_raw_magic(&w);
    bi = bw_begin_block(&w, 2u, 0u, 2u);
    bw_def_begin(&w, 2u, 1u);
    bw_def_array(&w);
    bw_end_block(&w, bi);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_BAD_ABBREV);

    /* Blob must be the last operand. */
    bw_init(&w); bw_raw_magic(&w);
    bi = bw_begin_block(&w, 2u, 0u, 2u);
    bw_def_begin(&w, 2u, 2u);
    bw_def_blob(&w);
    bw_def_fixed(&w, 8u);
    bw_end_block(&w, bi);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_BAD_ABBREV);

    /* Abbreviation definition limit (64 local abbreviations at top level). */
    bw_init(&w); bw_raw_magic(&w);
    for (unsigned i = 0; i < NVMTL_AIR_DECODE_MAX_LOCAL_ABBREVS + 1u; i++) {
        bw_def_begin(&w, 2u, 2u);
        bw_def_literal(&w, 1u);
        bw_def_fixed(&w, 8u);
    }
    bw_align32(&w);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_ABBREV_LIMIT);

    /* Record operand count limit. */
    bw_init(&w); bw_raw_magic(&w);
    bi = bw_begin_block(&w, 2u, 0u, 2u);
    bw_put(&w, 3u, 2u);
    bw_vbr(&w, 1u, 6u);
    bw_vbr(&w, NVMTL_AIR_DECODE_MAX_RECORD_OPERANDS + 1u, 6u);
    bw_end_block(&w, bi);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_RECORD_LIMIT);

    /* SETBID must have exactly one operand and it must fit in u32. */
    bw_init(&w); bw_raw_magic(&w);
    bi = bw_begin_block(&w, 2u, 0u, 2u);
    bw_unabbrev_record(&w, 2u, NVMTL_AIR_DECODE_BLOCKINFO_SETBID, NULL, 0u);
    bw_end_block(&w, bi);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_MALFORMED);

    bw_init(&w); bw_raw_magic(&w);
    bi = bw_begin_block(&w, 2u, 0u, 2u);
    const uint64_t two[] = { 1u, 2u };
    bw_unabbrev_record(&w, 2u, NVMTL_AIR_DECODE_BLOCKINFO_SETBID, two, 2u);
    bw_end_block(&w, bi);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_MALFORMED);

    bw_init(&w); bw_raw_magic(&w);
    bi = bw_begin_block(&w, 2u, 0u, 2u);
    const uint64_t huge[] = { (uint64_t)1u << 32 };
    bw_unabbrev_record(&w, 2u, NVMTL_AIR_DECODE_BLOCKINFO_SETBID, huge, 1u);
    bw_end_block(&w, bi);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_MALFORMED);

    /* Array payload over the bounded element limit. */
    bw_init(&w); bw_raw_magic(&w);
    bi = bw_begin_block(&w, 2u, 0u, 3u);
    const uint64_t setbid0[] = { 0u };
    bw_unabbrev_record(&w, 3u, NVMTL_AIR_DECODE_BLOCKINFO_SETBID, setbid0, 1u);
    bw_def_begin(&w, 3u, 3u);
    bw_def_literal(&w, 2u);
    bw_def_array(&w);
    bw_def_char6(&w);
    bw_put(&w, 4u, 3u);
    bw_vbr(&w, NVMTL_AIR_DECODE_MAX_ARRAY_ELEMENTS + 1u, 6u);
    bw_end_block(&w, bi);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_ARRAY_LIMIT);

    /* Truncated blob payload. */
    bw_init(&w); bw_raw_magic(&w);
    bi = bw_begin_block(&w, 2u, 0u, 3u);
    bw_unabbrev_record(&w, 3u, NVMTL_AIR_DECODE_BLOCKINFO_SETBID, setbid0, 1u);
    bw_def_begin(&w, 3u, 2u);
    bw_def_literal(&w, 3u);
    bw_def_blob(&w);
    bw_put(&w, 4u, 3u);
    bw_vbr(&w, 100u, 6u);
    bw_align32(&w);
    bw_put(&w, 0xAAu, 8u);
    bw_end_block(&w, bi);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_TRUNCATED);
}

static void test_bitstream_truncation_and_lengths(void)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    bw_t w;
    blk_t bi;
    const uint64_t setbid[] = { 0u };

    /* Truncated END_BLOCK alignment. */
    bw_init(&w); bw_raw_magic(&w);
    bw_put(&w, 0u, 1u);   /* 1 padding byte only: stream has 5 bytes */
    uint8_t short_raw[5] = { 0 };
    memcpy(short_raw, w.buf, 5u);
    CHECK_EQ(scan(short_raw, sizeof short_raw, &info, &err), NVMTL_AIR_DECODE_ERR_TRUNCATED);

    /* Truncated subblock header. */
    bw_init(&w); bw_raw_magic(&w);
    bw_put(&w, 1u, 2u);
    bw_vbr(&w, 8u, 8u);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_TRUNCATED);

    /* Invalid abbreviation width. */
    bw_init(&w); bw_raw_magic(&w);
    bw_put(&w, 1u, 2u);
    bw_vbr(&w, 0u, 8u);
    bw_vbr(&w, 1u, 4u);
    bw_align32(&w);
    bw_put(&w, 1u, 32u);
    bw_put(&w, 0u, 32u);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_MALFORMED);

    /* Block length zero. */
    bw_init(&w); bw_raw_magic(&w);
    bw_put(&w, 1u, 2u);
    bw_vbr(&w, 8u, 8u);
    bw_vbr(&w, 2u, 4u);
    bw_align32(&w);
    bw_put(&w, 0u, 32u);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH);

    /* Block length larger than remaining input. */
    bw_init(&w); bw_raw_magic(&w);
    bw_put(&w, 1u, 2u);
    bw_vbr(&w, 8u, 8u);
    bw_vbr(&w, 2u, 4u);
    bw_align32(&w);
    bw_put(&w, 10u, 32u);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH);

    /* Missing END_BLOCK inside a subblock. BLOCKNAME with 3 vbr6 operands is
     * exactly 32 bits (2+6+6+18), so the block ends with no padding that
     * would look like a zero END_BLOCK abbreviation. */
    bw_init(&w); bw_raw_magic(&w);
    bi = bw_begin_block(&w, 2u, 0u, 2u);
    const uint64_t blockname[] = { 1u, 2u, 3u };
    bw_unabbrev_record(&w, 2u, NVMTL_AIR_DECODE_BLOCKINFO_BLOCKNAME, blockname, 3u);
    bw_end_block_without_end_marker(&w, bi);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_MALFORMED);

    /* Subblock block length that disagrees with the actual END_BLOCK end. */
    bw_init(&w); bw_raw_magic(&w);
    bi = bw_begin_block(&w, 2u, 0u, 2u);
    bw_unabbrev_record(&w, 2u, NVMTL_AIR_DECODE_BLOCKINFO_SETBID, setbid, 1u);
    bw_end_block(&w, bi);
    size_t end_bits = w.bit;
    bw_put(&w, 0u, 32u);
    bw_poke32(&w, bi.len_pos, (uint32_t)((end_bits - bi.body_start) / 32u) + 1u);
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH);

    /* Nesting beyond the bounded depth. */
    bw_init(&w); bw_raw_magic(&w);
    blk_t stack[NVMTL_AIR_DECODE_MAX_DEPTH];
    for (unsigned i = 0; i < NVMTL_AIR_DECODE_MAX_DEPTH; i++) {
        stack[i] = bw_begin_block(&w, 2u, 0u, 2u);
    }
    for (unsigned i = NVMTL_AIR_DECODE_MAX_DEPTH; i > 0; i--) {
        bw_end_block(&w, stack[i - 1u]);
    }
    CHECK_EQ(scan(w.buf, bw_bytes(&w), &info, &err), NVMTL_AIR_DECODE_ERR_BLOCK_DEPTH);
}

int main(void)
{
    test_containers();
    test_blockinfo_unabbrev();
    test_blockinfo_abbrev_operands();
    test_unsupported_records();
    test_bad_and_limited_inputs();
    test_bitstream_truncation_and_lengths();

    if (g_failures) {
        fprintf(stderr, "test_air_decode_bitstream: %d failure(s) in %d checks\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_air_decode_bitstream: OK (%d checks; strictly CPU-only, no AIR semantic decode claimed)\n",
           g_checks);
    return 0;
}
