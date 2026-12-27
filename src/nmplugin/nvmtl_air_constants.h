/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_constants.h - independent LLVM bitcode CONSTANTS_BLOCK (block 11)
 * value decoder for the LLVM-free AIR path.
 *
 * SCOPE (independent, fail-closed, no runtime wiring)
 * ---------------------------------------------------
 * This module decodes already-extracted CONSTANTS_BLOCK records (record code,
 * flattened operands, payload kind) against the existing semantic type table
 * (nvmtl_air_sem_type_t from nvmtl_air_decode.h, read-only) and writes decoded
 * constants into a caller-owned output state. It is a separate translation
 * unit: it does not modify the shared dispatcher (nvmtl_air_decode.c/.h), the
 * type table definition, attribute blocks, other modules or the global build.
 *
 * Supported record codes (LLVM bitcode ConstantsCodes):
 *   - 1  SETTYPE   : [type id], switches the current value type;
 *   - 2  NULL      : [] zeroinitializer, preserved as kind ZERO with bits = 0
 *                    for integer/float/half/pointer/vector/array/struct types;
 *   - 4  INTEGER   : [sign-rotated 64-bit operand], preserved as the exact
 *                    width-masked two's-complement bit pattern plus signed value
 *                    for integer widths 1..64 (all of i1/i8/i16/i32/i64);
 *   - 6  FLOAT     : [raw IEEE-754 bit pattern], preserved verbatim for f16
 *                    (HALF type, 16 bits) and f32 (FLOAT type, 32 bits),
 *                    including -0.0, subnormals, infinities and NaN payloads;
 *   - 7  AGGREGATE : [absolute value ids...] for array/vector/struct types,
 *                    preserved as absolute value ids; every referenced value
 *                    must be a prior value (an earlier constant in this block
 *                    or, below value_base, a read-only prior value resolved
 *                    through the explicit resolver) whose type matches the
 *                    aggregate element/field type;
 *   - 22 DATA      : [raw element bit patterns...] for array/vector types with
 *                    scalar integer/float/half elements, preserved bitwise and
 *                    width-checked per element.
 *
 * Explicitly rejected semantics (fail-closed, never silently skipped):
 *   - code 3  UNDEF, 5 WIDE_INTEGER, 8/9 STRING/CSTRING and the constant
 *     expression codes 10..21 (BINOP/CAST/GEP/SELECT/EXTRACTELT/INSERTELT/
 *     SHUFFLEVEC/CMP/INLINEASM/SHUFVEC_EX/INBOUNDS_GEP), 23..25 (EXTRACTVAL/
 *     INSERTVAL/BLOCKADDRESS), 26 (POISON) return
 *     NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
 *   - any other unknown record code returns
 *     NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD;
 *   - blob payloads, wrong arity, values wider than their declared type width,
 *     SETTYPE out of range or to a non-value type, constants before SETTYPE,
 *     aggregate references that are forward/self/out-of-range or type
 *     mismatched, aggregate element counts that do not match the set type, and
 *     DATA elements wider than the element type all fail with structured
 *     diagnostics (block id 11 and the exact record code).
 *
 * Budgets are measured from the PR #290 187-entry sample (723 block-11
 * instances: 187 module-level and 536 function-level; observed maxima in
 * parentheses):
 *   NVMTL_AIR_CONSTANTS_MAX_RECORDS   400 (381 records, function-level)
 *   NVMTL_AIR_CONSTANTS_MAX_CONSTANTS 384 (374 constants, function-level)
 *   NVMTL_AIR_CONSTANTS_MAX_SETTYPES  32  (28 SETTYPE records)
 *   NVMTL_AIR_CONSTANTS_MAX_ELEMENTS  48  (40 aggregate elements, 4 DATA)
 * Exceeding any budget returns NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT.
 *
 * Explicit read-only dependency interfaces
 * ----------------------------------------
 * - type table: view.types/view.type_count borrow the existing
 *   nvmtl_air_sem_type_t table read-only; this module never mutates it.
 * - value numbering: view.value_base is the absolute value id of the first
 *   constant in this block (existing values already in the enclosing value
 *   list). Values below value_base that are referenced by AGGREGATE records
 *   are resolved through the optional read-only view.resolve_prior callback;
 *   without the callback such references fail closed as invalid references.
 *
 * Integration point (not wired here)
 * ----------------------------------
 * A future dispatcher increment in nv_sem_const_record() can build a
 * nvmtl_air_constants_view_t from the existing semantic state (types,
 * type_count, current value list size as value_base, and a read-only resolver
 * over sem->mod.values[]) and pass each decoded nv_record_t as a
 * nvmtl_air_constants_record_t. This module adds no runtime caller, no cache
 * or gateway change, no I/O, no environment read, no dynamic loading, no
 * subprocess and no LLVM/Vulkan/RADV dependency.
 */
#ifndef NVMTL_AIR_CONSTANTS_H
#define NVMTL_AIR_CONSTANTS_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_air_decode.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_AIR_CONSTANTS_BLOCK_ID   11u
#define NVMTL_AIR_CONSTANTS_NO_INDEX   NVMTL_AIR_SEM_NO_INDEX

