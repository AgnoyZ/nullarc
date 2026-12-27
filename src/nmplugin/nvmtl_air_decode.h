/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_decode.h - Item 303: original pure-C LLVM-free AIR bitcode
 * container/wrapper and record-traversal boundary.
 *
 * SCOPE (deliberately narrow and fail-closed)
 * ---------------------------------------------
 * This module is the first original-code boundary of the LLVM-free cold AIR
 * decoder. It parses the LLVM bitcode container wrapper and the generic
 * bitstream record container only. It does NOT reconstruct LLVM IR semantics
 * and does NOT emit AIR LLVM IR text. The existing AIR text frontend
 * (tools/stage3_air_nir_poc/air_nir_frontend.c) consumes LLVM IR text, so it
 * cannot consume the output of this module.
 *
 * Supported container formats:
 *   - raw LLVM bitcode beginning with the four magic bytes 'B','C',0xC0,0xDE;
 *   - LLVM bitcode wrapper magic 0x0B17C0DE, version 0, with little-endian
 *     Offset32 >= 20 and Size32 covering the rest of the input exactly
 *     (offset + size == input size). The wrapped stream must itself begin
 *     with the raw bitcode magic.
 *
 * Supported bitstream structure:
 *   - implicit top-level block; nested blocks up to NVMTL_AIR_DECODE_MAX_DEPTH;
 *   - built-in abbreviation IDs (2-bit initial width): END_BLOCK,
 *     ENTER_SUBBLOCK, DEFINE_ABBREV, UNABBREV_RECORD;
 *   - block header: ENTER_SUBBLOCK, blockid vbr8, new abbrev width vbr4,
 *     align32, blocklen32 (32-bit word count including END_BLOCK/alignment);
 *   - local abbreviations and BLOCKINFO-registered abbreviations;
 *   - operand encodings: literal, fixed, VBR, char6, array, blob.
 *
 * For nvmtl_air_decode_scan() only:
 * Supported AIR semantic records: none yet. Only BLOCKINFO structural records
 * (SETBID=1, BLOCKNAME=2, SETRECORDNAME=3) are accepted. Any record in any
 * other block (including MODULE_BLOCK/TYPE/CONSTANTS/FUNCTION/METADATA) and
 * any unknown BLOCKINFO record returns NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD
 * with the exact block id and record code. This is intentional fail-closed
 * rejection, not a semantic decoder. The separate 2C semantic API below
 * decodes a minimal checked version-2 subset into IR and never widens this
 * structural scan.
 *
 * This header has no runtime caller. It performs no I/O, reads no environment,
 * allocates only bounded scratch state, and has no LLVM/Vulkan/IOKit/dlopen
 * dependency. Cache version/namespace and legacy G2/RADV behavior are
 * untouched; a future decoder artifact must define a distinct cache namespace
 * (see docs/item303-llvm-free-air-decode.md).
 */
#ifndef NVMTL_AIR_DECODE_H
#define NVMTL_AIR_DECODE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_AIR_DECODE_CONTRACT_VERSION 1u
#define NVMTL_AIR_DECODE_MAX_INPUT_BYTES  (64u * 1024u * 1024u)

#define NVMTL_AIR_DECODE_RAW_MAGIC      0xDEC04342u /* bytes 'B','C',0xC0,0xDE */
#define NVMTL_AIR_DECODE_WRAPPER_MAGIC  0x0B17C0DEu

#define NVMTL_AIR_DECODE_CONTAINER_RAW     0u
#define NVMTL_AIR_DECODE_CONTAINER_WRAPPER 1u

#define NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID UINT32_MAX
#define NVMTL_AIR_DECODE_BLOCKINFO_BLOCK_ID 0u
#define NVMTL_AIR_DECODE_BLOCKINFO_SETBID   1u
#define NVMTL_AIR_DECODE_BLOCKINFO_BLOCKNAME 2u
#define NVMTL_AIR_DECODE_BLOCKINFO_SETRECORDNAME 3u

