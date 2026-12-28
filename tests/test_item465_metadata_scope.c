/*
 * Item 465 CPU-only negative/scope/budget/truncation tests for the isolated
 * candidate448 function-local METADATA_BLOCK decoder permission.
 * Hand-authored version-2 LLVM bitcode fixtures only; no LLVM tools, no GPU.
 * Test copy only (planned as a replayable test patch, never tracked production).
 */
#include "item327_air_fixture.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static nvmtl_air_sem_module_t g_mod;
static nvmtl_air_decode_info_t g_info;
static nvmtl_air_decode_error_t g_err;

static void reset_out(void)
{
    memset(&g_info, 0, sizeof g_info);
    memset(&g_mod, 0, sizeof g_mod);
    memset(&g_err, 0, sizeof g_err);
}

static int decode_raw(const uint8_t *buf, size_t len, uint32_t flags)
{
    reset_out();
    return nvmtl_air_decode_semantic_ex(buf, len, flags, &g_info, &g_mod, &g_err);
}

enum {
    M_NONE = 0, M_VALID, M_NO_STRINGS, M_DUP_STRINGS, M_UNKNOWN4, M_UNKNOWN6,
    M_UNKNOWN50, M_UNKNOWN99, M_INDEX38, M_NODE_OOB, M_DISTINCT_BAD_SELF,
    M_DISTINCT_EMPTY, M_DISTINCT_OP_OOB, M_VALUE_OOB, M_NODE_BUDGET17,
    M_DUP_BLOCK, M_EMPTY, M_STRINGS_BAD_OFF, M_STRINGS_BUDGET513,
    M_STRINGS_BLOB_BUDGET, M_NESTED_NAMED4, M_NODE_FORWARD_SELF,
    M_NESTED_IN_CONSTANTS, M_MODULE_REC5
};

typedef struct {
    bw_t w;
    size_t nested_bit_start;
    size_t nested_bit_end;
    size_t strings_rec_bit_start;
    size_t strings_rec_bit_end;
} mfx_t;

/* Local METADATA_STRINGS (record 35) abbreviated record: [literal 35,
 * fixed8 count, fixed8 offset, blob]. */
static void m_def_md_strings_abbrev(bw_t *w)
{
    bw_put(w, 2u, 3u);
    bw_vbr(w, 4u, 5u);
    bw_put(w, 1u, 1u); bw_vbr(w, 35u, 8u);
    bw_put(w, 0u, 1u); bw_put(w, 2u, 3u); bw_vbr(w, 8u, 5u);
    bw_put(w, 0u, 1u); bw_put(w, 1u, 3u); bw_vbr(w, 8u, 5u);
    bw_put(w, 0u, 1u); bw_put(w, 5u, 3u);
}

static void m_md_strings_rec(bw_t *w, const uint8_t *blob, size_t blob_len,
                             uint64_t count, uint64_t off)
{
    bw_put(w, 4u, 3u);
    bw_vbr(w, count, 8u);
    bw_put(w, off, 8u);
    bw_vbr(w, (uint64_t)blob_len, 6u);
    bw_align32(w);
    for (size_t i = 0; i < blob_len; i++) bw_put(w, blob[i], 8u);
    bw_align32(w);
}

static size_t m_make_strings_blob(const char *const *strs, unsigned n,
                                  uint8_t *blob, size_t cap, uint64_t *off_out)
{
    size_t bitpos = 0;
    memset(blob, 0, cap);
    for (unsigned i = 0; i < n; i++) {
        const size_t l = strlen(strs[i]);
        if (l > 31u) return 0; /* single VBR6 chunk in this tiny writer */
        const uint64_t v = (uint64_t)l & 31u;
        for (unsigned k = 0; k < 6; k++) {
            const size_t b = bitpos++;
            if (b / 8u >= cap) return 0;
            if ((v >> k) & 1u) blob[b >> 3] |= (uint8_t)(1u << (b & 7u));
        }
    }
    const size_t hdr = (bitpos + 7u) / 8u;
    const size_t off = (hdr + 3u) & ~(size_t)3u;
    size_t pos = off;
    for (unsigned i = 0; i < n; i++) {
        const size_t l = strlen(strs[i]);
        if (pos + l > cap) return 0;
        memcpy(blob + pos, strs[i], l);
        pos += l;
    }
    *off_out = (uint64_t)off;
    return pos;
}

