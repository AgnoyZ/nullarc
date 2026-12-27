/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * air_metadata.h - independent, bounded, read-only AIR metadata block reader
 * for LLVM bitcode METADATA_BLOCK (15), METADATA_KIND_BLOCK (22) and
 * METADATA_ATTACHMENT_BLOCK (16) records.
 *
 * Scope and boundaries
 * --------------------
 * This module is an independent metadata-record state machine. It does NOT
 * parse the bitstream container, type table, attribute blocks or module
 * records, and it changes no shared dispatcher, decoder, cache, gateway or
 * production build file. A caller that already owns a bitstream reader feeds
 * decoded records through the explicit read-only `nvmtl_air_metadata_record_t`
 * view below (`nvmtl_air_metadata_feed_record()`); that function is the
 * integration point for a future decoder dispatcher edit. The module performs
 * no I/O, allocates no memory, reads no environment and has no external
 * compiler, graphics runtime, dynamic-loading or IOKit dependency.
 *
 * Existing metadata interface reuse
 * ---------------------------------
 * Status codes, structured diagnostics, metadata entry kind numbers
 * (NVMTL_AIR_SEM_MD_STRING/VALUE/NODE), AIR stage numbers
 * (NVMTL_AIR_SEM_STAGE_*) and the NO_INDEX sentinel are reused read-only from
 * `nvmtl_air_decode.h`. This module never calls or modifies nvmtl_air_decode.c.
 *
 * Measured record facts (PR #290 19-file manifest, 187 sampled unique raw AIR
 * SHA-256 entries; see the task/release record for exact counters)
 * ---------------------------------------------------------------
 * - block 15 `METADATA_BLOCK` exists in every sampled entry: one module block
 *   plus zero or more function-scoped blocks nested in FUNCTION_BLOCK (12).
 *   Module metadata IDs are 0..M-1 in record order (METADATA_STRINGS strings,
 *   METADATA_VALUE, METADATA_NODE, METADATA_DISTINCT_NODE). Each function block
 *   has its own local namespace: IDs < M reference module entries and IDs
 *   >= M reference that function block's local entries (local index = id - M).
 *   Functions can reuse the same local IDs because attachments stay scoped.
 * - METADATA_STRINGS (code 35) shape: [num_strings, header_bytes] plus a blob.
 *   The header is ceil(VBR6-length-bits / 8) rounded up to a 4-byte boundary,
 *   zero padded; concatenated string bytes start at header_bytes and consume
 *   the blob exactly. Empty strings occur; all sampled bytes are 0x20..0x7e.
 * - Block 15 also carries record 38 [definition_span_bits, 0] before the
 *   definition records and record 39 (array of bit deltas between consecutive
 *   definition record starts, first delta 0) after them. They are validated as
 *   layout index records; they are not metadata entries.
 * - METADATA_NAME (4) / METADATA_NAMED_NODE (10) use inline name chars and
 *   0-based module metadata IDs. Node/distinct operands use 1-based IDs, with
 *   0 as null. Forward references, self/cyclic distinct nodes and shared nodes
 *   all occur in the sampled metadata and are accepted after full-finalize
 *   bounds checks; out-of-range IDs are rejected.
 * - Block 22 METADATA_KIND (6) records are [kind_id, name chars...] and define
 *   the IDs used by block 16 attachment pairs. Block 16 record 11 is
 *   [position, kind_id, node_id, ...] with one or more kind/node pairs; every
 *   sampled attachment resolves to a NODE or DISTINCT_NODE.
 * - AIR entry named metadata (air.kernel/air.vertex/air.fragment) resolves in
 *   module scope to a node of 3 operands [function VALUE, outputs node, inputs
 *   node], optionally followed by string "early_fragment_tests" (13 of 187
 *   sampled entries). Input descriptors are nodes whose first operand is a
 *   VALUE and which carry non-empty "air.arg_type_name"/"air.arg_name" string
 *   pairs; their count matches the entry function signature parameter count
 *   (verified separately at replay; the type table is not parsed here).
 *
 * Unsupported metadata semantics fail closed with
 * NVMTL_AIR_DECODE_ERR_UNSUPPORTED_RECORD (unknown record code/block) or
 * NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC (known LLVM metadata records not
 * implemented by this module). Malformed shapes use ERR_MALFORMED, impossible
 * encoded lengths use ERR_TRUNCATED, bad references use
 * ERR_INVALID_REFERENCE and over-budget input uses ERR_SEMANTIC_LIMIT.
 */
