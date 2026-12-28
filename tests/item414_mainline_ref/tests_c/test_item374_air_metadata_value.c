/*
 * NullArc - Item 374 AIR METADATA_VALUE (block 15 record 2) GLOBALVAR typed
 * pointer reference tests (ported from Item 371 onto the Item 372 shared
 * bounded METADATA_NODE operand pool, keeping shared 624 value numbering,
 * exact initializer type finalize checks, record 38/39 index closure and the
 * original 16-byte name gate; Item 374 large-node bound 255).
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hand-authored LLVM bitstream fixtures (no LLVM code or tools). Covers the
 * measured 27-sample GLOBALVAR metadata reference shape (typed pointer to the
 * declaration's exact storage object type in its address space, module value
 * id binding, exact initializer type), wrong address space / element type /
 * opaque pointer / storage-type-direct / wrong value id / cross-global id /
 * out-of-bounds / overflow / malformed operand count / dangling close /
 * unclosed record 38-39 pair / illegal initializer / truncation negatives,
 * and preservation of indexed offset closure and the 68-operand node budget.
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

_Static_assert(NVMTL_AIR_SEM_MAX_VALUES == 624u,
               "shared module value numbering budget must stay 624");
_Static_assert(NVMTL_AIR_SEM_MAX_MD_NODE_POOL == 1024u,
               "shared node operand tail pool must stay 1024 entries");
_Static_assert(NVMTL_AIR_SEM_MAX_MD_NODE_OPERANDS == 68u,
               "Item 367/372 single-definition node bound stays pinned at 68");
_Static_assert(NVMTL_AIR_SEM_MAX_MD_NODE_OPERANDS_LARGE == 255u,
               "Item 374 large-node bound stays at measured maximum 255");

/* Read an indexed metadata node operand through the shared tail pool with the
 * same subtraction bounds as production (no extra test checks). */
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
    emit_function_block_gv(w);
    bw_end_block(w, mod);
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
    CHECK_EQ(mod->md_node_operand_pool_count, 0u);
    CHECK_EQ(mod->md_attachment_count, 0u);
    CHECK_EQ(mod->md_index_pair_count, 0u);
    CHECK_EQ(mod->md_index_entry_count, 0u);
    CHECK_EQ(mod->global_count, 0u);
    CHECK_EQ(mod->value_count, 0u);
    CHECK_EQ(mod->air_stage, NVMTL_AIR_SEM_STAGE_NONE);
    free(mod);
    return rc;
}

int gv_overflow_fixture(bw_t *w, int which);

