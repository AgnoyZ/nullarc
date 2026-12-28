/*
 * NullArc - Item 360 AIR METADATA_KIND_BLOCK (block 22) strict decode tests.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Original hand-authored LLVM bitstream fixtures (no LLVM code or tools):
 * canonical dense metadata-kind table (real-corpus 33-kind scale and boundary
 * sizes), char6-array abbreviation form, stored table/unchanged canonical text
 * and value numbering, plus fail-closed truncated/malformed/duplicate/
 * over-budget/out-of-range/unknown-encoding/reordered-block negative cases.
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

typedef struct { uint8_t buf[65536]; size_t bit; } bw_t;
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
static void bw_end_block_fake_len(bw_t *w, blk_t b, uint32_t words)
{
    bw_put(w, 0u, b.width);
    bw_align32(w);
    bw_poke32(w, b.len_pos, words);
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
    for (uint32_t i = 0; i < n; i++) bw_vbr(w, (uint8_t)s[i], 6u);
}

/* Local abbreviation helpers (same wire encoding as real block 13). */
static void bw_def_lit_blob(bw_t *w, unsigned width, uint64_t lit)
{
    bw_put(w, 2u, width);
    bw_vbr(w, 2u, 5u);
    bw_put(w, 1u, 1u); bw_vbr(w, lit, 8u);
    bw_put(w, 0u, 1u); bw_put(w, 5u, 3u);
}
/* Abbreviation id 4: [literal 6][vbr6 kind][array char6]. */
static void bw_def_mk_char6_array(bw_t *w, unsigned width)
{
    bw_put(w, 2u, width);
    bw_vbr(w, 4u, 5u);
    bw_put(w, 1u, 1u); bw_vbr(w, 6u, 8u);
    bw_put(w, 0u, 1u); bw_put(w, 2u, 3u); bw_vbr(w, 6u, 5u);
    bw_put(w, 0u, 1u); bw_put(w, 3u, 3u);
    bw_put(w, 0u, 1u); bw_put(w, 4u, 3u);
}
static uint64_t char6_code(unsigned char c)
{
    if (c >= 'a' && c <= 'z') return (uint64_t)(c - 'a');
    if (c >= 'A' && c <= 'Z') return 26u + (uint64_t)(c - 'A');
    if (c >= '0' && c <= '9') return 52u + (uint64_t)(c - '0');
    if (c == '.') return 62u;
    return 63u; /* '_' */
}

static void emit_mk_rec_s(bw_t *w, uint64_t kind, const char *s)
{
    const uint32_t n = (uint32_t)strlen(s);
    bw_put(w, 3u, 3u);          /* UNABBREV_RECORD, block width 3 */
    bw_vbr(w, 6u, 6u);          /* METADATA_KIND */
    bw_vbr(w, 1u + n, 6u);
    bw_vbr(w, kind, 6u);
    for (uint32_t i = 0; i < n; i++) bw_vbr(w, (unsigned char)s[i], 6u);
}
static void emit_mk_rec_n(bw_t *w, uint64_t kind, const uint8_t *s, uint32_t n)
{
    bw_put(w, 3u, 3u);
    bw_vbr(w, 6u, 6u);
    bw_vbr(w, 1u + n, 6u);
    bw_vbr(w, kind, 6u);
    for (uint32_t i = 0; i < n; i++) bw_vbr(w, s[i], 6u);
}

static const char *const kKinds33[33] = {
    "dbg", "tbaa", "prof", "fpmath", "range", "tbaa.struct",
    "invariant.load", "alias.scope", "noalias", "nontemporal",
    "llvm.mem.parallel_loop_access", "nonnull", "dereferenceable",
    "dereferenceable_or_null", "make.implicit", "unpredictable",
    "invariant.group", "align", "llvm.loop", "type", "section_prefix",
    "absolute_symbol", "associated", "callees", "irr_loop",
    "llvm.access.group", "callback", "llvm.preserve.access.index",
    "vcall_visibility", "noundef", "annotation", "heapallocsite",
    "air.function_groups"
};