#ifndef NVMTL_AIR_METADATA_H
#define NVMTL_AIR_METADATA_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_air_decode.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_AIR_METADATA_CONTRACT_VERSION 1u

#define NVMTL_AIR_METADATA_BLOCK_ID             15u
#define NVMTL_AIR_METADATA_ATTACHMENT_BLOCK_ID  16u
#define NVMTL_AIR_METADATA_KIND_BLOCK_ID        22u

/* Record codes observed/accepted in block 15/22/16. */
#define NVMTL_AIR_METADATA_CODE_STRING_OLD      1u
#define NVMTL_AIR_METADATA_CODE_VALUE           2u
#define NVMTL_AIR_METADATA_CODE_NODE            3u
#define NVMTL_AIR_METADATA_CODE_NAME            4u
#define NVMTL_AIR_METADATA_CODE_DISTINCT_NODE   5u
#define NVMTL_AIR_METADATA_CODE_KIND            6u
#define NVMTL_AIR_METADATA_CODE_NAMED_NODE      10u
#define NVMTL_AIR_METADATA_CODE_ATTACHMENT      11u
#define NVMTL_AIR_METADATA_CODE_STRINGS         35u
#define NVMTL_AIR_METADATA_CODE_INDEX_SPAN      38u
#define NVMTL_AIR_METADATA_CODE_INDEX_DELTAS    39u

/* Payload kinds mirror the bounded bitstream record decoder ABI. */
#define NVMTL_AIR_METADATA_PAYLOAD_NONE         0u
#define NVMTL_AIR_METADATA_PAYLOAD_ARRAY        1u
#define NVMTL_AIR_METADATA_PAYLOAD_BLOB         2u

#define NVMTL_AIR_METADATA_ENTRY_FLAG_DISTINCT  0x1u

/* Fixed measured budgets (observed maxima in parentheses). */
#define NVMTL_AIR_METADATA_MAX_ENTRIES              1024u /* 831 */
#define NVMTL_AIR_METADATA_MAX_OPERANDS             16384u /* 7474 */
#define NVMTL_AIR_METADATA_MAX_STRING_POOL_BYTES    16384u /* < 5000 incl. NULs */
#define NVMTL_AIR_METADATA_MAX_STRINGS_PER_TABLE    512u  /* 260 */
#define NVMTL_AIR_METADATA_MAX_STRING_TABLE_BYTES   8192u /* 4156 */
#define NVMTL_AIR_METADATA_MAX_STRING_LEN           128u  /* 71 */
#define NVMTL_AIR_METADATA_MAX_NAME_LEN             64u   /* 31 */
#define NVMTL_AIR_METADATA_MAX_NAMED                16u   /* 9 per module block */
#define NVMTL_AIR_METADATA_MAX_NAMED_REFS_PER        64u   /* 60 */
#define NVMTL_AIR_METADATA_MAX_NAMED_REFS_TOTAL      1024u
#define NVMTL_AIR_METADATA_MAX_KINDS                64u   /* 33 */
#define NVMTL_AIR_METADATA_MAX_KIND_NAME            64u   /* 29 */
#define NVMTL_AIR_METADATA_MAX_FUNCTION_SCOPES      64u   /* 37 with records */
#define NVMTL_AIR_METADATA_MAX_NODE_OPERANDS        256u  /* 255 */
#define NVMTL_AIR_METADATA_MAX_INDEX_ENTRIES        1024u /* 409 module defs */
#define NVMTL_AIR_METADATA_MAX_ATTACH_RECORDS       1024u /* 909 per entry */
#define NVMTL_AIR_METADATA_MAX_ATTACH_PAIRS         2048u /* 1105 per entry */
#define NVMTL_AIR_METADATA_MAX_ATTACH_PAIRS_PER_RECORD 16u /* 4 */
#define NVMTL_AIR_METADATA_MAX_ENTRY_ARGS           64u   /* 41 */
#define NVMTL_AIR_METADATA_MAX_ENTRY_OUTPUTS        32u   /* 13 */

#define NVMTL_AIR_METADATA_PARAM_COUNT_UNKNOWN      UINT32_MAX
#define NVMTL_AIR_METADATA_NO_INDEX                 UINT32_MAX

/*
 * Read-only record view supplied by the caller's existing bitstream reader.
 * `scope` is 0 for module-scope records (block 22 kinds, module block 15) and
 * 1..NVMTL_AIR_METADATA_MAX_FUNCTION_SCOPES for one function's block 15 local
 * metadata and block 16 attachment records. All arrays/bytes are borrowed
 * read-only for the duration of `nvmtl_air_metadata_feed_record()`; the module
 * never writes through or retains them. `bit_offset` is the absolute bit
 * offset of the record id in the input and is used only for diagnostics and
 * the block-15 index span/delta checks.
 */
