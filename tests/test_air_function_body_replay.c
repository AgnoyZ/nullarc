/*
 * NullArc - AIR block 12 offline extraction/replay harness (test-only).
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * This test-only helper reuses the existing pure-C bitstream reader
 * primitives from src/nmplugin/nvmtl_air_decode.c (included verbatim in this
 * translation unit; the shared file is not modified) to walk a raw AIR
 * bitstream, locate FUNCTION_BLOCK (block id 12) bodies, and feed their
 * decoded records to src/nmplugin/nvmtl_air_function_body.c through its
 * explicit read-only environment interface. It never runs the full AIR/NIR
 * semantic pipeline, never writes to the input files and emits only
 * sanitized aggregate counters (no paths, names, hashes or raw bitcode).
 *
 * Input list format (generated in an ignored build directory):
 *   <path>\t<wrapper_abs_offset>
 * The wrapper at abs_offset points to the raw AIR bitstream (MTLB entries).
 * CPU-only, single-threaded; run under nice -n 15.
 */
#define _POSIX_C_SOURCE 200809L

#include "nvmtl_air_function_body.h"
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "nvmtl_air_decode.c"
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define RP_MAX_TYPES 512u
#define RP_MAX_PARAMS 64u
#define RP_MAX_DECLS 1024u
#define RP_MAX_ENTRY_BYTES (2u * 1024u * 1024u + 4096u)
#define RP_MAX_VALUES 131072u
#define RP_MAX_COUNT_KEYS 256u
#define RP_MAX_STATUS_KEYS 32u
#define RP_MAX_RECORD_OPS 1024u

/* Public LLVM bitcode TYPE_BLOCK record codes (independent of any newer
 * decoder header macro additions). */
#define RP_TYPE_NUMENTRY       1u
#define RP_TYPE_VOID           2u
#define RP_TYPE_FLOAT          3u
#define RP_TYPE_DOUBLE         4u
#define RP_TYPE_LABEL          5u
#define RP_TYPE_OPAQUE         6u
#define RP_TYPE_INTEGER        7u
#define RP_TYPE_POINTER        8u
#define RP_TYPE_HALF          10u
#define RP_TYPE_ARRAY         11u
#define RP_TYPE_VECTOR        12u
#define RP_TYPE_METADATA      16u
#define RP_TYPE_STRUCT_ANON   18u
#define RP_TYPE_STRUCT_NAME   19u
#define RP_TYPE_STRUCT_NAMED  20u
#define RP_TYPE_FUNCTION      21u
#define RP_TYPE_OPAQUE_PTR    25u
#define RP_CST_SETTYPE         1u

typedef struct {
    nvmtl_afb_type_t v;
    uint32_t param_types[RP_MAX_PARAMS];
    uint32_t stored_params;
} rp_type_t;

typedef struct {
    uint32_t code;
    uint32_t count;
    uint64_t ops[RP_MAX_RECORD_OPS];
    uint8_t  payload_kind;   /* NV_PAYLOAD_* */
    uint32_t payload_len;
    const uint8_t *blob;
    size_t blob_size;
} rp_record_t;

typedef struct {
    uint64_t entries_listed;
    uint64_t entries_ok;
    uint64_t entries_extract_error;
    uint64_t entries_type_mismatch;
    uint64_t mapping_errors;
    uint64_t bodies_total;
    uint64_t bodies_accepted;
    uint64_t bodies_rejected;
    uint64_t body_begin_errors;
    uint64_t records_accepted_total;
    uint64_t records_rejected_total;
    uint64_t accepted_by_code[RP_MAX_COUNT_KEYS];
    uint64_t rejected_by_code[RP_MAX_COUNT_KEYS];
    uint64_t rejected_by_status[RP_MAX_STATUS_KEYS];
} rp_counters_t;

typedef struct {
    rp_type_t types[RP_MAX_TYPES];
    uint32_t type_count;
    int      has_num_entry;
    uint32_t num_entry;
    nvmtl_afb_value_t *values;
    uint32_t value_count;
    uint32_t value_cap;
    nvmtl_afb_function_decl_t decls[RP_MAX_DECLS];
    uint32_t decl_count;
    nvmtl_afb_env_t env;
    nvmtl_afb_mapping_t map;
    int map_initialized;
    int extract_failed;
} rp_entry_t;

static int rp_add_value(rp_entry_t *re, uint32_t kind, uint32_t type_id)
{
    if (re->value_count >= RP_MAX_VALUES) return -1;
    if (re->value_count == re->value_cap) {
        uint32_t nc = re->value_cap ? re->value_cap * 2u : 1024u;
        if (nc > RP_MAX_VALUES) nc = RP_MAX_VALUES;
        nvmtl_afb_value_t *nv = (nvmtl_afb_value_t *)realloc(
            re->values, (size_t)nc * sizeof *nv);
        if (!nv) return -1;
        re->values = nv;
        re->value_cap = nc;
    }
    re->values[re->value_count].kind = kind;
    re->values[re->value_count].type_id = type_id;
    re->value_count++;
    return 0;
}

