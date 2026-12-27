/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_decode.c - Item 303: original pure-C LLVM-free AIR bitcode
 * container/wrapper and bitstream record traversal boundary.
 *
 * This is the smallest source-backed original implementation boundary:
 *   - parses raw or wrapped LLVM bitcode containers with strict bounds;
 *   - reads the LLVM bitstream format from first principles: LSB-first bit
 *     cursor, VBR, fixed, char6, align32, block headers, END_BLOCK, local and
 *     BLOCKINFO-registered abbreviations, abbreviated and unabbreviated
 *     records, array and blob payloads;
 *   - accepts only BLOCKINFO structural records (SETBID/BLOCKNAME/
 *     SETRECORDNAME) and rejects every semantic AIR record fail-closed with
 *     structured block/record diagnostics.
 *
 * It deliberately does not reconstruct LLVM IR, emit LLVM IR text, interpret
 * AIR metadata/intrinsics, or implement the simdgroup unroll/byte-GEP pass.
 * No I/O, no environment, no dynamic loading, no LLVM/Vulkan/IOKit calls.
 */
#include "nvmtl_air_decode.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Wire encoding values from the LLVM bitstream format. */
#define NV_ABBREV_END_BLOCK          0u
#define NV_ABBREV_ENTER_SUBBLOCK     1u
#define NV_ABBREV_DEFINE_ABBREV      2u
#define NV_ABBREV_UNABBREV_RECORD    3u
#define NV_ABBREV_FIRST_APPLICATION  4u

#define NV_ENC_FIXED                 1u
#define NV_ENC_VBR                   2u
#define NV_ENC_ARRAY                 3u
#define NV_ENC_CHAR6                 4u
#define NV_ENC_BLOB                  5u

#define NV_OP_LITERAL                0u
#define NV_OP_FIXED                  1u
#define NV_OP_VBR                    2u
#define NV_OP_CHAR6                  4u

#define NV_PAYLOAD_NONE              0u
#define NV_PAYLOAD_ARRAY             1u
#define NV_PAYLOAD_BLOB              2u

/* LLVM bitcode block IDs / record codes used by the 2C semantic subset. */
#define NV_BLOCK_MODULE              8u
#define NV_BLOCK_PARAMATTR           9u
#define NV_BLOCK_PARAMATTR_GROUP     10u
#define NV_BLOCK_CONSTANTS           11u
#define NV_BLOCK_FUNCTION            12u
#define NV_BLOCK_IDENTIFICATION      13u
#define NV_BLOCK_METADATA            15u
#define NV_BLOCK_TYPE                17u
#define NV_BLOCK_STRTAB              23u
#define NV_BLOCK_SYMTAB              25u
#define NV_BLOCK_SYNC_SCOPE_NAMES    26u

/* LLVM IDENTIFICATION_BLOCK record codes: producer string and format epoch. */
#define NV_IDENT_CODE_STRING         1u
#define NV_IDENT_CODE_EPOCH          2u

/* LLVM SYMTAB/SYNC_SCOPE_NAMES container record codes. */
#define NV_SYMTAB_CODE_BLOB          1u
#define NV_SYNC_SCOPE_CODE_NAME      1u

#define NV_MODULE_CODE_VERSION       1u
#define NV_MODULE_CODE_TRIPLE        2u
#define NV_MODULE_CODE_DATALAYOUT    3u
#define NV_MODULE_CODE_FUNCTION      8u

/* LLVM PARAMATTR record codes and attribute wire encodings. */
#define NV_PARAMATTR_CODE_ENTRY_OLD  1u
#define NV_PARAMATTR_CODE_ENTRY      2u
#define NV_PARAMATTR_GRP_CODE_ENTRY  3u
#define NV_ATTR_TAG_ENUM             0u
#define NV_ATTR_TAG_INT              1u
#define NV_ATTR_TAG_STRING           3u
#define NV_ATTR_TAG_STRING_VALUE     4u

#define NV_TYPE_CODE_NUMENTRY        1u
#define NV_TYPE_CODE_VOID            2u
#define NV_TYPE_CODE_FLOAT           3u
#define NV_TYPE_CODE_DOUBLE          4u
#define NV_TYPE_CODE_LABEL           5u
#define NV_TYPE_CODE_OPAQUE          6u
#define NV_TYPE_CODE_INTEGER         7u
#define NV_TYPE_CODE_POINTER         8u
#define NV_TYPE_CODE_HALF            10u
#define NV_TYPE_CODE_ARRAY           11u
#define NV_TYPE_CODE_VECTOR          12u
#define NV_TYPE_CODE_METADATA        16u
#define NV_TYPE_CODE_STRUCT_ANON     18u
#define NV_TYPE_CODE_STRUCT_NAME     19u
#define NV_TYPE_CODE_STRUCT_NAMED    20u
#define NV_TYPE_CODE_FUNCTION        21u
#define NV_TYPE_CODE_OPAQUE_POINTER  25u

#define NV_CST_CODE_SETTYPE          1u
#define NV_CST_CODE_NULL             2u
#define NV_CST_CODE_UNDEF            3u
#define NV_CST_CODE_INTEGER          4u
#define NV_CST_CODE_FLOAT            6u
#define NV_CST_CODE_AGGREGATE        7u
#define NV_CST_CODE_DATA             22u

#define NV_FUNC_CODE_DECLAREBLOCKS   1u
#define NV_FUNC_CODE_INST_BINOP      2u
#define NV_FUNC_CODE_INST_CAST       3u
#define NV_FUNC_CODE_INST_RET        10u
#define NV_FUNC_CODE_INST_LOAD       20u
#define NV_FUNC_CODE_INST_INSERTVAL  27u
#define NV_FUNC_CODE_INST_GEP        43u
#define NV_FUNC_CODE_INST_STORE      44u

/* Item 319 wire flag encodings validated against installed clang 21 bitcode
 * references (reference output kept under ignored build/, not committed). */
#define NV_GEP_WIRE_FLAGS_NONE       0u
#define NV_GEP_WIRE_FLAGS_INBOUNDS   3u /* wire inbounds = bits 0|1 */
#define NV_GEP_WIRE_FLAGS_NUW        4u
#define NV_GEP_WIRE_FLAGS_INBOUNDS_NUW 7u
#define NV_BINOP_WIRE_FLAG_NUW       1u
#define NV_BINOP_WIRE_FLAG_NSW       2u
#define NV_BINOP_ADD                 0u

#define NV_MD_CODE_STRING_OLD        1u
#define NV_MD_CODE_VALUE             2u
#define NV_MD_CODE_NODE              3u
#define NV_MD_CODE_NAME              4u
#define NV_MD_CODE_NAMED_NODE        10u

#define NV_STRTAB_CODE_BLOB          1u

typedef struct {
    uint8_t  kind;
    uint8_t  width;
    uint64_t literal;
} nv_op_t;

typedef struct {
    uint8_t  field_count;
    uint8_t  payload_kind;
    nv_op_t  fields[NVMTL_AIR_DECODE_MAX_ABBREV_FIELDS];
    nv_op_t  payload_elem;
} nv_abbrev_t;

typedef struct {
    uint32_t   block_id;
    nv_abbrev_t abbrev;
} nv_global_abbrev_t;

typedef struct {
    uint32_t    block_id;
    uint32_t    abbrev_width;
    size_t      block_end_bit;
    uint32_t    blockinfo_target;
    uint32_t    local_count;
    nv_abbrev_t local[NVMTL_AIR_DECODE_MAX_LOCAL_ABBREVS];
} nv_ctx_t;

typedef struct {
    uint32_t group_count;
    uint32_t groups[NVMTL_AIR_SEM_MAX_ATTR_LIST];
    size_t   bit_off;
} nv_attr_list_entry_t;

typedef struct {
    nvmtl_air_sem_module_t mod;
    uint32_t flags;
    int      ident_seen;
    int      ident_string_seen;
    int      ident_epoch_seen;
    int      symtab_seen;
    int      symtab_blob_seen;
    int      sync_scope_seen;
    uint32_t sync_scope_count;
    int      module_seen;
    int      function_body_seen;
    int      in_function;
    uint32_t module_value_count;
    int      type_numentry_seen;
    uint32_t type_numentry;
    int      pending_struct_name;
    uint32_t pending_struct_name_len;
    int      type_deferred;
    int      type_deferred_status;
    uint32_t type_deferred_record;
    size_t   type_deferred_bit_off;
    int      attr_group_block_seen;
    int      attr_list_block_seen;
    int      attr_group_records_seen;
    int      attr_list_records_seen;
    uint32_t attr_group_count;
    uint8_t  attr_group_defined[NVMTL_AIR_SEM_MAX_ATTR_GROUPS + 1u];
    uint32_t attr_list_count;
    nv_attr_list_entry_t attr_lists[NVMTL_AIR_SEM_MAX_ATTR_LISTS];
    int      func_attr_id_seen;
    uint32_t func_attr_id;
    uint32_t current_const_type;
    int      pending_named;
    int      named_seen;
    int      named_complete;
    uint32_t named_stage;
    uint32_t named_ref;
    char     named_name[16];
    int      strtab_seen;
    const uint8_t *strtab;
    size_t   strtab_len;
    uint32_t func_name_offset;
    uint32_t func_name_size;
} nv_sem_state_t;

typedef struct {
    nv_global_abbrev_t global[NVMTL_AIR_DECODE_MAX_GLOBAL_ABBREVS];
    uint32_t           global_count;
    nv_ctx_t           stack[NVMTL_AIR_DECODE_MAX_DEPTH];
    uint32_t           depth;
    nvmtl_air_decode_info_t  *info;
    nvmtl_air_decode_error_t *err;
    const uint8_t     *air;
    size_t             air_size;
    nv_sem_state_t    *sem;      /* NULL in structural scan mode */
} nv_state_t;

typedef struct {
    const uint8_t *data;
    size_t         size;
    size_t         bit;
} nv_reader_t;

typedef struct {
    uint32_t block_id;
    uint32_t abbrev_width;
    size_t   end_bit;
} nv_block_hdr_t;

typedef struct {
    uint32_t code;
    uint32_t count;
    uint64_t ops[NVMTL_AIR_SEM_MAX_ATTR_RECORD_OPERANDS];
    uint8_t  payload_kind;
    uint32_t payload_len;
    const uint8_t *blob;
    size_t    blob_size;
} nv_record_t;

static void nv_set_err(nv_state_t *s, int status, uint32_t block_id,
                       uint32_t record_code, uint32_t abbrev_id,
                       size_t bit_offset)
{
    if (!s || !s->err) return;
    s->err->status = (int32_t)status;
    s->err->block_id = block_id;
    s->err->record_code = record_code;
    s->err->abbrev_id = abbrev_id;
    s->err->bit_offset = bit_offset;
    s->err->byte_offset = bit_offset / 8u;
}

static size_t nv_total_bits(const nv_reader_t *r)
{
    return r->size * 8u;
}