/* Internal bounded parser limits (documented; changing them is a contract change). */
#define NVMTL_AIR_DECODE_MAX_DEPTH              8u
#define NVMTL_AIR_DECODE_MAX_GLOBAL_ABBREVS     256u
#define NVMTL_AIR_DECODE_MAX_LOCAL_ABBREVS      64u
#define NVMTL_AIR_DECODE_MAX_ABBREV_OPS         16u
#define NVMTL_AIR_DECODE_MAX_ABBREV_FIELDS      12u
/* Measured real AIR PARAMATTR_GROUP records reach 313 operands (strings are
 * inline); the generic record buffer covers that measured scale. */
#define NVMTL_AIR_DECODE_MAX_RECORD_OPERANDS    64u
#define NVMTL_AIR_DECODE_MAX_ARRAY_ELEMENTS     65536u

typedef enum {
    NVMTL_AIR_DECODE_OK                     =  0,
    NVMTL_AIR_DECODE_ERR_ARG                = -1,
    NVMTL_AIR_DECODE_ERR_NOMEM              = -2,
    NVMTL_AIR_DECODE_ERR_TRUNCATED          = -3,
    NVMTL_AIR_DECODE_ERR_BAD_MAGIC          = -4,
    NVMTL_AIR_DECODE_ERR_BAD_WRAPPER_VERSION = -5,
    NVMTL_AIR_DECODE_ERR_BAD_WRAPPER_BOUNDS = -6,
    NVMTL_AIR_DECODE_ERR_TRAILING_DATA      = -7,
    NVMTL_AIR_DECODE_ERR_OVERSIZE           = -8,
    NVMTL_AIR_DECODE_ERR_MALFORMED          = -9,
    NVMTL_AIR_DECODE_ERR_BAD_ABBREV         = -10,
    NVMTL_AIR_DECODE_ERR_UNSUPPORTED_ABBREV = -11,
    NVMTL_AIR_DECODE_ERR_ABBREV_LIMIT       = -12,
    NVMTL_AIR_DECODE_ERR_RECORD_LIMIT       = -13,
    NVMTL_AIR_DECODE_ERR_ARRAY_LIMIT        = -14,
    NVMTL_AIR_DECODE_ERR_BLOCK_DEPTH        = -15,
    NVMTL_AIR_DECODE_ERR_BLOCK_LENGTH       = -16,
    NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD = -17,
    NVMTL_AIR_DECODE_ERR_UNSUPPORTED_BLOCK  = -18,
    NVMTL_AIR_DECODE_ERR_UNSUPPORTED_VERSION = -19,
    NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE  = -20,
    NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC = -21,
    NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT     = -22
} nvmtl_air_decode_status_t;

typedef struct {
    uint32_t contract_version;
    uint32_t container_kind;       /* RAW or WRAPPER */
    uint32_t wrapper_version;
    uint32_t wrapper_offset;
    uint32_t wrapper_size;
    uint32_t wrapper_cpu_type;
    size_t   stream_offset;        /* byte offset of bitstream data after magic */
    size_t   stream_size;          /* bytes after magic to end of container */
    uint32_t blocks_total;         /* ENTER_SUBBLOCK headers parsed */
    uint32_t blockinfo_blocks;     /* blocks with id 0 */
    uint32_t blockinfo_records;    /* accepted BLOCKINFO records */
    uint32_t blockinfo_setbid;
    uint32_t blockinfo_block_names;
    uint32_t blockinfo_record_names;
    uint32_t global_abbrevs;       /* abbrevs registered through BLOCKINFO */
    uint32_t local_abbrevs;        /* abbrevs defined outside BLOCKINFO */
    uint32_t records_seen;         /* record headers reached (accepted + rejected) */
} nvmtl_air_decode_info_t;

typedef struct {
    int32_t  status;
    uint32_t block_id;             /* UINT32_MAX for top-level */
    uint32_t record_code;          /* UINT32_MAX when not a record error */
    uint32_t abbrev_id;            /* UINT32_MAX when not an abbreviated-record error */
    size_t   bit_offset;           /* absolute bit offset in the input buffer */
    size_t   byte_offset;
} nvmtl_air_decode_error_t;

