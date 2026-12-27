/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * air_metadata.c - independent bounded AIR metadata block state machine.
 * Pure C11; no allocation, no I/O, no environment, no dynamic loading.
 * Depends read-only on nvmtl_air_decode.h constants/status/error types and on
 * the explicit nvmtl_air_metadata_record_t view supplied by the caller.
 */
#include "air_metadata.h"

#include <string.h>

/* ---- diagnostics -------------------------------------------------------- */

static void md_clear_err(nvmtl_air_decode_error_t *err)
{
    if (!err) return;
    memset(err, 0, sizeof *err);
    err->status = NVMTL_AIR_DECODE_OK;
    err->block_id = NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID;
    err->record_code = UINT32_MAX;
    err->abbrev_id = UINT32_MAX;
}

static int md_fail(nvmtl_air_decode_error_t *err, int status, uint32_t block_id,
                   uint32_t record_code, size_t bit_offset)
{
    if (err) {
        memset(err, 0, sizeof *err);
        err->status = (int32_t)status;
        err->block_id = block_id;
        err->record_code = record_code;
        err->abbrev_id = UINT32_MAX;
        err->bit_offset = bit_offset;
        err->byte_offset = bit_offset / 8u;
    }
    return status;
}

/* ---- small helpers ------------------------------------------------------ */

static int md_printable(uint64_t c)
{
    return c >= 0x20u && c <= 0x7eu;
}

static int md_scope_id_valid(uint32_t scope)
{
    return scope >= 1u && scope <= NVMTL_AIR_METADATA_MAX_FUNCTION_SCOPES;
}

static nvmtl_air_metadata_scope_t *md_find_scope(nvmtl_air_metadata_module_t *mod,
                                                 uint32_t scope_id)
{
    if (!md_scope_id_valid(scope_id)) return NULL;
    uint32_t slotp = mod->scope_slot[scope_id];
    if (slotp == 0u || slotp > mod->scope_count) return NULL;
    return &mod->scopes[slotp - 1u];
}

static nvmtl_air_metadata_scope_t *md_get_scope(nvmtl_air_metadata_module_t *mod,
                                                uint32_t scope_id)
{
    nvmtl_air_metadata_scope_t *s = md_find_scope(mod, scope_id);
    if (s) return s;
    if (!md_scope_id_valid(scope_id) ||
        mod->scope_count >= NVMTL_AIR_METADATA_MAX_FUNCTION_SCOPES)
        return NULL;
    s = &mod->scopes[mod->scope_count];
    memset(s, 0, sizeof *s);
    s->scope_id = scope_id;
    mod->scope_slot[scope_id] = mod->scope_count + 1u;
    mod->scope_count++;
    return s;
}

static int md_add_entry(nvmtl_air_metadata_module_t *mod,
                        uint32_t kind, uint32_t flags, uint32_t scope,
                        uint32_t record_code, size_t bit_offset,
                        nvmtl_air_metadata_scope_t *fn_scope,
                        nvmtl_air_metadata_entry_t **out)
{
    if (mod->entry_count >= NVMTL_AIR_METADATA_MAX_ENTRIES)
        return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    if (fn_scope) {
        if (fn_scope->entry_count == 0u) {
            fn_scope->entry_start = mod->entry_count;
        } else if (fn_scope->entry_start + fn_scope->entry_count != mod->entry_count) {
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        }
    }
    nvmtl_air_metadata_entry_t *e = &mod->entries[mod->entry_count++];
    memset(e, 0, sizeof *e);
    e->kind = kind;
    e->flags = flags;
    e->scope = scope;
    e->record_code = record_code;
    e->bit_offset = bit_offset;
    if (fn_scope) fn_scope->entry_count++;
    if (out) *out = e;
    return NVMTL_AIR_DECODE_OK;
}

static int md_store_string(nvmtl_air_metadata_module_t *mod, const uint8_t *src,
                           uint32_t len, uint32_t *offset_out)
{
    if (len > NVMTL_AIR_METADATA_MAX_STRING_LEN)
        return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    if ((size_t)mod->string_used + (size_t)len + 1u >
        NVMTL_AIR_METADATA_MAX_STRING_POOL_BYTES)
        return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    uint32_t off = mod->string_used;
    for (uint32_t i = 0; i < len; i++) {
        const uint8_t c = src[i];
        if (c < 0x20u || c > 0x7eu) return NVMTL_AIR_DECODE_ERR_MALFORMED;
        mod->string_pool[off + i] = (char)c;
    }
    mod->string_pool[off + len] = '\0';
    mod->string_used += len + 1u;
    *offset_out = off;
    return NVMTL_AIR_DECODE_OK;
}

static int md_hdr_vbr6(const uint8_t *hdr, size_t hdr_size, size_t *bit_pos,
                       uint64_t *out)
{
    uint64_t value = 0;
    unsigned shift = 0;
    unsigned chunks = 0;
    const size_t limit_bits = hdr_size * 8u;
    for (;;) {
        if (*bit_pos > limit_bits || limit_bits - *bit_pos < 6u)
            return NVMTL_AIR_DECODE_ERR_TRUNCATED;
        uint64_t chunk = 0;
        for (unsigned i = 0; i < 6u; i++) {
            const size_t b = *bit_pos + i;
            if ((hdr[b >> 3] >> (b & 7u)) & 1u)
                chunk |= (uint64_t)1u << i;
        }
        *bit_pos += 6u;
        if (++chunks > 12u) return NVMTL_AIR_DECODE_ERR_MALFORMED;
        const uint64_t payload = chunk & 0x1fu;
        const int cont = (int)((chunk >> 5) & 1u);
        if (shift >= 64u) {
            if (payload != 0u) return NVMTL_AIR_DECODE_ERR_MALFORMED;
        } else if (shift + 5u > 64u) {
            if ((payload >> (64u - shift)) != 0u)
                return NVMTL_AIR_DECODE_ERR_MALFORMED;
            value |= payload << shift;
        } else {
            value |= payload << shift;
        }
        shift += 5u;
        if (!cont) break;
    }
    *out = value;
    return NVMTL_AIR_DECODE_OK;
}

static int md_str_eq(const char *a, const char *b)
{
    return strcmp(a, b) == 0;
}

/* ---- block 15 record parsers ------------------------------------------- */