static int rp_type_get(void *ctx, uint32_t type_id, nvmtl_afb_type_t *out)
{
    rp_entry_t *re = (rp_entry_t *)ctx;
    if (!re || !out || type_id >= re->type_count) return 1;
    *out = re->types[type_id].v;
    return 0;
}

static uint32_t rp_value_count(void *ctx)
{
    return ((rp_entry_t *)ctx)->value_count;
}

static int rp_value_get(void *ctx, uint32_t value_id, nvmtl_afb_value_t *out)
{
    rp_entry_t *re = (rp_entry_t *)ctx;
    if (!re || !out || value_id >= re->value_count) return 1;
    if (re->values[value_id].type_id == UINT32_MAX) return 1;
    *out = re->values[value_id];
    return 0;
}

static uint32_t rp_decl_count(void *ctx)
{
    return ((rp_entry_t *)ctx)->decl_count;
}

static int rp_decl_get(void *ctx, uint32_t index,
                       nvmtl_afb_function_decl_t *out)
{
    rp_entry_t *re = (rp_entry_t *)ctx;
    if (!re || !out || index >= re->decl_count) return 1;
    *out = re->decls[index];
    return 0;
}

static void rp_entry_bind(rp_entry_t *re)
{
    memset(&re->env, 0, sizeof re->env);
    re->env.ctx = re;
    re->env.type_get = rp_type_get;
    re->env.value_count = rp_value_count;
    re->env.value_get = rp_value_get;
    re->env.decl_count = rp_decl_count;
    re->env.decl_get = rp_decl_get;
}

static int rp_u32(uint64_t v, uint32_t *out)
{
    if (v > UINT32_MAX) return -1;
    *out = (uint32_t)v;
    return 0;
}


static int rp_decode_unabbrev(nv_state_t *s, nv_ctx_t *ctx, nv_reader_t *r,
                              rp_record_t *rec)
{
    (void)s; (void)ctx;
    memset(rec, 0, sizeof *rec);
    uint64_t code = 0, nops = 0;
    int rc = nv_rd_vbr(r, 6u, &code);
    if (rc) return rc;
    rc = nv_rd_vbr(r, 6u, &nops);
    if (rc) return rc;
    if (code > UINT32_MAX) return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
    rec->code = (uint32_t)code;
    if (nops > RP_MAX_RECORD_OPS) return NVMTL_AIR_DECODE_ERR_RECORD_LIMIT;
    for (uint32_t i = 0; i < (uint32_t)nops; i++) {
        uint64_t v = 0;
        rc = nv_rd_vbr(r, 6u, &v);
        if (rc) return rc;
        rec->ops[rec->count++] = v;
    }
    return NVMTL_AIR_DECODE_OK;
}

static int rp_decode_abbrev(const nv_abbrev_t *ab, nv_reader_t *r,
                            rp_record_t *rec)
{
    memset(rec, 0, sizeof *rec);
    if (!ab->field_count) return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
    const nv_op_t *code_op = &ab->fields[0];
    if (code_op->kind != NV_OP_LITERAL && code_op->kind != NV_OP_FIXED &&
        code_op->kind != NV_OP_VBR)
        return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
    uint64_t code = 0;
    int rc = nv_decode_scalar(r, code_op, &code);
    if (rc) return rc;
    if (code > UINT32_MAX) return NVMTL_AIR_DECODE_ERR_BAD_ABBREV;
    rec->code = (uint32_t)code;
    for (uint32_t i = 1; i < ab->field_count; i++) {
        if (rec->count >= RP_MAX_RECORD_OPS)
            return NVMTL_AIR_DECODE_ERR_RECORD_LIMIT;
        uint64_t v = 0;
        rc = nv_decode_scalar(r, &ab->fields[i], &v);
        if (rc) return rc;
        rec->ops[rec->count++] = v;
    }
    if (ab->payload_kind != NV_PAYLOAD_NONE) {
        uint64_t len = 0;
        rc = nv_rd_vbr(r, 6u, &len);
        if (rc) return rc;
        if (ab->payload_kind == NV_PAYLOAD_BLOB) {
            if (len > UINT32_MAX) return NVMTL_AIR_DECODE_ERR_OVERSIZE;
            rc = nv_rd_align32(r);
            if (rc) return rc;
            const size_t bits = (size_t)len * 8u;
            if (r->bit > r->size * 8u || bits > r->size * 8u - r->bit)
                return NVMTL_AIR_DECODE_ERR_TRUNCATED;
            const size_t boff = r->bit / 8u;
            r->bit += bits;
            rc = nv_rd_align32(r);
            if (rc) return rc;
            rec->payload_kind = NV_PAYLOAD_BLOB;
            rec->payload_len = (uint32_t)len;
            rec->blob = r->data + boff;
            rec->blob_size = (size_t)len;
        } else {
            if (len > 65536u ||
                len > (uint64_t)(RP_MAX_RECORD_OPS - rec->count))
                return NVMTL_AIR_DECODE_ERR_RECORD_LIMIT;
            for (uint64_t i = 0; i < len; i++) {
                uint64_t v = 0;
                rc = nv_decode_scalar(r, &ab->payload_elem, &v);
                if (rc) return rc;
                rec->ops[rec->count++] = v;
            }
            rec->payload_kind = NV_PAYLOAD_ARRAY;
            rec->payload_len = (uint32_t)len;
        }
    }
    return NVMTL_AIR_DECODE_OK;
}

