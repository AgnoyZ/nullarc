/*
 * NullArc - Item 412 bounded FLOAT_VECTOR direct-CALL subset (FUNCTION_BLOCK
 * record 34) over the Item 409 decoder baseline.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hand-authored LLVM v2 bitstream fixtures (no LLVM code or tools in this
 * test) exercise the evidence-backed direct-call wire layout
 * [paramattrs, cc_info, fnty, fnid_rel, arg_rel...] verified independently
 * against clang 21 bitcode and the measured fixed-corpus target module 158
 * (declaration `air.normalize_function_constant_predicate.i8`):
 *   positive: C calling convention, tail/plain cc_info, exact type match,
 *   call-site/declaration benign attributes, readnone/nounwind/willreturn
 *   proof, exact relative callee/arg numbering, non-void value-id consumption,
 *   void call with no value id, zero-argument call, 2-block dominance and
 *   canonical text;
 *   negative: gate without FLOAT_VECTOR, unknown/indirect/definition/out-of-
 *   range callees, wrong fnty/declaration/arg types and counts, fastcc/
 *   musttail/unknown cc_info bits, declaration fastcc/internal linkage,
 *   missing readnone/nounwind/willreturn, unknown attributes, non-function
 *   attribute groups, malformed record counts/relative refs, constant type
 *   mismatch, 4-parameter operand budget, truncation, failure no partial
 *   publish, NOMEM hooks and a 512 KiB secondary pthread stack.
 * CPU-only offline; no GPU/hardware claim. */
#include "nvmtl_air_decode.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stddef.h>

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

#define CHECK_HAS(text, needle) do { \
    g_checks++; \
    if (!strstr((text), (needle))) { \
        fprintf(stderr, "FAIL %s:%d: missing %s in text:\n%s\n", \
                __FILE__, __LINE__, (needle), (text)); \
        g_failures++; \
    } \
} while (0)

typedef struct { uint8_t buf[262144]; size_t bit; } bw_t;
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
    for (uint32_t i = 0; i < n; i++)
        bw_vbr(w, (unsigned char)s[i], 6u);
}
static void bw_def_begin(bw_t *w, unsigned width, uint32_t nops)
{
    bw_put(w, 2u, width);
    bw_vbr(w, nops, 5u);
}
static void bw_def_literal(bw_t *w, uint64_t v) { bw_put(w, 1u, 1u); bw_vbr(w, v, 8u); }
static void bw_def_blob(bw_t *w) { bw_put(w, 0u, 1u); bw_put(w, 5u, 3u); }

/* Fixed type table ids (0-based, NUM_ENTRY = 16; no float type so the
 * FLOAT_VECTOR gate test reaches the FUNCTION_BLOCK record). */
#define TY_VOID        0u
#define TY_OPAQ_PTR    1u
#define TY_I32         2u
#define TY_I8          3u
#define TY_I64         4u
#define TY_I1          5u
#define TY_FUNC_I8_I8        6u
#define TY_FUNC_VOID_I32     7u
#define TY_FUNC_VOID_I8      8u
#define TY_FUNC_I8_I32       9u
#define TY_FUNC_VOID_I8_I8  10u
#define TY_FUNC_I8_I8_I8    11u
#define TY_FUNC_I32_I32     12u
#define TY_FUNC_VOID_0      13u
#define TY_FUNC_VOID_4I8    14u
#define TY_FUNC_I64_I8      15u
#define TY_TYPE_COUNT       16u

typedef struct {
    uint64_t gid;
    uint64_t index;
    uint32_t nattrs;
    uint64_t attrs[32];
} cgroup_t;

static void grp_enum(cgroup_t *g, uint64_t e)
{
    g->attrs[g->nattrs++] = 0u;
    g->attrs[g->nattrs++] = e;
}
static void grp_str(cgroup_t *g, const char *name)
{
    g->attrs[g->nattrs++] = 3u;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        g->attrs[g->nattrs++] = *p;
    g->attrs[g->nattrs++] = 0u;
}
static cgroup_t grp_benign_decl(void)
{
    cgroup_t g;
    memset(&g, 0, sizeof g);
    g.gid = 1u;
    g.index = NVMTL_AIR_SEM_NO_INDEX;
    grp_enum(&g, 70u); /* mustprogress */
    grp_enum(&g, 62u); /* nofree */
    grp_enum(&g, 63u); /* nosync */
    grp_enum(&g, 18u); /* nounwind */
    grp_enum(&g, 20u); /* readnone */
    grp_enum(&g, 61u); /* willreturn */
    return g;
}
static cgroup_t grp_benign_call(void)
{
    cgroup_t g;
    memset(&g, 0, sizeof g);
    g.gid = 2u;
    g.index = NVMTL_AIR_SEM_NO_INDEX;
    grp_enum(&g, 18u);
    grp_enum(&g, 20u);
    grp_enum(&g, 61u);
    return g;
}

typedef struct {
    uint32_t code;
    uint32_t nops;
    uint64_t ops[8];
    uint32_t rel_mask;  /* bit i: ops[i] is an absolute value id -> relative */
    uint32_t consumes;  /* value ids consumed (1 non-void instruction, 0 void) */
} crec_t;

typedef struct {
    uint32_t decl_type;
    uint32_t entry_type;
    uint32_t decl_cc;
    uint32_t decl_linkage;
    uint32_t decl_attr;
    uint32_t decl_isproto;
    uint32_t def_linkage;
    uint32_t def_cc;
    uint32_t def_attr;
    uint32_t decl_first; /* 1: declaration record id0, definition id1 */
    const cgroup_t *groups;
    int ngroups;
    int nlists;
    uint32_t list_groups[4][4];
    int list_lens[4];
    const crec_t *recs;
    int nrecs;
    uint32_t entry_params;
    uint32_t blocks;
} call_spec_t;