static int md_parse_strings(nvmtl_air_metadata_module_t *mod,
                            const nvmtl_air_metadata_record_t *rec,
                            uint32_t scope, nvmtl_air_metadata_scope_t *fn_scope,
                            nvmtl_air_decode_error_t *err)
{
    const uint32_t block = NVMTL_AIR_METADATA_BLOCK_ID;
    if (rec->payload_kind != NVMTL_AIR_METADATA_PAYLOAD_BLOB)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block, rec->record_code,
                       rec->bit_offset);
    if (rec->operand_count != 2u || !rec->operands)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block, rec->record_code,
                       rec->bit_offset);
    if (rec->blob == NULL && rec->blob_size != 0u)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_TRUNCATED, block, rec->record_code,
                       rec->bit_offset);
    const uint64_t n64 = rec->operands[0];
    const uint64_t hdr64 = rec->operands[1];
    if (n64 > NVMTL_AIR_METADATA_MAX_STRINGS_PER_TABLE)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, block,
                       rec->record_code, rec->bit_offset);
    if (hdr64 > NVMTL_AIR_METADATA_MAX_STRING_TABLE_BYTES ||
        rec->blob_size > NVMTL_AIR_METADATA_MAX_STRING_TABLE_BYTES)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, block,
                       rec->record_code, rec->bit_offset);
    if (hdr64 > rec->blob_size)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_TRUNCATED, block, rec->record_code,
                       rec->bit_offset);
    const uint32_t n = (uint32_t)n64;
    const size_t hdr_size = (size_t)hdr64;
    if (mod->entry_count + n > NVMTL_AIR_METADATA_MAX_ENTRIES)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, block,
                       rec->record_code, rec->bit_offset);
    if (n == 0u) {
        if (hdr_size != 0u || rec->blob_size != 0u)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block,
                           rec->record_code, rec->bit_offset);
        return NVMTL_AIR_DECODE_OK;
    }
    uint32_t lengths[NVMTL_AIR_METADATA_MAX_STRINGS_PER_TABLE];
    size_t bit = 0;
    uint64_t total = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t len = 0;
        int rc = md_hdr_vbr6(rec->blob, hdr_size, &bit, &len);
        if (rc)
            return md_fail(err, rc, block, rec->record_code, rec->bit_offset);
        if (len > NVMTL_AIR_METADATA_MAX_STRING_LEN)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, block,
                           rec->record_code, rec->bit_offset);
        total += len;
        if (total > (uint64_t)(rec->blob_size - hdr_size))
            return md_fail(err, NVMTL_AIR_DECODE_ERR_TRUNCATED, block,
                           rec->record_code, rec->bit_offset);
        lengths[i] = (uint32_t)len;
    }
    const size_t used_bytes = (bit + 7u) / 8u;
    const size_t expect_hdr = ((used_bytes + 3u) / 4u) * 4u;
    if (hdr_size != expect_hdr)
        return md_fail(err, hdr_size < expect_hdr
                               ? NVMTL_AIR_DECODE_ERR_TRUNCATED
                               : NVMTL_AIR_DECODE_ERR_MALFORMED,
                       block, rec->record_code, rec->bit_offset);
    for (size_t b = bit; b < hdr_size * 8u; b++) {
        if ((rec->blob[b >> 3] >> (b & 7u)) & 1u)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block,
                           rec->record_code, rec->bit_offset);
    }
    const uint64_t payload_bytes = (uint64_t)(rec->blob_size - hdr_size);
    if (total != payload_bytes)
        return md_fail(err, total > payload_bytes
                               ? NVMTL_AIR_DECODE_ERR_TRUNCATED
                               : NVMTL_AIR_DECODE_ERR_MALFORMED,
                       block, rec->record_code, rec->bit_offset);
    size_t pos = hdr_size;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t len = lengths[i];
        uint32_t off = 0;
        int rc = md_store_string(mod, rec->blob + pos, len, &off);
        if (rc)
            return md_fail(err, rc, block, rec->record_code, rec->bit_offset);
        nvmtl_air_metadata_entry_t *e = NULL;
        rc = md_add_entry(mod, NVMTL_AIR_SEM_MD_STRING, 0u, scope,
                          rec->record_code, rec->bit_offset, fn_scope, &e);
        if (rc)
            return md_fail(err, rc, block, rec->record_code, rec->bit_offset);
        e->string_offset = off;
        e->string_len = len;
        pos += len;
    }
    return NVMTL_AIR_DECODE_OK;
}

static int md_parse_inline_string(nvmtl_air_metadata_module_t *mod,
                                  const nvmtl_air_metadata_record_t *rec,
                                  uint32_t scope, nvmtl_air_metadata_scope_t *fn_scope,
                                  nvmtl_air_decode_error_t *err)
{
    const uint32_t block = NVMTL_AIR_METADATA_BLOCK_ID;
    if (rec->payload_kind == NVMTL_AIR_METADATA_PAYLOAD_BLOB)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block, rec->record_code,
                       rec->bit_offset);
    if (rec->operand_count > NVMTL_AIR_METADATA_MAX_STRING_LEN)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, block,
                       rec->record_code, rec->bit_offset);
    if (rec->operand_count > 0u && !rec->operands)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block, rec->record_code,
                       rec->bit_offset);
    uint8_t tmp[NVMTL_AIR_METADATA_MAX_STRING_LEN];
    for (uint32_t i = 0; i < rec->operand_count; i++) {
        if (!md_printable(rec->operands[i]))
            return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block,
                           rec->record_code, rec->bit_offset);
        tmp[i] = (uint8_t)rec->operands[i];
    }
    uint32_t off = 0;
    int rc = md_store_string(mod, tmp, rec->operand_count, &off);
    if (rc)
        return md_fail(err, rc, block, rec->record_code, rec->bit_offset);
    nvmtl_air_metadata_entry_t *e = NULL;
    rc = md_add_entry(mod, NVMTL_AIR_SEM_MD_STRING, 0u, scope,
                      rec->record_code, rec->bit_offset, fn_scope, &e);
    if (rc)
        return md_fail(err, rc, block, rec->record_code, rec->bit_offset);
    e->string_offset = off;
    e->string_len = rec->operand_count;
    return NVMTL_AIR_DECODE_OK;
}

static int md_parse_value(nvmtl_air_metadata_module_t *mod,
                          const nvmtl_air_metadata_record_t *rec,
                          uint32_t scope, nvmtl_air_metadata_scope_t *fn_scope,
                          nvmtl_air_decode_error_t *err)
{
    const uint32_t block = NVMTL_AIR_METADATA_BLOCK_ID;
    if (rec->payload_kind == NVMTL_AIR_METADATA_PAYLOAD_BLOB ||
        rec->operand_count != 2u || !rec->operands)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block, rec->record_code,
                       rec->bit_offset);
    if (scope == 0u && mod->_index_deltas_seen)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block, rec->record_code,
                       rec->bit_offset);
    if (rec->operands[0] > UINT32_MAX || rec->operands[1] > UINT32_MAX)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, block,
                       rec->record_code, rec->bit_offset);
    nvmtl_air_metadata_entry_t *e = NULL;
    int rc = md_add_entry(mod, NVMTL_AIR_SEM_MD_VALUE, 0u, scope,
                          rec->record_code, rec->bit_offset, fn_scope, &e);
    if (rc)
        return md_fail(err, rc, block, rec->record_code, rec->bit_offset);
    e->value_type_id = (uint32_t)rec->operands[0];
    e->value_id = (uint32_t)rec->operands[1];
    return NVMTL_AIR_DECODE_OK;
}

