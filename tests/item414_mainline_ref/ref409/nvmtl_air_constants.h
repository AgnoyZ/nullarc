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
 *   - 3  UNDEF     : [] LLVM undef, preserved strictly as kind UNDEF with
 *                    executable = 0. It is never a zeroinitializer and must
 *                    not be consumed as zero or as a concrete/executable
 *                    constant; bits/signed_value stay inert zero sentinels;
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
 *                    aggregate element/field type; aggregates referencing a
 *                    non-executable local value (UNDEF/POISON/CAST) or a
 *                    prior value resolved only by type are marked
 *                    executable = 0 rather than treated as concrete;
 *   - 11 CE_CAST   : [opcode, opty, opval] restricted to the provable subset
 *                    observed in the real corpus: opcode 11 (CAST_BITCAST,
 *                    requiring equal pointer address spaces) or 12
 *                    (CAST_ADDRSPACECAST) between two pointer types. The
 *                    result uses the SETTYPE result type, opty is the operand
 *                    type, and opval is a value reference compatible with
 *                    opty. A prior value (opval < value_base) is resolved
 *                    through the read-only resolver; a prior in-block
 *                    constant (opval < current value id) is checked
 *                    immediately; a strictly forward in-block reference
 *                    (current value id < opval < value_base +
 *                    NVMTL_AIR_CONSTANTS_MAX_CONSTANTS) is recorded in the
 *                    bounded pending table (NVMTL_AIR_CONSTANTS_MAX_PENDING)
 *                    and validated only by nvmtl_air_constants_finalize()
 *                    after the whole block has been decoded. Self references
 *                    and the pending-table overflow fail immediately. The
 *                    result is preserved as kind CAST with executable = 0,
 *                    cast_opcode/source_type_id/source_value_id; it is an
 *                    unevaluated pointer cast, never materialized as zero or
 *                    integer bits;
 *   - 12 CE_GEP and 20 CE_INBOUNDS_GEP : [source element type, base pointer
 *                    type, base value id, (index type, index value id)...]
 *                    restricted to the provable subset observed in the real
 *                    corpus (item362): legacy pointer types with the pointee
 *                    equal to the source element type, a prior non-constant
 *                    base pointer value (module global/function value or a
 *                    prior executable/non-UNDEF/POISON in-block pointer),
 *                    concrete prior non-negative integer index constants
 *                    (i32/i64), and a result pointer type (SETTYPE) whose
 *                    addrspace matches the base pointer and whose pointee is
 *                    the indexed element type. The first index must be zero;
 *                    the remaining indices are bounds-checked against
 *                    array/vector lengths and struct field counts using a
 *                    bounded, overflow-free layout model (packed/unpacked
 *                    structs, arrays, vectors, integer/half/float scalars;
 *                    pointer fields are not modeled and are rejected). The
 *                    final byte offset must be aligned to the pointee type.
 *                    Preserved as kind GEP with executable = 0 plus
 *                    gep_source_type_id/gep_base_type_id/gep_base_value_id/
 *                    gep_pointee_type_id/gep_offset/gep_offset_align/
 *                    gep_index_count and the index type/value id arrays; it
 *                    is an unevaluated pointer GEP, never materialized as
 *                    zero, integer bits or an executable constant. Negative
 *                    indices, nonzero first indices, out-of-bounds or
 *                    misaligned accesses, wrong/unknown types or forms,
 *                    address-space mismatches, forward/self references,
 *                    recursive layout cycles, layout/offset arithmetic
 *                    overflow, index-count excess and opaque pointers fail
 *                    closed with structured diagnostics;
 *   - 22 DATA      : [raw element bit patterns...] for array/vector types with
 *                    scalar integer/float/half elements, preserved bitwise and
 *                    width-checked per element;
 *   - 26 POISON    : [] LLVM poison, preserved strictly as kind POISON with
 *                    executable = 0, same non-zero/non-executable contract as
 *                    UNDEF (verified by the real corpus: 877/877 records have
 *                    zero operands).
 *
 * Explicitly rejected semantics (fail-closed, never silently skipped):
 *   - code 5 WIDE_INTEGER, 8/9 STRING/CSTRING and the constant expression
 *     codes 10 CE_BINOP, 13 CE_SELECT, 14 CE_EXTRACTELT,
 *     15 CE_INSERTELT, 16 CE_SHUFFLEVEC, 17 CE_CMP, 18 INLINEASM_OLD,
 *     19 CE_SHUFVEC_EX, 21 BLOCKADDRESS, 23 INLINEASM,
 *     24 CE_GEP_WITH_INRANGE_INDEX and 25 CE_UNOP return
 *     NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC (12/20 are accepted only in
 *     the restricted GEP subset above);
 *   - any other unknown record code returns
 *     NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD (the verified LLVM 12 constants
 *     enum ends at 26; newer 27..36 codes are not implemented);
 *   - blob payloads, wrong arity, values wider than their declared type width,
 *     SETTYPE out of range or to a non-value type, constants before SETTYPE,
 *     aggregate references that are forward/self/out-of-range or type
 *     mismatched, aggregate element counts that do not match the set type,
 *     DATA elements wider than the element type, UNDEF/POISON with operands
 *     or non-NONE payloads, and CE_CAST with an unknown cast opcode, a
 *     non-pointer operand/result type, a bitcast address-space mismatch, or a
 *     forward/self/out-of-range/type-mismatched/undefined operand all fail
 *     closed with structured diagnostics (block id 11 and exact record code).
 *
 * Forward CE_CAST final validation (nvmtl_air_constants_finalize):
 *   - each pending cast must reference a decoded constant in this block whose
 *     type is compatible with opty and whose kind is not UNDEF/POISON;
 *   - a missing/truncated target, an out-of-range target, a self reference, a
 *     cycle of any length in the in-block cast dependency chain, a type
 *     mismatch, an illegal address space or a non-pointer/unknown conversion
 *     rejects the whole block (no partial block is ever published as
 *     finalized);
 *   - multi-hop forward chains are accepted only when the chain terminates at
 *     a concrete/prior value; cycle detection is iterative and bounded by the
 *     decoded constant count (no recursion);
 *   - UNDEF/POISON/CAST values stay executable = 0, and aggregates that
 *     reference a non-executable value (including a forward-resolved CAST)
 *     stay executable = 0.
 *
 * Budgets are measured from the PR #290 187-entry sample (723 block-11
 * instances: 187 module-level and 536 function-level; observed maxima in
 * parentheses):
 *   NVMTL_AIR_CONSTANTS_MAX_RECORDS   400 (381 records, function-level)
 *   NVMTL_AIR_CONSTANTS_MAX_CONSTANTS 384 (374 constants, function-level)
 *   NVMTL_AIR_CONSTANTS_MAX_SETTYPES  32  (28 SETTYPE records)
 *   NVMTL_AIR_CONSTANTS_MAX_ELEMENTS  48  (40 aggregate elements, 4 DATA)
 *   NVMTL_AIR_CONSTANTS_MAX_PENDING   64  (1 forward CE_CAST, module-level)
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
#define NVMTL_AIR_CONSTANTS_MAX_PENDING    64u
#define NVMTL_AIR_CONSTANTS_MAX_GEP_INDICES 16u
#define NVMTL_AIR_CONSTANTS_MAX_GEP_DEPTH   32u
#define NVMTL_AIR_CONSTANTS_MAX_GEP_BYTES   (1ULL << 32)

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
#define NVMTL_AIR_CONSTANTS_KIND_UNDEF     6u
#define NVMTL_AIR_CONSTANTS_KIND_POISON    7u
#define NVMTL_AIR_CONSTANTS_KIND_CAST      8u
#define NVMTL_AIR_CONSTANTS_KIND_GEP       9u