static void m_emit_nested_block(bw_t *w, int mode, mfx_t *fx)
{
    const size_t start = w->bit;
    blk_t b = bw_begin(w, 2u, 15u, 3u);
    m_def_md_strings_abbrev(w);
    const char *strs[2] = { "aa", "bb" };
    uint8_t blob[16384];
    uint64_t off = 0;
    const size_t blen = m_make_strings_blob(strs, 2u, blob, sizeof blob, &off);

    if (mode == M_STRINGS_BLOB_BUDGET) {
        static char big[32];
        static const char *many[265];
        uint8_t *bigblob = (uint8_t *)calloc(1, sizeof blob);
        if (!bigblob) { g_failures++; return; }
        memset(big, 'a', 31u); big[31] = 0;
        for (unsigned i = 0; i < 265u; i++) many[i] = big;
        uint64_t boff = 0;
        const size_t bblen = m_make_strings_blob(many, 265u, bigblob, sizeof blob, &boff);
        m_md_strings_rec(w, bigblob, bblen, 265u, boff);
        free(bigblob);
    } else if (mode == M_STRINGS_BUDGET513) {
        uint8_t z[4] = { 0, 0, 0, 0 };
        m_md_strings_rec(w, z, sizeof z, 513u, 4u);
    } else if (mode == M_STRINGS_BAD_OFF) {
        uint8_t z[4] = { 0, 0, 0, 0 };
        m_md_strings_rec(w, z, sizeof z, 1u, 8u);
    } else if (mode == M_EMPTY) {
        /* empty metadata block */
    } else if (mode == M_NESTED_NAMED4) {
        fx->strings_rec_bit_start = w->bit;
        m_md_strings_rec(w, blob, blen, 2u, off);
        fx->strings_rec_bit_end = w->bit;
        bw_rec_chars(w, 3u, 4u, "air.foo");
    } else if (mode == M_UNKNOWN50) {
        fx->strings_rec_bit_start = w->bit;
        m_md_strings_rec(w, blob, blen, 2u, off);
        fx->strings_rec_bit_end = w->bit;
        bw_rec(w, 3u, 50u, NULL, 0u);
    } else if (mode == M_UNKNOWN6) {
        fx->strings_rec_bit_start = w->bit;
        m_md_strings_rec(w, blob, blen, 2u, off);
        fx->strings_rec_bit_end = w->bit;
        bw_rec(w, 3u, 6u, NULL, 0u);
    } else if (mode == M_UNKNOWN4) {
        fx->strings_rec_bit_start = w->bit;
        m_md_strings_rec(w, blob, blen, 2u, off);
        fx->strings_rec_bit_end = w->bit;
        bw_rec(w, 3u, 4u, NULL, 0u);
    } else if (mode == M_UNKNOWN99) {
        fx->strings_rec_bit_start = w->bit;
        m_md_strings_rec(w, blob, blen, 2u, off);
        fx->strings_rec_bit_end = w->bit;
        bw_rec(w, 3u, 99u, NULL, 0u);
    } else if (mode == M_INDEX38) {
        fx->strings_rec_bit_start = w->bit;
        m_md_strings_rec(w, blob, blen, 2u, off);
        fx->strings_rec_bit_end = w->bit;
        { uint64_t o[2] = { 1u, 0u }; bw_rec(w, 3u, 38u, o, 2u); }
    } else if (mode == M_NO_STRINGS) {
        { uint64_t o[2] = { 2u, 1u }; bw_rec(w, 3u, 2u, o, 2u); }
    } else if (mode == M_DUP_STRINGS) {
        fx->strings_rec_bit_start = w->bit;
        m_md_strings_rec(w, blob, blen, 2u, off);
        fx->strings_rec_bit_end = w->bit;
        m_md_strings_rec(w, blob, blen, 2u, off);
    } else if (mode == M_VALID || mode == M_DUP_BLOCK ||
               mode == M_NESTED_IN_CONSTANTS) {
        fx->strings_rec_bit_start = w->bit;
        m_md_strings_rec(w, blob, blen, 2u, off);
        fx->strings_rec_bit_end = w->bit;
        { uint64_t o[2] = { 2u, 1u }; bw_rec(w, 3u, 2u, o, 2u); }
        { uint64_t o[1] = { 11u }; bw_rec(w, 3u, 3u, o, 1u); }
        { uint64_t o[2] = { 15u, 11u }; bw_rec(w, 3u, 5u, o, 2u); }
        { uint64_t o[3] = { 16u, 15u, 13u }; bw_rec(w, 3u, 5u, o, 3u); }
        { uint64_t o[1] = { 15u }; bw_rec(w, 3u, 3u, o, 1u); }
    } else if (mode == M_NODE_OOB) {
        fx->strings_rec_bit_start = w->bit;
        m_md_strings_rec(w, blob, blen, 2u, off);
        fx->strings_rec_bit_end = w->bit;
        { uint64_t o[1] = { 13u }; bw_rec(w, 3u, 3u, o, 1u); }
    } else if (mode == M_NODE_FORWARD_SELF) {
        fx->strings_rec_bit_start = w->bit;
        m_md_strings_rec(w, blob, blen, 2u, off);
        fx->strings_rec_bit_end = w->bit;
        { uint64_t o[1] = { 13u }; bw_rec(w, 3u, 3u, o, 1u); }
    } else if (mode == M_DISTINCT_BAD_SELF) {
        fx->strings_rec_bit_start = w->bit;
        m_md_strings_rec(w, blob, blen, 2u, off);
        fx->strings_rec_bit_end = w->bit;
        { uint64_t o[2] = { 12u, 11u }; bw_rec(w, 3u, 5u, o, 2u); }
    } else if (mode == M_DISTINCT_EMPTY) {
        fx->strings_rec_bit_start = w->bit;
        m_md_strings_rec(w, blob, blen, 2u, off);
        fx->strings_rec_bit_end = w->bit;
        bw_rec(w, 3u, 5u, NULL, 0u);
    } else if (mode == M_DISTINCT_OP_OOB) {
        fx->strings_rec_bit_start = w->bit;
        m_md_strings_rec(w, blob, blen, 2u, off);
        fx->strings_rec_bit_end = w->bit;
        { uint64_t o[2] = { 13u, 13u }; bw_rec(w, 3u, 5u, o, 2u); }
    } else if (mode == M_VALUE_OOB) {
        fx->strings_rec_bit_start = w->bit;
        m_md_strings_rec(w, blob, blen, 2u, off);
        fx->strings_rec_bit_end = w->bit;
        { uint64_t o[2] = { 2u, 99u }; bw_rec(w, 3u, 2u, o, 2u); }
    } else if (mode == M_NODE_BUDGET17) {
        fx->strings_rec_bit_start = w->bit;
        m_md_strings_rec(w, blob, blen, 2u, off);
        fx->strings_rec_bit_end = w->bit;
        { uint64_t o[17];
          for (unsigned i = 17u; i-- > 0u; ) o[i] = 1u;
          bw_rec(w, 3u, 3u, o, 17u); }
    } else {
        g_failures++;
    }
    bw_end(w, b);
    if (fx) {
        fx->nested_bit_start = start;
        fx->nested_bit_end = w->bit;
    }
}

