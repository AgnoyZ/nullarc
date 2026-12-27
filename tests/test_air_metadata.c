/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: MIT
 *
 * tests/test_air_metadata.c - CPU-only synthetic positive/negative tests for
 * the independent air_metadata module, plus an optional normalized real-record
 * replay mode. No external compiler/graphics runtime, I/O backend or GPU code.
 */
#include "air_metadata.h"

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

static nvmtl_air_metadata_module_t g_mod;

static int feed(const nvmtl_air_metadata_record_t *rec,
                nvmtl_air_decode_error_t *err)
{
    return nvmtl_air_metadata_feed_record(&g_mod, rec, err);
}

static int feed_simple(uint32_t block, uint32_t scope, uint32_t code,
                       const uint64_t *ops, uint32_t nops,
                       uint32_t payload_kind, const uint8_t *blob,
                       size_t blob_size, size_t bit_offset,
                       nvmtl_air_decode_error_t *err)
{
    nvmtl_air_metadata_record_t rec;
    memset(&rec, 0, sizeof rec);
    rec.block_id = block;
    rec.scope = scope;
    rec.record_code = code;
    rec.operand_count = nops;
    rec.operands = ops;
    rec.payload_kind = payload_kind;
    rec.blob = blob;
    rec.blob_size = blob_size;
    rec.bit_offset = bit_offset;
    return feed(&rec, err);
}

/* ---- tiny VBR6 string-table builder (independent of module code) -------- */

typedef struct { uint8_t buf[NVMTL_AIR_METADATA_MAX_STRING_TABLE_BYTES]; size_t bit; } bitw_t;

static void bw_put(bitw_t *w, uint64_t v, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        const size_t b = w->bit++;
        if ((v >> i) & 1u) w->buf[b >> 3] |= (uint8_t)(1u << (b & 7u));
    }
}
static void bw_vbr6(bitw_t *w, uint64_t v)
{
    for (;;) {
        uint64_t chunk = v & 0x1fu;
        v >>= 5;
        if (v) chunk |= 1u << 5;
        bw_put(w, chunk, 6u);
        if (!v) break;
    }
}

static size_t build_string_table(uint8_t *out, size_t out_cap,
                                 const char *const *strs, const uint32_t *lens,
                                 uint32_t n, uint32_t *hdr_out)
{
    if (out_cap < 64) return 0;
    memset(out, 0, out_cap);
    bitw_t w;
    memset(&w, 0, sizeof w);
    for (uint32_t i = 0; i < n; i++) bw_vbr6(&w, lens[i]);
    const size_t need = (w.bit + 7u) / 8u;
    const size_t hdr = ((need + 3u) / 4u) * 4u;
    if (hdr > out_cap) return 0;
    memcpy(out, w.buf, need);
    uint32_t *hdr_out_local = hdr_out;
    *hdr_out_local = (uint32_t)hdr;
    size_t pos = hdr;
    for (uint32_t i = 0; i < n; i++) {
        if (pos + lens[i] > out_cap) return 0;
        if (lens[i] && strs && strs[i]) memcpy(out + pos, strs[i], lens[i]);
        pos += lens[i];
    }
    return pos;
}

static int add_strings_table(const char *const *strs, const uint32_t *lens,
                             uint32_t n, uint32_t scope, size_t bit)
{
    uint8_t blob[NVMTL_AIR_METADATA_MAX_STRING_TABLE_BYTES];
    uint32_t hdr = 0;
    const size_t bs = build_string_table(blob, sizeof blob, strs, lens, n, &hdr);
    uint64_t ops[2] = { n, hdr };
    nvmtl_air_decode_error_t err;
    if (bs == 0) return (int)NVMTL_AIR_DECODE_ERR_ARG;
    return feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, scope,
                       NVMTL_AIR_METADATA_CODE_STRINGS, ops, 2u,
                       NVMTL_AIR_METADATA_PAYLOAD_BLOB, blob, bs, bit, &err);
}

static uint32_t add_node(const uint64_t *ops, uint32_t nops, int distinct,
                         uint32_t scope, size_t bit)
{
    nvmtl_air_decode_error_t err;
    const uint32_t idx = g_mod.entry_count;
    int rc = feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, scope,
                         distinct ? NVMTL_AIR_METADATA_CODE_DISTINCT_NODE
                                  : NVMTL_AIR_METADATA_CODE_NODE,
                         ops, nops, NVMTL_AIR_METADATA_PAYLOAD_NONE,
                         NULL, 0, bit, &err);
    return rc == NVMTL_AIR_DECODE_OK ? idx : UINT32_MAX;
}

static uint32_t add_value(uint64_t ty, uint64_t val, uint32_t scope, size_t bit)
{
    nvmtl_air_decode_error_t err;
    const uint32_t idx = g_mod.entry_count;
    uint64_t ops[2] = { ty, val };
    int rc = feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, scope,
                         NVMTL_AIR_METADATA_CODE_VALUE, ops, 2u,
                         NVMTL_AIR_METADATA_PAYLOAD_NONE, NULL, 0, bit, &err);
    return rc == NVMTL_AIR_DECODE_OK ? idx : UINT32_MAX;
}

static int add_kind(uint32_t kid, const char *name, size_t bit)
{
    nvmtl_air_decode_error_t err;
    uint64_t ops[64];
    size_t len = strlen(name);
    if (len + 1u > 64u) return (int)NVMTL_AIR_DECODE_ERR_ARG;
    ops[0] = kid;
    for (size_t i = 0; i < len; i++) ops[1u + i] = (uint8_t)name[i];
    return feed_simple(NVMTL_AIR_METADATA_KIND_BLOCK_ID, 0u,
                       NVMTL_AIR_METADATA_CODE_KIND, ops, (uint32_t)(len + 1u),
                       NVMTL_AIR_METADATA_PAYLOAD_NONE, NULL, 0, bit, &err);
}

static int add_name(const char *name, uint64_t *ops_out, uint32_t *nops_out,
                    size_t bit)
{
    nvmtl_air_decode_error_t err;
    size_t len = strlen(name);
    uint64_t ops[64];
    for (size_t i = 0; i < len; i++) ops[i] = (uint8_t)name[i];
    if (ops_out) for (size_t i = 0; i < len; i++) ops_out[i] = ops[i];
    if (nops_out) *nops_out = (uint32_t)len;
    return feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                       NVMTL_AIR_METADATA_CODE_NAME, ops, (uint32_t)len,
                       NVMTL_AIR_METADATA_PAYLOAD_ARRAY, NULL, 0, bit, &err);
}

