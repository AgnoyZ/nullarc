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
#include <stdlib.h>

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
/* Measured real AIR MODULE_CODE_DATALAYOUT (block 8 record 3) records are
 * 215 printable ASCII bytes long. Only that record uses the bounded byte
 * reader: at most 256 bytes per record and 256 bytes in total per decode
 * call; the generic 64-operand cap is unchanged for every other record. */
#define NVMTL_AIR_DECODE_MAX_DATALAYOUT_BYTES   256u
#define NVMTL_AIR_DECODE_MAX_DATALAYOUT_TOTAL   256u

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
 *   - module version record [2] and one or more defined functions; declarations
 *     and definitions may interleave in any record order, each consumes a
 *     shared module value id in record order, and function bodies bind to
 *     definitions in definition order;
 *   - TYPE_BLOCK: NUM_ENTRY (must equal the actual non-STRUCT_NAME type count),
 *     VOID, INTEGER (width 1..64), OPAQUE_POINTER [addrspace], legacy POINTER
 *     [pointee, addrspace], FUNCTION [vararg=0, retty, paramty...], and the
 *     structural ARRAY / STRUCT_ANON / STRUCT_NAME / STRUCT_NAMED records used
 *     by real AIR type tables. Type references are backward-only except a
 *     legacy POINTER pointee, which may legally forward-reference a type that
 *     appears later in the same table (value recursion through structs, arrays,
 *     vectors or functions is rejected). OPAQUE (named by a preceding
 *     STRUCT_NAME when present; incomplete and valid only behind a pointer),
 *     HALF (strict f16, 16-bit float representation; legal in aggregate/vector/
 *     function type declarations, operations remain unsupported) and METADATA
 *     (legal only as an intrinsic function-type parameter declaration) and
 *     LABEL (zero-operand non-value declaration; only legal as a standalone
 *     declaration, never as a value, function parameter/return, aggregate
 *     field/element, pointer pointee, stored constant or arithmetic operand)
 *     are parsed strictly. Flag-gated FLOAT/VECTOR records remain fail-closed
 *     deferred semantic rejections; forward pointer pointees are validated
 *     after the type table resolves;
 *   - CONSTANTS_BLOCK: function-level blocks keep the original bounded
 *     SETTYPE + INTEGER (sign-rotated), NULL, FLOAT/VECTOR (FLOAT_VECTOR flag)
 *     subset with the 16-constant per-function budget (Item 381: counted per
 *     function and reset at each function entry, independent of the module
 *     constant count; module 256 and shared 624 value bounds unchanged);
 *     Item 387 accepts scalar f32 CST_CODE_NULL (record 2) under FLOAT_VECTOR
 *     as the exact executable +0.0 constant (kind NULL, type FLOAT,
 *     bit_width 32, bits 0x00000000, canonical text "float 0x00000000"),
 *     including as an exact-type lane of a float vector AGGREGATE; f16
 *     HALF/non-f32/null-without-FLOAT_VECTOR stay rejected, -0.0
 *     CST_CODE_FLOAT 0x80000000 is preserved distinct, and UNDEF/POISON
 *     remain separate non-executable kinds;
 *     Item 379 ports the Item 375 function-local strict
 *     non-executable UNDEF (record 3) and POISON (record 26) constants with
 *     zero operands/no payload under the same SETTYPE exact-type,
 *     function-local value-numbering lifecycle, block-boundary and budget
 *     gates, and vector AGGREGATE records (record 7) may reference prior
 *     exact-type UNDEF/POISON lanes while marking the aggregate
 *     executable = 0 (never zeroinitializer or executable). Unknown codes,
 *     CE_CAST, malformed operands/payloads, wrong types, cross-scope or
 *     forward/out-of-range references and over-budget constants still fail
 *     closed; module-level CONSTANTS_BLOCK
 *     (block 11 outside a FUNCTION_BLOCK) is delegated (Item 357) to the
 *     independent Item 347 decoder-private constants module: SETTYPE, NULL (zero),
 *     INTEGER, FLOAT, AGGREGATE, DATA, and strict non-executable UNDEF/POISON/
 *     CE_CAST values are decoded against the shared type table and module
 *     value numbering (value_base = module value count at block entry).
 *     Every accepted module constant consumes the next shared module value id;
 *     failed records never commit a value. Execution flags preserve UNDEF/
 *     POISON/CAST and aggregates depending on them as executable = 0 (never
 *     zeroinitializer or executable constants), supported type/width/array and
 *     initializer exact-type checks remain enforced, and the Item 347 measured
 *     budgets (400 records, 32 SETTYPE, 48 elements; shared module value budget
 *     256 caps constant slots) fail closed with SEMANTIC_LIMIT. Literal and
 *     forward/self/out-of-range aggregate references, type mismatches, bad
 *     SETTYPE, oversized scalar operands, duplicate/missing targets and blob
 *     payloads fail closed; unsupported constant-expression codes report
 *     UNSUPPORTED_SEMANTIC and unknown record codes UNSUPPORTED_RECORD;
 *   - FUNCTION_BLOCK: DECLAREBLOCKS [N] with N in 1..NVMTL_AIR_SEM_MAX_BLOCKS
 *     (8; measured max 7 in the fixed-187 Item 382 supported CFG subset), and
 *     one RET with either no operand (void return) or one relative value
 *     operand referencing a decoded constant, parameter or supported
 *     instruction. N = 1 keeps the original single-block contract unchanged.
 *     Item 382 adds a minimal acyclic basic-block CFG subset for N > 1:
 *     exactly N terminator records in declared block order, blocks 0..N-2
 *     ending in one unconditional BR record ([target]) or conditional BR
 *     record ([true_target, false_target, cond_rel], i1 condition), and the
 *     final block N-1 ending in the function's single RET; target block
 *     indices are 0-based and in that function's 0..N-1 range. Every block
 *     must be reachable from entry block 0 and the CFG must be acyclic.
 *     Branch terminator pseudo-instructions NVMTL_AIR_SEM_INST_BR/CBR are
 *     stored in function->insts[] (no value id, no value numbering consumed,
 *     sharing the unchanged 16-entry instruction budget) and delimit blocks;
 *     they are not single-block execution. Value references (instruction
 *     operands, conditional-branch condition, RET value) must be defined in a
 *     block dominating the use block (constants/parameters dominate all).
 *     PHI (record 16), SWITCH (record 12), cyclic/loop CFGs, unreachable
 *     blocks, early/multiple RET, out-of-range targets, missing/duplicate
 *     terminators, declared/actual block-count mismatches and dominance or
 *     cross-function reference violations fail closed with the structured
 *     errors below; no block or terminator is skipped. Each FUNCTION_BLOCK is
 *     bound in order to the next definition lacking a body (declarations do
 *     not consume a body); its parameters and return type come from that
 *     definition's signature. Duplicate, missing or mismatched bodies fail
 *     closed;
 *     Item 395 adds the bounded module GLOBALVAR addrspace(2) read-only LOAD
 *     subset, enabled only under NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR: a LOAD
 *     whose pointer operand is a direct module GLOBALVAR value (value kind 5)
 *     in address space 2 is accepted only when (a) its declared storage type
 *     is an integer (1..64 bits), f32 or a 1..4-lane integer/f32 vector,
 *     matches the load type exactly and has an existing pointer-to-storage
 *     type in addrspace(2); (b) the declaration carries an initializer that
 *     resolves to a module constant of the exact declared type (structural
 *     evidence; constant executability remains finalize's separate check and
 *     is not claimed here); and (c) no other GLOBALVAR declaration has the
 *     same or an overlapping name span (enforced at LOAD) or identical name
 *     bytes at distinct offsets (closed by the post-finalize alias check for
 *     globals referenced by an admitted LOAD once STRTAB is present);
 *     ambiguous alias declarations fail closed. Address space 2 is read-only: STORE is never accepted for
 *     any GLOBALVAR there, whether constant or is_constant == 0, because no
 *     object in this space has a proven writable permission; aliases cannot
 *     bypass the check. Only direct GLOBALVAR provenance is admitted (no
 *     argument/instruction/constant pointer aliasing) and FLOAT_VECTOR alone
 *     never enables buffer-pointer LOAD/STORE paths. HALF/f16 operations stay
 *     unsupported; volatile/align codes, operand counts, relative references,
 *     dominance and CFG validation stay strictly enforced. Canonical text
 *     prints an admitted global operand as `@g<value_id>` with its
 *     `ptr addrspace(2)` type; global declarations themselves are not emitted.
 *     No gateway/backend/runtime or budget/ABI layout is changed;
 *     Item 402 (ported from Item 398) adds a bounded EXTRACTELT
 *     (FUNCTION_BLOCK record 6) subset, also enabled only under
 *     NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR. The
 *     record code 6 mapping was verified empirically against clang 21
 *     extractelement bitcode and the measured 30 fixed-corpus samples; the
 *     record carries two relative value operands [aggregate, index]. It is
 *     accepted only when the aggregate resolves to a vector-typed value in
 *     the current function (a vector argument or a prior vector instruction
 *     such as an Item 395 addrspace(2) LOAD; constant vector sources are not
 *     admitted), with 1..4 lanes of integer (1..64-bit) or f32 elements; and
 *     the index resolves to an executable static integer constant of exactly
 *     32 or 64 bits whose value lies in the static lane range 0..lanes-1.
 *     Dynamic index values, UNDEF/POISON/CAST/non-executable constants,
 *     negative or out-of-range indices, wrong types/widths and forward or
 *     cross-function references fail closed. The result type is the vector
 *     element type and consumes exactly one function-local value id; existing
 *     acyclic-CFG dominance validation and per-function value scoping enforce
 *     cross-block dominance and function isolation. A non-executable global
 *     initializer remains finalize's separate check (Item 395). Canonical
 *     text prints `extractelement <vector-type> %agg, <index-type> <index>`;
 *     Item 403 adds the bounded FLOAT_VECTOR narrowing/widening CAST and
 *     bitwise BINOP subset: CAST record 3 accepts TRUNC (opcode 0) for two
 *     integer types (1..64 bits) with dest width strictly less than source
 *     width, preserving exact widths and low-bit truncation semantics, while the
 *     existing zext/sext i32->i64 contract is unchanged under its prior stage
 *     flags and zext/sext under FLOAT_VECTOR-only stays gate-rejected; BINOP
 *     record 2 accepts LSHR (wire opcode 8) and AND (wire opcode 10) only
 *     under FLOAT_VECTOR with no style flags, equal integer operand widths
 *     (1..64 bits), operand order [lhs, rhs] and result type equal to the
 *     operand type. LSHR additionally requires the shift amount to be a
 *     proven executable static integer constant of the same exact type in
 *     0..width-1; dynamic/out-of-range shifts (poison semantics), lshr exact,
 *     unknown flags, unknown opcodes and all other binops fail closed. The
 *     canonical text prints `trunc <src> to <dst>`, `lshr <ty> <lhs>, <rhs>`
 *     and `and <ty> <lhs>, <rhs>`;
 *   - METADATA_BLOCK: METADATA_STRING_OLD, METADATA_VALUE, METADATA_NODE,
 *     METADATA_NAME/METADATA_NAMED_NODE for one AIR entry named metadata
 *     (!air.kernel, !air.vertex or !air.fragment) naming the function; Item
 *     380: the entry input descriptor's parameter index 0 is also accepted
 *     when encoded as CST_CODE_NULL (block 11 record 2) of an integer type,
 *     the same executable integer zero as CST_CODE_INTEGER (record 4);
 *   - top-level STRTAB_BLOCK [STRTAB_BLOB] for the version-2 function name;
 *   - optional top-level IDENTIFICATION_BLOCK (id 13): at most one, before the
 *     module, with one STRING record (bounded ASCII producer chars) and one
 *     EPOCH [0] record; parsed and validated but not emitted into IR text;
 *   - optional top-level SYMTAB_BLOCK (id 25): one bounded SYMTAB_BLOB record,
 *     structurally validated only (its symbol layout is not interpreted);
 *   - optional MODULE-level SYNC_SCOPE_NAMES_BLOCK (id 26): unique, non-empty,
 *     ordered SYNC_SCOPE_NAME ASCII strings (empty system-scope name allowed);
 *   - optional MODULE-level METADATA_KIND_BLOCK (id 22, Item 360): at most one,
 *     ordered after the module-level CONSTANTS/TYPE/attribute blocks and before
 *     METADATA/FUNCTION blocks; contains a non-empty, bounded table of
 *     METADATA_KIND records (code 6, inline/array-expanded non-blob operands)
 *     shaped as [kind id, printable-ASCII name bytes...]. Kind ids must form
 *     the canonical dense ascending 0..N-1 table with unique non-empty names
 *     (<= 63 bytes each, at most 64 kinds); duplicate ids/names, gaps,
 *     reordering, out-of-range ids, blobs and unknown record codes fail
 *     closed. The table is parsed, validated and stored in the module; it
 *     references no IR values/types and is never emitted into canonical text;
 *   - METADATA_STRINGS (METADATA_BLOCK record 35, Item 363): strict shared
 *     MDString batch with a bounded blob: operands [count, data_offset], a
 *     VBR6-bitstream length header padded to a 4-byte aligned data offset,
 *     and concatenated printable-ASCII strings (empty string allowed). IDs are
 *     appended to the shared metadata table in bit-stream order before any
 *     node/value/name record of that block; duplicate/forward/cross-kind
 *     references are validated at finalize. Unknown records stay fail-closed;
 *   - METADATA_INDEX_OFFSET (block 15 record 38) and METADATA_INDEX (record
 *     39, Item 365): optional bounded module-level metadata record index
 *     measured as record 38 [span_bits, 0] followed by the consecutive
 *     metadata entry records (codes 2/3/5) and record 39 as an ARRAY of
 *     relative bit-offset deltas (first element 0, each next delta from the
 *     previous entry record's start). The pair must appear once in order
 *     after METADATA_STRINGS and before any name binding; every accumulated
 *     delta must land on the exact start bit of the next entry record, the
 *     span must equal first entry to record 39, the counts must match, and
 *     the pair adds no metadata/value/type entries. Non-indexed metadata
 *     blocks keep the existing behavior; non-measured record shapes stay
 *     fail-closed;
 *   - MODULE_CODE_TRIPLE string and bounded MODULE_CODE_DATALAYOUT bytes
 *     (printable ASCII only, per-record/total budgets, structural layout
 *     syntax validated without inferring any target ABI and emitted verbatim);
 *   - optional strict module declarations: MODULE_CODE_SECTIONNAME (block 8
 *     record 5, non-empty printable ASCII inline operands, one ordered 1-based
 *     section-table entry per record, unique names, bounded count and total
 *     bytes) and one MODULE_CODE_SOURCE_FILENAME (block 8 record 16, non-empty
 *     printable ASCII inline-or-array operands; emitted as source_filename).
 *     Section ids are 1-based (0 = no section) and are validated in the
 *     supported MODULE_CODE_FUNCTION section field before emission as the
 *     function section attribute; source filenames have no reference syntax.
 *     Neither declaration consumes module value ids or function value ids;
 *   - MODULE_CODE_FUNCTION (block 8 record 8) validates the full LLVM v2
 *     function record: bounded name [offset,size], function signature
 *     (including up to NVMTL_AIR_SEM_MAX_PARAMS parameters), calling
 *     convention (C=0 or Fast=8), declaration flag (isproto: 1 = declaration,
 *     0 = definition), linkage (external/internal), paramattr-list reference,
 *     encoded alignment, 1-based section reference, visibility, unnamed_addr
 *     (none/global/local), dso_local, address space 0 and empty partition
 *     [offset,size]. Every definition is stored in definition order in
 *     module.functions[] (up to NVMTL_AIR_SEM_MAX_FUNCTION_DEFS) and its body is
 *     decoded when the corresponding FUNCTION_BLOCK is bound; declaration
 *     records are strictly validated, occupy their LLVM module value ids with
 *     NVMTL_AIR_SEM_NO_INDEX, are counted in module.declaration_count and are
 *     not emitted into the canonical text. The entry metadata value id must
 *     resolve to a definition (declarations are rejected as entry).
 *     Unsupported non-zero GC, prologue, DLL storage, comdat, prefix,
 *     personality, address space or non-empty partition fields fail closed.
 *   - optional MODULE_CODE_GLOBALVAR (block 8 record 7) declarations, only in
 *     the two measured AIR record layouts (8-field abbreviated / 18-field full)
 *     and only ahead of any function record: module value numbering, non-empty
 *     bounded STRTAB name offset/size, value-kind type id, address space 0..3
 *     packed with the constant flag, supported linkage subset (external 0 /
 *     appending 2 / internal 3), alignment code 0..31, 1-based section id,
 *     optional initializer value id (0 = none, else absolute module value id
 *     + 1), and the measured full-form trailing attribute profile. Declarations
 *     consume module value ids (kind GLOBALVAR) in record order. Forward
 *     initializer references are resolved at finalize and must resolve to a
 *     module constant with the exact declared value type; unresolved, non-
 *     constant or mismatched references fail closed. Global declarations are
 *     stored, never treated as executable function/instruction values, and
 *     never emitted into the canonical text subset;
 *   - optional MODULE_CODE_VSTOFFSET (block 8 record 13): exactly one
 *     non-blob 32-bit-word offset operand measured as the word offset from
 *     the raw bitcode stream start ("BC" magic; a wrapper prefix is excluded)
 *     to the module-level VALUE_SYMTAB_BLOCK (id 14) header. At most one,
 *     emitted as the last module record, with a forward target header inside
 *     the same module block; duplicate, missing, wrong-block, unaligned,
 *     truncated, overflowing, out-of-bounds and misordered records fail
 *     closed. When present, the targeted VALUE_SYMTAB_BLOCK must be non-empty
 *     and unique, must enter at that exact validated header word, and may
 *     contain only the measured code 3 [value id, function-block word offset]
 *     two-operand non-blob records; it consumes no module value ids and is
 *     never emitted into canonical text. Modules with no record 13 and no
 *     VALUE_SYMTAB_BLOCK remain supported; the item355 single-definition
 *     limit retained in that standalone patch is superseded here by the item354
 *     ordered multi-definition binding above (canonical single-function
 *     contract NVMTL_AIR_SEM_MAX_FUNCTIONS=1 stays unchanged); item354's
 *     records, shared value numbering, initializer exact-type resolution and
 *     ordered definition/body/metadata binding are preserved unchanged. The
 *     standalone item355 wording "single-definition limit retained" applies
 *     only to item355 without item354; combined item358 binds up to 80 ordered
 *     definitions and keeps the gateway single-function contract via
 *     NVMTL_AIR_SEM_MAX_FUNCTIONS=1;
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
 * is explicitly refused), PHI/SWITCH/loop/unreachable/multi-exit CFGs outside
 * the Item 382 acyclic branch/ret subset, legacy
 * pointer/aggregate/float types, wide/float/aggregate constants (outside the
 * Item 379 function-local UNDEF/POISON non-executable subset), metadata
 * records other than the minimal set, and unknown module/type/function records.
 * Multiple function definitions follow the ordered declaration/definition/
 * body/metadata binding above; no unknown function/body record is allowed.
 * Unsupported VALUE_SYMTAB records and record 13 shapes/targets fail closed.
 * No full LLVM IR text/dialect is claimed; the text emitter emits only this
 * canonical subset (documented in docs/item303-llvm-free-air-decode.md).
 *
 * Gate/default/cache/legacy behavior is unchanged: this API has no runtime
 * caller and does not touch cache records.
 */
