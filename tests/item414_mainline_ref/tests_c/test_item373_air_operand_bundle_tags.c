/*
 * NullArc - Item 373 AIR OPERAND_BUNDLE_TAGS (block 21 record 1) bounded
 * declaration-table tests (relative to the combined Item 370 + Item 371 tree).
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hand-authored LLVM bitstream fixtures (no LLVM code or tools). Covers the
 * measured 8-tag module-level declaration table (ids 0..7, lengths 5..22),
 * declaration-vs-use refusal (block 12 record 55), illegal bytes, duplicate
 * and reordered tags, wrong scope/order, length/count/reader overflow,
 * truncation with no partial publication, and combined named metadata +
 * GLOBALVAR exact-pointer round-trip with block 21 present.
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

static const char *const kRequired4[4] = {
    "air.arg_type_name", "uint", "air.arg_name", "x"
};

typedef struct {
    uint32_t nglobals;
    uint32_t meta_tyid;
    uint32_t meta_vid;
    uint32_t meta_nops;
    int const_mode;             /* 0 legal; 1 wrong init type; 2 undef; 3 poison */
    int g0_init_field;          /* -1 default */
    int g0_addrspace;           /* -1 default 2 */
    int g0_record_count;        /* 18 default, 8 abbreviated */
    int indexed;                /* 1 default */
    int corrupt_span;
    int corrupt_delta;
    int unclosed_index;         /* record 38 without record 39 / tail */
    const char *entry_name;
    uint32_t extra_node_nops;   /* 0 or node operand count */
    uint32_t dangling_node_id;  /* 0 or a dangling metadata ID operand */
    /* Item 373 block 21 options. */
    int ob_mode;                /* 1 emit block 21 (default), 0 absent */
    int ob_where;               /* 0 canonical after metadata; 1 before metadata;
                                   2 inside function; 3 top-level after module;
                                   4 duplicate after metadata */
    uint32_t ob_count;          /* number of tag records (default 8) */
    const char *ob_names[12];   /* optional per-record tag names */
    uint32_t ob_code;           /* record code override (default 1) */
    uint32_t ob_custom_at;      /* UINT32_MAX none; index for raw custom record */
    uint64_t ob_custom_ops[80];
    uint32_t ob_custom_len;
    int ob_payload_array;       /* 1 emit custom record via array abbrev */
    uint32_t ob_huge_nops;      /* >0 emit raw record with this nops count */
    int ob_use_record;          /* 1 emit block 12 record 55 use after table */
    uint32_t ob_use_tag;        /* tag id for the use record */
} gvspec_t;

static void gvspec_init(gvspec_t *s)
{
    memset(s, 0, sizeof *s);
    s->nglobals = 1u;
    s->meta_tyid = 6u;          /* ptr addrspace(2) to [4 x i32] (type 5) */
    s->meta_vid = 0u;           /* global 0 module value id */
    s->meta_nops = 2u;
    s->const_mode = 0;
    s->g0_init_field = -1;
    s->g0_addrspace = -1;
    s->g0_record_count = 18;
    s->indexed = 1;
    s->entry_name = "air.kernel";
    s->ob_mode = 1;
    s->ob_where = 0;
    s->ob_count = 8u;
    s->ob_code = 1u;
    s->ob_custom_at = UINT32_MAX;
}

