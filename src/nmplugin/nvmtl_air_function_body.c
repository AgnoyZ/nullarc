/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_function_body.c - independent AIR FUNCTION_BLOCK (block id 12)
 * body validation on an explicit read-only semantic interface.
 *
 * No bitstream I/O, no environment reads, no dynamic loading, no LLVM or
 * Vulkan/Turnip/RADV calls. The caller feeds records decoded by the existing
 * bitstream reader and supplies read-only type/value/declaration lookups.
 */
#include "nvmtl_air_function_body.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t value_id;
    uint32_t type_id;
} afb_result_t;

typedef struct {
    int      is_vector;
    uint32_t lanes;
    uint32_t cls;    /* 1 integer, 2 float, 3 pointer */
    uint32_t bits;   /* scalar bit width */
} afb_shape_t;

struct nvmtl_afb_body {
    const nvmtl_afb_env_t *env;
    nvmtl_afb_function_decl_t decl;
    nvmtl_afb_type_t fn_type;
    uint32_t ret_type;
    uint32_t param_count;

    afb_result_t *results;
    uint32_t result_count;
    uint32_t result_cap;

    nvmtl_afb_stats_t stats;

    int      failed;
    int      ended;
    nvmtl_afb_error_t fail;

    int      has_declareblocks;
    uint32_t declared_blocks;
    uint32_t next_block;
    uint32_t terminated_blocks;
    int      cur_started;
    int      cur_terminated;
    uint32_t min_base;
    uint32_t record_count;
};

static int afb_fail(nvmtl_afb_error_t *err, int status, uint32_t rec_code,
                    uint32_t block_index, uint32_t op_index, uint32_t detail)
{
    if (err) {
        err->status = status;
        err->record_code = rec_code;
        err->block_index = block_index;
        err->op_index = op_index;
        err->detail = detail;
    }
    return status;
}

static int afb_body_fail(nvmtl_afb_body_t *b, nvmtl_afb_error_t *err,
                         int status, uint32_t rec_code, uint32_t block_index,
                         uint32_t op_index, uint32_t detail)
{
    if (b && !b->failed) {
        b->failed = 1;
        b->fail.status = status;
        b->fail.record_code = rec_code;
        b->fail.block_index = block_index;
        b->fail.op_index = op_index;
        b->fail.detail = detail;
    }
    if (b && b->failed) {
        if (err) *err = b->fail;
        return b->fail.status;
    }
    return afb_fail(err, status, rec_code, block_index, op_index, detail);
}

const char *nvmtl_afb_status_str(int status)
{
    switch (status) {
    case NVMTL_AFB_OK:                   return "ok";
    case NVMTL_AFB_DONE:                 return "done";
    case NVMTL_AFB_ERR_ARG:              return "argument error";
    case NVMTL_AFB_ERR_NOMEM:            return "out of memory";
    case NVMTL_AFB_ERR_STATE:            return "invalid state";
    case NVMTL_AFB_ERR_MALFORMED:        return "malformed record";
    case NVMTL_AFB_ERR_RECORD_OPERANDS:  return "record operand shape invalid";
    case NVMTL_AFB_ERR_PAYLOAD:          return "unexpected record payload";
    case NVMTL_AFB_ERR_LIMIT:            return "body budget limit";
    case NVMTL_AFB_ERR_BAD_TYPE:         return "invalid type reference";
    case NVMTL_AFB_ERR_UNSUPPORTED_TYPE: return "unsupported type";
    case NVMTL_AFB_ERR_INVALID_REFERENCE:return "undefined or invalid value reference";
    case NVMTL_AFB_ERR_TYPE_MISMATCH:    return "operand type mismatch";
    case NVMTL_AFB_ERR_UNSUPPORTED_OP:   return "unsupported operation";
    case NVMTL_AFB_ERR_UNSUPPORTED_CAST: return "unsupported cast";
    case NVMTL_AFB_ERR_UNSUPPORTED_FLAGS:return "unsupported operation flags";
    case NVMTL_AFB_ERR_CONTROL_FLOW:     return "illegal control flow";
    case NVMTL_AFB_ERR_DECL_MISMATCH:    return "function declaration mapping mismatch";
    default:                             return "unknown";
    }
}

/* ---- Read-only type helpers ---- */

static int afb_type_get(const nvmtl_afb_env_t *env, uint32_t type_id,
                        nvmtl_afb_type_t *out)
{
    memset(out, 0, sizeof *out);
    if (!env || !env->type_get ||
        env->type_get(env->ctx, type_id, out) != 0)
        return 0;
    return 1;
}

static int afb_type_return_ok(const nvmtl_afb_type_t *t)
{
    switch (t->kind) {
    case NVMTL_AFB_TYPE_VOID:
    case NVMTL_AFB_TYPE_INTEGER:
    case NVMTL_AFB_TYPE_FLOAT:
    case NVMTL_AFB_TYPE_POINTER:
    case NVMTL_AFB_TYPE_VECTOR:
    case NVMTL_AFB_TYPE_STRUCT:
    case NVMTL_AFB_TYPE_ARRAY:
        return 1;
    default:
        return 0;
    }
}

static int afb_decl_type_check(const nvmtl_afb_env_t *env,
                               const nvmtl_afb_function_decl_t *decl,
                               uint32_t decl_index,
                               nvmtl_afb_type_t *fn_type_out,
                               nvmtl_afb_error_t *err)
{
    nvmtl_afb_type_t ft, rt;
    if (decl->is_proto > 1u)
        return afb_fail(err, NVMTL_AFB_ERR_MALFORMED, UINT32_MAX,
                        NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, decl_index);
    if (decl->calling_conv != NVMTL_AFB_CALLING_CONV_C &&
        decl->calling_conv != NVMTL_AFB_CALLING_CONV_FASTCC)
        return afb_fail(err, NVMTL_AFB_ERR_DECL_MISMATCH, UINT32_MAX,
                        NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, decl_index);
    if (decl->linkage != NVMTL_AFB_LINKAGE_EXTERNAL &&
        decl->linkage != NVMTL_AFB_LINKAGE_INTERNAL)
        return afb_fail(err, NVMTL_AFB_ERR_DECL_MISMATCH, UINT32_MAX,
                        NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, decl_index);
    if (!afb_type_get(env, decl->type_id, &ft) ||
        ft.kind != NVMTL_AFB_TYPE_FUNCTION)
        return afb_fail(err, NVMTL_AFB_ERR_BAD_TYPE, UINT32_MAX,
                        NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, decl->type_id);
    if (ft.is_vararg != 0u)
        return afb_fail(err, NVMTL_AFB_ERR_UNSUPPORTED_TYPE, UINT32_MAX,
                        NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, decl->type_id);
    if (ft.param_count > NVMTL_AFB_MAX_PARAMS)
        return afb_fail(err, NVMTL_AFB_ERR_LIMIT, UINT32_MAX,
                        NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, ft.param_count);
    if (!afb_type_get(env, ft.ret_type, &rt) || !afb_type_return_ok(&rt))
        return afb_fail(err, NVMTL_AFB_ERR_BAD_TYPE, UINT32_MAX,
                        NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, ft.ret_type);
    if (fn_type_out) *fn_type_out = ft;
    return NVMTL_AFB_OK;
}