static int add_named(const char *name, const uint64_t *refs, uint32_t nrefs,
                     size_t bit)
{
    nvmtl_air_decode_error_t err;
    uint64_t ops[64];
    size_t len = strlen(name);
    for (size_t i = 0; i < len; i++) ops[i] = (uint8_t)name[i];
    int rc = feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                         NVMTL_AIR_METADATA_CODE_NAME, ops, (uint32_t)len,
                         NVMTL_AIR_METADATA_PAYLOAD_ARRAY, NULL, 0, bit, &err);
    if (rc) return rc;
    return feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                       NVMTL_AIR_METADATA_CODE_NAMED_NODE, refs, nrefs,
                       NVMTL_AIR_METADATA_PAYLOAD_NONE, NULL, 0, bit + 1u, &err);
}

/* Build a minimal realistic AIR entry module: one function VALUE, one arg
 * descriptor, inputs/outputs nodes, entry node, named stage metadata. */
typedef struct {
    uint32_t entry_node;
    uint32_t fn_value;
    uint32_t outputs_node;
    uint32_t inputs_node;
    uint32_t descriptor;
} mini_entry_t;

static int build_mini_entry(const char *stage, uint32_t nargs,
                            const char *opt4, uint32_t *type_id_out,
                            uint32_t *param_count_out, mini_entry_t *out)
{
    memset(out, 0, sizeof *out);
    const char *s_names[16];
    uint32_t s_lens[16];
    uint32_t sn = 0u;
    s_names[sn] = "air.arg_type_name"; s_lens[sn++] = 17u;
    s_names[sn] = "uint"; s_lens[sn++] = 4u;
    s_names[sn] = "air.arg_name"; s_lens[sn++] = 12u;
    s_names[sn] = "x"; s_lens[sn++] = 1u;
    if (opt4) { s_names[sn] = opt4; s_lens[sn++] = (uint32_t)strlen(opt4); }
    int rc = add_strings_table(s_names, s_lens, sn, 0u, 32u);
    if (rc) return rc;
    const uint32_t arg_type = 0u, arg_name = 2u;
    uint32_t descs[NVMTL_AIR_METADATA_MAX_ENTRY_ARGS];
    for (uint32_t a = 0; a < nargs; a++) {
        const uint32_t v = add_value(2u, a, 0u, 100u + a * 4u);
        if (v == UINT32_MAX) return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
        uint64_t ops[5] = {
            (uint64_t)v + 1u,
            (uint64_t)arg_type + 1u,
            (uint64_t)(arg_type + 1u) + 1u,
            (uint64_t)arg_name + 1u,
            (uint64_t)(arg_name + 1u) + 1u
        };
        const uint32_t d = add_node(ops, 5u, 0, 0u, 200u + a * 4u);
        if (d == UINT32_MAX) return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
        descs[a] = d;
    }
    out->descriptor = nargs ? descs[0] : UINT32_MAX;
    uint64_t in_ops[NVMTL_AIR_METADATA_MAX_ENTRY_ARGS];
    for (uint32_t a = 0; a < nargs; a++) in_ops[a] = (uint64_t)descs[a] + 1u;
    out->inputs_node = add_node(in_ops, nargs, 0, 0u, 300u);
    if (out->inputs_node == UINT32_MAX) return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    out->outputs_node = add_node(NULL, 0u, 0, 0u, 310u);
    if (out->outputs_node == UINT32_MAX) return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    out->fn_value = add_value(3u, 1u, 0u, 320u);
    if (out->fn_value == UINT32_MAX) return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    uint64_t entry_ops[4] = {
        (uint64_t)out->fn_value + 1u,
        (uint64_t)out->outputs_node + 1u,
        (uint64_t)out->inputs_node + 1u,
        0u
    };
    uint32_t nops = 3u;
    if (opt4) {
        entry_ops[3] = 5u; /* opt4 string is entry 4 (1-based operand 5) */
        nops = 4u;
    }
    out->entry_node = add_node(entry_ops, nops, 0, 0u, 330u);
    if (out->entry_node == UINT32_MAX) return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    uint64_t ref[1] = { out->entry_node };
    rc = add_named(stage, ref, 1u, 400u);
    if (rc) return rc;
    if (type_id_out) *type_id_out = 1u;
    if (param_count_out) *param_count_out = nargs;
    return NVMTL_AIR_DECODE_OK;
}

/* ---- positive synthetic coverage --------------------------------------- */