static void m_emit_metadata(bw_t *w)
{
    blk_t b = bw_begin(w, 2u, 15u, 2u);
    bw_rec_chars(w, 2u, 1u, "air.arg_type_name");
    bw_rec_chars(w, 2u, 1u, "uint");
    bw_rec_chars(w, 2u, 1u, "air.arg_name");
    bw_rec_chars(w, 2u, 1u, "x");
    { uint64_t o[2] = { 2u, 1u }; bw_rec(w, 2u, 2u, o, 2u); }
    { uint64_t o[2] = { 1u, 0u }; bw_rec(w, 2u, 2u, o, 2u); }
    { uint64_t o[5] = { 5u, 1u, 2u, 3u, 4u }; bw_rec(w, 2u, 3u, o, 5u); }
    { uint64_t o[1] = { 7u }; bw_rec(w, 2u, 3u, o, 1u); }
    bw_rec(w, 2u, 3u, NULL, 0u);
    { uint64_t o[3] = { 6u, 9u, 8u }; bw_rec(w, 2u, 3u, o, 3u); }
    bw_rec_chars(w, 2u, 4u, "air.kernel");
    { uint64_t o[1] = { 9u }; bw_rec(w, 2u, 10u, o, 1u); }
    bw_end(w, b);
}

/* Wrong-scope module-level record 5 (outside any INDEX run and not inside a
 * FUNCTION block): must fail closed, never be treated as function-local. */