/* Classify a scalar or one-level vector of integer/float (or scalar pointer).
 * Every unsupported type shape fails closed. */
static int afb_classify(const nvmtl_afb_body_t *b, uint32_t type_id,
                        afb_shape_t *out, uint32_t rec_code,
                        uint32_t block_index, uint32_t op_index,
                        nvmtl_afb_error_t *err)
{
    nvmtl_afb_type_t t, e;
    memset(out, 0, sizeof *out);
    if (!afb_type_get(b->env, type_id, &t))
        return afb_body_fail((nvmtl_afb_body_t *)b, err,
                             NVMTL_AFB_ERR_BAD_TYPE, rec_code, block_index,
                             op_index, type_id);
    if (t.kind == NVMTL_AFB_TYPE_VECTOR) {
        if (t.elem_count == 0u || t.elem_count > NVMTL_AFB_MAX_VEC_LANES)
            return afb_body_fail((nvmtl_afb_body_t *)b, err,
                                 NVMTL_AFB_ERR_UNSUPPORTED_TYPE, rec_code,
                                 block_index, op_index, type_id);
        if (!afb_type_get(b->env, t.elem_type, &e))
            return afb_body_fail((nvmtl_afb_body_t *)b, err,
                                 NVMTL_AFB_ERR_BAD_TYPE, rec_code, block_index,
                                 op_index, t.elem_type);
        out->is_vector = 1;
        out->lanes = t.elem_count;
    } else {
        e = t;
        out->is_vector = 0;
        out->lanes = 1u;
    }
    if (e.kind == NVMTL_AFB_TYPE_INTEGER) {
        if (e.int_bits == 0u || e.int_bits > 64u)
            return afb_body_fail((nvmtl_afb_body_t *)b, err,
                                 NVMTL_AFB_ERR_UNSUPPORTED_TYPE, rec_code,
                                 block_index, op_index, type_id);
        out->cls = 1u;
        out->bits = e.int_bits;
        return NVMTL_AFB_OK;
    }
    if (e.kind == NVMTL_AFB_TYPE_FLOAT) {
        if (e.float_bits != 16u && e.float_bits != 32u)
            return afb_body_fail((nvmtl_afb_body_t *)b, err,
                                 NVMTL_AFB_ERR_UNSUPPORTED_TYPE, rec_code,
                                 block_index, op_index, type_id);
        out->cls = 2u;
        out->bits = e.float_bits;
        return NVMTL_AFB_OK;
    }
    if (e.kind == NVMTL_AFB_TYPE_POINTER && !out->is_vector) {
        if (e.pointer_bits != 32u && e.pointer_bits != 64u)
            return afb_body_fail((nvmtl_afb_body_t *)b, err,
                                 NVMTL_AFB_ERR_UNSUPPORTED_TYPE, rec_code,
                                 block_index, op_index, type_id);
        out->cls = 3u;
        out->bits = e.pointer_bits;
        return NVMTL_AFB_OK;
    }
    return afb_body_fail((nvmtl_afb_body_t *)b, err,
                         NVMTL_AFB_ERR_UNSUPPORTED_TYPE, rec_code,
                         block_index, op_index, type_id);
}

/* Total bits for first-class scalar/vector types (used by bitcast). */
static int afb_total_bits(const nvmtl_afb_body_t *b, uint32_t type_id,
                          uint64_t *bits, uint32_t rec_code,
                          uint32_t block_index, uint32_t op_index,
                          nvmtl_afb_error_t *err)
{
    nvmtl_afb_type_t t, e;
    uint32_t eb = 0;
    if (!afb_type_get(b->env, type_id, &t))
        return afb_body_fail((nvmtl_afb_body_t *)b, err,
                             NVMTL_AFB_ERR_BAD_TYPE, rec_code, block_index,
                             op_index, type_id);
    if (t.kind == NVMTL_AFB_TYPE_VECTOR) {
        if (t.elem_count == 0u || t.elem_count > NVMTL_AFB_MAX_VEC_LANES)
            return afb_body_fail((nvmtl_afb_body_t *)b, err,
                                 NVMTL_AFB_ERR_UNSUPPORTED_TYPE, rec_code,
                                 block_index, op_index, type_id);
        if (!afb_type_get(b->env, t.elem_type, &e))
            return afb_body_fail((nvmtl_afb_body_t *)b, err,
                                 NVMTL_AFB_ERR_BAD_TYPE, rec_code, block_index,
                                 op_index, t.elem_type);
    } else {
        e = t;
    }
    switch (e.kind) {
    case NVMTL_AFB_TYPE_INTEGER:
        if (e.int_bits == 0u || e.int_bits > 64u) return 0;
        eb = e.int_bits;
        break;
    case NVMTL_AFB_TYPE_FLOAT:
        if (e.float_bits != 16u && e.float_bits != 32u) return 0;
        eb = e.float_bits;
        break;
    case NVMTL_AFB_TYPE_POINTER:
        if (e.pointer_bits != 32u && e.pointer_bits != 64u) return 0;
        eb = e.pointer_bits;
        break;
    default:
        return 0;
    }
    *bits = (uint64_t)eb * (t.kind == NVMTL_AFB_TYPE_VECTOR ? t.elem_count : 1u);
    return 1;
}

/* ---- Result value table ---- */

static int afb_result_find(const nvmtl_afb_body_t *b, uint32_t value_id,
                           uint32_t *type_id)
{
    uint32_t lo = 0, hi = b->result_count;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        const uint32_t mid_id = b->results[mid].value_id;
        if (mid_id < value_id) lo = mid + 1u;
        else if (mid_id > value_id) hi = mid;
        else {
            *type_id = b->results[mid].type_id;
            return 1;
        }
    }
    return 0;
}