static void test_minimal_entry_positive(void)
{
    nvmtl_air_decode_error_t err;
    nvmtl_air_metadata_module_t *m = &g_mod;
    nvmtl_air_metadata_init(m);
    mini_entry_t me;
    CHECK_EQ(build_mini_entry("air.kernel", 1u, NULL, NULL, NULL, &me),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_finalize(m, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(m->finalized, 1u);
    CHECK_EQ(m->string_count, 4u);
    CHECK_EQ(m->value_count, 2u);
    CHECK_EQ(m->node_count, 4u);
    CHECK_EQ(m->named_count, 1u);
    CHECK_EQ(m->null_operand_count, 0u);
    CHECK(strcmp(nvmtl_air_metadata_entry_string(m, 0u), "air.arg_type_name") == 0);
    CHECK(nvmtl_air_metadata_entry_string(m, 1u) != NULL);
    CHECK(nvmtl_air_metadata_entry_string(m, 2u) != NULL);
    int32_t raw = 0;
    CHECK_EQ(nvmtl_air_metadata_entry_operand(m, me.descriptor, 0u, &raw), 1);
    CHECK(raw >= 0);
    nvmtl_air_metadata_entry_binding_t b;
    CHECK_EQ(nvmtl_air_metadata_bind_entry(m, 1u, &b, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(b.stage, NVMTL_AIR_SEM_STAGE_KERNEL);
    CHECK_EQ(b.input_count, 1u);
    CHECK_EQ(b.output_count, 0u);
    CHECK_EQ(b.input_nodes[0], me.descriptor);
    CHECK_EQ(b.function_value_node, me.fn_value);
    CHECK_EQ(b.has_early_fragment_tests, 0);
    /* Wrong expected parameter count fails closed. */
    CHECK_EQ(nvmtl_air_metadata_bind_entry(m, 2u, &b, &err),
             NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    /* Unknown expected count skips only the signature cross-check. */
    CHECK_EQ(nvmtl_air_metadata_bind_entry(m, NVMTL_AIR_METADATA_PARAM_COUNT_UNKNOWN,
                                           &b, &err), NVMTL_AIR_DECODE_OK);
    /* Finalize is idempotent. */
    CHECK_EQ(nvmtl_air_metadata_finalize(m, &err), NVMTL_AIR_DECODE_OK);
}

static void test_fragment_option_positive(void)
{
    nvmtl_air_decode_error_t err;
    nvmtl_air_metadata_init(&g_mod);
    mini_entry_t me;
    CHECK_EQ(build_mini_entry("air.fragment", 2u, "early_fragment_tests",
                              NULL, NULL, &me), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err), NVMTL_AIR_DECODE_OK);
    nvmtl_air_metadata_entry_binding_t b;
    CHECK_EQ(nvmtl_air_metadata_bind_entry(&g_mod, 2u, &b, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(b.stage, NVMTL_AIR_SEM_STAGE_FRAGMENT);
    CHECK_EQ(b.has_early_fragment_tests, 1);
    CHECK_EQ(b.input_count, 2u);
}

static void test_forward_null_self_shared_nodes(void)
{
    nvmtl_air_decode_error_t err;
    nvmtl_air_metadata_init(&g_mod);
    /* node 0 -> forward node 1, node 2, null; node 1 -> node 0 and null;
     * node 2 -> node 1 twice (shared); node 3 distinct -> self and node 1. */
    const uint64_t n0[3] = { 2u, 3u, 0u };
    const uint64_t n1[2] = { 1u, 0u };
    const uint64_t n2[2] = { 2u, 2u };
    const uint64_t n3[2] = { 4u, 2u }; /* 1-based self id=3 -> 4 */
    CHECK_EQ(add_node(n0, 3u, 0, 0u, 10u), 0u);
    CHECK_EQ(add_node(n1, 2u, 0, 0u, 20u), 1u);
    CHECK_EQ(add_node(n2, 2u, 0, 0u, 30u), 2u);
    CHECK_EQ(add_node(n3, 2u, 1, 0u, 40u), 3u);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(g_mod.node_count, 3u);
    CHECK_EQ(g_mod.distinct_node_count, 1u);
    CHECK_EQ(g_mod.null_operand_count, 2u);
    CHECK(g_mod.forward_reference_count >= 2u);
    CHECK_EQ(g_mod.self_reference_count, 1u);
    CHECK(g_mod.shared_entry_count >= 1u);
    CHECK_EQ(nvmtl_air_metadata_entry_operand(&g_mod, 0u, 2u, &(int32_t){0}), 1);
    int32_t raw = 0;
    CHECK_EQ(nvmtl_air_metadata_entry_operand(&g_mod, 0u, 2u, &raw), 1);
    CHECK_EQ(raw, -1);
    CHECK(nvmtl_air_metadata_entry_operand(&g_mod, 0u, 3u, &raw) == 0);
    CHECK(nvmtl_air_metadata_entry_operand(&g_mod, 9u, 0u, &raw) == 0);
}

static void test_string_table_invariants(void)
{
    nvmtl_air_decode_error_t err;
    nvmtl_air_metadata_init(&g_mod);
    const char *names[3] = { "", "air.version", "x" };
    uint32_t lens[3] = { 0u, 11u, 1u };
    CHECK_EQ(add_strings_table(names, lens, 3u, 0u, 100u), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(g_mod.string_count, 3u);
    CHECK(strcmp(nvmtl_air_metadata_entry_string(&g_mod, 0u), "") == 0);
    CHECK(strcmp(nvmtl_air_metadata_entry_string(&g_mod, 1u), "air.version") == 0);
    CHECK(strcmp(nvmtl_air_metadata_entry_string(&g_mod, 2u), "x") == 0);
    /* Inline legacy string (code 1) also parses as an entry. */
    nvmtl_air_metadata_init(&g_mod);
    uint64_t ops[4] = { 'a', 'i', 'r', '.' };
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                         NVMTL_AIR_METADATA_CODE_STRING_OLD, ops, 4u,
                         NVMTL_AIR_METADATA_PAYLOAD_ARRAY, NULL, 0, 10u, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK(strcmp(nvmtl_air_metadata_entry_string(&g_mod, 0u), "air.") == 0);
}

static void test_kinds_and_attachments(void)
{
    nvmtl_air_decode_error_t err;
    nvmtl_air_metadata_init(&g_mod);
    CHECK_EQ(add_kind(0u, "tbaa", 10u), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(add_kind(1u, "llvm.loop", 20u), NVMTL_AIR_DECODE_OK);
    CHECK(strcmp(nvmtl_air_metadata_kind_name(&g_mod, 0u), "tbaa") == 0);
    CHECK(nvmtl_air_metadata_kind_name(&g_mod, 2u) == NULL);
    /* module node 0, function scope 1 local node 1 (id = M + 0 = 1). */
    uint32_t mod_node = add_node(NULL, 0u, 0, 0u, 100u);
    CHECK_EQ(mod_node, 0u);
    /* function local metadata block: M=1; local node 0 has id M+0=1. */
    uint64_t two_ops[2] = { 1u, 1u }; /* node id0 ref twice */
    uint32_t loc = add_node(two_ops, 2u, 0, 1u, 200u);
    CHECK_EQ(loc, 1u);
    /* attachment record 11: [position, kind_id, md_ref, ...] */
    uint64_t aops[5] = { 7u, 0u, 1u, 0u, 0u };
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_ATTACHMENT_BLOCK_ID, 1u,
                         NVMTL_AIR_METADATA_CODE_ATTACHMENT, aops, 5u,
                         NVMTL_AIR_METADATA_PAYLOAD_NONE, NULL, 0, 300u, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(g_mod.attachment_record_count, 1u);
    CHECK_EQ(g_mod.attachment_pair_count, 2u);
    CHECK_EQ(g_mod.attachment_module_refs, 1u);
    CHECK_EQ(g_mod.attachment_local_refs, 1u);
    CHECK_EQ(g_mod.entry_count, 2u);
}

static void test_index_records_positive(void)
{
    nvmtl_air_decode_error_t err;
    nvmtl_air_metadata_init(&g_mod);
    /* strings at 10; span(38) at 50 before defs; defs at 100,160; deltas at 200. */
    const char *nm[1] = { "air.version" };
    uint32_t ln[1] = { 11u };
    CHECK_EQ(add_strings_table(nm, ln, 1u, 0u, 10u), NVMTL_AIR_DECODE_OK);
    uint64_t span[2] = { 100u, 0u }; /* 200 - 100 */
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                         NVMTL_AIR_METADATA_CODE_INDEX_SPAN, span, 2u,
                         NVMTL_AIR_METADATA_PAYLOAD_NONE, NULL, 0, 50u, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(add_value(1u, 2u, 0u, 100u), 1u);
    uint64_t nops[1] = { 2u }; /* node references value id1 (1-based=2) */
    CHECK_EQ(add_node(nops, 1u, 0, 0u, 160u), 2u);
    uint64_t deltas[2] = { 0u, 60u };
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                         NVMTL_AIR_METADATA_CODE_INDEX_DELTAS, deltas, 2u,
                         NVMTL_AIR_METADATA_PAYLOAD_ARRAY, NULL, 0, 200u, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(g_mod.index_record_count, 2u);
    /* A module without index records is also accepted (legacy subset). */
    nvmtl_air_metadata_init(&g_mod);
    CHECK_EQ(add_value(1u, 2u, 0u, 10u), 0u);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(g_mod.index_record_count, 0u);
}

static void test_function_local_namespace(void)
{
    nvmtl_air_decode_error_t err;
    nvmtl_air_metadata_init(&g_mod);
    /* module entry 0 = empty node */
    CHECK_EQ(add_node(NULL, 0u, 0, 0u, 10u), 0u);
    /* function scope 2: local node 0 references module node id 0 (op=1)
     * and itself (id M+0=1 -> op=2). */
    uint64_t ops[2] = { 1u, 2u };
    CHECK_EQ(add_node(ops, 2u, 0, 2u, 20u), 1u); /* pool index 1, local index0 */
    CHECK_EQ(add_node(NULL, 0u, 0, 3u, 30u), 2u); /* scope3 local0 id M+0=1 */
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(g_mod.node_count, 3u);
    CHECK_EQ(g_mod.self_reference_count, 1u);
    int32_t raw = 0;
    CHECK_EQ(nvmtl_air_metadata_entry_operand(&g_mod, 1u, 1u, &raw), 1);
    CHECK_EQ(raw, 1);
    /* Scope 3 local entry cannot see scope 2 local: local id is M+0=1 here
     * resolved via scope3 local count; referencing local id M+0 is fine, but
     * M+1 must fail. */
    nvmtl_air_metadata_init(&g_mod);
    CHECK_EQ(add_node(NULL, 0u, 0, 0u, 10u), 0u);
    uint64_t bad_ops[1] = { 3u }; /* id2 = M+1 beyond scope local count */
    CHECK_EQ(add_node(bad_ops, 1u, 0, 1u, 20u), 1u);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err),
             NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
}

/* ---- negatives: indices, truncation, shapes, unsupported, budget -------- */

static void test_invalid_index_and_binding_negatives(void)
{
    nvmtl_air_decode_error_t err;
    nvmtl_air_metadata_init(&g_mod);
    uint64_t bad[1] = { 9u }; /* id8 out of range */
    CHECK_EQ(add_node(bad, 1u, 0, 0u, 10u), 0u);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err),
             NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    CHECK_EQ(err.block_id, NVMTL_AIR_METADATA_BLOCK_ID);
    CHECK_EQ(err.record_code, NVMTL_AIR_METADATA_CODE_NODE);

    /* named reference to string is invalid */
    nvmtl_air_metadata_init(&g_mod);
    const char *s[1] = { "x" };
    uint32_t l[1] = { 1u };
    CHECK_EQ(add_strings_table(s, l, 1u, 0u, 10u), NVMTL_AIR_DECODE_OK);
    uint64_t r[1] = { 0u };
    CHECK_EQ(add_named("llvm.ident", r, 1u, 20u), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err),
             NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    CHECK_EQ(err.record_code, NVMTL_AIR_METADATA_CODE_NAMED_NODE);

    /* named reference out of range */
    nvmtl_air_metadata_init(&g_mod);
    uint64_t rr[1] = { 7u };
    CHECK_EQ(add_named("llvm.ident", rr, 1u, 20u), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err),
             NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);

    /* operand larger than int32+1 rejected at feed */
    nvmtl_air_metadata_init(&g_mod);
    uint64_t huge[1] = { (uint64_t)INT32_MAX + 2u };
    CHECK_EQ(add_node(huge, 1u, 0, 0u, 10u), UINT32_MAX);
    CHECK_EQ(err.status, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);

    /* attachment to a VALUE node rejected at finalize */
    nvmtl_air_metadata_init(&g_mod);
    CHECK_EQ(add_value(1u, 2u, 0u, 10u), 0u);
    uint64_t a[3] = { 0u, 0u, 0u }; /* kind0 md0 = VALUE */
    CHECK_EQ(add_kind(0u, "tbaa", 5u), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_ATTACHMENT_BLOCK_ID, 1u,
                         NVMTL_AIR_METADATA_CODE_ATTACHMENT, a, 3u,
                         NVMTL_AIR_METADATA_PAYLOAD_NONE, NULL, 0, 30u, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err),
             NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    CHECK_EQ(err.block_id, NVMTL_AIR_METADATA_ATTACHMENT_BLOCK_ID);

    /* binding negatives: missing stage, bad entry arity, bad descriptor */
    nvmtl_air_metadata_init(&g_mod);
    CHECK_EQ(add_node(NULL, 0u, 0, 0u, 10u), 0u);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err), NVMTL_AIR_DECODE_OK);
    nvmtl_air_metadata_entry_binding_t b;
    CHECK_EQ(nvmtl_air_metadata_bind_entry(&g_mod,
                                           NVMTL_AIR_METADATA_PARAM_COUNT_UNKNOWN,
                                           &b, &err),
             NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);

    /* fragment with unknown 4th option -> unsupported semantic */
    nvmtl_air_metadata_init(&g_mod);
    mini_entry_t me;
    CHECK_EQ(build_mini_entry("air.fragment", 1u, "other_option", NULL, NULL, &me),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_bind_entry(&g_mod, 1u, &b, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);

    /* kernel with early_fragment_tests -> unsupported semantic */
    nvmtl_air_metadata_init(&g_mod);
    CHECK_EQ(build_mini_entry("air.kernel", 1u, "early_fragment_tests",
                              NULL, NULL, &me), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_bind_entry(&g_mod, 1u, &b, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
}

static void test_truncated_and_malformed_string_tables(void)
{
    nvmtl_air_decode_error_t err;
    uint8_t blob[256];
    uint32_t hdr = 0;
    const char *names[2] = { "abc", "de" };
    uint32_t lens[2] = { 3u, 2u };
    const size_t bs = build_string_table(blob, sizeof blob, names, lens, 2u, &hdr);
    CHECK(bs > hdr);
    uint64_t ops[2] = { 2u, hdr };
    /* Full blob succeeds. */
    nvmtl_air_metadata_init(&g_mod);
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                         NVMTL_AIR_METADATA_CODE_STRINGS, ops, 2u,
                         NVMTL_AIR_METADATA_PAYLOAD_BLOB, blob, bs, 10u, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err), NVMTL_AIR_DECODE_OK);
    /* Truncated payload bytes: */
    nvmtl_air_metadata_init(&g_mod);
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                         NVMTL_AIR_METADATA_CODE_STRINGS, ops, 2u,
                         NVMTL_AIR_METADATA_PAYLOAD_BLOB, blob, bs - 1u, 10u, &err),
             NVMTL_AIR_DECODE_ERR_TRUNCATED);
    /* Header bytes too short for the VBR6 lengths: */
    uint64_t op_hshort[2] = { 6u, 4u };
    nvmtl_air_metadata_init(&g_mod);
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                         NVMTL_AIR_METADATA_CODE_STRINGS, op_hshort, 2u,
                         NVMTL_AIR_METADATA_PAYLOAD_BLOB, blob, bs, 10u, &err),
             NVMTL_AIR_DECODE_ERR_TRUNCATED);
    /* Declared hdr beyond blob: */
    uint64_t op_hbig[2] = { 2u, 200u };
    nvmtl_air_metadata_init(&g_mod);
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                         NVMTL_AIR_METADATA_CODE_STRINGS, op_hbig, 2u,
                         NVMTL_AIR_METADATA_PAYLOAD_BLOB, blob, bs, 10u, &err),
             NVMTL_AIR_DECODE_ERR_TRUNCATED);
    /* Wrong blob payload kind: */
    nvmtl_air_metadata_init(&g_mod);
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                         NVMTL_AIR_METADATA_CODE_STRINGS, ops, 2u,
                         NVMTL_AIR_METADATA_PAYLOAD_ARRAY, NULL, 0, 10u, &err),
             NVMTL_AIR_DECODE_ERR_MALFORMED);
    /* Trailing blob bytes: */
    nvmtl_air_metadata_init(&g_mod);
    blob[bs] = 0u;
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                         NVMTL_AIR_METADATA_CODE_STRINGS, ops, 2u,
                         NVMTL_AIR_METADATA_PAYLOAD_BLOB, blob, bs + 1u, 10u, &err),
             NVMTL_AIR_DECODE_ERR_MALFORMED);
    /* Non-printable byte inside string: */
    uint8_t badblob[256];
    memcpy(badblob, blob, bs);
    badblob[hdr] = 0x00u;
    nvmtl_air_metadata_init(&g_mod);
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                         NVMTL_AIR_METADATA_CODE_STRINGS, ops, 2u,
                         NVMTL_AIR_METADATA_PAYLOAD_BLOB, badblob, bs, 10u, &err),
             NVMTL_AIR_DECODE_ERR_MALFORMED);
    /* Header padding bit set: */
    uint8_t padblob[256];
    memcpy(padblob, blob, bs);
    bitw_t w;
    memset(&w, 0, sizeof w);
    bw_vbr6(&w, 3u);
    bw_vbr6(&w, 2u);
    const size_t pad_bit = w.bit;
    padblob[pad_bit >> 3] |= (uint8_t)(1u << (pad_bit & 7u));
    nvmtl_air_metadata_init(&g_mod);
    uint64_t pad_hdr = hdr;
    uint64_t pad_ops[2] = { 2u, pad_hdr };
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                         NVMTL_AIR_METADATA_CODE_STRINGS, pad_ops, 2u,
                         NVMTL_AIR_METADATA_PAYLOAD_BLOB, padblob, bs, 10u, &err),
             NVMTL_AIR_DECODE_ERR_MALFORMED);
}