static int rp_module_record(rp_entry_t *re, const rp_record_t *rec)
{
    switch (rec->code) {
    case NV_MODULE_CODE_FUNCTION: {
        if (rec->count < 6u || rec->payload_kind == NV_PAYLOAD_BLOB)
            return -1;
        if (re->decl_count >= RP_MAX_DECLS) return -1;
        nvmtl_afb_function_decl_t d;
        memset(&d, 0, sizeof d);
        if (rp_u32(rec->ops[2], &d.type_id) ||
            rp_u32(rec->ops[3], &d.calling_conv) ||
            rp_u32(rec->ops[4], &d.is_proto) ||
            rp_u32(rec->ops[5], &d.linkage))
            return -1;
        re->decls[re->decl_count++] = d;
        return rp_add_value(re, NVMTL_AFB_VALUE_FUNCTION, d.type_id);
    }
    case 7u: { /* MODULE_CODE_GLOBALVAR */
        if (rec->count < 3u || rec->payload_kind == NV_PAYLOAD_BLOB)
            return -1;
        uint32_t ty = 0;
        if (rp_u32(rec->ops[2], &ty)) return -1;
        return rp_add_value(re, NVMTL_AFB_VALUE_GLOBAL, ty);
    }
    case 9u:  /* ALIAS_OLD */
    case 14u: /* ALIAS */
    case 18u: /* IFUNC */
        return -1; /* not present in the sampled corpus; fail closed */
    case 1u: case 2u: case 3u: case 4u: case 5u: case 6u:
    case 11u: case 12u: case 13u: case 15u: case 16u: case 17u:
    case 19u: case 20u:
        return 0;
    default:
        return -1;
    }
}