/*
 * Strictly parse the container and traverse the bitstream structure.
 *
 * Returns NVMTL_AIR_DECODE_OK (0) only if the container and every bitstream
 * block/record encountered are structurally valid and every record is within
 * the explicitly supported structural subset (BLOCKINFO SETBID/BLOCKNAME/
 * SETRECORDNAME). Unsupported semantic records fail closed with
 * NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD; malformed, truncated, oversized
 * and unsupported abbreviation input fail with the corresponding error.
 *
 * `info` must be non-NULL; `err` is optional and, when non-NULL, is updated on
 * both success (status=OK, sentinel fields) and failure.
 */
int nvmtl_air_decode_scan(const uint8_t *air, size_t air_size,
                          nvmtl_air_decode_info_t *info,
                          nvmtl_air_decode_error_t *err);

/* Stable human-readable status text; never returns NULL. */
const char *nvmtl_air_decode_status_str(int status);

/* ---- 2C: minimal checked semantic IR (original C, version-2 bitcode only) ----
 *
 * Supported semantic subset (deliberately small, fail-closed):
 *   - module version record [2] and exactly one defined function;
 *   - TYPE_BLOCK: NUM_ENTRY (must equal the actual non-STRUCT_NAME type count),
 *     VOID, INTEGER (width 1..64), OPAQUE_POINTER [addrspace], legacy POINTER
 *     [pointee, addrspace], FUNCTION [vararg=0, retty, paramty...], and the
 *     structural ARRAY / STRUCT_ANON / STRUCT_NAME / STRUCT_NAMED records used
 *     by real AIR type tables. Type references are backward-only except a
 *     legacy POINTER pointee, which may legally forward-reference a type that
 *     appears later in the same table (value recursion through structs, arrays,
 *     vectors or functions is rejected). FLOAT/VECTOR/HALF/LABEL/OPAQUE/
 *     METADATA type records are parsed and shape-checked but remain fail-closed
 *     semantic rejections outside the documented flag subsets;
 *   - CONSTANTS_BLOCK: SETTYPE + INTEGER (sign-rotated) or NULL;
 *   - FUNCTION_BLOCK: one basic block (DECLAREBLOCKS [1]) and one RET with
 *     either no operand (void return) or one relative value operand
 *     referencing a decoded constant or parameter;
 *   - METADATA_BLOCK: METADATA_STRING_OLD, METADATA_VALUE, METADATA_NODE,
 *     METADATA_NAME/METADATA_NAMED_NODE for one AIR entry named metadata
 *     (!air.kernel, !air.vertex or !air.fragment) naming the function;
 *   - top-level STRTAB_BLOCK [STRTAB_BLOB] for the version-2 function name;
 *   - optional top-level IDENTIFICATION_BLOCK (id 13): at most one, before the
 *     module, with one STRING record (bounded ASCII producer chars) and one
 *     EPOCH [0] record; parsed and validated but not emitted into IR text;
 *   - optional top-level SYMTAB_BLOCK (id 25): one bounded SYMTAB_BLOB record,
 *     structurally validated only (its symbol layout is not interpreted);
 *   - optional MODULE-level SYNC_SCOPE_NAMES_BLOCK (id 26): unique, non-empty,
 *     ordered SYNC_SCOPE_NAME ASCII strings (empty system-scope name allowed);
 *   - MODULE_CODE_TRIPLE / DATALAYOUT strings;
 *   - optional module-level PARAMATTR_GROUP_BLOCK (id 10, group records
 *     [grpid, index, attr...]) and PARAMATTR_BLOCK (id 9, one record per
 *     1-based attribute-list id listing group ids), immediately wired to the
 *     MODULE_CODE_FUNCTION paramattr id. Attribute records are structurally
 *     validated (budgets, duplicate ids, indices, string terminators, known
 *     attribute encodings) and references are validated after module parsing;
 *     attributes are not emitted into the canonical IR text.
 *
 * Unsupported semantic constructs fail closed with
 * NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC: all other instructions
 * (including calls and matrix/intrinsic operations, so air.simdgroup_matrix_8x8
 * is explicitly refused), multiple basic blocks, multiple functions, legacy
 * pointer/aggregate/float types, wide/float/aggregate constants, metadata
 * records other than the minimal set, and unknown module/type/function records.
 * No full LLVM IR text/dialect is claimed; the text emitter emits only this
 * canonical subset (documented in docs/item303-llvm-free-air-decode.md).
 *
 * Gate/default/cache/legacy behavior is unchanged: this API has no runtime
 * caller and does not touch cache records.
 */
