/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_function_body.h - independent AIR FUNCTION_BLOCK (block id 12)
 * body semantic validation module.
 *
 * SCOPE
 * -----
 * This module is deliberately independent of the shared AIR semantic
 * dispatcher, type table and constants/property blocks.  It does not read a
 * bitstream itself and it does not modify any existing module.
 *
 * Dependencies are explicit read-only callbacks supplied by the caller:
 *   - type_get():  look up a type by module type id (read-only view);
 *   - value_count(): current value-list length before the next record;
 *   - value_get(): look up a module/constant/parameter/global value by
 *     absolute value id (read-only view);
 *   - decl_count()/decl_get(): read the MODULE_CODE_FUNCTION declaration
 *     table in module order.
 *
 * Integration point: the shared bitstream reader already decodes TLV-style
 * bitcode records into {code, operands, payload}.  For every record of a
 * block 12 FUNCTION_BLOCK body, the future dispatcher can call
 * nvmtl_afb_body_record() in stream order (records from nested CONSTANTS
 * blocks are handled by the existing semantic layer; their values appear as a
 * larger value_count and are resolved through value_get()).  nvmtl_afb_body_
 * begin()/end() delimit one function body.  nvmtl_afb_mapping_*() verifies
 * that function bodies map one-to-one, in order, to non-prototype
 * MODULE_CODE_FUNCTION declarations.
 *
 * Supported real-sample subset (fail closed):
 *   - DECLAREBLOCKS (1): exactly one, first, 1..NVMTL_AFB_MAX_BLOCKS blocks;
 *   - basic block structure with exactly one terminator per declared block;
 *   - RETURN (10), conditional/unconditional BR (11), SWITCH (12) using
 *     absolute block ids and the measured header layout
 *     [cond-type, cond-relative-id, default-block, (case-value-abs-id,
 *      case-block)...], and UNREACHABLE (15);
 *   - BINOP (2): add/fadd, sub/fsub, mul/fmul, udiv, sdiv/fdiv, urem,
 *     srem/frem, shl, lshr, ashr, and, or, xor on scalar or vector integer
 *     (1..64 bits) and f16/f32 operands, with opcode/type-compatible flags;
 *   - CAST (3): trunc, zext, sext, fptoui, fptosi, uitofp, sitofp, fptrunc,
 *     fpext, ptrtoint, inttoptr, bitcast with type/shape checks.
 *
 * Every other block-12 record code, cast opcode, type shape or flag bit is
 * rejected with a structured error.  Relative value ids are validated
 * against the current value count (id == count - relative, relative >= 1);
 * undefined ids, invalid types, branch/switch targets outside the declared
 * block range, non-i1 branch conditions, non-constant switch cases, duplicate
 * blocks, missing/extra terminators and function declaration mapping
 * mismatches are rejected fail-closed.
 *
 * This module performs no I/O, reads no environment, loads no dynamic
 * library, allocates only bounded per-body result state, and has no LLVM,
 * Vulkan-family runtime, translation fallback or IOKit dependency.
 */
#ifndef NVMTL_AIR_FUNCTION_BODY_H
#define NVMTL_AIR_FUNCTION_BODY_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_air_decode.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_AFB_CONTRACT_VERSION 1u

#define NVMTL_AFB_BLOCK_FUNCTION 12u

/* Budgets measured from the 187-entry AIR sample (max blocks 546, max
 * records/body 8119, max operands in a block-12 record 247). */
#define NVMTL_AFB_MAX_BLOCKS     4096u
#define NVMTL_AFB_MAX_RECORDS    16384u
#define NVMTL_AFB_MAX_RECORD_OPS 256u
#define NVMTL_AFB_MAX_RESULTS    16384u
#define NVMTL_AFB_MAX_DECLS      4096u
#define NVMTL_AFB_MAX_PARAMS     256u
#define NVMTL_AFB_MAX_VEC_LANES  4u
#define NVMTL_AFB_NO_INDEX       UINT32_MAX

