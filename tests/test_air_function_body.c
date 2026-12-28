/*
 * NullArc - AIR FUNCTION_BLOCK (block 12) body validation unit tests.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hermetic, CPU-only synthetic positive/negative fixtures for
 * src/nmplugin/nvmtl_air_function_body.{c,h}. No LLVM, Vulkan/Turnip/RADV,
 * metal2vulkan, I/O, or system bitcode is used here. The same binary is built
 * again under AddressSanitizer+UndefinedBehaviorSanitizer by
 * tests/test_air_function_body.py.
 */
#include "nvmtl_air_function_body.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int g_checks;
static int g_failures;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

#define CHECK_EQ(a, b) do { \
    const long long _a = (long long)(a), _b = (long long)(b); \
    g_checks++; \
    if (_a != _b) { \
        fprintf(stderr, "FAIL %s:%d: %s=%lld != %s=%lld\n", \
                __FILE__, __LINE__, #a, _a, #b, _b); \
        g_failures++; \
    } \
} while (0)

#define CHECK_STATUS(rc, status) do { \
    const int _r = (rc); \
    g_checks++; \
    if (_r != (status)) { \
        fprintf(stderr, "FAIL %s:%d: rc=%d (%s) != %d (%s)\n", \
                __FILE__, __LINE__, _r, nvmtl_afb_status_str(_r), \
                (int)(status), nvmtl_afb_status_str(status)); \
        g_failures++; \
    } \
} while (0)

#define MAX_TYPES 64u
#define MAX_VALUES 512u
#define MAX_DECLS 16u

typedef struct {
    nvmtl_afb_type_t types[MAX_TYPES];
    uint32_t type_count;
    nvmtl_afb_value_t values[MAX_VALUES];
    uint32_t value_count;
    nvmtl_afb_function_decl_t decls[MAX_DECLS];
    uint32_t decl_count;
} mock_t;

static int mock_type_get(void *ctx, uint32_t id, nvmtl_afb_type_t *out)
{
    mock_t *m = (mock_t *)ctx;
    if (!out || id >= m->type_count) return 1;
    *out = m->types[id];
    return 0;
}

static uint32_t mock_value_count(void *ctx)
{
    return ((mock_t *)ctx)->value_count;
}

static int mock_value_get(void *ctx, uint32_t id, nvmtl_afb_value_t *out)
{
    mock_t *m = (mock_t *)ctx;
    if (!out || id >= m->value_count || id >= MAX_VALUES) return 1;
    *out = m->values[id];
    return 0;
}

static uint32_t mock_decl_count(void *ctx)
{
    return ((mock_t *)ctx)->decl_count;
}

static int mock_decl_get(void *ctx, uint32_t index,
                         nvmtl_afb_function_decl_t *out)
{
    mock_t *m = (mock_t *)ctx;
    if (!out || index >= m->decl_count) return 1;
    *out = m->decls[index];
    return 0;
}

static void mock_bind(mock_t *m, nvmtl_afb_env_t *env)
{
    memset(env, 0, sizeof *env);
    env->ctx = m;
    env->type_get = mock_type_get;
    env->value_count = mock_value_count;
    env->value_get = mock_value_get;
    env->decl_count = mock_decl_count;
    env->decl_get = mock_decl_get;
}

static void mock_reset(mock_t *m)
{
    memset(m, 0, sizeof *m);
}

static uint32_t add_type(mock_t *m, uint32_t kind, uint32_t int_bits,
                         uint32_t float_bits, uint32_t pointer_bits)
{
    const uint32_t id = m->type_count++;
    if (id >= MAX_TYPES) { g_failures++; return 0; }
    memset(&m->types[id], 0, sizeof m->types[id]);
    m->types[id].kind = kind;
    m->types[id].int_bits = int_bits;
    m->types[id].float_bits = float_bits;
    m->types[id].pointer_bits = pointer_bits;
    return id;
}

static uint32_t add_int(mock_t *m, uint32_t bits)
{
    return add_type(m, NVMTL_AFB_TYPE_INTEGER, bits, 0, 0);
}

static uint32_t add_float(mock_t *m, uint32_t bits)
{
    return add_type(m, NVMTL_AFB_TYPE_FLOAT, 0, bits, 0);
}

static uint32_t add_ptr(mock_t *m, uint32_t bits)
{
    return add_type(m, NVMTL_AFB_TYPE_POINTER, 0, 0, bits);
}

static uint32_t add_vec(mock_t *m, uint32_t elem, uint32_t lanes)
{
    const uint32_t id = m->type_count++;
    if (id >= MAX_TYPES) { g_failures++; return 0; }
    memset(&m->types[id], 0, sizeof m->types[id]);
    m->types[id].kind = NVMTL_AFB_TYPE_VECTOR;
    m->types[id].elem_type = elem;
    m->types[id].elem_count = lanes;
    return id;
}

static uint32_t add_struct(mock_t *m)
{
    return add_type(m, NVMTL_AFB_TYPE_STRUCT, 0, 0, 0);
}

static uint32_t add_func(mock_t *m, uint32_t ret, uint32_t params,
                         uint32_t vararg)
{
    const uint32_t id = m->type_count++;
    if (id >= MAX_TYPES) { g_failures++; return 0; }
    memset(&m->types[id], 0, sizeof m->types[id]);
    m->types[id].kind = NVMTL_AFB_TYPE_FUNCTION;
    m->types[id].ret_type = ret;
    m->types[id].param_count = params;
    m->types[id].is_vararg = vararg;
    return id;
}

static uint32_t add_value(mock_t *m, uint32_t kind, uint32_t type_id)
{
    const uint32_t id = m->value_count++;
    if (id >= MAX_VALUES) { g_failures++; return 0; }
    m->values[id].kind = kind;
    m->values[id].type_id = type_id;
    return id;
}

static void add_decl(mock_t *m, uint32_t type_id, uint32_t is_proto,
                     uint32_t linkage, uint32_t cc)
{
    const uint32_t id = m->decl_count++;
    if (id >= MAX_DECLS) { g_failures++; return; }
    m->decls[id].type_id = type_id;
    m->decls[id].is_proto = is_proto;
    m->decls[id].linkage = linkage;
    m->decls[id].calling_conv = cc;
}

/* Feed one decoded record. On an accepted value-producing BINOP/CAST the
 * caller's mock value list grows by one, matching the decoder contract. */
static int feed(mock_t *m, nvmtl_afb_body_t *b, uint32_t code,
                const uint64_t *ops, uint32_t nops, nvmtl_afb_error_t *err)
{
    nvmtl_afb_record_t rec;
    const uint32_t before = m->value_count;
    rec.code = code;
    rec.op_count = nops;
    rec.ops = ops;
    rec.payload_kind = NVMTL_AFB_PAYLOAD_NONE;
    rec.payload_len = 0;
    const int rc = nvmtl_afb_body_record(b, &rec, err);
    if (rc == NVMTL_AFB_OK &&
        (code == NVMTL_AFB_CODE_BINOP || code == NVMTL_AFB_CODE_CAST)) {
        if (m->value_count >= MAX_VALUES) { g_failures++; return NVMTL_AFB_ERR_LIMIT; }
        m->value_count = before + 1u;
    }
    return rc;
}