static void emit_type_block_call(bw_t *w)
{
    blk_t b = bw_begin_block(w, 2u, 17u, 2u);
    uint64_t ne[1] = { TY_TYPE_COUNT };
    bw_rec(w, 2u, 1u, ne, 1u);
    bw_rec(w, 2u, 2u, NULL, 0u);                 /* 0 void */
    { uint64_t o[1] = { 0u }; bw_rec(w, 2u, 25u, o, 1u); } /* 1 opaque ptr */
    { uint64_t o[1] = { 32u }; bw_rec(w, 2u, 7u, o, 1u); } /* 2 i32 */
    { uint64_t o[1] = { 8u }; bw_rec(w, 2u, 7u, o, 1u); }  /* 3 i8 */
    { uint64_t o[1] = { 64u }; bw_rec(w, 2u, 7u, o, 1u); } /* 4 i64 */
    { uint64_t o[1] = { 1u }; bw_rec(w, 2u, 7u, o, 1u); }  /* 5 i1 */
    { uint64_t o[3] = { 0u, TY_I8, TY_I8 };
      bw_rec(w, 2u, 21u, o, 3u); }               /* 6 i8(i8) */
    { uint64_t o[3] = { 0u, TY_VOID, TY_I32 };
      bw_rec(w, 2u, 21u, o, 3u); }               /* 7 void(i32) */
    { uint64_t o[3] = { 0u, TY_VOID, TY_I8 };
      bw_rec(w, 2u, 21u, o, 3u); }               /* 8 void(i8) */
    { uint64_t o[3] = { 0u, TY_I8, TY_I32 };
      bw_rec(w, 2u, 21u, o, 3u); }               /* 9 i8(i32) */
    { uint64_t o[4] = { 0u, TY_VOID, TY_I8, TY_I8 };
      bw_rec(w, 2u, 21u, o, 4u); }               /* 10 void(i8,i8) */
    { uint64_t o[4] = { 0u, TY_I8, TY_I8, TY_I8 };
      bw_rec(w, 2u, 21u, o, 4u); }               /* 11 i8(i8,i8) */
    { uint64_t o[3] = { 0u, TY_I32, TY_I32 };
      bw_rec(w, 2u, 21u, o, 3u); }               /* 12 i32(i32) */
    { uint64_t o[2] = { 0u, TY_VOID };
      bw_rec(w, 2u, 21u, o, 2u); }               /* 13 void() */
    { uint64_t o[6] = { 0u, TY_VOID, TY_I8, TY_I8, TY_I8, TY_I8 };
      bw_rec(w, 2u, 21u, o, 6u); }               /* 14 void(i8,i8,i8,i8) */
    { uint64_t o[3] = { 0u, TY_I64, TY_I8 };
      bw_rec(w, 2u, 21u, o, 3u); }               /* 15 i64(i8) */
    bw_end_block(w, b);
}

static void emit_attr_blocks_call(bw_t *w, const call_spec_t *s)
{
    if (s->ngroups > 0) {
        blk_t gb = bw_begin_block(w, 2u, 10u, 2u);
        for (int i = 0; i < s->ngroups; i++) {
            const cgroup_t *g = &s->groups[i];
            uint64_t ops[2 + 32];
            uint32_t n = 2u;
            ops[0] = g->gid;
            ops[1] = g->index;
            for (uint32_t j = 0; j < g->nattrs; j++) ops[n++] = g->attrs[j];
            bw_rec(w, 2u, 3u, ops, n);
        }
        bw_end_block(w, gb);
    }
    if (s->nlists > 0) {
        blk_t lb = bw_begin_block(w, 2u, 9u, 2u);
        for (int i = 0; i < s->nlists; i++) {
            uint64_t ops[4];
            uint32_t n = (uint32_t)s->list_lens[i];
            for (uint32_t j = 0; j < n; j++) ops[j] = s->list_groups[i][j];
            bw_rec(w, 2u, 2u, ops, n);
        }
        bw_end_block(w, lb);
    }
}

static void emit_function_record_call(bw_t *w, uint64_t name_off,
                                      uint64_t name_len, uint32_t type_id,
                                      uint32_t cc, uint32_t isproto,
                                      uint32_t linkage, uint32_t attr_id)
{
    uint64_t ops[19];
    memset(ops, 0, sizeof ops);
    ops[0] = name_off;
    ops[1] = name_len;
    ops[2] = type_id;
    ops[3] = cc;
    ops[4] = isproto;
    ops[5] = linkage;
    ops[6] = attr_id;
    bw_rec(w, 2u, 8u, ops, 19u);
}

static void emit_metadata_block_call(bw_t *w, uint64_t mconst_vid,
                                     uint64_t fn_vid)
{
    blk_t b = bw_begin_block(w, 2u, 15u, 2u);
    bw_rec_chars(w, 2u, 1u, "air.arg_type_name");
    bw_rec_chars(w, 2u, 1u, "uint");
    bw_rec_chars(w, 2u, 1u, "air.arg_name");
    bw_rec_chars(w, 2u, 1u, "x");
    { uint64_t o[2] = { TY_I32, mconst_vid }; bw_rec(w, 2u, 2u, o, 2u); }
    { uint64_t o[2] = { TY_OPAQ_PTR, fn_vid }; bw_rec(w, 2u, 2u, o, 2u); }
    { uint64_t o[5] = { 5u, 1u, 2u, 3u, 4u }; bw_rec(w, 2u, 3u, o, 5u); }
    { uint64_t o[1] = { 7u }; bw_rec(w, 2u, 3u, o, 1u); }
    bw_rec(w, 2u, 3u, NULL, 0u);
    { uint64_t o[3] = { 6u, 9u, 8u }; bw_rec(w, 2u, 3u, o, 3u); }
    bw_rec_chars(w, 2u, 4u, "air.kernel");
    { uint64_t o[1] = { 9u }; bw_rec(w, 2u, 10u, o, 1u); }
    bw_end_block(w, b);
}