typedef struct {
    uint32_t        block_id;
    uint32_t        scope;
    uint32_t        record_code;
    uint32_t        operand_count;
    const uint64_t *operands;
    uint32_t        payload_kind;
    const uint8_t  *blob;
    size_t          blob_size;
    size_t          bit_offset;
} nvmtl_air_metadata_record_t;

typedef struct {
    uint32_t kind;              /* NVMTL_AIR_SEM_MD_* */
    uint32_t flags;             /* DISTINCT flag for NODE entries */
    uint32_t scope;             /* 0 module, >0 function scope id */
    uint32_t record_code;       /* originating block-15 record code */
    uint32_t string_offset;     /* into module.string_pool */
    uint32_t string_len;
    uint32_t value_type_id;
    uint32_t value_id;
    uint32_t operand_offset;    /* into module.operands */
    uint32_t operand_count;
    size_t   bit_offset;
} nvmtl_air_metadata_entry_t;

typedef struct {
    char     name[NVMTL_AIR_METADATA_MAX_NAME_LEN];
    uint32_t ref_offset;        /* into module.named_refs */
    uint32_t ref_count;
    size_t   bit_offset;        /* code-10 record bit offset */
} nvmtl_air_metadata_named_t;

typedef struct {
    uint32_t kind_id;
    uint32_t md_ref;
} nvmtl_air_metadata_attach_pair_t;

typedef struct {
    uint32_t scope_id;
    uint32_t position;
    uint32_t pair_offset;       /* into module.attach_pairs */
    uint32_t pair_count;
    size_t   bit_offset;
} nvmtl_air_metadata_attach_record_t;

typedef struct {
    uint32_t scope_id;
    uint32_t entry_start;       /* into module.entries */
    uint32_t entry_count;       /* local metadata entries */
} nvmtl_air_metadata_scope_t;

typedef struct {
    uint32_t contract_version;
    uint32_t finalized;
    uint32_t module_entry_count;
    uint32_t entry_count;
    uint32_t string_used;
    uint32_t operand_used;
    uint32_t named_ref_used;
    uint32_t named_count;
    uint32_t kind_count;
    uint32_t function_scope_count;
    uint32_t attachment_record_count;
    uint32_t attachment_pair_count;

    /* Validation counters (populated by finalize). */
    uint32_t string_count;
    uint32_t value_count;
    uint32_t node_count;
    uint32_t distinct_node_count;
    uint32_t index_record_count;
    uint32_t null_operand_count;
    uint32_t forward_reference_count;
    uint32_t self_reference_count;
    uint32_t reference_edge_count;
    uint32_t shared_entry_count;
    uint32_t attachment_module_refs;
    uint32_t attachment_local_refs;

    nvmtl_air_metadata_entry_t entries[NVMTL_AIR_METADATA_MAX_ENTRIES];
    int32_t  operands[NVMTL_AIR_METADATA_MAX_OPERANDS];
    char     string_pool[NVMTL_AIR_METADATA_MAX_STRING_POOL_BYTES];
    nvmtl_air_metadata_named_t named[NVMTL_AIR_METADATA_MAX_NAMED];
    uint32_t named_refs[NVMTL_AIR_METADATA_MAX_NAMED_REFS_TOTAL];
    char     kind_names[NVMTL_AIR_METADATA_MAX_KINDS][NVMTL_AIR_METADATA_MAX_KIND_NAME];
    uint8_t  kind_present[NVMTL_AIR_METADATA_MAX_KINDS];

    nvmtl_air_metadata_scope_t scopes[NVMTL_AIR_METADATA_MAX_FUNCTION_SCOPES];
    uint32_t scope_count;
    uint32_t scope_slot[NVMTL_AIR_METADATA_MAX_FUNCTION_SCOPES + 1u];

    nvmtl_air_metadata_attach_record_t attach_records[NVMTL_AIR_METADATA_MAX_ATTACH_RECORDS];
    nvmtl_air_metadata_attach_pair_t attach_pairs[NVMTL_AIR_METADATA_MAX_ATTACH_PAIRS];

    /* Private state (callers must not modify). */
    uint32_t _pending_name;
    char     _pending_name_buf[NVMTL_AIR_METADATA_MAX_NAME_LEN];
    size_t   _pending_name_bit_offset;
    uint32_t _function_started;
    uint32_t _index_span_seen;
    uint32_t _index_deltas_seen;
    uint64_t _index_span_bits;
    size_t   _index_span_bit_offset;
    size_t   _index_deltas_bit_offset;
    uint32_t _index_validated;
} nvmtl_air_metadata_module_t;