static int afb_result_append(nvmtl_afb_body_t *b, uint32_t value_id,
                             uint32_t type_id, nvmtl_afb_error_t *err,
                             uint32_t rec_code, uint32_t block_index,
                             uint32_t op_index)
{
    if (b->result_count >= NVMTL_AFB_MAX_RESULTS)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_LIMIT, rec_code,
                             block_index, op_index, value_id);
    if (value_id == UINT32_MAX)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_INVALID_REFERENCE,
                             rec_code, block_index, op_index, value_id);
    if (b->result_count != 0u &&
        value_id <= b->results[b->result_count - 1u].value_id)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_INVALID_REFERENCE,
                             rec_code, block_index, op_index, value_id);
    if (b->result_count == b->result_cap) {
        uint32_t new_cap = b->result_cap ? b->result_cap * 2u : 64u;
        if (new_cap > NVMTL_AFB_MAX_RESULTS) new_cap = NVMTL_AFB_MAX_RESULTS;
        afb_result_t *nr = (afb_result_t *)realloc(
            b->results, (size_t)new_cap * sizeof *nr);
        if (!nr)
            return afb_body_fail(b, err, NVMTL_AFB_ERR_NOMEM, rec_code,
                                 block_index, op_index, value_id);
        b->results = nr;
        b->result_cap = new_cap;
    }
    b->results[b->result_count].value_id = value_id;
    b->results[b->result_count].type_id = type_id;
    b->result_count++;
    b->stats.value_results++;
    return NVMTL_AFB_OK;
}

/* Resolve a relative value id: abs = base - relative, relative >= 1. */
static int afb_resolve_rel(nvmtl_afb_body_t *b, uint32_t rec_code,
                           uint32_t block_index, uint32_t base, uint64_t rel,
                           uint32_t op_index, nvmtl_afb_value_t *out,
                           nvmtl_afb_error_t *err)
{
    if (rel == 0u || rel > (uint64_t)base)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_INVALID_REFERENCE,
                             rec_code, block_index, op_index,
                             rel > UINT32_MAX ? UINT32_MAX : (uint32_t)rel);
    const uint32_t abs_id = base - (uint32_t)rel;
    uint32_t inst_type = 0;
    if (afb_result_find(b, abs_id, &inst_type)) {
        out->kind = NVMTL_AFB_VALUE_INSTRUCTION;
        out->type_id = inst_type;
        return NVMTL_AFB_OK;
    }
    memset(out, 0, sizeof *out);
    if (!b->env->value_get ||
        b->env->value_get(b->env->ctx, abs_id, out) != 0 ||
        out->kind == NVMTL_AFB_VALUE_NONE ||
        out->kind == NVMTL_AFB_VALUE_FUNCTION)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_INVALID_REFERENCE,
                             rec_code, block_index, op_index, abs_id);
    {
        nvmtl_afb_type_t t;
        if (!afb_type_get(b->env, out->type_id, &t))
            return afb_body_fail(b, err, NVMTL_AFB_ERR_BAD_TYPE, rec_code,
                                 block_index, op_index, out->type_id);
    }
    return NVMTL_AFB_OK;
}

/* Resolve an absolute constant value id (switch case values). */
static int afb_resolve_abs_constant(nvmtl_afb_body_t *b, uint32_t rec_code,
                                    uint32_t block_index, uint32_t base,
                                    uint64_t abs64, uint32_t op_index,
                                    nvmtl_afb_value_t *out,
                                    nvmtl_afb_error_t *err)
{
    if (abs64 > UINT32_MAX || abs64 >= (uint64_t)base)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_INVALID_REFERENCE,
                             rec_code, block_index, op_index,
                             abs64 > UINT32_MAX ? UINT32_MAX : (uint32_t)abs64);
    const uint32_t abs_id = (uint32_t)abs64;
    uint32_t inst_type = 0;
    if (afb_result_find(b, abs_id, &inst_type))
        return afb_body_fail(b, err, NVMTL_AFB_ERR_TYPE_MISMATCH, rec_code,
                             block_index, op_index, abs_id);
    memset(out, 0, sizeof *out);
    if (!b->env->value_get ||
        b->env->value_get(b->env->ctx, abs_id, out) != 0)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_INVALID_REFERENCE,
                             rec_code, block_index, op_index, abs_id);
    if (out->kind != NVMTL_AFB_VALUE_CONSTANT)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_TYPE_MISMATCH, rec_code,
                             block_index, op_index, abs_id);
    {
        nvmtl_afb_type_t t;
        if (!afb_type_get(b->env, out->type_id, &t))
            return afb_body_fail(b, err, NVMTL_AFB_ERR_BAD_TYPE, rec_code,
                                 block_index, op_index, out->type_id);
    }
    return NVMTL_AFB_OK;
}

/* ---- Block bookkeeping ---- */

static int afb_prepare_instruction(nvmtl_afb_body_t *b, uint32_t rec_code,
                                   nvmtl_afb_error_t *err)
{
    if (!b->has_declareblocks)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_CONTROL_FLOW, rec_code,
                             NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX,
                             b->declared_blocks);
    if (b->cur_terminated) {
        if (b->next_block + 1u >= b->declared_blocks)
            return afb_body_fail(b, err, NVMTL_AFB_ERR_CONTROL_FLOW,
                                 rec_code, b->next_block, NVMTL_AFB_NO_INDEX,
                                 b->declared_blocks);
        b->next_block++;
        b->cur_terminated = 0;
    }
    b->cur_started = 1;
    return NVMTL_AFB_OK;
}

static int afb_mark_terminator(nvmtl_afb_body_t *b, uint32_t rec_code,
                               nvmtl_afb_error_t *err)
{
    if (b->next_block >= b->declared_blocks ||
        b->terminated_blocks >= b->declared_blocks)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_CONTROL_FLOW, rec_code,
                             b->next_block, NVMTL_AFB_NO_INDEX,
                             b->declared_blocks);
    if (b->cur_terminated)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_CONTROL_FLOW, rec_code,
                             b->next_block, NVMTL_AFB_NO_INDEX,
                             b->declared_blocks);
    b->cur_terminated = 1;
    b->terminated_blocks++;
    return NVMTL_AFB_OK;
}

/* ---- Function declaration mapping ---- */

int nvmtl_afb_mapping_init(nvmtl_afb_mapping_t *m, const nvmtl_afb_env_t *env,
                           nvmtl_afb_error_t *err)
{
    if (!m || !env || !env->decl_count || !env->decl_get || !env->type_get)
        return afb_fail(err, NVMTL_AFB_ERR_ARG, UINT32_MAX,
                        NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, 0);
    memset(m, 0, sizeof *m);
    m->env = env;
    m->decl_total = env->decl_count(env->ctx);
    if (m->decl_total > NVMTL_AFB_MAX_DECLS)
        return afb_fail(err, NVMTL_AFB_ERR_LIMIT, UINT32_MAX,
                        NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, m->decl_total);
    m->initialized = 1;
    return NVMTL_AFB_OK;
}