enum {
    MK_VALID3 = 0,
    MK_FULL33 = 1,
    MK_SINGLE = 2,
    MK_NAME63 = 3,
    MK_ABBREV = 4,
    MK_EMPTY = 5,
    MK_UNKNOWN_CODE = 6,
    MK_DUP_ID = 7,
    MK_GAP_FIRST1 = 8,
    MK_REORDER_02 = 9,
    MK_ID64 = 10,
    MK_DUP_NAME = 11,
    MK_EMPTY_NAME = 12,
    MK_BLOB = 13,
    MK_NUL_CHAR = 14,
    MK_HIGH_CHAR = 15,
    MK_SPACE_CHAR = 16,
    MK_65KINDS = 17,
    MK_64KINDS = 18,
    MK_NAME64 = 19,
    MK_UNDEF_ABBREV = 20,
    MK_BAD_ABBREV = 21,
    MK_NESTED = 22,
    MK_FAKE_LEN = 23,
    MK_TRAILING_EXTRA = 24,
    MK_ID_HUGE = 25
};

static size_t g_mk_body_bit;
static size_t g_mk_end_bit;

static void emit_metadata_kind_block(bw_t *w, int mode)
{
    const unsigned mw = 3u;
    blk_t b = bw_begin_block(w, 2u, 22u, mw);
    g_mk_body_bit = b.body_start;
    switch (mode) {
    case MK_EMPTY:
        break;
    case MK_UNKNOWN_CODE: {
        uint64_t z[1] = { 0u };
        bw_rec(w, mw, 7u, z, 1u);
        break;
    }
    case MK_DUP_ID:
        emit_mk_rec_s(w, 0u, "dbg");
        emit_mk_rec_s(w, 0u, "tbaa");
        break;
    case MK_GAP_FIRST1:
        emit_mk_rec_s(w, 1u, "tbaa");
        break;
    case MK_REORDER_02:
        emit_mk_rec_s(w, 0u, "dbg");
        emit_mk_rec_s(w, 2u, "prof");
        break;
    case MK_ID64:
        emit_mk_rec_s(w, 64u, "dbg");
        break;
    case MK_ID_HUGE:
        emit_mk_rec_n(w, (uint64_t)UINT32_MAX + 1u, (const uint8_t *)"dbg", 3u);
        break;
    case MK_DUP_NAME:
        emit_mk_rec_s(w, 0u, "dbg");
        emit_mk_rec_s(w, 1u, "dbg");
        break;
    case MK_EMPTY_NAME: {
        bw_put(w, 3u, mw);
        bw_vbr(w, 6u, 6u);
        bw_vbr(w, 1u, 6u);
        bw_vbr(w, 0u, 6u);
        break;
    }
    case MK_BLOB:
        bw_def_lit_blob(w, mw, 6u);
        bw_put(w, 4u, mw);
        bw_vbr(w, 4u, 6u);
        bw_align32(w);
        bw_put(w, 0xA5u, 8u); bw_put(w, 0x5Au, 8u);
        bw_put(w, 0x00u, 8u); bw_put(w, 0xFFu, 8u);
        bw_align32(w);
        break;
    case MK_NUL_CHAR: {
        const uint8_t bad[4] = { 'd', 0u, 'b', 'g' };
        emit_mk_rec_n(w, 0u, bad, 4u);
        break;
    }
    case MK_HIGH_CHAR: {
        const uint8_t bad[4] = { 'd', 0x80u, 'b', 'g' };
        emit_mk_rec_n(w, 0u, bad, 4u);
        break;
    }
    case MK_SPACE_CHAR:
        emit_mk_rec_s(w, 0u, "db g");
        break;
    case MK_65KINDS:
        for (uint32_t i = 0; i < 65u; i++) {
            char nm[8];
            snprintf(nm, sizeof nm, "k%u", (unsigned)i);
            emit_mk_rec_s(w, i, nm);
        }
        break;
    case MK_64KINDS:
        for (uint32_t i = 0; i < 64u; i++) {
            char nm[8];
            snprintf(nm, sizeof nm, "k%u", (unsigned)i);
            emit_mk_rec_s(w, i, nm);
        }
        break;
    case MK_NAME63: {
        char nm[64];
        memset(nm, 'a', 63u); nm[63] = 0;
        emit_mk_rec_s(w, 0u, nm);
        break;
    }
    case MK_NAME64: {
        char nm[65];
        memset(nm, 'a', 64u); nm[64] = 0;
        emit_mk_rec_s(w, 0u, nm);
        break;
    }
    case MK_UNDEF_ABBREV:
        bw_put(w, 4u, mw);
        break;
    case MK_BAD_ABBREV:
        bw_put(w, 2u, mw);
        bw_vbr(w, 0u, 5u);
        break;
    case MK_NESTED: {
        blk_t c = bw_begin_block(w, mw, 17u, 2u);
        bw_end_block(w, c);
        break;
    }
    case MK_FAKE_LEN:
        emit_mk_rec_s(w, 0u, "dbg");
        bw_end_block_fake_len(w, b, 4000u);
        g_mk_end_bit = w->bit;
        return;
    case MK_TRAILING_EXTRA:
        emit_mk_rec_s(w, 0u, "dbg");
        bw_put(w, 0u, mw);      /* END_BLOCK */
        bw_align32(w);
        bw_put(w, 0u, 32u);     /* extra word inside declared block length */
        bw_poke32(w, b.len_pos, (uint32_t)((w->bit - b.body_start) / 32u));
        g_mk_end_bit = w->bit;
        return;
    case MK_ABBREV: {
        bw_def_mk_char6_array(w, mw);
        const char *n0 = "dbg";
        bw_put(w, 4u, mw);
        bw_vbr(w, 0u, 6u);
        bw_vbr(w, (uint64_t)strlen(n0), 6u);
        for (const char *p = n0; *p; p++) bw_put(w, char6_code((unsigned char)*p), 6u);
        bw_put(w, 4u, mw);
        bw_vbr(w, 1u, 6u);
        bw_vbr(w, 4u, 6u);
        for (const char *p = "tbaa"; *p; p++) bw_put(w, char6_code((unsigned char)*p), 6u);
        break;
    }
    case MK_FULL33:
        for (uint32_t i = 0; i < 33u; i++) emit_mk_rec_s(w, i, kKinds33[i]);
        break;
    case MK_SINGLE:
        emit_mk_rec_s(w, 0u, "dbg");
        break;
    case MK_VALID3:
    default:
        emit_mk_rec_s(w, 0u, "dbg");
        emit_mk_rec_s(w, 1u, "tbaa");
        emit_mk_rec_s(w, 2u, "tbaa.struct");
        break;
    }
    bw_end_block(w, b);
    g_mk_end_bit = w->bit;
}