static int rp_type_record(rp_entry_t *re, const rp_record_t *rec)
{
    if (rec->payload_kind == NV_PAYLOAD_BLOB) return -1;
    if (rec->code == RP_TYPE_NUMENTRY) {
        if (rec->count != 1u || re->has_num_entry) return -1;
        if (rp_u32(rec->ops[0], &re->num_entry) || rec->ops[0] > RP_MAX_TYPES)
            return -1;
        re->has_num_entry = 1;
        return 0;
    }
    if (rec->code == RP_TYPE_STRUCT_NAME) {
        return rec->count == 0u ? -1 : 0;
    }
    if (re->type_count >= RP_MAX_TYPES) return -1;
    rp_type_t *t = &re->types[re->type_count];
    memset(t, 0, sizeof *t);
    switch (rec->code) {
    case RP_TYPE_VOID:
        t->v.kind = NVMTL_AFB_TYPE_VOID;
        break;
    case RP_TYPE_FLOAT:
        t->v.kind = NVMTL_AFB_TYPE_FLOAT;
        t->v.float_bits = 32u;
        break;
    case RP_TYPE_DOUBLE:
        t->v.kind = NVMTL_AFB_TYPE_FLOAT;
        t->v.float_bits = 64u;
        break;
    case RP_TYPE_HALF:
        t->v.kind = NVMTL_AFB_TYPE_FLOAT;
        t->v.float_bits = 16u;
        break;
    case RP_TYPE_LABEL:
        t->v.kind = NVMTL_AFB_TYPE_LABEL;
        break;
    case RP_TYPE_OPAQUE:
        t->v.kind = NVMTL_AFB_TYPE_OPAQUE;
        break;
    case RP_TYPE_METADATA:
        t->v.kind = NVMTL_AFB_TYPE_METADATA;
        break;
    case RP_TYPE_INTEGER:
        if (rec->count != 1u || rec->ops[0] == 0u || rec->ops[0] > 64u)
            return -1;
        t->v.kind = NVMTL_AFB_TYPE_INTEGER;
        t->v.int_bits = (uint32_t)rec->ops[0];
        break;
    case RP_TYPE_POINTER:
        if (rec->count != 2u) return -1;
        t->v.kind = NVMTL_AFB_TYPE_POINTER;
        t->v.pointer_bits = 64u;
        if (rp_u32(rec->ops[1], &t->v.addrspace) ||
            rp_u32(rec->ops[0], &t->v.elem_type))
            return -1;
        break;
    case RP_TYPE_OPAQUE_PTR:
        if (rec->count != 1u) return -1;
        t->v.kind = NVMTL_AFB_TYPE_POINTER;
        t->v.pointer_bits = 64u;
        if (rp_u32(rec->ops[0], &t->v.addrspace)) return -1;
        t->v.elem_type = UINT32_MAX;
        break;
    case RP_TYPE_ARRAY:
        if (rec->count != 2u) return -1;
        t->v.kind = NVMTL_AFB_TYPE_ARRAY;
        if (rp_u32(rec->ops[1], &t->v.elem_type)) return -1;
        break;
    case RP_TYPE_VECTOR:
        if (rec->count != 2u || rec->ops[0] == 0u) return -1;
        t->v.kind = NVMTL_AFB_TYPE_VECTOR;
        if (rp_u32(rec->ops[0], &t->v.elem_count) ||
            rp_u32(rec->ops[1], &t->v.elem_type))
            return -1;
        break;
    case RP_TYPE_STRUCT_ANON:
    case RP_TYPE_STRUCT_NAMED:
        if (rec->count < 1u) return -1;
        t->v.kind = NVMTL_AFB_TYPE_STRUCT;
        break;
    case RP_TYPE_FUNCTION: {
        if (rec->count < 2u) return -1;
        t->v.kind = NVMTL_AFB_TYPE_FUNCTION;
        uint32_t pcount = rec->count - 2u;
        if (pcount > RP_MAX_PARAMS) return -1;
        if (rp_u32(rec->ops[0], &t->v.is_vararg) ||
            rp_u32(rec->ops[1], &t->v.ret_type))
            return -1;
        t->v.param_count = pcount;
        t->stored_params = pcount;
        for (uint32_t i = 0; i < pcount; i++)
            if (rp_u32(rec->ops[2u + i], &t->param_types[i])) return -1;
        break;
    }
    default:
        t->v.kind = NVMTL_AFB_TYPE_UNKNOWN;
        break;
    }
    re->type_count++;
    (void)RP_TYPE_FLOAT;
    return 0;
}

static int rp_const_record(rp_entry_t *re, const rp_record_t *rec,
                           int32_t *cur_type)
{
    if (rec->code == RP_CST_SETTYPE) {
        if (rec->count != 1u) return -1;
        uint32_t ty = 0;
        if (rp_u32(rec->ops[0], &ty)) return -1;
        *cur_type = (int32_t)ty;
        return 0;
    }
    if (*cur_type < 0) return -1;
    return rp_add_value(re, NVMTL_AFB_VALUE_CONSTANT, (uint32_t)*cur_type);
}

typedef struct {
    nvmtl_afb_body_t *body;
    nvmtl_afb_error_t err;
    nvmtl_afb_function_decl_t decl;
    uint32_t snapshot;
    int active;
    int initialized;
    int rejected;
    int outcome_counted;
} rp_fn_t;

typedef enum {
    RP_ROLE_OTHER = 0,
    RP_ROLE_MODULE,
    RP_ROLE_TYPE,
    RP_ROLE_CONST_MODULE,
    RP_ROLE_CONST_FUNCTION,
    RP_ROLE_FUNCTION
} rp_role_t;

static void rp_status_count(rp_counters_t *ctr, int status)
{
    int idx = (status < 0) ? -status : 0;
    if (idx >= 0 && idx < (int)RP_MAX_STATUS_KEYS) ctr->rejected_by_status[idx]++;
}

static int rp_fn_begin(rp_entry_t *re, rp_fn_t *fn, rp_counters_t *ctr)
{
    memset(fn, 0, sizeof *fn);
    fn->active = 1;
    if (!re->map_initialized) {
        nvmtl_afb_error_t e;
        int rc = nvmtl_afb_mapping_init(&re->map, &re->env, &e);
        if (rc != NVMTL_AFB_OK) { ctr->mapping_errors++; return -1; }
        re->map_initialized = 1;
    }
    uint32_t idx = 0;
    nvmtl_afb_error_t e;
    int rc = nvmtl_afb_mapping_next_defined(&re->map, &fn->decl, &idx, &e);
    if (rc == NVMTL_AFB_DONE) { ctr->mapping_errors++; return -1; }
    if (rc != NVMTL_AFB_OK) { ctr->mapping_errors++; return -1; }
    rc = nvmtl_afb_mapping_note_body(&re->map, &e);
    if (rc != NVMTL_AFB_OK) { ctr->mapping_errors++; return -1; }
    ctr->bodies_total++;
    fn->snapshot = re->value_count;
    if (fn->decl.type_id >= re->type_count ||
        re->types[fn->decl.type_id].v.kind != NVMTL_AFB_TYPE_FUNCTION)
        return -1;
    const rp_type_t *ft = &re->types[fn->decl.type_id];
    if (ft->v.param_count > RP_MAX_PARAMS ||
        ft->stored_params != ft->v.param_count)
        return -1;
    for (uint32_t i = 0; i < ft->v.param_count; i++)
        if (rp_add_value(re, NVMTL_AFB_VALUE_ARGUMENT, ft->param_types[i]) != 0)
            return -1;
    rc = nvmtl_afb_body_begin(&fn->body, &re->env, &fn->decl, &fn->err);
    if (rc != NVMTL_AFB_OK) {
        ctr->body_begin_errors++;
        ctr->bodies_rejected++;
        ctr->records_rejected_total++;
        rp_status_count(ctr, rc);
        fn->rejected = 1;
        fn->outcome_counted = 1;
        return 0;
    }
    fn->initialized = 1;
    return 0;
}