static int afb_mapping_scan_one(nvmtl_afb_mapping_t *m, uint32_t index,
                                nvmtl_afb_function_decl_t *decl_out,
                                nvmtl_afb_error_t *err)
{
    nvmtl_afb_function_decl_t d;
    memset(&d, 0, sizeof d);
    if (m->env->decl_get(m->env->ctx, index, &d) != 0)
        return afb_fail(err, NVMTL_AFB_ERR_BAD_TYPE, UINT32_MAX,
                        NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, index);
    {
        const int rc = afb_decl_type_check(m->env, &d, index, NULL, err);
        if (rc != NVMTL_AFB_OK) return rc;
    }
    if (d.is_proto == 0u) m->defined_total++;
    else m->prototypes++;
    if (decl_out) *decl_out = d;
    return NVMTL_AFB_OK;
}

int nvmtl_afb_mapping_next_defined(nvmtl_afb_mapping_t *m,
                                   nvmtl_afb_function_decl_t *out,
                                   uint32_t *decl_index,
                                   nvmtl_afb_error_t *err)
{
    if (!m || !m->initialized || !out)
        return afb_fail(err, NVMTL_AFB_ERR_ARG, UINT32_MAX,
                        NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, 0);
    while (m->decl_scanned < m->decl_total) {
        const uint32_t index = m->decl_scanned++;
        nvmtl_afb_function_decl_t d;
        nvmtl_afb_error_t tmp;
        const int rc = afb_mapping_scan_one(m, index, &d, &tmp);
        if (rc != NVMTL_AFB_OK) {
            if (err) *err = tmp;
            return rc;
        }
        if (d.is_proto == 0u) {
            m->defined_consumed++;
            *out = d;
            if (decl_index) *decl_index = index;
            return NVMTL_AFB_OK;
        }
    }
    return NVMTL_AFB_DONE;
}

int nvmtl_afb_mapping_note_body(nvmtl_afb_mapping_t *m,
                                nvmtl_afb_error_t *err)
{
    if (!m || !m->initialized)
        return afb_fail(err, NVMTL_AFB_ERR_ARG, UINT32_MAX,
                        NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, 0);
    if (m->bodies_seen >= m->defined_consumed)
        return afb_fail(err, NVMTL_AFB_ERR_DECL_MISMATCH, UINT32_MAX,
                        NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, m->bodies_seen);
    m->bodies_seen++;
    return NVMTL_AFB_OK;
}

int nvmtl_afb_mapping_finish(nvmtl_afb_mapping_t *m,
                             nvmtl_afb_error_t *err)
{
    if (!m || !m->initialized)
        return afb_fail(err, NVMTL_AFB_ERR_ARG, UINT32_MAX,
                        NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, 0);
    while (m->decl_scanned < m->decl_total) {
        const uint32_t index = m->decl_scanned++;
        nvmtl_afb_error_t tmp;
        const int rc = afb_mapping_scan_one(m, index, NULL, &tmp);
        if (rc != NVMTL_AFB_OK) {
            if (err) *err = tmp;
            return rc;
        }
    }
    if (m->defined_consumed != m->defined_total ||
        m->bodies_seen != m->defined_total)
        return afb_fail(err, NVMTL_AFB_ERR_DECL_MISMATCH, UINT32_MAX,
                        NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX,
                        m->defined_total - m->bodies_seen);
    return NVMTL_AFB_OK;
}

/* ---- Function body API ---- */

int nvmtl_afb_body_begin(nvmtl_afb_body_t **out,
                         const nvmtl_afb_env_t *env,
                         const nvmtl_afb_function_decl_t *decl,
                         nvmtl_afb_error_t *err)
{
    if (out) *out = NULL;
    if (!out || !env || !decl || !env->type_get || !env->value_count ||
        !env->value_get)
        return afb_fail(err, NVMTL_AFB_ERR_ARG, UINT32_MAX,
                        NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, 0);
    if (decl->is_proto != 0u)
        return afb_fail(err, NVMTL_AFB_ERR_DECL_MISMATCH, UINT32_MAX,
                        NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, decl->type_id);
    nvmtl_afb_type_t ft;
    {
        nvmtl_afb_error_t tmp;
        const int rc = afb_decl_type_check(env, decl, 0, &ft, &tmp);
        if (rc != NVMTL_AFB_OK) {
            if (err) *err = tmp;
            return rc;
        }
    }
    nvmtl_afb_body_t *b = (nvmtl_afb_body_t *)calloc(1u, sizeof *b);
    if (!b)
        return afb_fail(err, NVMTL_AFB_ERR_NOMEM, UINT32_MAX,
                        NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, 0);
    b->env = env;
    b->decl = *decl;
    b->fn_type = ft;
    b->ret_type = ft.ret_type;
    b->param_count = ft.param_count;
    b->stats.param_count = ft.param_count;
    b->min_base = env->value_count(env->ctx);
    if (err) {
        err->status = NVMTL_AFB_OK;
        err->record_code = UINT32_MAX;
        err->block_index = NVMTL_AFB_NO_INDEX;
        err->op_index = NVMTL_AFB_NO_INDEX;
        err->detail = 0;
    }
    *out = b;
    return NVMTL_AFB_OK;
}