#define NVMTL_AIR_SEM_MAX_TYPES          512u
/* Canonical single-function consumer contract (gateway v3). Item 354 keeps the
 * stored/bindable definition budget separate so multi-definition modules can be
 * bound in order without changing the existing single-function contract. */
#define NVMTL_AIR_SEM_MAX_FUNCTIONS      1u
/* Item 354: measured real AIR multi-definition modules (55 of the fixed 187
 * sample): 420 definitions total, at most 78 definitions/module, 94
 * declarations/module, 171 function records/module, 333 module records/module.
 * One real module (9f2e4ea1d8bc) carries 154 GVAR + 171 function records =
 * 325 module values and was rejected at its 264th module record under the old
 * 256-entry shared table. The definition-storage budget is 80: measured peak
 * 78 plus minimal headroom within the ASAN item319 hermetic stack envelope
 * (96 overflowed that stack). The measured 218 function names >=64 bytes (max
 * 279) all occur in these definitions; the existing NVMTL_AIR_SEM_MAX_NAME=64
 * budget stays enforced and over-long names are rejected, never truncated or
 * waived. */
#define NVMTL_AIR_SEM_MAX_FUNCTION_DEFS  80u
/* Item 361: declaration-storage budget derived from the fixed-187 structural
 * measurement (max 94 declarations/module = 94; 96 adds the same minimal
 * headroom of 2 used by the 78->80 definition budget). */
#define NVMTL_AIR_SEM_MAX_FUNCTION_DECLS 96u
/* Item 352: measured real AIR MODULE_CODE_FUNCTION signatures (2335 records:
 * 0..41 parameters; the 32 blocked modules use 22/23). Match the existing
 * measured function-type parameter budget so a supported function type is
 * representable in the single stored definition; generic record/datalayout/
 * attribute/section budgets are unchanged. */
#define NVMTL_AIR_SEM_MAX_PARAMS         48u
/* Item 339: measured real AIR type-table budgets (observed maxima: 286 types,
 * 41 function-type parameters, 52 struct fields, 32768 array elements,
 * 50-byte struct names). */