static void emit_type_block_gv(bw_t *w)
{
    blk_t b = bw_begin_block(w, 2u, 17u, 2u);
    uint64_t ne[1] = { 10u };
    bw_rec(w, 2u, 1u, ne, 1u);
    bw_rec(w, 2u, 2u, NULL, 0u);                /* 0: void */
    uint64_t opaque_as1[1] = { 1u };
    bw_rec(w, 2u, 25u, opaque_as1, 1u);         /* 1: opaque ptr addrspace(1) */
    uint64_t iw[1] = { 32u };
    bw_rec(w, 2u, 7u, iw, 1u);                  /* 2: i32 */
    uint64_t fn[3] = { 0u, 2u, 2u };
    bw_rec(w, 2u, 21u, fn, 3u);                 /* 3: i32(i32) */
    uint64_t vfn[3] = { 0u, 0u, 2u };
    bw_rec(w, 2u, 21u, vfn, 3u);                /* 4: void(i32) */
    uint64_t aty[2] = { 4u, 2u };
    bw_rec(w, 2u, 11u, aty, 2u);                /* 5: [4 x i32] storage type */
    uint64_t ptr_as2[2] = { 5u, 2u };
    bw_rec(w, 2u, 8u, ptr_as2, 2u);             /* 6: ptr addrspace(2) -> 5 */
    uint64_t ptr_as0[2] = { 5u, 0u };
    bw_rec(w, 2u, 8u, ptr_as0, 2u);             /* 7: ptr addrspace(0) -> 5 */
    uint64_t ptr_i32[2] = { 2u, 2u };
    bw_rec(w, 2u, 8u, ptr_i32, 2u);             /* 8: ptr addrspace(2) -> 2 */
    uint64_t opaque_as2[1] = { 2u };
    bw_rec(w, 2u, 25u, opaque_as2, 1u);         /* 9: opaque ptr addrspace(2) */
    bw_end_block(w, b);
}

static void emit_global_record(bw_t *w, uint64_t name_off, uint64_t name_len,
                               uint64_t storage, uint64_t addrspace,
                               uint64_t is_const, uint64_t init_field,
                               uint32_t count)
{
    uint64_t o[18];
    memset(o, 0, sizeof o);
    o[0] = name_off;
    o[1] = name_len;
    o[2] = storage;
    o[3] = (addrspace << 2) | 2u | (is_const & 1u);
    o[4] = init_field;
    o[5] = 3u;          /* internal linkage */
    o[6] = 4u;          /* alignment code 4 -> 8 */
    o[7] = 0u;
    o[15] = 1u;         /* full-form writer flag */
    o[16] = 8u;         /* table end inside "kernelgx" STRTAB */
    bw_rec(w, 2u, 7u, o, count);
}

static void emit_function_record_gv(bw_t *w)
{
    uint64_t fn[19];
    memset(fn, 0, sizeof fn);
    fn[0] = 0u;         /* "kernel" at STRTAB offset 0 */
    fn[1] = 6u;
    fn[2] = 3u;         /* type 3 = i32(i32) */
    bw_rec(w, 2u, 8u, fn, 19u);
}

static void emit_constants_block_gv(bw_t *w, int const_mode)
{
    blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
    uint64_t ty_i32[1] = { 2u };
    bw_rec(w, 2u, 1u, ty_i32, 1u);              /* SETTYPE i32 */
    uint64_t zero = 0u;
    bw_rec(w, 2u, 4u, &zero, 1u);               /* INTEGER 0 (arg index const) */
    if (const_mode == 0 || const_mode == 2 || const_mode == 3) {
        uint64_t ty_arr[1] = { 5u };
        bw_rec(w, 2u, 1u, ty_arr, 1u);          /* SETTYPE [4 x i32] */
        if (const_mode == 0) {
            bw_rec(w, 2u, 2u, NULL, 0u);        /* zeroinitializer */
        } else if (const_mode == 2) {
            bw_rec(w, 2u, 3u, NULL, 0u);        /* UNDEF (non-executable) */
        } else {
            bw_rec(w, 2u, 26u, NULL, 0u);       /* POISON (non-executable) */
        }
    }
    bw_end_block(w, cb);
}

static void emit_function_block_gv(bw_t *w)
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

static void emit_strtab_gv(bw_t *w)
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

static size_t g_ob_start_bit = 0u;
static size_t g_ob_end_bit = 0u;
static const char *const kObTags[8] = {
    "deopt", "funclet", "gc-transition", "cfguardtarget",
    "preallocated", "gc-live", "clang.arc.attachedcall", "ptrauth"
};

