/*
 * NullArc - Item 383 AIR gateway passthrough rejection and named-parameter
 * zero-index regression tests.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hand-authored LLVM bitstream fixtures (no LLVM code or tools). Verifies:
 *   - legal control: a constant <4 x float> fragment (NULL/zeroinitializer)
 *     with the exact 4-operand RT0 output descriptor passes decoder, canonical
 *     text emitter and the strict gateway cold/warm path;
 *   - the Item 380/383 named-parameter CST_CODE_NULL i32 zero fix keeps a
 *     1-argument <4 x float> fragment decodable (INTEGER 0 and NULL i32 both
 *     accepted), while the strict gateway still rejects its parameter return
 *     with GUARD_RETURN (return_const_index == NO_INDEX; argument return is
 *     not a constant-color return); 2-argument passthrough has the same
 *     GUARD_RETURN;
 *   - independent gap axes: wrong expected stage (GUARD_STAGE), wrong return
 *     type i32 (GUARD_RETURN), 2 parameters with valid constant return
 *     (GUARD_METADATA), 5-operand RT0 output descriptor (GUARD_METADATA);
 *   - decode-time negatives: wrong index type (pointer NULL), metadata VALUE
 *     type mismatch, out-of-range named reference, illegal node operand
 *     reference, non-executable UNDEF/POISON return, truncated bitstream;
 *   - every decode failure leaves the module zero-published and every gateway
 *     failure zeroes the result, sets decode/guard diagnostics, emits no text
 *     and creates no cache record.
 */
#include "nvmtl_air_decode.h"
#include "nvmtl_air_gateway.h"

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

/* Fixture modes. */
enum {
    RET_CONST_ZERO = 0,  /* 0 params, ret <4 x float> NULL (zeroinitializer) */
    RET_ARG0 = 1,        /* returns parameter 0 */
    RET_ARG1 = 2,        /* returns parameter 1 (requires 2 params) */
    RET_CONST_I32 = 3,   /* 0 params, ret i32 constant 0 */
    RET_UNDEF = 4,       /* 0 params, ret <4 x float> UNDEF (non-executable) */
    RET_POISON = 5       /* 0 params, ret <4 x float> POISON (non-executable) */
};

enum {
    MUT_NONE = 0,
    MUT_IDX_NULL = 1,          /* input arg index 0 encoded CST_CODE_NULL i32 */
    MUT_IDX_PTR_NULL = 2,      /* arg index constant is ptr NULL (wrong type) */
    MUT_VALUE_TYPE_MISMATCH = 3, /* metadata VALUE type != constant type */
    MUT_NAMED_REF_OOB = 4,     /* entry node operand out of metadata range */
    MUT_ARG_REF_STRING = 5,    /* arg node operand points to a string record */
    MUT_OUTPUT_5_OPERANDS = 6  /* sample-122-shaped 5-operand RT0 descriptor */
};

typedef struct {
    const char *stage;
    uint32_t nparams;
    int ret_mode;
    int mutation;
    uint32_t truncate_bits;
} spec_t;

static uint64_t enc_signed(int64_t v)
{
    if (v >= 0) return (uint64_t)v << 1;
    return ((uint64_t)(-v) << 1) | 1u;
}

static void emit_types(bw_t *w, const spec_t *s)
{
    blk_t b = bw_begin_block(w, 2u, 17u, 2u);
    uint64_t ne[1] = { 6u };
    bw_rec(w, 2u, 1u, ne, 1u);
    bw_rec(w, 2u, 2u, NULL, 0u);                 /* 0: void */
    uint64_t iw[1] = { 32u };
    bw_rec(w, 2u, 7u, iw, 1u);                   /* 1: i32 */
    bw_rec(w, 2u, 3u, NULL, 0u);                 /* 2: float */
    uint64_t vec[2] = { 4u, 2u };
    bw_rec(w, 2u, 12u, vec, 2u);                 /* 3: <4 x float> */
    uint64_t fn[8];
    uint32_t fn_n = 0u;
    fn[fn_n++] = 0u;                             /* vararg = 0 */
    fn[fn_n++] = (s->ret_mode == RET_CONST_I32) ? 1u : 3u;
    for (uint32_t i = 0; i < s->nparams; i++) fn[fn_n++] = 3u;
    bw_rec(w, 2u, 21u, fn, fn_n);                /* 4: function type */
    uint64_t as0[1] = { 0u };
    bw_rec(w, 2u, 25u, as0, 1u);                 /* 5: opaque ptr addrspace(0) */
    bw_end_block(w, b);
}