#define NVMTL_AIR_SEM_MAX_TYPE_PARAMS    48u
#define NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS 56u
/* Mainline compatibility alias preserved by item414 (same 56-field budget). */
#define NVMTL_AIR_SEM_MAX_STRUCT_FIELDS 56u
#define NVMTL_AIR_SEM_MAX_ARRAY_ELEMENTS 65536u
#define NVMTL_AIR_SEM_MAX_STRUCT_NAME    56u
/* Item 351: measured real AIR MODULE_CODE_GLOBALVAR (block 8 record 7)
 * budgets (observed maxima: 154 declarations/module, 8- or 18-operand record
 * shapes, 328-byte STRTAB names, address spaces 0/2/3, linkage appending/
 * internal, alignment codes 0..5, section ids 1..2, one initializer value id
 * per declaration). */
#define NVMTL_AIR_SEM_MAX_GLOBALS        192u
#define NVMTL_AIR_SEM_MAX_GLOBAL_ADDRSPACE 3u
/* Item 364: module value-table budget is the explicit sum of the four
 * independent module-level value producers bounded above/below:
 *   GLOBALS 192 (measured max 154)
 * + FUNCTION_DEFS 80 (measured max 78)
 * + FUNCTION_DECLS 96 (measured max 94)
 * + module CONSTANTS 256 (Item 357 module-constant budget; measured decoded
 *   single-definition peak 55, structural peak 200 in 9f2e4ea1d8bc)
 * = 624 entries (ids 0..623; uint32_t numbering well below UINT32_MAX-1 and
 * SIZE_MAX/sizeof(nvmtl_air_sem_value_t)). No module input can exceed the sum
 * because every producer checks its own cap before appending. The measured
 * 525-value structural module peak (325 globals+functions + 200 constants)
 * fits with 99 entries of derived headroom; the old 256 entry ceiling is
 * removed only through this explicit formula. Function-local values
 * (parameters, legacy block-11 subset constants and instruction results) are
 * appended transiently to the same table on top of the module value count,
 * are bounded by nv_sem_value_room()/MAX_VALUES, and are reset by the
 * existing function-exit value_count restore (they are not aliased into
 * module value ids). */
#define NVMTL_AIR_SEM_MAX_CONSTANTS      256u
/* Track G19: under SCALABLE_CFG the module/function unified constant table
 * scales to a bounded 2048-entry ceiling. Overflow entries beyond the legacy
 * inline 256-slot module table live in the heap-owned cfg_storage side table
 * so the public nvmtl_air_sem_module_t layout stays byte-identical. */
#define NVMTL_AIR_SEM_MAX_SCALABLE_CONSTANTS 2048u
/* Track G20-A: bounded SCALABLE_CFG-side capacities. The legacy fixed inline
 * budgets (NVMTL_AIR_SEM_MAX_NAME=64, NVMTL_AIR_SEM_MAX_PHI_ARMS=16,
 * NVMTL_AIR_SEM_DECODE_MAX_RECORD_OPERANDS=64, MD node pool 1024) stay
 * unchanged for non-scalable callers; scalable decodes use these heap-owned
 * bounded ceilings (measured QuartzCore wrapper demand in parentheses). */
#define NVMTL_AIR_SEM_MAX_SCALABLE_NAME    512u   /* max 233 bytes measured */
#define NVMTL_AIR_SEM_MAX_SCALABLE_PHI_ARMS 128u  /* max 59 arms measured */
#define NVMTL_AIR_SEM_MAX_SCALABLE_RECORD_OPERANDS 512u /* PHI max 119 */
#define NVMTL_AIR_SEM_MAX_SCALABLE_MD_NODE_POOL 65536u
#define NVMTL_AIR_SEM_MAX_SCALABLE_EXTRA_OPERANDS 16384u
#define NVMTL_AIR_SEM_MAX_SCALABLE_INST_POOL 16384u /* 6716 measured overflow */
#define NVMTL_AIR_SEM_MAX_VALUES         (NVMTL_AIR_SEM_MAX_GLOBALS + \
                                          NVMTL_AIR_SEM_MAX_FUNCTION_DEFS + \
                                          NVMTL_AIR_SEM_MAX_FUNCTION_DECLS + \
                                          NVMTL_AIR_SEM_MAX_CONSTANTS)
/* Unified constant table capacity follows the module constant budget (every
 * constant consumes one module or function value id). Item 381: the
 * function-local block-11 budget is per function and resets at each function
 * entry. Fixed-corpus measurement with the legacy shared cap lifted shows a
 * per-function local peak of 15 constants (module constants peak 200; max
 * combined in a function-bearing sample 158); the existing 16-slot bound is
 * the smallest bound that covers the measured peak and keeps the legacy
 * per-function allowance (16 when the module table is empty). Module block 11
 * keeps its independent 256-constant budget and the unified MAX_VALUES=624
 * shared value table, so total constants/values and the 1280 KiB module
 * ceiling remain the 256/624 resource bounds. */
#define NVMTL_AIR_SEM_MAX_FUNC_CONSTANTS 16u
#define NVMTL_AIR_SEM_MAX_EXT_FUNC_CONSTANTS 64u
#define NVMTL_AIR_SEM_MAX_CONST_ELEMENTS 48u
/* Resource safety threshold for the fixed decoder module/state tables. Item
 * 364 bounded the public module at 1 MiB (995,384 B). Item 363's shared
 * metadata tables (1024 metadata entries with 128-byte MDString buffers and
 * 2048 attachment pairs) are integrated unchanged, which raises the measured
 * nvmtl_air_sem_module_t layout above 1 MiB; the explicit merged ceiling is
 * 1280 KiB and compile-time assertions below pin the measured layout. Callers
 * must be rebuilt against this header (layout/ABI change is recorded as risk;
 * no compatibility with the 995,384-byte Item 364 layout is claimed). */
#define NVMTL_AIR_SEM_MAX_MODULE_BYTES   (1280u * 1024u)
#define NVMTL_AIR_SEM_MAX_METADATA       1024u
/* Item 363: bounded shared metadata budgets for METADATA_STRINGS (block 15
 * record 35) and its references. Measured over the fixed 187-entry sample
 * (375 record 35 occurrences in module and nested function metadata blocks):
 * 1..260 strings per record (max 278 strings / 4441 bytes per module),
 * 0..71 byte strings of printable ASCII 0x20..0x7e (one empty string),
 * 26..4156 byte blobs with 4-byte aligned VBR6 length headers; module totals
 * reach 831 shared metadata entries, 67/255 node operands and 1105 metadata
 * attachments (block 16 record 11, opaque AIR value ids up to 8106, kinds
 * 1..18 in the block 22 kind table). Bounds keep bounded headroom and never
 * replace the legacy 32/64-entry metadata caps for bitcode without record 35. */
#define NVMTL_AIR_SEM_MAX_MD_STRINGS       512u
#define NVMTL_AIR_SEM_MAX_MD_STRING_LEN    128u /* string bytes incl. NUL (<=127) */
#define NVMTL_AIR_SEM_MAX_MD_STRING_BYTES  8192u /* cumulative MDString bytes */
#define NVMTL_AIR_SEM_MAX_MD_STRINGS_BLOB  8192u /* per-record blob bytes */
#define NVMTL_AIR_SEM_MAX_MD_NODES         512u
#define NVMTL_AIR_SEM_MAX_MD_ATTACHMENTS   2048u
#define NVMTL_AIR_SEM_MAX_MD_ATTACH_OPERANDS 16u
#define NVMTL_AIR_SEM_MAX_MD_ATTACH_VALUE  16384u /* opaque AIR value id bound */
/* Item 365: measured module-level METADATA_INDEX_OFFSET/INDEX pair (187/187
 * fixed samples): record 38 [span_bits, 0] with 924..26464 bit spans and
 * record 39 arrays of 30..409 relative entry deltas whose prefix sums close
 * exactly on consecutive code 2/3/5 metadata entry record starts. Budgets keep
 * bounded headroom while preserving the generic 64-operand record cap for
 * every other record. */
#define NVMTL_AIR_SEM_MAX_MD_INDEX_ENTRIES   512u /* record 39 ARRAY elements */
#define NVMTL_AIR_SEM_MAX_MD_INDEX_SPAN_BITS 65536u /* record 38 span_bits */
/* Item 360: measured real AIR METADATA_KIND_BLOCK (block 22) budgets. Every
 * sampled module carries one identical block with 33 METADATA_KIND records
 * (kind ids 0..32, names 3..29 printable ASCII bytes); limits keep headroom
 * while preserving the generic 64-operand record cap. */
#define NVMTL_AIR_SEM_MAX_MD_KINDS       64u
#define NVMTL_AIR_SEM_MAX_MD_KIND_NAME   64u /* name buffer incl. NUL (<= 63 bytes) */
/* Item 367 / 372 / 374: measured module-level indexed METADATA_NODE (block 15
 * record 3) operands. In the fixed 187-sample corpus the 132 single-definition
 * samples reach record 39 and peak at 67 operands, giving the Item 367/372
 * 68-operand single-definition bound. Item 374's GLOBALVAR port lets the 55
 * multi-definition samples reach block 15 record 3 as well: 33 of them hit a
 * reader record-limit failure on measured 72/75/78/90/92/255-operand nodes, all
 * with closed metadata references and measured tail totals <= 379, so Item 374
 * adds a separate large-node bound of 255 (observed corpus maximum) while
 * keeping the 68 single-definition constant pinned. Either bound applies only
 * inside an active record 38/39 index run: legacy non-indexed metadata blocks
 * keep the 16-operand cap below, and the generic 64-operand reader cap is
 * untouched for every other record. To keep the public module within 1280 KiB
 * (a per-entry 68/255-operand array would exceed it), only the first 16
 * operands stay inline and the tail of an indexed node is stored in a shared
 * bounded 1024-entry module pool. */
#define NVMTL_AIR_SEM_MAX_MD_NODE_OPERANDS 68u
#define NVMTL_AIR_SEM_MAX_MD_NODE_OPERANDS_LARGE 255u
#define NVMTL_AIR_SEM_MAX_MD_NODE_POOL 1024u
/* Item 376 (ported from Item 370 via Item 373): measured named metadata
 * (block 15 records 4 METADATA_NAME and 10 METADATA_NAMED_NODE) over the fixed
 * 187 samples: 1..9 name/ref-list pairs per module, 10..31 name bytes
 * ("llvm.module.flags" 17, "air.visible_function_references" 31, 11 measured
 * names), 1..60 node refs per named-node record (max 60
 * air.function_constants), 3..79 total refs per module, all refs 0-based
 * metadata indices of kind NODE. Bounds: 31 bytes + NUL, 16 bindings and 128
 * total refs; names/refs are never truncated, over-budget fails closed, and
 * the generic 64-operand record reader cap is unchanged. */
#define NVMTL_AIR_SEM_MAX_MD_NAME        32u  /* buffer incl. NUL (<=31 bytes) */
#define NVMTL_AIR_SEM_MAX_MD_NAMED       16u
#define NVMTL_AIR_SEM_MAX_MD_NAMED_REFS  128u
/* Item 376 (ported from Item 373): measured operand bundle tag declarations
 * (block 21 record 1) over the fixed 187 samples: exactly 8 records in every
 * module, record code 1, unabbreviated non-blob character operands, tag
 * lengths 5/7/12/13/22 bytes, tag ids assigned 0-based in declaration order,
 * and zero actual operand bundle use records (block 12 record 55) in the fixed
 * corpus. Bounds: 8 tags and 22 bytes + NUL; declarations are structural only,
 * tag names outside the measured set and any bundle use remain fail-closed. */