static int feed_raw(nvmtl_afb_body_t *b, uint32_t code, const uint64_t *ops,
                    uint32_t nops, uint32_t pk, uint32_t plen,
                    nvmtl_afb_error_t *err)
{
    nvmtl_afb_record_t rec;
    rec.code = code;
    rec.op_count = nops;
    rec.ops = ops;
    rec.payload_kind = pk;
    rec.payload_len = plen;
    return nvmtl_afb_body_record(b, &rec, err);
}

static uint64_t rel_to(const mock_t *m, uint32_t value_id)
{
    if (value_id >= m->value_count) { g_failures++; return 0; }
    return (uint64_t)(m->value_count - value_id);
}

/* ---- positive bodies ---- */

static void test_void_return(void)
{
    mock_t m; nvmtl_afb_env_t env; nvmtl_afb_body_t *b = NULL;
    nvmtl_afb_error_t err; nvmtl_afb_stats_t st;
    mock_reset(&m); mock_bind(&m, &env);
    const uint32_t vt = add_type(&m, NVMTL_AFB_TYPE_VOID, 0, 0, 0);
    const uint32_t ft = add_func(&m, vt, 0u, 0u);
    nvmtl_afb_function_decl_t decl = { ft, 0u, 0u, 0u };
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &decl, &err), NVMTL_AFB_OK);
    CHECK(b != NULL);
    const uint64_t d[] = { 1 };
    CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 10, NULL, 0, &err), NVMTL_AFB_OK);
    CHECK_STATUS(nvmtl_afb_body_end(b, &err), NVMTL_AFB_OK);
    nvmtl_afb_body_stats(b, &st);
    CHECK_EQ(st.records, 2u);
    CHECK_EQ(st.declareblocks, 1u);
    CHECK_EQ(st.blocks_declared, 1u);
    CHECK_EQ(st.blocks_terminated, 1u);
    CHECK_EQ(st.returns, 1u);
    nvmtl_afb_body_free(b);
}

static void test_multiblock_arith_cast_branch(void)
{
    mock_t m; nvmtl_afb_env_t env; nvmtl_afb_body_t *b = NULL;
    nvmtl_afb_error_t err; nvmtl_afb_stats_t st;
    mock_reset(&m); mock_bind(&m, &env);
    const uint32_t i32 = add_int(&m, 32u);
    const uint32_t i64 = add_int(&m, 64u);
    const uint32_t i1 = add_int(&m, 1u);
    const uint32_t ft = add_func(&m, i64, 3u, 0u);
    (void)add_value(&m, NVMTL_AFB_VALUE_FUNCTION, ft); /* id0 */
    const uint32_t a = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, i32); /* id1 */
    const uint32_t bv = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, i32); /* id2 */
    const uint32_t c = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, i1);  /* id3 */
    nvmtl_afb_function_decl_t decl = { ft, 0u, 3u, 0u };
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &decl, &err), NVMTL_AFB_OK);
    const uint64_t d3[] = { 3 };
    CHECK_STATUS(feed(&m, b, 1, d3, 1, &err), NVMTL_AFB_OK);
    /* add nsw i32 %a, %b */
    const uint64_t add[] = { rel_to(&m, a), rel_to(&m, bv), 0, 2 };
    CHECK_STATUS(feed(&m, b, 2, add, 4, &err), NVMTL_AFB_OK);
    const uint32_t add_res = m.value_count - 1u;
    /* zext i32 -> i64 */
    const uint64_t zext[] = { rel_to(&m, add_res), i64, 1 };
    CHECK_STATUS(feed(&m, b, 3, zext, 3, &err), NVMTL_AFB_OK);
    const uint32_t zext_res = m.value_count - 1u;
    /* br i1 %c, label %bb1, label %bb2 */
    const uint64_t br[] = { 1, 2, rel_to(&m, c) };
    CHECK_STATUS(feed(&m, b, 11, br, 3, &err), NVMTL_AFB_OK);
    /* block1: add i64 %zext, %zext (no flags) */
    const uint64_t add64[] = { rel_to(&m, zext_res), rel_to(&m, zext_res), 0 };
    CHECK_STATUS(feed(&m, b, 2, add64, 3, &err), NVMTL_AFB_OK);
    const uint32_t add64_res = m.value_count - 1u;
    const uint64_t ret[] = { rel_to(&m, add64_res) };
    CHECK_STATUS(feed(&m, b, 10, ret, 1, &err), NVMTL_AFB_OK);
    /* block2 unreachable */
    CHECK_STATUS(feed(&m, b, 15, NULL, 0, &err), NVMTL_AFB_OK);
    CHECK_STATUS(nvmtl_afb_body_end(b, &err), NVMTL_AFB_OK);
    nvmtl_afb_body_stats(b, &st);
    CHECK_EQ(st.blocks_declared, 3u);
    CHECK_EQ(st.blocks_terminated, 3u);
    CHECK_EQ(st.binops, 2u);
    CHECK_EQ(st.casts, 1u);
    CHECK_EQ(st.branches, 1u);
    CHECK_EQ(st.returns, 1u);
    CHECK_EQ(st.unreachables, 1u);
    CHECK_EQ(st.value_results, 3u);
    nvmtl_afb_body_free(b);
}