static void emit_function_record(bw_t *w, const spec_t *s)
{
    uint64_t fn[19];
    memset(fn, 0, sizeof fn);
    fn[0] = 0u;                                  /* "entry" at STRTAB offset 0 */
    fn[1] = 5u;
    fn[2] = 4u;                                  /* function type 4 */
    (void)s;
    bw_rec(w, 2u, 8u, fn, 19u);
}

typedef struct {
    uint32_t val_zero;
    uint32_t val_one;
    uint32_t val_ret;
    uint32_t ty_zero;
    uint32_t ty_one;
    uint32_t ty_ret;
    uint32_t total_values;
} const_layout_t;

static void emit_constants(bw_t *w, const spec_t *s, const_layout_t *out)
{
    blk_t b = bw_begin_block(w, 2u, 11u, 2u);
    uint64_t next_vid = 1u; /* value 0 is the function record */
    uint32_t cur_type = UINT32_MAX;
    const uint32_t type_i32 = 1u, type_vec = 3u, type_ptr = 5u;
    /* Constant 0 for i32 (always; used for metadata RT index and arg 0). */
    if (cur_type != type_i32) {
        uint64_t t[1] = { type_i32 };
        bw_rec(w, 2u, 1u, t, 1u);
        cur_type = type_i32;
    }
    if (s->mutation == MUT_IDX_PTR_NULL) {
        /* Wrong-type pointer NULL later; still emit i32 zero for outputs. */
        uint64_t z = enc_signed(0);
        bw_rec(w, 2u, 4u, &z, 1u);
        out->val_zero = (uint32_t)next_vid++;
        const uint32_t ptr_val = (uint32_t)next_vid++;
        uint64_t t[1] = { type_ptr };
        bw_rec(w, 2u, 1u, t, 1u);
        cur_type = type_ptr;
        bw_rec(w, 2u, 2u, NULL, 0u);             /* NULL ptr */
        out->val_one = ptr_val;                  /* index value = ptr NULL */
        out->val_ret = 0u;
        out->ty_zero = type_i32;
        out->ty_one = type_ptr;
        out->ty_ret = type_i32;
        out->total_values = (uint32_t)next_vid;
        bw_end_block(w, b);
        return;
    }
    if (s->mutation == MUT_IDX_NULL) {
        bw_rec(w, 2u, 2u, NULL, 0u);             /* CST_CODE_NULL i32 zero */
    } else {
        uint64_t z = enc_signed(0);
        bw_rec(w, 2u, 4u, &z, 1u);               /* CST_CODE_INTEGER 0 */
    }
    out->val_zero = (uint32_t)next_vid++;
    out->ty_zero = type_i32;
    out->val_one = 0u;
    out->ty_one = type_i32;
    if (s->nparams >= 2u) {
        uint64_t one = enc_signed(1);
        bw_rec(w, 2u, 4u, &one, 1u);
        out->val_one = (uint32_t)next_vid++;
    }
    out->val_ret = 0u;
    out->ty_ret = type_i32;
    switch (s->ret_mode) {
    case RET_CONST_ZERO:
        if (cur_type != type_vec) {
            uint64_t t[1] = { type_vec };
            bw_rec(w, 2u, 1u, t, 1u);
            cur_type = type_vec;
        }
        bw_rec(w, 2u, 2u, NULL, 0u);             /* CST_CODE_NULL vector */
        out->val_ret = (uint32_t)next_vid++;
        out->ty_ret = type_vec;
        break;
    case RET_UNDEF:
    case RET_POISON:
        if (cur_type != type_vec) {
            uint64_t t[1] = { type_vec };
            bw_rec(w, 2u, 1u, t, 1u);
            cur_type = type_vec;
        }
        bw_rec(w, 2u, (s->ret_mode == RET_UNDEF) ? 3u : 26u, NULL, 0u);
        out->val_ret = (uint32_t)next_vid++;
        out->ty_ret = type_vec;
        break;
    case RET_CONST_I32:
        out->val_ret = out->val_zero;
        out->ty_ret = type_i32;
        break;
    default:
        break;
    }
    out->total_values = (uint32_t)next_vid;
    bw_end_block(w, b);
}

/* Emit metadata block. Returns count via out_md_count and the entry node
 * index via out_entry_md; out_idx_md gives the argument-index VALUE metadata
 * index (0-based) for gateway checks. */
