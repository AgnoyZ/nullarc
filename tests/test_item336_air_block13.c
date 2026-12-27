/*
 * NullArc - Item 336 AIR block 13 / container metadata regression tests.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Original hand-authored LLVM bitstream fixtures (no LLVM code or tools):
 *   - top-level IDENTIFICATION_BLOCK (id 13) real-corpus wire shape
 *     (width 5, 3 words, char6 string-array abbreviation, epoch 0);
 *   - optional SYMTAB_BLOCK (id 25) SYMTAB_BLOB container;
 *   - optional MODULE-level SYNC_SCOPE_NAMES_BLOCK (id 26) string records;
 *   - duplicate/unknown/truncated/malicious-length/position rejection cases;
 *   - structural nvmtl_air_decode_scan() still refuses semantic blocks/records.
 * The canonical semantic text must be unchanged by these metadata containers.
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
    if ((bit_pos & 31u) || bit_pos / 8u + 4u > sizeof(w->buf)) { g_failures++; return; }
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
    for (uint32_t i = 0; i < n; i++) bw_vbr(w, (unsigned char)s[i], 6u);
}
static void bw_rec_chars_n(bw_t *w, unsigned width, uint32_t code,
                           const uint8_t *s, uint32_t n)
{
    bw_put(w, 3u, width);
    bw_vbr(w, code, 6u);
    bw_vbr(w, n, 6u);
    for (uint32_t i = 0; i < n; i++) bw_vbr(w, s[i], 6u);
}

/* Abbreviation definitions used by the real identification block shape:
 *   ab 4: [literal 1][array char6]   (nops=3)
 *   ab 5: [literal 2][vbr6]          (nops=2) */
static void bw_def_lit_char6_array(bw_t *w, unsigned width, uint64_t lit)
{
    bw_put(w, 2u, width);       /* DEFINE_ABBREV */
    bw_vbr(w, 3u, 5u);          /* nops: code + array + element */
    bw_put(w, 1u, 1u); bw_vbr(w, lit, 8u);
    bw_put(w, 0u, 1u); bw_put(w, 3u, 3u);  /* array */
    bw_put(w, 0u, 1u); bw_put(w, 4u, 3u);  /* char6 element */
}
static void bw_def_lit_vbr(bw_t *w, unsigned width, uint64_t lit, unsigned vbr_w)
{
    bw_put(w, 2u, width);
    bw_vbr(w, 2u, 5u);
    bw_put(w, 1u, 1u); bw_vbr(w, lit, 8u);
    bw_put(w, 0u, 1u); bw_put(w, 2u, 3u); bw_vbr(w, vbr_w, 5u);
}
static void bw_def_lit_blob(bw_t *w, unsigned width, uint64_t lit)
{
    bw_put(w, 2u, width);
    bw_vbr(w, 2u, 5u);
    bw_put(w, 1u, 1u); bw_vbr(w, lit, 8u);
    bw_put(w, 0u, 1u); bw_put(w, 5u, 3u);  /* blob */
}

/* Real-corpus block 13 wire shape: width 5, two local abbreviations, empty
 * char6 STRING array record (ab 4) and EPOCH [0] record (ab 5). */
static void emit_ident_real(bw_t *w)
{
    blk_t b = bw_begin_block(w, 2u, 13u, 5u);
    bw_def_lit_char6_array(w, 5u, 1u);
    bw_def_lit_vbr(w, 5u, 2u, 6u);
    bw_put(w, 4u, 5u); bw_vbr(w, 0u, 6u);  /* STRING, empty char6 array */
    bw_put(w, 5u, 5u); bw_vbr(w, 0u, 6u);  /* EPOCH [0] */
    bw_end_block(w, b);
}