static int afb_do_binop(nvmtl_afb_body_t *b, const nvmtl_afb_record_t *rec,
                        uint32_t base, uint32_t block_index,
                        nvmtl_afb_error_t *err)
{
    if (rec->op_count != 3u && rec->op_count != 4u)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_RECORD_OPERANDS,
                             rec->code, block_index, NVMTL_AFB_NO_INDEX,
                             rec->op_count);
    const uint64_t opc64 = rec->ops[2];
    const uint64_t flags = rec->op_count == 4u ? rec->ops[3] : 0u;
    if (opc64 > NVMTL_AFB_BINOP_XOR)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_UNSUPPORTED_OP,
                             rec->code, block_index, 2u,
                             opc64 > UINT32_MAX ? UINT32_MAX : (uint32_t)opc64);
    nvmtl_afb_value_t v0, v1;
    int rc = afb_resolve_rel(b, rec->code, block_index, base, rec->ops[0], 0u,
                             &v0, err);
    if (rc != NVMTL_AFB_OK) return rc;
    rc = afb_resolve_rel(b, rec->code, block_index, base, rec->ops[1], 1u,
                         &v1, err);
    if (rc != NVMTL_AFB_OK) return rc;
    if (v0.type_id != v1.type_id)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_TYPE_MISMATCH, rec->code,
                             block_index, 1u, v0.type_id);
    afb_shape_t sh;
    rc = afb_classify(b, v0.type_id, &sh, rec->code, block_index, 0u, err);
    if (rc != NVMTL_AFB_OK) return rc;
    if (sh.cls == 3u)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_UNSUPPORTED_TYPE,
                             rec->code, block_index, 0u, v0.type_id);
    const uint32_t opc = (uint32_t)opc64;
    if (sh.cls == 2u) {
        /* Float binary ops share the integer encoding: add/sub/mul/div/rem. */
        if (!(opc == NVMTL_AFB_BINOP_ADD || opc == NVMTL_AFB_BINOP_SUB ||
              opc == NVMTL_AFB_BINOP_MUL || opc == NVMTL_AFB_BINOP_SDIV ||
              opc == NVMTL_AFB_BINOP_SREM)) {
            return afb_body_fail(b, err, NVMTL_AFB_ERR_UNSUPPORTED_OP,
                                 rec->code, block_index, 2u, opc);
        }
        if ((flags & ~(uint64_t)0xFEu) != 0u)
            return afb_body_fail(b, err, NVMTL_AFB_ERR_UNSUPPORTED_FLAGS,
                                 rec->code, block_index, 3u,
                                 flags > UINT32_MAX ? UINT32_MAX : (uint32_t)flags);
    } else {
        uint64_t allowed = 0u;
        if (opc == NVMTL_AFB_BINOP_ADD || opc == NVMTL_AFB_BINOP_SUB ||
            opc == NVMTL_AFB_BINOP_MUL || opc == NVMTL_AFB_BINOP_SHL) {
            allowed = 0x3u; /* nuw | nsw */
        } else if (opc == NVMTL_AFB_BINOP_UDIV || opc == NVMTL_AFB_BINOP_SDIV ||
                   opc == NVMTL_AFB_BINOP_UREM || opc == NVMTL_AFB_BINOP_SREM ||
                   opc == NVMTL_AFB_BINOP_LSHR || opc == NVMTL_AFB_BINOP_ASHR) {
            allowed = 0x1u; /* exact */
        }
        if ((flags & ~allowed) != 0u)
            return afb_body_fail(b, err, NVMTL_AFB_ERR_UNSUPPORTED_FLAGS,
                                 rec->code, block_index, 3u,
                                 flags > UINT32_MAX ? UINT32_MAX : (uint32_t)flags);
    }
    rc = afb_result_append(b, base, v0.type_id, err, rec->code, block_index,
                           0u);
    if (rc != NVMTL_AFB_OK) return rc;
    b->stats.binops++;
    b->min_base = base + 1u;
    return NVMTL_AFB_OK;
}

static int afb_do_cast(nvmtl_afb_body_t *b, const nvmtl_afb_record_t *rec,
                       uint32_t base, uint32_t block_index,
                       nvmtl_afb_error_t *err)
{
    if (rec->op_count != 3u)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_RECORD_OPERANDS,
                             rec->code, block_index, NVMTL_AFB_NO_INDEX,
                             rec->op_count);
    const uint64_t dest64 = rec->ops[1];
    const uint64_t cop64 = rec->ops[2];
    if (dest64 > UINT32_MAX)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_BAD_TYPE, rec->code,
                             block_index, 1u, UINT32_MAX);
    if (cop64 > NVMTL_AFB_CAST_BITCAST)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_UNSUPPORTED_CAST,
                             rec->code, block_index, 2u,
                             cop64 > UINT32_MAX ? UINT32_MAX : (uint32_t)cop64);
    const uint32_t dest = (uint32_t)dest64;
    const uint32_t cop = (uint32_t)cop64;
    nvmtl_afb_value_t src;
    int rc = afb_resolve_rel(b, rec->code, block_index, base, rec->ops[0], 0u,
                             &src, err);
    if (rc != NVMTL_AFB_OK) return rc;
    afb_shape_t ss, ds;
    rc = afb_classify(b, src.type_id, &ss, rec->code, block_index, 0u, err);
    if (rc != NVMTL_AFB_OK) return rc;
    rc = afb_classify(b, dest, &ds, rec->code, block_index, 1u, err);
    if (rc != NVMTL_AFB_OK) return rc;
    if (cop != NVMTL_AFB_CAST_BITCAST) {
        if (ss.is_vector != ds.is_vector || ss.lanes != ds.lanes)
            return afb_body_fail(b, err, NVMTL_AFB_ERR_TYPE_MISMATCH,
                                 rec->code, block_index, 1u, dest);
    }
    int ok = 0;
    switch (cop) {
    case NVMTL_AFB_CAST_TRUNC:
        ok = ss.cls == 1u && ds.cls == 1u && ds.bits < ss.bits;
        break;
    case NVMTL_AFB_CAST_ZEXT:
    case NVMTL_AFB_CAST_SEXT:
        ok = ss.cls == 1u && ds.cls == 1u && ds.bits > ss.bits;
        break;
    case NVMTL_AFB_CAST_FPTOUI:
    case NVMTL_AFB_CAST_FPTOSI:
        ok = ss.cls == 2u && ds.cls == 1u;
        break;
    case NVMTL_AFB_CAST_UITOFP:
    case NVMTL_AFB_CAST_SITOFP:
        ok = ss.cls == 1u && ds.cls == 2u;
        break;
    case NVMTL_AFB_CAST_FPTRUNC:
        ok = ss.cls == 2u && ds.cls == 2u && ds.bits < ss.bits;
        break;
    case NVMTL_AFB_CAST_FPEXT:
        ok = ss.cls == 2u && ds.cls == 2u && ds.bits > ss.bits;
        break;
    case NVMTL_AFB_CAST_PTRTOINT:
        ok = ss.cls == 3u && ds.cls == 1u && !ss.is_vector && !ds.is_vector;
        break;
    case NVMTL_AFB_CAST_INTTOPTR:
        ok = ss.cls == 1u && ds.cls == 3u && !ss.is_vector && !ds.is_vector;
        break;
    case NVMTL_AFB_CAST_BITCAST: {
        uint64_t sb = 0, db = 0;
        if (!afb_total_bits(b, src.type_id, &sb, rec->code, block_index, 0u,
                            err)) {
            if (b->failed) return b->fail.status;
            return afb_body_fail(b, err, NVMTL_AFB_ERR_UNSUPPORTED_TYPE,
                                 rec->code, block_index, 0u, src.type_id);
        }
        if (!afb_total_bits(b, dest, &db, rec->code, block_index, 1u, err)) {
            if (b->failed) return b->fail.status;
            return afb_body_fail(b, err, NVMTL_AFB_ERR_UNSUPPORTED_TYPE,
                                 rec->code, block_index, 1u, dest);
        }
        ok = sb != 0u && sb == db;
        break;
    }
    default:
        ok = 0;
        break;
    }
    if (!ok)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_UNSUPPORTED_CAST,
                             rec->code, block_index, 2u, cop);
    rc = afb_result_append(b, base, dest, err, rec->code, block_index, 1u);
    if (rc != NVMTL_AFB_OK) return rc;
    b->stats.casts++;
    b->min_base = base + 1u;
    return NVMTL_AFB_OK;
}