#define NVMTL_AIR_SEM_MAX_TYPES          512u
#define NVMTL_AIR_SEM_MAX_FUNCTIONS      1u
#define NVMTL_AIR_SEM_MAX_PARAMS         8u
/* Item 339: measured real AIR type-table budgets (observed maxima: 286 types,
 * 41 function-type parameters, 52 struct fields, 32768 array elements,
 * 50-byte struct names). */
#define NVMTL_AIR_SEM_MAX_TYPE_PARAMS    48u
#define NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS 56u /* alias of the common field limit */
#define NVMTL_AIR_SEM_MAX_ARRAY_ELEMENTS 65536u
#define NVMTL_AIR_SEM_MAX_STRUCT_NAME    56u
#define NVMTL_AIR_SEM_MAX_VALUES         32u
#define NVMTL_AIR_SEM_MAX_CONSTANTS      16u
#define NVMTL_AIR_SEM_MAX_METADATA       64u
#define NVMTL_AIR_SEM_MAX_MD_OPERANDS    16u
#define NVMTL_AIR_SEM_MAX_NAME           64u
#define NVMTL_AIR_SEM_MAX_STRING         64u
#define NVMTL_AIR_SEM_MAX_TRIPLE         64u
#define NVMTL_AIR_SEM_MAX_DATALAYOUT     128u
/* Measured real AIR attribute-table budgets (observed maxima: 117 groups,
 * 95 attribute lists/module, 16 group ids/list, 20 attributes/group, 39
 * parameter attribute index, 30-byte string). */
#define NVMTL_AIR_SEM_MAX_ATTR_GROUPS      128u
#define NVMTL_AIR_SEM_MAX_ATTR_LISTS       128u
#define NVMTL_AIR_SEM_MAX_ATTR_LIST        32u
#define NVMTL_AIR_SEM_MAX_ATTR_GROUP_ATTRS 32u
#define NVMTL_AIR_SEM_MAX_ATTR_INDEX       64u
#define NVMTL_AIR_SEM_MAX_ATTR_STRING      64u
#define NVMTL_AIR_SEM_MAX_ATTR_RECORD_OPERANDS 512u
#define NVMTL_AIR_SEM_MAX_TEXT           4096u
#define NVMTL_AIR_SEM_MAX_INSTRS         16u
#define NVMTL_AIR_SEM_MAX_INST_OPERANDS  4u
#define NVMTL_AIR_SEM_NO_INDEX           UINT32_MAX

#define NVMTL_AIR_SEM_TYPE_VOID      0u
#define NVMTL_AIR_SEM_TYPE_INTEGER   1u
#define NVMTL_AIR_SEM_TYPE_POINTER   2u
#define NVMTL_AIR_SEM_TYPE_FUNCTION  3u
/* Item 316 extended subset (NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR only). */
#define NVMTL_AIR_SEM_TYPE_FLOAT     4u
#define NVMTL_AIR_SEM_TYPE_VECTOR    5u
/* Item 327 guarded interpolation aggregate uses exactly two fields; Item 339
 * provides the generic measured 56-field type-table limit below. */
#define NVMTL_AIR_SEM_TYPE_STRUCT    6u
#define NVMTL_AIR_SEM_TYPE_ARRAY     7u
#define NVMTL_AIR_SEM_TYPE_HALF      8u
#define NVMTL_AIR_SEM_TYPE_LABEL     9u
#define NVMTL_AIR_SEM_TYPE_OPAQUE    10u
#define NVMTL_AIR_SEM_TYPE_METADATA  11u
#define NVMTL_AIR_SEM_MAX_VEC_LANES  4u
/* Common measured 56-field limit; the Item 327 guarded interpolation struct
 * remains exactly two fields. */
#define NVMTL_AIR_SEM_MAX_STRUCT_FIELDS 56u
#define NVMTL_AIR_SEM_STRUCT_INTERP_FIELDS 2u