static void test_legal_references(void)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (!mod) { g_failures++; return; }
    bw_t w;
    gvspec_t sp;

    /* Measured 27-sample shape: pointer addrspace(2) to [4 x i32] storage,
     * global value id 0, exact storage-type zeroinitializer. */
    gvspec_init(&sp);
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->type_count, 10u);
    CHECK_EQ(mod->global_count, 1u);
    CHECK_EQ(mod->const_count, 3u); /* two module consts + function const */
    CHECK_EQ(mod->value_count, 4u);
    CHECK_EQ(mod->values[0].kind, NVMTL_AIR_SEM_VALUE_GLOBALVAR);
    CHECK_EQ(mod->values[0].type_id, 5u);
    CHECK_EQ(mod->values[0].index, 0u);
    CHECK_EQ(mod->values[1].kind, NVMTL_AIR_SEM_VALUE_FUNCTION);
    CHECK_EQ(mod->values[2].kind, NVMTL_AIR_SEM_VALUE_CONSTANT);
    CHECK_EQ(mod->values[3].kind, NVMTL_AIR_SEM_VALUE_CONSTANT);
    const nvmtl_air_sem_global_t *g = &mod->globals[0];
    CHECK_EQ(g->value_id, 0u);
    CHECK_EQ(g->type_id, 5u);
    CHECK_EQ(g->addrspace, 2u);
    CHECK_EQ(g->is_constant, 1u);
    CHECK_EQ(g->has_initializer, 1u);
    CHECK_EQ(g->initializer_value_id, 3u);
    CHECK_EQ(g->initializer_const_index, 1u);
    CHECK_EQ(mod->constants[g->initializer_const_index].type_id, 5u);
    CHECK_EQ(mod->constants[g->initializer_const_index].executable, 1u);
    CHECK_EQ(mod->md_string_count, 4u);
    CHECK_EQ(mod->md_node_count, 4u);
    CHECK_EQ(mod->md_count, 11u);
    CHECK_EQ(mod->md_index_pair_count, 1u);
    CHECK_EQ(mod->md_index_entry_count, 7u);
    CHECK_EQ(mod->md_name_binding_count, 1u);
    CHECK_EQ(mod->metadata[4].kind, NVMTL_AIR_SEM_MD_VALUE);
    CHECK_EQ(mod->metadata[4].value_type_id, 2u);
    CHECK_EQ(mod->metadata[4].value_id, 2u);
    CHECK_EQ(mod->metadata[5].kind, NVMTL_AIR_SEM_MD_VALUE);
    CHECK_EQ(mod->metadata[5].value_type_id, 1u);
    CHECK_EQ(mod->metadata[5].value_id, 1u);
    CHECK_EQ(mod->metadata[6].kind, NVMTL_AIR_SEM_MD_VALUE);
    CHECK_EQ(mod->metadata[6].value_type_id, 6u);
    CHECK_EQ(mod->metadata[6].value_id, 0u);
    CHECK_EQ(mod->air_stage, NVMTL_AIR_SEM_STAGE_KERNEL);
    CHECK_EQ(mod->air_entry_node, 10u);
    char text[8192];
    size_t tlen = 0u;
    CHECK_EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK(tlen > 0u);

    /* Abbreviated 8-field GLOBALVAR declaration (legal declaration shape) with
     * the same exact typed-pointer metadata reference. */
    gvspec_init(&sp);
    sp.g0_record_count = 8;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->global_count, 1u);
    CHECK_EQ(mod->metadata[6].kind, NVMTL_AIR_SEM_MD_VALUE);
    CHECK_EQ(mod->metadata[6].value_id, 0u);

    /* Two globals: global 1 is i32 storage in addrspace(2), referenced by its
     * own distinct pointer type (type 8 -> type 2). */
    gvspec_init(&sp);
    sp.nglobals = 2u;
    sp.meta_tyid = 8u;
    sp.meta_vid = 1u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->global_count, 2u);
    CHECK_EQ(mod->values[0].kind, NVMTL_AIR_SEM_VALUE_GLOBALVAR);
    CHECK_EQ(mod->values[1].kind, NVMTL_AIR_SEM_VALUE_GLOBALVAR);
    CHECK_EQ(mod->values[1].type_id, 2u);
    CHECK_EQ(mod->globals[1].type_id, 2u);
    CHECK_EQ(mod->globals[1].addrspace, 2u);
    CHECK_EQ(mod->metadata[6].value_type_id, 8u);
    CHECK_EQ(mod->metadata[6].value_id, 1u);

    /* 68-operand indexed node budget still accepted alongside the global
     * metadata value; its tail lives in the shared pool (offset 0, 52 tail
     * operands). Item 374 measured large-node boundary 255 is accepted too;
     * 256 stays at the scoped reader RECORD_LIMIT. */
    gvspec_init(&sp);
    sp.extra_node_nops = 68u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_count, 12u);
    CHECK_EQ(mod->metadata[11].kind, NVMTL_AIR_SEM_MD_NODE);
    CHECK_EQ(mod->metadata[11].operand_count, 68u);
    CHECK_EQ(mod->metadata[11].node_operand_offset, 0u);
    CHECK_EQ(mod->md_node_operand_pool_count, 52u);
    CHECK_EQ(md_operand(mod, &mod->metadata[11], 0u), 0);
    CHECK_EQ(md_operand(mod, &mod->metadata[11], 16u), 0);
    CHECK_EQ(md_operand(mod, &mod->metadata[11], 67u), 0);
    CHECK_EQ(mod->md_index_entry_count, 8u);

    gvspec_init(&sp);
    sp.extra_node_nops = 255u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    CHECK_EQ(decode_buf(&w, 0u, &info, mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(mod->md_count, 12u);
    CHECK_EQ(mod->metadata[11].kind, NVMTL_AIR_SEM_MD_NODE);
    CHECK_EQ(mod->metadata[11].operand_count, 255u);
    CHECK_EQ(mod->metadata[11].node_operand_offset, 0u);
    CHECK_EQ(mod->md_node_operand_pool_count, 239u);
    CHECK_EQ(md_operand(mod, &mod->metadata[11], 16u), 0);
    CHECK_EQ(md_operand(mod, &mod->metadata[11], 254u), 0);
    CHECK_EQ(mod->md_index_entry_count, 8u);

    gvspec_init(&sp);
    sp.extra_node_nops = 256u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_RECORD_LIMIT, 15u, 3u,
                "global metadata with 256-op node");

    /* Index offset closure preserved with the global value metadata entry. */
    gvspec_init(&sp);
    sp.corrupt_span = 1;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                "global metadata bad span");
    gvspec_init(&sp);
    sp.corrupt_delta = 1;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                "global metadata bad delta");
    /* Index closure still rejects corrupt span/delta when a 255-operand large
     * node is present, and publishes no partial pool state. */
    gvspec_init(&sp);
    sp.extra_node_nops = 255u;
    sp.corrupt_span = 1;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                "global metadata 255-op node bad span");
    gvspec_init(&sp);
    sp.extra_node_nops = 255u;
    sp.corrupt_delta = 1;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 39u,
                "global metadata 255-op node bad delta");
    free(mod);
}