static void emit_strtab_block_call(bw_t *w, const char *blob)
{
    blk_t b = bw_begin_block(w, 2u, 23u, 3u);
    bw_def_begin(w, 3u, 2u);
    bw_def_literal(w, 1u);
    bw_def_blob(w);
    const size_t n = strlen(blob);
    bw_put(w, 4u, 3u);
    bw_vbr(w, (uint64_t)n, 6u);
    bw_align32(w);
    for (size_t i = 0; i < n; i++) bw_put(w, (unsigned char)blob[i], 8u);
    bw_align32(w);
    bw_end_block(w, b);
}

static uint64_t rel_call(uint32_t cur_vc, uint64_t abs_id)
{
    if (abs_id >= (uint64_t)cur_vc) {
        if (abs_id == (uint64_t)cur_vc) return 0u;
        g_failures++;
        fprintf(stderr, "FAIL fixture abs id %llu >= cur_vc %u\n",
                (unsigned long long)abs_id, cur_vc);
        return 1u;
    }
    return (uint64_t)cur_vc - abs_id;
}

static void emit_body_block_call(bw_t *w, const call_spec_t *s)
{
    blk_t fb = bw_begin_block(w, 2u, 12u, 2u);
    { uint64_t nb[1] = { s->blocks }; bw_rec(w, 2u, 1u, nb, 1u); }
    /* 2 module function values + 1 module constant value + params. */
    uint32_t cur_vc = 3u + s->entry_params;
    for (int i = 0; i < s->nrecs; i++) {
        const crec_t *r = &s->recs[i];
        uint64_t ops[8];
        memcpy(ops, r->ops, sizeof ops);
        for (uint32_t j = 0; j < r->nops; j++)
            if (r->rel_mask & (1u << j))
                ops[j] = rel_call(cur_vc, r->ops[j]);
        bw_rec(w, 2u, r->code, ops, r->nops);
        cur_vc += r->consumes;
    }
    bw_end_block(w, fb);
}

static void build_call_fixture(bw_t *w, const call_spec_t *s)
{
    bw_init(w);
    bw_raw_magic(w);
    char blob[128];
    blob[0] = 0;
    const uint64_t decl_off = 0u;
    snprintf(blob, sizeof blob, "callee");
    const uint64_t decl_len = (uint64_t)strlen(blob);
    const uint64_t def_off = decl_len;
    strcat(blob, "entry");
    const uint64_t def_len = 5u;
    uint32_t def_vid;
    if (s->decl_first) def_vid = 1u;
    else def_vid = 0u;
    blk_t mod = bw_begin_block(w, 2u, 8u, 2u);
    { uint64_t v[1] = { 2u }; bw_rec(w, 2u, 1u, v, 1u); }
    bw_rec_chars(w, 2u, 2u, "air64-apple-macosx15.0.0");
    emit_type_block_call(w);
    emit_attr_blocks_call(w, s);
    for (int i = 0; i < 2; i++) {
        const int is_decl = s->decl_first ? (i == 0) : (i == 1);
        if (is_decl)
            emit_function_record_call(w, decl_off, decl_len, s->decl_type,
                                      s->decl_cc, s->decl_isproto,
                                      s->decl_linkage, s->decl_attr);
        else
            emit_function_record_call(w, def_off, def_len, s->entry_type,
                                      s->def_cc, 0u, s->def_linkage,
                                      s->def_attr);
    }
    {
        static const uint64_t mc[2][1] = { { TY_I32 }, { 0u } };
        static const uint32_t mcc[2] = { 1u, 4u };
        blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
        for (int i = 0; i < 2; i++)
            bw_rec(w, 2u, mcc[i], mc[i], 1u);
        bw_end_block(w, cb);
    }
    emit_metadata_block_call(w, 2u, def_vid);
    emit_body_block_call(w, s);
    bw_end_block(w, mod);
    emit_strtab_block_call(w, blob);
}

static int decode_call_fx(const bw_t *w, uint32_t flags,
                          nvmtl_air_decode_info_t *info,
                          nvmtl_air_sem_module_t *mod,
                          nvmtl_air_decode_error_t *err)
{
    memset(info, 0, sizeof *info);
    memset(err, 0, sizeof *err);
    return nvmtl_air_decode_semantic_ex(w->buf, w->bit / 8u, flags,
                                        info, mod, err);
}

static void check_module_zero(const nvmtl_air_sem_module_t *mod, const char *label)
{
    const unsigned char *p = (const unsigned char *)mod;
    int nonzero = 0;
    for (size_t i = 0; i < sizeof *mod; i++)
        if (p[i] != 0u) { nonzero = 1; break; }
    g_checks++;
    if (nonzero) {
        fprintf(stderr, "FAIL partial publish: %s\n", label);
        g_failures++;
    }
}

static const uint32_t FV = NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR;

/* Base valid declaration-first fixture:
 * declare i8 @callee(i8) nounwind readnone willreturn
 * define i8 @entry(i32 %x) { %a = trunc i32 %x to i8; %r = call i8 @callee(i8 %a); ret i8 %r }
 * Body value ids: x=3, trunc=4, call=5. Module values: decl=0, def=1, const=2. */
static void base_spec(call_spec_t *s, const cgroup_t *groups, int ngroups,
                      const crec_t *recs, int nrecs)
{
    memset(s, 0, sizeof *s);
    s->decl_type = TY_FUNC_I8_I8;
    s->entry_type = TY_FUNC_VOID_I32;
    s->decl_cc = 0u;
    s->decl_linkage = 0u;
    s->decl_attr = 1u;
    s->decl_isproto = 1u;
    s->def_linkage = 0u;
    s->def_cc = 0u;
    s->def_attr = 0u;
    s->decl_first = 1u;
    s->groups = groups;
    s->ngroups = ngroups;
    s->nlists = 2;
    s->list_groups[0][0] = 1u; s->list_lens[0] = 1;
    s->list_groups[1][0] = 2u; s->list_lens[1] = 1;
    s->recs = recs;
    s->nrecs = nrecs;
    s->entry_params = 1u;
    s->blocks = 1u;
}

static const crec_t body_nonvoid_tail[] = {
    { 3u, 3u, { 3u, TY_I8, 0u }, 1u, 1u },
    { 34u, 5u, { 2u, 0x8001u, TY_FUNC_I8_I8, 0u, 4u }, (1u << 3) | (1u << 4), 1u },
    { 10u, 0u, { 0u }, 0u, 0u },
};

