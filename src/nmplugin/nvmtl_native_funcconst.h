/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_funcconst.h - Standalone Metal Function Constants
 * (MTLFunctionConstantValues) specialization table, canonical SHA-256 ISA
 * cache-key integration, and offline dead-branch / resource-binding predicate
 * evaluator (Item 188 / P8-3).
 *
 * Pure C11, zero external library dependencies (self-contained FIPS 180-4
 * SHA-256), zero Vulkan/RADV/ObjC/IOKit headers. Plugs directly into
 * nvmtl_native_isa_cache.h via `spec_constants_sha256` and
 * `nvmtl_isa_cache_compute_key()`.
 *
 * Canonical specialization digest ("NMFC-SPEC-V1"):
 *   Domain tag "NMFC-SPEC-V1\0" (13 bytes)
 *   u32_le(entry_count)
 *   For each entry sorted strictly ascending by `index`:
 *     u16_le(index)
 *     u16_le(type)
 *     u32_le(byte_size)
 *     canonical_value_bytes[byte_size] (little-endian; BOOL normalized to 0/1;
 *                                       FLOAT32/FLOAT16 -0.0 preserves IEEE-754
 *                                       bits, NaN canonicalized to quiet NaN)
 * -> SHA-256(stream) = 32-byte digest.
 *
 * Because entries are sorted canonically by Metal constant index, identical
 * specialization sets inserted in any order always produce the exact same
 * 256-bit digest and the exact same `nvmtl_isa_cache_key_t`.
 */
#ifndef NVMTL_NATIVE_FUNCCONST_H
#define NVMTL_NATIVE_FUNCCONST_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_native_isa_cache.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Limits & Constants -------------------------------------------------- */

#define NVMTL_FUNCCONST_MAX_INDEX         65535u
#define NVMTL_FUNCCONST_MAX_ENTRIES       1024u
#define NVMTL_FUNCCONST_MAX_NAME_LEN      64u
#define NVMTL_FUNCCONST_MAX_VALUE_BYTES   16u /* 4 x 32-bit vector */
#define NVMTL_FUNCCONST_SHA256_BYTES      32u
#define NVMTL_FUNCCONST_MAX_PREDICATES    64u

/* ---- Status Codes -------------------------------------------------------- */

typedef enum {
    NVMTL_FUNCCONST_OK                =  0,
    NVMTL_FUNCCONST_ERR_ARG           = -1,
    NVMTL_FUNCCONST_ERR_OOM           = -2,
    NVMTL_FUNCCONST_ERR_LIMIT         = -3,
    NVMTL_FUNCCONST_ERR_INDEX         = -4,
    NVMTL_FUNCCONST_ERR_TYPE_MISMATCH = -5,
    NVMTL_FUNCCONST_ERR_SIZE_MISMATCH = -6,
    NVMTL_FUNCCONST_ERR_MISSING_REQ   = -7,
    NVMTL_FUNCCONST_ERR_DUPLICATE     = -8,
    NVMTL_FUNCCONST_ERR_NOT_FOUND     = -9,
    NVMTL_FUNCCONST_ERR_PREDICATE     = -10
} nvmtl_funcconst_status_t;

const char *nvmtl_funcconst_status_name(nvmtl_funcconst_status_t status);

/* ---- Metal Function Constant Types (Scalar + 2/3/4 Vectors) -------------- */

typedef enum {
    NVMTL_FC_TYPE_INVALID = 0,

    /* Scalars */
    NVMTL_FC_TYPE_BOOL,
    NVMTL_FC_TYPE_INT8,
    NVMTL_FC_TYPE_INT16,
    NVMTL_FC_TYPE_INT32,
    NVMTL_FC_TYPE_UINT8,
    NVMTL_FC_TYPE_UINT16,
    NVMTL_FC_TYPE_UINT32,
    NVMTL_FC_TYPE_FLOAT16,
    NVMTL_FC_TYPE_FLOAT32,

    /* 2-component vectors */
    NVMTL_FC_TYPE_BOOL2,
    NVMTL_FC_TYPE_INT8X2,
    NVMTL_FC_TYPE_INT16X2,
    NVMTL_FC_TYPE_INT32X2,
    NVMTL_FC_TYPE_UINT8X2,
    NVMTL_FC_TYPE_UINT16X2,
    NVMTL_FC_TYPE_UINT32X2,
    NVMTL_FC_TYPE_FLOAT16X2,
    NVMTL_FC_TYPE_FLOAT32X2,

    /* 3-component vectors (packed 3 * scalar_size bytes) */
    NVMTL_FC_TYPE_BOOL3,
    NVMTL_FC_TYPE_INT8X3,
    NVMTL_FC_TYPE_INT16X3,
    NVMTL_FC_TYPE_INT32X3,
    NVMTL_FC_TYPE_UINT8X3,
    NVMTL_FC_TYPE_UINT16X3,
    NVMTL_FC_TYPE_UINT32X3,
    NVMTL_FC_TYPE_FLOAT16X3,
    NVMTL_FC_TYPE_FLOAT32X3,

    /* 4-component vectors */
    NVMTL_FC_TYPE_BOOL4,
    NVMTL_FC_TYPE_INT8X4,
    NVMTL_FC_TYPE_INT16X4,
    NVMTL_FC_TYPE_INT32X4,
    NVMTL_FC_TYPE_UINT8X4,
    NVMTL_FC_TYPE_UINT16X4,
    NVMTL_FC_TYPE_UINT32X4,
    NVMTL_FC_TYPE_FLOAT16X4,
    NVMTL_FC_TYPE_FLOAT32X4,

    NVMTL_FC_TYPE_COUNT
} nvmtl_funcconst_type_t;