#define NVMTL_AIR_SEM_MAX_OB_TAGS        8u
#define NVMTL_AIR_SEM_MAX_OB_TAG_LEN     22u
#define NVMTL_AIR_SEM_MAX_OB_TAG_NAME    23u /* 22 bytes + NUL */
#define NVMTL_AIR_SEM_MAX_MD_OPERANDS    16u
#define NVMTL_AIR_SEM_MAX_NAME           64u
#define NVMTL_AIR_SEM_MAX_NAME_RECORDS   256u
#define NVMTL_AIR_SEM_MAX_STRING         64u
#define NVMTL_AIR_SEM_MAX_TRIPLE         64u
/* Capacity including the terminating NUL: at most 256 datalayout chars
 * (measured real maximum 215), matching the reader byte budget. */
#define NVMTL_AIR_SEM_MAX_DATALAYOUT     257u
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
/* Item 2Y: measured real AIR module declarations (block 8 records 5 and 16).
 * Observed maxima: 4 section names / 68 section-name bytes per module
 * (longest 22 bytes), one 48-byte source filename per module, 1-based section
 * id references 1..4. Limits keep headroom while preserving the generic
 * 64-operand record cap and the 256-byte datalayout budget unchanged. */
#define NVMTL_AIR_SEM_MAX_SECTIONS        8u
#define NVMTL_AIR_SEM_MAX_SECTION_NAME    32u  /* bytes, excluding NUL */
#define NVMTL_AIR_SEM_MAX_SECTION_BYTES   128u /* cumulative per module */
#define NVMTL_AIR_SEM_MAX_SOURCE_FILENAME 64u  /* bytes, excluding NUL */
#define NVMTL_AIR_SEM_MAX_TEXT           131072u /* Track G20-D2: see NVMTL_AIR_GATEWAY_MAX_TEXT_BYTES */
#define NVMTL_AIR_SEM_MAX_SCALABLE_TEXT  (256u * 1024u)
#define NVMTL_AIR_SEM_MAX_INSTRS         16u
#define NVMTL_AIR_SEM_MAX_EXT_INSTRS     128u
#define NVMTL_AIR_SEM_MAX_STATIC_INSTRS  256u
#define NVMTL_AIR_SEM_MAX_SCALABLE_INSTRS 4096u
#define NVMTL_AIR_SEM_MAX_SWITCH_CASES   4096u
#define NVMTL_AIR_SEM_MAX_INST_OVERFLOW  512u
#define NVMTL_AIR_SEM_MAX_INST_OPERANDS  4u
/* Track G18: bounded multi-arm PHI under SCALABLE_CFG. Up to 16 incoming
 * (value, block) pairs; extra arms live in the cfg_storage side table so the
 * public instruction/module layout stays byte-identical. */
#define NVMTL_AIR_SEM_MAX_PHI_ARMS       16u
/* Item 382: minimal acyclic multi-block CFG subset budget. The fixed-187
 * Item 379 first-error 12:1 subset has 41 samples with declared blocks 3..7,
 * only BR/RET terminators, no PHI/SWITCH/loops and all blocks reachable; 7 is
 * the measured maximum for that supported shape and 8 keeps the same minimal
 * +1 headroom used by the other measured budgets. Branch pseudo-instructions
 * share the unchanged 16-entry MAX_INSTRS budget (N-1 branches). */
#define NVMTL_AIR_SEM_MAX_BLOCKS         8u
#define NVMTL_AIR_SEM_MAX_STATIC_BLOCKS  12u
#define NVMTL_AIR_SEM_MAX_EXT_BLOCKS     28u
#define NVMTL_AIR_SEM_MAX_SCALABLE_BLOCKS 1024u
#define NVMTL_AIR_SEM_NO_INDEX           UINT32_MAX

#define NVMTL_AIR_SEM_TYPE_VOID      0u
#define NVMTL_AIR_SEM_TYPE_INTEGER   1u
#define NVMTL_AIR_SEM_TYPE_POINTER   2u
#define NVMTL_AIR_SEM_TYPE_FUNCTION  3u
/* Item 316 extended subset (NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR only). */
#define NVMTL_AIR_SEM_TYPE_FLOAT     4u
#define NVMTL_AIR_SEM_TYPE_VECTOR    5u
#define NVMTL_AIR_SEM_TYPE_STRUCT    6u
#define NVMTL_AIR_SEM_TYPE_ARRAY     7u
#define NVMTL_AIR_SEM_TYPE_HALF      8u
#define NVMTL_AIR_SEM_TYPE_LABEL     9u
#define NVMTL_AIR_SEM_TYPE_OPAQUE    10u
#define NVMTL_AIR_SEM_TYPE_METADATA  11u
#define NVMTL_AIR_SEM_MAX_VEC_LANES  4u
/* Item 384 (ported canonical Item 327): the guarded interpolated vertex-color
 * aggregate is exactly an unpacked anonymous two-field struct of two vec4f32
 * fields. The generic measured struct limit remains NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS. */
#define NVMTL_AIR_SEM_STRUCT_INTERP_FIELDS 2u

typedef struct {
    uint32_t kind;
    uint32_t int_bits;
    uint32_t addrspace;
    uint32_t ret_type;
    uint32_t param_count;
    uint32_t param_types[NVMTL_AIR_SEM_MAX_TYPE_PARAMS];
    uint32_t float_bits;           /* FLOAT: 32 (f32 only); HALF: 16 (f16) */
    uint32_t elem_type;            /* VECTOR/ARRAY element or legacy POINTER pointee id */
    uint32_t elem_count;           /* VECTOR: lane count 1..NVMTL_AIR_SEM_MAX_VEC_LANES */
    uint32_t pointee_type;         /* POINTER: pointee type id, NO_INDEX for opaque */
    uint32_t is_packed;            /* STRUCT: packed flag 0/1 */
    uint32_t is_named;             /* STRUCT: STRUCT_NAMED vs STRUCT_ANON */
    uint32_t field_count;          /* STRUCT: field count */
    uint32_t field_types[NVMTL_AIR_SEM_MAX_STRUCT_MEMBERS];
    uint64_t array_len;            /* ARRAY: element count */
} nvmtl_air_sem_type_t;

#define NVMTL_AIR_SEM_CONST_INTEGER  1u
#define NVMTL_AIR_SEM_CONST_NULL     2u
#define NVMTL_AIR_SEM_CONST_FLOAT    3u
#define NVMTL_AIR_SEM_CONST_VECTOR   4u
/* Item 357: strict module-level CONSTANTS_BLOCK (block 11) kinds mapped from
 * the independent Item 347 decoder. UNDEF/POISON/CAST and aggregates that
 * depend on them stay executable = 0 and are never treated as zero values. */
#define NVMTL_AIR_SEM_CONST_UNDEF     5u
#define NVMTL_AIR_SEM_CONST_POISON    6u
#define NVMTL_AIR_SEM_CONST_CAST      7u
#define NVMTL_AIR_SEM_CONST_AGGREGATE 8u
#define NVMTL_AIR_SEM_CONST_DATA      9u
/* Item 362/364: restricted non-executable CE_GEP/CE_INBOUNDS_GEP (code 12/20)
 * value mapped from the Item 362 constants module; never materialized as zero,
 * integer bits or an executable constant. */
#define NVMTL_AIR_SEM_CONST_GEP       10u

typedef struct {
    uint32_t kind;
    uint32_t type_id;
    uint32_t bit_width;
    uint32_t value_id;
    uint64_t bits;
    int64_t  signed_value;
    uint32_t elem_type;            /* VECTOR/AGGREGATE/DATA: element/field type id */
    uint32_t elem_count;           /* VECTOR lane count or aggregate/data count */
    uint64_t elem_bits[NVMTL_AIR_SEM_MAX_CONST_ELEMENTS];
                                   /* VECTOR/DATA: raw element bits;
                                      AGGREGATE: absolute element value ids */
    uint32_t executable;           /* Item 357: 1 concrete materializable value;
                                      0 for UNDEF/POISON/CAST and aggregates
                                      that depend on non-executable values */
    uint32_t record_code;          /* Item 357: source block-11 record code */
    uint32_t cast_opcode;          /* CE_CAST opcode (11/12) or 0 */
    uint32_t source_type_id;       /* CE_CAST operand type id or NO_INDEX */
    uint32_t source_value_id;      /* CE_CAST operand absolute value id or NO_INDEX */
    /* Item 362/364 restricted GEP summary (kind GEP only); the full bounded
     * index arrays remain in the constants module, these fields provide the
     * validated non-executable value summary without changing the public
     * decode API. */
    uint32_t gep_source_type_id;   /* GEP source element type id or NO_INDEX */
    uint32_t gep_base_type_id;     /* GEP base pointer type id or NO_INDEX */
    uint32_t gep_base_value_id;    /* GEP base absolute value id or NO_INDEX */
    uint32_t gep_pointee_type_id;  /* final element type id or NO_INDEX */
    uint32_t gep_offset_align;     /* final element alignment */
    uint32_t gep_index_count;      /* validated index pairs */
    uint64_t gep_offset;           /* bounded byte offset */
} nvmtl_air_sem_const_t;

#define NVMTL_AIR_SEM_VALUE_NONE        0u
#define NVMTL_AIR_SEM_VALUE_FUNCTION    1u
#define NVMTL_AIR_SEM_VALUE_CONSTANT    2u
#define NVMTL_AIR_SEM_VALUE_ARGUMENT    3u
#define NVMTL_AIR_SEM_VALUE_INSTRUCTION 4u /* Item 319 instruction result */
#define NVMTL_AIR_SEM_VALUE_GLOBALVAR   5u /* Item 351 module global declaration */

typedef struct {
    uint32_t kind;
    uint32_t type_id;
    uint32_t index;       /* function index, constant index, argument index, or instruction index */
} nvmtl_air_sem_value_t;

#define NVMTL_AIR_SEM_LINK_EXTERNAL  0u
#define NVMTL_AIR_SEM_LINK_APPENDING 2u
#define NVMTL_AIR_SEM_LINK_INTERNAL  3u

/* Item 351: module-level GLOBALVAR declaration stored by its module value id. */
typedef struct {
    uint32_t value_id;                /* module value id (record order) */
    uint32_t name_offset;             /* STRTAB name offset */
    uint32_t name_size;               /* STRTAB name length (> 0) */
    uint32_t type_id;                 /* declared value type id */
    uint32_t addrspace;               /* 0..NVMTL_AIR_SEM_MAX_GLOBAL_ADDRSPACE */
    uint32_t is_constant;             /* packed flag from record field 3 */
    uint32_t linkage;                 /* 0 external / 2 appending / 3 internal */
    uint32_t alignment;               /* bytes; 0 when unspecified */
    uint32_t section_id;              /* 1-based module section id; 0 = none */
    uint32_t has_initializer;
    uint32_t initializer_value_id;    /* absolute module value id, or NO_INDEX */
    uint32_t initializer_const_index; /* resolved constants[] index, or NO_INDEX */
    uint32_t unnamed_addr;            /* 0 none / 1 unnamed_addr (full form) */
    uint16_t dso_local;               /* 0 for short form, 1 for supported full form */
    uint16_t externally_initialized;  /* 0 / 1 (full form) */
    uint32_t name_table_end;          /* full-form trailing table-end, <= strtab */
} nvmtl_air_sem_global_t;