/* Strict non-executable kinds: never zero, never materializable constants. */
#define NVMTL_AIR_CONSTANTS_KIND_IS_NON_EXECUTABLE(kind) \
    ((kind) == NVMTL_AIR_CONSTANTS_KIND_UNDEF || \
     (kind) == NVMTL_AIR_CONSTANTS_KIND_POISON || \
     (kind) == NVMTL_AIR_CONSTANTS_KIND_CAST || \
     (kind) == NVMTL_AIR_CONSTANTS_KIND_GEP)

typedef struct {
    uint32_t kind;          /* NVMTL_AIR_CONSTANTS_KIND_* */
    uint32_t type_id;       /* SETTYPE type id reused from the existing table */
    uint32_t bit_width;     /* scalar width or aggregate/data total bits (0 if unknown) */
    uint32_t value_id;      /* absolute value id = view.value_base + index */
    uint32_t record_code;   /* originating constants record code
                               (2,3,4,6,7,11,22,26) */
    uint32_t elem_type_id;  /* DATA/AGGREGATE scalar element type id or NO_INDEX */
    uint32_t elem_count;    /* DATA/AGGREGATE element/field count */
    uint32_t cast_opcode;   /* CE_CAST opcode: 11 CAST_BITCAST or
                               12 CAST_ADDRSPACECAST; 0 otherwise */
    uint32_t source_type_id;/* CE_CAST operand type (opty) or NO_INDEX */
    uint32_t source_value_id;/* CE_CAST operand absolute value id or NO_INDEX */
    uint32_t executable;    /* 1 only for concrete materializable constants
                               (INTEGER/FLOAT/ZERO/DATA and AGGREGATE of
                               executable local elements); 0 for UNDEF, POISON,
                               CAST and aggregates referencing non-executable
                               local values or prior values resolved only by
                               type. Must be 0 for UNDEF/POISON/CAST. */
    uint64_t bits;          /* scalar bit pattern; 0 for ZERO/aggregate/data;
                               inert zero sentinel (never a value) for
                               UNDEF/POISON/CAST/GEP */
    int64_t  signed_value;  /* INTEGER decoded signed value; 0 otherwise */
    uint32_t gep_source_type_id;  /* 12/20 GEP source element type id or
                                     NO_INDEX */
    uint32_t gep_base_type_id;    /* 12/20 GEP base pointer type id or
                                     NO_INDEX */
    uint32_t gep_base_value_id;   /* 12/20 GEP base absolute value id or
                                     NO_INDEX */
    uint32_t gep_pointee_type_id; /* computed final element type id or
                                     NO_INDEX */
    uint32_t gep_offset_align;    /* alignment of the final element type */
    uint32_t gep_index_count;     /* number of validated (type, value) index
                                     pairs (<= MAX_GEP_INDICES) */
    uint32_t gep_index_type_ids[NVMTL_AIR_CONSTANTS_MAX_GEP_INDICES];
    uint32_t gep_index_value_ids[NVMTL_AIR_CONSTANTS_MAX_GEP_INDICES];
    uint64_t gep_offset;          /* bounded overflow-free byte offset from
                                     the base pointer (0 for non-GEP) */
    uint64_t elements[NVMTL_AIR_CONSTANTS_MAX_ELEMENTS];
                            /* AGGREGATE: absolute value ids;
                               DATA: raw per-element bit patterns */
} nvmtl_air_constants_value_t;

