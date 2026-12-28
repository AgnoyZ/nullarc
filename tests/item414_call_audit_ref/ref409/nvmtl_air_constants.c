/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_constants.c - independent CONSTANTS_BLOCK (block 11) record
 * decoder for the LLVM-free AIR path. Pure C, no I/O, no environment read,
 * no dynamic loading, no subprocess, no LLVM/Vulkan/RADV dependency.
 */
#include "nvmtl_air_constants.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

static int nv_const_fail(nvmtl_air_decode_error_t *err, int status,
                         uint32_t record_code, size_t bit_offset)
{
    if (err) {
        err->status = (int32_t)status;
        err->block_id = NVMTL_AIR_CONSTANTS_BLOCK_ID;
        err->record_code = record_code;
        err->abbrev_id = UINT32_MAX;
        err->bit_offset = bit_offset;
        err->byte_offset = bit_offset / 8u;
    }
    return status;
}

static int nv_const_ok(nvmtl_air_decode_error_t *err, uint32_t record_code,
                       size_t bit_offset)
{
    if (err) {
        err->status = NVMTL_AIR_DECODE_OK;
        err->block_id = NVMTL_AIR_CONSTANTS_BLOCK_ID;
        err->record_code = record_code;
        err->abbrev_id = UINT32_MAX;
        err->bit_offset = bit_offset;
        err->byte_offset = bit_offset / 8u;
    }
    return NVMTL_AIR_DECODE_OK;
}

static int nv_type_kind_is_value(uint32_t kind)
{
    switch (kind) {
    case NVMTL_AIR_SEM_TYPE_INTEGER:
    case NVMTL_AIR_SEM_TYPE_FLOAT:
    case NVMTL_AIR_SEM_TYPE_HALF:
    case NVMTL_AIR_SEM_TYPE_POINTER:
    case NVMTL_AIR_SEM_TYPE_VECTOR:
    case NVMTL_AIR_SEM_TYPE_ARRAY:
    case NVMTL_AIR_SEM_TYPE_STRUCT:
        return 1;
    default:
        return 0;
    }
}

static uint64_t nv_width_mask(uint32_t width)
{
    if (width == 0u) return 0u;
    if (width >= 64u) return UINT64_MAX;
    return (((uint64_t)1u) << width) - 1u;
}