static void expect_ok_call(const call_spec_t *s, uint32_t flags,
                           nvmtl_air_sem_module_t *mod, const char *label)
{
    bw_t w;
    build_call_fixture(&w, s);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *tmp = NULL;
    if (!mod) {
        tmp = (nvmtl_air_sem_module_t *)calloc(1u, sizeof *tmp);
        if (!tmp) { g_failures++; return; }
        mod = tmp;
    }
    const int rc = decode_call_fx(&w, flags, &info, mod, &err);
    g_checks++;
    if (rc != NVMTL_AIR_DECODE_OK) {
        fprintf(stderr, "FAIL %s: rc=%d (%s) block=%u record=%u bit=%zu\n",
                label, rc, nvmtl_air_decode_status_str(rc), err.block_id,
                err.record_code, err.bit_offset);
        g_failures++;
    }
    free(tmp);
}

static void expect_fail_call(const call_spec_t *s, uint32_t flags,
                             int want_status, uint32_t want_block,
                             uint32_t want_record, const char *label)
{
    bw_t w;
    build_call_fixture(&w, s);
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    if (!mod) { g_failures++; return; }
    memset(mod, 0xA5, sizeof *mod);
    const int rc = decode_call_fx(&w, flags, &info, mod, &err);
    g_checks++;
    if (rc != want_status) {
        fprintf(stderr, "FAIL %s: rc=%d (%s) expected %d (%s) block=%u record=%u bit=%zu\n",
                label, rc, nvmtl_air_decode_status_str(rc), want_status,
                nvmtl_air_decode_status_str(want_status), err.block_id,
                err.record_code, err.bit_offset);
        g_failures++;
    }
    g_checks++;
    if (err.status != want_status ||
        (want_block != UINT32_MAX && err.block_id != want_block) ||
        (want_record != UINT32_MAX && err.record_code != want_record)) {
        fprintf(stderr, "FAIL %s: err status=%d block=%u record=%u; expected %d/%u/%u\n",
                label, err.status, err.block_id, err.record_code,
                want_status, want_block, want_record);
        g_failures++;
    }
    check_module_zero(mod, label);
    free(mod);
}

static void emit_text_checked(const nvmtl_air_sem_module_t *mod, char *text,
                              size_t cap, const char *needle, const char *label)
{
    nvmtl_air_decode_error_t terr;
    size_t tlen = 0;
    const int rc = nvmtl_air_decode_to_text(mod, text, cap, &tlen, &terr);
    g_checks++;
    if (rc != NVMTL_AIR_DECODE_OK) {
        fprintf(stderr, "FAIL %s text rc=%d (%s)\n", label, rc,
                nvmtl_air_decode_status_str(rc));
        g_failures++;
        return;
    }
    if (needle) CHECK_HAS(text, needle);
}

