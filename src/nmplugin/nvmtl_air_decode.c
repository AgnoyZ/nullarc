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
#include "nvmtl_air_nir_abi.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static void *nv_checked_calloc(size_t count, size_t size);
/* Vendored private copy of item409 constants parser logic (renamed/static;
 * mainline independent constants module remains untouched and unwired). */
/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * decoder-private constants.h - independent LLVM bitcode CONSTANTS_BLOCK (block 11)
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
 *                    NV_DCONST_MAX_CONSTANTS) is recorded in the
 *                    bounded pending table (NV_DCONST_MAX_PENDING)
 *                    and validated only by nv_dconst_finalize()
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
 * Forward CE_CAST final validation (nv_dconst_finalize):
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
 *   NV_DCONST_MAX_RECORDS   400 (381 records, function-level)
 *   NV_DCONST_MAX_CONSTANTS 384 (374 constants, function-level)
 *   NV_DCONST_MAX_SETTYPES  32  (28 SETTYPE records)
 *   NV_DCONST_MAX_ELEMENTS  48  (40 aggregate elements, 4 DATA)
 *   NV_DCONST_MAX_PENDING   64  (1 forward CE_CAST, module-level)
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
 * nv_dconst_view_t from the existing semantic state (types,
 * type_count, current value list size as value_base, and a read-only resolver
 * over (*nv_sem_mod_value(&sem->mod, ))) and pass each decoded nv_record_t as a
 * nv_dconst_record_t. This module adds no runtime caller, no cache
 * or gateway change, no I/O, no environment read, no dynamic loading, no
 * subprocess and no LLVM/Vulkan/RADV dependency.
 */


#define NV_DCONST_BLOCK_ID   11u
#define NV_DCONST_NO_INDEX   NVMTL_AIR_SEM_NO_INDEX

#define NV_DCONST_MAX_RECORDS    400u
#define NV_DCONST_MAX_CONSTANTS  384u
/* Track G19: bounded scalable constants-block limits. Under SCALABLE_CFG the
 * module constants block admits up to the shared 2048-constant ceiling (the
 * overflow values live in cfg_storage; the inline array stays 384 entries). */
#define NV_DCONST_MAX_SCALABLE_CONSTANTS NVMTL_AIR_SEM_MAX_SCALABLE_CONSTANTS
#define NV_DCONST_MAX_SCALABLE_RECORDS   8192u
#define NV_DCONST_MAX_SCALABLE_SETTYPES  NVMTL_AIR_SEM_MAX_SCALABLE_CONSTANTS
#define NV_DCONST_MAX_SETTYPES   32u
#define NV_DCONST_MAX_ELEMENTS   48u
#define NV_DCONST_MAX_PENDING    64u
#define NV_DCONST_MAX_GEP_INDICES 16u
#define NV_DCONST_MAX_GEP_DEPTH   32u
#define NV_DCONST_MAX_GEP_BYTES   (1ULL << 32)

/* Payload kind mirrors the bounded bitstream reader's record payload. */
#define NV_DCONST_PAYLOAD_NONE   0u
#define NV_DCONST_PAYLOAD_ARRAY  1u
#define NV_DCONST_PAYLOAD_BLOB   2u

/* Decoded constant kinds (the wire record code is kept in record_code). */
#define NV_DCONST_KIND_NONE      0u
#define NV_DCONST_KIND_INTEGER   1u
#define NV_DCONST_KIND_FLOAT     2u
#define NV_DCONST_KIND_ZERO      3u
#define NV_DCONST_KIND_AGGREGATE 4u
#define NV_DCONST_KIND_DATA      5u
#define NV_DCONST_KIND_UNDEF     6u
#define NV_DCONST_KIND_POISON    7u
#define NV_DCONST_KIND_CAST      8u
#define NV_DCONST_KIND_GEP       9u

/* Strict non-executable kinds: never zero, never materializable constants. */
#define NV_DCONST_KIND_IS_NON_EXECUTABLE(kind) \
    ((kind) == NV_DCONST_KIND_UNDEF || \
     (kind) == NV_DCONST_KIND_POISON || \
     (kind) == NV_DCONST_KIND_CAST || \
     (kind) == NV_DCONST_KIND_GEP)

typedef struct {
    uint32_t kind;          /* NV_DCONST_KIND_* */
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
    uint32_t gep_index_type_ids[NV_DCONST_MAX_GEP_INDICES];
    uint32_t gep_index_value_ids[NV_DCONST_MAX_GEP_INDICES];
    uint64_t gep_offset;          /* bounded overflow-free byte offset from
                                     the base pointer (0 for non-GEP) */
    uint64_t elements[NV_DCONST_MAX_ELEMENTS];
                            /* AGGREGATE: absolute value ids;
                               DATA: raw per-element bit patterns */
} nv_dconst_value_t;

/* One bounded pending forward CE_CAST validation entry. */
typedef struct {
    uint32_t constant_index;  /* index in state->values[] of the CAST value */
    uint32_t cast_opcode;     /* 11 CAST_BITCAST or 12 CAST_ADDRSPACECAST */
    uint32_t source_type_id;  /* opcode operand type id (opty) */
    uint32_t source_value_id; /* forward absolute value id (in-block) */
    size_t   bit_offset;      /* originating record bit offset for diagnostics */
} nv_dconst_pending_t;

/*
 * Read-only resolution of a value id below view.value_base (module globals/
 * functions/aliases, module constants or function arguments already present in
 * the enclosing LLVM value list). Must not mutate module state. Returns 0 and
 * fills *type_id_out / *is_constant_out (1 for a constant definition, 0 for a
 * global/function/argument/other value) on success; non-zero is rejected.
 */
typedef int (*nv_dconst_resolve_fn)(void *ctx, uint32_t value_id,
                                              uint32_t *type_id_out,
                                              uint32_t *is_constant_out);

/*
 * Optional read-only resolution of a concrete prior constant below
 * view.value_base for GEP index operands. Returns 0 and fills type id, kind
 * (NV_DCONST_KIND_*), exact bits and signed value on success;
 * non-zero is rejected. Only ZERO and INTEGER kinds are concrete index
 * values; UNDEF/POISON/CAST/aggregate/data or unknown prior constants fail
 * closed. A NULL callback keeps all prior-constant GEP indices rejected.
 */
typedef int (*nv_dconst_resolve_prior_value_fn)(
    void *ctx, uint32_t value_id, uint32_t *type_id_out, uint32_t *kind_out,
    uint64_t *bits_out, int64_t *signed_value_out);

typedef struct {
    const nvmtl_air_sem_type_t *types; /* borrowed read-only existing type table */
    uint32_t type_count;
    uint32_t value_base;               /* absolute id of the first constant here */
    nv_dconst_resolve_fn resolve_prior; /* optional read-only resolver */
    void *resolve_ctx;                 /* opaque resolver context */
    /* Optional prior concrete-constant resolver for GEP index values; uses
     * resolve_ctx. Appended after the item347 fields for source compatibility
     * (existing callers leave it NULL via initialization). */
    nv_dconst_resolve_prior_value_fn resolve_prior_value;
} nv_dconst_view_t;

typedef struct {
    uint32_t code;          /* constants record code */
    const uint64_t *operands;
    uint32_t operand_count; /* flattened operands (array payload already expanded) */
    uint32_t payload_kind;  /* NV_DCONST_PAYLOAD_* */
    size_t   bit_offset;    /* diagnostic origin in input bitstream; 0 if unknown */
} nv_dconst_record_t;

typedef struct {
    nv_dconst_view_t view;
    uint32_t records_seen;
    uint32_t settype_count;
    uint32_t const_count;
    uint32_t current_type_id; /* NO_INDEX until the first SETTYPE */
    nv_dconst_value_t values[NV_DCONST_MAX_CONSTANTS];
    /* Bounded pending table for forward CE_CAST references (resolved only at
     * finalize; never published partially). */
    uint32_t pending_count;
    nv_dconst_pending_t pending[NV_DCONST_MAX_PENDING];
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
    /* Track G19: borrowed scalable overflow table (cfg_storage-owned). Only
     * populated for SCALABLE_CFG decodes once the inline 384-entry table is
     * full; kept private so the public module layout stays unchanged. */
    nv_dconst_value_t *overflow_values;
    uint32_t overflow_capacity;
    uint32_t scalable;
} nv_dconst_t;

static const nv_dconst_value_t *nv_dconst_value_at(const nv_dconst_t *state,
                                                   uint32_t index)
{
    if (!state) return NULL;
    if (index < NV_DCONST_MAX_CONSTANTS) return &state->values[index];
    if (!state->overflow_values ||
        index - NV_DCONST_MAX_CONSTANTS >= state->overflow_capacity)
        return NULL;
    return &state->overflow_values[index - NV_DCONST_MAX_CONSTANTS];
}

static nv_dconst_value_t *nv_dconst_value_mut(nv_dconst_t *state,
                                              uint32_t index)
{
    if (!state) return NULL;
    if (index < NV_DCONST_MAX_CONSTANTS) return &state->values[index];
    if (!state->overflow_values ||
        index - NV_DCONST_MAX_CONSTANTS >= state->overflow_capacity)
        return NULL;
    return &state->overflow_values[index - NV_DCONST_MAX_CONSTANTS];
}

/*
 * Initialize a caller-owned decoder state and borrow the read-only view.
 * The state is zeroed; `values` is filled by accepted constant records.
 */
static int nv_dconst_init(nv_dconst_t *state,
                             const nv_dconst_view_t *view);

/*
 * Decode one CONSTANTS_BLOCK record. On failure returns a negative
 * nvmtl_air_decode_status_t value and, when err is non-NULL, fills
 * err->status / block_id (11) / record_code / abbrev_id (UINT32_MAX) /
 * bit_offset. A failed record is not added to state->values.
 */
static int nv_dconst_record(nv_dconst_t *state,
                               const nv_dconst_record_t *record,
                               nvmtl_air_decode_error_t *err);

/*
 * Finalize the block. The block may be empty; every per-record budget and
 * reference check is enforced in nv_dconst_record(). Every pending
 * forward CE_CAST is resolved and validated here; any failure (missing /
 * truncated / out-of-range target, self reference, cycle, type mismatch,
 * illegal address space or UNDEF/POISON target) rejects the whole block and
 * is sticky: no partial block is ever reported as finalized.
 */
static int nv_dconst_finalize(nv_dconst_t *state,
                                 nvmtl_air_decode_error_t *err);


/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * decoder-private constants.c - independent CONSTANTS_BLOCK (block 11) record
 * decoder for the LLVM-free AIR path. Pure C, no I/O, no environment read,
 * no dynamic loading, no subprocess, no LLVM/Vulkan/RADV dependency.
 */
static int nv_const_fail(nvmtl_air_decode_error_t *err, int status,
                         uint32_t record_code, size_t bit_offset)
{
    if (err) {
        err->status = (int32_t)status;
        err->block_id = NV_DCONST_BLOCK_ID;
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
        err->block_id = NV_DCONST_BLOCK_ID;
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
        if (t->pointee_type != NV_DCONST_NO_INDEX &&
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
    if (expected->pointee_type != NV_DCONST_NO_INDEX) {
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
    if (size == 0u || size > NV_DCONST_MAX_GEP_BYTES)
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
    if (depth >= NV_DCONST_MAX_GEP_DEPTH)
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
            total > NV_DCONST_MAX_GEP_BYTES)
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
            total > NV_DCONST_MAX_GEP_BYTES)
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
                cur > NV_DCONST_MAX_GEP_BYTES)
                return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
        }
        if (!t->is_packed) {
            if (!nv_gep_align_up(cur, max_align, &cur) ||
                cur > NV_DCONST_MAX_GEP_BYTES)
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
        uint32_t anc[NV_DCONST_MAX_GEP_DEPTH];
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
            cur > NV_DCONST_MAX_GEP_BYTES)
            return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    }
    return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
}

static int nv_gep_resolve_index(const nv_dconst_view_t *view,
                               const nv_dconst_t *state, uint32_t count,
                               uint32_t idx_tid, uint64_t raw_vid,
                               int64_t *value_out)
{
    if (raw_vid > (uint64_t)UINT32_MAX)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const uint32_t idx_vid = (uint32_t)raw_vid;
    uint32_t tid = NV_DCONST_NO_INDEX;
    uint32_t kind = NV_DCONST_KIND_NONE;
    uint64_t bits = 0u;
    int64_t sval = 0;
    if (idx_vid < view->value_base) {
        if (!view->resolve_prior_value)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (view->resolve_prior_value(view->resolve_ctx, idx_vid,
                                     &tid, &kind, &bits, &sval) != 0)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (tid != idx_tid)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    } else {
        const uint32_t idx = idx_vid - view->value_base;
        if (idx >= count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE; /* self/forward */
        const nv_dconst_value_t *iv = nv_dconst_value_at(state, idx);
        if (!iv)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (iv->type_id != idx_tid)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        kind = iv->kind;
        bits = iv->bits;
        sval = iv->signed_value;
    }
    if (kind == NV_DCONST_KIND_ZERO) {
        if (bits != 0u || sval != 0)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        *value_out = 0;
        return NVMTL_AIR_DECODE_OK;
    }
    if (kind != NV_DCONST_KIND_INTEGER)
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    const nvmtl_air_sem_type_t *it = &view->types[idx_tid];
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

static int nv_gep_decode_record(const nv_dconst_view_t *view,
                               const nv_dconst_t *state, uint32_t count,
                               const nv_dconst_record_t *record,
                               nv_dconst_value_t *v)
{
    const nvmtl_air_sem_type_t *types = view->types;
    const uint32_t type_count = view->type_count;
    const uint64_t *ops = record->operands;
    const uint32_t nops = record->operand_count;
    if (record->payload_kind != NV_DCONST_PAYLOAD_NONE)
        return NVMTL_AIR_DECODE_ERR_MALFORMED;
    if (nops < 5u || (nops & 1u) == 0u)
        return NVMTL_AIR_DECODE_ERR_MALFORMED;
    const uint32_t k = (nops - 3u) / 2u;
    if (k > NV_DCONST_MAX_GEP_INDICES)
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
    if (v->type_id >= type_count)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_type_t *ct = &types[v->type_id];
    if (bt->kind != NVMTL_AIR_SEM_TYPE_POINTER ||
        ct->kind != NVMTL_AIR_SEM_TYPE_POINTER)
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    if (bt->pointee_type == NV_DCONST_NO_INDEX ||
        ct->pointee_type == NV_DCONST_NO_INDEX)
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    if (bt->pointee_type != src_tid)
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    if (bt->addrspace != ct->addrspace)
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;

    uint32_t anc[NV_DCONST_MAX_GEP_DEPTH];
    nv_gep_layout_t src_layout;
    rc = nv_gep_layout_rec(types, type_count, src_tid, 0u, anc, &src_layout);
    if (rc != NVMTL_AIR_DECODE_OK) return rc;

    if (ops[2] > (uint64_t)UINT32_MAX)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const uint32_t base_vid = (uint32_t)ops[2];
    if (base_vid >= view->value_base)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE; /* in-block/self/forward */
    if (!view->resolve_prior)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    uint32_t resolved_tid = NV_DCONST_NO_INDEX;
    uint32_t is_constant = 0u;
    if (view->resolve_prior(view->resolve_ctx, base_vid,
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
        rc = nv_gep_resolve_index(view, state, count, idx_tid, ops[4u + 2u * i], &ival);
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
            uint32_t ftid = NV_DCONST_NO_INDEX;
            rc = nv_gep_struct_field(types, type_count, cur_tid,
                                     (uint32_t)ival, &foff, &ftid);
            if (rc != NVMTL_AIR_DECODE_OK) return rc;
            if (!nv_gep_checked_add(offset, foff, &offset) ||
                offset > NV_DCONST_MAX_GEP_BYTES)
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
            uint32_t eanc[NV_DCONST_MAX_GEP_DEPTH];
            nv_gep_layout_t el;
            rc = nv_gep_layout_rec(types, type_count, etid, 0u, eanc, &el);
            if (rc != NVMTL_AIR_DECODE_OK) return rc;
            uint64_t step = 0u;
            if (!nv_gep_checked_mul(el.size, (uint64_t)ival, &step))
                return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
            if (!nv_gep_checked_add(offset, step, &offset) ||
                offset > NV_DCONST_MAX_GEP_BYTES)
                return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
            cur_tid = etid;
        } else {
            return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        }
    }
    if (cur_tid != ct->pointee_type)
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    nv_gep_layout_t final_layout;
    uint32_t fanc[NV_DCONST_MAX_GEP_DEPTH];
    rc = nv_gep_layout_rec(types, type_count, cur_tid, 0u, fanc,
                           &final_layout);
    if (rc != NVMTL_AIR_DECODE_OK) return rc;
    if (final_layout.align == 0u || (offset % final_layout.align) != 0u)
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    v->kind = NV_DCONST_KIND_GEP;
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

static int nv_dconst_init(nv_dconst_t *state,
                             const nv_dconst_view_t *view)
{
    if (!state || !view) return NVMTL_AIR_DECODE_ERR_ARG;
    if (view->type_count != 0u) {
        if (!view->types) return NVMTL_AIR_DECODE_ERR_ARG;
        if (view->type_count > NVMTL_AIR_SEM_MAX_TYPES)
            return NVMTL_AIR_DECODE_ERR_ARG;
    }
    memset(state, 0, sizeof *state);
    state->view = *view;
    state->current_type_id = NV_DCONST_NO_INDEX;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_const_record_impl(nv_dconst_t *state,
                                const nv_dconst_record_t *record,
                                nvmtl_air_decode_error_t *err)
{
    if (!state || !record) return NVMTL_AIR_DECODE_ERR_ARG;
    const size_t bit_off = record->bit_offset;
    const uint32_t code = record->code;
    if (record->operand_count != 0u && !record->operands)
        return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_ARG, code, bit_off);
    if (state->records_seen >= (state->scalable
                                    ? NV_DCONST_MAX_SCALABLE_RECORDS
                                    : NV_DCONST_MAX_RECORDS))
        return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                             code, bit_off);
    state->records_seen++;
    if (record->payload_kind > NV_DCONST_PAYLOAD_BLOB)
        return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                             code, bit_off);
    if (record->payload_kind == NV_DCONST_PAYLOAD_BLOB)
        return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                             code, bit_off);

    const nvmtl_air_sem_type_t *types = state->view.types;
    const uint32_t type_count = state->view.type_count;
    const uint64_t *ops = record->operands;
    const uint32_t nops = record->operand_count;

    if (code == 1u) { /* SETTYPE */
        if (state->settype_count >= (state->scalable
                                         ? NV_DCONST_MAX_SCALABLE_SETTYPES
                                         : NV_DCONST_MAX_SETTYPES))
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

    if (state->current_type_id == NV_DCONST_NO_INDEX ||
        !types || state->current_type_id >= type_count)
        return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                             code, bit_off);
    const nvmtl_air_sem_type_t *ct = &types[state->current_type_id];

    const uint32_t const_limit = state->scalable
        ? NV_DCONST_MAX_SCALABLE_CONSTANTS : NV_DCONST_MAX_CONSTANTS;
    if (state->const_count >= const_limit ||
        state->view.value_base >
            (uint64_t)UINT32_MAX - (uint64_t)state->const_count)
        return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                             code, bit_off);

    nv_dconst_value_t v;
    memset(&v, 0, sizeof v);
    v.type_id = state->current_type_id;
    v.value_id = state->view.value_base + state->const_count;
    v.record_code = code;
    v.elem_type_id = NV_DCONST_NO_INDEX;
    v.source_type_id = NV_DCONST_NO_INDEX;
    v.source_value_id = NV_DCONST_NO_INDEX;
    v.executable = 0u;

    switch (code) {
    case 2u: { /* NULL / zeroinitializer */
        if (nops != 0u)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                 code, bit_off);
        if (!nv_type_kind_is_value(ct->kind))
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 code, bit_off);
        v.kind = NV_DCONST_KIND_ZERO;
        v.bit_width = nv_type_width_u32(types, type_count, v.type_id);
        v.bits = 0u;
        v.executable = 1u;
        break;
    }
    case 3u:   /* UNDEF: strict non-zero/non-executable representation */
    case 26u: { /* POISON: strict non-zero/non-executable representation */
        if (nops != 0u ||
            record->payload_kind != NV_DCONST_PAYLOAD_NONE)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                 code, bit_off);
        if (!nv_type_kind_is_value(ct->kind))
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 code, bit_off);
        v.kind = (code == 3u) ? NV_DCONST_KIND_UNDEF
                              : NV_DCONST_KIND_POISON;
        v.bit_width = nv_type_width_u32(types, type_count, v.type_id);
        v.bits = 0u;          /* inert sentinel, never a zeroinitializer */
        v.signed_value = 0;
        v.executable = 0u;
        break;
    }
    case 12u:   /* CE_GEP */
    case 20u: { /* CE_INBOUNDS_GEP: restricted bounded GEP subset */
        const int grc = nv_gep_decode_record(&state->view, state,
                                            state->const_count, record, &v);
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
            uint32_t target_tid = NV_DCONST_NO_INDEX;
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
                const nv_dconst_value_t *src = nv_dconst_value_at(state, idx);
                if (!src ||
                    src->kind == NV_DCONST_KIND_UNDEF ||
                    src->kind == NV_DCONST_KIND_POISON)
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
                if (idx >= const_limit)
                    return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                         code, bit_off);
                if (state->pending_count >= NV_DCONST_MAX_PENDING)
                    return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                                         code, bit_off);
                nv_dconst_pending_t *p =
                    &state->pending[state->pending_count++];
                p->constant_index = cur_index;
                p->cast_opcode = cast_op;
                p->source_type_id = op_type_id;
                p->source_value_id = opv;
                p->bit_offset = bit_off;
            }
        }
        v.kind = NV_DCONST_KIND_CAST;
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
        v.kind = NV_DCONST_KIND_INTEGER;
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
        v.kind = NV_DCONST_KIND_FLOAT;
        v.bit_width = width;
        v.bits = ops[0];
        v.executable = 1u;
        break;
    }
    case 7u: { /* AGGREGATE: absolute value-id references */
        uint32_t expected = 0u;
        uint32_t elem_tid = NV_DCONST_NO_INDEX;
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
            if (ct->array_len > NV_DCONST_MAX_ELEMENTS)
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
            if (elem_tid >= type_count && elem_tid != NV_DCONST_NO_INDEX)
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                     code, bit_off);
        } else {
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 code, bit_off);
        }
        if (expected > NV_DCONST_MAX_ELEMENTS)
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
                uint32_t target_tid = NV_DCONST_NO_INDEX;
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
                const nv_dconst_value_t *prior = nv_dconst_value_at(state, idx);
                if (!prior || prior->type_id != exp_tid)
                    return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                         code, bit_off);
                if (!prior->executable)
                    all_exec = 0u;
            }
            v.elements[i] = ops[i];
        }
        v.kind = NV_DCONST_KIND_AGGREGATE;
        v.elem_type_id = elem_tid;
        v.elem_count = expected;
        v.bit_width = nv_type_width_u32(types, type_count, v.type_id);
        v.executable = all_exec;
        break;
    }
    case 22u: { /* DATA: raw per-element bit patterns */
        uint32_t expected = 0u;
        uint32_t elem_tid = NV_DCONST_NO_INDEX;
        if (ct->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
            expected = ct->elem_count;
            elem_tid = ct->elem_type;
        } else if (ct->kind == NVMTL_AIR_SEM_TYPE_ARRAY) {
            if (ct->array_len > NV_DCONST_MAX_ELEMENTS)
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                                     code, bit_off);
            expected = (uint32_t)ct->array_len;
            elem_tid = ct->elem_type;
        } else {
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 code, bit_off);
        }
        if (expected > NV_DCONST_MAX_ELEMENTS)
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
        v.kind = NV_DCONST_KIND_DATA;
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

    nv_dconst_value_t *slot = nv_dconst_value_mut(state, state->const_count);
    if (!slot)
        return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                             code, bit_off);
    *slot = v;
    state->const_count++;
    return nv_const_ok(err, code, bit_off);
}

static int nv_dconst_record(nv_dconst_t *state,
                               const nv_dconst_record_t *record,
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

static size_t nv_const_cast_offset(const nv_dconst_t *state,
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
static int nv_const_validate_block(nv_dconst_t *state,
                                   nvmtl_air_decode_error_t *err)
{
    const nvmtl_air_sem_type_t *types = state->view.types;
    const uint32_t type_count = state->view.type_count;
    const uint32_t base = state->view.value_base;
    const uint32_t n = state->const_count;

    /* 1. Pending entries must describe the decoded forward CAST values. */
    for (uint32_t p = 0u; p < state->pending_count; p++) {
        const nv_dconst_pending_t *e = &state->pending[p];
        const uint32_t cidx = e->constant_index;
        if (cidx >= n)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 NV_DCONST_BLOCK_ID, e->bit_offset);
        const nv_dconst_value_t *cv = nv_dconst_value_at(state, cidx);
        if (!cv || cv->kind != NV_DCONST_KIND_CAST ||
            cv->cast_opcode != e->cast_opcode ||
            cv->source_type_id != e->source_type_id ||
            cv->source_value_id != e->source_value_id ||
            cv->source_value_id <= cv->value_id)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 NV_DCONST_BLOCK_ID, e->bit_offset);
    }

    /* 2. Every in-block CE_CAST reference must be a decoded constant of a
     *    compatible type, never UNDEF/POISON, never itself or out of range. */
    for (uint32_t i = 0u; i < n; i++) {
        const nv_dconst_value_t *cv = nv_dconst_value_at(state, i);
        if (!cv || cv->kind != NV_DCONST_KIND_CAST) continue;
        if (cv->source_value_id < base) continue; /* prior value: checked at record */
        const uint32_t tidx = cv->source_value_id - base;
        if (tidx >= n || tidx == i)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 NV_DCONST_BLOCK_ID,
                                 nv_const_cast_offset(state, i));
        const nv_dconst_value_t *tv = nv_dconst_value_at(state, tidx);
        if (!tv || tv->kind == NV_DCONST_KIND_UNDEF ||
            tv->kind == NV_DCONST_KIND_POISON)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 NV_DCONST_BLOCK_ID,
                                 nv_const_cast_offset(state, i));
        if (!nv_ref_type_compatible(types, type_count, cv->source_type_id,
                                    tv->type_id, 1u))
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 NV_DCONST_BLOCK_ID,
                                 nv_const_cast_offset(state, i));
    }

    /* 3. Iterative bounded cycle detection across in-block cast chains. Every
     *    cycle contains a forward edge, so walking from each CAST with an
     *    in-block source with a visited array and strict hop bound detects all
     *    self references and cycles of any length without recursion. */
    for (uint32_t i = 0u; i < n; i++) {
        const nv_dconst_value_t *cv = nv_dconst_value_at(state, i);
        if (!cv || cv->kind != NV_DCONST_KIND_CAST) continue;
        if (cv->source_value_id < base) continue;
        uint8_t seen[(NV_DCONST_MAX_SCALABLE_CONSTANTS + 7u) / 8u];
        memset(seen, 0, sizeof seen);
        uint32_t cur = i;
        int ended = 0;
        for (uint32_t hops = 0u; hops <= n; hops++) {
            if (cur >= n || cur >= NV_DCONST_MAX_SCALABLE_CONSTANTS ||
                (seen[cur >> 3] & (uint8_t)(1u << (cur & 7u))))
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                     NV_DCONST_BLOCK_ID,
                                     nv_const_cast_offset(state, i));
            seen[cur >> 3] |= (uint8_t)(1u << (cur & 7u));
            const nv_dconst_value_t *w = nv_dconst_value_at(state, cur);
            if (!w)
                return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                     NV_DCONST_BLOCK_ID,
                                     nv_const_cast_offset(state, i));
            if (w->kind != NV_DCONST_KIND_CAST) {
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
                                     NV_DCONST_BLOCK_ID,
                                     nv_const_cast_offset(state, i));
            cur = next;
        }
        if (!ended)
            return nv_const_fail(err, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                 NV_DCONST_BLOCK_ID,
                                 nv_const_cast_offset(state, i));
    }
    return NVMTL_AIR_DECODE_OK;
}

static int nv_dconst_finalize(nv_dconst_t *state,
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
                                           : NV_DCONST_BLOCK_ID;
        state->finalize_fail_bit_offset = e->bit_offset;
        return rc;
    }
    state->finalize_state = 1u;
    state->finalize_status = NVMTL_AIR_DECODE_OK;
    state->finalize_fail_code = UINT32_MAX;
    state->finalize_fail_bit_offset = 0u;
    return nv_const_ok(err, UINT32_MAX, 0u);
}


#if NV_DCONST_BLOCK_ID != 11u
#error "Item 347 constants module block id must remain CONSTANTS_BLOCK (11)"
#endif
#if NV_DCONST_MAX_ELEMENTS > NVMTL_AIR_SEM_MAX_CONST_ELEMENTS
#error "Item 347 constants element budget exceeds semantic table capacity"
#endif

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
#define NV_BLOCK_VALUE_SYMTAB        14u
#define NV_BLOCK_METADATA            15u
#define NV_BLOCK_METADATA_ATTACHMENT 16u
#define NV_BLOCK_TYPE                17u
/* Item 376 (ported from Item 373): LLVM OPERAND_BUNDLE_TAGS_BLOCK (id 21):
 * module-level operand bundle tag declaration table. Declaration record code 1
 * carries one tag's ASCII bytes; tag ids are assigned 0-based in declaration
 * order. */
#define NV_BLOCK_OPERAND_BUNDLE_TAGS 21u
#define NV_OB_CODE_TAG               1u
/* LLVM METADATA_KIND_BLOCK (id 22): module-level metadata kind table. */
#define NV_BLOCK_METADATA_KIND       22u
#define NV_MK_CODE_KIND              6u
#define NV_BLOCK_STRTAB              23u
#define NV_BLOCK_SYMTAB              25u
#define NV_BLOCK_SYNC_SCOPE_NAMES    26u

/* LLVM IDENTIFICATION_BLOCK record codes: producer string and format epoch. */
#define NV_IDENT_CODE_STRING         1u
#define NV_IDENT_CODE_EPOCH          2u

/* LLVM SYMTAB/SYNC_SCOPE_NAMES container record codes. */
#define NV_SYMTAB_CODE_BLOB          1u
#define NV_SYNC_SCOPE_CODE_NAME      1u

/* Measured module-level VALUE_SYMTAB_BLOCK record layout: code 3 carries
 * [value id, function-block word offset]; every sampled module entry uses
 * this shape (552 records across 187 modules). */
#define NV_VST_CODE_FUNCTION_ENTRY   3u
/* LLVM function-local VALUE_SYMTAB records.  ENTRY and BBENTRY carry an
 * integer id followed by a bounded character array. */
#define NV_VST_CODE_ENTRY             1u
#define NV_VST_CODE_BBENTRY           2u

#define NV_MODULE_CODE_VERSION       1u
#define NV_MODULE_CODE_TRIPLE        2u
#define NV_MODULE_CODE_DATALAYOUT    3u
#define NV_MODULE_CODE_SECTIONNAME   5u
#define NV_MODULE_CODE_GLOBALVAR     7u
#define NV_MODULE_CODE_FUNCTION      8u
#define NV_MODULE_CODE_VSTOFFSET     13u
/* Optional LLVM v2 MODULE_CODE_FUNCTION fields (absent legacy slots read 0). */
#define NV_FUNC_FIELD(rec, i) (((i) < (rec)->count) ? (rec)->ops[(i)] : 0u)
#define NV_MODULE_CODE_SOURCE_FILENAME 16u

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
/* Item 379: function-local block 11 records measured in the fixed corpus
 * (ported from Item 375): record 3 UNDEF (28 first-error samples, zero
 * operands, i32 SETTYPE) and record 26 POISON (2 samples, zero operands,
 * vector SETTYPE). Both are strict non-executable constants. Item 381 counts
 * the 16-constant function block-11 budget per function (reset at each
 * function entry; module constants no longer consume it) while module block
 * 11 keeps its Item 347 256-constant budget and all constants share the
 * 624-value table. */
#define NV_CST_CODE_UNDEF            3u
#define NV_CST_CODE_INTEGER          4u
#define NV_CST_CODE_FLOAT            6u
#define NV_CST_CODE_AGGREGATE        7u
#define NV_CST_CODE_CE_CAST          11u
#define NV_CST_CODE_CE_GEP           12u
#define NV_CST_CODE_CE_INBOUNDS_GEP  20u
#define NV_CAST_WIRE_BITCAST         11u
#define NV_CST_CODE_DATA             22u
#define NV_CST_CODE_POISON           26u

#define NV_FUNC_CODE_DECLAREBLOCKS   1u
#define NV_FUNC_CODE_INST_BINOP      2u
#define NV_FUNC_CODE_INST_CAST       3u
#define NV_FUNC_CODE_INST_SELECT     5u
/* Item 402 (ported from Item 398): FUNCTION_BLOCK record 6 is EXTRACTELT,
 * verified empirically against clang 21 extractelement bitcode (two relative
 * value operands: [aggregate, index]) and the 30 measured fixed-corpus
 * record-6 samples. Adjacent vector operations have their own validation. */
#define NV_FUNC_CODE_INST_EXTRACTELT 6u
#define NV_FUNC_CODE_INST_SHUFFLEVECTOR 8u
#define NV_FUNC_CODE_INST_INSERTELT  7u
#define NV_FUNC_CODE_INST_PHI        16u
#define NV_FUNC_CODE_INST_RET        10u
/* Item 382: basic-block branch terminator (unconditional [target] or
 * conditional [true_target, false_target, cond_rel]); target indices are
 * 0-based in the enclosing function's declared block range. */
#define NV_FUNC_CODE_INST_BR         11u
#define NV_FUNC_CODE_INST_SWITCH     12u
#define NV_FUNC_CODE_INST_LOAD       20u
#define NV_FUNC_CODE_INST_ALLOCA     19u
#define NV_FUNC_CODE_INST_INSERTVAL  27u
#define NV_FUNC_CODE_INST_EXTRACTVAL 26u
#define NV_FUNC_CODE_INST_GEP        43u
#define NV_FUNC_CODE_INST_STORE      44u
/* Item 412: FUNC_CODE_INST_CALL record 34. Independent clang 21 bitcode
 * samples verify the v2 wire layout [paramattrs, cc_info, fnty, fnid_rel,
 * arg_rel...] with cc_info = 0x8000 | (calling_conv << 1) | tail (C=0,
 * Fast=8, musttail sets bit 14); call-site/declaration attribute enum ids
 * verified separately: nounwind=18, readnone=20, willreturn=61, nofree=62,
 * nosync=63, mustprogress=70. */
#define NV_FUNC_CODE_INST_CALL       34u
#define NV_FUNC_CODE_INST_UNOP       56u
#define NV_FUNC_CODE_INST_CMP2       28u
#define NV_FUNC_CODE_INST_VSELECT    29u
#define NV_CALL_CCINFO_BASE          0x8000u
#define NV_CALL_CCINFO_FMF           0x20000u
#define NV_CALL_CCINFO_TAIL          0x1u
#define NV_ATTR_ENUM_NOUNWIND        18u
#define NV_ATTR_ENUM_READNONE        20u
#define NV_ATTR_ENUM_WILLRETURN      61u
#define NV_ATTR_ENUM_NOFREE          62u
#define NV_ATTR_ENUM_NOSYNC          63u
#define NV_ATTR_ENUM_MUSTPROGRESS    70u
/* Item 376 (ported from Item 373): modern LLVM bitcode emits one
 * FUNC_CODE_INST_OPERAND_BUNDLE record per operand bundle immediately before
 * its call/invoke/callbr record; its operands start with the 0-based block 21
 * tag id followed by bundle input value ids. No fixed-corpus sample uses one;
 * any such actual use is rejected as unimplemented semantics rather than
 * skipped. */
#define NV_FUNC_CODE_OPERAND_BUNDLE  55u

/* Item 319 wire flag encodings validated against installed clang 21 bitcode
 * references (reference output kept under ignored build/, not committed). */
#define NV_GEP_WIRE_FLAGS_NONE       0u
#define NV_GEP_WIRE_FLAGS_LEGACY_INBOUNDS 1u
#define NV_GEP_WIRE_FLAGS_INBOUNDS   3u /* wire inbounds = bits 0|1 */
#define NV_GEP_WIRE_FLAGS_NUW        4u
#define NV_GEP_WIRE_FLAGS_INBOUNDS_NUW 7u
#define NV_BINOP_WIRE_FLAG_NUW       1u
#define NV_BINOP_WIRE_FLAG_NSW       2u
#define NV_BINOP_ADD                 0u
#define NV_BINOP_SUB                 1u
#define NV_BINOP_MUL                 2u
#define NV_BINOP_FDIV                4u /* Shared wire opcode with SDIV. */
/* Item 403: LLVM 21 wire BINOP opcodes verified against synthetic clang/IR
 * fixtures (record 2): ADD=0, LSHR=8, AND=10. Only these minimal cases are
 * admitted below; every other opcode (including SUB/MUL/div/rem/shift-left/
 * ashr/or/xor/float binops) remains explicitly unsupported. */
#define NV_BINOP_LSHR                8u
#define NV_BINOP_SHL                 7u
#define NV_BINOP_AND                 10u
#define NV_BINOP_OR                  11u
#define NV_BINOP_XOR                 12u

#define NV_MD_CODE_STRING_OLD        1u
#define NV_MD_CODE_VALUE             2u
#define NV_MD_CODE_NODE              3u
#define NV_MD_CODE_NAME              4u
#define NV_MD_CODE_DISTINCT_NODE     5u
#define NV_MD_CODE_NAMED_NODE        10u
#define NV_MD_CODE_ATTACHMENT        11u
#define NV_MD_CODE_STRINGS           35u
#define NV_MD_CODE_INDEX_OFFSET      38u
#define NV_MD_CODE_INDEX             39u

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
    size_t      block_start_bit;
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

/* Item 352: one validated MODULE_CODE_FUNCTION declaration (isproto=1).
 * Declarations occupy module value ids but are not stored as the single
 * canonical defined function; name/paramattr/partition boundaries are
 * validated after the STRTAB block and attribute blocks have been parsed.
 * Item 361 bounds declarations explicitly by the measured 94+2 headroom budget
 * instead of inheriting the shared value-table size; each declaration still
 * consumes one shared module value id. */
typedef struct {
    uint32_t name_offset;
    uint32_t name_size;
    uint32_t attr_id;
    uint32_t partition_offset;
    uint32_t value_id;       /* module value id of the declaration */
    uint32_t type_id;        /* declared FUNCTION type id */
    uint32_t calling_conv;   /* validated C=0 / Fast=8 from module record */
    uint32_t linkage;        /* validated linkage 0 external */
    size_t   bit_off;
} nv_func_decl_t;

/* Item 412: classification of one validated PARAMATTR_GROUP record used only
 * to prove direct-call side-effect absence. Unknown attributes stay recorded
 * as unknown and fail closed only when referenced by a call; existing
 * non-call module/function attribute handling is unchanged. */
typedef struct {
    uint8_t defined;
    uint8_t unknown;
    uint8_t readnone;
    uint8_t nounwind;
    uint8_t willreturn;
    uint8_t nofree;
    uint8_t nosync;
    uint8_t mustprogress;
    uint8_t non_function_index;
    uint8_t sample_attrs;
    uint8_t sample_readonly;
    uint8_t sample_index;
} nv_attr_group_info_t;

/* Item 354: one MODULE_CODE_FUNCTION definition bound in definition order.
 * Definitions consume shared module value ids (unlike declarations they carry
 * an index into module.functions[]), and their FUNCTION_BLOCK bodies bind in
 * definition order; name/partition/attribute validation stays deferred to
 * finalize. */
typedef struct {
    uint32_t value_id;
    uint32_t name_offset;
    uint32_t name_size;
    uint32_t attr_id;
    uint32_t section_id;
    uint32_t partition_offset;
    size_t   bit_off;
    int      body_seen;
} nv_func_def_t;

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
    uint32_t body_count;
    uint32_t current_func;
    int      in_function;
    uint32_t module_value_count;
    /* Item 381: per-function count of accepted block-11 constants. Reset at
     * each function entry; independent of the module constant count. */
    uint32_t func_const_count;
    int      type_numentry_seen;
    uint32_t type_numentry;
    int      attr_group_block_seen;
    int      attr_list_block_seen;
    int      attr_group_records_seen;
    int      attr_list_records_seen;
    uint32_t attr_group_count;
    uint8_t  attr_group_defined[NVMTL_AIR_SEM_MAX_ATTR_GROUPS + 1u];
    nv_attr_group_info_t attr_group_info[NVMTL_AIR_SEM_MAX_ATTR_GROUPS + 1u];
    uint32_t attr_list_count;
    nv_attr_list_entry_t attr_lists[NVMTL_AIR_SEM_MAX_ATTR_LISTS];
    int      pending_struct_name;
    uint32_t pending_struct_name_len;
    int      type_deferred;
    int      type_deferred_status;
    uint32_t type_deferred_record;
    size_t   type_deferred_bit_off;
    uint32_t current_const_type;
    int      pending_named;
    char     pending_named_name[NVMTL_AIR_SEM_MAX_MD_NAME];
    uint32_t pending_named_stage;
    int      named_seen;
    int      named_complete;
    uint32_t named_stage;
    uint32_t named_ref;
    char     named_name[16];
    char     stage_entry_name[16];
    int      strtab_seen;
    const uint8_t *strtab;
    size_t   strtab_len;
    nv_func_decl_t func_decls[NVMTL_AIR_SEM_MAX_FUNCTION_DECLS];
    size_t texture_call_bit_offsets[NVMTL_AIR_SEM_MAX_FUNCTION_DECLS];
    /* Track G20-A: declaration calls admitted with structural-only attribute
     * proof under SCALABLE_CFG; finalize requires an air.* / llvm.* callee. */
    size_t relaxed_call_bit_offsets[NVMTL_AIR_SEM_MAX_FUNCTION_DECLS];
    uint32_t func_decl_count;
    nv_func_def_t func_defs[NVMTL_AIR_SEM_MAX_FUNCTION_DEFS];
    uint32_t datalayout_bytes_total;
    uint32_t section_bytes_total;
    int      vstoffset_seen;
    uint32_t vstoffset_word;
    size_t   vstoffset_target_bit;
    int      vst_block_seen;
    int      vst_record_seen;
    uint32_t vst_record_count;
    /* Item G15: a VALUE_SYMTAB nested in FUNCTION_BLOCK is a local name
     * table.  It is deliberately kept separate from the module VSTOFFSET
     * table and its records are validated then discarded. */
    int      func_vst_block_seen;
    int      func_vst_record_seen;
    uint32_t func_vst_record_count;
    /* Item 357: module-level CONSTANTS_BLOCK (block 11) decoded through the
     * independent Item 347 decoder-private constants interface. The state is reset
     * on every module-level block entry and finalized on exit; function-level
     * block 11 keeps the original bounded dispatcher path. */
    int      mod_const_active;
    uint32_t mod_const_value_base;
    nv_dconst_t mod_const;
    /* Item 360: module-level METADATA_KIND_BLOCK (id 22) strict state. */
    int      module_const_block_seen;
    int      metadata_block_seen;
    int      metadata_kind_block_seen;
    uint32_t metadata_kind_count;
    uint8_t  metadata_kind_id_seen[NVMTL_AIR_SEM_MAX_MD_KINDS];
    /* Item 376 (ported from Item 373): module-level
     * OPERAND_BUNDLE_TAGS_BLOCK (id 21) state. */
    int      operand_bundle_tags_block_seen;
    /* Item 363: shared metadata table / attachment strict state. */
    int      md_shared_table;
    int      md_block_string_seen;
    int      md_block_nonstring_seen;
    int      md_attachment_block_seen;
    uint32_t md_attachment_records_seen;
    /* Item 448: function-local METADATA_BLOCK (id 15 nested inside FUNCTION
     * block 12) state. At most one per function body; reset on every FUNCTION
     * entry. Records append to the same shared metadata table as the module
     * block, with strict strings-first ordering. Distinct nodes may refer
     * forward within the same block. */
    int      func_md_block_seen;
    uint32_t func_md_forward_max; /* greatest pending 1-based metadata ID */
    size_t   func_md_forward_bit; /* source record for that reference */
    /* Item 365: per-metadata-block record 38/39 index state. Pointers index
     * the consecutive code 2/3/5 metadata entry records between the records;
     * the bounded array holds their absolute record-start bit offsets. */
    int      md_meta_entry_seen;
    int      md_index_offset_seen;
    int      md_index_table_seen;
    int      md_index_active;
    uint64_t md_index_span_bits;
    uint32_t md_index_entry_count;
    size_t   md_index_entry_bits[NVMTL_AIR_SEM_MAX_MD_INDEX_ENTRIES];
    /* Item 378 (ported from Item 377): one bit per shared metadata entry whose
     * source semantic record was block 15 record 5 (distinct-node shape in the
     * measured subset). Kept in the private decoder state so the public module
     * layout stays byte-identical and finalize can attribute closure failures
     * precisely. */
    uint8_t  md_record5_entry[(NVMTL_AIR_SEM_MAX_METADATA + 7u) / 8u];
    /* Item 382: active-function minimal acyclic CFG state. Reset on every
     * FUNCTION_BLOCK entry/exit; block indices are 0-based record order. */
    uint32_t cfg_block_count;       /* declared block count (0 before DECLAREBLOCKS) */
    uint32_t cfg_block_index;       /* current block cursor */
    uint32_t cfg_terminators;       /* BR/CBR/RET terminator records seen */
    uint32_t *cfg_inst_block;
    uint32_t cfg_inst_capacity;
    nvmtl_air_sem_value_t *local_value_overflow;
    /* Set only while decoding the bounded air.is_function_constant_defined
     * call argument. This keeps GLOBALVAR admission local to that intrinsic. */
    uint8_t static_fc_defined_call;
} nv_sem_state_t;

typedef struct {
    uint64_t bits;
    uint32_t target;
} nv_switch_case_t;

/* Track G18: one incoming (value, predecessor block) arm of a multi-arm PHI.
 * PHIs with one or two arms keep their legacy inline representation
 * (operands[0..1] plus align/addrspace); PHIs with three or more arms store
 * their arms in the bounded cfg_storage side table and reference the base
 * offset through elem_type_id (opcode/operand_count carry the arm count). */
typedef struct {
    nvmtl_air_sem_value_t value;
    uint32_t block;
} nv_phi_arm_t;

/* Track G20-A: pending forward-referenced PHI arm (negative signed delta in
 * the bitcode). Resolved after the owning function body has fully decoded. */
typedef struct {
    uint32_t inst_index;
    uint32_t arm;
    uint32_t abs_id;
} nv_phi_fwd_t;
#define NV_PHI_FWD_MAX 4096u

#define NV_PHI_ARM_POOL_SIZE (NVMTL_AIR_SEM_MAX_SCALABLE_INSTRS * NVMTL_AIR_SEM_MAX_PHI_ARMS)

/* Track G19: bounded SCALABLE_CFG constant/value/constants-decoder overflow
 * tables. The module value producer budget under SCALABLE_CFG includes the
 * 2048-entry scalable constant ceiling; in-function transient local values add
 * at most NVMTL_AIR_SEM_MAX_SCALABLE_INSTRS more ids. The side table keeps the
 * public nvmtl_air_sem_module_t ABI and size byte-identical. */
#define NVMTL_AIR_SEM_MAX_SCALABLE_VALUES (NVMTL_AIR_SEM_MAX_GLOBALS + \
                                           NVMTL_AIR_SEM_MAX_FUNCTION_DEFS + \
                                           NVMTL_AIR_SEM_MAX_FUNCTION_DECLS + \
                                           NVMTL_AIR_SEM_MAX_SCALABLE_CONSTANTS)
#define NVMTL_AIR_SEM_SCALABLE_VALUE_OVERFLOW \
    (NVMTL_AIR_SEM_MAX_SCALABLE_VALUES - NVMTL_AIR_SEM_MAX_VALUES + \
     NVMTL_AIR_SEM_MAX_SCALABLE_INSTRS)
#define NVMTL_AIR_SEM_SCALABLE_CONST_OVERFLOW \
    (NVMTL_AIR_SEM_MAX_SCALABLE_CONSTANTS - NVMTL_AIR_SEM_MAX_CONSTANTS)
#define NVMTL_AIR_SEM_DCONST_OVERFLOW \
    (NV_DCONST_MAX_SCALABLE_CONSTANTS - NV_DCONST_MAX_CONSTANTS)

/* Private layout behind the public cfg_storage view declared in the header.
 * The view is the first member so mod->cfg_storage and the private allocation
 * share the same address; release_cfg frees it through the public pointer. */
struct nv_cfg_storage_private {
    struct nvmtl_air_sem_cfg_storage view;
    uint32_t case_count;
    nv_switch_case_t cases[NVMTL_AIR_SEM_MAX_SWITCH_CASES];
    uint32_t phi_arm_count;
    nv_phi_arm_t phi_arms[NV_PHI_ARM_POOL_SIZE];
    nvmtl_air_sem_inst_t overflow[NVMTL_AIR_SEM_MAX_SCALABLE_INST_POOL];
    nvmtl_air_sem_const_t constants_overflow_storage[NVMTL_AIR_SEM_SCALABLE_CONST_OVERFLOW];
    nvmtl_air_sem_value_t values_overflow_storage[NVMTL_AIR_SEM_SCALABLE_VALUE_OVERFLOW];
    nv_dconst_value_t dconst_overflow_storage[NVMTL_AIR_SEM_DCONST_OVERFLOW];
    uint32_t extra_operand_used;
    uint32_t phi_fwd_count;
    nv_phi_fwd_t phi_fwd[NV_PHI_FWD_MAX];
    int32_t md_node_pool[NVMTL_AIR_SEM_MAX_SCALABLE_MD_NODE_POOL];
    nvmtl_air_sem_value_t extra_operands[NVMTL_AIR_SEM_MAX_SCALABLE_EXTRA_OPERANDS];
    char function_names[NVMTL_AIR_SEM_MAX_FUNCTION_DEFS][NVMTL_AIR_SEM_MAX_SCALABLE_NAME];
};

static struct nv_cfg_storage_private *nv_cfg_priv(
    const nvmtl_air_sem_module_t *mod)
{
    return (struct nv_cfg_storage_private *)(void *)mod->cfg_storage;
}

static int nv_phi_get_arm(const nvmtl_air_sem_module_t *mod,
                          const nvmtl_air_sem_inst_t *in, uint32_t index,
                          nvmtl_air_sem_value_t *value, uint32_t *block)
{
    if (!in || in->kind != NVMTL_AIR_SEM_INST_PHI || index >= in->operand_count ||
        in->operand_count == 0u ||
        in->operand_count > NVMTL_AIR_SEM_MAX_SCALABLE_PHI_ARMS)
        return 0;
    if (in->operand_count <= 2u) {
        if (value) *value = in->operands[index == 0u ? 0u : 1u];
        if (block) *block = index == 0u ? in->align : in->addrspace;
        return 1;
    }
    if (!mod || !mod->cfg_storage) return 0;
    if (in->elem_type_id > nv_cfg_priv(mod)->phi_arm_count ||
        index >= nv_cfg_priv(mod)->phi_arm_count - in->elem_type_id)
        return 0;
    const nv_phi_arm_t *arm = &nv_cfg_priv(mod)->phi_arms[in->elem_type_id + index];
    if (value) *value = arm->value;
    if (block) *block = arm->block;
    return 1;
}

static nv_phi_arm_t *nv_phi_mutable_arm(nvmtl_air_sem_module_t *mod,
                                        const nvmtl_air_sem_inst_t *in,
                                        uint32_t index)
{
    if (!mod || !in || in->kind != NVMTL_AIR_SEM_INST_PHI || !mod->cfg_storage ||
        in->operand_count <= 2u ||
        in->operand_count > NVMTL_AIR_SEM_MAX_SCALABLE_PHI_ARMS ||
        index >= in->operand_count)
        return NULL;
    if (in->elem_type_id > nv_cfg_priv(mod)->phi_arm_count ||
        index >= nv_cfg_priv(mod)->phi_arm_count - in->elem_type_id)
        return NULL;
    return &nv_cfg_priv(mod)->phi_arms[in->elem_type_id + index];
}

static int nv_sem_ensure_cfg_storage(nvmtl_air_sem_module_t *mod)
{
    if (!mod->cfg_storage) {
        mod->cfg_storage = nv_checked_calloc(1u, sizeof(struct nv_cfg_storage_private));
        if (mod->cfg_storage) {
            struct nv_cfg_storage_private *priv = nv_cfg_priv(mod);
            priv->view.constants_overflow_count = NVMTL_AIR_SEM_SCALABLE_CONST_OVERFLOW;
            priv->view.constants_overflow = priv->constants_overflow_storage;
            priv->view.values_overflow_count = NVMTL_AIR_SEM_SCALABLE_VALUE_OVERFLOW;
            priv->view.values_overflow = priv->values_overflow_storage;
            priv->view.dconst_overflow_count = NVMTL_AIR_SEM_DCONST_OVERFLOW;
            priv->view.dconst_overflow = priv->dconst_overflow_storage;
            priv->view.md_node_operand_pool_count = 0u;
            priv->view.md_node_operand_pool = priv->md_node_pool;
            priv->view.extra_operand_count =
                NVMTL_AIR_SEM_MAX_SCALABLE_EXTRA_OPERANDS;
            priv->view.extra_operands = priv->extra_operands;
            priv->view.function_names = priv->function_names;
            priv->view.inst_overflow_pool = priv->overflow;
            priv->view.inst_overflow_count = NVMTL_AIR_SEM_MAX_SCALABLE_INST_POOL;
            memcpy(priv->overflow, mod->inst_overflow_pool,
                   sizeof mod->inst_overflow_pool);
        }
    }
    return mod->cfg_storage != NULL;
}

static const nvmtl_air_sem_const_t *nv_sem_const_at(
    const nvmtl_air_sem_module_t *mod, uint32_t index)
{
    if (!mod) return NULL;
    if (index < NVMTL_AIR_SEM_MAX_CONSTANTS) return &mod->constants[index];
    if (!mod->cfg_storage ||
        index - NVMTL_AIR_SEM_MAX_CONSTANTS >= NVMTL_AIR_SEM_SCALABLE_CONST_OVERFLOW)
        return NULL;
    return &mod->cfg_storage->constants_overflow[index - NVMTL_AIR_SEM_MAX_CONSTANTS];
}

static nvmtl_air_sem_const_t *nv_sem_const_mut(nv_sem_state_t *sem, uint32_t index)
{
    if (!sem) return NULL;
    if (index < NVMTL_AIR_SEM_MAX_CONSTANTS) return &sem->mod.constants[index];
    if (!sem->mod.cfg_storage ||
        index - NVMTL_AIR_SEM_MAX_CONSTANTS >= NVMTL_AIR_SEM_SCALABLE_CONST_OVERFLOW)
        return NULL;
    return &sem->mod.cfg_storage->constants_overflow[index - NVMTL_AIR_SEM_MAX_CONSTANTS];
}

static const nvmtl_air_sem_value_t *nv_sem_mod_value(
    const nvmtl_air_sem_module_t *mod, uint32_t id)
{
    if (!mod) return NULL;
    if (id < NVMTL_AIR_SEM_MAX_VALUES) return &mod->values[id];
    if (!mod->cfg_storage ||
        id - NVMTL_AIR_SEM_MAX_VALUES >= NVMTL_AIR_SEM_SCALABLE_VALUE_OVERFLOW)
        return NULL;
    return &mod->cfg_storage->values_overflow[id - NVMTL_AIR_SEM_MAX_VALUES];
}

static nvmtl_air_sem_inst_t *nv_sem_overflow(nvmtl_air_sem_module_t *mod)
{
    return mod->cfg_storage ? nv_cfg_priv(mod)->overflow : mod->inst_overflow_pool;
}

static const nvmtl_air_sem_inst_t *nv_sem_fn_inst(
    const nvmtl_air_sem_module_t *mod, const nvmtl_air_sem_function_t *fn,
    uint32_t idx)
{
    if (!mod || !fn || idx >= fn->inst_count) return NULL;
    if (idx < NVMTL_AIR_SEM_MAX_INSTRS) return &fn->insts[idx];
    const uint32_t extra = idx - NVMTL_AIR_SEM_MAX_INSTRS;
    if (extra >= fn->overflow_inst_count ||
        fn->overflow_inst_offset > mod->inst_overflow_count ||
        extra >= mod->inst_overflow_count - fn->overflow_inst_offset)
        return NULL;
    const nvmtl_air_sem_inst_t *pool = mod->cfg_storage ?
        nv_cfg_priv(mod)->overflow : mod->inst_overflow_pool;
    return &pool[fn->overflow_inst_offset + extra];
}

static nvmtl_air_sem_inst_t *nv_sem_fn_inst_mut(nvmtl_air_sem_module_t *mod,
                                               nvmtl_air_sem_function_t *fn,
                                               uint32_t idx)
{
    if (!mod || !fn || idx >= fn->inst_count) return NULL;
    if (idx < NVMTL_AIR_SEM_MAX_INSTRS) return &fn->insts[idx];
    const uint32_t extra = idx - NVMTL_AIR_SEM_MAX_INSTRS;
    if (extra >= fn->overflow_inst_count ||
        fn->overflow_inst_offset > mod->inst_overflow_count ||
        extra >= mod->inst_overflow_count - fn->overflow_inst_offset)
        return NULL;
    nvmtl_air_sem_inst_t *pool = mod->cfg_storage
        ? nv_cfg_priv(mod)->overflow : mod->inst_overflow_pool;
    return &pool[fn->overflow_inst_offset + extra];
}

/* Track G20-A: resolve a full instruction operand vector into the inline
 * four-slot array plus the bounded SCALABLE_CFG extra-operand side pool.
 * `align` holds the side-pool offset when more than four operands are present
 * (GEP/CALL never carry an alignment of their own). Returns 0 on success,
 * -1 for a non-scalable over-wide instruction, -2 for a full pool, -3 for
 * out of memory. */
static int nv_sem_inst_set_operands(nv_sem_state_t *sem,
                                    nvmtl_air_sem_inst_t *in,
                                    const nvmtl_air_sem_value_t *ops,
                                    uint32_t total)
{
    in->operand_count = total;
    in->align = 0u;
    if (total <= NVMTL_AIR_SEM_MAX_INST_OPERANDS) {
        for (uint32_t i = 0u; i < total; i++) in->operands[i] = ops[i];
        return 0;
    }
    if (!sem->mod.scalable_cfg) return -1;
    if (!sem->mod.cfg_storage && !nv_sem_ensure_cfg_storage(&sem->mod))
        return -3;
    struct nv_cfg_storage_private *priv = nv_cfg_priv(&sem->mod);
    const uint32_t extra = total - NVMTL_AIR_SEM_MAX_INST_OPERANDS;
    if (priv->extra_operand_used > NVMTL_AIR_SEM_MAX_SCALABLE_EXTRA_OPERANDS ||
        extra > NVMTL_AIR_SEM_MAX_SCALABLE_EXTRA_OPERANDS -
                    priv->extra_operand_used)
        return -2;
    const uint32_t off = priv->extra_operand_used;
    for (uint32_t i = 0u; i < NVMTL_AIR_SEM_MAX_INST_OPERANDS; i++)
        in->operands[i] = ops[i];
    for (uint32_t i = 0u; i < extra; i++)
        priv->extra_operands[off + i] = ops[NVMTL_AIR_SEM_MAX_INST_OPERANDS + i];
    priv->extra_operand_used += extra;
    in->align = off;
    return 0;
}

/* Track G20-D2: mutable companion of nullarc_sem_inst_operand(). Instructions
 * with more than four operands (wide GEPs and multi-argument CALLs) keep the
 * side-pool offset in `align`; writes resolve through the SCALABLE_CFG
 * extra-operand pool exactly like reads. */
static int nv_sem_inst_operand_set(nvmtl_air_sem_module_t *mod,
                                   nvmtl_air_sem_inst_t *in,
                                   uint32_t index, nvmtl_air_sem_value_t value)
{
    if (!mod || !in || index >= in->operand_count) return 0;
    if (index < NVMTL_AIR_SEM_MAX_INST_OPERANDS) {
        in->operands[index] = value;
        return 1;
    }
    struct nvmtl_air_sem_cfg_storage *st = mod->cfg_storage;
    if (!st || !st->extra_operands) return 0;
    const uint32_t rel = index - NVMTL_AIR_SEM_MAX_INST_OPERANDS;
    if (in->align > st->extra_operand_count ||
        rel >= st->extra_operand_count - in->align)
        return 0;
    st->extra_operands[in->align + rel] = value;
    return 1;
}

/* Item 361: compile-time budget/resource/overflow invariants.  The module
 * value table is the explicit sum of its four independently bounded
 * producers; every append checks one of those producer caps as well as the
 * shared table cap via nv_sem_value_room(). */
_Static_assert(NVMTL_AIR_SEM_MAX_VALUES ==
                   NVMTL_AIR_SEM_MAX_GLOBALS +
                   NVMTL_AIR_SEM_MAX_FUNCTION_DEFS +
                   NVMTL_AIR_SEM_MAX_FUNCTION_DECLS +
                   NVMTL_AIR_SEM_MAX_CONSTANTS,
               "module value budget must equal the sum of bounded producers");
_Static_assert(NVMTL_AIR_SEM_MAX_VALUES > 256u,
               "item361 value budget must cover the measured 325-value peak");
_Static_assert(NVMTL_AIR_SEM_MAX_VALUES <= UINT32_MAX - 1u,
               "value ids plus the 1-based initializer encoding must fit uint32");
_Static_assert((size_t)NVMTL_AIR_SEM_MAX_VALUES <=
                   SIZE_MAX / sizeof(nvmtl_air_sem_value_t),
               "value-table byte size must not overflow size_t");
_Static_assert(sizeof(nvmtl_air_sem_module_t) <= NVMTL_AIR_SEM_MAX_MODULE_BYTES,
               "public module table exceeds the merged resource ceiling");
/* Item 366: Item 363's shared metadata tables (1024 entries, 128-byte
 * MDString buffers, 2048 attachment pairs) raise the public module layout
 * from the Item 364 995,384-byte layout to 1,231,944 bytes; the explicit
 * merged ceiling is 1280 KiB (see decode.h).  The decoder's private state
 * additionally owns the bounded Item 362 constants work table (384 x 608-byte
 * values + 64 pending entries) and the explicit declaration/definition/
 * attribute tables (each compile-time bounded).  Keep the compositional
 * ceiling; the Item 364 1 MiB layout is not claimed ABI-compatible. */
_Static_assert(sizeof(nv_sem_state_t) <=
                   NVMTL_AIR_SEM_MAX_MODULE_BYTES +
                   sizeof(nv_dconst_t) + 64u * 1024u,
               "decoder state exceeds module + bounded constants/scratch ceiling");
_Static_assert(sizeof(((nv_sem_state_t *)0)->func_decls) /
                       sizeof(nv_func_decl_t) ==
                   NVMTL_AIR_SEM_MAX_FUNCTION_DECLS,
               "declaration table must match its explicit budget");
_Static_assert(sizeof(((nv_sem_state_t *)0)->func_defs) /
                       sizeof(nv_func_def_t) ==
                   NVMTL_AIR_SEM_MAX_FUNCTION_DEFS,
               "definition table must match its explicit budget");
_Static_assert(NVMTL_AIR_SEM_MAX_FUNC_CONSTANTS <=
                   NVMTL_AIR_SEM_MAX_CONSTANTS,
               "legacy function constant budget must fit the unified table");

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
    /* Bounded byte payload for MODULE_CODE_DATALAYOUT only. */
    int      has_text;
    uint32_t text_len;
    char     text[NVMTL_AIR_DECODE_MAX_DATALAYOUT_BYTES + 1u];
} nv_record_t;

/* Overflow-safe shared value-table room check (no arithmetic wrap before the
 * bound comparison). */
static int nv_sem_value_room(const nv_sem_state_t *sem, uint64_t add)
{
    uint32_t cap;
    if (sem->mod.scalable_cfg) {
        if (sem->in_function) {
            const uint32_t base = sem->module_value_count > NVMTL_AIR_SEM_MAX_VALUES
                ? sem->module_value_count : NVMTL_AIR_SEM_MAX_VALUES;
            cap = base + NVMTL_AIR_SEM_MAX_SCALABLE_INSTRS;
        } else {
            cap = NVMTL_AIR_SEM_MAX_SCALABLE_VALUES;
        }
    } else {
        cap = NVMTL_AIR_SEM_MAX_VALUES +
            (sem->in_function && sem->local_value_overflow ? NVMTL_AIR_SEM_MAX_SCALABLE_INSTRS : 0u);
    }
    return add <= cap && sem->mod.value_count <= cap - add;
}

static nvmtl_air_sem_value_t *nv_sem_value(nv_sem_state_t *sem, uint32_t id)
{
    if (id < NVMTL_AIR_SEM_MAX_VALUES) return &sem->mod.values[id];
    if (sem->mod.scalable_cfg && sem->mod.cfg_storage &&
        (!sem->in_function || sem->module_value_count > NVMTL_AIR_SEM_MAX_VALUES) &&
        id - NVMTL_AIR_SEM_MAX_VALUES < NVMTL_AIR_SEM_SCALABLE_VALUE_OVERFLOW)
        return &sem->mod.cfg_storage->values_overflow[id - NVMTL_AIR_SEM_MAX_VALUES];
    return &sem->local_value_overflow[id - NVMTL_AIR_SEM_MAX_VALUES];
}

/* Item 354: the function whose body is currently being decoded.  Only called
 * while sem->in_function is set (bound by nv_sem_enter_block to the next
 * definition in order). */
static nvmtl_air_sem_function_t *nv_sem_current_fn(nv_sem_state_t *sem)
{
    return &sem->mod.functions[sem->current_func];
}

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

static uint32_t nv_record_operand_limit(const nv_state_t *s, const nv_ctx_t *ctx,
                                        uint32_t code)
{
    if (s && s->sem && ctx) {
        if (ctx->block_id == NV_BLOCK_FUNCTION &&
            (code == NV_FUNC_CODE_INST_SWITCH ||
             code == NV_FUNC_CODE_INST_PHI ||
             code == NV_FUNC_CODE_INST_GEP ||
             code == NV_FUNC_CODE_INST_CALL) &&
            s->sem->mod.scalable_cfg)
            return NVMTL_AIR_SEM_MAX_SCALABLE_RECORD_OPERANDS;
        if (ctx->block_id == NV_BLOCK_PARAMATTR_GROUP)
            return NVMTL_AIR_SEM_MAX_ATTR_RECORD_OPERANDS;
        /* Item 365: only block 15 METADATA_INDEX (record 39) carries a
         * measured ARRAY payload wider than the generic 64-operand cap. Every
         * other record keeps NVMTL_AIR_DECODE_MAX_RECORD_OPERANDS. */
        if (ctx->block_id == NV_BLOCK_METADATA &&
            code == NV_MD_CODE_INDEX && !s->sem->in_function)
            return NVMTL_AIR_SEM_MAX_MD_INDEX_ENTRIES;
        /* Item 367 / 372 / 374: only a METADATA_NODE inside the validated
         * module-level record 38/39 index run may exceed the generic
         * 64-operand reader cap; Item 374 raises this scoped bound from the
         * 68 single-definition budget to the empirically reached, legal
         * 255-operand large-node bound. Legacy non-indexed blocks keep the
         * generic cap, and every other record is unchanged. */
        if (ctx->block_id == NV_BLOCK_METADATA &&
            code == NV_MD_CODE_NODE && !s->sem->in_function &&
            s->sem->md_index_active)
            return NVMTL_AIR_SEM_MAX_MD_NODE_OPERANDS_LARGE;
    }
    return NVMTL_AIR_DECODE_MAX_RECORD_OPERANDS;
}

/* Item 2X: bounded byte reader for MODULE_CODE_DATALAYOUT (block 8 record 3)
 * only. Real AIR records carry the target layout as 215 inline ASCII operand
 * bytes, which exceeds the generic 64-operand cap; all other records keep
 * that cap. Per-record and cumulative byte budgets are fixed and checked
 * before reading, every byte must be printable ASCII, and no ABI meaning is
 * inferred while reading. */
static int nv_is_datalayout_record(const nv_state_t *s, const nv_ctx_t *ctx,
                                   uint32_t code)
{
    return s && s->sem && ctx && ctx->block_id == NV_BLOCK_MODULE &&
           code == NV_MODULE_CODE_DATALAYOUT;
}

static int nv_dl_check_reserve(const nv_state_t *s, uint32_t used,
                               uint64_t add)
{
    if (!s || !s->sem) return NVMTL_AIR_DECODE_ERR_MALFORMED;
    const uint32_t total = s->sem->datalayout_bytes_total;
    if (used > NVMTL_AIR_DECODE_MAX_DATALAYOUT_BYTES ||
        add > (uint64_t)(NVMTL_AIR_DECODE_MAX_DATALAYOUT_BYTES - used))
        return NVMTL_AIR_DECODE_ERR_RECORD_LIMIT;
    if (total > NVMTL_AIR_DECODE_MAX_DATALAYOUT_TOTAL ||
        add > (uint64_t)(NVMTL_AIR_DECODE_MAX_DATALAYOUT_TOTAL - total))
        return NVMTL_AIR_DECODE_ERR_RECORD_LIMIT;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_dl_append_byte(nv_state_t *s, nv_record_t *rec, uint64_t raw)
{
    if (raw < 0x20u || raw > 0x7eu)
        return NVMTL_AIR_DECODE_ERR_MALFORMED;
    if (rec->text_len >= NVMTL_AIR_DECODE_MAX_DATALAYOUT_BYTES ||
        s->sem->datalayout_bytes_total >= NVMTL_AIR_DECODE_MAX_DATALAYOUT_TOTAL)
        return NVMTL_AIR_DECODE_ERR_RECORD_LIMIT;
    rec->text[rec->text_len++] = (char)raw;
    s->sem->datalayout_bytes_total++;
    rec->text[rec->text_len] = 0;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_decode_datalayout_unabbrev(nv_state_t *s, nv_record_t *rec,
                                         uint64_t nops, nv_reader_t *r)
{
    rec->has_text = 1;
    rec->text_len = 0;
    rec->text[0] = 0;
    int rc = nv_dl_check_reserve(s, 0u, nops);
    if (rc) return rc;
    for (uint64_t i = 0; i < nops; i++) {
        uint64_t v = 0;
        rc = nv_rd_vbr(r, 6u, &v);
        if (rc) return rc;
        rc = nv_dl_append_byte(s, rec, v);
        if (rc) return rc;
    }
    return NVMTL_AIR_DECODE_OK;
}

static int nv_decode_datalayout_abbrev(nv_state_t *s, nv_record_t *rec,
                                       const nv_abbrev_t *ab, nv_reader_t *r)
{
    rec->has_text = 1;
    rec->text_len = 0;
    rec->text[0] = 0;
    int rc = nv_dl_check_reserve(s, 0u, ab->field_count - 1u);
    if (rc) return rc;
    for (uint32_t i = 1u; i < ab->field_count; i++) {
        uint64_t v = 0;
        rc = nv_decode_scalar(r, &ab->fields[i], &v);
        if (rc) return rc;
        rc = nv_dl_append_byte(s, rec, v);
        if (rc) return rc;
    }
    if (ab->payload_kind == NV_PAYLOAD_NONE) return NVMTL_AIR_DECODE_OK;
    if (ab->payload_kind != NV_PAYLOAD_ARRAY)
        return NVMTL_AIR_DECODE_ERR_MALFORMED;
    uint64_t len64 = 0;
    rc = nv_rd_vbr(r, 6u, &len64);
    if (rc) return rc;
    rc = nv_dl_check_reserve(s, rec->text_len, len64);
    if (rc) return rc;
    for (uint64_t i = 0; i < len64; i++) {
        uint64_t v = 0;
        rc = nv_decode_scalar(r, &ab->payload_elem, &v);
        if (rc) return rc;
        rc = nv_dl_append_byte(s, rec, v);
        if (rc) return rc;
    }
    return NVMTL_AIR_DECODE_OK;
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
    if (nv_is_datalayout_record(s, ctx, rec->code))
        return nv_decode_datalayout_unabbrev(s, rec, nops64, r);
    if (nops64 > nv_record_operand_limit(s, ctx, rec->code))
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
    if (nv_is_datalayout_record(s, ctx, rec->code))
        return nv_decode_datalayout_abbrev(s, rec, ab, r);
    const uint32_t max_ops = nv_record_operand_limit(s, ctx, rec->code);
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

/* Item 2X: structural validation for the bounded MODULE_CODE_DATALAYOUT text.
 * This checks the measured LLVM data-layout grammar for well-formedness and
 * contradictory/duplicate specifications, without resolving or inventing any
 * target ABI property. The string is emitted verbatim afterwards. */
#define NV_DL_MAX_KEYS 64u

static int nv_dl_parse_uint(const char **pp, const char *end, uint32_t *out)
{
    const char *p = *pp;
    if (p >= end || *p < '0' || *p > '9')
        return NVMTL_AIR_DECODE_ERR_MALFORMED;
    uint32_t v = 0;
    while (p < end && *p >= '0' && *p <= '9') {
        const uint32_t digit = (uint32_t)(*p - '0');
        if (v > (UINT32_MAX - digit) / 10u)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        v = v * 10u + digit;
        p++;
    }
    *pp = p;
    *out = v;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_dl_add_key(uint32_t *keys, uint32_t *count, uint32_t key)
{
    for (uint32_t i = 0; i < *count; i++) {
        if (keys[i] == key)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
    }
    if (*count >= NV_DL_MAX_KEYS)
        return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    keys[(*count)++] = key;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_validate_datalayout_text(const char *text, size_t len)
{
    if (len == 0u)
        return NVMTL_AIR_DECODE_OK;
    uint32_t int_keys[NV_DL_MAX_KEYS], float_keys[NV_DL_MAX_KEYS];
    uint32_t vec_keys[NV_DL_MAX_KEYS], agg_keys[NV_DL_MAX_KEYS];
    uint32_t ptr_keys[NV_DL_MAX_KEYS];
    uint32_t n_int = 0u, n_float = 0u, n_vec = 0u, n_agg = 0u, n_ptr = 0u;
    int endian_seen = 0, stack_seen = 0, native_seen = 0;
    int mangling_seen = 0, function_pointer_seen = 0;
    size_t pos = 0u;
    while (pos < len) {
        const size_t cstart = pos;
        while (pos < len && text[pos] != '-') pos++;
        const size_t clen = pos - cstart;
        if (clen == 0u)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        const char *c = text + cstart;
        const char *ce = c + clen;
        const char *p = c;
        const char tag = *p++;
        if (tag == 'e' || tag == 'E') {
            if (clen != 1u || endian_seen)
                return NVMTL_AIR_DECODE_ERR_MALFORMED;
            endian_seen = 1;
        } else if (tag == 'm') {
            if (mangling_seen || (clen != 3u && clen != 4u) ||
                p >= ce || *p++ != ':' || p >= ce ||
                (*p != 'e' && *p != 'o' && *p != 'w'))
                return NVMTL_AIR_DECODE_ERR_MALFORMED;
            p++;
            if (p != ce) return NVMTL_AIR_DECODE_ERR_MALFORMED;
            mangling_seen = 1;
        } else if (tag == 'F') {
            uint32_t v = 0u;
            if (function_pointer_seen || p >= ce || *p++ != 'n' ||
                nv_dl_parse_uint(&p, ce, &v) != NVMTL_AIR_DECODE_OK ||
                p != ce || v == 0u)
                return NVMTL_AIR_DECODE_ERR_MALFORMED;
            function_pointer_seen = 1;
        } else if (tag == 'S') {
            uint32_t v = 0u;
            if (stack_seen)
                return NVMTL_AIR_DECODE_ERR_MALFORMED;
            int rc = nv_dl_parse_uint(&p, ce, &v);
            if (rc || p != ce || v == 0u)
                return rc ? rc : NVMTL_AIR_DECODE_ERR_MALFORMED;
            stack_seen = 1;
        } else if (tag == 'p') {
            uint32_t as = 0u, sz = 0u, abi = 0u, pref = 0u;
            if (p < ce && *p != ':') {
                int rc = nv_dl_parse_uint(&p, ce, &as);
                if (rc) return rc;
            }
            if (p >= ce || *p != ':') return NVMTL_AIR_DECODE_ERR_MALFORMED;
            p++;
            int rc = nv_dl_parse_uint(&p, ce, &sz);
            if (rc) return rc;
            if (p >= ce || *p != ':') return NVMTL_AIR_DECODE_ERR_MALFORMED;
            p++;
            rc = nv_dl_parse_uint(&p, ce, &abi);
            if (rc) return rc;
            pref = abi;
            if (p < ce) {
                if (*p != ':') return NVMTL_AIR_DECODE_ERR_MALFORMED;
                p++;
                rc = nv_dl_parse_uint(&p, ce, &pref);
                if (rc) return rc;
            }
            if (p != ce || sz == 0u || abi == 0u || pref == 0u)
                return NVMTL_AIR_DECODE_ERR_MALFORMED;
            rc = nv_dl_add_key(ptr_keys, &n_ptr, as);
            if (rc) return rc;
        } else if (tag == 'i' || tag == 'f' || tag == 'v' || tag == 'a') {
            uint32_t sz = 0u, abi = 0u, pref = 0u;
            int rc = nv_dl_parse_uint(&p, ce, &sz);
            if (rc || sz == 0u)
                return rc ? rc : NVMTL_AIR_DECODE_ERR_MALFORMED;
            if (p >= ce || *p != ':') return NVMTL_AIR_DECODE_ERR_MALFORMED;
            p++;
            rc = nv_dl_parse_uint(&p, ce, &abi);
            if (rc || abi == 0u)
                return rc ? rc : NVMTL_AIR_DECODE_ERR_MALFORMED;
            if (p < ce) {
                if (*p != ':') return NVMTL_AIR_DECODE_ERR_MALFORMED;
                p++;
                rc = nv_dl_parse_uint(&p, ce, &pref);
                if (rc || pref == 0u)
                    return rc ? rc : NVMTL_AIR_DECODE_ERR_MALFORMED;
            }
            if (p != ce) return NVMTL_AIR_DECODE_ERR_MALFORMED;
            uint32_t *keys = int_keys;
            uint32_t *count = &n_int;
            if (tag == 'f') { keys = float_keys; count = &n_float; }
            else if (tag == 'v') { keys = vec_keys; count = &n_vec; }
            else if (tag == 'a') { keys = agg_keys; count = &n_agg; }
            rc = nv_dl_add_key(keys, count, sz);
            if (rc) return rc;
        } else if (tag == 'n') {
            if (p < ce && *p == 'i')
                return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
            if (native_seen)
                return NVMTL_AIR_DECODE_ERR_MALFORMED;
            uint32_t last = 0u;
            int first = 1;
            for (;;) {
                uint32_t v = 0u;
                int rc = nv_dl_parse_uint(&p, ce, &v);
                if (rc || v == 0u || (!first && v <= last))
                    return rc ? rc : NVMTL_AIR_DECODE_ERR_MALFORMED;
                last = v;
                first = 0;
                if (p == ce) break;
                if (*p != ':') return NVMTL_AIR_DECODE_ERR_MALFORMED;
                p++;
                if (p == ce) return NVMTL_AIR_DECODE_ERR_MALFORMED;
            }
            native_seen = 1;
        } else {
            return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        }
        if (pos < len) {
            pos++;
            if (pos >= len)
                return NVMTL_AIR_DECODE_ERR_MALFORMED;
        }
    }
    return NVMTL_AIR_DECODE_OK;
}

/* Item 339: known real-AIR type records outside the current flag subset are
 * parsed and shape-checked first, then reported at the first later semantic
 * consumer (or finalize) with the originating block-17 record coordinates.
 * This keeps real type tables auditable without silently accepting shapes the
 * current semantic subset cannot represent. Item 2W resolves the deferred
 * OPAQUE/HALF/METADATA declarations under their real constraints; Item 2X
 * resolves the zero-operand LABEL declaration as a strict non-value type.
 * Flag-gated FLOAT/VECTOR remain deferred fail-closed. */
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
    if (t->kind == NVMTL_AIR_SEM_TYPE_FLOAT || t->kind == NVMTL_AIR_SEM_TYPE_HALF)
        return t->float_bits;
    if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
        if (t->elem_type >= mod->type_count) return 0u;
        const nvmtl_air_sem_type_t *e = &mod->types[t->elem_type];
        uint32_t eb = 0u;
        if (e->kind == NVMTL_AIR_SEM_TYPE_INTEGER) eb = e->int_bits;
        else if (e->kind == NVMTL_AIR_SEM_TYPE_FLOAT || e->kind == NVMTL_AIR_SEM_TYPE_HALF)
            eb = e->float_bits;
        else return 0u;
        if (eb == 0u || t->elem_count == 0u ||
            t->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES)
            return 0u;
        return eb * t->elem_count;
    }
    if (t->kind == NVMTL_AIR_SEM_TYPE_STRUCT) {
        uint32_t sum = 0u;
        if (t->field_count == 0u || t->field_count > NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS)
            return 0u;
        for (uint32_t i = 0; i < t->field_count; i++) {
            const uint32_t fw = nv_sem_type_bit_width(mod, t->field_types[i]);
            if (fw == 0u || fw > UINT32_MAX - sum) return 0u;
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

/* Item 403: exact integer-width probe (1..64 bits) used by the bounded
 * TRUNC/LSHR/AND subsets so widths are preserved rather than coerced. */
static int nv_sem_type_int_bits(const nvmtl_air_sem_module_t *mod, uint32_t tid,
                                uint32_t *bits)
{
    if (tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    if (t->kind != NVMTL_AIR_SEM_TYPE_INTEGER || t->int_bits == 0u ||
        t->int_bits > 64u)
        return 0;
    if (bits) *bits = t->int_bits;
    return 1;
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

/* Item 384 (canonical Item 327): exactly one unpacked anonymous two-field
 * struct whose fields are both vec4f32. Named/packed/other shapes fail closed. */
static int nv_sem_type_is_struct2vec4f32(const nvmtl_air_sem_module_t *mod, uint32_t tid)
{
    if (tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    if (t->kind != NVMTL_AIR_SEM_TYPE_STRUCT ||
        t->field_count != NVMTL_AIR_SEM_STRUCT_INTERP_FIELDS ||
        t->is_named != 0u || t->is_packed != 0u)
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
        return v->index < mod->const_count ? (*nv_sem_const_at(mod, v->index)).type_id
                                           : UINT32_MAX;
    case NVMTL_AIR_SEM_VALUE_ARGUMENT:
        return v->index < fn->param_count ? fn->param_types[v->index] : UINT32_MAX;
    case NVMTL_AIR_SEM_VALUE_GLOBALVAR:
        return v->type_id;
    case NVMTL_AIR_SEM_VALUE_INSTRUCTION:
    { const nvmtl_air_sem_inst_t *in = nv_sem_fn_inst(mod, fn, v->index);
      return in ? in->type_id : UINT32_MAX; }
    default:
        return UINT32_MAX;
    }
}

static uint32_t nv_sem_mod_find_pointer_type(const nvmtl_air_sem_module_t *mod,
                                             uint32_t pointee, uint32_t addrspace);
static uint32_t nv_sem_value_type_id_ptr(const nvmtl_air_sem_module_t *mod,
                                         const nvmtl_air_sem_function_t *fn,
                                         const nvmtl_air_sem_value_t *v);

static int nv_sem_resolve_operand(nv_state_t *s, const nv_record_t *rec,
                                  uint64_t base, uint64_t rel, size_t bit_off,
                                  nvmtl_air_sem_value_t *out)
{
    nv_sem_state_t *sem = s->sem;
    const nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    if (rel == 0u || rel > base)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint32_t abs_id = (uint32_t)(base - rel);
    if (abs_id >= sem->mod.value_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const nvmtl_air_sem_value_t *v = nv_sem_value(sem, abs_id);
    if (v->kind == NVMTL_AIR_SEM_VALUE_NONE ||
        v->kind == NVMTL_AIR_SEM_VALUE_FUNCTION)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (v->kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR) {
        /* SCALABLE_CFG admits a validated global address as an SSA pointer
         * operand (for example select/call arguments); the legacy subset
         * keeps the pinned static-function-constant-only admission gate. */
        if ((!sem->static_fc_defined_call && !sem->mod.scalable_cfg) ||
            v->index >= sem->mod.global_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const nvmtl_air_sem_global_t *g = &sem->mod.globals[v->index];
        if (g->addrspace > NVMTL_AIR_SEM_MAX_GLOBAL_ADDRSPACE ||
            g->type_id >= sem->mod.type_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const uint32_t pt = nv_sem_mod_find_pointer_type(&sem->mod, g->type_id, g->addrspace);
        if (pt == NVMTL_AIR_SEM_NO_INDEX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        *out = *v;
        out->type_id = pt;
        return NVMTL_AIR_DECODE_OK;
    }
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

static uint32_t nv_sem_inst_limit(const nv_sem_state_t *sem);

static uint32_t nv_sem_block_limit(const nv_sem_state_t *sem)
{
    if (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_SCALABLE_CFG)
        return NVMTL_AIR_SEM_MAX_SCALABLE_BLOCKS;
    if (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT)
        return NVMTL_AIR_SEM_MAX_STATIC_BLOCKS;
    const uint32_t graphics = NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO |
                              NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI;
    return (sem->flags & graphics) == graphics
        ? NVMTL_AIR_SEM_MAX_EXT_BLOCKS : NVMTL_AIR_SEM_MAX_BLOCKS;
}

static int nv_sem_inst_append_raw(nv_state_t *s, nvmtl_air_sem_inst_t *inst)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    const uint32_t inst_cap = nv_sem_inst_limit(sem);
    if (fn->inst_count >= inst_cap) return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    if (sem->cfg_block_count == 0u ||
        sem->cfg_block_index >= sem->cfg_block_count)
        return NVMTL_AIR_DECODE_ERR_MALFORMED;
    if (!sem->cfg_inst_block || fn->inst_count >= sem->cfg_inst_capacity)
        return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    sem->cfg_inst_block[fn->inst_count] = sem->cfg_block_index;
    if (fn->inst_count < NVMTL_AIR_SEM_MAX_INSTRS) {
        fn->insts[fn->inst_count++] = *inst;
    } else {
        const uint32_t count = sem->mod.inst_overflow_count;
        if (count >= NVMTL_AIR_SEM_MAX_INST_OVERFLOW && !sem->mod.cfg_storage) {
            if (!sem->mod.scalable_cfg) return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
            if (!nv_sem_ensure_cfg_storage(&sem->mod)) return NVMTL_AIR_DECODE_ERR_NOMEM;
        }
        if (count >= NVMTL_AIR_SEM_MAX_SCALABLE_INST_POOL)
            return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
        if (fn->overflow_inst_count == 0u)
            fn->overflow_inst_offset = sem->mod.inst_overflow_count;
        if (fn->overflow_inst_offset + fn->overflow_inst_count !=
            sem->mod.inst_overflow_count) return NVMTL_AIR_DECODE_ERR_MALFORMED;
        nv_sem_overflow(&sem->mod)[sem->mod.inst_overflow_count++] = *inst;
        fn->overflow_inst_count++;
        fn->inst_count++;
    }
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_inst_append(nv_state_t *s, nvmtl_air_sem_inst_t *inst)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    const uint32_t inst_cap = nv_sem_inst_limit(sem);
    if (fn->inst_count >= inst_cap) return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    if (sem->cfg_block_count == 0u ||
        sem->cfg_block_index >= sem->cfg_block_count)
        return NVMTL_AIR_DECODE_ERR_MALFORMED;
    if (inst->kind != NVMTL_AIR_SEM_INST_STORE) {
        if (!nv_sem_value_room(sem, 1u))
            return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
        inst->value_id = sem->mod.value_count;
        nvmtl_air_sem_value_t v;
        memset(&v, 0, sizeof v);
        v.kind = NVMTL_AIR_SEM_VALUE_INSTRUCTION;
        v.type_id = inst->type_id;
        v.index = fn->inst_count;
        *nv_sem_value(sem, sem->mod.value_count++) = v;
    } else {
        inst->value_id = NVMTL_AIR_SEM_NO_INDEX;
    }
    return nv_sem_inst_append_raw(s, inst);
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

/* Item 403: a node/constant operand must be an executable, exact-type
 * constant when it is a constant; UNDEF/POISON/CAST/aggregate constants have
 * no complete concrete expression in this subset and fail closed. */
static int nv_sem_operand_defined(const nvmtl_air_sem_module_t *mod,
                                  const nvmtl_air_sem_value_t *v)
{
    if (!v || v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT) return 1;
    if (v->index >= mod->const_count) return 0;
    const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, v->index);
    return c->executable && c->type_id == v->type_id;
}

static int nv_sem_type_is_f32_value(const nvmtl_air_sem_module_t *mod, uint32_t tid)
{
    if (tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
        if (t->elem_count == 0u || t->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES ||
            t->elem_type >= mod->type_count)
            return 0;
        t = &mod->types[t->elem_type];
    }
    return t->kind == NVMTL_AIR_SEM_TYPE_FLOAT && t->float_bits == 32u;
}

/* Track G20-A: scalar/vector f16 or f32 operand probe (f16 only under
 * SCALABLE_CFG; legacy f32 behavior unchanged). */
static int nv_sem_type_is_fp_value(const nvmtl_air_sem_module_t *mod, uint32_t tid)
{
    if (tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
        if (t->elem_count == 0u || t->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES ||
            t->elem_type >= mod->type_count)
            return 0;
        t = &mod->types[t->elem_type];
    }
    if (t->kind == NVMTL_AIR_SEM_TYPE_FLOAT && t->float_bits == 32u) return 1;
    return mod->scalable_cfg && t->kind == NVMTL_AIR_SEM_TYPE_HALF &&
           t->float_bits == 16u;
}

/* Track G20-A: scalar or <=4-lane vector integer shape probe. */
static int nv_sem_type_int_shape(const nvmtl_air_sem_module_t *mod, uint32_t tid)
{
    if (tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
        if (t->elem_count == 0u || t->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES ||
            t->elem_type >= mod->type_count)
            return 0;
        t = &mod->types[t->elem_type];
    }
    return t->kind == NVMTL_AIR_SEM_TYPE_INTEGER && t->int_bits >= 1u &&
           t->int_bits <= 64u;
}

static int nv_sem_type_is_packed_varyings(const nvmtl_air_sem_module_t *mod,
                                          uint32_t tid)
{
    if (tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    if (t->kind != NVMTL_AIR_SEM_TYPE_STRUCT || !t->is_packed || t->is_named ||
        t->field_count < 2u || t->field_count > 3u)
        return 0;
    for (uint32_t i = 0; i < t->field_count; i++) {
        const uint32_t field = t->field_types[i];
        if (!nv_sem_type_is_f32_value(mod, field))
            return 0;
    }
    return 1;
}

static int nv_sem_type_is_packed_vertex_output(const nvmtl_air_sem_module_t *mod,
                                                uint32_t tid)
{
    if (tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    if (t->kind != NVMTL_AIR_SEM_TYPE_STRUCT || !t->is_packed || t->is_named ||
        t->field_count == 0u || t->field_count > 16u)
        return 0;
    for (uint32_t i = 0; i < t->field_count; i++) {
        uint32_t field = t->field_types[i];
        if (field >= mod->type_count) return 0;
        const nvmtl_air_sem_type_t *f = &mod->types[field];
        if (f->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
            if (f->elem_count == 0u || f->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES ||
                f->elem_type >= mod->type_count)
                return 0;
            field = f->elem_type;
            f = &mod->types[field];
        }
        if (!nv_sem_type_int_bits(mod, field, NULL) &&
            !(f->kind == NVMTL_AIR_SEM_TYPE_FLOAT && f->float_bits == 32u) &&
            !(f->kind == NVMTL_AIR_SEM_TYPE_HALF && f->float_bits == 16u))
            return 0;
    }
    return 1;
}

static int nv_sem_is_scalable_vertex_output(const nv_sem_state_t *sem, uint32_t tid)
{
    const nvmtl_air_sem_module_t *mod = &sem->mod;
    const nvmtl_air_sem_function_t *fn = &mod->functions[sem->current_func];
    if (!mod->scalable_cfg || fn->block_count == 0u || fn->ret_type != tid ||
        sem->named_stage != NVMTL_AIR_SEM_STAGE_VERTEX ||
        sem->named_ref >= mod->md_count)
        return 0;
    const nvmtl_air_sem_md_t *entry = &mod->metadata[sem->named_ref];
    if (entry->kind != NVMTL_AIR_SEM_MD_NODE || entry->operand_count != 3u ||
        entry->operands[0] < 0 || (uint32_t)entry->operands[0] >= mod->md_count)
        return 0;
    const nvmtl_air_sem_md_t *fn_md = &mod->metadata[entry->operands[0]];
    return fn_md->kind == NVMTL_AIR_SEM_MD_VALUE && fn_md->value_id == fn->value_id &&
           nv_sem_type_is_packed_vertex_output(mod, tid);
}

static const char *nv_sem_fbinop_name(uint64_t opcode)
{
    switch (opcode) {
    case NV_BINOP_ADD: return "fadd";
    case NV_BINOP_SUB: return "fsub";
    case NV_BINOP_MUL: return "fmul";
    case NV_BINOP_FDIV: return "fdiv";
    default: return NULL;
    }
}

/* The legacy bitstream uses bit 0 for unsafe algebra and bits 1..7 for
 * individual fast-math flags. Preserve strict and fully-fast arithmetic. */
#define NV_FAST_MATH_FLAGS 254u

/* Track G20-A: under SCALABLE_CFG accept any standard fast-math bit subset
 * (bits 0..7) for FP instructions; legacy strictness keeps 0/254 only. */
static int nv_sem_fmf_ok(const nvmtl_air_sem_module_t *mod, uint64_t flags)
{
    if (flags == 0u || flags == NV_FAST_MATH_FLAGS) return 1;
    return mod->scalable_cfg && (flags & ~UINT64_C(0xFF)) == 0u;
}

static int nv_sem_inst_fbinop(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    const nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    if (fn->has_return || (rec->count != 3u && rec->count != 4u) ||
        rec->payload_kind != NV_PAYLOAD_NONE)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t flags = rec->count == 4u ? rec->ops[3] : 0u;
    if (!nv_sem_fbinop_name(rec->ops[2]) || !nv_sem_fmf_ok(&sem->mod, flags))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);

    nvmtl_air_sem_inst_t in = {0};
    in.kind = NVMTL_AIR_SEM_INST_FBINOP;
    in.operand_count = 2u;
    in.opcode = (uint32_t)rec->ops[2];
    in.flags = (uint32_t)flags;
    in.elem_type_id = NVMTL_AIR_SEM_NO_INDEX;
    for (uint32_t i = 0; i < in.operand_count; i++) {
        int rc = nv_sem_resolve_operand(s, rec, sem->mod.value_count,
                                        rec->ops[i], bit_off, &in.operands[i]);
        if (rc) return rc;
        if (!nv_sem_operand_defined(&sem->mod, &in.operands[i]))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    in.type_id = nv_sem_value_type_id(&sem->mod, fn, &in.operands[0]);
    if (!nv_sem_type_is_fp_value(&sem->mod, in.type_id) ||
        nv_sem_value_type_id(&sem->mod, fn, &in.operands[1]) != in.type_id)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    int rc = nv_sem_inst_append(s, &in);
    return rc ? nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off) : rc;
}

/* Item 403: a logical right shift is admitted only when its shift amount is a
 * proven executable static integer constant of the same exact integer type
 * and in the defined range 0..width-1. Dynamic or out-of-range shifts (which
 * have poison/undefined semantics) and undefined/poison/CAST constants fail
 * closed; return 1 for accepted, 0 for unsupported dynamic/poison semantics,
 * -1 for an invalid/out-of-range reference. */
static int nv_sem_lshr_shift(const nvmtl_air_sem_module_t *mod,
                             const nvmtl_air_sem_value_t *v, uint32_t width)
{
    if (!v || v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT) return 0;
    if (v->index >= mod->const_count) return -1;
    const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, v->index);
    if (v->type_id != c->type_id || c->type_id >= mod->type_count) return -1;
    const nvmtl_air_sem_type_t *t = &mod->types[c->type_id];
    if (t->kind != NVMTL_AIR_SEM_TYPE_INTEGER || t->int_bits != width)
        return -1;
    if (!c->executable) return -1;
    uint64_t shift;
    if (c->kind == NVMTL_AIR_SEM_CONST_NULL) {
        if (c->bits != 0u) return -1;
        shift = 0u;
    } else if (c->kind == NVMTL_AIR_SEM_CONST_INTEGER) {
        if (c->signed_value < 0) return -1;
        shift = (uint64_t)c->signed_value;
    } else {
        return -1;
    }
    if (shift >= (uint64_t)width) return -1;
    return 1;
}

static uint32_t nv_sem_bitwise_kind(const nv_sem_state_t *sem, uint64_t opcode)
{
    if (opcode == NV_BINOP_AND) return NVMTL_AIR_SEM_INST_AND;
    if (opcode == NV_BINOP_LSHR) return NVMTL_AIR_SEM_INST_LSHR;
    if (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT) {
        if (opcode == NV_BINOP_OR) return NVMTL_AIR_SEM_INST_OR;
        if (opcode == NV_BINOP_XOR) return NVMTL_AIR_SEM_INST_XOR;
    }
    return NVMTL_AIR_SEM_INST_UNKNOWN;
}

static int nv_sem_is_static_init(const nv_sem_state_t *sem,
                                 const nvmtl_air_sem_function_t *fn);

static int nv_sem_inst_binop(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    if (fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->count != 3u && rec->count != 4u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t opcode = rec->ops[2];
    const uint32_t bitwise_kind = nv_sem_bitwise_kind(sem, opcode);
    if (bitwise_kind != NVMTL_AIR_SEM_INST_UNKNOWN) {
        /* Item 403 FLOAT_VECTOR-only bounded bitwise subset. Flags are not
         * representable here (e.g. lshr exact poison semantics), so any
         * extra operand/flags record is rejected fail-closed. */
        if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (rec->count != 3u)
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
        uint32_t lw = 0u, rw = 0u;
        if (!nv_sem_type_int_bits(&sem->mod, lt, &lw) ||
            !nv_sem_type_int_bits(&sem->mod, rt, &rw) || lw != rw)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (!nv_sem_operand_defined(&sem->mod, &lhs) ||
            !nv_sem_operand_defined(&sem->mod, &rhs))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (opcode == NV_BINOP_LSHR) {
            const int sres = nv_sem_lshr_shift(&sem->mod, &rhs, lw);
            if (sres < 0)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
            if (sres == 0)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
        }
        nvmtl_air_sem_inst_t inst;
        memset(&inst, 0, sizeof inst);
        inst.kind = bitwise_kind;
        inst.type_id = lt;
        inst.operand_count = 2u;
        inst.operands[0] = lhs;
        inst.operands[1] = rhs;
        inst.elem_type_id = NVMTL_AIR_SEM_NO_INDEX;
        rc = nv_sem_inst_append(s, &inst);
        if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
        return NVMTL_AIR_DECODE_OK;
    }
    if (nv_sem_is_static_init(sem, fn) &&
        (opcode == NV_BINOP_ADD || opcode == NV_BINOP_SUB ||
         opcode == NV_BINOP_MUL)) {
        /* Track G17: bounded integer arithmetic inside the static initializer
         * only. Wrap flags (nuw/nsw) are accepted and stripped because the
         * constructor evaluator folds modulo the exact declared bit width. */
        if (rec->payload_kind != NV_PAYLOAD_NONE)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const uint64_t raw_flags = rec->count == 4u ? rec->ops[3] : 0u;
        if (raw_flags & ~(uint64_t)(NV_BINOP_WIRE_FLAG_NUW |
                                    NV_BINOP_WIRE_FLAG_NSW))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const uint64_t sbase = (uint64_t)sem->mod.value_count;
        nvmtl_air_sem_value_t slhs, srhs;
        int src_rc = nv_sem_resolve_operand(s, rec, sbase, rec->ops[0],
                                            bit_off, &slhs);
        if (src_rc) return src_rc;
        src_rc = nv_sem_resolve_operand(s, rec, sbase, rec->ops[1],
                                        bit_off, &srhs);
        if (src_rc) return src_rc;
        const uint32_t slt = nv_sem_value_type_id(&sem->mod, fn, &slhs);
        const uint32_t srt = nv_sem_value_type_id(&sem->mod, fn, &srhs);
        uint32_t slw = 0u, srw = 0u;
        if (slt != srt ||
            !nv_sem_type_int_bits(&sem->mod, slt, &slw) ||
            !nv_sem_type_int_bits(&sem->mod, srt, &srw) || slw != srw)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (!nv_sem_operand_defined(&sem->mod, &slhs) ||
            !nv_sem_operand_defined(&sem->mod, &srhs))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        nvmtl_air_sem_inst_t sint;
        memset(&sint, 0, sizeof sint);
        sint.kind = opcode == NV_BINOP_ADD ? NVMTL_AIR_SEM_INST_ADD :
                    opcode == NV_BINOP_SUB ? NVMTL_AIR_SEM_INST_SUB
                                           : NVMTL_AIR_SEM_INST_MUL;
        sint.type_id = slt;
        sint.operand_count = 2u;
        sint.operands[0] = slhs;
        sint.operands[1] = srhs;
        sint.flags = 0u;
        sint.elem_type_id = NVMTL_AIR_SEM_NO_INDEX;
        src_rc = nv_sem_inst_append(s, &sint);
        if (src_rc)
            return nv_sem_fail(s, src_rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
        return NVMTL_AIR_DECODE_OK;
    }
    if (sem->mod.scalable_cfg &&
        (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT) != 0u &&
        (opcode == NV_BINOP_ADD || opcode == NV_BINOP_SUB ||
         opcode == NV_BINOP_MUL || opcode == NV_BINOP_SHL)) {
        /* Track G20-A: scalable scalar/vector integer arithmetic with
         * nuw/nsw-only wire flags; both operands must share the exact integer
         * type and be defined values. */
        if (rec->payload_kind != NV_PAYLOAD_NONE)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const uint64_t raw = rec->count == 4u ? rec->ops[3] : 0u;
        if (raw & ~(uint64_t)(NV_BINOP_WIRE_FLAG_NUW | NV_BINOP_WIRE_FLAG_NSW))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const uint64_t ibase = (uint64_t)sem->mod.value_count;
        nvmtl_air_sem_value_t ilhs, irhs;
        int irc = nv_sem_resolve_operand(s, rec, ibase, rec->ops[0], bit_off, &ilhs);
        if (irc) return irc;
        irc = nv_sem_resolve_operand(s, rec, ibase, rec->ops[1], bit_off, &irhs);
        if (irc) return irc;
        const uint32_t ilt = nv_sem_value_type_id(&sem->mod, fn, &ilhs);
        const uint32_t irt = nv_sem_value_type_id(&sem->mod, fn, &irhs);
        if (ilt != irt || !nv_sem_type_int_shape(&sem->mod, ilt) ||
            !nv_sem_operand_defined(&sem->mod, &ilhs) ||
            !nv_sem_operand_defined(&sem->mod, &irhs))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        nvmtl_air_sem_inst_t iinst;
        memset(&iinst, 0, sizeof iinst);
        iinst.kind = opcode == NV_BINOP_ADD ? NVMTL_AIR_SEM_INST_ADD :
                     opcode == NV_BINOP_SUB ? NVMTL_AIR_SEM_INST_SUB :
                     opcode == NV_BINOP_MUL ? NVMTL_AIR_SEM_INST_MUL
                                            : NVMTL_AIR_SEM_INST_SHL;
        iinst.type_id = ilt;
        iinst.operand_count = 2u;
        iinst.operands[0] = ilhs;
        iinst.operands[1] = irhs;
        iinst.flags = ((raw & NV_BINOP_WIRE_FLAG_NUW) ? NVMTL_AIR_SEM_INST_FLAG_NUW : 0u) |
                      ((raw & NV_BINOP_WIRE_FLAG_NSW) ? NVMTL_AIR_SEM_INST_FLAG_NSW : 0u);
        iinst.elem_type_id = NVMTL_AIR_SEM_NO_INDEX;
        irc = nv_sem_inst_append(s, &iinst);
        if (irc) return nv_sem_fail(s, irc, NV_BLOCK_FUNCTION, rec->code, bit_off);
        return NVMTL_AIR_DECODE_OK;
    }
    if (opcode != NV_BINOP_ADD &&
        !(opcode == NV_BINOP_MUL &&
          (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS)))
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
    inst.kind = opcode == NV_BINOP_MUL ? NVMTL_AIR_SEM_INST_MUL
                                       : NVMTL_AIR_SEM_INST_ADD;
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

/* Track G20-A: bounded unary fneg (FUNCTION_BLOCK record 56, wire layout
 * [op_rel, opcode=0, optional fast-math flags]) over scalar/vector f16/f32. */
static int nv_sem_inst_unop(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    if (fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->payload_kind != NV_PAYLOAD_NONE ||
        (rec->count != 2u && rec->count != 3u))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->ops[1] != 0u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    uint64_t fmf = 0u;
    if (rec->count == 3u) {
        fmf = rec->ops[2];
        if (!nv_sem_fmf_ok(&sem->mod, fmf))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    nvmtl_air_sem_value_t src;
    int rc = nv_sem_resolve_operand(s, rec, sem->mod.value_count, rec->ops[0],
                                    bit_off, &src);
    if (rc) return rc;
    const uint32_t st = nv_sem_value_type_id(&sem->mod, fn, &src);
    if (!nv_sem_type_is_fp_value(&sem->mod, st) ||
        !nv_sem_operand_defined(&sem->mod, &src))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    nvmtl_air_sem_inst_t inst;
    memset(&inst, 0, sizeof inst);
    inst.kind = NVMTL_AIR_SEM_INST_UNOP;
    inst.type_id = st;
    inst.operand_count = 1u;
    inst.operands[0] = src;
    inst.flags = (uint32_t)fmf;
    inst.elem_type_id = NVMTL_AIR_SEM_NO_INDEX;
    inst.opcode = 0u;
    rc = nv_sem_inst_append(s, &inst);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    return NVMTL_AIR_DECODE_OK;
}

/* Track G20-A: total bit width for scalar or vector numeric types accepted by
 * bounded CAST_BITCAST. Aggregates, pointers, functions and void fail. */
static int nv_sem_type_numeric_bits(const nvmtl_air_sem_module_t *mod,
                                    uint32_t tid, uint32_t *out_bits)
{
    if (tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    uint32_t lanes = 1u;
    if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
        if (t->elem_count == 0u || t->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES ||
            t->elem_type >= mod->type_count) return 0;
        lanes = t->elem_count;
        t = &mod->types[t->elem_type];
    }
    uint32_t width = 0u;
    if (t->kind == NVMTL_AIR_SEM_TYPE_INTEGER) {
        if (t->int_bits == 0u || t->int_bits > 64u) return 0;
        width = t->int_bits;
    } else if (t->kind == NVMTL_AIR_SEM_TYPE_FLOAT ||
               t->kind == NVMTL_AIR_SEM_TYPE_HALF) {
        if (t->float_bits != 16u && t->float_bits != 32u &&
            t->float_bits != 64u) return 0;
        width = t->float_bits;
    } else {
        return 0;
    }
    const uint64_t total = (uint64_t)lanes * (uint64_t)width;
    if (total == 0u || total > 64u * (uint64_t)NVMTL_AIR_SEM_MAX_VEC_LANES)
        return 0;
    if (out_bits) *out_bits = (uint32_t)total;
    return 1;
}

/* Track G20-A: scalar/vector float/half shape probe for fptrunc/fpext. */
static int nv_sem_type_fp_shape(const nvmtl_air_sem_module_t *mod, uint32_t tid,
                                uint32_t *bits, uint32_t *lanes)
{
    if (tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    uint32_t l = 1u;
    if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
        if (t->elem_count == 0u || t->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES ||
            t->elem_type >= mod->type_count)
            return 0;
        l = t->elem_count;
        t = &mod->types[t->elem_type];
    }
    if (t->kind == NVMTL_AIR_SEM_TYPE_FLOAT && t->float_bits == 32u) {
        *bits = 32u; *lanes = l; return 1;
    }
    if (t->kind == NVMTL_AIR_SEM_TYPE_HALF && t->float_bits == 16u) {
        *bits = 16u; *lanes = l; return 1;
    }
    return 0;
}

static int nv_sem_inst_cast(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    if (fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->count != 3u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t opcode = rec->ops[2];
    if (opcode == NVMTL_AIR_SEM_CAST_BITCAST) {
        /* Track G17: bounded CAST_BITCAST under SCALABLE_CFG. Only
         * same-bit-width numeric scalar/vector casts and same-address-space
         * pointer casts are admitted; every other shape fails closed. */
        if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_SCALABLE_CFG))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (rec->payload_kind != NV_PAYLOAD_NONE)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (rec->ops[1] >= sem->mod.type_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const uint32_t bdst = (uint32_t)rec->ops[1];
        const uint64_t bbase = (uint64_t)sem->mod.value_count;
        nvmtl_air_sem_value_t bsrc;
        int brc = nv_sem_resolve_operand(s, rec, bbase, rec->ops[0], bit_off, &bsrc);
        if (brc) return brc;
        const uint32_t bst = nv_sem_value_type_id(&sem->mod, fn, &bsrc);
        if (bst >= sem->mod.type_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const nvmtl_air_sem_type_t *bfrom = &sem->mod.types[bst];
        const nvmtl_air_sem_type_t *bto = &sem->mod.types[bdst];
        const int ptr_bitcast = bfrom->kind == NVMTL_AIR_SEM_TYPE_POINTER &&
                                bto->kind == NVMTL_AIR_SEM_TYPE_POINTER;
        if (ptr_bitcast) {
            if (bfrom->addrspace != bto->addrspace)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
            if (bsrc.kind == NVMTL_AIR_SEM_VALUE_CONSTANT) {
                if (bsrc.index >= sem->mod.const_count ||
                    (*nv_sem_const_at(&sem->mod, bsrc.index)).kind == NVMTL_AIR_SEM_CONST_UNDEF ||
                    (*nv_sem_const_at(&sem->mod, bsrc.index)).kind == NVMTL_AIR_SEM_CONST_POISON)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                       NV_BLOCK_FUNCTION, rec->code, bit_off);
            }
        } else {
            uint32_t sbits = 0u, dbits = 0u;
            if (!nv_sem_type_numeric_bits(&sem->mod, bst, &sbits) ||
                !nv_sem_type_numeric_bits(&sem->mod, bdst, &dbits) ||
                sbits != dbits ||
                !nv_sem_operand_defined(&sem->mod, &bsrc))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
        }
        nvmtl_air_sem_inst_t binst;
        memset(&binst, 0, sizeof binst);
        binst.kind = NVMTL_AIR_SEM_INST_CAST;
        binst.type_id = bdst;
        binst.operand_count = 1u;
        binst.operands[0] = bsrc;
        binst.opcode = NVMTL_AIR_SEM_CAST_BITCAST;
        binst.elem_type_id = NVMTL_AIR_SEM_NO_INDEX;
        brc = nv_sem_inst_append(s, &binst);
        if (brc) return nv_sem_fail(s, brc, NV_BLOCK_FUNCTION, rec->code, bit_off);
        return NVMTL_AIR_DECODE_OK;
    }
    if (opcode == NVMTL_AIR_SEM_CAST_FPTRUNC ||
        opcode == NVMTL_AIR_SEM_CAST_FPEXT) {
        if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_SCALABLE_CFG) ||
            rec->payload_kind != NV_PAYLOAD_NONE)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (rec->ops[1] > UINT32_MAX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const uint32_t fdst = (uint32_t)rec->ops[1];
        if (fdst >= sem->mod.type_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const uint64_t fbase = (uint64_t)sem->mod.value_count;
        nvmtl_air_sem_value_t fsrc;
        int frc = nv_sem_resolve_operand(s, rec, fbase, rec->ops[0], bit_off, &fsrc);
        if (frc) return frc;
        const uint32_t fst = nv_sem_value_type_id(&sem->mod, fn, &fsrc);
        uint32_t sbits = 0u, dbits = 0u, slanes = 0u, dlanes = 0u;
        if (!nv_sem_type_fp_shape(&sem->mod, fst, &sbits, &slanes) ||
            !nv_sem_type_fp_shape(&sem->mod, fdst, &dbits, &dlanes) ||
            slanes != dlanes ||
            (opcode == NVMTL_AIR_SEM_CAST_FPTRUNC ? !(sbits > dbits)
                                                  : !(sbits < dbits)) ||
            !nv_sem_operand_defined(&sem->mod, &fsrc))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        nvmtl_air_sem_inst_t fpinst;
        memset(&fpinst, 0, sizeof fpinst);
        fpinst.kind = NVMTL_AIR_SEM_INST_CAST;
        fpinst.type_id = fdst;
        fpinst.operand_count = 1u;
        fpinst.operands[0] = fsrc;
        fpinst.opcode = (uint32_t)opcode;
        fpinst.elem_type_id = NVMTL_AIR_SEM_NO_INDEX;
        frc = nv_sem_inst_append(s, &fpinst);
        if (frc) return nv_sem_fail(s, frc, NV_BLOCK_FUNCTION, rec->code, bit_off);
        return NVMTL_AIR_DECODE_OK;
    }
    if (opcode != NVMTL_AIR_SEM_CAST_TRUNC &&
        opcode != NVMTL_AIR_SEM_CAST_ZEXT &&
        opcode != NVMTL_AIR_SEM_CAST_SEXT)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (opcode == NVMTL_AIR_SEM_CAST_TRUNC &&
        !(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->ops[1] > UINT32_MAX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    uint32_t dbits = 0u;
    if (!nv_sem_type_int_bits(&sem->mod, (uint32_t)rec->ops[1], &dbits))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t base = (uint64_t)sem->mod.value_count;
    nvmtl_air_sem_value_t src;
    int rc = nv_sem_resolve_operand(s, rec, base, rec->ops[0], bit_off, &src);
    if (rc) return rc;
    const uint32_t st = nv_sem_value_type_id(&sem->mod, fn, &src);
    uint32_t sbits = 0u;
    if (!nv_sem_type_int_bits(&sem->mod, st, &sbits))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (opcode == NVMTL_AIR_SEM_CAST_TRUNC) {
        if (!nv_sem_operand_defined(&sem->mod, &src))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        /* Exact narrowing truncation only; widening/equal widths are not a
         * trunc and remain INVALID_REFERENCE. */
        if (dbits >= sbits)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    } else if (dbits != 64u || sbits != 32u) {
        /* Apple AIR widens an i1 predicate to its byte-sized result. */
        const int legacy_i1_zext =
            (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI) &&
            opcode == NVMTL_AIR_SEM_CAST_ZEXT && sbits == 1u && dbits == 8u &&
            nv_sem_operand_defined(&sem->mod, &src);
        /* Track G18: bounded scalar integer ZEXT inside the validated static
         * initializer. Both types are scalar integers from the frontend set
         * {1,8,16,32,64} and strictly widen (source < destination). */
        const int bounded_zext =
            opcode == NVMTL_AIR_SEM_CAST_ZEXT &&
            (sem->flags & (NVMTL_AIR_SEMANTIC_FLAG_SCALABLE_CFG |
                           NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT)) ==
                (NVMTL_AIR_SEMANTIC_FLAG_SCALABLE_CFG |
                 NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT) &&
            nv_sem_is_static_init(sem, fn) &&
            nv_sem_text_int_width_ok(sbits) && nv_sem_text_int_width_ok(dbits) &&
            sbits < dbits && nv_sem_operand_defined(&sem->mod, &src);
        const int scalable_wide =
            (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_SCALABLE_CFG) != 0u &&
            (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT) != 0u &&
            (opcode == NVMTL_AIR_SEM_CAST_ZEXT || opcode == NVMTL_AIR_SEM_CAST_SEXT) &&
            nv_sem_text_int_width_ok(sbits) && nv_sem_text_int_width_ok(dbits) &&
            sbits < dbits && nv_sem_operand_defined(&sem->mod, &src);
        if (!legacy_i1_zext && !bounded_zext && !scalable_wide)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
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

/* Track G17: bounded pointer provenance recursion for SELECT-derived and
 * same-address-space BITCAST pointers. The depth cap prevents cycles and
 * ensures every arm stays in the requested address space with a trusted
 * origin (argument, GEP, addrspace-2 global, constant GEP, BITCAST, SELECT). */
#define NV_SEM_GLOBAL_MEM_ADDRSPACE 2u
#define NV_SEM_POINTER_PROVENANCE_MAX_DEPTH 8u

static int nv_sem_pointer_addrspace(const nvmtl_air_sem_module_t *mod,
                                    const nvmtl_air_sem_function_t *fn,
                                    const nvmtl_air_sem_value_t *v,
                                    uint32_t *addrspace)
{
    const uint32_t tid = nv_sem_value_type_id_ptr(mod, fn, v);
    if (tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    if (t->kind != NVMTL_AIR_SEM_TYPE_POINTER) return 0;
    if (addrspace) *addrspace = t->addrspace;
    return 1;
}

static int nv_sem_pointer_provenance_ok(const nvmtl_air_sem_module_t *mod,
                                        const nvmtl_air_sem_function_t *fn,
                                        const nvmtl_air_sem_value_t *v,
                                        uint32_t addrspace, uint32_t depth)
{
    if (!v || depth > NV_SEM_POINTER_PROVENANCE_MAX_DEPTH) return 0;
    uint32_t vas = 0u;
    if (!nv_sem_pointer_addrspace(mod, fn, v, &vas) || vas != addrspace)
        return 0;
    if (v->kind == NVMTL_AIR_SEM_VALUE_ARGUMENT)
        return v->index < fn->param_count;
    if (v->kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR)
        return addrspace == NV_SEM_GLOBAL_MEM_ADDRSPACE &&
               v->index < mod->global_count &&
               mod->globals[v->index].addrspace == NV_SEM_GLOBAL_MEM_ADDRSPACE;
    if (v->kind == NVMTL_AIR_SEM_VALUE_CONSTANT) {
        if (v->index >= mod->const_count) return 0;
        const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, v->index);
        if (c->kind != NVMTL_AIR_SEM_CONST_GEP ||
            c->gep_base_value_id >= mod->value_count)
            return 0;
        const nvmtl_air_sem_value_t *base = nv_sem_mod_value(mod, c->gep_base_value_id);
        return base->kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR &&
               base->index < mod->global_count &&
               addrspace == NV_SEM_GLOBAL_MEM_ADDRSPACE &&
               mod->globals[base->index].addrspace == NV_SEM_GLOBAL_MEM_ADDRSPACE;
    }
    if (v->kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION ||
        v->index >= fn->inst_count)
        return 0;
    const nvmtl_air_sem_inst_t *in = nv_sem_fn_inst(mod, fn, v->index);
    if (!in) return 0;
    if (in->kind == NVMTL_AIR_SEM_INST_GEP)
        return 1;
    if (in->kind == NVMTL_AIR_SEM_INST_ALLOCA)
        return addrspace == 0u && in->addrspace == 0u;
    if (in->kind == NVMTL_AIR_SEM_INST_SELECT) {
        if (in->operand_count != 3u) return 0;
        return nv_sem_pointer_provenance_ok(mod, fn, &in->operands[1],
                                            addrspace, depth + 1u) &&
               nv_sem_pointer_provenance_ok(mod, fn, &in->operands[2],
                                            addrspace, depth + 1u);
    }
    if (in->kind == NVMTL_AIR_SEM_INST_CAST &&
        in->opcode == NVMTL_AIR_SEM_CAST_BITCAST) {
        if (in->operand_count != 1u) return 0;
        return nv_sem_pointer_provenance_ok(mod, fn, &in->operands[0],
                                            addrspace, depth + 1u);
    }
    return 0;
}

static int nv_sem_inst_pointer_kind_ok(const nvmtl_air_sem_module_t *mod,
                                       const nvmtl_air_sem_function_t *fn,
                                       const nvmtl_air_sem_value_t *v)
{
    uint32_t addrspace = 0u;
    if (!nv_sem_pointer_addrspace(mod, fn, v, &addrspace)) return 0;
    return nv_sem_pointer_provenance_ok(mod, fn, v, addrspace, 0u);
}

/* Item 395: bounded module GLOBALVAR addrspace(2) read-only memory subset.
 * Ported from Item 389 onto the Item 391 baseline (Item 388 CFG + Item 387
 * scalar f32 NULL) with strict proof obligations:
 *   - type: declared storage type equals the operation type, is a supported
 *     integer (1..64-bit), f32 or 1..4-lane integer/f32 vector, and a
 *     pointer-to-storage type in addrspace(2) exists;
 *   - address space: GLOBALVAR addrspace must be exactly 2 (constant memory);
 *   - initialization: the declaration must carry an initializer that resolves
 *     to a module constant of the exact declared type (structural evidence;
 *     constant executability remains separately enforced by finalize and is
 *     not claimed here);
 *   - permission: address space 2 is read-only, so STORE is never accepted for
 *     its globals, including non-constant declarations (no writable proof);
 *     only direct GLOBALVAR provenance is admitted and ambiguous same-name
 *     alias declarations fail closed, so aliases cannot bypass the check.
 * Only LOAD is admitted, only under NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR.
 * HALF/f16 operations stay UNSUPPORTED_SEMANTIC. Align/volatile/operand
 * counts/relative references/dominance stay strictly validated. No gateway,
 * backend, ABI, budget or control-flow change. */

static uint32_t nv_sem_mod_find_pointer_type(const nvmtl_air_sem_module_t *mod,
                                             uint32_t pointee,
                                             uint32_t addrspace)
{
    for (uint32_t i = 0u; i < mod->type_count; i++) {
        const nvmtl_air_sem_type_t *t = &mod->types[i];
        if (t->kind == NVMTL_AIR_SEM_TYPE_POINTER &&
            t->pointee_type == pointee && t->addrspace == addrspace)
            return i;
    }
    return NVMTL_AIR_SEM_NO_INDEX;
}

/* Track G20-A: SSA value type of an operand. A GLOBALVAR declaration value is
 * stored with its storage type id (Item 351); when used as an SSA pointer
 * value (SELECT/CMP/PHI/CALL argument provenance) its type is the exact
 * pointer-to-storage type in the declaration's address space. Other operand
 * kinds keep their existing value type mapping. */
static uint32_t nv_sem_value_type_id_ptr(const nvmtl_air_sem_module_t *mod,
                                         const nvmtl_air_sem_function_t *fn,
                                         const nvmtl_air_sem_value_t *v)
{
    if (v && v->kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR &&
        v->index < mod->global_count) {
        const nvmtl_air_sem_global_t *g = &mod->globals[v->index];
        uint32_t pt = nv_sem_mod_find_pointer_type(mod, g->type_id, g->addrspace);
        if (pt != NVMTL_AIR_SEM_NO_INDEX) return pt;
        for (uint32_t i = 0u; i < mod->type_count; i++) {
            const nvmtl_air_sem_type_t *t = &mod->types[i];
            if (t->kind == NVMTL_AIR_SEM_TYPE_POINTER &&
                t->pointee_type == NVMTL_AIR_SEM_NO_INDEX &&
                t->addrspace == g->addrspace)
                return i;
        }
        return UINT32_MAX;
    }
    return nv_sem_value_type_id(mod, fn, v);
}

static int nv_sem_global_mem_type_ok(const nvmtl_air_sem_module_t *mod,
                                     uint32_t tid)
{
    if (tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    if (t->kind == NVMTL_AIR_SEM_TYPE_INTEGER)
        return t->int_bits >= 1u && t->int_bits <= 64u;
    if (t->kind == NVMTL_AIR_SEM_TYPE_FLOAT)
        return t->float_bits == 32u;
    /* Track G18: scalar half and <2/3/4 x half> vectors are admitted for
     * validated addrspace(1)/addrspace(2) loads under SCALABLE_CFG only. */
    if (t->kind == NVMTL_AIR_SEM_TYPE_HALF)
        return mod->scalable_cfg && t->float_bits == 16u;
    if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
        if (t->elem_count == 0u || t->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES ||
            t->elem_type >= mod->type_count)
            return 0;
        const nvmtl_air_sem_type_t *e = &mod->types[t->elem_type];
        if (e->kind == NVMTL_AIR_SEM_TYPE_INTEGER)
            return e->int_bits >= 1u && e->int_bits <= 64u;
        if (e->kind == NVMTL_AIR_SEM_TYPE_FLOAT)
            return e->float_bits == 32u;
        if (e->kind == NVMTL_AIR_SEM_TYPE_HALF)
            return mod->scalable_cfg && e->float_bits == 16u &&
                   t->elem_count >= 2u && t->elem_count <= NVMTL_AIR_SEM_MAX_VEC_LANES;
        return 0;
    }
    return 0;
}

/* Buffer pointers must have argument or GEP provenance and match the access
 * type when the pointer carries a pointee. Callers constrain access types. */
static int nv_sem_buffer_ref_ok(const nvmtl_air_sem_module_t *mod,
                                 const nvmtl_air_sem_function_t *fn,
                                 const nvmtl_air_sem_value_t *ptr,
                                 uint32_t type_id, uint32_t addrspace)
{
    const uint32_t pt = nv_sem_value_type_id(mod, fn, ptr);
    if (pt >= mod->type_count || !nv_sem_inst_pointer_kind_ok(mod, fn, ptr))
        return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[pt];
    return t->kind == NVMTL_AIR_SEM_TYPE_POINTER && t->addrspace == addrspace &&
           (addrspace == 1u || addrspace == NV_SEM_GLOBAL_MEM_ADDRSPACE) &&
           (t->pointee_type == NVMTL_AIR_SEM_NO_INDEX || t->pointee_type == type_id) &&
           nv_sem_global_mem_type_ok(mod, type_id);
}

/* Item 395: same-name/overlapping-name GLOBALVAR declarations are ambiguous
 * aliases. The subset refuses them outright: an alias declaration (for example
 * a non-constant spelling of a constant global's symbol) cannot be used to
 * bypass the read-only/permission proof. On decode the strtab bytes are also
 * compared, catching equal names stored at disjoint offsets; text emission
 * passes NULL because the public module struct carries no strtab. */
static int nv_sem_global_alias_ok(const nvmtl_air_sem_module_t *mod, uint32_t gi,
                                  const uint8_t *strtab, size_t strtab_len)
{
    if (gi >= mod->global_count) return 0;
    const nvmtl_air_sem_global_t *g = &mod->globals[gi];
    if (g->name_size == 0u) return 0;
    if ((uint64_t)g->name_offset + g->name_size > UINT32_MAX) return 0;
    const uint64_t g_end = (uint64_t)g->name_offset + g->name_size;
    if (strtab && g_end > strtab_len) return 0;
    for (uint32_t j = 0u; j < mod->global_count; j++) {
        if (j == gi) continue;
        const nvmtl_air_sem_global_t *h = &mod->globals[j];
        if (h->name_size == 0u) return 0;
        const uint64_t h_begin = (uint64_t)h->name_offset;
        const uint64_t h_end = h_begin + h->name_size;
        int alias = 0;
        if (h_begin < g_end && (uint64_t)g->name_offset < h_end)
            alias = 1;
        if (!alias && g->name_size == h->name_size &&
            g->name_offset == h->name_offset)
            alias = 1;
        if (!alias && strtab && g->name_size == h->name_size &&
            g_end <= strtab_len && h_end <= strtab_len &&
            memcmp(strtab + g->name_offset, strtab + h->name_offset,
                   g->name_size) == 0)
            alias = 1;
        if (alias) return 0;
    }
    return 1;
}

static int nv_sem_global_initializer_ok(const nvmtl_air_sem_module_t *mod,
                                        const nvmtl_air_sem_global_t *g)
{
    if (!g->has_initializer) return 0;
    if (g->initializer_value_id >= mod->value_count) return 0;
    const nvmtl_air_sem_value_t *iv = nv_sem_mod_value(mod, g->initializer_value_id);
    if (iv->kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
        iv->index >= mod->const_count)
        return 0;
    const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, iv->index);
    if (iv->type_id != g->type_id || c->type_id != g->type_id)
        return 0;
    /* Structural exact-type module constant initializer evidence only; the
     * constant's executable flag is deliberately not claimed here (finalize
     * still requires c->executable for the module-level initializer). */
    return 1;
}

static int nv_sem_const_zero_value(const nvmtl_air_sem_module_t *mod,
                                   uint32_t value_id, uint32_t depth)
{
    if (!mod || depth >= NV_DCONST_MAX_GEP_DEPTH || value_id >= mod->value_count)
        return 0;
    const nvmtl_air_sem_value_t *v = nv_sem_mod_value(mod, value_id);
    if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT || v->index >= mod->const_count)
        return 0;
    const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, v->index);
    if (!c->executable) return 0;
    if (c->kind == NVMTL_AIR_SEM_CONST_NULL ||
        (c->kind == NVMTL_AIR_SEM_CONST_INTEGER && c->bits == 0u)) return 1;
    if (c->kind == NVMTL_AIR_SEM_CONST_VECTOR ||
        c->kind == NVMTL_AIR_SEM_CONST_DATA) {
        for (uint32_t i = 0u; i < c->elem_count; i++)
            if (c->elem_bits[i] != 0u) return 0;
        return 1;
    }
    if (c->kind == NVMTL_AIR_SEM_CONST_AGGREGATE) {
        for (uint32_t i = 0u; i < c->elem_count; i++)
            if (!nv_sem_const_zero_value(mod, (uint32_t)c->elem_bits[i], depth + 1u))
                return 0;
        return 1;
    }
    return 0;
}

static int nv_sem_in_section(const nvmtl_air_sem_module_t *mod,
                             uint32_t id, const char *name)
{
    return id && id <= mod->section_count &&
           strcmp(mod->sections[id - 1u], name) == 0;
}

static int nv_sem_is_static_init(const nv_sem_state_t *sem,
                                 const nvmtl_air_sem_function_t *fn)
{
    const nvmtl_air_sem_module_t *mod = &sem->mod;
    return (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT) &&
           nv_sem_in_section(mod, fn->section_id, "air.static_init") &&
           fn->linkage == NVMTL_AIR_SEM_LINK_INTERNAL &&
           fn->calling_conv == 0u && fn->param_count == 0u &&
           fn->ret_type < mod->type_count &&
           mod->types[fn->ret_type].kind == NVMTL_AIR_SEM_TYPE_VOID &&
           fn->block_count != 0u && fn->block_count <= NVMTL_AIR_SEM_MAX_STATIC_BLOCKS;
}

static uint32_t nv_sem_static_ctor_index(const nvmtl_air_sem_module_t *mod)
{
    uint32_t found = NVMTL_AIR_SEM_NO_INDEX;
    for (uint32_t fi = 0u; fi < mod->func_count; fi++) {
        const nvmtl_air_sem_function_t *fn = &mod->functions[fi];
        if (!nv_sem_in_section(mod, fn->section_id, "air.static_init") ||
            fn->linkage != NVMTL_AIR_SEM_LINK_INTERNAL || fn->calling_conv != 0u ||
            fn->param_count != 0u || fn->ret_type >= mod->type_count ||
            mod->types[fn->ret_type].kind != NVMTL_AIR_SEM_TYPE_VOID ||
            fn->block_count == 0u || fn->block_count > NVMTL_AIR_SEM_MAX_STATIC_BLOCKS)
            continue;
        if (found != NVMTL_AIR_SEM_NO_INDEX) return NVMTL_AIR_SEM_NO_INDEX;
        found = fi;
    }
    return found;
}

static uint32_t nv_sem_inst_limit(const nv_sem_state_t *sem)
{
    if (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_SCALABLE_CFG)
        return NVMTL_AIR_SEM_MAX_SCALABLE_INSTRS;
    if (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT)
        return NVMTL_AIR_SEM_MAX_STATIC_INSTRS;
    return (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO)
        ? NVMTL_AIR_SEM_MAX_EXT_INSTRS : NVMTL_AIR_SEM_MAX_INSTRS;
}

static int nv_sem_static_storage_ok(const nvmtl_air_sem_module_t *mod,
                                    const nvmtl_air_sem_global_t *g,
                                    int source)
{
    if (g->linkage != NVMTL_AIR_SEM_LINK_INTERNAL || g->addrspace != 2u ||
        !nv_sem_global_initializer_ok(mod, g)) return 0;
    const nvmtl_air_sem_const_t *init =
        nv_sem_const_at(mod, (*nv_sem_mod_value(mod, g->initializer_value_id)).index);
    uint32_t bytes = 0u;
    uint32_t required_alignment = 0u;
    int aggregate_storage = 0;
    if (nv_sem_type_is_int(mod, g->type_id, 8u)) bytes = 1u;
    else if (nv_sem_type_is_int(mod, g->type_id, 32u)) bytes = 4u;
    else if (g->type_id < mod->type_count) {
        const nvmtl_air_sem_type_t *t = &mod->types[g->type_id];
        if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR &&
            (t->elem_count == 2u || t->elem_count == 4u) &&
            t->elem_type < mod->type_count &&
            nv_sem_type_is_int(mod, t->elem_type, 8u)) bytes = t->elem_count;
        else {
            aggregate_storage = 1;
            nv_gep_layout_t layout;
            uint32_t anc[NV_DCONST_MAX_GEP_DEPTH];
            if (nv_gep_layout_rec(mod->types, mod->type_count, g->type_id,
                                  0u, anc, &layout) == NVMTL_AIR_DECODE_OK &&
                layout.size <= UINT32_MAX) {
                bytes = (uint32_t)layout.size;
                required_alignment = layout.align;
            }
        }
    }
    if (required_alignment == 0u) required_alignment = bytes;
    if (source) {
        return bytes != 0u && g->alignment == bytes && g->is_constant &&
               g->externally_initialized &&
               nv_sem_in_section(mod, g->section_id, "air.fc_initializer") &&
               init->kind == NVMTL_AIR_SEM_CONST_UNDEF;
    }
    if (g->is_constant || g->externally_initialized || g->section_id != 0u ||
        bytes == 0u ||
        (aggregate_storage ?
            (g->alignment < required_alignment ||
             (g->alignment % required_alignment) != 0u) :
            g->alignment != required_alignment))
        return 0;
    return init->kind == NVMTL_AIR_SEM_CONST_UNDEF ||
           nv_sem_const_zero_value(mod, g->initializer_value_id, 0u);
}

/* The constants decoder has already validated the GEP path and layout.
 * The predicate only queries the identity of its zero-offset FC base. */
static uint32_t nv_sem_fc_gep_global(const nvmtl_air_sem_module_t *mod,
                                     const nvmtl_air_sem_value_t *arg)
{
    if (arg->kind != NVMTL_AIR_SEM_VALUE_CONSTANT || arg->index >= mod->const_count)
        return NVMTL_AIR_SEM_NO_INDEX;
    const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, arg->index);
    if (c->kind != NVMTL_AIR_SEM_CONST_GEP || c->type_id != arg->type_id ||
        c->gep_offset != 0u || c->gep_base_value_id >= mod->value_count ||
        c->gep_base_value_id >= NVMTL_AIR_SEM_MAX_VALUES || c->type_id >= mod->type_count)
        return NVMTL_AIR_SEM_NO_INDEX;
    const nvmtl_air_sem_type_t *ptr = &mod->types[c->type_id];
    const nvmtl_air_sem_value_t *base = nv_sem_mod_value(mod, c->gep_base_value_id);
    if (ptr->kind != NVMTL_AIR_SEM_TYPE_POINTER || ptr->addrspace != 2u ||
        base->kind != NVMTL_AIR_SEM_VALUE_GLOBALVAR || base->index >= mod->global_count)
        return NVMTL_AIR_SEM_NO_INDEX;
    const nvmtl_air_sem_global_t *g = &mod->globals[base->index];
    return g->type_id == c->gep_source_type_id && nv_sem_static_storage_ok(mod, g, 1)
        ? base->index : NVMTL_AIR_SEM_NO_INDEX;
}

static int nv_sem_global_mem_ref_ok(const nvmtl_air_sem_module_t *mod,
                                    const nvmtl_air_sem_value_t *v,
                                    uint32_t value_type_id, int is_store,
                                    const uint8_t *strtab, size_t strtab_len)
{
    if (!v || v->kind != NVMTL_AIR_SEM_VALUE_GLOBALVAR) return 0;
    if (v->index >= mod->global_count) return 0;
    const nvmtl_air_sem_global_t *g = &mod->globals[v->index];
    if (v->type_id != g->type_id) return 0;
    if (g->addrspace != NV_SEM_GLOBAL_MEM_ADDRSPACE) return 0;
    if (g->type_id != value_type_id) return 0;
    if (!nv_sem_global_mem_type_ok(mod, value_type_id)) return 0;
    if (nv_sem_mod_find_pointer_type(mod, g->type_id, g->addrspace) ==
        NVMTL_AIR_SEM_NO_INDEX)
        return 0;
    if (!nv_sem_global_alias_ok(mod, v->index, strtab, strtab_len)) return 0;
    if (!nv_sem_global_initializer_ok(mod, g)) return 0;
    /* Address space 2 is constant/read-only. Constants and declarations
     * without a proven writable permission (including is_constant == 0
     * globals in this read-only space) can never be STORE targets. */
    if (is_store) return 0;
    return 1;
}

static int nv_sem_resolve_mem_operand(nv_state_t *s, const nv_record_t *rec,
                                      uint64_t base, uint64_t rel, size_t bit_off,
                                      nvmtl_air_sem_value_t *out)
{
    nv_sem_state_t *sem = s->sem;
    const nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    if (rel == 0u || rel > base)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint32_t abs_id = (uint32_t)(base - rel);
    if (abs_id >= sem->mod.value_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const nvmtl_air_sem_value_t *v = nv_sem_value(sem, abs_id);
    if (v->kind == NVMTL_AIR_SEM_VALUE_NONE ||
        v->kind == NVMTL_AIR_SEM_VALUE_FUNCTION)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (v->kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR &&
        v->index >= sem->mod.global_count)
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

static int nv_sem_inst_load(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    if (fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    /* A previously defined typed pointer can supply the load type. Opaque
     * pointers require the explicit type operand. */
    if (rec->count != 3u && rec->count != 4u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t base = (uint64_t)sem->mod.value_count;
    nvmtl_air_sem_value_t ptr;
    int rc = nv_sem_resolve_mem_operand(s, rec, base, rec->ops[0], bit_off, &ptr);
    if (rc) return rc;
    const uint32_t pt = nv_sem_value_type_id(&sem->mod, fn, &ptr);
    uint32_t pointee = NVMTL_AIR_SEM_NO_INDEX;
    if (ptr.kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR)
        pointee = sem->mod.globals[ptr.index].type_id;
    else if (pt < sem->mod.type_count &&
             sem->mod.types[pt].kind == NVMTL_AIR_SEM_TYPE_POINTER)
        pointee = sem->mod.types[pt].pointee_type;
    if (rec->count == 3u && pointee == NVMTL_AIR_SEM_NO_INDEX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t load_type = rec->count == 4u ? rec->ops[1] : pointee;
    if (load_type >= sem->mod.type_count ||
        (pointee != NVMTL_AIR_SEM_NO_INDEX && pointee != load_type))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint32_t ltype = (uint32_t)load_type;
    uint32_t inst_addrspace = 1u;
    if (ptr.kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR) {
        if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (!nv_sem_global_mem_type_ok(&sem->mod, ltype))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (!nv_sem_global_mem_ref_ok(&sem->mod, &ptr, ltype, 0,
                                      sem->strtab, sem->strtab_len))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        inst_addrspace = NV_SEM_GLOBAL_MEM_ADDRSPACE;
    } else {
        /* FLOAT_VECTOR alone never enables buffer-pointer LOADs. */
        if (!(sem->flags & (NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS |
                            NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO)) &&
            !sem->mod.scalable_cfg)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (sem->mod.scalable_cfg) {
            /* Track G20-A: generalized non-global LOAD over validated
             * pointer provenance in addrspace 0/1/2 and supported scalar,
             * vector or half storage types. */
            if (pt >= sem->mod.type_count ||
                sem->mod.types[pt].kind != NVMTL_AIR_SEM_TYPE_POINTER)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
            inst_addrspace = sem->mod.types[pt].addrspace;
            if (inst_addrspace > 2u)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
            if (!nv_sem_inst_pointer_kind_ok(&sem->mod, fn, &ptr) ||
                (sem->mod.types[pt].pointee_type != NVMTL_AIR_SEM_NO_INDEX &&
                 sem->mod.types[pt].pointee_type != ltype))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
            if (!nv_sem_global_mem_type_ok(&sem->mod, ltype))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
        } else {
        const uint32_t extended = NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO |
                                  NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI;
        if ((sem->flags & extended) == extended && pt < sem->mod.type_count) {
            inst_addrspace = sem->mod.types[pt].addrspace;
        } else if (!(nv_sem_type_is_int(&sem->mod, ltype, 32u) ||
                     ((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO) &&
                      nv_sem_type_is_vec4f32(&sem->mod, ltype)))) {
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        }
        if (!nv_sem_buffer_ref_ok(&sem->mod, fn, &ptr, ltype, inst_addrspace))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        }
    }
    uint32_t align = 0u;
    rc = nv_sem_decode_align_code(rec->ops[rec->count - 2u], &align);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t is_volatile = rec->ops[rec->count - 1u];
    if (is_volatile > 1u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    nvmtl_air_sem_inst_t inst;
    memset(&inst, 0, sizeof inst);
    inst.kind = NVMTL_AIR_SEM_INST_LOAD;
    inst.type_id = ltype;
    inst.operand_count = 1u;
    inst.operands[0] = ptr;
    inst.align = align;
    inst.addrspace = inst_addrspace;
    inst.flags = is_volatile ? NVMTL_AIR_SEM_INST_FLAG_VOLATILE : 0u;
    inst.elem_type_id = NVMTL_AIR_SEM_NO_INDEX;
    rc = nv_sem_inst_append(s, &inst);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    return NVMTL_AIR_DECODE_OK;
}

/* Resolve the bounded function-local constant GEP form admitted by Track
 * G15.  The GEP itself is already checked by the constants decoder.  This
 * second proof ties it to writable static-init storage and the exact field
 * type/alignment used by STORE. */
static int nv_sem_static_gep_target(const nv_sem_state_t *sem,
                                    const nvmtl_air_sem_value_t *ptr,
                                    uint32_t value_type, uint32_t align,
                                    uint32_t *global_index)
{
    if (!sem || !ptr || ptr->kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
        ptr->index >= sem->mod.const_count) return 0;
    const nvmtl_air_sem_const_t *c = nv_sem_const_at(&sem->mod, ptr->index);
    if ((c->kind != NVMTL_AIR_SEM_CONST_GEP) ||
        c->gep_base_value_id >= sem->mod.value_count ||
        c->gep_pointee_type_id != value_type || c->gep_offset_align == 0u ||
        align == 0u || align < c->gep_offset_align ||
        (align % c->gep_offset_align) != 0u)
        return 0;
    const nvmtl_air_sem_value_t *base =
        nv_sem_mod_value(&sem->mod, c->gep_base_value_id);
    if (base->kind != NVMTL_AIR_SEM_VALUE_GLOBALVAR ||
        base->index >= sem->mod.global_count) return 0;
    const nvmtl_air_sem_global_t *g = &sem->mod.globals[base->index];
    if (g->addrspace != NV_SEM_GLOBAL_MEM_ADDRSPACE ||
        !nv_sem_static_storage_ok(&sem->mod, g, 0)) return 0;
    if (c->gep_base_type_id >= sem->mod.type_count ||
        sem->mod.types[c->gep_base_type_id].kind != NVMTL_AIR_SEM_TYPE_POINTER ||
        sem->mod.types[c->gep_base_type_id].addrspace != NV_SEM_GLOBAL_MEM_ADDRSPACE ||
        (sem->mod.types[c->gep_base_type_id].pointee_type !=
             NVMTL_AIR_SEM_NO_INDEX &&
         sem->mod.types[c->gep_base_type_id].pointee_type != g->type_id))
        return 0;
    if (c->type_id >= sem->mod.type_count ||
        sem->mod.types[c->type_id].kind != NVMTL_AIR_SEM_TYPE_POINTER ||
        sem->mod.types[c->type_id].addrspace != NV_SEM_GLOBAL_MEM_ADDRSPACE ||
        (sem->mod.types[c->type_id].pointee_type != NVMTL_AIR_SEM_NO_INDEX &&
         sem->mod.types[c->type_id].pointee_type != value_type))
        return 0;
    if (global_index) *global_index = base->index;
    return 1;
}

static int nv_sem_inst_store(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    if (fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->count != 4u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t base = (uint64_t)sem->mod.value_count;
    nvmtl_air_sem_value_t ptr, val;
    int rc = nv_sem_resolve_mem_operand(s, rec, base, rec->ops[0], bit_off, &ptr);
    if (rc) return rc;
    rc = nv_sem_resolve_operand(s, rec, base, rec->ops[1], bit_off, &val);
    if (rc) return rc;
    const uint32_t pt = nv_sem_value_type_id(&sem->mod, fn, &ptr);
    const uint32_t vt = nv_sem_value_type_id(&sem->mod, fn, &val);
    uint32_t inst_addrspace = 1u;
    if (ptr.kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR) {
        if ((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR) &&
            !nv_sem_global_mem_type_ok(&sem->mod, vt))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        /* Verify registration and all uses after reading the string table. */
        if (!nv_sem_is_static_init(sem, fn) || rec->ops[3] != 0u ||
            !nv_sem_global_mem_ref_ok(&sem->mod, &ptr, vt, 0,
                                      sem->strtab, sem->strtab_len) ||
            !nv_sem_static_storage_ok(&sem->mod, &sem->mod.globals[ptr.index], 0))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        inst_addrspace = NV_SEM_GLOBAL_MEM_ADDRSPACE;
    } else if (ptr.kind == NVMTL_AIR_SEM_VALUE_CONSTANT &&
               nv_sem_is_static_init(sem, fn)) {
        /* Constant-GEP stores are a narrow static-init exception.  Volatile
         * stores and every malformed/non-static form remain fail-closed. */
        if (rec->ops[3] != 0u || ptr.index >= sem->mod.const_count ||
            (*nv_sem_const_at(&sem->mod, ptr.index)).kind != NVMTL_AIR_SEM_CONST_GEP)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        inst_addrspace = NV_SEM_GLOBAL_MEM_ADDRSPACE;
    } else {
        if (sem->mod.scalable_cfg) {
            /* Track G20-A: generalized non-global STORE over validated pointer
             * provenance in addrspace 0/1/2 with exact pointee match. */
            if (pt >= sem->mod.type_count ||
                sem->mod.types[pt].kind != NVMTL_AIR_SEM_TYPE_POINTER ||
                !nv_sem_inst_pointer_kind_ok(&sem->mod, fn, &ptr) ||
                (sem->mod.types[pt].pointee_type != NVMTL_AIR_SEM_NO_INDEX &&
                 sem->mod.types[pt].pointee_type != vt))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
            inst_addrspace = sem->mod.types[pt].addrspace;
            if (inst_addrspace > 2u)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
            if (!nv_sem_global_mem_type_ok(&sem->mod, vt))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
        } else {
        /* FLOAT_VECTOR alone never enables buffer-pointer STOREs. */
        if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (!nv_sem_type_is_ptr_as1(&sem->mod, pt) ||
            !nv_sem_inst_pointer_kind_ok(&sem->mod, fn, &ptr) ||
            !nv_sem_type_is_int(&sem->mod, vt, 32u) ||
            (sem->mod.types[pt].pointee_type != NVMTL_AIR_SEM_NO_INDEX &&
             sem->mod.types[pt].pointee_type != vt))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        }
    }
    uint32_t align = 0u;
    rc = nv_sem_decode_align_code(rec->ops[2], &align);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (ptr.kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR &&
        align != sem->mod.globals[ptr.index].alignment)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (ptr.kind == NVMTL_AIR_SEM_VALUE_CONSTANT) {
        uint32_t base_global = NVMTL_AIR_SEM_NO_INDEX;
        if (rec->ops[3] != 0u ||
            !nv_sem_static_gep_target(sem, &ptr, vt, align, &base_global))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    if (rec->ops[3] > 1u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    nvmtl_air_sem_inst_t inst;
    memset(&inst, 0, sizeof inst);
    inst.kind = NVMTL_AIR_SEM_INST_STORE;
    inst.type_id = vt;
    inst.operand_count = 2u;
    inst.operands[0] = val;
    inst.operands[1] = ptr;
    inst.align = align;
    inst.addrspace = inst_addrspace;
    inst.flags = rec->ops[3] ? NVMTL_AIR_SEM_INST_FLAG_VOLATILE : 0u;
    inst.elem_type_id = NVMTL_AIR_SEM_NO_INDEX;
    rc = nv_sem_inst_append(s, &inst);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    return NVMTL_AIR_DECODE_OK;
}

/* Track G20-A: bounded stack ALLOCA (FUNCTION_BLOCK record 19). Wire layout
 * verified against LLVM 21 BitcodeReader/BitcodeWriter (BitcodeCommon.h
 * AllocaPackedValues): [instty, opty, op_abs, packed_align] plus optional
 * addrspace. The size operand is an absolute value id (not relative) that
 * must be an executable integer constant bounded to a small stack count; the
 * packed field carries ExplicitType/InAlloca/SwiftError flags and the encoded
 * alignment. Only private addrspace(0) allocations whose exact pointer type
 * exists in the module type table are admitted; every other shape fails
 * closed. */
static int nv_sem_inst_alloca(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    if (fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_SCALABLE_CFG))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->payload_kind != NV_PAYLOAD_NONE ||
        (rec->count != 4u && rec->count != 5u))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    for (uint32_t i = 0u; i < rec->count; i++)
        if (rec->ops[i] > UINT32_MAX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint32_t instty = (uint32_t)rec->ops[0];
    if (instty >= sem->mod.type_count ||
        !nv_sem_type_kind_is_value(sem->mod.types[instty].kind))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint32_t opty = (uint32_t)rec->ops[1];
    if (!nv_sem_type_int_bits(&sem->mod, opty, NULL))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t packed = rec->ops[3];
    if (packed > 0x7FFu)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const int inalloca = (int)((packed >> 5) & 1u);
    const int explicit_type = (int)((packed >> 6) & 1u);
    const int swifterror = (int)((packed >> 7) & 1u);
    if (!explicit_type || inalloca || swifterror)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint32_t enc_align =
        (uint32_t)((packed & 0x1Fu) | (((packed >> 8) & 0x7u) << 5));
    uint32_t align = 0u;
    int rc = nv_sem_decode_align_code(enc_align, &align);
    if (rc || align == 0u)
        return nv_sem_fail(s, rc ? rc : NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint32_t size_vid = (uint32_t)rec->ops[2];
    if (size_vid >= sem->mod.value_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const nvmtl_air_sem_value_t *sv = nv_sem_value(sem, size_vid);
    if (sv->kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
        sv->index >= sem->mod.const_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const nvmtl_air_sem_const_t *sc = nv_sem_const_at(&sem->mod, sv->index);
    if (!sc || !sc->executable || sc->type_id != opty ||
        (sc->kind != NVMTL_AIR_SEM_CONST_INTEGER &&
         sc->kind != NVMTL_AIR_SEM_CONST_NULL) ||
        sc->signed_value < 0 || sc->signed_value > 65536)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint32_t addrspace = rec->count == 5u ? (uint32_t)rec->ops[4] : 0u;
    if (addrspace != 0u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint32_t ptr = nv_sem_mod_find_pointer_type(&sem->mod, instty, addrspace);
    if (ptr == NVMTL_AIR_SEM_NO_INDEX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    nvmtl_air_sem_inst_t inst;
    memset(&inst, 0, sizeof inst);
    inst.kind = NVMTL_AIR_SEM_INST_ALLOCA;
    inst.type_id = ptr;
    inst.operand_count = 1u;
    inst.operands[0] = *sv;
    inst.align = align;
    inst.addrspace = addrspace;
    inst.elem_type_id = instty;
    inst.opcode = (uint32_t)sc->signed_value;
    rc = nv_sem_inst_append(s, &inst);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    return NVMTL_AIR_DECODE_OK;
}

/* Item 402 (ported from Item 398): bounded EXTRACTELT subset (FUNCTION_BLOCK
 * record 6, enabled only under FLOAT_VECTOR). The aggregate operand must be a
 * current-function vector-typed value (argument or prior instruction; the
 * corpus source is an admitted addrspace(2) global LOAD result). Constant
 * vector aggregates are not admitted: executable constants are outside this
 * minimal subset and UNDEF/POISON/CAST constants cannot prove defined element
 * semantics. The index must be an executable static integer constant of
 * exactly 32 or 64 bits in the static lane range 0..lanes-1. Dynamic index
 * values and non-executable constants fail closed. The result consumes one
 * value id with type_id set to the vector element type; existing per-function
 * value scoping and acyclic-CFG dominance validation provide function
 * isolation and cross-block dominance. */
static int nv_sem_extractelt_elem_type(const nvmtl_air_sem_module_t *mod,
                                       uint32_t vec_type_id,
                                       uint32_t *elem_type_out)
{
    if (vec_type_id >= mod->type_count) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_type_t *t = &mod->types[vec_type_id];
    if (t->kind != NVMTL_AIR_SEM_TYPE_VECTOR || t->elem_count == 0u ||
        t->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    if (t->elem_type >= mod->type_count)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_type_t *e = &mod->types[t->elem_type];
    if (e->kind == NVMTL_AIR_SEM_TYPE_INTEGER) {
        if (e->int_bits == 0u || e->int_bits > 64u)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    } else if (e->kind == NVMTL_AIR_SEM_TYPE_FLOAT) {
        if (e->float_bits != 32u)
            return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    } else if (e->kind == NVMTL_AIR_SEM_TYPE_HALF && mod->scalable_cfg) {
        if (e->float_bits != 16u)
            return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    } else {
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    }
    if (elem_type_out) *elem_type_out = t->elem_type;
    return NVMTL_AIR_DECODE_OK;
}

/* Validate an executable static 32/64-bit integer index constant in
 * 0..lanes-1. Returns INVALID_REFERENCE for wrong/non-executable/out-of-range
 * values and UNSUPPORTED_SEMANTIC for integer widths outside 32/64 bits. */
static int nv_sem_extractelt_index(const nvmtl_air_sem_module_t *mod,
                                   const nvmtl_air_sem_value_t *v,
                                   uint32_t lanes)
{
    if (!v || v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT) return -1;
    if (v->index >= mod->const_count) return -1;
    const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, v->index);
    if (v->type_id != c->type_id) return -1;
    if (c->type_id >= mod->type_count) return -1;
    const nvmtl_air_sem_type_t *t = &mod->types[c->type_id];
    if (t->kind != NVMTL_AIR_SEM_TYPE_INTEGER) return -1;
    if (t->int_bits != 32u && t->int_bits != 64u) return 0;
    if (!c->executable) return -1;
    int64_t idx;
    if (c->kind == NVMTL_AIR_SEM_CONST_NULL) {
        if (c->bits != 0u) return -1;
        idx = 0;
    } else if (c->kind == NVMTL_AIR_SEM_CONST_INTEGER) {
        idx = c->signed_value;
    } else {
        return -1;
    }
    if (idx < 0 || lanes == 0u || (uint64_t)idx >= (uint64_t)lanes) return -1;
    return 1;
}

static int nv_sem_inst_extractelt(nv_state_t *s, const nv_record_t *rec,
                                  size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    if (fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->count != 2u || rec->payload_kind != NV_PAYLOAD_NONE)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t base = (uint64_t)sem->mod.value_count;
    nvmtl_air_sem_value_t agg, idx;
    int rc = nv_sem_resolve_operand(s, rec, base, rec->ops[0], bit_off, &agg);
    if (rc) return rc;
    rc = nv_sem_resolve_operand(s, rec, base, rec->ops[1], bit_off, &idx);
    if (rc) return rc;
    const uint32_t vt = nv_sem_value_type_id(&sem->mod, fn, &agg);
    uint32_t elem_type = NVMTL_AIR_SEM_NO_INDEX;
    rc = nv_sem_extractelt_elem_type(&sem->mod, vt, &elem_type);
    if (rc)
        return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (agg.kind == NVMTL_AIR_SEM_VALUE_CONSTANT) {
        if (agg.index >= sem->mod.const_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const nvmtl_air_sem_const_t *c = nv_sem_const_at(&sem->mod, agg.index);
        if (!c->executable || c->type_id != vt)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    if (agg.kind != NVMTL_AIR_SEM_VALUE_ARGUMENT &&
        agg.kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (agg.kind == NVMTL_AIR_SEM_VALUE_ARGUMENT &&
        agg.index >= fn->param_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (agg.kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION &&
        (agg.index >= fn->inst_count ||
         nv_sem_fn_inst(&sem->mod, fn, agg.index)->type_id != vt))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const nvmtl_air_sem_type_t *vty = &sem->mod.types[vt];
    if (idx.kind != NVMTL_AIR_SEM_VALUE_CONSTANT) {
        /* Track G20-A: SCALABLE_CFG admits a dynamic i32/i64 lane index from a
         * validated current-function value (instruction or argument). */
        if (!sem->mod.scalable_cfg)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const uint32_t it = nv_sem_value_type_id_ptr(&sem->mod, fn, &idx);
        uint32_t ibits = 0u;
        if (!nv_sem_type_int_bits(&sem->mod, it, &ibits) ||
            (ibits != 32u && ibits != 64u) ||
            !nv_sem_operand_defined(&sem->mod, &idx))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    } else {
        const int ires = nv_sem_extractelt_index(&sem->mod, &idx, vty->elem_count);
        if (ires < 0)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (ires == 0)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    nvmtl_air_sem_inst_t inst;
    memset(&inst, 0, sizeof inst);
    inst.kind = NVMTL_AIR_SEM_INST_EXTRACTELT;
    inst.type_id = elem_type;
    inst.operand_count = 2u;
    inst.operands[0] = agg;
    inst.operands[1] = idx;
    inst.elem_type_id = NVMTL_AIR_SEM_NO_INDEX;
    rc = nv_sem_inst_append(s, &inst);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_inst_insertelt(nv_state_t *s, const nv_record_t *rec,
                                 size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    if (fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->count != 3u || rec->payload_kind != NV_PAYLOAD_NONE)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t base = (uint64_t)sem->mod.value_count;
    nvmtl_air_sem_value_t vec, val, idx;
    int rc = nv_sem_resolve_operand(s, rec, base, rec->ops[0], bit_off, &vec);
    if (rc) return rc;
    rc = nv_sem_resolve_operand(s, rec, base, rec->ops[1], bit_off, &val);
    if (rc) return rc;
    rc = nv_sem_resolve_operand(s, rec, base, rec->ops[2], bit_off, &idx);
    if (rc) return rc;
    const uint32_t vt = nv_sem_value_type_id(&sem->mod, fn, &vec);
    uint32_t elem_type = NVMTL_AIR_SEM_NO_INDEX;
    rc = nv_sem_extractelt_elem_type(&sem->mod, vt, &elem_type);
    if (rc)
        return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint32_t val_t = nv_sem_value_type_id(&sem->mod, fn, &val);
    if (val_t != elem_type)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (vec.kind == NVMTL_AIR_SEM_VALUE_CONSTANT) {
        if (vec.index >= sem->mod.const_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const nvmtl_air_sem_const_t *c = nv_sem_const_at(&sem->mod, vec.index);
        if (c->type_id != vt ||
            (c->kind != NVMTL_AIR_SEM_CONST_VECTOR &&
             c->kind != NVMTL_AIR_SEM_CONST_NULL &&
             c->kind != NVMTL_AIR_SEM_CONST_UNDEF &&
             c->kind != NVMTL_AIR_SEM_CONST_POISON))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    } else if (vec.kind != NVMTL_AIR_SEM_VALUE_ARGUMENT &&
               vec.kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION) {
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    const nvmtl_air_sem_type_t *vty = &sem->mod.types[vt];
    if (idx.kind != NVMTL_AIR_SEM_VALUE_CONSTANT) {
        /* Track G20-A: SCALABLE_CFG dynamic i32/i64 lane index insert. */
        if (!sem->mod.scalable_cfg)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const uint32_t it = nv_sem_value_type_id_ptr(&sem->mod, fn, &idx);
        uint32_t ibits = 0u;
        if (!nv_sem_type_int_bits(&sem->mod, it, &ibits) ||
            (ibits != 32u && ibits != 64u) ||
            !nv_sem_operand_defined(&sem->mod, &idx))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    } else {
        const int ires = nv_sem_extractelt_index(&sem->mod, &idx, vty->elem_count);
        if (ires < 0)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (ires == 0)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    nvmtl_air_sem_inst_t inst;
    memset(&inst, 0, sizeof inst);
    inst.kind = NVMTL_AIR_SEM_INST_INSERTELT;
    inst.type_id = vt;
    inst.operand_count = 3u;
    inst.operands[0] = vec;
    inst.operands[1] = val;
    inst.operands[2] = idx;
    inst.elem_type_id = elem_type;
    rc = nv_sem_inst_append(s, &inst);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    return NVMTL_AIR_DECODE_OK;
}

static uint32_t nv_sem_find_i1_type(const nvmtl_air_sem_module_t *mod)
{
    for (uint32_t i = 0u; i < mod->type_count; i++)
        if (nv_sem_type_is_int(mod, i, 1u)) return i;
    return NVMTL_AIR_SEM_NO_INDEX;
}

static uint32_t nv_sem_find_vector_type(const nvmtl_air_sem_module_t *mod,
                                        uint32_t elem, uint32_t lanes)
{
    for (uint32_t i = 0u; i < mod->type_count; i++) {
        const nvmtl_air_sem_type_t *t = &mod->types[i];
        if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR && t->elem_type == elem &&
            t->elem_count == lanes) return i;
    }
    return NVMTL_AIR_SEM_NO_INDEX;
}

static int nv_sem_shuffle_vector_const_ok(const nvmtl_air_sem_module_t *mod,
                                          const nvmtl_air_sem_value_t *v,
                                          uint32_t want_type)
{
    if (!mod->scalable_cfg || !v ||
        v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
        v->type_id != want_type || want_type >= mod->type_count ||
        v->index >= mod->const_count)
        return 0;
    const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, v->index);
    if (!c || c->type_id != want_type ||
        c->kind != NVMTL_AIR_SEM_CONST_VECTOR)
        return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[want_type];
    if (t->kind != NVMTL_AIR_SEM_TYPE_VECTOR || t->elem_count == 0u ||
        t->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES ||
        t->elem_type >= mod->type_count ||
        c->elem_type != t->elem_type || c->elem_count != t->elem_count)
        return 0;
    const nvmtl_air_sem_type_t *et = &mod->types[t->elem_type];
    uint32_t lane_bits = 0u;
    if (et->kind == NVMTL_AIR_SEM_TYPE_INTEGER) {
        if (et->int_bits == 0u || et->int_bits > 64u) return 0;
        lane_bits = et->int_bits;
    } else if (et->kind == NVMTL_AIR_SEM_TYPE_FLOAT) {
        if (et->float_bits != 32u) return 0;
        lane_bits = 32u;
    } else if (et->kind == NVMTL_AIR_SEM_TYPE_HALF) {
        if (et->float_bits != 16u) return 0;
        lane_bits = 16u;
    } else {
        return 0;
    }
    const uint64_t tags = c->executable ? 0u : c->bits;
    if (c->executable ? (c->bits != 0u)
                      : ((tags >> (2u * t->elem_count)) != 0u))
        return 0;
    const uint64_t mask = lane_bits == 64u
        ? UINT64_MAX : ((UINT64_C(1) << lane_bits) - 1u);
    for (uint32_t i = 0; i < t->elem_count; i++) {
        const uint32_t tag = (uint32_t)((tags >> (2u * i)) & 3u);
        const uint64_t lane = c->elem_bits[i];
        if (tag == 3u || lane > mask || (tag != 0u && lane != 0u))
            return 0;
    }
    return 1;
}

static uint32_t nv_sem_shuffle_type(const nvmtl_air_sem_module_t *mod,
                                    const nvmtl_air_sem_function_t *fn,
                                    const nvmtl_air_sem_value_t *ops)
{
    const uint32_t src_id = nv_sem_value_type_id(mod, fn, &ops[0]);
    const uint32_t mask_id = nv_sem_value_type_id(mod, fn, &ops[2]);
    if (src_id >= mod->type_count || mask_id >= mod->type_count ||
        nv_sem_value_type_id(mod, fn, &ops[1]) != src_id ||
        ops[2].kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
        ops[2].index >= mod->const_count)
        return NVMTL_AIR_SEM_NO_INDEX;
    const nvmtl_air_sem_type_t *src = &mod->types[src_id];
    const nvmtl_air_sem_type_t *mask = &mod->types[mask_id];
    const nvmtl_air_sem_const_t *indices = nv_sem_const_at(mod, ops[2].index);
    if (!indices ||
        src->kind != NVMTL_AIR_SEM_TYPE_VECTOR || src->elem_count == 0u ||
        src->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES ||
        mask->kind != NVMTL_AIR_SEM_TYPE_VECTOR || mask->elem_count == 0u ||
        mask->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES ||
        !nv_sem_type_is_int(mod, mask->elem_type, 32u))
        return NVMTL_AIR_SEM_NO_INDEX;
    if (!nv_sem_operand_defined(mod, &ops[0])) {
        if (ops[0].kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
            !nv_sem_shuffle_vector_const_ok(mod, &ops[0], src_id))
            return NVMTL_AIR_SEM_NO_INDEX;
    }
    if (!nv_sem_operand_defined(mod, &ops[1])) {
        if (ops[1].kind != NVMTL_AIR_SEM_VALUE_CONSTANT || ops[1].index >= mod->const_count)
            return NVMTL_AIR_SEM_NO_INDEX;
        const nvmtl_air_sem_const_t *rhs = nv_sem_const_at(mod, ops[1].index);
        if (!rhs)
            return NVMTL_AIR_SEM_NO_INDEX;
        if (rhs->kind != NVMTL_AIR_SEM_CONST_UNDEF &&
            rhs->kind != NVMTL_AIR_SEM_CONST_POISON &&
            !nv_sem_shuffle_vector_const_ok(mod, &ops[1], src_id))
            return NVMTL_AIR_SEM_NO_INDEX;
    }
    if (mod->scalable_cfg) {
        for (uint32_t oi = 0u; oi < 2u; oi++) {
            if (ops[oi].kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
                ops[oi].index >= mod->const_count)
                continue;
            const nvmtl_air_sem_const_t *oc = nv_sem_const_at(mod, ops[oi].index);
            if (oc && oc->kind == NVMTL_AIR_SEM_CONST_VECTOR &&
                !nv_sem_shuffle_vector_const_ok(mod, &ops[oi], src_id))
                return NVMTL_AIR_SEM_NO_INDEX;
        }
    }
    if (indices->kind == NVMTL_AIR_SEM_CONST_VECTOR) {
        if (indices->elem_count != mask->elem_count ||
            indices->elem_type != mask->elem_type)
            return NVMTL_AIR_SEM_NO_INDEX;
        /* Function-local aggregates preserve undef/poison tags. Require those
         * tags before using a non-executable vector as a shuffle mask. */
        const uint64_t tags = indices->executable ? 0u : indices->bits;
        if (!indices->executable && (tags == 0u || tags >> (2u * mask->elem_count)))
            return NVMTL_AIR_SEM_NO_INDEX;
        for (uint32_t i = 0; i < indices->elem_count; i++) {
            const uint32_t tag = (uint32_t)((tags >> (2u * i)) & 3u);
            const uint64_t lane = indices->elem_bits[i];
            if (tag == 3u || (tag != 0u ? lane != 0u : lane >= 2u * src->elem_count))
                return NVMTL_AIR_SEM_NO_INDEX;
        }
    } else if (indices->kind != NVMTL_AIR_SEM_CONST_NULL || !indices->executable) {
        return NVMTL_AIR_SEM_NO_INDEX;
    }
    return nv_sem_find_vector_type(mod, src->elem_type, mask->elem_count);
}

static int nv_sem_inst_shuffle(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    const nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    if (fn->has_return || rec->count != 3u || rec->payload_kind != NV_PAYLOAD_NONE)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);

    nvmtl_air_sem_inst_t in = {0};
    in.kind = NVMTL_AIR_SEM_INST_SHUFFLEVECTOR;
    in.operand_count = 3u;
    in.elem_type_id = NVMTL_AIR_SEM_NO_INDEX;
    for (uint32_t i = 0; i < in.operand_count; i++) {
        int rc = nv_sem_resolve_operand(s, rec, sem->mod.value_count,
                                        rec->ops[i], bit_off, &in.operands[i]);
        if (rc) return rc;
    }
    in.type_id = nv_sem_shuffle_type(&sem->mod, fn, in.operands);
    if (in.type_id == NVMTL_AIR_SEM_NO_INDEX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    int rc = nv_sem_inst_append(s, &in);
    return rc ? nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off) : rc;
}
static int nv_sem_type_is_vec(const nvmtl_air_sem_module_t *mod, uint32_t tid, uint32_t lanes, uint32_t elem)
{
    return tid < mod->type_count && mod->types[tid].kind == NVMTL_AIR_SEM_TYPE_VECTOR &&
           mod->types[tid].elem_count == lanes && mod->types[tid].elem_type == elem;
}

static int nv_sem_inst_cmp2(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    if (fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, NV_BLOCK_FUNCTION, rec->code, bit_off);
    if ((rec->count != 3u && rec->count != 4u) || rec->payload_kind != NV_PAYLOAD_NONE)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED, NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t base = sem->mod.value_count;
    nvmtl_air_sem_value_t lhs, rhs;
    const uint64_t predicate = rec->ops[2];
    int rc = nv_sem_resolve_operand(s, rec, base, rec->ops[0], bit_off, &lhs);
    if (rc) return rc;
    rc = nv_sem_resolve_operand(s, rec, base, rec->ops[1], bit_off, &rhs);
    if (rc) return rc;
    const uint32_t lt = nv_sem_value_type_id_ptr(&sem->mod, fn, &lhs);
    const uint32_t rt = nv_sem_value_type_id_ptr(&sem->mod, fn, &rhs);
    if (lt >= sem->mod.type_count || lt != rt || predicate > 41u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NV_BLOCK_FUNCTION, rec->code, bit_off);
    const nvmtl_air_sem_type_t *ty = &sem->mod.types[lt];
    int is_float = ty->kind == NVMTL_AIR_SEM_TYPE_FLOAT;
    if (ty->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
        if (ty->elem_type >= sem->mod.type_count) return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NV_BLOCK_FUNCTION, rec->code, bit_off);
        const nvmtl_air_sem_type_t *et = &sem->mod.types[ty->elem_type];
        is_float = et->kind == NVMTL_AIR_SEM_TYPE_FLOAT;
    } else if (ty->kind != NVMTL_AIR_SEM_TYPE_INTEGER && !is_float) {
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    if ((is_float && predicate > 15u) || (!is_float && predicate < 32u))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t flags = rec->count == 4u ? rec->ops[3] : 0u;
    if (rec->count == 4u && (!is_float || !nv_sem_fmf_ok(&sem->mod, flags)))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    uint32_t result = nv_sem_find_i1_type(&sem->mod);
    if (result == NVMTL_AIR_SEM_NO_INDEX) return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (ty->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
        const nvmtl_air_sem_type_t *et = &sem->mod.types[ty->elem_type];
        result = nv_sem_find_vector_type(&sem->mod, result, ty->elem_count);
        if (et->kind != NVMTL_AIR_SEM_TYPE_INTEGER && et->kind != NVMTL_AIR_SEM_TYPE_FLOAT) result = NVMTL_AIR_SEM_NO_INDEX;
    }
    if (result == NVMTL_AIR_SEM_NO_INDEX) return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, NV_BLOCK_FUNCTION, rec->code, bit_off);
    nvmtl_air_sem_inst_t in; memset(&in, 0, sizeof in);
    in.kind = NVMTL_AIR_SEM_INST_CMP; in.type_id = result; in.operand_count = 2u;
    in.operands[0] = lhs; in.operands[1] = rhs; in.opcode = (uint32_t)predicate;
    in.flags = (uint32_t)flags;
    rc = nv_sem_inst_append(s, &in);
    return rc ? nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off) : NVMTL_AIR_DECODE_OK;
}

static int nv_sem_inst_select(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem; nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    if (fn->has_return) return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED, NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI)) return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, NV_BLOCK_FUNCTION, rec->code, bit_off);
    if ((rec->count != 3u && rec->count != 4u) || rec->payload_kind != NV_PAYLOAD_NONE) return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED, NV_BLOCK_FUNCTION, rec->code, bit_off);
    uint64_t sel_fmf = 0u;
    if (rec->count == 4u) {
        sel_fmf = rec->ops[3];
        if (!sem->mod.scalable_cfg)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED, NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (!nv_sem_fmf_ok(&sem->mod, sel_fmf))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    const uint64_t base = sem->mod.value_count; nvmtl_air_sem_value_t c, a, b;
    int rc = nv_sem_resolve_operand(s, rec, base, rec->ops[0], bit_off, &a); if (rc) return rc;
    rc = nv_sem_resolve_operand(s, rec, base, rec->ops[1], bit_off, &b); if (rc) return rc;
    rc = nv_sem_resolve_operand(s, rec, base, rec->ops[2], bit_off, &c); if (rc) return rc;
    const uint32_t ct = nv_sem_value_type_id_ptr(&sem->mod, fn, &c), at = nv_sem_value_type_id_ptr(&sem->mod, fn, &a), bt = nv_sem_value_type_id_ptr(&sem->mod, fn, &b);
    if (at >= sem->mod.type_count || at != bt) return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NV_BLOCK_FUNCTION, rec->code, bit_off);
    const nvmtl_air_sem_type_t *vt = &sem->mod.types[at];
    int cond_ok = nv_sem_type_is_int(&sem->mod, ct, 1u);
    if (vt->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
        if (ct < sem->mod.type_count && sem->mod.types[ct].kind == NVMTL_AIR_SEM_TYPE_VECTOR) cond_ok = sem->mod.types[ct].elem_type == nv_sem_find_i1_type(&sem->mod) && sem->mod.types[ct].elem_count == vt->elem_count;
    }
    if (!cond_ok) return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NV_BLOCK_FUNCTION, rec->code, bit_off);
    nvmtl_air_sem_inst_t in; memset(&in, 0, sizeof in); in.kind = NVMTL_AIR_SEM_INST_SELECT; in.type_id = at; in.operand_count = 3u; in.operands[0]=c; in.operands[1]=a; in.operands[2]=b; in.flags = (uint32_t)sel_fmf;
    rc = nv_sem_inst_append(s, &in); return rc ? nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off) : NVMTL_AIR_DECODE_OK;
}

static int nv_sem_inst_phi(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    if (fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const int scalable_phi = (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_SCALABLE_CFG) != 0;
    const uint32_t phi_limit =
        (scalable_phi && (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT) != 0u)
            ? NVMTL_AIR_SEM_MAX_SCALABLE_PHI_ARMS : NVMTL_AIR_SEM_MAX_PHI_ARMS;
    uint32_t phi_fmf = 0u;
    uint32_t phi_records = rec->count;
    if (scalable_phi) {
        /* Track G18: odd record counts 3..33 (1..16 incoming arms).
         * Track G20-A: an even record count carries the optional trailing
         * fast-math flags operand (FP-typed PHI only); the SCALABLE_CFG
         * static-init path admits up to 128 arms. */
        if (rec->count < 3u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if ((rec->count & 1u) == 0u) {
            if (rec->count < 4u)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
            phi_fmf = (uint32_t)rec->ops[rec->count - 1u];
            if (!nv_sem_fmf_ok(&sem->mod, phi_fmf))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
            phi_records = rec->count - 1u;
        }
        if ((phi_records - 1u) / 2u > phi_limit)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    } else if (rec->count != 3u && rec->count != 5u) {
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    if (sem->cfg_block_index >= fn->block_count || rec->ops[0] > UINT32_MAX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    for (uint32_t pi = 0u; pi < fn->inst_count; pi++)
        if (sem->cfg_inst_block[pi] == sem->cfg_block_index &&
            nv_sem_fn_inst(&sem->mod, fn, pi)->kind != NVMTL_AIR_SEM_INST_PHI)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->ops[0] >= sem->mod.type_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->count != phi_records) {
        uint32_t fbits = 0u, flanes = 0u;
        if (!nv_sem_type_fp_shape(&sem->mod, (uint32_t)rec->ops[0], &fbits, &flanes))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    }

    nvmtl_air_sem_inst_t in = {0};
    nv_phi_arm_t arms[NVMTL_AIR_SEM_MAX_SCALABLE_PHI_ARMS];
    memset(arms, 0, sizeof arms);
    in.kind = NVMTL_AIR_SEM_INST_PHI;
    in.type_id = (uint32_t)rec->ops[0];
    in.operand_count = (phi_records - 1u) / 2u;
    in.opcode = in.operand_count;
    in.flags = phi_fmf;
    int fwd_arm[NVMTL_AIR_SEM_MAX_SCALABLE_PHI_ARMS];
    memset(fwd_arm, 0, sizeof fwd_arm);
    const uint64_t base = sem->mod.value_count;
    for (uint32_t i = 0; i < in.operand_count; i++) {
        const int64_t delta = nv_sem_decode_signed(rec->ops[1u + i * 2u]);
        const uint64_t block = rec->ops[2u + i * 2u];
        if (delta == 0 || block >= fn->block_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (delta > 0) {
            const int rc = nv_sem_resolve_operand(s, rec, base, (uint64_t)delta,
                                                  bit_off, &arms[i].value);
            if (rc) return rc;
            if (nv_sem_value_type_id_ptr(&sem->mod, fn, &arms[i].value) != in.type_id)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
        } else {
            /* Track G20-A: negative signed delta = forward reference to a
             * value defined later in the function; resolved after the body. */
            if (!sem->mod.scalable_cfg)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
            const int64_t abs64 = (int64_t)base - delta;
            if (abs64 < (int64_t)base ||
                abs64 >= (int64_t)base + (int64_t)nv_sem_inst_limit(sem))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
            memset(&arms[i].value, 0, sizeof arms[i].value);
            arms[i].value.kind = NVMTL_AIR_SEM_VALUE_NONE;
            arms[i].value.type_id = in.type_id;
            arms[i].value.index = (uint32_t)abs64;
            fwd_arm[i] = 1;
        }
        arms[i].block = (uint32_t)block;
    }
    if (in.operand_count <= 2u) {
        /* Legacy inline representation keeps the public instruction layout
         * and text output byte-compatible for one- and two-arm PHIs. */
        for (uint32_t i = 0; i < in.operand_count; i++)
            in.operands[i] = arms[i].value;
        in.align = arms[0].block;
        in.addrspace = in.operand_count > 1u ? arms[1].block : 0u;
        in.elem_type_id = 0u;
    } else {
        if (!nv_sem_ensure_cfg_storage(&sem->mod))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_NOMEM,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const uint32_t start = nv_cfg_priv(&sem->mod)->phi_arm_count;
        if (in.operand_count > NV_PHI_ARM_POOL_SIZE - start)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        for (uint32_t i = 0; i < in.operand_count; i++)
            nv_cfg_priv(&sem->mod)->phi_arms[start + i] = arms[i];
        nv_cfg_priv(&sem->mod)->phi_arm_count += in.operand_count;
        in.elem_type_id = start;
        in.align = 0u;
        in.addrspace = 0u;
    }
    const int rc = nv_sem_inst_append(s, &in);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    uint32_t nfwd = 0u;
    for (uint32_t i = 0; i < in.operand_count; i++) nfwd += (uint32_t)fwd_arm[i];
    if (nfwd > 0u) {
        if (!nv_sem_ensure_cfg_storage(&sem->mod))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_NOMEM,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        struct nv_cfg_storage_private *priv = nv_cfg_priv(&sem->mod);
        if (priv->phi_fwd_count > NV_PHI_FWD_MAX ||
            nfwd > NV_PHI_FWD_MAX - priv->phi_fwd_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        for (uint32_t i = 0; i < in.operand_count; i++) {
            if (!fwd_arm[i]) continue;
            nv_phi_fwd_t *e = &priv->phi_fwd[priv->phi_fwd_count++];
            e->inst_index = fn->inst_count - 1u;
            e->arm = i;
            e->abs_id = arms[i].value.index;
        }
    }
    return NVMTL_AIR_DECODE_OK;
}

/* Track G20-A: bounded SCALABLE_CFG flattened GEP arity (up to 64 operands,
 * 61 indices); legacy modes keep the pinned 6-operand bound. */
#define NV_SEM_MAX_SCALABLE_GEP_OPERANDS 64u

static int nv_sem_gep_flags(uint64_t wire, uint32_t *flags)
{
    switch (wire) {
    case NV_GEP_WIRE_FLAGS_NONE:
        *flags = 0u;
        break;
    case NV_GEP_WIRE_FLAGS_LEGACY_INBOUNDS:
    case NV_GEP_WIRE_FLAGS_INBOUNDS:
        *flags = NVMTL_AIR_SEM_INST_FLAG_INBOUNDS;
        break;
    case NV_GEP_WIRE_FLAGS_NUW:
        *flags = NVMTL_AIR_SEM_INST_FLAG_NUW;
        break;
    case NV_GEP_WIRE_FLAGS_INBOUNDS_NUW:
        *flags = NVMTL_AIR_SEM_INST_FLAG_INBOUNDS | NVMTL_AIR_SEM_INST_FLAG_NUW;
        break;
    default:
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    }
    return NVMTL_AIR_DECODE_OK;
}

static uint32_t nv_sem_gep_result_element(const nvmtl_air_sem_module_t *mod,
                                          const nvmtl_air_sem_function_t *fn,
                                          uint32_t source,
                                          const nvmtl_air_sem_value_t *indices,
                                          uint32_t index_count, uint32_t *field_index)
{
    uint32_t cur = source;
    *field_index = 0u;
    for (uint32_t i = 0; i < index_count; i++) {
        const nvmtl_air_sem_value_t *idx = &indices[i];
        const uint32_t it = nv_sem_value_type_id(mod, fn, idx);
        if (cur >= mod->type_count || !nv_sem_type_int_bits(mod, it, NULL) ||
            !nv_sem_operand_defined(mod, idx))
            return NVMTL_AIR_SEM_NO_INDEX;
        if (i == 0u) continue;
        const nvmtl_air_sem_type_t *ct = &mod->types[cur];
        if (ct->kind == NVMTL_AIR_SEM_TYPE_STRUCT) {
            if (ct->field_count > NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS ||
                !nv_sem_type_is_int(mod, it, 32u) ||
                idx->kind != NVMTL_AIR_SEM_VALUE_CONSTANT || idx->index >= mod->const_count)
                return NVMTL_AIR_SEM_NO_INDEX;
            const nvmtl_air_sem_const_t *ic = nv_sem_const_at(mod, idx->index);
            if ((ic->kind != NVMTL_AIR_SEM_CONST_INTEGER &&
                 ic->kind != NVMTL_AIR_SEM_CONST_NULL) || ic->signed_value < 0 ||
                (uint64_t)ic->signed_value >= ct->field_count)
                return NVMTL_AIR_SEM_NO_INDEX;
            *field_index = (uint32_t)ic->signed_value;
            cur = ct->field_types[*field_index];
        } else if (ct->kind == NVMTL_AIR_SEM_TYPE_ARRAY || ct->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
            cur = ct->elem_type;
        } else {
            return NVMTL_AIR_SEM_NO_INDEX;
        }
    }
    return cur < mod->type_count ? cur : NVMTL_AIR_SEM_NO_INDEX;
}

static int nv_sem_inst_gep(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    if (fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if ((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI) &&
        rec->count >= 4u) {
        /* The bitstream reader flattens an abbreviated index array into
         * ops[] and bounds the resulting count before dispatch. SCALABLE_CFG
         * lifts the flattened arity from 6 to a bounded 64 operands while
         * legacy modes keep the pinned 6-operand bound. */
        const uint32_t max_ops = sem->mod.scalable_cfg
            ? NV_SEM_MAX_SCALABLE_GEP_OPERANDS
            : NVMTL_AIR_SEM_MAX_INST_OPERANDS + 2u;
        if (rec->count > max_ops)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (rec->ops[1] > UINT32_MAX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NV_BLOCK_FUNCTION, rec->code, bit_off);
        uint32_t flags = 0u;
        int rc = nv_sem_gep_flags(rec->ops[0], &flags);
        if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
        const uint32_t source = (uint32_t)rec->ops[1];
        nv_gep_layout_t layout;
        uint32_t ancestors[NV_DCONST_MAX_GEP_DEPTH];
        rc = nv_gep_layout_rec(sem->mod.types, sem->mod.type_count, source,
                                   0u, ancestors, &layout);
        if (rc || layout.size == 0u)
            return nv_sem_fail(s, rc ? rc : NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const uint64_t base = sem->mod.value_count;
        nvmtl_air_sem_value_t ptr;
        rc = nv_sem_resolve_mem_operand(s, rec, base, rec->ops[2], bit_off, &ptr);
        if (rc) return rc;
        uint32_t pt = nv_sem_value_type_id(&sem->mod, fn, &ptr);
        /* Track G20-D2: a GEP rooted directly at an addrspace(2) GLOBALVAR
         * uses the pointer-to-storage type (matching select/call pointer
         * operands), not the raw storage type carried by the global value. */
        if (ptr.kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR &&
            ptr.index < sem->mod.global_count) {
            const nvmtl_air_sem_global_t *gg = &sem->mod.globals[ptr.index];
            pt = nv_sem_mod_find_pointer_type(&sem->mod, gg->type_id, gg->addrspace);
        }
        if (pt >= sem->mod.type_count || sem->mod.types[pt].kind != NVMTL_AIR_SEM_TYPE_POINTER ||
            (sem->mod.types[pt].pointee_type != NVMTL_AIR_SEM_NO_INDEX &&
             sem->mod.types[pt].pointee_type != source))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NV_BLOCK_FUNCTION, rec->code, bit_off);
        const uint32_t index_count = rec->count - 3u;
        nvmtl_air_sem_value_t idxv[NV_SEM_MAX_SCALABLE_GEP_OPERANDS - 3u];
        for (uint32_t j = 0u; j < index_count; j++) {
            rc = nv_sem_resolve_operand(s, rec, base, rec->ops[3u + j], bit_off, &idxv[j]);
            if (rc) return rc;
        }
        uint32_t field_index;
        const uint32_t cur = nv_sem_gep_result_element(&sem->mod, fn, source, idxv,
                                                       index_count, &field_index);
        if (cur == NVMTL_AIR_SEM_NO_INDEX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        uint32_t result = NVMTL_AIR_SEM_NO_INDEX;
        if (sem->mod.types[pt].pointee_type == NVMTL_AIR_SEM_NO_INDEX) {
            result = pt;
        } else {
            for (uint32_t ti = 0u; ti < sem->mod.type_count; ti++) {
                const nvmtl_air_sem_type_t *tt = &sem->mod.types[ti];
                if (tt->kind == NVMTL_AIR_SEM_TYPE_POINTER &&
                    tt->addrspace == sem->mod.types[pt].addrspace &&
                    tt->pointee_type == cur) {
                    result = ti;
                    break;
                }
            }
            if (result == NVMTL_AIR_SEM_NO_INDEX && sem->mod.scalable_cfg) {
                for (uint32_t ti = 0u; ti < sem->mod.type_count; ti++) {
                    const nvmtl_air_sem_type_t *tt = &sem->mod.types[ti];
                    if (tt->kind == NVMTL_AIR_SEM_TYPE_POINTER &&
                        tt->addrspace == sem->mod.types[pt].addrspace &&
                        tt->pointee_type == NVMTL_AIR_SEM_NO_INDEX) {
                        result = ti;
                        break;
                    }
                }
            }
        }
        if (result == NVMTL_AIR_SEM_NO_INDEX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NV_BLOCK_FUNCTION, rec->code, bit_off);
        nvmtl_air_sem_value_t all_ops[NV_SEM_MAX_SCALABLE_GEP_OPERANDS - 2u];
        all_ops[0] = ptr;
        for (uint32_t j = 0u; j < index_count; j++) all_ops[j + 1u] = idxv[j];
        nvmtl_air_sem_inst_t in; memset(&in, 0, sizeof in);
        in.kind = NVMTL_AIR_SEM_INST_GEP;
        in.type_id = result;
        in.opcode = field_index;
        in.flags = flags;
        in.addrspace = sem->mod.types[pt].addrspace;
        in.elem_type_id = source;
        const int op_rc = nv_sem_inst_set_operands(sem, &in, all_ops,
                                                   rec->count - 2u);
        if (op_rc)
            return nv_sem_fail(s, op_rc == -2
                                      ? NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT
                                      : op_rc == -3 ? NVMTL_AIR_DECODE_ERR_NOMEM
                                                    : NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        rc = nv_sem_inst_append(s, &in);
        return rc ? nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off) : NVMTL_AIR_DECODE_OK;
    }
    if (rec->count < 4u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    /* Item 384 (ported canonical Item 327): the 5-operand struct GEP is only
     * admitted under the VERTEX_VBO|FLOAT_VECTOR vertex-color subset. */
    const int struct_gep = ((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO) &&
                            (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR) &&
                            rec->count == 5u);
    /* Item 392 merge: the Item 384/327 guarded struct interpolation subset is
     * single-block only. Item 382 multi-block CFG must not absorb it; branch
     * pseudo-instructions are never treated as straight-line interpolation. */
    if (struct_gep && fn->block_count != 1u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->count != 4u && !struct_gep)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    uint32_t flags = 0u;
    int rc = nv_sem_gep_flags(rec->ops[0], &flags);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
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
    rc = nv_sem_resolve_operand(s, rec, base, rec->ops[2], bit_off, &ptr);
    if (rc) return rc;
    rc = nv_sem_resolve_operand(s, rec, base, rec->ops[3], bit_off, &idx);
    if (rc) return rc;
    const uint32_t pt = nv_sem_value_type_id(&sem->mod, fn, &ptr);
    const uint32_t it = nv_sem_value_type_id(&sem->mod, fn, &idx);
    if (!nv_sem_type_is_ptr_as1(&sem->mod, pt) ||
        !nv_sem_inst_pointer_kind_ok(&sem->mod, fn, &ptr) ||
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
        const nvmtl_air_sem_const_t *fc = nv_sem_const_at(&sem->mod, field.index);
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

/* Track G20-A: generic aggregate EXTRACTVAL (FUNCTION_BLOCK record 26,
 * [aggregate_rel, index...]) for SCALABLE_CFG. The aggregate must be a
 * validated struct/array/vector value (call result, instruction, argument or
 * constant); every literal index is bounds-checked against the current type
 * and the leaf type becomes the result type. */
static int nv_sem_inst_extractval(nv_state_t *s, const nv_record_t *rec,
                                  size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    if (fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->payload_kind != NV_PAYLOAD_NONE || rec->count < 2u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t base = (uint64_t)sem->mod.value_count;
    nvmtl_air_sem_value_t agg;
    int rc = nv_sem_resolve_operand(s, rec, base, rec->ops[0], bit_off, &agg);
    if (rc) return rc;
    uint32_t cur = nv_sem_value_type_id_ptr(&sem->mod, fn, &agg);
    if (cur >= sem->mod.type_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint32_t nindices = rec->count - 1u;
    if (nindices > 16u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    for (uint32_t k = 0u; k < nindices; k++) {
        const uint64_t raw_index = rec->ops[1u + k];
        if (raw_index > UINT32_MAX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (cur >= sem->mod.type_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const nvmtl_air_sem_type_t *ct = &sem->mod.types[cur];
        if (ct->kind == NVMTL_AIR_SEM_TYPE_STRUCT) {
            if (raw_index >= ct->field_count)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
            cur = ct->field_types[(uint32_t)raw_index];
        } else if (ct->kind == NVMTL_AIR_SEM_TYPE_ARRAY ||
                   ct->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
            const uint64_t bound = ct->kind == NVMTL_AIR_SEM_TYPE_ARRAY
                ? ct->array_len : ct->elem_count;
            if (raw_index >= bound)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
            cur = ct->elem_type;
        } else {
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        }
    }
    if (cur >= sem->mod.type_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    nvmtl_air_sem_inst_t inst;
    memset(&inst, 0, sizeof inst);
    inst.kind = NVMTL_AIR_SEM_INST_EXTRACTVALUE;
    inst.type_id = cur;
    inst.elem_type_id = NVMTL_AIR_SEM_NO_INDEX;
    if (nindices == 1u) {
        inst.operand_count = 1u;
        inst.operands[0] = agg;
        inst.opcode = (uint32_t)rec->ops[1];
    } else {
        nvmtl_air_sem_value_t all_ops[1u + 16u];
        memset(all_ops, 0, sizeof all_ops);
        all_ops[0] = agg;
        for (uint32_t k = 0u; k < nindices; k++) {
            all_ops[1u + k].kind = NVMTL_AIR_SEM_VALUE_NONE;
            all_ops[1u + k].index = (uint32_t)rec->ops[1u + k];
        }
        const int op_rc = nv_sem_inst_set_operands(sem, &inst, all_ops,
                                                   1u + nindices);
        if (op_rc)
            return nv_sem_fail(s, op_rc == -2 ? NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT
                                              : op_rc == -3 ? NVMTL_AIR_DECODE_ERR_NOMEM
                                                            : NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        inst.opcode = (uint32_t)rec->ops[1];
    }
    rc = nv_sem_inst_append(s, &inst);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_inst_insertvalue(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    if (fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (!sem->mod.scalable_cfg && fn->block_count != 1u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (!sem->mod.scalable_cfg && rec->count != 3u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->payload_kind != NV_PAYLOAD_NONE || rec->count < 3u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t base = (uint64_t)sem->mod.value_count;
    nvmtl_air_sem_value_t agg, val;
    int rc = nv_sem_resolve_operand(s, rec, base, rec->ops[0], bit_off, &agg);
    if (rc) return rc;
    rc = nv_sem_resolve_operand(s, rec, base, rec->ops[1], bit_off, &val);
    if (rc) return rc;
    const uint32_t at = nv_sem_value_type_id(&sem->mod, fn, &agg);
    const uint32_t vt = nv_sem_value_type_id(&sem->mod, fn, &val);
    if (at >= sem->mod.type_count ||
        (sem->mod.types[at].kind != NVMTL_AIR_SEM_TYPE_STRUCT &&
         sem->mod.types[at].kind != NVMTL_AIR_SEM_TYPE_ARRAY &&
         sem->mod.types[at].kind != NVMTL_AIR_SEM_TYPE_VECTOR))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    /* Track G20-A: scalable insertvalue accepts nested aggregate index paths
     * (struct field + array/vector element indices) in the flattened record
     * form [agg, val, index...]; legacy keeps the single-index subset and its
     * guarded aggregate shapes. */
    uint32_t field_index = 0u;
    uint32_t leaf_type = at;
    const uint32_t nindices = rec->count - 2u;
    for (uint32_t k = 0u; k < nindices; k++) {
        const uint64_t raw_index = rec->ops[2u + k];
        if (raw_index > UINT32_MAX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (leaf_type >= sem->mod.type_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const nvmtl_air_sem_type_t *lt = &sem->mod.types[leaf_type];
        if (lt->kind == NVMTL_AIR_SEM_TYPE_STRUCT) {
            if (raw_index >= lt->field_count)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
            field_index = (uint32_t)raw_index;
            leaf_type = lt->field_types[field_index];
        } else if (lt->kind == NVMTL_AIR_SEM_TYPE_ARRAY ||
                   lt->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
            const uint64_t bound = lt->kind == NVMTL_AIR_SEM_TYPE_ARRAY
                ? lt->array_len : lt->elem_count;
            if (raw_index >= bound)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
            leaf_type = lt->elem_type;
        } else {
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        }
    }
    const int packed_varyings = (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI) &&
                                nv_sem_type_is_packed_varyings(&sem->mod, at);
    const int vertex_output = at < sem->mod.type_count &&
                              nv_sem_is_scalable_vertex_output(sem, at);
    if (!sem->mod.scalable_cfg &&
        (!packed_varyings && !vertex_output &&
         !nv_sem_type_is_struct2vec4f32(&sem->mod, at)))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (vt != leaf_type)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (agg.kind == NVMTL_AIR_SEM_VALUE_CONSTANT) {
        if (agg.index >= sem->mod.const_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const nvmtl_air_sem_const_t *ac = nv_sem_const_at(&sem->mod, agg.index);
        if (ac->kind != NVMTL_AIR_SEM_CONST_UNDEF &&
            !(sem->mod.scalable_cfg && ac->kind == NVMTL_AIR_SEM_CONST_POISON))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    } else if (agg.kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION) {
        if (agg.index >= fn->inst_count ||
            nv_sem_fn_inst(&sem->mod, fn, agg.index)->kind != NVMTL_AIR_SEM_INST_INSERTVALUE ||
            nv_sem_fn_inst(&sem->mod, fn, agg.index)->type_id != at)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    } else if (!(sem->mod.scalable_cfg && agg.kind == NVMTL_AIR_SEM_VALUE_ARGUMENT)) {
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    if (sem->mod.scalable_cfg) {
        if (!nv_sem_operand_defined(&sem->mod, &val))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    } else if ((packed_varyings || vertex_output)
            ? !nv_sem_operand_defined(&sem->mod, &val)
            : (val.kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION || val.index >= fn->inst_count ||
               nv_sem_fn_inst(&sem->mod, fn, val.index)->kind != NVMTL_AIR_SEM_INST_LOAD ||
               nv_sem_fn_inst(&sem->mod, fn, val.index)->type_id != vt))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    nvmtl_air_sem_inst_t inst;
    memset(&inst, 0, sizeof inst);
    inst.kind = NVMTL_AIR_SEM_INST_INSERTVALUE;
    inst.type_id = at;
    inst.opcode = field_index;
    inst.elem_type_id = NVMTL_AIR_SEM_NO_INDEX;
    if (nindices == 1u) {
        inst.operand_count = 2u;
        inst.operands[0] = agg;
        inst.operands[1] = val;
        /* Track G20-D2: keep the exact single index for array/vector
         * aggregates too (field_index stays 0 for non-struct paths). */
        inst.opcode = (uint32_t)rec->ops[2];
    } else {
        nvmtl_air_sem_value_t all_ops[2u + 16u];
        if (nindices > 16u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        memset(all_ops, 0, sizeof all_ops);
        all_ops[0] = agg;
        all_ops[1] = val;
        for (uint32_t k = 0u; k < nindices; k++) {
            all_ops[2u + k].kind = NVMTL_AIR_SEM_VALUE_NONE;
            all_ops[2u + k].index = (uint32_t)rec->ops[2u + k];
        }
        const int op_rc = nv_sem_inst_set_operands(sem, &inst, all_ops,
                                                   2u + nindices);
        if (op_rc)
            return nv_sem_fail(s, op_rc == -2 ? NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT
                                              : op_rc == -3 ? NVMTL_AIR_DECODE_ERR_NOMEM
                                                            : NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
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
    const nvmtl_air_sem_value_t *v = nv_sem_mod_value(mod, m->value_id);
    if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
        v->index >= mod->const_count)
        return 0;
    const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, v->index);
    if (!c->executable || c->bit_width != 32u ||
        c->type_id != m->value_type_id || v->type_id != m->value_type_id ||
        (c->kind != NVMTL_AIR_SEM_CONST_INTEGER &&
         !(c->kind == NVMTL_AIR_SEM_CONST_NULL && c->bits == 0u &&
           c->signed_value == 0)))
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
    const nvmtl_air_sem_function_t *fn = &mod->functions[mod->air_entry_function];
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
        const nvmtl_air_sem_inst_t *in = nv_sem_fn_inst(mod, fn, v->index);
        if (in->kind != NVMTL_AIR_SEM_INST_GEP || in->operand_count != 2u)
            return 0;
        return nv_sem_pointer_root_arg(mod, fn, &in->operands[0], depth + 1u,
                                       root);
    }
    return 0;
}

/* Item 372: bounds-checked access to a metadata node operand. The first 16
 * operands stay inline; a larger indexed node stores operands 16..count-1 in
 * the module's shared bounded tail pool at node_operand_offset. Both the
 * offset bound and the relative index are checked with subtraction so a
 * corrupt/overflowing offset can never wrap or read past the pool. */
static int nv_sem_md_operand_at(const nvmtl_air_sem_module_t *mod,
                                const nvmtl_air_sem_md_t *m, uint32_t i,
                                int32_t *out)
{
    return nullarc_sem_md_operand_at(mod, m, i, out) != NULL;
}

/* Track G20-D2: mutable companion of nv_sem_md_operand_at that writes a
 * metadata node operand through the active SCALABLE_CFG side pool. */
static int nv_sem_md_operand_set(nvmtl_air_sem_module_t *mod,
                                 nvmtl_air_sem_md_t *m, uint32_t i, int32_t value)
{
    if (!mod || !m || i >= m->operand_count) return 0;
    if (i < NVMTL_AIR_SEM_MAX_MD_OPERANDS) {
        m->operands[i] = value;
        return 1;
    }
    if (m->node_operand_offset == NVMTL_AIR_SEM_NO_INDEX) return 0;
    const uint32_t rel = i - NVMTL_AIR_SEM_MAX_MD_OPERANDS;
    const struct nvmtl_air_sem_cfg_storage *st = mod->cfg_storage;
    if (st && st->md_node_operand_pool) {
        if (m->node_operand_offset > st->md_node_operand_pool_count ||
            rel >= st->md_node_operand_pool_count - m->node_operand_offset)
            return 0;
        st->md_node_operand_pool[m->node_operand_offset + rel] = value;
        return 1;
    }
    if (m->node_operand_offset > mod->md_node_operand_pool_count ||
        rel >= mod->md_node_operand_pool_count - m->node_operand_offset)
        return 0;
    mod->md_node_operand_pool[m->node_operand_offset + rel] = value;
    return 1;
}

/* Track G20-A: resolve the tail-pool base/count for the active decode mode.
 * SCALABLE_CFG decodes always back metadata tail operands with the bounded
 * cfg_storage side pool so the legacy 1024-entry public pool stays untouched. */
static int32_t *nv_sem_md_pool_mut(nv_sem_state_t *sem, uint32_t *cap)
{
    if (sem->mod.scalable_cfg) {
        if (!sem->mod.cfg_storage &&
            !nv_sem_ensure_cfg_storage(&sem->mod))
            return NULL;
        if (cap) *cap = NVMTL_AIR_SEM_MAX_SCALABLE_MD_NODE_POOL;
        return nv_cfg_priv(&sem->mod)->md_node_pool;
    }
    if (cap) *cap = NVMTL_AIR_SEM_MAX_MD_NODE_POOL;
    return sem->mod.md_node_operand_pool;
}

static uint32_t *nv_sem_md_pool_count_mut(nv_sem_state_t *sem)
{
    return sem->mod.scalable_cfg
        ? &sem->mod.cfg_storage->md_node_operand_pool_count
        : &sem->mod.md_node_operand_pool_count;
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
            int32_t v;
            if (!nv_sem_md_operand_at(mod, m, j, &v))
                return;
            if (v >= 0)
                nv_sem_md_mark(mod, v, marked, depth + 1u);
        }
    }
}

static int nv_sem_validate_buffer_meta(nv_state_t *s, const nvmtl_air_sem_md_t *inputs,
                                       const nvmtl_air_sem_md_t *outputs)
{
    nv_sem_state_t *sem = s->sem;
    const nvmtl_air_sem_module_t *mod = &sem->mod;
    nvmtl_air_sem_function_t *fn = &sem->mod.functions[sem->mod.air_entry_function];
    if (sem->named_stage != NVMTL_AIR_SEM_STAGE_KERNEL)
        return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    if (outputs->operand_count != 0u)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    if (inputs->operand_count != fn->param_count)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    uint32_t buffers = 0u;
    for (uint32_t i = 0; i < fn->param_count; i++) {
        int32_t opidx = -1;
        if (!nv_sem_md_operand_at(mod, inputs, i, &opidx) ||
            opidx < 0 || (uint32_t)opidx >= mod->md_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const uint32_t ordinal = buffers;
        int rc = nv_sem_validate_arg_desc(s, i, opidx, ordinal,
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
            const nvmtl_air_sem_inst_t *in = nv_sem_fn_inst(mod, fn, i);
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
    for (uint32_t i = 0; i < mod->md_named_ref_count; i++)
        nv_sem_md_mark(mod, (int32_t)mod->md_named_refs[i], marked, 0u);
    for (uint32_t i = 0; i < mod->md_attachment_count; i++) {
        const nvmtl_air_sem_md_attachment_t *at = &mod->md_attachments[i];
        nv_sem_md_mark(mod, (int32_t)at->metadata_index, marked, 0u);
        /* Apple AIR's attachment metadata IDs reserve an ID before an
         * attached function-local distinct node is published. Admit that
         * adjacent node only for the measured alias metadata kinds. */
        if (at->kind_id < mod->metadata_kind_count &&
            (strcmp(mod->metadata_kind_names[at->kind_id], "tbaa") == 0 ||
             strcmp(mod->metadata_kind_names[at->kind_id], "alias.scope") == 0 ||
             strcmp(mod->metadata_kind_names[at->kind_id], "noalias") == 0) &&
            at->metadata_index + 1u < mod->md_count)
            nv_sem_md_mark(mod, (int32_t)(at->metadata_index + 1u), marked, 0u);
    }
    for (uint32_t i = 0; i < mod->md_count; i++) {
        if (!marked[i])
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    }
    return NVMTL_AIR_DECODE_OK;
}

/* Item 357: read-only prior-value resolution for module-level block 11.
 * Mirrors the Item 347 replay convention: module GLOBALVAR values carry the
 * pointer type to their declared value type/address space when such a pointer
 * type exists (falling back to the declared type), FUNCTION values carry the
 * pointer-to-function type when present (address space 0, then 2, else the
 * function type), and earlier constants report their stored type_id with
 * is_constant = 1. Nothing is mutated. */
static uint32_t nv_sem_find_pointer_type(const nv_sem_state_t *sem,
                                         uint32_t pointee,
                                         uint32_t addrspace)
{
    for (uint32_t i = 0u; i < sem->mod.type_count; i++) {
        const nvmtl_air_sem_type_t *t = &sem->mod.types[i];
        if (t->kind == NVMTL_AIR_SEM_TYPE_POINTER &&
            t->pointee_type == pointee && t->addrspace == addrspace)
            return i;
    }
    return NVMTL_AIR_SEM_NO_INDEX;
}

static int nv_sem_const_resolve_prior(void *ctx, uint32_t value_id,
                                      uint32_t *type_id_out,
                                      uint32_t *is_constant_out)
{
    nv_sem_state_t *sem = (nv_sem_state_t *)ctx;
    if (!sem || !type_id_out || !is_constant_out) return -1;
    if (value_id >= sem->mod.value_count) return -1;
    const nvmtl_air_sem_value_t *v = nv_sem_value(sem, value_id);
    if (v->kind == NVMTL_AIR_SEM_VALUE_NONE) return -1;
    uint32_t tid = v->type_id;
    uint32_t is_const = 0u;
    if (v->kind == NVMTL_AIR_SEM_VALUE_CONSTANT) {
        if (v->index >= sem->mod.const_count) return -1;
        const nvmtl_air_sem_const_t *c = nv_sem_const_at(&sem->mod, v->index);
        if (c->type_id >= sem->mod.type_count) return -1;
        tid = c->type_id;
        is_const = 1u;
    } else if (v->kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR) {
        if (v->index >= sem->mod.global_count) return -1;
        const nvmtl_air_sem_global_t *g = &sem->mod.globals[v->index];
        if (g->type_id >= sem->mod.type_count) return -1;
        const uint32_t pt =
            nv_sem_find_pointer_type(sem, g->type_id, g->addrspace);
        tid = (pt != NVMTL_AIR_SEM_NO_INDEX) ? pt : g->type_id;
    } else if (v->kind == NVMTL_AIR_SEM_VALUE_FUNCTION) {
        uint32_t pt = nv_sem_find_pointer_type(sem, v->type_id, 0u);
        if (pt == NVMTL_AIR_SEM_NO_INDEX)
            pt = nv_sem_find_pointer_type(sem, v->type_id, 2u);
        tid = (pt != NVMTL_AIR_SEM_NO_INDEX) ? pt : v->type_id;
    }
    if (tid >= sem->mod.type_count) return -1;
    *type_id_out = tid;
    *is_constant_out = is_const;
    return 0;
}

/* Resolve a decoded ZERO/INTEGER constant for a restricted GEP index
 * below view.value_base. */
static int nv_sem_const_resolve_prior_value(void *ctx, uint32_t value_id,
                                            uint32_t *type_id_out,
                                            uint32_t *kind_out,
                                            uint64_t *bits_out,
                                            int64_t *signed_value_out)
{
    nv_sem_state_t *sem = (nv_sem_state_t *)ctx;
    if (!sem || !type_id_out || !kind_out || !bits_out || !signed_value_out)
        return -1;
    if (value_id >= sem->mod.value_count) return -1;
    const nvmtl_air_sem_value_t *v = nv_sem_value(sem, value_id);
    if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT) return -1;
    if (v->index >= sem->mod.const_count) return -1;
    const nvmtl_air_sem_const_t *c = nv_sem_const_at(&sem->mod, v->index);
    if (c->type_id >= sem->mod.type_count) return -1;
    if (c->kind == NVMTL_AIR_SEM_CONST_NULL) {
        *kind_out = NV_DCONST_KIND_ZERO;
        *bits_out = 0u;
        *signed_value_out = 0;
    } else if (c->kind == NVMTL_AIR_SEM_CONST_INTEGER) {
        *kind_out = NV_DCONST_KIND_INTEGER;
        *bits_out = c->bits;
        *signed_value_out = c->signed_value;
    } else {
        return -1;
    }
    *type_id_out = c->type_id;
    return 0;
}

static int nv_sem_module_const_begin(nv_sem_state_t *sem)
{
    nv_dconst_view_t view;
    memset(&view, 0, sizeof view);
    view.types = sem->mod.types;
    view.type_count = sem->mod.type_count;
    view.value_base = sem->mod.value_count;
    view.resolve_prior = nv_sem_const_resolve_prior;
    view.resolve_ctx = sem;
    view.resolve_prior_value = nv_sem_const_resolve_prior_value;
    const int rc = nv_dconst_init(&sem->mod_const, &view);
    if (rc != NVMTL_AIR_DECODE_OK) return rc;
    sem->mod_const.scalable = sem->mod.scalable_cfg ? 1u : 0u;
    sem->mod_const_active = 1;
    sem->mod_const_value_base = sem->mod.value_count;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_module_const_end(nv_sem_state_t *sem)
{
    if (!sem->mod_const_active) return NVMTL_AIR_DECODE_OK;
    nvmtl_air_decode_error_t cerr;
    memset(&cerr, 0, sizeof cerr);
    const int rc = nv_dconst_finalize(&sem->mod_const, &cerr);
    sem->mod_const_active = 0;
    return rc;
}

/* Blocks are delimited by explicit branch records, with a terminal RET kept
 * separately by the decoder. The admitted subset has one return and no loops. */
static int nv_sem_is_branch(const nvmtl_air_sem_inst_t *in)
{
    return in->kind == NVMTL_AIR_SEM_INST_BR || in->kind == NVMTL_AIR_SEM_INST_CBR ||
           in->kind == NVMTL_AIR_SEM_INST_SWITCH;
}

static const nv_switch_case_t *nv_sem_switch_cases(const nvmtl_air_sem_module_t *mod,
                                                   const nvmtl_air_sem_inst_t *in)
{
    return nv_cfg_priv(mod)->cases + in->elem_type_id;
}

static uint32_t nv_sem_successors(const nvmtl_air_sem_inst_t *in)
{
    if (!in) return 0u;
    if (in->kind == NVMTL_AIR_SEM_INST_SWITCH) return in->opcode + 1u;
    return in->kind == NVMTL_AIR_SEM_INST_CBR ? 2u : 1u;
}

static uint32_t nv_sem_successor(const nvmtl_air_sem_module_t *mod,
                                 const nvmtl_air_sem_inst_t *in, uint32_t edge)
{
    if (in->kind == NVMTL_AIR_SEM_INST_BR) return in->operands[0].index;
    if (edge == 0u || in->kind == NVMTL_AIR_SEM_INST_CBR) return in->operands[edge + 1u].index;
    return nv_sem_switch_cases(mod, in)[edge - 1u].target;
}

typedef struct {
    uint32_t start;
    uint32_t end;       /* exclusive: includes the branch, if present */
    uint32_t indegree;
    uint32_t predecessor_count;
} nv_cfg_block_t;

/* Edges are visited as encoded, including repeated switch targets. A unique
 * predecessor count is maintained separately for PHI validation. */
static int nv_cfg_order(const nvmtl_air_sem_module_t *mod, const nvmtl_air_sem_function_t *fn,
                         nv_cfg_block_t *blocks, uint32_t *order)
{
    const uint32_t n = fn->block_count;
    uint32_t block = 0u;
    for (uint32_t i = 0u; i < fn->inst_count; i++) {
        const nvmtl_air_sem_inst_t *in = nv_sem_fn_inst(mod, fn, i);
        if (!in || in->kind == NVMTL_AIR_SEM_INST_UNKNOWN)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (!nv_sem_is_branch(in)) continue;
        if (block + 1u >= n || in->value_id != NVMTL_AIR_SEM_NO_INDEX)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        blocks[block++].end = i + 1u;
        blocks[block].start = i + 1u;
        for (uint32_t edge = 0u; edge < nv_sem_successors(in); edge++) {
            const uint32_t target = nv_sem_successor(mod, in, edge);
            if (target >= n) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            blocks[target].indegree++;
        }
    }
    if (block + 1u != n) return NVMTL_AIR_DECODE_ERR_MALFORMED;
    blocks[block].end = fn->inst_count;
    if (blocks[0].indegree != 0u) return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    order[0] = 0u;
    uint32_t tail = 1u;
    for (uint32_t head = 0u; head < tail; head++) {
        const uint32_t from = order[head];
        if (from == n - 1u) continue;
        const nvmtl_air_sem_inst_t *in = nv_sem_fn_inst(mod, fn, blocks[from].end - 1u);
        for (uint32_t edge = 0u; edge < nv_sem_successors(in); edge++) {
            const uint32_t target = nv_sem_successor(mod, in, edge);
            if (--blocks[target].indegree == 0u) order[tail++] = target;
        }
    }
    return tail == n ? NVMTL_AIR_DECODE_OK : NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
}

static uint64_t nv_cfg_bit(uint32_t index)
{
    return UINT64_C(1) << (index % 64u);
}

static int nv_cfg_bit_is_set(const uint64_t *row, uint32_t index)
{
    return (row[index / 64u] & nv_cfg_bit(index)) != 0u;
}

static int nv_cfg_validate_uses(nv_sem_state_t *sem, const nvmtl_air_sem_function_t *fn,
                                const nv_cfg_block_t *blocks, const uint64_t *pred,
                                const uint64_t *dom, size_t width)
{
    const uint32_t n = fn->block_count;
    for (uint32_t i = 0u; i < fn->inst_count; i++) {
        const nvmtl_air_sem_inst_t *in = nv_sem_fn_inst(&sem->mod, fn, i);
        const uint32_t use = sem->cfg_inst_block[i];
        const int phi = in->kind == NVMTL_AIR_SEM_INST_PHI;
        const uint32_t phi_max =
            (sem->mod.scalable_cfg &&
             (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT) != 0u)
                ? NVMTL_AIR_SEM_MAX_SCALABLE_PHI_ARMS : NVMTL_AIR_SEM_MAX_PHI_ARMS;
        if (phi) {
            if (in->operand_count == 0u || in->operand_count > phi_max)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            if (!sem->mod.scalable_cfg) {
                if (in->operand_count != blocks[use].predecessor_count)
                    return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            } else {
                /* Track G20-A: LLVM allows a PHI to list the same predecessor
                 * block more than once when the incoming value is identical.
                 * Every unique arm block must be a real predecessor and the
                 * unique arm set must cover every predecessor. */
                uint64_t seen[16] = {0};
                if (width > 16u) return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
                uint32_t unique = 0u;
                for (uint32_t j = 0u; j < in->operand_count; j++) {
                    nvmtl_air_sem_value_t pv;
                    uint32_t pb = 0u;
                    if (!nv_phi_get_arm(&sem->mod, in, j, &pv, &pb))
                        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                    if (pb >= n || !nv_cfg_bit_is_set(pred + use * width, pb))
                        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                    if (seen[pb / 64u] & nv_cfg_bit(pb)) {
                        int found = 0;
                        for (uint32_t k = 0u; k < j; k++) {
                            nvmtl_air_sem_value_t prevv;
                            uint32_t prevb = 0u;
                            if (!nv_phi_get_arm(&sem->mod, in, k, &prevv, &prevb))
                                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                            if (prevb == pb) {
                                if (prevv.kind != pv.kind ||
                                    prevv.type_id != pv.type_id ||
                                    prevv.index != pv.index)
                                    return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                                found = 1;
                                break;
                            }
                        }
                        if (!found) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                    } else {
                        seen[pb / 64u] |= nv_cfg_bit(pb);
                        unique++;
                    }
                }
                if (unique != blocks[use].predecessor_count)
                    return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            }
        }
        for (uint32_t j = 0u; j < in->operand_count; j++) {
            uint32_t block = use;
            uint32_t limit = i;
            nvmtl_air_sem_value_t phi_value;
            const nvmtl_air_sem_value_t *op = phi ? &phi_value
                : nullarc_sem_inst_operand(&sem->mod, in, j);
            if (phi) {
                uint32_t arm_block = 0u;
                if (!nv_phi_get_arm(&sem->mod, in, j, &phi_value, &arm_block))
                    return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                block = arm_block;
                if (block >= n ||
                    !nv_cfg_bit_is_set(pred + use * width, block))
                    return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                if (!sem->mod.scalable_cfg) {
                    for (uint32_t k = 0u; k < j; k++) {
                        uint32_t prev_block = 0u;
                        if (!nv_phi_get_arm(&sem->mod, in, k, NULL, &prev_block) ||
                            prev_block == block)
                            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                    }
                }
                limit = blocks[block].end - 1u;
                op = &phi_value;
            }
            if (!op) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            if (op->kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION) continue;
            if (op->index >= fn->inst_count) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            const uint32_t def = sem->cfg_inst_block[op->index];
            if (!nv_cfg_bit_is_set(dom + block * width, def) || (def == block && op->index >= limit))
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        }
    }
    if (!fn->return_void) {
        if (fn->return_value_id >= sem->mod.value_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const nvmtl_air_sem_value_t *ret = nv_sem_value(sem, fn->return_value_id);
        if (ret->kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION &&
            (ret->index >= fn->inst_count ||
             !nv_cfg_bit_is_set(dom + (n - 1u) * width, sem->cfg_inst_block[ret->index])))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    }
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_validate_cfg(nv_state_t *s, nvmtl_air_sem_function_t *fn)
{
    nv_sem_state_t *sem = s->sem;
    const uint32_t n = fn->block_count;
    if (n < 2u || n > nv_sem_block_limit(sem)) return NVMTL_AIR_DECODE_ERR_MALFORMED;
    const size_t width = (n + 63u) / 64u;
    nv_cfg_block_t *blocks = nv_checked_calloc(n, sizeof *blocks);
    uint32_t *order = nv_checked_calloc(n, sizeof *order);
    uint64_t *sets = nv_checked_calloc(2u * n * width, sizeof *sets);
    uint8_t *visited = NULL;
    int rc = NVMTL_AIR_DECODE_ERR_NOMEM;
    if (!blocks || !order || !sets) goto done;
    if (!sem->mod.scalable_cfg) {
        rc = nv_cfg_order(&sem->mod, fn, blocks, order);
        if (rc) goto done;

        uint64_t *pred = sets;
        uint64_t *dom = sets + n * width;
        /* When visited in topological order, a block's dominator row already
         * holds the intersection of all predecessor rows. */
        for (uint32_t i = 0u; i < n; i++) {
            const uint32_t from = order[i];
            uint64_t *row = dom + from * width;
            row[from / 64u] |= nv_cfg_bit(from);
            if (from == n - 1u) continue;
            const nvmtl_air_sem_inst_t *in = nv_sem_fn_inst(&sem->mod, fn, blocks[from].end - 1u);
            for (uint32_t edge = 0u; edge < nv_sem_successors(in); edge++) {
                const uint32_t target = nv_sem_successor(&sem->mod, in, edge);
                uint64_t *incoming = pred + target * width;
                if (nv_cfg_bit_is_set(incoming, from)) continue;
                incoming[from / 64u] |= nv_cfg_bit(from);
                uint64_t *target_row = dom + target * width;
                if (blocks[target].predecessor_count++ == 0u)
                    memcpy(target_row, row, width * sizeof *row);
                else
                    for (size_t word = 0u; word < width; word++) target_row[word] &= row[word];
            }
        }
        rc = nv_cfg_validate_uses(sem, fn, blocks, pred, dom, width);
        goto done;
    }
    /* ---- Track G20-A: loop-safe scalable CFG validation ---- */
    {
        if (width > 16u) { rc = NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT; goto done; }
        uint32_t block = 0u;
        for (uint32_t i = 0u; i < fn->inst_count; i++) {
            const nvmtl_air_sem_inst_t *in = nv_sem_fn_inst(&sem->mod, fn, i);
            if (!in || in->kind == NVMTL_AIR_SEM_INST_UNKNOWN) {
                rc = NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                goto done;
            }
            if (!nv_sem_is_branch(in)) continue;
            if (block + 1u >= n || in->value_id != NVMTL_AIR_SEM_NO_INDEX) {
                rc = NVMTL_AIR_DECODE_ERR_MALFORMED;
                goto done;
            }
            blocks[block++].end = i + 1u;
            blocks[block].start = i + 1u;
        }
        if (block + 1u != n) { rc = NVMTL_AIR_DECODE_ERR_MALFORMED; goto done; }
        blocks[block].end = fn->inst_count;
        uint64_t *pred = sets;
        uint64_t *dom = sets + n * width;
        for (uint32_t b = 0u; b < n; b++) {
            if (b == n - 1u) continue;
            if (blocks[b].end <= blocks[b].start) {
                rc = NVMTL_AIR_DECODE_ERR_MALFORMED;
                goto done;
            }
            const nvmtl_air_sem_inst_t *in =
                nv_sem_fn_inst(&sem->mod, fn, blocks[b].end - 1u);
            if (!in || !nv_sem_is_branch(in)) {
                rc = NVMTL_AIR_DECODE_ERR_MALFORMED;
                goto done;
            }
            for (uint32_t edge = 0u; edge < nv_sem_successors(in); edge++) {
                const uint32_t target = nv_sem_successor(&sem->mod, in, edge);
                if (target >= n) {
                    rc = NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                    goto done;
                }
                if (target == 0u) {
                    rc = NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
                    goto done;
                }
                uint64_t *incoming = pred + target * width;
                if (!nv_cfg_bit_is_set(incoming, b)) {
                    incoming[b / 64u] |= nv_cfg_bit(b);
                    blocks[target].predecessor_count++;
                }
            }
        }
        /* Reachability from the entry block. */
        visited = nv_checked_calloc(n, sizeof *visited);
        if (!visited) { rc = NVMTL_AIR_DECODE_ERR_NOMEM; goto done; }
        uint32_t head = 0u, tail = 0u;
        order[tail++] = 0u;
        visited[0] = 1u;
        while (head < tail) {
            const uint32_t from = order[head++];
            if (from == n - 1u) continue;
            const nvmtl_air_sem_inst_t *in =
                nv_sem_fn_inst(&sem->mod, fn, blocks[from].end - 1u);
            if (!in || !nv_sem_is_branch(in)) {
                rc = NVMTL_AIR_DECODE_ERR_MALFORMED;
                goto done;
            }
            for (uint32_t edge = 0u; edge < nv_sem_successors(in); edge++) {
                const uint32_t target = nv_sem_successor(&sem->mod, in, edge);
                if (target >= n) {
                    rc = NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                    goto done;
                }
                if (!visited[target]) {
                    visited[target] = 1u;
                    order[tail++] = target;
                }
            }
        }
        if (tail != n) {
            rc = NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
            goto done;
        }
        /* Loop-safe dominator sets: iterative fixed point over predecessor
         * intersections. dom[0] = {0}; every other block starts universal. */
        for (uint32_t b = 0u; b < n; b++) {
            uint64_t *row = dom + b * width;
            memset(row, 0, width * sizeof *row);
            if (b == 0u) {
                row[0] |= nv_cfg_bit(0u);
            } else {
                for (size_t w = 0u; w < width; w++) row[w] = ~UINT64_C(0);
                if (n % 64u != 0u)
                    row[width - 1u] &= (UINT64_C(1) << (n % 64u)) - 1u;
            }
        }
        int changed = 1;
        for (uint32_t iter = 0u; changed && iter < n; iter++) {
            changed = 0;
            for (uint32_t b = 1u; b < n; b++) {
                uint64_t next[16];
                int first = 1;
                for (uint32_t p = 0u; p < n; p++) {
                    if (!nv_cfg_bit_is_set(pred + b * width, p)) continue;
                    const uint64_t *prow = dom + p * width;
                    if (first) {
                        memcpy(next, prow, width * sizeof *next);
                        first = 0;
                    } else {
                        for (size_t w = 0u; w < width; w++) next[w] &= prow[w];
                    }
                }
                if (first) memset(next, 0, width * sizeof *next);
                next[b / 64u] |= nv_cfg_bit(b);
                uint64_t *row = dom + b * width;
                for (size_t w = 0u; w < width; w++) {
                    if (row[w] != next[w]) {
                        memcpy(row, next, width * sizeof *next);
                        changed = 1;
                        break;
                    }
                }
            }
        }
        rc = nv_cfg_validate_uses(sem, fn, blocks, pred, dom, width);
    }
done:
    free(visited);
    free(sets);
    free(order);
    free(blocks);
    return rc;
}

static int nv_sem_block_allowed(const nv_sem_state_t *sem, uint32_t parent,
                                uint32_t child)
{
    if (child == NVMTL_AIR_DECODE_BLOCKINFO_BLOCK_ID) return 1;
    if (parent == NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID)
        return child == NV_BLOCK_IDENTIFICATION || child == NV_BLOCK_MODULE ||
               child == NV_BLOCK_STRTAB || child == NV_BLOCK_SYMTAB;
    if (parent == NV_BLOCK_MODULE)
        return child == NV_BLOCK_PARAMATTR || child == NV_BLOCK_PARAMATTR_GROUP ||
               child == NV_BLOCK_TYPE || child == NV_BLOCK_CONSTANTS ||
               child == NV_BLOCK_METADATA ||
               child == NV_BLOCK_OPERAND_BUNDLE_TAGS ||
               child == NV_BLOCK_METADATA_KIND ||
               child == NV_BLOCK_FUNCTION ||
               child == NV_BLOCK_SYNC_SCOPE_NAMES ||
               child == NV_BLOCK_VALUE_SYMTAB;
    if (parent == NV_BLOCK_FUNCTION)
        return child == NV_BLOCK_CONSTANTS ||
               child == NV_BLOCK_METADATA_ATTACHMENT ||
               child == NV_BLOCK_METADATA ||
               (child == NV_BLOCK_VALUE_SYMTAB && sem &&
                (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT));
    return 0;
}

static int nv_sem_enter_block(nv_state_t *s, nv_ctx_t *child)
{
    nv_sem_state_t *sem = s->sem;
    switch (child->block_id) {
    case NV_BLOCK_PARAMATTR_GROUP:
        if (sem->attr_group_block_seen || sem->metadata_kind_block_seen)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        sem->attr_group_block_seen = 1;
        sem->attr_group_count = 0u;
        sem->attr_group_records_seen = 0;
        memset(sem->attr_group_info, 0, sizeof sem->attr_group_info);
        return NVMTL_AIR_DECODE_OK;
    case NV_BLOCK_PARAMATTR:
        if (sem->attr_list_block_seen || sem->metadata_kind_block_seen)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        sem->attr_list_block_seen = 1;
        sem->attr_list_count = 0u;
        sem->attr_list_records_seen = 0;
        return NVMTL_AIR_DECODE_OK;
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
    case NV_BLOCK_VALUE_SYMTAB:
        if (sem->in_function) {
            if (sem->func_vst_block_seen)
                return NVMTL_AIR_DECODE_ERR_MALFORMED;
            sem->func_vst_block_seen = 1;
            sem->func_vst_record_seen = 0;
            sem->func_vst_record_count = 0u;
            return NVMTL_AIR_DECODE_OK;
        }
        if (sem->vst_block_seen || !sem->vstoffset_seen)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        if (child->block_start_bit != sem->vstoffset_target_bit)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        sem->vst_block_seen = 1;
        sem->vst_record_seen = 0;
        sem->vst_record_count = 0u;
        return NVMTL_AIR_DECODE_OK;
    case NV_BLOCK_MODULE:
        if (sem->module_seen) return NVMTL_AIR_DECODE_ERR_MALFORMED;
        sem->module_seen = 1;
        return NVMTL_AIR_DECODE_OK;
    case NV_BLOCK_FUNCTION: {
        /* Item 354: bind FUNCTION_BLOCK bodies to definitions in definition
         * order. Declarations never consume a body; a body when no unbound
         * definition remains is a duplicate/mismatched body. */
        if (!sem->function_body_seen && sem->mod.func_count == 0u &&
            sem->mod.declaration_count != 0u)
            return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        if (sem->in_function || sem->body_count >= sem->mod.func_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const uint32_t fi = sem->body_count;
        if (fi >= NVMTL_AIR_SEM_MAX_FUNCTION_DEFS ||
            sem->func_defs[fi].body_seen)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        sem->func_defs[fi].body_seen = 1;
        sem->body_count++;
        sem->function_body_seen = 1;
        sem->current_func = fi;
        sem->in_function = 1;
        sem->mod.functions[fi].value_base = sem->mod.value_count;
        sem->md_attachment_block_seen = 0;
        sem->md_attachment_records_seen = 0;
        sem->func_md_block_seen = 0;
        sem->func_vst_block_seen = 0;
        sem->func_vst_record_seen = 0;
        sem->func_vst_record_count = 0u;
        sem->cfg_block_count = 0u;
        sem->cfg_block_index = 0u;
        sem->cfg_terminators = 0u;
        sem->module_value_count = sem->mod.value_count;
        sem->func_const_count = 0u;
        const nvmtl_air_sem_function_t *fn = &sem->mod.functions[fi];
        if (!nv_sem_value_room(sem, (uint64_t)fn->param_count)) {
            sem->in_function = 0;
            sem->current_func = 0u;
            return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
        }
        for (uint32_t i = 0; i < fn->param_count; i++) {
            nvmtl_air_sem_value_t v;
            memset(&v, 0, sizeof v);
            v.kind = NVMTL_AIR_SEM_VALUE_ARGUMENT;
            v.type_id = fn->param_types[i];
            v.index = i;
            *nv_sem_value(sem, sem->mod.value_count++) = v;
        }
        return NVMTL_AIR_DECODE_OK;
    }
    case NV_BLOCK_CONSTANTS:
        sem->current_const_type = NVMTL_AIR_SEM_NO_INDEX;
        if (!sem->in_function) {
            /* Item 357: module-level block 11 uses the Item 347 decoder.
             * Item 360: canonical ordering places module CONSTANTS ahead of
             * the METADATA_KIND table; a later constants block is reordered. */
            if (sem->mod_const_active || sem->metadata_kind_block_seen)
                return NVMTL_AIR_DECODE_ERR_MALFORMED;
            sem->module_const_block_seen = 1;
            return nv_sem_module_const_begin(sem);
        }
        sem->mod_const_active = 0;
        return NVMTL_AIR_DECODE_OK;
    case NV_BLOCK_METADATA:
        if (sem->pending_named)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        if (sem->in_function) {
            /* Item 448: function-local METADATA_BLOCK from real Apple AIR.
             * One block per function body, before the attachment block; its
             * strict strings-first layout is enforced by
             * nv_sem_metadata_record(). */
            if (sem->func_md_block_seen || sem->md_attachment_block_seen)
                return NVMTL_AIR_DECODE_ERR_MALFORMED;
            sem->func_md_block_seen = 1;
            sem->func_md_forward_max = 0u;
        } else {
            if (sem->operand_bundle_tags_block_seen)
                return NVMTL_AIR_DECODE_ERR_MALFORMED;
            sem->metadata_block_seen = 1;
        }
        sem->md_block_string_seen = 0;
        sem->md_block_nonstring_seen = 0;
        /* Item 365: record 38/39 index state is strictly per metadata block. */
        sem->md_meta_entry_seen = 0;
        sem->md_index_offset_seen = 0;
        sem->md_index_table_seen = 0;
        sem->md_index_active = 0;
        sem->md_index_span_bits = 0u;
        sem->md_index_entry_count = 0u;
        return NVMTL_AIR_DECODE_OK;
    case NV_BLOCK_OPERAND_BUNDLE_TAGS:
        /* Item 376 (ported from Item 373): one canonical module-level operand
         * bundle tag table, positioned after module records/TYPE/CONSTANTS/
         * METADATA_KIND and the first METADATA block, and before
         * SYNC_SCOPE_NAMES/FUNCTION/VALUE_SYMTAB. This is a declaration-only
         * bounded subset; tag use is refused. */
        if (sem->in_function || !sem->module_seen ||
            !sem->type_numentry_seen || !sem->module_const_block_seen ||
            !sem->metadata_block_seen ||
            sem->operand_bundle_tags_block_seen || sem->sync_scope_seen ||
            sem->function_body_seen || sem->vst_block_seen)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        sem->operand_bundle_tags_block_seen = 1;
        sem->mod.operand_bundle_tag_count = 0u;
        memset(sem->mod.operand_bundle_tags, 0,
               sizeof sem->mod.operand_bundle_tags);
        return NVMTL_AIR_DECODE_OK;
    case NV_BLOCK_METADATA_ATTACHMENT:
        if (!sem->in_function || sem->md_attachment_block_seen)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        sem->md_attachment_block_seen = 1;
        sem->md_attachment_records_seen = 0;
        return NVMTL_AIR_DECODE_OK;
    case NV_BLOCK_METADATA_KIND:
        /* Item 360: one canonical module-level metadata kind table, positioned
         * after module records/TYPE/CONSTANTS and before METADATA/FUNCTION. */
        if (sem->in_function || !sem->module_seen ||
            !sem->type_numentry_seen || !sem->module_const_block_seen ||
            sem->metadata_kind_block_seen || sem->metadata_block_seen ||
            sem->function_body_seen)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        sem->metadata_kind_block_seen = 1;
        sem->metadata_kind_count = 0u;
        memset(sem->metadata_kind_id_seen, 0,
               sizeof sem->metadata_kind_id_seen);
        return NVMTL_AIR_DECODE_OK;
    case NV_BLOCK_TYPE:
        if (sem->mod.type_count != 0u || sem->metadata_kind_block_seen)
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
        const uint32_t fi = sem->current_func;
        if (fi >= sem->mod.func_count || fi >= NVMTL_AIR_SEM_MAX_FUNCTION_DEFS)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nvmtl_air_sem_function_t *fn = &sem->mod.functions[fi];
        if (fn->block_count == 0u ||
            sem->cfg_block_count != fn->block_count)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        /* Preserve the pinned legacy empty multi-block fixture rejection
         * (DECLAREBLOCKS > 1 with no terminator records at all). */
        if (fn->block_count > 1u && sem->cfg_terminators == 0u)
            return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
        if (sem->cfg_terminators != fn->block_count)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        if (!fn->has_return) return NVMTL_AIR_DECODE_ERR_MALFORMED;
        const uint32_t rt = fn->ret_type;
        if (rt >= sem->mod.type_count) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (sem->mod.types[rt].kind == NVMTL_AIR_SEM_TYPE_VOID) {
            if (!fn->return_void) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        } else {
            if (fn->return_void || fn->return_type_id != rt)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        }
        /* Track G20-A: resolve forward-referenced PHI arms now that the whole
         * function body has been decoded. */
        if (sem->mod.cfg_storage) {
            struct nv_cfg_storage_private *priv = nv_cfg_priv(&sem->mod);
            for (uint32_t k = 0u; k < priv->phi_fwd_count; k++) {
                const nv_phi_fwd_t *e = &priv->phi_fwd[k];
                if (e->inst_index >= fn->inst_count ||
                    e->abs_id >= sem->mod.value_count ||
                    e->abs_id < fn->value_base)
                    return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                const nvmtl_air_sem_value_t *vv = nv_sem_value(sem, e->abs_id);
                if (vv->kind == NVMTL_AIR_SEM_VALUE_NONE ||
                    vv->kind == NVMTL_AIR_SEM_VALUE_FUNCTION)
                    return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                const uint32_t vtype = nv_sem_value_type_id_ptr(&sem->mod, fn, vv);
                nvmtl_air_sem_inst_t *inst =
                    nv_sem_fn_inst_mut(&sem->mod, fn, e->inst_index);
                if (!inst || inst->kind != NVMTL_AIR_SEM_INST_PHI ||
                    e->arm >= inst->operand_count ||
                    inst->type_id != vtype)
                    return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                if (inst->operand_count <= 2u) {
                    if (e->arm >= NVMTL_AIR_SEM_MAX_INST_OPERANDS)
                        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                    inst->operands[e->arm] = *vv;
                } else {
                    nv_phi_arm_t *arm = nv_phi_mutable_arm(&sem->mod, inst, e->arm);
                    if (!arm) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                    arm->value = *vv;
                }
            }
            priv->phi_fwd_count = 0u;
        }
        if (fn->block_count > 1u) {
            const int cfg_rc = nv_sem_validate_cfg(s, fn);
            if (cfg_rc != NVMTL_AIR_DECODE_OK) return cfg_rc;
        }
        sem->mod.value_count = sem->module_value_count;
        sem->cfg_block_count = 0u;
        sem->cfg_block_index = 0u;
        sem->cfg_terminators = 0u;
        sem->in_function = 0;
        sem->current_func = 0u;
    } else if (child->block_id == NV_BLOCK_METADATA) {
        if (sem->pending_named) return NVMTL_AIR_DECODE_ERR_MALFORMED;
        /* Item 448: a function-local metadata block must start with the
         * measured METADATA_STRINGS record and contain at least that record. */
        if (sem->in_function && !sem->md_block_string_seen)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        if (sem->in_function && sem->func_md_forward_max > sem->mod.md_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, NV_MD_CODE_DISTINCT_NODE,
                               sem->func_md_forward_bit);
        /* Item 365: an index offset record without its closing index table is
         * a missing pair and fails closed at the metadata block boundary. */
        if (sem->md_index_active ||
            (sem->md_index_offset_seen && !sem->md_index_table_seen))
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        sem->md_index_active = 0;
        sem->md_index_offset_seen = 0;
        sem->md_index_table_seen = 0;
        sem->md_index_entry_count = 0u;
        sem->md_meta_entry_seen = 0;
        sem->md_block_string_seen = 0;
    } else if (child->block_id == NV_BLOCK_METADATA_ATTACHMENT) {
        if (!sem->md_attachment_records_seen)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
    } else if (child->block_id == NV_BLOCK_OPERAND_BUNDLE_TAGS) {
        /* Item 376: the measured table always declares exactly 8 tags. */
        if (sem->mod.operand_bundle_tag_count != NVMTL_AIR_SEM_MAX_OB_TAGS)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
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
            if (t->kind != NVMTL_AIR_SEM_TYPE_POINTER ||
                t->pointee_type == NVMTL_AIR_SEM_NO_INDEX)
                continue;
            if (t->pointee_type >= sem->mod.type_count)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            /* Forward legacy pointers still must obey the real pointee
             * restriction once the target type is resolved. */
            const uint32_t pk = sem->mod.types[t->pointee_type].kind;
            if (pk == NVMTL_AIR_SEM_TYPE_LABEL ||
                pk == NVMTL_AIR_SEM_TYPE_METADATA)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        }
    } else if (child->block_id == NV_BLOCK_SYMTAB) {
        if (!sem->symtab_blob_seen) return NVMTL_AIR_DECODE_ERR_MALFORMED;
    } else if (child->block_id == NV_BLOCK_SYNC_SCOPE_NAMES) {
        if (sem->sync_scope_count == 0u) return NVMTL_AIR_DECODE_ERR_MALFORMED;
    } else if (child->block_id == NV_BLOCK_METADATA_KIND) {
        if (sem->metadata_kind_count == 0u)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
    } else if (child->block_id == NV_BLOCK_PARAMATTR_GROUP) {
        if (!sem->attr_group_records_seen) return NVMTL_AIR_DECODE_ERR_MALFORMED;
    } else if (child->block_id == NV_BLOCK_PARAMATTR) {
        if (!sem->attr_list_records_seen) return NVMTL_AIR_DECODE_ERR_MALFORMED;
    } else if (child->block_id == NV_BLOCK_VALUE_SYMTAB) {
        if (sem->in_function) {
            if (!sem->func_vst_block_seen || !sem->func_vst_record_seen)
                return NVMTL_AIR_DECODE_ERR_MALFORMED;
        } else if (!sem->vst_record_seen) {
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        }
    } else if (child->block_id == NV_BLOCK_CONSTANTS && !sem->in_function) {
        const int crc = nv_sem_module_const_end(sem);
        if (crc != NVMTL_AIR_DECODE_OK) return crc;
    }
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_add_const_full(nv_state_t *s, uint32_t kind, uint32_t type_id,
                                 uint32_t bit_width, uint64_t bits,
                                 int64_t signed_value, uint32_t executable,
                                 uint32_t record_code)
{
    nv_sem_state_t *sem = s->sem;
    /* Item 381: the function-local block-11 budget is counted per function
     * and resets at each function entry (measured fixed-corpus peak after
     * lifting the legacy shared cap: 15 local constants in one function; the
     * 16-slot bound is retained as the minimal bound covering it and the
     * legacy per-function allowance). Module block 11 keeps its independent
     * Item 347 path; the unified 256-constant table and shared 624-value room
     * stay module-wide, so memory remains bounded with no array growth. Item
     * 379 UNDEF/POISON constants consume the same slot and function-local
     * value id lifecycle as every other accepted function constant. */
    const uint32_t func_limit = sem->mod.scalable_cfg
        ? NVMTL_AIR_SEM_MAX_SCALABLE_CONSTANTS
        : ((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI)
               ? NVMTL_AIR_SEM_MAX_EXT_FUNC_CONSTANTS
               : NVMTL_AIR_SEM_MAX_FUNC_CONSTANTS);
    const uint32_t const_limit = sem->mod.scalable_cfg
        ? NVMTL_AIR_SEM_MAX_SCALABLE_CONSTANTS : NVMTL_AIR_SEM_MAX_CONSTANTS;
    if (sem->mod.const_count >= const_limit ||
        sem->func_const_count >= func_limit ||
        !nv_sem_value_room(sem, 1u))
        return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    if (sem->mod.scalable_cfg &&
        (sem->mod.const_count >= NVMTL_AIR_SEM_MAX_CONSTANTS ||
         (!sem->in_function && sem->mod.value_count >= NVMTL_AIR_SEM_MAX_VALUES)) &&
        !nv_sem_ensure_cfg_storage(&sem->mod))
        return NVMTL_AIR_DECODE_ERR_NOMEM;
    const uint32_t ci = sem->mod.const_count;
    nvmtl_air_sem_const_t *c = nv_sem_const_mut(sem, ci);
    if (!c) return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    sem->mod.const_count++;
    memset(c, 0, sizeof *c);
    c->kind = kind;
    c->type_id = type_id;
    c->bit_width = bit_width;
    c->value_id = sem->mod.value_count;
    c->bits = bits;
    c->signed_value = signed_value;
    c->executable = executable;
    c->record_code = record_code;
    nvmtl_air_sem_value_t v;
    memset(&v, 0, sizeof v);
    v.kind = NVMTL_AIR_SEM_VALUE_CONSTANT;
    v.type_id = type_id;
    v.index = ci;
    *nv_sem_value(sem, sem->mod.value_count++) = v;
    if (sem->in_function) sem->func_const_count++;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_add_const(nv_state_t *s, uint32_t kind, uint32_t type_id,
                            uint32_t bit_width, uint64_t bits, int64_t signed_value)
{
    /* legacy function-level subset constants are concrete */
    return nv_sem_add_const_full(s, kind, type_id, bit_width, bits,
                                 signed_value, 1u, 0u);
}

/* Item 351: MODULE_CODE_GLOBALVAR (block 8 record 7). Only the two measured
 * AIR record layouts are supported: the 8-field abbreviated form and the
 * 18-field full form. Field mapping measured over the fixed 187-entry corpus:
 *   [0] STRTAB name offset, [1] name length (> 0),
 *   [2] declared value type id, [3] (addrspace << 2) | 2 | is_constant,
 *   [4] initializer value id + 1 (0 = no initializer),
 *   [5] linkage (0 external / 2 appending / 3 internal),
 *   [6] alignment code (0 = none, else log2+1), [7] 1-based section id,
 *   full form only: [8] visibility 0, [9] thread_local 0, [10] unnamed_addr
 *   0/1, [11] dso_local 0/1, [12..14] reserved 0, [15] writer flag 1,
 *   [16] writer table-end offset bounded by STRTAB size, [17] partition 0.
 * Declarations consume module value ids in order and are stored by that id;
 * forward initializer references stay pending until finalize validates them
 * against the resolved module constant table with exact type equality. */
static int nv_sem_globalvar_record(nv_state_t *s, const nv_record_t *rec,
                                   size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (rec->payload_kind != NV_PAYLOAD_NONE)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    if (rec->count != 8u && rec->count != 18u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    if (sem->mod.func_count != 0u || sem->mod.declaration_count != 0u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    if (sem->mod.global_count >= NVMTL_AIR_SEM_MAX_GLOBALS ||
        !nv_sem_value_room(sem, 1u))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    const uint64_t *o = rec->ops;
    if (o[0] > UINT32_MAX || o[1] > UINT32_MAX || o[1] == 0u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    if (o[2] > UINT32_MAX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    const uint32_t tid = (uint32_t)o[2];
    if (tid >= sem->mod.type_count ||
        !nv_sem_type_kind_is_value(sem->mod.types[tid].kind))
        return nv_sem_fail(s,
                           tid >= sem->mod.type_count
                               ? NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE
                               : NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    if (o[3] > UINT32_MAX || (o[3] & 3u) < 2u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    const uint32_t addrspace = (uint32_t)(o[3] >> 2);
    if (addrspace > NVMTL_AIR_SEM_MAX_GLOBAL_ADDRSPACE)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    const uint32_t is_constant = (uint32_t)(o[3] & 1u);
    const int has_init = o[4] != 0u;
    uint32_t init_vid = NVMTL_AIR_SEM_NO_INDEX;
    if (has_init) {
        if (o[4] - 1u > UINT32_MAX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        init_vid = (uint32_t)(o[4] - 1u);
    }
    if (o[5] != NVMTL_AIR_SEM_LINK_EXTERNAL &&
        o[5] != NVMTL_AIR_SEM_LINK_APPENDING &&
        o[5] != NVMTL_AIR_SEM_LINK_INTERNAL)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    uint32_t alignment = 0u;
    {
        const int rc = nv_sem_decode_align_code(o[6], &alignment);
        if (rc)
            return nv_sem_fail(s, rc, NV_BLOCK_MODULE, rec->code, bit_off);
    }
    if (o[7] > UINT32_MAX || (uint32_t)o[7] > sem->mod.section_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    uint32_t unnamed_addr = 0u, dso_local = 0u;
    uint32_t externally_initialized = 0u, table_end = 0u;
    if (rec->count == 18u) {
        if (o[8] != 0u || o[9] != 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (o[10] > 1u || o[11] > 1u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (o[12] != 0u || o[13] != 0u || o[14] != 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (o[15] != 1u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (o[16] > UINT32_MAX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (o[17] != 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        unnamed_addr = (uint32_t)o[10];
        externally_initialized = (uint32_t)o[11];
        dso_local = (uint32_t)o[15];
        table_end = (uint32_t)o[16];
    }
    const uint32_t gi = sem->mod.global_count;
    nvmtl_air_sem_global_t g;
    memset(&g, 0, sizeof g);
    g.value_id = sem->mod.value_count;
    g.name_offset = (uint32_t)o[0];
    g.name_size = (uint32_t)o[1];
    g.type_id = tid;
    g.addrspace = addrspace;
    g.is_constant = is_constant;
    g.linkage = (uint32_t)o[5];
    g.alignment = alignment;
    g.section_id = (uint32_t)o[7];
    g.has_initializer = (uint32_t)has_init;
    g.initializer_value_id = init_vid;
    g.initializer_const_index = NVMTL_AIR_SEM_NO_INDEX;
    g.unnamed_addr = unnamed_addr;
    g.dso_local = dso_local;
    g.externally_initialized = externally_initialized;
    g.name_table_end = table_end;
    sem->mod.globals[gi] = g;
    sem->mod.global_count++;
    nvmtl_air_sem_value_t v;
    memset(&v, 0, sizeof v);
    v.kind = NVMTL_AIR_SEM_VALUE_GLOBALVAR;
    v.type_id = tid;
    v.index = gi;
    *nv_sem_value(sem, sem->mod.value_count++) = v;
    return NVMTL_AIR_DECODE_OK;
}

/* Item 355: MODULE_CODE_VSTOFFSET (block 8 record 13). Measured layout is
 * one non-blob operand carrying a 32-bit-word offset from the start of the
 * raw bitcode stream (the "BC" magic word) to the VALUE_SYMTAB_BLOCK (14)
 * header. All 187 sampled modules place exactly one such record as the last
 * module record and point it, word-exactly, at the module-level block 14
 * header. The target header is probed with the existing bounded bit reader
 * at the referenced word offset and must decode as ENTER_SUBBLOCK -> block 14
 * inside the current module block; traversal later enforces the same block
 * start bit on actual entry. */
static int nv_sem_vstoffset_record(nv_state_t *s, nv_ctx_t *ctx,
                                   const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (rec->payload_kind != NV_PAYLOAD_NONE)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    if (rec->count != 1u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    if (sem->vstoffset_seen)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    const uint64_t word = rec->ops[0];
    if (word > UINT32_MAX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    const size_t base_bytes = (s->info && s->info->stream_offset >= 4u)
                                  ? s->info->stream_offset - 4u
                                  : 0u;
    const size_t total_bits = s->air_size * 8u;
    if (base_bytes > SIZE_MAX / 8u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    const size_t base_bits = base_bytes * 8u;
    if ((uint64_t)word > (uint64_t)(SIZE_MAX - base_bits) / 32u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    const size_t target_bit = base_bits + (size_t)word * 32u;
    if (target_bit < base_bits ||
        target_bit >= total_bits ||
        target_bit >= ctx->block_end_bit)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_MODULE, rec->code, bit_off);

    nv_reader_t tr = { s->air, s->air_size, target_bit };
    uint64_t id64 = 0;
    int rc = nv_rd_bits(&tr, ctx->abbrev_width, &id64);
    if (rc)
        return nv_sem_fail(s, rc, NV_BLOCK_MODULE, rec->code, bit_off);
    if (id64 != NV_ABBREV_ENTER_SUBBLOCK)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    uint64_t bid = 0;
    rc = nv_rd_vbr(&tr, 8u, &bid);
    if (rc)
        return nv_sem_fail(s, rc, NV_BLOCK_MODULE, rec->code, bit_off);
    if (bid != NV_BLOCK_VALUE_SYMTAB)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    uint64_t width = 0;
    rc = nv_rd_vbr(&tr, 4u, &width);
    if (rc)
        return nv_sem_fail(s, rc, NV_BLOCK_MODULE, rec->code, bit_off);
    if (width < 2u || width > 15u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    rc = nv_rd_align32(&tr);
    if (rc)
        return nv_sem_fail(s, rc, NV_BLOCK_MODULE, rec->code, bit_off);
    uint64_t words = 0;
    rc = nv_rd_bits(&tr, 32u, &words);
    if (rc)
        return nv_sem_fail(s, rc, NV_BLOCK_MODULE, rec->code, bit_off);
    if (words == 0u || words > (uint64_t)(SIZE_MAX / 32u))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    const size_t body_bits = (size_t)words * 32u;
    if (tr.bit > total_bits || body_bits > total_bits - tr.bit)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    const size_t end_bit = tr.bit + body_bits;
    if (end_bit > ctx->block_end_bit)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    if (target_bit <= bit_off)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    if (sem->mod.func_count == 0u && sem->mod.declaration_count == 0u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_MODULE, rec->code, bit_off);

    sem->vstoffset_seen = 1;
    sem->vstoffset_word = (uint32_t)word;
    sem->vstoffset_target_bit = target_bit;
    return NVMTL_AIR_DECODE_OK;
}

/* Module-level VALUE_SYMTAB_BLOCK (id 14) accepted only as the validated
 * VSTOFFSET target. Its records stay a bounded structural subset: the single
 * measured module-level code 3 [value id, function-block word offset] form
 * with two 32-bit operands and no payload; every accepted entry is counted
 * without changing canonical text or module value numbering. */
static int nv_sem_value_symtab_record(nv_state_t *s, const nv_record_t *rec,
                                      size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (sem->in_function) {
        /* Function-local names are metadata for diagnostics only.  Validate
         * the two LLVM record shapes and bounded printable bytes, then keep
         * them out of the module value/symbol tables. */
        if (!sem->func_vst_block_seen ||
            (rec->code != NV_VST_CODE_ENTRY &&
             rec->code != NV_VST_CODE_BBENTRY) ||
            (rec->payload_kind != NV_PAYLOAD_ARRAY &&
             rec->payload_kind != NV_PAYLOAD_NONE) || rec->count < 2u ||
            rec->ops[0] > UINT32_MAX ||
            rec->count - 1u > NVMTL_AIR_SEM_MAX_NAME - 1u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_VALUE_SYMTAB, rec->code, bit_off);
        if (rec->code == NV_VST_CODE_ENTRY &&
            rec->ops[0] >= sem->mod.value_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_VALUE_SYMTAB, rec->code, bit_off);
        if (rec->code == NV_VST_CODE_BBENTRY &&
            rec->ops[0] >= nv_sem_current_fn(sem)->block_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_VALUE_SYMTAB, rec->code, bit_off);
        for (uint32_t i = 1u; i < rec->count; i++) {
            if (rec->ops[i] < 0x21u || rec->ops[i] > 0x7eu)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                   NV_BLOCK_VALUE_SYMTAB, rec->code, bit_off);
        }
        if (sem->func_vst_record_count++ >= NVMTL_AIR_SEM_MAX_NAME_RECORDS)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_VALUE_SYMTAB, rec->code, bit_off);
        sem->func_vst_record_seen = 1;
        return NVMTL_AIR_DECODE_OK;
    }
    if (!sem->vst_block_seen)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_VALUE_SYMTAB, rec->code, bit_off);
    if (rec->code != NV_VST_CODE_FUNCTION_ENTRY)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           NV_BLOCK_VALUE_SYMTAB, rec->code, bit_off);
    if (rec->payload_kind != NV_PAYLOAD_NONE || rec->count != 2u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_VALUE_SYMTAB, rec->code, bit_off);
    if (rec->ops[0] > UINT32_MAX || rec->ops[1] > UINT32_MAX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_VALUE_SYMTAB, rec->code, bit_off);
    sem->vst_record_seen = 1;
    sem->vst_record_count++;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_module_record(nv_state_t *s, nv_ctx_t *ctx,
                                const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (!sem->module_seen)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    /* Item 360: canonical module order places all module records ahead of the
     * METADATA_KIND table; a later module record is a reordered block. */
    if (sem->metadata_kind_block_seen)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_MODULE, rec->code, bit_off);
    if (sem->vstoffset_seen)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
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
            size_t dlen = 0u;
            if (rec->has_text) {
                if (rec->text_len >= sizeof sem->mod.datalayout)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                                       NV_BLOCK_MODULE, rec->code, bit_off);
                for (uint32_t i = 0; i < rec->text_len; i++) {
                    const unsigned char c = (unsigned char)rec->text[i];
                    if (c < 0x20u || c > 0x7eu)
                        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                           NV_BLOCK_MODULE, rec->code, bit_off);
                }
                memcpy(sem->mod.datalayout, rec->text, rec->text_len);
                sem->mod.datalayout[rec->text_len] = 0;
                dlen = rec->text_len;
            } else {
                int rc = nv_sem_chars_to_buf(rec, 0u, sem->mod.datalayout,
                                             sizeof sem->mod.datalayout);
                if (rc)
                    return nv_sem_fail(s, rc, NV_BLOCK_MODULE, rec->code, bit_off);
                dlen = strlen(sem->mod.datalayout);
            }
            const int drc = nv_sem_validate_datalayout_text(sem->mod.datalayout,
                                                            dlen);
            if (drc)
                return nv_sem_fail(s, drc, NV_BLOCK_MODULE, rec->code, bit_off);
        }
        sem->mod.has_datalayout = 1;
        return NVMTL_AIR_DECODE_OK;
    case NV_MODULE_CODE_SECTIONNAME: {
        if (rec->payload_kind == NV_PAYLOAD_BLOB)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (sem->mod.func_count != 0u || sem->mod.declaration_count != 0u ||
            sem->mod.global_count != 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (rec->count == 0u ||
            rec->count > NVMTL_AIR_SEM_MAX_SECTION_NAME)
            return nv_sem_fail(s,
                               rec->count == 0u
                                   ? NVMTL_AIR_DECODE_ERR_MALFORMED
                                   : NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (sem->mod.section_count >= NVMTL_AIR_SEM_MAX_SECTIONS ||
            rec->count >
                (uint64_t)(NVMTL_AIR_SEM_MAX_SECTION_BYTES -
                           sem->section_bytes_total))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        char name[NVMTL_AIR_SEM_MAX_SECTION_NAME + 1u];
        for (uint32_t i = 0u; i < rec->count; i++) {
            const uint64_t c = rec->ops[i];
            if (c < 0x20u || c > 0x7eu)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                   NV_BLOCK_MODULE, rec->code, bit_off);
            name[i] = (char)c;
        }
        name[rec->count] = 0;
        for (uint32_t i = 0u; i < sem->mod.section_count; i++) {
            if (strcmp(sem->mod.sections[i], name) == 0)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                   NV_BLOCK_MODULE, rec->code, bit_off);
        }
        memcpy(sem->mod.sections[sem->mod.section_count], name,
               rec->count + 1u);
        sem->mod.section_count++;
        sem->section_bytes_total += rec->count;
        return NVMTL_AIR_DECODE_OK;
    }
    case NV_MODULE_CODE_SOURCE_FILENAME: {
        if (sem->mod.has_source_filename ||
            sem->mod.func_count != 0u || sem->mod.declaration_count != 0u ||
            sem->mod.global_count != 0u ||
            rec->payload_kind == NV_PAYLOAD_BLOB)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (rec->count == 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (rec->count > NVMTL_AIR_SEM_MAX_SOURCE_FILENAME)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        for (uint32_t i = 0u; i < rec->count; i++) {
            const uint64_t c = rec->ops[i];
            if (c < 0x20u || c > 0x7eu)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                   NV_BLOCK_MODULE, rec->code, bit_off);
            sem->mod.source_filename[i] = (char)c;
        }
        sem->mod.source_filename[rec->count] = 0;
        sem->mod.has_source_filename = 1;
        return NVMTL_AIR_DECODE_OK;
    }
    case NV_MODULE_CODE_VSTOFFSET:
        return nv_sem_vstoffset_record(s, ctx, rec, bit_off);
    case NV_MODULE_CODE_GLOBALVAR:
        return nv_sem_globalvar_record(s, rec, bit_off);
    case NV_MODULE_CODE_FUNCTION: {
        if (rec->count < 10u || rec->payload_kind == NV_PAYLOAD_BLOB)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (rec->count > 21u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (rec->ops[0] > UINT32_MAX || rec->ops[1] > UINT32_MAX ||
            rec->ops[1] == 0u || rec->ops[2] > UINT32_MAX)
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
        const uint64_t cc = rec->ops[3];
        if (cc != 0u && cc != 8u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        const uint64_t isproto = rec->ops[4];
        if (isproto > 1u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        const uint64_t linkage = rec->ops[5];
        if (linkage != NVMTL_AIR_SEM_LINK_EXTERNAL &&
            linkage != NVMTL_AIR_SEM_LINK_INTERNAL)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (rec->ops[6] > UINT32_MAX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        const uint32_t attr_id = (uint32_t)rec->ops[6];
        const uint64_t align_enc = rec->ops[7];
        /* LLVM parseAlignmentValue: exponent <= MaxAlignmentExponent + 1. */
        if (align_enc > 33u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        const uint64_t alignment = align_enc == 0u ? 0u
                                   : ((uint64_t)1u << (align_enc - 1u));
        if (rec->ops[8] > UINT32_MAX ||
            (uint32_t)rec->ops[8] > sem->mod.section_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        const uint32_t section_id = (uint32_t)rec->ops[8];
        const uint64_t visibility = rec->ops[9];
        if (visibility > 2u ||
            (linkage == NVMTL_AIR_SEM_LINK_INTERNAL && visibility != 0u))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (NV_FUNC_FIELD(rec, 10u) != 0u) /* GC table is not decoded. */
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        const uint64_t unnamed_addr = NV_FUNC_FIELD(rec, 11u);
        if (unnamed_addr > 2u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (NV_FUNC_FIELD(rec, 12u) != 0u || /* prologue data */
            NV_FUNC_FIELD(rec, 13u) != 0u || /* DLL storage class */
            NV_FUNC_FIELD(rec, 14u) != 0u || /* comdat */
            NV_FUNC_FIELD(rec, 15u) != 0u || /* prefix data */
            NV_FUNC_FIELD(rec, 16u) != 0u)   /* personality fn */
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        const uint64_t dso_local = NV_FUNC_FIELD(rec, 17u);
        if (dso_local > 1u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (NV_FUNC_FIELD(rec, 18u) != 0u) /* function address space */
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        const uint64_t part_off = NV_FUNC_FIELD(rec, 19u);
        const uint64_t part_size = NV_FUNC_FIELD(rec, 20u);
        if (part_off > UINT32_MAX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (part_size != 0u) /* non-empty partition name is unsupported */
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (isproto == 0u &&
            sem->mod.func_count >= NVMTL_AIR_SEM_MAX_FUNCTION_DEFS)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        if (!nv_sem_value_room(sem, 1u))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        nvmtl_air_sem_value_t v;
        memset(&v, 0, sizeof v);
        v.kind = NVMTL_AIR_SEM_VALUE_FUNCTION;
        v.type_id = ty;
        if (isproto == 1u) {
            if (sem->func_decl_count >= NVMTL_AIR_SEM_MAX_FUNCTION_DECLS)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                                   NV_BLOCK_MODULE, rec->code, bit_off);
            nv_func_decl_t *decl = &sem->func_decls[sem->func_decl_count++];
            decl->name_offset = (uint32_t)rec->ops[0];
            decl->name_size = (uint32_t)rec->ops[1];
            decl->attr_id = attr_id;
            decl->partition_offset = (uint32_t)part_off;
            decl->value_id = sem->mod.value_count;
            decl->type_id = ty;
            decl->calling_conv = (uint32_t)cc;
            decl->linkage = (uint32_t)linkage;
            decl->bit_off = bit_off;
            v.index = NVMTL_AIR_SEM_NO_INDEX;
            *nv_sem_value(sem, sem->mod.value_count++) = v;
            sem->mod.declaration_count++;
            return NVMTL_AIR_DECODE_OK;
        }
        const uint32_t fi = sem->mod.func_count;
        if (fi >= NVMTL_AIR_SEM_MAX_FUNCTION_DEFS)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_MODULE, rec->code, bit_off);
        /* A definition symbol may not be redefined with the same STRTAB name
         * range (same offset/length means identical name bytes). */
        for (uint32_t d = 0; d < sem->mod.func_count; d++) {
            if (sem->func_defs[d].name_offset == (uint32_t)rec->ops[0] &&
                sem->func_defs[d].name_size == (uint32_t)rec->ops[1])
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                                   NV_BLOCK_MODULE, rec->code, bit_off);
        }
        nvmtl_air_sem_function_t *fn = &sem->mod.functions[fi];
        memset(fn, 0, sizeof *fn);
        fn->value_id = sem->mod.value_count;
        fn->type_id = ty;
        fn->linkage = (uint32_t)linkage;
        fn->section_id = section_id;
        fn->calling_conv = (uint32_t)cc;
        fn->visibility = (uint32_t)visibility;
        fn->unnamed_addr = (uint32_t)unnamed_addr;
        fn->dso_local = (uint32_t)dso_local;
        fn->alignment = alignment;
        fn->partition_offset = (uint32_t)part_off;
        fn->ret_type = sem->mod.types[ty].ret_type;
        fn->param_count = sem->mod.types[ty].param_count;
        for (uint32_t i = 0; i < fn->param_count; i++)
            fn->param_types[i] = sem->mod.types[ty].param_types[i];
        fn->return_value_id = NVMTL_AIR_SEM_NO_INDEX;
        fn->return_const_index = NVMTL_AIR_SEM_NO_INDEX;
        nv_func_def_t *df = &sem->func_defs[fi];
        memset(df, 0, sizeof *df);
        df->value_id = fn->value_id;
        df->name_offset = (uint32_t)rec->ops[0];
        df->name_size = (uint32_t)rec->ops[1];
        df->attr_id = attr_id;
        df->section_id = section_id;
        df->partition_offset = (uint32_t)part_off;
        df->bit_off = bit_off;
        v.index = fi;
        *nv_sem_value(sem, sem->mod.value_count++) = v;
        sem->mod.func_count++;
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
        /* HALF is LLVM f16: 16-bit floating-point value type. Declarations
         * are strict; operations using it stay fail-closed in constants and
         * function bodies. */
        t.kind = NVMTL_AIR_SEM_TYPE_HALF;
        t.float_bits = 16u;
        break;
    case NV_TYPE_CODE_LABEL:
        if (rec->count != 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        /* LABEL is LLVM's zero-operand non-value basic-block type. The
         * standalone declaration is accepted strictly; every value/aggregate/
         * parameter/return/pointee/storage/arithmetic reference stays
         * rejected by the existing value-kind and reference guards. */
        t.kind = NVMTL_AIR_SEM_TYPE_LABEL;
        break;
    case NV_TYPE_CODE_METADATA:
        if (rec->count != 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        /* Metadata declaration is strict; its legal reference context is a
         * function-type parameter (intrinsic declaration). By-value, pointer,
         * aggregate and return references stay rejected. */
        t.kind = NVMTL_AIR_SEM_TYPE_METADATA;
        break;
    case NV_TYPE_CODE_OPAQUE:
        if (rec->count != 1u || rec->ops[0] != 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_TYPE, rec->code, bit_off);
        /* Incomplete type: named by a preceding STRUCT_NAME when present;
         * only valid behind a pointer, never by value. */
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
                rec->ops[1] != 1u &&
                !(rec->ops[1] == 0u && pointee < cur_type &&
                  sem->mod.types[pointee].kind == NVMTL_AIR_SEM_TYPE_FUNCTION))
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
        if (et->kind == NVMTL_AIR_SEM_TYPE_HALF) {
            /* HALF lanes must carry the exact f16 width (16 bits). */
            if (et->float_bits != 16u)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_TYPE, rec->code, bit_off);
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
        if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR))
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
            /* METADATA has exactly one legal type-table reference context:
             * an intrinsic function-type parameter declaration. */
            if (pk == NVMTL_AIR_SEM_TYPE_METADATA) {
                t.param_types[i] = pty;
                continue;
            }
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

/* Item 357: module-level CONSTANTS_BLOCK (block 11) record path delegated to
 * the independent Item 347 decoder-private constants decoder. The record is validated
 * and only then committed to the shared module constant/value tables; any
 * failure leaves no partial constant or value entry. UNDEF/POISON/CE_CAST and
 * aggregates depending on them keep executable = 0 (never zero/executable). */
static int nv_sem_module_const_record(nv_state_t *s, const nv_record_t *rec,
                                      size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (!sem->mod_const_active)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_CONSTANTS, rec->code, bit_off);
    nv_dconst_record_t cr;
    memset(&cr, 0, sizeof cr);
    cr.code = rec->code;
    cr.operands = rec->ops;
    cr.operand_count = rec->count;
    cr.payload_kind = (uint32_t)rec->payload_kind;
    cr.bit_offset = bit_off;
    if (sem->mod.scalable_cfg &&
        (!sem->mod.cfg_storage ||
         !sem->mod_const.overflow_values) &&
        sem->mod_const.const_count >= NV_DCONST_MAX_CONSTANTS) {
        if (!nv_sem_ensure_cfg_storage(&sem->mod))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_NOMEM,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        sem->mod_const.overflow_values =
            (nv_dconst_value_t *)sem->mod.cfg_storage->dconst_overflow;
        sem->mod_const.overflow_capacity =
            sem->mod.cfg_storage->dconst_overflow_count;
    }
    nvmtl_air_decode_error_t cerr;
    memset(&cerr, 0, sizeof cerr);
    const uint32_t prev_count = sem->mod_const.const_count;
    const int rc = nv_dconst_record(&sem->mod_const, &cr, &cerr);
    if (rc != NVMTL_AIR_DECODE_OK)
        return nv_sem_fail(s, rc, NV_BLOCK_CONSTANTS, rec->code, bit_off);
    if (sem->mod_const.const_count == prev_count)
        return NVMTL_AIR_DECODE_OK; /* SETTYPE adds no value id */
    const nv_dconst_value_t *mv =
        nv_dconst_value_at(&sem->mod_const, sem->mod_const.const_count - 1u);
    if (!mv)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_CONSTANTS, rec->code, bit_off);
    const uint32_t const_limit = sem->mod.scalable_cfg
        ? NVMTL_AIR_SEM_MAX_SCALABLE_CONSTANTS : NVMTL_AIR_SEM_MAX_CONSTANTS;
    if (sem->mod.const_count >= const_limit ||
        !nv_sem_value_room(sem, 1u))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_CONSTANTS, rec->code, bit_off);
    if (sem->mod.scalable_cfg &&
        (sem->mod.const_count >= NVMTL_AIR_SEM_MAX_CONSTANTS ||
         sem->mod.value_count >= NVMTL_AIR_SEM_MAX_VALUES) &&
        !nv_sem_ensure_cfg_storage(&sem->mod))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_NOMEM,
                           NV_BLOCK_CONSTANTS, rec->code, bit_off);
    if (sem->mod_const_value_base > sem->mod.value_count ||
        (uint64_t)sem->mod_const_value_base +
                (uint64_t)sem->mod.const_count != (uint64_t)mv->value_id ||
        mv->value_id != sem->mod.value_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_CONSTANTS, rec->code, bit_off);
    if (mv->type_id >= sem->mod.type_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_CONSTANTS, rec->code, bit_off);
    const nvmtl_air_sem_type_t *mty = &sem->mod.types[mv->type_id];
    uint32_t kind = 0u;
    switch (mv->kind) {
    case NV_DCONST_KIND_INTEGER:
        kind = NVMTL_AIR_SEM_CONST_INTEGER;
        break;
    case NV_DCONST_KIND_FLOAT:
        kind = NVMTL_AIR_SEM_CONST_FLOAT;
        break;
    case NV_DCONST_KIND_ZERO:
        kind = NVMTL_AIR_SEM_CONST_NULL;
        break;
    case NV_DCONST_KIND_AGGREGATE:
        kind = (mty->kind == NVMTL_AIR_SEM_TYPE_VECTOR)
                   ? NVMTL_AIR_SEM_CONST_VECTOR
                   : NVMTL_AIR_SEM_CONST_AGGREGATE;
        break;
    case NV_DCONST_KIND_DATA:
        kind = (mty->kind == NVMTL_AIR_SEM_TYPE_VECTOR)
                   ? NVMTL_AIR_SEM_CONST_VECTOR
                   : NVMTL_AIR_SEM_CONST_DATA;
        break;
    case NV_DCONST_KIND_UNDEF:
        kind = NVMTL_AIR_SEM_CONST_UNDEF;
        break;
    case NV_DCONST_KIND_POISON:
        kind = NVMTL_AIR_SEM_CONST_POISON;
        break;
    case NV_DCONST_KIND_CAST:
        kind = NVMTL_AIR_SEM_CONST_CAST;
        break;
    case NV_DCONST_KIND_GEP:
        kind = NVMTL_AIR_SEM_CONST_GEP;
        break;
    default:
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_CONSTANTS, rec->code, bit_off);
    }
    if (mv->elem_count > NVMTL_AIR_SEM_MAX_CONST_ELEMENTS)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_CONSTANTS, rec->code, bit_off);
    nvmtl_air_sem_const_t c;
    memset(&c, 0, sizeof c);
    c.kind = kind;
    c.type_id = mv->type_id;
    c.bit_width = mv->bit_width;
    c.value_id = mv->value_id;
    c.bits = mv->bits;
    c.signed_value = mv->signed_value;
    c.elem_type = mv->elem_type_id;
    c.elem_count = mv->elem_count;
    for (uint32_t i = 0u; i < mv->elem_count; i++)
        c.elem_bits[i] = mv->elements[i];
    /* Existing vector callers/text expect raw element *bits*; Item 347
     * AGGREGATE operands are validated absolute prior value ids. */
    if (kind == NVMTL_AIR_SEM_CONST_VECTOR &&
        mv->kind == NV_DCONST_KIND_AGGREGATE) {
        for (uint32_t i = 0u; i < mv->elem_count; i++) {
            const uint64_t vid64 = mv->elements[i];
            if (vid64 > UINT32_MAX ||
                (uint32_t)vid64 >= sem->mod.value_count)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_CONSTANTS, rec->code, bit_off);
            const nvmtl_air_sem_value_t *pv =
                nv_sem_value(sem, (uint32_t)vid64);
            if (pv->kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
                pv->index >= sem->mod.const_count)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_CONSTANTS, rec->code, bit_off);
            const nvmtl_air_sem_const_t *ec =
                nv_sem_const_at(&sem->mod, pv->index);
            if (!ec)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_CONSTANTS, rec->code, bit_off);
            c.elem_bits[i] = ec->executable ? ec->bits : 0u;
        }
    }
    c.executable = mv->executable ? 1u : 0u;
    c.record_code = mv->record_code;
    c.cast_opcode = mv->cast_opcode;
    c.source_type_id = mv->source_type_id;
    c.source_value_id = mv->source_value_id;
    c.gep_source_type_id = mv->gep_source_type_id;
    c.gep_base_type_id = mv->gep_base_type_id;
    c.gep_base_value_id = mv->gep_base_value_id;
    c.gep_pointee_type_id = mv->gep_pointee_type_id;
    c.gep_offset_align = mv->gep_offset_align;
    c.gep_index_count = mv->gep_index_count;
    c.gep_offset = mv->gep_offset;
    /* Commit constant and shared value numbering only after full validation. */
    nvmtl_air_sem_const_t *dst = nv_sem_const_mut(sem, sem->mod.const_count);
    if (!dst)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_CONSTANTS, rec->code, bit_off);
    *dst = c;
    nvmtl_air_sem_value_t val;
    memset(&val, 0, sizeof val);
    val.kind = NVMTL_AIR_SEM_VALUE_CONSTANT;
    val.type_id = c.type_id;
    val.index = sem->mod.const_count;
    *nv_sem_value(sem, sem->mod.value_count) = val;
    sem->mod.const_count++;
    sem->mod.value_count++;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_local_const_gep(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (!(sem->flags & (NVMTL_AIR_SEMANTIC_FLAG_LOCAL_CONST_GEP |
                        NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT)))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_CONSTANTS, rec->code, bit_off);

    /* Earlier constants, including local indices, are already in the
     * semantic value table. Only a module global may be the GEP base. */
    const nv_dconst_view_t view = {
        .types = sem->mod.types,
        .type_count = sem->mod.type_count,
        .value_base = sem->mod.value_count,
        .resolve_prior = nv_sem_const_resolve_prior,
        .resolve_ctx = sem,
        .resolve_prior_value = nv_sem_const_resolve_prior_value,
    };
    const nv_dconst_record_t record = {
        .operands = rec->ops,
        .operand_count = rec->count,
        .payload_kind = rec->payload_kind,
    };
    nv_dconst_value_t gep = {.type_id = sem->current_const_type};
    int rc = nv_gep_decode_record(&view, NULL, 0u, &record, &gep);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_CONSTANTS, rec->code, bit_off);
    const nvmtl_air_sem_value_t *base = nv_sem_value(sem, gep.gep_base_value_id);
    if (base->kind != NVMTL_AIR_SEM_VALUE_GLOBALVAR || base->index >= sem->mod.global_count ||
        sem->mod.globals[base->index].addrspace != NV_SEM_GLOBAL_MEM_ADDRSPACE)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_CONSTANTS, rec->code, bit_off);

    rc = nv_sem_add_const_full(s, NVMTL_AIR_SEM_CONST_GEP, gep.type_id,
                               0u, 0u, 0, gep.executable, rec->code);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_CONSTANTS, rec->code, bit_off);
    nvmtl_air_sem_const_t *out = nv_sem_const_mut(sem, sem->mod.const_count - 1u);
    out->gep_source_type_id = gep.gep_source_type_id;
    out->gep_base_type_id = gep.gep_base_type_id;
    out->gep_base_value_id = gep.gep_base_value_id;
    out->gep_pointee_type_id = gep.gep_pointee_type_id;
    out->gep_offset_align = gep.gep_offset_align;
    out->gep_index_count = gep.gep_index_count;
    out->gep_offset = gep.gep_offset;
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_const_record(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (!sem->in_function)
        return nv_sem_module_const_record(s, rec, bit_off);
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
                !((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR) &&
                  (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO) &&
                  k == NVMTL_AIR_SEM_TYPE_STRUCT) &&
                !(sem->mod.scalable_cfg && nv_sem_type_kind_is_value(k)))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_CONSTANTS, rec->code, bit_off);
            sem->current_const_type = tid;
        }
        return NVMTL_AIR_DECODE_OK;
    case NV_CST_CODE_UNDEF:
    case NV_CST_CODE_POISON: {
        /* Item 379 (ported from Item 375): function-local block 11 strict
         * non-executable constants. The wire record has exactly zero operands
         * and no payload; the active SETTYPE must be an existing
         * legacy-legible value type (i32/i64, pointer, or FLOAT/VECTOR under
         * FLOAT_VECTOR). The value consumes the next function-local value id
         * and is never executable or a zeroinitializer. */
        if (rec->count != 0u || rec->payload_kind != NV_PAYLOAD_NONE)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        if (sem->current_const_type == NVMTL_AIR_SEM_NO_INDEX ||
            sem->current_const_type >= sem->mod.type_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        const nvmtl_air_sem_type_t *t = &sem->mod.types[sem->current_const_type];
        /* Track G20-A: under SCALABLE_CFG any validated value type (including
         * aggregate/array/half layouts) may carry an inert non-executable
         * UNDEF/POISON constant; it stays non-executable and only the audited
         * instruction subset may consume it. */
        if (sem->mod.scalable_cfg && t->kind != NVMTL_AIR_SEM_TYPE_STRUCT &&
            nv_sem_type_kind_is_value(t->kind)) {
            const uint32_t swidth =
                nv_sem_type_bit_width(&sem->mod, sem->current_const_type);
            rc = nv_sem_add_const_full(
                s, rec->code == NV_CST_CODE_UNDEF ? NVMTL_AIR_SEM_CONST_UNDEF
                                                  : NVMTL_AIR_SEM_CONST_POISON,
                sem->current_const_type, swidth, 0u, 0, 0u, rec->code);
            if (rc) return nv_sem_fail(s, rc, NV_BLOCK_CONSTANTS, rec->code, bit_off);
            return NVMTL_AIR_DECODE_OK;
        }
        if (t->kind == NVMTL_AIR_SEM_TYPE_STRUCT) {
            /* The aggregate remains inert until a checked insertvalue. */
            if (rec->code != NV_CST_CODE_UNDEF)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_CONSTANTS, rec->code, bit_off);
            if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR) ||
                !(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_CONSTANTS, rec->code, bit_off);
            const int scalable_output =
                nv_sem_is_scalable_vertex_output(sem, sem->current_const_type);
            if (!scalable_output &&
                !nv_sem_type_is_struct2vec4f32(&sem->mod, sem->current_const_type) &&
                (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI) ||
                 !nv_sem_type_is_packed_varyings(&sem->mod, sem->current_const_type)))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_CONSTANTS, rec->code, bit_off);
            if (!scalable_output && nv_sem_current_fn(sem)->block_count != 1u &&
                !(sem->mod.scalable_cfg &&
                  nv_sem_type_is_packed_varyings(&sem->mod, sem->current_const_type) &&
                  sem->named_stage == NVMTL_AIR_SEM_STAGE_FRAGMENT))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_CONSTANTS, rec->code, bit_off);
            const uint32_t swidth =
                nv_sem_type_bit_width(&sem->mod, sem->current_const_type);
            rc = nv_sem_add_const_full(s, NVMTL_AIR_SEM_CONST_UNDEF,
                                       sem->current_const_type, swidth, 0u, 0,
                                       0u, rec->code);
            if (rc) return nv_sem_fail(s, rc, NV_BLOCK_CONSTANTS, rec->code, bit_off);
            return NVMTL_AIR_DECODE_OK;
        }
        if (t->kind != NVMTL_AIR_SEM_TYPE_INTEGER &&
            t->kind != NVMTL_AIR_SEM_TYPE_POINTER &&
            !((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR) &&
              (t->kind == NVMTL_AIR_SEM_TYPE_FLOAT ||
               t->kind == NVMTL_AIR_SEM_TYPE_VECTOR)))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        const uint32_t width =
            nv_sem_type_bit_width(&sem->mod, sem->current_const_type);
        if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR && width == 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        rc = nv_sem_add_const_full(
            s,
            rec->code == NV_CST_CODE_UNDEF ? NVMTL_AIR_SEM_CONST_UNDEF
                                           : NVMTL_AIR_SEM_CONST_POISON,
            sem->current_const_type, width, 0u, 0, 0u, rec->code);
        if (rc) return nv_sem_fail(s, rc, NV_BLOCK_CONSTANTS, rec->code, bit_off);
        return NVMTL_AIR_DECODE_OK;
    }
    case NV_CST_CODE_CE_GEP:
    case NV_CST_CODE_CE_INBOUNDS_GEP:
        return nv_sem_local_const_gep(s, rec, bit_off);
    case NV_CST_CODE_CE_CAST: {
        if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        if (rec->count != 3u || rec->payload_kind != NV_PAYLOAD_NONE)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        const uint32_t dst_id = sem->current_const_type;
        if (dst_id >= sem->mod.type_count ||
            rec->ops[1] >= sem->mod.type_count ||
            rec->ops[2] >= sem->mod.value_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        const uint32_t src_id = (uint32_t)rec->ops[1];
        const uint32_t src_value = (uint32_t)rec->ops[2];
        const nvmtl_air_sem_type_t *src = &sem->mod.types[src_id];
        const nvmtl_air_sem_type_t *dst = &sem->mod.types[dst_id];
        if (rec->ops[0] != NV_CAST_WIRE_BITCAST ||
            src->kind != NVMTL_AIR_SEM_TYPE_POINTER ||
            dst->kind != NVMTL_AIR_SEM_TYPE_POINTER ||
            src->addrspace != dst->addrspace)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        const nvmtl_air_sem_value_t *v = nv_sem_value(sem, src_value);
        /* Only direct global addresses have a proven pointer type here.
         * The value table records their storage type separately. */
        if (v->kind != NVMTL_AIR_SEM_VALUE_GLOBALVAR ||
            v->index >= sem->mod.global_count ||
            src->pointee_type != sem->mod.globals[v->index].type_id ||
            src->addrspace != sem->mod.globals[v->index].addrspace)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        rc = nv_sem_add_const_full(s, NVMTL_AIR_SEM_CONST_CAST, dst_id,
                                   0u, 0u, 0, 0u, rec->code);
        if (rc) return nv_sem_fail(s, rc, NV_BLOCK_CONSTANTS, rec->code, bit_off);
        nvmtl_air_sem_const_t *out = nv_sem_const_mut(sem, sem->mod.const_count - 1u);
        out->cast_opcode = NV_CAST_WIRE_BITCAST;
        out->source_type_id = src_id;
        out->source_value_id = src_value;
        return NVMTL_AIR_DECODE_OK;
    }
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
        /* Track G20-A: under SCALABLE_CFG a zeroinitializer (CST_CODE_NULL)
         * is admitted for any validated value type, including aggregate,
         * array and half layouts. The width is recorded when computable. */
        if (sem->mod.scalable_cfg && nv_sem_type_kind_is_value(t->kind)) {
            const uint32_t nwidth =
                nv_sem_type_bit_width(&sem->mod, sem->current_const_type);
            rc = nv_sem_add_const(s, NVMTL_AIR_SEM_CONST_NULL,
                                  sem->current_const_type, nwidth, 0u, 0);
            if (rc) return nv_sem_fail(s, rc, NV_BLOCK_CONSTANTS, rec->code, bit_off);
            return NVMTL_AIR_DECODE_OK;
        }
        if (t->kind == NVMTL_AIR_SEM_TYPE_STRUCT) {
            if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR) ||
                !t->is_packed || t->is_named || t->field_count == 0u ||
                t->field_count > 2u)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_CONSTANTS, rec->code, bit_off);
            uint32_t width = 0u;
            for (uint32_t i = 0u; i < t->field_count; i++) {
                const uint32_t ftid = t->field_types[i];
                if (ftid >= sem->mod.type_count)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                       NV_BLOCK_CONSTANTS, rec->code, bit_off);
                const nvmtl_air_sem_type_t *ft = &sem->mod.types[ftid];
                uint32_t fw = nv_sem_type_bit_width(&sem->mod, ftid);
                if (ft->kind != NVMTL_AIR_SEM_TYPE_FLOAT &&
                    ft->kind != NVMTL_AIR_SEM_TYPE_HALF &&
                    ft->kind != NVMTL_AIR_SEM_TYPE_VECTOR)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                       NV_BLOCK_CONSTANTS, rec->code, bit_off);
                if (fw == 0u || width > UINT32_MAX - fw)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                       NV_BLOCK_CONSTANTS, rec->code, bit_off);
                width += fw;
            }
            rc = nv_sem_add_const(s, NVMTL_AIR_SEM_CONST_NULL,
                                  sem->current_const_type, width, 0u, 0);
            if (rc) return nv_sem_fail(s, rc, NV_BLOCK_CONSTANTS, rec->code, bit_off);
            return NVMTL_AIR_DECODE_OK;
        }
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
        /* Item 387: scalar float CST_CODE_NULL (record 2) is LLVM's
         * zeroinitializer for the supported f32 FLOAT type: exact +0.0 with
         * bits 0x00000000. Only FLOAT_VECTOR enables f32 types at all; f16
         * HALF and un-flagged or non-32-bit float types stay rejected. -0.0
         * is a distinct CST_CODE_FLOAT 0x80000000 payload and is never
         * rewritten here; UNDEF/POISON remain separate non-executable kinds. */
        if (t->kind == NVMTL_AIR_SEM_TYPE_FLOAT) {
            if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR) ||
                t->float_bits != 32u)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_CONSTANTS, rec->code, bit_off);
            rc = nv_sem_add_const(s, NVMTL_AIR_SEM_CONST_NULL,
                                  sem->current_const_type, 32u, 0u, 0);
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
        const int half_ok = sem->mod.scalable_cfg &&
            t->kind == NVMTL_AIR_SEM_TYPE_HALF && t->float_bits == 16u;
        if ((t->kind != NVMTL_AIR_SEM_TYPE_FLOAT || t->float_bits != 32u) && !half_ok)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        const uint32_t fwidth = half_ok ? 16u : 32u;
        const uint64_t fmask = half_ok ? 0xFFFFull : 0xFFFFFFFFull;
        if (rec->ops[0] > fmask)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        rc = nv_sem_add_const(s, NVMTL_AIR_SEM_CONST_FLOAT,
                              sem->current_const_type, fwidth,
                              (uint64_t)rec->ops[0], 0);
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
        uint8_t elem_non_exec_mask = 0u;
        memset(elem_bits, 0, sizeof elem_bits);
        int lane_non_exec = 0;
        for (uint32_t i = 0; i < t->elem_count; i++) {
            /* LLVM bitcode CONSTANTS_BLOCK aggregate operands are absolute
             * module/function value IDs (unlike version-1 instruction operands
             * such as RET, which are relative). */
            const uint64_t abs_id = rec->ops[i];
            if (abs_id >= (uint64_t)sem->mod.value_count)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_CONSTANTS, rec->code, bit_off);
            const uint32_t val_id = (uint32_t)abs_id;
            const nvmtl_air_sem_value_t *v = nv_sem_value(sem, val_id);
            if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
                v->index >= sem->mod.const_count)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_CONSTANTS, rec->code, bit_off);
            const nvmtl_air_sem_const_t *ec = nv_sem_const_at(&sem->mod, v->index);
            if (ec->type_id != t->elem_type)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_CONSTANTS, rec->code, bit_off);
            const int non_exec =
                (ec->kind == NVMTL_AIR_SEM_CONST_UNDEF ||
                 ec->kind == NVMTL_AIR_SEM_CONST_POISON);
            const int fp_elem = et->kind == NVMTL_AIR_SEM_TYPE_FLOAT ||
                (sem->mod.scalable_cfg && et->kind == NVMTL_AIR_SEM_TYPE_HALF);
            if (fp_elem) {
                /* Item 387: an executable exact-type scalar f32/f16
                 * CST_CODE_NULL constant is +0.0 (bits 0) and may be an
                 * aggregate lane just like a CST_CODE_FLOAT lane. UNDEF/POISON
                 * lanes stay non-executable via non_exec (the aggregate itself
                 * is marked executable = 0 below); -0.0 keeps its sign bit. */
                const uint32_t fbits = et->kind == NVMTL_AIR_SEM_TYPE_HALF ? 16u : 32u;
                const uint64_t fmask = fbits == 16u ? 0xFFFFull : 0xFFFFFFFFull;
                const int null_lane = (ec->kind == NVMTL_AIR_SEM_CONST_NULL);
                if (!non_exec &&
                    ((!null_lane &&
                      (ec->kind != NVMTL_AIR_SEM_CONST_FLOAT ||
                       ec->bit_width != fbits)) ||
                     (null_lane &&
                      (!ec->executable || ec->bit_width != fbits ||
                       ec->bits != 0u))))
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                       NV_BLOCK_CONSTANTS, rec->code, bit_off);
                elem_bits[i] = non_exec ? 0u : (ec->bits & fmask);
            } else {
                if (!non_exec &&
                    ec->kind != NVMTL_AIR_SEM_CONST_INTEGER &&
                    ec->kind != NVMTL_AIR_SEM_CONST_NULL)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                       NV_BLOCK_CONSTANTS, rec->code, bit_off);
                elem_bits[i] = non_exec ? 0u : ec->bits;
            }
            if (non_exec) {
                lane_non_exec = 1;
                const uint32_t tag = (ec->kind == NVMTL_AIR_SEM_CONST_UNDEF) ? 1u : 2u;
                elem_non_exec_mask |= (uint8_t)(tag << (i * 2u));
            }
        }
        const uint32_t width = nv_sem_type_bit_width(&sem->mod, sem->current_const_type);
        if (width == 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_CONSTANTS, rec->code, bit_off);
        rc = nv_sem_add_const(s, NVMTL_AIR_SEM_CONST_VECTOR,
                              sem->current_const_type, width, 0u, 0);
        if (rc) return nv_sem_fail(s, rc, NV_BLOCK_CONSTANTS, rec->code, bit_off);
        nvmtl_air_sem_const_t *out = nv_sem_const_mut(sem, sem->mod.const_count - 1u);
        out->elem_type = t->elem_type;
        out->elem_count = t->elem_count;
        memcpy(out->elem_bits, elem_bits, sizeof elem_bits);
        if (lane_non_exec) out->bits = (uint64_t)elem_non_exec_mask;
        /* An aggregate over any UNDEF/POISON lane is strictly non-executable,
         * preserving the non-zero/non-executable contract; executable lanes
         * keep their exact bit patterns. */
        if (lane_non_exec) out->executable = 0u;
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
            } else if (et->kind == NVMTL_AIR_SEM_TYPE_HALF) {
                if (!sem->mod.scalable_cfg || et->float_bits != 16u ||
                    raw > 0xFFFFull)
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
        nvmtl_air_sem_const_t *out = nv_sem_const_mut(sem, sem->mod.const_count - 1u);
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

/* Item 382: minimal acyclic basic-block BR terminator. Unconditional record
 * is [target]; conditional record is [true_target, false_target, cond_rel]
 * with the condition encoded like every function operand relative to the
 * current shared value count and required to have exact i1 type. Targets are
 * 0-based block indices in this function only; branch pseudo-instructions
 * delimit blocks in fn->insts[] and consume no value id. */
static int nv_sem_inst_br(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    if (fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (fn->block_count == 0u ||
        fn->block_count > nv_sem_block_limit(sem) ||
        sem->cfg_block_count != fn->block_count ||
        sem->cfg_block_index >= fn->block_count ||
        sem->cfg_terminators >= fn->block_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->payload_kind != NV_PAYLOAD_NONE)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    nvmtl_air_sem_inst_t inst;
    memset(&inst, 0, sizeof inst);
    inst.value_id = NVMTL_AIR_SEM_NO_INDEX;
    inst.type_id = NVMTL_AIR_SEM_NO_INDEX;
    inst.elem_type_id = NVMTL_AIR_SEM_NO_INDEX;
    if (rec->count == 1u) {
        if (rec->ops[0] > UINT32_MAX ||
            (uint32_t)rec->ops[0] >= fn->block_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        inst.kind = NVMTL_AIR_SEM_INST_BR;
        inst.operand_count = 1u;
        inst.operands[0].kind = NVMTL_AIR_SEM_VALUE_NONE;
        inst.operands[0].index = (uint32_t)rec->ops[0];
    } else if (rec->count == 3u) {
        if (rec->ops[0] > UINT32_MAX ||
            (uint32_t)rec->ops[0] >= fn->block_count ||
            rec->ops[1] > UINT32_MAX ||
            (uint32_t)rec->ops[1] >= fn->block_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const uint64_t base = (uint64_t)sem->mod.value_count;
        nvmtl_air_sem_value_t cond;
        int rc = nv_sem_resolve_operand(s, rec, base, rec->ops[2], bit_off,
                                        &cond);
        if (rc) return rc;
        const uint32_t ct = nv_sem_value_type_id(&sem->mod, fn, &cond);
        if (!nv_sem_type_is_int(&sem->mod, ct, 1u))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (cond.kind == NVMTL_AIR_SEM_VALUE_CONSTANT &&
            (cond.index >= sem->mod.const_count ||
             !(*nv_sem_const_at(&sem->mod, cond.index)).executable))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        inst.kind = NVMTL_AIR_SEM_INST_CBR;
        inst.type_id = ct;
        inst.operand_count = 3u;
        inst.operands[0] = cond;
        inst.operands[1].kind = NVMTL_AIR_SEM_VALUE_NONE;
        inst.operands[1].index = (uint32_t)rec->ops[0];
        inst.operands[2].kind = NVMTL_AIR_SEM_VALUE_NONE;
        inst.operands[2].index = (uint32_t)rec->ops[1];
    } else {
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    int rc = nv_sem_inst_append_raw(s, &inst);
    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    sem->cfg_block_index++;
    sem->cfg_terminators++;
    return NVMTL_AIR_DECODE_OK;
}

/* LLVM writes [type, relative condition, default block, (absolute constant
 * ID, destination block)...]. Case values use the condition's exact type. */
static int nv_sem_inst_switch(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_module_t *mod = &sem->mod;
    nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    int rc = NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC;
    if (!mod->scalable_cfg) goto fail;
    rc = NVMTL_AIR_DECODE_ERR_MALFORMED;
    if (fn->has_return || fn->block_count < 2u ||
        sem->cfg_block_index >= fn->block_count || sem->cfg_terminators >= fn->block_count ||
        rec->payload_kind != NV_PAYLOAD_NONE || rec->count < 3u || !(rec->count & 1u)) goto fail;

    nvmtl_air_sem_value_t cond;
    rc = nv_sem_resolve_operand(s, rec, mod->value_count, rec->ops[1], bit_off, &cond);
    if (rc) return rc;
    rc = NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const uint32_t type = nv_sem_value_type_id(mod, fn, &cond);
    uint32_t width = 0u;
    if (rec->ops[0] != type || rec->ops[2] >= fn->block_count ||
        !nv_sem_type_int_bits(mod, type, &width) || width == 0u || width > 64u ||
        !nv_sem_operand_defined(mod, &cond)) goto fail;
    if (!nv_sem_ensure_cfg_storage(mod)) {
        rc = NVMTL_AIR_DECODE_ERR_NOMEM;
        goto fail;
    }
    const uint32_t count = (rec->count - 3u) / 2u;
    const uint32_t start = nv_cfg_priv(mod)->case_count;
    if (count > NVMTL_AIR_SEM_MAX_SWITCH_CASES - start) {
        rc = NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
        goto fail;
    }
    nv_switch_case_t *cases = nv_cfg_priv(mod)->cases + start;
    for (uint32_t i = 0u; i < count; i++) {
        const uint64_t id = rec->ops[3u + 2u * i];
        const uint64_t target = rec->ops[4u + 2u * i];
        if (id >= mod->value_count || target >= fn->block_count) goto fail;
        const nvmtl_air_sem_value_t *value = nv_sem_value(sem, (uint32_t)id);
        if (value->kind != NVMTL_AIR_SEM_VALUE_CONSTANT || value->index >= mod->const_count ||
            value->type_id != type) goto fail;
        const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, value->index);
        if (!c->executable || (c->kind != NVMTL_AIR_SEM_CONST_NULL &&
                               c->kind != NVMTL_AIR_SEM_CONST_INTEGER)) goto fail;
        const uint64_t bits = c->bits & nv_width_mask(width);
        for (uint32_t j = 0u; j < i; j++)
            if (cases[j].bits == bits) goto fail;
        cases[i] = (nv_switch_case_t){bits, (uint32_t)target};
    }
    nvmtl_air_sem_inst_t in = {
        .kind = NVMTL_AIR_SEM_INST_SWITCH,
        .type_id = type,
        .value_id = NVMTL_AIR_SEM_NO_INDEX,
        .operand_count = 2u,
        .operands = {cond, {.index = (uint32_t)rec->ops[2]}},
        .elem_type_id = start,
        .opcode = count,
    };
    rc = nv_sem_inst_append_raw(s, &in);
    if (rc) goto fail;
    nv_cfg_priv(mod)->case_count += count;
    sem->cfg_block_index++;
    sem->cfg_terminators++;
    return NVMTL_AIR_DECODE_OK;
fail:
    return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
}

/* Item 412: classify a structurally validated PARAMATTR_GROUP record for the
 * direct-call side-effect proof. Only ENUM attributes in the measured benign
 * set (AIR enum encoding verified independently) are recognized; every other
 * token/attribute marks the group unknown (rejected only when a call
 * references it, preserving all existing non-call attribute behavior). */
static void nv_sem_classify_attr_group(nv_sem_state_t *sem, uint32_t gid,
                                       const nv_record_t *rec)
{
    if (gid >= NVMTL_AIR_SEM_MAX_ATTR_GROUPS + 1u) return;
    nv_attr_group_info_t *gi = &sem->attr_group_info[gid];
    memset(gi, 0, sizeof *gi);
    gi->defined = 1u;
    if (rec->ops[1] != NVMTL_AIR_SEM_NO_INDEX) gi->non_function_index = 1u;
    if (!gi->non_function_index || rec->ops[1] == 1u || rec->ops[1] == 2u) {
        gi->sample_index = gi->non_function_index ? (uint8_t)rec->ops[1] : 0u;
        gi->sample_attrs = 1u;
        for (uint32_t a = 2u; a < rec->count; a += 2u) {
            const uint64_t attr = a + 1u < rec->count ? rec->ops[a + 1u] : 0u;
            if (rec->ops[a] != NV_ATTR_TAG_ENUM ||
                (gi->non_function_index ? (attr != 11u && attr != 21u) :
                 (attr != 18u && attr != 20u && attr != 21u && attr != 43u &&
                  attr != 45u && attr != 61u && attr != 62u && attr != 70u))) {
                gi->sample_attrs = 0u;
                break;
            }
            if (attr == 21u) gi->sample_readonly = 1u;
        }
    }
    uint32_t i = 2u;
    while (i < rec->count) {
        const uint64_t tag = rec->ops[i];
        if (tag == NV_ATTR_TAG_ENUM) {
            if (i + 1u >= rec->count) { gi->unknown = 1u; return; }
            const uint64_t v = rec->ops[i + 1u];
            switch (v) {
            case NV_ATTR_ENUM_NOUNWIND:     gi->nounwind = 1u; break;
            case NV_ATTR_ENUM_READNONE:     gi->readnone = 1u; break;
            case NV_ATTR_ENUM_WILLRETURN:   gi->willreturn = 1u; break;
            case NV_ATTR_ENUM_NOFREE:       gi->nofree = 1u; break;
            case NV_ATTR_ENUM_NOSYNC:       gi->nosync = 1u; break;
            case NV_ATTR_ENUM_MUSTPROGRESS: gi->mustprogress = 1u; break;
            case 11u:
                /* AIR's measured is_function_constant_defined call carries
                 * param 1 enum 11. It is admitted only by the call-site
                 * specific check below. */
                if (!gi->non_function_index || gi->sample_index != 1u)
                    gi->unknown = 1u;
                break;
            default:                        gi->unknown = 1u; break;
            }
            i += 2u;
        } else {
            /* String/string-value or other attribute tags cannot prove
             * absence of side effects in this subset. */
            gi->unknown = 1u;
            return;
        }
    }
}

typedef struct {
    int readnone;
    int nounwind;
    int willreturn;
} nv_call_attr_summary_t;

/* Item 412: evaluate one attribute list referenced by a call or by the callee
 * declaration. Every group must be a function-index attribute group using
 * only the known benign set; unknown attributes/side effects, parameter/return
 * attribute groups and missing references fail closed. */
static int nv_sem_call_attr_list_eval(nv_state_t *s, uint32_t list_id,
                                      nv_call_attr_summary_t *out,
                                      size_t bit_off, int allow_fc_param)
{
    nv_sem_state_t *sem = s->sem;
    memset(out, 0, sizeof *out);
    if (list_id == 0u) return NVMTL_AIR_DECODE_OK;
    if (list_id > sem->attr_list_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, NV_FUNC_CODE_INST_CALL, bit_off);
    const nv_attr_list_entry_t *ent = &sem->attr_lists[list_id - 1u];
    for (uint32_t i = 0u; i < ent->group_count; i++) {
        const uint32_t gid = ent->groups[i];
        if (gid == 0u || gid > NVMTL_AIR_SEM_MAX_ATTR_GROUPS ||
            !sem->attr_group_defined[gid] ||
            !sem->attr_group_info[gid].defined)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, NV_FUNC_CODE_INST_CALL,
                               bit_off);
        const nv_attr_group_info_t *gi = &sem->attr_group_info[gid];
        if (gi->non_function_index &&
            !(allow_fc_param && gi->sample_index == 1u && gi->sample_attrs))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, NV_FUNC_CODE_INST_CALL,
                               bit_off);
        if (gi->unknown)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, NV_FUNC_CODE_INST_CALL,
                               bit_off);
        if (gi->readnone) out->readnone = 1;
        if (gi->nounwind) out->nounwind = 1;
        if (gi->willreturn) out->willreturn = 1;
    }
    return NVMTL_AIR_DECODE_OK;
}

/* Track G20-A: structural-only validation of an attribute reference list for
 * SCALABLE_CFG internal/AIR-intrinsic calls. Every list id and group id must
 * still exist and be defined; the attribute tokens themselves were already
 * structurally validated when the PARAMATTR_GROUP/PARAMATTR blocks were read.
 * Declaration callees using this relaxed path are additionally required at
 * finalize to carry an air. prefix or llvm. prefix intrinsic name. */
static int nv_sem_call_attr_list_struct_ok(const nv_sem_state_t *sem,
                                           uint32_t list_id)
{
    if (list_id == 0u) return 1;
    if (list_id > sem->attr_list_count) return 0;
    const nv_attr_list_entry_t *ent = &sem->attr_lists[list_id - 1u];
    for (uint32_t i = 0u; i < ent->group_count; i++) {
        const uint32_t gid = ent->groups[i];
        if (gid == 0u || gid > NVMTL_AIR_SEM_MAX_ATTR_GROUPS ||
            !sem->attr_group_defined[gid] ||
            !sem->attr_group_info[gid].defined)
            return 0;
    }
    return 1;
}

static int nv_sem_decl_is_fc_defined(const nv_sem_state_t *sem,
                                     const nv_func_decl_t *decl)
{
    static const char name[] = "air.is_function_constant_defined";
    if (!decl || decl->name_size != sizeof(name) - 1u) return 0;
    if (sem->strtab) {
        if ((uint64_t)decl->name_offset + decl->name_size > sem->strtab_len) return 0;
        return memcmp(sem->strtab + decl->name_offset, name, sizeof(name) - 1u) == 0;
    }
    /* Function bodies precede STRTAB in AIR. During that interval use the
     * exact intrinsic signature as a provisional tag. Final validation below
     * rechecks the name once STRTAB has been decoded. */
    if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT) ||
        decl->type_id >= sem->mod.type_count)
        return 0;
    const nvmtl_air_sem_type_t *ft = &sem->mod.types[decl->type_id];
    if (ft->kind != NVMTL_AIR_SEM_TYPE_FUNCTION || ft->param_count != 1u ||
        ft->ret_type >= sem->mod.type_count ||
        !nv_sem_type_is_int(&sem->mod, ft->ret_type, 1u) ||
        ft->param_types[0] >= sem->mod.type_count ||
        sem->mod.types[ft->param_types[0]].kind != NVMTL_AIR_SEM_TYPE_POINTER ||
        sem->mod.types[ft->param_types[0]].addrspace != 2u)
        return 0;
    return 1;
}

static uint32_t nv_sem_find_decl_by_value(const nv_sem_state_t *sem,
                                          uint32_t value_id)
{
    for (uint32_t d = 0u; d < sem->func_decl_count; d++)
        if (sem->func_decls[d].value_id == value_id) return d;
    return NVMTL_AIR_SEM_NO_INDEX;
}

static int nv_sem_sample_attrs(const nv_sem_state_t *sem, uint32_t attrs, int required)
{
    if (attrs == 0u) return !required;
    if (attrs > sem->attr_list_count) return 0;
    const nv_attr_list_entry_t *list = &sem->attr_lists[attrs - 1u];
    uint32_t seen = 0u;
    for (uint32_t i = 0; i < list->group_count; ++i) {
        const uint32_t gid = list->groups[i];
        if (gid == 0u || gid > NVMTL_AIR_SEM_MAX_ATTR_GROUPS) return 0;
        const nv_attr_group_info_t *gi = &sem->attr_group_info[gid];
        if (!gi->defined || !gi->sample_attrs) return 0;
        const uint32_t bit = 1u << gi->sample_index;
        if ((seen & bit) || (gi->sample_index != 0u && !gi->sample_readonly)) return 0;
        if (gi->sample_index == 0u &&
            (!gi->nounwind || !gi->willreturn || (!gi->readnone && !gi->sample_readonly)))
            return 0;
        seen |= bit;
    }
    return (seen & 1u) != 0u;
}

static int nv_sem_sample_operand(nv_state_t *s, const nv_record_t *rec, size_t bit_off,
                                 uint64_t base, uint32_t i, uint32_t type,
                                 nvmtl_air_sem_value_t *out)
{
    const nvmtl_air_sem_module_t *mod = &s->sem->mod;
    const uint64_t rel = rec->ops[4u + i];
    if (i == 1u && rel != 0u && rel <= base && base - rel < mod->value_count &&
        nv_sem_value(s->sem, (uint32_t)(base - rel))->kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR) {
        *out = *nv_sem_value(s->sem, (uint32_t)(base - rel));
        const nvmtl_air_sem_global_t *g = &mod->globals[out->index];
        if (type < mod->type_count && mod->types[type].kind == NVMTL_AIR_SEM_TYPE_POINTER &&
            mod->types[type].addrspace == 2u && g->addrspace == 2u && g->is_constant &&
            (mod->types[type].pointee_type == g->type_id ||
             mod->types[type].pointee_type == NVMTL_AIR_SEM_NO_INDEX)) {
            out->type_id = type;
            return NVMTL_AIR_DECODE_OK;
        }
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    return nv_sem_resolve_operand(s, rec, base, rel, bit_off, out);
}

static int nv_sem_texture_call(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem; nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    const int static_init = (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT) != 0u;
    const int guarded = static_init || (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FRAGMENT_SAMPLE);
    const int sample_array = static_init && rec->count == 14u;
    if (fn->has_return) return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED, NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_TEX_CALL) && !guarded)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->payload_kind != NV_PAYLOAD_NONE || rec->count < 8u || rec->count > (sample_array ? 14u : 13u))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED, NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t base = sem->mod.value_count;
    if (rec->ops[0] > UINT32_MAX || rec->ops[1] > UINT32_MAX || rec->ops[2] > UINT32_MAX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint32_t attrs = (uint32_t)rec->ops[0], cc = (uint32_t)rec->ops[1], fnty = (uint32_t)rec->ops[2];
    if (cc != NV_CALL_CCINFO_BASE && cc != (NV_CALL_CCINFO_BASE | NV_CALL_CCINFO_TAIL))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t rel = rec->ops[3];
    if (rel == 0u || rel > base) return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint32_t callee_abs = (uint32_t)(base - rel);
    if (callee_abs >= sem->mod.value_count || nv_sem_value(sem, (uint32_t)callee_abs)->kind != NVMTL_AIR_SEM_VALUE_FUNCTION)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint32_t di = nv_sem_find_decl_by_value(sem, callee_abs);
    if (di == NVMTL_AIR_SEM_NO_INDEX) return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, NV_BLOCK_FUNCTION, rec->code, bit_off);
    const nv_func_decl_t *decl = &sem->func_decls[di];
    if (decl->calling_conv != 0u || decl->linkage != NVMTL_AIR_SEM_LINK_EXTERNAL || fnty != decl->type_id)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, NV_BLOCK_FUNCTION, rec->code, bit_off);
    int rc;
    if (guarded) {
        if ((!sample_array && rec->count != 13u) || !nv_sem_sample_attrs(sem, attrs, 0) ||
            !nv_sem_sample_attrs(sem, decl->attr_id, 1))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    } else {
        nv_call_attr_summary_t cs, ds;
        rc = nv_sem_call_attr_list_eval(s, attrs, &cs, bit_off, 0); if (rc) return rc;
        rc = nv_sem_call_attr_list_eval(s, decl->attr_id, &ds, bit_off, 0); if (rc) return rc;
        if (!ds.nounwind || !ds.willreturn || (!ds.readnone && rec->count != 9u))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    if (fnty >= sem->mod.type_count || sem->mod.types[fnty].kind != NVMTL_AIR_SEM_TYPE_FUNCTION)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NV_BLOCK_FUNCTION, rec->code, bit_off);
    const nvmtl_air_sem_type_t *ft = &sem->mod.types[fnty];
    const int sample = (rec->count == 13u && ft->param_count == 9u) ||
                       (sample_array && ft->param_count == 10u);
    const int write = rec->count == 9u && ft->param_count == 5u;
    if (!sample && !write) return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NV_BLOCK_FUNCTION, rec->code, bit_off);
    uint32_t f32 = NVMTL_AIR_SEM_NO_INDEX; for (uint32_t i=0u;i<sem->mod.type_count;i++) if (sem->mod.types[i].kind==NVMTL_AIR_SEM_TYPE_FLOAT && sem->mod.types[i].float_bits==32u) { f32=i; break; }
    const uint32_t i1 = nv_sem_find_i1_type(&sem->mod);
    uint32_t i32 = NVMTL_AIR_SEM_NO_INDEX; for (uint32_t i=0u;i<sem->mod.type_count;i++) if (nv_sem_type_is_int(&sem->mod,i,32u)) { i32=i; break; }
    const uint32_t v2f = nv_sem_find_vector_type(&sem->mod, f32, 2u);
    const uint32_t v2i = nv_sem_find_vector_type(&sem->mod, i32, 2u);
    if (f32 == NVMTL_AIR_SEM_NO_INDEX || i1 == NVMTL_AIR_SEM_NO_INDEX || i32 == NVMTL_AIR_SEM_NO_INDEX || v2f == NVMTL_AIR_SEM_NO_INDEX || v2i == NVMTL_AIR_SEM_NO_INDEX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint32_t expected_2d[] = { NVMTL_AIR_SEM_NO_INDEX, NVMTL_AIR_SEM_NO_INDEX,
                                     v2f, i1, v2i, i1, f32, f32, i32 };
    const uint32_t expected_array[] = { NVMTL_AIR_SEM_NO_INDEX, NVMTL_AIR_SEM_NO_INDEX,
                                        f32, i32, i1, i32, i1, f32, f32, i32 };
    const uint32_t *expected = sample_array ? expected_array : expected_2d;
    uint32_t color_type = NVMTL_AIR_SEM_NO_INDEX;
    for (uint32_t ti = 0u; ti < sem->mod.type_count; ti++)
        if (nv_sem_type_is_vec(&sem->mod, ti, 4u, f32)) { color_type = ti; break; }
    /* Track G20-A: QuartzCore AIR sample_texture_2d/3d declarations in this
     * wrapper use 3-lane coordinate/offset vectors (<L x float>/<L x i32>)
     * rather than the legacy 2-lane fixture shape. Accept structurally exact
     * L-lane (L in 2..4) signatures under SCALABLE_CFG while leaving the
     * legacy exact-type table unchanged for every other decode. */
    int relaxed_sample = 0;
    uint32_t relaxed_coord = NVMTL_AIR_SEM_NO_INDEX;
    uint32_t relaxed_offset = NVMTL_AIR_SEM_NO_INDEX;
    if (sem->mod.scalable_cfg && sample && !sample_array) {
        if (ft->param_count != 9u || ft->ret_type >= sem->mod.type_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const uint32_t cand[9] = {
            ft->param_types[0], ft->param_types[1], ft->param_types[2],
            ft->param_types[3], ft->param_types[4], ft->param_types[5],
            ft->param_types[6], ft->param_types[7], ft->param_types[8]
        };
        if (cand[2] < sem->mod.type_count && cand[4] < sem->mod.type_count &&
            cand[0] < sem->mod.type_count && cand[1] < sem->mod.type_count &&
            sem->mod.types[cand[0]].kind == NVMTL_AIR_SEM_TYPE_POINTER &&
            sem->mod.types[cand[1]].kind == NVMTL_AIR_SEM_TYPE_POINTER &&
            sem->mod.types[cand[2]].kind == NVMTL_AIR_SEM_TYPE_VECTOR &&
            sem->mod.types[cand[2]].elem_type == f32 &&
            sem->mod.types[cand[2]].elem_count >= 2u &&
            sem->mod.types[cand[2]].elem_count <= NVMTL_AIR_SEM_MAX_VEC_LANES &&
            sem->mod.types[cand[4]].kind == NVMTL_AIR_SEM_TYPE_VECTOR &&
            sem->mod.types[cand[4]].elem_type == i32 &&
            sem->mod.types[cand[4]].elem_count == sem->mod.types[cand[2]].elem_count &&
            cand[3] == i1 && cand[5] == i1 && cand[6] == f32 &&
            cand[7] == f32 && cand[8] == i32) {
            relaxed_sample = 1;
            relaxed_coord = cand[2];
            relaxed_offset = cand[4];
        }
        if (!relaxed_sample)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    nvmtl_air_sem_value_t av[10];
    for (uint32_t i=0u;i<ft->param_count;i++) {
        if (rec->ops[4u+i] == 0u || rec->ops[4u+i] > base) return nv_sem_fail(s,NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,NV_BLOCK_FUNCTION,rec->code,bit_off);
        rc = guarded ? nv_sem_sample_operand(s, rec, bit_off, base, i, ft->param_types[i], &av[i]) :
                       nv_sem_resolve_operand(s, rec, base, rec->ops[4u+i], bit_off, &av[i]);
        if (rc) return rc;
        const uint32_t at = av[i].kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR ? av[i].type_id :
                            nv_sem_value_type_id(&sem->mod, fn, &av[i]);
        if (guarded && at != ft->param_types[i])
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (write && i == 0u) {
            uint32_t root = 0u;
            if (!nv_sem_pointer_root_arg(&sem->mod, fn, &av[i], 0u, &root))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NV_BLOCK_FUNCTION, rec->code, bit_off);
        }
        uint32_t want = NVMTL_AIR_SEM_NO_INDEX;
        if (relaxed_sample) {
            if (i == 2u) want = relaxed_coord;
            else if (i == 4u) want = relaxed_offset;
            else if (i == 3u || i == 5u) want = i1;
            else if (i == 6u || i == 7u) want = f32;
            else want = i32;
        } else if (sample) {
            want = expected[i];
        } else if (i == 1u) want = v2i;
        else if (i == 2u) want = color_type;
        else want = i32;
        if ((i == 0u || (sample && i == 1u)) ? (at >= sem->mod.type_count || sem->mod.types[at].kind != NVMTL_AIR_SEM_TYPE_POINTER) : at != want)
            return nv_sem_fail(s,NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,NV_BLOCK_FUNCTION,rec->code,bit_off);
    }
    if (sample) {
        const nvmtl_air_sem_type_t *rt = &sem->mod.types[ft->ret_type];
        if (rt->kind != NVMTL_AIR_SEM_TYPE_STRUCT || rt->field_count != 2u || rt->field_types[0] != color_type || rt->field_types[1] >= sem->mod.type_count || sem->mod.types[rt->field_types[1]].kind != NVMTL_AIR_SEM_TYPE_INTEGER || sem->mod.types[rt->field_types[1]].int_bits != 8u)
            return nv_sem_fail(s,NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,NV_BLOCK_FUNCTION,rec->code,bit_off);
    } else if (ft->ret_type >= sem->mod.type_count || sem->mod.types[ft->ret_type].kind != NVMTL_AIR_SEM_TYPE_VOID) return nv_sem_fail(s,NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,NV_BLOCK_FUNCTION,rec->code,bit_off);
    const uint32_t argc = ft->param_count;
    const uint32_t ext_slots = argc > 3u ? ((argc - 3u) + 3u) / 4u : 0u;
    if (fn->inst_count + 1u + ext_slots > nv_sem_inst_limit(sem))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, NV_BLOCK_FUNCTION, rec->code, bit_off);
    nvmtl_air_sem_inst_t in; memset(&in,0,sizeof in); in.kind=NVMTL_AIR_SEM_INST_CALL; in.value_id=NVMTL_AIR_SEM_NO_INDEX; in.elem_type_id=NVMTL_AIR_SEM_NO_INDEX; in.type_id=ft->ret_type; in.operand_count=argc > 3u ? 4u : 1u + argc; in.opcode=ext_slots; in.flags=(cc & NV_CALL_CCINFO_TAIL) ? NVMTL_AIR_SEM_INST_FLAG_TAIL : 0u; in.operands[0].kind=NVMTL_AIR_SEM_VALUE_FUNCTION; in.operands[0].index=callee_abs; in.operands[0].type_id=fnty;
    for (uint32_t i=0u;i<argc && i<3u;i++) in.operands[1u+i]=av[i];
    if (sample) rc = nv_sem_inst_append(s, &in);
    else rc = nv_sem_inst_append_raw(s, &in);
    if (rc) return nv_sem_fail(s,rc,NV_BLOCK_FUNCTION,rec->code,bit_off);
    for (uint32_t slot=0u; slot<ext_slots; slot++) {
        nvmtl_air_sem_inst_t ex; memset(&ex,0,sizeof ex); ex.kind=NVMTL_AIR_SEM_INST_CALL_ARG_EXT; ex.value_id=NVMTL_AIR_SEM_NO_INDEX;
        const uint32_t start=3u+slot*4u, remain=argc-start; ex.operand_count=remain>4u?4u:remain;
        for (uint32_t j=0u;j<ex.operand_count;j++) ex.operands[j]=av[start+j];
        rc=nv_sem_inst_append_raw(s,&ex); if(rc)return nv_sem_fail(s,rc,NV_BLOCK_FUNCTION,rec->code,bit_off);
    }
    /* The module's function bodies can precede the top-level string table. */
    if (sem->texture_call_bit_offsets[di] == 0u)
        sem->texture_call_bit_offsets[di] = bit_off;
    return NVMTL_AIR_DECODE_OK;
}

/* Item 412: bounded FLOAT_VECTOR direct CALL subset. Wire record 34 verified
 * from the measured module 158 target and independent clang 21 fixtures:
 * [paramattrs, cc_info, fnty, fnid_rel, arg_rel...]. The callee must be a
 * direct relative reference to a validated module FUNCTION declaration
 * (isproto=1, external linkage, C calling convention). fnty/declaration type
 * and every argument type must match exactly; cc_info must be the known 0x8000
 * base with optional tail bit and C convention; call-site and declaration
 * attribute lists must prove readnone/nounwind/willreturn with no unknown
 * attributes; unknown/indirect/out-of-range callees, definition callees,
 * wrong signatures, fastcc/musttail flags and unknown side effects fail
 * closed. Non-void calls consume one function-local value id; void calls
 * consume none. */
static int nv_sem_sample_color(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    const int static_init = (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT) != 0u;
    if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FRAGMENT_SAMPLE) && !static_init)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (fn->has_return || rec->payload_kind != NV_PAYLOAD_NONE || rec->count != 2u ||
        rec->ops[1] != 0u || (!static_init && fn->inst_count != 3u))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    nvmtl_air_sem_inst_t in;
    memset(&in, 0, sizeof in);
    int rc = nv_sem_resolve_operand(s, rec, sem->mod.value_count, rec->ops[0], bit_off,
                                    &in.operands[0]);
    if (rc) return rc;
    if (in.operands[0].kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION ||
        in.operands[0].index >= fn->inst_count || (!static_init && in.operands[0].index != 0u))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const nvmtl_air_sem_inst_t *call = nv_sem_fn_inst(&sem->mod, fn, in.operands[0].index);
    if (call->kind != NVMTL_AIR_SEM_INST_CALL || call->opcode != 2u ||
        call->type_id >= sem->mod.type_count ||
        sem->mod.types[call->type_id].kind != NVMTL_AIR_SEM_TYPE_STRUCT)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    in.kind = NVMTL_AIR_SEM_INST_SAMPLE_COLOR;
    in.type_id = sem->mod.types[call->type_id].field_types[0];
    in.elem_type_id = NVMTL_AIR_SEM_NO_INDEX;
    in.operand_count = 1u;
    rc = nv_sem_inst_append(s, &in);
    return rc ? nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off) : rc;
}

static int nv_sem_inst_call(nv_state_t *s, const nv_record_t *rec,
                            size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_function_t *fn = nv_sem_current_fn(sem);
    /* Track G20-A: scalable call routing is decided by the actual record
     * shape (no-FMF C-cc call whose fnty arity matches the texture-sample /
     * texture-write / sample-array forms), never by bare record count. This
     * keeps FMF count-9/13 normal calls on the direct-call path. */
    if (sem->mod.scalable_cfg) {
        const int fmf_bit = (rec->count >= 2u &&
                             (rec->ops[1] & NV_CALL_CCINFO_FMF) != 0u);
        int texture_shape = 0;
        if (rec->payload_kind == NV_PAYLOAD_NONE && rec->count >= 8u && !fmf_bit &&
            (rec->ops[1] == NV_CALL_CCINFO_BASE ||
             rec->ops[1] == (NV_CALL_CCINFO_BASE | NV_CALL_CCINFO_TAIL)) &&
            rec->ops[2] < sem->mod.type_count &&
            sem->mod.types[rec->ops[2]].kind == NVMTL_AIR_SEM_TYPE_FUNCTION) {
            const uint32_t pc = sem->mod.types[rec->ops[2]].param_count;
            const int array_ok = pc == 10u &&
                (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT) != 0u;
            if ((pc == 9u || pc == 5u || array_ok) &&
                rec->count == 4u + pc)
                texture_shape = 1;
        }
        if (texture_shape) {
            if (!(sem->flags & (NVMTL_AIR_SEMANTIC_FLAG_TEX_CALL |
                                NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT |
                                NVMTL_AIR_SEMANTIC_FLAG_FRAGMENT_SAMPLE)))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
            return nv_sem_texture_call(s, rec, bit_off);
        }
    } else {
        if (((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FRAGMENT_SAMPLE) && rec->count == 13u) ||
            ((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT) &&
             (rec->count == 13u || rec->count == 14u)))
            return nv_sem_texture_call(s, rec, bit_off);
        if ((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_TEX_CALL) &&
            (rec->count == 9u || rec->count == 13u))
            return nv_sem_texture_call(s, rec, bit_off);
        if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_TEX_CALL) &&
            (rec->count == 9u || rec->count == 13u))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    /* Preserve the baseline non-FLOAT_VECTOR CALL rejection (record 34 was
     * unconditionally UNSUPPORTED_SEMANTIC before Item 412) before shape
     * validation; the direct-call subset is FLOAT_VECTOR-only. */
    if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    /* Keep the baseline CALL rejection status for malformed/unknown call
     * record shapes (Item 316/318/386/388/391 pinned record 34 contract). */
    if (rec->payload_kind != NV_PAYLOAD_NONE || rec->count < 4u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (fn->has_return)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t raw_attrs = rec->ops[0];
    const uint64_t raw_cc = rec->ops[1];
    const uint64_t raw_fnty = rec->ops[2];
    if (raw_attrs > UINT32_MAX || raw_cc > UINT32_MAX || raw_fnty > UINT32_MAX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    /* Only the measured 0x8000 base with optional tail bit (0x1) and optional
     * fast-math flags bit (0x20000, inserting 1 FMF operand before fnty) with
     * C calling convention is accepted; fastcc/musttail/unknown flag bits fail
     * closed. */
    const uint32_t cc_no_fmf = (uint32_t)(raw_cc & ~(uint64_t)NV_CALL_CCINFO_FMF);
    const int has_fmf = (raw_cc & NV_CALL_CCINFO_FMF) != 0u;
    uint32_t cc_val = 0u;
    int cc_known = 0;
    if (cc_no_fmf == NV_CALL_CCINFO_BASE ||
        cc_no_fmf == (NV_CALL_CCINFO_BASE | NV_CALL_CCINFO_TAIL)) {
        cc_val = 0u;
        cc_known = 1;
    } else if (sem->mod.scalable_cfg &&
               (cc_no_fmf == (NV_CALL_CCINFO_BASE | 0x10u) ||
                cc_no_fmf == (NV_CALL_CCINFO_BASE | 0x10u | NV_CALL_CCINFO_TAIL))) {
        /* Track G20-A: internal fastcc direct calls. */
        cc_val = 8u;
        cc_known = 1;
    }
    if (!cc_known)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint32_t op_base = has_fmf ? 3u : 2u;
    if (rec->count < op_base + 2u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (has_fmf && !nv_sem_fmf_ok(&sem->mod, rec->ops[2]))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t raw_fnty_eff = rec->ops[op_base];
    if (raw_fnty_eff > UINT32_MAX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const int tail = (raw_cc & NV_CALL_CCINFO_TAIL) != 0u;
    const uint64_t base = (uint64_t)sem->mod.value_count;
    const uint64_t callee_rel = rec->ops[op_base + 1u];
    if (callee_rel == 0u || callee_rel > base)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint64_t callee_abs64 = base - callee_rel;
    if (callee_abs64 >= (uint64_t)sem->mod.value_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint32_t callee_abs = (uint32_t)callee_abs64;
    const nvmtl_air_sem_value_t *callee = nv_sem_value(sem, callee_abs);
    if (callee->kind != NVMTL_AIR_SEM_VALUE_FUNCTION)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const uint32_t di = nv_sem_find_decl_by_value(sem, callee_abs);
    const nv_func_decl_t *decl = di < sem->func_decl_count ? &sem->func_decls[di] : NULL;
    uint32_t def_fi = NVMTL_AIR_SEM_NO_INDEX;
    if (!decl) {
        if (sem->mod.scalable_cfg) {
            for (uint32_t fi = 0u; fi < sem->mod.func_count; fi++) {
                if (fi < NVMTL_AIR_SEM_MAX_FUNCTION_DEFS &&
                    sem->func_defs[fi].value_id == callee_abs) {
                    def_fi = fi;
                    break;
                }
            }
        }
        if (def_fi == NVMTL_AIR_SEM_NO_INDEX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    const int is_def = (decl == NULL);
    uint32_t decl_attr_list = 0u;
    uint32_t expected_cc = 0u;
    uint32_t ftype_id = 0u;
    if (!is_def) {
        if (decl->linkage != NVMTL_AIR_SEM_LINK_EXTERNAL)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (decl->type_id >= sem->mod.type_count ||
            (uint32_t)raw_fnty_eff != decl->type_id ||
            callee->type_id != decl->type_id)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        decl_attr_list = decl->attr_id;
        expected_cc = decl->calling_conv;
        ftype_id = decl->type_id;
    } else {
        if (def_fi >= sem->mod.func_count ||
            def_fi >= NVMTL_AIR_SEM_MAX_FUNCTION_DEFS)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        const nvmtl_air_sem_function_t *dfn = &sem->mod.functions[def_fi];
        if (dfn->type_id >= sem->mod.type_count ||
            (uint32_t)raw_fnty_eff != dfn->type_id ||
            callee->type_id != dfn->type_id)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        decl_attr_list = sem->func_defs[def_fi].attr_id;
        expected_cc = dfn->calling_conv;
        ftype_id = dfn->type_id;
    }
    if (expected_cc != cc_val)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const nvmtl_air_sem_type_t *ft = &sem->mod.types[ftype_id];
    if (ft->kind != NVMTL_AIR_SEM_TYPE_FUNCTION)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (!sem->mod.scalable_cfg &&
        ft->param_count > NVMTL_AIR_SEM_MAX_INST_OPERANDS - 1u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (ft->param_count > NVMTL_AIR_SEM_MAX_PARAMS)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (rec->count - (op_base + 2u) != ft->param_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const int fc_defined = !is_def && nv_sem_decl_is_fc_defined(sem, decl);
    if (fc_defined && ft->param_count != 1u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    nv_call_attr_summary_t cs, ds;
    memset(&cs, 0, sizeof cs);
    memset(&ds, 0, sizeof ds);
    int rc = nv_sem_call_attr_list_eval(s, (uint32_t)raw_attrs, &cs, bit_off,
                                        fc_defined);
    if (rc == NVMTL_AIR_DECODE_OK)
        rc = nv_sem_call_attr_list_eval(s, decl_attr_list, &ds, bit_off, fc_defined);
    int attr_proved = (rc == NVMTL_AIR_DECODE_OK &&
                       ds.readnone && ds.nounwind && ds.willreturn);
    if (!attr_proved) {
        /* Track G20-A: SCALABLE_CFG allows structurally validated attribute
         * lists for module-defined internal calls and AIR/LLVM intrinsic
         * declaration calls; malformed list/group references still fail, and
         * relaxed declaration callees are name-checked at finalize. */
        const int relaxable = sem->mod.scalable_cfg &&
            (is_def || (decl && decl->linkage == NVMTL_AIR_SEM_LINK_EXTERNAL));
        if (!relaxable || (rc != NVMTL_AIR_DECODE_OK &&
                           rc != NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC))
            return rc != NVMTL_AIR_DECODE_OK ? rc :
                   nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (!nv_sem_call_attr_list_struct_ok(sem, (uint32_t)raw_attrs) ||
            !nv_sem_call_attr_list_struct_ok(sem, decl_attr_list))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (!is_def && sem->relaxed_call_bit_offsets[di] == 0u)
            sem->relaxed_call_bit_offsets[di] = bit_off;
    }
    nvmtl_air_sem_value_t args[NVMTL_AIR_SEM_MAX_PARAMS];
    sem->static_fc_defined_call = (uint8_t)fc_defined;
    for (uint32_t i = 0u; i < ft->param_count; i++) {
        rc = nv_sem_resolve_operand(s, rec, base, rec->ops[op_base + 2u + i], bit_off,
                                    &args[i]);
        if (rc) return rc;
        const uint32_t at = nv_sem_value_type_id_ptr(&sem->mod, fn, &args[i]);
        const int fc_gep = fc_defined && nv_sem_is_static_init(sem, fn) &&
            base - rec->ops[op_base + 2u + i] >= fn->value_base &&
            nv_sem_fc_gep_global(&sem->mod, &args[i]) != NVMTL_AIR_SEM_NO_INDEX;
        if (at != ft->param_types[i] ||
            (!fc_gep && !nv_sem_operand_defined(&sem->mod, &args[i])))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    sem->static_fc_defined_call = 0u;
    if (ft->ret_type >= sem->mod.type_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    const nvmtl_air_sem_type_t *rt = &sem->mod.types[ft->ret_type];
    const int ret_void = (rt->kind == NVMTL_AIR_SEM_TYPE_VOID);
    if (!ret_void) {
        uint32_t w = 0u;
        const int scalar_int = nv_sem_type_int_bits(&sem->mod, ft->ret_type, &w);
        const int scalar_f32 = (rt->kind == NVMTL_AIR_SEM_TYPE_FLOAT &&
                                rt->float_bits == 32u);
        const int scalable_value = sem->mod.scalable_cfg &&
                                   nv_sem_type_kind_is_value(rt->kind);
        if (!scalar_int && !scalar_f32 && !scalable_value &&
            rt->kind != NVMTL_AIR_SEM_TYPE_VECTOR)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
    }
    nvmtl_air_sem_value_t all_ops[NVMTL_AIR_SEM_MAX_PARAMS + 1u];
    memset(all_ops, 0, sizeof all_ops);
    all_ops[0].kind = NVMTL_AIR_SEM_VALUE_FUNCTION;
    all_ops[0].type_id = ftype_id;
    all_ops[0].index = callee_abs;
    for (uint32_t i = 0u; i < ft->param_count; i++)
        all_ops[1u + i] = args[i];
    nvmtl_air_sem_inst_t inst;
    memset(&inst, 0, sizeof inst);
    inst.kind = NVMTL_AIR_SEM_INST_CALL;
    inst.type_id = ft->ret_type;
    inst.flags = tail ? NVMTL_AIR_SEM_INST_FLAG_TAIL : 0u;
    inst.elem_type_id = NVMTL_AIR_SEM_NO_INDEX;
    const int op_rc = nv_sem_inst_set_operands(sem, &inst, all_ops,
                                               1u + ft->param_count);
    if (op_rc)
        return nv_sem_fail(s, op_rc == -2 ? NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT
                                          : op_rc == -3 ? NVMTL_AIR_DECODE_ERR_NOMEM
                                                        : NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    if (ret_void) {
        inst.value_id = NVMTL_AIR_SEM_NO_INDEX;
        rc = nv_sem_inst_append_raw(s, &inst);
    } else {
        rc = nv_sem_inst_append(s, &inst);
    }    if (rc) return nv_sem_fail(s, rc, NV_BLOCK_FUNCTION, rec->code, bit_off);
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sem_function_record(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (!sem->in_function || sem->current_func >= sem->mod.func_count ||
        sem->current_func >= NVMTL_AIR_SEM_MAX_FUNCTION_DEFS)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    nvmtl_air_sem_function_t *fn = &sem->mod.functions[sem->current_func];
    if (rec->payload_kind == NV_PAYLOAD_BLOB)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_FUNCTION, rec->code, bit_off);
    /* Item 376 (ported from Item 373): operand bundle use records are actual
     * use of the block 21 declaration table and are not implemented; reject
     * rather than skip. */
    if (rec->code == NV_FUNC_CODE_OPERAND_BUNDLE)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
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
        if (rec->ops[0] > nv_sem_block_limit(sem))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        fn->block_count = (uint32_t)rec->ops[0];
        sem->cfg_block_count = fn->block_count;
        sem->cfg_block_index = 0u;
        sem->cfg_terminators = 0u;
        return NVMTL_AIR_DECODE_OK;
    case NV_FUNC_CODE_INST_BINOP:
    case NV_FUNC_CODE_INST_STORE:
        if (rec->code == NV_FUNC_CODE_INST_BINOP && rec->count >= 1u &&
            (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI)) {
            nvmtl_air_sem_value_t lhs;
            int rc = nv_sem_resolve_operand(s, rec, sem->mod.value_count,
                                            rec->ops[0], bit_off, &lhs);
            if (rc) return rc;
            if (nv_sem_type_is_fp_value(&sem->mod, nv_sem_value_type_id(&sem->mod, fn, &lhs)))
                return nv_sem_inst_fbinop(s, rec, bit_off);
        }
        if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS) &&
            !(rec->code == NV_FUNC_CODE_INST_STORE &&
              (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR)) &&
            !(rec->code == NV_FUNC_CODE_INST_BINOP &&
              (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR) &&
              rec->count == 3u &&
              nv_sem_bitwise_kind(sem, rec->ops[2]) != NVMTL_AIR_SEM_INST_UNKNOWN) &&
            !(rec->code == NV_FUNC_CODE_INST_BINOP &&
              (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR) &&
              rec->count >= 3u && nv_sem_is_static_init(sem, fn) &&
              (rec->ops[2] == NV_BINOP_ADD || rec->ops[2] == NV_BINOP_SUB ||
               rec->ops[2] == NV_BINOP_MUL)) &&
            !(rec->code == NV_FUNC_CODE_INST_BINOP &&
              (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_SCALABLE_CFG) != 0u &&
              (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT) != 0u &&
              rec->count >= 3u))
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
                            NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO)) &&
            !(rec->code == NV_FUNC_CODE_INST_LOAD &&
              (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR)) &&
            !(rec->code == NV_FUNC_CODE_INST_GEP &&
              (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI)) &&
            !(rec->code == NV_FUNC_CODE_INST_CAST &&
              (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR) &&
              (rec->count != 3u ||
               rec->ops[2] == NVMTL_AIR_SEM_CAST_TRUNC)) &&
            !(rec->code == NV_FUNC_CODE_INST_CAST &&
              (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_SCALABLE_CFG)))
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
    case NV_FUNC_CODE_INST_ALLOCA:
        return nv_sem_inst_alloca(s, rec, bit_off);
    case NV_FUNC_CODE_INST_UNOP:
        return nv_sem_inst_unop(s, rec, bit_off);
    case NV_FUNC_CODE_INST_EXTRACTELT:
        if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        return nv_sem_inst_extractelt(s, rec, bit_off);
    case NV_FUNC_CODE_INST_INSERTELT:
        if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        return nv_sem_inst_insertelt(s, rec, bit_off);
    case NV_FUNC_CODE_INST_SHUFFLEVECTOR:
        if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR) ||
            !(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        return nv_sem_inst_shuffle(s, rec, bit_off);
    case NV_FUNC_CODE_INST_CMP2:
        return nv_sem_inst_cmp2(s, rec, bit_off);
    case NV_FUNC_CODE_INST_SELECT:
    case NV_FUNC_CODE_INST_VSELECT:
        return nv_sem_inst_select(s, rec, bit_off);
    case NV_FUNC_CODE_INST_PHI:
        return nv_sem_inst_phi(s, rec, bit_off);
    case NV_FUNC_CODE_INST_BR:
        return nv_sem_inst_br(s, rec, bit_off);
    case NV_FUNC_CODE_INST_SWITCH:
        return nv_sem_inst_switch(s, rec, bit_off);
    case NV_FUNC_CODE_INST_CALL:
        return nv_sem_inst_call(s, rec, bit_off);
    case NV_FUNC_CODE_INST_EXTRACTVAL:
        if (sem->mod.scalable_cfg) {
            if (rec->payload_kind == NV_PAYLOAD_NONE && rec->count == 2u &&
                rec->ops[1] == 0u && rec->ops[0] >= 1u &&
                rec->ops[0] <= (uint64_t)sem->mod.value_count) {
                const uint32_t abs_id =
                    (uint32_t)(sem->mod.value_count - rec->ops[0]);
                const nvmtl_air_sem_value_t *v = nv_sem_value(sem, abs_id);
                if (v->kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION &&
                    v->index < fn->inst_count) {
                    const nvmtl_air_sem_inst_t *ci =
                        nv_sem_fn_inst(&sem->mod, fn, v->index);
                    if (ci && ci->kind == NVMTL_AIR_SEM_INST_CALL &&
                        ci->opcode == 2u)
                        return nv_sem_sample_color(s, rec, bit_off);
                }
            }
            return nv_sem_inst_extractval(s, rec, bit_off);
        }
        return nv_sem_sample_color(s, rec, bit_off);
    case NV_FUNC_CODE_INST_RET: {
        if (fn->block_count == 0u || fn->has_return)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (sem->cfg_block_index >= fn->block_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        /* Minimal subset: only the final declared block may hold the single
         * RET. Early/multi-exit returns stay unsupported. */
        if (fn->block_count > 1u &&
            sem->cfg_block_index != fn->block_count - 1u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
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
            sem->cfg_terminators++;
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
        const nvmtl_air_sem_value_t *v = nv_sem_value(sem, val_id);
        if (v->kind == NVMTL_AIR_SEM_VALUE_NONE || v->type_id != rt)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, rec->code, bit_off);
        if (v->kind == NVMTL_AIR_SEM_VALUE_CONSTANT) {
            if (v->index >= sem->mod.const_count)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
            if (!(*nv_sem_const_at(&sem->mod, v->index)).executable)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_FUNCTION, rec->code, bit_off);
            fn->return_const_index = v->index;
            fn->return_bits = (*nv_sem_const_at(&sem->mod, v->index)).bits;
            fn->return_signed = (*nv_sem_const_at(&sem->mod, v->index)).signed_value;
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
        sem->cfg_terminators++;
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
#define NV_SEM_LEGACY_BUFFER_MAX_METADATA 64u

static int nv_sem_add_md(nv_state_t *s, const nvmtl_air_sem_md_t *md)
{
    nv_sem_state_t *sem = s->sem;
    if (sem->mod.md_count >= NVMTL_AIR_SEM_MAX_METADATA)
        return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    if (!sem->md_shared_table) {
        /* Preserve the pinned legacy caps for bitcode without METADATA_STRINGS:
         * 32 metadata entries by default, 64 under the Item 319 buffer subset. */
        if (!(sem->flags & NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS) &&
            sem->mod.md_count >= NV_SEM_LEGACY_MAX_METADATA)
            return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
        if ((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS) &&
            sem->mod.md_count >= NV_SEM_LEGACY_BUFFER_MAX_METADATA)
            return NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT;
    }
    sem->mod.metadata[sem->mod.md_count++] = *md;
    return NVMTL_AIR_DECODE_OK;
}

static uint32_t nv_sem_md_entry_record_code(const nv_sem_state_t *sem,
                                            uint32_t md_index)
{
    if (!sem || md_index >= NVMTL_AIR_SEM_MAX_METADATA) return NV_MD_CODE_NODE;
    const uint8_t mask = (uint8_t)(1u << (md_index & 7u));
    return (sem->md_record5_entry[md_index >> 3u] & mask)
               ? NV_MD_CODE_DISTINCT_NODE : NV_MD_CODE_NODE;
}

/* LLVM METADATA_KIND_BLOCK (id 22, Item 360): module-level metadata kind
 * name table. Every record is METADATA_KIND (code 6) with operands
 * [kind id, printable-ASCII name bytes...]; names and ids are validated and
 * stored for later metadata references. The table references no IR values or
 * types and never changes canonical text. */
static int nv_sem_metadata_kind_record(nv_state_t *s, const nv_record_t *rec,
                                       size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (rec->code != NV_MK_CODE_KIND)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           NV_BLOCK_METADATA_KIND, rec->code, bit_off);
    if (rec->payload_kind == NV_PAYLOAD_BLOB || rec->count < 2u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA_KIND, rec->code, bit_off);
    const uint32_t name_len = rec->count - 1u;
    if (name_len >= NVMTL_AIR_SEM_MAX_MD_KIND_NAME)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_METADATA_KIND, rec->code, bit_off);
    if (sem->metadata_kind_count >= NVMTL_AIR_SEM_MAX_MD_KINDS)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_METADATA_KIND, rec->code, bit_off);
    if (rec->ops[0] > UINT32_MAX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_METADATA_KIND, rec->code, bit_off);
    const uint32_t kind = (uint32_t)rec->ops[0];
    if (kind >= NVMTL_AIR_SEM_MAX_MD_KINDS)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_METADATA_KIND, rec->code, bit_off);
    if (sem->metadata_kind_id_seen[kind])
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA_KIND, rec->code, bit_off);
    if (kind != sem->metadata_kind_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA_KIND, rec->code, bit_off);
    char name[NVMTL_AIR_SEM_MAX_MD_KIND_NAME];
    for (uint32_t i = 0; i < name_len; i++) {
        const uint64_t c = rec->ops[1u + i];
        if (c < 0x21u || c > 0x7eu)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_METADATA_KIND, rec->code, bit_off);
        name[i] = (char)c;
    }
    name[name_len] = 0;
    for (uint32_t i = 0; i < sem->metadata_kind_count; i++) {
        if (strcmp(sem->mod.metadata_kind_names[i], name) == 0)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_METADATA_KIND, rec->code, bit_off);
    }
    memcpy(sem->mod.metadata_kind_names[kind], name, name_len + 1u);
    sem->metadata_kind_id_seen[kind] = 1u;
    sem->metadata_kind_count++;
    sem->mod.metadata_kind_count = sem->metadata_kind_count;
    return NVMTL_AIR_DECODE_OK;
}

/* Strict VBR6 bit-reader over a bounded metadata strings blob header. */
static int nv_sem_md_vbr6(const uint8_t *blob, size_t bit_limit,
                          size_t *bit_pos, uint64_t *out)
{
    uint64_t v = 0;
    unsigned shift = 0;
    unsigned chunks = 0;
    for (;;) {
        if (*bit_pos > bit_limit || bit_limit - *bit_pos < 6u)
            return NVMTL_AIR_DECODE_ERR_MALFORMED;
        uint64_t c = 0;
        for (unsigned k = 0; k < 6u; k++) {
            const size_t b = *bit_pos + k;
            const uint8_t byte = blob[b >> 3];
            if ((byte >> (b & 7u)) & 1u) c |= (uint64_t)1u << k;
        }
        *bit_pos += 6u;
        if (++chunks > 13u) return NVMTL_AIR_DECODE_ERR_MALFORMED;
        const uint64_t payload = c & 31u;
        if (shift >= 64u) {
            if (payload != 0u) return NVMTL_AIR_DECODE_ERR_MALFORMED;
        } else {
            if (shift != 0u) {
                const unsigned room = 64u - shift;
                if ((payload >> room) != 0u)
                    return NVMTL_AIR_DECODE_ERR_MALFORMED;
            }
            v |= payload << shift;
        }
        shift += 5u;
        if (!((c >> 5) & 1u)) break;
    }
    *out = v;
    return NVMTL_AIR_DECODE_OK;
}

/* Item 363: strict METADATA_STRINGS (block 15 record 35). Measured encoding:
 * operands [count, data_offset], plus a blob whose first data_offset bytes are
 * a VBR6 stream of count string lengths padded with zero bits to a 4-byte
 * aligned offset, followed by count concatenated printable-ASCII strings.
 * Validated fully before committing any metadata entry (fail-closed, no partial
 * table mutation). Strings are appended in stream order to the shared metadata
 * table so 1-based metadata IDs match subsequent node/value/name records. */
static int nv_sem_metadata_strings_record(nv_state_t *s, const nv_record_t *rec,
                                          size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (rec->payload_kind != NV_PAYLOAD_BLOB || !rec->blob) {
        /* Keep the pinned legacy fixture (inline/no-payload record 35) rejected
         * as an unsupported encoding rather than accepting non-measured forms. */
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    }
    if (sem->md_block_nonstring_seen)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    if (rec->count != 2u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    if (rec->blob_size == 0u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    if (rec->blob_size > NVMTL_AIR_SEM_MAX_MD_STRINGS_BLOB)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    if (rec->ops[0] > UINT32_MAX || rec->ops[1] > UINT32_MAX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    const uint64_t count64 = rec->ops[0];
    const uint64_t off64 = rec->ops[1];
    if (count64 == 0u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    if (count64 > NVMTL_AIR_SEM_MAX_MD_STRINGS)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    if (off64 == 0u || off64 > rec->blob_size || (off64 & 3u) != 0u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    const uint32_t count = (uint32_t)count64;
    const size_t off = (size_t)off64;
    uint64_t lens[NVMTL_AIR_SEM_MAX_MD_STRINGS];
    size_t bitpos = 0u;
    uint64_t sum = 0u;
    for (uint32_t i = 0u; i < count; i++) {
        int rc = nv_sem_md_vbr6(rec->blob, off * 8u, &bitpos, &lens[i]);
        if (rc != NVMTL_AIR_DECODE_OK)
            return nv_sem_fail(s, rc, NV_BLOCK_METADATA, rec->code, bit_off);
        if (lens[i] > NVMTL_AIR_SEM_MAX_MD_STRING_LEN - 1u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        sum += lens[i];
        if (sum > rec->blob_size - off)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_METADATA, rec->code, bit_off);
    }
    const size_t hdr_bytes = (bitpos + 7u) / 8u;
    if (((hdr_bytes + 3u) & ~(size_t)3u) != off)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    for (size_t q = bitpos; q < off * 8u; q++) {
        if ((rec->blob[q >> 3] >> (q & 7u)) & 1u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_METADATA, rec->code, bit_off);
    }
    if (sum != (uint64_t)(rec->blob_size - off))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    size_t pos = off;
    uint64_t total_bytes = 0u;
    for (uint32_t i = 0u; i < count; i++) {
        const size_t len = (size_t)lens[i];
        const uint8_t *str = rec->blob + pos;
        for (size_t k = 0u; k < len; k++) {
            const uint8_t c = str[k];
            if (c < 0x20u || c > 0x7eu)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                   NV_BLOCK_METADATA, rec->code, bit_off);
        }
        if (len != 0u) {
            char tmp[NVMTL_AIR_SEM_MAX_MD_STRING_LEN];
            memcpy(tmp, str, len);
            tmp[len] = 0;
            if (strstr(tmp, "air.simdgroup_matrix_8x8") != NULL)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_METADATA, rec->code, bit_off);
        }
        total_bytes += len;
        if (total_bytes > NVMTL_AIR_SEM_MAX_MD_STRING_BYTES)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        pos += len;
    }
    if (sem->mod.md_count >
            NVMTL_AIR_SEM_MAX_METADATA - count ||
        sem->mod.md_string_count >
            NVMTL_AIR_SEM_MAX_MD_STRINGS - count ||
        sem->mod.md_string_bytes >
            NVMTL_AIR_SEM_MAX_MD_STRING_BYTES - total_bytes)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    sem->md_shared_table = 1;
    sem->md_block_string_seen = 1;
    pos = off;
    for (uint32_t i = 0u; i < count; i++) {
        const size_t len = (size_t)lens[i];
        nvmtl_air_sem_md_t md;
        memset(&md, 0, sizeof md);
        md.kind = NVMTL_AIR_SEM_MD_STRING;
        memcpy(md.string, rec->blob + pos, len);
        md.string[len] = 0;
        const int rc = nv_sem_add_md(s, &md);
        if (rc != NVMTL_AIR_DECODE_OK)
            return nv_sem_fail(s, rc, NV_BLOCK_METADATA, rec->code, bit_off);
        sem->mod.md_string_count++;
        sem->mod.md_string_bytes += (uint32_t)len;
        pos += len;
    }
    return NVMTL_AIR_DECODE_OK;
}

/* Item 365: bounded module-level METADATA_INDEX_OFFSET (block 15 record 38).
 * Measured encoding over the fixed 187-sample corpus: exactly one non-blob
 * two-operand record after METADATA_STRINGS and before any metadata entry:
 * operands [span_bits, 0]. span_bits is a positive bit count from the first
 * metadata entry record's start bit to the METADATA_INDEX record's start bit;
 * the second operand is always 0. Offsets are bit offsets, not bytes, and the
 * pair adds no metadata table entries or IR value/type ids. A non-positive
 * span is a non-measured legacy shape and stays unsupported (keeping the
 * pinned Item 363 fail-closed fixture); all other malformed/duplicate/
 * out-of-order forms fail closed. */
static int nv_sem_metadata_index_offset_record(nv_state_t *s,
                                               const nv_record_t *rec,
                                               size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (rec->payload_kind != NV_PAYLOAD_NONE || rec->count != 2u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    if (rec->ops[0] == 0u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    if (rec->ops[1] != 0u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    if (!sem->md_block_string_seen || sem->md_block_nonstring_seen ||
        sem->md_index_offset_seen || sem->md_index_table_seen ||
        sem->md_meta_entry_seen)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    if (rec->ops[0] > NVMTL_AIR_SEM_MAX_MD_INDEX_SPAN_BITS)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    sem->md_index_span_bits = rec->ops[0];
    sem->md_index_offset_seen = 1;
    sem->md_index_table_seen = 0;
    sem->md_index_active = 1;
    sem->md_index_entry_count = 0u;
    return NVMTL_AIR_DECODE_OK;
}

/* Item 365: bounded METADATA_INDEX (block 15 record 39). Only the measured
 * ARRAY form is supported (a non-array legacy fixture stays UNSUPPORTED). The
 * array has exactly one element per consecutive code 2/3/5 metadata entry
 * record between records 38 and 39; element 0 is the differential origin (0)
 * and each next element is the positive bit delta from the previous entry
 * record's start bit. Prefix accumulation starts at the recorded absolute bit
 * offset of the first entry and must close exactly on every entry record
 * boundary (never a record middle or another block), with overflow rejected.
 * The span operand from record 38 must equal first entry to record 39 start.
 * Fully validated before committing any index counters or metadata state. */
static int nv_sem_metadata_index_record(nv_state_t *s, const nv_record_t *rec,
                                        size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (rec->payload_kind != NV_PAYLOAD_ARRAY)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    if (rec->payload_len != rec->count || rec->count == 0u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    if (!sem->md_index_offset_seen || !sem->md_index_active ||
        sem->md_index_table_seen)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    if (rec->count > NVMTL_AIR_SEM_MAX_MD_INDEX_ENTRIES)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    if (sem->md_index_entry_count == 0u ||
        rec->count != sem->md_index_entry_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    if (rec->ops[0] != 0u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    const size_t first_bit = sem->md_index_entry_bits[0];
    if (bit_off < first_bit)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    if ((uint64_t)(bit_off - first_bit) != sem->md_index_span_bits)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    uint64_t acc = (uint64_t)first_bit;
    for (uint32_t i = 1u; i < rec->count; i++) {
        const uint64_t delta = rec->ops[i];
        if (delta == 0u || delta > UINT64_MAX - acc)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        acc += delta;
        if (acc != (uint64_t)sem->md_index_entry_bits[i])
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, rec->code, bit_off);
    }
    sem->md_index_active = 0;
    sem->md_index_table_seen = 1;
    sem->mod.md_index_pair_count++;
    sem->mod.md_index_entry_count += rec->count;
    return NVMTL_AIR_DECODE_OK;
}

/* Item 363: strict METADATA_ATTACHMENT (block 16 record 11). Operands are
 * [opaque value id, metadata kind id, 1-based metadata ID, ...]. The value id
 * is bounded opaque AIR data (never mapped to IR types/values); kind ids must
 * exist in the block 22 kind table; metadata IDs are bounds-checked and closed
 * at finalize so forward references and cross-kind sharing resolve strictly. */
static int nv_sem_metadata_attachment_record(nv_state_t *s,
                                             const nv_record_t *rec,
                                             size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (rec->code != NV_MD_CODE_ATTACHMENT)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           NV_BLOCK_METADATA_ATTACHMENT, rec->code, bit_off);
    if (rec->payload_kind != NV_PAYLOAD_NONE || rec->count < 3u ||
        (rec->count & 1u) == 0u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA_ATTACHMENT, rec->code, bit_off);
    if (rec->count > NVMTL_AIR_SEM_MAX_MD_ATTACH_OPERANDS)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_METADATA_ATTACHMENT, rec->code, bit_off);
    if (rec->ops[0] > UINT32_MAX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_METADATA_ATTACHMENT, rec->code, bit_off);
    const uint32_t value_id = (uint32_t)rec->ops[0];
    if (value_id > NVMTL_AIR_SEM_MAX_MD_ATTACH_VALUE)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_METADATA_ATTACHMENT, rec->code, bit_off);
    const uint32_t pairs = (rec->count - 1u) / 2u;
    if (sem->mod.md_attachment_count >
        NVMTL_AIR_SEM_MAX_MD_ATTACHMENTS - pairs)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_METADATA_ATTACHMENT, rec->code, bit_off);
    for (uint32_t i = 0u; i < pairs; i++) {
        const uint64_t k64 = rec->ops[1u + 2u * i];
        const uint64_t m64 = rec->ops[2u + 2u * i];
        if (k64 > UINT32_MAX || m64 > UINT32_MAX)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA_ATTACHMENT, rec->code, bit_off);
        if ((uint32_t)k64 >= sem->mod.metadata_kind_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA_ATTACHMENT, rec->code, bit_off);
        if (m64 == 0u || m64 > NVMTL_AIR_SEM_MAX_METADATA)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA_ATTACHMENT, rec->code, bit_off);
    }
    for (uint32_t i = 0u; i < pairs; i++) {
        nvmtl_air_sem_md_attachment_t at;
        at.value_id = value_id;
        at.kind_id = (uint32_t)rec->ops[1u + 2u * i];
        at.metadata_id = (uint32_t)rec->ops[2u + 2u * i];
        at.metadata_index = at.metadata_id - 1u;
        sem->mod.md_attachments[sem->mod.md_attachment_count++] = at;
    }
    sem->md_attachment_records_seen++;
    return NVMTL_AIR_DECODE_OK;
}

/* Item 376 (ported from Item 370 via Item 373): exact measured AIR named-metadata
 * names (block 15 record 4). Stage names keep the legacy AIR entry binding
 * semantics; the other eight names are measured llvm/air named metadata lists
 * and are stored/validated structurally (names, immediate record 10 pairing,
 * bounded refs, node type) without inventing new semantics or skipping unknown
 * record kinds. Item 371/374 GLOBALVAR pointer checks and the Item 374 large
 * node/index closure rules are untouched. */
static uint32_t nv_sem_md_named_stage(const char *name)
{
    if (strcmp(name, "air.kernel") == 0) return NVMTL_AIR_SEM_STAGE_KERNEL;
    if (strcmp(name, "air.vertex") == 0) return NVMTL_AIR_SEM_STAGE_VERTEX;
    if (strcmp(name, "air.fragment") == 0) return NVMTL_AIR_SEM_STAGE_FRAGMENT;
    return NVMTL_AIR_SEM_STAGE_NONE;
}

static int nv_sem_md_named_name_known(const char *name)
{
    if (nv_sem_md_named_stage(name) != NVMTL_AIR_SEM_STAGE_NONE) return 1;
    return strcmp(name, "llvm.module.flags") == 0 ||
           strcmp(name, "llvm.ident") == 0 ||
           strcmp(name, "air.version") == 0 ||
           strcmp(name, "air.language_version") == 0 ||
           strcmp(name, "air.compile_options") == 0 ||
           strcmp(name, "air.sampler_states") == 0 ||
           strcmp(name, "air.function_constants") == 0 ||
           strcmp(name, "air.visible_function_references") == 0 ||
           strcmp(name, "air.source_file_name") == 0;
}

/* A wide legacy TBAA struct type is [name, field type, i64 byte offset, ...].
 * Keep the ordinary node cap and use the existing record and tail pool
 * budgets for this shape. All operands must already be in the shared table. */
static int nv_sem_md_is_tbaa_struct(const nvmtl_air_sem_module_t *mod,
                                    const nv_record_t *rec)
{
    if (!(rec->count & 1u) || rec->ops[0] == 0u ||
        rec->ops[0] > mod->md_count ||
        mod->metadata[rec->ops[0] - 1u].kind != NVMTL_AIR_SEM_MD_STRING)
        return 0;
    int64_t previous = -1;
    for (uint32_t i = 1u; i < rec->count; i += 2u) {
        const uint64_t field = rec->ops[i];
        const uint64_t offset = rec->ops[i + 1u];
        if (field == 0u || field > mod->md_count ||
            offset == 0u || offset > mod->md_count ||
            mod->metadata[field - 1u].kind != NVMTL_AIR_SEM_MD_NODE)
            return 0;
        const nvmtl_air_sem_md_t *m = &mod->metadata[offset - 1u];
        if (m->kind != NVMTL_AIR_SEM_MD_VALUE ||
            !nv_sem_type_is_int(mod, m->value_type_id, 64u) ||
            m->value_id >= mod->value_count) return 0;
        const nvmtl_air_sem_value_t *v = nv_sem_mod_value(mod, m->value_id);
        if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
            v->type_id != m->value_type_id || v->index >= mod->const_count) return 0;
        const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, v->index);
        if (!c->executable || c->type_id != v->type_id ||
            (c->kind != NVMTL_AIR_SEM_CONST_INTEGER &&
             c->kind != NVMTL_AIR_SEM_CONST_NULL) ||
            c->signed_value <= previous) return 0;
        previous = c->signed_value;
    }
    return 1;
}

static int nv_sem_metadata_record(nv_state_t *s, const nv_record_t *rec, size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (sem->pending_named && rec->code != NV_MD_CODE_NAMED_NODE)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    if (sem->in_function) {
        /* Item 448: strict function-local metadata subset (real Apple AIR
         * block 15 nested inside FUNCTION block 12). Only METADATA_STRINGS
         * (first, once), METADATA_VALUE, METADATA_NODE and
         * METADATA_DISTINCT_NODE are admitted; named metadata, the legacy
         * old-string record, record 38/39 index tables and every unknown
         * record kind fail closed instead of being skipped. */
        const int allowed = rec->code == NV_MD_CODE_STRINGS ||
                            rec->code == NV_MD_CODE_VALUE ||
                            rec->code == NV_MD_CODE_NODE ||
                            rec->code == NV_MD_CODE_DISTINCT_NODE;
        if (!allowed) {
            if (rec->code >= 1u && rec->code <= 49u)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_METADATA, rec->code, bit_off);
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        }
        if (rec->code == NV_MD_CODE_STRINGS) {
            if (sem->md_block_string_seen || sem->md_block_nonstring_seen)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                   NV_BLOCK_METADATA, rec->code, bit_off);
        } else if (!sem->md_block_string_seen) {
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        }
    }
    if (rec->code == NV_MD_CODE_STRINGS)
        return nv_sem_metadata_strings_record(s, rec, bit_off);
    if (rec->code == NV_MD_CODE_INDEX_OFFSET) {
        const int irc = nv_sem_metadata_index_offset_record(s, rec, bit_off);
        if (irc == NVMTL_AIR_DECODE_OK) sem->md_block_nonstring_seen = 1;
        return irc;
    }
    if (rec->code == NV_MD_CODE_INDEX) {
        const int irc = nv_sem_metadata_index_record(s, rec, bit_off);
        if (irc == NVMTL_AIR_DECODE_OK) sem->md_block_nonstring_seen = 1;
        return irc;
    }
    /* Item 365: in indexed form only consecutive metadata entry records may
     * sit between records 38 and 39; names/old strings are out of order and
     * entries after record 39 are not covered by the index. */
    const int is_md_entry = rec->code == NV_MD_CODE_VALUE ||
                            rec->code == NV_MD_CODE_NODE ||
                            rec->code == NV_MD_CODE_DISTINCT_NODE;
    if (sem->md_index_active &&
        (rec->code == NV_MD_CODE_STRING_OLD || rec->code == NV_MD_CODE_NAME ||
         rec->code == NV_MD_CODE_NAMED_NODE))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    if (sem->md_index_table_seen && is_md_entry)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_METADATA, rec->code, bit_off);
    if (is_md_entry) {
        sem->md_meta_entry_seen = 1;
        if (sem->md_index_active) {
            if (sem->md_index_entry_count >= NVMTL_AIR_SEM_MAX_MD_INDEX_ENTRIES)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                                   NV_BLOCK_METADATA, rec->code, bit_off);
            sem->md_index_entry_bits[sem->md_index_entry_count++] = bit_off;
        }
    }
    sem->md_block_nonstring_seen = 1;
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
        if (sem->mod.md_string_count >= NVMTL_AIR_SEM_MAX_MD_STRINGS ||
            sem->mod.md_string_bytes + rec->count >
                NVMTL_AIR_SEM_MAX_MD_STRING_BYTES)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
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
        sem->mod.md_string_count++;
        sem->mod.md_string_bytes += rec->count;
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
        const nvmtl_air_sem_value_t *v = nv_sem_mod_value(&sem->mod, vid);
        if (v->kind == NVMTL_AIR_SEM_VALUE_NONE)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        if (v->kind == NVMTL_AIR_SEM_VALUE_FUNCTION) {
            const uint32_t tk = sem->mod.types[tyid].kind;
            if (tk != NVMTL_AIR_SEM_TYPE_FUNCTION && tk != NVMTL_AIR_SEM_TYPE_POINTER)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_METADATA, rec->code, bit_off);
        } else if (v->kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR) {
            /* Item 374 (ported from Item 371): a metadata reference to a
             * module GLOBALVAR must be the typed pointer to that declaration's
             * exact declared storage object type in the declaration's address
             * space, bound to the same module value id. No arbitrary pointer
             * compatibility, implicit conversion or opaque-pointee fallback is
             * admitted; the exact initializer type stays enforced by the
             * existing finalize check. Shared value numbering (624 budget),
             * record 38/39 index closure and the original name gate are
             * unchanged. */
            if (v->index >= sem->mod.global_count)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_METADATA, rec->code, bit_off);
            const nvmtl_air_sem_global_t *g = &sem->mod.globals[v->index];
            const nvmtl_air_sem_type_t *gt = &sem->mod.types[tyid];
            if (g->value_id != vid || g->type_id >= sem->mod.type_count ||
                gt->kind != NVMTL_AIR_SEM_TYPE_POINTER ||
                gt->pointee_type != g->type_id ||
                gt->addrspace != g->addrspace)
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
    case NV_MD_CODE_NODE: {
        /* Indexed runs have their own larger record budget. Non-indexed
         * nodes keep the inline cap except for typed function-local TBAA
         * structs. Both wide forms share the same bounded tail pool. */
        const uint32_t max_operands = sem->md_index_active
                                          ? NVMTL_AIR_SEM_MAX_MD_NODE_OPERANDS_LARGE
                                          : (sem->in_function && sem->mod.scalable_cfg
                                                 ? NVMTL_AIR_SEM_MAX_MD_NODE_OPERANDS_LARGE
                                                 : NVMTL_AIR_SEM_MAX_MD_OPERANDS);
        if (rec->payload_kind == NV_PAYLOAD_BLOB)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        if (sem->mod.md_node_count >= NVMTL_AIR_SEM_MAX_MD_NODES ||
            (rec->count > max_operands &&
             !(sem->in_function && nv_sem_md_is_tbaa_struct(&sem->mod, rec))))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        for (uint32_t i = 0; i < rec->count; i++) {
            if (rec->ops[i] > (uint64_t)INT32_MAX + 1u)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_METADATA, rec->code, bit_off);
            /* Item 448: function-local record 3 nodes are sequential: each
             * non-null operand is a 1-based ID of an already-published shared
             * metadata entry (no forward/self references). */
            if (sem->in_function && rec->ops[i] > (uint64_t)sem->mod.md_count)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_METADATA, rec->code, bit_off);
        }
        const uint32_t inline_count =
            rec->count < NVMTL_AIR_SEM_MAX_MD_OPERANDS
                ? rec->count
                : NVMTL_AIR_SEM_MAX_MD_OPERANDS;
        const uint32_t tail = rec->count - inline_count;
        uint32_t pool_off = NVMTL_AIR_SEM_NO_INDEX;
        int32_t *md_pool = NULL;
        uint32_t *md_pool_count = NULL;
        if (tail > 0u) {
            uint32_t pool_cap = 0u;
            md_pool = nv_sem_md_pool_mut(sem, &pool_cap);
            md_pool_count = nv_sem_md_pool_count_mut(sem);
            if (!md_pool || !md_pool_count)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_NOMEM,
                                   NV_BLOCK_METADATA, rec->code, bit_off);
            const uint32_t used = *md_pool_count;
            if (used > pool_cap || tail > pool_cap - used)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                                   NV_BLOCK_METADATA, rec->code, bit_off);
            pool_off = used;
        }
        md.kind = NVMTL_AIR_SEM_MD_NODE;
        md.operand_count = rec->count;
        md.node_operand_offset = pool_off;
        for (uint32_t i = 0; i < inline_count; i++) {
            const uint64_t op = rec->ops[i];
            md.operands[i] = (op == 0u) ? -1 : (int32_t)(op - 1u);
        }
        rc = nv_sem_add_md(s, &md);
        if (rc) return nv_sem_fail(s, rc, NV_BLOCK_METADATA, rec->code, bit_off);
        if (tail > 0u) {
            for (uint32_t i = inline_count; i < rec->count; i++) {
                const uint64_t op = rec->ops[i];
                md_pool[pool_off + (i - inline_count)] =
                    (op == 0u) ? -1 : (int32_t)(op - 1u);
            }
            *md_pool_count = pool_off + tail;
        }
        sem->mod.md_node_count++;
        return NVMTL_AIR_DECODE_OK;
    }
    case NV_MD_CODE_DISTINCT_NODE: {
        /* Item 378 (ported from Item 377): narrow evidence-backed subset for block 15 record 5.
         * The fixed 187-sample corpus has exactly one module-level record 5
         * reached before the record 4 name gate: inside the active record
         * 38/39 index run, inline non-blob two-operand form whose operands are
         * 1-based metadata IDs (self + forward reference inside the closed
         * table). Only that module-level indexed, inline shape is admitted,
         * stored positionally as an MD_NODE entry (the decoder never performs
         * uniquing, so positional identity is preserved) with the same shared
         * metadata/value budgets and tail pool as record 3. Record 5 outside an
         * active index run keeps the original fail-closed rejection; blob,
         * over-limit, out-of-range and dangling-reference inputs fail closed
         * with no partial publication. Generic 64 reader / 16 legacy / 255
         * record-3 limits, naming (record 4) and block 21 are unchanged. */
        if (!sem->md_index_active && !sem->in_function)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        if (sem->in_function && rec->count == 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        const uint32_t max_operands =
            sem->in_function
                ? (sem->mod.scalable_cfg ? NVMTL_AIR_SEM_MAX_MD_NODE_OPERANDS_LARGE
                                          : NVMTL_AIR_SEM_MAX_MD_OPERANDS)
                : NVMTL_AIR_DECODE_MAX_RECORD_OPERANDS;
        if (rec->payload_kind == NV_PAYLOAD_BLOB)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        if (rec->count > max_operands ||
            sem->mod.md_node_count >= NVMTL_AIR_SEM_MAX_MD_NODES)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        for (uint32_t i = 0; i < rec->count; i++) {
            if (rec->ops[i] > (uint64_t)INT32_MAX + 1u)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_METADATA, rec->code, bit_off);
        }
        if (sem->in_function) {
            /* Real Apple AIR function-local record 5 appears in two measured
             * encodings: a self-ID-first form (ops[0] == next metadata id) and
             * a plain sequential-node form whose operands are 1-based IDs of
             * metadata entries (forward references close at block exit).
             * SCALABLE_CFG admits both; non-scalable keeps the pinned
             * self-ID-first contract and rejects the plain form. */
            const uint32_t self = sem->mod.md_count + 1u;
            const int self_form = rec->ops[0] == self;
            if (!self_form && !sem->mod.scalable_cfg)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_METADATA, rec->code, bit_off);
            for (uint32_t i = self_form ? 1u : 0u; i < rec->count; i++) {
                const uint64_t id = rec->ops[i];
                if (self_form && id == self)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                       NV_BLOCK_METADATA, rec->code, bit_off);
                if (!self_form && id == self)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                       NV_BLOCK_METADATA, rec->code, bit_off);
                if (id > NVMTL_AIR_SEM_MAX_METADATA)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                       NV_BLOCK_METADATA, rec->code, bit_off);
                if (id > self && id > sem->func_md_forward_max) {
                    sem->func_md_forward_max = (uint32_t)id;
                    sem->func_md_forward_bit = bit_off;
                }
            }
        }
        const uint32_t inline_count =
            rec->count < NVMTL_AIR_SEM_MAX_MD_OPERANDS
                ? rec->count
                : NVMTL_AIR_SEM_MAX_MD_OPERANDS;
        const uint32_t tail = rec->count - inline_count;
        uint32_t pool_off = NVMTL_AIR_SEM_NO_INDEX;
        int32_t *md_pool = NULL;
        uint32_t *md_pool_count = NULL;
        if (tail > 0u) {
            uint32_t pool_cap = 0u;
            md_pool = nv_sem_md_pool_mut(sem, &pool_cap);
            md_pool_count = nv_sem_md_pool_count_mut(sem);
            if (!md_pool || !md_pool_count)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_NOMEM,
                                   NV_BLOCK_METADATA, rec->code, bit_off);
            const uint32_t used = *md_pool_count;
            if (used > pool_cap || tail > pool_cap - used)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                                   NV_BLOCK_METADATA, rec->code, bit_off);
            pool_off = used;
        }
        md.kind = NVMTL_AIR_SEM_MD_NODE;
        md.operand_count = rec->count;
        md.node_operand_offset = pool_off;
        for (uint32_t i = 0; i < inline_count; i++) {
            const uint64_t op = rec->ops[i];
            md.operands[i] = (op == 0u) ? -1 : (int32_t)(op - 1u);
        }
        rc = nv_sem_add_md(s, &md);
        if (rc) return nv_sem_fail(s, rc, NV_BLOCK_METADATA, rec->code, bit_off);
        const uint32_t md_index = sem->mod.md_count - 1u;
        sem->md_record5_entry[md_index >> 3u] |=
            (uint8_t)(1u << (md_index & 7u));
        if (tail > 0u) {
            for (uint32_t i = inline_count; i < rec->count; i++) {
                const uint64_t op = rec->ops[i];
                md_pool[pool_off + (i - inline_count)] =
                    (op == 0u) ? -1 : (int32_t)(op - 1u);
            }
            *md_pool_count = pool_off + tail;
        }
        sem->mod.md_node_count++;
        return NVMTL_AIR_DECODE_OK;
    }
    case NV_MD_CODE_NAME: {
        if (rec->payload_kind == NV_PAYLOAD_BLOB || sem->pending_named)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        if (rec->count == 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        if (rec->count >= NVMTL_AIR_SEM_MAX_MD_NAME)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        char name[NVMTL_AIR_SEM_MAX_MD_NAME];
        for (uint32_t i = 0; i < rec->count; i++) {
            const uint64_t c = rec->ops[i];
            if (c < 0x21u || c > 0x7eu)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                   NV_BLOCK_METADATA, rec->code, bit_off);
            name[i] = (char)c;
        }
        name[rec->count] = 0;
        const uint32_t stage = nv_sem_md_named_stage(name);
        if (!nv_sem_md_named_name_known(name))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        /* Measured AIR named metadata starts with llvm.module.flags; legacy
         * subset fixtures bind a stage name directly. Any other leading name
         * keeps the pinned unsupported-named-metadata refusal. */
        if (sem->mod.md_named_count == 0u && stage == NVMTL_AIR_SEM_STAGE_NONE &&
            strcmp(name, "llvm.module.flags") != 0)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        for (uint32_t i = 0; i < sem->mod.md_named_count; i++) {
            if (strcmp(sem->mod.md_named[i].name, name) == 0)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                                   NV_BLOCK_METADATA, rec->code, bit_off);
        }
        if (stage != NVMTL_AIR_SEM_STAGE_NONE &&
            sem->named_stage != NVMTL_AIR_SEM_STAGE_NONE)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        if (sem->mod.md_named_count >= NVMTL_AIR_SEM_MAX_MD_NAMED)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        sem->pending_named = 1;
        sem->pending_named_stage = stage;
        memcpy(sem->pending_named_name, name, rec->count + 1u);
        return NVMTL_AIR_DECODE_OK;
    }
    case NV_MD_CODE_NAMED_NODE: {
        if (!sem->pending_named)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        if (rec->payload_kind == NV_PAYLOAD_BLOB)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        if (rec->count == 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        if (sem->pending_named_stage != NVMTL_AIR_SEM_STAGE_NONE &&
            rec->count != 1u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        if (sem->mod.md_named_count >= NVMTL_AIR_SEM_MAX_MD_NAMED ||
            rec->count > NVMTL_AIR_SEM_MAX_MD_NAMED_REFS -
                             sem->mod.md_named_ref_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                               NV_BLOCK_METADATA, rec->code, bit_off);
        for (uint32_t i = 0; i < rec->count; i++) {
            if (rec->ops[i] > UINT32_MAX)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_METADATA, rec->code, bit_off);
        }
        nvmtl_air_sem_md_named_t *b =
            &sem->mod.md_named[sem->mod.md_named_count];
        memset(b, 0, sizeof *b);
        memcpy(b->name, sem->pending_named_name,
               strlen(sem->pending_named_name) + 1u);
        b->ref_offset = sem->mod.md_named_ref_count;
        b->ref_count = (uint32_t)rec->count;
        for (uint32_t i = 0; i < rec->count; i++)
            sem->mod.md_named_refs[sem->mod.md_named_ref_count++] =
                (uint32_t)rec->ops[i];
        const uint32_t pstage = sem->pending_named_stage;
        sem->mod.md_named_count++;
        sem->mod.md_name_binding_count++;
        sem->pending_named = 0;
        sem->pending_named_stage = NVMTL_AIR_SEM_STAGE_NONE;
        sem->named_seen = 1;
        if (pstage != NVMTL_AIR_SEM_STAGE_NONE) {
            sem->named_stage = pstage;
            sem->named_ref = (uint32_t)rec->ops[0];
            memcpy(sem->stage_entry_name, b->name, strlen(b->name) + 1u);
        }
        return NVMTL_AIR_DECODE_OK;
    }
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
    nv_sem_classify_attr_group(sem, gid, rec);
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

static int nv_sem_validate_function_attr_ref(nv_state_t *s, uint32_t attr_id,
                                             size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (!sem->attr_list_block_seen) {
        if (sem->attr_group_block_seen)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION, bit_off);
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION, bit_off);
    }
    if ((uint64_t)attr_id > (uint64_t)sem->attr_list_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION, bit_off);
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
    for (uint32_t fi = 0; fi < sem->mod.func_count; fi++) {
        const nv_func_def_t *df = &sem->func_defs[fi];
        if (df->attr_id == 0u) continue;
        const int rc = nv_sem_validate_function_attr_ref(s, df->attr_id,
                                                         df->bit_off);
        if (rc != NVMTL_AIR_DECODE_OK) return rc;
    }
    for (uint32_t d = 0; d < sem->func_decl_count; d++) {
        const nv_func_decl_t *decl = &sem->func_decls[d];
        if (decl->attr_id == 0u) continue;
        const int rc = nv_sem_validate_function_attr_ref(s, decl->attr_id,
                                                         decl->bit_off);
        if (rc != NVMTL_AIR_DECODE_OK) return rc;
    }
    return NVMTL_AIR_DECODE_OK;
}

/* Item 376 (ported from Item 373): bounded module-level OPERAND_BUNDLE_TAGS
 * (block 21 record 1). Real records across all 187 fixed samples declare the
 * same eight tags in the same order: deopt(0, 5 bytes), funclet(1, 7),
 * gc-transition(2, 13), cfguardtarget(3, 13), preallocated(4, 12),
 * gc-live(5, 7), clang.arc.attachedcall(6, 22), ptrauth(7, 7). Only this exact
 * declaration table shape (8 tags, ids 0..7, printable ASCII, <=22 bytes) is
 * accepted; tag names outside the measured set and any reordering/duplicate
 * fail closed. Tag declarations carry no implemented semantics: actual use
 * records (block 12 record 55) are rejected, and no block or record is
 * skipped. */
static const char *const nv_sem_ob_tag_names[NVMTL_AIR_SEM_MAX_OB_TAGS] = {
    "deopt",
    "funclet",
    "gc-transition",
    "cfguardtarget",
    "preallocated",
    "gc-live",
    "clang.arc.attachedcall",
    "ptrauth"
};

static int nv_sem_operand_bundle_tags_record(nv_state_t *s,
                                             const nv_record_t *rec,
                                             size_t bit_off)
{
    nv_sem_state_t *sem = s->sem;
    if (rec->code != NV_OB_CODE_TAG) {
        if (rec->code >= 1u && rec->code <= 49u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_OPERAND_BUNDLE_TAGS, rec->code, bit_off);
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           NV_BLOCK_OPERAND_BUNDLE_TAGS, rec->code, bit_off);
    }
    if (rec->payload_kind != NV_PAYLOAD_NONE)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_OPERAND_BUNDLE_TAGS, rec->code, bit_off);
    if (rec->count == 0u)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_OPERAND_BUNDLE_TAGS, rec->code, bit_off);
    if (rec->count > NVMTL_AIR_SEM_MAX_OB_TAG_LEN)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_OPERAND_BUNDLE_TAGS, rec->code, bit_off);
    if (sem->mod.operand_bundle_tag_count >= NVMTL_AIR_SEM_MAX_OB_TAGS)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_OPERAND_BUNDLE_TAGS, rec->code, bit_off);
    char name[NVMTL_AIR_SEM_MAX_OB_TAG_NAME];
    for (uint32_t i = 0; i < rec->count; i++) {
        const uint64_t c = rec->ops[i];
        if (c < 0x21u || c > 0x7eu)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_OPERAND_BUNDLE_TAGS, rec->code, bit_off);
        name[i] = (char)c;
    }
    name[rec->count] = 0;
    uint32_t known = UINT32_MAX;
    for (uint32_t i = 0; i < NVMTL_AIR_SEM_MAX_OB_TAGS; i++) {
        if (strcmp(name, nv_sem_ob_tag_names[i]) == 0) {
            known = i;
            break;
        }
    }
    if (known == UINT32_MAX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_OPERAND_BUNDLE_TAGS, rec->code, bit_off);
    for (uint32_t i = 0; i < sem->mod.operand_bundle_tag_count; i++) {
        if (strcmp(sem->mod.operand_bundle_tags[i], name) == 0)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                               NV_BLOCK_OPERAND_BUNDLE_TAGS, rec->code, bit_off);
    }
    /* Numbering is declaration order (0-based): the measured canonical order
     * fixes each tag's id; a reordered or skipped declaration fails closed. */
    if (known != sem->mod.operand_bundle_tag_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_MALFORMED,
                           NV_BLOCK_OPERAND_BUNDLE_TAGS, rec->code, bit_off);
    memcpy(sem->mod.operand_bundle_tags[sem->mod.operand_bundle_tag_count],
           name, rec->count + 1u);
    sem->mod.operand_bundle_tag_count++;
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
    case NV_BLOCK_MODULE:    return nv_sem_module_record(s, ctx, rec, bit_off);
    case NV_BLOCK_TYPE:      return nv_sem_type_record(s, rec, bit_off);
    case NV_BLOCK_CONSTANTS: return nv_sem_const_record(s, rec, bit_off);
    case NV_BLOCK_FUNCTION:  return nv_sem_function_record(s, rec, bit_off);
    case NV_BLOCK_METADATA:  return nv_sem_metadata_record(s, rec, bit_off);
    case NV_BLOCK_METADATA_KIND:
        return nv_sem_metadata_kind_record(s, rec, bit_off);
    case NV_BLOCK_OPERAND_BUNDLE_TAGS:
        return nv_sem_operand_bundle_tags_record(s, rec, bit_off);
    case NV_BLOCK_METADATA_ATTACHMENT:
        return nv_sem_metadata_attachment_record(s, rec, bit_off);
    case NV_BLOCK_STRTAB:    return nv_sem_strtab_record(s, rec, bit_off);
    case NV_BLOCK_SYMTAB:    return nv_sem_symtab_record(s, rec, bit_off);
    case NV_BLOCK_SYNC_SCOPE_NAMES:
        return nv_sem_sync_scope_record(s, rec, bit_off);
    case NV_BLOCK_VALUE_SYMTAB:
        return nv_sem_value_symtab_record(s, rec, bit_off);
    default:
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD,
                           ctx->block_id, rec->code, bit_off);
    }
}

static const nvmtl_air_sem_const_t *nv_sem_const_from_value(
    const nvmtl_air_sem_module_t *mod, uint64_t id)
{
    if (id >= mod->value_count) return NULL;
    const nvmtl_air_sem_value_t *v = nv_sem_mod_value(mod, id);
    if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT || v->index >= mod->const_count)
        return NULL;
    return nv_sem_const_at(mod, v->index);
}

static int nv_sem_global_name_eq(const nv_sem_state_t *sem,
                                 const nvmtl_air_sem_global_t *g,
                                 const char *name)
{
    return g->name_size == strlen(name) &&
           (uint64_t)g->name_offset + g->name_size <= sem->strtab_len &&
           memcmp(sem->strtab + g->name_offset, name, g->name_size) == 0;
}

static int nv_sem_ctor_registration_ok(const nv_sem_state_t *sem,
                                         const nvmtl_air_sem_function_t *ctor,
                                         uint32_t gi)
{
    const nvmtl_air_sem_module_t *mod = &sem->mod;
    const nvmtl_air_sem_global_t *g = &mod->globals[gi];
    if (g->linkage != NVMTL_AIR_SEM_LINK_APPENDING || g->addrspace != 0u ||
        g->section_id || g->is_constant || g->externally_initialized ||
        !nv_sem_global_alias_ok(mod, gi, sem->strtab, sem->strtab_len) ||
        !nv_sem_global_initializer_ok(mod, g))
        return 0;
    const nvmtl_air_sem_const_t *arr = nv_sem_const_from_value(mod, g->initializer_value_id);
    if (!arr || arr->kind != NVMTL_AIR_SEM_CONST_AGGREGATE || arr->elem_count != 1u ||
        mod->types[arr->type_id].kind != NVMTL_AIR_SEM_TYPE_ARRAY) return 0;
    const nvmtl_air_sem_const_t *entry = nv_sem_const_from_value(mod, arr->elem_bits[0]);
    if (!entry || entry->kind != NVMTL_AIR_SEM_CONST_AGGREGATE || entry->elem_count != 3u ||
        mod->types[entry->type_id].kind != NVMTL_AIR_SEM_TYPE_STRUCT ||
        mod->types[entry->type_id].is_packed || entry->elem_bits[1] != ctor->value_id)
        return 0;
    const nvmtl_air_sem_const_t *priority = nv_sem_const_from_value(mod, entry->elem_bits[0]);
    const nvmtl_air_sem_const_t *cookie = nv_sem_const_from_value(mod, entry->elem_bits[2]);
    return priority && priority->kind == NVMTL_AIR_SEM_CONST_INTEGER &&
           nv_sem_type_is_int(mod, priority->type_id, 32u) && priority->bits == 65535u &&
           cookie && cookie->kind == NVMTL_AIR_SEM_CONST_NULL &&
           mod->types[cookie->type_id].kind == NVMTL_AIR_SEM_TYPE_POINTER &&
           mod->types[cookie->type_id].addrspace == 0u;
}

static int nv_sem_ctor_call_ok(const nv_sem_state_t *sem, const nvmtl_air_sem_inst_t *in)
{
    if (in->operand_count != 2u || in->opcode != 0u ||
        in->operands[0].kind != NVMTL_AIR_SEM_VALUE_FUNCTION) return 0;
    const uint32_t di = nv_sem_find_decl_by_value(sem, in->operands[0].index);
    if (di >= sem->func_decl_count) return 0;
    const nv_func_decl_t *decl = &sem->func_decls[di];
    if (nv_sem_decl_is_fc_defined(sem, decl)) {
        return nv_sem_type_is_int(&sem->mod, in->type_id, 1u) &&
               (in->operands[1].kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR ||
                nv_sem_fc_gep_global(&sem->mod, &in->operands[1]) != NVMTL_AIR_SEM_NO_INDEX);
    }
    const char *name = nv_sem_type_is_int(&sem->mod, in->type_id, 8u)
        ? "air.normalize_function_constant_predicate.i8"
        : nv_sem_type_is_int(&sem->mod, in->type_id, 32u)
        ? "air.normalize_function_constant_predicate.i32" : NULL;
    return name && in->operands[1].type_id == in->type_id &&
           sem->strtab &&
           (uint64_t)decl->name_offset + decl->name_size <= sem->strtab_len &&
           strlen(name) == decl->name_size &&
           memcmp(name, sem->strtab + decl->name_offset, decl->name_size) == 0;
}

static int nv_sem_ctor_operand_ok(const nvmtl_air_sem_module_t *mod,
                                  const nvmtl_air_sem_value_t *v,
                                  uint32_t before)
{
    if (v->kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION) return v->index < before;
    if (mod->scalable_cfg) {
        if (v->kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR)
            return v->index < mod->global_count;
        if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
            v->index >= mod->const_count)
            return 0;
        const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, v->index);
        if (!c) return 0;
        if (v->type_id < mod->type_count && c->type_id != v->type_id)
            return 0;
        return 1;
    }
    if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT || v->index >= mod->const_count)
        return 0;
    const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, v->index);
    return c->executable && (c->kind == NVMTL_AIR_SEM_CONST_INTEGER ||
                            c->kind == NVMTL_AIR_SEM_CONST_NULL);
}

static const nvmtl_air_sem_md_t *nv_sem_md_as_node(const nvmtl_air_sem_module_t *mod,
                                                   int32_t id)
{
    if (id < 0 || (uint32_t)id >= mod->md_count ||
        mod->metadata[id].kind != NVMTL_AIR_SEM_MD_NODE) return NULL;
    return &mod->metadata[id];
}

static uint32_t nv_sem_static_md_global(const nvmtl_air_sem_module_t *mod, int32_t id)
{
    if (id < 0 || (uint32_t)id >= mod->md_count) return NVMTL_AIR_SEM_NO_INDEX;
    const nvmtl_air_sem_md_t *md = &mod->metadata[id];
    if (md->kind != NVMTL_AIR_SEM_MD_VALUE || md->value_id >= mod->value_count ||
        md->value_type_id >= mod->type_count) return NVMTL_AIR_SEM_NO_INDEX;
    const nvmtl_air_sem_value_t *v = nv_sem_mod_value(mod, md->value_id);
    const nvmtl_air_sem_type_t *ptr = &mod->types[md->value_type_id];
    if (v->kind != NVMTL_AIR_SEM_VALUE_GLOBALVAR || v->index >= mod->global_count ||
        ptr->kind != NVMTL_AIR_SEM_TYPE_POINTER || ptr->addrspace != 2u ||
        mod->globals[v->index].addrspace != 2u ||
        (ptr->pointee_type != NVMTL_AIR_SEM_NO_INDEX && ptr->pointee_type != v->type_id))
        return NVMTL_AIR_SEM_NO_INDEX;
    return v->index;
}

/* Function constants used by QuartzCore's fixed fragment wrappers are backed
 * by i8 or packed i8 vectors in the MTL_FC_INIT globals. Keep this mapping
 * exact so adjacent Metal types cannot alias the same storage shape. */
static uint32_t nv_sem_static_fc_type(const nvmtl_air_sem_module_t *mod,
                                      const nvmtl_air_sem_global_t *g,
                                      int32_t type_name)
{
    if (!mod || !g || g->type_id >= mod->type_count) return 0u;
    const nvmtl_air_sem_type_t *t = &mod->types[g->type_id];
    if (nv_sem_md_str_eq(mod, type_name, "bool"))
        return t->kind == NVMTL_AIR_SEM_TYPE_INTEGER && t->int_bits == 8u
            ? NULLARC_AIR_NIR_FC_TYPE_BOOL : 0u;
    if (nv_sem_md_str_eq(mod, type_name, "uint"))
        return t->kind == NVMTL_AIR_SEM_TYPE_INTEGER && t->int_bits == 32u
            ? NULLARC_AIR_NIR_FC_TYPE_UINT32 : 0u;
    if (nv_sem_md_str_eq(mod, type_name, "uchar"))
        return t->kind == NVMTL_AIR_SEM_TYPE_INTEGER && t->int_bits == 8u
            ? NULLARC_AIR_NIR_FC_TYPE_UINT8 : 0u;
    if (nv_sem_md_str_eq(mod, type_name, "uchar2") ||
        nv_sem_md_str_eq(mod, type_name, "uchar4")) {
        const uint32_t lanes = nv_sem_md_str_eq(mod, type_name, "uchar2") ? 2u : 4u;
        if (t->kind != NVMTL_AIR_SEM_TYPE_VECTOR || t->elem_count != lanes ||
            t->elem_type >= mod->type_count) return 0u;
        const nvmtl_air_sem_type_t *e = &mod->types[t->elem_type];
        if (e->kind != NVMTL_AIR_SEM_TYPE_INTEGER || e->int_bits != 8u) return 0u;
        return lanes == 2u ? NULLARC_AIR_NIR_FC_TYPE_UINT8X2
                           : NULLARC_AIR_NIR_FC_TYPE_UINT8X4;
    }
    return 0u;
}

static uint32_t nv_sem_static_fc_bytes(uint32_t type)
{
    switch (type) {
    case NULLARC_AIR_NIR_FC_TYPE_BOOL:
    case NULLARC_AIR_NIR_FC_TYPE_UINT8: return 1u;
    case NULLARC_AIR_NIR_FC_TYPE_UINT8X2: return 2u;
    case NULLARC_AIR_NIR_FC_TYPE_UINT8X4: return 4u;
    case NULLARC_AIR_NIR_FC_TYPE_UINT32: return 4u;
    default: return 0u;
    }
}

static int nv_sem_static_fc_ok(const nvmtl_air_sem_module_t *mod, const uint8_t *loaded)
{
    uint8_t seen[NVMTL_AIR_SEM_MAX_GLOBALS] = {0};
    uint32_t indices[NVMTL_AIR_SEM_MAX_GLOBALS];
    char names[NVMTL_AIR_SEM_MAX_GLOBALS][NVMTL_AIR_SEM_MAX_NAME];
    uint32_t count = 0u;
    for (uint32_t i = 0; i < mod->md_named_count; i++) {
        const nvmtl_air_sem_md_named_t *b = &mod->md_named[i];
        if (strcmp(b->name, "air.function_constants") != 0) continue;
        if (count != 0u || b->ref_count == 0u || b->ref_count > NVMTL_AIR_SEM_MAX_GLOBALS ||
            (uint64_t)b->ref_offset + b->ref_count > mod->md_named_ref_count) return 0;
        for (uint32_t j = 0; j < b->ref_count; j++) {
            const nvmtl_air_sem_md_t *n = nv_sem_md_as_node(mod, mod->md_named_refs[b->ref_offset + j]);
            if (!n || n->operand_count != 5u ||
                !nv_sem_md_copy_bare_name(mod, n->operands[2], names[count], sizeof names[count]))
                return 0;
            const uint32_t gi = nv_sem_static_md_global(mod, n->operands[0]);
            int32_t index;
            const int32_t ri = n->operands[4];
            if (gi >= mod->global_count || !loaded[gi] || seen[gi] ||
                nv_sem_static_fc_type(mod, &mod->globals[gi], n->operands[1]) == 0u ||
                !nv_sem_md_i32(mod, n->operands[3], &index) || index < 0 || index > UINT16_MAX ||
                ri < 0 || (uint32_t)ri >= mod->md_count) return 0;
            const nvmtl_air_sem_md_t *req = &mod->metadata[ri];
            const nvmtl_air_sem_const_t *c = nv_sem_const_from_value(mod, req->value_id);
            if (req->kind != NVMTL_AIR_SEM_MD_VALUE ||
                !nv_sem_type_is_int(mod, req->value_type_id, 1u) || !c ||
                c->type_id != req->value_type_id ||
                ((c->kind != NVMTL_AIR_SEM_CONST_INTEGER || c->bits > 1u) &&
                 c->kind != NVMTL_AIR_SEM_CONST_NULL)) return 0;
            for (uint32_t k = 0; k < count; k++)
                if (indices[k] == (uint32_t)index || strcmp(names[k], names[count]) == 0) return 0;
            seen[gi] = 1u;
            indices[count++] = (uint32_t)index;
        }
    }
    return count != 0u && memcmp(seen, loaded, sizeof seen) == 0;
}

static int nv_sem_static_used_ok(const nvmtl_air_sem_module_t *mod,
                                const nvmtl_air_sem_global_t *g,
                                const uint8_t *written, uint8_t *used)
{
    if (g->linkage != NVMTL_AIR_SEM_LINK_APPENDING || g->addrspace != 0u ||
        g->is_constant || g->externally_initialized ||
        !nv_sem_in_section(mod, g->section_id, "llvm.metadata") ||
        !nv_sem_global_initializer_ok(mod, g)) return 0;
    const nvmtl_air_sem_const_t *a = nv_sem_const_from_value(mod, g->initializer_value_id);
    if (!a || a->kind != NVMTL_AIR_SEM_CONST_AGGREGATE || a->elem_count == 0u ||
        mod->types[a->type_id].kind != NVMTL_AIR_SEM_TYPE_ARRAY) return 0;
    for (uint32_t i = 0; i < a->elem_count; i++) {
        const nvmtl_air_sem_const_t *c = nv_sem_const_from_value(mod, a->elem_bits[i]);
        if (!c || c->kind != NVMTL_AIR_SEM_CONST_CAST || c->cast_opcode != 12u ||
            c->source_value_id >= mod->value_count) return 0;
        const nvmtl_air_sem_value_t *v = nv_sem_mod_value(mod, c->source_value_id);
        /* Typed AIR may bitcast a predicate before casting it to address space zero. */
        if (v->kind == NVMTL_AIR_SEM_VALUE_CONSTANT && v->index < mod->const_count) {
            const nvmtl_air_sem_const_t *cast = nv_sem_const_at(mod, v->index);
            if (cast->kind != NVMTL_AIR_SEM_CONST_CAST || cast->cast_opcode != NV_CAST_WIRE_BITCAST ||
                cast->source_value_id >= mod->value_count) return 0;
            v = nv_sem_mod_value(mod, cast->source_value_id);
        }
        if (v->kind != NVMTL_AIR_SEM_VALUE_GLOBALVAR || v->index >= mod->global_count ||
            !written[v->index] || used[v->index]) return 0;
        const nvmtl_air_sem_const_t *init =
            nv_sem_const_from_value(mod, mod->globals[v->index].initializer_value_id);
        if (!init || !init->executable || init->bits != 0u ||
            (init->kind != NVMTL_AIR_SEM_CONST_INTEGER && init->kind != NVMTL_AIR_SEM_CONST_NULL))
            return 0;
        used[v->index] = 1u;
    }
    return 1;
}

static int nv_sem_static_resource_meta_ok(const nvmtl_air_sem_module_t *mod,
                                          const uint8_t *used)
{
    const nvmtl_air_sem_md_t *args = &mod->metadata[mod->air_inputs_node];
    const nvmtl_air_sem_function_t *entry = &mod->functions[mod->air_entry_function];
    uint8_t referenced[NVMTL_AIR_SEM_MAX_GLOBALS] = {0};
    uint8_t params[NVMTL_AIR_SEM_MAX_PARAMS] = {0};
    uint8_t bindings[3][128] = {{0}};
    if (args->operand_count != entry->param_count) return 0;
    for (uint32_t i = 0; i < args->operand_count; i++) {
        int32_t id, pi;
        if (!nv_sem_md_operand_at(mod, args, i, &id)) return 0;
        const nvmtl_air_sem_md_t *d = nv_sem_md_as_node(mod, id);
        if (!d || d->operand_count < 2u || !nv_sem_md_i32(mod, d->operands[0], &pi) ||
            pi < 0 || (uint32_t)pi >= entry->param_count || params[pi]) return 0;
        params[pi] = 1u;
        uint32_t first = 1u;
        if (nv_sem_md_str_eq(mod, d->operands[1], "air.function_constant")) {
            if (d->operand_count < 4u) return 0;
            const nvmtl_air_sem_md_t *p = nv_sem_md_as_node(mod, d->operands[2]);
            if (!p || p->operand_count != 3u) return 0;
            const uint32_t gi = nv_sem_static_md_global(mod, p->operands[0]);
            char name[NVMTL_AIR_SEM_MAX_NAME];
            if (gi >= mod->global_count || !used[gi] ||
                !nv_sem_md_str_eq(mod, p->operands[1],
                    nv_sem_type_is_int(mod, mod->globals[gi].type_id, 32u) ? "uint" : "bool") ||
                !nv_sem_md_copy_bare_name(mod, p->operands[2], name, sizeof name)) return 0;
            referenced[gi] = 1u;
            first = 3u;
        }
        uint32_t kind, limit, addrspace;
        const int32_t key = d->operands[first];
        if (nv_sem_md_str_eq(mod, key, "air.buffer")) { kind = 0u; limit = 31u; addrspace = 2u; }
        else if (nv_sem_md_str_eq(mod, key, "air.texture")) { kind = 1u; limit = 128u; addrspace = 1u; }
        else if (nv_sem_md_str_eq(mod, key, "air.sampler")) { kind = 2u; limit = 16u; addrspace = 2u; }
        else {
            if (first != 1u || !(nv_sem_md_str_eq(mod, key, "air.position") ||
                                nv_sem_md_str_eq(mod, key, "air.fragment_input"))) return 0;
            continue;
        }
        const nvmtl_air_sem_type_t *t = &mod->types[entry->param_types[pi]];
        if (t->kind != NVMTL_AIR_SEM_TYPE_POINTER || t->addrspace != addrspace) return 0;
        int found = 0;
        for (uint32_t j = first + 1u; j < d->operand_count; j++) {
            int32_t tag;
            if (!nv_sem_md_operand_at(mod, d, j, &tag)) return 0;
            if (!nv_sem_md_str_eq(mod, tag, "air.location_index")) continue;
            int32_t loc_id, count_id, loc, count;
            if (found || !nv_sem_md_operand_at(mod, d, j + 1u, &loc_id) ||
                !nv_sem_md_operand_at(mod, d, j + 2u, &count_id) ||
                !nv_sem_md_i32(mod, loc_id, &loc) || loc < 0 || (uint32_t)loc >= limit ||
                !nv_sem_md_i32(mod, count_id, &count) || count != 1 || bindings[kind][loc]) return 0;
            bindings[kind][loc] = 1u;
            found = 1;
        }
        if (!found) return 0;
    }
    return memcmp(referenced, used, sizeof referenced) == 0;
}

/* Track G20-A: scalable static-init metadata validation for real QuartzCore
 * wrappers. The legacy exact-set checks cover the hand-authored fixtures;
 * real wrappers add ordinary internal config globals to the loaded set and
 * use buffer_size/vertex_id/fragment-input/vertex-input descriptor tokens and
 * function_constant-wrapped non-buffer inputs. This validator keeps every
 * structural obligation (unique indices/names, exact type-name mapping,
 * bounds-checked operands, FC globals part of loaded/used sets) while not
 * requiring the loaded globals to equal the function-constant set exactly. */
static int nv_sem_static_fc_scalable_ok(const nvmtl_air_sem_module_t *mod,
                                        const uint8_t *loaded)
{
    uint8_t seen[NVMTL_AIR_SEM_MAX_GLOBALS] = {0};
    uint32_t indices[NVMTL_AIR_SEM_MAX_GLOBALS];
    char names[NVMTL_AIR_SEM_MAX_GLOBALS][NVMTL_AIR_SEM_MAX_NAME];
    uint32_t count = 0u;
    uint32_t bindings = 0u;
    for (uint32_t i = 0; i < mod->md_named_count; i++) {
        const nvmtl_air_sem_md_named_t *b = &mod->md_named[i];
        if (strcmp(b->name, "air.function_constants") != 0) continue;
        if (++bindings != 1u || b->ref_count == 0u ||
            b->ref_count > NVMTL_AIR_SEM_MAX_GLOBALS ||
            (uint64_t)b->ref_offset + b->ref_count > mod->md_named_ref_count)
            return 0;
        for (uint32_t j = 0; j < b->ref_count; j++) {
            const nvmtl_air_sem_md_t *n = nv_sem_md_as_node(mod, mod->md_named_refs[b->ref_offset + j]);
            if (!n || n->operand_count != 5u ||
                !nv_sem_md_copy_bare_name(mod, n->operands[2], names[count], sizeof names[count]))
                return 0;
            const uint32_t gi = nv_sem_static_md_global(mod, n->operands[0]);
            int32_t index;
            const int32_t ri = n->operands[4];
            if (gi >= mod->global_count || !loaded[gi] || seen[gi] ||
                nv_sem_static_fc_type(mod, &mod->globals[gi], n->operands[1]) == 0u ||
                !nv_sem_md_i32(mod, n->operands[3], &index) || index < 0 || index > UINT16_MAX ||
                ri < 0 || (uint32_t)ri >= mod->md_count) return 0;
            const nvmtl_air_sem_md_t *req = &mod->metadata[ri];
            const nvmtl_air_sem_const_t *c = nv_sem_const_from_value(mod, req->value_id);
            if (req->kind != NVMTL_AIR_SEM_MD_VALUE ||
                !nv_sem_type_is_int(mod, req->value_type_id, 1u) || !c ||
                c->type_id != req->value_type_id ||
                ((c->kind != NVMTL_AIR_SEM_CONST_INTEGER || c->bits > 1u) &&
                 c->kind != NVMTL_AIR_SEM_CONST_NULL)) return 0;
            for (uint32_t k = 0; k < count; k++)
                if (indices[k] == (uint32_t)index || strcmp(names[k], names[count]) == 0) return 0;
            seen[gi] = 1u;
            indices[count++] = (uint32_t)index;
        }
    }
    return bindings == 1u && count != 0u;
}

static int nv_sem_static_resource_meta_scalable_ok(const nvmtl_air_sem_module_t *mod,
                                                   const uint8_t *used)
{
    const nvmtl_air_sem_md_t *args = &mod->metadata[mod->air_inputs_node];
    const nvmtl_air_sem_function_t *entry = &mod->functions[mod->air_entry_function];
    uint8_t referenced[NVMTL_AIR_SEM_MAX_GLOBALS] = {0};
    uint8_t params[NVMTL_AIR_SEM_MAX_PARAMS] = {0};
    uint8_t bindings[3][128] = {{0}};
    if (args->kind != NVMTL_AIR_SEM_MD_NODE || args->operand_count != entry->param_count)
        return 0;
    for (uint32_t i = 0; i < args->operand_count; i++) {
        int32_t id, pi;
        if (!nv_sem_md_operand_at(mod, args, i, &id)) return 0;
        const nvmtl_air_sem_md_t *d = nv_sem_md_as_node(mod, id);
        if (!d || d->operand_count < 2u || !nv_sem_md_i32(mod, d->operands[0], &pi) ||
            pi < 0 || (uint32_t)pi >= entry->param_count || params[pi]) return 0;
        params[pi] = 1u;
        uint32_t first = 1u;
        if (nv_sem_md_str_eq(mod, d->operands[1], "air.function_constant")) {
            if (d->operand_count < 4u) return 0;
            const nvmtl_air_sem_md_t *p = nv_sem_md_as_node(mod, d->operands[2]);
            if (!p || p->operand_count != 3u) return 0;
            const uint32_t gi = nv_sem_static_md_global(mod, p->operands[0]);
            char name[NVMTL_AIR_SEM_MAX_NAME];
            if (gi >= mod->global_count || !used[gi] ||
                !nv_sem_md_str_eq(mod, p->operands[1],
                    nv_sem_type_is_int(mod, mod->globals[gi].type_id, 32u) ? "uint" : "bool") ||
                !nv_sem_md_copy_bare_name(mod, p->operands[2], name, sizeof name)) return 0;
            referenced[gi] = 1u;
            first = 3u;
        }
        const int32_t key = d->operands[first];
        const int is_buffer = nv_sem_md_str_eq(mod, key, "air.buffer");
        const int is_texture = nv_sem_md_str_eq(mod, key, "air.texture");
        const int is_sampler = nv_sem_md_str_eq(mod, key, "air.sampler");
        uint32_t kind = 0u, limit = 0u, addrspace = 0u;
        if (is_buffer) { kind = 0u; limit = 31u; addrspace = 2u; }
        else if (is_texture) { kind = 1u; limit = 128u; addrspace = 1u; }
        else if (is_sampler) { kind = 2u; limit = 16u; addrspace = 2u; }
        if (!is_buffer && !is_texture && !is_sampler) {
            const int other_kind =
                nv_sem_md_str_eq(mod, key, "air.position") ||
                nv_sem_md_str_eq(mod, key, "air.fragment_input") ||
                nv_sem_md_str_eq(mod, key, "air.vertex_input") ||
                nv_sem_md_str_eq(mod, key, "air.vertex_id") ||
                nv_sem_md_str_eq(mod, key, "air.thread_position_in_grid") ||
                nv_sem_md_str_eq(mod, key, "air.point_coord") ||
                nv_sem_md_str_eq(mod, key, "air.render_target") ||
                nv_sem_md_str_eq(mod, key, "air.vertex_output");
            if (!other_kind) return 0;
            if (entry->param_types[pi] >= mod->type_count) return 0;
            continue;
        }
        const nvmtl_air_sem_type_t *t = &mod->types[entry->param_types[pi]];
        /* Real QuartzCore wrappers bind graphics resources in address space 1
         * (the fixture subset uses the legacy 2/1/2 table above). */
        if (t->kind != NVMTL_AIR_SEM_TYPE_POINTER ||
            (t->addrspace != addrspace &&
             !(t->addrspace == 1u || t->addrspace == 2u))) return 0;
        int found = 0;
        for (uint32_t j = first + 1u; j < d->operand_count; j++) {
            int32_t tag;
            if (!nv_sem_md_operand_at(mod, d, j, &tag)) return 0;
            if (!nv_sem_md_str_eq(mod, tag, "air.location_index")) continue;
            int32_t loc_id, count_id, loc, count;
            if (found || j + 2u >= d->operand_count ||
                !nv_sem_md_operand_at(mod, d, j + 1u, &loc_id) ||
                !nv_sem_md_operand_at(mod, d, j + 2u, &count_id) ||
                !nv_sem_md_i32(mod, loc_id, &loc) || loc < 0 || (uint32_t)loc >= limit ||
                !nv_sem_md_i32(mod, count_id, &count) || count != 1 ||
                bindings[kind][loc]) return 0;
            bindings[kind][loc] = 1u;
            found = 1;
        }
        if (!found) return 0;
    }
    (void)referenced;
    return 1;
}

static int nv_sem_validate_static_init(nv_state_t *s)
{
    const nv_sem_state_t *sem = s->sem;
    nvmtl_air_sem_module_t *mod = &s->sem->mod;
    if (mod->func_count < 2u ||
        (mod->air_stage != NVMTL_AIR_SEM_STAGE_FRAGMENT &&
         mod->air_stage != NVMTL_AIR_SEM_STAGE_VERTEX))
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION, 0);
    uint32_t ctor_index = NVMTL_AIR_SEM_NO_INDEX;
    for (uint32_t fi = 0u; fi < mod->func_count; fi++) {
        if (!nv_sem_is_static_init(sem, &mod->functions[fi])) continue;
        if (ctor_index != NVMTL_AIR_SEM_NO_INDEX || fi == mod->air_entry_function)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION, 0);
        ctor_index = fi;
    }
    if (ctor_index == NVMTL_AIR_SEM_NO_INDEX)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION, 0);
    const nvmtl_air_sem_function_t *ctor = &mod->functions[ctor_index];
    if (!ctor->has_return || !ctor->return_void)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION, 0);
    if (nv_cfg_order(mod, ctor, (nv_cfg_block_t[ NVMTL_AIR_SEM_MAX_STATIC_BLOCKS ]){0},
                     (uint32_t[ NVMTL_AIR_SEM_MAX_STATIC_BLOCKS ]){0}) != NVMTL_AIR_DECODE_OK)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                           NV_BLOCK_FUNCTION, NV_FUNC_CODE_INST_BR, 0);
    uint8_t written[NVMTL_AIR_SEM_MAX_GLOBALS] = {0};
    uint8_t loaded[NVMTL_AIR_SEM_MAX_GLOBALS] = {0};
    for (uint32_t ii = 0u; ii < ctor->inst_count; ii++) {
        const nvmtl_air_sem_inst_t *in = nv_sem_fn_inst(mod, ctor, ii);
        if (in->kind == NVMTL_AIR_SEM_INST_LOAD || in->kind == NVMTL_AIR_SEM_INST_STORE) {
            const int load = in->kind == NVMTL_AIR_SEM_INST_LOAD;
            const nvmtl_air_sem_value_t *ptr = &in->operands[load ? 0u : 1u];
            uint32_t gi = NVMTL_AIR_SEM_NO_INDEX;
            if (!load && ptr->kind == NVMTL_AIR_SEM_VALUE_CONSTANT) {
                /* The only non-GLOBALVAR memory target admitted here is the
                 * validated constant-GEP field established by STORE. */
                if (in->flags != 0u ||
                    !nv_sem_static_gep_target(sem, ptr, in->type_id,
                                              in->align, &gi) ||
                    gi >= mod->global_count ||
                    (written[gi] && !sem->mod.scalable_cfg) ||
                    !nv_sem_ctor_operand_ok(mod, &in->operands[0], ii))
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                       NV_BLOCK_FUNCTION, NV_FUNC_CODE_INST_STORE, 0);
                written[gi] = 1u;
                continue;
            }
            const int storage_ok = load
                ? (nv_sem_static_storage_ok(mod, &mod->globals[ptr->index], 1) ||
                   (written[ptr->index] &&
                    nv_sem_static_storage_ok(mod, &mod->globals[ptr->index], 0)))
                : nv_sem_static_storage_ok(mod, &mod->globals[ptr->index], 0);
            if (!nv_sem_global_mem_ref_ok(mod, ptr, in->type_id, 0, sem->strtab, sem->strtab_len) ||
                !storage_ok ||
                in->align != mod->globals[ptr->index].alignment || in->flags != 0u ||
                (!load && (written[ptr->index] ||
                           !nv_sem_ctor_operand_ok(mod, &in->operands[0], ii))))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_FUNCTION, load ? NV_FUNC_CODE_INST_LOAD : NV_FUNC_CODE_INST_STORE, 0);
            if (load) loaded[ptr->index] = 1u;
            else written[ptr->index] = 1u;
        } else if (in->kind == NVMTL_AIR_SEM_INST_BR ||
                   in->kind == NVMTL_AIR_SEM_INST_CBR) {
            /* CFG terminators are validated by nv_cfg_order above. Their
             * block-index pseudo-operands are not value references. */
            continue;
        } else {
            const int call = in->kind == NVMTL_AIR_SEM_INST_CALL;
            if (call && !nv_sem_ctor_call_ok(sem, in))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_FUNCTION, NV_FUNC_CODE_INST_CALL, 0);
            const int legacy_ctor_kind =
                in->kind == NVMTL_AIR_SEM_INST_AND || in->kind == NVMTL_AIR_SEM_INST_LSHR ||
                in->kind == NVMTL_AIR_SEM_INST_ADD || in->kind == NVMTL_AIR_SEM_INST_SUB ||
                in->kind == NVMTL_AIR_SEM_INST_MUL ||
                (in->kind == NVMTL_AIR_SEM_INST_CAST &&
                 (in->opcode == NVMTL_AIR_SEM_CAST_TRUNC ||
                  in->opcode == NVMTL_AIR_SEM_CAST_ZEXT)) ||
                call;
            const int scalable_ctor_kind =
                in->kind == NVMTL_AIR_SEM_INST_CMP ||
                in->kind == NVMTL_AIR_SEM_INST_SELECT ||
                in->kind == NVMTL_AIR_SEM_INST_FBINOP ||
                in->kind == NVMTL_AIR_SEM_INST_UNOP ||
                in->kind == NVMTL_AIR_SEM_INST_PHI ||
                in->kind == NVMTL_AIR_SEM_INST_SHUFFLEVECTOR ||
                in->kind == NVMTL_AIR_SEM_INST_INSERTVALUE ||
                in->kind == NVMTL_AIR_SEM_INST_EXTRACTELT ||
                in->kind == NVMTL_AIR_SEM_INST_INSERTELT ||
                in->kind == NVMTL_AIR_SEM_INST_EXTRACTVALUE ||
                in->kind == NVMTL_AIR_SEM_INST_ALLOCA ||
                in->kind == NVMTL_AIR_SEM_INST_OR ||
                in->kind == NVMTL_AIR_SEM_INST_XOR ||
                in->kind == NVMTL_AIR_SEM_INST_SHL ||
                in->kind == NVMTL_AIR_SEM_INST_CAST ||
                in->kind == NVMTL_AIR_SEM_INST_ADD ||
                in->kind == NVMTL_AIR_SEM_INST_SUB ||
                in->kind == NVMTL_AIR_SEM_INST_MUL ||
                in->kind == NVMTL_AIR_SEM_INST_AND ||
                in->kind == NVMTL_AIR_SEM_INST_LSHR;
            if (!(legacy_ctor_kind ||
                  (sem->mod.scalable_cfg && scalable_ctor_kind)))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_FUNCTION, NV_FUNC_CODE_DECLAREBLOCKS, 0);
            if (in->kind == NVMTL_AIR_SEM_INST_PHI) {
                for (uint32_t j = 0u; j < in->operand_count; j++) {
                    nvmtl_air_sem_value_t pv;
                    uint32_t pb = 0u;
                    if (!nv_phi_get_arm(mod, in, j, &pv, &pb))
                        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                           NV_BLOCK_FUNCTION, NV_FUNC_CODE_DECLAREBLOCKS, 0);
                    if (!nv_sem_ctor_operand_ok(mod, &pv, ii))
                        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                           NV_BLOCK_FUNCTION, NV_FUNC_CODE_DECLAREBLOCKS, 0);
                }
                continue;
            }
            for (uint32_t j = call ? 1u : 0u; j < in->operand_count; j++) {
                const nvmtl_air_sem_value_t *op =
                    nullarc_sem_inst_operand(mod, in, j);
                if (!op)
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                       NV_BLOCK_FUNCTION, NV_FUNC_CODE_DECLAREBLOCKS, 0);
                if (op->kind == NVMTL_AIR_SEM_VALUE_NONE) continue;
                if (call) {
                    if (op->kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR)
                        continue;
                    const uint32_t gi = nv_sem_fc_gep_global(mod, op);
                    if (gi != NVMTL_AIR_SEM_NO_INDEX) {
                        if (!nv_sem_global_alias_ok(mod, gi, sem->strtab, sem->strtab_len))
                            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                               NV_BLOCK_FUNCTION, NV_FUNC_CODE_INST_CALL, 0);
                        loaded[gi] = 1u;
                        continue;
                    }
                }
                if (!nv_sem_ctor_operand_ok(mod, op, ii))
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                       NV_BLOCK_FUNCTION, NV_FUNC_CODE_DECLAREBLOCKS, 0);
            }
        }
    }
    const nvmtl_air_sem_function_t *entry = &mod->functions[mod->air_entry_function];
    for (uint32_t ii = 0u; ii < entry->inst_count; ii++) {
        const nvmtl_air_sem_inst_t *in = nv_sem_fn_inst(mod, entry, ii);
        if (in->kind != NVMTL_AIR_SEM_INST_LOAD ||
            in->operands[0].kind != NVMTL_AIR_SEM_VALUE_GLOBALVAR) continue;
        const uint32_t gi = in->operands[0].index;
        if (gi >= mod->global_count || in->flags != 0u ||
            (!mod->globals[gi].is_constant && !written[gi]) ||
            mod->globals[gi].externally_initialized || in->align != mod->globals[gi].alignment)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, NV_FUNC_CODE_INST_LOAD, 0);
    }
    uint8_t used[NVMTL_AIR_SEM_MAX_GLOBALS] = {0};
    _Static_assert(NVMTL_AIR_SEM_MAX_GLOBALS <= UINT8_MAX, "static global index must fit in one byte");
    mod->static_ctor_global = UINT8_MAX;
    mod->static_used_global = UINT8_MAX;
    for (uint32_t gi = 0u; gi < mod->global_count; gi++) {
        const nvmtl_air_sem_global_t *g = &mod->globals[gi];
        if (nv_sem_global_name_eq(sem, g, "llvm.global_ctors")) {
            if (mod->static_ctor_global != UINT8_MAX ||
                !nv_sem_ctor_registration_ok(sem, ctor, gi)) goto invalid;
            mod->static_ctor_global = gi;
        } else if (nv_sem_global_name_eq(sem, g, "llvm.compiler.used")) {
            if (mod->static_used_global != UINT8_MAX ||
                !nv_sem_static_used_ok(mod, g, written, used)) goto invalid;
            mod->static_used_global = gi;
        } else if (g->linkage == NVMTL_AIR_SEM_LINK_APPENDING) {
            goto invalid;
        }
        const nvmtl_air_sem_const_t *init = nv_sem_const_from_value(mod, g->initializer_value_id);
        if ((g->externally_initialized && !loaded[gi]) ||
            (init && init->kind == NVMTL_AIR_SEM_CONST_UNDEF && !loaded[gi] && !written[gi]))
            goto invalid;
    }
    if (mod->static_ctor_global == UINT8_MAX) goto invalid;
    {
        int fc_ok = nv_sem_static_fc_ok(mod, loaded);
        int meta_ok = nv_sem_static_resource_meta_ok(mod, used);
        if (sem->mod.scalable_cfg) {
            if (!fc_ok) fc_ok = nv_sem_static_fc_scalable_ok(mod, loaded);
            if (!meta_ok) meta_ok = nv_sem_static_resource_meta_scalable_ok(mod, used);
        }
        if (!fc_ok || !meta_ok)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
    }
    mod->has_static_init = 1u;
    return NVMTL_AIR_DECODE_OK;
invalid:
    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                       NV_BLOCK_MODULE, NV_MODULE_CODE_GLOBALVAR, 0);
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
    if (sem->vstoffset_seen && !sem->vst_block_seen)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_MODULE, NV_MODULE_CODE_VSTOFFSET, 0);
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
    if (mod->func_count == 0u) {
        if (mod->declaration_count != 0u && sem->body_count == 0u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                               NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION, 0);
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_FUNCTION, NV_FUNC_CODE_DECLAREBLOCKS, 0);
    }
    if (mod->func_count > NVMTL_AIR_SEM_MAX_FUNCTION_DEFS)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                           NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION, 0);
    if (mod->func_count == 1u) {
        if (!sem->func_defs[0].body_seen || sem->body_count != 1u)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_FUNCTION, NV_FUNC_CODE_DECLAREBLOCKS, 0);
    } else {
        /* Complete multi-definition binding: every definition owns exactly one
         * body bound in definition order. */
        for (uint32_t fi = 0; fi < mod->func_count; fi++) {
            if (!sem->func_defs[fi].body_seen)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                                   NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION,
                                   sem->func_defs[fi].bit_off);
        }
    }
    for (uint32_t fi = 0; fi < mod->func_count; fi++) {
        if (mod->functions[fi].section_id > mod->section_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION,
                               sem->func_defs[fi].bit_off);
    }
    if (!sem->strtab_seen || !sem->strtab)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_STRTAB, NV_STRTAB_CODE_BLOB, 0);
    for (uint32_t fi = 0; fi < mod->func_count; fi++) {
        const nv_func_def_t *df = &sem->func_defs[fi];
        nvmtl_air_sem_function_t *fn = &mod->functions[fi];
        if ((uint64_t)df->partition_offset > sem->strtab_len)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION,
                               df->bit_off);
        if ((uint64_t)df->name_offset + df->name_size > sem->strtab_len ||
            df->name_size == 0u ||
            df->name_size >= (sem->mod.scalable_cfg
                                  ? NVMTL_AIR_SEM_MAX_SCALABLE_NAME
                                  : NVMTL_AIR_SEM_MAX_NAME))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION,
                               df->bit_off);
        char *full_name = NULL;
        if (sem->mod.scalable_cfg) {
            if (!sem->mod.cfg_storage &&
                !nv_sem_ensure_cfg_storage(&sem->mod))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_NOMEM,
                                   NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION,
                                   df->bit_off);
            full_name = nv_cfg_priv(&sem->mod)->function_names[fi];
        }
        for (uint32_t i = 0; i < df->name_size; i++) {
            const uint8_t c = sem->strtab[df->name_offset + i];
            if (c == 0u || c < 0x21u || c > 0x7eu)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION,
                                   df->bit_off);
            if ((sem->flags & (NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                               NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS)) &&
                !nv_sem_name_char_ok(c, i == 0u))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION,
                                   df->bit_off);
            if (i + 1u < NVMTL_AIR_SEM_MAX_NAME) fn->name[i] = (char)c;
            if (full_name) full_name[i] = (char)c;
        }
        const uint32_t name_copy = df->name_size < NVMTL_AIR_SEM_MAX_NAME - 1u
            ? df->name_size : NVMTL_AIR_SEM_MAX_NAME - 1u;
        fn->name[name_copy] = 0;
        if (full_name) full_name[df->name_size] = 0;
    }
    for (uint32_t d = 0; d < sem->func_decl_count; d++) {
        const nv_func_decl_t *decl = &sem->func_decls[d];
        if ((uint64_t)decl->partition_offset > sem->strtab_len)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION,
                               decl->bit_off);
        if ((uint64_t)decl->name_offset + decl->name_size > sem->strtab_len ||
            decl->name_size == 0u ||
            decl->name_size >= (sem->mod.scalable_cfg
                                    ? NVMTL_AIR_SEM_MAX_SCALABLE_NAME
                                    : NVMTL_AIR_SEM_MAX_NAME))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION,
                               decl->bit_off);
        for (uint32_t i = 0; i < decl->name_size; i++) {
            const uint8_t c = sem->strtab[decl->name_offset + i];
            if (c == 0u || c < 0x21u || c > 0x7eu)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION,
                                   decl->bit_off);
            if ((sem->flags & (NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                               NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS)) &&
                !nv_sem_name_char_ok(c, i == 0u))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_MODULE, NV_MODULE_CODE_FUNCTION,
                                   decl->bit_off);
        }
        if (sem->texture_call_bit_offsets[d] != 0u) {
            const char *prefix = mod->types[decl->type_id].param_count == 9u
                ? "air.sample_texture_2d." : "air.write_texture_2d.";
            const size_t len = strlen(prefix);
            const char sample[] = "air.sample_texture_2d.v4f32";
            const char sample_3d[] = "air.sample_texture_3d.v4f32";
            const uint8_t *name = sem->strtab + decl->name_offset;
            const char sample_array[] = "air.sample_texture_1d_array.v4f32";
            const int name_2d = decl->name_size == sizeof(sample) - 1u &&
                memcmp(name, sample, sizeof(sample) - 1u) == 0;
            const int name_3d = decl->name_size == sizeof(sample_3d) - 1u &&
                memcmp(name, sample_3d, sizeof(sample_3d) - 1u) == 0;
            const int name_arr = decl->name_size == sizeof(sample_array) - 1u &&
                memcmp(name, sample_array, sizeof(sample_array) - 1u) == 0;
            if ((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT) ?
                (sem->named_stage != NVMTL_AIR_SEM_STAGE_FRAGMENT ||
                 (mod->types[decl->type_id].param_count == 10u ?
                  !name_arr : !(name_2d || name_3d))) :
                (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FRAGMENT_SAMPLE) ?
                (sem->named_stage != NVMTL_AIR_SEM_STAGE_FRAGMENT ||
                 !name_2d) :
                (decl->name_size <= len || memcmp(name, prefix, len) != 0))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_FUNCTION, NV_FUNC_CODE_INST_CALL,
                                   sem->texture_call_bit_offsets[d]);
        }
        if (sem->relaxed_call_bit_offsets[d] != 0u) {
            /* Track G20-A: a declaration call admitted with structural-only
             * attributes under SCALABLE_CFG must resolve to an AIR or LLVM
             * intrinsic declaration; any other callee stays fail-closed. */
            const uint8_t *nm = sem->strtab + decl->name_offset;
            const int air_intrinsic =
                (decl->name_size > 4u && memcmp(nm, "air.", 4u) == 0) ||
                (decl->name_size > 5u && memcmp(nm, "llvm.", 5u) == 0);
            if (!air_intrinsic)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_FUNCTION, NV_FUNC_CODE_INST_CALL,
                                   sem->relaxed_call_bit_offsets[d]);
        }
        /* Store known AIR intrinsic declaration names in the unused tail of
         * mod->sections[]? No — keep mod ABI untouched; record in (*nv_sem_mod_value(mod, vid)).index
         * as a small built-in tag? No, index must stay NO_INDEX for declarations!
         * Instead, match exact known AIR intrinsic names via a tiny thread-local
         * cache keyed on (mod pointer, value_id) or resolve air.convert.* directly
         * from the declaration's signature in nv_tb_inst_line! */
    }
    for (uint32_t i = 0; i < mod->global_count; i++) {
        nvmtl_air_sem_global_t *g = &mod->globals[i];
        if (g->section_id > mod->section_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, NV_MODULE_CODE_GLOBALVAR, 0);
        if ((uint64_t)g->name_offset + g->name_size > sem->strtab_len)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, NV_MODULE_CODE_GLOBALVAR, 0);
        if (g->name_table_end > sem->strtab_len)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, NV_MODULE_CODE_GLOBALVAR, 0);
        if ((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_FRAGMENT_SAMPLE) &&
            g->linkage == NVMTL_AIR_SEM_LINK_APPENDING) {
            const char name[] = "llvm.global_ctors";
            if (g->name_size != sizeof name - 1u ||
                memcmp(sem->strtab + g->name_offset, name, sizeof name - 1u) != 0)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_MODULE, NV_MODULE_CODE_GLOBALVAR, 0);
        }
        if (!g->has_initializer) continue;
        if (g->initializer_value_id >= mod->value_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, NV_MODULE_CODE_GLOBALVAR, 0);
        const nvmtl_air_sem_value_t *v =
            nv_sem_mod_value(mod, g->initializer_value_id);
        if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
            v->index >= mod->const_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, NV_MODULE_CODE_GLOBALVAR, 0);
        const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, v->index);
        if (c->type_id != g->type_id)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, NV_MODULE_CODE_GLOBALVAR, 0);
        if (!c->executable &&
            !((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT) &&
              (nv_sem_static_storage_ok(mod, g, 1) || nv_sem_static_storage_ok(mod, g, 0) ||
               nv_sem_global_name_eq(sem, g, "llvm.global_ctors") ||
               nv_sem_global_name_eq(sem, g, "llvm.compiler.used"))))
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, NV_MODULE_CODE_GLOBALVAR, 0);
        g->initializer_const_index = v->index;
    }
    for (uint32_t i = 0; i < mod->md_count; i++) {
        nvmtl_air_sem_md_t *m = &mod->metadata[i];
        if (m->kind == NVMTL_AIR_SEM_MD_NODE) {
            for (uint32_t j = 0; j < m->operand_count; j++) {
                int32_t opidx = -1;
                if (!nv_sem_md_operand_at(mod, m, j, &opidx) ||
                    (opidx >= 0 && (uint32_t)opidx >= mod->md_count))
                    return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                       NV_BLOCK_METADATA,
                                       nv_sem_md_entry_record_code(sem, i), 0);
            }
        } else if (m->kind == NVMTL_AIR_SEM_MD_VALUE) {
            if (m->value_id >= mod->value_count)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_METADATA, NV_MD_CODE_VALUE, 0);
        }
    }
    for (uint32_t i = 0; i < mod->md_attachment_count; i++) {
        const nvmtl_air_sem_md_attachment_t *at = &mod->md_attachments[i];
        if (at->kind_id >= mod->metadata_kind_count ||
            at->metadata_index >= mod->md_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA_ATTACHMENT,
                               NV_MD_CODE_ATTACHMENT, 0);
    }
    /* Item 376 (ported from Item 370 via Item 373): every named metadata
     * binding must have an in-range, non-empty ref list whose 0-based metadata
     * indices all name metadata NODE entries (strings, values and
     * distinct/unknown kinds are wrong-domain refs). */
    if (mod->md_named_count == 0u ||
        mod->md_named_count > NVMTL_AIR_SEM_MAX_MD_NAMED ||
        mod->md_named_ref_count > NVMTL_AIR_SEM_MAX_MD_NAMED_REFS)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
    for (uint32_t i = 0; i < mod->md_named_count; i++) {
        const nvmtl_air_sem_md_named_t *b = &mod->md_named[i];
        if (b->name[0] == 0 || b->ref_count == 0u ||
            (uint64_t)b->ref_offset + b->ref_count > mod->md_named_ref_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
        for (uint32_t j = 0; j < b->ref_count; j++) {
            const uint32_t idx = mod->md_named_refs[b->ref_offset + j];
            if (idx >= mod->md_count ||
                mod->metadata[idx].kind != NVMTL_AIR_SEM_MD_NODE)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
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
        (*nv_sem_mod_value(mod, fnv->value_id)).kind != NVMTL_AIR_SEM_VALUE_FUNCTION)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
    const uint32_t entry_func = (*nv_sem_mod_value(mod, fnv->value_id)).index;
    if (entry_func == NVMTL_AIR_SEM_NO_INDEX || entry_func >= mod->func_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
    const nvmtl_air_sem_function_t *efn = &mod->functions[entry_func];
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
    if (inputs->operand_count != efn->param_count)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
    for (uint32_t i = 0; i < inputs->operand_count; i++) {
        int32_t opidx = -1;
        if (!nv_sem_md_operand_at(mod, inputs, i, &opidx) ||
            opidx < 0 || (uint32_t)opidx >= mod->md_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
        const nvmtl_air_sem_md_t *arg = &mod->metadata[(uint32_t)opidx];
        int32_t arg0 = -1;
        if (arg->kind != NVMTL_AIR_SEM_MD_NODE || arg->operand_count < 1u ||
            !nv_sem_md_operand_at(mod, arg, 0u, &arg0) || arg0 < 0 ||
            (uint32_t)arg0 >= mod->md_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
        const nvmtl_air_sem_md_t *idxmd = &mod->metadata[(uint32_t)arg0];
        if (idxmd->kind != NVMTL_AIR_SEM_MD_VALUE ||
            idxmd->value_id >= mod->value_count ||
            (*nv_sem_mod_value(mod, idxmd->value_id)).kind != NVMTL_AIR_SEM_VALUE_CONSTANT)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
        const uint32_t cidx = (*nv_sem_mod_value(mod, idxmd->value_id)).index;
        if (cidx >= mod->const_count ||
            (*nv_sem_const_at(mod, cidx)).type_id >= mod->type_count)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
        const nvmtl_air_sem_const_t *idxconst = nv_sem_const_at(mod, cidx);
        const nvmtl_air_sem_type_t *idxty = &mod->types[idxconst->type_id];
        /* Item 380/383: the integer zero of an integer type may be encoded
         * either as CST_CODE_INTEGER (record 4) or as CST_CODE_NULL (record
         * 2). Both are the executable zero value of that integer type (the
         * constant text emitter renders NULL i32 as "0"); CST_CODE_NULL is
         * accepted only for the exact integer zero and never for pointer/
         * non-integer types, non-zero indices or non-executable constants. */
        const int idxconst_is_zero =
            (idxconst->kind == NVMTL_AIR_SEM_CONST_NULL);
        if (idxty->kind != NVMTL_AIR_SEM_TYPE_INTEGER ||
            !idxconst->executable ||
            (idxconst->kind != NVMTL_AIR_SEM_CONST_INTEGER &&
             !idxconst_is_zero) ||
            (idxconst_is_zero ? 0 : idxconst->signed_value) != (int64_t)i)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0);
    }
    mod->air_entry_node = sem->named_ref;
    mod->air_outputs_node = out_md;
    mod->air_inputs_node = in_md;
    mod->air_entry_function = entry_func;
    if (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_TEX_CALL) {
        const nvmtl_air_sem_function_t *fn = &mod->functions[entry_func];
        for (uint32_t ii = 0u; ii < fn->inst_count; ii++) {
            const nvmtl_air_sem_inst_t *in = nv_sem_fn_inst(mod, fn, ii);
            if (in->kind != NVMTL_AIR_SEM_INST_CALL || in->opcode != 1u)
                continue;
            uint32_t root = 0u;
            if (in->operand_count < 2u ||
                !nv_sem_pointer_root_arg(mod, fn, &in->operands[1], 0u, &root) ||
                mod->air_inputs_node == NVMTL_AIR_SEM_NO_INDEX)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0u);
            int writable = 0;
            for (uint32_t di = 0u; di < inputs->operand_count; di++) {
                int32_t desc_idx = -1;
                if (!nv_sem_md_operand_at(mod, inputs, di, &desc_idx) ||
                    desc_idx < 0 || (uint32_t)desc_idx >= mod->md_count)
                    continue;
                const nvmtl_air_sem_md_t *desc = &mod->metadata[(uint32_t)desc_idx];
                if (desc->kind != NVMTL_AIR_SEM_MD_NODE || desc->operand_count < 1u)
                    continue;
                int32_t idx = -1;
                if (!nv_sem_md_operand_at(mod, desc, 0u, &idx)) continue;
                int32_t arg_index = -1;
                if (!nv_sem_md_i32(mod, idx, &arg_index) || arg_index != (int32_t)root)
                    continue;
                int has_resource = 0, has_write = 0;
                for (uint32_t oi = 1u; oi < desc->operand_count; oi++) {
                    int32_t md_idx = -1;
                    if (!nv_sem_md_operand_at(mod, desc, oi, &md_idx)) continue;
                    has_resource |= nv_sem_md_str_eq(mod, md_idx, "air.texture") ||
                                    nv_sem_md_str_eq(mod, md_idx, "air.buffer");
                    has_write |= nv_sem_md_str_eq(mod, md_idx, "air.write") ||
                                 nv_sem_md_str_eq(mod, md_idx, "air.read_write");
                }
                writable = has_resource && has_write;
                break;
            }
            if (!writable)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_METADATA, NV_MD_CODE_NAMED_NODE, 0u);
        }
    }
    /* Publish roots resolved above before validators consume module fields. */
    mod->air_entry_node = sem->named_ref;
    mod->air_entry_function = entry_func;
    mod->air_outputs_node = out_md;
    mod->air_inputs_node = in_md;
    if (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS) {
        const int vrc = nv_sem_validate_buffer_meta(s, inputs, outputs);
        if (vrc)
            return nv_sem_fail(s, vrc, NV_BLOCK_METADATA,
                               NV_MD_CODE_NAMED_NODE, 0);
    }
    mod->air_stage = sem->named_stage;
    memcpy(mod->air_entry_name, sem->stage_entry_name, sizeof mod->air_entry_name);
    if (sem->flags & NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT) {
        const int rc = nv_sem_validate_static_init(s);
        if (rc) return rc;
    }
    if ((sem->flags & NVMTL_AIR_SEMANTIC_FLAG_TEX_CALL) &&
        sem->texture_call_bit_offsets[0] != 0u) {
        const nvmtl_air_sem_function_t *fn = &mod->functions[entry_func];
        for (uint32_t ii = 0u; ii < fn->inst_count; ii++) {
            const nvmtl_air_sem_inst_t *in = nv_sem_fn_inst(mod, fn, ii);
            if (in->kind != NVMTL_AIR_SEM_INST_CALL ||
                (in->opcode != 1u && in->opcode != 2u))
                continue;
            const uint32_t di = nv_sem_find_decl_by_value(sem, in->operands[0].index);
            if (di >= sem->func_decl_count || sem->texture_call_bit_offsets[di] == 0u)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_FUNCTION, NV_FUNC_CODE_INST_CALL, 0u);
            const nv_func_decl_t *decl = &sem->func_decls[di];
            const char *prefix = in->opcode == 2u
                ? "air.sample_texture_2d." : "air.write_texture_2d.";
            const size_t len = strlen(prefix);
            if (decl->name_size <= len ||
                memcmp(sem->strtab + decl->name_offset, prefix, len) != 0)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                   NV_BLOCK_FUNCTION, NV_FUNC_CODE_INST_CALL,
                                   sem->texture_call_bit_offsets[di]);
        }
    }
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
            if (s->sem && !nv_sem_block_allowed(s->sem, ctx->block_id, hdr.block_id)) {
                nv_set_err(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK,
                           hdr.block_id, UINT32_MAX, UINT32_MAX, id_bit);
                return NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK;
            }
            nv_ctx_t *child = &s->stack[s->depth++];
            memset(child, 0, sizeof *child);
            child->block_id = hdr.block_id;
            child->abbrev_width = hdr.abbrev_width;
            child->block_start_bit = id_bit;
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
        uint64_t end = offset + size;
        uint64_t pad = (uint64_t)air_size - end;
        if (pad != 0u) {
            if (pad >= 16u || ((uint64_t)air_size % 16u) != 0u) {
                nv_set_err(s, NVMTL_AIR_DECODE_ERR_TRAILING_DATA,
                           NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID, UINT32_MAX, UINT32_MAX, r.bit);
                return NVMTL_AIR_DECODE_ERR_TRAILING_DATA;
            }
            for (uint64_t i = end; i < (uint64_t)air_size; i++) {
                if (air[i] != 0u) {
                    nv_set_err(s, NVMTL_AIR_DECODE_ERR_TRAILING_DATA,
                               NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID, UINT32_MAX, UINT32_MAX, r.bit);
                    return NVMTL_AIR_DECODE_ERR_TRAILING_DATA;
                }
            }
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
        /* Exclude validated file-alignment padding from bitstream traversal. */
        s->air_size = (size_t)end;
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

    nv_reader_t r = { air, s->air_size, info->stream_offset * 8u };
    nv_ctx_t *top = &s->stack[0];
    memset(top, 0, sizeof *top);
    top->block_id = NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID;
    top->abbrev_width = 2u;
    top->block_end_bit = s->air_size * 8u;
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

static int nv_tb_is_scalable_vertex_output(const nvmtl_air_sem_module_t *mod,
                                           uint32_t tid)
{
    return mod->scalable_cfg && mod->air_stage == NVMTL_AIR_SEM_STAGE_VERTEX &&
           mod->air_entry_function < mod->func_count &&
           mod->functions[mod->air_entry_function].ret_type == tid &&
           nv_sem_type_is_packed_vertex_output(mod, tid);
}

/* Track G20-D2: real QuartzCore compositor fragments return a packed struct of
 * 1..8 <4 x float> render targets (MRT0..7). The canonical text prints it as
 * `<{ <4 x float>, ... }>` so the graphics return path exports each field to
 * its render target. */
static int nv_tb_is_scalable_fragment_output(const nvmtl_air_sem_module_t *mod,
                                             uint32_t tid)
{
    if (!mod->scalable_cfg || mod->air_stage != NVMTL_AIR_SEM_STAGE_FRAGMENT ||
        mod->air_entry_function >= mod->func_count ||
        mod->functions[mod->air_entry_function].ret_type != tid ||
        tid >= mod->type_count)
        return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    if (t->kind != NVMTL_AIR_SEM_TYPE_STRUCT || !t->is_packed || t->is_named ||
        t->field_count == 0u || t->field_count > 8u)
        return 0;
    for (uint32_t i = 0u; i < t->field_count; i++)
        if (!nv_sem_type_is_vec4f32(mod, t->field_types[i])) return 0;
    return 1;
}

static int nv_tb_is_scalable_output(const nvmtl_air_sem_module_t *mod, uint32_t tid)
{
    return nv_tb_is_scalable_vertex_output(mod, tid) ||
           nv_tb_is_scalable_fragment_output(mod, tid);
}

/* Track G20-D2: walk a bounded insertvalue/extractvalue aggregate index path
 * through struct fields, array elements and vector lanes. */
static int nv_tb_agg_path(const nvmtl_air_sem_module_t *mod, uint32_t tid,
                          const uint32_t *indices, uint32_t n, uint32_t *leaf)
{
    uint32_t cur = tid;
    for (uint32_t k = 0u; k < n; k++) {
        if (cur >= mod->type_count) return 0;
        const nvmtl_air_sem_type_t *t = &mod->types[cur];
        const uint32_t idx = indices[k];
        if (t->kind == NVMTL_AIR_SEM_TYPE_STRUCT) {
            if (idx >= t->field_count) return 0;
            cur = t->field_types[idx];
        } else if (t->kind == NVMTL_AIR_SEM_TYPE_ARRAY) {
            if ((uint64_t)idx >= t->array_len) return 0;
            cur = t->elem_type;
        } else if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
            if (idx >= t->elem_count) return 0;
            cur = t->elem_type;
        } else {
            return 0;
        }
    }
    if (leaf) *leaf = cur;
    return 1;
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
    case NVMTL_AIR_SEM_TYPE_HALF:
        if (t->float_bits != 16u) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "half");
        return NVMTL_AIR_DECODE_OK;
    case NVMTL_AIR_SEM_TYPE_VECTOR: {
        if (t->elem_count == 0u || t->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (t->elem_type >= mod->type_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const nvmtl_air_sem_type_t *et = &mod->types[t->elem_type];
        if (et->kind != NVMTL_AIR_SEM_TYPE_FLOAT &&
            et->kind != NVMTL_AIR_SEM_TYPE_HALF &&
            et->kind != NVMTL_AIR_SEM_TYPE_INTEGER)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_printf(tb, "<%u x ", t->elem_count);
        int rc = nv_tb_type(tb, mod, t->elem_type);
        if (rc) return rc;
        nv_tb_putc(tb, '>');
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_TYPE_STRUCT: {
        /* Bounded anonymous shader aggregates used by the native graphics path. */
        if (nv_sem_type_is_struct2vec4f32(mod, tid) || nv_sem_type_is_packed_varyings(mod, tid) ||
            nv_tb_is_scalable_vertex_output(mod, tid) ||
            nv_tb_is_scalable_fragment_output(mod, tid)) {
            nv_tb_puts(tb, "<{ ");
            for (uint32_t i = 0; i < t->field_count; i++) {
                if (i) nv_tb_puts(tb, ", ");
                if (nv_tb_type(tb, mod, t->field_types[i]))
                    return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            }
            nv_tb_puts(tb, " }>");
            return NVMTL_AIR_DECODE_OK;
        }
        /* Track G20-D2: bounded anonymous aggregates in scalable compositor
         * modules (call-return structs, packed config arrays, etc.). */
        if (mod->scalable_cfg && !t->is_named && t->field_count > 0u &&
            t->field_count <= NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS) {
            nv_tb_puts(tb, t->is_packed ? "<{ " : "{ ");
            for (uint32_t i = 0u; i < t->field_count; i++) {
                if (i) nv_tb_puts(tb, ", ");
                if (nv_tb_type(tb, mod, t->field_types[i]))
                    return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            }
            nv_tb_puts(tb, t->is_packed ? " }>" : " }");
            return NVMTL_AIR_DECODE_OK;
        }
        if (t->is_packed && t->field_count > 0u && t->field_count <= 2u && !t->is_named) {
            nv_tb_puts(tb, "<{ ");
            for (uint32_t i = 0u; i < t->field_count; i++) {
                const uint32_t ftid = t->field_types[i];
                if (ftid >= mod->type_count) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                const nvmtl_air_sem_type_t *ft = &mod->types[ftid];
                const int is_vec4_half = (ft->kind == NVMTL_AIR_SEM_TYPE_VECTOR &&
                                          ft->elem_count == 4u &&
                                          ft->elem_type < mod->type_count &&
                                          mod->types[ft->elem_type].kind == NVMTL_AIR_SEM_TYPE_HALF &&
                                          mod->types[ft->elem_type].float_bits == 16u);
                if (ft->kind != NVMTL_AIR_SEM_TYPE_FLOAT &&
                    ft->kind != NVMTL_AIR_SEM_TYPE_HALF &&
                    !nv_sem_type_is_vec4f32(mod, ftid) &&
                    !is_vec4_half)
                    return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                if (i) nv_tb_puts(tb, ", ");
                if (nv_tb_type(tb, mod, ftid)) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            }
            nv_tb_puts(tb, " }>");
            return NVMTL_AIR_DECODE_OK;
        }
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    }
    case NVMTL_AIR_SEM_TYPE_ARRAY: {
        if (t->array_len == 0u || t->array_len > NVMTL_AIR_SEM_MAX_ARRAY_ELEMENTS ||
            t->elem_type >= mod->type_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const nvmtl_air_sem_type_t *et = &mod->types[t->elem_type];
        if (mod->scalable_cfg) {
            nv_tb_printf(tb, "[%llu x ", (unsigned long long)t->array_len);
            int rc = nv_tb_type(tb, mod, t->elem_type);
            if (rc) return rc;
            nv_tb_putc(tb, ']');
            return NVMTL_AIR_DECODE_OK;
        }
        if (t->array_len > NVMTL_AIR_SEM_MAX_VEC_LANES)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (!(et->kind == NVMTL_AIR_SEM_TYPE_INTEGER && et->int_bits == 32u) &&
            et->kind != NVMTL_AIR_SEM_TYPE_VECTOR)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_printf(tb, "[%llu x ", (unsigned long long)t->array_len);
        int rc = nv_tb_type(tb, mod, t->elem_type);
        if (rc) return rc;
        nv_tb_putc(tb, ']');
        return NVMTL_AIR_DECODE_OK;
    }
    default:
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    }
}

/* GEP source aggregates refer to earlier types in the bitcode type table. */
static int nv_tb_gep_type(nv_text_t *tb, const nvmtl_air_sem_module_t *mod,
                          uint32_t tid)
{
    if (tb->overflow) return NVMTL_AIR_DECODE_OK;
    if (tid >= mod->type_count) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    if (t->kind == NVMTL_AIR_SEM_TYPE_ARRAY) {
        if (t->elem_type >= tid || t->array_len > NVMTL_AIR_SEM_MAX_ARRAY_ELEMENTS)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_printf(tb, "[%llu x ", (unsigned long long)t->array_len);
        int rc = nv_tb_gep_type(tb, mod, t->elem_type);
        if (rc) return rc;
        nv_tb_putc(tb, ']');
        return NVMTL_AIR_DECODE_OK;
    }
    if (!nv_sem_type_kind_is_value(t->kind))
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    if (t->kind != NVMTL_AIR_SEM_TYPE_STRUCT) return nv_tb_type(tb, mod, tid);
    /* GEP source types may be identified LLVM structs. The decoder keeps the
     * bounded body and field types but not the source-level identified name,
     * so print the equivalent literal aggregate type here. */
    if (t->is_named > 1u || t->is_packed > 1u ||
        t->field_count > NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    nv_tb_puts(tb, t->is_packed ? "<{ " : "{ ");
    for (uint32_t i = 0u; i < t->field_count; i++) {
        if (t->field_types[i] >= tid) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (i) nv_tb_puts(tb, ", ");
        int rc = nv_tb_gep_type(tb, mod, t->field_types[i]);
        if (rc) return rc;
    }
    nv_tb_puts(tb, t->is_packed ? " }>" : " }");
    return NVMTL_AIR_DECODE_OK;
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

static int nv_tb_half_scalar(nv_text_t *tb, const nvmtl_air_sem_module_t *mod,
                             uint32_t type_id, uint64_t bits)
{
    if (type_id >= mod->type_count) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_type_t *t = &mod->types[type_id];
    if (t->kind != NVMTL_AIR_SEM_TYPE_HALF || t->float_bits != 16u)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    int rc = nv_tb_type(tb, mod, type_id);
    if (rc) return rc;
    nv_tb_printf(tb, " 0xH%04X", (unsigned)(bits & 0xFFFFu));
    return NVMTL_AIR_DECODE_OK;
}

static int nv_tb_const_vector_body(nv_text_t *tb,
                                   const nvmtl_air_sem_module_t *mod,
                                   const nvmtl_air_sem_const_t *c,
                                   int allow_non_exec_lanes)
{
    if (c->type_id >= mod->type_count) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_type_t *t = &mod->types[c->type_id];
    if (t->kind != NVMTL_AIR_SEM_TYPE_VECTOR ||
        c->elem_type != t->elem_type || c->elem_count != t->elem_count ||
        c->elem_count == 0u || c->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES ||
        t->elem_type >= mod->type_count)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_type_t *et = &mod->types[t->elem_type];
    nv_tb_putc(tb, '<');
    for (uint32_t i = 0; i < c->elem_count; i++) {
        if (i) nv_tb_puts(tb, ", ");
        int rc;
        const uint32_t non_exec_tag = (!c->executable)
            ? (uint32_t)((c->bits >> (i * 2u)) & 3u) : 0u;
        if (non_exec_tag != 0u) {
            if (!allow_non_exec_lanes) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            rc = nv_tb_type(tb, mod, t->elem_type);
            if (rc) return rc;
            nv_tb_puts(tb, non_exec_tag == 1u ? " undef" : " poison");
        } else if (et->kind == NVMTL_AIR_SEM_TYPE_FLOAT) {
            rc = nv_tb_float_scalar(tb, mod, t->elem_type, c->elem_bits[i]);
        } else if (et->kind == NVMTL_AIR_SEM_TYPE_HALF) {
            rc = nv_tb_half_scalar(tb, mod, t->elem_type, c->elem_bits[i]);
        } else {
            rc = nv_tb_int_scalar(tb, mod, t->elem_type, c->elem_bits[i]);
        }
        if (rc) return rc;
    }
    nv_tb_putc(tb, '>');
    return NVMTL_AIR_DECODE_OK;
}

static int nv_tb_const(nv_text_t *tb, const nvmtl_air_sem_module_t *mod,
                       const nvmtl_air_sem_const_t *c)
{
    if (c->type_id >= mod->type_count) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_type_t *t = &mod->types[c->type_id];
    if (c->kind == NVMTL_AIR_SEM_CONST_UNDEF) {
        if (!nv_sem_type_is_struct2vec4f32(mod, c->type_id) &&
            !nv_tb_is_scalable_output(mod, c->type_id) &&
            !(mod->scalable_cfg && t->kind == NVMTL_AIR_SEM_TYPE_VECTOR) &&
            !(mod->scalable_cfg && t->kind == NVMTL_AIR_SEM_TYPE_ARRAY) &&
            !(mod->scalable_cfg && t->kind == NVMTL_AIR_SEM_TYPE_STRUCT))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        int rc = nv_tb_type(tb, mod, c->type_id);
        if (rc) return rc;
        nv_tb_puts(tb, " undef");
        return NVMTL_AIR_DECODE_OK;
    }
    if (!c->executable) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    if (c->kind == NVMTL_AIR_SEM_CONST_NULL) {
        if (t->kind == NVMTL_AIR_SEM_TYPE_STRUCT && !t->is_named &&
            t->is_packed && t->field_count > 0u && t->field_count <= 2u &&
            c->bits == 0u) {
            int rc = nv_tb_type(tb, mod, c->type_id);
            if (rc) return rc;
            nv_tb_puts(tb, " zeroinitializer");
            return NVMTL_AIR_DECODE_OK;
        }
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
        if (t->kind == NVMTL_AIR_SEM_TYPE_FLOAT) {
            /* Item 387: canonical exact spelling of scalar f32 +0.0; the
             * negative zero 0x80000000 only exists as CONST_FLOAT. */
            if (t->float_bits != 32u || c->bit_width != 32u || c->bits != 0u)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            return nv_tb_float_scalar(tb, mod, c->type_id, 0u);
        }
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    }
    if (c->kind == NVMTL_AIR_SEM_CONST_FLOAT) {
        if (t->kind != NVMTL_AIR_SEM_TYPE_FLOAT || c->bit_width != 32u)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        return nv_tb_float_scalar(tb, mod, c->type_id, c->bits);
    }
    if (c->kind == NVMTL_AIR_SEM_CONST_VECTOR) {
        int rc = nv_tb_type(tb, mod, c->type_id);
        if (rc) return rc;
        nv_tb_putc(tb, ' ');
        return nv_tb_const_vector_body(tb, mod, c, 0);
    }
    if (c->kind == NVMTL_AIR_SEM_CONST_DATA) {
        if (t->kind != NVMTL_AIR_SEM_TYPE_ARRAY ||
            c->elem_type != t->elem_type ||
            (uint64_t)c->elem_count != t->array_len ||
            c->elem_count == 0u || c->elem_count > NVMTL_AIR_SEM_MAX_CONST_ELEMENTS ||
            t->elem_type >= mod->type_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const nvmtl_air_sem_type_t *et = &mod->types[t->elem_type];
        const int int_elem = et->kind == NVMTL_AIR_SEM_TYPE_INTEGER && et->int_bits >= 1u &&
                             et->int_bits <= 64u;
        const int f32_elem = et->kind == NVMTL_AIR_SEM_TYPE_FLOAT && et->float_bits == 32u;
        const int f16_elem = et->kind == NVMTL_AIR_SEM_TYPE_HALF && et->float_bits == 16u;
        if (!int_elem && !f32_elem && !f16_elem)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        int rc = nv_tb_type(tb, mod, c->type_id);
        if (rc) return rc;
        nv_tb_puts(tb, " [");
        for (uint32_t i = 0; i < c->elem_count; i++) {
            if (i) nv_tb_puts(tb, ", ");
            if (f32_elem) rc = nv_tb_float_scalar(tb, mod, t->elem_type, c->elem_bits[i]);
            else if (f16_elem) rc = nv_tb_half_scalar(tb, mod, t->elem_type, c->elem_bits[i]);
            else rc = nv_tb_int_scalar(tb, mod, t->elem_type, c->elem_bits[i]);
            if (rc) return rc;
        }
        nv_tb_putc(tb, ']');
        return NVMTL_AIR_DECODE_OK;
    }
    if (c->kind == NVMTL_AIR_SEM_CONST_AGGREGATE) {
        /* Track G20-D1: constant-matrix globals are [N x <4 x float>] arrays
         * initialized with vector constants. */
        if (t->kind != NVMTL_AIR_SEM_TYPE_ARRAY || c->elem_count != t->array_len ||
            c->elem_count == 0u || c->elem_count > NVMTL_AIR_SEM_MAX_VEC_LANES)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        for (uint32_t i = 0u; i < c->elem_count; i++) {
            const nvmtl_air_sem_const_t *ec = nv_sem_const_from_value(mod, c->elem_bits[i]);
            if (!ec || ec->type_id != t->elem_type)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        }
        int rc = nv_tb_type(tb, mod, c->type_id);
        if (rc) return rc;
        nv_tb_puts(tb, " [");
        for (uint32_t i = 0u; i < c->elem_count; i++) {
            if (i) nv_tb_puts(tb, ", ");
            const nvmtl_air_sem_const_t *ec = nv_sem_const_from_value(mod, c->elem_bits[i]);
            rc = nv_tb_const(tb, mod, ec);
            if (rc) return rc;
        }
        nv_tb_putc(tb, ']');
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
        const nvmtl_air_sem_value_t *v = nv_sem_mod_value(mod, m->value_id);
        if (v->kind == NVMTL_AIR_SEM_VALUE_FUNCTION) {
            if (v->index >= mod->func_count)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            nv_tb_puts(tb, "ptr @");
            nv_tb_puts(tb, mod->functions[v->index].name);
            return NVMTL_AIR_DECODE_OK;
        }
        if (mod->has_static_init && v->kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR) {
            const uint32_t gi = nv_sem_static_md_global(mod, op);
            if (gi >= mod->global_count) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            nv_tb_printf(tb, "ptr addrspace(2) @g%u", mod->globals[gi].value_id);
            return NVMTL_AIR_DECODE_OK;
        }
        if (v->kind == NVMTL_AIR_SEM_VALUE_CONSTANT) {
            if (v->index >= mod->const_count)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            return nv_tb_const(tb, mod, nv_sem_const_at(mod, v->index));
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

static const nvmtl_air_sem_value_t *nv_tb_static_global_bitcast(
    const nvmtl_air_sem_module_t *mod, const nvmtl_air_sem_const_t *c)
{
    if (!mod->has_static_init || c->kind != NVMTL_AIR_SEM_CONST_CAST ||
        c->cast_opcode != NV_CAST_WIRE_BITCAST || c->source_value_id >= mod->value_count ||
        c->source_type_id >= mod->type_count || c->type_id >= mod->type_count)
        return NULL;
    const nvmtl_air_sem_type_t *src = &mod->types[c->source_type_id];
    const nvmtl_air_sem_type_t *dst = &mod->types[c->type_id];
    if (src->kind != NVMTL_AIR_SEM_TYPE_POINTER || src->addrspace != 2u ||
        dst->kind != NVMTL_AIR_SEM_TYPE_POINTER || dst->addrspace != 2u)
        return NULL;
    return nv_sem_mod_value(mod, c->source_value_id);
}

/* Track G20-D1: emit a decoded constant GEP expression. Only the byte offset
 * and final pointee type are stored by the constants decoder; the index path
 * is reconstructed from the source type layout so the text front end computes
 * the same constant-global address. */
static int nv_tb_gep_index_path(const nvmtl_air_sem_module_t *mod, uint32_t tid,
                                uint64_t off, uint32_t want_tid,
                                uint64_t *indices, uint32_t *count, uint32_t max)
{
    if (tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    if (off == 0u && tid == want_tid) return 1;
    if (t->kind == NVMTL_AIR_SEM_TYPE_STRUCT) {
        uint64_t cur = 0u;
        for (uint32_t i = 0u; i < t->field_count && i < NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS; i++) {
            const uint32_t ftid = t->field_types[i];
            uint32_t anc[NV_DCONST_MAX_GEP_DEPTH];
            nv_gep_layout_t fl;
            if (nv_gep_layout_rec(mod->types, mod->type_count, ftid, 0u, anc, &fl) !=
                    NVMTL_AIR_DECODE_OK ||
                (!t->is_packed && nv_gep_align_up(cur, fl.align, &cur) != NVMTL_AIR_DECODE_OK))
                return 0;
            if (cur <= off && off - cur < fl.size) {
                if (*count >= max) return 0;
                indices[(*count)++] = i;
                return nv_tb_gep_index_path(mod, ftid, off - cur, want_tid, indices, count, max);
            }
            if (nv_gep_checked_add(cur, fl.size, &cur) != NVMTL_AIR_DECODE_OK) return 0;
        }
        return 0;
    }
    if (t->kind == NVMTL_AIR_SEM_TYPE_ARRAY || t->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
        const uint32_t etid = t->elem_type;
        uint32_t anc[NV_DCONST_MAX_GEP_DEPTH];
        nv_gep_layout_t el;
        if (nv_gep_layout_rec(mod->types, mod->type_count, etid, 0u, anc, &el) !=
                NVMTL_AIR_DECODE_OK || el.size == 0u || off % el.size != 0u)
            return 0;
        const uint64_t idx = off / el.size;
        const uint64_t len = t->kind == NVMTL_AIR_SEM_TYPE_ARRAY ? t->array_len
                                                                : (uint64_t)t->elem_count;
        if (idx >= len || *count >= max) return 0;
        indices[(*count)++] = idx;
        return nv_tb_gep_index_path(mod, etid, 0u, want_tid, indices, count, max);
    }
    return 0;
}

static int nv_tb_const_gep(nv_text_t *tb, const nvmtl_air_sem_module_t *mod,
                           const nvmtl_air_sem_const_t *c)
{
    if (c->gep_source_type_id >= mod->type_count ||
        c->gep_pointee_type_id >= mod->type_count ||
        c->gep_base_value_id >= mod->value_count ||
        c->type_id >= mod->type_count ||
        mod->types[c->type_id].kind != NVMTL_AIR_SEM_TYPE_POINTER)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_value_t *base = nv_sem_mod_value(mod, c->gep_base_value_id);
    if (!base || base->kind != NVMTL_AIR_SEM_VALUE_GLOBALVAR ||
        base->index >= mod->global_count ||
        mod->globals[base->index].addrspace != 2u)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    uint64_t indices[NV_DCONST_MAX_GEP_DEPTH];
    uint32_t nidx = 0u;
    if (!nv_tb_gep_index_path(mod, c->gep_source_type_id, c->gep_offset,
                              c->gep_pointee_type_id, indices, &nidx,
                              NV_DCONST_MAX_GEP_DEPTH))
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    nv_tb_puts(tb, "getelementptr ");
    if (c->record_code == 20u) nv_tb_puts(tb, "inbounds ");
    nv_tb_putc(tb, '(');
    if (nv_tb_gep_type(tb, mod, c->gep_source_type_id))
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    nv_tb_puts(tb, ", ptr addrspace(2) ");
    nv_tb_printf(tb, "@g%u", mod->globals[base->index].value_id);
    nv_tb_puts(tb, ", i64 0");
    for (uint32_t i = 0u; i < nidx; i++)
        nv_tb_printf(tb, ", i64 %llu", (unsigned long long)indices[i]);
    nv_tb_putc(tb, ')');
    return NVMTL_AIR_DECODE_OK;
}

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
    if (v->kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR) {
        if (v->index >= mod->global_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_printf(tb, "@g%u", mod->globals[v->index].value_id);
        return NVMTL_AIR_DECODE_OK;
    }
    if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    if (v->index >= mod->const_count)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, v->index);
    if (c->type_id >= mod->type_count)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_type_t *t = &mod->types[c->type_id];
    const nvmtl_air_sem_value_t *base = nv_tb_static_global_bitcast(mod, c);
    if (base) {
        if (base->kind != NVMTL_AIR_SEM_VALUE_GLOBALVAR || base->index >= mod->global_count ||
            mod->globals[base->index].addrspace != 2u)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_printf(tb, "@g%u", mod->globals[base->index].value_id);
        return NVMTL_AIR_DECODE_OK;
    }
    if (c->kind == NVMTL_AIR_SEM_CONST_UNDEF) {
        if (!nv_sem_type_is_struct2vec4f32(mod, c->type_id) &&
            !nv_sem_type_is_packed_varyings(mod, c->type_id) &&
            !nv_tb_is_scalable_output(mod, c->type_id) &&
            t->kind != NVMTL_AIR_SEM_TYPE_VECTOR &&
            !mod->scalable_cfg)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "undef");
        return NVMTL_AIR_DECODE_OK;
    }
    if (c->kind == NVMTL_AIR_SEM_CONST_POISON &&
        (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR || mod->scalable_cfg)) {
        nv_tb_puts(tb, "poison");
        return NVMTL_AIR_DECODE_OK;
    }
    if (c->kind == NVMTL_AIR_SEM_CONST_VECTOR) {
        return nv_tb_const_vector_body(tb, mod, c, 1);
    }
    if (c->kind == NVMTL_AIR_SEM_CONST_GEP) {
        return nv_tb_const_gep(tb, mod, c);
    }
    if (!c->executable) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    if ((c->kind == NVMTL_AIR_SEM_CONST_FLOAT || c->kind == NVMTL_AIR_SEM_CONST_NULL) &&
        t->kind == NVMTL_AIR_SEM_TYPE_FLOAT && t->float_bits == 32u &&
        c->bits <= UINT32_MAX) {
        nv_tb_printf(tb, "0x%08X", (unsigned)c->bits);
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
        if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR && c->bits == 0u) {
            nv_tb_puts(tb, "zeroinitializer");
            return NVMTL_AIR_DECODE_OK;
        }
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    }
    if (c->kind != NVMTL_AIR_SEM_CONST_INTEGER ||
        t->kind != NVMTL_AIR_SEM_TYPE_INTEGER || t->int_bits == 0u ||
        t->int_bits > 64u)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    if (t->int_bits == 1u) {
        nv_tb_puts(tb, (c->bits & 1u) ? "true" : "false");
        return NVMTL_AIR_DECODE_OK;
    }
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
    uint32_t tid;
    if (v && v->kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR) {
        if (v->index >= mod->global_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const nvmtl_air_sem_global_t *g = &mod->globals[v->index];
        if (g->addrspace != NV_SEM_GLOBAL_MEM_ADDRSPACE)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        tid = nv_sem_mod_find_pointer_type(mod, g->type_id, g->addrspace);
        if (tid == NVMTL_AIR_SEM_NO_INDEX)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    } else {
        tid = nv_sem_value_type_id(mod, fn, v);
    }
    int rc = nv_tb_type(tb, mod, tid);
    if (rc) return rc;
    nv_tb_putc(tb, ' ');
    return nv_tb_value_untyped(tb, mod, fn, inst_name, v);
}

typedef struct {
    const nvmtl_air_sem_module_t *mod;
    uint32_t count;
    uint32_t value_id[NVMTL_AIR_SEM_MAX_FUNCTION_DECLS];
    char     name[NVMTL_AIR_SEM_MAX_FUNCTION_DECLS][NVMTL_AIR_SEM_MAX_NAME];
} nv_decl_name_cache_t;

static _Thread_local nv_decl_name_cache_t g_nv_decl_names;

static const char *nv_tb_find_decl_name(const nvmtl_air_sem_module_t *mod,
                                        uint32_t value_id)
{
    if (g_nv_decl_names.mod != mod) return NULL;
    for (uint32_t i = 0u; i < g_nv_decl_names.count; i++) {
        if (g_nv_decl_names.value_id[i] == value_id &&
            g_nv_decl_names.name[i][0] != 0)
            return g_nv_decl_names.name[i];
    }
    return NULL;
}

static int nv_tb_inst_line(nv_text_t *tb, const nvmtl_air_sem_module_t *mod,
                           const nvmtl_air_sem_function_t *fn,
                           const uint32_t *inst_name,
                           const nvmtl_air_sem_inst_t *in, uint32_t name)
{
    if (in->kind != NVMTL_AIR_SEM_INST_FBINOP && in->kind != NVMTL_AIR_SEM_INST_CMP &&
        in->kind != NVMTL_AIR_SEM_INST_UNOP && in->kind != NVMTL_AIR_SEM_INST_PHI &&
        in->kind != NVMTL_AIR_SEM_INST_SELECT &&
        (in->flags & ~(NVMTL_AIR_SEM_INST_FLAG_INBOUNDS |
                      NVMTL_AIR_SEM_INST_FLAG_NUW |
                      NVMTL_AIR_SEM_INST_FLAG_NSW |
                      NVMTL_AIR_SEM_INST_FLAG_VOLATILE |
                      NVMTL_AIR_SEM_INST_FLAG_TAIL)))
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    if (in->kind != NVMTL_AIR_SEM_INST_PHI &&
        in->operand_count <= NVMTL_AIR_SEM_MAX_INST_OPERANDS &&
        in->align != 0u && (in->align & (in->align - 1u)) != 0u)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    if (in->kind == NVMTL_AIR_SEM_INST_STORE ||
        nv_sem_is_branch(in) ||
        (in->kind == NVMTL_AIR_SEM_INST_CALL &&
         in->value_id == NVMTL_AIR_SEM_NO_INDEX)) {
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
    case NVMTL_AIR_SEM_INST_FBINOP: {
        const char *op = nv_sem_fbinop_name(in->opcode);
        const int fmf_ok = in->flags == 0u || in->flags == NV_FAST_MATH_FLAGS ||
                           (mod->scalable_cfg && (in->flags & ~NV_FAST_MATH_FLAGS) == 0u);
        if (!op || in->operand_count != 2u || !fmf_ok ||
            !nv_sem_type_is_fp_value(mod, in->type_id) ||
            nv_sem_value_type_id(mod, fn, &in->operands[0]) != in->type_id ||
            nv_sem_value_type_id(mod, fn, &in->operands[1]) != in->type_id ||
            !nv_sem_operand_defined(mod, &in->operands[0]) ||
            !nv_sem_operand_defined(mod, &in->operands[1]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_printf(tb, "%s %s", op, in->flags ? "fast " : "");
        if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[0]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, ", ");
        if (nv_tb_value_untyped(tb, mod, fn, inst_name, &in->operands[1]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_putc(tb, '\n');
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_INST_SHUFFLEVECTOR:
        if (in->flags != 0u || in->operand_count != 3u ||
            in->type_id >= mod->type_count ||
            nv_sem_shuffle_type(mod, fn, in->operands) != in->type_id)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "shufflevector ");
        for (uint32_t i = 0; i < in->operand_count; i++) {
            if (i) nv_tb_puts(tb, ", ");
            if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[i]))
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        }
        nv_tb_putc(tb, '\n');
        return NVMTL_AIR_DECODE_OK;
    case NVMTL_AIR_SEM_INST_CMP: {
        if (in->operand_count != 2u || in->opcode > 41u) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const uint32_t ot = nv_sem_value_type_id(mod, fn, &in->operands[0]);
        if (ot != nv_sem_value_type_id(mod, fn, &in->operands[1])) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        static const char *const ip[] = {"eq","ne","ugt","uge","ult","ule","sgt","sge","slt","sle"};
        static const char *const fp[] = {"false","oeq","ogt","oge","olt","ole","one","ord","uno","ueq","ugt","uge","ult","ule","une","true"};
        const nvmtl_air_sem_type_t *t = ot < mod->type_count ? &mod->types[ot] : NULL;
        int is_float = t && t->kind == NVMTL_AIR_SEM_TYPE_FLOAT;
        if (t && t->kind == NVMTL_AIR_SEM_TYPE_VECTOR && t->elem_type < mod->type_count) is_float = mod->types[t->elem_type].kind == NVMTL_AIR_SEM_TYPE_FLOAT;
        if ((is_float && in->opcode >= 16u) || (!is_float && in->opcode < 32u)) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (in->flags != 0u && (!is_float ||
            (in->flags != NV_FAST_MATH_FLAGS &&
             !(mod->scalable_cfg && (in->flags & ~NV_FAST_MATH_FLAGS) == 0u))))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, is_float ? "fcmp " : "icmp " );
        if (in->flags) nv_tb_puts(tb, "fast ");
        nv_tb_puts(tb, is_float ? fp[in->opcode] : ip[in->opcode - 32u]); nv_tb_putc(tb, ' ');
        if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[0])) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, ", " ); if (nv_tb_value_untyped(tb, mod, fn, inst_name, &in->operands[1])) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE; nv_tb_putc(tb, '\n'); return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_INST_SELECT:
        if (in->operand_count != 3u ||
            (in->flags != 0u && (!mod->scalable_cfg || (in->flags & ~NV_FAST_MATH_FLAGS) != 0u)))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "select " ); if (in->flags) nv_tb_puts(tb, "fast "); if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[0])) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE; nv_tb_puts(tb, ", " ); if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[1])) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE; nv_tb_puts(tb, ", " ); if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[2])) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE; nv_tb_putc(tb, '\n'); return NVMTL_AIR_DECODE_OK;
    case NVMTL_AIR_SEM_INST_PHI: {
        const uint32_t phi_count = in->operand_count;
        const uint32_t phi_max =
            (mod->scalable_cfg &&
             (mod->has_static_init ||
              (mod->cfg_storage && 0))) ? NVMTL_AIR_SEM_MAX_SCALABLE_PHI_ARMS
                                       : (mod->scalable_cfg ? NVMTL_AIR_SEM_MAX_PHI_ARMS : 2u);
        if (phi_count == 0u || phi_count > phi_max)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (in->flags != 0u &&
            (!mod->scalable_cfg || (in->flags & ~NV_FAST_MATH_FLAGS) != 0u))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "phi ");
        if (in->flags) nv_tb_puts(tb, "fast ");
        if (nv_tb_type(tb, mod, in->type_id))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_putc(tb, 32u);
        for (uint32_t q = 0u; q < phi_count; q++) {
            nvmtl_air_sem_value_t pv;
            uint32_t pb = 0u;
            if (!nv_phi_get_arm(mod, in, q, &pv, &pb))
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            if (q) nv_tb_puts(tb, ", ");
            nv_tb_puts(tb, "[ ");
            if (nv_tb_value_untyped(tb, mod, fn, inst_name, &pv))
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            if (pb == 0u) nv_tb_puts(tb, ", %entry ]");
            else nv_tb_printf(tb, ", %%bb%u ]", pb);
        }
        nv_tb_putc(tb, '\n');
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_INST_BR: {
        if (in->operand_count != 1u || in->value_id != NVMTL_AIR_SEM_NO_INDEX ||
            in->operands[0].kind != NVMTL_AIR_SEM_VALUE_NONE ||
            in->operands[0].index >= fn->block_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_printf(tb, "br label %%bb%u\n", in->operands[0].index);
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_INST_CBR: {
        if (in->operand_count != 3u || in->value_id != NVMTL_AIR_SEM_NO_INDEX ||
            in->operands[1].kind != NVMTL_AIR_SEM_VALUE_NONE ||
            in->operands[2].kind != NVMTL_AIR_SEM_VALUE_NONE ||
            in->operands[1].index >= fn->block_count ||
            in->operands[2].index >= fn->block_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const uint32_t ct = nv_sem_value_type_id(mod, fn, &in->operands[0]);
        if (!nv_sem_type_is_int(mod, ct, 1u))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "br ");
        if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[0]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_printf(tb, ", label %%bb%u, label %%bb%u\n",
                     in->operands[1].index, in->operands[2].index);
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_INST_SWITCH: {
        if (!mod->cfg_storage || in->operand_count != 2u ||
            in->elem_type_id > nv_cfg_priv(mod)->case_count ||
            in->opcode > nv_cfg_priv(mod)->case_count - in->elem_type_id ||
            in->operands[1].index >= fn->block_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "switch ");
        if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[0]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_printf(tb, ", label %%bb%u [\n", in->operands[1].index);
        const nv_switch_case_t *cases = nv_sem_switch_cases(mod, in);
        for (uint32_t j = 0u; j < in->opcode; j++) {
            if (cases[j].target >= fn->block_count) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            nv_tb_puts(tb, "    ");
            if (nv_tb_type(tb, mod, in->type_id)) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            nv_tb_printf(tb, " %llu, label %%bb%u\n", (unsigned long long)cases[j].bits, cases[j].target);
        }
        nv_tb_puts(tb, "  ]\n");
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_INST_CAST: {
        if (in->opcode == NVMTL_AIR_SEM_CAST_BITCAST) {
            if (in->operand_count != 1u || in->type_id >= mod->type_count)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            const uint32_t bst = nv_sem_value_type_id(mod, fn, &in->operands[0]);
            if (bst >= mod->type_count)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            const nvmtl_air_sem_type_t *bf = &mod->types[bst];
            const nvmtl_air_sem_type_t *bt = &mod->types[in->type_id];
            if (bf->kind == NVMTL_AIR_SEM_TYPE_POINTER ||
                bt->kind == NVMTL_AIR_SEM_TYPE_POINTER) {
                if (bf->kind != NVMTL_AIR_SEM_TYPE_POINTER ||
                    bt->kind != NVMTL_AIR_SEM_TYPE_POINTER ||
                    bf->addrspace != bt->addrspace)
                    return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            } else {
                uint32_t sbw = 0u, dbw = 0u;
                if (!nv_sem_type_numeric_bits(mod, bst, &sbw) ||
                    !nv_sem_type_numeric_bits(mod, in->type_id, &dbw) ||
                    sbw != dbw)
                    return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            }
            nv_tb_puts(tb, "bitcast ");
            if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[0]))
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            nv_tb_puts(tb, " to ");
            if (nv_tb_type(tb, mod, in->type_id))
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            nv_tb_putc(tb, '\n');
            return NVMTL_AIR_DECODE_OK;
        }
        if (in->opcode == NVMTL_AIR_SEM_CAST_FPTRUNC ||
            in->opcode == NVMTL_AIR_SEM_CAST_FPEXT) {
            /* Track G20-D2: bounded half-precision float conversions. */
            if (!mod->scalable_cfg || in->operand_count != 1u ||
                in->flags != 0u)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            uint32_t sb = 0u, sl = 0u, db = 0u, dl = 0u;
            const uint32_t fst = nv_sem_value_type_id(mod, fn, &in->operands[0]);
            if (!nv_sem_type_fp_shape(mod, fst, &sb, &sl) ||
                !nv_sem_type_fp_shape(mod, in->type_id, &db, &dl) ||
                sl != dl ||
                (in->opcode == NVMTL_AIR_SEM_CAST_FPTRUNC ? !(sb > db) : !(sb < db)))
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            nv_tb_puts(tb, in->opcode == NVMTL_AIR_SEM_CAST_FPTRUNC ? "fptrunc "
                                                                   : "fpext ");
            if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[0]))
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            nv_tb_puts(tb, " to ");
            if (nv_tb_type(tb, mod, in->type_id))
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            nv_tb_putc(tb, '\n');
            return NVMTL_AIR_DECODE_OK;
        }
        if (in->operand_count != 1u ||
            (in->opcode != NVMTL_AIR_SEM_CAST_TRUNC &&
             in->opcode != NVMTL_AIR_SEM_CAST_ZEXT &&
             in->opcode != NVMTL_AIR_SEM_CAST_SEXT))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        uint32_t dbits = 0u;
        if (!nv_sem_type_int_bits(mod, in->type_id, &dbits))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const uint32_t st = nv_sem_value_type_id(mod, fn, &in->operands[0]);
        uint32_t sbits = 0u;
        if (!nv_sem_type_int_bits(mod, st, &sbits))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (in->opcode == NVMTL_AIR_SEM_CAST_TRUNC) {
            if (dbits >= sbits)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        } else {
            const int legacy_i1_zext =
                in->opcode == NVMTL_AIR_SEM_CAST_ZEXT && sbits == 1u && dbits == 8u;
            const int bounded_zext =
                in->opcode == NVMTL_AIR_SEM_CAST_ZEXT && mod->scalable_cfg &&
                mod->has_static_init &&
                nv_sem_text_int_width_ok(sbits) &&
                nv_sem_text_int_width_ok(dbits) && sbits < dbits;
            /* Track G20-D2: compositor helper/entry bodies (outside the
             * air.static_init section) widen integers with bounded SEXT as
             * well; the decoder already proved exact integer widths. */
            const int bounded_sext =
                in->opcode == NVMTL_AIR_SEM_CAST_SEXT && mod->scalable_cfg &&
                mod->has_static_init &&
                nv_sem_text_int_width_ok(sbits) &&
                nv_sem_text_int_width_ok(dbits) && sbits < dbits;
            if ((dbits != 64u || sbits != 32u) &&
                !legacy_i1_zext && !bounded_zext && !bounded_sext)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        }
        nv_tb_puts(tb, in->opcode == NVMTL_AIR_SEM_CAST_TRUNC ? "trunc " :
                       (in->opcode == NVMTL_AIR_SEM_CAST_ZEXT ? "zext " : "sext "));
        if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[0]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, " to ");
        if (nv_tb_type(tb, mod, in->type_id))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_putc(tb, '\n');
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_INST_GEP: {
        const int legacy_scalar = in->operand_count == 2u &&
            (nv_sem_type_is_int(mod, in->elem_type_id, 32u) ||
             nv_sem_type_is_vec4f32(mod, in->elem_type_id)) &&
            nv_sem_type_is_ptr_as1(mod, in->type_id);
        const int legacy_struct = in->operand_count == 3u &&
            nv_sem_type_is_struct2vec4f32(mod, in->elem_type_id) &&
            nv_sem_type_is_ptr_as1(mod, in->type_id);
        if (legacy_scalar || legacy_struct) {
            const uint32_t bt = nv_sem_value_type_id(mod, fn, &in->operands[0]);
            const uint32_t it = nv_sem_value_type_id(mod, fn, &in->operands[1]);
            if (!nv_sem_type_is_ptr_as1(mod, bt) || !nv_sem_type_is_int(mod, it, 64u) ||
                (legacy_struct && (in->operands[2].kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
                 !nv_sem_type_is_int(mod, in->operands[2].type_id, 32u) ||
                 in->opcode >= mod->types[in->elem_type_id].field_count)))
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            nv_tb_puts(tb, "getelementptr ");
            if (in->flags & NVMTL_AIR_SEM_INST_FLAG_INBOUNDS) nv_tb_puts(tb, "inbounds ");
            if (in->flags & NVMTL_AIR_SEM_INST_FLAG_NUW) nv_tb_puts(tb, "nuw ");
            if (nv_tb_type(tb, mod, in->elem_type_id)) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            nv_tb_puts(tb, ", ");
            if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[0])) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            nv_tb_puts(tb, ", ");
            if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[1])) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            if (legacy_struct) nv_tb_printf(tb, ", i32 %u", in->opcode);
            nv_tb_putc(tb, '\n');
            return NVMTL_AIR_DECODE_OK;
        }
        /* Track G20-D2: scalable GEPs carry up to 61 flattened indices in the
         * extra-operand side pool; gather every operand through the accessor. */
        const uint32_t max_gep_ops = mod->scalable_cfg ? NV_SEM_MAX_SCALABLE_GEP_OPERANDS
                                                       : NVMTL_AIR_SEM_MAX_INST_OPERANDS;
        if (in->operand_count < 2u || in->operand_count > max_gep_ops ||
            (in->flags & ~(NVMTL_AIR_SEM_INST_FLAG_INBOUNDS | NVMTL_AIR_SEM_INST_FLAG_NUW)) != 0u ||
            in->elem_type_id >= mod->type_count || mod->types[in->elem_type_id].kind == NVMTL_AIR_SEM_TYPE_VOID ||
            in->type_id >= mod->type_count || mod->types[in->type_id].kind != NVMTL_AIR_SEM_TYPE_POINTER)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nvmtl_air_sem_value_t gops[NV_SEM_MAX_SCALABLE_GEP_OPERANDS];
        for (uint32_t q = 0u; q < in->operand_count; q++) {
            const nvmtl_air_sem_value_t *op = nullarc_sem_inst_operand(mod, in, q);
            if (!op) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            gops[q] = *op;
        }
        const uint32_t bt = nv_sem_value_type_id(mod, fn, &gops[0]);
        if (bt >= mod->type_count || mod->types[bt].kind != NVMTL_AIR_SEM_TYPE_POINTER ||
            (mod->types[bt].pointee_type != NVMTL_AIR_SEM_NO_INDEX &&
             mod->types[bt].pointee_type != in->elem_type_id) ||
            mod->types[bt].addrspace != mod->types[in->type_id].addrspace)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        uint32_t field_index;
        const uint32_t result = nv_sem_gep_result_element(mod, fn, in->elem_type_id,
                                                         &gops[1], in->operand_count - 1u,
                                                         &field_index);
        const uint32_t pointee = mod->types[in->type_id].pointee_type;
        if (result == NVMTL_AIR_SEM_NO_INDEX || in->opcode != field_index ||
            (pointee != NVMTL_AIR_SEM_NO_INDEX && pointee != result))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "getelementptr ");
        if (in->flags & NVMTL_AIR_SEM_INST_FLAG_INBOUNDS) nv_tb_puts(tb, "inbounds ");
        if (in->flags & NVMTL_AIR_SEM_INST_FLAG_NUW) nv_tb_puts(tb, "nuw ");
        if (nv_tb_gep_type(tb, mod, in->elem_type_id)) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, ", ");
        if (nv_tb_value_typed(tb, mod, fn, inst_name, &gops[0]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        for (uint32_t q = 1u; q < in->operand_count; q++) {
            nv_tb_puts(tb, ", ");
            if (nv_tb_value_typed(tb, mod, fn, inst_name, &gops[q]))
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        }
        nv_tb_putc(tb, '\n');
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_INST_LOAD: {
        if (in->operand_count != 1u ||
            (in->flags & ~NVMTL_AIR_SEM_INST_FLAG_VOLATILE) != 0u)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (in->operands[0].kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR) {
            const uint32_t gi = in->operands[0].index;
            if (in->addrspace != NV_SEM_GLOBAL_MEM_ADDRSPACE || gi >= mod->global_count ||
                (mod->has_static_init ?
                 (!nv_sem_static_storage_ok(mod, &mod->globals[gi], 0) &&
                  !nv_sem_static_storage_ok(mod, &mod->globals[gi], 1)) :
                 !nv_sem_global_mem_ref_ok(mod, &in->operands[0], in->type_id, 0, NULL, 0)))
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        } else if (in->addrspace == 0u && mod->scalable_cfg &&
                   nv_sem_inst_pointer_kind_ok(mod, fn, &in->operands[0])) {
            /* Track G20-D2: private-memory (alloca) load in a compositor body. */
            const uint32_t pt = nv_sem_value_type_id(mod, fn, &in->operands[0]);
            if (pt >= mod->type_count || mod->types[pt].kind != NVMTL_AIR_SEM_TYPE_POINTER ||
                mod->types[pt].addrspace != 0u ||
                (mod->types[pt].pointee_type != NVMTL_AIR_SEM_NO_INDEX &&
                 mod->types[pt].pointee_type != in->type_id) ||
                !nv_sem_global_mem_type_ok(mod, in->type_id))
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        } else if (!nv_sem_buffer_ref_ok(mod, fn, &in->operands[0],
                                          in->type_id, in->addrspace)) {
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        }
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
    case NVMTL_AIR_SEM_INST_INSERTELT: {
        if (in->operand_count != 3u || in->value_id == NVMTL_AIR_SEM_NO_INDEX ||
            in->flags != 0u || in->align != 0u || in->addrspace != 0u ||
            in->type_id >= mod->type_count ||
            mod->types[in->type_id].kind != NVMTL_AIR_SEM_TYPE_VECTOR)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "insertelement ");
        if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[0]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, ", ");
        if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[1]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, ", ");
        if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[2]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_putc(tb, '\n');
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_INST_EXTRACTELT: {
        if (in->operand_count != 2u || in->value_id == NVMTL_AIR_SEM_NO_INDEX ||
            in->flags != 0u || in->align != 0u || in->addrspace != 0u)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const nvmtl_air_sem_value_t *agg = &in->operands[0];
        if (agg->kind != NVMTL_AIR_SEM_VALUE_ARGUMENT &&
            agg->kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION &&
            !(mod->scalable_cfg && agg->kind == NVMTL_AIR_SEM_VALUE_CONSTANT))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const uint32_t vt = nv_sem_value_type_id(mod, fn, agg);
        uint32_t elem_type = NVMTL_AIR_SEM_NO_INDEX;
        if (nv_sem_extractelt_elem_type(mod, vt, &elem_type) !=
                NVMTL_AIR_DECODE_OK ||
            elem_type != in->type_id)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (agg->kind == NVMTL_AIR_SEM_VALUE_ARGUMENT &&
            agg->index >= fn->param_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (agg->kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION &&
            agg->index >= fn->inst_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const nvmtl_air_sem_type_t *vty = &mod->types[vt];
        const int static_idx = nv_sem_extractelt_index(mod, &in->operands[1],
                                                       vty->elem_count);
        if (static_idx != 1) {
            /* Track G20-D2: scalable compositor bodies extract lanes with a
             * dynamic i32/i64 index value as well as static constants. */
            if (!mod->scalable_cfg || static_idx == 0 ||
                in->operands[1].kind == NVMTL_AIR_SEM_VALUE_CONSTANT)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            const uint32_t it = nv_sem_value_type_id(mod, fn, &in->operands[1]);
            if (!nv_sem_type_is_int(mod, it, 32u) && !nv_sem_type_is_int(mod, it, 64u))
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            if (!nv_sem_operand_defined(mod, &in->operands[1]))
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        }
        nv_tb_puts(tb, "extractelement ");
        if (nv_tb_value_typed(tb, mod, fn, inst_name, agg))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, ", ");
        if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[1]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_putc(tb, '\n');
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_INST_LSHR:
    case NVMTL_AIR_SEM_INST_AND:
    case NVMTL_AIR_SEM_INST_OR:
    case NVMTL_AIR_SEM_INST_XOR:
    case NVMTL_AIR_SEM_INST_SHL: {
        uint32_t w = 0u;
        const int have_bits = nv_sem_type_int_bits(mod, in->type_id, &w);
        const int shl_flags_ok = in->kind == NVMTL_AIR_SEM_INST_SHL && mod->scalable_cfg &&
            (in->flags & ~(NVMTL_AIR_SEM_INST_FLAG_NUW | NVMTL_AIR_SEM_INST_FLAG_NSW)) == 0u;
        if (in->operand_count != 2u || (in->flags != 0u && !shl_flags_ok) ||
            !(have_bits || (mod->scalable_cfg && nv_sem_type_int_shape(mod, in->type_id))))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const uint32_t lt = nv_sem_value_type_id(mod, fn, &in->operands[0]);
        const uint32_t rt = nv_sem_value_type_id(mod, fn, &in->operands[1]);
        if (lt != in->type_id || rt != in->type_id)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (!mod->scalable_cfg) {
            uint32_t lw = 0u, rw = 0u;
            if (!nv_sem_type_int_bits(mod, lt, &lw) ||
                !nv_sem_type_int_bits(mod, rt, &rw) || lw != w || rw != w)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        }
        if (in->kind == NVMTL_AIR_SEM_INST_LSHR &&
            (!have_bits || nv_sem_lshr_shift(mod, &in->operands[1], w) != 1))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if ((in->kind == NVMTL_AIR_SEM_INST_OR || in->kind == NVMTL_AIR_SEM_INST_XOR) &&
            !mod->has_static_init) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (in->kind == NVMTL_AIR_SEM_INST_SHL && !mod->scalable_cfg)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, in->kind == NVMTL_AIR_SEM_INST_LSHR ? "lshr " :
                       in->kind == NVMTL_AIR_SEM_INST_OR ? "or " :
                       in->kind == NVMTL_AIR_SEM_INST_XOR ? "xor " :
                       in->kind == NVMTL_AIR_SEM_INST_SHL ? "shl " : "and ");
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
    case NVMTL_AIR_SEM_INST_MUL:
    case NVMTL_AIR_SEM_INST_SUB:
    case NVMTL_AIR_SEM_INST_ADD: {
        uint32_t iw = 0u, lw = 0u, rw = 0u;
        const int any_int_width = mod->has_static_init &&
            nv_sem_type_int_bits(mod, in->type_id, &iw) &&
            nv_sem_type_int_bits(mod,
                nv_sem_value_type_id(mod, fn, &in->operands[0]), &lw) &&
            nv_sem_type_int_bits(mod,
                nv_sem_value_type_id(mod, fn, &in->operands[1]), &rw) &&
            lw == iw && rw == iw;
        if (in->operand_count != 2u ||
            (in->flags & ~(NVMTL_AIR_SEM_INST_FLAG_NUW |
                           NVMTL_AIR_SEM_INST_FLAG_NSW)) != 0u ||
            (!any_int_width &&
             (!nv_sem_type_is_int(mod, in->type_id, 32u) ||
              !nv_sem_type_is_int(mod,
                                  nv_sem_value_type_id(mod, fn, &in->operands[0]), 32u) ||
              !nv_sem_type_is_int(mod,
                                  nv_sem_value_type_id(mod, fn, &in->operands[1]), 32u))))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, in->kind == NVMTL_AIR_SEM_INST_MUL ? "mul " :
                       in->kind == NVMTL_AIR_SEM_INST_SUB ? "sub " : "add ");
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
            (in->flags & ~NVMTL_AIR_SEM_INST_FLAG_VOLATILE) != 0u)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const uint32_t vt = nv_sem_value_type_id(mod, fn, &in->operands[0]);
        if (in->operands[1].kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR) {
            const uint32_t gi = in->operands[1].index;
            if (!mod->has_static_init || !nv_sem_in_section(mod, fn->section_id, "air.static_init") ||
                in->addrspace != 2u || in->flags != 0u || vt != in->type_id ||
                gi >= mod->global_count || in->type_id != mod->globals[gi].type_id ||
                in->align != mod->globals[gi].alignment ||
                !nv_sem_static_storage_ok(mod, &mod->globals[gi], 0))
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        } else if (in->addrspace == 0u && mod->scalable_cfg &&
                   nv_sem_inst_pointer_kind_ok(mod, fn, &in->operands[1])) {
            /* Track G20-D2: private-memory (alloca) store in a compositor body. */
            const uint32_t pt = nv_sem_value_type_id(mod, fn, &in->operands[1]);
            if (vt != in->type_id || pt >= mod->type_count ||
                mod->types[pt].kind != NVMTL_AIR_SEM_TYPE_POINTER ||
                mod->types[pt].addrspace != 0u ||
                (mod->types[pt].pointee_type != NVMTL_AIR_SEM_NO_INDEX &&
                 mod->types[pt].pointee_type != in->type_id) ||
                !nv_sem_global_mem_type_ok(mod, in->type_id))
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        } else {
            if (in->addrspace != 1u || vt != in->type_id ||
                !nv_sem_type_is_int(mod, vt, 32u) ||
                !nv_sem_buffer_ref_ok(mod, fn, &in->operands[1], vt, 1u))
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        }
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
    case NVMTL_AIR_SEM_INST_CALL: {
        if (in->opcode == 100u || in->opcode == 101u) {
            /* Texture calls require their full wire operand vector to be
             * available for canonical emission. The public bounded instruction
             * ABI stores only four operands, so never emit an abbreviated or
             * placeholder spelling. */
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        }
        /* Track G20-D2: scalable calls carry up to 41 arguments (operands past
         * slot 4 live in the extra-operand side pool) and may target either a
         * module declaration (AIR intrinsic) or an internal helper definition. */
        const uint32_t call_max_ops = mod->scalable_cfg ? 1u + NVMTL_AIR_SEM_MAX_PARAMS
                                                        : NVMTL_AIR_SEM_MAX_INST_OPERANDS;
        if (in->operand_count < 1u ||
            in->operand_count > call_max_ops ||
            (in->operand_count > NVMTL_AIR_SEM_MAX_INST_OPERANDS && !mod->scalable_cfg) ||
            (in->operand_count <= NVMTL_AIR_SEM_MAX_INST_OPERANDS && in->align != 0u) ||
            (in->flags & ~NVMTL_AIR_SEM_INST_FLAG_TAIL) != 0u ||
            in->addrspace != 0u || in->opcode != 0u ||
            in->elem_type_id != NVMTL_AIR_SEM_NO_INDEX)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const nvmtl_air_sem_value_t *cv = &in->operands[0];
        if (cv->kind != NVMTL_AIR_SEM_VALUE_FUNCTION ||
            cv->index >= mod->value_count ||
            cv->type_id >= mod->type_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const nvmtl_air_sem_value_t *fval = nv_sem_mod_value(mod, cv->index);
        if (!fval || fval->kind != NVMTL_AIR_SEM_VALUE_FUNCTION ||
            fval->type_id != cv->type_id)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const int is_def = fval->index != NVMTL_AIR_SEM_NO_INDEX;
        if (is_def && (fval->index >= mod->func_count ||
                       mod->functions[fval->index].type_id != cv->type_id))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const nvmtl_air_sem_type_t *ft = &mod->types[cv->type_id];
        if (ft->kind != NVMTL_AIR_SEM_TYPE_FUNCTION ||
            in->operand_count != 1u + ft->param_count ||
            in->type_id != ft->ret_type)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (in->type_id >= mod->type_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const int is_void =
            (mod->types[in->type_id].kind == NVMTL_AIR_SEM_TYPE_VOID);
        if ((in->value_id == NVMTL_AIR_SEM_NO_INDEX) != is_void)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (in->flags & NVMTL_AIR_SEM_INST_FLAG_TAIL) nv_tb_puts(tb, "tail ");
        nv_tb_puts(tb, "call ");
        if (nv_tb_type(tb, mod, in->type_id))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (is_def) {
            const char *hname = nullarc_sem_function_name(mod, fval->index);
            if (!hname || !hname[0])
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            nv_tb_printf(tb, " @%s(", hname);
        } else {
        const char *dname = nv_tb_find_decl_name(mod, cv->index);
        const int dot = dname && strcmp(dname, "air.dot.v4f32") == 0;
        const int fmax = dname && strcmp(dname, "air.fast_fmax.f32") == 0;
        if ((dot || fmax) &&
            (ft->param_count != 2u || ft->param_types[0] != ft->param_types[1] ||
             mod->types[in->type_id].kind != NVMTL_AIR_SEM_TYPE_FLOAT ||
             mod->types[in->type_id].float_bits != 32u ||
             (dot ? !nv_sem_type_is_vec4f32(mod, ft->param_types[0])
                  : ft->param_types[0] != in->type_id)))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (mod->has_static_init && !dname) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (mod->has_static_init || dot || fmax || (dname && strncmp(dname, "air.convert.", 12u) == 0))
            nv_tb_printf(tb, " @%s(", dname);
        else
            nv_tb_printf(tb, " @f%u(", cv->index);
        }
        for (uint32_t i = 0u; i < ft->param_count; i++) {
            const nvmtl_air_sem_value_t *arg =
                nullarc_sem_inst_operand(mod, in, 1u + i);
            if (!arg || nv_sem_value_type_id(mod, fn, arg) != ft->param_types[i] ||
                nv_tb_value_typed(tb, mod, fn, inst_name, arg))
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            if (i + 1u < ft->param_count) nv_tb_puts(tb, ", ");
        }
        nv_tb_puts(tb, ")\n");
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_INST_SAMPLE_COLOR: {
        const nvmtl_air_sem_value_t *sample = &in->operands[0];
        if (!mod->has_static_init || in->operand_count != 1u ||
            sample->kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION || sample->index >= fn->inst_count ||
            !nv_sem_type_is_vec4f32(mod, in->type_id)) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const nvmtl_air_sem_inst_t *call = nv_sem_fn_inst(mod, fn, sample->index);
        if (call->kind != NVMTL_AIR_SEM_INST_CALL || call->opcode != 2u)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "extractvalue " );
        if (nv_tb_gep_type(tb, mod, call->type_id)) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_putc(tb, ' ');
        if (nv_tb_value_untyped(tb, mod, fn, inst_name, sample)) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, ", 0\n");
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_INST_ALLOCA: {
        if (!mod->scalable_cfg || in->addrspace != 0u || in->operand_count != 1u ||
            in->flags != 0u || in->elem_type_id >= mod->type_count ||
            in->type_id >= mod->type_count ||
            mod->types[in->type_id].kind != NVMTL_AIR_SEM_TYPE_POINTER ||
            mod->types[in->type_id].addrspace != 0u ||
            (mod->types[in->type_id].pointee_type != NVMTL_AIR_SEM_NO_INDEX &&
             mod->types[in->type_id].pointee_type != in->elem_type_id) ||
            in->align == 0u || (in->align & (in->align - 1u)) != 0u ||
            in->operands[0].kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
            in->operands[0].index >= mod->const_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const nvmtl_air_sem_const_t *sc = nv_sem_const_at(mod, in->operands[0].index);
        if (!sc || !sc->executable ||
            (sc->kind != NVMTL_AIR_SEM_CONST_INTEGER && sc->kind != NVMTL_AIR_SEM_CONST_NULL) ||
            sc->signed_value < 0 || sc->signed_value > 65536 ||
            sc->signed_value != (int64_t)in->opcode)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "alloca ");
        if (nv_tb_type(tb, mod, in->elem_type_id))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_printf(tb, ", i32 %lld, align %u\n", (long long)sc->signed_value, in->align);
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_INST_UNOP: {
        if (!mod->scalable_cfg || in->opcode != 0u || in->operand_count != 1u ||
            !nv_sem_type_is_fp_value(mod, in->type_id) ||
            nv_sem_value_type_id(mod, fn, &in->operands[0]) != in->type_id ||
            !nv_sem_operand_defined(mod, &in->operands[0]) ||
            (in->flags != 0u && (in->flags & ~NV_FAST_MATH_FLAGS) != 0u))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "fneg ");
        if (in->flags) nv_tb_puts(tb, "fast ");
        if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[0]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_putc(tb, '\n');
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_INST_EXTRACTVALUE: {
        if (in->flags != 0u || in->operand_count < 1u ||
            in->type_id >= mod->type_count)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        uint32_t indices[17];
        uint32_t nidx = 0u;
        const nvmtl_air_sem_value_t *agg = &in->operands[0];
        const uint32_t agg_tid = nv_sem_value_type_id(mod, fn, agg);
        if (in->operand_count == 1u) {
            indices[nidx++] = in->opcode;
        } else {
            for (uint32_t k = 1u; k < in->operand_count && nidx < 17u; k++) {
                const nvmtl_air_sem_value_t *iv =
                    nullarc_sem_inst_operand(mod, in, k);
                if (!iv || iv->kind != NVMTL_AIR_SEM_VALUE_NONE)
                    return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                indices[nidx++] = iv->index;
            }
        }
        uint32_t leaf = NVMTL_AIR_SEM_NO_INDEX;
        if (!nv_tb_agg_path(mod, agg_tid, indices, nidx, &leaf) ||
            leaf != in->type_id)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "extractvalue ");
        if (nv_tb_type(tb, mod, agg_tid))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_putc(tb, ' ');
        if (nv_tb_value_untyped(tb, mod, fn, inst_name, agg))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        for (uint32_t k = 0u; k < nidx; k++)
            nv_tb_printf(tb, ", i32 %u", indices[k]);
        nv_tb_putc(tb, '\n');
        return NVMTL_AIR_DECODE_OK;
    }
    case NVMTL_AIR_SEM_INST_INSERTVALUE: {
        if (in->type_id >= mod->type_count) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const int packed_varyings = nv_sem_type_is_packed_varyings(mod, in->type_id);
        const int vertex_output = nv_tb_is_scalable_vertex_output(mod, in->type_id);
        const int fragment_output = nv_tb_is_scalable_fragment_output(mod, in->type_id);
        const int scalable_agg = mod->scalable_cfg && !packed_varyings &&
                                 !vertex_output && !fragment_output &&
                                 !nv_sem_type_is_struct2vec4f32(mod, in->type_id);
        if (in->flags != 0u || in->operand_count < 2u)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (!scalable_agg && in->operand_count != 2u)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        uint32_t indices[17];
        uint32_t nidx = 0u;
        if (in->operand_count == 2u) {
            indices[nidx++] = in->opcode;
        } else {
            for (uint32_t k = 2u; k < in->operand_count && nidx < 17u; k++) {
                const nvmtl_air_sem_value_t *iv =
                    nullarc_sem_inst_operand(mod, in, k);
                if (!iv || iv->kind != NVMTL_AIR_SEM_VALUE_NONE)
                    return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                indices[nidx++] = iv->index;
            }
        }
        uint32_t leaf = NVMTL_AIR_SEM_NO_INDEX;
        if (!nv_tb_agg_path(mod, in->type_id, indices, nidx, &leaf) ||
            nv_sem_value_type_id(mod, fn, &in->operands[1]) != leaf)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (!scalable_agg && !packed_varyings && !vertex_output && !fragment_output &&
            !nv_sem_type_is_struct2vec4f32(mod, in->type_id))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        const nvmtl_air_sem_value_t *agg = &in->operands[0];
        if (agg->kind == NVMTL_AIR_SEM_VALUE_CONSTANT) {
            if (agg->index >= mod->const_count)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            const nvmtl_air_sem_const_t *ac = nv_sem_const_at(mod, agg->index);
            if (ac->type_id != in->type_id ||
                (ac->kind != NVMTL_AIR_SEM_CONST_UNDEF &&
                 !(mod->scalable_cfg && ac->kind == NVMTL_AIR_SEM_CONST_POISON)))
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        } else if (agg->kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION) {
            if (agg->index >= fn->inst_count ||
                nv_sem_fn_inst(mod, fn, agg->index)->kind != NVMTL_AIR_SEM_INST_INSERTVALUE ||
                nv_sem_fn_inst(mod, fn, agg->index)->type_id != in->type_id)
                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        } else if (!(mod->scalable_cfg && agg->kind == NVMTL_AIR_SEM_VALUE_ARGUMENT)) {
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        }
        if ((packed_varyings || vertex_output || fragment_output || mod->scalable_cfg)
                ? !nv_sem_operand_defined(mod, &in->operands[1])
                : (in->operands[1].kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION ||
                   in->operands[1].index >= fn->inst_count ||
                   nv_sem_fn_inst(mod, fn, in->operands[1].index)->kind != NVMTL_AIR_SEM_INST_LOAD))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, "insertvalue ");
        if (nv_tb_type(tb, mod, in->type_id)) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_putc(tb, ' ');
        if (nv_tb_value_untyped(tb, mod, fn, inst_name, agg))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_puts(tb, ", ");
        if (nv_tb_value_typed(tb, mod, fn, inst_name, &in->operands[1]))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        for (uint32_t k = 0u; k < nidx; k++)
            nv_tb_printf(tb, ", i32 %u", indices[k]);
        nv_tb_putc(tb, '\n');
        return NVMTL_AIR_DECODE_OK;
    }
    default:
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    }
}

static int nv_tb_texture_call(nv_text_t *tb, const nvmtl_air_sem_module_t *mod,
                              const nvmtl_air_sem_function_t *fn,
                              const uint32_t *inst_name, uint32_t i,
                              const nvmtl_air_sem_inst_t *in)
{
    if (in->opcode != 1u && in->opcode != 2u) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    if (i + in->opcode >= fn->inst_count) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_inst_t *e1=nv_sem_fn_inst(mod, fn, i+1u), *e2=in->opcode==2u?nv_sem_fn_inst(mod, fn, i+2u):NULL;
    if (e1->kind != NVMTL_AIR_SEM_INST_CALL_ARG_EXT || (e2 && e2->kind != NVMTL_AIR_SEM_INST_CALL_ARG_EXT)) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const uint32_t argc = in->opcode == 1u ? 5u :
        (mod->has_static_init && e2 && e2->operand_count == 3u ? 10u : 9u);
    if ((argc == 5u && e1->operand_count != 2u) ||
        (argc >= 9u && (!e2 || e1->operand_count != 4u || e2->operand_count != argc - 7u)))
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    if (in->type_id >= mod->type_count ||
        ((in->value_id == NVMTL_AIR_SEM_NO_INDEX) !=
         (mod->types[in->type_id].kind == NVMTL_AIR_SEM_TYPE_VOID)))
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    if (in->operands[0].index >= mod->value_count) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_value_t *args[10];
    args[0]=&in->operands[1]; args[1]=&in->operands[2]; args[2]=&in->operands[3];
    for (uint32_t j=0u;j<e1->operand_count && j<4u;j++) args[3u+j]=&e1->operands[j];
    if (e2) for (uint32_t j=0u;j<e2->operand_count && j<4u;j++) args[7u+j]=&e2->operands[j];
    nv_tb_puts(tb, "  " );
    if (in->value_id != NVMTL_AIR_SEM_NO_INDEX) { nv_tb_printf(tb, "%%%u = ", inst_name[i]); }
    if (in->flags & NVMTL_AIR_SEM_INST_FLAG_TAIL) nv_tb_puts(tb, "tail ");
    nv_tb_puts(tb, "call ");
    const int rc = in->opcode == 2u &&
                   mod->types[in->type_id].kind == NVMTL_AIR_SEM_TYPE_STRUCT
        ? nv_tb_gep_type(tb, mod, in->type_id)
        : nv_tb_type(tb, mod, in->type_id);
    if (rc) return rc;
    if (mod->has_static_init) {
        const char *name = nv_tb_find_decl_name(mod, in->operands[0].index);
        /* Track G20-D2: 2D and 3D texture samples both take 9 operands; the
         * 1D-array sample takes 10. */
        const int is_2d = name && strcmp(name, "air.sample_texture_2d.v4f32") == 0;
        const int is_3d = name && strcmp(name, "air.sample_texture_3d.v4f32") == 0;
        const int is_1da = name && strcmp(name, "air.sample_texture_1d_array.v4f32") == 0;
        const int name_ok = argc == 10u ? is_1da : (is_2d || is_3d);
        if (argc == 5u || !name || !name_ok)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_printf(tb, " @%s(", name);
    } else {
        nv_tb_printf(tb, " @f%u(", in->operands[0].index);
    }
    for (uint32_t j=0u;j<argc;j++) { if(j) nv_tb_puts(tb, ", " ); if (nv_tb_value_typed(tb,mod,fn,inst_name,args[j])) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE; }
    nv_tb_puts(tb, ")\n"); return NVMTL_AIR_DECODE_OK;
}

/* Track G20-D2: in specialized mode only the entry definition and the
 * internal helper definitions transitively reachable from its specialized
 * live body are emitted. Unreachable helpers are pruned so the canonical text
 * stays compact and every emitted helper call resolves in the front end. */
static int nv_tb_emitted_mask(const nvmtl_air_sem_module_t *mod, int specialized,
                              uint8_t *emitted)
{
    memset(emitted, 0, NVMTL_AIR_SEM_MAX_FUNCTION_DEFS);
    if (!mod || mod->func_count == 0u ||
        mod->func_count > NVMTL_AIR_SEM_MAX_FUNCTION_DEFS ||
        mod->air_entry_function >= mod->func_count)
        return 0;
    if (!specialized) {
        for (uint32_t i = 0u; i < mod->func_count; i++) emitted[i] = 1u;
        return 1;
    }
    uint32_t queue[NVMTL_AIR_SEM_MAX_FUNCTION_DEFS];
    uint32_t head = 0u, tail = 0u;
    emitted[mod->air_entry_function] = 1u;
    queue[tail++] = mod->air_entry_function;
    while (head < tail) {
        const uint32_t fi = queue[head++];
        const nvmtl_air_sem_function_t *fn = &mod->functions[fi];
        if (fn->inst_count > NVMTL_AIR_SEM_MAX_SCALABLE_INSTRS) return 0;
        for (uint32_t i = 0u; i < fn->inst_count; i++) {
            const nvmtl_air_sem_inst_t *in = nv_sem_fn_inst(mod, fn, i);
            if (!in || in->kind != NVMTL_AIR_SEM_INST_CALL || in->operand_count < 1u)
                continue;
            const nvmtl_air_sem_value_t *cal =
                nullarc_sem_inst_operand(mod, in, 0);
            if (!cal || cal->kind != NVMTL_AIR_SEM_VALUE_FUNCTION ||
                cal->index >= mod->value_count)
                return 0;
            const nvmtl_air_sem_value_t *fv = nv_sem_mod_value(mod, cal->index);
            if (!fv || fv->kind != NVMTL_AIR_SEM_VALUE_FUNCTION) return 0;
            if (fv->index == NVMTL_AIR_SEM_NO_INDEX) continue; /* declaration */
            if (fv->index >= mod->func_count) return 0;
            if (!emitted[fv->index]) {
                if (tail >= NVMTL_AIR_SEM_MAX_FUNCTION_DEFS) return 0;
                emitted[fv->index] = 1u;
                queue[tail++] = fv->index;
            }
        }
    }
    return 1;
}

static int nv_tb_static_globals(nv_text_t *tb, const nvmtl_air_sem_module_t *mod, int specialized,
                                const uint8_t *emitted)
{
    if (mod->func_count < 2u || mod->air_entry_function >= mod->func_count ||
        mod->static_ctor_global >= mod->global_count)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const uint32_t ctor_index = nv_sem_static_ctor_index(mod);
    if (ctor_index == NVMTL_AIR_SEM_NO_INDEX || ctor_index == mod->air_entry_function)
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    const nvmtl_air_sem_function_t *ctor = &mod->functions[ctor_index];
    uint8_t live_globals[NVMTL_AIR_SEM_MAX_GLOBALS] = {0};
    if (specialized) {
        for (uint32_t fi = 0u; fi < mod->func_count; fi++) {
            if (!emitted || !emitted[fi]) continue;
            const nvmtl_air_sem_function_t *fn = &mod->functions[fi];
            for (uint32_t i = 0; i < fn->inst_count; i++) {
                const nvmtl_air_sem_inst_t *in = nv_sem_fn_inst(mod, fn, i);
                if (!in) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                for (uint32_t j = 0; j < in->operand_count; j++) {
                    const nvmtl_air_sem_value_t *op =
                        nullarc_sem_inst_operand(mod, in, j);
                    if (!op) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                    const nvmtl_air_sem_value_t *operand = op;
                    if (operand->kind == NVMTL_AIR_SEM_VALUE_CONSTANT &&
                        operand->index < mod->const_count) {
                        const nvmtl_air_sem_const_t *oc = nv_sem_const_at(mod, operand->index);
                        if (oc->kind == NVMTL_AIR_SEM_CONST_GEP) {
                            if (oc->gep_base_value_id >= mod->value_count)
                                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                            const nvmtl_air_sem_value_t *bv = nv_sem_mod_value(mod, oc->gep_base_value_id);
                            if (!bv || bv->kind != NVMTL_AIR_SEM_VALUE_GLOBALVAR ||
                                bv->index >= mod->global_count ||
                                mod->globals[bv->index].addrspace != 2u)
                                return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                            live_globals[bv->index] = 1u;
                            continue;
                        }
                        operand = nv_tb_static_global_bitcast(mod, oc);
                        if (!operand) continue;
                        if (operand->kind != NVMTL_AIR_SEM_VALUE_GLOBALVAR ||
                            operand->index >= mod->global_count || mod->globals[operand->index].addrspace != 2u)
                            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                    }
                    if (operand->kind != NVMTL_AIR_SEM_VALUE_GLOBALVAR) continue;
                    if (operand->index >= mod->global_count)
                        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                    live_globals[operand->index] = 1u;
                }
            }
        }
    }
    for (uint32_t i = 0; i < mod->global_count; i++) {
        const nvmtl_air_sem_global_t *g = &mod->globals[i];
        if (specialized && !live_globals[i]) continue;
        const nvmtl_air_sem_const_t *init = nv_sem_const_from_value(mod, g->initializer_value_id);
        if (!init || !nv_sem_global_initializer_ok(mod, g))
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (i == mod->static_ctor_global) {
            nv_tb_printf(tb, "@llvm.global_ctors = appending global [1 x { i32, ptr, ptr }] "
                             "[{ i32, ptr, ptr } { i32 65535, ptr @%s, ptr null }]\n", ctor->name);
            continue;
        }
        if (i == mod->static_used_global) {
            nv_tb_printf(tb, "@llvm.compiler.used = appending global [%u x ptr] [", init->elem_count);
            for (uint32_t j = 0; j < init->elem_count; j++) {
                const nvmtl_air_sem_const_t *cast = nv_sem_const_from_value(mod, init->elem_bits[j]);
                if (!cast || cast->source_value_id >= mod->value_count)
                    return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                const nvmtl_air_sem_value_t *v = nv_sem_mod_value(mod, cast->source_value_id);
                if (v->kind == NVMTL_AIR_SEM_VALUE_CONSTANT) {
                    cast = nv_sem_const_from_value(mod, cast->source_value_id);
                    if (!cast || cast->source_value_id >= mod->value_count)
                        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                    v = nv_sem_mod_value(mod, cast->source_value_id);
                }
                if (v->kind != NVMTL_AIR_SEM_VALUE_GLOBALVAR || v->index >= mod->global_count)
                    return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
                if (j) nv_tb_puts(tb, ", " );
                nv_tb_printf(tb, "ptr addrspacecast (ptr addrspace(2) @g%u to ptr)",
                             mod->globals[v->index].value_id);
            }
            nv_tb_puts(tb, "], section \"llvm.metadata\"\n");
            continue;
        }
        if (g->linkage != NVMTL_AIR_SEM_LINK_INTERNAL || g->addrspace != 2u)
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        nv_tb_printf(tb, "@g%u = internal addrspace(2) %s%s ", g->value_id,
                     g->externally_initialized ? "externally_initialized " : "",
                     g->is_constant ? "constant" : "global");
        if (init->kind == NVMTL_AIR_SEM_CONST_UNDEF) {
            if (nv_tb_type(tb, mod, g->type_id)) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            nv_tb_puts(tb, " undef");
        } else if (init->kind == NVMTL_AIR_SEM_CONST_DATA && init->elem_count == 2u &&
                   nv_sem_type_is_int(mod, init->elem_type, 64u)) {
            nv_tb_printf(tb, "[2 x i64] [i64 %llu, i64 %llu]",
                         (unsigned long long)init->elem_bits[0], (unsigned long long)init->elem_bits[1]);
        } else if (nv_tb_const(tb, mod, init)) {
            return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        }
        if (g->section_id) {
            if (g->section_id > mod->section_count) return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
            nv_tb_puts(tb, ", section \"");
            nv_tb_escaped(tb, mod->sections[g->section_id - 1u]);
            nv_tb_putc(tb, '"');
        }
        if (g->alignment) nv_tb_printf(tb, ", align %u", g->alignment);
        nv_tb_putc(tb, '\n');
    }
    nv_tb_putc(tb, '\n');
    return NVMTL_AIR_DECODE_OK;
}

/* Compute a bounded byte offset for the live constant-buffer GEP subset. */
static int nv_static_gep_byte_offset(const nvmtl_air_sem_module_t *mod,
                                     const nvmtl_air_sem_inst_t *gep, uint64_t *offset)
{
    if (gep->addrspace != 2u || !(gep->flags & NVMTL_AIR_SEM_INST_FLAG_INBOUNDS) ||
        gep->operand_count < 2u || gep->elem_type_id >= mod->type_count) return 0;
    uint32_t type = gep->elem_type_id;
    for (uint32_t i = 1u; i < gep->operand_count; i++) {
        const nvmtl_air_sem_value_t *v = &gep->operands[i];
        if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT || v->index >= mod->const_count) return 0;
        const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, v->index);
        if ((c->kind != NVMTL_AIR_SEM_CONST_INTEGER && c->kind != NVMTL_AIR_SEM_CONST_NULL) ||
            c->signed_value < 0 || type >= mod->type_count) return 0;
        const uint64_t index = (uint64_t)c->signed_value;
        const nvmtl_air_sem_type_t *t = &mod->types[type];
        uint64_t step;
        if (i > 1u && t->kind == NVMTL_AIR_SEM_TYPE_STRUCT) {
            if (index >= t->field_count || nv_gep_struct_field(mod->types, mod->type_count, type,
                    (uint32_t)index, &step, &type) != NVMTL_AIR_DECODE_OK) return 0;
        } else {
            if (i > 1u) {
                if (t->kind != NVMTL_AIR_SEM_TYPE_ARRAY || index >= t->array_len) return 0;
                type = t->elem_type;
            }
            nv_gep_layout_t layout;
            uint32_t anc[NV_DCONST_MAX_GEP_DEPTH];
            if (nv_gep_layout_rec(mod->types, mod->type_count, type, 0u, anc, &layout) ||
                layout.size % layout.align != 0u || !nv_gep_checked_mul(index, layout.size, &step)) return 0;
        }
        if (!nv_gep_checked_add(*offset, step, offset) || *offset > UINT32_MAX) return 0;
    }
    return 1;
}

static int nv_tb_static_buffer_spans(nv_text_t *tb, const nvmtl_air_sem_module_t *mod)
{
    const nvmtl_air_sem_function_t *fn = &mod->functions[mod->air_entry_function];
    uint32_t spans[NVMTL_AIR_SEM_MAX_PARAMS] = {0};
    uint32_t aligns[NVMTL_AIR_SEM_MAX_PARAMS] = {0};
    for (uint32_t i = 0; i < fn->inst_count; i++) {
        const nvmtl_air_sem_inst_t *in = nv_sem_fn_inst(mod, fn, i);
        if (in->kind == NVMTL_AIR_SEM_INST_STORE) return 0;
        if (in->kind != NVMTL_AIR_SEM_INST_LOAD || in->operands[0].kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR)
            continue;
        const nvmtl_air_sem_value_t *ptr = &in->operands[0];
        uint64_t offset = 0u;
        uint32_t before = i;
        while (ptr->kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION) {
            if (ptr->index >= before) return 0;
            before = ptr->index;
            const nvmtl_air_sem_inst_t *gep = nv_sem_fn_inst(mod, fn, before);
            if (gep->kind != NVMTL_AIR_SEM_INST_GEP || !nv_static_gep_byte_offset(mod, gep, &offset)) return 0;
            ptr = &gep->operands[0];
        }
        nv_gep_layout_t layout;
        uint32_t anc[NV_DCONST_MAX_GEP_DEPTH];
        if (in->addrspace != 2u || in->flags != 0u || ptr->kind != NVMTL_AIR_SEM_VALUE_ARGUMENT ||
            ptr->index >= fn->param_count || !in->align || offset % in->align != 0u ||
            nv_gep_layout_rec(mod->types, mod->type_count, in->type_id, 0u, anc, &layout) ||
            layout.size > UINT32_MAX - offset) return 0;
        const uint32_t end = (uint32_t)(offset + layout.size);
        if (end > spans[ptr->index]) spans[ptr->index] = end;
        if (in->align > aligns[ptr->index]) aligns[ptr->index] = in->align;
    }
    for (uint32_t i = 0; i < fn->param_count; i++) {
        if (spans[i]) nv_tb_printf(tb, "; nullarc.strict.buffer_span %u %u %u\n", i, spans[i], aligns[i]);
    }
    return 1;
}

static int nv_air_emit_text(const nvmtl_air_sem_module_t *mod,
                             char *out, size_t out_cap, size_t *out_len,
                             nvmtl_air_decode_error_t *err, int specialized)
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
    const size_t text_limit = mod->scalable_cfg ? NVMTL_AIR_SEM_MAX_SCALABLE_TEXT : out_cap;
    tb.cap = out_cap < text_limit ? out_cap : text_limit;
    tb.len = 0u;
    tb.overflow = 0;
    if (mod->func_count == 0u ||
        mod->func_count > NVMTL_AIR_SEM_MAX_FUNCTION_DEFS ||
        mod->type_count == 0u)
        goto invalid;

    if (specialized && strcmp(mod->functions[mod->air_entry_function].name, "GPUPass") == 0) {
        nv_tb_puts(&tb, "; nullarc.strict.gpupass specialized\n");
        if (!nv_tb_static_buffer_spans(&tb, mod)) goto invalid;
    }

    if (mod->has_source_filename) {
        nv_tb_puts(&tb, "source_filename = \"");
        nv_tb_escaped(&tb, mod->source_filename);
        nv_tb_puts(&tb, "\"\n");
    }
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
    if (mod->has_source_filename || mod->has_triple || mod->has_datalayout)
        nv_tb_putc(&tb, '\n');
    uint8_t emitted[NVMTL_AIR_SEM_MAX_FUNCTION_DEFS];
    if (specialized && mod->has_static_init) {
        if (!nv_tb_emitted_mask(mod, specialized, emitted)) goto invalid;
    } else {
        memset(emitted, 0, sizeof emitted);
        for (uint32_t i = 0u; i < mod->func_count && i < NVMTL_AIR_SEM_MAX_FUNCTION_DEFS; i++)
            emitted[i] = specialized ? (i == mod->air_entry_function) : 1u;
    }
    if (mod->has_static_init && nv_tb_static_globals(&tb, mod, specialized, emitted)) goto invalid;

    for (uint32_t fi = 0; fi < mod->func_count; fi++) {
    if (specialized && !emitted[fi]) continue;
    const nvmtl_air_sem_function_t *fn = &mod->functions[fi];
    const uint32_t inst_limit = mod->scalable_cfg ? NVMTL_AIR_SEM_MAX_SCALABLE_INSTRS :
                                mod->has_static_init ? NVMTL_AIR_SEM_MAX_STATIC_INSTRS :
                                NVMTL_AIR_SEM_MAX_EXT_INSTRS;
    if (fn->inst_count > inst_limit) goto invalid;
    const uint32_t block_limit = mod->scalable_cfg ? NVMTL_AIR_SEM_MAX_SCALABLE_BLOCKS :
                                 mod->has_static_init ? NVMTL_AIR_SEM_MAX_STATIC_BLOCKS :
                                 NVMTL_AIR_SEM_MAX_EXT_BLOCKS;
    if (fn->block_count == 0u || fn->block_count > block_limit) goto invalid;
    uint32_t inst_name[NVMTL_AIR_SEM_MAX_SCALABLE_INSTRS];
    for (uint32_t i = 0; i < fn->inst_count; i++)
        inst_name[i] = NVMTL_AIR_SEM_NO_INDEX;
    uint32_t next_name = fn->param_count;
    uint32_t branch_count = 0u;
    for (uint32_t i = 0; i < fn->inst_count; i++) {
        if (nv_sem_fn_inst(mod, fn, i)->kind == NVMTL_AIR_SEM_INST_STORE ||
            nv_sem_fn_inst(mod, fn, i)->kind == NVMTL_AIR_SEM_INST_CALL_ARG_EXT) continue;
        if (nv_sem_is_branch(nv_sem_fn_inst(mod, fn, i))) {
            branch_count++;
            continue;
        }
        if (nv_sem_fn_inst(mod, fn, i)->kind == NVMTL_AIR_SEM_INST_CALL &&
            nv_sem_fn_inst(mod, fn, i)->value_id == NVMTL_AIR_SEM_NO_INDEX)
            continue;
        if (next_name == UINT32_MAX) goto invalid;
        inst_name[i] = next_name++;
    }
    if (fn->block_count > 1u && branch_count != fn->block_count - 1u)
        goto invalid;
    nv_tb_puts(&tb, "define ");
    if (fn->linkage == NVMTL_AIR_SEM_LINK_INTERNAL) nv_tb_puts(&tb, "internal ");
    else if (fn->linkage != NVMTL_AIR_SEM_LINK_EXTERNAL) goto invalid;
    if (fn->dso_local > 1u) goto invalid;
    if (fn->dso_local) nv_tb_puts(&tb, "dso_local ");
    if (fn->visibility == 1u) nv_tb_puts(&tb, "hidden ");
    else if (fn->visibility == 2u) nv_tb_puts(&tb, "protected ");
    else if (fn->visibility != 0u) goto invalid;
    if (fn->calling_conv == 8u) nv_tb_puts(&tb, "fastcc ");
    else if (fn->calling_conv != 0u) goto invalid;
    if (nv_tb_type(&tb, mod, fn->ret_type)) goto invalid;
    nv_tb_puts(&tb, " @");
    nv_tb_puts(&tb, nullarc_sem_function_name(mod, fi));
    nv_tb_putc(&tb, '(');
    for (uint32_t i = 0; i < fn->param_count; i++) {
        if (i) nv_tb_puts(&tb, ", ");
        if (nv_tb_type(&tb, mod, fn->param_types[i])) goto invalid;
        nv_tb_printf(&tb, " %%%u", i);
    }
    nv_tb_putc(&tb, ')');
    if (fn->unnamed_addr == 1u) nv_tb_puts(&tb, " unnamed_addr");
    else if (fn->unnamed_addr == 2u) nv_tb_puts(&tb, " local_unnamed_addr");
    else if (fn->unnamed_addr != 0u) goto invalid;
    if (fn->section_id != 0u) {
        if (fn->section_id > mod->section_count) goto invalid;
        nv_tb_puts(&tb, " section \"");
        nv_tb_escaped(&tb, mod->sections[fn->section_id - 1u]);
        nv_tb_putc(&tb, '"');
    }
    if (fn->alignment != 0u) {
        if (fn->alignment > (1ULL << 32) ||
            (fn->alignment & (fn->alignment - 1u)) != 0u)
            goto invalid;
        nv_tb_printf(&tb, " align %llu",
                     (unsigned long long)fn->alignment);
    }
    nv_tb_puts(&tb, " {\nentry:\n");
    uint32_t cur_block = 0u;
    if (fn->inst_count > 0u) {
        for (uint32_t i = 0; i < fn->inst_count; i++) {
            const nvmtl_air_sem_inst_t *in = nv_sem_fn_inst(mod, fn, i);
            if ((in->kind == NVMTL_AIR_SEM_INST_CALL && (in->opcode == 1u || in->opcode == 2u)) ?
                nv_tb_texture_call(&tb, mod, fn, inst_name, i, in) :
                (in->kind == NVMTL_AIR_SEM_INST_CALL_ARG_EXT ? NVMTL_AIR_DECODE_OK :
                 nv_tb_inst_line(&tb, mod, fn, inst_name, in, inst_name[i])))
                goto invalid;
            if (nv_sem_is_branch(in)) {
                cur_block++;
                if (cur_block >= fn->block_count) goto invalid;
                nv_tb_printf(&tb, "bb%u:\n", cur_block);
            }
        }
    }
    if (cur_block != fn->block_count - 1u) goto invalid;
    nv_tb_puts(&tb, "  ret ");
    if (fn->return_void) {
        nv_tb_puts(&tb, "void\n");
    } else if (fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX) {
        if (fn->return_const_index >= mod->const_count) goto invalid;
        if (nv_tb_const(&tb, mod, nv_sem_const_at(mod, fn->return_const_index))) goto invalid;
        nv_tb_putc(&tb, '\n');
    } else {
        int printed = 0;
        for (uint32_t i = 0; i < fn->inst_count; i++) {
            const nvmtl_air_sem_inst_t *in = nv_sem_fn_inst(mod, fn, i);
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
            if (fn->return_value_id < fn->value_base) goto invalid;
            const uint32_t arg_index = fn->return_value_id - fn->value_base;
            if (arg_index >= fn->param_count) goto invalid;
            if (nv_tb_type(&tb, mod, fn->return_type_id)) goto invalid;
            nv_tb_printf(&tb, " %%%u\n", arg_index);
        }
    }
    nv_tb_puts(&tb, "}\n\n");
    }

    if (mod->air_stage == NVMTL_AIR_SEM_STAGE_NONE ||
        mod->air_entry_node >= mod->md_count ||
        mod->metadata[mod->air_entry_node].kind != NVMTL_AIR_SEM_MD_NODE)
        goto invalid;
    uint32_t md_text[NVMTL_AIR_SEM_MAX_METADATA];
    for (uint32_t i = 0; i < NVMTL_AIR_SEM_MAX_METADATA; i++)
        md_text[i] = NVMTL_AIR_SEM_NO_INDEX;
    uint8_t reachable[NVMTL_AIR_SEM_MAX_METADATA] = {0};
    if (specialized) {
        uint32_t queue[NVMTL_AIR_SEM_MAX_METADATA];
        uint32_t end = 0u;
        reachable[mod->air_entry_node] = 1u;
        queue[end++] = mod->air_entry_node;
        for (uint32_t n = 0u; n < end; n++) {
            const nvmtl_air_sem_md_t *m = &mod->metadata[queue[n]];
            for (uint32_t j = 0u; j < m->operand_count; j++) {
                int32_t op;
                if (!nv_sem_md_operand_at(mod, m, j, &op)) goto invalid;
                if (op < 0 || reachable[op] || mod->metadata[op].kind != NVMTL_AIR_SEM_MD_NODE)
                    continue;
                reachable[op] = 1u;
                queue[end++] = (uint32_t)op;
            }
        }
    }
    uint32_t next = 0u;
    for (uint32_t i = 0; i < mod->md_count; i++) {
        if (mod->metadata[i].kind == NVMTL_AIR_SEM_MD_NODE && (!specialized || reachable[i]))
            md_text[i] = next++;
    }
    if (mod->air_entry_name[0] == 0)
        goto invalid;
    if (mod->md_named_count == 0u ||
        mod->md_named_count > NVMTL_AIR_SEM_MAX_MD_NAMED ||
        mod->md_named_ref_count > NVMTL_AIR_SEM_MAX_MD_NAMED_REFS)
        goto invalid;
    int stage_named = 0;
    for (uint32_t bi = 0; bi < mod->md_named_count; bi++) {
        const nvmtl_air_sem_md_named_t *b = &mod->md_named[bi];
        if (specialized && strcmp(b->name, mod->air_entry_name) != 0) continue;
        if (b->name[0] == 0 || b->ref_count == 0u ||
            (uint64_t)b->ref_offset + b->ref_count > mod->md_named_ref_count)
            goto invalid;
        nv_tb_putc(&tb, '!');
        nv_tb_puts(&tb, b->name);
        nv_tb_puts(&tb, " = !{");
        for (uint32_t j = 0; j < b->ref_count; j++) {
            const uint32_t idx = mod->md_named_refs[b->ref_offset + j];
            if (idx >= mod->md_count ||
                mod->metadata[idx].kind != NVMTL_AIR_SEM_MD_NODE ||
                md_text[idx] == NVMTL_AIR_SEM_NO_INDEX)
                goto invalid;
            if (j) nv_tb_puts(&tb, ", ");
            nv_tb_printf(&tb, "!%u", md_text[idx]);
        }
        nv_tb_puts(&tb, "}\n");
        if (b->ref_count == 1u &&
            mod->md_named_refs[b->ref_offset] == mod->air_entry_node &&
            strcmp(b->name, mod->air_entry_name) == 0)
            stage_named = 1;
    }
    if (!stage_named)
        goto invalid;
    for (uint32_t i = 0; i < mod->md_count; i++) {
        if (md_text[i] == NVMTL_AIR_SEM_NO_INDEX) continue;
        nv_tb_printf(&tb, "!%u = !{", md_text[i]);
        const nvmtl_air_sem_md_t *m = &mod->metadata[i];
        for (uint32_t j = 0; j < m->operand_count; j++) {
            int32_t opidx = -1;
            if (j) nv_tb_puts(&tb, ", ");
            if (!nv_sem_md_operand_at(mod, m, j, &opidx) ||
                nv_tb_md_operand(&tb, mod, md_text, opidx)) goto invalid;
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

typedef struct {
    uint64_t bits;
    uint64_t known_mask; /* Unknown bits in bits are zero. */
} nv_static_int_t;

/* Track G20-D2: bounded byte-granular static-constructor global memory model.
 * Real QuartzCore wrappers initialize struct/array globals through function-
 * local constant-GEP stores (byte/vector offsets into one global) that are
 * never read as a single scalar; model the written bytes in a bounded arena
 * and read them back on matching constant-GEP loads. Every access checks the
 * global's laid-out size and the written-byte mask; unsupported layouts, OOB
 * offsets and non-constant-GEP pointers fail closed. */
#define NV_STATIC_MEM_MAX_GLOBAL_BYTES 4096u
#define NV_STATIC_MEM_MAX_TOTAL_BYTES  65536u

typedef struct {
    uint8_t *bytes;
    uint8_t *known;
    uint32_t offset[NVMTL_AIR_SEM_MAX_GLOBALS];
    uint32_t size[NVMTL_AIR_SEM_MAX_GLOBALS];
    uint32_t total;
} nv_static_mem_t;

static int nv_static_type_bits(const nvmtl_air_sem_module_t *mod,
                               uint32_t type_id, uint32_t *bits);
static void *nv_checked_calloc(size_t count, size_t size);

static void nv_static_mem_release(nv_static_mem_t *mem)
{
    if (!mem) return;
    free(mem->bytes);
    free(mem->known);
    memset(mem, 0, sizeof *mem);
}

static int nv_static_mem_region(nv_static_mem_t *mem, const nvmtl_air_sem_module_t *mod,
                                uint32_t gi, uint32_t *offset, uint32_t *size)
{
    if (!mem || !mod || gi >= mod->global_count) return 0;
    if (mem->size[gi] == 0u) {
        nv_gep_layout_t layout;
        uint32_t anc[NV_DCONST_MAX_GEP_DEPTH];
        if (mod->globals[gi].type_id >= mod->type_count ||
            nv_gep_layout_rec(mod->types, mod->type_count,
                              mod->globals[gi].type_id, 0u, anc, &layout) !=
                NVMTL_AIR_DECODE_OK ||
            layout.size == 0u || layout.size > NV_STATIC_MEM_MAX_GLOBAL_BYTES ||
            mem->total > NV_STATIC_MEM_MAX_TOTAL_BYTES - (uint32_t)layout.size)
            return 0;
        if (!mem->bytes) {
            mem->bytes = (uint8_t *)calloc(NV_STATIC_MEM_MAX_TOTAL_BYTES, 1u);
            mem->known = (uint8_t *)calloc(NV_STATIC_MEM_MAX_TOTAL_BYTES, 1u);
            if (!mem->bytes || !mem->known) {
                free(mem->bytes);
                free(mem->known);
                mem->bytes = NULL;
                mem->known = NULL;
                return 0;
            }
        }
        mem->offset[gi] = mem->total;
        mem->size[gi] = (uint32_t)layout.size;
        /* A zeroinitializer/null global starts with every byte known zero. */
        const nvmtl_air_sem_const_t *init =
            nv_sem_const_from_value(mod, mod->globals[gi].initializer_value_id);
        if (init && init->kind == NVMTL_AIR_SEM_CONST_NULL && init->bits == 0u)
            memset(mem->known + mem->total, 1, (size_t)layout.size);
        mem->total += (uint32_t)layout.size;
    }
    *offset = mem->offset[gi];
    *size = mem->size[gi];
    return 1;
}

/* Byte width and semantic bit width of a scalar or small vector store/load
 * type. Returns 0 for aggregate or unsupported layouts. */
static int nv_static_value_bytes(const nvmtl_air_sem_module_t *mod, uint32_t type_id,
                                 uint32_t *bytes, uint32_t *bits)
{
    uint32_t width = 0u;
    if (nv_static_type_bits(mod, type_id, &width) && width >= 1u && width <= 64u) {
        *bytes = (width + 7u) / 8u;
        *bits = width;
        return 1;
    }
    nv_gep_layout_t layout;
    uint32_t anc[NV_DCONST_MAX_GEP_DEPTH];
    if (type_id >= mod->type_count ||
        nv_gep_layout_rec(mod->types, mod->type_count, type_id, 0u, anc, &layout) !=
            NVMTL_AIR_DECODE_OK ||
        layout.size == 0u || layout.size > 8u)
        return 0;
    *bytes = (uint32_t)layout.size;
    *bits = *bytes * 8u;
    return 1;
}

/* Resolve a validated constant-GEP pointer to its addrspace(2) base global
 * and bounded byte offset. */
static int nv_static_const_gep_base(const nvmtl_air_sem_module_t *mod,
                                    nvmtl_air_sem_value_t v,
                                    uint32_t *global_index, uint64_t *offset)
{
    if (v.kind != NVMTL_AIR_SEM_VALUE_CONSTANT || v.index >= mod->const_count)
        return 0;
    const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, v.index);
    if (c->kind != NVMTL_AIR_SEM_CONST_GEP ||
        c->gep_base_value_id >= mod->value_count ||
        c->gep_pointee_type_id >= mod->type_count)
        return 0;
    const nvmtl_air_sem_value_t *base = nv_sem_mod_value(mod, c->gep_base_value_id);
    if (base->kind != NVMTL_AIR_SEM_VALUE_GLOBALVAR ||
        base->index >= mod->global_count ||
        mod->globals[base->index].addrspace != 2u)
        return 0;
    *global_index = base->index;
    *offset = c->gep_offset;
    return 1;
}

static int nv_static_mem_write(nv_static_mem_t *mem, const nvmtl_air_sem_module_t *mod,
                               uint32_t gi, uint64_t byte_offset, uint32_t type_id,
                               uint64_t bits)
{
    uint32_t base = 0u, size = 0u, bytes = 0u, vbits = 0u;
    if (!nv_static_value_bytes(mod, type_id, &bytes, &vbits) || bytes == 0u || bytes > 8u ||
        byte_offset > UINT32_MAX || !nv_static_mem_region(mem, mod, gi, &base, &size))
        return 0;
    if (byte_offset > (uint64_t)size || (uint64_t)bytes > (uint64_t)size - byte_offset)
        return 0;
    const uint64_t mask = vbits >= 64u ? UINT64_MAX : ((UINT64_C(1) << vbits) - 1u);
    bits &= mask;
    for (uint32_t k = 0u; k < bytes; k++) {
        mem->bytes[base + (uint32_t)byte_offset + k] = (uint8_t)(bits >> (8u * k));
        mem->known[base + (uint32_t)byte_offset + k] = 1u;
    }
    return 1;
}

static nv_static_int_t nv_static_mem_read(const nv_static_mem_t *mem,
                                          const nvmtl_air_sem_module_t *mod,
                                          uint32_t gi, uint64_t byte_offset,
                                          uint32_t type_id)
{
    nv_static_int_t out = {0};
    uint32_t bytes = 0u, vbits = 0u;
    if (!mem || !mem->bytes || gi >= mod->global_count || mem->size[gi] == 0u ||
        byte_offset > UINT32_MAX ||
        !nv_static_value_bytes(mod, type_id, &bytes, &vbits) || bytes == 0u || bytes > 8u)
        return out;
    const uint32_t base = mem->offset[gi];
    const uint32_t size = mem->size[gi];
    if (byte_offset > (uint64_t)size || (uint64_t)bytes > (uint64_t)size - byte_offset)
        return out;
    uint64_t bits = 0u;
    for (uint32_t k = 0u; k < bytes; k++) {
        const uint32_t at = base + (uint32_t)byte_offset + k;
        if (!mem->known[at]) return out;
        bits |= (uint64_t)mem->bytes[at] << (8u * k);
    }
    const uint64_t mask = vbits >= 64u ? UINT64_MAX : ((UINT64_C(1) << vbits) - 1u);
    out.bits = bits & mask;
    out.known_mask = UINT64_MAX;
    return out;
}

static int nv_static_type_bits(const nvmtl_air_sem_module_t *mod,
                               uint32_t type_id, uint32_t *bits)
{
    if (nv_sem_type_int_bits(mod, type_id, bits))
        return *bits <= 64u;
    if (type_id >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[type_id];
    if (t->kind != NVMTL_AIR_SEM_TYPE_VECTOR ||
        (t->elem_count != 2u && t->elem_count != 4u) ||
        t->elem_type >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *e = &mod->types[t->elem_type];
    if (e->kind != NVMTL_AIR_SEM_TYPE_INTEGER || e->int_bits != 8u) return 0;
    *bits = t->elem_count * 8u;
    return 1;
}

/* Track G18: exact scalar integer width of a static-fold operand. Operands
 * carry their resolved type id; constants also expose their declared type. */
static int nv_static_operand_int_bits(const nvmtl_air_sem_module_t *mod,
                                      const nvmtl_air_sem_value_t *v,
                                      uint32_t *bits)
{
    if (!v) return 0;
    if (v->type_id < mod->type_count && nv_sem_type_int_bits(mod, v->type_id, bits))
        return 1;
    if (v->kind == NVMTL_AIR_SEM_VALUE_CONSTANT && v->index < mod->const_count)
        return nv_sem_type_int_bits(mod, (*nv_sem_const_at(mod, v->index)).type_id, bits);
    return 0;
}

static nv_static_int_t nv_static_operand(const nvmtl_air_sem_module_t *mod,
                                         const nv_static_int_t *values,
                                         nvmtl_air_sem_value_t v)
{
    if (v.kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION && v.index < NVMTL_AIR_SEM_MAX_SCALABLE_INSTRS)
        return values[v.index];
    if (v.kind == NVMTL_AIR_SEM_VALUE_CONSTANT && v.index < mod->const_count) {
        const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, v.index);
        uint32_t width;
        if (c->executable && nv_static_type_bits(mod, c->type_id, &width)) {
            if (c->kind == NVMTL_AIR_SEM_CONST_INTEGER || c->kind == NVMTL_AIR_SEM_CONST_NULL)
                return (nv_static_int_t){c->bits, UINT64_MAX};
            if (c->kind == NVMTL_AIR_SEM_CONST_VECTOR && c->elem_count <= 4u) {
                uint64_t bits = 0u;
                for (uint32_t i = 0u; i < c->elem_count; i++)
                    bits |= (c->elem_bits[i] & UINT64_C(0xff)) << (i * 8u);
                return (nv_static_int_t){bits, UINT64_MAX};
            }
        }
    }
    return (nv_static_int_t){0};
}

static nv_static_int_t nv_static_fold(const nvmtl_air_sem_module_t *mod,
                                      const nvmtl_air_sem_inst_t *in,
                                      const nv_static_int_t *values,
                                      const nv_static_int_t *globals,
                                      const nv_static_mem_t *mem, int ctor)
{
    uint32_t width;
    if (!nv_static_type_bits(mod, in->type_id, &width) || !width || width > 64u)
        return (nv_static_int_t){0};
    if (in->kind == NVMTL_AIR_SEM_INST_LOAD && in->operand_count >= 1u) {
        const nvmtl_air_sem_value_t ptr = in->operands[0];
        if (ptr.kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR &&
            ptr.index < mod->global_count) {
            if (globals[ptr.index].known_mask == UINT64_MAX)
                return globals[ptr.index];
            /* Track G20-D2: a global written only through constant-GEP byte
             * stores resolves from the byte-granular model. */
            return nv_static_mem_read(mem, mod, ptr.index, 0u, in->type_id);
        }
        uint32_t gi = 0u;
        uint64_t off = 0u;
        if (nv_static_const_gep_base(mod, ptr, &gi, &off))
            return nv_static_mem_read(mem, mod, gi, off, in->type_id);
        return (nv_static_int_t){0};
    }
    const nv_static_int_t a = nv_static_operand(mod, values, in->operands[0]);
    const nv_static_int_t b = nv_static_operand(mod, values, in->operands[1]);
    const uint64_t mask = width == 64u ? UINT64_MAX : (UINT64_MAX >> (64u - width));
    const uint64_t both_known = a.known_mask & b.known_mask;
    if (ctor && in->kind == NVMTL_AIR_SEM_INST_CALL && in->operand_count > 1u) {
        const nvmtl_air_sem_value_t arg = in->operands[1];
        if (arg.kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR &&
            arg.index < mod->global_count && globals[arg.index].known_mask == UINT64_MAX)
            return (nv_static_int_t){globals[arg.index].bits != 0u, UINT64_MAX};
        if (b.known_mask == UINT64_MAX)
            return (nv_static_int_t){b.bits != 0u, UINT64_MAX};
    }
    if (in->kind == NVMTL_AIR_SEM_INST_CAST && in->opcode == NVMTL_AIR_SEM_CAST_TRUNC)
        return (nv_static_int_t){a.bits & mask, a.known_mask | ~mask};
    if (in->kind == NVMTL_AIR_SEM_INST_CAST && in->opcode == NVMTL_AIR_SEM_CAST_ZEXT) {
        uint32_t sw = 0u;
        if (!nv_static_operand_int_bits(mod, &in->operands[0], &sw) ||
            sw == 0u || sw >= 64u || sw >= width)
            return (nv_static_int_t){0};
        const uint64_t smask = UINT64_MAX >> (64u - sw);
        const uint64_t known = (a.known_mask & smask) | ~smask;
        return (nv_static_int_t){(a.bits & smask) & mask & known, known};
    }
    /* Track G20-D1: a select whose condition folded to a constant returns the
     * chosen arm, including pointer-valued selects (real AIR selects a
     * constant-buffer argument against its zero-offset default global). */
    if (in->kind == NVMTL_AIR_SEM_INST_SELECT && in->operand_count == 3u) {
        const nv_static_int_t c = nv_static_operand(mod, values, in->operands[0]);
        if (c.known_mask != UINT64_MAX) return (nv_static_int_t){0};
        return nv_static_operand(mod, values, in->operands[c.bits ? 1u : 2u]);
    }
    switch (in->kind) {
    /* Propagate the zero and one bits from constant feature masks through
     * the runtime enabledFeatures expression before pruning resource uses. */
    case NVMTL_AIR_SEM_INST_ADD:
        return (nv_static_int_t){(a.bits + b.bits) & mask, both_known | ~mask};
    case NVMTL_AIR_SEM_INST_SUB:
        return (nv_static_int_t){(a.bits - b.bits) & mask, both_known | ~mask};
    case NVMTL_AIR_SEM_INST_MUL:
        return (nv_static_int_t){(a.bits * b.bits) & mask, both_known | ~mask};
    case NVMTL_AIR_SEM_INST_AND:
        return (nv_static_int_t){a.bits & b.bits,
            both_known | (a.known_mask & ~a.bits) | (b.known_mask & ~b.bits) | ~mask};
    case NVMTL_AIR_SEM_INST_OR:
        return (nv_static_int_t){a.bits | b.bits, both_known | a.bits | b.bits | ~mask};
    case NVMTL_AIR_SEM_INST_XOR:
        return (nv_static_int_t){(a.bits ^ b.bits) & both_known, both_known | ~mask};
    case NVMTL_AIR_SEM_INST_LSHR:
        if (b.known_mask == UINT64_MAX && b.bits < width)
            return (nv_static_int_t){a.bits >> b.bits,
                (a.known_mask >> b.bits) | ~(UINT64_MAX >> b.bits)};
        break;
    case NVMTL_AIR_SEM_INST_CMP: {
        /* Track G20-D1: the static initializer uses every signed and unsigned
         * integer predicate (layout/feature comparisons), not only eq/ne. */
        uint32_t ow = 0u;
        if (!nv_static_operand_int_bits(mod, &in->operands[0], &ow) || ow == 0u || ow > 64u)
            break;
        const uint64_t omask = ow == 64u ? UINT64_MAX : (UINT64_MAX >> (64u - ow));
        const uint64_t differ = (a.bits ^ b.bits) & both_known;
        int result = 0;
        if (in->opcode == 32u || in->opcode == 33u) {
            if (!(differ || both_known == UINT64_MAX)) break;
            result = (differ == 0u) == (in->opcode == 32u);
        } else if (in->opcode >= 34u && in->opcode <= 41u) {
            if (a.known_mask != UINT64_MAX || b.known_mask != UINT64_MAX) break;
            const uint64_t av = a.bits & omask, bv = b.bits & omask;
            const uint64_t sign = UINT64_C(1) << (ow - 1u);
            const int64_t as = (av & sign) ? (int64_t)(av | ~omask) : (int64_t)av;
            const int64_t bs = (bv & sign) ? (int64_t)(bv | ~omask) : (int64_t)bv;
            switch (in->opcode) {
            case 34u: result = av > bv; break;
            case 35u: result = av >= bv; break;
            case 36u: result = av < bv; break;
            case 37u: result = av <= bv; break;
            case 38u: result = as > bs; break;
            case 39u: result = as >= bs; break;
            case 40u: result = as < bs; break;
            case 41u: result = as <= bs; break;
            default: break;
            }
        } else break;
        return (nv_static_int_t){(uint64_t)result, UINT64_MAX};
    }
    }
    return (nv_static_int_t){0};
}

static int nv_static_eval_ctor(const nvmtl_air_sem_module_t *mod,
                               const nvmtl_air_static_spec_t *specs, uint32_t count,
                               nv_static_int_t *globals, nv_static_mem_t *mem)
{
    const uint32_t ctor_index = nv_sem_static_ctor_index(mod);
    if (ctor_index == NVMTL_AIR_SEM_NO_INDEX || ctor_index == mod->air_entry_function)
        return 0;
    const nvmtl_air_sem_function_t *ctor = &mod->functions[ctor_index];
    nv_static_int_t values[NVMTL_AIR_SEM_MAX_SCALABLE_INSTRS] = {{0}};
    uint8_t matched[NVMTL_AIR_STATIC_MAX_SPECS] = {0};
    uint8_t fc_defined[NVMTL_AIR_SEM_MAX_GLOBALS] = {0};
    for (uint32_t i = 0; i < mod->md_named_count; i++) {
        const nvmtl_air_sem_md_named_t *b = &mod->md_named[i];
        if (strcmp(b->name, "air.function_constants") != 0) continue;
        if (b->ref_count == 0u || b->ref_count > NVMTL_AIR_SEM_MAX_GLOBALS ||
            (uint64_t)b->ref_offset + b->ref_count > mod->md_named_ref_count) return 0;
        for (uint32_t j = 0; j < b->ref_count; j++) {
            const nvmtl_air_sem_md_t *md = nv_sem_md_as_node(mod, mod->md_named_refs[b->ref_offset + j]);
            int32_t index;
            if (!md || md->operand_count != 5u ||
                !nv_sem_md_i32(mod, md->operands[3], &index) ||
                md->operands[4] < 0 ||
                (uint32_t)md->operands[4] >= mod->md_count || index < 0) return 0;
            const uint32_t gi = nv_sem_static_md_global(mod, md->operands[0]);
            const uint32_t metadata_type = gi < mod->global_count
                ? nv_sem_static_fc_type(mod, &mod->globals[gi], md->operands[1]) : 0u;
            if (gi >= mod->global_count || !metadata_type) return 0;
            const nvmtl_air_sem_md_t *required_md =
                &mod->metadata[(uint32_t)md->operands[4]];
            const nvmtl_air_sem_const_t *required_const =
                required_md->kind == NVMTL_AIR_SEM_MD_VALUE
                    ? nv_sem_const_from_value(mod, required_md->value_id) : NULL;
            if (!required_const ||
                !nv_sem_type_is_int(mod, required_md->value_type_id, 1u) ||
                required_const->type_id != required_md->value_type_id ||
                ((required_const->kind != NVMTL_AIR_SEM_CONST_INTEGER ||
                  required_const->bits > 1u) &&
                 required_const->kind != NVMTL_AIR_SEM_CONST_NULL)) return 0;
            const int required = required_const->bits != 0u;
            uint32_t spec_index = count;
            for (uint32_t k = 0; k < count; k++) {
                if (specs[k].index == (uint32_t)index) spec_index = k;
            }
            if (spec_index == count) {
                if (required) return 0;
                globals[gi] = (nv_static_int_t){0u, UINT64_MAX};
            } else {
                const nvmtl_air_static_spec_t *spec = &specs[spec_index];
                const uint32_t bytes = nv_sem_static_fc_bytes(spec->data_type);
                if (matched[spec_index] || spec->data_type != metadata_type ||
                    spec->byte_size != bytes || bytes == 0u) return 0;
                uint64_t packed = 0u;
                for (uint32_t byte = 0u; byte < bytes; byte++)
                    packed |= (uint64_t)spec->value[byte] << (byte * 8u);
                if (metadata_type == NULLARC_AIR_NIR_FC_TYPE_BOOL && packed > 1u) return 0;
                globals[gi] = (nv_static_int_t){packed, UINT64_MAX};
                matched[spec_index] = 1u;
                fc_defined[gi] = 1u;
            }
        }
    }
    for (uint32_t k = 0u; k < count; k++)
        if (!matched[k]) return 0;
    nv_cfg_block_t cfg[NVMTL_AIR_SEM_MAX_STATIC_BLOCKS] = {{0}};
    uint32_t order[NVMTL_AIR_SEM_MAX_STATIC_BLOCKS] = {0};
    if (ctor->block_count == 0u || ctor->block_count > NVMTL_AIR_SEM_MAX_STATIC_BLOCKS ||
        nv_cfg_order(mod, ctor, cfg, order) != NVMTL_AIR_DECODE_OK)
        return 0;
    uint8_t reachable[NVMTL_AIR_SEM_MAX_STATIC_BLOCKS] = {0};
    uint32_t pred[NVMTL_AIR_SEM_MAX_STATIC_BLOCKS] = {0};
    reachable[0] = 1u;
    for (uint32_t oi = 0u; oi < ctor->block_count; oi++) {
        const uint32_t block = order[oi];
        if (!reachable[block]) continue;
        for (uint32_t i = cfg[block].start; i < cfg[block].end; i++) {
            const nvmtl_air_sem_inst_t *in = nv_sem_fn_inst(mod, ctor, i);
            if (!in) return 0;
            if (in->kind == NVMTL_AIR_SEM_INST_STORE) {
                if (in->operand_count < 2u) return 0;
                const nvmtl_air_sem_value_t ptr = in->operands[1];
                const nv_static_int_t v = nv_static_operand(mod, values, in->operands[0]);
                if (v.known_mask != UINT64_MAX) return 0;
                if (ptr.kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR) {
                    if (ptr.index >= mod->global_count) return 0;
                    globals[ptr.index] = v;
                    /* Keep the byte model coherent with direct scalar stores
                     * so a later constant-GEP load observes the same value. */
                    (void)nv_static_mem_write(mem, mod, ptr.index, 0u, in->type_id, v.bits);
                    continue;
                }
                /* Track G20-D2: bounded constant-GEP byte-offset store into a
                 * struct/array global (real QuartzCore static constructors
                 * initialize one config struct field by field). */
                uint32_t gi = 0u;
                uint64_t off = 0u;
                if (!nv_static_const_gep_base(mod, ptr, &gi, &off) ||
                    !nv_static_mem_write(mem, mod, gi, off, in->type_id, v.bits))
                    return 0;
                continue;
            }
            if (in->kind == NVMTL_AIR_SEM_INST_BR || in->kind == NVMTL_AIR_SEM_INST_CBR) {
                uint32_t target = 0u;
                if (in->kind == NVMTL_AIR_SEM_INST_BR) {
                    target = in->operands[0].index;
                } else {
                    const nv_static_int_t cond = nv_static_operand(mod, values, in->operands[0]);
                    if (cond.known_mask != UINT64_MAX) return 0;
                    target = in->operands[cond.bits ? 1u : 2u].index;
                }
                if (target >= ctor->block_count) return 0;
                reachable[target] = 1u;
                pred[target] = block;
                continue;
            }
            if (in->kind == NVMTL_AIR_SEM_INST_PHI) {
                /* Track G20-D1: the constructor's diamond computes a mask in
                 * one arm and merges it with a zero constant, so fold the arm
                 * whose predecessor is the reachable edge. */
                int found = 0;
                for (uint32_t q = 0u; q < in->operand_count; q++) {
                    nvmtl_air_sem_value_t pv = {0};
                    uint32_t pb = 0u;
                    if (!nv_phi_get_arm(mod, in, q, &pv, &pb)) return 0;
                    if (!reachable[pb] || pb != pred[block]) continue;
                    values[i] = nv_static_operand(mod, values, pv);
                    found = 1;
                    break;
                }
                if (!found) return 0;
            } else if (in->kind == NVMTL_AIR_SEM_INST_CALL && in->operand_count > 1u) {
                const uint32_t gi = nv_sem_fc_gep_global(mod, &in->operands[1]);
                if (gi != NVMTL_AIR_SEM_NO_INDEX) {
                    values[i] = (nv_static_int_t){fc_defined[gi], UINT64_MAX};
                    continue;
                }
                values[i] = nv_static_fold(mod, in, values, globals, mem, 1);
            } else {
                values[i] = nv_static_fold(mod, in, values, globals, mem, 1);
            }
            if (values[i].known_mask != UINT64_MAX) return 0;
        }
    }
    if (!reachable[ctor->block_count - 1u]) return 0;
    return 1;
}

static int nv_static_resource_metadata(nvmtl_air_sem_module_t *mod, const nv_static_int_t *globals,
                                       const uint8_t *live_params)
{
    if (mod->air_inputs_node >= mod->md_count) return 0;
    /* Track G20-D2: compositor fragment output descriptors carry a
     * function-constant predicate (`!"air.function_constant", !{ptr @gN, ...}`).
     * Specialization strips it so the canonical render-target descriptor
     * matches the graphics output contract and the predicate global is not
     * left as a dangling metadata reference. */
    if (mod->air_outputs_node >= mod->md_count) return 0;
    nvmtl_air_sem_md_t *outs = &mod->metadata[mod->air_outputs_node];
    for (uint32_t j = 0; j < outs->operand_count; j++) {
        int32_t id = -1;
        if (!nv_sem_md_operand_at(mod, outs, j, &id) || !nv_sem_md_as_node(mod, id)) return 0;
        nvmtl_air_sem_md_t *d = &mod->metadata[id];
        if (d->operand_count < 3u ||
            !nv_sem_md_str_eq(mod, d->operands[0], "air.function_constant"))
            continue;
        const nvmtl_air_sem_md_t *p = nv_sem_md_as_node(mod, d->operands[1]);
        if (!p || p->operand_count != 3u) return 0;
        const uint32_t gi = nv_sem_static_md_global(mod, p->operands[0]);
        if (gi >= mod->global_count || globals[gi].known_mask != UINT64_MAX) return 0;
        const uint32_t n = d->operand_count - 2u;
        for (uint32_t k = 0u; k < n; k++) {
            int32_t operand;
            if (!nv_sem_md_operand_at(mod, d, k + 2u, &operand) ||
                !nv_sem_md_operand_set(mod, d, k, operand)) return 0;
        }
        d->operand_count = n;
        if (n <= NVMTL_AIR_SEM_MAX_MD_OPERANDS)
            d->node_operand_offset = NVMTL_AIR_SEM_NO_INDEX;
    }
    nvmtl_air_sem_md_t *args = &mod->metadata[mod->air_inputs_node];
    /* Track G20-D2: real compositor fragment modules list up to 48 argument
     * descriptors; the scalable metadata tail pool holds operands past the
     * inline 16-slot array and is read/written through the accessors. */
    for (uint32_t j = 0; j < args->operand_count; j++) {
        int32_t id, param;
        if (!nv_sem_md_operand_at(mod, args, j, &id) || !nv_sem_md_as_node(mod, id)) return 0;
        nvmtl_air_sem_md_t *d = &mod->metadata[id];
        if (!nv_sem_md_str_eq(mod, d->operands[1], "air.function_constant")) continue;
        const nvmtl_air_sem_md_t *p = nv_sem_md_as_node(mod, d->operands[2]);
        if (!p || !nv_sem_md_i32(mod, d->operands[0], &param) || param < 0 ||
            (uint32_t)param >= NVMTL_AIR_SEM_MAX_PARAMS) return 0;
        const uint32_t gi = nv_sem_static_md_global(mod, p->operands[0]);
        if (gi >= mod->global_count || globals[gi].known_mask != UINT64_MAX) return 0;
        const int enabled = globals[gi].bits != 0u;
        if (!enabled && live_params[param]) return 0;
        if (!live_params[param]) {
            uint32_t unused = 0u;
            for (; unused < mod->md_count; unused++)
                if (nv_sem_md_str_eq(mod, (int32_t)unused, "air.arg_unused")) break;
            if (unused == mod->md_count) {
                /* Track G20-D1: real AIR modules that never mark an argument
                 * unused do not declare the string; append it to the temporary
                 * specialized copy so a pruned parameter stays expressible. */
                if (mod->md_count >= NVMTL_AIR_SEM_MAX_METADATA) return 0;
                nvmtl_air_sem_md_t *nm = &mod->metadata[mod->md_count];
                memset(nm, 0, sizeof *nm);
                nm->kind = NVMTL_AIR_SEM_MD_STRING;
                snprintf(nm->string, sizeof nm->string, "%s", "air.arg_unused");
                unused = mod->md_count++;
            }
            d->operands[1] = (int32_t)unused;
            d->operand_count = 2u;
            d->node_operand_offset = NVMTL_AIR_SEM_NO_INDEX;
            continue;
        }
        if (d->operand_count < 3u || p->operand_count != 3u) return 0;
        const uint32_t n = d->operand_count - 2u;
        for (uint32_t k = 1u; k < n; k++) {
            int32_t operand;
            if (!nv_sem_md_operand_at(mod, d, k + 2u, &operand) ||
                !nv_sem_md_operand_set(mod, d, k, operand)) return 0;
        }
        d->operand_count = n;
        if (n <= NVMTL_AIR_SEM_MAX_MD_OPERANDS)
            d->node_operand_offset = NVMTL_AIR_SEM_NO_INDEX;
    }
    return 1;
}

typedef struct {
    nv_static_int_t values[NVMTL_AIR_SEM_MAX_SCALABLE_INSTRS];
    nvmtl_air_sem_value_t aliases[NVMTL_AIR_SEM_MAX_SCALABLE_INSTRS];
    nvmtl_air_sem_inst_t insts[NVMTL_AIR_SEM_MAX_SCALABLE_INSTRS];
    uint32_t remap[NVMTL_AIR_SEM_MAX_SCALABLE_INSTRS];
    uint32_t inst_order[NVMTL_AIR_SEM_MAX_SCALABLE_INSTRS];
    uint8_t live[NVMTL_AIR_SEM_MAX_SCALABLE_INSTRS];
    uint8_t params[NVMTL_AIR_SEM_MAX_PARAMS];
    /* Track G20-D2: constant GEP instructions that address an addrspace(2)
     * global at a statically known byte offset (ctor-initialized config
     * structs read back by the entry body). NO_INDEX means not tracked. */
    uint32_t gep_gbase[NVMTL_AIR_SEM_MAX_SCALABLE_INSTRS];
    uint64_t gep_gbytes[NVMTL_AIR_SEM_MAX_SCALABLE_INSTRS];
    nv_cfg_block_t cfg[NVMTL_AIR_SEM_MAX_SCALABLE_BLOCKS];
    uint32_t block_order[NVMTL_AIR_SEM_MAX_SCALABLE_BLOCKS];
    uint32_t blocks[NVMTL_AIR_SEM_MAX_SCALABLE_BLOCKS];
    uint8_t reachable[NVMTL_AIR_SEM_MAX_SCALABLE_BLOCKS];
    uint32_t inst_count;
} nv_static_body_t;

static nvmtl_air_sem_value_t nv_static_alias(const nv_static_body_t *body, nvmtl_air_sem_value_t v)
{
    if (v.kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION && body->aliases[v.index].kind)
        return body->aliases[v.index];
    return v;
}

static int nv_static_has_edge(const nvmtl_air_sem_module_t *mod, const nv_static_body_t *body,
                              uint32_t from, uint32_t to)
{
    if (!body->reachable[from]) return 0;
    const nvmtl_air_sem_inst_t *branch = &body->insts[body->cfg[from].end - 1u];
    for (uint32_t edge = 0u; edge < nv_sem_successors(branch); edge++)
        if (nv_sem_successor(mod, branch, edge) == to) return 1;
    return 0;
}

/* Track G20-D2: resolve a GEP instruction whose base is an addrspace(2)
 * global (directly, through an earlier tracked GEP, or through a validated
 * constant-GEP pointer) and whose indices are all integer constants, giving
 * the exact byte offset within that global. The ctor-initialized config
 * struct is read back this way. Any non-constant index, unsupported step or
 * type mismatch returns 0 and the instruction stays dynamic. */
static int nv_static_gep_track(const nvmtl_air_sem_module_t *mod,
                               const nv_static_body_t *body, uint32_t i,
                               uint32_t *out_global, uint64_t *out_offset)
{
    const nvmtl_air_sem_inst_t *gep = &body->insts[i];
    if (gep->kind != NVMTL_AIR_SEM_INST_GEP || gep->operand_count < 2u ||
        gep->addrspace != 2u || gep->elem_type_id >= mod->type_count ||
        gep->type_id >= mod->type_count ||
        mod->types[gep->type_id].kind != NVMTL_AIR_SEM_TYPE_POINTER)
        return 0;
    const nvmtl_air_sem_value_t *base = nullarc_sem_inst_operand(mod, gep, 0);
    if (!base) return 0;
    uint32_t gi = NVMTL_AIR_SEM_NO_INDEX;
    uint64_t off = 0u;
    if (base->kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR) {
        if (base->index >= mod->global_count ||
            mod->globals[base->index].addrspace != 2u)
            return 0;
        gi = base->index;
    } else if (base->kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION) {
        if (base->index >= i || body->gep_gbase[base->index] == NVMTL_AIR_SEM_NO_INDEX)
            return 0;
        gi = body->gep_gbase[base->index];
        off = body->gep_gbytes[base->index];
    } else if (base->kind == NVMTL_AIR_SEM_VALUE_CONSTANT) {
        if (!nv_static_const_gep_base(mod, *base, &gi, &off)) return 0;
    } else {
        return 0;
    }
    uint32_t type = gep->elem_type_id;
    for (uint32_t k = 1u; k < gep->operand_count; k++) {
        const nvmtl_air_sem_value_t *iv = nullarc_sem_inst_operand(mod, gep, k);
        if (!iv || iv->kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
            iv->index >= mod->const_count)
            return 0;
        const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, iv->index);
        if (!c || (c->kind != NVMTL_AIR_SEM_CONST_INTEGER &&
                   c->kind != NVMTL_AIR_SEM_CONST_NULL) ||
            c->signed_value < 0 || type >= mod->type_count)
            return 0;
        const uint64_t index = (uint64_t)c->signed_value;
        const nvmtl_air_sem_type_t *t = &mod->types[type];
        uint64_t step = 0u;
        if (k > 1u && t->kind == NVMTL_AIR_SEM_TYPE_STRUCT) {
            if (index >= t->field_count ||
                nv_gep_struct_field(mod->types, mod->type_count, type,
                                    (uint32_t)index, &step, &type) !=
                    NVMTL_AIR_DECODE_OK)
                return 0;
        } else {
            nv_gep_layout_t layout;
            uint32_t anc[NV_DCONST_MAX_GEP_DEPTH];
            if (k > 1u) {
                if (t->kind == NVMTL_AIR_SEM_TYPE_ARRAY) {
                    if (index >= t->array_len) return 0;
                    type = t->elem_type;
                } else if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR) {
                    if (index >= t->elem_count) return 0;
                    type = t->elem_type;
                } else {
                    return 0;
                }
            }
            if (type >= mod->type_count ||
                nv_gep_layout_rec(mod->types, mod->type_count, type, 0u,
                                  anc, &layout) != NVMTL_AIR_DECODE_OK ||
                layout.align == 0u || layout.size % layout.align != 0u ||
                !nv_gep_checked_mul(index, layout.size, &step))
                return 0;
        }
        if (!nv_gep_checked_add(off, step, &off) || off > UINT32_MAX) return 0;
    }
    const uint32_t pointee = mod->types[gep->type_id].pointee_type;
    if (pointee != NVMTL_AIR_SEM_NO_INDEX && pointee != type) return 0;
    *out_global = gi;
    *out_offset = off;
    return 1;
}

static int nv_static_plan_inst(nvmtl_air_sem_module_t *mod, const nv_static_int_t *globals,
                               const nv_static_mem_t *mem,
                               nv_static_body_t *body, uint32_t block, uint32_t i, int *dynamic)
{
    nvmtl_air_sem_inst_t *in = &body->insts[i];
    if (in->kind == NVMTL_AIR_SEM_INST_STORE) {
        /* Track G20-D2: a private-memory (addrspace 0) store to an alloca or
         * derived local pointer is a live side effect that stays in the
         * specialized body. Global stores are handled by the constructor. */
        if (in->addrspace != 0u || in->operand_count < 2u ||
            in->operands[1].kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION ||
            in->operands[1].index >= i)
            return 0;
        body->live[i] = 1u;
        return 1;
    }
    if (in->kind == NVMTL_AIR_SEM_INST_PHI && in->operand_count > 2u) {
        for (uint32_t j = 0u; j < in->operand_count; j++) {
            nv_phi_arm_t *arm = nv_phi_mutable_arm(mod, in, j);
            if (!arm) return 0;
            arm->value = nv_static_alias(body, arm->value);
        }
    } else {
        /* Track G20-D2: wide instructions (GEP with >3 indices, CALL with
         * >3 arguments) store operands past slot 4 in the scalable extra pool;
         * alias every operand through the accessor. */
        for (uint32_t j = 0u; j < in->operand_count; j++) {
            const nvmtl_air_sem_value_t *op = nullarc_sem_inst_operand(mod, in, j);
            if (!op || !nv_sem_inst_operand_set(mod, in, j, nv_static_alias(body, *op)))
                return 0;
        }
    }
    if (in->kind == NVMTL_AIR_SEM_INST_SAMPLE_COLOR) {
        nvmtl_air_sem_value_t sample = in->operands[0];
        if (sample.kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION || sample.index >= i) return 0;
        nvmtl_air_sem_inst_t *call = &body->insts[sample.index];
        if (call->kind != NVMTL_AIR_SEM_INST_CALL || call->opcode != 2u) return 0;
        /* Lower an extract of texel color directly to an SSA vector. */
        call->type_id = sample.type_id = in->type_id;
        body->aliases[i] = sample;
    }
    if (in->kind == NVMTL_AIR_SEM_INST_PHI) {
        /* Track G18: filter up to 16 incoming arms by reachable predecessor
         * edges, then normalize back to inline (<=2) or a fresh side-table
         * run (>=3) so block remapping never mutates shared decoded arms. */
        nv_phi_arm_t kept[NVMTL_AIR_SEM_MAX_SCALABLE_PHI_ARMS];
        uint32_t n = 0u;
        for (uint32_t j = 0u; j < in->operand_count; j++) {
            nvmtl_air_sem_value_t pv;
            uint32_t from = 0u;
            if (!nv_phi_get_arm(mod, in, j, &pv, &from)) return 0;
            if (!nv_static_has_edge(mod, body, from, block)) continue;
            /* Track G20-D2: a block with several edges to the same target
             * contributes duplicate (value, block) arms; LLVM IR requires one
             * arm per predecessor block, so keep the first and require the
             * duplicate values to agree. */
            int dup = 0;
            for (uint32_t k = 0u; k < n; k++) {
                if (kept[k].block != from) continue;
                if (kept[k].value.kind != pv.kind || kept[k].value.index != pv.index ||
                    kept[k].value.type_id != pv.type_id) return 0;
                dup = 1;
                break;
            }
            if (dup) continue;
            if (n >= NVMTL_AIR_SEM_MAX_SCALABLE_PHI_ARMS) return 0;
            kept[n].value = pv;
            kept[n].block = from;
            n++;
        }
        if (!n) return 0;
        if (n <= 2u) {
            in->operands[0] = kept[0].value;
            in->align = kept[0].block;
            if (n > 1u) in->operands[1] = kept[1].value;
            in->addrspace = n > 1u ? kept[1].block : 0u;
            in->elem_type_id = 0u;
        } else {
            if (!mod->cfg_storage) return 0;
            const uint32_t start = nv_cfg_priv(mod)->phi_arm_count;
            if (n > NV_PHI_ARM_POOL_SIZE - start) return 0;
            for (uint32_t j = 0u; j < n; j++)
                nv_cfg_priv(mod)->phi_arms[start + j] = kept[j];
            nv_cfg_priv(mod)->phi_arm_count += n;
            in->elem_type_id = start;
            in->align = 0u;
            in->addrspace = 0u;
        }
        in->operand_count = n;
        in->opcode = n;
        if (n == 1u) body->aliases[i] = nv_static_alias(body, kept[0].value);
    }
    if (in->kind == NVMTL_AIR_SEM_INST_SELECT && in->operand_count == 3u) {
        /* Track G20-D1: resolve a constant-condition select to its chosen arm
         * (pointer selects included) so dead arms and their globals drop. */
        const nv_static_int_t c = nv_static_operand(mod, body->values, in->operands[0]);
        if (c.known_mask == UINT64_MAX) {
            nvmtl_air_sem_value_t chosen = in->operands[c.bits ? 1u : 2u];
            chosen = nv_static_alias(body, chosen);
            body->aliases[i] = chosen;
        }
    }
    if (in->kind == NVMTL_AIR_SEM_INST_CBR || in->kind == NVMTL_AIR_SEM_INST_SWITCH) {
        const nvmtl_air_sem_value_t v = in->operands[0];
        const nv_static_int_t cond = nv_static_operand(mod, body->values, v);
        const int literal = v.kind == NVMTL_AIR_SEM_VALUE_CONSTANT;
        if (literal || cond.known_mask == UINT64_MAX) {
            const uint64_t bits = literal ? (*nv_sem_const_at(mod, v.index)).bits : cond.bits;
            uint32_t target;
            if (in->kind == NVMTL_AIR_SEM_INST_SWITCH) {
                uint32_t width;
                if (!nv_sem_type_int_bits(mod, in->type_id, &width)) return 0;
                const nv_switch_case_t *cases = nv_sem_switch_cases(mod, in);
                target = in->operands[1].index;
                for (uint32_t j = 0u; j < in->opcode; j++) {
                    if (cases[j].bits != (bits & nv_width_mask(width))) continue;
                    target = cases[j].target;
                    break;
                }
            } else {
                target = in->operands[bits ? 1u : 2u].index;
            }
            in->operands[0] = (nvmtl_air_sem_value_t){.index = target};
            in->kind = NVMTL_AIR_SEM_INST_BR;
            in->operand_count = 1u;
        } else {
            /* Track G20-D1: real shaders switch over runtime constant-buffer
             * fields (VertexShaderConfig.layout); keep every arm and the full
             * block map instead of refusing the module. */
            *dynamic = 1;
            body->live[i] = 1u;
        }
    }
    if (in->kind == NVMTL_AIR_SEM_INST_GEP) {
        uint32_t gbase = NVMTL_AIR_SEM_NO_INDEX;
        uint64_t gbytes = 0u;
        if (nv_static_gep_track(mod, body, i, &gbase, &gbytes)) {
            body->gep_gbase[i] = gbase;
            body->gep_gbytes[i] = gbytes;
        }
    }
    if (in->kind == NVMTL_AIR_SEM_INST_LOAD && in->operand_count >= 1u) {
        /* Track G20-D2: a load through a tracked constant GEP into a
         * ctor-initialized global folds to the written bytes. */
        const nvmtl_air_sem_value_t op0 = in->operands[0];
        if (op0.kind == NVMTL_AIR_SEM_VALUE_INSTRUCTION && op0.index < i &&
            body->gep_gbase[op0.index] != NVMTL_AIR_SEM_NO_INDEX) {
            body->values[i] = nv_static_mem_read(mem, mod, body->gep_gbase[op0.index],
                                                 body->gep_gbytes[op0.index], in->type_id);
            return 1;
        }
    }
    if (nv_sem_is_branch(in)) {
        for (uint32_t edge = 0u; edge < nv_sem_successors(in); edge++)
            body->reachable[nv_sem_successor(mod, in, edge)] = 1u;
    } else {
        body->values[i] = nv_static_fold(mod, in, body->values, globals, mem, 0);
    }
    return 1;
}

static int nv_static_plan_body(nvmtl_air_sem_module_t *mod, const nvmtl_air_sem_function_t *fn,
                               const nv_static_int_t *globals, const nv_static_mem_t *mem,
                               nv_static_body_t *body, uint32_t *block_count)
{
    if (nv_cfg_order(mod, fn, body->cfg, body->block_order)) return 0;
    uint32_t count = 0u;
    int dynamic = 0;
    body->reachable[0] = 1u;
    for (uint32_t j = 0u; j < fn->block_count; j++) {
        const uint32_t block = body->block_order[j];
        if (!body->reachable[block]) continue;
        body->blocks[block] = count++;
        for (uint32_t i = body->cfg[block].start; i < body->cfg[block].end; i++) {
            body->inst_order[body->inst_count++] = i;
            body->insts[i] = *nv_sem_fn_inst(mod, fn, i);
            body->gep_gbase[i] = NVMTL_AIR_SEM_NO_INDEX;
            body->gep_gbytes[i] = 0u;
            if (!nv_static_plan_inst(mod, globals, mem, body, block, i, &dynamic)) return 0;
        }
    }
    if (!body->reachable[fn->block_count - 1u]) return 0;
    *block_count = dynamic ? count : 1u;
    return 1;
}

static int nv_static_mark_operand(nv_static_body_t *body, nvmtl_air_sem_value_t v, uint32_t count)
{
    if (v.kind == NVMTL_AIR_SEM_VALUE_ARGUMENT) body->params[v.index] = 1u;
    if (v.kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION) return 1;
    if (v.index >= count || !body->insts[v.index].kind ||
        v.type_id != body->insts[v.index].type_id) return 0;
    if (body->values[v.index].known_mask != UINT64_MAX) body->live[v.index] = 1u;
    return 1;
}

/* Track G20-D2: mutable constant/value slot resolution for the scalable
 * constant table (module const_count exceeds the legacy 256-slot inline table
 * in real QuartzCore modules). */
static nvmtl_air_sem_const_t *nv_static_const_mut(nvmtl_air_sem_module_t *mod,
                                                  uint32_t index)
{
    if (index < NVMTL_AIR_SEM_MAX_CONSTANTS) return &mod->constants[index];
    if (!mod->cfg_storage ||
        index - NVMTL_AIR_SEM_MAX_CONSTANTS >= NVMTL_AIR_SEM_SCALABLE_CONST_OVERFLOW)
        return NULL;
    return &mod->cfg_storage->constants_overflow[index - NVMTL_AIR_SEM_MAX_CONSTANTS];
}

static nvmtl_air_sem_value_t *nv_static_value_mut(nvmtl_air_sem_module_t *mod, uint32_t id)
{
    if (id < NVMTL_AIR_SEM_MAX_VALUES) return &mod->values[id];
    if (!mod->cfg_storage ||
        id - NVMTL_AIR_SEM_MAX_VALUES >= NVMTL_AIR_SEM_SCALABLE_VALUE_OVERFLOW)
        return NULL;
    return &mod->cfg_storage->values_overflow[id - NVMTL_AIR_SEM_MAX_VALUES];
}

static int nv_static_append_const(nvmtl_air_sem_module_t *mod, uint32_t kind,
                                  uint32_t type_id, uint32_t width,
                                  uint64_t bits, uint32_t *const_index)
{
    if (!mod || !const_index || type_id >= mod->type_count) return 0;
    const uint32_t const_cap = mod->scalable_cfg ? NVMTL_AIR_SEM_MAX_SCALABLE_CONSTANTS
                                                 : NVMTL_AIR_SEM_MAX_CONSTANTS;
    const uint32_t value_cap = mod->scalable_cfg ? NVMTL_AIR_SEM_MAX_SCALABLE_VALUES
                                                 : NVMTL_AIR_SEM_MAX_VALUES;
    if (mod->const_count >= const_cap || mod->value_count >= value_cap) return 0;
    nvmtl_air_sem_const_t *c = nv_static_const_mut(mod, mod->const_count);
    nvmtl_air_sem_value_t *v = nv_static_value_mut(mod, mod->value_count);
    if (!c || !v) return 0;
    const uint32_t ci = mod->const_count++;
    const uint32_t vi = mod->value_count++;
    memset(c, 0, sizeof *c);
    c->kind = kind;
    c->type_id = type_id;
    c->bit_width = width;
    c->value_id = vi;
    c->bits = bits;
    c->executable = 1u;
    if (kind == NVMTL_AIR_SEM_CONST_INTEGER) {
        if (width == 64u) {
            c->signed_value = (int64_t)bits;
        } else {
            const uint64_t sign = UINT64_C(1) << (width - 1u);
            c->signed_value = (bits & sign)
                ? (int64_t)(bits | (~UINT64_C(0) << width))
                : (int64_t)bits;
        }
    }
    memset(v, 0, sizeof *v);
    v->kind = NVMTL_AIR_SEM_VALUE_CONSTANT;
    v->type_id = type_id;
    v->index = ci;
    *const_index = ci;
    return 1;
}

static int nv_static_materialize(nvmtl_air_sem_module_t *mod, const nv_static_body_t *body,
                                 nvmtl_air_sem_value_t *v)
{
    if (v->kind != NVMTL_AIR_SEM_VALUE_INSTRUCTION) return 1;
    const nv_static_int_t literal = body->values[v->index];
    if (literal.known_mask != UINT64_MAX) {
        v->index = body->remap[v->index];
        return v->index != NVMTL_AIR_SEM_NO_INDEX;
    }
    uint32_t width;
    if (!nv_static_type_bits(mod, v->type_id, &width) || !width || width > 64u)
        return 0;
    if (nv_sem_type_int_bits(mod, v->type_id, &width)) {
        uint32_t index = 0u;
        if (!nv_static_append_const(mod, NVMTL_AIR_SEM_CONST_INTEGER,
                                    v->type_id, width, literal.bits, &index)) return 0;
        v->kind = NVMTL_AIR_SEM_VALUE_CONSTANT;
        v->index = index;
        return 1;
    }
    const nvmtl_air_sem_type_t *type = &mod->types[v->type_id];
    if (type->kind != NVMTL_AIR_SEM_TYPE_VECTOR || type->elem_count > 4u)
        return 0;
    uint32_t vector_index = 0u;
    if (!nv_static_append_const(mod, NVMTL_AIR_SEM_CONST_VECTOR,
                                v->type_id, width, 0u, &vector_index)) return 0;
    nvmtl_air_sem_const_t *vector = nv_static_const_mut(mod, vector_index);
    if (!vector) return 0;
    vector->elem_type = type->elem_type;
    vector->elem_count = type->elem_count;
    for (uint32_t lane = 0u; lane < type->elem_count; lane++)
        vector->elem_bits[lane] = (literal.bits >> (lane * 8u)) & UINT64_C(0xff);
    v->kind = NVMTL_AIR_SEM_VALUE_CONSTANT;
    v->index = vector_index;
    return 1;
}

static int nv_static_rewrite_body(nvmtl_air_sem_module_t *mod, const nv_static_int_t *globals,
                                  const nv_static_mem_t *mem,
                                  nv_static_body_t *body)
{
    nvmtl_air_sem_function_t *fn = &mod->functions[mod->air_entry_function];
    uint32_t blocks;
    if (!nv_static_plan_body(mod, fn, globals, mem, body, &blocks)) return 0;
    nvmtl_air_sem_value_t ret = {0};
    if (fn->return_const_index == NVMTL_AIR_SEM_NO_INDEX) {
        for (uint32_t i = 0; i < fn->inst_count; i++) {
            const nvmtl_air_sem_inst_t *in = &body->insts[i];
            if (in->kind && in->value_id == fn->return_value_id) {
                ret = nv_static_alias(body, (nvmtl_air_sem_value_t){
                    .kind = NVMTL_AIR_SEM_VALUE_INSTRUCTION, .index = i, .type_id = fn->return_type_id
                });
                break;
            }
        }
        if (!ret.kind || !nv_static_mark_operand(body, ret, fn->inst_count)) return 0;
    }
    for (uint32_t j = body->inst_count; j > 0u;) {
        const uint32_t i = body->inst_order[--j];
        const nvmtl_air_sem_inst_t *in = &body->insts[i];
        if (!body->live[i]) continue;
        for (uint32_t j = 0; j <= (in->kind == NVMTL_AIR_SEM_INST_CALL ? in->opcode : 0u); j++) {
            if (i + j >= fn->inst_count) return 0;
            const nvmtl_air_sem_inst_t *part = &body->insts[i + j];
            if (j && part->kind != NVMTL_AIR_SEM_INST_CALL_ARG_EXT) return 0;
            body->live[i + j] = 1u;
            if (part->kind == NVMTL_AIR_SEM_INST_PHI && part->operand_count > 2u) {
                for (uint32_t k = 0; k < part->operand_count; k++) {
                    nvmtl_air_sem_value_t pv;
                    if (!nv_phi_get_arm(mod, part, k, &pv, NULL) ||
                        !nv_static_mark_operand(body, pv, fn->inst_count)) return 0;
                }
            } else {
                for (uint32_t k = 0; k < part->operand_count; k++) {
                    const nvmtl_air_sem_value_t *op =
                        nullarc_sem_inst_operand(mod, part, k);
                    if (!op || !nv_static_mark_operand(body, *op, fn->inst_count))
                        return 0;
                }
            }
        }
    }
    if (!nv_static_resource_metadata(mod, globals, body->params)) return 0;
    uint32_t n = 0u;
    memset(body->remap, 0xff, sizeof body->remap);
    for (uint32_t j = 0u; j < body->inst_count; j++) {
        const uint32_t i = body->inst_order[j];
        nvmtl_air_sem_inst_t *in = &body->insts[i];
        if (!body->live[i] && !(blocks > 1u && in->kind == NVMTL_AIR_SEM_INST_BR)) continue;
        if (in->kind == NVMTL_AIR_SEM_INST_BR) in->operands[0].index = body->blocks[in->operands[0].index];
        if (in->kind == NVMTL_AIR_SEM_INST_CBR) {
            in->operands[1].index = body->blocks[in->operands[1].index];
            in->operands[2].index = body->blocks[in->operands[2].index];
        }
        if (in->kind == NVMTL_AIR_SEM_INST_SWITCH) {
            /* Track G20-D1: a dynamic switch keeps its case table; remap the
             * default and every case target through the pruned block map. */
            in->operands[1].index = body->blocks[in->operands[1].index];
            if (in->elem_type_id > nv_cfg_priv(mod)->case_count ||
                in->opcode > nv_cfg_priv(mod)->case_count - in->elem_type_id) return 0;
            nv_switch_case_t *cases = nv_cfg_priv(mod)->cases + in->elem_type_id;
            for (uint32_t j = 0u; j < in->opcode; j++)
                cases[j].target = body->blocks[cases[j].target];
        }
        if (in->kind == NVMTL_AIR_SEM_INST_PHI) {
            if (in->operand_count > 2u) {
                for (uint32_t k = 0; k < in->operand_count; k++) {
                    nv_phi_arm_t *arm = nv_phi_mutable_arm(mod, in, k);
                    if (!arm || arm->block >= NVMTL_AIR_SEM_MAX_SCALABLE_BLOCKS) return 0;
                    arm->block = body->blocks[arm->block];
                }
            } else {
                in->align = body->blocks[in->align];
                in->addrspace = body->blocks[in->addrspace];
            }
        }
        if (in->kind == NVMTL_AIR_SEM_INST_PHI && in->operand_count > 2u) {
            for (uint32_t k = 0; k < in->operand_count; k++) {
                nv_phi_arm_t *arm = nv_phi_mutable_arm(mod, in, k);
                if (!arm || !nv_static_materialize(mod, body, &arm->value)) return 0;
            }
        } else {
            for (uint32_t j = 0; j < in->operand_count; j++) {
                const nvmtl_air_sem_value_t *op = nullarc_sem_inst_operand(mod, in, j);
                if (!op) return 0;
                nvmtl_air_sem_value_t mv = *op;
                if (!nv_static_materialize(mod, body, &mv) ||
                    !nv_sem_inst_operand_set(mod, in, j, mv)) return 0;
            }
        }
        body->remap[i] = n;
        if (n < NVMTL_AIR_SEM_MAX_INSTRS) fn->insts[n] = *in;
        else nv_sem_overflow(mod)[fn->overflow_inst_offset + n - NVMTL_AIR_SEM_MAX_INSTRS] = *in;
        n++;
    }
    fn->inst_count = n;
    fn->overflow_inst_count = n > NVMTL_AIR_SEM_MAX_INSTRS ? n - NVMTL_AIR_SEM_MAX_INSTRS : 0u;
    fn->block_count = blocks;
    if (ret.kind) {
        if (!nv_static_materialize(mod, body, &ret)) return 0;
        if (ret.kind == NVMTL_AIR_SEM_VALUE_CONSTANT) fn->return_const_index = ret.index;
        else if (ret.kind == NVMTL_AIR_SEM_VALUE_ARGUMENT) fn->return_value_id = fn->value_base + ret.index;
        else fn->return_value_id = nv_sem_fn_inst(mod, fn, ret.index)->value_id;
    }
    return 1;
}

static int nv_static_specialize_to_text(const nvmtl_air_sem_module_t *mod,
                                        char *out, size_t cap, size_t *len,
                                        nvmtl_air_decode_error_t *err)
{
    if (len) *len = 0u;
    if (out && cap) out[0] = 0;
    if (!out || !cap || !mod->static_specs ||
        mod->static_spec_count > NVMTL_AIR_STATIC_MAX_SPECS ||
        !mod->has_static_init || mod->func_count < 2u ||
        mod->air_entry_function >= mod->func_count)
        return NVMTL_AIR_DECODE_ERR_ARG;
    nv_static_int_t globals[NVMTL_AIR_SEM_MAX_GLOBALS] = {{0}};
    nv_static_mem_t *mem = nv_checked_calloc(1u, sizeof *mem);
    if (!mem || !nv_static_eval_ctor(mod, mod->static_specs, mod->static_spec_count, globals, mem)) {
        nv_static_mem_release(mem);
        free(mem);
        return NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
    }
    nvmtl_air_sem_module_t *copy = malloc(sizeof *copy);
    nv_static_body_t *body = nv_checked_calloc(1u, sizeof *body);
    struct nv_cfg_storage_private *storage =
        mod->cfg_storage ? malloc(sizeof *storage) : NULL;
    int rc = NVMTL_AIR_DECODE_ERR_NOMEM;
    if (copy && body && (!mod->cfg_storage || storage)) {
        memcpy(copy, mod, sizeof *copy);
        if (storage) {
            memcpy(storage, nv_cfg_priv(mod), sizeof *storage);
            storage->view.constants_overflow = storage->constants_overflow_storage;
            storage->view.values_overflow = storage->values_overflow_storage;
            storage->view.dconst_overflow = storage->dconst_overflow_storage;
            storage->view.md_node_operand_pool = storage->md_node_pool;
            storage->view.extra_operands = storage->extra_operands;
            storage->view.function_names = storage->function_names;
            storage->view.inst_overflow_pool = storage->overflow;
            copy->cfg_storage = &storage->view;
        }
        rc = NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE;
        if (g_nv_decl_names.mod == mod && nv_static_rewrite_body(copy, globals, mem, body)) {
            g_nv_decl_names.mod = copy;
            rc = nv_air_emit_text(copy, out, cap, len, err, 1);
            g_nv_decl_names.mod = mod;
        }
    }
    free(storage);
    free(body);
    free(copy);
    nv_static_mem_release(mem);
    free(mem);
    return rc;
}

int nvmtl_air_decode_to_text(const nvmtl_air_sem_module_t *mod,
                             char *out, size_t out_cap, size_t *out_len,
                             nvmtl_air_decode_error_t *err)
{
    if (!mod || (!mod->static_specs && !mod->static_spec_count))
        return nv_air_emit_text(mod, out, out_cap, out_len, err, 0);

    if (err) {
        memset(err, 0, sizeof *err);
        err->block_id = NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID;
        err->record_code = UINT32_MAX;
        err->abbrev_id = UINT32_MAX;
    }
    int rc = nv_static_specialize_to_text(mod, out, out_cap, out_len, err);
    if (err) err->status = rc;
    return rc;
}

/* Overflow-checked allocation wrapper: rejects zero/overflowing byte size
 * before calling calloc; callers free both decoder allocations on NOMEM. */
static void *nv_checked_calloc(size_t count, size_t size)
{
    if (count == 0u || size == 0u) return NULL;
    if (count > SIZE_MAX / size) return NULL;
    return calloc(count, size);
}

/* Item 395: post-finalize ambiguous-alias closure. nv_sem_finalize itself
 * keeps its Item 385/388 body unchanged; this separate check runs only after a
 * successful finalize, when the STRTAB block is present and every global name
 * span has been bounds-validated. Any overlapping/identical name span or
 * equal symbol bytes at distinct offsets is an ambiguous alias declaration and
 * fails closed (an alias spelling cannot bypass the read-only STORE refusal
 * or initialization evidence). */
static int nv_sem_check_global_aliases(nv_state_t *s)
{
    if (!s || !s->sem) return NVMTL_AIR_DECODE_ERR_ARG;
    nv_sem_state_t *sem = s->sem;
    const nvmtl_air_sem_module_t *mod = &sem->mod;
    /* Only globals actually referenced by an admitted LOAD need the alias
     * closure; unrelated declarations (budget fixtures) keep their existing
     * contract and are not rejected merely for sharing a placeholder name. */
    uint8_t used[NVMTL_AIR_SEM_MAX_GLOBALS];
    memset(used, 0, sizeof used);
    int any_used = 0;
    for (uint32_t fi = 0u; fi < mod->func_count; fi++) {
        const nvmtl_air_sem_function_t *fn = &mod->functions[fi];
        for (uint32_t ii = 0u; ii < fn->inst_count; ii++) {
            const nvmtl_air_sem_inst_t *in = nv_sem_fn_inst(mod, fn, ii);
            if (in->kind == NVMTL_AIR_SEM_INST_LOAD &&
                in->operands[0].kind == NVMTL_AIR_SEM_VALUE_GLOBALVAR &&
                in->operands[0].index < NVMTL_AIR_SEM_MAX_GLOBALS) {
                used[in->operands[0].index] = 1u;
                any_used = 1;
            }
        }
    }
    if (!any_used) return NVMTL_AIR_DECODE_OK;
    if (!sem->strtab_seen || !sem->strtab)
        return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                           NV_BLOCK_MODULE, NV_MODULE_CODE_GLOBALVAR, 0);
    for (uint32_t i = 0u; i < mod->global_count; i++) {
        if (!used[i]) continue;
        const nvmtl_air_sem_global_t *g = &mod->globals[i];
        if (g->name_size == 0u ||
            (uint64_t)g->name_offset + g->name_size > sem->strtab_len)
            return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                               NV_BLOCK_MODULE, NV_MODULE_CODE_GLOBALVAR, 0);
        for (uint32_t j = 0u; j < mod->global_count; j++) {
            if (j == i) continue;
            const nvmtl_air_sem_global_t *h = &mod->globals[j];
            if (h->name_size == 0u ||
                (uint64_t)h->name_offset + h->name_size > sem->strtab_len)
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_MODULE, NV_MODULE_CODE_GLOBALVAR, 0);
            const uint64_t gb = g->name_offset, ge = gb + g->name_size;
            const uint64_t hb = h->name_offset, he = hb + h->name_size;
            if ((hb < ge && gb < he) ||
                (g->name_size == h->name_size &&
                 memcmp(sem->strtab + g->name_offset,
                        sem->strtab + h->name_offset, g->name_size) == 0))
                return nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,
                                   NV_BLOCK_MODULE, NV_MODULE_CODE_GLOBALVAR, 0);
        }
    }
    return NVMTL_AIR_DECODE_OK;
}

static int nv_sample_arg_is(const nvmtl_air_sem_value_t *v, uint32_t index)
{
    return v->kind == NVMTL_AIR_SEM_VALUE_ARGUMENT && v->index == index;
}

static int nv_sample_ptr(const nvmtl_air_sem_module_t *mod, uint32_t tid, uint32_t as)
{
    return tid < mod->type_count && mod->types[tid].kind == NVMTL_AIR_SEM_TYPE_POINTER &&
           mod->types[tid].addrspace == as;
}

static int nv_sample_static(const nvmtl_air_sem_module_t *mod, const nvmtl_air_sem_value_t *v)
{
    const nvmtl_air_sem_value_t *base = v;
    if (v->kind == NVMTL_AIR_SEM_VALUE_CONSTANT && v->index < mod->const_count) {
        const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, v->index);
        if (c->kind != NVMTL_AIR_SEM_CONST_CAST || c->cast_opcode != 11u ||
            !nv_sample_ptr(mod, c->type_id, 2u) || !nv_sample_ptr(mod, c->source_type_id, 2u) ||
            c->source_value_id >= mod->value_count) return 0;
        base = nv_sem_mod_value(mod, c->source_value_id);
    }
    if (base->kind != NVMTL_AIR_SEM_VALUE_GLOBALVAR || base->index >= mod->global_count) return 0;
    const nvmtl_air_sem_global_t *g = &mod->globals[base->index];
    if (g->addrspace != 2u || !g->is_constant || g->linkage != NVMTL_AIR_SEM_LINK_INTERNAL ||
        g->alignment != 8u || g->section_id != 0u || !g->has_initializer ||
        g->initializer_const_index >= mod->const_count || g->type_id >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *a = &mod->types[g->type_id];
    const nvmtl_air_sem_const_t *data = nv_sem_const_at(mod, g->initializer_const_index);
    /* Reproduced with the offline Metal compiler from a pixel-coordinate,
     * linear, clamp-to-edge sampler, with no mip filtering or comparison. */
    if (a->kind != NVMTL_AIR_SEM_TYPE_ARRAY || a->array_len != 2u ||
        !nv_sem_type_is_int(mod, a->elem_type, 64u) || data->kind != NVMTL_AIR_SEM_CONST_DATA ||
        data->elem_count != 2u || data->elem_bits[0] != UINT64_C(0x007bff0000088a49) ||
        data->elem_bits[1] != 0u) return 0;
    for (uint32_t i = 0; i < mod->md_named_count; ++i) {
        const nvmtl_air_sem_md_named_t *b = &mod->md_named[i];
        if (strcmp(b->name, "air.sampler_states") != 0) continue;
        if (b->ref_count != 1u || b->ref_offset >= mod->md_named_ref_count) return 0;
        const uint32_t id = mod->md_named_refs[b->ref_offset];
        if (id >= mod->md_count) return 0;
        const nvmtl_air_sem_md_t *node = &mod->metadata[id];
        if (node->kind != NVMTL_AIR_SEM_MD_NODE || node->operand_count != 2u ||
            !nv_sem_md_str_eq(mod, node->operands[0], "air.sampler_state")) return 0;
        const int32_t ref = node->operands[1];
        if (ref < 0 || (uint32_t)ref >= mod->md_count) return 0;
        const nvmtl_air_sem_md_t *mv = &mod->metadata[ref];
        return mv->kind == NVMTL_AIR_SEM_MD_VALUE && mv->value_id == g->value_id;
    }
    return 0;
}

static int nv_sample_const(const nvmtl_air_sem_module_t *mod, const nvmtl_air_sem_value_t *v,
                           uint32_t kind, uint64_t bits)
{
    if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT || v->index >= mod->const_count) return 0;
    const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, v->index);
    return c->executable && c->bits == bits &&
           (c->kind == kind || (bits == 0u && c->kind == NVMTL_AIR_SEM_CONST_NULL));
}

static uint32_t nv_sample_body_mode(const nvmtl_air_sem_module_t *mod)
{
    const nvmtl_air_sem_function_t *fn = &mod->functions[0];
    if (mod->func_count != 1u || mod->air_stage != NVMTL_AIR_SEM_STAGE_FRAGMENT || mod->declaration_count != 1u ||
        fn->linkage != NVMTL_AIR_SEM_LINK_EXTERNAL || fn->calling_conv != 0u ||
        fn->block_count != 1u || fn->inst_count != 4u || !fn->has_return || fn->return_void ||
        fn->return_value_id != fn->insts[3].value_id ||
        !nv_sem_type_is_vec4f32(mod, fn->ret_type) || !nv_sem_type_is_vec4f32(mod, fn->param_types[0]) ||
        (fn->param_count != 3u && fn->param_count != 4u) ||
        !nv_sample_ptr(mod, fn->param_types[2], 1u) || fn->param_types[1] >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *uv = &mod->types[fn->param_types[1]];
    if (uv->kind != NVMTL_AIR_SEM_TYPE_VECTOR || uv->elem_count != 2u ||
        uv->elem_type >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *uv_elem = &mod->types[uv->elem_type];
    if (uv_elem->kind != NVMTL_AIR_SEM_TYPE_FLOAT || uv_elem->float_bits != 32u) return 0;
    const nvmtl_air_sem_inst_t *call = &fn->insts[0];
    const nvmtl_air_sem_inst_t *extra = &fn->insts[1];
    const nvmtl_air_sem_inst_t *last = &fn->insts[2];
    if (call->kind != NVMTL_AIR_SEM_INST_CALL || call->opcode != 2u || call->operand_count != 4u ||
        extra->kind != NVMTL_AIR_SEM_INST_CALL_ARG_EXT || extra->operand_count != 4u ||
        last->kind != NVMTL_AIR_SEM_INST_CALL_ARG_EXT || last->operand_count != 2u ||
        fn->insts[3].kind != NVMTL_AIR_SEM_INST_SAMPLE_COLOR ||
        !nv_sample_arg_is(&call->operands[1], 2u) || !nv_sample_arg_is(&call->operands[3], 1u) ||
        (!nv_sample_const(mod, &extra->operands[0], NVMTL_AIR_SEM_CONST_INTEGER, 0u) &&
         !nv_sample_const(mod, &extra->operands[0], NVMTL_AIR_SEM_CONST_INTEGER, 1u)) ||
        !nv_sample_const(mod, &extra->operands[1], NVMTL_AIR_SEM_CONST_NULL, 0u) ||
        !nv_sample_const(mod, &extra->operands[2], NVMTL_AIR_SEM_CONST_INTEGER, 0u) ||
        !nv_sample_const(mod, &extra->operands[3], NVMTL_AIR_SEM_CONST_FLOAT, 0u) ||
        !nv_sample_const(mod, &last->operands[0], NVMTL_AIR_SEM_CONST_FLOAT, 0u) ||
        !nv_sample_const(mod, &last->operands[1], NVMTL_AIR_SEM_CONST_INTEGER, 0u)) return 0;
    const int dynamic = fn->param_count == 4u;
    uint32_t sampler_globals = 0u, empty_ctors = 0u;
    for (uint32_t i = 0u; i < mod->global_count; i++) {
        const nvmtl_air_sem_global_t *g = &mod->globals[i];
        if (g->linkage == NVMTL_AIR_SEM_LINK_INTERNAL) {
            sampler_globals++;
            continue;
        }
        if (g->linkage != NVMTL_AIR_SEM_LINK_APPENDING || g->addrspace != 0u ||
            g->section_id != 0u || g->type_id >= mod->type_count ||
            mod->types[g->type_id].kind != NVMTL_AIR_SEM_TYPE_ARRAY ||
            mod->types[g->type_id].array_len != 0u || !g->has_initializer ||
            g->initializer_const_index >= mod->const_count ||
            (*nv_sem_const_at(mod, g->initializer_const_index)).kind != NVMTL_AIR_SEM_CONST_NULL) return 0;
        empty_ctors++;
    }
    if (sampler_globals != (dynamic ? 0u : 1u) || empty_ctors > 1u) return 0;
    if (dynamic ? (!nv_sample_ptr(mod, fn->param_types[3], 2u) ||
                   !nv_sample_arg_is(&call->operands[2], 3u)) :
                  !nv_sample_static(mod, &call->operands[2])) return 0;
    for (uint32_t i = 0; i < mod->md_named_count; ++i) {
        const char *name = mod->md_named[i].name;
        if (strcmp(name, "air.function_constants") == 0 ||
            strcmp(name, "air.visible_function_references") == 0 ||
            (dynamic && strcmp(name, "air.sampler_states") == 0)) return 0;
    }
    return dynamic ? NVMTL_AIR_FRAGMENT_SAMPLE_BOUND : NVMTL_AIR_FRAGMENT_SAMPLE_PIXEL;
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
    nv_state_t *s = (nv_state_t *)nv_checked_calloc(1u, sizeof *s);
    nv_sem_state_t *sem = (nv_sem_state_t *)nv_checked_calloc(1u, sizeof *sem);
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
    sem->mod.scalable_cfg = (flags & NVMTL_AIR_SEMANTIC_FLAG_SCALABLE_CFG) != 0u;
    sem->cfg_inst_capacity = nv_sem_inst_limit(sem);
    if (sem->mod.scalable_cfg)
        sem->local_value_overflow = nv_checked_calloc(NVMTL_AIR_SEM_MAX_SCALABLE_INSTRS,
                                                      sizeof *sem->local_value_overflow);
    sem->cfg_inst_block = (uint32_t *)nv_checked_calloc(
        sem->cfg_inst_capacity, sizeof *sem->cfg_inst_block);
    if (!sem->cfg_inst_block || (sem->mod.scalable_cfg && !sem->local_value_overflow)) {
        free(sem->local_value_overflow);
        free(sem->cfg_inst_block);
        free(sem);
        free(s);
        if (err) err->status = NVMTL_AIR_DECODE_ERR_NOMEM;
        return NVMTL_AIR_DECODE_ERR_NOMEM;
    }
    int rc = nv_parse_container(s, air, air_size);
    if (rc == NVMTL_AIR_DECODE_OK) {
        nv_reader_t r = { air, s->air_size, info->stream_offset * 8u };
        nv_ctx_t *top = &s->stack[0];
        memset(top, 0, sizeof *top);
        top->block_id = NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID;
        top->abbrev_width = 2u;
        top->block_end_bit = s->air_size * 8u;
        top->blockinfo_target = UINT32_MAX;
        s->depth = 1u;
        rc = nv_scan_block(s, &r, top, 1);
        if (rc == NVMTL_AIR_DECODE_OK) rc = nv_sem_finalize(s);
        if (rc == NVMTL_AIR_DECODE_OK) rc = nv_sem_check_global_aliases(s);
        if (rc == NVMTL_AIR_DECODE_OK && (flags & NVMTL_AIR_SEMANTIC_FLAG_FRAGMENT_SAMPLE)) {
            sem->mod.fragment_sample_mode = nv_sample_body_mode(&sem->mod);
            if (!sem->mod.fragment_sample_mode)
                rc = nv_sem_fail(s, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,
                                 NV_BLOCK_FUNCTION, NV_FUNC_CODE_INST_CALL, r.bit);
        }
        if (rc == NVMTL_AIR_DECODE_OK) {
            *mod = sem->mod;
            g_nv_decl_names.mod = mod;
            g_nv_decl_names.count = 0u;
            for (uint32_t d = 0u; d < sem->func_decl_count &&
                 d < NVMTL_AIR_SEM_MAX_FUNCTION_DECLS; d++) {
                const nv_func_decl_t *decl = &sem->func_decls[d];
                if (decl->name_size > 0u &&
                    decl->name_size < NVMTL_AIR_SEM_MAX_NAME &&
                    (uint64_t)decl->name_offset + decl->name_size <= sem->strtab_len) {
                    const uint32_t ci = g_nv_decl_names.count++;
                    g_nv_decl_names.value_id[ci] = decl->value_id;
                    memcpy(g_nv_decl_names.name[ci],
                           sem->strtab + decl->name_offset, decl->name_size);
                    g_nv_decl_names.name[ci][decl->name_size] = 0;
                }
            }
            if (err) {
                err->status = NVMTL_AIR_DECODE_OK;
                err->bit_offset = r.bit;
                err->byte_offset = r.bit / 8u;
            }
        }
    }
    if (rc != NVMTL_AIR_DECODE_OK) nvmtl_air_sem_release_cfg(&sem->mod);
    free(sem->local_value_overflow);
    free(sem->cfg_inst_block);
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

/* ---- Item 390: independent read-only bounded descriptor parser -----------
 *
 * The parser below operates only on a caller-provided decoded module. It has
 * no I/O, environment, allocation, cache or dynamic-loading side effects and
 * never writes through the module pointer. Every descriptor role is derived
 * from validated operand evidence (metadata kind, i32 constant type, key tags,
 * literal grammar, module type table, function signature and named metadata),
 * never from an input SHA, path or entry name. Missing/duplicate/ambiguous
 * evidence fails closed with a negative status and a fully zeroed result.
 */
#define NV_DESC_OK  NVMTL_AIR_DESCRIPTOR_OK

typedef struct {
    unsigned semantic;
    unsigned generated;
    unsigned type_key;
    unsigned name_key;
    unsigned unused_key;
    unsigned loc_key;
    unsigned as_key;
    unsigned size_key;
    unsigned align_key;
    unsigned rt_key;
    unsigned pos_key;
    unsigned vo_key;
    unsigned fi_key;
    unsigned buf_key;
    unsigned vid_key;
    unsigned tpg_key;
    unsigned interp;
    unsigned persp;
    unsigned access;
} nv_desc_tokens_t;

static int nv_desc_operand(const nvmtl_air_sem_module_t *mod,
                           const nvmtl_air_sem_md_t *node, uint32_t i,
                           int32_t *out)
{
    if (!mod || !node || !out) return NVMTL_AIR_DESCRIPTOR_ERR_ARGUMENT;
    if (i >= node->operand_count) return NVMTL_AIR_DESCRIPTOR_ERR_TRUNCATED;
    if (node->operand_count <= NVMTL_AIR_SEM_MAX_MD_OPERANDS) {
        *out = node->operands[i];
        return NV_DESC_OK;
    }
    if (node->node_operand_offset == NVMTL_AIR_SEM_NO_INDEX)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    const uint64_t off = (uint64_t)node->node_operand_offset + (uint64_t)i;
    if (off >= mod->md_node_operand_pool_count)
        return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
    *out = mod->md_node_operand_pool[off];
    return NV_DESC_OK;
}

static int nv_desc_md_node(const nvmtl_air_sem_module_t *mod, int32_t idx,
                           const nvmtl_air_sem_md_t **out)
{
    if (idx < 0 || (uint32_t)idx >= mod->md_count)
        return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
    *out = &mod->metadata[(uint32_t)idx];
    return NV_DESC_OK;
}

static int nv_desc_md_string(const nvmtl_air_sem_module_t *mod, int32_t idx,
                             const char **out, int *is_str)
{
    *out = NULL;
    *is_str = 0;
    if (idx < 0 || (uint32_t)idx >= mod->md_count)
        return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
    const nvmtl_air_sem_md_t *m = &mod->metadata[(uint32_t)idx];
    if (m->kind != NVMTL_AIR_SEM_MD_STRING) return NV_DESC_OK;
    if (memchr(m->string, 0, sizeof m->string) == NULL)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    *out = m->string;
    *is_str = 1;
    return NV_DESC_OK;
}

static int nv_desc_operand_string(const nvmtl_air_sem_module_t *mod,
                                  const nvmtl_air_sem_md_t *node, uint32_t i,
                                  const char **out, int *is_str)
{
    int32_t idx = -1;
    int rc = nv_desc_operand(mod, node, i, &idx);
    if (rc) return rc;
    return nv_desc_md_string(mod, idx, out, is_str);
}

static int nv_desc_resolve_i32_const(const nvmtl_air_sem_module_t *mod,
                                     int32_t md_idx, int32_t *out)
{
    if (!out) return NVMTL_AIR_DESCRIPTOR_ERR_ARGUMENT;
    if (md_idx < 0 || (uint32_t)md_idx >= mod->md_count)
        return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
    const nvmtl_air_sem_md_t *m = &mod->metadata[(uint32_t)md_idx];
    if (m->kind != NVMTL_AIR_SEM_MD_VALUE)
        return NVMTL_AIR_DESCRIPTOR_ERR_TYPE;
    if (m->value_type_id >= mod->type_count)
        return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
    const nvmtl_air_sem_type_t *vt = &mod->types[m->value_type_id];
    if (vt->kind != NVMTL_AIR_SEM_TYPE_INTEGER || vt->int_bits != 32u)
        return NVMTL_AIR_DESCRIPTOR_ERR_TYPE;
    if (m->value_id >= mod->value_count)
        return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
    const nvmtl_air_sem_value_t *v = nv_sem_mod_value(mod, m->value_id);
    if (v->type_id != m->value_type_id)
        return NVMTL_AIR_DESCRIPTOR_ERR_TYPE;
    if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT)
        return NVMTL_AIR_DESCRIPTOR_ERR_TYPE;
    if (v->index >= mod->const_count)
        return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
    const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, v->index);
    if (c->type_id >= mod->type_count)
        return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
    if (c->type_id != m->value_type_id)
        return NVMTL_AIR_DESCRIPTOR_ERR_TYPE;
    const nvmtl_air_sem_type_t *ct = &mod->types[c->type_id];
    if (ct->kind != NVMTL_AIR_SEM_TYPE_INTEGER || ct->int_bits != 32u ||
        c->bit_width != 32u || !c->executable)
        return NVMTL_AIR_DESCRIPTOR_ERR_TYPE;
    if (c->kind == NVMTL_AIR_SEM_CONST_INTEGER) {
        if (c->signed_value < INT32_MIN || c->signed_value > INT32_MAX)
            return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
        *out = (int32_t)c->signed_value;
        return NV_DESC_OK;
    }
    if (c->kind == NVMTL_AIR_SEM_CONST_NULL && c->bits == 0u &&
        c->signed_value == 0) {
        *out = 0;
        return NV_DESC_OK;
    }
    return NVMTL_AIR_DESCRIPTOR_ERR_TYPE;
}

static int nv_desc_operand_i32(const nvmtl_air_sem_module_t *mod,
                               const nvmtl_air_sem_md_t *node, uint32_t i,
                               int32_t *out)
{
    int32_t idx = -1;
    int rc = nv_desc_operand(mod, node, i, &idx);
    if (rc) return rc;
    return nv_desc_resolve_i32_const(mod, idx, out);
}

static int nv_desc_op_is_key(const nvmtl_air_sem_module_t *mod,
                             const nvmtl_air_sem_md_t *node, uint32_t i,
                             const char *key, int *ok)
{
    const char *s = NULL;
    int is_str = 0;
    int rc = nv_desc_operand_string(mod, node, i, &s, &is_str);
    if (rc) return rc;
    *ok = (is_str && s && strcmp(s, key) == 0);
    return NV_DESC_OK;
}

static int nv_desc_generated_valid(const char *s)
{
    if (!s) return 0;
    const size_t n = strlen(s);
    if (n < 12u || strncmp(s, "generated(", 10u) != 0 || s[n - 1u] != ')')
        return 0;
    for (size_t i = 10u; i + 1u < n; i++) {
        const unsigned char c = (unsigned char)s[i];
        if (c < 0x21u || c > 0x7eu || c == '"' || c == '\\' || c == ')')
            return 0;
    }
    return 1;
}

static int nv_desc_scan_tokens(const nvmtl_air_sem_module_t *mod,
                               const nvmtl_air_sem_md_t *node,
                               nv_desc_tokens_t *t)
{
    memset(t, 0, sizeof *t);
    for (uint32_t i = 0; i < node->operand_count; i++) {
        const char *s = NULL;
        int is_str = 0;
        int rc = nv_desc_operand_string(mod, node, i, &s, &is_str);
        if (rc) return rc;
        if (!is_str) continue;
        unsigned *counter = NULL;
        if (strcmp(s, "air.position") == 0) {
            t->pos_key++; t->semantic++;
        } else if (strcmp(s, "air.fragment_input") == 0) {
            t->fi_key++; t->semantic++;
        } else if (strcmp(s, "air.buffer") == 0) {
            t->buf_key++; t->semantic++;
        } else if (strcmp(s, "air.vertex_id") == 0) {
            t->vid_key++; t->semantic++;
        } else if (strcmp(s, "air.thread_position_in_grid") == 0) {
            t->tpg_key++; t->semantic++;
        } else if (strcmp(s, "air.render_target") == 0) {
            t->rt_key++; t->semantic++;
        } else if (strcmp(s, "air.vertex_output") == 0) {
            t->vo_key++; t->semantic++;
        } else if (strcmp(s, "air.arg_type_name") == 0) {
            t->type_key++; counter = &t->type_key;
        } else if (strcmp(s, "air.arg_name") == 0) {
            t->name_key++; counter = &t->name_key;
        } else if (strcmp(s, "air.arg_unused") == 0) {
            t->unused_key++; counter = &t->unused_key;
        } else if (strcmp(s, "air.location_index") == 0) {
            t->loc_key++; counter = &t->loc_key;
        } else if (strcmp(s, "air.address_space") == 0) {
            t->as_key++; counter = &t->as_key;
        } else if (strcmp(s, "air.arg_type_size") == 0) {
            t->size_key++; counter = &t->size_key;
        } else if (strcmp(s, "air.arg_type_align_size") == 0) {
            t->align_key++; counter = &t->align_key;
        } else if (strcmp(s, "air.center") == 0 ||
                   strcmp(s, "air.centroid") == 0 ||
                   strcmp(s, "air.sample") == 0 ||
                   strcmp(s, "air.flat") == 0) {
            t->interp++; counter = &t->interp;
        } else if (strcmp(s, "air.perspective") == 0 ||
                   strcmp(s, "air.no_perspective") == 0) {
            t->persp++; counter = &t->persp;
        } else if (strcmp(s, "air.read") == 0 ||
                   strcmp(s, "air.write") == 0 ||
                   strcmp(s, "air.read_write") == 0) {
            t->access++; counter = &t->access;
        } else if (strncmp(s, "generated(", 10u) == 0) {
            if (!nv_desc_generated_valid(s))
                return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
            t->generated++; counter = &t->generated;
        } else if (strncmp(s, "air.", 4u) == 0) {
            return NVMTL_AIR_DESCRIPTOR_ERR_UNSUPPORTED;
        }
        if (counter && *counter > 1u)
            return NVMTL_AIR_DESCRIPTOR_ERR_DUPLICATE;
    }
    if (t->semantic > 1u) return NVMTL_AIR_DESCRIPTOR_ERR_DUPLICATE;
    return NV_DESC_OK;
}

static int nv_desc_copy_string(char *dst, size_t cap, const char *src)
{
    if (!src || !dst || cap == 0u)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    const size_t n = strlen(src);
    if (n == 0u) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    if (n >= cap) return NVMTL_AIR_DESCRIPTOR_ERR_LIMIT;
    memcpy(dst, src, n + 1u);
    return NV_DESC_OK;
}

static int nv_desc_valid_name(const char *s, size_t cap)
{
    if (!s || !s[0]) return 0;
    size_t n = 0;
    for (; s[n] != 0; n++) {
        const unsigned char c = (unsigned char)s[n];
        if (n + 1u >= cap) return 0;
        if (c < 0x21u || c > 0x7eu || c == '"' || c == '\\') return 0;
    }
    return n > 0u;
}

static int nv_desc_valid_type_name(const char *s, size_t cap)
{
    if (!s || !s[0]) return 0;
    size_t n = 0;
    for (; s[n] != 0; n++) {
        const unsigned char c = (unsigned char)s[n];
        if (n + 1u >= cap) return 0;
        if (c < 0x20u || c > 0x7eu || c == '"' || c == '\\') return 0;
    }
    return n > 0u;
}

static int nv_desc_type_is_float32(const nvmtl_air_sem_module_t *mod,
                                   uint32_t tid)
{
    if (tid >= mod->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &mod->types[tid];
    return t->kind == NVMTL_AIR_SEM_TYPE_FLOAT && t->float_bits == 32u;
}

static int nv_desc_type_is_ptr(const nvmtl_air_sem_module_t *mod, uint32_t tid)
{
    if (tid >= mod->type_count) return 0;
    return mod->types[tid].kind == NVMTL_AIR_SEM_TYPE_POINTER;
}

/* Known AIR textual type-name predicate. Returns 1 on a shape match,
 * 0 otherwise; *known is set to 1 only for a recognised spelling. */
static int nv_desc_type_predicate(const nvmtl_air_sem_module_t *mod,
                                  const nvmtl_air_sem_type_t *t,
                                  const char *name, int *known)
{
    *known = 1;
    if (strcmp(name, "float") == 0)
        return t->kind == NVMTL_AIR_SEM_TYPE_FLOAT && t->float_bits == 32u;
    if (strcmp(name, "half") == 0)
        return t->kind == NVMTL_AIR_SEM_TYPE_HALF && t->float_bits == 16u;
    if (strcmp(name, "float2") == 0 || strcmp(name, "float3") == 0 ||
        strcmp(name, "float4") == 0) {
        const uint32_t lanes = (uint32_t)(name[5] - '0');
        return t->kind == NVMTL_AIR_SEM_TYPE_VECTOR && t->elem_count == lanes &&
               nv_desc_type_is_float32(mod, t->elem_type);
    }
    if (strcmp(name, "int") == 0 || strcmp(name, "uint") == 0 ||
        strcmp(name, "i32") == 0 || strcmp(name, "u32") == 0)
        return t->kind == NVMTL_AIR_SEM_TYPE_INTEGER && t->int_bits == 32u;
    if (strcmp(name, "short") == 0 || strcmp(name, "ushort") == 0 ||
        strcmp(name, "i16") == 0 || strcmp(name, "u16") == 0)
        return t->kind == NVMTL_AIR_SEM_TYPE_INTEGER && t->int_bits == 16u;
    if (strcmp(name, "char") == 0 || strcmp(name, "uchar") == 0 ||
        strcmp(name, "i8") == 0 || strcmp(name, "u8") == 0)
        return t->kind == NVMTL_AIR_SEM_TYPE_INTEGER && t->int_bits == 8u;
    if (strcmp(name, "long") == 0 || strcmp(name, "ulong") == 0 ||
        strcmp(name, "i64") == 0 || strcmp(name, "u64") == 0)
        return t->kind == NVMTL_AIR_SEM_TYPE_INTEGER && t->int_bits == 64u;
    *known = 0;
    return 0;
}

static int nv_desc_check_type_name(const nvmtl_air_sem_module_t *mod,
                                   uint32_t tid, const char *name)
{
    if (tid >= mod->type_count) return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
    int known = 0;
    const int ok = nv_desc_type_predicate(mod, &mod->types[tid], name, &known);
    if (!known) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    return ok ? NV_DESC_OK : NVMTL_AIR_DESCRIPTOR_ERR_TYPE;
}

static int nv_desc_known_type_name(const char *name)
{
    static const char *const k_names[] = {
        "float", "half", "float2", "float3", "float4",
        "int", "uint", "i32", "u32", "short", "ushort", "i16", "u16",
        "char", "uchar", "i8", "u8", "long", "ulong", "i64", "u64"
    };
    for (size_t i = 0; i < sizeof k_names / sizeof k_names[0]; i++) {
        if (strcmp(name, k_names[i]) == 0) return 1;
    }
    return 0;
}

static int nv_desc_resolve_named_type(const nvmtl_air_sem_module_t *mod,
                                      const char *name, uint32_t *tid_out)
{
    if (!nv_desc_known_type_name(name))
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    uint32_t found = NVMTL_AIR_SEM_NO_INDEX;
    uint32_t matches = 0u;
    for (uint32_t i = 0; i < mod->type_count; i++) {
        int k = 0;
        if (nv_desc_type_predicate(mod, &mod->types[i], name, &k) && k) {
            found = i;
            matches++;
        }
    }
    if (matches != 1u) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    *tid_out = found;
    return NV_DESC_OK;
}

static int nv_desc_interp_token(const char *s, uint32_t *out)
{
    if (strcmp(s, "air.center") == 0) { *out = NVMTL_AIR_DESCRIPTOR_INTERP_CENTER; return NV_DESC_OK; }
    if (strcmp(s, "air.centroid") == 0) { *out = NVMTL_AIR_DESCRIPTOR_INTERP_CENTROID; return NV_DESC_OK; }
    if (strcmp(s, "air.sample") == 0) { *out = NVMTL_AIR_DESCRIPTOR_INTERP_SAMPLE; return NV_DESC_OK; }
    if (strcmp(s, "air.flat") == 0) { *out = NVMTL_AIR_DESCRIPTOR_INTERP_FLAT; return NV_DESC_OK; }
    return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
}

static int nv_desc_persp_token(const char *s, uint32_t *out)
{
    if (strcmp(s, "air.perspective") == 0) { *out = NVMTL_AIR_DESCRIPTOR_PERSP_PERSPECTIVE; return NV_DESC_OK; }
    if (strcmp(s, "air.no_perspective") == 0) { *out = NVMTL_AIR_DESCRIPTOR_PERSP_NO_PERSPECTIVE; return NV_DESC_OK; }
    return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
}

static int nv_desc_access_token(const char *s, uint32_t *out)
{
    if (strcmp(s, "air.read") == 0) { *out = NVMTL_AIR_SEM_ACCESS_READ; return NV_DESC_OK; }
    if (strcmp(s, "air.write") == 0) { *out = NVMTL_AIR_SEM_ACCESS_WRITE; return NV_DESC_OK; }
    if (strcmp(s, "air.read_write") == 0) { *out = NVMTL_AIR_SEM_ACCESS_READ_WRITE; return NV_DESC_OK; }
    return NVMTL_AIR_DESCRIPTOR_ERR_UNSUPPORTED;
}

static int nv_desc_parse_index_slot(const nvmtl_air_sem_module_t *mod,
                                    const nvmtl_air_sem_md_t *node,
                                    uint32_t expected_slot,
                                    const nvmtl_air_sem_function_t *fn,
                                    uint32_t *param_out)
{
    int32_t v = -1;
    int rc = nv_desc_operand_i32(mod, node, 0u, &v);
    if (rc) return rc;
    if (v < 0 || (uint32_t)v >= fn->param_count)
        return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
    if ((uint32_t)v != expected_slot)
        return NVMTL_AIR_DESCRIPTOR_ERR_SLOT;
    *param_out = (uint32_t)v;
    return NV_DESC_OK;
}

static int nv_desc_parse_position_input(const nvmtl_air_sem_module_t *mod,
                                        const nvmtl_air_sem_md_t *node,
                                        uint32_t md_idx, uint32_t expected_slot,
                                        const nvmtl_air_sem_function_t *fn,
                                        const nv_desc_tokens_t *t,
                                        nvmtl_air_descriptor_input_t *in)
{
    int rc;
    if (t->pos_key != 1u || t->type_key != 1u || t->name_key != 1u ||
        t->buf_key || t->fi_key || t->vid_key || t->tpg_key ||
        t->rt_key || t->vo_key || t->generated || t->access ||
        t->loc_key || t->as_key || t->size_key || t->align_key)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    const uint32_t nops = node->operand_count;
    if (nops < 6u) return NVMTL_AIR_DESCRIPTOR_ERR_TRUNCATED;
    if (nops != 6u && nops != 8u && nops != 9u)
        return NVMTL_AIR_DESCRIPTOR_ERR_UNSUPPORTED;
    if (nops == 6u && (t->interp || t->persp || t->unused_key))
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    if (nops >= 8u && (t->interp != 1u || t->persp != 1u))
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    if (nops == 8u && t->unused_key)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    if (nops == 9u && t->unused_key != 1u)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;

    rc = nv_desc_parse_index_slot(mod, node, expected_slot, fn, &in->param_index);
    if (rc) return rc;
    in->slot = in->param_index;

    uint32_t ti = 2u;
    if (nops >= 8u) {
        const char *is = NULL, *ps = NULL;
        int is_str = 0;
        rc = nv_desc_operand_string(mod, node, 2u, &is, &is_str);
        if (rc) return rc;
        if (!is_str) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
        rc = nv_desc_operand_string(mod, node, 3u, &ps, &is_str);
        if (rc) return rc;
        if (!is_str) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
        rc = nv_desc_interp_token(is, &in->interpolation);
        if (rc) return rc;
        rc = nv_desc_persp_token(ps, &in->perspective);
        if (rc) return rc;
        ti = 4u;
    }
    int ok = 0;
    rc = nv_desc_op_is_key(mod, node, ti, "air.arg_type_name", &ok);
    if (rc) return rc;
    if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    const char *type_name = NULL;
    int is_str = 0;
    rc = nv_desc_operand_string(mod, node, ti + 1u, &type_name, &is_str);
    if (rc) return rc;
    if (!is_str || !nv_desc_valid_type_name(type_name, sizeof in->type_name))
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    rc = nv_desc_op_is_key(mod, node, ti + 2u, "air.arg_name", &ok);
    if (rc) return rc;
    if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    const char *arg_name = NULL;
    rc = nv_desc_operand_string(mod, node, ti + 3u, &arg_name, &is_str);
    if (rc) return rc;
    if (!is_str || !nv_desc_valid_name(arg_name, sizeof in->arg_name))
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    if (nops == 9u) {
        rc = nv_desc_op_is_key(mod, node, 8u, "air.arg_unused", &ok);
        if (rc) return rc;
        if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    }
    if (ti + 3u >= nops) return NVMTL_AIR_DESCRIPTOR_ERR_TRUNCATED;

    const uint32_t ptid = fn->param_types[in->param_index];
    if (ptid >= mod->type_count) return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
    rc = nv_desc_check_type_name(mod, ptid, type_name);
    if (rc) return rc;
    rc = nv_desc_copy_string(in->type_name, sizeof in->type_name, type_name);
    if (rc) return rc;
    rc = nv_desc_copy_string(in->arg_name, sizeof in->arg_name, arg_name);
    if (rc) return rc;
    rc = nv_desc_copy_string(in->semantic, sizeof in->semantic, "air.position");
    if (rc) return rc;
    rc = nv_desc_copy_string(in->builtin, sizeof in->builtin, "air.position");
    if (rc) return rc;
    in->role = NVMTL_AIR_DESCRIPTOR_INPUT_BUILTIN_POSITION;
    in->is_builtin = 1u;
    in->metadata_index = md_idx;
    in->operand_count = nops;
    in->param_type_id = ptid;
    in->type_id = ptid;
    in->unused = (nops == 9u) ? 1u : 0u;
    in->field_mask = NVMTL_AIR_DESCRIPTOR_FIELD_INDEX |
                     NVMTL_AIR_DESCRIPTOR_FIELD_SLOT |
                     NVMTL_AIR_DESCRIPTOR_FIELD_SEMANTIC |
                     NVMTL_AIR_DESCRIPTOR_FIELD_BUILTIN |
                     NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_NAME |
                     NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_ID |
                     NVMTL_AIR_DESCRIPTOR_FIELD_ARG_NAME;
    if (nops >= 8u)
        in->field_mask |= NVMTL_AIR_DESCRIPTOR_FIELD_INTERPOLATION |
                          NVMTL_AIR_DESCRIPTOR_FIELD_PERSPECTIVE;
    if (nops == 9u)
        in->field_mask |= NVMTL_AIR_DESCRIPTOR_FIELD_UNUSED;
    return NV_DESC_OK;
}

static int nv_desc_parse_fragment_input(const nvmtl_air_sem_module_t *mod,
                                        const nvmtl_air_sem_md_t *node,
                                        uint32_t md_idx, uint32_t expected_slot,
                                        const nvmtl_air_sem_function_t *fn,
                                        const nv_desc_tokens_t *t,
                                        nvmtl_air_descriptor_input_t *in)
{
    int rc;
    if (t->fi_key != 1u || t->type_key != 1u || t->name_key != 1u ||
        t->pos_key || t->buf_key || t->vid_key || t->tpg_key ||
        t->rt_key || t->vo_key || t->access || t->unused_key ||
        t->loc_key || t->as_key || t->size_key || t->align_key ||
        t->interp != 1u || t->persp != 1u)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    const uint32_t nops = node->operand_count;
    if (nops < 8u) return NVMTL_AIR_DESCRIPTOR_ERR_TRUNCATED;
    if (nops != 8u && nops != 9u)
        return NVMTL_AIR_DESCRIPTOR_ERR_UNSUPPORTED;
    if (nops == 8u && t->generated)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    if (nops == 9u && t->generated != 1u)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;

    rc = nv_desc_parse_index_slot(mod, node, expected_slot, fn, &in->param_index);
    if (rc) return rc;
    in->slot = in->param_index;
    uint32_t ti = 2u;
    if (nops == 9u) {
        const char *gen = NULL;
        int is_str = 0;
        rc = nv_desc_operand_string(mod, node, 2u, &gen, &is_str);
        if (rc) return rc;
        if (!is_str || !nv_desc_generated_valid(gen))
            return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
        rc = nv_desc_copy_string(in->generated_name, sizeof in->generated_name, gen);
        if (rc) return rc;
        in->has_generated_name = 1u;
        ti = 3u;
    }
    const char *is = NULL, *ps = NULL;
    int is_str = 0;
    rc = nv_desc_operand_string(mod, node, ti, &is, &is_str);
    if (rc) return rc;
    if (!is_str) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    rc = nv_desc_operand_string(mod, node, ti + 1u, &ps, &is_str);
    if (rc) return rc;
    if (!is_str) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    rc = nv_desc_interp_token(is, &in->interpolation);
    if (rc) return rc;
    rc = nv_desc_persp_token(ps, &in->perspective);
    if (rc) return rc;
    int ok = 0;
    rc = nv_desc_op_is_key(mod, node, ti + 2u, "air.arg_type_name", &ok);
    if (rc) return rc;
    if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    const char *type_name = NULL;
    rc = nv_desc_operand_string(mod, node, ti + 3u, &type_name, &is_str);
    if (rc) return rc;
    if (!is_str || !nv_desc_valid_type_name(type_name, sizeof in->type_name))
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    rc = nv_desc_op_is_key(mod, node, ti + 4u, "air.arg_name", &ok);
    if (rc) return rc;
    if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    const char *arg_name = NULL;
    rc = nv_desc_operand_string(mod, node, ti + 5u, &arg_name, &is_str);
    if (rc) return rc;
    if (!is_str || !nv_desc_valid_name(arg_name, sizeof in->arg_name))
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    if (ti + 5u >= nops) return NVMTL_AIR_DESCRIPTOR_ERR_TRUNCATED;

    const uint32_t ptid = fn->param_types[in->param_index];
    if (ptid >= mod->type_count) return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
    rc = nv_desc_check_type_name(mod, ptid, type_name);
    if (rc) return rc;
    rc = nv_desc_copy_string(in->type_name, sizeof in->type_name, type_name);
    if (rc) return rc;
    rc = nv_desc_copy_string(in->arg_name, sizeof in->arg_name, arg_name);
    if (rc) return rc;
    rc = nv_desc_copy_string(in->semantic, sizeof in->semantic, "air.fragment_input");
    if (rc) return rc;
    in->role = NVMTL_AIR_DESCRIPTOR_INPUT_FRAGMENT;
    in->is_builtin = 0u;
    in->metadata_index = md_idx;
    in->operand_count = nops;
    in->param_type_id = ptid;
    in->type_id = ptid;
    in->field_mask = NVMTL_AIR_DESCRIPTOR_FIELD_INDEX |
                     NVMTL_AIR_DESCRIPTOR_FIELD_SLOT |
                     NVMTL_AIR_DESCRIPTOR_FIELD_SEMANTIC |
                     NVMTL_AIR_DESCRIPTOR_FIELD_INTERPOLATION |
                     NVMTL_AIR_DESCRIPTOR_FIELD_PERSPECTIVE |
                     NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_NAME |
                     NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_ID |
                     NVMTL_AIR_DESCRIPTOR_FIELD_ARG_NAME;
    if (in->has_generated_name)
        in->field_mask |= NVMTL_AIR_DESCRIPTOR_FIELD_GENERATED;
    return NV_DESC_OK;
}

static int nv_desc_parse_buffer_input(const nvmtl_air_sem_module_t *mod,
                                      const nvmtl_air_sem_md_t *node,
                                      uint32_t md_idx, uint32_t expected_slot,
                                      const nvmtl_air_sem_function_t *fn,
                                      const nv_desc_tokens_t *t,
                                      nvmtl_air_descriptor_input_t *in)
{
    int rc;
    if (t->buf_key != 1u || t->loc_key != 1u || t->as_key != 1u ||
        t->size_key != 1u || t->type_key != 1u || t->name_key != 1u ||
        t->access != 1u || t->align_key > 1u || t->pos_key || t->fi_key ||
        t->vid_key || t->tpg_key || t->rt_key || t->vo_key ||
        t->generated || t->interp || t->persp || t->unused_key)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    const uint32_t nops = node->operand_count;
    if (nops != 14u && nops != 16u)
        return nops < 14u ? NVMTL_AIR_DESCRIPTOR_ERR_TRUNCATED
                          : NVMTL_AIR_DESCRIPTOR_ERR_UNSUPPORTED;
    const int has_align = (nops == 16u);
    if ((t->align_key == 1u) != has_align)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    rc = nv_desc_parse_index_slot(mod, node, expected_slot, fn, &in->param_index);
    if (rc) return rc;
    in->slot = in->param_index;
    int ok = 0;
    rc = nv_desc_op_is_key(mod, node, 1u, "air.buffer", &ok);
    if (rc) return rc;
    if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    rc = nv_desc_op_is_key(mod, node, 2u, "air.location_index", &ok);
    if (rc) return rc;
    if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    int32_t loc = -1, count = -1, as = -1, size = -1, align = 0;
    rc = nv_desc_operand_i32(mod, node, 3u, &loc);
    if (rc) return rc;
    rc = nv_desc_operand_i32(mod, node, 4u, &count);
    if (rc) return rc;
    if (loc < 0 || count < 1 || count > 64) return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
    const char *acc = NULL;
    int is_str = 0;
    rc = nv_desc_operand_string(mod, node, 5u, &acc, &is_str);
    if (rc) return rc;
    if (!is_str) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    uint32_t access = NVMTL_AIR_SEM_ACCESS_NONE;
    rc = nv_desc_access_token(acc, &access);
    if (rc) return rc;
    rc = nv_desc_op_is_key(mod, node, 6u, "air.address_space", &ok);
    if (rc) return rc;
    if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    rc = nv_desc_operand_i32(mod, node, 7u, &as);
    if (rc) return rc;
    if (as < 0 || (uint32_t)as > NVMTL_AIR_SEM_MAX_GLOBAL_ADDRSPACE)
        return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
    rc = nv_desc_op_is_key(mod, node, 8u, "air.arg_type_size", &ok);
    if (rc) return rc;
    if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    rc = nv_desc_operand_i32(mod, node, 9u, &size);
    if (rc) return rc;
    if (size <= 0) return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
    uint32_t pi = 10u;
    if (has_align) {
        rc = nv_desc_op_is_key(mod, node, 10u, "air.arg_type_align_size", &ok);
        if (rc) return rc;
        if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
        rc = nv_desc_operand_i32(mod, node, 11u, &align);
        if (rc) return rc;
        if (align <= 0) return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
        pi = 12u;
    }
    rc = nv_desc_op_is_key(mod, node, pi, "air.arg_type_name", &ok);
    if (rc) return rc;
    if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    const char *type_name = NULL;
    rc = nv_desc_operand_string(mod, node, pi + 1u, &type_name, &is_str);
    if (rc) return rc;
    if (!is_str || !nv_desc_valid_type_name(type_name, sizeof in->type_name))
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    rc = nv_desc_op_is_key(mod, node, pi + 2u, "air.arg_name", &ok);
    if (rc) return rc;
    if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    const char *arg_name = NULL;
    rc = nv_desc_operand_string(mod, node, pi + 3u, &arg_name, &is_str);
    if (rc) return rc;
    if (!is_str || !nv_desc_valid_name(arg_name, sizeof in->arg_name))
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    if (pi + 3u >= nops) return NVMTL_AIR_DESCRIPTOR_ERR_TRUNCATED;

    const uint32_t ptid = fn->param_types[in->param_index];
    if (ptid >= mod->type_count) return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
    if (!nv_desc_type_is_ptr(mod, ptid))
        return NVMTL_AIR_DESCRIPTOR_ERR_TYPE;
    rc = nv_desc_copy_string(in->type_name, sizeof in->type_name, type_name);
    if (rc) return rc;
    rc = nv_desc_copy_string(in->arg_name, sizeof in->arg_name, arg_name);
    if (rc) return rc;
    rc = nv_desc_copy_string(in->semantic, sizeof in->semantic, "air.buffer");
    if (rc) return rc;
    in->role = NVMTL_AIR_DESCRIPTOR_INPUT_BUFFER;
    in->is_builtin = 0u;
    in->metadata_index = md_idx;
    in->operand_count = nops;
    in->param_type_id = ptid;
    in->type_id = NVMTL_AIR_SEM_NO_INDEX;
    in->location_index = (uint32_t)loc;
    in->location_count = (uint32_t)count;
    in->access = access;
    in->address_space = (uint32_t)as;
    in->type_size = (uint32_t)size;
    in->type_align = has_align ? (uint32_t)align : 0u;
    in->has_type_align = has_align ? 1u : 0u;
    in->field_mask = NVMTL_AIR_DESCRIPTOR_FIELD_INDEX |
                     NVMTL_AIR_DESCRIPTOR_FIELD_SLOT |
                     NVMTL_AIR_DESCRIPTOR_FIELD_SEMANTIC |
                     NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_NAME |
                     NVMTL_AIR_DESCRIPTOR_FIELD_ARG_NAME |
                     NVMTL_AIR_DESCRIPTOR_FIELD_ACCESS |
                     NVMTL_AIR_DESCRIPTOR_FIELD_ADDRESS_SPACE |
                     NVMTL_AIR_DESCRIPTOR_FIELD_SIZE_ALIGN;
    return NV_DESC_OK;
}

static int nv_desc_parse_simple_input(const nvmtl_air_sem_module_t *mod,
                                      const nvmtl_air_sem_md_t *node,
                                      uint32_t md_idx, uint32_t expected_slot,
                                      const nvmtl_air_sem_function_t *fn,
                                      const nv_desc_tokens_t *t,
                                      uint32_t role, const char *semantic,
                                      nvmtl_air_descriptor_input_t *in)
{
    int rc;
    const unsigned sem_count = (strcmp(semantic, "air.vertex_id") == 0)
                                   ? t->vid_key : t->tpg_key;
    if (sem_count != 1u || t->type_key != 1u || t->name_key != 1u ||
        t->pos_key || t->fi_key || t->buf_key || t->rt_key || t->vo_key ||
        t->generated || t->interp || t->persp || t->access ||
        t->unused_key || t->loc_key || t->as_key || t->size_key || t->align_key)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    if (node->operand_count < 6u) return NVMTL_AIR_DESCRIPTOR_ERR_TRUNCATED;
    if (node->operand_count != 6u)
        return NVMTL_AIR_DESCRIPTOR_ERR_UNSUPPORTED;
    rc = nv_desc_parse_index_slot(mod, node, expected_slot, fn, &in->param_index);
    if (rc) return rc;
    in->slot = in->param_index;
    int ok = 0;
    rc = nv_desc_op_is_key(mod, node, 1u, semantic, &ok);
    if (rc) return rc;
    if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    rc = nv_desc_op_is_key(mod, node, 2u, "air.arg_type_name", &ok);
    if (rc) return rc;
    if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    const char *type_name = NULL;
    int is_str = 0;
    rc = nv_desc_operand_string(mod, node, 3u, &type_name, &is_str);
    if (rc) return rc;
    if (!is_str || !nv_desc_valid_type_name(type_name, sizeof in->type_name))
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    rc = nv_desc_op_is_key(mod, node, 4u, "air.arg_name", &ok);
    if (rc) return rc;
    if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    const char *arg_name = NULL;
    rc = nv_desc_operand_string(mod, node, 5u, &arg_name, &is_str);
    if (rc) return rc;
    if (!is_str || !nv_desc_valid_name(arg_name, sizeof in->arg_name))
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    const uint32_t ptid = fn->param_types[in->param_index];
    if (ptid >= mod->type_count) return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
    rc = nv_desc_check_type_name(mod, ptid, type_name);
    if (rc) return rc;
    rc = nv_desc_copy_string(in->type_name, sizeof in->type_name, type_name);
    if (rc) return rc;
    rc = nv_desc_copy_string(in->arg_name, sizeof in->arg_name, arg_name);
    if (rc) return rc;
    rc = nv_desc_copy_string(in->semantic, sizeof in->semantic, semantic);
    if (rc) return rc;
    rc = nv_desc_copy_string(in->builtin, sizeof in->builtin, semantic);
    if (rc) return rc;
    in->role = role;
    in->is_builtin = 1u;
    in->metadata_index = md_idx;
    in->operand_count = node->operand_count;
    in->param_type_id = ptid;
    in->type_id = ptid;
    in->field_mask = NVMTL_AIR_DESCRIPTOR_FIELD_INDEX |
                     NVMTL_AIR_DESCRIPTOR_FIELD_SLOT |
                     NVMTL_AIR_DESCRIPTOR_FIELD_SEMANTIC |
                     NVMTL_AIR_DESCRIPTOR_FIELD_BUILTIN |
                     NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_NAME |
                     NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_ID |
                     NVMTL_AIR_DESCRIPTOR_FIELD_ARG_NAME;
    return NV_DESC_OK;
}

static int nv_desc_parse_input(const nvmtl_air_sem_module_t *mod,
                               int32_t md_idx, uint32_t expected_slot,
                               const nvmtl_air_sem_function_t *fn,
                               nvmtl_air_descriptor_input_t *in)
{
    const nvmtl_air_sem_md_t *node = NULL;
    int rc = nv_desc_md_node(mod, md_idx, &node);
    if (rc) return rc;
    if (node->kind != NVMTL_AIR_SEM_MD_NODE)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    if (node->operand_count > NVMTL_AIR_SEM_MAX_MD_OPERANDS)
        return NVMTL_AIR_DESCRIPTOR_ERR_LIMIT;
    if (node->operand_count < 3u)
        return NVMTL_AIR_DESCRIPTOR_ERR_TRUNCATED;
    nv_desc_tokens_t t;
    rc = nv_desc_scan_tokens(mod, node, &t);
    if (rc) return rc;
    if (t.semantic != 1u) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    const char *sem = NULL;
    int is_str = 0;
    rc = nv_desc_operand_string(mod, node, 1u, &sem, &is_str);
    if (rc) return rc;
    if (!is_str || !sem) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    if (strcmp(sem, "air.position") == 0)
        return nv_desc_parse_position_input(mod, node, (uint32_t)md_idx,
                                            expected_slot, fn, &t, in);
    if (strcmp(sem, "air.fragment_input") == 0)
        return nv_desc_parse_fragment_input(mod, node, (uint32_t)md_idx,
                                            expected_slot, fn, &t, in);
    if (strcmp(sem, "air.buffer") == 0)
        return nv_desc_parse_buffer_input(mod, node, (uint32_t)md_idx,
                                          expected_slot, fn, &t, in);
    if (strcmp(sem, "air.vertex_id") == 0)
        return nv_desc_parse_simple_input(mod, node, (uint32_t)md_idx,
                                          expected_slot, fn, &t,
                                          NVMTL_AIR_DESCRIPTOR_INPUT_VERTEX_ID,
                                          "air.vertex_id", in);
    if (strcmp(sem, "air.thread_position_in_grid") == 0)
        return nv_desc_parse_simple_input(mod, node, (uint32_t)md_idx,
                                          expected_slot, fn, &t,
                                          NVMTL_AIR_DESCRIPTOR_INPUT_THREAD_POSITION,
                                          "air.thread_position_in_grid", in);
    return NVMTL_AIR_DESCRIPTOR_ERR_UNSUPPORTED;
}

static int nv_desc_parse_output(const nvmtl_air_sem_module_t *mod,
                                int32_t md_idx, uint32_t ordinal,
                                nvmtl_air_descriptor_output_t *out)
{
    const nvmtl_air_sem_md_t *node = NULL;
    int rc = nv_desc_md_node(mod, md_idx, &node);
    if (rc) return rc;
    if (node->kind != NVMTL_AIR_SEM_MD_NODE)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    if (node->operand_count > NVMTL_AIR_SEM_MAX_MD_OPERANDS)
        return NVMTL_AIR_DESCRIPTOR_ERR_LIMIT;
    if (node->operand_count < 3u)
        return NVMTL_AIR_DESCRIPTOR_ERR_TRUNCATED;
    nv_desc_tokens_t t;
    rc = nv_desc_scan_tokens(mod, node, &t);
    if (rc) return rc;
    if (t.semantic != 1u) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    const char *first = NULL;
    int is_str = 0;
    rc = nv_desc_operand_string(mod, node, 0u, &first, &is_str);
    if (rc) return rc;
    if (!is_str || !first) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    out->metadata_index = (uint32_t)md_idx;
    out->operand_count = node->operand_count;
    out->slot = ordinal;

    if (strcmp(first, "air.render_target") == 0) {
        if (t.rt_key != 1u || t.type_key != 1u || t.name_key > 1u ||
            t.pos_key || t.vo_key || t.fi_key || t.buf_key || t.vid_key ||
            t.tpg_key || t.generated || t.interp || t.persp || t.access ||
            t.unused_key || t.loc_key || t.as_key || t.size_key || t.align_key)
            return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
        const uint32_t nops = node->operand_count;
        if (nops != 4u && nops != 5u && nops != 6u && nops != 7u)
            return nops < 4u ? NVMTL_AIR_DESCRIPTOR_ERR_TRUNCATED
                             : NVMTL_AIR_DESCRIPTOR_ERR_UNSUPPORTED;
        int32_t rt = -1, aux = 0;
        rc = nv_desc_operand_i32(mod, node, 1u, &rt);
        if (rc) return rc;
        if (rt < 0 || (uint32_t)rt > NVMTL_AIR_DESCRIPTOR_MAX_RT_INDEX)
            return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
        uint32_t pi = 2u;
        const int has_aux = (nops == 5u || nops == 7u);
        if (has_aux) {
            rc = nv_desc_operand_i32(mod, node, 2u, &aux);
            if (rc) return rc;
            if (aux < 0 || (uint32_t)aux > NVMTL_AIR_DESCRIPTOR_MAX_RT_INDEX)
                return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
            pi = 3u;
        }
        const int has_name = (nops == 6u || nops == 7u);
        if ((t.name_key == 1u) != has_name)
            return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
        int ok = 0;
        rc = nv_desc_op_is_key(mod, node, pi, "air.arg_type_name", &ok);
        if (rc) return rc;
        if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
        const char *type_name = NULL;
        rc = nv_desc_operand_string(mod, node, pi + 1u, &type_name, &is_str);
        if (rc) return rc;
        if (!is_str || !nv_desc_valid_type_name(type_name, sizeof out->type_name))
            return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
        const char *arg_name = NULL;
        if (has_name) {
            rc = nv_desc_op_is_key(mod, node, pi + 2u, "air.arg_name", &ok);
            if (rc) return rc;
            if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
            rc = nv_desc_operand_string(mod, node, pi + 3u, &arg_name, &is_str);
            if (rc) return rc;
            if (!is_str || !nv_desc_valid_name(arg_name, sizeof out->arg_name))
                return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
        }
        uint32_t tid = NVMTL_AIR_SEM_NO_INDEX;
        rc = nv_desc_resolve_named_type(mod, type_name, &tid);
        if (rc) return rc;
        if (ordinal > NVMTL_AIR_DESCRIPTOR_MAX_OUTPUTS) return NVMTL_AIR_DESCRIPTOR_ERR_LIMIT;
        out->role = NVMTL_AIR_DESCRIPTOR_OUTPUT_RENDER_TARGET;
        rc = nv_desc_copy_string(out->semantic, sizeof out->semantic,
                                 "air.render_target");
        if (rc) return rc;
        rc = nv_desc_copy_string(out->type_name, sizeof out->type_name, type_name);
        if (rc) return rc;
        out->type_id = tid;
        out->slot = (uint32_t)rt;
        out->render_target_index = (uint32_t)rt;
        out->has_aux_index = has_aux ? 1u : 0u;
        out->aux_index = has_aux ? (uint32_t)aux : 0u;
        if (has_name) {
            rc = nv_desc_copy_string(out->arg_name, sizeof out->arg_name, arg_name);
            if (rc) return rc;
            out->has_arg_name = 1u;
        }
        out->field_mask = NVMTL_AIR_DESCRIPTOR_FIELD_INDEX |
                          NVMTL_AIR_DESCRIPTOR_FIELD_SLOT |
                          NVMTL_AIR_DESCRIPTOR_FIELD_SEMANTIC |
                          NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_NAME |
                          NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_ID;
        if (has_aux) out->field_mask |= NVMTL_AIR_DESCRIPTOR_FIELD_AUX_INDEX;
        if (has_name) out->field_mask |= NVMTL_AIR_DESCRIPTOR_FIELD_ARG_NAME;
        return NV_DESC_OK;
    }

    if ((strcmp(first, "air.position") == 0) ||
        (node->operand_count == 3u && strcmp(first, "air.arg_type_name") == 0)) {
        int is_pos_third = 0;
        if (node->operand_count == 3u) {
            rc = nv_desc_op_is_key(mod, node, 2u, "air.position", &is_pos_third);
            if (rc) return rc;
        }
        if (strcmp(first, "air.position") != 0 && !is_pos_third)
            return NVMTL_AIR_DESCRIPTOR_ERR_UNSUPPORTED;
        if (t.pos_key != 1u || t.type_key != 1u || t.name_key > 1u ||
            t.rt_key || t.vo_key || t.generated || t.interp || t.persp ||
            t.access || t.unused_key || t.loc_key || t.as_key ||
            t.size_key || t.align_key || t.fi_key || t.buf_key ||
            t.vid_key || t.tpg_key)
            return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
        const uint32_t nops = node->operand_count;
        const char *type_name = NULL, *arg_name = NULL;
        int ok = 0;
        if (nops == 5u) {
            if (t.name_key != 1u) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
            rc = nv_desc_op_is_key(mod, node, 1u, "air.arg_type_name", &ok);
            if (rc) return rc;
            if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
            rc = nv_desc_operand_string(mod, node, 2u, &type_name, &is_str);
            if (rc) return rc;
            if (!is_str) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
            rc = nv_desc_op_is_key(mod, node, 3u, "air.arg_name", &ok);
            if (rc) return rc;
            if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
            rc = nv_desc_operand_string(mod, node, 4u, &arg_name, &is_str);
            if (rc) return rc;
            if (!is_str) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
            if (!nv_desc_valid_name(arg_name, sizeof out->arg_name))
                return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
        } else if (nops == 3u) {
            if (t.name_key) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
            rc = nv_desc_op_is_key(mod, node, 0u, "air.arg_type_name", &ok);
            if (rc) return rc;
            if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
            rc = nv_desc_operand_string(mod, node, 1u, &type_name, &is_str);
            if (rc) return rc;
            if (!is_str) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
            rc = nv_desc_op_is_key(mod, node, 2u, "air.position", &ok);
            if (rc) return rc;
            if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
        } else {
            return nops < 3u ? NVMTL_AIR_DESCRIPTOR_ERR_TRUNCATED
                             : NVMTL_AIR_DESCRIPTOR_ERR_UNSUPPORTED;
        }
        if (!nv_desc_valid_type_name(type_name, sizeof out->type_name))
            return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
        uint32_t tid = NVMTL_AIR_SEM_NO_INDEX;
        rc = nv_desc_resolve_named_type(mod, type_name, &tid);
        if (rc) return rc;
        out->role = NVMTL_AIR_DESCRIPTOR_OUTPUT_VERTEX_POSITION;
        out->is_builtin = 1u;
        rc = nv_desc_copy_string(out->semantic, sizeof out->semantic, "air.position");
        if (rc) return rc;
        rc = nv_desc_copy_string(out->type_name, sizeof out->type_name, type_name);
        if (rc) return rc;
        out->type_id = tid;
        out->field_mask = NVMTL_AIR_DESCRIPTOR_FIELD_SEMANTIC |
                          NVMTL_AIR_DESCRIPTOR_FIELD_BUILTIN |
                          NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_NAME |
                          NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_ID;
        if (arg_name) {
            rc = nv_desc_copy_string(out->arg_name, sizeof out->arg_name, arg_name);
            if (rc) return rc;
            out->has_arg_name = 1u;
            out->field_mask |= NVMTL_AIR_DESCRIPTOR_FIELD_ARG_NAME;
        }
        return NV_DESC_OK;
    }

    if (strcmp(first, "air.vertex_output") == 0) {
        if (t.vo_key != 1u || t.type_key != 1u || t.name_key != 1u ||
            t.generated > 1u || t.rt_key || t.pos_key || t.fi_key ||
            t.buf_key || t.vid_key || t.tpg_key || t.interp || t.persp ||
            t.access || t.unused_key || t.loc_key || t.as_key ||
            t.size_key || t.align_key)
            return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
        const uint32_t nops = node->operand_count;
        if (nops != 5u && nops != 6u)
            return nops < 5u ? NVMTL_AIR_DESCRIPTOR_ERR_TRUNCATED
                             : NVMTL_AIR_DESCRIPTOR_ERR_UNSUPPORTED;
        const int has_gen = (nops == 6u);
        if ((t.generated == 1u) != has_gen)
            return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
        uint32_t pi = 1u;
        if (has_gen) {
            const char *gen = NULL;
            rc = nv_desc_operand_string(mod, node, 1u, &gen, &is_str);
            if (rc) return rc;
            if (!is_str || !nv_desc_generated_valid(gen))
                return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
            rc = nv_desc_copy_string(out->generated_name,
                                     sizeof out->generated_name, gen);
            if (rc) return rc;
            out->has_generated_name = 1u;
            pi = 2u;
        }
        int ok = 0;
        rc = nv_desc_op_is_key(mod, node, pi, "air.arg_type_name", &ok);
        if (rc) return rc;
        if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
        const char *type_name = NULL;
        rc = nv_desc_operand_string(mod, node, pi + 1u, &type_name, &is_str);
        if (rc) return rc;
        if (!is_str || !nv_desc_valid_type_name(type_name, sizeof out->type_name))
            return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
        rc = nv_desc_op_is_key(mod, node, pi + 2u, "air.arg_name", &ok);
        if (rc) return rc;
        if (!ok) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
        const char *arg_name = NULL;
        rc = nv_desc_operand_string(mod, node, pi + 3u, &arg_name, &is_str);
        if (rc) return rc;
        if (!is_str || !nv_desc_valid_name(arg_name, sizeof out->arg_name))
            return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
        uint32_t tid = NVMTL_AIR_SEM_NO_INDEX;
        rc = nv_desc_resolve_named_type(mod, type_name, &tid);
        if (rc) return rc;
        out->role = NVMTL_AIR_DESCRIPTOR_OUTPUT_VERTEX_OUTPUT;
        rc = nv_desc_copy_string(out->semantic, sizeof out->semantic,
                                 "air.vertex_output");
        if (rc) return rc;
        rc = nv_desc_copy_string(out->type_name, sizeof out->type_name, type_name);
        if (rc) return rc;
        rc = nv_desc_copy_string(out->arg_name, sizeof out->arg_name, arg_name);
        if (rc) return rc;
        out->type_id = tid;
        out->has_arg_name = 1u;
        out->field_mask = NVMTL_AIR_DESCRIPTOR_FIELD_SEMANTIC |
                          NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_NAME |
                          NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_ID |
                          NVMTL_AIR_DESCRIPTOR_FIELD_ARG_NAME;
        if (has_gen) out->field_mask |= NVMTL_AIR_DESCRIPTOR_FIELD_GENERATED;
        return NV_DESC_OK;
    }
    return NVMTL_AIR_DESCRIPTOR_ERR_UNSUPPORTED;
}

static int nv_desc_parse_return(const nvmtl_air_sem_module_t *mod,
                                const nvmtl_air_sem_function_t *fn,
                                nvmtl_air_descriptor_module_t *out)
{
    out->return_kind = NVMTL_AIR_DESCRIPTOR_RETURN_NONE;
    out->return_value_id = NVMTL_AIR_SEM_NO_INDEX;
    out->return_param_index = NVMTL_AIR_SEM_NO_INDEX;
    out->return_param_type_id = NVMTL_AIR_SEM_NO_INDEX;
    out->return_const_index = NVMTL_AIR_SEM_NO_INDEX;
    out->return_type_id = NVMTL_AIR_SEM_NO_INDEX;
    if (!fn->has_return) return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    if (fn->ret_type >= mod->type_count) return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
    if (fn->return_void) {
        if (mod->types[fn->ret_type].kind != NVMTL_AIR_SEM_TYPE_VOID)
            return NVMTL_AIR_DESCRIPTOR_ERR_TYPE;
        if (fn->return_value_id != NVMTL_AIR_SEM_NO_INDEX ||
            fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX)
            return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
        out->return_kind = NVMTL_AIR_DESCRIPTOR_RETURN_VOID;
        out->return_type_id = fn->ret_type;
        out->field_mask |= NVMTL_AIR_DESCRIPTOR_FIELD_RETURN;
        return NV_DESC_OK;
    }
    if (fn->return_type_id != fn->ret_type)
        return NVMTL_AIR_DESCRIPTOR_ERR_TYPE;
    if (fn->return_const_index != NVMTL_AIR_SEM_NO_INDEX) {
        if (fn->return_const_index >= mod->const_count)
            return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
        const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, fn->return_const_index);
        if (c->type_id != fn->ret_type || !c->executable)
            return NVMTL_AIR_DESCRIPTOR_ERR_TYPE;
        out->return_kind = NVMTL_AIR_DESCRIPTOR_RETURN_CONSTANT;
        out->return_const_index = fn->return_const_index;
        out->return_value_id = fn->return_value_id;
        out->return_type_id = fn->ret_type;
        out->field_mask |= NVMTL_AIR_DESCRIPTOR_FIELD_RETURN;
        return NV_DESC_OK;
    }
    if (fn->return_value_id == NVMTL_AIR_SEM_NO_INDEX)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    if (fn->return_value_id < fn->value_base)
        return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
    const uint32_t rel = fn->return_value_id - fn->value_base;
    if (rel < fn->param_count) {
        if (fn->param_types[rel] != fn->return_type_id)
            return NVMTL_AIR_DESCRIPTOR_ERR_TYPE;
        out->return_kind = NVMTL_AIR_DESCRIPTOR_RETURN_ARGUMENT;
        out->return_value_id = fn->return_value_id;
        out->return_param_index = rel;
        out->return_param_type_id = fn->param_types[rel];
        out->return_type_id = fn->ret_type;
        out->field_mask |= NVMTL_AIR_DESCRIPTOR_FIELD_RETURN;
        return NV_DESC_OK;
    }
    if (fn->inst_count <= NVMTL_AIR_SEM_MAX_EXT_INSTRS) {
        for (uint32_t i = 0; i < fn->inst_count; i++) {
            if (nv_sem_fn_inst(mod, fn, i)->value_id == fn->return_value_id) {
                out->return_kind = NVMTL_AIR_DESCRIPTOR_RETURN_INSTRUCTION;
                out->return_value_id = fn->return_value_id;
                out->return_type_id = fn->ret_type;
                out->field_mask |= NVMTL_AIR_DESCRIPTOR_FIELD_RETURN;
                return NV_DESC_OK;
            }
        }
    }
    return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
}

static int nv_desc_parse_data(const nvmtl_air_sem_module_t *mod,
                              nvmtl_air_descriptor_module_t *out)
{
    uint32_t data_consts = 0u;
    for (uint32_t ci = 0; ci < mod->const_count; ci++) {
        if ((*nv_sem_const_at(mod, ci)).kind == NVMTL_AIR_SEM_CONST_DATA)
            data_consts++;
    }
    if (data_consts > NVMTL_AIR_DESCRIPTOR_MAX_DATA_CONSTANTS)
        return NVMTL_AIR_DESCRIPTOR_ERR_LIMIT;
    if (data_consts == 0u) return NV_DESC_OK;

    for (uint32_t ci = 0; ci < mod->const_count; ci++) {
        const nvmtl_air_sem_const_t *c = nv_sem_const_at(mod, ci);
        if (!c) return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
        if (c->kind != NVMTL_AIR_SEM_CONST_DATA) continue;
        if (c->type_id >= mod->type_count)
            return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
        const nvmtl_air_sem_type_t *t = &mod->types[c->type_id];
        if (t->kind != NVMTL_AIR_SEM_TYPE_ARRAY)
            return NVMTL_AIR_DESCRIPTOR_ERR_TYPE;
        if (t->array_len != c->elem_count || t->elem_type != c->elem_type)
            return NVMTL_AIR_DESCRIPTOR_ERR_TYPE;
        if (c->elem_type >= mod->type_count)
            return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
        const nvmtl_air_sem_type_t *et = &mod->types[c->elem_type];
        if (et->kind != NVMTL_AIR_SEM_TYPE_INTEGER || et->int_bits == 0u ||
            et->int_bits > 64u)
            return NVMTL_AIR_DESCRIPTOR_ERR_TYPE;
        if (c->elem_count == 0u ||
            c->elem_count > NVMTL_AIR_DESCRIPTOR_MAX_DATA_ELEMENTS)
            return NVMTL_AIR_DESCRIPTOR_ERR_LIMIT;
        if (c->bit_width != c->elem_count * et->int_bits)
            return NVMTL_AIR_DESCRIPTOR_ERR_TYPE;
        if (!c->executable) return NVMTL_AIR_DESCRIPTOR_ERR_TYPE;
        const uint64_t mask = (et->int_bits == 64u)
                                  ? UINT64_MAX
                                  : (((uint64_t)1u << et->int_bits) - 1u);
        for (uint32_t i = 0; i < c->elem_count; i++) {
            if (c->elem_bits[i] > mask)
                return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
        }

        uint32_t matches = 0u;
        const char *flag_name = NULL;
        int64_t behavior = 0;
        uint32_t md_value_idx = NVMTL_AIR_SEM_NO_INDEX;
        for (uint32_t bi = 0; bi < mod->md_named_count; bi++) {
            const nvmtl_air_sem_md_named_t *b = &mod->md_named[bi];
            if (b->name[0] == 0 ||
                memchr(b->name, 0, sizeof b->name) == NULL)
                return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
            if ((uint64_t)b->ref_offset + b->ref_count >
                mod->md_named_ref_count)
                return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
            if (strcmp(b->name, "llvm.module.flags") != 0) continue;
            for (uint32_t ri = 0; ri < b->ref_count; ri++) {
                const uint32_t ref = mod->md_named_refs[b->ref_offset + ri];
                if (ref >= mod->md_count)
                    return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
                const nvmtl_air_sem_md_t *fn_node = &mod->metadata[ref];
                if (fn_node->kind != NVMTL_AIR_SEM_MD_NODE ||
                    fn_node->operand_count != 3u)
                    continue;
                const char *key = NULL;
                int is_str = 0;
                int rc = nv_desc_operand_string(mod, fn_node, 1u, &key, &is_str);
                if (rc) return rc;
                if (!is_str || !key) continue;
                int32_t val_md_idx = -1;
                rc = nv_desc_operand(mod, fn_node, 2u, &val_md_idx);
                if (rc) return rc;
                if (val_md_idx < 0 || (uint32_t)val_md_idx >= mod->md_count)
                    return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
                const nvmtl_air_sem_md_t *vm = &mod->metadata[(uint32_t)val_md_idx];
                if (vm->kind != NVMTL_AIR_SEM_MD_VALUE ||
                    vm->value_id >= mod->value_count)
                    continue;
                const nvmtl_air_sem_value_t *v = nv_sem_mod_value(mod, vm->value_id);
                if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
                    v->index != ci)
                    continue;
                int32_t beh = 0;
                rc = nv_desc_operand_i32(mod, fn_node, 0u, &beh);
                if (rc) return rc;
                if (vm->value_type_id != c->type_id ||
                    v->type_id != c->type_id)
                    return NVMTL_AIR_DESCRIPTOR_ERR_TYPE;
                matches++;
                flag_name = key;
                behavior = beh;
                md_value_idx = (uint32_t)val_md_idx;
                if (matches > 1u)
                    return NVMTL_AIR_DESCRIPTOR_ERR_DUPLICATE;
            }
        }
        if (matches == 0u) {
            /* A module-level DATA constant without a proven flag/role is
             * insufficient evidence: fail closed rather than guessing. */
            return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
        }
        if (out->data_count >= NVMTL_AIR_DESCRIPTOR_MAX_DATA_CONSTANTS)
            return NVMTL_AIR_DESCRIPTOR_ERR_LIMIT;
        nvmtl_air_descriptor_data_t *d = &out->data[out->data_count++];
        memset(d, 0, sizeof *d);
        d->const_index = ci;
        d->value_id = c->value_id;
        d->type_id = c->type_id;
        d->elem_type = c->elem_type;
        d->elem_count = c->elem_count;
        d->bit_width = c->bit_width;
        d->element_count = c->elem_count;
        for (uint32_t i = 0; i < c->elem_count; i++)
            d->elements[i] = c->elem_bits[i];
        d->role = NVMTL_AIR_DESCRIPTOR_DATA_ROLE_MODULE_FLAG;
        int rc = nv_desc_copy_string(d->module_flag_name,
                                     sizeof d->module_flag_name, flag_name);
        if (rc) return rc;
        d->module_flag_behavior = behavior;
        d->metadata_index = md_value_idx;
        d->field_mask = NVMTL_AIR_DESCRIPTOR_FIELD_DATA |
                        NVMTL_AIR_DESCRIPTOR_FIELD_SEMANTIC |
                        NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_ID |
                        NVMTL_AIR_DESCRIPTOR_FIELD_SLOT;
    }
    return NV_DESC_OK;
}

static int nv_desc_parse_impl(const nvmtl_air_sem_module_t *mod,
                              nvmtl_air_descriptor_module_t *out)
{
    int rc;
    if (mod->air_stage != NVMTL_AIR_SEM_STAGE_KERNEL &&
        mod->air_stage != NVMTL_AIR_SEM_STAGE_VERTEX &&
        mod->air_stage != NVMTL_AIR_SEM_STAGE_FRAGMENT)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    const char *want_entry = mod->air_stage == NVMTL_AIR_SEM_STAGE_KERNEL
                                 ? "air.kernel"
                             : mod->air_stage == NVMTL_AIR_SEM_STAGE_VERTEX
                                 ? "air.vertex" : "air.fragment";
    if (memchr(mod->air_entry_name, 0, sizeof mod->air_entry_name) == NULL)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    if (strcmp(mod->air_entry_name, want_entry) != 0)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    rc = nv_desc_copy_string(out->entry_name, sizeof out->entry_name,
                             mod->air_entry_name);
    if (rc) return rc;
    out->stage = mod->air_stage;
    out->entry_node = mod->air_entry_node;
    out->entry_function = mod->air_entry_function;
    if (mod->air_entry_function >= mod->func_count ||
        mod->air_entry_function >= NVMTL_AIR_SEM_MAX_FUNCTION_DEFS)
        return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;

    const nvmtl_air_sem_md_t *entry = NULL;
    rc = nv_desc_md_node(mod, (int32_t)mod->air_entry_node, &entry);
    if (rc) return rc;
    if (entry->kind != NVMTL_AIR_SEM_MD_NODE || entry->operand_count != 3u)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    const nvmtl_air_sem_md_t *inp = NULL, *outp = NULL;
    rc = nv_desc_md_node(mod, (int32_t)mod->air_inputs_node, &inp);
    if (rc) return rc;
    rc = nv_desc_md_node(mod, (int32_t)mod->air_outputs_node, &outp);
    if (rc) return rc;
    if (inp->kind != NVMTL_AIR_SEM_MD_NODE ||
        outp->kind != NVMTL_AIR_SEM_MD_NODE)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    int32_t fn_md_idx = -1, in_md_idx = -1, out_md_idx = -1;
    rc = nv_desc_operand(mod, entry, 0u, &fn_md_idx);
    if (rc) return rc;
    rc = nv_desc_operand(mod, entry, 1u, &out_md_idx);
    if (rc) return rc;
    rc = nv_desc_operand(mod, entry, 2u, &in_md_idx);
    if (rc) return rc;
    if (fn_md_idx < 0 || (uint32_t)fn_md_idx >= mod->md_count)
        return NVMTL_AIR_DESCRIPTOR_ERR_RANGE;
    const nvmtl_air_sem_md_t *fmn = &mod->metadata[(uint32_t)fn_md_idx];
    if (fmn->kind != NVMTL_AIR_SEM_MD_VALUE ||
        fmn->value_id >= mod->value_count)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    const nvmtl_air_sem_value_t *fv = nv_sem_mod_value(mod, fmn->value_id);
    if (fv->kind != NVMTL_AIR_SEM_VALUE_FUNCTION ||
        fv->index != mod->air_entry_function)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    if ((uint32_t)in_md_idx != mod->air_inputs_node ||
        (uint32_t)out_md_idx != mod->air_outputs_node)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;

    const nvmtl_air_sem_function_t *fn = &mod->functions[mod->air_entry_function];
    if (fn->type_id >= mod->type_count ||
        mod->types[fn->type_id].kind != NVMTL_AIR_SEM_TYPE_FUNCTION ||
        fn->param_count > NVMTL_AIR_SEM_MAX_PARAMS ||
        mod->types[fn->type_id].param_count != fn->param_count ||
        mod->types[fn->type_id].ret_type != fn->ret_type)
        return NVMTL_AIR_DESCRIPTOR_ERR_TYPE;
    for (uint32_t i = 0; i < fn->param_count; i++) {
        if (fn->param_types[i] >= mod->type_count ||
            mod->types[fn->type_id].param_types[i] != fn->param_types[i])
            return NVMTL_AIR_DESCRIPTOR_ERR_TYPE;
    }
    if (inp->operand_count > NVMTL_AIR_DESCRIPTOR_MAX_INPUTS ||
        outp->operand_count > NVMTL_AIR_DESCRIPTOR_MAX_OUTPUTS)
        return NVMTL_AIR_DESCRIPTOR_ERR_LIMIT;
    if (inp->operand_count != fn->param_count)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;
    if ((mod->air_stage == NVMTL_AIR_SEM_STAGE_VERTEX ||
         mod->air_stage == NVMTL_AIR_SEM_STAGE_FRAGMENT) &&
        outp->operand_count == 0u)
        return NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT;

    out->input_count = inp->operand_count;
    for (uint32_t i = 0; i < inp->operand_count; i++) {
        int32_t dm = -1;
        rc = nv_desc_operand(mod, inp, i, &dm);
        if (rc) return rc;
        rc = nv_desc_parse_input(mod, dm, i, fn, &out->inputs[i]);
        if (rc) return rc;
        out->field_mask |= out->inputs[i].field_mask;
    }
    if (out->input_count > 1u) {
        for (uint32_t i = 0; i < out->input_count; i++) {
            for (uint32_t j = i + 1u; j < out->input_count; j++) {
                if (out->inputs[i].param_index == out->inputs[j].param_index)
                    return NVMTL_AIR_DESCRIPTOR_ERR_DUPLICATE;
            }
        }
    }

    out->output_count = outp->operand_count;
    uint32_t rt_seen = 0u;
    for (uint32_t i = 0; i < outp->operand_count; i++) {
        int32_t dm = -1;
        rc = nv_desc_operand(mod, outp, i, &dm);
        if (rc) return rc;
        rc = nv_desc_parse_output(mod, dm, i, &out->outputs[i]);
        if (rc) return rc;
        out->field_mask |= out->outputs[i].field_mask;
        if (out->outputs[i].role == NVMTL_AIR_DESCRIPTOR_OUTPUT_RENDER_TARGET) {
            const uint32_t bit = 1u << out->outputs[i].render_target_index;
            if (rt_seen & bit) return NVMTL_AIR_DESCRIPTOR_ERR_DUPLICATE;
            rt_seen |= bit;
        }
    }

    rc = nv_desc_parse_return(mod, fn, out);
    if (rc) return rc;
    rc = nv_desc_parse_data(mod, out);
    if (rc) return rc;
    if (out->data_count) out->field_mask |= NVMTL_AIR_DESCRIPTOR_FIELD_DATA;
    return NV_DESC_OK;
}

int nvmtl_air_decode_descriptor_parse(const nvmtl_air_sem_module_t *mod,
                                      nvmtl_air_descriptor_module_t *out)
{
    if (!out) return NVMTL_AIR_DESCRIPTOR_ERR_ARGUMENT;
    memset(out, 0, sizeof *out);
    if (!mod) return NVMTL_AIR_DESCRIPTOR_ERR_ARGUMENT;
    const int rc = nv_desc_parse_impl(mod, out);
    if (rc != NV_DESC_OK) {
        memset(out, 0, sizeof *out);
        return rc;
    }
    return NV_DESC_OK;
}

const char *nvmtl_air_decode_descriptor_status_str(int status)
{
    switch (status) {
    case NVMTL_AIR_DESCRIPTOR_OK:               return "ok";
    case NVMTL_AIR_DESCRIPTOR_ERR_ARGUMENT:     return "argument error";
    case NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT: return "insufficient descriptor evidence";
    case NVMTL_AIR_DESCRIPTOR_ERR_TYPE:         return "wrong descriptor index/field type";
    case NVMTL_AIR_DESCRIPTOR_ERR_DUPLICATE:    return "duplicate descriptor field or slot";
    case NVMTL_AIR_DESCRIPTOR_ERR_RANGE:        return "descriptor reference out of range";
    case NVMTL_AIR_DESCRIPTOR_ERR_LIMIT:        return "descriptor bound exceeded";
    case NVMTL_AIR_DESCRIPTOR_ERR_UNSUPPORTED:  return "unsupported descriptor shape";
    case NVMTL_AIR_DESCRIPTOR_ERR_TRUNCATED:    return "truncated descriptor operands";
    case NVMTL_AIR_DESCRIPTOR_ERR_SLOT:         return "descriptor slot evidence mismatch";
    default:                                    return "unknown";
    }
}