/* Validate a SETTYPE target against the borrowed read-only type table. */
static int nv_type_validate(const nvmtl_air_sem_type_t *types,
                            uint32_t type_count, uint32_t tid)
{
    if (!types || tid >= type_count)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_type_t *t = &types[tid];
    switch (t->kind) {
    case NVMTL_AIR_SEM_TYPE_INTEGER:
        if (t->int_bits == 0u) return NVMTL_AIR_DECODE_ERR_MALFORMED;
        if (t->int_bits > 64u) return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        return NVMTL_AIR_DECODE_OK;
    case NVMTL_AIR_SEM_TYPE_FLOAT:
        if (t->float_bits == 0u) return NVMTL_AIR_DECODE_ERR_MALFORMED;
        if (t->float_bits != 32u) return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        return NVMTL_AIR_DECODE_OK;
    case NVMTL_AIR_SEM_TYPE_HALF:
        return NVMTL_AIR_DECODE_OK;
    case NVMTL_AIR_SEM_TYPE_POINTER:
        if (t->pointee_type != NVMTL_AIR_CONSTANTS_NO_INDEX &&
            t->pointee_type >= type_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        return NVMTL_AIR_DECODE_OK;
    case NVMTL_AIR_SEM_TYPE_VECTOR: {
        if (t->elem_count == 0u) return NVMTL_AIR_DECODE_ERR_MALFORMED;
        if (t->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES)
            return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
        if (t->elem_type >= type_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const uint32_t ek = types[t->elem_type].kind;
        if (ek != NVMTL_AIR_SEM_TYPE_INTEGER &&
            ek != NVMTL_AIR_SEM_TYPE_FLOAT &&
            ek != NVMTL_AIR_SEM_TYPE_HALF)
            return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_TYPE_ARRAY:
        if (t->array_len > NVMTL_AIR_SEM_MAX_ARRAY_ELEMENTS)
            return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
        if (t->elem_type >= type_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (!nv_type_kind_is_value(types[t->elem_type].kind))
            return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        return NVMTL_AIR_DECODE_OK;
    case NVMTL_AIR_SEM_TYPE_STRUCT:
        if (t->field_count > NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS)
            return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
        for (uint32_t i = 0; i < t->field_count; i++) {
            if (t->field_types[i] >= type_count)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            if (!nv_type_kind_is_value(types[t->field_types[i]].kind))
                return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        }
        return NVMTL_AIR_DECODE_OK;
    default:
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    }
}

static uint64_t nv_type_width_rec(const nvmtl_air_sem_type_t *types,
                                  uint32_t type_count, uint32_t tid,
                                  unsigned depth)
{
    if (!types || tid >= type_count || depth > 8u) return 0u;
    const nvmtl_air_sem_type_t *t = &types[tid];
    switch (t->kind) {
    case NVMTL_AIR_SEM_TYPE_INTEGER:
        return t->int_bits <= 64u ? (uint64_t)t->int_bits : 0u;
    case NVMTL_AIR_SEM_TYPE_FLOAT:
        return t->float_bits == 32u ? 32u : 0u;
    case NVMTL_AIR_SEM_TYPE_HALF:
        return 16u;
    case NVMTL_AIR_SEM_TYPE_POINTER:
        return 0u;
    case NVMTL_AIR_SEM_TYPE_VECTOR: {
        if (t->elem_count == 0u || t->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES)
            return 0u;
        const uint64_t ew = nv_type_width_rec(types, type_count, t->elem_type,
                                              depth + 1u);
        if (ew == 0u || ew > (uint64_t)UINT32_MAX / t->elem_count) return 0u;
        return ew * t->elem_count;
    }
    case NVMTL_AIR_SEM_TYPE_ARRAY: {
        if (t->array_len > NVMTL_AIR_SEM_MAX_ARRAY_ELEMENTS) return 0u;
        const uint64_t ew = nv_type_width_rec(types, type_count, t->elem_type,
                                              depth + 1u);
        if (ew == 0u || (t->array_len != 0u &&
                         ew > (uint64_t)UINT32_MAX / t->array_len))
            return 0u;
        return ew * t->array_len;
    }
    case NVMTL_AIR_SEM_TYPE_STRUCT: {
        uint64_t total = 0u;
        for (uint32_t i = 0; i < t->field_count; i++) {
            const uint64_t fw = nv_type_width_rec(types, type_count,
                                                  t->field_types[i], depth + 1u);
            if (fw == 0u || fw > (uint64_t)UINT32_MAX - total) return 0u;
            total += fw;
        }
        return total;
    }
    default:
        return 0u;
    }
}

static uint32_t nv_type_width_u32(const nvmtl_air_sem_type_t *types,
                                  uint32_t type_count, uint32_t tid)
{
    const uint64_t w = nv_type_width_rec(types, type_count, tid, 0u);
    return w <= (uint64_t)UINT32_MAX ? (uint32_t)w : 0u;
}

static int64_t nv_decode_signed(uint64_t v)
{
    if ((v & 1u) == 0u) return (int64_t)(v >> 1);
    if (v != 1u) return -(int64_t)(v >> 1);
    return INT64_MIN;
}

/* Read-only type compatibility for an AGGREGATE reference. */
static int nv_ref_type_compatible(const nvmtl_air_sem_type_t *types,
                                  uint32_t type_count, uint32_t expected_tid,
                                  uint32_t target_tid, uint32_t is_constant)
{
    if (expected_tid >= type_count || target_tid >= type_count) return 0;
    if (expected_tid == target_tid) return 1;
    const nvmtl_air_sem_type_t *expected = &types[expected_tid];
    if (expected->kind != NVMTL_AIR_SEM_TYPE_POINTER) return 0;
    if (expected->pointee_type != NVMTL_AIR_CONSTANTS_NO_INDEX) {
        /* Legacy typed pointer: a function/global value id is typed with its
         * pointee (for example fn type id) in the enclosing value list. */
        return expected->pointee_type == target_tid;
    }
    /* Opaque pointer: accept non-constant address-like prior values. */
    if (is_constant) return 0;
    const uint32_t tk = types[target_tid].kind;
    return tk == NVMTL_AIR_SEM_TYPE_POINTER || tk == NVMTL_AIR_SEM_TYPE_FUNCTION;
}

/* ---- Item 362: bounded overflow-free GEP layout/index validation ---- */

typedef struct {
    uint64_t size;
    uint32_t align;
} nv_gep_layout_t;

static int nv_gep_checked_add(uint64_t a, uint64_t b, uint64_t *out)
{
    if (b > UINT64_MAX - a) return 0;
    *out = a + b;
    return 1;
}

static int nv_gep_checked_mul(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a != 0u && b > UINT64_MAX / a) return 0;
    *out = a * b;
    return 1;
}

static int nv_gep_align_up(uint64_t v, uint32_t align, uint64_t *out)
{
    if (align == 0u) return 0;
    const uint64_t a = (uint64_t)align;
    const uint64_t rem = v % a;
    if (rem == 0u) {
        *out = v;
        return 1;
    }
    if (a - rem > UINT64_MAX - v) return 0;
    *out = v + (a - rem);
    return 1;
}

static int nv_gep_vec_align(uint64_t size, uint32_t *align_out)
{
    if (size == 0u || size > NVMTL_AIR_CONSTANTS_MAX_GEP_BYTES)
        return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    uint64_t a = 1u;
    while (a < size) {
        if (a > (UINT64_C(1) << 30)) return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
        a <<= 1;
    }
    if (a > (uint64_t)UINT32_MAX) return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    *align_out = (uint32_t)a;
    return NVMTL_AIR_DECODE_OK;
}

/*
 * Bounded layout model for GEP traversal: scalar integer widths observed in
 * AIR (i1/i8/i16/i32/i64), half/f32, vector, array and packed/unpacked
 * struct. Pointer fields are deliberately not modeled (safety boundary
 * unclear); recursion depth, array/vector sizes and every multiplication,
 * addition and alignment step are checked against overflow and a byte cap.
 */
static int nv_gep_layout_rec(const nvmtl_air_sem_type_t *types,
                             uint32_t type_count, uint32_t tid,
                             uint32_t depth, uint32_t *anc,
                             nv_gep_layout_t *out)
{
    if (!types || tid >= type_count) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    if (depth >= NVMTL_AIR_CONSTANTS_MAX_GEP_DEPTH)
        return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    for (uint32_t i = 0u; i < depth; i++)
        if (anc[i] == tid) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    anc[depth] = tid;
    const nvmtl_air_sem_type_t *t = &types[tid];
    switch (t->kind) {
    case NVMTL_AIR_SEM_TYPE_INTEGER:
        switch (t->int_bits) {
        case 1u:
        case 8u:  out->size = 1u; out->align = 1u; return NVMTL_AIR_DECODE_OK;
        case 16u: out->size = 2u; out->align = 2u; return NVMTL_AIR_DECODE_OK;
        case 32u: out->size = 4u; out->align = 4u; return NVMTL_AIR_DECODE_OK;
        case 64u: out->size = 8u; out->align = 8u; return NVMTL_AIR_DECODE_OK;
        default:  return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        }
    case NVMTL_AIR_SEM_TYPE_FLOAT:
        if (t->float_bits != 32u)
            return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        out->size = 4u; out->align = 4u;
        return NVMTL_AIR_DECODE_OK;
    case NVMTL_AIR_SEM_TYPE_HALF:
        out->size = 2u; out->align = 2u;
        return NVMTL_AIR_DECODE_OK;
    case NVMTL_AIR_SEM_TYPE_POINTER:
        /* Pointer-field layout is not established by the sampled evidence. */
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    case NVMTL_AIR_SEM_TYPE_VECTOR: {
        if (t->elem_count == 0u || t->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES)
            return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
        nv_gep_layout_t el;
        int rc = nv_gep_layout_rec(types, type_count, t->elem_type,
                                   depth + 1u, anc, &el);
        if (rc != NVMTL_AIR_DECODE_OK) return rc;
        uint64_t total = 0u;
        if (!nv_gep_checked_mul(el.size, t->elem_count, &total) ||
            total > NVMTL_AIR_CONSTANTS_MAX_GEP_BYTES)
            return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
        uint32_t align = 0u;
        rc = nv_gep_vec_align(total, &align);
        if (rc != NVMTL_AIR_DECODE_OK) return rc;
        out->size = total; out->align = align;
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_TYPE_ARRAY: {
        if (t->array_len == 0u)
            return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        if (t->array_len > NVMTL_AIR_SEM_MAX_ARRAY_ELEMENTS)
            return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
        nv_gep_layout_t el;
        int rc = nv_gep_layout_rec(types, type_count, t->elem_type,
                                   depth + 1u, anc, &el);
        if (rc != NVMTL_AIR_DECODE_OK) return rc;
        uint64_t total = 0u;
        if (!nv_gep_checked_mul(el.size, t->array_len, &total) ||
            total > NVMTL_AIR_CONSTANTS_MAX_GEP_BYTES)
            return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
        out->size = total; out->align = el.align;
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_TYPE_STRUCT: {
        if (t->field_count == 0u)
            return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        if (t->field_count > NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS)
            return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
        uint64_t cur = 0u;
        uint32_t max_align = 1u;
        for (uint32_t i = 0u; i < t->field_count; i++) {
            nv_gep_layout_t fl;
            int rc = nv_gep_layout_rec(types, type_count, t->field_types[i],
                                       depth + 1u, anc, &fl);
            if (rc != NVMTL_AIR_DECODE_OK) return rc;
            if (!t->is_packed) {
                if (fl.align > max_align) max_align = fl.align;
                if (!nv_gep_align_up(cur, fl.align, &cur))
                    return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
            }
            if (!nv_gep_checked_add(cur, fl.size, &cur) ||
                cur > NVMTL_AIR_CONSTANTS_MAX_GEP_BYTES)
                return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
        }
        if (!t->is_packed) {
            if (!nv_gep_align_up(cur, max_align, &cur) ||
                cur > NVMTL_AIR_CONSTANTS_MAX_GEP_BYTES)
                return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
        }
        out->size = cur;
        out->align = t->is_packed ? 1u : max_align;
        return NVMTL_AIR_DECODE_OK;
    }
    default:
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    }
}

static int nv_gep_struct_field(const nvmtl_air_sem_type_t *types,
                               uint32_t type_count, uint32_t struct_tid,
                               uint32_t field_index, uint64_t *offset_out,
                               uint32_t *field_tid_out)
{
    if (!types || struct_tid >= type_count)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_type_t *st = &types[struct_tid];
    if (st->kind != NVMTL_AIR_SEM_TYPE_STRUCT)
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    if (field_index >= st->field_count)
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    uint64_t cur = 0u;
    for (uint32_t i = 0u; i <= field_index; i++) {
        uint32_t ftid = st->field_types[i];
        uint32_t anc[NVMTL_AIR_CONSTANTS_MAX_GEP_DEPTH];
        nv_gep_layout_t fl;
        int rc = nv_gep_layout_rec(types, type_count, ftid, 0u, anc, &fl);
        if (rc != NVMTL_AIR_DECODE_OK) return rc;
        if (!st->is_packed) {
            if (!nv_gep_align_up(cur, fl.align, &cur))
                return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
        }
        if (i == field_index) {
            *offset_out = cur;
            *field_tid_out = ftid;
            return NVMTL_AIR_DECODE_OK;
        }
        if (!nv_gep_checked_add(cur, fl.size, &cur) ||
            cur > NVMTL_AIR_CONSTANTS_MAX_GEP_BYTES)
            return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    }
    return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
}

static int nv_gep_resolve_index(const nvmtl_air_constants_t *state,
                                uint32_t idx_tid, uint64_t raw_vid,
                                int64_t *value_out)
{
    if (raw_vid > (uint64_t)UINT32_MAX)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const uint32_t idx_vid = (uint32_t)raw_vid;
    const uint32_t type_count = state->view.type_count;
    uint32_t tid = NVMTL_AIR_CONSTANTS_NO_INDEX;
    uint32_t kind = NVMTL_AIR_CONSTANTS_KIND_NONE;
    uint64_t bits = 0u;
    int64_t sval = 0;
    if (idx_vid < state->view.value_base) {
        if (!state->view.resolve_prior_value)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (state->view.resolve_prior_value(state->view.resolve_ctx, idx_vid,
                                            &tid, &kind, &bits, &sval) != 0)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (tid >= type_count || tid != idx_tid)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    } else {
        const uint32_t idx = idx_vid - state->view.value_base;
        if (idx >= state->const_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE; /* self/forward */
        const nvmtl_air_constants_value_t *iv = &state->values[idx];
        if (iv->type_id != idx_tid)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        kind = iv->kind;
        bits = iv->bits;
        sval = iv->signed_value;
    }
    if (kind == NVMTL_AIR_CONSTANTS_KIND_ZERO) {
        if (bits != 0u || sval != 0)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        *value_out = 0;
        return NVMTL_AIR_DECODE_OK;
    }
    if (kind != NVMTL_AIR_CONSTANTS_KIND_INTEGER)
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    const nvmtl_air_sem_type_t *it = &state->view.types[idx_tid];
    const uint32_t width = it->int_bits;
    if (width == 0u || width > 64u)
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    if (width < 64u) {
        const int64_t minv = -(int64_t)((UINT64_C(1) << (width - 1u)));
        const int64_t maxv = (int64_t)((UINT64_C(1) << (width - 1u)) - 1u);
        if (sval < minv || sval > maxv)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
    }
    if (bits != (((uint64_t)sval) & nv_width_mask(width)))
        return NVMTL_AIR_DECODE_ERR_MALFORMED;
    *value_out = sval;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_gep_decode_record(nvmtl_air_constants_t *state,
                                const nvmtl_air_constants_record_t *record,
                                nvmtl_air_constants_value_t *v)
{
    const nvmtl_air_sem_type_t *types = state->view.types;
    const uint32_t type_count = state->view.type_count;
    const uint64_t *ops = record->operands;
    const uint32_t nops = record->operand_count;
    if (record->payload_kind != NVMTL_AIR_CONSTANTS_PAYLOAD_NONE)
        return NVMTL_AIR_DECODE_ERR_MALFORMED;
    if (nops < 5u || (nops & 1u) == 0u)
        return NVMTL_AIR_DECODE_ERR_MALFORMED;
    const uint32_t k = (nops - 3u) / 2u;
    if (k > NVMTL_AIR_CONSTANTS_MAX_GEP_INDICES)
        return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    if (ops[0] > (uint64_t)UINT32_MAX || ops[1] > (uint64_t)UINT32_MAX)
        return NVMTL_AIR_DECODE_ERR_MALFORMED;
    const uint32_t src_tid = (uint32_t)ops[0];
    const uint32_t base_tid = (uint32_t)ops[1];
    int rc = nv_type_validate(types, type_count, src_tid);
    if (rc != NVMTL_AIR_DECODE_OK) return rc;
    rc = nv_type_validate(types, type_count, base_tid);
    if (rc != NVMTL_AIR_DECODE_OK) return rc;
    const nvmtl_air_sem_type_t *bt = &types[base_tid];
    const nvmtl_air_sem_type_t *ct = &types[state->current_type_id];
    if (bt->kind != NVMTL_AIR_SEM_TYPE_POINTER ||
        ct->kind != NVMTL_AIR_SEM_TYPE_POINTER)
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    if (bt->pointee_type == NVMTL_AIR_CONSTANTS_NO_INDEX ||
        ct->pointee_type == NVMTL_AIR_CONSTANTS_NO_INDEX)
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    if (bt->pointee_type != src_tid)
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    if (bt->addrspace != ct->addrspace)
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;

    uint32_t anc[NVMTL_AIR_CONSTANTS_MAX_GEP_DEPTH];
    nv_gep_layout_t src_layout;
    rc = nv_gep_layout_rec(types, type_count, src_tid, 0u, anc, &src_layout);
    if (rc != NVMTL_AIR_DECODE_OK) return rc;

    if (ops[2] > (uint64_t)UINT32_MAX)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const uint32_t base_vid = (uint32_t)ops[2];
    if (base_vid >= state->view.value_base)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE; /* in-block/self/forward */
    if (!state->view.resolve_prior)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    uint32_t resolved_tid = NVMTL_AIR_CONSTANTS_NO_INDEX;
    uint32_t is_constant = 0u;
    if (state->view.resolve_prior(state->view.resolve_ctx, base_vid,
                                  &resolved_tid, &is_constant) != 0)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    if (resolved_tid >= type_count || resolved_tid != base_tid)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    if (is_constant)
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;

    uint64_t offset = 0u;
    uint32_t cur_tid = src_tid;
    for (uint32_t i = 0u; i < k; i++) {
        if (ops[3u + 2u * i] > (uint64_t)UINT32_MAX)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        const uint32_t idx_tid = (uint32_t)ops[3u + 2u * i];
        rc = nv_type_validate(types, type_count, idx_tid);
        if (rc != NVMTL_AIR_DECODE_OK) return rc;
        const nvmtl_air_sem_type_t *it = &types[idx_tid];
        if (it->kind != NVMTL_AIR_SEM_TYPE_INTEGER ||
            (it->int_bits != 32u && it->int_bits != 64u))
            return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        int64_t ival = 0;
        rc = nv_gep_resolve_index(state, idx_tid, ops[4u + 2u * i], &ival);
        if (rc != NVMTL_AIR_DECODE_OK) return rc;
        if (ival < 0)
            return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        v->gep_index_type_ids[i] = idx_tid;
        v->gep_index_value_ids[i] = (uint32_t)ops[4u + 2u * i];
        if (i == 0u) {
            if (ival != 0)
                return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
            continue;
        }
        if (cur_tid >= type_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const nvmtl_air_sem_type_t *cty = &types[cur_tid];
        if (cty->kind == NVMTL_AIR_SEM_TYPE_STRUCT) {
            if (ival > (int64_t)UINT32_MAX ||
                (uint64_t)ival >= (uint64_t)cty->field_count)
                return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
            uint64_t foff = 0u;
            uint32_t ftid = NVMTL_AIR_CONSTANTS_NO_INDEX;
            rc = nv_gep_struct_field(types, type_count, cur_tid,
                                     (uint32_t)ival, &foff, &ftid);
            if (rc != NVMTL_AIR_DECODE_OK) return rc;
            if (!nv_gep_checked_add(offset, foff, &offset) ||
                offset > NVMTL_AIR_CONSTANTS_MAX_GEP_BYTES)
                return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
            cur_tid = ftid;
        } else if (cty->kind == NVMTL_AIR_SEM_TYPE_ARRAY ||
                   cty->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
            const uint64_t len = (cty->kind == NVMTL_AIR_SEM_TYPE_ARRAY)
                                     ? cty->array_len
                                     : (uint64_t)cty->elem_count;
            if (len == 0u || (uint64_t)ival >= len)
                return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
            const uint32_t etid = cty->elem_type;
            uint32_t eanc[NVMTL_AIR_CONSTANTS_MAX_GEP_DEPTH];
            nv_gep_layout_t el;
            rc = nv_gep_layout_rec(types, type_count, etid, 0u, eanc, &el);
            if (rc != NVMTL_AIR_DECODE_OK) return rc;
            uint64_t step = 0u;
            if (!nv_gep_checked_mul(el.size, (uint64_t)ival, &step))
                return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
            if (!nv_gep_checked_add(offset, step, &offset) ||
                offset > NVMTL_AIR_CONSTANTS_MAX_GEP_BYTES)
                return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
            cur_tid = etid;
        } else {
            return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        }
    }
    if (cur_tid != ct->pointee_type)
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    nv_gep_layout_t final_layout;
    uint32_t fanc[NVMTL_AIR_CONSTANTS_MAX_GEP_DEPTH];
    rc = nv_gep_layout_rec(types, type_count, cur_tid, 0u, fanc,
                           &final_layout);
    if (rc != NVMTL_AIR_DECODE_OK) return rc;
    if (final_layout.align == 0u || (offset % final_layout.align) != 0u)
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    v->kind = NVMTL_AIR_CONSTANTS_KIND_GEP;
    v->gep_source_type_id = src_tid;
    v->gep_base_type_id = base_tid;
    v->gep_base_value_id = base_vid;
    v->gep_pointee_type_id = cur_tid;
    v->gep_offset_align = final_layout.align;
    v->gep_index_count = k;
    v->gep_offset = offset;
    v->bit_width = 0u;
    v->bits = 0u;
    v->signed_value = 0;
    v->executable = 0u;
    (void)src_layout;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_code_is_known_unsupported(uint32_t code)
{
    if (code == 5u || code == 8u || code == 9u) return 1;
    if (code == 10u || code == 13u || code == 14u || code == 15u ||
        code == 16u || code == 17u || code == 18u || code == 19u ||
        code == 21u) return 1;
    if (code == 23u || code == 24u || code == 25u) return 1;
    return 0;
}

int nvmtl_air_constants_init(nvmtl_air_constants_t *state,
                             const nvmtl_air_constants_view_t *view)
{
    if (!state || !view) return NVMTL_AIR_DECODE_ERR_ARG;
    if (view->type_count != 0u) {
        if (!view->types) return NVMTL_AIR_DECODE_ERR_ARG;
        if (view->type_count > NVMTL_AIR_SEM_MAX_TYPES)
            return NVMTL_AIR_DECODE_ERR_ARG;
    }
    memset(state, 0, sizeof *state);
    state->view = *view;
    state->current_type_id = NVMTL_AIR_CONSTANTS_NO_INDEX;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_const_record_impl(nvmtl_air_constants_t *state,
                                const nvmtl_air_constants_record_t *record,
                                nvmtl_air_decode_error_t *err)
{
    if (!state || !record) return NVMTL_AIR_DECODE_ERR_ARG;
    const size_t bit_off = record->bit_offset;
    const uint32_t code = record->code;
    if (record->operand_count != 0u && !record->operands)
        return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_ARG, code, bit_off);
    if (state->records_seen >= NVMTL_AIR_CONSTANTS_MAX_RECORDS)
        return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                             code, bit_off);
    state->records_seen++;
    if (record->payload_kind > NVMTL_AIR_CONSTANTS_PAYLOAD_BLOB)
        return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                             code, bit_off);
    if (record->payload_kind == NVMTL_AIR_CONSTANTS_PAYLOAD_BLOB)
        return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                             code, bit_off);

    const nvmtl_air_sem_type_t *types = state->view.types;
    const uint32_t type_count = state->view.type_count;
    const uint64_t *ops = record->operands;
    const uint32_t nops = record->operand_count;

    if (code == 1u) { /* SETTYPE */
        if (state->settype_count >= NVMTL_AIR_CONSTANTS_MAX_SETTYPES)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                                 code, bit_off);
        if (nops != 1u || ops[0] > (uint64_t)UINT32_MAX)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                 code, bit_off);
        const uint32_t tid = (uint32_t)ops[0];
        const int trc = nv_type_validate(types, type_count, tid);
        if (trc != NVMTL_AIR_DECODE_OK)
            return nv_const_fail(err, trc, code, bit_off);
        state->current_type_id = tid;
        state->settype_count++;
        return nv_const_ok(err, code, bit_off);
    }

    if (state->current_type_id == NVMTL_AIR_CONSTANTS_NO_INDEX ||
        !types || state->current_type_id >= type_count)
        return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                             code, bit_off);
    const nvmtl_air_sem_type_t *ct = &types[state->current_type_id];

    if (state->const_count >= NVMTL_AIR_CONSTANTS_MAX_CONSTANTS ||
        state->view.value_base >
            (uint64_t)UINT32_MAX - (uint64_t)state->const_count)
        return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                             code, bit_off);

    nvmtl_air_constants_value_t v;
    memset(&v, 0, sizeof v);
    v.type_id = state->current_type_id;
    v.value_id = state->view.value_base + state->const_count;
    v.record_code = code;
    v.elem_type_id = NVMTL_AIR_CONSTANTS_NO_INDEX;
    v.source_type_id = NVMTL_AIR_CONSTANTS_NO_INDEX;
    v.source_value_id = NVMTL_AIR_CONSTANTS_NO_INDEX;
    v.executable = 0u;

    switch (code) {
    case 2u: { /* NULL / zeroinitializer */
        if (nops != 0u)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                 code, bit_off);
        if (!nv_type_kind_is_value(ct->kind))
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 code, bit_off);
        v.kind = NVMTL_AIR_CONSTANTS_KIND_ZERO;
        v.bit_width = nv_type_width_u32(types, type_count, v.type_id);
        v.bits = 0u;
        v.executable = 1u;
        break;
    }
    case 3u:   /* UNDEF: strict non-zero/non-executable representation */
    case 26u: { /* POISON: strict non-zero/non-executable representation */
        if (nops != 0u ||
            record->payload_kind != NVMTL_AIR_CONSTANTS_PAYLOAD_NONE)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                 code, bit_off);
        if (!nv_type_kind_is_value(ct->kind))
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 code, bit_off);
        v.kind = (code == 3u) ? NVMTL_AIR_CONSTANTS_KIND_UNDEF
                              : NVMTL_AIR_CONSTANTS_KIND_POISON;
        v.bit_width = nv_type_width_u32(types, type_count, v.type_id);
        v.bits = 0u;          /* inert sentinel, never a zeroinitializer */
        v.signed_value = 0;
        v.executable = 0u;
        break;
    }
    case 12u:   /* CE_GEP */
    case 20u: { /* CE_INBOUNDS_GEP: restricted bounded GEP subset */
        const int grc = nv_gep_decode_record(state, record, &v);
        if (grc != NVMTL_AIR_DECODE_OK)
            return nv_const_fail(err, grc, code, bit_off);
        break;
    }
    case 11u: { /* CE_CAST: provable pointer bitcast/addrspacecast subset */
        if (nops != 3u)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                 code, bit_off);
        if (ops[0] > (uint64_t)UINT32_MAX)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                 code, bit_off);
        const uint32_t cast_op = (uint32_t)ops[0];
        if (cast_op != 11u && cast_op != 12u)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                 code, bit_off);
        if (ops[1] > (uint64_t)UINT32_MAX)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 code, bit_off);
        const uint32_t op_type_id = (uint32_t)ops[1];
        const int otrc = nv_type_validate(types, type_count, op_type_id);
        if (otrc != NVMTL_AIR_DECODE_OK)
            return nv_const_fail(err, otrc, code, bit_off);
        const nvmtl_air_sem_type_t *ot = &types[op_type_id];
        if (ot->kind != NVMTL_AIR_SEM_TYPE_POINTER ||
            ct->kind != NVMTL_AIR_SEM_TYPE_POINTER)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                 code, bit_off);
        if (cast_op == 11u && ot->addrspace != ct->addrspace)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                 code, bit_off);
        if (ops[2] > (uint64_t)UINT32_MAX)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 code, bit_off);
        const uint32_t opv = (uint32_t)ops[2];
        const uint32_t cur_index = state->const_count;
        if (opv < state->view.value_base) {
            if (!state->view.resolve_prior)
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                     code, bit_off);
            uint32_t target_tid = NVMTL_AIR_CONSTANTS_NO_INDEX;
            uint32_t is_constant = 0u;
            if (state->view.resolve_prior(state->view.resolve_ctx, opv,
                                          &target_tid, &is_constant) != 0)
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                     code, bit_off);
            if (target_tid >= type_count ||
                !nv_ref_type_compatible(types, type_count, op_type_id,
                                        target_tid, is_constant))
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                     code, bit_off);
        } else {
            const uint32_t idx = opv - state->view.value_base;
            if (idx == cur_index) {
                /* Self reference: opval names this very CAST value. */
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                     code, bit_off);
            }
            if (idx < cur_index) {
                /* Prior in-block constant: validate immediately as before. */
                const nvmtl_air_constants_value_t *src = &state->values[idx];
                if (src->kind == NVMTL_AIR_CONSTANTS_KIND_UNDEF ||
                    src->kind == NVMTL_AIR_CONSTANTS_KIND_POISON)
                    return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                         code, bit_off);
                if (!nv_ref_type_compatible(types, type_count, op_type_id,
                                            src->type_id, 1u))
                    return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                         code, bit_off);
            } else {
                /* Strictly forward in-block reference: record it in the
                 * bounded pending table; finalize resolves and validates it
                 * only after the whole block has been decoded. */
                if (idx >= NVMTL_AIR_CONSTANTS_MAX_CONSTANTS)
                    return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                         code, bit_off);
                if (state->pending_count >= NVMTL_AIR_CONSTANTS_MAX_PENDING)
                    return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                                         code, bit_off);
                nvmtl_air_constants_pending_t *p =
                    &state->pending[state->pending_count++];
                p->constant_index = cur_index;
                p->cast_opcode = cast_op;
                p->source_type_id = op_type_id;
                p->source_value_id = opv;
                p->bit_offset = bit_off;
            }
        }
        v.kind = NVMTL_AIR_CONSTANTS_KIND_CAST;
        v.cast_opcode = cast_op;
        v.source_type_id = op_type_id;
        v.source_value_id = opv;
        v.bit_width = 0u;
        v.bits = 0u;
        v.signed_value = 0;
        v.executable = 0u;
        break;
    }
    case 4u: { /* INTEGER (sign-rotated) */
        if (ct->kind != NVMTL_AIR_SEM_TYPE_INTEGER)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 code, bit_off);
        if (nops != 1u)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                 code, bit_off);
        const uint32_t width = ct->int_bits;
        if (width == 0u || width > 64u)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                 code, bit_off);
        const int64_t sval = nv_decode_signed(ops[0]);
        if (width < 64u) {
            const int64_t minv =
                -(int64_t)(((uint64_t)1u) << (width - 1u));
            const int64_t maxv =
                (int64_t)((((uint64_t)1u) << (width - 1u)) - 1u);
            if (sval < minv || sval > maxv)
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                     code, bit_off);
        }
        v.kind = NVMTL_AIR_CONSTANTS_KIND_INTEGER;
        v.bit_width = width;
        v.bits = ((uint64_t)sval) & nv_width_mask(width);
        v.signed_value = sval;
        v.executable = 1u;
        break;
    }
    case 6u: { /* FLOAT raw IEEE-754 bit pattern */
        uint32_t width = 0u;
        if (ct->kind == NVMTL_AIR_SEM_TYPE_FLOAT) {
            if (ct->float_bits != 32u)
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                     code, bit_off);
            width = 32u;
        } else if (ct->kind == NVMTL_AIR_SEM_TYPE_HALF) {
            width = 16u;
        } else {
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 code, bit_off);
        }
        if (nops != 1u)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                 code, bit_off);
        if (ops[0] > nv_width_mask(width))
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                 code, bit_off);
        v.kind = NVMTL_AIR_CONSTANTS_KIND_FLOAT;
        v.bit_width = width;
        v.bits = ops[0];
        v.executable = 1u;
        break;
    }
    case 7u: { /* AGGREGATE: absolute value-id references */
        uint32_t expected = 0u;
        uint32_t elem_tid = NVMTL_AIR_CONSTANTS_NO_INDEX;
        if (ct->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
            expected = ct->elem_count;
            elem_tid = ct->elem_type;
            if (elem_tid >= type_count)
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                     code, bit_off);
            const uint32_t ek = types[elem_tid].kind;
            if (ek != NVMTL_AIR_SEM_TYPE_INTEGER &&
                ek != NVMTL_AIR_SEM_TYPE_FLOAT &&
                ek != NVMTL_AIR_SEM_TYPE_HALF)
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                     code, bit_off);
        } else if (ct->kind == NVMTL_AIR_SEM_TYPE_ARRAY) {
            if (ct->array_len > NVMTL_AIR_CONSTANTS_MAX_ELEMENTS)
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                                     code, bit_off);
            expected = (uint32_t)ct->array_len;
            elem_tid = ct->elem_type;
            if (elem_tid >= type_count ||
                !nv_type_kind_is_value(types[elem_tid].kind))
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                     code, bit_off);
        } else if (ct->kind == NVMTL_AIR_SEM_TYPE_STRUCT) {
            expected = ct->field_count;
            if (elem_tid >= type_count && elem_tid != NVMTL_AIR_CONSTANTS_NO_INDEX)
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                     code, bit_off);
        } else {
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 code, bit_off);
        }
        if (expected > NVMTL_AIR_CONSTANTS_MAX_ELEMENTS)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                                 code, bit_off);
        if (nops != expected)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                 code, bit_off);
        uint32_t all_exec = 1u;
        for (uint32_t i = 0; i < expected; i++) {
            uint32_t exp_tid = elem_tid;
            if (ct->kind == NVMTL_AIR_SEM_TYPE_STRUCT) {
                if (i >= ct->field_count)
                    return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                         code, bit_off);
                exp_tid = ct->field_types[i];
            }
            if (exp_tid >= type_count)
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                     code, bit_off);
            if (ops[i] > (uint64_t)UINT32_MAX)
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                     code, bit_off);
            const uint32_t vid = (uint32_t)ops[i];
            if (vid < state->view.value_base) {
                if (!state->view.resolve_prior)
                    return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                         code, bit_off);
                uint32_t target_tid = NVMTL_AIR_CONSTANTS_NO_INDEX;
                uint32_t is_constant = 0u;
                if (state->view.resolve_prior(state->view.resolve_ctx, vid,
                                              &target_tid, &is_constant) != 0)
                    return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                         code, bit_off);
                if (target_tid >= type_count ||
                    !nv_ref_type_compatible(types, type_count, exp_tid,
                                            target_tid, is_constant))
                    return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                         code, bit_off);
                all_exec = 0u; /* prior kind is not decoded here */
            } else {
                const uint32_t idx = vid - state->view.value_base;
                if (idx >= state->const_count)
                    return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                         code, bit_off);
                if (state->values[idx].type_id != exp_tid)
                    return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                         code, bit_off);
                if (!state->values[idx].executable)
                    all_exec = 0u;
            }
            v.elements[i] = ops[i];
        }
        v.kind = NVMTL_AIR_CONSTANTS_KIND_AGGREGATE;
        v.elem_type_id = elem_tid;
        v.elem_count = expected;
        v.bit_width = nv_type_width_u32(types, type_count, v.type_id);
        v.executable = all_exec;
        break;
    }
    case 22u: { /* DATA: raw per-element bit patterns */
        uint32_t expected = 0u;
        uint32_t elem_tid = NVMTL_AIR_CONSTANTS_NO_INDEX;
        if (ct->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
            expected = ct->elem_count;
            elem_tid = ct->elem_type;
        } else if (ct->kind == NVMTL_AIR_SEM_TYPE_ARRAY) {
            if (ct->array_len > NVMTL_AIR_CONSTANTS_MAX_ELEMENTS)
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                                     code, bit_off);
            expected = (uint32_t)ct->array_len;
            elem_tid = ct->elem_type;
        } else {
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 code, bit_off);
        }
        if (expected > NVMTL_AIR_CONSTANTS_MAX_ELEMENTS)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                                 code, bit_off);
        if (elem_tid >= type_count)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 code, bit_off);
        const nvmtl_air_sem_type_t *et = &types[elem_tid];
        uint32_t width = 0u;
        if (et->kind == NVMTL_AIR_SEM_TYPE_INTEGER) {
            if (et->int_bits == 0u || et->int_bits > 64u)
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                     code, bit_off);
            width = et->int_bits;
        } else if (et->kind == NVMTL_AIR_SEM_TYPE_FLOAT) {
            if (et->float_bits != 32u)
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                     code, bit_off);
            width = 32u;
        } else if (et->kind == NVMTL_AIR_SEM_TYPE_HALF) {
            width = 16u;
        } else {
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                 code, bit_off);
        }
        if (nops != expected)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                 code, bit_off);
        const uint64_t mask = nv_width_mask(width);
        for (uint32_t i = 0; i < expected; i++) {
            if (width < 64u && ops[i] > mask)
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                     code, bit_off);
            v.elements[i] = ops[i];
        }
        if (expected != 0u && width > (uint64_t)UINT32_MAX / expected)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                                 code, bit_off);
        v.kind = NVMTL_AIR_CONSTANTS_KIND_DATA;
        v.elem_type_id = elem_tid;
        v.elem_count = expected;
        v.bit_width = width * expected;
        v.executable = 1u;
        break;
    }
    default:
        if (nv_code_is_known_unsupported(code))
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                 code, bit_off);
        return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                             code, bit_off);
    }

    state->values[state->const_count++] = v;
    return nv_const_ok(err, code, bit_off);
}