static void test_binop_all_int_and_float(void)
{
    mock_t m; nvmtl_afb_env_t env; nvmtl_afb_body_t *b = NULL;
    nvmtl_afb_error_t err;
    mock_reset(&m); mock_bind(&m, &env);
    const uint32_t i32 = add_int(&m, 32u);
    const uint32_t f32 = add_float(&m, 32u);
    const uint32_t f16 = add_float(&m, 16u);
    const uint32_t vi = add_vec(&m, i32, 4u);
    const uint32_t vf = add_vec(&m, f32, 2u);
    const uint32_t ft = add_func(&m, i32, 5u, 0u);
    (void)add_value(&m, NVMTL_AFB_VALUE_FUNCTION, ft); /* id0 */
    const uint32_t ai = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, i32); /* id1 */
    const uint32_t af = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, f32); /* id2 */
    const uint32_t ah = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, f16); /* id3 */
    const uint32_t avi = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, vi); /* id4 */
    const uint32_t avf = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, vf); /* id5 */
    nvmtl_afb_function_decl_t decl = { ft, 0u, 0u, 0u };
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &decl, &err), NVMTL_AFB_OK);
    const uint64_t d[] = { 1 };
    CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_OK);
    for (uint32_t opc = 0; opc <= 12u; opc++) {
        const uint64_t flags = (opc == 0u || opc == 1u || opc == 2u || opc == 7u)
                                   ? 3u
                               : (opc >= 3u && opc <= 9u) ? 1u : 0u;
        const uint64_t ops[] = { rel_to(&m, ai), rel_to(&m, ai), opc, flags };
        CHECK_STATUS(feed(&m, b, 2, ops, 4, &err), NVMTL_AFB_OK);
    }
    const uint32_t fops[] = { 0, 1, 2, 4, 6 };
    const uint64_t fflags[] = { 0, 2, 94, 248, 254 };
    for (uint32_t i = 0; i < 5u; i++) {
        const uint64_t ops[] = { rel_to(&m, af), rel_to(&m, af), fops[i],
                                 fflags[i] };
        CHECK_STATUS(feed(&m, b, 2, ops, 4, &err), NVMTL_AFB_OK);
    }
    {
        const uint64_t ops[] = { rel_to(&m, ah), rel_to(&m, ah), 0u, 254u };
        CHECK_STATUS(feed(&m, b, 2, ops, 4, &err), NVMTL_AFB_OK);
    }
    {
        const uint64_t ops[] = { rel_to(&m, avi), rel_to(&m, avi), 2u };
        CHECK_STATUS(feed(&m, b, 2, ops, 3, &err), NVMTL_AFB_OK);
    }
    {
        const uint64_t ops[] = { rel_to(&m, avf), rel_to(&m, avf), 4u, 0u };
        CHECK_STATUS(feed(&m, b, 2, ops, 4, &err), NVMTL_AFB_OK);
    }
    {
        const uint64_t ops[] = { rel_to(&m, ai), rel_to(&m, ai), 10u };
        CHECK_STATUS(feed(&m, b, 2, ops, 3, &err), NVMTL_AFB_OK);
    }
    const uint64_t ret[] = { 1 }; /* last result is i32 from AND */
    CHECK_STATUS(feed(&m, b, 10, ret, 1, &err), NVMTL_AFB_OK);
    CHECK_STATUS(nvmtl_afb_body_end(b, &err), NVMTL_AFB_OK);
    nvmtl_afb_body_free(b);
}

static void test_all_casts(void)
{
    mock_t m; nvmtl_afb_env_t env; nvmtl_afb_body_t *b = NULL;
    nvmtl_afb_error_t err; nvmtl_afb_stats_t st;
    mock_reset(&m); mock_bind(&m, &env);
    const uint32_t i8 = add_int(&m, 8u), i16 = add_int(&m, 16u);
    const uint32_t i32 = add_int(&m, 32u), i64 = add_int(&m, 64u);
    const uint32_t f16 = add_float(&m, 16u), f32 = add_float(&m, 32u);
    const uint32_t ptr = add_ptr(&m, 64u);
    const uint32_t vi = add_vec(&m, i32, 4u), vi64 = add_vec(&m, i64, 2u);
    const uint32_t ft = add_func(&m, i64, 0u, 0u);
    (void)add_value(&m, NVMTL_AFB_VALUE_FUNCTION, ft); /* id0 */
    const uint32_t v64 = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, i64);
    const uint32_t v32 = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, i32);
    const uint32_t v16 = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, i16);
    const uint32_t vf32 = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, f32);
    const uint32_t vf16 = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, f16);
    const uint32_t vptr = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, ptr);
    const uint32_t vvi = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, vi);
    nvmtl_afb_function_decl_t decl = { ft, 0u, 0u, 0u };
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &decl, &err), NVMTL_AFB_OK);
    const uint64_t d[] = { 1 };
    CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_OK);
    struct { uint32_t src_id; uint32_t dst; uint32_t cop; } cases[] = {
        { v64, i32, NVMTL_AFB_CAST_TRUNC },
        { v32, i64, NVMTL_AFB_CAST_ZEXT },
        { v16, i32, NVMTL_AFB_CAST_SEXT },
        { vf32, i32, NVMTL_AFB_CAST_FPTOUI },
        { vf32, i64, NVMTL_AFB_CAST_FPTOSI },
        { v32, f32, NVMTL_AFB_CAST_UITOFP },
        { v16, f32, NVMTL_AFB_CAST_SITOFP },
        { vf32, f16, NVMTL_AFB_CAST_FPTRUNC },
        { vf16, f32, NVMTL_AFB_CAST_FPEXT },
        { vptr, i64, NVMTL_AFB_CAST_PTRTOINT },
        { v64, ptr, NVMTL_AFB_CAST_INTTOPTR },
        { vf32, i32, NVMTL_AFB_CAST_BITCAST },
        { vvi, vi64, NVMTL_AFB_CAST_BITCAST },
    };
    for (uint32_t i = 0; i < (uint32_t)(sizeof cases / sizeof cases[0]); i++) {
        const uint64_t ops[] = { rel_to(&m, cases[i].src_id), cases[i].dst,
                                 cases[i].cop };
        CHECK_STATUS(feed(&m, b, 3, ops, 3, &err), NVMTL_AFB_OK);
    }
    const uint64_t ret[] = { rel_to(&m, v64) };
    CHECK_STATUS(feed(&m, b, 10, ret, 1, &err), NVMTL_AFB_OK);
    CHECK_STATUS(nvmtl_afb_body_end(b, &err), NVMTL_AFB_OK);
    nvmtl_afb_body_stats(b, &st);
    CHECK_EQ(st.casts, 13u);
    nvmtl_afb_body_free(b);
    (void)i8;
}

static void test_switch_and_struct_return(void)
{
    mock_t m; nvmtl_afb_env_t env; nvmtl_afb_body_t *b = NULL;
    nvmtl_afb_error_t err; nvmtl_afb_stats_t st;
    mock_reset(&m); mock_bind(&m, &env);
    const uint32_t i32 = add_int(&m, 32u);
    const uint32_t stype = add_struct(&m);
    const uint32_t ft = add_func(&m, stype, 1u, 0u);
    (void)add_value(&m, NVMTL_AFB_VALUE_FUNCTION, ft); /* id0 */
    const uint32_t arg = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, i32); /* id1 */
    const uint32_t c0 = add_value(&m, NVMTL_AFB_VALUE_CONSTANT, i32);  /* id2 */
    const uint32_t c1 = add_value(&m, NVMTL_AFB_VALUE_CONSTANT, i32);  /* id3 */
    const uint32_t cret = add_value(&m, NVMTL_AFB_VALUE_CONSTANT, stype); /* id4 */
    nvmtl_afb_function_decl_t decl = { ft, 0u, 0u, 0u };
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &decl, &err), NVMTL_AFB_OK);
    const uint64_t d[] = { 3 };
    CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_OK);
    const uint64_t sw[] = { i32, rel_to(&m, arg), 2,
                            rel_to(&m, c0), 1, rel_to(&m, c1), 2 };
    CHECK_STATUS(feed(&m, b, 12, sw, 7, &err), NVMTL_AFB_OK);
    const uint64_t ret[] = { rel_to(&m, cret) };
    CHECK_STATUS(feed(&m, b, 10, ret, 1, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 15, NULL, 0, &err), NVMTL_AFB_OK);
    CHECK_STATUS(nvmtl_afb_body_end(b, &err), NVMTL_AFB_OK);
    nvmtl_afb_body_stats(b, &st);
    CHECK_EQ(st.switches, 1u);
    CHECK_EQ(st.returns, 1u);
    CHECK_EQ(st.blocks_terminated, 3u);
    nvmtl_afb_body_free(b);
}