static void bw_def_ob_array(bw_t *w)
{
    bw_put(w, 2u, 3u);                 /* DEFINE_ABBREV (width 3) */
    bw_vbr(w, 3u, 5u);
    bw_put(w, 1u, 1u); bw_vbr(w, 1u, 8u);       /* literal code 1 */
    bw_put(w, 0u, 1u); bw_put(w, 3u, 3u);       /* ARRAY payload */
    bw_put(w, 0u, 1u); bw_put(w, 2u, 3u); bw_vbr(w, 6u, 5u);
}
static void bw_emit_ob_array(bw_t *w, const uint64_t *ops, uint32_t n)
{
    bw_put(w, 4u, 3u);                 /* local abbrev id 4 */
    bw_vbr(w, n, 6u);
    for (uint32_t i = 0; i < n; i++) bw_vbr(w, ops[i], 6u);
}

static void emit_ob_block(bw_t *w, const gvspec_t *sp)
{
    if (!sp->ob_mode) return;
    g_ob_start_bit = w->bit;
    blk_t b = bw_begin_block(w, 2u, 21u, 3u);
    if (sp->ob_payload_array) {
        bw_def_ob_array(w);
        bw_emit_ob_array(w, sp->ob_custom_ops, sp->ob_custom_len);
    } else if (sp->ob_custom_at != UINT32_MAX) {
        for (uint32_t i = 0; i < sp->ob_count; i++) {
            if (i == sp->ob_custom_at) {
                bw_rec(w, 3u, sp->ob_code,
                       sp->ob_custom_ops, sp->ob_custom_len);
            } else {
                const char *nm = (i < 12u && sp->ob_names[i])
                    ? sp->ob_names[i] : (i < 8u ? kObTags[i] : "deopt");
                bw_rec_chars(w, 3u, 1u, nm);
            }
        }
    } else if (sp->ob_huge_nops) {
        bw_put(w, 3u, 3u);
        bw_vbr(w, 1u, 6u);
        bw_vbr(w, sp->ob_huge_nops, 6u);
        for (uint32_t i = 0; i < 4u; i++) bw_vbr(w, 0u, 6u);
    } else {
        for (uint32_t i = 0; i < sp->ob_count; i++) {
            const char *nm = (i < 12u && sp->ob_names[i])
                ? sp->ob_names[i] : (i < 8u ? kObTags[i] : "deopt");
            bw_rec_chars(w, 3u, sp->ob_code, nm);
        }
    }
    bw_end_block(w, b);
    g_ob_end_bit = w->bit;
}

static void emit_function_block_ob_use(bw_t *w, const gvspec_t *sp)
{
    blk_t b = bw_begin_block(w, 2u, 12u, 2u);
    uint64_t nb = 1u;
    bw_rec(w, 2u, 1u, &nb, 1u);
    uint64_t ub[2] = { (uint64_t)sp->ob_use_tag, 1u };
    bw_rec(w, 2u, 55u, ub, 2u);
    bw_end_block(w, b);
}

/* Build the GLOBALVAR metadata module fixture. Values layout:
 *   [0..nglobals-1] globals, [nglobals] function,
 *   [nglobals+1] INTEGER i32 0, [nglobals+2] storage-type initializer const. */