int nvmtl_air_constants_record(nvmtl_air_constants_t *state,
                               const nvmtl_air_constants_record_t *record,
                               nvmtl_air_decode_error_t *err)
{
    if (!state || !record) return NVMTL_AIR_DECODE_ERR_ARG;
    if (state->finalize_state != 0u)
        return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                             record->code, record->bit_offset);
    if (state->record_failed) {
        int status = (int)state->record_fail_status;
        if (status == NVMTL_AIR_DECODE_OK)
            status = NVMTL_AIR_DECODE_ERR_MALFORMED;
        return nv_const_fail(err, status, state->record_fail_code,
                             state->record_fail_bit_offset);
    }
    const int rc = nv_const_record_impl(state, record, err);
    if (rc != NVMTL_AIR_DECODE_OK) {
        /* Fail-closed: the block can no longer be finalized or extended. */
        state->record_failed = 1u;
        state->record_fail_status = rc;
        state->record_fail_code = record->code;
        state->record_fail_bit_offset = record->bit_offset;
    }
    return rc;
}

static size_t nv_const_cast_offset(const nvmtl_air_constants_t *state,
                                   uint32_t const_index)
{
    for (uint32_t p = 0u; p < state->pending_count; p++) {
        if (state->pending[p].constant_index == const_index)
            return state->pending[p].bit_offset;
    }
    return 0u;
}