static void m_emit_metadata_module_rec5(bw_t *w)
{
    blk_t b = bw_begin(w, 2u, 15u, 2u);
    bw_rec_chars(w, 2u, 1u, "air.x");
    { uint64_t o[2] = { 2u, 1u }; bw_rec(w, 2u, 5u, o, 2u); }
    bw_end(w, b);
}

static void m_emit_function(bw_t *w, int nested_mode, mfx_t *fx)
{
    blk_t b = bw_begin(w, 2u, 12u, 2u);
    { uint64_t o[1] = { 1u }; bw_rec(w, 2u, 1u, o, 1u); }
    {
        blk_t cb = bw_begin(w, 2u, 11u, 2u);
        { uint64_t ty[1] = { 2u }; bw_rec(w, 2u, 1u, ty, 1u); }
        { uint64_t iv[1] = { 84u }; bw_rec(w, 2u, 4u, iv, 1u); }
        if (nested_mode == M_NESTED_IN_CONSTANTS) {
            m_emit_nested_block(w, M_VALID, fx);
        }
        bw_end(w, cb);
    }
    if (nested_mode == M_DUP_BLOCK) {
        m_emit_nested_block(w, M_VALID, fx);
        m_emit_nested_block(w, M_VALID, fx);
    } else if (nested_mode != M_NONE && nested_mode != M_NESTED_IN_CONSTANTS &&
               nested_mode != M_MODULE_REC5) {
        m_emit_nested_block(w, nested_mode, fx);
    }
    { uint64_t rel[1] = { 1u }; bw_rec(w, 2u, 10u, rel, 1u); }
    bw_end(w, b);
}