static void build_gv_fixture(bw_t *w, const gvspec_t *sp, size_t *r38_bit,
                             size_t *r39_bit, size_t *name_bit, size_t *gv_bit)
{
    bw_init(w);
    bw_raw_magic(w);
    blk_t mod = bw_begin_block(w, 2u, 8u, 2u);
    uint64_t ver[1] = { 2u };
    bw_rec(w, 2u, 1u, ver, 1u);
    bw_rec_chars(w, 2u, 2u, "air64-apple-macosx15.0.0");
    emit_type_block_gv(w);
    const uint32_t ng = sp->nglobals ? sp->nglobals : 1u;
    const uint64_t fn_vid = ng;
    const uint64_t ci32 = (uint64_t)ng + 1u;
    const uint64_t carr = (uint64_t)ng + 2u;
    if (gv_bit) *gv_bit = w->bit;
    if (ng >= 1u) {
        const uint64_t as = sp->g0_addrspace >= 0 ? (uint64_t)sp->g0_addrspace : 2u;
        uint64_t init_field = sp->g0_init_field >= 0 ? (uint64_t)sp->g0_init_field
            : (sp->const_mode == 1 ? ci32 + 1u : carr + 1u);
        if (sp->g0_init_field == -2) init_field = 0u; /* explicit no initializer */
        emit_global_record(w, 6u, 1u, 5u, as, 1u, init_field,
                           (uint32_t)sp->g0_record_count);
    }
    if (ng >= 2u) {
        /* Second global: i32 storage in addrspace 2 initialized by i32 const. */
        emit_global_record(w, 7u, 1u, 2u, 2u, 1u, ci32 + 1u, 18u);
    }
    emit_function_record_gv(w);
    emit_constants_block_gv(w, sp->const_mode);
    if (sp->ob_where == 1) emit_ob_block(w, sp);
    blk_t mb = bw_begin_block(w, 2u, 15u, MDW);
    bw_def_rec35(w, MDW);
    if (sp->indexed) bw_def_rec39(w, MDW);
    mdblob_t bl;
    blob_make(&bl, kRequired4, 4u);
    bw_emit_rec35(w, MDW, 4u, bl.off, bl.data, bl.len);

    md_ent_t ents[12];
    memset(ents, 0, sizeof ents);
    uint32_t ne = 0u;
    const uint64_t e0[2] = { 2u, ci32 };
    const uint64_t e1[2] = { 1u, fn_vid };
    uint64_t e2[2] = { sp->meta_tyid, sp->meta_vid };
    const uint64_t e3[5] = { 5u, 1u, 2u, 3u, 4u };
    const uint64_t e4[1] = { 8u };
    const uint64_t e6[3] = { 6u, 10u, 9u };
    ents[ne++] = (md_ent_t){ 2u, e0, 2u };
    ents[ne++] = (md_ent_t){ 2u, e1, 2u };
    ents[ne++] = (md_ent_t){ 2u, e2, sp->meta_nops };
    ents[ne++] = (md_ent_t){ 3u, e3, 5u };
    ents[ne++] = (md_ent_t){ 3u, e4, 1u };
    ents[ne++] = (md_ent_t){ 3u, NULL, 0u };
    ents[ne++] = (md_ent_t){ 3u, e6, 3u };
    uint64_t *extra_ops = NULL;
    if (sp->extra_node_nops > 0u) {
        extra_ops = (uint64_t *)calloc(sp->extra_node_nops, sizeof *extra_ops);
        if (!extra_ops) { g_failures++; return; }
        for (uint32_t i = 0; i < sp->extra_node_nops; i++) extra_ops[i] = 1u;
        ents[ne++] = (md_ent_t){ 3u, extra_ops, sp->extra_node_nops };
    }
    uint64_t dangling_op = sp->dangling_node_id;
    if (sp->dangling_node_id > 0u)
        ents[ne++] = (md_ent_t){ 3u, &dangling_op, 1u };

    size_t offs[12];
    uint64_t deltas[12];
    uint64_t span = 0u;
    bw_t e;
    make_entries(&e, ents, ne, offs, &span, deltas);
    if (sp->indexed) {
        if (r38_bit) *r38_bit = w->bit;
        uint64_t o38[2] = { span + (sp->corrupt_span ? 1u : 0u), 0u };
        bw_rec(w, MDW, 38u, o38, 2u);
        copy_bits(w, &e);
        if (!sp->unclosed_index) {
            if (r39_bit) *r39_bit = w->bit;
            if (sp->corrupt_delta && ne > 1u) deltas[1] += 1u;
            bw_emit_rec39(w, MDW, deltas, ne);
        }
    } else {
        copy_bits(w, &e);
    }
    if (!sp->unclosed_index) {
        if (name_bit) *name_bit = w->bit;
        bw_rec_chars(w, MDW, 4u, sp->entry_name);
        uint64_t nr[1] = { 10u }; /* named node -> metadata index 10 (ID 11) */
        bw_rec(w, MDW, 10u, nr, 1u);
    }
    bw_end_block(w, mb);
    if (sp->ob_where == 0 || sp->ob_where == 2) emit_ob_block(w, sp);
    if (sp->ob_where == 4) { emit_ob_block(w, sp); emit_ob_block(w, sp); }
    if (sp->ob_where == 2) {
        blk_t fb = bw_begin_block(w, 2u, 12u, 2u);
        uint64_t nb = 1u;
        bw_rec(w, 2u, 1u, &nb, 1u);
        emit_ob_block(w, sp);
        bw_end_block(w, fb);
    } else if (sp->ob_use_record) {
        emit_function_block_ob_use(w, sp);
    } else {
        emit_function_block_gv(w);
    }
    bw_end_block(w, mod);
    if (sp->ob_where == 3) emit_ob_block(w, sp);
    emit_strtab_gv(w);
    free(extra_ops);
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
    /* Fail-closed: failed decode must not publish partial module or index state. */
    CHECK_EQ(mod->md_count, 0u);
    CHECK_EQ(mod->md_string_count, 0u);
    CHECK_EQ(mod->md_node_count, 0u);
    CHECK_EQ(mod->md_attachment_count, 0u);
    CHECK_EQ(mod->md_index_pair_count, 0u);
    CHECK_EQ(mod->md_index_entry_count, 0u);
    CHECK_EQ(mod->global_count, 0u);
    CHECK_EQ(mod->value_count, 0u);
    CHECK_EQ(mod->air_stage, NVMTL_AIR_SEM_STAGE_NONE);
    CHECK_EQ(mod->operand_bundle_tag_count, 0u);
    for (uint32_t obi = 0; obi < NVMTL_AIR_SEM_MAX_OB_TAGS; obi++)
        CHECK_EQ(mod->operand_bundle_tags[obi][0], 0);
    free(mod);
    return rc;
}