/*
 * Final validation of the whole block. Iterative and bounded by the decoded
 * constant count: no recursion, no partial block acceptance.
 */
static int nv_const_validate_block(nvmtl_air_constants_t *state,
                                   nvmtl_air_decode_error_t *err)
{
    const nvmtl_air_sem_type_t *types = state->view.types;
    const uint32_t type_count = state->view.type_count;
    const uint32_t base = state->view.value_base;
    const uint32_t n = state->const_count;

    /* 1. Pending entries must describe the decoded forward CAST values. */
    for (uint32_t p = 0u; p < state->pending_count; p++) {
        const nvmtl_air_constants_pending_t *e = &state->pending[p];
        const uint32_t cidx = e->constant_index;
        if (cidx >= n)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 NVMTL_AIR_CONSTANTS_BLOCK_ID, e->bit_offset);
        const nvmtl_air_constants_value_t *cv = &state->values[cidx];
        if (cv->kind != NVMTL_AIR_CONSTANTS_KIND_CAST ||
            cv->cast_opcode != e->cast_opcode ||
            cv->source_type_id != e->source_type_id ||
            cv->source_value_id != e->source_value_id ||
            cv->source_value_id <= cv->value_id)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 NVMTL_AIR_CONSTANTS_BLOCK_ID, e->bit_offset);
    }

    /* 2. Every in-block CE_CAST reference must be a decoded constant of a
     *    compatible type, never UNDEF/POISON, never itself or out of range. */
    for (uint32_t i = 0u; i < n; i++) {
        const nvmtl_air_constants_value_t *cv = &state->values[i];
        if (cv->kind != NVMTL_AIR_CONSTANTS_KIND_CAST) continue;
        if (cv->source_value_id < base) continue; /* prior value: checked at record */
        const uint32_t tidx = cv->source_value_id - base;
        if (tidx >= n || tidx == i)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 NVMTL_AIR_CONSTANTS_BLOCK_ID,
                                 nv_const_cast_offset(state, i));
        const nvmtl_air_constants_value_t *tv = &state->values[tidx];
        if (tv->kind == NVMTL_AIR_CONSTANTS_KIND_UNDEF ||
            tv->kind == NVMTL_AIR_CONSTANTS_KIND_POISON)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 NVMTL_AIR_CONSTANTS_BLOCK_ID,
                                 nv_const_cast_offset(state, i));
        if (!nv_ref_type_compatible(types, type_count, cv->source_type_id,
                                    tv->type_id, 1u))
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 NVMTL_AIR_CONSTANTS_BLOCK_ID,
                                 nv_const_cast_offset(state, i));
    }

    /* 3. Iterative bounded cycle detection across in-block cast chains. Every
     *    cycle contains a forward edge, so walking from each CAST with an
     *    in-block source with a visited array and strict hop bound detects all
     *    self references and cycles of any length without recursion. */
    for (uint32_t i = 0u; i < n; i++) {
        const nvmtl_air_constants_value_t *cv = &state->values[i];
        if (cv->kind != NVMTL_AIR_CONSTANTS_KIND_CAST) continue;
        if (cv->source_value_id < base) continue;
        uint8_t seen[NVMTL_AIR_CONSTANTS_MAX_CONSTANTS];
        memset(seen, 0, sizeof seen);
        uint32_t cur = i;
        int ended = 0;
        for (uint32_t hops = 0u; hops <= n; hops++) {
            if (cur >= n || seen[cur])
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                     NVMTL_AIR_CONSTANTS_BLOCK_ID,
                                     nv_const_cast_offset(state, i));
            seen[cur] = 1u;
            const nvmtl_air_constants_value_t *w = &state->values[cur];
            if (w->kind != NVMTL_AIR_CONSTANTS_KIND_CAST) {
                ended = 1;
                break;
            }
            if (w->source_value_id < base) {
                ended = 1; /* terminates at a prior module value */
                break;
            }
            const uint32_t next = w->source_value_id - base;
            if (next >= n || next == cur)
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                     NVMTL_AIR_CONSTANTS_BLOCK_ID,
                                     nv_const_cast_offset(state, i));
            cur = next;
        }
        if (!ended)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 NVMTL_AIR_CONSTANTS_BLOCK_ID,
                                 nv_const_cast_offset(state, i));
    }
    return NVMTL_AIR_DECODE_OK;
}