static int nv_rd_bits(nv_reader_t *r, unsigned count, uint64_t *out)
{
    if (count > 64u) return NVMTL_AIR_DECODE_ERR_ARG;
    const size_t total = nv_total_bits(r);
    if (r->bit > total || (size_t)count > total - r->bit)
        return NVMTL_AIR_DECODE_ERR_TRUNCATED;
    uint64_t v = 0;
    for (unsigned i = 0; i < count; i++) {
        const size_t b = r->bit + i;
        if ((r->data[b >> 3] >> (b & 7u)) & 1u)
            v |= (uint64_t)1u << i;
    }
    r->bit += count;
    if (out) *out = v;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_rd_align32(nv_reader_t *r)
{
    const size_t total = nv_total_bits(r);
    const size_t aligned = (r->bit + 31u) & ~(size_t)31u;
    if (aligned < r->bit || aligned > total)
        return NVMTL_AIR_DECODE_ERR_TRUNCATED;
    r->bit = aligned;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_rd_vbr(nv_reader_t *r, unsigned width, uint64_t *out)
{
    if (width < 1u || width > 32u) return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
    if (width == 1u) {
        /* Degenerate VBR: zero data bits, only a continuation bit. */
        unsigned chunks = 0;
        for (;;) {
            uint64_t bit = 0;
            int rc = nv_rd_bits(r, 1u, &bit);
            if (rc) return rc;
            if (++chunks > 64u) return NVMTL_AIR_DECODE_ERR_MALFORMED;
            if (!bit) break;
        }
        *out = 0;
        return NVMTL_AIR_DECODE_OK;
    }
    const unsigned data_bits = width - 1u;
    const uint64_t mask = ((uint64_t)1u << data_bits) - 1u;
    uint64_t value = 0;
    unsigned shift = 0;
    unsigned chunks = 0;
    for (;;) {
        uint64_t chunk = 0;
        int rc = nv_rd_bits(r, width, &chunk);
        if (rc) return rc;
        if (++chunks > 64u) return NVMTL_AIR_DECODE_ERR_MALFORMED;
        const uint64_t payload = chunk & mask;
        if (shift >= 64u) {
            if (payload != 0u) return NVMTL_AIR_DECODE_ERR_MALFORMED;
        } else if (data_bits > 64u - shift) {
            const unsigned room = 64u - shift;
            if ((payload >> room) != 0u) return NVMTL_AIR_DECODE_ERR_MALFORMED;
            value |= payload << shift;
        } else {
            value |= payload << shift;
        }
        shift += data_bits;
        if ((chunk & ((uint64_t)1u << data_bits)) == 0u) break;
    }
    *out = value;
    return NVMTL_AIR_DECODE_OK;
}

static uint64_t nv_char6_to_ascii(uint64_t v)
{
    if (v <= 25u) return (uint64_t)('a' + v);
    if (v <= 51u) return (uint64_t)('A' + (v - 26u));
    if (v <= 61u) return (uint64_t)('0' + (v - 52u));
    if (v == 62u) return (uint64_t)'.';
    return (uint64_t)'_';
}

static int nv_parse_scalar_encoding(nv_reader_t *r, uint64_t enc, nv_op_t *op)
{
    if (enc == NV_ENC_FIXED || enc == NV_ENC_VBR) {
        uint64_t width = 0;
        int rc = nv_rd_vbr(r, 5u, &width);
        if (rc) return rc;
        if (width == 0u) {
            op->kind = NV_OP_LITERAL;
            op->width = 0u;
            op->literal = 0u;
            return NVMTL_AIR_DECODE_OK;
        }
        if (width > 32u) return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
        op->kind = (enc == NV_ENC_FIXED) ? NV_OP_FIXED : NV_OP_VBR;
        op->width = (uint8_t)width;
        op->literal = 0u;
        return NVMTL_AIR_DECODE_OK;
    }
    if (enc == NV_ENC_CHAR6) {
        op->kind = NV_OP_CHAR6;
        op->width = 0u;
        op->literal = 0u;
        return NVMTL_AIR_DECODE_OK;
    }
    return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
}

/* Returns kind: 0 scalar (op filled), 1 array marker, 2 blob marker. */
static int nv_parse_abbrev_one(nv_reader_t *r, nv_op_t *op, int *kind_out)
{
    uint64_t is_literal = 0;
    int rc = nv_rd_bits(r, 1u, &is_literal);
    if (rc) return rc;
    memset(op, 0, sizeof *op);
    if (is_literal) {
        uint64_t value = 0;
        rc = nv_rd_vbr(r, 8u, &value);
        if (rc) return rc;
        op->kind = NV_OP_LITERAL;
        op->literal = value;
        *kind_out = 0;
        return NVMTL_AIR_DECODE_OK;
    }
    uint64_t enc = 0;
    rc = nv_rd_bits(r, 3u, &enc);
    if (rc) return rc;
    if (enc == NV_ENC_ARRAY) {
        *kind_out = 1;
        return NVMTL_AIR_DECODE_OK;
    }
    if (enc == NV_ENC_BLOB) {
        *kind_out = 2;
        return NVMTL_AIR_DECODE_OK;
    }
    rc = nv_parse_scalar_encoding(r, enc, op);
    if (rc) return rc;
    *kind_out = 0;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_parse_abbrev(nv_reader_t *r, nv_abbrev_t *ab)
{
    memset(ab, 0, sizeof *ab);
    uint64_t nops = 0;
    int rc = nv_rd_vbr(r, 5u, &nops);
    if (rc) return rc;
    if (nops == 0u) return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
    if (nops > NVMTL_AIR_DECODE_MAX_ABBREV_OPS)
        return NVMTL_AIR_DECODE_ERR_ABBREV_LIMIT;

    uint32_t i = 0;
    while (i < (uint32_t)nops) {
        nv_op_t op;
        int kind = 0;
        rc = nv_parse_abbrev_one(r, &op, &kind);
        if (rc) return rc;
        if (kind == 0) {
            if (ab->field_count >= NVMTL_AIR_DECODE_MAX_ABBREV_FIELDS)
                return NVMTL_AIR_DECODE_ERR_ABBREV_LIMIT;
            ab->fields[ab->field_count++] = op;
            i++;
        } else if (kind == 1) {
            if (ab->payload_kind != NV_PAYLOAD_NONE)
                return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
            if (i + 2u != (uint32_t)nops)
                return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
            nv_op_t elem;
            int ekind = 0;
            rc = nv_parse_abbrev_one(r, &elem, &ekind);
            if (rc) return rc;
            if (ekind != 0) return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
            ab->payload_kind = NV_PAYLOAD_ARRAY;
            ab->payload_elem = elem;
            i += 2u;
        } else if (kind == 2) {
            if (ab->payload_kind != NV_PAYLOAD_NONE)
                return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
            if (i + 1u != (uint32_t)nops)
                return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
            ab->payload_kind = NV_PAYLOAD_BLOB;
            i++;
        } else {
            return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
        }
    }
    if (ab->field_count == 0u) return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_add_abbrev(nv_state_t *s, nv_ctx_t *ctx, nv_reader_t *r)
{
    nv_abbrev_t ab;
    int rc = nv_parse_abbrev(r, &ab);
    if (rc) return rc;
    if (ctx->block_id == NVMTL_AIR_DECODE_BLOCKINFO_BLOCK_ID) {
        if (ctx->blockinfo_target == UINT32_MAX)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        if (s->global_count >= NVMTL_AIR_DECODE_MAX_GLOBAL_ABBREVS)
            return NVMTL_AIR_DECODE_ERR_ABBREV_LIMIT;
        s->global[s->global_count].block_id = ctx->blockinfo_target;
        s->global[s->global_count].abbrev = ab;
        s->global_count++;
        s->info->global_abbrevs++;
    } else {
        if (ctx->local_count >= NVMTL_AIR_DECODE_MAX_LOCAL_ABBREVS)
            return NVMTL_AIR_DECODE_ERR_ABBREV_LIMIT;
        ctx->local[ctx->local_count++] = ab;
        s->info->local_abbrevs++;
    }
    return NVMTL_AIR_DECODE_OK;
}

static const nv_abbrev_t *nv_find_abbrev(const nv_state_t *s, const nv_ctx_t *ctx,
                                         uint32_t abbrev_id)
{
    if (abbrev_id < NV_ABBREV_FIRST_APPLICATION) return NULL;
    uint64_t index = (uint64_t)abbrev_id - NV_ABBREV_FIRST_APPLICATION;
    for (uint32_t i = 0; i < s->global_count; i++) {
        if (s->global[i].block_id == ctx->block_id) {
            if (index == 0u) return &s->global[i].abbrev;
            index--;
        }
    }
    if (index < ctx->local_count) return &ctx->local[index];
    return NULL;
}

static int nv_decode_scalar(nv_reader_t *r, const nv_op_t *op, uint64_t *out)
{
    switch (op->kind) {
    case NV_OP_LITERAL:
        *out = op->literal;
        return NVMTL_AIR_DECODE_OK;
    case NV_OP_FIXED:
        return nv_rd_bits(r, op->width, out);
    case NV_OP_VBR:
        return nv_rd_vbr(r, op->width, out);
    case NV_OP_CHAR6: {
        uint64_t c = 0;
        int rc = nv_rd_bits(r, 6u, &c);
        if (rc) return rc;
        *out = nv_char6_to_ascii(c);
        return NVMTL_AIR_DECODE_OK;
    }
    default:
        return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
    }
}

static uint32_t nv_record_operand_limit(const nv_state_t *s, const nv_ctx_t *ctx)
{
    if (s && s->sem && ctx && ctx->block_id == NV_BLOCK_PARAMATTR_GROUP)
        return NVMTL_AIR_SEM_MAX_ATTR_RECORD_OPERANDS;
    return NVMTL_AIR_DECODE_MAX_RECORD_OPERANDS;
}

static int nv_decode_payload(nv_reader_t *r, const nv_op_t *elem, uint8_t kind,
                             nv_record_t *rec, uint32_t max_ops)
{
    uint64_t len64 = 0;
    int rc = nv_rd_vbr(r, 6u, &len64);
    if (rc) return rc;
    if (kind == NV_PAYLOAD_BLOB) {
        if (len64 > (uint64_t)UINT32_MAX) return NVMTL_AIR_DECODE_ERR_OVERSIZE;
        rc = nv_rd_align32(r);
        if (rc) return rc;
        const size_t total = nv_total_bits(r);
        const size_t bits = (size_t)len64 * 8u;
        if (r->bit > total || bits > total - r->bit)
            return NVMTL_AIR_DECODE_ERR_TRUNCATED;
        const size_t byte_off = r->bit / 8u;
        r->bit += bits;
        rc = nv_rd_align32(r);
        if (rc) return rc;
        rec->payload_kind = NV_PAYLOAD_BLOB;
        rec->payload_len = (uint32_t)len64;
        rec->blob = r->data + byte_off;
        rec->blob_size = (size_t)len64;
        return NVMTL_AIR_DECODE_OK;
    }
    if (kind == NV_PAYLOAD_ARRAY) {
        if (len64 > NVMTL_AIR_DECODE_MAX_ARRAY_ELEMENTS)
            return NVMTL_AIR_DECODE_ERR_ARRAY_LIMIT;
        if (len64 > (uint64_t)(max_ops - rec->count))
            return NVMTL_AIR_DECODE_ERR_RECORD_LIMIT;
        for (uint64_t i = 0; i < len64; i++) {
            uint64_t v = 0;
            rc = nv_decode_scalar(r, elem, &v);
            if (rc) return rc;
            rec->ops[rec->count++] = v;
        }
        rec->payload_kind = NV_PAYLOAD_ARRAY;
        rec->payload_len = (uint32_t)len64;
        return NVMTL_AIR_DECODE_OK;
    }
    return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
}

static int nv_is_supported_record_code(uint32_t code)
{
    return code == NVMTL_AIR_DECODE_BLOCKINFO_SETBID ||
           code == NVMTL_AIR_DECODE_BLOCKINFO_BLOCKNAME ||
           code == NVMTL_AIR_DECODE_BLOCKINFO_SETRECORDNAME;
}

static int nv_decode_unabbrev_record(nv_state_t *s, nv_ctx_t *ctx, nv_reader_t *r,
                                     nv_record_t *rec)
{
    memset(rec, 0, sizeof *rec);
    uint64_t code64 = 0, nops64 = 0;
    int rc = nv_rd_vbr(r, 6u, &code64);
    if (rc) return rc;
    rc = nv_rd_vbr(r, 6u, &nops64);
    if (rc) return rc;
    if (code64 > UINT32_MAX) return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
    rec->code = (uint32_t)code64;
    s->info->records_seen++;
    if (!s->sem && (ctx->block_id != NVMTL_AIR_DECODE_BLOCKINFO_BLOCK_ID ||
                    !nv_is_supported_record_code(rec->code))) {
        nv_set_err(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, ctx->block_id,
                   rec->code, UINT32_MAX, r->bit);
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD;
    }
    if (nops64 > nv_record_operand_limit(s, ctx))
        return NVMTL_AIR_DECODE_ERR_RECORD_LIMIT;
    for (uint32_t i = 0; i < (uint32_t)nops64; i++) {
        uint64_t v = 0;
        rc = nv_rd_vbr(r, 6u, &v);
        if (rc) return rc;
        rec->ops[i] = v;
    }
    rec->count = (uint32_t)nops64;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_decode_abbrev_record(nv_state_t *s, nv_ctx_t *ctx, nv_reader_t *r,
                                   const nv_abbrev_t *ab, uint32_t abbrev_id,
                                   nv_record_t *rec)
{
    memset(rec, 0, sizeof *rec);
    if (ab->field_count == 0u) return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
    const nv_op_t *code_op = &ab->fields[0];
    if (code_op->kind != NV_OP_LITERAL && code_op->kind != NV_OP_FIXED &&
        code_op->kind != NV_OP_VBR)
        return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
    uint64_t code64 = 0;
    int rc = nv_decode_scalar(r, code_op, &code64);
    if (rc) return rc;
    if (code64 > UINT32_MAX) return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
    rec->code = (uint32_t)code64;
    s->info->records_seen++;
    if (!s->sem && (ctx->block_id != NVMTL_AIR_DECODE_BLOCKINFO_BLOCK_ID ||
                    !nv_is_supported_record_code(rec->code))) {
        nv_set_err(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, ctx->block_id,
                   rec->code, abbrev_id, r->bit);
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD;
    }
    const uint32_t max_ops = nv_record_operand_limit(s, ctx);
    for (uint32_t i = 1u; i < ab->field_count; i++) {
        if (rec->count >= max_ops)
            return NVMTL_AIR_DECODE_ERR_RECORD_LIMIT;
        uint64_t v = 0;
        rc = nv_decode_scalar(r, &ab->fields[i], &v);
        if (rc) return rc;
        rec->ops[rec->count++] = v;
    }
    if (ab->payload_kind != NV_PAYLOAD_NONE) {
        rc = nv_decode_payload(r, &ab->payload_elem, ab->payload_kind, rec, max_ops);
        if (rc) return rc;
    }
    return NVMTL_AIR_DECODE_OK;
}

static int nv_handle_record(nv_state_t *s, nv_ctx_t *ctx, const nv_record_t *rec)
{
    if (ctx->block_id != NVMTL_AIR_DECODE_BLOCKINFO_BLOCK_ID) {
        nv_set_err(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, ctx->block_id,
                   rec->code, UINT32_MAX, 0);
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD;
    }
    switch (rec->code) {
    case NVMTL_AIR_DECODE_BLOCKINFO_SETBID:
        if (rec->count != 1u || rec->payload_kind != NV_PAYLOAD_NONE)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        if (rec->ops[0] > (uint64_t)UINT32_MAX)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        ctx->blockinfo_target = (uint32_t)rec->ops[0];
        s->info->blockinfo_setbid++;
        break;
    case NVMTL_AIR_DECODE_BLOCKINFO_BLOCKNAME:
        s->info->blockinfo_block_names++;
        break;
    case NVMTL_AIR_DECODE_BLOCKINFO_SETRECORDNAME:
        s->info->blockinfo_record_names++;
        break;
    default:
        nv_set_err(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, ctx->block_id,
                   rec->code, UINT32_MAX, 0);
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD;
    }
    s->info->blockinfo_records++;
    return NVMTL_AIR_DECODE_OK;
}


/* ---- 2C: minimal checked semantic IR decoder ------------------------------ */

static int nv_sem_fail(nv_state_t *s, int status, uint32_t block_id,
                       uint32_t record_code, size_t bit_off)
{
    nv_set_err(s, status, block_id, record_code, UINT32_MAX, bit_off);
    return status;
}

static int nv_sem_chars_to_buf(const nv_record_t *rec, uint32_t start,
                               char *dst, size_t cap)
{
    if (rec->payload_kind == NV_PAYLOAD_BLOB) return NVMTL_AIR_DECODE_ERR_MALFORMED;
    if (rec->count < start) return NVMTL_AIR_DECODE_ERR_MALFORMED;
    const uint32_t n = rec->count - start;
    if ((size_t)n >= cap) return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    for (uint32_t i = 0; i < n; i++) {
        const uint64_t c = rec->ops[start + i];
        if (c == 0u || c > 0x7fu) return NVMTL_AIR_DECODE_ERR_MALFORMED;
        dst[i] = (char)c;
    }
    dst[n] = 0;
    return NVMTL_AIR_DECODE_OK;
}

/* Item 339: known real-AIR type records outside the current flag subset are
 * parsed and shape-checked first, then reported at the first later semantic
 * consumer (or finalize) with the originating block-17 record coordinates.
 * This keeps real type tables auditable without silently accepting shapes the
 * current semantic subset cannot represent. */
static void nv_sem_defer_type(nv_state_t *s, int status, uint32_t record_code,
                              size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (!sem || sem->type_deferred) return;
    sem->type_deferred = 1;
    sem->type_deferred_status = status;
    sem->type_deferred_record = record_code;
    sem->type_deferred_bit_off = bit_off;
}

static int nv_sem_check_type_deferred(nv_state_t *s)
{
    nv_sem_state_t *sem = s->sem;
    if (sem && sem->type_deferred)
        return nv_sem_fail(s, sem->type_deferred_status, NV_BLOCK_TYPE,
                           sem->type_deferred_record,
                           sem->type_deferred_bit_off);
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_type_kind_is_value(uint32_t kind)
{
    return kind == NVMTL_AIR_SEM_TYPE_INTEGER ||
           kind == NVMTL_AIR_SEM_TYPE_FLOAT ||
           kind == NVMTL_AIR_SEM_TYPE_VECTOR ||
           kind == NVMTL_AIR_SEM_TYPE_POINTER ||
           kind == NVMTL_AIR_SEM_TYPE_STRUCT ||
           kind == NVMTL_AIR_SEM_TYPE_ARRAY ||
           kind == NVMTL_AIR_SEM_TYPE_HALF;
}

static int64_t nv_sem_decode_signed(uint64_t v)
{
    if ((v & 1u) == 0u) return (int64_t)(v >> 1);
    if (v != 1u) return -(int64_t)(v >> 1);
    return INT64_MIN;
}

/* Integer widths accepted by the LLVM IR text frontend (air_nir_frontend parse_type). */
static int nv_sem_text_int_width_ok(uint32_t width)
{
    return width == 1u || width == 8u || width == 16u || width == 32u || width == 64u;
}

/* Total scalar/vector bit width, or 0 when not a value type. */
static uint32_t nv_sem_type_bit_width(const nvmtl_air_sem_module_t *mod, uint32_t tid)
{
    if (tid >= mod->type_count) return 0u;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    if (t->kind == NVMTL_AIR_SEM_TYPE_INTEGER) return t->int_bits;
    if (t->kind == NVMTL_AIR_SEM_TYPE_FLOAT) return t->float_bits;
    if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
        if (t->elem_type >= mod->type_count) return 0u;
        const nvmtl_air_sem_type_t *e = &mod->types[t->elem_type];
        uint32_t eb = 0u;
        if (e->kind == NVMTL_AIR_SEM_TYPE_INTEGER) eb = e->int_bits;
        else if (e->kind == NVMTL_AIR_SEM_TYPE_FLOAT) eb = e->float_bits;
        else return 0u;
        if (eb == 0u || t->elem_count == 0u ||
            t->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES)
            return 0u;
        return eb * t->elem_count;
    }
    if (t->kind == NVMTL_AIR_SEM_TYPE_STRUCT) {
        uint32_t sum = 0u;
        if (t->field_count == 0u || t->field_count > NVMTL_AIR_SEM_MAX_STRUCT_FIELDS)
            return 0u;
        for (uint32_t i = 0; i < t->field_count; i++) {
            const uint32_t fw = nv_sem_type_bit_width(mod, t->field_types[i]);
            if (fw == 0u || fw > 0xFFFFFFFFu - sum) return 0u;
            sum += fw;
        }
        return sum;
    }
    return 0u;
}

/* Bare LLVM identifier as printed unquoted by the canonical text emitter. */
static int nv_sem_name_char_ok(unsigned char c, int first)
{
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$')
        return 1;
    if (!first && ((c >= '0' && c <= '9') || c == '.'))
        return 1;
    return 0;
}

/* ---- Item 319: checked single-block compute buffer memory helpers ---------- */

static int nv_sem_type_is_int(const nvmtl_air_sem_module_t *mod, uint32_t tid,
                              uint32_t bits)
{
    if (tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    return t->kind == NVMTL_AIR_SEM_TYPE_INTEGER && t->int_bits == bits;
}

static int nv_sem_type_is_ptr_as1(const nvmtl_air_sem_module_t *mod, uint32_t tid)
{
    if (tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    return t->kind == NVMTL_AIR_SEM_TYPE_POINTER && t->addrspace == 1u;
}

static int nv_sem_type_is_vec4f32(const nvmtl_air_sem_module_t *mod, uint32_t tid)
{
    if (tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    if (t->kind != NVMTL_AIR_SEM_TYPE_VECTOR || t->elem_count != 4u ||
        t->elem_type >= mod->type_count)
        return 0;
    const nvmtl_air_sem_type_t *e = &mod->types[t->elem_type];
    return e->kind == NVMTL_AIR_SEM_TYPE_FLOAT && e->float_bits == 32u;
}

static int nv_sem_type_is_struct2vec4f32(const nvmtl_air_sem_module_t *mod, uint32_t tid)
{
    if (tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    if (t->kind != NVMTL_AIR_SEM_TYPE_STRUCT ||
        t->field_count != NVMTL_AIR_SEM_STRUCT_INTERP_FIELDS)
        return 0;
    for (uint32_t i = 0; i < t->field_count; i++)
        if (!nv_sem_type_is_vec4f32(mod, t->field_types[i])) return 0;
    return 1;
}

static uint32_t nv_sem_value_type_id(const nvmtl_air_sem_module_t *mod,
                                     const nvmtl_air_sem_function_t *fn,
                                     const nvmtl_air_sem_value_t *v)
{
    if (!v) return UINT32_MAX;
    switch (v->kind) {
    case NVMTL_AIR_SEM_VALUE_CONSTANT:
        return v->index < mod->const_count ? mod->constants[v->index].type_id
                                           : UINT32_MAX;
    case NVMTL_AIR_SEM_VALUE_ARGUMENT:
        return v->index < fn->param_count ? fn->param_types[v->index] : UINT32_MAX;
    case NVMTL_AIR_SEM_VALUE_INSTRUCTION:
        return v->index < fn->inst_count ? fn->insts[v->index].type_id : UINT32_MAX;
    default:
        return UINT32_MAX;
    }
}

static int nv_sem_resolve_operand(nv_state_t *s, const nv_record_t *rec,
                                  uint64_t base, uint64_t rel, size_t bit_off,
                                  nvmtl_air_sem_value_t *out)
{
    nv_sem_state_t *sem = s->sem;
    const nvmtl_air_sem_function_t *fn = &sem->mod.functions[0];
    if (rel == 0u || rel > base)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint32_t abs_id = (uint32_t)(base - rel);
    if (abs_id >= sem->mod.value_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const nvmtl_air_sem_value_t *v = &sem->mod.values[abs_id];
    if (v->kind == NVMTL_AIR_SEM_VALUE_NONE ||
        v->kind == NVMTL_AIR_SEM_VALUE_FUNCTION)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (v->kind == NVMTL_AIR_SEM_VALUE_CONSTANT &&
        v->index >= sem->mod.const_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (v->kind == NVMTL_AIR_SEM_VALUE_ARGUMENT &&
        v->index >= fn->param_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (v->kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION &&
        v->index >= fn->inst_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    *out = *v;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_inst_append(nv_state_t *s, nvmtl_air_sem_inst_t *inst)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = &sem->mod.functions[0];
    if (fn->inst_count >= NVMTL_AIR_SEM_MAX_INSTRS)
        return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    if (inst->kind != NVMTL_AIR_SEM_INST_STORE) {
        if (sem->mod.value_count >= NVMTL_AIR_SEM_MAX_VALUES)
            return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
        inst->value_id = sem->mod.value_count;
        nvmtl_air_sem_value_t v;
        memset(&v, 0, sizeof v);
        v.kind = NVMTL_AIR_SEM_VALUE_INSTRUCTION;
        v.type_id = inst->type_id;
        v.index = fn->inst_count;
        sem->mod.values[sem->mod.value_count++] = v;
    } else {
        inst->value_id = NVMTL_AIR_SEM_NO_INDEX;
    }
    fn->insts[fn->inst_count++] = *inst;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_decode_align_code(uint64_t code, uint32_t *out_align)
{
    if (code > 31u) return NVMTL_AIR_DECODE_ERR_MALFORMED;
    if (code == 0u) {
        *out_align = 0u;
        return NVMTL_AIR_DECODE_OK;
    }
    *out_align = 1u << (unsigned)(code - 1u);
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_inst_binop(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = &sem->mod.functions[0];
    if (fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->count != 3u && rec->count != 4u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->ops[2] != NV_BINOP_ADD)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t raw_flags = rec->count == 4u ? rec->ops[3] : 0u;
    if (raw_flags & ~(uint64_t)(NV_BINOP_WIRE_FLAG_NUW |
                                NV_BINOP_WIRE_FLAG_NSW))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t base = (uint64_t)sem->mod.value_count;
    nvmtl_air_sem_value_t lhs, rhs;
    int rc = nv_sem_resolve_operand(s, rec, base, rec->ops[0], bit_off, &lhs);
    if (rc) return rc;
    rc = nv_sem_resolve_operand(s, rec, base, rec->ops[1], bit_off, &rhs);
    if (rc) return rc;
    const uint32_t lt = nv_sem_value_type_id(&sem->mod, fn, &lhs);
    const uint32_t rt = nv_sem_value_type_id(&sem->mod, fn, &rhs);
    if (!nv_sem_type_is_int(&sem->mod, lt, 32u) ||
        !nv_sem_type_is_int(&sem->mod, rt, 32u))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    nvmtl_air_sem_inst_t inst;
    memset(&inst, 0, sizeof inst);
    inst.kind = NVMTL_AIR_SEM_INST_ADD;
    inst.type_id = lt;
    inst.operand_count = 2u;
    inst.operands[0] = lhs;
    inst.operands[1] = rhs;
    inst.flags = ((raw_flags & NV_BINOP_WIRE_FLAG_NUW)
                      ? NVMTL_AIR_SEM_INST_FLAG_NUW : 0u) |
                 ((raw_flags & NV_BINOP_WIRE_FLAG_NSW)
                      ? NVMTL_AIR_SEM_INST_FLAG_NSW : 0u);
    inst.elem_type_id = NVMTL_AIR_SEM_NO_INDEX;
    rc = nv_sem_inst_append(s, &inst);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_inst_cast(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = &sem->mod.functions[0];
    if (fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->count != 3u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->ops[2] != NVMTL_AIR_SEM_CAST_ZEXT &&
        rec->ops[2] != NVMTL_AIR_SEM_CAST_SEXT)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->ops[1] > UINT32_MAX ||
        !nv_sem_type_is_int(&sem->mod, (uint32_t)rec->ops[1], 64u))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t base = (uint64_t)sem->mod.value_count;
    nvmtl_air_sem_value_t src;
    int rc = nv_sem_resolve_operand(s, rec, base, rec->ops[0], bit_off, &src);
    if (rc) return rc;
    const uint32_t st = nv_sem_value_type_id(&sem->mod, fn, &src);
    if (!nv_sem_type_is_int(&sem->mod, st, 32u))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    nvmtl_air_sem_inst_t inst;
    memset(&inst, 0, sizeof inst);
    inst.kind = NVMTL_AIR_SEM_INST_CAST;
    inst.type_id = (uint32_t)rec->ops[1];
    inst.operand_count = 1u;
    inst.operands[0] = src;
    inst.opcode = (uint32_t)rec->ops[2];
    inst.elem_type_id = NVMTL_AIR_SEM_NO_INDEX;
    rc = nv_sem_inst_append(s, &inst);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_inst_pointer_kind_ok(const nvmtl_air_sem_function_t *fn,
                                       const nvmtl_air_sem_value_t *v)
{
    if (v->kind == NVMTL_AIR_SEM_VALUE_ARGUMENT)
        return v->index < fn->param_count;
    if (v->kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION)
        return v->index < fn->inst_count &&
               fn->insts[v->index].kind == NVMTL_AIR_SEM_INST_GEP;
    return 0;
}

static int nv_sem_inst_load(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = &sem->mod.functions[0];
    if (fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->count != 4u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->ops[1] > UINT32_MAX ||
        !(nv_sem_type_is_int(&sem->mod, (uint32_t)rec->ops[1], 32u) ||
          ((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO) &&
           nv_sem_type_is_vec4f32(&sem->mod, (uint32_t)rec->ops[1]))))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    uint32_t align = 0u;
    int rc = nv_sem_decode_align_code(rec->ops[2], &align);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->ops[3] > 1u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t base = (uint64_t)sem->mod.value_count;
    nvmtl_air_sem_value_t ptr;
    rc = nv_sem_resolve_operand(s, rec, base, rec->ops[0], bit_off, &ptr);
    if (rc) return rc;
    const uint32_t pt = nv_sem_value_type_id(&sem->mod, fn, &ptr);
    if (!nv_sem_type_is_ptr_as1(&sem->mod, pt) ||
        !nv_sem_inst_pointer_kind_ok(fn, &ptr))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    nvmtl_air_sem_inst_t inst;
    memset(&inst, 0, sizeof inst);
    inst.kind = NVMTL_AIR_SEM_INST_LOAD;
    inst.type_id = (uint32_t)rec->ops[1];
    inst.operand_count = 1u;
    inst.operands[0] = ptr;
    inst.align = align;
    inst.addrspace = 1u;
    inst.flags = rec->ops[3] ? NVMTL_AIR_SEM_INST_FLAG_VOLATILE : 0u;
    inst.elem_type_id = NVMTL_AIR_SEM_NO_INDEX;
    rc = nv_sem_inst_append(s, &inst);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_inst_store(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = &sem->mod.functions[0];
    if (fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->count != 4u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    uint32_t align = 0u;
    int rc = nv_sem_decode_align_code(rec->ops[2], &align);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->ops[3] > 1u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t base = (uint64_t)sem->mod.value_count;
    nvmtl_air_sem_value_t ptr, val;
    rc = nv_sem_resolve_operand(s, rec, base, rec->ops[0], bit_off, &ptr);
    if (rc) return rc;
    rc = nv_sem_resolve_operand(s, rec, base, rec->ops[1], bit_off, &val);
    if (rc) return rc;
    const uint32_t pt = nv_sem_value_type_id(&sem->mod, fn, &ptr);
    const uint32_t vt = nv_sem_value_type_id(&sem->mod, fn, &val);
    if (!nv_sem_type_is_ptr_as1(&sem->mod, pt) ||
        !nv_sem_inst_pointer_kind_ok(fn, &ptr) ||
        !nv_sem_type_is_int(&sem->mod, vt, 32u))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    nvmtl_air_sem_inst_t inst;
    memset(&inst, 0, sizeof inst);
    inst.kind = NVMTL_AIR_SEM_INST_STORE;
    inst.type_id = vt;
    inst.operand_count = 2u;
    inst.operands[0] = val;
    inst.operands[1] = ptr;
    inst.align = align;
    inst.addrspace = 1u;
    inst.flags = rec->ops[3] ? NVMTL_AIR_SEM_INST_FLAG_VOLATILE : 0u;
    inst.elem_type_id = NVMTL_AIR_SEM_NO_INDEX;
    rc = nv_sem_inst_append(s, &inst);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_inst_gep(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = &sem->mod.functions[0];
    if (fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->count < 4u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const int struct_gep = ((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO) &&
                            (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR) &&
                            rec->count == 5u);
    if (rec->count != 4u && !struct_gep)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    uint32_t flags = 0u;
    switch (rec->ops[0]) {
    case NV_GEP_WIRE_FLAGS_NONE:
        flags = 0u;
        break;
    case NV_GEP_WIRE_FLAGS_INBOUNDS:
        flags = NVMTL_AIR_SEM_INST_FLAG_INBOUNDS;
        break;
    case NV_GEP_WIRE_FLAGS_NUW:
        flags = NVMTL_AIR_SEM_INST_FLAG_NUW;
        break;
    case NV_GEP_WIRE_FLAGS_INBOUNDS_NUW:
        flags = NVMTL_AIR_SEM_INST_FLAG_INBOUNDS | NVMTL_AIR_SEM_INST_FLAG_NUW;
        break;
    default:
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    if (rec->ops[1] > UINT32_MAX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint32_t pointee = (uint32_t)rec->ops[1];
    if (struct_gep) {
        if (!nv_sem_type_is_struct2vec4f32(&sem->mod, pointee))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    } else if (!(nv_sem_type_is_int(&sem->mod, pointee, 32u) ||
                 ((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO) &&
                  nv_sem_type_is_vec4f32(&sem->mod, pointee)))) {
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    const uint64_t base = (uint64_t)sem->mod.value_count;
    nvmtl_air_sem_value_t ptr, idx, field;
    int rc = nv_sem_resolve_operand(s, rec, base, rec->ops[2], bit_off, &ptr);
    if (rc) return rc;
    rc = nv_sem_resolve_operand(s, rec, base, rec->ops[3], bit_off, &idx);
    if (rc) return rc;
    const uint32_t pt = nv_sem_value_type_id(&sem->mod, fn, &ptr);
    const uint32_t it = nv_sem_value_type_id(&sem->mod, fn, &idx);
    if (!nv_sem_type_is_ptr_as1(&sem->mod, pt) ||
        !nv_sem_inst_pointer_kind_ok(fn, &ptr) ||
        !nv_sem_type_is_int(&sem->mod, it, 64u))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    uint32_t field_index = 0u;
    if (struct_gep) {
        rc = nv_sem_resolve_operand(s, rec, base, rec->ops[4], bit_off, &field);
        if (rc) return rc;
        if (field.kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
            field.index >= sem->mod.const_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const nvmtl_air_sem_const_t *fc = &sem->mod.constants[field.index];
        if (fc->kind != NVMTL_AIR_SEM_CONST_INTEGER || fc->bit_width != 32u ||
            fc->signed_value < 0 ||
            (uint64_t)fc->signed_value >= sem->mod.types[pointee].field_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        field_index = (uint32_t)fc->signed_value;
    }
    nvmtl_air_sem_inst_t inst;
    memset(&inst, 0, sizeof inst);
    inst.kind = NVMTL_AIR_SEM_INST_GEP;
    inst.type_id = pt;
    inst.operand_count = struct_gep ? 3u : 2u;
    inst.operands[0] = ptr;
    inst.operands[1] = idx;
    if (struct_gep) inst.operands[2] = field;
    inst.flags = flags;
    inst.addrspace = 1u;
    inst.elem_type_id = pointee;
    inst.opcode = field_index;
    rc = nv_sem_inst_append(s, &inst);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    return NVMTL_AIR_DECODE_OK;
}

/* Item 327: insertvalue into the two-field vec4f32 struct built from struct
 * undef / an earlier insertvalue and a vec4f32 LOAD result. Record 27 carries
 * three operands: aggregate relative id, inserted relative id, field literal. */
static int nv_sem_inst_insertvalue(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = &sem->mod.functions[0];
    if (fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->count != 3u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->ops[2] >= NVMTL_AIR_SEM_STRUCT_INTERP_FIELDS)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint32_t field_index = (uint32_t)rec->ops[2];
    const uint64_t base = (uint64_t)sem->mod.value_count;
    nvmtl_air_sem_value_t agg, val;
    int rc = nv_sem_resolve_operand(s, rec, base, rec->ops[0], bit_off, &agg);
    if (rc) return rc;
    rc = nv_sem_resolve_operand(s, rec, base, rec->ops[1], bit_off, &val);
    if (rc) return rc;
    const uint32_t at = nv_sem_value_type_id(&sem->mod, fn, &agg);
    const uint32_t vt = nv_sem_value_type_id(&sem->mod, fn, &val);
    if (!nv_sem_type_is_struct2vec4f32(&sem->mod, at) ||
        vt != sem->mod.types[at].field_types[field_index])
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (agg.kind == NVMTL_AIR_SEM_VALUE_CONSTANT) {
        if (agg.index >= sem->mod.const_count ||
            sem->mod.constants[agg.index].kind != NVMTL_AIR_SEM_CONST_UNDEF)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    } else if (agg.kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION) {
        if (agg.index >= fn->inst_count ||
            fn->insts[agg.index].kind != NVMTL_AIR_SEM_INST_INSERTVALUE ||
            fn->insts[agg.index].type_id != at)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    } else {
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    if (val.kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION || val.index >= fn->inst_count ||
        fn->insts[val.index].kind != NVMTL_AIR_SEM_INST_LOAD ||
        fn->insts[val.index].type_id != vt)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    nvmtl_air_sem_inst_t inst;
    memset(&inst, 0, sizeof inst);
    inst.kind = NVMTL_AIR_SEM_INST_INSERTVALUE;
    inst.type_id = at;
    inst.operand_count = 2u;
    inst.operands[0] = agg;
    inst.operands[1] = val;
    inst.opcode = field_index;
    inst.elem_type_id = NVMTL_AIR_SEM_NO_INDEX;
    rc = nv_sem_inst_append(s, &inst);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    return NVMTL_AIR_DECODE_OK;
}

/* ---- Item 319: checked AIR compute metadata descriptors -------------------- */

static int nv_sem_md_i32(const nvmtl_air_sem_module_t *mod, int32_t midx,
                         int32_t *out)
{
    if (midx < 0 || (uint32_t)midx >= mod->md_count) return 0;
    const nvmtl_air_sem_md_t *m = &mod->metadata[(uint32_t)midx];
    if (m->kind != NVMTL_AIR_SEM_MD_VALUE) return 0;
    if (m->value_type_id >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *vt = &mod->types[m->value_type_id];
    if (vt->kind != NVMTL_AIR_SEM_TYPE_INTEGER || vt->int_bits != 32u) return 0;
    if (m->value_id >= mod->value_count) return 0;
    const nvmtl_air_sem_value_t *v = &mod->values[m->value_id];
    if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
        v->index >= mod->const_count)
        return 0;
    const nvmtl_air_sem_const_t *c = &mod->constants[v->index];
    if (c->kind != NVMTL_AIR_SEM_CONST_INTEGER || c->bit_width != 32u ||
        c->type_id != m->value_type_id)
        return 0;
    if (c->signed_value < INT32_MIN || c->signed_value > INT32_MAX) return 0;
    if (out) *out = (int32_t)c->signed_value;
    return 1;
}

static int nv_sem_md_str_eq(const nvmtl_air_sem_module_t *mod, int32_t midx,
                            const char *want)
{
    if (midx < 0 || (uint32_t)midx >= mod->md_count) return 0;
    const nvmtl_air_sem_md_t *m = &mod->metadata[(uint32_t)midx];
    return m->kind == NVMTL_AIR_SEM_MD_STRING && strcmp(m->string, want) == 0;
}

static int nv_sem_bare_name_ok(const char *s, size_t cap)
{
    if (!s || !s[0]) return 0;
    const size_t n = strlen(s);
    if (n >= cap) return 0;
    if (!((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z') ||
          s[0] == '_'))
        return 0;
    for (size_t i = 1; i < n; i++) {
        const unsigned char c = (unsigned char)s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_'))
            return 0;
    }
    return 1;
}

static int nv_sem_md_copy_bare_name(const nvmtl_air_sem_module_t *mod,
                                    int32_t midx, char *dst, size_t cap)
{
    if (midx < 0 || (uint32_t)midx >= mod->md_count) return 0;
    const nvmtl_air_sem_md_t *m = &mod->metadata[(uint32_t)midx];
    if (m->kind != NVMTL_AIR_SEM_MD_STRING) return 0;
    if (!nv_sem_bare_name_ok(m->string, cap)) return 0;
    const size_t n = strlen(m->string);
    memcpy(dst, m->string, n);
    dst[n] = 0;
    return 1;
}

static int nv_sem_validate_arg_desc(nv_state_t *s, uint32_t param_index,
                                    int32_t desc_idx, uint32_t buffer_ordinal,
                                    uint32_t *buffer_count,
                                    nvmtl_air_sem_arg_t *out)
{
    nv_sem_state_t *sem = s->sem;
    const nvmtl_air_sem_module_t *mod = &sem->mod;
    const nvmtl_air_sem_function_t *fn = &mod->functions[0];
    if (desc_idx < 0 || (uint32_t)desc_idx >= mod->md_count)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_md_t *d = &mod->metadata[(uint32_t)desc_idx];
    if (d->kind != NVMTL_AIR_SEM_MD_NODE || d->operand_count < 1u)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    if (param_index >= fn->param_count ||
        fn->param_types[param_index] >= mod->type_count)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    int32_t idx_value = 0;
    if (!nv_sem_md_i32(mod, d->operands[0], &idx_value) ||
        idx_value != (int32_t)param_index)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_type_t *pt = &mod->types[fn->param_types[param_index]];
    memset(out, 0, sizeof *out);
    out->param_index = param_index;
    out->type_id = fn->param_types[param_index];
    out->metadata_node = (uint32_t)desc_idx;

    if (pt->kind == NVMTL_AIR_SEM_TYPE_POINTER) {
        if (pt->addrspace != 1u)
            return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        if (d->operand_count != 16u)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        int32_t loc = 0, count = 0, as = 0, size = 0, align = 0;
        if (!nv_sem_md_str_eq(mod, d->operands[1], "air.buffer") ||
            !nv_sem_md_str_eq(mod, d->operands[2], "air.location_index") ||
            !nv_sem_md_i32(mod, d->operands[3], &loc) ||
            loc != (int32_t)buffer_ordinal ||
            !nv_sem_md_i32(mod, d->operands[4], &count) || count != 1)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        uint32_t access = NVMTL_AIR_SEM_ACCESS_NONE;
        if (nv_sem_md_str_eq(mod, d->operands[5], "air.read"))
            access = NVMTL_AIR_SEM_ACCESS_READ;
        else if (nv_sem_md_str_eq(mod, d->operands[5], "air.write"))
            access = NVMTL_AIR_SEM_ACCESS_WRITE;
        else if (nv_sem_md_str_eq(mod, d->operands[5], "air.read_write"))
            access = NVMTL_AIR_SEM_ACCESS_READ_WRITE;
        else
            return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        if (!nv_sem_md_str_eq(mod, d->operands[6], "air.address_space") ||
            !nv_sem_md_i32(mod, d->operands[7], &as) || as != 1 ||
            !nv_sem_md_str_eq(mod, d->operands[8], "air.arg_type_size") ||
            !nv_sem_md_i32(mod, d->operands[9], &size) || size != 4 ||
            !nv_sem_md_str_eq(mod, d->operands[10], "air.arg_type_align_size") ||
            !nv_sem_md_i32(mod, d->operands[11], &align) || align != 4 ||
            !nv_sem_md_str_eq(mod, d->operands[12], "air.arg_type_name") ||
            !nv_sem_md_str_eq(mod, d->operands[13], "uint") ||
            !nv_sem_md_str_eq(mod, d->operands[14], "air.arg_name") ||
            !nv_sem_md_copy_bare_name(mod, d->operands[15], out->arg_name,
                                      sizeof out->arg_name))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        out->kind = NVMTL_AIR_SEM_ARG_KIND_BUFFER;
        out->access = access;
        out->address_space = 1u;
        out->location_index = (uint32_t)loc;
        out->location_count = 1u;
        out->type_size = 4u;
        out->type_align = 4u;
        memcpy(out->type_name, "uint", 5u);
        (*buffer_count)++;
        return NVMTL_AIR_DECODE_OK;
    }
    if (pt->kind == NVMTL_AIR_SEM_TYPE_INTEGER && pt->int_bits == 32u) {
        if (d->operand_count != 6u)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (!nv_sem_md_str_eq(mod, d->operands[1],
                              "air.thread_position_in_grid") ||
            !nv_sem_md_str_eq(mod, d->operands[2], "air.arg_type_name") ||
            !nv_sem_md_str_eq(mod, d->operands[3], "uint") ||
            !nv_sem_md_str_eq(mod, d->operands[4], "air.arg_name") ||
            !nv_sem_md_copy_bare_name(mod, d->operands[5], out->arg_name,
                                      sizeof out->arg_name))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        out->kind = NVMTL_AIR_SEM_ARG_KIND_THREAD_POS_GRID;
        out->access = NVMTL_AIR_SEM_ACCESS_NONE;
        memcpy(out->type_name, "uint", 5u);
        return NVMTL_AIR_DECODE_OK;
    }
    return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
}

static int nv_sem_pointer_root_arg(const nvmtl_air_sem_module_t *mod,
                                   const nvmtl_air_sem_function_t *fn,
                                   const nvmtl_air_sem_value_t *v,
                                   uint32_t depth, uint32_t *root)
{
    (void)mod;
    if (depth > NVMTL_AIR_SEM_MAX_INSTRS) return 0;
    if (v->kind == NVMTL_AIR_SEM_VALUE_ARGUMENT) {
        if (v->index >= fn->param_count) return 0;
        *root = v->index;
        return 1;
    }
    if (v->kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION) {
        if (v->index >= fn->inst_count) return 0;
        const nvmtl_air_sem_inst_t *in = &fn->insts[v->index];
        if (in->kind != NVMTL_AIR_SEM_INST_GEP || in->operand_count != 2u)
            return 0;
        return nv_sem_pointer_root_arg(mod, fn, &in->operands[0], depth + 1u,
                                       root);
    }
    return 0;
}

static void nv_sem_md_mark(const nvmtl_air_sem_module_t *mod, int32_t midx,
                           uint8_t *marked, uint32_t depth)
{
    if (midx < 0 || (uint32_t)midx >= mod->md_count ||
        depth > NVMTL_AIR_SEM_MAX_METADATA)
        return;
    const uint32_t i = (uint32_t)midx;
    if (marked[i]) return;
    marked[i] = 1u;
    const nvmtl_air_sem_md_t *m = &mod->metadata[i];
    if (m->kind == NVMTL_AIR_SEM_MD_NODE) {
        for (uint32_t j = 0; j < m->operand_count; j++) {
            if (m->operands[j] >= 0)
                nv_sem_md_mark(mod, m->operands[j], marked, depth + 1u);
        }
    }
}

static int nv_sem_validate_buffer_meta(nv_state_t *s, const nvmtl_air_sem_md_t *inputs,
                                       const nvmtl_air_sem_md_t *outputs)
{
    nv_sem_state_t *sem = s->sem;
    const nvmtl_air_sem_module_t *mod = &sem->mod;
    nvmtl_air_sem_function_t *fn = &sem->mod.functions[0];
    if (sem->named_stage != NVMTL_AIR_SEM_STAGE_KERNEL)
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    if (outputs->operand_count != 0u)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    if (inputs->operand_count != fn->param_count)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    uint32_t buffers = 0u;
    for (uint32_t i = 0; i < fn->param_count; i++) {
        if (inputs->operands[i] < 0 ||
            (uint32_t)inputs->operands[i] >= mod->md_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const uint32_t ordinal = buffers;
        int rc = nv_sem_validate_arg_desc(s, i, inputs->operands[i], ordinal,
                                          &buffers, &fn->arg_info[i]);
        if (rc) return rc;
    }
    fn->arg_info_count = fn->param_count;
    if (fn->inst_count > 0u) {
        if (fn->ret_type >= mod->type_count ||
            mod->types[fn->ret_type].kind != NVMTL_AIR_SEM_TYPE_VOID ||
            !fn->return_void)
            return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        for (uint32_t i = 0; i < fn->inst_count; i++) {
            const nvmtl_air_sem_inst_t *in = &fn->insts[i];
            if (in->kind != NVMTL_AIR_SEM_INST_LOAD &&
                in->kind != NVMTL_AIR_SEM_INST_STORE)
                continue;
            const nvmtl_air_sem_value_t *ptr =
                in->kind == NVMTL_AIR_SEM_INST_LOAD ? &in->operands[0]
                                                    : &in->operands[1];
            uint32_t root = 0u;
            if (!nv_sem_pointer_root_arg(mod, fn, ptr, 0u, &root) ||
                root >= fn->arg_info_count ||
                fn->arg_info[root].kind != NVMTL_AIR_SEM_ARG_KIND_BUFFER)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            const uint32_t need = in->kind == NVMTL_AIR_SEM_INST_LOAD
                                      ? NVMTL_AIR_SEM_ACCESS_READ
                                      : NVMTL_AIR_SEM_ACCESS_WRITE;
            if ((fn->arg_info[root].access & need) == 0u)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        }
    }
    uint8_t marked[NVMTL_AIR_SEM_MAX_METADATA];
    memset(marked, 0, sizeof marked);
    nv_sem_md_mark(mod, (int32_t)mod->air_entry_node, marked, 0u);
    nv_sem_md_mark(mod, (int32_t)mod->air_outputs_node, marked, 0u);
    nv_sem_md_mark(mod, (int32_t)mod->air_inputs_node, marked, 0u);
    for (uint32_t i = 0; i < mod->md_count; i++) {
        if (!marked[i])
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    }
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_block_allowed(uint32_t parent, uint32_t child)
{
    if (child == NVMTL_AIR_DECODE_BLOCKINFO_BLOCK_ID) return 1;
    if (parent == NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID)
        return child == NV_BLOCK_IDENTIFICATION || child == NV_BLOCK_MODULE ||
               child == NV_BLOCK_STRTAB || child == NV_BLOCK_SYMTAB;
    if (parent == NV_BLOCK_MODULE)
        return child == NV_BLOCK_PARAMATTR || child == NV_BLOCK_PARAMATTR_GROUP ||
               child == NV_BLOCK_TYPE || child == NV_BLOCK_CONSTANTS ||
               child == NV_BLOCK_METADATA || child == NV_BLOCK_FUNCTION ||
               child == NV_BLOCK_SYNC_SCOPE_NAMES;
    if (parent == NV_BLOCK_FUNCTION)
        return child == NV_BLOCK_CONSTANTS;
    return 0;
}

static int nv_sem_enter_block(nv_state_t *s, nv_ctx_t *child)
{
    nv_sem_state_t *sem = s->sem;
    switch (child->block_id) {
    case NV_BLOCK_IDENTIFICATION:
        /* Optional top-level LLVM identification block: at most one and only
         * ahead of the module/strtab blocks it describes. */
        if (sem->ident_seen || sem->module_seen || sem->strtab_seen ||
            sem->symtab_seen || sem->in_function)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        sem->ident_seen = 1;
        return NVMTL_AIR_DECODE_OK;
    case NV_BLOCK_SYMTAB:
        if (sem->symtab_seen || sem->in_function)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        sem->symtab_seen = 1;
        return NVMTL_AIR_DECODE_OK;
    case NV_BLOCK_SYNC_SCOPE_NAMES:
        if (sem->sync_scope_seen)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        sem->sync_scope_seen = 1;
        sem->sync_scope_count = 0u;
        return NVMTL_AIR_DECODE_OK;
    case NV_BLOCK_PARAMATTR_GROUP:
        if (sem->attr_group_block_seen) return NVMTL_AIR_DECODE_ERR_MALFORMED;
        sem->attr_group_block_seen = 1;
        sem->attr_group_count = 0u;
        sem->attr_group_records_seen = 0;
        return NVMTL_AIR_DECODE_OK;
    case NV_BLOCK_PARAMATTR:
        if (sem->attr_list_block_seen) return NVMTL_AIR_DECODE_ERR_MALFORMED;
        sem->attr_list_block_seen = 1;
        sem->attr_list_count = 0u;
        sem->attr_list_records_seen = 0;
        return NVMTL_AIR_DECODE_OK;
    case NV_BLOCK_MODULE:
        if (sem->module_seen) return NVMTL_AIR_DECODE_ERR_MALFORMED;
        sem->module_seen = 1;
        return NVMTL_AIR_DECODE_OK;
    case NV_BLOCK_FUNCTION: {
        if (sem->mod.func_count != 1u || sem->function_body_seen)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        sem->function_body_seen = 1;
        sem->in_function = 1;
        sem->module_value_count = sem->mod.value_count;
        const nvmtl_air_sem_function_t *fn = &sem->mod.functions[0];
        for (uint32_t i = 0; i < fn->param_count; i++) {
            if (sem->mod.value_count >= NVMTL_AIR_SEM_MAX_VALUES)
                return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
            nvmtl_air_sem_value_t v;
            memset(&v, 0, sizeof v);
            v.kind = NVMTL_AIR_SEM_VALUE_ARGUMENT;
            v.type_id = fn->param_types[i];
            v.index = i;
            sem->mod.values[sem->mod.value_count++] = v;
        }
        return NVMTL_AIR_DECODE_OK;
    }
    case NV_BLOCK_CONSTANTS:
        sem->current_const_type = NVMTL_AIR_SEM_NO_INDEX;
        return NVMTL_AIR_DECODE_OK;
    case NV_BLOCK_METADATA:
        if (sem->in_function || sem->pending_named)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        return NVMTL_AIR_DECODE_OK;
    case NV_BLOCK_TYPE:
        if (sem->mod.type_count != 0u)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        return NVMTL_AIR_DECODE_OK;
    case NV_BLOCK_STRTAB:
        if (sem->in_function) return NVMTL_AIR_DECODE_ERR_MALFORMED;
        return NVMTL_AIR_DECODE_OK;
    default:
        return NVMTL_AIR_DECODE_OK;
    }
}

static int nv_sem_exit_block(nv_state_t *s, nv_ctx_t *child)
{
    nv_sem_state_t *sem = s->sem;
    if (child->block_id == NV_BLOCK_FUNCTION) {
        nvmtl_air_sem_function_t *fn = &sem->mod.functions[0];
        if (fn->block_count != 1u) return NVMTL_AIR_DECODE_ERR_MALFORMED;
        if (!fn->has_return) return NVMTL_AIR_DECODE_ERR_MALFORMED;
        const uint32_t rt = fn->ret_type;
        if (rt >= sem->mod.type_count) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (sem->mod.types[rt].kind == NVMTL_AIR_SEM_TYPE_VOID) {
            if (!fn->return_void) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        } else {
            if (fn->return_void || fn->return_type_id != rt)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        }
        sem->mod.value_count = sem->module_value_count;
        sem->in_function = 0;
    } else if (child->block_id == NV_BLOCK_METADATA) {
        if (sem->pending_named) return NVMTL_AIR_DECODE_ERR_MALFORMED;
    } else if (child->block_id == NV_BLOCK_SYMTAB) {
        if (!sem->symtab_blob_seen) return NVMTL_AIR_DECODE_ERR_MALFORMED;
    } else if (child->block_id == NV_BLOCK_SYNC_SCOPE_NAMES) {
        if (sem->sync_scope_count == 0u) return NVMTL_AIR_DECODE_ERR_MALFORMED;
    } else if (child->block_id == NV_BLOCK_PARAMATTR_GROUP) {
        if (!sem->attr_group_records_seen) return NVMTL_AIR_DECODE_ERR_MALFORMED;
    } else if (child->block_id == NV_BLOCK_PARAMATTR) {
        if (!sem->attr_list_records_seen) return NVMTL_AIR_DECODE_ERR_MALFORMED;
    } else if (child->block_id == NV_BLOCK_TYPE) {
        if (sem->pending_struct_name)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        if (!sem->type_numentry_seen &&
            sem->mod.type_count != 0u)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (sem->type_numentry_seen &&
            sem->mod.type_count > sem->type_numentry)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (!sem->type_deferred && sem->type_numentry_seen &&
            sem->mod.type_count != sem->type_numentry)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        for (uint32_t i = 0; i < sem->mod.type_count; i++) {
            const nvmtl_air_sem_type_t *t = &sem->mod.types[i];
            if (t->kind == NVMTL_AIR_SEM_TYPE_POINTER &&
                t->pointee_type != NVMTL_AIR_SEM_NO_INDEX &&
                t->pointee_type >= sem->mod.type_count)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        }
    }
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_add_const(nv_state_t *s, uint32_t kind, uint32_t type_id,
                            uint32_t bit_width, uint64_t bits, int64_t signed_value)
{
    nv_sem_state_t *sem = s->sem;
    if (sem->mod.const_count >= NVMTL_AIR_SEM_MAX_CONSTANTS ||
        sem->mod.value_count >= NVMTL_AIR_SEM_MAX_VALUES)
        return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    const uint32_t ci = sem->mod.const_count++;
    nvmtl_air_sem_const_t *c = &sem->mod.constants[ci];
    memset(c, 0, sizeof *c);
    c->kind = kind;
    c->type_id = type_id;
    c->bit_width = bit_width;
    c->value_id = sem->mod.value_count;
    c->bits = bits;
    c->signed_value = signed_value;
    nvmtl_air_sem_value_t v;
    memset(&v, 0, sizeof v);
    v.kind = NVMTL_AIR_SEM_VALUE_CONSTANT;
    v.type_id = type_id;
    v.index = ci;
    sem->mod.values[sem->mod.value_count++] = v;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_module_record(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (!sem->module_seen)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    switch (rec->code) {
    case NV_MODULE_CODE_VERSION:
        if (rec->count != 1u || rec->payload_kind == NV_PAYLOAD_BLOB)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (sem->mod.has_version)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (rec->ops[0] != 2u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_VERSION,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        sem->mod.version = 2u;
        sem->mod.has_version = 1;
        return NVMTL_AIR_DECODE_OK;
    case NV_MODULE_CODE_TRIPLE:
        if (sem->mod.has_triple)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        {
            int rc = nv_sem_chars_to_buf(rec, 0u, sem->mod.triple,
                                         sizeof sem->mod.triple);
            if (rc) return nv_sem_fail(s, rc, NV_BLOCK_MODULE, rec->code, bit_off);
        }
        sem->mod.has_triple = 1;
        return NVMTL_AIR_DECODE_OK;
    case NV_MODULE_CODE_DATALAYOUT:
        if (sem->mod.has_datalayout)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        {
            int rc = nv_sem_chars_to_buf(rec, 0u, sem->mod.datalayout,
                                         sizeof sem->mod.datalayout);
            if (rc) return nv_sem_fail(s, rc, NV_BLOCK_MODULE, rec->code, bit_off);
        }
        sem->mod.has_datalayout = 1;
        return NVMTL_AIR_DECODE_OK;
    case NV_MODULE_CODE_FUNCTION: {
        if (sem->mod.func_count >= NVMTL_AIR_SEM_MAX_FUNCTIONS)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (rec->count < 10u || rec->payload_kind == NV_PAYLOAD_BLOB)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (rec->ops[0] > UINT32_MAX || rec->ops[1] > UINT32_MAX ||
            rec->ops[1] == 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (rec->ops[2] > UINT32_MAX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        const uint32_t ty = (uint32_t)rec->ops[2];
        if (ty >= sem->mod.type_count ||
            sem->mod.types[ty].kind != NVMTL_AIR_SEM_TYPE_FUNCTION)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (sem->mod.types[ty].param_count > NVMTL_AIR_SEM_MAX_PARAMS)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (rec->ops[3] != 0u || rec->ops[4] != 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (rec->ops[5] != NVMTL_AIR_SEM_LINK_EXTERNAL &&
            rec->ops[5] != NVMTL_AIR_SEM_LINK_INTERNAL)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (rec->ops[6] > UINT32_MAX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        sem->func_attr_id = (uint32_t)rec->ops[6];
        sem->func_attr_id_seen = 1;
        for (uint32_t i = 7u; i < rec->count; i++) {
            if (rec->ops[i] != 0u)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_MODULE, rec->code, bit_off);
        }
        if (sem->mod.value_count >= NVMTL_AIR_SEM_MAX_VALUES)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        const uint32_t fi = sem->mod.func_count++;
        nvmtl_air_sem_function_t *fn = &sem->mod.functions[fi];
        memset(fn, 0, sizeof *fn);
        fn->value_id = sem->mod.value_count;
        fn->type_id = ty;
        fn->linkage = (uint32_t)rec->ops[5];
        fn->ret_type = sem->mod.types[ty].ret_type;
        fn->param_count = sem->mod.types[ty].param_count;
        for (uint32_t i = 0; i < fn->param_count; i++)
            fn->param_types[i] = sem->mod.types[ty].param_types[i];
        fn->return_value_id = NVMTL_AIR_SEM_NO_INDEX;
        fn->return_const_index = NVMTL_AIR_SEM_NO_INDEX;
        nvmtl_air_sem_value_t v;
        memset(&v, 0, sizeof v);
        v.kind = NVMTL_AIR_SEM_VALUE_FUNCTION;
        v.type_id = ty;
        v.index = fi;
        sem->mod.values[sem->mod.value_count++] = v;
        sem->func_name_offset = (uint32_t)rec->ops[0];
        sem->func_name_size = (uint32_t)rec->ops[1];
        return NVMTL_AIR_DECODE_OK;
    }
    default:
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    }
}

static int nv_sem_type_record(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (rec->payload_kind == NV_PAYLOAD_BLOB)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_TYPE, rec->code, bit_off);
    if (rec->code == NV_TYPE_CODE_NUMENTRY) {
        if (rec->count != 1u || sem->type_numentry_seen ||
            sem->mod.type_count != 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        if (rec->ops[0] > NVMTL_AIR_SEM_MAX_TYPES)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        sem->type_numentry_seen = 1;
        sem->type_numentry = (uint32_t)rec->ops[0];
        return NVMTL_AIR_DECODE_OK;
    }
    if (rec->code == NV_TYPE_CODE_STRUCT_NAME) {
        if (sem->pending_struct_name || rec->count == 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        if (rec->count > NVMTL_AIR_SEM_MAX_STRUCT_NAME)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        for (uint32_t i = 0; i < rec->count; i++) {
            const uint64_t c = rec->ops[i];
            if (c < 0x20u || c > 0x7eu)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                   NV_BLOCK_TYPE, rec->code, bit_off);
        }
        sem->pending_struct_name = 1;
        sem->pending_struct_name_len = rec->count;
        return NVMTL_AIR_DECODE_OK;
    }
    if (sem->pending_struct_name &&
        rec->code != NV_TYPE_CODE_STRUCT_NAMED &&
        rec->code != NV_TYPE_CODE_OPAQUE)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_TYPE, rec->code, bit_off);
    if (sem->mod.type_count >= NVMTL_AIR_SEM_MAX_TYPES)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_TYPE, rec->code, bit_off);
    const uint32_t cur_type = sem->mod.type_count;
    nvmtl_air_sem_type_t t;
    memset(&t, 0, sizeof t);
    t.pointee_type = NVMTL_AIR_SEM_NO_INDEX;
    switch (rec->code) {
    case NV_TYPE_CODE_VOID:
        if (rec->count != 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        t.kind = NVMTL_AIR_SEM_TYPE_VOID;
        break;
    case NV_TYPE_CODE_INTEGER:
        if (rec->count != 1u || rec->ops[0] == 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        if (rec->ops[0] > 64u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        if ((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS) &&
            rec->ops[0] != 32u && rec->ops[0] != 64u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        if ((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR) &&
            !nv_sem_text_int_width_ok((uint32_t)rec->ops[0]))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        t.kind = NVMTL_AIR_SEM_TYPE_INTEGER;
        t.int_bits = (uint32_t)rec->ops[0];
        break;
    case NV_TYPE_CODE_FLOAT:
        if (rec->count != 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR))
            nv_sem_defer_type(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                              rec->code, bit_off);
        t.kind = NVMTL_AIR_SEM_TYPE_FLOAT;
        t.float_bits = 32u;
        break;
    case NV_TYPE_CODE_HALF:
        if (rec->count != 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        nv_sem_defer_type(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                          rec->code, bit_off);
        t.kind = NVMTL_AIR_SEM_TYPE_HALF;
        break;
    case NV_TYPE_CODE_LABEL:
        if (rec->count != 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        nv_sem_defer_type(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                          rec->code, bit_off);
        t.kind = NVMTL_AIR_SEM_TYPE_LABEL;
        break;
    case NV_TYPE_CODE_METADATA:
        if (rec->count != 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        nv_sem_defer_type(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                          rec->code, bit_off);
        t.kind = NVMTL_AIR_SEM_TYPE_METADATA;
        break;
    case NV_TYPE_CODE_OPAQUE:
        if (rec->count != 1u || rec->ops[0] != 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        nv_sem_defer_type(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                          rec->code, bit_off);
        t.kind = NVMTL_AIR_SEM_TYPE_OPAQUE;
        if (sem->pending_struct_name) {
            t.is_named = 1u;
            sem->pending_struct_name = 0;
        }
        break;
    case NV_TYPE_CODE_POINTER:
        /* Legacy typed pointer: [pointee type id, explicit address space].
         * Backward pointees are usual; a forward pointee is legal because the
         * pointer value type has fixed size and breaks value recursion. */
        if (rec->count != 2u || rec->ops[1] > UINT32_MAX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        if (rec->ops[0] > UINT32_MAX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        {
            const uint32_t pointee = (uint32_t)rec->ops[0];
            if (pointee == cur_type)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_TYPE, rec->code, bit_off);
            if (pointee > cur_type) {
                if (!sem->type_numentry_seen || pointee >= sem->type_numentry ||
                    pointee >= NVMTL_AIR_SEM_MAX_TYPES)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                       NV_BLOCK_TYPE, rec->code, bit_off);
            } else {
                const uint32_t pk = sem->mod.types[pointee].kind;
                if (pk == NVMTL_AIR_SEM_TYPE_LABEL ||
                    pk == NVMTL_AIR_SEM_TYPE_METADATA)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                       NV_BLOCK_TYPE, rec->code, bit_off);
            }
            if ((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS) &&
                rec->ops[1] != 1u)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_TYPE, rec->code, bit_off);
            t.kind = NVMTL_AIR_SEM_TYPE_POINTER;
            t.addrspace = (uint32_t)rec->ops[1];
            t.pointee_type = pointee;
            t.elem_type = pointee;
        }
        break;
    case NV_TYPE_CODE_ARRAY:
        if (rec->count != 2u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        if (rec->ops[0] > NVMTL_AIR_SEM_MAX_ARRAY_ELEMENTS)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        if (rec->ops[1] > UINT32_MAX ||
            (uint32_t)rec->ops[1] >= cur_type)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        {
            const uint32_t ety = (uint32_t)rec->ops[1];
            if (!nv_sem_type_kind_is_value(sem->mod.types[ety].kind))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_TYPE, rec->code, bit_off);
            t.kind = NVMTL_AIR_SEM_TYPE_ARRAY;
            t.elem_type = ety;
            t.array_len = rec->ops[0];
        }
        break;
    case NV_TYPE_CODE_VECTOR: {
        if (rec->count != 2u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        if (rec->ops[0] == 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        if (rec->ops[0] > NVMTL_AIR_SEM_MAX_VEC_LANES)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        if (rec->ops[1] > UINT32_MAX ||
            (uint32_t)rec->ops[1] >= cur_type)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        const uint32_t ety = (uint32_t)rec->ops[1];
        const nvmtl_air_sem_type_t *et = &sem->mod.types[ety];
        int vec_defer = 0;
        if (et->kind == NVMTL_AIR_SEM_TYPE_HALF) {
            vec_defer = 1;
        } else if (et->kind != NVMTL_AIR_SEM_TYPE_FLOAT &&
                   et->kind != NVMTL_AIR_SEM_TYPE_INTEGER) {
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        }
        if (et->kind == NVMTL_AIR_SEM_TYPE_FLOAT && et->float_bits != 32u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        if (et->kind == NVMTL_AIR_SEM_TYPE_INTEGER &&
            !nv_sem_text_int_width_ok(et->int_bits))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        if (vec_defer || !(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR))
            nv_sem_defer_type(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                              rec->code, bit_off);
        t.kind = NVMTL_AIR_SEM_TYPE_VECTOR;
        t.elem_type = ety;
        t.elem_count = (uint32_t)rec->ops[0];
        break;
    }
    case NV_TYPE_CODE_OPAQUE_POINTER:
        if (rec->count != 1u || rec->ops[0] > UINT32_MAX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        if ((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS) &&
            rec->ops[0] != 1u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        t.kind = NVMTL_AIR_SEM_TYPE_POINTER;
        t.addrspace = (uint32_t)rec->ops[0];
        t.pointee_type = NVMTL_AIR_SEM_NO_INDEX;
        t.elem_type = NVMTL_AIR_SEM_NO_INDEX;
        break;
    case NV_TYPE_CODE_STRUCT_ANON:
    case NV_TYPE_CODE_STRUCT_NAMED: {
        if (rec->count < 1u || rec->ops[0] > 1u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        const uint32_t fields = rec->count - 1u;
        if (fields > NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        for (uint32_t i = 0; i < fields; i++) {
            if (rec->ops[1u + i] > UINT32_MAX ||
                (uint32_t)rec->ops[1u + i] >= cur_type)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_TYPE, rec->code, bit_off);
            const uint32_t fty = (uint32_t)rec->ops[1u + i];
            if (!nv_sem_type_kind_is_value(sem->mod.types[fty].kind))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_TYPE, rec->code, bit_off);
            t.field_types[i] = fty;
        }
        t.kind = NVMTL_AIR_SEM_TYPE_STRUCT;
        t.is_packed = (uint32_t)rec->ops[0];
        t.field_count = fields;
        if (rec->code == NV_TYPE_CODE_STRUCT_NAMED) {
            t.is_named = 1u;
            sem->pending_struct_name = 0;
        }
        break;
    }
    case NV_TYPE_CODE_FUNCTION: {
        if (rec->count < 2u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        if (rec->ops[0] != 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        if (rec->ops[1] > UINT32_MAX || (uint32_t)rec->ops[1] >= cur_type)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        const uint32_t pcount = rec->count - 2u;
        if (pcount > NVMTL_AIR_SEM_MAX_TYPE_PARAMS)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        const uint32_t rty = (uint32_t)rec->ops[1];
        const uint32_t rk = sem->mod.types[rty].kind;
        if (rk == NVMTL_AIR_SEM_TYPE_FUNCTION ||
            (rk != NVMTL_AIR_SEM_TYPE_VOID && !nv_sem_type_kind_is_value(rk)))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        t.kind = NVMTL_AIR_SEM_TYPE_FUNCTION;
        t.ret_type = rty;
        t.param_count = pcount;
        for (uint32_t i = 0; i < pcount; i++) {
            if (rec->ops[2u + i] > UINT32_MAX ||
                (uint32_t)rec->ops[2u + i] >= cur_type)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_TYPE, rec->code, bit_off);
            const uint32_t pty = (uint32_t)rec->ops[2u + i];
            const uint32_t pk = sem->mod.types[pty].kind;
            if (pk == NVMTL_AIR_SEM_TYPE_VOID || pk == NVMTL_AIR_SEM_TYPE_FUNCTION)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_TYPE, rec->code, bit_off);
            if (!nv_sem_type_kind_is_value(pk))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_TYPE, rec->code, bit_off);
            t.param_types[i] = pty;
        }
        break;
    }
    default:
        if (rec->code >= 1u && rec->code <= 26u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           NV_BLOCK_TYPE, rec->code, bit_off);
    }
    sem->mod.types[sem->mod.type_count++] = t;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_const_record(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (rec->payload_kind == NV_PAYLOAD_BLOB)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_CONSTANTS, rec->code, bit_off);
    int rc;
    switch (rec->code) {
    case NV_CST_CODE_SETTYPE:
        if (rec->count != 1u || rec->ops[0] > UINT32_MAX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        {
            const uint32_t tid = (uint32_t)rec->ops[0];
            if (tid >= sem->mod.type_count)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_CONSTANTS, rec->code, bit_off);
            const uint32_t k = sem->mod.types[tid].kind;
            if (k != NVMTL_AIR_SEM_TYPE_INTEGER && k != NVMTL_AIR_SEM_TYPE_POINTER &&
                !((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR) &&
                  (k == NVMTL_AIR_SEM_TYPE_FLOAT || k == NVMTL_AIR_SEM_TYPE_VECTOR)) &&
                !((sem->flags & (NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                                 NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO)) &&
                  k == NVMTL_AIR_SEM_TYPE_STRUCT))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_CONSTANTS, rec->code, bit_off);
            sem->current_const_type = tid;
        }
        return NVMTL_AIR_DECODE_OK;
    case NV_CST_CODE_INTEGER: {
        if (rec->count != 1u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        if (sem->current_const_type == NVMTL_AIR_SEM_NO_INDEX ||
            sem->current_const_type >= sem->mod.type_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        const nvmtl_air_sem_type_t *t = &sem->mod.types[sem->current_const_type];
        if (t->kind != NVMTL_AIR_SEM_TYPE_INTEGER)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        const uint32_t width = t->int_bits;
        const int64_t sval = nv_sem_decode_signed(rec->ops[0]);
        if (width < 64u) {
            const int64_t minv = -(int64_t)((uint64_t)1u << (width - 1u));
            const int64_t maxv = (int64_t)(((uint64_t)1u << (width - 1u)) - 1u);
            if (sval < minv || sval > maxv)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                   NV_BLOCK_CONSTANTS, rec->code, bit_off);
        }
        const uint64_t mask = (width == 64u) ? UINT64_MAX
                              : (((uint64_t)1u << width) - 1u);
        const uint64_t bits = ((uint64_t)sval) & mask;
        rc = nv_sem_add_const(s, NVMTL_AIR_SEM_CONST_INTEGER,
                              sem->current_const_type, width, bits, sval);
        if (rc) return nv_sem_fail(s, rc, NV_BLOCK_CONSTANTS, rec->code, bit_off);
        return NVMTL_AIR_DECODE_OK;
    }
    case NV_CST_CODE_NULL: {
        if (rec->count != 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        if (sem->current_const_type == NVMTL_AIR_SEM_NO_INDEX ||
            sem->current_const_type >= sem->mod.type_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        const nvmtl_air_sem_type_t *t = &sem->mod.types[sem->current_const_type];
        if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
            if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_CONSTANTS, rec->code, bit_off);
            const uint32_t width = nv_sem_type_bit_width(&sem->mod, sem->current_const_type);
            if (width == 0u)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_CONSTANTS, rec->code, bit_off);
            rc = nv_sem_add_const(s, NVMTL_AIR_SEM_CONST_NULL,
                                  sem->current_const_type, width, 0u, 0);
            if (rc) return nv_sem_fail(s, rc, NV_BLOCK_CONSTANTS, rec->code, bit_off);
            return NVMTL_AIR_DECODE_OK;
        }
        if (t->kind != NVMTL_AIR_SEM_TYPE_INTEGER &&
            t->kind != NVMTL_AIR_SEM_TYPE_POINTER)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        const uint32_t width = (t->kind == NVMTL_AIR_SEM_TYPE_INTEGER) ? t->int_bits : 0u;
        rc = nv_sem_add_const(s, NVMTL_AIR_SEM_CONST_NULL,
                              sem->current_const_type, width, 0u, 0);
        if (rc) return nv_sem_fail(s, rc, NV_BLOCK_CONSTANTS, rec->code, bit_off);
        return NVMTL_AIR_DECODE_OK;
    }
    case NV_CST_CODE_UNDEF: {
        if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR) ||
            !(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        if (rec->count != 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        if (sem->current_const_type == NVMTL_AIR_SEM_NO_INDEX ||
            sem->current_const_type >= sem->mod.type_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        if (!nv_sem_type_is_struct2vec4f32(&sem->mod, sem->current_const_type))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        const uint32_t width = nv_sem_type_bit_width(&sem->mod, sem->current_const_type);
        if (width != 256u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        rc = nv_sem_add_const(s, NVMTL_AIR_SEM_CONST_UNDEF,
                              sem->current_const_type, width, 0u, 0);
        if (rc) return nv_sem_fail(s, rc, NV_BLOCK_CONSTANTS, rec->code, bit_off);
        return NVMTL_AIR_DECODE_OK;
    }
    case NV_CST_CODE_FLOAT: {
        if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        if (rec->count != 1u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        if (sem->current_const_type == NVMTL_AIR_SEM_NO_INDEX ||
            sem->current_const_type >= sem->mod.type_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        const nvmtl_air_sem_type_t *t = &sem->mod.types[sem->current_const_type];
        if (t->kind != NVMTL_AIR_SEM_TYPE_FLOAT || t->float_bits != 32u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        if (rec->ops[0] > 0xFFFFFFFFull)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        rc = nv_sem_add_const(s, NVMTL_AIR_SEM_CONST_FLOAT,
                              sem->current_const_type, 32u,
                              (uint64_t)(uint32_t)rec->ops[0], 0);
        if (rc) return nv_sem_fail(s, rc, NV_BLOCK_CONSTANTS, rec->code, bit_off);
        return NVMTL_AIR_DECODE_OK;
    }
    case NV_CST_CODE_AGGREGATE: {
        if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        if (sem->current_const_type == NVMTL_AIR_SEM_NO_INDEX ||
            sem->current_const_type >= sem->mod.type_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        const nvmtl_air_sem_type_t *t = &sem->mod.types[sem->current_const_type];
        if (t->kind != NVMTL_AIR_SEM_TYPE_VECTOR)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        if (rec->count != t->elem_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        if (t->elem_type >= sem->mod.type_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        const nvmtl_air_sem_type_t *et = &sem->mod.types[t->elem_type];
        uint64_t elem_bits[NVMTL_AIR_SEM_MAX_VEC_LANES];
        memset(elem_bits, 0, sizeof elem_bits);
        for (uint32_t i = 0; i < t->elem_count; i++) {
            /* LLVM bitcode CONSTANTS_BLOCK aggregate operands are absolute
             * module/function value IDs (unlike version-1 instruction operands
             * such as RET, which are relative). */
            const uint64_t abs_id = rec->ops[i];
            if (abs_id >= (uint64_t)sem->mod.value_count)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_CONSTANTS, rec->code, bit_off);
            const uint32_t val_id = (uint32_t)abs_id;
            const nvmtl_air_sem_value_t *v = &sem->mod.values[val_id];
            if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
                v->index >= sem->mod.const_count)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_CONSTANTS, rec->code, bit_off);
            const nvmtl_air_sem_const_t *ec = &sem->mod.constants[v->index];
            if (ec->type_id != t->elem_type)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_CONSTANTS, rec->code, bit_off);
            if (et->kind == NVMTL_AIR_SEM_TYPE_FLOAT) {
                if (ec->kind != NVMTL_AIR_SEM_CONST_FLOAT || ec->bit_width != 32u)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                       NV_BLOCK_CONSTANTS, rec->code, bit_off);
                elem_bits[i] = ec->bits & 0xFFFFFFFFull;
            } else {
                if (ec->kind != NVMTL_AIR_SEM_CONST_INTEGER &&
                    ec->kind != NVMTL_AIR_SEM_CONST_NULL)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                       NV_BLOCK_CONSTANTS, rec->code, bit_off);
                elem_bits[i] = ec->bits;
            }
        }
        const uint32_t width = nv_sem_type_bit_width(&sem->mod, sem->current_const_type);
        if (width == 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        rc = nv_sem_add_const(s, NVMTL_AIR_SEM_CONST_VECTOR,
                              sem->current_const_type, width, 0u, 0);
        if (rc) return nv_sem_fail(s, rc, NV_BLOCK_CONSTANTS, rec->code, bit_off);
        nvmtl_air_sem_const_t *out = &sem->mod.constants[sem->mod.const_count - 1u];
        out->elem_type = t->elem_type;
        out->elem_count = t->elem_count;
        memcpy(out->elem_bits, elem_bits, sizeof elem_bits);
        return NVMTL_AIR_DECODE_OK;
    }
    case NV_CST_CODE_DATA: {
        /* CST_CODE_DATA (record code 22) encodes a ConstantDataSequential vector:
         * one raw operand per element, zero-extended to 64 bits, in element order.
         * A vector of i8/i16/i32/f32 elements uses one operand per lane; i64/f64
         * one 64-bit operand per lane. Other aggregate DATA uses (arrays, strings)
         * are outside the supported vector-only type subset. */
        if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        if (sem->current_const_type == NVMTL_AIR_SEM_NO_INDEX ||
            sem->current_const_type >= sem->mod.type_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        const nvmtl_air_sem_type_t *t = &sem->mod.types[sem->current_const_type];
        if (t->kind != NVMTL_AIR_SEM_TYPE_VECTOR)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        if (rec->count != t->elem_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        if (t->elem_type >= sem->mod.type_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        const nvmtl_air_sem_type_t *et = &sem->mod.types[t->elem_type];
        uint64_t elem_bits[NVMTL_AIR_SEM_MAX_VEC_LANES];
        memset(elem_bits, 0, sizeof elem_bits);
        for (uint32_t i = 0; i < t->elem_count; i++) {
            const uint64_t raw = rec->ops[i];
            if (et->kind == NVMTL_AIR_SEM_TYPE_FLOAT) {
                if (et->float_bits != 32u || raw > 0xFFFFFFFFull)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                       NV_BLOCK_CONSTANTS, rec->code, bit_off);
                elem_bits[i] = raw;
            } else {
                const uint32_t width = et->int_bits;
                if (width == 0u || width > 64u)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                       NV_BLOCK_CONSTANTS, rec->code, bit_off);
                const uint64_t mask = (width == 64u) ? UINT64_MAX
                                      : (((uint64_t)1u << width) - 1u);
                if (raw > mask)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                       NV_BLOCK_CONSTANTS, rec->code, bit_off);
                elem_bits[i] = raw;
            }
        }
        const uint32_t width = nv_sem_type_bit_width(&sem->mod, sem->current_const_type);
        if (width == 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        rc = nv_sem_add_const(s, NVMTL_AIR_SEM_CONST_VECTOR,
                              sem->current_const_type, width, 0u, 0);
        if (rc) return nv_sem_fail(s, rc, NV_BLOCK_CONSTANTS, rec->code, bit_off);
        nvmtl_air_sem_const_t *out = &sem->mod.constants[sem->mod.const_count - 1u];
        out->elem_type = t->elem_type;
        out->elem_count = t->elem_count;
        memcpy(out->elem_bits, elem_bits, sizeof elem_bits);
        return NVMTL_AIR_DECODE_OK;
    }
    default:
        if (rec->code >= 1u && rec->code <= 33u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           NV_BLOCK_CONSTANTS, rec->code, bit_off);
    }
}

static int nv_sem_function_record(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (!sem->in_function || sem->mod.func_count != 1u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    nvmtl_air_sem_function_t *fn = &sem->mod.functions[0];
    if (rec->payload_kind == NV_PAYLOAD_BLOB)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if ((sem->flags & (NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS |
                       NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO)) && fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    switch (rec->code) {
    case NV_FUNC_CODE_DECLAREBLOCKS:
        if (rec->count != 1u || fn->block_count != 0u || rec->ops[0] == 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (rec->ops[0] != 1u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        fn->block_count = 1u;
        return NVMTL_AIR_DECODE_OK;
    case NV_FUNC_CODE_INST_BINOP:
    case NV_FUNC_CODE_INST_STORE:
        if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        return rec->code == NV_FUNC_CODE_INST_BINOP
                   ? nv_sem_inst_binop(s, rec, bit_off)
                   : nv_sem_inst_store(s, rec, bit_off);
    case NV_FUNC_CODE_INST_INSERTVAL:
        if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO) ||
            !(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        return nv_sem_inst_insertvalue(s, rec, bit_off);
    case NV_FUNC_CODE_INST_CAST:
    case NV_FUNC_CODE_INST_LOAD:
    case NV_FUNC_CODE_INST_GEP:
        if (!(sem->flags & (NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS |
                            NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO)))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if ((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO) &&
            !(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        switch (rec->code) {
        case NV_FUNC_CODE_INST_CAST:  return nv_sem_inst_cast(s, rec, bit_off);
        case NV_FUNC_CODE_INST_LOAD:  return nv_sem_inst_load(s, rec, bit_off);
        default:                      return nv_sem_inst_gep(s, rec, bit_off);
        }
    case NV_FUNC_CODE_INST_RET: {
        if (fn->block_count != 1u || fn->has_return)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (fn->ret_type >= sem->mod.type_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const uint32_t rt = fn->ret_type;
        const uint32_t rk = sem->mod.types[rt].kind;
        if (rec->count == 0u) {
            if (rk != NVMTL_AIR_SEM_TYPE_VOID)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
            fn->has_return = 1;
            fn->return_void = 1;
            fn->return_type_id = rt;
            fn->return_value_id = NVMTL_AIR_SEM_NO_INDEX;
            fn->return_const_index = NVMTL_AIR_SEM_NO_INDEX;
            return NVMTL_AIR_DECODE_OK;
        }
        if (rec->count != 1u || rk == NVMTL_AIR_SEM_TYPE_VOID)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const uint64_t inst_num = sem->mod.value_count;
        const uint64_t rel = rec->ops[0];
        if (rel == 0u || rel > inst_num)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const uint32_t val_id = (uint32_t)(inst_num - rel);
        if (val_id >= sem->mod.value_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const nvmtl_air_sem_value_t *v = &sem->mod.values[val_id];
        if (v->kind == NVMTL_AIR_SEM_VALUE_NONE || v->type_id != rt)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (v->kind == NVMTL_AIR_SEM_VALUE_CONSTANT) {
            if (v->index >= sem->mod.const_count)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
            fn->return_const_index = v->index;
            fn->return_bits = sem->mod.constants[v->index].bits;
            fn->return_signed = sem->mod.constants[v->index].signed_value;
        } else if (v->kind == NVMTL_AIR_SEM_VALUE_ARGUMENT) {
            fn->return_const_index = NVMTL_AIR_SEM_NO_INDEX;
            fn->return_bits = 0u;
            fn->return_signed = 0;
        } else if (v->kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION &&
                   (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO)) {
            if (v->index >= fn->inst_count)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
            fn->return_const_index = NVMTL_AIR_SEM_NO_INDEX;
            fn->return_bits = 0u;
            fn->return_signed = 0;
        } else {
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        }
        fn->has_return = 1;
        fn->return_void = 0;
        fn->return_type_id = v->type_id;
        fn->return_value_id = val_id;
        return NVMTL_AIR_DECODE_OK;
    }
    default:
        if (rec->code >= 2u && rec->code <= 65u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
}

/* Preserve the pinned 2C/FLOAT_VECTOR metadata-record cap (Item 303 regression);
 * two-buffer Item 319 fixtures need up to 64 records for canonical descriptors. */
#define NV_SEM_LEGACY_MAX_METADATA 32u

static int nv_sem_add_md(nv_state_t *s, const nvmtl_air_sem_md_t *md)
{
    nv_sem_state_t *sem = s->sem;
    if (sem->mod.md_count >= NVMTL_AIR_SEM_MAX_METADATA)
        return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS) &&
        sem->mod.md_count >= NV_SEM_LEGACY_MAX_METADATA)
        return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    sem->mod.metadata[sem->mod.md_count++] = *md;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_metadata_record(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (sem->pending_named && rec->code != NV_MD_CODE_NAMED_NODE)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    if (sem->in_function)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    int rc;
    nvmtl_air_sem_md_t md;
    memset(&md, 0, sizeof md);
    switch (rec->code) {
    case NV_MD_CODE_STRING_OLD:
        if (rec->payload_kind == NV_PAYLOAD_BLOB || rec->count >= NVMTL_AIR_SEM_MAX_STRING)
            return nv_sem_fail(s, rec->payload_kind == NV_PAYLOAD_BLOB
                                  ? NVMTL_AIR_DECODE_ERR_MALFORMED
                                  : NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        for (uint32_t i = 0; i < rec->count; i++) {
            const uint64_t c = rec->ops[i];
            if (c == 0u || c > 0x7fu)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                   NV_BLOCK_METADATA, rec->code, bit_off);
            md.string[i] = (char)c;
        }
        md.string[rec->count] = 0;
        if (strstr(md.string, "air.simdgroup_matrix_8x8") != NULL)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        md.kind = NVMTL_AIR_SEM_MD_STRING;
        rc = nv_sem_add_md(s, &md);
        if (rc) return nv_sem_fail(s, rc, NV_BLOCK_METADATA, rec->code, bit_off);
        return NVMTL_AIR_DECODE_OK;
    case NV_MD_CODE_VALUE: {
        if (rec->payload_kind == NV_PAYLOAD_BLOB || rec->count != 2u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        if (rec->ops[0] > UINT32_MAX || rec->ops[1] > UINT32_MAX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        const uint32_t tyid = (uint32_t)rec->ops[0];
        const uint32_t vid = (uint32_t)rec->ops[1];
        if (tyid >= sem->mod.type_count || vid >= sem->mod.value_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        const nvmtl_air_sem_value_t *v = &sem->mod.values[vid];
        if (v->kind == NVMTL_AIR_SEM_VALUE_NONE)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        if (v->kind == NVMTL_AIR_SEM_VALUE_FUNCTION) {
            const uint32_t tk = sem->mod.types[tyid].kind;
            if (tk != NVMTL_AIR_SEM_TYPE_FUNCTION && tk != NVMTL_AIR_SEM_TYPE_POINTER)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_METADATA, rec->code, bit_off);
        } else if (v->type_id != tyid) {
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        }
        md.kind = NVMTL_AIR_SEM_MD_VALUE;
        md.value_type_id = tyid;
        md.value_id = vid;
        rc = nv_sem_add_md(s, &md);
        if (rc) return nv_sem_fail(s, rc, NV_BLOCK_METADATA, rec->code, bit_off);
        return NVMTL_AIR_DECODE_OK;
    }
    case NV_MD_CODE_NODE:
        if (rec->payload_kind == NV_PAYLOAD_BLOB)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        if (rec->count > NVMTL_AIR_SEM_MAX_MD_OPERANDS)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        md.kind = NVMTL_AIR_SEM_MD_NODE;
        md.operand_count = rec->count;
        for (uint32_t i = 0; i < rec->count; i++) {
            const uint64_t op = rec->ops[i];
            if (op == 0u) {
                md.operands[i] = -1;
            } else {
                if (op > (uint64_t)INT32_MAX + 1u)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                       NV_BLOCK_METADATA, rec->code, bit_off);
                md.operands[i] = (int32_t)(op - 1u);
            }
        }
        rc = nv_sem_add_md(s, &md);
        if (rc) return nv_sem_fail(s, rc, NV_BLOCK_METADATA, rec->code, bit_off);
        return NVMTL_AIR_DECODE_OK;
    case NV_MD_CODE_NAME: {
        if (rec->payload_kind == NV_PAYLOAD_BLOB || sem->pending_named ||
            sem->named_seen)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        char name[16];
        rc = nv_sem_chars_to_buf(rec, 0u, name, sizeof name);
        if (rc) return nv_sem_fail(s, rc, NV_BLOCK_METADATA, rec->code, bit_off);
        uint32_t stage;
        if (strcmp(name, "air.kernel") == 0) stage = NVMTL_AIR_SEM_STAGE_KERNEL;
        else if (strcmp(name, "air.vertex") == 0) stage = NVMTL_AIR_SEM_STAGE_VERTEX;
        else if (strcmp(name, "air.fragment") == 0) stage = NVMTL_AIR_SEM_STAGE_FRAGMENT;
        else return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                NV_BLOCK_METADATA, rec->code, bit_off);
        sem->pending_named = 1;
        sem->named_stage = stage;
        memcpy(sem->named_name, name, sizeof sem->named_name);
        return NVMTL_AIR_DECODE_OK;
    }
    case NV_MD_CODE_NAMED_NODE:
        if (!sem->pending_named)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        if (rec->payload_kind == NV_PAYLOAD_BLOB || rec->count != 1u ||
            rec->ops[0] > UINT32_MAX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        sem->pending_named = 0;
        sem->named_seen = 1;
        sem->named_ref = (uint32_t)rec->ops[0];
        return NVMTL_AIR_DECODE_OK;
    default:
        if (rec->code >= 1u && rec->code <= 49u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    }
}

/* LLVM IDENTIFICATION_BLOCK (id 13): informational producer string and format
 * epoch only. It is parsed and bounds-checked top-level metadata, never an IR
 * construct, so nothing here is emitted into the canonical module text. */
static int nv_sem_ident_record(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    switch (rec->code) {
    case NV_IDENT_CODE_STRING:
        if (sem->ident_string_seen || rec->payload_kind == NV_PAYLOAD_BLOB)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_IDENTIFICATION, rec->code, bit_off);
        for (uint32_t i = 0; i < rec->count; i++) {
            const uint64_t c = rec->ops[i];
            if (c == 0u || c > 0x7fu)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                   NV_BLOCK_IDENTIFICATION, rec->code, bit_off);
        }
        sem->ident_string_seen = 1;
        return NVMTL_AIR_DECODE_OK;
    case NV_IDENT_CODE_EPOCH:
        if (sem->ident_epoch_seen || rec->count != 1u ||
            rec->payload_kind != NV_PAYLOAD_NONE)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_IDENTIFICATION, rec->code, bit_off);
        if (rec->ops[0] != 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_VERSION,
                               NV_BLOCK_IDENTIFICATION, rec->code, bit_off);
        sem->ident_epoch_seen = 1;
        return NVMTL_AIR_DECODE_OK;
    default:
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           NV_BLOCK_IDENTIFICATION, rec->code, bit_off);
    }
}

/* LLVM SYMTAB_BLOCK (id 25): one opaque, bounded SYMTAB_BLOB record. The
 * blob's internal symbol table layout is not interpreted here and never
 * affects the canonical module text; only the spec record/payload and
 * single-block/single-record boundaries are enforced. */
static int nv_sem_symtab_record(nv_state_t *s, const nv_record_t *rec,
                                size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (rec->code != NV_SYMTAB_CODE_BLOB)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           NV_BLOCK_SYMTAB, rec->code, bit_off);
    if (rec->payload_kind != NV_PAYLOAD_BLOB || !rec->blob ||
        rec->blob_size == 0u || rec->count != 0u || sem->symtab_blob_seen)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_SYMTAB, rec->code, bit_off);
    sem->symtab_blob_seen = 1;
    return NVMTL_AIR_DECODE_OK;
}

/* LLVM SYNC_SCOPE_NAMES_BLOCK (id 26): ordered SYNC_SCOPE_NAME string
 * records (the empty name is the implicit system scope). The block must be
 * non-empty and unique; names stay bounded ASCII metadata only. */
static int nv_sem_sync_scope_record(nv_state_t *s, const nv_record_t *rec,
                                    size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (rec->code != NV_SYNC_SCOPE_CODE_NAME)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           NV_BLOCK_SYNC_SCOPE_NAMES, rec->code, bit_off);
    if (rec->payload_kind == NV_PAYLOAD_BLOB)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_SYNC_SCOPE_NAMES, rec->code, bit_off);
    for (uint32_t i = 0; i < rec->count; i++) {
        const uint64_t c = rec->ops[i];
        if (c == 0u || c > 0x7fu)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_SYNC_SCOPE_NAMES, rec->code, bit_off);
    }
    if (sem->sync_scope_count == UINT32_MAX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_SYNC_SCOPE_NAMES, rec->code, bit_off);
    sem->sync_scope_count++;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_strtab_record(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (rec->code != NV_STRTAB_CODE_BLOB)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           NV_BLOCK_STRTAB, rec->code, bit_off);
    if (rec->payload_kind != NV_PAYLOAD_BLOB || !rec->blob ||
        rec->blob_size == 0u || rec->count != 0u || sem->strtab_seen)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_STRTAB, rec->code, bit_off);
    sem->strtab = rec->blob;
    sem->strtab_len = rec->blob_size;
    sem->strtab_seen = 1;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_validate_attr_tokens(nv_state_t *s, const nv_record_t *rec,
                                        uint32_t start, size_t bit_off)
{
    uint32_t i = start;
    uint32_t attr_count = 0u;
    while (i < rec->count) {
        const uint64_t tag = rec->ops[i];
        if (tag == NV_ATTR_TAG_ENUM) {
            if (i + 1u >= rec->count || rec->ops[i + 1u] > UINT32_MAX)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                   NV_BLOCK_PARAMATTR_GROUP, rec->code, bit_off);
            i += 2u;
        } else if (tag == NV_ATTR_TAG_INT) {
            if (i + 2u >= rec->count || rec->ops[i + 1u] > UINT32_MAX ||
                rec->ops[i + 2u] > UINT32_MAX)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                   NV_BLOCK_PARAMATTR_GROUP, rec->code, bit_off);
            i += 3u;
        } else if (tag == NV_ATTR_TAG_STRING ||
                   tag == NV_ATTR_TAG_STRING_VALUE) {
            const uint32_t key_start = i + 1u;
            uint32_t j = key_start;
            while (j < rec->count && rec->ops[j] != 0u) {
                const uint64_t c = rec->ops[j];
                if (c < 0x20u || c > 0x7eu)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                       NV_BLOCK_PARAMATTR_GROUP, rec->code, bit_off);
                if (j - key_start >= NVMTL_AIR_SEM_MAX_ATTR_STRING)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                                       NV_BLOCK_PARAMATTR_GROUP, rec->code, bit_off);
                j++;
            }
            if (j >= rec->count || j == key_start)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                   NV_BLOCK_PARAMATTR_GROUP, rec->code, bit_off);
            i = j + 1u;
            if (tag == NV_ATTR_TAG_STRING_VALUE) {
                const uint32_t val_start = i;
                j = i;
                while (j < rec->count && rec->ops[j] != 0u) {
                    const uint64_t c = rec->ops[j];
                    if (c < 0x20u || c > 0x7eu)
                        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                           NV_BLOCK_PARAMATTR_GROUP, rec->code, bit_off);
                    if (j - val_start >= NVMTL_AIR_SEM_MAX_ATTR_STRING)
                        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                                           NV_BLOCK_PARAMATTR_GROUP, rec->code, bit_off);
                    j++;
                }
                if (j >= rec->count)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                       NV_BLOCK_PARAMATTR_GROUP, rec->code, bit_off);
                i = j + 1u;
            }
        } else {
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_PARAMATTR_GROUP, rec->code, bit_off);
        }
        if (++attr_count > NVMTL_AIR_SEM_MAX_ATTR_GROUP_ATTRS)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_PARAMATTR_GROUP, rec->code, bit_off);
    }
    if (attr_count == 0u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_PARAMATTR_GROUP, rec->code, bit_off);
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_paramattr_group_record(nv_state_t *s, const nv_record_t *rec,
                                         size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (rec->payload_kind == NV_PAYLOAD_BLOB)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_PARAMATTR_GROUP, rec->code, bit_off);
    if (rec->code != NV_PARAMATTR_GRP_CODE_ENTRY) {
        if (rec->code == NV_PARAMATTR_CODE_ENTRY_OLD ||
            rec->code == NV_PARAMATTR_CODE_ENTRY)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_PARAMATTR_GROUP, rec->code, bit_off);
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           NV_BLOCK_PARAMATTR_GROUP, rec->code, bit_off);
    }
    if (rec->count < 4u || rec->ops[0] == 0u || rec->ops[0] > UINT32_MAX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_PARAMATTR_GROUP, rec->code, bit_off);
    const uint32_t gid = (uint32_t)rec->ops[0];
    if (gid > NVMTL_AIR_SEM_MAX_ATTR_GROUPS)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_PARAMATTR_GROUP, rec->code, bit_off);
    if (sem->attr_group_defined[gid])
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_PARAMATTR_GROUP, rec->code, bit_off);
    if (sem->attr_group_count >= NVMTL_AIR_SEM_MAX_ATTR_GROUPS)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_PARAMATTR_GROUP, rec->code, bit_off);
    if (rec->ops[1] > UINT32_MAX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_PARAMATTR_GROUP, rec->code, bit_off);
    const uint32_t attr_index = (uint32_t)rec->ops[1];
    if (attr_index != NVMTL_AIR_SEM_NO_INDEX &&
        attr_index > NVMTL_AIR_SEM_MAX_ATTR_INDEX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_PARAMATTR_GROUP, rec->code, bit_off);
    const int rc = nv_sem_validate_attr_tokens(s, rec, 2u, bit_off);
    if (rc != NVMTL_AIR_DECODE_OK) return rc;
    sem->attr_group_defined[gid] = 1u;
    sem->attr_group_count++;
    sem->attr_group_records_seen = 1;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_paramattr_list_record(nv_state_t *s, const nv_record_t *rec,
                                        size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (rec->payload_kind == NV_PAYLOAD_BLOB)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_PARAMATTR, rec->code, bit_off);
    if (rec->code != NV_PARAMATTR_CODE_ENTRY) {
        if (rec->code == NV_PARAMATTR_CODE_ENTRY_OLD)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_PARAMATTR, rec->code, bit_off);
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           NV_BLOCK_PARAMATTR, rec->code, bit_off);
    }
    if (rec->count == 0u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_PARAMATTR, rec->code, bit_off);
    if (rec->count > NVMTL_AIR_SEM_MAX_ATTR_LIST ||
        sem->attr_list_count >= NVMTL_AIR_SEM_MAX_ATTR_LISTS)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_PARAMATTR, rec->code, bit_off);
    nv_attr_list_entry_t *ent = &sem->attr_lists[sem->attr_list_count];
    ent->bit_off = bit_off;
    ent->group_count = (uint32_t)rec->count;
    for (uint32_t i = 0; i < (uint32_t)rec->count; i++) {
        if (rec->ops[i] > UINT32_MAX ||
            (uint32_t)rec->ops[i] == 0u ||
            (uint32_t)rec->ops[i] > NVMTL_AIR_SEM_MAX_ATTR_GROUPS)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_PARAMATTR, rec->code, bit_off);
        const uint32_t gid = (uint32_t)rec->ops[i];
        for (uint32_t j = 0; j < i; j++) {
            if (ent->groups[j] == gid)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                   NV_BLOCK_PARAMATTR, rec->code, bit_off);
        }
        if (sem->attr_group_block_seen && !sem->attr_group_defined[gid])
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_PARAMATTR, rec->code, bit_off);
        ent->groups[i] = gid;
    }
    sem->attr_list_count++;
    sem->attr_list_records_seen = 1;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_validate_attributes(nv_state_t *s)
{
    nv_sem_state_t *sem = s->sem;
    for (uint32_t li = 0; li < sem->attr_list_count; li++) {
        const nv_attr_list_entry_t *ent = &sem->attr_lists[li];
        for (uint32_t i = 0; i < ent->group_count; i++) {
            const uint32_t gid = ent->groups[i];
            if (gid == 0u || gid > NVMTL_AIR_SEM_MAX_ATTR_GROUPS ||
                !sem->attr_group_defined[gid])
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_PARAMATTR, NV_PARAMATTR_CODE_ENTRY,
                                   ent->bit_off);
        }
    }
    if (sem->func_attr_id_seen && sem->func_attr_id != 0u) {
        if (!sem->attr_list_block_seen) {
            if (sem->attr_group_block_seen)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION, 0);
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION, 0);
        }
        if ((uint64_t)sem->func_attr_id > (uint64_t)sem->attr_list_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION, 0);
    }
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_handle_record(nv_state_t *s, nv_ctx_t *ctx,
                                const nv_record_t *rec, size_t bit_off)
{
    if (ctx->block_id == NVMTL_AIR_DECODE_BLOCKINFO_BLOCK_ID)
        return nv_handle_record(s, ctx, rec);
    if (ctx->block_id != NV_BLOCK_TYPE) {
        const int drc = nv_sem_check_type_deferred(s);
        if (drc != NVMTL_AIR_DECODE_OK) return drc;
    }
    switch (ctx->block_id) {
    case NV_BLOCK_PARAMATTR: return nv_sem_paramattr_list_record(s, rec, bit_off);
    case NV_BLOCK_PARAMATTR_GROUP:
        return nv_sem_paramattr_group_record(s, rec, bit_off);
    case NV_BLOCK_IDENTIFICATION: return nv_sem_ident_record(s, rec, bit_off);
    case NV_BLOCK_MODULE:    return nv_sem_module_record(s, rec, bit_off);
    case NV_BLOCK_TYPE:      return nv_sem_type_record(s, rec, bit_off);
    case NV_BLOCK_CONSTANTS: return nv_sem_const_record(s, rec, bit_off);
    case NV_BLOCK_FUNCTION:  return nv_sem_function_record(s, rec, bit_off);
    case NV_BLOCK_METADATA:  return nv_sem_metadata_record(s, rec, bit_off);
    case NV_BLOCK_STRTAB:    return nv_sem_strtab_record(s, rec, bit_off);
    case NV_BLOCK_SYMTAB:    return nv_sem_symtab_record(s, rec, bit_off);
    case NV_BLOCK_SYNC_SCOPE_NAMES:
        return nv_sem_sync_scope_record(s, rec, bit_off);
    default:
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           ctx->block_id, rec->code, bit_off);
    }
}

static int nv_sem_finalize(nv_state_t *s)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_module_t *mod = &sem->mod;
    if (!mod->has_version)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_VERSION,
                           NV_BLOCK_MODULE, NV_MODULE_CODE_VERSION, 0);
    if (mod->version != 2u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_VERSION,
                           NV_BLOCK_MODULE, NV_MODULE_CODE_VERSION, 0);
    {
        const int drc = nv_sem_check_type_deferred(s);
        if (drc != NVMTL_AIR_DECODE_OK) return drc;
    }
    if (sem->pending_named)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA, NV_MD_CODE_NAME, 0);
    if (!sem->type_numentry_seen)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_TYPE, NV_TYPE_CODE_NUMENTRY, 0);
    if (sem->type_numentry != mod->type_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_TYPE, NV_TYPE_CODE_NUMENTRY, 0);
    if (mod->func_count != 1u || !sem->function_body_seen)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, NV_FUNC_CODE_DECLAREBLOCKS, 0);
    if (!sem->strtab_seen || !sem->strtab)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_STRTAB, NV_STRTAB_CODE_BLOB, 0);
    if ((uint64_t)sem->func_name_offset + sem->func_name_size > sem->strtab_len ||
        sem->func_name_size == 0u || sem->func_name_size >= NVMTL_AIR_SEM_MAX_NAME)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION, 0);
    nvmtl_air_sem_function_t *fn = &mod->functions[0];
    for (uint32_t i = 0; i < sem->func_name_size; i++) {
        const uint8_t c = sem->strtab[sem->func_name_offset + i];
        if (c == 0u || c < 0x21u || c > 0x7eu)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION, 0);
        if ((sem->flags & (NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                           NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS)) &&
            !nv_sem_name_char_ok(c, i == 0u))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION, 0);
        fn->name[i] = (char)c;
    }
    fn->name[sem->func_name_size] = 0;
    for (uint32_t i = 0; i < mod->md_count; i++) {
        nvmtl_air_sem_md_t *m = &mod->metadata[i];
        if (m->kind == NVMTL_AIR_SEM_MD_NODE) {
            for (uint32_t j = 0; j < m->operand_count; j++) {
                if (m->operands[j] >= 0 &&
                    (uint32_t)m->operands[j] >= mod->md_count)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                       NV_BLOCK_METADATA, NV_MD_CODE_NODE, 0);
            }
        } else if (m->kind == NVMTL_AIR_SEM_MD_VALUE) {
            if (m->value_id >= mod->value_count)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_METADATA, NV_MD_CODE_VALUE, 0);
        }
    }
    if (!sem->named_seen || sem->named_stage == NVMTL_AIR_SEM_STAGE_NONE)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
    if (sem->named_ref >= mod->md_count ||
        mod->metadata[sem->named_ref].kind != NVMTL_AIR_SEM_MD_NODE)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
    const nvmtl_air_sem_md_t *entry = &mod->metadata[sem->named_ref];
    if (entry->operand_count != 3u ||
        entry->operands[0] < 0 || entry->operands[1] < 0 || entry->operands[2] < 0)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
    const uint32_t fn_md = (uint32_t)entry->operands[0];
    const uint32_t out_md = (uint32_t)entry->operands[1];
    const uint32_t in_md = (uint32_t)entry->operands[2];
    if (fn_md >= mod->md_count || out_md >= mod->md_count || in_md >= mod->md_count ||
        mod->metadata[out_md].kind != NVMTL_AIR_SEM_MD_NODE ||
        mod->metadata[in_md].kind != NVMTL_AIR_SEM_MD_NODE)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
    if (mod->metadata[fn_md].kind != NVMTL_AIR_SEM_MD_VALUE)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
    const nvmtl_air_sem_md_t *fnv = &mod->metadata[fn_md];
    if (fnv->value_id >= mod->value_count ||
        mod->values[fnv->value_id].kind != NVMTL_AIR_SEM_VALUE_FUNCTION)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
    const uint32_t entry_func = mod->values[fnv->value_id].index;
    if (entry_func != 0u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
    const nvmtl_air_sem_md_t *inputs = &mod->metadata[in_md];
    const nvmtl_air_sem_md_t *outputs = &mod->metadata[out_md];
    if (sem->named_stage == NVMTL_AIR_SEM_STAGE_KERNEL && inputs->operand_count == 0u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
    if ((sem->named_stage == NVMTL_AIR_SEM_STAGE_VERTEX ||
         sem->named_stage == NVMTL_AIR_SEM_STAGE_FRAGMENT) &&
        outputs->operand_count == 0u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
    if (inputs->operand_count != fn->param_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
    for (uint32_t i = 0; i < inputs->operand_count; i++) {
        if (inputs->operands[i] < 0 ||
            (uint32_t)inputs->operands[i] >= mod->md_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
        const nvmtl_air_sem_md_t *arg = &mod->metadata[inputs->operands[i]];
        if (arg->kind != NVMTL_AIR_SEM_MD_NODE || arg->operand_count < 1u ||
            arg->operands[0] < 0 ||
            (uint32_t)arg->operands[0] >= mod->md_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
        const nvmtl_air_sem_md_t *idxmd = &mod->metadata[arg->operands[0]];
        if (idxmd->kind != NVMTL_AIR_SEM_MD_VALUE ||
            idxmd->value_id >= mod->value_count ||
            mod->values[idxmd->value_id].kind != NVMTL_AIR_SEM_VALUE_CONSTANT)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
        const uint32_t cidx = mod->values[idxmd->value_id].index;
        if (cidx >= mod->const_count ||
            mod->constants[cidx].type_id >= mod->type_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
        const nvmtl_air_sem_const_t *idxconst = &mod->constants[cidx];
        const nvmtl_air_sem_type_t *idxty = &mod->types[idxconst->type_id];
        if (idxconst->kind != NVMTL_AIR_SEM_CONST_INTEGER ||
            idxty->kind != NVMTL_AIR_SEM_TYPE_INTEGER ||
            idxconst->signed_value != (int64_t)i)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
    }
    mod->air_entry_node = sem->named_ref;
    mod->air_outputs_node = out_md;
    mod->air_inputs_node = in_md;
    if (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS) {
        const int vrc = nv_sem_validate_buffer_meta(s, inputs, outputs);
        if (vrc)
            return nv_sem_fail(s, vrc, NV_BLOCK_METADATA,
                               NV_MD_CODE_NAMED_NODE, 0);
    }
    mod->air_stage = sem->named_stage;
    memcpy(mod->air_entry_name, sem->named_name, sizeof mod->air_entry_name);
    mod->air_entry_node = sem->named_ref;
    mod->air_entry_function = entry_func;
    mod->air_outputs_node = out_md;
    mod->air_inputs_node = in_md;
    {
        const int arc = nv_sem_validate_attributes(s);
        if (arc != NVMTL_AIR_DECODE_OK) return arc;
    }
    return NVMTL_AIR_DECODE_OK;
}

static int nv_read_block_header(nv_state_t *s, nv_reader_t *r, size_t parent_end_bit,
                                nv_block_hdr_t *out)
{
    uint64_t block_id64 = 0, width64 = 0, words64 = 0;
    int rc = nv_rd_vbr(r, 8u, &block_id64);
    if (rc) return rc;
    if (block_id64 > UINT32_MAX) return NVMTL_AIR_DECODE_ERR_MALFORMED;
    rc = nv_rd_vbr(r, 4u, &width64);
    if (rc) return rc;
    if (width64 < 2u || width64 > 15u) return NVMTL_AIR_DECODE_ERR_MALFORMED;
    rc = nv_rd_align32(r);
    if (rc) return rc;
    rc = nv_rd_bits(r, 32u, &words64);
    if (rc) return rc;
    if (words64 == 0u) return NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH;
    if (words64 > (uint64_t)(SIZE_MAX / 32u))
        return NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH;
    const size_t body_bits = (size_t)words64 * 32u;
    const size_t total = nv_total_bits(r);
    if (r->bit > total || body_bits > total - r->bit)
        return NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH;
    const size_t end_bit = r->bit + body_bits;
    if (end_bit > parent_end_bit)
        return NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH;
    (void)s;
    out->block_id = (uint32_t)block_id64;
    out->abbrev_width = (uint32_t)width64;
    out->end_bit = end_bit;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_scan_block(nv_state_t *s, nv_reader_t *r, nv_ctx_t *ctx, int is_top)
{
    for (;;) {
        const size_t end = ctx->block_end_bit;
        if (is_top) {
            if (r->bit == end) return NVMTL_AIR_DECODE_OK;
            if (r->bit > end) {
                nv_set_err(s, NVMTL_AIR_DECODE_ERR_TRUNCATED, ctx->block_id,
                           UINT32_MAX, UINT32_MAX, r->bit);
                return NVMTL_AIR_DECODE_ERR_TRUNCATED;
            }
        } else {
            if (r->bit == end) {
                nv_set_err(s, NVMTL_AIR_DECODE_ERR_MALFORMED, ctx->block_id,
                           UINT32_MAX, UINT32_MAX, r->bit);
                return NVMTL_AIR_DECODE_ERR_MALFORMED;
            }
            if (r->bit > end) {
                nv_set_err(s, NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH, ctx->block_id,
                           UINT32_MAX, UINT32_MAX, r->bit);
                return NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH;
            }
        }
        if (end - r->bit < ctx->abbrev_width) {
            nv_set_err(s, NVMTL_AIR_DECODE_ERR_TRUNCATED, ctx->block_id,
                       UINT32_MAX, UINT32_MAX, r->bit);
            return NVMTL_AIR_DECODE_ERR_TRUNCATED;
        }

        const size_t id_bit = r->bit;
        uint64_t id64 = 0;
        int rc = nv_rd_bits(r, ctx->abbrev_width, &id64);
        if (rc) {
            nv_set_err(s, rc, ctx->block_id, UINT32_MAX, UINT32_MAX, id_bit);
            return rc;
        }
        const uint32_t id = (uint32_t)id64;

        if (id == NV_ABBREV_END_BLOCK) {
            rc = nv_rd_align32(r);
            if (rc) {
                nv_set_err(s, rc, ctx->block_id, UINT32_MAX, UINT32_MAX, id_bit);
                return rc;
            }
            if (is_top) {
                if (r->bit != end) {
                    nv_set_err(s, NVMTL_AIR_DECODE_ERR_TRAILING_DATA,
                               ctx->block_id, UINT32_MAX, UINT32_MAX, r->bit);
                    return NVMTL_AIR_DECODE_ERR_TRAILING_DATA;
                }
            } else if (r->bit != end) {
                nv_set_err(s, NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH, ctx->block_id,
                           UINT32_MAX, UINT32_MAX, r->bit);
                return NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH;
            }
            return NVMTL_AIR_DECODE_OK;
        }

        if (id == NV_ABBREV_ENTER_SUBBLOCK) {
            if (s->depth >= NVMTL_AIR_DECODE_MAX_DEPTH) {
                nv_set_err(s, NVMTL_AIR_DECODE_ERR_BLOCK_DEPTH, ctx->block_id,
                           UINT32_MAX, UINT32_MAX, id_bit);
                return NVMTL_AIR_DECODE_ERR_BLOCK_DEPTH;
            }
            nv_block_hdr_t hdr;
            rc = nv_read_block_header(s, r, end, &hdr);
            if (rc) {
                nv_set_err(s, rc, ctx->block_id, UINT32_MAX, UINT32_MAX, id_bit);
                return rc;
            }
            if (s->sem && !nv_sem_block_allowed(ctx->block_id, hdr.block_id)) {
                nv_set_err(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK,
                           hdr.block_id, UINT32_MAX, UINT32_MAX, id_bit);
                return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK;
            }
            nv_ctx_t *child = &s->stack[s->depth++];
            memset(child, 0, sizeof *child);
            child->block_id = hdr.block_id;
            child->abbrev_width = hdr.abbrev_width;
            child->block_end_bit = hdr.end_bit;
            child->blockinfo_target = UINT32_MAX;
            s->info->blocks_total++;
            if (hdr.block_id == NVMTL_AIR_DECODE_BLOCKINFO_BLOCK_ID)
                s->info->blockinfo_blocks++;
            if (s->sem) {
                rc = nv_sem_enter_block(s, child);
                if (rc != NVMTL_AIR_DECODE_OK) {
                    s->depth--;
                    nv_set_err(s, rc, hdr.block_id, UINT32_MAX, UINT32_MAX, id_bit);
                    return rc;
                }
            }
            rc = nv_scan_block(s, r, child, 0);
            s->depth--;
            if (rc == NVMTL_AIR_DECODE_OK && s->sem) {
                rc = nv_sem_exit_block(s, child);
                if (rc != NVMTL_AIR_DECODE_OK)
                    nv_set_err(s, rc, hdr.block_id, UINT32_MAX, UINT32_MAX, r->bit);
            }
            if (rc != NVMTL_AIR_DECODE_OK) return rc;
            continue;
        }

        if (id == NV_ABBREV_DEFINE_ABBREV) {
            rc = nv_add_abbrev(s, ctx, r);
            if (rc) {
                nv_set_err(s, rc, ctx->block_id, UINT32_MAX, UINT32_MAX, id_bit);
                return rc;
            }
            continue;
        }

        if (id == NV_ABBREV_UNABBREV_RECORD) {
            nv_record_t rec;
            rc = nv_decode_unabbrev_record(s, ctx, r, &rec);
            if (rc) {
                if (!s->err || s->err->status == NVMTL_AIR_DECODE_OK)
                    nv_set_err(s, rc, ctx->block_id, rec.code, UINT32_MAX, id_bit);
                return rc;
            }
            rc = s->sem ? nv_sem_handle_record(s, ctx, &rec, id_bit)
                        : nv_handle_record(s, ctx, &rec);
            if (rc) {
                if (!s->err || s->err->status == NVMTL_AIR_DECODE_OK)
                    nv_set_err(s, rc, ctx->block_id, rec.code, UINT32_MAX, id_bit);
                return rc;
            }
            continue;
        }

        const nv_abbrev_t *ab = nv_find_abbrev(s, ctx, id);
        if (!ab) {
            nv_set_err(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_ABBREV, ctx->block_id,
                       UINT32_MAX, id, id_bit);
            return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_ABBREV;
        }
        nv_record_t rec;
        rc = nv_decode_abbrev_record(s, ctx, r, ab, id, &rec);
        if (rc) {
            if (!s->err || s->err->status == NVMTL_AIR_DECODE_OK)
                nv_set_err(s, rc, ctx->block_id, rec.code, id, id_bit);
            return rc;
        }
        rc = s->sem ? nv_sem_handle_record(s, ctx, &rec, id_bit)
                    : nv_handle_record(s, ctx, &rec);
        if (rc) {
            if (!s->err || s->err->status == NVMTL_AIR_DECODE_OK)
                nv_set_err(s, rc, ctx->block_id, rec.code, id, id_bit);
            return rc;
        }
    }
}

static int nv_parse_container(nv_state_t *s, const uint8_t *air, size_t air_size)
{
    nv_reader_t r = { air, air_size, 0 };
    if (air_size < 4u) {
        nv_set_err(s, NVMTL_AIR_DECODE_ERR_TRUNCATED,
                   NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID, UINT32_MAX, UINT32_MAX, 0);
        return NVMTL_AIR_DECODE_ERR_TRUNCATED;
    }
    uint64_t magic = 0;
    int rc = nv_rd_bits(&r, 32u, &magic);
    if (rc) {
        nv_set_err(s, rc, NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID,
                   UINT32_MAX, UINT32_MAX, 0);
        return rc;
    }

    if ((uint32_t)magic == NVMTL_AIR_DECODE_WRAPPER_MAGIC) {
        if (air_size < 20u) {
            nv_set_err(s, NVMTL_AIR_DECODE_ERR_TRUNCATED,
                       NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID, UINT32_MAX, UINT32_MAX, r.bit);
            return NVMTL_AIR_DECODE_ERR_TRUNCATED;
        }
        uint64_t version = 0, offset = 0, size = 0, cpu_type = 0;
        rc = nv_rd_bits(&r, 32u, &version);
        if (!rc) rc = nv_rd_bits(&r, 32u, &offset);
        if (!rc) rc = nv_rd_bits(&r, 32u, &size);
        if (!rc) rc = nv_rd_bits(&r, 32u, &cpu_type);
        if (rc) {
            nv_set_err(s, rc, NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID,
                       UINT32_MAX, UINT32_MAX, r.bit);
            return rc;
        }
        if (version != 0u) {
            nv_set_err(s, NVMTL_AIR_DECODE_ERR_BAD_WRAPPER_VERSION,
                       NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID, UINT32_MAX, UINT32_MAX, r.bit);
            return NVMTL_AIR_DECODE_ERR_BAD_WRAPPER_VERSION;
        }
        if (offset < 20u || size < 4u || offset > (uint64_t)air_size ||
            size > (uint64_t)air_size - offset) {
            nv_set_err(s, NVMTL_AIR_DECODE_ERR_BAD_WRAPPER_BOUNDS,
                       NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID, UINT32_MAX, UINT32_MAX, r.bit);
            return NVMTL_AIR_DECODE_ERR_BAD_WRAPPER_BOUNDS;
        }
        if (offset + size != (uint64_t)air_size) {
            nv_set_err(s, NVMTL_AIR_DECODE_ERR_TRAILING_DATA,
                       NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID, UINT32_MAX, UINT32_MAX, r.bit);
            return NVMTL_AIR_DECODE_ERR_TRAILING_DATA;
        }
        if (((uint32_t)air[offset] | ((uint32_t)air[offset + 1u] << 8) |
             ((uint32_t)air[offset + 2u] << 16) | ((uint32_t)air[offset + 3u] << 24)) !=
            NVMTL_AIR_DECODE_RAW_MAGIC) {
            nv_set_err(s, NVMTL_AIR_DECODE_ERR_BAD_MAGIC,
                       NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID, UINT32_MAX, UINT32_MAX, r.bit);
            return NVMTL_AIR_DECODE_ERR_BAD_MAGIC;
        }
        s->info->container_kind = NVMTL_AIR_DECODE_CONTAINER_WRAPPER;
        s->info->wrapper_version = (uint32_t)version;
        s->info->wrapper_offset = (uint32_t)offset;
        s->info->wrapper_size = (uint32_t)size;
        s->info->wrapper_cpu_type = (uint32_t)cpu_type;
        s->info->stream_offset = (size_t)offset + 4u;
        s->info->stream_size = (size_t)size - 4u;
        return NVMTL_AIR_DECODE_OK;
    }

    if ((uint32_t)magic == NVMTL_AIR_DECODE_RAW_MAGIC) {
        s->info->container_kind = NVMTL_AIR_DECODE_CONTAINER_RAW;
        s->info->stream_offset = 4u;
        s->info->stream_size = air_size - 4u;
        return NVMTL_AIR_DECODE_OK;
    }

    nv_set_err(s, NVMTL_AIR_DECODE_ERR_BAD_MAGIC,
               NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID, UINT32_MAX, UINT32_MAX, r.bit);
    return NVMTL_AIR_DECODE_ERR_BAD_MAGIC;
}

int nvmtl_air_decode_scan(const uint8_t *air, size_t air_size,
                          nvmtl_air_decode_info_t *info,
                          nvmtl_air_decode_error_t *err)
{
    if (!info) {
        if (err) {
            memset(err, 0, sizeof *err);
            err->status = NVMTL_AIR_DECODE_ERR_ARG;
            err->block_id = NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID;
            err->record_code = UINT32_MAX;
            err->abbrev_id = UINT32_MAX;
        }
        return NVMTL_AIR_DECODE_ERR_ARG;
    }
    memset(info, 0, sizeof *info);
    info->contract_version = NVMTL_AIR_DECODE_CONTRACT_VERSION;
    info->container_kind = UINT32_MAX;
    if (err) {
        memset(err, 0, sizeof *err);
        err->status = NVMTL_AIR_DECODE_OK;
        err->block_id = NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID;
        err->record_code = UINT32_MAX;
        err->abbrev_id = UINT32_MAX;
    }
    if (!air) {
        if (err) {
            err->status = NVMTL_AIR_DECODE_ERR_ARG;
        }
        return NVMTL_AIR_DECODE_ERR_ARG;
    }
    if (air_size > (size_t)NVMTL_AIR_DECODE_MAX_INPUT_BYTES) {
        if (err) {
            err->status = NVMTL_AIR_DECODE_ERR_OVERSIZE;
        }
        return NVMTL_AIR_DECODE_ERR_OVERSIZE;
    }
    if (air_size == 0u) {
        if (err) {
            err->status = NVMTL_AIR_DECODE_ERR_TRUNCATED;
        }
        return NVMTL_AIR_DECODE_ERR_TRUNCATED;
    }

    nv_state_t *s = (nv_state_t *)calloc(1u, sizeof *s);
    if (!s) {
        if (err) err->status = NVMTL_AIR_DECODE_ERR_NOMEM;
        return NVMTL_AIR_DECODE_ERR_NOMEM;
    }
    s->info = info;
    s->err = err;
    s->air = air;
    s->air_size = air_size;

    int rc = nv_parse_container(s, air, air_size);
    if (rc != NVMTL_AIR_DECODE_OK) {
        free(s);
        return rc;
    }

    nv_reader_t r = { air, air_size, info->stream_offset * 8u };
    nv_ctx_t *top = &s->stack[0];
    memset(top, 0, sizeof *top);
    top->block_id = NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID;
    top->abbrev_width = 2u;
    top->block_end_bit = air_size * 8u;
    top->blockinfo_target = UINT32_MAX;
    s->depth = 1u;

    rc = nv_scan_block(s, &r, top, 1);
    free(s);
    if (rc == NVMTL_AIR_DECODE_OK && err) {
        err->status = NVMTL_AIR_DECODE_OK;
        err->bit_offset = r.bit;
        err->byte_offset = r.bit / 8u;
    }
    return rc;
}


/* ---- 2C: canonical text emitter for the minimal semantic subset ------------ */

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
    int    overflow;
} nv_text_t;

static void nv_tb_putc(nv_text_t *tb, char c)
{
    if (tb->len + 1u >= tb->cap) {
        tb->overflow = 1;
        tb->len++;
        return;
    }
    tb->buf[tb->len++] = c;
}

static void nv_tb_puts(nv_text_t *tb, const char *s)
{
    while (*s) nv_tb_putc(tb, *s++);
}

static void nv_tb_printf(nv_text_t *tb, const char *fmt, ...)
{
    char tmp[256];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof tmp) {
        tb->overflow = 1;
        return;
    }
    nv_tb_puts(tb, tmp);
}

static void nv_tb_escaped(nv_text_t *tb, const char *s)
{
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"' || *p == '\\') nv_tb_putc(tb, '\\');
        nv_tb_putc(tb, (char)*p);
    }
}

static int nv_tb_type(nv_text_t *tb, const nvmtl_air_sem_module_t *mod, uint32_t tid)
{
    if (tid >= mod->type_count) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    switch (t->kind) {
    case NVMTL_AIR_SEM_TYPE_VOID:
        nv_tb_puts(tb, "void");
        return NVMTL_AIR_DECODE_OK;
    case NVMTL_AIR_SEM_TYPE_INTEGER:
        nv_tb_printf(tb, "i%u", t->int_bits);
        return NVMTL_AIR_DECODE_OK;
    case NVMTL_AIR_SEM_TYPE_POINTER:
        if (t->addrspace == 0u) nv_tb_puts(tb, "ptr");
        else nv_tb_printf(tb, "ptr addrspace(%u)", t->addrspace);
        return NVMTL_AIR_DECODE_OK;
    case NVMTL_AIR_SEM_TYPE_FUNCTION: {
        int rc = nv_tb_type(tb, mod, t->ret_type);
        if (rc) return rc;
        nv_tb_puts(tb, " (");
        for (uint32_t i = 0; i < t->param_count; i++) {
            if (i) nv_tb_puts(tb, ", ");
            rc = nv_tb_type(tb, mod, t->param_types[i]);
            if (rc) return rc;
        }
        nv_tb_puts(tb, ")");
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_TYPE_FLOAT:
        if (t->float_bits != 32u) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "float");
        return NVMTL_AIR_DECODE_OK;
    case NVMTL_AIR_SEM_TYPE_VECTOR: {
        if (t->elem_count == 0u || t->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (t->elem_type >= mod->type_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const nvmtl_air_sem_type_t *et = &mod->types[t->elem_type];
        if (et->kind != NVMTL_AIR_SEM_TYPE_FLOAT &&
            et->kind != NVMTL_AIR_SEM_TYPE_INTEGER)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_printf(tb, "<%u x ", t->elem_count);
        int rc = nv_tb_type(tb, mod, t->elem_type);
        if (rc) return rc;
        nv_tb_putc(tb, '>');
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_TYPE_STRUCT: {
        if (t->field_count == 0u || t->field_count > NVMTL_AIR_SEM_MAX_STRUCT_FIELDS)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "<{ ");
        for (uint32_t i = 0; i < t->field_count; i++) {
            if (i) nv_tb_puts(tb, ", ");
            if (nv_tb_type(tb, mod, t->field_types[i]))
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        }
        nv_tb_puts(tb, " }>");
        return NVMTL_AIR_DECODE_OK;
    }
    default:
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    }
}

static int nv_tb_int_scalar(nv_text_t *tb, const nvmtl_air_sem_module_t *mod,
                            uint32_t type_id, uint64_t bits)
{
    if (type_id >= mod->type_count) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_type_t *t = &mod->types[type_id];
    if (t->kind != NVMTL_AIR_SEM_TYPE_INTEGER) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    int rc = nv_tb_type(tb, mod, type_id);
    if (rc) return rc;
    if (t->int_bits == 1u) {
        nv_tb_puts(tb, (bits & 1u) ? " true" : " false");
        return NVMTL_AIR_DECODE_OK;
    }
    int64_t sv;
    if (t->int_bits == 64u) {
        sv = (int64_t)bits;
    } else {
        const uint64_t sign = (uint64_t)1u << (t->int_bits - 1u);
        const uint64_t mask = (sign << 1) - 1u;
        bits &= mask;
        sv = (bits & sign) ? (int64_t)(bits | ~mask) : (int64_t)bits;
    }
    nv_tb_printf(tb, " %lld", (long long)sv);
    return NVMTL_AIR_DECODE_OK;
}

static int nv_tb_float_scalar(nv_text_t *tb, const nvmtl_air_sem_module_t *mod,
                              uint32_t type_id, uint64_t bits)
{
    if (type_id >= mod->type_count) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_type_t *t = &mod->types[type_id];
    if (t->kind != NVMTL_AIR_SEM_TYPE_FLOAT || t->float_bits != 32u)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    int rc = nv_tb_type(tb, mod, type_id);
    if (rc) return rc;
    /* Eight hex digits is the exact f32 bit pattern spelling the text frontend decodes
     * with hex_float_value(..., 32, raw, 8) without a decimal round-trip. */
    nv_tb_printf(tb, " 0x%08X", (unsigned)(bits & 0xFFFFFFFFull));
    return NVMTL_AIR_DECODE_OK;
}

static int nv_tb_const(nv_text_t *tb, const nvmtl_air_sem_module_t *mod,
                       const nvmtl_air_sem_const_t *c)
{
    if (c->type_id >= mod->type_count) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_type_t *t = &mod->types[c->type_id];
    if (c->kind == NVMTL_AIR_SEM_CONST_NULL) {
        if (t->kind == NVMTL_AIR_SEM_TYPE_POINTER) {
            int rc = nv_tb_type(tb, mod, c->type_id);
            if (rc) return rc;
            nv_tb_puts(tb, " null");
            return NVMTL_AIR_DECODE_OK;
        }
        if (t->kind == NVMTL_AIR_SEM_TYPE_INTEGER) {
            int rc = nv_tb_type(tb, mod, c->type_id);
            if (rc) return rc;
            nv_tb_puts(tb, " 0");
            return NVMTL_AIR_DECODE_OK;
        }
        if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
            if (c->bits != 0u) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            int rc = nv_tb_type(tb, mod, c->type_id);
            if (rc) return rc;
            nv_tb_puts(tb, " zeroinitializer");
            return NVMTL_AIR_DECODE_OK;
        }
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    }
    if (c->kind == NVMTL_AIR_SEM_CONST_UNDEF) {
        if (t->kind != NVMTL_AIR_SEM_TYPE_STRUCT)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        int rc = nv_tb_type(tb, mod, c->type_id);
        if (rc) return rc;
        nv_tb_puts(tb, " undef");
        return NVMTL_AIR_DECODE_OK;
    }
    if (c->kind == NVMTL_AIR_SEM_CONST_FLOAT) {
        if (t->kind != NVMTL_AIR_SEM_TYPE_FLOAT || c->bit_width != 32u)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        return nv_tb_float_scalar(tb, mod, c->type_id, c->bits);
    }
    if (c->kind == NVMTL_AIR_SEM_CONST_VECTOR) {
        if (t->kind != NVMTL_AIR_SEM_TYPE_VECTOR ||
            c->elem_type != t->elem_type || c->elem_count != t->elem_count ||
            c->elem_count == 0u || c->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (t->elem_type >= mod->type_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const nvmtl_air_sem_type_t *et = &mod->types[t->elem_type];
        int rc = nv_tb_type(tb, mod, c->type_id);
        if (rc) return rc;
        nv_tb_puts(tb, " <");
        for (uint32_t i = 0; i < c->elem_count; i++) {
            if (i) nv_tb_puts(tb, ", ");
            if (et->kind == NVMTL_AIR_SEM_TYPE_FLOAT)
                rc = nv_tb_float_scalar(tb, mod, t->elem_type, c->elem_bits[i]);
            else
                rc = nv_tb_int_scalar(tb, mod, t->elem_type, c->elem_bits[i]);
            if (rc) return rc;
        }
        nv_tb_putc(tb, '>');
        return NVMTL_AIR_DECODE_OK;
    }
    if (c->kind != NVMTL_AIR_SEM_CONST_INTEGER || t->kind != NVMTL_AIR_SEM_TYPE_INTEGER)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    return nv_tb_int_scalar(tb, mod, c->type_id, c->bits);
}

static int nv_tb_md_operand(nv_text_t *tb, const nvmtl_air_sem_module_t *mod,
                            const uint32_t *md_text, int32_t op)
{
    if (op < 0) {
        nv_tb_puts(tb, "null");
        return NVMTL_AIR_DECODE_OK;
    }
    if ((uint32_t)op >= mod->md_count) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_md_t *m = &mod->metadata[(uint32_t)op];
    switch (m->kind) {
    case NVMTL_AIR_SEM_MD_STRING:
        nv_tb_puts(tb, "!\"");
        nv_tb_escaped(tb, m->string);
        nv_tb_putc(tb, '"');
        return NVMTL_AIR_DECODE_OK;
    case NVMTL_AIR_SEM_MD_VALUE: {
        if (m->value_id >= mod->value_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const nvmtl_air_sem_value_t *v = &mod->values[m->value_id];
        if (v->kind == NVMTL_AIR_SEM_VALUE_FUNCTION) {
            if (v->index >= mod->func_count)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            nv_tb_puts(tb, "ptr @");
            nv_tb_puts(tb, mod->functions[v->index].name);
            return NVMTL_AIR_DECODE_OK;
        }
        if (v->kind == NVMTL_AIR_SEM_VALUE_CONSTANT) {
            if (v->index >= mod->const_count)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            return nv_tb_const(tb, mod, &mod->constants[v->index]);
        }
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    }
    case NVMTL_AIR_SEM_MD_NODE:
        if (md_text[(uint32_t)op] == NVMTL_AIR_SEM_NO_INDEX)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_printf(tb, "!%u", md_text[(uint32_t)op]);
        return NVMTL_AIR_DECODE_OK;
    default:
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    }
}

/* ---- Item 319: canonical text for the checked buffer-op subset ------------ */

static int nv_tb_value_untyped(nv_text_t *tb, const nvmtl_air_sem_module_t *mod,
                               const nvmtl_air_sem_function_t *fn,
                               const uint32_t *inst_name,
                               const nvmtl_air_sem_value_t *v)
{
    if (!v) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    if (v->kind == NVMTL_AIR_SEM_VALUE_ARGUMENT) {
        if (v->index >= fn->param_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_printf(tb, "%%%u", v->index);
        return NVMTL_AIR_DECODE_OK;
    }
    if (v->kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION) {
        if (v->index >= fn->inst_count ||
            inst_name[v->index] == NVMTL_AIR_SEM_NO_INDEX)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_printf(tb, "%%%u", inst_name[v->index]);
        return NVMTL_AIR_DECODE_OK;
    }
    if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    if (v->index >= mod->const_count)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_const_t *c = &mod->constants[v->index];
    if (c->type_id >= mod->type_count)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_type_t *t = &mod->types[c->type_id];
    if (c->kind == NVMTL_AIR_SEM_CONST_UNDEF) {
        if (t->kind != NVMTL_AIR_SEM_TYPE_STRUCT)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "undef");
        return NVMTL_AIR_DECODE_OK;
    }
    if (c->kind == NVMTL_AIR_SEM_CONST_NULL) {
        if (t->kind == NVMTL_AIR_SEM_TYPE_INTEGER) {
            nv_tb_putc(tb, '0');
            return NVMTL_AIR_DECODE_OK;
        }
        if (t->kind == NVMTL_AIR_SEM_TYPE_POINTER) {
            nv_tb_puts(tb, "null");
            return NVMTL_AIR_DECODE_OK;
        }
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    }
    if (c->kind != NVMTL_AIR_SEM_CONST_INTEGER ||
        t->kind != NVMTL_AIR_SEM_TYPE_INTEGER || t->int_bits < 2u ||
        t->int_bits > 64u)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    uint64_t bits = c->bits;
    int64_t sv;
    if (t->int_bits == 64u) {
        sv = (int64_t)bits;
    } else {
        const uint64_t sign = (uint64_t)1u << (t->int_bits - 1u);
        const uint64_t mask = (sign << 1) - 1u;
        bits &= mask;
        sv = (bits & sign) ? (int64_t)(bits | ~mask) : (int64_t)bits;
    }
    nv_tb_printf(tb, "%lld", (long long)sv);
    return NVMTL_AIR_DECODE_OK;
}

static int nv_tb_value_typed(nv_text_t *tb, const nvmtl_air_sem_module_t *mod,
                             const nvmtl_air_sem_function_t *fn,
                             const uint32_t *inst_name,
                             const nvmtl_air_sem_value_t *v)
{
    const uint32_t tid = nv_sem_value_type_id(mod, fn, v);
    int rc = nv_tb_type(tb, mod, tid);
    if (rc) return rc;
    nv_tb_putc(tb, ' ');
    return nv_tb_value_untyped(tb, mod, fn, inst_name, v);
}

static int nv_tb_inst_line(nv_text_t *tb, const nvmtl_air_sem_module_t *mod,
                           const nvmtl_air_sem_function_t *fn,
                           const uint32_t *inst_name,
                           const nvmtl_air_sem_inst_t *in, uint32_t name)
{
    if (in->flags & ~(NVMTL_AIR_SEM_INST_FLAG_INBOUNDS |
                      NVMTL_AIR_SEM_INST_FLAG_NUW |
                      NVMTL_AIR_SEM_INST_FLAG_NSW |
                      NVMTL_AIR_SEM_INST_FLAG_VOLATILE))
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    if (in->align != 0u && (in->align & (in->align - 1u)) != 0u)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    if (in->kind == NVMTL_AIR_SEM_INST_STORE) {
        if (name != NVMTL_AIR_SEM_NO_INDEX)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "  ");
    } else {
        if (name == NVMTL_AIR_SEM_NO_INDEX)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "  %");
        nv_tb_printf(tb, "%u = ", name);
    }

    switch (in->kind) {
    case NVMTL_AIR_SEM_INST_CAST: {
        if (in->operand_count != 1u ||
            (in->opcode != NVMTL_AIR_SEM_CAST_ZEXT &&
             in->opcode != NVMTL_AIR_SEM_CAST_SEXT) ||
            !nv_sem_type_is_int(mod, in->type_id, 64u))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const uint32_t st = nv_sem_value_type_id(mod, fn, &in->operands[0]);
        if (!nv_sem_type_is_int(mod, st, 32u))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, in->opcode == NVMTL_AIR_SEM_CAST_ZEXT ? "zext " : "sext ");
        if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[0]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, " to ");
        if (nv_tb_type(tb, mod, in->type_id))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_putc(tb, '\n');
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_INST_GEP: {
        const int struct_gep = (in->operand_count == 3u);
        if ((!struct_gep && in->operand_count != 2u) ||
            (in->flags & ~(NVMTL_AIR_SEM_INST_FLAG_INBOUNDS |
                           NVMTL_AIR_SEM_INST_FLAG_NUW)) != 0u ||
            (struct_gep ? !nv_sem_type_is_struct2vec4f32(mod, in->elem_type_id)
                        : !(nv_sem_type_is_int(mod, in->elem_type_id, 32u) ||
                            nv_sem_type_is_vec4f32(mod, in->elem_type_id))) ||
            !nv_sem_type_is_ptr_as1(mod, in->type_id))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const uint32_t bt = nv_sem_value_type_id(mod, fn, &in->operands[0]);
        const uint32_t it = nv_sem_value_type_id(mod, fn, &in->operands[1]);
        if (!nv_sem_type_is_ptr_as1(mod, bt) || !nv_sem_type_is_int(mod, it, 64u))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (struct_gep) {
            if (in->operands[2].kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
                !nv_sem_type_is_int(mod, in->operands[2].type_id, 32u) ||
                in->opcode >= mod->types[in->elem_type_id].field_count)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        }
        nv_tb_puts(tb, "getelementptr ");
        if (in->flags & NVMTL_AIR_SEM_INST_FLAG_INBOUNDS) nv_tb_puts(tb, "inbounds ");
        if (in->flags & NVMTL_AIR_SEM_INST_FLAG_NUW) nv_tb_puts(tb, "nuw ");
        if (nv_tb_type(tb, mod, in->elem_type_id)) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, ", ");
        if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[0]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, ", ");
        if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[1]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (struct_gep)
            nv_tb_printf(tb, ", i32 %u", in->opcode);
        nv_tb_putc(tb, '\n');
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_INST_LOAD: {
        if (in->operand_count != 1u ||
            (in->flags & ~NVMTL_AIR_SEM_INST_FLAG_VOLATILE) != 0u ||
            !(nv_sem_type_is_int(mod, in->type_id, 32u) ||
              nv_sem_type_is_vec4f32(mod, in->type_id)))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const uint32_t pt = nv_sem_value_type_id(mod, fn, &in->operands[0]);
        if (!nv_sem_type_is_ptr_as1(mod, pt))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "load ");
        if (in->flags & NVMTL_AIR_SEM_INST_FLAG_VOLATILE) nv_tb_puts(tb, "volatile ");
        if (nv_tb_type(tb, mod, in->type_id)) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, ", ");
        if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[0]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (in->align) nv_tb_printf(tb, ", align %u", in->align);
        nv_tb_putc(tb, '\n');
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_INST_ADD: {
        if (in->operand_count != 2u ||
            (in->flags & ~(NVMTL_AIR_SEM_INST_FLAG_NUW |
                           NVMTL_AIR_SEM_INST_FLAG_NSW)) != 0u ||
            !nv_sem_type_is_int(mod, in->type_id, 32u) ||
            !nv_sem_type_is_int(mod,
                                nv_sem_value_type_id(mod, fn, &in->operands[0]), 32u) ||
            !nv_sem_type_is_int(mod,
                                nv_sem_value_type_id(mod, fn, &in->operands[1]), 32u))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "add ");
        if (in->flags & NVMTL_AIR_SEM_INST_FLAG_NUW) nv_tb_puts(tb, "nuw ");
        if (in->flags & NVMTL_AIR_SEM_INST_FLAG_NSW) nv_tb_puts(tb, "nsw ");
        if (nv_tb_type(tb, mod, in->type_id)) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_putc(tb, ' ');
        if (nv_tb_value_untyped(tb, mod, fn, inst_name, &in->operands[0]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, ", ");
        if (nv_tb_value_untyped(tb, mod, fn, inst_name, &in->operands[1]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_putc(tb, '\n');
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_INST_STORE: {
        if (in->operand_count != 2u ||
            (in->flags & ~NVMTL_AIR_SEM_INST_FLAG_VOLATILE) != 0u ||
            !nv_sem_type_is_int(mod, in->type_id, 32u) ||
            !nv_sem_type_is_int(mod,
                                nv_sem_value_type_id(mod, fn, &in->operands[0]), 32u) ||
            !nv_sem_type_is_ptr_as1(mod,
                                    nv_sem_value_type_id(mod, fn, &in->operands[1])))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "store ");
        if (in->flags & NVMTL_AIR_SEM_INST_FLAG_VOLATILE) nv_tb_puts(tb, "volatile ");
        if (nv_tb_type(tb, mod, in->type_id)) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_putc(tb, ' ');
        if (nv_tb_value_untyped(tb, mod, fn, inst_name, &in->operands[0]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, ", ");
        if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[1]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (in->align) nv_tb_printf(tb, ", align %u", in->align);
        nv_tb_putc(tb, '\n');
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_INST_INSERTVALUE: {
        if (in->operand_count != 2u ||
            !nv_sem_type_is_struct2vec4f32(mod, in->type_id) ||
            in->opcode >= mod->types[in->type_id].field_count ||
            in->flags != 0u ||
            nv_sem_value_type_id(mod, fn, &in->operands[1]) !=
                mod->types[in->type_id].field_types[in->opcode])
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const nvmtl_air_sem_value_t *agg = &in->operands[0];
        if (agg->kind == NVMTL_AIR_SEM_VALUE_CONSTANT) {
            if (agg->index >= mod->const_count ||
                mod->constants[agg->index].kind != NVMTL_AIR_SEM_CONST_UNDEF ||
                mod->constants[agg->index].type_id != in->type_id)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        } else if (agg->kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION) {
            if (agg->index >= fn->inst_count ||
                fn->insts[agg->index].kind != NVMTL_AIR_SEM_INST_INSERTVALUE ||
                fn->insts[agg->index].type_id != in->type_id)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        } else {
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        }
        if (in->operands[1].kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION ||
            in->operands[1].index >= fn->inst_count ||
            fn->insts[in->operands[1].index].kind != NVMTL_AIR_SEM_INST_LOAD)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "insertvalue ");
        if (nv_tb_type(tb, mod, in->type_id)) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_putc(tb, ' ');
        if (nv_tb_value_untyped(tb, mod, fn, inst_name, agg))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, ", ");
        if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[1]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_printf(tb, ", i32 %u\n", in->opcode);
        return NVMTL_AIR_DECODE_OK;
    }
    default:
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    }
}

int nvmtl_air_decode_to_text(const nvmtl_air_sem_module_t *mod,
                             char *out, size_t out_cap, size_t *out_len,
                             nvmtl_air_decode_error_t *err)
{
    if (err) {
        memset(err, 0, sizeof *err);
        err->status = NVMTL_AIR_DECODE_OK;
        err->block_id = NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID;
        err->record_code = UINT32_MAX;
        err->abbrev_id = UINT32_MAX;
    }
    if (out_len) *out_len = 0;
    if (!mod || !out || out_cap == 0u) {
        if (err) err->status = NVMTL_AIR_DECODE_ERR_ARG;
        return NVMTL_AIR_DECODE_ERR_ARG;
    }
    out[0] = 0;
    nv_text_t tb;
    tb.buf = out;
    tb.cap = out_cap;
    tb.len = 0u;
    tb.overflow = 0;
    if (mod->func_count != 1u || mod->type_count == 0u)
        goto invalid;

    if (mod->has_triple) {
        nv_tb_puts(&tb, "target triple = \"");
        nv_tb_escaped(&tb, mod->triple);
        nv_tb_puts(&tb, "\"\n");
    }
    if (mod->has_datalayout) {
        nv_tb_puts(&tb, "target datalayout = \"");
        nv_tb_escaped(&tb, mod->datalayout);
        nv_tb_puts(&tb, "\"\n");
    }
    if (mod->has_triple || mod->has_datalayout) nv_tb_putc(&tb, '\n');

    const nvmtl_air_sem_function_t *fn = &mod->functions[0];
    if (fn->inst_count > NVMTL_AIR_SEM_MAX_INSTRS) goto invalid;
    uint32_t inst_name[NVMTL_AIR_SEM_MAX_INSTRS];
    for (uint32_t i = 0; i < NVMTL_AIR_SEM_MAX_INSTRS; i++)
        inst_name[i] = NVMTL_AIR_SEM_NO_INDEX;
    uint32_t next_name = fn->param_count;
    for (uint32_t i = 0; i < fn->inst_count; i++) {
        if (fn->insts[i].kind == NVMTL_AIR_SEM_INST_STORE) continue;
        if (next_name == UINT32_MAX) goto invalid;
        inst_name[i] = next_name++;
    }
    nv_tb_puts(&tb, "define ");
    if (fn->linkage == NVMTL_AIR_SEM_LINK_INTERNAL) nv_tb_puts(&tb, "internal ");
    else if (fn->linkage != NVMTL_AIR_SEM_LINK_EXTERNAL) goto invalid;
    if (nv_tb_type(&tb, mod, fn->ret_type)) goto invalid;
    nv_tb_puts(&tb, " @");
    nv_tb_puts(&tb, fn->name);
    nv_tb_putc(&tb, '(');
    for (uint32_t i = 0; i < fn->param_count; i++) {
        if (i) nv_tb_puts(&tb, ", ");
        if (nv_tb_type(&tb, mod, fn->param_types[i])) goto invalid;
        nv_tb_printf(&tb, " %%%u", i);
    }
    nv_tb_puts(&tb, ") {\nentry:\n");
    if (fn->inst_count > 0u) {
        for (uint32_t i = 0; i < fn->inst_count; i++) {
            if (nv_tb_inst_line(&tb, mod, fn, inst_name, &fn->insts[i],
                                inst_name[i]))
                goto invalid;
        }
    }
    nv_tb_puts(&tb, "  ret ");
    if (fn->return_void) {
        nv_tb_puts(&tb, "void\n");
    } else if (fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX) {
        if (fn->return_const_index >= mod->const_count) goto invalid;
        if (nv_tb_const(&tb, mod, &mod->constants[fn->return_const_index])) goto invalid;
        nv_tb_putc(&tb, '\n');
    } else {
        int printed = 0;
        for (uint32_t i = 0; i < fn->inst_count; i++) {
            const nvmtl_air_sem_inst_t *in = &fn->insts[i];
            if (in->kind == NVMTL_AIR_SEM_INST_STORE ||
                in->value_id == NVMTL_AIR_SEM_NO_INDEX ||
                in->value_id != fn->return_value_id)
                continue;
            if (inst_name[i] == NVMTL_AIR_SEM_NO_INDEX) goto invalid;
            if (nv_tb_type(&tb, mod, fn->return_type_id)) goto invalid;
            nv_tb_printf(&tb, " %%%u\n", inst_name[i]);
            printed = 1;
            break;
        }
        if (!printed) {
            if (fn->return_value_id < mod->value_count) goto invalid;
            const uint32_t arg_index = fn->return_value_id - mod->value_count;
            if (arg_index >= fn->param_count) goto invalid;
            if (nv_tb_type(&tb, mod, fn->return_type_id)) goto invalid;
            nv_tb_printf(&tb, " %%%u\n", arg_index);
        }
    }
    nv_tb_puts(&tb, "}\n\n");

    if (mod->air_stage == NVMTL_AIR_SEM_STAGE_NONE ||
        mod->air_entry_node >= mod->md_count ||
        mod->metadata[mod->air_entry_node].kind != NVMTL_AIR_SEM_MD_NODE)
        goto invalid;
    uint32_t md_text[NVMTL_AIR_SEM_MAX_METADATA];
    for (uint32_t i = 0; i < NVMTL_AIR_SEM_MAX_METADATA; i++)
        md_text[i] = NVMTL_AIR_SEM_NO_INDEX;
    uint32_t next = 0u;
    for (uint32_t i = 0; i < mod->md_count; i++) {
        if (mod->metadata[i].kind == NVMTL_AIR_SEM_MD_NODE)
            md_text[i] = next++;
    }
    if (mod->air_entry_name[0] == 0)
        goto invalid;
    nv_tb_putc(&tb, '!');
    nv_tb_puts(&tb, mod->air_entry_name);
    nv_tb_printf(&tb, " = !{!%u}\n", md_text[mod->air_entry_node]);
    for (uint32_t i = 0; i < mod->md_count; i++) {
        if (mod->metadata[i].kind != NVMTL_AIR_SEM_MD_NODE) continue;
        nv_tb_printf(&tb, "!%u = !{", md_text[i]);
        const nvmtl_air_sem_md_t *m = &mod->metadata[i];
        for (uint32_t j = 0; j < m->operand_count; j++) {
            if (j) nv_tb_puts(&tb, ", ");
            if (nv_tb_md_operand(&tb, mod, md_text, m->operands[j])) goto invalid;
        }
        nv_tb_puts(&tb, "}\n");
    }
    if (tb.overflow) {
        out[0] = 0;
        if (err) err->status = NVMTL_AIR_DECODE_ERR_OVERSIZE;
        return NVMTL_AIR_DECODE_ERR_OVERSIZE;
    }
    out[tb.len] = 0;
    if (out_len) *out_len = tb.len;
    return NVMTL_AIR_DECODE_OK;

invalid:
    out[0] = 0;
    if (err) err->status = NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
}

int nvmtl_air_decode_semantic_ex(const uint8_t *air, size_t air_size,
                                 uint32_t flags,
                                 nvmtl_air_decode_info_t *info,
                                 nvmtl_air_sem_module_t *mod,
                                 nvmtl_air_decode_error_t *err)
{
    if (!info || !mod) {
        if (err) {
            memset(err, 0, sizeof *err);
            err->status = NVMTL_AIR_DECODE_ERR_ARG;
            err->block_id = NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID;
            err->record_code = UINT32_MAX;
            err->abbrev_id = UINT32_MAX;
        }
        return NVMTL_AIR_DECODE_ERR_ARG;
    }
    memset(info, 0, sizeof *info);
    info->contract_version = NVMTL_AIR_DECODE_CONTRACT_VERSION;
    info->container_kind = UINT32_MAX;
    memset(mod, 0, sizeof *mod);
    if (err) {
        memset(err, 0, sizeof *err);
        err->status = NVMTL_AIR_DECODE_OK;
        err->block_id = NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID;
        err->record_code = UINT32_MAX;
        err->abbrev_id = UINT32_MAX;
    }
    if (flags & ~NVMTL_AIR_SEMANTIC_FLAGS_KNOWN) {
        if (err) err->status = NVMTL_AIR_DECODE_ERR_ARG;
        return NVMTL_AIR_DECODE_ERR_ARG;
    }
    if (!air) {
        if (err) err->status = NVMTL_AIR_DECODE_ERR_ARG;
        return NVMTL_AIR_DECODE_ERR_ARG;
    }
    if (air_size > (size_t)NVMTL_AIR_DECODE_MAX_INPUT_BYTES) {
        if (err) err->status = NVMTL_AIR_DECODE_ERR_OVERSIZE;
        return NVMTL_AIR_DECODE_ERR_OVERSIZE;
    }
    if (air_size == 0u) {
        if (err) err->status = NVMTL_AIR_DECODE_ERR_TRUNCATED;
        return NVMTL_AIR_DECODE_ERR_TRUNCATED;
    }
    nv_state_t *s = (nv_state_t *)calloc(1u, sizeof *s);
    nv_sem_state_t *sem = (nv_sem_state_t *)calloc(1u, sizeof *sem);
    if (!s || !sem) {
        free(s);
        free(sem);
        if (err) err->status = NVMTL_AIR_DECODE_ERR_NOMEM;
        return NVMTL_AIR_DECODE_ERR_NOMEM;
    }
    s->info = info;
    s->err = err;
    s->air = air;
    s->air_size = air_size;
    s->sem = sem;
    sem->flags = flags;
    int rc = nv_parse_container(s, air, air_size);
    if (rc == NVMTL_AIR_DECODE_OK) {
        nv_reader_t r = { air, air_size, info->stream_offset * 8u };
        nv_ctx_t *top = &s->stack[0];
        memset(top, 0, sizeof *top);
        top->block_id = NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID;
        top->abbrev_width = 2u;
        top->block_end_bit = air_size * 8u;
        top->blockinfo_target = UINT32_MAX;
        s->depth = 1u;
        rc = nv_scan_block(s, &r, top, 1);
        if (rc == NVMTL_AIR_DECODE_OK) rc = nv_sem_finalize(s);
        if (rc == NVMTL_AIR_DECODE_OK) {
            *mod = sem->mod;
            if (err) {
                err->status = NVMTL_AIR_DECODE_OK;
                err->bit_offset = r.bit;
                err->byte_offset = r.bit / 8u;
            }
        }
    }
    free(sem);
    free(s);
    return rc;
}

int nvmtl_air_decode_semantic(const uint8_t *air, size_t air_size,
                              nvmtl_air_decode_info_t *info,
                              nvmtl_air_sem_module_t *mod,
                              nvmtl_air_decode_error_t *err)
{
    return nvmtl_air_decode_semantic_ex(air, air_size, NVMTL_AIR_SEMANTIC_FLAG_NONE,
                                        info, mod, err);
}

const char *nvmtl_air_decode_status_str(int status)
{
    switch (status) {
    case NVMTL_AIR_DECODE_OK:                     return "ok";
    case NVMTL_AIR_DECODE_ERR_ARG:                return "argument error";
    case NVMTL_AIR_DECODE_ERR_NOMEM:              return "out of memory";
    case NVMTL_AIR_DECODE_ERR_TRUNCATED:          return "truncated input";
    case NVMTL_AIR_DECODE_ERR_BAD_MAGIC:          return "bad bitcode magic";
    case NVMTL_AIR_DECODE_ERR_BAD_WRAPPER_VERSION: return "unsupported wrapper version";
    case NVMTL_AIR_DECODE_ERR_BAD_WRAPPER_BOUNDS: return "wrapper bounds invalid";
    case NVMTL_AIR_DECODE_ERR_TRAILING_DATA:      return "trailing data";
    case NVMTL_AIR_DECODE_ERR_OVERSIZE:           return "input over size limit";
    case NVMTL_AIR_DECODE_ERR_MALFORMED:          return "malformed bitstream";
    case NVMTL_AIR_DECODE_ERR_BAD_ABBREV:         return "malformed abbreviation";
    case NVMTL_AIR_DECODE_ERR_UNSUPPORTED_ABBREV: return "unsupported abbreviation";
    case NVMTL_AIR_DECODE_ERR_ABBREV_LIMIT:       return "abbreviation limit";
    case NVMTL_AIR_DECODE_ERR_RECORD_LIMIT:       return "record operand limit";
    case NVMTL_AIR_DECODE_ERR_ARRAY_LIMIT:        return "array payload limit";
    case NVMTL_AIR_DECODE_ERR_BLOCK_DEPTH:        return "block depth limit";
    case NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH:       return "block length invalid";
    case NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD: return "unsupported semantic record";
    case NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK:  return "unsupported block";
    case NVMTL_AIR_DECODE_ERR_UNSUPPORTED_VERSION: return "unsupported module version";
    case NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE:  return "invalid reference";
    case NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC: return "unsupported semantic construct";
    case NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT:     return "semantic limit";
    default:                                       return "unknown";
    }
}