static int afb_do_ret(nvmtl_afb_body_t *b, const nvmtl_afb_record_t *rec,
                      uint32_t base, uint32_t block_index,
                      nvmtl_afb_error_t *err)
{
    if (rec->op_count > 1u)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_RECORD_OPERANDS,
                             rec->code, block_index, NVMTL_AFB_NO_INDEX,
                             rec->op_count);
    nvmtl_afb_type_t rt;
    if (!afb_type_get(b->env, b->ret_type, &rt) || !afb_type_return_ok(&rt))
        return afb_body_fail(b, err, NVMTL_AFB_ERR_BAD_TYPE, rec->code,
                             block_index, NVMTL_AFB_NO_INDEX, b->ret_type);
    if (rec->op_count == 0u) {
        if (rt.kind != NVMTL_AFB_TYPE_VOID)
            return afb_body_fail(b, err, NVMTL_AFB_ERR_TYPE_MISMATCH,
                                 rec->code, block_index, NVMTL_AFB_NO_INDEX,
                                 b->ret_type);
    } else {
        if (rt.kind == NVMTL_AFB_TYPE_VOID)
            return afb_body_fail(b, err, NVMTL_AFB_ERR_TYPE_MISMATCH,
                                 rec->code, block_index, 0u, b->ret_type);
        nvmtl_afb_value_t v;
        const int rc = afb_resolve_rel(b, rec->code, block_index, base,
                                       rec->ops[0], 0u, &v, err);
        if (rc != NVMTL_AFB_OK) return rc;
        if (v.type_id != b->ret_type)
            return afb_body_fail(b, err, NVMTL_AFB_ERR_TYPE_MISMATCH,
                                 rec->code, block_index, 0u, v.type_id);
    }
    {
        const int crc = afb_mark_terminator(b, rec->code, err);
        if (crc != NVMTL_AFB_OK) return crc;
    }
    b->stats.returns++;
    b->min_base = base;
    return NVMTL_AFB_OK;
}

static int afb_do_br(nvmtl_afb_body_t *b, const nvmtl_afb_record_t *rec,
                     uint32_t base, uint32_t block_index,
                     nvmtl_afb_error_t *err)
{
    if (rec->op_count != 1u && rec->op_count != 3u)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_RECORD_OPERANDS,
                             rec->code, block_index, NVMTL_AFB_NO_INDEX,
                             rec->op_count);
    const uint32_t n = (uint32_t)rec->op_count;
    for (uint32_t i = 0; i < (n == 1u ? 1u : 2u); i++) {
        if (rec->ops[i] >= (uint64_t)b->declared_blocks)
            return afb_body_fail(b, err, NVMTL_AFB_ERR_CONTROL_FLOW,
                                 rec->code, block_index, i,
                                 rec->ops[i] > UINT32_MAX ? UINT32_MAX
                                                          : (uint32_t)rec->ops[i]);
    }
    if (n == 3u) {
        nvmtl_afb_value_t cond;
        const int rc = afb_resolve_rel(b, rec->code, block_index, base,
                                       rec->ops[2], 2u, &cond, err);
        if (rc != NVMTL_AFB_OK) return rc;
        afb_shape_t sh;
        const int sc = afb_classify(b, cond.type_id, &sh, rec->code,
                                    block_index, 2u, err);
        if (sc != NVMTL_AFB_OK) return sc;
        if (sh.is_vector || sh.cls != 1u || sh.bits != 1u)
            return afb_body_fail(b, err, NVMTL_AFB_ERR_TYPE_MISMATCH,
                                 rec->code, block_index, 2u, cond.type_id);
    }
    {
        const int crc = afb_mark_terminator(b, rec->code, err);
        if (crc != NVMTL_AFB_OK) return crc;
    }
    b->stats.branches++;
    b->min_base = base;
    return NVMTL_AFB_OK;
}

static int afb_do_switch(nvmtl_afb_body_t *b, const nvmtl_afb_record_t *rec,
                         uint32_t base, uint32_t block_index,
                         nvmtl_afb_error_t *err)
{
    if (rec->op_count < 5u || ((rec->op_count - 3u) & 1u) != 0u)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_RECORD_OPERANDS,
                             rec->code, block_index, NVMTL_AFB_NO_INDEX,
                             rec->op_count);
    if (rec->ops[0] > UINT32_MAX)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_BAD_TYPE, rec->code,
                             block_index, 0u, UINT32_MAX);
    const uint32_t cond_type = (uint32_t)rec->ops[0];
    nvmtl_afb_type_t ct;
    if (!afb_type_get(b->env, cond_type, &ct) ||
        ct.kind != NVMTL_AFB_TYPE_INTEGER || ct.int_bits == 0u ||
        ct.int_bits > 64u)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_BAD_TYPE, rec->code,
                             block_index, 0u, cond_type);
    nvmtl_afb_value_t cond;
    int rc = afb_resolve_rel(b, rec->code, block_index, base, rec->ops[1], 1u,
                             &cond, err);
    if (rc != NVMTL_AFB_OK) return rc;
    if (cond.type_id != cond_type)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_TYPE_MISMATCH, rec->code,
                             block_index, 1u, cond.type_id);
    if (rec->ops[2] >= (uint64_t)b->declared_blocks)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_CONTROL_FLOW, rec->code,
                             block_index, 2u,
                             rec->ops[2] > UINT32_MAX ? UINT32_MAX
                                                      : (uint32_t)rec->ops[2]);
    const uint32_t pairs = (rec->op_count - 3u) / 2u;
    for (uint32_t i = 0; i < pairs; i++) {
        const uint32_t val_op = 3u + 2u * i;
        const uint32_t blk_op = 4u + 2u * i;
        nvmtl_afb_value_t cv;
        rc = afb_resolve_abs_constant(b, rec->code, block_index, base,
                                      rec->ops[val_op], val_op, &cv, err);
        if (rc != NVMTL_AFB_OK) return rc;
        if (cv.type_id != cond_type)
            return afb_body_fail(b, err, NVMTL_AFB_ERR_TYPE_MISMATCH,
                                 rec->code, block_index, val_op, cv.type_id);
        for (uint32_t j = 0; j < i; j++)
            if (rec->ops[val_op] == rec->ops[3u + 2u * j])
                return afb_body_fail(b, err, NVMTL_AFB_ERR_MALFORMED,
                                     rec->code, block_index, val_op,
                                     rec->ops[val_op] > UINT32_MAX
                                         ? UINT32_MAX
                                         : (uint32_t)rec->ops[val_op]);
        if (rec->ops[blk_op] >= (uint64_t)b->declared_blocks)
            return afb_body_fail(b, err, NVMTL_AFB_ERR_CONTROL_FLOW,
                                 rec->code, block_index, blk_op,
                                 rec->ops[blk_op] > UINT32_MAX
                                     ? UINT32_MAX
                                     : (uint32_t)rec->ops[blk_op]);
    }
    {
        const int crc = afb_mark_terminator(b, rec->code, err);
        if (crc != NVMTL_AFB_OK) return crc;
    }
    b->stats.switches++;
    b->min_base = base;
    return NVMTL_AFB_OK;
}