/* ---- negative tests ---- */

static void test_negative_binop_and_types(void)
{
    mock_t m; nvmtl_afb_env_t env; nvmtl_afb_body_t *b = NULL;
    nvmtl_afb_error_t err;
    const uint64_t d[] = { 1 };
    struct bad_binop { uint32_t type; uint32_t opc; uint64_t flags; int status; };
    const struct bad_binop bads[] = {
        { 0, 13u, 0u, NVMTL_AFB_ERR_UNSUPPORTED_OP },
        { 0, 3u, 2u, NVMTL_AFB_ERR_UNSUPPORTED_FLAGS },
        { 0, 10u, 1u, NVMTL_AFB_ERR_UNSUPPORTED_FLAGS },
        { 1, 3u, 0u, NVMTL_AFB_ERR_UNSUPPORTED_OP },
        { 1, 7u, 0u, NVMTL_AFB_ERR_UNSUPPORTED_OP },
        { 1, 0u, 1u, NVMTL_AFB_ERR_UNSUPPORTED_FLAGS },
        { 2, 0u, 0u, NVMTL_AFB_ERR_UNSUPPORTED_TYPE },
        { 3, 0u, 0u, NVMTL_AFB_ERR_UNSUPPORTED_TYPE },
        { 4, 0u, 0u, NVMTL_AFB_ERR_UNSUPPORTED_TYPE }, /* f64 */
    };
    for (uint32_t i = 0; i < (uint32_t)(sizeof bads / sizeof bads[0]); i++) {
        mock_reset(&m); mock_bind(&m, &env);
        const uint32_t t0 = add_int(&m, 32u);
        const uint32_t t1 = add_float(&m, 32u);
        const uint32_t t2 = add_ptr(&m, 64u);
        const uint32_t t3 = add_vec(&m, t0, 5u);
        const uint32_t t4 = add_float(&m, 64u);
        const uint32_t ft = add_func(&m, t0, 2u, 0u);
        (void)add_value(&m, NVMTL_AFB_VALUE_FUNCTION, ft); /* id0 */
        const uint32_t tv = (bads[i].type == 0) ? t0 : (bads[i].type == 1) ? t1
                         : (bads[i].type == 2) ? t2 : (bads[i].type == 3) ? t3 : t4;
        const uint32_t v1 = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, tv);
        const uint32_t v2 = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, tv);
        nvmtl_afb_function_decl_t dcl = { ft, 0u, 0u, 0u };
        CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dcl, &err), NVMTL_AFB_OK);
        CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_OK);
        const uint64_t ops[] = { rel_to(&m, v1), rel_to(&m, v2),
                                 bads[i].opc, bads[i].flags };
        CHECK_STATUS(feed_raw(b, 2, ops, bads[i].flags ? 4u : 3u,
                              NVMTL_AFB_PAYLOAD_NONE, 0, &err), bads[i].status);
        CHECK_EQ(err.record_code, 2u);
        nvmtl_afb_body_free(b);
    }
    /* mismatched operand types */
    mock_reset(&m); mock_bind(&m, &env);
    const uint32_t i32 = add_int(&m, 32u), i64 = add_int(&m, 64u);
    const uint32_t ft = add_func(&m, i32, 2u, 0u);
    (void)add_value(&m, NVMTL_AFB_VALUE_FUNCTION, ft);
    const uint32_t v1 = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, i32);
    const uint32_t v2 = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, i64);
    nvmtl_afb_function_decl_t dcl = { ft, 0u, 0u, 0u };
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dcl, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_OK);
    const uint64_t ops[] = { rel_to(&m, v1), rel_to(&m, v2), 0u };
    CHECK_STATUS(feed_raw(b, 2, ops, 3, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                 NVMTL_AFB_ERR_TYPE_MISMATCH);
    CHECK_EQ(err.op_index, 1u);
    nvmtl_afb_body_free(b);
}