static void rp_fn_record(rp_entry_t *re, rp_fn_t *fn, const rp_record_t *rec,
                         rp_counters_t *ctr)
{
    if (!fn->initialized || fn->rejected) return;
    nvmtl_afb_record_t r;
    r.code = rec->code;
    r.op_count = rec->count;
    r.ops = rec->ops;
    r.payload_kind = rec->payload_kind;
    r.payload_len = rec->payload_len;
    const uint32_t before = re->value_count;
    const int rc = nvmtl_afb_body_record(fn->body, &r, &fn->err);
    if (rc == NVMTL_AFB_OK) {
        ctr->records_accepted_total++;
        if (rec->code < RP_MAX_COUNT_KEYS)
            ctr->accepted_by_code[rec->code]++;
        if (rec->code == NVMTL_AFB_CODE_BINOP ||
            rec->code == NVMTL_AFB_CODE_CAST) {
            if (re->value_count != before ||
                rp_add_value(re, NVMTL_AFB_VALUE_INSTRUCTION, UINT32_MAX) != 0) {
                fn->rejected = 1;
                fn->err.status = NVMTL_AFB_ERR_LIMIT;
                ctr->records_rejected_total++;
                if (rec->code < RP_MAX_COUNT_KEYS)
                    ctr->rejected_by_code[rec->code]++;
                rp_status_count(ctr, NVMTL_AFB_ERR_LIMIT);
            }
        }
    } else {
        fn->rejected = 1;
        ctr->records_rejected_total++;
        if (rec->code < RP_MAX_COUNT_KEYS)
            ctr->rejected_by_code[rec->code]++;
        else
            ctr->rejected_by_code[RP_MAX_COUNT_KEYS - 1u]++;
        rp_status_count(ctr, rc);
    }
}

static void rp_fn_end(rp_entry_t *re, rp_fn_t *fn, rp_counters_t *ctr)
{
    if (!fn->active) return;
    if (fn->initialized && !fn->rejected) {
        const int rc = nvmtl_afb_body_end(fn->body, &fn->err);
        if (rc == NVMTL_AFB_OK) {
            ctr->bodies_accepted++;
            fn->outcome_counted = 1;
        } else {
            fn->rejected = 1;
            ctr->records_rejected_total++;
            ctr->rejected_by_code[RP_MAX_COUNT_KEYS - 1u]++;
            rp_status_count(ctr, rc);
        }
    }
    if (fn->rejected && !fn->outcome_counted) {
        ctr->bodies_rejected++;
        fn->outcome_counted = 1;
    }
    nvmtl_afb_body_free(fn->body);
    fn->body = NULL;
    fn->active = 0;
    re->value_count = fn->snapshot;
}