int nvmtl_afb_body_record(nvmtl_afb_body_t *b,
                          const nvmtl_afb_record_t *rec,
                          nvmtl_afb_error_t *err)
{
    if (!b || !rec)
        return afb_fail(err, NVMTL_AFB_ERR_ARG, UINT32_MAX,
                        NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, 0);
    if (b->failed) {
        if (err) *err = b->fail;
        return b->fail.status;
    }
    if (b->ended)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_STATE, rec->code,
                             NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, 0);
    if (b->record_count >= NVMTL_AFB_MAX_RECORDS)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_LIMIT, rec->code,
                             NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX,
                             b->record_count);
    if (rec->op_count > NVMTL_AFB_MAX_RECORD_OPS)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_RECORD_OPERANDS,
                             rec->code, NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX,
                             rec->op_count);
    if (rec->op_count != 0u && !rec->ops)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_ARG, rec->code,
                             NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, 0);
    if (rec->code != NVMTL_AFB_CODE_DECLAREBLOCKS &&
        !(rec->code == NVMTL_AFB_CODE_BINOP || rec->code == NVMTL_AFB_CODE_CAST ||
          rec->code == NVMTL_AFB_CODE_RET || rec->code == NVMTL_AFB_CODE_BR ||
          rec->code == NVMTL_AFB_CODE_SWITCH ||
          rec->code == NVMTL_AFB_CODE_UNREACHABLE)) {
        return afb_body_fail(b, err, NVMTL_AFB_ERR_UNSUPPORTED_OP, rec->code,
                             NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX,
                             rec->code);
    }
    if (rec->payload_kind != NVMTL_AFB_PAYLOAD_NONE || rec->payload_len != 0u)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_PAYLOAD, rec->code,
                             NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX,
                             rec->payload_kind);
    b->record_count++;
    b->stats.records++;

    if (rec->code == NVMTL_AFB_CODE_DECLAREBLOCKS) {
        if (b->has_declareblocks || b->next_block != 0u || b->cur_started ||
            b->terminated_blocks != 0u)
            return afb_body_fail(b, err, NVMTL_AFB_ERR_MALFORMED, rec->code,
                                 NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX,
                                 rec->op_count);
        if (rec->op_count != 1u || rec->ops[0] == 0u ||
            rec->ops[0] > NVMTL_AFB_MAX_BLOCKS)
            return afb_body_fail(b, err, NVMTL_AFB_ERR_RECORD_OPERANDS,
                                 rec->code, NVMTL_AFB_NO_INDEX,
                                 NVMTL_AFB_NO_INDEX, rec->op_count);
        {
            const uint32_t base = b->env->value_count(b->env->ctx);
            if (base < b->min_base)
                return afb_body_fail(b, err, NVMTL_AFB_ERR_INVALID_REFERENCE,
                                     rec->code, NVMTL_AFB_NO_INDEX,
                                     NVMTL_AFB_NO_INDEX, base);
            b->min_base = base;
        }
        b->has_declareblocks = 1;
        b->declared_blocks = (uint32_t)rec->ops[0];
        b->stats.declareblocks++;
        b->stats.blocks_declared = (uint32_t)rec->ops[0];
        return NVMTL_AFB_OK;
    }

    {
        const int prc = afb_prepare_instruction(b, rec->code, err);
        if (prc != NVMTL_AFB_OK) return prc;
    }
    const uint32_t block_index = b->next_block;
    const uint32_t base = b->env->value_count(b->env->ctx);
    if (base < b->min_base)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_INVALID_REFERENCE,
                             rec->code, block_index, NVMTL_AFB_NO_INDEX, base);
    switch (rec->code) {
    case NVMTL_AFB_CODE_BINOP:
        return afb_do_binop(b, rec, base, block_index, err);
    case NVMTL_AFB_CODE_CAST:
        return afb_do_cast(b, rec, base, block_index, err);
    case NVMTL_AFB_CODE_RET:
        return afb_do_ret(b, rec, base, block_index, err);
    case NVMTL_AFB_CODE_BR:
        return afb_do_br(b, rec, base, block_index, err);
    case NVMTL_AFB_CODE_SWITCH:
        return afb_do_switch(b, rec, base, block_index, err);
    case NVMTL_AFB_CODE_UNREACHABLE:
        if (rec->op_count != 0u)
            return afb_body_fail(b, err, NVMTL_AFB_ERR_RECORD_OPERANDS,
                                 rec->code, block_index, NVMTL_AFB_NO_INDEX,
                                 rec->op_count);
        {
            const int crc = afb_mark_terminator(b, rec->code, err);
            if (crc != NVMTL_AFB_OK) return crc;
        }
        b->stats.unreachables++;
        b->min_base = base;
        return NVMTL_AFB_OK;
    default:
        return afb_body_fail(b, err, NVMTL_AFB_ERR_UNSUPPORTED_OP, rec->code,
                             block_index, NVMTL_AFB_NO_INDEX, rec->code);
    }
}

int nvmtl_afb_body_end(nvmtl_afb_body_t *b, nvmtl_afb_error_t *err)
{
    if (!b)
        return afb_fail(err, NVMTL_AFB_ERR_ARG, UINT32_MAX,
                        NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, 0);
    if (b->failed) {
        if (err) *err = b->fail;
        return b->fail.status;
    }
    if (b->ended)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_STATE, UINT32_MAX,
                             NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, 0);
    if (!b->has_declareblocks)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_CONTROL_FLOW, UINT32_MAX,
                             NVMTL_AFB_NO_INDEX, NVMTL_AFB_NO_INDEX, 0);
    if (b->terminated_blocks != b->declared_blocks || !b->cur_terminated ||
        b->next_block != b->declared_blocks - 1u)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_CONTROL_FLOW, UINT32_MAX,
                             b->next_block, NVMTL_AFB_NO_INDEX,
                             b->terminated_blocks);
    if (b->env->value_count(b->env->ctx) < b->min_base)
        return afb_body_fail(b, err, NVMTL_AFB_ERR_INVALID_REFERENCE,
                             UINT32_MAX, NVMTL_AFB_NO_INDEX,
                             NVMTL_AFB_NO_INDEX, b->min_base);
    b->stats.blocks_terminated = b->terminated_blocks;
    b->ended = 1;
    if (err) {
        err->status = NVMTL_AFB_OK;
        err->record_code = UINT32_MAX;
        err->block_index = NVMTL_AFB_NO_INDEX;
        err->op_index = NVMTL_AFB_NO_INDEX;
        err->detail = 0;
    }
    return NVMTL_AFB_OK;
}