static int md_parse_node(nvmtl_air_metadata_module_t *mod,
                         const nvmtl_air_metadata_record_t *rec,
                         uint32_t scope, nvmtl_air_metadata_scope_t *fn_scope,
                         int distinct, nvmtl_air_decode_error_t *err)
{
    const uint32_t block = NVMTL_AIR_METADATA_BLOCK_ID;
    if (rec->payload_kind == NVMTL_AIR_METADATA_PAYLOAD_BLOB)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block, rec->record_code,
                       rec->bit_offset);
    if (scope == 0u && mod->_index_deltas_seen)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block, rec->record_code,
                       rec->bit_offset);
    if (rec->operand_count > NVMTL_AIR_METADATA_MAX_NODE_OPERANDS)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, block,
                       rec->record_code, rec->bit_offset);
    if (rec->operand_count > 0u && !rec->operands)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block, rec->record_code,
                       rec->bit_offset);
    if ((size_t)mod->operand_used + rec->operand_count >
        NVMTL_AIR_METADATA_MAX_OPERANDS)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, block,
                       rec->record_code, rec->bit_offset);
    for (uint32_t i = 0; i < rec->operand_count; i++) {
        if (rec->operands[i] == 0u) continue;
        if (rec->operands[i] > (uint64_t)INT32_MAX + 1u)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, block,
                           rec->record_code, rec->bit_offset);
    }
    const uint32_t op_off = mod->operand_used;
    for (uint32_t i = 0; i < rec->operand_count; i++) {
        if (rec->operands[i] == 0u)
            mod->operands[op_off + i] = -1;
        else
            mod->operands[op_off + i] = (int32_t)(rec->operands[i] - 1u);
    }
    nvmtl_air_metadata_entry_t *e = NULL;
    int rc = md_add_entry(mod, NVMTL_AIR_SEM_MD_NODE,
                          distinct ? NVMTL_AIR_METADATA_ENTRY_FLAG_DISTINCT : 0u,
                          scope, rec->record_code, rec->bit_offset, fn_scope, &e);
    if (rc)
        return md_fail(err, rc, block, rec->record_code, rec->bit_offset);
    mod->operand_used += rec->operand_count;
    e->operand_offset = op_off;
    e->operand_count = rec->operand_count;
    return NVMTL_AIR_DECODE_OK;
}

static int md_parse_name(nvmtl_air_metadata_module_t *mod,
                         const nvmtl_air_metadata_record_t *rec,
                         uint32_t scope, nvmtl_air_decode_error_t *err)
{
    const uint32_t block = NVMTL_AIR_METADATA_BLOCK_ID;
    if (scope != 0u)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, block,
                       rec->record_code, rec->bit_offset);
    if (rec->payload_kind == NVMTL_AIR_METADATA_PAYLOAD_BLOB)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block, rec->record_code,
                       rec->bit_offset);
    if (mod->_pending_name)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block, rec->record_code,
                       rec->bit_offset);
    if (rec->operand_count == 0u || !rec->operands)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block, rec->record_code,
                       rec->bit_offset);
    if (rec->operand_count >= NVMTL_AIR_METADATA_MAX_NAME_LEN)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, block,
                       rec->record_code, rec->bit_offset);
    for (uint32_t i = 0; i < rec->operand_count; i++) {
        if (!md_printable(rec->operands[i]))
            return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block,
                           rec->record_code, rec->bit_offset);
        mod->_pending_name_buf[i] = (char)rec->operands[i];
    }
    mod->_pending_name_buf[rec->operand_count] = '\0';
    for (uint32_t i = 0; i < mod->named_count; i++) {
        if (md_str_eq(mod->named[i].name, mod->_pending_name_buf))
            return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block,
                           rec->record_code, rec->bit_offset);
    }
    mod->_pending_name = 1u;
    mod->_pending_name_bit_offset = rec->bit_offset;
    return NVMTL_AIR_DECODE_OK;
}

static int md_parse_named_node(nvmtl_air_metadata_module_t *mod,
                               const nvmtl_air_metadata_record_t *rec,
                               uint32_t scope, nvmtl_air_decode_error_t *err)
{
    const uint32_t block = NVMTL_AIR_METADATA_BLOCK_ID;
    if (scope != 0u)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, block,
                       rec->record_code, rec->bit_offset);
    if (rec->payload_kind == NVMTL_AIR_METADATA_PAYLOAD_BLOB)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block, rec->record_code,
                       rec->bit_offset);
    if (!mod->_pending_name)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block, rec->record_code,
                       rec->bit_offset);
    if (rec->operand_count == 0u || !rec->operands)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block, rec->record_code,
                       rec->bit_offset);
    if (rec->operand_count > NVMTL_AIR_METADATA_MAX_NAMED_REFS_PER)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, block,
                       rec->record_code, rec->bit_offset);
    if (mod->named_count >= NVMTL_AIR_METADATA_MAX_NAMED ||
        (size_t)mod->named_ref_used + rec->operand_count >
            NVMTL_AIR_METADATA_MAX_NAMED_REFS_TOTAL)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, block,
                       rec->record_code, rec->bit_offset);
    for (uint32_t i = 0; i < rec->operand_count; i++) {
        if (rec->operands[i] > UINT32_MAX)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, block,
                           rec->record_code, rec->bit_offset);
    }
    nvmtl_air_metadata_named_t *n = &mod->named[mod->named_count];
    memset(n, 0, sizeof *n);
    for (uint32_t i = 0; i < NVMTL_AIR_METADATA_MAX_NAME_LEN; i++)
        n->name[i] = mod->_pending_name_buf[i];
    n->name[NVMTL_AIR_METADATA_MAX_NAME_LEN - 1u] = '\0';
    n->ref_offset = mod->named_ref_used;
    n->ref_count = rec->operand_count;
    n->bit_offset = rec->bit_offset;
    for (uint32_t i = 0; i < rec->operand_count; i++)
        mod->named_refs[mod->named_ref_used + i] = (uint32_t)rec->operands[i];
    mod->named_ref_used += rec->operand_count;
    mod->named_count++;
    mod->_pending_name = 0u;
    mod->_pending_name_bit_offset = 0u;
    return NVMTL_AIR_DECODE_OK;
}

static int md_module_has_defs(const nvmtl_air_metadata_module_t *mod)
{
    for (uint32_t i = 0; i < mod->entry_count; i++) {
        const nvmtl_air_metadata_entry_t *e = &mod->entries[i];
        if (e->scope == 0u && (e->kind == NVMTL_AIR_SEM_MD_VALUE ||
                               e->kind == NVMTL_AIR_SEM_MD_NODE))
            return 1;
    }
    return 0;
}