static void m_emit_kernel(mfx_t *fx, int nested_mode)
{
    bw_t *w = &fx->w;
    bw_init(w);
    fx->nested_bit_start = fx->nested_bit_end = 0;
    fx->strings_rec_bit_start = fx->strings_rec_bit_end = 0;
    bw_raw_magic(w);
    blk_t mod = bw_begin(w, 2u, 8u, 2u);
    { uint64_t v[1] = { 2u }; bw_rec(w, 2u, 1u, v, 1u); }
    bw_rec_chars(w, 2u, 2u, "air64-apple-macosx15.0.0");
    {
        blk_t tb = bw_begin(w, 2u, 17u, 2u);
        { uint64_t o[1] = { 5u }; bw_rec(w, 2u, 1u, o, 1u); }
        bw_rec(w, 2u, 2u, NULL, 0u);
        { uint64_t o[1] = { 0u }; bw_rec(w, 2u, 25u, o, 1u); }
        { uint64_t o[1] = { 32u }; bw_rec(w, 2u, 7u, o, 1u); }
        { uint64_t o[3] = { 0u, 2u, 2u }; bw_rec(w, 2u, 21u, o, 3u); }
        { uint64_t o[3] = { 0u, 0u, 2u }; bw_rec(w, 2u, 21u, o, 3u); }
        bw_end(w, tb);
    }
    {
        uint64_t o[19];
        memset(o, 0, sizeof o);
        o[0] = 0u; o[1] = 6u; o[2] = 3u;
        bw_rec(w, 2u, 8u, o, 19u);
    }
    {
        blk_t cb = bw_begin(w, 2u, 11u, 2u);
        { uint64_t ty[1] = { 2u }; bw_rec(w, 2u, 1u, ty, 1u); }
        { uint64_t iv[1] = { 0u }; bw_rec(w, 2u, 4u, iv, 1u); }
        bw_end(w, cb);
    }
    if (nested_mode == M_MODULE_REC5) m_emit_metadata_module_rec5(w);
    else m_emit_metadata(w);
    m_emit_function(w, nested_mode, fx);
    bw_end(w, mod);
    {
        blk_t sb = bw_begin(w, 2u, 23u, 3u);
        bw_put(w, 2u, 3u); bw_vbr(w, 2u, 5u);
        bw_put(w, 1u, 1u); bw_vbr(w, 1u, 8u);
        bw_put(w, 0u, 1u); bw_put(w, 5u, 3u);
        bw_put(w, 4u, 3u);
        bw_vbr(w, 6u, 6u);
        bw_align32(w);
        for (unsigned i = 0; i < 6u; i++) bw_put(w, (unsigned char)"kernel"[i], 8u);
        bw_align32(w);
        bw_end(w, sb);
    }
}

static void test_valid_and_value_numbering(void)
{
    mfx_t a, b;
    m_emit_kernel(&a, M_NONE);
    CHECK_EQ(decode_raw(a.w.buf, a.w.bit / 8u, 0u), NVMTL_AIR_DECODE_OK);
    const uint32_t base_value_count = g_mod.value_count;
    const uint32_t base_md_count = g_mod.md_count;
    const uint32_t base_fn_value_base = g_mod.functions[0].value_base;
    const uint32_t base_fn_inst_count = g_mod.functions[0].inst_count;
    uint32_t base_inst_vid[8];
    for (uint32_t i = 0; i < base_fn_inst_count && i < 8u; i++)
        base_inst_vid[i] = g_mod.functions[0].insts[i].value_id;

    m_emit_kernel(&b, M_VALID);
    const size_t bytes = b.w.bit / 8u;
    CHECK_EQ(decode_raw(b.w.buf, bytes, 0u), NVMTL_AIR_DECODE_OK);
    CHECK_EQ(g_mod.md_count, 17u);
    CHECK_EQ(g_mod.metadata[10].kind, NVMTL_AIR_SEM_MD_STRING);
    CHECK_STR(g_mod.metadata[10].string, "aa");
    CHECK_STR(g_mod.metadata[11].string, "bb");
    CHECK_EQ(g_mod.metadata[12].kind, NVMTL_AIR_SEM_MD_VALUE);
    CHECK_EQ(g_mod.metadata[12].value_type_id, 2u);
    CHECK_EQ(g_mod.metadata[12].value_id, 1u);
    CHECK_EQ(g_mod.metadata[13].kind, NVMTL_AIR_SEM_MD_NODE);
    CHECK_EQ(g_mod.metadata[13].operand_count, 1u);
    CHECK_EQ(g_mod.metadata[13].operands[0], 10);
    CHECK_EQ(g_mod.metadata[14].kind, NVMTL_AIR_SEM_MD_NODE);
    CHECK_EQ(g_mod.metadata[14].operand_count, 2u);
    CHECK_EQ(g_mod.metadata[14].operands[0], 14);
    CHECK_EQ(g_mod.metadata[14].operands[1], 10);
    CHECK_EQ(g_mod.metadata[15].kind, NVMTL_AIR_SEM_MD_NODE);
    CHECK_EQ(g_mod.metadata[15].operand_count, 3u);
    CHECK_EQ(g_mod.metadata[15].operands[0], 15);
    CHECK_EQ(g_mod.metadata[15].operands[1], 14);
    CHECK_EQ(g_mod.metadata[15].operands[2], 12);
    CHECK_EQ(g_mod.metadata[16].kind, NVMTL_AIR_SEM_MD_NODE);
    CHECK_EQ(g_mod.metadata[16].operand_count, 1u);
    CHECK_EQ(g_mod.metadata[16].operands[0], 14);
    CHECK_EQ(g_mod.air_stage, NVMTL_AIR_SEM_STAGE_KERNEL);
    CHECK_EQ(g_mod.air_entry_node, 9u);
    /* In-place invariant: metadata block adds 7 md entries, consumes 0 values
     * and does not change module/function value numbering. */
    CHECK_EQ((uint32_t)(g_mod.md_count - base_md_count), 7u);
    CHECK_EQ(g_mod.value_count, base_value_count);
    CHECK_EQ(g_mod.functions[0].value_base, base_fn_value_base);
    CHECK_EQ(g_mod.functions[0].inst_count, base_fn_inst_count);
    for (uint32_t i = 0; i < base_fn_inst_count && i < 8u; i++)
        CHECK_EQ(g_mod.functions[0].insts[i].value_id, base_inst_vid[i]);
}