/* ---- Item 319: opt-in single-block compute buffer memory subset ----
 *
 * Flags stored on instructions are canonical semantic flags decoded from the
 * bitcode record flag bits; the raw wire bit positions are not exposed:
 *   - GEP: INBOUNDS and/or NUW (raw wire 0 or 3/4/7; wire 3 is inbounds);
 *   - ADD: NUW and/or NSW;
 *   - LOAD/STORE: VOLATILE.
 * Only these supported semantic combinations are representable. Operand order:
 * GEP [base, index] (or [base, index, field-index-constant] for the Item 327
 * guarded two-field struct GEP, where opcode carries the field index 0/1);
 * CAST [source]; LOAD [pointer]; ADD [lhs, rhs]; STORE [value, pointer];
 * INSERTVALUE [aggregate, inserted-value] (opcode = field index 0/1). */
#define NVMTL_AIR_SEM_INST_UNKNOWN 0u
#define NVMTL_AIR_SEM_INST_GEP     1u
#define NVMTL_AIR_SEM_INST_CAST    2u
#define NVMTL_AIR_SEM_INST_LOAD    3u
#define NVMTL_AIR_SEM_INST_ADD     4u
#define NVMTL_AIR_SEM_INST_MUL       17u
#define NVMTL_AIR_SEM_INST_INSERTELT 18u
#define NVMTL_AIR_SEM_INST_STORE   5u
/* Item 382: basic-block terminator pseudo-instructions stored in the same
 * function->insts[] array (value_id = NO_INDEX; no value number consumed):
 *   BR  (unconditional): operand_count = 1; operands[0].kind =
 *       NVMTL_AIR_SEM_VALUE_NONE and operands[0].index = target block id.
 *   CBR (conditional): operand_count = 3; operands[0] = i1 condition value
 *       (type_id mirrors it); operands[1]/[2] hold true/false target block ids
 *       with .kind = NVMTL_AIR_SEM_VALUE_NONE and .index = block id.
 * Block boundaries are the BR/CBR pseudo-instructions in record order; the
 * final block ends with the single RET in the function return fields. */
#define NVMTL_AIR_SEM_INST_BR      6u
#define NVMTL_AIR_SEM_INST_CBR     7u
/* Item 384 (ported canonical Item 327): insertvalue into the guarded two-field
 * float4 struct. Item 392 merge with Item 382 keeps BR=6/CBR=7 and assigns
 * INSERTVALUE the next free instruction kind (8u). */
#define NVMTL_AIR_SEM_INST_INSERTVALUE 8u
/* Item 402 (ported from Item 398): bounded vector element extraction
 * (FUNCTION_BLOCK record 6, verified EXTRACTELT). Internal numbering keeps
 * BR=6/CBR=7, preserves the merged Item 392/399 INSERTVALUE=8 and assigns
 * EXTRACTELT=9 so the bitstream record code 6 never aliases any internal
 * instruction kind:
 *   EXTRACTELT: operand_count = 2; operands[0] is a current-function vector
 *   value (argument or prior instruction), operands[1] is an executable static
 *   32/64-bit integer constant in 0..lanes-1; type_id is the element type and
 *   the instruction consumes one result value id. */
#define NVMTL_AIR_SEM_INST_EXTRACTELT 9u
/* Item 403: bounded FLOAT_VECTOR bitwise BINOP subset. New internal numbering
 * avoids BR=6/CBR=7/INSERTVALUE=8/EXTRACTELT=9 and starts at 10.
 *   LSHR: operand_count = 2 [lhs, rhs]; exact equal integer width 1..64; rhs
 *   must be an executable static same-type integer constant in 0..width-1;
 *   flags = 0; type_id = operand integer type; consumes one value id.
 *   AND:  operand_count = 2 [lhs, rhs]; exact equal integer width 1..64;
 *   flags = 0; type_id = operand integer type; consumes one value id.
 * CAST TRUNC reuses NVMTL_AIR_SEM_INST_CAST with opcode
 * NVMTL_AIR_SEM_CAST_TRUNC (0), operand_count = 1 [source], source/dest
 * integer widths 1..64 with dest < source. */
#define NVMTL_AIR_SEM_INST_LSHR 10u
#define NVMTL_AIR_SEM_INST_AND  11u
/* Item 412: bounded FLOAT_VECTOR direct-CALL subset (FUNCTION_BLOCK record 34,
 * wire layout [paramattrs, cc_info, fnty, fnid_rel, arg_rel...]) to a
 * validated module-level function declaration with matching exact function
 * type, C calling convention, known tail flag and explicit benign
 * readnone/nounwind/willreturn function attributes. New internal kind 12 does
 * not alias BR=6/CBR=7/INSERTVALUE=8/EXTRACTELT=9/LSHR=10/AND=11.
 *   CALL: operand_count = 1 + parameter count (<= 4 fixed operands); operand0
 *   is the callee FUNCTION value (module value id, type_id = declaration
 *   function type); operands[1..] are exact-type argument values; type_id is
 *   the call return type; flags only TAIL (0x10); void calls consume no value
 *   id, non-void calls consume one function-local result value id. Unknown,
 *   indirect, out-of-range, mismatched-signature and unknown-side-effect calls
 *   fail closed. */
#define NVMTL_AIR_SEM_INST_CALL 12u
#define NVMTL_AIR_SEM_INST_CMP 13u
#define NVMTL_AIR_SEM_INST_SELECT 14u
#define NVMTL_AIR_SEM_INST_PHI 15u
#define NVMTL_AIR_SEM_INST_CALL_ARG_EXT 16u
#define NVMTL_AIR_SEM_INST_SHUFFLEVECTOR 19u
#define NVMTL_AIR_SEM_INST_FBINOP 20u
#define NVMTL_AIR_SEM_INST_SAMPLE_COLOR 21u
#define NVMTL_AIR_SEM_INST_OR 22u
#define NVMTL_AIR_SEM_INST_XOR 23u
#define NVMTL_AIR_SEM_INST_SWITCH 24u
/* Track G17: bounded air.static_init scalar integer arithmetic BINOP. SUB has
 * no prior internal kind and takes the next free id after SWITCH; ADD/MUL
 * reuse their existing kinds with exact scalar integer widths 1..64 under the
 * static initializer function only. Wrap flags are accepted and stripped;
 * constructor evaluation is deterministic modulo the declared bit width. */
#define NVMTL_AIR_SEM_INST_SUB 25u
/* Track G20-A: scalable AIR closure instructions. ALLOCA is a bounded,
 * constant-size stack allocation in addrspace(0); UNOP is unary fneg on a
 * scalar/vector f16/f32 value; SHL is scalar/vector integer shift-left. */
#define NVMTL_AIR_SEM_INST_ALLOCA 26u
#define NVMTL_AIR_SEM_INST_UNOP 27u
#define NVMTL_AIR_SEM_INST_SHL 28u
/* Generic aggregate extractvalue (struct/array/vector index path). */
#define NVMTL_AIR_SEM_INST_EXTRACTVALUE 29u

#define NVMTL_AIR_SEM_INST_FLAG_INBOUNDS 0x1u
#define NVMTL_AIR_SEM_INST_FLAG_NUW      0x2u
#define NVMTL_AIR_SEM_INST_FLAG_NSW      0x4u
#define NVMTL_AIR_SEM_INST_FLAG_VOLATILE 0x8u
#define NVMTL_AIR_SEM_INST_FLAG_TAIL     0x10u

#define NVMTL_AIR_SEM_CAST_TRUNC 0u
#define NVMTL_AIR_SEM_CAST_ZEXT 1u
#define NVMTL_AIR_SEM_CAST_SEXT 2u
/* Track G17: bounded same-bit-width numeric or same-address-space pointer
 * CAST_BITCAST (wire opcode 11), admitted only under SCALABLE_CFG. */
#define NVMTL_AIR_SEM_CAST_BITCAST 11u
/* Track G20-A: half-precision floating-point conversion casts. */
#define NVMTL_AIR_SEM_CAST_FPTRUNC 7u
#define NVMTL_AIR_SEM_CAST_FPEXT 8u

typedef struct {
    uint32_t kind;                       /* NVMTL_AIR_SEM_INST_* */
    uint32_t type_id;                    /* GEP: result pointer; LOAD/ADD: result i32;
                                            CAST: destination type; STORE: stored value type;
                                            CBR: i1 condition type; BR: NO_INDEX */
    uint32_t value_id;                   /* absolute function-local result value id, or NO_INDEX (STORE/BR/CBR) */
    uint32_t operand_count;
    nvmtl_air_sem_value_t operands[NVMTL_AIR_SEM_MAX_INST_OPERANDS];
    uint32_t flags;                      /* NVMTL_AIR_SEM_INST_FLAG_* or FP flags */
    uint32_t align;                      /* bytes, 0 when no explicit alignment was encoded */
    uint32_t addrspace;                  /* pointer address space for GEP/LOAD/STORE; 0 otherwise */
    uint32_t elem_type_id;               /* GEP pointee element type id; NO_INDEX otherwise */
    uint32_t opcode;                     /* CAST: NVMTL_AIR_SEM_CAST_*; 0 otherwise */
} nvmtl_air_sem_inst_t;

/* Track G19: bounded SCALABLE_CFG overflow side-table view. The decoder owns
 * the backing arrays (private layout) and publishes their addresses/counts
 * here so read-only accessors can resolve entries beyond the inline 256-slot
 * constant and MAX_VALUES value tables without changing the public module
 * struct layout. */
struct nvmtl_air_sem_cfg_storage {
    uint32_t constants_overflow_count;
    nvmtl_air_sem_const_t *constants_overflow;
    uint32_t values_overflow_count;
    nvmtl_air_sem_value_t *values_overflow;
    uint32_t dconst_overflow_count;
    void *dconst_overflow;
    /* Track G20-A: scalable side tables. All are heap-owned by the decoder
     * and released by nvmtl_air_sem_release_cfg(). */
    uint32_t md_node_operand_pool_count;
    int32_t *md_node_operand_pool;
    uint32_t extra_operand_count;
    nvmtl_air_sem_value_t *extra_operands;
    char (*function_names)[NVMTL_AIR_SEM_MAX_SCALABLE_NAME];
    const nvmtl_air_sem_inst_t *inst_overflow_pool;
    uint32_t inst_overflow_count;
};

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
    uint32_t value_base;           /* module value_count at bound body entry */
    uint32_t type_id;
    uint32_t linkage;
    uint32_t section_id;           /* 1-based module section table id, 0 = none */
    uint32_t calling_conv;         /* LLVM CallingConv: 0 = C, 8 = Fast */
    uint32_t visibility;           /* 0 default, 1 hidden, 2 protected */
    uint32_t unnamed_addr;         /* 0 none, 1 global, 2 local */
    uint32_t dso_local;            /* 0/1 */
    uint64_t alignment;            /* bytes, 0 = default */
    uint32_t partition_offset;     /* strtab offset of the empty partition */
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
    uint32_t overflow_inst_offset;
    uint32_t overflow_inst_count;
    uint32_t arg_info_count;
    nvmtl_air_sem_arg_t arg_info[NVMTL_AIR_SEM_MAX_PARAMS];
} nvmtl_air_sem_function_t;