static void check_module_zero(const nvmtl_air_sem_module_t *mod, const char *label)
{
    if (mod->md_count != 0u || mod->md_string_count != 0u ||
        mod->md_node_count != 0u || mod->md_attachment_count != 0u ||
        mod->md_index_pair_count != 0u || mod->md_index_entry_count != 0u ||
        mod->global_count != 0u || mod->value_count != 0u ||
        mod->operand_bundle_tag_count != 0u ||
        mod->air_stage != NVMTL_AIR_SEM_STAGE_NONE) {
        fprintf(stderr, "FAIL partial publish: %s\n", label);
        g_failures++;
    }
    g_checks++;
}

static void test_ob_positive(void)
{
    static const char *const exp[8] = {
        "deopt", "funclet", "gc-transition", "cfguardtarget",
        "preallocated", "gc-live", "clang.arc.attachedcall", "ptrauth"
    };
    static const uint32_t explen[8] = { 5u, 7u, 13u, 13u, 12u, 7u, 22u, 7u };
    gvspec_t sp;
    bw_t w;
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
    if (!mod) { g_failures++; return; }

    /* Real 8-tag declaration table on the combined Item 370/371 fixture. */
    gvspec_init(&sp);
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->operand_bundle_tag_count, 8u);
    uint32_t total_bytes = 0u;
    for (uint32_t i = 0; i < 8u; i++) {
        CHECK_EQ(strcmp(mod->operand_bundle_tags[i], exp[i]), 0);
        CHECK_EQ(strlen(mod->operand_bundle_tags[i]), explen[i]);
        total_bytes += explen[i];
    }
    CHECK_EQ(total_bytes, 86u);
    CHECK_EQ(mod->global_count, 1u);
    CHECK_EQ(mod->md_named_count, 1u);
    CHECK_EQ(strcmp(mod->md_named[0].name, "air.kernel"), 0);
    CHECK_EQ(mod->md_named[0].ref_count, 1u);
    CHECK_EQ(mod->air_stage, NVMTL_AIR_SEM_STAGE_KERNEL);
    const nvmtl_air_sem_global_t *g = &mod->globals[0];
    CHECK_EQ(g->initializer_const_index, 1u);
    CHECK_EQ(mod->constants[g->initializer_const_index].type_id, 5u);
    CHECK_EQ(mod->constants[g->initializer_const_index].executable, 1u);
    char *text = (char *)calloc(1u, 1u << 20);
    size_t tlen = 0u;
    if (text) {
        CHECK_EQ(nvmtl_air_decode_to_text(mod, text, 1u << 20, &tlen, &err),
                 NVMTL_AIR_DECODE_OK);
        CHECK(strstr(text, "!air.kernel") != NULL);
        CHECK(strstr(text, "deopt") == NULL);
        free(text);
    } else g_failures++;

    /* Optional absence (existing fixtures without block 21 remain valid). */
    gvspec_init(&sp); sp.ob_mode = 0;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->operand_bundle_tag_count, 0u);

    /* Two globals, each exact initializer, with the real tag table. */
    gvspec_init(&sp); sp.nglobals = 2u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->operand_bundle_tag_count, 8u);
    CHECK_EQ(mod->global_count, 2u);
    for (uint32_t i = 0; i < mod->global_count; i++) {
        const nvmtl_air_sem_global_t *gg = &mod->globals[i];
        CHECK_EQ(gg->initializer_value_id < mod->value_count, 1);
        const nvmtl_air_sem_value_t *iv = &mod->values[gg->initializer_value_id];
        CHECK_EQ(iv->kind, NVMTL_AIR_SEM_VALUE_CONSTANT);
        CHECK_EQ(mod->constants[iv->index].type_id, gg->type_id);
        CHECK_EQ(mod->constants[iv->index].executable, 1u);
    }
    free(mod);
}

