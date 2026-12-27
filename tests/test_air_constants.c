/*
 * NullArc - independent AIR CONSTANTS_BLOCK (block 11) decoder regression
 * tests. SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Original hand-authored synthetic record cases for src/nmplugin/
 * nvmtl_air_constants.c: bitwise integer/float/zero/aggregate/DATA preservation,
 * SETTYPE validation, width and value-id numbering checks, aggregate
 * reference checks against a read-only prior-value resolver, budget
 * boundaries, malformed/truncated/out-of-range/unknown/unsupported record
 * rejections. Strictly CPU-only; no LLVM, Vulkan/RADV, libLLVM or I/O.
 */
#include "nvmtl_air_constants.h"

#include <stdint.h>
#include <stdio.h>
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

#define CHECK_U64(a, b) do { \
    const unsigned long long _a = (unsigned long long)(a); \
    const unsigned long long _b = (unsigned long long)(b); \
    g_checks++; \
    if (_a != _b) { \
        fprintf(stderr, "FAIL %s:%d: %s=0x%llx != %s=0x%llx\n", \
                __FILE__, __LINE__, #a, _a, #b, _b); \
        g_failures++; \
    } \
} while (0)

typedef struct {
    nvmtl_air_sem_type_t types[NVMTL_AIR_SEM_MAX_TYPES];
    uint32_t count;
} type_builder_t;

typedef struct {
    uint32_t type_by_id[256];
    int      present[256];
    int      calls;
    int      fail;
    int      bad_type;
} resolver_t;

static int resolver_cb(void *ctx, uint32_t value_id, uint32_t *type_id_out,
                       uint32_t *is_constant_out)
{
    resolver_t *r = (resolver_t *)ctx;
    r->calls++;
    if (r->fail || value_id >= 256u || !r->present[value_id]) return -1;
    uint32_t tid = (r->bad_type && value_id == 255u)
                   ? NVMTL_AIR_CONSTANTS_NO_INDEX : r->type_by_id[value_id];
    *type_id_out = tid;
    *is_constant_out = 0u;
    return 0;
}

static uint32_t tb_type(type_builder_t *tb)
{
    uint32_t id = tb->count++;
    memset(&tb->types[id], 0, sizeof tb->types[id]);
    tb->types[id].pointee_type = NVMTL_AIR_CONSTANTS_NO_INDEX;
    tb->types[id].elem_type = NVMTL_AIR_CONSTANTS_NO_INDEX;
    return id;
}

static uint32_t tb_int(type_builder_t *tb, uint32_t bits)
{
    uint32_t id = tb_type(tb);
    tb->types[id].kind = NVMTL_AIR_SEM_TYPE_INTEGER;
    tb->types[id].int_bits = bits;
    return id;
}

static uint32_t tb_float(type_builder_t *tb, uint32_t bits)
{
    uint32_t id = tb_type(tb);
    tb->types[id].kind = NVMTL_AIR_SEM_TYPE_FLOAT;
    tb->types[id].float_bits = bits;
    return id;
}

static uint32_t tb_half(type_builder_t *tb)
{
    uint32_t id = tb_type(tb);
    tb->types[id].kind = NVMTL_AIR_SEM_TYPE_HALF;
    return id;
}

static uint32_t tb_ptr(type_builder_t *tb, uint32_t pointee)
{
    uint32_t id = tb_type(tb);
    tb->types[id].kind = NVMTL_AIR_SEM_TYPE_POINTER;
    tb->types[id].pointee_type = pointee;
    tb->types[id].elem_type = pointee;
    tb->types[id].addrspace = 0u;
    return id;
}

static uint32_t tb_opaque_ptr(type_builder_t *tb)
{
    uint32_t id = tb_type(tb);
    tb->types[id].kind = NVMTL_AIR_SEM_TYPE_POINTER;
    tb->types[id].pointee_type = NVMTL_AIR_CONSTANTS_NO_INDEX;
    tb->types[id].elem_type = NVMTL_AIR_CONSTANTS_NO_INDEX;
    return id;
}

static uint32_t tb_vector(type_builder_t *tb, uint32_t lanes, uint32_t elem)
{
    uint32_t id = tb_type(tb);
    tb->types[id].kind = NVMTL_AIR_SEM_TYPE_VECTOR;
    tb->types[id].elem_count = lanes;
    tb->types[id].elem_type = elem;
    return id;
}

static uint32_t tb_array(type_builder_t *tb, uint64_t len, uint32_t elem)
{
    uint32_t id = tb_type(tb);
    tb->types[id].kind = NVMTL_AIR_SEM_TYPE_ARRAY;
    tb->types[id].array_len = len;
    tb->types[id].elem_type = elem;
    return id;
}

static uint32_t tb_struct(type_builder_t *tb, uint32_t fields,
                          const uint32_t *field_types)
{
    uint32_t id = tb_type(tb);
    tb->types[id].kind = NVMTL_AIR_SEM_TYPE_STRUCT;
    tb->types[id].field_count = fields;
    for (uint32_t i = 0; i < fields; i++)
        tb->types[id].field_types[i] = field_types[i];
    return id;
}

static uint32_t tb_kind(type_builder_t *tb, uint32_t kind)
{
    uint32_t id = tb_type(tb);
    tb->types[id].kind = kind;
    return id;
}

static uint64_t enc_signed(int64_t v)
{
    if (v >= 0) return ((uint64_t)v) << 1;
    if (v == INT64_MIN) return 1u;
    return (((uint64_t)(-v)) << 1) | 1u;
}