/* Identification variants for negative and producer-string coverage. */
static void emit_ident_variant(bw_t *w, int mode)
{
    /* mode: 0 valid empty records; 1 valid nonempty producer; 2 duplicate
     * STRING; 3 duplicate EPOCH; 4 unknown record code; 5 nonzero epoch;
     * 6 epoch wrong arity; 7 STRING blob payload; 8 STRING bad NUL char;
     * 9 STRING bad >0x7f char; 10 EPOCH blob payload; 11 huge array length;
     * 12 fake oversized block length; 13 nested subblock */
    blk_t b = bw_begin_block(w, 2u, 13u, 5u);
    if (mode == 12) {
        uint64_t e[1] = { 0u };
        bw_rec(w, 5u, 2u, e, 1u);
        bw_end_block_fake_len(w, b, 4000u);
        return;
    }
    if (mode == 14) {
        /* local abbreviation id 4 referenced without any definition */
        bw_put(w, 4u, 5u);
        bw_end_block(w, b);
        return;
    }
    if (mode == 15) {
        /* malformed DEFINE_ABBREV with zero operands */
        bw_put(w, 2u, 5u);
        bw_vbr(w, 0u, 5u);
        bw_end_block(w, b);
        return;
    }
    if (mode == 7) {
        bw_def_lit_blob(w, 5u, 1u);
        bw_put(w, 4u, 5u); bw_vbr(w, 3u, 6u); bw_align32(w);
        bw_put(w, 'x', 8u); bw_put(w, 'y', 8u); bw_put(w, 'z', 8u); bw_put(w, 0u, 8u);
        bw_align32(w);
        uint64_t e[1] = { 0u };
        bw_rec(w, 5u, 2u, e, 1u);
        bw_end_block(w, b);
        return;
    }
    if (mode == 10) {
        bw_def_lit_blob(w, 5u, 2u);
        bw_rec(w, 5u, 1u, NULL, 0u);
        bw_put(w, 4u, 5u); bw_vbr(w, 2u, 6u); bw_align32(w);
        bw_put(w, 0u, 8u); bw_put(w, 0u, 8u); bw_put(w, 0u, 8u); bw_put(w, 0u, 8u);
        bw_align32(w);
        bw_end_block(w, b);
        return;
    }
    if (mode == 11) {
        bw_def_lit_char6_array(w, 5u, 1u);
        bw_put(w, 4u, 5u); bw_vbr(w, 65u, 6u);
        uint64_t e[1] = { 0u };
        bw_rec(w, 5u, 2u, e, 1u);
        bw_end_block(w, b);
        return;
    }
    if (mode == 13) {
        uint64_t e[1] = { 0u };
        bw_rec(w, 5u, 2u, e, 1u);
        blk_t child = bw_begin_block(w, 5u, 17u, 2u);
        bw_end_block(w, child);
        bw_end_block(w, b);
        return;
    }
    if (mode == 1 || mode == 8 || mode == 9) {
        const char *s = "producer";
        if (mode == 1) {
            bw_rec_chars(w, 5u, 1u, s);
        } else {
            uint8_t bad[3] = { 'a', (mode == 8) ? 0u : 0x80u, 'b' };
            bw_rec_chars_n(w, 5u, 1u, bad, 3u);
        }
        uint64_t e[1] = { 0u };
        bw_rec(w, 5u, 2u, e, 1u);
    } else if (mode == 2) {
        bw_rec_chars(w, 5u, 1u, "a");
        bw_rec_chars(w, 5u, 1u, "b");
        uint64_t e[1] = { 0u };
        bw_rec(w, 5u, 2u, e, 1u);
    } else if (mode == 3) {
        bw_rec_chars(w, 5u, 1u, "");
        uint64_t e[1] = { 0u };
        bw_rec(w, 5u, 2u, e, 1u);
        bw_rec(w, 5u, 2u, e, 1u);
    } else if (mode == 4) {
        bw_rec_chars(w, 5u, 1u, "");
        uint64_t unk[1] = { 0u };
        bw_rec(w, 5u, 3u, unk, 1u);
        uint64_t e[1] = { 0u };
        bw_rec(w, 5u, 2u, e, 1u);
    } else if (mode == 5) {
        bw_rec_chars(w, 5u, 1u, "");
        uint64_t e[1] = { 1u };
        bw_rec(w, 5u, 2u, e, 1u);
    } else if (mode == 6) {
        bw_rec_chars(w, 5u, 1u, "");
        bw_rec(w, 5u, 2u, NULL, 0u);
    } else {
        bw_rec_chars(w, 5u, 1u, "");
        uint64_t e[1] = { 0u };
        bw_rec(w, 5u, 2u, e, 1u);
    }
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

static void emit_symtab_block(bw_t *w, int mode)
{
    /* mode: 0 valid blob; 1 empty block; 2 wrong record code; 3 empty blob;
     * 4 duplicate blob record; 5 nested block; 6 fake oversized block len */
    blk_t b = bw_begin_block(w, 2u, 25u, 3u);
    if (mode == 1) {
        bw_end_block(w, b);
        return;
    }
    if (mode == 2) {
        uint64_t z[1] = { 0u };
        bw_rec(w, 3u, 2u, z, 1u);
        bw_end_block(w, b);
        return;
    }
    if (mode == 5) {
        blk_t child = bw_begin_block(w, 3u, 17u, 2u);
        bw_end_block(w, child);
        bw_end_block(w, b);
        return;
    }
    if (mode == 6) {
        bw_def_lit_blob(w, 3u, 1u);
        bw_put(w, 4u, 3u);
        bw_vbr(w, 4u, 6u);
        bw_align32(w);
        bw_put(w, 0u, 32u);
        bw_end_block_fake_len(w, b, 4000u);
        return;
    }
    bw_def_lit_blob(w, 3u, 1u);
    const uint32_t n = (mode == 3) ? 0u : 8u;
    bw_put(w, 4u, 3u);
    bw_vbr(w, n, 6u);
    bw_align32(w);
    for (uint32_t i = 0; i < n; i++) bw_put(w, (uint8_t)(0x10u + i), 8u);
    bw_align32(w);
    if (mode == 4) {
        bw_put(w, 4u, 3u);
        bw_vbr(w, 4u, 6u);
        bw_align32(w);
        bw_put(w, 0xA5A5A5A5u, 32u);
        bw_align32(w);
    }
    bw_end_block(w, b);
}

static void emit_sync_scope_block(bw_t *w, int mode)
{
    /* mode: 0 valid two names ("singlethread", ""); 1 empty block;
     * 2 wrong record code; 3 blob payload; 4 bad char 0; 5 bad char 0x80;
     * 6 valid single empty-name record */
    blk_t b = bw_begin_block(w, 2u, 26u, 3u);
    if (mode == 1) {
        bw_end_block(w, b);
        return;
    }
    if (mode == 2) {
        uint64_t z[1] = { 0u };
        bw_rec(w, 3u, 2u, z, 1u);
        bw_end_block(w, b);
        return;
    }
    if (mode == 3) {
        bw_def_lit_blob(w, 3u, 1u);
        bw_put(w, 4u, 3u);
        bw_vbr(w, 4u, 6u);
        bw_align32(w);
        bw_put(w, 0u, 32u);
        bw_align32(w);
        bw_end_block(w, b);
        return;
    }
    if (mode == 4 || mode == 5) {
        uint8_t bad[2] = { (mode == 4) ? 0u : 0x80u, 'x' };
        bw_rec_chars_n(w, 3u, 1u, bad, 2u);
        bw_end_block(w, b);
        return;
    }
    if (mode == 6) {
        bw_rec_chars(w, 3u, 1u, "");
        bw_end_block(w, b);
        return;
    }
    bw_rec_chars(w, 3u, 1u, "singlethread");
    bw_rec_chars(w, 3u, 1u, "");
    bw_end_block(w, b);
}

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

static void emit_metadata_block(bw_t *w)
{
    blk_t b = bw_begin_block(w, 2u, 15u, 2u);
    bw_rec_chars(w, 2u, 1u, "air.arg_type_name");
    bw_rec_chars(w, 2u, 1u, "uint");
    bw_rec_chars(w, 2u, 1u, "air.arg_name");
    bw_rec_chars(w, 2u, 1u, "x");
    uint64_t v0[2] = { 2u, 1u };
    bw_rec(w, 2u, 2u, v0, 2u);            /* md4: i32 const 0 */
    uint64_t v1[2] = { 1u, 0u };
    bw_rec(w, 2u, 2u, v1, 2u);            /* md5: ptr @kernel */
    uint64_t arg[5] = { 5u, 1u, 2u, 3u, 4u };
    bw_rec(w, 2u, 3u, arg, 5u);           /* md6: arg descriptor */
    uint64_t in[1] = { 7u };
    bw_rec(w, 2u, 3u, in, 1u);            /* md7: inputs */
    bw_rec(w, 2u, 3u, NULL, 0u);          /* md8: outputs */
    uint64_t entry[3] = { 6u, 9u, 8u };
    bw_rec(w, 2u, 3u, entry, 3u);         /* md9: entry node */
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

typedef struct {
    int ident_mode; /* 0 none, 1 real, 2 after module, 3 duplicate */
    int ident_variant;
    int symtab_mode; /* 0 none, 1 valid, 2 nested in module */
    int symtab_variant;
    int sync_mode;   /* 0 none, 1 inside module, 2 top-level */
    int sync_variant;
} fixture_t;

static void build_fixture(bw_t *w, const fixture_t *f)
{
    bw_init(w);
    bw_raw_magic(w);
    if (f->ident_mode == 1 || f->ident_mode == 3) {
        if (f->ident_variant >= 0) emit_ident_variant(w, f->ident_variant);
        else emit_ident_real(w);
    }
    if (f->ident_mode == 3) {
        if (f->ident_variant >= 0) emit_ident_variant(w, f->ident_variant);
        else emit_ident_real(w);
    }
    blk_t mod = bw_begin_block(w, 2u, 8u, 2u);
    uint64_t v[1] = { 2u };
    bw_rec(w, 2u, 1u, v, 1u);
    bw_rec_chars(w, 2u, 2u, "air64-apple-macosx15.0.0");
    emit_type_block(w);
    uint64_t fn[19];
    memset(fn, 0, sizeof fn);
    fn[1] = 6u; /* name "kernel" */
    fn[2] = 3u; /* i32(i32) */
    bw_rec(w, 2u, 8u, fn, 19u);
    {
        blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
        uint64_t ty = 2u;
        bw_rec(w, 2u, 1u, &ty, 1u);
        uint64_t zero = 0u;
        bw_rec(w, 2u, 4u, &zero, 1u);
        bw_end_block(w, cb);
    }
    emit_metadata_block(w);
    if (f->symtab_mode == 2) {
        if (f->symtab_variant >= 0) emit_symtab_block(w, f->symtab_variant);
        else emit_symtab_block(w, 0);
    }
    if (f->sync_mode == 1) {
        if (f->sync_variant >= 0) emit_sync_scope_block(w, f->sync_variant);
        else emit_sync_scope_block(w, 0);
    }
    emit_function_block(w);
    bw_end_block(w, mod);
    if (f->ident_mode == 2) {
        if (f->ident_variant >= 0) emit_ident_variant(w, f->ident_variant);
        else emit_ident_real(w);
    }
    if (f->symtab_mode == 1) {
        if (f->symtab_variant >= 0) emit_symtab_block(w, f->symtab_variant);
        else emit_symtab_block(w, 0);
    }
    if (f->sync_mode == 2) {
        if (f->sync_variant >= 0) emit_sync_scope_block(w, f->sync_variant);
        else emit_sync_scope_block(w, 0);
    }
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

static int decode_fixture(const fixture_t *f, nvmtl_air_decode_info_t *info,
                          nvmtl_air_sem_module_t *mod,
                          nvmtl_air_decode_error_t *err)
{
    bw_t w;
    build_fixture(&w, f);
    memset(info, 0, sizeof *info);
    memset(mod, 0, sizeof *mod);
    memset(err, 0, sizeof *err);
    /* decode exactly the written bytes (word-rounded block bodies) */
    return nvmtl_air_decode_semantic(w.buf, w.bit / 8u, info, mod, err);
}

static void expect_fail(const fixture_t *f, int status, uint32_t block,
                        uint32_t record, const char *label)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    const int rc = decode_fixture(f, &info, &mod, &err);
    g_checks++;
    if (rc != status) {
        fprintf(stderr, "FAIL %s: status %d != %d\n", label, rc, status);
        g_failures++;
    }
    if (status != NVMTL_AIR_DECODE_OK) {
        g_checks++;
        if (err.status != status || err.block_id != block ||
            (record != UINT32_MAX && err.record_code != record)) {
            fprintf(stderr,
                    "FAIL %s: diag status=%d block=%u record=%u (want %d/%u/%u)\n",
                    label, (int)err.status, (unsigned)err.block_id,
                    (unsigned)err.record_code, status, (unsigned)block,
                    (unsigned)record);
            g_failures++;
        }
    }
}

static void check_ok_text(const fixture_t *f, const char *label,
                          uint32_t blocks_delta, uint32_t records_delta)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_sem_module_t mod;
    nvmtl_air_decode_error_t err;
    char text[4096];
    size_t len = 0;
    memset(text, 0, sizeof text);
    const int rc = decode_fixture(f, &info, &mod, &err);
    g_checks++;
    if (rc != NVMTL_AIR_DECODE_OK) {
        fprintf(stderr, "FAIL %s: rc=%d block=%u record=%u\n", label, rc,
                (unsigned)err.block_id, (unsigned)err.record_code);
        g_failures++;
        return;
    }
    CHECK_EQ(nvmtl_air_decode_to_text(&mod, text, sizeof text, &len, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK(strcmp(text, expected_text) == 0);
    if (blocks_delta == 0 && records_delta == 0) {
        CHECK(info.blocks_total >= 7u);
    } else {
        nvmtl_air_decode_info_t bi;
        nvmtl_air_sem_module_t bm;
        nvmtl_air_decode_error_t be;
        fixture_t base;
        memset(&base, 0, sizeof base);
        base.ident_variant = base.symtab_variant = base.sync_variant = -1;
        CHECK_EQ(decode_fixture(&base, &bi, &bm, &be), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(info.blocks_total, bi.blocks_total + blocks_delta);
        CHECK_EQ(info.records_seen, bi.records_seen + records_delta);
    }
}

static void test_positive(void)
{
    fixture_t f;
    memset(&f, 0, sizeof f);
    f.ident_variant = f.symtab_variant = f.sync_variant = -1;
    check_ok_text(&f, "base minimal", 0u, 0u);

    /* Real-corpus block 13 wire shape alone (empty producer, epoch 0). */
    f.ident_mode = 1;
    check_ok_text(&f, "real identification block", 1u, 2u);

    /* Non-empty producer string as scalar char operands. */
    f.ident_mode = 1; f.ident_variant = 1;
    check_ok_text(&f, "identification string", 1u, 2u);

    /* Adjacent container blocks: top-level SYMTAB blob + module sync scopes. */
    f.ident_mode = 0; f.ident_variant = -1;
    f.symtab_mode = 1; f.symtab_variant = 0;
    check_ok_text(&f, "symtab blob", 1u, 1u);

    f.symtab_mode = 0;
    f.sync_mode = 1; f.sync_variant = 0;
    check_ok_text(&f, "sync scope names", 1u, 2u);

    f.sync_variant = 6; /* only the empty system-scope name record */
    check_ok_text(&f, "sync scope empty name", 1u, 1u);

    /* All three together must not change semantic text. */
    memset(&f, 0, sizeof f);
    f.ident_variant = f.symtab_variant = f.sync_variant = -1;
    f.ident_mode = 1; f.symtab_mode = 1; f.sync_mode = 1;
    check_ok_text(&f, "all container metadata", 3u, 5u);
}

static void test_negative(void)
{
    fixture_t f;
    memset(&f, 0, sizeof f);
    f.ident_variant = f.symtab_variant = f.sync_variant = -1;

    /* Truncated input inside the identification block header/body. */
    {
        fixture_t t;
        memset(&t, 0, sizeof t);
        t.ident_variant = t.symtab_variant = t.sync_variant = -1;
        t.ident_mode = 1;
        bw_t w;
        build_fixture(&w, &t);
        nvmtl_air_decode_info_t info;
        nvmtl_air_sem_module_t m;
        nvmtl_air_decode_error_t err;
        /* 6 bytes: raw magic + partial identification block header */
        memset(&info, 0, sizeof info); memset(&m, 0, sizeof m); memset(&err, 0, sizeof err);
        CHECK_EQ(nvmtl_air_decode_semantic(w.buf, 6u, &info, &m, &err),
                 NVMTL_AIR_DECODE_ERR_TRUNCATED);
        CHECK_EQ(err.block_id, NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID);
        /* cut the identification body mid-word (20 < declared block end) */
        memset(&info, 0, sizeof info); memset(&m, 0, sizeof m); memset(&err, 0, sizeof err);
        CHECK_EQ(nvmtl_air_decode_semantic(w.buf, 20u, &info, &m, &err),
                 NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH);
    }

    /* identification block negative cases */
    f.ident_mode = 2;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, 13u, UINT32_MAX,
                "identification after module");
    f.ident_mode = 3;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_MALFORMED, 13u, UINT32_MAX,
                "duplicate identification block");

    static const struct { int variant; int status; uint32_t block; uint32_t record; const char *name; } iv[] = {
        { 2, NVMTL_AIR_DECODE_ERR_MALFORMED, 13u, 1u, "duplicate identification string" },
        { 3, NVMTL_AIR_DECODE_ERR_MALFORMED, 13u, 2u, "duplicate identification epoch" },
        { 4, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, 13u, 3u, "unknown identification record" },
        { 5, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_VERSION, 13u, 2u, "nonzero identification epoch" },
        { 6, NVMTL_AIR_DECODE_ERR_MALFORMED, 13u, 2u, "short identification epoch" },
        { 7, NVMTL_AIR_DECODE_ERR_MALFORMED, 13u, 1u, "blob identification string" },
        { 8, NVMTL_AIR_DECODE_ERR_MALFORMED, 13u, 1u, "NUL identification string char" },
        { 9, NVMTL_AIR_DECODE_ERR_MALFORMED, 13u, 1u, "non-ASCII identification string char" },
        { 10, NVMTL_AIR_DECODE_ERR_MALFORMED, 13u, 2u, "blob identification epoch" },
        { 11, NVMTL_AIR_DECODE_ERR_RECORD_LIMIT, 13u, 1u, "huge identification string array" },
        { 12, NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH, NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID, UINT32_MAX, "oversized identification block length" },
        { 13, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK, 17u, UINT32_MAX, "nested identification subblock" },
        { 14, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_ABBREV, 13u, UINT32_MAX, "undefined identification abbreviation" },
        { 15, NVMTL_AIR_DECODE_ERR_BAD_ABBREV, 13u, UINT32_MAX, "malformed identification abbreviation" },
    };
    memset(&f, 0, sizeof f);
    f.ident_variant = f.symtab_variant = f.sync_variant = -1;
    f.ident_mode = 1;
    for (size_t i = 0; i < sizeof iv / sizeof iv[0]; i++) {
        f.ident_variant = iv[i].variant;
        expect_fail(&f, iv[i].status, iv[i].block, iv[i].record, iv[i].name);
    }

    /* SYMTAB negative cases */
    memset(&f, 0, sizeof f);
    f.ident_variant = f.symtab_variant = f.sync_variant = -1;
    f.symtab_mode = 1;
    static const struct { int variant; int status; uint32_t block; uint32_t record; const char *name; } sv[] = {
        { 1, NVMTL_AIR_DECODE_ERR_MALFORMED, 25u, UINT32_MAX, "empty symtab block" },
        { 2, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, 25u, 2u, "unknown symtab record" },
        { 3, NVMTL_AIR_DECODE_ERR_MALFORMED, 25u, 1u, "empty symtab blob" },
        { 4, NVMTL_AIR_DECODE_ERR_MALFORMED, 25u, 1u, "duplicate symtab blob" },
        { 5, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK, 17u, UINT32_MAX, "nested symtab subblock" },
        { 6, NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH, NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID, UINT32_MAX, "oversized symtab block length" },
    };
    for (size_t i = 0; i < sizeof sv / sizeof sv[0]; i++) {
        f.symtab_variant = sv[i].variant;
        expect_fail(&f, sv[i].status, sv[i].block, sv[i].record, sv[i].name);
    }
    /* duplicate top-level symtab block */
    memset(&f, 0, sizeof f);
    f.ident_variant = f.symtab_variant = f.sync_variant = -1;
    {
        bw_t w;
        bw_init(&w);
        bw_raw_magic(&w);
        blk_t mod = bw_begin_block(&w, 2u, 8u, 2u);
        uint64_t v[1] = { 2u };
        bw_rec(&w, 2u, 1u, v, 1u);
        bw_rec_chars(&w, 2u, 2u, "air64-apple-macosx15.0.0");
        emit_type_block(&w);
        uint64_t fn[19];
        memset(fn, 0, sizeof fn);
        fn[1] = 6u; fn[2] = 3u;
        bw_rec(&w, 2u, 8u, fn, 19u);
        {
            blk_t cb = bw_begin_block(&w, 2u, 11u, 2u);
            uint64_t ty = 2u;
            bw_rec(&w, 2u, 1u, &ty, 1u);
            uint64_t zero = 0u;
            bw_rec(&w, 2u, 4u, &zero, 1u);
            bw_end_block(&w, cb);
        }
        emit_metadata_block(&w);
        emit_function_block(&w);
        bw_end_block(&w, mod);
        emit_symtab_block(&w, 0);
        emit_symtab_block(&w, 0);
        emit_strtab_block(&w, "kernel");
        nvmtl_air_decode_info_t info;
        nvmtl_air_sem_module_t m;
        nvmtl_air_decode_error_t err;
        memset(&info, 0, sizeof info); memset(&m, 0, sizeof m); memset(&err, 0, sizeof err);
        CHECK_EQ(nvmtl_air_decode_semantic(w.buf, w.bit / 8u, &info, &m, &err),
                 NVMTL_AIR_DECODE_ERR_MALFORMED);
        CHECK_EQ(err.block_id, 25u);
    }

    /* nested symtab inside module is refused */
    memset(&f, 0, sizeof f);
    f.ident_variant = f.symtab_variant = f.sync_variant = -1;
    f.symtab_mode = 2;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK, 25u, UINT32_MAX,
                "symtab nested inside module");

    /* SYNC_SCOPE_NAMES negative cases */
    memset(&f, 0, sizeof f);
    f.ident_variant = f.symtab_variant = f.sync_variant = -1;
    f.sync_mode = 1;
    static const struct { int variant; int status; uint32_t block; uint32_t record; const char *name; } yv[] = {
        { 1, NVMTL_AIR_DECODE_ERR_MALFORMED, 26u, UINT32_MAX, "empty sync scope block" },
        { 2, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, 26u, 2u, "unknown sync scope record" },
        { 3, NVMTL_AIR_DECODE_ERR_MALFORMED, 26u, 1u, "blob sync scope name" },
        { 4, NVMTL_AIR_DECODE_ERR_MALFORMED, 26u, 1u, "NUL sync scope char" },
        { 5, NVMTL_AIR_DECODE_ERR_MALFORMED, 26u, 1u, "non-ASCII sync scope char" },
    };
    for (size_t i = 0; i < sizeof yv / sizeof yv[0]; i++) {
        f.sync_variant = yv[i].variant;
        expect_fail(&f, yv[i].status, yv[i].block, yv[i].record, yv[i].name);
    }
    /* duplicate sync scope block */
    memset(&f, 0, sizeof f);
    f.ident_variant = f.symtab_variant = f.sync_variant = -1;
    {
        bw_t w;
        bw_init(&w);
        bw_raw_magic(&w);
        blk_t mod = bw_begin_block(&w, 2u, 8u, 2u);
        uint64_t v[1] = { 2u };
        bw_rec(&w, 2u, 1u, v, 1u);
        bw_rec_chars(&w, 2u, 2u, "air64-apple-macosx15.0.0");
        emit_type_block(&w);
        uint64_t fn[19];
        memset(fn, 0, sizeof fn);
        fn[1] = 6u; fn[2] = 3u;
        bw_rec(&w, 2u, 8u, fn, 19u);
        {
            blk_t cb = bw_begin_block(&w, 2u, 11u, 2u);
            uint64_t ty = 2u;
            bw_rec(&w, 2u, 1u, &ty, 1u);
            uint64_t zero = 0u;
            bw_rec(&w, 2u, 4u, &zero, 1u);
            bw_end_block(&w, cb);
        }
        emit_metadata_block(&w);
        emit_sync_scope_block(&w, 0);
        emit_sync_scope_block(&w, 0);
        emit_function_block(&w);
        bw_end_block(&w, mod);
        emit_strtab_block(&w, "kernel");
        nvmtl_air_decode_info_t info;
        nvmtl_air_sem_module_t m;
        nvmtl_air_decode_error_t err;
        memset(&info, 0, sizeof info); memset(&m, 0, sizeof m); memset(&err, 0, sizeof err);
        CHECK_EQ(nvmtl_air_decode_semantic(w.buf, w.bit / 8u, &info, &m, &err),
                 NVMTL_AIR_DECODE_ERR_MALFORMED);
        CHECK_EQ(err.block_id, 26u);
    }
    f.sync_mode = 2;
    expect_fail(&f, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK, 26u, UINT32_MAX,
                "sync scope top-level");
}

static void test_scan_boundary(void)
{
    /* The structural scan API keeps its documented fail-closed boundary. */
    fixture_t f;
    memset(&f, 0, sizeof f);
    f.ident_variant = f.symtab_variant = f.sync_variant = -1;
    f.ident_mode = 1;
    bw_t w;
    build_fixture(&w, &f);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    memset(&info, 0, sizeof info);
    memset(&err, 0, sizeof err);
    CHECK_EQ(nvmtl_air_decode_scan(w.buf, w.bit / 8u, &info, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD);
    CHECK_EQ(err.block_id, 13u);
    CHECK_EQ(err.record_code, 1u);
}

int main(void)
{
    test_positive();
    test_negative();
    test_scan_boundary();
    if (g_failures) {
        fprintf(stderr, "test_item336_air_block13: %d failure(s) in %d checks\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_item336_air_block13: OK (%d checks; original hand-authored fixtures; CPU-only)\n",
           g_checks);
    return 0;
}