#define NVMTL_AIR_CONSTANTS_MAX_RECORDS    400u
#define NVMTL_AIR_CONSTANTS_MAX_CONSTANTS  384u
#define NVMTL_AIR_CONSTANTS_MAX_SETTYPES   32u
#define NVMTL_AIR_CONSTANTS_MAX_ELEMENTS   48u

/* Payload kind mirrors the bounded bitstream reader's record payload. */
#define NVMTL_AIR_CONSTANTS_PAYLOAD_NONE   0u
#define NVMTL_AIR_CONSTANTS_PAYLOAD_ARRAY  1u
#define NVMTL_AIR_CONSTANTS_PAYLOAD_BLOB   2u

/* Decoded constant kinds (the wire record code is kept in record_code). */
#define NVMTL_AIR_CONSTANTS_KIND_NONE      0u
#define NVMTL_AIR_CONSTANTS_KIND_INTEGER   1u
#define NVMTL_AIR_CONSTANTS_KIND_FLOAT     2u
#define NVMTL_AIR_CONSTANTS_KIND_ZERO      3u
#define NVMTL_AIR_CONSTANTS_KIND_AGGREGATE 4u
#define NVMTL_AIR_CONSTANTS_KIND_DATA      5u

typedef struct {
    uint32_t kind;          /* NVMTL_AIR_CONSTANTS_KIND_* */
    uint32_t type_id;       /* SETTYPE type id reused from the existing table */
    uint32_t bit_width;     /* scalar width or aggregate/data total bits (0 if unknown) */
    uint32_t value_id;      /* absolute value id = view.value_base + index */
    uint32_t record_code;   /* originating constants record code (2,4,6,7,22) */
    uint32_t elem_type_id;  /* DATA/AGGREGATE scalar element type id or NO_INDEX */
    uint32_t elem_count;    /* DATA/AGGREGATE element/field count */
    uint64_t bits;          /* scalar bit pattern; 0 for ZERO/aggregate/data */
    int64_t  signed_value;  /* INTEGER decoded signed value; 0 otherwise */
    uint64_t elements[NVMTL_AIR_CONSTANTS_MAX_ELEMENTS];
                            /* AGGREGATE: absolute value ids;
                               DATA: raw per-element bit patterns */
} nvmtl_air_constants_value_t;

/*
 * Read-only resolution of a value id below view.value_base (module globals/
 * functions/aliases, module constants or function arguments already present in
 * the enclosing LLVM value list). Must not mutate module state. Returns 0 and
 * fills *type_id_out / *is_constant_out (1 for a constant definition, 0 for a
 * global/function/argument/other value) on success; non-zero is rejected.
 */
typedef int (*nvmtl_air_constants_resolve_fn)(void *ctx, uint32_t value_id,
                                              uint32_t *type_id_out,
                                              uint32_t *is_constant_out);

typedef struct {
    const nvmtl_air_sem_type_t *types; /* borrowed read-only existing type table */
    uint32_t type_count;
    uint32_t value_base;               /* absolute id of the first constant here */
    nvmtl_air_constants_resolve_fn resolve_prior; /* optional read-only resolver */
    void *resolve_ctx;                 /* opaque resolver context */
} nvmtl_air_constants_view_t;

typedef struct {
    uint32_t code;          /* constants record code */
    const uint64_t *operands;
    uint32_t operand_count; /* flattened operands (array payload already expanded) */
    uint32_t payload_kind;  /* NVMTL_AIR_CONSTANTS_PAYLOAD_* */
    size_t   bit_offset;    /* diagnostic origin in input bitstream; 0 if unknown */
} nvmtl_air_constants_record_t;

typedef struct {
    nvmtl_air_constants_view_t view;
    uint32_t records_seen;
    uint32_t settype_count;
    uint32_t const_count;
    uint32_t current_type_id; /* NO_INDEX until the first SETTYPE */
    nvmtl_air_constants_value_t values[NVMTL_AIR_CONSTANTS_MAX_CONSTANTS];
} nvmtl_air_constants_t;

/*
 * Initialize a caller-owned decoder state and borrow the read-only view.
 * The state is zeroed; `values` is filled by accepted constant records.
 */
int nvmtl_air_constants_init(nvmtl_air_constants_t *state,
                             const nvmtl_air_constants_view_t *view);

/*
 * Decode one CONSTANTS_BLOCK record. On failure returns a negative
 * nvmtl_air_decode_status_t value and, when err is non-NULL, fills
 * err->status / block_id (11) / record_code / abbrev_id (UINT32_MAX) /
 * bit_offset. A failed record is not added to state->values.
 */
int nvmtl_air_constants_record(nvmtl_air_constants_t *state,
                               const nvmtl_air_constants_record_t *record,
                               nvmtl_air_decode_error_t *err);

/*
 * Finalize the block. The block may be empty; every per-record budget and
 * reference check is enforced in nvmtl_air_constants_record().
 */
int nvmtl_air_constants_finalize(nvmtl_air_constants_t *state,
                                 nvmtl_air_decode_error_t *err);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_AIR_CONSTANTS_H */