static void state_init(nvmtl_air_constants_t *st, type_builder_t *tb,
                       uint32_t value_base, resolver_t *res)
{
    nvmtl_air_constants_view_t v;
    memset(&v, 0, sizeof v);
    v.types = tb->types;
    v.type_count = tb->count;
    v.value_base = value_base;
    if (res) {
        v.resolve_prior = resolver_cb;
        v.resolve_ctx = res;
    }
    memset(st, 0, sizeof *st);
    CHECK_EQ(nvmtl_air_constants_init(st, &v), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(st->current_type_id, NVMTL_AIR_CONSTANTS_NO_INDEX);
}

static int rec(nvmtl_air_constants_t *st, uint32_t code,
               const uint64_t *ops, uint32_t nops, uint32_t payload,
               nvmtl_air_decode_error_t *err)
{
    nvmtl_air_constants_record_t r;
    memset(&r, 0, sizeof r);
    r.code = code;
    r.operands = ops;
    r.operand_count = nops;
    r.payload_kind = payload;
    r.bit_offset = 32u;
    return nvmtl_air_constants_record(st, &r, err);
}

static int rec1(nvmtl_air_constants_t *st, uint32_t code, uint64_t a)
{
    return rec(st, code, &a, 1u, NVMTL_AIR_CONSTANTS_PAYLOAD_NONE, NULL);
}

static int rec0(nvmtl_air_constants_t *st, uint32_t code)
{
    return rec(st, code, NULL, 0u, NVMTL_AIR_CONSTANTS_PAYLOAD_NONE, NULL);
}

static void expect_err(nvmtl_air_constants_t *st, uint32_t code,
                       const uint64_t *ops, uint32_t nops, uint32_t payload,
                       int status)
{
    nvmtl_air_decode_error_t err;
    memset(&err, 0, sizeof err);
    const uint32_t before = st->const_count;
    CHECK_EQ(rec(st, code, ops, nops, payload, &err), status);
    CHECK_EQ(err.status, status);
    CHECK_EQ(err.block_id, NVMTL_AIR_CONSTANTS_BLOCK_ID);
    CHECK_EQ(err.record_code, code);
    CHECK_EQ(err.abbrev_id, UINT32_MAX);
    CHECK_EQ(st->const_count, before);
}

static void expect_err1(nvmtl_air_constants_t *st, uint32_t code, uint64_t a,
                        int status)
{
    expect_err(st, code, &a, 1u, NVMTL_AIR_CONSTANTS_PAYLOAD_NONE, status);
}

static void test_init_and_args(void)
{
    nvmtl_air_constants_t st;
    nvmtl_air_constants_view_t view;
    type_builder_t tb;
    uint32_t i32;
    memset(&tb, 0, sizeof tb);
    i32 = tb_int(&tb, 32);
    memset(&view, 0, sizeof view);
    view.types = tb.types;
    view.type_count = tb.count;

    CHECK_EQ(nvmtl_air_constants_init(NULL, &view), NVMTL_AIR_DECODE_ERR_ARG);
    CHECK_EQ(nvmtl_air_constants_init(&st, NULL), NVMTL_AIR_DECODE_ERR_ARG);
    memset(&view, 0, sizeof view);
    view.type_count = 1u;
    CHECK_EQ(nvmtl_air_constants_init(&st, &view), NVMTL_AIR_DECODE_ERR_ARG);
    view.types = tb.types;
    view.type_count = NVMTL_AIR_SEM_MAX_TYPES + 1u;
    CHECK_EQ(nvmtl_air_constants_init(&st, &view), NVMTL_AIR_DECODE_ERR_ARG);

    state_init(&st, &tb, 0u, NULL);
    CHECK_EQ(nvmtl_air_constants_record(NULL, NULL, NULL), NVMTL_AIR_DECODE_ERR_ARG);
    nvmtl_air_constants_record_t r;
    memset(&r, 0, sizeof r);
    CHECK_EQ(nvmtl_air_constants_record(&st, NULL, NULL), NVMTL_AIR_DECODE_ERR_ARG);
    CHECK_EQ(nvmtl_air_constants_record(NULL, &r, NULL), NVMTL_AIR_DECODE_ERR_ARG);
    r.code = 4u;
    r.operands = NULL;
    r.operand_count = 1u;
    CHECK_EQ(nvmtl_air_constants_record(&st, &r, NULL), NVMTL_AIR_DECODE_ERR_ARG);
    r.operand_count = 0u;
    r.payload_kind = 3u;
    CHECK_EQ(nvmtl_air_constants_record(&st, &r, NULL), NVMTL_AIR_DECODE_ERR_MALFORMED);
    CHECK_EQ(nvmtl_air_constants_finalize(NULL, NULL), NVMTL_AIR_DECODE_ERR_ARG);

    nvmtl_air_decode_error_t err;
    memset(&err, 0xff, sizeof err);
    CHECK_EQ(nvmtl_air_constants_finalize(&st, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(err.status, NVMTL_AIR_DECODE_OK);
    CHECK_EQ(err.block_id, NVMTL_AIR_CONSTANTS_BLOCK_ID);
    CHECK_EQ(err.record_code, UINT32_MAX);

    /* Empty block is allowed. */
    state_init(&st, &tb, 0u, NULL);
    CHECK_EQ(nvmtl_air_constants_finalize(&st, NULL), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(st.const_count, 0u);
    (void)i32;
}

static void test_integer_widths(void)
{
    type_builder_t tb;
    memset(&tb, 0, sizeof tb);
    const uint32_t i1 = tb_int(&tb, 1);
    const uint32_t i8 = tb_int(&tb, 8);
    const uint32_t i16 = tb_int(&tb, 16);
    const uint32_t i32 = tb_int(&tb, 32);
    const uint32_t i64 = tb_int(&tb, 64);
    const uint32_t f32 = tb_float(&tb, 32);
    nvmtl_air_constants_t st;
    state_init(&st, &tb, 7u, NULL);

    /* Constants before SETTYPE fail closed. */
    expect_err1(&st, 4u, enc_signed(1), NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);

    CHECK_EQ(rec1(&st, 1u, i1), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(rec1(&st, 4u, enc_signed(0)), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(st.const_count, 1u);
    CHECK_EQ(st.values[0].kind, NVMTL_AIR_CONSTANTS_KIND_INTEGER);
    CHECK_EQ(st.values[0].type_id, i1);
    CHECK_EQ(st.values[0].bit_width, 1u);
    CHECK_EQ(st.values[0].value_id, 7u);
    CHECK_EQ(st.values[0].record_code, 4u);
    CHECK_U64(st.values[0].bits, 0x0u);
    CHECK_EQ(st.values[0].signed_value, 0);
    CHECK_EQ(rec1(&st, 4u, enc_signed(-1)), NVMTL_AIR_DECODE_OK);
    CHECK_U64(st.values[1].bits, 0x1u);
    CHECK_EQ(st.values[1].signed_value, -1);
    CHECK_EQ(st.values[1].value_id, 8u);
    expect_err1(&st, 4u, enc_signed(1), NVMTL_AIR_DECODE_ERR_MALFORMED);
    CHECK_EQ(rec0(&st, 4u), NVMTL_AIR_DECODE_ERR_MALFORMED);
    uint64_t two[2] = { 0u, 0u };
    expect_err(&st, 4u, two, 2u, NVMTL_AIR_CONSTANTS_PAYLOAD_NONE,
               NVMTL_AIR_DECODE_ERR_MALFORMED);

    CHECK_EQ(rec1(&st, 1u, i8), NVMTL_AIR_DECODE_OK);
    const struct { int64_t v; uint64_t bits; } i8c[] = {
        { 0, 0x00u }, { 1, 0x01u }, { -1, 0xffu },
        { 127, 0x7fu }, { -128, 0x80u },
    };
    for (size_t k = 0; k < sizeof i8c / sizeof i8c[0]; k++) {
        const uint32_t before = st.const_count;
        CHECK_EQ(rec1(&st, 4u, enc_signed(i8c[k].v)), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(st.values[before].kind, NVMTL_AIR_CONSTANTS_KIND_INTEGER);
        CHECK_EQ(st.values[before].bit_width, 8u);
        CHECK_EQ(st.values[before].signed_value, i8c[k].v);
        CHECK_U64(st.values[before].bits, i8c[k].bits);
        CHECK_EQ(st.values[before].value_id, 7u + before);
    }
    expect_err1(&st, 4u, enc_signed(128), NVMTL_AIR_DECODE_ERR_MALFORMED);
    expect_err1(&st, 4u, enc_signed(-129), NVMTL_AIR_DECODE_ERR_MALFORMED);

    CHECK_EQ(rec1(&st, 1u, i16), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(rec1(&st, 4u, enc_signed(32767)), NVMTL_AIR_DECODE_OK);
    CHECK_U64(st.values[st.const_count - 1u].bits, 0x7fffu);
    CHECK_EQ(rec1(&st, 4u, enc_signed(-32768)), NVMTL_AIR_DECODE_OK);
    CHECK_U64(st.values[st.const_count - 1u].bits, 0x8000u);
    CHECK_EQ(st.values[st.const_count - 1u].bit_width, 16u);
    expect_err1(&st, 4u, enc_signed(32768), NVMTL_AIR_DECODE_ERR_MALFORMED);

    CHECK_EQ(rec1(&st, 1u, i32), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(rec1(&st, 4u, enc_signed(2147483647)), NVMTL_AIR_DECODE_OK);
    CHECK_U64(st.values[st.const_count - 1u].bits, 0x7fffffffu);
    CHECK_EQ(rec1(&st, 4u, enc_signed(-2147483647 - 1)), NVMTL_AIR_DECODE_OK);
    CHECK_U64(st.values[st.const_count - 1u].bits, 0x80000000u);
    CHECK_EQ(st.values[st.const_count - 1u].bit_width, 32u);
    expect_err1(&st, 4u, enc_signed(2147483648LL),
                NVMTL_AIR_DECODE_ERR_MALFORMED);
    expect_err1(&st, 4u, enc_signed(-2147483649LL),
                NVMTL_AIR_DECODE_ERR_MALFORMED);

    CHECK_EQ(rec1(&st, 1u, i64), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(rec1(&st, 4u, enc_signed(0)), NVMTL_AIR_DECODE_OK);
    CHECK_U64(st.values[st.const_count - 1u].bits, 0u);
    CHECK_EQ(rec1(&st, 4u, enc_signed(1)), NVMTL_AIR_DECODE_OK);
    CHECK_U64(st.values[st.const_count - 1u].bits, 1u);
    CHECK_EQ(rec1(&st, 4u, enc_signed(-1)), NVMTL_AIR_DECODE_OK);
    CHECK_U64(st.values[st.const_count - 1u].bits, 0xffffffffffffffffull);
    CHECK_EQ(rec1(&st, 4u, enc_signed(INT64_MAX)), NVMTL_AIR_DECODE_OK);
    CHECK_U64(st.values[st.const_count - 1u].bits, 0x7fffffffffffffffull);
    CHECK_EQ(st.values[st.const_count - 1u].signed_value, INT64_MAX);
    CHECK_EQ(rec1(&st, 4u, enc_signed(INT64_MIN)), NVMTL_AIR_DECODE_OK);
    CHECK_U64(st.values[st.const_count - 1u].bits, 0x8000000000000000ull);
    CHECK_EQ(st.values[st.const_count - 1u].signed_value, INT64_MIN);
    CHECK_EQ(st.values[st.const_count - 1u].bit_width, 64u);
    /* Raw sign-rotated encodings: v=2 -> 1; v=3 -> -1; v=1 -> INT64_MIN. */
    CHECK_EQ(rec1(&st, 4u, 2u), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(st.values[st.const_count - 1u].signed_value, 1);
    CHECK_EQ(rec1(&st, 4u, 3u), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(st.values[st.const_count - 1u].signed_value, -1);
    CHECK_EQ(rec1(&st, 4u, 1u), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(st.values[st.const_count - 1u].signed_value, INT64_MIN);

    /* Type mismatch and SETTYPE validation cases. */
    CHECK_EQ(rec1(&st, 1u, f32), NVMTL_AIR_DECODE_OK);
    expect_err1(&st, 4u, enc_signed(1), NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);

    type_builder_t bad;
    memset(&bad, 0, sizeof bad);
    const uint32_t b_i0 = tb_int(&bad, 0);
    const uint32_t b_i65 = tb_int(&bad, 65);
    const uint32_t b_f64 = tb_float(&bad, 64);
    const uint32_t b_void = tb_kind(&bad, NVMTL_AIR_SEM_TYPE_VOID);
    const uint32_t b_fn = tb_kind(&bad, NVMTL_AIR_SEM_TYPE_FUNCTION);
    const uint32_t b_label = tb_kind(&bad, NVMTL_AIR_SEM_TYPE_LABEL);
    const uint32_t b_opaque = tb_kind(&bad, NVMTL_AIR_SEM_TYPE_OPAQUE);
    const uint32_t b_md = tb_kind(&bad, NVMTL_AIR_SEM_TYPE_METADATA);
    const uint32_t b_v0 = tb_vector(&bad, 0u, b_i0);
    const uint32_t b_v5 = tb_vector(&bad, 5u, b_i0);
    const uint32_t b_vvoid = tb_vector(&bad, 4u, b_void);
    const uint32_t b_vbad = tb_vector(&bad, 4u, 999u);
    const uint32_t b_abad = tb_array(&bad, 4u, 999u);
    const uint32_t b_avoid = tb_array(&bad, 4u, b_void);
    const uint32_t b_abig = tb_array(&bad, NVMTL_AIR_SEM_MAX_ARRAY_ELEMENTS + 1u,
                                     b_i0);
    const uint32_t pbad_fields[2] = { b_i0, 999u };
    const uint32_t b_sbad = tb_struct(&bad, 2u, pbad_fields);
    const uint32_t pvoid_fields[1] = { b_void };
    const uint32_t b_svoid = tb_struct(&bad, 1u, pvoid_fields);
    const uint32_t b_ptrbad = tb_ptr(&bad, 999u);

    nvmtl_air_constants_t bt;
    state_init(&bt, &bad, 0u, NULL);
    expect_err1(&bt, 1u, 999u, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    expect_err1(&bt, 1u, b_i0, NVMTL_AIR_DECODE_ERR_MALFORMED);
    expect_err1(&bt, 1u, b_i65, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    expect_err1(&bt, 1u, b_f64, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    expect_err1(&bt, 1u, b_void, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    expect_err1(&bt, 1u, b_fn, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    expect_err1(&bt, 1u, b_label, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    expect_err1(&bt, 1u, b_opaque, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    expect_err1(&bt, 1u, b_md, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    expect_err1(&bt, 1u, b_v0, NVMTL_AIR_DECODE_ERR_MALFORMED);
    expect_err1(&bt, 1u, b_v5, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);
    expect_err1(&bt, 1u, b_vvoid, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    expect_err1(&bt, 1u, b_vbad, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    expect_err1(&bt, 1u, b_abad, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    expect_err1(&bt, 1u, b_avoid, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    expect_err1(&bt, 1u, b_abig, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);
    expect_err1(&bt, 1u, b_sbad, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    expect_err1(&bt, 1u, b_svoid, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    expect_err1(&bt, 1u, b_ptrbad, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    expect_err1(&bt, 1u, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED);
    (void)i16; (void)i32; (void)i64;
}

static void test_float_bits(void)
{
    type_builder_t tb;
    memset(&tb, 0, sizeof tb);
    const uint32_t f32 = tb_float(&tb, 32);
    const uint32_t half = tb_half(&tb);
    const uint32_t i32 = tb_int(&tb, 32);
    const uint32_t vec4 = tb_vector(&tb, 4u, f32);
    nvmtl_air_constants_t st;
    state_init(&st, &tb, 20u, NULL);

    CHECK_EQ(rec1(&st, 1u, f32), NVMTL_AIR_DECODE_OK);
    const uint32_t f32_bits[] = {
        0x00000000u, /* +0.0 */
        0x80000000u, /* -0.0 */
        0x3f800000u, /* 1.0 */
        0xbf800000u, /* -1.0 */
        0x7f800000u, /* +inf */
        0xff800000u, /* -inf */
        0x7fc00001u, /* quiet NaN payload */
        0x7f800001u, /* signaling NaN */
        0x00000001u, /* smallest subnormal */
        0x7f7fffffu, /* max finite */
    };
    for (size_t k = 0; k < sizeof f32_bits / sizeof f32_bits[0]; k++) {
        const uint32_t before = st.const_count;
        CHECK_EQ(rec1(&st, 6u, f32_bits[k]), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(st.values[before].kind, NVMTL_AIR_CONSTANTS_KIND_FLOAT);
        CHECK_EQ(st.values[before].type_id, f32);
        CHECK_EQ(st.values[before].bit_width, 32u);
        CHECK_EQ(st.values[before].record_code, 6u);
        CHECK_U64(st.values[before].bits, f32_bits[k]);
        CHECK_EQ(st.values[before].signed_value, 0);
        CHECK_EQ(st.values[before].value_id, 20u + before);
    }
    expect_err1(&st, 6u, 0x100000000ull, NVMTL_AIR_DECODE_ERR_MALFORMED);
    CHECK_EQ(rec0(&st, 6u), NVMTL_AIR_DECODE_ERR_MALFORMED);
    uint64_t two[2] = { 0u, 1u };
    expect_err(&st, 6u, two, 2u, NVMTL_AIR_CONSTANTS_PAYLOAD_NONE,
               NVMTL_AIR_DECODE_ERR_MALFORMED);

    CHECK_EQ(rec1(&st, 1u, half), NVMTL_AIR_DECODE_OK);
    const uint32_t half_bits[] = {
        0x0000u, 0x8000u, 0x3c00u, 0xbc00u, 0x7c00u, 0xfc00u,
        0x7e00u, 0x7c01u, 0x0001u, 0x7bffu, 0xffffu,
    };
    for (size_t k = 0; k < sizeof half_bits / sizeof half_bits[0]; k++) {
        const uint32_t before = st.const_count;
        CHECK_EQ(rec1(&st, 6u, half_bits[k]), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(st.values[before].kind, NVMTL_AIR_CONSTANTS_KIND_FLOAT);
        CHECK_EQ(st.values[before].type_id, half);
        CHECK_EQ(st.values[before].bit_width, 16u);
        CHECK_U64(st.values[before].bits, half_bits[k]);
    }
    expect_err1(&st, 6u, 0x10000ull, NVMTL_AIR_DECODE_ERR_MALFORMED);

    CHECK_EQ(rec1(&st, 1u, i32), NVMTL_AIR_DECODE_OK);
    expect_err1(&st, 6u, 0x3f800000ull, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    CHECK_EQ(rec1(&st, 1u, vec4), NVMTL_AIR_DECODE_OK);
    expect_err1(&st, 6u, 0x3f800000ull, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
}

static void test_zero_values(void)
{
    type_builder_t tb;
    memset(&tb, 0, sizeof tb);
    const uint32_t i32 = tb_int(&tb, 32);
    const uint32_t i8 = tb_int(&tb, 8);
    const uint32_t f32 = tb_float(&tb, 32);
    const uint32_t half = tb_half(&tb);
    const uint32_t ptr_i8 = tb_ptr(&tb, i8);
    const uint32_t optr = tb_opaque_ptr(&tb);
    const uint32_t vec4 = tb_vector(&tb, 4u, i32);
    const uint32_t arr3 = tb_array(&tb, 3u, f32);
    const uint32_t arr1ptr = tb_array(&tb, 1u, ptr_i8);
    const uint32_t fields[2] = { i32, f32 };
    const uint32_t str = tb_struct(&tb, 2u, fields);
    nvmtl_air_constants_t st;
    state_init(&st, &tb, 0u, NULL);

    const struct { uint32_t tid; uint32_t width; } cases[] = {
        { i32, 32u }, { f32, 32u }, { half, 16u }, { ptr_i8, 0u },
        { optr, 0u }, { vec4, 128u }, { arr3, 96u }, { str, 64u },
        { arr1ptr, 0u },
    };
    for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        const uint32_t before = st.const_count;
        CHECK_EQ(rec1(&st, 1u, cases[k].tid), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(rec0(&st, 2u), NVMTL_AIR_DECODE_OK);
        CHECK_EQ(st.values[before].kind, NVMTL_AIR_CONSTANTS_KIND_ZERO);
        CHECK_EQ(st.values[before].type_id, cases[k].tid);
        CHECK_EQ(st.values[before].record_code, 2u);
        CHECK_EQ(st.values[before].bit_width, cases[k].width);
        CHECK_U64(st.values[before].bits, 0u);
        CHECK_EQ(st.values[before].signed_value, 0);
        CHECK_EQ(st.values[before].value_id, before);
    }
    CHECK_EQ(rec1(&st, 1u, i32), NVMTL_AIR_DECODE_OK);
    expect_err1(&st, 2u, 0u, NVMTL_AIR_DECODE_ERR_MALFORMED);
    uint64_t one[1] = { 1u };
    expect_err(&st, 2u, one, 1u, NVMTL_AIR_CONSTANTS_PAYLOAD_NONE,
               NVMTL_AIR_DECODE_ERR_MALFORMED);
    expect_err(&st, 2u, NULL, 0u, NVMTL_AIR_CONSTANTS_PAYLOAD_BLOB,
               NVMTL_AIR_DECODE_ERR_MALFORMED);
}

static void test_aggregate(void)
{
    type_builder_t tb;
    memset(&tb, 0, sizeof tb);
    const uint32_t i32 = tb_int(&tb, 32);
    const uint32_t i8 = tb_int(&tb, 8);
    const uint32_t f32 = tb_float(&tb, 32);
    const uint32_t fn = tb_kind(&tb, NVMTL_AIR_SEM_TYPE_FUNCTION);
    const uint32_t ptr_fn = tb_ptr(&tb, fn);
    const uint32_t ptr_i8 = tb_ptr(&tb, i8);
    const uint32_t optr = tb_opaque_ptr(&tb);
    const uint32_t vec4 = tb_vector(&tb, 4u, i32);
    const uint32_t arr3 = tb_array(&tb, 3u, f32);
    const uint32_t arr1vec = tb_array(&tb, 1u, vec4);
    const uint32_t arr1ptr = tb_array(&tb, 1u, ptr_i8);
    const uint32_t st_fields[3] = { i32, ptr_fn, ptr_i8 };
    const uint32_t str = tb_struct(&tb, 3u, st_fields);
    const uint32_t optr_fields[1] = { optr };
    const uint32_t stroptr = tb_struct(&tb, 1u, optr_fields);

    resolver_t res;
    memset(&res, 0, sizeof res);
    /* Prior module values (absolute ids below value_base=10):
     * id 1 = function value (fn type, non-constant); id 2 = ptr_i8 constant;
     * id 3 = fn type with is_constant wrongly 1? resolver_cb always returns 0
     * (non-constant); opaque pointer accepts non-constant address-like. */
    res.present[1] = 1; res.type_by_id[1] = fn;
    res.present[2] = 1; res.type_by_id[2] = ptr_i8;
    res.present[4] = 1; res.type_by_id[4] = i32;

    nvmtl_air_constants_t st;
    state_init(&st, &tb, 10u, &res);

    CHECK_EQ(rec1(&st, 1u, i32), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(rec1(&st, 4u, enc_signed(1)), NVMTL_AIR_DECODE_OK); /* id 10 */
    CHECK_EQ(rec1(&st, 4u, enc_signed(2)), NVMTL_AIR_DECODE_OK); /* id 11 */
    CHECK_EQ(rec1(&st, 4u, enc_signed(3)), NVMTL_AIR_DECODE_OK); /* id 12 */
    CHECK_EQ(rec1(&st, 4u, enc_signed(4)), NVMTL_AIR_DECODE_OK); /* id 13 */
    CHECK_EQ(rec1(&st, 1u, f32), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(rec1(&st, 6u, 0x3f800000u), NVMTL_AIR_DECODE_OK);  /* id 14 */
    CHECK_EQ(rec1(&st, 6u, 0x40000000u), NVMTL_AIR_DECODE_OK);  /* id 15 */
    CHECK_EQ(rec1(&st, 6u, 0x40400000u), NVMTL_AIR_DECODE_OK);  /* id 16 */
    CHECK_EQ(rec1(&st, 1u, ptr_i8), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(rec0(&st, 2u), NVMTL_AIR_DECODE_OK);                /* id 17 ptr null */

    /* Vector aggregate referencing earlier scalar constants by absolute id. */
    CHECK_EQ(rec1(&st, 1u, vec4), NVMTL_AIR_DECODE_OK);
    const uint64_t vops[4] = { 10u, 11u, 12u, 13u };
    CHECK_EQ(rec(&st, 7u, vops, 4u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY, NULL),
             NVMTL_AIR_DECODE_OK);
    const nvmtl_air_constants_value_t *agg = &st.values[st.const_count - 1u];
    CHECK_EQ(agg->kind, NVMTL_AIR_CONSTANTS_KIND_AGGREGATE);
    CHECK_EQ(agg->type_id, vec4);
    CHECK_EQ(agg->elem_type_id, i32);
    CHECK_EQ(agg->elem_count, 4u);
    CHECK_EQ(agg->bit_width, 128u);
    CHECK_EQ(agg->record_code, 7u);
    CHECK_EQ(agg->value_id, 18u);
    for (uint32_t i = 0; i < 4u; i++)
        CHECK_U64(agg->elements[i], vops[i]);
    CHECK_EQ(res.calls, 0);

    /* Array aggregate of floats. */
    CHECK_EQ(rec1(&st, 1u, arr3), NVMTL_AIR_DECODE_OK);
    const uint64_t aops[3] = { 14u, 15u, 16u };
    CHECK_EQ(rec(&st, 7u, aops, 3u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY, NULL),
             NVMTL_AIR_DECODE_OK);
    agg = &st.values[st.const_count - 1u];
    CHECK_EQ(agg->kind, NVMTL_AIR_CONSTANTS_KIND_AGGREGATE);
    CHECK_EQ(agg->elem_type_id, f32);
    CHECK_EQ(agg->elem_count, 3u);
    CHECK_EQ(agg->bit_width, 96u);
    for (uint32_t i = 0; i < 3u; i++) CHECK_U64(agg->elements[i], aops[i]);

    /* Nested aggregate: [1 x <4 x i32>] references the earlier vector. */
    CHECK_EQ(rec1(&st, 1u, arr1vec), NVMTL_AIR_DECODE_OK);
    const uint64_t nops[1] = { 18u };
    CHECK_EQ(rec(&st, 7u, nops, 1u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY, NULL),
             NVMTL_AIR_DECODE_OK);
    agg = &st.values[st.const_count - 1u];
    CHECK_EQ(agg->kind, NVMTL_AIR_CONSTANTS_KIND_AGGREGATE);
    CHECK_EQ(agg->elem_type_id, vec4);
    CHECK_U64(agg->elements[0], 18u);
    CHECK_EQ(agg->bit_width, 128u);

    /* Array of pointers referencing a prior null pointer constant. */
    CHECK_EQ(rec1(&st, 1u, arr1ptr), NVMTL_AIR_DECODE_OK);
    const uint64_t pops[1] = { 17u };
    CHECK_EQ(rec(&st, 7u, pops, 1u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY, NULL),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(st.values[st.const_count - 1u].elem_type_id, ptr_i8);
    CHECK_U64(st.values[st.const_count - 1u].elements[0], 17u);

    /* Struct aggregate: local constant i32, prior function ptr via legacy
     * pointer pointee rule (id 1 has fn type), prior exact-type ptr constant
     * (id 2 has ptr_i8 type). */
    CHECK_EQ(rec1(&st, 1u, str), NVMTL_AIR_DECODE_OK);
    const uint64_t sops[3] = { 10u, 1u, 2u };
    CHECK_EQ(rec(&st, 7u, sops, 3u, NVMTL_AIR_CONSTANTS_PAYLOAD_NONE, NULL),
             NVMTL_AIR_DECODE_OK);
    agg = &st.values[st.const_count - 1u];
    CHECK_EQ(agg->kind, NVMTL_AIR_CONSTANTS_KIND_AGGREGATE);
    CHECK_EQ(agg->elem_type_id, NVMTL_AIR_CONSTANTS_NO_INDEX);
    CHECK_EQ(agg->elem_count, 3u);
    /* Struct contains pointer fields of unknown width, so total width is 0. */
    CHECK_EQ(agg->bit_width, 0u);
    CHECK_EQ(res.calls, 2);

    /* Opaque pointer accepts a non-constant address-like prior value. */
    CHECK_EQ(rec1(&st, 1u, stroptr), NVMTL_AIR_DECODE_OK);
    const uint64_t oops[1] = { 1u };
    CHECK_EQ(rec(&st, 7u, oops, 1u, NVMTL_AIR_CONSTANTS_PAYLOAD_NONE, NULL),
             NVMTL_AIR_DECODE_OK);
    /* Opaque pointer rejects a prior integer constant (id 4, i32). */
    const uint64_t obad[1] = { 4u };
    expect_err(&st, 7u, obad, 1u, NVMTL_AIR_CONSTANTS_PAYLOAD_NONE,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);

    /* Negative aggregate cases. */
    CHECK_EQ(rec1(&st, 1u, vec4), NVMTL_AIR_DECODE_OK);
    const uint64_t short_ops[3] = { 10u, 11u, 12u };
    expect_err(&st, 7u, short_ops, 3u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY,
               NVMTL_AIR_DECODE_ERR_MALFORMED);
    const uint64_t long_ops[5] = { 10u, 11u, 12u, 13u, 14u };
    expect_err(&st, 7u, long_ops, 5u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY,
               NVMTL_AIR_DECODE_ERR_MALFORMED);
    const uint32_t nconst = st.const_count;
    const uint64_t self_ops[4] = { 10u, 11u, 12u, 10u + nconst };
    expect_err(&st, 7u, self_ops, 4u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    const uint64_t fwd_ops[4] = { 10u, 11u, 12u, 10u + nconst + 5u };
    expect_err(&st, 7u, fwd_ops, 4u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    const uint64_t badtype_ops[4] = { 10u, 11u, 12u, 14u }; /* f32 in i32 vec */
    expect_err(&st, 7u, badtype_ops, 4u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    const uint64_t oob_big[4] = { 10u, 11u, 12u, 0x100000000ull };
    expect_err(&st, 7u, oob_big, 4u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    const uint64_t unresolved[4] = { 10u, 11u, 12u, 1u };
    expect_err(&st, 7u, unresolved, 4u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    expect_err(&st, 7u, vops, 4u, NVMTL_AIR_CONSTANTS_PAYLOAD_BLOB,
               NVMTL_AIR_DECODE_ERR_MALFORMED);

    /* Resolver failures and type mismatches. */
    res.fail = 1;
    const uint64_t rops[3] = { 10u, 1u, 2u };
    CHECK_EQ(rec1(&st, 1u, str), NVMTL_AIR_DECODE_OK);
    expect_err(&st, 7u, rops, 3u, NVMTL_AIR_CONSTANTS_PAYLOAD_NONE,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    res.fail = 0;
    res.bad_type = 1;
    res.present[255] = 1;
    res.type_by_id[255] = NVMTL_AIR_CONSTANTS_NO_INDEX;
    /* exp_tid >= type_count check and resolver type mismatch via id 4. */
    const uint64_t mistyped[3] = { 10u, 4u, 2u };
    expect_err(&st, 7u, mistyped, 3u, NVMTL_AIR_CONSTANTS_PAYLOAD_NONE,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    res.bad_type = 0;

    /* Missing resolver for referenced prior id. */
    nvmtl_air_constants_t nores;
    state_init(&nores, &tb, 10u, NULL);
    CHECK_EQ(rec1(&nores, 1u, ptr_i8), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(rec0(&nores, 2u), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(rec1(&nores, 1u, arr1ptr), NVMTL_AIR_DECODE_OK);
    const uint64_t prior_ref[1] = { 2u };
    expect_err(&nores, 7u, prior_ref, 1u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);

    /* Aggregate under non-aggregate set type. */
    CHECK_EQ(rec1(&st, 1u, i32), NVMTL_AIR_DECODE_OK);
    expect_err(&st, 7u, vops, 4u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);

    /* Budget boundaries: array of 48 accepted with 48 refs, 49 rejected. */
    type_builder_t big;
    memset(&big, 0, sizeof big);
    const uint32_t bi32 = tb_int(&big, 32);
    const uint32_t arr48 = tb_array(&big, NVMTL_AIR_CONSTANTS_MAX_ELEMENTS, bi32);
    const uint32_t arr49 = tb_array(&big, NVMTL_AIR_CONSTANTS_MAX_ELEMENTS + 1u,
                                    bi32);
    uint32_t f48[NVMTL_AIR_CONSTANTS_MAX_ELEMENTS];
    for (uint32_t i = 0; i < NVMTL_AIR_CONSTANTS_MAX_ELEMENTS; i++) f48[i] = bi32;
    const uint32_t st48 = tb_struct(&big, NVMTL_AIR_CONSTANTS_MAX_ELEMENTS, f48);
    const uint32_t arr49b = arr49;
    nvmtl_air_constants_t bs;
    state_init(&bs, &big, 0u, NULL);
    CHECK_EQ(rec1(&bs, 1u, bi32), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(rec1(&bs, 4u, enc_signed(7)), NVMTL_AIR_DECODE_OK); /* id 0 */
    CHECK_EQ(rec1(&bs, 1u, arr48), NVMTL_AIR_DECODE_OK);
    uint64_t r48[NVMTL_AIR_CONSTANTS_MAX_ELEMENTS];
    for (uint32_t i = 0; i < NVMTL_AIR_CONSTANTS_MAX_ELEMENTS; i++) r48[i] = 0u;
    CHECK_EQ(rec(&bs, 7u, r48, NVMTL_AIR_CONSTANTS_MAX_ELEMENTS,
                 NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY, NULL), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(bs.values[bs.const_count - 1u].elem_count,
             NVMTL_AIR_CONSTANTS_MAX_ELEMENTS);
    CHECK_EQ(rec1(&bs, 1u, arr49b), NVMTL_AIR_DECODE_OK);
    expect_err(&bs, 7u, r48, 1u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY,
               NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);
    CHECK_EQ(rec1(&bs, 1u, st48), NVMTL_AIR_DECODE_OK);
    uint64_t r48s[NVMTL_AIR_CONSTANTS_MAX_ELEMENTS];
    for (uint32_t i = 0; i < NVMTL_AIR_CONSTANTS_MAX_ELEMENTS; i++) r48s[i] = 0u;
    CHECK_EQ(rec(&bs, 7u, r48s, NVMTL_AIR_CONSTANTS_MAX_ELEMENTS,
                 NVMTL_AIR_CONSTANTS_PAYLOAD_NONE, NULL), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(bs.values[bs.const_count - 1u].bit_width,
             32u * NVMTL_AIR_CONSTANTS_MAX_ELEMENTS);
}

static void test_data(void)
{
    type_builder_t tb;
    memset(&tb, 0, sizeof tb);
    const uint32_t i32 = tb_int(&tb, 32);
    const uint32_t i8 = tb_int(&tb, 8);
    const uint32_t f32 = tb_float(&tb, 32);
    const uint32_t half = tb_half(&tb);
    const uint32_t ptr_i8 = tb_ptr(&tb, i8);
    const uint32_t vec4f = tb_vector(&tb, 4u, f32);
    const uint32_t arr3i = tb_array(&tb, 3u, i32);
    const uint32_t vec2l = tb_vector(&tb, 2u, tb_int(&tb, 64));
    const uint32_t arr2f = tb_array(&tb, 2u, f32);
    const uint32_t vec3h = tb_vector(&tb, 3u, half);
    const uint32_t arr2i8 = tb_array(&tb, 2u, i8);
    const uint32_t arr2p = tb_array(&tb, 2u, ptr_i8);
    const uint32_t arr49 = tb_array(&tb, NVMTL_AIR_CONSTANTS_MAX_ELEMENTS + 1u,
                                    i32);
    nvmtl_air_constants_t st;
    state_init(&st, &tb, 0u, NULL);

    /* <4 x f32> raw data. */
    CHECK_EQ(rec1(&st, 1u, vec4f), NVMTL_AIR_DECODE_OK);
    const uint64_t d1[4] = { 0x3dcccccdull, 0x3f000000ull,
                             0x3e800000ull, 0x3f800000ull };
    CHECK_EQ(rec(&st, 22u, d1, 4u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY, NULL),
             NVMTL_AIR_DECODE_OK);
    const nvmtl_air_constants_value_t *v = &st.values[st.const_count - 1u];
    CHECK_EQ(v->kind, NVMTL_AIR_CONSTANTS_KIND_DATA);
    CHECK_EQ(v->elem_type_id, f32);
    CHECK_EQ(v->elem_count, 4u);
    CHECK_EQ(v->bit_width, 128u);
    CHECK_EQ(v->record_code, 22u);
    for (uint32_t i = 0; i < 4u; i++) CHECK_U64(v->elements[i], d1[i]);

    /* [3 x i32] raw data. */
    CHECK_EQ(rec1(&st, 1u, arr3i), NVMTL_AIR_DECODE_OK);
    const uint64_t d2[3] = { 26u, 7u, 0xffffffffull };
    CHECK_EQ(rec(&st, 22u, d2, 3u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY, NULL),
             NVMTL_AIR_DECODE_OK);
    v = &st.values[st.const_count - 1u];
    CHECK_EQ(v->kind, NVMTL_AIR_CONSTANTS_KIND_DATA);
    CHECK_EQ(v->elem_type_id, i32);
    CHECK_EQ(v->elem_count, 3u);
    CHECK_EQ(v->bit_width, 96u);
    for (uint32_t i = 0; i < 3u; i++) CHECK_U64(v->elements[i], d2[i]);

    /* <2 x i64> raw data including full 64-bit values. */
    CHECK_EQ(rec1(&st, 1u, vec2l), NVMTL_AIR_DECODE_OK);
    const uint64_t d3[2] = { 0x8000000000000000ull, 0xffffffffffffffffull };
    CHECK_EQ(rec(&st, 22u, d3, 2u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY, NULL),
             NVMTL_AIR_DECODE_OK);
    v = &st.values[st.const_count - 1u];
    CHECK_EQ(v->bit_width, 128u);
    CHECK_U64(v->elements[0], d3[0]);
    CHECK_U64(v->elements[1], d3[1]);

    /* [2 x f32] and <3 x f16>. */
    CHECK_EQ(rec1(&st, 1u, arr2f), NVMTL_AIR_DECODE_OK);
    const uint64_t d4[2] = { 0x3f000000ull, 0x80000000ull };
    CHECK_EQ(rec(&st, 22u, d4, 2u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY, NULL),
             NVMTL_AIR_DECODE_OK);
    v = &st.values[st.const_count - 1u];
    CHECK_EQ(v->elem_type_id, f32);
    CHECK_EQ(v->bit_width, 64u);
    CHECK_U64(v->elements[1], 0x80000000ull);

    CHECK_EQ(rec1(&st, 1u, vec3h), NVMTL_AIR_DECODE_OK);
    const uint64_t d5[3] = { 0x3c00ull, 0x8000ull, 0x7e00ull };
    CHECK_EQ(rec(&st, 22u, d5, 3u, NVMTL_AIR_CONSTANTS_PAYLOAD_NONE, NULL),
             NVMTL_AIR_DECODE_OK);
    v = &st.values[st.const_count - 1u];
    CHECK_EQ(v->elem_type_id, half);
    CHECK_EQ(v->elem_count, 3u);
    CHECK_EQ(v->bit_width, 48u);
    for (uint32_t i = 0; i < 3u; i++) CHECK_U64(v->elements[i], d5[i]);

    /* Negative DATA cases. */
    CHECK_EQ(rec1(&st, 1u, vec4f), NVMTL_AIR_DECODE_OK);
    const uint64_t shortd[3] = { 1u, 2u, 3u };
    expect_err(&st, 22u, shortd, 3u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY,
               NVMTL_AIR_DECODE_ERR_MALFORMED);
    const uint64_t longd[5] = { 1u, 2u, 3u, 4u, 5u };
    expect_err(&st, 22u, longd, 5u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY,
               NVMTL_AIR_DECODE_ERR_MALFORMED);
    const uint64_t widef[4] = { 0x100000000ull, 0u, 0u, 0u };
    expect_err(&st, 22u, widef, 4u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY,
               NVMTL_AIR_DECODE_ERR_MALFORMED);
    CHECK_EQ(rec1(&st, 1u, arr2i8), NVMTL_AIR_DECODE_OK);
    const uint64_t widei[2] = { 256u, 0u };
    expect_err(&st, 22u, widei, 2u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY,
               NVMTL_AIR_DECODE_ERR_MALFORMED);
    const uint64_t ok8[2] = { 255u, 0x80u };
    CHECK_EQ(rec(&st, 22u, ok8, 2u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY, NULL),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(rec1(&st, 1u, arr2p), NVMTL_AIR_DECODE_OK);
    const uint64_t ptrdata[2] = { 0u, 0u };
    expect_err(&st, 22u, ptrdata, 2u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY,
               NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    CHECK_EQ(rec1(&st, 1u, i32), NVMTL_AIR_DECODE_OK);
    expect_err(&st, 22u, shortd, 1u, NVMTL_AIR_CONSTANTS_PAYLOAD_NONE,
               NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    CHECK_EQ(rec1(&st, 1u, arr49), NVMTL_AIR_DECODE_OK);
    expect_err(&st, 22u, shortd, 1u, NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY,
               NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);
}

static void test_unsupported_and_budgets(void)
{
    type_builder_t tb;
    memset(&tb, 0, sizeof tb);
    const uint32_t i32 = tb_int(&tb, 32);
    const uint32_t f32 = tb_float(&tb, 32);
    nvmtl_air_constants_t st;
    state_init(&st, &tb, 0u, NULL);
    CHECK_EQ(rec1(&st, 1u, i32), NVMTL_AIR_DECODE_OK);

    const uint32_t known_unsupported[] = {
        3u, 5u, 8u, 9u, 10u, 11u, 12u, 13u, 14u, 15u, 16u, 17u,
        18u, 19u, 20u, 21u, 23u, 24u, 25u, 26u,
    };
    for (size_t k = 0; k < sizeof known_unsupported / sizeof known_unsupported[0];
         k++) {
        const uint64_t ops[3] = { 12u, 1u, 0u };
        nvmtl_air_decode_error_t err;
        memset(&err, 0, sizeof err);
        const uint32_t before = st.const_count;
        CHECK_EQ(rec(&st, known_unsupported[k], ops, 3u,
                     NVMTL_AIR_CONSTANTS_PAYLOAD_NONE, &err),
                 NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
        CHECK_EQ(err.status, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
        CHECK_EQ(err.block_id, NVMTL_AIR_CONSTANTS_BLOCK_ID);
        CHECK_EQ(err.record_code, known_unsupported[k]);
        CHECK_EQ(st.const_count, before);
    }
    const uint32_t unknown[] = { 0u, 27u, 28u, 63u, 1000u };
    for (size_t k = 0; k < sizeof unknown / sizeof unknown[0]; k++) {
        const uint64_t op = 0u;
        nvmtl_air_decode_error_t err;
        memset(&err, 0, sizeof err);
        CHECK_EQ(rec(&st, unknown[k], &op, 1u,
                     NVMTL_AIR_CONSTANTS_PAYLOAD_NONE, &err),
                 NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD);
        CHECK_EQ(err.block_id, NVMTL_AIR_CONSTANTS_BLOCK_ID);
        CHECK_EQ(err.record_code, unknown[k]);
    }
    /* Blob payload is rejected for every code. */
    const uint32_t blob_codes[] = { 1u, 2u, 4u, 6u, 7u, 11u, 22u, 99u };
    for (size_t k = 0; k < sizeof blob_codes / sizeof blob_codes[0]; k++) {
        const uint64_t op = i32;
        expect_err(&st, blob_codes[k], &op, 1u,
                   NVMTL_AIR_CONSTANTS_PAYLOAD_BLOB,
                   NVMTL_AIR_DECODE_ERR_MALFORMED);
    }

    /* Constant budget boundary: 384 accepted, then semantic limit. */
    state_init(&st, &tb, 0u, NULL);
    CHECK_EQ(rec1(&st, 1u, i32), NVMTL_AIR_DECODE_OK);
    for (uint32_t i = 0; i < NVMTL_AIR_CONSTANTS_MAX_CONSTANTS; i++)
        CHECK_EQ(rec1(&st, 4u, enc_signed((int64_t)i)), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(st.const_count, NVMTL_AIR_CONSTANTS_MAX_CONSTANTS);
    CHECK_EQ(st.records_seen, 1u + NVMTL_AIR_CONSTANTS_MAX_CONSTANTS);
    expect_err1(&st, 4u, enc_signed(1), NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);

    /* SETTYPE budget boundary: 32 accepted, then semantic limit. */
    state_init(&st, &tb, 0u, NULL);
    for (uint32_t i = 0; i < NVMTL_AIR_CONSTANTS_MAX_SETTYPES; i++)
        CHECK_EQ(rec1(&st, 1u, i32), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(st.settype_count, NVMTL_AIR_CONSTANTS_MAX_SETTYPES);
    expect_err1(&st, 1u, i32, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);

    /* Record budget boundary: 400 accepted, 401st rejected. */
    state_init(&st, &tb, 0u, NULL);
    CHECK_EQ(rec1(&st, 1u, i32), NVMTL_AIR_DECODE_OK);
    for (uint32_t i = 0; i < NVMTL_AIR_CONSTANTS_MAX_CONSTANTS; i++)
        CHECK_EQ(rec1(&st, 4u, enc_signed(0)), NVMTL_AIR_DECODE_OK);
    const uint32_t remaining = NVMTL_AIR_CONSTANTS_MAX_RECORDS -
                               1u - NVMTL_AIR_CONSTANTS_MAX_CONSTANTS;
    for (uint32_t i = 0; i < remaining; i++)
        CHECK_EQ(rec1(&st, 1u, i32), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(st.records_seen, NVMTL_AIR_CONSTANTS_MAX_RECORDS);
    CHECK_EQ(st.settype_count, 1u + remaining);
    CHECK(st.settype_count < NVMTL_AIR_CONSTANTS_MAX_SETTYPES);
    expect_err1(&st, 1u, i32, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);

    /* Value id overflow boundary at UINT32_MAX. */
    state_init(&st, &tb, UINT32_MAX, NULL);
    CHECK_EQ(rec1(&st, 1u, i32), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(rec1(&st, 4u, enc_signed(1)), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(st.values[0].value_id, UINT32_MAX);
    expect_err1(&st, 4u, enc_signed(1), NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);

    /* Consecutive SETTYPE is accepted and replaces the current type. */
    state_init(&st, &tb, 0u, NULL);
    CHECK_EQ(rec1(&st, 1u, i32), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(rec1(&st, 1u, f32), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(rec1(&st, 6u, 0u), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(st.values[0].type_id, f32);
    CHECK_EQ(st.values[0].bit_width, 32u);
}

int main(void)
{
    test_init_and_args();
    test_integer_widths();
    test_float_bits();
    test_zero_values();
    test_aggregate();
    test_data();
    test_unsupported_and_budgets();
    if (g_failures) {
        fprintf(stderr, "test_air_constants: %d failure(s) in %d checks\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_air_constants: OK (%d checks; strictly CPU-only, "
           "synthetic record-level cases)\n", g_checks);
    return 0;
}