typedef struct {
    uint32_t kind;
    uint32_t int_bits;
    uint32_t addrspace;
    uint32_t ret_type;
    uint32_t param_count;
    uint32_t param_types[NVMTL_AIR_SEM_MAX_TYPE_PARAMS];
    uint32_t float_bits;           /* FLOAT: 32 (f32 only) */
    uint32_t elem_type;            /* VECTOR/ARRAY element or legacy POINTER pointee id */
    uint32_t elem_count;           /* VECTOR: lane count 1..NVMTL_AIR_SEM_MAX_VEC_LANES */
    uint32_t pointee_type;         /* POINTER: pointee type id, NO_INDEX for opaque */
    uint32_t is_packed;            /* STRUCT: packed flag 0/1 */
    uint32_t is_named;             /* STRUCT: STRUCT_NAMED vs STRUCT_ANON */
    uint32_t field_count;          /* STRUCT: field count (0..56) */
    uint32_t field_types[NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS];
    uint64_t array_len;            /* ARRAY: element count */
} nvmtl_air_sem_type_t;

#define NVMTL_AIR_SEM_CONST_INTEGER  1u
#define NVMTL_AIR_SEM_CONST_NULL     2u
#define NVMTL_AIR_SEM_CONST_FLOAT    3u
#define NVMTL_AIR_SEM_CONST_VECTOR   4u
#define NVMTL_AIR_SEM_CONST_UNDEF    5u /* Item 327: struct undef operand for insertvalue */

typedef struct {
    uint32_t kind;
    uint32_t type_id;
    uint32_t bit_width;
    uint32_t value_id;
    uint64_t bits;
    int64_t  signed_value;
    uint32_t elem_type;            /* VECTOR: scalar element type id */
    uint32_t elem_count;           /* VECTOR: lane count */
    uint64_t elem_bits[NVMTL_AIR_SEM_MAX_VEC_LANES];
} nvmtl_air_sem_const_t;

#define NVMTL_AIR_SEM_VALUE_NONE        0u
#define NVMTL_AIR_SEM_VALUE_FUNCTION    1u
#define NVMTL_AIR_SEM_VALUE_CONSTANT    2u
#define NVMTL_AIR_SEM_VALUE_ARGUMENT    3u
#define NVMTL_AIR_SEM_VALUE_INSTRUCTION 4u /* Item 319 instruction result */

typedef struct {
    uint32_t kind;
    uint32_t type_id;
    uint32_t index;       /* function index, constant index, argument index, or instruction index */
} nvmtl_air_sem_value_t;

#define NVMTL_AIR_SEM_LINK_EXTERNAL  0u
#define NVMTL_AIR_SEM_LINK_INTERNAL  3u

/* ---- Item 319: opt-in single-block compute buffer memory subset ----
 *
 * Flags stored on instructions are canonical semantic flags decoded from the
 * bitcode record flag bits; the raw wire bit positions are not exposed:
 *   - GEP: INBOUNDS and/or NUW (raw wire 0 or 3/4/7; wire 3 is inbounds);
 *   - ADD: NUW and/or NSW;
 *   - LOAD/STORE: VOLATILE.
 * Only these supported semantic combinations are representable. Operand order:
 * GEP [base, index] (or [base, index, field-index-constant] for the
 * Item 327 struct GEP, where opcode carries the field index 0/1);
 * CAST [source]; LOAD [pointer]; ADD [lhs, rhs]; STORE [value, pointer];
 * INSERTVALUE [aggregate, inserted-value] (opcode = field index 0/1). */
#define NVMTL_AIR_SEM_INST_UNKNOWN 0u
#define NVMTL_AIR_SEM_INST_GEP     1u
#define NVMTL_AIR_SEM_INST_CAST    2u
#define NVMTL_AIR_SEM_INST_LOAD    3u
#define NVMTL_AIR_SEM_INST_ADD     4u
#define NVMTL_AIR_SEM_INST_STORE   5u
#define NVMTL_AIR_SEM_INST_INSERTVALUE 6u /* Item 327: insertvalue into 2-field float4 struct */

#define NVMTL_AIR_SEM_INST_FLAG_INBOUNDS 0x1u
#define NVMTL_AIR_SEM_INST_FLAG_NUW      0x2u
#define NVMTL_AIR_SEM_INST_FLAG_NSW      0x4u
#define NVMTL_AIR_SEM_INST_FLAG_VOLATILE 0x8u