void nvmtl_afb_body_stats(const nvmtl_afb_body_t *b, nvmtl_afb_stats_t *out)
{
    if (!out) return;
    if (!b) {
        memset(out, 0, sizeof *out);
        return;
    }
    *out = b->stats;
}

void nvmtl_afb_body_free(nvmtl_afb_body_t *b)
{
    if (!b) return;
    free(b->results);
    free(b);
}

/* ---- Explicit read-only adapter for the existing semantic layer ---- */

static int afb_sem_type_get(void *ctx, uint32_t type_id, nvmtl_afb_type_t *out)
{
    const nvmtl_air_sem_module_t *mod = (const nvmtl_air_sem_module_t *)ctx;
    nvmtl_afb_type_t t;
    if (!mod || !out || type_id >= mod->type_count) return 1;
    const nvmtl_air_sem_type_t *st = &mod->types[type_id];
    memset(&t, 0, sizeof t);
    switch (st->kind) {
    case NVMTL_AIR_SEM_TYPE_VOID:
        t.kind = NVMTL_AFB_TYPE_VOID;
        break;
    case NVMTL_AIR_SEM_TYPE_INTEGER:
        t.kind = NVMTL_AFB_TYPE_INTEGER;
        t.int_bits = st->int_bits;
        break;
    case NVMTL_AIR_SEM_TYPE_POINTER:
        t.kind = NVMTL_AFB_TYPE_POINTER;
        t.pointer_bits = 64u; /* AIR target is LP64 */
        t.addrspace = st->addrspace;
        t.elem_type = st->elem_type;
        break;
    case NVMTL_AIR_SEM_TYPE_FUNCTION:
        t.kind = NVMTL_AFB_TYPE_FUNCTION;
        t.ret_type = st->ret_type;
        t.param_count = st->param_count;
        break;
    case NVMTL_AIR_SEM_TYPE_FLOAT:
        t.kind = NVMTL_AFB_TYPE_FLOAT;
        t.float_bits = st->float_bits ? st->float_bits : 32u;
        break;
    case NVMTL_AIR_SEM_TYPE_VECTOR:
        t.kind = NVMTL_AFB_TYPE_VECTOR;
        t.elem_type = st->elem_type;
        t.elem_count = st->elem_count;
        break;
    default:
        /* Numeric values fixed by the pinned semantic layer contract for
         * Item 339 kinds not present in the older header: 6 STRUCT,
         * 7 ARRAY, 8 HALF, 9 LABEL, 10 OPAQUE, 11 METADATA. */
        if (st->kind == 8u) {
            t.kind = NVMTL_AFB_TYPE_FLOAT;
            t.float_bits = 16u;
        } else if (st->kind == 6u) {
            t.kind = NVMTL_AFB_TYPE_STRUCT;
        } else if (st->kind == 7u) {
            t.kind = NVMTL_AFB_TYPE_ARRAY;
            t.elem_type = st->elem_type;
        } else if (st->kind == 9u) {
            t.kind = NVMTL_AFB_TYPE_LABEL;
        } else if (st->kind == 10u) {
            t.kind = NVMTL_AFB_TYPE_OPAQUE;
        } else if (st->kind == 11u) {
            t.kind = NVMTL_AFB_TYPE_METADATA;
        } else {
            return 1;
        }
        break;
    }
    *out = t;
    return 0;
}

static uint32_t afb_sem_value_count(void *ctx)
{
    const nvmtl_air_sem_module_t *mod = (const nvmtl_air_sem_module_t *)ctx;
    return mod ? mod->value_count : 0u;
}

static int afb_sem_value_get(void *ctx, uint32_t value_id,
                             nvmtl_afb_value_t *out)
{
    const nvmtl_air_sem_module_t *mod = (const nvmtl_air_sem_module_t *)ctx;
    if (!mod || !out || value_id >= mod->value_count) return 1;
    const nvmtl_air_sem_value_t *v = &mod->values[value_id];
    out->type_id = v->type_id;
    switch (v->kind) {
    case NVMTL_AIR_SEM_VALUE_NONE:        out->kind = NVMTL_AFB_VALUE_NONE; break;
    case NVMTL_AIR_SEM_VALUE_FUNCTION:    out->kind = NVMTL_AFB_VALUE_FUNCTION; break;
    case NVMTL_AIR_SEM_VALUE_CONSTANT:    out->kind = NVMTL_AFB_VALUE_CONSTANT; break;
    case NVMTL_AIR_SEM_VALUE_ARGUMENT:    out->kind = NVMTL_AFB_VALUE_ARGUMENT; break;
    case NVMTL_AIR_SEM_VALUE_INSTRUCTION: out->kind = NVMTL_AFB_VALUE_INSTRUCTION; break;
    default:
        out->kind = NVMTL_AFB_VALUE_OTHER;
        break;
    }
    return 0;
}

static uint32_t afb_sem_decl_count(void *ctx)
{
    const nvmtl_air_sem_module_t *mod = (const nvmtl_air_sem_module_t *)ctx;
    return mod ? mod->func_count : 0u;
}

static int afb_sem_decl_get(void *ctx, uint32_t index,
                            nvmtl_afb_function_decl_t *out)
{
    const nvmtl_air_sem_module_t *mod = (const nvmtl_air_sem_module_t *)ctx;
    if (!mod || !out || index >= mod->func_count) return 1;
    const nvmtl_air_sem_function_t *fn = &mod->functions[index];
    out->type_id = fn->type_id;
    out->is_proto = 0u;
    out->linkage = fn->linkage;
    out->calling_conv = NVMTL_AFB_CALLING_CONV_C;
    return 0;
}

void nvmtl_afb_env_from_sem_module(nvmtl_afb_env_t *env,
                                   const nvmtl_air_sem_module_t *mod)
{
    if (!env) return;
    memset(env, 0, sizeof *env);
    env->ctx = (void *)mod;
    env->type_get = afb_sem_type_get;
    env->value_count = afb_sem_value_count;
    env->value_get = afb_sem_value_get;
    env->decl_count = afb_sem_decl_count;
    env->decl_get = afb_sem_decl_get;
}