static void test_scope_and_negative_matrix(void)
{
    struct { int mode; int status; uint32_t rec; int check_rec; const char *name; } cases[] = {
        { M_NO_STRINGS, NVMTL_AIR_DECODE_ERR_MALFORMED, 2u, 1, "wrong scope: node/value before strings" },
        { M_DUP_STRINGS, NVMTL_AIR_DECODE_ERR_MALFORMED, 35u, 1, "duplicate strings record" },
        { M_UNKNOWN4, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 4u, 1, "unknown record 4 in function metadata" },
        { M_UNKNOWN6, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 6u, 1, "unknown record 6 in function metadata" },
        { M_UNKNOWN50, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, 50u, 1, "unknown record 50 in function metadata" },
        { M_UNKNOWN99, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, 99u, 1, "unknown record 99 in function metadata" },
        { M_INDEX38, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 38u, 1, "module index record 38 in function metadata" },
        { M_NODE_OOB, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 3u, 1, "node operand out of range" },
        { M_NODE_FORWARD_SELF, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 3u, 1, "node forward/self reference" },
        { M_DISTINCT_BAD_SELF, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 5u, 1, "distinct self id != next id" },
        { M_DISTINCT_EMPTY, NVMTL_AIR_DECODE_ERR_MALFORMED, 5u, 1, "empty distinct node" },
        { M_DISTINCT_OP_OOB, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 5u, 1, "distinct operand out of range" },
        { M_VALUE_OOB, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, 2u, 1, "metadata value id out of range" },
        { M_NODE_BUDGET17, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 3u, 1, "budget: node 17 operands > legacy 16" },
        { M_DUP_BLOCK, NVMTL_AIR_DECODE_ERR_MALFORMED, 0u, 0, "duplicate function metadata block" },
        { M_EMPTY, NVMTL_AIR_DECODE_ERR_MALFORMED, 0u, 0, "empty function metadata block" },
        { M_STRINGS_BAD_OFF, NVMTL_AIR_DECODE_ERR_MALFORMED, 35u, 1, "strings blob offset unaligned/oob" },
        { M_STRINGS_BUDGET513, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 35u, 1, "budget: strings count 513 > 512" },
        { M_STRINGS_BLOB_BUDGET, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, 35u, 1, "budget: strings blob > 8192 bytes" },
        { M_NESTED_NAMED4, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 4u, 1, "named metadata record 4 in function metadata" },
        { M_NESTED_IN_CONSTANTS, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK, 0u, 0, "wrong scope: metadata block nested in CONSTANTS" },
        { M_MODULE_REC5, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, 5u, 1, "wrong scope: module-level record 5 outside index" },
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        mfx_t fx;
        m_emit_kernel(&fx, cases[i].mode);
        const int rc = decode_raw(fx.w.buf, fx.w.bit / 8u, 0u);
        if (rc != cases[i].status)
            fprintf(stderr, "case %s: rc=%d want=%d block=%u rec=%u bit=%zu\n",
                    cases[i].name, rc, cases[i].status, g_err.block_id,
                    g_err.record_code, g_err.bit_offset);
        CHECK_EQ(rc, cases[i].status);
        CHECK(rc != NVMTL_AIR_DECODE_OK);
        if (cases[i].mode == M_NESTED_IN_CONSTANTS) {
            CHECK_EQ(g_err.block_id, 15u);
        } else {
            CHECK_EQ(g_err.block_id, 15u);
            if (cases[i].check_rec)
                CHECK_EQ(g_err.record_code, cases[i].rec);
        }
    }
}