static void test_reference_negatives(void)
{
    bw_t w;
    gvspec_t sp;

    /* Wrong address space: pointer addrspace(0) to storage while global as(2). */
    gvspec_init(&sp); sp.meta_tyid = 7u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 2u,
                "wrong pointer address space");

    /* Wrong address space from the declaration side (global as(3), ptr as(2)). */
    gvspec_init(&sp); sp.g0_addrspace = 3;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 2u,
                "global declaration address space mismatch");

    /* Wrong element type: pointer addrspace(2) to i32 instead of storage array. */
    gvspec_init(&sp); sp.meta_tyid = 8u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 2u,
                "wrong pointee element type");

    /* Storage object type used directly (not the typed global pointer). */
    gvspec_init(&sp); sp.meta_tyid = 5u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 2u,
                "storage type direct");

    /* Opaque pointer in the same address space is not an exact typed match. */
    gvspec_init(&sp); sp.meta_tyid = 9u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 2u,
                "opaque pointer fallback");

    /* Wrong value id: i32 constant with a pointer-to-array metadata type. */
    gvspec_init(&sp); sp.meta_vid = 2u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 2u,
                "constant value id");

    /* Wrong cross-global binding: pointer to storage 5 with global 1 (i32). */
    gvspec_init(&sp);
    sp.nglobals = 2u; sp.meta_tyid = 6u; sp.meta_vid = 1u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 2u,
                "cross-global value binding");
    gvspec_init(&sp);
    sp.nglobals = 2u; sp.meta_tyid = 8u; sp.meta_vid = 0u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 2u,
                "cross-global type binding");

    /* Out-of-bounds type/value ids. */
    gvspec_init(&sp); sp.meta_tyid = 10u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 2u,
                "type id oob");
    gvspec_init(&sp); sp.meta_tyid = 0xFFFFFFFFu;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 2u,
                "type id max oob");
    gvspec_init(&sp); sp.meta_vid = 4u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 2u,
                "value id oob");
    gvspec_init(&sp); sp.meta_vid = 0xFFFFFFFFu;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 2u,
                "value id max oob");

    /* Operand overflow above UINT32_MAX (before cast/indexing). */
    {
        const int rc = gv_overflow_fixture(&w, 0);
        CHECK_EQ(rc, 0);
        expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 2u,
                    "type id overflow");
        const int rc2 = gv_overflow_fixture(&w, 1);
        CHECK_EQ(rc2, 0);
        expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 2u,
                    "value id overflow");
    }

    /* Malformed record 2 operand count (1 op) with legal pointer id. */
    gvspec_init(&sp); sp.meta_nops = 1u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, 2u,
                "metadata value one operand");
}

/* Minimal raw overflow fixture: single global + metadata value operand with a
 * 64-bit value above UINT32_MAX. Mirrors build_gv_fixture with custom e2. */
