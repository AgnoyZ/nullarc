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

static int nv_code_is_known_unsupported(uint32_t code)
{
    if (code == 3u || code == 5u || code == 8u || code == 9u) return 1;
    if (code >= 10u && code <= 21u) return 1;
    if (code >= 23u && code <= 26u) return 1;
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

int nvmtl_air_constants_record(nvmtl_air_constants_t *state,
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
            } else {
                const uint32_t idx = vid - state->view.value_base;
                if (idx >= state->const_count)
                    return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                         code, bit_off);
                if (state->values[idx].type_id != exp_tid)
                    return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                         code, bit_off);
            }
            v.elements[i] = ops[i];
        }
        v.kind = NVMTL_AIR_CONSTANTS_KIND_AGGREGATE;
        v.elem_type_id = elem_tid;
        v.elem_count = expected;
        v.bit_width = nv_type_width_u32(types, type_count, v.type_id);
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

int nvmtl_air_constants_finalize(nvmtl_air_constants_t *state,
                                 nvmtl_air_decode_error_t *err)
{
    if (!state) return NVMTL_AIR_DECODE_ERR_ARG;
    return nv_const_ok(err, UINT32_MAX, 0u);
}