typedef struct {
    uint32_t stage;             /* NVMTL_AIR_SEM_STAGE_* */
    uint32_t entry_node;
    uint32_t function_value_node;
    uint32_t outputs_node;
    uint32_t inputs_node;
    uint32_t output_count;
    uint32_t input_count;
    uint32_t output_nodes[NVMTL_AIR_METADATA_MAX_ENTRY_OUTPUTS];
    uint32_t input_nodes[NVMTL_AIR_METADATA_MAX_ENTRY_ARGS];
    uint32_t expected_param_count;
    int      has_early_fragment_tests;
} nvmtl_air_metadata_entry_binding_t;

/* Zero-initialize a module state before feeding records. */
void nvmtl_air_metadata_init(nvmtl_air_metadata_module_t *mod);

/*
 * Feed one read-only record view. Records are consumed in this order:
 *   - block 22 module kind records (their IDs are needed before attachments);
 *   - block 15 module-scope records (strings/values/nodes/named/index);
 *   - for each function scope: its block 15 function-local records and its
 *     block 16 attachment records (either child order within one function;
 *     module metadata must precede function metadata, as in AIR).
 * Returns NVMTL_AIR_DECODE_OK or a negative nvmtl_air_decode_status_t.
 */
int nvmtl_air_metadata_feed_record(nvmtl_air_metadata_module_t *mod,
                                   const nvmtl_air_metadata_record_t *rec,
                                   nvmtl_air_decode_error_t *err);

/*
 * Validate all graph references, layout index records, attachments and
 * measured budgets, and populate validation counters. Idempotent after
 * success. Call before bind/accessor use.
 */
int nvmtl_air_metadata_finalize(nvmtl_air_metadata_module_t *mod,
                                nvmtl_air_decode_error_t *err);

/*
 * Validate the single AIR entry named metadata and its input/output binding:
 * exactly one of air.kernel/air.vertex/air.fragment, one entry node with
 * 3 operands [function VALUE, outputs node, inputs node] plus optional
 * 4th string "early_fragment_tests"; every input descriptor is a node whose
 * first operand is VALUE and which contains non-empty air.arg_type_name /
 * air.arg_name string pairs; outputs are nodes. If expected_param_count is not
 * NVMTL_AIR_METADATA_PARAM_COUNT_UNKNOWN it must equal the number of input
 * descriptors (the caller supplies this read-only value from its own function
 * signature; this module does not parse the type table).
 */
int nvmtl_air_metadata_bind_entry(const nvmtl_air_metadata_module_t *mod,
                                  uint32_t expected_param_count,
                                  nvmtl_air_metadata_entry_binding_t *out,
                                  nvmtl_air_decode_error_t *err);

/*
 * Integration adapter into the existing metadata interface: export one
 * module-scope parsed entry into a caller-owned nvmtl_air_sem_md_t. The
 * existing fixed limits (NVMTL_AIR_SEM_MAX_STRING, NVMTL_AIR_SEM_MAX_MD_OPERANDS)
 * are enforced fail-closed; entries too large for the legacy struct return
 * ERR_SEMANTIC_LIMIT, DISTINCT nodes return ERR_UNSUPPORTED_SEMANTIC and
 * function-local entries are rejected (the legacy struct is module-scope).
 */
int nvmtl_air_metadata_export_sem_md(const nvmtl_air_metadata_module_t *mod,
                                     uint32_t entry_index,
                                     nvmtl_air_sem_md_t *out,
                                     nvmtl_air_decode_error_t *err);

/* Read-only accessors. Return NULL when the index is invalid. */
const char *nvmtl_air_metadata_entry_string(const nvmtl_air_metadata_module_t *mod,
                                            uint32_t entry_index);
const char *nvmtl_air_metadata_kind_name(const nvmtl_air_metadata_module_t *mod,
                                         uint32_t kind_id);
/* Returns 1 and stores the raw operand when valid; raw=-1 is null. */
int nvmtl_air_metadata_entry_operand(const nvmtl_air_metadata_module_t *mod,
                                     uint32_t entry_index, uint32_t operand_index,
                                     int32_t *raw_out);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_AIR_METADATA_H */