static int rp_walk(rp_entry_t *re, nv_state_t *s, nv_reader_t *r, nv_ctx_t *ctx,
                   int is_top, rp_role_t role, rp_counters_t *ctr)
{
    rp_fn_t fn;
    int32_t const_type = -1;
    int fn_started = 0;
    memset(&fn, 0, sizeof fn);
    if (role == RP_ROLE_FUNCTION) {
        if (rp_fn_begin(re, &fn, ctr) != 0) {
            re->extract_failed = 1;
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        }
        fn_started = 1;
    }
    int rc = NVMTL_AIR_DECODE_OK;
    for (;;) {
        const size_t end = ctx->block_end_bit;
        if (is_top) {
            if (r->bit == end) goto done;
            if (r->bit > end) { rc = NVMTL_AIR_DECODE_ERR_TRUNCATED; goto fail; }
        } else {
            if (r->bit == end) { rc = NVMTL_AIR_DECODE_ERR_MALFORMED; goto fail; }
            if (r->bit > end) { rc = NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH; goto fail; }
        }
        if (end - r->bit < ctx->abbrev_width) {
            rc = NVMTL_AIR_DECODE_ERR_TRUNCATED; goto fail;
        }
        uint64_t id64 = 0;
        rc = nv_rd_bits(r, ctx->abbrev_width, &id64);
        if (rc) goto fail;
        const uint32_t id = (uint32_t)id64;
        if (id == NV_ABBREV_END_BLOCK) {
            rc = nv_rd_align32(r);
            if (rc) goto fail;
            if (is_top) {
                if (r->bit != end) { rc = NVMTL_AIR_DECODE_ERR_TRAILING_DATA; goto fail; }
            } else if (r->bit != end) {
                rc = NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH; goto fail;
            }
            goto done;
        }
        if (id == NV_ABBREV_ENTER_SUBBLOCK) {
            if (s->depth >= NVMTL_AIR_DECODE_MAX_DEPTH) {
                rc = NVMTL_AIR_DECODE_ERR_BLOCK_DEPTH; goto fail;
            }
            nv_block_hdr_t hdr;
            rc = nv_read_block_header(s, r, end, &hdr);
            if (rc) goto fail;
            nv_ctx_t *child = &s->stack[s->depth++];
            memset(child, 0, sizeof *child);
            child->block_id = hdr.block_id;
            child->abbrev_width = hdr.abbrev_width;
            child->block_end_bit = hdr.end_bit;
            child->blockinfo_target = UINT32_MAX;
            s->info->blocks_total++;
            rp_role_t crole = RP_ROLE_OTHER;
            if (hdr.block_id == NV_BLOCK_MODULE &&
                ctx->block_id == NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID)
                crole = RP_ROLE_MODULE;
            else if (hdr.block_id == NV_BLOCK_TYPE && ctx->block_id == NV_BLOCK_MODULE)
                crole = RP_ROLE_TYPE;
            else if (hdr.block_id == NV_BLOCK_CONSTANTS && ctx->block_id == NV_BLOCK_MODULE)
                crole = RP_ROLE_CONST_MODULE;
            else if (hdr.block_id == NV_BLOCK_FUNCTION && ctx->block_id == NV_BLOCK_MODULE)
                crole = RP_ROLE_FUNCTION;
            else if (hdr.block_id == NV_BLOCK_CONSTANTS && ctx->block_id == NV_BLOCK_FUNCTION)
                crole = RP_ROLE_CONST_FUNCTION;
            if (hdr.block_id != NVMTL_AIR_DECODE_BLOCKINFO_BLOCK_ID &&
                crole == RP_ROLE_OTHER) {
                /* Non-target container block: block length is authoritative;
                 * skip its records without decoding (large PARAMATTR/VST
                 * records exceed the shared reader's small decode limit). */
                r->bit = hdr.end_bit;
                s->depth--;
                continue;
            }
            rc = rp_walk(re, s, r, child, 0, crole, ctr);
            s->depth--;
            if (rc) goto fail;
            continue;
        }
        if (id == NV_ABBREV_DEFINE_ABBREV) {
            rc = nv_add_abbrev(s, ctx, r);
            if (rc) goto fail;
            continue;
        }
        rp_record_t rec;
        if (id == NV_ABBREV_UNABBREV_RECORD) {
            rc = rp_decode_unabbrev(s, ctx, r, &rec);
            if (rc) goto fail;
        } else {
            const nv_abbrev_t *ab = nv_find_abbrev(s, ctx, id);
            if (!ab) { rc = NVMTL_AIR_DECODE_ERR_UNSUPPORTED_ABBREV; goto fail; }
            rc = rp_decode_abbrev(ab, r, &rec);
            if (rc) goto fail;
        }
        if (r->bit > ctx->block_end_bit) {
            rc = NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH; goto fail;
        }
        if (ctx->block_id == NVMTL_AIR_DECODE_BLOCKINFO_BLOCK_ID) {
            if (rec.code == NVMTL_AIR_DECODE_BLOCKINFO_SETBID) {
                if (rec.count != 1u || rec.payload_kind != NV_PAYLOAD_NONE ||
                    rec.ops[0] > UINT32_MAX) {
                    rc = NVMTL_AIR_DECODE_ERR_MALFORMED; goto fail;
                }
                ctx->blockinfo_target = (uint32_t)rec.ops[0];
            } else if (rec.code == NVMTL_AIR_DECODE_BLOCKINFO_BLOCKNAME ||
                       rec.code == NVMTL_AIR_DECODE_BLOCKINFO_SETRECORDNAME) {
                /* structural names ignored */
            } else {
                rc = NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD; goto fail;
            }
            continue;
        }
        if (role == RP_ROLE_MODULE) {
            if (rp_module_record(re, &rec) != 0) { rc = NVMTL_AIR_DECODE_ERR_MALFORMED; goto fail; }
        } else if (role == RP_ROLE_TYPE) {
            if (rp_type_record(re, &rec) != 0) { rc = NVMTL_AIR_DECODE_ERR_MALFORMED; goto fail; }
        } else if (role == RP_ROLE_CONST_MODULE || role == RP_ROLE_CONST_FUNCTION) {
            if (rp_const_record(re, &rec, &const_type) != 0) {
                rc = NVMTL_AIR_DECODE_ERR_MALFORMED; goto fail;
            }
        } else if (role == RP_ROLE_FUNCTION) {
            rp_fn_record(re, &fn, &rec, ctr);
        }
    }
done:
    if (fn_started) rp_fn_end(re, &fn, ctr);
    return NVMTL_AIR_DECODE_OK;
fail:
    if (rc == NVMTL_AIR_DECODE_OK) rc = NVMTL_AIR_DECODE_ERR_MALFORMED;
    if (fn_started) {
        nvmtl_afb_body_free(fn.body);
        fn.body = NULL;
        re->value_count = fn.snapshot;
    }
    re->extract_failed = 1;
    return rc;
}