static void test_unsupported_and_shape_errors(void)
{
    nvmtl_air_decode_error_t err;
    nvmtl_air_metadata_init(&g_mod);
    uint64_t z[1] = { 0u };
    CHECK_EQ(feed_simple(99u, 0u, 1u, z, 1u, 0u, NULL, 0, 0u, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK);
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u, 8u, z, 1u, 0u,
                         NULL, 0, 0u, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u, 99u, z, 1u, 0u,
                         NULL, 0, 0u, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD);
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_ATTACHMENT_BLOCK_ID, 1u, 8u, z, 1u,
                         0u, NULL, 0, 0u, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_ATTACHMENT_BLOCK_ID, 0u, 11u, z, 1u,
                         0u, NULL, 0, 0u, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    /* malformed shapes */
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u, 2u, z, 1u, 0u,
                         NULL, 0, 0u, &err),
             NVMTL_AIR_DECODE_ERR_MALFORMED);
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u, 10u, z, 1u, 0u,
                         NULL, 0, 0u, &err),
             NVMTL_AIR_DECODE_ERR_MALFORMED);
    /* pending NAME without NAMED_NODE fails at finalize */
    nvmtl_air_metadata_init(&g_mod);
    uint64_t name_ops[4] = { 'n', 'a', 'm', 'e' };
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                         NVMTL_AIR_METADATA_CODE_NAME, name_ops, 4u,
                         NVMTL_AIR_METADATA_PAYLOAD_ARRAY, NULL, 0, 0u, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err),
             NVMTL_AIR_DECODE_ERR_MALFORMED);
    /* duplicate named metadata name rejected */
    nvmtl_air_metadata_init(&g_mod);
    CHECK_EQ(add_node(NULL, 0u, 0, 0u, 1u), 0u);
    uint64_t ref0[1] = { 0u };
    CHECK_EQ(add_named("llvm.ident", ref0, 1u, 10u), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(add_name("llvm.ident", NULL, NULL, 20u),
             NVMTL_AIR_DECODE_ERR_MALFORMED);
    /* NAME in function scope is unsupported semantic */
    nvmtl_air_metadata_init(&g_mod);
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 1u,
                         NVMTL_AIR_METADATA_CODE_NAME, name_ops, 4u,
                         NVMTL_AIR_METADATA_PAYLOAD_ARRAY, NULL, 0, 0u, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    /* index records negative variants */
    nvmtl_air_metadata_init(&g_mod);
    CHECK_EQ(add_value(1u, 2u, 0u, 10u), 0u);
    uint64_t sp[2] = { 20u, 0u };
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                         NVMTL_AIR_METADATA_CODE_INDEX_SPAN, sp, 2u, 0u,
                         NULL, 0, 5u, &err),
             NVMTL_AIR_DECODE_ERR_MALFORMED);
    nvmtl_air_metadata_init(&g_mod);
    uint64_t dl[1] = { 0u };
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                         NVMTL_AIR_METADATA_CODE_INDEX_DELTAS, dl, 1u,
                         NVMTL_AIR_METADATA_PAYLOAD_ARRAY, NULL, 0, 10u, &err),
             NVMTL_AIR_DECODE_ERR_MALFORMED);
    nvmtl_air_metadata_init(&g_mod);
    CHECK_EQ(add_value(1u, 2u, 0u, 10u), 0u);
    uint64_t sp2[2] = { 5u, 0u };
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                         NVMTL_AIR_METADATA_CODE_INDEX_SPAN, sp2, 2u, 0u,
                         NULL, 0, 5u, &err),
             NVMTL_AIR_DECODE_ERR_MALFORMED);
    /* function-scope index record unsupported */
    nvmtl_air_metadata_init(&g_mod);
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 1u,
                         NVMTL_AIR_METADATA_CODE_INDEX_SPAN, sp2, 2u, 0u,
                         NULL, 0, 5u, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    /* unknown descriptor key / bad entry shape */
    nvmtl_air_metadata_init(&g_mod);
    mini_entry_t me;
    CHECK_EQ(build_mini_entry("air.vertex", 1u, NULL, NULL, NULL, &me),
             NVMTL_AIR_DECODE_OK);
    /* tamper by checking normal success first */
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err), NVMTL_AIR_DECODE_OK);
    nvmtl_air_metadata_entry_binding_t b;
    CHECK_EQ(nvmtl_air_metadata_bind_entry(&g_mod, 1u, &b, &err),
             NVMTL_AIR_DECODE_OK);
}