/* Block-12 record codes (public LLVM bitcode format). */
#define NVMTL_AFB_CODE_DECLAREBLOCKS 1u
#define NVMTL_AFB_CODE_BINOP         2u
#define NVMTL_AFB_CODE_CAST          3u
#define NVMTL_AFB_CODE_RET           10u
#define NVMTL_AFB_CODE_BR            11u
#define NVMTL_AFB_CODE_SWITCH        12u
#define NVMTL_AFB_CODE_UNREACHABLE   15u

/* Record payload kinds (mirror the bitstream reader's payload tags). */
#define NVMTL_AFB_PAYLOAD_NONE  0u
#define NVMTL_AFB_PAYLOAD_ARRAY 1u
#define NVMTL_AFB_PAYLOAD_BLOB  2u

/* Read-only type kinds. FLOAT/HALF share NVMTL_AFB_TYPE_FLOAT and are
 * distinguished by float_bits (16 or 32). */
#define NVMTL_AFB_TYPE_UNKNOWN  0u
#define NVMTL_AFB_TYPE_VOID     1u
#define NVMTL_AFB_TYPE_INTEGER  2u
#define NVMTL_AFB_TYPE_FLOAT    3u
#define NVMTL_AFB_TYPE_POINTER  4u
#define NVMTL_AFB_TYPE_VECTOR   5u
#define NVMTL_AFB_TYPE_FUNCTION 6u
#define NVMTL_AFB_TYPE_STRUCT   7u
#define NVMTL_AFB_TYPE_ARRAY    8u
#define NVMTL_AFB_TYPE_LABEL    9u
#define NVMTL_AFB_TYPE_METADATA 10u
#define NVMTL_AFB_TYPE_OPAQUE   11u

/* Read-only value kinds. */
#define NVMTL_AFB_VALUE_NONE        0u
#define NVMTL_AFB_VALUE_FUNCTION    1u
#define NVMTL_AFB_VALUE_CONSTANT    2u
#define NVMTL_AFB_VALUE_ARGUMENT    3u
#define NVMTL_AFB_VALUE_INSTRUCTION 4u
#define NVMTL_AFB_VALUE_GLOBAL      5u
#define NVMTL_AFB_VALUE_OTHER       6u

/* Structured status codes (0 = OK; all rejections are negative). */
#define NVMTL_AFB_OK                            0
#define NVMTL_AFB_DONE                          1
#define NVMTL_AFB_ERR_ARG                      -1
#define NVMTL_AFB_ERR_NOMEM                    -2
#define NVMTL_AFB_ERR_STATE                    -3
#define NVMTL_AFB_ERR_MALFORMED                -4
#define NVMTL_AFB_ERR_RECORD_OPERANDS          -5
#define NVMTL_AFB_ERR_PAYLOAD                  -6
#define NVMTL_AFB_ERR_LIMIT                    -7
#define NVMTL_AFB_ERR_BAD_TYPE                 -8
#define NVMTL_AFB_ERR_UNSUPPORTED_TYPE         -9
#define NVMTL_AFB_ERR_INVALID_REFERENCE        -10
#define NVMTL_AFB_ERR_TYPE_MISMATCH            -11
#define NVMTL_AFB_ERR_UNSUPPORTED_OP           -12
#define NVMTL_AFB_ERR_UNSUPPORTED_CAST         -13
#define NVMTL_AFB_ERR_UNSUPPORTED_FLAGS        -14
#define NVMTL_AFB_ERR_CONTROL_FLOW             -15
#define NVMTL_AFB_ERR_DECL_MISMATCH            -16