/* Exact packed byte size for `type`, or 0 if invalid. */
uint32_t nvmtl_funcconst_type_size(nvmtl_funcconst_type_t type);

/* Component count (1..4) for `type`, or 0 if invalid. */
uint32_t nvmtl_funcconst_type_components(nvmtl_funcconst_type_t type);

/* Human-readable type name. */
const char *nvmtl_funcconst_type_name(nvmtl_funcconst_type_t type);

/* ---- Shader Declaration Schema (Optional Name Binding & Required Checks) - */

typedef struct {
    uint32_t               index;    /* 0..65535 */
    nvmtl_funcconst_type_t type;
    uint32_t               required; /* 1 -> must be supplied by caller; 0 -> optional */
    char                   name[NVMTL_FUNCCONST_MAX_NAME_LEN]; /* optional, NUL-terminated */
} nvmtl_funcconst_decl_t;

/* ---- Function Constant Value Entry & Table ------------------------------- */

typedef struct {
    uint32_t               index;
    nvmtl_funcconst_type_t type;
    uint32_t               byte_size;
    uint8_t                value[NVMTL_FUNCCONST_MAX_VALUE_BYTES];
} nvmtl_funcconst_entry_t;

typedef struct nvmtl_funcconst_table nvmtl_funcconst_table_t;

/* Create / destroy a mutable specialization table.
 * If `decls` is non-NULL (`n_decls > 0`), the table enforces declared indices,
 * types, and name lookups fail-closed. If `decls` is NULL (`n_decls == 0`),
 * the table operates in untyped-schema mode (still validates types & sizes). */
nvmtl_funcconst_status_t nvmtl_funcconst_table_create(
    const nvmtl_funcconst_decl_t *decls,
    uint32_t n_decls,
    nvmtl_funcconst_table_t **out_table);

void nvmtl_funcconst_table_destroy(nvmtl_funcconst_table_t *table);

void nvmtl_funcconst_table_reset(nvmtl_funcconst_table_t *table);

/* Set (or overwrite) constant value by Metal index (0..65535).
 * Validates type, exact byte_size match, and (when schema is attached) declared
 * index & type match. BOOL components are normalized to 0/1. */
nvmtl_funcconst_status_t nvmtl_funcconst_set_by_index(
    nvmtl_funcconst_table_t *table,
    uint32_t index,
    nvmtl_funcconst_type_t type,
    const void *value,
    uint32_t byte_size);

/* Set (or overwrite) constant value by declared name (requires schema). */
nvmtl_funcconst_status_t nvmtl_funcconst_set_by_name(
    nvmtl_funcconst_table_t *table,
    const char *name,
    nvmtl_funcconst_type_t type,
    const void *value,
    uint32_t byte_size);

/* Look up an assigned entry by index. Returns NULL if not set. */
const nvmtl_funcconst_entry_t *nvmtl_funcconst_get(
    const nvmtl_funcconst_table_t *table,
    uint32_t index);

/* Number of currently assigned constants. */
uint32_t nvmtl_funcconst_count(const nvmtl_funcconst_table_t *table);

/* Validate that all required constants in `decls` (or the table's attached
 * schema when `decls == NULL`) are present with exact matching types.
 * Writes the first missing/mismatched constant index to `*out_bad_index` if non-NULL. */
nvmtl_funcconst_status_t nvmtl_funcconst_validate_required(
    const nvmtl_funcconst_table_t *table,
    const nvmtl_funcconst_decl_t *decls,
    uint32_t n_decls,
    uint32_t *out_bad_index);

/* ---- Canonical Serialization & ISA Cache Key Integration ----------------- */

/* Serialize all assigned constants in strict ascending index order into `dst`.
 * If `dst == NULL` and `dst_cap == 0`, writes required byte count into `*out_len`.
 * Order-independent: identical sets produce byte-identical output. */