/* Minimal valid module copied from the Item 336 fixture contract. */
static void emit_type_block(bw_t *w)
{
    blk_t b = bw_begin_block(w, 2u, 17u, 2u);
    uint64_t one = 5u;
    bw_rec(w, 2u, 1u, &one, 1u);          /* NUM_ENTRY 5 */
    bw_rec(w, 2u, 2u, NULL, 0u);          /* void */
    uint64_t as1 = 0u;
    bw_rec(w, 2u, 25u, &as1, 1u);         /* ptr */
    uint64_t iw = 32u;
    bw_rec(w, 2u, 7u, &iw, 1u);           /* i32 */
    uint64_t fn[3] = { 0u, 2u, 2u };
    bw_rec(w, 2u, 21u, fn, 3u);           /* i32(i32) */
    uint64_t vfn[3] = { 0u, 0u, 2u };
    bw_rec(w, 2u, 21u, vfn, 3u);          /* void(i32) */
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

static void emit_metadata_block(bw_t *w)
{
    blk_t b = bw_begin_block(w, 2u, 15u, 2u);
    bw_rec_chars(w, 2u, 1u, "air.arg_type_name");
    bw_rec_chars(w, 2u, 1u, "uint");
    bw_rec_chars(w, 2u, 1u, "air.arg_name");
    bw_rec_chars(w, 2u, 1u, "x");
    uint64_t v0[2] = { 2u, 1u };
    bw_rec(w, 2u, 2u, v0, 2u);
    uint64_t v1[2] = { 1u, 0u };
    bw_rec(w, 2u, 2u, v1, 2u);
    uint64_t arg[5] = { 5u, 1u, 2u, 3u, 4u };
    bw_rec(w, 2u, 3u, arg, 5u);
    uint64_t in[1] = { 7u };
    bw_rec(w, 2u, 3u, in, 1u);
    bw_rec(w, 2u, 3u, NULL, 0u);
    uint64_t entry[3] = { 6u, 9u, 8u };
    bw_rec(w, 2u, 3u, entry, 3u);
    bw_rec_chars(w, 2u, 4u, "air.kernel");
    uint64_t nr[1] = { 9u };
    bw_rec(w, 2u, 10u, nr, 1u);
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
    uint64_t val = 84u;                   /* 42 sign-rotated */
    bw_rec(w, 2u, 4u, &val, 1u);
    bw_end_block(w, cb);
    uint64_t ret[1] = { 1u };
    bw_rec(w, 2u, 10u, ret, 1u);
    bw_end_block(w, b);
}

static void emit_function_block_with_mk(bw_t *w)
{
    blk_t b = bw_begin_block(w, 2u, 12u, 2u);
    uint64_t nb = 1u;
    bw_rec(w, 2u, 1u, &nb, 1u);
    emit_metadata_kind_block(w, MK_SINGLE); /* rejected: wrong parent */
    bw_end_block(w, b);
}

static void emit_strtab_block(bw_t *w, const char *name)
{
    blk_t b = bw_begin_block(w, 2u, 23u, 3u);
    bw_def_lit_blob(w, 3u, 1u);
    const size_t n = strlen(name);
    bw_put(w, 4u, 3u);
    bw_vbr(w, (uint64_t)n, 6u);
    bw_align32(w);
    for (size_t i = 0; i < n; i++) bw_put(w, (unsigned char)name[i], 8u);
    bw_align32(w);
    bw_end_block(w, b);
}

typedef struct {
    int has_mk;       /* emit a METADATA_KIND block */
    int mk_mode;      /* emit_metadata_kind_block mode */
    int placement;    /* 0 canonical; 1 before constants; 2 before type;
                         3 after metadata; 4 after function; 5 top-level;
                         6 inside function; 7 duplicate; 8 module record after */
} fixture_t;

static void build_fixture(bw_t *w, const fixture_t *f)
{
    bw_init(w);
    bw_raw_magic(w);
    if (f->has_mk && f->placement == 5) {
        emit_metadata_kind_block(w, f->mk_mode);
        w->bit = (w->bit + 7u) / 8u * 8u;
    }
    blk_t mod = bw_begin_block(w, 2u, 8u, 2u);
    uint64_t v[1] = { 2u };
    bw_rec(w, 2u, 1u, v, 1u);
    bw_rec_chars(w, 2u, 2u, "air64-apple-macosx15.0.0");
    if (f->has_mk && f->placement == 2)
        emit_metadata_kind_block(w, f->mk_mode);
    emit_type_block(w);
    uint64_t fn[19];
    memset(fn, 0, sizeof fn);
    fn[1] = 6u;
    fn[2] = 3u;
    bw_rec(w, 2u, 8u, fn, 19u);
    if (f->has_mk && f->placement == 1)
        emit_metadata_kind_block(w, f->mk_mode);
    emit_constants_block(w);
    if (f->has_mk && (f->placement == 0 || f->placement == 8)) {
        emit_metadata_kind_block(w, f->mk_mode);
        if (f->placement == 8)
            bw_rec_chars(w, 2u, 2u, "reordered.module.record");
    }
    emit_metadata_block(w);
    if (f->has_mk && f->placement == 3)
        emit_metadata_kind_block(w, f->mk_mode);
    if (f->has_mk && f->placement == 6)
        emit_function_block_with_mk(w);
    else
        emit_function_block(w);
    if (f->has_mk && f->placement == 4)
        emit_metadata_kind_block(w, f->mk_mode);
    if (f->has_mk && f->placement == 7) {
        emit_metadata_kind_block(w, f->mk_mode);
        emit_metadata_kind_block(w, f->mk_mode);
    }
    bw_end_block(w, mod);
    emit_strtab_block(w, "kernel");
}

static const char *expected_text =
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

static int decode_buf(const bw_t *w, nvmtl_air_decode_info_t *info,
                      nvmtl_air_sem_module_t *mod,
                      nvmtl_air_decode_error_t *err)
{
    memset(info, 0, sizeof *info);
    memset(mod, 0, sizeof *mod);
    memset(err, 0, sizeof *err);
    return nvmtl_air_decode_semantic(w->buf, w->bit / 8u, info, mod, err);
}

static void expect_fail(const fixture_t *f, int status, uint32_t block,
                        uint32_t record, const char *label)
{
    bw_t w;
    nvmtl_air_decode_info_t info;
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    build_fixture(&w, f);
    const int rc = decode_buf(&w, &info, &mod, &err);
    g_checks++;
    if (rc != status || err.status != status || err.block_id != block ||
        (record != UINT32_MAX && err.record_code != record)) {
        fprintf(stderr,
                "FAIL %s: rc=%d status=%d block=%u record=%u "
                "(want %d/%u/%u)\n",
                label, rc, (int)err.status, (unsigned)err.block_id,
                (unsigned)err.record_code, status, (unsigned)block,
                (unsigned)record);
        g_failures++;
    }
    /* Failed decode never commits partial module state. */
    CHECK_EQ(mod.value_count, 0u);
    CHECK_EQ(mod.const_count, 0u);
    CHECK_EQ(mod.metadata_kind_count, 0u);
}

static void check_ok_table(int mode, const char *label,
                           uint32_t expect_kinds, uint32_t expect_records)
{
    fixture_t f;
    memset(&f, 0, sizeof f);
    f.has_mk = 1;
    f.mk_mode = mode;
    bw_t w;
    nvmtl_air_decode_info_t info;
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    char text[4096];
    size_t len = 0;
    build_fixture(&w, &f);
    memset(text, 0, sizeof text);
    const int rc = decode_buf(&w, &info, &mod, &err);
    g_checks++;
    if (rc != NVMTL_AIR_DECODE_OK) {
        fprintf(stderr, "FAIL %s: rc=%d block=%u record=%u\n", label, rc,
                (unsigned)err.block_id, (unsigned)err.record_code);
        g_failures++;
        return;
    }
    CHECK_EQ(mod.metadata_kind_count, expect_kinds);
    CHECK_EQ(nvmtl_air_decode_to_text(&mod, text, sizeof text, &len, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK(strcmp(text, expected_text) == 0);
    /* Base fixture without block22 has the same IR value/constant state. */
    fixture_t base;
    memset(&base, 0, sizeof base);
    bw_t bw;
    nvmtl_air_decode_info_t bi;
    nvmtl_air_sem_module_t bm;
    nvmtl_air_decode_error_t be;
    build_fixture(&bw, &base);
    CHECK_EQ(decode_buf(&bw, &bi, &bm, &be), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(info.blocks_total, bi.blocks_total + 1u);
    CHECK_EQ(info.records_seen, bi.records_seen + expect_records);
    CHECK_EQ(mod.value_count, bm.value_count);
    CHECK_EQ(mod.const_count, bm.const_count);
    CHECK_EQ(mod.md_count, bm.md_count);
    CHECK_EQ(mod.functions[0].return_bits, bm.functions[0].return_bits);
}

static void test_positive(void)
{
    check_ok_table(MK_VALID3, "valid 3-kind table", 3u, 3u);
    check_ok_table(MK_FULL33, "full 33-kind table", 33u, 33u);
    check_ok_table(MK_SINGLE, "single kind", 1u, 1u);
    check_ok_table(MK_NAME63, "63-byte name boundary", 1u, 1u);
    check_ok_table(MK_ABBREV, "char6-array abbreviation", 2u, 2u);
    check_ok_table(MK_64KINDS, "64-kind budget boundary", 64u, 64u);

    /* Stored names and kind ordering match the wire table. */
    fixture_t f;
    memset(&f, 0, sizeof f);
    f.has_mk = 1;
    f.mk_mode = MK_FULL33;
    bw_t w;
    nvmtl_air_decode_info_t info;
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    build_fixture(&w, &f);
    CHECK_EQ(decode_buf(&w, &info, &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.metadata_kind_count, 33u);
    for (uint32_t i = 0; i < 33u; i++)
        CHECK(strcmp(mod.metadata_kind_names[i], kKinds33[i]) == 0);
    CHECK(strcmp(mod.metadata_kind_names[0], "dbg") == 0);
    CHECK(strcmp(mod.metadata_kind_names[32], "air.function_groups") == 0);

    /* Base fixture without block 22 still decodes and emits the same text. */
    memset(&f, 0, sizeof f);
    build_fixture(&w, &f);
    CHECK_EQ(decode_buf(&w, &info, &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod.metadata_kind_count, 0u);
}

static void test_negative(void)
{
    fixture_t f;
    memset(&f, 0, sizeof f);
    f.has_mk = 1;
    f.mk_mode = MK_VALID3;

    static const struct {
        int mode;
        int status;
        uint32_t block;
        uint32_t record;
        const char *name;
    } mv[] = {
        { MK_EMPTY, NVMTL_AIR_DECODE_ERR_MALFORMED, 22u, UINT32_MAX,
          "empty metadata-kind block" },
        { MK_UNKNOWN_CODE, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, 22u, 7u,
          "unknown metadata-kind record code" },
        { MK_DUP_ID, NVMTL_AIR_DECODE_ERR_MALFORMED, 22u, 6u,
          "duplicate metadata kind id" },
        { MK_GAP_FIRST1, NVMTL_AIR_DECODE_ERR_MALFORMED, 22u, 6u,
          "metadata kind id gap/missing 0" },
        { MK_REORDER_02, NVMTL_AIR_DECODE_ERR_MALFORMED, 22u, 6u,
          "reordered metadata kind ids" },
        { MK_ID64, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 22u, 6u,
          "metadata kind id over budget" },
        { MK_ID_HUGE, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 22u, 6u,
          "metadata kind id beyond uint32" },
        { MK_DUP_NAME, NVMTL_AIR_DECODE_ERR_MALFORMED, 22u, 6u,
          "duplicate metadata kind name" },
        { MK_EMPTY_NAME, NVMTL_AIR_DECODE_ERR_MALFORMED, 22u, 6u,
          "empty metadata kind name" },
        { MK_BLOB, NVMTL_AIR_DECODE_ERR_MALFORMED, 22u, 6u,
          "blob metadata kind payload" },
        { MK_NUL_CHAR, NVMTL_AIR_DECODE_ERR_MALFORMED, 22u, 6u,
          "NUL metadata kind name char" },
        { MK_HIGH_CHAR, NVMTL_AIR_DECODE_ERR_MALFORMED, 22u, 6u,
          "non-ASCII metadata kind name char" },
        { MK_SPACE_CHAR, NVMTL_AIR_DECODE_ERR_MALFORMED, 22u, 6u,
          "space metadata kind name char" },
        { MK_65KINDS, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 22u, 6u,
          "65 metadata kinds over budget" },
        { MK_NAME64, NVMTL_AIR_DECODE_ERR_RECORD_LIMIT, 22u, 6u,
          "64-byte metadata kind name over operand cap" },
        { MK_UNDEF_ABBREV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_ABBREV, 22u,
          UINT32_MAX, "undefined block-22 abbreviation" },
        { MK_BAD_ABBREV, NVMTL_AIR_DECODE_ERR_BAD_ABBREV, 22u, UINT32_MAX,
          "malformed block-22 abbreviation" },
        { MK_NESTED, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK, 17u, UINT32_MAX,
          "nested subblock in block 22" },
        { MK_FAKE_LEN, NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH, 8u, UINT32_MAX,
          "oversized block-22 length" },
        { MK_TRAILING_EXTRA, NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH, 22u,
          UINT32_MAX, "trailing word inside block-22 body" },
    };
    for (size_t i = 0; i < sizeof mv / sizeof mv[0]; i++) {
        f.mk_mode = mv[i].mode;
        expect_fail(&f, mv[i].status, mv[i].block, mv[i].record, mv[i].name);
    }

    /* Placement / ordering / duplicate / nesting failures. */
    f.mk_mode = MK_VALID3;
    struct {
        int placement;
        int status;
        uint32_t block;
        uint32_t record;
        const char *name;
    } pv[] = {
        { 1, NVMTL_AIR_DECODE_ERR_MALFORMED, 22u, UINT32_MAX,
          "block 22 before module constants (reordered)" },
        { 2, NVMTL_AIR_DECODE_ERR_MALFORMED, 22u, UINT32_MAX,
          "block 22 before type block (reordered)" },
        { 3, NVMTL_AIR_DECODE_ERR_MALFORMED, 22u, UINT32_MAX,
          "block 22 after metadata block (reordered)" },
        { 4, NVMTL_AIR_DECODE_ERR_MALFORMED, 22u, UINT32_MAX,
          "block 22 after function block (reordered)" },
        { 5, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK, 22u, UINT32_MAX,
          "block 22 at top level" },
        { 6, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK, 22u, UINT32_MAX,
          "block 22 inside function block" },
        { 7, NVMTL_AIR_DECODE_ERR_MALFORMED, 22u, UINT32_MAX,
          "duplicate block 22" },
        { 8, NVMTL_AIR_DECODE_ERR_MALFORMED, 8u, 2u,
          "module record after block 22 (reordered)" },
    };
    for (size_t i = 0; i < sizeof pv / sizeof pv[0]; i++) {
        f.placement = pv[i].placement;
        expect_fail(&f, pv[i].status, pv[i].block, pv[i].record, pv[i].name);
    }

    /* Truncated stream inside block 22 (cut mid-body) is rejected. */
    {
        fixture_t t;
        memset(&t, 0, sizeof t);
        t.has_mk = 1;
        t.mk_mode = MK_VALID3;
        bw_t w;
        build_fixture(&w, &t);
        CHECK(g_mk_end_bit > g_mk_body_bit + 64u);
        nvmtl_air_decode_info_t info;
        nvmtl_air_sem_module_t mod;
        nvmtl_air_decode_error_t err;
        /* Truncate before the declared block-22 body end. */
        const size_t cut_bit = g_mk_body_bit + 32u;
        memset(&info, 0, sizeof info);
        memset(&mod, 0, sizeof mod);
        memset(&err, 0, sizeof err);
        const int rc = nvmtl_air_decode_semantic(w.buf, cut_bit / 8u,
                                                 &info, &mod, &err);
        CHECK_EQ(rc, NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH);
        CHECK_EQ(mod.metadata_kind_count, 0u);
        /* Truncate mid-record without truncating the header end. */
        const size_t cut2 = (g_mk_body_bit + 8u) / 8u;
        memset(&info, 0, sizeof info);
        memset(&mod, 0, sizeof mod);
        memset(&err, 0, sizeof err);
        const int rc2 = nvmtl_air_decode_semantic(w.buf, cut2,
                                                  &info, &mod, &err);
        CHECK(rc2 == NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH ||
              rc2 == NVMTL_AIR_DECODE_ERR_TRUNCATED);
        CHECK_EQ(mod.metadata_kind_count, 0u);
    }
}

static void test_scan_boundary(void)
{
    /* Structural scan keeps its documented fail-closed record boundary. */
    bw_t w;
    bw_init(&w);
    bw_raw_magic(&w);
    emit_metadata_kind_block(&w, MK_SINGLE);
    w.bit = (w.bit + 7u) / 8u * 8u;
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    memset(&info, 0, sizeof info);
    memset(&err, 0, sizeof err);
    CHECK_EQ(nvmtl_air_decode_scan(w.buf, w.bit / 8u, &info, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD);
    CHECK_EQ(err.block_id, 22u);
    CHECK_EQ(err.record_code, 6u);
}

int main(void)
{
    test_positive();
    test_negative();
    test_scan_boundary();
    if (g_failures) {
        fprintf(stderr,
                "test_item360_air_metadata_kind: %d failure(s) in %d checks\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_item360_air_metadata_kind: OK (%d checks; strictly CPU-only, "
           "hand-authored fixtures)\n", g_checks);
    return 0;
}