static int rp_replay_entry(rp_entry_t *re, const uint8_t *raw, size_t raw_size,
                           rp_counters_t *ctr)
{
    rp_entry_bind(re);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t derr;
    memset(&info, 0, sizeof info);
    memset(&derr, 0, sizeof derr);
    nv_state_t *s = (nv_state_t *)calloc(1u, sizeof *s);
    nv_sem_state_t *dummy = (nv_sem_state_t *)calloc(1u, sizeof *dummy);
    if (!s || !dummy) { free(s); free(dummy); return -1; }
    s->info = &info;
    s->err = &derr;
    s->air = raw;
    s->air_size = raw_size;
    s->sem = dummy; /* truthy only: decoder record helpers skip scan checks */
    int rc = nv_parse_container(s, raw, raw_size);
    if (rc == NVMTL_AIR_DECODE_OK) {
        nv_reader_t r = { raw, raw_size, info.stream_offset * 8u };
        nv_ctx_t *top = &s->stack[0];
        memset(top, 0, sizeof *top);
        top->block_id = NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID;
        top->abbrev_width = 2u;
        top->block_end_bit = raw_size * 8u;
        top->blockinfo_target = UINT32_MAX;
        s->depth = 1u;
        rc = rp_walk(re, s, &r, top, 1, RP_ROLE_OTHER, ctr);
    } else {
        re->extract_failed = 1;
    }
    free(dummy);
    free(s);
    if (rc != NVMTL_AIR_DECODE_OK) return -1;
    /* Validate function declaration mapping and type table NUM_ENTRY. */
    if (!re->map_initialized) {
        nvmtl_afb_error_t e;
        if (nvmtl_afb_mapping_init(&re->map, &re->env, &e) != NVMTL_AFB_OK) {
            ctr->mapping_errors++;
            return -1;
        }
        re->map_initialized = 1;
    }
    {
        nvmtl_afb_error_t e;
        if (nvmtl_afb_mapping_finish(&re->map, &e) != NVMTL_AFB_OK) {
            ctr->mapping_errors++;
            re->extract_failed = 1;
        }
    }
    if (re->has_num_entry && re->type_count != re->num_entry) {
        ctr->entries_type_mismatch++;
        re->extract_failed = 1;
    }
    return re->extract_failed ? -1 : 0;
}

static void rp_entry_free(rp_entry_t *re)
{
    if (!re) return;
    free(re->values);
    free(re);
}

static void rp_print_json(const rp_counters_t *ctr)
{
    printf("{\n");
    printf("  \"entries_listed\": %llu,\n", (unsigned long long)ctr->entries_listed);
    printf("  \"entries_ok\": %llu,\n", (unsigned long long)ctr->entries_ok);
    printf("  \"entries_extract_error\": %llu,\n", (unsigned long long)ctr->entries_extract_error);
    printf("  \"entries_type_mismatch\": %llu,\n", (unsigned long long)ctr->entries_type_mismatch);
    printf("  \"mapping_errors\": %llu,\n", (unsigned long long)ctr->mapping_errors);
    printf("  \"bodies_total\": %llu,\n", (unsigned long long)ctr->bodies_total);
    printf("  \"bodies_accepted\": %llu,\n", (unsigned long long)ctr->bodies_accepted);
    printf("  \"bodies_rejected\": %llu,\n", (unsigned long long)ctr->bodies_rejected);
    printf("  \"body_begin_errors\": %llu,\n", (unsigned long long)ctr->body_begin_errors);
    printf("  \"records_accepted_total\": %llu,\n", (unsigned long long)ctr->records_accepted_total);
    printf("  \"records_rejected_total\": %llu,\n", (unsigned long long)ctr->records_rejected_total);
    printf("  \"accepted_records_by_code\": {");
    int first = 1;
    for (uint32_t i = 0; i < RP_MAX_COUNT_KEYS; i++) {
        if (!ctr->accepted_by_code[i]) continue;
        printf("%s\"%u\": %llu", first ? "" : ", ", i,
               (unsigned long long)ctr->accepted_by_code[i]);
        first = 0;
    }
    printf("},\n  \"rejected_records_by_code\": {");
    first = 1;
    for (uint32_t i = 0; i < RP_MAX_COUNT_KEYS; i++) {
        if (!ctr->rejected_by_code[i]) continue;
        const int key = (i == RP_MAX_COUNT_KEYS - 1u) ? -1 : (int)i;
        printf("%s\"%d\": %llu", first ? "" : ", ", key,
               (unsigned long long)ctr->rejected_by_code[i]);
        first = 0;
    }
    printf("},\n  \"rejected_by_status\": {");
    first = 1;
    for (uint32_t i = 0; i < RP_MAX_STATUS_KEYS; i++) {
        if (!ctr->rejected_by_status[i]) continue;
        printf("%s\"-%u\": %llu", first ? "" : ", ", i,
               (unsigned long long)ctr->rejected_by_status[i]);
        first = 0;
    }
    printf("}\n}\n");
}