/* ---- 1. Positive direct-call subset ---- */
static void test_positive_call(void)
{
    cgroup_t groups[2] = { grp_benign_decl(), grp_benign_call() };
    call_spec_t s;
    base_spec(&s, groups, 2, body_nonvoid_tail, 3);
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
    if (!mod) { g_failures++; return; }
    expect_ok_call(&s, FV, mod, "target-like tail direct call i8(i8) readnone");
    CHECK_EQ(mod->functions[0].inst_count, 2u);
    const nvmtl_air_sem_inst_t *ins = mod->functions[0].insts;
    CHECK_EQ(ins[0].kind, NVMTL_AIR_SEM_INST_CAST);
    CHECK_EQ(ins[1].kind, NVMTL_AIR_SEM_INST_CALL);
    CHECK_EQ(ins[1].type_id, TY_I8);
    CHECK_EQ(ins[1].value_id, 5u);
    CHECK_EQ(ins[1].operand_count, 2u);
    CHECK_EQ(ins[1].operands[0].kind, NVMTL_AIR_SEM_VALUE_FUNCTION);
    CHECK_EQ(ins[1].operands[0].type_id, TY_FUNC_I8_I8);
    CHECK_EQ(ins[1].operands[0].index, 0u); /* module value id of declaration */
    CHECK_EQ(ins[1].operands[1].kind, NVMTL_AIR_SEM_VALUE_INSTRUCTION);
    CHECK_EQ(ins[1].operands[1].index, 0u); /* cast instruction index */
    CHECK_EQ(ins[1].flags, NVMTL_AIR_SEM_INST_FLAG_TAIL);
    char text[4096];
    emit_text_checked(mod, text, sizeof text,
                      "%1 = trunc i32 %0 to i8\n", "call fixture trunc text");
    CHECK_HAS(text, "%2 = tail call i8 @f0(i8 %1)\n");
    CHECK_HAS(text, "ret void\n");
    free(mod);

    /* Non-void call result consumes one value id: the following TRUNC i64->i32
     * resolves the i64 call result (id5); if the call consumed no id it would
     * resolve the prior i8 cast (id4) and reject the widening trunc. */
    static const crec_t body_consume[] = {
        { 3u, 3u, { 3u, TY_I8, 0u }, 1u, 1u },
        { 34u, 5u, { 2u, 0x8001u, TY_FUNC_I64_I8, 0u, 4u },
          (1u << 3) | (1u << 4), 1u },
        { 3u, 3u, { 5u, TY_I32, 0u }, 1u, 1u },
        { 10u, 0u, { 0u }, 0u, 0u },
    };
    call_spec_t sc;
    base_spec(&sc, groups, 2, body_consume, 4);
    sc.decl_type = TY_FUNC_I64_I8;
    nvmtl_air_sem_module_t *mc = (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mc);
    if (mc) {
        expect_ok_call(&sc, FV, mc, "non-void call consumes one value id");
        CHECK_EQ(mc->functions[0].inst_count, 3u);
        CHECK_EQ(mc->functions[0].insts[1].kind, NVMTL_AIR_SEM_INST_CALL);
        CHECK_EQ(mc->functions[0].insts[1].value_id, 5u);
        CHECK_EQ(mc->functions[0].insts[2].kind, NVMTL_AIR_SEM_INST_CAST);
        CHECK_EQ(mc->functions[0].insts[2].operands[0].kind,
                 NVMTL_AIR_SEM_VALUE_INSTRUCTION);
        CHECK_EQ(mc->functions[0].insts[2].operands[0].index, 1u);
        emit_text_checked(mc, text, sizeof text,
                          "%2 = tail call i64 @f0(i8 %1)\n", "nonvoid call text");
        CHECK_HAS(text, "%3 = trunc i64 %2 to i32\n");
        free(mc);
    }

    /* Plain C call (no tail) with declaration second (definition id0). */
    crec_t plain[3];
    memcpy(plain, body_nonvoid_tail, sizeof plain);
    plain[1].ops[1] = 0x8000u;
    plain[1].ops[3] = 1u; /* declaration is module value id1 */
    call_spec_t s2;
    base_spec(&s2, groups, 2, plain, 3);
    s2.decl_first = 0u;
    nvmtl_air_sem_module_t *m2 = (nvmtl_air_sem_module_t *)calloc(1u, sizeof *m2);
    if (m2) {
        expect_ok_call(&s2, FV, m2, "plain C direct call declaration-second id1");
        CHECK_EQ(m2->functions[0].insts[1].flags, 0u);
        CHECK_EQ(m2->functions[0].insts[1].operands[0].index, 1u);
        emit_text_checked(m2, text, sizeof text,
                          "%2 = call i8 @f1(i8 %1)\n",
                          "plain call text");
        CHECK_HAS(text, "ret void\n");
        free(m2);
    }

    /* Void call consumes no value id: trunc -> void call -> ret trunc value. */
    static const crec_t body_void[] = {
        { 3u, 3u, { 3u, TY_I8, 0u }, 1u, 1u },
        { 34u, 5u, { 2u, 0x8000u, TY_FUNC_VOID_I8, 0u, 4u },
          (1u << 3) | (1u << 4), 0u },
        { 3u, 3u, { 4u, TY_I1, 0u }, 1u, 1u },
        { 10u, 0u, { 0u }, 0u, 0u },
    };
    call_spec_t sv;
    base_spec(&sv, groups, 2, body_void, 4);
    sv.decl_type = TY_FUNC_VOID_I8;
    nvmtl_air_sem_module_t *mv = (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mv);
    if (mv) {
        expect_ok_call(&sv, FV, mv, "void call consumes no value id");
        CHECK_EQ(mv->functions[0].inst_count, 3u);
        CHECK_EQ(mv->functions[0].insts[1].kind, NVMTL_AIR_SEM_INST_CALL);
        CHECK_EQ(mv->functions[0].insts[1].value_id, NVMTL_AIR_SEM_NO_INDEX);
        CHECK_EQ(mv->functions[0].insts[1].operand_count, 2u);
        CHECK_EQ(mv->functions[0].insts[2].kind, NVMTL_AIR_SEM_INST_CAST);
        CHECK_EQ(mv->functions[0].insts[2].operands[0].kind,
                 NVMTL_AIR_SEM_VALUE_INSTRUCTION);
        CHECK_EQ(mv->functions[0].insts[2].operands[0].index, 0u);
        emit_text_checked(mv, text, sizeof text,
                          "%1 = trunc i32 %0 to i8\n", "void call text trunc");
        CHECK_HAS(text, "  call void @f0(i8 %1)\n");
        CHECK_HAS(text, "%2 = trunc i8 %1 to i1\n");
        CHECK_HAS(text, "ret void\n");
        free(mv);
    }

    /* Zero-argument call returning i8 from module constant? Use value 4 from
     * cast? simplest: void() call then ret void on void entry. */
    static const crec_t body_zero[] = {
        { 34u, 4u, { 2u, 0x8000u, TY_FUNC_VOID_0, 0u }, (1u << 3), 0u },
        { 10u, 0u, { 0u }, 0u, 0u },
    };
    call_spec_t sz;
    base_spec(&sz, groups, 2, body_zero, 2);
    sz.decl_type = TY_FUNC_VOID_0;
    sz.entry_type = TY_FUNC_VOID_I32;
    nvmtl_air_sem_module_t *mz = (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mz);
    if (mz) {
        expect_ok_call(&sz, FV, mz, "zero-argument void call");
        CHECK_EQ(mz->functions[0].insts[0].operand_count, 1u);
        CHECK_EQ(mz->functions[0].insts[0].value_id, NVMTL_AIR_SEM_NO_INDEX);
        free(mz);
    }

    /* 2-block CFG: cast in entry block, call in block1 sees dominated arg. */
    static const crec_t body_2blk[] = {
        { 3u, 3u, { 3u, TY_I8, 0u }, 1u, 1u },
        { 11u, 1u, { 1u }, 0u, 0u },
        { 34u, 5u, { 2u, 0x8001u, TY_FUNC_I8_I8, 0u, 4u }, (1u << 3) | (1u << 4), 1u },
        { 10u, 0u, { 0u }, 0u, 0u },
    };
    call_spec_t sb;
    base_spec(&sb, groups, 2, body_2blk, 4);
    sb.blocks = 2u;
    nvmtl_air_sem_module_t *mb = (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mb);
    if (mb) {
        expect_ok_call(&sb, FV, mb, "2-block dominated call arg");
        CHECK_EQ(mb->functions[0].block_count, 2u);
        free(mb);
    }

}