static int md_parse_index_span(nvmtl_air_metadata_module_t *mod,
                               const nvmtl_air_metadata_record_t *rec,
                               nvmtl_air_decode_error_t *err)
{
    const uint32_t block = NVMTL_AIR_METADATA_BLOCK_ID;
    if (rec->payload_kind != NVMTL_AIR_METADATA_PAYLOAD_NONE ||
        rec->operand_count != 2u || !rec->operands)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block, rec->record_code,
                       rec->bit_offset);
    if (mod->_index_span_seen || mod->_index_deltas_seen ||
        mod->_pending_name || mod->named_count != 0u || md_module_has_defs(mod))
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block, rec->record_code,
                       rec->bit_offset);
    if (rec->operands[1] != 0u)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block, rec->record_code,
                       rec->bit_offset);
    mod->_index_span_seen = 1u;
    mod->_index_span_bits = rec->operands[0];
    mod->_index_span_bit_offset = rec->bit_offset;
    return NVMTL_AIR_DECODE_OK;
}

static int md_parse_index_deltas(nvmtl_air_metadata_module_t *mod,
                                 const nvmtl_air_metadata_record_t *rec,
                                 nvmtl_air_decode_error_t *err)
{
    const uint32_t block = NVMTL_AIR_METADATA_BLOCK_ID;
    if (rec->payload_kind == NVMTL_AIR_METADATA_PAYLOAD_BLOB ||
        rec->operand_count == 0u || !rec->operands)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block, rec->record_code,
                       rec->bit_offset);
    if (rec->operand_count > NVMTL_AIR_METADATA_MAX_INDEX_ENTRIES)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, block,
                       rec->record_code, rec->bit_offset);
    if (mod->_index_deltas_seen || !mod->_index_span_seen ||
        mod->_pending_name || mod->named_count != 0u)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block, rec->record_code,
                       rec->bit_offset);
    uint32_t di = 0u;
    size_t first_bit = 0u;
    size_t prev_bit = 0u;
    for (uint32_t i = 0; i < mod->entry_count; i++) {
        const nvmtl_air_metadata_entry_t *e = &mod->entries[i];
        if (e->scope != 0u) continue;
        if (e->kind != NVMTL_AIR_SEM_MD_VALUE && e->kind != NVMTL_AIR_SEM_MD_NODE)
            continue;
        if (di == 0u) {
            first_bit = e->bit_offset;
        } else if (e->bit_offset < prev_bit) {
            return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block,
                           rec->record_code, rec->bit_offset);
        }
        if (di >= rec->operand_count)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block,
                           rec->record_code, rec->bit_offset);
        const uint64_t expect =
            (di == 0u) ? 0u : (uint64_t)(e->bit_offset - prev_bit);
        if (rec->operands[di] != expect)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block,
                           rec->record_code, rec->bit_offset);
        prev_bit = e->bit_offset;
        di++;
    }
    if (di == 0u || di != rec->operand_count)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block,
                       rec->record_code, rec->bit_offset);
    if (rec->bit_offset < first_bit ||
        mod->_index_span_bit_offset >= first_bit)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block,
                       rec->record_code, rec->bit_offset);
    const uint64_t expect_span = (uint64_t)(rec->bit_offset - first_bit);
    if (mod->_index_span_bits != expect_span)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, block,
                       rec->record_code, rec->bit_offset);
    mod->_index_deltas_seen = 1u;
    mod->_index_deltas_bit_offset = rec->bit_offset;
    mod->_index_validated = 1u;
    return NVMTL_AIR_DECODE_OK;
}

/* ---- feed --------------------------------------------------------------- */

void nvmtl_air_metadata_init(nvmtl_air_metadata_module_t *mod)
{
    if (!mod) return;
    memset(mod, 0, sizeof *mod);
    mod->contract_version = NVMTL_AIR_METADATA_CONTRACT_VERSION;
}