nvmtl_funcconst_status_t nvmtl_funcconst_serialize_canonical(
    const nvmtl_funcconst_table_t *table,
    uint8_t *dst,
    size_t dst_cap,
    size_t *out_len);

/* Compute the deterministic 256-bit SHA-256 specialization digest over the
 * canonical serialization of `table` (validating required schema constants
 * first if a schema is attached). */
nvmtl_funcconst_status_t nvmtl_funcconst_compute_digest(
    const nvmtl_funcconst_table_t *table,
    uint8_t out_sha256[NVMTL_FUNCCONST_SHA256_BYTES]);

/* Fold the canonical specialization digest of `table` into a copy of `base_meta`
 * (`spec_constants_sha256`) and compute the resulting GFX11 ISA cache key via
 * `nvmtl_isa_cache_compute_key()`.
 * If `out_specialized_meta` is non-NULL, writes the updated metadata struct.
 * Fails closed if required constants are missing or `base_meta` is invalid. */
nvmtl_funcconst_status_t nvmtl_funcconst_compute_isa_key(
    const nvmtl_funcconst_table_t *table,
    const nvmtl_isa_entry_meta_t *base_meta,
    nvmtl_isa_entry_meta_t *out_specialized_meta,
    nvmtl_isa_cache_key_t *out_key);

/* ---- Offline Dead-Branch & Active Resource Binding Evaluator ------------- */

typedef enum {
    NVMTL_FC_PRED_BOOL_TRUE  = 1, /* scalar BOOL == true */
    NVMTL_FC_PRED_BOOL_FALSE = 2, /* scalar BOOL == false */
    NVMTL_FC_PRED_EQ_I64     = 3, /* signed/unsigned scalar == cmp_a */
    NVMTL_FC_PRED_NE_I64     = 4, /* signed/unsigned scalar != cmp_a */
    NVMTL_FC_PRED_RANGE_I64  = 5, /* cmp_a <= scalar <= cmp_b (inclusive) */
    NVMTL_FC_PRED_EQ_U64     = 6, /* unsigned scalar == (uint64_t)cmp_a */
    NVMTL_FC_PRED_RANGE_U64  = 7, /* (uint64_t)cmp_a <= scalar <= (uint64_t)cmp_b */
    NVMTL_FC_PRED_EQ_F32     = 8, /* FLOAT32 == cmp_f32_a */
    NVMTL_FC_PRED_RANGE_F32  = 9, /* cmp_f32_a <= FLOAT32 <= cmp_f32_b */
    NVMTL_FC_PRED_IS_DEFINED = 10 /* constant index is present in table */
} nvmtl_funcconst_pred_op_t;

/* A specialization guard controlling a shader branch bit and/or resource
 * binding bitmasks (buffer/texture/sampler indices 0..63). */
typedef struct {
    uint32_t                  const_index;       /* function constant index */
    nvmtl_funcconst_pred_op_t op;
    int64_t                   cmp_a;             /* integer lower/eq operand */
    int64_t                   cmp_b;             /* integer upper operand (RANGE) */
    float                     cmp_f32_a;         /* float lower/eq operand */
    float                     cmp_f32_b;         /* float upper operand (RANGE) */
    uint32_t                  default_if_unset;  /* 0 or 1 when constant is optional & absent */
    uint32_t                  branch_bit;        /* 0..63 bit to set in active_branch_mask */
    uint64_t                  buffer_bind_mask;  /* Metal buffer bindings activated when true */
    uint64_t                  texture_bind_mask; /* Metal texture bindings activated when true */
    uint64_t                  sampler_bind_mask; /* Metal sampler bindings activated when true */
} nvmtl_funcconst_predicate_t;

typedef struct {
    uint64_t active_branch_mask;
    uint64_t dead_branch_mask;
    uint64_t active_buffer_mask;
    uint64_t active_texture_mask;
    uint64_t active_sampler_mask;
    uint32_t evaluated_count;
    uint32_t active_count;
    uint32_t dead_count;
} nvmtl_funcconst_eval_result_t;

/* Evaluate `preds[0..n_preds-1]` against `table` to produce deterministic
 * active/dead branch bitmasks and active resource binding masks.
 * Fails closed on invalid op, branch_bit >= 64, or incompatible constant type
 * (e.g. FLOAT32 tested with EQ_I64, or vector tested with scalar predicate). */
nvmtl_funcconst_status_t nvmtl_funcconst_eval_predicates(
    const nvmtl_funcconst_table_t *table,
    const nvmtl_funcconst_predicate_t *preds,
    uint32_t n_preds,
    nvmtl_funcconst_eval_result_t *out_result);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_NATIVE_FUNCCONST_H */