int gv_overflow_fixture(bw_t *w, int which)
{
    bw_init(w);
    bw_raw_magic(w);
    blk_t mod = bw_begin_block(w, 2u, 8u, 2u);
    uint64_t ver[1] = { 2u };
    bw_rec(w, 2u, 1u, ver, 1u);
    bw_rec_chars(w, 2u, 2u, "air64-apple-macosx15.0.0");
    emit_type_block_gv(w);
    emit_global_record(w, 6u, 1u, 5u, 2u, 1u, 4u, 18u);
    emit_function_record_gv(w);
    emit_constants_block_gv(w, 0);
    blk_t mb = bw_begin_block(w, 2u, 15u, MDW);
    bw_def_rec35(w, MDW);
    bw_def_rec39(w, MDW);
    mdblob_t bl;
    blob_make(&bl, kRequired4, 4u);
    bw_emit_rec35(w, MDW, 4u, bl.off, bl.data, bl.len);
    const uint64_t e0[2] = { 2u, 2u };
    const uint64_t e1[2] = { 1u, 1u };
    uint64_t e2[2] = { 6u, 0u };
    if (which == 0) e2[0] = (uint64_t)UINT32_MAX + 1u;
    else e2[1] = (uint64_t)UINT32_MAX + 1u;
    const uint64_t e3[5] = { 5u, 1u, 2u, 3u, 4u };
    const uint64_t e4[1] = { 8u };
    const uint64_t e6[3] = { 6u, 10u, 9u };
    md_ent_t ents[7] = {
        { 2u, e0, 2u }, { 2u, e1, 2u }, { 2u, e2, 2u },
        { 3u, e3, 5u }, { 3u, e4, 1u }, { 3u, NULL, 0u }, { 3u, e6, 3u },
    };
    size_t offs[7];
    uint64_t deltas[7];
    uint64_t span = 0u;
    bw_t e;
    make_entries(&e, ents, 7u, offs, &span, deltas);
    uint64_t o38[2] = { span, 0u };
    bw_rec(w, MDW, 38u, o38, 2u);
    copy_bits(w, &e);
    bw_emit_rec39(w, MDW, deltas, 7u);
    bw_rec_chars(w, MDW, 4u, "air.kernel");
    uint64_t nr[1] = { 10u };
    bw_rec(w, MDW, 10u, nr, 1u);
    bw_end_block(w, mb);
    emit_function_block_gv(w);
    bw_end_block(w, mod);
    emit_strtab_gv(w);
    return 0;
}

static void test_unclosed_and_name_gate(void)
{
    bw_t w;
    gvspec_t sp;

    /* Unclosed record 38 offset without its closing record 39 pair. */
    gvspec_init(&sp);
    sp.unclosed_index = 1;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED, 15u, UINT32_MAX,
                "unclosed index pair");

    /* Dangling metadata node operand that never closes at finalize. */
    gvspec_init(&sp);
    sp.dangling_node_id = 999u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 3u,
                "dangling metadata node close");

    /* Dangling reference in the tail pool of a 255-operand large node is
     * caught at finalize with no partial publication. */
    gvspec_init(&sp);
    sp.extra_node_nops = 255u;
    sp.dangling_node_id = 999u;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 3u,
                "dangling metadata node close with large node");

    /* Combined Item 376 (Item 370 named metadata over the Item 374 base):
     * a legal global value metadata record before a 17-byte llvm.module.flags
     * name is admitted by the bounded named-metadata subset (no 16-byte name
     * buffer gate); the legacy fixture's fixed ref !10 then fails the named
     * NODE-domain check at record 10. The path stays fail-closed (no partial
     * publication). */
    gvspec_init(&sp);
    sp.entry_name = "llvm.module.flags";
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 15u, 10u,
                "named metadata ref domain gate");
}