int nvmtl_air_metadata_feed_record(nvmtl_air_metadata_module_t *mod,
                                   const nvmtl_air_metadata_record_t *rec,
                                   nvmtl_air_decode_error_t *err)
{
    md_clear_err(err);
    if (!mod || !rec || mod->contract_version != NVMTL_AIR_METADATA_CONTRACT_VERSION)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_ARG,
                       rec ? rec->block_id : NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID,
                       rec ? rec->record_code : UINT32_MAX,
                       rec ? rec->bit_offset : 0u);
    if (mod->finalized)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_ARG, rec->block_id, rec->record_code,
                       rec->bit_offset);
    if (rec->payload_kind > NVMTL_AIR_METADATA_PAYLOAD_BLOB)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, rec->block_id,
                       rec->record_code, rec->bit_offset);
    if (rec->operand_count > 0u && rec->operands == NULL)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_ARG, rec->block_id, rec->record_code,
                       rec->bit_offset);
    if (rec->payload_kind == NVMTL_AIR_METADATA_PAYLOAD_BLOB &&
        rec->blob == NULL && rec->blob_size != 0u)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_TRUNCATED, rec->block_id,
                       rec->record_code, rec->bit_offset);

    if (rec->block_id == NVMTL_AIR_METADATA_KIND_BLOCK_ID) {
        if (rec->scope != 0u)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, rec->block_id,
                           rec->record_code, rec->bit_offset);
    } else if (rec->block_id == NVMTL_AIR_METADATA_BLOCK_ID ||
               rec->block_id == NVMTL_AIR_METADATA_ATTACHMENT_BLOCK_ID) {
        if (rec->block_id == NVMTL_AIR_METADATA_ATTACHMENT_BLOCK_ID &&
            rec->scope == 0u)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           rec->block_id, rec->record_code, rec->bit_offset);
        if (rec->scope == 0u) {
            if (mod->_function_started)
                return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, rec->block_id,
                               rec->record_code, rec->bit_offset);
        } else {
            if (!md_scope_id_valid(rec->scope))
                return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, rec->block_id,
                               rec->record_code, rec->bit_offset);
            if (!mod->_function_started) {
                mod->_function_started = 1u;
                mod->module_entry_count = mod->entry_count;
            }
        }
    } else {
        return md_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK, rec->block_id,
                       rec->record_code, rec->bit_offset);
    }

    if (rec->block_id == NVMTL_AIR_METADATA_KIND_BLOCK_ID) {
        if (rec->record_code != NVMTL_AIR_METADATA_CODE_KIND)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, rec->block_id,
                           rec->record_code, rec->bit_offset);
        if (rec->payload_kind != NVMTL_AIR_METADATA_PAYLOAD_NONE ||
            rec->operand_count < 2u || !rec->operands)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, rec->block_id,
                           rec->record_code, rec->bit_offset);
        const uint32_t name_len = rec->operand_count - 1u;
        if (name_len >= NVMTL_AIR_METADATA_MAX_KIND_NAME)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, rec->block_id,
                           rec->record_code, rec->bit_offset);
        if (rec->operands[0] >= NVMTL_AIR_METADATA_MAX_KINDS)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, rec->block_id,
                           rec->record_code, rec->bit_offset);
        const uint32_t kid = (uint32_t)rec->operands[0];
        if (mod->kind_present[kid])
            return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, rec->block_id,
                           rec->record_code, rec->bit_offset);
        for (uint32_t i = 0; i < name_len; i++) {
            if (!md_printable(rec->operands[1u + i]))
                return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, rec->block_id,
                               rec->record_code, rec->bit_offset);
            mod->kind_names[kid][i] = (char)rec->operands[1u + i];
        }
        mod->kind_names[kid][name_len] = '\0';
        mod->kind_present[kid] = 1u;
        mod->kind_count++;
        return NVMTL_AIR_DECODE_OK;
    }

    if (rec->block_id == NVMTL_AIR_METADATA_ATTACHMENT_BLOCK_ID) {
        if (rec->record_code != NVMTL_AIR_METADATA_CODE_ATTACHMENT)
            return md_fail(err,
                           (rec->record_code >= 1u && rec->record_code <= 49u)
                               ? NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC
                               : NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           rec->block_id, rec->record_code, rec->bit_offset);
        if (rec->payload_kind != NVMTL_AIR_METADATA_PAYLOAD_NONE ||
            rec->operand_count < 3u || (rec->operand_count & 1u) == 0u ||
            !rec->operands)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED, rec->block_id,
                           rec->record_code, rec->bit_offset);
        const uint32_t pairs = (rec->operand_count - 1u) / 2u;
        if (pairs > NVMTL_AIR_METADATA_MAX_ATTACH_PAIRS_PER_RECORD)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, rec->block_id,
                           rec->record_code, rec->bit_offset);
        if (rec->operands[0] > UINT32_MAX)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, rec->block_id,
                           rec->record_code, rec->bit_offset);
        for (uint32_t i = 0; i < pairs; i++) {
            if (rec->operands[1u + 2u * i] > UINT32_MAX ||
                rec->operands[2u + 2u * i] > UINT32_MAX)
                return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               rec->block_id, rec->record_code, rec->bit_offset);
        }
        if (mod->attachment_record_count >= NVMTL_AIR_METADATA_MAX_ATTACH_RECORDS ||
            (size_t)mod->attachment_pair_count + pairs >
                NVMTL_AIR_METADATA_MAX_ATTACH_PAIRS)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, rec->block_id,
                           rec->record_code, rec->bit_offset);
        if (!md_get_scope(mod, rec->scope))
            return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, rec->block_id,
                           rec->record_code, rec->bit_offset);
        nvmtl_air_metadata_attach_record_t *ar =
            &mod->attach_records[mod->attachment_record_count++];
        ar->scope_id = rec->scope;
        ar->position = (uint32_t)rec->operands[0];
        ar->pair_offset = mod->attachment_pair_count;
        ar->pair_count = pairs;
        ar->bit_offset = rec->bit_offset;
        for (uint32_t i = 0; i < pairs; i++) {
            nvmtl_air_metadata_attach_pair_t *p =
                &mod->attach_pairs[mod->attachment_pair_count++];
            p->kind_id = (uint32_t)rec->operands[1u + 2u * i];
            p->md_ref = (uint32_t)rec->operands[2u + 2u * i];
        }
        return NVMTL_AIR_DECODE_OK;
    }

    nvmtl_air_metadata_scope_t *fn_scope = NULL;
    if (rec->scope != 0u) {
        fn_scope = md_get_scope(mod, rec->scope);
        if (!fn_scope)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, rec->block_id,
                           rec->record_code, rec->bit_offset);
    }
    const uint32_t scope_id = rec->scope;

    switch (rec->record_code) {
    case NVMTL_AIR_METADATA_CODE_STRING_OLD:
        return md_parse_inline_string(mod, rec, scope_id, fn_scope, err);
    case NVMTL_AIR_METADATA_CODE_STRINGS:
        return md_parse_strings(mod, rec, scope_id, fn_scope, err);
    case NVMTL_AIR_METADATA_CODE_VALUE:
        return md_parse_value(mod, rec, scope_id, fn_scope, err);
    case NVMTL_AIR_METADATA_CODE_NODE:
        return md_parse_node(mod, rec, scope_id, fn_scope, 0, err);
    case NVMTL_AIR_METADATA_CODE_DISTINCT_NODE:
        return md_parse_node(mod, rec, scope_id, fn_scope, 1, err);
    case NVMTL_AIR_METADATA_CODE_NAME:
        return md_parse_name(mod, rec, rec->scope, err);
    case NVMTL_AIR_METADATA_CODE_NAMED_NODE:
        return md_parse_named_node(mod, rec, rec->scope, err);
    case NVMTL_AIR_METADATA_CODE_INDEX_SPAN:
        if (rec->scope != 0u)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, rec->block_id,
                           rec->record_code, rec->bit_offset);
        return md_parse_index_span(mod, rec, err);
    case NVMTL_AIR_METADATA_CODE_INDEX_DELTAS:
        if (rec->scope != 0u)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, rec->block_id,
                           rec->record_code, rec->bit_offset);
        return md_parse_index_deltas(mod, rec, err);
    default:
        if (rec->record_code >= 1u && rec->record_code <= 49u)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, rec->block_id,
                           rec->record_code, rec->bit_offset);
        return md_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD, rec->block_id,
                       rec->record_code, rec->bit_offset);
    }
}

/* ---- finalize ----------------------------------------------------------- */