static void test_negative_refs_and_shape(void)
{
    mock_t m; nvmtl_afb_env_t env; nvmtl_afb_body_t *b = NULL;
    nvmtl_afb_error_t err;
    const uint64_t d[] = { 1 };
    const uint64_t d0[] = { 0 };
    /* Record before DECLAREBLOCKS. */
    mock_reset(&m); mock_bind(&m, &env);
    const uint32_t i32 = add_int(&m, 32u);
    const uint32_t ft = add_func(&m, i32, 2u, 0u);
    (void)add_value(&m, NVMTL_AFB_VALUE_FUNCTION, ft);
    const uint32_t a1 = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, i32);
    const uint32_t a2 = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, i32);
    nvmtl_afb_function_decl_t decl = { ft, 0u, 0u, 0u };
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &decl, &err), NVMTL_AFB_OK);
    {
        const uint64_t ops[] = { 1u, i32, 0u };
        CHECK_STATUS(feed_raw(b, 3, ops, 3, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                     NVMTL_AFB_ERR_CONTROL_FLOW);
    }
    nvmtl_afb_body_free(b);

    /* rel 0, rel > base, function value, undefined env value. */
    for (uint32_t which = 0; which < 4u; which++) {
        mock_reset(&m); mock_bind(&m, &env);
        const uint32_t ty = add_int(&m, 32u);
        const uint32_t fty = add_func(&m, ty, 1u, 0u);
        (void)add_value(&m, NVMTL_AFB_VALUE_FUNCTION, fty);
        (void)add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, ty);
        nvmtl_afb_function_decl_t dc = { fty, 0u, 0u, 0u };
        CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
        CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_OK);
        const uint32_t base = m.value_count;
        uint64_t bad_rel = 0;
        if (which == 0u) bad_rel = 0u;
        else if (which == 1u) bad_rel = (uint64_t)base + 1u;
        else if (which == 2u) bad_rel = (uint64_t)base;
        else bad_rel = (uint64_t)base - 3u; /* abs = 3 >= value_count? count=3 -> id3 missing */
        if (which == 3u) {
            /* enlarge base difference by corrupting count? keep abs 3 with count 3
             * is actually rel base-3 = 0 invalid; instead reference id that exists? */
            m.value_count = base;
        }
        const uint64_t ops[] = { bad_rel, rel_to(&m, 1u), 0u };
        const int rc = feed_raw(b, 2, ops, 3, NVMTL_AFB_PAYLOAD_NONE, 0, &err);
        CHECK_STATUS(rc, NVMTL_AFB_ERR_INVALID_REFERENCE);
        CHECK_EQ(err.record_code, 2u);
        nvmtl_afb_body_free(b);
    }
    (void)a1; (void)a2;

    /* payload, operand count, unsupported opcode, record after end. */
    mock_reset(&m); mock_bind(&m, &env);
    const uint32_t ty = add_int(&m, 32u);
    const uint32_t fty = add_func(&m, ty, 1u, 0u);
    (void)add_value(&m, NVMTL_AFB_VALUE_FUNCTION, fty);
    (void)add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, ty);
    nvmtl_afb_function_decl_t dc = { fty, 0u, 0u, 0u };
    const uint64_t zeros[260] = { 0 };
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed_raw(b, 2, zeros, 3u, NVMTL_AFB_PAYLOAD_ARRAY, 1u, &err),
                 NVMTL_AFB_ERR_PAYLOAD);
    nvmtl_afb_body_free(b);
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed_raw(b, 2, zeros, 257u, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                 NVMTL_AFB_ERR_RECORD_OPERANDS);
    nvmtl_afb_body_free(b);
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed_raw(b, 20, zeros, 0u, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                 NVMTL_AFB_ERR_UNSUPPORTED_OP);
    CHECK_EQ(err.record_code, 20u);
    CHECK_EQ(err.detail, 20u);
    nvmtl_afb_body_free(b);
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed_raw(b, 1, d0, 1u, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                 NVMTL_AFB_ERR_RECORD_OPERANDS);
    nvmtl_afb_body_free(b);

    /* Return arity/type mismatches. */
    mock_reset(&m); mock_bind(&m, &env);
    const uint32_t vty = add_type(&m, NVMTL_AFB_TYPE_VOID, 0, 0, 0);
    const uint32_t ity = add_int(&m, 32u);
    const uint32_t ftyv = add_func(&m, vty, 1u, 0u);
    (void)add_value(&m, NVMTL_AFB_VALUE_FUNCTION, ftyv);
    const uint32_t av = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, ity);
    nvmtl_afb_function_decl_t dcv = { ftyv, 0u, 0u, 0u };
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dcv, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_OK);
    {
        const uint64_t ret_ops[] = { rel_to(&m, av) };
        CHECK_STATUS(feed_raw(b, 10, ret_ops, 1, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                     NVMTL_AFB_ERR_TYPE_MISMATCH);
    }
    nvmtl_afb_body_free(b);
    const uint32_t ftyi = add_func(&m, ity, 1u, 0u);
    nvmtl_afb_function_decl_t dci = { ftyi, 0u, 0u, 0u };
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dci, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed_raw(b, 10, NULL, 0, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                 NVMTL_AFB_ERR_TYPE_MISMATCH);
    nvmtl_afb_body_free(b);

    /* double end, record after end, record after failure. */
    mock_reset(&m); mock_bind(&m, &env);
    const uint32_t vt2 = add_type(&m, NVMTL_AFB_TYPE_VOID, 0, 0, 0);
    const uint32_t ftv = add_func(&m, vt2, 0u, 0u);
    (void)add_value(&m, NVMTL_AFB_VALUE_FUNCTION, ftv);
    nvmtl_afb_function_decl_t dcv2 = { ftv, 0u, 0u, 0u };
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dcv2, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 10, NULL, 0, &err), NVMTL_AFB_OK);
    CHECK_STATUS(nvmtl_afb_body_end(b, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed_raw(b, 10, NULL, 0, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                 NVMTL_AFB_ERR_STATE);
    CHECK_STATUS(nvmtl_afb_body_end(b, &err), NVMTL_AFB_ERR_STATE);
    nvmtl_afb_body_free(b);
}

static void test_negative_control_flow(void)
{
    mock_t m; nvmtl_afb_env_t env; nvmtl_afb_body_t *b = NULL;
    nvmtl_afb_error_t err;
    const uint64_t d[] = { 1 };
    const uint64_t d2[] = { 2 };
    const uint64_t d3[] = { 3 };
    const uint64_t over[] = { 4097 };
    mock_reset(&m); mock_bind(&m, &env);
    const uint32_t vty = add_type(&m, NVMTL_AFB_TYPE_VOID, 0, 0, 0);
    const uint32_t i32 = add_int(&m, 32u);
    const uint32_t i1 = add_int(&m, 1u);
    const uint32_t ft = add_func(&m, vty, 2u, 0u);
    (void)add_value(&m, NVMTL_AFB_VALUE_FUNCTION, ft);
    const uint32_t v1 = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, i1);
    const uint32_t v2 = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, i32);
    nvmtl_afb_function_decl_t dc = { ft, 0u, 0u, 0u };

    /* missing terminator */
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_OK);
    CHECK_STATUS(nvmtl_afb_body_end(b, &err), NVMTL_AFB_ERR_CONTROL_FLOW);
    nvmtl_afb_body_free(b);
    /* no DECLAREBLOCKS */
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
    CHECK_STATUS(nvmtl_afb_body_end(b, &err), NVMTL_AFB_ERR_CONTROL_FLOW);
    nvmtl_afb_body_free(b);
    /* zero and over-budget blocks, duplicate DECLAREBLOCKS */
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed_raw(b, 1, (const uint64_t[]){ 0 }, 1,
                          NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                 NVMTL_AFB_ERR_RECORD_OPERANDS);
    nvmtl_afb_body_free(b);
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed_raw(b, 1, over, 1, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                 NVMTL_AFB_ERR_RECORD_OPERANDS);
    nvmtl_afb_body_free(b);
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_ERR_MALFORMED);
    nvmtl_afb_body_free(b);
    /* too many blocks: declared 1 then two terminators */
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 10, NULL, 0, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 15, NULL, 0, &err), NVMTL_AFB_ERR_CONTROL_FLOW);
    nvmtl_afb_body_free(b);
    /* missing terminators for blocks 1,2 */
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d3, 1, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 10, NULL, 0, &err), NVMTL_AFB_OK);
    CHECK_STATUS(nvmtl_afb_body_end(b, &err), NVMTL_AFB_ERR_CONTROL_FLOW);
    nvmtl_afb_body_free(b);
    /* unconditional branch target out of range */
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d2, 1, &err), NVMTL_AFB_OK);
    {
        const uint64_t br[] = { 2 };
        CHECK_STATUS(feed_raw(b, 11, br, 1, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                     NVMTL_AFB_ERR_CONTROL_FLOW);
    }
    nvmtl_afb_body_free(b);
    /* conditional branch target out of range */
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d2, 1, &err), NVMTL_AFB_OK);
    {
        const uint64_t br[] = { 2, 0, 1 };
        CHECK_STATUS(feed_raw(b, 11, br, 3, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                     NVMTL_AFB_ERR_CONTROL_FLOW);
    }
    nvmtl_afb_body_free(b);
    /* non-i1 condition */
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d2, 1, &err), NVMTL_AFB_OK);
    {
        const uint64_t br[] = { 1, 0, rel_to(&m, v2) };
        CHECK_STATUS(feed_raw(b, 11, br, 3, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                     NVMTL_AFB_ERR_TYPE_MISMATCH);
    }
    nvmtl_afb_body_free(b);
    /* valid conditional branch baseline, unreachable with operand */
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d2, 1, &err), NVMTL_AFB_OK);
    {
        const uint64_t br[] = { 1, 0, rel_to(&m, v1) };
        CHECK_STATUS(feed_raw(b, 11, br, 3, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                     NVMTL_AFB_OK);
    }
    {
        const uint64_t one[] = { 1 };
        CHECK_STATUS(feed_raw(b, 15, one, 1, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                     NVMTL_AFB_ERR_RECORD_OPERANDS);
    }
    nvmtl_afb_body_free(b);
}

static void test_negative_cast(void)
{
    mock_t m; nvmtl_afb_env_t env; nvmtl_afb_body_t *b = NULL;
    nvmtl_afb_error_t err;
    const uint64_t d[] = { 1 };
    mock_reset(&m); mock_bind(&m, &env);
    const uint32_t i32 = add_int(&m, 32u);
    const uint32_t i64 = add_int(&m, 64u);
    const uint32_t f16 = add_float(&m, 16u);
    const uint32_t f32 = add_float(&m, 32u);
    const uint32_t ptr = add_ptr(&m, 64u);
    const uint32_t vi = add_vec(&m, i32, 4u);
    const uint32_t vf = add_vec(&m, f32, 2u);
    const uint32_t ft = add_func(&m, i32, 0u, 0u);
    (void)add_value(&m, NVMTL_AFB_VALUE_FUNCTION, ft); /* id0 */
    const uint32_t v32 = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, i32);
    const uint32_t v64 = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, i64);
    const uint32_t vptr = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, ptr);
    const uint32_t vvi = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, vi);
    nvmtl_afb_function_decl_t dc = { ft, 0u, 0u, 0u };
    struct { uint32_t src; uint32_t dst; uint32_t cop; int status; } rows[] = {
        { v32, i32, NVMTL_AFB_CAST_TRUNC, NVMTL_AFB_ERR_UNSUPPORTED_CAST },
        { v32, i32, NVMTL_AFB_CAST_ZEXT, NVMTL_AFB_ERR_UNSUPPORTED_CAST },
        { v32, f32, NVMTL_AFB_CAST_FPTRUNC, NVMTL_AFB_ERR_UNSUPPORTED_CAST },
        { vptr, f16, NVMTL_AFB_CAST_FPEXT, NVMTL_AFB_ERR_UNSUPPORTED_CAST },
        { v32, i64, NVMTL_AFB_CAST_BITCAST, NVMTL_AFB_ERR_UNSUPPORTED_CAST },
        { v32, f32, 12u, NVMTL_AFB_ERR_UNSUPPORTED_CAST },
        { v32, 99u, NVMTL_AFB_CAST_ZEXT, NVMTL_AFB_ERR_BAD_TYPE },
        { v64, f32, NVMTL_AFB_CAST_FPTOUI, NVMTL_AFB_ERR_UNSUPPORTED_CAST },
        { vvi, vf, NVMTL_AFB_CAST_ZEXT, NVMTL_AFB_ERR_TYPE_MISMATCH },
    };
    for (uint32_t i = 0; i < (uint32_t)(sizeof rows / sizeof rows[0]); i++) {
        CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
        CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_OK);
        const uint64_t ops[] = { rel_to(&m, rows[i].src), rows[i].dst,
                                 rows[i].cop };
        CHECK_STATUS(feed_raw(b, 3, ops, 3, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                     rows[i].status);
        CHECK_EQ(err.record_code, 3u);
        nvmtl_afb_body_free(b);
    }
    /* undefined source, arity 4, non-value dest (struct) */
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_OK);
    {
        const uint64_t ops[] = { 99u, i32, 0u };
        CHECK_STATUS(feed_raw(b, 3, ops, 3, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                     NVMTL_AFB_ERR_INVALID_REFERENCE);
    }
    nvmtl_afb_body_free(b);
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_OK);
    {
        const uint64_t ops[] = { rel_to(&m, v32), i32, 0u, 0u };
        CHECK_STATUS(feed_raw(b, 3, ops, 4, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                     NVMTL_AFB_ERR_RECORD_OPERANDS);
    }
    nvmtl_afb_body_free(b);
}