#define NVMTL_AIR_SEM_MD_STRING      1u
#define NVMTL_AIR_SEM_MD_VALUE       2u
#define NVMTL_AIR_SEM_MD_NODE        3u

typedef struct {
    uint32_t kind;
    char     string[NVMTL_AIR_SEM_MAX_MD_STRING_LEN];
    uint32_t value_type_id;
    uint32_t value_id;
    uint32_t operand_count;
    uint32_t node_operand_offset; /* NO_INDEX or tail operand pool offset */
    int32_t  operands[NVMTL_AIR_SEM_MAX_MD_OPERANDS]; /* -1 null, else metadata index */
} nvmtl_air_sem_md_t;

/* Item 376 (ported from Item 370 via Item 373): bounded named metadata binding
 * (block 15 record 4 name followed immediately by record 10 list of 0-based
 * metadata indices of kind NODE). */
typedef struct {
    char     name[NVMTL_AIR_SEM_MAX_MD_NAME];
    uint32_t ref_offset;
    uint32_t ref_count;
} nvmtl_air_sem_md_named_t;

/* Item 363: strict METADATA_ATTACHMENT (block 16 record 11) entry. The first
 * record field is an opaque AIR function-local value id (never interpreted as
 * an IR type/value here), followed by (metadata kind id, metadata ID) pairs;
 * kind ids index the validated block 22 shared kind table and metadata IDs are
 * 1-based references resolved/closed at finalize across all metadata kinds. */
typedef struct {
    uint32_t value_id;
    uint32_t kind_id;
    uint32_t metadata_id;
    uint32_t metadata_index; /* resolved 0-based metadata[] index */
} nvmtl_air_sem_md_attachment_t;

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
    uint32_t section_count;
    char     sections[NVMTL_AIR_SEM_MAX_SECTIONS]
                     [NVMTL_AIR_SEM_MAX_SECTION_NAME + 1u];
    uint8_t  has_source_filename;
    char     source_filename[NVMTL_AIR_SEM_MAX_SOURCE_FILENAME + 1u];
    /* Optional specialization input, borrowed for the duration of text emission. */
    uint8_t  static_spec_count;
    uint32_t type_count;
    const struct nvmtl_air_static_spec *static_specs;
    nvmtl_air_sem_type_t types[NVMTL_AIR_SEM_MAX_TYPES];
    uint32_t value_count;          /* module-level value ids (0..value_count-1) */
    nvmtl_air_sem_value_t values[NVMTL_AIR_SEM_MAX_VALUES];
    uint32_t const_count;
    nvmtl_air_sem_const_t constants[NVMTL_AIR_SEM_MAX_CONSTANTS];
    uint32_t global_count;
    nvmtl_air_sem_global_t globals[NVMTL_AIR_SEM_MAX_GLOBALS];
    uint32_t func_count;
    uint8_t  fragment_sample_mode; /* guarded sampled fragment body and sampler */
    uint8_t  has_static_init;      /* validated AIR function-constant constructor */
    uint8_t  static_ctor_global;  /* index of llvm.global_ctors */
    uint8_t  static_used_global;  /* index of llvm.compiler.used, or UINT8_MAX */
    uint32_t declaration_count;    /* strictly validated function declarations */
    nvmtl_air_sem_function_t functions[NVMTL_AIR_SEM_MAX_FUNCTION_DEFS];
    uint32_t inst_overflow_count;
    nvmtl_air_sem_inst_t inst_overflow_pool[NVMTL_AIR_SEM_MAX_INST_OVERFLOW];
    struct nvmtl_air_sem_cfg_storage *cfg_storage; /* owned by a successful scalable decode */
    uint8_t scalable_cfg;
    uint32_t md_count;
    nvmtl_air_sem_md_t metadata[NVMTL_AIR_SEM_MAX_METADATA];
    /* Item 360: validated module-level METADATA_KIND table (never emitted into
     * canonical text; defines metadata kind ids for later metadata records). */
    uint32_t metadata_kind_count;
    char     metadata_kind_names[NVMTL_AIR_SEM_MAX_MD_KINDS]
                                [NVMTL_AIR_SEM_MAX_MD_KIND_NAME];
    /* Item 376 (ported from Item 373): validated module-level
     * OPERAND_BUNDLE_TAGS declarations (block 21 record 1), assigned ids
     * 0..count-1 in declaration order. Declarations only; actual bundle-use
     * semantics are not implemented. */
    uint32_t operand_bundle_tag_count;
    char     operand_bundle_tags[NVMTL_AIR_SEM_MAX_OB_TAGS]
                                 [NVMTL_AIR_SEM_MAX_OB_TAG_NAME];
    /* Item 363: bounded shared metadata table counters/attachments. */
    uint32_t md_string_count;       /* MD_STRING entries (legacy + record 35) */
    uint32_t md_string_bytes;       /* cumulative string bytes (excluding NUL) */
    uint32_t md_node_count;         /* MD_NODE entries */
    uint32_t md_name_binding_count; /* accepted METADATA_NAME/NAMED_NODE pairs */
    /* Item 376: bounded named metadata bindings and their flat node-ref list. */
    uint32_t md_named_count;
    nvmtl_air_sem_md_named_t md_named[NVMTL_AIR_SEM_MAX_MD_NAMED];
    uint32_t md_named_ref_count;
    uint32_t md_named_refs[NVMTL_AIR_SEM_MAX_MD_NAMED_REFS];
    uint32_t md_attachment_count;   /* block 16 attachment pairs */
    nvmtl_air_sem_md_attachment_t md_attachments[NVMTL_AIR_SEM_MAX_MD_ATTACHMENTS];
    /* Item 365: validated module-level record 38/39 pairs and entry deltas. */
    uint32_t md_index_pair_count;   /* accepted record 38/39 pairs */
    uint32_t md_index_entry_count;  /* metadata entry deltas covered by pairs */
    /* Item 372: shared bounded tail pool for indexed METADATA_NODE operands
     * beyond the 16 inline slots; offsets are checked without wrap. */
    uint32_t md_node_operand_pool_count;
    int32_t  md_node_operand_pool[NVMTL_AIR_SEM_MAX_MD_NODE_POOL];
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
 *     raw per-element operands) and CST_CODE_NULL for a vector zeroinitializer
 *     or, since Item 387, an exact scalar f32 +0.0 constant;
 *   - function return of a float/vector constant or argument, and the same AIR
 *     entry metadata graph, so a graphics stage can return a constant float4;
 *   - Item 395 module GLOBALVAR addrspace(2) read-only LOAD for direct global
 *     provenance with exact matching integer/f32/vector storage type, existing
 *     pointer-to-storage type, structural exact-type initializer evidence and
 *     unambiguous name span (see FUNCTION_BLOCK); STORE to addrspace(2) is
 *     refused for constants and unproven-writable objects alike (read-only);
 *   - Item 402 (ported from Item 398) EXTRACTELT (FUNCTION_BLOCK record 6) over
 *     a current-function vector argument or prior vector instruction, with an
 *     executable static 32/64-bit integer index constant in range [0, lanes-1]
 *     and element type copied to the result (see FUNCTION_BLOCK). Dynamic
 *     indices, constant vector aggregates, UNDEF/POISON and out-of-range
 *     indices stay rejected;
 *   - Item 403 FLOAT_VECTOR-only bounded CAST TRUNC (record 3 opcode 0) and
 *     BINOP LSHR/AND (record 2 opcodes 8/10) with exact integer widths and
 *     operand order, no unknown flags, constant in-range LSHR shift, and
 *     poison/overflow/undefined inputs rejected (see FUNCTION_BLOCK);
 *   - Item 412 bounded FLOAT_VECTOR direct CALL (FUNCTION_BLOCK record 34,
 *     wire layout [paramattrs, cc_info, fnty, fnid_rel, arg_rel...] verified
 *     by independent clang bitcode samples): only a direct relative reference
 *     to a validated module FUNCTION declaration (isproto=1, external linkage,
 *     C calling convention) whose exact function type matches fnty and the
 *     declared value, with exact parameter count/types and a supported return
 *     type; cc_info must be the known 0x8000 base with optional tail bit and
 *     C calling convention (0), call-site and declaration attribute lists may
 *     contain only known benign function-index attributes, and the declaration
 *     must prove readnone, nounwind and willreturn (no unknown side effects).
 *     Unknown/indirect/out-of-range callees, wrong signatures, definition
 *     callees, fastcc/musttail/unknown flags and unknown attributes fail
 *     closed. Non-void calls consume one value id; void calls consume none.
 *     Canonical text prints `[tail ]call <ret> @f<module-value-id>(<typed args>)`;
 *   - Everything else still fails closed with NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC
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
 *     single basic block (Item 382 extends this to the same acyclic branch/ret
 *     CFG subset with dominance-checked operands) and at most 8 parameters,
 *     where each parameter is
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
 * accepts, in a function returning <4 x float> (single block by default;
 * Item 382 adds the acyclic branch/ret CFG subset with dominance validation):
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
#define NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI 256u
#define NVMTL_AIR_SEMANTIC_FLAG_TEX_CALL      512u
#define NVMTL_AIR_SEMANTIC_FLAG_FRAGMENT_SAMPLE 1024u
/* Validate registered function-constant initializers for fragments. */
#define NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT 2048u
#define NVMTL_AIR_SEMANTIC_FLAG_SCALABLE_CFG 4096u
/* Validate function-local constant GEPs rooted in constant-address globals. */
#define NVMTL_AIR_SEMANTIC_FLAG_LOCAL_CONST_GEP 8192u
#define NVMTL_AIR_SEMANTIC_FLAGS_KNOWN       (NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR | \
                                              NVMTL_AIR_SEMANTIC_FLAG_BUFFER_OPS | \
                                              NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO | \
                                              NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI | \
                                              NVMTL_AIR_SEMANTIC_FLAG_TEX_CALL | \
                                              NVMTL_AIR_SEMANTIC_FLAG_FRAGMENT_SAMPLE | \
                                              NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT | \
                                              NVMTL_AIR_SEMANTIC_FLAG_SCALABLE_CFG | \
                                              NVMTL_AIR_SEMANTIC_FLAG_LOCAL_CONST_GEP)