int nvmtl_air_metadata_finalize(nvmtl_air_metadata_module_t *mod,
                                nvmtl_air_decode_error_t *err)
{
    md_clear_err(err);
    if (!mod || mod->contract_version != NVMTL_AIR_METADATA_CONTRACT_VERSION)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_ARG,
                       NVMTL_AIR_METADATA_BLOCK_ID, UINT32_MAX, 0u);
    if (mod->finalized) return NVMTL_AIR_DECODE_OK;
    if (mod->_pending_name)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                       NVMTL_AIR_METADATA_BLOCK_ID,
                       NVMTL_AIR_METADATA_CODE_NAME,
                       mod->_pending_name_bit_offset);
    if (mod->_index_span_seen != mod->_index_deltas_seen ||
        (mod->_index_span_seen && !mod->_index_validated))
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                       NVMTL_AIR_METADATA_BLOCK_ID,
                       mod->_index_span_seen ? NVMTL_AIR_METADATA_CODE_INDEX_DELTAS
                                             : NVMTL_AIR_METADATA_CODE_INDEX_SPAN,
                       mod->_index_span_seen ? mod->_index_span_bit_offset : 0u);
    if (!mod->_function_started)
        mod->module_entry_count = mod->entry_count;
    const uint32_t M = mod->module_entry_count;
    if (M > mod->entry_count) return NVMTL_AIR_DECODE_ERR_MALFORMED;

    uint32_t refs[NVMTL_AIR_METADATA_MAX_ENTRIES];
    memset(refs, 0, sizeof refs);
    mod->string_count = mod->value_count = mod->node_count = 0u;
    mod->distinct_node_count = mod->null_operand_count = 0u;
    mod->forward_reference_count = mod->self_reference_count = 0u;
    mod->reference_edge_count = mod->shared_entry_count = 0u;
    mod->attachment_module_refs = mod->attachment_local_refs = 0u;
    mod->index_record_count = mod->_index_validated ? 2u : 0u;

    for (uint32_t i = 0; i < M; i++) {
        nvmtl_air_metadata_entry_t *e = &mod->entries[i];
        if (e->scope != 0u)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NVMTL_AIR_METADATA_BLOCK_ID, e->record_code, e->bit_offset);
        if (e->kind == NVMTL_AIR_SEM_MD_STRING) {
            mod->string_count++;
        } else if (e->kind == NVMTL_AIR_SEM_MD_VALUE) {
            mod->value_count++;
        } else if (e->kind == NVMTL_AIR_SEM_MD_NODE) {
            if (e->flags & NVMTL_AIR_METADATA_ENTRY_FLAG_DISTINCT)
                mod->distinct_node_count++;
            else
                mod->node_count++;
            for (uint32_t k = 0; k < e->operand_count; k++) {
                const int32_t raw = mod->operands[e->operand_offset + k];
                if (raw < 0) { mod->null_operand_count++; continue; }
                const uint32_t uid = (uint32_t)raw;
                if (uid >= M)
                    return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NVMTL_AIR_METADATA_BLOCK_ID, e->record_code,
                                   e->bit_offset);
                if (uid == i) mod->self_reference_count++;
                else if (uid > i) mod->forward_reference_count++;
                refs[uid]++;
                mod->reference_edge_count++;
            }
        }
    }
    for (uint32_t i = 0; i < mod->named_count; i++) {
        const nvmtl_air_metadata_named_t *n = &mod->named[i];
        for (uint32_t k = 0; k < n->ref_count; k++) {
            const uint32_t r = mod->named_refs[n->ref_offset + k];
            if (r >= M)
                return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NVMTL_AIR_METADATA_BLOCK_ID,
                               NVMTL_AIR_METADATA_CODE_NAMED_NODE, n->bit_offset);
            if (mod->entries[r].kind != NVMTL_AIR_SEM_MD_NODE)
                return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NVMTL_AIR_METADATA_BLOCK_ID,
                               NVMTL_AIR_METADATA_CODE_NAMED_NODE, n->bit_offset);
            refs[r]++;
            mod->reference_edge_count++;
        }
    }
    for (uint32_t si = 0; si < mod->scope_count; si++) {
        const nvmtl_air_metadata_scope_t *sc = &mod->scopes[si];
        if (sc->entry_start > mod->entry_count ||
            sc->entry_count > mod->entry_count - sc->entry_start)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NVMTL_AIR_METADATA_BLOCK_ID, UINT32_MAX, 0u);
        const uint32_t L = sc->entry_count;
        const uint32_t start = sc->entry_start;
        for (uint32_t li = 0; li < L; li++) {
            nvmtl_air_metadata_entry_t *e = &mod->entries[start + li];
            if (e->scope != sc->scope_id)
                return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NVMTL_AIR_METADATA_BLOCK_ID, e->record_code,
                               e->bit_offset);
            if (e->kind == NVMTL_AIR_SEM_MD_STRING) {
                mod->string_count++;
            } else if (e->kind == NVMTL_AIR_SEM_MD_VALUE) {
                mod->value_count++;
            } else if (e->kind == NVMTL_AIR_SEM_MD_NODE) {
                if (e->flags & NVMTL_AIR_METADATA_ENTRY_FLAG_DISTINCT)
                    mod->distinct_node_count++;
                else
                    mod->node_count++;
                for (uint32_t k = 0; k < e->operand_count; k++) {
                    const int32_t raw = mod->operands[e->operand_offset + k];
                    if (raw < 0) { mod->null_operand_count++; continue; }
                    const uint32_t uid = (uint32_t)raw;
                    uint32_t target = 0u;
                    if (uid < M) {
                        target = uid;
                    } else {
                        const uint32_t li2 = uid - M;
                        if (li2 >= L)
                            return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                           NVMTL_AIR_METADATA_BLOCK_ID,
                                           e->record_code, e->bit_offset);
                        if (li2 == li) mod->self_reference_count++;
                        else if (li2 > li) mod->forward_reference_count++;
                        target = start + li2;
                    }
                    refs[target]++;
                    mod->reference_edge_count++;
                }
            }
        }
        for (uint32_t ri = 0; ri < mod->attachment_record_count; ri++) {
            const nvmtl_air_metadata_attach_record_t *ar =
                &mod->attach_records[ri];
            if (ar->scope_id != sc->scope_id) continue;
            for (uint32_t pi = 0; pi < ar->pair_count; pi++) {
                const nvmtl_air_metadata_attach_pair_t *p =
                    &mod->attach_pairs[ar->pair_offset + pi];
                if (p->kind_id >= NVMTL_AIR_METADATA_MAX_KINDS ||
                    !mod->kind_present[p->kind_id])
                    return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NVMTL_AIR_METADATA_ATTACHMENT_BLOCK_ID,
                                   NVMTL_AIR_METADATA_CODE_ATTACHMENT,
                                   ar->bit_offset);
                uint32_t target = 0u;
                if (p->md_ref < M) {
                    target = p->md_ref;
                    mod->attachment_module_refs++;
                } else {
                    const uint32_t li = p->md_ref - M;
                    if (li >= L)
                        return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                       NVMTL_AIR_METADATA_ATTACHMENT_BLOCK_ID,
                                       NVMTL_AIR_METADATA_CODE_ATTACHMENT,
                                       ar->bit_offset);
                    target = start + li;
                    mod->attachment_local_refs++;
                }
                if (mod->entries[target].kind != NVMTL_AIR_SEM_MD_NODE)
                    return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NVMTL_AIR_METADATA_ATTACHMENT_BLOCK_ID,
                                   NVMTL_AIR_METADATA_CODE_ATTACHMENT,
                                   ar->bit_offset);
                refs[target]++;
                mod->reference_edge_count++;
            }
        }
    }
    for (uint32_t i = 0; i < mod->entry_count; i++)
        if (refs[i] >= 2u) mod->shared_entry_count++;
    mod->finalized = 1u;
    return NVMTL_AIR_DECODE_OK;
}

/* ---- AIR entry binding -------------------------------------------------- */

static int md_bind_resolve(const nvmtl_air_metadata_module_t *mod,
                           const nvmtl_air_metadata_entry_t *e, uint32_t k,
                           uint32_t *idx_out, nvmtl_air_decode_error_t *err,
                           uint32_t block_id, uint32_t record_code, size_t bit_offset)
{
    const int32_t raw = mod->operands[e->operand_offset + k];
    if (raw < 0)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, block_id,
                       record_code, bit_offset);
    const uint32_t idx = (uint32_t)raw;
    if (idx >= mod->module_entry_count)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, block_id,
                       record_code, bit_offset);
    *idx_out = idx;
    return NVMTL_AIR_DECODE_OK;
}