typedef struct {
    uint32_t md_count;
    uint32_t entry_md;
    uint32_t idx_md;
} md_layout_t;

static uint32_t md_add_str(bw_t *w, uint32_t *idx, const char *s)
{
    const uint32_t mine = (*idx)++;
    bw_rec_chars(w, MDW, 1u, s);                 /* MD_STRING_OLD */
    return mine;
}
static uint32_t md_add_value(bw_t *w, uint32_t *idx, uint32_t ty, uint32_t vid)
{
    const uint32_t mine = (*idx)++;
    uint64_t op[2] = { ty, vid };
    bw_rec(w, MDW, 2u, op, 2u);
    return mine;
}
static uint32_t md_add_node(bw_t *w, uint32_t *idx,
                            const uint64_t *ops, uint32_t nops)
{
    const uint32_t mine = (*idx)++;
    bw_rec(w, MDW, 3u, ops, nops);
    return mine;
}

static void emit_metadata(bw_t *w, const spec_t *s, const const_layout_t *cl,
                          md_layout_t *out)
{
    uint32_t idx = 0u;
    blk_t b = bw_begin_block(w, 2u, 15u, MDW);
    const uint32_t s_rt = md_add_str(w, &idx, "air.render_target");
    const uint32_t s_tn = md_add_str(w, &idx, "air.arg_type_name");
    const uint32_t s_f4 = md_add_str(w, &idx, "float4");
    const uint32_t v_zero = md_add_value(w, &idx, cl->ty_zero, cl->val_zero);
    uint32_t v_one = 0u;
    if (s->nparams >= 2u)
        v_one = md_add_value(w, &idx, cl->ty_one, cl->val_one);
    const uint32_t idx_val_md = (s->mutation == MUT_IDX_PTR_NULL)
        ? md_add_value(w, &idx, cl->ty_one, cl->val_one)
        : v_zero;
    /* Input argument descriptors: one operand naming the index constant. */
    uint32_t arg_md[4] = { 0, 0, 0, 0 };
    for (uint32_t i = 0; i < s->nparams; i++) {
        uint64_t op[1];
        if (s->mutation == MUT_ARG_REF_STRING && i == 0u)
            op[0] = (uint64_t)s_rt + 1u;             /* string record, not VALUE */
        else
            op[0] = (uint64_t)(i == 0u ? idx_val_md : v_one) + 1u;
        arg_md[i] = md_add_node(w, &idx, op, 1u);
    }
    /* Output descriptor: exact 4-operand RT0 shape, or 5-operand
     * sample-122 shape; the outputs NODE wraps exactly one descriptor. */
    uint32_t out_desc;
    if (s->mutation == MUT_OUTPUT_5_OPERANDS) {
        uint64_t op[5] = {
            (uint64_t)s_rt + 1u, (uint64_t)v_zero + 1u, (uint64_t)v_zero + 1u,
            (uint64_t)s_tn + 1u, (uint64_t)s_f4 + 1u
        };
        out_desc = md_add_node(w, &idx, op, 5u);
    } else {
        uint64_t op[4] = {
            (uint64_t)s_rt + 1u, (uint64_t)v_zero + 1u,
            (uint64_t)s_tn + 1u, (uint64_t)s_f4 + 1u
        };
        out_desc = md_add_node(w, &idx, op, 4u);
    }
    uint64_t out_wrap[1] = { (uint64_t)out_desc + 1u };
    const uint32_t out_md = md_add_node(w, &idx, out_wrap, 1u);
    /* Inputs NODE. */
    uint64_t in_op[4] = { 0, 0, 0, 0 };
    for (uint32_t i = 0; i < s->nparams; i++) in_op[i] = (uint64_t)arg_md[i] + 1u;
    const uint32_t in_md = md_add_node(w, &idx, in_op, s->nparams);
    /* Function VALUE metadata: function type 4, function value id 0. */
    const uint32_t fn_md = md_add_value(w, &idx, 4u, 0u);
    if (s->mutation == MUT_VALUE_TYPE_MISMATCH) {
        /* VALUE metadata claims i32 but references a vector-typed constant. */
        (void)md_add_value(w, &idx, 1u, cl->val_ret ? cl->val_ret : cl->val_zero);
    }
    /* Entry NODE. */
    uint64_t ev[3] = {
        (uint64_t)fn_md + 1u, (uint64_t)out_md + 1u, (uint64_t)in_md + 1u
    };
    if (s->mutation == MUT_NAMED_REF_OOB) ev[0] = (uint64_t)idx + 64u;
    const uint32_t entry_md = md_add_node(w, &idx, ev, 3u);
    /* Named metadata: NAME "air.fragment" immediately followed by NAMED_NODE. */
    bw_rec_chars(w, MDW, 4u, s->stage);
    uint64_t nref[1] = { (uint64_t)entry_md };
    if (s->mutation == MUT_NAMED_REF_OOB) nref[0] = (uint64_t)entry_md + 32u;
    bw_rec(w, MDW, 10u, nref, 1u);
    bw_end_block(w, b);
    out->md_count = idx;
    out->entry_md = entry_md;
    out->idx_md = idx_val_md;
}