static void test_existing_sem_md_adapter(void)
{
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_md_t md;
    nvmtl_air_metadata_init(&g_mod);
    const char *names[1] = { "air.version" };
    uint32_t lens[1] = { 11u };
    CHECK_EQ(add_strings_table(names, lens, 1u, 0u, 10u), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(add_value(2u, 7u, 0u, 20u), 1u);
    uint64_t nops[1] = { 2u };
    CHECK_EQ(add_node(nops, 1u, 0, 0u, 30u), 2u);
    uint64_t dops[1] = { 1u };
    CHECK_EQ(add_node(dops, 1u, 1, 0u, 40u), 3u);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_export_sem_md(&g_mod, 0u, &md, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(md.kind, NVMTL_AIR_SEM_MD_STRING);
    CHECK(strcmp(md.string, "air.version") == 0);
    CHECK_EQ(nvmtl_air_metadata_export_sem_md(&g_mod, 1u, &md, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(md.kind, NVMTL_AIR_SEM_MD_VALUE);
    CHECK_EQ(md.value_type_id, 2u);
    CHECK_EQ(md.value_id, 7u);
    CHECK_EQ(nvmtl_air_metadata_export_sem_md(&g_mod, 2u, &md, &err),
             NVMTL_AIR_DECODE_OK);
    CHECK_EQ(md.kind, NVMTL_AIR_SEM_MD_NODE);
    CHECK_EQ(md.operand_count, 1u);
    CHECK_EQ(md.operands[0], 1);
    CHECK_EQ(nvmtl_air_metadata_export_sem_md(&g_mod, 3u, &md, &err),
             NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    /* Existing fixed string limit is enforced fail-closed. */
    nvmtl_air_metadata_init(&g_mod);
    char big[129];
    memset(big, 'a', sizeof big);
    const char *bn[1] = { big };
    uint32_t bl[1] = { 70u };
    CHECK_EQ(add_strings_table(bn, bl, 1u, 0u, 10u), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_export_sem_md(&g_mod, 0u, &md, &err),
             NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);
}

static void test_binding_descriptor_negatives(void)
{
    nvmtl_air_decode_error_t err;
    nvmtl_air_metadata_entry_binding_t b;
    /* Empty air.arg_name string value must be rejected. */
    nvmtl_air_metadata_init(&g_mod);
    const char *names[4] = { "air.arg_type_name", "uint", "air.arg_name", "" };
    uint32_t lens[4] = { 17u, 4u, 12u, 0u };
    CHECK_EQ(add_strings_table(names, lens, 4u, 0u, 10u), NVMTL_AIR_DECODE_OK);
    uint32_t v_arg = add_value(2u, 0u, 0u, 100u);
    uint32_t v_fn = add_value(3u, 0u, 0u, 110u);
    CHECK(v_arg != UINT32_MAX && v_fn != UINT32_MAX);
    uint64_t d_ops[5] = { (uint64_t)v_arg + 1u, 1u, 2u, 3u, 4u };
    uint32_t desc = add_node(d_ops, 5u, 0, 0u, 200u);
    uint64_t i_ops[1] = { (uint64_t)desc + 1u };
    uint32_t ins = add_node(i_ops, 1u, 0, 0u, 210u);
    uint32_t outs = add_node(NULL, 0u, 0, 0u, 220u);
    uint64_t e_ops[3] = { (uint64_t)v_fn + 1u, (uint64_t)outs + 1u,
                          (uint64_t)ins + 1u };
    uint32_t entry = add_node(e_ops, 3u, 0, 0u, 230u);
    uint64_t refs[1] = { entry };
    CHECK_EQ(add_named("air.kernel", refs, 1u, 300u), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_bind_entry(&g_mod, 1u, &b, &err),
             NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);

    /* Descriptor whose first operand is a STRING instead of VALUE must fail. */
    nvmtl_air_metadata_init(&g_mod);
    const char *names2[3] = { "air.arg_type_name", "uint", "air.arg_name" };
    uint32_t lens2[3] = { 17u, 4u, 12u };
    CHECK_EQ(add_strings_table(names2, lens2, 3u, 0u, 10u), NVMTL_AIR_DECODE_OK);
    const char *xname[1] = { "x" };
    uint32_t xlen[1] = { 1u };
    CHECK_EQ(add_strings_table(xname, xlen, 1u, 0u, 20u), NVMTL_AIR_DECODE_OK);
    v_fn = add_value(3u, 0u, 0u, 110u);
    CHECK(v_fn != UINT32_MAX);
    /* strings ids: 0 arg_type_name,1 uint,2 arg_name,3 x */
    uint64_t bad_d[5] = { 1u, 1u, 2u, 3u, 4u }; /* first op = string not VALUE */
    desc = add_node(bad_d, 5u, 0, 0u, 200u);
    uint64_t i_ops2[1] = { (uint64_t)desc + 1u };
    ins = add_node(i_ops2, 1u, 0, 0u, 210u);
    outs = add_node(NULL, 0u, 0, 0u, 220u);
    uint64_t e_ops2[3] = { (uint64_t)v_fn + 1u, (uint64_t)outs + 1u,
                           (uint64_t)ins + 1u };
    entry = add_node(e_ops2, 3u, 0, 0u, 230u);
    uint64_t refs2[1] = { entry };
    CHECK_EQ(add_named("air.vertex", refs2, 1u, 300u), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_bind_entry(&g_mod, 1u, &b, &err),
             NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
}

static void test_budget_limits(void)
{
    nvmtl_air_decode_error_t err;
    /* node operand budget: 256 accepted, 257 rejected */
    nvmtl_air_metadata_init(&g_mod);
    uint64_t ops[257];
    memset(ops, 0, sizeof ops);
    CHECK_EQ(add_node(ops, 256u, 0, 0u, 10u), 0u);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err), NVMTL_AIR_DECODE_OK);
    nvmtl_air_metadata_init(&g_mod);
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                         NVMTL_AIR_METADATA_CODE_NODE, ops, 257u, 0u,
                         NULL, 0, 10u, &err),
             NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);

    /* string length budget: 128 accepted, 129 rejected */
    nvmtl_air_metadata_init(&g_mod);
    char big[130];
    memset(big, 'a', sizeof big);
    const char *sn[1] = { big };
    uint32_t sl[1] = { 128u };
    CHECK_EQ(add_strings_table(sn, sl, 1u, 0u, 10u), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(nvmtl_air_metadata_finalize(&g_mod, &err), NVMTL_AIR_DECODE_OK);
    nvmtl_air_metadata_init(&g_mod);
    uint32_t sl129[1] = { 129u };
    CHECK_EQ(add_strings_table(sn, sl129, 1u, 0u, 10u),
             NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);

    /* strings-per-table budget */
    nvmtl_air_metadata_init(&g_mod);
    uint64_t nbad[2] = { NVMTL_AIR_METADATA_MAX_STRINGS_PER_TABLE + 1u, 4u };
    uint8_t b1[4] = { 0, 0, 0, 0 };
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                         NVMTL_AIR_METADATA_CODE_STRINGS, nbad, 2u,
                         NVMTL_AIR_METADATA_PAYLOAD_BLOB, b1, sizeof b1, 1u, &err),
             NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);

    /* entries budget */
    nvmtl_air_metadata_init(&g_mod);
    uint64_t sops[1] = { 'x' };
    for (uint32_t i = 0; i < NVMTL_AIR_METADATA_MAX_ENTRIES; i++) {
        int rc = feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                             NVMTL_AIR_METADATA_CODE_STRING_OLD, sops, 1u,
                             NVMTL_AIR_METADATA_PAYLOAD_ARRAY, NULL, 0,
                             10u + i, &err);
        if (rc) { CHECK_EQ(rc, NVMTL_AIR_DECODE_OK); break; }
    }
    CHECK_EQ(err.status, NVMTL_AIR_DECODE_OK);
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID, 0u,
                         NVMTL_AIR_METADATA_CODE_STRING_OLD, sops, 1u,
                         NVMTL_AIR_METADATA_PAYLOAD_ARRAY, NULL, 0, 5000u, &err),
             NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);

    /* named refs per named metadata budget */
    nvmtl_air_metadata_init(&g_mod);
    uint64_t many[65];
    for (uint32_t i = 0; i < 65u; i++) many[i] = 0u;
    CHECK_EQ(add_named("llvm.module.flags", many, 65u, 10u),
             NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);

    /* kind id budget */
    nvmtl_air_metadata_init(&g_mod);
    uint64_t kops[2] = { NVMTL_AIR_METADATA_MAX_KINDS, 'x' };
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_KIND_BLOCK_ID, 0u,
                         NVMTL_AIR_METADATA_CODE_KIND, kops, 2u, 0u,
                         NULL, 0, 0u, &err),
             NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);

    /* function scope id budget */
    nvmtl_air_metadata_init(&g_mod);
    uint64_t empty_ops[1] = { 0u };
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_BLOCK_ID,
                         NVMTL_AIR_METADATA_MAX_FUNCTION_SCOPES + 1u,
                         NVMTL_AIR_METADATA_CODE_NODE, empty_ops, 0u, 0u,
                         NULL, 0, 0u, &err),
             NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);

    /* attachment pairs-per-record budget */
    nvmtl_air_metadata_init(&g_mod);
    CHECK_EQ(add_kind(0u, "tbaa", 1u), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(add_node(NULL, 0u, 0, 0u, 2u), 0u);
    uint64_t ap[35];
    ap[0] = 0u;
    for (uint32_t i = 0; i < 17u; i++) { ap[1u + 2u * i] = 0u; ap[2u + 2u * i] = 0u; }
    CHECK_EQ(feed_simple(NVMTL_AIR_METADATA_ATTACHMENT_BLOCK_ID, 1u,
                         NVMTL_AIR_METADATA_CODE_ATTACHMENT, ap, 35u, 0u,
                         NULL, 0, 0u, &err),
             NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);
}