#define NVMTL_AIR_SEM_CAST_ZEXT 1u
#define NVMTL_AIR_SEM_CAST_SEXT 2u

typedef struct {
    uint32_t kind;                       /* NVMTL_AIR_SEM_INST_* */
    uint32_t type_id;                    /* GEP: result pointer; LOAD/ADD: result i32;
                                            CAST: destination type; STORE: stored value type */
    uint32_t value_id;                   /* absolute function-local result value id, or NO_INDEX (STORE) */
    uint32_t operand_count;
    nvmtl_air_sem_value_t operands[NVMTL_AIR_SEM_MAX_INST_OPERANDS];
    uint32_t flags;                      /* NVMTL_AIR_SEM_INST_FLAG_* */
    uint32_t align;                      /* bytes, 0 when no explicit alignment was encoded */
    uint32_t addrspace;                  /* pointer address space for GEP/LOAD/STORE; 0 otherwise */
    uint32_t elem_type_id;               /* GEP pointee element type id; NO_INDEX otherwise */
    uint32_t opcode;                     /* CAST: NVMTL_AIR_SEM_CAST_*; 0 otherwise */
} nvmtl_air_sem_inst_t;

#define NVMTL_AIR_SEM_ARG_KIND_NONE           0u
#define NVMTL_AIR_SEM_ARG_KIND_BUFFER         1u
#define NVMTL_AIR_SEM_ARG_KIND_THREAD_POS_GRID 2u

#define NVMTL_AIR_SEM_ACCESS_NONE       0u
#define NVMTL_AIR_SEM_ACCESS_READ       1u
#define NVMTL_AIR_SEM_ACCESS_WRITE      2u
#define NVMTL_AIR_SEM_ACCESS_READ_WRITE 3u

typedef struct {
    uint32_t kind;                       /* NVMTL_AIR_SEM_ARG_KIND_* */
    uint32_t param_index;
    uint32_t type_id;
    uint32_t access;                     /* buffer access from AIR metadata */
    uint32_t address_space;              /* buffer: 1; thread_position: 0 */
    uint32_t location_index;             /* buffer binding, contiguous from 0 */
    uint32_t location_count;             /* always 1 in this subset */
    uint32_t type_size;                  /* uint: 4 */
    uint32_t type_align;                 /* uint: 4 */
    char     type_name[16];              /* "uint" */
    char     arg_name[NVMTL_AIR_SEM_MAX_NAME];
    uint32_t metadata_node;              /* metadata[] index of the descriptor node */
} nvmtl_air_sem_arg_t;

typedef struct {
    char     name[NVMTL_AIR_SEM_MAX_NAME];
    uint32_t value_id;
    uint32_t type_id;
    uint32_t linkage;
    uint32_t ret_type;
    uint32_t param_count;
    uint32_t param_types[NVMTL_AIR_SEM_MAX_PARAMS];
    uint32_t block_count;
    int      has_return;
    int      return_void;
    uint32_t return_type_id;
    uint32_t return_value_id;      /* value id of returned constant/argument */
    uint32_t return_const_index;   /* constants[] index or NVMTL_AIR_SEM_NO_INDEX */
    uint64_t return_bits;
    int64_t  return_signed;
    /* Item 319 (only populated when NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS is set). */
    uint32_t inst_count;
    nvmtl_air_sem_inst_t insts[NVMTL_AIR_SEM_MAX_INSTRS];
    uint32_t arg_info_count;
    nvmtl_air_sem_arg_t arg_info[NVMTL_AIR_SEM_MAX_PARAMS];
} nvmtl_air_sem_function_t;

#define NVMTL_AIR_SEM_MD_STRING      1u
#define NVMTL_AIR_SEM_MD_VALUE       2u
#define NVMTL_AIR_SEM_MD_NODE        3u

typedef struct {
    uint32_t kind;
    char     string[NVMTL_AIR_SEM_MAX_STRING];
    uint32_t value_type_id;
    uint32_t value_id;
    uint32_t operand_count;
    int32_t  operands[NVMTL_AIR_SEM_MAX_MD_OPERANDS]; /* -1 null, else metadata index */
} nvmtl_air_sem_md_t;