/* ---- 2. Rejections: gate, flags, callee, signature, side effects ---- */
static void test_reject_call(void)
{
    cgroup_t groups[2] = { grp_benign_decl(), grp_benign_call() };
    call_spec_t s;
    base_spec(&s, groups, 2, body_nonvoid_tail, 3);

    static const crec_t gate_body[] = {
        { 34u, 5u, { 2u, 0x8000u, TY_FUNC_I32_I32, 0u, 3u },
          (1u << 3) | (1u << 4), 1u },
        { 10u, 0u, { 0u }, 0u, 0u },
    };
    call_spec_t sg;
    base_spec(&sg, groups, 2, gate_body, 2);
    sg.decl_type = TY_FUNC_I32_I32;
    expect_fail_call(&sg, 0u, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                     12u, 34u, "call without FLOAT_VECTOR gate");
    nvmtl_air_sem_module_t *mgate =
        (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mgate);
    if (mgate) {
        expect_ok_call(&sg, FV, mgate, "gate control call with FLOAT_VECTOR");
        free(mgate);
    }

    /* cc_info flag validation. */
    crec_t r[3];
    memcpy(r, body_nonvoid_tail, sizeof r);
    r[1].ops[1] = 0x8010u; /* fastcc */
    base_spec(&s, groups, 2, r, 3);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                     12u, 34u, "fastcc call cc_info rejected");
    memcpy(r, body_nonvoid_tail, sizeof r);
    r[1].ops[1] = 0xC001u; /* musttail bit */
    base_spec(&s, groups, 2, r, 3);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                     12u, 34u, "musttail cc_info rejected");
    memcpy(r, body_nonvoid_tail, sizeof r);
    r[1].ops[1] = 0x8002u; /* unknown low bit */
    base_spec(&s, groups, 2, r, 3);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                     12u, 34u, "unknown cc_info bit rejected");
    memcpy(r, body_nonvoid_tail, sizeof r);
    r[1].ops[1] = 0u;
    base_spec(&s, groups, 2, r, 3);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                     12u, 34u, "missing 0x8000 cc_info base rejected");

    /* Declaration calling convention / linkage restrictions. */
    base_spec(&s, groups, 2, body_nonvoid_tail, 3);
    s.decl_cc = 8u;
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                     12u, 34u, "fastcc declaration rejected");
    base_spec(&s, groups, 2, body_nonvoid_tail, 3);
    s.decl_linkage = 3u;
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                     12u, 34u, "internal declaration linkage rejected");

    /* Callee relative reference: zero, out-of-range, indirect, definition. */
    memcpy(r, body_nonvoid_tail, sizeof r);
    r[1].ops[3] = 0u;
    r[1].rel_mask = (1u << 4); /* keep only arg relative */
    base_spec(&s, groups, 2, r, 3);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                     12u, 34u, "callee relative zero rejected");
    memcpy(r, body_nonvoid_tail, sizeof r);
    r[1].ops[3] = 999u;
    r[1].rel_mask = (1u << 4);
    base_spec(&s, groups, 2, r, 3);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                     12u, 34u, "callee relative out-of-range rejected");
    /* Indirect via argument x (abs id3): relative at cur_vc=5 -> rel2. */
    memcpy(r, body_nonvoid_tail, sizeof r);
    r[1].ops[3] = 3u; /* abs argument id */
    base_spec(&s, groups, 2, r, 3);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                     12u, 34u, "indirect call through argument rejected");
    /* Indirect via cast instruction (abs id4). */
    memcpy(r, body_nonvoid_tail, sizeof r);
    r[1].ops[3] = 4u;
    base_spec(&s, groups, 2, r, 3);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                     12u, 34u, "indirect call through instruction rejected");
    /* Direct call to the definition value id1. */
    memcpy(r, body_nonvoid_tail, sizeof r);
    r[1].ops[3] = 1u;
    base_spec(&s, groups, 2, r, 3);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                     12u, 34u, "call to definition rejected");

    /* Signature checks. */
    memcpy(r, body_nonvoid_tail, sizeof r);
    r[1].ops[2] = TY_FUNC_I8_I32; /* fnty mismatch declaration type */
    base_spec(&s, groups, 2, r, 3);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                     12u, 34u, "fnty mismatch rejected");
    base_spec(&s, groups, 2, body_nonvoid_tail, 3);
    s.decl_type = TY_FUNC_I8_I32; /* declaration type wrong vs fnty */
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                     12u, 34u, "declaration type mismatch rejected");
    /* Wrong arg type: pass x (i32 id3) directly to i8 parameter. */
    static const crec_t wrong_arg[] = {
        { 34u, 5u, { 2u, 0x8000u, TY_FUNC_I8_I8, 0u, 3u }, (1u << 3) | (1u << 4), 1u },
        { 10u, 0u, { 0u }, 0u, 0u },
    };
    base_spec(&s, groups, 2, wrong_arg, 2);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                     12u, 34u, "wrong argument type i32->i8 rejected");
    /* Wrong argument count: no arg for one-param declaration. */
    static const crec_t no_arg[] = {
        { 34u, 4u, { 2u, 0x8000u, TY_FUNC_I8_I8, 0u }, (1u << 3), 1u },
        { 10u, 0u, { 0u }, 0u, 0u },
    };
    base_spec(&s, groups, 2, no_arg, 2);
    /* ret i8 references call id4 (cur_vc: base4, call consumes ->5? ret rel?) */
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                     12u, 34u, "missing argument count rejected");
    /* Extra argument for one-param declaration. */
    static const crec_t extra_arg[] = {
        { 3u, 3u, { 3u, TY_I8, 0u }, 1u, 1u },
        { 34u, 6u, { 2u, 0x8000u, TY_FUNC_I8_I8, 0u, 4u, 4u },
          (1u << 3) | (1u << 4) | (1u << 5), 1u },
        { 10u, 0u, { 0u }, 0u, 0u },
    };
    base_spec(&s, groups, 2, extra_arg, 3);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                     12u, 34u, "extra argument count rejected");
    /* 4 parameters exceed fixed 4-operand instruction layout (3 args max). */
    static const crec_t four_param[] = {
        { 34u, 8u, { 2u, 0x8000u, TY_FUNC_VOID_4I8, 0u, 0u, 0u, 0u, 0u },
          (1u << 3), 0u },
    };
    base_spec(&s, groups, 2, four_param, 1);
    s.decl_type = TY_FUNC_VOID_4I8;
    s.entry_type = TY_FUNC_VOID_I32;
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                     12u, 34u, "4-parameter call exceeds operand budget");

    /* Malformed count < 4. */
    static const crec_t too_short[] = {
        { 34u, 3u, { 2u, 0x8000u, TY_FUNC_I8_I8 }, 0u, 0u },
    };
    base_spec(&s, groups, 2, too_short, 1);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                     12u, 34u, "call record count<4 rejected");

    /* Argument relative zero and out-of-range. */
    static const crec_t arg_zero[] = {
        { 34u, 5u, { 2u, 0x8000u, TY_FUNC_I8_I8, 0u, 0u },
          (1u << 3), 1u },
        { 10u, 0u, { 0u }, 0u, 0u },
    };
    base_spec(&s, groups, 2, arg_zero, 2);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                     12u, 34u, "argument relative zero rejected");
    static const crec_t arg_oob[] = {
        { 34u, 5u, { 2u, 0x8000u, TY_FUNC_I8_I8, 0u, 777u },
          (1u << 3), 1u },
        { 10u, 0u, { 0u }, 0u, 0u },
    };
    base_spec(&s, groups, 2, arg_oob, 2);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                     12u, 34u, "argument relative out-of-range rejected");
    /* Argument references module function value (abs id0). */
    static const crec_t arg_fn[] = {
        { 34u, 5u, { 2u, 0x8000u, TY_FUNC_I8_I8, 0u, 0u },
          (1u << 3) | (1u << 4), 1u },
        { 10u, 0u, { 0u }, 0u, 0u },
    };
    base_spec(&s, groups, 2, arg_fn, 2);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                     12u, 34u, "function-valued argument rejected");
    /* Constant i32 module value as i8 arg -> exact type mismatch. */
    static const crec_t arg_const[] = {
        { 34u, 5u, { 2u, 0x8000u, TY_FUNC_I8_I8, 0u, 2u },
          (1u << 3) | (1u << 4), 1u },
        { 10u, 0u, { 0u }, 0u, 0u },
    };
    base_spec(&s, groups, 2, arg_const, 2);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                     12u, 34u, "constant type mismatch argument rejected");

    /* Attribute side-effect proof requirements. */
    cgroup_t bad_decl = grp_benign_decl();
    for (uint32_t i = 0; i < bad_decl.nattrs; i += 2)
        if (bad_decl.attrs[i + 1] == 20u) bad_decl.attrs[i + 1] = 18u; /* drop readnone */
    cgroup_t bg1[2] = { bad_decl, grp_benign_call() };
    base_spec(&s, bg1, 2, body_nonvoid_tail, 3);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                     12u, 34u, "declaration without readnone rejected");
    cgroup_t bad_will = grp_benign_decl();
    for (uint32_t i = 0; i < bad_will.nattrs; i += 2)
        if (bad_will.attrs[i + 1] == 61u) bad_will.attrs[i + 1] = 18u;
    cgroup_t bg2[2] = { bad_will, grp_benign_call() };
    base_spec(&s, bg2, 2, body_nonvoid_tail, 3);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                     12u, 34u, "declaration without willreturn rejected");
    cgroup_t bad_nw = grp_benign_decl();
    for (uint32_t i = 0; i < bad_nw.nattrs; i += 2)
        if (bad_nw.attrs[i + 1] == 18u) bad_nw.attrs[i + 1] = 20u;
    cgroup_t bg3[2] = { bad_nw, grp_benign_call() };
    base_spec(&s, bg3, 2, body_nonvoid_tail, 3);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                     12u, 34u, "declaration without nounwind rejected");
    cgroup_t bad_call = grp_benign_call();
    grp_enum(&bad_call, 17u); /* noreturn unknown side-effect attr */
    cgroup_t bg4[2] = { grp_benign_decl(), bad_call };
    base_spec(&s, bg4, 2, body_nonvoid_tail, 3);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                     12u, 34u, "call-site unknown/noreturn attr rejected");
    cgroup_t bad_idx = grp_benign_call();
    bad_idx.index = 0u; /* return-index group, not function-index */
    cgroup_t bg5[2] = { grp_benign_decl(), bad_idx };
    base_spec(&s, bg5, 2, body_nonvoid_tail, 3);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                     12u, 34u, "non-function-index attr group rejected");
    cgroup_t str_grp = grp_benign_decl();
    grp_str(&str_grp, "target-features");
    cgroup_t bg6[2] = { str_grp, grp_benign_call() };
    base_spec(&s, bg6, 2, body_nonvoid_tail, 3);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                     12u, 34u, "string attribute unknown side effect rejected");
    /* Declaration has no attribute list id -> lacks readnone proof. */
    base_spec(&s, groups, 2, body_nonvoid_tail, 3);
    s.decl_attr = 0u;
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                     12u, 34u, "declaration without attr list rejected");
    /* Call-site list referencing missing list id. */
    base_spec(&s, groups, 2, body_nonvoid_tail, 3);
    s.recs = body_nonvoid_tail;
    crec_t bad_list[3];
    memcpy(bad_list, body_nonvoid_tail, sizeof bad_list);
    bad_list[1].ops[0] = 9u;
    base_spec(&s, groups, 2, bad_list, 3);
    expect_fail_call(&s, FV, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                     12u, 34u, "call-site attr list out of range rejected");
}