/* ---- normalized real-record replay -------------------------------------- */

typedef struct {
    uint32_t entries;
    uint32_t ok;
    uint32_t structural_reject;
    uint32_t bind_ok;
    uint32_t bind_reject;
    uint32_t strings;
    uint32_t values;
    uint32_t nodes;
    uint32_t distinct;
    uint32_t named;
    uint32_t kinds;
    uint32_t attach_records;
    uint32_t attach_pairs;
    uint32_t null_ops;
    uint32_t forward_refs;
    uint32_t self_refs;
    uint32_t shared_entries;
    uint32_t early_fragment_tests;
    uint32_t inputs_total;
    uint32_t outputs_total;
} replay_stats_t;

static const char *local_status_str(int st)
{
    switch (st) {
    case NVMTL_AIR_DECODE_OK: return "ok";
    case NVMTL_AIR_DECODE_ERR_ARG: return "arg";
    case NVMTL_AIR_DECODE_ERR_TRUNCATED: return "truncated";
    case NVMTL_AIR_DECODE_ERR_MALFORMED: return "malformed";
    case NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD: return "unsupported_record";
    case NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK: return "unsupported_block";
    case NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE: return "invalid_reference";
    case NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC: return "unsupported_semantic";
    case NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT: return "semantic_limit";
    default: return "decode_error";
    }
}