static void test_truncation(void)
{
    /* mid-block / mid-record truncation */
    mfx_t fx;
    m_emit_kernel(&fx, M_VALID);
    const size_t start_bit = fx.nested_bit_start;
    const size_t end_bit = fx.nested_bit_end;
    const size_t mid = (start_bit + end_bit) / 2u;
    const size_t cut_mid = (mid / 8u) * 8u;
    CHECK(start_bit > 0u && cut_mid > start_bit && cut_mid < end_bit);
    int rc = decode_raw(fx.w.buf, cut_mid / 8u, 0u);
    CHECK(rc != NVMTL_AIR_DECODE_OK);
    CHECK(rc == NVMTL_AIR_DECODE_ERR_TRUNCATED ||
          rc == NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH ||
          rc == NVMTL_AIR_DECODE_ERR_MALFORMED);

    /* truncation inside the METADATA_STRINGS blob payload */
    CHECK(fx.strings_rec_bit_start > 0u && fx.strings_rec_bit_end > fx.strings_rec_bit_start);
    const size_t s_byte = fx.strings_rec_bit_start / 8u;
    const size_t e_byte = (fx.strings_rec_bit_end + 7u) / 8u;
    size_t blob_cut_byte = s_byte + (e_byte > s_byte ? (e_byte - s_byte) / 2u : 0u);
    if (blob_cut_byte <= s_byte) blob_cut_byte = s_byte + 1u;
    if (blob_cut_byte >= e_byte) blob_cut_byte = e_byte - 1u;
    CHECK(blob_cut_byte > s_byte && blob_cut_byte < e_byte);
    rc = decode_raw(fx.w.buf, blob_cut_byte, 0u);
    CHECK(rc != NVMTL_AIR_DECODE_OK);
    CHECK(rc == NVMTL_AIR_DECODE_ERR_TRUNCATED ||
          rc == NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH ||
          rc == NVMTL_AIR_DECODE_ERR_MALFORMED);

    /* truncate immediately before nested block END_BLOCK / function end */
    const size_t cut_end = ((end_bit - 1u) / 8u) * 8u;
    rc = decode_raw(fx.w.buf, cut_end / 8u, 0u);
    CHECK(rc != NVMTL_AIR_DECODE_OK);
}

int main(void)
{
    test_valid_and_value_numbering();
    test_scope_and_negative_matrix();
    test_truncation();
    printf("test_item465_metadata_scope: %s (%d checks; strictly CPU-only, hand-authored bitcode)\n",
           g_failures ? "FAIL" : "OK", g_checks);
    return g_failures ? 1 : 0;
}