#define NVMTL_AIR_SEM_STAGE_NONE     0u
#define NVMTL_AIR_SEM_STAGE_KERNEL   1u
#define NVMTL_AIR_SEM_STAGE_VERTEX   2u
#define NVMTL_AIR_SEM_STAGE_FRAGMENT 3u

typedef struct {
    uint32_t version;
    int      has_version;
    char     triple[NVMTL_AIR_SEM_MAX_TRIPLE];
    int      has_triple;
    char     datalayout[NVMTL_AIR_SEM_MAX_DATALAYOUT];
    int      has_datalayout;
    uint32_t type_count;
    nvmtl_air_sem_type_t types[NVMTL_AIR_SEM_MAX_TYPES];
    uint32_t value_count;          /* module-level value ids (0..value_count-1) */
    nvmtl_air_sem_value_t values[NVMTL_AIR_SEM_MAX_VALUES];
    uint32_t const_count;
    nvmtl_air_sem_const_t constants[NVMTL_AIR_SEM_MAX_CONSTANTS];
    uint32_t func_count;
    nvmtl_air_sem_function_t functions[NVMTL_AIR_SEM_MAX_FUNCTIONS];
    uint32_t md_count;
    nvmtl_air_sem_md_t metadata[NVMTL_AIR_SEM_MAX_METADATA];
    uint32_t air_stage;
    char     air_entry_name[16];
    uint32_t air_entry_node;
    uint32_t air_entry_function;
    uint32_t air_outputs_node;
    uint32_t air_inputs_node;
} nvmtl_air_sem_module_t;

/*
 * Decode the minimal checked semantic subset from container bytes. Returns
 * NVMTL_AIR_DECODE_OK only for the documented subset; every unsupported
 * semantic construct fails closed with structured diagnostics. `info` is
 * required; `err` is optional. `mod` is zeroed and filled only on success.
 */
int nvmtl_air_decode_semantic(const uint8_t *air, size_t air_size,
                              nvmtl_air_decode_info_t *info,
                              nvmtl_air_sem_module_t *mod,
                              nvmtl_air_decode_error_t *err);