static void test_negative_switch(void)
{
    mock_t m; nvmtl_afb_env_t env; nvmtl_afb_body_t *b = NULL;
    nvmtl_afb_error_t err;
    const uint64_t d[] = { 2 };
    mock_reset(&m); mock_bind(&m, &env);
    const uint32_t i32 = add_int(&m, 32u);
    const uint32_t f32 = add_float(&m, 32u);
    const uint32_t vty = add_type(&m, NVMTL_AFB_TYPE_VOID, 0, 0, 0);
    const uint32_t ft = add_func(&m, vty, 0u, 0u);
    (void)add_value(&m, NVMTL_AFB_VALUE_FUNCTION, ft); /* 0 */
    const uint32_t arg = add_value(&m, NVMTL_AFB_VALUE_ARGUMENT, i32); /* 1 */
    const uint32_t c32 = add_value(&m, NVMTL_AFB_VALUE_CONSTANT, i32); /* 2 */
    const uint32_t cf32 = add_value(&m, NVMTL_AFB_VALUE_CONSTANT, f32); /* 3 */
    nvmtl_afb_function_decl_t dc = { ft, 0u, 0u, 0u };
    struct bad_sw { uint64_t ops[8]; uint32_t n; int status; };
    /* cond type i32; cond rel points to arg id1; default block 1; pairs. */
    const struct bad_sw bads[] = {
        { { i32, 1u, 1u, 2u, 0u }, 5u, NVMTL_AFB_ERR_TYPE_MISMATCH },
        { { i32, 3u, 2u, 2u, 0u }, 5u, NVMTL_AFB_ERR_CONTROL_FLOW },
        { { i32, 3u, 1u, 2u, 2u }, 5u, NVMTL_AFB_ERR_CONTROL_FLOW },
        { { i32, 3u, 1u, arg, 0u }, 5u, NVMTL_AFB_ERR_TYPE_MISMATCH },
        { { i32, 3u, 1u, cf32, 0u }, 5u, NVMTL_AFB_ERR_TYPE_MISMATCH },
        { { i32, 3u, 1u, c32, 0u, c32, 1u }, 7u, NVMTL_AFB_ERR_MALFORMED },
        { { i32, 3u, 1u, c32 }, 4u, NVMTL_AFB_ERR_RECORD_OPERANDS },
        { { 99u, 3u, 1u, c32, 0u }, 5u, NVMTL_AFB_ERR_BAD_TYPE },
    };
    for (uint32_t i = 0; i < (uint32_t)(sizeof bads / sizeof bads[0]); i++) {
        CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
        CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_OK);
        CHECK_STATUS(feed_raw(b, 12, bads[i].ops, bads[i].n,
                              NVMTL_AFB_PAYLOAD_NONE, 0, &err), bads[i].status);
        nvmtl_afb_body_free(b);
    }
    /* positive switch to confirm the fixture base numbering */
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d, 1, &err), NVMTL_AFB_OK);
    {
        const uint64_t ops[] = { i32, rel_to(&m, arg), 1u,
                                 rel_to(&m, c32), 0u };
        CHECK_STATUS(feed_raw(b, 12, ops, 5, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                     NVMTL_AFB_OK);
    }
    CHECK_STATUS(feed_raw(b, 10, NULL, 0, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                 NVMTL_AFB_OK);
    CHECK_STATUS(nvmtl_afb_body_end(b, &err), NVMTL_AFB_OK);
    nvmtl_afb_body_free(b);
}

static void test_declaration_mapping(void)
{
    mock_t m; nvmtl_afb_env_t env; nvmtl_afb_mapping_t mp;
    nvmtl_afb_function_decl_t out; uint32_t idx; nvmtl_afb_error_t err;
    mock_reset(&m); mock_bind(&m, &env);
    const uint32_t vty = add_type(&m, NVMTL_AFB_TYPE_VOID, 0, 0, 0);
    const uint32_t ft = add_func(&m, vty, 0u, 0u);
    add_decl(&m, ft, 1u, 0u, 0u);
    add_decl(&m, ft, 0u, 0u, 0u);
    add_decl(&m, ft, 1u, 0u, 0u);
    add_decl(&m, ft, 0u, 3u, 8u);
    CHECK_STATUS(nvmtl_afb_mapping_init(&mp, &env, &err), NVMTL_AFB_OK);
    CHECK_STATUS(nvmtl_afb_mapping_next_defined(&mp, &out, &idx, &err), NVMTL_AFB_OK);
    CHECK_EQ(idx, 1u);
    CHECK_STATUS(nvmtl_afb_mapping_note_body(&mp, &err), NVMTL_AFB_OK);
    CHECK_STATUS(nvmtl_afb_mapping_next_defined(&mp, &out, &idx, &err), NVMTL_AFB_OK);
    CHECK_EQ(idx, 3u);
    CHECK_EQ(out.calling_conv, 8u);
    CHECK_STATUS(nvmtl_afb_mapping_note_body(&mp, &err), NVMTL_AFB_OK);
    CHECK_STATUS(nvmtl_afb_mapping_next_defined(&mp, &out, &idx, &err), NVMTL_AFB_DONE);
    CHECK_STATUS(nvmtl_afb_mapping_finish(&mp, &err), NVMTL_AFB_OK);
    CHECK_STATUS(nvmtl_afb_mapping_note_body(&mp, &err), NVMTL_AFB_ERR_DECL_MISMATCH);
    /* finish without consuming definitions */
    CHECK_STATUS(nvmtl_afb_mapping_init(&mp, &env, &err), NVMTL_AFB_OK);
    CHECK_STATUS(nvmtl_afb_mapping_finish(&mp, &err), NVMTL_AFB_ERR_DECL_MISMATCH);
    /* invalid declaration shapes */
    struct bad_decl { uint32_t proto, link, cc, type; int status; };
    const struct bad_decl bads[] = {
        { 2u, 0u, 0u, 0u, NVMTL_AFB_ERR_MALFORMED },
        { 0u, 1u, 0u, 0u, NVMTL_AFB_ERR_DECL_MISMATCH },
        { 0u, 0u, 1u, 0u, NVMTL_AFB_ERR_DECL_MISMATCH },
        { 0u, 0u, 0u, 1u, NVMTL_AFB_ERR_BAD_TYPE },
    };
    for (uint32_t i = 0; i < (uint32_t)(sizeof bads / sizeof bads[0]); i++) {
        mock_reset(&m); mock_bind(&m, &env);
        const uint32_t voidt = add_type(&m, NVMTL_AFB_TYPE_VOID, 0, 0, 0);
        const uint32_t fnt = add_func(&m, voidt, 0u, 0u);
        const uint32_t it = add_int(&m, 32u);
        add_decl(&m, bads[i].type ? it : fnt, bads[i].proto, bads[i].link,
                 bads[i].cc);
        CHECK_STATUS(nvmtl_afb_mapping_init(&mp, &env, &err), NVMTL_AFB_OK);
        CHECK_STATUS(nvmtl_afb_mapping_next_defined(&mp, &out, &idx, &err),
                     bads[i].status);
    }
    /* vararg and over-budget parameter count */
    mock_reset(&m); mock_bind(&m, &env);
    const uint32_t vt = add_type(&m, NVMTL_AFB_TYPE_VOID, 0, 0, 0);
    const uint32_t vf = add_func(&m, vt, 0u, 1u);
    add_decl(&m, vf, 0u, 0u, 0u);
    CHECK_STATUS(nvmtl_afb_mapping_init(&mp, &env, &err), NVMTL_AFB_OK);
    CHECK_STATUS(nvmtl_afb_mapping_next_defined(&mp, &out, &idx, &err),
                 NVMTL_AFB_ERR_UNSUPPORTED_TYPE);
    mock_reset(&m); mock_bind(&m, &env);
    const uint32_t vt2 = add_type(&m, NVMTL_AFB_TYPE_VOID, 0, 0, 0);
    const uint32_t bigp = add_func(&m, vt2, 257u, 0u);
    add_decl(&m, bigp, 0u, 0u, 0u);
    CHECK_STATUS(nvmtl_afb_mapping_init(&mp, &env, &err), NVMTL_AFB_OK);
    CHECK_STATUS(nvmtl_afb_mapping_next_defined(&mp, &out, &idx, &err),
                 NVMTL_AFB_ERR_LIMIT);
    /* prototype rejected by body_begin, bad callback args */
    mock_reset(&m); mock_bind(&m, &env);
    const uint32_t vty2 = add_type(&m, NVMTL_AFB_TYPE_VOID, 0, 0, 0);
    const uint32_t ftp = add_func(&m, vty2, 0u, 0u);
    add_decl(&m, ftp, 1u, 0u, 0u);
    add_decl(&m, ftp, 0u, 0u, 0u);
    nvmtl_afb_body_t *body = NULL;
    CHECK_STATUS(nvmtl_afb_body_begin(&body, &env, &m.decls[0], &err),
                 NVMTL_AFB_ERR_DECL_MISMATCH);
    CHECK(body == NULL);
    CHECK_STATUS(nvmtl_afb_body_begin(&body, &env, &m.decls[1], &err), NVMTL_AFB_OK);
    nvmtl_afb_body_free(body);
    nvmtl_afb_env_t empty; memset(&empty, 0, sizeof empty);
    CHECK_STATUS(nvmtl_afb_mapping_init(&mp, &empty, &err), NVMTL_AFB_ERR_ARG);
    CHECK_STATUS(nvmtl_afb_body_begin(&body, &empty, &m.decls[1], &err),
                 NVMTL_AFB_ERR_ARG);
    CHECK_STATUS(nvmtl_afb_body_record(NULL, NULL, &err), NVMTL_AFB_ERR_ARG);
    CHECK_STATUS(nvmtl_afb_body_end(NULL, &err), NVMTL_AFB_ERR_ARG);
    nvmtl_afb_body_free(NULL);
}

/* ---- explicit read-only semantic-layer adapter ---- */

static void test_sem_adapter(void)
{
    nvmtl_air_sem_module_t mod;
    nvmtl_afb_env_t env;
    nvmtl_afb_body_t *b = NULL;
    nvmtl_afb_error_t err;
    nvmtl_afb_mapping_t mp;
    nvmtl_afb_function_decl_t decl;
    uint32_t idx;
    memset(&mod, 0, sizeof mod);
    mod.type_count = 3u;
    mod.types[0].kind = NVMTL_AIR_SEM_TYPE_INTEGER;
    mod.types[0].int_bits = 32u;
    mod.types[1].kind = NVMTL_AIR_SEM_TYPE_VOID;
    mod.types[2].kind = NVMTL_AIR_SEM_TYPE_FUNCTION;
    mod.types[2].ret_type = 0u;
    mod.types[2].param_count = 0u;
    mod.value_count = 2u;
    mod.values[0].kind = NVMTL_AIR_SEM_VALUE_FUNCTION;
    mod.values[0].type_id = 2u;
    mod.values[1].kind = NVMTL_AIR_SEM_VALUE_CONSTANT;
    mod.values[1].type_id = 0u;
    mod.func_count = 1u;
    mod.functions[0].type_id = 2u;
    mod.functions[0].linkage = NVMTL_AIR_SEM_LINK_INTERNAL;
    nvmtl_afb_env_from_sem_module(&env, &mod);
    CHECK_STATUS(nvmtl_afb_mapping_init(&mp, &env, &err), NVMTL_AFB_OK);
    CHECK_STATUS(nvmtl_afb_mapping_next_defined(&mp, &decl, &idx, &err),
                 NVMTL_AFB_OK);
    CHECK_EQ(decl.type_id, 2u);
    CHECK_EQ(decl.is_proto, 0u);
    CHECK_EQ(decl.linkage, NVMTL_AIR_SEM_LINK_INTERNAL);
    CHECK_STATUS(nvmtl_afb_mapping_note_body(&mp, &err), NVMTL_AFB_OK);
    CHECK_STATUS(nvmtl_afb_mapping_next_defined(&mp, &decl, &idx, &err),
                 NVMTL_AFB_DONE);
    CHECK_STATUS(nvmtl_afb_mapping_finish(&mp, &err), NVMTL_AFB_OK);
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &decl, &err), NVMTL_AFB_OK);
    {
        const uint64_t d[] = { 1 };
        const uint64_t ret[] = { 1 };
        CHECK_STATUS(feed_raw(b, 1, d, 1, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                     NVMTL_AFB_OK);
        CHECK_STATUS(feed_raw(b, 10, ret, 1, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                     NVMTL_AFB_OK);
    }
    CHECK_STATUS(nvmtl_afb_body_end(b, &err), NVMTL_AFB_OK);
    nvmtl_afb_body_free(b);
}


static void test_branch_shapes(void)
{
    mock_t m; nvmtl_afb_env_t env; nvmtl_afb_body_t *b = NULL;
    nvmtl_afb_error_t err; nvmtl_afb_stats_t st;
    const uint64_t d2[] = { 2 };
    const uint64_t br1[] = { 1 };
    mock_reset(&m); mock_bind(&m, &env);
    const uint32_t vty = add_type(&m, NVMTL_AFB_TYPE_VOID, 0, 0, 0);
    const uint32_t ft = add_func(&m, vty, 0u, 0u);
    (void)add_value(&m, NVMTL_AFB_VALUE_FUNCTION, ft);
    nvmtl_afb_function_decl_t dc = { ft, 0u, 0u, 0u };
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d2, 1, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 11, br1, 1, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 10, NULL, 0, &err), NVMTL_AFB_OK);
    CHECK_STATUS(nvmtl_afb_body_end(b, &err), NVMTL_AFB_OK);
    nvmtl_afb_body_stats(b, &st);
    CHECK_EQ(st.branches, 1u);
    CHECK_EQ(st.blocks_terminated, 2u);
    nvmtl_afb_body_free(b);
    /* branch arities other than 1/3 are malformed */
    const uint64_t br2[] = { 1, 1 };
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d2, 1, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed_raw(b, 11, br2, 2, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                 NVMTL_AFB_ERR_RECORD_OPERANDS);
    nvmtl_afb_body_free(b);
    /* record after a failed body keeps the first structured error */
    CHECK_STATUS(nvmtl_afb_body_begin(&b, &env, &dc, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed(&m, b, 1, d2, 1, &err), NVMTL_AFB_OK);
    CHECK_STATUS(feed_raw(b, 20, NULL, 0, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                 NVMTL_AFB_ERR_UNSUPPORTED_OP);
    CHECK_STATUS(feed_raw(b, 15, NULL, 0, NVMTL_AFB_PAYLOAD_NONE, 0, &err),
                 NVMTL_AFB_ERR_UNSUPPORTED_OP);
    nvmtl_afb_body_free(b);
}

int main(void)
{
    test_void_return();
    test_multiblock_arith_cast_branch();
    test_binop_all_int_and_float();
    test_all_casts();
    test_switch_and_struct_return();
    test_negative_binop_and_types();
    test_negative_refs_and_shape();
    test_negative_control_flow();
    test_negative_cast();
    test_negative_switch();
    test_declaration_mapping();
    test_sem_adapter();
    test_branch_shapes();
    if (g_failures != 0) {
        fprintf(stderr, "test_air_function_body: %d FAILURES of %d checks\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_air_function_body: OK (%d checks)\n", g_checks);
    return 0;
}