static void test_ob_negative_records(void)
{
    gvspec_t sp;
    bw_t w;

    /* Empty tag record. */
    gvspec_init(&sp); sp.ob_custom_at = 0u; sp.ob_custom_len = 0u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 21u, 1u, "empty tag");

    /* Illegal bytes: NUL, space, control, DEL, high bit. */
    const uint64_t badbytes[6] = { 0u, 0x20u, 0x1fu, 0x7fu, 0x80u, 0xffu };
    for (uint32_t i = 0; i < 6u; i++) {
        gvspec_init(&sp); sp.ob_custom_at = 0u;
        sp.ob_custom_ops[0] = badbytes[i]; sp.ob_custom_len = 1u;
        build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
        expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 21u, 1u,
                    "illegal tag byte");
    }

    /* Length boundary: 23 bytes rejected, 22-byte unknown name passes the
     * length bound and fails at the measured-name gate. */
    gvspec_init(&sp);
    sp.ob_names[0] = "abcdefghijklmnopqrstuvw"; /* 23 bytes */
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 21u, 1u,
                "tag length 23");
    gvspec_init(&sp);
    sp.ob_names[0] = "abcdefghijklmnopqrstuv"; /* 22 bytes */
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 21u, 1u,
                "tag length 22 unknown");

    /* Unknown measured tag name. */
    gvspec_init(&sp); sp.ob_names[0] = "xxxxx";
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 21u, 1u,
                "unknown tag name");

    /* Duplicate and reordered declaration conflicts. */
    gvspec_init(&sp); sp.ob_names[1] = "deopt";
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 21u, 1u,
                "duplicate tag");
    gvspec_init(&sp); sp.ob_names[0] = "funclet";
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 21u, 1u,
                "reordered tag numbering");

    /* Count boundaries: 7 tags incomplete at block exit; 9th record over cap. */
    gvspec_init(&sp); sp.ob_count = 7u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 21u, UINT32_MAX,
                "incomplete table");
    gvspec_init(&sp); sp.ob_count = 9u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 21u, 1u,
                "ninth tag");

    /* Wrong record codes in block 21. */
    gvspec_init(&sp); sp.ob_code = 2u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 21u, 2u,
                "block21 record code 2");
    gvspec_init(&sp); sp.ob_code = 60u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, 21u, 60u,
                "block21 record code 60");

    /* Abbreviated ARRAY payload is not the measured unabbreviated shape. */
    gvspec_init(&sp); sp.ob_payload_array = 1;
    sp.ob_custom_ops[0] = 'd'; sp.ob_custom_ops[1] = 'e'; sp.ob_custom_len = 2u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 21u, 1u,
                "block21 array payload");

    /* Reader overflow: 65 operands exceed generic reader limit; huge value. */
    gvspec_init(&sp); sp.ob_huge_nops = 65u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_RECORD_LIMIT, 21u, 1u,
                "block21 record operand overflow");
    gvspec_init(&sp); sp.ob_custom_at = 0u; sp.ob_custom_len = 1u;
    sp.ob_custom_ops[0] = 0xFFFFFFFFu;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 21u, 1u,
                "block21 byte overflow");
}