/* Release heap storage from a successful SCALABLE_CFG decode before freeing or
 * reusing the module. Other decoder modes do not allocate retained storage. */
static inline void nvmtl_air_sem_release_cfg(nvmtl_air_sem_module_t *mod)
{
    if (mod) {
        free(mod->cfg_storage);
        mod->cfg_storage = NULL;
    }
}

/* Track G19: read-only accessors for the unified constant/value tables. They
 * transparently resolve entries beyond the inline 256-constant / 624-value
 * module tables from the heap-owned SCALABLE_CFG side table (bounded to 2048
 * constants and the scalable value budget). Returns NULL for out-of-range
 * indices or when no scalable overflow storage is present. */
/* Track G20-A: resolve function instruction idx including the heap-owned
 * SCALABLE_CFG overflow instruction pool. Returns NULL when out of range. */
static inline const nvmtl_air_sem_inst_t *nullarc_sem_function_inst(
    const nvmtl_air_sem_module_t *mod, uint32_t function_index, uint32_t idx)
{
    if (!mod || function_index >= mod->func_count) return NULL;
    const nvmtl_air_sem_function_t *fn = &mod->functions[function_index];
    if (idx >= fn->inst_count) return NULL;
    if (idx < NVMTL_AIR_SEM_MAX_INSTRS) return &fn->insts[idx];
    const uint32_t extra = idx - NVMTL_AIR_SEM_MAX_INSTRS;
    if (extra >= fn->overflow_inst_count) return NULL;
    const struct nvmtl_air_sem_cfg_storage *st = mod->cfg_storage;
    const nvmtl_air_sem_inst_t *pool = NULL;
    uint32_t pool_count = 0u;
    if (st && st->inst_overflow_pool) {
        pool = st->inst_overflow_pool;
        pool_count = st->inst_overflow_count;
    } else {
        pool = mod->inst_overflow_pool;
        pool_count = mod->inst_overflow_count;
    }
    if (!pool || fn->overflow_inst_offset > pool_count ||
        extra >= pool_count - fn->overflow_inst_offset)
        return NULL;
    return &pool[fn->overflow_inst_offset + extra];
}

static inline const nvmtl_air_sem_const_t *nullarc_sem_module_const(
    const nvmtl_air_sem_module_t *mod, uint32_t index)
{
    if (!mod || index >= mod->const_count) return NULL;
    if (index < NVMTL_AIR_SEM_MAX_CONSTANTS) return &mod->constants[index];
    const struct nvmtl_air_sem_cfg_storage *st = mod->cfg_storage;
    if (!st || !st->constants_overflow ||
        index - NVMTL_AIR_SEM_MAX_CONSTANTS >= st->constants_overflow_count)
        return NULL;
    return &st->constants_overflow[index - NVMTL_AIR_SEM_MAX_CONSTANTS];
}

static inline const nvmtl_air_sem_value_t *nullarc_sem_module_value(
    const nvmtl_air_sem_module_t *mod, uint32_t id)
{
    if (!mod || id >= mod->value_count) return NULL;
    if (id < NVMTL_AIR_SEM_MAX_VALUES) return &mod->values[id];
    const struct nvmtl_air_sem_cfg_storage *st = mod->cfg_storage;
    if (!st || !st->values_overflow ||
        id - NVMTL_AIR_SEM_MAX_VALUES >= st->values_overflow_count)
        return NULL;
    return &st->values_overflow[id - NVMTL_AIR_SEM_MAX_VALUES];
}

/* Track G20-A: scalable-access read-only accessors. They resolve the bounded
 * SCALABLE_CFG heap side tables for long internal function names and
 * instruction operands beyond the inline four-slot array, and fall back to
 * the legacy inline fields for every other decode mode. */
static inline const char *nullarc_sem_function_name(
    const nvmtl_air_sem_module_t *mod, uint32_t function_index)
{
    if (!mod || function_index >= mod->func_count) return NULL;
    const struct nvmtl_air_sem_cfg_storage *st = mod->cfg_storage;
    if (st && st->function_names && st->function_names[function_index][0] != 0)
        return st->function_names[function_index];
    return mod->functions[function_index].name;
}

static inline const nvmtl_air_sem_value_t *nullarc_sem_inst_operand(
    const nvmtl_air_sem_module_t *mod, const nvmtl_air_sem_inst_t *in,
    uint32_t index)
{
    if (!in || index >= in->operand_count) return NULL;
    if (index < NVMTL_AIR_SEM_MAX_INST_OPERANDS) return &in->operands[index];
    const struct nvmtl_air_sem_cfg_storage *st = mod ? mod->cfg_storage : NULL;
    if (!st || !st->extra_operands) return NULL;
    const uint32_t extra = index - NVMTL_AIR_SEM_MAX_INST_OPERANDS;
    const uint32_t off = in->align;
    if (off > st->extra_operand_count ||
        extra >= st->extra_operand_count - off)
        return NULL;
    return &st->extra_operands[off + extra];
}

static inline const nvmtl_air_sem_md_t *nullarc_sem_md_operand_at(
    const nvmtl_air_sem_module_t *mod, const nvmtl_air_sem_md_t *m,
    uint32_t index, int32_t *out)
{
    if (!mod || !m || !out || index >= m->operand_count) return NULL;
    if (index < NVMTL_AIR_SEM_MAX_MD_OPERANDS) {
        *out = m->operands[index];
        return m;
    }
    if (m->node_operand_offset == NVMTL_AIR_SEM_NO_INDEX) return NULL;
    const uint32_t rel = index - NVMTL_AIR_SEM_MAX_MD_OPERANDS;
    const struct nvmtl_air_sem_cfg_storage *st = mod->cfg_storage;
    if (st && st->md_node_operand_pool) {
        if (m->node_operand_offset > st->md_node_operand_pool_count ||
            rel >= st->md_node_operand_pool_count - m->node_operand_offset)
            return NULL;
        *out = st->md_node_operand_pool[m->node_operand_offset + rel];
        return m;
    }
    if (m->node_operand_offset > mod->md_node_operand_pool_count ||
        rel >= mod->md_node_operand_pool_count - m->node_operand_offset)
        return NULL;
    *out = mod->md_node_operand_pool[m->node_operand_offset + rel];
    return m;
}

int nvmtl_air_decode_semantic_ex(const uint8_t *air, size_t air_size,
                                 uint32_t flags,
                                 nvmtl_air_decode_info_t *info,
                                 nvmtl_air_sem_module_t *mod,
                                 nvmtl_air_decode_error_t *err);

/* Decode a bounded fragment sample body, including any static sampler data.
 * The caller still validates the entry identity and stage binding metadata. */
enum {
    NVMTL_AIR_FRAGMENT_SAMPLE_BOUND = 1u,
    NVMTL_AIR_FRAGMENT_SAMPLE_PIXEL = 2u,
};
static inline int nvmtl_air_fragment_sample_decode(const uint8_t *air, size_t air_size,
                                                   nvmtl_air_decode_info_t *info,
                                                   nvmtl_air_sem_module_t *mod,
                                                   nvmtl_air_decode_error_t *err)
{
    const int status = nvmtl_air_decode_semantic_ex(air, air_size,
        NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR | NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO |
        NVMTL_AIR_SEMANTIC_FLAG_FRAGMENT_SAMPLE, info, mod, err);
    return status;
}

/* The scalable variant may own heap-backed instruction and switch storage. */
static inline int nvmtl_air_fragment_static_init_decode_ex(const uint8_t *air, size_t air_size,
                                                           uint32_t flags,
                                                           nvmtl_air_decode_info_t *info,
                                                           nvmtl_air_sem_module_t *mod,
                                                           nvmtl_air_decode_error_t *err)
{
    flags |= NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR | NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO |
        NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI | NVMTL_AIR_SEMANTIC_FLAG_TEX_CALL |
        NVMTL_AIR_SEMANTIC_FLAG_STATIC_INIT;
    return nvmtl_air_decode_semantic_ex(air, air_size, flags, info, mod, err);
}

static inline int nvmtl_air_fragment_static_init_decode(const uint8_t *air, size_t air_size,
                                                        nvmtl_air_decode_info_t *info,
                                                        nvmtl_air_sem_module_t *mod,
                                                        nvmtl_air_decode_error_t *err)
{
    return nvmtl_air_fragment_static_init_decode_ex(air, air_size, 0u, info, mod, err);
}

/*
 * Emit the canonical LLVM-IR-text subset for a module produced by
 * nvmtl_air_decode_semantic() or nvmtl_air_decode_semantic_ex(). This is not a
 * general LLVM AsmWriter: only the documented subset is printed, with
 * metadata-node ids assigned in bitcode order. Returns
 * NVMTL_AIR_DECODE_ERR_OVERSIZE when out_cap is too small. A validated static
 * initializer can be evaluated during emission by passing a complete set of
 * typed constants in the module's static_specs and static_spec_count fields.
 */
int nvmtl_air_decode_to_text(const nvmtl_air_sem_module_t *mod,
                             char *out, size_t out_cap, size_t *out_len,
                             nvmtl_air_decode_error_t *err);

typedef struct nvmtl_air_static_spec {
    uint32_t index;
    uint32_t data_type;             /* nullarc_air_nir_fc_type_t */
    uint32_t byte_size;
    uint8_t value[32];              /* exact little-endian Metal payload */
} nvmtl_air_static_spec_t;
#define NVMTL_AIR_STATIC_MAX_SPECS NVMTL_AIR_SEM_MAX_GLOBALS

/* ---- Item 390: independent read-only bounded descriptor parser ----
 *
 * This optional decoder-side API parses the decoded module's entry metadata
 * descriptor graph into typed results. It is strictly read-only over the
 * caller-provided module (no allocation, I/O, cache, environment, dynamic
 * loading or module mutation), bounded to fixed result capacities below, and
 * fails closed whenever the module/descriptor evidence is missing, ambiguous,
 * duplicated, wrong-typed, out of range or over budget. It never special-cases
 * an input SHA, path or entry name, and it does not change the semantic decode
 * subset, gateway guards, strict loader or any downstream/backend behaviour.
 *
 * Recognised descriptor roles are typed rather than positional guesses:
 *   - input builtin position (air.position; optional center/centroid/sample/
 *     flat + perspective/no_perspective interpolation tokens and optional
 *     air.arg_unused marker), fragment input (air.fragment_input, optional
 *     generated(...) operand, interpolation tokens), buffer (16-operand with
 *     air.arg_type_align_size or 14-operand without it), vertex_id and
 *     thread_position_in_grid;
 *   - output render target (air.render_target, RT index 0..7, optional
 *     secondary index, optional type/name fields), vertex position
 *     (air.position) and vertex_output (optional generated(...) name);
 *   - return value (void, constant, argument index resolved from value_base,
 *     or instruction);
 *   - module DATA constants are classified by their proven role: a DATA array
 *     referenced as an llvm.module.flags value (typed name/behavior/elements);
 *     an unproven DATA role fails closed as insufficient evidence.
 * Every parsed field carries a presence-mask bit; on any failure the result is
 * zeroed (no partial publication) and a negative status is returned.
 */