static void test_illegal_initializers(void)
{
    bw_t w;
    gvspec_t sp;

    /* Wrong initializer type: declared storage [4 x i32], initialized by i32. */
    gvspec_init(&sp);
    sp.const_mode = 1;
    sp.g0_init_field = 3; /* -> i32 constant value id 2 (type 2 != storage 5) */
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 8u, 7u,
                "initializer wrong type");

    /* Non-executable storage-type initializers (UNDEF / POISON). */
    gvspec_init(&sp);
    sp.const_mode = 2;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 8u, 7u,
                "initializer undef");
    gvspec_init(&sp);
    sp.const_mode = 3;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 8u, 7u,
                "initializer poison");

    /* Unresolved / non-constant initializer references. */
    gvspec_init(&sp); sp.g0_init_field = 99;
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 8u, 7u,
                "initializer unresolved");
    gvspec_init(&sp); sp.g0_init_field = 2; /* -> function value id 1 */
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 8u, 7u,
                "initializer function reference");
    gvspec_init(&sp); sp.g0_init_field = 1; /* -> global value id 0 */
    build_gv_fixture(&w, &sp, NULL, NULL, NULL, NULL);
    expect_fail(&w, 0u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 8u, 7u,
                "initializer global reference");
}

static void test_truncation(void)
{
    gvspec_t sp;
    bw_t w;
    size_t r38_bit = 0u, r39_bit = 0u, name_bit = 0u, gv_bit = 0u;
    gvspec_init(&sp);
    build_gv_fixture(&w, &sp, &r38_bit, &r39_bit, &name_bit, &gv_bit);
    const size_t full = w.bit / 8u;
    size_t cuts[8];
    const size_t ncuts = 8u;
    cuts[0] = full / 2u;
    cuts[1] = gv_bit / 8u + 1u;
    cuts[2] = r38_bit / 8u;
    cuts[3] = r38_bit / 8u + 2u;
    cuts[4] = r39_bit / 8u + 1u;
    cuts[5] = name_bit / 8u + 2u;
    cuts[6] = full - 16u;
    cuts[7] = full - 1u;
    for (size_t i = 0; i < ncuts; i++) {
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
        CHECK_EQ(mod->md_count, 0u);
        CHECK_EQ(mod->md_string_count, 0u);
        CHECK_EQ(mod->md_node_count, 0u);
        CHECK_EQ(mod->md_index_pair_count, 0u);
        CHECK_EQ(mod->md_index_entry_count, 0u);
        CHECK_EQ(mod->md_node_operand_pool_count, 0u);
        CHECK_EQ(mod->global_count, 0u);
        CHECK_EQ(mod->value_count, 0u);
        free(mod);
    }
}

#ifndef ITEM374_SANITIZER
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
    const int rc = decode_buf(&g_stack_w, 0u, &info, &g_stack_mod, &err);
    static char text[65536];
    size_t tlen = 0u;
    g_stack_ok = (rc == NVMTL_AIR_DECODE_OK &&
                  g_stack_mod.md_node_count == 5u &&
                  g_stack_mod.md_node_operand_pool_count == 239u &&
                  g_stack_mod.metadata[11].operand_count == 255u &&
                  g_stack_mod.metadata[11].node_operand_offset == 0u &&
                  md_operand(&g_stack_mod, &g_stack_mod.metadata[11], 254u) == 0 &&
                  g_stack_mod.metadata[6].kind == NVMTL_AIR_SEM_MD_VALUE &&
                  g_stack_mod.metadata[6].value_id == 0u &&
                  nvmtl_air_decode_to_text(&g_stack_mod, text, sizeof text,
                                           &tlen, &err) == NVMTL_AIR_DECODE_OK &&
                  tlen > 0u);
    return NULL;
}

static void test_secondary_thread_stack_512k(void)
{
    gvspec_t sp;
    gvspec_init(&sp);
    sp.extra_node_nops = 255u;
    build_gv_fixture(&g_stack_w, &sp, NULL, NULL, NULL, NULL);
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

int main(void)
{
    test_legal_references();
    test_reference_negatives();
    test_unclosed_and_name_gate();
    test_illegal_initializers();
    test_truncation();
#ifndef ITEM374_SANITIZER
    test_secondary_thread_stack_512k();
#endif
    if (g_failures) {
        fprintf(stderr, "test_item374_air_metadata_value: %d failures\n",
                g_failures);
        return 1;
    }
    printf("test_item374_air_metadata_value: OK (%d checks normal)\n", g_checks);
    return 0;
}