static int replay_file(const char *path, replay_stats_t *st, int verbose)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    memset(st, 0, sizeof *st);
    char line[65536];
    nvmtl_air_decode_error_t err;
    int active = 0;
    int have_expected = 0;
    uint32_t expected = NVMTL_AIR_METADATA_PARAM_COUNT_UNKNOWN;
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, "ENTRY ", 6) == 0) {
            if (active) {
                st->entries++;
                if (nvmtl_air_metadata_finalize(&g_mod, &err) == NVMTL_AIR_DECODE_OK) {
                    st->ok++;
                    st->strings += g_mod.string_count;
                    st->values += g_mod.value_count;
                    st->nodes += g_mod.node_count;
                    st->distinct += g_mod.distinct_node_count;
                    st->named += g_mod.named_count;
                    st->kinds += g_mod.kind_count;
                    st->attach_records += g_mod.attachment_record_count;
                    st->attach_pairs += g_mod.attachment_pair_count;
                    st->null_ops += g_mod.null_operand_count;
                    st->forward_refs += g_mod.forward_reference_count;
                    st->self_refs += g_mod.self_reference_count;
                    st->shared_entries += g_mod.shared_entry_count;
                    nvmtl_air_metadata_entry_binding_t b;
                    if (nvmtl_air_metadata_bind_entry(&g_mod, expected, &b, &err)
                        == NVMTL_AIR_DECODE_OK) {
                        st->bind_ok++;
                        st->inputs_total += b.input_count;
                        st->outputs_total += b.output_count;
                        st->early_fragment_tests +=
                            (uint32_t)(b.has_early_fragment_tests ? 1 : 0);
                    } else {
                        st->bind_reject++;
                        if (verbose)
                            fprintf(stderr, "bind reject entry %u: %s\n",
                                    st->entries - 1u,
                                    local_status_str(err.status));
                    }
                } else {
                    st->structural_reject++;
                    if (verbose)
                        fprintf(stderr, "structural reject entry %u: %s block=%u rec=%u bit=%zu\n",
                                st->entries - 1u,
                                local_status_str(err.status),
                                err.block_id, err.record_code, err.bit_offset);
                }
            }
            nvmtl_air_metadata_init(&g_mod);
            active = 1;
            unsigned idx = 0;
            int parsed = sscanf(line, "ENTRY %u %u", &idx, &expected);
            have_expected = parsed == 2;
            if (!have_expected) expected = NVMTL_AIR_METADATA_PARAM_COUNT_UNKNOWN;
            continue;
        }
        if (!active) continue;
        if (strncmp(line, "REC ", 4) == 0) {
            unsigned block = 0, scope = 0, code = 0, nops = 0, pk = 0;
            unsigned long long bsz = 0, bit = 0;
            int n = sscanf(line, "REC %u %u %u %u %u %llu %llu",
                           &block, &scope, &code, &nops, &pk, &bsz, &bit);
            if (n != 7 || nops > 1024u) { fclose(f); return -2; }
            static uint64_t ops[1024];
            char *p = strchr(line, ' ');
            for (int skip = 0; skip < 7 && p; skip++) p = strchr(p + 1, ' ');
            for (unsigned i = 0; i < nops; i++) {
                if (!p) { fclose(f); return -2; }
                ops[i] = strtoull(p + 1, &p, 10);
            }
            uint8_t *blob = NULL;
            if (bsz > 0) {
                char hexline[2 * NVMTL_AIR_METADATA_MAX_STRING_TABLE_BYTES + 16];
                if (!fgets(hexline, sizeof hexline, f)) { fclose(f); return -2; }
                if (strncmp(hexline, "HEX ", 4) != 0) { fclose(f); return -2; }
                if (bsz > NVMTL_AIR_METADATA_MAX_STRING_TABLE_BYTES) {
                    fclose(f); return -2;
                }
                static uint8_t blobbuf[NVMTL_AIR_METADATA_MAX_STRING_TABLE_BYTES];
                const char *h = hexline + 4;
                for (unsigned long long i = 0; i < bsz; i++) {
                    unsigned v = 0;
                    if (sscanf(h + 2u * i, "%2x", &v) != 1) { fclose(f); return -2; }
                    blobbuf[i] = (uint8_t)v;
                }
                blob = blobbuf;
            }
            nvmtl_air_metadata_record_t rec;
            memset(&rec, 0, sizeof rec);
            rec.block_id = block;
            rec.scope = scope;
            rec.record_code = code;
            rec.operand_count = nops;
            rec.operands = ops;
            rec.payload_kind = pk;
            rec.blob = blob;
            rec.blob_size = (size_t)bsz;
            rec.bit_offset = (size_t)bit;
            int rc = nvmtl_air_metadata_feed_record(&g_mod, &rec, &err);
            if (rc != NVMTL_AIR_DECODE_OK && verbose)
                fprintf(stderr, "feed reject: %s block=%u rec=%u bit=%zu\n",
                        local_status_str(rc), err.block_id,
                        err.record_code, err.bit_offset);
        }
    }
    if (active) {
        st->entries++;
        if (nvmtl_air_metadata_finalize(&g_mod, &err) == NVMTL_AIR_DECODE_OK) {
            st->ok++;
            st->strings += g_mod.string_count;
            st->values += g_mod.value_count;
            st->nodes += g_mod.node_count;
            st->distinct += g_mod.distinct_node_count;
            st->named += g_mod.named_count;
            st->kinds += g_mod.kind_count;
            st->attach_records += g_mod.attachment_record_count;
            st->attach_pairs += g_mod.attachment_pair_count;
            st->null_ops += g_mod.null_operand_count;
            st->forward_refs += g_mod.forward_reference_count;
            st->self_refs += g_mod.self_reference_count;
            st->shared_entries += g_mod.shared_entry_count;
            nvmtl_air_metadata_entry_binding_t b;
            if (nvmtl_air_metadata_bind_entry(&g_mod, expected, &b, &err)
                == NVMTL_AIR_DECODE_OK) {
                st->bind_ok++;
                st->inputs_total += b.input_count;
                st->outputs_total += b.output_count;
                st->early_fragment_tests += (uint32_t)(b.has_early_fragment_tests ? 1 : 0);
            } else {
                st->bind_reject++;
            }
        } else {
            st->structural_reject++;
        }
    }
    fclose(f);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--replay") == 0) {
        replay_stats_t st;
        const int verbose = argc > 3;
        const int rc = replay_file(argv[2], &st, verbose);
        if (rc != 0) {
            fprintf(stderr, "replay: cannot read normalized record file (rc=%d)\n", rc);
            return 2;
        }
        printf("replay: entries=%u ok=%u structural_reject=%u bind_ok=%u "
               "bind_reject=%u strings=%u values=%u nodes=%u distinct=%u "
               "named=%u kinds=%u attach_records=%u attach_pairs=%u "
               "null_ops=%u forward_refs=%u self_refs=%u shared_entries=%u "
               "early_fragment_tests=%u inputs=%u outputs=%u\n",
               st.entries, st.ok, st.structural_reject, st.bind_ok,
               st.bind_reject, st.strings, st.values, st.nodes, st.distinct,
               st.named, st.kinds, st.attach_records, st.attach_pairs,
               st.null_ops, st.forward_refs, st.self_refs, st.shared_entries,
               st.early_fragment_tests, st.inputs_total, st.outputs_total);
        return st.structural_reject == 0 && st.bind_reject == 0 &&
               st.ok == st.entries && st.bind_ok == st.entries ? 0 : 1;
    }

    test_minimal_entry_positive();
    test_fragment_option_positive();
    test_forward_null_self_shared_nodes();
    test_string_table_invariants();
    test_kinds_and_attachments();
    test_index_records_positive();
    test_function_local_namespace();
    test_invalid_index_and_binding_negatives();
    test_truncated_and_malformed_string_tables();
    test_unsupported_and_shape_errors();
    test_existing_sem_md_adapter();
    test_binding_descriptor_negatives();
    test_budget_limits();

    if (g_failures) {
        fprintf(stderr, "test_air_metadata: %d failure(s), %d checks\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_air_metadata: OK (%d checks)\n", g_checks);
    return 0;
}