int main(int argc, char **argv)
{
    if (argc != 3 || strcmp(argv[1], "--list") != 0) {
        fprintf(stderr, "usage: %s --list <tsv-path-offset>\n", argv[0]);
        return 2;
    }
    FILE *lf = fopen(argv[2], "r");
    if (!lf) { fprintf(stderr, "open list failed: %s\n", strerror(errno)); return 2; }
    rp_counters_t *ctr = (rp_counters_t *)calloc(1u, sizeof *ctr);
    if (!ctr) { fclose(lf); return 2; }
    char line[8192];
    int exit_rc = 0;
    while (fgets(line, sizeof line, lf)) {
        size_t len = strlen(line);
        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = 0;
        if (len == 0 || line[0] == '#') continue;
        char *tab = strchr(line, '\t');
        if (!tab) { exit_rc = 2; break; }
        *tab = 0;
        const char *path = line;
        char *endp = NULL;
        errno = 0;
        unsigned long long off = strtoull(tab + 1, &endp, 10);
        if (errno != 0 || !endp || *endp != 0) { exit_rc = 2; break; }
        ctr->entries_listed++;
        int fd = open(path, O_RDONLY);
        if (fd < 0) { ctr->entries_extract_error++; continue; }
        uint8_t wh[20];
        if (pread(fd, wh, sizeof wh, (off_t)off) != (ssize_t)sizeof wh) {
            close(fd); ctr->entries_extract_error++; continue;
        }
        uint32_t magic = (uint32_t)wh[0] | ((uint32_t)wh[1] << 8) |
                         ((uint32_t)wh[2] << 16) | ((uint32_t)wh[3] << 24);
        uint32_t ver = (uint32_t)wh[4] | ((uint32_t)wh[5] << 8) |
                       ((uint32_t)wh[6] << 16) | ((uint32_t)wh[7] << 24);
        uint32_t woff = (uint32_t)wh[8] | ((uint32_t)wh[9] << 8) |
                        ((uint32_t)wh[10] << 16) | ((uint32_t)wh[11] << 24);
        uint32_t wsize = (uint32_t)wh[12] | ((uint32_t)wh[13] << 8) |
                         ((uint32_t)wh[14] << 16) | ((uint32_t)wh[15] << 24);
        if (magic != NVMTL_AIR_DECODE_WRAPPER_MAGIC || ver != 0u ||
            woff < 20u || wsize < 4u || wsize > RP_MAX_ENTRY_BYTES) {
            close(fd); ctr->entries_extract_error++; continue;
        }
        uint8_t *raw = (uint8_t *)malloc(wsize);
        if (!raw) { close(fd); ctr->entries_extract_error++; continue; }
        ssize_t got = pread(fd, raw, wsize, (off_t)(off + woff));
        close(fd);
        if (got != (ssize_t)wsize ||
            (uint32_t)raw[0] != 0x42u || (uint32_t)raw[1] != 0x43u ||
            (uint32_t)raw[2] != 0xc0u || (uint32_t)raw[3] != 0xdeu) {
            free(raw); ctr->entries_extract_error++; continue;
        }
        rp_entry_t *re = (rp_entry_t *)calloc(1u, sizeof *re);
        if (!re) { free(raw); exit_rc = 2; break; }
        int rc = rp_replay_entry(re, raw, wsize, ctr);
        if (rc == 0) ctr->entries_ok++;
        else ctr->entries_extract_error++;
        rp_entry_free(re);
        free(raw);
    }
    fclose(lf);
    if (exit_rc == 0) rp_print_json(ctr);
    free(ctr);
    return exit_rc;
}