static void test_ob_scope_and_use(void)
{
    gvspec_t sp;
    bw_t w;

    /* Wrong scope / order. */
    gvspec_init(&sp); sp.ob_where = 1;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 21u, UINT32_MAX,
                "block21 before metadata");
    gvspec_init(&sp); sp.ob_where = 2;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK, 21u, UINT32_MAX,
                "block21 inside function");
    gvspec_init(&sp); sp.ob_where = 3;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK, 21u, UINT32_MAX,
                "block21 top-level");
    gvspec_init(&sp); sp.ob_where = 4;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 21u, UINT32_MAX,
                "duplicate block21");

    /* Declaration vs actual use: block 21 alone accepts; a function record 55
     * operand bundle use is rejected, with and without a declared table. */
    gvspec_init(&sp); sp.ob_use_record = 1; sp.ob_use_tag = 0u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 12u, 55u,
                "operand bundle use");
    gvspec_init(&sp); sp.ob_use_record = 1; sp.ob_use_tag = 99u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 12u, 55u,
                "operand bundle use oob tag");
    gvspec_init(&sp); sp.ob_mode = 0; sp.ob_use_record = 1; sp.ob_use_tag = 0u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 12u, 55u,
                "operand bundle use without table");
}

static void test_ob_truncation(void)
{
    gvspec_t sp;
    bw_t w;
    gvspec_init(&sp);
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    const size_t full = w.bit / 8u;
    const size_t ob_head = g_ob_start_bit / 8u;
    const size_t ob_tail = g_ob_end_bit / 8u;
    size_t cuts[8];
    cuts[0] = ob_head;
    cuts[1] = ob_head + 1u;
    cuts[2] = ob_head + 4u;
    cuts[3] = (ob_head + ob_tail) / 2u;
    cuts[4] = ob_tail - 2u;
    cuts[5] = ob_tail - 1u;
    cuts[6] = full - 6u;
    cuts[7] = full - 1u;
    for (size_t i = 0; i < 8u; i++) {
        size_t cut = cuts[i];
        if (cut == 0u || cut >= full) cut = full - 1u;
        nvmtl_air_sem_module_t *mod =
            (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
        if (!mod) { g_failures++; continue; }
        nvmtl_air_decode_info_t info;
        nvmtl_air_decode_error_t err;
        memset(mod, 0, sizeof *mod);
        const int rc = nvmtl_air_decode_semantic_ex(w.buf, cut, 0u,
                                                    &info, mod, &err);
        CHECK(rc != NVMTL_AIR_DECODE_OK);
        check_module_zero(mod, "block21 truncation");
        free(mod);
    }
}

int main(void)
{
    test_ob_positive();
    test_ob_negative_records();
    test_ob_scope_and_use();
    test_ob_truncation();
    if (g_failures) {
        fprintf(stderr, "test_item373_air_operand_bundle_tags: %d failures\n",
                g_failures);
        return 1;
    }
    printf("test_item373_air_operand_bundle_tags: OK (%d checks normal)\n",
           g_checks);
    return 0;
}