static int md_bind_check_key_pair(const nvmtl_air_metadata_module_t *mod,
                                  const nvmtl_air_metadata_entry_t *d,
                                  const char *key, uint32_t *count_out,
                                  nvmtl_air_decode_error_t *err)
{
    uint32_t hits = 0u;
    for (uint32_t k = 0; k < d->operand_count; k++) {
        const int32_t raw = mod->operands[d->operand_offset + k];
        if (raw < 0) continue;
        const uint32_t idx = (uint32_t)raw;
        if (idx >= mod->module_entry_count) continue;
        const nvmtl_air_metadata_entry_t *ke = &mod->entries[idx];
        if (ke->kind != NVMTL_AIR_SEM_MD_STRING) continue;
        const char *s = &mod->string_pool[ke->string_offset];
        if (!md_str_eq(s, key)) continue;
        hits++;
        if (k + 1u >= d->operand_count)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NVMTL_AIR_METADATA_BLOCK_ID, d->record_code, d->bit_offset);
        const int32_t vraw = mod->operands[d->operand_offset + k + 1u];
        if (vraw < 0)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NVMTL_AIR_METADATA_BLOCK_ID, d->record_code, d->bit_offset);
        const uint32_t vidx = (uint32_t)vraw;
        if (vidx >= mod->module_entry_count ||
            mod->entries[vidx].kind != NVMTL_AIR_SEM_MD_STRING ||
            mod->entries[vidx].string_len == 0u)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NVMTL_AIR_METADATA_BLOCK_ID, d->record_code, d->bit_offset);
    }
    *count_out = hits;
    return NVMTL_AIR_DECODE_OK;
}

int nvmtl_air_metadata_bind_entry(const nvmtl_air_metadata_module_t *mod,
                                  uint32_t expected_param_count,
                                  nvmtl_air_metadata_entry_binding_t *out,
                                  nvmtl_air_decode_error_t *err)
{
    md_clear_err(err);
    if (!mod || !out || mod->contract_version != NVMTL_AIR_METADATA_CONTRACT_VERSION)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_ARG,
                       NVMTL_AIR_METADATA_BLOCK_ID, UINT32_MAX, 0u);
    memset(out, 0, sizeof *out);
    out->expected_param_count = expected_param_count;
    if (!mod->finalized)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_ARG,
                       NVMTL_AIR_METADATA_BLOCK_ID, UINT32_MAX, 0u);

    uint32_t stage = NVMTL_AIR_SEM_STAGE_NONE;
    uint32_t stage_hits = 0u;
    uint32_t stage_named = 0u;
    for (uint32_t i = 0; i < mod->named_count; i++) {
        const nvmtl_air_metadata_named_t *n = &mod->named[i];
        uint32_t s = NVMTL_AIR_SEM_STAGE_NONE;
        if (md_str_eq(n->name, "air.kernel")) s = NVMTL_AIR_SEM_STAGE_KERNEL;
        else if (md_str_eq(n->name, "air.vertex")) s = NVMTL_AIR_SEM_STAGE_VERTEX;
        else if (md_str_eq(n->name, "air.fragment")) s = NVMTL_AIR_SEM_STAGE_FRAGMENT;
        if (s != NVMTL_AIR_SEM_STAGE_NONE) {
            stage = s;
            stage_named = i;
            stage_hits++;
        }
    }
    if (stage_hits != 1u)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                       NVMTL_AIR_METADATA_BLOCK_ID, NVMTL_AIR_METADATA_CODE_NAME,
                       stage_hits ? mod->named[stage_named].bit_offset : 0u);
    const nvmtl_air_metadata_named_t *sn = &mod->named[stage_named];
    if (sn->ref_count != 1u)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                       NVMTL_AIR_METADATA_BLOCK_ID,
                       NVMTL_AIR_METADATA_CODE_NAMED_NODE, sn->bit_offset);
    const uint32_t entry_idx = mod->named_refs[sn->ref_offset];
    if (entry_idx >= mod->module_entry_count ||
        mod->entries[entry_idx].kind != NVMTL_AIR_SEM_MD_NODE)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                       NVMTL_AIR_METADATA_BLOCK_ID,
                       NVMTL_AIR_METADATA_CODE_NAMED_NODE, sn->bit_offset);
    const nvmtl_air_metadata_entry_t *entry = &mod->entries[entry_idx];
    if (entry->operand_count < 3u)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                       NVMTL_AIR_METADATA_BLOCK_ID, entry->record_code,
                       entry->bit_offset);
    if (entry->operand_count > 4u)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                       NVMTL_AIR_METADATA_BLOCK_ID, entry->record_code,
                       entry->bit_offset);

    uint32_t fn_idx = 0u, out_idx = 0u, in_idx = 0u;
    int rc = md_bind_resolve(mod, entry, 0u, &fn_idx, err,
                             NVMTL_AIR_METADATA_BLOCK_ID, entry->record_code,
                             entry->bit_offset);
    if (rc) return rc;
    rc = md_bind_resolve(mod, entry, 1u, &out_idx, err,
                         NVMTL_AIR_METADATA_BLOCK_ID, entry->record_code,
                         entry->bit_offset);
    if (rc) return rc;
    rc = md_bind_resolve(mod, entry, 2u, &in_idx, err,
                         NVMTL_AIR_METADATA_BLOCK_ID, entry->record_code,
                         entry->bit_offset);
    if (rc) return rc;
    if (mod->entries[fn_idx].kind != NVMTL_AIR_SEM_MD_VALUE ||
        mod->entries[out_idx].kind != NVMTL_AIR_SEM_MD_NODE ||
        mod->entries[in_idx].kind != NVMTL_AIR_SEM_MD_NODE)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                       NVMTL_AIR_METADATA_BLOCK_ID, entry->record_code,
                       entry->bit_offset);
    int early = 0;
    if (entry->operand_count == 4u) {
        uint32_t opt_idx = 0u;
        rc = md_bind_resolve(mod, entry, 3u, &opt_idx, err,
                             NVMTL_AIR_METADATA_BLOCK_ID, entry->record_code,
                             entry->bit_offset);
        if (rc) return rc;
        const nvmtl_air_metadata_entry_t *oe = &mod->entries[opt_idx];
        if (stage != NVMTL_AIR_SEM_STAGE_FRAGMENT ||
            oe->kind != NVMTL_AIR_SEM_MD_STRING ||
            !md_str_eq(&mod->string_pool[oe->string_offset],
                       "early_fragment_tests"))
            return md_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NVMTL_AIR_METADATA_BLOCK_ID, entry->record_code,
                           entry->bit_offset);
        early = 1;
    }

    const nvmtl_air_metadata_entry_t *outs = &mod->entries[out_idx];
    if (outs->operand_count > NVMTL_AIR_METADATA_MAX_ENTRY_OUTPUTS)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                       NVMTL_AIR_METADATA_BLOCK_ID, outs->record_code,
                       outs->bit_offset);
    for (uint32_t i = 0; i < outs->operand_count; i++) {
        uint32_t idx = 0u;
        rc = md_bind_resolve(mod, outs, i, &idx, err,
                             NVMTL_AIR_METADATA_BLOCK_ID, outs->record_code,
                             outs->bit_offset);
        if (rc) return rc;
        if (mod->entries[idx].kind != NVMTL_AIR_SEM_MD_NODE)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NVMTL_AIR_METADATA_BLOCK_ID, outs->record_code,
                           outs->bit_offset);
        out->output_nodes[i] = idx;
    }
    out->output_count = outs->operand_count;

    const nvmtl_air_metadata_entry_t *ins = &mod->entries[in_idx];
    if (ins->operand_count > NVMTL_AIR_METADATA_MAX_ENTRY_ARGS)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                       NVMTL_AIR_METADATA_BLOCK_ID, ins->record_code,
                       ins->bit_offset);
    for (uint32_t i = 0; i < ins->operand_count; i++) {
        uint32_t didx = 0u;
        rc = md_bind_resolve(mod, ins, i, &didx, err,
                             NVMTL_AIR_METADATA_BLOCK_ID, ins->record_code,
                             ins->bit_offset);
        if (rc) return rc;
        const nvmtl_air_metadata_entry_t *d = &mod->entries[didx];
        if (d->kind != NVMTL_AIR_SEM_MD_NODE || d->operand_count == 0u)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NVMTL_AIR_METADATA_BLOCK_ID, ins->record_code,
                           ins->bit_offset);
        uint32_t first_idx = 0u;
        rc = md_bind_resolve(mod, d, 0u, &first_idx, err,
                             NVMTL_AIR_METADATA_BLOCK_ID, d->record_code,
                             d->bit_offset);
        if (rc) return rc;
        if (mod->entries[first_idx].kind != NVMTL_AIR_SEM_MD_VALUE)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NVMTL_AIR_METADATA_BLOCK_ID, d->record_code,
                           d->bit_offset);
        uint32_t type_hits = 0u, name_hits = 0u;
        rc = md_bind_check_key_pair(mod, d, "air.arg_type_name", &type_hits, err);
        if (rc) return rc;
        rc = md_bind_check_key_pair(mod, d, "air.arg_name", &name_hits, err);
        if (rc) return rc;
        if (type_hits != 1u || name_hits != 1u)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NVMTL_AIR_METADATA_BLOCK_ID, d->record_code,
                           d->bit_offset);
        out->input_nodes[i] = didx;
    }
    out->input_count = ins->operand_count;
    if (expected_param_count != NVMTL_AIR_METADATA_PARAM_COUNT_UNKNOWN &&
        out->input_count != expected_param_count)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                       NVMTL_AIR_METADATA_BLOCK_ID, entry->record_code,
                       entry->bit_offset);
    out->stage = stage;
    out->entry_node = entry_idx;
    out->function_value_node = fn_idx;
    out->outputs_node = out_idx;
    out->inputs_node = in_idx;
    out->has_early_fragment_tests = early;
    return NVMTL_AIR_DECODE_OK;
}