/* CAST opcodes (public LLVM bitcode format). */
#define NVMTL_AFB_CAST_TRUNC        0u
#define NVMTL_AFB_CAST_ZEXT         1u
#define NVMTL_AFB_CAST_SEXT         2u
#define NVMTL_AFB_CAST_FPTOUI       3u
#define NVMTL_AFB_CAST_FPTOSI       4u
#define NVMTL_AFB_CAST_UITOFP       5u
#define NVMTL_AFB_CAST_SITOFP       6u
#define NVMTL_AFB_CAST_FPTRUNC      7u
#define NVMTL_AFB_CAST_FPEXT        8u
#define NVMTL_AFB_CAST_PTRTOINT     9u
#define NVMTL_AFB_CAST_INTTOPTR    10u
#define NVMTL_AFB_CAST_BITCAST     11u

/* BINOP opcodes (LLVM bitcode encoding: integer/float pairs share a code
 * and the operand type selects the float form). */
#define NVMTL_AFB_BINOP_ADD   0u
#define NVMTL_AFB_BINOP_SUB   1u
#define NVMTL_AFB_BINOP_MUL   2u
#define NVMTL_AFB_BINOP_UDIV  3u
#define NVMTL_AFB_BINOP_SDIV  4u
#define NVMTL_AFB_BINOP_UREM  5u
#define NVMTL_AFB_BINOP_SREM  6u
#define NVMTL_AFB_BINOP_SHL   7u
#define NVMTL_AFB_BINOP_LSHR  8u
#define NVMTL_AFB_BINOP_ASHR  9u
#define NVMTL_AFB_BINOP_AND  10u
#define NVMTL_AFB_BINOP_OR   11u
#define NVMTL_AFB_BINOP_XOR  12u

/* Calling conventions and linkages observed/checked for function declarations. */
#define NVMTL_AFB_CALLING_CONV_C      0u
#define NVMTL_AFB_CALLING_CONV_FASTCC 8u
#define NVMTL_AFB_LINKAGE_EXTERNAL    0u
#define NVMTL_AFB_LINKAGE_INTERNAL    3u

typedef struct {
    uint32_t kind;          /* NVMTL_AFB_TYPE_* */
    uint32_t int_bits;      /* INTEGER: 1..64 */
    uint32_t float_bits;    /* FLOAT: 16 or 32 */
    uint32_t pointer_bits;  /* POINTER: caller-supplied pointer size (32/64) */
    uint32_t addrspace;     /* POINTER: address space */
    uint32_t elem_type;     /* VECTOR/ARRAY: element type id */
    uint32_t elem_count;    /* VECTOR: lane count */
    uint32_t ret_type;      /* FUNCTION: return type id */
    uint32_t param_count;   /* FUNCTION: parameter count */
    uint32_t is_vararg;     /* FUNCTION: vararg flag */
} nvmtl_afb_type_t;

typedef struct {
    uint32_t kind;          /* NVMTL_AFB_VALUE_* */
    uint32_t type_id;
} nvmtl_afb_value_t;

typedef struct {
    uint32_t type_id;       /* FUNCTION type id */
    uint32_t is_proto;      /* 0 = definition (needs a body), 1 = declaration */
    uint32_t linkage;       /* 0 external, 3 internal */
    uint32_t calling_conv;  /* 0 C, 8 fastcc */
} nvmtl_afb_function_decl_t;

typedef struct {
    void *ctx;
    /* Read-only type lookup. Returns 0 on success, nonzero if unknown. */
    int (*type_get)(void *ctx, uint32_t type_id, nvmtl_afb_type_t *out);
    /* Current value-list size before the next block-12 record (module values
     * + function parameters + constants + prior instructions). */
    uint32_t (*value_count)(void *ctx);
    /* Read-only absolute value lookup for module/constant/argument/global
     * values (returns 0 on success). */
    int (*value_get)(void *ctx, uint32_t value_id, nvmtl_afb_value_t *out);
    /* Read-only MODULE_CODE_FUNCTION declaration table in module order. */
    uint32_t (*decl_count)(void *ctx);
    int (*decl_get)(void *ctx, uint32_t index, nvmtl_afb_function_decl_t *out);
} nvmtl_afb_env_t;