static void test_contract_and_truncation(void)
{
    CHECK_EQ(sizeof(nvmtl_air_sem_module_t), 1241496u);
    CHECK_EQ(sizeof(nvmtl_air_sem_function_t), 7472u);
    CHECK_EQ(sizeof(nvmtl_air_sem_inst_t), 84u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_MODULE_BYTES, 1280u * 1024u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_INSTRS, 16u);
    CHECK_EQ(NVMTL_AIR_SEM_MAX_INST_OPERANDS, 4u);
    CHECK_EQ(NVMTL_AIR_SEM_INST_CALL, 12u);
    CHECK_EQ(NVMTL_AIR_SEM_INST_FLAG_TAIL, 0x10u);
    CHECK(NVMTL_AIR_SEM_INST_CALL != NVMTL_AIR_SEM_INST_BR &&
          NVMTL_AIR_SEM_INST_CALL != NVMTL_AIR_SEM_INST_CBR &&
          NVMTL_AIR_SEM_INST_CALL != NVMTL_AIR_SEM_INST_INSERTVALUE &&
          NVMTL_AIR_SEM_INST_CALL != NVMTL_AIR_SEM_INST_EXTRACTELT &&
          NVMTL_AIR_SEM_INST_CALL != NVMTL_AIR_SEM_INST_LSHR &&
          NVMTL_AIR_SEM_INST_CALL != NVMTL_AIR_SEM_INST_AND);
    cgroup_t groups[2] = { grp_benign_decl(), grp_benign_call() };
    call_spec_t s;
    base_spec(&s, groups, 2, body_nonvoid_tail, 3);
    bw_t w;
    build_call_fixture(&w, &s);
    const size_t full = w.bit / 8u;
    CHECK(full > 16u);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    static nvmtl_air_sem_module_t mod;
    memset(&mod, 0x5a, sizeof mod);
    const int rc = nvmtl_air_decode_semantic_ex(w.buf, full - 1u, FV,
                                                &info, &mod, &err);
    CHECK(rc != NVMTL_AIR_DECODE_OK);
    check_module_zero(&mod, "item412 truncated input no partial publish");
}