int nvmtl_air_metadata_export_sem_md(const nvmtl_air_metadata_module_t *mod,
                                     uint32_t entry_index,
                                     nvmtl_air_sem_md_t *out,
                                     nvmtl_air_decode_error_t *err)
{
    md_clear_err(err);
    if (!mod || !out || mod->contract_version != NVMTL_AIR_METADATA_CONTRACT_VERSION)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_ARG,
                       NVMTL_AIR_METADATA_BLOCK_ID, UINT32_MAX, 0u);
    if (!mod->finalized)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_ARG,
                       NVMTL_AIR_METADATA_BLOCK_ID, UINT32_MAX, 0u);
    if (entry_index >= mod->entry_count)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                       NVMTL_AIR_METADATA_BLOCK_ID, UINT32_MAX, 0u);
    const nvmtl_air_metadata_entry_t *e = &mod->entries[entry_index];
    memset(out, 0, sizeof *out);
    if (e->scope != 0u)
        return md_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                       NVMTL_AIR_METADATA_BLOCK_ID, e->record_code, e->bit_offset);
    if (e->kind == NVMTL_AIR_SEM_MD_STRING) {
        if (e->string_len >= NVMTL_AIR_SEM_MAX_STRING)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NVMTL_AIR_METADATA_BLOCK_ID, e->record_code,
                           e->bit_offset);
        for (uint32_t i = 0; i <= e->string_len; i++)
            out->string[i] = mod->string_pool[e->string_offset + i];
        out->kind = NVMTL_AIR_SEM_MD_STRING;
        return NVMTL_AIR_DECODE_OK;
    }
    if (e->kind == NVMTL_AIR_SEM_MD_VALUE) {
        out->kind = NVMTL_AIR_SEM_MD_VALUE;
        out->value_type_id = e->value_type_id;
        out->value_id = e->value_id;
        return NVMTL_AIR_DECODE_OK;
    }
    if (e->kind == NVMTL_AIR_SEM_MD_NODE) {
        if (e->flags & NVMTL_AIR_METADATA_ENTRY_FLAG_DISTINCT)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NVMTL_AIR_METADATA_BLOCK_ID, e->record_code,
                           e->bit_offset);
        if (e->operand_count > NVMTL_AIR_SEM_MAX_MD_OPERANDS)
            return md_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NVMTL_AIR_METADATA_BLOCK_ID, e->record_code,
                           e->bit_offset);
        out->kind = NVMTL_AIR_SEM_MD_NODE;
        out->operand_count = e->operand_count;
        for (uint32_t i = 0; i < e->operand_count; i++)
            out->operands[i] = mod->operands[e->operand_offset + i];
        return NVMTL_AIR_DECODE_OK;
    }
    return md_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                   NVMTL_AIR_METADATA_BLOCK_ID, e->record_code, e->bit_offset);
}

/* ---- read-only accessors ------------------------------------------------ */

const char *nvmtl_air_metadata_entry_string(const nvmtl_air_metadata_module_t *mod,
                                            uint32_t entry_index)
{
    if (!mod || entry_index >= mod->entry_count) return NULL;
    const nvmtl_air_metadata_entry_t *e = &mod->entries[entry_index];
    if (e->kind != NVMTL_AIR_SEM_MD_STRING) return NULL;
    if ((size_t)e->string_offset + e->string_len + 1u > mod->string_used ||
        mod->string_used > NVMTL_AIR_METADATA_MAX_STRING_POOL_BYTES)
        return NULL;
    return &mod->string_pool[e->string_offset];
}

const char *nvmtl_air_metadata_kind_name(const nvmtl_air_metadata_module_t *mod,
                                         uint32_t kind_id)
{
    if (!mod || kind_id >= NVMTL_AIR_METADATA_MAX_KINDS ||
        !mod->kind_present[kind_id])
        return NULL;
    return mod->kind_names[kind_id];
}

int nvmtl_air_metadata_entry_operand(const nvmtl_air_metadata_module_t *mod,
                                     uint32_t entry_index, uint32_t operand_index,
                                     int32_t *raw_out)
{
    if (!mod || entry_index >= mod->entry_count || !raw_out)
        return 0;
    const nvmtl_air_metadata_entry_t *e = &mod->entries[entry_index];
    if (e->kind != NVMTL_AIR_SEM_MD_NODE || operand_index >= e->operand_count)
        return 0;
    *raw_out = mod->operands[e->operand_offset + operand_index];
    return 1;
}