/* ---- Item 316: explicit opt-in extended semantic subset (f32/vector constants) ----
 *
 * nvmtl_air_decode_semantic_ex() keeps the original 2C contract for flags == 0
 * (byte-for-byte the same accepted subset and status codes as
 * nvmtl_air_decode_semantic()). With NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR it
 * additionally accepts:
 *   - TYPE_CODE_FLOAT (f32 only) and TYPE_CODE_VECTOR with 1..4 lanes of f32 or
 *     integer (integer widths restricted to the frontend set 1/8/16/32/64 so no
 *     type is silently dropped by LLVM IR text consumers);
 *   - CONSTANTS_BLOCK CST_CODE_FLOAT (exact 32-bit IEEE-754 pattern),
 *     CST_CODE_AGGREGATE (vector literal built from earlier scalar constants via
 *     absolute value-list IDs), CST_CODE_DATA (record 22: vector constant with
 *     raw per-element operands) and CST_CODE_NULL for a vector zeroinitializer;
 *   - function return of a float/vector constant or argument, and the same AIR
 *     entry metadata graph, so a graphics stage can return a constant float4.
 * Everything else still fails closed with NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC
 * or the corresponding structured error. The extended path also refuses
 * function names outside the bare LLVM identifier subset [A-Za-z_.$][A-Za-z0-9_.$]*
 * because the canonical text emitter does not quote names.
 *
 * Unknown flags fail with NVMTL_AIR_DECODE_ERR_ARG. No cache, gateway, runtime
 * gate or production file is touched; this API has no runtime caller.
 *
 * ---- Item 319: opt-in compute buffer memory subset ----
 *
 * NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS is independent of FLOAT_VECTOR and may be
 * combined with it. With BUFFER_OPS the checked subset additionally accepts:
 *   - types: i32/i64 integers only, opaque pointer addrspace(1) only, the
 *     existing VOID/FUNCTION types; the module must be an !air.kernel with a
 *     single basic block and at most 8 parameters, where each parameter is
 *     either a ptr addrspace(1) buffer or an i32 thread_position_in_grid;
 *   - checked metadata descriptors: a buffer descriptor with the exact canonical
 *     16-operand shape (index, air.buffer, air.location_index loc/count=1,
 *     air.read|air.write|air.read_write, air.address_space 1, uint 4/4 size and
 *     alignment, air.arg_type_name/uint, air.arg_name/bare name; contiguous
 *     locations from 0), and an i32 thread_position_in_grid descriptor
 *     (index, air.thread_position_in_grid, air.arg_type_name/uint,
 *     air.arg_name/bare name); empty compute outputs; every metadata record
 *     must be reachable from the !air.kernel entry;
 *   - function instructions (modern version-2 bitcode records, relative value
 *     IDs): CAST (zext/sext i32->i64), GEP (one i64 index, i32 element, flags
 *     none/inbounds/nuw/inbounds+nuw), LOAD i32 (align/volatile), ADD i32
 *     (nuw/nsw), STORE i32 (align/volatile) and the existing void RET. Memory
 *     access must agree with the buffer descriptor access: loads require
 *     read or read_write, stores require write or read_write. Values must have
 *     matching types; pointer operands are either pointer parameters or prior
 *     GEPs in addrspace(1). Every other instruction, flag, type, metadata key,
 *     non-void instruction return and malformed/relative-ID reference fails
 *     closed with the structured error codes.
 *   - the canonical text emitter prints that subset only; it adds no new
 *     dialect. Widths for integer types under BUFFER_OPS are narrowed to 32/64
 *     and pointer address spaces to 1 because that is all the real front end
 *     was verified with. No cache/gateway/runtime caller is added.
 *
 * ---- Item 326: opt-in vertex-buffer graphics subset ----
 *
 * NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO is independent of BUFFER_OPS and may be
 * combined with FLOAT_VECTOR. It is intended for !air.vertex modules that read
 * one float4 clip-space vertex from a direct-ABI ptr addrspace(1) buffer using
 * the hardware vertex_id. With VERTEX_VBO the checked subset additionally
 * accepts, in a single-block function returning <4 x float>:
 *   - function instructions CAST (zext/sext i32->i64), GEP with one i64 index
 *     and a <4 x float> pointee element type in addrspace(1), LOAD
 *     <4 x float> from addrspace(1) (non-volatile, explicit alignment), and a
 *     non-void RET returning the loaded instruction value;
 *   - the existing FLOAT_VECTOR types/constants plus i64 (for the GEP index)
 *     and pointer addrspace(1);
 *   - no other instruction kinds, flags, stores or memory writes. The AIR
 *     argument metadata graph (buffer/vertex_id descriptors) is validated by
 *     the gateway guard, which is the only production consumer of this flag.
 */
#define NVMTL_AIR_SEMANTIC_FLAG_NONE         0u
#define NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR 1u
/* Bit 1 (2u) stays reserved/unknown: the pinned Item 316 regression asserts it is rejected. */
#define NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS   4u
#define NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO   8u
#define NVMTL_AIR_SEMANTIC_FLAGS_KNOWN       (NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR | \
                                              NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS | \
                                              NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO)

int nvmtl_air_decode_semantic_ex(const uint8_t *air, size_t air_size,
                                 uint32_t flags,
                                 nvmtl_air_decode_info_t *info,
                                 nvmtl_air_sem_module_t *mod,
                                 nvmtl_air_decode_error_t *err);

/*
 * Emit the canonical LLVM-IR-text subset for a module produced by
 * nvmtl_air_decode_semantic() or nvmtl_air_decode_semantic_ex(). This is not a
 * general LLVM AsmWriter: only the documented subset is printed, with
 * metadata-node ids assigned in bitcode order. Returns
 * NVMTL_AIR_DECODE_ERR_OVERSIZE when out_cap is too small.
 */
int nvmtl_air_decode_to_text(const nvmtl_air_sem_module_t *mod,
                             char *out, size_t out_cap, size_t *out_len,
                             nvmtl_air_decode_error_t *err);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_AIR_DECODE_H */