/* One bounded pending forward CE_CAST validation entry. */
typedef struct {
    uint32_t constant_index;  /* index in state->values[] of the CAST value */
    uint32_t cast_opcode;     /* 11 CAST_BITCAST or 12 CAST_ADDRSPACECAST */
    uint32_t source_type_id;  /* opcode operand type id (opty) */
    uint32_t source_value_id; /* forward absolute value id (in-block) */
    size_t   bit_offset;      /* originating record bit offset for diagnostics */
} nvmtl_air_constants_pending_t;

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

/*
 * Optional read-only resolution of a concrete prior constant below
 * view.value_base for GEP index operands. Returns 0 and fills type id, kind
 * (NVMTL_AIR_CONSTANTS_KIND_*), exact bits and signed value on success;
 * non-zero is rejected. Only ZERO and INTEGER kinds are concrete index
 * values; UNDEF/POISON/CAST/aggregate/data or unknown prior constants fail
 * closed. A NULL callback keeps all prior-constant GEP indices rejected.
 */
typedef int (*nvmtl_air_constants_resolve_prior_value_fn)(
    void *ctx, uint32_t value_id, uint32_t *type_id_out, uint32_t *kind_out,
    uint64_t *bits_out, int64_t *signed_value_out);

typedef struct {
    const nvmtl_air_sem_type_t *types; /* borrowed read-only existing type table */
    uint32_t type_count;
    uint32_t value_base;               /* absolute id of the first constant here */
    nvmtl_air_constants_resolve_fn resolve_prior; /* optional read-only resolver */
    void *resolve_ctx;                 /* opaque resolver context */
    /* Optional prior concrete-constant resolver for GEP index values; uses
     * resolve_ctx. Appended after the item347 fields for source compatibility
     * (existing callers leave it NULL via initialization). */
    nvmtl_air_constants_resolve_prior_value_fn resolve_prior_value;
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
    /* Bounded pending table for forward CE_CAST references (resolved only at
     * finalize; never published partially). */
    uint32_t pending_count;
    nvmtl_air_constants_pending_t pending[NVMTL_AIR_CONSTANTS_MAX_PENDING];
    /* Fail-closed sticky state: once any record or finalize fails, the block
     * cannot be finalized or extended. 0 = fresh, 1 = finalized ok,
     * 2 = failed. */
    uint32_t record_failed;
    int32_t  record_fail_status;
    uint32_t record_fail_code;
    size_t   record_fail_bit_offset;
    uint32_t finalize_state;
    int32_t  finalize_status;
    uint32_t finalize_fail_code;
    size_t   finalize_fail_bit_offset;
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
 * reference check is enforced in nvmtl_air_constants_record(). Every pending
 * forward CE_CAST is resolved and validated here; any failure (missing /
 * truncated / out-of-range target, self reference, cycle, type mismatch,
 * illegal address space or UNDEF/POISON target) rejects the whole block and
 * is sticky: no partial block is ever reported as finalized.
 */
int nvmtl_air_constants_finalize(nvmtl_air_constants_t *state,
                                 nvmtl_air_decode_error_t *err);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_AIR_CONSTANTS_H */