int nvmtl_air_constants_finalize(nvmtl_air_constants_t *state,
                                 nvmtl_air_decode_error_t *err)
{
    if (!state) return NVMTL_AIR_DECODE_ERR_ARG;
    if (state->finalize_state == 1u)
        return nv_const_ok(err, UINT32_MAX, 0u);
    if (state->finalize_state == 2u)
        return nv_const_fail(err, (int)state->finalize_status,
                             state->finalize_fail_code,
                             state->finalize_fail_bit_offset);
    if (state->record_failed) {
        int status = (int)state->record_fail_status;
        if (status == NVMTL_AIR_DECODE_OK)
            status = NVMTL_AIR_DECODE_ERR_MALFORMED;
        state->finalize_state = 2u;
        state->finalize_status = status;
        state->finalize_fail_code = state->record_fail_code;
        state->finalize_fail_bit_offset = state->record_fail_bit_offset;
        return nv_const_fail(err, status, state->finalize_fail_code,
                             state->finalize_fail_bit_offset);
    }
    nvmtl_air_decode_error_t local_err;
    memset(&local_err, 0, sizeof local_err);
    nvmtl_air_decode_error_t *e = err ? err : &local_err;
    const int rc = nv_const_validate_block(state, e);
    if (rc != NVMTL_AIR_DECODE_OK) {
        state->finalize_state = 2u;
        state->finalize_status = rc;
        state->finalize_fail_code =
            (e->record_code != UINT32_MAX) ? e->record_code
                                           : NVMTL_AIR_CONSTANTS_BLOCK_ID;
        state->finalize_fail_bit_offset = e->bit_offset;
        return rc;
    }
    state->finalize_state = 1u;
    state->finalize_status = NVMTL_AIR_DECODE_OK;
    state->finalize_fail_code = UINT32_MAX;
    state->finalize_fail_bit_offset = 0u;
    return nv_const_ok(err, UINT32_MAX, 0u);
}
