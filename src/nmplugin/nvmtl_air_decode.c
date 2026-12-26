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

#include <stddef.h>
#include <stdint.h>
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
    nv_global_abbrev_t global[NVMTL_AIR_DECODE_MAX_GLOBAL_ABBREVS];
    uint32_t           global_count;
    nv_ctx_t           stack[NVMTL_AIR_DECODE_MAX_DEPTH];
    uint32_t           depth;
    nvmtl_air_decode_info_t  *info;
    nvmtl_air_decode_error_t *err;
    const uint8_t     *air;
    size_t             air_size;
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
    uint64_t ops[NVMTL_AIR_DECODE_MAX_RECORD_OPERANDS];
    uint8_t  payload_kind;
    uint32_t payload_len;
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

static int nv_decode_payload(nv_reader_t *r, const nv_op_t *elem, uint8_t kind,
                             nv_record_t *rec)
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
        r->bit += bits;
        rc = nv_rd_align32(r);
        if (rc) return rc;
        rec->payload_kind = NV_PAYLOAD_BLOB;
        rec->payload_len = (uint32_t)len64;
        return NVMTL_AIR_DECODE_OK;
    }
    if (kind == NV_PAYLOAD_ARRAY) {
        if (len64 > NVMTL_AIR_DECODE_MAX_ARRAY_ELEMENTS)
            return NVMTL_AIR_DECODE_ERR_ARRAY_LIMIT;
        for (uint64_t i = 0; i < len64; i++) {
            uint64_t v = 0;
            rc = nv_decode_scalar(r, elem, &v);
            if (rc) return rc;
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
    if (ctx->block_id != NVMTL_AIR_DECODE_BLOCKINFO_BLOCK_ID ||
        !nv_is_supported_record_code(rec->code)) {
        nv_set_err(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, ctx->block_id,
                   rec->code, UINT32_MAX, r->bit);
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD;
    }
    if (nops64 > NVMTL_AIR_DECODE_MAX_RECORD_OPERANDS)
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
    if (ctx->block_id != NVMTL_AIR_DECODE_BLOCKINFO_BLOCK_ID ||
        !nv_is_supported_record_code(rec->code)) {
        nv_set_err(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, ctx->block_id,
                   rec->code, abbrev_id, r->bit);
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD;
    }
    for (uint32_t i = 1u; i < ab->field_count; i++) {
        if (rec->count >= NVMTL_AIR_DECODE_MAX_RECORD_OPERANDS)
            return NVMTL_AIR_DECODE_ERR_RECORD_LIMIT;
        uint64_t v = 0;
        rc = nv_decode_scalar(r, &ab->fields[i], &v);
        if (rc) return rc;
        rec->ops[rec->count++] = v;
    }
    if (ab->payload_kind != NV_PAYLOAD_NONE) {
        rc = nv_decode_payload(r, &ab->payload_elem, ab->payload_kind, rec);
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
            nv_ctx_t *child = &s->stack[s->depth++];
            memset(child, 0, sizeof *child);
            child->block_id = hdr.block_id;
            child->abbrev_width = hdr.abbrev_width;
            child->block_end_bit = hdr.end_bit;
            child->blockinfo_target = UINT32_MAX;
            s->info->blocks_total++;
            if (hdr.block_id == NVMTL_AIR_DECODE_BLOCKINFO_BLOCK_ID)
                s->info->blockinfo_blocks++;
            rc = nv_scan_block(s, r, child, 0);
            s->depth--;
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
                if (rc != NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD)
                    nv_set_err(s, rc, ctx->block_id, rec.code, UINT32_MAX, id_bit);
                return rc;
            }
            rc = nv_handle_record(s, ctx, &rec);
            if (rc) {
                if (rc != NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD)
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
            if (rc != NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD)
                nv_set_err(s, rc, ctx->block_id, rec.code, id, id_bit);
            return rc;
        }
        rc = nv_handle_record(s, ctx, &rec);
        if (rc) {
            if (rc != NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD)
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
    default:                                       return "unknown";
    }
}