static void emit_function_body(bw_t *w, const spec_t *s, const const_layout_t *cl)
{
    blk_t b = bw_begin_block(w, 2u, 12u, 2u);
    uint64_t nb = 1u;
    bw_rec(w, 2u, 1u, &nb, 1u);                 /* DECLAREBLOCKS 1 */
    const uint32_t total = cl->total_values + s->nparams;
    uint32_t val_id = 0u;
    switch (s->ret_mode) {
    case RET_CONST_ZERO:
    case RET_UNDEF:
    case RET_POISON:
    case RET_CONST_I32:
        val_id = cl->val_ret;
        break;
    case RET_ARG0:
        val_id = cl->total_values + 0u;
        break;
    case RET_ARG1:
        val_id = cl->total_values + 1u;
        break;
    default:
        break;
    }
    uint64_t rel = (uint64_t)(total - val_id);
    bw_rec(w, 2u, 10u, &rel, 1u);               /* RET */
    bw_end_block(w, b);
}

static void emit_strtab(bw_t *w)
{
    static const char nm[] = "entryx";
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

static void build_module(bw_t *w, const spec_t *s, md_layout_t *ml)
{
    const_layout_t cl;
    memset(&cl, 0, sizeof cl);
    bw_init(w);
    bw_raw_magic(w);
    blk_t mod = bw_begin_block(w, 2u, 8u, 2u);
    uint64_t ver[1] = { 2u };
    bw_rec(w, 2u, 1u, ver, 1u);
    emit_types(w, s);
    emit_function_record(w, s);
    emit_constants(w, s, &cl);
    emit_metadata(w, s, &cl, ml);
    emit_function_body(w, s, &cl);
    bw_end_block(w, mod);
    emit_strtab(w);
    if (s->truncate_bits > 0u) {
        if (w->bit > s->truncate_bits) w->bit -= s->truncate_bits;
        else w->bit = 0u;
    }
}

static int decode_buf(const bw_t *w, nvmtl_air_decode_info_t *info,
                      nvmtl_air_sem_module_t *mod,
                      nvmtl_air_decode_error_t *err)
{
    memset(info, 0, sizeof *info);
    memset(mod, 0, sizeof *mod);
    memset(err, 0, sizeof *err);
    return nvmtl_air_decode_semantic_ex(w->buf, w->bit / 8u,
                                        NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                                        info, mod, err);
}

static void check_zero_module(const nvmtl_air_sem_module_t *mod)
{
    CHECK_EQ(mod->md_count, 0u);
    CHECK_EQ(mod->const_count, 0u);
    CHECK_EQ(mod->value_count, 0u);
    CHECK_EQ(mod->type_count, 0u);
    CHECK_EQ(mod->func_count, 0u);
    CHECK_EQ(mod->air_stage, NVMTL_AIR_SEM_STAGE_NONE);
    CHECK_EQ(mod->air_entry_node, 0u);
    CHECK_EQ(mod->air_entry_function, 0u);
    CHECK_EQ(mod->air_outputs_node, 0u);
    CHECK_EQ(mod->air_inputs_node, 0u);
    CHECK_EQ(mod->air_entry_name[0], 0);
}

static void check_zero_result(const nvmtl_air_gateway_result_t *res)
{
    CHECK(res->text == NULL);
    CHECK_EQ(res->text_len, 0u);
    CHECK_EQ(res->source, 0u);
    CHECK_EQ(res->stage, 0u);
    CHECK_EQ(res->entry_name[0], 0);
}

static void spec_init(spec_t *s, const char *stage, uint32_t nparams,
                      int ret_mode, int mutation)
{
    memset(s, 0, sizeof *s);
    s->stage = stage;
    s->nparams = nparams;
    s->ret_mode = ret_mode;
    s->mutation = mutation;
}

static void legal_control(const char *cache_dir)
{
    bw_t w;
    md_layout_t ml;
    spec_t sp;
    spec_init(&sp, "air.fragment", 0u, RET_CONST_ZERO, MUT_NONE);
    build_module(&w, &sp, &ml);

    nvmtl_air_decode_info_t info;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    nvmtl_air_decode_error_t err;
    if (!mod) { g_failures++; return; }
    int rc = decode_buf(&w, &info, mod, &err);
    if (rc != 0) fprintf(stderr, "legal_control decode rc=%d status=%d block=%u rec=%u bit=%zu\n", rc, err.status, err.block_id, err.record_code, err.bit_offset);
    CHECK_EQ(rc, 0);
    CHECK_EQ(err.status, 0);
    CHECK_EQ(mod->air_stage, NVMTL_AIR_SEM_STAGE_FRAGMENT);
    CHECK(strcmp(mod->air_entry_name, "air.fragment") == 0);
    CHECK_EQ(mod->func_count, 1u);
    CHECK_EQ(mod->functions[0].param_count, 0u);
    CHECK_EQ(mod->functions[0].ret_type, 3u);
    CHECK(mod->functions[0].return_const_index != NVMTL_AIR_SEM_NO_INDEX);
    CHECK_EQ(mod->constants[mod->functions[0].return_const_index].executable, 1u);

    char text[NVMTL_AIR_SEM_MAX_TEXT];
    size_t tlen = 0u;
    nvmtl_air_decode_error_t terr;
    rc = nvmtl_air_decode_to_text(mod, text, sizeof text, &tlen, &terr);
    CHECK_EQ(rc, 0);
    CHECK(strstr(text, "define <4 x float> @entry() {\n") != NULL);
    CHECK(strstr(text, "ret <4 x float> zeroinitializer\n") != NULL);

    nvmtl_air_gateway_result_t res;
    nvmtl_air_gateway_diag_t d;
    rc = nullarc_air_gateway_bytes_to_text_auto(
        w.buf, w.bit / 8u, 0u, NULL, cache_dir, 0u, &res, &d);
    if (rc != 0) {
        fprintf(stderr, "legal_control gateway rc=%d guard=%u decode=%d\n",
                rc, d.guard_reason, d.decode_status);
    }
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(d.status, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(d.guard_reason, NVMTL_AIR_GATEWAY_GUARD_OK);
    CHECK_EQ(d.decode_status, 0);
    CHECK_EQ(d.stage, NVMTL_AIR_GATEWAY_STAGE_FRAGMENT);
    CHECK_EQ(res.source, NVMTL_AIR_GATEWAY_SOURCE_COLD);
    CHECK(res.text != NULL && res.text_len > 0u);
    CHECK(strstr(res.text, "define <4 x float> @entry() {\n") != NULL);
    CHECK(strstr(res.text, "ret <4 x float> zeroinitializer\n") != NULL);
    CHECK(strcmp(res.entry_name, "entry") == 0);
    nullarc_air_gateway_free(&res);

    /* Warm hit for the same legal control. */
    rc = nullarc_air_gateway_bytes_to_text_auto(
        w.buf, w.bit / 8u, 0u, NULL, cache_dir, 0u, &res, &d);
    CHECK_EQ(rc, NVMTL_AIR_GATEWAY_OK);
    CHECK_EQ(d.guard_reason, NVMTL_AIR_GATEWAY_GUARD_OK);
    CHECK_EQ(res.source, NVMTL_AIR_GATEWAY_SOURCE_WARM);
    CHECK(res.text != NULL && strstr(res.text, "zeroinitializer") != NULL);
    nullarc_air_gateway_free(&res);
    free(mod);
}

static void gateway_reject_case(const char *cache_dir, const char *label,
                                const spec_t *sp, uint32_t want_guard,
                                int want_decode_rc_ok)
{
    bw_t w;
    md_layout_t ml;
    build_module(&w, sp, &ml);
    nvmtl_air_decode_info_t info;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    nvmtl_air_decode_error_t err;
    if (!mod) { g_failures++; return; }
    int rc = decode_buf(&w, &info, mod, &err);
    CHECK_EQ(rc, 0);
    CHECK_EQ(err.status, 0);
    if (want_decode_rc_ok) {
        CHECK_EQ(mod->func_count, 1u);
        CHECK_EQ(mod->functions[0].return_const_index, NVMTL_AIR_SEM_NO_INDEX);
    }
    nvmtl_air_gateway_result_t res;
    nvmtl_air_gateway_diag_t d;
    memset(&res, 0xA5, sizeof res);
    rc = nullarc_air_gateway_bytes_to_text_auto(
        w.buf, w.bit / 8u, 0u, NULL, cache_dir, 0u, &res, &d);
    g_checks++;
    if (rc != NVMTL_AIR_GATEWAY_ERR_GUARD ||
        d.status != NVMTL_AIR_GATEWAY_ERR_GUARD ||
        d.guard_reason != want_guard ||
        d.decode_status != 0) {
        fprintf(stderr, "FAIL %s: rc=%d status=%d guard=%u want=%u decode=%d\n",
                label, rc, d.status, d.guard_reason, want_guard, d.decode_status);
        g_failures++;
    }
    check_zero_result(&res);
    CHECK_EQ(d.text_sha256[0] | d.text_sha256[31], 0u);
    free(mod);
}

static void decode_reject_case(const char *label, const spec_t *sp,
                               int want_rc, int need_block_record,
                               uint32_t want_block, uint32_t want_record)
{
    bw_t w;
    md_layout_t ml;
    build_module(&w, sp, &ml);
    nvmtl_air_decode_info_t info;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    nvmtl_air_decode_error_t err;
    if (!mod) { g_failures++; return; }
    int rc = decode_buf(&w, &info, mod, &err);
    g_checks++;
    if (rc != want_rc || err.status != want_rc) {
        fprintf(stderr, "FAIL %s: rc=%d status=%d (want %d)\n",
                label, rc, err.status, want_rc);
        g_failures++;
    }
    if (need_block_record) {
        g_checks++;
        if (err.block_id != want_block || err.record_code != want_record) {
            fprintf(stderr, "FAIL %s: block=%u rec=%u (want %u/%u)\n",
                    label, err.block_id, err.record_code, want_block, want_record);
            g_failures++;
        }
    }
    check_zero_module(mod);
    /* Gateway must surface decode failure, not guard/decode success. */
    nvmtl_air_gateway_result_t res;
    nvmtl_air_gateway_diag_t d;
    memset(&res, 0x5A, sizeof res);
    const int grc = nullarc_air_gateway_bytes_to_text_auto(
        w.buf, w.bit / 8u, 0u, NULL, NULL, 0u, &res, &d);
    CHECK_EQ(grc, NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK_EQ(d.status, NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK_EQ(d.guard_reason, NVMTL_AIR_GATEWAY_GUARD_OK);
    CHECK_EQ(d.decode_status, want_rc);
    check_zero_result(&res);
    free(mod);
}

static void expected_stage_case(const char *label, uint32_t expected_stage,
                                const char *expected_entry,
                                int want_rc, uint32_t want_guard)
{
    bw_t w;
    md_layout_t ml;
    spec_t sp;
    spec_init(&sp, "air.fragment", 0u, RET_CONST_ZERO, MUT_NONE);
    build_module(&w, &sp, &ml);
    nvmtl_air_gateway_result_t res;
    nvmtl_air_gateway_diag_t d;
    memset(&res, 0x3C, sizeof res);
    const int rc = nullarc_air_gateway_bytes_to_text_auto(
        w.buf, w.bit / 8u, expected_stage, expected_entry, NULL, 0u, &res, &d);
    CHECK_EQ(rc, want_rc);
    CHECK_EQ(d.status, want_rc);
    CHECK_EQ((uint32_t)d.guard_reason, want_guard);
    check_zero_result(&res);
    (void)label;
}

static void passthrough_decode_accept_case(const char *label, const spec_t *sp)
{
    bw_t w;
    md_layout_t ml;
    build_module(&w, sp, &ml);
    nvmtl_air_decode_info_t info;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    nvmtl_air_decode_error_t err;
    if (!mod) { g_failures++; return; }
    int rc = decode_buf(&w, &info, mod, &err);
    g_checks++;
    if (rc != 0 || err.status != 0) {
        fprintf(stderr, "FAIL %s: decode rc=%d status=%d block=%u rec=%u\n",
                label, rc, err.status, err.block_id, err.record_code);
        g_failures++;
    }
    CHECK_EQ(mod->air_stage, NVMTL_AIR_SEM_STAGE_FRAGMENT);
    CHECK_EQ(mod->func_count, 1u);
    CHECK_EQ(mod->functions[0].param_count, sp->nparams);
    CHECK_EQ(mod->functions[0].has_return, 1);
    CHECK_EQ(mod->functions[0].return_void, 0);
    CHECK_EQ(mod->functions[0].return_const_index, NVMTL_AIR_SEM_NO_INDEX);
    CHECK_EQ(mod->functions[0].ret_type, 3u);
    CHECK_EQ(mod->functions[0].return_type_id, 3u);
    CHECK(mod->functions[0].inst_count == 0u);
    free(mod);
}


static void truncated_header_case(const char *label, const uint8_t *data,
                                 size_t size, int want_rc)
{
    nvmtl_air_decode_info_t info;
    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    nvmtl_air_decode_error_t err;
    if (!mod) { g_failures++; return; }
    memset(mod, 0x77, sizeof *mod);
    memset(&info, 0, sizeof info);
    memset(&err, 0, sizeof err);
    int rc = nvmtl_air_decode_semantic_ex(data, size,
                                          NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                                          &info, mod, &err);
    g_checks++;
    if (rc != want_rc || err.status != want_rc) {
        fprintf(stderr, "FAIL %s: rc=%d status=%d (want %d)\n",
                label, rc, err.status, want_rc);
        g_failures++;
    }
    check_zero_module(mod);
    nvmtl_air_gateway_result_t res;
    nvmtl_air_gateway_diag_t d;
    memset(&res, 0x11, sizeof res);
    int grc = nullarc_air_gateway_bytes_to_text_auto(
        data, size, 0u, NULL, NULL, 0u, &res, &d);
    CHECK_EQ(grc, NVMTL_AIR_GATEWAY_ERR_CONTAINER);
    CHECK_EQ(d.status, NVMTL_AIR_GATEWAY_ERR_CONTAINER);
    check_zero_result(&res);
    free(mod);
}

int main(int argc, char **argv)
{
    const char *cache_root = (argc > 1) ? argv[1] : NULL;
    char path[512];

    legal_control(cache_root);

    /* Item 380/383 named-parameter zero-index fix represented in decoder,
     * but the strict gateway keeps rejecting parameter passthrough returns. */
    {
        spec_t sp;
        spec_init(&sp, "air.fragment", 1u, RET_ARG0, MUT_NONE);
        passthrough_decode_accept_case("arg0 integer", &sp);
        snprintf(path, sizeof path, "%s/fail_arg0_int", cache_root ? cache_root : ".");
        /* Item 384: the ported Item 327 strict interpolation subset admits a
         * 1-parameter vec4f32 fragment argument-passthrough only behind the
         * exact 8-operand perspective-center input descriptor; this 1-operand
         * fixture stays rejected at GUARD_METADATA with zero publication. */
        gateway_reject_case(cache_root ? path : NULL, "arg0 integer",
                            &sp, NVMTL_AIR_GATEWAY_GUARD_METADATA, 1);

        spec_init(&sp, "air.fragment", 1u, RET_ARG0, MUT_IDX_NULL);
        passthrough_decode_accept_case("arg0 null-int", &sp);
        snprintf(path, sizeof path, "%s/fail_arg0_null", cache_root ? cache_root : ".");
        /* Item 384: NULL i32 constant is rejected by the graphics constant
         * guard (GUARD_TYPE) before the fragment input descriptor check. */
        gateway_reject_case(cache_root ? path : NULL, "arg0 null-int",
                            &sp, NVMTL_AIR_GATEWAY_GUARD_TYPE, 1);

        spec_init(&sp, "air.fragment", 2u, RET_ARG1, MUT_NONE);
        passthrough_decode_accept_case("arg1 two params", &sp);
        snprintf(path, sizeof path, "%s/fail_arg1_two", cache_root ? cache_root : ".");
        /* Converged Item 455 admits the exact 2-vec4f32-param fragment return
         * arg#1 shape past GUARD_RETURN; without matching input descriptors it
         * stays rejected at GUARD_METADATA with zero publication. */
        gateway_reject_case(cache_root ? path : NULL, "arg1 two params",
                            &sp, NVMTL_AIR_GATEWAY_GUARD_METADATA, 1);
    }

    /* Wrong stage in expected mode. */
    expected_stage_case("expected compute", NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                        "entry", NVMTL_AIR_GATEWAY_ERR_GUARD,
                        NVMTL_AIR_GATEWAY_GUARD_STAGE);
    expected_stage_case("expected vertex", NVMTL_AIR_GATEWAY_STAGE_VERTEX,
                        "entry", NVMTL_AIR_GATEWAY_ERR_GUARD,
                        NVMTL_AIR_GATEWAY_GUARD_STAGE);
    /* Entry name mismatch. */
    expected_stage_case("entry mismatch", NVMTL_AIR_GATEWAY_STAGE_FRAGMENT,
                        "other", NVMTL_AIR_GATEWAY_ERR_GUARD,
                        NVMTL_AIR_GATEWAY_GUARD_ENTRY_MISMATCH);

    /* Wrong return type i32. */
    {
        spec_t sp;
        spec_init(&sp, "air.fragment", 0u, RET_CONST_I32, MUT_NONE);
        snprintf(path, sizeof path, "%s/fail_ret_i32", cache_root ? cache_root : ".");
        gateway_reject_case(cache_root ? path : NULL, "ret i32",
                            &sp, NVMTL_AIR_GATEWAY_GUARD_RETURN, 0);
    }
    /* Two parameters with a valid constant return: signature gap. */
    {
        spec_t sp;
        spec_init(&sp, "air.fragment", 2u, RET_CONST_ZERO, MUT_NONE);
        snprintf(path, sizeof path, "%s/fail_two_const", cache_root ? cache_root : ".");
        gateway_reject_case(cache_root ? path : NULL, "two params const",
                            &sp, NVMTL_AIR_GATEWAY_GUARD_METADATA, 0);
    }
    /* 5-operand RT0 output descriptor (sample-122 shape): descriptor gap. */
    {
        spec_t sp;
        spec_init(&sp, "air.fragment", 0u, RET_CONST_ZERO,
                  MUT_OUTPUT_5_OPERANDS);
        snprintf(path, sizeof path, "%s/fail_out5", cache_root ? cache_root : ".");
        gateway_reject_case(cache_root ? path : NULL, "output 5 operands",
                            &sp, NVMTL_AIR_GATEWAY_GUARD_METADATA, 0);
    }

    /* Decode-time negatives: zero publication and gateway decode failure. */
    {
        spec_t sp;
        spec_init(&sp, "air.fragment", 1u, RET_ARG0, MUT_IDX_PTR_NULL);
        decode_reject_case("index ptr null", &sp,
                           NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 1,
                           /* finalize reports the named metadata record */ 15u, 10u);

        spec_init(&sp, "air.fragment", 0u, RET_CONST_ZERO,
                  MUT_VALUE_TYPE_MISMATCH);
        decode_reject_case("value type mismatch", &sp,
                           NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 1,
                           15u, 2u);

        spec_init(&sp, "air.fragment", 1u, RET_ARG0, MUT_NAMED_REF_OOB);
        decode_reject_case("named ref oob", &sp,
                           NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 0, 0, 0);

        spec_init(&sp, "air.fragment", 1u, RET_ARG0, MUT_ARG_REF_STRING);
        decode_reject_case("arg ref string", &sp,
                           NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 0, 0, 0);

        spec_init(&sp, "air.fragment", 0u, RET_UNDEF, MUT_NONE);
        decode_reject_case("undef return", &sp,
                           NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 1,
                           12u, 10u);

        spec_init(&sp, "air.fragment", 0u, RET_POISON, MUT_NONE);
        decode_reject_case("poison return", &sp,
                           NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 1,
                           12u, 10u);

        sp.truncate_bits = 32u;
        spec_init(&sp, "air.fragment", 0u, RET_CONST_ZERO, MUT_NONE);
        sp.truncate_bits = 32u;
        decode_reject_case("truncated 32 bits", &sp,
                           NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH, 0, 0, 0);
        spec_init(&sp, "air.fragment", 0u, RET_CONST_ZERO, MUT_NONE);
        sp.truncate_bits = 64u;
        decode_reject_case("truncated 64 bits", &sp,
                           NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH, 0, 0, 0);
    }

    {
        static const uint8_t short_magic[2] = { 0x42, 0x43 };
        truncated_header_case("truncated 2-byte magic", short_magic, 2u,
                              NVMTL_AIR_DECODE_ERR_TRUNCATED);
    }

    if (g_failures) {
        fprintf(stderr, "test_item383_air_gateway_rejection: %d failure(s) "
                "across %d checks\n", g_failures, g_checks);
        return 1;
    }
    printf("test_item383_air_gateway_rejection: OK (%d checks; legal constant "
           "fragment cold/warm control; named-parameter zero-index passthrough "
           "rejected at gateway with GUARD_RETURN; stage/return/input/output "
           "gap axes; decode negatives and zero publication)\n", g_checks);
    return 0;
}