typedef struct {
    uint32_t code;
    uint32_t op_count;
    const uint64_t *ops;    /* op_count entries; NULL allowed only when 0 */
    uint32_t payload_kind;  /* NVMTL_AFB_PAYLOAD_* */
    uint32_t payload_len;
} nvmtl_afb_record_t;

typedef struct {
    int32_t  status;
    uint32_t record_code;
    uint32_t block_index;   /* NVMTL_AFB_NO_INDEX when not applicable */
    uint32_t op_index;      /* NVMTL_AFB_NO_INDEX when not applicable */
    uint32_t detail;        /* type id / value id / target block / opcode */
} nvmtl_afb_error_t;

typedef struct {
    uint32_t records;
    uint32_t declareblocks;
    uint32_t blocks_declared;
    uint32_t blocks_terminated;
    uint32_t binops;
    uint32_t casts;
    uint32_t returns;
    uint32_t branches;
    uint32_t switches;
    uint32_t unreachables;
    uint32_t value_results;
    uint32_t param_count;
} nvmtl_afb_stats_t;

typedef struct {
    const nvmtl_afb_env_t *env;
    uint32_t decl_total;
    uint32_t decl_scanned;
    uint32_t defined_total;
    uint32_t defined_consumed;
    uint32_t prototypes;
    uint32_t bodies_seen;
    int      initialized;
} nvmtl_afb_mapping_t;

typedef struct nvmtl_afb_body nvmtl_afb_body_t;

/* Stable status text; never returns NULL. */
const char *nvmtl_afb_status_str(int status);

/* ---- Function declaration mapping (read-only) ---- */
int nvmtl_afb_mapping_init(nvmtl_afb_mapping_t *m, const nvmtl_afb_env_t *env,
                           nvmtl_afb_error_t *err);
/* Scan declarations from the cursor until the next non-prototype definition.
 * Returns NVMTL_AFB_OK with out/decl_index filled, or NVMTL_AFB_DONE when no
 * defined declaration remains (prototypes are validated and skipped). */
int nvmtl_afb_mapping_next_defined(nvmtl_afb_mapping_t *m,
                                   nvmtl_afb_function_decl_t *out,
                                   uint32_t *decl_index,
                                   nvmtl_afb_error_t *err);
/* Note that one body will be parsed for the previously returned declaration. */
int nvmtl_afb_mapping_note_body(nvmtl_afb_mapping_t *m,
                                nvmtl_afb_error_t *err);
/* Scan any remaining declarations and verify every definition has a body and
 * every body consumed one definition. */
int nvmtl_afb_mapping_finish(nvmtl_afb_mapping_t *m,
                             nvmtl_afb_error_t *err);

/* ---- One function body (block 12) ---- */
int nvmtl_afb_body_begin(nvmtl_afb_body_t **out,
                         const nvmtl_afb_env_t *env,
                         const nvmtl_afb_function_decl_t *decl,
                         nvmtl_afb_error_t *err);
int nvmtl_afb_body_record(nvmtl_afb_body_t *b,
                          const nvmtl_afb_record_t *rec,
                          nvmtl_afb_error_t *err);
int nvmtl_afb_body_end(nvmtl_afb_body_t *b, nvmtl_afb_error_t *err);
void nvmtl_afb_body_stats(const nvmtl_afb_body_t *b, nvmtl_afb_stats_t *out);
void nvmtl_afb_body_free(nvmtl_afb_body_t *b);

/* ---- Explicit read-only adapter for the existing semantic layer ----
 * Reads only const nvmtl_air_sem_module_t fields (types, values, the single
 * defined function declaration); never writes to the semantic module. The
 * existing semantic decoder supports one function, so decl_count is
 * mod->func_count (0 or 1). Bodies with multiple functions/declarations use
 * a caller-supplied env instead.
 */
void nvmtl_afb_env_from_sem_module(nvmtl_afb_env_t *env,
                                   const nvmtl_air_sem_module_t *mod);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_AIR_FUNCTION_BODY_H */