#define NVMTL_AIR_DESCRIPTOR_MAX_INPUTS         16u
#define NVMTL_AIR_DESCRIPTOR_MAX_OUTPUTS        16u
#define NVMTL_AIR_DESCRIPTOR_MAX_DATA_CONSTANTS 16u
#define NVMTL_AIR_DESCRIPTOR_MAX_DATA_ELEMENTS  16u
#define NVMTL_AIR_DESCRIPTOR_MAX_NAME           64u
#define NVMTL_AIR_DESCRIPTOR_MAX_TYPE_NAME      64u
#define NVMTL_AIR_DESCRIPTOR_MAX_RT_INDEX       7u

typedef enum {
    NVMTL_AIR_DESCRIPTOR_OK                =  0,
    NVMTL_AIR_DESCRIPTOR_ERR_ARGUMENT      = -1,
    NVMTL_AIR_DESCRIPTOR_ERR_INSUFFICIENT  = -2, /* missing/ambiguous evidence */
    NVMTL_AIR_DESCRIPTOR_ERR_TYPE          = -3, /* wrong operand/index/type */
    NVMTL_AIR_DESCRIPTOR_ERR_DUPLICATE     = -4, /* duplicate field or slot */
    NVMTL_AIR_DESCRIPTOR_ERR_RANGE         = -5, /* out-of-range reference */
    NVMTL_AIR_DESCRIPTOR_ERR_LIMIT         = -6, /* bounded capacity exceeded */
    NVMTL_AIR_DESCRIPTOR_ERR_UNSUPPORTED   = -7, /* unknown descriptor shape */
    NVMTL_AIR_DESCRIPTOR_ERR_TRUNCATED     = -8, /* short/missing operand run */
    NVMTL_AIR_DESCRIPTOR_ERR_SLOT          = -9  /* slot/index evidence mismatch */
} nvmtl_air_decode_descriptor_status_t;

#define NVMTL_AIR_DESCRIPTOR_FIELD_INDEX        0x0001u
#define NVMTL_AIR_DESCRIPTOR_FIELD_SLOT         0x0002u
#define NVMTL_AIR_DESCRIPTOR_FIELD_SEMANTIC     0x0004u
#define NVMTL_AIR_DESCRIPTOR_FIELD_BUILTIN      0x0008u
#define NVMTL_AIR_DESCRIPTOR_FIELD_GENERATED    0x0010u
#define NVMTL_AIR_DESCRIPTOR_FIELD_INTERPOLATION 0x0020u
#define NVMTL_AIR_DESCRIPTOR_FIELD_PERSPECTIVE  0x0040u
#define NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_NAME    0x0080u
#define NVMTL_AIR_DESCRIPTOR_FIELD_TYPE_ID      0x0100u
#define NVMTL_AIR_DESCRIPTOR_FIELD_ARG_NAME     0x0200u
#define NVMTL_AIR_DESCRIPTOR_FIELD_UNUSED       0x0400u
#define NVMTL_AIR_DESCRIPTOR_FIELD_ACCESS       0x0800u
#define NVMTL_AIR_DESCRIPTOR_FIELD_ADDRESS_SPACE 0x1000u
#define NVMTL_AIR_DESCRIPTOR_FIELD_SIZE_ALIGN   0x2000u
#define NVMTL_AIR_DESCRIPTOR_FIELD_AUX_INDEX    0x4000u
#define NVMTL_AIR_DESCRIPTOR_FIELD_RETURN       0x8000u
#define NVMTL_AIR_DESCRIPTOR_FIELD_DATA         0x10000u

#define NVMTL_AIR_DESCRIPTOR_INPUT_UNKNOWN      0u
#define NVMTL_AIR_DESCRIPTOR_INPUT_BUILTIN_POSITION 1u
#define NVMTL_AIR_DESCRIPTOR_INPUT_FRAGMENT     2u
#define NVMTL_AIR_DESCRIPTOR_INPUT_BUFFER       3u
#define NVMTL_AIR_DESCRIPTOR_INPUT_VERTEX_ID    4u
#define NVMTL_AIR_DESCRIPTOR_INPUT_THREAD_POSITION 5u

#define NVMTL_AIR_DESCRIPTOR_OUTPUT_UNKNOWN     0u
#define NVMTL_AIR_DESCRIPTOR_OUTPUT_RENDER_TARGET 1u
#define NVMTL_AIR_DESCRIPTOR_OUTPUT_VERTEX_POSITION 2u
#define NVMTL_AIR_DESCRIPTOR_OUTPUT_VERTEX_OUTPUT 3u

#define NVMTL_AIR_DESCRIPTOR_INTERP_NONE        0u
#define NVMTL_AIR_DESCRIPTOR_INTERP_CENTER      1u
#define NVMTL_AIR_DESCRIPTOR_INTERP_CENTROID    2u
#define NVMTL_AIR_DESCRIPTOR_INTERP_SAMPLE      3u
#define NVMTL_AIR_DESCRIPTOR_INTERP_FLAT        4u

#define NVMTL_AIR_DESCRIPTOR_PERSP_NONE         0u
#define NVMTL_AIR_DESCRIPTOR_PERSP_PERSPECTIVE  1u
#define NVMTL_AIR_DESCRIPTOR_PERSP_NO_PERSPECTIVE 2u

#define NVMTL_AIR_DESCRIPTOR_RETURN_NONE        0u
#define NVMTL_AIR_DESCRIPTOR_RETURN_VOID        1u
#define NVMTL_AIR_DESCRIPTOR_RETURN_CONSTANT    2u
#define NVMTL_AIR_DESCRIPTOR_RETURN_ARGUMENT    3u
#define NVMTL_AIR_DESCRIPTOR_RETURN_INSTRUCTION 4u

#define NVMTL_AIR_DESCRIPTOR_DATA_ROLE_UNKNOWN  0u
#define NVMTL_AIR_DESCRIPTOR_DATA_ROLE_MODULE_FLAG 1u

typedef struct {
    uint32_t role;                 /* NVMTL_AIR_DESCRIPTOR_INPUT_* */
    uint32_t param_index;          /* resolved operand-0 i32 slot */
    uint32_t slot;                 /* alias of param_index for list ordering */
    uint32_t metadata_index;       /* descriptor metadata[] index */
    uint32_t operand_count;
    uint32_t is_builtin;
    char     semantic[NVMTL_AIR_DESCRIPTOR_MAX_NAME];
    char     builtin[NVMTL_AIR_DESCRIPTOR_MAX_NAME];
    uint32_t has_generated_name;
    char     generated_name[NVMTL_AIR_DESCRIPTOR_MAX_NAME];
    uint32_t interpolation;        /* NVMTL_AIR_DESCRIPTOR_INTERP_* */
    uint32_t perspective;          /* NVMTL_AIR_DESCRIPTOR_PERSP_* */
    char     type_name[NVMTL_AIR_DESCRIPTOR_MAX_TYPE_NAME];
    uint32_t param_type_id;        /* function parameter type id */
    uint32_t type_id;              /* resolved named type id or NO_INDEX */
    char     arg_name[NVMTL_AIR_DESCRIPTOR_MAX_NAME];
    uint32_t unused;               /* explicit air.arg_unused marker */
    uint32_t location_index;       /* buffer location slot */
    uint32_t location_count;       /* buffer location count */
    uint32_t access;               /* NVMTL_AIR_SEM_ACCESS_* */
    uint32_t address_space;
    uint32_t type_size;
    uint32_t type_align;
    uint32_t has_type_align;
    uint32_t field_mask;           /* NVMTL_AIR_DESCRIPTOR_FIELD_* */
} nvmtl_air_descriptor_input_t;

typedef struct {
    uint32_t role;                 /* NVMTL_AIR_DESCRIPTOR_OUTPUT_* */
    uint32_t slot;                 /* render target index or output ordinal */
    uint32_t render_target_index;
    uint32_t has_aux_index;
    uint32_t aux_index;
    uint32_t metadata_index;
    uint32_t operand_count;
    uint32_t is_builtin;
    char     semantic[NVMTL_AIR_DESCRIPTOR_MAX_NAME];
    uint32_t has_generated_name;
    char     generated_name[NVMTL_AIR_DESCRIPTOR_MAX_NAME];
    char     type_name[NVMTL_AIR_DESCRIPTOR_MAX_TYPE_NAME];
    uint32_t type_id;              /* resolved named type id or NO_INDEX */
    uint32_t has_arg_name;
    char     arg_name[NVMTL_AIR_DESCRIPTOR_MAX_NAME];
    uint32_t field_mask;           /* NVMTL_AIR_DESCRIPTOR_FIELD_* */
} nvmtl_air_descriptor_output_t;

typedef struct {
    uint32_t const_index;
    uint32_t value_id;
    uint32_t type_id;
    uint32_t elem_type;
    uint32_t elem_count;
    uint32_t bit_width;
    uint32_t element_count;
    uint64_t elements[NVMTL_AIR_DESCRIPTOR_MAX_DATA_ELEMENTS];
    uint32_t role;                 /* NVMTL_AIR_DESCRIPTOR_DATA_ROLE_* */
    char     module_flag_name[NVMTL_AIR_DESCRIPTOR_MAX_NAME];
    int64_t  module_flag_behavior;
    uint32_t metadata_index;       /* metadata[] index of the referencing value */
    uint32_t field_mask;
} nvmtl_air_descriptor_data_t;

typedef struct {
    uint32_t stage;
    char     entry_name[NVMTL_AIR_SEM_MAX_NAME];
    uint32_t entry_node;
    uint32_t entry_function;
    uint32_t input_count;
    nvmtl_air_descriptor_input_t inputs[NVMTL_AIR_DESCRIPTOR_MAX_INPUTS];
    uint32_t output_count;
    nvmtl_air_descriptor_output_t outputs[NVMTL_AIR_DESCRIPTOR_MAX_OUTPUTS];
    uint32_t return_kind;          /* NVMTL_AIR_DESCRIPTOR_RETURN_* */
    uint32_t return_value_id;
    uint32_t return_param_index;   /* NO_INDEX unless RETURN_ARGUMENT */
    uint32_t return_param_type_id;
    uint32_t return_const_index;
    uint32_t return_type_id;
    uint32_t data_count;
    nvmtl_air_descriptor_data_t data[NVMTL_AIR_DESCRIPTOR_MAX_DATA_CONSTANTS];
    uint32_t field_mask;
} nvmtl_air_descriptor_module_t;

/*
 * Parse `mod` into typed `out`. `mod` is never modified; `out` is zeroed
 * before parsing and again on every failure (no partial result publication).
 * Returns NVMTL_AIR_DESCRIPTOR_OK (0) or a negative status above.
 */
int nvmtl_air_decode_descriptor_parse(const nvmtl_air_sem_module_t *mod,
                                      nvmtl_air_descriptor_module_t *out);

/* Stable human-readable status text; never returns NULL. */
const char *nvmtl_air_decode_descriptor_status_str(int status);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_AIR_DECODE_H */