/* ---- 3. Stack / allocation hooks ---- */
#ifndef ITEM412_SANITIZER
static int g_stack_rc;
static size_t g_stack_size;
static void *stack_worker(void *arg)
{
    (void)arg;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) == 0) {
        if (pthread_attr_getstacksize(&attr, &g_stack_size) != 0)
            g_stack_size = 0;
        pthread_attr_destroy(&attr);
    }
    cgroup_t groups[2] = { grp_benign_decl(), grp_benign_call() };
    call_spec_t s;
    base_spec(&s, groups, 2, body_nonvoid_tail, 3);
    bw_t w;
    build_call_fixture(&w, &s);
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1u, sizeof *mod);
    if (!mod) { g_stack_rc = -1; return NULL; }
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    g_stack_rc = decode_call_fx(&w, FV, &info, mod, &err);
    if (g_stack_rc == NVMTL_AIR_DECODE_OK &&
        (mod->functions[0].inst_count != 2u ||
         mod->functions[0].insts[1].kind != NVMTL_AIR_SEM_INST_CALL))
        g_stack_rc = -2;
    free(mod);
    return NULL;
}
static void test_stack_512k(void)
{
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
    CHECK_EQ(g_stack_rc, NVMTL_AIR_DECODE_OK);
    CHECK_EQ(g_stack_size, (size_t)(512u * 1024u));
    pthread_attr_destroy(&attr);
}
#endif

#ifdef ITEM412_ALLOC_HOOK
extern void *item412_test_calloc(size_t count, size_t size);
extern void item412_test_free(void *p);
static int g_alloc_calls;
static int g_free_calls;
static int g_live;
static int g_bad_args;
static int g_fail_on_call;
void *item412_test_calloc(size_t count, size_t size)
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
void item412_test_free(void *p)
{
    if (p) { g_free_calls++; g_live--; }
    free(p);
}
static void test_allocation_failures_412(void)
{
    cgroup_t groups[2] = { grp_benign_decl(), grp_benign_call() };
    call_spec_t s;
    base_spec(&s, groups, 2, body_nonvoid_tail, 3);
    bw_t w;
    build_call_fixture(&w, &s);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    static nvmtl_air_sem_module_t mod;
    g_fail_on_call = 0; g_alloc_calls = 0; g_free_calls = 0;
    g_live = 0; g_bad_args = 0;
    memset(&mod, 0, sizeof mod);
    CHECK_EQ(decode_call_fx(&w, FV, &info, &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(g_alloc_calls, 2);
    CHECK_EQ(g_free_calls, 2);
    CHECK_EQ(g_live, 0);
    CHECK_EQ(g_bad_args, 0);
    CHECK_EQ(mod.functions[0].insts[1].kind, NVMTL_AIR_SEM_INST_CALL);
    for (int fail = 1; fail <= 2; fail++) {
        g_fail_on_call = fail; g_alloc_calls = 0; g_free_calls = 0;
        g_live = 0; g_bad_args = 0;
        memset(&mod, 0x5a, sizeof mod);
        CHECK_EQ(decode_call_fx(&w, FV, &info, &mod, &err),
                 NVMTL_AIR_DECODE_ERR_NOMEM);
        CHECK_EQ(err.status, NVMTL_AIR_DECODE_ERR_NOMEM);
        CHECK_EQ(g_alloc_calls, 2);
        CHECK_EQ(g_free_calls, 1);
        CHECK_EQ(g_live, 0);
        CHECK_EQ(g_bad_args, 0);
        check_module_zero(&mod, "item412 NOMEM no partial publish");
    }
    g_fail_on_call = 0; g_alloc_calls = 0; g_free_calls = 0;
    g_live = 0; g_bad_args = 0;
    memset(&mod, 0, sizeof mod);
    CHECK_EQ(decode_call_fx(&w, FV, &info, &mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(g_live, 0);
    CHECK_EQ(g_bad_args, 0);
    CHECK_EQ(mod.functions[0].insts[1].kind, NVMTL_AIR_SEM_INST_CALL);
}
#endif

int main(void)
{
    test_positive_call();
    test_reject_call();
    test_contract_and_truncation();
#ifndef ITEM412_SANITIZER
    test_stack_512k();
#endif
#ifdef ITEM412_ALLOC_HOOK
    test_allocation_failures_412();
#endif
    if (g_failures) {
        fprintf(stderr, "test_item412_air_call_subset: %d failures\n", g_failures);
        return 1;
    }
#ifdef ITEM412_ALLOC_HOOK
    printf("item412 alloc hook: OK (%d checks)\n", g_checks);
#else
    printf("test_item412_air_call_subset: OK (%d checks normal)\n", g_checks);
#endif
    return 0;
}
